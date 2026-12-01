// =====================================================================================
//  Timeline features of the note editor (PolyTuneProcessor, see the "Timeline features" blocks of
//  PluginProcessor.h):
//    D1  timing edits        -> sections played from the stored audio, time-stretched (WSOLA)
//    D9  takes / comping     -> NEW TAKES recording, take choice per section, locked sections played
//                               from the stored audio
//    A5  tracking            -> no edits over a new performance, low latency (Tuned) or none (Dry)
//    A6  RENDER HQ           -> offline renders with the 8192-sample phase vocoder
//    B4  follow clip moves   -> the live input is matched against the stored audio; material moves
//    B5  lock to beats       -> material keeps its beat positions when the DAW's tempo changes
// =====================================================================================
#include "PluginProcessor.h"
#include "MonoTuner.h"
#include "PolyTuner.h"
#include "notes/TimeStretch.h"

namespace pn = polytune::notes;

namespace
{
    float param (const juce::AudioProcessorValueTreeState& a, const char* id)
    {
        if (auto* v = a.getRawParameterValue (id)) return v->load();
        return 0.0f;
    }

    double nowSec() { return juce::Time::getMillisecondCounterHiRes() * 0.001; }

    // Union of ranges (sorted, merged; ranges closer than `join` are joined).
    std::vector<std::pair<double, double>> mergeRanges (std::vector<std::pair<double, double>> r, double join)
    {
        std::sort (r.begin(), r.end());
        std::vector<std::pair<double, double>> out;
        for (const auto& x : r)
        {
            if (! (x.second > x.first)) continue;
            if (! out.empty() && x.first <= out.back().second + join) out.back().second = std::max (out.back().second, x.second);
            else out.push_back (x);
        }
        return out;
    }

    double normCorr (const std::vector<float>& a, const std::vector<float>& b, double& ea, double& eb)
    {
        const size_t n = std::min (a.size(), b.size());
        double d = 0.0;
        ea = 0.0; eb = 0.0;
        for (size_t i = 0; i < n; ++i) { d += (double) a[i] * b[i]; ea += (double) a[i] * a[i]; eb += (double) b[i] * b[i]; }
        return ea > 1.0e-12 && eb > 1.0e-12 ? d / std::sqrt (ea * eb) : 0.0;
    }
}

// ---------------------------------------------------------------------------------------------
//  lifetime
// ---------------------------------------------------------------------------------------------
void PolyTuneProcessor::timelineInit()
{
    trackCaptureHooks.owner = &noteHooks;
    planFilterHooks.owner = &noteHooks;
    planFilterHooks.plan = &storePlayback;
    for (int b = 0; b < 2; ++b)
    {
        takeRec[(size_t) b] = std::make_unique<pn::AudioStore>();
        takeRecState[(size_t) b].store (0);
        takeRecLo[(size_t) b].store (0.0);
        takeRecHi[(size_t) b].store (0.0);
    }
}

void PolyTuneProcessor::timelinePrepare()
{
    followBuf.assign ((size_t) (3.0 * currentRate), 0.0f);   // B4: 3 s of live input
    followFill = 0;
    if (followState.load() == 2) followState.store (1);
    for (auto& t : takeRec) t->setSampleRate (currentRate);
    planForce.store (true);
}

void PolyTuneProcessor::timelineShutdown()
{
    if (followThread.joinable()) followThread.join();
    takeJob.reset();
}

// ---------------------------------------------------------------------------------------------
//  audio thread
// ---------------------------------------------------------------------------------------------
void PolyTuneProcessor::timelineBlockStart() noexcept
{
    int track = (int) param (apvts, "tracking");
    bool recording = false, playing = false;
    double sec = 0.0, ppq = 0.0, bpm = 0.0;
    bool haveSec = false, havePpq = false;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            recording = pos->getIsRecording();
            playing = pos->getIsPlaying() || recording;
            if (auto t = pos->getTimeInSeconds()) { sec = *t; haveSec = true; }
            else if (auto s = pos->getTimeInSamples()) { sec = (double) *s / currentRate; haveSec = true; }
            if (auto q = pos->getPpqPosition()) { ppq = *q; havePpq = true; }
            if (auto b = pos->getBpm()) bpm = *b;
        }
    if (track != 0 && (int) param (apvts, "trackWhen") == 1 && ! recording) track = 0;
    trackingNow.store (track, std::memory_order_relaxed);

    // B5: the DAW's beat position for this block
    if (beatLockOn.load (std::memory_order_relaxed) && playing && haveSec && havePpq && bpm > 1.0)
        beatRing.push ({ sec, ppq, bpm });
}

void PolyTuneProcessor::timelineInput (juce::AudioBuffer<float>& buffer, int numCh, int n, bool playing, double blockTime) noexcept
{
    const float* in0 = buffer.getReadPointer (0);
    const int track = trackingNow.load (std::memory_order_relaxed);
    const bool armedTake = takeArmed.load (std::memory_order_relaxed);
    const bool recapture = noteHooks.captureArmed.load (std::memory_order_relaxed);

    // ---- B4: live input over captured material, for the clip-move check (before substitution) ----
    {
        if (followRestart.exchange (false, std::memory_order_acq_rel)) followFill = 0;
        int st = followState.load (std::memory_order_acquire);
        if (st == 4 && playing)
        {
            followCooldown -= n;
            if (followCooldown <= 0) { followFill = 0; followState.store (st = 1, std::memory_order_release); }
        }
        if (st == 1)
        {
            const int cap = (int) followBuf.size();
            const bool allowed = playing && cap > 0 && track == 0 && ! armedTake && ! recapture
                              && followClips.load (std::memory_order_relaxed) && alignState.load (std::memory_order_relaxed) == 0;
            if (! allowed) followFill = 0;
            else
            {
                if (followFill > 0 && std::abs (blockTime - followExpect) > 0.002) followFill = 0;   // the DAW jumped
                if (followFill == 0)
                {
                    float peak = 0.0f;
                    for (int i = 0; i < n; ++i) { const float a = std::abs (in0[i]); if (a > peak) peak = a; }
                    if (peak >= 1.0e-3f && noteHooks.coveredAt (blockTime) && audioStore.hasAudio (blockTime)) followT0 = blockTime;
                    else n = 0;
                }
                if (n > 0)
                {
                    const int m = n < cap - followFill ? n : cap - followFill;
                    for (int i = 0; i < m; ++i) followBuf[(size_t) (followFill + i)] = in0[i];
                    followFill += m;
                    followExpect = blockTime + (double) buffer.getNumSamples() / currentRate;
                    if (followFill >= cap) followState.store (2, std::memory_order_release);
                }
            }
            n = buffer.getNumSamples();
        }
    }

    // ---- D9: NEW TAKES recording (channel 0, before substitution) --------------------------------
    {
        int idx = takeRecIdx.load (std::memory_order_relaxed);
        auto& stv = takeRecState[(size_t) idx];
        if (armedTake && playing && track == 0)
        {
            if (stv.load (std::memory_order_acquire) == 1 && std::abs (blockTime - takeRecExpect) > 0.002)
            {   // the DAW jumped: this pass is a take of its own
                stv.store (2, std::memory_order_release);
                idx ^= 1;
                takeRecIdx.store (idx, std::memory_order_relaxed);
            }
            auto& sv = takeRecState[(size_t) idx];
            if (sv.load (std::memory_order_acquire) == 0)
            {
                takeRecLo[(size_t) idx].store (blockTime, std::memory_order_relaxed);
                takeRecHi[(size_t) idx].store (blockTime, std::memory_order_relaxed);
                sv.store (1, std::memory_order_release);
            }
            if (sv.load (std::memory_order_relaxed) == 1)
            {
                takeRec[(size_t) idx]->write (blockTime, in0, n);
                takeRecExpect = blockTime + (double) n / currentRate;
                takeRecHi[(size_t) idx].store (takeRecExpect, std::memory_order_release);
            }
        }
        else if (stv.load (std::memory_order_acquire) == 1)
        {
            stv.store (2, std::memory_order_release);
            takeRecIdx.store (idx ^ 1, std::memory_order_relaxed);
        }
    }

    // ---- D1 / D9: play edited timing and chosen takes from the stored audio ----------------------
    if (playing && track == 0 && ! armedTake && ! recapture && noteHooks.overridesEnabled.load (std::memory_order_relaxed))
        storePlayback.apply (blockTime, currentRate, buffer.getArrayOfWritePointers(), numCh, n);
}

// ---------------------------------------------------------------------------------------------
//  message thread
// ---------------------------------------------------------------------------------------------
void PolyTuneProcessor::pollTimelineFeatures()
{
    // D9: AUTO CAPTURE stays off while a take is armed (the take is recorded and analysed by itself)
    const bool armed = takeArmed.load();
    if (armed && ! autoCaptureSuspended && noteHooks.autoCapture.load())
    {
        noteHooks.autoCapture.store (false);
        autoCaptureSuspended = true;
        std::lock_guard<std::mutex> lock (sessionMutex);
        noteHooks.commitCoverage();   // what AUTO CAPTURE recorded so far is the earlier performance
    }
    if (! armed && autoCaptureSuspended && ! isTakeBusy()) { noteHooks.autoCapture.store (true); autoCaptureSuspended = false; }
    pollTakes();
    pollBeatLock();
    pollFollowClips();
    updateStorePlayback();
}

int PolyTuneProcessor::storePlanRegions() const
{
    const auto* p = storePlayback.current();
    return p != nullptr ? (int) p->regions.size() : 0;
}

void PolyTuneProcessor::updateStorePlayback (bool force)
{
    storePlayback.collect();
    const int rate = audioStore.sampleRate();
    if (planForce.exchange (false)) force = true;
    pn::PiecewiseMap map;
    std::vector<std::pair<double, double>> ranges;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        auto& s = noteHooks.session();
        const uint64_t tRev = s.timingRevision(), kRev = takeBank.revision(), w = audioStore.writeCount();
        const double now = nowSec();
        const bool changed = tRev != planTimingRev || kRev != planTakesRev;
        if (! force && ! changed)
        {
            // the stored audio under a region changed (a load, a re-capture): rebuild, at most once a second
            if (w == planWrites || ! storePlayback.active() || now - planBuiltAt < 1.0) return;
        }
        planTimingRev = tRev; planTakesRev = kRev; planWrites = w; planBuiltAt = now;
        map = s.timingMap();
        ranges = s.warpedRanges();
        for (const auto& r : takeBank.lockedRanges()) ranges.push_back ({ s.toOut (r.first), s.toOut (r.second) });
    }
    auto plan = std::make_unique<pn::StorePlan>();
    plan->rate = rate;
    plan->version = planTimingRev ^ (planTakesRev << 20);
    if (rate > 0 && ! ranges.empty())
    {
        const double margin = 0.012;                     // identity margin around a region, holds the fade
        const int fade = (int) std::lround (0.010 * rate);
        const pn::SourceReader reader = [this] (int64_t s0, float* dst, int len)
        {
            audioStore.read ((double) s0 / (double) audioStore.sampleRate(), dst, len);
        };
        for (const auto& r : mergeRanges (ranges, 2.0 * margin))
        {
            pn::StoreRegion reg;
            const double a = std::max (0.0, r.first - margin), b = r.second + margin;
            reg.s0 = (int64_t) std::floor (a * rate);
            const int64_t s1 = (int64_t) std::ceil (b * rate);
            if (s1 - reg.s0 <= 2 * fade || s1 - reg.s0 > (int64_t) rate * 1800) continue;
            reg.audio.assign ((size_t) (s1 - reg.s0), 0.0f);
            reg.fade = fade;
            if (map.empty()) audioStore.read ((double) reg.s0 / rate, reg.audio.data(), (int) reg.audio.size());
            else pn::renderWarped (reader, map, (double) rate, reg.s0, (int) reg.audio.size(), reg.audio.data());
            plan->regions.push_back (std::move (reg));
        }
    }
    if (plan->regions.empty() && ! storePlayback.active()) return;   // nothing before, nothing now
    storePlayback.publish (std::move (plan));
}

// ---- material undo --------------------------------------------------------------------------
void PolyTuneProcessor::pushMaterialStep (const juce::String& name, std::function<void()> undo, std::function<void()> redo)
{
    matUndo.push_back ({ name, std::move (undo), std::move (redo), 0 });
    if (matUndo.size() > 50) matUndo.erase (matUndo.begin());
    matRedo.clear();
}
bool PolyTuneProcessor::canUndoMaterial() { return ! matUndo.empty(); }
bool PolyTuneProcessor::canRedoMaterial() { return ! matRedo.empty(); }
juce::String PolyTuneProcessor::materialUndoName() { return matUndo.empty() ? juce::String() : matUndo.back().name; }
bool PolyTuneProcessor::undoMaterial()
{
    if (matUndo.empty()) return false;
    MaterialStep st = std::move (matUndo.back());
    matUndo.pop_back();
    if (st.undo) st.undo();
    setJobStatus ("Undone: " + st.name);
    matRedo.push_back (std::move (st));
    return true;
}
bool PolyTuneProcessor::redoMaterial()
{
    if (matRedo.empty()) return false;
    MaterialStep st = std::move (matRedo.back());
    matRedo.pop_back();
    if (st.redo) st.redo();
    setJobStatus ("Redone: " + st.name);
    matUndo.push_back (std::move (st));
    return true;
}

// ---- moving material (B4) ----------------------------------------------------------------------
void PolyTuneProcessor::shiftMaterial (double t0, double t1, double delta, bool undoable, const juce::String& what)
{
    if (t0 + delta < 0.0) delta = -t0;
    if (! (t1 > t0) || std::abs (delta) < 1.0e-9 || ! std::isfinite (delta)) return;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        auto& s = noteHooks.session();
        s.shiftRange (t0, t1, delta);
        if (s.needsPublish()) s.publish();
        noteHooks.syncCoverage();
        takeBank.shift (t0, t1, delta);
    }
    const int r = audioStore.sampleRate();
    if (r > 0)
    {
        std::vector<float> a ((size_t) std::llround ((t1 - t0) * r));
        audioStore.read (t0, a.data(), (int) a.size());
        audioStore.clearRange (t0, t1);
        audioStore.writeOffline (t0 + delta, a.data(), (int) a.size());
    }
    if (hasImport() && importT0 >= t0 - 1.0e-9 && importT0 <= t1) { importT0 += delta; importT1 += delta; }
    followRestart.store (true);
    if (undoable)
        pushMaterialStep (what,
                          [this, t0, t1, delta, what] { shiftMaterial (t0 + delta, t1 + delta, -delta, false, what); },
                          [this, t0, t1, delta, what] { shiftMaterial (t0, t1, delta, false, what); });
}

// ---- B4: follow clip moves ---------------------------------------------------------------------
void PolyTuneProcessor::followCooldownFor (double seconds)
{
    followCooldown = (int) (seconds * currentRate);
    followFill = 0;
    followState.store (4, std::memory_order_release);
}

void PolyTuneProcessor::pollFollowClips()
{
    if (followThread.joinable())
    {
        if (! followDone.load (std::memory_order_acquire)) return;
        followThread.join();
        const pn::AlignResult res = followRes;
        if (res.ok && std::abs (res.delta) > 0.002 && followClips.load())
        {
            // the stored material that matched sits at (snippet start - delta): move its coverage range
            const double mid = followSnipT0 - res.delta + 0.5 * followSnipLen;
            double c0 = 0.0, c1 = -1.0;
            {
                std::lock_guard<std::mutex> lock (sessionMutex);
                for (const auto& c : noteHooks.session().coverage())
                    if (mid >= c.first && mid <= c.second) { c0 = c.first; c1 = c.second; break; }
            }
            if (c1 > c0 && c0 + res.delta >= 0.0)
            {
                shiftMaterial (c0, c1, res.delta, true, "Follow clip move");
                setJobStatus ("Clip moved in the DAW: notes and edits followed it by " + juce::String (res.delta * 1000.0, 1)
                              + " ms (match " + juce::String (juce::roundToInt (res.quality * 100.0f)) + "%, UNDO puts them back)");
            }
        }
        followCooldownFor (res.ok ? 0.5 : 4.0);
        return;
    }
    if (followState.load (std::memory_order_acquire) != 2) return;
    const int rate = audioStore.sampleRate();
    const double t0 = followT0, len = (double) followBuf.size() / currentRate;
    bool skip = rate <= 0 || std::abs ((double) rate - currentRate) > 0.5 || ! followClips.load() || alignState.load() != 0
             || beatQuietTicks > 0 || isTakeBusy();
    if (! skip)
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        for (const auto& c : takeBank.lockedRanges())       // a chosen take plays there, not the DAW's clip
            if (c.first < t0 + len && c.second > t0) skip = true;
    }
    if (skip) { followCooldownFor (1.0); return; }
    const int k = pn::alignDecimation (currentRate);
    const std::vector<float> live = pn::decimateForAlign (followBuf.data(), followBuf.size(), k);
    std::vector<float> stored (followBuf.size());
    audioStore.read (t0, stored.data(), (int) stored.size());
    const std::vector<float> storedD = pn::decimateForAlign (stored.data(), stored.size(), k);
    double el = 0.0, es = 0.0;
    const double c = normCorr (live, storedD, el, es);
    if (es < 1.0e-8 * (double) storedD.size()) { followCooldownFor (2.0); return; }   // nothing stored here
    if (c >= 0.5) { followCooldownFor (4.0); return; }                                           // in place
    if (c >= 0.3) { followCooldownFor (2.0); return; }                                           // unclear
    // search the stored audio within +-kFollowSearchSec for the live snippet
    const double refT0 = std::max (0.0, t0 - kFollowSearchSec), refT1 = t0 + len + kFollowSearchSec;
    std::vector<float> ref ((size_t) ((refT1 - refT0) * rate));
    audioStore.read (refT0, ref.data(), (int) ref.size());
    std::vector<float> refD = pn::decimateForAlign (ref.data(), ref.size(), k);
    const double drate = currentRate / k;
    followSnipT0 = t0;
    followSnipLen = len;
    followDone.store (false);
    followState.store (3);
    setJobStatus ("The DAW's audio does not match the captured audio here - looking for a moved clip ...");
    followThread = std::thread ([this, refD = std::move (refD), live, drate, refT0, t0]
    {
        followRes = pn::alignOffset (refD, live, drate, refT0, t0, 0.8f);
        followDone.store (true, std::memory_order_release);
    });
}

// ---- B5: lock to beats -------------------------------------------------------------------------
void PolyTuneProcessor::setBeatLock (bool on)
{
    if (on == beatLockOn.load()) return;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        lockLearner.reset();
        passLearner.reset();
        beatSeenLo = 0.0; beatSeenHi = -1.0;
        beatMismatchRun = 0;
    }
    pn::BeatObs drop[64];
    while (beatRing.drain (drop, 64) > 0) {}
    beatLockOn.store (on);
    setJobStatus (on ? "Lock to beats: on (the tempo map is learned while the DAW plays)" : "Lock to beats: off");
}

juce::String PolyTuneProcessor::beatMapString()
{
    std::lock_guard<std::mutex> lock (sessionMutex);
    return juce::String (pn::mapToString (lockLearner.map)) + " | " + juce::String (beatSeenLo, 6) + " " + juce::String (beatSeenHi, 6);
}

void PolyTuneProcessor::pollBeatLock()
{
    if (beatQuietTicks > 0) --beatQuietTicks;
    pn::BeatObs obs[512];
    size_t n = beatRing.drain (obs, 512);
    if (! beatLockOn.load()) return;
    size_t i = 0;
    while (i < n)
    {
        pn::PiecewiseMap warp;
        bool doWarp = false;
        {
            std::lock_guard<std::mutex> lock (sessionMutex);
            for (; i < n && ! doWarp; ++i)
            {
                const pn::BeatObs& o = obs[i];
                passLearner.add (o);
                if (! lockLearner.have) { lockLearner.add (o); beatSeenLo = beatSeenHi = o.sec; continue; }
                if (o.sec < beatSeenLo - 1.0e-3 || o.sec > beatSeenHi)
                {   // not played under the lock before: learn it (the material there was placed with it)
                    if (beatMismatchRun == 0)
                    {
                        lockLearner.add (o);
                        beatSeenLo = std::min (beatSeenLo, o.sec);
                        beatSeenHi = std::max (beatSeenHi, o.sec);
                    }
                    continue;
                }
                const double pred = lockLearner.map.map (o.sec);
                if (std::abs (pred - o.ppq) <= 0.004) { beatMismatchRun = 0; continue; }
                if (++beatMismatchRun < 3) continue;
                // the tempo (map) changed: move the material so it keeps its beats
                warp = pn::beatWarp (lockLearner.map, passLearner.map);
                lockLearner = passLearner;
                beatSeenLo = warp.map (beatSeenLo);           // the seen range moves with the material
                beatSeenHi = warp.map (beatSeenHi);
                if (! passLearner.map.empty())
                {
                    beatSeenLo = std::min (beatSeenLo, passLearner.map.x.front());
                    beatSeenHi = std::max (beatSeenHi, passLearner.lastSec);
                }
                beatMismatchRun = 0;
                doWarp = true;
            }
        }
        if (doWarp && ! warp.isIdentity (1.0e-6))
        {
            applyTimeWarp (warp);
            beatQuietTicks = 60;
            setJobStatus ("Tempo changed: notes and audio moved to keep their beats (tempo now "
                          + juce::String (60.0 * lockLearner.map.slopeHi, 2) + " BPM)");
        }
    }
}

void PolyTuneProcessor::applyTimeWarp (const pn::PiecewiseMap& w)
{
    const int rate = audioStore.sampleRate();
    // ---- stored audio: every run of stored seconds, time-stretched to its new place ----
    struct Run { double a, b; std::vector<float> audio; };
    std::vector<Run> runs;
    if (rate > 0)
    {
        const std::vector<int> secs = audioStore.writtenSeconds();
        size_t k = 0;
        while (k < secs.size())
        {
            size_t e = k + 1;
            while (e < secs.size() && secs[e] == secs[e - 1] + 1) ++e;
            Run r { (double) secs[k], (double) secs[e - 1] + 1.0, {} };
            r.audio.resize ((size_t) ((r.b - r.a) * rate));
            audioStore.read (r.a, r.audio.data(), (int) r.audio.size());
            runs.push_back (std::move (r));
            k = e;
        }
    }
    const pn::PiecewiseMap inv = pn::invertMap (w);
    auto stretch = [&] (const std::vector<float>& src, double srcT0, double a, double b, std::vector<float>& out, int64_t& s0)
    {
        s0 = (int64_t) std::floor (w.map (a) * rate);
        const int64_t s1 = (int64_t) std::ceil (w.map (b) * rate);
        out.assign ((size_t) std::max<int64_t> (0, s1 - s0), 0.0f);
        const int64_t base = (int64_t) std::llround (srcT0 * rate);
        const pn::SourceReader rd = [&src, base] (int64_t q0, float* dst, int len)
        {
            for (int i = 0; i < len; ++i)
            {
                const int64_t q = q0 + i - base;
                dst[i] = q >= 0 && q < (int64_t) src.size() ? src[(size_t) q] : 0.0f;
            }
        };
        pn::renderWarped (rd, inv, (double) rate, s0, (int) out.size(), out.data());
    };
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        auto& s = noteHooks.session();
        s.warp (w);
        if (s.needsPublish()) s.publish();
        noteHooks.syncCoverage();
        // takes: audio re-rendered at the new place
        struct Old { uint32_t id; double t0; std::vector<float> a; };
        std::vector<Old> old;
        for (const auto& k : takeBank.takes)
        {
            Old o { k.id, k.t0, std::vector<float> (k.audio.size()) };
            for (size_t q = 0; q < k.audio.size(); ++q) o.a[q] = (float) k.audio[q] * (1.0f / 32767.0f);
            old.push_back (std::move (o));
        }
        takeBank.warpTimes (w);
        if (rate > 0)
            for (const auto& o : old)
                if (auto* k = takeBank.find (o.id))
                {
                    std::vector<float> y;
                    int64_t s0 = 0;
                    stretch (o.a, o.t0, o.t0, o.t0 + (double) o.a.size() / rate, y, s0);
                    k->t0 = (double) s0 / rate;
                    k->setAudio (y.data(), y.size());
                    k->t1 = k->t0 + (double) y.size() / rate;
                }
    }
    if (rate > 0 && ! runs.empty())
    {
        std::vector<std::pair<int64_t, std::vector<float>>> outRuns;
        for (const auto& r : runs)
        {
            std::vector<float> y;
            int64_t s0 = 0;
            stretch (r.audio, r.a, r.a, r.b, y, s0);
            outRuns.push_back ({ s0, std::move (y) });
        }
        audioStore.clear();
        for (const auto& o : outRuns) audioStore.writeOffline ((double) o.first / rate, o.second.data(), (int) o.second.size());
    }
    if (hasImport()) { importT0 = w.map (importT0); importT1 = w.map (importT1); }
    matUndo.clear();
    matRedo.clear();
    planForce.store (true);
    followRestart.store (true);                                  // B4: input collected before the move is stale
    if (followState.load() == 2) followCooldownFor (2.0);
}

// ---- D9: takes ---------------------------------------------------------------------------------
bool PolyTuneProcessor::isTakeBusy() const noexcept
{
    return takeJob != nullptr || ! pendingTakes.empty();
}

void PolyTuneProcessor::keepUncoveredAsTakes (double a, double b)
{
    const int rate = audioStore.sampleRate();
    if (rate <= 0) return;
    auto& s = noteHooks.session();
    for (const auto& u : takeBank.uncovered (a, b))
        for (const auto& c : s.coverage())
        {
            const double x0 = std::max (u.first, c.first), x1 = std::min (u.second, c.second);
            if (x1 - x0 < 0.05) continue;
            pn::Take o;
            o.t0 = x0; o.t1 = x1; o.rate = rate;
            std::vector<float> au ((size_t) std::llround ((x1 - x0) * rate));
            audioStore.read (x0, au.data(), (int) au.size());
            o.setAudio (au.data(), au.size());
            s.extractMaterial (x0, x1, o.frames, o.bins);
            const uint32_t id = takeBank.add (std::move (o));
            takeBank.setSection (x0, x1, id, false);
        }
}

void PolyTuneProcessor::pollTakes()
{
    const int rate = audioStore.sampleRate();
    if (takeArmed.load())
    {
        const double ph = playheadSeconds.load();
        for (auto& t : takeRec) t->ensure (ph - 0.5, ph + 8.0);
    }
    for (int b = 0; b < 2; ++b)
    {
        auto& rec = *takeRec[(size_t) b];
        if (takeRecState[(size_t) b].load (std::memory_order_acquire) == 2)
        {
            const double lo = takeRecLo[(size_t) b].load(), hi = takeRecHi[(size_t) b].load();
            if (hi - lo >= 0.5 && rate > 0 && rec.sampleRate() == rate)
            {
                PendingTake p;
                p.t0 = lo;
                p.audio.resize ((size_t) std::llround ((hi - lo) * rate));
                rec.read (lo, p.audio.data(), (int) p.audio.size());
                pendingTakes.push_back (std::move (p));
            }
            rec.clear();
            if (takeArmed.load()) { const double ph = playheadSeconds.load(); rec.ensure (ph - 0.5, ph + 8.0); }
            takeRecState[(size_t) b].store (0, std::memory_order_release);
        }
        rec.collect();
    }
    if (takeJob == nullptr && ! pendingTakes.empty() && rate > 0)
    {
        PendingTake p = std::move (pendingTakes.front());
        pendingTakes.pop_front();
        pn::ImportJob::Settings st;
        st.placeAt = p.t0;
        st.mode = (int) param (apvts, "mode");
        st.quality = (int) param (apvts, "quality");
        buildParams (st.params);
        st.params.hooks = nullptr;
        st.storeRate = rate;
        st.memory = std::move (p.audio);
        st.memoryRate = (double) rate;
        takeJob = std::make_unique<pn::ImportJob> (std::move (st));
        takeJob->startThread();
        setJobStatus ("Analysing the new take ...");
    }
    if (takeJob != nullptr && takeJob->isDone())
    {
        std::unique_ptr<pn::ImportJob> job (std::move (takeJob));
        job->stopThread (2000);
        auto& r = job->result();
        if (! r.ok || r.audioRate != rate) { setJobStatus ("The take could not be analysed: " + r.error); return; }
        int number = 0;
        {
            std::lock_guard<std::mutex> lock (sessionMutex);
            auto& s = noteHooks.session();
            noteHooks.commitCoverage();
            keepUncoveredAsTakes (r.t0, r.t1);      // what was there before becomes a take too
            pn::Take k;
            k.t0 = r.t0; k.t1 = r.t0 + (double) r.audio.size() / rate; k.rate = rate;
            k.setAudio (r.audio.data(), r.audio.size());
            k.frames = r.frames;
            k.bins = r.bins;
            const uint32_t id = takeBank.add (std::move (k));
            if (const auto* kk = takeBank.find (id)) number = kk->number;
            takeBank.setSection (r.t0, r.t1, id, false);  // the DAW plays the newest take
            audioStore.clearRange (r.t0, r.t1);
            audioStore.writeOffline (r.t0, r.audio.data(), (int) r.audio.size());
            s.importMaterial (r.t0, r.t1, r.frames, r.bins);
            if (s.needsPublish()) s.publish();
            noteHooks.syncCoverage();
        }
        setJobStatus ("Take " + juce::String (number) + " recorded (" + juce::String (r.t0, 2) + " - " + juce::String (r.t1, 2) + " s)");
    }
}

bool PolyTuneProcessor::applyTakeSection (uint32_t takeId, double a, double b, bool locked)
{
    const int rate = audioStore.sampleRate();
    const pn::Take* k = takeBank.find (takeId);
    if (k == nullptr || rate <= 0 || k->rate != rate || k->audio.empty()) return false;
    a = std::max (a, k->t0);
    b = std::min (b, k->t1);
    if (b - a < 0.01) return false;
    // audio: the take over [a, b], 5 ms crossfades with what the comp had around the edges
    const double f = 0.005, xa = std::max (0.0, a - f), xb = b + f;
    const int n = (int) std::llround ((xb - xa) * rate);
    std::vector<float> old ((size_t) n), nw ((size_t) n);
    audioStore.read (xa, old.data(), n);
    k->read (xa, nw.data(), n);
    for (int i = 0; i < n; ++i)
    {
        const double t = xa + (double) i / rate;
        double wv = std::min (std::min (1.0, (t - (a - f)) / (2.0 * f)), std::min (1.0, ((b + f) - t) / (2.0 * f)));
        if (wv < 0.0 || t < k->t0 || t >= k->t1) wv = 0.0;
        old[(size_t) i] += (float) wv * (nw[(size_t) i] - old[(size_t) i]);
    }
    audioStore.writeOffline (xa, old.data(), n);
    // notes: the take's frames and waveform there
    std::vector<pn::CaptureFrame> fr;
    std::vector<pn::WaveBin> bins;
    for (const auto& x : k->frames) if (x.time >= a && x.time <= b) fr.push_back (x);
    const int64_t b0 = (int64_t) std::floor (a * pn::kWaveBinsPerSecond), b1 = (int64_t) std::ceil (b * pn::kWaveBinsPerSecond);
    for (const auto& x : k->bins) if (x.bin >= b0 && x.bin < b1) bins.push_back (x);
    auto& s = noteHooks.session();
    s.importMaterial (a, b, fr, bins);
    if (s.needsPublish()) s.publish();
    noteHooks.syncCoverage();
    takeBank.setSection (a, b, takeId, locked);
    return true;
}

bool PolyTuneProcessor::useTake (uint32_t takeId, double t0, double t1)
{
    std::vector<pn::CompSection> prev;
    double a = t0, b = t1;
    int number = 0;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        const pn::Take* k = takeBank.find (takeId);
        if (k == nullptr || k->audio.empty()) return false;
        a = std::max (t0, k->t0);
        b = std::min (t1, k->t1);
        if (b - a < 0.01) return false;
        number = k->number;
        keepUncoveredAsTakes (a, b);
        prev = takeBank.sectionsIn (a, b);
        if (! applyTakeSection (takeId, a, b, true)) return false;
    }
    const juce::String name = "Choose take " + juce::String (number);
    pushMaterialStep (name,
        [this, prev]
        {
            std::lock_guard<std::mutex> lock (sessionMutex);
            for (const auto& p : prev) applyTakeSection (p.take, p.t0, p.t1, p.locked);
        },
        [this, takeId, a, b]
        {
            std::lock_guard<std::mutex> lock (sessionMutex);
            applyTakeSection (takeId, a, b, true);
        });
    setJobStatus ("Take " + juce::String (number) + " plays " + juce::String (a, 2) + " - " + juce::String (b, 2) + " s (from the stored audio)");
    updateStorePlayback (true);
    return true;
}

std::vector<pn::AudioSidecar::TakeAudio> PolyTuneProcessor::takeAudioForSave()
{
    // sessionMutex held by the caller
    std::vector<pn::AudioSidecar::TakeAudio> out;
    const int rate = audioStore.sampleRate();
    for (const auto& k : takeBank.takes)
        if (! k.audio.empty() && k.rate == rate) out.push_back ({ k.id, k.audio });
    return out;
}

void PolyTuneProcessor::applyLoadedTakes (const pn::AudioSidecar::Loaded& l)
{
    const int rate = audioStore.sampleRate();
    if (rate <= 0) return;
    std::lock_guard<std::mutex> lock (sessionMutex);
    for (const auto& ta : l.takes)
        if (auto* k = takeBank.find (ta.id))
        {
            if (l.rate == rate) { k->audio = ta.samples; k->rate = rate; continue; }
            std::vector<float> x (ta.samples.size());
            for (size_t i = 0; i < x.size(); ++i) x[i] = (float) ta.samples[i] * (1.0f / 32767.0f);
            const std::vector<float> y = pn::ImportJob::resample (x, (double) l.rate, (double) rate);
            k->setAudio (y.data(), y.size());
            k->rate = rate;
        }
}

// ---- state -------------------------------------------------------------------------------------
void PolyTuneProcessor::saveTimelineState (juce::ValueTree& state)
{
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        if (! takeBank.empty())
        {
            const std::string blob = takeBank.serialize();
            juce::MemoryBlock mb (blob.data(), blob.size());
            state.setProperty ("noteTakes", mb.toBase64Encoding(), nullptr);
        }
        if (lockLearner.have)
        {
            state.setProperty ("beatMap", juce::String (pn::mapToString (lockLearner.map)), nullptr);
            state.setProperty ("beatSeen", juce::String (beatSeenLo, 9) + " " + juce::String (beatSeenHi, 9), nullptr);
        }
    }
    state.setProperty ("beatLock", beatLockOn.load(), nullptr);
    state.setProperty ("followClips", followClips.load(), nullptr);
    state.setProperty ("newTakes", newTakeMode.load(), nullptr);
    state.setProperty ("hqExport", hqExport.load(), nullptr);
}

void PolyTuneProcessor::loadTimelineState (juce::ValueTree& state)
{
    const juce::String takes = state.getProperty ("noteTakes").toString();
    const juce::String beatMap = state.getProperty ("beatMap").toString(), seen = state.getProperty ("beatSeen").toString();
    beatLockOn.store ((bool) state.getProperty ("beatLock", false));
    followClips.store ((bool) state.getProperty ("followClips", true));
    newTakeMode.store ((bool) state.getProperty ("newTakes", false));
    hqExport.store ((bool) state.getProperty ("hqExport", false));
    for (const char* id : { "noteTakes", "beatMap", "beatSeen", "beatLock", "followClips", "newTakes", "hqExport" })
        state.removeProperty (id, nullptr);
    std::lock_guard<std::mutex> lock (sessionMutex);
    takeBank.clear();
    juce::MemoryBlock mb;
    if (takes.isNotEmpty() && mb.fromBase64Encoding (takes))
        takeBank.deserialize (std::string ((const char*) mb.getData(), mb.getSize()));
    lockLearner.reset();
    passLearner.reset();
    beatMismatchRun = 0;
    if (beatMap.isNotEmpty() && pn::mapFromString (beatMap.toStdString(), lockLearner.map))
    {
        lockLearner.have = true;
        lockLearner.lastSec = lockLearner.map.x.back();
        const auto parts = juce::StringArray::fromTokens (seen, " ", "");
        if (parts.size() == 2) { beatSeenLo = parts[0].getDoubleValue(); beatSeenHi = parts[1].getDoubleValue(); }
    }
    matUndo.clear();
    matRedo.clear();
    planForce.store (true);
}

// ---- A6: offline render (normal / HQ) --------------------------------------------------------------
bool PolyTuneProcessor::renderOfflineImpl (double t0, double t1, juce::AudioBuffer<float>& out, int& rate, bool hq)
{
    rate = audioStore.sampleRate();
    if (rate <= 0 || ! (t1 > t0) || t0 < 0.0 || t1 - t0 > 30.0 * 60.0) return false;
    const int mode = (int) param (apvts, "mode");
    std::unique_ptr<polytune::TunerEngine> eng;
    if (hq)
    {   // RENDER HQ: the phase vocoder with an 8192-sample window (one voice in mono mode)
        auto pt = std::make_unique<polytune::PolyTuner>();
        pt->setQuality (2);
        eng = std::move (pt);
    }
    else if (mode == 0) eng = std::make_unique<polytune::MonoTuner>();
    else { auto pt = std::make_unique<polytune::PolyTuner>(); pt->setQuality ((int) param (apvts, "quality")); eng = std::move (pt); }
    const int block = 512;
    eng->prepare ((double) rate, block);
    polytune::TunerParams p;
    buildParams (p);
    p.useMidiTargets = false;   // no MIDI while rendering offline
    if (hq && mode == 0) p.maxVoices = 1;
    p.hooks = &noteHooks.overrideOnly();
    const auto baseMask = p.pitchClassMask, baseBypass = p.pitchClassBypass;   // Phase 3: CHORD TARGETS
    const int lat = eng->latencySamples();
    const int64_t s0 = (int64_t) std::llround (t0 * rate), s1 = (int64_t) std::llround (t1 * rate);
    const int64_t pre = (int64_t) (rate / 2);
    const int len = (int) (s1 - s0);
    out.setSize (1, len);
    out.clear();
    float* o = out.getWritePointer (0);
    const float w = param (apvts, "mix") * 0.01f;
    const float g = juce::Decibels::decibelsToGain (param (apvts, "output"));
    std::vector<float> buf ((size_t) block);
    // ==== CHARACTER (F4): the lead's character, on the tuned / dry mix like the live path ====
    const auto chr = characterSettings (false);
    const bool chrOn = ! chr.neutral();
    polytune::VoiceCharacter chrFx;
    std::vector<float> dryLine;   // the input, delayed by the engine latency (ring of lat + block)
    if (chrOn)
    {
        chrFx.prepare ((double) rate, true);
        dryLine.assign ((size_t) (lat + block), 0.0f);
    }
    size_t dryPos = 0;
    // ==== end of CHARACTER ====
    for (int64_t idx = s0 - pre; idx < s1 + lat; idx += block)
    {
        const double t = (double) idx / rate;
        storePlayback.read (audioStore, t, buf.data(), block);   // timing edits / chosen takes included
        if (chrOn)   // ==== CHARACTER (F4): keep the input for the dry part of the mix ====
            for (int i = 0; i < block; ++i) dryLine[(dryPos + (size_t) lat + (size_t) i) % dryLine.size()] = buf[(size_t) i];
        p.blockStartTime = t;
        multiChordTargetsAt (p, t, baseMask, baseBypass);         // Phase 3: CHORD TARGETS
        eng->process (buf.data(), block, p);
        if (chrOn)   // ==== CHARACTER (F4) ====
        {
            for (int i = 0; i < block; ++i)
            {
                const float d = dryLine[(dryPos + (size_t) i) % dryLine.size()];
                buf[(size_t) i] = w * buf[(size_t) i] + (1.0f - w) * d;
            }
            dryPos = (dryPos + (size_t) block) % dryLine.size();
            float* chs[1] { buf.data() };
            chrFx.process (chs, 1, block, chr, polytune::characterHint (*eng, p.transposeSemis, p.referenceA4),
                           polytune::characterHintDelay (lat, ! hq && mode == 0, (double) rate));
        }
        for (int i = 0; i < block; ++i)
        {
            const int64_t outIdx = idx + i - lat;   // output sample i is the input from `lat` samples earlier
            if (outIdx < s0 || outIdx >= s1) continue;
            o[outIdx - s0] = buf[(size_t) i];
        }
    }
    if (w < 0.999f && ! chrOn)   // (CHARACTER on: the dry part was mixed in above)
    {
        std::vector<float> d ((size_t) len);
        storePlayback.read (audioStore, t0, d.data(), len);
        for (int i = 0; i < len; ++i) o[i] = w * o[i] + (1.0f - w) * d[(size_t) i];
    }
    const int fade = juce::jmin (len / 2, (int) (0.005 * rate));
    for (int i = 0; i < len; ++i)
    {
        float f = g;
        if (i < fade) f *= (float) i / (float) fade;
        if (len - 1 - i < fade) f *= (float) (len - 1 - i) / (float) fade;
        o[i] *= f;
    }
    return true;
}
