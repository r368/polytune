#pragma once
// =====================================================================================
//  NoteSession: the captured pitch track, its segmentation into note blobs, the user's
//  edits and their persistence. MESSAGE THREAD ONLY (not thread-safe, not realtime).
//
//  Units: time = host-timeline seconds (double), pitch = fractional MIDI (float, 60 = C4).
//  Captured frames are quantised on ingest (time to 1 us, pitch to 1/256 semitone, amplitude
//  to an 8-bit log code) so that serialisation is lossless. The waveform is stored as 1 ms
//  min/max bins, also 8-bit log coded (0.72 dB steps, -84 dB .. +6 dB).
// =====================================================================================
#include "OverrideTable.h"
#include "PitchCapture.h"
#include "TimeMap.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace polytune::notes {

struct PitchPoint
{
    double time;       // seconds
    float midi;        // pitch at that time (curve: captured/sung pitch; drift: slow component)
    float amp = 0.0f;  // linear amplitude at that time (0 = unknown)
};

struct Note
{
    uint32_t id = 0;               // stable, unique, never 0
    int voice = 0;                 // lane index (0 = first lane); notes in one lane never overlap
    double start = 0.0;            // seconds, inclusive
    double end = 0.0;              // seconds, exclusive
    // ---- analysis (recomputed whenever the note's curve changes) -------------------------
    double stableStart = 0.0;      // the main sustained portion [stableStart, stableEnd]: excludes
    double stableEnd = 0.0;        // the onset scoop / transition and the release fall
    float originalCentre = 0.0f;   // the "flat line": vibrato-compensated, amplitude-weighted centre
                                   // of the stable portion (MIDI)
    std::vector<PitchPoint> drift; // slow pitch component (vibrato removed, ~2 Hz low-pass), absolute
                                   // MIDI, uniform grid: drift[k].time = drift[0].time + k * kDriftStep
    float vibratoDepthCents = 0.0f;// +- amplitude of the vibrato in the stable portion (0 = none)
    float vibratoRateHz = 0.0f;    // (0 = none)
    float peakAmp = 0.0f;          // max curve amplitude (0 = amplitudes unknown)
    // ---- edits ---------------------------------------------------------------------------
    float editedPitch = 0.0f;      // where the user wants the centre (MIDI)
    float modScale = 1.0f;         // Pitch Modulation: fast part (vibrato, jitter) 0 = remove, 1 = keep, 2 = double
    float driftScale = 1.0f;       // Pitch Drift: slow part 0 = remove, 1 = keep, 2 = double
    NoteState state = NoteState::Auto;
    std::vector<PitchPoint> curve; // captured pitch + amplitude of this note, time-sorted (for drawing)
    // ---- tool edits (v4) -------------------------------------------------------------------
    NoteFx fx;                     // amplitude, fades, formant, transition, tilt, vibrato, octave fix
    std::vector<PitchPoint> drawn; // DRAW tool: the wanted pitch (absolute MIDI) on a uniform kDriftStep
                                   // grid (drawn[k].time = drawn[0].time + k * kDriftStep); empty = none
    // ---- timing edits (v5, TIME tool) -------------------------------------------------------
    // The note is HEARD over [start + timeIn, end + timeOut] on the song timeline ("out" time) while
    // its audio, curve, drift and drawn curve stay where they were captured ("source" time). 0 / 0 =
    // not moved. The plugin plays a timed section from the stored audio, time-stretched (WSOLA).
    double timeIn = 0.0, timeOut = 0.0;
    bool isTimed() const { return timeIn != 0.0 || timeOut != 0.0; }
    double outStart() const { return start + timeIn; }
    double outEnd() const { return end + timeOut; }
    // Source time -> out time, linear over the note (its own timing edit).
    double outOf (double t) const
    {
        const double len = end - start;
        return len > 1.0e-9 ? outStart() + (t - start) * (outEnd() - outStart()) / len : t + timeIn;
    }

    double length() const { return end - start; }
    // slow(t) = drift(t) - originalCentre, interpolated; 0 outside the drift curve
    float slowAt (double time) const
    {
        if (drift.empty()) return 0.0f;
        return driftSlowAt ([this] (uint32_t k) { return drift[k].midi; }, (uint32_t) drift.size(), drift.front().time, originalCentre, time);
    }
    NoteSpan span() const { return { start, end, stableStart, stableEnd, vibratoDepthCents, vibratoRateHz }; }
    // The pitch this note produces at `time` for a sung pitch (same maths as the realtime
    // override). Draw the corrected curve with mapPitch(curve[i].time, curve[i].midi).
    //   Manual: manualPitchFx (edited centre, drift/modulation scales, tilt, vibrato, drawn curve,
    //           per-note transitions); without tool edits:
    //           editedPitch + driftScale * slow(t) + modScale * (sung - originalCentre - slow(t))
    //   Bypass: sung.   Auto: sung (auto-tune decides at playback; the GUI draws it separately).
    // `sung` is in the note's (octave-corrected) domain, like curve[].midi.
    float mapPitch (double time, float sung) const
    {
        if (state != NoteState::Manual) return sung;
        if (fx.isDefault() && drawn.empty()) return manualPitch (editedPitch, originalCentre, modScale, driftScale, slowAt (time), sung);
        float dv = 0.0f;
        const float dw = drawn.empty() ? 0.0f : drawnAt ([this] (uint32_t k) { return drawn[k].midi; }, (uint32_t) drawn.size(), drawn.front().time, time, dv);
        return manualPitchFx (fx, span(), time, editedPitch, originalCentre, modScale, driftScale, slowAt (time), sung, dw, dv);
    }
    // Linear output gain of the note at `time` (Amplitude tool, mute, fades).
    float gainAt (double time) const { return noteGainAt (fx, start, end, time); }
    // True if anything was edited (pitch state, scales, tool edits or a drawn curve).
    bool isEdited() const
    {
        return state != NoteState::Auto || editedPitch != originalCentre || modScale != 1.0f || driftScale != 1.0f
            || ! fx.isDefault() || ! drawn.empty() || isTimed();
    }
};

// The editable part of a session (for undo / redo): the notes with their edits and the note
// detail. Captured frames and the waveform are not part of it.
struct EditState
{
    std::vector<Note> notes;
    uint32_t nextId = 1;
    float detail = 0.5f;
    size_t bytes() const
    {
        size_t b = sizeof (EditState);
        for (const Note& n : notes) b += sizeof (Note) + (n.curve.size() + n.drift.size() + n.drawn.size()) * sizeof (PitchPoint);
        return b;
    }
};

struct SegmentationConfig
{
    float linkSemis = 0.7f;        // max pitch jump between frames of one voice track
    double gapTolerance = 0.040;   // max silent gap inside a track (s)
    float splitSemis = 0.55f;       // departure from the running note centre that starts a new note
    double splitHold = 0.040;      // ... and has to persist this long (s)
    double minNoteLength = 0.060;  // shorter segments are merged into a neighbour or dropped (s)
    float vibratoProminence = 0.15f;  // min swing (semitones) of an extremum to count for vibrato
    double vibratoMinHalf = 0.045; // half-period range accepted as vibrato (~3.1 .. 11 Hz)
    double vibratoMaxHalf = 0.160;
    float vibratoMaxSwing = 2.6f;  // max peak-to-peak (semitones) of a vibrato swing
    double smoothWidth = 0.024;    // box width used outside vibrato (s)
    int refineIterations = 3;      // boundary refinement passes (model fit -> step fit)
    double takeGap = 0.5;          // a capture continues the previous take if it resumes within this (s)
    // edit transfer after re-segmentation
    double matchOverlap = 0.5;     // overlap / shorter length
    float matchCentre = 0.5f;      // max centre difference (semitones)
    // note analysis
    float rampCents = 30.0f;       // an onset/release ramp must deviate this much from the stable part
    double rampWindow = 0.6;       // max length of the region searched for a ramp at each end (s)
    double driftSmooth = 0.10;     // second low-pass box of the drift curve (s); the first is one
                                   // vibrato period, or driftNoVibrato without vibrato
    double driftNoVibrato = 0.12;
    // ---- Melodyne-style note separation ---------------------------------------------------
    // Besides pitch departures (splitSemis), a note is split where
    //  * its vibrato-free centre moves to another level and stays there: the median of the
    //    centre curve over a window after the point differs from the median over a window
    //    before it by >= plateauSemis, both windows are flat (halves agree within 20% of the
    //    shift) and they skip a guard zone around the point (guard 0.3, windows 0.7 x
    //    plateauHold, each window at least one vibrato period inside vibrato, which the centre
    //    curve already cancels). Splits closer than 0.7 x plateauSemis in centre are undone.
    //  * the amplitude dips (re-articulation / new syllable): a valley of the smoothed level
    //    (dB) at least ampDipDb below the highest level within ampWindow on BOTH sides. Such
    //    boundaries are never merged for being at the same pitch.
    // `detail` scales the thresholds (effectiveConfig()); 0.5 = the values below as written.
    float detail = 0.5f;           // 0 = coarse (fewer, longer notes) .. 1 = fine (every plateau / syllable)
    float plateauSemis = 0.30f;    // level shift that starts a new note (semitones)
    double plateauHold = 0.10;     // ... that must hold this long on both sides (s; guard + window)
    float ampDipDb = 7.5f;         // amplitude valley depth that starts a new note (dB)
    double ampWindow = 0.25;       // the peaks around a valley are searched this far on each side (s)
};

// The thresholds segmentation actually uses at cfg.detail (clamped to 0..1). With
// g = 0.5 - detail: splitSemis and minNoteLength x 2^(0.6 g), plateauSemis x 2^(2 g),
// plateauHold x 2^g, ampDipDb x 2^(1.4 g); detail 0.5 returns cfg unchanged.
//   detail 0: split 0.68 st, min note 74 ms, plateau 0.60 st / 141 ms (barely below a split), dip 12.4 dB
//   detail 1: split 0.45 st, min note 49 ms, plateau 0.15 st / 71 ms, dip 4.6 dB
SegmentationConfig effectiveConfig (const SegmentationConfig& cfg);

class NoteSession
{
public:
    explicit NoteSession (SegmentationConfig cfg = {});
    ~NoteSession();
    NoteSession (const NoteSession&);
    NoteSession& operator= (const NoteSession&);

    const SegmentationConfig& config() const { return cfg_; }

    // ---- note separation detail (Melodyne's "note separation" sensitivity) ------------------
    // Re-segments all captured material at detail d (clamped to 0..1; no-op if unchanged).
    // Edits survive by MAJORITY OVERLAP: overlap = number of captured pitch points two notes
    // share (the same frames of the same pitch track, so it is time overlap within one sung
    // line, independent of lane numbering). A new note N takes the edit of the edited old note
    // O (state != Auto, or editedPitch != originalCentre, or a scale != 1) with which it shares
    // the most points, if they make up at least half of N or at least half of O. N then gets
    // O's state, modScale and driftScale, and
    //     N.editedPitch = O.editedPitch + O.driftScale * (N.originalCentre - O.originalCentre)
    // which makes N sound exactly like O did over the shared part (drift kept: a pitch offset;
    // drift removed: the same flat target). Ids move the same way (one-to-one, largest overlap
    // first). User splits/merges are not kept: the boundaries come from the new segmentation.
    void setDetail (float d);
    float detail() const { return cfg_.detail; }

    // ---- capture ------------------------------------------------------------------------
    // Ingests frames in arrival order. A run of frames replaces every stored frame in the
    // time range it covers (punch-in); consecutive calls of one take are stitched together,
    // a jump backwards or forwards by more than takeGap starts a new take. Marks the
    // covered range for re-segmentation (call segmentPending()).
    void addFrames (const CaptureFrame* frames, size_t count);
    // The next frames start a new take even if they continue in time (call when capture stops).
    void endTake();
    bool hasPendingSegmentation() const { return dirty_; }
    // Ingests waveform peak bins in arrival order (same punch-in rules as addFrames: a run of
    // bins replaces the stored bins of its range, a take continues within takeGap).
    void addWaveform (const WaveBin* bins, size_t count);
    // Re-segments the dirty range (expanded to whole notes touching it). Notes outside it are
    // untouched; edits/ids of re-detected notes are kept when they still match.
    void segmentPending();
    // Re-segments everything (edits transferred by matching). User splits/merges are lost.
    void resegmentAll();

    // ---- queries (GUI) ------------------------------------------------------------------
    const std::vector<CaptureFrame>& frames() const { return frames_; }      // time-sorted
    size_t firstFrameAtOrAfter (double time) const;                          // index into frames()
    const std::vector<Note>& notes() const { return notes_; }                // sorted by start, voice
    const Note* findNote (uint32_t id) const;
    std::vector<uint32_t> notesInRange (double t0, double t1) const;         // overlapping [t0, t1)
    int numVoices() const;                                                    // 1 + highest lane
    // Melodyne-style through-line of one lane: the captured pitch (with its amplitude) of all
    // notes of `voice` in time order, including their transitions, for points with
    // t0 <= time <= t1. The line breaks only at genuine gaps (no voiced point for more than
    // gapTolerance, or a jump > linkSemis, i.e. where the pitch track itself ended): a break is
    // ONE point with midi = NaN (isTrackBreak(), time = middle of the gap, amp 0); start a new
    // polyline after it. Never starts or ends with a break, never two in a row.
    void voiceTrack (int voice, double t0, double t1, std::vector<PitchPoint>& out) const;
    // The same line as it will sound after the edits: each point mapped by its note
    // (Note::mapPitch; Auto/Bypass = sung). Where two notes join without a break, the
    // difference of their edit offsets (mapped - sung at the last point of the first / first
    // point of the second) is faded in smoothstep-shaped over the transition (the non-stable
    // ends, each side 30..150 ms and at most half the note), half on each side, so the line
    // stays continuous. (Display only: the realtime override maps per note.)
    void editedTrack (int voice, double t0, double t1, std::vector<PitchPoint>& out) const;
    static bool isTrackBreak (const PitchPoint& p) { return p.midi != p.midi; }
    // changes whenever frames, waveform or notes change (cheap repaint check)
    uint64_t revision() const { return revision_; }

    // Waveform for drawing: min/max of the input over each of `bins` equal slices of [t0, t1)
    // (every 1 ms capture bin overlapping the slice counts), (0, 0) where nothing was captured.
    // Works at any zoom (many ms per slice or many slices per ms).
    void waveform (double t0, double t1, int bins, std::vector<std::pair<float, float>>& out) const;
    size_t waveformBinCount() const { return waveValid_; }                   // captured 1 ms bins
    bool waveformExtent (double& t0, double& t1) const;                      // false if empty
    // The note's amplitude at time t: linear interpolation of its curve's amp (held flat
    // before the first / after the last point, 0 outside [start, end)). If the note has no
    // amplitudes (peakAmp == 0) it falls back to the waveform peak around t.
    float noteEnvelope (const Note& note, double t) const;

    // ---- edits (return false if the id is unknown / the edit is invalid) -----------------
    bool setEditedPitch (uint32_t id, float midi);      // also sets state Manual
    // Pitch Modulation / Pitch Drift scales, clamped to 0..2. An Auto note becomes Manual
    // (editedPitch = originalCentre; snapping is up to the caller).
    bool setModulation (uint32_t id, float scale);
    bool setDrift (uint32_t id, float scale);
    bool setFlatten (uint32_t id, float amount);        // convenience: both scales = 1 - clamp(amount, 0, 1)
    bool setState (uint32_t id, NoteState s);
    bool resetNote (uint32_t id);                       // Auto, edited = centre, scales 1
    void resetAll();
    // ---- Melodyne macros on a set of notes (unknown ids are skipped; Bypass notes too).
    // Return the number of notes changed. Both make the notes Manual.
    // Correct Pitch Centre: p = editedPitch (Manual) or originalCentre (Auto); target =
    // snap(p) (nearest semitone when snap is empty); editedPitch = p + amount * (target - p),
    // amount clamped to 0..1 (1 = exactly on the grid, repeated calls converge).
    int correctPitchCentre (const std::vector<uint32_t>& ids, float amount, const std::function<float (float)>& snap = {});
    // Correct Pitch Drift: driftScale *= 1 - amount (amount clamped to 0..1; 1 removes the drift).
    int correctPitchDrift (const std::vector<uint32_t>& ids, float amount);
    // Splits at time (strictly inside, both parts must hold captured points). The left part
    // keeps the id, returns the right part's new id or 0.
    uint32_t split (uint32_t id, double time);
    // Merges two consecutive notes of the same voice. Keeps the earlier note's id; the edits
    // come from the earlier note unless it is Auto and the later one is not.
    bool merge (uint32_t idA, uint32_t idB);
    // Removes captured frames and waveform in [t0, t1] and re-segments what is left around it.
    void deleteRange (double t0, double t1);
    void clear();

    // ---- tool edits (Melodyne-style tools). All return false for an unknown id / invalid value.
    // Level edits (gain, mute, fades, formant) keep the note's pitch state (an Auto note stays
    // auto-tuned); pitch edits (transition, tilt, vibrato, drawing) make an Auto note Manual with
    // editedPitch = originalCentre.
    bool setGainDb (uint32_t id, float db);                       // clamped to -60 .. +24
    bool setMuted (uint32_t id, bool muted);
    bool setFades (uint32_t id, float fadeIn, float fadeOut);     // s, each clamped to 0 .. half the note
    bool setFormant (uint32_t id, float semis);                   // clamped to -12 .. +12
    bool setTransition (uint32_t id, float inSec, float outSec, float shape);   // s clamped to 0 .. 0.5 / note length; shape 0..1
    bool setTilt (uint32_t id, float semisPerSec, double anchor); // clamped to +-24 st/s; anchor clamped into the note
    // vibRateScale clamped to 0.25 .. 4, addCents to 0 .. 200, addRateHz to 0.5 .. 12
    bool setVibrato (uint32_t id, float vibRateScale, float addCents, float addRateHz);
    // DRAW tool: sets the drawn pitch over [ta, tb] (clipped to the note) to the line from ma to mb,
    // creating or extending the note's drawn curve (grid points between existing samples and the new
    // range are filled by linear interpolation). Makes the note Manual.
    bool drawPitch (uint32_t id, double ta, float ma, double tb, float mb);
    bool clearDrawn (uint32_t id);
    // FIX OCTAVE: moves the note's detection by semis (+-12): curve, drift, centre, edited pitch and
    // drawn curve move with it, fx.octave records the total (clamped to +-24).
    bool fixOctave (uint32_t id, int semis);
    // LEVELING: moves each note's loudness (noteLoudnessDb + gainDb) towards the mean of the given
    // notes by `amount` (0..1, 1 = all equally loud). Notes without amplitude are skipped. Returns
    // the number changed.
    int levelNotes (const std::vector<uint32_t>& ids, float amount);
    // The note's sung loudness: dB of the amplitude-weighted RMS of its curve amplitudes over the
    // stable part (whole note if it has none); -inf (lowest float) if it has no amplitudes.
    static float noteLoudnessDb (const Note& n);
    // A rough detection confidence 0..1 from how continuous and smooth the captured curve is.
    static float noteConfidence (const Note& n);

    // ---- timing edits (TIME tool) ----------------------------------------------------------------
    // Sets where the note is heard (out time). Melodyne-style: a neighbour in the same lane that is
    // attached (original gap <= kAttachGap) keeps its gap, so its near end follows and it is
    // stretched / compressed; a detached neighbour keeps its place and the gap absorbs the move.
    // Clamped so every affected note keeps 0.25x .. 4x its length (and >= 20 ms) and nothing
    // crosses a neighbour. Returns false for an unknown id; the applied times are in
    // findNote(id)->outStart() / outEnd().
    bool setTiming (uint32_t id, double outStart, double outEnd);
    bool moveTiming (uint32_t id, double delta) { const Note* n = findNote (id); return n != nullptr && setTiming (id, n->outStart() + delta, n->outEnd() + delta); }
    bool resetTiming (uint32_t id);                    // also resets the neighbours it moved
    bool hasTiming() const;                            // any note timed
    static constexpr double kAttachGap = 0.15;
    // out time -> source time, built from the timed notes (identity where nothing is timed). Each
    // cluster of timed notes is bracketed by identity anchors (at the nearest untimed note boundary,
    // at most 0.3 s away), so material outside the clusters is untouched.
    const PiecewiseMap& timingMap() const;
    double toOut (double src) const { return timingMap().inverse (src); }
    double toSrc (double out) const { return timingMap().map (out); }
    // Out-time ranges where the timing map is not the identity (sorted, disjoint).
    std::vector<std::pair<double, double>> warpedRanges() const;
    // Changes whenever a timing edit changes (cheap check for the plugin's playback plan).
    uint64_t timingRevision() const;

    // ---- warping material (B5 tempo lock) ---------------------------------------------------------
    // Moves everything (frames, waveform, notes with their edits and timing, coverage) through the
    // monotonic map oldTime -> newTime. Notes are re-analysed at their new length (edits are kept as
    // absolute pitches). The undo history no longer applies afterwards (material revision).
    void warp (const PiecewiseMap& oldToNew);
    // Frames and waveform bins in [t0, t1] (for takes).
    void extractMaterial (double t0, double t1, std::vector<CaptureFrame>& frames, std::vector<WaveBin>& bins) const;

    // ---- undo / redo -------------------------------------------------------------------------
    EditState editState() const;
    // Restores notes, ids and detail. Frames/waveform are untouched. Notes whose time span no
    // longer holds captured frames keep their curve as stored.
    void restoreEditState (const EditState& st);
    // Changes when captured material changes the notes (segmentation of new frames, imports,
    // shifts, clear, load): the undo history is no longer valid then.
    uint64_t materialRevision() const { return materialRevision_; }

    // ---- capture coverage (AUTO CAPTURE) -----------------------------------------------------
    // Time ranges that hold captured or imported material. AUTO CAPTURE only records where nothing
    // is covered yet; CAPTURE (re-capture) records everywhere. Merged, sorted, non-overlapping.
    void addCoverage (double t0, double t1);
    void removeCoverage (double t0, double t1);
    bool isCovered (double t) const;
    const std::vector<std::pair<double, double>>& coverage() const { return coverage_; }
    uint64_t coverageRevision() const { return coverageRevision_; }

    // ---- moving material (import placement / auto-align) -----------------------------------
    // Moves every frame, waveform bin (rounded to 1 ms), note and coverage range in [t0, t1] by
    // delta seconds; whatever was at the destination is removed first. Notes partly inside the range
    // move if their start is inside. No re-segmentation: notes and edits move intact.
    void shiftRange (double t0, double t1, double delta);
    // Replaces everything in [t0, t1] by these frames and waveform bins (an imported file), marks
    // [t0, t1] covered and segments the range. Edits of notes in the range are transferred when the
    // new notes match (as for a re-capture).
    void importMaterial (double t0, double t1, const std::vector<CaptureFrame>& frames, const std::vector<WaveBin>& bins);

    // ---- persistence --------------------------------------------------------------------
    std::string serialize() const;                     // versioned compact binary (v5)
    bool deserialize (const std::string& data);       // v1 .. v5; false (session unchanged) on bad data
                                                       // (v1/v2 load with the default detail)

    // ---- realtime table -----------------------------------------------------------------
    void attachStore (OverrideStore* store) { store_ = store; tableDirty_ = true; }
    std::unique_ptr<OverrideTable> buildOverrideTable() const;
    // Builds the table from the current notes and swaps it into the attached store.
    void publish();
    bool needsPublish() const { return tableDirty_; }

private:
    // waveform: sparse map of 1024-bin chunks, codes interleaved (min, max); an empty bin is
    // (127, -127); per 64-bin block a (min, max) summary of the codes for fast zoomed-out queries
    static constexpr int kChunkBits = 10, kChunk = 1 << kChunkBits, kBlock = 64, kBlocks = kChunk / kBlock;
    struct WaveChunk
    {
        std::array<int8_t, 2 * kChunk> v;
        std::array<int8_t, 2 * kBlocks> sum;
        int valid = 0;
        WaveChunk() { for (int i = 0; i < kChunk; ++i) { v[(size_t) (2 * i)] = 127; v[(size_t) (2 * i + 1)] = -127; } for (int b = 0; b < kBlocks; ++b) { sum[(size_t) (2 * b)] = 127; sum[(size_t) (2 * b + 1)] = -127; } }
    };
    // Writes bins [k0, k1] (codes: 2 per bin, or nullptr = clear).
    void writeWave (int64_t k0, int64_t k1, const int8_t* codes);
    void waveRange (int64_t k0, int64_t k1, int& mn, int& mx) const;    // code min/max over [k0, k1]

    void touch() { ++revision_; tableDirty_ = true; }
    void touchMaterial() { ++materialRevision_; touch(); }
    Note* editable (uint32_t id, bool pitchEdit);   // find + (pitchEdit: Auto -> Manual)
    Note* find (uint32_t id);
    void sortNotes();
    void markDirty (double t0, double t1);
    void resegmentRange (double d0, double d1, bool all, bool majorityTransfer = false);
    void trackImpl (int voice, double t0, double t1, bool edited, std::vector<PitchPoint>& out) const;
    void replaceFrames (const CaptureFrame* f, size_t n, double lo, bool loExclusive);
    uint32_t newId() { return nextId_++; }

    SegmentationConfig cfg_;
    std::vector<CaptureFrame> frames_;
    std::vector<Note> notes_;
    uint32_t nextId_ = 1;
    uint64_t revision_ = 0;
    uint64_t tableVersion_ = 0;
    bool dirty_ = false;
    double dirty0_ = 0.0, dirty1_ = 0.0;
    bool takeOpen_ = false;
    double takeLast_ = 0.0;
    std::map<int64_t, WaveChunk> wave_;
    size_t waveValid_ = 0;
    bool waveTakeOpen_ = false;
    int64_t waveTakeLast_ = 0;
    bool tableDirty_ = true;
    OverrideStore* store_ = nullptr;
    uint64_t materialRevision_ = 0;
    std::vector<std::pair<double, double>> coverage_;
    uint64_t coverageRevision_ = 0;
    // timing map cache (rebuilt when revision_ changed)
    mutable PiecewiseMap timingMap_;
    mutable std::vector<std::pair<double, double>> warped_;
    mutable uint64_t timingMapRev_ = ~uint64_t (0), timingSig_ = 0;
    void rebuildTimingMap() const;
};

// Computes a note's analysis fields (stableStart/End, originalCentre, drift, vibrato, peakAmp)
// from its curve, start and end. Deterministic. Used by segmentation, split, merge, v1 loading.
void analyseNote (Note& note, const SegmentationConfig& cfg);
// The centre analyseNote would compute for a curve spanning [curve.front, curve.back].
float estimateCentre (const std::vector<PitchPoint>& curve, const SegmentationConfig& cfg);

// 8-bit log level codec used for amplitudes and waveform peaks: code -127..127 (sign = sign
// of the value), 0 = below -84 dB, 1..127 = 2^-14 .. 2^1 in 0.72 dB steps.
int8_t encodeLevel (float x);
float decodeLevel (int8_t code);

} // namespace polytune::notes
