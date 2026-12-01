#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "MonoTuner.h"
#include "PolyTuner.h"
#include "live/HarmonyEngine.h"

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
    startTimerHz (30);
}

void PolyTuneProcessor::timerCallback()
{
    handleAsyncControl();   // live features: MIDI learn / CC values / scene recalls
    std::lock_guard<std::mutex> lock (sessionMutex);
    noteHooks.overridesEnabled.store (getF (apvts, "useEdits") > 0.5f, std::memory_order_relaxed);
    noteHooks.pump();

    // Keep audio chunks allocated ahead of the playhead while capturing.
    if (noteHooks.captureArmed.load())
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

PolyTuneProcessor::~PolyTuneProcessor() { stopTimer(); }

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
    previewBuf.setSize (1, currentBlock);
    audioStore.setSampleRate (sampleRate);
    previewKind.store (0);
    previewPos.store (-1.0);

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
}

void PolyTuneProcessor::releaseResources() {}

void PolyTuneProcessor::updateLatency (int mode)
{
    const int quality = (int) getF (apvts, "quality");
    const int live = mode == 0 && getF (apvts, "liveMode") > 0.5f ? 1 : 0;
    if (mode == activeMode && live == activeLive && (mode == 0 || quality == activeQuality)) return;

    activeMode = mode;
    activeQuality = quality;
    activeLive = live;
    for (int ch = 0; ch < 2; ++ch) engineFor (mode, quality, ch)->reset();

    const int lat = latencyFor (mode, quality);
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
    const int numSamples = buffer.getNumSamples();
    const int numCh = juce::jmin (2, buffer.getNumChannels());

    for (const auto meta : midi)
    {
        const auto m = meta.getMessage();
        if (m.isNoteOn()) midiHeld[(size_t) m.getNoteNumber()] = true;
        else if (m.isNoteOff()) midiHeld[(size_t) m.getNoteNumber()] = false;
        else if (m.isAllNotesOff() || m.isAllSoundOff()) midiHeld.fill (false);
        handleLiveMidi (m);   // MIDI learn / mapped CCs / program change -> scene
    }
    for (int i = 0; i < 128; ++i) midiHeldForGui[(size_t) i].store (midiHeld[(size_t) i], std::memory_order_relaxed);

    const int mode = (int) getF (apvts, "mode");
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
    // The DAW's position, also while stopped (so the editor's playhead can snap to where the
    // DAW's cursor was put).
    if (timeKnown) playheadSeconds.store (blockTime, std::memory_order_relaxed);
    params.blockStartTime = blockTime;
    if (playing)
    {
        noteHooks.onInputAudio (blockTime, buffer.getReadPointer (0), numSamples, currentRate); // waveform for the note editor
        if (noteHooks.captureArmed.load (std::memory_order_relaxed))
            audioStore.write (blockTime, buffer.getReadPointer (0), numSamples);                // audio for in-plugin playback
    }
    else if (wasPlaying)
        noteHooks.onInputAudio (blockTime, nullptr, 0, currentRate);                           // flush the last partial bin
    wasPlaying = playing;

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

    for (int ch = 0; ch < numCh; ++ch)
    {
        // Only channel 0 captures; other channels just read the overrides.
        params.hooks = playing ? (ch == 0 ? static_cast<polytune::PitchHooks*> (&noteHooks)
                                          : &noteHooks.overrideOnly())
                               : nullptr;
        engineFor (mode, activeQuality, ch)->process (buffer.getWritePointer (ch), numSamples, params);
    }

    // In-plugin playback (note audition / editor playhead) while the DAW is stopped.
    previewActiveThisBlock = false;
    if (playing) { if (previewKind.load (std::memory_order_relaxed) != 0) { previewKind.store (0); previewPos.store (-1.0); } }
    else if (previewKind.load (std::memory_order_acquire) != 0) renderPreview (mode, params, numSamples);
    const float* prev = previewActiveThisBlock ? previewBuf.getReadPointer (0) : nullptr;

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

    const bool want = hp.anyVoice() && getF (apvts, "harmMix") > 0.0f;
    if (! want || harmonyBus.getNumSamples() < numSamples || (int) harmonyIn.size() < numSamples)
    {
        harmonyRunning = false;
        harmonyBus.clear();
        return;
    }
    if (! harmonyRunning) { harmony->reset(); harmonyRunning = true; }
    const int numCh = juce::jmin (2, input.getNumChannels());
    for (int i = 0; i < numSamples; ++i)
    {
        float x = 0.0f;
        for (int ch = 0; ch < numCh; ++ch) x += input.getReadPointer (ch)[i];
        harmonyIn[(size_t) i] = numCh > 0 ? x / (float) numCh : 0.0f;
    }
    harmony->process (harmonyIn.data(), harmonyBus.getWritePointer (0), harmonyBus.getWritePointer (1), numSamples, hp);
}

float PolyTuneProcessor::harmonyVoicePitch (int voice) const { return harmony->voicePitch (voice); }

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
        previewRead = from - kPreviewPreRoll;   // a little lead-in so pitch detection has settled when `from` is heard
        previewFadeIn = 0;
    }

    float* pb = previewBuf.getWritePointer (0);
    audioStore.read (previewRead, pb, n);

    polytune::TunerParams pp = params;
    pp.hooks = &noteHooks.overrideOnly();       // apply the note edits, never capture
    pp.blockStartTime = previewRead;
    eng->process (pb, n, pp);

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
        if (kind == 1) { previewRead = from - kPreviewPreRoll; previewFadeIn = 0; eng->reset(); }   // loop the note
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
    std::string blob;
    {
        std::lock_guard<std::mutex> lock (sessionMutex);
        blob = noteHooks.session().serialize();
    }
    juce::MemoryBlock mb (blob.data(), blob.size());
    state.setProperty ("noteSession", mb.toBase64Encoding(), nullptr);
    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void PolyTuneProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
        {
            auto state = juce::ValueTree::fromXml (*xml);
            const auto encoded = state.getProperty ("noteSession").toString();
            state.removeProperty ("noteSession", nullptr);
            apvts.replaceState (state);

            juce::MemoryBlock mb;
            if (encoded.isNotEmpty() && mb.fromBase64Encoding (encoded))
            {
                std::lock_guard<std::mutex> lock (sessionMutex);
                noteHooks.session().deserialize (std::string ((const char*) mb.getData(), mb.getSize()));
            }
        }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PolyTuneProcessor();
}
