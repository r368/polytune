// NoteSession implementation: capture ingest (punch-in), voice tracking, note segmentation,
// edits, persistence and override-table building. Message thread only.
#include "NoteSession.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace { constexpr double kPi = 3.14159265358979323846; }

namespace polytune::notes {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

double quantTime (double t) { return (double) std::llround (t * 1.0e6) * 1.0e-6; }
float quantPitch (float m) { return (float) std::lround (m * 256.0f) / 256.0f; }

// level codec: |code| 1..127 <-> 2^((|code| - 1) * 15 / 126 - 14)
constexpr double kLevelSteps = 126.0 / 15.0;   // codes per octave
struct LevelLut
{
    float v[256];
    LevelLut() { for (int c = -128; c < 128; ++c) v[c + 128] = c == 0 || c == -128 ? 0.0f : (float) ((c < 0 ? -1.0 : 1.0) * std::exp2 ((std::abs (c) - 1) / kLevelSteps - 14.0)); }
};
const LevelLut& levelLut() { static const LevelLut l; return l; }
inline float decodeFast (int code) { return levelLut().v[code + 128]; }
uint8_t encodeAmp (float a) { const int8_t c = encodeLevel (a); return (uint8_t) (c > 0 ? c : 0); }
float quantAmp (float a) { return decodeFast (encodeAmp (a)); }

// amplitude of a curve at time t: linear interpolation, held flat beyond the ends
float curveAmpAt (const std::vector<PitchPoint>& c, double t)
{
    if (c.empty()) return 0.0f;
    if (t <= c.front().time) return c.front().amp;
    if (t >= c.back().time) return c.back().amp;
    const auto it = std::upper_bound (c.begin(), c.end(), t, [] (double x, const PitchPoint& p) { return x < p.time; });
    const PitchPoint& b = *it; const PitchPoint& a = *(it - 1);
    const double dt = b.time - a.time;
    const float f = dt > 0.0 ? (float) ((t - a.time) / dt) : 0.0f;
    return a.amp + f * (b.amp - a.amp);
}

// ---------------------------------------------------------------------------------------
//  Per-track analysis: L = 5-point median of the raw pitch, W = local box width (one vibrato
//  period inside vibrato, smoothWidth elsewhere), C = box mean of L (the vibrato-free centre
//  curve). Windows that would leave the track are shifted inside it, so C stays unbiased at
//  the track edges.
// ---------------------------------------------------------------------------------------
struct Analysis
{
    std::vector<double> t;
    std::vector<float> L, C, W;
};

void analyse (const PitchPoint* p, size_t n, const SegmentationConfig& cfg, Analysis& a)
{
    a.t.resize (n); a.L.resize (n); a.C.resize (n); a.W.assign (n, (float) cfg.smoothWidth);
    for (size_t i = 0; i < n; ++i) a.t[i] = p[i].time;
    for (size_t i = 0; i < n; ++i)
    {
        float w[5]; int k = 0;
        const size_t lo = i >= 2 ? i - 2 : 0, hi = std::min (n - 1, i + 2);
        for (size_t j = lo; j <= hi; ++j) w[k++] = p[j].midi;
        for (int x = 1; x < k; ++x)   // insertion sort of <= 5 values
            for (int y = x; y > 0 && w[y - 1] > w[y]; --y) std::swap (w[y - 1], w[y]);
        a.L[i] = w[k / 2];
    }
    if (n == 0) return;

    // ---- vibrato: zig-zag extrema with a prominence threshold, chained when their spacing
    // looks like a 3..11 Hz oscillation and the swing is not a big melodic jump.
    struct Ext { double t; float v; };
    std::vector<Ext> ex;
    {
        int dir = 0; size_t hi = 0, lo = 0;
        const float prom = cfg.vibratoProminence;
        for (size_t i = 1; i < n; ++i)
        {
            const float v = a.L[i];
            if (dir == 0)
            {
                if (v > a.L[hi]) hi = i;
                if (v < a.L[lo]) lo = i;
                if (a.L[hi] - v >= prom && hi < i) { ex.push_back ({ a.t[hi], a.L[hi] }); dir = -1; lo = i; }
                else if (v - a.L[lo] >= prom && lo < i) { ex.push_back ({ a.t[lo], a.L[lo] }); dir = 1; hi = i; }
            }
            else if (dir > 0)
            {
                if (v > a.L[hi]) hi = i;
                else if (a.L[hi] - v >= prom) { ex.push_back ({ a.t[hi], a.L[hi] }); dir = -1; lo = i; }
            }
            else
            {
                if (v < a.L[lo]) lo = i;
                else if (v - a.L[lo] >= prom) { ex.push_back ({ a.t[lo], a.L[lo] }); dir = 1; hi = i; }
            }
        }
    }
    // Inside a chain the box width is the local period: 2 x the mean of the three
    // half-periods around the point, so the box spans one full cycle and cancels it.
    double prevEnd = -1e30; float prevP = 0.0f;
    for (size_t k = 0; k + 1 < ex.size();)
    {
        size_t e = k;
        while (e + 1 < ex.size())
        {
            const double dt = ex[e + 1].t - ex[e].t;
            const float dv = std::fabs (ex[e + 1].v - ex[e].v);
            if (dt < cfg.vibratoMinHalf || dt > cfg.vibratoMaxHalf || dv > cfg.vibratoMaxSwing) break;
            ++e;
        }
        if (e - k >= 2) // at least 3 extrema = one full period
        {
            auto localP = [&] (size_t j) {   // j = pair index in [k, e-1]
                double sum = 0.0; int c = 0;
                for (size_t q = (j > k ? j - 1 : j); q <= std::min (e - 1, j + 1); ++q) { sum += ex[q + 1].t - ex[q].t; ++c; }
                return (float) (2.0 * sum / c);
            };
            const float P0 = localP (k), P1 = localP (e - 1);
            // an oscillation runs on past its last confirmed extremum: cover one more period,
            // and up to the track edge when that is close
            double r0 = ex[k].t - P0, r1 = ex[e].t + P1;
            if (ex[k].t - a.t.front() < 1.5 * P0) r0 = a.t.front();
            if (a.t.back() - ex[e].t < 1.5 * P1) r1 = a.t.back();
            if (r0 - prevEnd < 0.5 * prevP) r0 = prevEnd; // close small holes between chains
            size_t i = (size_t) (std::lower_bound (a.t.begin(), a.t.end(), r0) - a.t.begin());
            size_t j = k;
            for (; i < n && a.t[i] <= r1; ++i)
            {
                while (j + 1 < e && a.t[i] >= ex[j + 1].t) ++j;
                const float P = a.t[i] < ex[k].t ? P0 : (a.t[i] > ex[e].t ? P1 : localP (j));
                a.W[i] = std::max (a.W[i], P);
            }
            prevEnd = r1; prevP = P1;
        }
        k = std::max (k + 1, e);
    }

    // ---- box mean via prefix sums
    std::vector<double> S (n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) S[i + 1] = S[i] + a.L[i];
    const double t0 = a.t.front(), tN = a.t.back();
    for (size_t i = 0; i < n; ++i)
    {
        const double W = a.W[i];
        double lo = a.t[i] - 0.5 * W, hi = a.t[i] + 0.5 * W;
        if (lo < t0) { lo = t0; hi = t0 + W; }
        if (hi > tN) { hi = tN; lo = std::max (t0, tN - W); }
        const size_t b = (size_t) (std::lower_bound (a.t.begin(), a.t.end(), lo - 1e-9) - a.t.begin());
        const size_t e = (size_t) (std::upper_bound (a.t.begin(), a.t.end(), hi + 1e-9) - a.t.begin());
        a.C[i] = e > b ? (float) ((S[e] - S[b]) / (double) (e - b)) : a.L[i];
    }
}

float medianOf (std::vector<float>& v)
{
    if (v.empty()) return 0.0f;
    const size_t m = v.size() / 2;
    std::nth_element (v.begin(), v.begin() + (long) m, v.end());
    float r = v[m];
    if ((v.size() & 1) == 0)
    {
        const float lo = *std::max_element (v.begin(), v.begin() + (long) m);
        r = 0.5f * (r + lo);
    }
    return r;
}

// Solves the n x n system M x = r (row-major, n <= 6), partial pivoting; M and r are destroyed.
bool solveN (double* M, double* r, double* x, int n)
{
    for (int c = 0; c < n; ++c)
    {
        int piv = c;
        for (int k = c + 1; k < n; ++k) if (std::fabs (M[k * n + c]) > std::fabs (M[piv * n + c])) piv = k;
        if (std::fabs (M[piv * n + c]) < 1e-12) return false;
        for (int k = 0; k < n; ++k) std::swap (M[c * n + k], M[piv * n + k]);
        std::swap (r[c], r[piv]);
        for (int k = c + 1; k < n; ++k)
        {
            const double f = M[k * n + c] / M[c * n + c];
            for (int q = c; q < n; ++q) M[k * n + q] -= f * M[c * n + q];
            r[k] -= f * r[c];
        }
    }
    for (int c = n - 1; c >= 0; --c)
    {
        double sum = r[c];
        for (int q = c + 1; q < n; ++q) sum -= M[c * n + q] * x[q];
        x[c] = sum / M[c * n + c];
    }
    return true;
}

// Solves the 4x4 system M x = r (Gaussian elimination with partial pivoting).
bool solve4 (double M[4][4], double r[4], double x[4])
{
    for (int c = 0; c < 4; ++c)
    {
        int piv = c;
        for (int k = c + 1; k < 4; ++k) if (std::fabs (M[k][c]) > std::fabs (M[piv][c])) piv = k;
        if (std::fabs (M[piv][c]) < 1e-12) return false;
        for (int k = 0; k < 4; ++k) std::swap (M[c][k], M[piv][k]);
        std::swap (r[c], r[piv]);
        for (int k = c + 1; k < 4; ++k)
        {
            const double f = M[k][c] / M[c][c];
            for (int q = c; q < 4; ++q) M[k][q] -= f * M[c][q];
            r[k] -= f * r[c];
        }
    }
    for (int c = 3; c >= 0; --c)
    {
        double sum = r[c];
        for (int q = c + 1; q < 4; ++q) sum -= M[c][q] * x[q];
        x[c] = sum / M[c][c];
    }
    return true;
}

// Robust centre of the note [i0, i1). Without vibrato: median of L over the interior. With
// vibrato: fit centre + drift + sinusoid (rate searched around the local period) by least
// squares, subtract the fitted sinusoid and take the median. Unlike a plain median or box
// mean this is unbiased for notes that hold a non-integer number of vibrato cycles.
struct NoteModel
{
    float centre = 0.0f;
    bool vib = false;
    double rms = 0.0;    // residual of the vibrato fit (vib only)
    double tm = 0.0, c = 0.0, d = 0.0, sa = 0.0, ca = 0.0, w = 0.0;
    double at (double t) const
    {
        const double dt = t - tm;
        if (! vib) return c + d * dt;
        return c + d * dt + sa * std::sin (w * dt) + ca * std::cos (w * dt);
    }
};

NoteModel noteModel (const Analysis& a, size_t i0, size_t i1, const SegmentationConfig& cfg, bool forceVib = false)
{
    NoteModel nm;
    const double ta = a.t[i0], tb = a.t[i1 - 1], dur = tb - ta;
    const double trim = std::min (0.03, 0.15 * dur);
    size_t j0 = i0, j1 = i1;
    while (j0 < i1 && a.t[j0] - ta < trim) ++j0;
    while (j1 > j0 && tb - a.t[j1 - 1] < trim) --j1;
    if (j1 - j0 < 5) { j0 = i0; j1 = i1; }
    const float Wm = a.W[(i0 + i1) / 2];
    std::vector<float> v;
    auto flatModel = [&] {
        // median centre; a least-squares line gives the local drift for extrapolation
        for (size_t i = j0; i < j1; ++i) v.push_back (a.L[i]);
        nm.centre = medianOf (v);
        const double tmid = 0.5 * (a.t[j0] + a.t[j1 - 1]);
        double sx = 0, sxx = 0, sy = 0, sxy = 0;
        for (size_t i = j0; i < j1; ++i)
        {
            const double x = a.t[i] - tmid;
            sx += x; sxx += x * x; sy += a.L[i]; sxy += x * a.L[i];
        }
        const double nn = (double) (j1 - j0), den = nn * sxx - sx * sx;
        nm.tm = tmid; nm.d = den > 1e-12 ? (nn * sxy - sx * sy) / den : 0.0;
        nm.d = std::clamp (nm.d, -10.0, 10.0);
        nm.c = nm.centre;
        return nm;
    };
    if (! forceVib && (Wm <= 1.5 * cfg.smoothWidth || j1 - j0 < 8)) return flatModel();
    const double tm = 0.5 * (a.t[j0] + a.t[j1 - 1]);
    // One pass accumulates the normal equations of all 21 candidate rates (3.5 .. 8.5 Hz):
    // e^{i w_k dt} is advanced by a complex rotation per rate step, so each point costs four
    // trig calls instead of 42. SSE = sum L^2 - x.r for the least-squares solution.
    constexpr int kRates = 21;
    constexpr double kF0 = 3.5, kDf = 0.25;
    double S1 = 0, Sd = 0, Sdd = 0, SL = 0, SdL = 0, SLL = 0;
    double acc[kRates][9] {};   // s, c, d*s, d*c, s*s, s*c, c*c, L*s, L*c
    for (size_t i = j0; i < j1; ++i)
    {
        const double dt = a.t[i] - tm, L = a.L[i];
        S1 += 1; Sd += dt; Sdd += dt * dt; SL += L; SdL += dt * L; SLL += L * L;
        double zr = std::cos (2.0 * kPi * kF0 * dt), zi = std::sin (2.0 * kPi * kF0 * dt);
        const double dr = std::cos (2.0 * kPi * kDf * dt), di = std::sin (2.0 * kPi * kDf * dt);
        for (int k = 0; k < kRates; ++k)
        {
            double* q = acc[k];
            q[0] += zi; q[1] += zr; q[2] += dt * zi; q[3] += dt * zr;
            q[4] += zi * zi; q[5] += zi * zr; q[6] += zr * zr; q[7] += L * zi; q[8] += L * zr;
            const double nr = zr * dr - zi * di;
            zi = zr * di + zi * dr; zr = nr;
        }
    }
    double bestRes = 1e300, bx[4] = { 0, 0, 0, 0 }, bw = 0.0;
    for (int k = 0; k < kRates; ++k)
    {
        const double* q = acc[k];
        double M[4][4] = { { S1, Sd, q[0], q[1] }, { Sd, Sdd, q[2], q[3] }, { q[0], q[2], q[4], q[5] }, { q[1], q[3], q[5], q[6] } };
        double r[4] = { SL, SdL, q[7], q[8] };
        const double r0[4] = { r[0], r[1], r[2], r[3] };
        double x[4];
        if (! solve4 (M, r, x)) continue;
        const double res = SLL - (x[0] * r0[0] + x[1] * r0[1] + x[2] * r0[2] + x[3] * r0[3]);
        if (res < bestRes) { bestRes = res; bw = 2.0 * kPi * (kF0 + kDf * k); for (int p = 0; p < 4; ++p) bx[p] = x[p]; }
    }
    bestRes = std::max (0.0, bestRes);
    if (bestRes >= 1e300 || std::hypot (bx[2], bx[3]) > 1.6) return flatModel();
    for (size_t i = j0; i < j1; ++i)
    {
        const double dt = a.t[i] - tm;
        v.push_back ((float) (a.L[i] - bx[2] * std::sin (bw * dt) - bx[3] * std::cos (bw * dt)));
    }
    nm.centre = medianOf (v);
    nm.rms = std::sqrt (bestRes / (double) (j1 - j0));
    nm.vib = true; nm.tm = tm; nm.c = bx[0]; nm.d = bx[1]; nm.sa = bx[2]; nm.ca = bx[3]; nm.w = bw;
    return nm;
}

// Boundary kinds: 0 = pitch departure (step 1), 1 = plateau (centre moved to another level),
// 2 = re-articulation (amplitude valley; never merged for being at the same pitch).
struct Seg { size_t a, b; double t0, t1; float centre; int kind; };

// Amplitude valleys of a track (indices, unsorted): the smoothed level (dB: 5-point median,
// then a 20 ms box) has a local minimum (within +-30 ms) that lies >= ampDipDb below the
// highest level within ampWindow on both sides. Needs amplitudes on >= 90% of the points
// (0 = unknown is filled from the previous known value). Valleys closer than 40 ms to a
// pitch boundary, closer than max(minNoteLength, 80 ms) to a deeper valley, or closer than
// minNoteLength / 2 to the track ends are skipped.
void amplitudeCuts (const std::vector<PitchPoint>& pts, const Analysis& a, const std::vector<size_t>& starts,
                    const SegmentationConfig& cfg, std::vector<size_t>& out)
{
    const size_t n = pts.size();
    if (n < 16 || ! (cfg.ampDipDb > 0.0f)) return;
    size_t known = 0;
    double last = 0.0;
    bool haveLast = false;
    for (const PitchPoint& p : pts)
        if (p.amp > 0.0f) { ++known; if (! haveLast) { last = 20.0 * std::log10 ((double) p.amp); haveLast = true; } }
    if (known * 10 < n * 9) return;
    std::vector<double> db (n), e (n), P (n + 1, 0.0);
    for (size_t i = 0; i < n; ++i)
    {
        if (pts[i].amp > 0.0f) last = 20.0 * std::log10 ((double) pts[i].amp);
        db[i] = last;
    }
    for (size_t i = 0; i < n; ++i)
    {
        double w[5]; int k = 0;
        const size_t lo = i >= 2 ? i - 2 : 0, hi = i + 2 < n ? i + 2 : n - 1;
        for (size_t j = lo; j <= hi; ++j) w[k++] = db[j];
        for (int x = 1; x < k; ++x)
            for (int y = x; y > 0 && w[y - 1] > w[y]; --y) std::swap (w[y - 1], w[y]);
        P[i + 1] = P[i] + w[k / 2];
    }
    for (size_t i = 0; i < n; ++i)
    {
        const size_t lo = (size_t) (std::lower_bound (a.t.begin(), a.t.end(), a.t[i] - 0.010) - a.t.begin());
        const size_t hi = (size_t) (std::upper_bound (a.t.begin(), a.t.end(), a.t[i] + 0.010) - a.t.begin());
        e[i] = (P[hi] - P[lo]) / (double) (hi - lo);
    }
    struct Cand { double depth; size_t i; };
    std::vector<Cand> cands;
    for (size_t i = 1; i + 1 < n; ++i)
    {
        bool isMin = true;   // a flat bottom yields its last point
        for (size_t j = i; isMin && j-- > 0 && a.t[i] - a.t[j] <= 0.030;) if (e[j] < e[i]) isMin = false;
        for (size_t j = i + 1; isMin && j < n && a.t[j] - a.t[i] <= 0.030; ++j) if (e[j] <= e[i]) isMin = false;
        if (! isMin) continue;
        double lp = -1e300, rp = -1e300;
        for (size_t j = i; j-- > 0 && a.t[i] - a.t[j] <= cfg.ampWindow;) if (e[j] > lp) lp = e[j];
        for (size_t j = i + 1; j < n && a.t[j] - a.t[i] <= cfg.ampWindow; ++j) if (e[j] > rp) rp = e[j];
        const double depth = (lp < rp ? lp : rp) - e[i];
        if (depth >= (double) cfg.ampDipDb) cands.push_back ({ depth, i });
    }
    std::sort (cands.begin(), cands.end(), [] (const Cand& x, const Cand& y) { return x.depth > y.depth || (x.depth == y.depth && x.i < y.i); });
    const double sep = cfg.minNoteLength > 0.08 ? cfg.minNoteLength : 0.08;
    const size_t first = out.size();
    for (const Cand& c : cands)
    {
        const double tc = a.t[c.i];
        if (tc - a.t[0] < 0.5 * cfg.minNoteLength || a.t[n - 1] - tc < 0.5 * cfg.minNoteLength) continue;
        bool ok = true;
        for (size_t s : starts) if (s > 0 && std::fabs (a.t[s] - tc) < 0.040) { ok = false; break; }
        for (size_t k = first; ok && k < out.size(); ++k) if (std::fabs (a.t[out[k]] - tc) < sep) ok = false;
        if (ok) out.push_back (c.i);
    }
}

// Plateau shifts inside the points [ra, rb) of a track (indices appended, unsorted): see
// SegmentationConfig. D(i) = median C over (t+g, t+g+H] - median C over [t-g-H, t-g), with
// g = max(0.3 plateauHold, half the local vibrato period) and H = 0.7 plateauHold; candidates are local
// maxima of |D| >= plateauSemis whose two windows are flat (see `flat` below), strongest first,
// at least rad = 0.5 (g + H) apart.
struct PlateauCut { size_t i; double rad; float shift; };
void plateauCuts (const Analysis& a, size_t ra, size_t rb, const SegmentationConfig& cfg, std::vector<PlateauCut>& out)
{
    if (rb < ra + 12 || ! (cfg.plateauSemis > 0.0f) || ! (cfg.plateauHold > 0.0)) return;
    const double g0 = 0.3 * cfg.plateauHold, h0 = 0.7 * cfg.plateauHold;
    // near the track ends C's box is shifted inside the track (constant there): not usable
    double ta = a.t[ra], tb = a.t[rb - 1];
    {
        const double t0 = a.t.front(), tN = a.t.back();
        for (size_t i = ra; i < rb && a.t[i] - 0.5 * (double) a.W[i] < t0; ++i) ta = a.t[i];
        for (size_t i = rb; i-- > ra && a.t[i] + 0.5 * (double) a.W[i] > tN;) tb = a.t[i];
    }
    if (tb - ta < 2.0 * (g0 + h0)) return;
    const auto tBeg = a.t.begin() + (long) ra, tEnd = a.t.begin() + (long) rb;
    auto lowIdx = [&] (double x) { return (size_t) (std::lower_bound (tBeg, tEnd, x) - a.t.begin()); };
    auto upIdx = [&] (double x) { return (size_t) (std::upper_bound (tBeg, tEnd, x) - a.t.begin()); };
    std::vector<float> win;
    auto med = [&] (size_t i0, size_t i1) { win.assign (a.C.begin() + (long) i0, a.C.begin() + (long) i1); return medianOf (win); };
    struct Win { size_t l0, l1, r0, r1; double H; };   // H: reach (guard + window)
    const size_t m = rb - ra;
    std::vector<float> D (m, 0.0f);
    std::vector<Win> wins (m);
    std::vector<uint8_t> has (m, 0);
    for (size_t i = ra; i < rb; ++i)
    {
        // inside vibrato C is a one-period box mean, which spreads a step over one period:
        // the guard then covers half a period on each side
        const double Wi = (double) a.W[i];
        const double H = h0, g = g0 > 0.5 * Wi ? g0 : 0.5 * Wi;
        const double t = a.t[i];
        if (t - g - H < ta || t + g + H > tb) continue;
        Win w { lowIdx (t - g - H), lowIdx (t - g), upIdx (t + g), upIdx (t + g + H), g + H };
        if (w.l1 < w.l0 + 4 || w.r1 < w.r0 + 4) continue;
        D[i - ra] = med (w.r0, w.r1) - med (w.l0, w.l1);
        wins[i - ra] = w; has[i - ra] = 1;
    }
    // A level is flat when a quadratic c0 + c1 u + c2 u^2 (u = -1 .. 1 across the window) fitted
    // to C has |c1| <= 0.1 |D| (no ramp: a ramp gives ~0.27) and |c2| <= 0.12 |D| (no cap: the
    // crest / trough of a 4..8 Hz vibrato that the detector missed gives >= ~0.16).
    auto flat = [&a] (size_t i0, size_t i1, float d) {
        const double tm = 0.5 * (a.t[i0] + a.t[i1 - 1]), hw = 0.5 * (a.t[i1 - 1] - a.t[i0]);
        if (! (hw > 0.0)) return false;
        double S[5] = {}, Y[3] = {};
        for (size_t i = i0; i < i1; ++i)
        {
            const double u = (a.t[i] - tm) / hw, u2 = u * u, y = a.C[i];
            S[0] += 1; S[1] += u; S[2] += u2; S[3] += u2 * u; S[4] += u2 * u2;
            Y[0] += y; Y[1] += u * y; Y[2] += u2 * y;
        }
        double M[9] = { S[0], S[1], S[2], S[1], S[2], S[3], S[2], S[3], S[4] }, r[3] = { Y[0], Y[1], Y[2] }, x[3];
        if (! solveN (M, r, x, 3)) return false;
        return std::fabs (x[1]) <= 0.10 * (double) d && std::fabs (x[2]) <= 0.12 * (double) d;
    };
    struct Cand { float d; size_t i; };
    std::vector<Cand> cands;
    for (size_t k = 0; k < m; ++k)
    {
        if (! has[k]) continue;
        const float d = std::fabs (D[k]);
        if (d < cfg.plateauSemis) continue;
        if (k > 0 && has[k - 1] && std::fabs (D[k - 1]) > d) continue;
        if (k + 1 < m && has[k + 1] && std::fabs (D[k + 1]) > d) continue;
        const Win& w = wins[k];
        if (! flat (w.l0, w.l1, d) || ! flat (w.r0, w.r1, d)) continue;
        cands.push_back ({ d, ra + k });
    }
    std::sort (cands.begin(), cands.end(), [] (const Cand& x, const Cand& y) { return x.d > y.d || (x.d == y.d && x.i < y.i); });
    const size_t first = out.size();
    for (const Cand& c : cands)
    {
        const double rad = 0.5 * wins[c.i - ra].H;   // H holds the reach g + H
        bool ok = true;
        for (size_t k = first; ok && k < out.size(); ++k) if (std::fabs (a.t[out[k].i] - a.t[c.i]) < rad) ok = false;
        if (ok) out.push_back ({ c.i, rad, c.d });
    }
}

// Segments one voice track into notes (appended to out, state Auto, ids/voices unset).
void segmentTrack (const std::vector<PitchPoint>& pts, const SegmentationConfig& cfg, double halfHop, std::vector<Note>& out)
{
    auto centreOf = [&cfg] (const Analysis& an, size_t i0, size_t i1) { return noteModel (an, i0, i1, cfg).centre; };
    const size_t n = pts.size();
    if (n < 2) return;
    if (pts.back().time - pts.front().time + 2.0 * halfHop < cfg.minNoteLength) return;
    Analysis a;
    analyse (pts.data(), n, cfg, a);

    // ---- 1. departure detection against the running centre of the current note
    std::vector<size_t> starts { 0 };
    {
        size_t s = 0;
        double settle = a.t[0] + 0.25 * a.W[0];
        double sum = 0.0; size_t cnt = 0, r = 0;
        size_t runStart = 0; int runSign = 0;
        for (size_t i = 1; i < n; ++i)
        {
            while (r < i && a.t[r] <= a.t[i] - cfg.splitHold)
            {
                if (a.t[r] >= settle) { sum += a.C[r]; ++cnt; }
                ++r;
            }
            if (cnt == 0) continue;
            const double d = a.C[i] - sum / (double) cnt;
            const int sign = d > cfg.splitSemis ? 1 : (d < -cfg.splitSemis ? -1 : 0);
            if (sign == 0) { runSign = 0; continue; }
            if (sign != runSign) { runSign = sign; runStart = i; }
            if (a.t[i] - a.t[runStart] >= cfg.splitHold)
            {
                s = runStart;
                starts.push_back (s);
                settle = a.t[s] + 0.5 * a.W[s];
                sum = 0.0; cnt = 0; r = s; runSign = 0;
                i = s; // continue scanning after the new note start
            }
        }
    }

    // ---- 1b. re-articulations (amplitude valleys), then plateaus between all boundaries so far
    std::vector<std::pair<size_t, int>> bnd;   // (first point, kind)
    for (size_t s : starts) bnd.push_back ({ s, 0 });
    {
        std::vector<size_t> cuts;
        amplitudeCuts (pts, a, starts, cfg, cuts);
        for (size_t c : cuts) bnd.push_back ({ c, 2 });
        // plateaus over the whole track. One within rad of a departure / valley boundary is that
        // boundary; a departure confirmed by a SMALL shift (< 2 plateauSemis) becomes a plateau
        // boundary (it then needs a smaller centre difference to survive); bigger steps keep
        // the departure rules
        std::vector<PlateauCut> pc;
        plateauCuts (a, 0, n, cfg, pc);
        const size_t nb = bnd.size();
        for (const PlateauCut& c : pc)
        {
            size_t near = nb;
            for (size_t k = 1; k < nb; ++k)
                if (std::fabs (a.t[bnd[k].first] - a.t[c.i]) < c.rad
                    && (near == nb || std::fabs (a.t[bnd[k].first] - a.t[c.i]) < std::fabs (a.t[bnd[near].first] - a.t[c.i]))) near = k;
            if (near == nb) bnd.push_back ({ c.i, 1 });
            else if (bnd[near].second == 0 && c.shift < 2.0f * cfg.plateauSemis) bnd[near].second = 1;
        }
        std::sort (bnd.begin(), bnd.end());
    }

    std::vector<Seg> segs;
    for (size_t k = 0; k < bnd.size(); ++k)
    {
        const size_t sa = bnd[k].first, sb = k + 1 < bnd.size() ? bnd[k + 1].first : n;
        segs.push_back ({ sa, sb, 0.0, 0.0, 0.0f, bnd[k].second });
    }
    // max centre difference at which two neighbours count as the same note (by the kind of the
    // boundary at the start of `right`); < 0: never
    auto sameThr = [&cfg] (const Seg& right) {
        if (right.kind == 2) return -1.0f;
        const float p = 0.75f * cfg.splitSemis;
        if (right.kind == 0) return p;
        const float q = 0.7f * cfg.plateauSemis;
        return q < p ? q : p;
    };
    auto setTimes = [&] {
        for (size_t k = 0; k < segs.size(); ++k)
        {
            if (k == 0) segs[k].t0 = a.t[0] - halfHop;
            if (k + 1 == segs.size()) segs[k].t1 = a.t[n - 1] + halfHop;
            else
            {
                // default boundary: half way between the last point of k and the first of k+1
                const size_t b = segs[k + 1].a;
                const double bt = 0.5 * (a.t[b - 1] + a.t[b]);
                segs[k].t1 = bt; segs[k + 1].t0 = bt;
            }
        }
    };
    auto centres = [&] { for (Seg& s : segs) s.centre = centreOf (a, s.a, s.b); };

    setTimes();
    for (int pass = 0; pass < 4; ++pass)
    {
        centres();
        // ---- 2. merge too-short segments into the neighbour with the closer centre
        while (segs.size() > 1)
        {
            size_t shortest = segs.size();
            double shortLen = cfg.minNoteLength;
            for (size_t k = 0; k < segs.size(); ++k)
                if (segs[k].t1 - segs[k].t0 < shortLen) { shortLen = segs[k].t1 - segs[k].t0; shortest = k; }
            if (shortest == segs.size())
            {
                // a segment inside a smoothing ramp: lies between its neighbours and is not
                // longer than the box width there -> part of the transition, not a note
                for (size_t k = 1; k + 1 < segs.size() && shortest == segs.size(); ++k)
                {
                    const float lo = std::min (segs[k - 1].centre, segs[k + 1].centre), hi = std::max (segs[k - 1].centre, segs[k + 1].centre);
                    if (! (segs[k].centre > lo + 0.2f && segs[k].centre < hi - 0.2f)) continue;
                    const size_t sa = segs[k].a, sb = segs[k].b, len = sb - sa;
                    const float wmid = a.W[sa + len / 2];
                    if (segs[k].t1 - segs[k].t0 >= 0.6 * wmid + 0.02) continue;
                    float cmin = 1e9f, cmax = -1e9f;   // a ramp keeps moving in its middle half
                    for (size_t i = sa + len / 4; i < sb - len / 4; ++i) { cmin = std::min (cmin, a.C[i]); cmax = std::max (cmax, a.C[i]); }
                    if (cmax - cmin > 0.15f * (hi - lo)) shortest = k;
                }
            }
            if (shortest == segs.size()) break;
            size_t into;
            if (shortest == 0) into = 1;
            else if (shortest + 1 == segs.size()) into = shortest - 1;
            else
                into = std::fabs (segs[shortest - 1].centre - segs[shortest].centre)
                        <= std::fabs (segs[shortest + 1].centre - segs[shortest].centre) ? shortest - 1 : shortest + 1;
            const size_t lo = std::min (into, shortest), hi = std::max (into, shortest);
            segs[lo].b = segs[hi].b; segs[lo].t1 = segs[hi].t1;
            segs.erase (segs.begin() + (long) hi);
            segs[lo].centre = centreOf (a, segs[lo].a, segs[lo].b);
        }
        if (segs.size() == 1 && segs[0].t1 - segs[0].t0 < cfg.minNoteLength) return;

        // ---- 2a. neighbours at (almost) the same pitch are one note
        for (size_t k = 0; k + 1 < segs.size();)
        {
            if (std::fabs (segs[k].centre - segs[k + 1].centre) < sameThr (segs[k + 1]))
            {
                segs[k].b = segs[k + 1].b; segs[k].t1 = segs[k + 1].t1;
                segs.erase (segs.begin() + (long) (k + 1));
                segs[k].centre = centreOf (a, segs[k].a, segs[k].b);
            }
            else ++k;
        }

        // ---- 2b. neighbours that together are one clean vibrato cycle (or more) are one
        // note: catches wide vibrato whose oscillation was too short to be detected as a chain
        for (size_t k = 0; k + 1 < segs.size();)
        {
            if (segs[k + 1].kind == 2) { ++k; continue; }
            const NoteModel u = noteModel (a, segs[k].a, segs[k + 1].b, cfg, true);
            const double amp = std::hypot (u.sa, u.ca);
            const double dur = a.t[segs[k + 1].b - 1] - a.t[segs[k].a];
            // a plateau boundary is also undone by a smaller vibrato (a short note holds too few
            // cycles for the vibrato detector, and its crest / trough look like two levels)
            const bool vibPlateau = segs[k + 1].kind == 1 && u.vib && amp >= 0.06 && amp <= 1.4 && dur * u.w >= 1.5 * kPi
                                    && u.rms <= 0.08 && u.rms <= 0.35 * amp;
            if (vibPlateau || (u.vib && amp >= 0.25 && amp <= 1.4 && dur * u.w >= 2.0 * kPi && u.rms <= std::min (0.2, 0.3 * amp)))
            {
                segs[k].b = segs[k + 1].b; segs[k].t1 = segs[k + 1].t1;
                segs.erase (segs.begin() + (long) (k + 1));
                segs[k].centre = centreOf (a, segs[k].a, segs[k].b);
            }
            else ++k;
        }

        // ---- 3. move each boundary to the best L1 step fit between the two centres: the
        // position x minimising sum_{i<x} |L-mL| + sum_{i>=x} |L-mR| near the coarse boundary, where
        // mL/mR are the two notes' fitted models (centre + drift + vibrato sinusoid).
        // Robust to vibrato on either side (a box-mean crossing is biased by the vibrato phase).
        for (int it = 0; it < cfg.refineIterations; ++it)
        for (size_t k = 0; k + 1 < segs.size(); ++k)
        {
            Seg& Lf = segs[k]; Seg& Rt = segs[k + 1];
            if (Rt.kind == 2) continue;   // stays at the amplitude valley
            const size_t b0 = Rt.a;
            const double reach = 0.5 * std::max (a.W[b0 - 1], a.W[b0]) + 0.04;
            size_t lo = b0, hi = b0;
            while (lo > Lf.a + 1 && a.t[b0] - a.t[lo - 1] <= reach) --lo;
            while (hi + 1 < Rt.b && a.t[hi + 1] - a.t[b0] <= reach) ++hi;
            // cost(x) for x in [lo, hi]: the points [lo, hi) are assigned left of x or right of it
            const NoteModel mL = noteModel (a, Lf.a, Lf.b, cfg), mR = noteModel (a, Rt.a, Rt.b, cfg);
            double cost = 0.0;
            for (size_t i = lo; i < hi; ++i) cost += std::fabs (a.L[i] - mR.at (a.t[i]));
            double best = cost; size_t bx = lo;
            for (size_t x = lo + 1; x <= hi; ++x)
            {
                cost += std::fabs (a.L[x - 1] - mL.at (a.t[x - 1])) - std::fabs (a.L[x - 1] - mR.at (a.t[x - 1]));
                if (cost < best - 1e-9 || (std::fabs (cost - best) <= 1e-9 && x <= b0)) { best = cost; bx = x; }
            }
            Lf.b = bx; Rt.a = bx;
            const double bt = 0.5 * (a.t[bx - 1] + a.t[bx]);
            Lf.t1 = bt; Rt.t0 = bt;
        }
        centres();
        bool again = false;
        for (size_t k = 0; k < segs.size(); ++k)
        {
            if (segs[k].t1 - segs[k].t0 < cfg.minNoteLength) again = true;
            if (k + 1 < segs.size() && std::fabs (segs[k].centre - segs[k + 1].centre) < sameThr (segs[k + 1])) again = true;
        }
        if (! again) break;
    }
    // a last merge if refinement produced a short segment on the final pass
    for (size_t k = 0; k < segs.size() && segs.size() > 1;)
    {
        const bool same = k > 0 && std::fabs (segs[k].centre - segs[k - 1].centre) < sameThr (segs[k]);
        if (segs[k].t1 - segs[k].t0 >= cfg.minNoteLength && ! same) { ++k; continue; }
        const size_t into = k == 0 ? 1 : k - 1;
        const size_t lo = std::min (into, k), hi = std::max (into, k);
        segs[lo].b = segs[hi].b; segs[lo].t1 = segs[hi].t1;
        segs.erase (segs.begin() + (long) hi);
        segs[lo].centre = centreOf (a, segs[lo].a, segs[lo].b);
        k = 0;
    }

    // an onset scoop or a release fall at the edge of a track is part of the note it leads
    // into / out of, not a note of its own: short, mostly linear and moving a lot
    auto isEdgeRamp = [&] (const Seg& sg) {
        if (sg.b < sg.a + 4) return true;
        const double d = a.t[sg.b - 1] - a.t[sg.a];
        if (d > 0.3) return false;
        double sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0;
        const double tm = 0.5 * (a.t[sg.a] + a.t[sg.b - 1]);
        for (size_t i = sg.a; i < sg.b; ++i)
        {
            const double x = a.t[i] - tm, y = a.L[i];
            sx += x; sy += y; sxx += x * x; sxy += x * y; syy += y * y;
        }
        const double nn = (double) (sg.b - sg.a), vx = nn * sxx - sx * sx, vy = nn * syy - sy * sy;
        if (vx <= 1e-12 || vy <= 1e-12) return false;
        const double slope = (nn * sxy - sx * sy) / vx, r2 = (nn * sxy - sx * sy) * (nn * sxy - sx * sy) / (vx * vy);
        return std::fabs (slope) * d >= 0.5 && r2 >= 0.7;
    };
    while (segs.size() > 1 && isEdgeRamp (segs[0]))
    {
        segs[1].a = segs[0].a; segs[1].t0 = segs[0].t0;
        segs.erase (segs.begin());
    }
    while (segs.size() > 1 && isEdgeRamp (segs.back()))
    {
        Seg& prev = segs[segs.size() - 2];
        prev.b = segs.back().b; prev.t1 = segs.back().t1;
        segs.pop_back();
    }

    for (const Seg& s : segs)
    {
        Note nt;
        nt.start = s.t0; nt.end = s.t1;
        nt.originalCentre = s.centre;
        nt.editedPitch = s.centre;
        nt.curve.assign (pts.begin() + (long) s.a, pts.begin() + (long) s.b);
        out.push_back (std::move (nt));
    }
}

// Links frames into voice tracks: greedy nearest-pitch assignment within linkSemis,
// a track ends after gapTolerance without a matching pitch.
std::vector<std::vector<PitchPoint>> linkTracks (const CaptureFrame* f, size_t n, const SegmentationConfig& cfg)
{
    struct Open { size_t track; double lastT; float lastP; };
    std::vector<std::vector<PitchPoint>> tracks;
    std::vector<Open> open;
    const double gapEps = cfg.gapTolerance + 1e-7;
    for (size_t i = 0; i < n; ++i)
    {
        const CaptureFrame& fr = f[i];
        open.erase (std::remove_if (open.begin(), open.end(), [&] (const Open& o) { return fr.time - o.lastT > gapEps; }), open.end());
        struct Pair { float d; int o, p; };
        Pair pairs[32 * CaptureFrame::kMaxVoices]; int np = 0;
        for (int o = 0; o < (int) open.size() && o < 32; ++o)
            for (int p = 0; p < fr.count; ++p)
            {
                const float d = std::fabs (fr.midi[p] - open[(size_t) o].lastP);
                if (d <= cfg.linkSemis) pairs[np++] = { d, o, p };
            }
        std::sort (pairs, pairs + np, [] (const Pair& x, const Pair& y) { return x.d < y.d || (x.d == y.d && (x.o < y.o || (x.o == y.o && x.p < y.p))); });
        bool usedO[32] {}, usedP[CaptureFrame::kMaxVoices] {};
        for (int k = 0; k < np; ++k)
        {
            const Pair& pr = pairs[k];
            if (usedO[pr.o] || usedP[pr.p]) continue;
            usedO[pr.o] = usedP[pr.p] = true;
            Open& o = open[(size_t) pr.o];
            tracks[o.track].push_back ({ fr.time, fr.midi[pr.p], fr.amp[pr.p] });
            o.lastT = fr.time; o.lastP = fr.midi[pr.p];
        }
        for (int p = 0; p < fr.count; ++p)
            if (! usedP[p])
            {
                tracks.emplace_back();
                tracks.back().push_back ({ fr.time, fr.midi[p], fr.amp[p] });
                open.push_back ({ tracks.size() - 1, fr.time, fr.midi[p] });
            }
    }
    return tracks;
}

// Assigns lanes (voices) to time-sorted notes by order-preserving voice leading.
struct LaneState { double lastEnd; float lastPitch; };

void assignLanes (std::vector<Note>& nts, std::vector<LaneState>& lanes)
{
    std::sort (nts.begin(), nts.end(), [] (const Note& x, const Note& y) { return x.start < y.start || (x.start == y.start && x.originalCentre < y.originalCentre); });
    const float kNewLane = 100.0f;
    for (size_t g = 0; g < nts.size();)
    {
        size_t ge = g + 1;
        while (ge < nts.size() && nts[ge].start - nts[g].start <= 0.03) ++ge;
        std::vector<size_t> grp;
        for (size_t i = g; i < ge; ++i) grp.push_back (i);
        std::sort (grp.begin(), grp.end(), [&] (size_t x, size_t y) { return nts[x].originalCentre < nts[y].originalCentre; });
        std::vector<int> freeL;
        for (int l = 0; l < (int) lanes.size(); ++l)
            if (lanes[(size_t) l].lastEnd <= nts[g].start + 0.03) freeL.push_back (l);
        std::sort (freeL.begin(), freeL.end(), [&] (int x, int y) { return lanes[(size_t) x].lastPitch < lanes[(size_t) y].lastPitch || (lanes[(size_t) x].lastPitch == lanes[(size_t) y].lastPitch && x < y); });
        const size_t K = grp.size(), M = freeL.size();
        std::vector<float> dp ((K + 1) * (M + 1), 0.0f);
        std::vector<uint8_t> how ((K + 1) * (M + 1), 0); // 1 skip lane, 2 new lane, 3 match
        auto at = [&] (size_t i, size_t j) -> float& { return dp[i * (M + 1) + j]; };
        for (size_t i = 0; i <= K; ++i)
            for (size_t j = 0; j <= M; ++j)
            {
                if (i == 0 && j == 0) continue;
                float best = 1e30f; uint8_t h = 0;
                if (j > 0 && at (i, j - 1) < best) { best = at (i, j - 1); h = 1; }
                if (i > 0 && at (i - 1, j) + kNewLane < best) { best = at (i - 1, j) + kNewLane; h = 2; }
                if (i > 0 && j > 0)
                {
                    const LaneState& L = lanes[(size_t) freeL[j - 1]];
                    const double age = nts[grp[i - 1]].start - L.lastEnd;
                    const float c = std::fabs (nts[grp[i - 1]].originalCentre - L.lastPitch)
                                    + (float) std::min (1.0, std::max (0.0, age)) * 0.5f;
                    if (at (i - 1, j - 1) + c < best) { best = at (i - 1, j - 1) + c; h = 3; }
                }
                at (i, j) = best; how[i * (M + 1) + j] = h;
            }
        std::vector<int> laneOf (K, -1);
        for (size_t i = K, j = M; i > 0 || j > 0;)
        {
            const uint8_t h = how[i * (M + 1) + j];
            if (h == 1) --j;
            else if (h == 2) { --i; }
            else { laneOf[i - 1] = freeL[j - 1]; --i; --j; }
        }
        for (size_t k = 0; k < K; ++k)
        {
            if (laneOf[k] < 0) { lanes.push_back ({ -kInf, 0.0f }); laneOf[k] = (int) lanes.size() - 1; }
            Note& nt = nts[grp[k]];
            nt.voice = laneOf[k];
            lanes[(size_t) laneOf[k]] = { nt.end, nt.originalCentre };
        }
        g = ge;
    }
}

// ---------------------------------------------------------------------------------------
//  Note analysis (Melodyne-style): stable portion, pitch centre ("flat line"), drift curve,
//  vibrato. See analyseNote() for the pipeline.
// ---------------------------------------------------------------------------------------

// Least squares y ~ c0 + c1 dt + c2 dt^2 + a sin(w dt) + b cos(w dt) over [i0, i1), dt = t - tm,
// for the K rates f0 + k df (one pass; e^{i w dt} advanced by rotations). Returns the best rate.
struct RateFit { double f = 0.0, a = 0.0, b = 0.0, sse = 1e300, sseNoVib = 1e300; };

RateFit scanRates (const std::vector<double>& t, const std::vector<double>& y, size_t i0, size_t i1, double tm,
                   double f0, double df, int K, bool quad)
{
    constexpr int kMaxK = 32;
    K = std::clamp (K, 1, kMaxK);
    RateFit best;
    double P[5] = {}, Y[3] = {}, Syy = 0.0;
    double acc[kMaxK][11] = {};
    for (size_t i = i0; i < i1; ++i)
    {
        const double dt = t[i] - tm, v = y[i], d2 = dt * dt;
        P[0] += 1; P[1] += dt; P[2] += d2; P[3] += d2 * dt; P[4] += d2 * d2;
        Y[0] += v; Y[1] += dt * v; Y[2] += d2 * v; Syy += v * v;
        double zr = std::cos (2.0 * kPi * f0 * dt), zi = std::sin (2.0 * kPi * f0 * dt);
        const double dr = std::cos (2.0 * kPi * df * dt), di = std::sin (2.0 * kPi * df * dt);
        for (int k = 0; k < K; ++k)
        {
            double* q = acc[k];
            q[0] += zi; q[1] += zr; q[2] += dt * zi; q[3] += dt * zr; q[4] += d2 * zi; q[5] += d2 * zr;
            q[6] += zi * zi; q[7] += zi * zr; q[8] += zr * zr; q[9] += v * zi; q[10] += v * zr;
            const double nr = zr * dr - zi * di;
            zi = zr * di + zi * dr; zr = nr;
        }
    }
    if (P[0] < 6) return best;
    // parameters: c0, c1, [c2], a, b
    const int np = quad ? 3 : 2;
    {
        double M[9], r[3], x[3];
        for (int i = 0; i < np; ++i) { r[i] = Y[i]; for (int j = 0; j < np; ++j) M[i * np + j] = P[i + j]; }
        double e = Syy - Y[0] * Y[0] / P[0];
        if (solveN (M, r, x, np)) { e = Syy; for (int i = 0; i < np; ++i) e -= x[i] * Y[i]; }
        best.sseNoVib = std::max (0.0, e);
    }
    for (int k = 0; k < K; ++k)
    {
        const double* q = acc[k];
        const int n = np + 2;
        const double qs[3] = { q[0], q[2], q[4] }, qc[3] = { q[1], q[3], q[5] };
        double M[25], r0[5], r[5], x[5];
        for (int i = 0; i < np; ++i)
        {
            for (int j = 0; j < np; ++j) M[i * n + j] = P[i + j];
            M[i * n + np] = M[np * n + i] = qs[i];
            M[i * n + np + 1] = M[(np + 1) * n + i] = qc[i];
            r0[i] = Y[i];
        }
        M[np * n + np] = q[6]; M[np * n + np + 1] = M[(np + 1) * n + np] = q[7]; M[(np + 1) * n + np + 1] = q[8];
        r0[np] = q[9]; r0[np + 1] = q[10];
        for (int j = 0; j < n; ++j) r[j] = r0[j];
        if (! solveN (M, r, x, n)) continue;
        double sse = Syy;
        for (int j = 0; j < n; ++j) sse -= x[j] * r0[j];
        if (sse < best.sse) { best.sse = std::max (0.0, sse); best.f = f0 + df * k; best.a = x[np]; best.b = x[np + 1]; }
    }
    return best;
}

// Coarse-to-fine rate search in [fLo, fHi]; ok when the sinusoid is a real vibrato.
struct Vib { bool ok = false; double f = 0.0, a = 0.0, b = 0.0, tm = 0.0; double depth() const { return std::hypot (a, b); } };

Vib fitVibrato (const std::vector<double>& t, const std::vector<double>& y, size_t i0, size_t i1, double fLo, double fHi)
{
    Vib v;
    if (i1 < i0 + 12) return v;
    const double span = t[i1 - 1] - t[i0];
    v.tm = 0.5 * (t[i0] + t[i1 - 1]);
    double df = 0.25;
    int K = std::max (1, (int) std::lround ((fHi - fLo) / df) + 1);
    if (K > 32) { K = 32; df = (fHi - fLo) / 31.0; }
    const bool quad = span >= 0.6;   // slow curvature only matters over longer spans
    RateFit r = scanRates (t, y, i0, i1, v.tm, fLo, df, K, quad);
    for (double fine : { 0.05, 0.01 })
    {
        if (r.sse >= 1e300) break;
        // Plain value arithmetic: MSVC 19.5x miscompiled the std::clamp/std::max-of-temporaries form here.
        const double hiLim = fHi - 10.0 * fine > fLo ? fHi - 10.0 * fine : fLo;
        double lo = r.f - 5.0 * fine;
        if (lo < fLo) lo = fLo;
        if (lo > hiLim) lo = hiLim;
        const RateFit r2 = scanRates (t, y, i0, i1, v.tm, lo, fine, 11, quad);
        if (r2.sse <= r.sse) r = r2;
    }
    if (r.sse >= 1e300) return v;
    v.f = r.f; v.a = r.a; v.b = r.b;
    const double A = v.depth();
    v.ok = A >= 0.05 && A <= 1.6 && span * v.f >= 0.6 && r.sseNoVib > 0.0 && r.sse <= 0.6 * r.sseNoVib;
    return v;
}

// Hinge fit at one end of a note: the points are given in order from the note edge inwards
// (tau = distance from the edge, >= 0). Model: a linear ramp on the first p points that joins,
// at the knee tau_p, a stable part (level + slope [+ vibrato sinusoid]). With vibrato two
// variants compete: the sinusoid only on the stable part, or on the ramp too. The knee minimising
// the squared error is chosen (all candidates in O(1) each via prefix sums); it counts as a
// ramp when the ramp's excursion at the edge is >= thr and it explains enough of the error.
struct Hinge { bool ramp = false; size_t knee = 0; double excursion = 0.0; };

Hinge fitHinge (const std::vector<double>& tau, const std::vector<double>& y, const std::vector<double>& sn,
                const std::vector<double>& cs, size_t m, bool vib, double thr)
{
    Hinge h;
    if (m < 12) return h;
    // prefix sums: 0:1 1:t 2:tt 3:y 4:ty 5:yy 6:s 7:c 8:ts 9:tc 10:ss 11:sc 12:cc 13:ys 14:yc
    static constexpr int Q = 15;
    std::vector<std::array<double, Q>> S (m + 1);
    S[0].fill (0.0);
    for (size_t i = 0; i < m; ++i)
    {
        const double tt = tau[i], v = y[i], a = vib ? sn[i] : 0.0, b = vib ? cs[i] : 0.0;
        const double d[Q] = { 1, tt, tt * tt, v, tt * v, v * v, a, b, tt * a, tt * b, a * a, a * b, b * b, v * a, v * b };
        for (int q = 0; q < Q; ++q) S[i + 1][(size_t) q] = S[i][(size_t) q] + d[q];
    }
    const auto& T = S[m];
    auto sse = [&] (size_t p, double& slope, bool vibOnRamp) -> double {
        const auto& R = S[p];
        double F[Q];
        for (int q = 0; q < Q; ++q) F[q] = T[(size_t) q] - R[(size_t) q];
        const double K = tau[p];
        const double ru = R[1] - R[0] * K, ruu = R[2] - 2 * K * R[1] + R[0] * K * K, ruy = R[4] - K * R[3];
        const double fu = F[1] - F[0] * K, fuu = F[2] - 2 * K * F[1] + F[0] * K * K, fuy = F[4] - K * F[3];
        const double fus = F[8] - K * F[6], fuc = F[9] - K * F[7];
        // parameters: r, d, s(ramp), a, b. The sinusoid sums run over the stable part, or over
        // the whole window when it also rides on the ramp.
        const double* V = vibOnRamp ? T.data() : F;
        const double rus = vibOnRamp ? R[8] - K * R[6] : 0.0, ruc = vibOnRamp ? R[9] - K * R[7] : 0.0;
        const double full[25] = { T[0], fu, ru, V[6], V[7],
                                  fu, fuu, 0, fus, fuc,
                                  ru, 0, ruu, rus, ruc,
                                  V[6], fus, rus, V[10], V[11],
                                  V[7], fuc, ruc, V[11], V[12] };
        const double rhs[5] = { T[3], fuy, ruy, V[13], V[14] };
        int idx[5], n = 0;
        idx[n++] = 0; idx[n++] = 1;
        if (p >= 2) idx[n++] = 2;
        if (vib) { idx[n++] = 3; idx[n++] = 4; }
        double M[25], r[5], x[5];
        for (int i = 0; i < n; ++i) { r[i] = rhs[idx[i]]; for (int j = 0; j < n; ++j) M[i * n + j] = full[idx[i] * 5 + idx[j]]; }
        if (! solveN (M, r, x, n)) return 1e300;
        double e = T[5];
        for (int i = 0; i < n; ++i) e -= x[i] * rhs[idx[i]];
        slope = p >= 2 ? x[2] : 0.0;
        return std::max (0.0, e);
    };
    double slope0 = 0.0;
    const double e0 = sse (0, slope0, false);
    const size_t pmin = 3, pmax = m - std::max<size_t> (8, (size_t) (0.3 * (double) m));
    if (pmax < pmin || e0 >= 1e300) return h;
    double best = 1e300, bestSlope = 0.0; size_t bp = 0;
    auto tryKnee = [&] (size_t p) {
        for (int variant = 0; variant < (vib ? 2 : 1); ++variant)
        {
            double sl = 0.0;
            const double e = sse (p, sl, variant == 1);
            if (e < best) { best = e; bp = p; bestSlope = sl; }
        }
    };
    // coarse grid, then every candidate around the coarse optimum
    const size_t step = std::max<size_t> (1, (pmax - pmin) / 24);
    for (size_t p = pmin; p <= pmax; p += step) tryKnee (p);
    if (step > 1 && best < 1e300)
    {
        const size_t c = bp, lo = c > pmin + step ? c - step : pmin, hi = std::min (pmax, c + step);
        for (size_t p = lo; p <= hi; ++p) if (p != c) tryKnee (p);
    }
    if (best >= 1e300) return h;
    h.excursion = std::fabs (bestSlope) * (tau[bp] - tau[0]);
    // a ramp must explain a good part of the error and leave a well-fitting stable part
    // (an unmodelled vibrato half-cycle at the edge looks like a ramp but leaves a large residual)
    h.ramp = h.excursion >= thr && e0 - best >= 0.25 * e0 && std::sqrt (best / (double) m) <= 0.3 * h.excursion;
    h.knee = bp;
    return h;
}

// Weighted median (weights > 0).
double weightedMedian (std::vector<std::pair<double, double>>& vw)
{
    if (vw.empty()) return 0.0;
    std::sort (vw.begin(), vw.end());
    double tot = 0.0;
    for (const auto& p : vw) tot += p.second;
    double acc = 0.0;
    for (const auto& p : vw) { acc += p.second; if (acc >= 0.5 * tot) return p.first; }
    return vw.back().first;
}

void analyseNoteImpl (Note& nt, const SegmentationConfig& cfg)
{
    const std::vector<PitchPoint>& cv = nt.curve;
    const size_t n = cv.size();
    nt.peakAmp = 0.0f;
    for (const PitchPoint& p : cv) nt.peakAmp = std::max (nt.peakAmp, p.amp);
    nt.vibratoDepthCents = 0.0f; nt.vibratoRateHz = 0.0f;
    nt.drift.clear();
    const double len = nt.end - nt.start;
    auto middle60 = [&] { nt.stableStart = nt.start + 0.2 * len; nt.stableEnd = nt.end - 0.2 * len; };
    if (n == 0) { middle60(); return; }

    std::vector<double> t (n), raw (n), L (n), w (n);
    for (size_t i = 0; i < n; ++i) { t[i] = cv[i].time; raw[i] = cv[i].midi; }
    for (size_t i = 0; i < n; ++i)
    {
        float v5[5]; int k = 0;
        const size_t lo = i >= 2 ? i - 2 : 0, hi = std::min (n - 1, i + 2);
        for (size_t j = lo; j <= hi; ++j) v5[k++] = cv[j].midi;
        for (int x = 1; x < k; ++x)
            for (int y = x; y > 0 && v5[y - 1] > v5[y]; --y) std::swap (v5[y - 1], v5[y]);
        L[i] = v5[k / 2];
    }
    for (size_t i = 0; i < n; ++i) w[i] = nt.peakAmp > 0.0f ? (double) cv[i].amp : 1.0;

    const double tf = t[0], tl = t[n - 1], dur = tl - tf;
    std::vector<double> vib (n, 0.0);   // fitted vibrato sinusoid inside the stable part
    size_t s0 = 0, s1 = n;              // stable points [s0, s1)
    bool rampOn = false, rampOff = false;

    if (n >= 12 && dur > 0.0)
    {
        // ---- 1. global vibrato rate on the trimmed core (at most the central 1.2 s)
        const double trim = std::min (0.04, 0.15 * dur);
        double ca = tf + trim, cb = tl - trim;
        if (cb - ca > 1.2) { const double mid = 0.5 * (ca + cb); ca = mid - 0.6; cb = mid + 0.6; }
        auto idxAt = [&] (double x) { return (size_t) (std::lower_bound (t.begin(), t.end(), x) - t.begin()); };
        Vib g = fitVibrato (t, L, idxAt (ca), idxAt (cb + 1e-9), 3.5, 8.5);
        if (! g.ok)   // ramps may spoil the fit of a short core: try the middle 60%
            g = fitVibrato (t, L, idxAt (tf + 0.2 * dur), idxAt (tl - 0.2 * dur + 1e-9), 3.5, 8.5);

        // ---- 2. onset / release ramps (hinge fits), twice: the second pass uses the rate
        // refitted on the stable part and keeps each window clear of the other end's ramp
        const double Wd = std::min (cfg.rampWindow, 0.6 * dur), thr = cfg.rampCents / 100.0;
        std::vector<double> tau, yy, sn, cs;
        for (int pass = 0; pass < 2; ++pass)
        {
            const size_t limOn = rampOff ? s1 : n, limOff = rampOn ? s0 : 0;
            const double wv = 2.0 * kPi * g.f;
            // onset
            {
                tau.clear(); yy.clear(); sn.clear(); cs.clear();
                for (size_t i = 0; i < limOn && t[i] - tf <= Wd; ++i)
                {
                    tau.push_back (t[i] - tf); yy.push_back (L[i]);
                    sn.push_back (std::sin (wv * (t[i] - tf))); cs.push_back (std::cos (wv * (t[i] - tf)));
                }
                const Hinge h = fitHinge (tau, yy, sn, cs, tau.size(), g.ok, thr);
                rampOn = h.ramp; s0 = h.ramp ? h.knee : 0;
            }
            // release (points from the end backwards)
            {
                tau.clear(); yy.clear(); sn.clear(); cs.clear();
                for (size_t i = n; i-- > limOff && tl - t[i] <= Wd;)
                {
                    tau.push_back (tl - t[i]); yy.push_back (L[i]);
                    sn.push_back (std::sin (wv * (t[i] - tf))); cs.push_back (std::cos (wv * (t[i] - tf)));
                }
                const Hinge h = fitHinge (tau, yy, sn, cs, tau.size(), g.ok, thr);
                rampOff = h.ramp; s1 = h.ramp ? n - h.knee : n;
            }
            if (s1 <= s0 + 1) { rampOn = rampOff = false; s0 = 0; s1 = n; }
            if (pass == 0 && ! rampOn && ! rampOff) break;   // nothing to refine
            if (pass == 0 && s1 > s0 + 12)
            {
                size_t a0 = s0, a1 = s1;   // at most the central 1.2 s of the stable part
                if (t[a1 - 1] - t[a0] > 1.2)
                {
                    const double mid = 0.5 * (t[a0] + t[a1 - 1]);
                    a0 = idxAt (mid - 0.6); a1 = idxAt (mid + 0.6);
                }
                const Vib g2 = g.ok ? fitVibrato (t, L, a0, a1, std::max (3.0, g.f - 0.5), std::min (9.0, g.f + 0.5))
                                    : fitVibrato (t, L, a0, a1, 3.5, 8.5);
                if (g2.ok) g = g2;
            }
        }
    }

    nt.stableStart = rampOn ? std::max (nt.start, t[s0]) : nt.start;
    nt.stableEnd = rampOff ? std::min (nt.end, t[s1 - 1]) : nt.end;
    if (nt.stableEnd - nt.stableStart < std::max (0.2 * len, 0.02))
    {
        middle60();
        s0 = (size_t) (std::lower_bound (t.begin(), t.end(), nt.stableStart) - t.begin());
        s1 = (size_t) (std::upper_bound (t.begin(), t.end(), nt.stableEnd) - t.begin());
        if (s1 <= s0) { s0 = 0; s1 = n; }
    }

    // ---- 3. vibrato inside the stable part: local fits on windows of <= 0.8 s
    auto stableVibrato = [&] {
    std::fill (vib.begin(), vib.end(), 0.0);
    nt.vibratoDepthCents = 0.0f; nt.vibratoRateHz = 0.0f;
    double depthSum = 0.0, rateSum = 0.0, wSum = 0.0;
    if (s1 > s0 + 12)
    {
        const double span = t[s1 - 1] - t[s0];
        const int nw = std::max (1, (int) std::ceil (span / 0.8));
        size_t a = s0;
        for (int k = 0; k < nw; ++k)
        {
            const double tEnd = t[s0] + span * (double) (k + 1) / nw;
            size_t b = k + 1 == nw ? s1 : (size_t) (std::upper_bound (t.begin() + (long) a, t.begin() + (long) s1, tEnd) - t.begin());
            const Vib v = fitVibrato (t, L, a, b, 3.5, 8.5);
            if (v.ok)
            {
                const double wv = 2.0 * kPi * v.f;
                for (size_t i = a; i < b; ++i) vib[i] = v.a * std::sin (wv * (t[i] - v.tm)) + v.b * std::cos (wv * (t[i] - v.tm));
                const double cnt = (double) (b - a);
                depthSum += v.depth() * cnt; rateSum += v.f * cnt;
            }
            wSum += (double) (b - a);
            a = b;
        }
    }
    if (depthSum > 0.0 && wSum > 0.0)
    {
        // report only if most of the stable part vibrates
        double vibPts = 0.0;
        for (size_t i = s0; i < s1; ++i) if (vib[i] != 0.0) vibPts += 1.0;
        if (vibPts >= 0.5 * wSum)
        {
            nt.vibratoDepthCents = (float) (100.0 * depthSum / vibPts);
            nt.vibratoRateHz = (float) (rateSum / vibPts);
        }
    }
    };
    stableVibrato();

    // ---- 3b. eased ramps: the hinge knee of a curved approach lies where the curve bends,
    // still short of settling. Move each detected knee inwards while the vibrato-compensated
    // pitch (3-point median) deviates from the local stable level (median over the next
    // 40..200 ms) by more than half the ramp threshold; at most a quarter of the stable part.
    if (rampOn || rampOff)
    {
        const double thrIn = 0.5 * cfg.rampCents / 100.0;
        auto V = [&] (size_t i) { return L[i] - vib[i]; };
        auto med3 = [&] (size_t i) { double d[3] = { V (i - 1), V (i), V (i + 1) }; std::sort (d, d + 3); return d[1]; };
        auto level = [&] (double ta, double tb) {
            std::vector<double> v;
            for (size_t i = s0; i < s1; ++i) if (t[i] >= ta && t[i] <= tb) v.push_back (V (i));
            if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
            std::nth_element (v.begin(), v.begin() + (long) (v.size() / 2), v.end());
            return v[v.size() / 2];
        };
        const size_t maxMove = (s1 - s0) / 4;
        if (rampOn && s0 > 0)
        {
            const double ref = level (t[s0] + 0.04, t[s0] + 0.20);
            for (size_t k = 0; k < maxMove && s0 + 2 < s1 && std::isfinite (ref) && std::fabs (med3 (s0) - ref) > thrIn; ++k) ++s0;
        }
        if (rampOff && s1 < n)
        {
            const double ref = level (t[s1 - 1] - 0.20, t[s1 - 1] - 0.04);
            for (size_t k = 0; k < maxMove && s1 > s0 + 3 && std::isfinite (ref) && std::fabs (med3 (s1 - 1) - ref) > thrIn; ++k) --s1;
        }
        if (rampOn) nt.stableStart = std::max (nt.start, t[s0]);
        if (rampOff) nt.stableEnd = std::min (nt.end, t[s1 - 1]);
    }

    // ---- 4. centre: amplitude-weighted, vibrato-compensated, stable part only; weighted median
    // then weighted mean of the values within half a semitone of it (rejects glitches)
    auto centre = [&] {
        std::vector<std::pair<double, double>> vw;
        double wt = 0.0;
        for (size_t i = s0; i < s1; ++i) wt += w[i];
        for (size_t i = s0; i < s1; ++i) vw.push_back ({ raw[i] - vib[i], wt > 0.0 ? std::max (w[i], 1e-9) : 1.0 });
        const double med = weightedMedian (vw);
        double sx = 0.0, sw = 0.0;
        for (const auto& p : vw) if (std::fabs (p.first - med) <= 0.5) { sx += p.first * p.second; sw += p.second; }
        nt.originalCentre = (float) (sw > 0.0 ? sx / sw : med);
    };
    centre();

    // ---- 4b. "nothing stable": if most of the supposedly stable part is further than the ramp
    // threshold from the centre (e.g. a pure rise and fall), use the middle 60% instead
    if (s1 > s0 && ! (nt.stableStart == nt.start + 0.2 * len && nt.stableEnd == nt.end - 0.2 * len))
    {
        // ... or if a short leftover between two ramps still moves a lot (10..90% range)
        size_t near = 0;
        std::vector<double> v;
        for (size_t i = s0; i < s1; ++i)
        {
            v.push_back (L[i] - vib[i]);
            if (std::fabs (v.back() - nt.originalCentre) <= cfg.rampCents / 100.0) ++near;
        }
        std::sort (v.begin(), v.end());
        const double range = v[(v.size() * 9) / 10 - (v.size() >= 10 ? 1 : 0)] - v[v.size() / 10];
        const bool shortMoving = nt.stableEnd - nt.stableStart < 0.4 * len && range > 2.0 * cfg.rampCents / 100.0;
        const bool tooShort = nt.stableEnd - nt.stableStart < std::max (0.2 * len, 0.02);   // e.g. after 3b
        if (2 * near < s1 - s0 || shortMoving || tooShort)
        {
            middle60();
            s0 = (size_t) (std::lower_bound (t.begin(), t.end(), nt.stableStart) - t.begin());
            s1 = (size_t) (std::upper_bound (t.begin(), t.end(), nt.stableEnd) - t.begin());
            if (s1 <= s0) { s0 = 0; s1 = n; }
            stableVibrato();
            centre();
        }
    }


    // ---- 5. drift: vibrato-compensated pitch (L minus the fitted sinusoid), box over one
    // vibrato period (or driftNoVibrato), then a driftSmooth box, sampled every kDriftStep
    {
        std::vector<double> V (n), B (n), P (n + 1, 0.0);
        for (size_t i = 0; i < n; ++i) V[i] = L[i] - vib[i];
        auto boxMean = [&] (const std::vector<double>& src, double c, double width, size_t nearest) {
            const double lo = c - 0.5 * width, hi = c + 0.5 * width;
            const size_t a = (size_t) (std::lower_bound (t.begin(), t.end(), lo) - t.begin());
            const size_t b = (size_t) (std::upper_bound (t.begin(), t.end(), hi) - t.begin());
            if (b <= a) return src[std::min (nearest, n - 1)];
            return (P[b] - P[a]) / (double) (b - a);
        };
        const double W1 = nt.vibratoRateHz > 0.0f ? 1.0 / nt.vibratoRateHz : cfg.driftNoVibrato;
        for (size_t i = 0; i < n; ++i) P[i + 1] = P[i] + V[i];
        for (size_t i = 0; i < n; ++i) B[i] = boxMean (V, t[i], W1, i);
        for (size_t i = 0; i < n; ++i) P[i + 1] = P[i] + B[i];
        const size_t N = dur > 0.0 ? (size_t) std::ceil (dur / kDriftStep - 1e-9) + 1 : 1;
        nt.drift.reserve (N);
        size_t near = 0;
        for (size_t k = 0; k < N; ++k)
        {
            const double g = tf + (double) k * kDriftStep;
            while (near + 1 < n && t[near + 1] <= g) ++near;
            const float v = quantPitch ((float) boxMean (B, g, cfg.driftSmooth, near));
            nt.drift.push_back ({ g, v, curveAmpAt (cv, g) });
        }
    }
}

// ---- binary helpers -------------------------------------------------------------------
struct Writer
{
    std::string s;
    void u8 (uint8_t v) { s.push_back ((char) v); }
    void var (uint64_t v) { while (v >= 0x80) { u8 ((uint8_t) (v | 0x80)); v >>= 7; } u8 ((uint8_t) v); }
    void svar (int64_t v) { var (((uint64_t) v << 1) ^ (uint64_t) (v >> 63)); }
    void u64 (uint64_t v) { for (int i = 0; i < 8; ++i) u8 ((uint8_t) (v >> (8 * i))); }
    void f64 (double d) { uint64_t v; std::memcpy (&v, &d, 8); u64 (v); }
    void f32 (float f) { uint32_t v; std::memcpy (&v, &f, 4); for (int i = 0; i < 4; ++i) u8 ((uint8_t) (v >> (8 * i))); }
};

struct Reader
{
    const unsigned char* p; const unsigned char* e; bool ok = true;
    uint8_t u8() { if (p >= e) { ok = false; return 0; } return *p++; }
    uint64_t var()
    {
        uint64_t v = 0;
        for (int sh = 0; sh < 64; sh += 7)
        {
            const uint8_t b = u8();
            v |= (uint64_t) (b & 0x7f) << sh;
            if ((b & 0x80) == 0) return v;
        }
        ok = false; return 0;
    }
    int64_t svar() { const uint64_t v = var(); return (int64_t) (v >> 1) ^ -(int64_t) (v & 1); }
    uint64_t u64() { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t) u8() << (8 * i); return v; }
    double f64() { const uint64_t v = u64(); double d; std::memcpy (&d, &v, 8); return d; }
    float f32() { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t) u8() << (8 * i); float f; std::memcpy (&f, &v, 4); return f; }
};

constexpr char kMagic[4] = { 'P', 'T', 'N', 'S' };
constexpr uint8_t kVersion = 5;

} // namespace

// =======================================================================================

void analyseNote (Note& note, const SegmentationConfig& cfg) { analyseNoteImpl (note, cfg); }

SegmentationConfig effectiveConfig (const SegmentationConfig& cfg)
{
    SegmentationConfig e = cfg;
    float d = cfg.detail;
    if (! (d >= 0.0f)) d = 0.0f;   // also NaN
    if (d > 1.0f) d = 1.0f;
    e.detail = d;
    const double g = 0.5 - (double) d;
    if (g == 0.0) return e;
    const double fSplit = std::exp2 (0.6 * g);
    e.splitSemis = (float) ((double) cfg.splitSemis * fSplit);
    e.minNoteLength = cfg.minNoteLength * fSplit;
    e.plateauSemis = (float) ((double) cfg.plateauSemis * std::exp2 (2.0 * g));
    e.plateauHold = cfg.plateauHold * std::exp2 (g);
    e.ampDipDb = (float) ((double) cfg.ampDipDb * std::exp2 (1.4 * g));
    return e;
}

float estimateCentre (const std::vector<PitchPoint>& curve, const SegmentationConfig& cfg)
{
    if (curve.empty()) return 0.0f;
    Note nt;
    nt.start = curve.front().time; nt.end = curve.back().time;
    nt.curve = curve;
    analyseNoteImpl (nt, cfg);
    return nt.originalCentre;
}

int8_t encodeLevel (float x)
{
    if (! std::isfinite (x)) return 0;
    const double m = std::fabs ((double) x);
    if (m < std::exp2 (-14.0 - 0.5 / kLevelSteps)) return 0;
    const long q = std::lround ((std::log2 (m) + 14.0) * kLevelSteps) + 1;
    const int c = (int) std::clamp (q, 1L, 127L);
    return (int8_t) (x < 0.0f ? -c : c);
}

float decodeLevel (int8_t code) { return decodeFast (code); }

NoteSession::NoteSession (SegmentationConfig cfg) : cfg_ (cfg) {}
NoteSession::~NoteSession() = default;
NoteSession::NoteSession (const NoteSession& o) { *this = o; }
NoteSession& NoteSession::operator= (const NoteSession& o)
{
    if (this == &o) return *this;
    OverrideStore* keep = store_;
    cfg_ = o.cfg_; frames_ = o.frames_; notes_ = o.notes_; nextId_ = o.nextId_;
    wave_ = o.wave_; waveValid_ = o.waveValid_; waveTakeOpen_ = false; waveTakeLast_ = 0;
    // Revisions only ever grow: an object that is assigned another session (e.g. the Note Editor's
    // working copy loading another ARA clip) must look changed to whoever compares them.
    revision_ = std::max (revision_, o.revision_) + 1; tableVersion_ = o.tableVersion_; dirty_ = o.dirty_;
    dirty0_ = o.dirty0_; dirty1_ = o.dirty1_; takeOpen_ = false; takeLast_ = 0.0;
    tableDirty_ = true; store_ = keep; // a copy never publishes into the source's store
    materialRevision_ = std::max (materialRevision_, o.materialRevision_) + 1;
    coverage_ = o.coverage_; coverageRevision_ = std::max (coverageRevision_, o.coverageRevision_) + 1;
    return *this;
}

// ---------------------------------------------------------------------------------------
//  Capture ingest
// ---------------------------------------------------------------------------------------
void NoteSession::replaceFrames (const CaptureFrame* f, size_t n, double lo, bool loExclusive)
{
    const double hi = f[n - 1].time;
    auto cmpT = [] (const CaptureFrame& x, double t) { return x.time < t; };
    auto a = loExclusive ? std::upper_bound (frames_.begin(), frames_.end(), lo, [] (double t, const CaptureFrame& x) { return t < x.time; })
                         : std::lower_bound (frames_.begin(), frames_.end(), lo, cmpT);
    auto b = std::upper_bound (frames_.begin(), frames_.end(), hi, [] (double t, const CaptureFrame& x) { return t < x.time; });
    if (b < a) b = a;
    const size_t ia = (size_t) (a - frames_.begin());
    const size_t oldN = (size_t) (b - a);
    if (n >= oldN)
    {
        std::copy (f, f + oldN, frames_.begin() + (long) ia);
        frames_.insert (frames_.begin() + (long) (ia + oldN), f + oldN, f + n);
    }
    else
    {
        std::copy (f, f + n, frames_.begin() + (long) ia);
        frames_.erase (frames_.begin() + (long) (ia + n), frames_.begin() + (long) (ia + oldN));
    }
}

void NoteSession::markDirty (double t0, double t1)
{
    if (! dirty_) { dirty0_ = t0; dirty1_ = t1; dirty_ = true; }
    else { dirty0_ = std::min (dirty0_, t0); dirty1_ = std::max (dirty1_, t1); }
}

void NoteSession::addFrames (const CaptureFrame* in, size_t count)
{
    std::vector<CaptureFrame> q;
    for (size_t i = 0; i < count;)
    {
        size_t j = i + 1;
        while (j < count && in[j].time >= in[j - 1].time && in[j].time - in[j - 1].time <= cfg_.takeGap) ++j;
        q.assign (in + i, in + j);
        for (CaptureFrame& f : q)
        {
            f.time = quantTime (f.time);
            f.count = std::clamp (f.count, 0, CaptureFrame::kMaxVoices);
            int m = 0;
            for (int k = 0; k < f.count; ++k)
                if (std::isfinite (f.midi[k])) { f.amp[m] = quantAmp (f.amp[k]); f.midi[m++] = quantPitch (f.midi[k]); }
            f.count = m;
            for (int k = m; k < CaptureFrame::kMaxVoices; ++k) { f.midi[k] = 0.0f; f.amp[k] = 0.0f; }
        }
        const bool cont = takeOpen_ && q[0].time >= takeLast_ && q[0].time - takeLast_ <= cfg_.takeGap;
        const double lo = cont ? takeLast_ : q[0].time;
        // Only material with voiced frames (new or replaced) can change the notes: an unvoiced run
        // replacing unvoiced frames (silence passed by AUTO CAPTURE) needs no re-segmentation.
        bool voiced = false;
        for (const CaptureFrame& f : q) if (f.count > 0) { voiced = true; break; }
        if (! voiced)
            for (size_t k = cont ? (size_t) (std::upper_bound (frames_.begin(), frames_.end(), lo, [] (double t, const CaptureFrame& x) { return t < x.time; }) - frames_.begin())
                                 : firstFrameAtOrAfter (lo);
                 k < frames_.size() && frames_[k].time <= q.back().time; ++k)
                if (frames_[k].count > 0) { voiced = true; break; }
        replaceFrames (q.data(), q.size(), lo, cont);
        if (voiced) markDirty (lo, q.back().time);
        takeOpen_ = true;
        takeLast_ = q.back().time;
        i = j;
    }
    if (count > 0) ++revision_;
}

void NoteSession::endTake() { takeOpen_ = false; waveTakeOpen_ = false; }

// ---------------------------------------------------------------------------------------
//  Waveform
// ---------------------------------------------------------------------------------------
namespace {
inline int64_t floorDiv (int64_t a, int64_t b) { const int64_t q = a / b; return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q; }
}

void NoteSession::writeWave (int64_t k0, int64_t k1, const int8_t* codes)
{
    if (k1 < k0) return;
    auto updateBlocks = [] (WaveChunk& c, int lo, int hi) {
        for (int b = lo / kBlock; b <= hi / kBlock; ++b)
        {
            int mn = 127, mx = -127;
            for (int i = b * kBlock; i < (b + 1) * kBlock; ++i) { mn = std::min (mn, (int) c.v[(size_t) (2 * i)]); mx = std::max (mx, (int) c.v[(size_t) (2 * i + 1)]); }
            c.sum[(size_t) (2 * b)] = (int8_t) mn; c.sum[(size_t) (2 * b + 1)] = (int8_t) mx;
        }
    };
    if (codes == nullptr)
    {
        for (auto it = wave_.lower_bound (floorDiv (k0, kChunk)); it != wave_.end() && it->first * kChunk <= k1;)
        {
            const int64_t base = it->first * kChunk;
            const int lo = (int) (std::max (k0, base) - base), hi = (int) (std::min (k1, base + kChunk - 1) - base);
            WaveChunk& c = it->second;
            for (int i = lo; i <= hi; ++i)
                if (c.v[(size_t) (2 * i)] <= c.v[(size_t) (2 * i + 1)])
                {
                    c.v[(size_t) (2 * i)] = 127; c.v[(size_t) (2 * i + 1)] = -127;
                    --c.valid; --waveValid_;
                }
            if (c.valid == 0) it = wave_.erase (it);
            else { updateBlocks (c, lo, hi); ++it; }
        }
        return;
    }
    for (int64_t k = k0; k <= k1;)
    {
        const int64_t ci = floorDiv (k, kChunk), base = ci * kChunk;
        const int64_t last = std::min (k1, base + kChunk - 1);
        auto it = wave_.find (ci);
        bool any = false;
        for (int64_t q = k; q <= last && ! any; ++q) any = codes[2 * (q - k0)] <= codes[2 * (q - k0) + 1];
        if (it == wave_.end())
        {
            if (! any) { k = last + 1; continue; }
            it = wave_.emplace (ci, WaveChunk {}).first;
        }
        WaveChunk& c = it->second;
        for (int64_t q = k; q <= last; ++q)
        {
            const size_t i = (size_t) (q - base);
            const int8_t mn = codes[2 * (q - k0)], mx = codes[2 * (q - k0) + 1];
            const bool was = c.v[2 * i] <= c.v[2 * i + 1], now = mn <= mx;
            c.v[2 * i] = now ? mn : (int8_t) 127; c.v[2 * i + 1] = now ? mx : (int8_t) -127;
            if (was != now) { c.valid += now ? 1 : -1; if (now) ++waveValid_; else --waveValid_; }
        }
        if (c.valid == 0) wave_.erase (it);
        else updateBlocks (c, (int) (k - base), (int) (last - base));
        k = last + 1;
    }
}

void NoteSession::waveRange (int64_t k0, int64_t k1, int& mn, int& mx) const
{
    mn = 127; mx = -127;
    for (auto it = wave_.lower_bound (floorDiv (k0, kChunk)); it != wave_.end() && it->first * kChunk <= k1; ++it)
    {
        const int64_t base = it->first * kChunk;
        int lo = (int) (std::max (k0, base) - base);
        const int hi = (int) (std::min (k1, base + kChunk - 1) - base);
        const WaveChunk& c = it->second;
        while (lo <= hi)
        {
            if (lo % kBlock == 0 && lo + kBlock - 1 <= hi)
            {
                const size_t b = (size_t) (lo / kBlock);
                mn = std::min (mn, (int) c.sum[2 * b]); mx = std::max (mx, (int) c.sum[2 * b + 1]);
                lo += kBlock;
            }
            else
            {
                mn = std::min (mn, (int) c.v[(size_t) (2 * lo)]); mx = std::max (mx, (int) c.v[(size_t) (2 * lo + 1)]);
                ++lo;
            }
        }
    }
}

void NoteSession::addWaveform (const WaveBin* in, size_t count)
{
    const int64_t gap = (int64_t) std::llround (cfg_.takeGap * kWaveBinsPerSecond);
    std::vector<int8_t> codes;
    for (size_t i = 0; i < count;)
    {
        size_t j = i + 1;
        while (j < count && in[j].bin >= in[j - 1].bin && in[j].bin - in[j - 1].bin <= gap) ++j;
        const bool cont = waveTakeOpen_ && in[i].bin >= waveTakeLast_ && in[i].bin - waveTakeLast_ <= gap;
        const int64_t lo = cont ? waveTakeLast_ + 1 : in[i].bin, hi = in[j - 1].bin;
        if (hi >= lo) codes.assign ((size_t) (2 * (hi - lo + 1)), 0); else codes.clear();
        for (size_t q = 0; q + 1 < codes.size(); q += 2) { codes[q] = 127; codes[q + 1] = -127; }
        for (size_t k = i; k < j; ++k)
        {
            if (! (in[k].mn <= in[k].mx)) continue;
            int mn = encodeLevel (in[k].mn), mx = encodeLevel (in[k].mx);
            if (in[k].bin < lo)
            {   // the bin the previous batch ended with, completed again: merge
                int omn, omx;
                waveRange (in[k].bin, in[k].bin, omn, omx);
                const int8_t c2[2] = { (int8_t) std::min (mn, omn), (int8_t) std::max (mx, omx) };
                writeWave (in[k].bin, in[k].bin, c2);
                continue;
            }
            const size_t o = (size_t) (2 * (in[k].bin - lo));
            codes[o] = (int8_t) std::min (mn, (int) codes[o]);
            codes[o + 1] = (int8_t) std::max (mx, (int) codes[o + 1]);
        }
        if (hi >= lo) writeWave (lo, hi, codes.data());
        waveTakeLast_ = cont ? std::max (waveTakeLast_, hi) : hi;
        waveTakeOpen_ = true;
        i = j;
    }
    if (count > 0) ++revision_;
}

void NoteSession::waveform (double t0, double t1, int bins, std::vector<std::pair<float, float>>& out) const
{
    out.assign ((size_t) std::max (0, bins), { 0.0f, 0.0f });
    if (bins <= 0 || ! (t1 > t0) || wave_.empty()) return;
    const int64_t first = wave_.begin()->first * kChunk, last = (wave_.rbegin()->first + 1) * kChunk - 1;
    const double span = t1 - t0;
    for (int j = 0; j < bins; ++j)
    {
        const double a = t0 + span * (double) j / (double) bins, b = t0 + span * (double) (j + 1) / (double) bins;
        const int64_t ka = waveBinOf (a);
        int64_t kb = (int64_t) std::ceil (b * kWaveBinsPerSecond - 1.0e-6) - 1;
        if (kb < ka) kb = ka;
        if (kb < first || ka > last) continue;
        int mn, mx;
        waveRange (ka, kb, mn, mx);
        if (mn <= mx) out[(size_t) j] = { decodeFast (mn), decodeFast (mx) };
    }
}

bool NoteSession::waveformExtent (double& t0, double& t1) const
{
    if (wave_.empty()) return false;
    const auto& f = *wave_.begin(); const auto& l = *wave_.rbegin();
    int i0 = 0, i1 = kChunk - 1;
    while (f.second.v[(size_t) (2 * i0)] > f.second.v[(size_t) (2 * i0 + 1)]) ++i0;
    while (l.second.v[(size_t) (2 * i1)] > l.second.v[(size_t) (2 * i1 + 1)]) --i1;
    t0 = (double) (f.first * kChunk + i0) / kWaveBinsPerSecond;
    t1 = (double) (l.first * kChunk + i1 + 1) / kWaveBinsPerSecond;
    return true;
}

float NoteSession::noteEnvelope (const Note& note, double t) const
{
    if (! (t >= note.start && t < note.end)) return 0.0f;
    if (note.peakAmp > 0.0f) return curveAmpAt (note.curve, t);
    const int64_t k = waveBinOf (t);
    int mn, mx;
    waveRange (k - 2, k + 2, mn, mx);
    if (mn > mx) return 0.0f;
    return std::max (std::fabs (decodeFast (mn)), std::fabs (decodeFast (mx)));
}

size_t NoteSession::firstFrameAtOrAfter (double time) const
{
    return (size_t) (std::lower_bound (frames_.begin(), frames_.end(), time, [] (const CaptureFrame& x, double t) { return x.time < t; }) - frames_.begin());
}

void NoteSession::segmentPending()
{
    if (! dirty_) return;
    dirty_ = false;
    resegmentRange (dirty0_, dirty1_, false);
    touchMaterial();
}

void NoteSession::resegmentAll()
{
    dirty_ = false;
    resegmentRange (-kInf, kInf, true);
    touchMaterial();
}

void NoteSession::setDetail (float d)
{
    if (! std::isfinite (d)) return;
    if (d < 0.0f) d = 0.0f;
    if (d > 1.0f) d = 1.0f;
    if (d == cfg_.detail) return;
    cfg_.detail = d;
    dirty_ = false;
    resegmentRange (-kInf, kInf, true, true);
}

namespace {
// Moves a note's pitch data by semis (octave fix): curve, drift, drawn, centre and edited pitch.
void shiftNotePitch (Note& nt, float semis)
{
    if (semis == 0.0f) return;
    for (PitchPoint& p : nt.curve) p.midi += semis;
    for (PitchPoint& p : nt.drift) p.midi += semis;
    for (PitchPoint& p : nt.drawn) p.midi += semis;
    nt.originalCentre += semis;
    nt.editedPitch += semis;
}

// A freshly segmented note (detected domain) takes over the edits of an old note: octave fix
// first (so centres compare in the same domain), then the tool edits and the drawn curve.
void takeToolEdits (Note& nt, const Note& o)
{
    if (o.fx.octave != 0) shiftNotePitch (nt, (float) o.fx.octave);
    nt.fx = o.fx;
    nt.drawn = o.drawn;
    if (o.isTimed())   // timing edit: the old note's linear time map, applied to the new boundaries
    {
        nt.timeIn = o.outOf (nt.start) - nt.start;
        nt.timeOut = o.outOf (nt.end) - nt.end;
    }
}

// The note centre in the domain the engines detect (octave fix undone).
inline float detectedCentre (const Note& n) { return n.originalCentre - (float) n.fx.octave; }
}

void NoteSession::resegmentRange (double d0, double d1, bool all, bool majorityTransfer)
{
    const SegmentationConfig seg = effectiveConfig (cfg_);
    const double tol = 2.0 * cfg_.gapTolerance;
    std::vector<Note> old, kept;
    if (all) old = std::move (notes_);
    else
    {
        // grow the range until it holds every note touching it
        for (bool grew = true; grew;)
        {
            grew = false;
            for (const Note& nt : notes_)
                if (nt.start <= d1 + tol && nt.end >= d0 - tol && (nt.start < d0 || nt.end > d1))
                {
                    d0 = std::min (d0, nt.start); d1 = std::max (d1, nt.end); grew = true;
                }
        }
        for (Note& nt : notes_) (nt.start <= d1 + tol && nt.end >= d0 - tol ? old : kept).push_back (std::move (nt));
        d0 -= 0.5 * tol; d1 += 0.5 * tol; // pick up stray frames that belong to no note
    }
    notes_.clear();

    const size_t fa = all ? 0 : firstFrameAtOrAfter (d0);
    const size_t fb = all ? frames_.size() : (size_t) (std::upper_bound (frames_.begin(), frames_.end(), d1, [] (double t, const CaptureFrame& x) { return t < x.time; }) - frames_.begin());

    std::vector<Note> fresh;
    if (fb > fa)
    {
        std::vector<double> dts;
        for (size_t i = fa + 1; i < fb && dts.size() < 4096; ++i)
            if (frames_[i].time > frames_[i - 1].time) dts.push_back (frames_[i].time - frames_[i - 1].time);
        double halfHop = 0.0025;
        if (! dts.empty())
        {
            std::nth_element (dts.begin(), dts.begin() + (long) (dts.size() / 2), dts.end());
            halfHop = std::min (0.01, 0.5 * dts[dts.size() / 2]);
        }
        auto tracks = linkTracks (frames_.data() + fa, fb - fa, cfg_);
        for (const auto& tr : tracks) segmentTrack (tr, seg, halfHop, fresh);
        for (Note& nt : fresh) { analyseNoteImpl (nt, cfg_); nt.editedPitch = nt.originalCentre; }
    }

    // lanes as left by the kept notes before the range
    int maxLane = -1;
    for (const Note& nt : kept) maxLane = std::max (maxLane, nt.voice);
    std::vector<LaneState> lanes ((size_t) (maxLane + 1), LaneState { -kInf, 60.0f });
    std::vector<bool> haveBefore (lanes.size(), false), haveAfter (lanes.size(), false);
    for (const Note& nt : kept)
    {
        LaneState& L = lanes[(size_t) nt.voice];
        if (nt.start < d0)
        {
            if (! haveBefore[(size_t) nt.voice] || nt.end > L.lastEnd) { L = { nt.end, nt.originalCentre }; haveBefore[(size_t) nt.voice] = true; }
        }
        else if (! haveBefore[(size_t) nt.voice] && ! haveAfter[(size_t) nt.voice])
        {
            L.lastPitch = nt.originalCentre; haveAfter[(size_t) nt.voice] = true;
        }
    }
    assignLanes (fresh, lanes);

    if (majorityTransfer)
    {
        // ---- majority overlap (see setDetail): shared captured points between new and old notes
        struct Key { double t; float m; uint32_t o; };
        std::vector<Key> keys;
        for (size_t j = 0; j < old.size(); ++j)
            for (const PitchPoint& p : old[j].curve) keys.push_back ({ p.time, p.midi - (float) old[j].fx.octave, (uint32_t) j });
        auto less = [] (const Key& x, const Key& y) { return x.t < y.t || (x.t == y.t && (x.m < y.m || (x.m == y.m && x.o < y.o))); };
        std::sort (keys.begin(), keys.end(), less);
        struct Pair { size_t shared, n, o; };
        std::vector<Pair> pairs;
        std::vector<std::pair<uint32_t, size_t>> cnt;
        for (size_t i = 0; i < fresh.size(); ++i)
        {
            cnt.clear();
            for (const PitchPoint& p : fresh[i].curve)
            {
                auto it = std::lower_bound (keys.begin(), keys.end(), Key { p.time, p.midi, 0u }, less);
                for (; it != keys.end() && it->t == p.time && it->m == p.midi; ++it)
                {
                    bool found = false;
                    for (auto& c : cnt) if (c.first == it->o) { ++c.second; found = true; break; }
                    if (! found) cnt.push_back ({ it->o, 1 });
                }
            }
            for (const auto& c : cnt) pairs.push_back ({ c.second, i, (size_t) c.first });
        }
        auto majority = [&] (const Pair& pr) {
            return 2 * pr.shared >= fresh[pr.n].curve.size() || 2 * pr.shared >= old[pr.o].curve.size();
        };
        auto edited = [] (const Note& o) { return o.isEdited(); };
        std::sort (pairs.begin(), pairs.end(), [] (const Pair& x, const Pair& y) {
            return x.shared > y.shared || (x.shared == y.shared && (x.n < y.n || (x.n == y.n && x.o < y.o))); });
        std::vector<bool> oldTaken (old.size(), false), gotId (fresh.size(), false), gotEdit (fresh.size(), false);
        for (const Pair& pr : pairs)
        {
            if (! majority (pr)) continue;
            if (! gotId[pr.n] && ! oldTaken[pr.o]) { fresh[pr.n].id = old[pr.o].id; gotId[pr.n] = oldTaken[pr.o] = true; }
            const Note& o = old[pr.o];
            if (! gotEdit[pr.n] && edited (o))
            {
                Note& nt = fresh[pr.n];
                gotEdit[pr.n] = true;
                takeToolEdits (nt, o);
                nt.state = o.state; nt.modScale = o.modScale; nt.driftScale = o.driftScale;
                nt.editedPitch = o.editedPitch + o.driftScale * (nt.originalCentre - o.originalCentre);
            }
        }
        for (size_t i = 0; i < fresh.size(); ++i) if (! gotId[i]) fresh[i].id = newId();
        notes_ = std::move (kept);
        for (Note& nt : fresh) notes_.push_back (std::move (nt));
        sortNotes();
        touch();
        return;
    }

    // ---- transfer ids and edits from the notes that were replaced
    struct Cand { double score; size_t n, o; };
    std::vector<Cand> cands;
    for (size_t i = 0; i < fresh.size(); ++i)
        for (size_t j = 0; j < old.size(); ++j)
        {
            const Note& a = fresh[i]; const Note& b = old[j];
            const double inter = std::min (a.end, b.end) - std::max (a.start, b.start);
            if (inter <= 0.0) continue;
            const double ov = inter / std::max (1e-6, std::min (a.length(), b.length()));
            const float dc = std::fabs (a.originalCentre - detectedCentre (b));
            if (ov < cfg_.matchOverlap || dc > cfg_.matchCentre) continue;
            cands.push_back ({ ov - dc + (a.voice == b.voice ? 0.25 : 0.0), i, j });
        }
    std::sort (cands.begin(), cands.end(), [] (const Cand& x, const Cand& y) { return x.score > y.score || (x.score == y.score && (x.n < y.n || (x.n == y.n && x.o < y.o))); });
    std::vector<int> bestOld (fresh.size(), -1);
    std::vector<bool> oldTaken (old.size(), false), gotId (fresh.size(), false);
    for (const Cand& c : cands)
    {
        if (bestOld[c.n] < 0) bestOld[c.n] = (int) c.o;              // edits: best match, may be shared
        if (! gotId[c.n] && ! oldTaken[c.o]) { fresh[c.n].id = old[c.o].id; gotId[c.n] = oldTaken[c.o] = true; }
    }
    for (size_t i = 0; i < fresh.size(); ++i)
    {
        Note& nt = fresh[i];
        if (! gotId[i]) nt.id = newId();
        if (bestOld[i] >= 0)
        {
            const Note& o = old[(size_t) bestOld[i]];
            takeToolEdits (nt, o);
            nt.state = o.state; nt.modScale = o.modScale; nt.driftScale = o.driftScale;
            nt.editedPitch = o.state == NoteState::Auto ? nt.originalCentre : o.editedPitch;
        }
    }
    notes_ = std::move (kept);
    for (Note& nt : fresh) notes_.push_back (std::move (nt));
    sortNotes();
    touch();
}

// ---------------------------------------------------------------------------------------
//  Queries
// ---------------------------------------------------------------------------------------
void NoteSession::sortNotes()
{
    std::sort (notes_.begin(), notes_.end(), [] (const Note& x, const Note& y) {
        return x.start < y.start || (x.start == y.start && (x.voice < y.voice || (x.voice == y.voice && x.id < y.id)));
    });
}

Note* NoteSession::find (uint32_t id)
{
    for (Note& nt : notes_) if (nt.id == id) return &nt;
    return nullptr;
}

const Note* NoteSession::findNote (uint32_t id) const
{
    for (const Note& nt : notes_) if (nt.id == id) return &nt;
    return nullptr;
}

std::vector<uint32_t> NoteSession::notesInRange (double t0, double t1) const
{
    std::vector<uint32_t> r;
    for (const Note& nt : notes_)
    {
        if (nt.start >= t1) break;
        if (nt.end > t0) r.push_back (nt.id);
    }
    return r;
}

int NoteSession::numVoices() const
{
    int m = -1;
    for (const Note& nt : notes_) m = std::max (m, nt.voice);
    return m + 1;
}

// ---------------------------------------------------------------------------------------
//  Edits
// ---------------------------------------------------------------------------------------
bool NoteSession::setEditedPitch (uint32_t id, float midi)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (midi)) return false;
    nt->editedPitch = std::clamp (midi, -24.0f, 151.0f);
    nt->state = NoteState::Manual;
    touch();
    return true;
}

namespace {
void makeManual (Note& nt)
{
    if (nt.state == NoteState::Auto) { nt.state = NoteState::Manual; nt.editedPitch = nt.originalCentre; }
}
}

bool NoteSession::setModulation (uint32_t id, float scale)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (scale)) return false;
    nt->modScale = std::clamp (scale, 0.0f, 2.0f);
    makeManual (*nt);
    touch();
    return true;
}

bool NoteSession::setDrift (uint32_t id, float scale)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (scale)) return false;
    nt->driftScale = std::clamp (scale, 0.0f, 2.0f);
    makeManual (*nt);
    touch();
    return true;
}

bool NoteSession::setFlatten (uint32_t id, float amount)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (amount)) return false;
    nt->modScale = nt->driftScale = 1.0f - std::clamp (amount, 0.0f, 1.0f);
    makeManual (*nt);
    touch();
    return true;
}

bool NoteSession::setState (uint32_t id, NoteState s)
{
    Note* nt = find (id);
    if (nt == nullptr || (uint8_t) s > 2) return false;
    nt->state = s;
    touch();
    return true;
}

bool NoteSession::resetNote (uint32_t id)
{
    Note* nt = find (id);
    if (nt == nullptr) return false;
    nt->state = NoteState::Auto; nt->editedPitch = nt->originalCentre; nt->modScale = nt->driftScale = 1.0f;
    const int oct = nt->fx.octave;   // an octave fix corrects the detection: it is not an edit
    nt->fx = NoteFx {}; nt->fx.octave = oct;
    nt->drawn.clear();
    touch();
    return true;
}

void NoteSession::resetAll()
{
    for (Note& nt : notes_)
    {
        nt.state = NoteState::Auto; nt.editedPitch = nt.originalCentre; nt.modScale = nt.driftScale = 1.0f;
        const int oct = nt.fx.octave;
        nt.fx = NoteFx {}; nt.fx.octave = oct;
        nt.drawn.clear();
    }
    touch();
}

int NoteSession::correctPitchCentre (const std::vector<uint32_t>& ids, float amount, const std::function<float (float)>& snap)
{
    if (! std::isfinite (amount)) return 0;
    if (amount < 0.0f) amount = 0.0f;
    if (amount > 1.0f) amount = 1.0f;
    int changed = 0;
    for (uint32_t id : ids)
    {
        Note* nt = find (id);
        if (nt == nullptr || nt->state == NoteState::Bypass) continue;
        const float p = nt->state == NoteState::Manual ? nt->editedPitch : nt->originalCentre;
        const float target = snap ? snap (p) : std::round (p);
        if (! std::isfinite (target)) continue;
        float e = p + amount * (target - p);
        if (e < -24.0f) e = -24.0f;
        if (e > 151.0f) e = 151.0f;
        nt->editedPitch = e;
        nt->state = NoteState::Manual;
        ++changed;
    }
    if (changed > 0) touch();
    return changed;
}

int NoteSession::correctPitchDrift (const std::vector<uint32_t>& ids, float amount)
{
    if (! std::isfinite (amount)) return 0;
    if (amount < 0.0f) amount = 0.0f;
    if (amount > 1.0f) amount = 1.0f;
    int changed = 0;
    for (uint32_t id : ids)
    {
        Note* nt = find (id);
        if (nt == nullptr || nt->state == NoteState::Bypass) continue;
        makeManual (*nt);
        nt->driftScale = nt->driftScale * (1.0f - amount);
        ++changed;
    }
    if (changed > 0) touch();
    return changed;
}

void NoteSession::voiceTrack (int voice, double t0, double t1, std::vector<PitchPoint>& out) const { trackImpl (voice, t0, t1, false, out); }
void NoteSession::editedTrack (int voice, double t0, double t1, std::vector<PitchPoint>& out) const { trackImpl (voice, t0, t1, true, out); }

void NoteSession::trackImpl (int voice, double t0, double t1, bool edited, std::vector<PitchPoint>& out) const
{
    out.clear();
    if (! (t1 >= t0)) return;
    const double margin = 0.25;   // neighbours just outside the range still shape the transitions
    std::vector<const Note*> ns;
    for (const Note& nt : notes_)
    {
        if (nt.start > t1 + margin) break;
        if (nt.voice == voice && nt.end >= t0 - margin && ! nt.curve.empty()) ns.push_back (&nt);
    }
    std::vector<PitchPoint> pts;
    std::vector<float> mapped;
    std::vector<uint8_t> brk;           // a break before this point
    std::vector<size_t> first;          // first point of each note in pts
    const double gapEps = cfg_.gapTolerance + 1e-7;
    for (const Note* nt : ns)
    {
        first.push_back (pts.size());
        for (const PitchPoint& p : nt->curve)
        {
            const bool b = ! pts.empty() && (p.time - pts.back().time > gapEps || std::fabs (p.midi - pts.back().midi) > cfg_.linkSemis);
            pts.push_back (p);
            brk.push_back (b ? 1 : 0);
            mapped.push_back (edited ? nt->mapPitch (p.time, p.midi) : p.midi);
        }
    }
    first.push_back (pts.size());
    if (edited)
    {
        const std::vector<float> base = mapped;
        auto smooth = [] (double u) { return u <= 0.0 ? 0.0 : (u >= 1.0 ? 1.0 : u * u * (3.0 - 2.0 * u)); };
        for (size_t k = 0; k + 1 < ns.size(); ++k)
        {
            const size_t la = first[k + 1] - 1, fb = first[k + 1];
            if (fb >= pts.size() || brk[fb] || first[k + 1] == first[k]) continue;
            const double offA = (double) base[la] - pts[la].midi, offB = (double) base[fb] - pts[fb].midi;
            const double delta = offB - offA;
            if (std::fabs (delta) < 1e-7) continue;
            const Note& A = *ns[k]; const Note& B = *ns[k + 1];
            const double tb = 0.5 * (pts[la].time + pts[fb].time);
            double wl = tb - A.stableEnd, wr = B.stableStart - tb;
            if (! (wl >= 0.03)) wl = 0.03;
            if (wl > 0.15) wl = 0.15;
            if (wl > 0.5 * A.length()) wl = 0.5 * A.length();
            if (! (wr >= 0.03)) wr = 0.03;
            if (wr > 0.15) wr = 0.15;
            if (wr > 0.5 * B.length()) wr = 0.5 * B.length();
            if (wl > 0.0)
                for (size_t j = la + 1; j-- > first[k] && pts[j].time >= tb - wl;)
                    mapped[j] = (float) ((double) mapped[j] + 0.5 * delta * smooth ((pts[j].time - (tb - wl)) / wl));
            if (wr > 0.0)
                for (size_t j = fb; j < first[k + 2] && pts[j].time <= tb + wr; ++j)
                    mapped[j] = (float) ((double) mapped[j] - 0.5 * delta * smooth (((tb + wr) - pts[j].time) / wr));
        }
    }
    bool pending = false;
    double prevT = 0.0;
    for (size_t i = 0; i < pts.size(); ++i)
    {
        if (brk[i]) pending = true;
        if (pts[i].time < t0 || pts[i].time > t1) { if (pts[i].time < t0) pending = false; prevT = pts[i].time; continue; }
        if (pending && ! out.empty())
            out.push_back ({ 0.5 * (prevT + pts[i].time), std::numeric_limits<float>::quiet_NaN(), 0.0f });
        pending = false;
        out.push_back ({ pts[i].time, mapped[i], pts[i].amp });
        prevT = pts[i].time;
    }
}

uint32_t NoteSession::split (uint32_t id, double time)
{
    Note* nt = find (id);
    if (nt == nullptr || ! (time > nt->start && time < nt->end)) return 0;
    auto it = std::lower_bound (nt->curve.begin(), nt->curve.end(), time, [] (const PitchPoint& p, double t) { return p.time < t; });
    if (it == nt->curve.begin() || it == nt->curve.end()) return 0;
    Note right = *nt;
    right.id = newId();
    right.start = time;
    right.curve.assign (it, nt->curve.end());
    nt->curve.erase (it, nt->curve.end());
    const double splitOut = nt->outOf (time);   // timing: the split point is heard where it was heard before
    nt->end = time;
    if (nt->isTimed())
    {
        nt->timeOut = splitOut - time;
        right.timeIn = splitOut - time;
    }
    // tool edits: the left part keeps the fade-in / transition-in, the right part the outgoing ones
    nt->fx.fadeOut = 0.0f; nt->fx.transOut = 0.0f;
    right.fx.fadeIn = 0.0f; right.fx.transIn = 0.0f;
    for (Note* p : { nt, &right })
    {
        analyseNoteImpl (*p, cfg_);
        if (p->state == NoteState::Auto) p->editedPitch = p->originalCentre;
        // keep only the drawn samples that can matter for this part
        auto& d = p->drawn;
        d.erase (std::remove_if (d.begin(), d.end(), [p] (const PitchPoint& q) { return q.time < p->start - kDriftStep || q.time > p->end + kDriftStep; }), d.end());
        if (d.size() < 2) d.clear();
    }
    const uint32_t rid = right.id;
    notes_.push_back (std::move (right));
    sortNotes();
    touch();
    return rid;
}

bool NoteSession::merge (uint32_t idA, uint32_t idB)
{
    Note* a = find (idA); Note* b = find (idB);
    if (a == nullptr || b == nullptr || a == b || a->voice != b->voice) return false;
    if (b->start < a->start) std::swap (a, b);
    for (const Note& o : notes_)   // must be consecutive in their lane
        if (&o != a && &o != b && o.voice == a->voice && o.start >= a->start && o.start < b->start) return false;
    Note m = *a;
    Note bb = *b;
    shiftNotePitch (bb, (float) (a->fx.octave - b->fx.octave));   // one octave fix for the merged note: the earlier one's
    if (a->state == NoteState::Auto && b->state != NoteState::Auto)
    {
        m.state = bb.state; m.editedPitch = bb.editedPitch; m.modScale = bb.modScale; m.driftScale = bb.driftScale;
        const int oct = m.fx.octave;
        m.fx = bb.fx; m.fx.octave = oct;
    }
    m.fx.fadeOut = bb.fx.fadeOut; m.fx.transOut = bb.fx.transOut;
    if (! bb.drawn.empty())
    {
        if (m.drawn.empty()) m.drawn = bb.drawn;
        else
        {   // both drawn: one grid from the first to the last sample, gaps interpolated
            const double t0 = std::min (m.drawn.front().time, bb.drawn.front().time);
            const double t1 = std::max (m.drawn.back().time, bb.drawn.back().time);
            auto valueAt = [] (const std::vector<PitchPoint>& d, double t, float& v) {
                if (t < d.front().time - 1e-9 || t > d.back().time + 1e-9) return false;
                size_t k = (size_t) std::llround ((t - d.front().time) / kDriftStep);
                if (k >= d.size()) k = d.size() - 1;
                v = d[k].midi; return true; };
            std::vector<PitchPoint> out;
            const long n = std::lround ((t1 - t0) / kDriftStep) + 1;
            for (long k = 0; k < n; ++k)
            {
                const double t = (double) std::llround ((t0 + (double) k * kDriftStep) / kDriftStep) * kDriftStep;
                float v = 0.0f;
                if (! valueAt (m.drawn, t, v) && ! valueAt (bb.drawn, t, v))
                {   // between the two curves
                    const PitchPoint& l = m.drawn.back().time < bb.drawn.front().time ? m.drawn.back() : bb.drawn.back();
                    const PitchPoint& r = m.drawn.back().time < bb.drawn.front().time ? bb.drawn.front() : m.drawn.front();
                    v = l.midi + (r.midi - l.midi) * (float) ((t - l.time) / std::max (1e-9, r.time - l.time));
                    v = (float) std::lround (v * 256.0f) / 256.0f;
                }
                out.push_back ({ t, v, 0.0f });
            }
            m.drawn = std::move (out);
        }
    }
    m.timeIn = a->timeIn;
    m.timeOut = a->end >= b->end ? a->timeOut : b->timeOut;
    m.end = std::max (a->end, b->end);
    m.curve.insert (m.curve.end(), bb.curve.begin(), bb.curve.end());
    analyseNoteImpl (m, cfg_);
    if (m.state == NoteState::Auto) m.editedPitch = m.originalCentre;
    const uint32_t bid = b->id;
    *a = std::move (m);
    notes_.erase (std::remove_if (notes_.begin(), notes_.end(), [bid] (const Note& x) { return x.id == bid; }), notes_.end());
    sortNotes();
    touch();
    return true;
}

void NoteSession::deleteRange (double t0, double t1)
{
    if (! (t1 >= t0)) return;
    const size_t a = firstFrameAtOrAfter (t0);
    const size_t b = (size_t) (std::upper_bound (frames_.begin(), frames_.end(), t1, [] (double t, const CaptureFrame& x) { return t < x.time; }) - frames_.begin());
    frames_.erase (frames_.begin() + (long) a, frames_.begin() + (long) std::max (a, b));
    takeOpen_ = false;
    waveTakeOpen_ = false;
    {   // waveform bins entirely inside [t0, t1]
        const int64_t k0 = (int64_t) std::ceil (t0 * kWaveBinsPerSecond - 1e-6), k1 = (int64_t) std::floor (t1 * kWaveBinsPerSecond + 1e-6) - 1;
        if (k1 >= k0) writeWave (k0, k1, nullptr);
    }
    removeCoverage (t0, t1);
    markDirty (t0, t1);
    segmentPending();
    touchMaterial();
}

void NoteSession::clear()
{
    frames_.clear(); notes_.clear();
    wave_.clear(); waveValid_ = 0; waveTakeOpen_ = false;
    dirty_ = false; takeOpen_ = false;
    coverage_.clear(); ++coverageRevision_;
    touchMaterial();
}

// ---------------------------------------------------------------------------------------
//  Tool edits
// ---------------------------------------------------------------------------------------
Note* NoteSession::editable (uint32_t id, bool pitchEdit)
{
    Note* nt = find (id);
    if (nt != nullptr && pitchEdit && nt->state == NoteState::Auto) { nt->state = NoteState::Manual; nt->editedPitch = nt->originalCentre; }
    return nt;
}

bool NoteSession::setGainDb (uint32_t id, float db)
{
    if (! std::isfinite (db)) return false;
    Note* nt = editable (id, false);
    if (nt == nullptr) return false;
    nt->fx.gainDb = std::clamp (db, -60.0f, 24.0f);
    touch();
    return true;
}

bool NoteSession::setMuted (uint32_t id, bool muted)
{
    Note* nt = editable (id, false);
    if (nt == nullptr) return false;
    nt->fx.muted = muted;
    touch();
    return true;
}

bool NoteSession::setFades (uint32_t id, float fadeIn, float fadeOut)
{
    if (! std::isfinite (fadeIn) || ! std::isfinite (fadeOut)) return false;
    Note* nt = editable (id, false);
    if (nt == nullptr) return false;
    const float half = (float) (0.5 * nt->length());
    nt->fx.fadeIn = std::clamp (fadeIn, 0.0f, half);
    nt->fx.fadeOut = std::clamp (fadeOut, 0.0f, half);
    touch();
    return true;
}

bool NoteSession::setFormant (uint32_t id, float semis)
{
    if (! std::isfinite (semis)) return false;
    Note* nt = editable (id, false);
    if (nt == nullptr) return false;
    nt->fx.formantSemis = std::clamp (semis, -12.0f, 12.0f);
    touch();
    return true;
}

bool NoteSession::setTransition (uint32_t id, float inSec, float outSec, float shape)
{
    if (! std::isfinite (inSec) || ! std::isfinite (outSec) || ! std::isfinite (shape)) return false;
    Note* nt = editable (id, true);
    if (nt == nullptr) return false;
    const float cap = std::min (0.5f, (float) nt->length());
    nt->fx.transIn = std::clamp (inSec, 0.0f, cap);
    nt->fx.transOut = std::clamp (outSec, 0.0f, cap);
    nt->fx.transShape = std::clamp (shape, 0.0f, 1.0f);
    touch();
    return true;
}

bool NoteSession::setTilt (uint32_t id, float semisPerSec, double anchor)
{
    if (! std::isfinite (semisPerSec) || ! std::isfinite (anchor)) return false;
    Note* nt = editable (id, true);
    if (nt == nullptr) return false;
    nt->fx.tilt = std::clamp (semisPerSec, -24.0f, 24.0f);
    nt->fx.tiltAnchor = std::clamp (anchor, nt->start, nt->end);
    touch();
    return true;
}

bool NoteSession::setVibrato (uint32_t id, float vibRateScale, float addCents, float addRateHz)
{
    if (! std::isfinite (vibRateScale) || ! std::isfinite (addCents) || ! std::isfinite (addRateHz)) return false;
    Note* nt = editable (id, true);
    if (nt == nullptr) return false;
    nt->fx.vibRateScale = std::clamp (vibRateScale, 0.25f, 4.0f);
    nt->fx.addVibCents = std::clamp (addCents, 0.0f, 200.0f);
    nt->fx.addVibRateHz = std::clamp (addRateHz, 0.5f, 12.0f);
    touch();
    return true;
}

bool NoteSession::drawPitch (uint32_t id, double ta, float ma, double tb, float mb)
{
    if (! std::isfinite (ta) || ! std::isfinite (tb) || ! std::isfinite (ma) || ! std::isfinite (mb)) return false;
    Note* nt = find (id);
    if (nt == nullptr) return false;
    if (tb < ta) { std::swap (ta, tb); std::swap (ma, mb); }
    const double lo = std::max (ta, nt->start), hi = std::min (tb, nt->end);
    if (hi < lo) return false;
    nt = editable (id, true);
    ma = std::clamp (ma, -24.0f, 151.0f); mb = std::clamp (mb, -24.0f, 151.0f);
    auto lineAt = [&] (double t) { return tb > ta ? ma + (mb - ma) * (float) ((t - ta) / (tb - ta)) : mb; };
    // absolute grid k * kDriftStep
    const long k0 = (long) std::floor (lo / kDriftStep + 1e-9), k1 = (long) std::ceil (hi / kDriftStep - 1e-9);
    auto& d = nt->drawn;
    long e0 = k0, e1 = k1;
    if (! d.empty())
    {
        e0 = std::min (e0, std::lround (d.front().time / kDriftStep));
        e1 = std::max (e1, std::lround (d.back().time / kDriftStep));
    }
    std::vector<PitchPoint> out;
    out.reserve ((size_t) (e1 - e0 + 1));
    const long dk0 = d.empty() ? 0 : std::lround (d.front().time / kDriftStep);
    for (long k = e0; k <= e1; ++k)
    {
        const double t = (double) k * kDriftStep;
        float v;
        if (k >= k0 && k <= k1) v = lineAt (std::clamp (t, lo, hi));
        else if (! d.empty() && k >= dk0 && k - dk0 < (long) d.size()) v = d[(size_t) (k - dk0)].midi;
        else
        {   // gap between the old curve and the new stroke: interpolate
            const bool before = k < k0;
            const double ta2 = before ? d.back().time : (double) k1 * kDriftStep;
            const float va = before ? d.back().midi : lineAt (std::clamp ((double) k1 * kDriftStep, lo, hi));
            const double tb2 = before ? (double) k0 * kDriftStep : d.front().time;
            const float vb = before ? lineAt (std::clamp ((double) k0 * kDriftStep, lo, hi)) : d.front().midi;
            v = va + (vb - va) * (float) ((t - ta2) / std::max (1e-9, tb2 - ta2));
        }
        out.push_back ({ t, (float) std::lround (v * 256.0f) / 256.0f, 0.0f });
    }
    if (out.size() < 2) out.push_back ({ out.back().time + kDriftStep, out.back().midi, 0.0f });
    d = std::move (out);
    touch();
    return true;
}

bool NoteSession::clearDrawn (uint32_t id)
{
    Note* nt = find (id);
    if (nt == nullptr) return false;
    nt->drawn.clear();
    touch();
    return true;
}

bool NoteSession::fixOctave (uint32_t id, int semis)
{
    Note* nt = find (id);
    if (nt == nullptr || (semis != 12 && semis != -12)) return false;
    const int total = nt->fx.octave + semis;
    if (total < -24 || total > 24) return false;
    shiftNotePitch (*nt, (float) semis);
    nt->fx.octave = total;
    touch();
    return true;
}

float NoteSession::noteLoudnessDb (const Note& n)
{
    double sw = 0.0, swa = 0.0;
    for (int pass = 0; pass < 2 && sw <= 0.0; ++pass)
        for (const PitchPoint& p : n.curve)
        {
            if (pass == 0 && (p.time < n.stableStart || p.time > n.stableEnd)) continue;
            if (p.amp <= 0.0f) continue;
            sw += 1.0; swa += (double) p.amp * (double) p.amp;
        }
    if (sw <= 0.0)
        return n.peakAmp > 0.0f ? 20.0f * std::log10 (n.peakAmp) : std::numeric_limits<float>::lowest();
    return (float) (10.0 * std::log10 (swa / sw));
}

float NoteSession::noteConfidence (const Note& n)
{
    if (n.curve.size() < 3 || n.length() <= 0.0) return 0.0f;
    // coverage: voiced points vs. the expected count at the median hop
    std::vector<double> dts;
    for (size_t i = 1; i < n.curve.size(); ++i) dts.push_back (n.curve[i].time - n.curve[i - 1].time);
    std::nth_element (dts.begin(), dts.begin() + (long) (dts.size() / 2), dts.end());
    const double hop = std::max (1e-4, dts[dts.size() / 2]);
    const double expected = (n.curve.back().time - n.curve.front().time) / hop + 1.0;
    const double cov = std::min (1.0, (double) n.curve.size() / std::max (1.0, expected));
    // smoothness: median absolute second difference (jitter) in semitones
    std::vector<float> d2;
    for (size_t i = 2; i < n.curve.size(); ++i)
        d2.push_back (std::fabs (n.curve[i].midi - 2.0f * n.curve[i - 1].midi + n.curve[i - 2].midi));
    std::nth_element (d2.begin(), d2.begin() + (long) (d2.size() / 2), d2.end());
    const double jit = d2[d2.size() / 2];
    const double smooth = 1.0 / (1.0 + std::pow (jit / 0.08, 2.0));
    return (float) std::clamp (cov * smooth, 0.0, 1.0);
}

int NoteSession::levelNotes (const std::vector<uint32_t>& ids, float amount)
{
    if (! std::isfinite (amount)) return 0;
    amount = std::clamp (amount, 0.0f, 1.0f);
    std::vector<std::pair<Note*, float>> ns;
    double sum = 0.0;
    for (uint32_t id : ids)
        if (Note* nt = find (id))
        {
            const float l = noteLoudnessDb (*nt);
            if (l <= -200.0f || nt->fx.muted) continue;
            ns.push_back ({ nt, l + nt->fx.gainDb });
            sum += l + nt->fx.gainDb;
        }
    if (ns.size() < 2 || amount <= 0.0f) return 0;
    const float target = (float) (sum / (double) ns.size());
    for (auto& [nt, cur] : ns) nt->fx.gainDb = std::clamp (nt->fx.gainDb + amount * (target - cur), -60.0f, 24.0f);
    touch();
    return (int) ns.size();
}

// ---------------------------------------------------------------------------------------
//  Undo / redo state
// ---------------------------------------------------------------------------------------
EditState NoteSession::editState() const
{
    EditState st;
    st.notes = notes_;
    st.nextId = nextId_;
    st.detail = cfg_.detail;
    return st;
}

void NoteSession::restoreEditState (const EditState& st)
{
    notes_ = st.notes;
    nextId_ = std::max (nextId_, st.nextId);
    cfg_.detail = st.detail;
    sortNotes();
    touch();
}

// ---------------------------------------------------------------------------------------
//  Coverage, shifting, imports
// ---------------------------------------------------------------------------------------
void NoteSession::addCoverage (double t0, double t1)
{
    if (! (t1 > t0) || ! std::isfinite (t0) || ! std::isfinite (t1)) return;
    coverage_.push_back ({ t0, t1 });
    std::sort (coverage_.begin(), coverage_.end());
    std::vector<std::pair<double, double>> m;
    for (const auto& c : coverage_)
        if (! m.empty() && c.first <= m.back().second) m.back().second = std::max (m.back().second, c.second);
        else m.push_back (c);
    coverage_ = std::move (m);
    ++coverageRevision_;
}

void NoteSession::removeCoverage (double t0, double t1)
{
    if (! (t1 > t0)) return;
    std::vector<std::pair<double, double>> m;
    for (const auto& c : coverage_)
    {
        if (c.second <= t0 || c.first >= t1) { m.push_back (c); continue; }
        if (c.first < t0) m.push_back ({ c.first, t0 });
        if (c.second > t1) m.push_back ({ t1, c.second });
    }
    coverage_ = std::move (m);
    ++coverageRevision_;
}

bool NoteSession::isCovered (double t) const
{
    auto it = std::upper_bound (coverage_.begin(), coverage_.end(), t, [] (double x, const std::pair<double, double>& c) { return x < c.first; });
    if (it == coverage_.begin()) return false;
    --it;
    return t >= it->first && t < it->second;
}

void NoteSession::shiftRange (double t0, double t1, double delta)
{
    if (! (t1 >= t0) || ! std::isfinite (delta) || delta == 0.0) return;
    const double d0 = t0 + delta, d1 = t1 + delta;
    // frames: take the source, drop source + destination, insert shifted
    std::vector<CaptureFrame> moved;
    {
        const size_t a = firstFrameAtOrAfter (t0);
        size_t b = a;
        while (b < frames_.size() && frames_[b].time <= t1) ++b;
        moved.assign (frames_.begin() + (long) a, frames_.begin() + (long) b);
        frames_.erase (frames_.begin() + (long) a, frames_.begin() + (long) b);
        const size_t c = firstFrameAtOrAfter (d0);
        size_t e = c;
        while (e < frames_.size() && frames_[e].time <= d1) ++e;
        frames_.erase (frames_.begin() + (long) c, frames_.begin() + (long) e);
        for (CaptureFrame& f : moved) f.time = quantTime (f.time + delta);
        const size_t at = firstFrameAtOrAfter (moved.empty() ? d0 : moved.front().time);
        frames_.insert (frames_.begin() + (long) at, moved.begin(), moved.end());
    }
    // waveform: bins whose start lies in the source range, moved by a whole number of ms
    {
        const int64_t k0 = (int64_t) std::ceil (t0 * kWaveBinsPerSecond - 1e-6), k1 = (int64_t) std::floor (t1 * kWaveBinsPerSecond + 1e-6);
        const int64_t dk = (int64_t) std::llround (delta * kWaveBinsPerSecond);
        if (k1 >= k0)
        {
            std::vector<int8_t> codes ((size_t) (2 * (k1 - k0 + 1)));
            for (int64_t k = k0; k <= k1; ++k)
            {
                const int64_t ci = floorDiv (k, kChunk);
                const int i = (int) (k - ci * kChunk);
                auto it = wave_.find (ci);
                codes[(size_t) (2 * (k - k0))]     = it == wave_.end() ? (int8_t) 127 : it->second.v[(size_t) (2 * i)];
                codes[(size_t) (2 * (k - k0) + 1)] = it == wave_.end() ? (int8_t) -127 : it->second.v[(size_t) (2 * i + 1)];
            }
            writeWave (k0, k1, nullptr);
            writeWave (k0 + dk, k1 + dk, codes.data());
        }
    }
    // notes: those starting in the source move; those starting in the destination are dropped
    std::vector<Note> keep, move;
    for (Note& nt : notes_)
    {
        if (nt.start >= t0 && nt.start <= t1) move.push_back (std::move (nt));
        else if (nt.start >= d0 && nt.start <= d1) continue;
        else keep.push_back (std::move (nt));
    }
    for (Note& nt : move)
    {
        nt.start += delta; nt.end += delta; nt.stableStart += delta; nt.stableEnd += delta;
        for (PitchPoint& p : nt.curve) p.time = quantTime (p.time + delta);
        for (PitchPoint& p : nt.drift) p.time += delta;
        const long dk = std::lround (delta / kDriftStep);   // drawn curves stay on the absolute 10 ms grid
        for (PitchPoint& p : nt.drawn) p.time = (double) (std::lround (p.time / kDriftStep) + dk) * kDriftStep;
        nt.fx.tiltAnchor += delta;
        keep.push_back (std::move (nt));
    }
    notes_ = std::move (keep);
    sortNotes();
    // coverage
    std::vector<std::pair<double, double>> cov;
    for (const auto& c : coverage_)
    {
        const double a = std::max (c.first, t0), b = std::min (c.second, t1);
        if (b > a) cov.push_back ({ a + delta, b + delta });
    }
    removeCoverage (t0, t1);
    removeCoverage (d0, d1);
    for (const auto& c : cov) addCoverage (c.first, c.second);
    takeOpen_ = false; waveTakeOpen_ = false;
    touchMaterial();
}

void NoteSession::importMaterial (double t0, double t1, const std::vector<CaptureFrame>& in, const std::vector<WaveBin>& bins)
{
    if (! (t1 >= t0)) return;
    endTake();
    // clear the range first so frames of a previous take there do not survive between new ones
    {
        const size_t a = firstFrameAtOrAfter (t0);
        size_t b = a;
        while (b < frames_.size() && frames_[b].time <= t1) ++b;
        bool voicedOld = false;
        for (size_t k = a; k < b; ++k) if (frames_[k].count > 0) { voicedOld = true; break; }
        frames_.erase (frames_.begin() + (long) a, frames_.begin() + (long) b);
        if (voicedOld) markDirty (t0, t1);
        const int64_t k0 = (int64_t) std::ceil (t0 * kWaveBinsPerSecond - 1e-6), k1 = (int64_t) std::floor (t1 * kWaveBinsPerSecond + 1e-6) - 1;
        if (k1 >= k0) writeWave (k0, k1, nullptr);
    }
    if (! in.empty()) addFrames (in.data(), in.size());
    endTake();
    if (! bins.empty()) addWaveform (bins.data(), bins.size());
    endTake();
    addCoverage (t0, t1);
    markDirty (t0, t1);
    segmentPending();
}

// ---------------------------------------------------------------------------------------
//  Persistence (little endian, varints = LEB128, svar = zig-zag LEB128).
//  v2:
//   "PTNS" u8 2 | var nFrames | per frame: svar dTimeUs, u8 count, count x (svar dPitch, u8 ampCode)
//     (pitch in 1/256 semitone, delta to the same slot of the previous frame; ampCode = 8-bit
//     level code, 0 = unknown)
//   | var nextId | var nNotes | per note: var id, var voice, f64 start, f64 end, f32 centre,
//     f32 edited, f32 modScale, f32 driftScale, u8 state, f64 stableStart, f64 stableEnd,
//     f32 vibDepth, f32 vibRate, f32 peakAmp, var nPoints, nPoints x var ((dFrameIndex << 3) | slot),
//     var nDrift, [f64 driftT0, nDrift x svar dDrift (1/256 semitone)]
//   | var nWaveRuns | per run: svar (firstBin - previous run's end), var nBins, 2 x nBins
//     level codes (min, max)
//   | u8 dirty, f64 d0, f64 d1
//  v3: v2 followed by f32 detail (0..1, the note separation detail the notes were made with).
//  v4: v3 followed by the tool edits and the capture coverage:
//   | var nFx | per edited note: var noteIndex (ascending, into the note list above), f32 gainDb,
//     u8 flags (bit 0 muted), f32 fadeIn, f32 fadeOut, f32 formant, f32 transIn, f32 transOut,
//     f32 transShape, f32 tilt, f64 tiltAnchor, f32 vibRateScale, f32 addVibCents, f32 addVibRateHz,
//     svar octave, var nDrawn, [svar firstGridIndex (time / 10 ms), nDrawn x svar dPitch (1/256)]
//   | var nCoverage | per range: f64 t0, f64 t1
//   With an octave fix the note's curve points refer to frames at (point pitch - octave); centre,
//   edited pitch and drift are stored octave-corrected.
//  v2 sessions load with the default detail (SegmentationConfig::detail), notes as stored.
//  v5: v4 followed by the timing edits (TIME tool):
//   | var nTimed | per timed note: var noteIndex (ascending), f64 timeIn, f64 timeOut
//  v1..v3 load without tool edits and without coverage; v1..v4 without timing edits.
//  v1: frames without ampCode; notes: id, voice, start, end, centre, edited, f32 flatten,
//  state, points; no waveform. Loaded with modScale = driftScale = 1 - flatten and the
//  analysis recomputed.
// ---------------------------------------------------------------------------------------
std::string NoteSession::serialize() const
{
    if (dirty_)
    {
        NoteSession copy (*this);
        copy.store_ = nullptr;
        copy.segmentPending();
        return copy.serialize();
    }
    Writer w;
    w.s.reserve (frames_.size() * 6 + notes_.size() * 120 + waveValid_ * 2 + 64);
    for (char c : kMagic) w.u8 ((uint8_t) c);
    w.u8 (kVersion);
    w.var (frames_.size());
    int64_t prevT = 0;
    int32_t prevQ[CaptureFrame::kMaxVoices] {};
    for (const CaptureFrame& f : frames_)
    {
        const int64_t tq = std::llround (f.time * 1.0e6);
        w.svar (tq - prevT); prevT = tq;
        w.u8 ((uint8_t) f.count);
        for (int k = 0; k < f.count; ++k)
        {
            const int32_t q = (int32_t) std::lround (f.midi[k] * 256.0f);
            w.svar ((int64_t) q - prevQ[k]); prevQ[k] = q;
            w.u8 (encodeAmp (f.amp[k]));
        }
    }
    w.var (nextId_);
    w.var (notes_.size());
    for (const Note& nt : notes_)
    {
        w.var (nt.id); w.var ((uint64_t) nt.voice);
        w.f64 (nt.start); w.f64 (nt.end);
        w.f32 (nt.originalCentre); w.f32 (nt.editedPitch); w.f32 (nt.modScale); w.f32 (nt.driftScale);
        w.u8 ((uint8_t) nt.state);
        w.f64 (nt.stableStart); w.f64 (nt.stableEnd);
        w.f32 (nt.vibratoDepthCents); w.f32 (nt.vibratoRateHz); w.f32 (nt.peakAmp);
        // map curve points back to (frame, slot)
        std::vector<uint64_t> refs;
        if (! nt.curve.empty())
        {
            size_t idx = firstFrameAtOrAfter (nt.curve.front().time), prev = 0;
            for (const PitchPoint& p : nt.curve)
            {
                while (idx < frames_.size() && frames_[idx].time < p.time) ++idx;
                int slot = -1;
                size_t k = idx;
                for (; k < frames_.size() && frames_[k].time == p.time && slot < 0; ++k)
                    for (int sl = 0; sl < frames_[k].count; ++sl)
                        if (frames_[k].midi[sl] == p.midi - (float) nt.fx.octave && frames_[k].amp[sl] == p.amp) { slot = sl; break; }
                if (slot < 0) { refs.clear(); break; } // invariant broken: drop the curve rather than corrupt
                --k;
                refs.push_back (((uint64_t) (k - prev) << 3) | (uint64_t) slot);
                prev = k; idx = k + 1;
            }
        }
        w.var (refs.size());
        for (uint64_t r : refs) w.var (r);
        w.var (nt.drift.size());
        if (! nt.drift.empty())
        {
            w.f64 (nt.drift.front().time);
            int32_t pq = 0;
            for (const PitchPoint& d : nt.drift)
            {
                const int32_t q = (int32_t) std::lround (d.midi * 256.0f);
                w.svar ((int64_t) q - pq); pq = q;
            }
        }
    }
    // waveform runs of consecutive captured bins
    {
        struct Run { int64_t k0; size_t off, n; };
        std::vector<Run> runs;
        std::vector<uint8_t> bytes;
        bytes.reserve (waveValid_ * 2);
        for (const auto& [ci, c] : wave_)
            for (int i = 0; i < kChunk; ++i)
            {
                const int8_t mn = c.v[(size_t) (2 * i)], mx = c.v[(size_t) (2 * i + 1)];
                if (mn > mx) continue;
                const int64_t k = ci * kChunk + i;
                if (runs.empty() || runs.back().k0 + (int64_t) runs.back().n != k) runs.push_back ({ k, bytes.size(), 0 });
                bytes.push_back ((uint8_t) mn); bytes.push_back ((uint8_t) mx);
                ++runs.back().n;
            }
        w.var (runs.size());
        int64_t prevEnd = 0;
        for (const Run& r : runs)
        {
            w.svar (r.k0 - prevEnd); w.var (r.n);
            w.s.append ((const char*) bytes.data() + r.off, 2 * r.n);
            prevEnd = r.k0 + (int64_t) r.n;
        }
    }
    w.u8 (0); w.f64 (0.0); w.f64 (0.0);
    w.f32 (cfg_.detail);
    // v4: tool edits + coverage
    {
        size_t nFx = 0;
        for (const Note& nt : notes_) if (! nt.fx.isDefault() || ! nt.drawn.empty()) ++nFx;
        w.var (nFx);
        for (size_t i = 0; i < notes_.size(); ++i)
        {
            const Note& nt = notes_[i];
            if (nt.fx.isDefault() && nt.drawn.empty()) continue;
            const NoteFx& fx = nt.fx;
            w.var (i);
            w.f32 (fx.gainDb); w.u8 (fx.muted ? 1 : 0); w.f32 (fx.fadeIn); w.f32 (fx.fadeOut); w.f32 (fx.formantSemis);
            w.f32 (fx.transIn); w.f32 (fx.transOut); w.f32 (fx.transShape); w.f32 (fx.tilt); w.f64 (fx.tiltAnchor);
            w.f32 (fx.vibRateScale); w.f32 (fx.addVibCents); w.f32 (fx.addVibRateHz); w.svar (fx.octave);
            w.var (nt.drawn.size());
            if (! nt.drawn.empty())
            {
                w.svar (std::llround (nt.drawn.front().time / kDriftStep));
                int32_t pq = 0;
                for (const PitchPoint& d : nt.drawn)
                {
                    const int32_t q = (int32_t) std::lround (d.midi * 256.0f);
                    w.svar ((int64_t) q - pq); pq = q;
                }
            }
        }
        w.var (coverage_.size());
        for (const auto& c : coverage_) { w.f64 (c.first); w.f64 (c.second); }
    }
    // v5: timing edits
    {
        size_t nT = 0;
        for (const Note& nt : notes_) if (nt.isTimed()) ++nT;
        w.var (nT);
        for (size_t i = 0; i < notes_.size(); ++i)
            if (notes_[i].isTimed()) { w.var (i); w.f64 (notes_[i].timeIn); w.f64 (notes_[i].timeOut); }
    }
    return std::move (w.s);
}

bool NoteSession::deserialize (const std::string& data)
{
    Reader r { (const unsigned char*) data.data(), (const unsigned char*) data.data() + data.size() };
    for (char c : kMagic) if (r.u8() != (uint8_t) c) return false;
    const uint8_t ver = r.u8();
    if ((ver < 1 || ver > 5) || ! r.ok) return false;
    const bool v2 = ver >= 2;   // v3 = v2 + detail
    const uint64_t nF = r.var();
    if (! r.ok || nF > data.size()) return false;
    std::vector<CaptureFrame> fr ((size_t) nF);
    int64_t prevT = 0;
    int32_t prevQ[CaptureFrame::kMaxVoices] {};
    for (CaptureFrame& f : fr)
    {
        prevT += r.svar();
        f.time = (double) prevT * 1.0e-6;
        f.count = r.u8();
        if (f.count > CaptureFrame::kMaxVoices) return false;
        for (int k = 0; k < f.count; ++k)
        {
            prevQ[k] = (int32_t) (prevQ[k] + r.svar());
            f.midi[k] = (float) prevQ[k] / 256.0f;
            if (v2)
            {
                const uint8_t ac = r.u8();
                if (ac > 127) return false;
                f.amp[k] = decodeFast (ac);
            }
        }
        if (! r.ok) return false;
    }
    for (size_t i = 1; i < fr.size(); ++i) if (fr[i].time < fr[i - 1].time) return false;
    const uint64_t nextId = r.var();
    const uint64_t nN = r.var();
    if (! r.ok || nN > data.size() || nextId > 0xffffffffull) return false;
    std::vector<Note> nts ((size_t) nN);
    for (Note& nt : nts)
    {
        const uint64_t id = r.var(), voice = r.var();
        if (id == 0 || id >= nextId || voice > 1024) return false;
        nt.id = (uint32_t) id; nt.voice = (int) voice;
        nt.start = r.f64(); nt.end = r.f64();
        nt.originalCentre = r.f32(); nt.editedPitch = r.f32();
        if (v2) { nt.modScale = r.f32(); nt.driftScale = r.f32(); }
        else nt.modScale = nt.driftScale = 1.0f - std::clamp (r.f32(), 0.0f, 1.0f);
        const uint8_t st = r.u8();
        if (st > 2) return false;
        nt.state = (NoteState) st;
        if (v2)
        {
            nt.stableStart = r.f64(); nt.stableEnd = r.f64();
            nt.vibratoDepthCents = r.f32(); nt.vibratoRateHz = r.f32(); nt.peakAmp = r.f32();
        }
        const uint64_t np = r.var();
        if (! r.ok || np > fr.size()) return false;
        nt.curve.reserve ((size_t) np);
        uint64_t idx = 0;
        for (uint64_t k = 0; k < np; ++k)
        {
            const uint64_t v = r.var();
            idx += v >> 3;
            const int slot = (int) (v & 7);
            if (! r.ok || idx >= fr.size() || slot >= fr[(size_t) idx].count) return false;
            nt.curve.push_back ({ fr[(size_t) idx].time, fr[(size_t) idx].midi[slot], fr[(size_t) idx].amp[slot] });
        }
        if (v2)
        {
            const uint64_t nd = r.var();
            if (! r.ok || nd > data.size()) return false;
            if (nd > 0)
            {
                const double t0 = r.f64();
                if (! std::isfinite (t0)) return false;
                nt.drift.reserve ((size_t) nd);
                int32_t pq = 0;
                for (uint64_t k = 0; k < nd; ++k)
                {
                    pq = (int32_t) (pq + r.svar());
                    const double g = t0 + (double) k * kDriftStep;
                    nt.drift.push_back ({ g, (float) pq / 256.0f, curveAmpAt (nt.curve, g) });
                }
            }
        }
        if (! r.ok) return false;
        for (float x : { nt.originalCentre, nt.editedPitch, nt.modScale, nt.driftScale, nt.vibratoDepthCents, nt.vibratoRateHz, nt.peakAmp })
            if (! std::isfinite (x)) return false;
        if (! std::isfinite (nt.start) || ! std::isfinite (nt.end) || ! std::isfinite (nt.stableStart) || ! std::isfinite (nt.stableEnd)) return false;
        nt.modScale = std::clamp (nt.modScale, 0.0f, 2.0f); nt.driftScale = std::clamp (nt.driftScale, 0.0f, 2.0f);
        if (! v2)
        {
            analyseNoteImpl (nt, cfg_);
            if (nt.state == NoteState::Auto) nt.editedPitch = nt.originalCentre;
        }
    }
    struct Run { int64_t k0; size_t off, n; };
    std::vector<Run> runs;
    if (v2)
    {
        const uint64_t nr = r.var();
        if (! r.ok || nr > data.size()) return false;
        int64_t prevEnd = 0;
        for (uint64_t k = 0; k < nr; ++k)
        {
            const int64_t k0 = prevEnd + r.svar();
            const uint64_t len = r.var();
            if (! r.ok || len == 0 || len > (uint64_t) (r.e - r.p) / 2 || (k > 0 && k0 <= prevEnd - 1)) return false;
            const size_t off = (size_t) (r.p - (const unsigned char*) data.data());
            for (uint64_t q = 0; q < len; ++q)
            {
                const int8_t mn = (int8_t) r.p[2 * q], mx = (int8_t) r.p[2 * q + 1];
                if (mn > mx || mn == -128) return false;
            }
            r.p += 2 * len;
            runs.push_back ({ k0, off, (size_t) len });
            prevEnd = k0 + (int64_t) len;
        }
    }
    const uint8_t dirty = r.u8();
    const double d0 = r.f64(), d1 = r.f64();
    float detail = SegmentationConfig {}.detail;
    if (ver >= 3)
    {
        detail = r.f32();
        if (! (detail >= 0.0f && detail <= 1.0f)) return false;
    }
    std::vector<std::pair<double, double>> cov;
    if (ver >= 4)
    {
        const uint64_t nFx = r.var();
        if (! r.ok || nFx > nts.size()) return false;
        uint64_t prevIdx = 0;
        for (uint64_t q = 0; q < nFx; ++q)
        {
            const uint64_t idx = r.var();
            if (! r.ok || idx >= nts.size() || (q > 0 && idx <= prevIdx)) return false;
            prevIdx = idx;
            Note& nt = nts[(size_t) idx];
            NoteFx& fx = nt.fx;
            fx.gainDb = r.f32(); fx.muted = (r.u8() & 1) != 0; fx.fadeIn = r.f32(); fx.fadeOut = r.f32(); fx.formantSemis = r.f32();
            fx.transIn = r.f32(); fx.transOut = r.f32(); fx.transShape = r.f32(); fx.tilt = r.f32(); fx.tiltAnchor = r.f64();
            fx.vibRateScale = r.f32(); fx.addVibCents = r.f32(); fx.addVibRateHz = r.f32();
            const int64_t oct = r.svar();
            if (! r.ok || oct < -24 || oct > 24 || oct % 12 != 0) return false;
            fx.octave = (int) oct;
            for (float x : { fx.gainDb, fx.fadeIn, fx.fadeOut, fx.formantSemis, fx.transIn, fx.transOut, fx.transShape, fx.tilt,
                             fx.vibRateScale, fx.addVibCents, fx.addVibRateHz })
                if (! std::isfinite (x)) return false;
            if (! std::isfinite (fx.tiltAnchor) || fx.fadeIn < 0.0f || fx.fadeOut < 0.0f || fx.transIn < 0.0f || fx.transOut < 0.0f
                || fx.vibRateScale <= 0.0f || fx.addVibCents < 0.0f || fx.addVibRateHz <= 0.0f) return false;
            const uint64_t nd = r.var();
            if (! r.ok || nd > data.size() || nd == 1) return false;
            if (nd > 0)
            {
                const int64_t k0 = r.svar();
                int32_t pq = 0;
                nt.drawn.reserve ((size_t) nd);
                for (uint64_t k = 0; k < nd; ++k)
                {
                    pq = (int32_t) (pq + r.svar());
                    nt.drawn.push_back ({ (double) (k0 + (int64_t) k) * kDriftStep, (float) pq / 256.0f, 0.0f });
                }
            }
            // curve points were rebuilt from the (detected) frames: back into the corrected domain
            if (fx.octave != 0) for (PitchPoint& p : nt.curve) p.midi += (float) fx.octave;
        }
        const uint64_t nc = r.var();
        if (! r.ok || nc > data.size()) return false;
        for (uint64_t k = 0; k < nc; ++k)
        {
            const double a = r.f64(), b = r.f64();
            if (! r.ok || ! std::isfinite (a) || ! std::isfinite (b) || ! (b > a) || (! cov.empty() && a < cov.back().second)) return false;
            cov.push_back ({ a, b });
        }
    }
    if (ver >= 5)
    {
        const uint64_t nT = r.var();
        if (! r.ok || nT > nts.size()) return false;
        uint64_t prevIdx = 0;
        for (uint64_t q = 0; q < nT; ++q)
        {
            const uint64_t idx = r.var();
            if (! r.ok || idx >= nts.size() || (q > 0 && idx <= prevIdx)) return false;
            prevIdx = idx;
            Note& nt = nts[(size_t) idx];
            nt.timeIn = r.f64(); nt.timeOut = r.f64();
            if (! r.ok || ! std::isfinite (nt.timeIn) || ! std::isfinite (nt.timeOut) || ! (nt.outEnd() > nt.outStart())) return false;
        }
    }
    if (! r.ok) return false;
    {
        std::vector<uint32_t> ids;
        for (const Note& nt : nts) ids.push_back (nt.id);
        std::sort (ids.begin(), ids.end());
        if (std::adjacent_find (ids.begin(), ids.end()) != ids.end()) return false;
    }
    frames_ = std::move (fr);
    notes_ = std::move (nts);
    nextId_ = (uint32_t) nextId;
    dirty_ = dirty != 0; dirty0_ = d0; dirty1_ = d1;
    cfg_.detail = detail;
    takeOpen_ = false;
    wave_.clear(); waveValid_ = 0; waveTakeOpen_ = false;
    for (const Run& rn : runs) writeWave (rn.k0, rn.k0 + (int64_t) rn.n - 1, (const int8_t*) data.data() + rn.off);
    if (ver < 4)
    {   // older sessions: everything captured counts as covered (voiced frames +- 0.1 s)
        cov.clear();
        double a = 0.0, b = -1.0;
        for (const CaptureFrame& f : frames_)
        {
            if (f.count == 0) continue;
            if (b >= a && f.time - b <= 0.25) { b = f.time; continue; }
            if (b >= a) cov.push_back ({ a - 0.1, b + 0.1 });
            a = b = f.time;
        }
        if (b >= a) cov.push_back ({ a - 0.1, b + 0.1 });
        std::vector<std::pair<double, double>> m;
        for (const auto& c : cov) if (! m.empty() && c.first <= m.back().second) m.back().second = c.second; else m.push_back (c);
        cov = std::move (m);
    }
    coverage_ = std::move (cov);
    ++coverageRevision_;
    sortNotes();
    touchMaterial();
    return true;
}

// ---------------------------------------------------------------------------------------
//  Realtime table
// ---------------------------------------------------------------------------------------
namespace { void remapNoteLinear (Note& n, double os, double oe); }
std::unique_ptr<OverrideTable> NoteSession::buildOverrideTable() const
{
    auto t = std::make_unique<OverrideTable>();
    t->version = tableVersion_ + 1;
    bool anyEdit = false;
    for (const Note& nt : notes_) if (nt.state != NoteState::Auto || nt.fx.hasLevelEdits()) { anyEdit = true; break; }
    if (! anyEdit) { t->segStart.push_back (0); return t; }
    // Timing edits: the engines hear a timed section at its out time, so the table holds every note
    // that the timing map moves at its out position (a linear remap of the note).
    std::vector<Note> mappedNotes;
    const PiecewiseMap& tm = timingMap();
    if (! tm.empty())
    {
        mappedNotes = notes_;
        for (Note& n : mappedNotes)
        {
            const double os = tm.inverse (n.start), oe = tm.inverse (n.end);
            if (std::fabs (os - n.start) > 1.0e-9 || std::fabs (oe - n.end) > 1.0e-9) remapNoteLinear (n, os, oe);
        }
    }
    const std::vector<Note>& notesT = tm.empty() ? notes_ : mappedNotes;

    // all notes go in: an unedited note that is closer to the detected pitch must win the
    // match (and return "no override") instead of letting a neighbouring edited voice grab it
    std::vector<size_t> idx;
    for (size_t i = 0; i < notesT.size(); ++i) if (notesT[i].end > notesT[i].start) idx.push_back (i);
    t->entries.reserve (idx.size());
    std::vector<float> dev;
    for (size_t i : idx)
    {
        const Note& nt = notesT[i];
        OverrideEntry e;
        e.centre = detectedCentre (nt); e.centreTrue = nt.originalCentre; e.edited = nt.editedPitch; e.state = nt.state;
        e.modScale = nt.modScale; e.driftScale = nt.driftScale;
        e.span = nt.span(); e.fx = nt.fx;
        if (nt.state == NoteState::Manual && ! nt.drift.empty())
        {
            e.driftOff = (uint32_t) t->driftPool.size();
            e.driftCount = (uint32_t) nt.drift.size();
            e.driftT0 = nt.drift.front().time;
            for (const PitchPoint& d : nt.drift) t->driftPool.push_back (d.midi);
        }
        if (nt.state == NoteState::Manual && nt.drawn.size() >= 2)
        {
            e.drawnOff = (uint32_t) t->drawnPool.size();
            e.drawnCount = (uint32_t) nt.drawn.size();
            e.drawnT0 = nt.drawn.front().time;
            for (const PitchPoint& d : nt.drawn) t->drawnPool.push_back (d.midi);
        }
        dev.clear();
        for (const PitchPoint& p : nt.curve) dev.push_back (std::fabs (p.midi - nt.originalCentre));
        float d95 = 0.0f;
        if (! dev.empty())
        {
            const size_t k = (dev.size() * 95) / 100;
            std::nth_element (dev.begin(), dev.begin() + (long) std::min (k, dev.size() - 1), dev.end());
            d95 = dev[std::min (k, dev.size() - 1)];
        }
        e.radius = std::clamp (d95 + 0.3f, 1.0f, 2.0f); // wide vibrato still matches
        t->entries.push_back (e);
    }
    // elementary segments via a sweep
    std::vector<double> b;
    for (size_t i : idx) { b.push_back (notesT[i].start); b.push_back (notesT[i].end); }
    std::sort (b.begin(), b.end());
    b.erase (std::unique (b.begin(), b.end()), b.end());
    std::vector<uint32_t> byStart (idx.size());
    std::iota (byStart.begin(), byStart.end(), 0u);
    std::sort (byStart.begin(), byStart.end(), [&] (uint32_t x, uint32_t y) { return notesT[idx[x]].start < notesT[idx[y]].start; });
    std::vector<uint32_t> active;
    size_t next = 0;
    t->bounds = b;
    t->segStart.reserve (b.size());
    for (size_t s = 0; s + 1 < b.size(); ++s)
    {
        active.erase (std::remove_if (active.begin(), active.end(), [&] (uint32_t e) { return notesT[idx[e]].end <= b[s]; }), active.end());
        while (next < byStart.size() && notesT[idx[byStart[next]]].start <= b[s]) active.push_back (byStart[next++]);
        t->segStart.push_back ((uint32_t) t->refs.size());
        t->refs.insert (t->refs.end(), active.begin(), active.end());
    }
    t->segStart.push_back ((uint32_t) t->refs.size());
    t->buildGrid();
    return t;
}

void NoteSession::publish()
{
    if (store_ != nullptr)
    {
        auto t = buildOverrideTable();
        tableVersion_ = t->version;
        store_->publish (std::move (t));
    }
    tableDirty_ = false;
}


// ---------------------------------------------------------------------------------------
//  Timing edits (TIME tool), warping (tempo lock), take material
// ---------------------------------------------------------------------------------------
namespace {
// Linear remap of a note's times: t -> os + (t - start) * k. Used to put timed notes into out time
// for the realtime table.
void remapNoteLinear (Note& n, double os, double oe)
{
    const double len = n.end - n.start;
    if (! (len > 1.0e-9) || ! (oe > os)) return;
    const double k = (oe - os) / len, s0 = n.start;
    auto f = [&] (double t) { return os + (t - s0) * k; };
    auto finv = [&] (double t) { return s0 + (t - os) / k; };
    n.stableStart = f (n.stableStart); n.stableEnd = f (n.stableEnd);
    for (PitchPoint& p : n.curve) p.time = f (p.time);
    if (! n.drift.empty())
    {
        const std::vector<PitchPoint> old = n.drift;
        const double a = f (old.front().time), b = f (old.back().time);
        const size_t cnt = (size_t) std::max (1.0, std::floor ((b - a) / kDriftStep + 1e-9) + 1.0);
        n.drift.clear();
        for (size_t i = 0; i < cnt; ++i)
        {
            const double t = a + (double) i * kDriftStep;
            const float v = n.originalCentre + driftSlowAt ([&old] (uint32_t q) { return old[q].midi; }, (uint32_t) old.size(), old.front().time, n.originalCentre, std::min (finv (t), old.back().time));
            n.drift.push_back ({ t, v, 0.0f });
        }
    }
    if (n.drawn.size() >= 2)
    {
        const std::vector<PitchPoint> old = n.drawn;
        const long g0 = (long) std::ceil (f (old.front().time) / kDriftStep - 1e-9), g1 = (long) std::floor (f (old.back().time) / kDriftStep + 1e-9);
        n.drawn.clear();
        for (long g = g0; g <= g1; ++g)
        {
            float v = 0.0f;
            drawnAt ([&old] (uint32_t q) { return old[q].midi; }, (uint32_t) old.size(), old.front().time, std::max (old.front().time, std::min (old.back().time, finv ((double) g * kDriftStep))), v);
            n.drawn.push_back ({ (double) g * kDriftStep, v, 0.0f });
        }
        if (n.drawn.size() < 2) n.drawn.clear();
    }
    n.fx.tiltAnchor = f (n.fx.tiltAnchor);
    n.fx.tilt = (float) (n.fx.tilt / k);
    n.fx.fadeIn = (float) (n.fx.fadeIn * k); n.fx.fadeOut = (float) (n.fx.fadeOut * k);
    n.fx.transIn = (float) (n.fx.transIn * k); n.fx.transOut = (float) (n.fx.transOut * k);
    n.vibratoRateHz = (float) (n.vibratoRateHz / k);
    n.start = os; n.end = oe;
    n.timeIn = n.timeOut = 0.0;
}

uint64_t fnvMix (uint64_t h, double v) { uint64_t b; std::memcpy (&b, &v, 8); for (int i = 0; i < 8; ++i) { h ^= (b >> (8 * i)) & 0xff; h *= 1099511628211ull; } return h; }
}

void NoteSession::rebuildTimingMap() const
{
    if (timingMapRev_ == revision_) return;
    timingMapRev_ = revision_;
    timingMap_.clear();
    warped_.clear();
    struct Pt { double src, out; };
    std::vector<Pt> pts;
    uint64_t sig = 1469598103934665603ull;
    for (const Note& n : notes_)
        if (n.isTimed() && n.end > n.start)
        {
            // slope-1 pads of up to 30 ms outside the note (its attack / release tail move with it, and
            // the stretch or squeeze of the gap stays clear of the onset), never closer than halfway
            // to another note
            double padA = 0.03, padB = 0.03;
            for (const Note& o : notes_)
            {
                if (o.id == n.id) continue;
                if (o.end <= n.start + 1.0e-9) padA = std::min (padA, 0.5 * (n.start - o.end));
                if (o.outEnd() <= n.outStart() + 1.0e-9) padA = std::min (padA, 0.5 * (n.outStart() - o.outEnd()));
                if (o.start >= n.end - 1.0e-9) padB = std::min (padB, 0.5 * (o.start - n.end));
                if (o.outStart() >= n.outEnd() - 1.0e-9) padB = std::min (padB, 0.5 * (o.outStart() - n.outEnd()));
            }
            if (padA > 0.002) pts.push_back ({ n.start - padA, n.outStart() - padA });
            pts.push_back ({ n.start, n.outStart() });
            pts.push_back ({ n.end, n.outEnd() });
            if (padB > 0.002) pts.push_back ({ n.end + padB, n.outEnd() + padB });
            sig = fnvMix (fnvMix (fnvMix (fnvMix (fnvMix (sig, (double) n.id), n.start), n.end), n.timeIn), n.timeOut);
        }
    timingSig_ = sig;
    if (pts.empty()) return;
    std::sort (pts.begin(), pts.end(), [] (const Pt& a, const Pt& b) { return a.src < b.src || (a.src == b.src && a.out < b.out); });
    // identity anchors: the nearest untimed note boundary outside the cluster (<= 1 s away), else 0.3 s
    auto identityBefore = [this] (double lo)
    {
        double best = lo - 0.3;
        for (const Note& n : notes_)
            if (! n.isTimed() && n.end <= lo - 0.002 && n.end >= lo - 1.0) best = std::max (best, n.end);
        return std::min (best, lo - 0.002);
    };
    auto identityAfter = [this] (double hi)
    {
        double best = hi + 0.3;
        for (const Note& n : notes_)
            if (! n.isTimed() && n.start >= hi + 0.002 && n.start <= hi + 1.0) best = std::min (best, n.start);
        return std::max (best, hi + 0.002);
    };
    size_t i = 0;
    while (i < pts.size())
    {
        const double lo = identityBefore (std::min (pts[i].src, pts[i].out));
        size_t j = i;
        double hi = std::max (pts[i].src, pts[i].out), hiId = identityAfter (hi);
        while (j + 1 < pts.size() && std::min (pts[j + 1].src, pts[j + 1].out) < hiId)
        {
            ++j;
            hi = std::max (hi, std::max (pts[j].src, pts[j].out));
            hiId = identityAfter (hi);
        }
        if (! timingMap_.empty() && lo <= timingMap_.x.back())
        {   // overlaps the previous cluster's identity end: continue it
            timingMap_.x.pop_back(); timingMap_.y.pop_back();
        }
        else timingMap_.add (lo, lo);
        for (size_t k = i; k <= j; ++k) timingMap_.add (pts[k].out, pts[k].src);   // non-monotonic ones are dropped
        timingMap_.add (hiId, hiId);
        i = j + 1;
    }
    // warped ranges: between consecutive identity anchors that enclose non-identity ones
    {
        const auto& X = timingMap_.x; const auto& Y = timingMap_.y;
        size_t a = 0;
        while (a < X.size())
        {
            size_t b = a + 1;
            bool warpedSeg = false;
            while (b < X.size() && std::fabs (X[b] - Y[b]) > 1.0e-9) { warpedSeg = true; ++b; }
            if (b < X.size() && warpedSeg) warped_.push_back ({ X[a], X[b] });
            a = b;
        }
    }
    if (timingMap_.isIdentity (1.0e-9)) { timingMap_.clear(); warped_.clear(); }
}

const PiecewiseMap& NoteSession::timingMap() const { rebuildTimingMap(); return timingMap_; }
std::vector<std::pair<double, double>> NoteSession::warpedRanges() const { rebuildTimingMap(); return warped_; }
uint64_t NoteSession::timingRevision() const { rebuildTimingMap(); return timingSig_; }

bool NoteSession::hasTiming() const
{
    for (const Note& n : notes_) if (n.isTimed()) return true;
    return false;
}

bool NoteSession::setTiming (uint32_t id, double os, double oe)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (os) || ! std::isfinite (oe)) return false;
    const double len = nt->end - nt->start;
    if (! (len > 0.0)) return false;
    const double kInfT = 1.0e18;
    Note* prev = nullptr;
    Note* next = nullptr;
    for (Note& n : notes_)
    {
        if (&n == nt || n.voice != nt->voice) continue;
        if (n.end <= nt->start + 1.0e-6 && (prev == nullptr || n.end > prev->end)) prev = &n;
        if (n.start >= nt->end - 1.0e-6 && (next == nullptr || n.start < next->start)) next = &n;
    }
    const double curS = nt->outStart(), curE = nt->outEnd();
    const bool prevAtt = prev != nullptr && nt->start - prev->end <= kAttachGap;
    const bool nextAtt = next != nullptr && next->start - nt->end <= kAttachGap;
    const double gapP = prevAtt ? curS - prev->outEnd() : 0.0;
    const double gapN = nextAtt ? next->outStart() - curE : 0.0;
    auto minLen = [] (double l) { return std::max (0.02, 0.25 * l); };
    // allowed range of the new out start (prev) and out end (next)
    double sLo = 0.0, sHi = kInfT, eLo = -kInfT, eHi = kInfT;
    if (prev != nullptr)
    {
        if (prevAtt) { sLo = prev->outStart() + minLen (prev->length()) + gapP; sHi = prev->outStart() + 4.0 * prev->length() + gapP; }
        else sLo = std::max (sLo, prev->outEnd() + 0.01);
    }
    if (next != nullptr)
    {
        if (nextAtt) { eLo = next->outEnd() - 4.0 * next->length() - gapN; eHi = next->outEnd() - minLen (next->length()) - gapN; }
        else eHi = next->outStart() - 0.01;
    }
    if (std::fabs ((os - curS) - (oe - curE)) < 1.0e-9)
    {   // a move: one delta for both ends
        const double dLo = std::max (sLo - curS, eLo - curE), dHi = std::min (sHi - curS, eHi - curE);
        double d = os - curS;
        d = dLo > dHi ? 0.0 : std::min (std::max (d, dLo), dHi);
        os = curS + d; oe = curE + d;
    }
    else
    {
        const double mn = minLen (len), mx = 4.0 * len;
        if (os != curS) os = std::min (std::max (os, std::max (sLo, oe - mx)), std::min (sHi, oe - mn));
        if (oe != curE) oe = std::min (std::max (oe, std::max (eLo, os + mn)), std::min (eHi, os + mx));
        if (! (oe - os >= mn - 1.0e-9 && oe - os <= mx + 1.0e-9)) return false;
    }
    auto clean = [] (double v) { return std::fabs (v) < 1.0e-9 ? 0.0 : v; };
    nt->timeIn = clean (os - nt->start);
    nt->timeOut = clean (oe - nt->end);
    if (prevAtt) prev->timeOut = clean ((os - gapP) - prev->end);
    if (nextAtt) next->timeIn = clean ((oe + gapN) - next->start);
    touch();
    return true;
}

bool NoteSession::resetTiming (uint32_t id)
{
    const Note* n = findNote (id);
    if (n == nullptr) return false;
    if (! n->isTimed()) return true;
    const double s = n->start, e = n->end;
    if (! setTiming (id, s, e)) return false;
    if (Note* m = find (id)) { m->timeIn = m->timeOut = 0.0; }
    touch();
    return true;
}

void NoteSession::warp (const PiecewiseMap& w)
{
    if (w.empty() || w.isIdentity (1.0e-12)) return;
    // frames
    for (CaptureFrame& f : frames_) f.time = quantTime (w.map (f.time));
    // waveform: every new bin takes the old bin under its centre
    {
        std::vector<std::pair<int64_t, int64_t>> runs;   // old bin runs
        for (const auto& [ci, c] : wave_)
            for (int i = 0; i < kChunk; ++i)
            {
                if (c.v[(size_t) (2 * i)] > c.v[(size_t) (2 * i + 1)]) continue;
                const int64_t k = ci * kChunk + i;
                if (! runs.empty() && runs.back().second + 1 == k) runs.back().second = k;
                else runs.push_back ({ k, k });
            }
        auto codeAt = [this] (int64_t k, int8_t& mn, int8_t& mx)
        {
            auto it = wave_.find (floorDiv (k, kChunk));
            if (it == wave_.end()) { mn = 127; mx = -127; return; }
            const int i = (int) (k - it->first * kChunk);
            mn = it->second.v[(size_t) (2 * i)]; mx = it->second.v[(size_t) (2 * i + 1)];
        };
        struct NewRun { int64_t k0; std::vector<int8_t> codes; };
        std::vector<NewRun> out;
        for (const auto& r : runs)
        {
            const double a = w.map ((double) r.first / kWaveBinsPerSecond), b = w.map ((double) (r.second + 1) / kWaveBinsPerSecond);
            const int64_t n0 = (int64_t) std::floor (a * kWaveBinsPerSecond + 1e-6), n1 = (int64_t) std::ceil (b * kWaveBinsPerSecond - 1e-6) - 1;
            if (n1 < n0) continue;
            NewRun nr { n0, std::vector<int8_t> ((size_t) (2 * (n1 - n0 + 1))) };
            for (int64_t k = n0; k <= n1; ++k)
            {
                int64_t ok = (int64_t) std::floor (w.inverse (((double) k + 0.5) / kWaveBinsPerSecond) * kWaveBinsPerSecond);
                ok = std::min (std::max (ok, r.first), r.second);
                codeAt (ok, nr.codes[(size_t) (2 * (k - n0))], nr.codes[(size_t) (2 * (k - n0) + 1)]);
            }
            out.push_back (std::move (nr));
        }
        wave_.clear(); waveValid_ = 0;
        for (const NewRun& nr : out) writeWave (nr.k0, nr.k0 + (int64_t) nr.codes.size() / 2 - 1, nr.codes.data());
    }
    // notes
    for (Note& n : notes_)
    {
        const double os = w.map (n.outStart()), oe = w.map (n.outEnd());
        const double ns = w.map (n.start), ne = w.map (n.end);
        const double rate = n.end > n.start ? (ne - ns) / (n.end - n.start) : 1.0;
        n.stableStart = w.map (n.stableStart); n.stableEnd = w.map (n.stableEnd);
        for (PitchPoint& p : n.curve) p.time = quantTime (w.map (p.time));
        if (! n.drift.empty())
        {
            const std::vector<PitchPoint> old = n.drift;
            const double a = w.map (old.front().time), b = w.map (old.back().time);
            const size_t cnt = (size_t) std::max (1.0, std::floor ((b - a) / kDriftStep + 1e-9) + 1.0);
            n.drift.clear();
            for (size_t i = 0; i < cnt; ++i)
            {
                const double t = a + (double) i * kDriftStep;
                const double src = std::min (w.inverse (t), old.back().time);
                n.drift.push_back ({ t, n.originalCentre + driftSlowAt ([&old] (uint32_t q) { return old[q].midi; }, (uint32_t) old.size(), old.front().time, n.originalCentre, src), curveAmpAt (n.curve, t) });
            }
        }
        if (n.drawn.size() >= 2)
        {
            const std::vector<PitchPoint> old = n.drawn;
            const long g0 = (long) std::ceil (w.map (old.front().time) / kDriftStep - 1e-9), g1 = (long) std::floor (w.map (old.back().time) / kDriftStep + 1e-9);
            n.drawn.clear();
            for (long g = g0; g <= g1; ++g)
            {
                float v = 0.0f;
                drawnAt ([&old] (uint32_t q) { return old[q].midi; }, (uint32_t) old.size(), old.front().time,
                         std::max (old.front().time, std::min (old.back().time, w.inverse ((double) g * kDriftStep))), v);
                n.drawn.push_back ({ (double) g * kDriftStep, v, 0.0f });
            }
            if (n.drawn.size() < 2) n.drawn.clear();
        }
        n.fx.tilt = (float) (n.fx.tilt / std::max (1.0e-6, w.slopeAt (n.fx.tiltAnchor)));
        n.fx.tiltAnchor = w.map (n.fx.tiltAnchor);
        n.fx.fadeIn = (float) (n.fx.fadeIn * rate); n.fx.fadeOut = (float) (n.fx.fadeOut * rate);
        n.fx.transIn = (float) (n.fx.transIn * rate); n.fx.transOut = (float) (n.fx.transOut * rate);
        if (rate > 0.0) n.vibratoRateHz = (float) (n.vibratoRateHz / rate);
        n.start = ns; n.end = ne;
        n.timeIn = std::fabs (os - ns) < 1.0e-9 ? 0.0 : os - ns;
        n.timeOut = std::fabs (oe - ne) < 1.0e-9 ? 0.0 : oe - ne;
    }
    sortNotes();
    for (auto& c : coverage_) { c.first = w.map (c.first); c.second = w.map (c.second); }
    ++coverageRevision_;
    if (dirty_) { dirty0_ = w.map (dirty0_); dirty1_ = w.map (dirty1_); }
    takeOpen_ = false; waveTakeOpen_ = false;
    touchMaterial();
}

void NoteSession::extractMaterial (double t0, double t1, std::vector<CaptureFrame>& fr, std::vector<WaveBin>& bins) const
{
    fr.clear(); bins.clear();
    for (size_t i = firstFrameAtOrAfter (t0); i < frames_.size() && frames_[i].time <= t1; ++i) fr.push_back (frames_[i]);
    const int64_t k0 = (int64_t) std::ceil (t0 * kWaveBinsPerSecond - 1e-6), k1 = (int64_t) std::floor (t1 * kWaveBinsPerSecond + 1e-6) - 1;
    for (int64_t k = k0; k <= k1; ++k)
    {
        auto it = wave_.find (floorDiv (k, kChunk));
        if (it == wave_.end()) { k = (floorDiv (k, kChunk) + 1) * kChunk - 1; continue; }
        const int i = (int) (k - it->first * kChunk);
        const int8_t mn = it->second.v[(size_t) (2 * i)], mx = it->second.v[(size_t) (2 * i + 1)];
        if (mn > mx) continue;
        bins.push_back ({ k, decodeLevel (mn), decodeLevel (mx) });
    }
}


} // namespace polytune::notes
