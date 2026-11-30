#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <set>
#include "PluginProcessor.h"

// Melodyne-style note view over the captured performance:
//  - every note is a blob shaped by its waveform / loudness,
//  - a solid pitch-center line marks the stable "main" part of the note,
//  - the squiggly pitch curve shows scoops, falls, vibrato and drift.
// Edited notes override the auto-tune at playback; untouched notes stay auto-tuned.
class PianoRoll : public juce::Component, private juce::Timer
{
public:
    enum class Tool { Main, Center, Modulation, Drift, Split };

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

    // Actions (used by the toolbar too). With nothing selected they act on every note.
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
    void setDetail (float detail01);                                   // re-split notes, edits kept
    void correctPitchMacro (float centreAmount, float driftAmount);    // Melodyne "Correct Pitch"

    // In-plugin playback (DAW stopped): click a note to hear it (looped while the mouse is held,
    // so pitch drags are heard live); click the ruler to place the editor's own playhead and
    // play from it with PLAY or the space bar.
    void togglePlayback();
    void resumeFollow() { followSuspended = false; if (followPlayhead) revealTime (proc.transportPlaying.load() ? proc.playheadSeconds.load() : cursorTime); repaint(); }
    bool isPlaying() const;
    bool audition = true;
    double cursorTime = 0.0;
    std::function<void()> onPlaybackChanged;

    Tool tool = Tool::Main;
    bool snapToScale = true;
    bool followPlayhead = true;
    bool showWaveform = true;
    std::function<void()> onSelectionChanged;
    std::function<void (const juce::String&)> onInfo;   // hover/selection readout
    void auditionNote (uint32_t id);
    float selectionModulation() const;
    float selectionDrift() const;

private:
    void timerCallback() override;
    float xForTime (double t) const;
    double timeForX (float x) const;
    float yForMidi (float m) const;
    float midiForY (float y) const;
    float displayPitch (const polytune::notes::Note&) const;
    juce::Rectangle<float> noteBounds (const polytune::notes::Note&) const;
    uint32_t noteAt (juce::Point<float>) const;
    float snapPitch (float midi) const;
    void showMenu();
    void paintNote (juce::Graphics&, const polytune::notes::Note&, bool soloVoice, float waveNorm);
    void paintThroughLines (juce::Graphics&, const polytune::notes::NoteSession&, double t0, double t1);
    std::vector<polytune::notes::PitchPoint> trackScratch, editedScratch;
    juce::String describe (const polytune::notes::Note&) const;
    template <typename Fn> void editSelection (Fn&& fn);

    PolyTuneProcessor& proc;
    std::set<uint32_t> selection;
    uint32_t hovered = 0;

    double viewStart = 0.0;
    double pxPerSec = 120.0;
    float midiTop = 84.0f;
    float pxPerSemi = 16.0f;
    static constexpr float keysW = 46.0f;
    static constexpr float rulerH = 18.0f;

    enum class Drag { None, Move, Rubber, Pan, Scale } drag = Drag::None;
    juce::Point<float> dragStart;
    std::map<uint32_t, float> dragOrig;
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

class NoteEditorPanel : public juce::Component
{
public:
    explicit NoteEditorPanel (PolyTuneProcessor& p);
    ~NoteEditorPanel() override { playTimer.stopTimer(); if (proc.isPreviewLooping()) proc.stopPreview(); }
    void resized() override;
    void paint (juce::Graphics&) override;

private:
    void updateCaptureButton();
    void selectTool (PianoRoll::Tool);
    PolyTuneProcessor& proc;
    PianoRoll roll;

    juce::TextButton captureBtn { "CAPTURE" }, editsBtn { "EDITS ON" }, snapBtn { "DRAG: SCALE" },
                     followBtn { "FOLLOW" }, fitBtn { "FIT" }, waveBtn { "WAVEFORM" },
                     toolMain { "MAIN" }, toolCenter { "PITCH CENTER" }, toolMod { "MODULATION" },
                     toolDrift { "DRIFT" }, toolSplit { "SPLIT" },
                     centerBtn { "SNAP TO SCALE" }, selectAllBtn { "SELECT ALL" }, bypassBtn { "BYPASS" }, resetBtn { "RESET" },
                     mergeBtn { "MERGE" }, clearBtn { "CLEAR ALL" }, correctBtn { "APPLY CORRECTION" },
                     playBtn { "PLAY" }, auditionBtn { "HEAR NOTES" };
    void updatePlayButton();
    struct PlayTimer : juce::Timer { std::function<void()> fn; void timerCallback() override { fn(); } } playTimer;
    juce::Slider modSlider, driftSlider, transitionSlider, detailSlider, corrCentreSlider, corrDriftSlider;
    juce::Label modLabel, driftLabel, transitionLabel, info, hint, detailLabel, corrCentreLabel, corrDriftLabel;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> transitionAtt;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> editsAtt;
};
