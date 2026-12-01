#pragma once
// =====================================================================================
//  AudioStore: the captured input audio (channel 0) on the host timeline, so the note
//  editor can play notes and sections by itself (click-to-hear, internal playhead),
//  Melodyne style.
//
//  Storage: 16-bit samples in one-second chunks indexed by timeline second (up to
//  kMaxSeconds). Chunks are allocated on the MESSAGE thread (ensure()) ahead of the
//  playhead; the AUDIO thread only writes into / reads from chunks that already exist
//  (lock-free, allocation-free). A write that lands in a missing chunk is dropped and the
//  second is reported through missedSecond() so the next ensure() allocates it.
//  clear() retires chunks; they are freed by collect() at least kGraceMs later, so an
//  audio-thread reader that loaded a pointer just before clear() never touches freed memory.
// =====================================================================================
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace polytune::notes {

class AudioStore
{
public:
    static constexpr int kMaxSeconds = 4 * 3600;    // 4 hours of timeline
    static constexpr int kGraceMs = 500;

    AudioStore() : chunks_ (new std::atomic<int16_t*>[kMaxSeconds])
    {
        for (int i = 0; i < kMaxSeconds; ++i) chunks_[i].store (nullptr, std::memory_order_relaxed);
        for (auto& w : written_) w.store (0, std::memory_order_relaxed);
    }
    ~AudioStore()
    {
        for (int i = 0; i < kMaxSeconds; ++i) delete[] chunks_[i].load();
        for (auto& r : retired_) delete[] r.data;
    }
    AudioStore (const AudioStore&) = delete;
    AudioStore& operator= (const AudioStore&) = delete;

    // ---- message thread ----------------------------------------------------------------
    // Changing the sample rate drops everything stored (it no longer lines up).
    void setSampleRate (double sr)
    {
        const int r = (int) std::lround (sr);
        if (r <= 0 || r == rate_.load()) return;
        clear();
        std::lock_guard<std::mutex> l (msg_);
        rate_.store (r);
    }
    // (ensure / clear / collect / setSampleRate may be called from different non-audio threads;
    //  they serialise on an internal mutex. The audio thread never takes it.)
    int sampleRate() const noexcept { return rate_.load (std::memory_order_relaxed); }

    // Make sure the chunks covering [t0, t1] exist (zero-filled), plus any second the audio
    // thread reported missing.
    void ensure (double t0, double t1)
    {
        std::lock_guard<std::mutex> l (msg_);
        const int r = rate_.load();
        if (r <= 0) return;
        const int miss = missed_.exchange (-1);
        if (miss >= 0) alloc (miss, r);
        int s0 = (int) std::floor (t0), s1 = (int) std::floor (t1);
        if (s0 < 0) s0 = 0;
        if (s1 >= kMaxSeconds) s1 = kMaxSeconds - 1;
        for (int s = s0; s <= s1; ++s) alloc (s, r);
    }

    // Drop all audio (e.g. CLEAR ALL in the editor).
    void clear()
    {
        std::lock_guard<std::mutex> l (msg_);
        const auto now = std::chrono::steady_clock::now();
        for (int i = 0; i < kMaxSeconds; ++i)
            if (auto* p = chunks_[i].exchange (nullptr)) retired_.push_back ({ p, now });
        for (auto& w : written_) w.store (0, std::memory_order_relaxed);
        bytes_.store (0);
        writes_.fetch_add (1);
    }

    // Silence [t0, t1) (the chunks stay allocated). Used to move imported audio.
    void clearRange (double t0, double t1)
    {
        std::lock_guard<std::mutex> l (msg_);
        const int r = rate_.load();
        if (r <= 0 || ! (t1 > t0)) return;
        int64_t a = (int64_t) std::llround (t0 * (double) r), b = (int64_t) std::llround (t1 * (double) r);
        if (a < 0) a = 0;
        for (int64_t i = a; i < b;)
        {
            const int64_t sec = i / r;
            if (sec >= kMaxSeconds) break;
            const int64_t end = (sec + 1) * r < b ? (sec + 1) * r : b;
            if (int16_t* c = chunks_[sec].load (std::memory_order_acquire))
                for (int64_t k = i; k < end; ++k) c[k - sec * r] = 0;
            i = end;
        }
        writes_.fetch_add (1);
    }

    // Seconds that hold written audio, ascending (for saving).
    std::vector<int> writtenSeconds() const
    {
        std::vector<int> out;
        for (int s = 0; s < kMaxSeconds; ++s)
            if (hasAudio ((double) s) && chunks_[s].load (std::memory_order_acquire) != nullptr) out.push_back (s);
        return out;
    }
    // Copies one second (sampleRate() samples) as int16; false if it is not allocated.
    bool readSecond (int s, int16_t* dst) const
    {
        const int r = rate_.load();
        if (s < 0 || s >= kMaxSeconds || r <= 0) return false;
        const int16_t* c = chunks_[s].load (std::memory_order_acquire);
        if (c == nullptr) return false;
        for (int i = 0; i < r; ++i) dst[i] = c[i];
        return true;
    }
    // Writes from a non-audio thread (imports, loading saved audio): allocates the chunks first.
    void writeOffline (double t, const float* data, int n)
    {
        const int r = rate_.load();
        if (r <= 0 || n <= 0) return;
        ensure (t, t + (double) n / (double) r);
        write (t, data, n);
    }
    // Changes whenever audio is written or cleared (lock-free; any thread). Used to know whether the
    // stored audio changed since it was saved.
    uint64_t writeCount() const noexcept { return writes_.load (std::memory_order_relaxed); }

    // Free retired chunks once no audio-thread reader can still hold them.
    void collect()
    {
        std::lock_guard<std::mutex> l (msg_);
        const auto now = std::chrono::steady_clock::now();
        for (size_t i = 0; i < retired_.size();)
            if (now - retired_[i].when > std::chrono::milliseconds (kGraceMs))
            {
                delete[] retired_[i].data;
                retired_[i] = retired_.back();
                retired_.pop_back();
            }
            else ++i;
    }

    size_t bytesUsed() const noexcept { return bytes_.load (std::memory_order_relaxed); }

    // True if any audio was stored in the second containing t (approximate: chunk exists
    // and has been written).
    bool hasAudio (double t) const noexcept
    {
        if (! (t >= 0.0)) return false;
        const int s = (int) t;
        return s < kMaxSeconds && written_[(size_t) s / 64].load (std::memory_order_relaxed) & (uint64_t (1) << (s % 64));
    }

    // ---- audio thread ------------------------------------------------------------------
    // Store n samples whose first sample is at timeline time t.
    void write (double t, const float* data, int n) noexcept
    {
        const int r = rate_.load (std::memory_order_relaxed);
        if (r <= 0 || data == nullptr || ! (t > -1.0e6)) return;
        int64_t idx = (int64_t) std::llround (t * (double) r);
        for (int i = 0; i < n;)
        {
            if (idx < 0) { ++idx; ++i; continue; }
            const int64_t sec = idx / r;
            if (sec >= kMaxSeconds) return;
            const int off = (int) (idx - sec * r);
            const int run = (r - off) < (n - i) ? (r - off) : (n - i);
            int16_t* c = chunks_[sec].load (std::memory_order_acquire);
            if (c == nullptr) missed_.store ((int) sec, std::memory_order_relaxed);
            else
            {
                for (int k = 0; k < run; ++k)
                {
                    float v = data[i + k] * 32767.0f;
                    v = v > 32767.0f ? 32767.0f : (v < -32767.0f ? -32767.0f : v);
                    c[off + k] = (int16_t) std::lrint (v);
                }
                written_[(size_t) sec / 64].fetch_or (uint64_t (1) << (sec % 64), std::memory_order_relaxed);
            }
            idx += run;
            i += run;
        }
        writes_.fetch_add (1, std::memory_order_relaxed);
    }

    // Read n samples starting at timeline time t (silence where nothing is stored).
    void read (double t, float* out, int n) const noexcept
    {
        const int r = rate_.load (std::memory_order_relaxed);
        if (r <= 0) { for (int i = 0; i < n; ++i) out[i] = 0.0f; return; }
        int64_t idx = (int64_t) std::llround (t * (double) r);
        for (int i = 0; i < n; ++i, ++idx)
        {
            float v = 0.0f;
            if (idx >= 0)
            {
                const int64_t sec = idx / r;
                if (sec < kMaxSeconds)
                    if (const int16_t* c = chunks_[sec].load (std::memory_order_acquire))
                        v = (float) c[idx - sec * r] * (1.0f / 32767.0f);
            }
            out[i] = v;
        }
    }

    // Second the audio thread wanted to write but had no chunk for (-1 = none).
    int missedSecond() const noexcept { return missed_.load (std::memory_order_relaxed); }

private:
    void alloc (int s, int r)
    {
        if (s < 0 || s >= kMaxSeconds || chunks_[s].load() != nullptr) return;
        auto* c = new int16_t[(size_t) r]();
        chunks_[s].store (c, std::memory_order_release);
        bytes_.fetch_add ((size_t) r * sizeof (int16_t));
    }

    struct Retired { int16_t* data; std::chrono::steady_clock::time_point when; };
    std::unique_ptr<std::atomic<int16_t*>[]> chunks_;
    std::atomic<uint64_t> written_[(kMaxSeconds + 63) / 64];
    std::vector<Retired> retired_;
    std::atomic<int> rate_ { 0 };
    std::atomic<int> missed_ { -1 };
    std::atomic<size_t> bytes_ { 0 };
    std::atomic<uint64_t> writes_ { 0 };
    std::mutex msg_;
};

} // namespace polytune::notes
