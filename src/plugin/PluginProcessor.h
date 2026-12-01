#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <memory>
#include "TunerParams.h"
#include "notes/NoteHooks.h"
#include "notes/AudioStore.h"
#include "notes/AudioSidecar.h"
#include "notes/ImportJob.h"
#include "notes/StorePlayback.h"   // timeline features
#include "notes/Takes.h"           // timeline features
#include "notes/BeatLock.h"        // timeline features
#include "live/KeyDetector.h"
#include "VoiceCharacter.h"        // ==== CHARACTER (F4) ====
#include <deque>
// ---- Phase 3 multi-track (MIDI guide, chord track, LINK, match to lead, batch) ----
#include "notes/ChordTrack.h"
#include "notes/MidiGuide.h"
#include "link/InstanceRegistry.h"
namespace polytune::notes { class BatchJob; }
// ---- end Phase 3 multi-track ----
#include <mutex>
#include <thread>
#if JucePlugin_Enable_ARA
 #include "ara/PolyTuneARA.h"   // ARA 2 (B6)
#endif

namespace polytune { class MonoTuner; class PolyTuner; class HarmonyEngine; }

class PolyTuneProcessor : public juce::AudioProcessor,
                         #if JucePlugin_Enable_ARA
                          public juce::AudioProcessorARAExtension,   // ARA 2: playback renderer / editor view roles
                          public polytune::ara::Instance,
                         #endif
                          private juce::Timer,
                          public polytune::link::LinkTarget   // Phase 3: LINK (BATCH APPLY from other instances)
{
public:
    PolyTuneProcessor();
    ~PolyTuneProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "PolyTune"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState apvts;
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

    static juce::StringArray scaleNames();
    static juce::StringArray inputTypeNames();
    static constexpr float kHumanizeGraceMs = 80.0f; // onset grace at Humanize 100%
    // Pitch-class mask for the current key/scale (or the custom notes).
    std::array<bool, 12> currentMask() const;
    std::array<bool, 12> currentBypass() const;   // Auto-Tune "Bypass" notes (only for notes not in the scale)

    // GUI meter data, written by the audio thread.
    static constexpr int kMaxMeter = 8;
    std::atomic<int> meterCount { 0 };
    std::array<std::atomic<float>, kMaxMeter> meterDetected, meterTarget;
    std::array<std::atomic<bool>, 128> midiHeldForGui;

    // Manual note editor (Melodyne-style layer). The session must only be touched while
    // holding sessionMutex (message thread, plus state save/load from any thread).
    polytune::notes::NoteHooks noteHooks;
    std::mutex sessionMutex;
    std::atomic<double> playheadSeconds { 0.0 };

    // Captured input audio (channel 0) on the song timeline, recorded while CAPTURE is on, so
    // the note editor can play notes and sections by itself. Not saved with the project.
    polytune::notes::AudioStore audioStore;

    // In-plugin playback of the captured audio WITH the current edits and auto-tune applied
    // (Melodyne-style note audition and playhead). Only while the DAW transport is stopped.
    // Message thread: start/stop. previewPos is the timeline time being heard (-1 = idle).
    void startPreview (double from, double to, bool loop);
    void stopPreview();
    bool isPreviewing() const noexcept { return previewKind.load (std::memory_order_relaxed) != 0; }
    bool isPreviewLooping() const noexcept { return previewKind.load (std::memory_order_relaxed) == 1; }
    std::atomic<double> previewPos { -1.0 };
    std::atomic<bool> transportPlaying { false };

    // ---- Live features: MIDI learn, scenes, key detection / pitch heatmap, harmony meter -------
    // MIDI Learn (message thread): the next CC that arrives is mapped to the parameter (index into
    // getParameters()). Mappings live in the APVTS state child "LIVE_MIDI" (saved with the project).
    void startMidiLearn (int paramIndex);
    void cancelMidiLearn();
    void clearMidiLearn (int paramIndex);
    int  midiLearnTarget() const noexcept { return learnParam.load (std::memory_order_relaxed); }
    int  ccForParam (int paramIndex) const noexcept;          // -1 = not mapped
    // Scenes: 8 snapshots of every parameter (APVTS state child "LIVE_SCENES"). MIDI program
    // change N (0..7) recalls scene N + 1.
    static constexpr int kNumScenes = 8;
    void saveScene (int index);                               // 0..7
    void recallScene (int index);
    bool hasScene (int index) const;
    // Applies queued MIDI CC values, scene recalls and learned mappings on the message thread.
    // Called by the processor's timer (30 Hz); public so a host test can pump it.
    void handleAsyncControl();
    // Pitch heatmap / key detection: seconds the input spent on each pitch class since the last reset.
    std::array<std::atomic<float>, 12> pitchHist;
    void resetPitchHistogram() noexcept { pitchHistResetReq.store (true, std::memory_order_release); }
    polytune::KeyResult detectKey() const;
    void applyKey (const polytune::KeyResult&);               // message thread: sets Key and Scale
    float harmonyVoicePitch (int voice) const;                // GUI meter, NaN = silent
    int   inputNoiseClass() const noexcept { return noiseClassForGui.load (std::memory_order_relaxed); }
    static juce::StringArray harmonyIntervalNames();

    // ==== CHARACTER (F4): voice character for the lead and for the stack (harmonies + doubles) ====
    // Parameters chr* (lead) and stk* (stack), appended at the end of the layout. A changed preset
    // choice (chrPreset / stkPreset) sets its knobs on the message thread: the processor's timer calls
    // pollCharacterPresets(), public so a host test can pump it. Restored states and recalled scenes
    // keep their knob values (their preset choice counts as already applied).
    void pollCharacterPresets();
    static juce::StringArray characterPresetNames();
    polytune::CharacterSettings characterSettings (bool stack) const;
    // Test hook: true skips every CHARACTER code path (the host test proves the default output is
    // bit-identical with and without them).
    std::atomic<bool> characterBypassForTest { false };
    // ==== end of CHARACTER ====

    // ==== Note editor backend: AUTO CAPTURE, saved audio, IMPORT AUDIO, offline render / export ====
    // (implemented in the "Note editor backend" block of PluginProcessor.cpp)
    // AUTO CAPTURE is noteHooks.autoCapture (on by default, saved with the project).
    // Saved audio: the captured audio is written to <audioFolder>/<id>.flac (+ .json) when the host
    // saves the project, and loaded back in the background when the project is opened.
    juce::File audioFolder;                          // default: AudioSidecar::defaultFolder()
    juce::String savedAudioId() const;               // id written into the last saved state ("" = none)
    bool isAudioLoading() const noexcept { return audioLoadBusy.load(); }
    // Message thread: applies finished imports / loads / alignments. The plugin's timer calls it.
    void pollNoteEditorJobs();
    juce::String noteJobStatus() const;              // last import / load / align message for the GUI

    // IMPORT AUDIO: analyse a file offline (background thread) and place it at song time placeAt.
    // autoAlign: the first time the DAW plays over it, the live input is matched against the file
    // and the imported notes / audio are moved to where the clip really is.
    bool startImport (const juce::File& file, double placeAt, bool autoAlign, juce::String& error);
    bool isImporting() const noexcept { return importJob != nullptr; }
    float importProgress() const noexcept;
    void cancelImport();
    bool hasImport() const noexcept { return importT1 > importT0; }
    bool isAlignPending() const noexcept { return alignState.load() != 0; }
    // Moves the last import (notes, edits, waveform, audio) by delta seconds.
    bool nudgeImport (double deltaSec);
    double lastImportStart() const noexcept { return importT0; }

    // Offline render of the stored audio over [t0, t1] WITH the edits and the auto-tune (a private
    // engine with the same settings and note hooks as playback; mix and output gain applied).
    bool renderOffline (double t0, double t1, juce::AudioBuffer<float>& out, int& rate);
    bool exportWav (double t0, double t1, const juce::File& file);
    // Vocal to MIDI (all notes if ids is empty), tempo = the host's tempo.
    bool exportMidi (const juce::File& file, const std::vector<uint32_t>& ids, bool pitchBend);
    // One WAV per note, or per phrase (notes joined at gaps < gapSec). Returns the files written.
    juce::Array<juce::File> exportNotesAudio (const juce::File& folder, const std::vector<uint32_t>& ids, bool phrases, double gapSec = 0.3);
    juce::File exportFolder;                         // default: Documents/PolyTune Exports
    std::atomic<double> hostBpm { 120.0 };
    float snapToScale (float midi) const;            // nearest note of the key / scale

    // ==== Timeline features: D1 timing edits, D9 takes / comping, A5 tracking, A6 HQ render, =========
    // ==== B4 edits follow a moved clip, B5 lock to beats (implemented in src/plugin/TimelineFeatures.cpp)
    // D1 / D9: sections played from the stored audio instead of the live input (time-stretched for
    // timing edits, the chosen take for locked comp sections). Empty = the live input passes as before.
    polytune::notes::StorePlayback storePlayback;
    // Rebuilds the playback plan when timing edits, takes or the stored audio changed (message
    // thread; the timer calls it, throttled). force = now.
    void updateStorePlayback (bool force = false);
    int storePlanRegions() const;                    // for the GUI / tests
    // A5 TRACKING: parameter "tracking" (Off / Tuned / Dry) and "trackWhen" (Always / While DAW Records).
    // While active: no note edits, no from-store playback, low latency (Tuned) or none (Dry).
    bool trackingActive() const noexcept { return trackingNow.load (std::memory_order_relaxed) != 0; }
    // A6 RENDER HQ: offline renders and exports with the phase-vocoder engine at an 8192-sample window.
    std::atomic<bool> hqExport { false };
    bool renderOfflineHQ (double t0, double t1, juce::AudioBuffer<float>& out, int& rate) { return renderOfflineImpl (t0, t1, out, rate, true); }
    // B4 FOLLOW CLIP MOVES: when the DAW plays covered material whose stored audio does not match the
    // input but matches it at another offset (within kFollowSearchSec), the material moves there.
    std::atomic<bool> followClips { true };
    static constexpr double kFollowSearchSec = 30.0;
    // Undo / redo of material moves (clip follow, take choices): the editor's UNDO uses these once
    // its own note history is empty.
    bool canUndoMaterial();
    bool canRedoMaterial();
    bool undoMaterial();
    bool redoMaterial();
    juce::String materialUndoName();
    // Moves all material (notes, edits, audio, takes) whose start lies in [t0, t1] by delta seconds.
    void shiftMaterial (double t0, double t1, double delta, bool undoable, const juce::String& what);
    // B5 LOCK TO BEATS
    void setBeatLock (bool on);
    bool beatLock() const noexcept { return beatLockOn.load(); }
    juce::String beatMapString();                    // the locked tempo map (tests / state)
    // D9 TAKES. NEW TAKES mode: the CAPTURE button records a new take each pass instead of replacing.
    std::atomic<bool> newTakeMode { false };
    std::atomic<bool> takeArmed { false };           // CAPTURE pressed in NEW TAKES mode
    polytune::notes::TakeBank takeBank;              // guarded by sessionMutex
    // Choose take `takeId` for [t0, t1] (clamped to the take): its audio and notes go into the comp and
    // the section plays from the stored audio. One undo step.
    bool useTake (uint32_t takeId, double t0, double t1);
    bool isTakeBusy() const noexcept;                // a recorded take is still being analysed
    void pollTimelineFeatures();                     // message thread (the timer calls it)
    // ==== end of timeline features (public) =============================================================

    // =====================================================================================
    //  Phase 3 multi-track: MIDI guide (C5), chord track (C8), LINK (E2), multi-track view (C7),
    //  MATCH TO LEAD (C6), batch (F3). Implemented in PluginProcessorMulti.cpp.
    // =====================================================================================
    // midiGuide and chordTrack: message thread and state save/load, under multiMutex.
    // Lock order: sessionMutex may be held when taking multiMutex, never the other way round.
    mutable std::mutex multiMutex;
    polytune::notes::MidiGuide midiGuide;
    polytune::notes::ChordTrack chordTrack;
    std::atomic<bool> hostBpmKnown { false };       // the host reported a tempo (else MIDI guides use the file's)

    // ---- C5 MIDI guide file ----
    // Loads a .mid as the guide (placeAt = song time of the file's 0), then optionally snaps the
    // notes (ids, or all if empty) to it. message: what happened, for the GUI.
    bool importMidiGuide (const juce::File& file, double placeAt, bool snapNow, bool anyOctave,
                          const std::vector<uint32_t>& ids, juce::String& message);
    int snapToGuide (const std::vector<uint32_t>& ids, bool anyOctave);   // notes changed
    void clearMidiGuide();

    // ---- C8 chord track ----
    std::atomic<bool> chordRecord { false };        // CHORD REC: chords from the MIDI input while the DAW plays
    std::atomic<bool> chordSnap { false };          // SNAP TO SCALE uses the chord tones where there is a chord
    // Nearest chord tone of the chord over [t0, t1) (if chordSnap and there is one), else the scale note.
    float snapToChordOrScale (float midi, double t0, double t1) const;
    void chordTrackChanged();                       // after editing chordTrack (call without multiMutex held)
    int chordsFromGuide();                          // chord track from a polyphonic guide; returns chords made
    uint16_t chordTargetMaskAt (double t) const noexcept;   // what CHORD TARGETS uses at t (0 = no chord)

    // ---- E2 LINK ----
    void setLinkGroup (int group);                  // 0 = off, 1..8 = A..H
    int linkGroup() const noexcept { return linkGroup_.load(); }
    void setTrackName (const juce::String& name);   // used when the host gives no track name
    juce::String trackName() const;                 // what other instances show
    juce::String hostTrackName() const;
    std::atomic<bool> linkSpeed { false };          // LINK SPEED: also sync retune / humanize / flex / transition
    void updateTrackProperties (const TrackProperties& properties) override;
    uint64_t linkId() const noexcept;
    struct PeerInfo { uint64_t id = 0; juce::String name; juce::Colour colour; std::shared_ptr<const polytune::link::PeerSnapshot> snap; };
    std::vector<PeerInfo> linkedPeers() const;      // the other instances of this instance's group
    void pollLink();                                // timer: own snapshot + group sync (public for tests)
    void refreshSnapshot() override;                // rebuilds this instance's PeerSnapshot now

    // ---- C6 MATCH TO LEAD ----
    polytune::notes::MatchReport matchToLead (uint64_t leadId, const std::vector<uint32_t>& ids, const polytune::notes::MatchOptions& opt);

    // ---- F3 batch ----
    int applyBatchPreset (const polytune::link::BatchPreset& preset) override;   // this instance; notes changed
    int batchApplyToGroup (const polytune::link::BatchPreset& preset, int& instances);   // this + its LINK group
    bool startBatch (const juce::Array<juce::File>& files, const juce::File& outFolder, const polytune::link::BatchPreset& preset, juce::String& error);
    bool isBatchRunning() const noexcept { return batchJob != nullptr; }
    float batchProgress() const noexcept;
    void cancelBatch();
    juce::String batchStatus() const;
    struct BatchFileResult { juce::File in, out; bool ok = false; juce::String error; int notes = 0; };
    std::vector<BatchFileResult> lastBatchResults;
    std::array<bool, 12> maskForKeyScale (int key, int scale) const;   // Custom = the custom notes

    void pollMultiTrack();                          // the processor's timer (public so tests can pump it)

    // =====================================================================================
    //  ARA 2 (B6, src/plugin/ARAFeatures.cpp, src/ara/PolyTuneARA.*). When an ARA host (e.g. Ableton
    //  Live 13 in Arrangement View) binds this instance to its document, PolyTune renders the clips
    //  (playback regions) itself: each clip's audio is analysed once, its notes are edited in the Note
    //  Editor (the working session holds the shown clip's notes in the clip's SOURCE time) and every
    //  clip plays its source audio corrected with its own edits. Not bound (any non-ARA host, Live 12):
    //  nothing below is active and the plug-in works exactly as before.
    // =====================================================================================
    bool isARAActive() const noexcept;               // bound to an ARA document
    juce::String araStatus() const;                  // status line text ("" when not ARA)
    struct ARAView
    {
        bool valid = false;                          // a clip is shown
        juce::String name;                           // the clip (playback region) name
        double modStart = 0.0, modEnd = 0.0;         // what the clip plays, in source time (editor time)
        double playStart = 0.0;                      // where the clip starts on the song timeline
        uint64_t serial = 0;                         // changes when another clip is shown
    };
    ARAView araView() const;
    bool araRenderBusy() const;                      // a clip is still being read / analysed / rendered
    uint64_t araRendersDone() const;
    void pollARA();                                  // message thread (the timer calls it; public for tests)
   #if JucePlugin_Enable_ARA
    void araAnalysisSettings (polytune::notes::ImportJob::Settings& s) override;
    void araWillDestroy (const void* object) override;
    void araDocumentGone() override;
   #endif
    // ==== end ARA 2 ====

private:
    void multiInit();
    void multiShutdown();
    void multiSaveState (juce::ValueTree& state);
    void multiLoadState (juce::ValueTree& state);
    void multiMidiHeldChanged (int sampleOffset) noexcept;                                   // audio thread
    void multiAfterTimeline (polytune::TunerParams& p, bool playing, double blockTime, int numSamples) noexcept;   // audio thread
    void multiChordTargetsAt (polytune::TunerParams& p, double t, const std::array<bool, 12>& baseMask,
                              const std::array<bool, 12>& baseBypass) const noexcept;        // any render thread
    void drainChordEvents();
    juce::SharedResourcePointer<polytune::link::InstanceRegistry> registry;
    std::shared_ptr<polytune::link::LinkNode> linkNode;
    std::atomic<int> linkGroup_ { 0 };
    juce::String userTrackName;
    struct LinkLocal { int key = 0, scale = 1; std::array<bool, 12> custom {}; std::array<float, 4> speed {}; uint64_t chordsRev = 0; };
    LinkLocal readLinkLocal() const;
    void applyGroupState (const polytune::link::GroupState& gs, bool speedOnly);
    void publishGroupState (const LinkLocal& l);
    int syncedGroup = 0;
    uint64_t appliedVersion = 0;
    LinkLocal lastSynced;
    bool lastLinkSpeed = false;
    uint64_t snapshotRevision = ~uint64_t (0);
    int snapshotTicks = 0;
    polytune::notes::RcuStore<polytune::notes::ChordTable> chordTable;
    uint64_t chordTablePublished = ~uint64_t (0);
    struct ChordEv { int offset; uint64_t held[2]; };
    std::array<ChordEv, 32> chordEvBlock {};
    int chordEvCount = 0;
    std::array<polytune::notes::HeldEvent, 1024> chordFifo {};
    std::atomic<uint32_t> chordFifoW { 0 }, chordFifoR { 0 };
    bool chordRecActive = false;                    // audio thread
    double chordLastTime = 0.0;                     // audio thread
    polytune::notes::ChordRecorder chordRecorder;
    std::unique_ptr<polytune::notes::BatchJob> batchJob;
    juce::String batchStatusText;
public:
    // ==== end Phase 3 multi-track ====

private:
    // ---- note editor backend state ----
    void writeCapturedAudio (double blockTime, const float* data, int n) noexcept;   // audio thread
    void collectAlignInput (double blockTime, const float* data, int n) noexcept;    // audio thread
    void saveAudioIfChanged();
    void startAudioLoad (const juce::String& id);
    void shiftImportedMaterial (double delta);
    std::unique_ptr<polytune::notes::ImportJob> importJob;
    bool importAutoAlign = false;
    double importT0 = 0.0, importT1 = -1.0;
    std::vector<float> alignRef;                     // ~4 kHz copy of the last import
    double alignRefRate = 0.0;
    std::vector<float> alignBuf;                     // live input for auto-align (audio thread fills it)
    std::atomic<int> alignState { 0 };               // 0 off, 1 collecting, 2 ready to match, 3 matching
    int alignFill = 0, alignAttempts = 0;
    double alignStart = 0.0, alignNext = 0.0;
    std::thread alignThread;
    std::atomic<bool> alignDone { false };
    double alignDelta = 0.0; float alignQuality = 0.0f; bool alignOk = false;
    double alignLo = 0.0, alignHi = 0.0;             // song-time window the live input is taken from
    double alignLiveT0 = 0.0, alignExpect = 0.0;     // audio thread (while alignState == 1)
    std::mutex persistMutex;                         // saved-audio bookkeeping (getState may run on any thread)
    juce::String audioId;                            // file of the audio as last saved / loaded
    bool audioIdOwned = false, audioIdHandedOut = false;
    uint64_t audioSavedWrites = 0;
    bool audioReloadWanted = false;
    std::thread audioLoadThread;
    std::atomic<bool> audioLoadBusy { false }, audioLoadDone { false }, audioLoadCancel { false };
    std::unique_ptr<polytune::notes::AudioSidecar::Loaded> audioLoaded;
    juce::String audioLoadId;
    mutable std::mutex statusMutex;
    juce::String jobStatus;
    void setJobStatus (const juce::String& s) { std::lock_guard<std::mutex> l (statusMutex); jobStatus = s; }

    // ==== Timeline features (private; see TimelineFeatures.cpp) ==========================================
    bool renderOfflineImpl (double t0, double t1, juce::AudioBuffer<float>& out, int& rate, bool hq);
    void timelineInit();                             // constructor
    void timelinePrepare();                          // prepareToPlay
    void timelineShutdown();                         // destructor
    std::atomic<bool> planForce { true };
    bool autoCaptureSuspended = false;               // AUTO CAPTURE is off while a take is armed
    void keepUncoveredAsTakes (double a, double b);  // sessionMutex held
    // audio thread, called from processBlock
    void timelineBlockStart() noexcept;              // tracking state, beat observations (before updateLatency)
    void timelineInput (juce::AudioBuffer<float>& buffer, int numCh, int numSamples, bool playing, double blockTime) noexcept;
    std::atomic<int> trackingNow { 0 };              // 0 off, 1 tuned (low latency), 2 dry (no processing)
    int activeTrack = 0;                             // tracking state the engines / latency are set up for
    struct CaptureOnlyHooks : polytune::PitchHooks   // tracking: capture the new performance, apply no edits
    {
        polytune::notes::NoteHooks* owner = nullptr;
        void onDetected (double t, const float* m, const float* a, int n) override { owner->onDetected (t, m, a, n); }
    } trackCaptureHooks;
    polytune::PitchHooks trackNoHooks;               // tracking, channels > 0
    struct PlanFilterHooks : polytune::PitchHooks    // channel 0 while sections play from the store: the
    {                                                // edits apply, the capture skips the replaced audio
        polytune::notes::NoteHooks* owner = nullptr;
        const polytune::notes::StorePlayback* plan = nullptr;
        void onDetected (double t, const float* m, const float* a, int n) override { if (! plan->covers (t)) owner->onDetected (t, m, a, n); }
        bool overrideTarget (double t, float d, float& tg) const override { return owner->overrideTarget (t, d, tg); }
        bool noteExtras (double t, float d, float& f, float& g) const override { return owner->noteExtras (t, d, f, g); }
    } planFilterHooks;
    std::atomic<bool> followRestart { false };       // B4: drop the snippet being collected (material moved)
    // from-store playback plan bookkeeping (message thread)
    uint64_t planTimingRev = ~uint64_t (0), planTakesRev = ~uint64_t (0), planWrites = ~uint64_t (0);
    double planBuiltAt = 0.0;
    // B4: live input snippets compared with the stored audio
    std::vector<float> followBuf;                    // audio thread fills it while followState == 1
    int followFill = 0, followCooldown = 0;          // followCooldown: samples to play before collecting again (state 4)
    double followT0 = 0.0, followExpect = 0.0;
    std::atomic<int> followState { 1 };              // 1 collecting, 2 ready, 3 searching, 4 cooling down
    std::thread followThread;
    std::atomic<bool> followDone { false };
    polytune::notes::AlignResult followRes;
    double followSnipT0 = 0.0, followSnipLen = 0.0;
    void followCooldownFor (double seconds);
    void pollFollowClips();
    // material undo (clip moves, take choices)
    struct MaterialStep { juce::String name; std::function<void()> undo, redo; uint64_t rev = 0; };
    std::vector<MaterialStep> matUndo, matRedo;
    void pushMaterialStep (const juce::String& name, std::function<void()> undo, std::function<void()> redo);
    // B5
    std::atomic<bool> beatLockOn { false };
    polytune::notes::SpscRing<polytune::notes::BeatObs> beatRing { 4096 };
    polytune::notes::TempoLearner lockLearner;       // sec -> ppq the material is placed with (sessionMutex)
    polytune::notes::TempoLearner passLearner;       // what the DAW reports now (message thread)
    double beatSeenLo = 0.0, beatSeenHi = -1.0;      // seconds observed under the lock (sessionMutex)
    int beatMismatchRun = 0;
    int beatQuietTicks = 0;                          // B4 waits while a tempo change is being handled
    void pollBeatLock();
    void applyTimeWarp (const polytune::notes::PiecewiseMap& w);
    // D9: take recording into two alternating buffers (audio thread writes, message thread collects)
    std::array<std::unique_ptr<polytune::notes::AudioStore>, 2> takeRec;
    std::array<std::atomic<int>, 2> takeRecState;    // 0 free, 1 recording, 2 finished
    std::array<std::atomic<double>, 2> takeRecLo, takeRecHi;
    std::atomic<int> takeRecIdx { 0 };
    double takeRecExpect = 0.0;
    struct PendingTake { double t0 = 0.0; std::vector<float> audio; };
    std::deque<PendingTake> pendingTakes;
    std::unique_ptr<polytune::notes::ImportJob> takeJob;
    void pollTakes();
    bool applyTakeSection (uint32_t takeId, double a, double b, bool locked);   // sessionMutex held, no undo
    uint64_t audioSavedTakesRev = 0;
    std::vector<polytune::notes::AudioSidecar::TakeAudio> takeAudioForSave();
    void applyLoadedTakes (const polytune::notes::AudioSidecar::Loaded& l);
    void saveTimelineState (juce::ValueTree& state);
    void loadTimelineState (juce::ValueTree& state);
    // ==== end of timeline features (private) =============================================================

private:
    // ---- ARA 2 (private) ----
    void processBlockARA (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi);
   #if JucePlugin_Enable_ARA
    void didBindToARA() noexcept override;
    void araShowRegion (juce::ARAPlaybackRegion* region);
    void araLoadWorking();                           // shown modification -> working session (sessionMutex NOT held)
    void araLoadStoreAudio (bool force);             // shown source audio -> audioStore (Note Editor playback)
    void araFlushWorking (bool force);               // working session -> shown modification
    void araUpdateRenders();
    polytune::ara::DocumentController* araDC = nullptr;
    std::unique_ptr<polytune::ara::RenderEngine> araEngine;
    juce::ARAPlaybackRegion* araRegion = nullptr;        // the clip shown in the Note Editor
    polytune::ara::AudioModification* araMod = nullptr;  // its modification (in the working session)
    uint64_t araLoadedEditRev = 0, araWorkingRev = 0;
    const void* araStoreSource = nullptr;
    uint64_t araStoreAudioRev = ~uint64_t (0);
    int araStoreRate = 0;
    double araLastFlush = 0.0;
    uint64_t araSettingsHash = 0, araPendingHash = 0;
    double araHashChangedAt = 0.0;
    std::vector<const juce::ARAAudioModification*> araRendered;
   #endif
    std::atomic<double> araSongTime { 0.0 };         // audio thread -> message thread
    std::atomic<bool> araPrepared { false };
    std::atomic<uint64_t> araViewSerial { 0 };
    juce::String araStatusText;                      // statusMutex
    // ---- end ARA 2 ----

    void timerCallback() override;
    void buildParams (polytune::TunerParams& p);
    void updateLatency (int mode);

    std::array<std::unique_ptr<polytune::MonoTuner>, 2> mono;
    // poly[quality][channel]: both qualities stay prepared so switching never allocates.
    std::array<std::array<std::unique_ptr<polytune::PolyTuner>, 2>, 2> poly;
    polytune::TunerEngine* engineFor (int mode, int quality, int ch);
    int latencyFor (int mode, int quality) const;
    std::array<bool, 128> midiHeld {};

    // Preview player state (audio thread owns the non-atomic members).
    std::atomic<int> previewKind { 0 };          // 0 off, 1 loop (audition), 2 play to end
    std::atomic<double> previewFrom { 0.0 }, previewTo { 0.0 };
    std::atomic<uint32_t> previewSeq { 0 };
    static constexpr double kPreviewPreRoll = 0.03;   // seconds of audio fed before the note starts
    uint32_t previewSeen = 0;
    double previewRead = 0.0;
    int previewFadeIn = 0;
    std::unique_ptr<polytune::MonoTuner> previewMono;
    std::array<std::unique_ptr<polytune::PolyTuner>, 2> previewPoly;
    polytune::TunerEngine* previewEngineFor (int mode, int quality);
    void renderPreview (int mode, const polytune::TunerParams& params, int numSamples);
    juce::AudioBuffer<float> previewBuf;
    bool previewActiveThisBlock = false;

    // ---- Live features (audio thread state) ----
    std::array<std::unique_ptr<polytune::MonoTuner>, 2> monoLive;     // ultra-low-latency mono engines
    std::unique_ptr<polytune::HarmonyEngine> harmony;
    juce::AudioBuffer<float> harmonyBus;                               // L, R
    std::vector<float> harmonyIn;
    bool harmonyRunning = false;
    std::array<std::atomic<int>, 128> ccMap;                           // CC -> parameter index, -1 = none
    std::atomic<int> learnParam { -1 };
    std::atomic<bool> ccMapDirty { false };
    struct CCEvent { int param; float value; };
    std::array<CCEvent, 512> ccFifo {};
    std::atomic<uint32_t> ccFifoWrite { 0 }, ccFifoRead { 0 };
    std::atomic<int> pendingScene { -1 };
    std::atomic<bool> pitchHistResetReq { false };
    std::atomic<int> noiseClassForGui { 0 };
    juce::ValueTree midiMapTreeSeen;
    void handleLiveMidi (const juce::MidiMessage&);                     // audio thread
    void loadMidiMapFromState();
    void storeMidiMapToState();
    void processHarmony (const juce::AudioBuffer<float>& input, int numSamples, int mode);
    int  activeLive = -1;
    juce::SmoothedValue<float> leadGainSm, harmMixSm;

    // ==== CHARACTER (F4) (audio thread state; prepared in prepareToPlay) ====
    polytune::VoiceCharacter leadCharacter, stackCharacter, previewCharacter;
    bool applyLeadCharacter (juce::AudioBuffer<float>& buffer, int numCh, int numSamples, int mode, const polytune::TunerParams& params);
    std::atomic<int> chrPresetApplied { 0 }, stkPresetApplied { 0 };
    void syncCharacterPresets();
    // ==== end of CHARACTER ====

    juce::AudioBuffer<float> dryBuffer;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::None> dryDelay { 1 << 16 };
    juce::SmoothedValue<float> wetGain, outGain;

    static constexpr float kGuardCeiling = 0.966f; // -0.3 dBFS
    float guardGain = 1.0f, guardRelease = 0.0002f;
    bool wasPlaying = false;
    int activeMode = -1;
    int activeQuality = -1;
    double currentRate = 48000.0;
    int currentBlock = 512;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PolyTuneProcessor)
};
