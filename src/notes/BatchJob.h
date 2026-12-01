#pragma once
// =====================================================================================
//  BatchJob (Phase 3, F3): offline batch processing of audio files on a background thread.
//
//  For each file: IMPORT AUDIO analysis (ImportJob, same detection as the live capture) into a
//  private NoteSession, the preset correction (snap to the preset's key / scale, Correct Pitch
//  Centre / Drift), then the export render (a private engine with the edits as override hooks,
//  mix and output gain, 5 ms edge fades - the same steps as PolyTuneProcessor::renderOffline) and a
//  24-bit WAV "<name> (PolyTune).wav" in the output folder.
//  Progress 0..1 over all files; cancel() stops between blocks (also inside the analysis).
//  Output is mono (the analysis averages the channels), at the file's sample rate.
//  Settings::hq = RENDER HQ (A6): the same engine as PolyTuneProcessor::renderOfflineHQ (the phase vocoder
//  at an 8192-sample window, one voice in mono mode); the plugin sets it from its RENDER HQ option.
// =====================================================================================
#include <juce_audio_formats/juce_audio_formats.h>
#include "ImportJob.h"
#include "NoteSession.h"
#include "OverrideTable.h"
#include "../link/InstanceRegistry.h"

#include <atomic>
#include <mutex>

namespace polytune::notes {

class BatchJob : public juce::Thread
{
public:
    struct Settings
    {
        juce::Array<juce::File> files;
        juce::File outFolder;
        polytune::link::BatchPreset preset;
        std::array<bool, 12> mask {};       // pitch classes of the preset's key / scale
        int mode = 0, quality = 1;
        polytune::TunerParams params;       // the instance's settings (detection, retune, ...)
        float mix = 1.0f, outGain = 1.0f;
        bool hq = false;                    // RENDER HQ (A6)
    };
    struct FileResult { juce::File in, out; bool ok = false; juce::String error; int notes = 0, corrected = 0; };

    explicit BatchJob (Settings s) : juce::Thread ("PolyTune batch"), settings_ (std::move (s)) {}
    ~BatchJob() override { cancel(); stopThread (20000); }

    void cancel()
    {
        signalThreadShouldExit();
        std::lock_guard<std::mutex> l (jobMutex_);
        if (current_ != nullptr) current_->signalThreadShouldExit();
    }
    float progress() const noexcept
    {
        std::lock_guard<std::mutex> l (jobMutex_);
        if (current_ != nullptr)   // analysing file index_: 70% of its share
            return ((float) index_.load() + 0.7f * current_->progress()) / (float) juce::jmax (1, settings_.files.size());
        return progress_.load();
    }
    bool isDone() const noexcept { return done_.load(); }
    bool wasCancelled() const noexcept { return cancelled_.load(); }
    int filesDone() const noexcept { return filesDone_.load(); }
    juce::String status() const { std::lock_guard<std::mutex> l (statusMutex_); return status_; }
    const std::vector<FileResult>& results() const { return results_; }   // after isDone()
    const Settings& settings() const { return settings_; }
    void runNow() { run(); }

    void run() override
    {
        const int nf = settings_.files.size();
        settings_.outFolder.createDirectory();
        for (int i = 0; i < nf; ++i)
        {
            if (threadShouldExit()) { cancelled_.store (true); break; }
            const juce::File f = settings_.files[i];
            setStatus ("Batch " + juce::String (i + 1) + "/" + juce::String (nf) + ": analysing " + f.getFileName());
            FileResult fr; fr.in = f;
            processFile (i, nf, fr);
            if (threadShouldExit() && ! fr.ok) { cancelled_.store (true); break; }
            results_.push_back (fr);
            filesDone_.store (i + 1);
            progress_.store ((float) (i + 1) / (float) juce::jmax (1, nf));
        }
        int ok = 0;
        for (auto& r : results_) if (r.ok) ++ok;
        setStatus (cancelled_.load() ? "Batch cancelled after " + juce::String (ok) + " file(s)"
                                     : "Batch done: " + juce::String (ok) + " of " + juce::String (nf) + " file(s) written to " + settings_.outFolder.getFullPathName());
        done_.store (true);
    }

    static juce::File outputFileFor (const juce::File& outFolder, const juce::File& in)
    {
        return outFolder.getChildFile (in.getFileNameWithoutExtension() + " (PolyTune).wav");
    }

private:
    void processFile (int index, int count, FileResult& fr)
    {
        index_.store (index);
        auto prog = [&] (float within) { progress_.store (((float) index + juce::jlimit (0.0f, 1.0f, within)) / (float) juce::jmax (1, count)); };
        ImportJob::Settings is;
        is.file = fr.in;
        is.placeAt = 0.0;
        is.mode = settings_.mode;
        is.quality = settings_.quality;
        is.params = settings_.params;
        is.params.hooks = nullptr;
        is.storeRate = 0;   // keep the file's rate
        auto job = std::make_unique<ImportJob> (std::move (is));
        { std::lock_guard<std::mutex> l (jobMutex_); current_ = job.get(); }
        if (threadShouldExit()) job->signalThreadShouldExit();
        job->runNow();   // the analysis runs on this thread (progress() reads it through current_)
        {
            std::lock_guard<std::mutex> l (jobMutex_);
            progress_.store (((float) index + 0.7f * job->progress()) / (float) juce::jmax (1, count));   // no dip when current_ goes
            current_ = nullptr;
        }
        auto& r = job->result();
        if (! r.ok) { fr.error = r.error; return; }
        if (threadShouldExit()) { fr.error = "Cancelled"; return; }

        // ---- notes + preset correction ----
        NoteSession s;
        s.importMaterial (r.t0, r.t1, r.frames, r.bins);
        const auto mask = settings_.mask;
        auto snap = [mask] (float m) { return (float) nearestInMask (m, mask); };
        std::vector<uint32_t> ids;
        for (const auto& n : s.notes()) ids.push_back (n.id);
        fr.notes = (int) ids.size();
        const auto& pr = settings_.preset;
        if (pr.snap) { for (uint32_t id : ids) if (const Note* n = s.findNote (id)) if (s.setEditedPitch (id, snap (n->originalCentre))) ++fr.corrected; }
        else if (pr.centre > 0.0f) fr.corrected = s.correctPitchCentre (ids, pr.centre, snap);
        if (pr.drift > 0.0f) s.correctPitchDrift (ids, pr.drift);
        OverrideStore store;
        store.publish (s.buildOverrideTable());
        struct Hooks : polytune::PitchHooks
        {
            const OverrideStore* st = nullptr;
            bool overrideTarget (double t, float d, float& tgt) const override { return st->lookup (t, d, tgt); }
            bool noteExtras (double t, float d, float& f, float& g) const override { return st->extras (t, d, f, g); }
        } hooks;
        hooks.st = &store;
        prog (0.72f);

        // ---- render (as PolyTuneProcessor::renderOffline, reading the file's audio) ----
        const int rate = r.audioRate;
        std::unique_ptr<polytune::TunerEngine> eng;
        if (settings_.hq) { auto pt = std::make_unique<polytune::PolyTuner>(); pt->setQuality (2); eng = std::move (pt); }   // RENDER HQ
        else if (settings_.mode == 0) eng = std::make_unique<polytune::MonoTuner>();
        else { auto pt = std::make_unique<polytune::PolyTuner>(); pt->setQuality (settings_.quality); eng = std::move (pt); }
        const int block = 512;
        eng->prepare ((double) rate, block);
        polytune::TunerParams p = settings_.params;
        if (settings_.hq && settings_.mode == 0) p.maxVoices = 1;
        p.pitchClassMask = mask;
        p.pitchClassBypass = {};
        p.useMidiTargets = false;
        p.hooks = &hooks;
        const int lat = eng->latencySamples();
        const auto& audio = r.audio;
        const int64_t len = (int64_t) audio.size();
        const int64_t pre = (int64_t) (rate / 2);
        juce::AudioBuffer<float> outBuf (1, (int) len);
        outBuf.clear();
        float* o = outBuf.getWritePointer (0);
        std::vector<float> buf ((size_t) block);
        int64_t blocksDone = 0;
        for (int64_t idx = -pre; idx < len + lat; idx += block)
        {
            if (threadShouldExit()) { fr.error = "Cancelled"; return; }
            for (int i = 0; i < block; ++i) { const int64_t k = idx + i; buf[(size_t) i] = k >= 0 && k < len ? audio[(size_t) k] : 0.0f; }
            p.blockStartTime = r.t0 + (double) idx / rate;
            eng->process (buf.data(), block, p);
            for (int i = 0; i < block; ++i)
            {
                const int64_t outIdx = idx + i - lat;
                if (outIdx >= 0 && outIdx < len) o[outIdx] = buf[(size_t) i];
            }
            if ((++blocksDone & 63) == 0) prog (0.72f + 0.25f * (float) (idx + pre) / (float) (len + lat + pre));
        }
        const float w = settings_.mix, g = settings_.outGain;
        if (w < 0.999f) for (int64_t i = 0; i < len; ++i) o[i] = w * o[i] + (1.0f - w) * audio[(size_t) i];
        const int64_t fade = std::min<int64_t> (len / 2, (int64_t) (0.005 * rate));
        for (int64_t i = 0; i < len; ++i)
        {
            float fct = g;
            if (i < fade) fct *= (float) i / (float) fade;
            if (len - 1 - i < fade) fct *= (float) (len - 1 - i) / (float) fade;
            o[i] *= fct;
        }
        fr.out = outputFileFor (settings_.outFolder, fr.in);
        if (! writeWav (fr.out, outBuf, rate)) { fr.error = "Could not write " + fr.out.getFullPathName(); return; }
        fr.ok = true;
    }

    static bool writeWav (const juce::File& file, const juce::AudioBuffer<float>& b, int rate)
    {
        file.getParentDirectory().createDirectory();
        const juce::File tmp = file.getSiblingFile (file.getFileName() + ".part");
        tmp.deleteFile();
        {
            juce::WavAudioFormat wav;
            std::unique_ptr<juce::OutputStream> os (tmp.createOutputStream().release());
            if (os == nullptr) return false;
            std::unique_ptr<juce::AudioFormatWriter> wr (wav.createWriterFor (os.get(), (double) rate, (unsigned int) b.getNumChannels(), 24, {}, 0));
            if (wr == nullptr) return false;
            os.release();
            if (! wr->writeFromAudioSampleBuffer (b, 0, b.getNumSamples())) { wr.reset(); tmp.deleteFile(); return false; }
        }
        file.deleteFile();
        return tmp.moveFileTo (file);
    }

    void setStatus (const juce::String& s) { std::lock_guard<std::mutex> l (statusMutex_); status_ = s; }

    Settings settings_;
    std::vector<FileResult> results_;
    std::atomic<float> progress_ { 0.0f };
    std::atomic<bool> done_ { false }, cancelled_ { false };
    std::atomic<int> filesDone_ { 0 }, index_ { 0 };
    mutable std::mutex statusMutex_, jobMutex_;
    juce::String status_;
    ImportJob* current_ = nullptr;
};

} // namespace polytune::notes
