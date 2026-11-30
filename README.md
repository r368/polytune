# PolyTune

A free, real-time auto-tune plugin (VST3 for Windows and macOS, AU and Standalone on macOS) that corrects **single notes and whole chords**, at **any pitch range**.

## Modes

- **Mono (Classic):** a low-latency, one-note-at-a-time tuner for lead vocals. Set Retune to 0 ms for the hard "robot" effect, or raise it for natural correction.
- **Poly (Chords):** finds up to 8 notes at once (stacked vocals, choirs, guitar, piano, synth pads) and snaps each one to the key on its own. It keeps each note's harmonics together, so the timbre stays natural. Use *High Quality* for mixing and *Low Latency* for tracking.

## Note Editor (Melodyne-style manual override)

Click **NOTE EDITOR** at the top right.

1. Press **CAPTURE** and play your track (or a section of it) in the DAW. PolyTune listens and draws every note as a blob, chords included: each voice gets its own colour. Recording a section again replaces just that section.
2. Listen inside PolyTune (with your DAW stopped). PolyTune keeps the audio it heard while capturing, so:
   - **Click a note** to hear it. Keep the mouse held and it loops, so you hear the note change live while you drag it up or down, or change its vibrato or drift. **HEAR NOTES** turns this on or off.
   - **Click the time ruler** to place PolyTune's own playhead (the triangle), then press **PLAY** or the space bar to play from there with all your edits and the auto-tune. Click the ruler again while playing to jump.
   - The playhead follows Ableton: move Ableton's cursor while stopped and PolyTune's playhead snaps there and the view jumps to it. While anything plays, the view scrolls along in real time (FOLLOW). Scrolling by hand pauses following until the next play or ruler click. Ruler clicks snap to note starts and ends (hold Alt to place it freely).
   - The audio is kept for this session only, not saved in the project. After reopening a project, capture the section again to hear it here.
3. Edit the notes. The auto-tune keeps running on everything you **don't** touch, and the notes you edit override it:
   - **Drag a note up or down** to move it. It lands on scale notes (DRAG: SCALE on) or on any semitone (off), or hold **Alt** for fine, unsnapped moves. You can move a note out of the key on purpose.
   - **Up/Down arrows** move a semitone; **Shift+Up/Down** move an octave.
   - **FLATTEN** removes drift and vibrato: 0% keeps the natural movement, 100% makes the note dead straight.
   - **BYPASS (B)** leaves a note exactly as sung, with no auto-tune at all.
   - **SNAP TO SCALE (S)** puts the centre of every selected note on the nearest note of the key/scale, keeping the natural vibrato and drift. Select a section by dragging over empty space (or **SELECT ALL**, or select nothing to do every note), snap it, then fine-tune any note by hand with Alt+drag or the PITCH CENTER tool.
   - **Double-click** a note to split it, and **MERGE (M)** joins selected notes back together.
   - **RESET (Delete)** hands a note back to the auto-tune.
   - With nothing selected, the buttons act on every note.
   - **NOTE DETAIL** sets how finely the performance is split into notes. Higher values give every section that sits flat or sharp, and every new syllable, its own note. Your edits are kept when you change it.
   - **CORRECT PITCH** (Melodyne's macro): set CENTER (how far each note's centre moves onto its scale note) and DRIFT (how much slow wander is removed, vibrato kept), then press APPLY CORRECTION.
   - The pitch line runs continuously through every note and the transitions between them: white over the steady part of a note, orange where the pitch is moving (scoops, falls, transitions). Where you've edited a note, a faint grey line shows what was originally sung.
4. **EDITS ON/OFF** lets you A/B your manual edits against plain auto-tune. **NOTE TRANSITION** sets how quickly edited notes glide into their new pitch.

Edits are saved with your DAW project. Corrections are applied live during playback (no audio is rendered or stored), so you can keep changing the auto-tune settings afterwards. Because edits are tied to the song timeline, capture and edit with the plugin on the same track and at the same position you'll play back from.

Zoom and scroll: use the mouse wheel to scroll pitch, Shift+wheel to scroll time, Ctrl/Cmd+wheel to zoom time and Alt+wheel to zoom pitch. **FIT** shows everything, and **FOLLOW** keeps the playhead in view.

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

Every control is a normal plugin parameter, so it can be automated in your DAW.

The plugin reports its latency to your DAW, so your tracks stay in time.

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

The tests run with `cmake -S tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests`. An end-to-end plugin test builds with `-DPOLYTUNE_HOST_TEST=ON`.

GitHub Actions (`.github/workflows/build.yml`) builds Windows and macOS on every push. You can download the results from the run's Artifacts.

## License
The code uses JUCE 8, which is free under the JUCE Starter licence for personal and small commercial use, or under AGPLv3.
