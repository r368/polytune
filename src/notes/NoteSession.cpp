// NoteSession implementation: capture ingest (punch-in), voice tracking, note segmentation,
// edits, persistence and override-table building. Message thread only.
#include "NoteSession.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace polytune::notes {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

double quantTime (double t) { return (double) std::llround (t * 1.0e6) * 1.0e-6; }
float quantPitch (float m) { return (float) std::lround (m * 256.0f) / 256.0f; }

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
        double zr = std::cos (2.0 * M_PI * kF0 * dt), zi = std::sin (2.0 * M_PI * kF0 * dt);
        const double dr = std::cos (2.0 * M_PI * kDf * dt), di = std::sin (2.0 * M_PI * kDf * dt);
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
        if (res < bestRes) { bestRes = res; bw = 2.0 * M_PI * (kF0 + kDf * k); for (int p = 0; p < 4; ++p) bx[p] = x[p]; }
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

struct Seg { size_t a, b; double t0, t1; float centre; };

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

    std::vector<Seg> segs;
    for (size_t k = 0; k < starts.size(); ++k)
    {
        const size_t sa = starts[k], sb = k + 1 < starts.size() ? starts[k + 1] : n;
        segs.push_back ({ sa, sb, 0.0, 0.0, 0.0f });
    }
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
            if (std::fabs (segs[k].centre - segs[k + 1].centre) < 0.75f * cfg.splitSemis)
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
            const NoteModel u = noteModel (a, segs[k].a, segs[k + 1].b, cfg, true);
            const double amp = std::hypot (u.sa, u.ca);
            const double dur = a.t[segs[k + 1].b - 1] - a.t[segs[k].a];
            if (u.vib && amp >= 0.25 && amp <= 1.4 && dur * u.w >= 2.0 * M_PI && u.rms <= std::min (0.2, 0.3 * amp))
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
            if (k + 1 < segs.size() && std::fabs (segs[k].centre - segs[k + 1].centre) < 0.75f * cfg.splitSemis) again = true;
        }
        if (! again) break;
    }
    // a last merge if refinement produced a short segment on the final pass
    for (size_t k = 0; k < segs.size() && segs.size() > 1;)
    {
        const bool same = k > 0 && std::fabs (segs[k].centre - segs[k - 1].centre) < 0.75f * cfg.splitSemis;
        if (segs[k].t1 - segs[k].t0 >= cfg.minNoteLength && ! same) { ++k; continue; }
        const size_t into = k == 0 ? 1 : k - 1;
        const size_t lo = std::min (into, k), hi = std::max (into, k);
        segs[lo].b = segs[hi].b; segs[lo].t1 = segs[hi].t1;
        segs.erase (segs.begin() + (long) hi);
        segs[lo].centre = centreOf (a, segs[lo].a, segs[lo].b);
        k = 0;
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
            tracks[o.track].push_back ({ fr.time, fr.midi[pr.p] });
            o.lastT = fr.time; o.lastP = fr.midi[pr.p];
        }
        for (int p = 0; p < fr.count; ++p)
            if (! usedP[p])
            {
                tracks.emplace_back();
                tracks.back().push_back ({ fr.time, fr.midi[p] });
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
constexpr uint8_t kVersion = 1;

} // namespace

// =======================================================================================

float estimateCentre (const std::vector<PitchPoint>& curve, const SegmentationConfig& cfg)
{
    if (curve.empty()) return 0.0f;
    Analysis a;
    analyse (curve.data(), curve.size(), cfg, a);
    return noteModel (a, 0, curve.size(), cfg).centre;
}

NoteSession::NoteSession (SegmentationConfig cfg) : cfg_ (cfg) {}
NoteSession::~NoteSession() = default;
NoteSession::NoteSession (const NoteSession& o) { *this = o; }
NoteSession& NoteSession::operator= (const NoteSession& o)
{
    if (this == &o) return *this;
    OverrideStore* keep = store_;
    cfg_ = o.cfg_; frames_ = o.frames_; notes_ = o.notes_; nextId_ = o.nextId_;
    revision_ = o.revision_ + 1; tableVersion_ = o.tableVersion_; dirty_ = o.dirty_;
    dirty0_ = o.dirty0_; dirty1_ = o.dirty1_; takeOpen_ = false; takeLast_ = 0.0;
    tableDirty_ = true; store_ = keep; // a copy never publishes into the source's store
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
                if (std::isfinite (f.midi[k])) f.midi[m++] = quantPitch (f.midi[k]);
            f.count = m;
            for (int k = m; k < CaptureFrame::kMaxVoices; ++k) f.midi[k] = 0.0f;
        }
        const bool cont = takeOpen_ && q[0].time >= takeLast_ && q[0].time - takeLast_ <= cfg_.takeGap;
        const double lo = cont ? takeLast_ : q[0].time;
        replaceFrames (q.data(), q.size(), lo, cont);
        markDirty (lo, q.back().time);
        takeOpen_ = true;
        takeLast_ = q.back().time;
        i = j;
    }
    if (count > 0) ++revision_;
}

void NoteSession::endTake() { takeOpen_ = false; }

size_t NoteSession::firstFrameAtOrAfter (double time) const
{
    return (size_t) (std::lower_bound (frames_.begin(), frames_.end(), time, [] (const CaptureFrame& x, double t) { return x.time < t; }) - frames_.begin());
}

void NoteSession::segmentPending()
{
    if (! dirty_) return;
    dirty_ = false;
    resegmentRange (dirty0_, dirty1_, false);
}

void NoteSession::resegmentAll()
{
    dirty_ = false;
    resegmentRange (-kInf, kInf, true);
}

void NoteSession::resegmentRange (double d0, double d1, bool all)
{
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
        for (const auto& tr : tracks) segmentTrack (tr, cfg_, halfHop, fresh);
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
            const float dc = std::fabs (a.originalCentre - b.originalCentre);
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
            nt.state = o.state; nt.flatten = o.flatten;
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

bool NoteSession::setFlatten (uint32_t id, float amount)
{
    Note* nt = find (id);
    if (nt == nullptr || ! std::isfinite (amount)) return false;
    nt->flatten = std::clamp (amount, 0.0f, 1.0f);
    if (nt->state == NoteState::Auto) nt->state = NoteState::Manual;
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
    nt->state = NoteState::Auto; nt->editedPitch = nt->originalCentre; nt->flatten = 0.0f;
    touch();
    return true;
}

void NoteSession::resetAll()
{
    for (Note& nt : notes_) { nt.state = NoteState::Auto; nt.editedPitch = nt.originalCentre; nt.flatten = 0.0f; }
    touch();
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
    nt->end = time;
    for (Note* p : { nt, &right })
    {
        p->originalCentre = estimateCentre (p->curve, cfg_);
        if (p->state == NoteState::Auto) p->editedPitch = p->originalCentre;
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
    if (a->state == NoteState::Auto && b->state != NoteState::Auto)
    {
        m.state = b->state; m.editedPitch = b->editedPitch; m.flatten = b->flatten;
    }
    m.end = std::max (a->end, b->end);
    m.curve.insert (m.curve.end(), b->curve.begin(), b->curve.end());
    m.originalCentre = estimateCentre (m.curve, cfg_);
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
    markDirty (t0, t1);
    segmentPending();
}

void NoteSession::clear()
{
    frames_.clear(); notes_.clear();
    dirty_ = false; takeOpen_ = false;
    touch();
}

// ---------------------------------------------------------------------------------------
//  Persistence. Format v1 (little endian, varints = LEB128, svar = zig-zag LEB128):
//   "PTNS" u8 version | var nFrames | per frame: svar dTimeUs, u8 count, count x svar dPitch
//   (pitch in 1/256 semitone, delta to the same slot of the previous frame)
//   | var nextId | var nNotes | per note: var id, var voice, f64 start, f64 end, f32 centre,
//   f32 edited, f32 flatten, u8 state, var nPoints, nPoints x var ((dFrameIndex << 3) | slot)
//   | u8 dirty, f64 d0, f64 d1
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
    w.s.reserve (frames_.size() * 5 + notes_.size() * 64 + 64);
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
        }
    }
    w.var (nextId_);
    w.var (notes_.size());
    for (const Note& nt : notes_)
    {
        w.var (nt.id); w.var ((uint64_t) nt.voice);
        w.f64 (nt.start); w.f64 (nt.end);
        w.f32 (nt.originalCentre); w.f32 (nt.editedPitch); w.f32 (nt.flatten);
        w.u8 ((uint8_t) nt.state);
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
                        if (frames_[k].midi[sl] == p.midi) { slot = sl; break; }
                if (slot < 0) { refs.clear(); break; } // invariant broken: drop the curve rather than corrupt
                --k;
                refs.push_back (((uint64_t) (k - prev) << 3) | (uint64_t) slot);
                prev = k; idx = k + 1;
            }
        }
        w.var (refs.size());
        for (uint64_t r : refs) w.var (r);
    }
    w.u8 (0); w.f64 (0.0); w.f64 (0.0);
    return std::move (w.s);
}

bool NoteSession::deserialize (const std::string& data)
{
    Reader r { (const unsigned char*) data.data(), (const unsigned char*) data.data() + data.size() };
    for (char c : kMagic) if (r.u8() != (uint8_t) c) return false;
    if (r.u8() != kVersion || ! r.ok) return false;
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
        nt.originalCentre = r.f32(); nt.editedPitch = r.f32(); nt.flatten = r.f32();
        const uint8_t st = r.u8();
        if (st > 2) return false;
        nt.state = (NoteState) st;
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
            nt.curve.push_back ({ fr[(size_t) idx].time, fr[(size_t) idx].midi[slot] });
        }
        if (! std::isfinite (nt.start) || ! std::isfinite (nt.end) || ! std::isfinite (nt.editedPitch)) return false;
    }
    const uint8_t dirty = r.u8();
    const double d0 = r.f64(), d1 = r.f64();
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
    takeOpen_ = false;
    sortNotes();
    touch();
    return true;
}

// ---------------------------------------------------------------------------------------
//  Realtime table
// ---------------------------------------------------------------------------------------
std::unique_ptr<OverrideTable> NoteSession::buildOverrideTable() const
{
    auto t = std::make_unique<OverrideTable>();
    t->version = tableVersion_ + 1;
    bool anyEdit = false;
    for (const Note& nt : notes_) if (nt.state != NoteState::Auto) { anyEdit = true; break; }
    if (! anyEdit) { t->segStart.push_back (0); return t; }

    // all notes go in: an unedited note that is closer to the detected pitch must win the
    // match (and return "no override") instead of letting a neighbouring edited voice grab it
    std::vector<size_t> idx;
    for (size_t i = 0; i < notes_.size(); ++i) if (notes_[i].end > notes_[i].start) idx.push_back (i);
    t->entries.reserve (idx.size());
    std::vector<float> dev;
    for (size_t i : idx)
    {
        const Note& nt = notes_[i];
        OverrideEntry e;
        e.centre = nt.originalCentre; e.edited = nt.editedPitch; e.keep = 1.0f - nt.flatten; e.state = nt.state;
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
    for (size_t i : idx) { b.push_back (notes_[i].start); b.push_back (notes_[i].end); }
    std::sort (b.begin(), b.end());
    b.erase (std::unique (b.begin(), b.end()), b.end());
    std::vector<uint32_t> byStart (idx.size());
    std::iota (byStart.begin(), byStart.end(), 0u);
    std::sort (byStart.begin(), byStart.end(), [&] (uint32_t x, uint32_t y) { return notes_[idx[x]].start < notes_[idx[y]].start; });
    std::vector<uint32_t> active;
    size_t next = 0;
    t->bounds = b;
    t->segStart.reserve (b.size());
    for (size_t s = 0; s + 1 < b.size(); ++s)
    {
        active.erase (std::remove_if (active.begin(), active.end(), [&] (uint32_t e) { return notes_[idx[e]].end <= b[s]; }), active.end());
        while (next < byStart.size() && notes_[idx[byStart[next]]].start <= b[s]) active.push_back (byStart[next++]);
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

} // namespace polytune::notes
