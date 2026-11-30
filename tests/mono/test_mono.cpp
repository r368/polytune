// Standalone test program for polytune::MonoTuner.
// Build: see build.sh / CMakeLists.txt. Run from anywhere; WAVs go to <this dir>/out/.
#include "../../src/dsp/MonoTuner.h"
#include "wav.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace polytune;

#ifndef OUT_DIR
#define OUT_DIR "out"
#endif

static int g_failures = 0;
static void check (bool ok, const char* what)
{
    std::printf ("    [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (! ok) ++g_failures;
}

static const double kPi = 3.14159265358979323846;

// ------------------------------------------------------------------ signal generators
// Band-limited sawtooth-ish tone following a MIDI pitch curve, harmonics 1..H (1/h amplitude).
static std::vector<float> harmonicTone (double fs, double seconds, const std::function<double (double)>& midiAt,
                                        int maxHarm = 20, double amp = 0.5)
{
    std::vector<float> x ((size_t) (fs * seconds));
    double ph = 0.0;
    for (size_t i = 0; i < x.size(); ++i)
    {
        const double t = (double) i / fs;
        const double f = 440.0 * std::pow (2.0, (midiAt (t) - 69.0) / 12.0);
        const int H = std::max (1, std::min (maxHarm, (int) (0.45 * fs / f)));
        double s = 0.0;
        for (int h = 1; h <= H; ++h) s += std::sin (2.0 * kPi * h * ph) / h;
        x[i] = (float) (amp * 0.55 * s);
        ph += f / fs;
        ph -= std::floor (ph);
    }
    // 10 ms fade in/out
    const size_t fade = (size_t) (0.01 * fs);
    for (size_t i = 0; i < fade && i < x.size(); ++i) { const float g = (float) i / fade; x[i] *= g; x[x.size() - 1 - i] *= g; }
    return x;
}

// Vowel-like signal: glottal-ish pulse train through three formant resonators ("ah": 700/1220/2600 Hz).
static std::vector<float> vowel (double fs, double seconds, const std::function<double (double)>& midiAt)
{
    std::vector<float> src ((size_t) (fs * seconds));
    double ph = 0.0;
    for (size_t i = 0; i < src.size(); ++i)
    {
        const double f = 440.0 * std::pow (2.0, (midiAt ((double) i / fs) - 69.0) / 12.0);
        // Rosenberg-like pulse derivative: smooth bump then sharp closure
        const double op = 0.6;
        double g = 0.0;
        if (ph < op) g = std::sin (kPi * ph / op);
        src[i] = (float) g;
        ph += f / fs; ph -= std::floor (ph);
    }
    // differentiate (lip radiation) then formant filter
    std::vector<float> d (src.size());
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
            y[i] += (float) (G[k] * v * (1.0 - rr) * 4.0);
        }
    }
    float mx = 0; for (float v : y) mx = std::max (mx, std::abs (v));
    for (float& v : y) v *= 0.5f / std::max (mx, 1e-9f);
    const size_t fade = (size_t) (0.01 * fs);
    for (size_t i = 0; i < fade; ++i) { const float g = (float) i / fade; y[i] *= g; y[y.size() - 1 - i] *= g; }
    return y;
}

// ------------------------------------------------------------------ analysis
// Accurate period measurement of a (nearly) periodic segment: YIN to find P0, then the
// difference-function minimum near K*P0 (K periods) for sub-cent precision.
static double measurePeriod (const float* x, int len, double fs, double fmin = 40.0, double fmax = 2500.0)
{
    const int tauMax = std::min (len / 2 - 2, (int) (fs / fmin));
    const int tauMin = std::max (2, (int) (fs / fmax));
    const int W = len - tauMax - 1;
    if (W < 64) return -1;
    std::vector<double> d ((size_t) tauMax + 2, 0.0), c ((size_t) tauMax + 2, 1.0);
    auto dAt = [&] (int tau, int Wn) { double s = 0; for (int j = 0; j < Wn; ++j) { double df = (double) x[j] - x[j + tau]; s += df * df; } return s; };
    double run = 0;
    for (int tau = 1; tau <= tauMax; ++tau) { d[(size_t) tau] = dAt (tau, W); run += d[(size_t) tau]; c[(size_t) tau] = run > 0 ? d[(size_t) tau] * tau / run : 1; }
    int best = -1;
    for (int tau = tauMin; tau < tauMax; ++tau)
        if (c[(size_t) tau] < 0.2) { while (tau + 1 < tauMax && c[(size_t) tau + 1] < c[(size_t) tau]) ++tau; best = tau; break; }
    if (best < 0) { double m = 1e9; for (int tau = tauMin; tau < tauMax; ++tau) if (c[(size_t) tau] < m) { m = c[(size_t) tau]; best = tau; } if (m > 0.5) return -1; }
    double P0 = best;
    {
        const double a = d[(size_t) best - 1], b = d[(size_t) best], cc = d[(size_t) best + 1], den = a - 2 * b + cc;
        if (den > 0) P0 += 0.5 * (a - cc) / den;
    }
    const int K = std::max (1, (int) ((len * 0.5) / P0));
    const int lag0 = (int) std::lround (K * P0);
    const int Wk = len - lag0 - 6;
    if (Wk < 64) return P0;
    int kb = lag0; double db = 1e300;
    for (int k = lag0 - 3; k <= lag0 + 3; ++k) { double v = dAt (k, Wk); if (v < db) { db = v; kb = k; } }
    const double dm = dAt (kb - 1, Wk), dp = dAt (kb + 1, Wk), den = dm - 2 * db + dp;
    double lag = kb; if (den > 0) lag += 0.5 * (dm - dp) / den;
    return lag / K;
}

static double midiOfPeriod (double P, double fs) { return 69.0 + 12.0 * std::log2 (fs / P / 440.0); }

// Pitch track (MIDI) every `stepSec` using windows of `winSec`.
static std::vector<double> pitchTrack (const std::vector<float>& y, double fs, double stepSec, double winSec, double fmin = 60, double fmax = 1500)
{
    std::vector<double> tr;
    const int win = (int) (winSec * fs), step = (int) (stepSec * fs);
    for (size_t s = 0; s + (size_t) win < y.size(); s += (size_t) step)
    {
        const double P = measurePeriod (&y[s], win, fs, fmin, fmax);
        tr.push_back (P > 0 ? midiOfPeriod (P, fs) : NAN);
    }
    return tr;
}

static std::vector<float> runTuner (MonoTuner& t, std::vector<float> x, const TunerParams& p, int block)
{
    for (size_t pos = 0; pos < x.size(); pos += (size_t) block)
    {
        const int len = (int) std::min<size_t> ((size_t) block, x.size() - pos);
        t.process (&x[pos], len, p);
    }
    return x;
}

static std::vector<float> runFresh (double fs, const std::vector<float>& x, const TunerParams& p, int block = 256, int maxBlock = 512)
{
    MonoTuner t; t.prepare (fs, maxBlock);
    return runTuner (t, x, p, block);
}

static std::string outPath (const std::string& name) { return std::string (OUT_DIR) + "/" + name; }

// ------------------------------------------------------------------ test 1
static void test1()
{
    std::printf ("\n=== Test 1: steady harmonic tones, chromatic, retune 0 ===\n");
    struct Case { const char* name; double midi; double cents; };
    const Case cases[] = { { "A3 +45c", 57.0, 45.0 }, { "A3 +50c", 57.0, 50.0 }, { "A3 -30c", 57.0, -30.0 },
                           { "C2 +40c", 36.0, 40.0 }, { "C6 +40c", 84.0, 40.0 }, { "C6 -45c", 84.0, -45.0 },
                           { "E1 (41Hz) +30c", 28.0, 30.0 }, { "B6 (1976Hz) -30c", 95.0, -30.0 } };
    const double rates[] = { 44100, 48000, 96000, 192000 };
    TunerParams p; p.retuneMs = 0.0f;
    double worst = 0;
    for (double fs : rates)
    {
        for (const auto& c : cases)
        {
            const double mIn = c.midi + c.cents / 100.0;
            auto x = harmonicTone (fs, 1.2, [&] (double) { return mIn; }, 20);
            auto y = runFresh (fs, x, p);
            const int s0 = (int) (0.6 * fs), len = (int) (0.4 * fs);
            const double Pin = measurePeriod (&x[(size_t) s0], len, fs, 30, 2500);
            const double Pout = measurePeriod (&y[(size_t) s0], len, fs, 30, 2500);
            const double inM = midiOfPeriod (Pin, fs), outM = midiOfPeriod (Pout, fs);
            const double target = std::round (mIn - 1e-9); // 50c case: engine picks lower note (targetMidiFor tie rule)
            const double tgt = (c.cents == 50.0) ? c.midi : target;
            const double err = (outM - tgt) * 100.0;
            // output RMS relative to input
            double ei = 0, eo = 0; for (int i = s0; i < s0 + len; ++i) { ei += (double) x[(size_t) i] * x[(size_t) i]; eo += (double) y[(size_t) i] * y[(size_t) i]; }
            std::printf ("  fs=%6.0f %-17s in=%7.3f out=%7.3f target=%5.1f  err=%+6.2f cents  gain=%5.2f dB\n",
                         fs, c.name, inM, outM, tgt, err, 10 * std::log10 (eo / ei));
            worst = std::max (worst, std::abs (err));
            if (fs == 48000 && (c.midi == 57.0 && c.cents == 45.0))
            { wav::write (outPath ("t1_A3_plus45c_in.wav"), x, (int) fs); wav::write (outPath ("t1_A3_plus45c_out.wav"), y, (int) fs); }
            if (fs == 48000 && c.midi == 36.0) { wav::write (outPath ("t1_C2_in.wav"), x, (int) fs); wav::write (outPath ("t1_C2_out.wav"), y, (int) fs); }
            if (fs == 48000 && c.midi == 84.0 && c.cents > 0) { wav::write (outPath ("t1_C6_in.wav"), x, (int) fs); wav::write (outPath ("t1_C6_out.wav"), y, (int) fs); }
        }
    }
    std::printf ("  worst |error| = %.2f cents\n", worst);
    check (worst < 5.0, "all steady tones within 5 cents of target after settling");

    // transpose and formant variants on a vowel, pitch accuracy only (formant analysis in analyze.py)
    std::printf ("  -- vowel @48k, A3+30c, retune 0, various transpose/formant settings --\n");
    const double fs = 48000;
    auto xv = vowel (fs, 1.5, [] (double) { return 57.3; });
    wav::write (outPath ("t1_vowel_in.wav"), xv, (int) fs);
    struct V { const char* file; float tr; bool pf; float fsh; };
    const V vs[] = { { "t1_vowel_out_tr0.wav", 0, true, 0 }, { "t1_vowel_out_tr+5_pf.wav", 5, true, 0 },
                     { "t1_vowel_out_tr+5_nopf.wav", 5, false, 0 }, { "t1_vowel_out_tr-7_pf.wav", -7, true, 0 },
                     { "t1_vowel_out_tr0_fmt+4.wav", 0, true, 4 }, { "t1_vowel_out_tr-12_pf.wav", -12, true, 0 } };
    for (const auto& v : vs)
    {
        TunerParams q; q.retuneMs = 0; q.transposeSemis = v.tr; q.preserveFormants = v.pf; q.formantShiftSemis = v.fsh;
        auto y = runFresh (fs, xv, q);
        wav::write (outPath (v.file), y, (int) fs);
        const int s0 = (int) (0.7 * fs), len = (int) (0.4 * fs);
        const double outM = midiOfPeriod (measurePeriod (&y[(size_t) s0], len, fs, 30, 2500), fs);
        const double err = (outM - (57.0 + v.tr)) * 100.0;
        std::printf ("    %-28s out=%7.3f target=%5.1f err=%+6.2f cents\n", v.file, outM, 57.0 + v.tr, err);
        check (std::abs (err) < 5.0, "vowel pitch within 5 cents");
    }
}

// ------------------------------------------------------------------ test 2
static void test2()
{
    std::printf ("\n=== Test 2: slow glide C4->G4->C4 (C major), retune 0 vs 200 ms @48k ===\n");
    const double fs = 48000, dur = 8.0;
    auto curve = [&] (double t) { const double u = t < dur / 2 ? t / (dur / 2) : (dur - t) / (dur / 2); return 60.0 + 7.0 * u; };
    auto x = harmonicTone (fs, dur, curve, 15);
    wav::write (outPath ("t2_glide_in.wav"), x, (int) fs);
    const bool cmaj[12] = { 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1 };
    const double step = 0.005, win = 0.020;
    for (float rt : { 0.0f, 200.0f })
    {
        TunerParams p; p.retuneMs = rt;
        for (int k = 0; k < 12; ++k) p.pitchClassMask[(size_t) k] = cmaj[k];
        auto y = runFresh (fs, x, p);
        char name[64]; std::snprintf (name, sizeof name, "t2_glide_out_retune%d.wav", (int) rt);
        wav::write (outPath (name), y, (int) fs);
        auto tr = pitchTrack (y, fs, step, win);
        int valid = 0, onNote = 0, bigJumps = 0; double maxJump = 0, maxJumpOff = 0; int nanCount = 0;
        std::vector<int> plateaus;
        for (size_t i = (size_t) (0.2 / step); i + 1 < tr.size() && (double) i * step < dur - 0.3; ++i)
        {
            if (! std::isfinite (tr[i]) || ! std::isfinite (tr[i + 1])) { ++nanCount; continue; }
            ++valid;
            const double nearest = std::round (tr[i]);
            const int pc = ((int) nearest % 12 + 12) % 12;
            if (std::abs (tr[i] - nearest) < 0.10 && cmaj[pc]) { ++onNote; if (plateaus.empty() || plateaus.back() != (int) nearest) plateaus.push_back ((int) nearest); }
            const double j = std::abs (tr[i + 1] - tr[i]) * 100.0;
            if (j > 30.0) ++bigJumps;
            maxJump = std::max (maxJump, j);
            if (j <= 30.0) maxJumpOff = std::max (maxJumpOff, j);
        }
        std::printf ("  retune=%3.0f ms: frames=%d (unmeasured %d)  on a C-major note (+-10c)=%.1f%%  jumps>30c/5ms=%d  max step=%.1f c/5ms  max step excl. jumps=%.2f c/5ms\n",
                     rt, valid, nanCount, 100.0 * onNote / std::max (1, valid), bigJumps, maxJump, maxJumpOff);
        std::printf ("    note plateau sequence:");
        for (int pl : plateaus) std::printf (" %d", pl);
        std::printf ("\n");
        if (rt == 0.0f)
        {
            check (100.0 * onNote / std::max (1, valid) > 90.0, "retune 0: >90% of frames sit on a scale note");
            check (plateaus.size() == 9, "retune 0: steps 60 62 64 65 67 65 64 62 60");
        }
        else
        {
            check (bigJumps == 0, "retune 200: no step larger than 30 cents per 5 ms (smooth)");
        }
    }

    // vibrato: A3, +-40 cents @ 5.5 Hz
    std::printf ("  -- vibrato A3 +-40c @5.5Hz --\n");
    auto vib = [] (double t) { return 57.0 + 0.40 * std::sin (2 * kPi * 5.5 * t); };
    auto xv = harmonicTone (fs, 3.0, vib, 15);
    wav::write (outPath ("t2_vibrato_in.wav"), xv, (int) fs);
    for (float rt : { 0.0f, 50.0f, 200.0f })
    {
        TunerParams p; p.retuneMs = rt;
        auto y = runFresh (fs, xv, p);
        char name[64]; std::snprintf (name, sizeof name, "t2_vibrato_out_retune%d.wav", (int) rt);
        wav::write (outPath (name), y, (int) fs);
        auto ti = pitchTrack (xv, fs, step, win), to = pitchTrack (y, fs, step, win);
        double si = 0, so = 0, mo = 0; int c = 0;
        for (size_t i = (size_t) (0.5 / step); i < std::min (ti.size(), to.size()) - 20; ++i)
            if (std::isfinite (ti[i]) && std::isfinite (to[i])) { si += (ti[i] - 57) * (ti[i] - 57); so += (to[i] - 57) * (to[i] - 57); mo = std::max (mo, std::abs (to[i] - 57)); ++c; }
        std::printf ("    retune=%3.0f: input rms dev=%.1f c, output rms dev=%.1f c, output max dev=%.1f c\n",
                     rt, 100 * std::sqrt (si / c), 100 * std::sqrt (so / c), 100 * mo);
        if (rt == 0.0f) check (100 * std::sqrt (so / c) < 6.0, "retune 0 flattens vibrato (rms dev < 6 c)");
    }
}

// ------------------------------------------------------------------ test 3
static void test3()
{
    std::printf ("\n=== Test 3: silence, noise, extreme input ===\n");
    for (double fs : { 44100.0, 96000.0 })
    {
        const size_t N = (size_t) (2 * fs);
        TunerParams p; p.retuneMs = 0; p.transposeSemis = 7;
        std::vector<float> sil (N, 0.0f);
        auto ys = runFresh (fs, sil, p);
        double mx = 0; int nans = 0; for (float v : ys) { if (! std::isfinite (v)) ++nans; mx = std::max (mx, (double) std::abs (v)); }
        std::printf ("  fs=%.0f silence: max|y|=%g NaN/Inf=%d\n", fs, mx, nans);
        check (nans == 0 && mx == 0.0, "silence -> exact silence");

        std::mt19937 rng (123);
        std::uniform_real_distribution<float> U (-0.5f, 0.5f);
        std::vector<float> noise (N); for (auto& v : noise) v = U (rng);
        for (float sens : { 0.5f, 1.0f })
        {
            p.sensitivity = sens;
            auto yn = runFresh (fs, noise, p);
            MonoTuner tmp; tmp.prepare (fs, 512); const int lat = tmp.latencySamples();
            double ei = 0, eo = 0, ed = 0; mx = 0; nans = 0;
            for (size_t i = (size_t) lat + 1000; i < N; ++i)
            {
                const double yv = yn[i], xv = noise[i - (size_t) lat];
                if (! std::isfinite (yv)) ++nans;
                ei += xv * xv; eo += yv * yv; ed += (yv - xv) * (yv - xv); mx = std::max (mx, std::abs (yv));
            }
            std::printf ("  fs=%.0f white noise (sens %.1f, transpose +7): out/in RMS=%.3f dB  max|y|=%.3f  NaN=%d  residual vs dry(delayed)=%.1f dB\n",
                         fs, sens, 10 * std::log10 (eo / ei), mx, nans, 10 * std::log10 (ed / ei + 1e-30));
            check (nans == 0 && mx < 1.0 && std::abs (10 * std::log10 (eo / ei)) < 1.5, "noise: finite, level within 1.5 dB");
        }
        if (fs == 44100.0)
        {
            p.sensitivity = 0.5f;
            wav::write (outPath ("t3_noise_in.wav"), noise, (int) fs);
            wav::write (outPath ("t3_noise_out.wav"), runFresh (fs, noise, p), (int) fs);
        }
        // full scale square wave + NaN/Inf injected
        std::vector<float> sq (N);
        for (size_t i = 0; i < N; ++i) sq[i] = (std::fmod (i * 155.0 / fs, 1.0) < 0.5) ? 1.0f : -1.0f;
        sq[N / 2] = NAN; sq[N / 2 + 10] = INFINITY;
        auto yq = runFresh (fs, sq, p);
        mx = 0; nans = 0; for (float v : yq) { if (! std::isfinite (v)) ++nans; mx = std::max (mx, (double) std::abs (v)); }
        std::printf ("  fs=%.0f full-scale square + NaN/Inf samples, transpose +7: max|y|=%.3f NaN/Inf=%d\n", fs, mx, nans);
        check (nans == 0 && mx < 2.5, "extreme input: finite and bounded");
    }

    // voiced -> unvoiced -> voiced transitions: check for clicks (max sample-to-sample step)
    const double fs = 48000;
    auto tone = harmonicTone (fs, 3.0, [] (double) { return 57.4; }, 15, 0.4);
    std::mt19937 rng (7); std::normal_distribution<float> G (0.0f, 0.05f);
    for (size_t i = (size_t) (1.0 * fs); i < (size_t) (1.6 * fs); ++i) tone[i] = G (rng);   // breath noise section
    for (size_t i = (size_t) (2.2 * fs); i < (size_t) (2.5 * fs); ++i) tone[i] = 0.0f;      // silence gap
    TunerParams p; p.retuneMs = 0; p.transposeSemis = 3;
    auto y = runFresh (fs, tone, p);
    wav::write (outPath ("t3_transitions_in.wav"), tone, (int) fs);
    wav::write (outPath ("t3_transitions_out.wav"), y, (int) fs);
    double maxStepIn = 0, maxStepOut = 0;
    for (size_t i = 1; i < tone.size(); ++i) { maxStepIn = std::max (maxStepIn, (double) std::abs (tone[i] - tone[i - 1])); maxStepOut = std::max (maxStepOut, (double) std::abs (y[i] - y[i - 1])); }
    std::printf ("  tone/noise/silence transitions (+3 st): max |y[n]-y[n-1]| in=%.3f out=%.3f\n", maxStepIn, maxStepOut);
    check (maxStepOut < 1.5 * maxStepIn + 0.05, "no clicks at voiced/unvoiced transitions");
}

// ------------------------------------------------------------------ test 4
static void test4()
{
    std::printf ("\n=== Test 4: block size independence ===\n");
    const double fs = 48000;
    auto x = harmonicTone (fs, 3.0, [] (double t) { return 50.0 + 10.0 * t + 0.3 * std::sin (2 * kPi * 5 * t); }, 15);
    std::mt19937 rng (5); std::uniform_real_distribution<float> U (-0.2f, 0.2f);
    for (size_t i = (size_t) (1.2 * fs); i < (size_t) (1.5 * fs); ++i) x[i] = U (rng);
    TunerParams p; p.retuneMs = 15; p.transposeSemis = -2; p.formantShiftSemis = 2;
    auto ref = runFresh (fs, x, p, 1, 512);
    struct BS { int block, maxBlock; };
    for (BS b : { BS { 64, 512 }, BS { 512, 512 }, BS { 4096, 512 }, BS { 4096, 4096 }, BS { 333, 64 } })
    {
        auto y = runFresh (fs, x, p, b.block, b.maxBlock);
        double md = 0; for (size_t i = 0; i < y.size(); ++i) md = std::max (md, (double) std::abs (y[i] - ref[i]));
        std::printf ("  block %4d (prepared max %4d) vs block 1: max |diff| = %g\n", b.block, b.maxBlock, md);
        check (md < 1e-6, "identical output");
    }
    // random block sizes
    MonoTuner t; t.prepare (fs, 1024);
    std::vector<float> y = x; std::mt19937 r2 (99); std::uniform_int_distribution<int> B (1, 1500);
    for (size_t pos = 0; pos < y.size();) { int len = (int) std::min<size_t> ((size_t) B (r2), y.size() - pos); t.process (&y[pos], len, p); pos += (size_t) len; }
    double md = 0; for (size_t i = 0; i < y.size(); ++i) md = std::max (md, (double) std::abs (y[i] - ref[i]));
    std::printf ("  random block sizes 1..1500 vs block 1: max |diff| = %g\n", md);
    check (md < 1e-6, "identical output with random block sizes");
}

// ------------------------------------------------------------------ test 5
static void test5()
{
    std::printf ("\n=== Test 5: latency ===\n");
    for (double fs : { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 })
    {
        MonoTuner t; t.prepare (fs, 512);
        const int L = t.latencySamples();
        // click in silence
        std::vector<float> x ((size_t) fs, 0.0f); const size_t c = (size_t) (0.3 * fs); x[c] = 1.0f;
        TunerParams p;
        auto y = runTuner (t, x, p, 512);
        size_t pk = 0; for (size_t i = 0; i < y.size(); ++i) if (std::abs (y[i]) > std::abs (y[pk])) pk = i;
        double resid = 0; for (size_t i = 0; i < y.size(); ++i) if (i != pk) resid = std::max (resid, (double) std::abs (y[i]));
        std::printf ("  fs=%6.0f latencySamples=%5d (%.2f ms)  click: measured=%5d  peak=%.6f  max other=%.2g\n",
                     fs, L, 1000.0 * L / fs, (int) (pk - c), y[pk], resid);
        check ((int) (pk - c) == L, "click latency == latencySamples()");

        // voiced tone onset, in tune (ratio ~1): cross-correlation lag
        auto tone = harmonicTone (fs, 1.0, [] (double) { return 57.0; }, 12);
        std::vector<float> xt ((size_t) (1.5 * fs), 0.0f);
        for (size_t i = 0; i < tone.size(); ++i) xt[i + (size_t) (0.3 * fs)] = tone[i];
        auto yt = runFresh (fs, xt, p);
        // onset detection: first sample above 5% of peak
        auto onsetOf = [] (const std::vector<float>& v) { float m = 0; for (float a : v) m = std::max (m, std::abs (a)); for (size_t i = 0; i < v.size(); ++i) if (std::abs (v[i]) > 0.05f * m) return (int) i; return -1; };
        // cross-correlation search near L
        int bestLag = 0; double bestC = -1e300;
        for (int lag = L - L / 2; lag <= L + L / 2; ++lag)
        {
            double s = 0; for (size_t i = (size_t) (0.3 * fs); i < (size_t) (1.3 * fs); i += 2) s += (double) xt[i] * yt[i + (size_t) lag];
            if (s > bestC) { bestC = s; bestLag = lag; }
        }
        std::printf ("            in-tune A3 tone: onset lag=%d, xcorr lag=%d (expected %d)\n", onsetOf (yt) - onsetOf (xt), bestLag, L);
        check (bestLag == L, "voiced in-tune tone xcorr lag == latencySamples()");
    }
}

// ------------------------------------------------------------------ perf
static void perf()
{
    std::printf ("\n=== CPU ===\n");
    for (double fs : { 48000.0, 192000.0 })
    {
        auto x = harmonicTone (fs, 10.0, [] (double t) { return 40.0 + 3.0 * t; }, 20);
        TunerParams p; p.retuneMs = 0; p.minFreqHz = 30;
        MonoTuner t; t.prepare (fs, 512);
        const auto t0 = std::chrono::steady_clock::now();
        runTuner (t, x, p, 512);
        const double sec = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        std::printf ("  fs=%.0f: 10 s of audio (40->70 MIDI) processed in %.3f s  (%.1fx real time, %.2f%% of one core)\n", fs, sec, 10.0 / sec, 100.0 * sec / 10.0);
    }
}


// ------------------------------------------------------------------ test 6: manual editor hooks
struct RecordingHooks : PitchHooks
{
    static constexpr int kMax = 20000;
    double times[kMax]; float midi[kMax]; float amps[kMax]; int counts[kMax]; int num = 0;
    double ovStart = 1e9, ovEnd = -1e9; float ovTarget = 60.0f;
    void onDetected (double time, const float* m, const float* a, int count) override
    {
        if (num < kMax)
        {
            times[num] = time; counts[num] = count;
            midi[num] = count > 0 ? m[0] : NAN;
            amps[num] = (count > 0 && a != nullptr) ? a[0] : NAN;
            ++num;
        }
    }
    bool overrideTarget (double time, float det, float& tgt) const override
    {
        if (time >= ovStart && time < ovEnd && std::abs (det - 57.0f) < 1.0f) { tgt = ovTarget; return true; }
        return false;
    }
};

// Runs with a host timeline: blockStartTime = hostOffset + pos / fs.
static std::vector<float> runHost (double fs, std::vector<float> x, TunerParams p, int block, double hostOffset)
{
    MonoTuner t; t.prepare (fs, 512);
    for (size_t pos = 0; pos < x.size(); pos += (size_t) block)
    {
        const int len = (int) std::min<size_t> ((size_t) block, x.size() - pos);
        p.blockStartTime = hostOffset + (double) pos / fs;
        t.process (&x[pos], len, p);
    }
    return x;
}

static void test6()
{
    std::printf ("\n=== Test 6: PitchHooks (capture timing + manual override) ===\n");
    for (double fs : { 44100.0, 48000.0, 96000.0 })
    {
        MonoTuner probe; probe.prepare (fs, 512);
        const double hopSec = probe.hopSize() / fs;
        // silence 0.5 s, then A3+30c tone 1 s, then silence. Host timeline starts at 10 s.
        const double onset = 0.5, off = 1.5, host = 10.0;
        auto tone = harmonicTone (fs, off - onset, [] (double) { return 57.3; }, 15);
        std::vector<float> x ((size_t) (2.0 * fs), 0.0f);
        for (size_t i = 0; i < tone.size(); ++i) x[(size_t) (onset * fs) + i] = tone[i];
        double firstOn[3] = { 0, 0, 0 }, lastOn[3] = { 0, 0, 0 }; int k = 0; bool same = true;
        std::vector<double> refTimes;
        for (int block : { 1, 64, 4096 })
        {
            auto h = std::make_unique<RecordingHooks>();
            TunerParams p; p.retuneMs = 0; p.hooks = h.get();
            runHost (fs, x, p, block, host);
            double f = NAN, l = NAN; bool monotonic = true, pitchOk = true;
            for (int i = 0; i < h->num; ++i)
            {
                if (i > 0 && h->times[i] <= h->times[i - 1] - 1e-9) monotonic = false;
                if (h->counts[i] > 0) { if (std::isnan (f)) f = h->times[i]; l = h->times[i]; if (std::abs (h->midi[i] - 57.3f) > 0.05f) pitchOk = false; }
            }
            if (block == 1) { for (int i = 0; i < h->num; ++i) refTimes.push_back (h->times[i]); }
            else { if ((int) refTimes.size() != h->num) same = false; else for (int i = 0; i < h->num; ++i) if (std::abs (refTimes[(size_t) i] - h->times[i]) > 1e-9) same = false; }
            firstOn[k] = f - (host + onset); lastOn[k] = l - (host + off); ++k;
            if (block == 1)
            {
                std::printf ("  fs=%6.0f hop=%.2f ms frames=%d: first voiced report %+.2f ms after onset, last voiced %+.2f ms after offset, monotonic=%d, pitch=57.3 +-5c: %d\n",
                             fs, 1000 * hopSec, h->num, 1000 * firstOn[0], 1000 * lastOn[0], (int) monotonic, (int) pitchOk);
                check (firstOn[0] >= -hopSec && firstOn[0] <= 3.0 * hopSec, "first voiced report is 0..3 hops after the onset (detector needs ~2.5 hops of tone)");
                check (std::abs (lastOn[0]) <= hopSec * 2.5, "last voiced onDetected time near the real offset (2.5 hops, includes 1-hop hold)");
                check (monotonic && pitchOk, "times increasing, captured pitch correct");
            }
        }
        // Time-stamp accuracy: continuous tone stepping A3 -> C4 at exactly t = 1.0 s (host offset 10 s).
        {
            auto xs = harmonicTone (fs, 2.0, [] (double t) { return t < 1.0 ? 57.0 : 60.0; }, 15);
            auto h = std::make_unique<RecordingHooks>();
            TunerParams p; p.retuneMs = 0; p.hooks = h.get();
            runHost (fs, xs, p, 64, host);
            double lastOld = NAN, firstNew = NAN;
            for (int i = 0; i < h->num; ++i)
            {
                if (h->counts[i] > 0 && std::abs (h->midi[i] - 57.0f) < 0.1f) lastOld = h->times[i];
                if (h->counts[i] > 0 && std::abs (h->midi[i] - 60.0f) < 0.1f && std::isnan (firstNew)) firstNew = h->times[i];
            }
            std::printf ("            pitch step A3->C4 at host 11.000 s: last A3 frame %+.2f ms, first C4 frame %+.2f ms (frames in between = mixed window, count 0)\n",
                         1000 * (lastOld - (host + 1.0)), 1000 * (firstNew - (host + 1.0)));
            check (lastOld <= host + 1.0 + hopSec && firstNew >= host + 1.0 - hopSec && firstNew - lastOld <= 5 * hopSec,
                   "step bracketed: last old-pitch frame <= step + 1 hop, first new-pitch frame >= step - 1 hop");
        }
        // Time-stamp accuracy on a continuous glide (1 semitone per 100 ms): timing error = pitch error / slope.
        {
            const double slope = 10.0; // semitones per second
            auto xg = harmonicTone (fs, 1.2, [&] (double t) { return 50.0 + slope * t; }, 15);
            auto h = std::make_unique<RecordingHooks>();
            TunerParams p; p.retuneMs = 0; p.hooks = h.get();
            runHost (fs, xg, p, 64, host);
            double se = 0, me = 0; int c = 0;
            for (int i = 0; i < h->num; ++i)
            {
                const double t = h->times[i] - host;
                if (h->counts[i] == 0 || t < 0.1 || t > 1.1) continue;
                const double err = ((double) h->midi[i] - (50.0 + slope * t)) / slope; // seconds
                se += err * err; me += err; ++c;
            }
            std::printf ("            glide 10 st/s: %d frames, timestamp error mean %+.2f ms, rms %.2f ms\n", c, 1000 * me / c, 1000 * std::sqrt (se / c));
            check (c > 200 && std::abs (me / c) <= hopSec && std::sqrt (se / c) <= hopSec, "onDetected timestamps accurate within one hop (glide)");
        }
        std::printf ("            first-voiced offset for blocks 1/64/4096: %+.3f / %+.3f / %+.3f ms\n", 1000 * firstOn[0], 1000 * firstOn[1], 1000 * firstOn[2]);
        check (same, "onDetected times identical for block sizes 1, 64, 4096");
    }

    // Override A3 -> C4 between t = 1.0 and 2.0 s (host time == input time here)
    const double fs = 48000;
    auto x = harmonicTone (fs, 3.0, [] (double) { return 57.2; }, 15);
    auto h = std::make_unique<RecordingHooks>(); h->ovStart = 1.0; h->ovEnd = 2.0; h->ovTarget = 60.0f;
    TunerParams p; p.retuneMs = 0; p.manualRetuneMs = 5; p.hooks = h.get();
    auto y = runHost (fs, x, p, 256, 0.0);
    wav::write (outPath ("t6_override_in.wav"), x, (int) fs);
    wav::write (outPath ("t6_override_out.wav"), y, (int) fs);
    MonoTuner probe; probe.prepare (fs, 512); const double L = probe.latencySamples() / fs;
    auto pitchIn = [&] (double a, double b) { return midiOfPeriod (measurePeriod (&y[(size_t) (a * fs)], (int) ((b - a) * fs), fs, 30, 2500), fs); };
    const double before = pitchIn (0.3, 0.9), during = pitchIn (1.1 + L, 1.9 + L), after = pitchIn (2.15 + L, 2.9);
    std::printf ("  override A3+20c -> C4 in [1,2) s: output before=%.3f  during=%.3f  after=%.3f (MIDI; expect 57 / 60 / 57)\n", before, during, after);
    check (std::abs (before - 57.0) < 0.05 && std::abs (after - 57.0) < 0.05, "outside the override window: normal auto-tune to A3 (5 c)");
    check (std::abs (during - 60.0) < 0.05, "inside the override window: C4 (5 c)");
    // where does the output switch? (track, 5 ms steps)
    auto tr = pitchTrack (y, fs, 0.005, 0.020);
    double up = NAN, down = NAN;
    for (size_t i = 1; i < tr.size(); ++i)
    {
        if (std::isnan (up) && tr[i] > 58.5) up = i * 0.005 + 0.010;
        if (! std::isnan (up) && std::isnan (down) && tr[i] < 58.5) down = i * 0.005 + 0.010;
    }
    std::printf ("  output switches to C4 at %.3f s and back at %.3f s (expected 1.0 + latency %.3f = %.3f and %.3f)\n", up, down, L, 1.0 + L, 2.0 + L);
    check (std::abs (up - (1.0 + L)) < 0.015 && std::abs (down - (2.0 + L)) < 0.015, "override edges within 15 ms of the expected output time");
}

// ------------------------------------------------------------------ test 7: onDetected amplitudes
// Sine stepping from -6 dBFS to -18 dBFS at t = 1 s (host time == input time): the reported
// amplitude must be the window RMS (0.354 / 0.0887), steady within each level, 12 dB apart,
// and the step must appear at the right time stamp. Also a full-scale sine must read ~0.707.
static void test7()
{
    std::printf ("\n=== Test 7: onDetected amplitudes (level step -6 -> -18 dBFS) ===\n");
    for (double fs : { 44100.0, 48000.0, 96000.0 })
        for (double midiNote : { 31.0, 45.0, 57.3, 76.0 })
        {
            const double f = 440.0 * std::pow (2.0, (midiNote - 69.0) / 12.0);
            const double a1 = std::pow (10.0, -6.0 / 20.0), a2 = std::pow (10.0, -18.0 / 20.0);
            std::vector<float> x ((size_t) (2.0 * fs));
            for (size_t i = 0; i < x.size(); ++i)
            {
                const double t = (double) i / fs;
                x[i] = (float) ((t < 1.0 ? a1 : a2) * std::sin (2.0 * kPi * f * t));
            }
            auto h = std::make_unique<RecordingHooks>();
            TunerParams p; p.retuneMs = 0; p.hooks = h.get();
            runHost (fs, x, p, 128, 0.0);
            // steady segments, well away from the step and the start (window <= ~60 ms)
            double s1 = 0, q1 = 0, s2 = 0, q2 = 0, jump = 0; int c1 = 0, c2 = 0; bool nullOk = true;
            float prev = NAN; double tStep = NAN; int misplaced = 0;
            // the Hann-weighted mean square is halfway between the two levels when the window is centred on the step
            const double midMs = 0.25 * (a1 * a1 + a2 * a2);
            MonoTuner probe; probe.prepare (fs, 512);
            const double hopSec = probe.hopSize() / fs;
            for (int i = 0; i < h->num; ++i)
            {
                if (h->counts[i] == 0) continue;
                if (! std::isfinite (h->amps[i]) || h->amps[i] <= 0.0f) { nullOk = false; continue; }
                const double t = h->times[i], db = 20.0 * std::log10 ((double) h->amps[i]);
                const bool low = (double) h->amps[i] * h->amps[i] < midMs;
                if (std::isnan (tStep) && t > 0.5 && low) tStep = t;
                if ((t < 1.0 - 0.001 && low) || (t > 1.0 + hopSec + 0.001 && ! low)) ++misplaced;
                if (t > 0.15 && t < 0.9)  { s1 += db; q1 += db * db; ++c1; if (std::isfinite (prev)) jump = std::max (jump, std::abs (db - 20.0 * std::log10 ((double) prev))); }
                if (t > 1.1 && t < 1.85) { s2 += db; q2 += db * db; ++c2; if (std::isfinite (prev)) jump = std::max (jump, std::abs (db - 20.0 * std::log10 ((double) prev))); }
                prev = (t > 0.15 && t < 0.9) || (t > 1.1 && t < 1.85) ? h->amps[i] : NAN;
            }
            if (c1 < 10 || c2 < 10) { check (false, "enough voiced frames at both levels"); continue; }
            const double m1 = s1 / c1, m2 = s2 / c2;
            const double sd = std::sqrt (std::max (q1 / c1 - m1 * m1, 0.0) + std::max (q2 / c2 - m2 * m2, 0.0));
            std::printf ("  fs=%6.0f MIDI %4.1f (%6.1f Hz): -6 dBFS reads %.4f (%.2f dB, expect %.2f), -18 dBFS reads %.4f, drop %.3f dB, sd %.3f dB, max hop jump %.3f dB, first low frame %+.2f ms after the step\n",
                         fs, midiNote, f, std::pow (10.0, m1 / 20.0), m1, 20.0 * std::log10 (a1 / std::sqrt (2.0)), std::pow (10.0, m2 / 20.0),
                         m1 - m2, sd, jump, 1000.0 * (tStep - 1.0));
            check (nullOk, "voiced frames carry a finite positive amplitude");
            check (std::abs (m1 - 20.0 * std::log10 (a1 / std::sqrt (2.0))) < 0.25, "-6 dBFS sine reads its RMS (0.354) within 0.25 dB");
            check (std::abs ((m1 - m2) - 12.0) < 0.25, "level step reads a 12 dB drop (within 0.25 dB)");
            check (sd < 0.05 && jump < 0.1, "amplitude steady on a steady tone (sd < 0.05 dB, hop-to-hop < 0.1 dB)");
            check (misplaced == 0 && tStep >= 1.0 - 0.001, "amplitude step consistent with the time stamps (every voiced frame on the correct side, 1-hop margin)");
        }
    // full-scale sine reads its RMS
    {
        const double fs = 48000.0;
        std::vector<float> x ((size_t) fs);
        for (size_t i = 0; i < x.size(); ++i) x[i] = (float) std::sin (2.0 * kPi * 220.0 * (double) i / fs);
        auto h = std::make_unique<RecordingHooks>();
        TunerParams p; p.hooks = h.get();
        runHost (fs, x, p, 512, 0.0);
        double s = 0; int c = 0;
        for (int i = 0; i < h->num; ++i) if (h->counts[i] > 0 && h->times[i] > 0.1 && h->times[i] < 0.9) { s += h->amps[i]; ++c; }
        std::printf ("  full-scale 220 Hz sine: mean amplitude %.4f over %d frames (expect 0.7071)\n", c ? s / c : 0.0, c);
        check (c > 100 && std::abs (s / c - 0.70711) < 0.01, "full-scale sine reads ~0.707");
        int nullCount = 0, unvoiced = 0;
        for (int i = 0; i < h->num; ++i) if (h->counts[i] == 0) { ++unvoiced; if (std::isnan (h->amps[i])) ++nullCount; }
        check (unvoiced == nullCount, "unvoiced frames: count 0 (amplitudes ignored)");
    }
}

int main (int argc, char** argv)
{
    std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "1") test1();
    if (only.empty() || only == "2") test2();
    if (only.empty() || only == "3") test3();
    if (only.empty() || only == "4") test4();
    if (only.empty() || only == "5") test5();
    if (only.empty() || only == "6") test6();
    if (only.empty() || only == "7") test7();
    if (only.empty() || only == "perf") perf();
    std::printf ("\n%s (%d failure%s)\n", g_failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
