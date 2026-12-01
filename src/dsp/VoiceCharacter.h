#pragma once
// =====================================================================================
//  PolyTune - VoiceCharacter (F4 CHARACTER): classical-DSP voice-character shaping.
//  Plain C++17, no dependencies besides TunerParams.h. No AI models: LPC, filters and noise.
//
//  Breathiness uses an LPC analysis: every 5 ms an order-p LPC (p = fs / 2400, 8..32; 25 ms Hann window,
//  pre-emphasis 0.9, 100 Hz Gaussian lag window, Levinson-Durbin) of the incoming voice gives its
//  spectral envelope 1/A(z); its reflection coefficients are interpolated per sample over the hop and
//  run as a lattice (always stable). Gender uses an FFT envelope analysis of the same 25 ms frames.
//
//  The controls (CharacterSettings) and what they do:
//    * Gender (-100..+100): formant shift of g = 2^(6 st * Gender/100 / 12) (x0.71 .. x1.41), pitch
//      untouched. Every 5 ms: the cepstrally smoothed log spectrum E(w) of the newest 25 ms (lifter
//      below half the pitch period, 0.8 .. 3 ms, so harmonics do not count), the envelope ratio
//      E(w / g) / E(w) (energy-normalised, limited to +-30 dB) as a 6 ms minimum-phase FIR (folded
//      cepstrum: no latency); consecutive FIRs are crossfaded over the hop. The harmonics stay where
//      they are, the envelope over them moves by g. Frames the engine classifies as breath / sibilant
//      are not warped (8 ms ramps), like Breath Protect does for the engines' own formant shift. The
//      stack's Gender is done inside HarmonyEngine instead (PSOLA grains of every voice read at speed g),
//      see HarmonyParams.
//    * Brightness / Age (-100..+100): spectral tilt of 3 dB/octave * b / 100 around 1 kHz: seven
//      first-order shelves at 125, 250, ... 8000 Hz (octave spacing), each with b/100 * 3 dB from its low
//      to its high side, together a straight line in dB over log frequency (about 150 Hz .. 6 kHz),
//      normalised to exactly 0 dB at 1 kHz.
//    * Breathiness (0..100): aspiration noise. White noise through the voice's own LPC envelope (then
//      formant-shifted with the voice when Gender is on), de-emphasised, high-passed at 1.2 kHz and pulsed at f0 (0.7 + 0.3 cos),
//      added at Breath/100 x the voice's own LPC excitation level, so it follows the voice's level and
//      formants. Gated by the engine's voicing (linear ramps, 5 ms on, 20 ms off): breaths, "s"/"sh" and
//      silence get none (bit for bit).
//    * Grit / Growl (0..100): amplitude modulation locked to the sung pitch, x (1 + d cos (2 pi f0/2 t)),
//      d = 0.8 * Grit / 100: subharmonic partials at f0/2, 3 f0/2, ... (period doubling, as in fry or
//      growl), each d/2 of its neighbour. Gated like the breath (voiced and f0 known). The stack gets its
//      grit per voice inside HarmonyEngine (each voice's own f0).
//    * Throat / Nasal (0..100): a peaking resonance at 1 kHz, Q 1.6, up to +12 dB.
//    * Width (0..200 %, two channels only: the stack): the side signal (L - R) / 2 times width / 100.
//  Order per sample: + breath noise -> Gender warp -> grit AM -> nasal -> tilt -> width.
//
//  Voicing / f0 hints: the engines report, per block, whether the newest analysis frame was voiced
//  (detected pitch, noiseClass() == 0), whether it was a breath / sibilant (noiseClass() != 0) and the
//  pitch they output. A hint describes audio that leaves the engine `delay` samples after the end of
//  that block (engine latency minus the analysis look-back, characterHintDelay()); hints are queued and
//  applied when the output reaches that time.
//
//  Default / Off: with every control at its neutral value process() returns without touching the buffer
//  (bit-exact). A stage at its neutral value is an exact identity that copies its input (no x * 1 + 0 * y
//  arithmetic, so a fused multiply-add cannot leave 1-ulp differences); after the controls return to
//  neutral the chain runs on for 20 ms (the filter states drain to exactly 0), then the bypass takes over.
//  Real-time: everything is allocated in prepare(); process() does not allocate, lock or call the OS.
// =====================================================================================

#include "FFT.h"
#include "TunerParams.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace polytune {

struct CharacterSettings
{
    float gender = 0.0f;       // -100..+100 (formant shift)
    float brightness = 0.0f;   // -100..+100 (tilt)
    float breath = 0.0f;       // 0..100
    float grit = 0.0f;         // 0..100
    float nasal = 0.0f;        // 0..100
    float width = 100.0f;      // 0..200 % (stack only)

    static constexpr float kGenderSemis  = 6.0f;    // formant shift at Gender +-100
    static constexpr float kTiltDbPerOct = 3.0f;    // tilt at Brightness +-100
    static constexpr float kNasalHz = 1000.0f, kNasalDb = 12.0f, kNasalQ = 1.6f;
    static constexpr float kGritDepth  = 0.8f;      // AM depth at Grit 100
    static constexpr float kBreathGain = 1.0f;      // noise level (x the voice's LPC excitation) at Breath 100

    static float clampf (float v, float lo, float hi) noexcept { return std::isfinite (v) ? (v < lo ? lo : (v > hi ? hi : v)) : 0.0f; }
    static float genderToSemis (float g) noexcept { return kGenderSemis * clampf (g, -100.0f, 100.0f) * 0.01f; }
    float genderSemis() const noexcept { return genderToSemis (gender); }
    float tiltDbPerOct() const noexcept { return kTiltDbPerOct * clampf (brightness, -100.0f, 100.0f) * 0.01f; }
    bool neutral() const noexcept
    {
        return genderSemis() == 0.0f && clampf (brightness, -100.0f, 100.0f) == 0.0f && clampf (breath, 0.0f, 100.0f) == 0.0f
            && clampf (grit, 0.0f, 100.0f) == 0.0f && clampf (nasal, 0.0f, 100.0f) == 0.0f
            && (! std::isfinite (width) || width == 100.0f);
    }
};

// Character presets (the same table for the lead and the stack; the lead ignores Width).
struct CharacterPreset { const char* name; float gender, brightness, breath, grit, nasal, width; };
inline const std::array<CharacterPreset, 9>& characterPresets()
{
    static const std::array<CharacterPreset, 9> t { {
        //  name       gender bright breath grit nasal width
        { "Off",          0.0f,   0.0f,  0.0f,  0.0f,  0.0f, 100.0f },
        { "Natural",      0.0f,  10.0f, 15.0f,  0.0f,  0.0f, 110.0f },
        { "Deeper",     -45.0f, -25.0f,  5.0f, 10.0f,  0.0f, 100.0f },
        { "Younger",     35.0f,  30.0f, 20.0f,  0.0f, 10.0f, 100.0f },
        { "Airy",         5.0f,  40.0f, 60.0f,  0.0f,  0.0f, 130.0f },
        { "Gritty",     -10.0f,  15.0f,  5.0f, 60.0f, 15.0f, 100.0f },
        { "Child",       80.0f,  40.0f, 25.0f,  0.0f, 25.0f,  90.0f },
        { "Giant",      -90.0f, -45.0f,  0.0f, 35.0f,  0.0f, 140.0f },
        { "Robot",        0.0f,  20.0f,  0.0f, 45.0f, 70.0f,  60.0f } } };
    return t;
}

class VoiceCharacter
{
public:
    static constexpr int kMaxCh = 2;
    static constexpr int kMaxOrder = 32;
    static constexpr int kChunk = 32;
    static constexpr int kTiltStages = 7;
    static constexpr int kHintRing = 256;
    static constexpr int kMaxFir = 512;
    static constexpr int kFirStep = 8;
    static constexpr int kTrueEnvIters = 3;
    static constexpr float kLifter = 0.5f;

    struct Hint { bool voiced = false; bool noise = false; float f0Hz = 0.0f; };

    // correlatedNoise: both channels get the same breath noise (lead: a centred vocal stays centred);
    // false: independent noise per channel (stack: the breath is as wide as the stack).
    void prepare (double sampleRate, bool correlatedNoise)
    {
        fs = (sampleRate > 1000.0 && std::isfinite (sampleRate)) ? sampleRate : 44100.0;
        sameNoise = correlatedNoise;
        order = (int) std::lround (fs / 2400.0);
        order = order < 8 ? 8 : (order > kMaxOrder ? kMaxOrder : order);
        hopLen = (int) std::lround (0.005 * fs); if (hopLen < 16) hopLen = 16;
        winLen = (int) std::lround (0.025 * fs); if (winLen < 4 * order) winLen = 4 * order;
        ringSize = 1; while (ringSize < winLen + 4) ringSize <<= 1;
        ring.assign ((size_t) ringSize, 0.0f);
        win.assign ((size_t) winLen, 0.0f);
        frame.assign ((size_t) winLen, 0.0f);
        winEnergy = 0.0;
        for (int i = 0; i < winLen; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos (2.0 * kPiD * ((double) i + 0.5) / (double) winLen);
            win[(size_t) i] = (float) w;
            winEnergy += w * w;
        }
        for (int k = 0; k <= kMaxOrder; ++k)   // Gaussian lag window, 100 Hz
        {
            const double a = 2.0 * kPiD * 100.0 * (double) k / fs;
            lagWin[(size_t) k] = std::exp (-0.5 * a * a);
        }
        // Gender: FFT envelope analysis, minimum-phase FIR of ~6 ms
        nfft = 64; while (nfft < winLen) nfft <<= 1;
        fft.prepare (nfft);
        const size_t nb = (size_t) (nfft / 2 + 1);
        fBuf.assign ((size_t) nfft, 0.0f); fRe.assign (nb, 0.0f); fIm.assign (nb, 0.0f);
        specLog.assign (nb, 0.0f); envLog.assign (nb, 0.0f); ratioLog.assign (nb, 0.0f);
        warpHop = 2 * hopLen;
        firLen = (int) std::lround (0.006 * fs);
        firLen = firLen < 64 ? 64 : (firLen > kMaxFir ? kMaxFir : firLen);
        if (firLen > nfft / 2) firLen = nfft / 2;
        firA.assign ((size_t) firLen, 0.0f); firB.assign ((size_t) firLen, 0.0f); firCur.assign ((size_t) firLen, 0.0f);
        for (auto& h : hist) h.assign ((size_t) (2 * firLen), 0.0f);
        chunkA = 1.0f - (float) std::exp (-(double) kChunk / (0.015 * fs));
        gateOn  = 1.0f / (float) (0.005 * fs);
        gateOff = 1.0f / (float) (0.020 * fs);
        warpRamp = 1.0f / (float) (0.008 * fs);
        f0A = 1.0f - (float) std::exp (-1.0 / (0.004 * fs));
        tailLen = (int) std::lround (0.02 * fs);
        designNoiseHp();
        prepared = true;
        reset();
    }

    void reset() noexcept
    {
        hHead = hTail = 0;
        counter = 0;
        hint = Hint {};
        resetShaping();
    }

    bool isIdle() const noexcept { return idle; }

    // ch: numCh (1 or 2) channel pointers, processed in place. hintNow: what the engine reported for this
    // block, describing the output hintDelay samples after the block's end.
    void process (float* const* ch, int numCh, int n, const CharacterSettings& s, Hint hintNow, int hintDelay) noexcept
    {
        if (! prepared || ch == nullptr || n <= 0) return;
        numCh = numCh < 1 ? 1 : (numCh > kMaxCh ? kMaxCh : numCh);
        pushHint (counter + n + (hintDelay > 0 ? hintDelay : 0), hintNow);

        const float tGender = s.genderSemis();
        const float tTilt   = s.tiltDbPerOct();
        const float tBreath = CharacterSettings::clampf (s.breath, 0.0f, 100.0f) * 0.01f;
        const float tGrit   = CharacterSettings::clampf (s.grit, 0.0f, 100.0f) * 0.01f * CharacterSettings::kGritDepth;
        const float tNasal  = CharacterSettings::clampf (s.nasal, 0.0f, 100.0f) * 0.01f * CharacterSettings::kNasalDb;
        const float tWidth  = numCh == 2 && std::isfinite (s.width) ? CharacterSettings::clampf (s.width, 0.0f, 200.0f) * 0.01f : 1.0f;
        const bool targetNeutral = tGender == 0.0f && tTilt == 0.0f && tBreath == 0.0f && tGrit == 0.0f && tNasal == 0.0f && tWidth == 1.0f;

        if (targetNeutral && idle)
        {
            counter += n;
            while (hHead != hTail && hAt[(size_t) hHead] <= counter) { hint = hVal[(size_t) hHead]; hHead = (hHead + 1) % kHintRing; }
            return;   // bit-exact pass-through
        }
        idle = false;

        for (int start = 0; start < n; start += kChunk)
        {
            const int m = (n - start) < kChunk ? (n - start) : kChunk;
            // ---- smoothed controls and coefficients (per chunk) ----
            gender = approach (gender, tGender, 1.0e-3f);
            tilt   = approach (tilt, tTilt, 1.0e-3f);
            breath = approach (breath, tBreath, 1.0e-4f);
            grit   = approach (grit, tGrit, 1.0e-4f);
            nasal  = approach (nasal, tNasal, 1.0e-3f);
            width  = approach (width, tWidth, 1.0e-4f);
            if (tilt != coefTilt) designTilt (tilt);
            if (nasal != coefNasal) designNasal (nasal);
            const bool doWarp = gender != 0.0f || tGender != 0.0f || warpActive;
            const bool doBreath = breath > 0.0f || tBreath > 0.0f;
            const bool doAnalysis = doWarp || doBreath;

            for (int i = start; i < start + m; ++i)
            {
                while (hHead != hTail && hAt[(size_t) hHead] <= counter) { hint = hVal[(size_t) hHead]; hHead = (hHead + 1) % kHintRing; }
                const bool v = hint.voiced;
                const bool fKnown = v && hint.f0Hz > 20.0f && hint.f0Hz < 0.45f * (float) fs;
                if (fKnown) f0 = f0 > 0.0f ? f0 + (hint.f0Hz - f0) * f0A : hint.f0Hz;
                envV = ramp (envV, v, gateOn, gateOff);
                envG = ramp (envG, fKnown, gateOn, gateOff);
                envW = ramp (envW, ! hint.noise, warpRamp, warpRamp);
                if (f0 > 0.0f)
                {
                    ph0 += (double) f0 / fs; ph0 -= std::floor (ph0);
                    phSub += 0.5 * (double) f0 / fs; phSub -= std::floor (phSub);
                }

                float x[kMaxCh];
                float mono = 0.0f;
                for (int c = 0; c < numCh; ++c) { x[c] = ch[c][i]; if (! std::isfinite (x[c])) x[c] = 0.0f; mono += x[c]; }
                mono /= (float) numCh;
                if (doAnalysis)
                {
                    ring[(size_t) (ringPos & (ringSize - 1))] = mono;
                    ++ringPos;
                    if (++hopPhase >= hopLen) { hopPhase = 0; if (doBreath) analyseLpc(); }
                    if (doWarp && ++warpPhase >= warpHop) { warpPhase = 0; designWarp(); }
                    for (int k = 0; k < order; ++k) kA[(size_t) k] += kAStep[(size_t) k];
                    gA += gAStep;
                }

                // ---- breath: aspiration noise through the voice's envelope ----
                if (doBreath && breath > 0.0f && envV > 0.0f && gA > 0.0f)
                {
                    const float pulse = f0 > 0.0f ? 0.7f + 0.3f * (float) std::cos (2.0 * kPiD * ph0) : 1.0f;
                    const float amp = breath * CharacterSettings::kBreathGain * envV * gA * pulse;
                    const int nn = sameNoise ? 1 : numCh;
                    for (int c = 0; c < nn; ++c)
                    {
                        const float y = noiseVoice (c, amp * white (c));
                        if (sameNoise) { for (int q = 0; q < numCh; ++q) x[q] += y; }
                        else x[c] += y;
                    }
                }

                // ---- gender: formant (envelope) warp, minimum-phase FIR crossfaded over the hop ----
                if (warpActive)
                {
                    if (warpPhase % kFirStep == 0) updateFirCur();
                    for (int c = 0; c < numCh; ++c) x[c] = warpFir (c, x[c]);   // (copies x when the FIR is the identity)
                }

                // ---- grit: AM at f0 / 2 ----
                if (grit > 0.0f && envG > 0.0f)
                {
                    const float am = 1.0f + grit * envG * (float) std::cos (2.0 * kPiD * phSub);
                    for (int c = 0; c < numCh; ++c) x[c] *= am;
                }

                // ---- nasal resonance and tilt (skipped, x copied, once at 0 and their states have drained) ----
                for (int c = 0; c < numCh; ++c)
                {
                    float y = x[c];
                    Biquad& b = peak[(size_t) c];
                    if (coefNasal != 0.0f || b.z1 != 0.0f || b.z2 != 0.0f)
                    {
                        const float o = b.b0 * y + b.z1;
                        b.z1 = b.b1 * y - b.a1 * o + b.z2;
                        b.z2 = b.b2 * y - b.a2 * o;
                        y = o;
                    }
                    for (int k = 0; k < kTiltStages; ++k)
                    {
                        OnePole& f = shelf[(size_t) c][(size_t) k];
                        if (coefTilt == 0.0f && f.z == 0.0f) continue;
                        const float t = f.b0 * y + f.z;
                        f.z = f.b1 * y - f.a1 * t;
                        y = t;
                    }
                    x[c] = y;
                }

                // ---- width (stereo) ----
                if (numCh == 2 && width != 1.0f)
                {
                    const float mid = 0.5f * (x[0] + x[1]), side = 0.5f * (x[0] - x[1]) * width;
                    x[0] = mid + side; x[1] = mid - side;
                }
                for (int c = 0; c < numCh; ++c) ch[c][i] = x[c];
                ++counter;
            }
        }

        // back to neutral: let the filter states decay, then bypass again (bit-exact)
        const bool atNeutral = gender == 0.0f && tilt == 0.0f && breath == 0.0f && grit == 0.0f && nasal == 0.0f && width == 1.0f
                            && ! warpActive;
        if (targetNeutral && atNeutral)
        {
            tailCount += n;
            if (tailCount >= tailLen) resetShaping();
        }
        else tailCount = 0;
    }

    // ---- diagnostics for tests ----
    int lpcOrder() const noexcept { return order; }
    int warpFirLength() const noexcept { return firLen; }

private:
    static constexpr double kPiD = 3.14159265358979323846;
    static constexpr float kPre = 0.9f;   // pre-emphasis (breath LPC)

    struct Biquad { float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0; };
    struct OnePole { float b0 = 1, b1 = 0, a1 = 0, z = 0; };

    float approach (float v, float t, float eps) const noexcept
    {
        const float d = t - v;
        if (std::fabs (d) <= eps) return t;
        return v + d * chunkA;
    }
    static float ramp (float e, bool on, float up, float down) noexcept
    {
        if (on) return e + up >= 1.0f ? 1.0f : e + up;
        return e - down <= 0.0f ? 0.0f : e - down;
    }

    void resetShaping() noexcept
    {
        idle = true;
        tailCount = 0;
        gender = 0.0f; tilt = 0.0f; breath = 0.0f; grit = 0.0f; nasal = 0.0f; width = 1.0f;
        coefTilt = 1.0e9f; coefNasal = 1.0e9f;
        designTilt (0.0f); designNasal (0.0f);
        for (auto& b : peak) { b.z1 = b.z2 = 0.0f; }
        for (auto& row : shelf) for (auto& f : row) f.z = 0.0f;
        for (auto& b : noiseHp) { b.z1 = b.z2 = 0.0f; }
        for (auto& row : latN) row.fill (0.0f);
        deN.fill (0.0f);
        kA.fill (0.0f); kAStep.fill (0.0f);
        gA = 0.0f; gAStep = 0.0f;
        std::fill (ring.begin(), ring.end(), 0.0f);
        ringPos = 0; hopPhase = 0; warpPhase = 0;
        warpActive = false;
        std::fill (firA.begin(), firA.end(), 0.0f); std::fill (firB.begin(), firB.end(), 0.0f);
        std::fill (firCur.begin(), firCur.end(), 0.0f);
        firCurIdentity = true;
        if (! firA.empty()) { firA[0] = 1.0f; firB[0] = 1.0f; firCur[0] = 1.0f; }
        firOld = &firA; firNew = &firB;
        for (auto& h : hist) std::fill (h.begin(), h.end(), 0.0f);
        histPos.fill (0);
        envV = envG = 0.0f; envW = 1.0f; f0 = 0.0f; ph0 = phSub = 0.0;
        rng[0] = 0x12345678u; rng[1] = 0x9E3779B9u;
    }

    void pushHint (int64_t at, Hint h) noexcept
    {
        const int next = (hTail + 1) % kHintRing;
        if (next == hHead)   // full: replace the newest entry
        {
            const int last = (hTail + kHintRing - 1) % kHintRing;
            hAt[(size_t) last] = at; hVal[(size_t) last] = h;
            return;
        }
        hAt[(size_t) hTail] = at; hVal[(size_t) hTail] = h;
        hTail = next;
    }

    float white (int c) noexcept   // uniform, unit variance
    {
        uint32_t& s = rng[(size_t) c];
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        return ((float) (s >> 8) * (1.0f / 16777216.0f) * 2.0f - 1.0f) * 1.7320508f;
    }

    // all-pole lattice 1/A(z) (reflection coefficients k), state b[0..order]
    float synth (std::array<float, kMaxOrder + 1>& b, const std::array<float, kMaxOrder>& k, float e) const noexcept
    {
        float f = e;
        for (int q = order - 1; q >= 0; --q)
        {
            f -= k[(size_t) q] * b[(size_t) q];
            b[(size_t) q + 1] = b[(size_t) q] + k[(size_t) q] * f;
        }
        b[0] = f;
        return f;
    }

    float noiseVoice (int c, float e) noexcept
    {
        float f = synth (latN[(size_t) c], kA, e);
        if (! std::isfinite (f) || std::fabs (f) > 1.0e3f) { latN[(size_t) c].fill (0.0f); f = 0.0f; }
        f += kPre * deN[(size_t) c];                       // de-emphasis: the voice's own envelope
        deN[(size_t) c] = f;
        Biquad& h = noiseHp[(size_t) c];
        const float o = h.b0 * f + h.z1;
        h.z1 = h.b1 * f - h.a1 * o + h.z2;
        h.z2 = h.b2 * f - h.a2 * o;
        return o;
    }

    // The FIR in use: old -> new crossfaded over the warp hop, the taps updated every kFirStep samples.
    void updateFirCur() noexcept
    {
        float a = ((float) warpPhase + 0.5f * (float) kFirStep) / (float) warpHop;
        a = a > 1.0f ? 1.0f : a;
        const float* ho = firOld->data();
        const float* hn = firNew->data();
        float* hc = firCur.data();
        for (int j = 0; j < firLen; ++j) hc[j] = ho[j] + (hn[j] - ho[j]) * a;
        firCurIdentity = hc[0] == 1.0f;
        for (int j = 1; j < firLen && firCurIdentity; ++j) firCurIdentity = hc[j] == 0.0f;
    }

    float warpFir (int c, float x) noexcept
    {
        std::vector<float>& h = hist[(size_t) c];
        const int L = firLen;
        const int p = histPos[(size_t) c];
        h[(size_t) p] = x; h[(size_t) (p + L)] = x;   // mirrored: h[p .. p + L) is the newest-first window
        if (firCurIdentity) { histPos[(size_t) c] = p == 0 ? L - 1 : p - 1; return x; }   // the identity: x exactly
        const float* xs = h.data() + p;               // xs[j] = x[n - j]
        const float* hc = firCur.data();
        float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        int j = 0;
        for (; j + 3 < L; j += 4)
        {
            s0 += hc[j] * xs[j]; s1 += hc[j + 1] * xs[j + 1];
            s2 += hc[j + 2] * xs[j + 2]; s3 += hc[j + 3] * xs[j + 3];
        }
        for (; j < L; ++j) s0 += hc[j] * xs[j];
        histPos[(size_t) c] = p == 0 ? L - 1 : p - 1;
        const float y = (s0 + s1) + (s2 + s3);
        return std::isfinite (y) ? y : 0.0f;
    }

    // Levinson-Durbin on r[0..order]; returns the prediction error (0 if degenerate) and fills k.
    double levinson (const std::array<double, kMaxOrder + 1>& r, std::array<float, kMaxOrder>& kOut) const noexcept
    {
        std::array<double, kMaxOrder + 1> a {}, tmp {};
        a[0] = 1.0;
        kOut.fill (0.0f);
        if (! (r[0] > 0.0)) return 0.0;
        double E = r[0];
        for (int i = 1; i <= order; ++i)
        {
            double acc = r[(size_t) i];
            for (int j = 1; j < i; ++j) acc += a[(size_t) j] * r[(size_t) (i - j)];
            double k = -acc / E;
            k = k < -0.9995 ? -0.9995 : (k > 0.9995 ? 0.9995 : k);
            tmp = a;
            for (int j = 1; j < i; ++j) a[(size_t) j] = tmp[(size_t) j] + k * tmp[(size_t) (i - j)];
            a[(size_t) i] = k;
            kOut[(size_t) (i - 1)] = (float) k;
            E *= (1.0 - k * k);
            if (! (E > 0.0)) return 0.0;
        }
        return E;
    }

    // Every hop (5 ms): the LPC of the newest winLen samples (breath).
    void analyseLpc() noexcept
    {
        const int mask = ringSize - 1;
        {
            float prev = ring[(size_t) ((ringPos - winLen - 1) & mask)];
            for (int i = 0; i < winLen; ++i)
            {
                const float v = ring[(size_t) ((ringPos - winLen + i) & mask)];
                frame[(size_t) i] = (v - kPre * prev) * win[(size_t) i];
                prev = v;
            }
            std::array<double, kMaxOrder + 1> r {};
            for (int k = 0; k <= order; ++k)
            {
                double acc = 0.0;
                for (int i = k; i < winLen; ++i) acc += (double) frame[(size_t) i] * frame[(size_t) (i - k)];
                r[(size_t) k] = acc * lagWin[(size_t) k];
            }
            std::array<float, kMaxOrder> kNew {};
            double gNew = 0.0;
            if (r[0] > 1.0e-10 * (double) winLen)
            {
                r[0] *= 1.0001;   // white-noise correction (-40 dB)
                const double E = levinson (r, kNew);
                gNew = E > 0.0 ? std::sqrt (E / winEnergy) : 0.0;
                if (E <= 0.0) kNew.fill (0.0f);
            }
            const float inv = 1.0f / (float) hopLen;
            for (int k = 0; k < order; ++k) kAStep[(size_t) k] = (kNew[(size_t) k] - kA[(size_t) k]) * inv;
            gAStep = ((float) gNew - gA) * inv;
        }
    }

    // Gender: the envelope ratio E (w / g) / E (w) as a minimum-phase FIR. E = cepstrally smoothed log
    // spectrum of the newest winLen samples (lifter below the pitch period); the ratio is energy-
    // normalised, limited to +-30 dB and turned minimum phase by folding its cepstrum.
    void designWarp() noexcept
    {
        std::swap (firOld, firNew);   // the hop just ended on firNew: it becomes the start of the next fade
        const double g = std::exp2 ((double) gender * (double) envW / 12.0);
        std::vector<float>& h = *firNew;
        if (std::fabs (g - 1.0) < 1.0e-6)
        {
            std::fill (h.begin(), h.end(), 0.0f);
            h[0] = 1.0f;
            const std::vector<float>& o = *firOld;
            bool unity = o[0] == 1.0f;
            for (int j = 1; j < firLen && unity; ++j) unity = o[(size_t) j] == 0.0f;
            warpActive = ! unity;   // keep fading until both are the identity
            return;
        }
        warpActive = true;
        const int mask = ringSize - 1;
        const int N = nfft, nb = N / 2;
        for (int i = 0; i < N; ++i) fBuf[(size_t) i] = 0.0f;
        for (int i = 0; i < winLen; ++i) fBuf[(size_t) i] = ring[(size_t) ((ringPos - winLen + i) & mask)] * win[(size_t) i];
        fft.forwardReal (fBuf.data(), fRe.data(), fIm.data());
        float pMax = 0.0f;
        for (int k = 0; k <= nb; ++k) { const float p = fRe[(size_t) k] * fRe[(size_t) k] + fIm[(size_t) k] * fIm[(size_t) k]; fRe[(size_t) k] = p; pMax = p > pMax ? p : pMax; }
        if (! (pMax > 1.0e-14f) || ! std::isfinite (pMax))   // silence: identity
        {
            std::fill (h.begin(), h.end(), 0.0f);
            h[0] = 1.0f;
            return;
        }
        const float floorP = pMax * 1.0e-8f;
        for (int k = 0; k <= nb; ++k) specLog[(size_t) k] = 0.5f * std::log (fRe[(size_t) k] + floorP);
        // True envelope (Roebel & Rodet): cepstral smoothing, iterated on max (spectrum, envelope), so the
        // envelope rests on the harmonic peaks rather than on their average. Lifter: kLifter x the pitch
        // period (0.8 .. 6 ms), so the harmonic ripple stays out.
        double lif = f0 > 0.0f ? (double) kLifter / (double) f0 : 0.0016;
        lif = lif < 0.0008 ? 0.0008 : (lif > 0.006 ? 0.006 : lif);
        int nc = (int) std::lround (lif * fs); nc = nc < 4 ? 4 : (nc > nb - 1 ? nb - 1 : nc);
        const int q0 = (int) (0.8 * (double) nc);
        const float invN = 1.0f / (float) N;
        for (int k = 0; k <= nb; ++k) envLog[(size_t) k] = specLog[(size_t) k];
        for (int it = 0; it < kTrueEnvIters; ++it)
        {
            for (int k = 0; k <= nb; ++k) { fRe[(size_t) k] = it == 0 ? specLog[(size_t) k] : std::max (specLog[(size_t) k], envLog[(size_t) k]); fIm[(size_t) k] = 0.0f; }
            fft.inverseReal (fRe.data(), fIm.data(), fBuf.data());
            fBuf[0] *= invN;
            for (int q = 1; q < nb; ++q)
            {
                const float w = q < q0 ? invN : (q < nc ? (float) (0.5 + 0.5 * std::cos (kPiD * (double) (q - q0) / (double) (nc - q0))) * invN : 0.0f);
                fBuf[(size_t) q] *= w; fBuf[(size_t) (N - q)] *= w;
            }
            fBuf[(size_t) nb] = 0.0f;
            fft.forwardReal (fBuf.data(), fRe.data(), fIm.data());
            float worst = 0.0f;
            for (int k = 0; k <= nb; ++k)
            {
                envLog[(size_t) k] = fRe[(size_t) k];
                const float d = specLog[(size_t) k] - fRe[(size_t) k];
                worst = d > worst ? d : worst;
            }
            if (worst < 0.12f) break;   // within ~1 dB of every peak
        }
        // warped envelope and the ratio (ln), energy-normalised
        double eIn = 0.0, eOut = 0.0;
        for (int k = 0; k <= nb; ++k)
        {
            double src = (double) k / g;
            if (src > (double) nb) src = (double) nb;
            const int k0 = (int) src;
            const int k1 = k0 < nb ? k0 + 1 : nb;
            const float t = (float) (src - (double) k0);
            const float ew = envLog[(size_t) k0] + (envLog[(size_t) k1] - envLog[(size_t) k0]) * t;
            ratioLog[(size_t) k] = ew - envLog[(size_t) k];
            eIn += std::exp (2.0 * (double) envLog[(size_t) k]);
            eOut += std::exp (2.0 * (double) ew);
        }
        const float norm = (eIn > 0.0 && eOut > 0.0) ? (float) (0.5 * std::log (eIn / eOut)) : 0.0f;
        const float lim = 3.4538776f;   // 30 dB
        for (int k = 0; k <= nb; ++k)
        {
            float r = ratioLog[(size_t) k] + norm;
            r = r > lim ? lim : (r < -lim ? -lim : r);
            fRe[(size_t) k] = r; fIm[(size_t) k] = 0.0f;
        }
        // minimum phase: fold the real cepstrum of ln|R|, exponentiate, back to the time domain
        fft.inverseReal (fRe.data(), fIm.data(), fBuf.data());
        fBuf[0] *= invN;
        for (int q = 1; q < nb; ++q) { fBuf[(size_t) q] *= 2.0f * invN; fBuf[(size_t) (N - q)] = 0.0f; }
        fBuf[(size_t) nb] *= invN;
        fft.forwardReal (fBuf.data(), fRe.data(), fIm.data());
        for (int k = 0; k <= nb; ++k)
        {
            const float mag = std::exp (fRe[(size_t) k]);
            const float ph = fIm[(size_t) k];
            fRe[(size_t) k] = mag * std::cos (ph); fIm[(size_t) k] = mag * std::sin (ph);
        }
        fft.inverseReal (fRe.data(), fIm.data(), fBuf.data());
        const int taper = firLen / 4;
        for (int j = 0; j < firLen; ++j)
        {
            float v = fBuf[(size_t) j] * invN;
            if (j >= firLen - taper) v *= (float) (0.5 + 0.5 * std::cos (kPiD * (double) (j - (firLen - taper) + 1) / (double) (taper + 1)));
            h[(size_t) j] = std::isfinite (v) ? v : (j == 0 ? 1.0f : 0.0f);
        }
    }

    void designTilt (float dbPerOct) noexcept
    {
        coefTilt = dbPerOct;
        // stage k at fc = 125 * 2^k Hz: 0 dB at fc, -dB/2 below, +dB/2 above (dB = dbPerOct, 1 octave spacing)
        const double A = std::pow (10.0, (double) dbPerOct / 20.0);
        const double sA = std::sqrt (A);
        const double w1k = 2.0 * kPiD * 1000.0 / fs;
        double g1k = 1.0;   // the cascade's gain at 1 kHz (bilinear warping near Nyquist moves it off 0 dB)
        for (int k = 0; k < kTiltStages; ++k)
        {
            double fc = 125.0 * std::pow (2.0, (double) k);
            if (fc > 0.30 * fs) fc = 0.30 * fs;
            double fz = fc / sA, fp = fc * sA;
            if (fz > 0.45 * fs) fz = 0.45 * fs;
            if (fp > 0.45 * fs) fp = 0.45 * fs;
            const double wz = std::tan (kPiD * fz / fs), wp = std::tan (kPiD * fp / fs);
            const double den = 1.0 + wp;
            double b0 = sA * (1.0 + wz) / den, b1 = sA * (wz - 1.0) / den;
            const double a1 = (wp - 1.0) / den;
            double a1c = a1;
            if (dbPerOct == 0.0f) { b0 = 1.0; b1 = 0.0; a1c = 0.0; }   // exact identity (see designNasal)
            else
            {
                const double nr = b0 + b1 * std::cos (w1k), ni = -b1 * std::sin (w1k);
                const double dr = 1.0 + a1 * std::cos (w1k), di = -a1 * std::sin (w1k);
                g1k *= std::sqrt ((nr * nr + ni * ni) / (dr * dr + di * di));
            }
            for (int c = 0; c < kMaxCh; ++c)
            {
                OnePole& f = shelf[(size_t) c][(size_t) k];
                f.b0 = (float) b0; f.b1 = (float) b1; f.a1 = (float) a1c;
            }
        }
        if (dbPerOct != 0.0f && g1k > 0.0)
            for (int c = 0; c < kMaxCh; ++c)
            {
                OnePole& f = shelf[(size_t) c][0];
                f.b0 = (float) (f.b0 / g1k); f.b1 = (float) (f.b1 / g1k);
            }
    }

    void designNasal (float db) noexcept
    {
        coefNasal = db;
        if (db == 0.0f)
        {   // exactly the identity: a peak of 0 dB as b == a cancels only if b1 * y - a1 * o rounds to 0,
            // which a fused multiply-add (e.g. Apple clang on arm64) does not guarantee
            for (auto& b : peak) { b.b0 = 1.0f; b.b1 = b.b2 = b.a1 = b.a2 = 0.0f; }
            return;
        }
        const double A = std::pow (10.0, (double) db / 40.0);
        double f = CharacterSettings::kNasalHz; if (f > 0.4 * fs) f = 0.4 * fs;
        const double w0 = 2.0 * kPiD * f / fs, cw = std::cos (w0), alpha = std::sin (w0) / (2.0 * (double) CharacterSettings::kNasalQ);
        const double a0 = 1.0 + alpha / A;
        for (auto& b : peak)
        {
            b.b0 = (float) ((1.0 + alpha * A) / a0);
            b.b1 = (float) (-2.0 * cw / a0);
            b.b2 = (float) ((1.0 - alpha * A) / a0);
            b.a1 = (float) (-2.0 * cw / a0);
            b.a2 = (float) ((1.0 - alpha / A) / a0);
        }
    }

    void designNoiseHp()
    {
        const double f = 1200.0 < 0.4 * fs ? 1200.0 : 0.4 * fs;
        const double w0 = 2.0 * kPiD * f / fs, cw = std::cos (w0), alpha = std::sin (w0) / (2.0 * 0.7071);
        const double a0 = 1.0 + alpha;
        for (auto& b : noiseHp)
        {
            b.b0 = (float) ((1.0 + cw) * 0.5 / a0);
            b.b1 = (float) (-(1.0 + cw) / a0);
            b.b2 = (float) ((1.0 + cw) * 0.5 / a0);
            b.a1 = (float) (-2.0 * cw / a0);
            b.a2 = (float) ((1.0 - alpha) / a0);
        }
    }

    bool prepared = false, sameNoise = true, idle = true;
    double fs = 48000.0;
    int order = 20, hopLen = 240, winLen = 1200, ringSize = 2048, tailLen = 4800, tailCount = 0;
    std::vector<float> ring, win, frame;
    double winEnergy = 1.0;
    std::array<double, kMaxOrder + 1> lagWin {};
    int64_t ringPos = 0, counter = 0;
    int hopPhase = 0;
    float chunkA = 0.1f, gateOn = 0.004f, gateOff = 0.001f, warpRamp = 0.003f, f0A = 0.005f;

    // smoothed controls (gender st, tilt dB/oct, breath 0..1, grit AM depth, nasal dB, width factor)
    float gender = 0.0f, tilt = 0.0f, breath = 0.0f, grit = 0.0f, nasal = 0.0f, width = 1.0f;
    float coefTilt = 1.0e9f, coefNasal = 1.0e9f;
    std::array<Biquad, kMaxCh> peak {}, noiseHp {};
    std::array<std::array<OnePole, kTiltStages>, kMaxCh> shelf {};
    std::array<std::array<float, kMaxOrder + 1>, kMaxCh> latN {};
    std::array<float, kMaxCh> deN {};
    std::array<float, kMaxOrder> kA {}, kAStep {};
    float gA = 0.0f, gAStep = 0.0f;
    std::array<uint32_t, kMaxCh> rng { { 0x12345678u, 0x9E3779B9u } };

    // Gender warp
    FFT fft;
    int nfft = 2048, firLen = 288, warpHop = 480, warpPhase = 0;
    std::array<int, kMaxCh> histPos {};
    bool warpActive = false;
    bool firCurIdentity = true;   // firCur is exactly { 1, 0, 0, ... }
    std::vector<float> fBuf, fRe, fIm, specLog, envLog, ratioLog, firA, firB, firCur;
    std::vector<float>* firOld = &firA;
    std::vector<float>* firNew = &firB;
    std::array<std::vector<float>, kMaxCh> hist;

    // voicing / f0
    std::array<int64_t, kHintRing> hAt {};
    std::array<Hint, kHintRing> hVal {};
    int hHead = 0, hTail = 0;
    Hint hint;
    float envV = 0.0f, envG = 0.0f, envW = 1.0f, f0 = 0.0f;
    double ph0 = 0.0, phSub = 0.0;
};

// ---- helpers shared by the plugin's live path, preview and offline renders -------------------------
// Voicing / output-pitch hint from an engine after its process() call: voiced when the newest frame
// has a detected pitch and is not classified as breath / sibilant; f0 = the first voice's target pitch
// plus transpose (the pitch the engine outputs).
inline VoiceCharacter::Hint characterHint (const TunerEngine& e, float transposeSemis, float a4) noexcept
{
    VoiceCharacter::Hint h;
    h.noise = e.noiseClass() != 0;
    float det[16], tgt[16];
    const int n = e.getDetected (det, tgt, 16);
    if (n < 1 || ! std::isfinite (det[0]) || h.noise) return h;
    h.voiced = true;
    const float t = std::isfinite (tgt[0]) ? tgt[0] : det[0];
    const float tr = std::isfinite (transposeSemis) ? transposeSemis : 0.0f;
    h.f0Hz = midiToHz (t + tr, a4 > 1.0f ? a4 : 440.0f);
    if (! std::isfinite (h.f0Hz)) h.f0Hz = 0.0f;
    return h;
}

// Samples between the end of a block and the output that the engine's newest analysis frame describes:
// MonoTuner analyses up to the newest input (centre ~6 ms back), PolyTuner a window of its latency + 1.
inline int characterHintDelay (int engineLatency, bool monoEngine, double sampleRate) noexcept
{
    if (engineLatency <= 0) return 0;
    if (! monoEngine) return engineLatency / 2;
    const int d = engineLatency - (int) std::lround (0.006 * sampleRate);
    return d > 0 ? d : 0;
}

} // namespace polytune
