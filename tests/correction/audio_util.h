#pragma once
// Shared signal generators and measurements for the PolyTune level / correction tests.
// Engine-agnostic: everything works on polytune::TunerEngine.
#include "../../src/dsp/TunerParams.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace tu {

static const double kPi = 3.14159265358979323846;

static int g_failures = 0, g_checks = 0;
inline void check (bool ok, const std::string& what)
{
    ++g_checks;
    std::printf ("    [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (! ok) ++g_failures;
}

inline double midiHz (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); }
inline double hzMidi (double f) { return 69.0 + 12.0 * std::log2 (f / 440.0); }
inline double dB (double g) { return 20.0 * std::log10 (std::max (g, 1e-30)); }

inline double peakAbs (const std::vector<float>& x, size_t a = 0, size_t b = 0)
{
    if (b == 0 || b > x.size()) b = x.size();
    double m = 0.0;
    for (size_t i = a; i < b; ++i) m = std::max (m, (double) std::fabs (x[i]));
    return m;
}
inline double rms (const std::vector<float>& x, size_t a = 0, size_t b = 0)
{
    if (b == 0 || b > x.size()) b = x.size();
    double s = 0.0;
    for (size_t i = a; i < b; ++i) s += (double) x[i] * x[i];
    return std::sqrt (s / (double) std::max<size_t> (1, b - a));
}
inline void normalisePeak (std::vector<float>& x, double peak)
{
    const double m = std::max (1e-12, peakAbs (x));
    for (float& v : x) v = (float) (v * peak / m);
}
inline std::vector<float> scaled (const std::vector<float>& x, double g)
{
    std::vector<float> y (x);
    for (float& v : y) v = (float) (v * g);
    return y;
}
inline void fades (std::vector<float>& x, double fs, double sec = 0.01)
{
    const size_t f = std::min (x.size() / 2, (size_t) (sec * fs));
    for (size_t i = 0; i < f; ++i) { const float g = (float) i / (float) f; x[i] *= g; x[x.size() - 1 - i] *= g; }
}

// ------------------------------------------------------------------ generators
inline std::vector<float> sine (double fs, double sec, double hz, double amp)
{
    std::vector<float> x ((size_t) (fs * sec));
    for (size_t i = 0; i < x.size(); ++i) x[i] = (float) (amp * std::sin (2.0 * kPi * hz * (double) i / fs));
    fades (x, fs);
    return x;
}

// Harmonic tone following a MIDI pitch curve, harmonics with 1/k^0.9 roll-off (peak normalised later).
inline std::vector<float> harmonic (double fs, double sec, const std::function<double (double)>& midiAt, int maxHarm = 16,
                                    unsigned seed = 1)
{
    std::mt19937 rng (seed);
    std::uniform_real_distribution<double> U (0.0, 2.0 * kPi);
    double phOff[64]; for (double& v : phOff) v = U (rng);
    std::vector<float> x ((size_t) (fs * sec));
    double ph = 0.0;
    for (size_t i = 0; i < x.size(); ++i)
    {
        const double f = midiHz (midiAt ((double) i / fs));
        double s = 0.0;
        for (int k = 1; k <= maxHarm && k * f < 0.45 * fs; ++k)
            s += std::sin (2.0 * kPi * k * ph + phOff[k]) / std::pow ((double) k, 0.9) * (0.7 + 0.3 * std::cos (k * 1.3));
        x[i] = (float) s;
        ph += f / fs; ph -= std::floor (ph);
    }
    fades (x, fs);
    return x;
}

// Sung-vowel-like signal ("ah": formants 700/1220/2600 Hz) following a MIDI pitch curve.
inline std::vector<float> vowel (double fs, double sec, const std::function<double (double)>& midiAt)
{
    std::vector<float> src ((size_t) (fs * sec));
    double ph = 0.0;
    for (size_t i = 0; i < src.size(); ++i)
    {
        const double f = midiHz (midiAt ((double) i / fs));
        src[i] = ph < 0.6 ? (float) std::sin (kPi * ph / 0.6) : 0.0f;
        ph += f / fs; ph -= std::floor (ph);
    }
    std::vector<float> d (src.size(), 0.0f);
    for (size_t i = 1; i < src.size(); ++i) d[i] = src[i] - src[i - 1];
    const double F[3] = { 700, 1220, 2600 }, B[3] = { 110, 120, 160 }, G[3] = { 1.0, 0.5, 0.25 };
    std::vector<float> y (src.size(), 0.0f);
    for (int k = 0; k < 3; ++k)
    {
        const double rr = std::exp (-kPi * B[k] / fs), th = 2.0 * kPi * F[k] / fs;
        const double a1 = -2.0 * rr * std::cos (th), a2 = rr * rr;
        double y1 = 0, y2 = 0;
        for (size_t i = 0; i < d.size(); ++i)
        {
            const double v = d[i] - a1 * y1 - a2 * y2;
            y2 = y1; y1 = v;
            y[i] += (float) (G[k] * v);
        }
    }
    fades (y, fs);
    return y;
}

// Plucked string (Karplus-Strong), sharp attack, exponential decay, repeated every `every` seconds.
inline std::vector<float> pluck (double fs, double sec, double hz, double every = 0.5)
{
    std::vector<float> x ((size_t) (fs * sec), 0.0f);
    std::mt19937 rng (17);
    std::uniform_real_distribution<float> U (-1.0f, 1.0f);
    const int P = (int) std::lround (fs / hz);
    std::vector<float> line ((size_t) P);
    for (size_t start = 0; start < x.size(); start += (size_t) (every * fs))
    {
        for (auto& v : line) v = U (rng);
        // pre-filter the excitation a bit (softer pluck)
        for (int i = 1; i < P; ++i) line[(size_t) i] = 0.5f * (line[(size_t) i] + line[(size_t) i - 1]);
        size_t idx = 0;
        for (size_t i = start; i < x.size() && i < start + (size_t) (every * fs); ++i)
        {
            const size_t j = idx % (size_t) P, jn = (idx + 1) % (size_t) P;
            const float v = line[j];
            x[i] += v;
            line[j] = 0.996f * 0.5f * (v + line[jn]);
            ++idx;
        }
    }
    fades (x, fs, 0.002);
    return x;
}

// ------------------------------------------------------------------ engine runner
// Runs a prepared engine over x (plus latency tail) and returns the latency-aligned output.
template <class Engine>
inline std::vector<float> runAligned (Engine& e, double fs, const std::vector<float>& x, polytune::TunerParams p, int block = 256)
{
    e.prepare (fs, std::max (block, 512));
    const int lat = e.latencySamples();
    std::vector<float> buf (x);
    buf.resize (x.size() + (size_t) lat, 0.0f);
    for (size_t pos = 0; pos < buf.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, buf.size() - pos);
        p.blockStartTime = (double) pos / fs;
        e.process (buf.data() + pos, n, p);
    }
    return std::vector<float> (buf.begin() + lat, buf.begin() + lat + (long) x.size());
}

// ------------------------------------------------------------------ pitch estimation
// YIN period estimate over x[a, a+len), sub-sample (parabolic). Returns <= 0 if unvoiced.
inline double yinPeriod (const std::vector<float>& x, size_t a, int len, double fs, double fmin = 60.0, double fmax = 1500.0,
                         double thr = 0.15)
{
    if (a + (size_t) len > x.size()) return -1.0;
    const int tauMax = std::min (len / 2 - 2, (int) (fs / fmin));
    const int tauMin = std::max (2, (int) (fs / fmax));
    const int W = len - tauMax - 1;
    if (W < 32) return -1.0;
    const float* p = x.data() + a;
    std::vector<double> d ((size_t) tauMax + 2, 0.0), c ((size_t) tauMax + 2, 1.0);
    double run = 0.0;
    for (int tau = 1; tau <= tauMax + 1; ++tau)
    {
        double s = 0.0;
        for (int j = 0; j < W; ++j) { const double df = (double) p[j] - p[j + tau]; s += df * df; }
        d[(size_t) tau] = s;
        if (tau <= tauMax) { run += s; c[(size_t) tau] = run > 0 ? s * tau / run : 1.0; }
    }
    int best = -1;
    for (int tau = tauMin; tau < tauMax; ++tau)
        if (c[(size_t) tau] < thr) { while (tau + 1 < tauMax && c[(size_t) tau + 1] < c[(size_t) tau]) ++tau; best = tau; break; }
    if (best < 0) return -1.0;
    double P = best;
    const double y0 = d[(size_t) best - 1], y1 = d[(size_t) best], y2 = d[(size_t) best + 1], den = y0 - 2 * y1 + y2;
    if (den > 0) P += 0.5 * (y0 - y2) / den;
    return P;
}

// Pitch track in MIDI (NaN when unvoiced): one value every stepSec, window winSec, value time = window centre.
struct Track { std::vector<double> t, m; };
inline Track pitchTrack (const std::vector<float>& x, double fs, double stepSec = 0.005, double winSec = 0.030,
                         double fmin = 60.0, double fmax = 1500.0)
{
    Track tr;
    const int win = (int) (winSec * fs), step = (int) (stepSec * fs);
    for (size_t s = 0; s + (size_t) win < x.size(); s += (size_t) step)
    {
        const double P = yinPeriod (x, s, win, fs, fmin, fmax);
        tr.t.push_back (((double) s + 0.5 * win) / fs);
        tr.m.push_back (P > 0 ? hzMidi (fs / P) : NAN);
    }
    return tr;
}

struct Stats { double mean = NAN, sd = NAN, minv = NAN, maxv = NAN; int n = 0; };
inline Stats trackStats (const Track& tr, double t0, double t1)
{
    Stats s; double sum = 0, sq = 0; s.minv = 1e9; s.maxv = -1e9;
    for (size_t i = 0; i < tr.t.size(); ++i)
        if (tr.t[i] >= t0 && tr.t[i] <= t1 && std::isfinite (tr.m[i]))
        { sum += tr.m[i]; sq += tr.m[i] * tr.m[i]; s.minv = std::min (s.minv, tr.m[i]); s.maxv = std::max (s.maxv, tr.m[i]); ++s.n; }
    if (s.n > 0) { s.mean = sum / s.n; s.sd = std::sqrt (std::max (0.0, sq / s.n - s.mean * s.mean)); }
    return s;
}

// Amplitude (in cents) of the component at `hz` in the pitch track over [t0, t1] (LS sine fit, mean removed).
inline double trackSineAmp (const Track& tr, double t0, double t1, double hz)
{
    double sc = 0, ss = 0, cc = 0, sn = 0, cs = 0, mean = 0; int n = 0;
    for (size_t i = 0; i < tr.t.size(); ++i) if (tr.t[i] >= t0 && tr.t[i] <= t1 && std::isfinite (tr.m[i])) { mean += tr.m[i]; ++n; }
    if (n < 8) return NAN;
    mean /= n;
    for (size_t i = 0; i < tr.t.size(); ++i)
    {
        if (! (tr.t[i] >= t0 && tr.t[i] <= t1 && std::isfinite (tr.m[i]))) continue;
        const double c = std::cos (2 * kPi * hz * tr.t[i]), s = std::sin (2 * kPi * hz * tr.t[i]), v = tr.m[i] - mean;
        cc += c * c; ss += s * s; cs += c * s; sc += v * c; sn += v * s;
    }
    // 2x2 normal equations
    const double det = cc * ss - cs * cs;
    if (std::fabs (det) < 1e-12) return NAN;
    const double A = (sc * ss - sn * cs) / det, B = (sn * cc - sc * cs) / det;
    return 100.0 * std::sqrt (A * A + B * B);
}

// Dominant modulation rate of the pitch track over [t0, t1] (search 0.5..12 Hz).
inline double trackRate (const Track& tr, double t0, double t1)
{
    double best = 0, bestA = -1;
    for (double hz = 0.5; hz <= 12.0; hz += 0.02)
    {
        const double a = trackSineAmp (tr, t0, t1, hz);
        if (a > bestA) { bestA = a; best = hz; }
    }
    return best;
}

// RMS envelope (dB) every stepSec, window winSec.
inline std::vector<double> rmsEnv (const std::vector<float>& x, double fs, double stepSec, double winSec)
{
    std::vector<double> e;
    const size_t w = (size_t) (winSec * fs), st = (size_t) (stepSec * fs);
    for (size_t s = 0; s + w < x.size(); s += st) e.push_back (rms (x, s, s + w));
    return e;
}

// Relative energy (dB) of y_hi - g * y_lo against y_hi: 0 = completely different, -inf = perfectly level-independent.
inline double homogeneityDb (const std::vector<float>& yHi, const std::vector<float>& yLo, double g, size_t a, size_t b)
{
    double e = 0, s = 0;
    for (size_t i = a; i < b && i < yHi.size(); ++i) { const double d = yHi[i] - g * yLo[i]; e += d * d; s += (double) yHi[i] * yHi[i]; }
    return 10.0 * std::log10 (std::max (e, 1e-30) / std::max (s, 1e-30));
}

// THD+N (dB) of y over [a, b): residual after a least-squares fit of the harmonics k * f0 (k = 1..K,
// k f0 < 0.45 fs) of each fundamental in f0s. Hann-weighted.
inline double thdN (const std::vector<float>& y, double fs, size_t a, size_t b, const std::vector<double>& f0s, int K = 30)
{
    std::vector<double> freqs;
    for (double f0 : f0s) for (int k = 1; k <= K && k * f0 < 0.45 * fs; ++k) freqs.push_back (k * f0);
    const int M = (int) freqs.size() * 2;
    const size_t L = b - a;
    std::vector<double> w (L);
    for (size_t i = 0; i < L; ++i) w[i] = 0.5 - 0.5 * std::cos (2 * kPi * (double) i / (double) (L - 1));
    std::vector<double> A ((size_t) (M * M), 0.0), r ((size_t) M, 0.0), basis ((size_t) M);
    for (size_t i = 0; i < L; ++i)
    {
        const double t = (double) (a + i) / fs;
        for (size_t q = 0; q < freqs.size(); ++q) { basis[2 * q] = std::cos (2 * kPi * freqs[q] * t); basis[2 * q + 1] = std::sin (2 * kPi * freqs[q] * t); }
        const double yi = y[a + i], wi = w[i];
        for (int u = 0; u < M; ++u)
        {
            r[(size_t) u] += wi * basis[(size_t) u] * yi;
            const double bu = wi * basis[(size_t) u];
            for (int v = u; v < M; ++v) A[(size_t) (u * M + v)] += bu * basis[(size_t) v];
        }
    }
    for (int u = 0; u < M; ++u) for (int v = 0; v < u; ++v) A[(size_t) (u * M + v)] = A[(size_t) (v * M + u)];
    // Cholesky with tiny ridge
    for (int u = 0; u < M; ++u) A[(size_t) (u * M + u)] += 1e-9 * (double) L;
    std::vector<double> Lc ((size_t) (M * M), 0.0);
    for (int i = 0; i < M; ++i)
        for (int j = 0; j <= i; ++j)
        {
            double s = A[(size_t) (i * M + j)];
            for (int k = 0; k < j; ++k) s -= Lc[(size_t) (i * M + k)] * Lc[(size_t) (j * M + k)];
            Lc[(size_t) (i * M + j)] = (i == j) ? std::sqrt (std::max (s, 1e-30)) : s / Lc[(size_t) (j * M + j)];
        }
    std::vector<double> z ((size_t) M), c ((size_t) M);
    for (int i = 0; i < M; ++i) { double s = r[(size_t) i]; for (int k = 0; k < i; ++k) s -= Lc[(size_t) (i * M + k)] * z[(size_t) k]; z[(size_t) i] = s / Lc[(size_t) (i * M + i)]; }
    for (int i = M - 1; i >= 0; --i) { double s = z[(size_t) i]; for (int k = i + 1; k < M; ++k) s -= Lc[(size_t) (k * M + i)] * c[(size_t) k]; c[(size_t) i] = s / Lc[(size_t) (i * M + i)]; }
    double er = 0, es = 0;
    for (size_t i = 0; i < L; ++i)
    {
        const double t = (double) (a + i) / fs;
        double fit = 0;
        for (size_t q = 0; q < freqs.size(); ++q) fit += c[2 * q] * std::cos (2 * kPi * freqs[q] * t) + c[2 * q + 1] * std::sin (2 * kPi * freqs[q] * t);
        const double d = (double) y[a + i] - fit;
        er += w[i] * d * d; es += w[i] * (double) y[a + i] * y[a + i];
    }
    return 10.0 * std::log10 (std::max (er, 1e-30) / std::max (es, 1e-30));
}

// Fundamental near fNom (within +-range cents) by Hann-windowed DTFT peak search over [t0, t1].
inline double measureFreq (const std::vector<float>& x, double fs, double t0, double t1, double fNom, double rangeCents = 70.0)
{
    const size_t a = (size_t) (t0 * fs), b = std::min (x.size(), (size_t) (t1 * fs));
    const size_t L = b - a;
    std::vector<double> w (L);
    for (size_t i = 0; i < L; ++i) w[i] = x[a + i] * (0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) (L - 1)));
    auto power = [&] (double f)
    {
        const double om = 2.0 * kPi * f / fs;
        double c = std::cos (om), s = std::sin (om), cr = 1.0, ci = 0.0, re = 0.0, im = 0.0;
        for (size_t i = 0; i < L; ++i) { re += w[i] * cr; im -= w[i] * ci; const double nr = cr * c - ci * s; ci = cr * s + ci * c; cr = nr; }
        return re * re + im * im;
    };
    double bestC = 0.0, bestP = -1.0;
    for (double cts = -rangeCents; cts <= rangeCents; cts += 1.0)
    { const double pw = power (fNom * std::pow (2.0, cts / 1200.0)); if (pw > bestP) { bestP = pw; bestC = cts; } }
    double lo = bestC - 1.0, hi = bestC + 1.0;
    for (int it = 0; it < 40; ++it)
    {
        const double m1 = lo + (hi - lo) * 0.382, m2 = lo + (hi - lo) * 0.618;
        if (power (fNom * std::pow (2.0, m1 / 1200.0)) > power (fNom * std::pow (2.0, m2 / 1200.0))) hi = m2; else lo = m1;
    }
    return fNom * std::pow (2.0, 0.5 * (lo + hi) / 1200.0);
}

inline int finish (const char* name)
{
    std::printf ("\n%s: %d checks, %s (%d failure%s)\n", name, g_checks, g_failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED",
                 g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}

} // namespace tu
