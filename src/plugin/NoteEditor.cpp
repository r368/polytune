#include "NoteEditor.h"
#include "Theme.h"

using polytune::notes::Note;
using polytune::notes::NoteState;

//==============================================================================
PianoRoll::PianoRoll (PolyTuneProcessor& p) : proc (p)
{
    setWantsKeyboardFocus (true);
    startTimerHz (30);
}

float PianoRoll::xForTime (double t) const   { return keysW + (float) ((t - viewStart) * pxPerSec); }
double PianoRoll::timeForX (float x) const   { return viewStart + (double) (x - keysW) / pxPerSec; }
float PianoRoll::yForMidi (float m) const    { return 18.0f + (midiTop - m) * pxPerSemi; }
float PianoRoll::midiForY (float y) const    { return midiTop - (y - 18.0f) / pxPerSemi; }

juce::Rectangle<float> PianoRoll::noteRect (const Note& n) const
{
    const float pitch = n.state == NoteState::Manual ? n.editedPitch : n.originalCentre;
    const float x0 = xForTime (n.start), x1 = xForTime (n.end);
    const float h = pxPerSemi * 0.8f;
    return { x0, yForMidi (pitch) - h * 0.5f, juce::jmax (2.0f, x1 - x0), h };
}

uint32_t PianoRoll::noteAt (juce::Point<float> pt) const
{
    // Caller holds the session lock.
    const auto& notes = proc.noteHooks.session().notes();
    for (auto it = notes.rbegin(); it != notes.rend(); ++it)
        if (noteRect (*it).expanded (0.0f, 2.0f).contains (pt))
            return it->id;
    return 0;
}

float PianoRoll::snapPitch (float midi) const
{
    if (! snapToScale) return std::round (midi);
    polytune::TunerParams tp;
    tp.pitchClassMask = proc.currentMask();
    tp.amount = 1.0f;
    const float t = polytune::targetMidiFor (midi, tp);
    return std::isfinite (t) ? std::round (t) : std::round (midi);
}

float PianoRoll::selectionFlatten() const
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    float sum = 0.0f; int n = 0;
    for (auto id : selection)
        if (auto* note = proc.noteHooks.session().findNote (id)) { sum += note->flatten; ++n; }
    return n > 0 ? sum / (float) n : 0.0f;
}

template <typename Fn>
void PianoRoll::editSelection (Fn&& fn)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<uint32_t> ids (selection.begin(), selection.end());
        if (ids.empty())
            for (auto& n : s.notes()) ids.push_back (n.id);   // nothing selected = act on everything
        for (auto id : ids)
            if (auto* n = s.findNote (id)) fn (s, *n);
        s.publish();
    }
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}

void PianoRoll::transposeSelection (float semis)
{
    editSelection ([semis] (auto& s, const Note& n)
    {
        const float base = n.state == NoteState::Manual ? n.editedPitch : std::round (n.originalCentre);
        s.setEditedPitch (n.id, base + semis);
    });
}

void PianoRoll::snapSelectionToScale()
{
    editSelection ([this] (auto& s, const Note& n) { s.setEditedPitch (n.id, snapPitch (n.originalCentre)); });
}

void PianoRoll::setFlattenSelection (float amount)
{
    editSelection ([this, amount] (auto& s, const Note& n)
    {
        if (n.state != NoteState::Manual) s.setEditedPitch (n.id, snapPitch (n.originalCentre));
        s.setFlatten (n.id, amount);
    });
}

void PianoRoll::toggleBypassSelection()
{
    editSelection ([] (auto& s, const Note& n)
    {
        s.setState (n.id, n.state == NoteState::Bypass ? NoteState::Auto : NoteState::Bypass);
    });
}

void PianoRoll::resetSelection()
{
    editSelection ([] (auto& s, const Note& n) { s.resetNote (n.id); });
}

void PianoRoll::mergeSelection()
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<const Note*> sel;
        for (auto id : selection) if (auto* n = s.findNote (id)) sel.push_back (n);
        std::sort (sel.begin(), sel.end(), [] (auto* a, auto* b) { return a->start < b->start; });
        if (sel.size() >= 2)
        {
            uint32_t keep = sel[0]->id;
            std::vector<uint32_t> rest;
            for (size_t i = 1; i < sel.size(); ++i) rest.push_back (sel[i]->id);
            for (auto id : rest) s.merge (keep, id);
            selection = { keep };
            s.publish();
        }
    }
    repaint();
}

void PianoRoll::selectAll()
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    selection.clear();
    for (auto& n : proc.noteHooks.session().notes()) selection.insert (n.id);
    repaint();
}

void PianoRoll::clearAll()
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        proc.noteHooks.session().clear();
        proc.noteHooks.session().publish();
    }
    selection.clear();
    repaint();
}

void PianoRoll::zoomToFit()
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    const auto& notes = proc.noteHooks.session().notes();
    if (notes.empty()) return;
    double t0 = 1e9, t1 = -1e9; float lo = 200, hi = -200;
    for (auto& n : notes)
    {
        t0 = std::min (t0, n.start); t1 = std::max (t1, n.end);
        lo = std::min (lo, std::min (n.originalCentre, n.editedPitch));
        hi = std::max (hi, std::max (n.originalCentre, n.editedPitch));
    }
    const float w = (float) getWidth() - keysW, h = (float) getHeight() - 18.0f;
    pxPerSec = juce::jlimit (5.0, 2000.0, (double) w / juce::jmax (0.5, t1 - t0) * 0.95);
    viewStart = t0 - (double) w * 0.025 / pxPerSec;
    pxPerSemi = juce::jlimit (5.0f, 40.0f, h / juce::jmax (6.0f, hi - lo + 4.0f));
    midiTop = hi + 2.0f + (h / pxPerSemi - (hi - lo + 4.0f)) * 0.5f;
    repaint();
}

void PianoRoll::timerCallback()
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        if (s.revision() != lastRevision)
        {
            lastRevision = s.revision();
            for (auto it = selection.begin(); it != selection.end();)
                it = s.findNote (*it) ? std::next (it) : selection.erase (it);
            changed = true;
        }
    }

    if (followPlayhead && proc.transportPlaying.load())
    {
        const double ph = proc.playheadSeconds.load();
        const double span = (double) (getWidth() - keysW) / pxPerSec;
        if (ph < viewStart || ph > viewStart + span * 0.85) viewStart = ph - span * 0.1;
        changed = true;
    }
    if (changed || proc.noteHooks.captureArmed.load()) repaint();
}

void PianoRoll::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().toFloat();
    g.setColour (colours::panel);
    g.fillRoundedRectangle (area, 8.0f);

    const auto mask = proc.currentMask();
    const float rollTop = 18.0f;

    // Pitch lanes
    const int topNote = (int) std::ceil (midiTop);
    const int botNote = (int) std::floor (midiForY (area.getBottom()));
    for (int n = botNote; n <= topNote; ++n)
    {
        const float y0 = yForMidi ((float) n + 0.5f), y1 = yForMidi ((float) n - 0.5f);
        const int pc = ((n % 12) + 12) % 12;
        const bool black = noteNameList()[pc].containsChar ('#');
        g.setColour (mask[(size_t) pc] ? colours::panelHi.withAlpha (0.55f)
                                       : colours::bg.withAlpha (black ? 0.55f : 0.3f));
        g.fillRect (keysW, juce::jmax (rollTop, y0), area.getWidth() - keysW, y1 - y0);
        if (pc == 0)
        {
            g.setColour (colours::panelHi.brighter (0.25f));
            g.drawHorizontalLine ((int) y1, keysW, area.getRight());
        }
        // keyboard
        g.setColour (black ? colours::bg : colours::text.withAlpha (0.85f));
        g.fillRect (0.0f, juce::jmax (rollTop, y0), keysW - 2.0f, y1 - y0 - 0.5f);
        if (mask[(size_t) pc])
        {
            g.setColour (colours::accent);
            g.fillRect (keysW - 5.0f, juce::jmax (rollTop, y0), 3.0f, y1 - y0 - 0.5f);
        }
        if (pxPerSemi >= 9.0f && (pc == 0 || pxPerSemi >= 13.0f))
        {
            g.setColour (black ? colours::dim : colours::bg);
            g.setFont (juce::FontOptions (juce::jmin (11.0f, pxPerSemi - 2.0f)));
            g.drawText (noteNameList()[pc] + juce::String (n / 12 - 1),
                        juce::Rectangle<float> (3.0f, y0, keysW - 8.0f, y1 - y0), juce::Justification::centredLeft);
        }
    }

    // Time ruler
    g.setColour (colours::bg);
    g.fillRect (keysW, 0.0f, area.getWidth() - keysW, rollTop);
    const double span = (double) (area.getWidth() - keysW) / pxPerSec;
    double step = 0.1;
    for (double s : { 0.1, 0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 30.0, 60.0 }) { step = s; if (span / s < 14.0) break; }
    g.setFont (juce::FontOptions (10.0f));
    for (double t = std::floor (viewStart / step) * step; t < viewStart + span; t += step)
    {
        const float x = xForTime (t);
        if (x < keysW) continue;
        g.setColour (colours::panelHi);
        g.drawVerticalLine ((int) x, rollTop, area.getBottom());
        g.setColour (colours::dim);
        const int mins = (int) (t / 60.0);
        g.drawText (juce::String (mins) + ":" + juce::String (t - mins * 60.0, step < 1.0 ? 2 : 0).paddedLeft ('0', step < 1.0 ? 5 : 2),
                    juce::Rectangle<float> (x + 3.0f, 0.0f, 60.0f, rollTop), juce::Justification::centredLeft);
    }

    g.saveState();
    g.reduceClipRegion (juce::Rectangle<int> ((int) keysW, (int) rollTop, getWidth() - (int) keysW, getHeight() - (int) rollTop));
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const auto& s = proc.noteHooks.session();
        const double tEnd = viewStart + span;

        if (s.notes().empty())
        {
            g.setColour (colours::dim);
            g.setFont (juce::FontOptions (15.0f));
            g.drawFittedText ("Press CAPTURE, then play your track in the DAW.\n"
                              "PolyTune listens and shows each note here (chords too).\n"
                              "Drag notes up or down to override the auto-tune. Untouched notes stay auto-tuned.",
                              getLocalBounds().reduced (60, 40), juce::Justification::centred, 4);
        }

        for (const auto& n : s.notes())
        {
            if (n.end < viewStart || n.start > tEnd) continue;
            const auto r = noteRect (n);
            const bool sel = selection.count (n.id) > 0;
            const auto vc = colours::voice (n.voice);

            juce::Colour fill = vc.withAlpha (0.22f), edge = vc.withAlpha (0.55f);
            if (n.state == NoteState::Manual) { fill = vc.withAlpha (0.55f); edge = vc; }
            if (n.state == NoteState::Bypass) { fill = colours::dim.withAlpha (0.18f); edge = colours::dim; }
            g.setColour (fill);
            g.fillRoundedRectangle (r, juce::jmin (5.0f, r.getHeight() * 0.4f));
            g.setColour (sel ? colours::text : edge);
            g.drawRoundedRectangle (r, juce::jmin (5.0f, r.getHeight() * 0.4f), sel ? 2.0f : 1.0f);

            // Sung pitch curve (thin), and the corrected curve for edited notes.
            if (n.curve.size() > 1)
            {
                juce::Path sung, fixed;
                bool started = false;
                for (const auto& pt : n.curve)
                {
                    const float x = xForTime (pt.time);
                    if (! started) { sung.startNewSubPath (x, yForMidi (pt.midi)); fixed.startNewSubPath (x, yForMidi (n.mapPitch (pt.midi))); started = true; }
                    else { sung.lineTo (x, yForMidi (pt.midi)); fixed.lineTo (x, yForMidi (n.mapPitch (pt.midi))); }
                }
                g.setColour (colours::text.withAlpha (n.state == NoteState::Manual ? 0.25f : 0.6f));
                g.strokePath (sung, juce::PathStrokeType (1.0f));
                if (n.state == NoteState::Manual)
                {
                    g.setColour (colours::text);
                    g.strokePath (fixed, juce::PathStrokeType (1.6f));
                }
            }

            if (r.getWidth() > 34.0f && r.getHeight() >= 9.0f && n.state == NoteState::Manual)
            {
                const int pc = ((int) std::lround (n.editedPitch) % 12 + 12) % 12;
                g.setColour (colours::bg);
                g.setFont (juce::FontOptions (juce::jmin (11.0f, r.getHeight() - 1.0f), juce::Font::bold));
                g.drawText (noteNameList()[pc], r.reduced (4.0f, 0.0f), juce::Justification::centredLeft);
            }
        }
    }

    // Playhead
    const double ph = proc.playheadSeconds.load();
    const float px = xForTime (ph);
    g.setColour (proc.noteHooks.captureArmed.load() ? colours::accent2 : colours::text.withAlpha (0.8f));
    g.drawVerticalLine ((int) px, rollTop, area.getBottom());

    if (drag == Drag::Rubber)
    {
        g.setColour (colours::accent.withAlpha (0.15f));
        g.fillRect (rubber);
        g.setColour (colours::accent);
        g.drawRect (rubber, 1.0f);
    }
    g.restoreState();
}

void PianoRoll::mouseDown (const juce::MouseEvent& e)
{
    grabKeyboardFocus();
    dragStart = e.position;

    if (e.mods.isMiddleButtonDown() || (e.mods.isLeftButtonDown() && e.mods.isCommandDown() && e.mods.isShiftDown()))
    {
        drag = Drag::Pan; panStartTime = viewStart; panStartMidi = midiTop; return;
    }
    if (e.position.y < 18.0f) return;

    uint32_t hit;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        hit = noteAt (e.position);
    }

    if (e.mods.isPopupMenu())
    {
        if (hit != 0 && selection.count (hit) == 0) selection = { hit };
        showMenu();
        return;
    }

    if (hit != 0)
    {
        if (e.mods.isShiftDown() || e.mods.isCommandDown())
        {
            if (selection.count (hit)) selection.erase (hit); else selection.insert (hit);
        }
        else if (selection.count (hit) == 0)
            selection = { hit };

        drag = Drag::Move;
        dragOrigPitch.clear();
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        for (auto id : selection)
            if (auto* n = proc.noteHooks.session().findNote (id))
                dragOrigPitch[id] = n->state == NoteState::Manual ? n->editedPitch : n->originalCentre;
    }
    else
    {
        if (! e.mods.isShiftDown()) selection.clear();
        drag = Drag::Rubber;
        rubber = { e.position, e.position };
    }
    if (onSelectionChanged) onSelectionChanged();
    repaint();
}

void PianoRoll::mouseDrag (const juce::MouseEvent& e)
{
    if (drag == Drag::Pan)
    {
        viewStart = panStartTime - (double) (e.position.x - dragStart.x) / pxPerSec;
        midiTop = panStartMidi + (e.position.y - dragStart.y) / pxPerSemi;
        repaint();
        return;
    }
    if (drag == Drag::Rubber)
    {
        rubber = juce::Rectangle<float> (dragStart, e.position);
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        for (const auto& n : proc.noteHooks.session().notes())
            if (noteRect (n).intersects (rubber)) selection.insert (n.id);
        repaint();
        return;
    }
    if (drag == Drag::Move && e.getDistanceFromDragStartY() != 0)
    {
        const float delta = (dragStart.y - e.position.y) / pxPerSemi;
        const bool fine = e.mods.isAltDown(); // Alt: free (unsnapped) pitch
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            auto& s = proc.noteHooks.session();
            for (auto& [id, orig] : dragOrigPitch)
                s.setEditedPitch (id, fine ? orig + delta : snapPitch (orig + delta));
            s.publish();
        }
        repaint();
    }
}

void PianoRoll::mouseUp (const juce::MouseEvent&)
{
    if (drag == Drag::Rubber && onSelectionChanged) onSelectionChanged();
    drag = Drag::None;
    repaint();
}

void PianoRoll::mouseDoubleClick (const juce::MouseEvent& e)
{
    // Double-click a note to split it at that point.
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    auto& s = proc.noteHooks.session();
    if (auto hit = noteAt (e.position))
    {
        if (auto right = s.split (hit, timeForX (e.position.x)))
            selection = { right };
        s.publish();
    }
    repaint();
}

void PianoRoll::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    if (e.mods.isCommandDown() || e.mods.isCtrlDown())
    {
        const double tAt = timeForX (e.position.x);
        pxPerSec = juce::jlimit (5.0, 4000.0, pxPerSec * std::pow (1.25, (double) w.deltaY * 4.0));
        viewStart = tAt - (double) (e.position.x - keysW) / pxPerSec;
    }
    else if (e.mods.isAltDown())
    {
        const float mAt = midiForY (e.position.y);
        pxPerSemi = juce::jlimit (5.0f, 48.0f, pxPerSemi * std::pow (1.2f, w.deltaY * 4.0f));
        midiTop = mAt + (e.position.y - 18.0f) / pxPerSemi;
    }
    else if (e.mods.isShiftDown() || std::abs (w.deltaX) > std::abs (w.deltaY))
    {
        const float d = std::abs (w.deltaX) > 0.0f ? w.deltaX : w.deltaY;
        viewStart -= (double) d * 300.0 / pxPerSec;
        followPlayhead = false;
    }
    else
        midiTop += w.deltaY * 12.0f;
    repaint();
}

bool PianoRoll::keyPressed (const juce::KeyPress& k)
{
    const auto c = k.getTextCharacter();
    if (k == juce::KeyPress::upKey)   { transposeSelection (k.getModifiers().isShiftDown() ? 12.0f : 1.0f); return true; }
    if (k == juce::KeyPress::downKey) { transposeSelection (k.getModifiers().isShiftDown() ? -12.0f : -1.0f); return true; }
    if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) { resetSelection(); return true; }
    if (k.getModifiers().isCommandDown() && (c == 'a' || c == 'A')) { selectAll(); return true; }
    if (c == 'b' || c == 'B') { toggleBypassSelection(); return true; }
    if (c == 'f' || c == 'F') { setFlattenSelection (selectionFlatten() > 0.5f ? 0.0f : 1.0f); return true; }
    if (c == 's' || c == 'S') { snapSelectionToScale(); return true; }
    if (c == 'm' || c == 'M') { mergeSelection(); return true; }
    if (k == juce::KeyPress::escapeKey) { selection.clear(); repaint(); return true; }
    return false;
}

void PianoRoll::showMenu()
{
    juce::PopupMenu m;
    m.addItem (1, "Snap to scale (S)");
    m.addItem (2, "Up a semitone (Up)");
    m.addItem (3, "Down a semitone (Down)");
    m.addItem (4, "Up an octave (Shift+Up)");
    m.addItem (5, "Down an octave (Shift+Down)");
    m.addSeparator();
    m.addItem (6, "Flatten drift and vibrato 100%");
    m.addItem (7, "Keep natural drift (0%)");
    m.addItem (8, "Bypass, leave as sung (B)");
    m.addItem (9, "Merge selected notes (M)");
    m.addSeparator();
    m.addItem (10, "Reset to auto-tune (Delete)");
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withMousePosition(),
                     [safe = juce::Component::SafePointer<PianoRoll> (this)] (int r)
    {
        if (safe == nullptr) return;
        switch (r)
        {
            case 1: safe->snapSelectionToScale(); break;
            case 2: safe->transposeSelection (1.0f); break;
            case 3: safe->transposeSelection (-1.0f); break;
            case 4: safe->transposeSelection (12.0f); break;
            case 5: safe->transposeSelection (-12.0f); break;
            case 6: safe->setFlattenSelection (1.0f); break;
            case 7: safe->setFlattenSelection (0.0f); break;
            case 8: safe->toggleBypassSelection(); break;
            case 9: safe->mergeSelection(); break;
            case 10: safe->resetSelection(); break;
            default: break;
        }
    });
}

//==============================================================================
NoteEditorPanel::NoteEditorPanel (PolyTuneProcessor& p) : proc (p), roll (p)
{
    addAndMakeVisible (roll);

    auto style = [this] (juce::TextButton& b, bool toggle)
    {
        b.setClickingTogglesState (toggle);
        b.setColour (juce::TextButton::buttonColourId, colours::panelHi);
        b.setColour (juce::TextButton::buttonOnColourId, colours::accent.withAlpha (0.35f));
        b.setColour (juce::TextButton::textColourOffId, colours::text);
        b.setColour (juce::TextButton::textColourOnId, colours::accent);
        addAndMakeVisible (b);
    };
    for (auto* b : { &captureBtn, &editsBtn, &snapBtn, &followBtn }) style (*b, true);
    for (auto* b : { &fitBtn, &autoBtn, &bypassBtn, &resetBtn, &mergeBtn, &clearBtn }) style (*b, false);

    captureBtn.setColour (juce::TextButton::buttonOnColourId, colours::accent2.withAlpha (0.45f));
    captureBtn.setColour (juce::TextButton::textColourOnId, colours::text);
    captureBtn.setToggleState (proc.noteHooks.captureArmed.load(), juce::dontSendNotification);
    captureBtn.onClick = [this] { proc.noteHooks.captureArmed.store (captureBtn.getToggleState()); updateCaptureButton(); };
    updateCaptureButton();

    editsAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, "useEdits", editsBtn);
    editsBtn.onStateChange = [this] { editsBtn.setButtonText (editsBtn.getToggleState() ? "EDITS ON" : "EDITS OFF"); };

    snapBtn.setToggleState (true, juce::dontSendNotification);
    snapBtn.onClick = [this] { roll.snapToScale = snapBtn.getToggleState(); };
    followBtn.setToggleState (true, juce::dontSendNotification);
    followBtn.onClick = [this] { roll.followPlayhead = followBtn.getToggleState(); };

    fitBtn.onClick    = [this] { roll.zoomToFit(); };
    autoBtn.onClick   = [this] { roll.snapSelectionToScale(); };
    bypassBtn.onClick = [this] { roll.toggleBypassSelection(); };
    resetBtn.onClick  = [this] { roll.resetSelection(); };
    mergeBtn.onClick  = [this] { roll.mergeSelection(); };
    clearBtn.onClick  = [this] { roll.clearAll(); };

    flattenSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    flattenSlider.setRange (0.0, 100.0, 1.0);
    flattenSlider.setTextValueSuffix (" %");
    flattenSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 50, 18);
    flattenSlider.setColour (juce::Slider::trackColourId, colours::accent);
    flattenSlider.onDragEnd = [this] { roll.setFlattenSelection ((float) flattenSlider.getValue() * 0.01f); };
    addAndMakeVisible (flattenSlider);
    flattenLabel.setText ("FLATTEN", juce::dontSendNotification);
    addAndMakeVisible (flattenLabel);

    transitionSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    transitionSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 60, 18);
    transitionSlider.setColour (juce::Slider::trackColourId, colours::accent);
    addAndMakeVisible (transitionSlider);
    transitionAtt = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (proc.apvts, "noteRetune", transitionSlider);
    transitionLabel.setText ("NOTE TRANSITION", juce::dontSendNotification);
    addAndMakeVisible (transitionLabel);

    for (auto* l : { &flattenLabel, &transitionLabel })
        l->setFont (juce::FontOptions (11.0f, juce::Font::bold));

    hint.setText ("Drag notes up/down (Alt = fine). Double-click to split. Right-click for more. "
                  "Nothing selected = buttons act on all notes. Ctrl/Cmd+wheel zooms time, Alt+wheel zooms pitch.",
                  juce::dontSendNotification);
    hint.setFont (juce::FontOptions (11.0f));
    hint.setColour (juce::Label::textColourId, colours::dim);
    addAndMakeVisible (hint);

    roll.onSelectionChanged = [this] { flattenSlider.setValue (roll.selectionFlatten() * 100.0, juce::dontSendNotification); };
}

void NoteEditorPanel::updateCaptureButton()
{
    captureBtn.setButtonText (captureBtn.getToggleState() ? "CAPTURING..." : "CAPTURE");
}

void NoteEditorPanel::paint (juce::Graphics&) {}

void NoteEditorPanel::resized()
{
    auto area = getLocalBounds();
    auto row1 = area.removeFromTop (34).reduced (0, 3);
    auto row2 = area.removeFromTop (32).reduced (0, 3);
    hint.setBounds (area.removeFromBottom (20));

    auto put = [] (juce::Rectangle<int>& row, juce::Component& c, int w) { c.setBounds (row.removeFromLeft (w).reduced (3, 0)); };
    put (row1, captureBtn, 120);
    put (row1, editsBtn, 96);
    put (row1, snapBtn, 120);
    put (row1, followBtn, 80);
    put (row1, fitBtn, 56);
    row1.removeFromLeft (10);
    transitionLabel.setBounds (row1.removeFromLeft (112));
    transitionSlider.setBounds (row1.reduced (3, 0));

    put (row2, autoBtn, 104);
    put (row2, bypassBtn, 80);
    put (row2, mergeBtn, 72);
    put (row2, resetBtn, 72);
    put (row2, clearBtn, 92);
    row2.removeFromLeft (10);
    flattenLabel.setBounds (row2.removeFromLeft (64));
    flattenSlider.setBounds (row2.reduced (3, 0));

    roll.setBounds (area.reduced (0, 4));
}
