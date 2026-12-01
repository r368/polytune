// =====================================================================================
//  Timeline features UI (see TimelineUi.h): the TIME tool, the take lane and TIMING & TAKES.
// =====================================================================================
#include "TimelineUi.h"
#include "Theme.h"

namespace
{
    juce::String secs (double t) { return juce::String (t, 2) + " s"; }

    juce::Colour takeColour (int number)
    {
        static const juce::Colour c[] { juce::Colour (0xff4fd2ff), juce::Colour (0xffffa64f), juce::Colour (0xff9f7bff),
                                        juce::Colour (0xff7bff9f), juce::Colour (0xffff6b9f), juce::Colour (0xffffe14f) };
        return c[(size_t) ((number > 0 ? number - 1 : 0) % 6)];
    }
}

//==============================================================================
// PianoRoll: the TIME tool (D1)
//==============================================================================
bool PianoRoll::timeMouseDown (const juce::MouseEvent& e, uint32_t hit)
{
    if (hit == 0) return false;   // empty space: rubber-band selection as with the other tools
    if (e.mods.isShiftDown() || e.mods.isCommandDown()) selection.insert (hit);
    else if (selection.count (hit) == 0) selection = { hit };
    beginGesture();
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        const auto* n = s.findNote (hit);
        if (n == nullptr) return true;
        // the outer 8 px of the blob (a quarter of it on short notes) are its start and end edges
        const float x0 = xForTime (n->outStart()), x1 = xForTime (n->outEnd());
        const float zone = juce::jlimit (3.0f, 8.0f, (x1 - x0) * 0.25f);
        timeEdge = e.position.x < x0 + zone ? -1 : (e.position.x > x1 - zone ? 1 : 0);
        timeId = hit;
        timeGrabOut = timeForX (e.position.x);
        timeOrigStart = n->outStart();
        timeOrigEnd = n->outEnd();
        timeOrigMove.clear();
        for (auto id : selection)
            if (const auto* m = s.findNote (id)) timeOrigMove[id] = { m->outStart(), m->outEnd() };
    }
    drag = Drag::Time;
    if (onSelectionChanged) onSelectionChanged();
    repaint();
    return true;
}

void PianoRoll::timeMouseDrag (const juce::MouseEvent& e)
{
    const double dt = timeForX (e.position.x) - timeGrabOut;
    juce::String readout;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        if (timeEdge != 0)
        {
            const auto* n = s.findNote (timeId);
            if (n == nullptr) return;
            if (timeEdge < 0) s.setTiming (timeId, timeOrigStart + dt, n->outEnd());
            else              s.setTiming (timeId, n->outStart(), timeOrigEnd + dt);
        }
        else
        {
            // the note furthest in the direction of the move goes first, so none is stopped by a
            // selected neighbour that has not moved yet
            std::vector<std::pair<double, uint32_t>> order;
            for (const auto& m : timeOrigMove) order.push_back ({ m.second.first, m.first });
            std::sort (order.begin(), order.end());
            if (dt > 0.0) std::reverse (order.begin(), order.end());
            for (const auto& o : order)
            {
                const auto& orig = timeOrigMove[o.second];
                s.setTiming (o.second, orig.first + dt, orig.second + dt);
            }
        }
        s.publish();
        if (const auto* n = s.findNote (timeId))
        {
            const double len = n->end - n->start;
            const double moveMs = (n->outStart() - n->start) * 1000.0;
            readout = "TIME: start " + juce::String (moveMs >= 0.0 ? "+" : "") + juce::String (moveMs, 0) + " ms, length x"
                    + juce::String (len > 0.0 ? (n->outEnd() - n->outStart()) / len : 1.0, 2) + "  (double-click resets)";
        }
    }
    if (onInfo && readout.isNotEmpty()) onInfo (readout);
    repaint();
}

void PianoRoll::timeMouseUp()
{
    proc.updateStorePlayback (true);   // the timed section plays from the stored audio right away
    if (onTimingChanged) onTimingChanged();
    if (onSelectionChanged) onSelectionChanged();
}

juce::Rectangle<float> PianoRoll::noteRect (uint32_t id)
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    const auto* n = proc.noteHooks.session().findNote (id);
    return n != nullptr ? noteBounds (*n) : juce::Rectangle<float>();
}

void PianoRoll::resetTimingSelection()
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<uint32_t> ids;
        for (const auto& n : s.notes())
            if (n.isTimed() && (selection.empty() || selection.count (n.id) > 0)) ids.push_back (n.id);
        if (! ids.empty())
        {
            if (! gesture) history.checkpoint (s);
            for (auto id : ids) changed = s.resetTiming (id) || changed;
            s.publish();
        }
    }
    if (onInfo) onInfo (changed ? "Timing reset: the notes play where they were sung" : "No timing edits to reset");
    if (! changed) return;
    proc.updateStorePlayback (true);
    if (onTimingChanged) onTimingChanged();
    noteChanged();
}

//==============================================================================
// Take lane (D9)
//==============================================================================
TakeLane::TakeLane (PolyTuneProcessor& p, PianoRoll& r) : proc (p), roll (r)
{
    setTooltip ("TAKES: which take plays where. Click a section to choose another take for it (or for the selected notes). "
                "A chosen take plays from the stored audio (solid outline). Record takes with NEW TAKES on and CAPTURE TAKE.");
    startTimerHz (15);
}

float TakeLane::xForTime (double t) const { return PianoRoll::keysWidth() + (float) ((t - roll.viewStartTime()) * roll.pixelsPerSecond()); }
double TakeLane::timeForX (float x) const { return roll.viewStartTime() + (double) (x - PianoRoll::keysWidth()) / roll.pixelsPerSecond(); }

void TakeLane::timerCallback()
{
    if (! isShowing()) return;
    uint64_t rev;
    {
        std::lock_guard<std::mutex> l (proc.sessionMutex);
        rev = proc.takeBank.revision();
    }
    const bool armed = proc.takeArmed.load();
    if (rev != lastRev || armed || armed != lastArmed || roll.viewStartTime() != lastView || roll.pixelsPerSecond() != lastPps)
    {
        lastRev = rev; lastArmed = armed; lastView = roll.viewStartTime(); lastPps = roll.pixelsPerSecond();
        repaint();
    }
}

void TakeLane::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().toFloat();
    g.setColour (colours::bg);
    g.fillRoundedRectangle (area, 5.0f);
    const float kw = PianoRoll::keysWidth();
    const bool armed = proc.takeArmed.load();
    g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
    g.setColour (armed ? colours::accent2 : colours::dim);
    g.drawText (armed ? "REC" : "TAKES", juce::Rectangle<float> (4.0f, 0.0f, kw - 4.0f, area.getHeight()), juce::Justification::centredLeft);

    struct Sec { double t0, t1; int number; bool locked; };
    std::vector<Sec> sections;
    {
        std::lock_guard<std::mutex> l (proc.sessionMutex);
        for (const auto& c : proc.takeBank.comp)
            if (const auto* k = proc.takeBank.find (c.take)) sections.push_back ({ c.t0, c.t1, k->number, c.locked });
    }
    g.saveState();
    g.reduceClipRegion (juce::Rectangle<int> ((int) kw, 0, getWidth() - (int) kw, getHeight()));
    const float y = 3.0f, h = area.getHeight() - 6.0f;
    for (const auto& s : sections)
    {
        const float x0 = xForTime (s.t0), x1 = xForTime (s.t1);
        if (x1 < kw || x0 > area.getRight()) continue;
        const juce::Rectangle<float> r (x0 + 0.5f, y, juce::jmax (2.0f, x1 - x0 - 1.0f), h);
        const juce::Colour col = takeColour (s.number);
        g.setColour (col.withAlpha (s.locked ? 0.42f : 0.18f));
        g.fillRoundedRectangle (r, 3.0f);
        g.setColour (col.withAlpha (s.locked ? 1.0f : 0.5f));
        g.drawRoundedRectangle (r, 3.0f, s.locked ? 1.6f : 1.0f);
        if (r.getWidth() > 34.0f)
        {
            g.setColour (colours::text.withAlpha (s.locked ? 1.0f : 0.75f));
            g.setFont (juce::FontOptions (10.0f, s.locked ? juce::Font::bold : juce::Font::plain));
            const auto vis = r.withLeft (juce::jmax (r.getX(), kw)).reduced (4.0f, 0.0f);
            g.drawText ("Take " + juce::String (s.number) + (s.locked ? " (chosen)" : ""), vis, juce::Justification::centredLeft, true);
        }
    }
    if (armed)
    {
        const float px = xForTime (proc.playheadSeconds.load());
        g.setColour (colours::accent2);
        g.fillRect (juce::Rectangle<float> (px - 1.0f, 0.0f, 2.0f, area.getHeight()));
    }
    g.restoreState();
}

juce::PopupMenu TakeLane::menuAt (double t)
{
    juce::PopupMenu menu;
    double s0 = 0.0, s1 = 0.0;
    const bool sel = ! roll.selected().empty() && roll.selectionRange (s0, s1);
    std::lock_guard<std::mutex> l (proc.sessionMutex);
    const auto& bank = proc.takeBank;
    const auto* sec = bank.sectionAt (t);
    const auto here = bank.takesAt (t);
    if (! here.empty())
    {
        menu.addSectionHeader (sec != nullptr ? "This section (" + secs (sec->t0) + " - " + secs (sec->t1) + ")" : juce::String ("At ") + secs (t));
        for (auto id : here)
            if (const auto* k = bank.find (id))
                menu.addItem (1000 + (int) id, "Take " + juce::String (k->number) + "   (" + secs (k->t0) + " - " + secs (k->t1) + ")",
                              true, sec != nullptr && sec->take == id);
    }
    if (sel)
    {
        bool header = false;
        for (const auto& k : bank.takes)
        {
            if (k.audio.empty() || k.t1 <= s0 || k.t0 >= s1) continue;
            if (! header) { menu.addSectionHeader ("The selected notes (" + secs (s0) + " - " + secs (s1) + ")"); header = true; }
            menu.addItem (2000 + (int) k.id, "Take " + juce::String (k.number));
        }
    }
    return menu;
}

bool TakeLane::applyMenu (int result, double t)
{
    if (result < 1000) return false;
    const uint32_t id = (uint32_t) (result >= 2000 ? result - 2000 : result - 1000);
    double a = -1.0e9, b = 1.0e9;
    if (result >= 2000)
    {
        if (! roll.selectionRange (a, b)) return false;
    }
    else
    {
        std::lock_guard<std::mutex> l (proc.sessionMutex);
        if (const auto* sec = proc.takeBank.sectionAt (t)) { a = sec->t0; b = sec->t1; }   // else: the whole take
    }
    const bool ok = proc.useTake (id, a, b);   // one undo step (UNDO); clamped to the take
    roll.repaint();
    repaint();
    if (ok && onTakeChosen) onTakeChosen();
    return ok;
}

void TakeLane::mouseDown (const juce::MouseEvent& e)
{
    const double t = timeForX (e.position.x);
    auto menu = menuAt (t);
    if (menu.getNumItems() == 0) return;
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea ({ e.getScreenX(), e.getScreenY(), 1, 1 }),
                        [safe = juce::Component::SafePointer<TakeLane> (this), t] (int r)
    {
        if (safe != nullptr) safe->applyMenu (r, t);
    });
}

//==============================================================================
// NoteEditorPanel: TIMING & TAKES
//==============================================================================
void NoteEditorPanel::TimelineUiDeleter::operator() (TimelineUi* t) const { delete t; }

TakeLane& NoteEditorPanel::takeLane() { return timeline->lane; }

void NoteEditorPanel::layoutTakeLane (juce::Rectangle<int>& area)
{
    if (timeline == nullptr) return;
    timeline->lane.setVisible (timeline->laneShown);
    if (timeline->laneShown) timeline->lane.setBounds (area.removeFromBottom (26).withTrimmedBottom (4));
}

void NoteEditorPanel::buildTimelineInspector()
{
    timeline.reset (new TimelineUi (proc, roll));
    auto& t = *timeline;
    addChildComponent (t.lane);
    t.lane.onTakeChosen = [this] { refreshInspector(); };
    roll.onTimingChanged = [this] { if (timeline != nullptr) timeline->lane.repaint(); };

    using R = NoteInspector::Row;
    auto combo = [this] (const char* paramId) -> juce::ComboBox&
    {
        auto& c = make<juce::ComboBox>();
        if (auto* p = dynamic_cast<juce::AudioParameterChoice*> (proc.apvts.getParameter (paramId))) c.addItemList (p->choices, 1);
        inspector.addAndMakeVisible (c);
        return c;
    };
    inspector.addRow (R { { &label ("TIMING & TAKES", true) }, { -1 }, 20 });

    // A5 TRACKING
    t.tracking = &combo ("tracking");
    t.tracking->setTooltip ("Monitor-safe tracking. Off: the edited notes play. Tuned: live auto-tune at low latency, no note edits "
                            "(a new performance is never given the old take's edits). Dry: the input passes untouched, with no latency.");
    t.trackingAtt = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (proc.apvts, "tracking", *t.tracking);
    inspector.addRow (R { { &label ("TRACKING"), t.tracking }, { 74, -1 }, 22 });
    t.trackWhen = &combo ("trackWhen");
    t.trackWhen->setTooltip ("Always: tracking whenever it is on. While DAW Records: only while the DAW is recording (playback keeps the edits).");
    t.trackWhenAtt = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (proc.apvts, "trackWhen", *t.trackWhen);
    inspector.addRow (R { { &label ("WHEN"), t.trackWhen }, { 74, -1 }, 22 });

    // D9 TAKES
    t.newTakes = &button ("NEW TAKES", true);
    t.newTakes->setToggleState (proc.newTakeMode.load(), juce::dontSendNotification);
    t.newTakes->setTooltip ("On: CAPTURE TAKE records each pass as a new take (the earlier takes are kept, see the TAKES lane) "
                            "instead of replacing the notes.");
    t.newTakes->onClick = [this]
    {
        proc.newTakeMode.store (timeline->newTakes->getToggleState());
        // switching mode disarms the capture
        proc.takeArmed.store (false);
        proc.noteHooks.captureArmed.store (false);
        captureBtn.setToggleState (false, juce::dontSendNotification);
        updateCaptureButton();
        pollTimeline();
    };
    t.takeB = &button ("TAKE...");
    t.takeB->setTooltip ("Choose the take for the selected notes (or for the section at the playhead)");
    t.takeB->onClick = [this]
    {
        double a = 0.0, b = 0.0;
        const double at = ! roll.selected().empty() && roll.selectionRange (a, b) ? 0.5 * (a + b) : proc.playheadSeconds.load();
        auto menu = timeline->lane.menuAt (at);
        if (menu.getNumItems() == 0) { info.setText ("No takes here yet: turn NEW TAKES on and record with CAPTURE TAKE", juce::dontSendNotification); return; }
        TakeLane* const lane = &timeline->lane;   // MSVC: no 'this' in a nested init-capture
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (timeline->takeB),
                            [safe = juce::Component::SafePointer<TakeLane> (lane), at] (int r)
        {
            if (safe != nullptr) safe->applyMenu (r, at);
        });
    };
    inspector.addRow (R { { t.newTakes, t.takeB }, { -1, -1 }, 22 });

    // B5 / B4
    t.lockBeats = &button ("LOCK TO BEATS", true);
    t.lockBeats->setToggleState (proc.beatLock(), juce::dontSendNotification);
    t.lockBeats->setTooltip ("Notes, edits and the stored audio keep their beats when the song's tempo (or tempo map) changes. "
                             "The beat positions are learned while the DAW plays.");
    t.lockBeats->onClick = [this] { proc.setBeatLock (timeline->lockBeats->getToggleState()); };
    t.follow = &button ("FOLLOW CLIPS", true);
    t.follow->setToggleState (proc.followClips.load(), juce::dontSendNotification);
    t.follow->setTooltip ("When the DAW plays captured material at another place (the clip was moved, up to 30 s), "
                          "the notes, edits and stored audio move with it (one UNDO step)");
    t.follow->onClick = [this] { proc.followClips.store (timeline->follow->getToggleState()); };
    inspector.addRow (R { { t.lockBeats, t.follow }, { -1, -1 }, 22 });

    // A6 / D1
    t.hq = &button ("RENDER HQ", true);
    t.hq->setToggleState (proc.hqExport.load(), juce::dontSendNotification);
    t.hq->setTooltip ("Exports, renders and BATCH use the high-quality engine (8192-sample window): cleaner, slower. "
                      "Playback in the DAW is not changed.");
    t.hq->onClick = [this] { proc.hqExport.store (timeline->hq->getToggleState()); };
    t.resetTiming = &button ("RESET TIMING");
    t.resetTiming->setTooltip ("The selected notes (all if none) play where they were sung again (undo with UNDO)");
    t.resetTiming->onClick = [this] { roll.resetTimingSelection(); refreshInspector(); };
    inspector.addRow (R { { t.hq, t.resetTiming }, { -1, -1 }, 22 });

    t.info = &label ("TIME tool (I): drag a note to move it, drag an edge to stretch it.");
    t.info->setJustificationType (juce::Justification::topLeft);
    t.info->setFont (juce::FontOptions (10.5f));
    inspector.addRow (R { { t.info }, { -1 }, 30 });
}

void NoteEditorPanel::pollTimeline()
{
    if (timeline == nullptr) return;
    auto& t = *timeline;
    int takes = 0, timed = 0;
    {
        std::lock_guard<std::mutex> l (proc.sessionMutex);
        takes = (int) proc.takeBank.takes.size();
        for (const auto& n : proc.noteHooks.session().notes()) if (n.isTimed()) ++timed;
    }
    const bool show = takes > 0 || proc.newTakeMode.load();
    if (show != t.laneShown) { t.laneShown = show; resized(); }

    // state loaded with the session, or changed by tests / automation
    auto sync = [] (juce::TextButton* b, bool v) { if (b != nullptr && b->getToggleState() != v) b->setToggleState (v, juce::dontSendNotification); };
    sync (t.newTakes, proc.newTakeMode.load());
    sync (t.lockBeats, proc.beatLock());
    sync (t.follow, proc.followClips.load());
    sync (t.hq, proc.hqExport.load());
    const bool armed = proc.newTakeMode.load() ? proc.takeArmed.load() : proc.noteHooks.captureArmed.load();
    if (captureBtn.getToggleState() != armed) captureBtn.setToggleState (armed, juce::dontSendNotification);
    updateCaptureButton();
    t.resetTiming->setEnabled (timed > 0);
    t.takeB->setEnabled (takes > 0);

    juce::String text;
    if (proc.trackingActive()) text = "TRACKING: the input is monitored, note edits are off.";
    else text = (timed > 0 ? juce::String (timed) + " note(s) with a timing edit. " : juce::String ("TIME tool (I): drag a note to move it, an edge to stretch it. "))
              + (takes > 0 ? juce::String (takes) + " take(s)." : juce::String());
    if (proc.isTakeBusy()) text = "Analysing the new take ...";
    if (text != t.lastInfo) { t.lastInfo = text; t.info->setText (text, juce::dontSendNotification); }
}
