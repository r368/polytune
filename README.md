# PolyTune

A free, real-time auto-tune plugin (VST3 for Windows and macOS, AU and Standalone on macOS) that corrects **single notes and whole chords**, at **any pitch range**.

## Modes

- **Mono (Classic):** a low-latency, one-note-at-a-time tuner for lead vocals. Set Retune to 0 ms for the hard "robot" effect, or raise it for natural correction.
- **Poly (Chords):** finds up to 8 notes at once (stacked vocals, choirs, guitar, piano, synth pads) and snaps each one to the key on its own. It keeps each note's harmonics together, so the timbre stays natural. Use *High Quality* for mixing and *Low Latency* for tracking.

## Note Editor (Melodyne-style manual override)

Click the **NOTE EDITOR** tab at the top right.

1. Get the notes in. There are three ways, and you can mix them:
   - **AUTO** (AUTO CAPTURE, on by default): just play your track in the DAW. Every section that has no notes yet is captured by itself. Sections you've already captured, imported or edited are never overwritten when you play them again, so your edits are safe.
   - **CAPTURE** (re-capture): while it's on, everything the DAW plays is recorded again and **replaces** the notes there. Edits carry over to the new notes where they match. Use it after you've re-recorded a take.
   - **IMPORT AUDIO**: drop a WAV, AIFF, FLAC or MP3 file on the editor, or press IMPORT AUDIO. PolyTune analyses the whole file in the background at full speed (a progress bar shows how far it's got) with the same detection it uses live. The notes appear without you playing anything, and you can hear them in PolyTune straight away. Where the file goes is set in the inspector under IMPORT AUDIO:
     - **at the DAW cursor** (default): **put Ableton's cursor at the start of the clip before you drop the file**, or
     - **at 0:00**, plus an **OFFSET** in ms.
     - **AUTO-ALIGN** (on by default): the first time the DAW plays over the imported section, PolyTune compares what it hears with the file and moves the notes, edits and audio to where the clip really is (to within a fraction of a millisecond). **NUDGE −10 / +10 ms** moves the last import by hand.
   PolyTune draws every note as a blob, chords included: each voice gets its own colour.
2. Listen inside PolyTune (with your DAW stopped). PolyTune keeps the audio it captured or imported, so:
   - **Click a note** to hear it. Keep the mouse held and it loops, so you hear the note change live while you edit it. **HEAR NOTES** turns this on or off.
   - **Click the time ruler** to place PolyTune's own playhead (the triangle), then press **PLAY** or the space bar to play from there with all your edits and the auto-tune.
   - The playhead follows Ableton: move Ableton's cursor while stopped and PolyTune's playhead snaps there. While anything plays, the view scrolls along (FOLLOW). Ruler clicks snap to note starts and ends (hold Alt to place it freely).
   - **The audio is saved with your project**: when the DAW saves, the audio goes into a compressed (lossless FLAC) file next to PolyTune's settings and comes back in the background when you reopen the project. See *Saved audio* below.
3. Edit the notes with the **tool box** (keys **1**-**9**, **0**). Click a note to select it, drag with the tool, double-click for the tool's default. The auto-tune keeps running on every note you **don't** touch.
   - **MAIN (1)**: drag notes up or down. They land on scale notes (DRAG: SCALE on) or any semitone (off); hold **Alt** for fine moves. **Up/Down** = a semitone, **Shift+Up/Down** = an octave. Double-click centres the note.
   - **CENTER (2)**: unsnapped, fine centring. Double-click centres the note.
   - **MOD (3)** / **DRIFT (4)**: drag up/down to scale the vibrato or the slow drift (0-200%). Double-click removes it.
   - **SPLIT (5)**: click inside a note to split it there. **MERGE (M)** joins selected notes.
   - **AMP (6)**: drag up/down to change the note's volume (1 dB per 4 px, Shift = fine). Double-click mutes / unmutes. The blob gets taller or smaller with the volume, and a muted note is drawn dashed.
   - **FORMANT (7)**: drag up/down to move the note's formants (1 semitone per 20 px) without changing its pitch. A purple beam over the note shows the shift. Double-click resets it.
   - **TRANS (8)**: drag the left half of a note sideways to set how long it takes to glide in from the sung pitch, the right half for how it leaves; drag up/down for the shape (smooth S-curve to fast start). Double-click resets it.
   - **DRAW (9)**: draw the pitch you want over a note with the mouse. Alt+click or double-click clears the drawing.
   - **TILT (0)**: grab one end of a note and drag up/down to slant it around the other end. Double-click resets it. **T** (or STRAIGHTEN) makes a note dead straight: drift and tilt to 0, vibrato kept.
   - **BYPASS (B)** leaves a note exactly as sung. **SNAP TO SCALE (S)** puts every selected note's centre on the nearest scale note, keeping vibrato and drift. **RESET (Delete)** hands a note back to the auto-tune. With nothing selected, the buttons and the inspector act on every note.
   - **Undo / redo everything**: **Ctrl/Cmd+Z**, **Shift+Ctrl/Cmd+Z** or **Ctrl+Y**, or the **UNDO** / **REDO** buttons. A whole drag (or a whole slider move) is one step. CLEAR ALL can't be undone, and capturing or importing new material over the notes starts a new history.
4. The **inspector** on the right shows the selected note (its confidence, and whether its octave was fixed) and all its settings:
   - **NOTE**: **OCT − / OCT +** (FIX OCTAVE) when the tracker heard a note an octave off. A low confidence ("?" on the note) is a hint to check it.
   - **PITCH**: modulation, drift and tilt. **VIBRATO**: the note's own vibrato at another speed (RATE), or a synthetic vibrato added on top (ADD DEPTH / ADD RATE).
   - **TRANSITION**: per-note IN / OUT times and SHAPE. ALL NOTES is the global Note Transition (how fast edited notes glide to their new pitch).
   - **LEVEL**: GAIN, FADE IN / FADE OUT, MUTE, and **LEVELING** (evens out the loudness of the selected notes by the amount set).
   - **FORMANT**, CLEAR DRAWN PITCH, **NOTE DETAIL** (how finely the performance is split into notes; edits are kept) and **CORRECT PITCH** (Melodyne's macro: CENTER and DRIFT amounts, then APPLY CORRECTION).
   - **OFF-PITCH REPORT**: FIND selects the N notes furthest from their target; **NEXT (N)** jumps to them one by one; COLOURS tints every note from green (in tune) to red (30 cents or more off).
5. **Export** (EXPORT menu, or drag a tile from the inspector straight into Ableton or onto the desktop). Each works on the selected notes, or all notes if none are selected:
   - **MIDI**: the notes as a .mid file at the DAW's tempo, one channel per voice, velocity from the note's loudness and gain, optionally with pitch bend (±2 semitones) that follows the sung or edited pitch. Muted notes are left out.
   - **NOTES** / **PHRASES**: one WAV per note, or per phrase (notes less than 0.3 s apart), rendered with your edits and the auto-tune.
   - **RENDER**: the selected section as one WAV, with edits and auto-tune.
   Clicking a tile saves into *Documents/PolyTune Exports*. The EXPORT menu has *Save As* versions.
6. **EDITS ON/OFF** lets you A/B your edits against plain auto-tune.

Edits are saved with your DAW project. Corrections are applied live during playback, so you can keep changing the auto-tune settings afterwards. Edits are tied to the song timeline, so edit with the plugin on the same track and at the same position you'll play back from.

**Saved audio.** The audio PolyTune keeps is saved as `<id>.flac` plus a small `<id>.json` index in the PolyTune audio folder (`~/Library/PolyTune/Audio` on macOS, `%APPDATA%\PolyTune\Audio` on Windows, `~/.config/PolyTune/Audio` on Linux). The project only stores the id. Every save that has new audio writes a new file and never changes an old one, so duplicated tracks, "Save As" copies and older versions of the project keep their own audio. Files from old saves are not deleted automatically. If you move a project to another computer, copy its files from that folder too, otherwise the notes and edits still load but there is nothing to listen to in PolyTune until the section is played again.

Zoom and scroll: use the mouse wheel to scroll pitch, Shift+wheel to scroll time, Ctrl/Cmd+wheel to zoom time and Alt+wheel to zoom pitch. **FIT** shows everything, and **FOLLOW** keeps the playhead in view.

## Working across tracks: MIDI guide, chord track, LINK, match to lead, batch

These live in the Note Editor: the **CHORDS** lane above the notes, and the **MIDI GUIDE**, **CHORD TRACK**, **LINK**, **MATCH TO LEAD** and **BATCH** sections of the inspector on the right (scroll down).

**MIDI guide (a melody as the target notes).** Drop a `.mid` file on the Note Editor, or press **IMPORT MIDI...** (the IMPORT AUDIO button takes `.mid` files too). The guide's notes are drawn as yellow outlines, and with **SNAP ON LOAD** (on by default) every detected note's pitch centre moves onto the guide note sounding at its time (the one that overlaps the note's steady part the most). Vibrato and drift are kept. If notes are selected, only those snap; otherwise all of them do. **SNAP TO GUIDE** does it again, for example after you change the selection.
- **PLACE**: the file's start goes at the DAW cursor (put it at the clip start first) or at 0:00.
- **Tempo**: the file's beats are converted with the DAW's tempo, so a clip exported from Ableton lines up even if the file says another tempo. When the DAW reports no tempo, the file's own tempo is used (120 BPM if it has none). Tempo changes in the song are not followed: the current DAW tempo is used for the whole file.
- **ANY OCTAVE** (on): the guide's note name in the octave nearest to what was sung, so a guide written an octave up still works. Off: exactly the guide's notes.
- Drum notes (MIDI channel 10) are ignored. The guide is saved with the project. Each snap is one undo step.

**Chord track.** The **CHORDS** lane above the notes shows chords on the song timeline.
- **Click** the lane to pick a chord: the key's own chords are at the top, every root and chord type is below. A new chord starts on the beat you clicked and lasts one bar (or until the next chord). Click a chord to change it. **Drag its right edge** to change its length (snaps to beats, Alt = free). The menu also has *Extend to the next chord* and *Delete*.
- **CHORD REC**: while it is on, chords you play on MIDI (2 or more notes) while the DAW plays are written into the lane, with the times of the MIDI notes. A quick release between two chords (up to 0.15 s) is bridged. Route MIDI to PolyTune as for MIDI targets (see *MIDI targets in your DAW*).
- **FROM GUIDE**: makes chords from a MIDI guide that has chords in it (2 or more notes at once).
- **SNAP: CHORD TONES**: SNAP TO SCALE then puts each note that sits under a chord on that chord's nearest chord tone. Notes with no chord under them go to the scale as before.
- **CHORD TARGETS** (a plug-in parameter): the live auto-tune follows the chord lane. While the DAW plays, notes under a chord are tuned to its chord tones, anywhere else to the key and scale. In-plugin playback and exports follow it too. MIDI notes you hold with MIDI TARGETS on still win.
- The chord track is saved with the project. Chord edits are not part of the Note Editor's undo.

**LINK (PolyTune on other tracks).** Every PolyTune in the same Ableton set finds the others. Set the same **GROUP** (A to H) on the instances that belong together, for example a lead and its backing vocals.
- A group shares **Key**, **Scale** (custom notes included) and the **chord track**. Change any of them on one track and the others follow. **LINK SPEED** also shares Retune Speed, Humanize, Flex-Tune and Note Transition between the instances that have it switched on.
- An instance that joins a group takes the group's settings.
- **TRACK NAME**: PolyTune takes the track's name from the DAW if the DAW passes it on (Ableton Live does for VST3), otherwise type one.
- **Multi-track view**: the notes of the other tracks in the group are drawn as faded, coloured blobs behind this track's notes, with their name and their pitch line, so you can line a backing vocal up against the lead. They are read-only. **SHOW TRACKS...** picks which ones are drawn. They update a few times a second while the other track is edited.

**MATCH TO LEAD (backing vocals).** On a backing vocal's PolyTune, choose the **LEAD** (another PolyTune in the group), select the backing notes (or none = all) and press **MATCH TO LEAD**. Each note is matched with the lead note it overlaps most; notes without one are left alone.
- **PITCH**: the note's centre goes to the lead note as it sounds (its edits, or its auto-tune) plus the **INTERVAL**: *Unison*, *Keep interval* (the interval the two were sung at, counted in scale steps, so a third stays a diatonic third of the corrected lead), or a fixed diatonic interval (3rd, 4th, 5th, 6th or octave, above or below), for example *3rd below* is a major or minor third, as the key needs.
- **DRIFT** and **VIBRATO**: with both on, the backing note copies the lead's whole pitch line (drift and vibrato) over the steady part of both notes. DRIFT alone copies the lead's slow drift and keeps the backing's own vibrato. VIBRATO alone sets the backing's vibrato to the lead's depth and rate.
- **TIMING**: each backing note also starts and ends with its lead note (as heard, so the lead's own timing edits count). It is a timing edit like the TIME tool's: the note plays time-stretched from the captured audio.
- It is one undo step.

**BATCH.** Pick a **KEY** and scale, **SNAP TO SCALE** (or a **CENTER** amount) and a **DRIFT** amount.
- **BATCH APPLY (THIS + LINKED)** sets that key and scale and corrects every note on this track and on every track in its LINK group at once. Only this track's part can be undone from this track's editor.
- **BATCH FILES...**: choose any number of audio files, then an output folder. Each file is analysed like IMPORT AUDIO, corrected with the preset, rendered with PolyTune's current settings and saved as *<name> (PolyTune).wav* (24-bit, mono, at the file's sample rate). It runs in the background with a progress bar. **CANCEL** stops it (finished files stay, no half-written files are left). With **RENDER HQ** on (TIMING & TAKES), the files are rendered with the high-quality engine.

## Timing, takes and tracking

These are in the Note Editor too: the **TIME** tool in the tool box, the **TAKES** lane under the notes, and the **TIMING & TAKES** section of the inspector.

**TIME tool (key I): move and stretch notes.**
- Drag the middle of a note to move it in time (all the selected notes move together). Drag the left or right edge (the outer 8 px) to move its start or end: the note is stretched or squeezed, and its pitch stays the same.
- A neighbour that touches the note (gap of 0.15 s or less) follows: its near end moves with it, so nothing overlaps and no gap opens. A neighbour further away stays where it is. Notes keep between 0.25x and 4x their length.
- A moved note is drawn where it will be heard, with a cyan bar above it and a dashed outline where it was sung. **Double-click** a note with TIME (or press **RESET TIMING**) to put it back. Each drag is one undo step.
- How it sounds: the edited stretch of the song plays from PolyTune's captured audio, time-stretched (WSOLA), instead of the DAW's audio. Everything else passes as before, with the same latency. A project with no timing edits sounds exactly as before. Exports, RENDER and in-plugin playback include the timing too.

**Takes and comping.**
- Turn **NEW TAKES** on. **CAPTURE** becomes **CAPTURE TAKE**: press it and play the DAW. What you sing is recorded as a new take (Take 2, 3, ...) instead of replacing the notes. The earlier performance is kept as a take. AUTO CAPTURE pauses while a take is armed.
- The **TAKES** lane shows which take plays where. The newest take plays by default: it is what the DAW plays, so it is not played from the store.
- Click a section in the lane (or select notes and press **TAKE...**) and choose a take. That take's notes appear in the editor and its audio plays from the store for that section (or for the selected notes' time range), with 5 ms crossfades. A chosen section has a solid outline and "(chosen)". Each choice is one undo step: **UNDO** steps back through the note edits first and then through take choices.
- Takes are saved with the project: the take list in the plug-in state, and their audio next to the captured audio (sidecar version 2). Projects saved by older versions still load.

**TRACKING (record without the edits getting in the way).**
- **TRACKING** (a plug-in parameter, *Tracking Mode*): **Off**: the edited notes play as usual. **Tuned (Low Latency)**: live auto-tune with the low-latency engine (288 samples instead of about 1056) and *no* note edits, so a new performance is never given the old take's edits. **Dry**: your input passes untouched, with no latency.
- **WHEN** (*Tracking Mode When*): **Always**, or **While DAW Records**, which switches tracking on only while the DAW records and keeps the edits during playback. Some DAWs re-check the latency only when playback starts, so with this setting the latency change at record start may not be compensated until the next start.
- While tracking, PolyTune still captures what you sing (AUTO CAPTURE, CAPTURE or CAPTURE TAKE), so the new performance gets its own notes.

**LOCK TO BEATS (tempo changes).** With it on, PolyTune learns where the captured material sits in beats while the DAW plays (from the DAW's tempo and beat position, tempo maps included). When you later change the tempo (or the tempo map), the notes, their edits, the timing edits, the takes and the captured audio move to stay on their beats, and the stored audio is time-stretched to match. A section is moved once it is played at the new tempo. The beat map is saved with the project.

**FOLLOW CLIPS (on by default).** If you move the audio clip in the DAW, PolyTune notices that the audio it hears no longer matches what it captured there, looks for that audio up to 30 s away, and moves the notes, edits, takes and captured audio with it. The status line says how far it moved them, and it is one undo step. It needs captured material to compare with, and it moves one captured section at a time as it is played.

**RENDER HQ.** Exports, RENDER, the EXPORT tiles and BATCH FILES use the high-quality engine: a phase vocoder with an 8192-sample window. It is too slow to run live, and it is cleaner on held, shifted notes. In tests a mono vowel shifted up 3 semitones goes from -64.9 dB to -82.0 dB of distortion and noise; a pure sine from -30.5 dB to -82.5 dB. In Poly mode the larger window helps sustained vowels (-75.9 to -82.0 dB) but not pure sines or low notes (about the same, within 4 dB). Playback in the DAW is not changed.

## ARA 2: editing clips in the DAW (Live 13, Studio One, Logic, Cubase, Reaper ...)

PolyTune is also an **ARA 2** plug-in (VST3 and AU), like Melodyne. In a host with ARA, PolyTune gets each clip's audio straight from the DAW. You don't record it in by playing the song.

- **Analysis:** each clip is analysed in the background the first time you open it. The Note Editor's status line shows `ARA - <clip> - analysing 40%`, then `ARA - <clip> - N notes`.
- **Editing:** the Note Editor shows the notes of the clip **selected in the DAW**. With nothing selected, it shows the clip under the playhead and switches as the song plays. Edits belong to the clip, not to a time in the song:
  - move the clip and its edits move with it;
  - trim the clip and the edits stay on the same sung notes;
  - copy the clip: when the DAW makes the copy its own ARA modification (most do), the copy starts with the same edits and is then edited on its own. Otherwise the copies share their edits.
- **Saving:** the notes and edits are saved in the DAW project, in the ARA part of the project file. A reopened project is not analysed again.
- **Playback:** each clip plays its own audio, corrected with its edits, with **no latency**. The Mode, Retune, key/scale and other settings still apply. After an edit, the corrected clip is rendered again in the background. While that runs, the status line shows `rendering`, and the clip plays its previous version (or, the very first time, the uncorrected audio) until the new one is ready. An export or bounce waits for it.
- **Without ARA** (Live 12 and every non-ARA host): nothing changes. PolyTune is the normal real-time plug-in described above. Load it as an audio effect, and the Note Editor records what plays through it.

### Ableton Live 13 (Arrangement View)

Ableton added ARA 2 in **Live 13**, announced on 10 Nov 2026 and in public beta now, with release planned for early 2027. Ableton's announcement says ARA processors open **inside Arrangement View audio clips**, on single clips and take lanes. Session View clips are not supported. Only **one ARA plug-in** can be used in a Set at a time, and you can render the edits to audio or remove the ARA processor afterwards.

To use PolyTune there:

1. Use the **VST3** on Windows, or the VST3 or AU on macOS. In *Settings → Plug-Ins*, turn on VST3 (and AU) plug-ins and rescan.
2. In **Arrangement View**, select the audio clip (or take lane), open its Clip View, and choose **PolyTune** as the clip's ARA plug-in.
3. The PolyTune window opens on the **NOTE EDITOR** tab with that clip's notes. Edit as usual. Select another clip in the Arrangement to edit that one.
4. To commit, use Live's render/consolidate option for the ARA clip, or keep PolyTune live on the clip.

**Not confirmed:** I wrote this from Ableton's announcement and press coverage, before testing in Live 13 itself. The exact name and place of the control that adds an ARA plug-in to a clip may differ in the beta (in Studio One and Cubase it is called an *ARA extension*). If PolyTune is missing from Live 13's ARA list, check that the VST3 version is installed, not an older copy. PolyTune is an ARA 2 *effect*, so it should appear anywhere Melodyne does.

Other ARA hosts:
- **Studio One:** drag PolyTune onto the audio event, or use the event's context menu, where ARA plug-ins such as Melodyne are listed.
- **Cubase / Nuendo:** *Audio → Extensions → PolyTune*.
- **Logic Pro:** pick it in the track's ARA plug-in slot (AU).
- **Reaper:** load it as the item's FX. Reaper hands ARA plug-ins the item's audio.

## Controls

| Control | What it does |
|---|---|
| Key / Scale | 13 scales plus Custom. In the note strip, click a note to turn it **On** or **Remove** it (sung pitch near it is retuned to the next scale note), or right-click / Alt-click to **Bypass** it (sung pitch near it is left as sung). |
| Input Type | Wide (any range), Soprano, Alto / Tenor, Low Male, Instrument, Bass Instrument. Sets the detection range. Lowest / Highest apply to Wide. |
| Retune Speed | How fast notes snap to pitch, 0 to 400 ms. 0 ms is the hard robot effect. One-click presets: Robot 0, Fast 10, Medium 40, Natural 100, Slow 250. |
| Humanize | 0 to 100%. Short notes still snap, but held notes are corrected more slowly and on their centre, so the singer's own drift, vibrato and scoops into notes survive. |
| Flex-Tune | 0 to 100%. Only corrects when the singer is already near the target note; bends and expressive moves further away pass through. 0 = off. |
| Natural Vibrato | −12 to +12 dB. Turns the singer's own vibrato down or up around the corrected pitch. |
| Amount | How far notes are corrected (0 to 100%). |
| Tolerance | Notes whose centre is already within this many cents of the target are left alone. |
| Scale Detune | ±100 cents. Moves the whole target grid (for a band tuned off A440). |
| Transpose | Shifts the pitch after correction (±24 semitones). |
| Keep Formants / Formant / Throat | Keeps the singer's character when shifting; Formant moves the formants on purpose; Throat (50 to 180%) models a shorter or longer vocal tract. |
| Tracking | How easily quiet or breathy notes get tracked (Auto-Tune's Tracking). |
| Voices | Poly mode: the maximum number of simultaneous notes. |
| MIDI Targets / Any Octave | Play MIDI notes into the plugin and it tunes to exactly those notes (with Any Octave on, to those note names in any octave). |
| Learn MIDI | The notes you hold on a MIDI keyboard become the scale. |
| Create Vibrato | Shape (sine, square, sawtooth), Rate, Depth, Delay, Onset, Variation and Amplitude (tremolo). Added to auto-tuned notes. |
| A4 Ref | Tuning reference from 415 to 466 Hz. |
| Mix / Output | Dry/wet blend and output level. |
| Clip Guard | A peak limiter at −0.3 dBFS on the output, so nothing leaves the plugin clipped. It does nothing below that level. |
| Stabilizer | 0 to 100 ms. A new target note must be held this long before the correction moves to it, so a wobbly voice sitting between two notes doesn't flip back and forth. 0 = off. |
| Chord Targets | The live auto-tune follows the chord track: notes under a chord go to its chord tones (see *Working across tracks*). |
| Tracking Mode / When | Off, Tuned (Low Latency) or Dry, Always or While DAW Records: record a new take without the Note Editor's edits (see *Timing, takes and tracking*). |
| Detect Key / heatmap | The pink bars under the note strip show how long you've sung each note since **RESET**. **DETECT KEY** sets Key and Scale (major or minor) from that. |

The third row of the AUTO-TUNE tab switches between **VIBRATO** (Create Vibrato) and **ADVANCED**:

| Control | What it does |
|---|---|
| Breath Protect | On by default. Breaths and "s"/"sh" sounds are passed through untouched (no pitch or formant shift), so they never sound robotic or warbly. The ADVANCED row shows what the input is right now (voiced / breath / sibilant). |
| Breath Level | −24 to +6 dB. Turns breaths down (or up). Needs Breath Protect. |
| De-ess | 0 to 100%. Turns sibilants down by up to 12 dB. Needs Breath Protect. |
| Octave Guard | On by default. Stops the pitch detection from jumping an octave on a weak fundamental or vocal fry. Real octave leaps are still followed. |
| Low Latency | Mono mode only: 6 ms latency instead of 22 ms, for singing live through the plugin. Very low voices shifted down by several semitones sound slightly rougher than in the normal mode. The latency is shown at the bottom right, in ms. |
| Scenes | Save the current settings as scene 1 to 8 and recall them from the menu, or with MIDI program change 1 to 8. Scenes are saved with the project. |

Every control is a normal plugin parameter, so it can be automated in your DAW.

**MIDI Learn:** right-click any knob, switch or menu on the AUTO-TUNE, HARMONY or CHARACTER tab and choose **MIDI Learn**, then move a knob or fader on your MIDI controller. The control's name shows the CC number it's mapped to. **Clear MIDI** removes the mapping. Mappings are saved with the project.

## Harmony

The **HARMONY** tab adds up to 4 harmony voices and up to 8 doubles, all made from your lead vocal in real time, in stereo, lined up with the lead (no extra latency).

| Control | What it does |
|---|---|
| Source | **Scale Intervals:** each voice follows you at an interval (−2 octaves to +2 octaves) in the Key / Scale set on the AUTO-TUNE tab, counted in scale steps, so a "+3rd" is a major or minor third as the key needs. Hold a chord on MIDI and the voices snap to its chord tones. **MIDI Notes:** hold up to 4 notes; each voice sings one held note (lowest first). |
| Voice 1–4: Interval / Level / Pan | The interval of each voice (Scale Intervals source), its level (−30 to +6 dB) and its place in the stereo field. Each voice shows the note it's singing. Harmony voices keep your vibrato and only sing while you sing a note. |
| Doubles | 0 to 8 double-tracked copies of the lead, each slightly detuned and delayed. |
| Spread / Tightness / Level | How wide the doubles are spread in stereo, how tight they are (100% = closely matched, 0% = loose), and their level (−30 to +6 dB). |
| Stack Humanize | 0 to 100%. Gives every harmony voice and double its own slight pitch drift, timing and tone, so the stack sounds like several singers. |
| Lead Level | −60 to +6 dB. Level of the lead (the auto-tuned vocal), so you can turn it down to hear the stack alone. |
| Harmony Mix | 0 to 100%. Level of the whole harmony and doubles stack. |

The plugin reports its latency to your DAW, so your tracks stay in time.

## Character

The **CHARACTER** tab changes how the voice sounds, not which notes it sings. It's classic signal processing (no AI models), runs in real time and adds no latency. There are two sets of controls: **LEAD** for the auto-tuned lead vocal, and **STACK** for the harmonies and doubles together, so the doubles can sound like a different singer. Everything is off by default, and at the defaults the plugin's output is exactly the same as without this feature.

| Control | What it does |
|---|---|
| Preset | Off, Natural, Deeper, Younger, Airy, Gritty, Child, Giant, Robot. Choosing a preset sets the knobs below; you can then adjust them, and the preset name shows **(edited)**. A project or scene keeps your adjusted values. |
| Gender | −100 to +100. Moves the formants (the vowel colour) by up to 6 semitones: down for a deeper, bigger voice, up for a lighter, younger one. The pitch doesn't change. Breaths and "s" sounds are left alone. |
| Age / Brightness | −100 to +100. Tilts the tone by up to 3 dB per octave around 1 kHz: darker and older, or brighter and younger. |
| Breathiness | 0 to 100%. Adds air shaped by the voice itself, only on sung notes. Breaths, consonants and silence are left untouched, using the same voiced / breath / sibilant detection as Breath Protect. |
| Grit / Growl | 0 to 100%. Roughness locked to the sung pitch, with an undertone an octave below it, like vocal fry or a growl. On the stack, every voice gets its own growl at its own pitch. |
| Throat / Nasal | 0 to 100%. A resonance at 1 kHz, up to +12 dB, for a nasal or "throaty" colour. This is a different control from the Throat knob on the AUTO-TUNE tab. |
| Width (stack only) | 0 to 200%. Stereo width of the harmonies and doubles: 0% is mono, 100% leaves it as it is, 200% is twice as wide. |

The lead's character also applies to note playback in the Note Editor, to RENDER, the exports and BATCH, and to ARA clip playback. Every control is a normal plugin parameter, so it can be automated in your DAW.

## MIDI targets in your DAW
- **FL Studio:** In the plugin wrapper settings, set a MIDI input port, then route a MIDI Out channel to that port.
- **Ableton Live:** On a MIDI track, set *MIDI To* to the audio track that has PolyTune on it, then choose PolyTune.
- **Logic / Studio One / Reaper:** Use the plugin's sidechain MIDI input or route MIDI to the plugin.

## Installing the downloaded build

Download **PolyTune-Windows** or **PolyTune-macOS** from the latest green run under the repo's Actions tab (Artifacts are at the bottom of the run page).

- **Windows:** unzip, then copy the whole `PolyTune.vst3` folder to `C:\Program Files\Common Files\VST3\` and rescan plugins in your DAW. `PolyTune.exe` is a standalone version for quick tests. Windows may show a SmartScreen warning because the app isn't code-signed; choose *More info → Run anyway*.
- **macOS:** unzip, then copy `PolyTune.vst3` to `~/Library/Audio/Plug-Ins/VST3/` and `PolyTune.component` to `~/Library/Audio/Plug-Ins/Components/`. The build isn't notarized, so clear the download flag once in Terminal:
  `xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST3/PolyTune.vst3 ~/Library/Audio/Plug-Ins/Components/PolyTune.component`

## Building

You need CMake 3.22 or newer and a C++17 compiler (Visual Studio 2022 on Windows, Xcode on macOS). The build downloads JUCE automatically.

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

The plugins end up in `build/PolyTune_artefacts/Release/`. To install them, copy `PolyTune.vst3` to `C:\Program Files\Common Files\VST3` on Windows or to `~/Library/Audio/Plug-Ins/VST3` on macOS, and copy `PolyTune.component` to `~/Library/Audio/Plug-Ins/Components`.

**ARA 2** is on by default (`-DPOLYTUNE_ARA=OFF` builds the plain plug-in). JUCE needs Celemony's ARA SDK 2.2.0. CMake fetches it from GitHub (`Celemony/ARA_SDK`, tag `releases/2.2.0`, only its `ARA_API` and `ARA_Library` parts), so CI builds ARA on Windows and macOS with no extra steps. To use a local copy, pass `-DJUCE_GLOBAL_ARA_SDK_PATH=/path/to/ARA_SDK`.

The tests run with `cmake -S tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests`. An end-to-end plugin test builds with `-DPOLYTUNE_HOST_TEST=ON` (`PolyTuneHostTest`, `PolyTuneLiveHostTest`, and `PolyTuneMultiHostTest` for the MIDI guide, chord track, LINK, match-to-lead and batch features, which runs several plug-in instances in one process, and `PolyTuneTimelineHostTest` for timing edits, RENDER HQ, tracking, clip follow, lock to beats, takes and their UI). With ARA there are also two ARA tests:
- `PolyTuneARAHostTest` is an ARA host built on JUCE's ARA hosting. It loads the built VST3 as an ARA plug-in and checks five things: the analysis of a sung test clip, the rendered clip output, an edit after moving or trimming the clip, the archive round-trip, and that the clip plays with the lead's CHARACTER settings.
- `PolyTuneARAEditorTest` runs the processor and Note Editor in process. It checks the clip under the playhead, the host's selection, the `ARA` status line, and that editor edits reach the clip's audio.

`PolyTuneLiveHostTest` also covers the CHARACTER tab. Run it with `POLYTUNE_CHARACTER_DUMP=<folder>` to save the plugin's default output for a set of scenarios. A later build run with `POLYTUNE_CHARACTER_REF=<folder>` then checks that its default output is bit-identical to that saved output.

GitHub Actions (`.github/workflows/build.yml`) builds Windows and macOS on every push. You can download the results from the run's Artifacts.

## License
The code uses JUCE 8, which is free under the JUCE Starter licence for personal and small commercial use, or under AGPLv3.
