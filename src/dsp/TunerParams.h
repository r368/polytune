#pragma once
// Shared, JUCE-free DSP interface for PolyTune.
#include <array>
#include <cmath>
#include <cstdint>

namespace polytune {

// Hooks for the manual note editor (Melodyne-style layer). Both are called on the
// AUDIO THREAD from inside TunerEngine::process(); implementations must be lock-free
// and allocation-free. "time" is seconds on the host timeline of the ANALYSED INPUT
// audio (i.e. TunerParams::blockStartTime + inputSampleOffset / sampleRate, where the
// offset points at the centre of the analysis window, so it may be negative).
struct PitchHooks
{
    virtual ~PitchHooks() = default;
    // Capture: report every detected voice pitch (MIDI, fractional) for one analysis frame,
    // with each voice's linear amplitude (RMS-like, 0..~1 for a full-scale signal; may be
    // nullptr if unknown). Used to draw Melodyne-style note blobs.
    virtual void onDetected (double time, const float* detectedMidi, const float* amplitudes, int count)
    { (void) time; (void) detectedMidi; (void) amplitudes; (void) count; }
    // Override: if a manually edited note covers this time and matches this detected
    // pitch, write the wanted target (MIDI, before transpose) and return true. The engine
    // then uses it instead of targetMidiFor() (amount/humanize do not apply to it, but
    // retune smoothing does, using manualRetuneMs).
    virtual bool overrideTarget (double time, float detectedMidi, float& targetMidi) const { (void) time; (void) detectedMidi; (void) targetMidi; return false; }
};

struct TunerParams
{
    // Manual editor hooks. nullptr when the host transport is stopped (live input).
    PitchHooks* hooks = nullptr;
    double blockStartTime = 0.0;   // host timeline seconds of the first input sample of this block
    float manualRetuneMs = 5.0f;   // smoothing applied when an override target is active

    // Allowed pitch classes (0 = C ... 11 = B). Built from key + scale by the plugin.
    std::array<bool, 12> pitchClassMask { true, true, true, true, true, true,
                                          true, true, true, true, true, true };

    // When useMidiTargets is true and at least one entry of midiNotesHeld is true,
    // targets are restricted to the held MIDI notes (any octave if midiAnyOctave).
    bool useMidiTargets = false;
    bool midiAnyOctave = true;
    std::array<bool, 128> midiNotesHeld {};

    float retuneMs = 20.0f;          // 0 = hard/robotic snap, larger = slower, more natural
    float amount = 1.0f;             // 0..1 correction strength (0 = bypass correction)
    float humanizeCents = 0.0f;      // notes within this many cents of target are left alone
    float transposeSemis = 0.0f;     // global pitch shift applied after correction
    float referenceA4 = 440.0f;      // tuning reference

    bool preserveFormants = true;    // keep the vocal character when shifting
    float formantShiftSemis = 0.0f;  // move the formants independently of pitch

    float minFreqHz = 30.0f;         // detection range, set wide so no voice type is excluded
    float maxFreqHz = 2000.0f;
    float sensitivity = 0.5f;        // 0..1, higher = tracks quieter or noisier material

    int maxVoices = 6;               // poly mode: max simultaneous notes tracked
};

inline float hzToMidi (float hz, float a4 = 440.0f) { return 69.0f + 12.0f * std::log2 (hz / a4); }
inline float midiToHz (float m, float a4 = 440.0f)  { return a4 * std::exp2 ((m - 69.0f) / 12.0f); }

// Returns the corrected target (fractional MIDI note) for a detected pitch,
// before retune-speed smoothing. Honors the pitch-class mask, MIDI targets,
// humanize window and amount. Pure function, safe to call per frame.
inline float targetMidiFor (float midiIn, const TunerParams& p)
{
    if (! std::isfinite (midiIn)) return midiIn;

    int best = -1000;
    float bestDist = 1.0e9f;

    bool anyMidi = false;
    if (p.useMidiTargets)
        for (bool b : p.midiNotesHeld) if (b) { anyMidi = true; break; }

    const int centre = (int) std::lround (midiIn);
    for (int n = centre - 12; n <= centre + 12; ++n)
    {
        bool allowed;
        if (anyMidi)
        {
            if (p.midiAnyOctave)
            {
                allowed = false;
                const int pc = ((n % 12) + 12) % 12;
                for (int k = pc; k < 128; k += 12) if (p.midiNotesHeld[(size_t) k]) { allowed = true; break; }
            }
            else
                allowed = (n >= 0 && n < 128) && p.midiNotesHeld[(size_t) n];
        }
        else
            allowed = p.pitchClassMask[(size_t) (((n % 12) + 12) % 12)];

        if (! allowed) continue;
        const float d = std::abs ((float) n - midiIn);
        if (d < bestDist) { bestDist = d; best = n; }
    }

    if (best == -1000) return midiIn; // nothing allowed nearby, leave untouched
    if (bestDist * 100.0f <= p.humanizeCents) return midiIn;
    return midiIn + p.amount * ((float) best - midiIn);
}

// One-pole smoothing coefficient for a retune time constant, evaluated at a given update rate.
inline float retuneCoeff (float retuneMs, float updatesPerSecond)
{
    if (retuneMs <= 0.01f) return 0.0f; // instant
    return std::exp (-1000.0f / (retuneMs * updatesPerSecond));
}

// Common interface both engines implement. Processes one channel in place.
class TunerEngine
{
public:
    virtual ~TunerEngine() = default;
    virtual void prepare (double sampleRate, int maxBlockSize) = 0;
    virtual void reset() = 0;
    virtual void process (float* data, int numSamples, const TunerParams& params) = 0;
    virtual int latencySamples() const = 0;
    // Most recent detected pitches (MIDI, NaN if none) and their targets, for the GUI meter.
    virtual int  getDetected (float* detectedMidi, float* targetMidi, int maxCount) const = 0;
};

} // namespace polytune
