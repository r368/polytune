#pragma once
// =====================================================================================
//  PolyTune as an ARA 2 plug-in (Audio Random Access, e.g. Ableton Live 13 Arrangement View,
//  Studio One, Logic, Cubase, Reaper). Only built when JucePlugin_Enable_ARA (CMake POLYTUNE_ARA).
//
//  The host hands PolyTune the audio of each clip, so no capture is needed:
//   * AudioSource (one per audio file / recording): its samples are read once on a background
//     thread through juce::ARAAudioSourceReader and analysed with the IMPORT AUDIO pipeline
//     (notes::ImportJob, same detection as the live capture) into a NoteSession in SOURCE time
//     (0 = the first sample of the audio source). The analysis is stored in the ARA archive, so a
//     reopened project is not analysed again.
//   * AudioModification (the host's "edit set" of a source; a duplicated clip may get its own):
//     the NoteSession with the user's edits (a copy of the analysis plus edits). Clones copy it.
//   * PlaybackRegion (a clip on the timeline): plays [startInModificationTime, +duration) of its
//     modification at startInPlaybackTime. Edits live in source time, so they follow the clip
//     wherever it is moved, trimmed or copied.
//   * PlaybackRenderer: each PolyTune instance renders every modification of its regions OFFLINE
//     (background thread) through the plug-in's offline correction path (notes/OfflineRender.h:
//     the same engines, settings, note edits, timing edits and RENDER HQ as RENDER / exports), and
//     its processBlock copies the rendered audio at each region's position (lock-free,
//     allocation-free). Edits and parameter changes re-render in the background; until a render is
//     ready the previous one (or the dry audio) plays.
//   * EditorView: remembers the playback regions selected in the host; the Note Editor shows the
//     selected region (or the region under the playhead).
//  Threads: ARA model calls and everything marked "message thread" run on the document
//  controller thread (JUCE's message thread). The model graph is only changed between
//  willBeginEditing / didEndEditing; renderers skip a block while the host edits (enterRender).
// =====================================================================================
#include <juce_audio_processors/juce_audio_processors.h>

#if JucePlugin_Enable_ARA

#include "../notes/NoteSession.h"
#include "../notes/ImportJob.h"
#include "../notes/OfflineRender.h"
#include "../notes/TimeMap.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace polytune::ara {

class DocumentController;
class AudioModification;

// ---- audio blocks shared with the renderers (immutable once published) -----------------------
struct SourceAudio
{
    double rate = 0.0;
    int numChannels = 0;                        // channels of the source
    std::vector<std::vector<float>> channels;   // up to 2 (more are only used through `mono`)
    std::vector<float> mono;                    // average of all channels (analysis, Note Editor playback)
    int64_t length() const noexcept { return (int64_t) mono.size(); }
};

struct RenderedAudio
{
    double rate = 0.0;
    uint64_t key = 0;
    std::vector<std::vector<float>> channels;   // 1 or 2
    int64_t length() const noexcept { return channels.empty() ? 0 : (int64_t) channels[0].size(); }
};

// ---- a PolyTune plug-in instance bound to a document (implemented by PolyTuneProcessor) ----------
struct Instance
{
    virtual ~Instance() = default;
    // detection settings for an analysis (mode, quality, range, tracking, voices, A4)
    virtual void araAnalysisSettings (polytune::notes::ImportJob::Settings& s) = 0;
    // a region / modification / source is about to be destroyed: drop every pointer to it
    virtual void araWillDestroy (const void* object) = 0;
    virtual void araDocumentGone() = 0;
};

// ---- model objects ------------------------------------------------------------------------------
class SourceJob;

class AudioSource : public juce::ARAAudioSource
{
public:
    AudioSource (juce::ARADocument* document, ARA::ARAAudioSourceHostRef hostRef);
    ~AudioSource() override;

    // message thread
    std::shared_ptr<const SourceAudio> audio;   // the samples, once read
    uint64_t audioRevision = 0;                 // bumps when `audio` changes
    bool analysed = false;                      // `analysis` holds a result (analysed or restored)
    polytune::notes::NoteSession analysis;      // the pristine analysis (source time)
    uint64_t analysisRevision = 0;
    bool failed = false;                        // reading / analysing failed (retried when the host
    juce::String error;                         // enables sample access again or changes the content)
    std::unique_ptr<SourceJob> job;
    float progress() const;                     // of the running job, 0..1
    bool busy() const noexcept { return job != nullptr; }
};

class AudioModification : public juce::ARAAudioModification
{
public:
    AudioModification (juce::ARAAudioSource* source, ARA::ARAAudioModificationHostRef hostRef,
                       const juce::ARAAudioModification* optionalModificationToClone);
    AudioSource* source() const noexcept { return getAudioSource<AudioSource>(); }

    // message thread
    bool hasSession = false;                    // false until the analysis (or a restore) is there
    polytune::notes::NoteSession session;       // notes + edits (source time)
    uint64_t editRevision = 1;                  // bumps whenever `session` changes
};

// ---- reading + analysing an audio source on a background thread ------------------------------------
class SourceJob : public juce::Thread
{
public:
    // Message thread: creates the reader (it listens to the source).
    SourceJob (AudioSource& source, std::shared_ptr<const SourceAudio> haveAudio, bool analyse,
               polytune::notes::ImportJob::Settings analysisSettings);
    ~SourceJob() override;   // message thread (stops the thread, destroys the reader)

    void run() override;
    void cancel();
    bool isDone() const noexcept { return done.load(); }
    float progress() const noexcept;

    // results (after isDone())
    bool ok = false;
    juce::String error;
    std::shared_ptr<const SourceAudio> audio;
    bool analysed = false;
    std::unique_ptr<polytune::notes::ImportJob> analysisJob;   // its result() holds frames / bins (worker creates it)
    const bool analyse;

private:
    std::unique_ptr<juce::ARAAudioSourceReader> reader;
    std::shared_ptr<const SourceAudio> have;
    polytune::notes::ImportJob::Settings analysisSettings;
    std::atomic<bool> done { false };
    std::atomic<float> readProgress { 0.0f };
    std::atomic<polytune::notes::ImportJob*> runningAnalysis { nullptr };
};

// ---- offline renders of modifications for one plug-in instance, and their realtime read-out ---------
struct RenderJob
{
    const juce::ARAAudioModification* mod = nullptr;
    uint64_t key = 0;
    std::shared_ptr<const SourceAudio> source;
    std::unique_ptr<polytune::notes::OverrideTable> table;    // the modification's note edits
    polytune::notes::PiecewiseMap timing;                      // TIME tool (out -> source time)
    std::vector<std::pair<double, double>> warped;            // out-time ranges the timing changes
    polytune::notes::OfflineRenderSettings settings;
    bool editsOn = true;                                       // EDITS ON/OFF
    double rate = 0.0;                                         // output (renderer) sample rate
};

class RenderEngine
{
public:
    static constexpr int kSlots = 128;          // modifications one instance can hold renders of
    RenderEngine();
    ~RenderEngine();

    // ---- message thread ----------------------------------------------------------------------
    void setOutputRate (double rate) noexcept { rate_.store (rate); }
    double outputRate() const noexcept { return rate_.load(); }
    // The render of `mod` should be `key`. Queues makeJob() unless that render is done or queued.
    // `dry` plays until a render exists. Returns false when no slot is free.
    bool want (const juce::ARAAudioModification* mod, uint64_t key, std::shared_ptr<const SourceAudio> dry,
               const std::function<RenderJob()>& makeJob);
    void forget (const juce::ARAAudioModification* mod);
    void forgetAll();
    void setLoading (bool any) noexcept { loading_.store (any); }   // a source of this instance is still being read
    bool hasRender (const juce::ARAAudioModification* mod, uint64_t key) const;
    bool isBusy() const;                         // a render is queued or running
    uint64_t rendersDone() const noexcept { return rendersDone_.load(); }
    // completed renders since the last call (message thread: notify the host that samples changed)
    std::vector<const juce::ARAAudioModification*> takeFinished();
    void collect();                              // frees retired renders nobody reads any more

    // ---- audio thread ------------------------------------------------------------------------------
    // Replaces `out` with the regions' audio for the block at song sample `songSample` (the output
    // rate). waitForRenders (non-realtime, e.g. an export): waits (bounded) for renders in progress.
    void render (const std::vector<juce::ARAPlaybackRegion*>& regions, juce::AudioBuffer<float>& out,
                 int64_t songSample, bool waitForRenders) noexcept;

private:
    struct Slot
    {
        std::atomic<const juce::ARAAudioModification*> mod { nullptr };
        std::atomic<const RenderedAudio*> audio { nullptr };
        std::atomic<const SourceAudio*> dry { nullptr };
        std::atomic<uint64_t> wanted { 0 }, have { 0 };
    };
    Slot* findSlot (const juce::ARAAudioModification* mod) const noexcept;
    void workerLoop();
    void runJob (RenderJob& job);
    void publish (const juce::ARAAudioModification* mod, uint64_t key, std::shared_ptr<const RenderedAudio> audio);

    mutable std::array<Slot, kSlots> slots_;
    std::array<std::shared_ptr<const RenderedAudio>, kSlots> ownedAudio_;   // guarded by mutex_
    std::array<std::shared_ptr<const SourceAudio>, kSlots> ownedDry_;
    std::vector<std::shared_ptr<const void>> retired_;
    std::vector<const juce::ARAAudioModification*> finished_;
    mutable std::mutex mutex_;
    mutable std::atomic<int> readers_ { 0 };
    std::atomic<double> rate_ { 0.0 };
    std::atomic<bool> loading_ { false };
    std::atomic<uint64_t> rendersDone_ { 0 };
    // worker
    std::mutex qm_;
    std::condition_variable qcv_;
    std::deque<RenderJob> queue_;
    bool quit_ = false;
    std::atomic<bool> running_ { false };
    std::thread worker_;
};

// ---- instance roles ----------------------------------------------------------------------------------
class PlaybackRenderer : public juce::ARAPlaybackRenderer
{
public:
    using juce::ARAPlaybackRenderer::ARAPlaybackRenderer;
    void prepareToPlay (double sampleRate, int maximumSamplesPerBlock, int numChannels,
                        juce::AudioProcessor::ProcessingPrecision, AlwaysNonRealtime) override;
    void releaseResources() override;
    bool processBlock (juce::AudioBuffer<float>& buffer, juce::AudioProcessor::Realtime realtime,
                       const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept override;
    using juce::ARAPlaybackRenderer::processBlock;

    std::atomic<RenderEngine*> engine { nullptr };   // set by the plug-in instance that owns this role
private:
    double rate = 0.0;
};

class EditorView : public juce::ARAEditorView
{
public:
    using juce::ARAEditorView::ARAEditorView;
    void doNotifySelection (const ARA::PlugIn::ViewSelection* selection) noexcept override;
    // message thread
    std::vector<juce::ARAPlaybackRegion*> selectedRegions;   // what the host selected (effective regions)
    uint64_t selectionCount = 0;                              // bumps on every new selection
    void forget (const void* object);
};

// ---- the document controller ------------------------------------------------------------------------
class DocumentController : public juce::ARADocumentControllerSpecialisation, private juce::Timer
{
public:
    DocumentController (const ARA::PlugIn::PlugInEntry* entry, const ARA::ARADocumentControllerHostInstance* instance);
    ~DocumentController() override;

    static DocumentController* of (ARA::PlugIn::DocumentController* dc) noexcept
    {
        return dc != nullptr ? getSpecialisedDocumentController<DocumentController> (dc) : nullptr;
    }

    // audio thread: true while the model graph may be read (the host is not editing it)
    bool enterRender() noexcept;
    void exitRender() noexcept;

    // message thread
    void addInstance (Instance* i);
    void removeInstance (Instance* i);
    // A plug-in instance's Note Editor changed a modification's session (copied in already).
    void modificationEdited (AudioModification& mod);
    // Starts / finishes source jobs (the timer calls it; public for tests).
    void pollJobs();
    juce::String sourceStatus (const AudioSource* s) const;

    // diagnostics / tests
    std::atomic<int> analysesStarted { 0 }, analysesFinished { 0 }, readsFinished { 0 };

protected:
    void willBeginEditing (juce::ARADocument*) override;
    void didEndEditing (juce::ARADocument*) override;

    juce::ARAAudioSource* doCreateAudioSource (juce::ARADocument* document, ARA::ARAAudioSourceHostRef hostRef) noexcept override;
    juce::ARAAudioModification* doCreateAudioModification (juce::ARAAudioSource* source, ARA::ARAAudioModificationHostRef hostRef,
                                                           const juce::ARAAudioModification* optionalModificationToClone) noexcept override;
    juce::ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override;
    juce::ARAEditorView* doCreateEditorView() noexcept override;

    bool doRestoreObjectsFromStream (juce::ARAInputStream& input, const juce::ARARestoreObjectsFilter* filter) noexcept override;
    bool doStoreObjectsToStream (juce::ARAOutputStream& output, const juce::ARAStoreObjectsFilter* filter) noexcept override;

    // kARAContentTypeNotes: the analysis (source), the edited notes (modification, region)
    bool doIsAudioSourceContentAvailable (const ARA::PlugIn::AudioSource*, ARA::ARAContentType) noexcept override;
    ARA::ARAContentGrade doGetAudioSourceContentGrade (const ARA::PlugIn::AudioSource*, ARA::ARAContentType) noexcept override;
    ARA::PlugIn::ContentReader* doCreateAudioSourceContentReader (ARA::PlugIn::AudioSource*, ARA::ARAContentType,
                                                                  const ARA::ARAContentTimeRange*) noexcept override;
    bool doIsAudioModificationContentAvailable (const ARA::PlugIn::AudioModification*, ARA::ARAContentType) noexcept override;
    ARA::ARAContentGrade doGetAudioModificationContentGrade (const ARA::PlugIn::AudioModification*, ARA::ARAContentType) noexcept override;
    ARA::PlugIn::ContentReader* doCreateAudioModificationContentReader (ARA::PlugIn::AudioModification*, ARA::ARAContentType,
                                                                        const ARA::ARAContentTimeRange*) noexcept override;
    bool doIsPlaybackRegionContentAvailable (const ARA::PlugIn::PlaybackRegion*, ARA::ARAContentType) noexcept override;
    ARA::ARAContentGrade doGetPlaybackRegionContentGrade (const ARA::PlugIn::PlaybackRegion*, ARA::ARAContentType) noexcept override;
    ARA::PlugIn::ContentReader* doCreatePlaybackRegionContentReader (ARA::PlugIn::PlaybackRegion*, ARA::ARAContentType,
                                                                     const ARA::ARAContentTimeRange*) noexcept override;
    bool doIsAudioSourceContentAnalysisIncomplete (const ARA::PlugIn::AudioSource*, ARA::ARAContentType) noexcept override;
    void doRequestAudioSourceContentAnalysis (ARA::PlugIn::AudioSource*, std::vector<ARA::ARAContentType> const&) noexcept override;

    // model listeners
    void willUpdateAudioSourceProperties (juce::ARAAudioSource*, juce::ARAAudioSource::PropertiesPtr) override;
    void doUpdateAudioSourceContent (juce::ARAAudioSource*, juce::ARAContentUpdateScopes) override;
    void didEnableAudioSourceSamplesAccess (juce::ARAAudioSource*, bool enable) override;
    void willDestroyAudioSource (juce::ARAAudioSource*) override;
    void willDestroyAudioModification (juce::ARAAudioModification*) override;
    void willDestroyPlaybackRegion (juce::ARAPlaybackRegion*) override;

private:
    void timerCallback() override { pollJobs(); }
    void startJob (AudioSource& s);
    void finishJob (AudioSource& s);
    void invalidateSource (AudioSource& s);
    void notifyDestroy (const void* object);

    std::vector<Instance*> instances;
    std::atomic<int> editing { 0 }, rendering { 0 };
    bool inEdit = false;
};

// Notes of a session as ARA content (sorted by start), time = session time + offset, clipped to
// [from, to) (session time).
std::vector<ARA::ARAContentNote> notesForARA (const polytune::notes::NoteSession& s, bool edited,
                                              double offset, double from, double to);

} // namespace polytune::ara

#endif // JucePlugin_Enable_ARA
