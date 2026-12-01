// End-to-end test of the Phase 3 multi-track features on real PolyTuneProcessor instances (several
// in one process, as Ableton runs them): C5 MIDI guide, C8 chord track + CHORD TARGETS, E2 LINK,
// C7 multi-track view, C6 MATCH TO LEAD, F3 BATCH APPLY / batch files. Screenshots go to ./out.
#include "../../src/plugin/PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "../../src/plugin/NoteEditor.h"
#include "../../src/plugin/MultiTrackUi.h"
#include "notes/MatchLead.h"
#include "notes/BatchJob.h"
#include <cstdio>
#include <functional>
#include <thread>

namespace { constexpr double kPi = 3.14159265358979323846; }

struct FakePlayHead : juce::AudioPlayHead
{
    double time = 0.0; bool playing = true; double bpm = 0.0;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p; p.setIsPlaying (playing); p.setTimeInSeconds (time);
        p.setTimeInSamples ((juce::int64) (time * 48000.0));
        if (bpm > 0.0) p.setBpm (bpm);
        return p;
    }
};

static int failures = 0;
static void check (bool ok, const juce::String& what) { std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8()); if (! ok) ++failures; }

static void setParam (PolyTuneProcessor& p, const char* id, float plain)
{
    auto* prm = p.apvts.getParameter (id);
    prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
}
static float getParam (PolyTuneProcessor& p, const char* id) { return p.apvts.getRawParameterValue (id)->load(); }

// A sung-like phrase: scoop in, vibrato after 0.3 s, fall at the end (like host_test's vocal).
struct VNote { double start, len, midi; double vib = 30.0; };
static juce::AudioBuffer<float> renderVocal (const std::vector<VNote>& notes, double seconds, double rate = 48000.0)
{
    juce::AudioBuffer<float> b (1, (int) (seconds * rate));
    b.clear();
    for (const auto& n : notes)
    {
        double phase = 0.0;
        for (int i = (int) (n.start * rate); i < (int) ((n.start + n.len) * rate) && i < b.getNumSamples(); ++i)
        {
            const double u = i / rate - n.start;
            double cents = 0.0;
            if (u < 0.12) cents -= 150.0 * std::pow (1.0 - u / 0.12, 2.0);
            if (u > n.len - 0.10) cents -= 200.0 * std::pow ((u - (n.len - 0.10)) / 0.10, 2.0);
            if (u > 0.30) cents += n.vib * std::min (1.0, (u - 0.30) / 0.2) * std::sin (2.0 * kPi * 5.5 * u);
            const double f0 = 440.0 * std::pow (2.0, (n.midi + cents / 100.0 - 69.0) / 12.0);
            phase += 2.0 * kPi * f0 / rate;
            const double env = std::min (1.0, u / 0.03) * std::min (1.0, (n.len - u) / 0.06);
            double v = 0.0;
            for (int k = 1; k <= 20; ++k)
            {
                const double fk = f0 * k;
                const double formant = std::exp (-std::pow ((fk - 700.0) / 300.0, 2.0)) + 0.6 * std::exp (-std::pow ((fk - 1200.0) / 400.0, 2.0)) + 0.05;
                v += formant * std::sin (phase * k) / k;
            }
            b.addSample (0, i, (float) (0.35 * env * v));
        }
    }
    return b;
}

static juce::AudioBuffer<float> renderTone (double midi, double seconds, double rate = 48000.0)
{
    juce::AudioBuffer<float> b (1, (int) (seconds * rate));
    const double f = 440.0 * std::pow (2.0, (midi - 69.0) / 12.0);
    for (int i = 0; i < b.getNumSamples(); ++i)
    {
        const double t = i / rate;
        double s = 0.0;
        for (int k = 1; k <= 6; ++k) s += std::sin (2.0 * kPi * f * k * t) / k;
        const double env = std::min (1.0, t / 0.02) * std::min (1.0, (seconds - t) / 0.02);
        b.setSample (0, i, (float) (0.1 * s * env));
    }
    return b;
}

static void writeWav (const juce::AudioBuffer<float>& b, const juce::File& f, double rate = 48000.0)
{
    f.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> os (f.createOutputStream().release());
    std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (os.get(), rate, (unsigned int) b.getNumChannels(), 24, {}, 0));
    os.release(); w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
}

static bool readWav (const juce::File& f, juce::AudioBuffer<float>& b, double& rate)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr) return false;
    b.setSize ((int) r->numChannels, (int) r->lengthInSamples);
    r->read (&b, 0, (int) r->lengthInSamples, 0, true, true);
    rate = r->sampleRate;
    return true;
}

// strongest pitch in [loHz, hiHz] around t0 (FFT, parabolic interpolation)
static float pitchIn (const juce::AudioBuffer<float>& b, double t0, float loHz, float hiHz, double rate = 48000.0, int order = 14)
{
    const int n = 1 << order; juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    const int s0 = (int) (t0 * rate);
    for (int i = 0; i < n && s0 + i < b.getNumSamples(); ++i)
        if (s0 + i >= 0) d[(size_t) i] = b.getSample (0, s0 + i) * (0.5f - 0.5f * std::cos (2.0f * (float) kPi * (float) i / (float) n));
    fft.performFrequencyOnlyForwardTransform (d.data());
    const float binHz = (float) rate / (float) n; int best = 1; float bv = 0;
    for (int k = (int) (loHz / binHz); k < (int) (hiHz / binHz); ++k) if (d[(size_t) k] > bv) { bv = d[(size_t) k]; best = k; }
    const float a = d[(size_t) best - 1], c = d[(size_t) best], e = d[(size_t) best + 1];
    const float off = 0.5f * (a - e) / (a - 2 * c + e);
    return 69.0f + 12.0f * std::log2 ((best + off) * binHz / 440.0f);
}
static float hzOf (float m) { return 440.0f * std::pow (2.0f, (m - 69.0f) / 12.0f); }
static float pitchNear (const juce::AudioBuffer<float>& b, double t0, float midi, double rate = 48000.0)
{
    return pitchIn (b, t0, hzOf (midi - 1.4f), hzOf (midi + 1.4f), rate);
}

static void snapshot (juce::Component& c, const juce::File& f)
{
    auto img = c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
    f.deleteFile();
    juce::FileOutputStream os (f); juce::PNGImageFormat png; png.writeImageToStream (img, os);
}

static std::unique_ptr<PolyTuneProcessor> makeProc (FakePlayHead& ph, int mode, const juce::File& audioFolder)
{
    std::unique_ptr<PolyTuneProcessor> q (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    q->audioFolder = audioFolder;
    q->setPlayHead (&ph);
    setParam (*q, "mode", (float) mode); setParam (*q, "key", 0); setParam (*q, "scale", 1); setParam (*q, "retune", 0);
    q->prepareToPlay (48000.0, 512);
    return q;
}

static bool waitJobs (PolyTuneProcessor& q, std::function<bool()> done, double seconds = 60.0)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    while (! done())
    {
        q.pollNoteEditorJobs();
        q.pollMultiTrack();
        if (juce::Time::getMillisecondCounterHiRes() - t0 > seconds * 1000.0) return false;
        juce::Thread::sleep (5);
    }
    q.pollNoteEditorJobs();
    q.pollMultiTrack();
    return true;
}

static bool importWav (PolyTuneProcessor& q, const juce::File& f, double at)
{
    juce::String err;
    if (! q.startImport (f, at, false, err)) return false;
    return waitJobs (q, [&] { return ! q.isImporting(); }) && q.hasImport();
}

// one processBlock pass of `seconds` from time t0, input = buf (mono), MIDI events (time, note, on)
struct MidiEv { double time; int note; bool on; };
static void runPass (PolyTuneProcessor& p, FakePlayHead& ph, double t0, double seconds, const juce::AudioBuffer<float>* in,
                     const std::vector<MidiEv>& midiEvents, juce::AudioBuffer<float>* record)
{
    const int block = 512; const double fs = 48000.0;
    juce::AudioBuffer<float> buf (2, block);
    const int blocks = (int) (seconds * fs / block);
    if (record) record->setSize (1, blocks * block);
    for (int b = 0; b < blocks; ++b)
    {
        ph.time = t0 + b * block / fs;
        const int s0 = (int) std::llround (ph.time * fs);
        for (int i = 0; i < block; ++i)
        {
            const float v = in != nullptr && s0 + i < in->getNumSamples() && s0 + i >= 0 ? in->getSample (0, s0 + i) : 0.0f;
            buf.setSample (0, i, v); buf.setSample (1, i, v);
        }
        juce::MidiBuffer midi;
        for (const auto& e : midiEvents)
        {
            const int off = (int) std::llround ((e.time - ph.time) * fs);
            if (off >= 0 && off < block) midi.addEvent (e.on ? juce::MidiMessage::noteOn (1, e.note, (juce::uint8) 100) : juce::MidiMessage::noteOff (1, e.note), off);
        }
        p.processBlock (buf, midi);
        if (record) record->copyFrom (0, b * block, buf, 0, 0, block);
        if (b % 4 == 0) { std::lock_guard<std::mutex> l (p.sessionMutex); p.noteHooks.pump(); }
        if (b % 8 == 0) p.pollMultiTrack();
    }
    p.pollMultiTrack();
}

static NoteEditorPanel* notePanelOf (juce::AudioProcessorEditor& ed)
{
    for (auto* c : ed.getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*> (c))
            if (b->getButtonText() == "NOTE EDITOR") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
    for (auto* c : ed.getChildren()) if (auto* np = dynamic_cast<NoteEditorPanel*> (c)) return np;
    return nullptr;
}

template <typename T> static T* findChild (juce::Component& root, std::function<bool (T&)> pred)
{
    for (auto* c : root.getChildren())
    {
        if (auto* t = dynamic_cast<T*> (c)) if (pred (*t)) return t;
        if (auto* r = findChild<T> (*c, pred)) return r;
    }
    return nullptr;
}
static juce::TextButton* buttonNamed (juce::Component& root, const juce::String& text)
{
    return findChild<juce::TextButton> (root, [&] (juce::TextButton& b) { return b.getButtonText() == text; });
}
static void click (juce::Component& root, const juce::String& text)
{
    if (auto* b = buttonNamed (root, text)) { if (b->getClickingTogglesState()) b->setToggleState (! b->getToggleState(), juce::dontSendNotification); if (b->onClick) b->onClick(); }
    else check (false, "button " + text + " exists");
}

static std::vector<polytune::notes::Note> notesOf (PolyTuneProcessor& q)
{
    std::lock_guard<std::mutex> l (q.sessionMutex);
    return q.noteHooks.session().notes();
}

static void pumpLinks (std::initializer_list<PolyTuneProcessor*> ps, int rounds = 3)
{
    for (int r = 0; r < rounds; ++r) for (auto* p : ps) p->pollLink();
}

// A MIDI file: notes given in seconds at `secBpm`, tempo meta event fileBpm.
static void writeMidi (const juce::File& f, const std::vector<std::array<double, 3>>& notes, double secBpm, double fileBpm)
{
    juce::MidiMessageSequence seq;
    const int ppq = 960;
    seq.addEvent (juce::MidiMessage::tempoMetaEvent ((int) std::lround (60.0e6 / fileBpm)), 0.0);
    for (const auto& n : notes)
    {
        const double on = n[0] * secBpm / 60.0 * ppq, off = n[1] * secBpm / 60.0 * ppq;
        seq.addEvent (juce::MidiMessage::noteOn (1, (int) n[2], (juce::uint8) 100), on);
        seq.addEvent (juce::MidiMessage::noteOff (1, (int) n[2]), off);
    }
    seq.updateMatchedPairs();
    juce::MidiFile mf; mf.setTicksPerQuarterNote (ppq); mf.addTrack (seq);
    f.deleteFile();
    juce::FileOutputStream os (f);
    mf.writeTo (os);
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    const juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("out");
    out.createDirectory();
    const juce::File audioDir = out.getChildFile ("audio_multi");
    audioDir.deleteRecursively(); audioDir.createDirectory();

    // The lead vocal (sung D4+20c, E4-25c, G4+15c, F4-30c) and a backing vocal sung roughly a
    // diatonic third below it, out of tune (B3+30c, C4+40c, E4-20c, D4-30c), same timing.
    const std::vector<VNote> leadNotes { { 0.10, 0.70, 62.20 }, { 0.88, 0.45, 63.75 }, { 1.40, 1.10, 67.15 }, { 2.58, 0.80, 64.70 } };
    const std::vector<VNote> backNotes { { 0.10, 0.70, 59.30, 12.0 }, { 0.88, 0.45, 60.40, 12.0 }, { 1.40, 1.10, 63.80, 12.0 }, { 2.58, 0.80, 61.70, 12.0 } };
    const auto leadAudio = renderVocal (leadNotes, 3.6), backAudio = renderVocal (backNotes, 3.6);
    const juce::File leadWav = out.getChildFile ("multi_lead.wav"), backWav = out.getChildFile ("multi_backing.wav");
    writeWav (leadAudio, leadWav); writeWav (backAudio, backWav);
    auto noteMid = [] (const polytune::notes::Note& n) { return 0.5 * (n.start + n.end); };

    // =====================================================================================
    // C5 MIDI guide
    // =====================================================================================
    std::printf ("\n== C5 MIDI guide ==\n");
    {
        // guide melody, out of key on purpose (so it can't be the auto-tune): C#4 F4 F#4 D#4,
        // written at 120 BPM into a file whose tempo event says 90 BPM
        const std::vector<std::array<double, 3>> guide { { 0.10, 0.80, 61 }, { 0.88, 1.33, 65 }, { 1.40, 2.50, 66 }, { 2.58, 3.38, 63 } };
        const juce::File mid = out.getChildFile ("multi_guide.mid");
        writeMidi (mid, guide, 120.0, 90.0);

        FakePlayHead ph; ph.bpm = 120.0; ph.playing = false;
        auto q = makeProc (ph, 0, audioDir);
        check (importWav (*q, leadWav, 0.0), "lead vocal imported (4 notes)");
        runPass (*q, ph, 0.0, 0.05, nullptr, {}, nullptr);   // the host reports 120 BPM
        juce::String msg;
        const bool ok = q->importMidiGuide (mid, 0.0, true, false, {}, msg);
        std::printf ("  %s\n", msg.toRawUTF8());
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            const auto& g = q->midiGuide.notes();
            check (ok && g.size() == 4 && std::abs (g[0].start - 0.10) < 1e-3 && std::abs (g[2].end - 2.50) < 1e-3,
                   "IMPORT MIDI with the DAW at 120 BPM: guide notes at the DAW tempo (file says 90)");
        }
        const auto ns = notesOf (*q);
        int good = 0;
        for (size_t i = 0; i < ns.size() && i < 4; ++i)
        {
            std::printf ("  sung %.2f -> %.2f (guide %d)\n", ns[i].originalCentre, ns[i].editedPitch, (int) guide[i][2]);
            if (ns[i].state == polytune::notes::NoteState::Manual && std::abs (ns[i].editedPitch - (float) guide[i][2]) < 1e-4f) ++good;
        }
        check (ns.size() == 4 && good == 4, "every detected note snapped to the guide pitch sounding at its time (" + juce::String (good) + "/4)");
        // and it is what you hear: offline render of the 2nd note (sung E4-25c, guide F4)
        juce::AudioBuffer<float> r; int rate = 0;
        const bool rok = ns.size() == 4 && q->renderOffline (ns[1].start, ns[1].end + 0.2, r, rate);
        const float heard = rok ? pitchIn (r, 0.12, 330, 365) : 0.0f;
        const juce::AudioBuffer<float> r3 = [&] { juce::AudioBuffer<float> x; int rr; if (ns.size() == 4) q->renderOffline (ns[2].start, ns[2].end, x, rr); return x; }();
        const float heard3 = r3.getNumSamples() > 0 ? pitchNear (r3, 0.35, 66.0f) : 0.0f;
        std::printf ("  rendered: note 2 %.3f (guide 65), note 3 %.3f (guide 66)\n", heard, heard3);
        check (std::abs (heard - 65.0f) < 0.1f && std::abs (heard3 - 66.0f) < 0.1f, "the render sounds the guide notes (F4, F#4), not the auto-tune (E4, G4)");

        // no DAW tempo: the file's tempo map (90 BPM) is used
        FakePlayHead ph2; ph2.playing = false;
        auto q2 = makeProc (ph2, 0, audioDir);
        juce::String msg2;
        q2->importMidiGuide (mid, 0.0, false, true, {}, msg2);
        std::printf ("  %s\n", msg2.toRawUTF8());
        {
            std::lock_guard<std::mutex> l (q2->multiMutex);
            const auto& g = q2->midiGuide.notes();
            check (g.size() == 4 && std::abs (g[0].start - 0.10 * 120.0 / 90.0) < 1e-3 && std::abs (g[3].end - 3.38 * 120.0 / 90.0) < 1e-3,
                   "no DAW tempo: the file's tempo (90 BPM) places the guide");
        }

        // selection only + any octave: guide an octave up, only the 3rd note selected
        auto q3 = makeProc (ph, 0, audioDir);
        importWav (*q3, leadWav, 0.0);
        runPass (*q3, ph, 0.0, 0.05, nullptr, {}, nullptr);
        const juce::File midUp = out.getChildFile ("multi_guide_up.mid");
        writeMidi (midUp, { { 0.10, 0.80, 73 }, { 0.88, 1.33, 77 }, { 1.40, 2.50, 78 }, { 2.58, 3.38, 75 } }, 120.0, 120.0);
        const auto n3 = notesOf (*q3);
        juce::String m3;
        q3->importMidiGuide (midUp, 0.0, true, true, { n3[2].id }, m3);
        const auto a3 = notesOf (*q3);
        check (a3[0].state == polytune::notes::NoteState::Auto && a3[1].state == polytune::notes::NoteState::Auto
               && std::abs (a3[2].editedPitch - 66.0f) < 1e-4f && a3[3].state == polytune::notes::NoteState::Auto,
               "selection only + ANY OCTAVE: only the selected note moved, to the guide's F#5 one octave down (" + juce::String (a3[2].editedPitch, 2) + ")");

        // the UI: drop the .mid on the Note Editor (selection empty = all notes)
        auto q4 = makeProc (ph, 0, audioDir);
        importWav (*q4, leadWav, 0.0);
        runPass (*q4, ph, 0.0, 0.05, nullptr, {}, nullptr);
        std::unique_ptr<juce::AudioProcessorEditor> ed (q4->createEditor());
        ed->setSize (1120, 760);
        auto* np = notePanelOf (*ed);
        check (np != nullptr && np->isInterestedInFileDrag ({ mid.getFullPathName() }), "the Note Editor accepts a dropped .mid");
        if (np != nullptr)
        {
            np->fileDragEnter ({ mid.getFullPathName() }, 10, 10);
            snapshot (*ed, out.getChildFile ("multi_guide_drop.png"));
            np->fileDragExit ({ mid.getFullPathName() });
            np->filesDropped ({ mid.getFullPathName() }, 300, 300);
            const auto a4 = notesOf (*q4);
            int g4 = 0;
            for (size_t i = 0; i < a4.size() && i < 4; ++i) if (std::abs (a4[i].editedPitch - (float) guide[i][2]) < 1e-4f) ++g4;
            check (g4 == 4, "drag-drop of the .mid: all 4 notes snapped to the guide");
            check (np->pianoRoll().canUndo() && np->pianoRoll().undo() && notesOf (*q4)[0].state == polytune::notes::NoteState::Auto, "the guide snap is one undo step");
            np->pianoRoll().redo();
            np->pianoRoll().zoomToFit();
            snapshot (*ed, out.getChildFile ("multi_guide.png"));
            ed->setSize (1080, 680);
            snapshot (*ed, out.getChildFile ("multi_guide_min.png"));
        }
    }

    // =====================================================================================
    // C8 chord track
    // =====================================================================================
    std::printf ("\n== C8 chord track ==\n");
    {
        FakePlayHead ph; ph.bpm = 120.0;
        auto q = makeProc (ph, 0, audioDir);
        // CHORD REC from MIDI while the DAW plays: C (0.5 s), hands up at 1.48, F at 1.5, release at 2.5
        q->chordRecord.store (true);
        std::vector<MidiEv> ev;
        for (int n : { 60, 64, 67 }) { ev.push_back ({ 0.5, n, true }); ev.push_back ({ 1.48, n, false }); }
        for (int n : { 65, 69, 72 }) { ev.push_back ({ 1.5, n, true }); ev.push_back ({ 2.5, n, false }); }
        for (int n : { 62, 66, 69, 72 }) { ev.push_back ({ 2.8, n, true }); }   // D7, held when the DAW stops
        runPass (*q, ph, 0.0, 3.5, nullptr, ev, nullptr);
        ph.playing = false;
        runPass (*q, ph, 3.5, 0.05, nullptr, {}, nullptr);
        q->chordRecord.store (false);
        std::string rec;
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            rec = q->chordTrack.serialize();
            const auto& c = q->chordTrack.chords();
            std::printf ("  recorded: %s\n", rec.c_str());
            check (c.size() == 3 && c[0].name() == "C" && std::abs (c[0].start - 0.5) < 0.002 && std::abs (c[0].end - 1.5) < 0.002
                   && c[1].name() == "F" && std::abs (c[1].end - 2.5) < 0.002 && c[2].name() == "D7" && std::abs (c[2].end - 3.5) < 0.02,
                   "CHORD REC: C 0.5-1.5 s, F 1.5-2.5 s, D7 2.8 s until the DAW stopped (from MIDI note times, sample accurate)");
        }

        // CHORD TARGETS: a tone at F#4+30c in C major goes to G4; under a D major chord it goes to F#4
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            q->chordTrack.clear();
            q->chordTrack.set (0.0, 2.0, 2, 0);   // D
        }
        q->chordTrackChanged();
        const auto tone = renderTone (66.3, 4.0);
        ph.playing = true;
        juce::AudioBuffer<float> rec1, rec2;
        runPass (*q, ph, 0.0, 3.0, &tone, {}, &rec1);
        setParam (*q, "chordTargets", 1.0f);
        runPass (*q, ph, 0.0, 3.0, &tone, {}, &rec2);
        const double lat = q->getLatencySamples() / 48000.0;
        const float off = pitchNear (rec1, 1.0 + lat, 66.5f), onChord = pitchNear (rec2, 1.0 + lat, 66.5f), after = pitchNear (rec2, 2.4 + lat, 66.5f);
        std::printf ("  F#4+30c: chord targets off %.3f, on (under D) %.3f, on (no chord after 2 s) %.3f\n", off, onChord, after);
        check (std::abs (off - 67.0f) < 0.06f, "without CHORD TARGETS: the scale (G4)");
        check (std::abs (onChord - 66.0f) < 0.06f, "CHORD TARGETS: under the D chord the live auto-tune goes to its chord tone F#4");
        check (std::abs (after - 67.0f) < 0.06f, "CHORD TARGETS: where there is no chord, the key / scale again");
        // the offline render follows the chord track too
        {
            juce::AudioBuffer<float> st (1, tone.getNumSamples());
            st.copyFrom (0, 0, tone, 0, 0, tone.getNumSamples());
            q->audioStore.clearRange (0.0, 4.0);
            q->audioStore.writeOffline (0.0, st.getReadPointer (0), st.getNumSamples());
            juce::AudioBuffer<float> r; int rate = 0;
            q->renderOffline (0.5, 2.8, r, rate);
            const float a = pitchNear (r, 0.4, 66.5f), b = pitchNear (r, 1.95, 66.5f, 48000.0);
            std::printf ("  render: under D %.3f, after %.3f\n", a, b);
            check (std::abs (a - 66.0f) < 0.06f && std::abs (b - 67.0f) < 0.06f, "RENDER follows CHORD TARGETS as playback does");
        }
        setParam (*q, "chordTargets", 0.0f);

        // SNAP TO SCALE with chord tones (editor), chord picker, persistence
        importWav (*q, leadWav, 0.0);
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            q->chordTrack.clear();
            q->chordTrack.set (0.0, 1.35, 9, 1);   // Am under the first two notes
        }
        q->chordTrackChanged();
        std::unique_ptr<juce::AudioProcessorEditor> ed (q->createEditor());
        ed->setSize (1120, 760);
        auto* np = notePanelOf (*ed);
        q->chordSnap.store (true);
        np->pianoRoll().selectAll();
        np->pianoRoll().snapSelectionToScale();
        auto ns = notesOf (*q);
        for (auto& n : ns) std::printf ("  sung %.2f -> %.2f\n", n.originalCentre, n.editedPitch);
        check (ns.size() == 4 && std::abs (ns[0].editedPitch - 64.0f) < 1e-4f && std::abs (ns[1].editedPitch - 64.0f) < 1e-4f
               && std::abs (ns[2].editedPitch - 67.0f) < 1e-4f && std::abs (ns[3].editedPitch - 65.0f) < 1e-4f,
               "SNAP TO SCALE + CHORD TONES: under Am D4 and E4 go to E4 (chord tones), later notes to the scale (G4, F4)");
        // chord picker: click at 2.1 s -> one bar at 120 BPM from the beat, up to the next chord
        auto& lane = np->chordLane();
        const auto menu = lane.menuAt (2.1);
        check (menu.getNumItems() >= 12 + 7, "chord picker menu: the key's chords + 12 roots (" + juce::String (menu.getNumItems()) + " items)");
        lane.applyMenu (1000 + 2 * 100 + 1, 2.1);   // Dm
        lane.applyMenu (1000 + 7 * 100 + 2, 4.2);   // G7 (empty space after Dm's bar)
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            const auto& c = q->chordTrack.chords();
            std::printf ("  after picking: %s\n", q->chordTrack.serialize().c_str());
            check (c.size() == 3 && c[1].name() == "Dm" && std::abs (c[1].start - 2.0) < 1e-6 && std::abs (c[1].end - 4.0) < 1e-6
                   && c[2].name() == "G7" && std::abs (c[2].start - 4.0) < 1e-6,
                   "chord picker: Dm on the beat at 2.0 s for one bar (to 4.0 s at 120 BPM), then G7 from 4.0 s");
        }
        lane.applyMenu (1000 + 0 * 100 + 0, 2.5);   // on the Dm: change it to C
        lane.applyMenu (1, 4.5);                    // delete G7
        {
            std::lock_guard<std::mutex> l (q->multiMutex);
            check (q->chordTrack.chords().size() == 2 && q->chordTrack.chords()[1].name() == "C", "picker on a chord changes it; Delete removes one");
        }
        check (q->chordTargetMaskAt (2.5) == polytune::notes::chordMask (0, 0), "the audio-thread chord table follows the edits");
        np->pianoRoll().zoomToFit();
        snapshot (*ed, out.getChildFile ("multi_chords.png"));
        ed->setSize (1080, 680);
        snapshot (*ed, out.getChildFile ("multi_chords_min.png"));

        // chords from a polyphonic MIDI guide
        {
            const juce::File chordsMid = out.getChildFile ("multi_chords.mid");
            writeMidi (chordsMid, { { 0, 1, 57 }, { 0, 1, 60 }, { 0, 1, 64 }, { 1, 2, 53 }, { 1, 2, 57 }, { 1, 2, 60 }, { 2, 3, 55 }, { 2, 3, 59 }, { 2, 3, 62 }, { 2, 3, 65 } }, 120.0, 120.0);
            juce::String m;
            q->importMidiGuide (chordsMid, 5.0, false, true, {}, m);
            const int made = q->chordsFromGuide();
            std::lock_guard<std::mutex> l (q->multiMutex);
            const auto* c1 = q->chordTrack.chordAt (5.5), *c2 = q->chordTrack.chordAt (6.5), *c3 = q->chordTrack.chordAt (7.5);
            check (made == 3 && c1 != nullptr && c1->name() == "Am" && c2 != nullptr && c2->name() == "F" && c3 != nullptr && c3->name() == "G7",
                   "CHORDS FROM GUIDE: Am F G7 from a chordal MIDI file");
        }

        // persistence (state save / load)
        q->setLinkGroup (3);
        q->setTrackName ("Lead Vox");
        q->linkSpeed.store (true);
        juce::MemoryBlock state;
        q->getStateInformation (state);
        std::string chordsBefore, guideBefore;
        { std::lock_guard<std::mutex> l (q->multiMutex); chordsBefore = q->chordTrack.serialize(); guideBefore = q->midiGuide.serialize(); }
        ed.reset();
        FakePlayHead ph2;
        auto q2 = makeProc (ph2, 0, audioDir);
        q2->setStateInformation (state.getData(), (int) state.getSize());
        {
            std::lock_guard<std::mutex> l (q2->multiMutex);
            check (q2->chordTrack.serialize() == chordsBefore && ! chordsBefore.empty() && q2->midiGuide.serialize() == guideBefore,
                   "chord track and MIDI guide are saved with the project");
        }
        check (q2->linkGroup() == 3 && q2->trackName() == "Lead Vox" && q2->linkSpeed.load() && q2->chordSnap.load(), "LINK group, track name, LINK SPEED, CHORD TONES saved");
        check (q2->chordTargetMaskAt (2.5) == polytune::notes::chordMask (0, 0), "a loaded chord track is live for CHORD TARGETS");
        check (! q2->apvts.state.hasProperty ("chordTrack") && ! q2->apvts.state.hasProperty ("linkGroup"), "no stray properties in the parameter state");
    }

    // =====================================================================================
    // E2 LINK, C7 multi-track view, C6 MATCH TO LEAD, F3 BATCH APPLY
    // =====================================================================================
    std::printf ("\n== E2 LINK ==\n");
    {
        FakePlayHead pha, phb, phc; pha.playing = phb.playing = phc.playing = false;
        auto a = makeProc (pha, 0, audioDir);   // lead
        auto b = makeProc (phb, 0, audioDir);   // backing
        auto c = makeProc (phc, 0, audioDir);   // another song part, other group
        check (a->linkId() != 0 && b->linkId() != 0 && a->linkId() != b->linkId(), "every instance gets its own link id");
        a->updateTrackProperties ({ "Lead Vox", juce::Colours::orange });
        b->setTrackName ("BV High");
        check (a->trackName() == "Lead Vox" && b->trackName() == "BV High" && c->trackName().startsWith ("PolyTune"), "track names: from the DAW, typed, or a default");
        a->setLinkGroup (1); b->setLinkGroup (1); c->setLinkGroup (2);
        pumpLinks ({ a.get(), b.get(), c.get() });
        const auto pa = a->linkedPeers(), pb = b->linkedPeers();
        check (pa.size() == 1 && pa[0].name == "BV High" && pb.size() == 1 && pb[0].name == "Lead Vox" && pb[0].colour == juce::Colours::orange && c->linkedPeers().empty(),
               "the two instances of group A find each other (names, DAW colour); group B's instance sees nobody");
        // key / scale
        setParam (*a, "key", 2); setParam (*a, "scale", 2);   // D minor
        pumpLinks ({ a.get(), b.get(), c.get() });
        check ((int) getParam (*b, "key") == 2 && (int) getParam (*b, "scale") == 2 && (int) getParam (*c, "key") == 0, "Key / Scale set on one instance arrive at its group (D Minor), not at the other group");
        setParam (*b, "key", 7); setParam (*b, "scale", 1);   // and back the other way: G major
        pumpLinks ({ a.get(), b.get(), c.get() });
        check ((int) getParam (*a, "key") == 7 && (int) getParam (*a, "scale") == 1, "... in both directions (G Major from the backing)");
        // chord track
        { std::lock_guard<std::mutex> l (b->multiMutex); b->chordTrack.set (0.0, 2.0, 7, 0); b->chordTrack.set (2.0, 4.0, 4, 1); }
        b->chordTrackChanged();
        pumpLinks ({ a.get(), b.get(), c.get() });
        { std::lock_guard<std::mutex> la (a->multiMutex); std::lock_guard<std::mutex> lb (b->multiMutex);
          check (a->chordTrack.serialize() == b->chordTrack.serialize() && a->chordTrack.chords().size() == 2, "the chord track is shared in the group"); }
        check (a->chordTargetMaskAt (3.0) == polytune::notes::chordMask (4, 1), "a synced chord track is live for CHORD TARGETS on the other instance");
        // speed: only with LINK SPEED
        setParam (*a, "retune", 150.0f);
        pumpLinks ({ a.get(), b.get() });
        check (std::abs (getParam (*b, "retune") - 0.0f) < 0.01f, "without LINK SPEED the retune speed stays per track");
        a->linkSpeed.store (true); b->linkSpeed.store (true);
        pumpLinks ({ a.get(), b.get() });
        check (std::abs (getParam (*b, "retune") - 150.0f) < 0.05f, "LINK SPEED on: Retune Speed synced (" + juce::String (getParam (*b, "retune"), 1) + " ms)");
        setParam (*b, "humanize", 40.0f); setParam (*b, "flexTune", 25.0f); setParam (*b, "noteRetune", 30.0f);
        pumpLinks ({ a.get(), b.get() });
        check (std::abs (getParam (*a, "humanize") - 40.0f) < 0.05f && std::abs (getParam (*a, "flexTune") - 25.0f) < 0.05f && std::abs (getParam (*a, "noteRetune") - 30.0f) < 0.05f,
               "LINK SPEED: Humanize, Flex-Tune and Note Transition synced too");
        // a new member takes the group's settings when it joins
        FakePlayHead phd; auto d = makeProc (phd, 0, audioDir);
        d->setLinkGroup (1);
        pumpLinks ({ d.get() }, 1);
        check ((int) getParam (*d, "key") == 7 && (int) getParam (*d, "scale") == 1, "an instance joining the group takes its Key / Scale");
        { std::lock_guard<std::mutex> l (d->multiMutex); check (d->chordTrack.chords().size() == 2, "... and its chord track"); }
        d.reset();
        pumpLinks ({ a.get(), b.get() });
        check (a->linkedPeers().size() == 1, "a deleted instance leaves the group");

        // registry thread safety: joins / leaves / snapshot reads from several threads
        {
            juce::SharedResourcePointer<polytune::link::InstanceRegistry> reg;
            std::atomic<bool> stop { false };
            std::atomic<long> reads { 0 };
            std::vector<std::thread> th;
            for (int k = 0; k < 4; ++k)
                th.emplace_back ([&, k]
                {
                    for (int i = 0; i < 2000; ++i)
                    {
                        auto n = reg->join();
                        n->setGroup (5 + (i + k) % 3);
                        n->setSnapshot (std::make_shared<polytune::link::PeerSnapshot>());
                        for (auto& m : reg->group (1)) { if (m->snapshot() != nullptr) ++reads; (void) m->displayName(); }
                        reg->publish (5 + i % 3, {});
                        reg->leave (n);
                    }
                });
            th.emplace_back ([&] { while (! stop.load()) for (auto& p : a->linkedPeers()) if (p.snap != nullptr) ++reads; });
            for (int k = 0; k < 4; ++k) th[(size_t) k].join();
            stop.store (true);
            th.back().join();
            check (reads.load() > 0 && reg->members().size() >= 3, "registry: 8000 joins / leaves on 4 threads while reading peers, no crash (" + juce::String ((juce::int64) reads.load()) + " reads)");
        }
        // the processor that called into another one is safe if that one is deleted: detach waits
        {
            FakePlayHead phe; auto e = makeProc (phe, 0, audioDir);
            auto node = juce::SharedResourcePointer<polytune::link::InstanceRegistry>()->find (e->linkId());
            e.reset();
            check (node != nullptr && ! node->callTarget ([] (polytune::link::LinkTarget&) {}), "a node of a deleted instance refuses calls (no dangling processor)");
        }
        // reset the shared settings for the next tests
        setParam (*a, "key", 0); setParam (*a, "scale", 1);
        pumpLinks ({ a.get(), b.get() });
        { std::lock_guard<std::mutex> l (a->multiMutex); a->chordTrack.clear(); }
        a->chordTrackChanged();
        pumpLinks ({ a.get(), b.get() });
        check ((int) getParam (*b, "key") == 0 && (int) getParam (*b, "scale") == 1, "back to C major on both");

        std::printf ("\n== C7 multi-track view / C6 MATCH TO LEAD ==\n");
        check (importWav (*a, leadWav, 0.0) && importWav (*b, backWav, 0.0), "lead and backing vocals imported on their tracks");
        a->refreshSnapshot(); b->refreshSnapshot();
        const auto la = notesOf (*a), lb = notesOf (*b);
        const auto peersB = b->linkedPeers();
        check (la.size() == 4 && lb.size() == 4 && peersB.size() == 1 && peersB[0].snap != nullptr && peersB[0].snap->notes.size() == 4,
               "the backing instance sees the lead's 4 notes (" + juce::String (peersB.empty() || peersB[0].snap == nullptr ? 0 : (int) peersB[0].snap->notes.size()) + ")");
        if (peersB.size() == 1 && peersB[0].snap != nullptr && peersB[0].snap->notes.size() == 4)
            check (std::abs (peersB[0].snap->notes[1].centre - 64.0f) < 1e-4f, "the lead's notes as they sound (auto-tuned E4)");

        std::unique_ptr<juce::AudioProcessorEditor> edb (b->createEditor());
        edb->setSize (1120, 760);
        auto* npb = notePanelOf (*edb);
        npb->pianoRoll().zoomToFit();
        // the lead's blobs are drawn (compare with them hidden)
        auto rollImg = [&] { return npb->pianoRoll().createComponentSnapshot (npb->pianoRoll().getLocalBounds(), true, 1.0f); };
        const auto withPeers = rollImg();
        npb->pianoRoll().hiddenPeers.insert (a->linkId());
        const auto without = rollImg();
        npb->pianoRoll().hiddenPeers.clear();
        int diff = 0;
        for (int y = 0; y < withPeers.getHeight(); y += 2)
            for (int x = 0; x < withPeers.getWidth(); x += 2)
                if (withPeers.getPixelAt (x, y) != without.getPixelAt (x, y)) ++diff;
        std::printf ("  multi-track view: %d pixels differ with the lead shown\n", diff);
        check (diff > 1000, "C7: the lead's notes are drawn behind the backing's (and SHOW TRACKS hides them)");
        npb->pianoRoll().selectAll();   // (nothing is changed by drawing: read-only)
        check (notesOf (*a)[0].state == polytune::notes::NoteState::Auto, "the lead's notes are read-only from the backing editor");
        npb->pianoRoll().setSelection ({});
        snapshot (*edb, out.getChildFile ("multi_tracks.png"));

        // MATCH TO LEAD through the panel: lead = "Lead Vox", 3rd below, pitch only
        auto& mu = npb->multiUi();
        npb->resized();
        for (int i = 0; i < 3; ++i) { b->pollLink(); }
        npb->pollMulti();   // the panel's 10 Hz timer
        check (mu.lead->getNumItems() == 1 && mu.lead->getText() == "Lead Vox", "LEAD menu lists the linked lead (" + mu.lead->getText() + ")");
        mu.interval->setSelectedId (4, juce::dontSendNotification);   // 3rd below
        mu.mDrift->setToggleState (false, juce::dontSendNotification);
        mu.mVib->setToggleState (false, juce::dontSendNotification);
        click (*npb, "MATCH TO LEAD");
        auto mb = notesOf (*b);
        const float want3rd[] { 59.0f, 60.0f, 64.0f, 62.0f };   // D E G F -> B C E D
        int good = 0;
        for (size_t i = 0; i < mb.size() && i < 4; ++i)
        {
            std::printf ("  backing sung %.2f -> %.2f (lead sounds %.2f)\n", mb[i].originalCentre, mb[i].editedPitch, i < la.size() ? notesOf (*a)[i].originalCentre : 0.0f);
            if (std::abs (mb[i].editedPitch - want3rd[i]) < 1e-4f) ++good;
        }
        check (good == 4, "MATCH TO LEAD, 3rd below: B3 C4 E4 D4 under D4 E4 G4 F4 (" + juce::String (good) + "/4) - " + mu.matchInfo->getText());
        {   // heard: render the backing's 3rd note (sung E4-20c -> E4)... and 1st (B3+30c -> B3)
            juce::AudioBuffer<float> r; int rate = 0;
            b->renderOffline (mb[0].start, mb[0].end, r, rate);
            const float h0 = pitchNear (r, 0.25, 59.0f);
            std::printf ("  backing note 1 rendered at %.3f\n", h0);
            check (std::abs (h0 - 59.0f) < 0.1f, "the backing's render sounds the matched pitch (B3)");
        }
        // unison with drift + vibrato: the backing follows the lead's pitch shape
        mu.interval->setSelectedId (1, juce::dontSendNotification);
        mu.mDrift->setToggleState (true, juce::dontSendNotification);
        mu.mVib->setToggleState (true, juce::dontSendNotification);
        npb->pianoRoll().setSelection ({ mb[2].id });   // the long G4 note only
        click (*npb, "MATCH TO LEAD");
        mb = notesOf (*b);
        const auto snapA = b->linkedPeers()[0].snap;
        const auto& L = snapA->notes[2];
        const auto& n2 = mb[2];
        double maxErr = 0.0; int cnt = 0;
        for (double t = std::max (n2.stableStart, L.stableStart) + 0.03; t < std::min (n2.stableEnd, L.stableEnd) - 0.03; t += 0.01, ++cnt)
            maxErr = std::max (maxErr, (double) std::abs (n2.mapPitch (t, polytune::notes::curvePitchAt (n2, t)) - (L.centre + L.shapeAt (t))));
        std::printf ("  unison + drift + vibrato: %d points, max %.1f cents from the lead's line; others untouched: %.2f\n", cnt, maxErr * 100.0, mb[0].editedPitch);
        check (cnt > 40 && maxErr < 0.03 && std::abs (mb[2].editedPitch - 67.0f) < 1e-4f && std::abs (mb[0].editedPitch - 59.0f) < 1e-4f,
               "MATCH TO LEAD unison + DRIFT + VIBRATO on the selected note: it follows the lead's pitch line (within 3 cents)");
        {   // heard: the backing's G4 now has the lead's 30-cent vibrato (it was sung with 12)
            juce::AudioBuffer<float> r; int rate = 0;
            b->renderOffline (n2.start, n2.end, r, rate);
            float lo = 1e9f, hi = -1e9f;
            for (double t = 0.45; t < 0.95; t += 0.02) { const float m = pitchIn (r, t, 370, 420, 48000.0, 12); lo = std::min (lo, m); hi = std::max (hi, m); }
            std::printf ("  rendered vibrato swing of the matched note: %.1f cents peak-to-peak\n", (hi - lo) * 100.0f);
            check (hi - lo > 0.35f, "the render carries the lead's vibrato (> 35 cents peak-to-peak)");
        }
        check (mu.mTiming->isEnabled(), "TIMING (match to lead) is enabled now that timing edits (D1) exist");
        snapshot (*edb, out.getChildFile ("multi_match.png"));
        // the inspector's new sections
        if (auto* vp = findChild<juce::Viewport> (*npb, [] (juce::Viewport&) { return true; }))
        {
            vp->setViewPosition (0, 900);
            snapshot (*edb, out.getChildFile ("multi_inspector1.png"));
            vp->setViewPosition (0, 1250);
            snapshot (*edb, out.getChildFile ("multi_inspector2.png"));
            edb->setSize (1080, 680);
            snapshot (*edb, out.getChildFile ("multi_inspector2_min.png"));
            vp->setViewPosition (0, 0);
            snapshot (*edb, out.getChildFile ("multi_tracks_min.png"));
            edb->setSize (1120, 760);
        }

        std::printf ("\n== F3 BATCH APPLY ==\n");
        importWav (*c, leadWav, 0.0);
        const auto cBefore = notesOf (*c);
        auto& bk = *mu.bKey; auto& bs = *mu.bScale;
        bk.setSelectedId (2 + 1, juce::dontSendNotification);   // D
        bs.setSelectedId (1 + 1, juce::dontSendNotification);   // Major
        click (*npb, "BATCH APPLY (THIS + LINKED)");
        std::printf ("  %s\n", mu.batchInfo->getText().toRawUTF8());
        const auto dMajor = b->maskForKeyScale (2, 1);
        auto allOnScale = [&] (PolyTuneProcessor& q)
        {
            int on = 0; const auto ns = notesOf (q);
            for (auto& n : ns)
                if (n.state == polytune::notes::NoteState::Manual && dMajor[(size_t) (((int) std::lround (n.editedPitch) % 12 + 12) % 12)]
                    && std::abs (n.editedPitch - std::round (n.editedPitch)) < 1e-4f && std::abs (n.editedPitch - n.originalCentre) < 1.01f) ++on;
            return on == (int) ns.size() && on > 0;
        };
        check (allOnScale (*a) && allOnScale (*b), "BATCH APPLY: every note of the lead AND the backing snapped to D major");
        check ((int) getParam (*a, "key") == 2 && (int) getParam (*b, "key") == 2 && (int) getParam (*c, "key") == 0, "BATCH APPLY sets the key on the linked tracks only");
        const auto cAfter = notesOf (*c);
        check (cAfter.size() == cBefore.size() && cAfter[0].state == polytune::notes::NoteState::Auto, "the track in another group is untouched");
        check (mu.batchInfo->getText().contains ("2 track"), "status: " + mu.batchInfo->getText());
        // drift correction via the preset
        polytune::link::BatchPreset pr; pr.key = 2; pr.scale = 1; pr.snap = false; pr.centre = 0.5f; pr.drift = 1.0f;
        int inst = 0;
        const auto before = notesOf (*a);
        a->batchApplyToGroup (pr, inst);
        const auto after = notesOf (*a);
        check (inst == 2 && after.size() == before.size() && after[0].driftScale == 0.0f, "BATCH APPLY with CENTER 50% / DRIFT 100%: drift removed on both");
        pumpLinks ({ a.get(), b.get(), c.get() });
    }

    // =====================================================================================
    // F3 offline batch of audio files
    // =====================================================================================
    std::printf ("\n== F3 batch files ==\n");
    {
        FakePlayHead ph; ph.playing = false;
        auto q = makeProc (ph, 0, audioDir);
        const juce::File inDir = out.getChildFile ("batch_in"), outDir = out.getChildFile ("batch_out");
        inDir.deleteRecursively(); outDir.deleteRecursively(); inDir.createDirectory();
        const juce::File f1 = inDir.getChildFile ("vocal.wav"), f2 = inDir.getChildFile ("tone F#+30.wav"), f3 = inDir.getChildFile ("tone C#+40 44k.wav");
        writeWav (leadAudio, f1);
        writeWav (renderTone (66.3, 1.5), f2);
        writeWav (renderTone (61.4, 1.5, 44100.0), f3, 44100.0);
        polytune::link::BatchPreset pr; pr.key = 2; pr.scale = 1; pr.snap = true;   // D major
        juce::String err;
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        check (q->startBatch ({ f1, f2, f3 }, outDir, pr, err), "batch started " + err);
        float lastProg = 0.0f; bool monotonic = true, sawMid = false;
        const bool fin = waitJobs (*q, [&] { const float pg = q->batchProgress(); if (q->isBatchRunning()) { if (pg + 1e-4f < lastProg) monotonic = false; if (pg > 0.1f && pg < 0.9f) sawMid = true; lastProg = pg; } return ! q->isBatchRunning(); }, 120.0);
        std::printf ("  %s (%.1f s)\n", q->batchStatus().toRawUTF8(), (juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0);
        check (fin && q->lastBatchResults.size() == 3 && q->lastBatchResults[0].ok && q->lastBatchResults[1].ok && q->lastBatchResults[2].ok, "batch: 3 files analysed, corrected and written");
        check (monotonic && sawMid, "batch progress rises steadily from 0 to 1 (monotonic " + juce::String ((int) monotonic) + ", seen between 10% and 90% " + juce::String ((int) sawMid) + ")");
        juce::AudioBuffer<float> o; double rate = 0.0;
        const juce::File o1 = polytune::notes::BatchJob::outputFileFor (outDir, f1);
        if (readWav (o1, o, rate))
        {
            const float p1 = pitchNear (o, 0.45, 62.0f, rate), p2 = pitchNear (o, 1.05, 64.0f, rate), p3 = pitchNear (o, 2.05, 67.0f, rate), p4 = pitchNear (o, 2.95, 64.5f, rate);
            std::printf ("  vocal.wav -> %.3f %.3f %.3f %.3f (want 62 64 67 64), %d samples (in %d)\n", p1, p2, p3, p4, o.getNumSamples(), leadAudio.getNumSamples());
            check (std::abs (p1 - 62.0f) < 0.1f && std::abs (p2 - 64.0f) < 0.1f && std::abs (p3 - 67.0f) < 0.1f && std::abs (p4 - 64.0f) < 0.1f && o.getNumSamples() == leadAudio.getNumSamples(),
                   "batch output of the vocal: every note on D major (F4-30c -> E4, not F#), same length");
        }
        else check (false, "batch output 1 readable");
        if (readWav (polytune::notes::BatchJob::outputFileFor (outDir, f2), o, rate))
        {
            const float p = pitchNear (o, 0.5, 66.3f, rate);
            std::printf ("  tone F#+30 -> %.3f\n", p);
            check (std::abs (p - 66.0f) < 0.05f, "batch: F#4+30c -> F#4 (in D major)");
        }
        else check (false, "batch output 2 readable");
        if (readWav (polytune::notes::BatchJob::outputFileFor (outDir, f3), o, rate))
        {
            const float p = pitchNear (o, 0.5, 61.4f, rate);
            std::printf ("  tone C#+40 (44.1 kHz) -> %.3f at %.0f Hz\n", p, rate);
            check (std::abs (p - 61.0f) < 0.05f && std::abs (rate - 44100.0) < 1.0, "batch: a 44.1 kHz file stays 44.1 kHz, C#4+40c -> C#4");
        }
        else check (false, "batch output 3 readable");

        // cancel: 6 long files, cancel early
        juce::Array<juce::File> many;
        const auto longVox = renderVocal ({ { 0.1, 9.0, 62.2 }, { 9.3, 9.0, 64.7 } }, 20.0);
        for (int i = 0; i < 6; ++i) { const juce::File f = inDir.getChildFile ("long " + juce::String (i) + ".wav"); writeWav (longVox, f); many.add (f); }
        const juce::File outDir2 = out.getChildFile ("batch_out_cancel");
        outDir2.deleteRecursively();
        q->startBatch (many, outDir2, pr, err);
        waitJobs (*q, [&] { return q->batchProgress() > 0.05f || ! q->isBatchRunning(); });
        const auto tc = juce::Time::getMillisecondCounterHiRes();
        q->cancelBatch();
        waitJobs (*q, [&] { return ! q->isBatchRunning(); });
        const double stopMs = juce::Time::getMillisecondCounterHiRes() - tc;
        const int written = outDir2.getNumberOfChildFiles (juce::File::findFiles, "*.wav");
        std::printf ("  cancelled: %s, %d file(s) written, stopped in %.0f ms\n", q->batchStatus().toRawUTF8(), written, stopMs);
        check (q->batchStatus().contains ("cancelled") && written < 6 && stopMs < 2000.0 && outDir2.getNumberOfChildFiles (juce::File::findFiles, "*.part") == 0,
               "CANCEL stops the batch quickly, no partial files left");

        // the UI
        std::unique_ptr<juce::AudioProcessorEditor> ed (q->createEditor());
        ed->setSize (1120, 760);
        auto* np = notePanelOf (*ed);
        q->startBatch (many, outDir2, pr, err);
        waitJobs (*q, [&] { return q->batchProgress() > 0.1f || ! q->isBatchRunning(); });
        np->pollMulti();   // the panel's 10 Hz timer
        if (auto* vp = findChild<juce::Viewport> (*np, [] (juce::Viewport&) { return true; })) vp->setViewPosition (0, 1300);
        snapshot (*ed, out.getChildFile ("multi_batch.png"));
        check (np->multiUi().bCancel->isEnabled() && np->multiUi().batchProgress > 0.0, "the BATCH section shows progress and enables CANCEL while running");
        np->multiUi().bCancel->onClick();
        waitJobs (*q, [&] { return ! q->isBatchRunning(); });
        ed.reset();
    }

    std::printf ("\n%s (%d failures)\n", failures == 0 ? "ALL PASS" : "FAILURES", failures);
    return failures == 0 ? 0 : 1;
}
