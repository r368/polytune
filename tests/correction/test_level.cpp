// Level / distortion tests for both engines (MonoTuner, PolyTuner).
// Loud material (0 / -1 dBFS sine, sung vowel with vibrato, 3-note chord at ~0 dBFS, plucked string)
// through every engine at shifts 0, +-3, +-7 semitones, formants preserved / not preserved /
// formant shift +-5. Asserts: bounded peak (no build-up), level independence (gain at 0 dBFS ==
// gain at -30 dBFS), no extra distortion at high level, no DC offset, low THD+N on steady tones.
#include "../../src/dsp/MonoTuner.h"
#include "../../src/dsp/PolyTuner.h"
#include "audio_util.h"

#include <memory>

using namespace polytune;
using namespace tu;

namespace {

struct Sig { const char* name; std::vector<float> x; bool steady; std::vector<double> f0In; };

std::vector<Sig> makeSignals (double fs)
{
    const double sec = 1.5;
    std::vector<Sig> s;
    s.push_back ({ "sine 0 dBFS", sine (fs, sec, midiHz (57.3), 1.0), true, { midiHz (57.3) } });
    s.push_back ({ "sine -1 dBFS", sine (fs, sec, midiHz (57.3), std::pow (10.0, -1.0 / 20.0)), true, { midiHz (57.3) } });
    { auto v = vowel (fs, sec, [] (double t) { return 57.3 + 0.4 * std::sin (2 * kPi * 5.5 * t); }); normalisePeak (v, 1.0);
      s.push_back ({ "vowel+vibrato 0 dBFS", v, false, {} }); }
    { auto a = harmonic (fs, sec, [] (double) { return 48.4; }, 10, 1), b = harmonic (fs, sec, [] (double) { return 51.65; }, 10, 2),
           c = harmonic (fs, sec, [] (double) { return 55.25; }, 10, 3);
      for (size_t i = 0; i < a.size(); ++i) a[i] += 0.9f * b[i] + 0.8f * c[i];
      normalisePeak (a, 0.98);
      s.push_back ({ "chord C3E3G3 peak -0.2 dBFS", a, false, {} }); }
    { auto p = pluck (fs, sec, midiHz (45.3)); normalisePeak (p, 1.0); s.push_back ({ "pluck 0 dBFS", p, false, {} }); }
    { auto h = harmonic (fs, sec, [] (double) { return 52.3; }, 12, 1); normalisePeak (h, 1.0);
      s.push_back ({ "harmonic E3 0 dBFS", h, true, { midiHz (52.3) } }); }
    return s;
}

struct Result { double worstPeakOverLimit = -100, worstPeakDb = -100, worstGainDiff = 0, worstThdDelta = -100, worstThd = -200, worstDc = 0; int runs = 0; };

template <class MakeEngine>
void runEngine (const char* engName, MakeEngine make, Result& res)
{
    const double fs = 48000.0;
    const auto sigs = makeSignals (fs);
    const double lo = std::pow (10.0, -30.0 / 20.0);
    std::printf ("\n=== %s ===\n", engName);
    for (const auto& s : sigs)
    {
        for (float tr : { 0.0f, 3.0f, -3.0f, 7.0f, -7.0f })
            for (int fm = 0; fm < 4; ++fm)
            {
                TunerParams p; p.retuneMs = 0.0f; p.transposeSemis = tr;
                p.preserveFormants = fm != 1;
                p.formantShiftSemis = fm == 2 ? 5.0f : (fm == 3 ? -5.0f : 0.0f);
                auto e1 = make(); auto yh = runAligned (*e1, fs, s.x, p);
                auto e2 = make(); auto yl = runAligned (*e2, fs, scaled (s.x, lo), p);
                const size_t a = (size_t) (0.3 * fs), b = s.x.size() - (size_t) (0.1 * fs);
                const double pin = peakAbs (s.x), pout = peakAbs (yh);
                const double gh = dB (rms (yh, a, b) / rms (s.x, a, b));
                const double gl = dB (rms (yl, a, b) / (lo * rms (s.x, a, b)));
                double dc = 0; for (size_t i = a; i < b; ++i) dc += yh[i];
                dc = std::fabs (dc / (double) (b - a)) / rms (yh, a, b);
                double thdH = NAN, thdL = NAN;
                if (s.steady)
                {
                    const double tgt = std::round (hzMidi (s.f0In[0])) + tr;
                    const size_t ta = (size_t) (0.5 * fs), tb = ta + (size_t) (0.8 * fs);
                    const double fh = measureFreq (yh, fs, 0.5, 1.3, midiHz (tgt), 40.0);
                    const double fl = measureFreq (yl, fs, 0.5, 1.3, midiHz (tgt), 40.0);
                    thdH = thdN (yh, fs, ta, tb, { fh }, 30);
                    thdL = thdN (yl, fs, ta, tb, { fl }, 30);
                    res.worstThdDelta = std::max (res.worstThdDelta, thdH - std::max (thdL, -90.0));
                    res.worstThd = std::max (res.worstThd, thdH);
                }
                const double pdb = dB (pout / pin);
                // a formant shift deliberately reshapes the spectrum (and with it the crest factor):
                // +2.5 dB allowed there, +2 dB (x1.26) for pitch shifting with formants kept / not kept
                const double peakLimit = fm >= 2 ? 2.5 : 2.0;
                res.worstPeakOverLimit = std::max (res.worstPeakOverLimit, pdb - peakLimit);
                res.worstPeakDb = std::max (res.worstPeakDb, pdb);
                res.worstGainDiff = std::max (res.worstGainDiff, std::fabs (gh - gl));
                res.worstDc = std::max (res.worstDc, dc);
                ++res.runs;
                const bool ok = pdb <= peakLimit && std::fabs (gh - gl) <= 1.0 && dc < 0.02
                                && (! s.steady || (thdH <= std::max (thdL, -90.0) + 1.0 && thdH < -40.0));
                if (! ok || (tr == 0.0f && fm == 0))
                    std::printf ("  %-28s tr %+2.0f %-12s peak in %.3f out %.3f (%+.2f dB)  gain 0dBFS %+.2f / -30dBFS %+.2f dB  DC %.4f  THD+N %s\n",
                                 s.name, tr, fm == 0 ? "formants" : fm == 1 ? "no formants" : fm == 2 ? "fmt +5" : "fmt -5",
                                 pin, pout, pdb, gh, gl, dc,
                                 s.steady ? (std::to_string ((int) std::lround (thdH)) + " dB (-30 dBFS: " + std::to_string ((int) std::lround (thdL)) + " dB)").c_str() : "-");
                if (! ok)
                {
                    char buf[256];
                    std::snprintf (buf, sizeof buf, "%s %s tr %+.0f fm %d: peak <= +2 dB (+2.5 dB with formant shift), gain level-independent (1 dB), DC < 2 %%, THD+N", engName, s.name, tr, fm);
                    check (false, buf);
                }
            }
    }
    std::printf ("  %d runs: worst peak growth %+.2f dB, worst |gain(0 dBFS) - gain(-30 dBFS)| %.3f dB, worst DC %.4f of RMS,\n"
                 "  worst THD+N (steady tones) %.1f dB, worst THD+N(0 dBFS) - max(THD+N(-30 dBFS), -90 dB) %+.2f dB\n",
                 res.runs, res.worstPeakDb, res.worstGainDiff, res.worstDc, res.worstThd, res.worstThdDelta);
    check (res.worstPeakOverLimit <= 0.0, std::string (engName) + ": output peak <= input peak +2 dB (x1.26; +2.5 dB with formant shift) for every signal / shift / formant setting");
    check (res.worstGainDiff <= 1.0, std::string (engName) + ": gain at 0 dBFS == gain at -30 dBFS within 1 dB");
    check (res.worstThdDelta <= 1.0, std::string (engName) + ": THD+N at 0 dBFS not worse than at -30 dBFS");
    check (res.worstThd < -40.0, std::string (engName) + ": THD+N of shifted steady tones < -40 dB");
    check (res.worstDc < 0.02, std::string (engName) + ": no DC offset (< 2 % of RMS)");
}

// Full-scale and hotter-than-full-scale input stays finite and keeps its gain (float path, no internal clipping).
template <class MakeEngine>
void hotInput (const char* engName, MakeEngine make)
{
    const double fs = 48000.0;
    auto x = harmonic (fs, 1.5, [] (double) { return 57.3; }, 12, 1);
    normalisePeak (x, 1.0);
    for (double gdb : { 0.0, 6.0, 12.0 })
    {
        const double g = std::pow (10.0, gdb / 20.0);
        TunerParams p; p.retuneMs = 0.0f; p.transposeSemis = 3.0f;
        auto e = make(); auto y = runAligned (*e, fs, scaled (x, g), p);
        auto e2 = make(); auto yr = runAligned (*e2, fs, x, p);
        const size_t a = (size_t) (0.3 * fs), b = x.size() - (size_t) (0.1 * fs);
        bool finite = true; for (float v : y) finite = finite && std::isfinite (v);
        const double gain = dB (rms (y, a, b) / (g * rms (yr, a, b)));
        std::printf ("  %s input peak %+4.0f dBFS: output gain vs 0 dBFS run %+.3f dB, peak %.3f\n", engName, gdb, gain, peakAbs (y));
        check (finite && std::fabs (gain) < 0.1, std::string (engName) + ": hot input (" + std::to_string ((int) gdb) + " dBFS) scales linearly, no internal clipping");
        // takeOutputPeak() reports the largest |output| since the last call, then resets
        TunerParams pp = p; auto e3 = make(); auto ys = runAligned (*e3, fs, scaled (x, g), pp);
        const float rep = e3->takeOutputPeak(), rep2 = e3->takeOutputPeak();
        check (std::fabs (rep - (float) peakAbs (ys)) <= 1.0e-6f * (1.0f + rep) && rep2 == 0.0f,
               std::string (engName) + ": takeOutputPeak() == max |output| and resets on read");
    }
}

} // namespace

int main()
{
    std::printf ("Level / distortion tests\n");
    Result rm, rp, rq;
    runEngine ("MonoTuner", [] { return std::make_unique<MonoTuner>(); }, rm);
    runEngine ("PolyTuner q1", [] { return std::make_unique<PolyTuner> (1); }, rp);
    runEngine ("PolyTuner q0", [] { return std::make_unique<PolyTuner> (0); }, rq);
    std::printf ("\n=== hot input ===\n");
    hotInput ("MonoTuner", [] { return std::make_unique<MonoTuner>(); });
    hotInput ("PolyTuner", [] { return std::make_unique<PolyTuner> (1); });
    return finish ("test_level");
}
