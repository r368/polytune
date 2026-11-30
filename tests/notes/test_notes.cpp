// Tests for the manual note editor core (src/notes). Build: ./build.sh (normal + TSan).
#include "../../src/notes/NoteHooks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace polytune::notes;

// ---- allocation tracking on the "audio" thread ------------------------------------------
static thread_local bool tlAudio = false;
static std::atomic<long> gAudioAllocs { 0 };
__attribute__ ((noinline)) void* operator new (std::size_t n)
{
    if (tlAudio) gAudioAllocs.fetch_add (1, std::memory_order_relaxed);
    if (void* p = std::malloc (n ? n : 1)) return p;
    throw std::bad_alloc();
}
__attribute__ ((noinline)) void operator delete (void* p) noexcept { std::free (p); }
__attribute__ ((noinline)) void operator delete (void* p, std::size_t) noexcept { std::free (p); }

static int gFail = 0, gPass = 0;
#define CHECK(cond, ...) do { if (cond) ++gPass; else { ++gFail; std::printf ("  FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

static double nowSec() { return std::chrono::duration<double> (std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---- synthetic pitch tracks ---------------------------------------------------------------
struct NSpec { double t0, t1; float c; float depth = 0, rate = 5, phase = 0, drift = 0; };
using Voice = std::vector<NSpec>;   // time-sorted; next.t0 == cur.t1 means legato (glide)

static float notePitch (const NSpec& n, double t)
{
    const double u = (t - n.t0) / (n.t1 - n.t0);
    return n.c + n.depth * (float) std::sin (2.0 * M_PI * n.rate * (t - n.t0) + n.phase) + n.drift * (float) (2.0 * u - 1.0);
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
        h.onDetected (fr[i].time, fr[i].midi, fr[i].count);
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
    for (int i = 0; i < 70000; ++i) c.push (i * 0.001, m, 10);
    tlAudio = false;
    CHECK (c.overflowCount() == 70000 - 65536, "overflow %llu", (unsigned long long) c.overflowCount());
    std::vector<CaptureFrame> out;
    c.drainAll (out);
    CHECK (out.size() == 65536 && out[0].count == 8 && out[0].midi[1] == 61.0f && out[0].midi[7] == 67.0f, "drain");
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
    for (int k = 0; k < a.count; ++k) if (a.midi[k] != b.midi[k]) return false;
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
    CHECK (c && c->editedPitch == 59.0f && c->flatten == 0.5f, "flatten kept");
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
    CHECK (a && a->editedPitch == 63.0f && c && c->flatten == 0.5f, "other edits untouched");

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
            || x.editedPitch != y.editedPitch || x.flatten != y.flatten || x.state != y.state || x.curve.size() != y.curve.size()) return false;
        for (size_t k = 0; k < x.curve.size(); ++k)
            if (x.curve[k].time != y.curve[k].time || x.curve[k].midi != y.curve[k].midi) return false;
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

static void testConcurrency()
{
    std::printf ("[concurrency: audio thread vs edits/publish]\n");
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
        long n = 0, hit = 0;
        while (! stop.load (std::memory_order_relaxed))
        {
            // loop the first 2 s of the timeline (recapture = punch-in over and over)
            t += hop; if (t > 2.0) t = 0.0;
            m[0] = 48 + 0.1f * (float) std::sin (t * 30); m[1] = 52.2f; m[2] = 55.0f + 0.3f * (float) std::sin (t * 37);
            h.onDetected (t, m, 3);
            float tg;
            for (int v = 0; v < 3; ++v) { if (h.overrideTarget (t, m[v], tg)) ++hit; ++n; }
        }
        calls = n; hits = hit;
        tlAudio = false;
    });
    std::mt19937 rng (3);
    size_t freed = 0, published = 0, edits = 0;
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
            switch (rng() % 6)
            {
                case 0: s.setEditedPitch (id, n.originalCentre + (float) (rng() % 5) - 2); break;
                case 1: s.setState (id, NoteState::Bypass); break;
                case 2: s.setFlatten (id, 0.5f); break;
                case 3: { const uint32_t r2 = s.split (id, 0.5 * (n.start + n.end)); if (r2 && rng() % 2) s.merge (id, r2); break; }
                case 4: s.resetNote (id); break;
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
    std::printf ("  %ld lookups (%ld overrides), %zu edits, %zu publishes, %zu tables freed, %zu retired left, %llu frames dropped, audio-thread allocations %ld\n",
                 calls.load(), hits.load(), edits, published, freed, h.store().retiredCount(), (unsigned long long) h.droppedFrames(), gAudioAllocs.load());
    CHECK (calls.load() > 10000 && published > 100 && freed > 50, "activity");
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
        if (i % 3 == 0) s.setEditedPitch (s.notes()[i].id, s.notes()[i].originalCentre + 1); else if (i % 3 == 1) s.setState (s.notes()[i].id, NoteState::Bypass);
    double t2 = nowSec();
    h.pump();
    double t3 = nowSec();
    std::printf ("  %zu notes from %zu frames (segmentation %.0f ms), table build+publish %.2f ms, %zu segments\n",
                 s.notes().size(), fr.size(), (t1 - t0) * 1e3, (t3 - t2) * 1e3, h.store().current()->bounds.size());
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

int main (int argc, char** argv)
{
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
    }
    testConcurrency();
    if (! tsanOnly) testSpeed();
    std::printf ("\n%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
