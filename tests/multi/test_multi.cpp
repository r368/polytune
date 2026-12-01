// Phase 3 multi-track unit tests (JUCE-free): chord track (C8), MIDI guide snapping (C5),
// MATCH TO LEAD (C6).
#include "../../src/notes/ChordTrack.h"
#include "../../src/notes/MidiGuide.h"
#include "../../src/notes/MatchLead.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <cstdio>
#include <vector>

using namespace polytune::notes;

static int gFail = 0, gPass = 0;
#define CHECK(cond, ...) do { if (cond) ++gPass; else { ++gFail; std::printf ("  FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

namespace { constexpr double kPi = 3.14159265358979323846; }

// A session from sung notes: each note [t0, t1) at centre c with a sine vibrato (cents, Hz) and a
// linear drift (semitones from start to end), captured every 5 ms.
struct Sung { double t0, t1; float c; float vibCents = 0.0f, vibHz = 5.5f, drift = 0.0f; };
static void build (NoteSession& s, const std::vector<Sung>& notes)
{
    std::vector<CaptureFrame> f;
    double tA = 1.0e9, tB = -1.0e9;
    for (const auto& n : notes) { tA = std::min (tA, n.t0); tB = std::max (tB, n.t1); }
    for (double t = tA - 0.05; t < tB + 0.05; t += 0.005)
    {
        CaptureFrame fr; fr.time = t;
        for (const auto& n : notes)
            if (t >= n.t0 && t < n.t1)
            {
                const double u = (t - n.t0) / (n.t1 - n.t0);
                fr.midi[0] = n.c + 0.01f * n.vibCents * (float) std::sin (2.0 * kPi * n.vibHz * (t - n.t0)) + n.drift * (float) (u - 0.5);
                fr.amp[0] = 0.3f;
                fr.count = 1;
            }
        f.push_back (fr);
    }
    s.importMaterial (tA - 0.05, tB + 0.05, f, {});
}

static std::array<bool, 12> cMajor() { std::array<bool, 12> m {}; for (int p : { 0, 2, 4, 5, 7, 9, 11 }) m[(size_t) p] = true; return m; }

static void testChords()
{
    std::printf ("chord recognition / track\n");
    int r = -1, q = -1;
    auto pcs = [] (std::initializer_list<int> l) { uint16_t m = 0; for (int p : l) m = (uint16_t) (m | (1u << (p % 12))); return m; };
    auto name = [&] (uint16_t m, int bass) { int rr = 0, qq = 0; if (! recogniseChord (m, bass, rr, qq)) return std::string ("-"); Chord c; c.root = rr; c.quality = qq; return c.name(); };
    CHECK (name (pcs ({ 0, 4, 7 }), 0) == "C", "C major: %s", name (pcs ({ 0, 4, 7 }), 0).c_str());
    CHECK (name (pcs ({ 9, 0, 4 }), 9) == "Am", "%s", name (pcs ({ 9, 0, 4 }), 9).c_str());
    CHECK (name (pcs ({ 0, 4, 7, 9 }), 9) == "Am7", "bass A: %s", name (pcs ({ 0, 4, 7, 9 }), 9).c_str());
    CHECK (name (pcs ({ 0, 4, 7, 9 }), 0) == "C6", "bass C: %s", name (pcs ({ 0, 4, 7, 9 }), 0).c_str());
    CHECK (name (pcs ({ 7, 11, 2, 5 }), 7) == "G7", "%s", name (pcs ({ 7, 11, 2, 5 }), 7).c_str());
    CHECK (name (pcs ({ 0, 7 }), 0) == "C5", "%s", name (pcs ({ 0, 7 }), 0).c_str());
    CHECK (name (pcs ({ 11, 2, 5 }), 11) == "Bdim", "%s", name (pcs ({ 11, 2, 5 }), 11).c_str());
    CHECK (name (pcs ({ 2, 5, 9, 0 }), 2) == "Dm7", "%s", name (pcs ({ 2, 5, 9, 0 }), 2).c_str());
    CHECK (name (pcs ({ 0, 4, 7 }), 4) == "C", "first inversion is still C: %s", name (pcs ({ 0, 4, 7 }), 4).c_str());
    CHECK (! recogniseChord (pcs ({ 5 }), 5, r, q), "one note is no chord");
    CHECK (chordMask (9, 1) == pcs ({ 9, 0, 4 }), "Am mask");

    ChordTrack t;
    t.set (0.0, 2.0, 0, 0);     // C
    t.set (2.0, 4.0, 5, 0);     // F
    t.set (1.0, 3.0, 7, 2);     // G7 over the middle: trims both
    CHECK (t.chords().size() == 3 && t.chords()[0].end == 1.0 && t.chords()[1].name() == "G7" && t.chords()[2].start == 3.0, "set trims overlapping chords (%d)", (int) t.chords().size());
    CHECK (t.indexAt (0.5) == 0 && t.indexAt (1.5) == 1 && t.indexAt (3.5) == 2 && t.indexAt (4.5) == -1 && t.indexAt (-1.0) == -1, "indexAt");
    CHECK (t.chordOver (0.8, 2.5) != nullptr && t.chordOver (0.8, 2.5)->name() == "G7", "chordOver = most overlap");
    t.set (1.4, 1.6, 9, 1);     // Am inside G7: splits it
    CHECK (t.chords().size() == 5 && t.chords()[1].end == 1.4 && t.chords()[3].start == 1.6 && t.chords()[3].name() == "G7", "a chord inside another splits it");
    CHECK (t.setEnd (0, 0.5) && t.chords()[0].end == 0.5 && t.setEnd (0, 5.0) && t.chords()[0].end == 1.0, "setEnd: shorter, then longer stops at the next chord");
    const std::string ser = t.serialize();
    ChordTrack u;
    CHECK (u.deserialize (ser) && u.chords().size() == t.chords().size() && u.serialize() == ser, "serialize round trip: %s", ser.c_str());
    CHECK (! u.deserialize ("1 2 0 99;") , "bad quality refused");
    CHECK (t.remove (1) && t.chords().size() == 4, "remove");

    // chords from a polyphonic guide (with a short passing note that is dropped)
    std::vector<ChordTrack::PitchSpan> sp { { 0.0, 1.0, 48 }, { 0.0, 1.0, 52 }, { 0.0, 1.0, 55 }, { 0.5, 0.55, 62 },
                                            { 1.0, 2.0, 53 }, { 1.0, 2.0, 57 }, { 1.0, 2.0, 60 }, { 2.0, 3.0, 72 } };
    const auto cs = ChordTrack::chordsFromNotes (sp);
    CHECK (cs.size() == 2 && cs[0].name() == "C" && cs[1].name() == "F" && std::abs (cs[0].end - 1.0) < 1e-9 && std::abs (cs[1].end - 2.0) < 1e-9,
           "chords from notes: C then F (%d chords)", (int) cs.size());

    // recording from held MIDI notes
    ChordRecorder rec;
    ChordTrack rt;
    auto ev = [] (double time, std::initializer_list<int> held) { HeldEvent e; e.time = time; for (int n : held) e.held[n >> 6] |= uint64_t (1) << (n & 63); return e; };
    rec.feed (ev (0.0, { 60 }), rt);               // pressed note by note ...
    rec.feed (ev (0.01, { 60, 67 }), rt);
    rec.feed (ev (0.02, { 60, 64, 67 }), rt);      // ... C from 0.0
    rec.feed (ev (0.97, { 64, 67 }), rt);          // released note by note ...
    rec.feed (ev (0.98, {}), rt);                  // hands lifted ...
    rec.feed (ev (1.02, { 65, 69, 72 }), rt);      // ... 40 ms later the next chord: bridged
    rec.feed (ev (1.5, { 65, 69, 72, 74 }), rt);   // F + D = Dm7/F? -> a new chord
    rec.feed (ev (2.0, {}), rt);
    rec.feed (ev (2.6, { 67, 71, 74 }), rt);       // after a real gap
    HeldEvent st; st.time = 3.1; st.stop = true;
    rec.feed (st, rt);
    std::printf ("  recorded: %s\n", rt.serialize().c_str());
    CHECK (rt.chords().size() == 4 && rt.chords()[0].name() == "C" && std::abs (rt.chords()[0].end - 1.02) < 1e-9
           && rt.chords()[1].name() == "F" && std::abs (rt.chords()[1].end - 1.5) < 1e-9
           && std::abs (rt.chords()[2].end - 2.0) < 1e-9 && rt.chords()[3].name() == "G" && std::abs (rt.chords()[3].end - 3.1) < 1e-9,
           "CHORD REC: C (bridged release), F, F+D, gap, G until stop");

    ChordTable tab (rt);
    CHECK (tab.maskAt (0.5) == chordMask (0, 0) && tab.maskAt (2.3) == 0 && tab.maskAt (2.7) == chordMask (7, 0) && tab.maskAt (-1) == 0 && tab.maskAt (9) == 0, "ChordTable lookups");
    RcuStore<ChordTable> store;
    CHECK (store.read ([] (const ChordTable* p) { return p == nullptr; }), "empty store");
    store.publish (std::make_unique<ChordTable> (rt));
    store.publish (std::make_unique<ChordTable> (t));
    CHECK (store.read ([] (const ChordTable* p) { return p != nullptr && p->maskAt (0.5) == chordMask (0, 0); }), "RcuStore read after publish");
}

static void testGuide()
{
    std::printf ("MIDI guide\n");
    NoteSession s;
    build (s, { { 0.10, 0.60, 60.30f }, { 0.75, 1.25, 62.40f, 30.0f }, { 1.40, 1.90, 64.20f }, { 2.05, 2.55, 65.70f } });
    CHECK (s.notes().size() == 4, "4 sung notes (%d)", (int) s.notes().size());
    MidiGuide g;
    g.setNotes ({ { 0.10, 0.60, 60, 1 }, { 0.75, 1.25, 74, 1 }, { 1.40, 1.90, 64, 1 }, { 2.05, 2.55, 65, 1 } });
    // anyOctave: the guide's D5 becomes D4 for the D4 the singer sang
    const int n = g.applyTo (s, {}, true);
    const float want[] { 60.0f, 62.0f, 64.0f, 65.0f };
    int ok = 0;
    for (size_t i = 0; i < s.notes().size() && i < 4; ++i)
    {
        const Note& nt = s.notes()[i];
        std::printf ("  sung %.2f -> %.2f\n", nt.originalCentre, nt.editedPitch);
        if (nt.state == NoteState::Manual && std::abs (nt.editedPitch - want[i]) < 1e-4f) ++ok;
    }
    CHECK (n == 4 && ok == 4, "SNAP TO GUIDE: every note on the guide pitch sounding at its time (%d/%d)", ok, n);
    // vibrato kept: the second note's modulation is untouched
    CHECK (s.notes()[1].modScale == 1.0f && s.notes()[1].driftScale == 1.0f, "vibrato / drift kept");

    // exact octave, selection only
    NoteSession s2;
    build (s2, { { 0.10, 0.60, 60.30f }, { 0.75, 1.25, 62.40f } });
    const uint32_t second = s2.notes()[1].id;
    const int n2 = g.applyTo (s2, { second }, false);
    CHECK (n2 == 1 && s2.notes()[0].state == NoteState::Auto && std::abs (s2.notes()[1].editedPitch - 74.0f) < 1e-4f,
           "selection only, ANY OCTAVE off: the guide's exact note (%.2f)", s2.notes()[1].editedPitch);
    // the guide note with the most overlap wins: the last sung note is covered 0.25 s by F and 0.25 s by G -> stable part decides
    NoteSession s3;
    build (s3, { { 2.05, 2.75, 65.7f } });
    MidiGuide g3;
    g3.setNotes ({ { 2.00, 2.25, 65, 1 }, { 2.25, 2.80, 67, 1 } });
    g3.applyTo (s3, {}, true);
    CHECK (std::abs (s3.notes()[0].editedPitch - 67.0f) < 1e-4f, "largest overlap wins (%.2f)", s3.notes()[0].editedPitch);
    // no guide note: left alone
    MidiGuide g4;
    g4.setNotes ({ { 10.0, 11.0, 60, 1 } });
    NoteSession s4;
    build (s4, { { 0.1, 0.6, 61.0f } });
    CHECK (g4.applyTo (s4, {}, true) == 0 && s4.notes()[0].state == NoteState::Auto, "notes without a guide note are left alone");
    MidiGuide g5;
    CHECK (g5.deserialize (g.serialize()) && g5.notes().size() == 4 && g5.notes()[1].pitch == 74, "guide serialize round trip");
}

static void testMatch()
{
    std::printf ("MATCH TO LEAD\n");
    const auto mask = cMajor();
    auto snapC = [mask] (float m) { return (float) nearestInMask (m, mask); };
    // lead: E4 (a bit sharp, with vibrato and drift), G4, A4
    NoteSession lead;
    build (lead, { { 0.10, 1.10, 64.15f, 40.0f, 5.5f, 0.3f }, { 1.25, 2.00, 67.20f, 0.0f }, { 2.15, 2.90, 69.1f, 0.0f } });
    CHECK (lead.notes().size() == 3, "lead notes (%d)", (int) lead.notes().size());
    const auto L = leadNotesFromSession (lead, snapC);
    CHECK (L.size() == 3 && std::abs (L[0].centre - 64.0f) < 1e-4f && std::abs (L[1].centre - 67.0f) < 1e-4f, "lead snapshot: auto-tuned centres %.2f %.2f", L.size() > 1 ? L[0].centre : 0.0f, L.size() > 1 ? L[1].centre : 0.0f);
    CHECK (L[0].vibDepthCents > 25.0f && std::abs (L[0].vibRateHz - 5.5f) < 0.5f, "lead snapshot vibrato %.1f c %.2f Hz", L[0].vibDepthCents, L[0].vibRateHz);

    // backing: roughly a third below, out of tune, slightly different timing, no vibrato
    auto makeBacking = [] (NoteSession& b) { build (b, { { 0.14, 1.05, 60.4f, 0.0f }, { 1.28, 1.98, 63.7f, 0.0f }, { 2.20, 2.85, 65.2f, 0.0f }, { 3.20, 3.60, 62.0f } }); };

    {   // unison, pitch only
        NoteSession b; makeBacking (b);
        MatchOptions o; o.interval = 0; o.drift = false; o.vibrato = false;
        const auto rep = matchToLead (b, {}, L, o, mask, snapC);
        CHECK (rep.matched == 3 && rep.unmatched == 1, "3 matched, the note without a lead partner left alone (%d / %d)", rep.matched, rep.unmatched);
        CHECK (std::abs (b.notes()[0].editedPitch - 64.0f) < 1e-4f && std::abs (b.notes()[1].editedPitch - 67.0f) < 1e-4f && std::abs (b.notes()[2].editedPitch - 69.0f) < 1e-4f
               && b.notes()[3].state == NoteState::Auto, "unison: pitch centres = the lead's (%.2f %.2f %.2f)", b.notes()[0].editedPitch, b.notes()[1].editedPitch, b.notes()[2].editedPitch);
    }
    {   // diatonic third below: E->C, G->E, A->F
        NoteSession b; makeBacking (b);
        MatchOptions o; o.interval = 3; o.drift = false; o.vibrato = false;
        matchToLead (b, {}, L, o, mask, snapC);
        CHECK (std::abs (b.notes()[0].editedPitch - 60.0f) < 1e-4f && std::abs (b.notes()[1].editedPitch - 64.0f) < 1e-4f && std::abs (b.notes()[2].editedPitch - 65.0f) < 1e-4f,
               "3rd below in C major: C E F (%.2f %.2f %.2f)", b.notes()[0].editedPitch, b.notes()[1].editedPitch, b.notes()[2].editedPitch);
    }
    {   // keep interval: the lead moved (edited) up a step, the backing keeps its diatonic third
        NoteSession lead2;
        build (lead2, { { 0.10, 1.10, 64.15f, 40.0f, 5.5f, 0.3f }, { 1.25, 2.00, 67.20f } });
        lead2.setEditedPitch (lead2.notes()[0].id, 65.0f);   // E -> F
        lead2.setEditedPitch (lead2.notes()[1].id, 69.0f);   // G -> A
        const auto L2 = leadNotesFromSession (lead2, snapC);
        NoteSession b; makeBacking (b);
        MatchOptions o; o.interval = 1; o.drift = false; o.vibrato = false;
        matchToLead (b, {}, L2, o, mask, snapC);
        CHECK (std::abs (b.notes()[0].editedPitch - 62.0f) < 1e-4f && std::abs (b.notes()[1].editedPitch - 65.0f) < 1e-4f,
               "keep interval (sung a third below the lead): lead now F -> D, A -> F (%.2f %.2f)", b.notes()[0].editedPitch, b.notes()[1].editedPitch);
    }
    {   // octave below, selection only
        NoteSession b; makeBacking (b);
        MatchOptions o; o.interval = 11; o.drift = false; o.vibrato = false;
        matchToLead (b, { b.notes()[1].id }, L, o, mask, snapC);
        CHECK (b.notes()[0].state == NoteState::Auto && std::abs (b.notes()[1].editedPitch - 55.0f) < 1e-4f, "octave below, selected note only (%.2f)", b.notes()[1].editedPitch);
    }
    {   // drift + vibrato: the backing's sounding line follows the lead's shape
        NoteSession b; makeBacking (b);
        MatchOptions o; o.interval = 0; o.drift = true; o.vibrato = true;
        matchToLead (b, {}, L, o, mask, snapC);
        const Note& n = b.notes()[0];
        double maxErr = 0.0; int cnt = 0;
        const double a = std::max (n.stableStart, L[0].stableStart) + 0.03, e = std::min (n.stableEnd, L[0].stableEnd) - 0.03;
        for (double t = a; t < e; t += 0.01)
        {
            const float sung = curvePitchAt (n, t);
            const float out = n.mapPitch (t, sung);
            maxErr = std::max (maxErr, (double) std::abs (out - (64.0f + L[0].shapeAt (t))));
            ++cnt;
        }
        std::printf ("  drift+vibrato: %d points over %.2f-%.2f s, max error %.4f st\n", cnt, a, e, maxErr);
        CHECK (cnt > 50 && maxErr < 0.02, "DRIFT + VIBRATO: the backing sounds the lead's shape around the target (max %.1f cents)", maxErr * 100.0);
    }
    {   // vibrato only: the backing's own vibrato rescaled to the lead's depth and rate
        NoteSession b;
        build (b, { { 0.14, 1.05, 60.4f, 20.0f, 6.5f } });
        MatchOptions o; o.interval = 0; o.drift = false; o.vibrato = true;
        matchToLead (b, {}, L, o, mask, snapC);
        const Note& n = b.notes()[0];
        std::printf ("  vibrato only: own %.1f c %.2f Hz -> mod %.2f rate x%.2f (lead %.1f c %.2f Hz)\n", n.vibratoDepthCents, n.vibratoRateHz, n.modScale, n.fx.vibRateScale, L[0].vibDepthCents, L[0].vibRateHz);
        CHECK (std::abs (n.modScale * n.vibratoDepthCents - L[0].vibDepthCents) < 1.0f && std::abs (n.fx.vibRateScale * n.vibratoRateHz - L[0].vibRateHz) < 0.05f && n.drawn.empty(),
               "VIBRATO only: depth and rate like the lead's, own drift kept");
    }
    {   // TIMING (D1): the backing notes are heard where the lead's are
        NoteSession b; makeBacking (b);
        const int n = matchTimingToLead (b, {}, L);
        CHECK (kTimingMatchAvailable && n == 3, "timing matched for the 3 notes with a partner (%d)", n);
        bool ok = true;
        for (size_t k = 0; k < 3; ++k)
        {
            const Note& x = b.notes()[k];
            std::printf ("  timing: backing %.3f-%.3f heard %.3f-%.3f (lead %.3f-%.3f)\n", x.start, x.end, x.outStart(), x.outEnd(), L[k].outStart, L[k].outEnd);
            ok = ok && std::abs (x.outStart() - L[k].outStart) < 1e-6 && std::abs (x.outEnd() - L[k].outEnd) < 1e-6;
        }
        CHECK (ok, "each backing note starts and ends with its lead partner");
        CHECK (! b.notes()[3].isTimed(), "the note without a partner is not moved");
        CHECK (matchTimingToLead (b, {}, L) == 0, "matching again changes nothing");
        // a lead that has timing edits itself: its HEARD times count
        NoteSession lead2;
        build (lead2, { { 0.10, 1.10, 64.15f, 40.0f, 5.5f, 0.3f }, { 1.25, 2.00, 67.20f, 0.0f }, { 2.15, 2.90, 69.1f, 0.0f } });
        lead2.moveTiming (lead2.notes()[2].id, 0.05);
        const auto L2 = leadNotesFromSession (lead2, snapC);
        NoteSession b2; makeBacking (b2);
        matchTimingToLead (b2, {}, L2);
        CHECK (std::abs (b2.notes()[2].outStart() - (2.15 + 0.05)) < 0.02 && std::abs (b2.notes()[2].outStart() - L2[2].outStart) < 1e-6,
               "a lead note moved with the TIME tool moves its backing note too (%.3f)", b2.notes()[2].outStart());
    }
}

int main()
{
    testChords();
    testGuide();
    testMatch();
    std::printf ("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
