#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <memory>
#include "TunerParams.h"
#include "notes/NoteHooks.h"
#include "notes/AudioStore.h"
#include <mutex>

namespace polytune { class MonoTuner; class PolyTuner; }

class PolyTuneProcessor : public juce::AudioProcessor, private juce::Timer
{
public:
    PolyTuneProcessor();
    ~PolyTuneProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "PolyTune"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState apvts;
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

    static juce::StringArray scaleNames();
    static juce::StringArray inputTypeNames();
    static constexpr float kHumanizeGraceMs = 80.0f; // onset grace at Humanize 100%
    // Pitch-class mask for the current key/scale (or the custom notes).
    std::array<bool, 12> currentMask() const;
    std::array<bool, 12> currentBypass() const;   // Auto-Tune "Bypass" notes (only for notes not in the scale)

    // GUI meter data, written by the audio thread.
    static constexpr int kMaxMeter = 8;
    std::atomic<int> meterCount { 0 };
    std::array<std::atomic<float>, kMaxMeter> meterDetected, meterTarget;
    std::array<std::atomic<bool>, 128> midiHeldForGui;

    // Manual note editor (Melodyne-style layer). The session must only be touched while
    // holding sessionMutex (message thread, plus state save/load from any thread).
    polytune::notes::NoteHooks noteHooks;
    std::mutex sessionMutex;
    std::atomic<double> playheadSeconds { 0.0 };

    // Captured input audio (channel 0) on the song timeline, recorded while CAPTURE is on, so
    // the note editor can play notes and sections by itself. Not saved with the project.
    polytune::notes::AudioStore audioStore;

    // In-plugin playback of the captured audio WITH the current edits and auto-tune applied
    // (Melodyne-style note audition and playhead). Only while the DAW transport is stopped.
    // Message thread: start/stop. previewPos is the timeline time being heard (-1 = idle).
    void startPreview (double from, double to, bool loop);
    void stopPreview();
    bool isPreviewing() const noexcept { return previewKind.load (std::memory_order_relaxed) != 0; }
    bool isPreviewLooping() const noexcept { return previewKind.load (std::memory_order_relaxed) == 1; }
    std::atomic<double> previewPos { -1.0 };
    std::atomic<bool> transportPlaying { false };

private:
    void timerCallback() override;
    void buildParams (polytune::TunerParams& p);
    void updateLatency (int mode);

    std::array<std::unique_ptr<polytune::MonoTuner>, 2> mono;
    // poly[quality][channel]: both qualities stay prepared so switching never allocates.
    std::array<std::array<std::unique_ptr<polytune::PolyTuner>, 2>, 2> poly;
    polytune::TunerEngine* engineFor (int mode, int quality, int ch);
    int latencyFor (int mode, int quality) const;
    std::array<bool, 128> midiHeld {};

    // Preview player state (audio thread owns the non-atomic members).
    std::atomic<int> previewKind { 0 };          // 0 off, 1 loop (audition), 2 play to end
    std::atomic<double> previewFrom { 0.0 }, previewTo { 0.0 };
    std::atomic<uint32_t> previewSeq { 0 };
    static constexpr double kPreviewPreRoll = 0.03;   // seconds of audio fed before the note starts
    uint32_t previewSeen = 0;
    double previewRead = 0.0;
    int previewFadeIn = 0;
    std::unique_ptr<polytune::MonoTuner> previewMono;
    std::array<std::unique_ptr<polytune::PolyTuner>, 2> previewPoly;
    polytune::TunerEngine* previewEngineFor (int mode, int quality);
    void renderPreview (int mode, const polytune::TunerParams& params, int numSamples);
    juce::AudioBuffer<float> previewBuf;
    bool previewActiveThisBlock = false;

    juce::AudioBuffer<float> dryBuffer;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::None> dryDelay { 1 << 16 };
    juce::SmoothedValue<float> wetGain, outGain;

    static constexpr float kGuardCeiling = 0.966f; // -0.3 dBFS
    float guardGain = 1.0f, guardRelease = 0.0002f;
    bool wasPlaying = false;
    int activeMode = -1;
    int activeQuality = -1;
    double currentRate = 48000.0;
    int currentBlock = 512;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PolyTuneProcessor)
};
