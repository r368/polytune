// ARA 2, in process: the real PolyTuneProcessor bound to an ARA document (the plug-in's own ARA
// factory, JUCE's ARA hosting helpers on the host side), to check what the external host test
// cannot see through the VST3: the Note Editor side.
//   - the Note Editor shows the clip under the playhead, and the clip selected in the host;
//   - its status line says "ARA" and names the clip;
//   - an edit made in the Note Editor's session reaches the clip's audio modification (ARA notes
//     content) and the rendered clip output;
//   - an unbound processor (a non-ARA host) reports no ARA state.
#include "../../src/plugin/PluginProcessor.h"
#include "../../src/plugin/PluginEditor.h"
#include "../../src/plugin/NoteEditor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include "ara_test_host.h"

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory();   // the plug-in's (src/ara/PolyTuneARA.cpp)

static const std::vector<SungNote> kNotesA = { { 0.20, 1.00, 57.0 }, { 1.25, 2.05, 60.0 }, { 2.30, 3.10, 64.0 } };
static const std::vector<SungNote> kNotesB = { { 0.30, 1.10, 67.0 }, { 1.40, 2.20, 62.0 } };

struct Clip
{
    HostAudioSource source;
    std::unique_ptr<juce::ARAHostModel::AudioModification> mod;
    std::unique_ptr<juce::ARAHostModel::PlaybackRegion> region;
};

static void addClip (ARA::Host::DocumentController& dc, Clip& c, const char* id, const std::vector<SungNote>& notes, double seconds,
                     double playStart, const char* name, juce::ARAHostModel::MusicalContext& ctx, juce::ARAHostModel::RegionSequence& seq)
{
    c.source.samples = makeVowelSource (notes, seconds);
    auto as = juce::ARAHostModel::AudioSource::getEmptyProperties();
    as.name = name; as.persistentID = id;
    as.sampleCount = (ARA::ARASampleCount) c.source.samples.size(); as.sampleRate = kFs; as.channelCount = 1; as.merits64BitSamples = false;
    c.source.ara = std::make_unique<juce::ARAHostModel::AudioSource> (juce::ARAHostModel::ConversionFunctions<HostAudioSource*, ARA::ARAAudioSourceHostRef>::toHostRef (&c.source), dc, as);
    auto am = juce::ARAHostModel::AudioModification::getEmptyProperties();
    am.name = name; am.persistentID = id;
    c.mod = std::make_unique<juce::ARAHostModel::AudioModification> (juce::ARAHostModel::ConversionFunctions<Clip*, ARA::ARAAudioModificationHostRef>::toHostRef (&c), dc, *c.source.ara, am);
    auto rp = juce::ARAHostModel::PlaybackRegion::getEmptyProperties();
    rp.transformationFlags = ARA::kARAPlaybackTransformationNoChanges;
    rp.startInModificationTime = 0.0; rp.durationInModificationTime = seconds;
    rp.startInPlaybackTime = playStart; rp.durationInPlaybackTime = seconds;
    rp.musicalContextRef = ctx.getPluginRef(); rp.regionSequenceRef = seq.getPluginRef();
    rp.name = name; rp.color = nullptr;
    c.region = std::make_unique<juce::ARAHostModel::PlaybackRegion> (juce::ARAHostModel::ConversionFunctions<Clip*, ARA::ARAPlaybackRegionHostRef>::toHostRef (&c), dc, *c.mod, rp);
}

static void collectLabels (juce::Component& c, juce::StringArray& out)
{
    if (auto* l = dynamic_cast<juce::Label*> (&c)) out.add (l->getText());
    for (auto* ch : c.getChildren()) collectLabels (*ch, out);
}

static NoteEditorPanel* findPanel (juce::Component& c)
{
    if (auto* p = dynamic_cast<NoteEditorPanel*> (&c)) return p;
    for (auto* ch : c.getChildren()) if (auto* p = findPanel (*ch)) return p;
    return nullptr;
}

// One block with the transport stopped at song time t (the plug-in learns where the playhead is).
static void stoppedAt (PolyTuneProcessor& p, PlayHead& ph, double t)
{
    juce::AudioBuffer<float> buf (2, kBlock); juce::MidiBuffer midi;
    buf.clear();
    ph.playing = false; ph.time = t;
    p.processBlock (buf, midi);
}

static std::vector<float> renderSong (PolyTuneProcessor& p, PlayHead& ph, ARA::Host::DocumentController& dc, double t1)
{
    std::vector<float> out ((size_t) (t1 * kFs) + kBlock, 0.0f);
    std::atomic<bool> done { false };
    std::thread audio ([&]
    {
        juce::AudioBuffer<float> buf (2, kBlock); juce::MidiBuffer midi;
        ph.playing = true;
        for (size_t s = 0; s + kBlock <= out.size(); s += kBlock)
        {
            ph.time = (double) s / kFs;
            buf.clear();
            p.processBlock (buf, midi);
            std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + kBlock, out.begin() + (long) s);
        }
        ph.playing = false;
        done = true;
    });
    while (! done) pump (dc, 10);
    audio.join();
    return out;
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    int failures = 0;
    const CheckFn check = [&failures] (bool ok, const juce::String& what)
    {
        std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8());
        std::fflush (stdout);
        if (! ok) ++failures;
    };

    {
        std::printf ("\n[non-ARA: an unbound instance]\n");
        std::unique_ptr<PolyTuneProcessor> plain (static_cast<PolyTuneProcessor*> (createPluginFilter()));
        plain->prepareToPlay (kFs, kBlock);
        check (! plain->isARAActive() && plain->araStatus().isEmpty() && ! plain->araView().valid, "not bound: no ARA state, no ARA status");
    }

    // ---- the plug-in's ARA factory, initialised as a host does
    const ARA::ARAFactory* raw = createARAFactory();
    static ARA::ARAAssertFunction assertFn = [] (ARA::ARAAssertCategory, const void*, const char* text) { std::printf ("ARA assert: %s\n", text); };
    static ARA::ARAAssertFunction* assertPtr = &assertFn;
    const auto config = juce::makeARASizedStruct (&ARA::ARAInterfaceConfiguration::assertFunctionAddress,
                                                  (ARA::ARAAPIGeneration) ARA::kARAAPIGeneration_2_0_Final, assertPtr);
    raw->initializeARAWithConfiguration (&config);
    juce::ARAFactoryWrapper factory (std::shared_ptr<const ARA::ARAFactory> (raw, [] (const ARA::ARAFactory* f) { f->uninitializeARA(); }));
    check (raw != nullptr && juce::String (raw->documentArchiveID) == "com.rondell.polytune.aradocumentarchive.1"
           && (raw->supportedPlaybackTransformationFlags == 0) && raw->analyzeableContentTypesCount == 1 && raw->analyzeableContentTypes[0] == ARA::kARAContentTypeNotes,
           "factory: archive ID, notes content analysis");

    auto modelUpdates = std::make_unique<ModelUpdates>();
    auto access = std::make_unique<AudioAccess>();
    auto host = juce::ARAHostDocumentController::create (factory, "PolyTune ARA editor test", std::move (access), std::make_unique<Archiving>(),
                                                         std::make_unique<NoContent>(), std::move (modelUpdates), std::make_unique<NoPlayback>());
    check (host != nullptr, "ARA document controller created");
    if (host == nullptr) return 1;
    auto& dc = host->getDocumentController();

    Clip a, b;
    std::unique_ptr<juce::ARAHostModel::MusicalContext> ctx;
    std::unique_ptr<juce::ARAHostModel::RegionSequence> seq;
    {
        juce::ARAEditGuard guard (dc);
        auto mc = juce::ARAHostModel::MusicalContext::getEmptyProperties();
        mc.name = "Song"; mc.orderIndex = 0; mc.color = nullptr;
        ctx = std::make_unique<juce::ARAHostModel::MusicalContext> (juce::ARAHostModel::ConversionFunctions<Clip*, ARA::ARAMusicalContextHostRef>::toHostRef (&a), dc, mc);
        auto rs = juce::ARAHostModel::RegionSequence::getEmptyProperties();
        rs.name = "Vocal"; rs.orderIndex = 0; rs.musicalContextRef = ctx->getPluginRef(); rs.color = nullptr;
        seq = std::make_unique<juce::ARAHostModel::RegionSequence> (juce::ARAHostModel::ConversionFunctions<Clip*, ARA::ARARegionSequenceHostRef>::toHostRef (&a), dc, rs);
        addClip (dc, a, "clip-a", kNotesA, 3.5, 0.0, "Verse", *ctx, *seq);
        addClip (dc, b, "clip-b", kNotesB, 2.5, 5.0, "Chorus", *ctx, *seq);
    }
    a.source.ara->enableAudioSourceSamplesAccess (true);
    b.source.ara->enableAudioSourceSamplesAccess (true);

    PlayHead ph;
    std::unique_ptr<PolyTuneProcessor> p (static_cast<PolyTuneProcessor*> (createPluginFilter()));
    const auto roles = ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole;
    const ARA::ARAPlugInExtensionInstance* pei = p->bindToARA (dc.getRef(), roles, roles);
    check (pei != nullptr && p->isARAActive(), "the processor is bound to the ARA document");
    if (pei == nullptr) return 1;
    juce::ARAHostModel::PlugInExtensionInstance ext (pei);
    auto renderer = ext.getPlaybackRendererInterface();
    renderer.add (*a.region);
    renderer.add (*b.region);
    p->setPlayHead (&ph);
    p->setNonRealtime (true);
    p->prepareToPlay (kFs, kBlock);
    check (p->getLatencySamples() == 0, "bound: no latency (the clips are rendered ahead)");

    std::unique_ptr<juce::AudioProcessorEditor> ed (p->createEditor());
    ed->setSize (1200, 800);
    NoteEditorPanel* panel = findPanel (*ed);
    check (panel != nullptr, "the editor has a Note Editor panel");

    const bool analysed = pumpUntil (dc, [&]
    {
        return dc.isAudioSourceContentAvailable (a.source.ara->getPluginRef(), ARA::kARAContentTypeNotes)
            && dc.isAudioSourceContentAvailable (b.source.ara->getPluginRef(), ARA::kARAContentTypeNotes);
    }, 120.0);
    check (analysed, "both clips were analysed");

    const auto sessionPitches = [&p]
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        juce::String s;
        for (const auto& n : p->noteHooks.session().notes()) s << (int) std::lround (n.originalCentre) << " ";
        return s.trim();
    };
    const auto statusLine = [&]
    {
        juce::StringArray labels;
        collectLabels (*ed, labels);
        for (const auto& t : labels) if (t.startsWith ("ARA - ")) return t;
        return juce::String();
    };

    // ---- the clip under the playhead
    std::printf ("\n[Note Editor: the clip under the playhead]\n");
    stoppedAt (*p, ph, 6.0);
    pump (dc, 600);
    check (p->araView().valid && p->araView().name == "Chorus", "playhead in the Chorus clip: it is shown (" + p->araView().name + ")");
    check (sessionPitches() == "67 62", "the Note Editor has the Chorus notes (" + sessionPitches() + ")");
    check (statusLine().contains ("Chorus") && statusLine().contains ("2 notes"), "status line: '" + statusLine() + "'");
    stoppedAt (*p, ph, 1.0);
    pump (dc, 600);
    check (p->araView().name == "Verse" && sessionPitches() == "57 60 64", "playhead in the Verse clip: Verse notes shown (" + sessionPitches() + ")");
    check (statusLine().startsWith ("ARA - Verse - 3 notes"), "status line: '" + statusLine() + "'");

    // ---- the host's selection wins over the playhead
    std::printf ("\n[Note Editor: the clip selected in the host]\n");
    const auto select = [&] (std::vector<ARA::ARAPlaybackRegionRef> refs)
    {
        auto sel = juce::makeARASizedStruct (&ARA::ARAViewSelection::timeRange, (ARA::ARASize) refs.size(), refs.empty() ? nullptr : refs.data(),
                                             (ARA::ARASize) 0, (const ARA::ARARegionSequenceRef*) nullptr, (const ARA::ARAContentTimeRange*) nullptr);
        pei->editorViewInterface->notifySelection (pei->editorViewRef, &sel);
    };
    select ({ b.region->getPluginRef() });
    pump (dc, 600);
    check (p->araView().name == "Chorus" && sessionPitches() == "67 62", "Chorus selected (playhead in Verse): Chorus shown (" + sessionPitches() + ")");
    select ({});
    pump (dc, 600);
    check (p->araView().name == "Verse", "selection cleared: back to the clip under the playhead (" + p->araView().name + ")");

    // ---- an edit in the Note Editor reaches the clip
    std::printf ("\n[Note Editor edit -> ARA modification -> rendered clip]\n");
    {
        std::lock_guard<std::mutex> l (p->sessionMutex);
        auto& s = p->noteHooks.session();
        uint32_t id = 0;
        for (const auto& n : s.notes()) if (std::abs (n.start - 1.25) < 0.1) id = n.id;
        check (id != 0 && s.setEditedPitch (id, 63.0f), "edited the Verse C4 note to Eb4 in the Note Editor");
    }
    pump (dc, 1500);
    const auto modA = readNotes (dc, [&] { return dc.createAudioModificationContentReader (a.mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
    const auto modB = readNotes (dc, [&] { return dc.createAudioModificationContentReader (b.mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
    const auto* e = noteAt (modA, 1.6);
    check (e != nullptr && e->pitch == 63, "the Verse modification has the edit (" + describe (modA) + ")");
    check (modB.size() == 2 && modB[0].pitch == 67 && modB[1].pitch == 62, "the Chorus modification is untouched (" + describe (modB) + ")");
    const auto out = renderSong (*p, ph, dc, 8.0);
    const double mC = midiOf (out, 1.5, 1.8), mA = midiOf (out, 0.45, 0.75), mB = midiOf (out, 5.0 + 0.55, 5.0 + 0.85);
    check (std::abs (mC - 63.0) < 0.35, "the rendered Verse plays the edited note at Eb4 (MIDI " + juce::String (mC, 2) + ")");
    check (std::abs (mA - 57.0) < 0.35 && std::abs (mB - 67.0) < 0.35, "other notes / the Chorus unchanged (MIDI " + juce::String (mA, 2) + ", " + juce::String (mB, 2) + ")");
    {
        juce::MemoryOutputStream o;
        dc.storeObjectsToArchive (Archiving::WC::toHostRef (&o), nullptr);
        Archive arc;
        bool has = parseArchive (o.getMemoryBlock(), arc) && arc.mods.size() == 2;
        bool edited = false;
        for (const auto& m : arc.mods)
        {
            pn::NoteSession s;
            if (m.id == "clip-a" && m.has && s.deserialize (m.blob))
                for (const auto& n : s.notes()) if (std::abs (n.start - 1.25) < 0.1 && std::abs (n.editedPitch - 63.0f) < 0.01f) edited = true;
        }
        check (has && edited, "the ARA archive carries the Note Editor edit");
    }

    // ---- the plug-in state of a bound instance has no clip data (that is in the ARA archive)
    juce::MemoryBlock state;
    p->getStateInformation (state);
    check (state.getSize() > 0 && state.getSize() < 200000, "bound: plug-in state holds settings only (" + juce::String ((int) state.getSize()) + " bytes)");

    ed.reset();
    p->releaseResources();
    renderer.remove (*a.region);   // (JUCE 8.0.4's registry destructor erases from the map it iterates)
    renderer.remove (*b.region);
    renderer = {};
    a.region.reset(); b.region.reset();
    p.reset();
    a.mod.reset(); b.mod.reset();
    a.source.ara.reset(); b.source.ara.reset();
    seq.reset(); ctx.reset();
    host.reset();

    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL ARA EDITOR CHECKS PASSED" : "ARA EDITOR CHECKS FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
