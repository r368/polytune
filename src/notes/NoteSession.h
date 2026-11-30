#pragma once
// =====================================================================================
//  NoteSession: the captured pitch track, its segmentation into note blobs, the user's
//  edits and their persistence. MESSAGE THREAD ONLY (not thread-safe, not realtime).
//
//  Units: time = host-timeline seconds (double), pitch = fractional MIDI (float, 60 = C4).
//  Captured frames are quantised on ingest (time to 1 us, pitch to 1/256 semitone) so that
//  serialisation is lossless.
// =====================================================================================
#include "OverrideTable.h"
#include "PitchCapture.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace polytune::notes {

struct PitchPoint
{
    double time;   // seconds
    float midi;    // captured (sung) pitch at that time
};

struct Note
{
    uint32_t id = 0;               // stable, unique, never 0
    int voice = 0;                 // lane index (0 = first lane); notes in one lane never overlap
    double start = 0.0;            // seconds, inclusive
    double end = 0.0;              // seconds, exclusive
    float originalCentre = 0.0f;   // robust, vibrato-compensated centre of the sung pitch (MIDI)
    float editedPitch = 0.0f;      // where the user wants the centre (MIDI)
    float flatten = 0.0f;          // 0 = keep natural drift/vibrato, 1 = perfectly flat
    NoteState state = NoteState::Auto;
    std::vector<PitchPoint> curve; // captured pitch of this note, time-sorted (for drawing)

    double length() const { return end - start; }
    // The pitch this note produces for a sung pitch (same maths as the realtime override).
    // Use it to draw the corrected curve: mapPitch(curve[i].midi).
    float mapPitch (float sung) const
    {
        if (state == NoteState::Bypass) return sung;
        if (state == NoteState::Auto) return sung; // auto-tune decides at playback
        return editedPitch + (1.0f - flatten) * (sung - originalCentre);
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
};

class NoteSession
{
public:
    explicit NoteSession (SegmentationConfig cfg = {});
    ~NoteSession();
    NoteSession (const NoteSession&);
    NoteSession& operator= (const NoteSession&);

    const SegmentationConfig& config() const { return cfg_; }

    // ---- capture ------------------------------------------------------------------------
    // Ingests frames in arrival order. A run of frames replaces every stored frame in the
    // time range it covers (punch-in); consecutive calls of one take are stitched together,
    // a jump backwards or forwards by more than takeGap starts a new take. Marks the
    // covered range for re-segmentation (call segmentPending()).
    void addFrames (const CaptureFrame* frames, size_t count);
    // The next frames start a new take even if they continue in time (call when capture stops).
    void endTake();
    bool hasPendingSegmentation() const { return dirty_; }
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
    // changes whenever frames or notes change (cheap repaint check)
    uint64_t revision() const { return revision_; }

    // ---- edits (return false if the id is unknown / the edit is invalid) -----------------
    bool setEditedPitch (uint32_t id, float midi);      // also sets state Manual
    bool setFlatten (uint32_t id, float amount);        // clamped to 0..1, sets Manual if Auto
    bool setState (uint32_t id, NoteState s);
    bool resetNote (uint32_t id);                       // Auto, edited = centre, flatten 0
    void resetAll();
    // Splits at time (strictly inside, both parts must hold captured points). The left part
    // keeps the id, returns the right part's new id or 0.
    uint32_t split (uint32_t id, double time);
    // Merges two consecutive notes of the same voice. Keeps the earlier note's id; the edits
    // come from the earlier note unless it is Auto and the later one is not.
    bool merge (uint32_t idA, uint32_t idB);
    // Removes captured frames in [t0, t1] and re-segments what is left around it.
    void deleteRange (double t0, double t1);
    void clear();

    // ---- persistence --------------------------------------------------------------------
    std::string serialize() const;                     // versioned compact binary
    bool deserialize (const std::string& data);       // false (session unchanged) on bad data

    // ---- realtime table -----------------------------------------------------------------
    void attachStore (OverrideStore* store) { store_ = store; tableDirty_ = true; }
    std::unique_ptr<OverrideTable> buildOverrideTable() const;
    // Builds the table from the current notes and swaps it into the attached store.
    void publish();
    bool needsPublish() const { return tableDirty_; }

private:
    struct Lane { double lastEnd; float lastPitch; };
    void touch() { ++revision_; tableDirty_ = true; }
    Note* find (uint32_t id);
    void sortNotes();
    void markDirty (double t0, double t1);
    void resegmentRange (double d0, double d1, bool all);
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
    bool tableDirty_ = true;
    OverrideStore* store_ = nullptr;
};

// Vibrato-compensated robust centre of a pitch curve (used by segmentation, split, merge).
float estimateCentre (const std::vector<PitchPoint>& curve, const SegmentationConfig& cfg);

} // namespace polytune::notes
