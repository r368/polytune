#pragma once
// End-to-end audio checks that every correction control in TunerParams changes the processed audio
// as intended. Engine-agnostic (template on the engine factory); used by tests/mono and tests/poly.
// The output pitch is measured with a YIN pitch tracker on the latency-compensated output.
#include "audio_util.h"

#include <memory>

namespace tu {

struct AlwaysOverride : polytune::PitchHooks
{
    float target = 60.0f;
    bool overrideTarget (double, float, float& t) const override { t = target; return true; }
};

template <class MakeEngine>
struct ControlsE2E
{
    const char* name;
    MakeEngine make;
    double fs = 48000.0;
    double vib = 0.40;   // test vibrato depth (semitones); the poly detector tracks up to ~+-30 c at 5.5 Hz

    Track process (const std::vector<float>& x, const polytune::TunerParams& p, std::vector<float>* outAudio = nullptr)
    {
        auto e = make();
        auto y = runAligned (*e, fs, x, p, 256);
        if (outAudio) *outAudio = y;
        return pitchTrack (y, fs, 0.005, 0.030, 70.0, 1000.0);
    }
    std::vector<float> tone (double sec, const std::function<double (double)>& m)
    {
        auto x = harmonic (fs, sec, m, 12, 3);
        normalisePeak (x, 0.5);
        return x;
    }
    static polytune::TunerParams chromatic() { polytune::TunerParams p; p.retuneMs = 0.0f; return p; }

    void label (const char* what) { std::printf ("\n  -- %s: %s --\n", name, what); }
    std::string tag (const char* s) const { return std::string (name) + ": " + s; }

    void runAll()
    {
        std::printf ("\n=== %s: end-to-end correction controls ===\n", name);
        robotAndRetune();
        amountToleranceDetune();
        humanize();
        flex();
        naturalVibrato();
        grace();
        createdVibrato();
        tremolo();
        manualAndBypass();
    }

    void robotAndRetune()
    {
        label ("retune speed (robot mode must stay perfectly flat)");
        const double d = vib < 0.30 ? vib : 0.30;
        auto xv = tone (3.0, [d] (double t) { return 57.15 + d * std::sin (2 * kPi * 5.5 * t); });
        auto p = chromatic();
        auto r0 = process (xv, p);
        p.retuneMs = 200.0f;
        auto r2 = process (xv, p);
        const Stats s0 = trackStats (r0, 0.5, 2.8);
        const double a0 = trackSineAmp (r0, 0.5, 2.8, 5.5), a2 = trackSineAmp (r2, 0.5, 2.8, 5.5);
        std::printf ("  vibrato +-%.0f c around 57.15: retune 0 -> mean %.4f sd %.2f c (vibrato %.1f c); retune 200 ms -> vibrato %.1f c\n",
                     100 * d, s0.mean, 100 * s0.sd, a0, a2);
        check (std::fabs (s0.mean - 57.0) < 0.03 && 100 * s0.sd < 4.0 && a0 < 3.0, tag ("retune 0 = flat hard snap (robot) on a vibrato"));
        check (a2 > a0 + 50.0 * d, tag ("retune 200 ms lets the vibrato through"));
    }

    void amountToleranceDetune()
    {
        label ("amount / tolerance / scale detune");
        auto x = tone (1.5, [] (double) { return 57.3; });
        auto p = chromatic();
        const double base = trackStats (process (x, p), 0.4, 1.3).mean;
        p.amount = 0.5f;
        const double half = trackStats (process (x, p), 0.4, 1.3).mean;
        p.amount = 1.0f; p.toleranceCents = 40.0f;
        const double tol = trackStats (process (x, p), 0.4, 1.3).mean;
        p.toleranceCents = 0.0f; p.scaleDetuneCents = 20.0f;
        const double det = trackStats (process (x, p), 0.4, 1.3).mean;
        std::printf ("  input 57.30: default %.4f, amount 0.5 %.4f, tolerance 40 c %.4f, detune +20 c %.4f\n", base, half, tol, det);
        check (std::fabs (base - 57.0) < 0.03, tag ("default corrects to 57"));
        check (std::fabs (half - 57.15) < 0.03, tag ("amount 0.5 corrects half way"));
        check (std::fabs (tol - 57.3) < 0.03, tag ("tolerance 40 c leaves a 30 c offset alone"));
        check (std::fabs (det - 57.2) < 0.03, tag ("scale detune +20 c lands 20 c sharp"));
    }

    void humanize()
    {
        label ("humanize");
        const double d = vib;
        auto x = tone (3.0, [d] (double t) { return 57.05 + d * std::sin (2 * kPi * 5.5 * t); });   // never crosses 57.5
        auto p = chromatic();
        auto r0 = process (x, p);
        p.humanize = 1.0f;
        auto r1 = process (x, p);
        const double a0 = trackSineAmp (r0, 0.6, 2.8, 5.5), a1 = trackSineAmp (r1, 0.6, 2.8, 5.5);
        const double c1 = trackStats (r1, 0.6, 2.8).mean;
        std::printf ("  vibrato +-%.0f c around 57.05: humanize 0 -> vibrato %.1f c; humanize 1 -> vibrato %.1f c, centre %.4f\n", 100 * d, a0, a1, c1);
        check (a1 > 75.0 * d && a0 < 5.0, tag ("humanize keeps the singer's vibrato"));
        check (std::fabs (c1 - 57.0) < 0.05, tag ("humanize lands the note centre on the target (5 c)"));
    }

    void flex()
    {
        label ("flex-tune");
        auto bendCurve = [] (double t)
        {
            double d = 0.0;
            if (t > 0.80 && t < 0.85) d = 0.5 - 0.5 * std::cos (kPi * (t - 0.80) / 0.05);
            else if (t >= 0.85 && t <= 1.0) d = 1.0;
            else if (t > 1.0 && t < 1.05) d = 0.5 + 0.5 * std::cos (kPi * (t - 1.0) / 0.05);
            return 57.0 - 0.6 * d;
        };
        auto x = tone (1.6, bendCurve);
        auto off = tone (1.2, [] (double) { return 57.15; });
        auto p = chromatic();
        const double b0 = trackStats (process (x, p), 0.88, 0.97).mean;
        p.flexTune = 0.5f;
        const double b1 = trackStats (process (x, p), 0.88, 0.97).mean;
        const double o1 = trackStats (process (off, p), 0.4, 1.1).mean;
        std::printf ("  -60 c bend (sung 56.40): flex 0 -> %.3f, flex 0.5 -> %.3f;  15 c sharp note with flex 0.5 -> %.4f\n", b0, b1, o1);
        check (std::fabs (b1 - 56.4) < 0.05 && std::fabs (b0 - 56.4) > 0.25, tag ("flex leaves a 60-cent bend alone (flex 0 corrects it)"));
        check (std::fabs (o1 - 57.0) < 0.03, tag ("flex still corrects a 15-cent-off note"));
    }

    void naturalVibrato()
    {
        label ("natural vibrato");
        const double d = vib < 0.30 ? vib : 0.30;
        auto x = tone (3.0, [d] (double t) { return 57.2 + d * std::sin (2 * kPi * 5.5 * t); });
        auto p = chromatic(); p.humanize = 1.0f;
        const double a0 = trackSineAmp (process (x, p), 0.8, 2.8, 5.5);
        p.naturalVibratoDb = 6.0f;
        const double a6 = trackSineAmp (process (x, p), 0.8, 2.8, 5.5);
        p.naturalVibratoDb = -12.0f;
        const double am = trackSineAmp (process (x, p), 0.8, 2.8, 5.5);
        std::printf ("  +-%.0f c vibrato, humanize 1:", 100 * d);
        std::printf (" 0 dB -> %.1f c, +6 dB -> %.1f c (x%.2f), -12 dB -> %.1f c (x%.2f)\n", a0, a6, a6 / a0, am, am / a0);
        check (std::fabs (a6 / a0 - 2.0) < 0.3, tag ("natural vibrato +6 dB doubles the vibrato"));
        check (am / a0 < 0.35, tag ("natural vibrato -12 dB nearly removes it"));
    }

    void grace()
    {
        label ("onset grace (scoop)");
        // silence, then a slow scoop 56.4 -> 57.1 over 250 ms, then held
        auto body = tone (1.2, [] (double t) { return t < 0.25 ? 56.4 + 0.7 * t / 0.25 : 57.1; });
        std::vector<float> x ((size_t) (0.3 * fs), 0.0f);
        x.insert (x.end(), body.begin(), body.end());
        auto p = chromatic(); p.retuneMs = 10.0f;
        auto r0 = process (x, p);
        p.onsetGraceMs = 200.0f;
        auto r1 = process (x, p);
        // scoop at 0.3 + 0.10 .. 0.3 + 0.18 s: sung 56.68 .. 56.90
        double e0 = 0, e1 = 0; int n = 0;
        for (size_t i = 0; i < r0.t.size(); ++i)
            if (r0.t[i] > 0.40 && r0.t[i] < 0.48 && std::isfinite (r0.m[i]) && std::isfinite (r1.m[i]))
            {
                const double sung = 56.4 + 0.7 * (r0.t[i] - 0.3) / 0.25;
                e0 += std::fabs (r0.m[i] - sung); e1 += std::fabs (r1.m[i] - sung); ++n;
            }
        e0 /= std::max (1, n); e1 /= std::max (1, n);
        const double end1 = trackStats (r1, 1.0, 1.4).mean;
        std::printf ("  %d frames; 100..180 ms into the scoop:", n);
        std::printf (" mean |out - sung| grace 0 = %.1f c, grace 200 ms = %.1f c; held part with grace %.4f\n", 100 * e0, 100 * e1, end1);
        check (n > 5 && e1 < 0.04 && e0 > 0.10, tag ("onset grace lets the scoop through"));
        check (std::fabs (end1 - 57.0) < 0.03, tag ("after the grace the note is corrected"));
    }

    void createdVibrato()
    {
        label ("created vibrato");
        auto x = tone (3.0, [] (double) { return 57.0; });
        auto p = chromatic();
        p.vibratoShape = 1; p.vibratoRateHz = 5.0f; p.vibratoDepthCents = 50.0f; p.vibratoDelayMs = 300.0f; p.vibratoOnsetMs = 200.0f;
        auto r = process (x, p);
        const Stats pre = trackStats (r, 0.08, 0.25);
        const double amp = trackSineAmp (r, 0.8, 2.8, 5.0), rate = trackRate (r, 0.8, 2.8);
        std::printf ("  sine 5 Hz 50 c, delay 300 ms: before the delay sd %.2f c; after: depth %.1f c at %.2f Hz\n", 100 * pre.sd, amp, rate);
        check (100 * pre.sd < 3.0, tag ("no vibrato before the delay"));
        check (std::fabs (amp - 50.0) < 6.0 && std::fabs (rate - 5.0) < 0.1, tag ("created vibrato depth and rate"));
        p.vibratoShape = 2;
        auto sq = process (x, p);
        auto nearPeak = [] (const Track& tr) { int c = 0, n = 0; for (size_t i = 0; i < tr.t.size(); ++i) if (tr.t[i] > 0.8 && tr.t[i] < 2.8 && std::isfinite (tr.m[i])) { ++n; if (std::fabs (tr.m[i] - 57.0) > 0.4) ++c; } return (double) c / std::max (1, n); };
        std::printf ("  time beyond 80 %% depth: sine %.2f, square %.2f\n", nearPeak (r), nearPeak (sq));
        check (nearPeak (sq) > nearPeak (r) + 0.2, tag ("square vibrato shape is flat-topped"));
        p.vibratoShape = 1; p.vibratoVariation = 1.0f;
        auto v = process (x, p);
        double amin = 1e9, amax = 0;
        for (double t0 = 0.8; t0 + 0.4 < 2.8; t0 += 0.4) { const double a = trackSineAmp (v, t0, t0 + 0.4, 5.0); amin = std::min (amin, a); amax = std::max (amax, a); }
        std::printf ("  variation 1: depth per 0.4 s %.1f..%.1f c\n", amin, amax);
        check (amax - amin > 8.0, tag ("vibrato variation changes the depth over time"));
        p.vibratoVariation = 0.0f; p.vibratoShape = 0;
        auto none = process (x, p);
        check (trackSineAmp (none, 0.8, 2.8, 5.0) < 2.0, tag ("shape 0 = no created vibrato"));
    }

    void tremolo()
    {
        label ("vibrato amplitude (tremolo)");
        auto x = tone (2.5, [] (double) { return 57.0; });
        auto p = chromatic();
        p.vibratoShape = 1; p.vibratoRateHz = 5.0f; p.vibratoDepthCents = 20.0f; p.vibratoDelayMs = 0.0f; p.vibratoOnsetMs = 0.0f;
        std::vector<float> y0, y1;
        process (x, p, &y0);
        p.vibratoAmpPercent = 60.0f;
        process (x, p, &y1);
        auto e0 = rmsEnv (y0, fs, 0.005, 0.01), e1 = rmsEnv (y1, fs, 0.005, 0.01);
        double lo0 = 1e9, hi0 = 0, lo1 = 1e9, hi1 = 0;
        for (size_t i = (size_t) (0.5 / 0.005); i < (size_t) (2.2 / 0.005) && i < e1.size(); ++i)
        { lo0 = std::min (lo0, e0[i]); hi0 = std::max (hi0, e0[i]); lo1 = std::min (lo1, e1[i]); hi1 = std::max (hi1, e1[i]); }
        std::printf ("  RMS envelope max/min: amplitude 0 %% -> %.2f dB, 60 %% -> %.2f dB (ideal 7.96 dB); max level %.3f vs %.3f\n",
                     dB (hi0 / lo0), dB (hi1 / lo1), hi1, hi0);
        check (dB (hi0 / lo0) < 1.0, tag ("no tremolo at amplitude 0"));
        check (dB (hi1 / lo1) > 6.0 && dB (hi1 / lo1) < 10.0 && hi1 <= hi0 * 1.05, tag ("amplitude 60 % gives ~8 dB tremolo, never louder than the input"));
    }

    void manualAndBypass()
    {
        label ("manual override + bypass");
        auto x = tone (2.0, [] (double t) { return 57.3 + 0.15 * std::sin (2 * kPi * 5.5 * t); });
        AlwaysOverride hk; hk.target = 60.0f;
        auto p = chromatic(); p.hooks = &hk; p.manualRetuneMs = 0.0f; p.transposeSemis = 2.0f;
        p.humanize = 1.0f; p.vibratoShape = 1; p.vibratoDepthCents = 60.0f; p.vibratoDelayMs = 0.0f; p.vibratoOnsetMs = 0.0f; p.naturalVibratoDb = 12.0f;
        std::vector<float> y;
        auto r = process (x, p, &y);
        const Stats s = trackStats (r, 0.4, 1.8);
        std::printf ("  override -> 60 (+2 transpose) with humanize/vibrato/natural vibrato on: mean %.4f sd %.2f c\n", s.mean, 100 * s.sd);
        check (std::fabs (s.mean - 62.0) < 0.03 && 100 * s.sd < 4.0, tag ("manual target + transpose; humanize / natural + created vibrato skipped"));

        auto b = chromatic();
        b.pitchClassMask[9] = false; b.pitchClassBypass[9] = true;
        auto steady = tone (1.5, [] (double) { return 57.3; });
        const double m = trackStats (process (steady, b), 0.4, 1.3).mean;
        b.pitchClassBypass[9] = false;
        const double rm = trackStats (process (steady, b), 0.4, 1.3).mean;
        std::printf ("  A bypassed: 57.30 -> %.4f; A removed: -> %.4f\n", m, rm);
        check (std::fabs (m - 57.3) < 0.03, tag ("a bypassed note passes uncorrected"));
        check (std::fabs (rm - 58.0) < 0.03, tag ("a removed note is retuned to the nearest allowed note"));
    }
};

template <class MakeEngine>
ControlsE2E<MakeEngine> makeControlsE2E (const char* name, MakeEngine m) { return ControlsE2E<MakeEngine> { name, m }; }

} // namespace tu
