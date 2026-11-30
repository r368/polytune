#include "NoteEditor.h"
#include "Theme.h"

using polytune::notes::Note;
using polytune::notes::NoteState;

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
        if (c == 0) return "±0c";
        return (c > 0 ? "+" : juce::String (juce::CharPointer_UTF8 ("\xe2\x88\x92"))) + juce::String (std::abs (c)) + "c";
    }
}

//==============================================================================
PianoRoll::PianoRoll (PolyTuneProcessor& p) : proc (p)
{
    setWantsKeyboardFocus (true);
    startTimerHz (60);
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
    const float x0 = xForTime (n.start), x1 = xForTime (n.end);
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
        s.setDetail (d);
        s.publish();
        // Drop selected ids that no longer exist after re-segmentation.
        for (auto it = selection.begin(); it != selection.end();)
            it = s.findNote (*it) == nullptr ? selection.erase (it) : std::next (it);
    }
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}

void PianoRoll::correctPitchMacro (float centreAmount, float driftAmount)
{
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
        std::vector<uint32_t> ids (selection.begin(), selection.end());
        if (ids.empty())
            for (auto& n : s.notes()) ids.push_back (n.id);   // nothing selected = act on everything
        if (centreAmount > 0.0f) s.correctPitchCentre (ids, centreAmount, [this] (float m) { return snapPitch (m); });
        if (driftAmount > 0.0f)  s.correctPitchDrift (ids, driftAmount);
        s.publish();
    }
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}

void PianoRoll::centerSelection()
{
    editSelection ([this] (auto& s, const Note& n) { s.setEditedPitch (n.id, snapPitch (n.originalCentre)); });
}

void PianoRoll::snapSelectionToScale()
{
    const bool was = snapToScale;
    snapToScale = true;     // always the scale here, whatever the drag-snap setting is
    editSelection ([this] (auto& s, const Note& n) { s.setEditedPitch (n.id, snapPitch (n.originalCentre)); });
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
            const uint32_t keep = sel[0].second;
            for (size_t i = 1; i < sel.size(); ++i) s.merge (keep, sel[i].second);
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
        if (onInfo) onInfo ("No audio stored for this note yet. Press CAPTURE and play this section once more to hear notes here.");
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
            onInfo ("Nothing stored at the playhead. Audio is kept from CAPTURE passes in this session.");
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
}

//==============================================================================
void PianoRoll::paintNote (juce::Graphics& g, const Note& n, bool soloVoice, float waveNorm)
{
    auto& s = proc.noteHooks.session();
    const float pitch = displayPitch (n);
    const float yc = yForMidi (pitch);
    const float x0 = xForTime (n.start), x1 = xForTime (n.end);
    const float maxHalf = juce::jmax (5.0f, pxPerSemi * 0.85f);
    const bool sel = selection.count (n.id) > 0;
    const bool hov = n.id == hovered;

    juce::Colour base = colours::voice (n.voice);
    if (n.state == NoteState::Bypass) base = colours::dim;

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

    const float fillA = n.state == NoteState::Manual ? 0.62f : (n.state == NoteState::Bypass ? 0.25f : 0.42f);
    g.setColour (base.withAlpha (sel ? juce::jmin (0.85f, fillA + 0.2f) : fillA));
    g.fillPath (blob);
    g.setColour (sel ? colours::text : base.withAlpha (hov ? 1.0f : 0.8f));
    g.strokePath (blob, juce::PathStrokeType (sel ? 1.6f : 1.0f));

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

    // ---- Label -----------------------------------------------------------------------------
    if (x1 - x0 > 44.0f && pxPerSemi >= 9.0f)
    {
        juce::String label = n.state == NoteState::Manual
                               ? noteName (n.editedPitch) + (std::abs (n.editedPitch - std::round (n.editedPitch)) > 0.005f ? " " + centsText (n.editedPitch) : juce::String())
                               : noteName (n.originalCentre) + " " + centsText (n.originalCentre);
        g.setFont (juce::FontOptions (10.5f, juce::Font::bold));
        g.setColour (colours::text.withAlpha (0.85f));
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
        g.setColour (juce::Colour (0xffff9a3c));            // Melodyne-like orange for transitions / deviations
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

        if (s.notes().empty())
        {
            g.setColour (colours::dim);
            g.setFont (juce::FontOptions (15.0f));
            g.drawFittedText ("Press CAPTURE, then play your track in the DAW.\n"
                              "Each note appears as a blob shaped by its waveform, with its pitch curve on top.\n"
                              "The solid line in each note is its pitch center (the stable part). Drag notes to override the auto-tune.",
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

        for (const auto& n : s.notes())
            if (n.end >= viewStart && n.start <= tEnd && selection.count (n.id) == 0)
                paintNote (g, n, solo, norm);
        for (const auto& n : s.notes())   // selected notes on top
            if (n.end >= viewStart && n.start <= tEnd && selection.count (n.id) > 0)
                paintNote (g, n, solo, norm);

        paintThroughLines (g, s, viewStart, tEnd);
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
}

//==============================================================================
void PianoRoll::mouseMove (const juce::MouseEvent& e)
{
    uint32_t h;
    juce::String text;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        h = noteAt (e.position);
        if (auto* n = proc.noteHooks.session().findNote (h)) text = describe (*n);
    }
    if (h != hovered) { hovered = h; repaint(); }
    if (onInfo) onInfo (text);

    switch (tool)
    {
        case Tool::Split:      setMouseCursor (h ? juce::MouseCursor::IBeamCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Modulation:
        case Tool::Drift:
        case Tool::Center:     setMouseCursor (h ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::NormalCursor); break;
        case Tool::Main:       setMouseCursor (h ? juce::MouseCursor::DraggingHandCursor : juce::MouseCursor::NormalCursor); break;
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
                for (double edge : { n.start, n.end })
                    if (std::abs (edge - raw) < best) { best = std::abs (edge - raw); t = edge; }
        }
        cursorTime = t;
        followSuspended = false;
        if (isPlaying()) { proc.stopPreview(); togglePlayback(); }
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

    if (tool == Tool::Split)
    {
        if (hit)
        {
            std::lock_guard<std::mutex> lock (proc.sessionMutex);
            auto& s = proc.noteHooks.session();
            if (auto right = s.split (hit, timeForX (e.position.x))) selection = { hit, right };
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
        drag = (tool == Tool::Modulation || tool == Tool::Drift) ? Drag::Scale : Drag::Move;
        dragOrig.clear();
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        for (auto id : selection)
            if (auto* n = proc.noteHooks.session().findNote (id))
                dragOrig[id] = tool == Tool::Modulation ? n->modScale
                             : tool == Tool::Drift      ? n->driftScale
                                                        : displayPitch (*n);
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
    if (e.getDistanceFromDragStartY() == 0) return;

    const float dy = dragStart.y - e.position.y;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        auto& s = proc.noteHooks.session();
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
        s.publish();
        if (auto* n = s.findNote (dragOrig.begin()->first); n != nullptr && onInfo) onInfo (describe (*n));
    }
    if (onSelectionChanged) onSelectionChanged();
    repaint();
}

void PianoRoll::mouseUp (const juce::MouseEvent&)
{
    if (proc.isPreviewLooping()) { proc.stopPreview(); if (onPlaybackChanged) onPlaybackChanged(); }
    if (drag == Drag::Rubber && onSelectionChanged) onSelectionChanged();
    drag = Drag::None;
    repaint();
}

void PianoRoll::mouseDoubleClick (const juce::MouseEvent& e)
{
    uint32_t hit;
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        hit = noteAt (e.position);
    }
    if (hit == 0) return;
    selection = { hit };
    // Melodyne-style double-click: snap the note's centre (Main / Center tools), or
    // remove all modulation / drift (Modulation / Drift tools).
    switch (tool)
    {
        case Tool::Main:
        case Tool::Center:     centerSelection(); break;
        case Tool::Modulation: setModulationSelection (0.0f); break;
        case Tool::Drift:      setDriftSelection (0.0f); break;
        case Tool::Split:      break;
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
    const auto c = k.getTextCharacter();
    const bool shift = k.getModifiers().isShiftDown();
    if (k == juce::KeyPress::upKey)   { transposeSelection (shift ? 12.0f : 1.0f); return true; }
    if (k == juce::KeyPress::downKey) { transposeSelection (shift ? -12.0f : -1.0f); return true; }
    if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) { resetSelection(); return true; }
    if (k.getModifiers().isCommandDown() && (c == 'a' || c == 'A')) { selectAll(); return true; }
    if (c == 'b' || c == 'B') { toggleBypassSelection(); return true; }
    if (c == 'c' || c == 'C') { centerSelection(); return true; }
    if (c == 's' || c == 'S') { snapSelectionToScale(); return true; }
    if (c == 'm' || c == 'M') { mergeSelection(); return true; }
    if (c == '1') { tool = Tool::Main; return true; }
    if (c == '2') { tool = Tool::Center; return true; }
    if (c == '3') { tool = Tool::Modulation; return true; }
    if (c == '4') { tool = Tool::Drift; return true; }
    if (c == '5') { tool = Tool::Split; return true; }
    if (k == juce::KeyPress::spaceKey) { togglePlayback(); return true; }
    if (k == juce::KeyPress::escapeKey) { selection.clear(); repaint(); return true; }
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
    m.addSeparator();
    m.addItem (10, "Bypass: leave as sung (B)");
    m.addItem (11, "Merge selected notes (M)");
    m.addItem (12, "Reset to auto-tune (Delete)");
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
    for (auto* b : { &captureBtn, &editsBtn, &snapBtn, &followBtn, &waveBtn }) style (*b, true);
    for (auto* b : { &toolMain, &toolCenter, &toolMod, &toolDrift, &toolSplit }) { style (*b, true); b->setRadioGroupId (77); }
    for (auto* b : { &fitBtn, &centerBtn, &selectAllBtn, &bypassBtn, &resetBtn, &mergeBtn, &clearBtn }) style (*b, false);
    style (playBtn, false);
    style (auditionBtn, true);
    auditionBtn.setToggleState (true, juce::dontSendNotification);
    auditionBtn.setTooltip ("Click a note to hear it; keep holding while you drag to hear the change live");
    auditionBtn.onClick = [this] { roll.audition = auditionBtn.getToggleState(); };
    playBtn.setTooltip ("Play from PolyTune's own playhead (click the time ruler to place it). Space bar works too.");
    playBtn.onClick = [this] { roll.togglePlayback(); };
    roll.onPlaybackChanged = [this] { updatePlayButton(); };
    playTimer.fn = [this] { updatePlayButton(); };
    playTimer.startTimerHz (8);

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
    followBtn.setTooltip ("Keep the playhead in view and scroll with it while playing (scrolling by hand pauses it until the next play)");
    followBtn.onClick = [this] { roll.followPlayhead = followBtn.getToggleState(); roll.resumeFollow(); };
    waveBtn.setToggleState (true, juce::dontSendNotification);
    waveBtn.onClick = [this] { roll.showWaveform = waveBtn.getToggleState(); roll.repaint(); };

    toolMain.setToggleState (true, juce::dontSendNotification);
    toolMain.onClick   = [this] { selectTool (PianoRoll::Tool::Main); };
    toolCenter.onClick = [this] { selectTool (PianoRoll::Tool::Center); };
    toolMod.onClick    = [this] { selectTool (PianoRoll::Tool::Modulation); };
    toolDrift.onClick  = [this] { selectTool (PianoRoll::Tool::Drift); };
    toolSplit.onClick  = [this] { selectTool (PianoRoll::Tool::Split); };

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

    for (auto* sl : { &modSlider, &driftSlider })
    {
        sl->setSliderStyle (juce::Slider::LinearHorizontal);
        sl->setRange (0.0, 200.0, 1.0);
        sl->setValue (100.0, juce::dontSendNotification);
        sl->setTextValueSuffix (" %");
        sl->setDoubleClickReturnValue (true, 100.0);
        sl->setTextBoxStyle (juce::Slider::TextBoxRight, false, 54, 18);
        sl->setColour (juce::Slider::trackColourId, colours::accent);
        addAndMakeVisible (*sl);
    }
    modSlider.onDragEnd     = [this] { roll.setModulationSelection ((float) modSlider.getValue() * 0.01f); };
    driftSlider.onDragEnd   = [this] { roll.setDriftSelection ((float) driftSlider.getValue() * 0.01f); };
    modSlider.onValueChange = [this] { if (! modSlider.isMouseButtonDown()) roll.setModulationSelection ((float) modSlider.getValue() * 0.01f); };
    driftSlider.onValueChange = [this] { if (! driftSlider.isMouseButtonDown()) roll.setDriftSelection ((float) driftSlider.getValue() * 0.01f); };

    transitionSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    transitionSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 60, 18);
    transitionSlider.setColour (juce::Slider::trackColourId, colours::accent);
    addAndMakeVisible (transitionSlider);
    transitionAtt = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (proc.apvts, "noteRetune", transitionSlider);

    modLabel.setText ("MODULATION", juce::dontSendNotification);
    driftLabel.setText ("DRIFT", juce::dontSendNotification);
    transitionLabel.setText ("TRANSITION", juce::dontSendNotification);
    for (auto* l : { &modLabel, &driftLabel, &transitionLabel })
    {
        l->setFont (juce::FontOptions (11.0f, juce::Font::bold));
        addAndMakeVisible (*l);
    }

    info.setFont (juce::FontOptions (13.0f, juce::Font::bold));
    info.setColour (juce::Label::textColourId, colours::text);
    addAndMakeVisible (info);
    roll.onInfo = [this] (const juce::String& s) { info.setText (s, juce::dontSendNotification); };

    hint.setText ("Bar = pitch center.  White line = sung pitch over the steady part, orange = scoops, falls and transitions.  "
                  "Click a note to hear it, drag to move (Alt = fine), double-click to center.  Click the ruler + PLAY/Space to play here.  1-5 = tools.  Nothing selected = buttons act on all notes.",
                  juce::dontSendNotification);
    hint.setFont (juce::FontOptions (11.0f));
    hint.setColour (juce::Label::textColourId, colours::dim);
    addAndMakeVisible (hint);

    // Note detail (how finely the performance is split into notes) and the Correct Pitch macro.
    for (auto* sl : { &detailSlider, &corrCentreSlider, &corrDriftSlider })
    {
        sl->setSliderStyle (juce::Slider::LinearHorizontal);
        sl->setRange (0.0, 100.0, 1.0);
        sl->setTextValueSuffix (" %");
        sl->setTextBoxStyle (juce::Slider::TextBoxRight, false, 54, 18);
        sl->setColour (juce::Slider::trackColourId, colours::accent);
        addAndMakeVisible (*sl);
    }
    {
        std::lock_guard<std::mutex> lock (proc.sessionMutex);
        detailSlider.setValue (proc.noteHooks.session().detail() * 100.0, juce::dontSendNotification);
    }
    detailSlider.setDoubleClickReturnValue (true, 50.0);
    detailSlider.setTooltip ("Note detail: higher splits every flat, sharp or re-sung section into its own note. Your edits are kept.");
    auto applyDetail = [this] { roll.setDetail ((float) detailSlider.getValue() * 0.01f); };
    detailSlider.onDragEnd = applyDetail;
    detailSlider.onValueChange = [this, applyDetail] { if (! detailSlider.isMouseButtonDown()) applyDetail(); };
    corrCentreSlider.setValue (100.0, juce::dontSendNotification);
    corrDriftSlider.setValue (0.0, juce::dontSendNotification);
    corrCentreSlider.setTooltip ("Correct Pitch: how far each note's center moves onto its scale note");
    corrDriftSlider.setTooltip ("Correct Pitch: how much slow drift is removed (vibrato is kept)");
    style (correctBtn, false);
    correctBtn.onClick = [this] { roll.correctPitchMacro ((float) corrCentreSlider.getValue() * 0.01f, (float) corrDriftSlider.getValue() * 0.01f); };
    detailLabel.setText ("NOTE DETAIL", juce::dontSendNotification);
    corrCentreLabel.setText ("CORRECT PITCH  CENTER", juce::dontSendNotification);
    corrDriftLabel.setText ("DRIFT", juce::dontSendNotification);
    for (auto* l : { &detailLabel, &corrCentreLabel, &corrDriftLabel })
    {
        l->setFont (juce::FontOptions (11.0f, juce::Font::bold));
        addAndMakeVisible (*l);
    }

    roll.onSelectionChanged = [this]
    {
        modSlider.setValue (roll.selectionModulation() * 100.0, juce::dontSendNotification);
        driftSlider.setValue (roll.selectionDrift() * 100.0, juce::dontSendNotification);
    };
}

void NoteEditorPanel::selectTool (PianoRoll::Tool t)
{
    roll.tool = t;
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
    captureBtn.setButtonText (captureBtn.getToggleState() ? "CAPTURING..." : "CAPTURE");
}

void NoteEditorPanel::paint (juce::Graphics&) {}

void NoteEditorPanel::resized()
{
    auto area = getLocalBounds();
    auto row1 = area.removeFromTop (34).reduced (0, 3);
    auto row2 = area.removeFromTop (32).reduced (0, 3);
    auto row3 = area.removeFromTop (30).reduced (0, 3);
    auto status = area.removeFromBottom (20);
    hint.setBounds (status);
    info.setBounds (area.removeFromBottom (22));

    auto put = [] (juce::Rectangle<int>& row, juce::Component& c, int w) { c.setBounds (row.removeFromLeft (w).reduced (3, 0)); };
    put (row1, captureBtn, 112);
    put (row1, playBtn, 64);
    put (row1, auditionBtn, 104);
    put (row1, editsBtn, 88);
    row1.removeFromLeft (8);
    put (row1, toolMain, 56);
    put (row1, toolCenter, 104);
    put (row1, toolMod, 98);
    put (row1, toolDrift, 58);
    put (row1, toolSplit, 56);
    row1.removeFromLeft (6);
    put (row1, snapBtn, 112);
    put (row1, waveBtn, 86);
    put (row1, followBtn, 68);
    put (row1, fitBtn, 44);

    put (row2, selectAllBtn, 92);
    put (row2, centerBtn, 112);
    put (row2, bypassBtn, 72);
    put (row2, mergeBtn, 66);
    put (row2, resetBtn, 64);
    put (row2, clearBtn, 86);
    const int w = row2.getWidth() / 3;
    auto c1 = row2.removeFromLeft (w), c2 = row2.removeFromLeft (w), c3 = row2;
    modLabel.setBounds (c1.removeFromLeft (84));        modSlider.setBounds (c1.reduced (2, 0));
    driftLabel.setBounds (c2.removeFromLeft (44));      driftSlider.setBounds (c2.reduced (2, 0));
    transitionLabel.setBounds (c3.removeFromLeft (80)); transitionSlider.setBounds (c3.reduced (2, 0));

    {
        const int w3 = row3.getWidth();
        auto d = row3.removeFromLeft (w3 * 30 / 100);
        detailLabel.setBounds (d.removeFromLeft (96)); detailSlider.setBounds (d.reduced (2, 0));
        row3.removeFromLeft (16);
        correctBtn.setBounds (row3.removeFromRight (150).reduced (3, 0));
        auto c = row3.removeFromLeft (row3.getWidth() * 58 / 100);
        corrCentreLabel.setBounds (c.removeFromLeft (164)); corrCentreSlider.setBounds (c.reduced (2, 0));
        corrDriftLabel.setBounds (row3.removeFromLeft (44)); corrDriftSlider.setBounds (row3.reduced (2, 0));
    }

    roll.setBounds (area.reduced (0, 4));
}
