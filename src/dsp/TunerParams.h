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
    // Per-note extras from the editor (Melodyne-style formant and amplitude tools). Called by
    // the engines for the same (time, detectedMidi) after overrideTarget(), whether or not the
    // pitch was overridden. Return true and fill the outputs when a note with extras covers
    // this time: formantSemis is ADDED to TunerParams::formantShiftSemis for that voice, and
    // gainLin multiplies that voice's output (1 = unchanged; it already includes fades).
    virtual bool noteExtras (double time, float detectedMidi, float& formantSemis, float& gainLin) const
    { (void) time; (void) detectedMidi; (void) formantSemis; (void) gainLin; return false; }
};

struct TunerParams
{
    // Manual editor hooks. nullptr when the host transport is stopped (live input).
    PitchHooks* hooks = nullptr;
    double blockStartTime = 0.0;   // host timeline seconds of the first input sample of this block
    float manualRetuneMs = 5.0f;   // smoothing (ms, 0 = instant) when an override target is active; overrides skip
                                   // amount / tolerance / flex / humanize / vibrato, transpose still applies

    // Allowed pitch classes (0 = C ... 11 = B). Built from key + scale by the plugin.
    std::array<bool, 12> pitchClassMask { true, true, true, true, true, true,
                                          true, true, true, true, true, true };

    // Auto-Tune "Bypass" scale notes: pitches whose nearest candidate is a bypassed pitch class
    // pass through uncorrected (notes that are neither in the mask nor bypassed are "Remove":
    // they get retuned to the nearest allowed note). Ignored while MIDI targets are held.
    std::array<bool, 12> pitchClassBypass {};

    // When useMidiTargets is true and at least one entry of midiNotesHeld is true,
    // targets are restricted to the held MIDI notes (any octave if midiAnyOctave).
    bool useMidiTargets = false;
    bool midiAnyOctave = true;
    std::array<bool, 128> midiNotesHeld {};

    float retuneMs = 20.0f;          // ms, one-pole time constant of the correction; 0 = perfectly flat "robot" snap
    float amount = 1.0f;             // 0..1 correction strength (fraction of the distance to the target)
    float toleranceCents = 0.0f;     // 0..100 cents: notes whose CENTRE (not instantaneous pitch) is within this of the target are left alone

    // ---- Auto-Tune Pro style shaping (all applied per voice by polytune::VoiceCorrector) ----
    // Humanize 0..1 (Auto-Tune "Humanize"): short notes still snap at retuneMs, but the longer
    // a note is held the slower the correction gets (up to ~retuneMs + 400 ms at 1.0), and the
    // correction follows the note's CENTRE so the singer's own drift and vibrato survive.
    float humanize = 0.0f;
    // Flex-Tune 0..1 (Auto-Tune "Flex-Tune"): 0 = off (always correct). Otherwise the note
    // centre is fully corrected within Z = 8 + 92*(1-flex)^2 cents of the target, the correction
    // fades out (raised cosine) between Z and 2Z, and beyond 2Z the pitch passes through, so
    // scoops, bends and falls survive. flex 1.0 -> Z = 8 cents.
    float flexTune = 0.0f;
    // Natural Vibrato, dB (-12..+12; Auto-Tune "Natural Vibrato"): scales the deviation of the
    // corrected pitch around its own centre by 10^(dB/20) (clamped to x0..x4): 0 dB = unchanged,
    // -12 dB = x0.25, +12 dB = x4. Not applied to manual overrides.
    float naturalVibratoDb = 0.0f;
    // Scale Detune, cents (-100..+100): moves the whole target grid (e.g. tune to a detuned band).
    float scaleDetuneCents = 0.0f;
    // Onset grace, ms (0..200): hold correction off for this long after a note starts so scoops
    // stay, then fade it in over 30 ms. Set from Humanize by the plugin (0 when Humanize = 0).
    float onsetGraceMs = 0.0f;

    // Create Vibrato (Auto-Tune "Classic" vibrato generator), added to the corrected pitch.
    int   vibratoShape = 0;          // 0 = none, 1 = sine, 2 = square (soft edges), 3 = sawtooth (rise 85 %, smooth fall 15 %)
    float vibratoRateHz = 5.5f;      // 0.1..10
    float vibratoDepthCents = 0.0f;  // 0..100 pitch depth (peak)
    float vibratoDelayMs = 300.0f;   // time after note onset before vibrato starts (0..2000)
    float vibratoOnsetMs = 300.0f;   // fade-in time once it starts (0..2000)
    float vibratoVariation = 0.0f;   // 0..1 slow random variation: rate +-30 %, depth +-50 % at 1.0
    float vibratoAmpPercent = 0.0f;  // 0..100 tremolo synced to the vibrato: gain 1 - A*env*(1-wave)/2, never > 1
    float transposeSemis = 0.0f;     // global pitch shift applied after correction
    float referenceA4 = 440.0f;      // tuning reference

    bool preserveFormants = true;    // keep the vocal character when shifting
    float formantShiftSemis = 0.0f;  // move the formants independently of pitch

    float minFreqHz = 30.0f;         // detection range, set wide so no voice type is excluded
    float maxFreqHz = 2000.0f;
    float sensitivity = 0.5f;        // 0..1, higher = tracks quieter or noisier material

    int maxVoices = 6;               // poly mode: max simultaneous notes tracked

    // ---- Live features (defaults = off, so the engines behave exactly as before) ----
    // Breath & sibilant protection: unvoiced, noisy segments (breaths, s, sh, t) are passed through
    // without pitch or formant processing, with a smooth crossfade at voiced / unvoiced boundaries.
    bool  breathProtect = false;
    float breathGainDb = 0.0f;       // -24..+6 dB, gain for segments classified as breaths (needs breathProtect)
    float deEss = 0.0f;              // 0..1, dynamic reduction of segments classified as sibilants (up to -12 dB at 1)
    // Octave-jump guard: detection rejects implausible octave jumps (subharmonics, weak fundamentals)
    // with hysteresis; a new octave must be clearly better for a sustained time before it is accepted.
    bool  octaveGuard = false;
    // Note stabilizer (ms, 0..100): target-note changes must persist this long before they are taken,
    // and the decision pitch is averaged over this window, so short wobbles do not move the target.
    float stabilizerMs = 0.0f;
};

// Frame classification for breath / sibilant protection (shared by both engines).
// Inputs are cheap per-frame features of the raw input:
//   periodic  : the pitch detector found a voice in this frame
//   rmsDb     : frame level (dBFS)
//   centroidHz: spectral centroid estimate
//   flatness  : spectral flatness 0..1 (1 = white noise), or < 0 if unknown
//   zcr       : zero crossings per sample (0..1)
//   aperiodicity: YIN aperiodicity (minimum CMND in the search range, 0..1+), or < 0 if unknown
// Returns 0 = voiced / silence / unknown, 1 = breath (broadband noise), 2 = sibilant (bright noise).
inline int classifyNoise (bool periodic, float rmsDb, float centroidHz, float flatness, float zcr, float aperiodicity = -1.0f) noexcept
{
    if (periodic) return 0;
    if (! (rmsDb > -70.0f)) return 0;                  // silence (or NaN)
    const bool noisy = zcr > 0.08f || centroidHz > 1500.0f || flatness > 0.15f || aperiodicity > 0.5f;
    if (! noisy) return 0;                             // low, dull and unpitched: hum / rumble, leave it
    return centroidHz > 3500.0f ? 2 : 1;
}

// Gain (linear) for a classified frame. kind: 0 none, 1 breath, 2 sibilant. The de-esser is dynamic:
// it acts only on frames detected as sibilant, and brighter sibilants get more reduction
// (depth = 12 dB * deEss * w, w = 0.5 at a 3.5 kHz centroid rising to 1 at >= 6 kHz).
inline float noiseGainFor (int kind, float centroidHz, const TunerParams& p) noexcept
{
    if (! p.breathProtect) return 1.0f;
    if (kind == 1)
    {
        float db = std::isfinite (p.breathGainDb) ? p.breathGainDb : 0.0f;
        db = db < -24.0f ? -24.0f : (db > 6.0f ? 6.0f : db);
        return std::pow (10.0f, db / 20.0f);
    }
    if (kind == 2)
    {
        float a = std::isfinite (p.deEss) ? p.deEss : 0.0f;
        a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
        float w = std::isfinite (centroidHz) ? (centroidHz - 3500.0f) / 2500.0f : 0.0f;
        w = w < 0.0f ? 0.0f : (w > 1.0f ? 1.0f : w);
        return std::pow (10.0f, -12.0f * a * (0.5f + 0.5f * w) / 20.0f);
    }
    return 1.0f;
}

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
    bool bestBypass = false;

    bool anyMidi = false;
    if (p.useMidiTargets)
        for (bool b : p.midiNotesHeld) if (b) { anyMidi = true; break; }

    const int centre = (int) std::lround (midiIn);
    for (int n = centre - 12; n <= centre + 12; ++n)
    {
        bool allowed = false;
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
        bool bypass = false;
        if (! anyMidi)
        {
            const size_t pc = (size_t) (((n % 12) + 12) % 12);
            allowed = p.pitchClassMask[pc];
            bypass = ! allowed && p.pitchClassBypass[pc];
        }

        if (! allowed && ! bypass) continue;
        const float d = std::abs ((float) n + p.scaleDetuneCents * 0.01f - midiIn);
        if (d < bestDist) { bestDist = d; best = n; bestBypass = bypass; }
        // (best is a semitone index; the detuned target is best + scaleDetuneCents/100)
    }

    if (best == -1000 || bestBypass) return midiIn; // nothing allowed nearby, or a bypassed note: leave untouched
    if (bestDist * 100.0f <= p.toleranceCents) return midiIn;
    const float tgt = (float) best + p.scaleDetuneCents * 0.01f;
    return midiIn + p.amount * (tgt - midiIn);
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
    // Largest |output sample| written by process() since the previous call (the value is reset by
    // the call). Lock-free; may be called from any thread. Engines never clip or limit their output:
    // pitch shifting changes the crest factor (up to ~+2 dB on transients / formant-shifted material
    // at 0 dBFS input), so the host / plugin decides whether a clip guard is needed.
    virtual float takeOutputPeak() noexcept { return 0.0f; }
    // Detection confidence (0..1) of each voice reported by getDetected(), same order, for the most
    // recent analysis frame (0 for unvoiced). Lock-free, any thread.
    virtual int getConfidence (float* conf, int maxCount) const { (void) conf; (void) maxCount; return 0; }
    // Classification of the most recent analysis frame for breath / sibilant protection:
    // 0 = voiced / silence, 1 = breath, 2 = sibilant. Lock-free, any thread.
    virtual int noiseClass() const { return 0; }
};

} // namespace polytune
