#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include "PluginProcessor.h"
#include "NoteEditor.h"

class PolyTuneLookAndFeel : public juce::LookAndFeel_V4
{
public:
    PolyTuneLookAndFeel();
    void drawRotarySlider (juce::Graphics&, int x, int y, int w, int h, float pos,
                           float startAngle, float endAngle, juce::Slider&) override;
    void drawToggleButton (juce::Graphics&, juce::ToggleButton&, bool highlighted, bool down) override;
};

// Scrolling pitch display: input pitch (grey) and corrected pitch (accent) per voice.
class PitchDisplay : public juce::Component, private juce::Timer
{
public:
    explicit PitchDisplay (PolyTuneProcessor& p);
    void paint (juce::Graphics&) override;

private:
    void timerCallback() override;
    PolyTuneProcessor& proc;
    static constexpr int kHistory = 240;
    struct Frame { int n = 0; float det[PolyTuneProcessor::kMaxMeter]; float tgt[PolyTuneProcessor::kMaxMeter]; };
    std::array<Frame, kHistory> history {};
    int writePos = 0;
    float viewCentre = 60.0f; // MIDI note at vertical centre, follows the singer
};

// 12-note strip: shows which notes are allowed; clicking a note switches to a custom scale.
class NoteStrip : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
{
public:
    explicit NoteStrip (PolyTuneProcessor& p);
    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;

private:
    void timerCallback() override { repaint(); }
    PolyTuneProcessor& proc;
};

class PolyTuneEditor : public juce::AudioProcessorEditor
{
public:
    explicit PolyTuneEditor (PolyTuneProcessor&);
    ~PolyTuneEditor() override;
    void paint (juce::Graphics&) override;
    void resized() override;

private:
    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;
    using ComboAttachment  = juce::AudioProcessorValueTreeState::ComboBoxAttachment;

    struct Knob
    {
        juce::Slider slider;
        juce::Label label;
        std::unique_ptr<SliderAttachment> attachment;
    };

    void addKnob (Knob& k, const juce::String& paramId, const juce::String& name);
    void addCombo (juce::ComboBox& c, std::unique_ptr<ComboAttachment>& a, const juce::String& paramId);
    void addToggle (juce::ToggleButton& b, std::unique_ptr<ButtonAttachment>& a, const juce::String& paramId, const juce::String& text);

    PolyTuneProcessor& proc;
    PolyTuneLookAndFeel lnf;
    juce::TooltipWindow tooltips { this, 600 };

    juce::ComboBox modeBox, keyBox, scaleBox, qualityBox, inputTypeBox, vibShapeBox;
    std::unique_ptr<ComboAttachment> modeAtt, keyAtt, scaleAtt, qualityAtt, inputTypeAtt, vibShapeAtt;
    juce::Label vibShapeLabel;

    Knob retune, humanize, flexTune, naturalVibrato, amount, tolerance, scaleDetune, transpose,
         formantShift, throat, sensitivity, lowHz, highHz, voices, a4, mix, output,
         vibRate, vibDepth, vibDelay, vibOnset, vibVariation, vibAmp;
    juce::ToggleButton formantBtn, midiBtn, anyOctaveBtn, clipGuardBtn, learnBtn;
    std::unique_ptr<ButtonAttachment> formantAtt, midiAtt, anyOctaveAtt, clipGuardAtt, learnAtt;

    // Retune speed presets (one click sets the Retune Speed parameter).
    struct SpeedPreset { const char* name; float ms; };
    static constexpr int kNumSpeedPresets = 5;
    std::array<juce::TextButton, kNumSpeedPresets> speedButtons;
    void refreshSpeedButtons();
    std::vector<Knob*> allKnobs();
    juce::Rectangle<int> rowArea[3];

    PitchDisplay display;
    NoteStrip noteStrip;
    NoteEditorPanel notesPanel;
    juce::TextButton autoTab { "AUTO-TUNE" }, notesTab { "NOTE EDITOR" };
    void showNotes (bool);
    bool notesVisible = false;

    struct SpeedTimer : juce::Timer { std::function<void()> fn; void timerCallback() override { fn(); } } speedTimer;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PolyTuneEditor)
};
