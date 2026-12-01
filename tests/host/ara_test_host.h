// Shared by the ARA host tests: a minimal in-memory ARA host (audio access, archiving, model update
// counters), the synthetic sung source, pitch measurement and PolyTune's ARA archive format.
#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include "../../src/notes/NoteSession.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <thread>

namespace pn = polytune::notes;
using CheckFn = std::function<void (bool, const juce::String&)>;

static constexpr double kFs = 44100.0;
static constexpr int kBlock = 512;
static const double kTwoPi = 6.283185307179586476925;
static const char* const kArchiveID = "com.rondell.polytune.aradocumentarchive.1";

// ---- the sung source: three vowel notes ("ah", 12 harmonics shaped by 3 formants, light vibrato) ----
struct SungNote { double a, b, midi; };

inline std::vector<float> makeVowelSource (const std::vector<SungNote>& notes, double seconds)
{
    std::vector<float> x ((size_t) (seconds * kFs), 0.0f);
    const auto formant = [] (double f)
    {
        const auto peak = [f] (double fc, double bw, double g) { const double d = (f - fc) / bw; return g / (1.0 + d * d); };
        return peak (700.0, 130.0, 1.0) + peak (1220.0, 150.0, 0.5) + peak (2600.0, 250.0, 0.25) + 0.02;
    };
    for (const auto& n : notes)
    {
        double ph = 0.0;
        const double f0 = 440.0 * std::pow (2.0, (n.midi - 69.0) / 12.0);
        for (size_t i = (size_t) (n.a * kFs); i < (size_t) (n.b * kFs) && i < x.size(); ++i)
        {
            const double t = (double) i / kFs - n.a, len = n.b - n.a;
            const double env = std::min (1.0, std::min (t, len - t) / 0.03);
            const double f = f0 * std::pow (2.0, 0.15 / 12.0 * std::sin (kTwoPi * 5.2 * t));   // +-15 cent vibrato
            ph += kTwoPi * f / kFs;
            double v = 0.0;
            for (int k = 1; k <= 12; ++k) v += formant (k * f0) * std::sin (k * ph) / std::sqrt ((double) k);
            x[i] = (float) (0.12 * env * v);
        }
    }
    return x;
}

// ---- analysis of the rendered output --------------------------------------------------------------
// Fundamental (MIDI) of x[i0, i1) by normalised autocorrelation (first peak within 85 % of the best).
inline double midiOf (const std::vector<float>& x, double t0, double t1)
{
    const int i0 = (int) (t0 * kFs), i1 = std::min ((int) x.size(), (int) (t1 * kFs));
    if (i1 - i0 < 4096) return std::nan ("");
    const int minLag = (int) (kFs / 1000.0), maxLag = (int) (kFs / 70.0);
    const int n = i1 - i0 - maxLag;
    std::vector<double> r ((size_t) maxLag + 2, 0.0);
    double e0 = 0.0;
    for (int i = 0; i < n; ++i) e0 += (double) x[(size_t) (i0 + i)] * x[(size_t) (i0 + i)];
    if (e0 < 1.0e-6) return std::nan ("");
    double best = 0.0;
    for (int lag = minLag; lag <= maxLag + 1; ++lag)
    {
        double s = 0.0, e1 = 0.0;
        for (int i = 0; i < n; ++i) { const double b = x[(size_t) (i0 + i + lag)]; s += (double) x[(size_t) (i0 + i)] * b; e1 += b * b; }
        r[(size_t) lag] = s / std::sqrt (e0 * e1 + 1.0e-12);
        best = std::max (best, r[(size_t) lag]);
    }
    for (int lag = minLag + 1; lag <= maxLag; ++lag)
    {
        if (r[(size_t) lag] >= 0.85 * best && r[(size_t) lag] >= r[(size_t) lag - 1] && r[(size_t) lag] >= r[(size_t) lag + 1])
        {
            const double a = r[(size_t) lag - 1], b = r[(size_t) lag], c = r[(size_t) lag + 1];
            const double den = a - 2.0 * b + c;
            const double d = std::abs (den) > 1.0e-12 ? 0.5 * (a - c) / den : 0.0;
            return 69.0 + 12.0 * std::log2 (kFs / (lag + d) / 440.0);
        }
    }
    return std::nan ("");
}

inline double rmsOf (const std::vector<float>& x, double t0, double t1)
{
    const int i0 = std::max (0, (int) (t0 * kFs)), i1 = std::min ((int) x.size(), (int) (t1 * kFs));
    double s = 0.0;
    for (int i = i0; i < i1; ++i) s += (double) x[(size_t) i] * x[(size_t) i];
    return i1 > i0 ? std::sqrt (s / (i1 - i0)) : 0.0;
}

// ---- the host side of the ARA model --------------------------------------------------------------
struct HostAudioSource
{
    std::vector<float> samples;
    std::unique_ptr<juce::ARAHostModel::AudioSource> ara;
};

class AudioAccess final : public ARA::Host::AudioAccessControllerInterface
{
public:
    struct Reader { HostAudioSource* src; bool use64; };
    ARA::ARAAudioReaderHostRef createAudioReaderForSource (ARA::ARAAudioSourceHostRef ref, bool use64) noexcept override
    {
        auto r = std::make_unique<Reader> (Reader { juce::ARAHostModel::ConversionFunctions<HostAudioSource*, ARA::ARAAudioSourceHostRef>::fromHostRef (ref), use64 });
        auto* p = r.get();
        readers[p] = std::move (r);
        return juce::ARAHostModel::ConversionFunctions<Reader*, ARA::ARAAudioReaderHostRef>::toHostRef (p);
    }
    bool readAudioSamples (ARA::ARAAudioReaderHostRef ref, ARA::ARASamplePosition pos, ARA::ARASampleCount count, void* const* buffers) noexcept override
    {
        auto* r = juce::ARAHostModel::ConversionFunctions<Reader*, ARA::ARAAudioReaderHostRef>::fromHostRef (ref);
        const auto& s = r->src->samples;
        for (ARA::ARASampleCount i = 0; i < count; ++i)
        {
            const ARA::ARASamplePosition k = pos + i;
            const float v = (k >= 0 && k < (ARA::ARASamplePosition) s.size()) ? s[(size_t) k] : 0.0f;
            if (r->use64) static_cast<double*> (buffers[0])[i] = v;
            else static_cast<float*> (buffers[0])[i] = v;
        }
        ++reads;
        return true;
    }
    void destroyAudioReader (ARA::ARAAudioReaderHostRef ref) noexcept override
    {
        readers.erase (juce::ARAHostModel::ConversionFunctions<Reader*, ARA::ARAAudioReaderHostRef>::fromHostRef (ref));
    }
    std::map<Reader*, std::unique_ptr<Reader>> readers;
    std::atomic<int> reads { 0 };
};

class Archiving final : public ARA::Host::ArchivingControllerInterface
{
public:
    using RC = juce::ARAHostModel::ConversionFunctions<juce::MemoryBlock*, ARA::ARAArchiveReaderHostRef>;
    using WC = juce::ARAHostModel::ConversionFunctions<juce::MemoryOutputStream*, ARA::ARAArchiveWriterHostRef>;
    ARA::ARASize getArchiveSize (ARA::ARAArchiveReaderHostRef r) noexcept override { return (ARA::ARASize) RC::fromHostRef (r)->getSize(); }
    bool readBytesFromArchive (ARA::ARAArchiveReaderHostRef r, ARA::ARASize pos, ARA::ARASize len, ARA::ARAByte* buf) noexcept override
    {
        auto* m = RC::fromHostRef (r);
        if (pos + len > m->getSize()) return false;
        std::memcpy (buf, juce::addBytesToPointer (m->getData(), pos), len);
        return true;
    }
    bool writeBytesToArchive (ARA::ARAArchiveWriterHostRef w, ARA::ARASize pos, ARA::ARASize len, const ARA::ARAByte* buf) noexcept override
    {
        auto* o = WC::fromHostRef (w);
        return o->setPosition ((juce::int64) pos) && o->write (buf, len);
    }
    void notifyDocumentArchivingProgress (float) noexcept override {}
    void notifyDocumentUnarchivingProgress (float) noexcept override {}
    ARA::ARAPersistentID getDocumentArchiveID (ARA::ARAArchiveReaderHostRef) noexcept override { return kArchiveID; }
};

class NoContent final : public ARA::Host::ContentAccessControllerInterface
{
public:
    bool isMusicalContextContentAvailable (ARA::ARAMusicalContextHostRef, ARA::ARAContentType) noexcept override { return false; }
    ARA::ARAContentGrade getMusicalContextContentGrade (ARA::ARAMusicalContextHostRef, ARA::ARAContentType) noexcept override { return 0; }
    ARA::ARAContentReaderHostRef createMusicalContextContentReader (ARA::ARAMusicalContextHostRef, ARA::ARAContentType, const ARA::ARAContentTimeRange*) noexcept override { return nullptr; }
    bool isAudioSourceContentAvailable (ARA::ARAAudioSourceHostRef, ARA::ARAContentType) noexcept override { return false; }
    ARA::ARAContentGrade getAudioSourceContentGrade (ARA::ARAAudioSourceHostRef, ARA::ARAContentType) noexcept override { return 0; }
    ARA::ARAContentReaderHostRef createAudioSourceContentReader (ARA::ARAAudioSourceHostRef, ARA::ARAContentType, const ARA::ARAContentTimeRange*) noexcept override { return nullptr; }
    ARA::ARAInt32 getContentReaderEventCount (ARA::ARAContentReaderHostRef) noexcept override { return 0; }
    const void* getContentReaderDataForEvent (ARA::ARAContentReaderHostRef, ARA::ARAInt32) noexcept override { return nullptr; }
    void destroyContentReader (ARA::ARAContentReaderHostRef) noexcept override {}
};

struct ModelUpdates final : public ARA::Host::ModelUpdateControllerInterface
{
    std::atomic<int> analysisStarted { 0 }, analysisCompleted { 0 }, sourceChanged { 0 }, modChanged { 0 }, regionChanged { 0 };
    void notifyAudioSourceAnalysisProgress (ARA::ARAAudioSourceHostRef, ARA::ARAAnalysisProgressState state, float) noexcept override
    {
        if (state == ARA::kARAAnalysisProgressStarted) ++analysisStarted;
        if (state == ARA::kARAAnalysisProgressCompleted) ++analysisCompleted;
    }
    void notifyAudioSourceContentChanged (ARA::ARAAudioSourceHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes) noexcept override { ++sourceChanged; }
    void notifyAudioModificationContentChanged (ARA::ARAAudioModificationHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes) noexcept override { ++modChanged; }
    void notifyPlaybackRegionContentChanged (ARA::ARAPlaybackRegionHostRef, const ARA::ARAContentTimeRange*, ARA::ContentUpdateScopes) noexcept override { ++regionChanged; }
};

class NoPlayback final : public ARA::Host::PlaybackControllerInterface
{
public:
    void requestStartPlayback() noexcept override {}
    void requestStopPlayback() noexcept override {}
    void requestSetPlaybackPosition (ARA::ARATimePosition) noexcept override {}
    void requestSetCycleRange (ARA::ARATimePosition, ARA::ARATimeDuration) noexcept override {}
    void requestEnableCycle (bool) noexcept override {}
};

struct PlayHead final : juce::AudioPlayHead
{
    std::atomic<double> time { 0.0 };
    std::atomic<bool> playing { false };
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p;
        p.setIsPlaying (playing.load());
        p.setTimeInSeconds (time.load());
        p.setTimeInSamples ((juce::int64) std::llround (time.load() * kFs));
        p.setBpm (120.0);
        p.setPpqPosition (time.load() * 2.0);
        return p;
    }
};

// The message thread: the plug-in's timers (analysis / render jobs) and the host's model update pump.
inline void pump (ARA::Host::DocumentController& dc, int ms)
{
    const auto end = juce::Time::getMillisecondCounterHiRes() + ms;
    while (juce::Time::getMillisecondCounterHiRes() < end)
    {
        juce::MessageManager::getInstance()->runDispatchLoopUntil (10);
        dc.notifyModelUpdates();
    }
}

inline bool pumpUntil (ARA::Host::DocumentController& dc, const std::function<bool()>& done, double seconds)
{
    const auto end = juce::Time::getMillisecondCounterHiRes() + seconds * 1000.0;
    while (! done())
    {
        if (juce::Time::getMillisecondCounterHiRes() > end) return false;
        pump (dc, 20);
    }
    return true;
}

struct ReadNote { double start, dur; int pitch; float freq; };

template <typename CreateFn>
inline std::vector<ReadNote> readNotes (ARA::Host::DocumentController& dc, CreateFn create)
{
    std::vector<ReadNote> out;
    const ARA::ARAContentReaderRef r = create();
    if (r == nullptr) return out;
    const int n = dc.getContentReaderEventCount (r);
    for (int i = 0; i < n; ++i)
    {
        const auto* c = static_cast<const ARA::ARAContentNote*> (dc.getContentReaderDataForEvent (r, i));
        out.push_back ({ c->startPosition, c->noteDuration, (int) c->pitchNumber, c->frequency });
    }
    dc.destroyContentReader (r);
    return out;
}

inline const ReadNote* noteAt (const std::vector<ReadNote>& v, double t)
{
    for (const auto& n : v) if (n.start <= t && n.start + n.dur > t) return &n;
    return nullptr;
}

inline juce::String describe (const std::vector<ReadNote>& v)
{
    juce::String s;
    for (const auto& n : v) s << juce::String (n.start, 2) << "+" << juce::String (n.dur, 2) << "s:" << n.pitch << " ";
    return s.trim();
}

// ---- the ARA archive (PolyTune's format: see DocumentController::doStoreObjectsToStream) -----------
struct ArchiveEntry { juce::String id; bool has; std::string blob; };
struct Archive { juce::String magic; int version = 0; std::vector<ArchiveEntry> sources, mods; };

inline bool parseArchive (const juce::MemoryBlock& mb, Archive& a)
{
    juce::MemoryInputStream in (mb, false);
    a.magic = in.readString();
    a.version = in.readInt();
    for (auto* list : { &a.sources, &a.mods })
    {
        const juce::int64 n = in.readInt64();
        if (n < 0 || n > 1000) return false;
        for (juce::int64 k = 0; k < n; ++k)
        {
            ArchiveEntry e;
            e.id = in.readString();
            e.has = in.readBool();
            if (e.has)
            {
                const juce::int64 size = in.readInt64();
                if (size < 0 || size > in.getNumBytesRemaining()) return false;
                e.blob.resize ((size_t) size);
                in.read (e.blob.data(), (int) size);
            }
            list->push_back (std::move (e));
        }
    }
    return a.magic == "PolyTuneARA" && in.isExhausted();
}

inline juce::MemoryBlock writeArchive (const Archive& a)
{
    juce::MemoryOutputStream o;
    o.writeString (a.magic);
    o.writeInt (a.version);
    for (const auto* list : { &a.sources, &a.mods })
    {
        o.writeInt64 ((juce::int64) list->size());
        for (const auto& e : *list)
        {
            o.writeString (e.id);
            o.writeBool (e.has);
            if (e.has) { o.writeInt64 ((juce::int64) e.blob.size()); o.write (e.blob.data(), e.blob.size()); }
        }
    }
    return o.getMemoryBlock();
}

