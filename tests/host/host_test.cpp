// End-to-end test of the PolyTune plugin processor: auto-tune, capture, note edit override,
// state save/load, and editor screenshots.
#include "../../src/plugin/PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "../../src/plugin/NoteEditor.h"
#include <cstdio>
#include <functional>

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
            if (p.noteHooks.capturing()) p.audioStore.ensure (ph.time - 0.5, ph.time + 6.0);   // what the plugin's timer does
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

// =====================================================================================
//  Note editor features (own block): IMPORT AUDIO (+ auto-align), AUTO CAPTURE, saved audio,
//  per-note gain / mute / formant in the engines and the preview, offline render and exports.
// =====================================================================================
using CheckFn = std::function<void (bool, const juce::String&)>;

static std::unique_ptr<PolyTuneProcessor> makeProc (FakePlayHead& ph, int mode, const juce::File& audioFolder)
{
    std::unique_ptr<PolyTuneProcessor> q (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    q->audioFolder = audioFolder;
    q->setPlayHead (&ph);
    setParam (*q, "mode", (float) mode); setParam (*q, "key", 0); setParam (*q, "scale", 1); setParam (*q, "retune", 0);
    q->prepareToPlay (48000.0, 512);
    return q;
}

// Waits (message thread) for the background jobs; false on timeout.
static bool waitJobs (PolyTuneProcessor& q, std::function<bool()> done, double seconds = 60.0)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    while (! done())
    {
        q.pollNoteEditorJobs();
        if (juce::Time::getMillisecondCounterHiRes() - t0 > seconds * 1000.0) return false;
        juce::Thread::sleep (5);
    }
    q.pollNoteEditorJobs();
    return true;
}

static float rmsOf (const float* x, int n) { double s = 0; for (int i = 0; i < n; ++i) s += (double) x[i] * x[i]; return n > 0 ? (float) std::sqrt (s / n) : 0.0f; }

static float storeRms (PolyTuneProcessor& q, double t0, double t1)
{
    std::vector<float> v ((size_t) ((t1 - t0) * 48000.0));
    q.audioStore.read (t0, v.data(), (int) v.size());
    return rmsOf (v.data(), (int) v.size());
}

static float spectralCentroid (const juce::AudioBuffer<float>& b, double t0)
{
    const int order = 14, n = 1 << order; juce::dsp::FFT fft (order);
    std::vector<float> d ((size_t) n * 2, 0.0f);
    const int s0 = (int) (t0 * 48000.0);
    for (int i = 0; i < n && s0 + i < b.getNumSamples(); ++i)
        d[(size_t) i] = b.getSample (0, s0 + i) * (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * i / n));
    fft.performFrequencyOnlyForwardTransform (d.data());
    double num = 0, den = 0;
    for (int k = 1; k < n / 2; ++k) { const double f = k * 48000.0 / n; num += f * d[(size_t) k]; den += d[(size_t) k]; }
    return den > 0 ? (float) (num / den) : 0.0f;
}

static void noteEditorFeatureTests (const CheckFn& check, const juce::File& out)
{
    using namespace polytune::notes;
    const juce::File audioDir = out.getChildFile ("audio_sidecar");
    audioDir.deleteRecursively();
    audioDir.createDirectory();

    // The test vocal (4 sung notes) rendered once at 48 kHz and at 44.1 kHz (FLAC).
    const double truthStart[] = { 0.10, 0.88, 1.40, 2.58 }, truthMidi[] = { 62.20, 63.75, 67.15, 64.70 };
    juce::AudioBuffer<float> vox (1, (int) (3.6 * 48000));
    for (int i = 0; i < vox.getNumSamples(); ++i) vox.setSample (0, i, vocal (i / 48000.0, 0));
    const juce::File wavFile = out.getChildFile ("import_vocal.wav"), flacFile = out.getChildFile ("import_vocal_44k.flac");
    {
        wavFile.deleteFile();
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> os (wavFile.createOutputStream().release());
        std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (os.get(), 48000.0, 1, 24, {}, 0));
        os.release(); w->writeFromAudioSampleBuffer (vox, 0, vox.getNumSamples());
    }
    {
        flacFile.deleteFile();
        juce::AudioBuffer<float> v44 (2, (int) (3.6 * 44100));   // stereo file: imported as the channel average
        std::vector<float> r ((size_t) v44.getNumSamples());
        juce::LagrangeInterpolator li; li.process (48000.0 / 44100.0, vox.getReadPointer (0), r.data(), (int) r.size(), vox.getNumSamples(), 0);
        for (int i = 0; i < v44.getNumSamples(); ++i) { v44.setSample (0, i, 1.2f * r[(size_t) i]); v44.setSample (1, i, 0.8f * r[(size_t) i]); }
        juce::FlacAudioFormat flac;
        std::unique_ptr<juce::OutputStream> os (flacFile.createOutputStream().release());
        std::unique_ptr<juce::AudioFormatWriter> w (flac.createWriterFor (os.get(), 44100.0, 2, 24, {}, 0));
        os.release(); w->writeFromAudioSampleBuffer (v44, 0, v44.getNumSamples());
    }

    auto notesMatch = [&] (PolyTuneProcessor& q, double offset, int& good, int& count)
    {
        std::lock_guard<std::mutex> l (q.sessionMutex);
        good = 0; count = 0;
        for (auto& n : q.noteHooks.session().notes())
        {
            if (n.start < offset - 0.5 || n.start > offset + 4.0) continue;
            ++count;
            std::printf ("  import note %.3f-%.3f centre %.3f\n", n.start, n.end, n.originalCentre);
            for (int k = 0; k < 4; ++k)
                if (std::abs (n.start - (offset + truthStart[k])) < 0.06 && std::abs (n.originalCentre - truthMidi[k]) < 0.08) ++good;
        }
    };

    FakePlayHead ph;
    // ---- IMPORT AUDIO: no real-time pass at all -------------------------------------------------
    {
        auto q = makeProc (ph, 0, audioDir);
        juce::String err;
        const bool started = q->startImport (wavFile, 2.0, false, err);
        float maxProgress = 0.0f;
        const bool finished = waitJobs (*q, [&] { maxProgress = juce::jmax (maxProgress, q->importProgress()); return ! q->isImporting(); });
        std::printf ("import: %s, status '%s'\n", err.toRawUTF8(), q->noteJobStatus().toRawUTF8());
        int good = 0, count = 0; notesMatch (*q, 2.0, good, count);
        check (started && finished && count == 4 && good == 4, "IMPORT AUDIO (WAV at 2.0 s, no playback): 4 notes at the sung times + 2 s, centres within 8 cents");
        check (q->hasImport() && std::abs (q->lastImportStart() - 2.0) < 1e-9, "import placed at 2.0 s");
        // the AudioStore holds the file, sample for sample (16-bit), at 2.0 s
        std::vector<float> st ((size_t) vox.getNumSamples());
        q->audioStore.read (2.0, st.data(), (int) st.size());
        float maxErr = 0.0f;
        for (int i = 0; i < vox.getNumSamples(); ++i) maxErr = juce::jmax (maxErr, std::abs (st[(size_t) i] - vox.getSample (0, i)));
        check (maxErr < 2.0f / 32767.0f && ! q->audioStore.hasAudio (1.0) && q->audioStore.hasAudio (5.0), "AudioStore holds the imported file at 2.0 s (max error " + juce::String (maxErr * 32767.0f, 2) + " LSB)");
        {
            std::lock_guard<std::mutex> l (q->sessionMutex);
            const auto& s = q->noteHooks.session();
            check (s.isCovered (2.1) && s.isCovered (5.5) && ! s.isCovered (1.0) && s.waveformBinCount() >= 3500, "imported range covered (AUTO CAPTURE leaves it alone) and has a waveform");
        }
        // a 44.1 kHz stereo FLAC, placed at 10 s: resampled into the 48 kHz store
        const bool started2 = q->startImport (flacFile, 10.0, false, err);
        waitJobs (*q, [&] { return ! q->isImporting(); });
        notesMatch (*q, 10.0, good, count);
        const float rmsA = storeRms (*q, 2.0, 5.6), rmsB = storeRms (*q, 10.0, 13.6);
        std::printf ("import 44.1k flac: rms %.4f vs %.4f\n", rmsB, rmsA);
        check (started2 && count == 4 && good == 4 && std::abs (rmsB / rmsA - 1.0f) < 0.02f, "IMPORT AUDIO of a 44.1 kHz stereo FLAC: same notes, audio resampled into the store");
        {
            int g0 = 0, c0 = 0; notesMatch (*q, 2.0, g0, c0);
            check (c0 == 4 && g0 == 4, "the first import is still there");
        }
        // bad file
        juce::String err3;
        const juce::File bad = out.getChildFile ("not_audio.wav");
        bad.replaceWithText ("hello");
        q->startImport (bad, 0.0, false, err3);
        waitJobs (*q, [&] { return ! q->isImporting(); });
        check (q->noteJobStatus().startsWith ("Import failed"), "a file that is not audio is refused: " + q->noteJobStatus());

        // nudge: the import moves with its notes and audio
        double startBefore = 0.0;
        { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) if (n.start > 9.5) { startBefore = n.start; break; } }
        q->nudgeImport (0.05);
        double startAfter = 0.0;
        { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) if (n.start > 9.5) { startAfter = n.start; break; } }
        check (std::abs (q->lastImportStart() - 10.05) < 1e-9 && std::abs (startAfter - startBefore - 0.05) < 0.002
               && std::abs (storeRms (*q, 10.05, 13.65) / rmsB - 1.0f) < 0.01f && storeRms (*q, 10.0, 10.04) < 1e-6f,
               "nudge +50 ms moves the import's notes and audio");

        // offline render and exports of the imported vocal (auto-tune: C major)
        {
            juce::AudioBuffer<float> r; int rate = 0;
            double n2s = 2.88, n2e = 3.33;
            { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) if (n.start > 2.5 && n.start < 3.2) { n2s = n.start; n2e = n.end; } }
            const bool ok = q->renderOffline (n2s, n2e + 0.2, r, rate);
            const float m = ok ? pitchIn (r, 0.12, 315, 345) : 0.0f;
            std::printf ("render: note 2 (sung 63.75) rendered at %.3f\n", m);
            check (ok && rate == 48000 && std::abs (m - 64.0f) < 0.1f, "RENDER: offline render of the stored audio is auto-tuned (63.75 -> E4)");
            const juce::File mid = out.getChildFile ("export_test.mid");
            const bool okMidi = q->exportMidi (mid, {}, true);
            juce::MidiFile mf; juce::FileInputStream is (mid);
            std::vector<int> pitches; int bends = 0;
            if (okMidi && mf.readFrom (is))
                for (int t = 0; t < mf.getNumTracks(); ++t)
                    for (auto* e : *mf.getTrack (t))
                    {
                        if (e->message.isNoteOn()) pitches.push_back (e->message.getNoteNumber());
                        if (e->message.isPitchWheel()) ++bends;
                    }
            std::printf ("midi: %d notes, %d bends\n", (int) pitches.size(), bends);
            check (pitches.size() == 8 && pitches[0] == 62 && pitches[1] == 64 && pitches[2] == 67 && pitches[3] == 65 && bends > 50,
                   "EXPORT MIDI: both imports as 8 notes (62 64 67 65 x2) with pitch bend");
            const juce::File folder = out.getChildFile ("export_notes");
            folder.deleteRecursively();
            std::vector<uint32_t> ids;
            { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) if (n.start < 6.0) ids.push_back (n.id); }
            const auto files = q->exportNotesAudio (folder, ids, false);
            const auto phr = q->exportNotesAudio (folder, ids, true, 0.3);
            bool lensOk = files.size() == 4;
            for (auto& f : files)
            {
                juce::AudioFormatManager fm; fm.registerBasicFormats();
                std::unique_ptr<juce::AudioFormatReader> rd (fm.createReaderFor (f));
                lensOk = lensOk && rd != nullptr && rd->lengthInSamples > 0.3 * 48000 && rd->lengthInSamples < 1.3 * 48000;
            }
            check (lensOk && phr.size() == 1, "EXPORT notes as WAV: 4 note files, 1 phrase file (" + juce::String (files.size()) + ", " + juce::String (phr.size()) + ")");
        }
    }

    // ---- IMPORT AUDIO + auto-align to the playing input ---------------------------------------
    {
        auto q = makeProc (ph, 0, audioDir);
        juce::String err;
        q->startImport (wavFile, 2.0, true, err);   // placed at 2.0, but the clip really starts at 2.3
        waitJobs (*q, [&] { return ! q->isImporting(); });
        check (q->isAlignPending(), "auto-align armed after the import");
        const int block = 512; const double clip = 2.3;
        juce::AudioBuffer<float> buf (2, block); juce::MidiBuffer midi;
        ph.playing = true;
        for (int b = 0; b < (int) (9.0 * 48000 / block); ++b)
        {
            ph.time = b * block / 48000.0;
            for (int i = 0; i < block; ++i)
            {
                const int idx = (int) std::lround ((ph.time + i / 48000.0 - clip) * 48000.0);
                const float v = idx >= 0 && idx < vox.getNumSamples() ? vox.getSample (0, idx) : 0.0f;
                buf.setSample (0, i, v); buf.setSample (1, i, v);
            }
            q->processBlock (buf, midi);
            if (b % 4 == 0) { q->pollNoteEditorJobs(); std::lock_guard<std::mutex> l (q->sessionMutex); q->noteHooks.pump(); q->audioStore.ensure (ph.time - 0.5, ph.time + 6.0); }
        }
        waitJobs (*q, [&] { return ! q->isAlignPending(); }, 20.0);
        std::printf ("auto-align: import now at %.5f (%s)\n", q->lastImportStart(), q->noteJobStatus().toRawUTF8());
        int good = 0, count = 0; notesMatch (*q, clip, good, count);
        std::vector<float> st ((size_t) vox.getNumSamples());
        q->audioStore.read (clip, st.data(), (int) st.size());
        float maxErr = 0.0f;
        for (int i = 0; i < vox.getNumSamples(); ++i) maxErr = juce::jmax (maxErr, std::abs (st[(size_t) i] - vox.getSample (0, i)));
        check (std::abs (q->lastImportStart() - clip) < 0.0005 && good == 4 && count == 4,
               "AUTO-ALIGN: the first playback moved the import from 2.0 s to the clip at 2.3 s (" + juce::String (q->lastImportStart(), 5) + ")");
        check (maxErr < 0.02f, "auto-aligned audio lines up with the input (max diff " + juce::String (maxErr, 4) + ")");
    }

    // ---- AUTO CAPTURE (on by default) + saved audio ----------------------------------------------
    juce::MemoryBlock stateA;
    juce::String idA;
    {
        auto q = makeProc (ph, 0, audioDir);
        check (q->noteHooks.autoCapture.load(), "AUTO CAPTURE is on by default");
        runPass (*q, ph, 3.6, nullptr, vocal);   // no CAPTURE press
        int good = 0, count = 0; notesMatch (*q, 0.0, good, count);
        check (count == 4 && good == 4, "AUTO CAPTURE: playing the vocal once captured its 4 notes without pressing CAPTURE");
        const float rms1 = storeRms (*q, 1.5, 2.4);
        { std::lock_guard<std::mutex> l (q->sessionMutex); auto& s = q->noteHooks.session(); s.setEditedPitch (s.notes()[2].id, 69.0f); s.publish(); }
        gToneMidi = 57.0; gToneGain = 0.2;
        runPass (*q, ph, 3.6, nullptr, tone);    // a different take over the same time
        size_t nAfter = 0;
        {
            std::lock_guard<std::mutex> l (q->sessionMutex);
            const auto& s = q->noteHooks.session();
            nAfter = s.notes().size();
            int g2 = 0;
            for (auto& n : s.notes())
            {
                std::printf ("  after 2nd pass: %.3f-%.3f centre %.3f\n", n.start, n.end, n.originalCentre);
                for (int k = 0; k < 4; ++k)
                    if (std::abs (n.start - truthStart[k]) < 0.06 && std::abs (n.originalCentre - truthMidi[k]) < 0.08) ++g2;
            }
            // the 4 sung notes are intact (the tone only adds where nothing was sung: after 3.49 s)
            check (g2 == 4 && s.notes()[2].state == NoteState::Manual && std::abs (s.notes()[2].editedPitch - 69.0f) < 1e-4f
                   && s.notes().back().start > 3.4,
                   "AUTO CAPTURE: playing again does not overwrite captured / edited notes, only fills new time");
        }
        check (std::abs (storeRms (*q, 1.5, 2.4) - rms1) < 1e-6f, "AUTO CAPTURE: the stored audio of the first pass is kept");
        // save: the audio goes to a FLAC sidecar
        q->getStateInformation (stateA);
        idA = q->savedAudioId();
        check (idA.isNotEmpty() && AudioSidecar::exists (audioDir, idA), "saving the project writes the audio to " + audioDir.getFileName() + "/" + idA + ".flac");
        const auto mtime = AudioSidecar::flacFile (audioDir, idA).getLastModificationTime();
        juce::MemoryBlock again; q->getStateInformation (again);
        check (q->savedAudioId() == idA && AudioSidecar::flacFile (audioDir, idA).getLastModificationTime() == mtime, "saving again without new audio keeps the same file");
        // reload into new instances (a re-opened project, and a duplicated track)
        auto r1 = makeProc (ph, 0, audioDir), r2 = makeProc (ph, 0, audioDir);
        r1->setStateInformation (stateA.getData(), (int) stateA.getSize());
        r2->setStateInformation (stateA.getData(), (int) stateA.getSize());
        const bool loaded = waitJobs (*r1, [&] { return ! r1->isAudioLoading(); }) && waitJobs (*r2, [&] { return ! r2->isAudioLoading(); });
        bool same = loaded;
        std::vector<int16_t> a (48000), b (48000);
        for (int s = 0; s < 4 && same; ++s) same = q->audioStore.readSecond (s, a.data()) && r1->audioStore.readSecond (s, b.data()) && a == b;
        check (same && r1->savedAudioId() == idA, "re-opening the project loads the saved audio bit-exact (" + r1->noteJobStatus() + ")");
        {
            std::lock_guard<std::mutex> l (r1->sessionMutex);
            check (r1->noteHooks.session().notes().size() == nAfter, "re-opened project keeps the notes");
        }
        // the duplicate records something new: it gets its own file, the original file stays
        r2->noteHooks.captureArmed = true;
        runPass (*r2, ph, 1.0, nullptr, tone);
        r2->noteHooks.captureArmed = false;
        juce::MemoryBlock st2; r2->getStateInformation (st2);
        juce::MemoryBlock st1; r1->getStateInformation (st1);
        check (r2->savedAudioId() != idA && AudioSidecar::exists (audioDir, r2->savedAudioId()) && AudioSidecar::exists (audioDir, idA) && r1->savedAudioId() == idA,
               "duplicated track: new audio is saved to a new file (copy-on-write), the shared file is untouched");
        // a project without saved audio file: loads, says so
        auto r3 = makeProc (ph, 0, audioDir);
        AudioSidecar::remove (audioDir, "missing-id");
        juce::ValueTree vt = juce::ValueTree::fromXml (*r3->getXmlFromBinary (stateA.getData(), (int) stateA.getSize()));
        vt.setProperty ("audioId", "missing-id", nullptr);
        juce::MemoryBlock st3; r3->copyXmlToBinary (*vt.createXml(), st3);
        r3->setStateInformation (st3.getData(), (int) st3.getSize());
        waitJobs (*r3, [&] { return ! r3->isAudioLoading(); });
        { std::lock_guard<std::mutex> l (r3->sessionMutex); check (r3->noteHooks.session().notes().size() == nAfter && r3->noteJobStatus().contains ("not found"), "missing audio file: notes still load (" + r3->noteJobStatus() + ")"); }
    }

    // ---- per-note gain / mute / formant: the engines and the preview apply them -----------------
    for (int mode = 0; mode < 2; ++mode)
    {
        auto q = makeProc (ph, mode, audioDir);
        q->noteHooks.captureArmed = true;
        gToneMidi = 69.0; gToneGain = 0.1;
        runPass (*q, ph, 2.0, nullptr, tone);
        q->noteHooks.captureArmed = false;
        uint32_t id = 0;
        { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) if (n.length() > 1.0) id = n.id; }
        const double lat = q->getLatencySamples() / 48000.0;
        auto level = [&] (std::function<void (NoteSession&)> edit, float* centroid = nullptr)
        {
            { std::lock_guard<std::mutex> l (q->sessionMutex); auto& s = q->noteHooks.session(); edit (s); s.publish(); }
            juce::AudioBuffer<float> rec; runPass (*q, ph, 2.0, &rec, tone);
            if (centroid) *centroid = spectralCentroid (rec, 0.8 + lat);
            return rmsOf (rec.getReadPointer (0, (int) ((0.8 + lat) * 48000)), (int) (0.6 * 48000));
        };
        float c0 = 0, c1 = 0;
        const float l0 = level ([&] (NoteSession& s) { s.setGainDb (id, 0.0f); }, &c0);
        const float lm12 = level ([&] (NoteSession& s) { s.setGainDb (id, -12.0f); });
        const float lmute = level ([&] (NoteSession& s) { s.setGainDb (id, 0.0f); s.setMuted (id, true); });
        const float lf = level ([&] (NoteSession& s) { s.setMuted (id, false); s.setFormant (id, 5.0f); }, &c1);
        float cg = 0;   // the global formant shift (FORMANT knob) +5 st, for comparison
        { setParam (*q, "formantShift", 5.0f); level ([&] (NoteSession& s) { s.setFormant (id, 0.0f); }, &cg); setParam (*q, "formantShift", 0.0f); }
        const float db12 = 20.0f * std::log10 (lm12 / l0);
        std::printf ("note fx mode %d: 0 dB %.4f, -12 dB -> %.2f dB, mute %.6f, formant +5: centroid %.0f -> %.0f Hz (global +5: %.0f)\n", mode, l0, db12, lmute, c0, c1, cg);
        check (id != 0 && std::abs (db12 + 12.0f) < 1.0f, "per-note gain -12 dB is heard as -12 dB (" + juce::String (mode == 0 ? "mono" : "poly") + ")");
        check (lmute < l0 * 0.003f, "muted note is silent (" + juce::String (mode == 0 ? "mono" : "poly") + ")");
        check (c1 > c0 * 1.03f && std::abs (c1 - cg) < 0.05f * cg && lf > l0 * 0.3f, "per-note formant +5 st = the global formant shift +5 st on that note (" + juce::String (mode == 0 ? "mono" : "poly") + ")");
        if (mode == 0)
        {
            // the editor's preview applies the gain too
            auto prev = [&] (float db)
            {
                { std::lock_guard<std::mutex> l (q->sessionMutex); auto& s = q->noteHooks.session(); s.setFormant (id, 0.0f); s.setGainDb (id, db); s.publish(); }
                q->startPreview (0.3, 1.8, false);
                ph.playing = false;
                juce::AudioBuffer<float> rec; runPass (*q, ph, 1.5, &rec, [] (double, int) { return 0.0f; });
                ph.playing = true;
                q->stopPreview();
                return rmsOf (rec.getReadPointer (0, 24000), 24000);
            };
            const float p0 = prev (0.0f), p6 = prev (-6.0f);
            std::printf ("preview gain: %.4f -> %.4f (%.2f dB)\n", p0, p6, 20.0f * std::log10 (p6 / p0));
            check (p0 > 0.01f && std::abs (20.0f * std::log10 (p6 / p0) + 6.0f) < 1.0f, "the editor's note playback applies the note gain");
            juce::AudioBuffer<float> r; int rate = 0;
            q->renderOffline (0.3, 1.8, r, rate);
            const float rr = rmsOf (r.getReadPointer (0, 24000), 24000);
            check (std::abs (20.0f * std::log10 (rr / p0) + 6.0f) < 1.0f, "offline render applies the note gain");
        }
    }
    // ---- the note editor UI: import at the DAW cursor, tools, undo / redo, reports, export tiles ----
    {
        auto q = makeProc (ph, 0, audioDir);
        q->exportFolder = out.getChildFile ("exports");
        q->exportFolder.deleteRecursively();
        std::unique_ptr<juce::AudioProcessorEditor> ed (q->createEditor());
        ed->setSize (1120, 760);
        for (auto* c : ed->getChildren())
            if (auto* b = dynamic_cast<juce::TextButton*> (c))
                if (b->getButtonText() == "NOTE EDITOR") { b->setToggleState (true, juce::dontSendNotification); if (b->onClick) b->onClick(); }
        NoteEditorPanel* np = nullptr;
        for (auto* c : ed->getChildren()) if (auto* x = dynamic_cast<NoteEditorPanel*> (c)) np = x;
        check (np != nullptr, "note editor panel");
        if (np == nullptr) return;
        auto findButton = [np] (const juce::String& text) -> juce::Button*
        {
            for (auto* c : np->getChildren()) if (auto* b = dynamic_cast<juce::Button*> (c)) if (b->getButtonText() == text) return b;
            return nullptr;
        };
        // the DAW cursor sits at 1.5 s (transport stopped): IMPORT AUDIO places the file there
        {
            ph.playing = false; ph.time = 1.5;
            juce::AudioBuffer<float> buf (2, 512); buf.clear(); juce::MidiBuffer midi;
            q->processBlock (buf, midi);
            ph.playing = true;
        }
        const bool started = np->importFile (wavFile);
        waitJobs (*q, [&] { return ! q->isImporting(); });
        np->resized();
        int good = 0, count = 0; notesMatch (*q, 1.5, good, count);
        check (started && std::abs (q->lastImportStart() - 1.5) < 1e-6 && good == 4, "UI import: the file lands at the DAW cursor (1.5 s) by default");
        check (NoteEditorPanel::isAudioFile (juce::File ("/x/a.MP3")) && NoteEditorPanel::isAudioFile (juce::File ("/x/a.flac")) && ! NoteEditorPanel::isAudioFile (juce::File ("/x/a.txt"))
               && np->isInterestedInFileDrag ({ wavFile.getFullPathName() }), "drag and drop accepts audio files");

        auto& roll = np->pianoRoll();
        std::vector<uint32_t> ids;
        { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto& n : q->noteHooks.session().notes()) ids.push_back (n.id); }
        auto note = [&] (size_t k) { std::lock_guard<std::mutex> l (q->sessionMutex); return *q->noteHooks.session().findNote (ids[k]); };

        // tools by key: 1-9, 0
        roll.keyPressed (juce::KeyPress ('6', 0, '6'));
        bool ampOn = false;
        for (auto* c : np->getChildren()) if (auto* t = dynamic_cast<ToolButton*> (c)) if (t->tool == PianoRoll::Tool::Amplitude) ampOn = t->getToggleState();
        roll.keyPressed (juce::KeyPress ('0', 0, '0'));
        const bool tiltKey = roll.tool == PianoRoll::Tool::Tilt;
        roll.keyPressed (juce::KeyPress ('1', 0, '1'));
        check (ampOn && tiltKey && roll.tool == PianoRoll::Tool::Main, "tool box: keys 6 = Amplitude, 0 = Tilt, 1 = Main (and the tool button lights up)");

        // undo / redo of tool edits, macro and a whole slider gesture
        roll.setSelection ({ ids[1] });
        roll.setGainSelection (-6.0f);
        roll.transposeSelection (2.0f);
        const float movedTo = note (1).editedPitch;
        auto* undoB = findButton ("UNDO"); auto* redoB = findButton ("REDO");
        if (undoB && undoB->onClick) undoB->onClick();
        const bool undo1 = note (1).fx.gainDb == -6.0f && note (1).editedPitch != movedTo;
        roll.keyPressed (juce::KeyPress ('z', juce::ModifierKeys::commandModifier, 0));
        const bool undo2 = note (1).fx.gainDb == 0.0f;
        roll.keyPressed (juce::KeyPress ('z', juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier, 0));
        const bool redo1 = note (1).fx.gainDb == -6.0f;
        roll.keyPressed (juce::KeyPress ('y', juce::ModifierKeys::commandModifier, 0));
        const bool redo2 = std::abs (note (1).editedPitch - movedTo) < 1e-5f;
        check (undoB != nullptr && redoB != nullptr && undo1 && undo2 && redo1 && redo2,
               "UNDO button / Ctrl+Z undo the transpose, then the gain; Shift+Ctrl+Z and Ctrl+Y redo them");
        roll.beginGesture();
        for (int i = 1; i <= 10; ++i) roll.setFormantSelection (0.5f * (float) i);   // a slider drag
        roll.endGesture();
        const bool f5 = std::abs (note (1).fx.formantSemis - 5.0f) < 1e-5f;
        roll.undo();
        check (f5 && note (1).fx.formantSemis == 0.0f && std::abs (note (1).editedPitch - movedTo) < 1e-5f, "a whole slider drag is one undo step");
        roll.setSelection ({ ids[0], ids[1] });
        roll.levelSelection (1.0f);
        const bool leveled = note (0).fx.gainDb != 0.0f || note (1).fx.gainDb != -6.0f;
        roll.undo();
        roll.setSelection ({ ids[1] });
        roll.mergeSelection();   // one note: nothing to merge, no undo step
        roll.setSelection ({ ids[2] });
        roll.fixOctaveSelection (12);
        const bool oct = note (2).fx.octave == 12;
        roll.undo();
        check (leveled && oct && note (2).fx.octave == 0 && note (1).fx.gainDb == -6.0f, "LEVELING and FIX OCTAVE are undoable");

        // off-pitch report: sung 62.20 (+20c), 63.75 (-25c), 67.15 (+15c), 64.70 (-30c) -> worst two are notes 4 and 2
        roll.setSelection ({});
        { std::lock_guard<std::mutex> l (q->sessionMutex); for (auto id : ids) q->noteHooks.session().resetNote (id); q->noteHooks.session().publish(); }
        // expected: the two notes whose detected centre is furthest from a C-major note (computed here independently)
        std::vector<std::pair<float, uint32_t>> devs;
        for (size_t k = 0; k < ids.size(); ++k)
        {
            const float c = note (k).originalCentre, t = q->snapToScale (c);
            devs.push_back ({ std::abs (c - t) * 100.0f, ids[k] });
        }
        std::sort (devs.begin(), devs.end(), [] (auto& a, auto& b) { return a.first > b.first; });
        const int nOff = roll.findOffPitch (2);
        const bool offOk = nOff == 2 && roll.offPitch[0].id == devs[0].second && roll.offPitch[1].id == devs[1].second
                           && std::abs (std::abs (roll.offPitch[0].cents) - devs[0].first) < 0.1f;
        roll.keyPressed (juce::KeyPress ('n', 0, 'n'));
        const bool nextOk = roll.selected().size() == 1 && *roll.selected().begin() == devs[0].second;
        roll.keyPressed (juce::KeyPress ('n', 0, 'n'));
        std::printf ("off-pitch: %.1fc %.1fc found %.1fc %.1fc\n", devs[0].first, devs[1].first, nOff > 0 ? roll.offPitch[0].cents : 0.0f, nOff > 1 ? roll.offPitch[1].cents : 0.0f);
        check (offOk && nextOk && *roll.selected().begin() == devs[1].second, "OFF-PITCH: the 2 worst notes found, N steps through them");

        // export tiles (what a drag-out writes)
        roll.setSelection ({});
        const auto midiFiles = np->exportFiles (NoteEditorPanel::Export::Midi);
        const auto noteFiles = np->exportFiles (NoteEditorPanel::Export::NotesWav);
        const auto phraseFiles = np->exportFiles (NoteEditorPanel::Export::PhrasesWav);
        roll.setSelection ({ ids[1], ids[2] });
        const auto selFiles = np->exportFiles (NoteEditorPanel::Export::SelectionWav);
        double selLen = 0.0;
        if (selFiles.size() == 1)
        {
            juce::AudioFormatManager fm; fm.registerBasicFormats();
            std::unique_ptr<juce::AudioFormatReader> rd (fm.createReaderFor (juce::File (selFiles[0])));
            if (rd) selLen = (double) rd->lengthInSamples / rd->sampleRate;
        }
        const double wantLen = note (2).end - note (1).start + 0.15;
        std::printf ("export tiles: %d midi, %d notes, %d phrases, selection %.3f s (want %.3f)\n", midiFiles.size(), noteFiles.size(), phraseFiles.size(), selLen, wantLen);
        check (midiFiles.size() == 1 && noteFiles.size() == 4 && phraseFiles.size() == 1 && std::abs (selLen - wantLen) < 0.01,
               "EXPORT tiles: MIDI, 4 note WAVs, 1 phrase WAV, RENDER of the 2 selected notes");

        // a look at the tools: edits on the imported vocal, Amplitude tool, colours by pitch
        {
            const auto n2 = note (2), n3 = note (3);
            std::lock_guard<std::mutex> l (q->sessionMutex);
            auto& s = q->noteHooks.session();
            s.setGainDb (ids[0], -9.0f); s.setFades (ids[0], 0.1f, 0.15f);
            s.setFormant (ids[1], 4.0f);
            s.setTransition (ids[2], 0.12f, 0.08f, 0.3f);
            s.setTilt (ids[2], 1.5f, n2.start);
            s.drawPitch (ids[3], n3.start + 0.1, 65.0f, n3.start + 0.5, 66.0f);
            s.setMuted (ids[3], false);
            s.publish();
        }
        roll.setSelection ({ ids[2] });
        roll.zoomToFit();
        roll.setTool (PianoRoll::Tool::Amplitude);
        snapshot (*ed, out.getChildFile ("editor_tools.png"));
        roll.colourByPitch = true;
        roll.setTool (PianoRoll::Tool::Formant);
        snapshot (*ed, out.getChildFile ("editor_offpitch_formant.png"));
        np->fileDragEnter ({ wavFile.getFullPathName() }, 10, 10);
        snapshot (*ed, out.getChildFile ("editor_drop.png"));
        np->fileDragExit ({ wavFile.getFullPathName() });
    }
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    int failures = 0;
    auto check = [&failures] (bool ok, const juce::String& what) { std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8()); if (! ok) ++failures; };
    const juce::File out = juce::File::getCurrentWorkingDirectory().getChildFile ("out");
    out.createDirectory();

    std::unique_ptr<PolyTuneProcessor> p (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    p->audioFolder = out.getChildFile ("audio_main");   // saved audio of this test, not the user's folder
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
    p2->audioFolder = p->audioFolder;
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

    // Note editor features (import, auto-align, auto capture, saved audio, note fx, exports).
    noteEditorFeatureTests (check, out);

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
