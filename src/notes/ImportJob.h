#pragma once
// =====================================================================================
//  ImportJob: IMPORT AUDIO. Analyses an audio file OFFLINE on a background thread, at full
//  speed, with the same detection the live capture uses (a private MonoTuner / PolyTuner with the
//  plugin's current detection settings, its PitchHooks::onDetected collected into frames), so the
//  notes are there without playing the section through.
//
//  Result (read after isDone()): pitch frames and 1 ms waveform bins on the song timeline
//  (placeAt + file time), the file's audio as mono (channels averaged) at the store's sample rate
//  (or the file's rate if the store had none yet), and a ~4 kHz copy for auto-align.
//  Formats: whatever juce::AudioFormatManager::registerBasicFormats() reads (WAV, AIFF, FLAC,
//  Ogg, MP3 where enabled, and on macOS everything Core Audio reads).
// =====================================================================================
#include <juce_audio_formats/juce_audio_formats.h>
#include "../dsp/MonoTuner.h"
#include "../dsp/PolyTuner.h"
#include "Aligner.h"
#include "AudioStore.h"
#include "PitchCapture.h"

#include <atomic>
#include <memory>
#include <vector>

namespace polytune::notes {

class ImportJob : public juce::Thread
{
public:
    static constexpr double kMaxSeconds = 30.0 * 60.0;   // longest file accepted

    struct Settings
    {
        juce::File file;
        double placeAt = 0.0;          // song time of the file's first sample
        int mode = 0;                  // 0 mono engine, 1 poly engine
        int quality = 1;               // poly quality
        polytune::TunerParams params;  // detection settings (range, tracking, voices, A4)
        int storeRate = 0;             // AudioStore rate (0 = unknown yet: keep the file rate)
        // In-memory source instead of a file (D9: a recorded take is analysed like an import).
        std::vector<float> memory;     // mono
        double memoryRate = 0.0;
    };

    struct Result
    {
        bool ok = false;
        juce::String error;
        double t0 = 0.0, t1 = 0.0;             // song time range of the file
        std::vector<CaptureFrame> frames;
        std::vector<WaveBin> bins;
        std::vector<float> audio;              // mono, at audioRate, first sample at t0
        int audioRate = 0;
        std::vector<float> alignRef;           // ~4 kHz copy for auto-align
        double alignRate = 0.0;
    };

    explicit ImportJob (Settings s) : juce::Thread ("PolyTune import"), settings_ (std::move (s)) {}
    ~ImportJob() override { stopThread (10000); }

    float progress() const noexcept { return progress_.load(); }
    bool isDone() const noexcept { return done_.load(); }
    const Settings& settings() const noexcept { return settings_; }
    Result& result() noexcept { return result_; }   // only after isDone()

    // Runs the job on the calling thread (tests, or a caller that is already in the background).
    void runNow() { run(); }

    void run() override
    {
        Result& r = result_;
        const bool fromMemory = ! settings_.memory.empty() && settings_.memoryRate > 0.0;
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (fromMemory ? nullptr : fm.createReaderFor (settings_.file));
        if (reader == nullptr && ! fromMemory) { finish ("Can't read this file (unsupported format?)"); return; }
        const double fileRate = fromMemory ? settings_.memoryRate : reader->sampleRate;
        const juce::int64 len = fromMemory ? (juce::int64) settings_.memory.size() : reader->lengthInSamples;
        if (! (fileRate >= 8000.0 && fileRate <= 768000.0) || len <= 0) { finish ("The file has no audio"); return; }
        if ((double) len / fileRate > kMaxSeconds) { finish ("The file is longer than 30 minutes"); return; }
        if (settings_.placeAt < 0.0 || settings_.placeAt + (double) len / fileRate >= (double) AudioStore::kMaxSeconds)
        { finish ("The file does not fit on the timeline at this position"); return; }

        // ---- decode to mono -------------------------------------------------------------
        std::vector<float> mono;
        if (fromMemory) mono = std::move (settings_.memory);
        else
        {
            mono.assign ((size_t) len, 0.0f);
            const int nch = (int) juce::jmax (1u, reader->numChannels);
            juce::AudioBuffer<float> buf (nch, 65536);
            for (juce::int64 pos = 0; pos < len; pos += 65536)
            {
                if (threadShouldExit()) { finish ("Cancelled"); return; }
                const int n = (int) (len - pos < 65536 ? len - pos : 65536);
                if (! reader->read (&buf, 0, n, pos, true, nch > 1)) { finish ("Read error"); return; }
                for (int i = 0; i < n; ++i)
                {
                    float s = 0.0f;
                    for (int c = 0; c < nch; ++c) s += buf.getSample (c, i);
                    mono[(size_t) (pos + i)] = s / (float) nch;
                }
                progress_.store (0.15f * (float) (pos + n) / (float) len);
            }
        }

        // ---- detection with a private engine (same as the live capture) ---------------------
        struct Collect : polytune::PitchHooks
        {
            std::vector<CaptureFrame>* out = nullptr;
            void onDetected (double time, const float* midi, const float* amps, int count) override
            {
                CaptureFrame f;
                f.time = time;
                int n = 0;
                if (midi != nullptr)
                    for (int i = 0; i < count && n < CaptureFrame::kMaxVoices; ++i)
                    {
                        const float m = midi[i];
                        if (! (std::isfinite (m) && m > -60.0f && m < 200.0f)) continue;
                        float a = amps != nullptr ? amps[i] : 0.0f;
                        if (! (a > 0.0f && a < 1.0e6f)) a = 0.0f;
                        f.midi[n] = m; f.amp[n] = a; ++n;
                    }
                f.count = n;
                out->push_back (f);
            }
        } collect;
        collect.out = &r.frames;
        r.frames.reserve ((size_t) ((double) len / fileRate * 400.0));
        std::unique_ptr<polytune::TunerEngine> eng;
        if (settings_.mode == 0) eng = std::make_unique<polytune::MonoTuner>();
        else { auto p = std::make_unique<polytune::PolyTuner>(); p->setQuality (settings_.quality); eng = std::move (p); }
        const int block = 512;
        eng->prepare (fileRate, block);
        polytune::TunerParams p = settings_.params;
        p.hooks = &collect;
        WaveCapture wave (size_t (1) << 14);
        std::vector<float> tmp ((size_t) block);
        std::vector<WaveBin> drained;
        for (juce::int64 pos = 0; pos < len; pos += block)
        {
            if (threadShouldExit()) { finish ("Cancelled"); return; }
            const int n = (int) (len - pos < block ? len - pos : (juce::int64) block);
            std::copy (mono.begin() + (long) pos, mono.begin() + (long) (pos + n), tmp.begin());
            const double t = settings_.placeAt + (double) pos / fileRate;
            wave.process (t, tmp.data(), n, fileRate);
            p.blockStartTime = t;
            eng->process (tmp.data(), n, p);
            drained.clear();
            wave.drainAll (drained);
            r.bins.insert (r.bins.end(), drained.begin(), drained.end());
            if ((pos / block) % 64 == 0) progress_.store (0.15f + 0.75f * (float) pos / (float) len);
        }
        // flush the engine's analysis lag with silence so the last frames are reported
        std::fill (tmp.begin(), tmp.end(), 0.0f);
        const double tEnd = settings_.placeAt + (double) len / fileRate;
        for (int k = 0; k < (int) (0.25 * fileRate / block) + 1; ++k)
        {
            p.blockStartTime = tEnd + (double) (k * block) / fileRate;
            eng->process (tmp.data(), block, p);
        }
        wave.flush();
        drained.clear();
        wave.drainAll (drained);
        r.bins.insert (r.bins.end(), drained.begin(), drained.end());
        // keep only frames inside the file (the flush reports silence after it)
        r.frames.erase (std::remove_if (r.frames.begin(), r.frames.end(), [&] (const CaptureFrame& f) {
            return f.time < settings_.placeAt || f.time > tEnd; }), r.frames.end());
        std::stable_sort (r.frames.begin(), r.frames.end(), [] (const CaptureFrame& a, const CaptureFrame& b) { return a.time < b.time; });

        // ---- auto-align reference + audio for the store -----------------------------------
        const int k = alignDecimation (fileRate);
        r.alignRef = decimateForAlign (mono.data(), mono.size(), k);
        r.alignRate = fileRate / k;
        progress_.store (0.93f);
        const int outRate = settings_.storeRate > 0 ? settings_.storeRate : (int) std::lround (fileRate);
        if (outRate == (int) std::lround (fileRate)) r.audio = std::move (mono);
        else r.audio = resample (mono, fileRate, (double) outRate);
        r.audioRate = outRate;
        r.t0 = settings_.placeAt;
        r.t1 = tEnd;
        r.ok = true;
        finish ({});
    }

    static std::vector<float> resample (const std::vector<float>& in, double fromRate, double toRate)
    {
        const double ratio = fromRate / toRate;
        std::vector<float> out ((size_t) ((double) in.size() / ratio), 0.0f);
        juce::LagrangeInterpolator li;
        li.process (ratio, in.data(), out.data(), (int) out.size(), (int) in.size(), 0);
        return out;
    }

private:
    void finish (const juce::String& err)
    {
        if (err.isNotEmpty()) { result_.ok = false; result_.error = err; }
        progress_.store (1.0f);
        done_.store (true);
    }

    Settings settings_;
    Result result_;
    std::atomic<float> progress_ { 0.0f };
    std::atomic<bool> done_ { false };
};

} // namespace polytune::notes
