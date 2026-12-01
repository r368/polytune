#pragma once
// =====================================================================================
//  ChordTrack (Phase 3, C8): a chord lane on the song timeline.
//
//  * Chord: [start, end) seconds, root pitch class 0..11, quality (index into chordQualities()).
//  * ChordTrack: sorted, non-overlapping chords. MESSAGE THREAD ONLY (the plugin guards it with
//    its multiMutex). Text serialisation for the plugin state and the LINK group.
//  * recogniseChord(): names a set of pitch classes (from held MIDI notes or a polyphonic guide).
//  * ChordRecorder: turns a stream of "held MIDI notes changed" events into chords.
//  * ChordTable + RcuStore: an immutable copy of the track for the AUDIO THREAD (CHORD TARGETS):
//    lock-free, allocation-free lookups; tables are retired and freed on the message thread.
//  JUCE-free (unit tested in tests/multi).
// =====================================================================================
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace polytune::notes {

struct ChordQuality
{
    const char* suffix;           // "C" + suffix = the chord's name ("" = major)
    const char* menuName;         // for the chord picker
    std::array<int, 4> steps;     // semitones above the root (-1 = unused)
};

// The qualities the recogniser and the picker know, in picker order.
inline const std::vector<ChordQuality>& chordQualities()
{
    static const std::vector<ChordQuality> q {
        { "",     "major",          { 0, 4, 7, -1 } },
        { "m",    "minor",          { 0, 3, 7, -1 } },
        { "7",    "7 (dominant)",   { 0, 4, 7, 10 } },
        { "maj7", "maj7",           { 0, 4, 7, 11 } },
        { "m7",   "m7",             { 0, 3, 7, 10 } },
        { "dim",  "dim",            { 0, 3, 6, -1 } },
        { "aug",  "aug",            { 0, 4, 8, -1 } },
        { "sus2", "sus2",           { 0, 2, 7, -1 } },
        { "sus4", "sus4",           { 0, 5, 7, -1 } },
        { "6",    "6",              { 0, 4, 7, 9 } },
        { "m6",   "m6",             { 0, 3, 7, 9 } },
        { "m7b5", "m7b5 (half-dim)",{ 0, 3, 6, 10 } },
        { "dim7", "dim7",           { 0, 3, 6, 9 } },
        { "5",    "5 (power)",      { 0, 7, -1, -1 } },
    };
    return q;
}

inline const char* pitchClassName (int pc)
{
    static const char* const n[] { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    return n[((pc % 12) + 12) % 12];
}

// 12-bit pitch-class mask of a chord (bit pc set = chord tone).
inline uint16_t chordMask (int root, int quality)
{
    const auto& qs = chordQualities();
    if (quality < 0 || quality >= (int) qs.size()) return 0;
    uint16_t m = 0;
    for (int s : qs[(size_t) quality].steps)
        if (s >= 0) m = (uint16_t) (m | (1u << (((root + s) % 12 + 12) % 12)));
    return m;
}

inline int popCount12 (uint16_t m) { int c = 0; for (int i = 0; i < 12; ++i) c += (m >> i) & 1; return c; }

struct Chord
{
    double start = 0.0, end = 0.0;   // seconds, [start, end)
    int root = 0;                    // pitch class 0..11
    int quality = 0;                 // index into chordQualities()
    uint16_t mask() const { return chordMask (root, quality); }
    std::string name() const
    {
        const auto& qs = chordQualities();
        return std::string (pitchClassName (root)) + (quality >= 0 && quality < (int) qs.size() ? qs[(size_t) quality].suffix : "?");
    }
    bool operator== (const Chord& o) const { return start == o.start && end == o.end && root == o.root && quality == o.quality; }
};

// Names a set of pitch classes. bassPc (-1 = unknown) breaks ties between inversions (C6 vs Am7).
// Needs at least 2 pitch classes. Score per (root, quality): 2 per chord tone present, -1.5 per
// chord tone missing, -2 per extra note, +0.5 if the root is the bass; the root must be present.
// Returns false if nothing scores above 1.
inline bool recogniseChord (uint16_t pcs, int bassPc, int& root, int& quality)
{
    if (popCount12 (pcs) < 2) return false;
    const auto& qs = chordQualities();
    float best = 1.0f;
    bool found = false;
    for (int r = 0; r < 12; ++r)
    {
        if (! ((pcs >> r) & 1)) continue;
        for (int q = 0; q < (int) qs.size(); ++q)
        {
            const uint16_t t = chordMask (r, q);
            const int matched = popCount12 ((uint16_t) (pcs & t)), missing = popCount12 ((uint16_t) (t & ~pcs)),
                      extra = popCount12 ((uint16_t) (pcs & ~t & 0xfff));
            float s = 2.0f * (float) matched - 1.5f * (float) missing - 2.0f * (float) extra - 0.001f * (float) q;
            if (r == bassPc) s += 0.5f;
            if (s > best) { best = s; root = r; quality = q; found = true; }
        }
    }
    return found;
}

class ChordTrack
{
public:
    const std::vector<Chord>& chords() const { return chords_; }
    uint64_t revision() const { return revision_; }
    bool empty() const { return chords_.empty(); }

    // Puts a chord on [start, end): chords it overlaps are trimmed or removed. Returns its index.
    int set (double start, double end, int root, int quality)
    {
        if (! (std::isfinite (start) && std::isfinite (end)) || end - start < 1.0e-4) return -1;
        if (quality < 0 || quality >= (int) chordQualities().size()) return -1;
        clearRange (start, end);
        Chord c; c.start = start; c.end = end; c.root = ((root % 12) + 12) % 12; c.quality = quality;
        auto it = std::lower_bound (chords_.begin(), chords_.end(), start, [] (const Chord& a, double t) { return a.start < t; });
        const int idx = (int) (it - chords_.begin());
        chords_.insert (it, c);
        ++revision_;
        return idx;
    }

    // Removes [t0, t1) from the track (chords partly inside are trimmed, a chord spanning it is split).
    void clearRange (double t0, double t1)
    {
        std::vector<Chord> out;
        out.reserve (chords_.size() + 1);
        bool changed = false;
        for (const Chord& c : chords_)
        {
            if (c.end <= t0 || c.start >= t1) { out.push_back (c); continue; }
            changed = true;
            if (c.start < t0) { Chord a = c; a.end = t0; if (a.end - a.start >= 1.0e-4) out.push_back (a); }
            if (c.end > t1)   { Chord b = c; b.start = t1; if (b.end - b.start >= 1.0e-4) out.push_back (b); }
        }
        if (changed) { chords_ = std::move (out); ++revision_; }
    }

    bool remove (int index)
    {
        if (index < 0 || index >= (int) chords_.size()) return false;
        chords_.erase (chords_.begin() + index);
        ++revision_;
        return true;
    }

    // Changes a chord's root / quality (same span).
    bool change (int index, int root, int quality)
    {
        if (index < 0 || index >= (int) chords_.size() || quality < 0 || quality >= (int) chordQualities().size()) return false;
        chords_[(size_t) index].root = ((root % 12) + 12) % 12;
        chords_[(size_t) index].quality = quality;
        ++revision_;
        return true;
    }

    // Moves a chord's end (clamped between its start + 50 ms and the next chord's start).
    bool setEnd (int index, double end)
    {
        if (index < 0 || index >= (int) chords_.size() || ! std::isfinite (end)) return false;
        Chord& c = chords_[(size_t) index];
        double lim = index + 1 < (int) chords_.size() ? chords_[(size_t) index + 1].start : 1.0e12;
        end = std::max (c.start + 0.05, std::min (end, lim));
        if (end == c.end) return false;
        c.end = end;
        ++revision_;
        return true;
    }

    int indexAt (double t) const
    {
        auto it = std::upper_bound (chords_.begin(), chords_.end(), t, [] (double x, const Chord& a) { return x < a.start; });
        if (it == chords_.begin()) return -1;
        --it;
        return t < it->end ? (int) (it - chords_.begin()) : -1;
    }
    const Chord* chordAt (double t) const { const int i = indexAt (t); return i >= 0 ? &chords_[(size_t) i] : nullptr; }

    // The chord sounding over most of [t0, t1) (nullptr if none covers any of it).
    const Chord* chordOver (double t0, double t1) const
    {
        const Chord* best = nullptr; double bestOv = 0.0;
        for (const Chord& c : chords_)
        {
            const double ov = std::min (c.end, t1) - std::max (c.start, t0);
            if (ov > bestOv) { bestOv = ov; best = &c; }
        }
        return best;
    }

    void clear() { if (! chords_.empty()) { chords_.clear(); ++revision_; } }

    // "start end root quality;" per chord (times with microsecond precision).
    std::string serialize() const
    {
        std::string s;
        char buf[96];
        for (const Chord& c : chords_)
        {
            std::snprintf (buf, sizeof (buf), "%.6f %.6f %d %d;", c.start, c.end, c.root, c.quality);
            s += buf;
        }
        return s;
    }
    bool deserialize (const std::string& s)
    {
        std::vector<Chord> v;
        size_t pos = 0;
        while (pos < s.size())
        {
            const size_t semi = s.find (';', pos);
            if (semi == std::string::npos) break;
            Chord c; double a = 0, b = 0; int r = 0, q = 0;
            if (std::sscanf (s.substr (pos, semi - pos).c_str(), "%lf %lf %d %d", &a, &b, &r, &q) != 4) return false;
            if (! (std::isfinite (a) && std::isfinite (b) && b > a) || q < 0 || q >= (int) chordQualities().size()) return false;
            c.start = a; c.end = b; c.root = ((r % 12) + 12) % 12; c.quality = q;
            v.push_back (c);
            pos = semi + 1;
        }
        std::sort (v.begin(), v.end(), [] (const Chord& x, const Chord& y) { return x.start < y.start; });
        for (size_t i = 1; i < v.size(); ++i) if (v[i].start < v[i - 1].end) v[i].start = v[i - 1].end;
        v.erase (std::remove_if (v.begin(), v.end(), [] (const Chord& c) { return c.end - c.start < 1.0e-4; }), v.end());
        chords_ = std::move (v);
        ++revision_;
        return true;
    }

    // Chords from (possibly polyphonic) notes, e.g. a MIDI guide file: the timeline is cut at every
    // note start / end, each piece with >= 2 pitch classes is named, equal neighbours are joined and
    // pieces shorter than minLen are dropped (a passing note). Returns the number of chords.
    struct PitchSpan { double start, end; int pitch; };
    static std::vector<Chord> chordsFromNotes (const std::vector<PitchSpan>& notes, double minLen = 0.12)
    {
        std::vector<double> cuts;
        for (const auto& n : notes) if (n.end > n.start) { cuts.push_back (n.start); cuts.push_back (n.end); }
        std::sort (cuts.begin(), cuts.end());
        cuts.erase (std::unique (cuts.begin(), cuts.end()), cuts.end());
        std::vector<Chord> out;
        for (size_t i = 0; i + 1 < cuts.size(); ++i)
        {
            const double a = cuts[i], b = cuts[i + 1], mid = 0.5 * (a + b);
            uint16_t pcs = 0; int bass = 1000;
            for (const auto& n : notes)
                if (n.start <= mid && n.end > mid) { pcs = (uint16_t) (pcs | (1u << (((n.pitch % 12) + 12) % 12))); bass = std::min (bass, n.pitch); }
            int r = 0, q = 0;
            if (! recogniseChord (pcs, bass < 1000 ? ((bass % 12) + 12) % 12 : -1, r, q)) continue;
            if (! out.empty() && out.back().root == r && out.back().quality == q && std::abs (out.back().end - a) < 1.0e-6) { out.back().end = b; continue; }
            Chord c; c.start = a; c.end = b; c.root = r; c.quality = q;
            out.push_back (c);
        }
        out.erase (std::remove_if (out.begin(), out.end(), [minLen] (const Chord& c) { return c.end - c.start < minLen; }), out.end());
        // close the small gaps a dropped passing note left between two chords
        for (size_t i = 1; i < out.size(); ++i)
            if (out[i].start - out[i - 1].end < minLen && out[i].start > out[i - 1].end) out[i - 1].end = out[i].start;
        return out;
    }

private:
    std::vector<Chord> chords_;
    uint64_t revision_ = 0;
};

// One "held MIDI notes changed" event from the audio thread: time and the 128 held notes.
struct HeldEvent
{
    double time = 0.0;
    uint64_t held[2] { 0, 0 };
    bool stop = false;   // the transport stopped (or jumped): close the open chord here
};

// Records chords from MIDI (CHORD REC). Feed held-note events in time order; finished chords are
// written into the track (replacing what was there). A release shorter than bridgeGap between two
// chords is bridged (hands lifted to change chords); a chord released note by note ends at its first
// release, and one pressed note by note (within minLength) starts at its first note.
class ChordRecorder
{
public:
    double bridgeGap = 0.15;
    double minLength = 0.08;

    void feed (const HeldEvent& e, ChordTrack& track)
    {
        if (e.stop) { if (open_) finish (pendingEnd_ >= 0.0 ? pendingEnd_ : e.time, track); pendingEnd_ = -1.0; return; }
        if (open_ && e.time < start_ - 0.001) { finish (pendingEnd_ >= 0.0 ? pendingEnd_ : start_, track); pendingEnd_ = -1.0; }  // jumped back
        uint16_t pcs = 0; int bass = -1;
        for (int n = 0; n < 128; ++n)
            if ((e.held[n >> 6] >> (n & 63)) & 1u) { pcs = (uint16_t) (pcs | (1u << (n % 12))); if (bass < 0) bass = n % 12; }
        int r = 0, q = 0;
        const bool isChord = recogniseChord (pcs, bass, r, q);
        if (! isChord)
        {
            if (open_ && pendingEnd_ < 0.0) pendingEnd_ = e.time;
            return;
        }
        if (open_ && pcs != openPcs_ && (pcs & ~openPcs_) == 0)
        {   // some notes of the open chord let go (a chord released note by note): a release, not a new chord
            if (pendingEnd_ < 0.0) pendingEnd_ = e.time;
            return;
        }
        if (open_ && pendingEnd_ < 0.0 && e.time - start_ < minLength && (openPcs_ & ~pcs) == 0)
        {   // more notes of a chord being pressed one by one: the same chord, from its first note
            root_ = r; quality_ = q; openPcs_ = pcs;
            return;
        }
        if (open_)
        {
            const bool same = r == root_ && q == quality_;
            if (same && (pendingEnd_ < 0.0 || e.time - pendingEnd_ <= bridgeGap)) { pendingEnd_ = -1.0; openPcs_ = pcs; return; }
            const double end = (pendingEnd_ >= 0.0 && e.time - pendingEnd_ > bridgeGap) ? pendingEnd_ : e.time;
            finish (end, track);
        }
        open_ = true; start_ = e.time; root_ = r; quality_ = q; openPcs_ = pcs; pendingEnd_ = -1.0;
    }
    bool isOpen() const { return open_; }
    double openStart() const { return start_; }

private:
    void finish (double end, ChordTrack& track)
    {
        if (open_ && end - start_ >= minLength) track.set (start_, end, root_, quality_);
        open_ = false;
    }
    bool open_ = false;
    double start_ = 0.0, pendingEnd_ = -1.0;
    int root_ = 0, quality_ = 0;
    uint16_t openPcs_ = 0;
};

// Immutable copy of a chord track for the audio thread.
struct ChordTable
{
    std::vector<double> starts, ends;
    std::vector<uint16_t> masks;
    explicit ChordTable (const ChordTrack& t)
    {
        for (const Chord& c : t.chords()) { starts.push_back (c.start); ends.push_back (c.end); masks.push_back (c.mask()); }
    }
    // Chord-tone mask at t, 0 = no chord. Lock-free, allocation-free.
    uint16_t maskAt (double t) const noexcept
    {
        size_t lo = 0, hi = starts.size();
        while (lo < hi) { const size_t mid = (lo + hi) / 2; if (starts[mid] <= t) lo = mid + 1; else hi = mid; }
        if (lo == 0) return 0;
        return t < ends[lo - 1] ? masks[lo - 1] : (uint16_t) 0;
    }
};

// Read-copy-update holder: the message thread publishes immutable T's, the audio thread reads with
// a reader count (same scheme as OverrideStore). Retired objects are freed by collect() once no
// read is in flight.
template <typename T>
class RcuStore
{
public:
    RcuStore() = default;
    RcuStore (const RcuStore&) = delete;
    RcuStore& operator= (const RcuStore&) = delete;
    ~RcuStore() { delete current_.exchange (nullptr); }

    template <typename Fn>
    auto read (Fn&& fn) const noexcept
    {
        readers_.fetch_add (1, std::memory_order_seq_cst);
        const T* t = current_.load (std::memory_order_seq_cst);
        auto r = fn (t);
        readers_.fetch_sub (1, std::memory_order_seq_cst);
        return r;
    }
    void publish (std::unique_ptr<T> t)
    {
        const T* old = current_.exchange (t.release(), std::memory_order_seq_cst);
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

private:
    std::atomic<const T*> current_ { nullptr };
    mutable std::atomic<int> readers_ { 0 };
    std::vector<std::unique_ptr<const T>> garbage_;
};

} // namespace polytune::notes
