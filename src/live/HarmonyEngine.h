#pragma once
// =====================================================================================
//  PolyTune - HarmonyEngine
//  Real-time harmonies and doubles from one lead vocal, plain C++17, no dependencies besides
//  TunerParams.h. Stereo output (the harmony bus), mixed under the lead by the plugin.
//
//  One analysis for all voices:
//    input (mono lead, pre-delayed so the bus lines up with the lead engine's latency)
//      -> 8th-order Butterworth LP + decimation to ~12 kHz -> YIN every ~4 ms (first dip,
//         parabolic) -> period, voiced flag, note centre (one-pole, 60 ms) and the lead's scale
//         note (nearest allowed pitch class, 0.7 st hysteresis).
//    Every analysis frame stores, for every voice, the pitch shift to apply (semitones) and the
//    voice gain (gate envelope x level), with a time stamp; the synthesis looks frames up by the
//    input time a grain reads (as in MonoTuner).
//
//  Up to 12 synthesis voices share the input ring and that frame history: 4 harmony voices and
//  8 doubles. Each is a streaming TD-PSOLA shifter (whole-period grains, two-sided Hann windows,
//  formants preserved because grains are not resampled; a voice's formant variation reads its
//  grains at speed g = 2^(semis/12)). Voices that are silent stop creating grains (no CPU).
//
//  Harmony voices (TunerParams-independent targets, computed per frame):
//    * source Scale (C2): voice k sounds intervalNote (leadNote, interval[k]): diatonic when the
//      key has 7 notes (counted in scale steps), otherwise the nominal interval snapped to the key.
//      Octaves are exact. With MIDI notes held, the result snaps to the nearest held chord tone
//      on the same side of the lead (chord-aware).
//    * source MIDI (C1): the held MIDI notes (lowest first) are voices 1..4, at exactly those
//      pitches; note on / off opens / closes the voice gate (attack 10 ms, release 50 ms).
//    The output pitch of a harmony voice = its note + (lead pitch - lead centre), i.e. in tune but
//    carrying the singer's vibrato. Harmony voices are gated off on unvoiced input.
//  Doubles (C3): voice i < count sounds the lead at its own pitch with a fixed random detune
//    (+-(2 + 13 (1 - tightness)) cents), a delay (3 + U(0,1) (2 + 28 (1 - tightness)) ms), a slow
//    pitch / delay drift and a formant offset (0.3..0.6 (1 - tightness) st); pans spread evenly over
//    +-spread. Doubles also carry the unvoiced parts (consonants), unshifted.
//  Stack Humanize (C4, 0..1): every voice gets its own slow random pitch drift (+-15 cents at 1),
//    timing offset (up to 20 ms) with drift (+-5 ms) and formant offset (0.5..0.8 st, random sign,
//    plus a +-0.2 st drift).
//  Per voice: level (dB) and pan (-1..1, constant power). All randomness is deterministic per voice.
//  CHARACTER (F4) "Stack" set: formantShiftSemis (Stack Gender) is added to every voice's formant offset
//    (voiced grains), and grit (Stack Grit, 0..1) multiplies each voice by 1 + 0.8 grit e cos (2 pi f/2 t),
//    f = that voice's own output pitch (P / r of the grain being played), e = a 6 ms envelope that is 1 on
//    voiced grains, so every harmony / double gets subharmonics at its own f0 / 2 (the plugin does the rest
//    of the stack's character on the bus with VoiceCharacter). Both are skipped entirely at 0.
//
//  Latency: the bus is aligned with the lead: setLeadLatency (L) sets the internal PSOLA latency to
//  min (L, 22 ms) and pre-delays the input by the rest, so latencySamples() == L.
//  Real-time: everything is allocated in prepare(); process() does not allocate or lock.
// =====================================================================================

#include "../dsp/TunerParams.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace polytune {

struct HarmonyParams
{
    static constexpr int kHarm = 4;
    int   source = 0;                                // 0 = scale intervals, 1 = MIDI notes
    std::array<int, kHarm>   interval { 0, 0, 0, 0 }; // index into HarmonyEngine::intervals() (0 = off)
    std::array<float, kHarm> levelDb { 0.0f, 0.0f, 0.0f, 0.0f };
    std::array<float, kHarm> pan { -0.5f, 0.5f, -0.25f, 0.25f };   // -1 (left) .. +1 (right)
    int   doubles = 0;                               // 0..8
    float doubleSpread = 0.7f;                       // 0..1
    float doubleTightness = 0.7f;                    // 0..1
    float doubleLevelDb = -6.0f;
    float humanize = 0.0f;                           // 0..1 (Stack Humanize)
    std::array<bool, 12> scaleMask { true, true, true, true, true, true, true, true, true, true, true, true };
    std::array<bool, 128> midiHeld {};
    float referenceA4 = 440.0f;
    float minFreqHz = 60.0f, maxFreqHz = 1200.0f;
    float sensitivity = 0.5f;
    int   soloVoice = -1;                            // tests / diagnostics: only this voice sounds (-1 = all)
    // CHARACTER (F4) "Stack" set (0 = off, the output is then exactly as without them)
    float formantShiftSemis = 0.0f;                  // Stack Gender: formant shift of every voice (-12..+12 st)
    float grit = 0.0f;                               // Stack Grit 0..1: f0/2 roughness per voice

    bool anyVoice() const noexcept
    {
        if (doubles > 0 || source == 1) return true;
        for (int i : interval) if (i != 0) return true;
        return false;
    }
};

class HarmonyEngine
{
public:
    static constexpr int kHarm = HarmonyParams::kHarm;
    static constexpr int kMaxDoubles = 8;
    static constexpr int kVoices = kHarm + kMaxDoubles;
    static constexpr double kStudioLatencyMs = 22.0;
    static constexpr double kHopMs = 4.0;

    struct Interval { const char* name; int degrees; int semis; };
    static const std::array<Interval, 16>& intervals()
    {
        static const std::array<Interval, 16> t { {
            { "Off", 0, 0 },     { "-2 Oct", -14, -24 }, { "-Oct", -7, -12 }, { "-6th", -5, -9 },
            { "-5th", -4, -7 },  { "-4th", -3, -5 },     { "-3rd", -2, -4 },  { "-2nd", -1, -2 },
            { "+2nd", 1, 2 },    { "+3rd", 2, 4 },       { "+4th", 3, 5 },    { "+5th", 4, 7 },
            { "+6th", 5, 9 },    { "+7th", 6, 11 },      { "+Oct", 7, 12 },   { "+2 Oct", 14, 24 } } };
        return t;
    }

    // Harmony note for a lead note (MIDI, integer) and an interval index. mask: allowed pitch classes;
    // chord: held chord pitch classes (all false = no chord). Returns -1000 for "off".
    static int intervalNote (int lead, int idx, const std::array<bool, 12>& mask, const std::array<bool, 12>& chord) noexcept
    {
        const auto& tab = intervals();
        if (idx <= 0 || idx >= (int) tab.size()) return -1000;
        const Interval iv = tab[(size_t) idx];
        int n = lead + iv.semis;
        const bool octave = iv.degrees % 7 == 0;
        int count = 0;
        for (bool b : mask) if (b) ++count;
        if (! octave)
        {
            if (count == 7 && mask[(size_t) pc (lead)])
            {
                // walk the scale degrees
                int m = lead, left = iv.degrees > 0 ? iv.degrees : -iv.degrees;
                const int dir = iv.degrees > 0 ? 1 : -1;
                while (left > 0) { m += dir; if (mask[(size_t) pc (m)]) --left; }
                n = m;
            }
            else if (count > 0 && ! mask[(size_t) pc (n)])
            {
                // nominal interval snapped to the key (prefer the side away from the lead)
                const int dir = iv.semis > 0 ? 1 : -1;
                for (int d = 1; d <= 6; ++d)
                {
                    if (mask[(size_t) pc (n + dir * d)]) { n += dir * d; break; }
                    if (mask[(size_t) pc (n - dir * d)] && (n - dir * d - lead) * dir > 0) { n -= dir * d; break; }
                }
            }
        }
        bool anyChord = false;
        for (bool b : chord) anyChord = anyChord || b;
        if (anyChord && ! octave)
        {
            const int dir = iv.semis > 0 ? 1 : -1;
            for (int d = 0; d <= 6; ++d)
            {
                const int c1 = n - dir * d, c2 = n + dir * d;   // toward the lead first, then away
                if (chord[(size_t) pc (c1)] && (c1 - lead) * dir > 0) { n = c1; break; }
                if (chord[(size_t) pc (c2)] && (c2 - lead) * dir > 0) { n = c2; break; }
            }
        }
        return n;
    }

    // ---------------------------------------------------------------------------------
    // maxLeadLatency: the largest lead latency setLeadLatency() will be given (samples).
    void prepare (double sampleRate, int maxBlockSize, int maxLeadLatency)
    {
        (void) maxBlockSize;
        fs = (sampleRate > 1000.0 && std::isfinite (sampleRate)) ? sampleRate : 44100.0;
        D = (int) std::lround (fs / 12000.0); if (D < 1) D = 1;
        fsd = fs / (double) D;
        hopDec = (int) std::lround (kHopMs * 0.001 * fsd); if (hopDec < 1) hopDec = 1;
        hop = hopDec * D;
        hopSec = (float) ((double) hop / fs);
        studioLatency = (int) std::lround (kStudioLatencyMs * 0.001 * fs);
        maxPeriod = fs / 50.0;
        maxExtra = (int) std::ceil (0.060 * fs);     // doubles delay + humanize timing
        tauMaxAlloc = (int) std::ceil (fsd / 50.0) + 2;
        W = (int) std::ceil (0.012 * fsd);
        if (W < (tauMaxAlloc + 1) / 2) W = (tauMaxAlloc + 1) / 2;

        inSize  = nextPow2 (studioLatency + maxExtra + 4 * (int) std::ceil (maxPeriod) + 2048);
        olaSize = nextPow2 (4 * (int) std::ceil (maxPeriod) + 2048);
        decSize = nextPow2 (W + tauMaxAlloc + 64);
        preSize = nextPow2 ((maxLeadLatency > 0 ? maxLeadLatency : 0) + 8);

        inBuf.assign ((size_t) inSize, 0.0f);
        decBuf.assign ((size_t) decSize, 0.0f);
        preBuf.assign ((size_t) preSize, 0.0f);
        yinX.assign ((size_t) (W + tauMaxAlloc + 8), 0.0f);
        yinD.assign ((size_t) (tauMaxAlloc + 8), 0.0f);
        yinC.assign ((size_t) (tauMaxAlloc + 8), 1.0f);
        frames.assign ((size_t) kFrameRing, Frame {});
        for (auto& v : voices)
        {
            v.ola.assign ((size_t) olaSize, 0.0f);
            v.wsum.assign ((size_t) olaSize, 0.0f);
        }
        designFilter();
        gritA = 1.0f - (float) std::exp (-1.0 / (0.020 * fs));   // CHARACTER Stack Grit smoothing / voicing envelope
        gEnvA = 1.0f - (float) std::exp (-1.0 / (0.006 * fs));
        prepared = true;
        leadLatency = -1;
        setLeadLatency (studioLatency);
        reset();
    }

    void reset()
    {
        std::fill (inBuf.begin(), inBuf.end(), 0.0f);
        std::fill (decBuf.begin(), decBuf.end(), 0.0f);
        std::fill (preBuf.begin(), preBuf.end(), 0.0f);
        for (auto& b : biq) b.z1 = b.z2 = 0.0;
        n = 0; decCount = 0; decPhase = 0; hopPhase = 0; preW = 0;
        frameCount = 0; lastTc = -1.0e18;
        voiced = false; unvoicedRun = 0; period = 0.0; det = 0.0f; centre = 0.0f;
        haveLead = false; leadNote = 0;
        gritSm = 0.0f;   // CHARACTER Stack Grit
        for (int i = 0; i < kVoices; ++i)
        {
            Voice& v = voices[(size_t) i];
            std::fill (v.ola.begin(), v.ola.end(), 0.0f);
            std::fill (v.wsum.begin(), v.wsum.end(), 0.0f);
            v.running = false; v.env = 0.0f; v.shift = 0.0f; v.hasNote = false;
            v.rng = 0x9E3779B9u * (uint32_t) (i + 1) + 12345u;
            v.u1 = rnd (v.rng); v.u2 = rnd (v.rng); v.u3 = rnd (v.rng); v.u4 = 0.5f + 0.5f * rnd (v.rng);
            v.pitchWalk.reset (rnd (v.rng)); v.timeWalk.reset (rnd (v.rng)); v.fmtWalk.reset (rnd (v.rng));
            v.delayNow = 0.0;
            v.gainL = v.gainR = 0.0f;
            v.gF0 = 0.0f; v.gVoiced = false; v.gEnv = 0.0f; v.gPh = 0.0;   // CHARACTER: Stack Grit
            guiPitch[(size_t) i].store (std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
        }
    }

    // Lead engine latency (samples). The bus is delayed to match it exactly.
    void setLeadLatency (int samples)
    {
        if (samples < 0) samples = 0;
        if (samples > preSize - 4 + studioLatency) samples = preSize - 4 + studioLatency;
        const int own = samples < studioLatency ? samples : studioLatency;
        const int ownClamped = own < 8 ? 8 : own;
        const int pre = samples - ownClamped;
        if (samples == leadLatency && ownClamped == latency && pre == preDelay) return;
        leadLatency = samples;
        latency = ownClamped;
        preDelay = pre < 0 ? 0 : pre;
        reserveHalf = latency < studioLatency;
        passPeriod = std::round (0.005 * fs);
        { const double cap = std::floor (((double) latency - 6.0) * 0.5); if (passPeriod > cap) passPeriod = cap > 8.0 ? cap : 8.0; }
        if (prepared) reset();
    }

    int latencySamples() const noexcept { return latency + preDelay; }

    // in: mono lead input (numSamples). outL / outR: the harmony bus (overwritten).
    void process (const float* in, float* outL, float* outR, int numSamples, const HarmonyParams& p)
    {
        if (! prepared || outL == nullptr || outR == nullptr) return;
        cacheParams (p);
        // CHARACTER (F4) Stack Grit: smoothed depth, skipped entirely while 0
        const float gritTgt = kGritDepth * clampf (finiteOr (p.grit, 0.0f), 0.0f, 1.0f);
        const bool gritOn = gritTgt > 0.0f || gritSm > 0.0f;
        const int64_t inMask = inSize - 1, decMask = decSize - 1, olaMask = olaSize - 1;
        const int preMask = preSize - 1;
        for (int i = 0; i < numSamples; ++i)
        {
            float x = in != nullptr ? in[i] : 0.0f;
            if (! std::isfinite (x)) x = 0.0f;
            x = x < -64.0f ? -64.0f : (x > 64.0f ? 64.0f : x);
            if (preDelay > 0)
            {
                preBuf[(size_t) (preW & preMask)] = x;
                x = preBuf[(size_t) ((preW - preDelay) & preMask)];
                ++preW;
            }
            inBuf[(size_t) (n & inMask)] = x;
            double y = x;
            for (auto& b : biq) y = b.process (y);
            if (std::fabs (y) < 1.0e-30) y = 0.0;
            if (++decPhase >= D) { decPhase = 0; decBuf[(size_t) (decCount & decMask)] = (float) y; ++decCount; }
            if (++hopPhase >= hop) { hopPhase = 0; analyse (p); }

            float l = 0.0f, r = 0.0f;
            for (int v = 0; v < kVoices; ++v)
            {
                Voice& V = voices[(size_t) v];
                if (! V.running) continue;
                while (n >= V.nextCreate) createGrain (V, v);
                const size_t oi = (size_t) (n & olaMask);
                const float w = V.wsum[oi];
                float o = V.ola[oi] / (w > 0.5f ? w : 0.5f);
                V.ola[oi] = 0.0f; V.wsum[oi] = 0.0f;
                if (gritOn) o *= gritMod (V);
                l += o * V.gainL; r += o * V.gainR;
                if (V.stopAt >= 0 && n >= V.stopAt) V.running = false;
            }
            outL[i] = l; outR[i] = r;
            if (gritOn) gritSm += (gritTgt - gritSm) * gritA;
            ++n;
        }
        if (gritTgt == 0.0f && gritSm < 1.0e-5f) gritSm = 0.0f;
    }

    // GUI: current output pitch (MIDI) of a voice, NaN when silent.
    float voicePitch (int v) const noexcept
    {
        return v >= 0 && v < kVoices ? guiPitch[(size_t) v].load (std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
    }
    int  decimation() const noexcept { return D; }
    // CHARACTER (F4): the newest analysis frame found the lead voiced, and how many samples after the end of
    // the block the bus plays the audio that frame describes (for the stack's breath gating).
    bool leadVoiced() const noexcept { return voiced && period > 1.0; }
    int  voicingDelay() const noexcept
    {
        const int d = latency - (int) std::lround (0.5 * ((double) W * D + period));
        return d > 0 ? d : 0;
    }

private:
    static int nextPow2 (int v) { int p = 1; while (p < v) p <<= 1; return p; }
    static int pc (int m) noexcept { return ((m % 12) + 12) % 12; }
    static float rnd (uint32_t& s) noexcept   // -1..1
    {
        s = s * 1664525u + 1013904223u;
        return (float) ((s >> 8) & 0xFFFFu) / 32767.5f - 1.0f;
    }

    struct Walk   // smooth random walk in -1..1: new target every 150 ms, one-pole 200 ms
    {
        float v = 0.0f, tgt = 0.0f, clock = 0.0f;
        void reset (float start) noexcept { v = tgt = start; clock = 0.0f; }
        float step (float dt, uint32_t& rng) noexcept
        {
            clock += dt;
            if (clock >= 0.15f) { clock -= 0.15f; tgt = rnd (rng); }
            const float a = std::exp (-dt / 0.2f);
            v = a * v + (1.0f - a) * tgt;
            return v;
        }
    };

    struct Biquad
    {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        inline double process (double x) { const double yv = b0 * x + z1; z1 = b1 * x - a1 * yv + z2; z2 = b2 * x - a2 * yv; return yv; }
    };

    struct Frame
    {
        double tc = 0.0;
        float period = 0.0f;
        bool voiced = false;
        std::array<float, kVoices> shift {};
        std::array<float, kVoices> gain {};
        std::array<float, kVoices> fmt {};   // formant offset (semitones)
    };

    struct Voice
    {
        std::vector<float> ola, wsum;
        bool running = false, hasNote = false, prevActive = false;
        int64_t nextCreate = 0, stopAt = -1;
        double sPrev = 0.0, sNext = 0.0, aPrev = 0.0, prevHR = 1.0, delayNow = 0.0;
        float env = 0.0f, shift = 0.0f, gainL = 0.0f, gainR = 0.0f;
        uint32_t rng = 1u;
        float u1 = 0.0f, u2 = 0.0f, u3 = 0.0f, u4 = 0.5f;   // fixed per-voice random numbers
        Walk pitchWalk, timeWalk, fmtWalk;
        float gF0 = 0.0f, gEnv = 0.0f;   // CHARACTER Stack Grit: output f0 of the grain played (cycles / sample), envelope
        bool gVoiced = false;
        double gPh = 0.0;                // phase of f0 / 2 (cycles)
    };

    static constexpr float kGritDepth = 0.8f;   // AM depth at Stack Grit 1 (same as VoiceCharacter's kGritDepth)
    float gritMod (Voice& V) noexcept
    {
        V.gEnv += ((V.gVoiced ? 1.0f : 0.0f) - V.gEnv) * gEnvA;
        V.gPh += 0.5 * (double) V.gF0; V.gPh -= std::floor (V.gPh);
        return 1.0f + gritSm * V.gEnv * (float) std::cos (6.283185307179586 * V.gPh);
    }

    static constexpr int kFrameRing = 256;

    void designFilter()
    {
        const double fcA = 0.33 * fsd, fcB = 0.45 * fs;
        const double fc = fcA < fcB ? fcA : fcB;
        static const double Q[4] = { 0.50979558, 0.60134489, 0.89997622, 2.56291545 };
        const double w0 = 2.0 * 3.14159265358979323846 * fc / fs;
        const double cw = std::cos (w0), sw = std::sin (w0);
        for (int k = 0; k < 4; ++k)
        {
            const double alpha = sw / (2.0 * Q[k]);
            const double a0 = 1.0 + alpha;
            biq[(size_t) k].b0 = (1.0 - cw) * 0.5 / a0;
            biq[(size_t) k].b1 = (1.0 - cw) / a0;
            biq[(size_t) k].b2 = (1.0 - cw) * 0.5 / a0;
            biq[(size_t) k].a1 = -2.0 * cw / a0;
            biq[(size_t) k].a2 = (1.0 - alpha) / a0;
        }
    }

    static float clampf (float v, float lo, float hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); }
    static float finiteOr (float v, float d) noexcept { return std::isfinite (v) ? v : d; }

    void cacheParams (const HarmonyParams& p)
    {
        const int nd = p.doubles < 0 ? 0 : (p.doubles > kMaxDoubles ? kMaxDoubles : p.doubles);
        const float spread = clampf (finiteOr (p.doubleSpread, 0.0f), 0.0f, 1.0f);
        for (int v = 0; v < kVoices; ++v)
        {
            float pan = 0.0f;
            if (v < kHarm) pan = clampf (finiteOr (p.pan[(size_t) v], 0.0f), -1.0f, 1.0f);
            else
            {
                const int i = v - kHarm;
                if (nd >= 2 && i < nd)
                {
                    // evenly over +-spread, alternating sides outermost first: L, R, L, R ...
                    const int k = (i % 2 == 0) ? i / 2 : nd - 1 - i / 2;
                    pan = spread * (-1.0f + 2.0f * (float) k / (float) (nd - 1));
                }
            }
            const float th = (pan + 1.0f) * 0.25f * 3.14159265f;
            Voice& V = voices[(size_t) v];
            const bool solo = p.soloVoice < 0 || p.soloVoice == v;
            V.gainL = solo ? std::cos (th) : 0.0f;   // constant power, -3 dB each side at the centre
            V.gainR = solo ? std::sin (th) : 0.0f;
        }
    }

    // ---------------------------------------------------------------------------------
    void analyse (const HarmonyParams& p)
    {
        const float minF = clampf (finiteOr (p.minFreqHz, 60.0f), 50.0f, 800.0f);
        const float maxLimit = (float) (fsd * 0.25);
        float maxF = clampf (finiteOr (p.maxFreqHz, 1200.0f), minF * 1.5f, 2000.0f);
        if (maxF > maxLimit) maxF = maxLimit;
        int tauMax = (int) std::ceil (fsd / (double) minF);
        if (tauMax > tauMaxAlloc - 2) tauMax = tauMaxAlloc - 2;
        int tauMin = (int) std::floor (fsd / (double) maxF);
        if (tauMin < 2) tauMin = 2;
        const int N = W + tauMax + 1;
        const float sens = clampf (finiteOr (p.sensitivity, 0.5f), 0.0f, 1.0f);

        bool raw = false;
        double newPeriod = 0.0;
        if (decCount >= (int64_t) N)
        {
            const int64_t decMask = decSize - 1;
            const int64_t start = decCount - N;
            for (int i = 0; i < N; ++i) yinX[(size_t) i] = decBuf[(size_t) ((start + i) & decMask)];
            const float* xe = yinX.data() + (N - W);
            double e = 0.0;
            for (int j = 0; j < W; ++j) e += (double) xe[j] * xe[j];
            const double rmsv = std::sqrt (e / (double) W);
            const double gate = std::pow (10.0, (-30.0 - 45.0 * (double) sens) / 20.0);
            float thr = 0.05f + 0.25f * sens;
            if (voiced) thr = thr * 1.5f < 0.5f ? thr * 1.5f : 0.5f;
            if (rmsv > gate)
            {
                for (int tau = 1; tau <= tauMax; ++tau)
                {
                    const float* xl = xe - tau;
                    float s = 0.0f;
                    for (int j = 0; j < W; ++j) { const float df = xe[j] - xl[j]; s += df * df; }
                    yinD[(size_t) tau] = s;
                }
                double run = 0.0;
                for (int tau = 1; tau <= tauMax; ++tau)
                {
                    run += yinD[(size_t) tau];
                    yinC[(size_t) tau] = run > 0.0 ? (float) (yinD[(size_t) tau] * (double) tau / run) : 1.0f;
                }
                int best = -1;
                for (int tau = tauMin; tau <= tauMax; ++tau)
                    if (yinC[(size_t) tau] < thr)
                    {
                        while (tau + 1 <= tauMax && yinC[(size_t) (tau + 1)] < yinC[(size_t) tau]) ++tau;
                        best = tau; break;
                    }
                if (best > 1 && best < tauMax)
                {
                    double tf = best;
                    const double a = yinD[(size_t) (best - 1)], b = yinD[(size_t) best], c = yinD[(size_t) (best + 1)];
                    const double den = a - 2.0 * b + c;
                    if (den > 0.0) { double off = 0.5 * (a - c) / den; off = off < -1.0 ? -1.0 : (off > 1.0 ? 1.0 : off); tf += off; }
                    newPeriod = tf * (double) D;
                    raw = std::isfinite (newPeriod) && newPeriod >= 2.0 && newPeriod <= maxPeriod;
                }
            }
        }
        if (raw) { voiced = true; unvoicedRun = 0; period = newPeriod; }
        else if (voiced && ++unvoicedRun >= 2) voiced = false;

        const float a4 = p.referenceA4 > 1.0f ? p.referenceA4 : 440.0f;
        if (raw)
        {
            const float m = hzToMidi ((float) (fs / period), a4);
            const bool jump = ! haveLead || std::fabs (m - det) > 0.6f;
            det = m;
            const float ca = std::exp (-hopSec / 0.06f);
            centre = jump ? m : ca * centre + (1.0f - ca) * m;
            // lead note: nearest allowed pitch class, with hysteresis
            if (! haveLead || std::fabs (centre - (float) leadNote) > 0.7f || ! p.scaleMask[(size_t) pc (leadNote)])
            {
                int best = (int) std::lround (centre);
                float bd = 1.0e9f;
                for (int k = (int) std::lround (centre) - 6; k <= (int) std::lround (centre) + 6; ++k)
                    if (p.scaleMask[(size_t) pc (k)] && std::fabs ((float) k - centre) < bd) { bd = std::fabs ((float) k - centre); best = k; }
                leadNote = best;
                haveLead = true;
            }
        }
        else if (! voiced) haveLead = false;

        // chord pitch classes (scale source, chord-aware) / held notes (MIDI source)
        std::array<bool, 12> chord {};
        int held[kHarm]; int nHeld = 0;
        for (int k = 0; k < 128; ++k)
            if (p.midiHeld[(size_t) k])
            {
                chord[(size_t) pc (k)] = true;
                if (nHeld < kHarm) held[nHeld++] = k;
            }

        const float hum = clampf (finiteOr (p.humanize, 0.0f), 0.0f, 1.0f);
        const float stackFmt = clampf (finiteOr (p.formantShiftSemis, 0.0f), -12.0f, 12.0f);   // CHARACTER: Stack Gender
        const float tight = clampf (finiteOr (p.doubleTightness, 0.7f), 0.0f, 1.0f);
        const int nd = p.doubles < 0 ? 0 : (p.doubles > kMaxDoubles ? kMaxDoubles : p.doubles);
        const float att = 1.0f - std::exp (-hopSec / 0.010f), rel = 1.0f - std::exp (-hopSec / 0.030f);

        Frame& f = frames[(size_t) (frameCount & (kFrameRing - 1))];
        const double cDelay = 0.5 * ((double) W * D + period);
        double tc = (double) n - cDelay;
        if (tc <= lastTc) tc = lastTc + 1.0;
        lastTc = tc;
        f.tc = tc;
        f.period = (float) period;
        f.voiced = voiced && period > 1.0;

        for (int v = 0; v < kVoices; ++v)
        {
            Voice& V = voices[(size_t) v];
            // humanize processes (always advanced, so a voice's drift does not depend on the others)
            const float pw = V.pitchWalk.step (hopSec, V.rng);
            const float tw = V.timeWalk.step (hopSec, V.rng);
            const float fw = V.fmtWalk.step (hopSec, V.rng);
            float cents = hum * 15.0f * pw;
            double delayMs = hum * (20.0f * V.u4 + 5.0f * tw);
            // formant offset: a fixed per-voice value of 0.5..1 st (random sign) plus a slow drift
            const float fsign = V.u3 >= 0.0f ? 1.0f : -1.0f;
            float fmt = hum * (fsign * (0.5f + 0.3f * std::fabs (V.u3)) + 0.2f * fw);
            float level = 0.0f;
            bool want = false;
            float shift = V.shift;

            if (v < kHarm)
            {
                int note = -1000;
                if (p.source == 1) { if (v < nHeld) note = held[v]; }
                else if (haveLead) note = intervalNote (leadNote, p.interval[(size_t) v], p.scaleMask, chord);
                if (note > -1000 && f.voiced)
                {
                    want = true;
                    shift = (float) note - centre + 0.01f * cents;
                }
                level = std::pow (10.0f, clampf (finiteOr (p.levelDb[(size_t) v], 0.0f), -60.0f, 12.0f) / 20.0f);
            }
            else
            {
                const int i = v - kHarm;
                if (i < nd)
                {
                    want = true;
                    const float loose = 1.0f - tight;
                    cents += (2.0f + 13.0f * loose) * V.u1 + (1.0f + 6.0f * loose) * pw;
                    delayMs += 3.0 + (0.5 + 0.5 * V.u2) * (2.0 + 28.0 * loose) + (1.0 + 4.0 * loose) * tw;
                    fmt += 0.6f * loose * fsign * (0.5f + 0.5f * std::fabs (V.u3));
                    shift = 0.01f * cents;
                }
                level = std::pow (10.0f, clampf (finiteOr (p.doubleLevelDb, -6.0f), -60.0f, 12.0f) / 20.0f);
            }
            if (delayMs < 0.0) delayMs = 0.0;
            V.delayNow = delayMs * 0.001 * fs;
            if (V.delayNow > (double) maxExtra) V.delayNow = (double) maxExtra;
            V.shift = shift;
            V.env += ((want ? 1.0f : 0.0f) - V.env) * (want ? att : rel);
            if (! want && V.env < 1.0e-4f) V.env = 0.0f;
            f.shift[(size_t) v] = shift;
            f.gain[(size_t) v] = V.env * level;
            f.fmt[(size_t) v] = stackFmt != 0.0f ? fmt + stackFmt : fmt;   // CHARACTER: Stack Gender

            if (want && ! V.running) startVoice (V);
            if (V.running && ! want && V.env == 0.0f && V.stopAt < 0)
                V.stopAt = n + (int64_t) latency + (int64_t) maxExtra + (int64_t) (2.0 * maxPeriod) + 8;  // let queued grains play out
            if (want) V.stopAt = -1;
            guiPitch[(size_t) v].store (want && f.voiced ? det + shift : std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
        }
        ++frameCount;
    }

    void startVoice (Voice& V)
    {
        V.running = true;
        V.stopAt = -1;
        V.prevActive = false;
        V.sNext = (double) n;
        V.sPrev = (double) n - passPeriod;
        V.prevHR = passPeriod;
        V.aPrev = 0.0;
        V.nextCreate = n;
        std::fill (V.ola.begin(), V.ola.end(), 0.0f);
        std::fill (V.wsum.begin(), V.wsum.end(), 0.0f);
    }

    Frame lookupFrame (double t) const
    {
        Frame pass;
        pass.period = (float) passPeriod;
        if (frameCount == 0) return pass;
        const int64_t newest = frameCount - 1;
        int64_t oldest = frameCount - kFrameRing + 1;
        if (oldest < 0) oldest = 0;
        int64_t i = newest;
        while (i > oldest && frames[(size_t) (i & (kFrameRing - 1))].tc > t) --i;
        const Frame& fi = frames[(size_t) (i & (kFrameRing - 1))];
        if (i < newest)
        {
            const Frame& fn = frames[(size_t) ((i + 1) & (kFrameRing - 1))];
            if (std::fabs (fn.tc - t) < std::fabs (fi.tc - t)) return fn;
        }
        return fi;
    }

    inline float readIn (double pos) const
    {
        const double fl = std::floor (pos);
        const int64_t i = (int64_t) fl;
        const float t = (float) (pos - fl);
        const int64_t m = inSize - 1;
        const float xm1 = inBuf[(size_t) ((i - 1) & m)], x0 = inBuf[(size_t) (i & m)];
        const float x1 = inBuf[(size_t) ((i + 1) & m)], x2 = inBuf[(size_t) ((i + 2) & m)];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * t + c2) * t + c1) * t + x0;
    }

    static double minD (double a, double b) noexcept { return a < b ? a : b; }
    static double maxD (double a, double b) noexcept { return a > b ? a : b; }

    // Streaming TD-PSOLA grain for one voice (same scheme as MonoTuner::createGrain).
    void createGrain (Voice& V, int vi)
    {
        const double s = V.sNext;
        const double t0 = s - (double) latency - V.delayNow;
        const Frame f = lookupFrame (t0);
        const bool active = f.voiced;
        // harmony voices only sound voiced input (no shifted copies of breaths / consonants)
        const float grainGain = (vi < kHarm && ! active) ? 0.0f : f.gain[(size_t) vi];
        double P = active ? (double) f.period : passPeriod;
        P = P < 2.0 ? 2.0 : (P > maxPeriod ? maxPeriod : P);
        double r = active ? std::exp2 ((double) f.shift[(size_t) vi] / 12.0) : 1.0;
        r = r < 0.25 ? 0.25 : (r > 4.0 ? 4.0 : r);
        double g = active ? std::exp2 ((double) f.fmt[(size_t) vi] / 12.0) : 1.0;
        g = g < 0.5 ? 0.5 : (g > 2.0 ? 2.0 : g);

        const double Pout = P / r;
        double budget = (double) latency + V.delayNow - 6.0;
        if (active && reserveHalf)
        {
            const double b2 = budget - 0.5 * P, fl = 0.15 * budget;
            budget = b2 > fl ? b2 : fl;
        }
        const double Hcap = maxD (2.0, budget / (1.0 + g));
        int M = (int) std::ceil (Pout / Hcap); if (M < 1) M = 1;
        const double ds = Pout / (double) M;
        const double da = P / (double) M;
        const double inCap = da / g;
        const double hL = maxD (1.0, minD (minD (s - V.sPrev, inCap), Hcap));
        const double hR = maxD (1.0, minD (minD (ds, inCap), Hcap));
        const double availMax = (double) n - 3.0 - hR * g;
        double a;
        if (! active || ! V.prevActive) a = minD (t0, availMax);
        else
        {
            a = V.aPrev + da;
            const double cHi = minD (0.5 * P, availMax - t0);
            double c = a - t0;
            if (c > cHi)     c -= P * std::ceil ((c - cHi) / P);
            if (c < cHi - P) c += P * std::ceil ((cHi - P - c) / P);
            if (c > cHi)     c -= P;
            a = t0 + c;
        }
        const int64_t olaMask = olaSize - 1;
        int64_t j0 = (int64_t) std::ceil (s - hL); if (j0 < n) j0 = n;
        int64_t j1 = (int64_t) std::floor (s + hR); if (j1 > n + olaSize - 1) j1 = n + olaSize - 1;
        const double piL = 3.14159265358979323846 / hL, piR = 3.14159265358979323846 / hR;
        if (grainGain > 0.0f)
        {
            // window-weighted mean of a voiced whole-period grain (removed: no DC from cut grains)
            double sw = 0.0, swv = 0.0;
            if (active && M == 1)
                for (int64_t j = j0; j <= j1; ++j)
                {
                    const double u = (double) j - s;
                    const double w = 0.5 + 0.5 * std::cos (u < 0.0 ? u * piL : u * piR);
                    sw += w; swv += w * (double) readIn (a + u * g);
                }
            const float mean = sw > 0.0 ? (float) (swv / sw) : 0.0f;
            for (int64_t j = j0; j <= j1; ++j)
            {
                const double u = (double) j - s;
                const double w = 0.5 + 0.5 * std::cos (u < 0.0 ? u * piL : u * piR);
                if (w <= 0.0) continue;
                const size_t oi = (size_t) (j & olaMask);
                V.ola[oi]  += (float) w * (readIn (a + u * g) - mean) * grainGain;
                V.wsum[oi] += (float) w;
            }
        }
        else
        {
            for (int64_t j = j0; j <= j1; ++j)
            {
                const double u = (double) j - s;
                const double w = 0.5 + 0.5 * std::cos (u < 0.0 ? u * piL : u * piR);
                if (w > 0.0) V.wsum[(size_t) (j & olaMask)] += (float) w;
            }
        }
        V.aPrev = a;
        V.prevHR = hR;
        V.prevActive = active;
        V.gF0 = active ? (float) (r / P) : 0.0f;          // CHARACTER Stack Grit: the pitch this grain plays
        V.gVoiced = active && grainGain > 0.0f;
        V.sPrev = s;
        V.sNext = s + ds;
        V.nextCreate = (int64_t) std::floor (V.sPrev);
    }

    // ---------------------------------------------------------------------------------
    bool prepared = false;
    double fs = 48000.0, fsd = 12000.0, maxPeriod = 960.0, passPeriod = 240.0;
    int D = 4, hopDec = 48, hop = 192, studioLatency = 1056, latency = 1056, preDelay = 0, leadLatency = 0;
    float hopSec = 0.004f;
    int maxExtra = 2880, tauMaxAlloc = 0, W = 0;
    int inSize = 0, olaSize = 0, decSize = 0, preSize = 1;
    bool reserveHalf = false;
    std::vector<float> inBuf, decBuf, preBuf, yinX, yinD, yinC;
    std::vector<Frame> frames;
    std::array<Biquad, 4> biq {};
    std::array<Voice, kVoices> voices;
    int64_t n = 0, decCount = 0, frameCount = 0, preW = 0;
    int decPhase = 0, hopPhase = 0;
    double lastTc = -1.0e18;
    bool voiced = false, haveLead = false;
    int unvoicedRun = 0, leadNote = 0;
    double period = 0.0;
    float det = 0.0f, centre = 0.0f;
    std::array<std::atomic<float>, kVoices> guiPitch {};
    float gritSm = 0.0f, gritA = 0.001f, gEnvA = 0.003f;   // CHARACTER Stack Grit
};

} // namespace polytune
