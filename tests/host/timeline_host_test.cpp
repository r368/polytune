// End-to-end tests of the note editor's timeline features through the real PolyTuneProcessor:
//   D1 timing edits (moved / stretched notes played from the stored audio), A6 RENDER HQ,
//   A5 TRACKING, B4 edits follow a moved clip, B5 lock to beats (tempo change / tempo map),
//   D9 takes / comping (+ persistence, old formats), and editor screenshots of the new UI.
#include "../../src/plugin/PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "../../src/plugin/PluginEditor.h"
#include "../../src/plugin/NoteEditor.h"
#include "../../src/plugin/TimelineUi.h"
#include <cstdio>
#include <functional>

namespace pn = polytune::notes;

static constexpr double kFs = 48000.0;
static constexpr int kBlock = 512;
static const double kTwoPi = 6.283185307179586476925;

struct TLPlayHead : juce::AudioPlayHead
{
    double time = 0.0; bool playing = true, recording = false;
    std::function<double (double)> ppqOf;   // seconds -> quarter notes (empty = no musical position)
    std::function<double (double)> bpmOf;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setIsPlaying (playing); p.setIsRecording (recording); p.setTimeInSeconds (time);
        p.setTimeInSamples ((juce::int64) std::llround (time * kFs));
        if (ppqOf) { p.setPpqPosition (ppqOf (time)); p.setBpm (bpmOf (time)); }
        return p;
    }
};

using Sig = std::function<float (double)>;
using CheckFn = std::function<void (bool, const juce::String&)>;

static void setParam (PolyTuneProcessor& p, const char* id, float plain)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
}

static std::unique_ptr<PolyTuneProcessor> makeProc (TLPlayHead& ph, int mode, const juce::File& audioFolder)
{
    std::unique_ptr<PolyTuneProcessor> q (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    q->audioFolder = audioFolder;
    q->setPlayHead (&ph);
    setParam (*q, "mode", (float) mode); setParam (*q, "key", 0); setParam (*q, "scale", 1); setParam (*q, "retune", 0);
    q->prepareToPlay (kFs, kBlock);
    return q;
}

// What the plugin's 30 Hz timer does (no message loop runs in this test).
static void tick (PolyTuneProcessor& p)
{
    {
        std::lock_guard<std::mutex> l (p.sessionMutex);
        p.noteHooks.pump();
        if (p.noteHooks.capturing()) { const double t = p.playheadSeconds.load(); p.audioStore.ensure (t - 0.5, t + 6.0); }
    }
    p.pollNoteEditorJobs();
    p.pollTimelineFeatures();
}

// Plays [t0, t1) of `sig` (both channels) through the processor; `out` gets channel 0 of the output.
static void runPass (PolyTuneProcessor& p, TLPlayHead& ph, double t0, double t1, const Sig& sig, std::vector<float>* out = nullptr)
{
    juce::AudioBuffer<float> buf (2, kBlock); juce::MidiBuffer midi;
    const int64_t s0 = (int64_t) std::llround (t0 * kFs);
    const int blocks = (int) ((t1 - t0) * kFs / kBlock);
    if (out) out->assign ((size_t) blocks * kBlock, 0.0f);
    ph.playing = true;
    for (int b = 0; b < blocks; ++b)
    {
        ph.time = (double) (s0 + (int64_t) b * kBlock) / kFs;
        for (int i = 0; i < kBlock; ++i) { const float v = sig (ph.time + i / kFs); buf.setSample (0, i, v); buf.setSample (1, i, v); }
        p.processBlock (buf, midi);
        if (out) std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + kBlock, out->begin() + (long) b * kBlock);
        if (b % 4 == 0) tick (p);
    }
    std::lock_guard<std::mutex> l (p.sessionMutex);
    p.noteHooks.pump (true);
}

// Transport stopped at time t (one silent block), then the timer.
static void stopAt (PolyTuneProcessor& p, TLPlayHead& ph, double t)
{
    juce::AudioBuffer<float> buf (2, kBlock); buf.clear(); juce::MidiBuffer midi;
    ph.playing = false; ph.time = t;
    p.processBlock (buf, midi);
    tick (p);
}

static bool waitFor (PolyTuneProcessor& p, std::function<bool()> done, double seconds = 60.0)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    while (! done())
    {
        tick (p);
        if (juce::Time::getMillisecondCounterHiRes() - t0 > seconds * 1000.0) return false;
        juce::Thread::sleep (5);
    }
    tick (p);
    return true;
}

// ---- signals -----------------------------------------------------------------------------------------
static double ramp (double u, double len) { const double e = 0.005; return std::min (1.0, std::min (u, len - u) / e); }
// harmonic tone (6 partials) at midi over [a, b)
static float toneAt (double t, double a, double b, double midi, double gain = 0.15)
{
    if (t < a || t >= b) return 0.0f;
    const double f = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0), u = t - a;
    double s = 0.0;
    for (int k = 1; k <= 6; ++k) s += std::sin (kTwoPi * f * k * u) / k;
    return (float) (gain * ramp (u, b - a) * s);
}
// pure sine
static float sineAt (double t, double a, double b, double midi, double gain = 0.3)
{
    if (t < a || t >= b) return 0.0f;
    const double f = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0), u = t - a;
    return (float) (gain * ramp (u, b - a) * std::sin (kTwoPi * f * u));
}
// vowel-like harmonic tone (formant envelope)
static float vowelAt (double t, double a, double b, double midi, double gain = 0.12)
{
    if (t < a || t >= b) return 0.0f;
    const double f0 = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0), u = t - a;
    double s = 0.0;
    for (int k = 1; k * f0 < 6000.0; ++k)
    {
        const double fk = k * f0;
        const double env = std::exp (-std::pow ((fk - 700.0) / 300.0, 2.0)) + 0.6 * std::exp (-std::pow ((fk - 1200.0) / 400.0, 2.0))
                         + 0.25 * std::exp (-std::pow ((fk - 2600.0) / 600.0, 2.0)) + 0.05;
        s += env * std::sin (kTwoPi * fk * u + k * 0.7) / std::sqrt ((double) k);
    }
    return (float) (gain * ramp (u, b - a) * s);
}
// a phrase of 6 different notes starting at `at` (distinct material for clip matching), 3.4 s long
static float phraseAt (double t, double at)
{
    static const double m[] = { 60, 64, 62, 67, 65, 69 };
    const double u = t - at;
    if (u < 0.0 || u >= 3.4) return 0.0f;
    const int k = (int) (u / 0.55);
    if (k > 5) return 0.0f;
    return toneAt (u, k * 0.55, k * 0.55 + 0.5, m[k], 0.15);
}

// ---- measurements ---------------------------------------------------------------------------------------
static float pitchOf (const std::vector<float>& x, double t0, double at, float loHz, float hiHz, int order = 14)
{
    const int n = 1 << order; juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    const int64_t s0 = (int64_t) ((at - t0) * kFs);
    for (int i = 0; i < n; ++i)
    {
        const int64_t k = s0 + i;
        const float v = k >= 0 && k < (int64_t) x.size() ? x[(size_t) k] : 0.0f;
        d[(size_t) i] = v * (0.5f - 0.5f * std::cos (6.2831853f * i / n));
    }
    fft.performFrequencyOnlyForwardTransform (d.data());
    const float binHz = (float) kFs / n; int best = 1; float bv = 0;
    for (int k = (int) (loHz / binHz); k < (int) (hiHz / binHz); ++k) if (d[(size_t) k] > bv) { bv = d[(size_t) k]; best = k; }
    const float a = d[(size_t) best - 1], c = d[(size_t) best], e = d[(size_t) best + 1];
    const float off = 0.5f * (a - e) / (a - 2 * c + e);
    return 69.0f + 12.0f * std::log2 ((best + off) * binHz / 440.0f);
}

// First / last time (song seconds) where the 5 ms RMS of x exceeds thr, searched in [a, b].
static double onsetOf (const std::vector<float>& x, double t0, double a, double b, float thr, int latency, bool last = false)
{
    const int w = (int) (0.005 * kFs);
    double found = -1.0;
    for (int64_t i = (int64_t) ((a - t0) * kFs) + latency; i + w < (int64_t) x.size() && i < (int64_t) ((b - t0) * kFs) + latency; i += 24)
    {
        if (i < 0) continue;
        double s = 0.0;
        for (int k = 0; k < w; ++k) s += (double) x[(size_t) (i + k)] * x[(size_t) (i + k)];
        if (std::sqrt (s / w) > thr)
        {
            found = t0 + (double) (i - latency) / kFs;
            if (! last) return found;
        }
    }
    return found;
}

static float rmsOver (const std::vector<float>& x, double t0, double a, double b, int latency = 0)
{
    double s = 0.0; int n = 0;
    for (int64_t i = (int64_t) ((a - t0) * kFs) + latency; i < (int64_t) ((b - t0) * kFs) + latency; ++i)
        if (i >= 0 && i < (int64_t) x.size()) { s += (double) x[(size_t) i] * x[(size_t) i]; ++n; }
    return n > 0 ? (float) std::sqrt (s / n) : 0.0f;
}

// Energy outside +-bw Hz of the wanted lines / total, dB (Blackman-Harris, 65536 points). harmonics =
// true: every multiple of f is wanted (noise between the harmonics); false: only f (THD+N of a sine).
static double distortionDb (const float* y, double f, bool harmonics, double bw = 8.0)
{
    const int order = 16, n = 1 << order; juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    for (int i = 0; i < n; ++i)
    {
        const double w = 0.35875 - 0.48829 * std::cos (kTwoPi * i / n) + 0.14128 * std::cos (2 * kTwoPi * i / n) - 0.01168 * std::cos (3 * kTwoPi * i / n);
        d[(size_t) i] = (float) (y[i] * w);
    }
    fft.performFrequencyOnlyForwardTransform (d.data());
    double tot = 0.0, sig = 0.0;
    for (int k = 2; k < n / 2; ++k)
    {
        const double hz = k * kFs / n;
        if (hz > 12000.0) break;
        const double pw = (double) d[(size_t) k] * d[(size_t) k];
        tot += pw;
        const double h = harmonics ? std::round (hz / f) : 1.0;
        if (h >= 1.0 && std::abs (hz - h * f) < bw) sig += pw;
    }
    return 10.0 * std::log10 (std::max (1.0e-30, tot - sig) / tot);
}

static bool storeMatches (PolyTuneProcessor& p, const Sig& sig, double a, double b);

static const pn::Note* noteNear (const pn::NoteSession& s, double t, double tol = 0.15)
{
    const pn::Note* best = nullptr;
    for (const auto& n : s.notes())
        if (std::abs (n.start - t) < tol && (best == nullptr || std::abs (n.start - t) < std::abs (best->start - t))) best = &n;
    return best;
}

// =====================================================================================================
//  D1: timing edits
// =====================================================================================================
static void testTiming (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[D1 timing edits]\n");
    const Sig sig = [] (double t) { return toneAt (t, 1.0, 1.6, 60.0) + toneAt (t, 2.4, 3.0, 67.0); };
    TLPlayHead ph, phB;
    auto p = makeProc (ph, 0, out.getChildFile ("audio_tl_timing"));
    auto ref = makeProc (phB, 0, out.getChildFile ("audio_tl_timing_ref"));
    const int lat = p->getLatencySamples();
    runPass (*p, ph, 0.5, 3.5, sig);          // AUTO CAPTURE
    runPass (*ref, phB, 0.5, 3.5, sig);
    std::vector<float> base, moved, stretched, again, refOut;
    runPass (*p, ph, 0.5, 3.5, sig, &base);
    uint32_t idA = 0, idB = 0;
    double aStart = 0, aEnd = 0, bStart = 0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        if (auto* a = noteNear (s, 1.0)) { idA = a->id; aStart = a->start; aEnd = a->end; }
        if (auto* b = noteNear (s, 2.4)) { idB = b->id; bStart = b->start; }
        check (idA != 0 && idB != 0, "captured both notes (A " + juce::String (aStart, 3) + "-" + juce::String (aEnd, 3) + ", B " + juce::String (bStart, 3) + ")");
        check (s.moveTiming (idA, 0.100), "TIME tool: note A moved +100 ms");
        if (s.needsPublish()) s.publish();
    }
    p->updateStorePlayback (true);
    check (p->storePlanRegions() == 1 && p->getLatencySamples() == lat, "one region plays from the stored audio; latency unchanged ("
           + juce::String (p->getLatencySamples()) + " samples)");
    runPass (*p, ph, 0.5, 3.5, sig, &moved);
    const double onBase = onsetOf (base, 0.5, 0.8, 2.0, 0.03f, lat), onMoved = onsetOf (moved, 0.5, 0.8, 2.0, 0.03f, lat);
    const double offBase = onsetOf (base, 0.5, 0.8, 2.0, 0.03f, lat, true), offMoved = onsetOf (moved, 0.5, 0.8, 2.0, 0.03f, lat, true);
    const double onB0 = onsetOf (base, 0.5, 2.1, 3.2, 0.03f, lat), onB1 = onsetOf (moved, 0.5, 2.1, 3.2, 0.03f, lat);
    std::printf ("  onset A: %.4f -> %.4f s (end %.4f -> %.4f), onset B %.4f -> %.4f\n", onBase, onMoved, offBase, offMoved, onB0, onB1);
    check (std::abs (onBase - 1.0) < 0.006, "baseline: note A heard at 1.000 s after latency compensation (" + juce::String (onBase, 4) + ")");
    check (std::abs ((onMoved - onBase) - 0.100) < 0.004, "note moved +100 ms plays 100 ms later (" + juce::String ((onMoved - onBase) * 1000.0, 1) + " ms)");
    check (std::abs ((offMoved - offBase) - 0.100) < 0.006, "... and ends 100 ms later (" + juce::String ((offMoved - offBase) * 1000.0, 1) + " ms)");
    check (std::abs (onB1 - onB0) < 0.001, "the other note is unchanged");
    const float pm = pitchOf (moved, 0.5, 1.25 + lat / kFs, 200, 300);
    check (std::abs (pm - 60.0f) < 0.1f, "moved note keeps its pitch (" + juce::String (pm, 3) + ")");

    // stretch 1.5x
    double len = 0.0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        s.resetTiming (idA);
        const auto* a = s.findNote (idA);
        len = a->end - a->start;
        check (s.setTiming (idA, a->start, a->start + 1.5 * len), "TIME tool: note A stretched to 1.5x");
        if (s.needsPublish()) s.publish();
    }
    p->updateStorePlayback (true);
    runPass (*p, ph, 0.5, 3.5, sig, &stretched);
    const double on2 = onsetOf (stretched, 0.5, 0.8, 2.3, 0.03f, lat), off2 = onsetOf (stretched, 0.5, 0.8, 2.3, 0.03f, lat, true);
    const double d0 = offBase - onBase, d1 = off2 - on2;
    std::printf ("  duration %.4f -> %.4f s (x%.3f)\n", d0, d1, d1 / d0);
    check (std::abs (d1 / d0 - 1.5) < 0.03, "stretched 1.5x lasts 1.5x as long (x" + juce::String (d1 / d0, 3) + ")");
    const float p1 = pitchOf (stretched, 0.5, 1.15 + lat / kFs, 200, 300), p2 = pitchOf (stretched, 0.5, 1.55 + lat / kFs, 200, 300);
    std::printf ("  pitch during the stretched note %.3f / %.3f\n", p1, p2);
    check (std::abs (p1 - 60.0f) < 0.1f && std::abs (p2 - 60.0f) < 0.1f, "... at the same pitch (" + juce::String (p1, 3) + ", " + juce::String (p2, 3) + ")");
    {   // preview / offline render follow the timing too
        juce::AudioBuffer<float> r; int rate = 0;
        p->renderOffline (0.5, 3.0, r, rate);
        std::vector<float> rv (r.getReadPointer (0), r.getReadPointer (0) + r.getNumSamples());
        const double ron = onsetOf (rv, 0.5, 0.8, 2.3, 0.03f, 0), roff = onsetOf (rv, 0.5, 0.8, 2.3, 0.03f, 0, true);
        check (std::abs ((roff - ron) / d0 - 1.5) < 0.03, "offline render has the stretched note too (x" + juce::String ((roff - ron) / d0, 3) + ")");
    }

    // reset: bit identical to a processor that never had a timing edit
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        s.resetTiming (idA);
        if (s.needsPublish()) s.publish();
    }
    p->updateStorePlayback (true);
    check (p->storePlanRegions() == 0, "reset timing: no region left");
    // both processors start from the same engine state (prepareToPlay, as a host does) and get the same input
    p->prepareToPlay (kFs, kBlock);
    ref->prepareToPlay (kFs, kBlock);
    runPass (*p, ph, 0.5, 3.5, sig);
    runPass (*ref, phB, 0.5, 3.5, sig);
    runPass (*p, ph, 0.5, 3.5, sig, &again);
    runPass (*ref, phB, 0.5, 3.5, sig, &refOut);
    bool same = again.size() == refOut.size();
    for (size_t i = 0; same && i < again.size(); ++i) same = again[i] == refOut[i];
    if (! same)
    {
        size_t first = 0; float mx = 0.0f;
        for (size_t i = 0; i < std::min (again.size(), refOut.size()); ++i) { const float d = std::abs (again[i] - refOut[i]); if (d > 0.0f && first == 0) first = i; mx = std::max (mx, d); }
        std::printf ("  differs from %.4f s, max %.6f\n", 0.5 + (double) first / kFs, mx);
        std::lock_guard<std::mutex> l1 (p->sessionMutex), l2 (ref->sessionMutex);
        for (auto& n : p->noteHooks.session().notes()) std::printf ("  p   note %u %.4f-%.4f st %d ed %.3f\n", n.id, n.start, n.end, (int) n.state, n.editedPitch);
        for (auto& n : ref->noteHooks.session().notes()) std::printf ("  ref note %u %.4f-%.4f st %d ed %.3f\n", n.id, n.start, n.end, (int) n.state, n.editedPitch);
    }
    check (same, "without timing edits the output is bit identical to a processor that never had one");
}

// =====================================================================================================
//  A6: RENDER HQ
// =====================================================================================================
static void testHQ (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[A6 RENDER HQ]\n");
    struct Case { const char* name; int mode; bool sine; double midi; };
    const Case cases[] = { { "mono, sine C4 +3 st", 0, true, 60.0 }, { "mono, vowel A3 +3 st", 0, false, 57.0 },
                           { "poly, sine C4 +3 st", 1, true, 60.0 }, { "poly, vowel A3 +3 st", 1, false, 57.0 },
                           { "poly, vowel A2 -3 st", 1, false, 45.0 } };
    for (const auto& c : cases)
    {
        TLPlayHead ph;
        auto p = makeProc (ph, c.mode, out.getChildFile ("audio_tl_hq"));
        const double m = c.midi;
        const bool sine = c.sine;
        const Sig sig = [m, sine] (double t) { return sine ? sineAt (t, 0.5, 4.0, m) : vowelAt (t, 0.5, 4.0, m); };
        runPass (*p, ph, 0.0, 4.5, sig);
        const float shift = c.midi < 50 ? -3.0f : 3.0f;
        int edited = 0;
        {
            std::lock_guard<std::mutex> l (p->sessionMutex);
            auto& s = p->noteHooks.session();
            for (const auto& n : s.notes())
                if (std::abs (n.originalCentre - (float) m) < 0.5f && n.end - n.start > 1.0) { s.setEditedPitch (n.id, (float) m + shift); ++edited; }
            s.publish();
        }
        juce::AudioBuffer<float> a, b; int ra = 0, rb = 0;
        const bool okA = p->renderOffline (1.0, 3.0, a, ra);
        const bool okB = p->renderOfflineHQ (1.0, 3.0, b, rb);
        const double fo = 440.0 * std::pow (2.0, (m + shift - 69.0) / 12.0);
        const int off = (int) (0.2 * kFs);
        const double dA = distortionDb (a.getReadPointer (0) + off, fo, ! sine), dB = distortionDb (b.getReadPointer (0) + off, fo, ! sine);
        std::vector<float> av (a.getReadPointer (0), a.getReadPointer (0) + a.getNumSamples()), bv (b.getReadPointer (0), b.getReadPointer (0) + b.getNumSamples());
        const float pa = pitchOf (av, 1.0, 1.5, (float) (fo * 0.9), (float) (fo * 1.1), 15), pb = pitchOf (bv, 1.0, 1.5, (float) (fo * 0.9), (float) (fo * 1.1), 15);
        std::printf ("  %-22s %s: normal %6.1f dB, HQ %6.1f dB  (pitch %.3f / %.3f, want %.1f)\n", c.name, sine ? "THD+N" : "noise between harmonics", dA, dB, pa, pb, m + shift);
        check (okA && okB && edited == 1, juce::String (c.name) + ": note edited and both renders made");
        check (std::abs (pb - (float) (m + shift)) < 0.05f, juce::String (c.name) + ": HQ render has the edited pitch (" + juce::String (pb, 3) + ")");
        if (c.mode == 0) check (dB < dA - 6.0, juce::String (c.name) + ": HQ is cleaner by " + juce::String (dA - dB, 1) + " dB");
        else if (! sine && c.midi > 50) check (dB < dA - 3.0, juce::String (c.name) + ": HQ is cleaner by " + juce::String (dA - dB, 1) + " dB");
        else check (dB < dA + 4.0, juce::String (c.name) + ": HQ within 4 dB of normal (" + juce::String (dA - dB, 1) + " dB; both far below audibility)");
    }
}

// =====================================================================================================
//  A5: TRACKING
// =====================================================================================================
static void testTracking (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[A5 TRACKING]\n");
    TLPlayHead ph;
    auto p = makeProc (ph, 0, out.getChildFile ("audio_tl_tracking"));
    const Sig take1 = [] (double t) { return toneAt (t, 0.5, 3.5, 60.0); };
    runPass (*p, ph, 0.0, 4.0, take1);
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        for (const auto& n : s.notes()) if (std::abs (n.originalCentre - 60.0f) < 0.5f) s.setEditedPitch (n.id, 62.0f);
        s.publish();
    }
    const int latNormal = p->getLatencySamples();
    const Sig take2 = [] (double t) { return toneAt (t, 0.5, 3.5, 60.0) + toneAt (t, 0.5, 3.5, 76.0, 0.02); };   // a new performance
    std::vector<float> o;
    runPass (*p, ph, 0.0, 4.0, take2, &o);
    const float pOff = pitchOf (o, 0.0, 2.0 + latNormal / kFs, 230, 310);
    check (std::abs (pOff - 62.0f) < 0.1f, "tracking off: the earlier take's edit (+2 st) applies (" + juce::String (pOff, 3) + ")");

    setParam (*p, "tracking", 1);   // Tuned
    runPass (*p, ph, 0.0, 4.0, take2, &o);
    const int latTuned = p->getLatencySamples();
    const float pTuned = pitchOf (o, 0.0, 2.0 + latTuned / kFs, 230, 310);
    std::printf ("  latency normal %d, tuned tracking %d samples\n", latNormal, latTuned);
    check (std::abs (pTuned - 60.0f) < 0.1f, "TRACKING Tuned: the new performance is tuned, not given the old edit (" + juce::String (pTuned, 3) + ")");
    check (latTuned < latNormal && latTuned <= (int) (0.010 * kFs), "TRACKING Tuned: low latency (" + juce::String (latTuned) + " samples)");

    setParam (*p, "tracking", 2);   // Dry
    {
        juce::AudioBuffer<float> buf (2, kBlock); juce::MidiBuffer midi;
        ph.playing = true;
        bool exact = true;
        for (int b = 0; b < 200; ++b)
        {
            ph.time = 1.0 + b * kBlock / kFs;
            for (int i = 0; i < kBlock; ++i) { const float v = take2 (ph.time + i / kFs); buf.setSample (0, i, v); buf.setSample (1, i, 0.5f * v); }
            juce::AudioBuffer<float> in (buf);
            p->processBlock (buf, midi);
            for (int ch = 0; ch < 2 && exact; ++ch)
                for (int i = 0; i < kBlock; ++i) if (buf.getSample (ch, i) != in.getSample (ch, i)) { exact = false; break; }
        }
        check (exact && p->getLatencySamples() == 0, "TRACKING Dry: the input passes bit for bit, latency 0");
    }

    setParam (*p, "tracking", 1);
    setParam (*p, "trackWhen", 1);   // only while the DAW records
    ph.recording = false;
    runPass (*p, ph, 0.0, 4.0, take2, &o);
    const float pPlay = pitchOf (o, 0.0, 2.0 + p->getLatencySamples() / kFs, 230, 310);
    check (std::abs (pPlay - 62.0f) < 0.1f && p->getLatencySamples() == latNormal, "While DAW Records, playing back: edits apply, normal latency (" + juce::String (pPlay, 3) + ")");
    ph.recording = true;
    p->noteHooks.captureArmed = true;     // recording a new performance with CAPTURE on
    const Sig take3 = [] (double t) { return toneAt (t, 0.5, 3.5, 64.0); };
    runPass (*p, ph, 0.0, 4.0, take3, &o);
    p->noteHooks.captureArmed = false;
    const float pRec = pitchOf (o, 0.0, 2.0 + p->getLatencySamples() / kFs, 300, 360);
    check (std::abs (pRec - 64.0f) < 0.1f && p->getLatencySamples() < latNormal, "While DAW Records, recording: tuned, low latency (" + juce::String (pRec, 3) + ")");
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        bool has64 = false;
        for (const auto& n : p->noteHooks.session().notes()) if (std::abs (n.originalCentre - 64.0f) < 0.3f && n.end - n.start > 2.0) has64 = true;
        check (has64, "the new performance was captured while tracking (note at E4)");
    }
    ph.recording = false;
    setParam (*p, "tracking", 0);
    setParam (*p, "trackWhen", 0);
}

// =====================================================================================================
//  B4: edits follow a moved clip
// =====================================================================================================
static void testFollow (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[B4 follow clip moves]\n");
    TLPlayHead ph;
    auto p = makeProc (ph, 0, out.getChildFile ("audio_tl_follow"));
    const Sig clip0 = [] (double t) { return phraseAt (t, 1.0); };
    runPass (*p, ph, 0.0, 5.0, clip0);
    double s0 = 0.0; uint32_t id = 0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        if (auto* n = noteNear (s, 1.0 + 0.55)) { id = n->id; s0 = n->start; s.setEditedPitch (id, 65.0f); }
        s.publish();
    }
    check (id != 0, "captured the clip's notes; note 2 edited to F4");
    // the clip is moved 250 ms later in the DAW
    const Sig clip1 = [] (double t) { return phraseAt (t, 1.25); };
    runPass (*p, ph, 0.0, 6.0, clip1);
    waitFor (*p, [&] { return ! juce::String (p->noteJobStatus()).startsWith ("The DAW's audio"); }, 20.0);
    double s1 = 0.0; float ed = 0.0f;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        if (auto* n = p->noteHooks.session().findNote (id)) { s1 = n->start; ed = n->editedPitch; }
    }
    std::printf ("  status: %s\n  note 2 start %.4f -> %.4f\n", p->noteJobStatus().toRawUTF8(), s0, s1);
    check (std::abs ((s1 - s0) - 0.25) < 0.003, "notes followed the clip: +" + juce::String ((s1 - s0) * 1000.0, 1) + " ms");
    check (std::abs (ed - 65.0f) < 1.0e-4f, "the edit moved with its note");
    check (p->noteJobStatus().contains ("followed"), "a status message says so");
    check (storeMatches (*p, clip1, 1.3, 3.8), "the stored audio moved too");
    // the moved edit is heard where the clip now is
    std::vector<float> o;
    runPass (*p, ph, 0.0, 6.0, clip1, &o);
    const float pe = pitchOf (o, 0.0, 1.25 + 0.55 + 0.25 + p->getLatencySamples() / kFs, 300, 400);
    check (std::abs (pe - 65.0f) < 0.1f, "the edit plays on the moved clip (" + juce::String (pe, 3) + ")");
    check (p->canUndoMaterial() && p->materialUndoName() == "Follow clip move", "one undo step");
    p->undoMaterial();
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (auto* n = p->noteHooks.session().findNote (id)) s1 = n->start; }
    check (std::abs (s1 - s0) < 0.001, "UNDO puts the notes back");
    p->redoMaterial();
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (auto* n = p->noteHooks.session().findNote (id)) s1 = n->start; }
    check (std::abs ((s1 - s0) - 0.25) < 0.003, "REDO moves them again");

    // search limit: a clip moved by more than 30 s onto other material is not followed
    const Sig other = [] (double t) { return toneAt (t, 40.8, 45.0, 57.0) + toneAt (t, 40.8, 45.0, 52.0, 0.05); };
    runPass (*p, ph, 40.0, 46.0, other);
    size_t before = 0;
    { std::lock_guard<std::mutex> l (p->sessionMutex); before = p->noteHooks.session().notes().size(); if (auto* n = p->noteHooks.session().findNote (id)) s1 = n->start; }
    const Sig far = [] (double t) { return phraseAt (t, 41.0); };   // clip moved +39.75 s
    runPass (*p, ph, 40.0, 46.0, far);
    waitFor (*p, [&] { return ! juce::String (p->noteJobStatus()).startsWith ("The DAW's audio"); }, 20.0);
    double s2 = 0.0; size_t after = 0;
    { std::lock_guard<std::mutex> l (p->sessionMutex); after = p->noteHooks.session().notes().size(); if (auto* n = p->noteHooks.session().findNote (id)) s2 = n->start; }
    check (std::abs (s2 - s1) < 1.0e-9 && after == before, "a clip moved further than the 30 s search range is left alone");
}

static bool storeMatches (PolyTuneProcessor& p, const Sig& sig, double a, double b)
{
    const int n = (int) ((b - a) * kFs);
    std::vector<float> x ((size_t) n);
    p.audioStore.read (a, x.data(), n);
    double d = 0, e1 = 0, e2 = 0;
    for (int i = 0; i < n; ++i) { const double y = sig (a + i / kFs); d += x[(size_t) i] * y; e1 += (double) x[(size_t) i] * x[(size_t) i]; e2 += y * y; }
    return e1 > 0 && e2 > 0 && d / std::sqrt (e1 * e2) > 0.98;
}

// =====================================================================================================
//  B5: lock to beats
// =====================================================================================================
static void testBeatLock (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[B5 lock to beats]\n");
    for (int variant = 0; variant < 2; ++variant)
    {
        TLPlayHead ph;
        auto p = makeProc (ph, 0, out.getChildFile ("audio_tl_beats"));
        p->setBeatLock (true);
        // captured at 120 BPM: notes on beat 2 (1.0 s) and beat 6 (3.0 s), each 0.8 beats long
        ph.ppqOf = [] (double s) { return s * 2.0; };
        ph.bpmOf = [] (double) { return 120.0; };
        const Sig at120 = [] (double t) { return toneAt (t, 1.0, 1.4, 60.0) + toneAt (t, 3.0, 3.4, 67.0); };
        runPass (*p, ph, 0.0, 4.5, at120);
        // the tempo changes; the DAW plays the clip warped to the beats
        std::function<double (double)> secOfBeat;
        if (variant == 0)
        {   // 100 BPM
            ph.ppqOf = [] (double s) { return s * 100.0 / 60.0; };
            ph.bpmOf = [] (double) { return 100.0; };
            secOfBeat = [] (double q) { return q * 0.6; };
        }
        else
        {   // tempo map: 120 BPM up to beat 4 (2 s), then 60 BPM
            ph.ppqOf = [] (double s) { return s < 2.0 ? s * 2.0 : 4.0 + (s - 2.0); };
            ph.bpmOf = [] (double s) { return s < 2.0 ? 120.0 : 60.0; };
            secOfBeat = [] (double q) { return q < 4.0 ? q * 0.5 : 2.0 + (q - 4.0); };
        }
        const double a0 = secOfBeat (2.0), a1 = secOfBeat (2.8), b0 = secOfBeat (6.0), b1 = secOfBeat (6.8);
        const Sig warped = [=] (double t) { return toneAt (t, a0, a1, 60.0) + toneAt (t, b0, b1, 67.0); };
        runPass (*p, ph, 0.0, b1 + 1.0, warped);
        double na = -1, nb = -1, la = 0, lb = 0;
        {
            std::lock_guard<std::mutex> l (p->sessionMutex);
            auto& s = p->noteHooks.session();
            if (auto* n = noteNear (s, a0, 0.3)) { na = n->start; la = n->end - n->start; }
            if (auto* n = noteNear (s, b0, 0.3)) { nb = n->start; lb = n->end - n->start; }
        }
        const char* what = variant == 0 ? "120 -> 100 BPM" : "tempo map 120 / 60 BPM";
        std::printf ("  %s: note 1 at %.4f (want %.4f), note 2 at %.4f (want %.4f); status: %s\n", what, na, a0, nb, b0, p->noteJobStatus().toRawUTF8());
        check (std::abs (na - a0) < 0.012 && std::abs (nb - b0) < 0.012, juce::String (what) + ": notes moved to their beats");
        check (std::abs (lb / la - (b1 - b0) / (a1 - a0)) < 0.08, juce::String (what) + ": note lengths follow the tempo (" + juce::String (la, 3) + " / " + juce::String (lb, 3) + " s)");
        {
            std::vector<float> st ((size_t) ((b1 + 0.5) * kFs));
            p->audioStore.read (0.0, st.data(), (int) st.size());
            const float on = rmsOver (st, 0.0, b0 + 0.03, b1 - 0.03), before = rmsOver (st, 0.0, b0 - 0.25, b0 - 0.03), after = rmsOver (st, 0.0, b1 + 0.03, b1 + 0.25);
            const float sp = pitchOf (st, 0.0, b0 + 0.05, 350, 440, 12);
            std::printf ("  stored audio: rms before %.4f, on the note %.4f, after %.4f; pitch %.3f\n", before, on, after, sp);
            check (on > 0.05f && before < 0.1f * on && after < 0.1f * on && std::abs (sp - 67.0f) < 0.1f,
                   juce::String (what) + ": the stored audio was time-stretched onto the new beats, same pitch");
        }
        std::vector<float> o;
        runPass (*p, ph, 0.0, b1 + 1.0, warped, &o);
        const float pb = pitchOf (o, 0.0, b0 + 0.1 + p->getLatencySamples() / kFs, 350, 440, 13);
        check (std::abs (pb - 67.0f) < 0.1f, juce::String (what) + ": pitch unchanged (" + juce::String (pb, 3) + ")");
        if (variant == 0)
        {   // the lock map survives save / load
            juce::MemoryBlock st; p->getStateInformation (st);
            TLPlayHead ph2;
            auto q = makeProc (ph2, 0, out.getChildFile ("audio_tl_beats"));
            q->setStateInformation (st.getData(), (int) st.getSize());
            check (q->beatLock() && q->beatMapString() == p->beatMapString(), "lock to beats and its tempo map are saved with the project");
        }
    }
}

// =====================================================================================================
//  D9: takes / comping
// =====================================================================================================
static void testTakes (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[D9 takes / comping]\n");
    const juce::File folder = out.getChildFile ("audio_tl_takes");
    folder.deleteRecursively();
    TLPlayHead ph;
    auto p = makeProc (ph, 0, folder);
    const Sig takeA = [] (double t) { return toneAt (t, 1.0, 2.0, 60.0); };
    const Sig takeB = [] (double t) { return toneAt (t, 1.0, 2.0, 64.0) + toneAt (t, 2.3, 2.8, 65.0); };
    runPass (*p, ph, 0.5, 3.0, takeA);             // the first performance (AUTO CAPTURE)
    p->newTakeMode = true;
    p->takeArmed = true;                            // CAPTURE in NEW TAKES mode
    stopAt (*p, ph, 0.5);
    runPass (*p, ph, 0.5, 3.0, takeB);
    stopAt (*p, ph, 3.0);
    p->takeArmed = false;
    check (waitFor (*p, [&] { return ! p->isTakeBusy(); }), "the new take was analysed");
    uint32_t t1 = 0, t2 = 0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        const auto& bank = p->takeBank;
        std::printf ("  takes:"); for (const auto& k : bank.takes) std::printf (" [%d: %.3f-%.3f]", k.number, k.t0, k.t1); std::printf ("\n");
        if (bank.takes.size() == 2) { t1 = bank.takes[0].id; t2 = bank.takes[1].id; }
        check (bank.takes.size() == 2, "two takes: the earlier performance and the new one");
        const auto* sec = bank.sectionAt (1.5);
        check (sec != nullptr && sec->take == t2 && ! sec->locked, "the comp uses the new take there (not locked: the DAW plays it)");
        const auto* n = noteNear (p->noteHooks.session(), 1.0);
        check (n != nullptr && std::abs (n->originalCentre - 64.0f) < 0.2f, "the editor shows the new take's notes");
    }
    check (storeMatches (*p, takeB, 1.05, 1.95), "the stored audio is the new take");
    // choose take 1 for the first note
    check (p->useTake (t1, 0.95, 2.05), "choose take 1 for 0.95 - 2.05 s");
    p->updateStorePlayback (true);
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        const auto* sec = p->takeBank.sectionAt (1.5);
        check (sec != nullptr && sec->take == t1 && sec->locked, "the section is take 1, locked");
        const auto* n = noteNear (p->noteHooks.session(), 1.0);
        check (n != nullptr && std::abs (n->originalCentre - 60.0f) < 0.2f, "the editor shows take 1's notes there");
    }
    check (storeMatches (*p, takeA, 1.05, 1.95) && p->storePlanRegions() == 1, "stored audio = take 1; it plays from the store");
    std::vector<float> o;
    runPass (*p, ph, 0.5, 3.0, takeB, &o);          // the DAW still plays take 2
    const int lat = p->getLatencySamples();
    const float pin = pitchOf (o, 0.5, 1.2 + lat / kFs, 240, 345, 13), pout = pitchOf (o, 0.5, 2.33 + lat / kFs, 300, 400, 13);
    std::printf ("  output: chosen section %.3f (take 1 = 60), after it %.3f (take 2 = 65)\n", pin, pout);
    check (std::abs (pin - 60.0f) < 0.1f, "the chosen take plays from the store although the DAW plays take 2");
    check (std::abs (pout - 65.0f) < 0.1f, "outside the section the DAW's take passes");
    check (p->canUndoMaterial() && p->materialUndoName().startsWith ("Choose take"), "one undo step");
    p->undoMaterial();
    p->updateStorePlayback (true);
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        const auto* sec = p->takeBank.sectionAt (1.5);
        check (sec != nullptr && sec->take == t2 && ! sec->locked && p->storePlanRegions() == 0, "UNDO: back to take 2, nothing from the store");
    }
    p->redoMaterial();
    p->updateStorePlayback (true);

    // ---- persistence: state + sidecar version 2 ----
    juce::MemoryBlock st; p->getStateInformation (st);
    TLPlayHead ph2;
    auto q = makeProc (ph2, 0, folder);
    q->setStateInformation (st.getData(), (int) st.getSize());
    check (waitFor (*q, [&] { return ! q->isAudioLoading(); }), "saved audio loaded");
    {
        std::lock_guard<std::mutex> l1 (p->sessionMutex), l2 (q->sessionMutex);
        bool same = q->takeBank.takes.size() == p->takeBank.takes.size() && q->takeBank.comp == p->takeBank.comp;
        for (size_t i = 0; same && i < q->takeBank.takes.size(); ++i)
            same = q->takeBank.takes[i].audio == p->takeBank.takes[i].audio && q->takeBank.takes[i].frames.size() == p->takeBank.takes[i].frames.size();
        check (same, "takes, their audio (sidecar v2) and the comp are restored exactly");
    }
    q->updateStorePlayback (true);
    runPass (*q, ph2, 0.5, 3.0, takeB, &o);
    const float pin2 = pitchOf (o, 0.5, 1.2 + q->getLatencySamples() / kFs, 240, 345, 13);
    check (std::abs (pin2 - 60.0f) < 0.1f, "after loading, the chosen take still plays (" + juce::String (pin2, 3) + ")");
    check (q->useTake (t2, 0.0, 10.0), "after loading, another take can be chosen");

    // ---- old formats still load: a state without takes, a version 1 sidecar index ----
    {
        auto xml = juce::AudioProcessor::getXmlFromBinary (st.getData(), (int) st.getSize());
        xml->removeAttribute ("noteTakes");
        for (const char* a : { "beatLock", "beatMap", "beatSeen", "followClips", "newTakes", "hqExport" }) xml->removeAttribute (a);
        const juce::String id = xml->getStringAttribute ("audioId");
        const juce::File idx = folder.getChildFile (id + ".json");
        juce::var j = juce::JSON::parse (idx);
        if (auto* obj = j.getDynamicObject()) { obj->setProperty ("version", 1); obj->removeProperty ("takes"); }
        idx.replaceWithText (juce::JSON::toString (j));
        folder.getChildFile (id + ".takes.flac").deleteFile();
        juce::MemoryBlock old; juce::AudioProcessor::copyXmlToBinary (*xml, old);
        TLPlayHead ph3;
        auto r = makeProc (ph3, 0, folder);
        r->setStateInformation (old.getData(), (int) old.getSize());
        waitFor (*r, [&] { return ! r->isAudioLoading(); });
        std::lock_guard<std::mutex> l (r->sessionMutex);
        check (r->takeBank.empty() && ! r->noteHooks.session().notes().empty() && r->audioStore.hasAudio (1.5),
               "an older project (no takes, sidecar index version 1) loads its notes and audio");
    }
}

// =====================================================================================================
//  UI screenshots
// =====================================================================================================
static void snapshot (juce::Component& c, const juce::File& f)
{
    auto img = c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
    f.deleteFile();
    juce::FileOutputStream os (f); juce::PNGImageFormat png; png.writeImageToStream (img, os);
}

static void testUi (const CheckFn& check, const juce::File& out);

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    int failures = 0;
    const CheckFn check = [&failures] (bool ok, const juce::String& what) { std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8()); std::fflush (stdout); if (! ok) ++failures; };
    const juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("out");
    out.createDirectory();
    testTiming (check, out);
    testHQ (check, out);
    testTracking (check, out);
    testFollow (check, out);
    testBeatLock (check, out);
    testTakes (check, out);
    testUi (check, out);
    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL TIMELINE HOST CHECKS PASSED" : "TIMELINE HOST CHECKS FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}

// A left-button mouse event on component c at pos (pressed at down).
static juce::MouseEvent mouseAt (juce::Component& c, juce::Point<float> pos, juce::Point<float> down, bool dragged, int clicks = 1)
{
    const auto now = juce::Time::getCurrentTime();
    return juce::MouseEvent (juce::Desktop::getInstance().getMainMouseSource(), pos, juce::ModifierKeys (juce::ModifierKeys::leftButtonModifier),
                             juce::MouseInputSource::defaultPressure, 0.0f, 0.0f, 0.0f, 0.0f, &c, &c, now, down, now, clicks, dragged);
}

// A drag on the roll from a to b (screen-free: the handlers are called directly).
static void dragRoll (PianoRoll& roll, juce::Point<float> a, juce::Point<float> b)
{
    roll.mouseDown (mouseAt (roll, a, a, false));
    roll.mouseDrag (mouseAt (roll, a + (b - a) * 0.5f, a, true));
    roll.mouseDrag (mouseAt (roll, b, a, true));
    roll.mouseUp (mouseAt (roll, b, a, true));
}

static void testUi (const CheckFn& check, const juce::File& out)
{
    std::printf ("\n[UI: TIME tool, take lane, TIMING & TAKES]\n");
    const juce::File folder = out.getChildFile ("audio_tl_ui");
    folder.deleteRecursively();
    TLPlayHead ph;
    auto p = makeProc (ph, 0, folder);
    // three detached notes, then a second take of the first two
    const Sig take1 = [] (double t) { return toneAt (t, 1.0, 1.6, 60.0) + toneAt (t, 2.0, 2.6, 64.0) + toneAt (t, 3.0, 3.6, 67.0); };
    const Sig take2 = [] (double t) { return toneAt (t, 1.0, 1.6, 62.0) + toneAt (t, 2.0, 2.6, 65.0); };
    runPass (*p, ph, 0.5, 4.0, take1);
    p->newTakeMode = true;
    p->takeArmed = true;
    stopAt (*p, ph, 0.5);
    runPass (*p, ph, 0.5, 2.9, take2);
    stopAt (*p, ph, 2.9);
    p->takeArmed = false;
    p->newTakeMode = false;
    check (waitFor (*p, [&] { return ! p->isTakeBusy(); }), "UI: the second take was analysed");
    uint32_t idB = 0, idC = 0, takeOld = 0;
    double bStart = 0, bEnd = 0, cStart = 0, cEnd = 0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        if (const auto* n = noteNear (s, 2.0)) { idB = n->id; bStart = n->start; bEnd = n->end; }
        if (const auto* n = noteNear (s, 3.0)) { idC = n->id; cStart = n->start; cEnd = n->end; }
        for (const auto& k : p->takeBank.takes) if (k.t0 <= 1.2 && k.t1 >= 1.4 && (p->takeBank.sectionAt (1.3) == nullptr || p->takeBank.sectionAt (1.3)->take != k.id)) takeOld = k.id;
    }
    check (idB != 0 && idC != 0 && takeOld != 0, "UI: notes at 2 s and 3 s, an earlier take at 1.3 s");
    if (idB == 0 || idC == 0) return;

    std::unique_ptr<juce::AudioProcessorEditor> ed (p->createEditor());
    ed->setSize (1280, 800);
    for (auto* c : ed->getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*> (c))
            if (b->getButtonText() == "NOTE EDITOR") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
    NoteEditorPanel* np = nullptr;
    for (auto* c : ed->getChildren()) if (auto* x = dynamic_cast<NoteEditorPanel*> (c)) np = x;
    check (np != nullptr, "UI: note editor panel");
    if (np == nullptr) return;
    auto findButton = [np] (const juce::String& text) -> juce::Button*
    {
        for (auto* c : np->getChildren()) if (auto* b = dynamic_cast<juce::Button*> (c)) if (b->getButtonText() == text) return b;
        return nullptr;
    };
    auto& roll = np->pianoRoll();
    auto& tl = np->timelineUi();
    np->pollTimeline();
    roll.zoomToFit();
    check (np->takeLane().isVisible() && np->takeLane().getHeight() > 10, "UI: the TAKES lane is shown when there are takes");

    // ---- TIME tool: key I, drag the middle of note B by +0.2 s ----
    roll.keyPressed (juce::KeyPress ('i', 0, 'i'));
    check (roll.tool == PianoRoll::Tool::Time, "UI: key I selects the TIME tool");
    const float pps = (float) roll.pixelsPerSecond();
    auto rb = roll.noteRect (idB);
    dragRoll (roll, rb.getCentre(), rb.getCentre() + juce::Point<float> (0.2f * pps, 0.0f));
    auto noteOf = [&] (uint32_t id) { std::lock_guard<std::mutex> l (p->sessionMutex); return *p->noteHooks.session().findNote (id); };
    const auto nb = noteOf (idB);
    const double tolT = 1.5 / pps;
    std::printf ("  TIME move: note B %.3f-%.3f -> heard %.3f-%.3f (wanted +0.200 s; 1 px = %.4f s)\n", bStart, bEnd, nb.outStart(), nb.outEnd(), 1.0 / pps);
    check (std::abs (nb.outStart() - (bStart + 0.2)) < tolT && std::abs ((nb.outEnd() - nb.outStart()) - (bEnd - bStart)) < 1e-6,
           "UI: dragging a note's middle with TIME moves it (+0.2 s), length kept");
    check (p->storePlanRegions() >= 1, "UI: the moved note plays from the stored audio right after the drag");
    // the blob is drawn where the note is heard
    const auto rb2 = roll.noteRect (idB);
    check (std::abs ((rb2.getX() - rb.getX()) - 0.2f * pps) < 2.0f, "UI: the blob is drawn at its new time");

    // ---- end edge of note C: +0.3 s (a stretch) ----
    const auto rc = roll.noteRect (idC);
    const juce::Point<float> edge (rc.getRight() - 2.0f, rc.getCentreY());
    dragRoll (roll, edge, edge + juce::Point<float> (0.3f * pps, 0.0f));
    const auto nc = noteOf (idC);
    std::printf ("  TIME end edge: note C %.3f-%.3f -> heard %.3f-%.3f (x%.3f)\n", cStart, cEnd, nc.outStart(), nc.outEnd(), (nc.outEnd() - nc.outStart()) / (cEnd - cStart));
    check (std::abs (nc.outStart() - cStart) < 1e-6 && std::abs (nc.outEnd() - (cEnd + 0.3)) < tolT, "UI: dragging the end edge stretches the note (+0.3 s), start kept");

    // ---- UNDO / REDO of the stretch ----
    auto* undoB = findButton ("UNDO");
    auto* redoB = findButton ("REDO");
    if (undoB && undoB->onClick) undoB->onClick();
    const bool undone = ! noteOf (idC).isTimed() && noteOf (idB).isTimed();
    if (redoB && redoB->onClick) redoB->onClick();
    check (undoB && redoB && undone && std::abs (noteOf (idC).outEnd() - nc.outEnd()) < 1e-9, "UI: UNDO / REDO a TIME edit");

    // ---- screenshots: full and minimum size, inspector scrolled to TIMING & TAKES ----
    roll.setSelection ({ idB });
    roll.zoomToFit();
    np->pollTimeline();
    auto scrollToTiming = [np]
    {
        for (auto* c : np->getChildren())
            if (auto* vp = dynamic_cast<juce::Viewport*> (c))
                if (auto* content = vp->getViewedComponent())
                    for (auto* k : content->getChildren())
                        if (auto* lb = dynamic_cast<juce::Label*> (k))
                            if (lb->getText() == "TIMING & TAKES") vp->setViewPosition (0, lb->getY() - 4);
    };
    scrollToTiming();
    snapshot (*ed, out.getChildFile ("timeline_ui_full.png"));
    ed->setSize (1080, 680);   // the editor's minimum size
    roll.zoomToFit();
    scrollToTiming();
    snapshot (*ed, out.getChildFile ("timeline_ui_min.png"));
    check (np->takeLane().getWidth() > 300 && roll.getHeight() > 200, "UI: the take lane and the roll fit at the minimum size");
    ed->setSize (1280, 800);

    // ---- double-click with TIME resets the note ----
    const auto rb3 = roll.noteRect (idB);
    roll.mouseDoubleClick (mouseAt (roll, rb3.getCentre(), rb3.getCentre(), false, 2));
    check (! noteOf (idB).isTimed() && noteOf (idC).isTimed(), "UI: double-click with TIME resets that note's timing only");
    // RESET TIMING (nothing selected = all)
    roll.setSelection ({});
    if (tl.resetTiming->onClick) tl.resetTiming->onClick();
    check (! noteOf (idC).isTimed(), "UI: RESET TIMING resets every note");

    // ---- TRACKING combo is the parameter ----
    tl.tracking->setSelectedId (3, juce::sendNotificationSync);
    const float trk = p->apvts.getRawParameterValue ("tracking")->load();
    tl.tracking->setSelectedId (1, juce::sendNotificationSync);
    check (std::abs (trk - 2.0f) < 1e-6f && p->apvts.getRawParameterValue ("tracking")->load() < 0.5f, "UI: the TRACKING menu sets the parameter (Dry, then Off)");
    tl.hq->setToggleState (true, juce::sendNotificationSync);
    check (p->hqExport.load(), "UI: RENDER HQ sets the HQ export");
    tl.hq->setToggleState (false, juce::sendNotificationSync);

    // ---- NEW TAKES: CAPTURE arms a take, not a re-capture ----
    tl.newTakes->setToggleState (true, juce::sendNotificationSync);
    auto* capB = findButton ("CAPTURE TAKE");
    bool armedTake = false, notRecapture = false;
    if (capB != nullptr) { capB->setToggleState (true, juce::sendNotificationSync); armedTake = p->takeArmed.load(); notRecapture = ! p->noteHooks.captureArmed.load(); }
    const bool label = capB != nullptr && capB->getButtonText() == "NEW TAKE...";
    if (capB != nullptr) capB->setToggleState (false, juce::sendNotificationSync);
    check (capB != nullptr && armedTake && notRecapture && label && ! p->takeArmed.load(), "UI: in NEW TAKES mode CAPTURE records a take (NEW TAKE...), not a re-capture");
    tl.newTakes->setToggleState (false, juce::sendNotificationSync);
    check (findButton ("CAPTURE") != nullptr, "UI: NEW TAKES off: the button is CAPTURE again");

    // ---- the take lane's menu chooses a take; UNDO falls back to the material step ----
    auto& lane = np->takeLane();
    roll.setSelection ({});
    auto menu = lane.menuAt (1.3);
    uint32_t before = 0;
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (const auto* s = p->takeBank.sectionAt (1.3)) before = s->take; }
    check (menu.getNumItems() >= 2, "UI: the take lane lists the takes at 1.3 s (" + juce::String (menu.getNumItems()) + " items)");
    const bool chosen = lane.applyMenu (1000 + (int) takeOld, 1.3);
    uint32_t after = 0; bool locked = false;
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (const auto* s = p->takeBank.sectionAt (1.3)) { after = s->take; locked = s->locked; } }
    check (chosen && after == takeOld && locked, "UI: choosing a take in the lane plays it for that section");
    lane.repaint();
    snapshot (*ed, out.getChildFile ("timeline_ui_take_chosen.png"));
    check (roll.canUndo(), "UI: UNDO is available for the take choice");
    if (undoB && undoB->onClick) undoB->onClick();
    uint32_t undoneTo = 0;
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (const auto* s = p->takeBank.sectionAt (1.3)) undoneTo = s->take; }
    check (undoneTo == before, "UI: UNDO (with no note edit left) undoes the take choice");
    if (redoB && redoB->onClick) redoB->onClick();
    { std::lock_guard<std::mutex> l (p->sessionMutex); if (const auto* s = p->takeBank.sectionAt (1.3)) after = s->take; }
    check (after == takeOld, "UI: REDO chooses it again");
    ed.reset();   // the attachments go before their controls (no crash)
    check (true, "UI: the editor closes cleanly");
}
