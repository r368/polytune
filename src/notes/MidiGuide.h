#pragma once
// =====================================================================================
//  MidiGuide (Phase 3, C5): a melody from a MIDI file used as the target notes.
//
//  The guide is a list of notes on the song timeline (seconds). SNAP TO GUIDE moves each detected
//  note's pitch centre onto the guide note sounding at its time (the guide note that overlaps the
//  note's stable part the most; if several overlap equally, the one nearest in pitch). With
//  anyOctave the guide's note name is used in the octave nearest the sung pitch (a guide written an
//  octave above the singer still works). Notes without a guide note are left alone; vibrato and
//  drift are kept (only editedPitch changes, as SNAP TO SCALE does).
//  JUCE-free core (unit tested in tests/multi); the file reader is MidiGuideFile.h.
// =====================================================================================
#include "NoteSession.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <string>
#include <vector>

namespace polytune::notes {

struct GuideNote
{
    double start = 0.0, end = 0.0;   // seconds on the song timeline
    int pitch = 60;                  // MIDI note
    int channel = 1;                 // 1..16
};

class MidiGuide
{
public:
    const std::vector<GuideNote>& notes() const { return notes_; }
    bool empty() const { return notes_.empty(); }
    uint64_t revision() const { return revision_; }
    void clear() { notes_.clear(); ++revision_; }
    void setNotes (std::vector<GuideNote> v)
    {
        v.erase (std::remove_if (v.begin(), v.end(), [] (const GuideNote& g) { return ! (g.end > g.start) || g.pitch < 0 || g.pitch > 127; }), v.end());
        std::sort (v.begin(), v.end(), [] (const GuideNote& a, const GuideNote& b) { return a.start < b.start || (a.start == b.start && a.pitch < b.pitch); });
        notes_ = std::move (v);
        ++revision_;
    }
    bool extent (double& t0, double& t1) const
    {
        if (notes_.empty()) return false;
        t0 = 1.0e12; t1 = -1.0e12;
        for (const auto& g : notes_) { t0 = std::min (t0, g.start); t1 = std::max (t1, g.end); }
        return true;
    }

    // The guide pitch for a note sung over [t0, t1) around `sung` (MIDI); NaN if no guide note
    // overlaps it. Overlap is measured over [t0, t1) (pass the note's stable part).
    float targetFor (double t0, double t1, float sung, bool anyOctave) const
    {
        const GuideNote* best = nullptr;
        double bestOv = 0.0; float bestD = 1.0e9f;
        for (const auto& g : notes_)
        {
            if (g.start >= t1) break;
            const double ov = std::min (g.end, t1) - std::max (g.start, t0);
            if (ov <= 0.0) continue;
            const float d = std::abs (octaveFit ((float) g.pitch, sung, anyOctave) - sung);
            if (ov > bestOv + 1.0e-6 || (std::abs (ov - bestOv) <= 1.0e-6 && d < bestD)) { best = &g; bestOv = ov; bestD = d; }
        }
        if (best == nullptr) return std::numeric_limits<float>::quiet_NaN();
        return octaveFit ((float) best->pitch, sung, anyOctave);
    }

    // SNAP TO GUIDE on the given notes (all notes if ids is empty). Returns the number changed.
    // Bypass notes are skipped. The overlap uses the note's stable part (its whole span if it has
    // none, or if no guide note overlaps the stable part).
    int applyTo (NoteSession& s, const std::vector<uint32_t>& ids, bool anyOctave) const
    {
        int changed = 0;
        std::vector<uint32_t> all;
        if (ids.empty()) for (const Note& n : s.notes()) all.push_back (n.id);
        for (uint32_t id : ids.empty() ? all : ids)
        {
            const Note* n = s.findNote (id);
            if (n == nullptr || n->state == NoteState::Bypass) continue;
            const double a = n->stableEnd > n->stableStart ? n->stableStart : n->start;
            const double b = n->stableEnd > n->stableStart ? n->stableEnd : n->end;
            float t = targetFor (a, b, n->originalCentre, anyOctave);
            if (! std::isfinite (t)) t = targetFor (n->start, n->end, n->originalCentre, anyOctave);
            if (! std::isfinite (t)) continue;
            if (s.setEditedPitch (id, t)) ++changed;
        }
        return changed;
    }

    // "start end pitch channel;" per note.
    std::string serialize() const
    {
        std::string s;
        char buf[96];
        for (const auto& g : notes_) { std::snprintf (buf, sizeof (buf), "%.6f %.6f %d %d;", g.start, g.end, g.pitch, g.channel); s += buf; }
        return s;
    }
    bool deserialize (const std::string& s)
    {
        std::vector<GuideNote> v;
        size_t pos = 0;
        while (pos < s.size())
        {
            const size_t semi = s.find (';', pos);
            if (semi == std::string::npos) break;
            GuideNote g;
            if (std::sscanf (s.substr (pos, semi - pos).c_str(), "%lf %lf %d %d", &g.start, &g.end, &g.pitch, &g.channel) != 4) return false;
            v.push_back (g);
            pos = semi + 1;
        }
        setNotes (std::move (v));
        return true;
    }

    // pitch moved by whole octaves to the octave nearest `sung` (anyOctave), else unchanged
    static float octaveFit (float pitch, float sung, bool anyOctave)
    {
        if (! anyOctave || ! std::isfinite (sung)) return pitch;
        const float k = std::round ((sung - pitch) / 12.0f);
        return pitch + 12.0f * k;
    }

private:
    std::vector<GuideNote> notes_;
    uint64_t revision_ = 0;
};

} // namespace polytune::notes
