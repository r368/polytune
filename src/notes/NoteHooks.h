#pragma once
// =====================================================================================
//  NoteHooks: the manual note editor as seen by the tuning engines.
//
//  AUDIO THREAD (lock-free, allocation-free):
//    onDetected()     -> (PitchHooks) pushes the frame (pitches + amplitudes) into the capture
//                        ring while captureArmed is true
//    overrideTarget() -> (PitchHooks) looks up the published override table (atomic pointer,
//                        O(log n))
//    onInputAudio()   -> called by the plugin with the channel-0 INPUT block (before tuning)
//                        while the transport plays; decimates it into 1 ms min/max peak bins
//                        (absolute host-time grid) and pushes them into the waveform ring
//                        while captureArmed is true
//  MESSAGE THREAD:
//    pump()           -> drains the ring into the NoteSession, re-segments (throttled),
//                        publishes a new table when notes/edits changed, frees retired tables
//    session()        -> the NoteSession for the GUI (edits, notes, curves, state saving)
//
//  Only ONE engine instance may report onDetected (it is a single-producer ring and the
//  frames of two channels would interleave). For stereo, pass `*this` to the channel that
//  captures and overrideOnly() to the others. onDetected and onInputAudio must be called
//  from the same (audio) thread: each feeds its own single-producer ring.
// =====================================================================================
#include "../dsp/TunerParams.h"
#include "NoteSession.h"
#include "OverrideTable.h"
#include "PitchCapture.h"

#include <atomic>
#include <chrono>
#include <vector>

namespace polytune::notes {

class NoteHooks : public polytune::PitchHooks
{
public:
    explicit NoteHooks (size_t captureCapacity = size_t (1) << 16, SegmentationConfig cfg = {},
                        size_t waveCapacity = size_t (1) << 16)
        : capture_ (captureCapacity), wave_ (waveCapacity), session_ (cfg), overrideOnly_ (*this)
    {
        scratch_.reserve (capture_.capacity());
        waveScratch_.reserve (wave_.capacity());
        session_.attachStore (&store_);
        session_.publish();
    }

    std::atomic<bool> captureArmed { false };     // GUI "Capture" button
    std::atomic<bool> overridesEnabled { true };  // global A/B of the manual edits

    // ---- audio thread --------------------------------------------------------------------
    void onDetected (double time, const float* detectedMidi, const float* amplitudes, int count) override
    {
        if (captureArmed.load (std::memory_order_relaxed)) capture_.push (time, detectedMidi, amplitudes, count);
    }

    // Channel-0 input block (before tuning), first sample at host time blockStartTime. A bin
    // that straddles two blocks is completed by the next call; it is emitted when the next
    // sample falls into another bin, when capture is disarmed, or on a call with
    // numSamples == 0 (call that when the transport stops, to emit the last partial bin).
    void onInputAudio (double blockStartTime, const float* data, int numSamples, double sampleRate) noexcept
    {
        if (! captureArmed.load (std::memory_order_relaxed)) { wave_.flush(); return; }
        wave_.process (blockStartTime, data, numSamples, sampleRate);
    }

    bool overrideTarget (double time, float detectedMidi, float& targetMidi) const override
    {
        if (! overridesEnabled.load (std::memory_order_relaxed)) return false;
        return store_.lookup (time, detectedMidi, targetMidi);
    }

    // Hooks for additional channels: overrides only, never captures.
    polytune::PitchHooks& overrideOnly() noexcept { return overrideOnly_; }

    // ---- message thread ------------------------------------------------------------------
    struct PumpResult
    {
        size_t framesIngested = 0;
        size_t waveBinsIngested = 0;
        bool segmented = false;   // notes were rebuilt
        bool published = false;   // a new override table went live
        size_t tablesFreed = 0;
    };

    // Call from a GUI/message timer (e.g. 30 Hz). Segmentation of newly captured material runs
    // when capture pauses (a pump without new frames), at most every segmentInterval seconds
    // while capturing, or immediately with forceSegmentation.
    PumpResult pump (bool forceSegmentation = false)
    {
        PumpResult r;
        scratch_.clear();
        r.framesIngested = capture_.drainAll (scratch_);
        if (r.framesIngested > 0) session_.addFrames (scratch_.data(), scratch_.size());
        waveScratch_.clear();
        r.waveBinsIngested = wave_.drainAll (waveScratch_);
        if (r.waveBinsIngested > 0) session_.addWaveform (waveScratch_.data(), waveScratch_.size());
        if (! captureArmed.load (std::memory_order_relaxed) && capture_.available() == 0 && wave_.available() == 0) session_.endTake();

        const auto now = std::chrono::steady_clock::now();
        if (session_.hasPendingSegmentation()
            && (forceSegmentation || r.framesIngested == 0
                || std::chrono::duration<double> (now - lastSegment_).count() >= segmentInterval))
        {
            session_.segmentPending();
            lastSegment_ = now;
            r.segmented = true;
        }
        if (session_.needsPublish()) { session_.publish(); r.published = true; }
        r.tablesFreed = store_.collectGarbage();
        return r;
    }

    NoteSession& session() noexcept { return session_; }
    const NoteSession& session() const noexcept { return session_; }
    PitchCapture& capture() noexcept { return capture_; }
    WaveCapture& waveCapture() noexcept { return wave_; }
    OverrideStore& store() noexcept { return store_; }
    uint64_t droppedFrames() const noexcept { return capture_.overflowCount(); }
    uint64_t droppedWaveBins() const noexcept { return wave_.overflowCount(); }

    double segmentInterval = 0.25; // seconds, see pump()

private:
    struct OverrideOnly : polytune::PitchHooks
    {
        explicit OverrideOnly (const NoteHooks& o) : owner (o) {}
        bool overrideTarget (double t, float d, float& tgt) const override { return owner.overrideTarget (t, d, tgt); }
        const NoteHooks& owner;
    };

    PitchCapture capture_;
    WaveCapture wave_;
    OverrideStore store_;
    NoteSession session_;
    OverrideOnly overrideOnly_;
    std::vector<CaptureFrame> scratch_;
    std::vector<WaveBin> waveScratch_;
    std::chrono::steady_clock::time_point lastSegment_ {};
};

} // namespace polytune::notes
