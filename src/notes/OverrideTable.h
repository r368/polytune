#pragma once
// =====================================================================================
//  OverrideTable: immutable, time-sorted lookup table built from the note session on the
//  message thread and read lock-free by the audio thread.
//  OverrideStore: owns the currently published table (atomic pointer) plus retired tables,
//  which only the message thread frees (the audio thread never frees memory).
// =====================================================================================
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace polytune::notes {

enum class NoteState : uint8_t { Auto = 0, Manual = 1, Bypass = 2 };

struct OverrideEntry
{
    float centre = 0.0f;     // originalCentre (MIDI)
    float edited = 0.0f;     // editedPitch (MIDI)
    float keep = 1.0f;       // 1 - flatten
    float radius = 1.0f;     // match radius around centre (semitones, >= 1)
    NoteState state = NoteState::Auto;
};

struct OverrideTable
{
    // Elementary time segments: segment s covers [bounds[s], bounds[s+1]); the entries whose
    // note covers it are refs[segStart[s] .. segStart[s+1]).
    std::vector<double> bounds;
    std::vector<uint32_t> segStart;
    std::vector<uint32_t> refs;
    std::vector<OverrideEntry> entries;
    uint64_t version = 0;
    // O(1) accelerator: grid[g] = segment containing gridT0 + g / gridScale
    double gridT0 = 0.0, gridScale = 0.0;
    std::vector<uint32_t> grid;

    // Call after filling bounds (message thread).
    void buildGrid()
    {
        grid.clear();
        if (bounds.size() < 2) return;
        const size_t nb = (2 * bounds.size() < 64 ? 64 : 2 * bounds.size());
        gridT0 = bounds.front();
        const double span = bounds.back() - bounds.front();
        gridScale = span > 0.0 ? (double) nb / span : 0.0;
        grid.resize (nb + 1);
        size_t s = 0;
        for (size_t g = 0; g <= nb; ++g)
        {
            const double t = gridT0 + (double) g / gridScale;
            while (s + 2 < bounds.size() && bounds[s + 1] <= t) ++s;
            grid[g] = (uint32_t) s;
        }
    }

    // Audio-thread safe (const, no allocation). O(log segments + notes covering t).
    bool lookup (double time, float detected, float& target) const noexcept
    {
        const size_t nb = bounds.size();
        if (nb < 2 || ! (time >= bounds[0]) || ! (time < bounds[nb - 1]) || ! std::isfinite (detected)) return false;
        size_t s;
        if (! grid.empty())
        {
            size_t g = (size_t) ((time - gridT0) * gridScale);
            if (g >= grid.size()) g = grid.size() - 1;
            s = grid[g];
            for (int step = 0; s + 2 < nb && bounds[s + 1] <= time; ++step)
            {
                if (step == 8)   // dense spot: finish with a binary search (keeps O(log n))
                {
                    s = (size_t) (std::upper_bound (bounds.begin() + (long) s, bounds.end(), time) - bounds.begin()) - 1;
                    break;
                }
                ++s;
            }
        }
        else
            s = (size_t) (std::upper_bound (bounds.begin(), bounds.end(), time) - bounds.begin()) - 1;
        const uint32_t b = segStart[s], e = segStart[s + 1];
        const OverrideEntry* best = nullptr;
        float bestD = 1.0e30f;
        for (uint32_t k = b; k < e; ++k)
        {
            const OverrideEntry& en = entries[refs[k]];
            const float d = std::fabs (detected - en.centre);
            if (d <= en.radius && d < bestD) { bestD = d; best = &en; }
        }
        if (best == nullptr) return false;
        switch (best->state)
        {
            case NoteState::Manual: target = best->edited + best->keep * (detected - best->centre); return true;
            case NoteState::Bypass: target = detected; return true;
            case NoteState::Auto:   default: return false;   // an unedited note is nearest: auto-tune decides
        }
    }
};

class OverrideStore
{
public:
    OverrideStore() = default;
    OverrideStore (const OverrideStore&) = delete;
    OverrideStore& operator= (const OverrideStore&) = delete;
    ~OverrideStore()
    {
        delete current_.exchange (nullptr);
        garbage_.clear();
    }

    // ---- audio thread --------------------------------------------------------------------
    bool lookup (double time, float detected, float& target) const noexcept
    {
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const OverrideTable* t = current_.load (std::memory_order_seq_cst);
        const bool ok = t != nullptr && t->lookup (time, detected, target);
        readers_.fetch_sub (1, std::memory_order_seq_cst);
        return ok;
    }

    // ---- message thread ------------------------------------------------------------------
    // Takes ownership. The previous table is retired, not freed.
    void publish (std::unique_ptr<OverrideTable> table)
    {
        const OverrideTable* old = current_.exchange (table.release(), std::memory_order_seq_cst);
        if (old != nullptr) garbage_.emplace_back (old);
    }

    // Frees retired tables if no audio-thread lookup is in flight right now. Any reader that
    // could still hold a retired pointer incremented readers_ before loading it, and every
    // retired table was swapped out before this load (all seq_cst), so readers_ == 0 proves
    // nobody holds one. Returns the number freed. Call regularly (NoteHooks::pump does).
    size_t collectGarbage()
    {
        if (garbage_.empty()) return 0;
        if (readers_.load (std::memory_order_seq_cst) != 0) return 0;
        const size_t n = garbage_.size();
        garbage_.clear();
        return n;
    }

    size_t retiredCount() const noexcept { return garbage_.size(); }
    // Message thread only (the pointer stays valid until the next publish + collect).
    const OverrideTable* current() const noexcept { return current_.load (std::memory_order_acquire); }

private:
    std::atomic<const OverrideTable*> current_ { nullptr };
    mutable std::atomic<int> readers_ { 0 };
    std::vector<std::unique_ptr<const OverrideTable>> garbage_;
};

} // namespace polytune::notes
