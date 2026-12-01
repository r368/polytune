// End-to-end test of the live-performance features at plugin level (PolyTuneProcessor driven
// like a host would: parameters through the APVTS, audio and MIDI through processBlock):
//   breath / sibilant protection, octave guard, stabilizer, ultra-low-latency mode, harmonies and
//   doubles, MIDI learn (+ state save / load), scenes via program change, key detection and the
//   pitch heatmap. Every new parameter is shown to take effect. Writes editor screenshots to ./out.
#include "../../src/plugin/PluginProcessor.h"
#include "../../src/plugin/PluginEditor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <cstdio>
#include <functional>

namespace {

const double fs = 48000.0;
const int kBlock = 512;
const double kPi = juce::MathConstants<double>::pi;

int failures = 0;
void check (bool ok, const juce::String& what)
{
    std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8());
    if (! ok) ++failures;
}

struct PlayHead : juce::AudioPlayHead
{
    double time = 0.0;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setIsPlaying (true); p.setTimeInSeconds (time);
        p.setTimeInSamples ((juce::int64) (time * fs));
        return p;
    }
};

struct Plugin
{
    std::unique_ptr<PolyTuneProcessor> p;
    PlayHead ph;
    Plugin()
    {
        p.reset (static_cast<PolyTuneProcessor*> (createPluginFilter()));
        p->setPlayHead (&ph);
    }
    void set (const char* id, float plain)
    {
        auto* prm = p->apvts.getParameter (id);
        jassert (prm != nullptr);
        prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
    }
    float get (const char* id) { return p->apvts.getRawParameterValue (id)->load(); }
    void prepare() { p->prepareToPlay (fs, kBlock); }
};

using Signal = std::function<float (double t)>;
using MidiAt = std::function<void (int block, juce::MidiBuffer&)>;

// Runs the processor; returns the stereo output. perBlock (optional) is called after each block.
juce::AudioBuffer<float> run (Plugin& pl, double seconds, const Signal& sig, const MidiAt& midi = nullptr,
                              const std::function<void (int)>& perBlock = nullptr)
{
    const int blocks = (int) (seconds * fs / kBlock);
    juce::AudioBuffer<float> out (2, blocks * kBlock), buf (2, kBlock);
    for (int b = 0; b < blocks; ++b)
    {
        pl.ph.time = b * kBlock / fs;
        for (int i = 0; i < kBlock; ++i)
        {
            const float v = sig ((b * kBlock + i) / fs);
            buf.setSample (0, i, v); buf.setSample (1, i, v);
        }
        juce::MidiBuffer mb;
        if (midi) midi (b, mb);
        pl.p->processBlock (buf, mb);
        for (int ch = 0; ch < 2; ++ch) out.copyFrom (ch, b * kBlock, buf, ch, 0, kBlock);
        if (perBlock) perBlock (b);
    }
    return out;
}

// Harmonic "voice": f0 at midi, 8 harmonics with a vowel-like tilt.
Signal voiceAt (double midi, double gain = 0.15)
{
    return [midi, gain] (double t)
    {
        const double f = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0);
        double s = 0.0;
        for (int k = 1; k <= 8; ++k) s += std::sin (2.0 * kPi * f * k * t + 0.3 * k) / k;
        const double env = juce::jmin (1.0, t / 0.02);
        return (float) (gain * env * s);
    };
}

// Deterministic band-limited noise (one-pole HP, two one-pole LPs), roughly rmsWant.
std::vector<float> noiseBuf (double sec, double hpHz, double lpHz, double rmsWant, int seed)
{
    juce::Random r (seed);
    std::vector<float> x ((size_t) (sec * fs));
    const double ah = std::exp (-2.0 * kPi * hpHz / fs), al = std::exp (-2.0 * kPi * lpHz / fs);
    double hx = 0, hy = 0, l1 = 0, l2 = 0, e = 0;
    for (auto& v : x)
    {
        const double w = r.nextDouble() * 2.0 - 1.0;
        const double h = ah * (hy + w - hx); hx = w; hy = h;
        l1 = al * l1 + (1 - al) * h; l2 = al * l2 + (1 - al) * l1;
        v = (float) (lpHz > 0 ? l2 : h);
        e += (double) v * v;
    }
    const double g = rmsWant / std::sqrt (e / (double) x.size());
    for (size_t i = 0; i < x.size(); ++i)
    {
        const double ramp = juce::jmin (1.0, juce::jmin ((double) i, (double) (x.size() - 1 - i)) / (0.02 * fs));
        x[i] = (float) (x[i] * g * ramp);
    }
    return x;
}

double rmsOf (const juce::AudioBuffer<float>& b, int ch, double t0, double t1)
{
    const int a = (int) (t0 * fs), e = juce::jmin (b.getNumSamples(), (int) (t1 * fs));
    double s = 0;
    for (int i = a; i < e; ++i) s += (double) b.getSample (ch, i) * b.getSample (ch, i);
    return std::sqrt (s / juce::jmax (1, e - a));
}
double dB (double x) { return 20.0 * std::log10 (juce::jmax (1e-12, x)); }

// Spectrum of channel ch (or mid when ch < 0) over [t0, t0 + 0.68 s).
std::vector<float> spectrum (const juce::AudioBuffer<float>& b, int ch, double t0)
{
    const int order = 15, n = 1 << order;
    juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    const int s0 = (int) (t0 * fs);
    for (int i = 0; i < n && s0 + i < b.getNumSamples(); ++i)
    {
        const float x = ch < 0 ? 0.5f * (b.getSample (0, s0 + i) + b.getSample (1, s0 + i)) : b.getSample (ch, s0 + i);
        d[(size_t) i] = x * (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) n));
    }
    fft.performFrequencyOnlyForwardTransform (d.data());
    d.resize ((size_t) n / 2);
    return d;
}
const double kBinHz = fs / (1 << 15);
double hzOf (double midi) { return 440.0 * std::pow (2.0, (midi - 69.0) / 12.0); }

// Energy (dB) in +-35 cents around midi.
double bandDb (const std::vector<float>& sp, double midi)
{
    const double f = hzOf (midi);
    const int a = (int) (f * std::pow (2.0, -0.35 / 12.0) / kBinHz), e = (int) (f * std::pow (2.0, 0.35 / 12.0) / kBinHz) + 1;
    double s = 0;
    for (int k = a; k <= e; ++k) s += (double) sp[(size_t) k] * sp[(size_t) k];
    return 10.0 * std::log10 (s + 1e-20);
}
// Peak pitch (MIDI) within +-60 cents of midi.
double peakMidi (const std::vector<float>& sp, double midi)
{
    const double f = hzOf (midi);
    const int a = (int) (f * std::pow (2.0, -0.6 / 12.0) / kBinHz), e = (int) (f * std::pow (2.0, 0.6 / 12.0) / kBinHz) + 1;
    int best = a;
    for (int k = a; k <= e; ++k) if (sp[(size_t) k] > sp[(size_t) best]) best = k;
    const double y0 = sp[(size_t) best - 1], y1 = sp[(size_t) best], y2 = sp[(size_t) best + 1];
    const double off = 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2);
    return 69.0 + 12.0 * std::log2 ((best + off) * kBinHz / 440.0);
}

void snapshot (juce::Component& c, const juce::File& f)
{
    auto img = c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
    f.deleteFile();
    juce::FileOutputStream os (f); juce::PNGImageFormat png; png.writeImageToStream (img, os);
}

int paramIndex (PolyTuneProcessor& p, const juce::String& id) { return polytune::live::paramIndexOf (p, id); }

void clickTab (juce::Component& ed, const juce::String& text)
{
    for (auto* c : ed.getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*> (c))
            if (b->getButtonText() == text) { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
}

//==============================================================================
void testParameters()
{
    std::printf ("\n=== parameters ===\n");
    Plugin pl;
    struct Def { const char* id; float def; };
    const Def defs[] { { "breathProtect", 1 }, { "breathLevel", 0 }, { "deEss", 0 }, { "octaveGuard", 1 }, { "stabilizer", 0 },
                       { "liveMode", 0 }, { "harmSource", 0 }, { "h1Interval", 0 }, { "h2Interval", 0 }, { "h3Interval", 0 },
                       { "h4Interval", 0 }, { "h1Level", 0 }, { "h2Level", 0 }, { "h3Level", 0 }, { "h4Level", 0 },
                       { "h1Pan", -50 }, { "h2Pan", 50 }, { "h3Pan", -25 }, { "h4Pan", 25 }, { "dblCount", 0 },
                       { "dblSpread", 70 }, { "dblTight", 70 }, { "dblLevel", -6 }, { "stackHumanize", 0 },
                       { "harmMix", 100 }, { "leadLevel", 0 } };
    bool allOk = true;
    for (const auto& d : defs)
    {
        auto* prm = pl.p->apvts.getParameter (d.id);
        const bool ok = prm != nullptr && prm->isAutomatable() && std::abs (pl.get (d.id) - d.def) < 1e-4f;
        if (! ok) std::printf ("  bad parameter %s\n", d.id);
        allOk = allOk && ok;
    }
    check (allOk, "all 26 live-feature parameters exist, are automatable and have the documented defaults");
    auto range = [&pl] (const char* id) { auto r = pl.p->apvts.getParameterRange (id); return juce::String (r.start) + ".." + juce::String (r.end); };
    check (range ("breathLevel") == "-24..6" && range ("deEss") == "0..100" && range ("stabilizer") == "0..100"
           && range ("dblCount") == "0..8" && range ("leadLevel") == "-60..6" && range ("h1Pan") == "-100..100",
           "parameter ranges (Breath Level -24..+6 dB, De-ess 0..100 %, Stabilizer 0..100 ms, Doubles 0..8, Lead -60..+6 dB, Pan -100..100)");
    auto* iv = dynamic_cast<juce::AudioParameterChoice*> (pl.p->apvts.getParameter ("h1Interval"));
    check (iv != nullptr && iv->choices.size() == 16 && iv->choices[0] == "Off" && iv->choices[9] == "+3rd",
           "Harmony interval choices (Off, -2 Oct .. +2 Oct)");
}

//==============================================================================
void testBreath()
{
    std::printf ("\n=== Breath Protect / Breath Level / De-ess ===\n");
    // 0.0-0.5 vowel | 0.6-1.0 breath | 1.1-1.6 vowel | 1.7-2.1 sibilant | 2.2-2.6 vowel
    const auto breath = noiseBuf (0.4, 300.0, 2500.0, 0.03, 3);
    const auto sib = noiseBuf (0.4, 5000.0, 0.0, 0.03, 4);
    const Signal vow = voiceAt (57.3);
    Signal scene = [&] (double t) -> float
    {
        float v = 0.0f;
        if (t < 0.5 || (t > 1.1 && t < 1.6) || (t > 2.2 && t < 2.6))
        {
            const double t0 = t < 0.5 ? 0.0 : (t < 1.6 ? 1.1 : 2.2);
            const double env = juce::jmin (1.0, (t - t0) / 0.02, ((t0 + 0.5) - t) / 0.02);
            v += (float) env * vow (t);
        }
        if (t >= 0.6 && t < 1.0) v += breath[(size_t) ((t - 0.6) * fs) % breath.size()];
        if (t >= 1.7 && t < 2.1) v += sib[(size_t) ((t - 1.7) * fs) % sib.size()];
        return v;
    };
    for (int mode = 0; mode < 2; ++mode)
    {
        auto render = [&] (bool prot, float level, float deEss, float transpose)
        {
            Plugin pl;
            pl.set ("mode", (float) mode); pl.set ("retune", 0); pl.set ("transpose", transpose);
            pl.set ("breathProtect", prot ? 1.0f : 0.0f); pl.set ("breathLevel", level); pl.set ("deEss", deEss);
            pl.prepare();
            auto y = run (pl, 2.7, scene);
            const double L = pl.p->getLatencySamples() / fs;
            struct R { juce::AudioBuffer<float> y; double L; } r { y, L };
            return r;
        };
        const char* name = mode == 0 ? "Mono" : "Poly";
        auto base = render (true, 0, 0, 0);
        auto lower = render (true, -12, 0, 0);
        auto ess = render (true, 0, 100, 0);
        auto off = render (false, -12, 100, 0);
        const double L = base.L, e = 0.06;
        auto seg = [&] (const juce::AudioBuffer<float>& y, double a, double b) { return dB (rmsOf (y, 0, a + L + e, b + L - e)); };
        const double gBr = seg (lower.y, 0.6, 1.0) - seg (base.y, 0.6, 1.0);
        const double gVo = seg (lower.y, 1.1, 1.6) - seg (base.y, 1.1, 1.6);
        const double gSi = seg (ess.y, 1.7, 2.1) - seg (base.y, 1.7, 2.1);
        const double gSiBr = seg (ess.y, 0.6, 1.0) - seg (base.y, 0.6, 1.0);
        const double gOffBr = seg (off.y, 0.6, 1.0) - seg (base.y, 0.6, 1.0);
        const double gOffSi = seg (off.y, 1.7, 2.1) - seg (base.y, 1.7, 2.1);
        std::printf ("  %s: Breath Level -12: breath %.2f dB, vowel %.2f dB; De-ess 100: sibilant %.2f dB, breath %.2f dB; protect off: %.2f / %.2f dB\n",
                     name, gBr, gVo, gSi, gSiBr, gOffBr, gOffSi);
        check (std::abs (gBr + 12.0) < 1.0 && std::abs (gVo) < 0.3, juce::String (name) + ": Breath Level -12 dB lowers breaths by 12 dB, vowels unchanged");
        check (gSi < -5.0 && gSi > -13.0 && std::abs (gSiBr) < 0.3, juce::String (name) + ": De-ess 100 % lowers sibilants (5..13 dB), breaths unchanged");
        check (std::abs (gOffBr) < 0.5 && std::abs (gOffSi) < 0.5, juce::String (name) + ": with Breath Protect off, Breath Level and De-ess do nothing");

        if (mode == 1)
        {
            // Protection keeps the breath unshifted even with Transpose +7: compare against the dry input.
            auto shiftedOn = render (true, 0, 0, 7);
            auto shiftedOff = render (false, 0, 0, 7);
            auto errTo = [&] (const juce::AudioBuffer<float>& y)
            {
                const int Ls = (int) std::lround (L * fs);
                double se = 0, sx = 0;
                for (int i = (int) ((0.6 + e) * fs); i < (int) ((1.0 - e) * fs); ++i)
                {
                    const double x = scene (i / fs), d = y.getSample (0, i + Ls) - x;
                    se += d * d; sx += x * x;
                }
                return dB (std::sqrt (se / sx));
            };
            const double eOn = errTo (shiftedOn.y), eOff = errTo (shiftedOff.y);
            std::printf ("  Poly, Transpose +7: breath error vs dry input: protect on %.1f dB, off %.1f dB\n", eOn, eOff);
            check (eOn < -30.0 && eOff > -10.0, "Poly: Breath Protect passes breaths unshifted under Transpose +7 (off: they get shifted)");
        }
    }
}

//==============================================================================
void testOctaveGuard()
{
    std::printf ("\n=== Octave Guard ===\n");
    // weak fundamental under a strong 2nd harmonic between 0.4 s and 1.6 s
    Signal weak = [] (double t)
    {
        double a1 = 1.0;
        if (t > 0.4 && t < 1.6)
        {
            const double u = juce::jmin (1.0, (t - 0.4) / 0.1), w = juce::jmin (1.0, (1.6 - t) / 0.1);
            a1 = 0.08 + 0.92 * (1.0 - juce::jmin (u, w));
        }
        const double f = hzOf (57.3);
        const double ph = f * t;   // (vibrato-free for an exact phase)
        double s = a1 * std::sin (2 * kPi * ph);
        for (int k = 2; k <= 10; ++k) s += (k == 2 ? 1.0 : 0.6 / k) * std::sin (2 * kPi * k * ph + 0.3 * k);
        return (float) (0.25 * s * juce::jmin (1.0, t / 0.02));
    };
    for (int mode = 0; mode < 2; ++mode)
    {
        double err[2] {};
        for (int g = 0; g < 2; ++g)
        {
            Plugin pl;
            pl.set ("mode", (float) mode); pl.set ("octaveGuard", (float) g); pl.set ("retune", 0);
            pl.prepare();
            const double L = pl.p->getLatencySamples() / fs;
            int bad = 0, n = 0;
            run (pl, 2.0, weak, nullptr, [&] (int b)
            {
                const double t = (b + 1) * kBlock / fs - (L > 0.05 ? 0.5 * L : 0.0);
                if (t < 0.5 || t > 1.5) return;
                const int k = pl.p->meterCount.load();
                bool wrong = false, any = false;
                for (int i = 0; i < k; ++i)
                {
                    const float d = pl.p->meterDetected[(size_t) i].load();
                    if (! std::isfinite (d)) continue;
                    any = true;
                    if (std::abs (d - 57.3f) > 6.0f) wrong = true;
                }
                if (any) { ++n; if (wrong) ++bad; }
            });
            err[g] = n ? (double) bad / n : 1.0;
        }
        const char* name = mode == 0 ? "Mono" : "Poly";
        std::printf ("  %s: octave-error blocks: guard off %.1f %%, on %.1f %%\n", name, 100 * err[0], 100 * err[1]);
        check (err[1] < 0.02 && err[0] > err[1] + 0.05, juce::String (name) + ": Octave Guard parameter removes the octave errors");
    }
}

//==============================================================================
void testStabilizer()
{
    std::printf ("\n=== Stabilizer ===\n");
    // wobbling around the C4 / C#4 boundary (60.48 +- 0.25 st at 6 Hz), chromatic scale
    Signal wob = [] (double t)
    {
        static double ph = 0, lastT = -1;
        if (t < lastT) ph = 0;
        lastT = t;
        const double m = 60.48 + 0.25 * std::sin (2 * kPi * 6.0 * t);
        ph += hzOf (m) / fs;
        double s = 0;
        for (int k = 1; k <= 6; ++k) s += std::sin (2 * kPi * k * ph) / k;
        return (float) (0.15 * s);
    };
    int changes[3] {};
    const float ms[3] { 0.0f, 20.0f, 100.0f };
    for (int i = 0; i < 3; ++i)
    {
        Plugin pl;
        pl.set ("mode", 0); pl.set ("scale", 0); pl.set ("retune", 0); pl.set ("stabilizer", ms[i]);
        pl.prepare();
        float last = NAN;
        run (pl, 2.5, wob, nullptr, [&] (int b)
        {
            if (b * kBlock / fs < 0.4 || pl.p->meterCount.load() < 1) return;
            const float tg = std::round (pl.p->meterTarget[0].load());
            if (! std::isfinite (tg)) return;
            if (std::isfinite (last) && std::abs (tg - last) > 0.5f) ++changes[i];
            last = tg;
        });
    }
    std::printf ("  target note changes in 2.1 s: stabilizer 0 ms: %d, 20 ms: %d, 100 ms: %d\n", changes[0], changes[1], changes[2]);
    check (changes[0] >= 10 && changes[2] <= 1 && changes[1] <= changes[0], "Stabilizer holds the target note on a wobbling voice (0 ms flips, 100 ms holds)");
}

//==============================================================================
void testLiveMode()
{
    std::printf ("\n=== Ultra-Low Latency (live mode) ===\n");
    Plugin pl;
    pl.set ("mode", 0); pl.set ("liveMode", 0);
    pl.prepare();
    juce::AudioBuffer<float> b (2, kBlock); b.clear(); juce::MidiBuffer m;
    pl.p->processBlock (b, m);
    const int studio = pl.p->getLatencySamples();
    pl.set ("liveMode", 1); pl.p->processBlock (b, m);
    const int live = pl.p->getLatencySamples();
    pl.set ("mode", 1); pl.p->processBlock (b, m);
    const int poly = pl.p->getLatencySamples();
    std::printf ("  reported latency: studio %d smp (%.1f ms), live %d smp (%.1f ms), poly with live on %d smp\n",
                 studio, 1000.0 * studio / fs, live, 1000.0 * live / fs, poly);
    check (studio == 1056 && live == 288, "Mono: setLatencySamples reports 22 ms, 6 ms with Ultra-Low Latency on");
    check (poly == 4095 || poly == 2047, "Ultra-Low Latency applies to Mono mode only (Poly keeps its latency)");

    // The real delay equals the reported one: an unvoiced click train and a voiced tone onset.
    auto delayOf = [] (int liveOn, bool voiced) -> std::pair<int, int>
    {
        Plugin q;
        q.set ("mode", 0); q.set ("liveMode", (float) liveOn); q.set ("retune", 0); q.set ("breathProtect", 0);
        q.prepare();
        const auto nz = noiseBuf (0.3, 300, 6000, 0.05, 9);
        const Signal v = voiceAt (57.0);
        Signal s = [&] (double t) -> float
        {
            if (t < 0.5) return 0.0f;
            if (voiced) return v (t - 0.5);
            return t < 0.8 ? nz[(size_t) ((t - 0.5) * fs)] : 0.0f;
        };
        auto y = run (q, 1.2, s);
        // cross-correlation lag of the output against the input
        int best = 0; double bv = -1;
        for (int lag = 0; lag < 2000; ++lag)
        {
            double c = 0;
            for (int i = (int) (0.5 * fs); i < (int) (0.75 * fs); i += 2) c += (double) s (i / fs) * y.getSample (0, i + lag);
            if (c > bv) { bv = c; best = lag; }
        }
        return { best, q.p->getLatencySamples() };
    };
    for (int l = 0; l < 2; ++l)
    {
        const auto un = delayOf (l, false);
        const auto vo = delayOf (l, true);
        std::printf ("  %s: unvoiced delay %d smp, voiced delay %d smp, reported %d smp\n", l ? "live" : "studio", un.first, vo.first, un.second);
        check (un.first == un.second, juce::String (l ? "live" : "studio") + ": measured unvoiced delay equals the reported latency");
        // a periodic tone correlates at multiples of its period: compare modulo the period
        const int P = (int) std::lround (fs / hzOf (57.0));
        int d = (vo.first - vo.second) % P; if (d > P / 2) d -= P; if (d < -P / 2) d += P;
        check (std::abs (d) <= 48, juce::String (l ? "live" : "studio") + ": voiced output lines up with the reported latency (within 1 ms)");
    }
}

//==============================================================================
void testHarmony()
{
    std::printf ("\n=== Harmony / doubles ===\n");
    const Signal lead = voiceAt (60.0);   // C4, C major
    auto render = [&] (const std::function<void (Plugin&)>& setup, const MidiAt& midi = nullptr)
    {
        Plugin pl;
        pl.set ("mode", 0); pl.set ("key", 0); pl.set ("scale", 1); pl.set ("retune", 0);
        setup (pl);
        pl.prepare();
        return run (pl, 2.0, lead, midi);
    };
    const double t0 = 1.0;
    auto none = render ([] (Plugin&) {});
    const auto spNone = spectrum (none, -1, t0);

    struct VCase { int voice; int interval; double midi; const char* name; };
    const VCase cases[] { { 1, 9, 64.0, "+3rd" }, { 2, 11, 67.0, "+5th" }, { 3, 5, 55.0, "-4th" }, { 4, 3, 52.0, "-6th" } };
    for (const auto& c : cases)
    {
        const juce::String id = "h" + juce::String (c.voice) + "Interval";
        auto y = render ([&] (Plugin& p) { p.set (id.toRawUTF8(), (float) c.interval); });
        const auto sp = spectrum (y, -1, t0);
        const double gain = bandDb (sp, c.midi) - bandDb (spNone, c.midi), pm = peakMidi (sp, c.midi);
        std::printf ("  voice %d %s: %.2f (want %.0f), +%.1f dB over no harmony\n", c.voice, c.name, pm, c.midi, gain);
        check (gain > 25.0 && std::abs (pm - c.midi) < 0.1, "Harmony " + juce::String (c.voice) + " Interval " + c.name + " sings " + juce::String (c.midi, 0));
    }
    // Level, pan, mix, lead level on voice 1 (+3rd = E4)
    auto v1 = [&] (float level, float pan, float mix, float leadDb)
    {
        return render ([=] (Plugin& p) { p.set ("h1Interval", 9); p.set ("h1Level", level); p.set ("h1Pan", pan); p.set ("harmMix", mix); p.set ("leadLevel", leadDb); });
    };
    const auto ref = v1 (0, 0, 100, 0);
    const auto spRef = spectrum (ref, -1, t0);
    {
        const auto y = v1 (-12, 0, 100, 0);
        const double d = bandDb (spectrum (y, -1, t0), 64.0) - bandDb (spRef, 64.0);
        const double dl = bandDb (spectrum (y, -1, t0), 60.0) - bandDb (spRef, 60.0);
        std::printf ("  Harmony 1 Level -12: voice %.2f dB, lead %.2f dB\n", d, dl);
        check (std::abs (d + 12.0) < 1.0 && std::abs (dl) < 0.3, "Harmony 1 Level sets the voice level only");
    }
    {
        const auto y = v1 (0, -100, 100, 0);
        const double l = bandDb (spectrum (y, 0, t0), 64.0), r = bandDb (spectrum (y, 1, t0), 64.0);
        const auto c = v1 (0, 0, 100, 0);
        const double lc = bandDb (spectrum (c, 0, t0), 64.0), rc = bandDb (spectrum (c, 1, t0), 64.0);
        std::printf ("  Harmony 1 Pan -100: L-R %.1f dB (centre %.1f dB)\n", l - r, lc - rc);
        check (l - r > 30.0 && std::abs (lc - rc) < 0.5, "Harmony 1 Pan moves the voice (hard left vs centre)");
    }
    {
        const auto y = v1 (0, 0, 50, 0);
        const double d = bandDb (spectrum (y, -1, t0), 64.0) - bandDb (spRef, 64.0);
        const auto z = v1 (0, 0, 0, 0);
        const double dz = bandDb (spectrum (z, -1, t0), 64.0) - bandDb (spRef, 64.0);
        std::printf ("  Harmony Mix 50 %%: %.2f dB, 0 %%: %.1f dB\n", d, dz);
        check (std::abs (d + 6.02) < 0.5 && dz < -40.0, "Harmony Mix scales the harmony bus (50 % = -6 dB, 0 % = off)");
    }
    {
        const auto y = v1 (0, 0, 100, -60);
        const auto sp = spectrum (y, -1, t0);
        const double dl = bandDb (sp, 60.0) - bandDb (spRef, 60.0), dv = bandDb (sp, 64.0) - bandDb (spRef, 64.0);
        const auto h = v1 (0, 0, 100, -6);
        const double dl6 = bandDb (spectrum (h, -1, t0), 60.0) - bandDb (spRef, 60.0);
        std::printf ("  Lead Level -60: lead %.1f dB, harmony %.2f dB; Lead Level -6: lead %.2f dB\n", dl, dv, dl6);
        check (dl < -40.0 && std::abs (dv) < 0.3 && std::abs (dl6 + 6.0) < 0.5, "Lead Level sets the lead only (harmony unchanged)");
    }
    // Harmony Source = MIDI Notes: held G4 -> voice at G4; nothing without notes.
    {
        auto withNote = render ([] (Plugin& p) { p.set ("harmSource", 1); },
                                [] (int b, juce::MidiBuffer& m) { if (b == 10) m.addEvent (juce::MidiMessage::noteOn (1, 67, (juce::uint8) 100), 0); });
        auto noNote = render ([] (Plugin& p) { p.set ("harmSource", 1); });
        const double g = bandDb (spectrum (withNote, -1, t0), 67.0) - bandDb (spectrum (noNote, -1, t0), 67.0);
        const double pm = peakMidi (spectrum (withNote, -1, t0), 67.0);
        std::printf ("  Harmony Source MIDI: held G4 -> %.2f, +%.1f dB over no note\n", pm, g);
        check (g > 25.0 && std::abs (pm - 67.0) < 0.1, "Harmony Source MIDI Notes: a held note becomes a harmony voice at that pitch");
    }
    // Doubles: count, level, spread, tightness (lead muted so only the doubles are measured).
    auto dbl = [&] (float count, float spread, float tight, float level)
    {
        return render ([=] (Plugin& p) { p.set ("dblCount", count); p.set ("dblSpread", spread); p.set ("dblTight", tight);
                                          p.set ("dblLevel", level); p.set ("leadLevel", -60); });
    };
    {
        const auto zero = dbl (0, 70, 70, -6), one = dbl (1, 70, 70, -6), four = dbl (4, 70, 70, -6), four12 = dbl (4, 70, 70, -18);
        auto pw = [&] (const juce::AudioBuffer<float>& y) { return dB (std::hypot (rmsOf (y, 0, 1.0, 1.9), rmsOf (y, 1, 1.0, 1.9))); };
        std::printf ("  doubles power: 0: %.1f dB, 1: %.1f dB, 4: %.1f dB, 4 at -18 dB: %.1f dB\n", pw (zero), pw (one), pw (four), pw (four12));
        check (pw (one) - pw (zero) > 30.0, "Doubles 1 adds a double voice");
        check (pw (four) - pw (one) > 4.0 && pw (four) - pw (one) < 8.0, "Doubles 4 = four voices (about +6 dB of power over one)");
        check (std::abs (pw (four) - pw (four12) - 12.0) < 1.0, "Double Level sets the doubles level");
        const auto narrow = dbl (4, 0, 70, -6), wide = dbl (4, 100, 70, -6);
        auto side = [] (const juce::AudioBuffer<float>& y)
        {
            double s = 0, m = 0;
            for (int i = (int) (1.0 * fs); i < (int) (1.9 * fs); ++i)
            {
                const double l = y.getSample (0, i), r = y.getSample (1, i);
                s += (l - r) * (l - r); m += (l + r) * (l + r);
            }
            return 10.0 * std::log10 (s / m + 1e-20);
        };
        std::printf ("  side / mid: spread 0 %%: %.1f dB, 100 %%: %.1f dB\n", side (narrow), side (wide));
        check (side (narrow) < -40.0 && side (wide) > -15.0, "Double Spread widens the doubles (0 % = mono, 100 % = wide)");
        // tightness: onset of the doubles relative to the input (larger, looser delays when loose)
        auto onset = [] (const juce::AudioBuffer<float>& y)
        {
            double e = 0;
            for (int i = 0; i < y.getNumSamples(); ++i)
            {
                e = 0.995 * e + 0.005 * (double) y.getSample (0, i) * y.getSample (0, i);
                if (std::sqrt (e) > 0.01) return i / fs;
            }
            return 99.0;
        };
        auto spreadOf = [] (const juce::AudioBuffer<float>& y)
        {
            // pitch spread of the doubles: width of the energy around the 6th harmonic of C4 (cents;
            // a high harmonic so the FFT resolves a few cents)
            const auto sp = spectrum (y, -1, 1.0);
            const double f = 6.0 * hzOf (60.0);
            double s0 = 0, s1 = 0, s2 = 0;
            for (int k = (int) (f * 0.97 / kBinHz); k <= (int) (f * 1.03 / kBinHz); ++k)
            {
                const double c = 1200.0 * std::log2 (k * kBinHz / f), w = (double) sp[(size_t) k] * sp[(size_t) k];
                s0 += w; s1 += w * c; s2 += w * c * c;
            }
            const double mu = s1 / s0;
            return std::sqrt (juce::jmax (0.0, s2 / s0 - mu * mu));
        };
        const auto tight = dbl (8, 70, 100, -6), loose = dbl (8, 70, 0, -6);
        std::printf ("  Double Tightness 100 / 0: onset %.1f / %.1f ms, pitch spread %.1f / %.1f cents\n",
                     1000 * onset (tight), 1000 * onset (loose), spreadOf (tight), spreadOf (loose));
        check (spreadOf (loose) > spreadOf (tight) + 2.0, "Double Tightness: loose doubles are detuned further than tight ones");
    }
    // Stack Humanize: the harmony voice's pitch drifts (per 0.1 s windows) with humanize on.
    {
        auto drift = [&] (float hum)
        {
            const auto y = render ([=] (Plugin& p) { p.set ("h1Interval", 9); p.set ("stackHumanize", hum); p.set ("leadLevel", -60); });
            // track E4 with short FFTs
            const int order = 13, n = 1 << order;
            juce::dsp::FFT fft (order);
            std::vector<double> pts;
            for (double t = 0.4; t + n / fs < 2.0; t += 0.1)
            {
                std::vector<float> d ((size_t) n * 2, 0.0f);
                const int s0 = (int) (t * fs);
                for (int i = 0; i < n; ++i) d[(size_t) i] = 0.5f * (y.getSample (0, s0 + i) + y.getSample (1, s0 + i)) * (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) n));
                fft.performFrequencyOnlyForwardTransform (d.data());
                const double bin = fs / n;
                int best = (int) (300 / bin);
                for (int k = (int) (300 / bin); k < (int) (360 / bin); ++k) if (d[(size_t) k] > d[(size_t) best]) best = k;
                const double a = d[(size_t) best - 1], c = d[(size_t) best], e = d[(size_t) best + 1];
                pts.push_back (1200.0 * std::log2 ((best + 0.5 * (a - e) / (a - 2 * c + e)) * bin / hzOf (64.0)));
            }
            double mn = 1e9, mx = -1e9;
            for (double v : pts) { mn = juce::jmin (mn, v); mx = juce::jmax (mx, v); }
            return mx - mn;
        };
        const double d0 = drift (0), d1 = drift (100);
        std::printf ("  Stack Humanize: pitch range of the harmony voice: 0 %%: %.1f cents, 100 %%: %.1f cents\n", d0, d1);
        check (d0 < 3.0 && d1 > d0 + 4.0, "Stack Humanize makes the harmony voice drift in pitch");
    }
}

//==============================================================================
void testMidiLearnAndScenes()
{
    std::printf ("\n=== MIDI Learn / scenes ===\n");
    Plugin pl;
    pl.prepare();
    auto& p = *pl.p;
    const int retune = paramIndex (p, "retune");
    auto send = [&] (const juce::MidiMessage& m)
    {
        juce::AudioBuffer<float> b (2, kBlock); b.clear();
        juce::MidiBuffer mb; mb.addEvent (m, 0);
        p.processBlock (b, mb);
        p.handleAsyncControl();   // what the processor's 30 Hz timer does
    };
    auto norm = [&] (const char* id) { return p.apvts.getParameter (id)->getValue(); };

    // via the right-click menu the editor shows
    auto menu = polytune::live::learnMenu (p, "retune");
    bool hasLearn = false;
    for (juce::PopupMenu::MenuItemIterator it (menu); it.next();) hasLearn |= it.getItem().text == "MIDI Learn";
    check (hasLearn, "right-click menu offers MIDI Learn");
    polytune::live::applyLearnMenu (p, "retune", polytune::live::kMenuLearn);
    check (p.midiLearnTarget() == retune, "MIDI Learn arms the parameter");
    send (juce::MidiMessage::controllerEvent (1, 21, 127));
    check (p.ccForParam (retune) == 21 && p.midiLearnTarget() == -1, "the next CC (21) is learned");
    check (std::abs (norm ("retune") - 1.0f) < 1e-6f, "the learning CC value is applied (127 -> max)");
    send (juce::MidiMessage::controllerEvent (1, 21, 0));
    check (norm ("retune") < 1e-6f, "CC 21 = 0 moves Retune Speed to its minimum");
    send (juce::MidiMessage::controllerEvent (1, 21, 64));
    check (std::abs (norm ("retune") - 64.0f / 127.0f) < 1e-4f, "CC 21 = 64 moves Retune Speed to mid range");
    send (juce::MidiMessage::controllerEvent (1, 22, 0));
    check (std::abs (norm ("retune") - 64.0f / 127.0f) < 1e-4f, "an unmapped CC does nothing");

    // a toggle and a combo box can be learned too
    p.startMidiLearn (paramIndex (p, "octaveGuard"));
    send (juce::MidiMessage::controllerEvent (1, 30, 0));
    check (pl.get ("octaveGuard") < 0.5f, "a learned CC switches a toggle (Octave Guard off)");
    p.startMidiLearn (paramIndex (p, "h1Interval"));
    send (juce::MidiMessage::controllerEvent (1, 31, 127));
    check ((int) pl.get ("h1Interval") == 15, "a learned CC selects a choice (Harmony 1 Interval +2 Oct)");

    // mappings are saved with the project and come back on load
    juce::MemoryBlock state;
    p.getStateInformation (state);
    {
        Plugin q; q.prepare();
        q.p->setStateInformation (state.getData(), (int) state.getSize());
        q.p->handleAsyncControl();
        check (q.p->ccForParam (retune) == 21 && q.p->ccForParam (paramIndex (*q.p, "octaveGuard")) == 30,
               "MIDI mappings are restored with the plugin state");
        juce::AudioBuffer<float> b (2, kBlock); b.clear();
        juce::MidiBuffer mb; mb.addEvent (juce::MidiMessage::controllerEvent (1, 21, 0), 0);
        q.p->processBlock (b, mb); q.p->handleAsyncControl();
        check (q.p->apvts.getParameter ("retune")->getValue() < 1e-6f, "a restored mapping works");
    }
    // Clear MIDI
    polytune::live::applyLearnMenu (p, "retune", polytune::live::kMenuClear);
    send (juce::MidiMessage::controllerEvent (1, 21, 127));
    check (p.ccForParam (retune) == -1 && norm ("retune") < 0.6f, "Clear MIDI removes the mapping");

    // Scenes
    pl.set ("retune", 50); pl.set ("h1Interval", 9); pl.set ("stabilizer", 30);
    p.saveScene (2);
    pl.set ("retune", 200); pl.set ("h1Interval", 0); pl.set ("stabilizer", 0);
    check (p.hasScene (2) && ! p.hasScene (3), "scene 3 saved");
    send (juce::MidiMessage::programChange (1, 2));
    check (std::abs (pl.get ("retune") - 50.0f) < 0.5f && (int) pl.get ("h1Interval") == 9 && std::abs (pl.get ("stabilizer") - 30.0f) < 0.1f,
           "MIDI program change 3 recalls scene 3");
    send (juce::MidiMessage::programChange (1, 5));
    check (std::abs (pl.get ("retune") - 50.0f) < 0.5f, "program change of an empty scene changes nothing");
    p.getStateInformation (state);
    {
        Plugin q; q.prepare();
        q.p->setStateInformation (state.getData(), (int) state.getSize());
        q.set ("retune", 300);
        juce::AudioBuffer<float> b (2, kBlock); b.clear();
        juce::MidiBuffer mb; mb.addEvent (juce::MidiMessage::programChange (1, 2), 0);
        q.p->processBlock (b, mb); q.p->handleAsyncControl();
        check (std::abs (q.get ("retune") - 50.0f) < 0.5f, "scenes are saved with the plugin state");
    }

    // Editor: every control on the AUTO-TUNE and HARMONY pages is MIDI-learnable; scene menu works
    {
        std::unique_ptr<juce::AudioProcessorEditor> ed (p.createEditor());
        auto* pe = dynamic_cast<PolyTuneEditor*> (ed.get());
        int sliders = 0, learnable = 0, buttons = 0, learnButtons = 0;
        std::function<void (juce::Component&)> walk = [&] (juce::Component& c)
        {
            for (auto* ch : c.getChildren())
            {
                if (dynamic_cast<NoteEditorPanel*> (ch) != nullptr) continue;   // the note editor has its own controls
                if (auto* s = dynamic_cast<juce::Slider*> (ch))
                {
                    ++sliders;
                    if (auto* ls = dynamic_cast<polytune::live::LearnSlider*> (s)) if (paramIndex (p, ls->learnParamId()) >= 0) ++learnable;
                }
                if (auto* t = dynamic_cast<juce::ToggleButton*> (ch))
                {
                    ++buttons;
                    if (auto* lt = dynamic_cast<polytune::live::LearnToggle*> (t)) if (paramIndex (p, lt->learnParamId()) >= 0) ++learnButtons;
                }
                walk (*ch);
            }
        };
        walk (*ed);
        std::printf ("  editor: %d / %d knobs and %d / %d switches are MIDI-learnable\n", learnable, sliders, learnButtons, buttons);
        check (sliders > 30 && learnable == sliders && buttons >= 8 && learnButtons == buttons, "every knob and switch (AUTO-TUNE, HARMONY) has MIDI Learn");
        pe->applyScenesMenu (101 + 4);   // "Save scene 5"
        check (p.hasScene (4), "SCENES menu: Save scene 5");
        pl.set ("retune", 10);
        pe->applyScenesMenu (1 + 2);     // "Recall scene 3"
        check (std::abs (pl.get ("retune") - 50.0f) < 0.5f, "SCENES menu: Recall scene 3");
    }
}

//==============================================================================
void testKeyDetection (const juce::File& out)
{
    std::printf ("\n=== Pitch heatmap / DETECT KEY ===\n");
    Plugin pl;
    pl.set ("mode", 0); pl.set ("key", 0); pl.set ("scale", 0);
    pl.prepare();
    // a melody in D major with D, F#, A emphasised
    static const double mel[] { 62, 64, 66, 67, 69, 71, 73, 74, 69, 66, 62, 66, 69, 62, 71, 67, 64, 66, 69, 62 };
    Signal sing = [] (double t)
    {
        static double ph = 0, lastT = -1;
        if (t < lastT) ph = 0;
        lastT = t;
        const int i = (int) (t / 0.25) % 20;
        const double u = std::fmod (t, 0.25);
        ph += hzOf (mel[i]) / fs;
        double s = 0;
        for (int k = 1; k <= 6; ++k) s += std::sin (2 * kPi * k * ph) / k;
        const double env = juce::jmin (1.0, u / 0.01, (0.25 - u) / 0.01);
        return (float) (0.15 * env * s);
    };
    run (pl, 5.0, sing);
    float total = 0; int top = 0;
    for (int i = 0; i < 12; ++i) { total += pl.p->pitchHist[(size_t) i].load(); if (pl.p->pitchHist[(size_t) i].load() > pl.p->pitchHist[(size_t) top].load()) top = i; }
    float outOfKey = 0;
    for (int pc : { 0, 3, 5, 8, 10 }) outOfKey += pl.p->pitchHist[(size_t) pc].load();
    std::printf ("  heatmap: %.2f s voiced, most sung pitch class %d, out-of-key share %.1f %%\n", total, top, 100 * outOfKey / juce::jmax (1e-6f, total));
    check (total > 3.5f && (top == 2 || top == 6 || top == 9) && outOfKey < 0.03f * total, "pitch heatmap accumulates the sung pitch classes");

    std::unique_ptr<juce::AudioProcessorEditor> ed (pl.p->createEditor());
    auto* pe = dynamic_cast<PolyTuneEditor*> (ed.get());
    ed->setSize (1120, 760);
    pe->detectKeyClicked();
    std::printf ("  DETECT KEY -> \"%s\"; Key %d, Scale %d\n", pe->keyResultText().toRawUTF8(), (int) pl.get ("key"), (int) pl.get ("scale"));
    check ((int) pl.get ("key") == 2 && (int) pl.get ("scale") == 1 && pe->keyResultText().startsWith ("D major"),
           "DETECT KEY sets Key = D, Scale = Major");
    snapshot (*ed, out.getChildFile ("live_autotune.png"));
    pe->showAdvanced (true);
    pe->refreshLiveUi();
    snapshot (*ed, out.getChildFile ("live_autotune_advanced.png"));
    pe->showAdvanced (false);

    // RESET clears the heatmap
    pl.p->resetPitchHistogram();
    run (pl, 0.5, [] (double) { return 0.0f; });   // silence (the engine's last frames may still count)
    float after = 0;
    for (auto& h : pl.p->pitchHist) after += h.load();
    std::printf ("  after RESET + 0.5 s of silence: %.3f s in the heatmap\n", after);
    check (after < 0.1f, "heatmap RESET clears it");
    // too little material: nothing is changed
    pl.set ("key", 5); pl.set ("scale", 0);
    pe->detectKeyClicked();
    check ((int) pl.get ("key") == 5 && (int) pl.get ("scale") == 0, "DETECT KEY with no material leaves Key / Scale alone");
}

void screenshots (const juce::File& out)
{
    Plugin pl;
    pl.set ("mode", 0); pl.set ("key", 0); pl.set ("scale", 1); pl.set ("h1Interval", 9); pl.set ("h2Interval", 11); pl.set ("dblCount", 2);
    pl.prepare();
    run (pl, 1.0, voiceAt (60.0));
    std::unique_ptr<juce::AudioProcessorEditor> ed (pl.p->createEditor());
    ed->setSize (1120, 760);
    clickTab (*ed, "HARMONY");
    // the voice pitch read-outs run on a timer: update them now
    if (auto* pe = dynamic_cast<PolyTuneEditor*> (ed.get())) pe->harmonyPage().refresh();
    snapshot (*ed, out.getChildFile ("live_harmony.png"));
    clickTab (*ed, "NOTE EDITOR");
    snapshot (*ed, out.getChildFile ("live_notes.png"));
    clickTab (*ed, "AUTO-TUNE");
    pl.set ("liveMode", 1);
    run (pl, 0.1, voiceAt (60.0));
    ed->repaint();
    snapshot (*ed, out.getChildFile ("live_autotune_lowlatency.png"));
    ed->setSize (1080, 680);
    snapshot (*ed, out.getChildFile ("live_autotune_min.png"));
    std::printf ("\nscreenshots written to %s\n", out.getFullPathName().toRawUTF8());
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    const juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("out");
    out.createDirectory();

    testParameters();
    testBreath();
    testOctaveGuard();
    testStabilizer();
    testLiveMode();
    testHarmony();
    testMidiLearnAndScenes();
    testKeyDetection (out);
    screenshots (out);

    std::printf ("\n%s (%d failures)\n", failures == 0 ? "ALL PASS" : "FAILURES", failures);
    return failures == 0 ? 0 : 1;
}
