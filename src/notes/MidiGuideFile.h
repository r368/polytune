#pragma once
// =====================================================================================
//  MIDI guide file reader (Phase 3, C5): a Standard MIDI File (format 0 or 1) to guide notes.
//
//  Timing: with the DAW's tempo (hostBpm > 0) every beat of the file lasts 60 / hostBpm seconds
//  (a clip exported from the DAW lines up with the song even if the file carries another tempo);
//  without a DAW tempo the file's own tempo map is used (120 BPM if it has none). SMPTE-timed
//  files always use their own timing. placeAt (seconds) is added to every note.
//  Drum notes (channel 10) are ignored.
// =====================================================================================
#include <juce_audio_basics/juce_audio_basics.h>
#include "MidiGuide.h"

namespace polytune::notes {

struct MidiGuideLoad
{
    std::vector<GuideNote> notes;
    double bpmUsed = 0.0;          // tempo the beats were converted with (0 = the file's tempo map / SMPTE)
    bool usedHostTempo = false;
    juce::String error;
};

inline bool loadMidiGuide (const juce::File& file, double hostBpm, double placeAt, MidiGuideLoad& out)
{
    out = {};
    juce::FileInputStream in (file);
    if (! in.openedOk()) { out.error = "Can't open the file"; return false; }
    juce::MidiFile mf;
    int fileType = 0;
    if (! mf.readFrom (in, true, &fileType)) { out.error = "Not a MIDI file"; return false; }
    const short tf = mf.getTimeFormat();
    const bool useHost = hostBpm > 1.0 && tf > 0;
    if (! useHost) mf.convertTimestampTicksToSeconds();
    out.usedHostTempo = useHost;
    out.bpmUsed = useHost ? hostBpm : 0.0;
    if (! useHost && tf > 0)
    {   // report the file's first tempo
        juce::MidiMessageSequence tempos;
        mf.findAllTempoEvents (tempos);
        out.bpmUsed = tempos.getNumEvents() > 0 ? 60.0 / tempos.getEventPointer (0)->message.getTempoSecondsPerQuarterNote() : 120.0;
    }
    const double secPerTick = useHost ? 60.0 / (hostBpm * (double) tf) : 1.0;
    for (int t = 0; t < mf.getNumTracks(); ++t)
    {
        juce::MidiMessageSequence seq (*mf.getTrack (t));
        seq.updateMatchedPairs();
        for (int i = 0; i < seq.getNumEvents(); ++i)
        {
            const auto* e = seq.getEventPointer (i);
            if (! e->message.isNoteOn() || e->message.getChannel() == 10) continue;
            const double on = e->message.getTimeStamp() * secPerTick;
            double off = e->noteOffObject != nullptr ? e->noteOffObject->message.getTimeStamp() * secPerTick : on + 0.25;
            if (! (off > on)) off = on + 0.05;
            GuideNote g;
            g.start = placeAt + on; g.end = placeAt + off;
            g.pitch = e->message.getNoteNumber();
            g.channel = e->message.getChannel();
            out.notes.push_back (g);
        }
    }
    if (out.notes.empty()) { out.error = "The file has no notes"; return false; }
    return true;
}

} // namespace polytune::notes
