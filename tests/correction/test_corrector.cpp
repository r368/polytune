// Unit tests for polytune::VoiceCorrector (src/dsp/Correction.h): every correction control must
// measurably change the corrected pitch in the intended direction.
#include "../../src/dsp/Correction.h"
#include "audio_util.h"

#include <functional>

using namespace polytune;
using namespace tu;

namespace {

struct Run { std::vector<double> t, det, out, gain; };

// Feeds det(t) every dt seconds for `sec` seconds (NaN = unvoiced -> noteOff()).
Run run (const TunerParams& p, const std::function<double (double)>& det, double sec, double dt = 0.004,
         const std::function<bool (double, float&)>& manual = nullptr, uint32_t seed = 1)
{
    VoiceCorrector vc (0.10f, seed);
    Run r;
    for (double t = 0.0; t < sec; t += dt)
    {
        const double d = det (t);
        if (! std::isfinite (d)) { vc.noteOff(); r.t.push_back (t); r.det.push_back (NAN); r.out.push_back (NAN); r.gain.push_back (1.0); continue; }
        float mt = 0.0f;
        const bool man = manual ? manual (t, mt) : false;
        const CorrectionResult c = vc.process ((float) d, (float) dt, p, man, mt);
        r.t.push_back (t); r.det.push_back (d); r.out.push_back (d + c.shift); r.gain.push_back (c.ampGain);
    }
    return r;
}

Track asTrack (const Run& r) { Track tr; tr.t = r.t; tr.m = r.out; return tr; }

double maxAbsDev (const Run& r, double t0, double t1, double ref)
{
    double m = 0; for (size_t i = 0; i < r.t.size(); ++i) if (r.t[i] >= t0 && r.t[i] <= t1 && std::isfinite (r.out[i])) m = std::max (m, std::fabs (r.out[i] - ref)); return m;
}
double meanOut (const Run& r, double t0, double t1) { return trackStats (asTrack (r), t0, t1).mean; }
double at (const Run& r, double t) { size_t i = 0; while (i + 1 < r.t.size() && r.t[i] < t) ++i; return r.out[i]; }

TunerParams chromatic() { TunerParams p; p.retuneMs = 0.0f; return p; }

void testRobot()
{
    std::printf ("\n[1] Robot mode (retune 0, humanize 0, flex 0)\n");
    TunerParams p = chromatic();
    for (double dt : { 0.004, 0.0107 })
    {
        auto r = run (p, [] (double) { return 57.3; }, 1.0, dt);
        const double dev = maxAbsDev (r, 0.0, 1.0, 57.0);
        auto v = run (p, [] (double t) { return 57.1 + 0.30 * std::sin (2 * kPi * 5.5 * t); }, 2.0, dt);
        const double devV = maxAbsDev (v, 0.0, 2.0, 57.0);
        std::printf ("  dt %.1f ms: steady 57.30 -> max |out - 57| = %.2e st from the first frame; vibrato +-30 c -> max dev %.2e st\n", 1000 * dt, dev, devV);
        check (dev < 1e-5 && devV < 1e-5, "robot mode is perfectly flat on the target from the first frame");
    }
}

void testRetune()
{
    std::printf ("\n[2] Retune speed (step 57.0 -> 57.3 in tune target 57)\n");
    double t63[3];
    int k = 0;
    for (float rt : { 0.0f, 50.0f, 200.0f })
    {
        TunerParams p = chromatic(); p.retuneMs = rt;
        auto r = run (p, [] (double) { return 57.3; }, 1.5);
        double tc = -1;
        for (size_t i = 0; i < r.t.size(); ++i) if (r.out[i] <= 57.3 - 0.63 * 0.3) { tc = r.t[i]; break; }
        t63[k++] = tc;
        std::printf ("  retune %3.0f ms: 63 %% of the correction after %.1f ms, final %.4f\n", rt, 1000 * tc, r.out.back());
    }
    check (t63[0] == 0.0 && std::fabs (t63[1] - 0.050) < 0.008 && std::fabs (t63[2] - 0.200) < 0.01, "retune time constant = retuneMs (0 = instant)");
}

void testAmountTolerance()
{
    std::printf ("\n[3] Amount and tolerance\n");
    TunerParams p = chromatic(); p.amount = 0.5f;
    auto r = run (p, [] (double) { return 57.3; }, 0.5);
    std::printf ("  amount 0.5: 57.30 -> %.4f (expect 57.15)\n", r.out.back());
    check (std::fabs (r.out.back() - 57.15) < 1e-4, "amount scales the correction");
    p.amount = 1.0f; p.toleranceCents = 40.0f;
    auto a = run (p, [] (double) { return 57.3; }, 0.5);
    p.toleranceCents = 20.0f;
    auto b = run (p, [] (double) { return 57.3; }, 0.5);
    std::printf ("  tolerance 40 c: 57.30 -> %.4f (left alone), tolerance 20 c: -> %.4f (corrected)\n", a.out.back(), b.out.back());
    check (std::fabs (a.out.back() - 57.3) < 1e-5 && std::fabs (b.out.back() - 57.0) < 1e-5, "tolerance dead zone around the target");
}

void testHumanize()
{
    std::printf ("\n[4] Humanize\n");
    auto vib = [] (double t) { return 57.25 + 0.40 * std::sin (2 * kPi * 5.5 * t); };
    TunerParams p = chromatic();
    auto r0 = run (p, [] (double t) { return 57.15 + 0.30 * std::sin (2 * kPi * 5.5 * t); }, 3.0);   // stays below 57.5
    p.humanize = 1.0f;
    auto r1 = run (p, vib, 3.0);
    p.humanize = 0.5f;
    auto rh = run (p, vib, 3.0);
    const double a0 = trackSineAmp (asTrack (r0), 1.0, 3.0, 5.5), a1 = trackSineAmp (asTrack (r1), 1.0, 3.0, 5.5), ah = trackSineAmp (asTrack (rh), 1.0, 3.0, 5.5);
    const double c1 = meanOut (r1, 1.0, 3.0), ch = meanOut (rh, 1.0, 3.0);
    std::printf ("  humanize 0 (+-30 c vibrato) -> out vibrato %.1f c; +-40 c vibrato around 57.25: 0.5 -> %.1f c (centre %.4f); 1 -> %.1f c (centre %.4f)\n", a0, ah, ch, a1, c1);
    check (a0 < 3.0, "humanize 0 (robot) removes the vibrato");
    check (a1 > 0.8 * 40.0 && ah > 0.35 * 40.0 && ah < a1, "humanize keeps the vibrato in proportion");
    check (std::fabs (c1 - 57.0) < 0.05 && std::fabs (ch - 57.0) < 0.05, "humanize still lands the note centre on the target (5 c)");

    // short notes still snap, sustained notes get slower: drift of +20 c late in a long note
    auto drift = [] (double t) { return t < 1.5 ? 57.2 : 57.4; };
    TunerParams q = chromatic(); q.retuneMs = 10.0f;
    auto d0 = run (q, drift, 2.5);
    q.humanize = 1.0f;
    auto d1 = run (q, drift, 2.5);
    const double snap0 = at (d0, 0.06), snap1 = at (d1, 0.06);
    const double late0 = at (d0, 1.6), late1 = at (d1, 1.6);
    std::printf ("  note start (60 ms): humanize 0 -> %.4f, 1 -> %.4f;  100 ms after a late +20 c drift: humanize 0 -> %.4f, 1 -> %.4f\n", snap0, snap1, late0, late1);
    check (std::fabs (snap1 - 57.0) < 0.01, "humanize: the start of a note still snaps at retuneMs");
    check (std::fabs (late0 - 57.0) < 0.01 && late1 - 57.0 > 0.10, "humanize: drift late in a sustained note passes (effective retune slower)");
    const double end1 = at (d1, 2.49);
    std::printf ("  ... 1 s after the drift (humanize 1): %.4f\n", end1);
    check (std::fabs (end1 - 57.0) < 0.05, "humanize: the drifted centre is eventually pulled back onto the note");
}

void testGrace()
{
    std::printf ("\n[5] Onset grace (scoop)\n");
    auto scoop = [] (double t) { return t < 0.08 ? 56.5 + 0.5 * t / 0.08 : 57.0 + 0.2; };
    TunerParams p = chromatic(); p.retuneMs = 20.0f;
    auto g0 = run (p, scoop, 0.6);
    p.onsetGraceMs = 80.0f;
    auto g1 = run (p, scoop, 0.6);
    const double e0 = std::fabs (at (g0, 0.04) - 56.75), e1 = std::fabs (at (g1, 0.04) - 56.75);
    std::printf ("  40 ms into a scoop 56.5 -> 57.2: grace 0 out %.3f, grace 80 ms out %.3f (sung 56.75); at 0.5 s: %.4f / %.4f\n",
                 at (g0, 0.04), at (g1, 0.04), at (g0, 0.5), at (g1, 0.5));
    check (e0 > 0.1 && e1 < 1e-4, "onset grace lets the scoop through untouched");
    check (std::fabs (at (g1, 0.5) - 57.0) < 0.01, "after the grace the note is corrected");
}

void testFlex()
{
    std::printf ("\n[6] Flex-Tune\n");
    // smooth -60 c bend (raised cosine down over 50 ms, hold 100 ms, back over 50 ms)
    auto bend = [] (double t)
    {
        double d = 0.0;
        if (t > 0.55 && t < 0.60) d = 0.5 - 0.5 * std::cos (kPi * (t - 0.55) / 0.05);
        else if (t >= 0.60 && t <= 0.75) d = 1.0;
        else if (t > 0.75 && t < 0.80) d = 0.5 + 0.5 * std::cos (kPi * (t - 0.75) / 0.05);
        return 57.0 - 0.6 * d;
    };
    TunerParams p = chromatic(); p.flexTune = 0.5f;
    auto f1 = run (p, bend, 1.2);
    auto s1 = run (p, [] (double) { return 57.15; }, 0.5);
    TunerParams q = chromatic();
    auto f0 = run (q, bend, 1.2);
    const double inBend1 = trackStats (asTrack (f1), 0.62, 0.74).mean, inBend0 = trackStats (asTrack (f0), 0.62, 0.74).mean;
    std::printf ("  flex 0.5: during a -60 c bend out %.3f (sung 56.40); 15 c sharp note -> %.4f. flex 0: bend -> %.3f\n", inBend1, s1.out.back(), inBend0);
    check (std::fabs (inBend1 - 56.4) < 0.02, "flex leaves a 60-cent bend alone");
    check (std::fabs (s1.out.back() - 57.0) < 0.005, "flex corrects a 15-cent-off note");
    check (std::fabs (inBend0 - 56.4) > 0.3, "flex 0 = off: the bend is corrected");
    TunerParams h = chromatic(); h.flexTune = 1.0f;
    auto s2 = run (h, [] (double) { return 57.15; }, 0.5);
    std::printf ("  flex 1.0: 15 c sharp note -> %.4f (only ~8 c zone, partially/not corrected)\n", s2.out.back());
    check (s2.out.back() > 57.05, "flex 1 narrows the correction zone");
}

void testNaturalVibrato()
{
    std::printf ("\n[7] Natural vibrato (humanize 1 so the vibrato survives correction)\n");
    auto vib = [] (double t) { return 57.2 + 0.30 * std::sin (2 * kPi * 5.5 * t); };
    double amp[3]; int k = 0;
    for (float db : { 0.0f, 6.0f, -12.0f })
    {
        TunerParams p = chromatic(); p.humanize = 1.0f; p.naturalVibratoDb = db;
        auto r = run (p, vib, 3.0);
        amp[k++] = trackSineAmp (asTrack (r), 1.0, 3.0, 5.5);
        std::printf ("  %+5.1f dB: output vibrato %.1f c, centre %.4f\n", db, amp[k - 1], meanOut (r, 1.0, 3.0));
    }
    check (std::fabs (amp[1] / amp[0] - 1.995) < 0.15, "+6 dB doubles the vibrato depth");
    check (amp[2] / amp[0] < 0.30, "-12 dB nearly removes it (x0.25)");
    TunerParams p = chromatic(); p.naturalVibratoDb = 6.0f;
    auto r = run (p, vib, 2.0);
    check (maxAbsDev (r, 0.0, 2.0, 57.0) < 1e-4, "natural vibrato does not add vibrato to a robot-flat note");
}

void testDetune()
{
    std::printf ("\n[8] Scale detune\n");
    TunerParams p = chromatic(); p.scaleDetuneCents = 20.0f;
    auto a = run (p, [] (double) { return 57.3; }, 0.3);
    auto b = run (p, [] (double) { return 56.95; }, 0.3);
    std::printf ("  detune +20 c: 57.30 -> %.4f, 56.95 -> %.4f (expect 57.20)\n", a.out.back(), b.out.back());
    check (std::fabs (a.out.back() - 57.2) < 1e-4 && std::fabs (b.out.back() - 57.2) < 1e-4, "detune +20 c shifts the landing pitch by 20 c");
}

void testCreatedVibrato()
{
    std::printf ("\n[9] Created vibrato\n");
    TunerParams p = chromatic();
    p.vibratoShape = 1; p.vibratoRateHz = 5.0f; p.vibratoDepthCents = 50.0f; p.vibratoDelayMs = 300.0f; p.vibratoOnsetMs = 200.0f;
    auto r = run (p, [] (double) { return 57.0; }, 2.5);
    const double before = maxAbsDev (r, 0.0, 0.29, 57.0);
    const double amp = trackSineAmp (asTrack (r), 0.6, 2.5, 5.0), rate = trackRate (asTrack (r), 0.6, 2.5);
    const double ramp = maxAbsDev (r, 0.30, 0.40, 57.0);
    std::printf ("  sine 5 Hz 50 c, delay 300 ms, onset 200 ms: before delay max dev %.4f st; during ramp (0.3..0.4 s) %.3f st; steady depth %.1f c at %.2f Hz, centre %.4f\n",
                 before, ramp, amp, rate, meanOut (r, 0.6, 2.4));
    check (before < 1e-4, "no vibrato before the delay");
    check (ramp > 0.05 && ramp < 0.30, "vibrato fades in over the onset time");
    check (std::fabs (amp - 50.0) < 2.0 && std::fabs (rate - 5.0) < 0.05, "created vibrato has the requested depth and rate");
    check (std::fabs (meanOut (r, 0.6, 2.4) - 57.0) < 0.01, "created vibrato is centred on the target");

    // shapes
    auto frac = [] (const Run& x, double thr) { int n = 0, c = 0; for (size_t i = 0; i < x.t.size(); ++i) if (x.t[i] > 0.6) { ++n; if (std::fabs (x.out[i] - 57.0) > thr) ++c; } return (double) c / n; };
    p.vibratoShape = 2;
    auto sq = run (p, [] (double) { return 57.0; }, 2.5);
    p.vibratoShape = 3;
    auto sw = run (p, [] (double) { return 57.0; }, 2.5);
    // saw: rising most of the cycle -> positive slope samples dominate
    int up = 0, down = 0; for (size_t i = 1; i < sw.t.size(); ++i) if (sw.t[i] > 0.6) { if (sw.out[i] > sw.out[i - 1]) ++up; else if (sw.out[i] < sw.out[i - 1]) ++down; }
    std::printf ("  time above 90 %% of depth: sine %.2f, square %.2f;  saw rising/falling samples %d/%d\n", frac (r, 0.45), frac (sq, 0.45), up, down);
    check (frac (sq, 0.45) > 0.6 && frac (r, 0.45) < 0.35, "square shape is flat-topped (softened)");
    check (up > 3 * down, "sawtooth shape rises slowly and falls quickly");

    // variation
    p.vibratoShape = 1; p.vibratoVariation = 1.0f;
    auto v1 = run (p, [] (double) { return 57.0; }, 4.0);
    auto v2 = run (p, [] (double) { return 57.0; }, 4.0);
    double amin = 1e9, amax = 0; for (double t0 = 0.6; t0 + 0.4 < 4.0; t0 += 0.4) { const double a = maxAbsDev (v1, t0, t0 + 0.4, 57.0); amin = std::min (amin, a); amax = std::max (amax, a); }
    bool same = v1.out == v2.out;
    std::printf ("  variation 1: peak depth per 0.4 s ranges %.1f..%.1f c (fixed: 50), deterministic %d\n", 100 * amin, 100 * amax, (int) same);
    check (amax - amin > 0.10 && same, "variation drifts the depth/rate, deterministically");
    double cMin = 1e9, cMax = 0; for (double t0 = 0.6; t0 + 0.4 < 2.5; t0 += 0.4) { const double a = maxAbsDev (r, t0, t0 + 0.4, 57.0); cMin = std::min (cMin, a); cMax = std::max (cMax, a); }
    check (cMax - cMin < 0.01, "variation 0: constant depth");

    // tremolo
    TunerParams q = chromatic();
    q.vibratoShape = 1; q.vibratoRateHz = 5.0f; q.vibratoDepthCents = 30.0f; q.vibratoDelayMs = 0.0f; q.vibratoOnsetMs = 0.0f; q.vibratoAmpPercent = 50.0f;
    auto tr = run (q, [] (double) { return 57.0; }, 2.0);
    double gmin = 1e9, gmax = 0, cov = 0; for (size_t i = 0; i < tr.t.size(); ++i) if (tr.t[i] > 0.3) { gmin = std::min (gmin, tr.gain[i]); gmax = std::max (gmax, tr.gain[i]); cov += (tr.gain[i] - 0.75) * (tr.out[i] - 57.0); }
    std::printf ("  amplitude 50 %%: gain %.3f..%.3f, in phase with the pitch vibrato: %d\n", gmin, gmax, (int) (cov > 0));
    check (std::fabs (gmin - 0.5) < 0.01 && std::fabs (gmax - 1.0) < 0.01 && cov > 0, "tremolo depth = amplitude %, synced to the vibrato, never above unity");
    q.vibratoAmpPercent = 0.0f;
    auto tr0 = run (q, [] (double) { return 57.0; }, 1.0);
    double g0 = 0; for (double g : tr0.gain) g0 = std::max (g0, std::fabs (g - 1.0));
    check (g0 == 0.0, "amplitude 0: no tremolo");
}

void testManualAndBypass()
{
    std::printf ("\n[10] Manual override and bypassed notes\n");
    TunerParams p = chromatic(); p.manualRetuneMs = 0.0f; p.humanize = 1.0f; p.flexTune = 1.0f; p.amount = 0.0f;
    p.vibratoShape = 1; p.vibratoDepthCents = 50.0f; p.vibratoDelayMs = 0.0f; p.vibratoOnsetMs = 0.0f; p.vibratoAmpPercent = 50.0f; p.naturalVibratoDb = 12.0f;
    auto r = run (p, [] (double t) { return 57.3 + 0.2 * std::sin (2 * kPi * 5.5 * t); }, 1.0, 0.004,
                  [] (double, float& m) { m = 60.0f; return true; });
    double gmin = 1; for (double g : r.gain) gmin = std::min (gmin, g);
    std::printf ("  override -> 60 (amount 0, humanize 1, flex 1, vibrato/tremolo on): max |out - 60| %.2e, min gain %.3f\n", maxAbsDev (r, 0.0, 1.0, 60.0), gmin);
    check (maxAbsDev (r, 0.0, 1.0, 60.0) < 1e-4 && gmin == 1.0, "manual target wins; amount/humanize/flex/vibrato/tremolo do not apply");
    p.transposeSemis = 5.0f;
    p.manualRetuneMs = 50.0f;
    auto s = run (p, [] (double) { return 57.0; }, 1.0, 0.004, [] (double, float& m) { m = 60.0f; return true; });
    std::printf ("  manualRetuneMs 50: after 50 ms %.3f (63 %% = 58.9), final %.4f\n", at (s, 0.05), s.out.back());
    check (std::fabs (at (s, 0.05) - 58.9) < 0.15 && std::fabs (s.out.back() - 60.0) < 1e-3, "manual target is smoothed with manualRetuneMs");

    TunerParams b = chromatic();
    b.pitchClassMask[9] = false;     // A removed from the scale ...
    b.pitchClassBypass[9] = true;    // ... and bypassed
    auto x = run (b, [] (double) { return 57.3; }, 0.3);
    auto y = run (b, [] (double) { return 57.62; }, 0.3);
    b.pitchClassBypass[9] = false;   // A removed ("Remove"): retuned to the nearest allowed note
    auto z = run (b, [] (double) { return 57.3; }, 0.3);
    std::printf ("  A bypassed: 57.30 -> %.4f, 57.62 -> %.4f (nearest is Bb, allowed);  A removed: 57.30 -> %.4f\n", x.out.back(), y.out.back(), z.out.back());
    check (std::fabs (x.out.back() - 57.3) < 1e-5, "a bypassed note passes uncorrected");
    check (std::fabs (y.out.back() - 58.0) < 1e-5 && std::fabs (z.out.back() - 57.0) > 0.2, "non-bypassed notes are still corrected / removed notes retuned");
}

void testNoteTracking()
{
    std::printf ("\n[11] Note tracking: legato note change and unvoiced gaps restart the note\n");
    TunerParams p = chromatic(); p.vibratoShape = 1; p.vibratoDepthCents = 40.0f; p.vibratoDelayMs = 300.0f; p.vibratoOnsetMs = 0.0f; p.vibratoRateHz = 5.0f;
    auto r = run (p, [] (double t) { return t < 1.0 ? 57.2 : (t < 1.05 ? NAN : 60.1); }, 2.0);
    const double after = maxAbsDev (r, 1.06, 1.29, 60.0), later = maxAbsDev (r, 1.4, 1.9, 60.0);
    std::printf ("  after an unvoiced gap: vibrato dev in the first 240 ms %.4f st, after the delay %.3f st\n", after, later);
    check (after < 1e-4 && later > 0.3, "created-vibrato delay restarts at each note");
    auto l = run (p, [] (double t) { return t < 1.0 ? 57.2 : 59.1; }, 2.0);
    const double la = maxAbsDev (l, 1.01, 1.29, 59.0), lb = maxAbsDev (l, 1.4, 1.9, 59.0);
    std::printf ("  legato jump 57.2 -> 59.1: dev in the first 280 ms %.4f st, after the delay %.3f st\n", la, lb);
    check (la < 1e-4 && lb > 0.3, "a legato note change starts a new note");
}

// Number of target-note changes in a robot-mode run (output rounded to the nearest semitone).
int noteChanges (const Run& r, double t0, double t1)
{
    int c = 0; long last = -1000;
    for (size_t i = 0; i < r.t.size(); ++i)
    {
        if (r.t[i] < t0 || r.t[i] > t1 || ! std::isfinite (r.out[i])) continue;
        const long n = std::lround (r.out[i]);
        if (last != -1000 && n != last) ++c;
        last = n;
    }
    return c;
}

void testStabilizer()
{
    std::printf ("\n[12] Note Stabilizer (stabilizerMs)\n");
    TunerParams p = chromatic();
    // a long note sung right between C and C# (60.48) with a 6 Hz +-25 c wobble
    auto wob = [] (double t) { return 60.48 + 0.25 * std::sin (2 * kPi * 6.0 * t); };
    auto r0 = run (p, wob, 3.0);
    p.stabilizerMs = 20.0f;
    auto r20 = run (p, wob, 3.0);
    p.stabilizerMs = 100.0f;
    auto r100 = run (p, wob, 3.0);
    const int c0 = noteChanges (r0, 0.1, 3.0), c20 = noteChanges (r20, 0.1, 3.0), c100 = noteChanges (r100, 0.1, 3.0);
    std::printf ("  wobbling note (83 ms half-period): target changes off %d, 20 ms %d, 100 ms %d\n", c0, c20, c100);
    check (c0 >= 10, "without the stabilizer the target flips with the wobble");
    check (c100 == 0, "Stabilizer 100 ms: wobbles shorter than the window never move the target (the note sits still)");
    check (c20 > c0 / 2, "Stabilizer 20 ms (shorter than the wobble) still follows it: the window sets what is ignored");
    // a real (legato, glided) note change is still taken, after the window
    auto glide = [] (double t) { return t < 1.0 ? 60.2 : (t < 1.06 ? 60.2 + (t - 1.0) / 0.06 * 1.6 : 61.8); };
    p.stabilizerMs = 100.0f;
    auto g = run (p, glide, 2.0);
    double when = -1;
    for (size_t i = 0; i < g.t.size(); ++i) if (g.t[i] > 1.0 && std::fabs (g.out[i] - 62.0) < 1e-3) { when = g.t[i]; break; }
    const double dev = maxAbsDev (g, 1.3, 2.0, 62.0);
    std::printf ("  glide 60.2 -> 61.8 at 1.00-1.06 s: target reaches D at %.3f s, then max dev %.4f\n", when, dev);
    check (when > 1.0 && when < 1.3 && dev < 1e-4, "a held new note is taken after the window (plus glide and averaging: < 240 ms)");
    p.stabilizerMs = 0.0f;
    auto g0 = run (p, glide, 2.0);
    double when0 = -1;
    for (size_t i = 0; i < g0.t.size(); ++i) if (g0.t[i] > 1.0 && std::fabs (g0.out[i] - 62.0) < 1e-3) { when0 = g0.t[i]; break; }
    std::printf ("  same glide without the stabilizer: D at %.3f s\n", when0);
    check (when0 > 1.0 && when0 < when, "the stabilizer delays a note change (it is what holds the target)");
}

} // namespace

int main()
{
    std::printf ("VoiceCorrector unit tests\n");
    testRobot();
    testRetune();
    testAmountTolerance();
    testHumanize();
    testGrace();
    testFlex();
    testNaturalVibrato();
    testDetune();
    testCreatedVibrato();
    testManualAndBypass();
    testNoteTracking();
    testStabilizer();
    return finish ("test_corrector");
}
