#pragma once
// =====================================================================================
//  PolyTune - VoiceCorrector
//  Per-voice pitch-correction control law shared by MonoTuner and PolyTuner: turns the detected
//  pitch of one voice, once per analysis frame, into the pitch shift to apply (semitones, without
//  transpose) and an amplitude gain (created-vibrato tremolo). Plain C++17, no allocation, no locks.
//
//  Per frame (process()):
//   1. Note tracking. A note starts on the first voiced frame, after unvoiced frames (noteOff()),
//      on a jump of > 0.35 st between frames, or when the chosen scale note changes while the
//      pitch is far (> 0.5 st) from the note centre. noteTime counts from the onset.
//   2. Note centre: two cascaded one-poles (tau 100 ms each; -21 dB at 5.5 Hz) of the detected
//      pitch, restarted at every onset. It follows drift but not vibrato.
//   3. Target note: targetMidiFor() (scale / MIDI / bypass / scale detune) of the "decision pitch"
//      with a small hysteresis toward the previous note. The decision pitch is the instantaneous
//      pitch (robot mode) moved toward the centre by max(humanize, flexTune > 0 ? 1 : 0), so
//      vibrato and bends do not flip the target.
//      Note Stabilizer (stabilizerMs = S > 0): the decision pitch is further averaged by a one-pole
//      with tau = S / 2 (restarted at onsets), and a change of the target note is only taken once the
//      new note has been chosen continuously for S; until then the previous note stays the target.
//      Wobbles shorter than S therefore never move the target and long notes sit still.
//   4. Wanted correction (semitones) = amount * flexWeight * (target - followPitch), where
//      followPitch = det + humanize * (centre - det): at humanize 1 the correction moves the
//      CENTRE onto the target and the singer's vibrato / drift ride on top.
//        - tolerance: centre within toleranceCents of the target -> 0
//        - flex: weight 1 while |det - target| <= Z, raised-cosine fade to 0 at 2 Z,
//          Z = 8 + 92 * (1 - flexTune)^2 cents (flex 0 = off: weight 1 everywhere)
//        - onset grace: 0 for the first onsetGraceMs of a note, then a 30 ms fade in
//   5. Retune: one-pole toward the wanted correction with
//        tau = retuneMs + humanize * 400 ms * smoothstep (noteTime, 0.15 s .. 0.65 s)
//      (tau 0 = instant: retuneMs 0, humanize 0 is a perfectly flat hard snap).
//   6. Natural vibrato: output pitch o = det + corr is replaced by oc + k (o - oc), oc = centre of o
//      (same filter), k = 10^(dB/20) limited to 0..4.
//   7. Created vibrato: shape (sine / soft square / soft saw), rate, depth, delay + onset ramp from
//      the note onset, variation (smoothed deterministic random drift of rate +-30 % and depth
//      +-50 % at variation 1), tremolo gain = 1 - A * env * (1 - s) / 2 (never above 1).
//   Manual override (hooks): correction = target - det smoothed with manualRetuneMs; amount,
//   tolerance, flex, humanize, grace, natural / created vibrato and tremolo do not apply.
// =====================================================================================

#include "TunerParams.h"

#include <cmath>
#include <cstdint>

namespace polytune {

struct CorrectionResult
{
    float shift = 0.0f;    // semitones to apply (transpose NOT included)
    float target = 0.0f;   // pitch the voice is pulled to (MIDI, for the GUI): det + shift
    float ampGain = 1.0f;  // linear output gain for this voice (tremolo), <= 1
    bool  corrected = false; // an automatic or manual target applies (false: bypassed / no target)
};

class VoiceCorrector
{
public:
    static constexpr float kCentreTau = 0.10f;   // s, each of the two cascaded one-poles
    static constexpr float kJumpSemis = 0.35f;   // per-frame jump that starts a new note

    explicit VoiceCorrector (float noteHysteresisSemis = 0.10f, uint32_t seed = 1u) noexcept
        : hyst (noteHysteresisSemis), seed0 (seed ? seed : 1u) { reset(); }

    void setSeed (uint32_t s) noexcept { seed0 = s ? s : 1u; rng = seed0; }

    void reset() noexcept
    {
        active = false; haveNote = false; lastNote = 0;
        corr = 0.0f; noteTime = 0.0f; prevDet = 0.0f;
        c1 = c2 = o1 = o2 = 0.0f;
        vibPhase = 0.0f; rng = seed0;
        nRate = nDepth = tRate = tDepth = 0.0f; varClock = 0.0f;
        lastGain = 1.0f;
        stabDec = 0.0f; pendNote = 0; pendTime = 0.0f; havePend = false;
    }

    // Unvoiced frame (or the voice vanished): the next voiced frame starts a new note.
    void noteOff() noexcept { active = false; haveNote = false; lastGain = 1.0f; }

    bool  isActive() const noexcept { return active; }
    float noteSeconds() const noexcept { return noteTime; }
    float centre() const noexcept { return c2; }
    float correction() const noexcept { return corr; }

    // det: detected pitch (MIDI, finite). dt: seconds since the previous frame of this voice.
    // manual: the note editor overrides this frame with manualTarget (MIDI, before transpose).
    CorrectionResult process (float det, float dt, const TunerParams& p, bool manual, float manualTarget) noexcept
    {
        CorrectionResult r;
        if (! std::isfinite (det)) { noteOff(); r.target = det; return r; }
        if (! (dt > 0.0f) || ! std::isfinite (dt)) dt = 0.001f;

        const float humanize = clamp01 (p.humanize);
        const float flex     = clamp01 (p.flexTune);
        const float amount   = clamp01 (p.amount);

        // ---- 1. onset / note tracking --------------------------------------------------
        const bool fresh = ! active;            // first voiced frame after silence / unvoiced
        bool onset = fresh;
        if (active && std::fabs (det - prevDet) > kJumpSemis) onset = true;
        if (onset) startNote (det);
        else noteTime += dt;
        prevDet = det;

        // ---- 2. note centre --------------------------------------------------------------
        const float ca = std::exp (-dt / kCentreTau);
        if (! onset)
        {
            c1 = ca * c1 + (1.0f - ca) * det;
            c2 = ca * c2 + (1.0f - ca) * c1;
        }

        float want = 0.0f;
        float tau = 0.0f;
        bool autoNote = false;

        if (manual && std::isfinite (manualTarget))
        {
            want = manualTarget - det;
            tau = finiteOr (p.manualRetuneMs, 0.0f) * 0.001f;
            r.corrected = true;
            haveNote = false;
        }
        else
        {
            // ---- 3. target note -----------------------------------------------------------
            const float decW = humanize > (flex > 0.0f ? 1.0f : 0.0f) ? humanize : (flex > 0.0f ? 1.0f : 0.0f);
            float dec = det + decW * (c2 - det);
            const float stabS = finiteOr (p.stabilizerMs, 0.0f) * 0.001f;
            if (stabS > 0.0f)
            {
                const float sa = std::exp (-dt / (0.5f * stabS));
                stabDec = onset ? dec : sa * stabDec + (1.0f - sa) * dec;
                dec = stabDec;
            }
            float tgt = 0.0f;
            const bool found = chooseTarget (dec, p, tgt, stabS, dt);

            // a different note while far from the centre = new note (legato step)
            if (found && ! onset && noteChanged && std::fabs (det - c2) > 0.5f)
                startNote (det);

            if (found)
            {
                autoNote = true;
                r.corrected = true;
                const float follow = det + humanize * (c2 - det);
                want = tgt - follow;

                // tolerance (dead zone around the target, judged on the note centre)
                const float tol = finiteOr (p.toleranceCents, 0.0f);
                if (tol > 0.0f && std::fabs (c2 - tgt) * 100.0f <= tol) want = 0.0f;

                // flex-tune: only correct pitches near the target
                if (flex > 0.0f)
                {
                    const float z = 8.0f + 92.0f * (1.0f - flex) * (1.0f - flex);   // cents
                    const float d = std::fabs (det - tgt) * 100.0f;
                    float w = 1.0f;
                    if (d >= 2.0f * z) w = 0.0f;
                    else if (d > z) w = 0.5f + 0.5f * std::cos (kPi * (d - z) / z);
                    want *= w;
                }

                want *= amount;

                // onset grace: leave the start of the note (scoop) alone
                const float grace = finiteOr (p.onsetGraceMs, 0.0f) * 0.001f;
                if (grace > 0.0f)
                {
                    float g = (noteTime - grace) / 0.03f;
                    g = g < 0.0f ? 0.0f : (g > 1.0f ? 1.0f : g);
                    want *= g;
                }

                // humanize: retune slows down on the sustained part of longer notes
                float s = (noteTime - 0.15f) / 0.5f;
                s = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
                s = s * s * (3.0f - 2.0f * s);
                tau = (finiteOr (p.retuneMs, 0.0f) + humanize * 400.0f * s) * 0.001f;
            }
            else
            {
                want = 0.0f;   // bypassed note / nothing allowed: let it through
                tau = finiteOr (p.retuneMs, 0.0f) * 0.001f;
            }
        }

        // ---- 5. retune smoothing ---------------------------------------------------------
        if (tau <= 1.0e-5f) corr = want;
        else
        {
            const float a = std::exp (-dt / tau);
            if (fresh) corr = 0.0f;
            corr = a * corr + (1.0f - a) * want;
        }
        if (! std::isfinite (corr)) corr = 0.0f;

        float shift = corr;
        float gain = 1.0f;

        if (autoNote)
        {
            // ---- 6. natural vibrato (around the corrected centre) --------------------------
            const float o = det + corr;
            if (onset) { o1 = o2 = o; }
            else { o1 = ca * o1 + (1.0f - ca) * o; o2 = ca * o2 + (1.0f - ca) * o1; }
            const float nv = finiteOr (p.naturalVibratoDb, 0.0f);
            if (nv != 0.0f)
            {
                float k = std::pow (10.0f, nv / 20.0f);
                if (k > 4.0f) k = 4.0f;
                if (k < 0.0f) k = 0.0f;
                shift += (k - 1.0f) * (o - o2);
            }

            // ---- 7. created vibrato + tremolo ----------------------------------------------
            const int shape = p.vibratoShape;
            const float depth = finiteOr (p.vibratoDepthCents, 0.0f);
            const float ampPct = finiteOr (p.vibratoAmpPercent, 0.0f);
            if (shape >= 1 && shape <= 3 && (depth > 0.0f || ampPct > 0.0f))
            {
                const float var = clamp01 (p.vibratoVariation);
                updateVariation (dt);
                float rate = finiteOr (p.vibratoRateHz, 5.5f);
                rate = rate < 0.1f ? 0.1f : (rate > 20.0f ? 20.0f : rate);
                rate *= 1.0f + 0.3f * var * nRate;
                vibPhase += rate * dt;
                vibPhase -= std::floor (vibPhase);

                const float delay = finiteOr (p.vibratoDelayMs, 0.0f) * 0.001f;
                const float ramp  = finiteOr (p.vibratoOnsetMs, 0.0f) * 0.001f;
                float env = 0.0f;
                const float tv = noteTime - delay;
                if (tv >= 0.0f) env = ramp > 1.0e-4f ? (tv < ramp ? tv / ramp : 1.0f) : 1.0f;

                const float wv = waveform (shape, vibPhase);
                float dc = depth < 0.0f ? 0.0f : (depth > 200.0f ? 200.0f : depth);
                dc *= 1.0f + 0.5f * var * nDepth;
                shift += 0.01f * dc * env * wv;

                float a = ampPct * 0.01f;
                a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
                gain = 1.0f - a * env * 0.5f * (1.0f - wv);
            }
        }
        else
        {
            o1 = o2 = det + corr;
        }

        lastGain = gain;
        r.shift = shift;
        r.target = det + shift;
        r.ampGain = gain;
        return r;
    }

    // Shape value in -1..1 for phase 0..1 (exposed for tests).
    static float waveform (int shape, float ph) noexcept
    {
        if (shape == 2)
        {
            // square softened: tanh (4 sin) normalised
            const float s = std::sin (2.0f * kPi * ph);
            return (float) (std::tanh (4.0 * (double) s) / std::tanh (4.0));
        }
        if (shape == 3)
        {
            // sawtooth: rises over 85 % of the cycle, falls (softly) over the last 15 %
            if (ph < 0.85f) return -1.0f + 2.0f * ph / 0.85f;
            const float u = (ph - 0.85f) / 0.15f;
            return 1.0f - 2.0f * (0.5f - 0.5f * std::cos (kPi * u));
        }
        return std::sin (2.0f * kPi * ph);
    }

private:
    static constexpr float kPi = 3.14159265358979f;

    static float clamp01 (float v) noexcept { if (! std::isfinite (v)) return 0.0f; return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
    static float finiteOr (float v, float d) noexcept { return std::isfinite (v) ? v : d; }

    void startNote (float det) noexcept
    {
        active = true;
        noteTime = 0.0f;
        c1 = c2 = det;
        o1 = o2 = det;
        haveNote = false;
        vibPhase = 0.0f;
        stabDec = det; havePend = false; pendTime = 0.0f;
    }

    // Scale target (with scale detune) for the decision pitch, with hysteresis toward the previous
    // note. Returns false when the nearest note is bypassed / nothing is allowed nearby.
    bool chooseTarget (float dec, const TunerParams& p, float& tgt, float stabS, float dt) noexcept
    {
        noteChanged = false;
        TunerParams q = p;   // POD copy, no allocation
        q.amount = 1.0f;
        q.toleranceCents = 0.0f;
        float biased = dec;
        if (haveNote)
        {
            float d = (float) lastNote + detuneSemis (p) - dec;
            d = d < -hyst ? -hyst : (d > hyst ? hyst : d);
            biased = dec + d;
        }
        // targetMidiFor returns its input unchanged both for "bypassed / nothing allowed" and for a
        // pitch exactly on an allowed note; tell them apart with noteAllowed().
        auto resolve = [&] (float m, float& out) -> bool
        {
            out = targetMidiFor (m, q);
            if (! std::isfinite (out)) return false;
            if (out != m) return true;
            const int n = (int) std::lround (m - detuneSemis (p));
            return std::fabs ((float) n + detuneSemis (p) - m) < 1.0e-6f && noteAllowed (n, p);
        };
        float t = 0.0f;
        if (! resolve (biased, t))
        {
            // maybe the bias pushed onto a bypassed / empty candidate: decide without it
            if (! resolve (dec, t)) { haveNote = false; return false; }
        }
        int note = (int) std::lround (t - detuneSemis (p));
        if (stabS > 0.0f && haveNote && note != lastNote && noteAllowed (lastNote, p))
        {
            // stabilizer: a new note must be chosen continuously for stabS before it is taken
            if (havePend && pendNote == note) pendTime += dt;
            else { havePend = true; pendNote = note; pendTime = dt; }
            if (pendTime < stabS) note = lastNote;
            else havePend = false;
        }
        else havePend = false;
        noteChanged = haveNote && note != lastNote;
        haveNote = true;
        lastNote = note;
        tgt = (float) note + detuneSemis (p);
        return true;
    }

    // Same candidate rule as targetMidiFor(): MIDI notes when held, else the pitch-class mask.
    static bool noteAllowed (int n, const TunerParams& p) noexcept
    {
        bool anyMidi = false;
        if (p.useMidiTargets) for (bool b : p.midiNotesHeld) if (b) { anyMidi = true; break; }
        if (anyMidi)
        {
            if (! p.midiAnyOctave) return n >= 0 && n < 128 && p.midiNotesHeld[(size_t) n];
            const int pc = ((n % 12) + 12) % 12;
            for (int k = pc; k < 128; k += 12) if (p.midiNotesHeld[(size_t) k]) return true;
            return false;
        }
        return p.pitchClassMask[(size_t) (((n % 12) + 12) % 12)];
    }

    static float detuneSemis (const TunerParams& p) noexcept { return std::isfinite (p.scaleDetuneCents) ? p.scaleDetuneCents * 0.01f : 0.0f; }

    float nextRand() noexcept   // deterministic, -1..1
    {
        rng = rng * 1664525u + 1013904223u;
        return (float) ((rng >> 8) & 0xFFFFu) / 32767.5f - 1.0f;
    }

    void updateVariation (float dt) noexcept
    {
        varClock += dt;
        if (varClock >= 0.25f) { varClock -= 0.25f; tRate = nextRand(); tDepth = nextRand(); }
        const float a = std::exp (-dt / 0.2f);
        nRate  = a * nRate  + (1.0f - a) * tRate;
        nDepth = a * nDepth + (1.0f - a) * tDepth;
    }

    float hyst;
    uint32_t seed0, rng = 1u;
    bool active = false, haveNote = false, noteChanged = false;
    int lastNote = 0;
    float corr = 0.0f, noteTime = 0.0f, prevDet = 0.0f;
    float c1 = 0.0f, c2 = 0.0f, o1 = 0.0f, o2 = 0.0f;
    float vibPhase = 0.0f, nRate = 0.0f, nDepth = 0.0f, tRate = 0.0f, tDepth = 0.0f, varClock = 0.0f;
    float lastGain = 1.0f;
    float stabDec = 0.0f, pendTime = 0.0f;
    int pendNote = 0;
    bool havePend = false;
};

} // namespace polytune
