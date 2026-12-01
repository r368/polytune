// CHARACTER (F4): voice-character shaping. Every control is measured on the output:
//   Gender      -> the spectral envelope (formants F1, F2, F3, ...) moves by 2^(6 st * g/100 / 12) at unchanged f0
//                  (lead: MonoTuner / PolyTuner -> VoiceCharacter; stack: HarmonyEngine)
//   Brightness  -> spectral tilt in dB / octave (regression over 200 Hz .. 5 kHz)
//   Breathiness -> harmonics-to-noise ratio falls on voiced frames only; unvoiced frames are untouched
//   Grit        -> energy at f0 / 2 (lead: VoiceCharacter; stack: per voice in HarmonyEngine)
//   Nasal       -> energy near 1 kHz
//   Width       -> side / mid of the stack
//   Off         -> output bit-identical to the input (any block size), and again after a control is
//                  turned back off; HarmonyEngine with the stack controls at 0 is bit-identical to default params.
#include "../../src/dsp/VoiceCharacter.h"
#include "../../src/dsp/MonoTuner.h"
#include "../../src/dsp/PolyTuner.h"
#include "../../src/dsp/FFT.h"
#include "../../src/live/HarmonyEngine.h"
#include "../correction/audio_util.h"

#include <cstring>

using namespace tu;
using polytune::CharacterSettings;
using polytune::VoiceCharacter;

namespace {

const double fs = 48000.0;

// Deterministic white noise.
std::vector<float> whiteNoise (double sec, double amp, unsigned seed)
{
    std::mt19937 rng (seed);
    std::uniform_real_distribution<float> U (-1.0f, 1.0f);
    std::vector<float> x ((size_t) (sec * fs));
    for (auto& v : x) v = (float) amp * U (rng);
    return x;
}

// Hann-windowed DTFT power at f over [a, b).
double powAt (const std::vector<float>& y, size_t a, size_t b, double f)
{
    const size_t L = b - a;
    const double om = 2.0 * kPi * f / fs;
    double re = 0.0, im = 0.0;
    for (size_t i = 0; i < L; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) (L - 1));
        re += w * y[a + i] * std::cos (om * (double) i);
        im -= w * y[a + i] * std::sin (om * (double) i);
    }
    return (re * re + im * im) / ((double) L * (double) L);
}

// Formant shift as the voice's envelope moves: the spectral envelope is read off the harmonic
// amplitudes (each signal at its own measured f0, linear in dB between harmonics), and the shift is
// the frequency ratio 2^(s/12) that best maps the input's envelope onto the output's: least squares
// (level offset removed) over 120 log-spaced points from 300 Hz to 4 kHz, s searched over +-10 st.
// A formant shift that keeps the pitch moves the whole envelope (F1, F2, F3, ...) by one ratio.
struct HarmEnv
{
    std::vector<double> f, d;
    double at (double q) const
    {
        if (q <= f.front()) return d.front();
        for (size_t i = 0; i + 1 < f.size(); ++i)
            if (q < f[i + 1]) { const double t = (q - f[i]) / (f[i + 1] - f[i]); return d[i] + (d[i + 1] - d[i]) * t; }
        return d.back();
    }
};
HarmEnv harmEnv (const std::vector<float>& y, double f0, double t0, double t1);
double envShiftSemis (const std::vector<float>& in, const std::vector<float>& out, double f0, double t0, double t1, double* fitDb = nullptr);


HarmEnv harmEnv (const std::vector<float>& y, double f0, double t0, double t1)
{
    HarmEnv e;
    const size_t a = (size_t) (t0 * fs), b = (size_t) (t1 * fs);
    for (int k = 1; k * f0 < 7000.0; ++k) { e.f.push_back (k * f0); e.d.push_back (10 * std::log10 (powAt (y, a, b, k * f0) + 1e-30)); }
    return e;
}
double envShiftSemis (const std::vector<float>& in, const std::vector<float>& out, double f0, double t0, double t1, double* fitDb)
{
    const double fi = measureFreq (in, fs, t0, t1, f0, 50.0), fo = measureFreq (out, fs, t0, t1, f0, 50.0);
    const auto ei = harmEnv (in, fi, t0, t1), eo = harmEnv (out, fo, t0, t1);
    double best = 0.0, bestErr = 1e30;
    for (int si = -200; si <= 200; ++si)
    {
        const double sh = 0.05 * si, r = std::pow (2.0, sh / 12.0);
        std::vector<double> d;
        for (int i = 0; i < 120; ++i)
        {
            const double f = 300.0 * std::pow (4000.0 / 300.0, i / 119.0);
            if (f / r < fi) continue;
            d.push_back (eo.at (f) - ei.at (f / r));
        }
        if (d.size() < 20) continue;
        double m = 0; for (double q : d) m += q; m /= (double) d.size();
        double e = 0; for (double q : d) e += (q - m) * (q - m); e = std::sqrt (e / (double) d.size());
        if (e < bestErr) { bestErr = e; best = sh; }
    }
    if (fitDb != nullptr) *fitDb = bestErr;
    return best;
}

// Averaged power spectra (Hann, n = 4096, 50 % overlap) of x and y; returns the gain (dB) per bin.
std::vector<double> transferDb (const std::vector<float>& x, const std::vector<float>& y, size_t a, size_t b)
{
    const int n = 4096;
    polytune::FFT fft (n);
    std::vector<float> buf ((size_t) n), re ((size_t) n / 2 + 1), im ((size_t) n / 2 + 1);
    std::vector<double> px ((size_t) n / 2 + 1, 0.0), py ((size_t) n / 2 + 1, 0.0);
    for (size_t s = a; s + (size_t) n <= b; s += (size_t) n / 2)
        for (int pass = 0; pass < 2; ++pass)
        {
            const auto& v = pass == 0 ? x : y;
            for (int i = 0; i < n; ++i) buf[(size_t) i] = v[s + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * kPi * i / n));
            fft.forwardReal (buf.data(), re.data(), im.data());
            auto& p = pass == 0 ? px : py;
            for (int k = 0; k <= n / 2; ++k) p[(size_t) k] += (double) re[(size_t) k] * re[(size_t) k] + (double) im[(size_t) k] * im[(size_t) k];
        }
    std::vector<double> g ((size_t) n / 2 + 1);
    for (size_t k = 0; k < g.size(); ++k) g[k] = 10.0 * std::log10 ((py[k] + 1e-30) / (px[k] + 1e-30));
    return g;
}
double binHz() { return fs / 4096.0; }
double gainAt (const std::vector<double>& g, double hz, double halfOct = 0.08)
{
    // average dB over +-halfOct octaves
    const int a = (int) (hz * std::pow (2.0, -halfOct) / binHz()), b = (int) (hz * std::pow (2.0, halfOct) / binHz());
    double s = 0.0; int c = 0;
    for (int k = a; k <= b; ++k) { s += g[(size_t) k]; ++c; }
    return s / (double) c;
}
// Least-squares slope (dB per octave) of the gain over [lo, hi] Hz against log2 (f).
double slopeDbPerOct (const std::vector<double>& g, double lo, double hi)
{
    double sx = 0, sy = 0, sxx = 0, sxy = 0; int c = 0;
    for (int k = (int) (lo / binHz()); k <= (int) (hi / binHz()); ++k)
    {
        const double xv = std::log2 (k * binHz()), yv = g[(size_t) k];
        sx += xv; sy += yv; sxx += xv * xv; sxy += xv * yv; ++c;
    }
    return (c * sxy - sx * sy) / (c * sxx - sx * sx);
}

// Harmonics-to-noise ratio (dB) of y over 2^14 samples from t0: FFT bins within 4 bins of a harmonic of
// f0 count as harmonic, the rest (80 Hz .. 0.45 fs) as noise.
double hnrDb (const std::vector<float>& y, double t0, double f0)
{
    const int n = 1 << 14;
    polytune::FFT fft (n);
    std::vector<float> buf ((size_t) n), re ((size_t) n / 2 + 1), im ((size_t) n / 2 + 1);
    const size_t a = (size_t) (t0 * fs);
    for (int i = 0; i < n; ++i) buf[(size_t) i] = y[a + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * kPi * i / n));
    fft.forwardReal (buf.data(), re.data(), im.data());
    const double bin = fs / n;
    double h = 0, e = 0;
    for (int k = (int) (80.0 / bin); k < (int) (0.45 * fs / bin); ++k)
    {
        const double p = (double) re[(size_t) k] * re[(size_t) k] + (double) im[(size_t) k] * im[(size_t) k];
        const double hk = k * bin / f0;
        const double d = std::fabs (hk - std::round (hk)) * f0 / bin;   // distance to the nearest harmonic, in bins
        if (d <= 4.0) h += p; else e += p;
    }
    return 10.0 * std::log10 ((h + 1e-30) / (e + 1e-30));
}

// Runs VoiceCharacter over mono x (block size `block`); hintAt (t) gives the per-block hint (delay 0).
std::vector<float> runChar (const std::vector<float>& x, const CharacterSettings& s, const std::function<VoiceCharacter::Hint (double)>& hintAt,
                            int block = 256, int delay = 0)
{
    VoiceCharacter vc;
    vc.prepare (fs, true);
    std::vector<float> y (x);
    for (size_t pos = 0; pos < y.size(); pos += (size_t) block)
    {
        const int n = (int) std::min ((size_t) block, y.size() - pos);
        float* chs[1] { y.data() + pos };
        vc.process (chs, 1, n, s, hintAt ((double) pos / fs), delay);
    }
    return y;
}

VoiceCharacter::Hint voicedAt (double f0) { VoiceCharacter::Hint h; h.voiced = true; h.f0Hz = (float) f0; return h; }

//==============================================================================
void testOffIsBitExact()
{
    std::printf ("\n-- Off / default: bit-exact pass-through --\n");
    auto x = whiteNoise (1.0, 0.5, 3);
    auto v = vowel (fs, 1.0, [] (double) { return 50.0; }); normalisePeak (v, 0.3);
    for (size_t i = 0; i < x.size(); ++i) x[i] = 0.3f * x[i] + v[i];
    bool same = true;
    for (int block : { 1, 7, 64, 256, 1000, 4096 })
    {
        const auto y = runChar (x, CharacterSettings {}, [] (double t) { return t < 0.5 ? voicedAt (150.0) : VoiceCharacter::Hint {}; }, block, 300);
        same = same && std::memcmp (x.data(), y.data(), x.size() * sizeof (float)) == 0;
    }
    check (same, "all controls at their defaults: output == input, bit for bit (blocks 1..4096)");

    // presets "Off" are the defaults
    const auto& off = polytune::characterPresets()[0];
    CharacterSettings s; s.gender = off.gender; s.brightness = off.brightness; s.breath = off.breath; s.grit = off.grit; s.nasal = off.nasal; s.width = off.width;
    check (std::string (off.name) == "Off" && s.neutral(), "preset Off = every control neutral");

    // a control on, then off again: once the controls have glided to neutral the output is bit-exact
    // again, and the bypass (idle) takes over 20 ms later
    VoiceCharacter vc;
    vc.prepare (fs, false);
    std::vector<float> l (x), r (x);
    for (auto& q : r) q *= 0.5f;
    const std::vector<float> l0 (l), r0 (r);
    const int block = 256;
    size_t firstExact = 0, firstIdle = 0;
    for (size_t pos = 0; pos + block <= l.size(); pos += block)
    {
        CharacterSettings cs;
        if (pos < (size_t) (0.4 * fs)) { cs.gender = 50; cs.brightness = 60; cs.breath = 50; cs.grit = 40; cs.nasal = 50; cs.width = 150; }
        float* chs[2] { l.data() + pos, r.data() + pos };
        vc.process (chs, 2, block, cs, voicedAt (150.0), 0);
        const bool exact = std::memcmp (l.data() + pos, l0.data() + pos, block * sizeof (float)) == 0
                        && std::memcmp (r.data() + pos, r0.data() + pos, block * sizeof (float)) == 0;
        if (! exact) firstExact = 0;
        else if (firstExact == 0) firstExact = pos;
        if (! vc.isIdle()) firstIdle = 0;
        else if (firstIdle == 0) firstIdle = pos + block;
    }
    std::printf ("    controls off at 0.400 s; bit-exact again from %.3f s, idle (bypass) from %.3f s\n", firstExact / fs, firstIdle / fs);
    check (vc.isIdle() && firstExact > 0 && firstExact < (size_t) (0.6 * fs), "after turning the controls off, the output is bit-exact again within 0.2 s");
    check (firstIdle > 0 && firstIdle <= (size_t) (0.6 * fs), "after turning the controls off, the bypass (idle) takes over within 0.2 s");
}

//==============================================================================
void testBrightness()
{
    std::printf ("\n-- Brightness / Age: spectral tilt --\n");
    const auto x = whiteNoise (3.0, 0.2, 5);
    auto none = [] (double) { return VoiceCharacter::Hint {}; };
    for (float b : { 100.0f, 50.0f, -100.0f })
    {
        CharacterSettings s; s.brightness = b;
        const auto y = runChar (x, s, none);
        const auto g = transferDb (x, y, (size_t) (0.5 * fs), x.size());
        const double slope = slopeDbPerOct (g, 200.0, 5000.0);
        const double want = 3.0 * b / 100.0;
        std::printf ("    Brightness %+.0f: tilt %+.2f dB/oct over 200 Hz..5 kHz (want %+.2f); gain at 250 Hz %+.1f, 1 kHz %+.2f, 4 kHz %+.1f dB\n",
                     b, slope, want, gainAt (g, 250.0), gainAt (g, 1000.0), gainAt (g, 4000.0));
        check (std::fabs (slope - want) < 0.15 * std::fabs (want) + 0.05 && std::fabs (gainAt (g, 1000.0)) < 0.6,
               "Brightness " + std::to_string ((int) b) + " tilts the spectrum by " + std::to_string (want).substr (0, 5) + " dB/octave around 1 kHz");
    }
}

//==============================================================================
void testNasal()
{
    std::printf ("\n-- Throat / Nasal: resonance at 1 kHz --\n");
    const auto x = whiteNoise (2.0, 0.2, 6);
    auto none = [] (double) { return VoiceCharacter::Hint {}; };
    for (float nz : { 100.0f, 50.0f })
    {
        CharacterSettings s; s.nasal = nz;
        const auto y = runChar (x, s, none);
        const auto g = transferDb (x, y, (size_t) (0.5 * fs), x.size());
        double peakHz = 0, peakDb = -100;
        for (int k = (int) (300 / binHz()); k < (int) (4000 / binHz()); ++k) if (g[(size_t) k] > peakDb) { peakDb = g[(size_t) k]; peakHz = k * binHz(); }
        const double want = 12.0 * nz / 100.0;
        std::printf ("    Nasal %.0f: +%.2f dB at 1 kHz (peak %.0f Hz), %+.2f dB at 200 Hz, %+.2f dB at 5 kHz\n",
                     nz, gainAt (g, 1000.0, 0.02), peakHz, gainAt (g, 200.0), gainAt (g, 5000.0));
        check (std::fabs (gainAt (g, 1000.0, 0.02) - want) < 0.7 && std::fabs (peakHz - 1000.0) < 60.0
               && std::fabs (gainAt (g, 200.0)) < 1.0 && std::fabs (gainAt (g, 5000.0)) < 1.0,
               "Nasal " + std::to_string ((int) nz) + " raises the energy near 1 kHz by " + std::to_string ((int) want) + " dB (200 Hz / 5 kHz within 1 dB)");
    }
}

//==============================================================================
void testBreath()
{
    std::printf ("\n-- Breathiness: aspiration noise on voiced frames only --\n");
    const double f0 = midiHz (55.0);
    // 0.0-1.2 s vowel (voiced hint) | 1.2-2.0 s breath-like noise (unvoiced hint)
    auto x = vowel (fs, 1.2, [] (double) { return 55.0; });
    normalisePeak (x, 0.4);
    const auto br = whiteNoise (0.8, 0.02, 9);
    x.insert (x.end(), br.begin(), br.end());
    auto hint = [f0] (double t) { return t < 1.2 ? voicedAt (f0) : VoiceCharacter::Hint {}; };
    const double hIn = hnrDb (x, 0.5, f0);
    double hPrev = hIn;
    for (float b : { 0.0f, 50.0f, 100.0f })
    {
        CharacterSettings s; s.breath = b;
        const auto y = runChar (x, s, hint);
        const double h = hnrDb (y, 0.5, f0);
        double maxDiff = 0.0;
        for (size_t i = (size_t) (1.3 * fs); i < x.size(); ++i) maxDiff = std::max (maxDiff, (double) std::fabs (y[i] - x[i]));
        std::printf ("    Breath %3.0f: HNR on voiced frames %.1f dB (input %.1f dB); unvoiced frames: max |out - in| = %g\n", b, h, hIn, maxDiff);
        if (b == 0.0f) check (std::fabs (h - hIn) < 1e-9 && maxDiff == 0.0, "Breath 0 adds nothing");
        else
        {
            check (h < hPrev - 4.0, "Breath " + std::to_string ((int) b) + " lowers the voiced HNR (more aspiration noise than at the lower setting)");
            check (maxDiff == 0.0, "Breath " + std::to_string ((int) b) + ": unvoiced frames (breaths / consonants / silence) are untouched, bit for bit");
        }
        hPrev = h;
        if (b == 100.0f)
        {
            check (hIn - h > 15.0, "Breath 100 lowers the voiced HNR by more than 15 dB");
            // the added noise follows the vowel's envelope: more noise at its F3 (2.6 kHz) than above it (4.5 kHz)
            std::vector<float> d (x.size());
            for (size_t i = 0; i < d.size(); ++i) d[i] = y[i] - x[i];
            const auto g = transferDb (x, d, (size_t) (0.3 * fs), (size_t) (1.1 * fs));
            const double atF3 = gainAt (g, 2600.0, 0.1), above = gainAt (g, 4500.0, 0.1);
            // compare the noise spectrum itself: noise level = input level + gain
            const auto px = transferDb (whiteNoise (1.2, 1.0, 1), x, (size_t) (0.3 * fs), (size_t) (1.1 * fs));
            const double nF3 = atF3 + gainAt (px, 2600.0, 0.1), nAbove = above + gainAt (px, 4500.0, 0.1);
            std::printf ("    noise spectrum: %.1f dB at 2.6 kHz (F3) vs %.1f dB at 4.5 kHz; vowel: %.1f / %.1f dB\n",
                         nF3, nAbove, gainAt (px, 2600.0, 0.1), gainAt (px, 4500.0, 0.1));
            check (nF3 > nAbove + 6.0, "the breath noise is shaped by the voice's spectral envelope (louder at the formant F3 than above it)");
        }
    }
    // the hint delay: with a 0.1 s delay the noise starts / stops 0.1 s later
    {
        CharacterSettings s; s.breath = 100;
        auto late = [f0] (double t) { return t >= 0.3 && t < 0.8 ? voicedAt (f0) : VoiceCharacter::Hint {}; };
        const auto y0 = runChar (x, s, late, 256, 0), y1 = runChar (x, s, late, 256, (int) (0.1 * fs));
        auto noiseIn = [&] (const std::vector<float>& y, double a, double b2)
        { double e = 0; for (size_t i = (size_t) (a * fs); i < (size_t) (b2 * fs); ++i) e += (double) (y[i] - x[i]) * (y[i] - x[i]); return e; };
        std::printf ("    hint delay 0.1 s: noise energy 0.32-0.38 s: %.2e (no delay %.2e); 0.42-0.48 s: %.2e\n",
                     noiseIn (y1, 0.32, 0.38), noiseIn (y0, 0.32, 0.38), noiseIn (y1, 0.42, 0.48));
        check (noiseIn (y1, 0.32, 0.38) == 0.0 && noiseIn (y0, 0.32, 0.38) > 0.0 && noiseIn (y1, 0.42, 0.48) > 0.0,
               "voicing hints take effect after the engine's delay (aligned with the delayed output)");
    }
}

//==============================================================================
void testGrit()
{
    std::printf ("\n-- Grit / Growl: subharmonic at f0 / 2 --\n");
    const double f0 = 220.0;
    auto x = harmonic (fs, 1.5, [] (double) { return hzMidi (220.0); }, 12);
    normalisePeak (x, 0.4);
    const size_t a = (size_t) (0.5 * fs), b = (size_t) (1.3 * fs);
    const double pIn = powAt (x, a, b, f0);
    for (float g : { 0.0f, 50.0f, 100.0f })
    {
        CharacterSettings s; s.grit = g;
        const auto y = runChar (x, s, [f0] (double) { return voicedAt (f0); });
        const double sub = 10 * std::log10 (powAt (y, a, b, 0.5 * f0) / pIn), sub3 = 10 * std::log10 (powAt (y, a, b, 1.5 * f0) / pIn);
        const double fund = 10 * std::log10 (powAt (y, a, b, f0) / pIn);
        std::printf ("    Grit %3.0f: f0/2 at %.1f dB, 3f0/2 at %.1f dB (re the input fundamental); fundamental %+.2f dB\n", g, sub, sub3, fund);
        if (g == 0.0f) check (sub < -80.0, "Grit 0: no subharmonic");
        else
        {
            const double want = 20 * std::log10 (0.5 * 0.8 * g / 100.0);   // AM sideband: d / 2 of the fundamental
            check (std::fabs (sub - want) < 1.5 && std::fabs (fund) < 1.0,
                   "Grit " + std::to_string ((int) g) + " adds the subharmonic f0/2 at " + std::to_string ((int) std::lround (want)) + " dB re f0");
        }
    }
    // unvoiced (no f0): nothing
    CharacterSettings s; s.grit = 100;
    const auto y = runChar (x, s, [] (double) { return VoiceCharacter::Hint {}; });
    check (std::memcmp (y.data() + a, x.data() + a, (b - a) * sizeof (float)) == 0, "Grit: unvoiced frames are untouched");
}

//==============================================================================
void testWidth()
{
    std::printf ("\n-- Width (stack, stereo) --\n");
    const auto m = whiteNoise (1.0, 0.2, 11), sd = whiteNoise (1.0, 0.1, 12);
    for (float w : { 0.0f, 100.0f, 200.0f })
    {
        std::vector<float> l (m.size()), r (m.size());
        for (size_t i = 0; i < m.size(); ++i) { l[i] = m[i] + sd[i]; r[i] = m[i] - sd[i]; }
        VoiceCharacter vc; vc.prepare (fs, false);
        CharacterSettings s; s.width = w;
        for (size_t pos = 0; pos < l.size(); pos += 256)
        {
            float* chs[2] { l.data() + pos, r.data() + pos };
            vc.process (chs, 2, (int) std::min<size_t> (256, l.size() - pos), s, {}, 0);
        }
        double es = 0, em = 0, es0 = 0, em0 = 0;
        for (size_t i = (size_t) (0.3 * fs); i < l.size(); ++i)
        {
            es += 0.25 * (l[i] - r[i]) * (l[i] - r[i]); em += 0.25 * (l[i] + r[i]) * (l[i] + r[i]);
            es0 += (double) sd[i] * sd[i]; em0 += (double) m[i] * m[i];
        }
        const double ds = 10 * std::log10 (es / es0 + 1e-30), dm = 10 * std::log10 (em / em0);
        std::printf ("    Width %3.0f %%: side %+.2f dB, mid %+.3f dB\n", w, ds, dm);
        const double want = w == 0.0f ? -300.0 : 20 * std::log10 (w / 100.0);
        check ((w == 0.0f ? ds < -100.0 : std::fabs (ds - want) < 0.1) && std::fabs (dm) < 0.05,
               "Width " + std::to_string ((int) w) + " % scales the side signal only");
    }
}

//==============================================================================
// Gender (lead): VoiceCharacter's envelope warp after the pitch engine, fed with the engine's hints
// exactly like the plugin does (characterHint / characterHintDelay).
std::vector<float> runLead (polytune::TunerEngine& e, bool mono, const std::vector<float>& x, const CharacterSettings& cs)
{
    polytune::TunerParams p;
    p.amount = 0.0f;
    e.prepare (fs, 512);
    VoiceCharacter vc;
    vc.prepare (fs, true);
    const int lat = e.latencySamples();
    std::vector<float> buf (x);
    buf.resize (x.size() + (size_t) lat, 0.0f);
    for (size_t pos = 0; pos < buf.size(); pos += 256)
    {
        const int n = (int) std::min<size_t> (256, buf.size() - pos);
        e.process (buf.data() + pos, n, p);
        float* chs[1] { buf.data() + pos };
        vc.process (chs, 1, n, cs, polytune::characterHint (e, 0.0f, 440.0f), polytune::characterHintDelay (lat, mono, fs));
    }
    return std::vector<float> (buf.begin() + lat, buf.begin() + lat + (long) x.size());
}

void testGenderLead()
{
    std::printf ("\n-- Gender (lead): formant shift at unchanged f0 (envelope shift over the harmonics) --\n");
    for (double midi : { 48.0, 55.0 })
    {
        const double f0 = midiHz (midi);
        auto x = vowel (fs, 2.0, [midi] (double) { return midi; });   // "ah": 700 / 1220 / 2600 Hz
        normalisePeak (x, 0.4);
        for (int eng = 0; eng < 2; ++eng)
        {
            std::vector<float> ref;
            { polytune::MonoTuner m; polytune::PolyTuner pt (1); ref = eng == 0 ? runLead (m, true, x, {}) : runLead (pt, false, x, {}); }
            const double hIn = hnrDb (ref, 0.6, f0);
            for (float g : { 100.0f, -100.0f, 50.0f, -50.0f })
            {
                CharacterSettings cs; cs.gender = g;
                std::vector<float> y;
                { polytune::MonoTuner m; polytune::PolyTuner pt (1); y = eng == 0 ? runLead (m, true, x, cs) : runLead (pt, false, x, cs); }
                const double want = CharacterSettings::genderToSemis (g);
                double fit = 0.0;
                const double got = envShiftSemis (ref, y, f0, 0.6, 1.4, &fit);
                const double c = 1200.0 * std::log2 (measureFreq (y, fs, 0.6, 1.4, f0, 50.0) / measureFreq (ref, fs, 0.6, 1.4, f0, 50.0));
                const double h = hnrDb (y, 0.6, f0);
                std::printf ("    %s f0 %.0f Hz, Gender %+4.0f: envelope moved %+.2f st (x%.3f; want %+.1f st = x%.3f, residual %.1f dB); f0 %+.2f cents; HNR %.1f dB (without %.1f)\n",
                             eng == 0 ? "Mono" : "Poly", f0, g, got, std::pow (2.0, got / 12.0), want, std::pow (2.0, want / 12.0), fit, c, h, hIn);
                check (std::fabs (got - want) < 0.75 && std::fabs (c) < 2.0 && h > 27.0,
                       std::string (eng == 0 ? "Mono" : "Poly") + " f0 " + std::to_string ((int) std::lround (f0)) + " Hz: Gender "
                       + std::to_string ((int) g) + " moves the formants by x" + std::to_string (std::pow (2.0, want / 12.0)).substr (0, 5)
                       + " (within 0.75 st), f0 unchanged, stays clean (HNR > 27 dB)");
            }
        }
    }
    // breaths / sibilants (the engine's noise classification) are not warped
    {
        const auto br = whiteNoise (1.0, 0.05, 21);
        CharacterSettings cs; cs.gender = 100;
        VoiceCharacter::Hint noise; noise.noise = true;
        const auto y = runChar (br, cs, [noise] (double) { return noise; });
        double e = 0, s = 0;
        for (size_t i = (size_t) (0.2 * fs); i < br.size(); ++i) { e += (double) (y[i] - br[i]) * (y[i] - br[i]); s += (double) br[i] * br[i]; }
        std::printf ("    Gender 100 on frames classified as breath: difference %.1f dB re the input\n", 10 * std::log10 (e / s + 1e-30));
        check (10 * std::log10 (e / s + 1e-30) < -60.0, "Gender leaves breaths / sibilants unwarped");
    }
}

//==============================================================================
// The stack: Stack Gender / Stack Grit inside HarmonyEngine.
std::vector<float> runHarmony (const std::vector<float>& x, const polytune::HarmonyParams& p)
{
    polytune::HarmonyEngine e;
    e.prepare (fs, 512, 8192);
    e.setLeadLatency (1056);
    const int lat = e.latencySamples();
    std::vector<float> in (x); in.resize (x.size() + (size_t) lat, 0.0f);
    std::vector<float> l (in.size()), r (in.size());
    for (size_t pos = 0; pos < in.size(); pos += 256)
    {
        const int n = (int) std::min<size_t> (256, in.size() - pos);
        e.process (in.data() + pos, l.data() + pos, r.data() + pos, n, p);
    }
    std::vector<float> m (x.size());
    for (size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (l[i + (size_t) lat] + r[i + (size_t) lat]);
    return m;
}

void testStack()
{
    std::printf ("\n-- Stack (HarmonyEngine): Stack Gender, Stack Grit, Off --\n");
    const double f0 = midiHz (48.0);
    auto x = vowel (fs, 2.0, [] (double) { return 48.0; });
    normalisePeak (x, 0.4);
    polytune::HarmonyParams base;
    base.doubles = 1; base.doubleTightness = 1.0f; base.doubleLevelDb = 0.0f;
    {
        // Off: the new fields at 0 are exactly the old engine (default params), with harmonies, doubles and humanize
        polytune::HarmonyParams p = base; p.doubles = 3; p.humanize = 0.6f; p.interval[0] = 9; p.interval[1] = 4;
        for (int k = 0; k < 12; ++k) p.scaleMask[(size_t) k] = (k == 0 || k == 2 || k == 4 || k == 5 || k == 7 || k == 9 || k == 11);
        polytune::HarmonyParams q = p; q.formantShiftSemis = 0.0f; q.grit = 0.0f;
        const auto a = runHarmony (x, p), b = runHarmony (x, q);
        check (std::memcmp (a.data(), b.data(), a.size() * sizeof (float)) == 0, "Stack controls at 0: the harmony bus is bit-identical to default parameters");
    }
    const auto ref = runHarmony (x, base);
    for (float g : { 100.0f, -100.0f, 50.0f, -50.0f })
    {
        polytune::HarmonyParams p = base; p.formantShiftSemis = CharacterSettings::genderToSemis (g);
        const auto y = runHarmony (x, p);
        double fit = 0.0;
        const double got = envShiftSemis (ref, y, f0, 0.6, 1.4, &fit);
        const double c = 1200.0 * std::log2 (measureFreq (y, fs, 0.6, 1.4, f0, 50.0) / measureFreq (ref, fs, 0.6, 1.4, f0, 50.0));
        std::printf ("    Stack Gender %+4.0f on a double: envelope moved %+.2f st (want %+.1f st, residual %.1f dB); f0 %+.2f cents\n",
                     g, got, (double) p.formantShiftSemis, fit, c);
        check (std::fabs (got - p.formantShiftSemis) < 0.75 && std::fabs (c) < 3.0,
               "Stack Gender " + std::to_string ((int) g) + " moves the double's formants by x" + std::to_string (std::pow (2.0, p.formantShiftSemis / 12.0)).substr (0, 5)
               + " (within 0.75 st) at unchanged f0");
    }
    // Stack Grit on a harmony voice a fifth up (C3 -> G3): subharmonic at G3 / 2
    {
        polytune::HarmonyParams p; p.interval[0] = 11;   // +5th
        for (int k = 0; k < 12; ++k) p.scaleMask[(size_t) k] = (k == 0 || k == 2 || k == 4 || k == 5 || k == 7 || k == 9 || k == 11);
        const double fh = midiHz (55.0);
        const size_t a = (size_t) (0.6 * fs), b = (size_t) (1.4 * fs);
        const auto y0 = runHarmony (x, p);
        p.grit = 1.0f;
        const auto y1 = runHarmony (x, p);
        const double ph = powAt (y0, a, b, fh);
        const double s0 = 10 * std::log10 (powAt (y0, a, b, 0.5 * fh) / ph), s1 = 10 * std::log10 (powAt (y1, a, b, 0.5 * fh) / ph);
        const double atLead = 10 * std::log10 (powAt (y1, a, b, 0.5 * f0) / ph);
        std::printf ("    Stack Grit 100 on the +5th voice (G3): %.1f Hz at %.1f dB (off: %.1f dB) re the voice's f0; at the lead's f0/2: %.1f dB\n",
                     0.5 * fh, s1, s0, atLead);
        check (s1 > -11.0 && s0 < -60.0, "Stack Grit adds the subharmonic at the harmony voice's own f0 / 2");
    }
}

//==============================================================================
void testPresets()
{
    std::printf ("\n-- Presets --\n");
    const auto& t = polytune::characterPresets();
    const char* names[] { "Off", "Natural", "Deeper", "Younger", "Airy", "Gritty", "Child", "Giant", "Robot" };
    bool ok = t.size() == 9;
    for (size_t i = 0; i < t.size() && ok; ++i) ok = std::string (t[i].name) == names[i];
    check (ok, "9 presets: Off, Natural, Deeper, Younger, Airy, Gritty, Child, Giant, Robot");
    bool inRange = true;
    for (const auto& p : t)
        inRange = inRange && p.gender >= -100 && p.gender <= 100 && p.brightness >= -100 && p.brightness <= 100 && p.breath >= 0 && p.breath <= 100
                  && p.grit >= 0 && p.grit <= 100 && p.nasal >= 0 && p.nasal <= 100 && p.width >= 0 && p.width <= 200;
    check (inRange, "every preset value lies inside its control's range");
    check (t[2].gender < 0 && t[6].gender > 50 && t[7].gender < -50 && t[4].breath >= 50 && t[5].grit >= 50 && t[8].nasal >= 50,
           "presets point the right way (Deeper / Giant lower, Child higher, Airy breathy, Gritty gritty, Robot nasal)");
}

} // namespace

int main()
{
    testOffIsBitExact();
    testBrightness();
    testNasal();
    testBreath();
    testGrit();
    testWidth();
    testGenderLead();
    testStack();
    testPresets();
    return finish ("test_character");
}
