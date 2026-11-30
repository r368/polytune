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
    g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
    g.drawFittedText (b.getButtonText(), b.getLocalBounds().reduced (4, 0), juce::Justification::centred, 1);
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

    // Continuous lines (not dots): one input line and one corrected line per voice slot.
    // A line breaks only where the voice stops (unvoiced) or jumps to a different note.
    for (int pass = 0; pass < 2; ++pass)
        for (int v = 0; v < PolyTuneProcessor::kMaxMeter; ++v)
        {
            juce::Path path;
            bool down = false;
            float lastM = 0.0f;
            for (int i = 0; i < kHistory; ++i)
            {
                const auto& f = history[(size_t) ((writePos + i) % kHistory)];
                const float m = v < f.n ? (pass == 0 ? f.det[v] : f.tgt[v]) : std::numeric_limits<float>::quiet_NaN();
                if (! std::isfinite (m)) { down = false; continue; }
                const float x = x0 + dx * (float) i, y = yFor (m);
                if (! down || std::abs (m - lastM) > 2.0f) { path.startNewSubPath (x, y); path.lineTo (x + 0.01f, y); }
                else path.lineTo (x, y);
                down = true;
                lastM = m;
            }
            if (path.isEmpty()) continue;
            if (pass == 0)
            {
                g.setColour (colours::dim.withAlpha (0.55f));
                g.strokePath (path, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            else
            {
                const auto c = v % 2 == 0 ? colours::accent : colours::accent2;
                g.setColour (c.withAlpha (0.25f));
                g.strokePath (path, juce::PathStrokeType (6.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
                g.setColour (c);
                g.strokePath (path, juce::PathStrokeType (2.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
        }

    g.setColour (colours::dim);
    g.setFont (juce::FontOptions (11.0f));
    g.drawText ("grey line = what you sang    coloured line = corrected pitch", area.reduced (10.0f, 6.0f),
                juce::Justification::topRight);
}

//==============================================================================
NoteStrip::NoteStrip (PolyTuneProcessor& p) : proc (p) { startTimerHz (15); }

void NoteStrip::paint (juce::Graphics& g)
{
    const auto mask = proc.currentMask();
    const auto byp = proc.currentBypass();
    const float w = (float) getWidth() / 12.0f;
    for (int i = 0; i < 12; ++i)
    {
        auto r = juce::Rectangle<float> (w * (float) i, 0.0f, w, (float) getHeight()).reduced (2.0f);
        const bool black = kNoteNames[i].containsChar ('#');
        bool held = false;
        for (int n = i; n < 128; n += 12) held |= proc.midiHeldForGui[(size_t) n].load (std::memory_order_relaxed);

        const bool on = mask[(size_t) i], bypass = byp[(size_t) i];
        g.setColour (on ? colours::accent.withAlpha (black ? 0.55f : 0.8f)
                        : bypass ? colours::dim.withAlpha (0.35f)
                                 : (black ? colours::bg : colours::panelHi));
        g.fillRoundedRectangle (r, 5.0f);
        if (held)
        {
            g.setColour (colours::accent2);
            g.drawRoundedRectangle (r, 5.0f, 2.0f);
        }
        g.setColour (on ? colours::bg : colours::dim);
        g.setFont (juce::FontOptions (13.0f, juce::Font::bold));
        g.drawText (kNoteNames[i] + (bypass ? juce::String (" (BYP)") : juce::String()), r, juce::Justification::centred);
    }
}

void NoteStrip::mouseDown (const juce::MouseEvent& e)
{
    const int i = juce::jlimit (0, 11, (int) (e.position.x / ((float) getWidth() / 12.0f)));
    auto mask = proc.currentMask();
    const bool wantBypass = e.mods.isPopupMenu() || e.mods.isAltDown();

    if (wantBypass)
    {
        // Right-click / Alt-click: Bypass (sung pitch near this note passes uncorrected).
        if (mask[(size_t) i]) mask[(size_t) i] = false;
        if (auto* b = proc.apvts.getParameter ("bypass" + juce::String (i)))
            b->setValueNotifyingHost (b->getValue() > 0.5f && ! proc.currentMask()[(size_t) i] ? 0.0f : 1.0f);
    }
    else
    {
        mask[(size_t) i] = ! mask[(size_t) i];
        if (auto* b = proc.apvts.getParameter ("bypass" + juce::String (i)))
            b->setValueNotifyingHost (0.0f);   // plain click: On <-> Remove
    }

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

    addCombo (inputTypeBox, inputTypeAtt, "inputType");
    addCombo (vibShapeBox, vibShapeAtt, "vibShape");
    vibShapeLabel.setText ("SHAPE", juce::dontSendNotification);
    vibShapeLabel.setJustificationType (juce::Justification::centred);
    vibShapeLabel.setFont (juce::FontOptions (11.0f, juce::Font::bold));
    addAndMakeVisible (vibShapeLabel);
    inputTypeBox.setTooltip ("Input Type: sets the pitch detection range for the voice or instrument");

    addKnob (retune, "retune", "RETUNE SPEED");
    addKnob (humanize, "humanize", "HUMANIZE");
    addKnob (flexTune, "flexTune", "FLEX-TUNE");
    addKnob (naturalVibrato, "naturalVibrato", "NATURAL VIB");
    addKnob (amount, "amount", "AMOUNT");
    addKnob (tolerance, "tolerance", "TOLERANCE");
    addKnob (scaleDetune, "scaleDetune", "SCALE DETUNE");
    addKnob (transpose, "transpose", "TRANSPOSE");
    addKnob (formantShift, "formantShift", "FORMANT");
    addKnob (throat, "throat", "THROAT");
    addKnob (sensitivity, "sensitivity", "TRACKING");
    addKnob (lowHz, "lowHz", "LOWEST");
    addKnob (highHz, "highHz", "HIGHEST");
    addKnob (voices, "voices", "VOICES");
    addKnob (a4, "a4", "A4 REF");
    addKnob (mix, "mix", "MIX");
    addKnob (output, "output", "OUTPUT");
    addKnob (vibRate, "vibRate", "RATE");
    addKnob (vibDepth, "vibDepth", "DEPTH");
    addKnob (vibDelay, "vibDelay", "DELAY");
    addKnob (vibOnset, "vibOnset", "ONSET");
    addKnob (vibVariation, "vibVariation", "VARIATION");
    addKnob (vibAmp, "vibAmp", "AMPLITUDE");

    addToggle (formantBtn, formantAtt, "formant", "KEEP FORMANTS");
    addToggle (midiBtn, midiAtt, "midiTargets", "MIDI TARGETS");
    addToggle (anyOctaveBtn, anyOctaveAtt, "midiAnyOctave", "ANY OCTAVE");
    addToggle (clipGuardBtn, clipGuardAtt, "clipGuard", "CLIP GUARD");
    addToggle (learnBtn, learnAtt, "learnMidi", "LEARN MIDI");
    noteStrip.setTooltip ("Click: note On / Remove.  Right-click or Alt-click: Bypass (left as sung).");

    static const SpeedPreset presets[kNumSpeedPresets] {
        { "ROBOT 0", 0.0f }, { "FAST 10", 10.0f }, { "MEDIUM 40", 40.0f }, { "NATURAL 100", 100.0f }, { "SLOW 250", 250.0f } };
    for (int i = 0; i < kNumSpeedPresets; ++i)
    {
        auto& b = speedButtons[(size_t) i];
        b.setButtonText (presets[i].name);
        b.setColour (juce::TextButton::buttonColourId, colours::panelHi);
        b.setColour (juce::TextButton::buttonOnColourId, colours::accent.withAlpha (0.3f));
        b.setColour (juce::TextButton::textColourOnId, colours::accent);
        b.setColour (juce::TextButton::textColourOffId, colours::text);
        b.setTooltip ("Set Retune Speed to " + juce::String (presets[i].ms, 0) + " ms");
        const float ms = presets[i].ms;
        b.onClick = [this, ms]
        {
            if (auto* prm = proc.apvts.getParameter ("retune"))
            {
                prm->beginChangeGesture();
                prm->setValueNotifyingHost (prm->convertTo0to1 (ms));
                prm->endChangeGesture();
            }
            refreshSpeedButtons();
        };
        addAndMakeVisible (b);
    }
    speedTimer.fn = [this] { refreshSpeedButtons(); };
    refreshSpeedButtons();
    speedTimer.startTimerHz (10);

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
    setResizeLimits (1080, 680, 2400, 1600);
    setSize (1120, 760);
}

PolyTuneEditor::~PolyTuneEditor() { speedTimer.stopTimer(); setLookAndFeel (nullptr); }

void PolyTuneEditor::refreshSpeedButtons()
{
    static const float ms[kNumSpeedPresets] { 0.0f, 10.0f, 40.0f, 100.0f, 250.0f };
    const float cur = proc.apvts.getRawParameterValue ("retune")->load();
    for (int i = 0; i < kNumSpeedPresets; ++i)
        speedButtons[(size_t) i].setToggleState (std::abs (cur - ms[i]) < 0.6f, juce::dontSendNotification);
    // Lowest / Highest only apply to the "Wide (Any Range)" input type.
    const bool wide = proc.apvts.getRawParameterValue ("inputType")->load() < 0.5f;
    for (auto* k : { &lowHz, &highHz }) { k->slider.setEnabled (wide); k->label.setEnabled (wide); k->slider.setAlpha (wide ? 1.0f : 0.4f); }
}

std::vector<PolyTuneEditor::Knob*> PolyTuneEditor::allKnobs()
{
    return { &retune, &humanize, &flexTune, &naturalVibrato, &amount, &tolerance, &scaleDetune, &transpose,
             &formantShift, &throat, &sensitivity, &lowHz, &highHz, &voices, &a4, &mix, &output,
             &vibRate, &vibDepth, &vibDelay, &vibOnset, &vibVariation, &vibAmp };
}

void PolyTuneEditor::addKnob (Knob& k, const juce::String& paramId, const juce::String& name)
{
    k.slider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
    k.slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 74, 15);
    if (auto* prm = proc.apvts.getParameter (paramId)) k.slider.setTooltip (prm->getName (64));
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

    if (! notesVisible)
    {
        static const char* titles[3] { "CORRECTION", "TONE  /  TRACKING  /  OUTPUT", "CREATE VIBRATO" };
        for (int i = 0; i < 3; ++i)
        {
            auto r = rowArea[i].toFloat();
            if (r.isEmpty()) continue;
            g.setColour (colours::panel);
            g.fillRoundedRectangle (r, 8.0f);
            g.setColour (colours::accent.withAlpha (0.8f));
            g.setFont (juce::FontOptions (10.0f, juce::Font::bold));
            g.drawText (titles[i], r.reduced (10.0f, 3.0f).removeFromTop (12.0f), juce::Justification::topLeft);
        }
    }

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
    repaint();
}

void PolyTuneEditor::resized()
{
    auto area = getLocalBounds().reduced (16, 0);
    auto header = area.removeFromTop (54);
    header.removeFromLeft (160);
    auto place = [&header] (juce::Component& c, int w) { c.setBounds (header.removeFromLeft (w).reduced (3, 12)); };
    {
        auto tabs = header.removeFromRight (240);
        notesTab.setBounds (tabs.removeFromRight (120).reduced (3, 11));
        autoTab.setBounds (tabs.removeFromRight (120).reduced (3, 11));
    }
    const float hw = (float) header.getWidth() / 640.0f; // share what's left between the boxes
    place (modeBox, (int) (140 * hw));
    place (keyBox, (int) (70 * hw));
    place (scaleBox, (int) (150 * hw));
    place (qualityBox, (int) (130 * hw));
    place (inputTypeBox, (int) (150 * hw));

    const bool a = ! notesVisible;
    for (juce::Component* c : { (juce::Component*) &display, (juce::Component*) &noteStrip, (juce::Component*) &formantBtn,
                                (juce::Component*) &midiBtn, (juce::Component*) &anyOctaveBtn, (juce::Component*) &clipGuardBtn, (juce::Component*) &learnBtn,
                                (juce::Component*) &vibShapeBox, (juce::Component*) &vibShapeLabel })
        c->setVisible (a);
    for (auto& b : speedButtons) b.setVisible (a);
    for (auto* k : allKnobs())
    {
        k->slider.setVisible (a);
        k->label.setVisible (a);
    }
    notesPanel.setVisible (notesVisible);
    if (notesVisible)
    {
        for (auto& r : rowArea) r = {};
        auto rest = area;
        rest.removeFromBottom (18);
        notesPanel.setBounds (rest);
        return;
    }

    area.removeFromBottom (18);
    rowArea[2] = area.removeFromBottom (104).reduced (0, 3);
    rowArea[1] = area.removeFromBottom (104).reduced (0, 3);
    rowArea[0] = area.removeFromBottom (104).reduced (0, 3);
    auto toggles = area.removeFromBottom (38).reduced (0, 5);
    auto strip = area.removeFromBottom (38).reduced (0, 4);
    display.setBounds (area.reduced (0, 6));
    noteStrip.setBounds (strip);

    // Toggles on the left, retune speed presets on the right.
    auto left = toggles.removeFromLeft (toggles.getWidth() / 2);
    const int tw = left.getWidth() / 5;
    formantBtn.setBounds (left.removeFromLeft (tw).reduced (3, 0));
    midiBtn.setBounds (left.removeFromLeft (tw).reduced (3, 0));
    anyOctaveBtn.setBounds (left.removeFromLeft (tw).reduced (3, 0));
    learnBtn.setBounds (left.removeFromLeft (tw).reduced (3, 0));
    clipGuardBtn.setBounds (left.reduced (3, 0));
    toggles.removeFromLeft (10);
    const int sw = toggles.getWidth() / kNumSpeedPresets;
    for (auto& b : speedButtons) b.setBounds (toggles.removeFromLeft (sw).reduced (3, 0));

    auto layoutRow = [] (juce::Rectangle<int> row, std::initializer_list<juce::Component*> cells, std::vector<Knob*> ks)
    {
        row = row.reduced (8, 0);
        row.removeFromTop (15);
        const int n = (int) cells.size() + (int) ks.size();
        const int w = row.getWidth() / n;
        for (auto* c : cells) { auto cell = row.removeFromLeft (w).reduced (6, 0); c->setBounds (cell); }
        for (auto* k : ks)
        {
            auto cell = row.removeFromLeft (w).reduced (3, 0);
            k->label.setBounds (cell.removeFromTop (14));
            k->slider.setBounds (cell);
        }
    };
    layoutRow (rowArea[0], {}, { &retune, &humanize, &flexTune, &naturalVibrato, &amount, &tolerance, &scaleDetune, &transpose });
    layoutRow (rowArea[1], {}, { &formantShift, &throat, &sensitivity, &lowHz, &highHz, &voices, &a4, &mix, &output });
    {
        // Vibrato row: shape selector first, then the knobs.
        auto row = rowArea[2].reduced (8, 0);
        row.removeFromTop (15);
        const int w = row.getWidth() / 7;
        auto cell = row.removeFromLeft (w).reduced (6, 0);
        vibShapeLabel.setBounds (cell.removeFromTop (14));
        vibShapeBox.setBounds (cell.withSizeKeepingCentre (cell.getWidth(), 28));
        for (auto* k : { &vibRate, &vibDepth, &vibDelay, &vibOnset, &vibVariation, &vibAmp })
        {
            auto c = row.removeFromLeft (w).reduced (3, 0);
            k->label.setBounds (c.removeFromTop (14));
            k->slider.setBounds (c);
        }
    }
    repaint();
}
