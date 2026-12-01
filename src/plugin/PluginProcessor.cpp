#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "MonoTuner.h"
#include "PolyTuner.h"
#include "notes/NoteTools.h"
#include "live/HarmonyEngine.h"
#include "notes/BatchJob.h"   // Phase 3 multi-track (batch)

namespace
{
    struct ScaleDef { const char* name; std::vector<int> steps; };

    const std::vector<ScaleDef>& scales()
    {
        static const std::vector<ScaleDef> s {
            { "Chromatic",        { 0,1,2,3,4,5,6,7,8,9,10,11 } },
            { "Major",            { 0,2,4,5,7,9,11 } },
            { "Minor",            { 0,2,3,5,7,8,10 } },
            { "Harmonic Minor",   { 0,2,3,5,7,8,11 } },
            { "Melodic Minor",    { 0,2,3,5,7,9,11 } },
            { "Major Pentatonic", { 0,2,4,7,9 } },
            { "Minor Pentatonic", { 0,3,5,7,10 } },
            { "Blues",            { 0,3,5,6,7,10 } },
            { "Dorian",           { 0,2,3,5,7,9,10 } },
            { "Phrygian",         { 0,1,3,5,7,8,10 } },
            { "Lydian",           { 0,2,4,6,7,9,11 } },
            { "Mixolydian",       { 0,2,4,5,7,9,10 } },
            { "Locrian",          { 0,1,3,5,6,8,10 } },
            { "Custom",           {} },
        };
        return s;
    }

    const juce::StringArray noteNames { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };

    float getF (const juce::AudioProcessorValueTreeState& a, const char* id)
    {
        return a.getRawParameterValue (id)->load();
    }
}

namespace
{
    // Auto-Tune style input types: each sets the detection range (Hz). "Wide" covers every voice.
    struct InputTypeDef { const char* name; float lo, hi; };
    const InputTypeDef kInputTypes[] {
        { "Wide (Any Range)", -1.0f, -1.0f },   // uses the Lowest / Highest knobs
        { "Soprano",          160.0f, 1600.0f },
        { "Alto / Tenor",      90.0f, 1100.0f },
        { "Low Male",          50.0f,  700.0f },
        { "Instrument",        40.0f, 2500.0f },
        { "Bass Instrument",   25.0f,  500.0f },
    };
}

juce::StringArray PolyTuneProcessor::inputTypeNames()
{
    juce::StringArray n;
    for (auto& t : kInputTypes) n.add (t.name);
    return n;
}

juce::StringArray PolyTuneProcessor::scaleNames()
{
    juce::StringArray n;
    for (auto& s : scales()) n.add (s.name);
    return n;
}

juce::AudioProcessorValueTreeState::ParameterLayout PolyTuneProcessor::createLayout()
{
    using namespace juce;
    std::vector<std::unique_ptr<RangedAudioParameter>> p;
    auto pid = [] (const char* id) { return ParameterID { id, 1 }; };

    p.push_back (std::make_unique<AudioParameterChoice> (pid ("mode"), "Mode", StringArray { "Mono (Classic)", "Poly (Chords)" }, 0));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("key"), "Key", noteNames, 0));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("scale"), "Scale", scaleNames(), 0));
    for (int i = 0; i < 12; ++i)
        p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "note" + String (i), 1 },
                                                            "Custom " + noteNames[i], true));
    for (int i = 0; i < 12; ++i)
        p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "bypass" + String (i), 1 },
                                                            "Bypass " + noteNames[i], false));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("learnMidi"), "Learn Scale From MIDI", false));

    p.push_back (std::make_unique<AudioParameterFloat> (pid ("retune"), "Retune Speed",
                    NormalisableRange<float> (0.0f, 400.0f, 0.1f, 0.4f), 20.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("amount"), "Amount",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("humanize"), "Humanize",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("tolerance"), "Tolerance",
                    NormalisableRange<float> (0.0f, 50.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("cents")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("flexTune"), "Flex-Tune",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("naturalVibrato"), "Natural Vibrato",
                    NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("dB")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("scaleDetune"), "Scale Detune",
                    NormalisableRange<float> (-100.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("cents")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("throat"), "Throat Length",
                    NormalisableRange<float> (50.0f, 180.0f, 0.1f), 100.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("inputType"), "Input Type", inputTypeNames(), 0));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("vibShape"), "Vibrato Shape",
                    StringArray { "None", "Sine", "Square", "Sawtooth" }, 0));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibRate"), "Vibrato Rate",
                    NormalisableRange<float> (0.1f, 10.0f, 0.01f), 5.5f,
                    AudioParameterFloatAttributes().withLabel ("Hz")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibDepth"), "Vibrato Depth",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 25.0f,
                    AudioParameterFloatAttributes().withLabel ("cents")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibDelay"), "Vibrato Delay",
                    NormalisableRange<float> (0.0f, 2000.0f, 1.0f, 0.5f), 300.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibOnset"), "Vibrato Onset",
                    NormalisableRange<float> (0.0f, 2000.0f, 1.0f, 0.5f), 300.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibVariation"), "Vibrato Variation",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("vibAmp"), "Vibrato Amplitude",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("transpose"), "Transpose",
                    NormalisableRange<float> (-24.0f, 24.0f, 0.01f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("st")));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("formant"), "Keep Formants", true));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("formantShift"), "Formant Shift",
                    NormalisableRange<float> (-12.0f, 12.0f, 0.01f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("st")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("lowHz"), "Lowest Note",
                    NormalisableRange<float> (20.0f, 500.0f, 0.1f, 0.4f), 30.0f,
                    AudioParameterFloatAttributes().withLabel ("Hz")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("highHz"), "Highest Note",
                    NormalisableRange<float> (200.0f, 4000.0f, 1.0f, 0.4f), 2000.0f,
                    AudioParameterFloatAttributes().withLabel ("Hz")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("sensitivity"), "Tracking",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 50.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterInt> (pid ("voices"), "Max Voices", 1, 8, 6));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("quality"), "Poly Quality",
                    StringArray { "Low Latency", "High Quality" }, 1));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("midiTargets"), "MIDI Targets", false));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("midiAnyOctave"), "MIDI Any Octave", true));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("a4"), "A4 Reference",
                    NormalisableRange<float> (415.0f, 466.0f, 0.1f), 440.0f,
                    AudioParameterFloatAttributes().withLabel ("Hz")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("noteRetune"), "Note Transition",
                    NormalisableRange<float> (0.0f, 200.0f, 0.1f, 0.5f), 8.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("useEdits"), "Use Note Edits", true));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("mix"), "Mix",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("output"), "Output",
                    NormalisableRange<float> (-24.0f, 12.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("dB")));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("clipGuard"), "Clip Guard", true));

    // ---- Live features ----------------------------------------------------------------------
    p.push_back (std::make_unique<AudioParameterBool> (pid ("breathProtect"), "Breath Protect", true));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("breathLevel"), "Breath Level",
                    NormalisableRange<float> (-24.0f, 6.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("dB")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("deEss"), "De-ess",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("octaveGuard"), "Octave Guard", true));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("stabilizer"), "Stabilizer",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterBool> (pid ("liveMode"), "Ultra-Low Latency", false));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("harmSource"), "Harmony Source",
                    StringArray { "Scale Intervals", "MIDI Notes" }, 0));
    {
        static const float defPan[4] { -50.0f, 50.0f, -25.0f, 25.0f };
        for (int v = 1; v <= 4; ++v)
        {
            const String n (v);
            p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "h" + n + "Interval", 1 }, "Harmony " + n + " Interval",
                                                                  harmonyIntervalNames(), 0));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "h" + n + "Level", 1 }, "Harmony " + n + " Level",
                            NormalisableRange<float> (-30.0f, 6.0f, 0.1f), 0.0f, AudioParameterFloatAttributes().withLabel ("dB")));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "h" + n + "Pan", 1 }, "Harmony " + n + " Pan",
                            NormalisableRange<float> (-100.0f, 100.0f, 1.0f), defPan[v - 1]));
        }
    }
    p.push_back (std::make_unique<AudioParameterInt> (pid ("dblCount"), "Doubles", 0, 8, 0));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("dblSpread"), "Double Spread",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 70.0f, AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("dblTight"), "Double Tightness",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 70.0f, AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("dblLevel"), "Double Level",
                    NormalisableRange<float> (-30.0f, 6.0f, 0.1f), -6.0f, AudioParameterFloatAttributes().withLabel ("dB")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("stackHumanize"), "Stack Humanize",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f, AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("harmMix"), "Harmony Mix",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f, AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("leadLevel"), "Lead Level",
                    NormalisableRange<float> (-60.0f, 6.0f, 0.1f, 2.0f), 0.0f, AudioParameterFloatAttributes().withLabel ("dB")));

    // ---- Phase 3 multi-track: CHORD TARGETS (the live auto-tune follows the chord track) ----
    p.push_back (std::make_unique<AudioParameterBool> (pid ("chordTargets"), "Chord Targets", false));
    // ==== Timeline features: A5 TRACKING (appended, so existing automation indices stay) ====
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("tracking"), "Tracking Mode",
                    StringArray { "Off", "Tuned (Low Latency)", "Dry" }, 0));
    p.push_back (std::make_unique<AudioParameterChoice> (pid ("trackWhen"), "Tracking Mode When",
                    StringArray { "Always", "While DAW Records" }, 0));
    // ==== end of timeline features ====

    // ==== CHARACTER (F4): voice character, lead + stack (appended, so existing automation indices stay) ====
    {
        const auto pct = AudioParameterFloatAttributes().withLabel ("%");
        const auto bip = AudioParameterFloatAttributes();
        for (int s = 0; s < 2; ++s)
        {
            const String px = s == 0 ? "chr" : "stk";
            const String nm = s == 0 ? "Character " : "Stack Character ";
            p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { px + "Preset", 1 }, nm + "Preset", characterPresetNames(), 0));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { px + "Gender", 1 }, nm + "Gender",
                            NormalisableRange<float> (-100.0f, 100.0f, 0.1f), 0.0f, bip));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { px + "Bright", 1 }, nm + "Brightness",
                            NormalisableRange<float> (-100.0f, 100.0f, 0.1f), 0.0f, bip));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { px + "Breath", 1 }, nm + "Breathiness",
                            NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f, pct));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { px + "Grit", 1 }, nm + "Grit",
                            NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f, pct));
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { px + "Nasal", 1 }, nm + "Nasal",
                            NormalisableRange<float> (0.0f, 100.0f, 0.1f), 0.0f, pct));
            if (s == 1)
                p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "stkWidth", 1 }, "Stack Width",
                                NormalisableRange<float> (0.0f, 200.0f, 0.1f), 100.0f, pct));
        }
    }
    // ==== end of CHARACTER ====

    return { p.begin(), p.end() };
}

PolyTuneProcessor::PolyTuneProcessor()
    : AudioProcessor (BusesProperties()
                        .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                        .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PolyTuneState", createLayout())
{
    for (auto& m : meterDetected) m.store (std::numeric_limits<float>::quiet_NaN());
    for (auto& m : meterTarget)   m.store (std::numeric_limits<float>::quiet_NaN());
    for (auto& m : midiHeldForGui) m.store (false);

    for (int ch = 0; ch < 2; ++ch)
    {
        mono[(size_t) ch] = std::make_unique<polytune::MonoTuner>();
        for (int q = 0; q < 2; ++q)
        {
            poly[(size_t) q][(size_t) ch] = std::make_unique<polytune::PolyTuner>();
            poly[(size_t) q][(size_t) ch]->setQuality (q);
        }
    }
    // live features
    for (int ch = 0; ch < 2; ++ch)
    {
        monoLive[(size_t) ch] = std::make_unique<polytune::MonoTuner>();
        monoLive[(size_t) ch]->setLatencyMs (polytune::MonoTuner::kLiveLatencyMs);
    }
    harmony = std::make_unique<polytune::HarmonyEngine>();
    for (auto& c : ccMap) c.store (-1);
    for (auto& h : pitchHist) h.store (0.0f);

    previewMono = std::make_unique<polytune::MonoTuner>();
    for (int q = 0; q < 2; ++q)
    {
        previewPoly[(size_t) q] = std::make_unique<polytune::PolyTuner>();
        previewPoly[(size_t) q]->setQuality (q);
    }
    // note editor backend
    noteHooks.autoCapture.store (true);
    audioFolder = polytune::notes::AudioSidecar::defaultFolder();
    exportFolder = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("PolyTune Exports");
    timelineInit();         // ==== timeline features (TimelineFeatures.cpp) ====
    multiInit();            // Phase 3 multi-track: LINK registry, chord table
    startTimerHz (30);
}

void PolyTuneProcessor::timerCallback()
{
    pollARA();              // ARA 2: shown clip, edits <-> clip, renders (does nothing unless bound to ARA)
    pollNoteEditorJobs();   // note editor backend: imports, saved-audio loading, auto-align
    pollTimelineFeatures(); // ==== timeline features: takes, clip follow, beat lock, from-store playback ====
    pollMultiTrack();       // Phase 3 multi-track: chord recording, LINK sync, batch
    handleAsyncControl();   // live features: MIDI learn / CC values / scene recalls
    pollCharacterPresets(); // ==== CHARACTER (F4): preset choice -> knobs ====
    std::lock_guard<std::mutex> lock (sessionMutex);
    noteHooks.overridesEnabled.store (getF (apvts, "useEdits") > 0.5f, std::memory_order_relaxed);
    noteHooks.pump();

    // Keep audio chunks allocated ahead of the playhead while capturing (CAPTURE or AUTO CAPTURE).
    if (noteHooks.capturing())
    {
        const double ph = playheadSeconds.load();
        audioStore.ensure (ph - 0.5, ph + 6.0);
    }
    audioStore.collect();

    // Learn Scale From MIDI: the notes being held become the custom scale.
    if (getF (apvts, "learnMidi") > 0.5f)
    {
        std::array<bool, 12> held {};
        bool any = false;
        for (int n = 0; n < 128; ++n)
            if (midiHeldForGui[(size_t) n].load (std::memory_order_relaxed)) { held[(size_t) (n % 12)] = true; any = true; }
        if (any)
        {
            for (int n = 0; n < 12; ++n)
                if (auto* prm = apvts.getParameter ("note" + juce::String (n)))
                    if ((prm->getValue() > 0.5f) != held[(size_t) n]) prm->setValueNotifyingHost (held[(size_t) n] ? 1.0f : 0.0f);
            if (auto* sc = apvts.getParameter ("scale"))
            {
                const float custom = sc->convertTo0to1 ((float) (scaleNames().size() - 1));
                if (std::abs (sc->getValue() - custom) > 1.0e-4f) sc->setValueNotifyingHost (custom);
            }
        }
    }
}

PolyTuneProcessor::~PolyTuneProcessor()
{
    stopTimer();
   #if JucePlugin_Enable_ARA
    if (araDC != nullptr) araDC->removeInstance (this);
    if (auto* r = getPlaybackRenderer<polytune::ara::PlaybackRenderer>()) r->engine.store (nullptr);
    araEngine.reset();
   #endif
    multiShutdown();                                     // Phase 3 multi-track: leave the LINK registry, stop the batch
    importJob.reset();                                   // stops the import thread
    audioLoadCancel.store (true);
    if (audioLoadThread.joinable()) audioLoadThread.join();
    if (alignThread.joinable()) alignThread.join();
    timelineShutdown();     // ==== timeline features ====
}

bool PolyTuneProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();
    if (in != out) return false;
    return out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo();
}

polytune::TunerEngine* PolyTuneProcessor::engineFor (int mode, int quality, int ch)
{
    if (mode == 0) return activeLive == 1 ? monoLive[(size_t) ch].get() : mono[(size_t) ch].get();
    return poly[(size_t) juce::jlimit (0, 1, quality)][(size_t) ch].get();
}

int PolyTuneProcessor::latencyFor (int mode, int quality) const
{
    if (mode == 0) return activeLive == 1 ? monoLive[0]->latencySamples() : mono[0]->latencySamples();
    return poly[(size_t) juce::jlimit (0, 1, quality)][0]->latencySamples();
}

void PolyTuneProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentRate = sampleRate;
    currentBlock = juce::jmax (1, samplesPerBlock);

    for (int ch = 0; ch < 2; ++ch)
    {
        mono[(size_t) ch]->prepare (sampleRate, currentBlock);
        for (int q = 0; q < 2; ++q)
            poly[(size_t) q][(size_t) ch]->prepare (sampleRate, currentBlock);
    }

    // live features
    for (auto& m : monoLive) m->prepare (sampleRate, currentBlock);
    harmony->prepare (sampleRate, currentBlock, juce::jmax (poly[1][0]->latencySamples(), poly[0][0]->latencySamples(), mono[0]->latencySamples()));
    harmonyBus.setSize (2, currentBlock);
    harmonyIn.assign ((size_t) currentBlock, 0.0f);
    harmonyRunning = false;
    activeLive = -1;
    leadGainSm.reset (sampleRate, 0.05);
    harmMixSm.reset (sampleRate, 0.05);
    leadGainSm.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (getF (apvts, "leadLevel"), -60.0f));
    harmMixSm.setCurrentAndTargetValue (getF (apvts, "harmMix") * 0.01f);

    previewMono->prepare (sampleRate, currentBlock);
    for (auto& e : previewPoly) e->prepare (sampleRate, currentBlock);
    // ==== CHARACTER (F4) ====
    leadCharacter.prepare (sampleRate, true);      // one breath noise for both channels: a centred lead stays centred
    stackCharacter.prepare (sampleRate, false);    // independent noise per side: the breath is as wide as the stack
    previewCharacter.prepare (sampleRate, true);
    // ==== end of CHARACTER ====
    previewBuf.setSize (1, currentBlock);
    {   // note editor: a new sample rate drops the stored audio; keep it by saving / reloading the sidecar
        const int oldRate = audioStore.sampleRate();
        if (oldRate > 0 && oldRate != (int) std::lround (sampleRate) && ! audioLoadBusy.load())
        {
            saveAudioIfChanged();
            std::lock_guard<std::mutex> pl (persistMutex);
            audioReloadWanted = audioId.isNotEmpty();
        }
    }
    audioStore.setSampleRate (sampleRate);
    alignBuf.assign ((size_t) (6.0 * sampleRate), 0.0f);   // auto-align: 6 s of live input
    alignFill = 0;
    if (alignState.load() == 2) alignState.store (1);   // the collected input is gone: collect again
    previewKind.store (0);
    previewPos.store (-1.0);
    timelinePrepare();      // ==== timeline features ====

    dryBuffer.setSize (2, currentBlock);
    dryDelay.prepare ({ sampleRate, (juce::uint32) currentBlock, 2 });
    dryDelay.setMaximumDelayInSamples (juce::jmax (latencyFor (1, 1), latencyFor (1, 0), latencyFor (0, 0)) + 16);

    guardGain = 1.0f;
    guardRelease = 1.0f - std::exp (-1.0f / (0.120f * (float) sampleRate));
    wetGain.reset (sampleRate, 0.05);
    outGain.reset (sampleRate, 0.05);
    wetGain.setCurrentAndTargetValue (getF (apvts, "mix") * 0.01f);
    outGain.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (getF (apvts, "output")));

    activeMode = -1;
    activeQuality = -1;
    midiHeld.fill (false);
    updateLatency ((int) getF (apvts, "mode"));
   #if JucePlugin_Enable_ARA
    // ARA 2: the playback renderer (and editor renderer) of this instance; no latency when bound
    prepareToPlayForARA (sampleRate, samplesPerBlock, getMainBusNumOutputChannels(), getProcessingPrecision());
    araPrepared.store (true);
    if (araEngine != nullptr) araEngine->setOutputRate (sampleRate);
    if (isBoundToARA()) setLatencySamples (0);
   #endif
}

void PolyTuneProcessor::releaseResources()
{
   #if JucePlugin_Enable_ARA
    releaseResourcesForARA();
   #endif
}

void PolyTuneProcessor::updateLatency (int mode)
{
    // ==== timeline features: A5 TRACKING. Tuned = the low-latency engines (mono: ultra-low latency,
    // poly: Low Latency quality), Dry = no processing and no latency ====
    const int track = trackingNow.load (std::memory_order_relaxed);
    const int quality = track == 1 ? 0 : (int) getF (apvts, "quality");
    const int live = mode == 0 && (getF (apvts, "liveMode") > 0.5f || track == 1) ? 1 : 0;
    if (mode == activeMode && live == activeLive && track == activeTrack && (mode == 0 || quality == activeQuality)) return;

    activeMode = mode;
    activeQuality = quality;
    activeLive = live;
    activeTrack = track;
    for (int ch = 0; ch < 2; ++ch) engineFor (mode, quality, ch)->reset();
    leadCharacter.reset();   // ==== CHARACTER (F4): its voicing hints belonged to the old engine ====

    const int lat = track == 2 ? 0 : latencyFor (mode, quality);
    harmony->setLeadLatency (lat);   // harmony bus lines up with the lead
    dryDelay.reset();
    dryDelay.setDelay ((float) lat);
    setLatencySamples (lat);
}

std::array<bool, 12> PolyTuneProcessor::currentMask() const
{
    std::array<bool, 12> mask {};
    const int key = (int) getF (apvts, "key");
    const int scaleIdx = juce::jlimit (0, (int) scales().size() - 1, (int) getF (apvts, "scale"));
    const auto& sc = scales()[(size_t) scaleIdx];

    if (sc.steps.empty()) // custom
    {
        for (int i = 0; i < 12; ++i)
            mask[(size_t) i] = getF (apvts, ("note" + juce::String (i)).toRawUTF8()) > 0.5f;
    }
    else
    {
        for (int s : sc.steps) mask[(size_t) ((key + s) % 12)] = true;
    }
    return mask;
}

// Phase 3 multi-track: the pitch classes of any key / scale (Custom = the custom notes).
std::array<bool, 12> PolyTuneProcessor::maskForKeyScale (int key, int scaleIdx) const
{
    std::array<bool, 12> mask {};
    scaleIdx = juce::jlimit (0, (int) scales().size() - 1, scaleIdx);
    const auto& sc = scales()[(size_t) scaleIdx];
    if (sc.steps.empty())
        for (int i = 0; i < 12; ++i) mask[(size_t) i] = getF (apvts, ("note" + juce::String (i)).toRawUTF8()) > 0.5f;
    else
        for (int s : sc.steps) mask[(size_t) ((((key + s) % 12) + 12) % 12)] = true;
    return mask;
}

std::array<bool, 12> PolyTuneProcessor::currentBypass() const
{
    std::array<bool, 12> b {};
    const auto mask = currentMask();
    for (int i = 0; i < 12; ++i)
        b[(size_t) i] = ! mask[(size_t) i] && getF (apvts, ("bypass" + juce::String (i)).toRawUTF8()) > 0.5f;
    return b;
}

void PolyTuneProcessor::buildParams (polytune::TunerParams& p)
{
    p.pitchClassMask = currentMask();
    p.pitchClassBypass = currentBypass();
    p.useMidiTargets = getF (apvts, "midiTargets") > 0.5f;
    p.midiAnyOctave = getF (apvts, "midiAnyOctave") > 0.5f;
    p.midiNotesHeld = midiHeld;
    p.retuneMs = getF (apvts, "retune");
    p.amount = getF (apvts, "amount") * 0.01f;
    p.humanize = getF (apvts, "humanize") * 0.01f;
    p.onsetGraceMs = p.humanize * kHumanizeGraceMs;
    p.toleranceCents = getF (apvts, "tolerance");
    p.flexTune = getF (apvts, "flexTune") * 0.01f;
    p.naturalVibratoDb = getF (apvts, "naturalVibrato");
    p.scaleDetuneCents = getF (apvts, "scaleDetune");
    p.transposeSemis = getF (apvts, "transpose");
    p.referenceA4 = getF (apvts, "a4");
    p.preserveFormants = getF (apvts, "formant") > 0.5f;
    // Throat Length: a longer throat lowers the formants (100% = natural).
    const float throat = getF (apvts, "throat") * 0.01f;
    p.formantShiftSemis = getF (apvts, "formantShift") - 12.0f * std::log2 (throat > 0.1f ? throat : 0.1f);

    const int it = juce::jlimit (0, (int) std::size (kInputTypes) - 1, (int) getF (apvts, "inputType"));
    if (kInputTypes[it].lo > 0.0f)
    {
        p.minFreqHz = kInputTypes[it].lo;
        p.maxFreqHz = kInputTypes[it].hi;
    }
    else
    {
        p.minFreqHz = getF (apvts, "lowHz");
        p.maxFreqHz = juce::jmax (p.minFreqHz * 2.0f, getF (apvts, "highHz"));
    }

    p.vibratoShape = (int) getF (apvts, "vibShape");
    p.vibratoRateHz = getF (apvts, "vibRate");
    p.vibratoDepthCents = getF (apvts, "vibDepth");
    p.vibratoDelayMs = getF (apvts, "vibDelay");
    p.vibratoOnsetMs = getF (apvts, "vibOnset");
    p.vibratoVariation = getF (apvts, "vibVariation") * 0.01f;
    p.vibratoAmpPercent = getF (apvts, "vibAmp");
    p.manualRetuneMs = getF (apvts, "noteRetune");
    p.sensitivity = getF (apvts, "sensitivity") * 0.01f;
    p.maxVoices = (int) getF (apvts, "voices");

    // live features
    p.breathProtect = getF (apvts, "breathProtect") > 0.5f;
    p.breathGainDb = getF (apvts, "breathLevel");
    p.deEss = getF (apvts, "deEss") * 0.01f;
    p.octaveGuard = getF (apvts, "octaveGuard") > 0.5f;
    p.stabilizerMs = getF (apvts, "stabilizer");
}

void PolyTuneProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    if (isARAActive()) { processBlockARA (buffer, midi); return; }   // ARA 2: the host's clips (ARAFeatures.cpp)
    const int numSamples = buffer.getNumSamples();
    const int numCh = juce::jmin (2, buffer.getNumChannels());

    for (const auto meta : midi)
    {
        const auto m = meta.getMessage();
        if (m.isNoteOn()) midiHeld[(size_t) m.getNoteNumber()] = true;
        else if (m.isNoteOff()) midiHeld[(size_t) m.getNoteNumber()] = false;
        else if (m.isAllNotesOff() || m.isAllSoundOff()) midiHeld.fill (false);
        if (m.isNoteOnOrOff() || m.isAllNotesOff() || m.isAllSoundOff()) multiMidiHeldChanged (meta.samplePosition);   // Phase 3: CHORD REC
        handleLiveMidi (m);   // MIDI learn / mapped CCs / program change -> scene
    }
    for (int i = 0; i < 128; ++i) midiHeldForGui[(size_t) i].store (midiHeld[(size_t) i], std::memory_order_relaxed);

    const int mode = (int) getF (apvts, "mode");
    timelineBlockStart();   // ==== timeline features: tracking state, beat positions ====
    updateLatency (mode);

    polytune::TunerParams params;
    buildParams (params);

    // Host timeline for the note editor: hooks are only active while the transport plays.
    bool playing = false, timeKnown = false;
    double blockTime = 0.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            playing = pos->getIsPlaying() || pos->getIsRecording();
            if (auto t = pos->getTimeInSeconds()) { blockTime = *t; timeKnown = true; }
            else if (auto s = pos->getTimeInSamples()) { blockTime = (double) *s / currentRate; timeKnown = true; }
            else playing = false;
        }
    transportPlaying.store (playing, std::memory_order_relaxed);
    if (auto* ph = getPlayHead())   // note editor: tempo for MIDI export
        if (auto pos = ph->getPosition())
            if (auto bpm = pos->getBpm()) if (*bpm > 1.0) { hostBpm.store (*bpm, std::memory_order_relaxed); hostBpmKnown.store (true, std::memory_order_relaxed); }
    // The DAW's position, also while stopped (so the editor's playhead can snap to where the
    // DAW's cursor was put).
    if (timeKnown) playheadSeconds.store (blockTime, std::memory_order_relaxed);
    params.blockStartTime = blockTime;
    multiAfterTimeline (params, playing, blockTime, numSamples);   // Phase 3: CHORD REC events, CHORD TARGETS
    if (playing)
    {
        noteHooks.onInputAudio (blockTime, buffer.getReadPointer (0), numSamples, currentRate); // waveform for the note editor
        writeCapturedAudio (blockTime, buffer.getReadPointer (0), numSamples);                 // audio for in-plugin playback
        collectAlignInput (blockTime, buffer.getReadPointer (0), numSamples);                  // IMPORT AUDIO auto-align
    }
    else if (wasPlaying)
        noteHooks.onInputAudio (blockTime, nullptr, 0, currentRate);                           // flush the last partial bin
    wasPlaying = playing;
    // ==== timeline features: clip-follow input, take recording, then the input is replaced where
    // timing edits / chosen takes play from the stored audio ====
    timelineInput (buffer, numCh, numSamples, playing, blockTime);
    const int trackState = trackingNow.load (std::memory_order_relaxed);
    // ==== end of timeline features ====

    wetGain.setTargetValue (getF (apvts, "mix") * 0.01f);
    outGain.setTargetValue (juce::Decibels::decibelsToGain (getF (apvts, "output")));

    // Keep a delayed dry copy for the mix knob, aligned with the engine latency.
    if (dryBuffer.getNumSamples() < numSamples) dryBuffer.setSize (2, numSamples, false, false, true);
    for (int ch = 0; ch < numCh; ++ch)
    {
        auto* src = buffer.getReadPointer (ch);
        auto* dst = dryBuffer.getWritePointer (ch);
        for (int i = 0; i < numSamples; ++i)
        {
            dryDelay.pushSample (ch, src[i]);
            dst[i] = dryDelay.popSample (ch);
        }
    }

    processHarmony (buffer, numSamples, mode);   // harmonies / doubles from the dry input

    // ==== timeline features: A5 TRACKING "Dry" = the input passes untouched (no latency); channel 0
    // is still analysed so the new performance is captured ====
    if (trackState == 2)
    {
        if (playing && noteHooks.capturing())
        {
            float* scratch = dryBuffer.getWritePointer (0);
            std::copy (buffer.getReadPointer (0), buffer.getReadPointer (0) + numSamples, scratch);
            params.hooks = &trackCaptureHooks;
            engineFor (mode, activeQuality, 0)->process (scratch, numSamples, params);
        }
        meterCount.store (0, std::memory_order_release);
        return;
    }
    // ==== end of timeline features ====

    for (int ch = 0; ch < numCh; ++ch)
    {
        // Only channel 0 captures; other channels just read the overrides.
        params.hooks = playing ? (ch == 0 ? static_cast<polytune::PitchHooks*> (&noteHooks)
                                          : &noteHooks.overrideOnly())
                               : nullptr;
        // ==== timeline features: a new performance (TRACKING, or a NEW TAKE being recorded) gets no
        // note edits of an earlier take ====
        if (playing && trackState == 1) params.hooks = ch == 0 ? static_cast<polytune::PitchHooks*> (&trackCaptureHooks) : &trackNoHooks;
        else if (playing && takeArmed.load (std::memory_order_relaxed)) params.hooks = &trackNoHooks;
        else if (playing && ch == 0 && storePlayback.active()) params.hooks = &planFilterHooks;
        // ==== end of timeline features ====
        engineFor (mode, activeQuality, ch)->process (buffer.getWritePointer (ch), numSamples, params);
    }

    // In-plugin playback (note audition / editor playhead) while the DAW is stopped.
    previewActiveThisBlock = false;
    if (playing) { if (previewKind.load (std::memory_order_relaxed) != 0) { previewKind.store (0); previewPos.store (-1.0); } }
    else if (previewKind.load (std::memory_order_acquire) != 0) renderPreview (mode, params, numSamples);
    const float* prev = previewActiveThisBlock ? previewBuf.getReadPointer (0) : nullptr;

    // ==== CHARACTER (F4): the lead's character, on the lead (tuned / dry mix) before Lead Level ====
    const bool chrLead = ! characterBypassForTest.load (std::memory_order_relaxed)
                      && applyLeadCharacter (buffer, numCh, numSamples, mode, params);
    // ==== end of CHARACTER ====

    const bool guard = getF (apvts, "clipGuard") > 0.5f;
    leadGainSm.setTargetValue (juce::Decibels::decibelsToGain (getF (apvts, "leadLevel"), -60.0f));
    harmMixSm.setTargetValue (getF (apvts, "harmMix") * 0.01f);
    const float* hb[2] { harmonyBus.getReadPointer (0), harmonyBus.getReadPointer (1) };
    for (int i = 0; i < numSamples; ++i)
    {
        const float w = wetGain.getNextValue();
        const float g = outGain.getNextValue();
        const float lead = leadGainSm.getNextValue();
        const float hm = harmonyRunning ? harmMixSm.getNextValue() : (harmMixSm.skip (1), 0.0f);
        float peak = 0.0f;
        for (int ch = 0; ch < numCh; ++ch)
        {
            auto* d = buffer.getWritePointer (ch);
            const float h = hm == 0.0f ? 0.0f : hm * (numCh == 1 ? 0.5f * (hb[0][i] + hb[1][i]) : hb[ch][i]);
            if (chrLead)   // ==== CHARACTER (F4): the tuned / dry mix was made (and shaped) above ====
                d[i] = (d[i] * lead + h + (prev != nullptr ? prev[i] : 0.0f)) * g;
            else
                d[i] = ((w * d[i] + (1.0f - w) * dryBuffer.getReadPointer (ch)[i]) * lead + h + (prev != nullptr ? prev[i] : 0.0f)) * g;
            const float a = std::abs (d[i]);
            if (a > peak) peak = a;
        }
        if (guard)
        {
            // Clip Guard: a peak limiter that only acts above -0.3 dBFS (linked across channels,
            // instant attack, 120 ms release), so nothing ever leaves the plugin clipped.
            const float want = peak > kGuardCeiling ? kGuardCeiling / peak : 1.0f;
            guardGain = want < guardGain ? want : guardGain + (1.0f - guardGain) * guardRelease;
            if (guardGain < 1.0f)
                for (int ch = 0; ch < numCh; ++ch) buffer.getWritePointer (ch)[i] *= guardGain;
        }
    }
    if (! guard) guardGain = 1.0f;

    // Meter data from channel 0.
    float det[kMaxMeter], tgt[kMaxMeter];
    const int n = juce::jlimit (0, kMaxMeter, engineFor (mode, activeQuality, 0)->getDetected (det, tgt, kMaxMeter));
    for (int i = 0; i < n; ++i)
    {
        meterDetected[(size_t) i].store (det[i], std::memory_order_relaxed);
        meterTarget[(size_t) i].store (tgt[i], std::memory_order_relaxed);
    }
    meterCount.store (n, std::memory_order_release);

    // live features: pitch heatmap / key detection histogram, breath classification for the GUI
    if (pitchHistResetReq.exchange (false, std::memory_order_acq_rel))
        for (auto& h : pitchHist) h.store (0.0f, std::memory_order_relaxed);
    {
        const float sec = (float) (numSamples / currentRate);
        for (int i = 0; i < n; ++i)
        {
            const int pc = polytune::KeyDetector::pitchClass (det[i]);
            if (pc >= 0) pitchHist[(size_t) pc].store (pitchHist[(size_t) pc].load (std::memory_order_relaxed) + sec, std::memory_order_relaxed);
        }
    }
    noiseClassForGui.store (engineFor (mode, activeQuality, 0)->noiseClass(), std::memory_order_relaxed);
}

//==============================================================================
// Live features: harmonies, MIDI learn, scenes, key detection
//==============================================================================
juce::StringArray PolyTuneProcessor::harmonyIntervalNames()
{
    juce::StringArray n;
    for (const auto& iv : polytune::HarmonyEngine::intervals()) n.add (iv.name);
    return n;
}

void PolyTuneProcessor::processHarmony (const juce::AudioBuffer<float>& input, int numSamples, int mode)
{
    (void) mode;
    polytune::HarmonyParams hp;
    hp.source = (int) getF (apvts, "harmSource");
    static const char* const ivId[4] { "h1Interval", "h2Interval", "h3Interval", "h4Interval" };
    static const char* const lvId[4] { "h1Level", "h2Level", "h3Level", "h4Level" };
    static const char* const pnId[4] { "h1Pan", "h2Pan", "h3Pan", "h4Pan" };
    for (int v = 0; v < 4; ++v)   // (no string building on the audio thread)
    {
        hp.interval[(size_t) v] = (int) getF (apvts, ivId[v]);
        hp.levelDb[(size_t) v] = getF (apvts, lvId[v]);
        hp.pan[(size_t) v] = getF (apvts, pnId[v]) * 0.01f;
    }
    hp.doubles = (int) getF (apvts, "dblCount");
    hp.doubleSpread = getF (apvts, "dblSpread") * 0.01f;
    hp.doubleTightness = getF (apvts, "dblTight") * 0.01f;
    hp.doubleLevelDb = getF (apvts, "dblLevel");
    hp.humanize = getF (apvts, "stackHumanize") * 0.01f;
    hp.scaleMask = currentMask();
    hp.midiHeld = midiHeld;
    hp.referenceA4 = getF (apvts, "a4");
    hp.sensitivity = getF (apvts, "sensitivity") * 0.01f;
    // ==== CHARACTER (F4): Stack Gender / Grit act per voice inside the harmony engine ====
    const bool chrOn = ! characterBypassForTest.load (std::memory_order_relaxed);
    const polytune::CharacterSettings stk = chrOn ? characterSettings (true) : polytune::CharacterSettings {};
    hp.formantShiftSemis = stk.genderSemis();
    hp.grit = polytune::CharacterSettings::clampf (stk.grit, 0.0f, 100.0f) * 0.01f;
    // ==== end of CHARACTER ====

    const bool want = hp.anyVoice() && getF (apvts, "harmMix") > 0.0f;
    if (! want || harmonyBus.getNumSamples() < numSamples || (int) harmonyIn.size() < numSamples)
    {
        harmonyRunning = false;
        harmonyBus.clear();
        return;
    }
    if (! harmonyRunning) { harmony->reset(); stackCharacter.reset(); harmonyRunning = true; }
    const int numCh = juce::jmin (2, input.getNumChannels());
    for (int i = 0; i < numSamples; ++i)
    {
        float x = 0.0f;
        for (int ch = 0; ch < numCh; ++ch) x += input.getReadPointer (ch)[i];
        harmonyIn[(size_t) i] = numCh > 0 ? x / (float) numCh : 0.0f;
    }
    harmony->process (harmonyIn.data(), harmonyBus.getWritePointer (0), harmonyBus.getWritePointer (1), numSamples, hp);

    // ==== CHARACTER (F4): the stack's Brightness, Breathiness, Nasal and Width on the harmony bus
    // (Gender and Grit were applied per voice above), gated by the lead's voicing as the engine saw it ====
    if (chrOn)
    {
        polytune::CharacterSettings bus = stk;
        bus.gender = 0.0f; bus.grit = 0.0f;
        polytune::VoiceCharacter::Hint hint;
        hint.voiced = harmony->leadVoiced();
        float* ch[2] { harmonyBus.getWritePointer (0), harmonyBus.getWritePointer (1) };
        stackCharacter.process (ch, 2, numSamples, bus, hint, harmony->voicingDelay());
    }
    // ==== end of CHARACTER ====
}

float PolyTuneProcessor::harmonyVoicePitch (int voice) const { return harmony->voicePitch (voice); }

//==============================================================================
// ==== CHARACTER (F4): voice character for the lead and the stack ====
//==============================================================================
namespace
{
    // [0] = preset choice, then Gender, Brightness, Breathiness, Grit, Nasal, Width (stack only)
    const char* const kChrIds[2][7] { { "chrPreset", "chrGender", "chrBright", "chrBreath", "chrGrit", "chrNasal", nullptr },
                                      { "stkPreset", "stkGender", "stkBright", "stkBreath", "stkGrit", "stkNasal", "stkWidth" } };
}

juce::StringArray PolyTuneProcessor::characterPresetNames()
{
    juce::StringArray n;
    for (const auto& pr : polytune::characterPresets()) n.add (pr.name);
    return n;
}

polytune::CharacterSettings PolyTuneProcessor::characterSettings (bool stack) const
{
    const auto& ids = kChrIds[stack ? 1 : 0];
    polytune::CharacterSettings c;
    c.gender     = getF (apvts, ids[1]);
    c.brightness = getF (apvts, ids[2]);
    c.breath     = getF (apvts, ids[3]);
    c.grit       = getF (apvts, ids[4]);
    c.nasal      = getF (apvts, ids[5]);
    c.width      = stack ? getF (apvts, ids[6]) : 100.0f;
    return c;
}

// Lead: the tuned / dry mix (Mix knob) is made here, shaped by the character, and the mixing loop
// then skips its own tuned / dry step (returns true). Neutral and settled: nothing is touched, the
// mixing loop runs exactly as without CHARACTER (returns false).
bool PolyTuneProcessor::applyLeadCharacter (juce::AudioBuffer<float>& buffer, int numCh, int numSamples, int mode,
                                            const polytune::TunerParams& params)
{
    const auto cs = characterSettings (false);
    auto* eng = engineFor (mode, activeQuality, 0);
    const auto hint = polytune::characterHint (*eng, params.transposeSemis, params.referenceA4);
    const int delay = polytune::characterHintDelay (latencyFor (mode, activeQuality), mode == 0, currentRate);
    float* ch[2] { buffer.getWritePointer (0), numCh > 1 ? buffer.getWritePointer (1) : nullptr };
    if (cs.neutral() && leadCharacter.isIdle())
    {
        leadCharacter.process (ch, numCh, numSamples, cs, hint, delay);   // bit-exact no-op; keeps its voicing timeline
        return false;
    }
    auto w = wetGain;   // the same Mix ramp the mixing loop will step through
    for (int i = 0; i < numSamples; ++i)
    {
        const float wi = w.getNextValue();
        for (int c = 0; c < numCh; ++c)
            ch[c][i] = wi * ch[c][i] + (1.0f - wi) * dryBuffer.getReadPointer (c)[i];
    }
    leadCharacter.process (ch, numCh, numSamples, cs, hint, delay);
    return true;
}

void PolyTuneProcessor::pollCharacterPresets()
{
    const auto& table = polytune::characterPresets();
    for (int s = 0; s < 2; ++s)
    {
        auto& applied = s == 0 ? chrPresetApplied : stkPresetApplied;
        const int idx = (int) getF (apvts, kChrIds[s][0]);
        if (idx == applied.load (std::memory_order_relaxed)) continue;
        applied.store (idx, std::memory_order_relaxed);
        if (idx < 0 || idx >= (int) table.size()) continue;
        const auto& pr = table[(size_t) idx];
        const float vals[6] { pr.gender, pr.brightness, pr.breath, pr.grit, pr.nasal, pr.width };
        for (int k = 1; k < 7; ++k)
        {
            if (kChrIds[s][k] == nullptr) continue;
            if (auto* prm = apvts.getParameter (kChrIds[s][k]))
            {
                const float v = prm->convertTo0to1 (vals[k - 1]);
                if (std::abs (prm->getValue() - v) < 1.0e-7f) continue;
                prm->beginChangeGesture();
                prm->setValueNotifyingHost (v);
                prm->endChangeGesture();
            }
        }
    }
}

void PolyTuneProcessor::syncCharacterPresets()
{
    chrPresetApplied.store ((int) getF (apvts, kChrIds[0][0]), std::memory_order_relaxed);
    stkPresetApplied.store ((int) getF (apvts, kChrIds[1][0]), std::memory_order_relaxed);
}
// ==== end of CHARACTER ====

void PolyTuneProcessor::handleLiveMidi (const juce::MidiMessage& m)
{
    if (m.isController())
    {
        const int cc = m.getControllerNumber();
        if (cc < 0 || cc >= 120) return;   // 120..127 are channel mode messages
        const int learn = learnParam.load (std::memory_order_acquire);
        if (learn >= 0)
        {
            for (auto& c : ccMap) if (c.load (std::memory_order_relaxed) == learn) c.store (-1, std::memory_order_relaxed);
            ccMap[(size_t) cc].store (learn, std::memory_order_release);
            learnParam.store (-1, std::memory_order_release);
            ccMapDirty.store (true, std::memory_order_release);
        }
        const int prm = ccMap[(size_t) cc].load (std::memory_order_acquire);
        if (prm < 0) return;
        const uint32_t w = ccFifoWrite.load (std::memory_order_relaxed), r = ccFifoRead.load (std::memory_order_acquire);
        if (w - r >= (uint32_t) ccFifo.size()) return;   // full: drop (the next CC value will follow)
        ccFifo[(size_t) (w % (uint32_t) ccFifo.size())] = { prm, (float) m.getControllerValue() / 127.0f };
        ccFifoWrite.store (w + 1, std::memory_order_release);
    }
    else if (m.isProgramChange())
    {
        const int pn = m.getProgramChangeNumber();
        if (pn >= 0 && pn < kNumScenes) pendingScene.store (pn, std::memory_order_release);
    }
}

void PolyTuneProcessor::handleAsyncControl()
{
    // a new state (project load) brings its own MIDI map
    if (apvts.state.getChildWithName ("LIVE_MIDI") != midiMapTreeSeen) loadMidiMapFromState();
    if (ccMapDirty.exchange (false, std::memory_order_acq_rel)) storeMidiMapToState();

    const auto& params = getParameters();
    uint32_t r = ccFifoRead.load (std::memory_order_relaxed);
    const uint32_t w = ccFifoWrite.load (std::memory_order_acquire);
    while (r != w)
    {
        const CCEvent e = ccFifo[(size_t) (r % (uint32_t) ccFifo.size())];
        ++r;
        if (e.param >= 0 && e.param < params.size())
            if (auto* prm = params[e.param])
            {
                prm->beginChangeGesture();
                prm->setValueNotifyingHost (e.value);
                prm->endChangeGesture();
            }
    }
    ccFifoRead.store (r, std::memory_order_release);

    const int sc = pendingScene.exchange (-1, std::memory_order_acq_rel);
    if (sc >= 0) recallScene (sc);
}

static juce::String paramIdOf (juce::AudioProcessorParameter* p)
{
    if (auto* wp = dynamic_cast<juce::AudioProcessorParameterWithID*> (p)) return wp->paramID;
    return {};
}

void PolyTuneProcessor::loadMidiMapFromState()
{
    for (auto& c : ccMap) c.store (-1, std::memory_order_relaxed);
    auto t = apvts.state.getChildWithName ("LIVE_MIDI");
    midiMapTreeSeen = t;
    if (! t.isValid()) return;
    const auto& params = getParameters();
    for (const auto& m : t)
    {
        const int cc = m.getProperty ("cc", -1);
        const juce::String id = m.getProperty ("param").toString();
        if (cc < 0 || cc >= 128) continue;
        for (int i = 0; i < params.size(); ++i)
            if (paramIdOf (params[i]) == id) { ccMap[(size_t) cc].store (i, std::memory_order_release); break; }
    }
}

void PolyTuneProcessor::storeMidiMapToState()
{
    auto t = apvts.state.getChildWithName ("LIVE_MIDI");
    if (! t.isValid()) { t = juce::ValueTree ("LIVE_MIDI"); apvts.state.appendChild (t, nullptr); }
    t.removeAllChildren (nullptr);
    const auto& params = getParameters();
    for (int cc = 0; cc < 128; ++cc)
    {
        const int i = ccMap[(size_t) cc].load (std::memory_order_acquire);
        if (i < 0 || i >= params.size()) continue;
        juce::ValueTree m ("MAP");
        m.setProperty ("cc", cc, nullptr);
        m.setProperty ("param", paramIdOf (params[i]), nullptr);
        t.appendChild (m, nullptr);
    }
    midiMapTreeSeen = t;
}

void PolyTuneProcessor::startMidiLearn (int paramIndex)
{
    learnParam.store (paramIndex >= 0 && paramIndex < getParameters().size() ? paramIndex : -1, std::memory_order_release);
}

void PolyTuneProcessor::cancelMidiLearn() { learnParam.store (-1, std::memory_order_release); }

void PolyTuneProcessor::clearMidiLearn (int paramIndex)
{
    for (auto& c : ccMap) if (c.load (std::memory_order_relaxed) == paramIndex) c.store (-1, std::memory_order_release);
    if (learnParam.load() == paramIndex) learnParam.store (-1);
    storeMidiMapToState();
}

int PolyTuneProcessor::ccForParam (int paramIndex) const noexcept
{
    for (int cc = 0; cc < 128; ++cc) if (ccMap[(size_t) cc].load (std::memory_order_relaxed) == paramIndex) return cc;
    return -1;
}

void PolyTuneProcessor::saveScene (int index)
{
    if (index < 0 || index >= kNumScenes) return;
    auto scenes = apvts.state.getChildWithName ("LIVE_SCENES");
    if (! scenes.isValid()) { scenes = juce::ValueTree ("LIVE_SCENES"); apvts.state.appendChild (scenes, nullptr); }
    for (int i = scenes.getNumChildren(); --i >= 0;)
        if ((int) scenes.getChild (i).getProperty ("index", -1) == index) scenes.removeChild (i, nullptr);
    juce::ValueTree sc ("SCENE");
    sc.setProperty ("index", index, nullptr);
    for (auto* prm : getParameters())
    {
        const auto id = paramIdOf (prm);
        if (id.isNotEmpty()) sc.setProperty (id, prm->getValue(), nullptr);
    }
    scenes.appendChild (sc, nullptr);
}

bool PolyTuneProcessor::hasScene (int index) const
{
    const auto scenes = apvts.state.getChildWithName ("LIVE_SCENES");
    for (const auto& sc : scenes) if ((int) sc.getProperty ("index", -1) == index) return true;
    return false;
}

void PolyTuneProcessor::recallScene (int index)
{
    const auto scenes = apvts.state.getChildWithName ("LIVE_SCENES");
    for (const auto& sc : scenes)
    {
        if ((int) sc.getProperty ("index", -1) != index) continue;
        for (auto* prm : getParameters())
        {
            const auto id = paramIdOf (prm);
            if (id.isEmpty() || ! sc.hasProperty (id)) continue;
            const float v = (float) sc.getProperty (id);
            if (std::abs (prm->getValue() - v) < 1.0e-7f) continue;
            prm->beginChangeGesture();
            prm->setValueNotifyingHost (v);
            prm->endChangeGesture();
        }
        syncCharacterPresets();   // ==== CHARACTER (F4): the scene's knob values win over its preset choice ====
        return;
    }
}

polytune::KeyResult PolyTuneProcessor::detectKey() const
{
    std::array<double, 12> h {};
    for (int i = 0; i < 12; ++i) h[(size_t) i] = pitchHist[(size_t) i].load (std::memory_order_relaxed);
    return polytune::KeyDetector::detect (h);
}

void PolyTuneProcessor::applyKey (const polytune::KeyResult& r)
{
    if (! r.valid) return;
    auto set = [this] (const char* id, float plain)
    {
        if (auto* prm = apvts.getParameter (id))
        {
            prm->beginChangeGesture();
            prm->setValueNotifyingHost (prm->convertTo0to1 (plain));
            prm->endChangeGesture();
        }
    };
    set ("key", (float) r.key);
    set ("scale", r.minor ? 2.0f : 1.0f);   // scales(): 1 = Major, 2 = Minor
}

polytune::TunerEngine* PolyTuneProcessor::previewEngineFor (int mode, int quality)
{
    if (mode == 0) return previewMono.get();
    return previewPoly[(size_t) juce::jlimit (0, 1, quality)].get();
}

void PolyTuneProcessor::startPreview (double from, double to, bool loop)
{
    previewFrom.store (from);
    previewTo.store (to > from ? to : from + 0.05);
    previewKind.store (loop ? 1 : 2, std::memory_order_release);
    previewSeq.fetch_add (1, std::memory_order_acq_rel);
}

void PolyTuneProcessor::stopPreview()
{
    previewKind.store (0);
    previewPos.store (-1.0);
}

void PolyTuneProcessor::renderPreview (int mode, const polytune::TunerParams& params, int n)
{
    auto* eng = previewEngineFor (mode, activeQuality);
    if (previewBuf.getNumSamples() < n) return;                // host broke its block size promise
    const double latSec = eng->latencySamples() / currentRate;
    const double from = previewFrom.load(), to = previewTo.load();
    const int kind = previewKind.load();

    const uint32_t seq = previewSeq.load (std::memory_order_acquire);
    if (seq != previewSeen)
    {
        previewSeen = seq;
        eng->reset();
        previewCharacter.reset();   // ==== CHARACTER (F4) ====
        previewRead = from - kPreviewPreRoll;   // a little lead-in so pitch detection has settled when `from` is heard
        previewFadeIn = 0;
    }

    float* pb = previewBuf.getWritePointer (0);
    storePlayback.read (audioStore, previewRead, pb, n);   // timeline features: timing edits / chosen takes

    polytune::TunerParams pp = params;
    pp.hooks = &noteHooks.overrideOnly();       // apply the note edits, never capture
    pp.blockStartTime = previewRead;
    multiChordTargetsAt (pp, previewRead, params.pitchClassMask, params.pitchClassBypass);   // Phase 3: CHORD TARGETS
    eng->process (pb, n, pp);
    // ==== CHARACTER (F4): the note audition sounds like the lead ====
    if (! characterBypassForTest.load (std::memory_order_relaxed))
    {
        float* chs[1] { pb };
        previewCharacter.process (chs, 1, n, characterSettings (false),
                                  polytune::characterHint (*eng, pp.transposeSemis, pp.referenceA4),
                                  polytune::characterHintDelay (eng->latencySamples(), mode == 0, currentRate));
    }
    // ==== end of CHARACTER ====

    // Output time of this block = input time - latency.
    const double heard = previewRead - latSec;
    const double blockSec = n / currentRate;
    const int fadeLen = juce::jmax (1, (int) (0.006 * currentRate));

    // Fade in after a (re)start, and out on the block that reaches the end / loop point.
    for (int i = 0; i < n; ++i)
    {
        float g = previewFadeIn < fadeLen ? (float) previewFadeIn / (float) fadeLen : 1.0f;
        ++previewFadeIn;
        const double t = heard + i / currentRate;
        if (t < from) g = 0.0f;                                   // engine still filling
        const double toEnd = to - t;
        if (toEnd < 0.0) g = 0.0f;
        else if (toEnd < 0.006) g *= (float) (toEnd / 0.006);
        pb[i] *= g;
    }

    previewPos.store (heard < from ? from : heard, std::memory_order_relaxed);
    previewActiveThisBlock = true;
    previewRead += blockSec;

    if (heard + blockSec >= to)
    {
        if (kind == 1) { previewRead = from - kPreviewPreRoll; previewFadeIn = 0; eng->reset(); previewCharacter.reset(); }   // loop the note
        else { previewKind.store (0); previewPos.store (-1.0); }
    }
}

juce::AudioProcessorEditor* PolyTuneProcessor::createEditor()
{
    return new PolyTuneEditor (*this);
}

void PolyTuneProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    if (isARAActive())
    {   // ARA 2: the notes, edits and audio of the clips are in the host's ARA archive, not here
        multiSaveState (state);
        if (auto xml = state.createXml())
            copyXmlToBinary (*xml, destData);
        return;
    }
    std::string blob;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        blob = noteHooks.session().serialize();
    }
    juce::MemoryBlock mb (blob.data(), blob.size());
    state.setProperty ("noteSession", mb.toBase64Encoding(), nullptr);
    // note editor: AUTO CAPTURE and the saved audio (written now if it changed)
    state.setProperty ("autoCapture", noteHooks.autoCapture.load(), nullptr);
    saveTimelineState (state);   // ==== timeline features: takes, beat lock, options ====
    saveAudioIfChanged();
    {
        std::lock_guard<std::mutex> pl (persistMutex);
        state.setProperty ("audioId", audioId, nullptr);
        audioIdHandedOut = true;
    }
    multiSaveState (state);   // Phase 3 multi-track: guide, chord track, LINK settings
    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void PolyTuneProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
        {
            auto state = juce::ValueTree::fromXml (*xml);
            if (isARAActive())
            {   // ARA 2: only the settings (the clips' notes and edits come from the ARA archive)
                for (const char* id : { "noteSession", "autoCapture", "audioId" }) state.removeProperty (id, nullptr);
                loadTimelineState (state);   // (removes its properties; takes are not used with ARA)
                multiLoadState (state);
                apvts.replaceState (state);
                return;
            }
            const auto encoded = state.getProperty ("noteSession").toString();
            state.removeProperty ("noteSession", nullptr);
            // note editor: AUTO CAPTURE and the saved audio (loaded in the background)
            noteHooks.autoCapture.store ((bool) state.getProperty ("autoCapture", true));
            const juce::String savedId = state.getProperty ("audioId").toString();
            state.removeProperty ("autoCapture", nullptr);
            state.removeProperty ("audioId", nullptr);
            loadTimelineState (state);   // ==== timeline features: takes, beat lock, options ====
            if (savedId.isNotEmpty()) startAudioLoad (savedId);
            multiLoadState (state);   // Phase 3 multi-track (removes its properties)
            apvts.replaceState (state);
            syncCharacterPresets();   // ==== CHARACTER (F4): keep the restored knob values ====

            juce::MemoryBlock mb;
            if (encoded.isNotEmpty() && mb.fromBase64Encoding (encoded))
            {
                std::lock_guard<std::mutex> lock (sessionMutex);
                noteHooks.session().deserialize (std::string ((const char*) mb.getData(), mb.getSize()));
            }
        }
}

// =====================================================================================
//  Note editor backend: AUTO CAPTURE audio, saved audio (FLAC sidecar), IMPORT AUDIO with
//  auto-align, offline render and exports.
// =====================================================================================
void PolyTuneProcessor::writeCapturedAudio (double blockTime, const float* data, int n) noexcept
{
    if (! noteHooks.capturing() || data == nullptr || n <= 0) return;
    if (noteHooks.captureArmed.load (std::memory_order_relaxed)) { audioStore.write (blockTime, data, n); return; }
    // AUTO CAPTURE: only time that is not covered yet, and never pure digital silence
    float peak = 0.0f;
    for (int i = 0; i < n; ++i) { const float a = std::abs (data[i]); if (a > peak) peak = a; }
    if (peak < 1.0e-5f) return;
    const int cell = (int) (0.01 * currentRate) > 0 ? (int) (0.01 * currentRate) : 1;
    int i = 0;
    while (i < n)
    {
        const bool blocked = noteHooks.audioBlockedAt (blockTime + (double) i / currentRate);
        int j = i + cell < n ? i + cell : n;
        while (j < n && noteHooks.audioBlockedAt (blockTime + (double) j / currentRate) == blocked)
            j = j + cell < n ? j + cell : n;
        if (! blocked) audioStore.write (blockTime + (double) i / currentRate, data + i, j - i);
        i = j;
    }
}

void PolyTuneProcessor::collectAlignInput (double blockTime, const float* data, int n) noexcept
{
    if (alignState.load (std::memory_order_acquire) != 1 || data == nullptr || n <= 0) return;
    const int cap = (int) alignBuf.size();
    if (cap <= 0) return;
    if (blockTime < alignLo || blockTime > alignHi) { alignFill = 0; return; }
    if (alignFill > 0 && std::abs (blockTime - alignExpect) > 0.002) alignFill = 0;   // the DAW jumped: start over
    if (alignFill == 0)
    {
        float peak = 0.0f;
        for (int i = 0; i < n; ++i) { const float a = std::abs (data[i]); if (a > peak) peak = a; }
        if (peak < 1.0e-3f) return;   // start the snippet on signal
        alignLiveT0 = blockTime;
    }
    const int m = n < cap - alignFill ? n : cap - alignFill;
    for (int i = 0; i < m; ++i) alignBuf[(size_t) (alignFill + i)] = data[i];
    alignFill += m;
    alignExpect = blockTime + (double) n / currentRate;
    if (alignFill >= cap) alignState.store (2, std::memory_order_release);
}

juce::String PolyTuneProcessor::savedAudioId() const
{
    std::lock_guard<std::mutex> pl (const_cast<std::mutex&> (persistMutex));
    return audioId;
}

juce::String PolyTuneProcessor::noteJobStatus() const
{
    std::lock_guard<std::mutex> l (statusMutex);
    return jobStatus;
}

void PolyTuneProcessor::saveAudioIfChanged()
{
    if (audioLoadBusy.load()) return;   // the saved audio is still being loaded: keep its id
    const uint64_t w = audioStore.writeCount();
    // ==== timeline features: the takes' audio is saved with the store (sidecar version 2) ====
    uint64_t takesRev = 0, savedTakesRev = 0;
    bool sameWrites = false;
    std::vector<polytune::notes::AudioSidecar::TakeAudio> takeAudio;
    {
        { std::lock_guard<std::mutex> pl (persistMutex); sameWrites = w == audioSavedWrites; savedTakesRev = audioSavedTakesRev; }
        std::lock_guard<std::mutex> lock (sessionMutex);   // never held together with persistMutex
        takesRev = takeBank.revision();
        if (! (sameWrites && takesRev == savedTakesRev)) takeAudio = takeAudioForSave();
    }
    // ==== end of timeline features ====
    std::lock_guard<std::mutex> pl (persistMutex);
    if (w == audioSavedWrites && takesRev == audioSavedTakesRev) return;
    juce::String newId;
    if (! audioStore.writtenSeconds().empty())
    {
        newId = juce::Uuid().toString();
        if (! polytune::notes::AudioSidecar::save (audioStore, audioFolder, newId, takeAudio.empty() ? nullptr : &takeAudio))
        {
            setJobStatus ("Could not save the captured audio to " + audioFolder.getFullPathName());
            return;
        }
    }
    // the previous file goes only if nobody else can know about it (never handed to the host)
    if (audioIdOwned && ! audioIdHandedOut && audioId.isNotEmpty() && audioId != newId)
        polytune::notes::AudioSidecar::remove (audioFolder, audioId);
    audioId = newId;
    audioIdOwned = newId.isNotEmpty();
    audioIdHandedOut = false;
    audioSavedWrites = w;
    audioSavedTakesRev = takesRev;   // timeline features
}

void PolyTuneProcessor::startAudioLoad (const juce::String& id)
{
    audioLoadCancel.store (true);
    if (audioLoadThread.joinable()) audioLoadThread.join();
    audioLoadCancel.store (false);
    audioLoadDone.store (false);
    audioLoaded.reset();
    {
        std::lock_guard<std::mutex> pl (persistMutex);
        audioId = id;                 // a save before the load finishes keeps referring to this file
        audioIdOwned = false;
        audioIdHandedOut = true;
        audioReloadWanted = false;
        audioLoadId = id;
    }
    audioLoadBusy.store (true);
    const juce::File folder = audioFolder;
    audioLoadThread = std::thread ([this, folder, id]
    {
        auto l = std::make_unique<polytune::notes::AudioSidecar::Loaded>();
        if (polytune::notes::AudioSidecar::load (folder, id, *l, &audioLoadCancel)) audioLoaded = std::move (l);
        audioLoadDone.store (true, std::memory_order_release);
    });
}

bool PolyTuneProcessor::startImport (const juce::File& file, double placeAt, bool autoAlign, juce::String& error)
{
    if (isARAActive()) { error = "With ARA the notes come from the clip itself (no import needed)"; return false; }
    if (importJob != nullptr) { error = "An import is already running"; return false; }
    if (! file.existsAsFile()) { error = "File not found"; return false; }
    if (! (placeAt >= 0.0)) placeAt = 0.0;
    polytune::notes::ImportJob::Settings st;
    st.file = file;
    st.placeAt = placeAt;
    st.mode = (int) getF (apvts, "mode");
    st.quality = (int) getF (apvts, "quality");
    buildParams (st.params);
    st.params.hooks = nullptr;
    st.storeRate = audioStore.sampleRate();
    importAutoAlign = autoAlign;
    importJob = std::make_unique<polytune::notes::ImportJob> (std::move (st));
    importJob->startThread();
    setJobStatus ("Analysing " + file.getFileName() + " ...");
    return true;
}

float PolyTuneProcessor::importProgress() const noexcept
{
    return importJob != nullptr ? importJob->progress() : 0.0f;
}

void PolyTuneProcessor::cancelImport()
{
    if (importJob == nullptr) return;
    importJob.reset();
    setJobStatus ("Import cancelled");
}

void PolyTuneProcessor::shiftImportedMaterial (double delta)
{
    if (importT0 + delta < 0.0) delta = -importT0;
    if (delta == 0.0 || ! hasImport()) return;
    const double t0 = importT0, t1 = importT1;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        auto& s = noteHooks.session();
        s.shiftRange (t0, t1, delta);
        if (s.needsPublish()) s.publish();
        noteHooks.syncCoverage();
    }
    const int r = audioStore.sampleRate();
    if (r > 0)
    {
        std::vector<float> a ((size_t) std::llround ((t1 - t0) * r));
        audioStore.read (t0, a.data(), (int) a.size());
        audioStore.clearRange (t0, t1);
        audioStore.writeOffline (t0 + delta, a.data(), (int) a.size());
    }
    importT0 += delta;
    importT1 += delta;
}

bool PolyTuneProcessor::nudgeImport (double deltaSec)
{
    if (! hasImport() || ! std::isfinite (deltaSec)) return false;
    shiftImportedMaterial (deltaSec);
    setJobStatus ("Import moved to " + juce::String (importT0, 3) + " s");
    return true;
}

void PolyTuneProcessor::pollNoteEditorJobs()
{
    // ---- finished import -------------------------------------------------------------------
    if (importJob != nullptr && importJob->isDone())
    {
        std::unique_ptr<polytune::notes::ImportJob> job (std::move (importJob));
        job->stopThread (2000);
        auto& r = job->result();
        if (! r.ok) setJobStatus ("Import failed: " + r.error);
        else
        {
            size_t notesBefore = 0, notesAfter = 0;
            {
                std::lock_guard<std::mutex> lock (sessionMutex);
                auto& s = noteHooks.session();
                notesBefore = s.notes().size();
                s.importMaterial (r.t0, r.t1, r.frames, r.bins);
                if (s.needsPublish()) s.publish();
                noteHooks.syncCoverage();
                notesAfter = s.notes().size();
            }
            juce::ignoreUnused (notesBefore);
            if (audioStore.sampleRate() <= 0) audioStore.setSampleRate ((double) r.audioRate);
            const int sr = audioStore.sampleRate();
            std::vector<float> res;
            const std::vector<float>* audio = &r.audio;
            if (sr != r.audioRate && r.audioRate > 0)
            {
                res = polytune::notes::ImportJob::resample (r.audio, (double) r.audioRate, (double) sr);
                audio = &res;
            }
            audioStore.clearRange (r.t0, r.t1);
            audioStore.writeOffline (r.t0, audio->data(), (int) audio->size());
            importT0 = r.t0;
            importT1 = r.t1;
            if (alignState.load() != 3)
            {
                alignRef = std::move (r.alignRef);
                alignRefRate = r.alignRate;
                alignAttempts = 0;
                alignFill = 0;
                alignLo = importT0 - 30.0;
                alignHi = importT1 + 30.0;
                alignState.store (importAutoAlign && alignRef.size() > 256 ? 1 : 0, std::memory_order_release);
            }
            setJobStatus ("Imported " + job->settings().file.getFileName() + " at " + juce::String (r.t0, 3) + " s ("
                          + juce::String ((int) notesAfter) + " notes)"
                          + (alignState.load() == 1 ? " - play it in the DAW to auto-align" : ""));
        }
    }

    // ---- saved audio loaded in the background ------------------------------------------------
    if (audioLoadBusy.load() && audioLoadDone.load (std::memory_order_acquire) && audioStore.sampleRate() > 0)
    {
        if (audioLoadThread.joinable()) audioLoadThread.join();
        if (audioLoaded != nullptr)
        {
            polytune::notes::AudioSidecar::apply (audioStore, *audioLoaded);
            applyLoadedTakes (*audioLoaded);   // ==== timeline features: take audio (sidecar v2) ====
            setJobStatus ("Saved audio loaded");
        }
        else setJobStatus ("The saved audio of this project was not found (" + audioLoadId + ")");
        audioLoaded.reset();
        uint64_t takesRev = 0;   // timeline features: the loaded takes count as saved
        { std::lock_guard<std::mutex> lock (sessionMutex); takesRev = takeBank.revision(); }
        {
            std::lock_guard<std::mutex> pl (persistMutex);
            audioSavedWrites = audioStore.writeCount();
            audioSavedTakesRev = takesRev;
        }
        audioLoadBusy.store (false);
    }
    else if (! audioLoadBusy.load())
    {
        juce::String reloadId;
        {
            std::lock_guard<std::mutex> pl (persistMutex);
            if (audioReloadWanted) { reloadId = audioId; audioReloadWanted = false; }
        }
        if (reloadId.isNotEmpty() && audioStore.sampleRate() > 0) startAudioLoad (reloadId);
    }

    // ---- auto-align: match the collected live input against the imported file -----------------
    if (alignState.load (std::memory_order_acquire) == 2 && ! alignThread.joinable())
    {
        const int k = polytune::notes::alignDecimation (currentRate);
        std::vector<float> live = polytune::notes::decimateForAlign (alignBuf.data(), (size_t) alignFill, k);
        const double liveRate = currentRate / k;
        if (std::abs (liveRate - alignRefRate) > 1.0e-6 * alignRefRate)
            live = polytune::notes::ImportJob::resample (live, liveRate, alignRefRate);
        if (live.size() > alignRef.size() * 8 / 10) live.resize (alignRef.size() * 8 / 10);
        const double liveT0 = alignLiveT0, refT0 = importT0, rate = alignRefRate;
        std::vector<float> ref = alignRef;
        alignDone.store (false);
        alignState.store (3);
        alignThread = std::thread ([this, ref = std::move (ref), live = std::move (live), rate, refT0, liveT0]
        {
            const auto res = polytune::notes::alignOffset (ref, live, rate, refT0, liveT0);
            alignOk = res.ok; alignDelta = res.delta; alignQuality = res.quality;
            alignDone.store (true, std::memory_order_release);
        });
    }
    if (alignThread.joinable() && alignDone.load (std::memory_order_acquire))
    {
        alignThread.join();
        if (alignOk)
        {
            if (std::abs (alignDelta) > 0.0005) shiftImportedMaterial (alignDelta);
            alignState.store (0);
            setJobStatus ("Auto-aligned: moved " + juce::String (alignDelta * 1000.0, 1) + " ms (match "
                          + juce::String (juce::roundToInt (alignQuality * 100.0f)) + "%)");
        }
        else if (++alignAttempts < 5)
        {
            alignFill = 0;
            alignState.store (1, std::memory_order_release);
        }
        else
        {
            alignState.store (0);
            setJobStatus ("Auto-align: the input did not match the imported file (use the offset to place it)");
        }
    }
}

float PolyTuneProcessor::snapToScale (float midi) const
{
    if (! std::isfinite (midi)) return midi;
    const auto mask = currentMask();
    const float base = std::round (midi);
    float best = base, bestD = 1.0e9f;
    for (int d = -6; d <= 6; ++d)
    {
        const float c = base + (float) d;
        const int pc = (((int) c % 12) + 12) % 12;
        if (! mask[(size_t) pc]) continue;
        const float dist = std::abs (c - midi);
        if (dist < bestD) { bestD = dist; best = c; }
    }
    return best;
}

bool PolyTuneProcessor::renderOffline (double t0, double t1, juce::AudioBuffer<float>& out, int& rate)
{
    // ==== timeline features: the render lives in TimelineFeatures.cpp (RENDER HQ when hqExport is on) ====
    return renderOfflineImpl (t0, t1, out, rate, hqExport.load());
}

static bool writeWavFile (const juce::File& file, const juce::AudioBuffer<float>& b, int rate)
{
    file.getParentDirectory().createDirectory();
    const juce::File tmp = file.getSiblingFile (file.getFileName() + ".part");
    tmp.deleteFile();
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> os (tmp.createOutputStream().release());
        if (os == nullptr) return false;
        std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (os.get(), (double) rate, (unsigned int) b.getNumChannels(), 24, {}, 0));
        if (w == nullptr) return false;
        os.release();
        if (! w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples())) { w.reset(); tmp.deleteFile(); return false; }
    }
    file.deleteFile();
    return tmp.moveFileTo (file);
}

bool PolyTuneProcessor::exportWav (double t0, double t1, const juce::File& file)
{
    juce::AudioBuffer<float> b;
    int rate = 0;
    if (! renderOffline (t0, t1, b, rate)) return false;
    return writeWavFile (file, b, rate);
}

bool PolyTuneProcessor::exportMidi (const juce::File& file, const std::vector<uint32_t>& ids, bool pitchBend)
{
    polytune::notes::MidiExportOptions opt;
    opt.bpm = hostBpm.load();
    opt.pitchBend = pitchBend;
    std::vector<polytune::notes::MidiNote> notes;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        notes = polytune::notes::midiNotesFromSession (noteHooks.session(), ids, [this] (float m) { return snapToScale (m); }, opt);
    }
    if (notes.empty()) return false;
    const std::string bytes = polytune::notes::writeMidiFile (notes, opt);
    file.getParentDirectory().createDirectory();
    return file.replaceWithData (bytes.data(), bytes.size());
}

juce::Array<juce::File> PolyTuneProcessor::exportNotesAudio (const juce::File& folder, const std::vector<uint32_t>& ids, bool phrases, double gapSec)
{
    struct Piece { double a, b; juce::String name; };
    std::vector<Piece> pieces;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        const auto& s = noteHooks.session();
        static const char* names[] = { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
        if (phrases)
        {
            int k = 0;
            for (const auto& ph : polytune::notes::groupPhrases (s, ids, gapSec))
                pieces.push_back ({ ph.start, ph.end, "phrase " + juce::String (++k).paddedLeft ('0', 3) });
        }
        else
        {
            int k = 0;
            for (const auto& ph : polytune::notes::groupPhrases (s, ids, -1.0e9))
                for (uint32_t id : ph.ids)
                    if (const auto* n = s.findNote (id))
                    {
                        const int m = (int) std::lround (polytune::notes::soundingCentre (*n));
                        const juce::String nm = juce::String (names[((m % 12) + 12) % 12]) + juce::String (m / 12 - 1);
                        pieces.push_back ({ n->start, n->end, "note " + juce::String (++k).paddedLeft ('0', 3) + " " + nm });
                    }
        }
    }
    juce::Array<juce::File> files;
    const juce::String stamp = juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S");
    for (const auto& pc : pieces)
    {
        const juce::File f = folder.getChildFile ("PolyTune " + stamp + " " + pc.name + ".wav");
        if (exportWav (juce::jmax (0.0, pc.a - 0.02), pc.b + 0.05, f)) files.add (f);
    }
    return files;
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PolyTuneProcessor();
}
