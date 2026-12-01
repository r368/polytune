#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include "PluginProcessor.h"
#include "NoteEditor.h"
#include "live/LiveEditor.h"
#include "live/CharacterPanel.h"   // ==== CHARACTER (F4) ====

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
// The bar along the bottom of each note is the pitch heatmap: share of the time sung on that
// pitch class since the last reset (feeds DETECT KEY).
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
                     #if JucePlugin_Enable_ARA
                      , public juce::AudioProcessorEditorARAExtension   // ARA 2: the host sends its clip selection while this is open
                     #endif
{
public:
    explicit PolyTuneEditor (PolyTuneProcessor&);
    ~PolyTuneEditor() override;
    void paint (juce::Graphics&) override;
    void resized() override;

    // Pages: 0 = AUTO-TUNE, 1 = NOTE EDITOR, 2 = HARMONY, 3 = CHARACTER. The AUTO-TUNE page's third row shows
    // CREATE VIBRATO or ADVANCED (breath / de-ess / octave guard / low latency / scenes).
    void showPage (int page);
    void showAdvanced (bool);
    // Live features (public so the host test can drive them like a click would).
    juce::PopupMenu scenesMenu();               // item 1..8 recall, 101..108 save
    void applyScenesMenu (int result);
    void detectKeyClicked();                    // DETECT KEY button
    juce::String keyResultText() const { return keyResult.getText(); }
    void refreshLiveUi();                       // MIDI-learn captions, input class (10 Hz timer)
    polytune::live::HarmonyPanel& harmonyPage() noexcept { return harmonyPanel; }
    polytune::live::CharacterPanel& characterPage() noexcept { return characterPanel; }   // ==== CHARACTER (F4) ====

private:
    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;
    using ComboAttachment  = juce::AudioProcessorValueTreeState::ComboBoxAttachment;

    struct Knob
    {
        polytune::live::LearnSlider slider;   // right-click: MIDI Learn
        juce::Label label;
        juce::String caption;
        std::unique_ptr<SliderAttachment> attachment;
    };

    using LearnCombo = polytune::live::LearnCombo;
    using LearnToggle = polytune::live::LearnToggle;
    void addKnob (Knob& k, const juce::String& paramId, const juce::String& name);
    void addCombo (LearnCombo& c, std::unique_ptr<ComboAttachment>& a, const juce::String& paramId);
    void addToggle (LearnToggle& b, std::unique_ptr<ButtonAttachment>& a, const juce::String& paramId, const juce::String& text);

    PolyTuneProcessor& proc;
    PolyTuneLookAndFeel lnf;
    juce::TooltipWindow tooltips { this, 600 };

    LearnCombo modeBox, keyBox, scaleBox, qualityBox, inputTypeBox, vibShapeBox;
    std::unique_ptr<ComboAttachment> modeAtt, keyAtt, scaleAtt, qualityAtt, inputTypeAtt, vibShapeAtt;
    juce::Label vibShapeLabel;

    Knob retune, humanize, flexTune, naturalVibrato, amount, tolerance, scaleDetune, transpose,
         formantShift, throat, sensitivity, lowHz, highHz, voices, a4, mix, output,
         vibRate, vibDepth, vibDelay, vibOnset, vibVariation, vibAmp,
         stabilizer, breathLevel, deEss;
    LearnToggle formantBtn, midiBtn, anyOctaveBtn, clipGuardBtn, learnBtn,
                breathBtn, octaveBtn, liveBtn;
    std::unique_ptr<ButtonAttachment> formantAtt, midiAtt, anyOctaveAtt, clipGuardAtt, learnAtt,
                                      breathAtt, octaveAtt, liveAtt;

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
    void showNotes (bool show) { showPage (show ? 1 : 0); }
    bool notesVisible = false;

    // ---- Live features UI ----
    polytune::live::HarmonyPanel harmonyPanel;
    juce::TextButton harmonyTab { "HARMONY" };
    bool harmonyVisible = false, advancedVisible = false;
    // ==== CHARACTER (F4) ====
    polytune::live::CharacterPanel characterPanel;
    juce::TextButton characterTab { "CHARACTER" };
    bool characterVisible = false;
    // ==== end of CHARACTER ====
    juce::TextButton vibPageBtn { "VIBRATO" }, advPageBtn { "ADVANCED" };
    juce::TextButton scenesBtn { "SCENES" }, detectKeyBtn { "DETECT KEY" }, heatResetBtn { "RESET" };
    juce::Label keyResult, noiseLabel;

    struct SpeedTimer : juce::Timer { std::function<void()> fn; void timerCallback() override { fn(); } } speedTimer;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PolyTuneEditor)
};
