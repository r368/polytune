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

// ---- the manual-note pitch maths, shared by Note::mapPitch and the realtime table --------
// A note's drift curve is sampled on a uniform grid: point k is at t0 + k * kDriftStep.
constexpr double kDriftStep = 0.010;

// slow(t) = drift(t) - centre, linearly interpolated; 0 outside [t0, t0 + (n-1) * step].
// get(k) returns the k-th drift value (absolute MIDI).
template <typename Get>
inline float driftSlowAt (const Get& get, uint32_t n, double t0, float centre, double t) noexcept
{
    if (n == 0) return 0.0f;
    const double x = (t - t0) * (1.0 / kDriftStep);
    if (! (x >= 0.0) || x > (double) (n - 1)) return 0.0f;
    if (n == 1) return get (0) - centre;
    uint32_t k = (uint32_t) x;
    if (k > n - 2) k = n - 2;
    const float f = (float) (x - (double) k);
    const float a = get (k), b = get (k + 1);
    return (a + f * (b - a)) - centre;
}

// Manual note: edited + driftScale * slow + modScale * (sung - centre - slow)
inline float manualPitch (float edited, float centre, float modScale, float driftScale, float slow, float sung) noexcept
{
    return edited + driftScale * slow + modScale * (sung - centre - slow);
}

// ---- per-note edits of the Melodyne-style tools beyond centre / modulation / drift ---------
// Every field defaults to "no change". The message thread owns them in Note::fx; the realtime
// table carries a copy per entry.
struct NoteFx
{
    float gainDb = 0.0f;            // Amplitude tool, dB (-60 .. +24)
    bool  muted = false;            // Amplitude tool double-click
    float fadeIn = 0.0f;            // s: equal-power fade from the note start (0 = none)
    float fadeOut = 0.0f;           // s: equal-power fade to the note end (0 = none)
    float formantSemis = 0.0f;      // Formant tool: added to the global formant shift (-12 .. +12)
    // Pitch Transition tool: the edited pitch is reached over transIn seconds after the note start
    // (gliding from the sung pitch, i.e. out of the singer's own transition) and left over transOut
    // seconds before its end. 0 = no per-note transition (only the global Note Transition
    // smoothing applies, as before). transShape 0 = smooth S-curve, 1 = steep (fast start).
    float transIn = 0.0f, transOut = 0.0f, transShape = 0.0f;
    // Tilt tool: pitch slope (semitones per second) through tiltAnchor (s).
    float tilt = 0.0f;
    double tiltAnchor = 0.0;
    // Vibrato shaper: the note's own vibrato resynthesised at vibRateScale x its rate (1 = the sung
    // vibrato as is), plus an optional synthetic vibrato (peak depth cents, rate Hz).
    float vibRateScale = 1.0f;
    float addVibCents = 0.0f, addVibRateHz = 5.5f;
    // Fix Octave: the tracker heard this note `octave` semitones off (a multiple of 12). The note's
    // curve, drift and centre are stored corrected; the engines still detect the wrong octave, so the
    // realtime table matches at centre - octave and returns targets minus octave.
    int octave = 0;

    bool hasLevelEdits() const noexcept { return gainDb != 0.0f || muted || fadeIn > 0.0f || fadeOut > 0.0f || formantSemis != 0.0f; }
    bool hasPitchEdits() const noexcept
    {
        return transIn > 0.0f || transOut > 0.0f || tilt != 0.0f || vibRateScale != 1.0f || addVibCents > 0.0f;
    }
    bool isDefault() const noexcept { return *this == NoteFx {}; }
    bool operator== (const NoteFx& o) const noexcept
    {
        return gainDb == o.gainDb && muted == o.muted && fadeIn == o.fadeIn && fadeOut == o.fadeOut && formantSemis == o.formantSemis
            && transIn == o.transIn && transOut == o.transOut && transShape == o.transShape && tilt == o.tilt
            && tiltAnchor == o.tiltAnchor && vibRateScale == o.vibRateScale && addVibCents == o.addVibCents
            && addVibRateHz == o.addVibRateHz && octave == o.octave;
    }
    bool operator!= (const NoteFx& o) const noexcept { return ! (*this == o); }
};

// The time frame of a note, as the pitch maths needs it.
struct NoteSpan
{
    double start = 0.0, end = 0.0, stableStart = 0.0, stableEnd = 0.0;
    float vibDepthCents = 0.0f, vibRateHz = 0.0f;   // the note's own (sung) vibrato
};

constexpr double kFxTwoPi = 6.283185307179586476925;
constexpr double kDrawnFade = 0.015;   // s: a drawn curve blends in / out over this at its ends

inline float fxClamp01 (double u) noexcept { return u <= 0.0 ? 0.0f : (u >= 1.0 ? 1.0f : (float) u); }

// Transition curve 0..1 for u in 0..1: smoothstep at shape 0, 1 - (1-u)^3 (steep start) at 1.
inline float transitionCurve (double u, float shape) noexcept
{
    const float x = fxClamp01 (u);
    const float s = x * x * (3.0f - 2.0f * x);
    const float y = 1.0f - x;
    const float f = 1.0f - y * y * y;
    return s + fxClamp01 (shape) * (f - s);
}

// Linear gain of a note at time t (mute, gain, equal-power fades).
inline float noteGainAt (const NoteFx& fx, double start, double end, double t) noexcept
{
    if (fx.muted) return 0.0f;
    float g = fx.gainDb == 0.0f ? 1.0f : std::pow (10.0f, fx.gainDb * 0.05f);
    if (fx.fadeIn > 0.0f && t < start + fx.fadeIn) g *= (float) std::sin (0.25 * kFxTwoPi * fxClamp01 ((t - start) / fx.fadeIn));
    if (fx.fadeOut > 0.0f && t > end - fx.fadeOut) g *= (float) std::sin (0.25 * kFxTwoPi * fxClamp01 ((end - t) / fx.fadeOut));
    return g;
}

// The full manual-note mapping (all in the note's corrected pitch domain):
//   fast   = sung - centre - slow   (vibrato + jitter); with vibRateScale != 1 and a sung vibrato it is
//            replaced, over the stable part (60 ms ramps), by a sine of the sung depth at rate x scale
//   p      = edited + driftScale * slow + modScale * fast + tilt * (t - anchor) + added vibrato
//            (added vibrato: phase 0 at the note start, fades in over 150 ms, out over the last 60 ms)
//   drawn  : where a drawn curve exists, p moves to it (weight drawnW, 0..1)
//   result = sung + w * (p - sung), w = transition-in curve * transition-out curve (1 without)
// With NoteFx{} and drawnW = 0 this equals manualPitch().
inline float manualPitchFx (const NoteFx& fx, const NoteSpan& sp, double t, float edited, float centre,
                            float modScale, float driftScale, float slow, float sung, float drawnW, float drawn) noexcept
{
    float fast = sung - centre - slow;
    if (fx.vibRateScale != 1.0f && sp.vibDepthCents > 1.0f && sp.vibRateHz > 0.0f && sp.stableEnd > sp.stableStart)
    {
        const double ramp = 0.06;
        const float e = fxClamp01 ((t - sp.stableStart) / ramp) * fxClamp01 ((sp.stableEnd - t) / ramp);
        if (e > 0.0f)
        {
            const float syn = sp.vibDepthCents * 0.01f * (float) std::sin (kFxTwoPi * (double) (sp.vibRateHz * fx.vibRateScale) * (t - sp.stableStart));
            fast += e * (syn - fast);
        }
    }
    float p = edited + driftScale * slow + modScale * fast;
    if (fx.tilt != 0.0f) p += fx.tilt * (float) (t - fx.tiltAnchor);
    if (fx.addVibCents > 0.0f && fx.addVibRateHz > 0.0f)
    {
        const float e = fxClamp01 ((t - sp.start) / 0.15) * fxClamp01 ((sp.end - t) / 0.06);
        p += e * fx.addVibCents * 0.01f * (float) std::sin (kFxTwoPi * (double) fx.addVibRateHz * (t - sp.start));
    }
    if (drawnW > 0.0f) p += drawnW * (drawn - p);
    float w = 1.0f;
    if (fx.transIn > 0.0f)  w *= transitionCurve ((t - sp.start) / fx.transIn, fx.transShape);
    if (fx.transOut > 0.0f) w *= transitionCurve ((sp.end - t) / fx.transOut, fx.transShape);
    return sung + w * (p - sung);
}

// A drawn pitch curve on the uniform kDriftStep grid starting at t0: returns the blend weight at t
// (0 outside the curve, ramping over kDrawnFade at both ends) and writes the value. get(k) = k-th value.
template <typename Get>
inline float drawnAt (const Get& get, uint32_t n, double t0, double t, float& value) noexcept
{
    if (n < 2) return 0.0f;
    const double t1 = t0 + (double) (n - 1) * kDriftStep;
    if (! (t >= t0 && t <= t1)) return 0.0f;
    const double x = (t - t0) * (1.0 / kDriftStep);
    uint32_t k = (uint32_t) x;
    if (k > n - 2) k = n - 2;
    const float f = (float) (x - (double) k);
    const float a = get (k), b = get (k + 1);
    value = a + f * (b - a);
    const double edge = (t - t0) < (t1 - t) ? (t - t0) : (t1 - t);
    return fxClamp01 (edge / kDrawnFade);
}

struct OverrideEntry
{
    float centre = 0.0f;     // originalCentre in the DETECTED domain (= stored centre - fx.octave) (MIDI)
    float centreTrue = 0.0f; // originalCentre as stored in the note (octave-corrected)
    float edited = 0.0f;     // editedPitch (MIDI)
    float modScale = 1.0f;   // Pitch Modulation (fast part) scale
    float driftScale = 1.0f; // Pitch Drift (slow part) scale
    float radius = 1.0f;     // match radius around centre (semitones, >= 1)
    NoteState state = NoteState::Auto;
    uint32_t driftOff = 0;   // drift curve = driftPool[driftOff .. driftOff + driftCount)
    uint32_t driftCount = 0;
    double driftT0 = 0.0;    // time of the first drift sample
    uint32_t drawnOff = 0;   // drawn curve = drawnPool[drawnOff .. drawnOff + drawnCount)
    uint32_t drawnCount = 0;
    double drawnT0 = 0.0;
    NoteSpan span;
    NoteFx fx;
};

struct OverrideTable
{
    // Elementary time segments: segment s covers [bounds[s], bounds[s+1]); the entries whose
    // note covers it are refs[segStart[s] .. segStart[s+1]).
    std::vector<double> bounds;
    std::vector<uint32_t> segStart;
    std::vector<uint32_t> refs;
    std::vector<OverrideEntry> entries;
    std::vector<float> driftPool;   // drift samples (absolute MIDI) of the Manual entries
    std::vector<float> drawnPool;   // drawn pitch samples (absolute MIDI) of the Manual entries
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

    // The entries covering `time` are refs[b .. e). False if none. Audio-thread safe.
    bool segmentAt (double time, uint32_t& b, uint32_t& e) const noexcept
    {
        const size_t nb = bounds.size();
        if (nb < 2 || ! (time >= bounds[0]) || ! (time < bounds[nb - 1])) return false;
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
        b = segStart[s]; e = segStart[s + 1];
        return b < e;
    }

    // The note that matches a detected pitch at `time`: nearest (detected-domain) centre within its radius.
    const OverrideEntry* match (double time, float detected) const noexcept
    {
        uint32_t b = 0, e = 0;
        if (! std::isfinite (detected) || ! segmentAt (time, b, e)) return nullptr;
        const OverrideEntry* best = nullptr;
        float bestD = 1.0e30f;
        for (uint32_t k = b; k < e; ++k)
        {
            const OverrideEntry& en = entries[refs[k]];
            const float d = std::fabs (detected - en.centre);
            if (d <= en.radius && d < bestD) { bestD = d; best = &en; }
        }
        return best;
    }

    // Audio-thread safe (const, no allocation). O(log segments + notes covering t).
    bool lookup (double time, float detected, float& target) const noexcept
    {
        const OverrideEntry* best = match (time, detected);
        if (best == nullptr) return false;
        switch (best->state)
        {
            case NoteState::Manual:
            {
                const float* pool = driftPool.data() + best->driftOff;
                const float slow = driftSlowAt ([pool] (uint32_t k) { return pool[k]; }, best->driftCount, best->driftT0, best->centreTrue, time);
                const float oct = (float) best->fx.octave;
                if (best->fx.isDefault() && best->drawnCount == 0)   // plain edit: the original maths, bit for bit
                {
                    target = manualPitch (best->edited, best->centreTrue, best->modScale, best->driftScale, slow, detected);
                    return true;
                }
                float dv = 0.0f, dw = 0.0f;
                if (best->drawnCount > 0)
                {
                    const float* dp = drawnPool.data() + best->drawnOff;
                    dw = drawnAt ([dp] (uint32_t k) { return dp[k]; }, best->drawnCount, best->drawnT0, time, dv);
                }
                target = manualPitchFx (best->fx, best->span, time, best->edited, best->centreTrue, best->modScale, best->driftScale,
                                        slow, detected + oct, dw, dv) - oct;
                return true;
            }
            case NoteState::Bypass: target = detected; return true;
            case NoteState::Auto:   default: return false;   // an unedited note is nearest: auto-tune decides
        }
    }

    // Per-note formant / gain (PitchHooks::noteExtras). A non-finite detected pitch (unvoiced
    // input: consonants, breaths) takes the first note covering `time` that has level edits.
    bool extras (double time, float detected, float& formantSemis, float& gainLin) const noexcept
    {
        const OverrideEntry* en = nullptr;
        if (std::isfinite (detected)) en = match (time, detected);
        else
        {
            uint32_t b = 0, e = 0;
            if (segmentAt (time, b, e))
                for (uint32_t k = b; k < e && en == nullptr; ++k)
                    if (entries[refs[k]].fx.hasLevelEdits()) en = &entries[refs[k]];
        }
        if (en == nullptr || ! en->fx.hasLevelEdits()) return false;
        formantSemis = en->fx.formantSemis;
        gainLin = noteGainAt (en->fx, en->span.start, en->span.end, time);
        return true;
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
    bool extras (double time, float detected, float& formantSemis, float& gainLin) const noexcept
    {
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const OverrideTable* t = current_.load (std::memory_order_seq_cst);
        const bool ok = t != nullptr && t->extras (time, detected, formantSemis, gainLin);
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
