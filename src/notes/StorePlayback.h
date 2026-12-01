#pragma once
// =====================================================================================
//  StorePlayback: sections of the song timeline that PolyTune plays from its stored audio
//  instead of the live input (timing edits, D1, and comped takes, D9). JUCE-free.
//
//  MESSAGE THREAD builds a StorePlan: one or more regions, each a rendered block of audio for
//  out samples [s0, s0 + audio.size()) at the plan's rate (time-stretched for timing edits, see
//  TimeStretch.h), and publishes it (atomic pointer; retired plans are freed by collect() once no
//  audio-thread reader can hold them, as OverrideStore does).
//  AUDIO THREAD (lock-free, allocation-free): apply() replaces the input of a block where a region
//  covers it. Each region fades in / out over `fade` samples at its ends (raised cosine against the
//  live input); a region is rendered with that margin on both sides, where the map is the identity,
//  so the crossfade joins identical material when the DAW plays the captured clip.
//  read() is the same for in-plugin playback / offline renders (store audio where no region).
//  With no plan (or an empty one) nothing changes: the live input passes bit for bit.
// =====================================================================================
#include "AudioStore.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace polytune::notes {

struct StoreRegion
{
    int64_t s0 = 0;              // first out sample
    std::vector<float> audio;    // rendered input replacement (mono)
    int fade = 0;                // crossfade length at both ends (samples)
    int64_t end() const noexcept { return s0 + (int64_t) audio.size(); }
};

struct StorePlan
{
    int rate = 0;
    std::vector<StoreRegion> regions;   // sorted, disjoint
    uint64_t version = 0;

    // weight of the region at out sample s (0 outside, raised-cosine ramps at the ends)
    static float weight (const StoreRegion& r, int64_t s) noexcept
    {
        const int64_t i = s - r.s0, n = (int64_t) r.audio.size();
        if (i < 0 || i >= n) return 0.0f;
        if (r.fade <= 0) return 1.0f;
        const int64_t e = i < n - 1 - i ? i : n - 1 - i;
        if (e >= r.fade) return 1.0f;
        const double u = (double) e / (double) r.fade;
        return (float) (0.5 - 0.5 * std::cos (3.14159265358979323846 * u));
    }

    const StoreRegion* regionAt (int64_t s) const noexcept
    {
        size_t lo = 0, hi = regions.size();
        while (lo < hi)
        {
            const size_t m = (lo + hi) / 2;
            if (regions[m].end() <= s) lo = m + 1; else hi = m;
        }
        return lo < regions.size() && regions[lo].s0 <= s ? &regions[lo] : nullptr;
    }

    bool overlaps (int64_t s, int n) const noexcept
    {
        const StoreRegion* r = regionAt (s);
        if (r != nullptr) return true;
        for (const StoreRegion& g : regions) if (g.s0 < s + n && g.end() > s) return true;
        return false;
    }

    // Replaces ch[c][i] (i < n) for out samples s + i inside a region. Returns true if any changed.
    bool apply (int64_t s, float* const* ch, int numCh, int n) const noexcept
    {
        if (regions.empty() || n <= 0) return false;
        bool any = false;
        for (const StoreRegion& r : regions)
        {
            if (r.s0 >= s + n || r.end() <= s) continue;
            const int64_t a = r.s0 > s ? r.s0 : s, b = r.end() < s + n ? r.end() : s + n;
            for (int64_t q = a; q < b; ++q)
            {
                const float w = weight (r, q), v = r.audio[(size_t) (q - r.s0)];
                for (int c = 0; c < numCh; ++c)
                {
                    float& x = ch[c][q - s];
                    x = w >= 1.0f ? v : x + w * (v - x);
                }
            }
            any = true;
        }
        return any;
    }
};

class StorePlayback
{
public:
    StorePlayback() = default;
    StorePlayback (const StorePlayback&) = delete;
    StorePlayback& operator= (const StorePlayback&) = delete;
    ~StorePlayback() { delete current_.exchange (nullptr); }

    // ---- audio thread ----------------------------------------------------------------------
    // Block of the DAW timeline starting at blockTime: replaces the input where the plan covers it.
    bool apply (double blockTime, double rate, float* const* ch, int numCh, int n) const noexcept
    {
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const StorePlan* p = current_.load (std::memory_order_seq_cst);
        bool any = false;
        if (p != nullptr && ! p->regions.empty() && (double) p->rate == rate)
            any = p->apply ((int64_t) std::llround (blockTime * rate), ch, numCh, n);
        readers_.fetch_sub (1, std::memory_order_seq_cst);
        return any;
    }
    // n samples of what plays at out time t: the plan where it covers t, the store elsewhere
    // (in-plugin playback and offline renders; any thread that may read the store).
    void read (const AudioStore& store, double t, float* out, int n) const noexcept
    {
        store.read (t, out, n);
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const StorePlan* p = current_.load (std::memory_order_seq_cst);
        if (p != nullptr && ! p->regions.empty() && p->rate == store.sampleRate())
        {
            float* ch[1] = { out };
            p->apply ((int64_t) std::llround (t * (double) p->rate), ch, 1, n);
        }
        readers_.fetch_sub (1, std::memory_order_seq_cst);
    }
    // true if a region (with its fades) covers DAW time t (audio thread: what is heard there is not
    // the live input, so the live capture must not record it)
    bool covers (double t) const noexcept
    {
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const StorePlan* p = current_.load (std::memory_order_seq_cst);
        const bool c = p != nullptr && p->rate > 0 && p->regionAt ((int64_t) std::llround (t * (double) p->rate)) != nullptr;
        readers_.fetch_sub (1, std::memory_order_seq_cst);
        return c;
    }
    bool active() const noexcept
    {
        const StorePlan* p = current_.load (std::memory_order_acquire);
        return p != nullptr && ! p->regions.empty();
    }

    // ---- message thread --------------------------------------------------------------------
    void publish (std::unique_ptr<StorePlan> plan)
    {
        const StorePlan* old = current_.exchange (plan.release(), std::memory_order_seq_cst);
        if (old != nullptr) garbage_.emplace_back (old);
        collect();
    }
    size_t collect()
    {
        if (garbage_.empty() || readers_.load (std::memory_order_seq_cst) != 0) return 0;
        const size_t n = garbage_.size();
        garbage_.clear();
        return n;
    }
    const StorePlan* current() const noexcept { return current_.load (std::memory_order_acquire); }

private:
    std::atomic<const StorePlan*> current_ { nullptr };
    mutable std::atomic<int> readers_ { 0 };
    std::vector<std::unique_ptr<const StorePlan>> garbage_;
};

} // namespace polytune::notes
