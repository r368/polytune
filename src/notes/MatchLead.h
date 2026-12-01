#pragma once
// =====================================================================================
//  MATCH TO LEAD (Phase 3, C6): moves a backing vocal's notes onto the lead vocal of another
//  (linked) PolyTune instance.
//
//  The lead is seen as LeadNote snapshots (built by the lead instance from its own session with
//  leadNotesFromSession(): what each note SOUNDS like after its edits / auto-tune). For every
//  selected backing note the lead note overlapping it the most (at least 25% of the shorter one)
//  is its partner, and, by MatchOptions:
//   * pitch   : the centre goes to the lead's sounding centre plus the harmony interval:
//               Unison, Keep (the interval the two were SUNG at, counted in scale steps, so a sung
//               third stays a diatonic third of the lead's corrected note) or a fixed diatonic interval
//               (3rd, 4th, 5th, 6th, octave, above or below) in the key / scale (mask).
//   * drift   : the backing note's slow pitch line follows the lead's (drawn curve = target + the
//               lead's drift around its centre, over both notes' stable parts).
//   * vibrato : with drift, the lead's whole shape (drift + vibrato) is copied; alone, the backing
//               vibrato is rescaled to the lead's depth and rate (or a synthetic one is added).
//  TIMING: matchTimingToLead() moves / stretches the notes onto the lead's (D1 timing edits).
//  JUCE-free (unit tested in tests/multi).
// =====================================================================================
#include "NoteSession.h"
#include "OverrideTable.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <vector>

namespace polytune::notes {

struct LeadNote
{
    uint32_t id = 0;
    int voice = 0;
    double start = 0.0, end = 0.0, stableStart = 0.0, stableEnd = 0.0;
    double outStart = 0.0, outEnd = 0.0;   // where the note is HEARD (D1 timing edits; = start / end if none)
    float centre = 0.0f;               // sounding centre (MIDI) after edits / auto-tune
    float sungCentre = 0.0f;           // the centre as sung (for Keep interval)
    float vibDepthCents = 0.0f, vibRateHz = 0.0f;   // sounding vibrato
    double gridT0 = 0.0;               // shape / slow grid: point k at gridT0 + k * kDriftStep
    std::vector<float> shape;          // sounding pitch - centre (drift + vibrato)
    std::vector<float> slow;           // sounding drift - centre (vibrato removed)
    bool muted = false;

    static float gridAt (const std::vector<float>& g, double t0, double t)
    {
        if (g.empty()) return 0.0f;
        const double x = (t - t0) / kDriftStep;
        if (x <= 0.0) return g.front();
        if (x >= (double) (g.size() - 1)) return g.back();
        const size_t k = (size_t) x;
        const float f = (float) (x - (double) k);
        return g[k] + f * (g[k + 1] - g[k]);
    }
    float shapeAt (double t) const { return gridAt (shape, gridT0, t); }
    float slowAt (double t) const { return gridAt (slow, gridT0, t); }
};

// Sung pitch of a note's curve at t (linear interpolation, held at the ends).
inline float curvePitchAt (const Note& n, double t)
{
    const auto& c = n.curve;
    if (c.empty()) return n.originalCentre;
    if (t <= c.front().time) return c.front().midi;
    if (t >= c.back().time) return c.back().midi;
    auto it = std::lower_bound (c.begin(), c.end(), t, [] (const PitchPoint& p, double x) { return p.time < x; });
    const PitchPoint& b = *it;
    const PitchPoint& a = *(it - 1);
    const double span = b.time - a.time;
    return span > 0.0 ? a.midi + (b.midi - a.midi) * (float) ((t - a.time) / span) : b.midi;
}

// Snapshots of a session's notes as a lead (or as faded blobs in other instances' editors).
// autoTarget(centre) = what the auto-tune makes of an Auto note (the instance's snap to scale).
inline std::vector<LeadNote> leadNotesFromSession (const NoteSession& s, const std::function<float (float)>& autoTarget)
{
    std::vector<LeadNote> out;
    out.reserve (s.notes().size());
    for (const Note& n : s.notes())
    {
        if (! (n.end > n.start)) continue;
        LeadNote l;
        l.id = n.id; l.voice = n.voice;
        l.start = n.start; l.end = n.end; l.stableStart = n.stableStart; l.stableEnd = n.stableEnd;
        l.outStart = n.outStart(); l.outEnd = n.outEnd();
        l.muted = n.fx.muted;
        float centre = n.originalCentre;
        if (n.state == NoteState::Manual) centre = n.editedPitch;
        else if (n.state == NoteState::Auto && autoTarget) { const float t = autoTarget (n.originalCentre); if (std::isfinite (t)) centre = t; }
        l.centre = centre;
        l.sungCentre = n.originalCentre;
        const bool manual = n.state == NoteState::Manual;
        l.vibDepthCents = n.vibratoDepthCents * (manual ? n.modScale : 1.0f);
        l.vibRateHz = n.vibratoRateHz * (manual ? n.fx.vibRateScale : 1.0f);
        if (manual && n.fx.addVibCents > l.vibDepthCents) { l.vibDepthCents = n.fx.addVibCents; l.vibRateHz = n.fx.addVibRateHz; }
        l.gridT0 = n.start;
        const size_t cnt = (size_t) std::max (2.0, std::floor ((n.end - n.start) / kDriftStep) + 1.0);
        l.shape.resize (cnt); l.slow.resize (cnt);
        for (size_t k = 0; k < cnt; ++k)
        {
            const double t = n.start + (double) k * kDriftStep;
            const float sung = curvePitchAt (n, t);
            float sound = sung;
            if (manual) sound = n.mapPitch (t, sung);
            else if (n.state == NoteState::Auto) sound = centre + (sung - n.originalCentre);
            l.shape[k] = sound - centre;
            l.slow[k] = (manual ? n.driftScale : 1.0f) * n.slowAt (t) + (manual && n.fx.tilt != 0.0f ? n.fx.tilt * (float) (t - n.fx.tiltAnchor) : 0.0f);
        }
        out.push_back (std::move (l));
    }
    return out;
}

// ---- scale helpers (mask = allowed pitch classes; an empty mask counts as chromatic) -------------
inline bool maskHas (const std::array<bool, 12>& m, int p) { return m[(size_t) (((p % 12) + 12) % 12)]; }
inline bool maskEmpty (const std::array<bool, 12>& m) { for (bool b : m) if (b) return false; return true; }
inline int nearestInMask (float midi, const std::array<bool, 12>& m)
{
    const int base = (int) std::lround (midi);
    if (maskEmpty (m)) return base;
    int best = base; float bestD = 1.0e9f;
    for (int d = -6; d <= 6; ++d)
    {
        const int c = base + d;
        if (! maskHas (m, c)) continue;
        const float dist = std::abs ((float) c - midi);
        if (dist < bestD) { bestD = dist; best = c; }
    }
    return best;
}
// The scale note `steps` scale steps from p (p itself should be in the scale).
inline int stepInMask (int p, int steps, const std::array<bool, 12>& m)
{
    if (maskEmpty (m)) return p + steps;
    int q = p;
    const int dir = steps > 0 ? 1 : -1;
    for (int k = 0; k != steps; k += dir)
    {
        q += dir;
        int guard = 0;
        while (! maskHas (m, q) && ++guard < 12) q += dir;
    }
    return q;
}
// Signed number of scale steps from a to b (both in the scale).
inline int stepsBetween (int a, int b, const std::array<bool, 12>& m)
{
    if (maskEmpty (m)) return b - a;
    int n = 0;
    if (b > a) { for (int q = a + 1; q <= b; ++q) if (maskHas (m, q)) ++n; }
    else       { for (int q = b + 1; q <= a; ++q) if (maskHas (m, q)) --n; }
    return n;
}

struct MatchOptions
{
    // Interval: index into matchIntervalNames(): 0 Unison, 1 Keep, then fixed diatonic intervals.
    int interval = 0;
    bool pitch = true, drift = true, vibrato = true;
    bool timing = false;               // also match the timing (matchTimingToLead, D1 timing edits)
    double minOverlap = 0.25;          // of the shorter note
};

inline const std::vector<const char*>& matchIntervalNames()
{
    static const std::vector<const char*> n { "Unison", "Keep interval", "3rd above", "3rd below", "4th above", "4th below",
                                              "5th above", "5th below", "6th above", "6th below", "Octave above", "Octave below" };
    return n;
}
// scale steps of a fixed interval (index >= 2)
inline int matchIntervalSteps (int interval, int scaleSize)
{
    static const int s[] { 0, 0, 2, -2, 3, -3, 4, -4, 5, -5, 7, -7 };
    if (interval < 0 || interval >= (int) (sizeof (s) / sizeof (s[0]))) return 0;
    if (interval >= 10) return (interval == 10 ? 1 : -1) * scaleSize;   // an octave = all the scale's notes
    return s[interval];
}

// The lead partner of a note: the lead note overlapping [start, end) the most (nullptr if none
// overlaps at least minOverlap of the shorter one).
inline const LeadNote* leadPartner (const std::vector<LeadNote>& lead, double start, double end, double minOverlap)
{
    const LeadNote* best = nullptr; double bestOv = 0.0;
    for (const auto& l : lead)
    {
        if (l.muted) continue;
        const double ov = std::min (l.end, end) - std::max (l.start, start);
        if (ov <= 0.0) continue;
        const double shorter = std::min (l.end - l.start, end - start);
        if (ov < minOverlap * shorter) continue;
        if (ov > bestOv) { bestOv = ov; best = &l; }
    }
    return best;
}

// The pitch centre a backing note gets: lead centre + interval. Keep interval: the interval between
// what was SUNG (ownSung vs leadSung, both on their nearest scale notes, counted in scale steps).
inline float matchTargetPitch (float leadCentre, float leadSung, float ownSung, int interval, const std::array<bool, 12>& mask)
{
    if (interval == 0) return leadCentre;
    const int ls = nearestInMask (leadCentre, mask);
    const float detune = leadCentre - (float) ls;
    int scaleSize = 0;
    for (bool b : mask) if (b) ++scaleSize;
    if (scaleSize == 0) scaleSize = 12;
    int steps;
    if (interval == 1) steps = stepsBetween (nearestInMask (leadSung, mask), nearestInMask (ownSung, mask), mask);
    else steps = matchIntervalSteps (interval, scaleSize);
    return (float) stepInMask (ls, steps, mask) + detune;
}

struct MatchReport
{
    int matched = 0;        // notes that found a lead partner and were changed
    int unmatched = 0;      // notes without a partner (left alone)
};

// MATCH TO LEAD on the given notes of s (all if ids is empty). autoTarget = this instance's
// auto-tune target for an Auto note (what it sounds like when PITCH is off).
inline MatchReport matchToLead (NoteSession& s, const std::vector<uint32_t>& ids, const std::vector<LeadNote>& lead,
                                const MatchOptions& opt, const std::array<bool, 12>& mask,
                                const std::function<float (float)>& autoTarget = {})
{
    MatchReport rep;
    std::vector<uint32_t> all;
    if (ids.empty()) for (const Note& n : s.notes()) all.push_back (n.id);
    for (uint32_t id : ids.empty() ? all : ids)
    {
        const Note* np = s.findNote (id);
        if (np == nullptr || np->state == NoteState::Bypass) continue;
        const LeadNote* l = leadPartner (lead, np->start, np->end, opt.minOverlap);
        if (l == nullptr) { ++rep.unmatched; continue; }
        const Note n = *np;   // copy: the edits below may reallocate
        float own = n.originalCentre;   // what the note sounds like now (kept when PITCH is off)
        if (n.state == NoteState::Manual) own = n.editedPitch;
        else if (n.state == NoteState::Auto && autoTarget) { const float t = autoTarget (n.originalCentre); if (std::isfinite (t)) own = t; }
        const float target = opt.pitch ? matchTargetPitch (l->centre, l->sungCentre, n.originalCentre, opt.interval, mask) : own;
        s.setEditedPitch (id, target);

        const double a = std::max (n.stableEnd > n.stableStart ? n.stableStart : n.start, l->stableEnd > l->stableStart ? l->stableStart : l->start);
        const double b = std::min (n.stableEnd > n.stableStart ? n.stableEnd : n.end, l->stableEnd > l->stableStart ? l->stableEnd : l->end);
        s.clearDrawn (id);
        if (opt.drift && b - a >= 0.08)
        {
            // drawn line = target + the lead's drift (and vibrato), on the absolute 10 ms grid
            const long k0 = (long) std::ceil (a / kDriftStep), k1 = (long) std::floor (b / kDriftStep);
            double pt = (double) k0 * kDriftStep;
            float pm = target + (opt.vibrato ? l->shapeAt (pt) : l->slowAt (pt));
            for (long k = k0 + 1; k <= k1; ++k)
            {
                const double t = (double) k * kDriftStep;
                const float m = target + (opt.vibrato ? l->shapeAt (t) : l->slowAt (t));
                s.drawPitch (id, pt, pm, t, m);
                pt = t; pm = m;
            }
            // without vibrato matching the drawn line has none: keep the backing note's own as a synthetic one
            if (! opt.vibrato) s.setVibrato (id, 1.0f, n.vibratoDepthCents > 3.0f ? n.vibratoDepthCents : 0.0f, n.vibratoRateHz > 0.5f ? n.vibratoRateHz : 5.5f);
            else s.setVibrato (id, 1.0f, 0.0f, n.fx.addVibRateHz);
        }
        else if (opt.vibrato)
        {
            // the backing note's own vibrato, at the lead's depth and rate
            const bool ownVib = n.vibratoDepthCents > 5.0f && n.vibratoRateHz > 0.5f;
            const bool leadVib = l->vibDepthCents > 5.0f && l->vibRateHz > 0.5f;
            if (! leadVib) { s.setModulation (id, 0.0f); s.setVibrato (id, 1.0f, 0.0f, n.fx.addVibRateHz); }
            else if (ownVib)
            {
                s.setModulation (id, std::min (2.0f, l->vibDepthCents / n.vibratoDepthCents));
                s.setVibrato (id, std::clamp (l->vibRateHz / n.vibratoRateHz, 0.25f, 4.0f), 0.0f, n.fx.addVibRateHz);
            }
            else s.setVibrato (id, 1.0f, std::min (200.0f, l->vibDepthCents), std::clamp (l->vibRateHz, 0.5f, 12.0f));
        }
        ++rep.matched;
    }
    return rep;
}

// TIMING (D1): each matched backing note is heard where its lead partner is heard - its start and end
// go onto the partner's (timing edits: NoteSession::setTiming, played time-stretched from the stored
// audio). Partners are found over the HEARD times of both (out time, including earlier timing edits of
// either), as for the pitch match (at least minOverlap of the shorter note). Notes are handled in time
// order; setTiming's limits apply (0.25x - 4x the length, attached / detached neighbours), so a note
// the lead would move past its neighbour stays as close as allowed. Returns the notes changed.
inline int matchTimingToLead (NoteSession& s, const std::vector<uint32_t>& ids, const std::vector<LeadNote>& lead, double minOverlap = 0.25)
{
    std::vector<std::pair<double, uint32_t>> order;
    if (ids.empty()) { for (const Note& n : s.notes()) order.push_back ({ n.outStart(), n.id }); }
    else for (uint32_t id : ids) if (const Note* n = s.findNote (id)) order.push_back ({ n->outStart(), id });
    std::sort (order.begin(), order.end());
    int changed = 0;
    for (const auto& o : order)
    {
        const Note* n = s.findNote (o.second);
        if (n == nullptr || n->state == NoteState::Bypass) continue;
        const LeadNote* best = nullptr; double bestOv = 0.0;
        const double a = n->outStart(), b = n->outEnd();
        for (const auto& l : lead)
        {
            if (l.muted) continue;
            const double ov = std::min (l.outEnd, b) - std::max (l.outStart, a);
            if (ov <= 0.0 || ov < minOverlap * std::min (l.outEnd - l.outStart, b - a)) continue;
            if (ov > bestOv) { bestOv = ov; best = &l; }
        }
        if (best == nullptr) continue;
        if (std::abs (best->outStart - a) < 1.0e-4 && std::abs (best->outEnd - b) < 1.0e-4) continue;
        if (s.setTiming (o.second, best->outStart, best->outEnd)) ++changed;
    }
    return changed;
}
constexpr bool kTimingMatchAvailable = true;

} // namespace polytune::notes
