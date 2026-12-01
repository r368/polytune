#pragma once
// =====================================================================================
//  PolyTune - CHARACTER tab (F4 voice character), header only, used by PluginEditor.
//  Two boxes: LEAD (the tuned voice) and STACK (harmonies + doubles together, so the
//  doubles can sound like a different singer). Each has a preset menu and its knobs;
//  "(edited)" shows when the knobs no longer match the chosen preset.
//  Every control is an APVTS parameter (chr* / stk*), automatable and MIDI-learnable.
// =====================================================================================
#include "live/LiveEditor.h"

namespace polytune::live
{

class CharacterPanel : public juce::Component, private juce::Timer
{
public:
    explicit CharacterPanel (PolyTuneProcessor& p) : proc (p)
    {
        for (int s = 0; s < 2; ++s)
        {
            auto& S = side[(size_t) s];
            const juce::String px = s == 0 ? "chr" : "stk";
            S.presetId = px + "Preset";
            if (auto* prm = dynamic_cast<juce::AudioParameterChoice*> (proc.apvts.getParameter (S.presetId)))
                S.preset.addItemList (prm->choices, 1);
            S.preset.setLearnTarget (proc, S.presetId);
            S.preset.setTooltip ("Character preset: sets the knobs below (right-click: MIDI Learn)");
            addAndMakeVisible (S.preset);
            S.presetAtt = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (proc.apvts, S.presetId, S.preset);
            S.presetLabel.setText ("PRESET", juce::dontSendNotification);
            S.presetLabel.setFont (juce::FontOptions (11.0f, juce::Font::bold));
            S.presetLabel.setColour (juce::Label::textColourId, colours::dim);
            addAndMakeVisible (S.presetLabel);
            S.edited.setFont (juce::FontOptions (11.0f, juce::Font::bold));
            S.edited.setColour (juce::Label::textColourId, colours::accent2);
            addAndMakeVisible (S.edited);

            S.gender.setup (*this, proc, px + "Gender", "GENDER");
            S.bright.setup (*this, proc, px + "Bright", "AGE / BRIGHTNESS");
            S.breath.setup (*this, proc, px + "Breath", "BREATHINESS");
            S.grit.setup (*this, proc, px + "Grit", "GRIT / GROWL");
            S.nasal.setup (*this, proc, px + "Nasal", "THROAT / NASAL");
            if (s == 1) S.width.setup (*this, proc, "stkWidth", "WIDTH");
            S.gender.slider.setTooltip ("Gender: moves the formants (the vowel colour) down for a deeper, bigger voice or up for a "
                                        "lighter, younger one, +-6 semitones, without changing the pitch  (right-click: MIDI Learn)");
            S.bright.slider.setTooltip ("Age / Brightness: tilts the spectrum, +-3 dB per octave around 1 kHz (darker / older <-> "
                                        "brighter / younger)  (right-click: MIDI Learn)");
            S.breath.slider.setTooltip ("Breathiness: adds air (aspiration noise shaped by the voice) on sung notes only; "
                                        "breaths, consonants and silence stay untouched  (right-click: MIDI Learn)");
            S.grit.slider.setTooltip ("Grit / Growl: roughness locked to the sung pitch (a subharmonic an octave below)  "
                                      "(right-click: MIDI Learn)");
            S.nasal.slider.setTooltip ("Throat / Nasal: a resonance at 1 kHz, up to +12 dB  (right-click: MIDI Learn)");
            if (s == 1) S.width.slider.setTooltip ("Width: stereo width of the stack (0 % mono, 100 % as is, 200 % twice as wide)  "
                                                   "(right-click: MIDI Learn)");
        }
        startTimerHz (10);
        refresh();
    }

    ~CharacterPanel() override { stopTimer(); }

    void paint (juce::Graphics& g) override
    {
        g.setColour (colours::dim);
        g.setFont (juce::FontOptions (11.0f));
        g.drawFittedText ("Voice character, classical DSP on the tuned voice. LEAD shapes the lead vocal; STACK shapes the harmonies "
                          "and doubles together, so they can sound like a different singer. Breathiness and Grit only act on sung "
                          "notes (the engine's voicing); breaths and \"s\" sounds pass untouched. Everything at its default = off.",
                          helpArea, juce::Justification::centredLeft, 2);
        static const char* const titles[2] { "LEAD CHARACTER", "STACK CHARACTER  (HARMONIES + DOUBLES)" };
        for (int s = 0; s < 2; ++s)
        {
            const auto r = side[(size_t) s].area;
            if (r.isEmpty()) continue;
            g.setColour (colours::panel);
            g.fillRoundedRectangle (r.toFloat(), 8.0f);
            g.setColour (s == 0 ? colours::accent.withAlpha (0.8f) : colours::voice (2));
            g.setFont (juce::FontOptions (10.0f, juce::Font::bold));
            g.drawText (titles[s], r.reduced (10, 4).removeFromTop (12), juce::Justification::topLeft);

            static const char* const lines[] {
                "GENDER  formants down = deeper / bigger, up = lighter / younger; the pitch stays",
                "AGE / BRIGHTNESS  spectral tilt, up to 3 dB per octave around 1 kHz",
                "BREATHINESS  air shaped by the voice, on sung notes only",
                "GRIT / GROWL  roughness locked to the pitch (an octave below)",
                "THROAT / NASAL  resonance at 1 kHz, up to +12 dB",
                "WIDTH  stereo width of the stack. Gender and Grit act on each voice at its own pitch" };
            auto lg = side[(size_t) s].legend;
            const int lh = juce::jmax (12, juce::jmin (17, lg.getHeight() / 6));
            g.setFont (juce::FontOptions (11.0f));
            for (int i = 0; i < (s == 0 ? 5 : 6); ++i)
            {
                g.setColour (colours::dim);
                g.drawFittedText (lines[i], lg.removeFromTop (lh), juce::Justification::centredLeft, 1);
            }
        }
    }

    void resized() override
    {
        auto area = getLocalBounds();
        helpArea = area.removeFromTop (40).reduced (12, 2);
        const int half = area.getWidth() / 2;
        side[0].area = area.removeFromLeft (half).reduced (0, 3).withTrimmedRight (3);
        side[1].area = area.reduced (0, 3).withTrimmedLeft (3);
        for (int s = 0; s < 2; ++s)
        {
            auto& S = side[(size_t) s];
            auto r = S.area.reduced (12, 0);
            r.removeFromTop (22);
            auto top = r.removeFromTop (30);
            S.presetLabel.setBounds (top.removeFromLeft (58));
            S.preset.setBounds (top.removeFromLeft (juce::jmin (190, top.getWidth() / 2)).reduced (0, 2));
            S.edited.setBounds (top.withTrimmedLeft (8));
            r.removeFromTop (14);
            // two rows of three knobs, then what each control does
            const int kh = juce::jmin (170, (r.getHeight() - 120) / 2);
            auto row1 = r.removeFromTop (kh), row2 = r.removeFromTop (kh);
            S.legend = r.reduced (4, 10);
            const int w = row1.getWidth() / 3;
            auto cell = [w] (juce::Rectangle<int>& row) { return row.removeFromLeft (w).reduced (8, 4); };
            S.gender.place (cell (row1));
            S.bright.place (cell (row1));
            S.breath.place (cell (row1));
            S.grit.place (cell (row2));
            S.nasal.place (cell (row2));
            if (s == 1) S.width.place (cell (row2));
        }
    }

    std::vector<LiveKnob*> knobs()
    {
        std::vector<LiveKnob*> k;
        for (int s = 0; s < 2; ++s)
        {
            auto& S = side[(size_t) s];
            for (auto* q : { &S.gender, &S.bright, &S.breath, &S.grit, &S.nasal }) k.push_back (q);
            if (s == 1) k.push_back (&S.width);
        }
        return k;
    }

    // "(edited)" when the knobs differ from the chosen preset; MIDI-learn captions (10 Hz timer).
    void refresh()
    {
        for (int s = 0; s < 2; ++s)
        {
            auto& S = side[(size_t) s];
            const bool e = isEdited (s == 1);
            S.edited.setText (e ? "(edited)" : "", juce::dontSendNotification);
        }
        for (auto* k : knobs())
        {
            bool learning = false;
            k->label.setText (learnCaption (proc, k->slider.learnParamId(), k->caption, learning), juce::dontSendNotification);
            k->label.setColour (juce::Label::textColourId, learning ? colours::accent2 : colours::dim);
        }
    }

    bool isEdited (bool stack) const
    {
        const auto& t = polytune::characterPresets();
        const int idx = (int) proc.apvts.getRawParameterValue (stack ? "stkPreset" : "chrPreset")->load();
        if (idx < 0 || idx >= (int) t.size()) return false;
        const auto& pr = t[(size_t) idx];
        const auto now = proc.characterSettings (stack);
        auto differs = [] (float a, float b) { return std::abs (a - b) > 0.05f; };
        return differs (now.gender, pr.gender) || differs (now.brightness, pr.brightness) || differs (now.breath, pr.breath)
            || differs (now.grit, pr.grit) || differs (now.nasal, pr.nasal) || (stack && differs (now.width, pr.width));
    }
    juce::String editedText (bool stack) const { return side[stack ? 1 : 0].edited.getText(); }

private:
    void timerCallback() override { refresh(); }

    PolyTuneProcessor& proc;
    struct Side
    {
        juce::String presetId;
        LearnCombo preset;
        std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> presetAtt;   // after its combo
        juce::Label presetLabel, edited;
        LiveKnob gender, bright, breath, grit, nasal, width;   // each knob's attachment is declared after its slider
        juce::Rectangle<int> area, legend;
    };
    std::array<Side, 2> side;
    juce::Rectangle<int> helpArea;
};

} // namespace polytune::live
