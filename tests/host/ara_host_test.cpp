// ARA 2 host test: loads the BUILT PolyTune VST3 the way an ARA host does (VST3 + ARA factory,
// JUCE's ARA hosting helpers), and checks through the ARA API only:
//   1. analysis: the plug-in finds the notes of a synthetic sung (vowel) audio source
//      (audio source, audio modification and playback region content readers, kARAContentTypeNotes);
//   2. playback: the rendered playback region output has the source's pitches, at the region's
//      position (start in playback time), and nothing outside the region;
//   3. an edit (one note moved +3 semitones, made in a saved ARA archive the way a project file
//      carries it) is audible in the rendered region output;
//   4. moving / trimming the region keeps the edit on the same audio (the same sung note);
//   5. the archive round-trip restores the analysis and the edits without a new analysis;
//   6. CHARACTER (F4): the clip renders with the lead's voice character (Character Nasal 100).
// The plug-in is loaded from the path given as argv[1] (default: the build's VST3).
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "ara_test_host.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <thread>

static const std::vector<SungNote> kNotes = { { 0.20, 1.00, 57.0 }, { 1.25, 2.05, 60.0 }, { 2.30, 3.10, 64.0 } };
static constexpr double kSourceSeconds = 3.5;

#ifndef POLYTUNE_VST3_PATH
 #define POLYTUNE_VST3_PATH ""
#endif

// ---- one host document with one plug-in instance (one track, one clip) -----------------------------
struct Doc
{
    // JUCE's VST3 hosting keeps the plug-in's module loaded only while an instance exists, and the
    // ARA document controller must outlive the instances bound to it: an unbound instance keeps the
    // module loaded until the document controller is gone (a DAW keeps its modules loaded itself).
    std::unique_ptr<juce::AudioPluginInstance> keeper;
    std::unique_ptr<juce::AudioPluginInstance> plugin;
    std::unique_ptr<juce::ARAHostDocumentController> host;
    ModelUpdates* updates = nullptr;
    AudioAccess* access = nullptr;
    HostAudioSource source;
    std::unique_ptr<juce::ARAHostModel::MusicalContext> context;
    std::unique_ptr<juce::ARAHostModel::RegionSequence> sequence;
    std::unique_ptr<juce::ARAHostModel::AudioModification> mod;
    std::unique_ptr<juce::ARAHostModel::PlaybackRegion> region;
    juce::ARAHostModel::PlugInExtensionInstance ext;
    juce::ARAHostModel::PlaybackRendererInterface renderer;
    PlayHead playHead;
    int hostTag = 0;

    ARA::Host::DocumentController& dc() { return host->getDocumentController(); }

    ~Doc()
    {
        if (plugin != nullptr) plugin->releaseResources();
        // (JUCE 8.0.4's PlaybackRegionRegistry destructor erases from the map it iterates: remove first)
        if (region != nullptr && ext.isValid()) renderer.remove (*region);
        renderer = {};
        region.reset();
        mod.reset();
        source.ara.reset();
        sequence.reset();
        context.reset();
        ext = {};
        plugin.reset();   // (the plug-in instance goes before its document controller)
        host.reset();
        keeper.reset();
    }
};

static ARA::ARAPlaybackRegionProperties regionProps (Doc& d, double modStart, double dur, double playStart)
{
    auto p = juce::ARAHostModel::PlaybackRegion::getEmptyProperties();
    p.transformationFlags = ARA::kARAPlaybackTransformationNoChanges;
    p.startInModificationTime = modStart;
    p.durationInModificationTime = dur;
    p.startInPlaybackTime = playStart;
    p.durationInPlaybackTime = dur;
    p.musicalContextRef = d.context->getPluginRef();
    p.regionSequenceRef = d.sequence->getPluginRef();
    p.name = "Vocal clip";
    p.color = nullptr;
    return p;
}

// Creates the instance, the document and its model (inside one edit cycle); `restore` (an archive)
// is restored in that same edit cycle, as a host does when it opens a project.
static std::unique_ptr<Doc> makeDoc (const juce::PluginDescription& desc, juce::AudioPluginFormatManager& fm,
                                     const std::vector<float>& audio, const juce::MemoryBlock* restore,
                                     double regionStart, juce::String& error)
{
    auto d = std::make_unique<Doc>();
    d->keeper = fm.createPluginInstance (desc, kFs, kBlock, error);
    d->plugin = fm.createPluginInstance (desc, kFs, kBlock, error);
    if (d->plugin == nullptr) return {};
    juce::ARAFactoryWrapper factory;
    bool got = false;
    juce::createARAFactoryAsync (*d->plugin, [&] (juce::ARAFactoryWrapper f) { factory = std::move (f); got = true; });
    const auto end = juce::Time::getMillisecondCounterHiRes() + 10000.0;
    while (! got && juce::Time::getMillisecondCounterHiRes() < end) juce::MessageManager::getInstance()->runDispatchLoopUntil (10);
    if (factory.get() == nullptr) { error = "no ARA factory"; return {}; }

    auto updates = std::make_unique<ModelUpdates>();
    auto access = std::make_unique<AudioAccess>();
    d->updates = updates.get();
    d->access = access.get();
    d->host = juce::ARAHostDocumentController::create (factory, "PolyTune ARA host test", std::move (access), std::make_unique<Archiving>(),
                                                       std::make_unique<NoContent>(), std::move (updates), std::make_unique<NoPlayback>());
    if (d->host == nullptr) { error = "ARAHostDocumentController::create failed"; return {}; }
    auto& dc = d->dc();
    d->source.samples = audio;
    {
        juce::ARAEditGuard guard (dc);
        auto mc = juce::ARAHostModel::MusicalContext::getEmptyProperties();
        mc.name = "Song"; mc.orderIndex = 0; mc.color = nullptr;
        d->context = std::make_unique<juce::ARAHostModel::MusicalContext> (juce::ARAHostModel::ConversionFunctions<Doc*, ARA::ARAMusicalContextHostRef>::toHostRef (d.get()), dc, mc);
        auto rs = juce::ARAHostModel::RegionSequence::getEmptyProperties();
        rs.name = "Vocal track"; rs.orderIndex = 0; rs.musicalContextRef = d->context->getPluginRef(); rs.color = nullptr;
        d->sequence = std::make_unique<juce::ARAHostModel::RegionSequence> (juce::ARAHostModel::ConversionFunctions<Doc*, ARA::ARARegionSequenceHostRef>::toHostRef (d.get()), dc, rs);
        auto as = juce::ARAHostModel::AudioSource::getEmptyProperties();
        as.name = "vowel.wav"; as.persistentID = "source-vowel";
        as.sampleCount = (ARA::ARASampleCount) audio.size(); as.sampleRate = kFs; as.channelCount = 1; as.merits64BitSamples = false;
        d->source.ara = std::make_unique<juce::ARAHostModel::AudioSource> (juce::ARAHostModel::ConversionFunctions<HostAudioSource*, ARA::ARAAudioSourceHostRef>::toHostRef (&d->source), dc, as);
        auto am = juce::ARAHostModel::AudioModification::getEmptyProperties();
        am.name = "vowel.wav (PolyTune)"; am.persistentID = "mod-vowel";
        d->mod = std::make_unique<juce::ARAHostModel::AudioModification> (juce::ARAHostModel::ConversionFunctions<Doc*, ARA::ARAAudioModificationHostRef>::toHostRef (d.get()), dc, *d->source.ara, am);
        d->region = std::make_unique<juce::ARAHostModel::PlaybackRegion> (juce::ARAHostModel::ConversionFunctions<Doc*, ARA::ARAPlaybackRegionHostRef>::toHostRef (d.get()), dc, *d->mod,
                                                                          regionProps (*d, 0.0, kSourceSeconds, regionStart));
        if (restore != nullptr)
        {
            juce::MemoryBlock copy (*restore);
            if (! dc.restoreObjectsFromArchive (Archiving::RC::toHostRef (&copy), nullptr)) { error = "restoreObjectsFromArchive failed"; return {}; }
        }
    }
    d->source.ara->enableAudioSourceSamplesAccess (true);

    // one track: playback renderer + editor renderer + editor view (as hosts bind a track's instance)
    const auto roles = ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole;
    d->ext = d->host->bindDocumentToPluginInstance (*d->plugin, roles, roles);
    if (! d->ext.isValid()) { error = "bindDocumentToPluginInstance failed"; return {}; }
    d->renderer = d->ext.getPlaybackRendererInterface();
    d->renderer.add (*d->region);
    d->plugin->setPlayHead (&d->playHead);
    d->plugin->setNonRealtime (true);   // an export / bounce: renders in progress are waited for
    d->plugin->prepareToPlay (kFs, kBlock);
    return d;
}

// Plays the song from t0 to t1 on an audio thread (the message thread keeps running); returns the
// output's channel 0, indexed from song time 0.
static std::vector<float> renderSong (Doc& d, double t1)
{
    std::vector<float> out ((size_t) (t1 * kFs) + kBlock, 0.0f);
    std::atomic<bool> done { false };
    std::thread audio ([&]
    {
        juce::AudioBuffer<float> buf (std::max (2, d.plugin->getTotalNumOutputChannels()), kBlock);
        juce::MidiBuffer midi;
        d.playHead.playing = true;
        for (size_t s = 0; s + kBlock <= out.size(); s += kBlock)
        {
            d.playHead.time = (double) s / kFs;
            buf.clear();
            d.plugin->processBlock (buf, midi);
            std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + kBlock, out.begin() + (long) s);
        }
        d.playHead.playing = false;
        done = true;
    });
    while (! done) pump (d.dc(), 10);
    audio.join();
    return out;
}

// ---- CHARACTER (F4): band level (RBJ band-pass, Q q) of x over [t0, t1), in dB ----
static double bandDb (const std::vector<float>& x, double f, double t0, double t1, double q = 2.0)
{
    static constexpr double kPi = 3.14159265358979323846;
    const double w = 2.0 * kPi * f / kFs, al = std::sin (w) / (2.0 * q), a0 = 1.0 + al;
    const double b0 = al / a0, b2 = -al / a0, a1 = -2.0 * std::cos (w) / a0, a2 = (1.0 - al) / a0;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0, e = 0;
    int n = 0;
    const int i0 = (int) (t0 * kFs), i1 = std::min ((int) x.size(), (int) (t1 * kFs));
    for (int i = 0; i < i1; ++i)
    {
        const double v = x[(size_t) i], y = b0 * v + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = v; y2 = y1; y1 = y;
        if (i >= i0) { e += y * y; ++n; }
    }
    return 10.0 * std::log10 (e / std::max (1, n) + 1.0e-30);
}

static juce::MemoryBlock storeArchive (Doc& d)
{
    juce::MemoryOutputStream o;
    d.dc().storeObjectsToArchive (Archiving::WC::toHostRef (&o), nullptr);
    return o.getMemoryBlock();
}

// ==================================================================================================
int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    int failures = 0;
    const CheckFn check = [&failures] (bool ok, const juce::String& what)
    {
        std::printf ("%s  %s\n", ok ? "PASS" : "FAIL", what.toRawUTF8());
        std::fflush (stdout);
        if (! ok) ++failures;
    };
    const juce::String path = argc > 1 ? juce::String (argv[1]) : juce::String (POLYTUNE_VST3_PATH);
    std::printf ("PolyTune ARA host test: %s\n", path.toRawUTF8());

    juce::AudioPluginFormatManager fm;
    fm.addFormat (new juce::VST3PluginFormat());
    juce::OwnedArray<juce::PluginDescription> types;
    juce::VST3PluginFormat vst3;
    vst3.findAllTypesForFile (types, path);
    check (types.size() == 1, "the VST3 was found and scanned (" + juce::String (types.size()) + " type)");
    if (types.isEmpty()) return 1;
    const juce::PluginDescription desc = *types[0];
    check (desc.hasARAExtension, "the VST3 declares the ARA extension");

    const auto audio = makeVowelSource (kNotes, kSourceSeconds);
    const juce::String expected = "0.20-1.00s:57, 1.25-2.05s:60, 2.30-3.10s:64";

    // ---------------------------------------------------------------- 1 + 2: analysis and playback
    std::printf ("\n[1. analysis of an ARA audio source / 2. playback region output]\n");
    juce::MemoryBlock analysedArchive;
    {
        juce::String err;
        auto d = makeDoc (desc, fm, audio, nullptr, 1.0, err);
        check (d != nullptr, "ARA document + plug-in instance bound (" + err + ")");
        if (d == nullptr) return 1;
        auto& dc = d->dc();
        const auto src = d->source.ara->getPluginRef();
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        const bool analysed = pumpUntil (dc, [&] { return dc.isAudioSourceContentAvailable (src, ARA::kARAContentTypeNotes); }, 120.0);
        std::printf ("      (analysis took %.2f s, %d host reads)\n", (juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0, d->access->reads.load());
        check (analysed, "the plug-in analysed the audio source (notes content available)");
        check (d->updates->analysisStarted.load() == 1 && d->updates->analysisCompleted.load() == 1,
               "analysis progress was reported (started " + juce::String (d->updates->analysisStarted.load()) + ", completed " + juce::String (d->updates->analysisCompleted.load()) + ")");
        check (d->updates->sourceChanged.load() > 0 && d->updates->modChanged.load() > 0, "source / modification content changes were notified");

        const auto srcNotes = readNotes (dc, [&] { return dc.createAudioSourceContentReader (src, ARA::kARAContentTypeNotes, nullptr); });
        std::printf ("      source notes: %s   (expected %s)\n", describe (srcNotes).toRawUTF8(), expected.toRawUTF8());
        bool notesOk = srcNotes.size() == 3;
        for (size_t k = 0; notesOk && k < 3; ++k)
            notesOk = srcNotes[k].pitch == (int) kNotes[k].midi && std::abs (srcNotes[k].start - kNotes[k].a) < 0.08
                   && std::abs (srcNotes[k].start + srcNotes[k].dur - kNotes[k].b) < 0.12
                   && std::abs (12.0 * std::log2 (srcNotes[k].freq / (440.0 * std::pow (2.0, (kNotes[k].midi - 69.0) / 12.0)))) < 0.3;
        check (notesOk, "analysis found the 3 sung notes (pitch, start, end, frequency) in the audio source");

        const auto modNotes = readNotes (dc, [&] { return dc.createAudioModificationContentReader (d->mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
        check (modNotes.size() == 3 && describe (modNotes) == describe (srcNotes), "the audio modification has the same notes (no edits yet)");
        const auto regNotes = readNotes (dc, [&] { return dc.createPlaybackRegionContentReader (d->region->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
        bool regOk = regNotes.size() == 3;
        for (size_t k = 0; regOk && k < 3; ++k) regOk = std::abs (regNotes[k].start - (srcNotes[k].start + 1.0)) < 1.0e-6 && regNotes[k].pitch == srcNotes[k].pitch;
        check (regOk, "the playback region's notes are in playback time (region starts at 1.0 s): " + describe (regNotes));

        pump (dc, 800);   // the plug-in's render of the modification (debounced settings / edits)
        const auto out = renderSong (*d, 5.0);
        bool pitchOk = true;
        juce::String got;
        for (const auto& n : kNotes)
        {
            const double m = midiOf (out, 1.0 + n.a + 0.25, 1.0 + n.b - 0.25);
            got << juce::String (m, 2) << " ";
            pitchOk = pitchOk && std::abs (m - n.midi) < 0.35;
        }
        check (pitchOk, "region output plays the sung notes at the region position (MIDI " + got.trim() + ")");
        check (rmsOf (out, 0.0, 0.95) < 1.0e-4 && rmsOf (out, 4.55, 5.0) < 1.0e-4 && rmsOf (out, 2.5, 2.9) > 0.01,
               "silence outside the region, signal inside (rms before " + juce::String (rmsOf (out, 0.0, 0.95), 6) + ")");
        // real-time playback (no waiting): the same output once the render is done
        d->plugin->releaseResources();
        d->plugin->setNonRealtime (false);
        d->plugin->prepareToPlay (kFs, kBlock);
        pump (dc, 500);
        const auto live = renderSong (*d, 5.0);
        const double lm = midiOf (live, 1.0 + 1.5, 1.0 + 1.8);
        check (std::abs (lm - 60.0) < 0.35 && rmsOf (live, 2.5, 2.9) > 0.01, "real-time playback plays the rendered clip too (MIDI " + juce::String (lm, 2) + ")");

        // ---- 6. CHARACTER (F4): the clip renders with the lead's character (Character Nasal 100) ----
        std::printf ("\n[6. CHARACTER: the clip renders with the lead's voice character]\n");
        juce::AudioProcessorParameter* nasal = nullptr;
        for (auto* prm : d->plugin->getParameters())
            if (prm->getName (64) == "Character Nasal") nasal = prm;
        check (nasal != nullptr, "the host sees the Character Nasal parameter");
        if (nasal != nullptr)
        {
            d->plugin->releaseResources();
            d->plugin->setNonRealtime (true);
            d->plugin->prepareToPlay (kFs, kBlock);
            // (a VST3 host delivers parameter changes with the next process call: play a moment first)
            nasal->setValueNotifyingHost (1.0f);
            renderSong (*d, 0.05);
            pump (dc, 800);   // the plug-in re-renders the clip with the new character
            const auto chr = renderSong (*d, 5.0);
            const double t0 = 1.0 + 1.25 + 0.2, t1 = 1.0 + 2.05 - 0.1;   // the C4 note in playback time
            const double g1k = bandDb (chr, 1000.0, t0, t1) - bandDb (out, 1000.0, t0, t1);
            const double g250 = bandDb (chr, 262.0, t0, t1, 12.0) - bandDb (out, 262.0, t0, t1, 12.0);
            const double mc = midiOf (chr, t0 + 0.05, t1 - 0.05);
            std::printf ("  Nasal 100 on the clip: %+.1f dB near 1 kHz, %+.1f dB at the fundamental, MIDI %.2f\n", g1k, g250, mc);
            check (g1k > 6.0 && std::abs (g250) < 2.0 && std::abs (mc - 60.0) < 0.35,
                   "the clip's output has the lead character (Nasal 100 raises it near 1 kHz, the pitch and the fundamental stay)");
            check (rmsOf (chr, 0.0, 0.95) < 1.0e-4 && rmsOf (chr, 4.55, 5.0) < 1.0e-4, "with the character on: still silent outside the region");
            nasal->setValueNotifyingHost (0.0f);
            renderSong (*d, 0.05);
            pump (dc, 800);
            const auto back = renderSong (*d, 5.0);
            bool same = back.size() == out.size();
            for (size_t i = 0; same && i < out.size(); ++i) same = back[i] == out[i];
            check (same, "Nasal back to 0: the clip renders bit-identical to the render without character");
        }
        analysedArchive = storeArchive (*d);
    }

    // ---------------------------------------------------------------- 3: an edit is audible
    std::printf ("\n[3. an edit (C4 -> Eb4, +3 semitones) in the ARA archive is audible in the region output]\n");
    Archive arc;
    check (parseArchive (analysedArchive, arc) && arc.version == 1 && arc.sources.size() == 1 && arc.mods.size() == 1
           && arc.sources[0].id == "source-vowel" && arc.sources[0].has && arc.mods[0].id == "mod-vowel" && arc.mods[0].has,
           "the ARA archive holds the source analysis and the modification's notes (" + juce::String ((int) analysedArchive.getSize()) + " bytes)");
    {
        pn::NoteSession s;
        bool edited = s.deserialize (arc.mods[0].blob);
        uint32_t id = 0;
        for (const auto& n : s.notes()) if (std::abs (n.start - 1.25) < 0.1) id = n.id;
        edited = edited && id != 0 && s.setEditedPitch (id, 63.0f);
        check (edited, "edited the modification's C4 note to Eb4 (63)");
        arc.mods[0].blob = s.serialize();
    }
    const juce::MemoryBlock editedArchive = writeArchive (arc);

    juce::MemoryBlock roundTrip;
    {
        juce::String err;
        auto d = makeDoc (desc, fm, audio, &editedArchive, 1.0, err);
        check (d != nullptr, "a second document restored from the edited archive (" + err + ")");
        if (d == nullptr) return 1;
        auto& dc = d->dc();
        const auto src = d->source.ara->getPluginRef();
        // the analysis is there straight from the archive, before the plug-in has read any audio
        check (dc.isAudioSourceContentAvailable (src, ARA::kARAContentTypeNotes) && ! dc.isAudioSourceContentAnalysisIncomplete (src, ARA::kARAContentTypeNotes),
               "restored: source notes available at once (no analysis needed)");
        const auto modNotes = readNotes (dc, [&] { return dc.createAudioModificationContentReader (d->mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
        const auto* e = noteAt (modNotes, 1.6);
        check (modNotes.size() == 3 && e != nullptr && e->pitch == 63, "restored: the modification's notes carry the edit (" + describe (modNotes) + ")");

        pumpUntil (dc, [&] { return d->access->reads.load() > 0; }, 30.0);
        pump (dc, 1500);
        auto out = renderSong (*d, 5.0);
        const double mA = midiOf (out, 1.45, 1.75), mC = midiOf (out, 1.0 + 1.5, 1.0 + 1.8), mE = midiOf (out, 1.0 + 2.55, 1.0 + 2.85);
        check (std::abs (mC - 63.0) < 0.35, "the edited note sounds at Eb4 in the region output (MIDI " + juce::String (mC, 2) + ")");
        check (std::abs (mA - 57.0) < 0.35 && std::abs (mE - 64.0) < 0.35,
               "the other notes are unchanged (MIDI " + juce::String (mA, 2) + ", " + juce::String (mE, 2) + ")");

        // ------------------------------------------------------------ 4: moving the region
        std::printf ("\n[4. moving / trimming the playback region keeps the edit on the same audio]\n");
        d->region->update (regionProps (*d, 0.0, kSourceSeconds, 3.0));   // clip moved from 1.0 s to 3.0 s
        pump (dc, 1000);
        const auto movedNotes = readNotes (dc, [&] { return dc.createPlaybackRegionContentReader (d->region->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
        const auto* me = noteAt (movedNotes, 3.0 + 1.6);
        check (me != nullptr && me->pitch == 63, "moved region: the edited note is at 4.25 s in playback time (" + describe (movedNotes) + ")");
        out = renderSong (*d, 7.0);
        const double m1 = midiOf (out, 3.0 + 1.5, 3.0 + 1.8), m0 = midiOf (out, 3.0 + 0.45, 3.0 + 0.75), m2 = midiOf (out, 3.0 + 2.55, 3.0 + 2.85);
        check (std::abs (m1 - 63.0) < 0.35, "moved region: the edit is still on the C4 note's audio (MIDI " + juce::String (m1, 2) + " at 4.5-4.8 s)");
        check (std::abs (m0 - 57.0) < 0.35 && std::abs (m2 - 64.0) < 0.35, "moved region: the other notes unchanged (MIDI " + juce::String (m0, 2) + ", " + juce::String (m2, 2) + ")");
        check (rmsOf (out, 0.0, 2.95) < 1.0e-4, "moved region: nothing plays where the region was");

        // trimmed: plays modification time [1.0, 3.5) from 0.5 s in playback time (offset -0.5 s)
        d->region->update (regionProps (*d, 1.0, 2.5, 0.5));
        pump (dc, 1000);
        out = renderSong (*d, 3.5);
        const double t1 = midiOf (out, 0.5 - 1.0 + 1.5, 0.5 - 1.0 + 1.8), t2 = midiOf (out, 0.5 - 1.0 + 2.55, 0.5 - 1.0 + 2.85);
        check (std::abs (t1 - 63.0) < 0.35 && std::abs (t2 - 64.0) < 0.35,
               "trimmed region (start offset 1.0 s): edit on the same note (MIDI " + juce::String (t1, 2) + ", then " + juce::String (t2, 2) + ")");
        check (rmsOf (out, 0.0, 0.45) < 1.0e-4 && rmsOf (out, 3.05, 3.5) < 1.0e-4, "trimmed region: silent before its start and after its end");
        check (d->updates->analysisStarted.load() == 0, "restored document: no new analysis was started");
        roundTrip = storeArchive (*d);
    }

    // ---------------------------------------------------------------- 5: archive round-trip
    std::printf ("\n[5. archive round-trip]\n");
    {
        Archive b;
        check (parseArchive (roundTrip, b) && b.mods.size() == 1 && b.sources.size() == 1, "the restored document stores a valid archive");
        pn::NoteSession was, now, anaWas, anaNow;
        const bool ok = b.mods.size() == 1 && b.sources.size() == 1 && was.deserialize (arc.mods[0].blob) && now.deserialize (b.mods[0].blob)
                     && anaWas.deserialize (arc.sources[0].blob) && anaNow.deserialize (b.sources[0].blob);
        bool same = ok && was.notes().size() == now.notes().size() && anaWas.notes().size() == anaNow.notes().size();
        for (size_t k = 0; same && k < was.notes().size(); ++k)
        {
            const auto& x = was.notes()[k]; const auto& y = now.notes()[k];
            same = std::abs (x.start - y.start) < 1.0e-9 && std::abs (x.end - y.end) < 1.0e-9 && x.editedPitch == y.editedPitch
                && x.originalCentre == y.originalCentre && x.state == y.state;
        }
        check (same, "notes and edits survive store -> restore -> store unchanged");

        juce::String err;
        auto d = makeDoc (desc, fm, audio, &roundTrip, 1.0, err);
        check (d != nullptr, "a third document restored from the round-tripped archive (" + err + ")");
        if (d != nullptr)
        {
            auto& dc = d->dc();
            const auto modNotes = readNotes (dc, [&] { return dc.createAudioModificationContentReader (d->mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
            const auto* e = noteAt (modNotes, 1.6);
            check (modNotes.size() == 3 && e != nullptr && e->pitch == 63, "third document: the edit is there (" + describe (modNotes) + ")");
            pump (dc, 1500);
            check (d->updates->analysisStarted.load() == 0, "third document: no new analysis");
            // a corrupt archive is refused without harm
            juce::MemoryBlock bad (roundTrip);
            static_cast<char*> (bad.getData())[2] ^= 0x55;
            bool refused = false;
            {
                juce::ARAEditGuard guard (dc);
                refused = ! dc.restoreObjectsFromArchive (Archiving::RC::toHostRef (&bad), nullptr);
            }
            const auto after = readNotes (dc, [&] { return dc.createAudioModificationContentReader (d->mod->getPluginRef(), ARA::kARAContentTypeNotes, nullptr); });
            check (refused && describe (after) == describe (modNotes), "a corrupt archive is refused and changes nothing");
        }
    }

    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL ARA HOST CHECKS PASSED" : "ARA HOST CHECKS FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
