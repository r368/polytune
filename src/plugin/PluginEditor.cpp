#include "PluginEditor.h"

#include "Theme.h"

static const juce::StringArray kNoteNames { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };

//==============================================================================
PolyTuneLookAndFeel::PolyTuneLookAndFeel()
{
    setColour (juce::Slider::textBoxTextColourId, colours::text);
    setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
    setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
    setColour (juce::Slider::textBoxHighlightColourId, colours::accent.withAlpha (0.3f));
    setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
    setColour (juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
    setColour (juce::TextEditor::backgroundColourId, colours::panelHi);
    setColour (juce::Label::textColourId, colours::dim);
    setColour (juce::ComboBox::backgroundColourId, colours::panelHi);
    setColour (juce::ComboBox::textColourId, colours::text);
    setColour (juce::ComboBox::outlineColourId, juce::Colours::transparentBlack);
    setColour (juce::ComboBox::arrowColourId, colours::accent);
    setColour (juce::PopupMenu::backgroundColourId, colours::panel);
    setColour (juce::PopupMenu::textColourId, colours::text);
    setColour (juce::PopupMenu::highlightedBackgroundColourId, colours::accent.withAlpha (0.25f));
    setColour (juce::ToggleButton::textColourId, colours::text);
}

void PolyTuneLookAndFeel::drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                                            float startAngle, float endAngle, juce::Slider&)
{
    auto bounds = juce::Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (4.0f);
    const float r = juce::jmin (bounds.getWidth(), bounds.getHeight()) * 0.5f;
    const auto c = bounds.getCentre();
    const float angle = startAngle + pos * (endAngle - startAngle);
    const float thick = juce::jmax (2.5f, r * 0.14f);

    juce::Path track;
    track.addCentredArc (c.x, c.y, r - thick, r - thick, 0.0f, startAngle, endAngle, true);
    g.setColour (colours::panelHi);
    g.strokePath (track, juce::PathStrokeType (thick, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

    juce::Path value;
    value.addCentredArc (c.x, c.y, r - thick, r - thick, 0.0f, startAngle, angle, true);
    g.setGradientFill (juce::ColourGradient (colours::accent, c.x - r, c.y, colours::accent2, c.x + r, c.y, false));
    g.strokePath (value, juce::PathStrokeType (thick, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

    const float inner = r - thick * 2.2f;
    g.setColour (colours::panel.brighter (0.15f));
    g.fillEllipse (c.x - inner, c.y - inner, inner * 2.0f, inner * 2.0f);

    juce::Path pointer;
    pointer.addRoundedRectangle (-1.5f, -inner, 3.0f, inner * 0.55f, 1.5f);
    g.setColour (colours::text);
    g.fillPath (pointer, juce::AffineTransform::rotation (angle).translated (c.x, c.y));
}

void PolyTuneLookAndFeel::drawToggleButton (juce::Graphics& g, juce::ToggleButton& b, bool highlighted, bool)
{
    auto r = b.getLocalBounds().toFloat().reduced (1.0f);
    const bool on = b.getToggleState();
    g.setColour (on ? colours::accent.withAlpha (0.2f) : colours::panelHi);
    g.fillRoundedRectangle (r, 6.0f);
    g.setColour (on ? colours::accent : (highlighted ? colours::dim : colours::panelHi.brighter (0.2f)));
    g.drawRoundedRectangle (r, 6.0f, 1.2f);
    g.setColour (on ? colours::accent : colours::text);
    g.setFont (juce::FontOptions (13.0f, juce::Font::bold));
    g.drawFittedText (b.getButtonText(), b.getLocalBounds(), juce::Justification::centred, 1);
}

//==============================================================================
PitchDisplay::PitchDisplay (PolyTuneProcessor& p) : proc (p)
{
    startTimerHz (30);
}

void PitchDisplay::timerCallback()
{
    auto& f = history[(size_t) writePos];
    f.n = juce::jlimit (0, PolyTuneProcessor::kMaxMeter, proc.meterCount.load (std::memory_order_acquire));
    float sum = 0.0f; int cnt = 0;
    for (int i = 0; i < f.n; ++i)
    {
        f.det[i] = proc.meterDetected[(size_t) i].load (std::memory_order_relaxed);
        f.tgt[i] = proc.meterTarget[(size_t) i].load (std::memory_order_relaxed);
        if (std::isfinite (f.det[i])) { sum += f.det[i]; ++cnt; }
    }
    if (cnt > 0) viewCentre += 0.05f * (sum / (float) cnt - viewCentre);
    writePos = (writePos + 1) % kHistory;
    repaint();
}

void PitchDisplay::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().toFloat();
    g.setColour (colours::panel);
    g.fillRoundedRectangle (area, 10.0f);

    const float range = 24.0f; // two octaves visible
    const float lo = viewCentre - range * 0.5f;
    auto yFor = [&] (float midi) { return area.getBottom() - (midi - lo) / range * area.getHeight(); };

    const auto mask = proc.currentMask();
    g.setFont (juce::FontOptions (10.0f));
    for (int n = (int) std::floor (lo); n <= (int) std::ceil (lo + range); ++n)
    {
        const float y = yFor ((float) n);
        if (y < area.getY() || y > area.getBottom()) continue;
        const int pc = ((n % 12) + 12) % 12;
        const bool inScale = mask[(size_t) pc];
        g.setColour (inScale ? colours::panelHi.brighter (0.15f) : colours::panelHi.withAlpha (0.35f));
        g.drawHorizontalLine ((int) y, area.getX() + 34.0f, area.getRight() - 6.0f);
        if (inScale)
        {
            g.setColour (colours::dim);
            g.drawText (kNoteNames[pc] + juce::String (n / 12 - 1), juce::Rectangle<float> (area.getX() + 4.0f, y - 6.0f, 30.0f, 12.0f),
                        juce::Justification::centredLeft);
        }
    }

    const float x0 = area.getX() + 36.0f, x1 = area.getRight() - 6.0f;
    const float dx = (x1 - x0) / (float) (kHistory - 1);
    for (int i = 0; i < kHistory; ++i)
    {
        const auto& f = history[(size_t) ((writePos + i) % kHistory)];
        const float x = x0 + dx * (float) i;
        for (int v = 0; v < f.n; ++v)
        {
            if (std::isfinite (f.det[v]))
            {
                g.setColour (colours::dim.withAlpha (0.6f));
                g.fillEllipse (x - 1.5f, yFor (f.det[v]) - 1.5f, 3.0f, 3.0f);
            }
            if (std::isfinite (f.tgt[v]))
            {
                g.setColour (v % 2 == 0 ? colours::accent : colours::accent2);
                g.fillEllipse (x - 2.0f, yFor (f.tgt[v]) - 2.0f, 4.0f, 4.0f);
            }
        }
    }

    g.setColour (colours::dim);
    g.setFont (juce::FontOptions (11.0f));
    g.drawText ("grey = input pitch    colour = corrected pitch", area.reduced (10.0f, 6.0f),
                juce::Justification::topRight);
}

//==============================================================================
NoteStrip::NoteStrip (PolyTuneProcessor& p) : proc (p) { startTimerHz (15); }

void NoteStrip::paint (juce::Graphics& g)
{
    const auto mask = proc.currentMask();
    const float w = (float) getWidth() / 12.0f;
    for (int i = 0; i < 12; ++i)
    {
        auto r = juce::Rectangle<float> (w * (float) i, 0.0f, w, (float) getHeight()).reduced (2.0f);
        const bool black = kNoteNames[i].containsChar ('#');
        bool held = false;
        for (int n = i; n < 128; n += 12) held |= proc.midiHeldForGui[(size_t) n].load (std::memory_order_relaxed);

        g.setColour (mask[(size_t) i] ? colours::accent.withAlpha (black ? 0.55f : 0.8f)
                                      : (black ? colours::bg : colours::panelHi));
        g.fillRoundedRectangle (r, 5.0f);
        if (held)
        {
            g.setColour (colours::accent2);
            g.drawRoundedRectangle (r, 5.0f, 2.0f);
        }
        g.setColour (mask[(size_t) i] ? colours::bg : colours::dim);
        g.setFont (juce::FontOptions (13.0f, juce::Font::bold));
        g.drawText (kNoteNames[i], r, juce::Justification::centred);
    }
}

void NoteStrip::mouseDown (const juce::MouseEvent& e)
{
    const int i = juce::jlimit (0, 11, (int) (e.position.x / ((float) getWidth() / 12.0f)));
    auto mask = proc.currentMask();
    mask[(size_t) i] = ! mask[(size_t) i];

    for (int n = 0; n < 12; ++n)
        if (auto* p = proc.apvts.getParameter ("note" + juce::String (n)))
            p->setValueNotifyingHost (mask[(size_t) n] ? 1.0f : 0.0f);

    if (auto* s = proc.apvts.getParameter ("scale"))
        s->setValueNotifyingHost (s->convertTo0to1 ((float) (PolyTuneProcessor::scaleNames().size() - 1)));
    repaint();
}

//==============================================================================
PolyTuneEditor::PolyTuneEditor (PolyTuneProcessor& p)
    : AudioProcessorEditor (&p), proc (p), display (p), noteStrip (p), notesPanel (p)
{
    setLookAndFeel (&lnf);

    addCombo (modeBox, modeAtt, "mode");
    addCombo (keyBox, keyAtt, "key");
    addCombo (scaleBox, scaleAtt, "scale");
    addCombo (qualityBox, qualityAtt, "quality");

    addKnob (retune, "retune", "RETUNE");
    addKnob (amount, "amount", "AMOUNT");
    addKnob (humanize, "humanize", "HUMANIZE");
    addKnob (transpose, "transpose", "TRANSPOSE");
    addKnob (formantShift, "formantShift", "FORMANT");
    addKnob (sensitivity, "sensitivity", "SENSITIVITY");
    addKnob (lowHz, "lowHz", "LOWEST");
    addKnob (highHz, "highHz", "HIGHEST");
    addKnob (voices, "voices", "VOICES");
    addKnob (a4, "a4", "A4 REF");
    addKnob (mix, "mix", "MIX");
    addKnob (output, "output", "OUTPUT");

    addToggle (formantBtn, formantAtt, "formant", "KEEP FORMANTS");
    addToggle (midiBtn, midiAtt, "midiTargets", "MIDI TARGETS");
    addToggle (anyOctaveBtn, anyOctaveAtt, "midiAnyOctave", "ANY OCTAVE");

    addAndMakeVisible (display);
    addAndMakeVisible (noteStrip);
    addChildComponent (notesPanel);

    for (auto* b : { &autoTab, &notesTab })
    {
        b->setRadioGroupId (1);
        b->setClickingTogglesState (true);
        b->setColour (juce::TextButton::buttonColourId, colours::panelHi);
        b->setColour (juce::TextButton::buttonOnColourId, colours::accent.withAlpha (0.3f));
        b->setColour (juce::TextButton::textColourOnId, colours::accent);
        b->setColour (juce::TextButton::textColourOffId, colours::text);
        addAndMakeVisible (*b);
    }
    autoTab.setToggleState (true, juce::dontSendNotification);
    autoTab.onClick = [this] { showNotes (false); };
    notesTab.onClick = [this] { showNotes (true); };

    setResizable (true, true);
    setResizeLimits (1040, 600, 2400, 1600);
    setSize (1100, 700);
}

PolyTuneEditor::~PolyTuneEditor() { setLookAndFeel (nullptr); }

void PolyTuneEditor::addKnob (Knob& k, const juce::String& paramId, const juce::String& name)
{
    k.slider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
    k.slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 70, 16);
    k.slider.setPopupDisplayEnabled (false, false, nullptr);
    addAndMakeVisible (k.slider);
    k.label.setText (name, juce::dontSendNotification);
    k.label.setJustificationType (juce::Justification::centred);
    k.label.setFont (juce::FontOptions (11.0f, juce::Font::bold));
    addAndMakeVisible (k.label);
    k.attachment = std::make_unique<SliderAttachment> (proc.apvts, paramId, k.slider);
}

void PolyTuneEditor::addCombo (juce::ComboBox& c, std::unique_ptr<ComboAttachment>& a, const juce::String& paramId)
{
    if (auto* param = dynamic_cast<juce::AudioParameterChoice*> (proc.apvts.getParameter (paramId)))
        c.addItemList (param->choices, 1);
    addAndMakeVisible (c);
    a = std::make_unique<ComboAttachment> (proc.apvts, paramId, c);
}

void PolyTuneEditor::addToggle (juce::ToggleButton& b, std::unique_ptr<ButtonAttachment>& a,
                                const juce::String& paramId, const juce::String& text)
{
    b.setButtonText (text);
    addAndMakeVisible (b);
    a = std::make_unique<ButtonAttachment> (proc.apvts, paramId, b);
}

void PolyTuneEditor::paint (juce::Graphics& g)
{
    g.fillAll (colours::bg);
    auto header = getLocalBounds().removeFromTop (54).reduced (16, 0);
    g.setFont (juce::FontOptions (24.0f, juce::Font::bold));
    g.setGradientFill (juce::ColourGradient (colours::accent, (float) header.getX(), 0.0f,
                                             colours::accent2, (float) header.getX() + 150.0f, 0.0f, false));
    g.drawText ("POLYTUNE", header.removeFromLeft (160), juce::Justification::centredLeft);

    g.setColour (colours::dim);
    g.setFont (juce::FontOptions (11.0f));
    const int lat = proc.getLatencySamples();
    g.drawText ("latency " + juce::String (lat) + " smp", getLocalBounds().removeFromBottom (18).reduced (16, 0),
                juce::Justification::centredRight);
}

void PolyTuneEditor::showNotes (bool show)
{
    notesVisible = show;
    resized();
}

void PolyTuneEditor::resized()
{
    auto area = getLocalBounds().reduced (16, 0);
    auto header = area.removeFromTop (54);
    header.removeFromLeft (170);
    auto place = [&header] (juce::Component& c, int w) { c.setBounds (header.removeFromLeft (w).reduced (4, 12)); };
    place (modeBox, 150);
    place (keyBox, 70);
    place (scaleBox, 160);
    place (qualityBox, 130);
    {
        auto tabs = header.removeFromRight (250);
        notesTab.setBounds (tabs.removeFromRight (125).reduced (3, 11));
        autoTab.setBounds (tabs.removeFromRight (125).reduced (3, 11));
    }

    for (juce::Component* c : { (juce::Component*) &display, (juce::Component*) &noteStrip, (juce::Component*) &formantBtn,
                                (juce::Component*) &midiBtn, (juce::Component*) &anyOctaveBtn })
        c->setVisible (! notesVisible);
    for (auto* k : { &retune, &amount, &humanize, &transpose, &formantShift, &mix,
                     &sensitivity, &lowHz, &highHz, &voices, &a4, &output })
    {
        k->slider.setVisible (! notesVisible);
        k->label.setVisible (! notesVisible);
    }
    notesPanel.setVisible (notesVisible);
    if (notesVisible)
    {
        auto rest = area;
        rest.removeFromBottom (18);
        notesPanel.setBounds (rest);
        return;
    }

    area.removeFromBottom (18);
    auto knobs2 = area.removeFromBottom (110);
    auto knobs1 = area.removeFromBottom (110);
    auto toggles = area.removeFromBottom (40).reduced (0, 6);
    auto strip = area.removeFromBottom (40).reduced (0, 4);
    display.setBounds (area.reduced (0, 6));
    noteStrip.setBounds (strip);

    const int tw = toggles.getWidth() / 3;
    formantBtn.setBounds (toggles.removeFromLeft (tw).reduced (4, 0));
    midiBtn.setBounds (toggles.removeFromLeft (tw).reduced (4, 0));
    anyOctaveBtn.setBounds (toggles.reduced (4, 0));

    auto layoutRow = [] (juce::Rectangle<int> row, std::initializer_list<Knob*> ks)
    {
        const int w = row.getWidth() / (int) ks.size();
        for (auto* k : ks)
        {
            auto cell = row.removeFromLeft (w).reduced (4, 2);
            k->label.setBounds (cell.removeFromTop (16));
            k->slider.setBounds (cell);
        }
    };
    layoutRow (knobs1, { &retune, &amount, &humanize, &transpose, &formantShift, &mix });
    layoutRow (knobs2, { &sensitivity, &lowHz, &highHz, &voices, &a4, &output });
}
