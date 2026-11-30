#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "MonoTuner.h"
#include "PolyTuner.h"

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

    p.push_back (std::make_unique<AudioParameterFloat> (pid ("retune"), "Retune Speed",
                    NormalisableRange<float> (0.0f, 400.0f, 0.1f, 0.4f), 20.0f,
                    AudioParameterFloatAttributes().withLabel ("ms")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("amount"), "Amount",
                    NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f,
                    AudioParameterFloatAttributes().withLabel ("%")));
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("humanize"), "Humanize",
                    NormalisableRange<float> (0.0f, 50.0f, 0.1f), 0.0f,
                    AudioParameterFloatAttributes().withLabel ("cents")));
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
    p.push_back (std::make_unique<AudioParameterFloat> (pid ("sensitivity"), "Sensitivity",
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
    startTimerHz (30);
}

void PolyTuneProcessor::timerCallback()
{
    std::lock_guard<std::mutex> lock (sessionMutex);
    noteHooks.overridesEnabled.store (getF (apvts, "useEdits") > 0.5f, std::memory_order_relaxed);
    noteHooks.pump();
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
    if (mode == 0) return mono[(size_t) ch].get();
    return poly[(size_t) juce::jlimit (0, 1, quality)][(size_t) ch].get();
}

int PolyTuneProcessor::latencyFor (int mode, int quality) const
{
    if (mode == 0) return mono[0]->latencySamples();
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

    dryBuffer.setSize (2, currentBlock);
    dryDelay.prepare ({ sampleRate, (juce::uint32) currentBlock, 2 });
    dryDelay.setMaximumDelayInSamples (juce::jmax (latencyFor (1, 1), latencyFor (1, 0), latencyFor (0, 0)) + 16);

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
    if (mode == activeMode && (mode == 0 || quality == activeQuality)) return;

    activeMode = mode;
    activeQuality = quality;
    for (int ch = 0; ch < 2; ++ch) engineFor (mode, quality, ch)->reset();

    const int lat = latencyFor (mode, quality);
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

void PolyTuneProcessor::buildParams (polytune::TunerParams& p)
{
    p.pitchClassMask = currentMask();
    p.useMidiTargets = getF (apvts, "midiTargets") > 0.5f;
    p.midiAnyOctave = getF (apvts, "midiAnyOctave") > 0.5f;
    p.midiNotesHeld = midiHeld;
    p.retuneMs = getF (apvts, "retune");
    p.amount = getF (apvts, "amount") * 0.01f;
    p.humanizeCents = getF (apvts, "humanize");
    p.transposeSemis = getF (apvts, "transpose");
    p.referenceA4 = getF (apvts, "a4");
    p.preserveFormants = getF (apvts, "formant") > 0.5f;
    p.formantShiftSemis = getF (apvts, "formantShift");
    p.minFreqHz = getF (apvts, "lowHz");
    p.maxFreqHz = juce::jmax (p.minFreqHz * 2.0f, getF (apvts, "highHz"));
    p.manualRetuneMs = getF (apvts, "noteRetune");
    p.sensitivity = getF (apvts, "sensitivity") * 0.01f;
    p.maxVoices = (int) getF (apvts, "voices");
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
    }
    for (int i = 0; i < 128; ++i) midiHeldForGui[(size_t) i].store (midiHeld[(size_t) i], std::memory_order_relaxed);

    const int mode = (int) getF (apvts, "mode");
    updateLatency (mode);

    polytune::TunerParams params;
    buildParams (params);

    // Host timeline for the note editor: hooks are only active while the transport plays.
    bool playing = false;
    double blockTime = 0.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            playing = pos->getIsPlaying() || pos->getIsRecording();
            if (auto t = pos->getTimeInSeconds()) blockTime = *t;
            else if (auto s = pos->getTimeInSamples()) blockTime = (double) *s / currentRate;
            else playing = false;
        }
    transportPlaying.store (playing, std::memory_order_relaxed);
    if (playing) playheadSeconds.store (blockTime, std::memory_order_relaxed);
    params.blockStartTime = blockTime;
    if (playing)
        noteHooks.onInputAudio (blockTime, buffer.getReadPointer (0), numSamples, currentRate); // waveform for the note editor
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

    for (int ch = 0; ch < numCh; ++ch)
    {
        // Only channel 0 captures; other channels just read the overrides.
        params.hooks = playing ? (ch == 0 ? static_cast<polytune::PitchHooks*> (&noteHooks)
                                          : &noteHooks.overrideOnly())
                               : nullptr;
        engineFor (mode, activeQuality, ch)->process (buffer.getWritePointer (ch), numSamples, params);
    }

    for (int i = 0; i < numSamples; ++i)
    {
        const float w = wetGain.getNextValue();
        const float g = outGain.getNextValue();
        for (int ch = 0; ch < numCh; ++ch)
        {
            auto* d = buffer.getWritePointer (ch);
            d[i] = (w * d[i] + (1.0f - w) * dryBuffer.getReadPointer (ch)[i]) * g;
        }
    }

    // Meter data from channel 0.
    float det[kMaxMeter], tgt[kMaxMeter];
    const int n = juce::jlimit (0, kMaxMeter, engineFor (mode, activeQuality, 0)->getDetected (det, tgt, kMaxMeter));
    for (int i = 0; i < n; ++i)
    {
        meterDetected[(size_t) i].store (det[i], std::memory_order_relaxed);
        meterTarget[(size_t) i].store (tgt[i], std::memory_order_relaxed);
    }
    meterCount.store (n, std::memory_order_release);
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
