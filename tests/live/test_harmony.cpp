// HarmonyEngine (C1-C4): harmony voices from scale intervals and from MIDI notes, chord-aware
// intervals, doubles, stereo spread, tightness and stack humanize. Every voice's pitch is measured
// on the output (DTFT peak search / YIN pitch track); every control must change the output.
#include "../../src/live/HarmonyEngine.h"
#include "../correction/audio_util.h"

using namespace tu;
using polytune::HarmonyEngine;
using polytune::HarmonyParams;

namespace {

const double fs = 48000.0;

struct Out { std::vector<float> l, r; };

// Runs the engine (lead latency = 22 ms) and returns the bus aligned with the input.
Out run (const std::vector<float>& x, const HarmonyParams& p, int block = 256,
         const std::function<void (HarmonyParams&, double)>& automate = nullptr)
{
    HarmonyEngine e;
    e.prepare (fs, 512, 8192);
    e.setLeadLatency (1056);
    const int lat = e.latencySamples();
    std::vector<float> in (x); in.resize (x.size() + (size_t) lat, 0.0f);
    Out o; o.l.assign (in.size(), 0.0f); o.r.assign (in.size(), 0.0f);
    HarmonyParams q = p;
    for (size_t pos = 0; pos < in.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, in.size() - pos);
        if (automate) automate (q, (double) pos / fs);
        e.process (in.data() + pos, o.l.data() + pos, o.r.data() + pos, n, q);
    }
    o.l.erase (o.l.begin(), o.l.begin() + lat); o.l.resize (x.size());
    o.r.erase (o.r.begin(), o.r.begin() + lat); o.r.resize (x.size());
    return o;
}

std::vector<float> mono (const Out& o) { std::vector<float> m (o.l.size()); for (size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (o.l[i] + o.r[i]); return m; }

std::array<bool, 12> major (int key)
{
    std::array<bool, 12> m {};
    for (int s : { 0, 2, 4, 5, 7, 9, 11 }) m[(size_t) ((key + s) % 12)] = true;
    return m;
}

std::vector<float> lead (double midi, double sec = 1.5, double vib = 0.0)
{
    auto v = vowel (fs, sec, [midi, vib] (double t) { return midi + vib * std::sin (2 * kPi * 5.0 * t); });
    normalisePeak (v, 0.5);
    return v;
}

// Pitch (MIDI) of the strongest fundamental within +-80 c of `nominal`.
double pitchNear (const std::vector<float>& y, double nominal, double t0 = 0.5, double t1 = 1.3)
{
    return hzMidi (measureFreq (y, fs, t0, t1, midiHz (nominal), 80.0));
}

// Level (dB re. full scale RMS) of a component near `nominal` (+-40 c, DTFT power at the peak).
double levelNear (const std::vector<float>& y, double nominal, double t0 = 0.5, double t1 = 1.3)
{
    const double f = measureFreq (y, fs, t0, t1, midiHz (nominal), 40.0);
    const size_t a = (size_t) (t0 * fs), b = (size_t) (t1 * fs);
    double re = 0, im = 0, ws = 0;
    for (size_t i = a; i < b; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos (2 * kPi * (double) (i - a) / (double) (b - a - 1));
        re += w * y[i] * std::cos (2 * kPi * f * (double) i / fs); im += w * y[i] * std::sin (2 * kPi * f * (double) i / fs); ws += w;
    }
    return dB (2.0 * std::sqrt (re * re + im * im) / ws);
}

double sideMidDb (const Out& o, double t0, double t1)
{
    double s = 0, m = 0;
    for (size_t i = (size_t) (t0 * fs); i < (size_t) (t1 * fs); ++i)
    { const double mm = 0.5 * (o.l[i] + o.r[i]), ss = 0.5 * (o.l[i] - o.r[i]); s += ss * ss; m += mm * mm; }
    return 10.0 * std::log10 (std::max (s, 1e-30) / std::max (m, 1e-30));
}

void testIntervalTable()
{
    std::printf ("\n[1] interval maths (C major, lead A3 = 57)\n");
    const auto cmaj = major (0);
    const std::array<bool, 12> none {};
    struct C { const char* iv; int want; } cases[] { { "+3rd", 60 }, { "+5th", 64 }, { "-3rd", 53 }, { "+Oct", 69 }, { "-Oct", 45 },
                                                     { "+2nd", 59 }, { "+4th", 62 }, { "+6th", 65 }, { "-4th", 52 }, { "-6th", 48 }, { "+2 Oct", 81 } };
    int ok = 0, n = 0;
    for (auto& c : cases)
    {
        int idx = -1;
        for (int i = 0; i < (int) HarmonyEngine::intervals().size(); ++i) if (std::string (HarmonyEngine::intervals()[(size_t) i].name) == c.iv) idx = i;
        const int got = HarmonyEngine::intervalNote (57, idx, cmaj, none);
        std::printf ("  %-6s -> %d (want %d)\n", c.iv, got, c.want);
        ++n; if (got == c.want) ++ok;
    }
    check (ok == n, "diatonic intervals follow the key (thirds are 3 or 4 semitones as the key needs)");
    // E4 lead in C major: +3rd = G (minor third), in E major = G# (major third)
    check (HarmonyEngine::intervalNote (64, 9, major (0), none) == 67 && HarmonyEngine::intervalNote (64, 9, major (4), none) == 68,
           "+3rd above E is G in C major and G# in E major");
    // chord-aware: D minor chord held (D F A), A3 lead, +3rd (C4) snaps to the nearest chord tone above: D4
    std::array<bool, 12> dm {}; dm[2] = dm[5] = dm[9] = true;
    const int cs = HarmonyEngine::intervalNote (57, 9, cmaj, dm), cs2 = HarmonyEngine::intervalNote (57, 6, cmaj, dm);
    std::printf ("  chord D-F-A held: +3rd above A3 -> %d (want 62), -3rd -> %d (want 53)\n", cs, cs2);
    check (cs == 62 && cs2 == 53, "chord-aware: intervals snap to held chord tones on the same side of the lead");
    // pentatonic (5 notes): nominal interval snapped into the key
    std::array<bool, 12> pent {}; for (int s : { 0, 2, 4, 7, 9 }) pent[(size_t) s] = true;
    const int pt = HarmonyEngine::intervalNote (57, 9, pent, none);
    std::printf ("  C major pentatonic: +3rd above A3 -> %d\n", pt);
    check (pent[(size_t) (pt % 12)] && pt > 57 && pt <= 62, "non-heptatonic keys: the interval lands on a key note");
}

void testScaleVoices()
{
    std::printf ("\n[2] scale-interval voices on the audio (lead A3 + 20 c, C major)\n");
    const auto x = lead (57.2);
    HarmonyParams p; p.scaleMask = major (0);
    const int iv[4] = { 9, 11, 6, 14 };          // +3rd, +5th, -3rd, +Oct
    const double want[4] = { 60, 64, 53, 69 };
    for (int k = 0; k < 4; ++k)
    {
        HarmonyParams q = p; q.interval[(size_t) k] = iv[k]; q.pan[(size_t) k] = 0.0f;
        const auto y = mono (run (x, q));
        const double m = pitchNear (y, want[k]);
        std::printf ("  voice %d %-5s -> %.3f (want %.0f), bus RMS %.3f\n", k + 1, HarmonyEngine::intervals()[(size_t) iv[k]].name, m, want[k], rms (y));
        check (std::fabs (m - want[k]) < 0.05, std::string ("voice ") + std::to_string (k + 1) + " sounds at its in-tune scale note");
    }
    // all four together: each fundamental present, nothing at the lead's own pitch
    HarmonyParams q = p;
    for (int k = 0; k < 4; ++k) q.interval[(size_t) k] = iv[k];
    const auto y = mono (run (x, q));
    double worst = 0;
    for (int k = 0; k < 4; ++k) worst = std::max (worst, std::fabs (pitchNear (y, want[k]) - want[k]));
    const double lv = levelNear (y, 60.0), lLead = levelNear (y, 57.2);
    std::printf ("  four voices at once: worst pitch error %.1f c; level at C4 %.1f dB, at the lead pitch %.1f dB\n", 100 * worst, lv, lLead);
    check (worst < 0.05 && lLead < lv - 20.0, "four harmony voices at once, each at its pitch; the bus holds no copy of the lead");
    // per-voice level and pan
    HarmonyParams a = p; a.interval[0] = 9; a.pan[0] = -1.0f;
    const Out oa = run (x, a);
    const double rL = rms (oa.l, (size_t) (0.4 * fs), (size_t) (1.3 * fs)), rR = rms (oa.r, (size_t) (0.4 * fs), (size_t) (1.3 * fs));
    a.levelDb[0] = -12.0f;
    const Out ob = run (x, a);
    const double rL2 = rms (ob.l, (size_t) (0.4 * fs), (size_t) (1.3 * fs));
    std::printf ("  voice pan -1: L %.4f R %.2e; level -12 dB: %.2f dB\n", rL, rR, dB (rL2 / rL));
    check (rR < 1e-6 * rL && std::fabs (dB (rL2 / rL) + 12.0) < 0.1, "per-voice pan and level");
    // vibrato carried over, harmony stays centred on its note
    const auto xv = lead (57.2, 2.0, 0.3);
    HarmonyParams v = p; v.interval[0] = 9;
    const auto yv = mono (run (xv, v));
    const auto tr = pitchTrack (yv, fs, 0.005, 0.04, 150, 600);
    const Stats st = trackStats (tr, 0.4, 1.8);
    const double vibAmp = trackSineAmp (tr, 0.4, 1.8, 5.0);
    std::printf ("  lead with +-30 c vibrato: harmony mean %.3f, vibrato %.1f c\n", st.mean, vibAmp);
    check (std::fabs (st.mean - 60.0) < 0.05 && vibAmp > 20.0 && vibAmp < 40.0, "harmony is in tune and keeps the singer's vibrato");
}

void testMidiVoices()
{
    std::printf ("\n[3] MIDI-note voices (source MIDI)\n");
    const auto x = lead (57.2, 2.5);
    HarmonyParams p; p.source = 1; p.scaleMask = major (0);
    // E4 (64) held 0.5 .. 1.6 s, plus B3 (59) 0.9 .. 1.6 s
    auto aut = [] (HarmonyParams& q, double t)
    {
        q.midiHeld.fill (false);
        if (t >= 0.5 && t < 1.6) q.midiHeld[64] = true;
        if (t >= 0.9 && t < 1.6) q.midiHeld[59] = true;
    };
    const auto y = mono (run (x, p, 256, aut));
    const double before = rms (y, (size_t) (0.1 * fs), (size_t) (0.45 * fs)), during = rms (y, (size_t) (0.6 * fs), (size_t) (0.85 * fs));
    const double after = rms (y, (size_t) (1.9 * fs), (size_t) (2.3 * fs));
    const double e4 = pitchNear (y, 64.0, 0.6, 0.88), e4b = pitchNear (y, 64.0, 1.0, 1.55), b3 = pitchNear (y, 59.0, 1.0, 1.55);
    std::printf ("  RMS before note-on %.2e, while held %.3f, after note-off %.2e; E4 voice %.3f / %.3f, B3 voice %.3f\n", before, during, after, e4, e4b, b3);
    check (before < 1e-5 && during > 0.02 && after < 1e-5, "a MIDI note-on starts a harmony voice and note-off ends it");
    check (std::fabs (e4 - 64.0) < 0.05 && std::fabs (e4b - 64.0) < 0.05 && std::fabs (b3 - 59.0) < 0.05, "each held MIDI note is a voice at exactly that pitch");
    // the scale source ignores held notes as voices
    HarmonyParams s = p; s.source = 0;
    const auto ys = mono (run (x, s, 256, aut));
    check (rms (ys) < 1e-6, "with source = scale intervals (all off), held MIDI notes make no voices");
}

void testDoubles()
{
    std::printf ("\n[4] doubles: count, spread, tightness, level\n");
    const auto x = lead (57.0, 2.0);
    HarmonyParams p; p.scaleMask = major (0); p.doubleSpread = 1.0f; p.doubleTightness = 0.5f;
    double prev = -200;
    bool grows = true;
    for (int c : { 0, 1, 2, 4, 8 })
    {
        p.doubles = c;
        const Out o = run (x, p);
        const double r = dB (std::hypot (rms (o.l, (size_t) (0.4 * fs), (size_t) (1.8 * fs)), rms (o.r, (size_t) (0.4 * fs), (size_t) (1.8 * fs))) + 1e-12);
        std::printf ("  %d doubles: bus %.1f dB re. FS, side/mid %.1f dB\n", c, r, c ? sideMidDb (o, 0.4, 1.8) : -999.0);
        if (c == 0) check (r < -200 + 1, "0 doubles: silent bus");
        else { grows = grows && r > prev + 1.0; }
        prev = r;
    }
    check (grows, "more doubles = more double voices in the output (level grows with the count)");
    p.doubles = 4;
    p.doubleSpread = 0.0f;
    const double w0 = sideMidDb (run (x, p), 0.4, 1.8);
    p.doubleSpread = 1.0f;
    const double w1 = sideMidDb (run (x, p), 0.4, 1.8);
    std::printf ("  spread 0: side/mid %.1f dB, spread 100 %%: %.1f dB\n", w0, w1);
    check (w0 < -100.0 && w1 > -12.0, "Double Spread sets the stereo width (0 = mono centre)");
    // every double sits near the lead pitch; tightness sets how far they wander in pitch and time
    double devTight = 0, devLoose = 0, delTight = 0, delLoose = 0;
    for (float tight : { 1.0f, 0.0f })
    {
        p.doubleTightness = tight;
        for (int v = 0; v < 4; ++v)
        {
            HarmonyParams q = p; q.soloVoice = HarmonyEngine::kHarm + v;
            const auto y = mono (run (x, q));
            const double m = pitchNear (y, 57.0, 0.4, 1.8);
            // delay against the input: onset (first sample above 30 % of the peak) of the double vs the lead
            size_t oi = 0, oo = 0;
            while (oi < x.size() && std::fabs (x[oi]) < 0.3 * peakAbs (x)) ++oi;
            while (oo < y.size() && std::fabs (y[oo]) < 0.3 * peakAbs (y)) ++oo;
            const double best = (double) oo - (double) oi;
            const double dms = 1000.0 * best / fs;
            std::printf ("  tightness %3.0f %% double %d: %.3f (%+.1f c), delay %.1f ms\n", 100 * tight, v + 1, m, 100 * (m - 57.0), dms);
            (tight > 0.5f ? devTight : devLoose) += std::fabs (m - 57.0) / 4;
            (tight > 0.5f ? delTight : delLoose) += dms / 4;
            check (std::fabs (m - 57.0) < 0.25, "each double stays within 25 cents of the lead");
        }
    }
    std::printf ("  mean |detune| tight %.1f c / loose %.1f c; mean delay tight %.1f ms / loose %.1f ms\n", 100 * devTight, 100 * devLoose, delTight, delLoose);
    check (devLoose > devTight * 1.5 && delLoose > delTight + 5.0, "Double Tightness: loose doubles wander more in pitch and timing");
    p.doubleTightness = 0.5f;
    const double r0 = rms (mono (run (x, p)), (size_t) (0.4 * fs), (size_t) (1.8 * fs));
    p.doubleLevelDb = -18.0f;
    const double r1 = rms (mono (run (x, p)), (size_t) (0.4 * fs), (size_t) (1.8 * fs));
    std::printf ("  Double Level -6 -> -18 dB: %.2f dB\n", dB (r1 / r0));
    check (std::fabs (dB (r1 / r0) + 12.0) < 0.2, "Double Level sets the doubles' level");
}

void testHumanize()
{
    std::printf ("\n[5] stack humanize: per-voice drift, timing and formant\n");
    const auto x = lead (57.0, 3.0);
    HarmonyParams p; p.scaleMask = major (0); p.interval[0] = 9; p.interval[1] = 11; p.pan[0] = p.pan[1] = 0.0f;
    double sd[2][2] {};
    for (int h = 0; h < 2; ++h)
    {
        p.humanize = h ? 1.0f : 0.0f;
        for (int v = 0; v < 2; ++v)
        {
            HarmonyParams q = p; q.soloVoice = v;
            const auto y = mono (run (x, q));
            const Stats st = trackStats (pitchTrack (y, fs, 0.01, 0.04, 150, 700), 0.4, 2.8);
            sd[h][v] = 100 * st.sd;
        }
    }
    std::printf ("  pitch wander (sd): humanize 0: %.2f / %.2f c, humanize 100 %%: %.2f / %.2f c\n", sd[0][0], sd[0][1], sd[1][0], sd[1][1]);
    check (sd[0][0] < 1.0 && sd[0][1] < 1.0, "humanize 0: harmony voices are steady");
    check (sd[1][0] > 2.0 && sd[1][1] > 2.0, "Stack Humanize gives every voice its own slow pitch drift");
    // the drifts are independent per voice: correlation of the two voices' pitch tracks
    p.humanize = 1.0f;
    HarmonyParams q0 = p; q0.soloVoice = 0; HarmonyParams q1 = p; q1.soloVoice = 1;
    const auto t0 = pitchTrack (mono (run (x, q0)), fs, 0.01, 0.04, 150, 700), t1 = pitchTrack (mono (run (x, q1)), fs, 0.01, 0.04, 150, 700);
    double sa = 0, sb = 0, sab = 0, saa = 0, sbb = 0; int n = 0;
    for (size_t i = 0; i < t0.t.size() && i < t1.t.size(); ++i)
    {
        if (t0.t[i] < 0.4 || t0.t[i] > 2.8 || ! std::isfinite (t0.m[i]) || ! std::isfinite (t1.m[i])) continue;
        sa += t0.m[i]; sb += t1.m[i]; sab += t0.m[i] * t1.m[i]; saa += t0.m[i] * t0.m[i]; sbb += t1.m[i] * t1.m[i]; ++n;
    }
    const double cor = (sab - sa * sb / n) / std::sqrt ((saa - sa * sa / n) * (sbb - sb * sb / n));
    std::printf ("  correlation of the two voices' drifts: %.2f\n", cor);
    check (std::fabs (cor) < 0.6, "each voice drifts on its own (independent drifts)");
    // timing: humanize delays the voice onset
    auto onset = [&] (float hum)
    {
        HarmonyParams q = p; q.humanize = hum; q.soloVoice = 0;
        const auto y = mono (run (x, q));
        const double thr = 0.3 * peakAbs (y);
        for (size_t i = 0; i < y.size(); ++i) if (std::fabs (y[i]) > thr) return 1000.0 * (double) i / fs;
        return -1.0;
    };
    const double on0 = onset (0.0f), on1 = onset (1.0f);
    std::printf ("  voice 1 onset: humanize 0 %.1f ms, 100 %% %.1f ms\n", on0, on1);
    check (on1 > on0 + 2.0, "Stack Humanize adds a per-voice timing offset");
    // formant: spectral centroid of the voice moves with humanize (the voice's own formant offset)
    auto centroid = [&] (float hum)
    {
        HarmonyParams q = p; q.humanize = hum; q.soloVoice = 0;
        const auto y = mono (run (x, q));
        double num = 0, den = 0;
        for (double f = 500; f < 4000; f += 25)
        {
            double re = 0, im = 0;
            for (size_t i = (size_t) (0.5 * fs); i < (size_t) (0.8 * fs); i += 2)
            { re += y[i] * std::cos (2 * kPi * f * (double) i / fs); im += y[i] * std::sin (2 * kPi * f * (double) i / fs); }
            const double pw = re * re + im * im;
            num += f * pw; den += pw;
        }
        return num / den;
    };
    const double c0 = centroid (0.0f), c1 = centroid (1.0f);
    std::printf ("  voice 1 spectral centroid: humanize 0 %.0f Hz, 100 %% %.0f Hz\n", c0, c1);
    check (std::fabs (c1 - c0) > 15.0, "Stack Humanize varies each voice's formants");
}

void testRealtime()
{
    std::printf ("\n[6] block-size independence and latency alignment\n");
    const auto x = lead (57.2);
    HarmonyParams p; p.scaleMask = major (0); p.interval[0] = 9; p.doubles = 3;
    const auto a = run (x, p, 64), b = run (x, p, 517);
    double m = 0; for (size_t i = 0; i < a.l.size(); ++i) m = std::max (m, (double) std::fabs (a.l[i] - b.l[i]));
    std::printf ("  block 64 vs 517: max diff %.2e\n", m);
    check (m < 1e-5, "output does not depend on the host block size");
    for (int lat : { 288, 2047, 4095 })
    {
        HarmonyEngine e; e.prepare (fs, 512, 8192); e.setLeadLatency (lat);
        check (e.latencySamples() == lat, "bus latency follows the lead latency (" + std::to_string (lat) + ")");
    }
    // the octave voice lines up with the input in time (onset delay ~0 after alignment)
    HarmonyParams q; q.scaleMask = major (0); q.interval[0] = 14;
    std::vector<float> xs ((size_t) (0.2 * fs), 0.0f);   // 200 ms of silence first (detector history)
    xs.insert (xs.end(), x.begin(), x.end());
    for (int lat : { 288, 1056, 4095 })
    {
        HarmonyEngine e; e.prepare (fs, 512, 8192); e.setLeadLatency (lat);
        const auto& x = xs;
        std::vector<float> in (x); in.resize (x.size() + (size_t) lat, 0.0f);
        std::vector<float> l (in.size()), r (in.size());
        for (size_t pos = 0; pos < in.size(); pos += 256) e.process (in.data() + pos, l.data() + pos, r.data() + pos, (int) std::min<size_t> (256, in.size() - pos), q);
        const double thrIn = 0.3 * peakAbs (x);
        size_t oi = 0; while (oi < x.size() && std::fabs (x[oi]) < thrIn) ++oi;
        const double thrOut = 0.3 * peakAbs (l);
        size_t oo = 0; while (oo < l.size() && std::fabs (l[oo]) < thrOut) ++oo;
        const double d = 1000.0 * ((double) oo - (double) oi - lat) / fs;
        std::printf ("  lead latency %d: harmony onset %+.1f ms from the lead\n", lat, d);
        check (d > -3.0 && d < 15.0, "harmony bus is aligned with the lead (onset within the voicing detection time)");
    }
}

} // namespace

int main()
{
    testIntervalTable();
    testScaleVoices();
    testMidiVoices();
    testDoubles();
    testHumanize();
    testRealtime();
    return finish ("test_harmony");
}
