#pragma once
// =====================================================================================
//  NoteHooks: the manual note editor as seen by the tuning engines.
//
//  AUDIO THREAD (via polytune::PitchHooks, lock-free, allocation-free):
//    onDetected()     -> pushes the frame into the capture ring while captureArmed is true
//    overrideTarget() -> looks up the published override table (atomic pointer, O(log n))
//  MESSAGE THREAD:
//    pump()           -> drains the ring into the NoteSession, re-segments (throttled),
//                        publishes a new table when notes/edits changed, frees retired tables
//    session()        -> the NoteSession for the GUI (edits, notes, curves, state saving)
//
//  Only ONE engine instance may report onDetected (it is a single-producer ring and the
//  frames of two channels would interleave). For stereo, pass `*this` to the channel that
//  captures and overrideOnly() to the others.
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
    explicit NoteHooks (size_t captureCapacity = size_t (1) << 16, SegmentationConfig cfg = {})
        : capture_ (captureCapacity), session_ (cfg), overrideOnly_ (*this)
    {
        scratch_.reserve (capture_.capacity());
        session_.attachStore (&store_);
        session_.publish();
    }

    std::atomic<bool> captureArmed { false };     // GUI "Capture" button
    std::atomic<bool> overridesEnabled { true };  // global A/B of the manual edits

    // ---- audio thread --------------------------------------------------------------------
    void onDetected (double time, const float* detectedMidi, int count) override
    {
        if (captureArmed.load (std::memory_order_relaxed)) capture_.push (time, detectedMidi, count);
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
        if (! captureArmed.load (std::memory_order_relaxed) && capture_.available() == 0) session_.endTake();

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
    OverrideStore& store() noexcept { return store_; }
    uint64_t droppedFrames() const noexcept { return capture_.overflowCount(); }

    double segmentInterval = 0.25; // seconds, see pump()

private:
    struct OverrideOnly : polytune::PitchHooks
    {
        explicit OverrideOnly (const NoteHooks& o) : owner (o) {}
        bool overrideTarget (double t, float d, float& tgt) const override { return owner.overrideTarget (t, d, tgt); }
        const NoteHooks& owner;
    };

    PitchCapture capture_;
    OverrideStore store_;
    NoteSession session_;
    OverrideOnly overrideOnly_;
    std::vector<CaptureFrame> scratch_;
    std::chrono::steady_clock::time_point lastSegment_ {};
};

} // namespace polytune::notes
