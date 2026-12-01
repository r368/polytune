#pragma once
// =====================================================================================
//  NoteHooks: the manual note editor as seen by the tuning engines.
//
//  AUDIO THREAD (lock-free, allocation-free):
//    onDetected()     -> (PitchHooks) pushes the frame (pitches + amplitudes) into the capture
//                        ring while capturing (captureArmed or autoCapture)
//    overrideTarget() -> (PitchHooks) looks up the published override table (atomic pointer,
//                        O(log n))
//    noteExtras()     -> (PitchHooks) per-note formant / gain from the same table
//    onInputAudio()   -> called by the plugin with the channel-0 INPUT block (before tuning)
//                        while the transport plays; decimates it into 1 ms min/max peak bins
//                        (absolute host-time grid) and pushes them into the waveform ring
//                        while capturing
//    coveredAt()      -> AUTO CAPTURE: true where material is already captured (the plugin then
//                        does not overwrite the stored audio there)
//  MESSAGE THREAD:
//    pump()           -> drains the ring into the NoteSession, re-segments (throttled),
//                        publishes a new table when notes/edits changed, frees retired tables
//    session()        -> the NoteSession for the GUI (edits, notes, curves, state saving)
//
//  CAPTURE vs AUTO CAPTURE:
//    captureArmed (the CAPTURE button, "re-capture") records everything that plays and replaces
//    what was captured there before (punch-in; edits move to the re-detected notes when they match).
//    autoCapture (default on in the plugin) records whenever the transport plays, but only where
//    nothing is covered yet: frames and waveform bins at covered times are dropped in pump(), and
//    coveredAt() tells the plugin not to overwrite stored audio there. Covered = voiced material
//    of earlier passes +- 0.1 s, plus whole imported files (NoteSession::coverage()). The material
//    of the pass in progress is committed to the coverage when the pass ends (a jump in time, or
//    no frames for passIdleSeconds), so a looped section is recorded once and later loops leave it
//    (and its edits) alone. Silence stays uncovered, so a part recorded later is picked up.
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
#include <memory>
#include <vector>

namespace polytune::notes {

// Lock-free bitmap of covered time (10 ms cells, 0 .. 4 h). Written by the message thread, read by
// the audio thread.
class CoverageMap
{
public:
    static constexpr double kCell = 0.010;
    static constexpr int64_t kCells = (int64_t) (4 * 3600 / 0.010);
    CoverageMap() : bits_ (new std::atomic<uint64_t>[(size_t) (kCells / 64 + 1)])
    {
        for (int64_t i = 0; i <= kCells / 64; ++i) bits_[(size_t) i].store (0, std::memory_order_relaxed);
    }
    bool covered (double t) const noexcept
    {
        if (! (t >= 0.0)) return false;
        const int64_t c = (int64_t) (t / kCell);
        if (c >= kCells) return false;
        return (bits_[(size_t) (c >> 6)].load (std::memory_order_relaxed) >> (c & 63)) & 1u;
    }
    // message thread
    void rebuild (const std::vector<std::pair<double, double>>& ranges)
    {
        std::vector<uint64_t> w ((size_t) (kCells / 64 + 1), 0);
        for (const auto& r : ranges)
        {
            int64_t a = (int64_t) std::ceil (r.first / kCell - 1e-9), b = (int64_t) std::floor (r.second / kCell + 1e-9) - 1;
            if (a < 0) a = 0;
            if (b >= kCells) b = kCells - 1;
            for (int64_t c = a; c <= b; ++c) w[(size_t) (c >> 6)] |= uint64_t (1) << (c & 63);
        }
        for (size_t i = 0; i < w.size(); ++i)
            if (bits_[i].load (std::memory_order_relaxed) != w[i]) bits_[i].store (w[i], std::memory_order_relaxed);
    }
private:
    std::unique_ptr<std::atomic<uint64_t>[]> bits_;
};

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

    std::atomic<bool> captureArmed { false };     // GUI "Capture" button (re-capture: replaces)
    std::atomic<bool> autoCapture { false };      // AUTO CAPTURE: record uncovered time whenever the transport plays
    std::atomic<bool> overridesEnabled { true };  // global A/B of the manual edits

    bool capturing() const noexcept
    {
        return captureArmed.load (std::memory_order_relaxed) || autoCapture.load (std::memory_order_relaxed);
    }

    // ---- audio thread --------------------------------------------------------------------
    void onDetected (double time, const float* detectedMidi, const float* amplitudes, int count) override
    {
        if (capturing()) capture_.push (time, detectedMidi, amplitudes, count);
    }

    // Channel-0 input block (before tuning), first sample at host time blockStartTime. A bin
    // that straddles two blocks is completed by the next call; it is emitted when the next
    // sample falls into another bin, when capture is disarmed, or on a call with
    // numSamples == 0 (call that when the transport stops, to emit the last partial bin).
    void onInputAudio (double blockStartTime, const float* data, int numSamples, double sampleRate) noexcept
    {
        if (! capturing()) { wave_.flush(); return; }
        wave_.process (blockStartTime, data, numSamples, sampleRate);
    }

    // True if input audio at host time t must NOT be stored (AUTO CAPTURE over covered material).
    bool audioBlockedAt (double t) const noexcept
    {
        if (captureArmed.load (std::memory_order_relaxed)) return false;
        if (! autoCapture.load (std::memory_order_relaxed)) return true;
        return coverage_.covered (t);
    }
    bool coveredAt (double t) const noexcept { return coverage_.covered (t); }

    bool overrideTarget (double time, float detectedMidi, float& targetMidi) const override
    {
        if (! overridesEnabled.load (std::memory_order_relaxed)) return false;
        return store_.lookup (time, detectedMidi, targetMidi);
    }

    bool noteExtras (double time, float detectedMidi, float& formantSemis, float& gainLin) const override
    {
        if (! overridesEnabled.load (std::memory_order_relaxed)) return false;
        return store_.extras (time, detectedMidi, formantSemis, gainLin);
    }

    // Hooks for additional channels: overrides only, never captures.
    polytune::PitchHooks& overrideOnly() noexcept { return overrideOnly_; }

    // ---- message thread ------------------------------------------------------------------
    struct PumpResult
    {
        size_t framesIngested = 0;
        size_t waveBinsIngested = 0;
        size_t framesSkipped = 0;     // AUTO CAPTURE: dropped because their time was covered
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
        const auto now = std::chrono::steady_clock::now();
        scratch_.clear();
        const size_t drained = capture_.drainAll (scratch_);
        waveScratch_.clear();
        const size_t drainedBins = wave_.drainAll (waveScratch_);
        // frames in the ring came from CAPTURE (replace) unless AUTO CAPTURE is on and CAPTURE is not
        const bool armed = captureArmed.load (std::memory_order_relaxed) || ! autoCapture.load (std::memory_order_relaxed);

        if (drained > 0)
        {
            // a new pass starts when time jumps: commit what the previous pass recorded
            if (passOpen_ && (scratch_.front().time < passLast_ - 0.05 || scratch_.front().time > passLast_ + session_.config().takeGap))
                commitCoverage();
            lastFrameWall_ = now;
            if (armed) { session_.addFrames (scratch_.data(), scratch_.size()); r.framesIngested = drained; }
            else
            {
                // AUTO CAPTURE: keep only uncovered frames; a skipped stretch ends the take
                size_t i = 0;
                while (i < scratch_.size())
                {
                    if (session_.isCovered (scratch_[i].time)) { ++i; ++r.framesSkipped; autoSkipped_ = true; continue; }
                    size_t j = i;
                    while (j < scratch_.size() && ! session_.isCovered (scratch_[j].time)) ++j;
                    if (autoSkipped_) { session_.endTake(); autoSkipped_ = false; }
                    session_.addFrames (scratch_.data() + i, j - i);
                    r.framesIngested += j - i;
                    i = j;
                }
            }
            for (const CaptureFrame& f : scratch_)
            {
                if (f.count > 0 && (armed || ! session_.isCovered (f.time)))
                {
                    if (runOpen_ && f.time >= runB_ && f.time - runB_ <= 0.25) runB_ = f.time;
                    else { if (runOpen_) pendingCov_.push_back ({ runA_ - 0.1, runB_ + 0.1 }); runA_ = runB_ = f.time; runOpen_ = true; }
                }
                passLast_ = f.time;
            }
            passOpen_ = true;
        }
        if (drainedBins > 0)
        {
            if (armed) { session_.addWaveform (waveScratch_.data(), waveScratch_.size()); r.waveBinsIngested = drainedBins; }
            else
            {
                size_t i = 0;
                while (i < waveScratch_.size())
                {
                    const double tb = ((double) waveScratch_[i].bin + 0.5) / kWaveBinsPerSecond;
                    if (session_.isCovered (tb)) { ++i; waveSkipped_ = true; continue; }
                    size_t j = i;
                    while (j < waveScratch_.size() && ! session_.isCovered (((double) waveScratch_[j].bin + 0.5) / kWaveBinsPerSecond)) ++j;
                    if (waveSkipped_) { session_.endTake(); waveSkipped_ = false; }
                    session_.addWaveform (waveScratch_.data() + i, j - i);
                    r.waveBinsIngested += j - i;
                    i = j;
                }
            }
        }
        if (! capturing() && capture_.available() == 0 && wave_.available() == 0) session_.endTake();
        if (passOpen_ && drained == 0 && std::chrono::duration<double> (now - lastFrameWall_).count() >= passIdleSeconds)
            commitCoverage();

        if (session_.hasPendingSegmentation()
            && (forceSegmentation || r.framesIngested == 0
                || std::chrono::duration<double> (now - lastSegment_).count() >= segmentInterval))
        {
            session_.segmentPending();
            lastSegment_ = now;
            r.segmented = true;
        }
        if (session_.needsPublish()) { session_.publish(); r.published = true; }
        syncCoverage();
        r.tablesFreed = store_.collectGarbage();
        return r;
    }

    // Ends the capture pass in progress: what it recorded becomes covered (AUTO CAPTURE leaves it
    // alone from now on). pump() does this by itself on a time jump or after passIdleSeconds.
    void commitCoverage()
    {
        if (runOpen_) { pendingCov_.push_back ({ runA_ - 0.1, runB_ + 0.1 }); runOpen_ = false; }
        for (const auto& c : pendingCov_) session_.addCoverage (c.first, c.second);
        pendingCov_.clear();
        passOpen_ = false;
        autoSkipped_ = waveSkipped_ = false;
        session_.endTake();
        syncCoverage();
    }

    // Mirrors the session's coverage into the audio-thread bitmap when it changed.
    void syncCoverage()
    {
        if (session_.coverageRevision() == coverageSynced_) return;
        coverageSynced_ = session_.coverageRevision();
        coverage_.rebuild (session_.coverage());
    }

    NoteSession& session() noexcept { return session_; }
    const NoteSession& session() const noexcept { return session_; }
    PitchCapture& capture() noexcept { return capture_; }
    WaveCapture& waveCapture() noexcept { return wave_; }
    OverrideStore& store() noexcept { return store_; }
    uint64_t droppedFrames() const noexcept { return capture_.overflowCount(); }
    uint64_t droppedWaveBins() const noexcept { return wave_.overflowCount(); }

    double segmentInterval = 0.25; // seconds, see pump()
    double passIdleSeconds = 0.5;  // seconds without frames that end a capture pass

private:
    struct OverrideOnly : polytune::PitchHooks
    {
        explicit OverrideOnly (const NoteHooks& o) : owner (o) {}
        bool overrideTarget (double t, float d, float& tgt) const override { return owner.overrideTarget (t, d, tgt); }
        bool noteExtras (double t, float d, float& f, float& g) const override { return owner.noteExtras (t, d, f, g); }
        const NoteHooks& owner;
    };

    PitchCapture capture_;
    WaveCapture wave_;
    OverrideStore store_;
    NoteSession session_;
    OverrideOnly overrideOnly_;
    CoverageMap coverage_;
    uint64_t coverageSynced_ = ~uint64_t (0);
    std::vector<CaptureFrame> scratch_;
    std::vector<WaveBin> waveScratch_;
    std::chrono::steady_clock::time_point lastSegment_ {}, lastFrameWall_ {};
    // capture pass bookkeeping (coverage of the pass in progress)
    bool passOpen_ = false, runOpen_ = false, autoSkipped_ = false, waveSkipped_ = false;
    double passLast_ = 0.0, runA_ = 0.0, runB_ = 0.0;
    std::vector<std::pair<double, double>> pendingCov_;
};

} // namespace polytune::notes
