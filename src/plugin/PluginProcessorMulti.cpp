// =====================================================================================
//  Phase 3 multi-track features of PolyTuneProcessor:
//   C5 MIDI guide file, C8 chord track (+ CHORD TARGETS), E2 LINK (instance registry, group sync,
//   track names), C7 peer snapshots for the multi-track view, C6 MATCH TO LEAD, F3 batch.
//  Kept in its own file so it merges cleanly with the other Phase 3 work.
// =====================================================================================
#include "PluginProcessor.h"
#include "notes/BatchJob.h"
#include "notes/MatchLead.h"
#include "notes/MidiGuideFile.h"

namespace
{
    float rawParam (const juce::AudioProcessorValueTreeState& a, const char* id) { return a.getRawParameterValue (id)->load(); }

    void setPlain (juce::AudioProcessorValueTreeState& a, const juce::String& id, float plain)
    {
        if (auto* prm = a.getParameter (id))
        {
            const float v = prm->convertTo0to1 (plain);
            if (std::abs (prm->getValue() - v) < 1.0e-7f) return;
            prm->beginChangeGesture();
            prm->setValueNotifyingHost (v);
            prm->endChangeGesture();
        }
    }

    const char* const kCustomIds[12] { "note0", "note1", "note2", "note3", "note4", "note5", "note6", "note7", "note8", "note9", "note10", "note11" };
}

using polytune::notes::ChordTable;

//==============================================================================
void PolyTuneProcessor::multiInit()
{
    linkNode = registry->join();
    linkNode->attach (this);
    chordTable.publish (std::make_unique<ChordTable> (chordTrack));
    chordTablePublished = chordTrack.revision();
}

void PolyTuneProcessor::multiShutdown()
{
    if (batchJob != nullptr) { batchJob->cancel(); batchJob.reset(); }
    if (linkNode != nullptr)
    {
        linkNode->detach();          // waits for a call into this instance that is in flight
        registry->leave (linkNode);
        linkNode->setSnapshot (nullptr);
    }
}

void PolyTuneProcessor::multiSaveState (juce::ValueTree& state)
{
    {
        std::lock_guard<std::mutex> l (multiMutex);
        state.setProperty ("midiGuide", juce::String (midiGuide.serialize()), nullptr);
        state.setProperty ("chordTrack", juce::String (chordTrack.serialize()), nullptr);
        state.setProperty ("trackName", userTrackName, nullptr);
    }
    state.setProperty ("linkGroup", linkGroup_.load(), nullptr);
    state.setProperty ("linkSpeed", linkSpeed.load(), nullptr);
    state.setProperty ("chordSnap", chordSnap.load(), nullptr);
}

void PolyTuneProcessor::multiLoadState (juce::ValueTree& state)
{
    {
        std::lock_guard<std::mutex> l (multiMutex);
        midiGuide.deserialize (state.getProperty ("midiGuide").toString().toStdString());
        chordTrack.deserialize (state.getProperty ("chordTrack").toString().toStdString());
        userTrackName = state.getProperty ("trackName").toString();
    }
    if (linkNode != nullptr) linkNode->setUserName (userTrackName);
    linkSpeed.store ((bool) state.getProperty ("linkSpeed", false));
    chordSnap.store ((bool) state.getProperty ("chordSnap", false));
    setLinkGroup ((int) state.getProperty ("linkGroup", 0));
    for (auto* id : { "midiGuide", "chordTrack", "trackName", "linkGroup", "linkSpeed", "chordSnap" }) state.removeProperty (id, nullptr);
    chordTrackChanged();
}

//==============================================================================
// Audio thread: CHORD REC events and CHORD TARGETS
//==============================================================================
void PolyTuneProcessor::multiMidiHeldChanged (int sampleOffset) noexcept
{
    if (chordEvCount >= (int) chordEvBlock.size()) chordEvCount = (int) chordEvBlock.size() - 1;   // keep the latest
    auto& e = chordEvBlock[(size_t) chordEvCount++];
    e.offset = sampleOffset;
    e.held[0] = e.held[1] = 0;
    for (int n = 0; n < 128; ++n) if (midiHeld[(size_t) n]) e.held[n >> 6] |= uint64_t (1) << (n & 63);
}

void PolyTuneProcessor::multiAfterTimeline (polytune::TunerParams& p, bool playing, double blockTime, int numSamples) noexcept
{
    auto push = [this] (const polytune::notes::HeldEvent& ev)
    {
        const uint32_t w = chordFifoW.load (std::memory_order_relaxed), r = chordFifoR.load (std::memory_order_acquire);
        if (w - r >= (uint32_t) chordFifo.size()) return;   // full: dropped (the timer drains at 30 Hz)
        chordFifo[(size_t) (w % (uint32_t) chordFifo.size())] = ev;
        chordFifoW.store (w + 1, std::memory_order_release);
    };
    const bool rec = playing && chordRecord.load (std::memory_order_relaxed);
    if (rec)
    {
        // a jump in time (loop / relocate) closes the open chord where the previous block ended
        const bool jumped = chordRecActive && std::abs (blockTime - chordLastTime) > 0.05;
        if (jumped) { polytune::notes::HeldEvent st; st.time = chordLastTime; st.stop = true; push (st); }
        if ((! chordRecActive || jumped) && chordEvCount == 0)
        {   // recording starts (or restarts) with the notes already held
            polytune::notes::HeldEvent ev; ev.time = blockTime;
            for (int n = 0; n < 128; ++n) if (midiHeld[(size_t) n]) ev.held[n >> 6] |= uint64_t (1) << (n & 63);
            push (ev);
        }
        for (int i = 0; i < chordEvCount; ++i)
        {
            polytune::notes::HeldEvent ev;
            ev.time = blockTime + (double) chordEvBlock[(size_t) i].offset / currentRate;
            ev.held[0] = chordEvBlock[(size_t) i].held[0];
            ev.held[1] = chordEvBlock[(size_t) i].held[1];
            push (ev);
        }
        chordLastTime = blockTime + (double) numSamples / currentRate;
    }
    else if (chordRecActive)
    {
        polytune::notes::HeldEvent st; st.time = chordLastTime; st.stop = true; push (st);
    }
    chordRecActive = rec;
    chordEvCount = 0;

    if (playing) multiChordTargetsAt (p, blockTime, p.pitchClassMask, p.pitchClassBypass);
}

uint16_t PolyTuneProcessor::chordTargetMaskAt (double t) const noexcept
{
    return chordTable.read ([t] (const ChordTable* tb) -> uint16_t { return tb != nullptr ? tb->maskAt (t) : (uint16_t) 0; });
}

void PolyTuneProcessor::multiChordTargetsAt (polytune::TunerParams& p, double t, const std::array<bool, 12>& baseMask,
                                             const std::array<bool, 12>& baseBypass) const noexcept
{
    const auto m0 = baseMask;
    const auto b0 = baseBypass;
    p.pitchClassMask = m0;
    p.pitchClassBypass = b0;
    if (apvts.getRawParameterValue ("chordTargets")->load (std::memory_order_relaxed) < 0.5f) return;
    const uint16_t m = chordTargetMaskAt (t);
    if (m == 0) return;   // no chord here: the key / scale
    for (int i = 0; i < 12; ++i) p.pitchClassMask[(size_t) i] = ((m >> i) & 1u) != 0;
    p.pitchClassBypass = {};
}

//==============================================================================
// Message thread
//==============================================================================
void PolyTuneProcessor::drainChordEvents()
{
    uint32_t r = chordFifoR.load (std::memory_order_relaxed);
    const uint32_t w = chordFifoW.load (std::memory_order_acquire);
    if (r == w) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> l (multiMutex);
        const uint64_t rev = chordTrack.revision();
        while (r != w)
        {
            chordRecorder.feed (chordFifo[(size_t) (r % (uint32_t) chordFifo.size())], chordTrack);
            ++r;
        }
        changed = chordTrack.revision() != rev;
    }
    chordFifoR.store (r, std::memory_order_release);
    if (changed) chordTrackChanged();
}

void PolyTuneProcessor::chordTrackChanged()
{
    std::unique_ptr<ChordTable> t;
    {
        std::lock_guard<std::mutex> l (multiMutex);
        if (chordTrack.revision() == chordTablePublished) return;
        chordTablePublished = chordTrack.revision();
        t = std::make_unique<ChordTable> (chordTrack);
    }
    chordTable.publish (std::move (t));
}

void PolyTuneProcessor::pollMultiTrack()
{
    drainChordEvents();
    chordTrackChanged();
    chordTable.collect();
    pollLink();

    if (batchJob != nullptr && batchJob->isDone())
    {
        batchJob->stopThread (2000);
        lastBatchResults.clear();
        for (const auto& r : batchJob->results()) lastBatchResults.push_back ({ r.in, r.out, r.ok, r.error, r.notes });
        batchStatusText = batchJob->status();
        batchJob.reset();
    }
}

//==============================================================================
// C5 MIDI guide
//==============================================================================
bool PolyTuneProcessor::importMidiGuide (const juce::File& file, double placeAt, bool snapNow, bool anyOctave,
                                         const std::vector<uint32_t>& ids, juce::String& message)
{
    polytune::notes::MidiGuideLoad ld;
    const double bpm = hostBpmKnown.load() ? hostBpm.load() : 0.0;
    if (! (placeAt >= 0.0)) placeAt = 0.0;
    if (! polytune::notes::loadMidiGuide (file, bpm, placeAt, ld))
    {
        message = "MIDI guide: " + ld.error;
        return false;
    }
    const int count = (int) ld.notes.size();
    {
        std::lock_guard<std::mutex> l (multiMutex);
        midiGuide.setNotes (std::move (ld.notes));
    }
    message = "Guide: " + juce::String (count) + " notes from " + file.getFileName() + " ("
            + (ld.usedHostTempo ? "DAW tempo " + juce::String (ld.bpmUsed, 1) + " BPM" : "file tempo " + juce::String (ld.bpmUsed, 1) + " BPM")
            + ", placed at " + juce::String (placeAt, 3) + " s)";
    if (snapNow)
    {
        const int n = snapToGuide (ids, anyOctave);
        message << ". Snapped " << n << " note" << (n == 1 ? "" : "s") << " to it.";
    }
    return true;
}

int PolyTuneProcessor::snapToGuide (const std::vector<uint32_t>& ids, bool anyOctave)
{
    polytune::notes::MidiGuide g;
    {
        std::lock_guard<std::mutex> l (multiMutex);
        g = midiGuide;
    }
    if (g.empty()) return 0;
    std::lock_guard<std::mutex> lock (sessionMutex);
    auto& s = noteHooks.session();
    const int n = g.applyTo (s, ids, anyOctave);
    if (n > 0) s.publish();
    return n;
}

void PolyTuneProcessor::clearMidiGuide()
{
    std::lock_guard<std::mutex> l (multiMutex);
    midiGuide.clear();
}

//==============================================================================
// C8 chord track
//==============================================================================
float PolyTuneProcessor::snapToChordOrScale (float midi, double t0, double t1) const
{
    if (chordSnap.load())
    {
        uint16_t m = 0;
        {
            std::lock_guard<std::mutex> l (multiMutex);
            if (const auto* c = chordTrack.chordOver (t0, t1)) m = c->mask();
        }
        if (m != 0)
        {
            std::array<bool, 12> mask {};
            for (int i = 0; i < 12; ++i) mask[(size_t) i] = ((m >> i) & 1u) != 0;
            return (float) polytune::notes::nearestInMask (midi, mask);
        }
    }
    return snapToScale (midi);
}

int PolyTuneProcessor::chordsFromGuide()
{
    std::vector<polytune::notes::ChordTrack::PitchSpan> spans;
    int made = 0;
    {
        std::lock_guard<std::mutex> l (multiMutex);
        for (const auto& g : midiGuide.notes()) spans.push_back ({ g.start, g.end, g.pitch });
        const auto chords = polytune::notes::ChordTrack::chordsFromNotes (spans);
        if (! chords.empty())
        {
            chordTrack.clearRange (chords.front().start, chords.back().end);
            for (const auto& c : chords) chordTrack.set (c.start, c.end, c.root, c.quality);
        }
        made = (int) chords.size();
    }
    chordTrackChanged();
    return made;
}

//==============================================================================
// E2 LINK
//==============================================================================
uint64_t PolyTuneProcessor::linkId() const noexcept { return linkNode != nullptr ? linkNode->id() : 0; }

void PolyTuneProcessor::setLinkGroup (int g)
{
    g = juce::jlimit (0, polytune::link::kNumGroups, g);
    linkGroup_.store (g);
    if (linkNode != nullptr) linkNode->setGroup (g);
}

void PolyTuneProcessor::setTrackName (const juce::String& name)
{
    {
        std::lock_guard<std::mutex> l (multiMutex);
        userTrackName = name.trim();
    }
    if (linkNode != nullptr) linkNode->setUserName (name.trim());
}

juce::String PolyTuneProcessor::trackName() const { return linkNode != nullptr ? linkNode->displayName() : juce::String(); }
juce::String PolyTuneProcessor::hostTrackName() const { return linkNode != nullptr ? linkNode->hostName() : juce::String(); }

void PolyTuneProcessor::updateTrackProperties (const TrackProperties& properties)
{
    if (linkNode == nullptr) return;
    linkNode->setHostName (properties.name);
    linkNode->setColour (properties.colour);
}

std::vector<PolyTuneProcessor::PeerInfo> PolyTuneProcessor::linkedPeers() const
{
    std::vector<PeerInfo> out;
    if (linkNode == nullptr) return out;
    for (auto& n : registry->group (linkGroup_.load(), linkNode.get()))
        out.push_back ({ n->id(), n->displayName(), n->colour(), n->snapshot() });
    return out;
}

void PolyTuneProcessor::refreshSnapshot()
{
    auto snap = std::make_shared<polytune::link::PeerSnapshot>();
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        const auto& s = noteHooks.session();
        snap->revision = s.revision();
        snap->notes = polytune::notes::leadNotesFromSession (s, [this] (float m) { return snapToScale (m); });
    }
    snapshotRevision = snap->revision;
    snapshotTicks = 0;
    if (linkNode != nullptr) linkNode->setSnapshot (std::move (snap));
}

PolyTuneProcessor::LinkLocal PolyTuneProcessor::readLinkLocal() const
{
    LinkLocal l;
    l.key = (int) rawParam (apvts, "key");
    l.scale = (int) rawParam (apvts, "scale");
    for (int i = 0; i < 12; ++i) l.custom[(size_t) i] = rawParam (apvts, kCustomIds[i]) > 0.5f;
    for (size_t i = 0; i < polytune::link::speedParamIds().size(); ++i) l.speed[i] = rawParam (apvts, polytune::link::speedParamIds()[i]);
    {
        std::lock_guard<std::mutex> lk (multiMutex);
        l.chordsRev = chordTrack.revision();
    }
    return l;
}

void PolyTuneProcessor::publishGroupState (const LinkLocal& l)
{
    polytune::link::GroupState gs;
    gs.source = linkId();
    gs.key = l.key; gs.scale = l.scale; gs.custom = l.custom;
    if (linkSpeed.load()) { gs.hasSpeed = true; gs.speed = l.speed; }
    {
        std::lock_guard<std::mutex> lk (multiMutex);
        gs.chords = chordTrack.serialize();
    }
    appliedVersion = registry->publish (syncedGroup, std::move (gs));
    lastSynced = l;
}

void PolyTuneProcessor::applyGroupState (const polytune::link::GroupState& gs, bool speedOnly)
{
    if (! speedOnly)
    {
        setPlain (apvts, "key", (float) gs.key);
        setPlain (apvts, "scale", (float) gs.scale);
        for (int i = 0; i < 12; ++i) setPlain (apvts, kCustomIds[i], gs.custom[(size_t) i] ? 1.0f : 0.0f);
        bool chordsChanged = false;
        {
            std::lock_guard<std::mutex> lk (multiMutex);
            if (chordTrack.serialize() != gs.chords) { chordTrack.deserialize (gs.chords); chordsChanged = true; }
        }
        if (chordsChanged) chordTrackChanged();
    }
    if (gs.hasSpeed && linkSpeed.load())
        for (size_t i = 0; i < polytune::link::speedParamIds().size(); ++i) setPlain (apvts, polytune::link::speedParamIds()[i], gs.speed[i]);
    lastSynced = readLinkLocal();
}

void PolyTuneProcessor::pollLink()
{
    if (linkNode == nullptr) return;
    // own snapshot for the other instances' multi-track view / MATCH TO LEAD (at most ~5 per second)
    uint64_t rev;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        rev = noteHooks.session().revision();
    }
    if (rev != snapshotRevision && ++snapshotTicks >= 6) refreshSnapshot();
    else if (rev == snapshotRevision) snapshotTicks = 0;
    if (snapshotRevision == ~uint64_t (0)) refreshSnapshot();

    // group sync
    const int g = linkGroup_.load();
    linkNode->setGroup (g);
    const bool speedOn = linkSpeed.load();
    if (g <= 0) { syncedGroup = 0; lastLinkSpeed = speedOn; return; }
    const auto gs = registry->groupState (g);
    const LinkLocal l = readLinkLocal();
    if (g != syncedGroup)
    {   // joining a group: take its settings, or give it ours if it has none yet
        syncedGroup = g;
        lastLinkSpeed = speedOn;
        if (gs.version > 0) { applyGroupState (gs, false); appliedVersion = gs.version; if (speedOn && ! gs.hasSpeed) publishGroupState (readLinkLocal()); }
        else publishGroupState (l);
        return;
    }
    if (speedOn != lastLinkSpeed)
    {
        lastLinkSpeed = speedOn;
        if (speedOn)
        {
            if (gs.hasSpeed) { applyGroupState (gs, true); return; }
            publishGroupState (l);
            return;
        }
    }
    const bool localChanged = l.key != lastSynced.key || l.scale != lastSynced.scale || l.custom != lastSynced.custom
                           || l.chordsRev != lastSynced.chordsRev || (speedOn && l.speed != lastSynced.speed);
    if (localChanged) publishGroupState (l);
    else if (gs.version > appliedVersion)
    {
        if (gs.source != linkId()) applyGroupState (gs, false);
        appliedVersion = gs.version;
    }
}

//==============================================================================
// C6 MATCH TO LEAD
//==============================================================================
polytune::notes::MatchReport PolyTuneProcessor::matchToLead (uint64_t leadId, const std::vector<uint32_t>& ids,
                                                             const polytune::notes::MatchOptions& opt)
{
    polytune::notes::MatchReport rep;
    auto lead = registry->find (leadId);
    if (lead == nullptr || lead.get() == linkNode.get()) return rep;
    // ask the lead for a fresh snapshot (it may have been edited a moment ago)
    lead->callTarget ([] (polytune::link::LinkTarget& t) { t.refreshSnapshot(); });
    const auto snap = lead->snapshot();
    if (snap == nullptr) return rep;
    const auto mask = currentMask();
    std::lock_guard<std::mutex> lock (sessionMutex);
    auto& s = noteHooks.session();
    rep = polytune::notes::matchToLead (s, ids, snap->notes, opt, mask, [this] (float m) { return snapToScale (m); });
    int timed = 0;   // TIMING (D1): the notes are heard where the lead's are (played from the stored audio)
    if (opt.timing && polytune::notes::kTimingMatchAvailable) timed = polytune::notes::matchTimingToLead (s, ids, snap->notes, opt.minOverlap);
    if (rep.matched > 0 || timed > 0) s.publish();
    return rep;
}

//==============================================================================
// F3 batch
//==============================================================================
int PolyTuneProcessor::applyBatchPreset (const polytune::link::BatchPreset& pr)
{
    setPlain (apvts, "key", (float) pr.key);
    setPlain (apvts, "scale", (float) pr.scale);
    const auto mask = maskForKeyScale (pr.key, pr.scale);
    auto snap = [mask] (float m) { return (float) polytune::notes::nearestInMask (m, mask); };
    int changed = 0;
    std::lock_guard<std::mutex> lock (sessionMutex);
    auto& s = noteHooks.session();
    std::vector<uint32_t> ids;
    for (const auto& n : s.notes()) if (n.state != polytune::notes::NoteState::Bypass) ids.push_back (n.id);
    if (pr.snap) { for (uint32_t id : ids) if (const auto* n = s.findNote (id)) if (s.setEditedPitch (id, snap (n->originalCentre))) ++changed; }
    else if (pr.centre > 0.0f) changed = s.correctPitchCentre (ids, pr.centre, snap);
    if (pr.drift > 0.0f) changed = std::max (changed, s.correctPitchDrift (ids, pr.drift));
    s.publish();
    return changed;
}

int PolyTuneProcessor::batchApplyToGroup (const polytune::link::BatchPreset& preset, int& instances)
{
    instances = 0;
    int notes = 0;
    std::vector<std::shared_ptr<polytune::link::LinkNode>> targets;
    if (linkNode != nullptr) targets.push_back (linkNode);
    for (auto& n : registry->group (linkGroup_.load(), linkNode.get())) targets.push_back (n);
    for (auto& n : targets)
        if (n->callTarget ([&] (polytune::link::LinkTarget& t) { notes += t.applyBatchPreset (preset); })) ++instances;
    return notes;
}

bool PolyTuneProcessor::startBatch (const juce::Array<juce::File>& files, const juce::File& outFolder,
                                    const polytune::link::BatchPreset& preset, juce::String& error)
{
    if (batchJob != nullptr) { error = "A batch is already running"; return false; }
    if (files.isEmpty()) { error = "No files"; return false; }
    if (outFolder == juce::File()) { error = "No output folder"; return false; }
    polytune::notes::BatchJob::Settings st;
    st.files = files;
    st.outFolder = outFolder;
    st.preset = preset;
    st.mask = maskForKeyScale (preset.key, preset.scale);
    st.mode = (int) rawParam (apvts, "mode");
    st.quality = (int) rawParam (apvts, "quality");
    buildParams (st.params);
    st.params.hooks = nullptr;
    st.mix = rawParam (apvts, "mix") * 0.01f;
    st.outGain = juce::Decibels::decibelsToGain (rawParam (apvts, "output"));
    st.hq = hqExport.load();   // timeline features: RENDER HQ (A6) applies to batch renders too
    st.character = characterSettings (false);   // ==== CHARACTER (F4): the lead's character ====
    lastBatchResults.clear();
    batchJob = std::make_unique<polytune::notes::BatchJob> (std::move (st));
    batchJob->startThread();
    batchStatusText = "Batch started: " + juce::String (files.size()) + " file(s)";
    return true;
}

float PolyTuneProcessor::batchProgress() const noexcept { return batchJob != nullptr ? batchJob->progress() : 0.0f; }

void PolyTuneProcessor::cancelBatch()
{
    if (batchJob == nullptr) return;
    batchJob->cancel();
}

juce::String PolyTuneProcessor::batchStatus() const
{
    if (batchJob != nullptr) return batchJob->status();
    return batchStatusText;
}
