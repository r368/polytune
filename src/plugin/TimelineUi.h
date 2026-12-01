#pragma once
// =====================================================================================
//  Timeline features UI: the TIME tool in the PianoRoll (D1), the take lane below the notes (D9)
//  and the inspector section TIMING & TAKES (A5 tracking, D9 new takes / take choice, B5 lock to
//  beats, B4 follow clips, A6 RENDER HQ, D1 reset timing). The processor side is in
//  TimelineFeatures.cpp.
// =====================================================================================
#include "NoteEditor.h"

// The take lane: the comp (which take plays where) on the same time axis as the notes above it.
// A section chosen by the user (played from the stored audio) has a solid outline. Click a section
// for the takes recorded there: choosing one plays it for that section (or for the selected notes).
class TakeLane : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
{
public:
    TakeLane (PolyTuneProcessor& p, PianoRoll& r);
    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;

    // The take menu for song time t. Item ids: 1000 + take id = this section, 2000 + take id = the
    // selected notes' time range (when notes are selected). Empty when no take holds audio at t.
    juce::PopupMenu menuAt (double t);
    bool applyMenu (int result, double t);   // true if a take was chosen
    double timeForX (float x) const;
    float xForTime (double t) const;
    std::function<void()> onTakeChosen;

private:
    void timerCallback() override;
    PolyTuneProcessor& proc;
    PianoRoll& roll;
    uint64_t lastRev = ~uint64_t (0);
    double lastView = -1.0, lastPps = -1.0;
    bool lastArmed = false;
};

struct NoteEditorPanel::TimelineUi
{
    TimelineUi (PolyTuneProcessor& p, PianoRoll& r) : lane (p, r) {}
    TakeLane lane;
    // the controls live in the panel's `owned` list; the attachments here are destroyed first
    // (~NoteEditorPanel resets `timeline` before its members go)
    juce::ComboBox *tracking = nullptr, *trackWhen = nullptr;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> trackingAtt, trackWhenAtt;
    juce::TextButton *newTakes = nullptr, *takeB = nullptr, *lockBeats = nullptr, *follow = nullptr, *hq = nullptr, *resetTiming = nullptr;
    juce::Label* info = nullptr;
    juce::String lastInfo;
    bool laneShown = false;
};
