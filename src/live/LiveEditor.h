#pragma once
// =====================================================================================
//  PolyTune - live-performance editor parts (header only, used by PluginEditor)
//    * Learnable<Base>: a Slider / ToggleButton / ComboBox whose right-click menu offers
//      "MIDI Learn" / "Clear MIDI" for the parameter it is attached to.
//    * HarmonyPanel: the HARMONY tab (harmony voices, doubles, stack humanize, mix).
// =====================================================================================
#include <juce_gui_basics/juce_gui_basics.h>
#include "plugin/PluginProcessor.h"
#include "plugin/Theme.h"
#include "live/HarmonyEngine.h"

namespace polytune::live
{

inline int paramIndexOf (PolyTuneProcessor& p, const juce::String& id)
{
    const auto& ps = p.getParameters();
    for (int i = 0; i < ps.size(); ++i)
        if (auto* w = dynamic_cast<juce::AudioProcessorParameterWithID*> (ps[i]))
            if (w->paramID == id) return i;
    return -1;
}

enum LearnMenuItem { kMenuLearn = 1, kMenuClear = 2, kMenuCancel = 3 };

inline juce::PopupMenu learnMenu (PolyTuneProcessor& p, const juce::String& id)
{
    juce::PopupMenu m;
    const int idx = paramIndexOf (p, id);
    if (idx < 0) return m;
    const int cc = p.ccForParam (idx);
    m.addSectionHeader (p.getParameters()[idx]->getName (40) + (cc >= 0 ? "  (CC " + juce::String (cc) + ")" : juce::String()));
    if (p.midiLearnTarget() == idx) m.addItem (kMenuCancel, "Cancel MIDI Learn");
    else                            m.addItem (kMenuLearn, "MIDI Learn");
    m.addItem (kMenuClear, "Clear MIDI", cc >= 0);
    return m;
}

inline void applyLearnMenu (PolyTuneProcessor& p, const juce::String& id, int result)
{
    const int idx = paramIndexOf (p, id);
    if (idx < 0) return;
    if (result == kMenuLearn) p.startMidiLearn (idx);
    else if (result == kMenuCancel) p.cancelMidiLearn();
    else if (result == kMenuClear) p.clearMidiLearn (idx);
}

// Right-click opens the MIDI learn menu instead of reaching the control.
template <class Base>
class Learnable : public Base
{
public:
    using Base::Base;
    void setLearnTarget (PolyTuneProcessor& p, const juce::String& id) { proc = &p; paramId = id; }
    const juce::String& learnParamId() const noexcept { return paramId; }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (proc != nullptr && e.mods.isPopupMenu())
        {
            rightClick = true;
            auto* p = proc;
            const auto id = paramId;
            learnMenu (*p, id).showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this),
                                              [p, id] (int r) { applyLearnMenu (*p, id, r); });
            return;
        }
        rightClick = false;
        Base::mouseDown (e);
    }
    void mouseDrag (const juce::MouseEvent& e) override { if (! rightClick) Base::mouseDrag (e); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (rightClick) { rightClick = false; return; }
        Base::mouseUp (e);
    }

private:
    PolyTuneProcessor* proc = nullptr;
    juce::String paramId;
    bool rightClick = false;
};

using LearnSlider = Learnable<juce::Slider>;
using LearnToggle = Learnable<juce::ToggleButton>;
using LearnCombo  = Learnable<juce::ComboBox>;

// A rotary knob with its caption; the caption shows the learned CC ("RATE  CC 21") and turns
// pink while the knob waits for a CC.
struct LiveKnob
{
    LearnSlider slider;
    juce::Label label;
    juce::String caption;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;

    void setup (juce::Component& parent, PolyTuneProcessor& p, const juce::String& id, const juce::String& name)
    {
        slider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 74, 15);
        if (auto* prm = p.apvts.getParameter (id)) slider.setTooltip (prm->getName (64) + "  (right-click: MIDI Learn)");
        slider.setLearnTarget (p, id);
        parent.addAndMakeVisible (slider);
        caption = name;
        label.setText (name, juce::dontSendNotification);
        label.setJustificationType (juce::Justification::centred);
        label.setFont (juce::FontOptions (11.0f, juce::Font::bold));
        parent.addAndMakeVisible (label);
        attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (p.apvts, id, slider);
    }
    void place (juce::Rectangle<int> cell)
    {
        label.setBounds (cell.removeFromTop (14));
        slider.setBounds (cell);
    }
    void setVisible (bool v) { slider.setVisible (v); label.setVisible (v); }
};

// Caption text for a learnable control: "NAME  CC 7", or "NAME  LEARN..." while waiting.
inline juce::String learnCaption (PolyTuneProcessor& p, const juce::String& id, const juce::String& name, bool& learning)
{
    const int idx = paramIndexOf (p, id);
    learning = idx >= 0 && p.midiLearnTarget() == idx;
    if (learning) return name + "  LEARN...";
    const int cc = idx >= 0 ? p.ccForParam (idx) : -1;
    return cc >= 0 ? name + "  CC " + juce::String (cc) : name;
}

//==============================================================================
class HarmonyPanel : public juce::Component, private juce::Timer
{
public:
    explicit HarmonyPanel (PolyTuneProcessor& p) : proc (p)
    {
        using CA = juce::AudioProcessorValueTreeState::ComboBoxAttachment;
        auto combo = [this] (LearnCombo& c, std::unique_ptr<CA>& a, const juce::String& id)
        {
            if (auto* prm = dynamic_cast<juce::AudioParameterChoice*> (proc.apvts.getParameter (id)))
                c.addItemList (prm->choices, 1);
            c.setLearnTarget (proc, id);
            c.setTooltip ("Right-click: MIDI Learn");
            addAndMakeVisible (c);
            a = std::make_unique<CA> (proc.apvts, id, c);
        };
        combo (sourceBox, sourceAtt, "harmSource");
        sourceLabel.setText ("SOURCE", juce::dontSendNotification);
        sourceLabel.setFont (juce::FontOptions (11.0f, juce::Font::bold));
        sourceLabel.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (sourceLabel);

        mix.setup (*this, proc, "harmMix", "HARMONY MIX");
        lead.setup (*this, proc, "leadLevel", "LEAD LEVEL");
        humanize.setup (*this, proc, "stackHumanize", "STACK HUMANIZE");
        for (int v = 0; v < 4; ++v)
        {
            auto& V = voice[(size_t) v];
            const juce::String n (v + 1);
            combo (V.interval, V.intervalAtt, "h" + n + "Interval");
            V.level.setup (*this, proc, "h" + n + "Level", "LEVEL");
            V.pan.setup (*this, proc, "h" + n + "Pan", "PAN");
            V.pitch.setJustificationType (juce::Justification::centred);
            V.pitch.setFont (juce::FontOptions (40.0f, juce::Font::bold));
            V.pitch.setTooltip ("The note this voice is singing now");
            V.pitch.setColour (juce::Label::textColourId, colours::voice (v + 1));
            addAndMakeVisible (V.pitch);
        }
        dblCount.setup (*this, proc, "dblCount", "DOUBLES");
        dblSpread.setup (*this, proc, "dblSpread", "SPREAD");
        dblTight.setup (*this, proc, "dblTight", "TIGHTNESS");
        dblLevel.setup (*this, proc, "dblLevel", "LEVEL");
        startTimerHz (15);
    }

    void paint (juce::Graphics& g) override
    {
        auto box = [&g] (juce::Rectangle<int> r, const juce::String& title, juce::Colour c)
        {
            if (r.isEmpty()) return;
            g.setColour (colours::panel);
            g.fillRoundedRectangle (r.toFloat(), 8.0f);
            g.setColour (c);
            g.setFont (juce::FontOptions (10.0f, juce::Font::bold));
            g.drawText (title, r.reduced (10, 4).removeFromTop (12), juce::Justification::topLeft);
        };
        box (topArea, "HARMONY  /  MIX", colours::accent.withAlpha (0.8f));
        for (int v = 0; v < 4; ++v) box (voiceArea[(size_t) v], "VOICE " + juce::String (v + 1), colours::voice (v + 1));
        box (dblArea, "DOUBLES", colours::accent.withAlpha (0.8f));

        g.setColour (colours::dim);
        g.setFont (juce::FontOptions (11.0f));
        const bool midiSrc = sourceBox.getSelectedItemIndex() == 1;
        const juce::String help = midiSrc
            ? "MIDI Notes: hold up to 4 notes; the lowest held note is voice 1. Each voice sings exactly that note, in time with the lead, carrying its vibrato."
            : "Scale Intervals: each voice follows the lead at a diatonic interval in the Key / Scale set on the AUTO-TUNE tab. Hold a chord on MIDI and the voices snap to its chord tones.";
        g.drawFittedText (help, helpArea, juce::Justification::centredLeft, 2);
    }

    void resized() override
    {
        auto area = getLocalBounds();
        topArea = area.removeFromTop (118).reduced (0, 3);
        helpArea = area.removeFromTop (34).reduced (12, 2);
        dblArea = area.removeFromBottom (118).reduced (0, 3);
        auto voices = area.reduced (0, 3);
        const int vw = voices.getWidth() / 4;
        for (int v = 0; v < 4; ++v)
            voiceArea[(size_t) v] = (v < 3 ? voices.removeFromLeft (vw) : voices).reduced (v == 0 ? 0 : 3, 0).withTrimmedRight (v == 3 ? 0 : 3);

        {
            auto row = topArea.reduced (10, 0);
            row.removeFromTop (16);
            const int w = row.getWidth() / 6;
            auto src = row.removeFromLeft (w * 2).reduced (6, 0);
            sourceLabel.setBounds (src.removeFromTop (14));
            sourceBox.setBounds (src.withSizeKeepingCentre (src.getWidth(), 30));
            lead.place (row.removeFromLeft (w).reduced (3, 0));
            mix.place (row.removeFromLeft (w).reduced (3, 0));
            humanize.place (row.removeFromLeft (w).reduced (3, 0));
        }
        for (int v = 0; v < 4; ++v)
        {
            auto& V = voice[(size_t) v];
            auto r = voiceArea[(size_t) v].reduced (10, 0);
            r.removeFromTop (18);
            V.interval.setBounds (r.removeFromTop (30).reduced (4, 0));
            auto knobs = r.removeFromBottom (juce::jmin (110, r.getHeight() / 2)).reduced (0, 4);
            V.pitch.setBounds (r);
            V.level.place (knobs.removeFromLeft (knobs.getWidth() / 2).reduced (3, 0));
            V.pan.place (knobs.reduced (3, 0));
        }
        {
            auto row = dblArea.reduced (10, 0);
            row.removeFromTop (16);
            const int w = row.getWidth() / 6;
            for (auto* k : { &dblCount, &dblSpread, &dblTight, &dblLevel })
                k->place (row.removeFromLeft (w).reduced (3, 0));
        }
    }

    std::vector<LiveKnob*> knobs()
    {
        std::vector<LiveKnob*> k { &mix, &lead, &humanize, &dblCount, &dblSpread, &dblTight, &dblLevel };
        for (auto& V : voice) { k.push_back (&V.level); k.push_back (&V.pan); }
        return k;
    }

    // Updates the voice pitch read-outs and MIDI-learn captions (15 Hz timer).
    void refresh()
    {
        static const juce::StringArray names { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
        for (int v = 0; v < 4; ++v)
        {
            auto& V = voice[(size_t) v];
            const float m = proc.harmonyVoicePitch (v);
            juce::String t = "-";
            if (std::isfinite (m))
            {
                const int n = (int) std::lround (m);
                t = names[((n % 12) + 12) % 12] + juce::String (n / 12 - 1);
            }
            V.pitch.setText (t, juce::dontSendNotification);
        }
        for (auto* k : knobs())
        {
            bool learning = false;
            k->label.setText (learnCaption (proc, k->slider.learnParamId(), k->caption, learning), juce::dontSendNotification);
            k->label.setColour (juce::Label::textColourId, learning ? colours::accent2 : colours::dim);
        }
        const bool midiSrc = sourceBox.getSelectedItemIndex() == 1;
        for (auto& V : voice) { V.interval.setEnabled (! midiSrc); V.interval.setAlpha (midiSrc ? 0.4f : 1.0f); }
        if (midiSrc != lastMidiSrc) { lastMidiSrc = midiSrc; repaint(); }
    }

private:
    void timerCallback() override { refresh(); }

    PolyTuneProcessor& proc;
    LearnCombo sourceBox;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> sourceAtt;
    juce::Label sourceLabel;
    LiveKnob mix, lead, humanize, dblCount, dblSpread, dblTight, dblLevel;
    struct Voice
    {
        LearnCombo interval;
        std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> intervalAtt;
        LiveKnob level, pan;
        juce::Label pitch;
    };
    std::array<Voice, 4> voice;
    juce::Rectangle<int> topArea, helpArea, dblArea;
    std::array<juce::Rectangle<int>, 4> voiceArea;
    bool lastMidiSrc = false;
};

} // namespace polytune::live
