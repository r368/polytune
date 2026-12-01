#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <set>
#include "PluginProcessor.h"
#include "notes/EditHistory.h"
#include "notes/NoteTools.h"

// Melodyne-style note view over the captured performance:
//  - every note is a blob shaped by its waveform / loudness (height follows the note's gain),
//  - a solid pitch-center line marks the stable "main" part of the note,
//  - the squiggly pitch curve shows scoops, falls, vibrato and drift.
// Edited notes override the auto-tune at playback; untouched notes stay auto-tuned.
// Every edit is undoable (Ctrl/Cmd+Z, Shift+Ctrl/Cmd+Z or Ctrl+Y).
class PianoRoll : public juce::Component, private juce::Timer
{
public:
    // Tool box (keys 1-9, 0 in this order).
    enum class Tool { Main, Center, Modulation, Drift, Split, Amplitude, Formant, Transition, Draw, Tilt, Time };   // Time: key I (timeline features)

    explicit PianoRoll (PolyTuneProcessor& p);

    void paint (juce::Graphics&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    bool keyPressed (const juce::KeyPress&) override;

    // Actions (used by the toolbar and the inspector too). With nothing selected they act on every
    // note. Each one is a single undo step (or part of the gesture opened with beginGesture()).
    void transposeSelection (float semis);
    void centerSelection();            // Pitch Center: put each note's flat line exactly on its (scale) note
    void snapSelectionToScale();       // SNAP TO SCALE button: always to the key/scale, vibrato and drift kept
    void setModulationSelection (float scale);
    void setDriftSelection (float scale);
    void toggleBypassSelection();
    void resetSelection();
    void mergeSelection();
    void selectAll();
    void clearAll();
    void zoomToFit();
    void zoomToRange (double t0, double t1);   // ARA 2: show [t0, t1] (the shown clip) and the notes in it
    void setDetail (float detail01);                                   // re-split notes, edits kept
    void correctPitchMacro (float centreAmount, float driftAmount);    // Melodyne "Correct Pitch"
    // tool edits
    void setGainSelection (float db);
    void setMutedSelection (bool muted);
    void setFadesSelection (float inSec, float outSec);
    void setFormantSelection (float semis);
    void setTransitionSelection (float inSec, float outSec, float shape);
    void setTiltSelection (float semisPerSec);
    void straightenSelection();        // drift 0 and tilt 0 (a dead-straight centre line, vibrato kept)
    void setVibratoSelection (float rateScale, float addCents, float addRateHz);
    void fixOctaveSelection (int semis);
    void levelSelection (float amount);
    void clearDrawnSelection();

    // Undo / redo. A slider drag or other continuous change is one step between beginGesture()
    // and endGesture().
    bool undo();
    bool redo();
    bool canUndo();
    bool canRedo();
    void beginGesture();
    void endGesture();

    // Off-pitch report: the n notes furthest from their target, in that order. NEXT (N) selects
    // and shows them one after the other. colourByPitch tints every note by its deviation.
    int findOffPitch (int n);
    void nextOffPitch();
    bool colourByPitch = false;
    std::vector<polytune::notes::OffPitch> offPitch;

    // The selected notes (all notes if none), time ordered; and their time range.
    std::vector<uint32_t> selectedOrAll() const;
    bool selectionRange (double& t0, double& t1, bool heard = false) const;   // heard: + timing edits (timeline features)
    const std::set<uint32_t>& selected() const { return selection; }
    void setSelection (const std::set<uint32_t>& ids) { selection = ids; repaint(); if (onSelectionChanged) onSelectionChanged(); }

    // In-plugin playback (DAW stopped): click a note to hear it (looped while the mouse is held,
    // so pitch drags are heard live); click the ruler to place the editor's own playhead and
    // play from it with PLAY or the space bar.
    void togglePlayback();
    void resumeFollow() { followSuspended = false; if (followPlayhead) revealTime (proc.transportPlaying.load() ? proc.playheadSeconds.load() : cursorTime); repaint(); }
    bool isPlaying() const;
    bool audition = true;
    double cursorTime = 0.0;
    std::function<void()> onPlaybackChanged;
    std::function<void (Tool)> onToolChanged;

    Tool tool = Tool::Main;
    void setTool (Tool t) { tool = t; if (onToolChanged) onToolChanged (t); repaint(); }
    bool snapToScale = true;
    bool followPlayhead = true;
    bool showWaveform = true;
    std::function<void()> onSelectionChanged;
    std::function<void (const juce::String&)> onInfo;   // hover/selection readout
    void auditionNote (uint32_t id);
    float selectionModulation() const;
    float selectionDrift() const;
    float snapPitch (float midi) const;
    static juce::String toolName (Tool);

    // ---- Phase 3 multi-track (drawing in MultiTrackUi.cpp) ----
    double viewStartTime() const noexcept { return viewStart; }
    double pixelsPerSecond() const noexcept { return pxPerSec; }
    static constexpr float keysWidth() noexcept { return keysW; }
    bool showGuide = true;                 // C5: MIDI guide notes as outlines
    bool showPeers = true;                 // C7: notes of the linked tracks as faded blobs
    std::set<uint64_t> hiddenPeers;        // C7: linked tracks (LinkNode ids) not drawn
    std::function<void()> onViewChanged;   // the chord lane follows the view
    // ---- end Phase 3 multi-track ----
    // ---- Timeline features (TimelineUi.cpp): TIME tool (D1) ----
    void resetTimingSelection();           // the selected notes (all if none) back to where they were sung
    std::function<void()> onTimingChanged; // after a TIME tool edit
    juce::Rectangle<float> noteRect (uint32_t id);   // where the note's blob is drawn (empty if unknown; tests)
    // ---- end timeline features ----

private:
    // ---- Timeline features (TimelineUi.cpp): TIME tool drag ----
    bool timeMouseDown (const juce::MouseEvent&, uint32_t hit);
    void timeMouseDrag (const juce::MouseEvent&);
    void timeMouseUp();
    int timeEdge = 0;                      // -1 start edge, 1 end edge, 0 move
    uint32_t timeId = 0;
    double timeGrabOut = 0.0, timeOrigStart = 0.0, timeOrigEnd = 0.0;
    std::map<uint32_t, std::pair<double, double>> timeOrigMove;   // out start / end of each selected note when a move began
    // ---- end timeline features ----
    // ---- Phase 3 multi-track (MultiTrackUi.cpp) ----
    void paintPeerUnderlay (juce::Graphics&, double t0, double t1);   // C7, caller holds the session lock
    void paintGuideOverlay (juce::Graphics&, double t0, double t1);   // C5
    double lastViewStart = -1.0, lastPxPerSec = -1.0;
    // ---- end Phase 3 multi-track ----
    void timerCallback() override;
    float xForTime (double t) const;
    double timeForX (float x) const;
    float yForMidi (float m) const;
    float midiForY (float y) const;
    float displayPitch (const polytune::notes::Note&) const;
    juce::Rectangle<float> noteBounds (const polytune::notes::Note&) const;
    uint32_t noteAt (juce::Point<float>) const;
    uint32_t noteAtTime (juce::Point<float>) const;   // DRAW: the note under x nearest in pitch
    void showMenu();
    void paintNote (juce::Graphics&, const polytune::notes::Note&, bool soloVoice, float waveNorm);
    void paintThroughLines (juce::Graphics&, const polytune::notes::NoteSession&, double t0, double t1);
    std::vector<polytune::notes::PitchPoint> trackScratch, editedScratch;
    juce::String describe (const polytune::notes::Note&) const;
    template <typename Fn> void editSelection (Fn&& fn);
    void noteChanged();   // after an edit outside editSelection

    PolyTuneProcessor& proc;
    std::set<uint32_t> selection;
    uint32_t hovered = 0;
    polytune::notes::EditHistory history;
    bool gesture = false;
    size_t offIndex = 0;

    double viewStart = 0.0;
    double pxPerSec = 120.0;
    float midiTop = 84.0f;
    float pxPerSemi = 16.0f;
    static constexpr float keysW = 46.0f;
    static constexpr float rulerH = 18.0f;

    enum class Drag { None, Move, Rubber, Pan, Scale, Tool, Time } drag = Drag::None;   // Time: timeline features
    juce::Point<float> dragStart;
    std::map<uint32_t, float> dragOrig;
    std::map<uint32_t, polytune::notes::NoteFx> dragFx;
    bool dragLeftPart = true;          // Transition tool: the note's start (true) or end
    uint32_t drawId = 0;               // DRAW tool: the note being drawn on
    double drawLastT = 0.0; float drawLastM = 0.0f;
    juce::Rectangle<float> rubber;
    double panStartTime = 0.0;
    float panStartMidi = 0.0f;
    uint64_t lastRevision = ~uint64_t (0);
    bool wasPreviewing = false;
    bool followSuspended = false, wasDawPlaying = false;
    double lastHostPos = -1.0;
    void revealTime (double t);
    std::vector<std::pair<float, float>> waveScratch;
};

// A tool box button with a drawn icon (Melodyne-style tool bar).
class ToolButton : public juce::Button
{
public:
    ToolButton (PianoRoll::Tool t, const juce::String& label);
    void paintButton (juce::Graphics&, bool over, bool down) override;
    const PianoRoll::Tool tool;
};

// A tile that can be dragged out of the plugin into the DAW / desktop: the files are written when
// the drag starts (or on click, into the export folder).
class DragTile : public juce::Component, public juce::SettableTooltipClient
{
public:
    DragTile (const juce::String& title, const juce::String& sub);
    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    std::function<juce::StringArray()> makeFiles;   // write the files, return their paths
    std::function<void (const juce::StringArray&)> onClickFiles;
    juce::String title, sub;
private:
    bool dragging = false, hover = false;
};

// Right-hand inspector: per-note settings of the selection + import / export / reports.
class NoteInspector : public juce::Component
{
public:
    struct Row { std::vector<juce::Component*> items; std::vector<int> widths; int height = 22; };
    void addRow (Row r) { rows.push_back (std::move (r)); }
    void resized() override;
    void paint (juce::Graphics&) override;
    int contentHeight() const;
    std::vector<int> headerYs;
private:
    std::vector<Row> rows;
};

class ChordLane;   // Phase 3 (C8), MultiTrackUi.h
class TakeLane;    // timeline features (D9), TimelineUi.h

class NoteEditorPanel : public juce::Component, public juce::FileDragAndDropTarget
{
public:
    // ---- Phase 3 multi-track (MultiTrackUi.cpp): MIDI guide, chord lane, LINK, MATCH TO LEAD, BATCH ----
    struct MultiUi;
    MultiUi& multiUi() { return *multi; }
    static bool isMidiFile (const juce::File&);
    bool importMidiGuideFile (const juce::File&);     // IMPORT MIDI (button / drop): uses the GUIDE settings
    ChordLane& chordLane();
    void pollMulti();                                 // the panel's 10 Hz timer (public for tests)
private:
    struct MultiUiDeleter { void operator() (MultiUi*) const; };
    std::unique_ptr<MultiUi, MultiUiDeleter> multi;
    void buildMultiInspector();
    void layoutChordLane (juce::Rectangle<int>& area);
    bool dropIsMidi = false;
public:
    // ---- end Phase 3 multi-track ----
    // ---- Timeline features (TimelineUi.cpp): TIMING & TAKES inspector, take lane ----
    struct TimelineUi;
    TimelineUi& timelineUi() { return *timeline; }
    TakeLane& takeLane();
    void pollTimeline();                              // the panel's 10 Hz timer (public for tests)
private:
    struct TimelineUiDeleter { void operator() (TimelineUi*) const; };
    std::unique_ptr<TimelineUi, TimelineUiDeleter> timeline;
    void buildTimelineInspector();
    void layoutTakeLane (juce::Rectangle<int>& area);
public:
    // ---- end timeline features ----

    explicit NoteEditorPanel (PolyTuneProcessor& p);
    ~NoteEditorPanel() override;
    void resized() override;
    void paint (juce::Graphics&) override;
    void paintOverChildren (juce::Graphics&) override;

    // IMPORT AUDIO by dropping a file on the editor.
    bool isInterestedInFileDrag (const juce::StringArray& files) override;
    void filesDropped (const juce::StringArray& files, int x, int y) override;
    void fileDragEnter (const juce::StringArray& f, int, int) override
    {
        dropHover = true;
        dropIsMidi = false;   // Phase 3: a MIDI guide gets its own drop text
        for (auto& x : f) if (isMidiFile (juce::File (x))) dropIsMidi = true;
        repaint();
    }
    void fileDragExit (const juce::StringArray&) override { dropHover = false; repaint(); }
    static bool isAudioFile (const juce::File&);

    // Starts an import with the IMPORT settings (placement, offset, auto-align).
    bool importFile (const juce::File& f);
    // Files for the export tiles (also used when dragging them out).
    enum class Export { Midi, NotesWav, PhrasesWav, SelectionWav };
    juce::StringArray exportFiles (Export);
    PianoRoll& pianoRoll() { return roll; }

private:
    void updateCaptureButton();
    void selectTool (PianoRoll::Tool);
    void refreshInspector();
    void pollStatus();
    void showExportMenu();
    void chooseImportFile();
    PolyTuneProcessor& proc;
    PianoRoll roll;
    bool dropHover = false;

    juce::TextButton captureBtn { "CAPTURE" }, autoBtn { "AUTO" }, editsBtn { "EDITS ON" }, snapBtn { "DRAG: SCALE" },
                     followBtn { "FOLLOW" }, fitBtn { "FIT" }, waveBtn { "WAVEFORM" },
                     undoBtn { "UNDO" }, redoBtn { "REDO" }, importBtn { "IMPORT AUDIO" }, exportBtn { "EXPORT" },
                     centerBtn { "SNAP TO SCALE" }, selectAllBtn { "SELECT ALL" }, bypassBtn { "BYPASS" }, resetBtn { "RESET" },
                     mergeBtn { "MERGE" }, clearBtn { "CLEAR ALL" },
                     playBtn { "PLAY" }, auditionBtn { "HEAR NOTES" };
    std::vector<std::unique_ptr<ToolButton>> tools;
    void updatePlayButton();
    struct PlayTimer : juce::Timer { std::function<void()> fn; void timerCallback() override { fn(); } } playTimer;
    juce::Label info, hint;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> editsAtt;

    // ---- inspector ----
    juce::Viewport inspectorView;
    NoteInspector inspector;
    std::vector<std::unique_ptr<juce::Component>> owned;
    template <typename T, typename... A> T& make (A&&... a) { owned.push_back (std::make_unique<T> (std::forward<A> (a)...)); return static_cast<T&> (*owned.back()); }
    juce::Label& label (const juce::String& text, bool header = false);
    juce::Slider& slider (double lo, double hi, double step, const juce::String& suffix, double dflt);
    juce::TextButton& button (const juce::String& text, bool toggle = false);
    void bindSlider (juce::Slider&, std::function<void (double)> apply);
    juce::Label* noteInfo = nullptr, *offInfo = nullptr, *importStatus = nullptr;
    juce::Slider *modS = nullptr, *driftS = nullptr, *tiltS = nullptr, *vibRateS = nullptr, *vibAddS = nullptr, *vibAddRateS = nullptr,
                 *transInS = nullptr, *transOutS = nullptr, *transShapeS = nullptr, *gainS = nullptr, *fadeInS = nullptr, *fadeOutS = nullptr,
                 *formantS = nullptr, *levelS = nullptr, *detailS = nullptr, *corrCentreS = nullptr, *corrDriftS = nullptr,
                 *offCountS = nullptr, *offsetS = nullptr, *globalTransS = nullptr;
    juce::TextButton *muteB = nullptr, *colourB = nullptr, *alignB = nullptr, *bendB = nullptr, *cancelImportB = nullptr;
    juce::ComboBox* placeC = nullptr;
    double importProgressValue = 0.0;
    juce::ProgressBar* progress = nullptr;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> transitionAtt;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::String lastStatus;
    bool refreshing = false, wasImporting = false;
    uint64_t araViewSeen = 0;          // ARA 2: the shown clip (zoom to it when it changes)
};
