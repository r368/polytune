// Standalone test program for polytune::PolyTuner.
// Build: see build.sh (g++ -std=c++17 -O2 -Wall -Wextra).
#include "../../src/dsp/PolyTuner.h"
#include "wav.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace polytune;

static const double kPi = 3.14159265358979323846;
static std::string outDir = "out/";
static int failures = 0;

static void check (bool ok, const char* what)
{
    std::printf ("    [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (! ok) ++failures;
}

static double midiHz (double m) { return 440.0 * std::pow (2.0, (m - 69.0) / 12.0); }

struct Tone { double midi; double cents; int harmonics; double gain; double vibCents = 0.0; double vibHz = 5.5; };

static std::vector<float> makeTones (const std::vector<Tone>& tones, double sr, double seconds, unsigned seed = 1)
{
    std::mt19937 rng (seed);
    std::uniform_real_distribution<double> uph (0.0, 2.0 * kPi);
    const size_t n = (size_t) (sr * seconds);
    std::vector<double> acc (n, 0.0);
    for (const auto& t : tones)
    {
        const double f0 = midiHz (t.midi + t.cents / 100.0);
        for (int k = 1; k <= t.harmonics; ++k)
        {
            if (k * f0 > sr * 0.45) break;
            const double a = t.gain / std::pow ((double) k, 0.9) * (0.7 + 0.3 * std::cos (k * 1.3));
            double ph = uph (rng);
            const double vph = uph (rng);
            for (size_t i = 0; i < n; ++i)
            {
                const double tt = (double) i / sr;
                const double fe = f0 * k * std::pow (2.0, t.vibCents / 1200.0 * std::sin (2.0 * kPi * t.vibHz * tt + vph));
                ph += 2.0 * kPi * fe / sr;
                acc[i] += a * std::sin (ph);
            }
        }
    }
    // short fades
    const size_t fade = (size_t) (0.01 * sr);
    std::vector<float> out (n);
    for (size_t i = 0; i < n; ++i)
    {
        double g = 1.0;
        if (i < fade) g = (double) i / (double) fade;
        if (n - 1 - i < fade) g = (double) (n - 1 - i) / (double) fade;
        out[i] = (float) (acc[i] * g);
    }
    return out;
}

static void normalise (std::vector<float>& x, double peak)
{
    double m = 1e-12;
    for (float v : x) m = std::max (m, (double) std::fabs (v));
    for (float& v : x) v = (float) (v * peak / m);
}

// Runs the engine; returns output aligned to the input (latency removed), same length.
static std::vector<float> run (PolyTuner& eng, const std::vector<float>& in, double sr, const TunerParams& p,
                               int block, int maxBlock = 4096, bool align = true)
{
    eng.prepare (sr, maxBlock);
    const int lat = eng.latencySamples();
    std::vector<float> buf (in);
    buf.resize (in.size() + (size_t) lat, 0.0f);
    for (size_t pos = 0; pos < buf.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, buf.size() - pos);
        eng.process (buf.data() + pos, n, p);
    }
    if (! align) return buf;
    return std::vector<float> (buf.begin() + lat, buf.begin() + lat + (long) in.size());
}

// Frequency of the strongest component within +-rangeCents of fNom (Hann-windowed DTFT search).
static double measureFreq (const std::vector<float>& x, double sr, double t0, double t1, double fNom, double rangeCents = 70.0)
{
    const size_t a = (size_t) (t0 * sr), b = std::min (x.size(), (size_t) (t1 * sr));
    const size_t L = b - a;
    std::vector<double> w (L);
    for (size_t i = 0; i < L; ++i) w[i] = x[a + i] * (0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) (L - 1)));
    auto power = [&] (double f)
    {
        const double om = 2.0 * kPi * f / sr;
        // recursive oscillator for speed
        double c = std::cos (om), s = std::sin (om), cr = 1.0, ci = 0.0, re = 0.0, im = 0.0;
        for (size_t i = 0; i < L; ++i)
        {
            re += w[i] * cr; im -= w[i] * ci;
            const double nr = cr * c - ci * s; ci = cr * s + ci * c; cr = nr;
        }
        return re * re + im * im;
    };
    double bestC = 0.0, bestP = -1.0;
    for (double cts = -rangeCents; cts <= rangeCents; cts += 1.0)
    {
        const double pw = power (fNom * std::pow (2.0, cts / 1200.0));
        if (pw > bestP) { bestP = pw; bestC = cts; }
    }
    double lo = bestC - 1.0, hi = bestC + 1.0; // golden section
    for (int it = 0; it < 40; ++it)
    {
        const double m1 = lo + (hi - lo) * 0.382, m2 = lo + (hi - lo) * 0.618;
        if (power (fNom * std::pow (2.0, m1 / 1200.0)) > power (fNom * std::pow (2.0, m2 / 1200.0))) hi = m2; else lo = m1;
    }
    return fNom * std::pow (2.0, 0.5 * (lo + hi) / 1200.0);
}

static double cents (double f, double ref) { return 1200.0 * std::log2 (f / ref); }

static double rms (const std::vector<float>& x, size_t a = 0, size_t b = 0)
{
    if (b == 0 || b > x.size()) b = x.size();
    double s = 0.0;
    for (size_t i = a; i < b; ++i) s += (double) x[i] * x[i];
    return std::sqrt (s / (double) std::max<size_t> (1, b - a));
}

static TunerParams cMajor()
{
    TunerParams p;
    const bool m[12] = { 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1 };
    for (int i = 0; i < 12; ++i) p.pitchClassMask[(size_t) i] = m[i];
    p.retuneMs = 0.0f; p.amount = 1.0f;
    return p;
}

static void dumpDetected (const PolyTuner& e)
{
    float d[16], t[16];
    const int n = e.getDetected (d, t, 16);
    std::printf ("    getDetected: %d voice(s):", n);
    for (int i = 0; i < n; ++i) std::printf (" %.2f->%.2f", d[i], t[i]);
    std::printf ("\n");
}

// Tone test: returns max |cents error| of the measured output fundamentals vs. their targets.
static double toneTest (const char* name, const std::vector<Tone>& tones, const std::vector<double>& targetsMidi,
                        double sr, int quality, double secs, const TunerParams& p, bool writeWav, double tol = 8.0)
{
    std::printf ("  %s  (sr %.0f, quality %d)\n", name, sr, quality);
    std::vector<float> in = makeTones (tones, sr, secs);
    normalise (in, 0.5);
    PolyTuner eng (quality);
    std::vector<float> out = run (eng, in, sr, p, 512);
    dumpDetected (eng);
    double worst = 0.0;
    for (size_t i = 0; i < tones.size(); ++i)
    {
        const double fin = midiHz (tones[i].midi + tones[i].cents / 100.0);
        const double ftgt = midiHz (targetsMidi[i]);
        const double fi = measureFreq (in, sr, 1.0, secs - 0.2, ftgt, 70.0);
        const double fo = measureFreq (out, sr, 1.0, secs - 0.2, ftgt, 70.0);
        const double err = cents (fo, ftgt);
        worst = std::max (worst, std::fabs (err));
        std::printf ("    voice %zu: in %.2f Hz (%+.1f c, measured %+.1f c) -> out %.3f Hz, target %.3f Hz, error %+.2f cents\n",
                     i, fin, cents (fin, ftgt), cents (fi, ftgt), fo, ftgt, err);
    }
    const double lvl = 20.0 * std::log10 (rms (out, (size_t) sr, (size_t) ((secs - 0.2) * sr)) / rms (in, (size_t) sr, (size_t) ((secs - 0.2) * sr)));
    std::printf ("    output/input level %+.2f dB, worst error %.2f cents\n", lvl, worst);
    if (writeWav)
    {
        std::string base = outDir + name;
        wav::writeMono (base + "_in.wav", in, (int) sr);
        wav::writeMono (base + "_out.wav", out, (int) sr);
    }
    char buf[160]; std::snprintf (buf, sizeof buf, "%s: worst error %.2f cents < %.1f", name, worst, tol);
    if (tol < 0.0) { std::printf ("    [INFO] %s: worst error %.2f cents (known limit, not checked)\n", name, worst); return worst; }
    check (worst < tol, buf);
    check (std::fabs (lvl) < 3.0, "level within 3 dB");
    return worst;
}


// Manual-editor hooks used by test 8.
struct TestHooks : PitchHooks
{
    std::vector<double> times; std::vector<int> counts; std::vector<float> firstMidi;
    std::vector<std::vector<std::pair<float, float>>> voices; // per frame: (midi, amplitude)
    double t0 = 1.0, t1 = 2.0; float splitMidi = 51.0f, target = 57.0f;
    void onDetected (double time, const float* m, const float* a, int count) override
    {
        times.push_back (time); counts.push_back (count);
        float hi = NAN; for (int i = 0; i < count; ++i) if (! (m[i] <= hi)) hi = m[i];
        firstMidi.push_back (hi);
        std::vector<std::pair<float, float>> v;
        for (int i = 0; i < count; ++i) v.emplace_back (m[i], a != nullptr ? a[i] : NAN);
        voices.push_back (std::move (v));
    }
    bool overrideTarget (double time, float midi, float& tgt) const override
    {
        if (time >= t0 && time < t1 && midi > splitMidi) { tgt = target; return true; }
        return false;
    }
};

// Runs with blockStartTime set like a host would (timeline starts at startTime).
static std::vector<float> runTimeline (PolyTuner& eng, const std::vector<float>& in, double sr, TunerParams p, int block, double startTime)
{
    eng.prepare (sr, std::max (block, 512));
    const int lat = eng.latencySamples();
    std::vector<float> buf (in);
    buf.resize (in.size() + (size_t) lat, 0.0f);
    for (size_t pos = 0; pos < buf.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, buf.size() - pos);
        p.blockStartTime = startTime + (double) pos / sr;
        eng.process (buf.data() + pos, n, p);
    }
    return std::vector<float> (buf.begin() + lat, buf.begin() + lat + (long) in.size());
}

int main (int argc, char** argv)
{
    if (argc > 1) outDir = std::string (argv[1]) + "/";
    std::printf ("PolyTuner tests\n");

    // ---------------------------------------------------------------- 1. identity
    {
        std::printf ("\n[1] Identity (chromatic, amount 0)\n");
        for (double sr : { 44100.0, 48000.0, 96000.0, 192000.0 })
            for (int q : { 0, 1 })
            {
                std::vector<float> in = makeTones ({ { 48, 40, 12, 1.0 }, { 52, -35, 12, 0.8 }, { 55, 25, 12, 0.7 } }, sr, 3.0);
                std::mt19937 rng (7); std::normal_distribution<float> nd (0.0f, 0.02f);
                for (auto& v : in) v += nd (rng);
                normalise (in, 0.5);
                TunerParams p; p.amount = 0.0f;
                PolyTuner eng (q);
                std::vector<float> out = run (eng, in, sr, p, 256);
                double se = 0.0, ss = 0.0;
                for (size_t i = 0; i < in.size(); ++i) { const double d = out[i] - in[i]; se += d * d; ss += (double) in[i] * in[i]; }
                const double snr = 10.0 * std::log10 (ss / std::max (se, 1e-30));
                std::printf ("  sr %6.0f q%d  N=%5d hop=%4d latency=%5d (%.1f ms)  SNR = %.1f dB\n", sr, q, eng.fftSize(), eng.hopSize(),
                             eng.latencySamples(), 1000.0 * eng.latencySamples() / sr, snr);
                if (sr == 48000.0 && q == 1)
                {
                    wav::writeMono (outDir + "identity_in.wav", in, (int) sr);
                    wav::writeMono (outDir + "identity_out.wav", out, (int) sr);
                }
                check (snr > 40.0, "identity SNR > 40 dB");
            }
    }

    // ---------------------------------------------------------------- 2. chord
    std::printf ("\n[2] Detuned triad, C major, retune 0\n");
    const TunerParams cm = cMajor();
    for (double sr : { 44100.0, 48000.0, 96000.0 })
    {
        char name[64]; std::snprintf (name, sizeof name, "chord_C3E3G3_%dk", (int) (sr / 1000));
        toneTest (name, { { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 }, { 55, 25, 10, 0.8 } }, { 48, 52, 55 }, sr, 1, 3.0, cm, sr == 48000.0);
    }
    toneTest ("chord_C4E4G4_48k_q0", { { 60, 40, 10, 1.0 }, { 64, -35, 10, 0.9 }, { 67, 25, 10, 0.8 } }, { 60, 64, 67 }, 48000.0, 0, 3.0, cm, false);
    toneTest ("chord_C4E4G4_96k_q0", { { 60, 40, 10, 1.0 }, { 64, -35, 10, 0.9 }, { 67, 25, 10, 0.8 } }, { 60, 64, 67 }, 96000.0, 0, 3.0, cm, false);
    std::printf ("  (known limit, not counted: quality 0 has 23 Hz bins and cannot separate a close C3 triad)\n");
    toneTest ("chord_C3E3G3_48k_q0", { { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 }, { 55, 25, 10, 0.8 } }, { 48, 52, 55 }, 48000.0, 0, 3.0, cm, false, -1.0);
    // B4 +33 c lies 0.6 bin from C4's 2nd harmonic: they share one FFT peak, so B4 is a known hard case (tol 12 c)
    toneTest ("chord4_C4E4G4B4", { { 60, -42, 10, 1.0 }, { 64, 38, 10, 0.8 }, { 67, -30, 10, 0.8 }, { 71, 33, 10, 0.6 } }, { 60, 64, 67, 71 }, 48000.0, 1, 3.0, cm, true, 12.0);
    toneTest ("chord4_open_C3G3E4C5", { { 48, 35, 10, 1.0 }, { 55, -30, 10, 0.8 }, { 64, 28, 10, 0.8 }, { 72, -26, 8, 0.6 } }, { 48, 55, 64, 72 }, 48000.0, 1, 3.0, cm, true);

    // chord change with natural retune: C (C3+30, E3-30, G3+20) -> F (F3-40, A3+35, C4-25) at 1.6 s
    {
        std::printf ("  chord_change_retune20 (sr 48000, quality 1, retune 20 ms)\n");
        const double sr = 48000.0;
        std::vector<float> a = makeTones ({ { 48, 30, 10, 1.0 }, { 52, -30, 10, 0.9 }, { 55, 20, 10, 0.8 } }, sr, 1.6, 11);
        std::vector<float> b = makeTones ({ { 53, -40, 10, 1.0 }, { 57, 35, 10, 0.9 }, { 60, -25, 10, 0.8 } }, sr, 1.6, 12);
        std::vector<float> in (a); in.insert (in.end(), b.begin(), b.end());
        normalise (in, 0.5);
        TunerParams p = cMajor(); p.retuneMs = 20.0f;
        PolyTuner eng (1);
        std::vector<float> out = run (eng, in, sr, p, 128);
        double worst = 0.0;
        const double segs[2][2] = { { 0.5, 1.5 }, { 2.1, 3.1 } };
        const int notes[2][3] = { { 48, 52, 55 }, { 53, 57, 60 } };
        for (int sgm = 0; sgm < 2; ++sgm)
            for (int v = 0; v < 3; ++v)
            {
                const double f = measureFreq (out, sr, segs[sgm][0], segs[sgm][1], midiHz (notes[sgm][v]), 70.0);
                const double e = cents (f, midiHz (notes[sgm][v]));
                worst = std::max (worst, std::fabs (e));
                std::printf ("    chord %d note %d: %.3f Hz, error %+.2f cents\n", sgm, notes[sgm][v], f, e);
            }
        wav::writeMono (outDir + "chord_change_in.wav", in, (int) sr);
        wav::writeMono (outDir + "chord_change_out.wav", out, (int) sr);
        check (worst < 8.0, "chord change: all six notes within 8 cents");
    }
    {
        TunerParams p = cm; p.preserveFormants = false;
        toneTest ("chord_noformant", { { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 }, { 55, 25, 10, 0.8 } }, { 48, 52, 55 }, 48000.0, 1, 3.0, p, false);
    }
    {
        TunerParams p = cm; p.transposeSemis = 3.0f;
        toneTest ("chord_transpose+3", { { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 }, { 55, 25, 10, 0.8 } }, { 51, 55, 58 }, 48000.0, 1, 3.0, p, true);
    }

    // ---------------------------------------------------------------- 3. ranges
    std::printf ("\n[3] Extreme ranges\n");
    toneTest ("low_E1_C3", { { 28, -30, 16, 1.0 }, { 48, 35, 10, 0.6 } }, { 28, 48 }, 48000.0, 1, 4.0, cm, true);
    toneTest ("low_E1_C3_44k", { { 28, -30, 16, 1.0 }, { 48, 35, 10, 0.6 } }, { 28, 48 }, 44100.0, 1, 4.0, cm, false);
    toneTest ("low_A1_E2", { { 33, 38, 16, 1.0 }, { 40, -36, 12, 0.8 } }, { 33, 40 }, 48000.0, 1, 4.0, cm, false);
    toneTest ("high_C6_E6", { { 84, 30, 8, 1.0 }, { 88, -40, 8, 0.8 } }, { 84, 88 }, 48000.0, 1, 3.0, cm, true);
    toneTest ("high_C7", { { 96, -35, 4, 1.0 } }, { 96 }, 48000.0, 1, 3.0, [] { TunerParams p = cMajor(); p.maxFreqHz = 2500.0f; return p; }(), false);

    // ---------------------------------------------------------------- 4. mono
    std::printf ("\n[4] Single tones\n");
    toneTest ("mono_D4", { { 62, -38, 14, 1.0 } }, { 62 }, 48000.0, 1, 3.0, cm, true);
    toneTest ("mono_A2", { { 45, 44, 20, 1.0 } }, { 45 }, 48000.0, 1, 3.0, cm, false);
    toneTest ("mono_sine_A4", { { 69, 30, 1, 1.0 } }, { 69 }, 48000.0, 1, 3.0, cm, false);
    {
        // vibrato around a detuned centre, retune 0: the output centre must land on the note
        TunerParams p = cm;
        toneTest ("mono_vibrato_G3", { { 55, 30, 12, 1.0, 25.0, 5.5 } }, { 55 }, 48000.0, 1, 3.0, p, true, 15.0);
    }

    // ---------------------------------------------------------------- 5. robustness
    std::printf ("\n[5] Robustness\n");
    {
        const double sr = 48000.0;
        const size_t n = (size_t) (4 * sr);
        std::mt19937 rng (3); std::normal_distribution<float> nd (0.0f, 1.0f);
        std::vector<float> silence (n, 0.0f), noise (n), clicks (n, 0.0f), denorm (n, 1e-38f), loud (n);
        for (auto& v : noise) v = 0.25f * nd (rng);
        for (size_t i = 0; i < n; i += (size_t) (0.25 * sr))
            for (size_t j = 0; j < (size_t) (0.03 * sr) && i + j < n; ++j)
                clicks[i + j] = (float) (0.8 * std::exp (-(double) j / (0.004 * sr)) * (j < 20 ? 1.0 : nd (rng) * 0.5));
        std::vector<float> chordNoise = makeTones ({ { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 } }, sr, 4.0);
        normalise (chordNoise, 0.4);
        for (size_t i = 0; i < n; ++i) { loud[i] = (float) (4.0 * std::sin (2 * kPi * 220.0 * (double) i / sr)); chordNoise[i] += clicks[i] * 0.5f + 0.02f * nd (rng); }
        struct Case { const char* name; std::vector<float>* x; };
        Case cases[] = { { "silence", &silence }, { "white_noise", &noise }, { "click_train", &clicks }, { "denormals", &denorm },
                         { "loud_sine_+12dBFS", &loud }, { "chord_clicks_noise", &chordNoise } };
        for (auto& c : cases)
        {
            PolyTuner eng (1);
            TunerParams p = cMajor(); p.retuneMs = 10.0f;
            std::vector<float> out = run (eng, *c.x, sr, p, 512);
            bool finite = true; double peakOut = 0.0, peakIn = 0.0;
            for (float v : out) { if (! std::isfinite (v)) finite = false; peakOut = std::max (peakOut, (double) std::fabs (v)); }
            for (float v : *c.x) peakIn = std::max (peakIn, (double) std::fabs (v));
            const double ri = rms (*c.x), ro = rms (out);
            const double db = (ri > 0 && ro > 0) ? 20 * std::log10 (ro / ri) : 0.0;
            std::printf ("  %-20s finite=%d peak in %.3f out %.3f, rms change %+.2f dB\n", c.name, finite, peakIn, peakOut, db);
            check (finite, "no NaN/Inf");
            check (peakOut <= std::max (1e-30, peakIn) * 2.0, "peak bounded (<= 2x input)");
            check (std::fabs (db) < 3.0 || ri == 0.0, "rms within 3 dB");
            if (c.x == &clicks || c.x == &noise || c.x == &chordNoise)
            {
                wav::writeMono (outDir + c.name + std::string ("_in.wav"), *c.x, (int) sr);
                wav::writeMono (outDir + c.name + std::string ("_out.wav"), out, (int) sr);
            }
        }
        // NaN input must not poison the state
        std::vector<float> nanIn = makeTones ({ { 48, 40, 10, 1.0 } }, sr, 2.0);
        nanIn[1000] = NAN; nanIn[2000] = INFINITY;
        PolyTuner eng (1);
        std::vector<float> out = run (eng, nanIn, sr, cMajor(), 64);
        bool finite = true; for (float v : out) if (! std::isfinite (v)) finite = false;
        check (finite, "NaN/Inf input samples are sanitised");
    }

    // ---------------------------------------------------------------- 6. block size + latency
    std::printf ("\n[6] Block-size invariance and latency\n");
    {
        const double sr = 48000.0;
        std::vector<float> in = makeTones ({ { 48, 40, 10, 1.0 }, { 52, -35, 10, 0.9 }, { 55, 25, 10, 0.8 } }, sr, 2.0);
        normalise (in, 0.5);
        TunerParams p = cMajor(); p.retuneMs = 15.0f;
        std::vector<float> ref;
        for (int bs : { 1, 64, 512, 4096, 1000, 8192 })
        {
            PolyTuner eng (1);
            std::vector<float> out = run (eng, in, sr, p, bs, 4096);
            if (ref.empty()) { ref = out; std::printf ("  block %4d: reference\n", bs); continue; }
            double md = 0.0; for (size_t i = 0; i < out.size(); ++i) md = std::max (md, (double) std::fabs (out[i] - ref[i]));
            std::printf ("  block %4d: max |diff| vs block 1 = %.3g\n", bs, md);
            check (md == 0.0, "bit-identical output");
        }
        for (double s : { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 })
            for (int q : { 0, 1 })
            {
                PolyTuner eng (q);
                std::vector<float> imp ((size_t) (s * 0.6), 0.0f);
                imp[1000] = 1.0f;
                TunerParams pp; pp.amount = 0.0f;
                std::vector<float> out = run (eng, imp, s, pp, 333, 4096, false);
                size_t arg = 0; for (size_t i = 0; i < out.size(); ++i) if (std::fabs (out[i]) > std::fabs (out[arg])) arg = i;
                const int measured = (int) arg - 1000;
                std::printf ("  sr %6.0f q%d: latencySamples() = %5d (%.1f ms), measured impulse delay = %5d, peak %.4f\n", s, q,
                             eng.latencySamples(), 1000.0 * eng.latencySamples() / s, measured, out[arg]);
                check (measured == eng.latencySamples(), "measured latency == latencySamples()");
            }
    }


    // ---------------------------------------------------------------- 8. manual-editor hooks
    std::printf ("\n[8] PitchHooks: override upper note +2 semitones for t in [1, 2) s\n");
    {
        const double sr = 48000.0;
        // C3 +30 c and G3 -30 c; auto-tune (C major, retune 0) -> C3 / G3; override: upper -> A3 (57)
        std::vector<float> in = makeTones ({ { 48, 30, 10, 1.0 }, { 55, -30, 10, 0.9 } }, sr, 3.5);
        normalise (in, 0.5);
        TestHooks hk;
        TunerParams p = cMajor(); p.hooks = &hk; p.manualRetuneMs = 5.0f;
        PolyTuner eng (1);
        std::vector<float> out = runTimeline (eng, in, sr, p, 256, 0.0);
        struct W { double a, b; double lowT, upT; const char* what; };
        const W ws[] = { { 0.4, 0.9, 48, 55, "before (auto)" }, { 1.15, 1.85, 48, 57, "override window" }, { 2.2, 3.3, 48, 55, "after (auto)" } };
        for (const auto& w : ws)
        {
            const double fl = measureFreq (out, sr, w.a, w.b, midiHz (w.lowT), 80.0);
            const double fu = measureFreq (out, sr, w.a, w.b, midiHz (w.upT), 80.0);
            const double el = cents (fl, midiHz (w.lowT)), eu = cents (fu, midiHz (w.upT));
            std::printf ("  %-16s [%.2f-%.2f s]: lower %.2f Hz (%+.2f c vs %.0f), upper %.2f Hz (%+.2f c vs %.0f)\n", w.what, w.a, w.b, fl, el, w.lowT, fu, eu, w.upT);
            check (std::fabs (el) < 8.0 && std::fabs (eu) < 8.0, "both notes on their expected targets");
        }
        // energy of the upper note at its auto target (G3) vs override target (A3) in 50 ms steps
        // -> locate the switch-over times in the latency-compensated output
        auto band = [&] (double t, double f)
        {
            const size_t a = (size_t) (t * sr), L = (size_t) (0.05 * sr);
            double re = 0, im = 0;
            for (size_t i = 0; i < L; ++i) { const double ti = (double) i; const double w = 0.5 - 0.5 * std::cos (2 * kPi * ti / (double) L); re += w * out[a + i] * std::cos (2 * kPi * f * ti / sr); im += w * out[a + i] * std::sin (2 * kPi * f * ti / sr); }
            return re * re + im * im;
        };
        double on = -1, off = -1;
        for (double t = 0.5; t < 3.0; t += 0.01)
        {
            const bool isA = band (t, midiHz (57)) > band (t, midiHz (55));
            if (isA && on < 0) on = t + 0.025;
            if (! isA && on > 0 && off < 0 && t > on + 0.1) off = t + 0.025;
        }
        std::printf ("  upper note switches to A3 at %.3f s and back at %.3f s (requested 1.000 / 2.000)\n", on, off);
        check (std::fabs (on - 1.0) < 0.06 && std::fabs (off - 2.0) < 0.06, "switch times within 60 ms of the edit");
        wav::writeMono (outDir + "hooks_override_in.wav", in, (int) sr);
        wav::writeMono (outDir + "hooks_override_out.wav", out, (int) sr);

        // onDetected: one call per frame, times spaced by hop / sr, identical for block size 1
        bool spacing = hk.times.size() > 10;
        for (size_t i = 1; i < hk.times.size(); ++i)
            spacing = spacing && std::fabs ((hk.times[i] - hk.times[i - 1]) - eng.hopSize() / sr) < 1e-9;
        size_t withTwo = 0; for (int c : hk.counts) if (c == 2) ++withTwo;
        std::printf ("  onDetected: %zu calls, first time %.6f s (window centre of frame 0 = %.6f), %zu frames with 2 voices\n",
                     hk.times.size(), hk.times.front(), (eng.hopSize() - eng.fftSize() / 2) / sr, withTwo);
        check (spacing, "onDetected called every hop with correct time step");
        check (std::fabs (hk.times.front() - (eng.hopSize() - eng.fftSize() / 2) / sr) < 1e-9, "frame time = window centre");
        TestHooks hk1; TunerParams p1 = p; p1.hooks = &hk1;
        PolyTuner eng1 (1);
        std::vector<float> out1 = runTimeline (eng1, in, sr, p1, 1, 0.0);
        double md = 0; for (size_t i = 0; i < out.size(); ++i) md = std::max (md, (double) std::fabs (out[i] - out1[i]));
        bool same = hk1.times.size() == hk.times.size();
        for (size_t i = 0; same && i < hk.times.size(); ++i) same = std::fabs (hk1.times[i] - hk.times[i]) < 1e-9 && hk1.counts[i] == hk.counts[i];
        std::printf ("  block 1 vs 256 with hooks: times identical = %d, max |out diff| = %.3g\n", same, md);
        check (same && md == 0.0, "hook times and output independent of block size");
        // host timeline offset (e.g. playback started at 10 s): times shift by exactly 10 s
        TestHooks hk2; hk2.t0 = 11.0; hk2.t1 = 12.0; TunerParams p2 = p; p2.hooks = &hk2;
        PolyTuner eng2 (1);
        std::vector<float> out2 = runTimeline (eng2, in, sr, p2, 512, 10.0);
        double md2 = 0; for (size_t i = 0; i < out.size(); ++i) md2 = std::max (md2, (double) std::fabs (out[i] - out2[i]));
        std::printf ("  timeline offset 10 s: first time %.6f, max |out diff| vs offset 0 = %.3g\n", hk2.times.front(), md2);
        check (std::fabs (hk2.times.front() - 10.0 - hk.times.front()) < 1e-9 && md2 == 0.0, "blockStartTime offset honoured");
    }

    // ---------------------------------------------------------------- 9. onDetected amplitudes
    std::printf ("\n[9] PitchHooks: per-voice amplitudes (one note 12 dB quieter)\n");
    {
        // expected time-domain RMS of a makeTones() voice (sum of its harmonics' A^2 / 2)
        auto voiceRms = [] (const Tone& t, double sr)
        {
            const double f0 = midiHz (t.midi + t.cents / 100.0);
            double s = 0.0;
            for (int k = 1; k <= t.harmonics && k * f0 <= sr * 0.45; ++k)
            {
                const double a = t.gain / std::pow ((double) k, 0.9) * (0.7 + 0.3 * std::cos (k * 1.3));
                s += 0.5 * a * a;
            }
            return std::sqrt (s);
        };
        struct Case { const char* name; Tone loud, quiet; double sr; int q; };
        const Case cases[] = {
            { "harmonic C4 + E4 (-12 dB)",  { 60, 0, 8, 0.3 },  { 64, 0, 8, 0.3 / 3.98107 },  48000.0, 1 },
            { "harmonic C3 + G3 (-12 dB)",  { 48, 30, 10, 0.3 }, { 55, -30, 10, 0.3 / 3.98107 }, 48000.0, 1 },
            { "harmonic A3 + E4 (-12 dB) q0", { 57, 0, 8, 0.3 }, { 64, 10, 8, 0.3 / 3.98107 }, 44100.0, 0 },
            { "harmonic E4 low, C5 loud",   { 72, 0, 6, 0.3 },  { 64, 0, 6, 0.3 / 3.98107 },  96000.0, 1 },
        };
        for (const auto& c : cases)
        {
            std::vector<float> in = makeTones ({ c.loud, c.quiet }, c.sr, 2.0);
            TestHooks hk; hk.t0 = 1e9; hk.t1 = -1e9;
            TunerParams p = cMajor(); p.hooks = &hk;
            PolyTuner eng (c.q);
            runTimeline (eng, in, c.sr, p, 256, 0.0);
            const float mL = (float) (c.loud.midi + c.loud.cents / 100.0), mQ = (float) (c.quiet.midi + c.quiet.cents / 100.0);
            double sL = 0, sQ = 0, qL = 0, qQ = 0, sR = 0, qR = 0; int n = 0, frames = 0;
            for (size_t f = 0; f < hk.times.size(); ++f)
            {
                if (hk.times[f] < 0.3 || hk.times[f] > 1.7) continue;
                ++frames;
                float aL = NAN, aQ = NAN;
                for (const auto& v : hk.voices[f])
                {
                    if (std::fabs (v.first - mL) < 0.3f) aL = v.second;
                    if (std::fabs (v.first - mQ) < 0.3f) aQ = v.second;
                }
                if (! (aL > 0.0f && aQ > 0.0f)) continue;
                const double dL = 20.0 * std::log10 ((double) aL), dQ = 20.0 * std::log10 ((double) aQ);
                sL += dL; qL += dL * dL; sQ += dQ; qQ += dQ * dQ; sR += dL - dQ; qR += (dL - dQ) * (dL - dQ); ++n;
            }
            if (n < 10) { std::printf ("  %s: only %d/%d frames with both voices\n", c.name, n, frames); check (false, "both voices detected"); continue; }
            const double mdL = sL / n, mdQ = sQ / n, mR = sR / n;
            const double sdL = std::sqrt (std::max (0.0, qL / n - mdL * mdL)), sdQ = std::sqrt (std::max (0.0, qQ / n - mdQ * mdQ));
            const double sdR = std::sqrt (std::max (0.0, qR / n - mR * mR));
            const double eL = 20.0 * std::log10 (voiceRms (c.loud, c.sr)), eQ = 20.0 * std::log10 (voiceRms (c.quiet, c.sr));
            std::printf ("  %-30s %3d/%3d frames: loud %.4f (%.2f dB, true %.2f, sd %.2f), quiet %.4f (%.2f dB, true %.2f, sd %.2f), ratio %.2f dB (sd %.2f)\n",
                         c.name, n, frames, std::pow (10.0, mdL / 20.0), mdL, eL, sdL, std::pow (10.0, mdQ / 20.0), mdQ, eQ, sdQ, mR, sdR);
            check (n >= frames * 9 / 10, "both voices reported in >= 90 % of the frames");
            check (std::fabs (mR - 12.0) < 2.0, "voice amplitude ratio 12 dB +- 2 dB");
            check (std::fabs (mdL - eL) < 1.0 && std::fabs (mdQ - eQ) < 2.0, "voice amplitudes near the true per-voice RMS (1 dB loud, 2 dB quiet)");
            check (sdL < 0.5 && sdQ < 1.0, "amplitudes steady on steady notes (sd < 0.5 / 1.0 dB)");
        }
        // one full-scale sine reads its RMS; nullptr is never passed for count > 0
        {
            const double sr = 48000.0;
            std::vector<float> in ((size_t) sr);
            for (size_t i = 0; i < in.size(); ++i) in[i] = (float) std::sin (2.0 * kPi * 220.0 * (double) i / sr);
            TestHooks hk; hk.t0 = 1e9; hk.t1 = -1e9;
            TunerParams p = cMajor(); p.hooks = &hk;
            PolyTuner eng (1);
            runTimeline (eng, in, sr, p, 512, 0.0);
            double s = 0, lo = 1e9, hi = 0; int n = 0; bool finite = true;
            for (size_t f = 0; f < hk.times.size(); ++f)
            {
                for (const auto& v : hk.voices[f]) finite = finite && std::isfinite (v.second);
                if (hk.times[f] < 0.15 || hk.times[f] > 0.85 || hk.voices[f].size() != 1) continue;
                const double a = hk.voices[f][0].second;
                s += a; lo = std::min (lo, a); hi = std::max (hi, a); ++n;
            }
            std::printf ("  full-scale 220 Hz sine: mean %.4f (min %.4f, max %.4f) over %d frames, expect 0.7071\n", n ? s / n : 0.0, lo, hi, n);
            check (finite, "every reported voice has a finite amplitude");
            check (n > 50 && std::fabs (s / n - 0.70711) < 0.02 && hi / lo < 1.02, "full-scale sine reads ~0.707, steady");
        }
    }

    // ---------------------------------------------------------------- 7. CPU
    std::printf ("\n[7] CPU\n");
    {
        const double sr = 48000.0;
        std::vector<float> seg = makeTones ({ { 48, 40, 12, 1.0, 20.0 }, { 52, -35, 12, 0.9 }, { 55, 25, 12, 0.8 }, { 60, 10, 10, 0.5 } }, sr, 5.0);
        normalise (seg, 0.5);
        std::mt19937 rng (5); std::normal_distribution<float> nd (0.0f, 0.01f);
        std::vector<float> in; in.reserve ((size_t) (60 * sr));
        while (in.size() < (size_t) (60 * sr)) for (float v : seg) { if (in.size() >= (size_t) (60 * sr)) break; in.push_back (v + nd (rng)); }
        for (int q : { 1, 0 })
            for (bool form : { true, false })
            {
                PolyTuner eng (q);
                TunerParams p = cMajor(); p.retuneMs = 10.0f; p.preserveFormants = form;
                eng.prepare (sr, 512);
                std::vector<float> buf (in);
                const auto t0 = std::chrono::steady_clock::now();
                for (size_t pos = 0; pos < buf.size(); pos += 512) eng.process (buf.data() + pos, (int) std::min<size_t> (512, buf.size() - pos), p);
                const double secs = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
                std::printf ("  q%d formants=%d: 60 s of 48 kHz mono in %.3f s -> %.0fx real time (%.2f%% of one core)\n", q, form, secs, 60.0 / secs, 100.0 * secs / 60.0);
            }
    }

    std::printf ("\n%s: %d failure(s)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
