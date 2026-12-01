// =====================================================================================
//  ARA 2 in PolyTuneProcessor (B6). See PolyTuneProcessor's "ARA 2" block and src/ara/PolyTuneARA.h.
//
//  Bound to an ARA document (isBoundToARA()):
//   * processBlock -> processBlockARA: the playback renderer writes every clip of this instance
//     (pre-rendered with the edits, see RenderEngine); with the DAW stopped the Note Editor's own
//     playback (note audition, PLAY) is added. No capture, no latency (the renders are aligned).
//   * The Note Editor works on the plug-in's usual session (noteHooks.session()), which holds a
//     WORKING COPY of the shown clip's modification, in the clip's source time. pollARA() (timer)
//     copies the editor's edits back into the modification (throttled) and reloads the working
//     copy when the modification changed elsewhere (analysis finished, archive restored, another
//     instance's editor). audioStore holds the shown clip's source audio for the editor's playback.
//   * The shown clip: the one selected in the host, else the clip under the host's playhead.
//   * Renders: every modification of this instance's regions is rendered when its edits, its
//     source audio, the sample rate or the plug-in's settings change (settings debounced 250 ms).
//  Not bound: none of this runs (every function returns at once), the plug-in works as before.
// =====================================================================================
#include "PluginProcessor.h"
#include "MonoTuner.h"
#include "PolyTuner.h"

namespace
{
    float pget (const juce::AudioProcessorValueTreeState& a, const char* id)
    {
        if (auto* v = a.getRawParameterValue (id)) return v->load();
        return 0.0f;
    }

   #if JucePlugin_Enable_ARA
    double nowSec() { return juce::Time::getMillisecondCounterHiRes() * 0.001; }

    struct Fnv
    {
        uint64_t h = 1469598103934665603ull;
        void bytes (const void* p, size_t n) { auto* b = (const unsigned char*) p; for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } }
        template <typename T> void add (const T& v) { bytes (&v, sizeof (T)); }
    };

    // Everything an offline render depends on (TunerParams minus hooks / time / MIDI).
    uint64_t renderHash (const polytune::notes::OfflineRenderSettings& st, bool editsOn)
    {
        Fnv f;
        const auto& p = st.params;
        f.add (st.mode); f.add (st.quality); f.add (st.hq); f.add (st.mix); f.add (st.gain); f.add (editsOn);
        for (bool b : p.pitchClassMask) f.add (b);
        for (bool b : p.pitchClassBypass) f.add (b);
        f.add (p.manualRetuneMs); f.add (p.retuneMs); f.add (p.amount); f.add (p.toleranceCents); f.add (p.humanize);
        f.add (p.flexTune); f.add (p.naturalVibratoDb); f.add (p.scaleDetuneCents); f.add (p.onsetGraceMs);
        f.add (p.vibratoShape); f.add (p.vibratoRateHz); f.add (p.vibratoDepthCents); f.add (p.vibratoDelayMs);
        f.add (p.vibratoOnsetMs); f.add (p.vibratoVariation); f.add (p.vibratoAmpPercent); f.add (p.transposeSemis);
        f.add (p.referenceA4); f.add (p.preserveFormants); f.add (p.formantShiftSemis); f.add (p.minFreqHz); f.add (p.maxFreqHz);
        f.add (p.sensitivity); f.add (p.maxVoices); f.add (p.breathProtect); f.add (p.breathGainDb); f.add (p.deEss);
        f.add (p.octaveGuard); f.add (p.stabilizerMs);
        const auto& c = st.character;   // CHARACTER (F4)
        f.add (c.gender); f.add (c.brightness); f.add (c.breath); f.add (c.grit); f.add (c.nasal);
        return f.h == 0 ? 1 : f.h;
    }

    juce::String regionName (const juce::ARAPlaybackRegion* r)
    {
        if (r == nullptr) return {};
        if (const char* n = r->getEffectiveName()) if (*n != 0) return juce::String::fromUTF8 (n);
        return "clip";
    }
   #endif
}

bool PolyTuneProcessor::isARAActive() const noexcept
{
   #if JucePlugin_Enable_ARA
    return isBoundToARA();
   #else
    return false;
   #endif
}

juce::String PolyTuneProcessor::araStatus() const
{
    if (! isARAActive()) return {};
    std::lock_guard<std::mutex> l (statusMutex);
    return araStatusText;
}

PolyTuneProcessor::ARAView PolyTuneProcessor::araView() const
{
    ARAView v;
   #if JucePlugin_Enable_ARA
    if (araRegion != nullptr)
    {
        v.valid = true;
        v.name = regionName (araRegion);
        v.modStart = araRegion->getStartInAudioModificationTime();
        v.modEnd = araRegion->getEndInAudioModificationTime();
        v.playStart = araRegion->getStartInPlaybackTime();
    }
   #endif
    v.serial = araViewSerial.load();
    return v;
}

bool PolyTuneProcessor::araRenderBusy() const
{
   #if JucePlugin_Enable_ARA
    if (! isBoundToARA() || araEngine == nullptr) return false;
    if (araEngine->isBusy()) return true;
    if (auto* r = getPlaybackRenderer<polytune::ara::PlaybackRenderer>())
        for (auto* region : r->getPlaybackRegions())
            if (auto* s = region->getAudioModification<polytune::ara::AudioModification>()->source(); s != nullptr && s->busy())
                return true;
   #endif
    return false;
}

uint64_t PolyTuneProcessor::araRendersDone() const
{
   #if JucePlugin_Enable_ARA
    return araEngine != nullptr ? araEngine->rendersDone() : 0;
   #else
    return 0;
   #endif
}

// ---------------------------------------------------------------------------------------------
//  audio thread
// ---------------------------------------------------------------------------------------------
void PolyTuneProcessor::processBlockARA (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ignoreUnused (midi);
   #if JucePlugin_Enable_ARA
    const int numSamples = buffer.getNumSamples();
    const int numCh = juce::jmin (2, buffer.getNumChannels());
    juce::AudioPlayHead::PositionInfo info;
    bool playing = false;
    double t = 0.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            info = *pos;
            playing = pos->getIsPlaying() || pos->getIsRecording();
            if (auto s = pos->getTimeInSeconds()) t = *s;
            else if (auto smp = pos->getTimeInSamples()) t = (double) *smp / currentRate;
            if (auto bpm = pos->getBpm()) if (*bpm > 1.0) { hostBpm.store (*bpm, std::memory_order_relaxed); hostBpmKnown.store (true, std::memory_order_relaxed); }
        }
    info.setIsPlaying (playing);
    transportPlaying.store (playing, std::memory_order_relaxed);
    araSongTime.store (t, std::memory_order_relaxed);

    // the clips (replaces the buffer; silence while stopped)
    processBlockForARA (buffer, isNonRealtime() ? juce::AudioProcessor::Realtime::no : juce::AudioProcessor::Realtime::yes, info);

    // the Note Editor's own playback while the DAW is stopped (source time of the shown clip)
    const int mode = (int) pget (apvts, "mode");
    activeQuality = (int) pget (apvts, "quality");
    previewActiveThisBlock = false;
    if (playing) { if (previewKind.load (std::memory_order_relaxed) != 0) { previewKind.store (0); previewPos.store (-1.0); } }
    else if (previewKind.load (std::memory_order_acquire) != 0)
    {
        polytune::TunerParams params;
        buildParams (params);
        renderPreview (mode, params, numSamples);
    }
    const float g = juce::Decibels::decibelsToGain (pget (apvts, "output"));
    if (previewActiveThisBlock)
        for (int ch = 0; ch < numCh; ++ch) buffer.addFrom (ch, 0, previewBuf, 0, 0, numSamples, g);

    // Clip Guard (as in normal processing)
    if (pget (apvts, "clipGuard") > 0.5f)
    {
        for (int i = 0; i < numSamples; ++i)
        {
            float peak = 0.0f;
            for (int ch = 0; ch < numCh; ++ch) peak = juce::jmax (peak, std::abs (buffer.getSample (ch, i)));
            const float want = peak > kGuardCeiling ? kGuardCeiling / peak : 1.0f;
            guardGain = want < guardGain ? want : guardGain + (1.0f - guardGain) * guardRelease;
            if (guardGain < 1.0f)
                for (int ch = 0; ch < numCh; ++ch) buffer.getWritePointer (ch)[i] *= guardGain;
        }
    }
    else guardGain = 1.0f;
    meterCount.store (0, std::memory_order_release);
   #else
    juce::ignoreUnused (buffer);
   #endif
}

// ---------------------------------------------------------------------------------------------
//  message thread
// ---------------------------------------------------------------------------------------------
#if JucePlugin_Enable_ARA

void PolyTuneProcessor::didBindToARA() noexcept
{
    juce::AudioProcessorARAExtension::didBindToARA();
    araDC = polytune::ara::DocumentController::of (getDocumentController());
    if (araDC != nullptr) araDC->addInstance (this);
    araEngine = std::make_unique<polytune::ara::RenderEngine>();
    if (araPrepared.load()) araEngine->setOutputRate (currentRate);
    if (auto* r = getPlaybackRenderer<polytune::ara::PlaybackRenderer>()) r->engine.store (araEngine.get());
    setLatencySamples (0);   // the clips are rendered in advance, sample-aligned
    // The plug-in's own capture, imports and saved audio do not apply: the host hands over the clips.
    audioLoadCancel.store (true);
    if (audioLoadThread.joinable()) audioLoadThread.join();
    audioLoadBusy.store (false);
    audioLoaded.reset();
    if (importJob != nullptr) importJob.reset();
    noteHooks.captureArmed.store (false);
    noteHooks.autoCapture.store (false);
    {
        std::lock_guard<std::mutex> l (sessionMutex);
        noteHooks.session().clear();
        noteHooks.session().publish();
        noteHooks.syncCoverage();
    }
    audioStore.clear();
    { std::lock_guard<std::mutex> l (statusMutex); araStatusText = "no clip"; }
}

void PolyTuneProcessor::araAnalysisSettings (polytune::notes::ImportJob::Settings& s)
{
    s.mode = (int) pget (apvts, "mode");
    s.quality = (int) pget (apvts, "quality");
    buildParams (s.params);
    s.params.hooks = nullptr;
    s.params.useMidiTargets = false;
}

void PolyTuneProcessor::araWillDestroy (const void* object)
{
    if (object == nullptr) return;
    if (araMod != nullptr && (object == static_cast<const juce::ARAAudioModification*> (araMod)
                              || object == static_cast<const juce::ARAAudioSource*> (araMod->getAudioSource())))
    {
        araMod = nullptr;
        araRegion = nullptr;
        araLoadWorking();       // empty
        araViewSerial.fetch_add (1);
    }
    if (araRegion != nullptr && object == static_cast<const juce::ARAPlaybackRegion*> (araRegion)) { araRegion = nullptr; araViewSerial.fetch_add (1); }
    if (araStoreSource == object) { araStoreSource = nullptr; audioStore.clear(); }
    if (auto* v = getEditorView<polytune::ara::EditorView>()) v->forget (object);
    if (araEngine != nullptr) araEngine->forget (static_cast<const juce::ARAAudioModification*> (object));   // (only matches a modification)
    araRendered.erase (std::remove (araRendered.begin(), araRendered.end(), object), araRendered.end());
}

void PolyTuneProcessor::araDocumentGone()
{
    araDC = nullptr;
    araRegion = nullptr;
    araMod = nullptr;
    araRendered.clear();
    if (araEngine != nullptr) araEngine->forgetAll();
}

void PolyTuneProcessor::araShowRegion (juce::ARAPlaybackRegion* region)
{
    auto* mod = region != nullptr ? region->getAudioModification<polytune::ara::AudioModification>() : nullptr;
    if (region == araRegion && mod == araMod) return;
    araFlushWorking (true);
    araRegion = region;
    if (mod != araMod)
    {
        araMod = mod;
        araLoadWorking();
    }
    araViewSerial.fetch_add (1);
}

void PolyTuneProcessor::araLoadWorking()
{
    {
        std::lock_guard<std::mutex> l (sessionMutex);
        auto& w = noteHooks.session();
        if (araMod != nullptr && araMod->hasSession) w = araMod->session;
        else w.clear();
        w.publish();
        noteHooks.syncCoverage();
        araWorkingRev = w.revision();
        araLoadedEditRev = araMod != nullptr ? araMod->editRevision : 0;
    }
    araLoadStoreAudio (true);
}

void PolyTuneProcessor::araLoadStoreAudio (bool force)
{
    auto* src = araMod != nullptr ? araMod->source() : nullptr;
    const auto audio = src != nullptr ? src->audio : nullptr;
    if (audioStore.sampleRate() <= 0 && audio != nullptr) audioStore.setSampleRate (audio->rate);
    const int rate = audioStore.sampleRate();
    const uint64_t rev = src != nullptr ? src->audioRevision : 0;
    if (! force && src == araStoreSource && rev == araStoreAudioRev && rate == araStoreRate) return;
    araStoreSource = src;
    araStoreAudioRev = rev;
    araStoreRate = rate;
    audioStore.clear();
    if (audio == nullptr || rate <= 0 || audio->mono.empty()) return;
    if ((double) audio->mono.size() / audio->rate >= (double) polytune::notes::AudioStore::kMaxSeconds - 1.0) return;
    if (std::lround (audio->rate) == rate) audioStore.writeOffline (0.0, audio->mono.data(), (int) audio->mono.size());
    else
    {
        const auto r = polytune::notes::ImportJob::resample (audio->mono, audio->rate, (double) rate);
        audioStore.writeOffline (0.0, r.data(), (int) r.size());
    }
}

void PolyTuneProcessor::araFlushWorking (bool force)
{
    if (araMod == nullptr) return;
    bool edited = false;
    {
        std::lock_guard<std::mutex> l (sessionMutex);
        auto& w = noteHooks.session();
        if (w.revision() != araWorkingRev && (force || nowSec() - araLastFlush >= 0.15))
        {
            araMod->session = w;
            araMod->hasSession = true;
            ++araMod->editRevision;
            araLoadedEditRev = araMod->editRevision;
            araWorkingRev = w.revision();
            araLastFlush = nowSec();
            edited = true;
        }
    }
    if (edited && araDC != nullptr) araDC->modificationEdited (*araMod);
}

void PolyTuneProcessor::araUpdateRenders()
{
    const double rate = araEngine->outputRate();
    if (! (rate > 0.0)) return;
    polytune::notes::OfflineRenderSettings st;
    st.mode = (int) pget (apvts, "mode");
    st.quality = (int) pget (apvts, "quality");
    st.hq = hqExport.load();
    buildParams (st.params);
    st.params.hooks = nullptr;
    st.params.useMidiTargets = false;
    st.mix = pget (apvts, "mix") * 0.01f;
    st.gain = juce::Decibels::decibelsToGain (pget (apvts, "output"));
    st.edgeFade = 0;
    st.character = characterSettings (false);   // ==== CHARACTER (F4): clips play with the lead's character ====
    const bool editsOn = pget (apvts, "useEdits") > 0.5f;
    const uint64_t h = renderHash (st, editsOn);
    const double now = nowSec();
    if (h != araSettingsHash)
    {   // a knob being turned: re-render once it rests for 250 ms
        if (h != araPendingHash) { araPendingHash = h; araHashChangedAt = now; }
        if (araSettingsHash == 0 || now - araHashChangedAt >= 0.25) araSettingsHash = h;
    }
    std::vector<const juce::ARAAudioModification*> mods;
    bool loading = false;
    if (auto* r = getPlaybackRenderer<polytune::ara::PlaybackRenderer>())
        for (auto* region : r->getPlaybackRegions())
        {
            auto* m = region->getAudioModification<polytune::ara::AudioModification>();
            if (std::find (mods.begin(), mods.end(), m) != mods.end()) continue;
            mods.push_back (m);
            auto* src = m->source();
            if (src->audio == nullptr)
            {
                loading = loading || src->busy() || (! src->failed && src->isSampleAccessEnabled());
                continue;
            }
            if (src->busy()) loading = true;   // still analysing: the notes (and edits) come next
            Fnv f;
            f.add (araSettingsHash); f.add (m->editRevision); f.add (src->audioRevision); f.add (rate);
            const auto audio = src->audio;
            const uint64_t key = f.h == 0 ? 1 : f.h;
            const auto settings = st;
            araEngine->want (m, key, audio, [m, audio, settings, editsOn, rate]
            {
                polytune::ara::RenderJob j;
                j.source = audio;
                if (m->hasSession)
                {
                    j.table = m->session.buildOverrideTable();
                    j.timing = m->session.timingMap();
                    j.warped = m->session.warpedRanges();
                }
                j.settings = settings;
                j.editsOn = editsOn;
                j.rate = rate;
                return j;
            });
        }
    for (auto* old : araRendered)
        if (std::find (mods.begin(), mods.end(), old) == mods.end()) araEngine->forget (old);
    araRendered = mods;
    araEngine->setLoading (loading);
    // finished renders: the clips sound different now (hosts may redraw / re-read them)
    for (auto* m : araEngine->takeFinished())
        if (std::find (mods.begin(), mods.end(), m) != mods.end())
        {
            auto* mm = const_cast<juce::ARAAudioModification*> (m);
            mm->notifyContentChanged (juce::ARAContentUpdateScopes::samplesAreAffected(), true);
            for (auto* pr : mm->getPlaybackRegions()) pr->notifyContentChanged (juce::ARAContentUpdateScopes::samplesAreAffected(), true);
        }
    araEngine->collect();
}

#endif // JucePlugin_Enable_ARA

void PolyTuneProcessor::pollARA()
{
   #if JucePlugin_Enable_ARA
    if (! isBoundToARA() || araDC == nullptr || araEngine == nullptr) return;
    auto* doc = araDC->getDocument();
    if (doc == nullptr) return;

    // ---- which clip the Note Editor shows: the host's selection, else the clip under the playhead
    std::vector<juce::ARAPlaybackRegion*> regions;
    if (auto* r = getPlaybackRenderer<polytune::ara::PlaybackRenderer>()) regions = r->getPlaybackRegions();
    if (regions.empty())   // an editor-only instance: every clip of the document
        for (auto* rs : doc->getRegionSequences())
            for (auto* pr : rs->getPlaybackRegions()) regions.push_back (pr);
    const double song = araSongTime.load();
    const auto contains = [song] (const juce::ARAPlaybackRegion* r)
    {
        return song >= r->getStartInPlaybackTime() && song < r->getEndInPlaybackTime();
    };
    juce::ARAPlaybackRegion* show = nullptr;
    if (auto* v = getEditorView<polytune::ara::EditorView>(); v != nullptr && ! v->selectedRegions.empty())
    {
        for (auto* r : v->selectedRegions) if (contains (r)) { show = r; break; }
        if (show == nullptr)
            show = std::find (v->selectedRegions.begin(), v->selectedRegions.end(), araRegion) != v->selectedRegions.end()
                       ? araRegion : v->selectedRegions.front();
    }
    if (show == nullptr && araRegion != nullptr && contains (araRegion)) show = araRegion;
    if (show == nullptr) for (auto* r : regions) if (contains (r)) { show = r; break; }
    if (show == nullptr) show = araRegion;
    if (show == nullptr && ! regions.empty()) show = regions.front();
    araShowRegion (show);

    // ---- working copy <-> modification
    araFlushWorking (false);
    if (araMod != nullptr && araMod->editRevision != araLoadedEditRev)
    {
        bool editorChanged = false;
        { std::lock_guard<std::mutex> l (sessionMutex); editorChanged = noteHooks.session().revision() != araWorkingRev; }
        if (! editorChanged) araLoadWorking();   // changed elsewhere (analysis, restore, another instance)
    }
    araLoadStoreAudio (false);

    // ---- the editor's playhead in the shown clip's source time
    if (araRegion != nullptr)
        playheadSeconds.store (juce::jmax (0.0, song - araRegion->getStartInPlaybackTime() + araRegion->getStartInAudioModificationTime()));

    araUpdateRenders();

    // ---- status line
    juce::String st;
    if (araRegion == nullptr) st = "no clip";
    else
    {
        auto* src = araMod != nullptr ? araMod->source() : nullptr;
        st = regionName (araRegion);
        const juce::String s = araDC->sourceStatus (src);
        if (src != nullptr && src->busy()) st << " - " << s;
        else if (src != nullptr && src->failed) st << " - " << s;
        else if (araMod != nullptr && araMod->hasSession)
        {
            std::lock_guard<std::mutex> l (sessionMutex);
            st << " - " << (int) noteHooks.session().notes().size() << " notes";
        }
        else st << " - " << s;
        if (araEngine->isBusy()) st << ", rendering";
    }
    std::lock_guard<std::mutex> l (statusMutex);
    araStatusText = st;
   #endif
}
