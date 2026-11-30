// End-to-end test of the PolyTune plugin processor: auto-tune, capture, note edit override,
// state save/load, and editor screenshots.
#include "../../src/plugin/PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "../../src/plugin/NoteEditor.h"
#include <cstdio>

struct FakePlayHead : juce::AudioPlayHead
{
    double time = 0.0; bool playing = true;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setIsPlaying (playing); p.setTimeInSeconds (time);
        p.setTimeInSamples ((juce::int64) (time * 48000.0));
        return p;
    }
};

static void setParam (PolyTuneProcessor& p, const char* id, float plain)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
}

// Synth: a chord whose top note changes each second, each note detuned, 8 harmonics.
static float synth (double t, int ch)
{
    (void) ch;
    const double melody[] = { 69.3, 70.75, 77.2, 80.7 };   // A4+30c, B4-25c, F5+20c, A5-30c (clear of the chord's harmonics)
    const int seg = juce::jlimit (0, 3, (int) t);
    const double notes[] = { 48.0 + 0.4, 55.0 - 0.35, melody[seg] };          // C3+40c, G3-35c, melody
    double s = 0.0;
    for (double m : notes)
    {
        const double f = 440.0 * std::pow (2.0, (m - 69.0) / 12.0);
        for (int k = 1; k <= 8; ++k) s += std::sin (2.0 * juce::MathConstants<double>::pi * f * k * t) / (k * 1.0);
    }
    return (float) (0.08 * s);
}

// A sung-like phrase for the Melodyne-style view: each note scoops in, settles, gets vibrato,
// and falls off at the end; breathy gaps in between; formant-shaped harmonics.
static float vocal (double t, int)
{
    struct N { double start, len, midi; };
    static const N notes[] = { { 0.10, 0.70, 62.20 }, { 0.88, 0.45, 64.0 - 0.25 }, { 1.40, 1.10, 67.15 }, { 2.58, 0.80, 65.0 - 0.3 } };
    double s = 0.0;
    for (const auto& n : notes)
    {
        const double u = t - n.start;
        if (u < 0.0 || u > n.len) continue;
        double cents = 0.0;
        if (u < 0.12) cents -= 150.0 * std::pow (1.0 - u / 0.12, 2.0);                     // scoop
        if (u > n.len - 0.10) cents -= 200.0 * std::pow ((u - (n.len - 0.10)) / 0.10, 2.0); // fall
        if (u > 0.30) cents += 30.0 * std::min (1.0, (u - 0.30) / 0.2) * std::sin (2.0 * juce::MathConstants<double>::pi * 5.5 * u); // vibrato
        cents += 8.0 * std::sin (2.0 * juce::MathConstants<double>::pi * 0.7 * u);          // slow drift
        const double f0 = 440.0 * std::pow (2.0, (n.midi + cents / 100.0 - 69.0) / 12.0);
        // phase accumulated analytically is awkward; use an integrated phase approximation per note
        static thread_local double phase[4] = { 0, 0, 0, 0 };
        const int idx = (int) (&n - notes);
        phase[idx] += 2.0 * juce::MathConstants<double>::pi * f0 / 48000.0;
        const double env = std::min (1.0, u / 0.03) * std::min (1.0, (n.len - u) / 0.06) * (0.8 + 0.2 * std::sin (3.0 * u));
        double v = 0.0;
        for (int k = 1; k <= 24; ++k)
        {
            const double fk = f0 * k;
            const double formant = std::exp (-std::pow ((fk - 700.0) / 300.0, 2.0)) + 0.6 * std::exp (-std::pow ((fk - 1200.0) / 400.0, 2.0))
                                 + 0.25 * std::exp (-std::pow ((fk - 2600.0) / 600.0, 2.0)) + 0.05;
            v += formant * std::sin (phase[idx] * k) / k;
        }
        s += 0.35 * env * v;
    }
    return (float) s;
}

using SynthFn = float (*) (double, int);

static void runPass (PolyTuneProcessor& p, FakePlayHead& ph, double seconds, juce::AudioBuffer<float>* record, SynthFn fn = synth)
{
    const int block = 512; const double fs = 48000.0;
    juce::AudioBuffer<float> buf (2, block); juce::MidiBuffer midi;
    const int blocks = (int) (seconds * fs / block);
    if (record) record->setSize (2, blocks * block);
    for (int b = 0; b < blocks; ++b)
    {
        ph.time = b * block / fs;
        for (int i = 0; i < block; ++i)
        {
            const float v = fn (ph.time + i / fs, 0);
            buf.setSample (0, i, v); buf.setSample (1, i, v);
        }
        p.processBlock (buf, midi);
        if (record) for (int ch = 0; ch < 2; ++ch) record->copyFrom (ch, b * block, buf, ch, 0, block);
        if (b % 4 == 0)
        {
            std::lock_guard<std::mutex> l (p.sessionMutex); p.noteHooks.pump();
            if (p.noteHooks.captureArmed.load()) p.audioStore.ensure (ph.time - 0.5, ph.time + 6.0);   // what the plugin's timer does
        }
    }
    std::lock_guard<std::mutex> l (p.sessionMutex);
    p.noteHooks.pump (true);
}

static void writeWav (const juce::AudioBuffer<float>& b, const juce::File& f)
{
    f.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
    if (auto* w = wav.createWriterFor (os.get(), 48000.0, 2, 24, {}, 0)) { os.release(); std::unique_ptr<juce::AudioFormatWriter> ww (w); ww->writeFromAudioSampleBuffer (b, 0, b.getNumSamples()); }
}

// Estimate the strongest pitch in [loHz, hiHz] in a window, via FFT with parabolic interpolation.
static float pitchIn (const juce::AudioBuffer<float>& b, double t0, float loHz, float hiHz)
{
    const int order = 15, n = 1 << order; juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    const int s0 = (int) (t0 * 48000.0);
    for (int i = 0; i < n && s0 + i < b.getNumSamples(); ++i)
        d[(size_t) i] = b.getSample (0, s0 + i) * (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * i / n));
    fft.performFrequencyOnlyForwardTransform (d.data());
    const float binHz = 48000.0f / n; int best = 0; float bv = 0;
    for (int k = (int) (loHz / binHz); k < (int) (hiHz / binHz); ++k) if (d[(size_t) k] > bv) { bv = d[(size_t) k]; best = k; }
    const float a = d[(size_t) best - 1], c = d[(size_t) best], e = d[(size_t) best + 1];
    const float off = 0.5f * (a - e) / (a - 2 * c + e);
    return 69.0f + 12.0f * std::log2 ((best + off) * binHz / 440.0f);
}

// Steady harmonic tone at a settable pitch and level, for the plugin-level control checks.
static double gToneMidi = 69.3, gToneGain = 0.1;
static float tone (double t, int)
{
    const double f = 440.0 * std::pow (2.0, (gToneMidi - 69.0) / 12.0);
    double s = 0.0;
    for (int k = 1; k <= 6; ++k) s += std::sin (2.0 * juce::MathConstants<double>::pi * f * k * t) / k;
    return (float) (gToneGain * s);
}

static void snapshot (juce::Component& c, const juce::File& f)
{
    auto img = c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
    f.deleteFile();
    juce::FileOutputStream os (f); juce::PNGImageFormat png; png.writeImageToStream (img, os);
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    int failures = 0;
    auto check = [&failures] (bool ok, const juce::String& what) { std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8()); if (! ok) ++failures; };
    const juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("out");
    out.createDirectory();

    std::unique_ptr<PolyTuneProcessor> p (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    FakePlayHead ph; p->setPlayHead (&ph);
    setParam (*p, "mode", 1); setParam (*p, "key", 0); setParam (*p, "scale", 1); setParam (*p, "retune", 0);
    p->prepareToPlay (48000.0, 512);
    const double lat = p->getLatencySamples() / 48000.0;
    std::printf ("latency %d samples\n", p->getLatencySamples());

    // Pass 1: auto-tune only, capture armed.
    p->noteHooks.captureArmed = true;
    juce::AudioBuffer<float> pass1; runPass (*p, ph, 4.0, &pass1);
    p->noteHooks.captureArmed = false;
    writeWav (pass1, out.getChildFile ("pass1_autotune.wav"));

    const float c3 = pitchIn (pass1, 1.2 + lat, 120, 140), top0 = pitchIn (pass1, 0.2 + lat, 430, 450);
    std::printf ("pass1: C3 voice %.3f, melody note 1 %.3f\n", c3, top0);
    check (std::abs (c3 - 48.0f) < 0.1f, "auto-tune pulls C3+40c to C3");
    { const float b4 = pitchIn (pass1, 1.3 + lat, 480, 505); std::printf ("pass1: B4 note %.3f\n", b4);
      check (std::abs (b4 - 71.0f) < 0.1f, "auto-tune pulls B4-25c to B4"); }
    check (std::abs (top0 - 69.0f) < 0.1f, "auto-tune pulls A4+30c to A4");

    size_t nNotes; uint32_t editId = 0;
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        nNotes = s.notes().size();
        { int hist[9] = {0}; for (auto& f : s.frames()) hist[juce::jlimit(0,8,f.count)]++;
          std::printf ("frames %d, by count: 0:%d 1:%d 2:%d 3:%d 4:%d\n", (int) s.frames().size(), hist[0],hist[1],hist[2],hist[3],hist[4]); }
        for (auto& n : s.notes())
        {
            std::printf ("  note v%d %.3f-%.3f centre %.2f\n", n.voice, n.start, n.end, n.originalCentre);
            if (n.start < 1.3 && n.end > 1.7 && n.originalCentre > 70 && n.originalCentre < 72) editId = n.id; // the B4 melody note
        }
        check (editId != 0, "captured the B4 melody note");
        if (editId) s.setEditedPitch (editId, 73.0f); // move B4 -> C#5 manually (out of key on purpose)
        s.publish();
    }
    check (nNotes >= 6, "captured at least 6 notes (2 held + 4 melody), got " + juce::String ((int) nNotes));

    // Pass 2: the manual edit must override the auto-tune for that note only.
    juce::AudioBuffer<float> pass2; runPass (*p, ph, 4.0, &pass2);
    writeWav (pass2, out.getChildFile ("pass2_manual_edit.wav"));
    const float edited = pitchIn (pass2, 1.3 + lat, 545, 565);
    const float stillAuto = pitchIn (pass2, 2.3 + lat, 685, 712);
    const float c3b = pitchIn (pass2, 1.2 + lat, 120, 140);
    std::printf ("pass2: edited %.3f (want 73), next melody %.3f (want 77), C3 %.3f\n", edited, stillAuto, c3b);
    check (std::abs (edited - 73.0f) < 0.15f, "manual edit moved B4 to C#5, overriding the key");
    check (std::abs (stillAuto - 77.0f) < 0.15f, "neighbouring note still auto-tuned to F5");
    check (std::abs (c3b - 48.0f) < 0.15f, "held chord note still auto-tuned");

    // State save/load.
    juce::MemoryBlock state; p->getStateInformation (state);
    std::unique_ptr<PolyTuneProcessor> p2 (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    p2->setStateInformation (state.getData(), (int) state.getSize());
    {
        std::lock_guard<std::mutex> l (p2->sessionMutex);
        auto& s = p2->noteHooks.session();
        const auto* n = s.findNote (editId);
        check (s.notes().size() == nNotes && n && std::abs (n->editedPitch - 73.0f) < 1e-3f, "state save/load keeps notes and edits");
    }
    check ((int) p2->apvts.getRawParameterValue ("mode")->load() == 1, "state keeps parameters");

    // Mono mode sanity.
    setParam (*p, "mode", 0);
    juce::AudioBuffer<float> pass3; runPass (*p, ph, 1.0, &pass3);
    check (p->getLatencySamples() < 2000, "mono mode switches to low latency (" + juce::String (p->getLatencySamples()) + ")");
    setParam (*p, "mode", 1);

    // Mono "vocal" scenario for the Melodyne-style view.
    std::unique_ptr<PolyTuneProcessor> pv (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    FakePlayHead phv; pv->setPlayHead (&phv);
    setParam (*pv, "mode", 0); setParam (*pv, "key", 0); setParam (*pv, "scale", 1); setParam (*pv, "retune", 0);
    pv->prepareToPlay (48000.0, 512);
    pv->noteHooks.captureArmed = true;
    pv->audioStore.ensure (0.0, 6.0);
    juce::AudioBuffer<float> vin; runPass (*pv, phv, 3.6, &vin, vocal);
    pv->noteHooks.captureArmed = false;
    {
        juce::AudioBuffer<float> dry (2, (int) (3.6 * 48000)); for (int i = 0; i < dry.getNumSamples(); ++i) { const float v = vocal (i / 48000.0, 0); dry.setSample (0, i, v); dry.setSample (1, i, v); }
        writeWav (dry, out.getChildFile ("vocal_dry.wav"));
        writeWav (vin, out.getChildFile ("vocal_autotuned.wav"));
        std::lock_guard<std::mutex> l (pv->sessionMutex);
        auto& s = pv->noteHooks.session();
        std::printf ("vocal: %d notes\n", (int) s.notes().size());
        const double truthStart[] = { 0.10, 0.88, 1.40, 2.58 }, truthMidi[] = { 62.20, 63.75, 67.15, 64.70 };
        int good = 0;
        for (auto& n : s.notes())
        {
            std::printf ("  %.3f-%.3f stable %.3f-%.3f centre %.3f vib %.0fc %.1fHz peak %.3f\n", n.start, n.end, n.stableStart, n.stableEnd, n.originalCentre, n.vibratoDepthCents, n.vibratoRateHz, n.peakAmp);
            for (int k = 0; k < 4; ++k)
                if (std::abs (n.start - truthStart[k]) < 0.06 && std::abs (n.originalCentre - truthMidi[k]) < 0.08) ++good;
        }
        check (s.notes().size() == 4 && good == 4, "vocal phrase: 4 notes, centres within 8 cents of the true sung pitch (scoops/falls ignored)");
        // Show some edits in the screenshot: note 3 centred with vibrato removed, note 4 moved up.
        if (s.notes().size() == 4)
        {
            const auto id3 = s.notes()[2].id, id4 = s.notes()[3].id;
            s.setEditedPitch (id3, 67.0f); s.setModulation (id3, 0.0f);
            s.setEditedPitch (id4, 67.0f);
            s.publish();
        }
    }
    {
        std::unique_ptr<juce::AudioProcessorEditor> ed (pv->createEditor());
        ed->setSize (1120, 760);
        for (auto* c : ed->getChildren())
            if (auto* b = dynamic_cast<juce::TextButton*> (c))
                if (b->getButtonText() == "NOTE EDITOR") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
        for (auto* c : ed->getChildren())
            if (auto* np = dynamic_cast<NoteEditorPanel*> (c))
                for (auto* cc : np->getChildren())
                    if (auto* b = dynamic_cast<juce::TextButton*> (cc))
                        if (b->getButtonText() == "FIT") b->onClick();
        snapshot (*ed, out.getChildFile ("editor_vocal.png"));
    }

    // In-plugin playback: with the DAW stopped (silent input), clicking a note plays the stored
    // audio of that note WITH its edit; PLAY plays a section with auto-tune applied.
    {
        auto listen = [&] (double from, double to, bool loop, double seconds)
        {
            pv->startPreview (from, to, loop);
            phv.playing = false;
            juce::AudioBuffer<float> rec; runPass (*pv, phv, seconds, &rec, [] (double, int) { return 0.0f; });
            phv.playing = true;
            return rec;
        };
        double n4s = 2.58, n4e = 3.38, n2s = 0.88, n2e = 1.33;
        {
            std::lock_guard<std::mutex> l (pv->sessionMutex);
            const auto& ns = pv->noteHooks.session().notes();
            if (ns.size() == 4) { n4s = ns[3].start; n4e = ns[3].end; n2s = ns[1].start; n2e = ns[1].end; }
        }
        auto a = listen (n4s, n4e, true, 2.0);
        pv->stopPreview();
        // The note is heard after the engine latency plus a 30 ms lead-in, then loops.
        const double lat2 = pv->getLatencySamples() / 48000.0 + 0.03;
        const float heard4 = pitchIn (a, lat2 + 0.05, 360, 420);
        std::printf ("preview: note 4 (sung 64.70, edited to 67) heard at %.3f, peak %.3f\n", heard4, a.getMagnitude (0, a.getNumSamples()));
        // Same note through the normal DAW-playback path, for comparison (scoop and fall included in both).
        juce::AudioBuffer<float> played; runPass (*pv, phv, 3.6, &played, vocal);
        const float played4 = pitchIn (played, n4s + pv->getLatencySamples() / 48000.0 + 0.05, 360, 420);
        std::printf ("preview: same note during DAW playback %.3f\n", played4);
        check (std::abs (heard4 - played4) < 0.06f && heard4 > 66.5f && a.getMagnitude (0, a.getNumSamples()) > 0.05f,
               "clicking a note plays it with its edit (moved up to G4), same as DAW playback");
        writeWav (a, out.getChildFile ("preview_note4.wav"));

        // Dragging while the note loops: the new pitch is heard on the next pass, no restart needed.
        {
            pv->startPreview (n4s, n4e, true);
            phv.playing = false;
            juce::AudioBuffer<float> before; runPass (*pv, phv, 0.3, &before, [] (double, int) { return 0.0f; });
            {
                std::lock_guard<std::mutex> l (pv->sessionMutex);
                auto& s = pv->noteHooks.session();
                if (s.notes().size() == 4) s.setEditedPitch (s.notes()[3].id, 69.0f);
                s.publish();
            }
            juce::AudioBuffer<float> after; runPass (*pv, phv, 2.0, &after, [] (double, int) { return 0.0f; });
            phv.playing = true;
            pv->stopPreview();
            float best = 0.0f;   // pitch of the strongest window after the change
            for (double t = 0.0; t < 1.2; t += 0.1) { const float m = pitchIn (after, t, 420, 470); if (std::abs (m - 69.0f) < std::abs (best - 69.0f)) best = m; }
            std::printf ("preview: after dragging to A4 during the loop, heard %.3f\n", best);
            check (std::abs (best - 69.0f) < 0.1f, "a pitch drag is heard live while the note loops");
            std::lock_guard<std::mutex> l (pv->sessionMutex);
            auto& s = pv->noteHooks.session();
            if (s.notes().size() == 4) s.setEditedPitch (s.notes()[3].id, 67.0f);
            s.publish();
        }

        auto b = listen (n2s, n2e + 0.3, false, 1.2);
        const float heard2 = pitchIn (b, 0.15, 315, 345);
        std::printf ("preview: section with note 2 (sung 63.75) heard at %.3f; still playing after end: %d\n", heard2, (int) pv->isPreviewing());
        check (std::abs (heard2 - 64.0f) < 0.1f, "PLAY from the editor playhead plays the section auto-tuned (E4)");
        check (! pv->isPreviewing(), "playback stops at the end of the section");

        pv->startPreview (n4s, n4e, true);
        juce::AudioBuffer<float> c; runPass (*pv, phv, 0.2, &c, [] (double, int) { return 0.0f; });   // DAW playing
        check (! pv->isPreviewing() && c.getMagnitude (0, c.getNumSamples()) < 1.0e-4f, "editor playback stops when the DAW plays");
    }

    // SNAP TO SCALE button: every note's centre onto C major, then a fine-tune stays put.
    {
        std::unique_ptr<juce::AudioProcessorEditor> ed (pv->createEditor());
        for (auto* c : ed->getChildren())
            if (auto* np = dynamic_cast<NoteEditorPanel*> (c))
                for (auto* cc : np->getChildren())
                    if (auto* b = dynamic_cast<juce::TextButton*> (cc))
                        if (b->getButtonText() == "SNAP TO SCALE") b->onClick();
        std::lock_guard<std::mutex> l (pv->sessionMutex);
        auto& s = pv->noteHooks.session();
        int ok = 0;
        for (auto& n : s.notes())
        {
            const int m = (int) std::lround (n.editedPitch);
            const int pc = ((m % 12) + 12) % 12;
            const bool inC = pc == 0 || pc == 2 || pc == 4 || pc == 5 || pc == 7 || pc == 9 || pc == 11;
            if (n.state == polytune::notes::NoteState::Manual && std::abs (n.editedPitch - (float) m) < 1.0e-4f && inC
                && std::abs (n.editedPitch - n.originalCentre) < 1.0f) ++ok;
            std::printf ("snap: %.3f -> %.3f\n", n.originalCentre, n.editedPitch);
        }
        check (ok == (int) s.notes().size() && ok > 0, "SNAP TO SCALE puts every note on the key's nearest note");
    }

    // ---- Plugin-level control checks: every new control is wired to the engines. ----------
    {
        auto fresh = [&ph] (std::function<void (PolyTuneProcessor&)> setup)
        {
            std::unique_ptr<PolyTuneProcessor> q (static_cast<PolyTuneProcessor*> (createPluginFilter()));
            q->setPlayHead (&ph);
            setParam (*q, "mode", 0); setParam (*q, "key", 0); setParam (*q, "scale", 1); setParam (*q, "retune", 0);
            setup (*q);
            q->prepareToPlay (48000.0, 512);
            return q;
        };
        auto measure = [&] (PolyTuneProcessor& q, double midi, double gain, float lo, float hi, float* peakOut = nullptr)
        {
            gToneMidi = midi; gToneGain = gain;
            juce::AudioBuffer<float> rec; ph.playing = false;
            runPass (q, ph, 2.0, &rec, tone);
            ph.playing = true;
            if (peakOut) *peakOut = rec.getMagnitude (0, rec.getNumSamples() / 4, rec.getNumSamples() * 3 / 4);
            return pitchIn (rec, 1.0, lo, hi);
        };

        { auto q = fresh ([] (PolyTuneProcessor&) {});
          const float m = measure (*q, 69.3, 0.1, 430, 450); std::printf ("controls: plain %.3f\n", m);
          check (std::abs (m - 69.0f) < 0.05f, "mono: A4+30c corrected to A4"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "scaleDetune", 20.0f); });
          const float m = measure (*q, 69.3, 0.1, 430, 450); std::printf ("controls: detune +20c %.3f\n", m);
          check (std::abs (m - 69.2f) < 0.05f, "Scale Detune +20c lands 20 cents sharp"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "tolerance", 40.0f); });
          const float m = measure (*q, 69.3, 0.1, 430, 450); std::printf ("controls: tolerance 40c %.3f\n", m);
          check (std::abs (m - 69.3f) < 0.05f, "Tolerance 40c leaves a 30c-off note alone"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "amount", 50.0f); });
          const float m = measure (*q, 69.3, 0.1, 430, 450); std::printf ("controls: amount 50%% %.3f\n", m);
          check (std::abs (m - 69.15f) < 0.05f, "Amount 50% corrects half way"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "transpose", 2.0f); });
          const float m = measure (*q, 69.3, 0.1, 480, 505); std::printf ("controls: transpose +2 %.3f\n", m);
          check (std::abs (m - 71.0f) < 0.05f, "Transpose +2 st"); }
        // Input Type: a low E1+30c (42 Hz) is below the Soprano range (160 Hz+), so Soprano leaves it alone
        // and Bass Instrument (25-500 Hz) corrects it. Measured on its 4th harmonic.
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "inputType", 1.0f); });
          const float m = measure (*q, 28.3, 0.3, 160, 180) - 24.0f; std::printf ("controls: soprano on E1+30c %.3f\n", m);
          check (std::abs (m - 28.3f) < 0.06f, "Input Type Soprano ignores a bass note below its range"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "inputType", 5.0f); });
          const float m = measure (*q, 28.3, 0.3, 160, 180) - 24.0f; std::printf ("controls: bass on E1+30c %.3f\n", m);
          check (std::abs (m - 28.0f) < 0.06f, "Input Type Bass Instrument corrects E1"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "inputType", 1.0f); });  // Soprano
          const float m = measure (*q, 81.3, 0.1, 870, 900); std::printf ("controls: soprano on A5+30c %.3f\n", m);
          check (std::abs (m - 81.0f) < 0.05f, "Input Type Soprano corrects A5"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "scale", 13.0f);         // Custom: C major + C# bypassed
              for (int i = 0; i < 12; ++i) setParam (r, ("note" + juce::String (i)).toRawUTF8(), (i == 0 || i == 2 || i == 4 || i == 5 || i == 7 || i == 9 || i == 11) ? 1.0f : 0.0f);
              setParam (r, "bypass1", 1.0f); });
          const float m = measure (*q, 73.3, 0.1, 540, 590); std::printf ("controls: bypassed C#5+30c %.3f\n", m);
          check (std::abs (m - 73.3f) < 0.05f, "Bypass note: C# passes uncorrected"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "scale", 13.0f);
              for (int i = 0; i < 12; ++i) setParam (r, ("note" + juce::String (i)).toRawUTF8(), (i == 0 || i == 2 || i == 4 || i == 5 || i == 7 || i == 9 || i == 11) ? 1.0f : 0.0f); });
          const float m = measure (*q, 73.3, 0.1, 550, 600); std::printf ("controls: removed C#5+30c %.3f\n", m);
          check (std::abs (m - 74.0f) < 0.05f, "Removed note: C# retuned to D"); }
        { auto q = fresh ([] (PolyTuneProcessor& r) { setParam (r, "formantShift", 0.0f); setParam (r, "throat", 150.0f); });
          float pk = 0; const float m = measure (*q, 69.3, 0.1, 430, 450, &pk); std::printf ("controls: throat 150%% pitch %.3f\n", m);
          check (std::abs (m - 69.0f) < 0.05f, "Throat changes tone, not pitch"); }
        for (int mode = 0; mode < 2; ++mode)
        {
            auto q = fresh ([mode] (PolyTuneProcessor& r) { setParam (r, "mode", (float) mode); setParam (r, "output", 6.0f); });
            float pk = 0; measure (*q, 69.3, 0.5, 430, 450, &pk);
            std::printf ("controls: hot input (+6 dB output) mode %d peak %.3f\n", mode, pk);
            check (pk <= 0.967f, "Clip Guard keeps the output peak at or below -0.3 dBFS (mode " + juce::String (mode) + ")");
        }
    }

    // Editor screenshots.
    {
        std::unique_ptr<juce::AudioProcessorEditor> ed (p->createEditor());
        ed->setSize (1120, 760);
        snapshot (*ed, out.getChildFile ("editor_auto.png"));
        for (auto* c : ed->getChildren())
            if (auto* b = dynamic_cast<juce::TextButton*> (c))
                if (b->getButtonText() == "NOTE EDITOR") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
        for (auto* c : ed->getChildren())
            if (auto* np = dynamic_cast<NoteEditorPanel*> (c))
                for (auto* cc : np->getChildren())
                    if (auto* b = dynamic_cast<juce::TextButton*> (cc))
                        if (b->getButtonText() == "FIT") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
        snapshot (*ed, out.getChildFile ("editor_notes.png"));
    }

    std::printf ("%s (%d failures)\n", failures == 0 ? "ALL PASS" : "FAILURES", failures);
    p->releaseResources();
    return failures == 0 ? 0 : 1;
}
