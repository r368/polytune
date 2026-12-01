#pragma once
// =====================================================================================
//  Phase 3 multi-track UI: the chord lane above the Note Editor (C8) and the inspector sections
//  MIDI GUIDE (C5), CHORD TRACK (C8), LINK (E2 / C7), MATCH TO LEAD (C6) and BATCH (F3).
// =====================================================================================
#include "NoteEditor.h"

// The chord lane: one box per chord on the same time axis as the notes below it. Click empty space
// (or a chord) for the chord picker, drag a chord's right edge to change its length, right-click /
// the picker's Delete removes it.
class ChordLane : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
{
public:
    ChordLane (PolyTuneProcessor& p, PianoRoll& r);
    void paint (juce::Graphics&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;

    // The chord picker for time t (the chord there, or a new one). Item ids: see applyMenu().
    juce::PopupMenu menuAt (double t);
    // Applies a picker result at t: 1000 + root * 100 + quality = set / change, 1 = delete,
    // 2 = extend to the next chord. Returns true if the track changed.
    bool applyMenu (int result, double t);
    // Adds a chord at t (start snapped to the DAW's beat grid, one bar long or up to the next chord).
    int addChordAt (double t, int root, int quality);
    double timeForX (float x) const;
    float xForTime (double t) const;

private:
    void timerCallback() override;
    PolyTuneProcessor& proc;
    PianoRoll& roll;
    int hoverIndex = -1;
    int resizeIndex = -1;
    bool dragged = false;
    uint64_t lastRev = ~uint64_t (0);
};

struct NoteEditorPanel::MultiUi
{
    explicit MultiUi (PolyTuneProcessor& p, PianoRoll& r) : lane (p, r) {}
    ChordLane lane;
    // MIDI GUIDE
    juce::ComboBox* guidePlace = nullptr;
    juce::TextButton *guideAnyOct = nullptr, *guideAuto = nullptr, *guideShow = nullptr;
    juce::Label* guideInfo = nullptr;
    // CHORD TRACK
    juce::TextButton *chordRec = nullptr, *chordSnapB = nullptr, *chordTargetsB = nullptr;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> chordTargetsAtt;
    juce::Label* chordInfo = nullptr;
    // LINK
    juce::ComboBox* group = nullptr;
    juce::TextEditor* name = nullptr;
    juce::TextButton *linkSpeedB = nullptr, *tracksB = nullptr;
    juce::Label* linkInfo = nullptr;
    // MATCH TO LEAD
    juce::ComboBox *lead = nullptr, *interval = nullptr;
    juce::TextButton *mPitch = nullptr, *mDrift = nullptr, *mVib = nullptr, *mTiming = nullptr;
    juce::Label* matchInfo = nullptr;
    std::vector<uint64_t> leadIds;
    juce::String peersKey;
    // BATCH
    juce::ComboBox *bKey = nullptr, *bScale = nullptr;
    juce::TextButton* bSnap = nullptr, *bCancel = nullptr, *bFiles = nullptr;
    juce::Slider *bCentre = nullptr, *bDrift = nullptr;
    double batchProgress = 0.0;
    juce::Label* batchInfo = nullptr;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::Array<juce::File> pendingFiles;
    bool wasBatch = false;
};
