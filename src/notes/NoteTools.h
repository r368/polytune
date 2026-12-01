#pragma once
// =====================================================================================
//  NoteTools: JUCE-free helpers of the note editor (MESSAGE THREAD ONLY)
//   - off-pitch report (E4): the notes furthest from their scale note
//   - phrase grouping (F2): notes joined into phrases at gaps
//   - vocal to MIDI (F1): MIDI notes (+ pitch bend) from the session, written as a Standard MIDI File
// =====================================================================================
#include "NoteSession.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace polytune::notes {

// ---- off-pitch report ----------------------------------------------------------------------
struct OffPitch
{
    uint32_t id = 0;
    float cents = 0.0f;   // signed: how far the note's centre sits from its target (+ = sharp)
};

// The centre a note is heard at before auto-tune: the edited pitch for Manual notes, the sung
// centre otherwise; the target is snap(centre) (nearest semitone without snap).
inline float soundingCentre (const Note& n) { return n.state == NoteState::Manual ? n.editedPitch : n.originalCentre; }

inline float offPitchCents (const Note& n, const std::function<float (float)>& snap)
{
    const float p = soundingCentre (n);
    const float t = snap ? snap (p) : std::round (p);
    return std::isfinite (t) ? 100.0f * (p - t) : 0.0f;
}

// All notes (or `ids` if not empty) sorted by |cents| (largest first, ties: earlier first),
// at most maxCount (0 = all).
inline std::vector<OffPitch> offPitchNotes (const NoteSession& s, const std::function<float (float)>& snap,
                                            size_t maxCount = 0, const std::vector<uint32_t>& ids = {})
{
    std::vector<std::pair<OffPitch, double>> v;
    for (const Note& n : s.notes())
    {
        if (! ids.empty() && std::find (ids.begin(), ids.end(), n.id) == ids.end()) continue;
        v.push_back ({ { n.id, offPitchCents (n, snap) }, n.start });
    }
    std::stable_sort (v.begin(), v.end(), [] (const auto& a, const auto& b) {
        const float x = std::fabs (a.first.cents), y = std::fabs (b.first.cents);
        return x > y || (! (x < y) && a.second < b.second);
    });
    std::vector<OffPitch> out;
    for (const auto& e : v) { if (maxCount > 0 && out.size() >= maxCount) break; out.push_back (e.first); }
    return out;
}

// ---- phrases -------------------------------------------------------------------------------
struct Phrase
{
    double start = 0.0, end = 0.0;
    std::vector<uint32_t> ids;   // time order
};

// Groups the notes (all, or `ids`) into phrases: a new phrase starts where a note begins more than
// gapSec after the end of everything before it.
inline std::vector<Phrase> groupPhrases (const NoteSession& s, const std::vector<uint32_t>& ids, double gapSec)
{
    std::vector<const Note*> ns;
    for (const Note& n : s.notes())
        if (ids.empty() || std::find (ids.begin(), ids.end(), n.id) != ids.end()) ns.push_back (&n);
    std::sort (ns.begin(), ns.end(), [] (const Note* a, const Note* b) { return a->start < b->start || (a->start == b->start && a->id < b->id); });
    std::vector<Phrase> out;
    for (const Note* n : ns)
    {
        if (out.empty() || n->start > out.back().end + gapSec) out.push_back ({ n->start, n->end, {} });
        out.back().end = std::max (out.back().end, n->end);
        out.back().ids.push_back (n->id);
    }
    return out;
}

// ---- vocal to MIDI -----------------------------------------------------------------------------
struct MidiNote
{
    double start = 0.0, end = 0.0;  // seconds (song timeline)
    int pitch = 60;                 // MIDI note
    int velocity = 100;             // 1..127
    int channel = 0;                // 0..15
    std::vector<std::pair<double, float>> bend;   // (time, semitones from pitch), time order
};

struct MidiExportOptions
{
    double bpm = 120.0;             // tempo written into the file (constant)
    int ppq = 960;                  // ticks per quarter note
    bool pitchBend = true;          // write pitch bend from the pitch curve
    int bendRange = 2;              // semitones (set with RPN 0 on every used channel)
    double bendInterval = 0.02;     // s between pitch bend messages
    double timeOffset = 0.0;        // seconds subtracted from all times (0 = file starts at song 0:00)
};

// MIDI notes of the session (all, or `ids`): pitch = the note as it will sound (Manual: edited
// pitch, Bypass: the sung centre, Auto: snap(sung centre), i.e. the auto-tune target), rounded.
// Velocity from the note's loudness and gain (-42 dB -> 1 .. 0 dB -> 127). Muted notes are left
// out. Each voice lane gets its own channel (lanes 0.. -> channels 1.., skipping 10, the drums).
// Pitch bend: the pitch as it will sound (Manual: Note::mapPitch, Bypass: sung, Auto: target +
// the sung deviation from the centre) minus the note's MIDI pitch, every bendInterval seconds.
inline std::vector<MidiNote> midiNotesFromSession (const NoteSession& s, const std::vector<uint32_t>& ids,
                                                   const std::function<float (float)>& snap, const MidiExportOptions& opt)
{
    std::vector<MidiNote> out;
    for (const Note& n : s.notes())
    {
        if (! ids.empty() && std::find (ids.begin(), ids.end(), n.id) == ids.end()) continue;
        if (n.fx.muted || ! (n.end > n.start)) continue;
        MidiNote m;
        m.start = n.start; m.end = n.end;
        float centre = n.originalCentre;
        if (n.state == NoteState::Manual) centre = n.editedPitch;
        else if (n.state == NoteState::Auto && snap) { const float t = snap (n.originalCentre); if (std::isfinite (t)) centre = t; }
        m.pitch = std::clamp ((int) std::lround (centre), 0, 127);
        const float db = NoteSession::noteLoudnessDb (n);
        const float l = (db > -200.0f ? db : -20.0f) + n.fx.gainDb;
        m.velocity = std::clamp ((int) std::lround (127.0f * (l + 42.0f) / 42.0f), 1, 127);
        const int lane = n.voice < 0 ? 0 : n.voice % 15;
        m.channel = lane >= 9 ? lane + 1 : lane;
        if (opt.pitchBend && ! n.curve.empty())
        {
            double next = n.start;
            for (const PitchPoint& p : n.curve)
            {
                if (p.time < next) continue;
                float sound = p.midi;
                if (n.state == NoteState::Manual) sound = n.mapPitch (p.time, p.midi);
                else if (n.state == NoteState::Auto) sound = centre + (p.midi - n.originalCentre);
                m.bend.push_back ({ p.time, sound - (float) m.pitch });
                next = p.time + opt.bendInterval;
            }
        }
        out.push_back (std::move (m));
    }
    std::sort (out.begin(), out.end(), [] (const MidiNote& a, const MidiNote& b) { return a.start < b.start || (a.start == b.start && a.pitch < b.pitch); });
    return out;
}

// 14-bit pitch bend value for a bend in semitones (centre 8192).
inline int pitchBendValue (float semis, int range)
{
    const double v = 8192.0 + (double) semis / (double) (range > 0 ? range : 2) * 8192.0;
    return (int) std::clamp ((long) std::lround (v), 0L, 16383L);
}

// A Standard MIDI File (format 0, one track): tempo, 4/4, pitch-bend range (RPN 0) on the used
// channels when bends are written, then the notes. At equal ticks: note-offs, then bends, then
// note-ons. The bend is set just before each note-on and reset to centre after its note-off.
inline std::string writeMidiFile (const std::vector<MidiNote>& notes, const MidiExportOptions& opt)
{
    struct Ev { long tick; int order; std::vector<uint8_t> bytes; };
    std::vector<Ev> ev;
    const double ticksPerSec = opt.bpm / 60.0 * (double) opt.ppq;
    auto tickOf = [&] (double t) { const double x = (t - opt.timeOffset) * ticksPerSec; return x <= 0.0 ? 0L : (long) std::llround (x); };
    auto bendBytes = [&] (int ch, float semis) {
        const int v = pitchBendValue (semis, opt.bendRange);
        return std::vector<uint8_t> { (uint8_t) (0xE0 | ch), (uint8_t) (v & 0x7f), (uint8_t) ((v >> 7) & 0x7f) };
    };
    bool chanUsed[16] {};
    for (const MidiNote& n : notes)
    {
        const int ch = std::clamp (n.channel, 0, 15);
        chanUsed[ch] = true;
        long on = tickOf (n.start), off = tickOf (n.end);
        if (off <= on) off = on + 1;
        const bool bends = opt.pitchBend && ! n.bend.empty();
        if (bends)
        {
            ev.push_back ({ on, 1, bendBytes (ch, n.bend.front().second) });
            for (size_t k = 1; k < n.bend.size(); ++k)
            {
                const long tk = tickOf (n.bend[k].first);
                if (tk > on && tk < off) ev.push_back ({ tk, 1, bendBytes (ch, n.bend[k].second) });
            }
            ev.push_back ({ off, 1, bendBytes (ch, 0.0f) });
        }
        ev.push_back ({ on, 2, { (uint8_t) (0x90 | ch), (uint8_t) n.pitch, (uint8_t) std::clamp (n.velocity, 1, 127) } });
        ev.push_back ({ off, 0, { (uint8_t) (0x80 | ch), (uint8_t) n.pitch, 64 } });
    }
    // note-offs before bends before note-ons; the reset bend of a note (order 1 at its off tick) comes
    // after its note-off (order 0) and before a following note's bend / note-on.
    std::stable_sort (ev.begin(), ev.end(), [] (const Ev& a, const Ev& b) { return a.tick < b.tick || (a.tick == b.tick && a.order < b.order); });

    std::string trk;
    auto u8 = [&] (int v) { trk.push_back ((char) (uint8_t) v); };
    auto vlq = [&] (unsigned long v) {
        uint8_t buf[5]; int n = 0;
        buf[n++] = (uint8_t) (v & 0x7f);
        while ((v >>= 7) > 0) buf[n++] = (uint8_t) (0x80 | (v & 0x7f));
        while (n > 0) u8 (buf[--n]);
    };
    // tempo + time signature
    const long uspq = std::lround (60.0e6 / (opt.bpm > 1.0 ? opt.bpm : 120.0));
    vlq (0); u8 (0xFF); u8 (0x51); u8 (3); u8 ((int) ((uspq >> 16) & 0xff)); u8 ((int) ((uspq >> 8) & 0xff)); u8 ((int) (uspq & 0xff));
    vlq (0); u8 (0xFF); u8 (0x58); u8 (4); u8 (4); u8 (2); u8 (24); u8 (8);
    if (opt.pitchBend)
        for (int ch = 0; ch < 16; ++ch)
        {
            if (! chanUsed[ch]) continue;
            const int msgs[6][2] = { { 101, 0 }, { 100, 0 }, { 6, std::clamp (opt.bendRange, 1, 24) }, { 38, 0 }, { 101, 127 }, { 100, 127 } };
            for (const auto& m : msgs) { vlq (0); u8 (0xB0 | ch); u8 (m[0]); u8 (m[1]); }
        }
    long last = 0;
    for (const Ev& e : ev)
    {
        vlq ((unsigned long) (e.tick - last));
        last = e.tick;
        for (uint8_t b : e.bytes) u8 (b);
    }
    vlq (0); u8 (0xFF); u8 (0x2F); u8 (0);

    std::string f;
    auto be32 = [&] (uint32_t v) { for (int i = 3; i >= 0; --i) f.push_back ((char) (uint8_t) (v >> (8 * i))); };
    auto be16 = [&] (int v) { f.push_back ((char) (uint8_t) (v >> 8)); f.push_back ((char) (uint8_t) v); };
    f += "MThd"; be32 (6); be16 (0); be16 (1); be16 (std::clamp (opt.ppq, 24, 32767));
    f += "MTrk"; be32 ((uint32_t) trk.size());
    f += trk;
    return f;
}

} // namespace polytune::notes
