#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <set>
#include "PluginProcessor.h"

// Melodyne-style piano roll over the captured pitch track. Edited notes override the
// auto-tune at playback; untouched notes stay under auto-tune control.
class PianoRoll : public juce::Component, private juce::Timer
{
public:
    explicit PianoRoll (PolyTuneProcessor& p);

    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    bool keyPressed (const juce::KeyPress&) override;

    // Actions (used by the toolbar too). All operate on the selection.
    void transposeSelection (float semis);
    void snapSelectionToScale();
    void setFlattenSelection (float amount);
    void toggleBypassSelection();
    void resetSelection();
    void mergeSelection();
    void selectAll();
    void clearAll();
    void zoomToFit();

    bool snapToScale = true;
    bool followPlayhead = true;
    std::function<void()> onSelectionChanged;
    int selectionSize() const { return (int) selection.size(); }
    float selectionFlatten() const;

private:
    void timerCallback() override;
    float xForTime (double t) const;
    double timeForX (float x) const;
    float yForMidi (float m) const;
    float midiForY (float y) const;
    juce::Rectangle<float> noteRect (const polytune::notes::Note&) const;
    uint32_t noteAt (juce::Point<float>) const;
    float snapPitch (float midi) const;
    void showMenu();
    template <typename Fn> void editSelection (Fn&& fn);

    PolyTuneProcessor& proc;
    std::set<uint32_t> selection;

    // View
    double viewStart = 0.0;     // seconds at left edge of the roll area
    double pxPerSec = 120.0;
    float midiTop = 84.0f;      // MIDI note at the top edge
    float pxPerSemi = 14.0f;
    static constexpr float keysW = 46.0f;

    // Drag state
    enum class Drag { None, Move, Rubber, Pan } drag = Drag::None;
    juce::Point<float> dragStart;
    std::map<uint32_t, float> dragOrigPitch;
    juce::Rectangle<float> rubber;
    double panStartTime = 0.0;
    float panStartMidi = 0.0f;
    uint64_t lastRevision = ~uint64_t (0);
};

class NoteEditorPanel : public juce::Component
{
public:
    explicit NoteEditorPanel (PolyTuneProcessor& p);
    void resized() override;
    void paint (juce::Graphics&) override;

private:
    void updateCaptureButton();
    PolyTuneProcessor& proc;
    PianoRoll roll;

    juce::TextButton captureBtn { "CAPTURE" }, editsBtn { "EDITS ON" }, snapBtn { "SNAP TO SCALE" },
                     followBtn { "FOLLOW" }, fitBtn { "FIT" }, autoBtn { "SNAP NOTES" },
                     bypassBtn { "BYPASS" }, resetBtn { "RESET" }, mergeBtn { "MERGE" }, clearBtn { "CLEAR ALL" };
    juce::Slider flattenSlider, transitionSlider;
    juce::Label flattenLabel, transitionLabel, hint;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> transitionAtt;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> editsAtt;
};
