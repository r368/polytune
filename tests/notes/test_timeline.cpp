// Tests for the timeline features of the note editor core (JUCE-free):
//  D1 timing edits (PiecewiseMap, WSOLA time stretch, NoteSession::setTiming / timingMap / table),
//  D9 takes (TakeBank), B5 beat lock (TempoLearner, beatWarp, NoteSession::warp),
//  StorePlayback (from-store input replacement on the audio thread, no allocation).
#include "../../src/notes/NoteHooks.h"
#include "../../src/notes/TimeStretch.h"
#include "../../src/notes/StorePlayback.h"
#include "../../src/notes/Takes.h"
#include "../../src/notes/BeatLock.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

using namespace polytune::notes;
namespace { constexpr double kPi = 3.14159265358979323846; }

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
#define CHECK(cond, ...) do { const bool ok_ = (cond); if (ok_) ++gPass; else { ++gFail; std::printf ("  FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond); } std::printf ("  %s ", ok_ ? "ok  " : "    "); std::printf (__VA_ARGS__); std::printf ("\n"); } while (0)

// ---- helpers --------------------------------------------------------------------------------
// Mono pitch track: notes (t0, t1, midi) with frames every 5 ms, unvoiced frames in the gaps.
struct NSpec { double t0, t1; float m; };
static std::vector<CaptureFrame> frames (const std::vector<NSpec>& ns, double tEnd)
{
    std::vector<CaptureFrame> out;
    for (double t = 0.0; t < tEnd; t += 0.005)
    {
        CaptureFrame f; f.time = t; f.count = 0;
        for (const NSpec& n : ns)
            if (t >= n.t0 && t < n.t1) { f.count = 1; f.midi[0] = n.m + 0.1f * (float) std::sin (2 * kPi * 5.5 * (t - n.t0)); f.amp[0] = 0.3f; }
        out.push_back (f);
    }
    return out;
}

static NoteSession makeSession (const std::vector<NSpec>& ns, double tEnd)
{
    NoteSession s;
    auto f = frames (ns, tEnd);
    s.addFrames (f.data(), f.size());
    s.endTake();
    s.segmentPending();
    return s;
}

static double freqOf (const std::vector<float>& x, size_t a, size_t n, double rate, double lo, double hi)
{
    // zero-crossing count with linear interpolation (pure tones only)
    double first = -1, last = -1; int cnt = 0;
    for (size_t i = a + 1; i < a + n && i < x.size(); ++i)
        if (x[i - 1] < 0.0f && x[i] >= 0.0f)
        {
            const double t = (double) (i - 1) + x[i - 1] / (x[i - 1] - x[i]);
            if (first < 0) first = t; else ++cnt;
            last = t;
        }
    const double f = cnt > 0 ? cnt * rate / (last - first) : 0.0;
    return f >= lo && f <= hi ? f : 0.0;
}

// ---- PiecewiseMap -----------------------------------------------------------------------------
static void testMap()
{
    std::printf ("[PiecewiseMap]\n");
    PiecewiseMap m;
    CHECK (m.map (3.0) == 3.0 && m.inverse (3.0) == 3.0 && m.isIdentity(), "empty map is the identity");
    m.add (1.0, 1.0); m.add (2.0, 1.5); m.add (3.0, 3.0);
    CHECK (std::fabs (m.map (1.5) - 1.25) < 1e-12 && std::fabs (m.map (2.5) - 2.25) < 1e-12 && m.map (4.0) == 4.0 && m.map (0.5) == 0.5,
           "interpolates and continues with slope 1 outside");
    bool inv = true;
    for (double t = 0.0; t < 4.0; t += 0.037) inv = inv && std::fabs (m.inverse (m.map (t)) - t) < 1e-12;
    CHECK (inv && ! m.add (2.5, 3.5) && ! m.add (4.0, 2.9), "inverse is exact; non-monotonic anchors are refused");
    CHECK (std::fabs (m.slopeAt (1.5) - 0.5) < 1e-12 && std::fabs (m.slopeAt (2.5) - 1.5) < 1e-12, "local slope");
}

// ---- WSOLA ---------------------------------------------------------------------------------------
static void testWsola()
{
    std::printf ("[WSOLA time stretch]\n");
    const double rate = 48000.0;
    const size_t N = (size_t) (4.0 * rate);
    std::vector<float> src (N);
    for (size_t i = 0; i < N; ++i)   // harmonic tone 220 Hz, 4 harmonics
    {
        const double t = (double) i / rate;
        src[i] = (float) (0.3 * std::sin (2 * kPi * 220 * t) + 0.15 * std::sin (2 * kPi * 440 * t) + 0.08 * std::sin (2 * kPi * 660 * t));
    }
    SourceReader rd = [&] (int64_t s0, float* d, int len) { for (int i = 0; i < len; ++i) { const int64_t k = s0 + i; d[i] = k >= 0 && k < (int64_t) N ? src[(size_t) k] : 0.0f; } };
    // identity: exact
    {
        PiecewiseMap id;
        std::vector<float> y (48000);
        renderWarped (rd, id, rate, 24000, (int) y.size(), y.data());
        float err = 0.0f;
        for (size_t i = 0; i < y.size(); ++i) err = std::max (err, std::fabs (y[i] - src[24000 + i]));
        CHECK (err < 1.0e-6f, "identity map reproduces the source (max error %.2g)", err);
    }
    // shift by +100 ms
    {
        PiecewiseMap m; m.add (0.0, -0.1); m.add (10.0, 9.9);
        std::vector<float> y (48000);
        renderWarped (rd, m, rate, 48000, (int) y.size(), y.data());
        float err = 0.0f;
        for (size_t i = 0; i < y.size(); ++i) err = std::max (err, std::fabs (y[i] - src[48000 - 4800 + i]));
        CHECK (err < 1.0e-6f, "a pure shift is an exact delay (max error %.2g)", err);
    }
    // stretch 1.5x between 1 s and 2 s (out 1 .. 2.5 s), identity outside
    {
        PiecewiseMap m; m.add (1.0, 1.0); m.add (2.5, 2.0); m.add (3.0, 2.5);
        std::vector<float> y ((size_t) (3.0 * rate));
        renderWarped (rd, m, rate, 0, (int) y.size(), y.data());
        const double f = freqOf (y, (size_t) (1.2 * rate), (size_t) (1.0 * rate), rate, 100, 400);
        float rmsIn = 0, rmsOut = 0;
        for (size_t i = (size_t) (1.2 * rate); i < (size_t) (2.2 * rate); ++i) { rmsOut += y[i] * y[i]; rmsIn += src[i] * src[i]; }
        float err0 = 0.0f;
        for (size_t i = 0; i < (size_t) (0.95 * rate); ++i) err0 = std::max (err0, std::fabs (y[i] - src[i]));
        std::printf ("    stretched tone %.2f Hz (want 220), level ratio %.3f\n", f, std::sqrt (rmsOut / rmsIn));
        CHECK (std::fabs (f - 220.0) < 0.5 && std::fabs (std::sqrt (rmsOut / rmsIn) - 1.0f) < 0.05f && err0 < 1e-6f,
               "1.5x stretch keeps pitch and level, untouched before the warp");
    }
}

// ---- timing edits ------------------------------------------------------------------------------
static void testTiming()
{
    std::printf ("[timing edits]\n");
    // three notes, gaps 80 ms and 300 ms
    NoteSession s = makeSession ({ { 0.10, 0.80, 60.0f }, { 0.88, 1.33, 62.0f }, { 1.63, 2.40, 64.0f } }, 2.6);
    CHECK (s.notes().size() == 3, "3 notes (%d)", (int) s.notes().size());
    if (s.notes().size() != 3) return;
    const Note n1 = s.notes()[0], n2 = s.notes()[1], n3 = s.notes()[2];
    std::printf ("    notes %.3f-%.3f %.3f-%.3f %.3f-%.3f\n", n1.start, n1.end, n2.start, n2.end, n3.start, n3.end);
    CHECK (! s.hasTiming() && s.timingMap().empty() && s.warpedRanges().empty(), "no timing: identity map");
    const uint64_t rev0 = s.timingRevision();
    // move note 2 +100 ms: note 1 is attached (80 ms gap) and stretches, note 3 is not (300 ms)
    CHECK (s.moveTiming (n2.id, 0.1), "move note 2 by +100 ms");
    const Note* m1 = s.findNote (n1.id); const Note* m2 = s.findNote (n2.id); const Note* m3 = s.findNote (n3.id);
    std::printf ("    note2 out %.3f-%.3f, note1 out end %.3f, note3 timed %d\n", m2->outStart(), m2->outEnd(), m1->outEnd(), (int) m3->isTimed());
    CHECK (std::fabs (m2->outStart() - (n2.start + 0.1)) < 1e-9 && std::fabs (m2->outEnd() - (n2.end + 0.1)) < 1e-9, "note 2 heard 100 ms later");
    CHECK (std::fabs (m1->outEnd() - (n1.end + 0.1)) < 1e-9 && m1->outStart() == n1.start && ! m3->isTimed(), "attached note 1 stretches (keeps its gap), detached note 3 stays");
    const PiecewiseMap& tm = s.timingMap();
    CHECK (std::fabs (tm.map (n2.start + 0.1) - n2.start) < 1e-9 && std::fabs (tm.map (n2.end + 0.1) - n2.end) < 1e-9
           && std::fabs (tm.map (0.05) - 0.05) < 1e-9 && std::fabs (tm.map (2.5) - 2.5) < 1e-9 && s.timingRevision() != rev0,
           "timing map: out -> source at the moved note, identity outside");
    auto wr = s.warpedRanges();
    CHECK (wr.size() == 1 && wr[0].first < n1.end && wr[0].second <= n3.start + 1e-9, "one warped range between note 1 and note 3 (%.3f-%.3f)", wr.empty() ? 0.0 : wr[0].first, wr.empty() ? 0.0 : wr[0].second);
    // the realtime table: an edited pitch on note 2 applies at the OUT time, not at the source time
    s.setEditedPitch (n2.id, 65.0f);
    auto t = s.buildOverrideTable();
    float tgt = 0.0f;
    const bool atOut = t->lookup (n2.end + 0.05, 62.0f, tgt);   // inside out [start+.1, end+.1] but after the source end
    const float tOut = tgt;
    const bool atSrcStart = t->lookup (n2.start + 0.02, 62.0f, tgt);  // before the out start: not note 2
    CHECK (atOut && std::fabs (tOut - 65.0f) < 0.2f && ! atSrcStart, "the override table holds the moved note at its out time (%.2f)", tOut);
    // stretch: end +50% (note 3 detached: allowed)
    s.resetTiming (n2.id);
    CHECK (s.setTiming (n2.id, n2.start, n2.start + 1.5 * n2.length()), "stretch note 2 to 1.5x (start kept)");
    m2 = s.findNote (n2.id);
    CHECK (std::fabs ((m2->outEnd() - m2->outStart()) / n2.length() - 1.5) < 1e-9, "note 2 lasts 1.5x (%.3f s)", m2->outEnd() - m2->outStart());
    // clamps: can't cross note 3, can't compress below 0.25x
    s.moveTiming (n2.id, 10.0);
    m2 = s.findNote (n2.id); m3 = s.findNote (n3.id);
    CHECK (m2->outEnd() <= m3->outStart() - 0.01 + 1e-9, "a move is clamped before the detached next note (end %.3f, next %.3f)", m2->outEnd(), m3->outStart());
    s.setTiming (n2.id, m2->outStart(), m2->outStart() + 0.01);
    m2 = s.findNote (n2.id);
    CHECK (m2->outEnd() - m2->outStart() >= 0.25 * n2.length() - 1e-9, "compression clamped at 0.25x");
    // serialization v5
    const std::string blob = s.serialize();
    NoteSession u;
    CHECK (blob[4] == 5 && u.deserialize (blob) && u.serialize() == blob, "v5 round trip keeps timing edits");
    const Note* u2 = u.findNote (n2.id);
    CHECK (u2 != nullptr && u2->timeIn == s.findNote (n2.id)->timeIn && u2->timeOut == s.findNote (n2.id)->timeOut, "timing restored exactly");
    // undo state includes timing
    EditState st = s.editState();
    s.resetTiming (n2.id);
    CHECK (! s.findNote (n2.id)->isTimed() && ! s.findNote (n1.id)->isTimed(), "RESET TIMING puts the note and its attached neighbour back");
    s.restoreEditState (st);
    CHECK (s.findNote (n2.id)->isTimed() && ! s.timingMap().empty(), "undo snapshot restores timing");
    // split keeps the heard position of the split point
    {
        NoteSession w = makeSession ({ { 0.10, 1.10, 60.0f } }, 1.4);
        const uint32_t id = w.notes()[0].id;
        w.setTiming (id, w.notes()[0].start + 0.2, w.notes()[0].end + 0.4);
        const double heard = w.findNote (id)->outOf (0.6);
        const uint32_t r = w.split (id, 0.6);
        CHECK (r != 0 && std::fabs (w.findNote (id)->outEnd() - heard) < 1e-9 && std::fabs (w.findNote (r)->outStart() - heard) < 1e-9, "split: both parts meet where the split point was heard");
    }
    // re-segmentation (note detail) transfers timing
    {
        NoteSession w = makeSession ({ { 0.10, 0.80, 60.0f }, { 1.20, 1.90, 62.0f } }, 2.2);
        const uint32_t id = w.notes()[1].id;
        w.moveTiming (id, -0.15);
        const double os = w.findNote (id)->outStart();
        w.setDetail (0.6);
        const Note* q = nullptr;
        for (const Note& n : w.notes()) if (n.start > 1.0) q = &n;
        CHECK (q != nullptr && std::fabs (q->outStart() - os) < 0.02, "note detail change keeps the timing edit");
    }
    // v4 blobs still load (no timing)
    {
        NoteSession w = makeSession ({ { 0.10, 0.80, 60.0f } }, 1.0);
        std::string b = w.serialize();
        CHECK (b[4] == 5, "current version 5");
    }
}

// ---- warp (tempo lock) ----------------------------------------------------------------------------
static void testWarp()
{
    std::printf ("[warp]\n");
    NoteSession s = makeSession ({ { 0.50, 1.00, 60.0f }, { 1.50, 2.50, 62.0f } }, 3.0);
    std::vector<WaveBin> bins;
    for (int64_t k = 0; k < 3000; ++k) bins.push_back ({ k, -0.2f, 0.25f });
    s.addWaveform (bins.data(), bins.size());
    s.addCoverage (0.4, 2.6);
    const uint32_t id2 = s.notes()[1].id;
    s.setEditedPitch (id2, 64.0f);
    const Note before = *s.findNote (id2);
    const double lastFrame = s.frames().back().time;
    PiecewiseMap w; w.add (0.0, 0.0); w.add (10.0, 12.0); w.slopeLo = w.slopeHi = 1.2;   // 120 -> 100 bpm
    s.warp (w);
    const Note* a = s.findNote (id2);
    CHECK (a != nullptr && std::fabs (a->start - before.start * 1.2) < 1e-6 && std::fabs (a->end - before.end * 1.2) < 1e-6, "notes move with the beats (start %.3f -> %.3f)", before.start, a ? a->start : 0.0);
    CHECK (a->editedPitch == before.editedPitch && a->originalCentre == before.originalCentre && a->state == before.state, "edits and centre kept exactly");
    CHECK (std::fabs (a->vibratoRateHz - before.vibratoRateHz / 1.2f) < 1e-3f, "vibrato rate follows the stretch");
    CHECK (s.isCovered (2.9) && ! s.isCovered (0.4) && s.isCovered (0.5), "coverage moved");
    double w0 = 0, w1 = 0;
    CHECK (s.waveformExtent (w0, w1) && std::fabs (w1 - 3.6) < 0.003, "waveform stretched (ends at %.3f)", w1);
    bool framesOk = ! s.frames().empty();
    for (size_t i = 1; i < s.frames().size(); ++i) framesOk = framesOk && s.frames()[i].time >= s.frames()[i - 1].time;
    CHECK (framesOk && std::fabs (s.frames().back().time - lastFrame * 1.2) < 1e-5, "frames mapped and still sorted");
    // the table still finds the edit at the new time
    auto t = s.buildOverrideTable();
    float tgt = 0;
    CHECK (t->lookup (2.4, 62.0f, tgt) && std::fabs (tgt - 64.0f) < 0.2f, "edit plays at the new position");
}

// ---- extract / take bank ----------------------------------------------------------------------------
static void testTakes()
{
    std::printf ("[takes]\n");
    NoteSession s = makeSession ({ { 0.50, 1.00, 60.0f } }, 1.5);
    std::vector<WaveBin> bins;
    for (int64_t k = 0; k < 1500; ++k) bins.push_back ({ k, -0.1f - 0.0001f * (float) k, 0.2f });
    s.addWaveform (bins.data(), bins.size());
    std::vector<CaptureFrame> fr; std::vector<WaveBin> wb;
    s.extractMaterial (0.4, 1.2, fr, wb);
    NoteSession u;
    u.importMaterial (0.4, 1.2, fr, wb);
    std::vector<std::pair<float, float>> a, b;
    s.waveform (0.4, 1.2, 800, a); u.waveform (0.4, 1.2, 800, b);
    CHECK (a == b && ! fr.empty() && u.notes().size() == 1 && std::fabs (u.notes()[0].originalCentre - s.notes()[0].originalCentre) < 1e-6,
           "extractMaterial + importMaterial reproduce the notes and the waveform exactly");

    TakeBank bank;
    Take t1; t1.t0 = 1.0; t1.t1 = 3.0; t1.rate = 48000; t1.audio.assign (96000, 100); t1.frames = fr; t1.bins = wb;
    Take t2 = t1; t2.audio.assign (96000, -200);
    const uint32_t a1 = bank.add (t1), a2 = bank.add (t2);
    bank.setSection (1.0, 3.0, a1, false);
    bank.setSection (1.5, 2.0, a2, true);
    CHECK (bank.comp.size() == 3 && bank.sectionAt (1.7)->take == a2 && bank.sectionAt (1.7)->locked && bank.sectionAt (2.5)->take == a1,
           "a section chosen inside another splits it (3 sections)");
    bank.setSection (1.5, 2.0, a1, false);
    CHECK (bank.comp.size() == 1 && bank.comp[0].t0 == 1.0 && bank.comp[0].t1 == 3.0, "choosing the same take again joins the sections");
    bank.setSection (2.0, 2.5, a2, true);
    auto unc = bank.uncovered (0.0, 4.0);
    CHECK (unc.size() == 2 && unc[0].second == 1.0 && unc[1].first == 3.0, "uncovered parts");
    const std::string blob = bank.serialize();
    TakeBank c;
    CHECK (c.deserialize (blob) && c.takes.size() == 2 && c.comp == bank.comp && c.takes[1].number == 2 && c.takes[0].frames.size() == fr.size()
           && c.takes[0].bins.size() == wb.size() && c.expectedAudioLengths().size() == 2 && c.expectedAudioLengths()[0] == 96000,
           "take bank round trip (meta, frames, bins, comp)");
    TakeBank bad;
    CHECK (! bad.deserialize ("PTTK\x09") && ! bad.deserialize (blob.substr (0, blob.size() / 2)), "bad / truncated take data refused");
    float v[4];
    bank.find (a2)->read (2.0, v, 4);
    CHECK (std::fabs (v[0] + 200.0f / 32767.0f) < 1e-7f, "take audio read");
    bank.shift (0.5, 1.5, 2.0);
    CHECK (bank.find (a1)->t0 == 3.0 && bank.find (a2)->t0 == 3.0 && bank.sectionAt (3.5) != nullptr && bank.sectionAt (3.5)->take == a1
           && bank.sectionAt (2.2)->take == a2, "shift moves the takes and sections that start in the range");
}

// ---- beat lock ----------------------------------------------------------------------------------------
static void testBeatLock()
{
    std::printf ("[beat lock]\n");
    TempoLearner L;
    for (double t = 0.0; t < 2.0; t += 512.0 / 48000.0) L.add ({ t, t * 2.0, 120.0 });
    CHECK (L.map.size() == 1 && std::fabs (L.map.map (10.0) - 20.0) < 1e-9, "constant tempo: one anchor, slope = bpm / 60");
    // tempo map: 120 bpm to 1 s (2 quarters), then 90 bpm
    TempoLearner M;
    auto q = [] (double t) { return t < 1.0 ? 2.0 * t : 2.0 + 1.5 * (t - 1.0); };
    for (double t = 0.0; t < 3.0; t += 512.0 / 48000.0) M.add ({ t, q (t), t < 1.0 ? 120.0 : 90.0 });
    double maxErr = 0.0;
    for (double t = 0.0; t < 5.0; t += 0.01) maxErr = std::max (maxErr, std::fabs (M.map.map (t) - q (t)));
    CHECK (maxErr < 1e-6, "tempo change learned with the exact corner (max error %.2g beats)", maxErr);
    // material at 120 bpm; song now at 100 bpm
    PiecewiseMap lock = L.map, now;
    now.add (0.0, 0.0); now.slopeLo = now.slopeHi = 100.0 / 60.0;
    PiecewiseMap w = beatWarp (lock, now);
    CHECK (std::fabs (w.map (1.0) - 1.2) < 1e-9 && std::fabs (w.map (3.0) - 3.6) < 1e-9, "120 -> 100 bpm: 1 s -> 1.2 s");
    PiecewiseMap w2 = beatWarp (lock, M.map);
    CHECK (std::fabs (w2.map (0.5) - 0.5) < 1e-9 && std::fabs (w2.map (2.0) - (1.0 + 2.0 / 1.5)) < 1e-9, "tempo map: beat 4 moves to %.4f s", w2.map (2.0));
    PiecewiseMap back;
    CHECK (mapFromString (mapToString (M.map), back) && back.x == M.map.x && back.y == M.map.y && back.slopeHi == M.map.slopeHi, "map text round trip");
    PiecewiseMap inv = invertMap (w2);
    CHECK (std::fabs (inv.map (w2.map (1.7)) - 1.7) < 1e-9, "invertMap");
}

// ---- store playback ----------------------------------------------------------------------------------
static void testStorePlayback()
{
    std::printf ("[store playback]\n");
    AudioStore store;
    store.setSampleRate (48000.0);
    std::vector<float> x (48000 * 3);
    for (size_t i = 0; i < x.size(); ++i) x[i] = (float) std::sin (2 * kPi * 300 * (double) i / 48000.0) * 0.5f;
    store.writeOffline (0.0, x.data(), (int) x.size());
    StorePlayback pb;
    float l[512], r[512];
    float* ch[2] = { l, r };
    for (int i = 0; i < 512; ++i) l[i] = r[i] = 0.25f;
    CHECK (! pb.apply (1.0, 48000.0, ch, 2, 512) && l[100] == 0.25f && ! pb.active(), "no plan: input untouched");
    auto plan = std::make_unique<StorePlan>();
    plan->rate = 48000;
    StoreRegion reg; reg.s0 = 48000; reg.fade = 480; reg.audio.assign (48000, 0.75f);
    plan->regions.push_back (std::move (reg));
    pb.publish (std::move (plan));
    tlAudio = true;
    bool okMid = pb.apply (1.5, 48000.0, ch, 2, 512);
    tlAudio = false;
    CHECK (okMid && l[0] == 0.75f && r[511] == 0.75f && gAudioAllocs.load() == 0, "inside a region the input is replaced, no allocation");
    for (int i = 0; i < 512; ++i) l[i] = r[i] = 0.25f;
    pb.apply (1.0 - 256.0 / 48000.0, 48000.0, ch, 2, 512);
    CHECK (l[0] == 0.25f && l[256] == 0.25f && l[257] > 0.25f && l[257] < 0.26f && l[511] < 0.75f && l[511] > 0.25f, "raised-cosine fade-in at the region start");
    std::vector<float> rd (100);
    pb.read (store, 2.5, rd.data(), 100);
    CHECK (std::fabs (rd[10] - x[(size_t) (2.5 * 48000) + 10]) < 1e-4f, "read() outside regions = the store");
    pb.read (store, 1.5, rd.data(), 100);
    CHECK (rd[10] == 0.75f, "read() inside a region = the plan");
    pb.publish (nullptr);
    CHECK (pb.collect() == 0 && pb.current() == nullptr, "retired plans freed");
}

int main()
{
    testMap();
    testWsola();
    testTiming();
    testWarp();
    testTakes();
    testBeatLock();
    testStorePlayback();
    std::printf ("\n%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
