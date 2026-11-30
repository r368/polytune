# PolyTune

A free, real-time auto-tune plugin (VST3 for Windows and macOS, AU and Standalone on macOS) that corrects **single notes and whole chords**, at **any pitch range**.

## Modes

- **Mono (Classic):** a low-latency, one-note-at-a-time tuner for lead vocals. Set Retune to 0 ms for the hard "robot" effect, or raise it for natural correction.
- **Poly (Chords):** finds up to 8 notes at once (stacked vocals, choirs, guitar, piano, synth pads) and snaps each one to the key on its own. It keeps each note's harmonics together, so the timbre stays natural. Use *High Quality* for mixing and *Low Latency* for tracking.

## Note Editor (Melodyne-style manual override)

Click **NOTE EDITOR** at the top right.

1. Press **CAPTURE** and play your track (or a section of it) in the DAW. PolyTune listens and draws every note as a blob, chords included: each voice gets its own colour. Recording a section again replaces just that section.
2. Edit the notes. The auto-tune keeps running on everything you **don't** touch, and the notes you edit override it:
   - **Drag a note up or down** to move it. It snaps to the scale (SNAP TO SCALE), or hold **Alt** for fine, unsnapped moves. You can move a note out of the key on purpose.
   - **Up/Down arrows** move a semitone; **Shift+Up/Down** move an octave.
   - **FLATTEN** removes drift and vibrato: 0% keeps the natural movement, 100% makes the note dead straight.
   - **BYPASS (B)** leaves a note exactly as sung, with no auto-tune at all.
   - **SNAP NOTES (S)** puts each note's centre on the nearest scale note while keeping the natural vibrato.
   - **Double-click** a note to split it, and **MERGE (M)** joins selected notes back together.
   - **RESET (Delete)** hands a note back to the auto-tune.
   - With nothing selected, the buttons act on every note.
3. **EDITS ON/OFF** lets you A/B your manual edits against plain auto-tune. **NOTE TRANSITION** sets how quickly edited notes glide into their new pitch.

Edits are saved with your DAW project. Corrections are applied live during playback (no audio is rendered or stored), so you can keep changing the auto-tune settings afterwards. Because edits are tied to the song timeline, capture and edit with the plugin on the same track and at the same position you'll play back from.

Zoom and scroll: use the mouse wheel to scroll pitch, Shift+wheel to scroll time, Ctrl/Cmd+wheel to zoom time and Alt+wheel to zoom pitch. **FIT** shows everything, and **FOLLOW** keeps the playhead in view.

## Controls

| Control | What it does |
|---|---|
| Key / Scale | 13 scales plus Custom. Click notes in the note strip to make your own scale. |
| Retune | How fast notes snap to pitch (0 ms is instant). |
| Amount | How far notes are corrected (0 to 100%). |
| Humanize | Notes already within this many cents of the target are left alone. |
| Transpose | Shifts the pitch after correction (±24 semitones). |
| Keep Formants / Formant | Keeps the singer's character when shifting, or moves the formants on purpose. |
| Lowest / Highest | Detection range, 20 Hz to 4 kHz, so it covers deep bass up to whistle register. |
| Sensitivity | How easily quiet or breathy notes get tracked. |
| Voices | Poly mode: the maximum number of simultaneous notes. |
| MIDI Targets | Play MIDI notes into the plugin and it tunes to exactly those notes (with Any Octave on, to those note names in any octave). |
| A4 Ref | Tuning reference from 415 to 466 Hz. |
| Mix / Output | Dry/wet blend and output level. |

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
