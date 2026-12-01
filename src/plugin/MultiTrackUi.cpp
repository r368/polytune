// =====================================================================================
//  Phase 3 multi-track UI (see MultiTrackUi.h). Also the PianoRoll drawing of the linked tracks
//  (C7) and of the MIDI guide (C5), and the NoteEditorPanel parts of these features.
// =====================================================================================
#include "MultiTrackUi.h"
#include "Theme.h"
#include "notes/MatchLead.h"

using polytune::notes::Chord;
using polytune::notes::chordQualities;
using polytune::notes::pitchClassName;

namespace
{
    const juce::Colour guideColour { 0xffffd24f };

    juce::Colour peerColour (const PolyTuneProcessor::PeerInfo& p, int index)
    {
        if (p.colour.getAlpha() > 0) return p.colour.withAlpha (1.0f).brighter (0.2f);
        static const juce::Colour c[] { juce::Colour (0xffffa64f), juce::Colour (0xff9f7bff), juce::Colour (0xff4fb8ff),
                                        juce::Colour (0xffff6b6b), juce::Colour (0xffb8ff4f), juce::Colour (0xffff4fd8) };
        return c[(size_t) (index % 6)];
    }

    juce::String chordName (int root, int quality)
    {
        Chord c; c.root = root; c.quality = quality;
        return c.name();
    }

    juce::String timeText (double t)
    {
        const int m = (int) std::floor (t / 60.0);
        const double s = t - 60.0 * m;
        return juce::String (m) + ":" + (s < 10.0 ? "0" : "") + juce::String (s, 2);
    }
}

//==============================================================================
// PianoRoll: linked tracks (C7) and the MIDI guide (C5)
//==============================================================================
void PianoRoll::paintPeerUnderlay (juce::Graphics& g, double t0, double t1)
{
    if (! showPeers) return;
    const auto peers = proc.linkedPeers();   // leaf locks only (registry / node info)
    int index = 0;
    for (const auto& p : peers)
    {
        const int ci = index++;
        if (p.snap == nullptr || hiddenPeers.count (p.id) > 0) continue;
        const juce::Colour col = peerColour (p, ci);
        bool labelled = false;
        for (const auto& n : p.snap->notes)
        {
            if (n.end < t0 || n.start > t1 || n.muted) continue;
            const float x0 = xForTime (n.start), x1 = xForTime (n.end);
            const float yc = yForMidi (n.centre);
            const float h = juce::jmax (6.0f, pxPerSemi * 0.8f);
            const juce::Rectangle<float> r (x0, yc - h * 0.5f, juce::jmax (2.0f, x1 - x0), h);
            g.setColour (col.withAlpha (0.14f));
            g.fillRoundedRectangle (r, h * 0.45f);
            g.setColour (col.withAlpha (0.38f));
            g.drawRoundedRectangle (r, h * 0.45f, 1.0f);
            // the sounding pitch line (drift + vibrato)
            if (! n.shape.empty() && x1 - x0 > 6.0f)
            {
                juce::Path line;
                const double step = juce::jmax (polytune::notes::kDriftStep, 2.5 / pxPerSec);
                bool started = false;
                for (double t = juce::jmax (n.start, t0 - 0.1); t <= juce::jmin (n.end, t1 + 0.1); t += step)
                {
                    const float y = yForMidi (n.centre + n.shapeAt (t));
                    if (! started) { line.startNewSubPath (xForTime (t), y); started = true; }
                    else line.lineTo (xForTime (t), y);
                }
                g.setColour (col.withAlpha (0.55f));
                g.strokePath (line, juce::PathStrokeType (1.2f));
            }
            if (! labelled && x1 > keysW + 4.0f)
            {
                labelled = true;
                g.setFont (juce::FontOptions (10.0f, juce::Font::bold));
                g.setColour (col.withAlpha (0.8f));
                g.drawText (p.name, juce::Rectangle<float> (juce::jmax (keysW + 2.0f, x0), r.getY() - 13.0f, 160.0f, 12.0f), juce::Justification::centredLeft);
            }
        }
    }
}

void PianoRoll::paintGuideOverlay (juce::Graphics& g, double t0, double t1)
{
    if (! showGuide) return;
    std::lock_guard<std::mutex> l (proc.multiMutex);   // lock order: session, then multi
    for (const auto& n : proc.midiGuide.notes())
    {
        if (n.end < t0 || n.start > t1) continue;
        const float x0 = xForTime (n.start), x1 = xForTime (n.end);
        const float y0 = yForMidi ((float) n.pitch + 0.5f), y1 = yForMidi ((float) n.pitch - 0.5f);
        const juce::Rectangle<float> r (x0, y0, juce::jmax (2.0f, x1 - x0), y1 - y0);
        g.setColour (guideColour.withAlpha (0.9f));
        g.drawRect (r, 1.5f);
        g.setColour (guideColour.withAlpha (0.08f));
        g.fillRect (r);
    }
}

//==============================================================================
// Chord lane (C8)
//==============================================================================
ChordLane::ChordLane (PolyTuneProcessor& p, PianoRoll& r) : proc (p), roll (r)
{
    setTooltip ("CHORD TRACK: click to pick a chord, drag a chord's right edge to change its length, right-click for the menu. "
                "With CHORD REC on, chords played on MIDI while the DAW plays are written here.");
    startTimerHz (15);
}

float ChordLane::xForTime (double t) const { return PianoRoll::keysWidth() + (float) ((t - roll.viewStartTime()) * roll.pixelsPerSecond()); }
double ChordLane::timeForX (float x) const { return roll.viewStartTime() + (double) (x - PianoRoll::keysWidth()) / roll.pixelsPerSecond(); }

void ChordLane::timerCallback()
{
    uint64_t rev;
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        rev = proc.chordTrack.revision();
    }
    if (rev != lastRev || proc.chordRecord.load() || proc.transportPlaying.load()) { lastRev = rev; repaint(); }
}

void ChordLane::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().toFloat();
    g.setColour (colours::bg);
    g.fillRoundedRectangle (area, 5.0f);
    const float kw = PianoRoll::keysWidth();
    g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
    g.setColour (colours::dim);
    g.drawText ("CHORDS", juce::Rectangle<float> (4.0f, 0.0f, kw - 4.0f, area.getHeight()), juce::Justification::centredLeft);
    if (proc.chordRecord.load())
    {
        g.setColour (colours::accent2);
        g.fillEllipse (kw - 9.0f, area.getCentreY() - 3.0f, 6.0f, 6.0f);
    }
    g.saveState();
    g.reduceClipRegion (juce::Rectangle<int> ((int) kw, 0, getWidth() - (int) kw, getHeight()));
    const bool targets = proc.apvts.getRawParameterValue ("chordTargets")->load() > 0.5f;
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        const auto& cs = proc.chordTrack.chords();
        const double t0 = timeForX (kw), t1 = timeForX ((float) getWidth());
        for (int i = 0; i < (int) cs.size(); ++i)
        {
            const Chord& c = cs[(size_t) i];
            if (c.end < t0 || c.start > t1) continue;
            const float x0 = xForTime (c.start), x1 = xForTime (c.end);
            const auto r = juce::Rectangle<float> (x0 + 1.0f, 2.0f, juce::jmax (2.0f, x1 - x0 - 2.0f), area.getHeight() - 4.0f);
            g.setColour (i == hoverIndex ? colours::panelHi.brighter (0.25f) : colours::panelHi);
            g.fillRoundedRectangle (r, 3.0f);
            g.setColour ((targets ? colours::accent : colours::dim).withAlpha (0.8f));
            g.drawRoundedRectangle (r, 3.0f, 1.0f);
            g.setColour (colours::text);
            g.setFont (juce::FontOptions (11.0f, juce::Font::bold));
            g.drawText (c.name(), r.reduced (5.0f, 0.0f), juce::Justification::centredLeft, true);
        }
    }
    const float px = xForTime (proc.playheadSeconds.load());
    g.setColour (colours::text.withAlpha (0.6f));
    g.drawVerticalLine ((int) px, 0.0f, area.getBottom());
    g.restoreState();
}

void ChordLane::mouseMove (const juce::MouseEvent& e)
{
    int idx;
    bool edge = false;
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        idx = proc.chordTrack.indexAt (timeForX (e.position.x));
        if (idx < 0) idx = proc.chordTrack.indexAt (timeForX (e.position.x - 5.0f));
        if (idx >= 0) edge = std::abs (xForTime (proc.chordTrack.chords()[(size_t) idx].end) - e.position.x) < 6.0f;
    }
    setMouseCursor (edge ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::PointingHandCursor);
    if (idx != hoverIndex) { hoverIndex = idx; repaint(); }
}

void ChordLane::mouseDown (const juce::MouseEvent& e)
{
    dragged = false;
    resizeIndex = -1;
    if (e.position.x < PianoRoll::keysWidth() || e.mods.isPopupMenu()) return;
    std::lock_guard<std::mutex> l (proc.multiMutex);
    int idx = proc.chordTrack.indexAt (timeForX (e.position.x));
    if (idx < 0) idx = proc.chordTrack.indexAt (timeForX (e.position.x - 5.0f));
    if (idx >= 0 && std::abs (xForTime (proc.chordTrack.chords()[(size_t) idx].end) - e.position.x) < 6.0f) resizeIndex = idx;
}

void ChordLane::mouseDrag (const juce::MouseEvent& e)
{
    if (resizeIndex < 0 || e.getDistanceFromDragStart() < 3) return;
    dragged = true;
    double t = timeForX (e.position.x);
    if (! e.mods.isAltDown())
    {
        const double beat = 60.0 / juce::jmax (20.0, proc.hostBpm.load());
        t = std::round (t / beat) * beat;
    }
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        proc.chordTrack.setEnd (resizeIndex, t);
    }
    proc.chordTrackChanged();
    repaint();
}

void ChordLane::mouseUp (const juce::MouseEvent& e)
{
    if (dragged || e.position.x < PianoRoll::keysWidth()) { dragged = false; resizeIndex = -1; return; }
    resizeIndex = -1;
    const double t = timeForX (e.position.x);
    menuAt (t).showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withMousePosition(),
                              [safe = juce::Component::SafePointer<ChordLane> (this), t] (int r)
    {
        if (safe != nullptr && r != 0) safe->applyMenu (r, t);
    });
}

juce::PopupMenu ChordLane::menuAt (double t)
{
    int idx;
    juce::String name;
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        idx = proc.chordTrack.indexAt (t);
        if (idx >= 0) name = proc.chordTrack.chords()[(size_t) idx].name();
    }
    juce::PopupMenu m;
    m.addSectionHeader (idx >= 0 ? name + " (change to...)" : "Add a chord at " + timeText (t));
    // the key's own chords first (triads on each scale note)
    const auto mask = proc.currentMask();
    int inScale = 0;
    for (bool b : mask) if (b) ++inScale;
    if (inScale == 7)
        for (int r = 0; r < 12; ++r)
        {
            if (! mask[(size_t) r]) continue;
            auto has = [&] (int s) { return mask[(size_t) ((r + s) % 12)]; };
            const int q = has (4) && has (7) ? 0 : (has (3) && has (7) ? 1 : (has (3) && has (6) ? 5 : -1));
            if (q >= 0) m.addItem (1000 + r * 100 + q, chordName (r, q));
        }
    m.addSeparator();
    for (int r = 0; r < 12; ++r)
    {
        juce::PopupMenu sub;
        for (int q = 0; q < (int) chordQualities().size(); ++q)
            sub.addItem (1000 + r * 100 + q, chordName (r, q) + "   " + chordQualities()[(size_t) q].menuName);
        m.addSubMenu (pitchClassName (r), sub);
    }
    if (idx >= 0)
    {
        m.addSeparator();
        m.addItem (2, "Extend to the next chord");
        m.addItem (1, "Delete " + name);
    }
    return m;
}

int ChordLane::addChordAt (double t, int root, int quality)
{
    const double beat = 60.0 / juce::jmax (20.0, proc.hostBpm.load());
    int idx = -1;
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        auto& tr = proc.chordTrack;
        if (tr.indexAt (t) >= 0) return -1;
        double start = std::floor (t / beat + 1.0e-9) * beat;
        double end = start + 4.0 * beat;   // one 4/4 bar
        for (const auto& c : tr.chords())
        {
            if (c.end <= t + 1.0e-9) start = std::max (start, c.end);
            if (c.start > t) { end = std::min (end, c.start); break; }
        }
        if (end - start >= 0.05) idx = tr.set (start, end, root, quality);
    }
    proc.chordTrackChanged();
    repaint();
    return idx;
}

bool ChordLane::applyMenu (int result, double t)
{
    bool changed = false;
    if (result >= 1000)
    {
        const int r = (result - 1000) / 100, q = (result - 1000) % 100;
        int idx;
        {
            std::lock_guard<std::mutex> l (proc.multiMutex);
            idx = proc.chordTrack.indexAt (t);
            if (idx >= 0) changed = proc.chordTrack.change (idx, r, q);
        }
        if (idx < 0) changed = addChordAt (t, r, q) >= 0;
    }
    else if (result == 1 || result == 2)
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        auto& tr = proc.chordTrack;
        const int idx = tr.indexAt (t);
        if (idx >= 0)
        {
            if (result == 1) changed = tr.remove (idx);
            else changed = tr.setEnd (idx, idx + 1 < (int) tr.chords().size() ? tr.chords()[(size_t) idx + 1].start
                                                                              : tr.chords()[(size_t) idx].end + 240.0 / juce::jmax (20.0, proc.hostBpm.load()));
        }
    }
    proc.chordTrackChanged();
    repaint();
    return changed;
}

//==============================================================================
// NoteEditorPanel parts
//==============================================================================
void NoteEditorPanel::MultiUiDeleter::operator() (MultiUi* m) const { delete m; }

ChordLane& NoteEditorPanel::chordLane() { return multi->lane; }

bool NoteEditorPanel::isMidiFile (const juce::File& f) { return f.hasFileExtension ("mid;midi;smf"); }

void NoteEditorPanel::layoutChordLane (juce::Rectangle<int>& area)
{
    if (multi == nullptr) return;
    multi->lane.setBounds (area.removeFromTop (28).withTrimmedTop (4));
}

bool NoteEditorPanel::importMidiGuideFile (const juce::File& f)
{
    auto& m = *multi;
    const double at = m.guidePlace != nullptr && m.guidePlace->getSelectedId() == 2 ? 0.0 : proc.playheadSeconds.load();
    const auto& sel = roll.selected();
    const std::vector<uint32_t> ids (sel.begin(), sel.end());
    juce::String msg;
    roll.beginGesture();   // the snap is one undo step
    const bool ok = proc.importMidiGuide (f, at, m.guideAuto == nullptr || m.guideAuto->getToggleState(),
                                          m.guideAnyOct == nullptr || m.guideAnyOct->getToggleState(), ids, msg);
    roll.endGesture();
    if (m.guideInfo != nullptr) m.guideInfo->setText (msg, juce::dontSendNotification);
    info.setText (msg, juce::dontSendNotification);
    roll.showGuide = true;
    if (m.guideShow != nullptr) m.guideShow->setToggleState (true, juce::dontSendNotification);
    roll.repaint();
    refreshInspector();
    return ok;
}

void NoteEditorPanel::buildMultiInspector()
{
    multi.reset (new MultiUi (proc, roll));
    auto& m = *multi;
    addAndMakeVisible (m.lane);
    roll.onViewChanged = [this] { if (multi != nullptr) multi->lane.repaint(); };

    using R = NoteInspector::Row;
    auto header = [this] (const juce::String& t) { inspector.addRow (R { { &label (t, true) }, { -1 }, 20 }); };
    auto combo = [this] () -> juce::ComboBox& { auto& c = make<juce::ComboBox>(); inspector.addAndMakeVisible (c); return c; };
    auto infoLabel = [this] (const juce::String& t) -> juce::Label& { auto& l = label (t); l.setJustificationType (juce::Justification::topLeft); l.setFont (juce::FontOptions (10.5f)); return l; };
    auto selectedIds = [this] { const auto& s = roll.selected(); return std::vector<uint32_t> (s.begin(), s.end()); };

    // ---- C5 MIDI GUIDE ----
    header ("MIDI GUIDE");
    {
        auto& imp = button ("IMPORT MIDI...");
        auto& snap = button ("SNAP TO GUIDE");
        auto& clr = button ("CLEAR");
        imp.setTooltip ("Load a melody from a MIDI file (.mid) as the target notes. You can also drop a .mid on the editor.");
        snap.setTooltip ("Move each note's pitch centre onto the guide note sounding at its time (the selected notes, or all if none are selected). Vibrato and drift are kept.");
        imp.onClick = [this]
        {
            multi->chooser = std::make_unique<juce::FileChooser> ("Load a MIDI guide", juce::File(), "*.mid;*.midi");
            NoteEditorPanel* const self = this;  // MSVC: 'this' in a nested init-capture names the lambda
            multi->chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                         [safe = juce::Component::SafePointer<NoteEditorPanel> (self)] (const juce::FileChooser& fc)
            {
                if (safe != nullptr && fc.getResult().existsAsFile()) safe->importMidiGuideFile (fc.getResult());
            });
        };
        snap.onClick = [this, selectedIds]
        {
            roll.beginGesture();
            const int n = proc.snapToGuide (selectedIds(), multi->guideAnyOct->getToggleState());
            roll.endGesture();
            const juce::String t = n > 0 ? "Snapped " + juce::String (n) + " note(s) to the MIDI guide" : juce::String ("No notes under a guide note (load a MIDI guide first)");
            multi->guideInfo->setText (t, juce::dontSendNotification);
            info.setText (t, juce::dontSendNotification);
            roll.repaint(); refreshInspector();
        };
        clr.onClick = [this] { proc.clearMidiGuide(); multi->guideInfo->setText ("No MIDI guide", juce::dontSendNotification); roll.repaint(); };
        inspector.addRow (R { { &imp, &snap, &clr }, { -1, -1, 50 }, 22 });
        m.guidePlace = &combo();
        m.guidePlace->addItem ("at the DAW cursor", 1);
        m.guidePlace->addItem ("at 0:00", 2);
        m.guidePlace->setSelectedId (1, juce::dontSendNotification);
        m.guidePlace->setTooltip ("Where the MIDI file's start goes on the song timeline (put the DAW cursor at the clip start first). "
                                  "Beats are converted with the DAW's tempo, or the file's tempo when the DAW reports none.");
        inspector.addRow (R { { &label ("PLACE"), m.guidePlace }, { 74, -1 }, 22 });
        m.guideAnyOct = &button ("ANY OCTAVE", true);
        m.guideAnyOct->setToggleState (true, juce::dontSendNotification);
        m.guideAnyOct->setTooltip ("On: the guide's note name in the octave nearest the sung note (a guide written an octave off still works). Off: exactly the guide's notes.");
        m.guideAuto = &button ("SNAP ON LOAD", true);
        m.guideAuto->setToggleState (true, juce::dontSendNotification);
        m.guideAuto->setTooltip ("Snap the notes (the selected ones, or all) as soon as a guide is loaded");
        m.guideShow = &button ("SHOW", true);
        m.guideShow->setToggleState (true, juce::dontSendNotification);
        m.guideShow->setTooltip ("Show the guide notes as yellow outlines");
        m.guideShow->onClick = [this] { roll.showGuide = multi->guideShow->getToggleState(); roll.repaint(); };
        inspector.addRow (R { { m.guideAnyOct, m.guideAuto, m.guideShow }, { -1, -1, 50 }, 22 });
        m.guideInfo = &infoLabel ("Drop a .mid on the editor, or IMPORT MIDI.");
        inspector.addRow (R { { m.guideInfo }, { -1 }, 40 });
    }

    // ---- C8 CHORD TRACK ----
    header ("CHORD TRACK");
    {
        m.chordRec = &button ("CHORD REC", true);
        m.chordRec->setColour (juce::TextButton::buttonOnColourId, colours::accent2.withAlpha (0.45f));
        m.chordRec->setTooltip ("While on, chords played on MIDI (2 or more notes) while the DAW plays are written into the chord lane");
        m.chordRec->onClick = [this] { proc.chordRecord.store (multi->chordRec->getToggleState()); multi->lane.repaint(); };
        auto& fromGuide = button ("FROM GUIDE");
        fromGuide.setTooltip ("Make chords from the MIDI guide where it has 2 or more notes at once");
        fromGuide.onClick = [this]
        {
            const int n = proc.chordsFromGuide();
            multi->chordInfo->setText (n > 0 ? juce::String (n) + " chords from the MIDI guide" : juce::String ("The guide has no chords (it needs 2+ notes at once)"), juce::dontSendNotification);
            multi->lane.repaint();
        };
        auto& clr = button ("CLEAR");
        clr.onClick = [this] { { std::lock_guard<std::mutex> l (proc.multiMutex); proc.chordTrack.clear(); } proc.chordTrackChanged(); multi->lane.repaint(); };
        inspector.addRow (R { { m.chordRec, &fromGuide, &clr }, { -1, -1, 50 }, 22 });
        m.chordSnapB = &button ("SNAP: CHORD TONES", true);
        m.chordSnapB->setToggleState (proc.chordSnap.load(), juce::dontSendNotification);
        m.chordSnapB->setTooltip ("SNAP TO SCALE puts notes under a chord on that chord's nearest chord tone (notes without a chord: the scale)");
        m.chordSnapB->onClick = [this] { proc.chordSnap.store (multi->chordSnapB->getToggleState()); };
        m.chordTargetsB = &button ("CHORD TARGETS", true);
        m.chordTargetsB->setTooltip ("The live auto-tune follows the chord track: under a chord, notes are tuned to its chord tones (like MIDI TARGETS, from the chord lane)");
        m.chordTargetsAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, "chordTargets", *m.chordTargetsB);
        m.chordTargetsB->onStateChange = [this] { if (multi != nullptr) multi->lane.repaint(); };
        inspector.addRow (R { { m.chordSnapB, m.chordTargetsB }, { -1, -1 }, 22 });
        m.chordInfo = &infoLabel ("Click the CHORDS lane above the notes to add a chord.");
        inspector.addRow (R { { m.chordInfo }, { -1 }, 30 });
    }

    // ---- E2 LINK / C7 multi-track view ----
    header ("LINK (PolyTune on other tracks)");
    {
        m.group = &combo();
        for (int g = 0; g <= polytune::link::kNumGroups; ++g) m.group->addItem (g == 0 ? juce::String ("OFF") : "GROUP " + polytune::link::groupName (g), g + 1);
        m.group->setSelectedId (proc.linkGroup() + 1, juce::dontSendNotification);
        m.group->setTooltip ("Instances in the same group share Key, Scale and the chord track (and the speed settings with LINK SPEED), see each other's notes and can MATCH TO LEAD");
        m.group->onChange = [this] { proc.setLinkGroup (multi->group->getSelectedId() - 1); };
        inspector.addRow (R { { &label ("GROUP"), m.group }, { 74, -1 }, 22 });
        m.name = &make<juce::TextEditor>();
        m.name->setTooltip ("This track's name for the other instances (taken from the DAW when it tells PolyTune)");
        m.name->setText (proc.trackName(), juce::dontSendNotification);
        m.name->setColour (juce::TextEditor::backgroundColourId, colours::panelHi);
        m.name->setColour (juce::TextEditor::textColourId, colours::text);
        m.name->onReturnKey = [this] { proc.setTrackName (multi->name->getText()); };
        m.name->onFocusLost = [this] { if (! multi->name->isReadOnly()) proc.setTrackName (multi->name->getText()); };
        inspector.addAndMakeVisible (*m.name);
        inspector.addRow (R { { &label ("TRACK NAME"), m.name }, { 74, -1 }, 22 });
        m.linkSpeedB = &button ("LINK SPEED", true);
        m.linkSpeedB->setToggleState (proc.linkSpeed.load(), juce::dontSendNotification);
        m.linkSpeedB->setTooltip ("Also share Retune Speed, Humanize, Flex-Tune and Note Transition with the group");
        m.linkSpeedB->onClick = [this] { proc.linkSpeed.store (multi->linkSpeedB->getToggleState()); };
        m.tracksB = &button ("SHOW TRACKS...");
        m.tracksB->setTooltip ("Choose which linked tracks are drawn as faded blobs behind this track's notes (read-only)");
        m.tracksB->onClick = [this]
        {
            juce::PopupMenu menu;
            const auto peers = proc.linkedPeers();
            menu.addItem (1, "Show linked tracks", true, roll.showPeers);
            menu.addSeparator();
            int i = 0;
            for (const auto& p : peers) menu.addItem (100 + i++, p.name, true, roll.hiddenPeers.count (p.id) == 0);
            if (peers.empty()) menu.addItem (2, "(no other PolyTune in this group)", false);
            NoteEditorPanel* const self = this;  // MSVC: 'this' in a nested init-capture names the lambda
            menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (multi->tracksB),
                                [safe = juce::Component::SafePointer<NoteEditorPanel> (self), peers] (int r)
            {
                if (safe == nullptr || r == 0) return;
                auto& pr = safe->roll;
                if (r == 1) pr.showPeers = ! pr.showPeers;
                else if (r >= 100 && r - 100 < (int) peers.size())
                {
                    const uint64_t id = peers[(size_t) (r - 100)].id;
                    if (pr.hiddenPeers.count (id)) pr.hiddenPeers.erase (id); else pr.hiddenPeers.insert (id);
                }
                pr.repaint();
            });
        };
        inspector.addRow (R { { m.linkSpeedB, m.tracksB }, { -1, -1 }, 22 });
        m.linkInfo = &infoLabel ("Not linked");
        inspector.addRow (R { { m.linkInfo }, { -1 }, 30 });
    }

    // ---- C6 MATCH TO LEAD ----
    header ("MATCH TO LEAD");
    {
        m.lead = &combo();
        m.lead->setTextWhenNothingSelected ("(link a lead track)");
        m.lead->setTooltip ("The lead vocal: another PolyTune in this LINK group");
        inspector.addRow (R { { &label ("LEAD"), m.lead }, { 74, -1 }, 22 });
        m.interval = &combo();
        int id = 1;
        for (auto* n : polytune::notes::matchIntervalNames()) m.interval->addItem (n, id++);
        m.interval->setSelectedId (1, juce::dontSendNotification);
        m.interval->setTooltip ("Unison: the lead's pitch. Keep interval: the harmony interval each note sings now, counted in scale steps. "
                                "Or a fixed interval in the key (a diatonic 3rd above is a major or minor third, as the key needs).");
        inspector.addRow (R { { &label ("INTERVAL"), m.interval }, { 74, -1 }, 22 });
        m.mPitch = &button ("PITCH", true);   m.mPitch->setToggleState (true, juce::dontSendNotification);
        m.mDrift = &button ("DRIFT", true);   m.mDrift->setToggleState (true, juce::dontSendNotification);
        m.mVib = &button ("VIBRATO", true);   m.mVib->setToggleState (true, juce::dontSendNotification);
        m.mTiming = &button ("TIMING", true);
        m.mPitch->setTooltip ("Pitch centre to the lead's note (+ the interval)");
        m.mDrift->setTooltip ("The slow pitch line follows the lead's drift");
        m.mVib->setTooltip ("Vibrato like the lead's (with DRIFT: the lead's whole pitch shape)");
        m.mTiming->setEnabled (polytune::notes::kTimingMatchAvailable);
        m.mTiming->setTooltip ("Timing too: each note starts and ends with its lead note (a timing edit, played time-stretched from the stored audio; undo with UNDO)");
        inspector.addRow (R { { m.mPitch, m.mDrift, m.mVib, m.mTiming }, { -1, -1, 62, 56 }, 22 });
        auto& go = button ("MATCH TO LEAD");
        go.setTooltip ("Match the selected notes (all if none) to the lead's notes they overlap");
        go.onClick = [this, selectedIds]
        {
            auto& mu = *multi;
            const int li = mu.lead->getSelectedItemIndex();
            if (li < 0 || li >= (int) mu.leadIds.size()) { mu.matchInfo->setText ("Choose the lead track first (LINK both tracks to the same group)", juce::dontSendNotification); return; }
            polytune::notes::MatchOptions opt;
            opt.interval = mu.interval->getSelectedId() - 1;
            opt.pitch = mu.mPitch->getToggleState();
            opt.drift = mu.mDrift->getToggleState();
            opt.vibrato = mu.mVib->getToggleState();
            opt.timing = mu.mTiming->getToggleState();
            roll.beginGesture();
            const auto rep = proc.matchToLead (mu.leadIds[(size_t) li], selectedIds(), opt);
            roll.endGesture();
            const juce::String t = "Matched " + juce::String (rep.matched) + " note(s) to " + mu.lead->getText()
                                 + (rep.unmatched > 0 ? " (" + juce::String (rep.unmatched) + " without a lead note left alone)" : juce::String());
            mu.matchInfo->setText (t, juce::dontSendNotification);
            info.setText (t, juce::dontSendNotification);
            roll.repaint(); refreshInspector();
        };
        inspector.addRow (R { { &go }, { -1 }, 22 });
        m.matchInfo = &infoLabel ("Backing vocal: pick the lead, select notes, MATCH TO LEAD.");
        inspector.addRow (R { { m.matchInfo }, { -1 }, 30 });
    }

    // ---- F3 BATCH ----
    header ("BATCH");
    {
        m.bKey = &combo();
        for (int k = 0; k < 12; ++k) m.bKey->addItem (pitchClassName (k), k + 1);
        m.bKey->setSelectedId ((int) proc.apvts.getRawParameterValue ("key")->load() + 1, juce::dontSendNotification);
        m.bScale = &combo();
        const auto names = PolyTuneProcessor::scaleNames();
        for (int i = 0; i < names.size(); ++i) m.bScale->addItem (names[i], i + 1);
        m.bScale->setSelectedId ((int) proc.apvts.getRawParameterValue ("scale")->load() + 1, juce::dontSendNotification);
        inspector.addRow (R { { &label ("KEY"), m.bKey, m.bScale }, { 40, 56, -1 }, 22 });
        m.bSnap = &button ("SNAP TO SCALE", true);
        m.bSnap->setToggleState (true, juce::dontSendNotification);
        m.bSnap->setTooltip ("Every note's centre onto the scale (vibrato and drift kept). Off: CENTER moves them part of the way.");
        inspector.addRow (R { { m.bSnap }, { -1 }, 22 });
        m.bCentre = &slider (0, 100, 1, " %", 100);
        inspector.addRow (R { { &label ("CENTER"), m.bCentre }, { 74, -1 }, 22 });
        m.bDrift = &slider (0, 100, 1, " %", 0);
        inspector.addRow (R { { &label ("DRIFT"), m.bDrift }, { 74, -1 }, 22 });
        auto preset = [this]
        {
            polytune::link::BatchPreset p;
            p.key = multi->bKey->getSelectedId() - 1;
            p.scale = multi->bScale->getSelectedId() - 1;
            p.snap = multi->bSnap->getToggleState();
            p.centre = (float) multi->bCentre->getValue() * 0.01f;
            p.drift = (float) multi->bDrift->getValue() * 0.01f;
            return p;
        };
        auto& apply = button ("BATCH APPLY (THIS + LINKED)");
        apply.setTooltip ("Set this key / scale and correct every note of this track and of every track in its LINK group");
        apply.onClick = [this, preset]
        {
            int inst = 0;
            roll.beginGesture();   // this track's part is one undo step
            const int n = proc.batchApplyToGroup (preset(), inst);
            roll.endGesture();
            const juce::String t = "BATCH APPLY: " + juce::String (n) + " note(s) corrected on " + juce::String (inst) + " track(s)";
            multi->batchInfo->setText (t, juce::dontSendNotification);
            info.setText (t, juce::dontSendNotification);
            roll.repaint(); refreshInspector();
        };
        inspector.addRow (R { { &apply }, { -1 }, 22 });
        m.bFiles = &button ("BATCH FILES...");
        m.bFiles->setTooltip ("Choose audio files, then an output folder: each file is analysed, corrected with this preset and written as \"<name> (PolyTune).wav\" (mono)");
        m.bFiles->onClick = [this, preset]
        {
            multi->chooser = std::make_unique<juce::FileChooser> ("Batch: choose audio files", juce::File(), "*.wav;*.wave;*.aif;*.aiff;*.flac;*.mp3;*.ogg");
            NoteEditorPanel* const self = this;  // MSVC: 'this' in a nested init-capture names the lambda
            multi->chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::canSelectMultipleItems,
                                         [safe = juce::Component::SafePointer<NoteEditorPanel> (self), preset] (const juce::FileChooser& fc)
            {
                if (safe == nullptr || fc.getResults().isEmpty()) return;
                safe->multi->pendingFiles = fc.getResults();
                safe->multi->chooser = std::make_unique<juce::FileChooser> ("Batch: choose the output folder", safe->proc.exportFolder);
                safe->multi->chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                                                   [safe, preset] (const juce::FileChooser& fc2)
                {
                    if (safe == nullptr || fc2.getResult() == juce::File()) return;
                    juce::String err;
                    if (! safe->proc.startBatch (safe->multi->pendingFiles, fc2.getResult(), preset(), err))
                        safe->multi->batchInfo->setText ("Batch: " + err, juce::dontSendNotification);
                });
            });
        };
        m.bCancel = &button ("CANCEL");
        m.bCancel->onClick = [this] { proc.cancelBatch(); };
        inspector.addRow (R { { m.bFiles, m.bCancel }, { -1, 60 }, 22 });
        auto& pb = make<juce::ProgressBar> (m.batchProgress);
        inspector.addAndMakeVisible (pb);
        inspector.addRow (R { { &pb }, { -1 }, 16 });
        m.batchInfo = &infoLabel ("BATCH APPLY corrects the linked tracks; BATCH FILES processes audio files offline.");
        inspector.addRow (R { { m.batchInfo }, { -1 }, 40 });
    }
}

void NoteEditorPanel::pollMulti()
{
    if (multi == nullptr) return;
    auto& m = *multi;
    // LINK
    if (m.group->getSelectedId() != proc.linkGroup() + 1) m.group->setSelectedId (proc.linkGroup() + 1, juce::dontSendNotification);
    const juce::String host = proc.hostTrackName();
    m.name->setReadOnly (host.isNotEmpty());
    if (! m.name->hasKeyboardFocus (true) && m.name->getText() != proc.trackName()) m.name->setText (proc.trackName(), juce::dontSendNotification);
    if (m.linkSpeedB->getToggleState() != proc.linkSpeed.load()) m.linkSpeedB->setToggleState (proc.linkSpeed.load(), juce::dontSendNotification);
    if (m.chordSnapB->getToggleState() != proc.chordSnap.load()) m.chordSnapB->setToggleState (proc.chordSnap.load(), juce::dontSendNotification);
    const auto peers = proc.linkedPeers();
    juce::String key;
    for (const auto& p : peers) key << (juce::int64) p.id << ":" << p.name << ";";
    key << proc.linkGroup();
    if (key != m.peersKey)
    {
        m.peersKey = key;
        const uint64_t was = m.lead->getSelectedItemIndex() >= 0 && m.lead->getSelectedItemIndex() < (int) m.leadIds.size() ? m.leadIds[(size_t) m.lead->getSelectedItemIndex()] : 0;
        m.lead->clear (juce::dontSendNotification);
        m.leadIds.clear();
        int sel = -1;
        for (const auto& p : peers)
        {
            m.leadIds.push_back (p.id);
            m.lead->addItem (p.name, (int) m.leadIds.size());
            if (p.id == was) sel = (int) m.leadIds.size();
        }
        if (sel < 0 && ! m.leadIds.empty()) sel = 1;
        if (sel > 0) m.lead->setSelectedId (sel, juce::dontSendNotification);
        juce::String t;
        if (proc.linkGroup() == 0) t = "Not linked. Choose a GROUP on each PolyTune that should work together.";
        else if (peers.empty()) t = "Group " + polytune::link::groupName (proc.linkGroup()) + ": no other PolyTune in it yet";
        else
        {
            t = "Linked with: ";
            for (size_t i = 0; i < peers.size(); ++i) t << (i ? ", " : "") << peers[i].name;
        }
        m.linkInfo->setText (t, juce::dontSendNotification);
        roll.repaint();
    }
    // BATCH
    const bool running = proc.isBatchRunning();
    m.batchProgress = running ? (double) proc.batchProgress() : (m.wasBatch ? 1.0 : 0.0);
    m.bCancel->setEnabled (running);
    m.bFiles->setEnabled (! running);
    if (running || m.wasBatch) m.batchInfo->setText (proc.batchStatus(), juce::dontSendNotification);
    m.wasBatch = running;
    // MIDI GUIDE / CHORDS summary
    {
        std::lock_guard<std::mutex> l (proc.multiMutex);
        const int nc = (int) proc.chordTrack.chords().size();
        if (nc > 0 && m.chordInfo->getText().startsWith ("Click")) m.chordInfo->setText (juce::String (nc) + " chord(s) in the lane", juce::dontSendNotification);
        if (! proc.midiGuide.empty() && m.guideInfo->getText().startsWith ("Drop"))
            m.guideInfo->setText ("Guide: " + juce::String ((int) proc.midiGuide.notes().size()) + " notes (yellow outlines)", juce::dontSendNotification);
    }
}
