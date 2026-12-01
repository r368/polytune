// Tests for the manual note editor core (src/notes). Build: ./build.sh (normal + TSan).
#include "../../src/notes/NoteHooks.h"
#include "../../src/notes/EditHistory.h"
#include "../../src/notes/NoteTools.h"
#include "../../src/notes/Aligner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace { constexpr double kPi = 3.14159265358979323846; }

using namespace polytune::notes;

// ---- allocation tracking on the "audio" thread ------------------------------------------
static thread_local bool tlAudio = false;
static std::atomic<long> gAudioAllocs { 0 };
#if defined(_MSC_VER)
 #define PT_NOINLINE __declspec(noinline)
#else
 #define PT_NOINLINE __attribute__ ((noinline))
#endif
PT_NOINLINE void* operator new (std::size_t n)
{
    if (tlAudio) gAudioAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = std::malloc (n ? n : 1)) return p;
    throw std::bad_alloc();
}
PT_NOINLINE void operator delete (void* p) noexcept { std::free (p); }
PT_NOINLINE void operator delete (void* p, std::size_t) noexcept { std::free (p); }

static int gFail = 0, gPass = 0;
#define CHECK(cond, ...) do { if (cond) ++gPass; else { ++gFail; std::printf ("  FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

static double nowSec() { return std::chrono::duration<double> (std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---- synthetic pitch tracks ---------------------------------------------------------------
struct NSpec { double t0, t1; float c; float depth = 0, rate = 5, phase = 0, drift = 0; };
using Voice = std::vector<NSpec>;   // time-sorted; next.t0 == cur.t1 means legato (glide)

static float notePitch (const NSpec& n, double t)
{
    const double u = (t - n.t0) / (n.t1 - n.t0);
    return n.c + n.depth * (float) std::sin (2.0 * kPi * n.rate * (t - n.t0) + n.phase) + n.drift * (float) (2.0 * u - 1.0);
}

static bool voicePitch (const Voice& v, double t, double glide, float& out)
{
    for (size_t k = 0; k < v.size(); ++k)
    {
        const NSpec& n = v[k];
        if (t < n.t0 || t >= n.t1) continue;
        const double g = 0.5 * glide;
        if (k > 0 && v[k - 1].t1 == n.t0 && t < n.t0 + g)
        {
            const float a = notePitch (v[k - 1], n.t0 - g), b = notePitch (n, n.t0 + g);
            out = a + (b - a) * (float) ((t - (n.t0 - g)) / glide); return true;
        }
        if (k + 1 < v.size() && v[k + 1].t0 == n.t1 && t >= n.t1 - g)
        {
            const float a = notePitch (n, n.t1 - g), b = notePitch (v[k + 1], n.t1 + g);
            out = a + (b - a) * (float) ((t - (n.t1 - g)) / glide); return true;
        }
        out = notePitch (n, t); return true;
    }
    return false;
}

static std::vector<CaptureFrame> render (const std::vector<Voice>& voices, double tA, double tB, double hop, unsigned seed,
                                         float noiseCents = 3.0f, double dropout = 0.0, double glide = 0.030)
{
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, noiseCents / 100.0f);
    std::uniform_real_distribution<double> ud (0.0, 1.0);
    std::vector<CaptureFrame> out;
    for (long i = 0;; ++i)
    {
        const double t = tA + (double) i * hop;
        if (t >= tB) break;
        CaptureFrame f; f.time = t; f.count = 0;
        for (const Voice& v : voices)
        {
            float p;
            if (voicePitch (v, t, glide, p) && ! (dropout > 0 && ud (rng) < dropout)) f.midi[f.count++] = p + nd (rng);
        }
        std::shuffle (f.midi, f.midi + f.count, rng);
        out.push_back (f);
    }
    return out;
}

// Feed through the real audio-thread path (NoteHooks::onDetected + pump()).
static void captureVia (NoteHooks& h, const std::vector<CaptureFrame>& fr, size_t pumpEvery = 12)
{
    h.captureArmed = true;
    for (size_t i = 0; i < fr.size(); ++i)
    {
        h.onDetected (fr[i].time, fr[i].midi, fr[i].amp, fr[i].count);
        if (i % pumpEvery == pumpEvery - 1) h.pump();
    }
    h.captureArmed = false;
    h.pump (true);
}

struct Truth { double t0, t1; float c; };

static std::vector<Truth> truthOf (const Voice& v)
{
    std::vector<Truth> t;
    for (const NSpec& n : v) t.push_back ({ n.t0, n.t1, n.c });
    return t;
}

struct Score { bool countOk; size_t got, want; double maxCentreCents, maxBoundMs; };

static Score scoreNotes (const std::vector<const Note*>& got, const std::vector<Truth>& want)
{
    Score s { got.size() == want.size(), got.size(), want.size(), 0.0, 0.0 };
    for (const Truth& w : want)
    {
        const Note* best = nullptr; double bo = 0;
        for (const Note* g : got)
        {
            const double ov = std::min (g->end, w.t1) - std::max (g->start, w.t0);
            if (ov > bo) { bo = ov; best = g; }
        }
        if (best == nullptr) { s.countOk = false; s.maxBoundMs = 1e9; continue; }
        s.maxCentreCents = std::max (s.maxCentreCents, 100.0 * std::fabs (best->originalCentre - w.c));
        s.maxBoundMs = std::max ({ s.maxBoundMs, 1000.0 * std::fabs (best->start - w.t0), 1000.0 * std::fabs (best->end - w.t1) });
    }
    return s;
}

static std::vector<const Note*> allNotes (const NoteSession& s, int voice = -1)
{
    std::vector<const Note*> r;
    for (const Note& n : s.notes()) if (voice < 0 || n.voice == voice) r.push_back (&n);
    return r;
}

// The reference melody: 8 notes, vibrato 0..1 semitone at 4..7 Hz, drift, legato glides,
// one 1-semitone step between two wide-vibrato notes and one breath gap.
static Voice melody (double T0)
{
    return {
        { T0 + 0.00, T0 + 0.40, 60, 0.30f, 5.5f, 0.3f, 0.00f },
        { T0 + 0.40, T0 + 0.70, 62, 0.00f, 5.0f, 0.0f, 0.10f },
        { T0 + 0.70, T0 + 1.20, 64, 1.00f, 4.0f, 1.0f, 0.00f },
        { T0 + 1.20, T0 + 1.50, 65, 0.80f, 6.5f, 2.0f, 0.05f },
        { T0 + 1.60, T0 + 2.20, 67, 1.00f, 7.0f, 0.5f, 0.00f },
        { T0 + 2.20, T0 + 2.45, 64, 0.20f, 5.0f, 0.0f, 0.00f },
        { T0 + 2.45, T0 + 2.90, 62, 0.60f, 5.0f, 4.0f, 0.00f },
        { T0 + 2.90, T0 + 3.60, 60, 0.90f, 4.5f, 1.5f, 0.15f },
    };
}

// ===========================================================================================
static void testCaptureRing()
{
    std::printf ("[capture ring]\n");
    PitchCapture c (1 << 16);
    float m[10] = { 60, NAN, 61, INFINITY, 62, 63, 64, 65, 66, 67 };
    tlAudio = true;
    float a[10] = { 0.5f, 0.1f, 0.25f, 0.1f, NAN, -1.0f, 0.1f, 0.1f, 0.1f, 0.1f };
    for (int i = 0; i < 70000; ++i) c.push (i * 0.001, m, (i & 1) ? a : nullptr, 10);
    tlAudio = false;
    CHECK (c.overflowCount() == 70000 - 65536, "overflow %llu", (unsigned long long) c.overflowCount());
    std::vector<CaptureFrame> out;
    c.drainAll (out);
    CHECK (out.size() == 65536 && out[0].count == 8 && out[0].midi[1] == 61.0f && out[0].midi[7] == 67.0f, "drain");
    CHECK (out[0].amp[0] == 0.0f && out[1].amp[0] == 0.5f && out[1].amp[1] == 0.25f && out[1].amp[2] == 0.0f && out[1].amp[3] == 0.0f && out[1].amp[4] == 0.1f,
           "amplitudes kept with their pitch, nullptr / NaN / negative -> 0");
    CHECK (out.back().time == 65535 * 0.001, "fifo order");
    CHECK (gAudioAllocs.load() == 0, "allocations on audio thread: %ld", gAudioAllocs.load());
    std::printf ("  ring capacity 65536, overflow counted %llu, filtered NaN/inf\n", (unsigned long long) c.overflowCount());
}

static void testMelody()
{
    std::printf ("[melody: 8 notes with vibrato and drift]\n");
    const double T0 = 10.0;
    const double hops[] = { 128.0 / 44100.0, 256.0 / 48000.0, 512.0 / 48000.0 };
    for (double hop : hops)
    {
        NoteHooks h;
        captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
        const Score s = scoreNotes (allNotes (h.session()), truthOf (melody (T0)));
        std::printf ("  hop %.2f ms: %zu notes (want %zu), max centre err %.1f cents, max boundary err %.1f ms\n",
                     hop * 1000, s.got, s.want, s.maxCentreCents, s.maxBoundMs);
        if (hop < 0.006)
            CHECK (s.countOk && s.maxCentreCents <= 10.0 && s.maxBoundMs <= 20.0, "hop %.2f", hop * 1000);
    }
    // randomised melodies
    for (float maxDepth : { 0.5f, 1.0f })
    {
        std::mt19937 rng (1234);
        std::uniform_real_distribution<float> U (0, 1);
        int ok = 0, countOk = 0;
        const int trials = 100;
        double worstC = 0, worstB = 0;
        for (int tr = 0; tr < trials; ++tr)
        {
            Voice v; double t = 5.0; float p = 60 + 6 * U (rng);
            for (int k = 0; k < 8; ++k)
            {
                const double dur = 0.25 + 0.35 * U (rng);
                NSpec n { t, t + dur, p, U (rng) * maxDepth, 4.0f + 3.0f * U (rng), 6.28f * U (rng), (U (rng) - 0.5f) * 0.3f };
                v.push_back (n);
                t += dur;
                if (U (rng) < 0.25f) t += 0.08 + 0.1 * U (rng);  // breath
                int step = 1 + (int) (U (rng) * 5); if (U (rng) < 0.5f) step = -step;
                p += (float) step;
            }
            NoteHooks h;
            captureVia (h, render ({ v }, 5.0, t + 0.05, 128.0 / 44100.0, 100 + (unsigned) tr));
            const Score s = scoreNotes (allNotes (h.session()), truthOf (v));
            if (s.countOk) { ++countOk; worstC = std::max (worstC, s.maxCentreCents); worstB = std::max (worstB, s.maxBoundMs); }
            if (s.countOk && s.maxCentreCents <= 10.0 && s.maxBoundMs <= 20.0) ++ok;
        }
        std::printf ("  100 random 8-note melodies (vibrato 0..%.1f st @4..7 Hz, drift +-0.15, steps 1..5 st, 250..600 ms): %d exact count, %d also within 10c/20ms; worst when count ok %.1f c, %.1f ms\n",
                     maxDepth, countOk, ok, worstC, worstB);
        CHECK (ok >= (maxDepth < 0.75f ? 95 : 85), "random melody pass rate %d", ok);
    }

    // long single notes with wide vibrato must stay one note
    for (float rate : { 4.0f, 5.5f, 7.0f })
    {
        NoteHooks h;
        Voice v { { 1.0, 3.0, 57, 1.0f, rate, 0.7f, 0.1f } };
        captureVia (h, render ({ v }, 1.0, 3.0, 128.0 / 44100.0, 9));
        const auto& ns = h.session().notes();
        CHECK (ns.size() == 1 && std::fabs (ns[0].originalCentre - 57) < 0.1f, "vibrato %.1f Hz -> %zu notes", rate, ns.size());
        if (! ns.empty()) std::printf ("  2 s note, vibrato +-1 st @ %.1f Hz: %zu note(s), centre err %.1f c\n", rate, ns.size(), 100 * std::fabs (ns[0].originalCentre - 57));
    }
}

static std::vector<Voice> chordVoices (double T0)
{
    // C | F/C | G7/B | C   (each voice a line; repeated pitches tie into one note)
    return {
        { { T0 + 0.0, T0 + 1.0, 48, 0.10f, 5.0f, 0.0f }, { T0 + 1.0, T0 + 1.5, 47, 0.12f, 5.3f, 1.0f }, { T0 + 1.5, T0 + 2.0, 48, 0.1f, 5.0f, 2.0f } },
        { { T0 + 0.0, T0 + 0.5, 52, 0.15f, 5.5f, 0.5f }, { T0 + 0.5, T0 + 1.0, 53, 0.15f, 5.5f, 1.5f }, { T0 + 1.0, T0 + 1.5, 50, 0.20f, 6.0f, 0.2f }, { T0 + 1.5, T0 + 2.0, 52, 0.15f, 5.5f, 0.0f } },
        { { T0 + 0.0, T0 + 0.5, 55, 0.30f, 6.0f, 0.1f }, { T0 + 0.5, T0 + 1.0, 57, 0.30f, 6.0f, 2.5f }, { T0 + 1.0, T0 + 1.5, 53, 0.30f, 6.0f, 0.9f }, { T0 + 1.5, T0 + 2.0, 55, 0.30f, 6.0f, 3.0f } },
    };
}

static void testChords()
{
    std::printf ("[3-voice chord progression]\n");
    const double T0 = 2.0;
    const auto voices = chordVoices (T0);
    for (double drop : { 0.0, 0.03 })
    {
        NoteHooks h;
        captureVia (h, render (voices, T0, T0 + 2.0, 256.0 / 48000.0, 3, 3.0f, drop, 0.02));
        const NoteSession& s = h.session();
        CHECK (s.numVoices() == 3, "voices %d", s.numVoices());
        bool all = true;
        for (int v = 0; v < 3; ++v)
        {
            const Score sc = scoreNotes (allNotes (s, v), truthOf (voices[(size_t) v]));
            std::printf ("  dropout %.0f%% lane %d: %zu notes (want %zu), centre err %.1f c, boundary err %.1f ms\n",
                         drop * 100, v, sc.got, sc.want, sc.maxCentreCents, sc.maxBoundMs);
            all = all && sc.countOk && sc.maxCentreCents <= 10 && sc.maxBoundMs <= 20;
        }
        CHECK (all, "chord progression dropout %.2f", drop);
    }
}

static bool sameFrame (const CaptureFrame& a, const CaptureFrame& b)
{
    if (a.time != b.time || a.count != b.count) return false;
    for (int k = 0; k < a.count; ++k) if (a.midi[k] != b.midi[k] || a.amp[k] != b.amp[k]) return false;
    return true;
}

static void testPunchIn()
{
    std::printf ("[punch-in recapture]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    const std::vector<CaptureFrame> before = h.session().frames();
    const std::vector<Note> notesBefore = h.session().notes();
    // edit the first note, it lies outside the punch range and must be untouched
    h.session().setEditedPitch (notesBefore[0].id, 61.0f);
    h.pump();
    // re-sing 1.6 .. 2.9 with two different notes
    const double pa = T0 + 1.6, pb = T0 + 2.9;
    Voice take { { pa, pa + 0.6, 69, 0.4f, 5.0f, 0 }, { pa + 0.6, pb, 71, 0.4f, 5.0f, 1 } };
    // the transport starts a bit before the punch so the first frame lands at pa (time-aligned)
    auto fr = render ({ take }, pa, pb, hop, 99);
    captureVia (h, fr, 7);
    const auto& after = h.session().frames();
    size_t outsideSame = 0, outsideTotal = 0;
    for (const CaptureFrame& f : before)
        if (f.time < pa - 1e-6 || f.time > fr.back().time + 1e-6)
        {
            ++outsideTotal;
            const size_t i = h.session().firstFrameAtOrAfter (f.time);
            if (i < after.size() && sameFrame (after[i], f)) ++outsideSame;
        }
    size_t inside = 0, insideMatch = 0;
    for (const CaptureFrame& f : after)
        if (f.time >= pa - 1e-6 && f.time <= fr.back().time + 1e-6) ++inside;
    for (const CaptureFrame& f : fr)
    {
        const size_t i = h.session().firstFrameAtOrAfter (std::llround (f.time * 1e6) * 1e-6);
        if (i < after.size() && after[i].count == f.count) ++insideMatch;
    }
    std::printf ("  outside range: %zu/%zu frames identical; inside: %zu frames (take had %zu, %zu matched)\n",
                 outsideSame, outsideTotal, inside, fr.size(), insideMatch);
    CHECK (outsideSame == outsideTotal && inside == fr.size() && insideMatch == fr.size(), "frame replacement");
    const auto& ns = h.session().notes();
    std::printf ("  notes after punch-in:");
    for (const Note& n : ns) std::printf (" %.2f@%.2f-%.2f", n.originalCentre, n.start - T0, n.end - T0);
    std::printf ("\n");
    // notes 5,6,7 (67, 64, 62) were re-sung as two notes (69, 71)
    CHECK (ns.size() == 7, "note count %zu", ns.size());
    if (ns.size() == 7)
    {
        bool keep = true;
        for (int k : { 0, 1, 2, 3 })
            keep = keep && ns[(size_t) k].id == notesBefore[(size_t) k].id && ns[(size_t) k].originalCentre == notesBefore[(size_t) k].originalCentre;
        keep = keep && ns[6].id == notesBefore[7].id && std::fabs (ns[6].originalCentre - notesBefore[7].originalCentre) < 0.01f;
        CHECK (keep, "notes outside the range keep id and centre");
        CHECK (ns[0].state == NoteState::Manual && ns[0].editedPitch == 61.0f, "edit outside range kept");
        CHECK (std::fabs (ns[4].originalCentre - 69) < 0.1f && std::fabs (ns[5].originalCentre - 71) < 0.1f, "new notes");
        CHECK (ns[4].id != notesBefore[4].id && ns[5].id != notesBefore[5].id, "replaced notes get new ids");
    }
    // a separate take (jump back in time, other hop phase) replaces only its own range
    const std::vector<CaptureFrame> snap = h.session().frames();
    const double qa = T0 + 0.1, qb = T0 + 0.3;
    auto fr2 = render ({ { { qa, qb, 60, 0.3f, 5.5f, 0.3f } } }, qa + 0.0007, qb, hop, 5);
    captureVia (h, fr2);
    size_t same = 0, total = 0;
    for (const CaptureFrame& f : snap)
        if (f.time < fr2.front().time - 1e-6 || f.time > fr2.back().time + 1e-6)
        {
            ++total;
            const size_t i = h.session().firstFrameAtOrAfter (f.time);
            if (i < h.session().frames().size() && sameFrame (h.session().frames()[i], f)) ++same;
        }
    CHECK (same == total && h.session().frames().size() == snap.size() - (size_t) std::count_if (snap.begin(), snap.end(), [&] (const CaptureFrame& f) {
               return f.time >= fr2.front().time - 1e-6 && f.time <= fr2.back().time + 1e-6; }) + fr2.size(), "second punch replaces only its range");
}

static void testEditsSurvive()
{
    std::printf ("[edits survive re-segmentation]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    const auto ids = [&] { std::vector<uint32_t> r; for (const Note& n : s.notes()) r.push_back (n.id); return r; }();
    CHECK (ids.size() == 8, "8 notes");
    if (ids.size() != 8) return;
    s.setEditedPitch (ids[1], 63.0f);
    s.setState (ids[4], NoteState::Bypass);
    s.setEditedPitch (ids[7], 59.0f); s.setFlatten (ids[7], 0.5f);
    s.resegmentAll();
    const Note* a = s.findNote (ids[1]); const Note* b = s.findNote (ids[4]); const Note* c = s.findNote (ids[7]);
    CHECK (a && a->state == NoteState::Manual && a->editedPitch == 63.0f, "manual pitch kept after resegmentAll");
    CHECK (b && b->state == NoteState::Bypass, "bypass kept");
    CHECK (c && c->editedPitch == 59.0f && c->modScale == 0.5f && c->driftScale == 0.5f, "flatten (scales) kept");
    // re-sing the range of note 4 (same melody, different noise and vibrato phase): edit kept
    Voice again = melody (T0);
    for (NSpec& n : again) n.phase += 0.7f;
    captureVia (h, render ({ again }, T0 + 1.6, T0 + 2.2, hop, 77));
    b = s.findNote (ids[4]);
    CHECK (s.notes().size() == 8 && b && b->state == NoteState::Bypass, "bypass kept after re-singing the same note");
    // re-sing it 3 semitones higher: the edit no longer matches and is dropped
    for (NSpec& n : again) n.c += 3;
    captureVia (h, render ({ again }, T0 + 1.6, T0 + 2.2, hop, 78));
    CHECK (s.findNote (ids[4]) == nullptr, "edit dropped when the new take is a different note");
    bool anyBypass = false;
    for (const Note& n : s.notes()) anyBypass = anyBypass || n.state == NoteState::Bypass;
    CHECK (! anyBypass, "no stale bypass");
    a = s.findNote (ids[1]); c = s.findNote (ids[7]);
    CHECK (a && a->editedPitch == 63.0f && c && c->modScale == 0.5f, "other edits untouched");

    // split / merge
    const Note* n2 = s.findNote (ids[2]);
    const double mid = 0.5 * (n2->start + n2->end);
    const uint32_t r = s.split (ids[2], mid);
    CHECK (r != 0 && s.notes().size() == 9, "split");
    CHECK (s.merge (ids[2], r) && s.notes().size() == 8 && s.findNote (r) == nullptr, "merge back");
    CHECK (! s.merge (ids[0], ids[2]), "merge of non-adjacent notes refused");
    n2 = s.findNote (ids[2]);
    CHECK (n2 && std::fabs (n2->originalCentre - 64) < 0.1f && std::fabs (n2->start - (T0 + 0.7)) < 0.02, "merged note restored");
    s.deleteRange (T0 + 2.9, T0 + 4.0);
    CHECK (s.findNote (ids[7]) == nullptr && s.notes().size() == 7, "deleteRange removes the last note (%zu)", s.notes().size());
}

static bool sameNotes (const NoteSession& a, const NoteSession& b)
{
    if (a.notes().size() != b.notes().size() || a.frames().size() != b.frames().size()) return false;
    for (size_t i = 0; i < a.frames().size(); ++i) if (! sameFrame (a.frames()[i], b.frames()[i])) return false;
    for (size_t i = 0; i < a.notes().size(); ++i)
    {
        const Note& x = a.notes()[i]; const Note& y = b.notes()[i];
        if (x.id != y.id || x.voice != y.voice || x.start != y.start || x.end != y.end || x.originalCentre != y.originalCentre
            || x.editedPitch != y.editedPitch || x.modScale != y.modScale || x.driftScale != y.driftScale || x.state != y.state
            || x.stableStart != y.stableStart || x.stableEnd != y.stableEnd || x.vibratoDepthCents != y.vibratoDepthCents
            || x.vibratoRateHz != y.vibratoRateHz || x.peakAmp != y.peakAmp
            || x.curve.size() != y.curve.size() || x.drift.size() != y.drift.size()
            || x.fx != y.fx || x.drawn.size() != y.drawn.size()) return false;
        for (size_t k = 0; k < x.drawn.size(); ++k)
            if (x.drawn[k].time != y.drawn[k].time || x.drawn[k].midi != y.drawn[k].midi) return false;
        for (size_t k = 0; k < x.curve.size(); ++k)
            if (x.curve[k].time != y.curve[k].time || x.curve[k].midi != y.curve[k].midi || x.curve[k].amp != y.curve[k].amp) return false;
        for (size_t k = 0; k < x.drift.size(); ++k)
            if (x.drift[k].time != y.drift[k].time || x.drift[k].midi != y.drift[k].midi || x.drift[k].amp != y.drift[k].amp) return false;
    }
    return true;
}

static void testSerialize()
{
    std::printf ("[serialization]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render (chordVoices (T0), T0, T0 + 2.0, hop, 3));
    captureVia (h, render ({ melody (T0 + 3) }, T0 + 3, T0 + 6.7, hop, 4));
    NoteSession& s = h.session();
    s.setEditedPitch (s.notes()[1].id, 50.5f);
    s.setState (s.notes()[3].id, NoteState::Bypass);
    s.setFlatten (s.notes()[5].id, 0.25f);
    s.split (s.notes()[8].id, 0.5 * (s.notes()[8].start + s.notes()[8].end));
    const std::string a = s.serialize();
    NoteSession t;
    const bool ok = t.deserialize (a);
    const std::string b = t.serialize();
    CHECK (ok && a == b && sameNotes (s, t), "round trip identical");
    CHECK (! t.deserialize (a.substr (0, a.size() / 2)) && sameNotes (s, t), "truncated data rejected, session unchanged");
    std::string bad = a; bad[4] = 99;
    CHECK (! t.deserialize (bad), "wrong version rejected");
    std::printf ("  %zu frames + %zu notes -> %zu bytes, byte-identical round trip: %s\n", s.frames().size(), s.notes().size(), a.size(), a == b ? "yes" : "no");

    // 10 minutes: mono at 345 fps and 3 voices at 187 fps
    for (int poly = 0; poly < 2; ++poly)
    {
        std::mt19937 rng (5);
        std::uniform_real_distribution<float> U (0, 1);
        const int nv = poly ? 3 : 1;
        std::vector<Voice> vs ((size_t) nv);
        for (int v = 0; v < nv; ++v)
        {
            double tt = 0; float p = 50 + 7.0f * (float) v;
            while (tt < 600)
            {
                const double d = 0.2 + 0.5 * U (rng);
                vs[(size_t) v].push_back ({ tt, tt + d, p, U (rng) * 0.8f, 4 + 3 * U (rng), 6 * U (rng), 0.1f * (U (rng) - 0.5f) });
                tt += d + (U (rng) < 0.3f ? 0.15 : 0.0);
                p += (float) ((int) (U (rng) * 7) - 3); if (p == vs[(size_t) v].back().c) p += 2;
            }
        }
        const double hp = poly ? 256.0 / 48000.0 : 128.0 / 44100.0;
        auto fr = render (vs, 0, 600, hp, 11);
        NoteSession big;
        double t0 = nowSec();
        for (size_t i = 0; i < fr.size(); i += 4096) big.addFrames (fr.data() + i, std::min<size_t> (4096, fr.size() - i));
        double t1 = nowSec();
        big.segmentPending();
        double t2 = nowSec();
        const std::string blob = big.serialize();
        double t3 = nowSec();
        NoteSession back;
        const bool okb = back.deserialize (blob);
        double t4 = nowSec();
        CHECK (okb && sameNotes (big, back), "10 min round trip");
        std::printf ("  10 min, %d voice(s), hop %.1f ms: %zu frames, %zu notes -> %.2f MB (%.1f B/frame); ingest %.0f ms, segment %.0f ms, serialize %.0f ms, deserialize %.0f ms\n",
                     nv, hp * 1000, big.frames().size(), big.notes().size(), blob.size() / 1048576.0, (double) blob.size() / (double) big.frames().size(),
                     (t1 - t0) * 1e3, (t2 - t1) * 1e3, (t3 - t2) * 1e3, (t4 - t3) * 1e3);
    }
}

static void testOverride()
{
    std::printf ("[override lookup]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const Note n1 = s.notes()[1];   // 62, flat (no vibrato)
    const Note n4 = s.notes()[4];   // 67, wide vibrato
    const Note n7 = s.notes()[7];   // 60
    s.setEditedPitch (n1.id, 63.0f);
    s.setFlatten (n7.id, 0.75f); s.setEditedPitch (n7.id, 58.0f);
    s.setState (n4.id, NoteState::Bypass);
    float tg = -1;
    CHECK (h.overrideTarget (T0 + 0.5, 62.3f, tg) == false, "not published yet -> no override");
    h.pump();
    const double tm1 = 0.5 * (n1.start + n1.end);
    CHECK (h.overrideTarget (tm1, 62.3f, tg) && std::fabs (tg - (63.0f + (62.3f - n1.originalCentre))) < 1e-5f, "manual, flatten 0 (%.4f)", tg);
    s.setFlatten (n1.id, 1.0f); h.pump();
    CHECK (h.overrideTarget (tm1, 62.3f, tg) && std::fabs (tg - 63.0f) < 1e-5f, "manual, flatten 1 (%.4f)", tg);
    const double tm7 = 0.5 * (n7.start + n7.end);
    CHECK (h.overrideTarget (tm7, 60.4f, tg) && std::fabs (tg - (58.0f + 0.25f * (60.4f - n7.originalCentre))) < 1e-5f, "manual, flatten 0.75 (%.4f)", tg);
    CHECK (h.overrideTarget (0.5 * (n4.start + n4.end), 67.6f, tg) && tg == 67.6f, "bypass returns detected");
    CHECK (! h.overrideTarget (tm1, 62.0f + 1.05f, tg) && ! h.overrideTarget (tm1, 60.9f, tg), "no match beyond 1 semitone of a flat note");
    CHECK (h.overrideTarget (tm1, n1.originalCentre + 0.99f, tg), "match within 1 semitone");
    CHECK (! h.overrideTarget (n1.start - 0.001, 62.0f, tg) || s.notes()[0].state != NoteState::Auto, "before the note -> previous (auto) note");
    CHECK (! h.overrideTarget (T0 - 1.0, 62.0f, tg) && ! h.overrideTarget (T0 + 100.0, 60.0f, tg), "outside any note");
    CHECK (! h.overrideTarget (T0 + 1.55, 65.0f, tg), "in the breath gap");
    CHECK (! h.overrideTarget (0.5 * (s.notes()[2].start + s.notes()[2].end), 64.0f, tg), "auto note -> false");
    CHECK (! h.overrideTarget (tm1, NAN, tg), "NaN detected");
    h.overridesEnabled = false;
    CHECK (! h.overrideTarget (tm1, 62.3f, tg), "global disable");
    h.overridesEnabled = true;
    CHECK (h.overrideOnly().overrideTarget (tm1, 62.3f, tg), "overrideOnly() forwards");
    const OverrideTable* tbl = h.store().current();
    std::printf ("  radius flat note %.2f, wide-vibrato note %.2f (semitones)\n", tbl->entries.size() > 1 ? tbl->entries[1].radius : 0.f, tbl->entries.size() > 4 ? tbl->entries[4].radius : 0.f);

    // polyphony: an auto voice nearer to the detected pitch blocks a neighbouring manual voice
    NoteHooks p;
    std::vector<Voice> two { { { 1.0, 2.0, 60, 0, 5, 0 } }, { { 1.0, 2.0, 61.5f, 0, 5, 0 } } };
    captureVia (p, render (two, 1.0, 2.0, hop, 1));
    CHECK (p.session().notes().size() == 2, "two voices");
    if (p.session().notes().size() == 2)
    {
        const Note& hi = p.session().notes()[0].originalCentre > 61 ? p.session().notes()[0] : p.session().notes()[1];
        p.session().setEditedPitch (hi.id, 62.0f);
        p.pump();
        CHECK (! p.overrideTarget (1.5, 60.6f, tg), "nearest is the auto voice -> no override");
        CHECK (p.overrideTarget (1.5, 61.0f, tg) && std::fabs (tg - (62.0f + 61.0f - hi.originalCentre)) < 1e-5f, "manual voice");
    }
}

// ===========================================================================================
//  Note analysis: stable region, centre, drift, modulation
// ===========================================================================================

// One isolated note: a linear scoop (scoopSt semitones below/above, `scoop` s long) into a stable
// part (vibrato, optionally also riding on the scoop and fall) and a linear fall (fallSt over
// `fall` s). amp: 50 ms attack, sustain 0.3, decays to 0.09 over the fall.
struct ScoopSpec { double t0 = 1.0, scoop = 0.12; float scoopSt = -1.5f; double stable = 0.88, fall = 0.10; float fallSt = -2.0f;
                   float c = 62.0f, vib = 0.30f, rate = 5.5f, phase = 0.0f; bool vibEverywhere = false; bool eased = false; };

static std::vector<CaptureFrame> scoopNote (const ScoopSpec& q, double hop, unsigned seed)
{
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, 0.03f);
    std::vector<CaptureFrame> out;
    const double k0 = q.t0 + q.scoop, k1 = k0 + q.stable, tEnd = k1 + q.fall;
    for (long i = 0;; ++i)
    {
        const double t = q.t0 + (double) i * hop;
        if (t >= tEnd) break;
        float p = q.c;
        if (t < k0) { double u = (t - q.t0) / q.scoop; if (q.eased) u = 1 - (1 - u) * (1 - u); p = q.c + q.scoopSt * (float) (1 - u); }
        else if (t >= k1) p = q.c + q.fallSt * (float) ((t - k1) / q.fall);
        if (q.vibEverywhere || (t >= k0 && t < k1)) p += q.vib * (float) std::sin (2 * kPi * q.rate * (t - k0) + q.phase);
        CaptureFrame f; f.time = t; f.count = 1; f.midi[0] = p + nd (rng);
        f.amp[0] = (float) (0.3 * std::min (1.0, (t - q.t0) / 0.05) * (t > k1 ? 1.0 - 0.7 * (t - k1) / q.fall : 1.0));
        out.push_back (f);
    }
    return out;
}

static void testStableRegion()
{
    std::printf ("[stable region: scoop + vibrato + fall]\n");
    // the specified case: 120 ms scoop from -150 c, +-30 c vibrato, 100 ms fall of -200 c
    for (int variant = 0; variant < 4; ++variant)
    {
        ScoopSpec q;
        q.vibEverywhere = variant & 1;
        q.phase = 1.3f * (float) variant;
        const double hop = variant & 2 ? 256.0 / 48000.0 : 128.0 / 44100.0;
        NoteHooks h;
        const auto fr = scoopNote (q, hop, 5 + (unsigned) variant);
        captureVia (h, fr);
        const auto& ns = h.session().notes();
        CHECK (ns.size() == 1, "one note (%zu)", ns.size());
        if (ns.size() != 1) continue;
        const Note& n = ns[0];
        const double k0 = q.t0 + q.scoop, k1 = k0 + q.stable;
        double naive = 0; for (const CaptureFrame& f : fr) naive += f.midi[0]; naive /= (double) fr.size();
        const double es = 1e3 * (n.stableStart - k0), ee = 1e3 * (n.stableEnd - k1), ec = 100.0 * (n.originalCentre - q.c);
        std::printf ("  vibrato %s, hop %.2f ms: stableStart %+.1f ms, stableEnd %+.1f ms, centre %+.2f c (plain mean of the note %+.1f c), vibrato %.1f c @ %.2f Hz\n",
                     q.vibEverywhere ? "everywhere " : "stable only", hop * 1e3, es, ee, ec, 100.0 * (naive - q.c), n.vibratoDepthCents, n.vibratoRateHz);
        CHECK (std::fabs (es) <= 20 && std::fabs (ee) <= 20, "stable bounds %.1f %.1f ms", es, ee);
        CHECK (std::fabs (ec) <= 5, "centre %.2f c", ec);
        CHECK (std::fabs (n.vibratoDepthCents - 30) <= 4 && std::fabs (n.vibratoRateHz - 5.5f) <= 0.15f, "vibrato %.1f c %.2f Hz", n.vibratoDepthCents, n.vibratoRateHz);
    }
    // randomised: scoop 60..200 ms of +-0.5..3 st, fall 60..150 ms of -1..-3 st, stable 0.4..1.2 s,
    // vibrato 0..50 c at 4.5..6.5 Hz (stable only / everywhere), two hop sizes
    for (int eased = 0; eased < 2; ++eased)
    {
        std::mt19937 rng (77);
        std::uniform_real_distribution<float> U (0, 1);
        int pass = 0, count1 = 0; const int trials = 200;
        double worstS = 0, worstE = 0, worstC = 0, worstDev = 0;
        for (int tr = 0; tr < trials; ++tr)
        {
            ScoopSpec q;
            q.scoop = 0.06 + 0.14 * U (rng);
            q.scoopSt = (U (rng) < 0.7f ? -1 : 1) * (0.5f + 2.5f * U (rng));
            q.fall = 0.06 + 0.09 * U (rng);
            q.fallSt = -(1.0f + 2.0f * U (rng));
            q.stable = 0.4 + 0.8 * U (rng);
            q.vib = 0.5f * U (rng); q.rate = 4.5f + 2.0f * U (rng); q.phase = 6.28f * U (rng);
            q.vibEverywhere = tr % 2 == 1; q.eased = eased != 0;
            NoteHooks h;
            captureVia (h, scoopNote (q, tr % 3 == 2 ? 256.0 / 48000.0 : 128.0 / 44100.0, 10 + (unsigned) tr));
            const auto& ns = h.session().notes();
            if (ns.size() != 1) continue;
            ++count1;
            const Note& n = ns[0];
            const double k0 = q.t0 + q.scoop, k1 = k0 + q.stable;
            const double es = 1e3 * (n.stableStart - k0), ee = 1e3 * (n.stableEnd - k1), ec = 100.0 * (n.originalCentre - q.c);
            const double u = std::clamp ((n.stableStart - q.t0) / q.scoop, 0.0, 1.0);
            const double dev = 100.0 * std::fabs (q.scoopSt) * (eased ? (1 - u) * (1 - u) : 1 - u);   // true scoop deviation at stableStart
            worstS = std::max (worstS, std::fabs (es)); worstE = std::max (worstE, std::fabs (ee)); worstC = std::max (worstC, std::fabs (ec)); worstDev = std::max (worstDev, dev);
            if ((eased ? es <= 20 && dev <= 35 : std::fabs (es) <= 20) && std::fabs (ee) <= 20 && std::fabs (ec) <= 5) ++pass;
        }
        if (! eased)
        {
            std::printf ("  %d random linear scoop/fall notes: %d one note, %d within 20 ms / 5 c; worst stableStart %.1f ms, stableEnd %.1f ms, centre %.1f c\n",
                         trials, count1, pass, worstS, worstE, worstC);
            CHECK (pass >= trials * 97 / 100, "random scoops %d/%d", pass, trials);
        }
        else
        {
            std::printf ("  %d random EASED (quadratic ease-out) scoops: %d one note, %d with stableStart <= scoop end + 20 ms and true deviation there <= 35 c; worst deviation at stableStart %.1f c, worst centre %.1f c\n",
                         trials, count1, pass, worstDev, worstC);
            CHECK (worstC <= 5.0 && pass >= trials * 80 / 100, "eased scoops: centre %.1f, pass %d", worstC, pass);
        }
    }
    // a note without ramps is stable from start to end
    {
        ScoopSpec q; q.scoop = 1e-9; q.scoopSt = 0; q.fall = 1e-9; q.fallSt = 0; q.stable = 0.8;
        NoteHooks h;
        captureVia (h, scoopNote (q, 128.0 / 44100.0, 3));
        const auto& ns = h.session().notes();
        CHECK (ns.size() == 1 && ns[0].stableStart == ns[0].start && ns[0].stableEnd == ns[0].end, "no ramps -> whole note stable");
    }
    // nothing stable (a 4-semitone rise and fall, or one continuous 3-semitone glide): the middle 60%
    for (int shape = 0; shape < 2; ++shape)
    {
        Note n; n.start = 1.0; n.end = 1.3;
        for (double t = 1.0; t < 1.3; t += 0.0029)
            n.curve.push_back ({ t, shape == 0 ? 60.0f + 4.0f * (float) (1.0 - std::fabs (t - 1.15) / 0.15) : 60.0f + 10.0f * (float) (t - 1.0), 0.1f });
        analyseNote (n, SegmentationConfig {});
        CHECK (std::fabs (n.stableStart - 1.06) < 1e-9 && std::fabs (n.stableEnd - 1.24) < 1e-9, "middle 60%% fallback, shape %d (%.3f..%.3f)", shape, n.stableStart, n.stableEnd);
    }
}

static float sagTruth (double t, double t0, double t1) { return 62.0f - 0.3f * (float) std::sin (kPi * (t - t0) / (t1 - t0)); }

static void testDriftModulation()
{
    std::printf ("[drift curve, pitch modulation / drift maths]\n");
    // 1.5 s note at 62 with a slow 30-cent sag and +-40 c vibrato at 5.5 Hz
    const double t0 = 2.0, t1 = 3.5, hop = 128.0 / 44100.0;
    std::mt19937 rng (4);
    std::normal_distribution<float> nd (0.0f, 0.03f);
    std::vector<CaptureFrame> fr;
    auto vibT = [&] (double t) { return 0.4f * (float) std::sin (2 * kPi * 5.5 * (t - t0) + 0.4); };
    for (double t = t0; t < t1; t += hop)
    {
        CaptureFrame f; f.time = t; f.count = 1; f.midi[0] = sagTruth (t, t0, t1) + vibT (t) + nd (rng); f.amp[0] = 0.2f;
        fr.push_back (f);
    }
    NoteHooks h;
    captureVia (h, fr);
    NoteSession& s = h.session();
    CHECK (s.notes().size() == 1, "one note (%zu)", s.notes().size());
    if (s.notes().size() != 1) return;
    const Note n = s.notes()[0];
    double maxErr = 0;
    for (const PitchPoint& d : n.drift)
        if (d.time > t0 + 0.1 && d.time < t1 - 0.1) maxErr = std::max (maxErr, 100.0 * std::fabs (d.midi - sagTruth (d.time, t0, t1)));
    bool uniform = ! n.drift.empty();
    for (size_t k = 0; k < n.drift.size(); ++k) uniform = uniform && n.drift[k].time == n.drift[0].time + (double) k * kDriftStep;
    const float meanSag = 62.0f - 0.3f * 2.0f / (float) kPi;
    std::printf ("  drift: %zu points every %.0f ms, max error vs the true sag (inner part) %.2f c (vibrato is +-40 c); centre %.2f c from the mean of the sag; vibrato %.1f c @ %.2f Hz\n",
                 n.drift.size(), kDriftStep * 1e3, maxErr, 100.0 * (n.originalCentre - meanSag), n.vibratoDepthCents, n.vibratoRateHz);
    CHECK (uniform && n.drift.front().time == n.curve.front().time && n.drift.back().time >= n.curve.back().time - 1e-9, "uniform drift grid");
    CHECK (maxErr <= 4.0, "drift follows the sag, ignores vibrato (%.2f c)", maxErr);
    CHECK (std::fabs (n.originalCentre - meanSag) <= 0.05f, "centre");
    CHECK (std::fabs (n.vibratoDepthCents - 40) <= 4 && std::fabs (n.vibratoRateHz - 5.5f) <= 0.1f, "vibrato depth/rate");

    // edits
    const uint32_t id = n.id;
    CHECK (s.setModulation (id, 0.0f) && s.findNote (id)->state == NoteState::Manual && s.findNote (id)->editedPitch == n.originalCentre,
           "setModulation makes an Auto note Manual at its centre");
    s.setEditedPitch (id, 64.0f);
    auto worst = [&] (auto expected) {
        const Note& m = *s.findNote (id);
        double w = 0;
        for (const PitchPoint& p : m.curve)
            if (p.time > t0 + 0.1 && p.time < t1 - 0.1) w = std::max (w, 100.0 * std::fabs (m.mapPitch (p.time, p.midi) - expected (p.time)));
        return w;
    };
    const double eFlatVib = worst ([&] (double t) { return 64.0f + sagTruth (t, t0, t1) - n.originalCentre; });
    s.setModulation (id, 1.0f); s.setDrift (id, 0.0f);
    const double eNoDrift = worst ([&] (double t) { return 64.0f + vibT (t); });
    s.setModulation (id, 2.0f); s.setDrift (id, 1.0f);
    const double eDouble = worst ([&] (double t) { return 64.0f + sagTruth (t, t0, t1) - n.originalCentre + 2.0f * vibT (t); });
    std::printf ("  mapPitch max error: mod 0/drift 1 (sag kept, vibrato gone) %.1f c; mod 1/drift 0 (vibrato kept, sag gone) %.1f c; mod 2/drift 1 (vibrato doubled) %.1f c  (input noise 3 c rms)\n",
                 eFlatVib, eNoDrift, eDouble);
    CHECK (eFlatVib <= 6 && eNoDrift <= 14 && eDouble <= 25, "modulation / drift scaling");
    s.setModulation (id, 5.0f); s.setDrift (id, -1.0f);
    CHECK (s.findNote (id)->modScale == 2.0f && s.findNote (id)->driftScale == 0.0f, "scales clamped to 0..2");
    s.setFlatten (id, 0.25f);
    CHECK (s.findNote (id)->modScale == 0.75f && s.findNote (id)->driftScale == 0.75f, "setFlatten sets both scales to 1 - f");
    CHECK (! s.setModulation (12345, 1.0f) && ! s.setDrift (id, NAN), "invalid id / value refused");

    // realtime override == mapPitch, for random scales, times (also outside the drift curve) and pitches
    std::mt19937 r2 (9);
    std::uniform_real_distribution<float> U (0, 1);
    long hits = 0, mismatches = 0; double maxDiff = 0;
    for (int combo = 0; combo < 20; ++combo)
    {
        s.setModulation (id, 2.0f * U (r2)); s.setDrift (id, 2.0f * U (r2)); s.setEditedPitch (id, 60.0f + 4.0f * U (r2));
        h.pump();
        const Note& m = *s.findNote (id);
        for (int k = 0; k < 5000; ++k)
        {
            const double t = m.start - 0.005 + (m.end - m.start + 0.01) * (double) U (r2);
            const float d = 61.5f + 1.2f * U (r2);
            float tg = 0;
            if (! h.overrideTarget (t, d, tg)) continue;
            ++hits;
            const float mp = m.mapPitch (t, d);
            maxDiff = std::max (maxDiff, (double) std::fabs (tg - mp));
            if (tg != mp) ++mismatches;
        }
    }
    std::printf ("  override vs mapPitch: %ld lookups hit, %ld not bit-identical, max diff %.2g semitones\n", hits, mismatches, maxDiff);
    CHECK (hits > 50000 && maxDiff <= 1e-5, "override agrees with mapPitch");
    // bypass / auto
    s.setState (id, NoteState::Bypass); h.pump();
    float tg = 0;
    CHECK (s.findNote (id)->mapPitch (2.5, 62.3f) == 62.3f && h.overrideTarget (2.5, 62.3f, tg) && tg == 62.3f, "bypass: sung");
    s.resetNote (id); h.pump();
    CHECK (s.findNote (id)->mapPitch (2.5, 62.3f) == 62.3f && ! h.overrideTarget (2.5, 62.3f, tg) && s.findNote (id)->modScale == 1.0f, "auto: sung, no override");
    // re-segmentation keeps the scales
    s.setModulation (id, 0.3f); s.setDrift (id, 1.7f);
    s.resegmentAll();
    const Note* m = s.findNote (id);
    CHECK (m && m->modScale == 0.3f && m->driftScale == 1.7f && m->state == NoteState::Manual, "scales survive re-segmentation");
}

// ===========================================================================================
//  Waveform capture
// ===========================================================================================
struct Peak { float mn, mx; };
using PeakMap = std::map<int64_t, Peak>;

static std::vector<float> makeSignal (size_t n, double sr, unsigned seed, float gain)
{
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, 0.02f);
    std::vector<float> x (n);
    for (size_t i = 0; i < n; ++i)
    {
        const double t = (double) i / sr;
        const double env = 0.5 + 0.5 * std::sin (2 * kPi * 0.7 * t);
        x[i] = gain * (float) (env * (0.6 * std::sin (2 * kPi * 220 * t) + 0.2 * std::sin (2 * kPi * 1250 * t))) + gain * nd (rng);
        if ((i / 4410) % 7 == 3) x[i] *= 0.001f;   // quiet stretches
    }
    return x;
}

// offline 1 ms peaks of samples [n0, n0 + x.size()) at absolute sample index n0, quantised like the session
static PeakMap offlinePeaks (const std::vector<float>& x, long n0, double sr)
{
    PeakMap m;
    for (size_t i = 0; i < x.size(); ++i)
    {
        const int64_t k = waveBinOf ((double) ((long) i + n0) / sr);
        auto it = m.find (k);
        if (it == m.end()) m[k] = { x[i], x[i] };
        else { it->second.mn = std::min (it->second.mn, x[i]); it->second.mx = std::max (it->second.mx, x[i]); }
    }
    for (auto& [k, p] : m) p = { decodeLevel (encodeLevel (p.mn)), decodeLevel (encodeLevel (p.mx)) };
    return m;
}

// feeds x (first sample at absolute index n0) through NoteHooks::onInputAudio in random block sizes
static void captureAudio (NoteHooks& h, const std::vector<float>& x, long n0, double sr, unsigned seed)
{
    std::mt19937 rng (seed);
    h.captureArmed = true;
    size_t pos = 0; int blocks = 0;
    while (pos < x.size())
    {
        size_t bs = rng() % 10 == 0 ? 1 + rng() % 5 : 1 + rng() % 2048;
        bs = std::min (bs, x.size() - pos);
        tlAudio = true;
        h.onInputAudio ((double) ((long) pos + n0) / sr, x.data() + pos, (int) bs, sr);
        tlAudio = false;
        pos += bs;
        if (++blocks % 9 == 0) h.pump();
    }
    h.captureArmed = false;
    tlAudio = true;
    h.onInputAudio ((double) ((long) pos + n0) / sr, nullptr, 0, sr);   // transport stop: emit the last bin
    tlAudio = false;
    h.pump (true);
}

// reference for waveform(): aggregate the expected peaks with the same overlap rule
static void refQuery (const PeakMap& m, double t0, double t1, int bins, std::vector<std::pair<float, float>>& out)
{
    out.assign ((size_t) bins, { 0.0f, 0.0f });
    for (int j = 0; j < bins; ++j)
    {
        const double a = t0 + (t1 - t0) * (double) j / bins, b = t0 + (t1 - t0) * (double) (j + 1) / bins;
        const int64_t ka = waveBinOf (a);
        int64_t kb = (int64_t) std::ceil (b * 1000.0 - 1e-6) - 1; if (kb < ka) kb = ka;
        bool any = false; float mn = 0, mx = 0;
        for (auto it = m.lower_bound (ka); it != m.end() && it->first <= kb; ++it)
        {
            if (! any) { mn = it->second.mn; mx = it->second.mx; any = true; }
            else { mn = std::min (mn, it->second.mn); mx = std::max (mx, it->second.mx); }
        }
        if (any) out[(size_t) j] = { mn, mx };
    }
}

static size_t compareQuery (const NoteSession& s, const PeakMap& m, double t0, double t1, int bins)
{
    std::vector<std::pair<float, float>> got, want;
    s.waveform (t0, t1, bins, got);
    refQuery (m, t0, t1, bins, want);
    size_t bad = 0;
    for (size_t j = 0; j < want.size(); ++j) if (got[j] != want[j]) ++bad;
    return bad + (got.size() != want.size() ? 1000000 : 0);
}

static void testWaveform()
{
    std::printf ("[waveform capture]\n");
    const long allocs0 = gAudioAllocs.load();
    for (double sr : { 44100.0, 48000.0 })
    {
        NoteHooks h;
        const long n0 = (long) (10.0 * sr) + 123;           // starts mid-bin
        const auto x = makeSignal ((size_t) (3.0 * sr), sr, 1, 0.8f);
        captureAudio (h, x, n0, sr, 2);
        PeakMap ref = offlinePeaks (x, n0, sr);
        NoteSession& s = h.session();
        const double ta = (double) ref.begin()->first / 1000.0, tb = (double) (ref.rbegin()->first + 1) / 1000.0;
        const int nb = (int) (ref.rbegin()->first - ref.begin()->first + 1);
        const size_t bad = compareQuery (s, ref, ta, tb, nb);
        std::printf ("  %.0f Hz, 3 s in random blocks (1..2048 samples): %zu bins captured (offline %zu), %zu differ at 1 bin/ms\n", sr, s.waveformBinCount(), ref.size(), bad);
        CHECK (s.waveformBinCount() == ref.size() && bad == 0, "block-wise capture == offline peaks");
        double e0, e1;
        CHECK (s.waveformExtent (e0, e1) && e0 == ta && std::fabs (e1 - tb) < 1e-12, "extent");

        // zoom levels (also across the capture edges and into empty time)
        size_t zb = 0;
        zb += compareQuery (s, ref, 9.5, 13.5, 37);              // ~108 ms per bin
        zb += compareQuery (s, ref, 10.3, 12.8, 1000);           // 2.5 ms per bin
        zb += compareQuery (s, ref, 11.0, 11.02, 2000);          // 100 bins per ms
        zb += compareQuery (s, ref, 10.00037, 10.01937, 333);    // unaligned
        zb += compareQuery (s, ref, 9.99, 10.01, 77);            // capture start inside
        zb += compareQuery (s, ref, 20.0, 21.0, 50);             // nothing captured
        std::printf ("  queries at 6 zoom levels (108 ms/bin .. 100 bins/ms, unaligned, edges, empty): %zu bins differ from the reference\n", zb);
        CHECK (zb == 0, "zoom queries");

        // punch-in: a second take over [11.0005, 11.5) s with a quieter, different signal
        const long p0 = (long) (11.0005 * sr), p1 = (long) (11.5 * sr);
        const auto y = makeSignal ((size_t) (p1 - p0), sr, 7, 0.05f);
        captureAudio (h, y, p0, sr, 3);
        const PeakMap ref2 = offlinePeaks (y, p0, sr);
        PeakMap expect = ref;
        for (auto it = expect.begin(); it != expect.end();)
            it = (it->first >= ref2.begin()->first && it->first <= ref2.rbegin()->first) ? expect.erase (it) : std::next (it);
        for (const auto& kv : ref2) expect[kv.first] = kv.second;
        const size_t bad2 = compareQuery (s, expect, ta, tb, nb);
        std::printf ("  punch-in take 11.0005..11.5 s: %zu bins differ from (old outside + new inside)\n", bad2);
        CHECK (bad2 == 0 && s.waveformBinCount() == expect.size(), "punch-in replaces the range");

        // serialization round trip
        const std::string blob = s.serialize();
        NoteSession t;
        CHECK (t.deserialize (blob) && t.serialize() == blob && compareQuery (t, expect, ta, tb, nb) == 0 && t.waveformBinCount() == s.waveformBinCount(),
               "waveform survives serialize/deserialize");
        // delete a range
        t.deleteRange (12.0, 12.5);
        for (auto it = expect.begin(); it != expect.end();) it = (it->first >= 12000 && it->first < 12500) ? expect.erase (it) : std::next (it);
        CHECK (compareQuery (t, expect, ta, tb, nb) == 0, "deleteRange clears the waveform");
        // disarmed: nothing is captured
        const size_t before = s.waveformBinCount();
        h.captureArmed = false;
        h.onInputAudio (30.0, x.data(), 4096, sr);
        h.pump();
        CHECK (s.waveformBinCount() == before, "no capture while disarmed");
    }
    CHECK (gAudioAllocs.load() == allocs0, "onInputAudio does not allocate");

    // 10 minutes: storage size and full-view query speed
    {
        NoteSession s;
        std::mt19937 rng (3);
        std::uniform_real_distribution<float> U (0, 1);
        std::vector<WaveBin> bins;
        for (int64_t k = 0; k < 600000; ++k)
        {
            const float a = 0.5f * U (rng) * (float) (0.5 + 0.5 * std::sin ((double) k * 0.001));
            bins.push_back ({ k, -a * U (rng), a * U (rng) });
        }
        const size_t empty = s.serialize().size();
        for (size_t i = 0; i < bins.size(); i += 33) s.addWaveform (bins.data() + i, std::min<size_t> (33, bins.size() - i));
        const std::string blob = s.serialize();
        std::vector<std::pair<float, float>> out;
        double a = nowSec();
        for (int r = 0; r < 10; ++r) s.waveform (0.0, 600.0, 2000, out);
        double b = nowSec();
        for (int r = 0; r < 10; ++r) s.waveform (300.0, 310.0, 2000, out);
        double c = nowSec();
        std::printf ("  10 min of waveform: %zu bins -> %.2f MB serialized; query 10 min -> 2000 bins %.2f ms, 10 s -> 2000 bins %.2f ms\n",
                     s.waveformBinCount(), (double) (blob.size() - empty) / 1048576.0, (b - a) * 100, (c - b) * 100);
        CHECK (s.waveformBinCount() == 600000 && blob.size() - empty < 1300000, "10 min waveform size");
    }
}

// ===========================================================================================
//  Amplitudes
// ===========================================================================================
static void testAmplitude()
{
    std::printf ("[amplitude envelope]\n");
    const double t0 = 1.0, t1 = 2.0, hop = 256.0 / 48000.0;
    auto ampA = [&] (double t) { return 0.05f + 0.45f * (float) ((t - t0) / (t1 - t0)); };   // crescendo
    auto ampB = [&] (double t) { return 0.40f - 0.38f * (float) ((t - t0) / (t1 - t0)); };   // decrescendo
    std::mt19937 rng (6);
    std::normal_distribution<float> nd (0.0f, 0.03f);
    std::vector<CaptureFrame> fr;
    for (double t = t0; t < t1; t += hop)
    {
        CaptureFrame f; f.time = t; f.count = 2;
        const bool swap = rng() & 1;   // voice order in the frame is arbitrary
        f.midi[swap ? 1 : 0] = 60.0f + nd (rng); f.amp[swap ? 1 : 0] = ampA (t);
        f.midi[swap ? 0 : 1] = 67.0f + nd (rng); f.amp[swap ? 0 : 1] = ampB (t);
        fr.push_back (f);
    }
    NoteHooks h;
    captureVia (h, fr);
    const NoteSession& s = h.session();
    CHECK (s.notes().size() == 2, "two notes (%zu)", s.notes().size());
    if (s.notes().size() != 2) return;
    double worst = 0;
    for (const Note& n : s.notes())
    {
        const bool isA = n.originalCentre < 63;
        for (double t = t0 + 0.02; t < t1 - 0.02; t += 0.013)
        {
            const float want = isA ? ampA (t) : ampB (t), got = s.noteEnvelope (n, t);
            worst = std::max (worst, (double) std::fabs (got / want - 1.0f));
        }
        const float peakWant = isA ? ampA (t1) : ampB (t0);
        CHECK (std::fabs (n.peakAmp / peakWant - 1.0f) < 0.06f, "peakAmp %.3f want %.3f", n.peakAmp, peakWant);
        bool driftAmp = true;
        for (const PitchPoint& d : n.drift) driftAmp = driftAmp && std::fabs (d.amp - s.noteEnvelope (n, std::min (d.time, n.end - 1e-9))) < 1e-6f;
        CHECK (driftAmp, "drift points carry the envelope");
        CHECK (s.noteEnvelope (n, n.start - 0.01) == 0.0f && s.noteEnvelope (n, n.end) == 0.0f, "0 outside the note");
    }
    std::printf ("  2-voice chord, crescendo + decrescendo: max envelope error %.1f%% (8-bit log quantisation: 0.72 dB steps)\n", worst * 100);
    CHECK (worst < 0.05, "per-note envelopes");

    // loud parts weigh more in the centre: 62.0 -> 62.2 linearly while the level rises 0.01 -> 1
    {
        std::vector<CaptureFrame> f2;
        for (double t = 5.0; t < 6.0; t += 128.0 / 44100.0)
        {
            CaptureFrame f; f.time = t; f.count = 1; const float u = (float) (t - 5.0);
            f.midi[0] = 62.0f + 0.2f * u; f.amp[0] = 0.01f + 0.99f * u;
            f2.push_back (f);
        }
        NoteHooks h2;
        captureVia (h2, f2);
        const auto& ns = h2.session().notes();
        const float want = 62.0f + 0.2f * (0.5f * 0.01f + 0.99f / 3.0f) / (0.01f + 0.99f / 2.0f);
        CHECK (ns.size() == 1 && std::fabs (ns[0].originalCentre - want) < 0.01f, "amplitude-weighted centre %.3f want %.3f (unweighted 62.100)",
               ns.empty() ? 0.0f : ns[0].originalCentre, want);
        if (! ns.empty()) std::printf ("  rising pitch under a crescendo: centre %.3f (amplitude-weighted truth %.3f, unweighted 62.100)\n", ns[0].originalCentre, want);
    }

    // no amplitudes reported (nullptr): envelope falls back to the captured waveform
    {
        NoteHooks h3;
        std::vector<CaptureFrame> f3;
        for (double t = 3.0; t < 3.6; t += 128.0 / 44100.0) { CaptureFrame f; f.time = t; f.count = 1; f.midi[0] = 57.0f; f3.push_back (f); }
        h3.captureArmed = true;
        for (const CaptureFrame& f : f3) h3.onDetected (f.time, f.midi, nullptr, f.count);
        h3.captureArmed = false; h3.pump (true);
        const double sr = 44100.0;
        std::vector<float> x ((size_t) (0.8 * sr));
        for (size_t i = 0; i < x.size(); ++i) x[i] = 0.3f * (float) std::sin (2 * kPi * 220.0 * (double) i / sr);
        captureAudio (h3, x, (long) (2.9 * sr), sr, 4);
        const auto& ns = h3.session().notes();
        CHECK (ns.size() == 1 && ns[0].peakAmp == 0.0f, "no amplitudes -> peakAmp 0");
        if (ns.size() == 1)
        {
            const float e = h3.session().noteEnvelope (ns[0], 3.3);
            CHECK (std::fabs (e / 0.3f - 1.0f) < 0.05f, "waveform fallback envelope %.3f", e);
        }
    }
}

// ===========================================================================================
//  Loading v1 sessions
// ===========================================================================================
struct V1Writer
{
    std::string s;
    void u8 (uint8_t v) { s.push_back ((char) v); }
    void var (uint64_t v) { while (v >= 0x80) { u8 ((uint8_t) (v | 0x80)); v >>= 7; } u8 ((uint8_t) v); }
    void svar (int64_t v) { var (((uint64_t) v << 1) ^ (uint64_t) (v >> 63)); }
    void f64 (double d) { uint64_t v; std::memcpy (&v, &d, 8); for (int i = 0; i < 8; ++i) u8 ((uint8_t) (v >> (8 * i))); }
    void f32 (float f) { uint32_t v; std::memcpy (&v, &f, 4); for (int i = 0; i < 4; ++i) u8 ((uint8_t) (v >> (8 * i))); }
};

// Writes a session in the v1 format (what the previous version of NoteSession produced).
static std::string encodeV1 (const NoteSession& s, const std::vector<float>& flatten)
{
    V1Writer w;
    for (char c : { 'P', 'T', 'N', 'S' }) w.u8 ((uint8_t) c);
    w.u8 (1);
    const auto& fr = s.frames();
    w.var (fr.size());
    int64_t pt = 0; int32_t pq[CaptureFrame::kMaxVoices] {};
    for (const CaptureFrame& f : fr)
    {
        const int64_t tq = std::llround (f.time * 1e6); w.svar (tq - pt); pt = tq;
        w.u8 ((uint8_t) f.count);
        for (int k = 0; k < f.count; ++k) { const int32_t q = (int32_t) std::lround (f.midi[k] * 256.0f); w.svar (q - pq[k]); pq[k] = q; }
    }
    uint32_t maxId = 0;
    for (const Note& n : s.notes()) maxId = std::max (maxId, n.id);
    w.var (maxId + 1);
    w.var (s.notes().size());
    for (size_t i = 0; i < s.notes().size(); ++i)
    {
        const Note& n = s.notes()[i];
        w.var (n.id); w.var ((uint64_t) n.voice); w.f64 (n.start); w.f64 (n.end);
        w.f32 (n.originalCentre - 0.01f);   // the old centre estimate (slightly different): recomputed on load
        w.f32 (n.editedPitch); w.f32 (flatten[i]); w.u8 ((uint8_t) n.state);
        std::vector<uint64_t> refs; size_t prev = 0;
        for (const PitchPoint& p : n.curve)
        {
            size_t k = s.firstFrameAtOrAfter (p.time);
            int slot = -1;
            for (; slot < 0; ++k) for (int sl = 0; sl < fr[k].count; ++sl) if (fr[k].midi[sl] == p.midi) { slot = sl; break; }
            --k;
            refs.push_back (((uint64_t) (k - prev) << 3) | (uint64_t) slot); prev = k;
        }
        w.var (refs.size()); for (uint64_t r : refs) w.var (r);
    }
    w.u8 (0); w.f64 (0); w.f64 (0);
    return w.s;
}

static void testV1Load()
{
    std::printf ("[loading v1 sessions]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));   // no amplitudes, like v1
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    std::vector<float> flatten (s.notes().size(), 0.0f);
    s.setEditedPitch (s.notes()[1].id, 63.0f);
    s.setFlatten (s.notes()[2].id, 0.25f); flatten[2] = 0.25f;
    s.setEditedPitch (s.notes()[5].id, 65.0f); s.setFlatten (s.notes()[5].id, 1.0f); flatten[5] = 1.0f;
    s.setState (s.notes()[6].id, NoteState::Bypass);
    const std::string v1 = encodeV1 (s, flatten);
    NoteSession t;
    CHECK (t.deserialize (v1), "v1 accepted");
    bool same = t.notes().size() == s.notes().size();
    for (size_t i = 0; same && i < s.notes().size(); ++i)
    {
        const Note& a = s.notes()[i]; const Note& b = t.notes()[i];
        same = a.id == b.id && a.state == b.state && a.editedPitch == b.editedPitch && a.modScale == b.modScale && a.driftScale == b.driftScale
               && a.originalCentre == b.originalCentre && a.stableStart == b.stableStart && a.stableEnd == b.stableEnd
               && a.drift.size() == b.drift.size() && a.vibratoDepthCents == b.vibratoDepthCents && a.curve.size() == b.curve.size();
        for (size_t k = 0; same && k < a.drift.size(); ++k) same = a.drift[k].time == b.drift[k].time && a.drift[k].midi == b.drift[k].midi;
    }
    CHECK (same, "v1: flatten -> scales, analysis recomputed from the frames (identical to a fresh analysis)");
    CHECK (t.notes().size() == 8 && t.notes()[2].modScale == 0.75f && t.notes()[5].driftScale == 0.0f && ! t.notes()[0].drift.empty(), "v1 field mapping");
    const std::string v2 = t.serialize();
    NoteSession u;
    CHECK (v2[4] == 4 && u.deserialize (v2) && u.serialize() == v2, "re-saved as v4 (current version)");
    std::printf ("  v1 %zu bytes -> v2 %zu bytes (adds stable range, drift curve, vibrato, amplitudes)\n", v1.size(), v2.size());
}


// ===========================================================================================
//  Melodyne-style note separation, detail, through-line, macros
// ===========================================================================================
// One sung line: pitch(t) and amp(t), sampled every hop with 3 c noise.
template <typename PitchFn, typename AmpFn>
static std::vector<CaptureFrame> sungLine (double t0, double t1, double hop, unsigned seed, PitchFn pitch, AmpFn amp)
{
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, 0.03f);
    std::vector<CaptureFrame> out;
    for (long i = 0;; ++i)
    {
        const double t = t0 + (double) i * hop;
        if (t >= t1) break;
        const float a = amp (t);
        if (! (a > 0.0f)) continue;   // unvoiced
        CaptureFrame f; f.time = t; f.count = 1; f.midi[0] = pitch (t) + nd (rng); f.amp[0] = a;
        out.push_back (f);
    }
    return out;
}

static size_t captureInto (NoteSession& s, const std::vector<CaptureFrame>& fr)
{
    s.addFrames (fr.data(), fr.size());
    s.endTake();
    s.segmentPending();
    return s.notes().size();
}

// held 62 for 1.2 s that sags by `sag` semitones between 1.5 and 1.5 + len s (25 ms ramps)
static float sagPitch (double t, float sag, double len, float vib)
{
    const double a = 1.5, b = 1.5 + len, r = 0.025;
    double u = 0.0;
    if (t > a - r && t < a + r) u = (t - (a - r)) / (2 * r);
    else if (t >= a + r && t <= b - r) u = 1.0;
    else if (t > b - r && t < b + r) u = 1.0 - (t - (b - r)) / (2 * r);
    return 62.0f - sag * (float) u + vib * (float) std::sin (2 * kPi * 5.5 * (t - 1.0));
}

static std::string notesStr (const NoteSession& s)
{
    std::string r;
    char b[64];
    for (const Note& n : s.notes()) { std::snprintf (b, sizeof b, " %.2f@%.3f-%.3f", n.originalCentre, n.start, n.end); r += b; }
    return r;
}

static void testSeparation()
{
    std::printf ("[Melodyne-style separation: vibrato, plateaus, syllables, detail]\n");
    const double hop = 128.0 / 44100.0;
    auto flatAmp = [] (double) { return 0.2f; };
    // wide vibrato stays one note
    for (int k = 0; k < 6; ++k)
    {
        const float depth = k % 2 ? 0.8f : 0.6f;
        const double hp = k >= 4 ? 256.0 / 48000.0 : hop;
        const float ph = 1.1f * (float) k;
        for (float detail : { 0.5f, 1.0f })
        {
            SegmentationConfig cfg; cfg.detail = detail;
            NoteSession s (cfg);
            captureInto (s, sungLine (1.0, 2.4, hp, 20 + (unsigned) k, [&] (double t) { return 62.0f + depth * (float) std::sin (2 * kPi * 5.5 * (t - 1.0) + ph); }, flatAmp));
            const bool one = s.notes().size() == 1 && std::fabs (s.notes()[0].originalCentre - 62.0f) < 0.05f;
            if (detail == 0.5f) CHECK (one, "+-%.0f c vibrato @5.5 Hz, phase %.1f, detail 0.5: one note (%zu:%s)", depth * 100, ph, s.notes().size(), notesStr (s).c_str());
            else if (k < 2) std::printf ("  +-%.0f c vibrato @5.5 Hz at detail 1.0: %zu note(s)\n", depth * 100, s.notes().size());
            if (detail == 1.0f && k < 2) CHECK (one, "vibrato at detail 1 (%zu)", s.notes().size());
        }
    }
    // a held note that sags 45 c for 200 ms: 3 notes at detail 0.5 (62 | 61.55 | 62), 1 at detail 0
    {
        NoteSession s;
        const auto fr = sungLine (1.0, 2.2, hop, 31, [] (double t) { return sagPitch (t, 0.45f, 0.2, 0.0f); }, flatAmp);
        captureInto (s, fr);
        const size_t n5 = s.notes().size();
        std::printf ("  45 c sag for 200 ms, detail 0.5:%s\n", notesStr (s).c_str());
        CHECK (n5 >= 2 && n5 <= 3, "sag -> 2..3 notes at detail 0.5 (%zu)", n5);
        bool sagNote = false;
        for (const Note& n : s.notes())
            if (std::fabs (n.originalCentre - 61.55f) < 0.08f && n.start > 1.42 && n.start < 1.55 && n.end > 1.65 && n.end < 1.78) sagNote = true;
        CHECK (sagNote, "the sag is a note of its own at 61.55 (%s)", notesStr (s).c_str());
        s.setDetail (0.0f);
        CHECK (s.detail() == 0.0f && s.notes().size() == 1, "detail 0: one note (%zu)", s.notes().size());
        s.setDetail (0.5f);
        CHECK (s.notes().size() == n5, "back to detail 0.5 (%zu)", s.notes().size());
        // shorter / smaller sags
        for (float sag : { 0.25f, 0.35f, 0.45f, 0.6f })
            for (double len : { 0.1, 0.15, 0.3 })
            {
                std::printf ("    sag %.0f c x %.0f ms:", sag * 100, len * 1000);
                for (float d : { 0.0f, 0.5f, 1.0f })
                {
                    SegmentationConfig cfg; cfg.detail = d;
                    NoteSession q (cfg);
                    std::printf (" detail %.1f -> %zu", d, captureInto (q, sungLine (1.0, 2.2, hop, 32, [&] (double t) { return sagPitch (t, sag, len, 0.0f); }, flatAmp)));
                }
                std::printf ("\n");
            }
        // with +-30 c vibrato on top, a 300 ms sag
        NoteSession v;
        captureInto (v, sungLine (1.0, 2.2, hop, 33, [] (double t) { return sagPitch (t, 0.5f, 0.3, 0.3f); }, flatAmp));
        std::printf ("  50 c sag for 300 ms under +-30 c vibrato, detail 0.5:%s\n", notesStr (v).c_str());
        CHECK (v.notes().size() >= 2 && v.notes().size() <= 3, "sag under vibrato -> 2..3 notes (%zu)", v.notes().size());
    }
    // a slow linear drift of 40 c over 0.8 s is drift, not a new note
    {
        NoteSession s;
        captureInto (s, sungLine (1.0, 1.8, hop, 34, [] (double t) { return 62.0f - 0.4f * (float) (t - 1.0) / 0.8f; }, flatAmp));
        CHECK (s.notes().size() == 1, "slow drift stays one note (%zu)", s.notes().size());
    }
    // same pitch, two syllables: a 12 dB amplitude dip between them (voiced throughout)
    for (int variant = 0; variant < 2; ++variant)
    {
        const float dipDb = variant == 0 ? 12.0f : 3.0f;
        auto amp = [&] (double t) {
            const double x = (t - 1.45) / 0.05;   // raised cosine valley, 100 ms wide
            const double v = std::fabs (x) < 1.0 ? 0.5 * (1.0 + std::cos (kPi * x)) : 0.0;
            return 0.25f * (float) std::pow (10.0, -dipDb * v / 20.0) * (float) std::min (1.0, (t - 1.0) / 0.03);
        };
        NoteSession s;
        captureInto (s, sungLine (1.0, 1.9, hop, 40, [] (double t) { return 60.0f + 0.2f * (float) std::sin (2 * kPi * 5.0 * (t - 1.0)); }, amp));
        if (variant == 0)
        {
            std::printf ("  repeated note with a 12 dB dip:%s\n", notesStr (s).c_str());
            CHECK (s.notes().size() == 2 && std::fabs (s.notes()[0].end - 1.45) < 0.02 && std::fabs (s.notes()[0].originalCentre - s.notes()[1].originalCentre) < 0.05f,
                   "12 dB dip splits the repeated note at the valley (%zu:%s)", s.notes().size(), notesStr (s).c_str());
        }
        else CHECK (s.notes().size() == 1, "3 dB dip does not split (%zu)", s.notes().size());
    }
    // the reference melody gets finer at detail 1 and stays 8 notes at 0 / 0.5
    {
        const double T0 = 10.0;
        NoteSession s;
        captureInto (s, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
        const size_t n5 = s.notes().size();
        s.setDetail (0.0f); const size_t n0 = s.notes().size();
        s.setDetail (1.0f); const size_t n1 = s.notes().size();
        std::printf ("  reference melody: detail 0 -> %zu, 0.5 -> %zu, 1 -> %zu notes\n", n0, n5, n1);
        CHECK (n5 == 8 && n0 == 8 && n1 >= 8, "detail on the melody");
    }
    // effectiveConfig
    {
        SegmentationConfig c;
        const SegmentationConfig e = effectiveConfig (c);
        CHECK (e.splitSemis == c.splitSemis && e.minNoteLength == c.minNoteLength && e.plateauSemis == c.plateauSemis && e.ampDipDb == c.ampDipDb, "detail 0.5 = config as written");
        c.detail = 1.0f; const SegmentationConfig f = effectiveConfig (c);
        c.detail = 0.0f; const SegmentationConfig g = effectiveConfig (c);
        CHECK (f.plateauSemis < e.plateauSemis && g.plateauSemis > e.plateauSemis && f.ampDipDb < e.ampDipDb && g.splitSemis > e.splitSemis, "detail scales the thresholds");
    }
}

static void testDetailEdits()
{
    std::printf ("[setDetail keeps edits]\n");
    const double hop = 128.0 / 44100.0;
    auto flatAmp = [] (double) { return 0.2f; };
    // coarse note edited, then re-segmented finer: every piece keeps the edit and sounds the same
    {
        SegmentationConfig cfg; cfg.detail = 0.0f;
        NoteSession s (cfg);
        captureInto (s, sungLine (1.0, 2.2, hop, 31, [] (double t) { return sagPitch (t, 0.45f, 0.2, 0.0f); }, flatAmp));
        CHECK (s.notes().size() == 1, "one coarse note");
        if (s.notes().size() != 1) return;
        const Note o = s.notes()[0];
        s.setEditedPitch (o.id, o.originalCentre + 2.0f);
        s.setModulation (o.id, 0.5f);
        const Note oe = *s.findNote (o.id);
        s.setDetail (0.5f);
        bool allManual = s.notes().size() >= 2, sameSound = true, idKept = false;
        double worst = 0;
        for (const Note& n : s.notes())
        {
            allManual = allManual && n.state == NoteState::Manual && n.modScale == 0.5f && n.driftScale == 1.0f
                        && std::fabs ((n.editedPitch - n.originalCentre) - (oe.editedPitch - oe.originalCentre)) < 1e-4f;
            idKept = idKept || n.id == o.id;
            for (const PitchPoint& p : n.curve)
                if (p.time > n.stableStart + 0.03 && p.time < n.stableEnd - 0.03)
                    worst = std::max (worst, 100.0 * std::fabs (n.mapPitch (p.time, p.midi) - oe.mapPitch (p.time, p.midi)));
        }
        sameSound = worst < 6.0;
        std::printf ("  coarse edit (+2 st, modulation 0.5) -> %zu notes at detail 0.5, all Manual: %s, max sound difference in the stable parts %.1f c\n",
                     s.notes().size(), allManual ? "yes" : "no", worst);
        CHECK (allManual && idKept, "edit mapped onto every finer note, id kept");
        CHECK (sameSound, "finer notes sound like the edited coarse note (%.1f c)", worst);
        // flatten the middle (sag) note only, then go coarse: the big note's edit wins (majority)
        s.setDetail (0.0f);
        CHECK (s.notes().size() == 1 && s.notes()[0].state == NoteState::Manual && s.notes()[0].id == o.id
               && std::fabs (s.notes()[0].editedPitch - oe.editedPitch) < 0.02f && s.notes()[0].modScale == 0.5f, "back to coarse: edit restored");
    }
    // bypass / flatten on the melody, then finer and coarser
    {
        const double T0 = 10.0;
        NoteSession s;
        captureInto (s, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
        if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
        const Note n4 = s.notes()[4], n7 = s.notes()[7], n1 = s.notes()[1];
        s.setState (n4.id, NoteState::Bypass);
        s.setFlatten (n7.id, 1.0f); s.setEditedPitch (n7.id, 59.0f);
        s.setEditedPitch (n1.id, 63.0f);
        for (float d : { 1.0f, 0.0f, 0.5f })
        {
            s.setDetail (d);
            bool ok = true; int bypass = 0, manual = 0;
            for (const Note& n : s.notes())
            {
                const double mid = 0.5 * (n.start + n.end);
                const bool in4 = mid > n4.start && mid < n4.end, in7 = mid > n7.start && mid < n7.end, in1 = mid > n1.start && mid < n1.end;
                if (n.state == NoteState::Bypass) ++bypass;
                if (n.state == NoteState::Manual) ++manual;
                if (in4) ok = ok && n.state == NoteState::Bypass;
                else if (in7) ok = ok && n.state == NoteState::Manual && n.modScale == 0.0f && n.driftScale == 0.0f && n.editedPitch == 59.0f;
                else if (in1) ok = ok && n.state == NoteState::Manual && std::fabs (n.editedPitch - (63.0f + n.originalCentre - n1.originalCentre)) < 1e-4f;
                else ok = ok && n.state == NoteState::Auto;
            }
            std::printf ("  melody at detail %.1f: %zu notes, %d bypass, %d manual\n", d, s.notes().size(), bypass, manual);
            CHECK (ok && bypass >= 1, "edits follow the notes at detail %.1f", d);
        }
        CHECK (s.findNote (n4.id) && s.findNote (n7.id) && s.findNote (n1.id), "ids survive a round trip through other details");
    }
}

static void testDetailSerialize()
{
    std::printf ("[serialization v3: frames + detail]\n");
    const double hop = 128.0 / 44100.0;
    NoteSession s;
    captureInto (s, sungLine (1.0, 2.2, hop, 31, [] (double t) { return sagPitch (t, 0.45f, 0.2, 0.0f); }, [] (double) { return 0.2f; }));
    captureInto (s, render ({ melody (3.0) }, 3.0, 6.7, hop, 7));
    s.setDetail (0.8f);
    s.setEditedPitch (s.notes()[1].id, 64.0f);
    const std::string a = s.serialize();
    NoteSession t;
    CHECK (a[4] == 4 && t.deserialize (a) && t.detail() == 0.8f && sameNotes (s, t) && t.serialize() == a, "v4 round trip keeps frames, notes and detail");
    // the loaded session re-segments from its own frames
    NoteSession u = t;
    u.setDetail (0.5f); t.setDetail (0.5f); s.setDetail (0.5f);
    CHECK (sameNotes (s, t), "re-segmenting the loaded session gives the same notes");
    // v2 data (no detail) still loads, with the default detail
    // (v4 appends: var nFx = 0, var nCoverage = 0 here -> 2 bytes)
    std::string v3 = a.substr (0, a.size() - 2); v3[4] = 3;
    NoteSession v3s, aRef;
    aRef.deserialize (a);
    CHECK (v3s.deserialize (v3) && v3s.detail() == 0.8f && sameNotes (v3s, aRef), "v3 data (no tool edits) still loads");
    std::string v2 = v3.substr (0, v3.size() - 4); v2[4] = 2;
    NoteSession w, ref;
    ref.deserialize (a);
    CHECK (w.deserialize (v2) && w.detail() == 0.5f && sameNotes (w, ref), "v2 data (no detail) loads with the default detail, notes as stored");
    std::string bad = a; bad[bad.size() - 3] = (char) 0x7f;   // detail out of range / NaN
    NoteSession x;
    CHECK (! x.deserialize (bad), "bad detail rejected");
    std::printf ("  %zu frames + %zu notes -> %zu bytes\n", s.frames().size(), s.notes().size(), a.size());
}

static void testThroughLine()
{
    std::printf ("[through-line: voiceTrack / editedTrack]\n");
    const double hop = 128.0 / 44100.0;
    // 60 -> 62 legato (30 ms glide), then 150 ms of silence, then 64
    Voice v { { 1.0, 1.4, 60, 0.2f, 5.5f, 0 }, { 1.4, 1.8, 62, 0.2f, 5.5f, 1 }, { 1.95, 2.4, 64, 0.2f, 5.5f, 2 } };
    NoteSession s;
    captureInto (s, render ({ v }, 1.0, 2.4, hop, 12));
    CHECK (s.notes().size() == 3, "3 notes (%zu)", s.notes().size());
    if (s.notes().size() != 3) return;
    std::vector<PitchPoint> tr;
    s.voiceTrack (0, 0.0, 10.0, tr);
    size_t breaks = 0, pts = 0; double maxJump = 0, breakT = 0;
    for (size_t i = 0; i < tr.size(); ++i)
    {
        if (NoteSession::isTrackBreak (tr[i])) { ++breaks; breakT = tr[i].time; continue; }
        ++pts;
        if (i > 0 && ! NoteSession::isTrackBreak (tr[i - 1]) && tr[i].time < 1.85) maxJump = std::max (maxJump, (double) std::fabs (tr[i].midi - tr[i - 1].midi));
    }
    size_t curvePts = 0;
    for (const Note& n : s.notes()) curvePts += n.curve.size();
    std::printf ("  %zu points, %zu break(s) (at %.3f s), max step across the legato transition %.2f st\n", pts, breaks, breakT, maxJump);
    CHECK (pts == curvePts && breaks == 1 && breakT > 1.8 && breakT < 1.95, "one break, in the silence");
    CHECK (maxJump < 0.3, "continuous across the legato transition (%.2f)", maxJump);
    CHECK (! NoteSession::isTrackBreak (tr.front()) && ! NoteSession::isTrackBreak (tr.back()), "no break at the ends");
    std::vector<PitchPoint> part;
    s.voiceTrack (0, 1.3, 1.5, part);
    CHECK (! part.empty() && part.front().time >= 1.3 && part.back().time <= 1.5, "range query");
    // edited line: unedited -> sung; second note +2 st -> connected smoothly
    std::vector<PitchPoint> ed;
    s.editedTrack (0, 0.0, 10.0, ed);
    bool same = ed.size() == tr.size();
    for (size_t i = 0; same && i < ed.size(); ++i) same = NoteSession::isTrackBreak (ed[i]) ? NoteSession::isTrackBreak (tr[i]) : ed[i].midi == tr[i].midi;
    CHECK (same, "no edits: editedTrack == voiceTrack");
    const Note b = s.notes()[1];
    s.setEditedPitch (b.id, b.originalCentre + 2.0f);
    s.editedTrack (0, 0.0, 10.0, ed);
    double inB = 0, inA = 0, jump = 0;
    const Note& a = s.notes()[0];
    for (size_t i = 0; i < ed.size(); ++i)
    {
        if (NoteSession::isTrackBreak (ed[i])) continue;
        const double t = ed[i].time;
        if (t > b.stableStart + 0.16 && t < b.stableEnd) inB = std::max (inB, (double) std::fabs (ed[i].midi - (tr[i].midi + 2.0f)));
        if (t > a.stableStart && t < a.stableEnd - 0.16) inA = std::max (inA, (double) std::fabs (ed[i].midi - tr[i].midi));
        if (i > 0 && ! NoteSession::isTrackBreak (ed[i - 1]) && t < 1.85) jump = std::max (jump, (double) std::fabs (ed[i].midi - ed[i - 1].midi));
    }
    std::printf ("  edited +2 st: inside the edited note %.4f st off, inside its neighbour %.4f st off, max step %.2f st\n", inB, inA, jump);
    CHECK (inB < 1e-4 && inA < 1e-4, "editedTrack follows mapPitch inside the notes");
    CHECK (jump < 0.4, "edited line stays connected (%.2f st per point)", jump);
}

static void testMacros()
{
    std::printf ("[macros: correct pitch centre / drift]\n");
    NoteSession s;
    const double hop = 128.0 / 44100.0;
    Voice v { { 1.0, 1.5, 60.3f, 0.0f, 5, 0, 0.1f }, { 1.6, 2.1, 63.8f, 0.0f, 5, 0 }, { 2.2, 2.7, 65.4f, 0.0f, 5, 0 } };
    captureInto (s, render ({ v }, 1.0, 2.7, hop, 3));
    CHECK (s.notes().size() == 3, "3 notes");
    if (s.notes().size() != 3) return;
    const uint32_t a = s.notes()[0].id, b = s.notes()[1].id, c = s.notes()[2].id;
    const float ca = s.notes()[0].originalCentre, cb = s.notes()[1].originalCentre;
    s.setState (c, NoteState::Bypass);
    CHECK (s.correctPitchCentre ({ a, b, c, 999 }, 0.5f) == 2, "two notes changed (bypass and unknown skipped)");
    CHECK (std::fabs (s.findNote (a)->editedPitch - (ca + 0.5f * (60.0f - ca))) < 1e-4f && s.findNote (a)->state == NoteState::Manual
           && std::fabs (s.findNote (b)->editedPitch - (cb + 0.5f * (64.0f - cb))) < 1e-4f && s.findNote (c)->state == NoteState::Bypass, "50%% toward the semitone");
    s.correctPitchCentre ({ a, b }, 1.0f);
    CHECK (s.findNote (a)->editedPitch == 60.0f && s.findNote (b)->editedPitch == 64.0f, "100%% on the grid");
    s.correctPitchCentre ({ b }, 1.0f, [] (float m) { return 2.0f * std::round (m / 2.0f) + 1.0f; });   // odd semitones only
    CHECK (std::fabs (s.findNote (b)->editedPitch - 65.0f) < 1e-5f || std::fabs (s.findNote (b)->editedPitch - 63.0f) < 1e-5f, "custom snap");
    CHECK (s.correctPitchDrift ({ a }, 0.5f) == 1 && s.findNote (a)->driftScale == 0.5f, "drift 50%%");
    s.correctPitchDrift ({ a }, 1.0f);
    CHECK (s.findNote (a)->driftScale == 0.0f && s.findNote (a)->modScale == 1.0f, "drift removed, modulation untouched");
    s.resetNote (b);
    s.correctPitchDrift ({ b }, 0.25f);
    CHECK (s.findNote (b)->state == NoteState::Manual && s.findNote (b)->editedPitch == s.findNote (b)->originalCentre && s.findNote (b)->driftScale == 0.75f, "drift on an Auto note makes it Manual at its centre");
}

static void testConcurrency()
{
    std::printf ("[concurrency: audio thread (pitch + waveform capture, overrides) vs edits/publish/queries]\n");
    NoteHooks h (1 << 14);
    {   // seed with material so there is something to edit
        const double hop = 256.0 / 48000.0;
        captureVia (h, render (chordVoices (0.0), 0.0, 2.0, hop, 3));
    }
    std::atomic<bool> stop { false };
    std::atomic<long> calls { 0 }, hits { 0 };
    std::thread audio ([&] {
        tlAudio = true;
        const double hop = 256.0 / 48000.0;
        double t = 0.0;
        float m[3];
        const float amps[3] = { 0.3f, 0.2f, 0.1f };
        float blk[256];
        uint32_t lcg = 1;
        long n = 0, hit = 0;
        while (! stop.load (std::memory_order_relaxed))
        {
            // loop the first 2 s of the timeline (recapture = punch-in over and over)
            t += hop; if (t > 2.0) t = 0.0;
            m[0] = 48 + 0.1f * (float) std::sin (t * 30); m[1] = 52.2f; m[2] = 55.0f + 0.3f * (float) std::sin (t * 37);
            h.onDetected (t, m, amps, 3);
            // the matching 256 input samples, split into up to three blocks of random size
            for (int i = 0; i < 256; ++i) blk[i] = 0.5f * (float) std::sin ((t + i / 48000.0) * 2000.0);
            int done = 0;
            while (done < 256)
            {
                lcg = lcg * 1664525u + 1013904223u;
                const int bs = std::min (256 - done, 1 + (int) ((lcg >> 8) % 200));
                h.onInputAudio (t + done / 48000.0, blk + done, bs, 48000.0);
                done += bs;
            }
            float tg;
            for (int v = 0; v < 3; ++v) { if (h.overrideTarget (t, m[v], tg)) ++hit; ++n; }
        }
        calls = n; hits = hit;
        tlAudio = false;
    });
    std::mt19937 rng (3);
    size_t freed = 0, published = 0, edits = 0, waveNonZero = 0;
    double envSum = 0.0;
    const double tEnd = nowSec() + 1.5;
    int iter = 0;
    while (nowSec() < tEnd)
    {
        ++iter;
        h.captureArmed = (iter / 50) % 2 == 0;
        const auto r = h.pump ((iter % 7) == 0);
        freed += r.tablesFreed; published += r.published ? 1 : 0;
        NoteSession& s = h.session();
        if (! s.notes().empty())
        {
            const Note& n = s.notes()[rng() % s.notes().size()];
            const uint32_t id = n.id;
            switch (rng() % 9)
            {
                case 0: s.setEditedPitch (id, n.originalCentre + (float) (rng() % 5) - 2); break;
                case 1: s.setState (id, NoteState::Bypass); break;
                case 2: s.setFlatten (id, 0.5f); break;
                case 3: { const uint32_t r2 = s.split (id, 0.5 * (n.start + n.end)); if (r2 && rng() % 2) s.merge (id, r2); break; }
                case 4: s.resetNote (id); break;
                case 5: s.setModulation (id, (float) (rng() % 5) * 0.5f); break;
                case 6: s.setDrift (id, (float) (rng() % 5) * 0.5f); break;
                case 7: { std::vector<std::pair<float, float>> wf; s.waveform (0.0, 2.0, 400, wf); waveNonZero += wf[200].second > 0.0f; envSum += s.noteEnvelope (n, 0.5 * (n.start + n.end)); break; }
                default: s.publish(); ++published; break;
            }
            ++edits;
        }
        std::this_thread::sleep_for (std::chrono::microseconds (500));
    }
    stop = true;
    audio.join();
    h.pump (true);
    freed += h.store().collectGarbage();
    std::printf ("  %ld lookups (%ld overrides), %zu edits, %zu publishes, %zu tables freed, %zu retired left, %llu frames / %llu wave bins dropped, %zu waveform bins stored, audio-thread allocations %ld\n",
                 calls.load(), hits.load(), edits, published, freed, h.store().retiredCount(), (unsigned long long) h.droppedFrames(),
                 (unsigned long long) h.droppedWaveBins(), h.session().waveformBinCount(), gAudioAllocs.load());
    CHECK (calls.load() > 10000 && published > 100 && freed > 50, "activity");
    CHECK (h.session().waveformBinCount() > 1000 && waveNonZero > 0 && envSum > 0.0, "waveform captured and queried concurrently");
    CHECK (gAudioAllocs.load() == 0, "no allocation on the audio thread");
    CHECK (h.store().retiredCount() == 0, "all retired tables freed");
}

static void testSpeed()
{
    std::printf ("[lookup speed, 5000 notes]\n");
    std::mt19937 rng (8);
    std::uniform_real_distribution<float> U (0, 1);
    std::vector<Voice> vs (3);
    for (int v = 0; v < 3; ++v)
    {
        double t = 0; float p = 50 + 7.0f * (float) v;
        for (int k = 0; k < 1667; ++k)
        {
            const double d = 0.15 + 0.3 * U (rng);
            vs[(size_t) v].push_back ({ t, t + d, p, 0.3f * U (rng), 5, 6 * U (rng), 0 });
            t += d + 0.05; // short gap -> clean separation
            p += U (rng) < 0.5f ? 2.0f : -2.0f;
        }
    }
    double tmax = 0;
    for (auto& v : vs) tmax = std::max (tmax, v.back().t1);
    auto fr = render (vs, 0, tmax, 256.0 / 48000.0, 2);
    NoteHooks h;
    double t0 = nowSec();
    h.session().addFrames (fr.data(), fr.size());
    h.session().segmentPending();
    double t1 = nowSec();
    NoteSession& s = h.session();
    for (size_t i = 0; i < s.notes().size(); ++i)
        if (i % 3 == 0)
        {
            const uint32_t id = s.notes()[i].id;
            s.setEditedPitch (id, s.notes()[i].originalCentre + 1); s.setModulation (id, 0.5f); s.setDrift (id, 0.25f);
        }
        else if (i % 3 == 1) s.setState (s.notes()[i].id, NoteState::Bypass);
    double t2 = nowSec();
    h.pump();
    double t3 = nowSec();
    std::printf ("  %zu notes from %zu frames (segmentation + analysis %.0f ms), table build+publish %.2f ms, %zu segments, drift pool %zu samples (%.0f KB)\n",
                 s.notes().size(), fr.size(), (t1 - t0) * 1e3, (t3 - t2) * 1e3, h.store().current()->bounds.size(),
                 h.store().current()->driftPool.size(), (double) h.store().current()->driftPool.size() * 4.0 / 1024.0);
    CHECK (s.notes().size() >= 4900 && s.notes().size() <= 5100, "about 5000 notes (%zu)", s.notes().size());
    const size_t Q = 1 << 20;
    std::vector<double> qt (Q); std::vector<float> qp (Q);
    for (size_t i = 0; i < Q; ++i)
    {
        const Note& n = s.notes()[rng() % s.notes().size()];
        qt[i] = n.start + (n.end - n.start) * U (rng);
        qp[i] = n.originalCentre + (U (rng) - 0.5f);
    }
    long hit = 0; float sink = 0;
    const polytune::PitchHooks& ph = h;
    double best = 1e9;
    for (int rep = 0; rep < 5; ++rep)
    {
        double a = nowSec();
        for (size_t i = 0; i < Q; ++i) { float tg; if (ph.overrideTarget (qt[i], qp[i], tg)) { ++hit; sink += tg; } }
        double b = nowSec();
        best = std::min (best, (b - a) / (double) Q * 1e9);
    }
    std::printf ("  overrideTarget via PitchHooks*, random times: %.1f ns/call (best of 5 x %zu), hit rate %.0f%% (sink %g)\n", best, Q, 100.0 * (double) hit / (5.0 * (double) Q), (double) sink);
    // playback order: time advances one hop per frame, 3 voices per frame
    {
        const double hp = 256.0 / 48000.0;
        const size_t F = (size_t) (s.notes().back().end / hp);
        double bestSeq = 1e9; long h2 = 0;
        for (int rep = 0; rep < 5; ++rep)
        {
            double a = nowSec();
            for (size_t f = 0; f < F; ++f)
            {
                const double tq = (double) f * hp;
                for (int v = 0; v < 3; ++v) { float tg; if (ph.overrideTarget (tq, 50.0f + 7.0f * (float) v + (float) (f & 7) * 0.1f, tg)) { ++h2; sink += tg; } }
            }
            double b = nowSec();
            bestSeq = std::min (bestSeq, (b - a) / (double) (3 * F) * 1e9);
        }
        std::printf ("  overrideTarget in playback order (%zu frames x 3 voices): %.1f ns/call\n", F, bestSeq);
    }
    {
        const OverrideTable* tb = h.store().current();
        double a = nowSec(); long h3 = 0;
        for (size_t i = 0; i < Q; ++i) { float tg; if (tb->lookup (qt[i], qp[i], tg)) { ++h3; sink += tg; } }
        double b = nowSec();
        std::printf ("  OverrideTable::lookup alone (no reader counter, no virtual call), random: %.1f ns/call (%ld)\n", (b - a) / (double) Q * 1e9, h3);
    }
    CHECK (best < 500, "fast lookup");
}

// ===========================================================================================
//  Tool edits (amplitude, fades, formant, transition, tilt, vibrato, draw, octave), leveling,
//  undo/redo, AUTO CAPTURE, shifting / importing, off-pitch, phrases, MIDI export
// ===========================================================================================
static Note plainCopy (const Note& n) { Note c = n; c.fx = NoteFx {}; c.fx.octave = n.fx.octave; c.drawn.clear(); return c; }

static void testLevelEditsTable()
{
    std::printf ("[tool edits: amplitude / mute / fades / formant via noteExtras]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const Note n2 = s.notes()[2], n5 = s.notes()[5];
    const double mid = 0.5 * (n2.start + n2.end);
    float f = 9, g = 9, tg = 0;
    CHECK (! h.noteExtras (mid, n2.originalCentre, f, g), "no edits -> no extras");
    s.setGainDb (n2.id, -6.0f); h.pump();
    CHECK (h.noteExtras (mid, n2.originalCentre + 0.2f, f, g) && f == 0.0f && std::fabs (g - std::pow (10.0f, -0.3f)) < 1e-6f,
           "gain -6 dB on an auto note (%.4f)", g);
    CHECK (! h.overrideTarget (mid, n2.originalCentre, tg) && s.findNote (n2.id)->state == NoteState::Auto, "a level edit keeps the note auto-tuned");
    CHECK (! h.noteExtras (mid, n2.originalCentre + 3.0f, f, g), "another pitch at that time does not get the note's gain");
    CHECK (h.noteExtras (mid, NAN, f, g) && std::fabs (g - std::pow (10.0f, -0.3f)) < 1e-6f, "unvoiced input inside the note gets its gain");
    s.setFormant (n2.id, 3.0f); h.pump();
    CHECK (h.noteExtras (mid, n2.originalCentre, f, g) && f == 3.0f, "formant +3 st");
    s.setFades (n2.id, 0.1f, 0.2f); h.pump();
    CHECK (h.noteExtras (n2.start + 0.05, n2.originalCentre, f, g) && std::fabs (g - std::pow (10.0f, -0.3f) * (float) std::sin (kPi / 4)) < 1e-5f,
           "fade-in: equal power half way (%.4f)", g);
    CHECK (h.noteExtras (n2.end - 0.05, n2.originalCentre, f, g) && std::fabs (g - std::pow (10.0f, -0.3f) * (float) std::sin (kPi / 2 * 0.25)) < 1e-5f,
           "fade-out (%.4f)", g);
    s.setFades (n2.id, 10.0f, -1.0f);
    CHECK (std::fabs (s.findNote (n2.id)->fx.fadeIn - 0.5f * (float) n2.length()) < 1e-6f && s.findNote (n2.id)->fx.fadeOut == 0.0f, "fades clamped to half the note");
    s.setFades (n2.id, 0.0f, 0.0f);
    s.setMuted (n2.id, true); h.pump();
    CHECK (h.noteExtras (mid, n2.originalCentre, f, g) && g == 0.0f, "muted -> gain 0");
    CHECK (h.overrideOnly().noteExtras (mid, n2.originalCentre, f, g) && g == 0.0f, "overrideOnly() forwards noteExtras (preview path)");
    h.overridesEnabled = false;
    CHECK (! h.noteExtras (mid, n2.originalCentre, f, g), "EDITS OFF disables extras");
    h.overridesEnabled = true;
    CHECK (s.setGainDb (n5.id, 100.0f) && s.findNote (n5.id)->fx.gainDb == 24.0f && ! s.setGainDb (n5.id, NAN) && ! s.setGainDb (99999, 0.0f), "gain clamp / invalid");
    s.resetNote (n2.id); h.pump();
    CHECK (s.findNote (n2.id)->fx.isDefault() && ! h.noteExtras (mid, n2.originalCentre, f, g), "RESET clears tool edits");
    // audio thread: no allocation
    s.setGainDb (n2.id, -3.0f); h.pump();
    const long before = gAudioAllocs.load();
    tlAudio = true;
    float acc = 0;
    for (int i = 0; i < 1000; ++i) { h.noteExtras (T0 + i * 0.0037, 62.0f, f, g); h.noteExtras (T0 + i * 0.0037, NAN, f, g); acc += g; }
    tlAudio = false;
    CHECK (gAudioAllocs.load() == before, "noteExtras allocates nothing (%f)", acc);
}

static void testPitchTools()
{
    std::printf ("[tool edits: transition / tilt / vibrato / draw]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const uint32_t id1 = s.notes()[1].id, id4 = s.notes()[4].id;
    s.setEditedPitch (id1, 63.0f); h.pump();
    Note n1 = *s.findNote (id1);
    const float d = n1.originalCentre + 0.1f;
    auto plain = [&] (double t) { return plainCopy (*s.findNote (id1)).mapPitch (t, d); };
    float tg = 0;
    // transition in over 100 ms
    CHECK (s.setTransition (id1, 0.1f, 0.0f, 0.0f), "set transition");
    CHECK (s.findNote (id4)->state == NoteState::Auto, "other notes untouched");
    h.pump();
    const double tA = n1.start + 0.05;
    CHECK (h.overrideTarget (tA, d, tg) && std::fabs (tg - (d + 0.5f * (plain (tA) - d))) < 1e-5f, "S-curve transition: half way at 50%% (%.4f vs %.4f)", tg, plain (tA));
    CHECK (h.overrideTarget (n1.start + 0.0001, d, tg) && std::fabs (tg - d) < 0.01f, "starts at the sung pitch");
    CHECK (h.overrideTarget (n1.start + 0.15, d, tg) && std::fabs (tg - plain (n1.start + 0.15)) < 1e-5f, "reaches the edit after the transition");
    s.setTransition (id1, 0.1f, 0.0f, 1.0f); h.pump();
    CHECK (h.overrideTarget (tA, d, tg) && std::fabs (tg - (d + 0.875f * (plain (tA) - d))) < 1e-5f, "steep shape: 87.5%% at half time");
    s.setTransition (id1, 0.0f, 0.08f, 0.0f); h.pump();
    CHECK (h.overrideTarget (n1.end - 0.04, d, tg) && std::fabs (tg - (d + 0.5f * (plain (n1.end - 0.04) - d))) < 1e-5f, "transition out");
    s.setTransition (id1, 0.0f, 0.0f, 0.0f);
    // tilt 2 st/s around the middle
    const double mid = 0.5 * (n1.start + n1.end);
    s.setTilt (id1, 2.0f, mid); h.pump();
    CHECK (h.overrideTarget (mid + 0.1, d, tg) && std::fabs (tg - (plain (mid + 0.1) + 0.2f)) < 1e-5f
           && h.overrideTarget (mid, d, tg) && std::fabs (tg - plain (mid)) < 1e-5f, "tilt: +0.2 st 100 ms after the anchor, 0 at it");
    s.setTilt (id1, 0.0f, mid);
    // added vibrato 50 cents @ 5 Hz
    s.setVibrato (id1, 1.0f, 50.0f, 5.0f); h.pump();
    {
        const double t = n1.start + 0.175;
        const float want = plain (t) + 0.5f * (float) std::sin (2.0 * kPi * 5.0 * 0.175);
        CHECK (h.overrideTarget (t, d, tg) && std::fabs (tg - want) < 1e-4f, "added vibrato (%.4f vs %.4f)", tg, want);
    }
    s.setVibrato (id1, 1.0f, 0.0f, 5.5f);
    // natural vibrato rate x0.5 on the wide-vibrato note
    s.setVibrato (id4, 0.5f, 0.0f, 5.5f); h.pump();
    {
        const Note n4 = *s.findNote (id4);
        CHECK (n4.state == NoteState::Manual && n4.editedPitch == n4.originalCentre && n4.vibratoDepthCents > 50.0f, "vibrato edit makes the note Manual at its centre (depth %.0fc)", n4.vibratoDepthCents);
        const double t = 0.5 * (n4.stableStart + n4.stableEnd);
        const float dd = n4.originalCentre + 0.37f;
        const float want = n4.editedPitch + n4.slowAt (t) + n4.vibratoDepthCents * 0.01f * (float) std::sin (2.0 * kPi * n4.vibratoRateHz * 0.5 * (t - n4.stableStart));
        CHECK (h.overrideTarget (t, dd, tg) && std::fabs (tg - want) < 1e-4f, "vibrato resynthesised at half rate (%.4f vs %.4f)", tg, want);
    }
    // draw a line 65 -> 66 over the middle of note 1
    const double da = n1.start + 0.05, db = n1.start + 0.25;
    CHECK (s.drawPitch (id1, da, 65.0f, db, 66.0f), "draw");
    h.pump();
    CHECK (h.overrideTarget (n1.start + 0.15, d, tg) && std::fabs (tg - 65.5f) < 0.01f, "drawn curve is followed (%.4f)", tg);
    CHECK (h.overrideTarget (n1.start + 0.28, d, tg) && std::fabs (tg - plain (n1.start + 0.28)) < 1e-5f, "outside the drawn range: the edit");
    s.drawPitch (id1, n1.start + 0.25, 66.0f, n1.start + 0.27, 67.0f); h.pump();
    CHECK (h.overrideTarget (n1.start + 0.15, d, tg) && std::fabs (tg - 65.5f) < 0.01f && h.overrideTarget (n1.start + 0.262, d, tg) && std::fabs (tg - 66.6f) < 0.05f,
           "a second stroke extends the curve, the first part stays (%.3f)", tg);
    CHECK (s.findNote (id1)->drawn.size() >= 20 && std::fabs (s.findNote (id1)->drawn.front().time / kDriftStep - std::round (s.findNote (id1)->drawn.front().time / kDriftStep)) < 1e-6,
           "drawn on the absolute 10 ms grid");
    // table and Note::mapPitch agree with everything on
    s.setTransition (id1, 0.05f, 0.05f, 0.3f); s.setTilt (id1, -1.0f, mid); s.setVibrato (id1, 1.0f, 30.0f, 6.0f); h.pump();
    {
        const Note nn = *s.findNote (id1);
        double worst = 0;
        for (double t = nn.start; t < nn.end; t += 0.003)
        {
            float x = 0;
            if (h.overrideTarget (t, d, x)) worst = std::max (worst, (double) std::fabs (x - nn.mapPitch (t, d)));
            else worst = 1e9;
        }
        CHECK (worst < 1e-5, "realtime table == Note::mapPitch with all tools on (%.2g)", worst);
    }
    CHECK (s.clearDrawn (id1) && s.findNote (id1)->drawn.empty(), "clear drawn");
    // split keeps the tool edits on the right halves
    s.setFades (id4, 0.05f, 0.05f);
    const Note before4 = *s.findNote (id4);
    const uint32_t r4 = s.split (id4, 0.5 * (before4.start + before4.end));
    CHECK (r4 != 0 && s.findNote (id4)->fx.fadeIn == 0.05f && s.findNote (id4)->fx.fadeOut == 0.0f && s.findNote (r4)->fx.fadeIn == 0.0f
           && s.findNote (r4)->fx.fadeOut == 0.05f && s.findNote (r4)->fx.vibRateScale == 0.5f, "split: fade-in left, fade-out right, other edits both");
    CHECK (s.merge (id4, r4) && s.findNote (id4)->fx.fadeIn == 0.05f && s.findNote (id4)->fx.fadeOut == 0.05f, "merge: fades from both ends");
}

static void testOctaveFix()
{
    std::printf ("[fix octave]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const Note o = s.notes()[3];
    CHECK (s.fixOctave (o.id, 12) && ! s.fixOctave (o.id, 7), "fix +12 (7 rejected)");
    const Note* n = s.findNote (o.id);
    CHECK (n->originalCentre == o.originalCentre + 12.0f && n->curve.front().midi == o.curve.front().midi + 12.0f && n->fx.octave == 12
           && n->editedPitch == o.editedPitch + 12.0f, "curve and centre move up an octave");
    s.setEditedPitch (o.id, 77.0f); h.pump();
    const double mid = 0.5 * (o.start + o.end);
    float tg = 0;
    const float d = o.originalCentre + 0.15f;   // the engines still detect the low octave
    CHECK (h.overrideTarget (mid, d, tg) && std::fabs (tg - (65.0f + d - o.originalCentre)) < 2e-4f, "matched in the detected octave, target in it (%.4f)", tg);
    CHECK (! h.overrideTarget (mid, o.originalCentre + 12.0f, tg), "the corrected octave is not what the engines see");
    // round trip and re-segmentation keep the fix
    const std::string a = s.serialize();
    NoteSession t;
    CHECK (t.deserialize (a) && sameNotes (s, t) && t.serialize() == a, "octave fix survives save / load (curve refs rebuilt)");
    t.setDetail (0.7f);
    bool found = false;
    for (const Note& q : t.notes())
        if (q.start < mid && q.end > mid && q.fx.octave == 12 && std::fabs (q.originalCentre - (o.originalCentre + 12.0f)) < 0.2f && q.editedPitch > 76.5f) found = true;
    CHECK (found, "re-segmentation keeps the octave fix and the edit");
    CHECK (s.fixOctave (o.id, -12) && s.findNote (o.id)->fx.octave == 0 && s.findNote (o.id)->originalCentre == o.originalCentre, "fix back");
    CHECK (NoteSession::noteConfidence (o) > 0.5f, "confidence of a clean note (%.2f)", NoteSession::noteConfidence (o));
}

static void testSerializeV4()
{
    std::printf ("[serialization v4: tool edits + coverage]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    h.commitCoverage();
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const auto& ns = s.notes();
    s.setGainDb (ns[0].id, -4.5f); s.setMuted (ns[1].id, true); s.setFades (ns[2].id, 0.03f, 0.07f); s.setFormant (ns[3].id, -2.5f);
    s.setTransition (ns[4].id, 0.06f, 0.02f, 0.4f); s.setTilt (ns[5].id, 1.5f, ns[5].start + 0.1); s.setVibrato (ns[6].id, 1.3f, 20.0f, 4.0f);
    s.drawPitch (ns[7].id, ns[7].start + 0.1, 61.0f, ns[7].start + 0.3, 59.5f);
    s.fixOctave (ns[6].id, -12);
    CHECK (! s.coverage().empty() && s.isCovered (T0 + 1.0) && ! s.isCovered (T0 + 5.0), "coverage after a pass");
    const std::string a = s.serialize();
    NoteSession t;
    CHECK (a[4] == 4 && t.deserialize (a) && sameNotes (s, t) && t.serialize() == a && t.coverage() == s.coverage(), "v4 round trip: identical bytes, edits and coverage");
    bool rejected = true;
    for (size_t cut = a.size() - 40; cut < a.size(); ++cut) { NoteSession x; rejected = rejected && ! x.deserialize (a.substr (0, cut)); }
    CHECK (rejected, "truncated v4 tails rejected");
    std::printf ("  %zu bytes with tool edits\n", a.size());
}

static void testLeveling()
{
    std::printf ("[leveling]\n");
    NoteSession s;
    const double hop = 128.0 / 44100.0;
    captureInto (s, sungLine (1.0, 4.0, hop, 5, [] (double t) { return t < 2.0 ? 60.0f : (t < 3.0 ? 64.0f : 67.0f); },
                              [] (double t) { if ((t > 1.95 && t < 2.05) || (t > 2.95 && t < 3.05)) return 0.0f; return t < 2.0 ? 0.1f : (t < 3.0 ? 0.4f : 0.2f); }));
    CHECK (s.notes().size() == 3, "3 notes (%zu)", s.notes().size());
    if (s.notes().size() != 3) return;
    std::vector<uint32_t> ids;
    std::vector<float> L;
    for (const Note& n : s.notes()) { ids.push_back (n.id); L.push_back (NoteSession::noteLoudnessDb (n)); }
    CHECK (std::fabs (L[0] - 20.0f * std::log10 (0.1f)) < 0.5f && std::fabs (L[1] - 20.0f * std::log10 (0.4f)) < 0.5f, "loudness (%.2f, %.2f, %.2f dB)", L[0], L[1], L[2]);
    const float mean = (L[0] + L[1] + L[2]) / 3.0f;
    CHECK (s.levelNotes (ids, 0.5f) == 3, "level 50%%");
    for (size_t i = 0; i < 3; ++i)
        CHECK (std::fabs (s.findNote (ids[i])->fx.gainDb - 0.5f * (mean - L[i])) < 1e-4f, "half way to the mean (note %zu)", i);
    s.levelNotes (ids, 1.0f);
    float lo = 1e9f, hi = -1e9f;
    for (size_t i = 0; i < 3; ++i) { const float v = L[i] + s.findNote (ids[i])->fx.gainDb; lo = std::min (lo, v); hi = std::max (hi, v); }
    CHECK (hi - lo < 1e-3f && std::fabs (lo - mean) < 1e-3f, "100%%: all equally loud at the mean");
    CHECK (s.findNote (ids[0])->state == NoteState::Auto, "leveling keeps the pitch auto-tuned");
}

static void testUndo()
{
    std::printf ("[undo / redo]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    captureVia (h, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    NoteSession& s = h.session();
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    EditHistory hist;
    const std::string orig = s.serialize();
    const uint32_t a = s.notes()[1].id, b = s.notes()[2].id;
    hist.checkpoint (s); s.setEditedPitch (a, 63.0f);
    hist.checkpoint (s); s.setGainDb (b, -6.0f);
    hist.checkpoint (s); const uint32_t r = s.split (b, 0.5 * (s.findNote (b)->start + s.findNote (b)->end));
    hist.checkpoint (s); s.setDetail (0.9f);
    const std::string edited = s.serialize();
    CHECK (r != 0 && hist.undoSteps() == 4 && hist.canUndo (s) && ! hist.canRedo (s), "4 steps recorded");
    CHECK (hist.undo (s) && s.detail() == 0.5f && s.findNote (r) != nullptr, "undo detail change");
    CHECK (hist.undo (s) && s.findNote (r) == nullptr && s.notes().size() == 8, "undo split");
    CHECK (hist.undo (s) && s.findNote (b)->fx.gainDb == 0.0f, "undo gain");
    CHECK (hist.undo (s) && s.findNote (a)->state == NoteState::Auto && ! hist.undo (s), "undo pitch, then nothing left");
    { NoteSession o0; o0.deserialize (orig); CHECK (sameNotes (s, o0), "back to the original notes (ids are never reused)"); }
    CHECK (hist.redo (s) && hist.redo (s) && hist.redo (s) && hist.redo (s) && ! hist.redo (s) && s.serialize() == edited, "redo all 4, byte for byte");
    hist.undo (s);
    hist.checkpoint (s); s.setMuted (a, true);
    CHECK (! hist.canRedo (s), "a new edit clears redo");
    // a drag is one step; an unchanged drag none
    const size_t n0 = hist.undoSteps();
    hist.begin (s); for (int i = 0; i < 10; ++i) s.setEditedPitch (a, 60.0f + (float) i * 0.1f); hist.commit (s);
    hist.begin (s); hist.commit (s);
    CHECK (hist.undoSteps() == n0 + 1, "drag = one undo step");
    // new captured material clears the history
    captureVia (h, render ({ melody (T0 + 5) }, T0 + 5, T0 + 8.7, hop, 8));
    CHECK (! hist.canUndo (s) && ! hist.canRedo (s), "new capture clears undo history");
    hist.maxSteps = 3;
    for (int i = 0; i < 10; ++i) { hist.checkpoint (s); s.setGainDb (a, -1.0f * (float) i); }
    CHECK (hist.undoSteps() == 3, "history capped");
}

static void testAutoCapture()
{
    std::printf ("[auto capture]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteHooks h;
    h.autoCapture = true;
    auto play = [&] (const std::vector<CaptureFrame>& fr) {
        for (size_t i = 0; i < fr.size(); ++i) { h.onDetected (fr[i].time, fr[i].midi, fr[i].amp, fr[i].count); if (i % 12 == 11) h.pump(); }
        h.pump (true);
    };
    const auto pass1 = render ({ melody (T0) }, T0, T0 + 3.7, hop, 7);
    play (pass1);
    NoteSession& s = h.session();
    CHECK (s.notes().size() == 8, "first play records the notes (%zu)", s.notes().size());
    if (s.notes().size() != 8) return;
    CHECK (! h.coveredAt (T0 + 1.0), "pass not committed while it may continue");
    // edit, then the DAW loops back and plays the same part again (sung differently: +2 st)
    const uint32_t id = s.notes()[3].id;
    s.setEditedPitch (id, 66.0f); h.pump();
    const std::string before = s.serialize();
    Voice up = melody (T0); for (auto& n : up) n.c += 2.0f;
    const auto pass2 = render ({ up }, T0, T0 + 3.7, hop, 9);
    play (pass2);
    CHECK (h.coveredAt (T0 + 1.0) && h.coveredAt (T0 + 3.0) && ! h.coveredAt (T0 + 5.0), "first pass committed on the jump back");
    NoteSession cmp; cmp.deserialize (before);
    CHECK (sameNotes (s, cmp), "the loop leaves captured notes and edits alone");
    CHECK (h.audioBlockedAt (T0 + 1.0) && ! h.audioBlockedAt (T0 + 5.0), "stored audio is protected where covered");
    // new territory is recorded
    const auto pass3 = render ({ melody (T0 + 5) }, T0 + 5, T0 + 8.7, hop, 10);
    play (pass3);
    CHECK (s.notes().size() == 16 && s.findNote (id)->editedPitch == 66.0f, "a new section is added, the edit stays (%zu notes)", s.notes().size());
    // silence over an uncovered stretch does not re-segment
    h.commitCoverage();
    const uint64_t mr = s.materialRevision();
    std::vector<CaptureFrame> quiet;
    for (double t = T0 + 20; t < T0 + 21; t += hop) { CaptureFrame f; f.time = t; quiet.push_back (f); }
    play (quiet);
    CHECK (s.materialRevision() == mr && ! h.coveredAt (T0 + 20.5), "silence: no re-segmentation, stays uncovered");
    // CAPTURE (re-capture) replaces even covered material
    h.captureArmed = true;
    play (pass2);
    h.captureArmed = false;
    h.pump (true);
    bool movedUp = false;
    for (const Note& n : s.notes()) if (n.start >= T0 - 0.1 && n.start < T0 + 0.3 && std::fabs (n.originalCentre - 62.0f) < 0.2f) movedUp = true;
    CHECK (movedUp, "re-capture replaced the first section (first note now 62, was 60)");
    h.autoCapture = false;
    CHECK (h.audioBlockedAt (T0 + 50.0), "nothing stored with both captures off");
}

static void testShiftImport()
{
    std::printf ("[shift / import]\n");
    const double T0 = 10.0, hop = 128.0 / 44100.0;
    NoteSession s;
    captureInto (s, render ({ melody (T0) }, T0, T0 + 3.7, hop, 7));
    std::vector<WaveBin> bins;
    for (int64_t k = 10000; k < 13700; ++k) bins.push_back ({ k, -0.1f, 0.2f });
    s.addWaveform (bins.data(), bins.size()); s.endTake();
    s.addCoverage (T0, T0 + 3.7);
    if (s.notes().size() != 8) { CHECK (false, "need 8 notes"); return; }
    const uint32_t id = s.notes()[2].id;
    s.setEditedPitch (id, 65.0f); s.drawPitch (id, s.notes()[2].start + 0.1, 64.0f, s.notes()[2].start + 0.2, 64.5f);
    const Note o = *s.findNote (id);
    const size_t nf = s.frames().size();
    s.shiftRange (T0 - 0.1, T0 + 3.8, 0.25);
    const Note* n = s.findNote (id);
    double w0 = 0, w1 = 0;
    s.waveformExtent (w0, w1);
    CHECK (n != nullptr && std::fabs (n->start - (o.start + 0.25)) < 1e-9 && n->editedPitch == 65.0f && s.frames().size() == nf
           && std::fabs (s.frames().front().time - (T0 + 0.25)) < 1e-6 && std::fabs (w0 - 10.25) < 1e-9 && s.isCovered (T0 + 3.9) && ! s.isCovered (T0 + 0.1),
           "shift +250 ms moves frames, notes, edits, waveform, coverage");
    CHECK (n != nullptr && n->drawn.size() == o.drawn.size() && std::fabs (n->drawn.front().time - (o.drawn.front().time + 0.25)) < 1e-9, "drawn curve moves on its grid");
    NoteSession t;
    CHECK (t.deserialize (s.serialize()) && sameNotes (s, t), "shifted session round trips");
    s.shiftRange (T0 + 0.15, T0 + 3.95, -0.25);
    CHECK (s.findNote (id) && std::fabs (s.findNote (id)->start - o.start) < 1e-9 && s.frames().size() == nf, "shift back");
    // import: replaces the range, covers it whole, segments
    Voice up = melody (T0); for (auto& v : up) v.c += 1.0f;
    const auto fr = render ({ up }, T0, T0 + 3.7, hop, 3);
    s.importMaterial (T0, T0 + 3.7, fr, {});
    int ok = 0;
    for (const Note& q : s.notes()) for (const NSpec& v : up) if (std::fabs (q.start - v.t0) < 0.06 && std::fabs (q.originalCentre - v.c) < 0.1f) { ++ok; break; }
    CHECK (s.notes().size() == 8 && ok == 8 && s.isCovered (T0 + 1.55), "import: 8 new notes, the breath gap covered too (%zu, %d)", s.notes().size(), ok);
}

static bool readMidi (const std::string& f, int& ppq, long& uspq, std::vector<std::array<long, 4>>& notes, std::vector<std::array<long, 3>>& bends, int& rpnRange)
{
    auto be = [&] (size_t p, int n) { long v = 0; for (int i = 0; i < n; ++i) v = (v << 8) | (uint8_t) f[p + (size_t) i]; return v; };
    if (f.size() < 22 || f.compare (0, 4, "MThd") != 0 || be (4, 4) != 6 || be (8, 2) != 0 || be (10, 2) != 1) return false;
    ppq = (int) be (12, 2);
    if (f.compare (14, 4, "MTrk") != 0) return false;
    const size_t len = (size_t) be (18, 4), end = 22 + len;
    if (end != f.size()) return false;
    size_t p = 22; long tick = 0;
    while (p < end)
    {
        long d = 0; uint8_t b;
        do { b = (uint8_t) f[p++]; d = (d << 7) | (b & 0x7f); } while (b & 0x80);
        tick += d;
        b = (uint8_t) f[p];
        if (b == 0xFF)
        {
            const uint8_t ty = (uint8_t) f[p + 1]; const size_t l = (uint8_t) f[p + 2];
            if (ty == 0x51) uspq = be (p + 3, 3);
            p += 3 + l;
            if (ty == 0x2F) break;
            continue;
        }
        const int status = b; ++p;
        const int hi = status & 0xF0, ch = status & 0x0F;
        const int d1 = (uint8_t) f[p], d2 = (uint8_t) f[p + 1]; p += 2;
        if (hi == 0x90 && d2 > 0) notes.push_back ({ tick, -1, d1, d2 });
        else if (hi == 0x80 || (hi == 0x90 && d2 == 0)) { for (auto& n : notes) if (n[1] < 0 && n[2] == d1) { n[1] = tick; break; } }
        else if (hi == 0xE0) bends.push_back ({ tick, ch, d1 | (d2 << 7) });
        else if (hi == 0xB0 && d1 == 6) rpnRange = d2;
    }
    return p == end;
}

static void testToolsReportMidi()
{
    std::printf ("[off-pitch report, phrases, MIDI export]\n");
    NoteSession s;
    const double hop = 128.0 / 44100.0;
    Voice v { { 1.0, 1.5, 60.3f, 0.0f, 5, 0 }, { 1.6, 2.1, 62.0f, 0.0f, 5, 0 }, { 2.2, 2.7, 64.45f, 0.0f, 5, 0 }, { 3.5, 4.0, 64.9f, 0.0f, 5, 0 } };
    captureInto (s, render ({ v }, 1.0, 4.0, hop, 3, 1.0f));
    CHECK (s.notes().size() == 4, "4 notes");
    if (s.notes().size() != 4) return;
    const auto rep = offPitchNotes (s, {}, 2);
    CHECK (rep.size() == 2 && rep[0].id == s.notes()[2].id && rep[0].cents > 40 && rep[1].id == s.notes()[0].id && rep[1].cents > 25, "worst two: 64.45 (+45c), 60.3 (+30c)");
    const auto all = offPitchNotes (s, {});
    CHECK (all.size() == 4 && all[3].id == s.notes()[1].id && all[2].cents < -5, "all ranked, 62.0 last, 64.9 flat of 65 (%.1f)", all.size() == 4 ? all[2].cents : 0.0f);
    s.setEditedPitch (s.notes()[2].id, 64.0f);
    CHECK (offPitchNotes (s, {}, 1)[0].id == s.notes()[0].id, "an edited note is judged by its edited pitch");
    // phrases
    const auto ph = groupPhrases (s, {}, 0.3);
    CHECK (ph.size() == 2 && ph[0].ids.size() == 3 && ph[1].ids.size() == 1 && std::fabs (ph[1].start - s.notes()[3].start) < 1e-9, "phrases split at the 0.8 s gap");
    CHECK (groupPhrases (s, {}, 0.05).size() == 4 && groupPhrases (s, { s.notes()[1].id, s.notes()[2].id }, 0.3).size() == 1, "smaller gap / subset");
    // MIDI
    s.setMuted (s.notes()[3].id, true);
    MidiExportOptions mo; mo.bpm = 100.0; mo.ppq = 480; mo.pitchBend = true; mo.bendRange = 2;
    const auto mn = midiNotesFromSession (s, {}, [] (float m) { return std::round (m); }, mo);
    CHECK (mn.size() == 3 && mn[0].pitch == 60 && mn[1].pitch == 62 && mn[2].pitch == 64, "3 MIDI notes (muted left out), pitches 60 62 64");
    const std::string f = writeMidiFile (mn, mo);
    int ppq = 0, range = 0; long uspq = 0;
    std::vector<std::array<long, 4>> nn; std::vector<std::array<long, 3>> bb;
    const bool ok = readMidi (f, ppq, uspq, nn, bb, range);
    CHECK (ok && ppq == 480 && uspq == 600000 && range == 2, "valid SMF, tempo 100 bpm, bend range 2");
    CHECK (nn.size() == 3 && nn[0][2] == 60 && nn[2][2] == 64 && std::labs (nn[0][0] - std::lround (s.notes()[0].start * 100.0 / 60.0 * 480)) <= 1
           && std::labs (nn[0][1] - std::lround (s.notes()[0].end * 100.0 / 60.0 * 480)) <= 1, "note times in ticks from the song start");
    bool bendsOk = ! bb.empty();
    for (auto& e : bb) bendsOk = bendsOk && e[2] >= 0 && e[2] <= 16383;
    CHECK (bendsOk && std::labs (bb.front()[2] - 8192) < 820, "pitch bends present, near centre for an auto-tuned note");
    MidiExportOptions nb = mo; nb.pitchBend = false;
    std::vector<std::array<long, 4>> nn2; std::vector<std::array<long, 3>> bb2; int r2 = 0;
    CHECK (readMidi (writeMidiFile (midiNotesFromSession (s, {}, {}, nb), nb), ppq, uspq, nn2, bb2, r2) && bb2.empty() && nn2.size() == 3, "without pitch bend");
    CHECK (pitchBendValue (2.0f, 2) == 16383 && pitchBendValue (-2.0f, 2) == 0 && pitchBendValue (0.0f, 2) == 8192 && pitchBendValue (1.0f, 2) == 12288, "bend scaling");
}


// IMPORT AUDIO auto-align: where a live snippet sits inside the imported audio.
static void testAligner()
{
    std::printf ("aligner\n");
    using namespace polytune::notes;
    CHECK (alignDecimation (48000.0) == 12 && alignDecimation (44100.0) == 11 && alignDecimation (96000.0) == 24 && alignDecimation (2000.0) == 1, "decimation factors");
    {
        const float x[] = { 1, 3, 5, 7, 9 };
        const auto d = decimateForAlign (x, 5, 2);
        CHECK (d.size() == 2 && d[0] == 2.0f && d[1] == 6.0f, "box decimation drops the partial block");
    }
    // a "vocal-like" reference: noise-excited resonances with a slowly moving pitch, 20 s at 48 kHz
    const double sr = 48000.0;
    std::vector<float> full ((size_t) (20.0 * sr));
    std::mt19937 rng (7);
    std::normal_distribution<float> nd (0.0f, 1.0f);
    double ph = 0.0, lp = 0.0;
    for (size_t i = 0; i < full.size(); ++i)
    {
        const double t = (double) i / sr;
        const double f = 220.0 * std::pow (2.0, 0.3 * std::sin (2.0 * 3.14159265358979 * 0.37 * t) + 0.1 * std::floor (t * 2.0));
        ph += 2.0 * 3.14159265358979 * f / sr;
        lp += 0.05 * (nd (rng) - lp);
        const double env = 0.5 + 0.5 * std::sin (2.0 * 3.14159265358979 * 1.3 * t);
        full[i] = (float) (env * (0.4 * std::sin (ph) + 0.2 * std::sin (2.0 * ph)) + 0.3 * lp);
    }
    const int k = alignDecimation (sr);
    const double rate = sr / k;
    const auto ref = decimateForAlign (full.data(), full.size(), k);
    // live: 6 s of the file starting at file time 7.3 s (+ a little noise); the import was placed at
    // 2.0 s but the clip really starts at 2.25 s, so the snippet is heard at 2.25 + 7.3 = 9.55 s
    std::vector<float> liveFull ((size_t) (6.0 * sr));
    for (size_t i = 0; i < liveFull.size(); ++i) liveFull[i] = full[(size_t) (7.3 * sr) + i] + 0.02f * nd (rng);
    const auto live = decimateForAlign (liveFull.data(), liveFull.size(), k);
    const auto r = alignOffset (ref, live, rate, 2.0, 9.55);
    CHECK (r.ok && std::fabs (r.delta - 0.25) < 0.0005 && r.quality > 0.9f, "found the offset: delta %.5f (want 0.25), quality %.3f", r.delta, r.quality);
    // a fractional-sample offset (live 0.1 ms later than a whole decimated sample)
    std::vector<float> liveFrac ((size_t) (6.0 * sr));
    const size_t off = (size_t) (7.3 * sr) + 5;   // 5 samples at 48 kHz = 0.104 ms
    for (size_t i = 0; i < liveFrac.size(); ++i) liveFrac[i] = full[off + i];
    const auto r2 = alignOffset (ref, decimateForAlign (liveFrac.data(), liveFrac.size(), k), rate, 2.0, 9.55);
    CHECK (r2.ok && std::fabs (r2.delta - (0.25 - 5.0 / sr)) < 0.0002, "sub-sample accuracy: delta %.6f (want %.6f)", r2.delta, 0.25 - 5.0 / sr);
    // negative shift: placed too late
    const auto r3 = alignOffset (ref, live, rate, 2.5, 9.55);
    CHECK (r3.ok && std::fabs (r3.delta + 0.25) < 0.0005, "negative delta %.5f", r3.delta);
    // unrelated input does not align
    std::vector<float> other ((size_t) (6.0 * sr));
    double ph2 = 0.0;
    for (size_t i = 0; i < other.size(); ++i) { ph2 += 2.0 * 3.14159265358979 * 311.0 / sr; other[i] = (float) (0.3 * std::sin (ph2) * std::sin (0.7 * (double) i / sr)) + 0.2f * nd (rng); }
    const auto r4 = alignOffset (ref, decimateForAlign (other.data(), other.size(), k), rate, 2.0, 9.55);
    CHECK (! r4.ok && r4.quality < 0.5f, "unrelated input rejected (quality %.3f)", r4.quality);
    // silence and too-short / too-long snippets
    std::vector<float> silent (live.size(), 0.0f);
    CHECK (! alignOffset (ref, silent, rate, 0.0, 0.0).ok, "silent snippet rejected");
    CHECK (! alignOffset (live, ref, rate, 0.0, 0.0).ok, "snippet longer than the reference rejected");
    CHECK (! alignOffset (ref, std::vector<float> (10, 0.5f), rate, 0.0, 0.0).ok, "too short rejected");
}

int main (int argc, char** argv)
{
    std::setvbuf (stdout, nullptr, _IONBF, 0);
    const bool tsanOnly = argc > 1 && std::strcmp (argv[1], "concurrency") == 0;
    if (! tsanOnly)
    {
        testCaptureRing();
        testMelody();
        testChords();
        testPunchIn();
        testEditsSurvive();
        testSerialize();
        testOverride();
        testStableRegion();
        testDriftModulation();
        testWaveform();
        testAmplitude();
        testV1Load();
        testSeparation();
        testDetailEdits();
        testDetailSerialize();
        testThroughLine();
        testMacros();
        testLevelEditsTable();
        testPitchTools();
        testOctaveFix();
        testSerializeV4();
        testLeveling();
        testUndo();
        testAutoCapture();
        testShiftImport();
        testToolsReportMidi();
        testAligner();
    }
    testConcurrency();
    if (! tsanOnly) testSpeed();
    std::printf ("\n%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
