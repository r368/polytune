// Breath / sibilant protection (A1) and octave-jump guard (A2), both engines.
//  A1: synthetic noise bursts (breath-like and sibilant-like) between sung vowels. With protection on,
//      the bursts must leave the engine as the delayed input (bit-similar) even with a formant shift
//      and a transpose active, Breath Level and De-ess must change only their own kind of burst, and
//      the vowels must still be corrected.
//  A2: voices whose detection is prone to octave errors (a weakening fundamental under a strong 2nd
//      harmonic; vocal-fry-like alternating periods) must not jump an octave with the guard on.
#include "../../src/dsp/MonoTuner.h"
#include "../../src/dsp/PolyTuner.h"
#include "audio_util.h"

#include <algorithm>
#include <memory>

using namespace tu;

namespace {

const double fs = 48000.0;

// Band-limited noise: one-pole high-pass at hpHz then two one-pole low-passes at lpHz.
std::vector<float> noise (double sec, double hpHz, double lpHz, double rmsWant, unsigned seed)
{
    std::mt19937 rng (seed);
    std::normal_distribution<double> N (0.0, 1.0);
    std::vector<float> x ((size_t) (sec * fs));
    const double ah = std::exp (-2.0 * kPi * hpHz / fs), al = std::exp (-2.0 * kPi * lpHz / fs);
    double hx = 0, hy = 0, l1 = 0, l2 = 0;
    for (auto& v : x)
    {
        const double w = N (rng);
        const double h = ah * (hy + w - hx); hx = w; hy = h;
        l1 = al * l1 + (1 - al) * h; l2 = al * l2 + (1 - al) * l1;
        v = (float) (lpHz > 0 ? l2 : h);
    }
    const double r = rms (x);
    for (auto& v : x) v = (float) (v * rmsWant / r);
    fades (x, fs, 0.02);
    return x;
}

void place (std::vector<float>& dst, const std::vector<float>& src, double at)
{
    const size_t o = (size_t) (at * fs);
    for (size_t i = 0; i < src.size() && o + i < dst.size(); ++i) dst[o + i] += src[i];
}

// vowel 0.0-0.5 | breath 0.6-1.0 | vowel 1.1-1.6 | sibilant 1.7-2.1 | vowel 2.2-2.7
struct Scene { std::vector<float> x; double br0 = 0.6, br1 = 1.0, si0 = 1.7, si1 = 2.1; };
Scene scene()
{
    Scene s;
    s.x.assign ((size_t) (2.9 * fs), 0.0f);
    auto v = vowel (fs, 0.5, [] (double) { return 57.3; });   // 30 cents sharp of A3
    normalisePeak (v, 0.5);
    place (s.x, v, 0.0); place (s.x, v, 1.1); place (s.x, v, 2.2);
    place (s.x, noise (0.4, 300.0, 2500.0, 0.05, 3), s.br0);       // breath: dull broadband noise
    place (s.x, noise (0.4, 5000.0, 0.0, 0.05, 4), s.si0);         // "s": bright noise above 5 kHz
    return s;
}

double maxDiffRel (const std::vector<float>& y, const std::vector<float>& x, double t0, double t1)
{
    double m = 0;
    const size_t a = (size_t) (t0 * fs), b = (size_t) (t1 * fs);
    for (size_t i = a; i < b; ++i) m = std::max (m, (double) std::fabs (y[i] - x[i]));
    return m / std::max (1e-12, rms (x, a, b));
}
double gainDb (const std::vector<float>& y, const std::vector<float>& x, double t0, double t1)
{
    const size_t a = (size_t) (t0 * fs), b = (size_t) (t1 * fs);
    return dB (rms (y, a, b) / std::max (1e-12, rms (x, a, b)));
}

template <class Make>
void breathTests (const char* name, Make make, double edge)
{
    std::printf ("\n=== %s: breath / sibilant protection (edge %.0f ms) ===\n", name, 1000 * edge);
    const Scene s = scene();
    auto run = [&] (polytune::TunerParams p) { auto e = make(); return runAligned (*e, fs, s.x, p, 256); };
    polytune::TunerParams p; p.retuneMs = 0.0f;
    p.formantShiftSemis = 3.0f; p.transposeSemis = 0.0f;

    // classification is published per frame
    {
        auto e = make(); e->prepare (fs, 512);
        polytune::TunerParams q = p; q.breathProtect = true;
        std::vector<float> buf (s.x);
        int seen[3] = { 0, 0, 0 };
        for (size_t pos = 0; pos + 256 <= buf.size(); pos += 256)
        {
            e->process (buf.data() + pos, 256, q);
            const double t = (double) pos / fs;
            const int c = e->noiseClass();
            if (t > s.br0 + edge && t < s.br1 - 0.02 && c == 1) ++seen[1];
            if (t > s.si0 + edge && t < s.si1 - 0.02 && c == 2) ++seen[2];
            if (t > 1.1 + edge && t < 1.55 && c == 0) ++seen[0];
        }
        const int nb = (int) ((s.br1 - 0.02 - s.br0 - edge) * fs / 256), nv = (int) ((0.45 - edge) * fs / 256);
        std::printf ("  classified: breath %d/%d blocks, sibilant %d/%d, vowel as voiced %d/%d\n", seen[1], nb, seen[2], nb, seen[0], nv);
        check (seen[1] >= nb * 9 / 10 && seen[2] >= nb * 9 / 10 && seen[0] >= nv * 9 / 10,
               std::string (name) + ": breaths, sibilants and vowels are classified (noiseClass)");
    }

    for (float tr : { 0.0f, 2.0f })
    {
        p.transposeSemis = tr;
        p.breathProtect = false;
        auto off = run (p);
        p.breathProtect = true;
        auto on = run (p);
        const double dOnB = maxDiffRel (on, s.x, s.br0 + edge, s.br1 - edge), dOnS = maxDiffRel (on, s.x, s.si0 + edge, s.si1 - edge);
        const double dOffB = maxDiffRel (off, s.x, s.br0 + edge, s.br1 - edge), dOffS = maxDiffRel (off, s.x, s.si0 + edge, s.si1 - edge);
        std::printf ("  formant +3 st, transpose %+.0f: max |out - in| / rms in the bursts: protect on breath %.2e sibilant %.2e; off %.2f / %.2f\n",
                     tr, dOnB, dOnS, dOffB, dOffS);
        check (dOnB < 1e-4 && dOnS < 1e-4, std::string (name) + ": protected bursts are the delayed input (bit-similar), transpose " + std::to_string ((int) tr));
        check (dOffB > 0.1 && dOffS > 0.1, std::string (name) + ": without protection the bursts are processed (the switch takes effect)");
        // vowels still corrected (57.3 -> 57 + transpose)
        const Stats v = trackStats (pitchTrack (on, fs, 0.005, 0.03, 70, 1000), 1.25, 1.5);
        std::printf ("  vowel with protection: %.3f (want %.1f)\n", v.mean, 57.0 + tr);
        check (std::fabs (v.mean - (57.0 + tr)) < 0.05, std::string (name) + ": vowels between the bursts are still corrected");
        // crossfade: no click at the burst edges (largest sample step not above the input's)
        double stepIn = 0, stepOut = 0;
        for (size_t i = (size_t) ((s.br0 - 0.05) * fs); i < (size_t) ((s.br0 + 0.1) * fs); ++i)
        { stepIn = std::max (stepIn, (double) std::fabs (s.x[i] - s.x[i - 1])); stepOut = std::max (stepOut, (double) std::fabs (on[i] - on[i - 1])); }
        check (stepOut < 2.0 * stepIn + 1e-3, std::string (name) + ": smooth transition into the protected burst");
    }
    p.transposeSemis = 0.0f;
    p.breathProtect = true;
    auto ref = run (p);
    p.breathGainDb = -12.0f;
    auto quiet = run (p);
    const double gB = gainDb (quiet, ref, s.br0 + edge, s.br1 - edge), gS = gainDb (quiet, ref, s.si0 + edge, s.si1 - edge);
    const double gV = gainDb (quiet, ref, 1.2, 1.5);
    std::printf ("  Breath Level -12 dB: breath %.2f dB, sibilant %.2f dB, vowel %.2f dB\n", gB, gS, gV);
    check (std::fabs (gB + 12.0) < 0.5 && std::fabs (gS) < 0.2 && std::fabs (gV) < 0.2, std::string (name) + ": Breath Level changes breaths only");
    p.breathGainDb = 0.0f;
    p.deEss = 1.0f;
    auto dess = run (p);
    const double dB_ = gainDb (dess, ref, s.br0 + edge, s.br1 - edge), dS = gainDb (dess, ref, s.si0 + edge, s.si1 - edge);
    const double dV = gainDb (dess, ref, 1.2, 1.5);
    std::printf ("  De-ess 100%%: sibilant %.2f dB, breath %.2f dB, vowel %.2f dB\n", dS, dB_, dV);
    check (dS < -6.0 && dS > -12.5 && std::fabs (dB_) < 0.2 && std::fabs (dV) < 0.2, std::string (name) + ": De-ess reduces sibilants (6..12 dB) only");
    p.deEss = 0.5f;
    auto dess50 = run (p);
    const double dS50 = gainDb (dess50, ref, s.si0 + edge, s.si1 - edge);
    std::printf ("  De-ess 50%%: sibilant %.2f dB\n", dS50);
    check (dS50 < -3.0 && dS50 > dS + 2.0, std::string (name) + ": De-ess amount scales the reduction");
    p.deEss = 0.0f;
    p.breathProtect = false; p.breathGainDb = -12.0f; p.deEss = 1.0f;
    auto noProt = run (p);
    p.breathGainDb = 0.0f; p.deEss = 0.0f;
    auto noProt0 = run (p);
    check (std::fabs (gainDb (noProt, noProt0, s.br0 + edge, s.br1 - edge)) < 0.05, std::string (name) + ": Breath Level / De-ess need Breath Protect on");
}

// ---------------------------------------------------------------------------------- octave guard
// (a) A3 + 30 c vowel-like tone whose fundamental fades to 8 % (rough / breathy voice: the 2nd
//     harmonic dominates) between 0.4 s and 1.6 s.
std::vector<float> weakFundamental (double f0Midi)
{
    std::vector<float> x ((size_t) (2.0 * fs));
    double ph = 0.0;
    for (size_t i = 0; i < x.size(); ++i)
    {
        const double t = (double) i / fs;
        double a1 = 1.0;
        if (t > 0.4 && t < 1.6)
        {
            const double u = std::min (1.0, (t - 0.4) / 0.1), w = std::min (1.0, (1.6 - t) / 0.1);
            a1 = 0.08 + 0.92 * (1.0 - std::min (u, w));
        }
        const double f = midiHz (f0Midi + 0.08 * std::sin (2 * kPi * 5.0 * t));
        ph += f / fs; ph -= std::floor (ph);
        double s = a1 * std::sin (2 * kPi * ph);
        for (int k = 2; k <= 10; ++k) s += (k == 2 ? 1.0 : 0.6 / k) * std::sin (2 * kPi * k * ph + 0.3 * k);
        x[i] = (float) (0.25 * s);
    }
    fades (x, fs);
    return x;
}

// (b) vocal fry: every other period is 45 % weaker and 6 % longer (alternating periods) between
//     0.4 s and 1.6 s; a normal voice before and after.
std::vector<float> fry (double f0Midi)
{
    std::vector<float> x;
    x.reserve ((size_t) (2.1 * fs));
    double t = 0.0;
    int k = 0;
    const double P0 = fs / midiHz (f0Midi);
    while (t < 2.0 * fs)
    {
        const double sec = t / fs;
        const bool fr = sec > 0.4 && sec < 1.6;
        const double P = fr ? P0 * (k % 2 ? 1.06 : 0.94) : P0;
        const double A = fr && (k % 2) ? 0.55 : 1.0;
        const int L = (int) std::lround (P);
        for (int i = 0; i < L; ++i)
        {
            const double u = (double) i / (double) L;
            // glottal-like pulse: rises then closes, a few harmonics
            double s = 0;
            for (int h = 1; h <= 8; ++h) s += std::sin (2 * kPi * h * u + 0.4 * h) / (h * 0.8 + 0.2);
            x.push_back ((float) (0.2 * A * s));
        }
        t += L; ++k;
    }
    fades (x, fs);
    return x;
}

// Fraction of the analysis frames (from getDetected, per block) in [t0, t1] whose detected pitch is
// an octave (or more) away from the true pitch.
template <class Make>
double octaveErrors (Make make, const std::vector<float>& x, double trueMidi, bool guard, double t0, double t1, double* meanConf = nullptr)
{
    auto e = make(); e->prepare (fs, 512);
    polytune::TunerParams p; p.octaveGuard = guard; p.retuneMs = 0.0f;
    std::vector<float> buf (x);
    int bad = 0, n = 0; double cs = 0; int cn = 0;
    const double lat = e->latencySamples() / fs;
    for (size_t pos = 0; pos + 128 <= buf.size(); pos += 128)
    {
        e->process (buf.data() + pos, 128, p);
        const double t = (double) (pos + 128) / fs - (lat > 0.05 ? lat * 0.5 : 0.0);
        if (t < t0 || t > t1) continue;
        float d[8], g[8], c[8];
        const int k = e->getDetected (d, g, 8);
        const int kc = e->getConfidence (c, 8);
        float best = NAN;
        for (int i = 0; i < k; ++i) if (std::isfinite (d[i]) && (! std::isfinite (best) || std::fabs (d[i] - trueMidi) < std::fabs (best - trueMidi))) best = d[i];
        if (! std::isfinite (best)) continue;
        ++n;
        bool wrong = std::fabs (best - trueMidi) > 6.0;
        // the most reliable voice near the true pitch
        for (int i = 0; i < kc && i < k; ++i) if (std::fabs (d[i] - best) < 1e-6f) { cs += c[i]; ++cn; }
        // any OTHER detected voice at an octave of the true pitch is an octave error too (poly)
        for (int i = 0; i < k; ++i) if (std::isfinite (d[i]) && std::fabs (std::fabs (d[i] - trueMidi) - 12.0) < 0.7) wrong = true;
        if (wrong) ++bad;
    }
    if (meanConf) *meanConf = cn ? cs / cn : 0.0;
    return n ? (double) bad / n : 1.0;
}

template <class Make>
void octaveTests (const char* name, Make make)
{
    std::printf ("\n=== %s: octave-jump guard ===\n", name);
    struct Sig { const char* what; std::vector<float> x; double midi; };
    std::vector<Sig> sigs { { "weak fundamental / strong 2nd harmonic", weakFundamental (57.3), 57.3 },
                            { "vocal fry (alternating periods)", fry (52.0), 52.0 },
                            { "weak fundamental, low voice", weakFundamental (45.0), 45.0 } };
    for (auto& sg : sigs)
    {
        double cOn = 0, cOff = 0;
        const double eOff = octaveErrors (make, sg.x, sg.midi, false, 0.45, 1.55, &cOff);
        const double eOn = octaveErrors (make, sg.x, sg.midi, true, 0.45, 1.55, &cOn);
        const double eClean = octaveErrors (make, sg.x, sg.midi, true, 0.1, 0.38);
        std::printf ("  %-40s octave-error frames: guard off %.1f %%, guard on %.1f %% (clean part %.1f %%); confidence %.2f / %.2f\n",
                     sg.what, 100 * eOff, 100 * eOn, 100 * eClean, cOff, cOn);
        check (eOn < 0.01, std::string (name) + ": no octave errors with the guard on (" + sg.what + ")");
        check (eOff > eOn + 0.05, std::string (name) + ": the guard is what prevents them (guard off: errors) (" + sg.what + ")");
    }
    // A real octave leap must still be followed.
    std::vector<float> leap ((size_t) (1.6 * fs));
    {
        auto a = vowel (fs, 0.8, [] (double) { return 57.0; }), b = vowel (fs, 0.8, [] (double) { return 69.0; });
        auto c = vowel (fs, 0.8, [] (double) { return 57.0; });
        for (size_t i = 0; i < a.size(); ++i) leap[i] = a[i];
        place (leap, b, 0.8);
        leap.resize ((size_t) (2.4 * fs), 0.0f);
        place (leap, c, 1.6);
        normalisePeak (leap, 0.5);
    }
    const double up = octaveErrors (make, leap, 69.0, true, 1.0, 1.55);
    const double down = octaveErrors (make, leap, 57.0, true, 1.8, 2.35);
    std::printf ("  true octave leaps with the guard on: frames off-octave after the leap up %.1f %%, after the leap down %.1f %%\n", 100 * up, 100 * down);
    check (up < 0.01 && down < 0.01, std::string (name) + ": real octave leaps up and down are still followed");
    // ordinary chords: the guard must not remove or move notes (poly). Detected note sets per frame with
    // the guard on and off must agree.
    if (std::string (name) == "PolyTuner")
    {
        const std::vector<std::vector<double>> chords { { 48.3, 52.1, 55.2 }, { 48.3, 55.2, 64.1 }, { 45.2, 52.3, 61.1, 69.25 }, { 43.1, 50.2, 59.3, 62.2, 66.1 } };
        int agree = 0, total = 0;
        for (const auto& c : chords)
        {
            std::vector<float> x ((size_t) (1.5 * fs), 0.0f);
            unsigned seed = 1;
            for (double m : c) { auto h = harmonic (fs, 1.5, [m] (double) { return m; }, 10, seed++); for (size_t i = 0; i < x.size(); ++i) x[i] += 0.2f * h[i]; }
            std::vector<std::vector<int>> sets[2];
            for (int g = 0; g < 2; ++g)
            {
                auto e = make(); e->prepare (fs, 512);
                polytune::TunerParams p; p.octaveGuard = g == 1; p.retuneMs = 0.0f;
                std::vector<float> buf (x);
                for (size_t pos = 0; pos + 256 <= buf.size(); pos += 256)
                {
                    e->process (buf.data() + pos, 256, p);
                    if ((double) pos / fs < 0.3) continue;
                    float d[8], t[8];
                    const int k = e->getDetected (d, t, 8);
                    std::vector<int> s;
                    for (int i = 0; i < k; ++i) if (std::isfinite (d[i])) s.push_back ((int) std::lround (d[i]));
                    std::sort (s.begin(), s.end());
                    sets[g].push_back (s);
                }
            }
            int a = 0;
            for (size_t i = 0; i < sets[0].size(); ++i) if (sets[0][i] == sets[1][i]) ++a;
            std::printf ("  chord of %d notes: guard on and off detect the same notes in %d / %d frames (%d notes found)\n",
                         (int) c.size(), a, (int) sets[0].size(), sets[0].empty() ? 0 : (int) sets[0].back().size());
            agree += a; total += (int) sets[0].size();
        }
        check (agree >= total * 98 / 100, std::string (name) + ": the guard leaves ordinary chords alone (same notes detected)");
    }
    double conf = 0;
    auto steady = vowel (fs, 1.0, [] (double) { return 60.0; });
    normalisePeak (steady, 0.5);
    octaveErrors (make, steady, 60.0, true, 0.3, 0.9, &conf);
    std::printf ("  confidence on a clean vowel: %.2f\n", conf);
    check (conf > 0.7 && conf <= 1.0, std::string (name) + ": getConfidence() reports a high confidence on a clean voice");
}

} // namespace

int main()
{
    auto mono = [] { return std::make_unique<polytune::MonoTuner>(); };
    auto poly = [] { return std::make_unique<polytune::PolyTuner> (1); };
    breathTests ("MonoTuner", mono, 0.03);
    breathTests ("PolyTuner", poly, 0.15);
    octaveTests ("MonoTuner", mono);
    octaveTests ("PolyTuner", poly);
    return finish ("test_protect");
}
