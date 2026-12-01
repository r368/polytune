#include "NoteEditor.h"
#include "Theme.h"
#include "notes/NoteTools.h"

using polytune::notes::Note;
using polytune::notes::NoteState;
using polytune::notes::NoteFx;

namespace
{
    juce::String noteName (float midi)
    {
        const int n = (int) std::lround (midi);
        return noteNameList()[((n % 12) + 12) % 12] + juce::String (n / 12 - (n < 0 ? 2 : 1));
    }

    juce::String centsText (float midi)
    {
        const int c = (int) std::lround ((midi - std::round (midi)) * 100.0f);
        if (c == 0) return juce::String (juce::CharPointer_UTF8 ("\xc2\xb1" "0c"));
        return (c > 0 ? "+" : juce::String (juce::CharPointer_UTF8 ("\xe2\x88\x92"))) + juce::String (std::abs (c)) + "c";
    }

    juce::String signedText (float v, int decimals, const juce::String& unit)
    {
        return (v > 0.0f ? "+" : "") + juce::String (v, decimals) + unit;
    }

    const juce::Colour formantColour { 0xffb66bff };
    const juce::Colour orange { 0xffff9a3c };

    // Off-pitch colour: green on pitch .. yellow .. red at 30 cents and more.
    juce::Colour offPitchColour (float cents)
    {
        const float a = juce::jlimit (0.0f, 1.0f, std::abs (cents) / 30.0f);
        return a < 0.5f ? juce::Colour (0xff4fe08a).interpolatedWith (juce::Colour (0xffffd24f), a * 2.0f)
                        : juce::Colour (0xffffd24f).interpolatedWith (juce::Colour (0xffff4f5e), (a - 0.5f) * 2.0f);
    }
}

//==============================================================================
PianoRoll::PianoRoll (PolyTuneProcessor& p) : proc (p)
{
    setWantsKeyboardFocus (true);
    startTimerHz (60);
}

juce::String PianoRoll::toolName (Tool t)
{
    switch (t)
    {
        case Tool::Main:       return "Main";
        case Tool::Center:     return "Pitch Center";
        case Tool::Modulation: return "Pitch Modulation";
        case Tool::Drift:      return "Pitch Drift";
        case Tool::Split:      return "Note Separation";
        case Tool::Amplitude:  return "Amplitude";
        case Tool::Formant:    return "Formant";
        case Tool::Transition: return "Pitch Transition";
        case Tool::Draw:       return "Draw Pitch";
        case Tool::Tilt:       return "Tilt";
        case Tool::Time:       return "Time";   // timeline features (D1)
    }
    return {};
}

float PianoRoll::xForTime (double t) const   { return keysW + (float) ((t - viewStart) * pxPerSec); }
double PianoRoll::timeForX (float x) const   { return viewStart + (double) (x - keysW) / pxPerSec; }
float PianoRoll::yForMidi (float m) const    { return rulerH + (midiTop - m) * pxPerSemi; }
float PianoRoll::midiForY (float y) const    { return midiTop - (y - rulerH) / pxPerSemi; }

float PianoRoll::displayPitch (const Note& n) const
{
    return n.state == NoteState::Manual ? n.editedPitch : n.originalCentre;
}

juce::Rectangle<float> PianoRoll::noteBounds (const Note& n) const
{
    const float x0 = xForTime (n.outStart()), x1 = xForTime (n.outEnd());   // timeline features: where it is heard
    const float half = juce::jmax (4.0f, pxPerSemi * 0.6f);
    return { x0, yForMidi (displayPitch (n)) - half, juce::jmax (3.0f, x1 - x0), half * 2.0f };
}

uint32_t PianoRoll::noteAt (juce::Point<float> pt) const
{
    // Caller holds the session lock. Prefer the note whose centre line is closest.
    const auto& notes = proc.noteHooks.session().notes();
    uint32_t best = 0; float bestD = 1.0e9f;
    for (const auto& n : notes)
    {
        const auto r = noteBounds (n);
        if (! r.contains (pt)) continue;
        const float d = std::abs (r.getCentreY() - pt.y);
        if (d < bestD) { bestD = d; best = n.id; }
    }
    return best;
}

uint32_t PianoRoll::noteAtTime (juce::Point<float> pt) const
{
    // Caller holds the session lock. DRAW: any note sounding at x, the one nearest in pitch (within 6 st).
    const double t = proc.noteHooks.session().toSrc (timeForX (pt.x));   // timeline features: source time
    const float m = midiForY (pt.y);
    uint32_t best = 0; float bestD = 6.0f;
    for (const auto& n : proc.noteHooks.session().notes())
    {
        if (t < n.start || t > n.end) continue;
        const float d = std::abs (displayPitch (n) - m);
        if (d < bestD) { bestD = d; best = n.id; }
    }
    return best;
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

juce::String PianoRoll::describe (const Note& n) const
{
    juce::String s = noteName (n.originalCentre) + " " + centsText (n.originalCentre)
                   + "   " + juce::String (n.end - n.start, 2) + " s";
    if (n.vibratoDepthCents > 1.0f)
        s << "   vibrato " << juce::String (juce::roundToInt (n.vibratoDepthCents)) << "c @ " << juce::String (n.vibratoRateHz, 1) << " Hz";
    switch (n.state)
    {
        case NoteState::Manual:
            s << "   ->  " << noteName (n.editedPitch) << " " << centsText (n.editedPitch)
              << "   modulation " << juce::roundToInt (n.modScale * 100.0f) << "%"
              << "   drift " << juce::roundToInt (n.driftScale * 100.0f) << "%";
            break;
        case NoteState::Bypass: s << "   (bypassed: left as sung)"; break;
        case NoteState::Auto:   s << "   (auto-tune)"; break;
    }
    if (n.fx.muted) s << "   MUTED";
    else if (n.fx.gainDb != 0.0f) s << "   " << signedText (n.fx.gainDb, 1, " dB");
    if (n.fx.formantSemis != 0.0f) s << "   formant " << signedText (n.fx.formantSemis, 1, " st");
    if (n.fx.tilt != 0.0f) s << "   tilt " << signedText (n.fx.tilt, 1, " st/s");
    if (n.fx.transIn > 0.0f || n.fx.transOut > 0.0f) s << "   transition " << juce::roundToInt (n.fx.transIn * 1000.0f) << "/" << juce::roundToInt (n.fx.transOut * 1000.0f) << " ms";
    if (! n.drawn.empty()) s << "   drawn";
    if (n.fx.octave != 0) s << "   octave fixed " << signedText ((float) n.fx.octave, 0, "");
    s << "   confidence " << juce::roundToInt (polytune::notes::NoteSession::noteConfidence (n) * 100.0f) << "%";
    return s;
}

float PianoRoll::selectionModulation() const
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    float sum = 0.0f; int n = 0;
    for (auto id : selection)
        if (auto* note = proc.noteHooks.session().findNote (id)) { sum += note->modScale; ++n; }
    return n > 0 ? sum / (float) n : 1.0f;
}

float PianoRoll::selectionDrift() const
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    float sum = 0.0f; int n = 0;
    for (auto id : selection)
        if (auto* note = proc.noteHooks.session().findNote (id)) { sum += note->driftScale; ++n; }
    return n > 0 ? sum / (float) n : 1.0f;
}

std::vector<uint32_t> PianoRoll::selectedOrAll() const
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    std::vector<uint32_t> ids;
    for (auto& n : proc.noteHooks.session().notes())
        if (selection.empty() || selection.count (n.id)) ids.push_back (n.id);
    return ids;
}

bool PianoRoll::selectionRange (double& t0, double& t1, bool heard) const
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    t0 = 1.0e12; t1 = -1.0e12;
    for (auto& n : proc.noteHooks.session().notes())
        if (selection.empty() || selection.count (n.id))
        {
            t0 = std::min (t0, heard ? std::min (n.start, n.outStart()) : n.start);
            t1 = std::max (t1, heard ? std::max (n.end, n.outEnd()) : n.end);
        }
    return t1 > t0;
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
        if (! gesture) history.checkpoint (s);
        for (auto id : ids)
            if (auto* n = s.findNote (id)) fn (s, *n);
        s.publish();
    }
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}

void PianoRoll::noteChanged()
{
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}

// ---- undo / redo ---------------------------------------------------------------------------
void PianoRoll::beginGesture()
{
    if (gesture) return;
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    history.begin (proc.noteHooks.session());
    gesture = true;
}

void PianoRoll::endGesture()
{
    if (! gesture) return;
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    history.commit (proc.noteHooks.session());
    gesture = false;
}

bool PianoRoll::undo()
{
    endGesture();
    bool ok;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        ok = history.undo (s);
        if (ok) s.publish();
        for (auto it = selection.begin(); it != selection.end();)
            it = s.findNote (*it) ? std::next (it) : selection.erase (it);
    }
    // ---- timeline features: with no note edit left, undo the last material move (clip follow, take choice) ----
    if (! ok && proc.undoMaterial())
    {
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            auto& s = proc.noteHooks.session();
            for (auto it = selection.begin(); it != selection.end();)
                it = s.findNote (*it) ? std::next (it) : selection.erase (it);
        }
        noteChanged();
        return true;   // the processor's status line names the step
    }
    // ---- end timeline features ----
    if (onInfo) onInfo (ok ? "Undo" : "Nothing to undo");
    noteChanged();
    return ok;
}

bool PianoRoll::redo()
{
    endGesture();
    bool ok;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        ok = history.redo (s);
        if (ok) s.publish();
        for (auto it = selection.begin(); it != selection.end();)
            it = s.findNote (*it) ? std::next (it) : selection.erase (it);
    }
    // ---- timeline features: with no note edit left, redo the last material move (clip follow, take choice) ----
    if (! ok && proc.redoMaterial())
    {
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            auto& s = proc.noteHooks.session();
            for (auto it = selection.begin(); it != selection.end();)
                it = s.findNote (*it) ? std::next (it) : selection.erase (it);
        }
        noteChanged();
        return true;   // the processor's status line names the step
    }
    // ---- end timeline features ----
    if (onInfo) onInfo (ok ? "Redo" : "Nothing to redo");
    noteChanged();
    return ok;
}

bool PianoRoll::canUndo() { { std::lock_guard<std::mutex> lock (proc.sessionMutex); if (history.canUndo (proc.noteHooks.session())) return true; } return proc.canUndoMaterial(); }   // + timeline: material
bool PianoRoll::canRedo() { { std::lock_guard<std::mutex> lock (proc.sessionMutex); if (history.canRedo (proc.noteHooks.session())) return true; } return proc.canRedoMaterial(); }

// ---- note edits ----------------------------------------------------------------------------
void PianoRoll::transposeSelection (float semis)
{
    editSelection ([this, semis] (auto& s, const Note& n)
    {
        const float base = n.state == NoteState::Manual ? n.editedPitch : snapPitch (n.originalCentre);
        s.setEditedPitch (n.id, base + semis);
    });
}

void PianoRoll::setDetail (float d)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        if (! gesture) history.checkpoint (s);
        s.setDetail (d);
        s.publish();
        // Drop selected ids that no longer exist after re-segmentation.
        for (auto it = selection.begin(); it != selection.end();)
            it = s.findNote (*it) == nullptr ? selection.erase (it) : std::next (it);
    }
    noteChanged();
}

void PianoRoll::correctPitchMacro (float centreAmount, float driftAmount)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<uint32_t> ids (selection.begin(), selection.end());
        if (ids.empty())
            for (auto& n : s.notes()) ids.push_back (n.id);   // nothing selected = act on everything
        if (! gesture) history.checkpoint (s);
        if (centreAmount > 0.0f) s.correctPitchCentre (ids, centreAmount, [this] (float m) { return snapPitch (m); });
        if (driftAmount > 0.0f)  s.correctPitchDrift (ids, driftAmount);
        s.publish();
    }
    noteChanged();
}

void PianoRoll::centerSelection()
{
    editSelection ([this] (auto& s, const Note& n) { s.setEditedPitch (n.id, snapPitch (n.originalCentre)); });
}

void PianoRoll::snapSelectionToScale()
{
    const bool was = snapToScale;
    snapToScale = true;     // always the scale here, whatever the drag-snap setting is
    editSelection ([this] (auto& s, const Note& n)
    {
        // Phase 3 (C8): with SNAP: CHORD TONES, notes under a chord go to its nearest chord tone
        const double a = n.stableEnd > n.stableStart ? n.stableStart : n.start, b = n.stableEnd > n.stableStart ? n.stableEnd : n.end;
        s.setEditedPitch (n.id, proc.chordSnap.load() ? proc.snapToChordOrScale (n.originalCentre, a, b) : snapPitch (n.originalCentre));
    });
    snapToScale = was;
    if (onInfo) onInfo ("Snapped " + juce::String (selection.empty() ? "all notes" : juce::String ((int) selection.size()) + " notes")
                        + " to the scale. Fine-tune any note with Alt+drag or the PITCH CENTER tool.");
}

void PianoRoll::setModulationSelection (float scale)
{
    editSelection ([this, scale] (auto& s, const Note& n)
    {
        if (n.state != NoteState::Manual) s.setEditedPitch (n.id, snapPitch (n.originalCentre));
        s.setModulation (n.id, scale);
    });
}

void PianoRoll::setDriftSelection (float scale)
{
    editSelection ([this, scale] (auto& s, const Note& n)
    {
        if (n.state != NoteState::Manual) s.setEditedPitch (n.id, snapPitch (n.originalCentre));
        s.setDrift (n.id, scale);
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

void PianoRoll::setGainSelection (float db)       { editSelection ([db] (auto& s, const Note& n) { s.setGainDb (n.id, db); }); }
void PianoRoll::setMutedSelection (bool m)        { editSelection ([m] (auto& s, const Note& n) { s.setMuted (n.id, m); }); }
void PianoRoll::setFadesSelection (float a, float b) { editSelection ([a, b] (auto& s, const Note& n) { s.setFades (n.id, a, b); }); }
void PianoRoll::setFormantSelection (float st)    { editSelection ([st] (auto& s, const Note& n) { s.setFormant (n.id, st); }); }
void PianoRoll::setTransitionSelection (float a, float b, float shape)
{
    editSelection ([a, b, shape] (auto& s, const Note& n) { s.setTransition (n.id, a, b, shape); });
}
void PianoRoll::setTiltSelection (float st)
{
    editSelection ([st] (auto& s, const Note& n) { s.setTilt (n.id, st, n.fx.tilt != 0.0f ? n.fx.tiltAnchor : 0.5 * (n.start + n.end)); });
}
void PianoRoll::straightenSelection()
{
    editSelection ([this] (auto& s, const Note& n)
    {
        if (n.state != NoteState::Manual) s.setEditedPitch (n.id, snapPitch (n.originalCentre));
        s.setDrift (n.id, 0.0f);
        s.setTilt (n.id, 0.0f, 0.5 * (n.start + n.end));
    });
}
void PianoRoll::setVibratoSelection (float rate, float add, float addRate)
{
    editSelection ([=] (auto& s, const Note& n) { s.setVibrato (n.id, rate, add, addRate); });
}
void PianoRoll::fixOctaveSelection (int semis)    { editSelection ([semis] (auto& s, const Note& n) { s.fixOctave (n.id, semis); }); }
void PianoRoll::clearDrawnSelection()             { editSelection ([] (auto& s, const Note& n) { s.clearDrawn (n.id); }); }

void PianoRoll::levelSelection (float amount)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<uint32_t> ids (selection.begin(), selection.end());
        if (ids.empty()) for (auto& n : s.notes()) ids.push_back (n.id);
        if (! gesture) history.checkpoint (s);
        const int changed = s.levelNotes (ids, amount);
        s.publish();
        if (onInfo) onInfo ("LEVELING: " + juce::String (changed) + " notes evened out by " + juce::String (juce::roundToInt (amount * 100.0f)) + "%");
    }
    noteChanged();
}

void PianoRoll::mergeSelection()
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<std::pair<double, uint32_t>> sel;
        for (auto id : selection) if (auto* n = s.findNote (id)) sel.push_back ({ n->start, id });
        std::sort (sel.begin(), sel.end());
        if (sel.size() >= 2)
        {
            if (! gesture) history.checkpoint (s);
            const uint32_t keep = sel[0].second;
            for (size_t i = 1; i < sel.size(); ++i) s.merge (keep, sel[i].second);
            selection = { keep };
            s.publish();
        }
    }
    noteChanged();
}

void PianoRoll::selectAll()
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        selection.clear();
        for (auto& n : proc.noteHooks.session().notes()) selection.insert (n.id);
    }
    noteChanged();
}

// ---- off-pitch report ------------------------------------------------------------------------
int PianoRoll::findOffPitch (int n)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        offPitch = polytune::notes::offPitchNotes (proc.noteHooks.session(), [this] (float m) { return proc.snapToScale (m); },
                                                    (size_t) juce::jmax (1, n), {});
    }
    offIndex = 0;
    std::set<uint32_t> ids;
    for (auto& o : offPitch) ids.insert (o.id);
    selection = ids;
    colourByPitch = true;
    noteChanged();
    return (int) offPitch.size();
}

void PianoRoll::nextOffPitch()
{
    if (offPitch.empty()) findOffPitch (5);
    if (offPitch.empty()) return;
    const auto o = offPitch[offIndex % offPitch.size()];
    ++offIndex;
    double t = 0.0; juce::String text;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const auto* n = proc.noteHooks.session().findNote (o.id);
        if (n == nullptr) return;
        t = 0.5 * (n->start + n->end);
        midiTop = displayPitch (*n) + (float) (getHeight() - rulerH) * 0.5f / pxPerSemi;
        text = "Off-pitch " + juce::String ((int) ((offIndex - 1) % offPitch.size()) + 1) + "/" + juce::String ((int) offPitch.size())
             + ": " + juce::String (o.cents > 0 ? "+" : "") + juce::String (juce::roundToInt (o.cents)) + " cents.  " + describe (*n);
    }
    selection = { o.id };
    const double span = (double) ((float) getWidth() - keysW) / pxPerSec;
    viewStart = t - span * 0.5;
    followSuspended = true;
    if (onInfo) onInfo (text);
    noteChanged();
}

void PianoRoll::auditionNote (uint32_t id)
{
    if (! audition || proc.transportPlaying.load()) return;
    double t0 = 0.0, t1 = 0.0;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const auto* n = proc.noteHooks.session().findNote (id);
        if (n == nullptr) return;
        t0 = n->start; t1 = n->end;
    }
    if (! proc.audioStore.hasAudio (t0) && ! proc.audioStore.hasAudio (t1))
    {
        if (onInfo) onInfo ("No audio stored for this note. Play this section once more (AUTO CAPTURE) or IMPORT AUDIO to hear notes here.");
        return;
    }
    proc.startPreview (t0, t1, true);
    if (onPlaybackChanged) onPlaybackChanged();
}

bool PianoRoll::isPlaying() const { return proc.isPreviewing() && ! proc.isPreviewLooping(); }

void PianoRoll::togglePlayback()
{
    if (isPlaying()) proc.stopPreview();
    else if (! proc.transportPlaying.load())
    {
        double end = cursorTime + 1.0;
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            for (const auto& n : proc.noteHooks.session().notes()) end = std::max (end, n.end + 0.5);
        }
        followSuspended = false;
        if (followPlayhead) revealTime (cursorTime);
        proc.startPreview (cursorTime, end, false);
        if (! proc.audioStore.hasAudio (cursorTime) && onInfo)
            onInfo ("Nothing stored at the playhead. Audio is kept from captured passes and imports (and saved with the project).");
    }
    if (onPlaybackChanged) onPlaybackChanged();
    repaint();
}

void PianoRoll::clearAll()
{
    proc.stopPreview();
    proc.audioStore.clear();
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        proc.noteHooks.session().clear();
        proc.noteHooks.session().publish();
        proc.noteHooks.syncCoverage();
    }
    selection.clear();
    offPitch.clear();
    noteChanged();
}

void PianoRoll::zoomToFit()
{
    std::lock_guard<std::mutex> lock (proc.sessionMutex);
    const auto& notes = proc.noteHooks.session().notes();
    if (notes.empty()) return;
    double t0 = 1e9, t1 = -1e9; float lo = 200, hi = -200;
    for (auto& n : notes)
    {
        t0 = std::min (t0, std::min (n.start, n.outStart())); t1 = std::max (t1, std::max (n.end, n.outEnd()));   // + timeline: heard times
        lo = std::min (lo, std::min (n.originalCentre, displayPitch (n)));
        hi = std::max (hi, std::max (n.originalCentre, displayPitch (n)));
    }
    const float w = (float) getWidth() - keysW, h = (float) getHeight() - rulerH;
    pxPerSec = juce::jlimit (5.0, 4000.0, (double) w / juce::jmax (0.25, t1 - t0) * 0.94);
    viewStart = t0 - (double) w * 0.03 / pxPerSec;
    pxPerSemi = juce::jlimit (6.0f, 48.0f, h / juce::jmax (8.0f, hi - lo + 5.0f));
    midiTop = hi + 2.5f + (h / pxPerSemi - (hi - lo + 5.0f)) * 0.5f;
    followSuspended = true;
    repaint();
}

void PianoRoll::zoomToRange (double t0, double t1)
{
    if (! (t1 > t0) || getWidth() <= (int) keysW) return;
    float lo = 200, hi = -200;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        for (auto& n : proc.noteHooks.session().notes())
        {
            if (n.end <= t0 || n.start >= t1) continue;
            lo = std::min (lo, std::min (n.originalCentre, displayPitch (n)));
            hi = std::max (hi, std::max (n.originalCentre, displayPitch (n)));
        }
    }
    const float w = (float) getWidth() - keysW, h = (float) getHeight() - rulerH;
    pxPerSec = juce::jlimit (5.0, 4000.0, (double) w / juce::jmax (0.25, t1 - t0) * 0.94);
    viewStart = t0 - (double) w * 0.03 / pxPerSec;
    if (hi >= lo)
    {
        pxPerSemi = juce::jlimit (6.0f, 48.0f, h / juce::jmax (8.0f, hi - lo + 5.0f));
        midiTop = hi + 2.5f + (h / pxPerSemi - (hi - lo + 5.0f)) * 0.5f;
    }
    followSuspended = true;
    repaint();
}

void PianoRoll::revealTime (double t)
{
    const double span = (double) ((float) getWidth() - keysW) / pxPerSec;
    if (t < viewStart + span * 0.05 || t > viewStart + span * 0.95) viewStart = t - span * 0.3;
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
    const bool daw = proc.transportPlaying.load();
    const double ph = proc.playheadSeconds.load();
    const double pv = proc.previewPos.load();

    // The DAW stopped, or its cursor was moved while stopped: PolyTune's playhead snaps to it and
    // the view is pulled there.
    if (! daw && (wasDawPlaying || std::abs (ph - lastHostPos) > 1.0e-3))
    {
        cursorTime = juce::jmax (0.0, ph);
        if (followPlayhead) revealTime (cursorTime);
        changed = true;
    }
    if (daw && ! wasDawPlaying) followSuspended = false;     // a new playback re-engages FOLLOW
    lastHostPos = ph;
    wasDawPlaying = daw;

    // Real-time follow: what is playing (the DAW, or PolyTune's own PLAY) stays in view. The line
    // moves to 30% of the width, then the view scrolls continuously under it.
    const bool ownPlay = pv >= 0.0 && ! proc.isPreviewLooping();
    if (followPlayhead && ! followSuspended && (daw || ownPlay))
    {
        const double pos = daw ? ph : pv;
        const double span = (double) ((float) getWidth() - keysW) / pxPerSec;
        if (pos < viewStart || pos > viewStart + span) viewStart = pos - span * 0.3;    // jumped: pull the view there
        else if (pos > viewStart + span * 0.3) viewStart = pos - span * 0.3;            // scroll along smoothly
        changed = true;
    }
    if (daw) changed = true;
    if (changed || proc.noteHooks.captureArmed.load() || pv >= 0.0 || wasPreviewing) repaint();
    wasPreviewing = pv >= 0.0;
    if (viewStart != lastViewStart || pxPerSec != lastPxPerSec)   // Phase 3: the chord lane follows the view
    {
        lastViewStart = viewStart; lastPxPerSec = pxPerSec;
        if (onViewChanged) onViewChanged();
    }
}

//==============================================================================
void PianoRoll::paintNote (juce::Graphics& g, const Note& n, bool soloVoice, float waveNorm)
{
    // ---- timeline features (D1): a note with a timing edit is drawn where it is heard (its drawing
    // in source time mapped linearly onto [outStart, outEnd]), with a dashed outline where it was sung ----
    if (n.isTimed() && n.end > n.start)
    {
        const float sx0 = xForTime (n.start), sx1 = xForTime (n.end), ox0 = xForTime (n.outStart()), ox1 = xForTime (n.outEnd());
        const float half = juce::jmax (4.0f, pxPerSemi * 0.6f), ycT = yForMidi (displayPitch (n));
        juce::Path ghost;
        ghost.addRoundedRectangle (sx0, ycT - half, juce::jmax (3.0f, sx1 - sx0), half * 2.0f, 4.0f);
        juce::Path dashed;
        const float dash[] = { 3.0f, 3.0f };
        juce::PathStrokeType (1.0f).createDashedStroke (dashed, ghost, dash, 2);
        g.setColour (colours::text.withAlpha (0.3f));
        g.fillPath (dashed);
        {
            juce::Graphics::ScopedSaveState save (g);
            g.addTransform (juce::AffineTransform::translation (-sx0, 0.0f)
                                .scaled ((ox1 - ox0) / juce::jmax (1.0e-3f, sx1 - sx0), 1.0f)
                                .translated (ox0, 0.0f));
            Note plain = n;
            plain.timeIn = plain.timeOut = 0.0;
            paintNote (g, plain, soloVoice, waveNorm);
        }
        g.setColour (juce::Colour (0xff4fd2ff));   // a cyan bar above the blob marks a timing edit
        g.fillRect (juce::Rectangle<float> (ox0, ycT - half - 4.0f, juce::jmax (2.0f, ox1 - ox0), 2.0f));
        return;
    }
    // ---- end timeline features ----
    auto& s = proc.noteHooks.session();
    const float pitch = displayPitch (n);
    const float yc = yForMidi (pitch);
    const float x0 = xForTime (n.start), x1 = xForTime (n.end);
    const float maxHalf = juce::jmax (5.0f, pxPerSemi * 0.85f);
    const bool sel = selection.count (n.id) > 0;
    const bool hov = n.id == hovered;
    const auto& fx = n.fx;

    juce::Colour base = colours::voice (n.voice);
    if (n.state == NoteState::Bypass) base = colours::dim;
    if (colourByPitch)
        base = offPitchColour (polytune::notes::offPitchCents (n, [this] (float m) { return proc.snapToScale (m); }));

    // The blob is as tall as the note will sound: waveform x the note's gain and fades.
    auto levelAt = [&] (double t) { return fx.muted ? 0.12f : juce::jlimit (0.05f, 2.0f, n.gainAt (t)); };

    // ---- Blob: the note's waveform (mono material) or loudness envelope (chords) ----------
    const int steps = juce::jlimit (2, 4000, (int) ((x1 - x0) / 1.5f));
    std::vector<float> up ((size_t) steps + 1), dn ((size_t) steps + 1);
    if (showWaveform && soloVoice)
    {
        s.waveform (n.start, n.end, steps, waveScratch);
        for (int i = 0; i <= steps; ++i)
        {
            const auto& pr = waveScratch[(size_t) juce::jmin (i, steps - 1)];
            up[(size_t) i] = juce::jlimit (0.0f, 1.0f, pr.second * waveNorm);
            dn[(size_t) i] = juce::jlimit (0.0f, 1.0f, -pr.first * waveNorm);
        }
    }
    else
    {
        const float ref = waveNorm > 0.0f ? waveNorm : 1.0f;
        for (int i = 0; i <= steps; ++i)
        {
            const double t = n.start + (n.end - n.start) * (double) i / (double) steps;
            const float a = juce::jlimit (0.0f, 1.0f, s.noteEnvelope (n, t) * ref * 1.41f);
            up[(size_t) i] = dn[(size_t) i] = a;
        }
    }
    // Light smoothing so the outline reads as an organic waveform rather than steps.
    for (auto* v : { &up, &dn })
    {
        auto src = *v;
        for (size_t i = 0; i < src.size(); ++i)
        {
            float sum = 0.0f; int cnt = 0;
            for (int k = -2; k <= 2; ++k)
            {
                const auto j = (long) i + k;
                if (j >= 0 && j < (long) src.size()) { sum += src[(size_t) j]; ++cnt; }
            }
            (*v)[i] = sum / (float) cnt;
        }
    }
    if (fx.hasLevelEdits())
        for (int i = 0; i <= steps; ++i)
        {
            const float l = levelAt (n.start + (n.end - n.start) * (double) i / (double) steps);
            up[(size_t) i] *= l; dn[(size_t) i] *= l;
        }
    // Rounded ends like a blob (about 12 ms or 6 px taper).
    const float taperPx = juce::jmin ((x1 - x0) * 0.25f, juce::jmax (6.0f, (float) (0.012 * pxPerSec)));
    juce::Path blob;
    for (int i = 0; i <= steps; ++i)
    {
        const float x = x0 + (x1 - x0) * (float) i / (float) steps;
        const float edge = juce::jmin (x - x0, x1 - x);
        const float taper = taperPx > 0.0f ? std::sin (juce::MathConstants<float>::halfPi * juce::jlimit (0.0f, 1.0f, edge / taperPx)) : 1.0f;
        const float h = juce::jmax (1.5f, up[(size_t) i] * maxHalf) * taper;
        if (i == 0) blob.startNewSubPath (x, yc - h); else blob.lineTo (x, yc - h);
    }
    for (int i = steps; i >= 0; --i)
    {
        const float x = x0 + (x1 - x0) * (float) i / (float) steps;
        const float edge = juce::jmin (x - x0, x1 - x);
        const float taper = taperPx > 0.0f ? std::sin (juce::MathConstants<float>::halfPi * juce::jlimit (0.0f, 1.0f, edge / taperPx)) : 1.0f;
        blob.lineTo (x, yc + juce::jmax (1.5f, dn[(size_t) i] * maxHalf) * taper);
    }
    blob.closeSubPath();

    float fillA = n.state == NoteState::Manual ? 0.62f : (n.state == NoteState::Bypass ? 0.25f : 0.42f);
    if (fx.muted) fillA = 0.08f;
    g.setColour (base.withAlpha (sel ? juce::jmin (0.85f, fillA + 0.2f) : fillA));
    g.fillPath (blob);
    g.setColour (sel ? colours::text : base.withAlpha (hov ? 1.0f : 0.8f));
    if (fx.muted)
    {
        juce::Path dashed; const float dash[] = { 4.0f, 3.0f };
        juce::PathStrokeType (1.2f).createDashedStroke (dashed, blob, dash, 2);
        g.fillPath (dashed);
    }
    else g.strokePath (blob, juce::PathStrokeType (sel ? 1.6f : 1.0f));

    // ---- Pitch-center line: where the main (stable) part of the note sits -------------------
    const float sx0 = xForTime (juce::jmax (n.start, n.stableStart));
    const float sx1 = xForTime (juce::jmin (n.end, n.stableEnd));
    g.setColour (colours::text.withAlpha (0.35f));
    {
        juce::Path full; full.startNewSubPath (x0, yc); full.lineTo (x1, yc);
        juce::Path dashed; const float dash[] = { 3.0f, 3.0f };
        juce::PathStrokeType (1.0f).createDashedStroke (dashed, full, dash, 2);
        g.fillPath (dashed);
    }
    g.setColour (sel ? colours::text : colours::bg.withAlpha (0.9f));
    g.fillRect (juce::Rectangle<float> (sx0, yc - 1.5f, juce::jmax (1.0f, sx1 - sx0), 3.0f));
    g.setColour (base.brighter (0.6f));
    g.fillRect (juce::Rectangle<float> (sx0, yc - 0.75f, juce::jmax (1.0f, sx1 - sx0), 1.5f));
    g.fillRect (juce::Rectangle<float> (sx0 - 1.0f, yc - 4.0f, 2.0f, 8.0f));
    g.fillRect (juce::Rectangle<float> (sx1 - 1.0f, yc - 4.0f, 2.0f, 8.0f));

    // ---- Tool overlays ----------------------------------------------------------------------
    // Formant beam (Formant tool, or an edited formant): a bar above / below the centre line.
    if (fx.formantSemis != 0.0f || tool == Tool::Formant)
    {
        const float by = yc - juce::jlimit (-1.0f, 1.0f, fx.formantSemis / 12.0f) * maxHalf;   // inside the blob, up = brighter
        g.setColour (formantColour.withAlpha (fx.formantSemis != 0.0f ? 0.95f : 0.45f));
        g.fillRoundedRectangle (juce::Rectangle<float> (sx0, by - 2.0f, juce::jmax (4.0f, sx1 - sx0), 4.0f), 2.0f);
        if (fx.formantSemis != 0.0f && x1 - x0 > 30.0f)
        {
            g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
            g.drawText ("F " + signedText (fx.formantSemis, 1, ""), juce::Rectangle<float> (sx0, by - 14.0f, 60.0f, 11.0f), juce::Justification::centredLeft);
        }
    }
    // Fades and gain (Amplitude tool, or edited).
    if (fx.fadeIn > 0.0f || fx.fadeOut > 0.0f || tool == Tool::Amplitude)
    {
        g.setColour (colours::text.withAlpha (0.7f));
        const float yb = yc + maxHalf, yt = yc - maxHalf;
        if (fx.fadeIn > 0.0f)  g.drawLine (x0, yb, xForTime (n.start + fx.fadeIn), yt, 1.2f);
        if (fx.fadeOut > 0.0f) g.drawLine (xForTime (n.end - fx.fadeOut), yt, x1, yb, 1.2f);
    }
    if ((fx.gainDb != 0.0f || fx.muted || tool == Tool::Amplitude) && x1 - x0 > 30.0f)
    {
        g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
        g.setColour (fx.muted ? juce::Colour (0xffff4f5e) : colours::text.withAlpha (0.8f));
        g.drawText (fx.muted ? juce::String ("MUTE") : signedText (fx.gainDb, 1, " dB"),
                    juce::Rectangle<float> (x0 + 2.0f, yc + maxHalf + 1.0f, 70.0f, 11.0f), juce::Justification::centredLeft);
    }
    // Transition ramps (Transition tool, or edited).
    if (fx.transIn > 0.0f || fx.transOut > 0.0f || tool == Tool::Transition)
    {
        g.setColour (orange.withAlpha (0.9f));
        const float yb = yc + maxHalf * 0.6f;
        const float xi = xForTime (n.start + fx.transIn), xo = xForTime (n.end - fx.transOut);
        g.fillRect (juce::Rectangle<float> (x0, yb, juce::jmax (2.0f, xi - x0), 3.0f));
        g.fillRect (juce::Rectangle<float> (xo, yb, juce::jmax (2.0f, x1 - xo), 3.0f));
    }
    // Tilt anchor.
    if (fx.tilt != 0.0f || tool == Tool::Tilt)
    {
        const float ax = xForTime (fx.tilt != 0.0f ? fx.tiltAnchor : 0.5 * (n.start + n.end));
        g.setColour (colours::accent.withAlpha (0.9f));
        g.fillEllipse (ax - 3.0f, yc - 3.0f, 6.0f, 6.0f);
    }
    // Drawn pitch curve.
    if (! n.drawn.empty())
    {
        juce::Path d;
        for (size_t i = 0; i < n.drawn.size(); ++i)
        {
            const juce::Point<float> p (xForTime (n.drawn[i].time), yForMidi (n.drawn[i].midi));
            if (i == 0) d.startNewSubPath (p); else d.lineTo (p);
        }
        juce::Path dashed; const float dash[] = { 2.0f, 3.0f };
        juce::PathStrokeType (1.5f).createDashedStroke (dashed, d, dash, 2);
        g.setColour (juce::Colour (0xffffd24f));
        g.fillPath (dashed);
    }

    // ---- Label -----------------------------------------------------------------------------
    if (x1 - x0 > 44.0f && pxPerSemi >= 9.0f)
    {
        juce::String label = n.state == NoteState::Manual
                               ? noteName (n.editedPitch) + (std::abs (n.editedPitch - std::round (n.editedPitch)) > 0.005f ? " " + centsText (n.editedPitch) : juce::String())
                               : noteName (n.originalCentre) + " " + centsText (n.originalCentre);
        if (fx.octave != 0) label << "  oct" << signedText ((float) fx.octave, 0, "");
        const float conf = polytune::notes::NoteSession::noteConfidence (n);
        if (conf < 0.5f) label << "  ?";
        g.setFont (juce::FontOptions (10.5f, juce::Font::bold));
        g.setColour (conf < 0.5f ? juce::Colour (0xffffb04f) : colours::text.withAlpha (0.85f));
        g.drawText (label, juce::Rectangle<float> (x0 + 2.0f, yc - maxHalf - 13.0f, juce::jmax (60.0f, x1 - x0), 12.0f),
                    juce::Justification::centredLeft, false);
    }
}

// Melodyne-style pitch trace: ONE continuous line per voice that runs through every note and
// the transitions between them (it only breaks where the singing actually stops).
//  - white over the stable "main" part of each note,
//  - thicker orange where the pitch is moving: scoops, falls and note-to-note transitions,
//  - a faint grey ghost of what was sung wherever an edit has moved the line.
void PianoRoll::paintThroughLines (juce::Graphics& g, const polytune::notes::NoteSession& s, double t0, double t1)
{
    const double pad = 0.25;
    // ---- timeline features (D1): the lines are drawn where they are heard (timing edits) ----
    const bool timed = s.hasTiming();
    if (timed) { t0 = s.toSrc (t0); t1 = s.toSrc (t1); }
    auto xForTime = [this, &s, timed] (double t) { return PianoRoll::xForTime (timed ? s.toOut (t) : t); };
    // ---- end timeline features ----
    for (int v = 0; v < s.numVoices(); ++v)
    {
        s.voiceTrack (v, t0 - pad, t1 + pad, trackScratch);
        s.editedTrack (v, t0 - pad, t1 + pad, editedScratch);
        if (editedScratch.size() < 2) continue;

        // Notes of this voice, in time order, to classify points as stable or moving.
        std::vector<const Note*> vn;
        for (const auto& n : s.notes()) if (n.voice == v && n.end >= t0 - pad && n.start <= t1 + pad) vn.push_back (&n);
        std::sort (vn.begin(), vn.end(), [] (const Note* a, const Note* b) { return a->start < b->start; });

        juce::Path ghost, stable, moving;
        bool ghostDown = false, edited = false;
        for (size_t i = 0; i < trackScratch.size(); ++i)
        {
            const auto& pt = trackScratch[i];
            if (polytune::notes::NoteSession::isTrackBreak (pt)) { ghostDown = false; continue; }
            const juce::Point<float> p (xForTime (pt.time), yForMidi (pt.midi));
            if (! ghostDown) ghost.startNewSubPath (p); else ghost.lineTo (p);
            ghostDown = true;
        }

        size_t ni = 0;
        int prevKind = -1;           // 0 stable, 1 moving, -1 pen up
        juce::Point<float> prev;
        for (size_t i = 0; i < editedScratch.size(); ++i)
        {
            const auto& pt = editedScratch[i];
            if (polytune::notes::NoteSession::isTrackBreak (pt)) { prevKind = -1; continue; }
            while (ni < vn.size() && vn[ni]->end < pt.time) ++ni;
            const Note* n = (ni < vn.size() && vn[ni]->start <= pt.time) ? vn[ni] : nullptr;
            const bool st = n != nullptr && pt.time >= n->stableStart && pt.time <= n->stableEnd;
            if (n != nullptr && n->state == NoteState::Manual) edited = true;

            const juce::Point<float> p (xForTime (pt.time), yForMidi (pt.midi));
            const int kind = st ? 0 : 1;
            auto& path = st ? stable : moving;
            if (prevKind != kind) path.startNewSubPath (prevKind >= 0 ? prev : p);
            path.lineTo (p);
            prevKind = kind;
            prev = p;
        }

        if (edited)
        {
            g.setColour (colours::text.withAlpha (0.2f));
            g.strokePath (ghost, juce::PathStrokeType (1.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        const auto rs = juce::PathStrokeType::rounded;
        const auto cj = juce::PathStrokeType::curved;
        g.setColour (colours::bg.withAlpha (0.6f));
        g.strokePath (stable, juce::PathStrokeType (3.2f, cj, rs));
        g.strokePath (moving, juce::PathStrokeType (4.2f, cj, rs));
        g.setColour (orange);            // Melodyne-like orange for transitions / deviations
        g.strokePath (moving, juce::PathStrokeType (2.2f, cj, rs));
        g.setColour (colours::text);
        g.strokePath (stable, juce::PathStrokeType (1.4f, cj, rs));
    }
}

void PianoRoll::paint (juce::Graphics& g)
{
    auto area = getLocalBounds().toFloat();
    g.setColour (colours::panel);
    g.fillRoundedRectangle (area, 8.0f);
    const auto mask = proc.currentMask();

    // Note lanes + keyboard
    const int topNote = (int) std::ceil (midiTop) + 1;
    const int botNote = (int) std::floor (midiForY (area.getBottom())) - 1;
    for (int n = botNote; n <= topNote; ++n)
    {
        const float y0 = yForMidi ((float) n + 0.5f), y1 = yForMidi ((float) n - 0.5f);
        if (y1 < rulerH) continue;
        const int pc = ((n % 12) + 12) % 12;
        const bool black = noteNameList()[pc].containsChar ('#');
        g.setColour (mask[(size_t) pc] ? colours::panelHi.withAlpha (0.5f) : colours::bg.withAlpha (black ? 0.5f : 0.25f));
        g.fillRect (keysW, juce::jmax (rulerH, y0), area.getWidth() - keysW, y1 - juce::jmax (rulerH, y0));
        g.setColour (colours::panelHi.withAlpha (0.6f));
        g.drawHorizontalLine ((int) y1, keysW, area.getRight());
        if (pc == 0)
        {
            g.setColour (colours::dim.withAlpha (0.5f));
            g.drawHorizontalLine ((int) y1, keysW, area.getRight());
        }
        g.setColour (black ? colours::bg : colours::text.withAlpha (0.85f));
        g.fillRect (0.0f, juce::jmax (rulerH, y0), keysW - 2.0f, y1 - juce::jmax (rulerH, y0) - 0.5f);
        if (mask[(size_t) pc])
        {
            g.setColour (colours::accent);
            g.fillRect (keysW - 5.0f, juce::jmax (rulerH, y0), 3.0f, y1 - juce::jmax (rulerH, y0) - 0.5f);
        }
        if (pxPerSemi >= 9.0f && (pc == 0 || pxPerSemi >= 13.0f))
        {
            g.setColour (black ? colours::dim : colours::bg);
            g.setFont (juce::FontOptions (juce::jmin (11.0f, pxPerSemi - 2.0f)));
            g.drawText (noteName ((float) n), juce::Rectangle<float> (3.0f, y0, keysW - 8.0f, y1 - y0), juce::Justification::centredLeft);
        }
    }

    // Ruler
    g.setColour (colours::bg);
    g.fillRect (keysW, 0.0f, area.getWidth() - keysW, rulerH);
    const double span = (double) (area.getWidth() - keysW) / pxPerSec;
    double step = 0.1;
    for (double st : { 0.05, 0.1, 0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 30.0, 60.0 }) { step = st; if (span / st < 14.0) break; }
    g.setFont (juce::FontOptions (10.0f));
    for (double t = std::floor (viewStart / step) * step; t < viewStart + span; t += step)
    {
        const float x = xForTime (t);
        if (x < keysW) continue;
        g.setColour (colours::panelHi);
        g.drawVerticalLine ((int) x, rulerH, area.getBottom());
        g.setColour (colours::dim);
        const int mins = (int) std::floor (t / 60.0);
        const double secs = t - mins * 60.0;
        g.drawText (juce::String (mins) + ":" + (secs < 10.0 ? "0" : "") + juce::String (secs, step < 1.0 ? 2 : 0),
                    juce::Rectangle<float> (x + 3.0f, 0.0f, 70.0f, rulerH), juce::Justification::centredLeft);
    }

    {
        const float cx = xForTime (cursorTime);
        if (cx >= keysW)
        {
            juce::Path tri; tri.addTriangle (cx - 6.0f, 2.0f, cx + 6.0f, 2.0f, cx, rulerH - 2.0f);
            g.setColour (colours::accent);
            g.fillPath (tri);
        }
    }

    g.saveState();
    g.reduceClipRegion (juce::Rectangle<int> ((int) keysW, (int) rulerH, getWidth() - (int) keysW, getHeight() - (int) rulerH));
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const auto& s = proc.noteHooks.session();
        const double tEnd = viewStart + span;

        // Imported section: a faint band on the ruler-side of the lanes.
        if (proc.hasImport())
        {
            const float ix0 = xForTime (proc.lastImportStart());
            g.setColour (colours::accent.withAlpha (0.05f));
            g.fillRect (juce::Rectangle<float> (ix0, rulerH, 2.0f, area.getHeight() - rulerH));
        }

        if (s.notes().empty())
        {
            g.setColour (colours::dim);
            g.setFont (juce::FontOptions (15.0f));
            g.drawFittedText ("Play your track in the DAW: with AUTO on, every section that has no notes yet is captured.\n"
                              "Or drop an audio file here (or IMPORT AUDIO) to get all its notes at once, without playing it.\n"
                              "Each note appears as a blob shaped by its waveform, with its pitch curve on top. Drag notes to override the auto-tune.",
                              getLocalBounds().reduced (60, 40), juce::Justification::centred, 4);
        }

        // Normalise blob size to the loudest visible material, as Melodyne does.
        const bool solo = s.numVoices() <= 1;
        float norm = 1.0f;
        if (solo)
        {
            s.waveform (viewStart, tEnd, 256, waveScratch);
            float pk = 1.0e-4f;
            for (auto& pr : waveScratch) pk = std::max (pk, std::max (std::abs (pr.first), std::abs (pr.second)));
            norm = 1.0f / pk;
        }
        else
        {
            float pk = 1.0e-4f;
            for (const auto& n : s.notes()) if (n.end >= viewStart && n.start <= tEnd) pk = std::max (pk, n.peakAmp);
            norm = 1.0f / (pk * 1.41f);
        }

        paintPeerUnderlay (g, viewStart, tEnd);   // Phase 3 (C7): linked tracks behind this one
        // timeline features: a timed note is visible where it is heard or where it was sung
        auto inView = [viewStart = viewStart, tEnd] (const Note& n) { return std::max (n.end, n.outEnd()) >= viewStart && std::min (n.start, n.outStart()) <= tEnd; };
        for (const auto& n : s.notes())
            if (inView (n) && selection.count (n.id) == 0)
                paintNote (g, n, solo, norm);
        for (const auto& n : s.notes())   // selected notes on top
            if (inView (n) && selection.count (n.id) > 0)
                paintNote (g, n, solo, norm);

        paintThroughLines (g, s, viewStart, tEnd);
        paintGuideOverlay (g, viewStart, tEnd);   // Phase 3 (C5): MIDI guide outlines
    }

    const float px = xForTime (proc.playheadSeconds.load());
    g.setColour (proc.noteHooks.captureArmed.load() ? colours::accent2 : colours::text.withAlpha (0.8f));
    g.drawVerticalLine ((int) px, rulerH, area.getBottom());

    // The editor's own playhead (set by clicking the ruler) and what is being heard right now.
    {
        const float cx = xForTime (cursorTime);
        g.setColour (colours::accent.withAlpha (0.55f));
        juce::Path line; line.startNewSubPath (cx, rulerH); line.lineTo (cx, area.getBottom());
        juce::Path dashed; const float dash[] = { 4.0f, 4.0f };
        juce::PathStrokeType (1.0f).createDashedStroke (dashed, line, dash, 2);
        g.fillPath (dashed);
        const double pv = proc.previewPos.load();
        if (pv >= 0.0)
        {
            g.setColour (colours::accent);
            g.fillRect (xForTime (pv) - 1.0f, rulerH, 2.0f, area.getBottom() - rulerH);
        }
    }

    if (drag == Drag::Rubber)
    {
        g.setColour (colours::accent.withAlpha (0.12f));
        g.fillRect (rubber);
        g.setColour (colours::accent);
        g.drawRect (rubber, 1.0f);
    }
    g.restoreState();

    // current tool, top right
    {
        g.setFont (juce::FontOptions (10.0f, juce::Font::bold));
        const juce::String t = toolName (tool).toUpperCase() + " TOOL";
        auto tr = getLocalBounds().removeFromTop ((int) rulerH).removeFromRight (juce::roundToInt (juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), t)) + 16).toFloat();
        g.setColour (colours::bg);
        g.fillRect (tr);
        g.setColour (colours::accent.withAlpha (0.8f));
        g.drawText (t, tr.withTrimmedRight (8.0f), juce::Justification::centredRight);
    }
}

//==============================================================================
void PianoRoll::mouseMove (const juce::MouseEvent& e)
{
    uint32_t h;
    juce::String text;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        h = tool == Tool::Draw ? noteAtTime (e.position) : noteAt (e.position);
        if (auto* n = proc.noteHooks.session().findNote (h)) text = describe (*n);
    }
    if (h != hovered) { hovered = h; repaint(); }
    if (onInfo) onInfo (text);

    switch (tool)
    {
        case Tool::Split:      setMouseCursor (h ? juce::MouseCursor::IBeamCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Modulation:
        case Tool::Drift:
        case Tool::Amplitude:
        case Tool::Formant:
        case Tool::Tilt:
        case Tool::Center:     setMouseCursor (h ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Transition: setMouseCursor (h ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Draw:       setMouseCursor (h ? juce::MouseCursor::CrosshairCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Main:       setMouseCursor (h ? juce::MouseCursor::DraggingHandCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Time:       setMouseCursor (h ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::NormalCursor); break;   // timeline features
    }
}

void PianoRoll::mouseExit (const juce::MouseEvent&)
{
    hovered = 0;
    repaint();
}

void PianoRoll::mouseDown (const juce::MouseEvent& e)
{
    grabKeyboardFocus();
    dragStart = e.position;

    if (e.mods.isMiddleButtonDown())
    {
        drag = Drag::Pan; panStartTime = viewStart; panStartMidi = midiTop; return;
    }
    if (e.position.y < rulerH)
    {
        // Ruler: place the editor's playhead; if it is playing, carry on from the new spot.
        // Snaps to a note's start or end within 8 px (hold Alt for no snapping).
        double t = juce::jmax (0.0, timeForX (e.position.x));
        if (! e.mods.isAltDown())
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            double best = 8.0 / pxPerSec;
            const double raw = t;
            for (const auto& n : proc.noteHooks.session().notes())
                for (double edge : { n.outStart(), n.outEnd() })   // timeline features: where it is heard
                    if (std::abs (edge - raw) < best) { best = std::abs (edge - raw); t = edge; }
        }
        cursorTime = t;
        followSuspended = false;
        if (isPlaying()) { proc.stopPreview(); togglePlayback(); }
        repaint();
        return;
    }

    // DRAW tool: draw the wanted pitch over a note (Alt+click clears the drawing).
    if (tool == Tool::Draw && ! e.mods.isPopupMenu())
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        const uint32_t id = noteAtTime (e.position);
        if (id == 0) return;
        selection = { id };
        if (e.mods.isAltDown())
        {
            history.checkpoint (s);
            s.clearDrawn (id);
            s.publish();
            repaint();
            return;
        }
        history.begin (s);
        gesture = true;
        drawId = id;
        drawLastT = s.toSrc (timeForX (e.position.x));   // timeline features: source time
        drawLastM = midiForY (e.position.y);
        s.drawPitch (id, drawLastT, drawLastM, drawLastT, drawLastM);
        s.publish();
        drag = Drag::Tool;
        repaint();
        return;
    }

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

    if (tool == Tool::Time && timeMouseDown (e, hit)) return;   // timeline features: TIME tool

    if (tool == Tool::Split)
    {
        if (hit)
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            auto& s = proc.noteHooks.session();
            history.checkpoint (s);
            if (auto right = s.split (hit, s.toSrc (timeForX (e.position.x)))) selection = { hit, right };   // timeline features: source time
            s.publish();
        }
        repaint();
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

        auditionNote (hit);   // hear the note (looped while held, so drags are heard live)
        const bool fxTool = tool == Tool::Amplitude || tool == Tool::Formant || tool == Tool::Transition || tool == Tool::Tilt;
        drag = fxTool ? Drag::Tool : (tool == Tool::Modulation || tool == Tool::Drift) ? Drag::Scale : Drag::Move;
        beginGesture();
        dragOrig.clear();
        dragFx.clear();
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const double clickT = timeForX (e.position.x);
        if (auto* h = proc.noteHooks.session().findNote (hit)) dragLeftPart = clickT < 0.5 * (h->start + h->end);
        for (auto id : selection)
            if (auto* n = proc.noteHooks.session().findNote (id))
            {
                dragOrig[id] = tool == Tool::Modulation ? n->modScale
                             : tool == Tool::Drift      ? n->driftScale
                                                        : displayPitch (*n);
                NoteFx f = n->fx;
                // Tilt: the clicked end moves, the other end stays (anchor), unless already tilted.
                if (tool == Tool::Tilt) { f.tiltAnchor = dragLeftPart ? n->end : n->start; if (n->fx.tilt == 0.0f) f.tilt = 0.0f; }
                dragFx[id] = f;
            }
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
        followSuspended = true;   // hand scrolling pauses FOLLOW until the next play / ruler click
        repaint();
        return;
    }
    if (drag == Drag::Rubber)
    {
        rubber = juce::Rectangle<float> (dragStart, e.position);
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        for (const auto& n : proc.noteHooks.session().notes())
            if (noteBounds (n).intersects (rubber)) selection.insert (n.id);
        repaint();
        return;
    }
    if (drag == Drag::Time) { timeMouseDrag (e); return; }   // timeline features: TIME tool
    if (drag == Drag::Tool && tool == Tool::Draw)
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        const double t = s.toSrc (timeForX (e.position.x));   // timeline features: source time
        const float m = e.mods.isAltDown() ? midiForY (e.position.y) : midiForY (e.position.y);
        if (t >= drawLastT) s.drawPitch (drawId, drawLastT, drawLastM, t, m);
        else s.drawPitch (drawId, t, m, drawLastT, drawLastM);
        drawLastT = t; drawLastM = m;
        s.publish();
        repaint();
        return;
    }
    if (e.getDistanceFromDragStartY() == 0 && e.getDistanceFromDragStartX() == 0) return;

    const float dy = dragStart.y - e.position.y;
    const float dx = e.position.x - dragStart.x;
    juce::String readout;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        if (drag == Drag::Tool)
        {
            for (auto& [id, f] : dragFx)
            {
                const auto* n = s.findNote (id);
                if (n == nullptr) continue;
                switch (tool)
                {
                    case Tool::Amplitude:   // 1 dB per 4 px (Shift: fine)
                        s.setGainDb (id, f.gainDb + dy / (e.mods.isShiftDown() ? 16.0f : 4.0f));
                        readout = "Gain " + signedText (s.findNote (id)->fx.gainDb, 1, " dB");
                        break;
                    case Tool::Formant:     // 1 semitone per 20 px
                        s.setFormant (id, f.formantSemis + dy / (e.mods.isShiftDown() ? 80.0f : 20.0f));
                        readout = "Formant " + signedText (s.findNote (id)->fx.formantSemis, 2, " st");
                        break;
                    case Tool::Transition:  // horizontal: the start / end transition time; vertical: shape
                    {
                        const float d = dx / (float) pxPerSec;
                        const float in = dragLeftPart ? f.transIn + d : f.transIn;
                        const float out = dragLeftPart ? f.transOut : f.transOut - d;
                        s.setTransition (id, juce::jmax (0.0f, in), juce::jmax (0.0f, out), juce::jlimit (0.0f, 1.0f, f.transShape + dy / 100.0f));
                        const auto& nf = s.findNote (id)->fx;
                        readout = "Transition in " + juce::String (juce::roundToInt (nf.transIn * 1000.0f)) + " ms, out "
                                + juce::String (juce::roundToInt (nf.transOut * 1000.0f)) + " ms, shape " + juce::String (juce::roundToInt (nf.transShape * 100.0f)) + "%";
                        break;
                    }
                    case Tool::Tilt:
                    {
                        const double grab = dragLeftPart ? n->start : n->end;
                        const double dist = grab - f.tiltAnchor;
                        const float semis = dy / pxPerSemi * (e.mods.isShiftDown() ? 0.25f : 1.0f);
                        const float slope = std::abs (dist) > 0.05 ? semis / (float) dist : 0.0f;
                        if (n->state != NoteState::Manual) s.setEditedPitch (id, snapPitch (n->originalCentre));
                        s.setTilt (id, f.tilt + slope, f.tiltAnchor);
                        readout = "Tilt " + signedText (s.findNote (id)->fx.tilt, 2, " st/s");
                        break;
                    }
                    default: break;
                }
            }
        }
        else
        {
            for (auto& [id, orig] : dragOrig)
            {
                const auto* n = s.findNote (id);
                if (n == nullptr) continue;
                if (drag == Drag::Scale)
                {
                    const float v = juce::jlimit (0.0f, 2.0f, orig + dy / 120.0f);
                    if (n->state != NoteState::Manual) s.setEditedPitch (id, n->originalCentre);
                    if (tool == Tool::Modulation) s.setModulation (id, v); else s.setDrift (id, v);
                }
                else
                {
                    const float delta = dy / pxPerSemi;
                    // Main tool snaps (Alt = free); Pitch Center tool is always free, for fine centring.
                    const bool fine = tool == Tool::Center || e.mods.isAltDown();
                    s.setEditedPitch (id, fine ? orig + delta : snapPitch (orig + delta));
                }
            }
            if (! dragOrig.empty())
                if (auto* n = s.findNote (dragOrig.begin()->first)) readout = describe (*n);
        }
        s.publish();
    }
    if (onInfo && readout.isNotEmpty()) onInfo (readout);
    if (onSelectionChanged) onSelectionChanged();
    repaint();
}

void PianoRoll::mouseUp (const juce::MouseEvent&)
{
    if (proc.isPreviewLooping()) { proc.stopPreview(); if (onPlaybackChanged) onPlaybackChanged(); }
    if (drag == Drag::Rubber && onSelectionChanged) onSelectionChanged();
    endGesture();
    if (drag == Drag::Time) timeMouseUp();   // timeline features
    drag = Drag::None;
    drawId = 0;
    repaint();
}

void PianoRoll::mouseDoubleClick (const juce::MouseEvent& e)
{
    uint32_t hit;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        hit = tool == Tool::Draw ? noteAtTime (e.position) : noteAt (e.position);
    }
    if (hit == 0) return;
    selection = { hit };
    // Melodyne-style double-click: snap the note's centre (Main / Center tools), remove all
    // modulation / drift (Modulation / Drift tools), or reset the tool's own edit.
    switch (tool)
    {
        case Tool::Main:
        case Tool::Center:     centerSelection(); break;
        case Tool::Modulation: setModulationSelection (0.0f); break;
        case Tool::Drift:      setDriftSelection (0.0f); break;
        case Tool::Split:      break;
        case Tool::Amplitude:
        {
            bool muted = false;
            { std::lock_guard<std::mutex> lock (proc.sessionMutex); if (auto* n = proc.noteHooks.session().findNote (hit)) muted = n->fx.muted; }
            setMutedSelection (! muted);
            break;
        }
        case Tool::Formant:    setFormantSelection (0.0f); break;
        case Tool::Transition: setTransitionSelection (0.0f, 0.0f, 0.0f); break;
        case Tool::Draw:       clearDrawnSelection(); break;
        case Tool::Tilt:       setTiltSelection (0.0f); break;
        case Tool::Time:       resetTimingSelection(); break;   // timeline features
    }
}

void PianoRoll::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    if (e.mods.isCommandDown() || e.mods.isCtrlDown())
    {
        const double tAt = timeForX (e.position.x);
        pxPerSec = juce::jlimit (5.0, 8000.0, pxPerSec * std::pow (1.25, (double) w.deltaY * 4.0));
        viewStart = tAt - (double) (e.position.x - keysW) / pxPerSec;
    }
    else if (e.mods.isAltDown())
    {
        const float mAt = midiForY (e.position.y);
        pxPerSemi = juce::jlimit (6.0f, 64.0f, pxPerSemi * std::pow (1.2f, w.deltaY * 4.0f));
        midiTop = mAt + (e.position.y - rulerH) / pxPerSemi;
    }
    else if (e.mods.isShiftDown() || std::abs (w.deltaX) > std::abs (w.deltaY))
    {
        const float d = std::abs (w.deltaX) > 0.0f ? w.deltaX : w.deltaY;
        viewStart -= (double) d * 300.0 / pxPerSec;
        followSuspended = true;
    }
    else
        midiTop += w.deltaY * 12.0f;
    repaint();
}

bool PianoRoll::keyPressed (const juce::KeyPress& k)
{
    const auto cmd = juce::ModifierKeys::commandModifier;
    if (k == juce::KeyPress ('z', cmd, 0)) { undo(); return true; }
    if (k == juce::KeyPress ('z', cmd | juce::ModifierKeys::shiftModifier, 0) || k == juce::KeyPress ('y', cmd, 0)) { redo(); return true; }
    const auto c = k.getTextCharacter();
    const bool shift = k.getModifiers().isShiftDown();
    if (k == juce::KeyPress::upKey)   { transposeSelection (shift ? 12.0f : 1.0f); return true; }
    if (k == juce::KeyPress::downKey) { transposeSelection (shift ? -12.0f : -1.0f); return true; }
    if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) { resetSelection(); return true; }
    if (k.getModifiers().isCommandDown() && (c == 'a' || c == 'A' || k.getKeyCode() == 'A')) { selectAll(); return true; }
    if (k.getModifiers().isCommandDown()) return false;
    if (c == 'b' || c == 'B') { toggleBypassSelection(); return true; }
    if (c == 'c' || c == 'C') { centerSelection(); return true; }
    if (c == 's' || c == 'S') { snapSelectionToScale(); return true; }
    if (c == 'm' || c == 'M') { mergeSelection(); return true; }
    if (c == 'n' || c == 'N') { nextOffPitch(); return true; }
    if (c == 't' || c == 'T') { straightenSelection(); return true; }
    if (c >= '1' && c <= '9') { setTool ((Tool) (c - '1')); return true; }
    if (c == '0') { setTool (Tool::Tilt); return true; }
    if (c == 'i' || c == 'I') { setTool (Tool::Time); return true; }   // timeline features: TIME tool
    if (k == juce::KeyPress::spaceKey) { togglePlayback(); return true; }
    if (k == juce::KeyPress::escapeKey) { selection.clear(); offPitch.clear(); colourByPitch = false; noteChanged(); return true; }
    return false;
}

void PianoRoll::showMenu()
{
    juce::PopupMenu m;
    m.addItem (1, "Center on note (C / double-click)");
    m.addItem (2, "Up a semitone (Up)");
    m.addItem (3, "Down a semitone (Down)");
    m.addItem (4, "Up an octave (Shift+Up)");
    m.addItem (5, "Down an octave (Shift+Down)");
    m.addSeparator();
    m.addItem (6, "Remove vibrato (modulation 0%)");
    m.addItem (7, "Remove drift (drift 0%)");
    m.addItem (8, "Make perfectly straight (both 0%)");
    m.addItem (9, "Keep natural movement (both 100%)");
    m.addItem (13, "Straighten: drift and tilt 0 (T)");
    m.addSeparator();
    m.addItem (14, "Fix octave: detected an octave too high");
    m.addItem (15, "Fix octave: detected an octave too low");
    m.addItem (16, "Mute / unmute");
    m.addItem (17, "Clear drawn pitch");
    m.addSeparator();
    m.addItem (10, "Bypass: leave as sung (B)");
    m.addItem (11, "Merge selected notes (M)");
    m.addItem (12, "Reset to auto-tune (Delete)");
    m.addSeparator();
    m.addItem (20, "Undo (Ctrl/Cmd+Z)", canUndo());
    m.addItem (21, "Redo (Shift+Ctrl/Cmd+Z)", canRedo());
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withMousePosition(),
                     [safe = juce::Component::SafePointer<PianoRoll> (this)] (int r)
    {
        if (safe == nullptr) return;
        switch (r)
        {
            case 1: safe->centerSelection(); break;
            case 2: safe->transposeSelection (1.0f); break;
            case 3: safe->transposeSelection (-1.0f); break;
            case 4: safe->transposeSelection (12.0f); break;
            case 5: safe->transposeSelection (-12.0f); break;
            case 6: safe->setModulationSelection (0.0f); break;
            case 7: safe->setDriftSelection (0.0f); break;
            case 8: safe->setModulationSelection (0.0f); safe->setDriftSelection (0.0f); break;
            case 9: safe->setModulationSelection (1.0f); safe->setDriftSelection (1.0f); break;
            case 10: safe->toggleBypassSelection(); break;
            case 11: safe->mergeSelection(); break;
            case 12: safe->resetSelection(); break;
            case 13: safe->straightenSelection(); break;
            case 14: safe->fixOctaveSelection (-12); break;
            case 15: safe->fixOctaveSelection (12); break;
            case 16:
            {
                bool anyUnmuted = false;
                {
                    std::lock_guard<std::mutex> lock (safe->proc.sessionMutex);
                    for (auto id : safe->selection)
                        if (auto* n = safe->proc.noteHooks.session().findNote (id)) anyUnmuted |= ! n->fx.muted;
                }
                safe->setMutedSelection (anyUnmuted);
                break;
            }
            case 17: safe->clearDrawnSelection(); break;
            case 20: safe->undo(); break;
            case 21: safe->redo(); break;
            default: break;
        }
    });
}

//==============================================================================
ToolButton::ToolButton (PianoRoll::Tool t, const juce::String& label) : juce::Button (label), tool (t)
{
    setClickingTogglesState (true);
    setRadioGroupId (77);
    const juce::String key = t == PianoRoll::Tool::Time ? juce::String ("I") : juce::String (t == PianoRoll::Tool::Tilt ? 0 : (int) t + 1);
    setTooltip (PianoRoll::toolName (t) + " tool (" + key + ")"
                + (t == PianoRoll::Tool::Time ? juce::String (": drag a note to move it in time, drag its start or end to stretch it. "
                                                              "It plays time-stretched from the captured audio. Double-click resets it.") : juce::String()));
}

void ToolButton::paintButton (juce::Graphics& g, bool over, bool down)
{
    auto r = getLocalBounds().toFloat().reduced (1.5f);
    const bool on = getToggleState();
    g.setColour (on ? colours::accent.withAlpha (0.28f) : colours::panelHi.withAlpha (over ? 1.0f : 0.75f));
    g.fillRoundedRectangle (r, 5.0f);
    if (on) { g.setColour (colours::accent); g.drawRoundedRectangle (r, 5.0f, 1.2f); }
    const juce::Colour ink = on ? colours::accent : (down ? colours::text : colours::text.withAlpha (0.85f));
    auto icon = r.removeFromTop (r.getHeight() - 12.0f).reduced (r.getWidth() * 0.5f - 11.0f, 3.0f);
    const float x0 = icon.getX(), y0 = icon.getY(), w = icon.getWidth(), h = icon.getHeight(), cy = icon.getCentreY();
    juce::Path p;
    const juce::PathStrokeType st (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
    g.setColour (ink);
    switch (tool)
    {
        case PianoRoll::Tool::Main:        // arrow pointer
            p.startNewSubPath (x0 + w * 0.3f, y0); p.lineTo (x0 + w * 0.3f, y0 + h); p.lineTo (x0 + w * 0.5f, y0 + h * 0.72f);
            p.lineTo (x0 + w * 0.72f, y0 + h * 0.72f); p.closeSubPath(); g.fillPath (p); break;
        case PianoRoll::Tool::Center:      // blob with a centre bar and arrows
            g.drawRoundedRectangle (x0, cy - h * 0.25f, w, h * 0.5f, 4.0f, 1.2f);
            g.fillRect (x0 + 3.0f, cy - 1.0f, w - 6.0f, 2.0f);
            p.addTriangle (x0 + w * 0.5f, y0, x0 + w * 0.4f, y0 + 4.0f, x0 + w * 0.6f, y0 + 4.0f);
            p.addTriangle (x0 + w * 0.5f, y0 + h, x0 + w * 0.4f, y0 + h - 4.0f, x0 + w * 0.6f, y0 + h - 4.0f); g.fillPath (p); break;
        case PianoRoll::Tool::Modulation:  // vibrato wave
            for (int i = 0; i <= 24; ++i) { const float x = x0 + w * (float) i / 24.0f, y = cy + std::sin ((float) i / 24.0f * 12.566f) * h * 0.3f;
                if (i == 0) p.startNewSubPath (x, y); else p.lineTo (x, y); }
            g.strokePath (p, st); break;
        case PianoRoll::Tool::Drift:       // slow wandering curve
            for (int i = 0; i <= 24; ++i) { const float x = x0 + w * (float) i / 24.0f, y = cy + std::sin ((float) i / 24.0f * 4.0f + 0.5f) * h * 0.35f;
                if (i == 0) p.startNewSubPath (x, y); else p.lineTo (x, y); }
            g.strokePath (p, st); break;
        case PianoRoll::Tool::Split:       // a blob cut by a line
            g.drawRoundedRectangle (x0, cy - h * 0.25f, w, h * 0.5f, 4.0f, 1.2f);
            g.drawLine (x0 + w * 0.5f, y0, x0 + w * 0.5f, y0 + h, 1.8f); break;
        case PianoRoll::Tool::Amplitude:   // bars of different heights
            for (int i = 0; i < 4; ++i) { const float bh = h * (0.35f + 0.18f * (float) i); g.fillRect (x0 + (float) i * w / 4.0f + 1.0f, y0 + h - bh, w / 4.0f - 3.0f, bh); }
            break;
        case PianoRoll::Tool::Formant:     // a beam over a blob
            g.drawRoundedRectangle (x0, cy, w, h * 0.4f, 4.0f, 1.2f);
            g.setColour (on ? ink : formantColour); g.fillRoundedRectangle (x0 + 2.0f, y0 + 1.0f, w - 4.0f, 3.5f, 1.5f); break;
        case PianoRoll::Tool::Transition:  // two levels joined by a ramp
            p.startNewSubPath (x0, y0 + h * 0.8f); p.lineTo (x0 + w * 0.3f, y0 + h * 0.8f);
            p.cubicTo (x0 + w * 0.5f, y0 + h * 0.8f, x0 + w * 0.5f, y0 + h * 0.2f, x0 + w * 0.7f, y0 + h * 0.2f); p.lineTo (x0 + w, y0 + h * 0.2f);
            g.strokePath (p, st); break;
        case PianoRoll::Tool::Draw:        // pencil
            p.startNewSubPath (x0 + 2.0f, y0 + h - 2.0f); p.lineTo (x0 + w - 4.0f, y0 + 2.0f);
            g.strokePath (p, juce::PathStrokeType (3.0f)); g.fillEllipse (x0, y0 + h - 4.0f, 4.0f, 4.0f); break;
        case PianoRoll::Tool::Tilt:        // a slanted bar on a pivot
            g.drawLine (x0, y0 + h * 0.8f, x0 + w, y0 + h * 0.2f, 2.2f); g.fillEllipse (x0 + w * 0.5f - 3.0f, cy - 3.0f, 6.0f, 6.0f); break;
        case PianoRoll::Tool::Time:        // timeline features: a blob with arrows to both sides
            g.drawRoundedRectangle (x0 + w * 0.28f, cy - h * 0.25f, w * 0.44f, h * 0.5f, 3.0f, 1.2f);
            p.addTriangle (x0, cy, x0 + 5.0f, cy - 4.0f, x0 + 5.0f, cy + 4.0f);
            p.addTriangle (x0 + w, cy, x0 + w - 5.0f, cy - 4.0f, x0 + w - 5.0f, cy + 4.0f);
            g.fillPath (p); break;
    }
    g.setColour (on ? colours::accent : colours::dim);
    g.setFont (juce::FontOptions (9.0f, juce::Font::bold));
    g.drawText (getButtonText(), r, juce::Justification::centred, false);
}

//==============================================================================
DragTile::DragTile (const juce::String& t, const juce::String& s) : title (t), sub (s)
{
    setMouseCursor (juce::MouseCursor::DraggingHandCursor);
}

void DragTile::paint (juce::Graphics& g)
{
    auto r = getLocalBounds().toFloat().reduced (2.0f);
    g.setColour (colours::panelHi.withAlpha (hover ? 1.0f : 0.8f));
    g.fillRoundedRectangle (r, 5.0f);
    g.setColour (colours::accent.withAlpha (0.6f));
    juce::Path border; border.addRoundedRectangle (r, 5.0f);
    juce::Path dashed; const float dash[] = { 3.0f, 3.0f };
    juce::PathStrokeType (1.0f).createDashedStroke (dashed, border, dash, 2);
    g.fillPath (dashed);
    g.setColour (colours::text);
    g.setFont (juce::FontOptions (11.0f, juce::Font::bold));
    g.drawText (title, r.removeFromTop (r.getHeight() * 0.55f), juce::Justification::centredBottom);
    g.setColour (colours::dim);
    g.setFont (juce::FontOptions (9.0f));
    g.drawText (sub, r, juce::Justification::centredTop);
}

void DragTile::mouseDown (const juce::MouseEvent&) { dragging = false; hover = true; repaint(); }

void DragTile::mouseDrag (const juce::MouseEvent& e)
{
    if (dragging || e.getDistanceFromDragStart() < 6 || ! makeFiles) return;
    dragging = true;
    const auto files = makeFiles();
    if (! files.isEmpty()) juce::DragAndDropContainer::performExternalDragDropOfFiles (files, false, this);
}

void DragTile::mouseUp (const juce::MouseEvent&)
{
    hover = false; repaint();
    if (! dragging && makeFiles)
    {
        const auto files = makeFiles();
        if (onClickFiles) onClickFiles (files);
    }
    dragging = false;
}

//==============================================================================
void NoteInspector::resized()
{
    const int w = getWidth() - 8;
    int y = 4;
    headerYs.clear();
    for (auto& r : rows)
    {
        int fixed = 0, fills = 0;
        for (int wd : r.widths) { if (wd > 0) fixed += wd; else ++fills; }
        const int fillW = fills > 0 ? juce::jmax (10, (w - fixed) / fills) : 0;
        int x = 4;
        for (size_t i = 0; i < r.items.size(); ++i)
        {
            const int wd = i < r.widths.size() && r.widths[i] > 0 ? r.widths[i] : fillW;
            if (r.items[i] != nullptr) r.items[i]->setBounds (x, y, wd - 2, r.height);
            x += wd;
        }
        if (r.height == 20 && r.items.size() == 1) headerYs.push_back (y);
        y += r.height + 3;
    }
}

int NoteInspector::contentHeight() const
{
    int y = 4;
    for (auto& r : rows) y += r.height + 3;
    return y + 6;
}

void NoteInspector::paint (juce::Graphics& g)
{
    g.fillAll (colours::panel);
    g.setColour (colours::panelHi);
    for (int y : headerYs) g.drawHorizontalLine (y - 2, 4.0f, (float) getWidth() - 4.0f);
}

//==============================================================================
juce::Label& NoteEditorPanel::label (const juce::String& text, bool header)
{
    auto& l = make<juce::Label> ();
    l.setText (text, juce::dontSendNotification);
    l.setFont (juce::FontOptions (header ? 11.5f : 10.5f, juce::Font::bold));
    l.setColour (juce::Label::textColourId, header ? colours::accent : colours::dim);
    l.setMinimumHorizontalScale (0.7f);
    inspector.addAndMakeVisible (l);
    return l;
}

juce::Slider& NoteEditorPanel::slider (double lo, double hi, double step, const juce::String& suffix, double dflt)
{
    auto& s = make<juce::Slider> ();
    s.setSliderStyle (juce::Slider::LinearHorizontal);
    s.setRange (lo, hi, step);
    s.setValue (dflt, juce::dontSendNotification);
    s.setDoubleClickReturnValue (true, dflt);
    s.setTextValueSuffix (suffix);
    s.setTextBoxStyle (juce::Slider::TextBoxRight, false, 62, 18);
    s.setColour (juce::Slider::trackColourId, colours::accent);
    inspector.addAndMakeVisible (s);
    return s;
}

juce::TextButton& NoteEditorPanel::button (const juce::String& text, bool toggle)
{
    auto& b = make<juce::TextButton> (text);
    b.setClickingTogglesState (toggle);
    b.setColour (juce::TextButton::buttonColourId, colours::panelHi);
    b.setColour (juce::TextButton::buttonOnColourId, colours::accent.withAlpha (0.35f));
    b.setColour (juce::TextButton::textColourOffId, colours::text);
    b.setColour (juce::TextButton::textColourOnId, colours::accent);
    inspector.addAndMakeVisible (b);
    return b;
}

// A slider drag (or any continuous change) is one undo step; typed values / double-click resets too.
void NoteEditorPanel::bindSlider (juce::Slider& s, std::function<void (double)> apply)
{
    s.onDragStart = [this] { roll.beginGesture(); };
    s.onDragEnd = [this] { roll.endGesture(); };
    s.onValueChange = [this, &s, apply]
    {
        if (refreshing) return;
        if (s.isMouseButtonDown()) apply (s.getValue());
        else { roll.beginGesture(); apply (s.getValue()); roll.endGesture(); }
    };
}

bool NoteEditorPanel::isAudioFile (const juce::File& f)
{
    return f.hasFileExtension ("wav;wave;aif;aiff;aifc;flac;mp3;ogg;m4a;caf");
}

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
    for (auto* b : { &captureBtn, &autoBtn, &editsBtn, &snapBtn, &followBtn, &waveBtn }) style (*b, true);
    for (auto* b : { &fitBtn, &centerBtn, &selectAllBtn, &bypassBtn, &resetBtn, &mergeBtn, &clearBtn, &undoBtn, &redoBtn, &importBtn, &exportBtn }) style (*b, false);
    style (playBtn, false);
    style (auditionBtn, true);
    auditionBtn.setToggleState (true, juce::dontSendNotification);
    auditionBtn.setTooltip ("Click a note to hear it; keep holding while you drag to hear the change live");
    auditionBtn.onClick = [this] { roll.audition = auditionBtn.getToggleState(); };
    playBtn.setTooltip ("Play from PolyTune's own playhead (click the time ruler to place it). Space bar works too.");
    playBtn.onClick = [this] { roll.togglePlayback(); };
    roll.onPlaybackChanged = [this] { updatePlayButton(); };
    playTimer.fn = [this] { updatePlayButton(); pollStatus(); pollMulti(); pollTimeline(); };   // pollTimeline: timeline features
    playTimer.startTimerHz (10);

    captureBtn.setColour (juce::TextButton::buttonOnColourId, colours::accent2.withAlpha (0.45f));
    captureBtn.setColour (juce::TextButton::textColourOnId, colours::text);
    captureBtn.setToggleState (proc.noteHooks.captureArmed.load(), juce::dontSendNotification);
    captureBtn.setTooltip ("Re-capture: while on, everything the DAW plays is recorded again and REPLACES the notes there (edits are carried over where the notes match).");
    captureBtn.onClick = [this]
    {
        // timeline features (D9): in NEW TAKES mode CAPTURE records a new take instead of replacing the notes
        const bool on = captureBtn.getToggleState(), takes = proc.newTakeMode.load();
        proc.takeArmed.store (on && takes);
        proc.noteHooks.captureArmed.store (on && ! takes);
        updateCaptureButton();
    };
    updateCaptureButton();
    autoBtn.setToggleState (proc.noteHooks.autoCapture.load(), juce::dontSendNotification);
    autoBtn.setTooltip ("AUTO CAPTURE: whenever the DAW plays, sections that have no notes yet are captured by themselves. "
                        "Captured, imported and edited sections are never overwritten; use CAPTURE to record a section again.");
    autoBtn.onClick = [this] { proc.noteHooks.autoCapture.store (autoBtn.getToggleState()); };

    editsAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, "useEdits", editsBtn);
    editsBtn.onStateChange = [this] { editsBtn.setButtonText (editsBtn.getToggleState() ? "EDITS ON" : "EDITS OFF"); };

    undoBtn.onClick = [this] { roll.undo(); refreshInspector(); };
    redoBtn.onClick = [this] { roll.redo(); refreshInspector(); };
    undoBtn.setTooltip ("Undo the last edit (Ctrl/Cmd+Z)");
    redoBtn.setTooltip ("Redo (Shift+Ctrl/Cmd+Z or Ctrl+Y)");
    importBtn.setTooltip ("Analyse an audio file (WAV, AIFF, FLAC, MP3) at full speed: its notes appear without playing it. "
                          "Placed at the DAW cursor: put the DAW cursor at the clip start first (or use the IMPORT settings on the right).");
    importBtn.onClick = [this] { chooseImportFile(); };
    exportBtn.onClick = [this] { showExportMenu(); };
    exportBtn.setTooltip ("Save MIDI, notes / phrases as WAV, or render the selection. You can also drag the EXPORT tiles on the right into the DAW.");

    snapBtn.setToggleState (true, juce::dontSendNotification);
    snapBtn.onClick = [this] { roll.snapToScale = snapBtn.getToggleState(); };
    followBtn.setToggleState (true, juce::dontSendNotification);
    followBtn.setTooltip ("Keep the playhead in view and scroll with it while playing (scrolling by hand pauses it until the next play)");
    followBtn.onClick = [this] { roll.followPlayhead = followBtn.getToggleState(); roll.resumeFollow(); };
    waveBtn.setToggleState (true, juce::dontSendNotification);
    waveBtn.onClick = [this] { roll.showWaveform = waveBtn.getToggleState(); roll.repaint(); };

    // ---- tool box ----
    const std::pair<PianoRoll::Tool, const char*> toolDefs[] = {
        { PianoRoll::Tool::Main, "MAIN" }, { PianoRoll::Tool::Center, "CENTER" }, { PianoRoll::Tool::Modulation, "MOD" },
        { PianoRoll::Tool::Drift, "DRIFT" }, { PianoRoll::Tool::Split, "SPLIT" }, { PianoRoll::Tool::Amplitude, "AMP" },
        { PianoRoll::Tool::Formant, "FORMANT" }, { PianoRoll::Tool::Transition, "TRANS" }, { PianoRoll::Tool::Draw, "DRAW" },
        { PianoRoll::Tool::Tilt, "TILT" }, { PianoRoll::Tool::Time, "TIME" } };   // TIME: timeline features
    for (auto& [t, name] : toolDefs)
    {
        tools.push_back (std::make_unique<ToolButton> (t, name));
        auto* b = tools.back().get();
        b->onClick = [this, t = t] { selectTool (t); };
        addAndMakeVisible (*b);
    }
    tools.front()->setToggleState (true, juce::dontSendNotification);
    roll.onToolChanged = [this] (PianoRoll::Tool t)
    {
        for (auto& b : tools) b->setToggleState (b->tool == t, juce::dontSendNotification);
    };

    fitBtn.onClick    = [this] { roll.zoomToFit(); };
    centerBtn.onClick = [this] { roll.snapSelectionToScale(); };
    centerBtn.setTooltip ("Snap the selected notes (or all notes if none are selected) onto the key/scale. Vibrato and drift are kept. Fine-tune afterwards with Alt+drag or the PITCH CENTER tool. Shortcut: S");
    selectAllBtn.onClick = [this] { roll.selectAll(); };
    selectAllBtn.setTooltip ("Select every note (Ctrl/Cmd+A). Drag on empty space to select a section.");
    snapBtn.setTooltip ("When dragging notes: on = they land on scale notes, off = on any semitone. Hold Alt for free, fine moves.");
    bypassBtn.onClick = [this] { roll.toggleBypassSelection(); };
    resetBtn.onClick  = [this] { roll.resetSelection(); };
    mergeBtn.onClick  = [this] { roll.mergeSelection(); };
    clearBtn.onClick  = [this] { roll.clearAll(); };
    clearBtn.setTooltip ("Remove all notes and stored audio (cannot be undone)");

    info.setFont (juce::FontOptions (13.0f, juce::Font::bold));
    info.setColour (juce::Label::textColourId, colours::text);
    addAndMakeVisible (info);
    roll.onInfo = [this] (const juce::String& s) { info.setText (s, juce::dontSendNotification); };

    hint.setText ("Click a note to hear it, drag to edit with the current tool (keys 1-9, 0), double-click = the tool's default.  "
                  "Ctrl/Cmd+Z undo.  N = next off-pitch note.  Nothing selected = buttons act on all notes.  Drop an audio file here to import it.",
                  juce::dontSendNotification);
    hint.setFont (juce::FontOptions (11.0f));
    hint.setColour (juce::Label::textColourId, colours::dim);
    addAndMakeVisible (hint);

    // ---- inspector ----
    using R = NoteInspector::Row;
    auto header = [this] (const juce::String& t) { inspector.addRow (R { { &label (t, true) }, { -1 }, 20 }); };
    auto sliderRow = [this] (const juce::String& name, juce::Slider& s) { inspector.addRow (R { { &label (name), &s }, { 74, -1 }, 22 }); };

    header ("NOTE");
    noteInfo = &label ("Select a note");
    noteInfo->setColour (juce::Label::textColourId, colours::text);
    noteInfo->setJustificationType (juce::Justification::topLeft);
    inspector.addRow (R { { noteInfo }, { -1 }, 46 });
    {
        auto& octDown = button ("OCT -");
        auto& octUp = button ("OCT +");
        auto& straight = button ("STRAIGHTEN");
        octDown.setTooltip ("FIX OCTAVE: the tracker heard this note an octave too high - move its detection down an octave");
        octUp.setTooltip ("FIX OCTAVE: the tracker heard this note an octave too low - move its detection up an octave");
        straight.setTooltip ("Drift 0 and tilt 0: a straight centre line, vibrato kept (T)");
        octDown.onClick = [this] { roll.fixOctaveSelection (-12); };
        octUp.onClick = [this] { roll.fixOctaveSelection (12); };
        straight.onClick = [this] { roll.straightenSelection(); };
        inspector.addRow (R { { &octDown, &octUp, &straight }, { 52, 52, -1 }, 22 });
    }

    header ("PITCH");
    modS = &slider (0, 200, 1, " %", 100);    sliderRow ("MODULATION", *modS);
    driftS = &slider (0, 200, 1, " %", 100);  sliderRow ("DRIFT", *driftS);
    tiltS = &slider (-12, 12, 0.05, " st/s", 0); sliderRow ("TILT", *tiltS);
    bindSlider (*modS,   [this] (double v) { roll.setModulationSelection ((float) v * 0.01f); });
    bindSlider (*driftS, [this] (double v) { roll.setDriftSelection ((float) v * 0.01f); });
    bindSlider (*tiltS,  [this] (double v) { roll.setTiltSelection ((float) v); });

    header ("VIBRATO");
    vibRateS = &slider (25, 400, 1, " %", 100);      sliderRow ("RATE", *vibRateS);
    vibAddS = &slider (0, 200, 1, " c", 0);          sliderRow ("ADD DEPTH", *vibAddS);
    vibAddRateS = &slider (0.5, 12, 0.1, " Hz", 5.5); sliderRow ("ADD RATE", *vibAddRateS);
    vibRateS->setTooltip ("The note's own vibrato at another speed (100% = as sung)");
    vibAddS->setTooltip ("Add a synthetic vibrato (peak depth in cents)");
    auto applyVib = [this] (double) { roll.setVibratoSelection ((float) vibRateS->getValue() * 0.01f, (float) vibAddS->getValue(), (float) vibAddRateS->getValue()); };
    bindSlider (*vibRateS, applyVib); bindSlider (*vibAddS, applyVib); bindSlider (*vibAddRateS, applyVib);

    header ("TRANSITION");
    transInS = &slider (0, 500, 1, " ms", 0);     sliderRow ("IN", *transInS);
    transOutS = &slider (0, 500, 1, " ms", 0);    sliderRow ("OUT", *transOutS);
    transShapeS = &slider (0, 100, 1, " %", 0);   sliderRow ("SHAPE", *transShapeS);
    transShapeS->setTooltip ("0% = smooth S-curve, 100% = fast start");
    auto applyTrans = [this] (double) { roll.setTransitionSelection ((float) transInS->getValue() * 0.001f, (float) transOutS->getValue() * 0.001f, (float) transShapeS->getValue() * 0.01f); };
    bindSlider (*transInS, applyTrans); bindSlider (*transOutS, applyTrans); bindSlider (*transShapeS, applyTrans);
    globalTransS = &make<juce::Slider> ();
    globalTransS->setSliderStyle (juce::Slider::LinearHorizontal);
    globalTransS->setTextBoxStyle (juce::Slider::TextBoxRight, false, 62, 18);
    globalTransS->setColour (juce::Slider::trackColourId, colours::accent);
    globalTransS->setTooltip ("How fast every edited note glides to its new pitch (all notes)");
    inspector.addAndMakeVisible (*globalTransS);
    transitionAtt = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (proc.apvts, "noteRetune", *globalTransS);
    sliderRow ("ALL NOTES", *globalTransS);

    header ("LEVEL");
    gainS = &slider (-36, 12, 0.1, " dB", 0);   sliderRow ("GAIN", *gainS);
    fadeInS = &slider (0, 500, 1, " ms", 0);    sliderRow ("FADE IN", *fadeInS);
    fadeOutS = &slider (0, 500, 1, " ms", 0);   sliderRow ("FADE OUT", *fadeOutS);
    bindSlider (*gainS, [this] (double v) { roll.setGainSelection ((float) v); });
    auto applyFades = [this] (double) { roll.setFadesSelection ((float) fadeInS->getValue() * 0.001f, (float) fadeOutS->getValue() * 0.001f); };
    bindSlider (*fadeInS, applyFades); bindSlider (*fadeOutS, applyFades);
    {
        muteB = &button ("MUTE", true);
        muteB->onClick = [this] { if (! refreshing) roll.setMutedSelection (muteB->getToggleState()); };
        levelS = &slider (0, 100, 1, " %", 50);
        auto& levelB = button ("LEVEL");
        levelB.setTooltip ("LEVELING: even out the loudness of the selected notes (all notes if none) by this amount");
        levelB.onClick = [this] { roll.levelSelection ((float) levelS->getValue() * 0.01f); };
        inspector.addRow (R { { muteB, levelS, &levelB }, { 52, -1, 52 }, 22 });
    }

    header ("FORMANT");
    formantS = &slider (-12, 12, 0.05, " st", 0); sliderRow ("FORMANT", *formantS);
    bindSlider (*formantS, [this] (double v) { roll.setFormantSelection ((float) v); });
    {
        auto& clr = button ("CLEAR DRAWN PITCH");
        clr.onClick = [this] { roll.clearDrawnSelection(); };
        inspector.addRow (R { { &clr }, { -1 }, 22 });
    }

    header ("NOTES");
    detailS = &slider (0, 100, 1, " %", 50);
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        detailS->setValue (proc.noteHooks.session().detail() * 100.0, juce::dontSendNotification);
    }
    detailS->setTooltip ("Note detail: higher splits every flat, sharp or re-sung section into its own note. Your edits are kept.");
    sliderRow ("DETAIL", *detailS);
    bindSlider (*detailS, [this] (double v) { roll.setDetail ((float) v * 0.01f); });
    corrCentreS = &slider (0, 100, 1, " %", 100); sliderRow ("CORR. CENTER", *corrCentreS);
    corrDriftS = &slider (0, 100, 1, " %", 0);    sliderRow ("CORR. DRIFT", *corrDriftS);
    corrCentreS->setTooltip ("Correct Pitch: how far each note's center moves onto its scale note");
    corrDriftS->setTooltip ("Correct Pitch: how much slow drift is removed (vibrato is kept)");
    {
        auto& corr = button ("APPLY CORRECTION");
        corr.onClick = [this] { roll.correctPitchMacro ((float) corrCentreS->getValue() * 0.01f, (float) corrDriftS->getValue() * 0.01f); };
        inspector.addRow (R { { &corr }, { -1 }, 22 });
    }

    header ("OFF-PITCH REPORT");
    {
        offCountS = &slider (1, 30, 1, "", 5);
        offCountS->setTextBoxStyle (juce::Slider::TextBoxLeft, false, 28, 18);
        auto& find = button ("FIND");
        auto& next = button ("NEXT (N)");
        colourB = &button ("COLOURS", true);
        find.onClick = [this]
        {
            const int n = roll.findOffPitch ((int) offCountS->getValue());
            juce::String t;
            if (n == 0) t = "No notes";
            else
            {
                t << n << " worst notes selected: ";
                for (int i = 0; i < juce::jmin (n, 4); ++i)
                    t << (i ? ", " : "") << (roll.offPitch[(size_t) i].cents > 0 ? "+" : "") << juce::roundToInt (roll.offPitch[(size_t) i].cents) << "c";
                t << (n > 4 ? " ..." : "");
            }
            offInfo->setText (t, juce::dontSendNotification);
            colourB->setToggleState (true, juce::dontSendNotification);
        };
        next.onClick = [this] { roll.nextOffPitch(); };
        colourB->setTooltip ("Colour every note by how far it is from its target (green = in tune, red = 30 cents or more)");
        colourB->onClick = [this] { roll.colourByPitch = colourB->getToggleState(); roll.repaint(); };
        inspector.addRow (R { { offCountS, &find, &next }, { 70, 44, -1 }, 22 });
        offInfo = &label ("Finds the notes furthest from their target.");
        offInfo->setJustificationType (juce::Justification::topLeft);
        inspector.addRow (R { { colourB, offInfo }, { 70, -1 }, 30 });
    }

    header ("IMPORT AUDIO");
    {
        placeC = &make<juce::ComboBox> ();
        placeC->addItem ("at the DAW cursor", 1);
        placeC->addItem ("at 0:00", 2);
        placeC->setSelectedId (1, juce::dontSendNotification);
        placeC->setTooltip ("Where the file's first sample goes on the song timeline. DAW cursor: put the DAW cursor at the clip start before importing.");
        inspector.addAndMakeVisible (*placeC);
        inspector.addRow (R { { &label ("PLACE"), placeC }, { 74, -1 }, 22 });
        offsetS = &slider (-2000, 2000, 1, " ms", 0);
        offsetS->setTooltip ("Offset added to the placement");
        sliderRow ("OFFSET", *offsetS);
        alignB = &button ("AUTO-ALIGN", true);
        alignB->setToggleState (true, juce::dontSendNotification);
        alignB->setTooltip ("The first time the DAW plays over the imported section, the input is matched against the file and the notes move to where the clip really is");
        auto& choose = button ("CHOOSE FILE...");
        choose.onClick = [this] { chooseImportFile(); };
        inspector.addRow (R { { alignB, &choose }, { 90, -1 }, 22 });
        progress = &make<juce::ProgressBar> (importProgressValue);
        inspector.addAndMakeVisible (*progress);
        cancelImportB = &button ("CANCEL");
        cancelImportB->onClick = [this] { proc.cancelImport(); };
        inspector.addRow (R { { progress, cancelImportB }, { -1, 60 }, 20 });
        auto& n1 = button ("-10 ms");
        auto& n2 = button ("+10 ms");
        n1.setTooltip ("Move the last import (notes, edits and audio) 10 ms earlier");
        n2.setTooltip ("Move the last import (notes, edits and audio) 10 ms later");
        n1.onClick = [this] { proc.nudgeImport (-0.010); roll.repaint(); };
        n2.onClick = [this] { proc.nudgeImport (0.010); roll.repaint(); };
        inspector.addRow (R { { &label ("NUDGE"), &n1, &n2 }, { 74, -1, -1 }, 22 });
        importStatus = &label ("Drop a WAV / AIFF / FLAC / MP3 on the editor, or CHOOSE FILE.");
        importStatus->setJustificationType (juce::Justification::topLeft);
        inspector.addRow (R { { importStatus }, { -1 }, 40 });
    }

    buildTimelineInspector(); // timeline features: TIMING & TAKES (tracking, takes, beat lock, clip follow, RENDER HQ)
    buildMultiInspector();   // Phase 3 multi-track: MIDI GUIDE, CHORD TRACK, LINK, MATCH TO LEAD, BATCH

    header ("EXPORT (drag a tile into the DAW, or click to save)");
    {
        bendB = &button ("MIDI WITH PITCH BEND", true);
        bendB->setToggleState (true, juce::dontSendNotification);
        inspector.addRow (R { { bendB }, { -1 }, 22 });
        auto tile = [this] (const juce::String& t, const juce::String& s, Export kind) -> DragTile&
        {
            auto& d = make<DragTile> (t, s);
            d.makeFiles = [this, kind] { return exportFiles (kind); };
            d.onClickFiles = [this] (const juce::StringArray& files)
            {
                importStatus->setText (files.isEmpty() ? juce::String ("Nothing to export")
                                                       : "Saved " + juce::String (files.size()) + " file(s) to " + juce::File (files[0]).getParentDirectory().getFullPathName(),
                                       juce::dontSendNotification);
            };
            inspector.addAndMakeVisible (d);
            return d;
        };
        auto& t1 = tile ("MIDI", "notes (.mid)", Export::Midi);
        auto& t2 = tile ("NOTES", "one WAV each", Export::NotesWav);
        auto& t3 = tile ("PHRASES", "one WAV each", Export::PhrasesWav);
        auto& t4 = tile ("RENDER", "selection (.wav)", Export::SelectionWav);
        t1.setTooltip ("Vocal to MIDI: the selected notes (all if none), tempo from the DAW");
        t2.setTooltip ("Each selected note as its own WAV, with the edits and the auto-tune");
        t3.setTooltip ("Each phrase (notes closer than 0.3 s) as its own WAV");
        t4.setTooltip ("The selected section rendered with the edits and the auto-tune");
        inspector.addRow (R { { &t1, &t2 }, { -1, -1 }, 40 });
        inspector.addRow (R { { &t3, &t4 }, { -1, -1 }, 40 });
    }

    inspectorView.setViewedComponent (&inspector, false);
    inspectorView.setScrollBarsShown (true, false);
    inspectorView.setScrollBarThickness (8);
    addAndMakeVisible (inspectorView);

    roll.onSelectionChanged = [this] { refreshInspector(); };
    refreshInspector();
}

NoteEditorPanel::~NoteEditorPanel()
{
    playTimer.stopTimer();
    roll.onViewChanged = nullptr;
    timeline.reset(); // timeline features: its attachments and take lane refer to controls and the roll
    multi.reset();   // Phase 3: its attachments and chord lane refer to buttons and the roll, which are destroyed before it
    if (proc.isPreviewLooping()) proc.stopPreview();
    transitionAtt.reset();
    inspectorView.setViewedComponent (nullptr, false);
}

void NoteEditorPanel::refreshInspector()
{
    if (noteInfo == nullptr) return;
    refreshing = true;
    const auto& sel = roll.selected();
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        const auto& s = proc.noteHooks.session();
        const Note* n = sel.empty() ? nullptr : s.findNote (*sel.begin());
        if (n == nullptr)
        {
            noteInfo->setText (sel.empty() ? juce::String ((int) s.notes().size()) + " notes. Nothing selected: the settings below act on all notes."
                                           : juce::String ("Select a note"), juce::dontSendNotification);
        }
        else
        {
            const float conf = polytune::notes::NoteSession::noteConfidence (*n);
            juce::String t = noteName (n->originalCentre) + " " + centsText (n->originalCentre) + "  " + juce::String (n->end - n->start, 2) + " s";
            if (n->state == NoteState::Manual) t << "  ->  " << noteName (n->editedPitch) << " " << centsText (n->editedPitch);
            t << "\nconfidence " << juce::roundToInt (conf * 100.0f) << "%" << (conf < 0.5f ? " (check the octave)" : "");
            if (n->fx.octave != 0) t << "   octave fixed " << signedText ((float) n->fx.octave, 0, "");
            if (sel.size() > 1) t << "\n" << (int) sel.size() << " notes selected";
            noteInfo->setText (t, juce::dontSendNotification);
            modS->setValue (n->modScale * 100.0, juce::dontSendNotification);
            driftS->setValue (n->driftScale * 100.0, juce::dontSendNotification);
            tiltS->setValue (n->fx.tilt, juce::dontSendNotification);
            vibRateS->setValue (n->fx.vibRateScale * 100.0, juce::dontSendNotification);
            vibAddS->setValue (n->fx.addVibCents, juce::dontSendNotification);
            vibAddRateS->setValue (n->fx.addVibRateHz, juce::dontSendNotification);
            transInS->setValue (n->fx.transIn * 1000.0, juce::dontSendNotification);
            transOutS->setValue (n->fx.transOut * 1000.0, juce::dontSendNotification);
            transShapeS->setValue (n->fx.transShape * 100.0, juce::dontSendNotification);
            gainS->setValue (n->fx.gainDb, juce::dontSendNotification);
            fadeInS->setValue (n->fx.fadeIn * 1000.0, juce::dontSendNotification);
            fadeOutS->setValue (n->fx.fadeOut * 1000.0, juce::dontSendNotification);
            formantS->setValue (n->fx.formantSemis, juce::dontSendNotification);
            muteB->setToggleState (n->fx.muted, juce::dontSendNotification);
        }
        detailS->setValue (s.detail() * 100.0, juce::dontSendNotification);
    }
    refreshing = false;
}

void NoteEditorPanel::pollStatus()
{
    const bool importing = proc.isImporting();
    importProgressValue = importing ? (double) proc.importProgress() : (proc.isAudioLoading() ? -1.0 : 0.0);
    cancelImportB->setEnabled (importing);
    importBtn.setEnabled (! importing);
    undoBtn.setEnabled (roll.canUndo());
    redoBtn.setEnabled (roll.canRedo());
    if (autoBtn.getToggleState() != proc.noteHooks.autoCapture.load()) autoBtn.setToggleState (proc.noteHooks.autoCapture.load(), juce::dontSendNotification);
    auto st = proc.noteJobStatus();
    if (proc.isARAActive())
    {   // ARA 2: the notes are the shown clip's; the status line says so
        const auto v = proc.araView();
        if (v.serial != araViewSeen) { araViewSeen = v.serial; if (v.valid) roll.zoomToRange (v.modStart, v.modEnd); refreshInspector(); }
        st = "ARA - " + proc.araStatus() + (st.isNotEmpty() ? " | " + st : juce::String());
    }
    if (st != lastStatus)
    {
        lastStatus = st;
        importStatus->setText (st + (proc.isAlignPending() ? "" : ""), juce::dontSendNotification);
        info.setText (st, juce::dontSendNotification);
    }
    if (wasImporting && ! importing && proc.hasImport()) { roll.zoomToFit(); refreshInspector(); }
    wasImporting = importing;
}

bool NoteEditorPanel::importFile (const juce::File& f)
{
    double at = (placeC != nullptr && placeC->getSelectedId() == 2) ? 0.0 : proc.playheadSeconds.load();
    at += (offsetS != nullptr ? offsetS->getValue() : 0.0) * 0.001;
    if (at < 0.0) at = 0.0;
    juce::String err;
    const bool ok = proc.startImport (f, at, alignB != nullptr && alignB->getToggleState(), err);
    const juce::String msg = ok ? "Analysing " + f.getFileName() + " (placed at " + juce::String (at, 3) + " s) ..." : "Import: " + err;
    importStatus->setText (msg, juce::dontSendNotification);
    info.setText (msg, juce::dontSendNotification);
    if (ok) wasImporting = true;
    return ok;
}

bool NoteEditorPanel::isInterestedInFileDrag (const juce::StringArray& files)
{
    for (auto& f : files) if (isAudioFile (juce::File (f)) || isMidiFile (juce::File (f))) return true;   // Phase 3: .mid = MIDI guide
    return false;
}

void NoteEditorPanel::filesDropped (const juce::StringArray& files, int, int)
{
    dropHover = false;
    repaint();
    for (auto& f : files)
        if (isMidiFile (juce::File (f))) { importMidiGuideFile (juce::File (f)); return; }   // Phase 3: MIDI guide
    for (auto& f : files)
        if (isAudioFile (juce::File (f))) { importFile (juce::File (f)); return; }
}

void NoteEditorPanel::chooseImportFile()
{
    chooser = std::make_unique<juce::FileChooser> ("Import audio (or a MIDI guide) into the note editor", juce::File(), "*.wav;*.wave;*.aif;*.aiff;*.flac;*.mp3;*.ogg;*.mid;*.midi");
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                          [safe = juce::Component::SafePointer<NoteEditorPanel> (this)] (const juce::FileChooser& fc)
    {
        if (safe == nullptr || ! fc.getResult().existsAsFile()) return;
        if (isMidiFile (fc.getResult())) safe->importMidiGuideFile (fc.getResult());   // Phase 3: MIDI guide
        else safe->importFile (fc.getResult());
    });
}

juce::StringArray NoteEditorPanel::exportFiles (Export kind)
{
    juce::StringArray out;
    const juce::File folder = proc.exportFolder;
    folder.createDirectory();
    const juce::String stamp = juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S");
    const auto ids = roll.selectedOrAll();
    if (ids.empty()) return out;
    switch (kind)
    {
        case Export::Midi:
        {
            const juce::File f = folder.getChildFile ("PolyTune " + stamp + ".mid");
            if (proc.exportMidi (f, ids, bendB == nullptr || bendB->getToggleState())) out.add (f.getFullPathName());
            break;
        }
        case Export::NotesWav:
        case Export::PhrasesWav:
        {
            const juce::File sub = folder.getChildFile ("PolyTune " + juce::String (kind == Export::NotesWav ? "notes " : "phrases ") + stamp);
            for (auto& f : proc.exportNotesAudio (sub, ids, kind == Export::PhrasesWav)) out.add (f.getFullPathName());
            break;
        }
        case Export::SelectionWav:
        {
            double t0 = 0.0, t1 = 0.0;
            if (! roll.selectionRange (t0, t1, true)) break;
            const juce::File f = folder.getChildFile ("PolyTune render " + stamp + ".wav");
            if (proc.exportWav (juce::jmax (0.0, t0 - 0.05), t1 + 0.1, f)) out.add (f.getFullPathName());
            break;
        }
    }
    return out;
}

void NoteEditorPanel::showExportMenu()
{
    juce::PopupMenu m;
    m.addItem (1, "Save MIDI as...");
    m.addItem (2, "Export notes as WAV to a folder...");
    m.addItem (3, "Export phrases as WAV to a folder...");
    m.addItem (4, "Render selection as WAV...");
    m.addSeparator();
    m.addItem (5, "Show the export folder");
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&exportBtn),
                     [safe = juce::Component::SafePointer<NoteEditorPanel> (this)] (int r)
    {
        if (safe == nullptr || r == 0) return;
        auto& self = *safe;
        if (r == 5) { self.proc.exportFolder.createDirectory(); self.proc.exportFolder.revealToUser(); return; }
        const bool folderMode = r == 2 || r == 3;
        const juce::String pattern = r == 1 ? "*.mid" : (r == 4 ? "*.wav" : "");
        const juce::File start = self.proc.exportFolder.getChildFile (r == 1 ? "PolyTune.mid" : (r == 4 ? "PolyTune render.wav" : ""));
        self.chooser = std::make_unique<juce::FileChooser> ("Export", start, pattern);
        const int flags = folderMode ? (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories)
                                     : (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting | juce::FileBrowserComponent::canSelectFiles);
        self.chooser->launchAsync (flags, [safe, r] (const juce::FileChooser& fc)
        {
            if (safe == nullptr) return;
            auto& s = *safe;
            const juce::File f = fc.getResult();
            if (f == juce::File()) return;
            const auto ids = s.roll.selectedOrAll();
            bool ok = false;
            if (r == 1) ok = s.proc.exportMidi (f.withFileExtension ("mid"), ids, s.bendB->getToggleState());
            else if (r == 2 || r == 3) ok = ! s.proc.exportNotesAudio (f, ids, r == 3).isEmpty();
            else if (r == 4) { double t0, t1; ok = s.roll.selectionRange (t0, t1, true) && s.proc.exportWav (juce::jmax (0.0, t0 - 0.05), t1 + 0.1, f.withFileExtension ("wav")); }
            s.importStatus->setText (ok ? "Exported to " + f.getFullPathName() : juce::String ("Export failed (nothing to export?)"), juce::dontSendNotification);
        });
    });
}

void NoteEditorPanel::selectTool (PianoRoll::Tool t)
{
    roll.setTool (t);
    roll.grabKeyboardFocus();
}

void NoteEditorPanel::updatePlayButton()
{
    const bool daw = proc.transportPlaying.load();
    playBtn.setEnabled (! daw);
    playBtn.setButtonText (roll.isPlaying() ? "STOP" : "PLAY");
}

void NoteEditorPanel::updateCaptureButton()
{
    const bool takes = proc.newTakeMode.load();   // timeline features (D9): NEW TAKES mode
    captureBtn.setButtonText (captureBtn.getToggleState() ? (takes ? "NEW TAKE..." : "CAPTURING...") : (takes ? "CAPTURE TAKE" : "CAPTURE"));
}

void NoteEditorPanel::paint (juce::Graphics&) {}

void NoteEditorPanel::paintOverChildren (juce::Graphics& g)
{
    if (! dropHover) return;
    auto r = roll.getBounds().toFloat().reduced (8.0f);
    g.setColour (colours::bg.withAlpha (0.7f));
    g.fillRoundedRectangle (r, 8.0f);
    g.setColour (colours::accent);
    g.drawRoundedRectangle (r, 8.0f, 2.0f);
    g.setFont (juce::FontOptions (18.0f, juce::Font::bold));
    if (dropIsMidi)   // Phase 3: a MIDI guide
    {
        g.drawFittedText ("Drop to load this MIDI file as the guide melody: the notes snap to it (selected notes only, if any are selected)."
                          "\nPlacement and tempo: see MIDI GUIDE on the right.", r.toNearestInt(), juce::Justification::centred, 3);
        return;
    }
    const bool atCursor = placeC == nullptr || placeC->getSelectedId() == 1;
    g.drawFittedText ("Drop to import: the notes appear " + juce::String (atCursor ? "at the DAW cursor (" + juce::String (proc.playheadSeconds.load(), 2) + " s)" : "at 0:00")
                      + "\nPut the DAW cursor at the clip start first. AUTO-ALIGN fixes small offsets on the first playback.",
                      r.toNearestInt(), juce::Justification::centred, 3);
}

void NoteEditorPanel::resized()
{
    auto area = getLocalBounds();
    auto row1 = area.removeFromTop (34).reduced (0, 3);
    auto row2 = area.removeFromTop (44).reduced (0, 2);
    auto status = area.removeFromBottom (20);
    hint.setBounds (status);
    info.setBounds (area.removeFromBottom (22));

    auto put = [] (juce::Rectangle<int>& row, juce::Component& c, int w) { c.setBounds (row.removeFromLeft (w).reduced (3, 0)); };
    put (row1, captureBtn, 98);
    put (row1, autoBtn, 54);
    put (row1, playBtn, 56);
    put (row1, auditionBtn, 92);
    put (row1, editsBtn, 80);
    put (row1, undoBtn, 56);
    put (row1, redoBtn, 56);
    row1.removeFromLeft (8);
    put (row1, importBtn, 108);
    put (row1, exportBtn, 72);
    row1.removeFromLeft (8);
    put (row1, snapBtn, 98);
    put (row1, waveBtn, 84);
    put (row1, followBtn, 74);
    put (row1, fitBtn, 42);

    const int tw = juce::jlimit (40, 58, (row2.getWidth() - 470) / (int) tools.size());   // timeline features: 11 tools
    for (auto& t : tools) t->setBounds (row2.removeFromLeft (tw).reduced (1, 0));
    row2.removeFromLeft (8);
    auto put2 = [] (juce::Rectangle<int>& row, juce::Component& c, int w) { c.setBounds (row.removeFromLeft (w).reduced (3, 6)); };
    put2 (row2, selectAllBtn, 84);
    put2 (row2, centerBtn, 108);
    put2 (row2, bypassBtn, 64);
    put2 (row2, mergeBtn, 66);
    put2 (row2, resetBtn, 60);
    put2 (row2, clearBtn, 90);

    auto side = area.removeFromRight (252).reduced (4, 4);
    inspectorView.setBounds (side);
    inspector.setSize (side.getWidth() - inspectorView.getScrollBarThickness(), inspector.contentHeight());
    layoutChordLane (area);   // Phase 3 (C8): the chord lane above the notes
    layoutTakeLane (area);    // timeline features (D9): the take lane below the notes
    roll.setBounds (area.reduced (0, 4));
}
