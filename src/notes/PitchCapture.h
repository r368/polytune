#pragma once
// =====================================================================================
//  PitchCapture: lock-free single-producer / single-consumer ring of detected-pitch frames.
//
//  Producer = audio thread (PitchHooks::onDetected): push() never blocks, never allocates,
//  never makes a system call. When the ring is full the frame is dropped and counted.
//  Consumer = message thread: drain() copies frames out in FIFO order.
//
//  Exactly one thread may push and exactly one (other or same) thread may drain.
//  All memory is allocated in the constructor.
// =====================================================================================
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace polytune::notes {

struct CaptureFrame
{
    static constexpr int kMaxVoices = 8;
    double time = 0.0;              // host-timeline seconds (input audio, analysis-window centre)
    int count = 0;                  // number of valid entries in midi[] (0 = unvoiced frame)
    float midi[kMaxVoices] {};      // detected pitches, fractional MIDI, finite
};

class PitchCapture
{
public:
    // capacity is rounded up to a power of two (default 65536 frames = 3 MB, ~40 s at 1600 fps)
    explicit PitchCapture (size_t capacity = size_t (1) << 16)
    {
        size_t c = 2;
        while (c < capacity) c <<= 1;
        buf_.resize (c);
        mask_ = c - 1;
    }

    PitchCapture (const PitchCapture&) = delete;
    PitchCapture& operator= (const PitchCapture&) = delete;

    size_t capacity() const noexcept { return mask_ + 1; }

    // ---- producer (audio thread) ---------------------------------------------------------
    // Non-finite pitches and pitches outside [-60, 200] MIDI are skipped; at most 8 are kept.
    // Returns false (and counts an overflow) when the ring is full.
    bool push (double time, const float* midi, int count) noexcept
    {
        const size_t head = head_.load (std::memory_order_relaxed);
        if (head - cachedTail_ > mask_)
        {
            cachedTail_ = tail_.load (std::memory_order_acquire);
            if (head - cachedTail_ > mask_)
            {
                overflow_.fetch_add (1, std::memory_order_relaxed);
                return false;
            }
        }
        CaptureFrame& f = buf_[head & mask_];
        f.time = time;
        int n = 0;
        if (midi != nullptr)
            for (int i = 0; i < count && n < CaptureFrame::kMaxVoices; ++i)
            {
                const float m = midi[i];
                if (std::isfinite (m) && m > -60.0f && m < 200.0f) f.midi[n++] = m;
            }
        f.count = n;
        head_.store (head + 1, std::memory_order_release);
        return true;
    }

    // ---- consumer (message thread) -------------------------------------------------------
    // Copies up to maxFrames frames into out, returns the number copied.
    size_t drain (CaptureFrame* out, size_t maxFrames) noexcept
    {
        const size_t tail = tail_.load (std::memory_order_relaxed);
        const size_t head = head_.load (std::memory_order_acquire);
        size_t n = head - tail;
        if (n > maxFrames) n = maxFrames;
        for (size_t i = 0; i < n; ++i) out[i] = buf_[(tail + i) & mask_];
        tail_.store (tail + n, std::memory_order_release);
        return n;
    }

    // Appends everything available to out (may allocate: message thread only).
    size_t drainAll (std::vector<CaptureFrame>& out)
    {
        const size_t tail = tail_.load (std::memory_order_relaxed);
        const size_t head = head_.load (std::memory_order_acquire);
        const size_t n = head - tail;
        const size_t old = out.size();
        out.resize (old + n);
        for (size_t i = 0; i < n; ++i) out[old + i] = buf_[(tail + i) & mask_];
        tail_.store (tail + n, std::memory_order_release);
        return n;
    }

    // Consumer side: throw away everything currently queued.
    void discardAll() noexcept { tail_.store (head_.load (std::memory_order_acquire), std::memory_order_release); }

    size_t available() const noexcept
    {
        return head_.load (std::memory_order_acquire) - tail_.load (std::memory_order_acquire);
    }

    // Frames dropped because the ring was full (monotonic; any thread).
    uint64_t overflowCount() const noexcept { return overflow_.load (std::memory_order_relaxed); }

private:
    std::vector<CaptureFrame> buf_;
    size_t mask_ = 0;
    alignas (64) std::atomic<size_t> head_ { 0 };   // written by producer only
    size_t cachedTail_ = 0;                         // producer-private
    alignas (64) std::atomic<size_t> tail_ { 0 };   // written by consumer only
    alignas (64) std::atomic<uint64_t> overflow_ { 0 };
};

} // namespace polytune::notes
