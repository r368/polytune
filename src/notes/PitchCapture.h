#pragma once
// =====================================================================================
//  Lock-free single-producer / single-consumer rings used by the note editor capture.
//
//  SpscRing<T>   generic preallocated ring (power-of-two capacity). push() never blocks,
//                never allocates, never makes a system call; when full the item is dropped
//                and counted. Exactly one thread pushes, exactly one thread drains.
//  PitchCapture  ring of detected-pitch frames (PitchHooks::onDetected).
//  WaveCapture   ring of 1 ms min/max waveform peak bins (NoteHooks::onInputAudio).
//
//  All memory is allocated in the constructors.
// =====================================================================================
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace polytune::notes {

template <typename T>
class SpscRing
{
public:
    // capacity is rounded up to a power of two
    explicit SpscRing (size_t capacity)
    {
        size_t c = 2;
        while (c < capacity) c <<= 1;
        buf_.resize (c);
        mask_ = c - 1;
    }
    SpscRing (const SpscRing&) = delete;
    SpscRing& operator= (const SpscRing&) = delete;

    size_t capacity() const noexcept { return mask_ + 1; }

    // ---- producer --------------------------------------------------------------------------
    // Returns a slot to fill, or nullptr when full (an overflow is counted). Call commit() after
    // filling it.
    T* beginPush() noexcept
    {
        const size_t head = head_.load (std::memory_order_relaxed);
        if (head - cachedTail_ > mask_)
        {
            cachedTail_ = tail_.load (std::memory_order_acquire);
            if (head - cachedTail_ > mask_)
            {
                overflow_.fetch_add (1, std::memory_order_relaxed);
                return nullptr;
            }
        }
        return &buf_[head & mask_];
    }
    void commit() noexcept { head_.store (head_.load (std::memory_order_relaxed) + 1, std::memory_order_release); }
    bool push (const T& v) noexcept
    {
        T* s = beginPush();
        if (s == nullptr) return false;
        *s = v;
        commit();
        return true;
    }

    // ---- consumer --------------------------------------------------------------------------
    size_t drain (T* out, size_t maxItems) noexcept
    {
        const size_t tail = tail_.load (std::memory_order_relaxed);
        const size_t head = head_.load (std::memory_order_acquire);
        size_t n = head - tail;
        if (n > maxItems) n = maxItems;
        for (size_t i = 0; i < n; ++i) out[i] = buf_[(tail + i) & mask_];
        tail_.store (tail + n, std::memory_order_release);
        return n;
    }
    // Appends everything available to out (may allocate: message thread only).
    size_t drainAll (std::vector<T>& out)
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
    void discardAll() noexcept { tail_.store (head_.load (std::memory_order_acquire), std::memory_order_release); }
    size_t available() const noexcept { return head_.load (std::memory_order_acquire) - tail_.load (std::memory_order_acquire); }
    // Items dropped because the ring was full (monotonic; any thread).
    uint64_t overflowCount() const noexcept { return overflow_.load (std::memory_order_relaxed); }

private:
    std::vector<T> buf_;
    size_t mask_ = 0;
    alignas (64) std::atomic<size_t> head_ { 0 };   // written by producer only
    size_t cachedTail_ = 0;                         // producer-private
    alignas (64) std::atomic<size_t> tail_ { 0 };   // written by consumer only
    alignas (64) std::atomic<uint64_t> overflow_ { 0 };
};

struct CaptureFrame
{
    static constexpr int kMaxVoices = 8;
    double time = 0.0;              // host-timeline seconds (input audio, analysis-window centre)
    int count = 0;                  // number of valid entries in midi[] (0 = unvoiced frame)
    float midi[kMaxVoices] {};      // detected pitches, fractional MIDI, finite
    float amp[kMaxVoices] {};       // linear RMS-like amplitude per voice (0 = unknown / silent)
};

class PitchCapture
{
public:
    // default 65536 frames = 5 MB, ~40 s at 1600 fps
    explicit PitchCapture (size_t capacity = size_t (1) << 16) : ring_ (capacity) {}

    size_t capacity() const noexcept { return ring_.capacity(); }

    // ---- producer (audio thread) ---------------------------------------------------------
    // Non-finite pitches and pitches outside [-60, 200] MIDI are skipped (with their amplitude);
    // at most 8 are kept. amps may be nullptr (stored as 0); non-finite / negative amps -> 0.
    // Returns false (and counts an overflow) when the ring is full.
    bool push (double time, const float* midi, const float* amps, int count) noexcept
    {
        CaptureFrame* f = ring_.beginPush();
        if (f == nullptr) return false;
        f->time = time;
        int n = 0;
        if (midi != nullptr)
            for (int i = 0; i < count && n < CaptureFrame::kMaxVoices; ++i)
            {
                const float m = midi[i];
                if (! (std::isfinite (m) && m > -60.0f && m < 200.0f)) continue;
                float a = amps != nullptr ? amps[i] : 0.0f;
                if (! (a > 0.0f && a < 1.0e6f)) a = 0.0f;   // also rejects NaN
                f->midi[n] = m; f->amp[n] = a; ++n;
            }
        f->count = n;
        ring_.commit();
        return true;
    }

    // ---- consumer (message thread) -------------------------------------------------------
    size_t drain (CaptureFrame* out, size_t maxFrames) noexcept { return ring_.drain (out, maxFrames); }
    size_t drainAll (std::vector<CaptureFrame>& out) { return ring_.drainAll (out); }
    void discardAll() noexcept { ring_.discardAll(); }
    size_t available() const noexcept { return ring_.available(); }
    uint64_t overflowCount() const noexcept { return ring_.overflowCount(); }

private:
    SpscRing<CaptureFrame> ring_;
};

// One waveform peak bin: bin k covers host time [k * 1 ms, (k + 1) * 1 ms).
struct WaveBin
{
    int64_t bin = 0;
    float mn = 0.0f, mx = 0.0f;
};

constexpr double kWaveBinsPerSecond = 1000.0;
// Bin of a sample at host time t. The tiny bias puts a sample that lies on a bin boundary
// (up to rounding error) into the later bin, so block-wise and offline decimation agree.
inline int64_t waveBinOf (double t) noexcept { return (int64_t) std::floor (t * kWaveBinsPerSecond + 1.0e-6); }

// Audio-thread decimator: min/max of the samples on the absolute 1 ms grid, bins that
// straddle block boundaries are completed across calls. Pushes finished bins to a ring.
class WaveCapture
{
public:
    explicit WaveCapture (size_t capacity = size_t (1) << 16) : ring_ (capacity) {}

    // ---- producer (audio thread) ---------------------------------------------------------
    void process (double blockStartTime, const float* data, int numSamples, double sampleRate) noexcept
    {
        if (data == nullptr || numSamples <= 0 || ! (sampleRate > 0.0) || ! std::isfinite (blockStartTime)) { flush(); return; }
        const double inv = 1.0 / sampleRate;
        int i = 0;
        while (i < numSamples)
        {
            const int64_t k = waveBinOf (blockStartTime + (double) i * inv);
            if (! open_ || k != bin_) { flush(); open_ = true; bin_ = k; mn_ = 1.0e30f; mx_ = -1.0e30f; }
            // the first sample of the next bin (block-relative): estimate, then correct exactly
            const double tb = (double) (k + 1) / kWaveBinsPerSecond;
            long e = (long) std::ceil ((tb - blockStartTime) * sampleRate) - 1;
            if (e < i + 1) e = i + 1;
            if (e > numSamples) e = numSamples;
            while (e > i + 1 && waveBinOf (blockStartTime + (double) (e - 1) * inv) != k) --e;
            while (e < numSamples && waveBinOf (blockStartTime + (double) e * inv) == k) ++e;
            float lo = mn_, hi = mx_;
            for (int s = i; s < (int) e; ++s)
            {
                const float v = data[s];
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            mn_ = lo; mx_ = hi;
            i = (int) e;
        }
    }
    // Emits the bin in progress (call when capture stops or the stream is interrupted).
    void flush() noexcept
    {
        if (! open_) return;
        open_ = false;
        if (! (mn_ <= mx_)) return;  // no finite sample
        ring_.push (WaveBin { bin_, mn_, mx_ });
    }

    // ---- consumer (message thread) -------------------------------------------------------
    size_t drainAll (std::vector<WaveBin>& out) { return ring_.drainAll (out); }
    size_t available() const noexcept { return ring_.available(); }
    uint64_t overflowCount() const noexcept { return ring_.overflowCount(); }
    size_t capacity() const noexcept { return ring_.capacity(); }

private:
    SpscRing<WaveBin> ring_;
    // producer-private
    bool open_ = false;
    int64_t bin_ = 0;
    float mn_ = 0.0f, mx_ = 0.0f;
};

} // namespace polytune::notes
