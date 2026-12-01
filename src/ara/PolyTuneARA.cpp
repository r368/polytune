// PolyTune as an ARA 2 plug-in: document controller, model objects, analysis jobs, archive,
// note content readers and the playback renderer. See PolyTuneARA.h.
#include "PolyTuneARA.h"

#if JucePlugin_Enable_ARA

#include "../notes/NoteTools.h"
#include "../notes/StorePlayback.h"
#include "../notes/TimeStretch.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace polytune::ara {

namespace pn = polytune::notes;

namespace
{
    constexpr double kMaxSourceSeconds = 60.0 * 60.0;   // longest audio source read (analysis: 30 min)
    constexpr const char* kArchiveMagic = "PolyTuneARA";
    constexpr int kArchiveVersion = 1;

    // Note edits of a rendered modification as the engines see them (a private table, no capture).
    struct TableHooks : polytune::PitchHooks
    {
        const pn::OverrideTable* table = nullptr;
        bool on = true;
        bool overrideTarget (double t, float d, float& tg) const override { return on && table != nullptr && table->lookup (t, d, tg); }
        bool noteExtras (double t, float d, float& f, float& g) const override { return on && table != nullptr && table->extras (t, d, f, g); }
    };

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

    // TIME tool edits: the timed stretches of `x` are replaced by the time-stretched source (WSOLA),
    // with 10 ms raised-cosine crossfades, exactly as the plug-in's from-store playback does.
    void applyTiming (std::vector<float>& x, const pn::PiecewiseMap& map, const std::vector<std::pair<double, double>>& warped, double rate)
    {
        if (map.empty() || warped.empty() || x.empty()) return;
        const std::vector<float> src = x;
        const pn::SourceReader reader = [&src] (int64_t s0, float* dst, int len)
        {
            for (int i = 0; i < len; ++i)
            {
                const int64_t k = s0 + i;
                dst[i] = k >= 0 && k < (int64_t) src.size() ? src[(size_t) k] : 0.0f;
            }
        };
        pn::StorePlan plan;
        plan.rate = (int) std::lround (rate);
        const double margin = 0.012;
        const int fade = (int) std::lround (0.010 * rate);
        for (const auto& r : mergeRanges (warped, 2.0 * margin))
        {
            pn::StoreRegion reg;
            const double a = std::max (0.0, r.first - margin), b = r.second + margin;
            reg.s0 = (int64_t) std::floor (a * rate);
            const int64_t s1 = std::min ((int64_t) std::ceil (b * rate), (int64_t) src.size());
            if (s1 - reg.s0 <= 2 * fade) continue;
            reg.audio.assign ((size_t) (s1 - reg.s0), 0.0f);
            reg.fade = fade;
            pn::renderWarped (reader, map, rate, reg.s0, (int) reg.audio.size(), reg.audio.data());
            plan.regions.push_back (std::move (reg));
        }
        float* ch[1] = { x.data() };
        plan.apply (0, ch, 1, (int) x.size());
    }

    class NotesReader : public ARA::PlugIn::ContentReader
    {
    public:
        explicit NotesReader (std::vector<ARA::ARAContentNote> n) : notes (std::move (n)) {}
        ARA::ARAInt32 getEventCount() noexcept override { return (ARA::ARAInt32) notes.size(); }
        const void* getDataForEvent (ARA::ARAInt32 i) noexcept override
        {
            return i >= 0 && i < (ARA::ARAInt32) notes.size() ? &notes[(size_t) i] : nullptr;
        }
    private:
        std::vector<ARA::ARAContentNote> notes;
    };

    void rangeOf (const ARA::ARAContentTimeRange* range, double& from, double& to)
    {
        from = -1.0e18; to = 1.0e18;
        if (range != nullptr) { from = range->start; to = range->start + range->duration; }
    }
}

std::vector<ARA::ARAContentNote> notesForARA (const pn::NoteSession& s, bool edited, double offset, double from, double to)
{
    std::vector<ARA::ARAContentNote> out;
    for (const pn::Note& n : s.notes())
    {
        const double a = edited ? n.outStart() : n.start, b = edited ? n.outEnd() : n.end;
        if (b <= from || a >= to) continue;
        if (edited && n.fx.muted) continue;
        const float m = edited ? pn::soundingCentre (n) : n.originalCentre;
        ARA::ARAContentNote c {};
        c.frequency = std::isfinite (m) ? (float) (440.0 * std::pow (2.0, ((double) m - 69.0) / 12.0)) : ARA::kARAInvalidFrequency;
        c.pitchNumber = std::isfinite (m) ? (ARA::ARAPitchNumber) std::lround (m) : ARA::kARAInvalidPitchNumber;
        const float db = n.peakAmp > 0.0f ? 20.0f * std::log10 (n.peakAmp) + (edited ? n.fx.gainDb : 0.0f) : -60.0f;
        c.volume = juce::jlimit (0.0f, 1.0f, (db + 60.0f) / 60.0f);
        c.startPosition = a + offset;
        c.attackDuration = std::max (0.0, std::min (n.stableStart - n.start, b - a));
        c.noteDuration = b - a;
        c.signalDuration = b - a;
        out.push_back (c);
    }
    std::stable_sort (out.begin(), out.end(), [] (const ARA::ARAContentNote& x, const ARA::ARAContentNote& y) { return x.startPosition < y.startPosition; });
    return out;
}

// =====================================================================================
//  model objects
// =====================================================================================
AudioSource::AudioSource (juce::ARADocument* document, ARA::ARAAudioSourceHostRef hostRef)
    : juce::ARAAudioSource (document, hostRef) {}

AudioSource::~AudioSource() { job.reset(); }

float AudioSource::progress() const { return job != nullptr ? job->progress() : (analysed ? 1.0f : 0.0f); }

AudioModification::AudioModification (juce::ARAAudioSource* src, ARA::ARAAudioModificationHostRef hostRef,
                                      const juce::ARAAudioModification* clone)
    : juce::ARAAudioModification (src, hostRef, clone)
{
    if (const auto* c = dynamic_cast<const AudioModification*> (clone); c != nullptr && c->hasSession)
    {
        session = c->session;           // a duplicated clip keeps its edits
        hasSession = true;
    }
    else if (auto* s = source(); s != nullptr && s->analysed)
    {
        session = s->analysis;
        hasSession = true;
    }
}

// =====================================================================================
//  SourceJob
// =====================================================================================
SourceJob::SourceJob (AudioSource& source, std::shared_ptr<const SourceAudio> haveAudio, bool analyseIn,
                      pn::ImportJob::Settings settings)
    : juce::Thread ("PolyTune ARA analysis"), analyse (analyseIn),
      reader (haveAudio == nullptr ? std::make_unique<juce::ARAAudioSourceReader> (&source) : nullptr),
      have (std::move (haveAudio)), analysisSettings (std::move (settings))
{
    analysisSettings.placeAt = 0.0;
    analysisSettings.file = juce::File();
}

SourceJob::~SourceJob()
{
    cancel();
    stopThread (30000);
    reader.reset();
}

void SourceJob::cancel()
{
    signalThreadShouldExit();
    if (auto* a = runningAnalysis.load()) a->signalThreadShouldExit();   // ImportJob polls its own flag
}

float SourceJob::progress() const noexcept
{
    const float r = readProgress.load();
    if (! analyse) return r;
    const auto* job = runningAnalysis.load();
    const float a = job != nullptr ? job->progress() : (done.load() ? 1.0f : 0.0f);
    return (have != nullptr ? 0.0f : 0.15f * r) + (have != nullptr ? 1.0f : 0.85f) * a;
}

void SourceJob::run()
{
    if (have != nullptr) audio = have;
    else
    {
        if (reader == nullptr || ! reader->isValid()) { error = "The host gave no access to the clip's audio"; done.store (true); return; }
        const double rate = reader->sampleRate;
        const int numCh = (int) reader->numChannels;
        const juce::int64 len = reader->lengthInSamples;
        if (! (rate >= 8000.0 && rate <= 768000.0) || numCh <= 0 || len <= 0) { error = "The clip has no audio"; done.store (true); return; }
        if ((double) len / rate > kMaxSourceSeconds) { error = "The clip's audio is longer than 60 minutes"; done.store (true); return; }
        auto a = std::make_shared<SourceAudio>();
        a->rate = rate;
        a->numChannels = numCh;
        const int keep = numCh == 2 ? 2 : 1;   // stereo is rendered per channel, anything else as mono
        a->channels.assign ((size_t) keep, std::vector<float> ((size_t) len, 0.0f));
        a->mono.assign ((size_t) len, 0.0f);
        const int chunk = 32768;
        juce::AudioBuffer<float> buf (numCh, chunk);
        for (juce::int64 pos = 0; pos < len; pos += chunk)
        {
            const int n = (int) std::min ((juce::int64) chunk, len - pos);
            int tries = 0;
            // a read fails while the host has sample access off (or is editing): retry for ~3 s
            while (! reader->read (buf.getArrayOfWritePointers(), numCh, pos, n))
            {
                if (threadShouldExit()) { error = "Cancelled"; done.store (true); return; }
                if (++tries > 300) { error = "Can't read the clip's audio from the host"; done.store (true); return; }
                juce::Thread::sleep (10);
            }
            if (threadShouldExit()) { error = "Cancelled"; done.store (true); return; }
            for (int c = 0; c < numCh; ++c)
            {
                const float* src = buf.getReadPointer (c);
                float* m = a->mono.data() + pos;
                for (int i = 0; i < n; ++i) m[i] += src[i];
                if (c < keep && keep == 2) std::copy (src, src + n, a->channels[(size_t) c].begin() + (long) pos);
            }
            const float inv = 1.0f / (float) numCh;
            for (int i = 0; i < n; ++i) a->mono[(size_t) (pos + i)] *= inv;
            readProgress.store ((float) (pos + n) / (float) len);
        }
        if (keep == 1) a->channels[0] = a->mono;
        audio = a;
    }
    if (analyse && ! threadShouldExit())
    {
        analysisSettings.memory = audio->mono;
        analysisSettings.memoryRate = audio->rate;
        analysisSettings.storeRate = (int) std::lround (audio->rate);
        analysisJob = std::make_unique<pn::ImportJob> (std::move (analysisSettings));
        runningAnalysis.store (analysisJob.get());
        if (threadShouldExit()) analysisJob->signalThreadShouldExit();   // cancelled while it was created
        analysisJob->runNow();
        auto& r = analysisJob->result();
        analysed = r.ok;
        if (! r.ok) error = "Analysis: " + r.error;
        r.audio.clear(); r.audio.shrink_to_fit();       // the source audio is kept in `audio`
        r.alignRef.clear(); r.alignRef.shrink_to_fit();
    }
    ok = audio != nullptr && ! threadShouldExit();
    done.store (true);
}

// =====================================================================================
//  RenderEngine
// =====================================================================================
RenderEngine::RenderEngine()
{
    worker_ = std::thread ([this] { workerLoop(); });
}

RenderEngine::~RenderEngine()
{
    {
        std::lock_guard<std::mutex> l (qm_);
        quit_ = true;
        queue_.clear();
    }
    qcv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

RenderEngine::Slot* RenderEngine::findSlot (const juce::ARAAudioModification* mod) const noexcept
{
    if (mod == nullptr) return nullptr;
    for (auto& s : slots_)
        if (s.mod.load (std::memory_order_acquire) == mod) return &s;
    return nullptr;
}

bool RenderEngine::want (const juce::ARAAudioModification* mod, uint64_t key, std::shared_ptr<const SourceAudio> dry,
                         const std::function<RenderJob()>& makeJob)
{
    if (mod == nullptr) return false;
    {
        std::lock_guard<std::mutex> l (mutex_);
        Slot* s = findSlot (mod);
        if (s == nullptr)
        {
            for (auto& x : slots_)
                if (x.mod.load() == nullptr) { s = &x; break; }
            if (s == nullptr) return false;
            s->wanted.store (0); s->have.store (0);
            s->audio.store (nullptr); s->dry.store (nullptr);
            s->mod.store (mod, std::memory_order_release);
        }
        const size_t i = (size_t) (s - slots_.data());
        if (ownedDry_[i] != dry)
        {
            if (ownedDry_[i] != nullptr) retired_.push_back (ownedDry_[i]);
            ownedDry_[i] = dry;
            s->dry.store (dry.get(), std::memory_order_release);
        }
        if (s->wanted.load() == key) return true;
        s->wanted.store (key);
    }
    RenderJob job = makeJob();
    job.mod = mod;
    job.key = key;
    {
        std::lock_guard<std::mutex> l (qm_);
        queue_.erase (std::remove_if (queue_.begin(), queue_.end(), [mod] (const RenderJob& j) { return j.mod == mod; }), queue_.end());
        queue_.push_back (std::move (job));
    }
    qcv_.notify_one();
    return true;
}

void RenderEngine::forget (const juce::ARAAudioModification* mod)
{
    {
        std::lock_guard<std::mutex> l (qm_);
        queue_.erase (std::remove_if (queue_.begin(), queue_.end(), [mod] (const RenderJob& j) { return j.mod == mod; }), queue_.end());
    }
    std::lock_guard<std::mutex> l (mutex_);
    Slot* s = findSlot (mod);
    if (s == nullptr) return;
    const size_t i = (size_t) (s - slots_.data());
    s->mod.store (nullptr, std::memory_order_release);
    s->audio.store (nullptr);
    s->dry.store (nullptr);
    s->wanted.store (0); s->have.store (0);
    if (ownedAudio_[i] != nullptr) retired_.push_back (std::move (ownedAudio_[i]));
    if (ownedDry_[i] != nullptr) retired_.push_back (std::move (ownedDry_[i]));
    ownedAudio_[i].reset(); ownedDry_[i].reset();
    finished_.erase (std::remove (finished_.begin(), finished_.end(), mod), finished_.end());
}

void RenderEngine::forgetAll()
{
    std::vector<const juce::ARAAudioModification*> mods;
    for (auto& s : slots_) if (auto* m = s.mod.load()) mods.push_back (m);
    for (auto* m : mods) forget (m);
}

bool RenderEngine::hasRender (const juce::ARAAudioModification* mod, uint64_t key) const
{
    const Slot* s = findSlot (mod);
    return s != nullptr && s->have.load() == key && s->audio.load() != nullptr;
}

bool RenderEngine::isBusy() const
{
    {
        std::lock_guard<std::mutex> l (const_cast<std::mutex&> (qm_));
        if (! queue_.empty()) return true;
    }
    if (running_.load()) return true;
    for (auto& s : slots_)
        if (s.mod.load() != nullptr && s.wanted.load() != 0 && s.wanted.load() != s.have.load()) return true;
    return false;
}

std::vector<const juce::ARAAudioModification*> RenderEngine::takeFinished()
{
    std::lock_guard<std::mutex> l (mutex_);
    std::vector<const juce::ARAAudioModification*> out;
    out.swap (finished_);
    return out;
}

void RenderEngine::collect()
{
    std::lock_guard<std::mutex> l (mutex_);
    if (retired_.empty() || readers_.load (std::memory_order_seq_cst) != 0) return;
    retired_.clear();
}

void RenderEngine::publish (const juce::ARAAudioModification* mod, uint64_t key, std::shared_ptr<const RenderedAudio> audio)
{
    std::lock_guard<std::mutex> l (mutex_);
    Slot* s = findSlot (mod);
    if (s == nullptr) return;   // forgotten meanwhile
    const size_t i = (size_t) (s - slots_.data());
    if (ownedAudio_[i] != nullptr) retired_.push_back (std::move (ownedAudio_[i]));
    ownedAudio_[i] = std::move (audio);
    s->audio.store (ownedAudio_[i].get(), std::memory_order_seq_cst);
    s->have.store (key, std::memory_order_seq_cst);
    finished_.push_back (mod);
    rendersDone_.fetch_add (1);
}

void RenderEngine::workerLoop()
{
    for (;;)
    {
        RenderJob job;
        {
            std::unique_lock<std::mutex> l (qm_);
            qcv_.wait (l, [this] { return quit_ || ! queue_.empty(); });
            if (quit_) return;
            job = std::move (queue_.front());
            queue_.pop_front();
            running_.store (true);
        }
        runJob (job);
        running_.store (false);
    }
}

void RenderEngine::runJob (RenderJob& job)
{
    if (job.source == nullptr || job.source->length() == 0 || ! (job.rate > 0.0)) return;
    const SourceAudio& src = *job.source;
    const double rate = job.rate;
    const int nch = src.channels.size() == 2 ? 2 : 1;
    const auto superseded = [this, &job]
    {
        { std::lock_guard<std::mutex> l (qm_); if (quit_) return true; }
        const Slot* s = findSlot (job.mod);
        return s == nullptr || s->wanted.load() != job.key;   // a newer render is wanted: stop this one
    };
    std::vector<std::vector<float>> in ((size_t) nch);
    for (int c = 0; c < nch; ++c)
    {
        const std::vector<float>& x = nch == 2 ? src.channels[(size_t) c] : src.mono;
        in[(size_t) c] = std::abs (src.rate - rate) < 1.0e-6 ? x : pn::ImportJob::resample (x, src.rate, rate);
        applyTiming (in[(size_t) c], job.timing, job.warped, rate);
        if (superseded()) return;
    }
    TableHooks hooks;
    hooks.table = job.table.get();
    hooks.on = job.editsOn;
    auto out = std::make_shared<RenderedAudio>();
    out->rate = rate;
    out->key = job.key;
    out->channels.resize ((size_t) nch);
    for (int c = 0; c < nch; ++c)
    {
        const std::vector<float>& x = in[(size_t) c];
        auto& y = out->channels[(size_t) c];
        y.assign (x.size(), 0.0f);
        const pn::RenderInput reader = [&x] (int64_t s0, float* dst, int len)
        {
            for (int i = 0; i < len; ++i)
            {
                const int64_t k = s0 + i;
                dst[i] = k >= 0 && k < (int64_t) x.size() ? x[(size_t) k] : 0.0f;
            }
        };
        int blocks = 0;
        if (! pn::renderCorrected (reader, rate, 0, (int64_t) x.size(), job.settings, &hooks, y.data(), {},
                                   [&] { return (++blocks & 63) == 0 && superseded(); }))
            return;
    }
    publish (job.mod, job.key, std::move (out));
}

void RenderEngine::render (const std::vector<juce::ARAPlaybackRegion*>& regions, juce::AudioBuffer<float>& out,
                           int64_t songSample, bool waitForRenders) noexcept
{
    juce::ignoreUnused (waitForRenders);
    const int n = out.getNumSamples(), outCh = out.getNumChannels();
    out.clear();
    const double rate = rate_.load();
    if (! (rate > 0.0) || n <= 0 || outCh <= 0) return;
    readers_.fetch_add (1, std::memory_order_seq_cst);
    for (auto* region : regions)
    {
        if (region == nullptr) continue;
        const auto range = region->getSampleRange (rate, juce::ARAPlaybackRegion::IncludeHeadAndTail::no);
        const int64_t a = std::max ((int64_t) range.getStart(), songSample), b = std::min ((int64_t) range.getEnd(), songSample + n);
        if (a >= b) continue;
        const Slot* s = findSlot (region->getAudioModification());
        if (s == nullptr) continue;
        const int64_t off = (int64_t) ARA::samplePositionAtTime (region->getStartInAudioModificationTime(), rate) - (int64_t) range.getStart();
        const std::vector<float>* ch[2] { nullptr, nullptr };
        int nIn = 0;
        if (const RenderedAudio* ra = s->audio.load (std::memory_order_seq_cst); ra != nullptr && ra->rate == rate && ! ra->channels.empty())
        {
            nIn = (int) std::min<size_t> (2, ra->channels.size());
            for (int c = 0; c < nIn; ++c) ch[c] = &ra->channels[(size_t) c];
        }
        else if (const SourceAudio* d = s->dry.load (std::memory_order_seq_cst); d != nullptr && d->rate == rate && ! d->channels.empty())
        {   // not rendered yet: the dry clip
            nIn = (int) std::min<size_t> (2, d->channels.size());
            for (int c = 0; c < nIn; ++c) ch[c] = &d->channels[(size_t) c];
        }
        if (nIn == 0) continue;
        const int64_t len = (int64_t) ch[0]->size();
        for (int c = 0; c < outCh; ++c)
        {
            float* dst = out.getWritePointer (c);
            const bool mixDown = outCh == 1 && nIn == 2;
            const std::vector<float>& x = *ch[std::min (c, nIn - 1)];
            for (int64_t i = a; i < b; ++i)
            {
                const int64_t k = i + off;
                if (k < 0 || k >= len) continue;
                dst[i - songSample] += mixDown ? 0.5f * ((*ch[0])[(size_t) k] + (*ch[1])[(size_t) k]) : x[(size_t) k];
            }
        }
    }
    readers_.fetch_sub (1, std::memory_order_seq_cst);
}

// =====================================================================================
//  instance roles
// =====================================================================================
void PlaybackRenderer::prepareToPlay (double sampleRate, int maximumSamplesPerBlock, int numChannels,
                                      juce::AudioProcessor::ProcessingPrecision precision, AlwaysNonRealtime nonRealtime)
{
    juce::ARAPlaybackRenderer::prepareToPlay (sampleRate, maximumSamplesPerBlock, numChannels, precision, nonRealtime);
    rate = sampleRate;
}

void PlaybackRenderer::releaseResources()
{
    juce::ARAPlaybackRenderer::releaseResources();
}

bool PlaybackRenderer::processBlock (juce::AudioBuffer<float>& buffer, juce::AudioProcessor::Realtime realtime,
                                     const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept
{
    auto* dc = DocumentController::of (getDocumentController());
    RenderEngine* e = engine.load();
    if (dc == nullptr || e == nullptr || ! positionInfo.getIsPlaying()) { buffer.clear(); return true; }
    int64_t song = 0;
    if (auto s = positionInfo.getTimeInSamples()) song = (int64_t) *s;
    else if (auto t = positionInfo.getTimeInSeconds()) song = (int64_t) std::llround (*t * rate);

    if (realtime == juce::AudioProcessor::Realtime::no)
    {
        // An offline render (export / bounce) waits for renders in progress (bounded), so it never
        // gets yesterday's edits. It never waits while the host edits the model.
        const auto t0 = std::chrono::steady_clock::now();
        for (;;)
        {
            if (! dc->enterRender()) break;
            const bool busy = e->isBusy();
            dc->exitRender();
            if (! busy || std::chrono::steady_clock::now() - t0 > std::chrono::seconds (120)) break;
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
    }
    if (! dc->enterRender()) { buffer.clear(); return true; }
    e->render (getPlaybackRegions(), buffer, song, realtime == juce::AudioProcessor::Realtime::no);
    dc->exitRender();
    return true;
}

void EditorView::doNotifySelection (const ARA::PlugIn::ViewSelection* selection) noexcept
{
    juce::ARAEditorView::doNotifySelection (selection);
    selectedRegions.clear();
    if (selection != nullptr)
        selectedRegions = selection->getEffectivePlaybackRegions<juce::ARAPlaybackRegion>();
    ++selectionCount;
}

void EditorView::forget (const void* object)
{
    selectedRegions.erase (std::remove_if (selectedRegions.begin(), selectedRegions.end(), [object] (juce::ARAPlaybackRegion* r)
    {
        return (const void*) r == object
            || (const void*) static_cast<juce::ARAAudioModification*> (r->getAudioModification()) == object
            || (const void*) static_cast<juce::ARAAudioSource*> (r->getAudioModification()->getAudioSource()) == object;
    }), selectedRegions.end());
}

// =====================================================================================
//  DocumentController
// =====================================================================================
DocumentController::DocumentController (const ARA::PlugIn::PlugInEntry* entry, const ARA::ARADocumentControllerHostInstance* instance)
    : juce::ARADocumentControllerSpecialisation (entry, instance)
{
    startTimerHz (20);
}

DocumentController::~DocumentController()
{
    stopTimer();
    for (auto* i : instances) i->araDocumentGone();
    instances.clear();
}

bool DocumentController::enterRender() noexcept
{
    rendering.fetch_add (1, std::memory_order_seq_cst);
    if (editing.load (std::memory_order_seq_cst) != 0)
    {
        rendering.fetch_sub (1, std::memory_order_seq_cst);
        return false;
    }
    return true;
}

void DocumentController::exitRender() noexcept { rendering.fetch_sub (1, std::memory_order_seq_cst); }

void DocumentController::willBeginEditing (juce::ARADocument*)
{
    inEdit = true;
    editing.store (1, std::memory_order_seq_cst);
    while (rendering.load (std::memory_order_seq_cst) != 0) std::this_thread::yield();
}

void DocumentController::didEndEditing (juce::ARADocument*)
{
    editing.store (0, std::memory_order_seq_cst);
    inEdit = false;
}

void DocumentController::addInstance (Instance* i)
{
    if (std::find (instances.begin(), instances.end(), i) == instances.end()) instances.push_back (i);
}

void DocumentController::removeInstance (Instance* i)
{
    instances.erase (std::remove (instances.begin(), instances.end(), i), instances.end());
}

void DocumentController::notifyDestroy (const void* object)
{
    for (auto* i : instances) i->araWillDestroy (object);
}

juce::ARAAudioSource* DocumentController::doCreateAudioSource (juce::ARADocument* document, ARA::ARAAudioSourceHostRef hostRef) noexcept
{
    return new AudioSource (document, hostRef);
}

juce::ARAAudioModification* DocumentController::doCreateAudioModification (juce::ARAAudioSource* source, ARA::ARAAudioModificationHostRef hostRef,
                                                                          const juce::ARAAudioModification* clone) noexcept
{
    return new AudioModification (source, hostRef, clone);
}

juce::ARAPlaybackRenderer* DocumentController::doCreatePlaybackRenderer() noexcept { return new PlaybackRenderer (getDocumentController()); }
juce::ARAEditorView* DocumentController::doCreateEditorView() noexcept { return new EditorView (getDocumentController()); }

// ---- jobs ---------------------------------------------------------------------------------------
void DocumentController::startJob (AudioSource& s)
{
    pn::ImportJob::Settings st;
    st.mode = 0;
    if (! instances.empty()) instances.front()->araAnalysisSettings (st);
    const bool analyse = ! s.analysed;
    if (analyse)
    {
        s.notifyAnalysisProgressStarted();
        analysesStarted.fetch_add (1);
    }
    s.job = std::make_unique<SourceJob> (s, s.audio, analyse, std::move (st));
    s.job->startThread (juce::Thread::Priority::low);
}

void DocumentController::finishJob (AudioSource& s)
{
    std::unique_ptr<SourceJob> job (std::move (s.job));
    job->stopThread (2000);
    if (job->audio != nullptr && job->audio != s.audio)
    {
        s.audio = job->audio;
        ++s.audioRevision;
        readsFinished.fetch_add (1);
    }
    if (! job->ok || (job->analyse && ! job->analysed))
    {
        s.failed = true;   // retried when the host enables sample access again or changes the content
        s.error = job->error;
    }
    else
    {
        s.failed = false;
        s.error.clear();
    }
    if (job->analyse)
    {
        if (job->analysed && ! s.analysed)   // (a restore may have brought the analysis meanwhile)
        {
            const auto& r = job->analysisJob->result();
            pn::NoteSession fresh;
            fresh.importMaterial (r.t0, r.t1, r.frames, r.bins);
            s.analysis = fresh;
            s.analysed = true;
            ++s.analysisRevision;
            for (auto* m : s.getAudioModifications<AudioModification>())
            {
                if (! m->hasSession) { m->session = s.analysis; m->hasSession = true; }
                else m->session.importMaterial (r.t0, r.t1, r.frames, r.bins);   // new content: edits move to matching notes
                ++m->editRevision;
                m->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), true);
                for (auto* pr : m->getPlaybackRegions()) pr->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), true);
            }
            s.notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), true);
            analysesFinished.fetch_add (1);
        }
        s.notifyAnalysisProgressCompleted();
    }
}

void DocumentController::pollJobs()
{
    if (inEdit) return;
    auto* doc = getDocument();
    if (doc == nullptr) return;
    for (auto* s : doc->getAudioSources<AudioSource>())
    {
        if (s->job != nullptr)
        {
            if (s->job->isDone()) finishJob (*s);
            else if (s->job->analyse) s->notifyAnalysisProgressUpdated (juce::jlimit (0.0f, 1.0f, s->job->progress()));
            continue;
        }
        const bool needAudio = s->audio == nullptr, needAnalysis = ! s->analysed;
        if ((needAudio || needAnalysis) && ! s->failed && s->isSampleAccessEnabled() && ! s->isDeactivatedForUndoHistory())
            startJob (*s);
    }
}

void DocumentController::invalidateSource (AudioSource& s)
{
    if (s.job != nullptr)
    {
        const bool wasAnalysing = s.job->analyse;
        s.job.reset();
        if (wasAnalysing) s.notifyAnalysisProgressCompleted();
    }
    if (s.audio != nullptr) { s.audio.reset(); ++s.audioRevision; }
    s.analysed = false;   // the modifications keep their sessions; the new analysis is merged into them
    s.failed = false;
    s.error.clear();
}

juce::String DocumentController::sourceStatus (const AudioSource* s) const
{
    if (s == nullptr) return {};
    if (s->job != nullptr)
        return (s->job->analyse ? "analysing " : "reading ") + juce::String (juce::roundToInt (100.0f * s->job->progress())) + "%";
    if (s->failed) return "error: " + s->error;
    if (! s->isSampleAccessEnabled() && s->audio == nullptr) return "waiting for the host";
    if (! s->analysed) return "waiting";
    return "analysed";
}

void DocumentController::modificationEdited (AudioModification& mod)
{
    mod.notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), true);
    for (auto* r : mod.getPlaybackRegions()) r->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), true);
}

// ---- model listeners --------------------------------------------------------------------------
void DocumentController::willUpdateAudioSourceProperties (juce::ARAAudioSource* src, juce::ARAAudioSource::PropertiesPtr p)
{
    auto* s = static_cast<AudioSource*> (src);
    if (p->sampleRate != s->getSampleRate() || p->sampleCount != s->getSampleCount() || p->channelCount != s->getChannelCount())
        invalidateSource (*s);
}

void DocumentController::doUpdateAudioSourceContent (juce::ARAAudioSource* src, juce::ARAContentUpdateScopes scopes)
{
    if (scopes.affectSamples()) invalidateSource (*static_cast<AudioSource*> (src));
}

void DocumentController::didEnableAudioSourceSamplesAccess (juce::ARAAudioSource* src, bool enable)
{
    if (enable) static_cast<AudioSource*> (src)->failed = false;   // retry a read that failed while it was off
}

void DocumentController::willDestroyAudioSource (juce::ARAAudioSource* src)
{
    auto* s = static_cast<AudioSource*> (src);
    s->job.reset();
    notifyDestroy (static_cast<const juce::ARAAudioSource*> (src));
}

void DocumentController::willDestroyAudioModification (juce::ARAAudioModification* m)
{
    notifyDestroy (static_cast<const juce::ARAAudioModification*> (m));
}

void DocumentController::willDestroyPlaybackRegion (juce::ARAPlaybackRegion* r)
{
    notifyDestroy (static_cast<const juce::ARAPlaybackRegion*> (r));
}

// ---- archive ------------------------------------------------------------------------------------
bool DocumentController::doStoreObjectsToStream (juce::ARAOutputStream& out, const juce::ARAStoreObjectsFilter* filter) noexcept
{
    if (filter == nullptr) return false;
    const auto& sources = filter->getAudioSourcesToStore<AudioSource>();
    const auto& mods = filter->getAudioModificationsToStore<AudioModification>();
    bool ok = out.writeString (kArchiveMagic) && out.writeInt (kArchiveVersion);
    ok = ok && out.writeInt64 ((juce::int64) sources.size());
    for (const AudioSource* s : sources)
    {
        if (! ok) break;
        ok = out.writeString (juce::String::fromUTF8 (s->getPersistentID().c_str())) && out.writeBool (s->analysed);
        if (ok && s->analysed)
        {
            const std::string blob = s->analysis.serialize();
            ok = out.writeInt64 ((juce::int64) blob.size()) && out.write (blob.data(), blob.size());
        }
    }
    ok = ok && out.writeInt64 ((juce::int64) mods.size());
    for (const AudioModification* m : mods)
    {
        if (! ok) break;
        ok = out.writeString (juce::String::fromUTF8 (m->getPersistentID().c_str())) && out.writeBool (m->hasSession);
        if (ok && m->hasSession)
        {
            const std::string blob = m->session.serialize();
            ok = out.writeInt64 ((juce::int64) blob.size()) && out.write (blob.data(), blob.size());
        }
    }
    getDocumentController()->getHostArchivingController()->notifyDocumentArchivingProgress (1.0f);
    return ok;
}

bool DocumentController::doRestoreObjectsFromStream (juce::ARAInputStream& in, const juce::ARARestoreObjectsFilter* filter) noexcept
{
    if (filter == nullptr) return false;
    if (in.readString() != kArchiveMagic) return false;
    const int version = in.readInt();
    if (version < 1 || version > kArchiveVersion) return false;
    const auto readBlob = [&in] (std::string& blob)
    {
        const juce::int64 size = in.readInt64();
        if (size < 0 || size > ((juce::int64) 1 << 31) || in.failed()) return false;
        blob.resize ((size_t) size);
        return size == 0 || in.read (blob.data(), (int) size) == (int) size;
    };
    const juce::int64 numSources = in.readInt64();
    if (numSources < 0 || numSources > 1000000 || in.failed()) return false;
    for (juce::int64 k = 0; k < numSources; ++k)
    {
        const juce::String id = in.readString();
        const bool analysed = in.readBool();
        std::string blob;
        if (analysed && ! readBlob (blob)) return false;
        auto* s = filter->getAudioSourceToRestoreStateWithID<AudioSource> (id.toRawUTF8());
        if (s == nullptr || ! analysed) continue;
        pn::NoteSession tmp;
        if (! tmp.deserialize (blob)) continue;
        s->analysis = tmp;
        s->analysed = true;     // no new analysis (a running one's result is dropped)
        ++s->analysisRevision;
        s->failed = false;
        s->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), false);
    }
    const juce::int64 numMods = in.readInt64();
    if (numMods < 0 || numMods > 1000000 || in.failed()) return false;
    for (juce::int64 k = 0; k < numMods; ++k)
    {
        const juce::String id = in.readString();
        const bool has = in.readBool();
        std::string blob;
        if (has && ! readBlob (blob)) return false;
        auto* m = filter->getAudioModificationToRestoreStateWithID<AudioModification> (id.toRawUTF8());
        if (m == nullptr || ! has) continue;
        pn::NoteSession tmp;
        if (! tmp.deserialize (blob)) continue;
        m->session = tmp;
        m->hasSession = true;
        ++m->editRevision;
        m->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), false);
        for (auto* r : m->getPlaybackRegions()) r->notifyContentChanged (juce::ARAContentUpdateScopes::notesAreAffected(), false);
    }
    getDocumentController()->getHostArchivingController()->notifyDocumentUnarchivingProgress (1.0f);
    return ! in.failed();
}

// ---- content (kARAContentTypeNotes) --------------------------------------------------------------
bool DocumentController::doIsAudioSourceContentAvailable (const ARA::PlugIn::AudioSource* src, ARA::ARAContentType type) noexcept
{
    return type == ARA::kARAContentTypeNotes && static_cast<const AudioSource*> (src)->analysed;
}

ARA::ARAContentGrade DocumentController::doGetAudioSourceContentGrade (const ARA::PlugIn::AudioSource*, ARA::ARAContentType) noexcept
{
    return ARA::kARAContentGradeDetected;
}

ARA::PlugIn::ContentReader* DocumentController::doCreateAudioSourceContentReader (ARA::PlugIn::AudioSource* src, ARA::ARAContentType type,
                                                                                  const ARA::ARAContentTimeRange* range) noexcept
{
    auto* s = static_cast<AudioSource*> (src);
    if (type != ARA::kARAContentTypeNotes || ! s->analysed) return nullptr;
    double a, b;
    rangeOf (range, a, b);
    return new NotesReader (notesForARA (s->analysis, false, 0.0, a, b));
}

bool DocumentController::doIsAudioModificationContentAvailable (const ARA::PlugIn::AudioModification* m, ARA::ARAContentType type) noexcept
{
    return type == ARA::kARAContentTypeNotes && static_cast<const AudioModification*> (m)->hasSession;
}

ARA::ARAContentGrade DocumentController::doGetAudioModificationContentGrade (const ARA::PlugIn::AudioModification*, ARA::ARAContentType) noexcept
{
    return ARA::kARAContentGradeAdjusted;
}

ARA::PlugIn::ContentReader* DocumentController::doCreateAudioModificationContentReader (ARA::PlugIn::AudioModification* mod, ARA::ARAContentType type,
                                                                                        const ARA::ARAContentTimeRange* range) noexcept
{
    auto* m = static_cast<AudioModification*> (mod);
    if (type != ARA::kARAContentTypeNotes || ! m->hasSession) return nullptr;
    double a, b;
    rangeOf (range, a, b);
    return new NotesReader (notesForARA (m->session, true, 0.0, a, b));
}

bool DocumentController::doIsPlaybackRegionContentAvailable (const ARA::PlugIn::PlaybackRegion* r, ARA::ARAContentType type) noexcept
{
    return type == ARA::kARAContentTypeNotes && r->getAudioModification<AudioModification>()->hasSession;
}

ARA::ARAContentGrade DocumentController::doGetPlaybackRegionContentGrade (const ARA::PlugIn::PlaybackRegion*, ARA::ARAContentType) noexcept
{
    return ARA::kARAContentGradeAdjusted;
}

ARA::PlugIn::ContentReader* DocumentController::doCreatePlaybackRegionContentReader (ARA::PlugIn::PlaybackRegion* region, ARA::ARAContentType type,
                                                                                     const ARA::ARAContentTimeRange* range) noexcept
{
    auto* m = region->getAudioModification<AudioModification>();
    if (type != ARA::kARAContentTypeNotes || ! m->hasSession) return nullptr;
    // playback time = modification time + offset; only what the region plays
    const double offset = region->getStartInPlaybackTime() - region->getStartInAudioModificationTime();
    double a = region->getStartInAudioModificationTime(), b = region->getEndInAudioModificationTime();
    if (range != nullptr) { a = std::max (a, range->start - offset); b = std::min (b, range->start + range->duration - offset); }
    return new NotesReader (notesForARA (m->session, true, offset, a, b));
}

bool DocumentController::doIsAudioSourceContentAnalysisIncomplete (const ARA::PlugIn::AudioSource* src, ARA::ARAContentType type) noexcept
{
    const auto* s = static_cast<const AudioSource*> (src);
    return type == ARA::kARAContentTypeNotes && ! s->analysed && ! s->failed;
}

void DocumentController::doRequestAudioSourceContentAnalysis (ARA::PlugIn::AudioSource* src, std::vector<ARA::ARAContentType> const&) noexcept
{
    static_cast<AudioSource*> (src)->failed = false;   // the timer starts it as soon as sample access is on
}

} // namespace polytune::ara

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<polytune::ara::DocumentController>();
}

#endif // JucePlugin_Enable_ARA
