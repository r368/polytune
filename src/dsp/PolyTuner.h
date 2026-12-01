#pragma once
// PolyTune polyphonic pitch-correction engine.
//
// STFT phase vocoder (Hann, overlap 8, zero-phase frames) with:
//   * per-bin instantaneous frequency from phase differences
//   * spectral peak picking + region-of-influence segmentation (Laroche & Dolson)
//   * iterative harmonic-sum multi-pitch estimation (up to TunerParams::maxVoices)
//   * frame-to-frame voice tracking with birth/death hysteresis
//   * per-voice correction via polytune::VoiceCorrector (Correction.h, shared with MonoTuner);
//     every partial of a voice is moved by the same ratio with an integer-bin region shift,
//     shape-invariant phases (input phase + harmonic number x accumulated voice phase offset)
//     and a phase reset at spectral-flux onsets, so transients keep their shape
//   * optional formant preservation / formant shift from a peak-hull + cepstral spectral
//     envelope (level-relative floor, 40 ms temporal smoothing restarted at onsets), applied
//     as one gain per spectral peak, with per-voice loudness normalisation
//   * no clipping / limiting; takeOutputPeak() reports the output peak
//
// Live features (TunerParams):
//   * breathProtect: each frame is classified (polytune::classifyNoise) from its spectral flatness
//     and centroid (100 Hz .. Nyquist), level and zero-crossing rate; a frame without any confirmed
//     voice that is classified as breath / sibilant is resynthesised from the unmodified input
//     spectrum (times the Breath Level / De-ess gain), so a protected burst leaves the engine as the
//     delayed input (bit-similar); overlap-add crossfades the boundaries over the window length.
//   * octaveGuard: a new pitch an octave (or two) away from an established voice must clearly beat
//     the voice's own pitch: a higher octave is rejected while the voice's pitch scores >= 60 % of it
//     and the voice's fundamental is weak (< 50 % of the new pitch's: weak fundamental, strong 2nd
//     harmonic); a lower octave is rejected while its odd partials are weak (< 45 % of its score) or
//     the voice's pitch scores >= 60 % of it; a candidate an octave below a voice already found in the
//     frame with a fundamental < 50 % of that voice's is its subharmonic (fry) and joins that voice.
//     Octave chords (both fundamentals strong) are kept as two voices.
//   * getConfidence(): per voice, the amplitude-weighted frequency consistency of its partials (0..1).
//
// Real-time safe: all buffers are allocated in prepare(); process() does no allocation,
// takes no locks, and works sample by sample internally, so the output is identical for
// any host block size. Latency is exactly fftSize - 1 samples.
//
// Plain C++17, no dependencies besides TunerParams.h and FFT.h.

#include "Correction.h"
#include "FFT.h"
#include "TunerParams.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
 #include <xmmintrin.h>
 #define POLYTUNE_HAS_SSE 1
#endif

namespace polytune {

class PolyTuner : public TunerEngine
{
public:
    static constexpr int kMaxVoices = 16;   // hard cap for params.maxVoices
    static constexpr int kMaxHarm   = 20;   // partials used for pitch scoring
    static constexpr int kOverlap   = 8;

    // quality 0 = lower latency (N = 2048 at 44.1/48 kHz), 1 = high quality (N = 4096),
    // 2 = offline HQ render (N = 8192: twice the frequency resolution; not for real time).
    explicit PolyTuner (int quality = 1) { setQuality (quality); }

    // Takes effect at the next prepare().
    void setQuality (int q) noexcept { quality_ = q <= 0 ? 0 : (q >= 2 ? 2 : 1); }
    int  getQuality() const noexcept { return quality_; }

    // FFT size used for a given sample rate / quality: frequency resolution ~10.8..11.7 Hz
    // for quality 1 (4096 @ 44.1/48k, 8192 @ 88.2/96k, 16384 @ 176.4/192k), half that size for 0,
    // twice that size for 2 (HQ render).
    static int fftSizeFor (double sampleRate, int quality) noexcept
    {
        int n = 256;
        while ((double) n < sampleRate / 12.0) n <<= 1;
        if (quality <= 0) n >>= 1;
        if (quality >= 2) n <<= 1;
        return std::max (n, 256);
    }
    static int latencyFor (double sampleRate, int quality) noexcept { return fftSizeFor (sampleRate, quality) - 1; }

    int fftSize() const noexcept { return N_; }
    int hopSize() const noexcept { return hop_; }

    void prepare (double sampleRate, int /*maxBlockSize*/) override
    {
        sr_ = sampleRate > 1000.0 ? sampleRate : 44100.0;
        N_ = fftSizeFor (sr_, quality_);
        H_ = N_ / 2;
        hop_ = N_ / kOverlap;
        mask_ = N_ - 1;
        binHz_ = (float) (sr_ / N_);
        frameRate_ = (float) (sr_ / hop_);
        fft_.prepare (N_);

        const size_t n = (size_t) N_, h = (size_t) H_ + 1;
        win_.resize (n); synWin_.resize (n);
        const double twoPi = 6.283185307179586476925286766559;
        // Periodic Hann. With hop N/8, sum of w^2 over frames is exactly 3.
        for (size_t i = 0; i < n; ++i)
        {
            const double w = 0.5 - 0.5 * std::cos (twoPi * (double) i / (double) N_);
            win_[i] = (float) w;
            synWin_[i] = (float) (w / (3.0 * (double) N_));
        }

        inRing_.assign (n, 0.0f);
        frame_.assign (n, 0.0f);
        ola_.assign (n, 0.0f);
        outReady_.assign ((size_t) hop_, 0.0f);

        re_.assign (h, 0.0f); im_.assign (h, 0.0f);
        mag_.assign (h, 0.0f); prevMag_.assign (h, 0.0f); phase_.assign (h, 0.0f); prevPhase_.assign (h, 0.0f);
        adv_.assign (h, 0.0f); instBin_.assign (h, 0.0f);
        outRe_.assign (h, 0.0f); outIm_.assign (h, 0.0f); prevSyn_.assign (h, 0.0f);
        logEnv_.assign (h, 0.0f); cepRe_.assign (h, 0.0f); cepIm_.assign (h, 0.0f);
        cep_.assign (n, 0.0f);

        peaks_.assign ((size_t) H_ + 8, Peak {});
        elig_.assign ((size_t) H_ + 8, 0);
        eligF_.assign ((size_t) H_ + 8, 0.0f);
        eligUsed_.assign ((size_t) H_ + 8, 0);
        peakGain_.assign ((size_t) H_ + 8, 1.0f);
        hull_.assign ((size_t) H_ + 8, 0);
        detHits_.assign ((size_t) kMaxVoices * 512, 0);

        reset();
    }

    void reset() override
    {
        std::fill (inRing_.begin(), inRing_.end(), 0.0f);
        std::fill (ola_.begin(), ola_.end(), 0.0f);
        std::fill (outReady_.begin(), outReady_.end(), 0.0f);
        std::fill (prevPhase_.begin(), prevPhase_.end(), 0.0f);
        std::fill (prevMag_.begin(), prevMag_.end(), 0.0f);
        std::fill (prevSyn_.begin(), prevSyn_.end(), 0.0f);
        inPos_ = 0; hopCount_ = 0; readPos_ = 0;
        for (auto& v : voices_) v = Voice {};
        otherNorm_ = 1.0f; envValid_ = false;
        for (auto& b : normLive_) b = false;
        onset_ = false; prevEnergy_ = 0.0;
        noiseKind_ = 0; noiseAtomic_.store (0, std::memory_order_relaxed);
        for (auto& c : guiConf_) c.store (0.0f, std::memory_order_relaxed);
        guiCount_.store (0, std::memory_order_relaxed);
        for (int i = 0; i < kMaxVoices; ++i)
        {
            guiDet_[(size_t) i].store (NAN, std::memory_order_relaxed);
            guiTgt_[(size_t) i].store (NAN, std::memory_order_relaxed);
        }
    }

    void process (float* data, int numSamples, const TunerParams& params) override
    {
        if (N_ == 0 || data == nullptr) return;
        DenormalGuard guard;
        float blockPeak = 0.0f;
        for (int i = 0; i < numSamples; ++i)
        {
            float x = data[i];
            if (! std::isfinite (x)) x = 0.0f;
            inRing_[(size_t) inPos_] = x;
            inPos_ = (inPos_ + 1) & mask_;
            if (++hopCount_ == hop_)
            {
                hopCount_ = 0;
                // input timeline of the analysis-window centre: the window holds samples
                // i-N+1 .. i of this call, its centre is sample i-N+1+N/2
                frameTime_ = params.blockStartTime + (double) (i + 1 - N_ + H_) / sr_;
                processFrame (params);
                readPos_ = 0;
            }
            data[i] = outReady_[(size_t) readPos_++];
            const float ao = std::fabs (data[i]);
            if (ao > blockPeak) blockPeak = ao;
        }
        float cur = peakAtomic_.load (std::memory_order_relaxed);
        while (blockPeak > cur && ! peakAtomic_.compare_exchange_weak (cur, blockPeak, std::memory_order_relaxed)) {}
    }

    int latencySamples() const override { return N_ > 0 ? N_ - 1 : latencyFor (44100.0, quality_); }

    float takeOutputPeak() noexcept override { return peakAtomic_.exchange (0.0f, std::memory_order_relaxed); }

    int getConfidence (float* conf, int maxCount) const override
    {
        const int n = std::min (guiCount_.load (std::memory_order_relaxed), std::min (maxCount, kMaxVoices));
        for (int i = 0; i < n && conf != nullptr; ++i) conf[i] = guiConf_[(size_t) i].load (std::memory_order_relaxed);
        return conf != nullptr ? n : 0;
    }
    int noiseClass() const override { return noiseAtomic_.load (std::memory_order_relaxed); }

    int getDetected (float* detectedMidi, float* targetMidi, int maxCount) const override
    {
        const int n = std::min (guiCount_.load (std::memory_order_relaxed), std::min (maxCount, kMaxVoices));
        for (int i = 0; i < n; ++i)
        {
            if (detectedMidi) detectedMidi[i] = guiDet_[(size_t) i].load (std::memory_order_relaxed);
            if (targetMidi)   targetMidi[i]   = guiTgt_[(size_t) i].load (std::memory_order_relaxed);
        }
        return n;
    }

#ifdef POLYTUNE_DEBUG
public:
#else
private:
#endif
    struct DenormalGuard
    {
#if POLYTUNE_HAS_SSE
        unsigned int old;
        DenormalGuard() : old (_mm_getcsr()) { _mm_setcsr (old | 0x8040u); } // FTZ | DAZ
        ~DenormalGuard() { _mm_setcsr (old); }
#endif
    };

    struct Peak
    {
        int bin = 0, lo = 0, hi = 0;
        float freqBin = 0.0f;   // true frequency in bins
        float freqHz = 0.0f;
        float amp = 0.0f;       // approximate sinusoid amplitude
        int voice = -1;         // tracked voice slot, -1 = unassigned
        int det = -1;           // detection index (scratch)
        bool tonal = false;
        float cons = 1.0f, iso = 1.0f; // frequency-estimate reliability
    };

    struct Voice
    {
        bool active = false, confirmed = false, seen = false;
        int age = 0, miss = 0;
        float f0 = 0.0f, midi = 0.0f;   // latest raw estimate / median-of-3 pitch used for correction
        float hist[3] {};
        float corr = 0.0f;       // smoothed correction in semitones
        float target = 0.0f;     // corrected pitch (GUI)
        int sinceSeen = 1;       // frames since the corrector last ran
        VoiceCorrector corrector { 0.08f, 1u };
        float ratio = 1.0f;
        float fmtNorm = 1.0f;    // smoothed per-voice loudness match of the formant correction
        float ampGain = 1.0f;    // created-vibrato tremolo gain for this voice
        float noteGain = 1.0f, noteInvPhi = 1.0f;   // note editor: per-note gain / 2^(-formant/12) (PitchHooks::noteExtras)
        float dphi = 0.0f;       // accumulated output - input phase of the fundamental (wrapped)
        float conf = 0.0f;       // detection confidence (GUI)
    };

    struct Detection
    {
        float f0 = 0.0f, score = 0.0f;
        int hitStart = 0, hitCount = 0;
        int voice = -1;
        float conf = 0.0f;
        float a1 = 0.0f;        // amplitude of the 1st partial (octave guard)
        bool subharm = false;   // octave guard: this voice carries a suppressed subharmonic (fry)
    };

    struct Cand
    {
        float f0 = 0.0f, score = -1.0f;
        int n = 0;
        bool prior = false;     // continues an established voice
        float odd = 0.0f, even = 0.0f;  // score of odd / even partials (octave guard)
        int idx[kMaxHarm] {};   // index into elig_
        int k[kMaxHarm] {};
    };

    static float princArg (float x) noexcept
    {
        constexpr float pi = 3.14159265358979f, twoPi = 6.28318530717959f;
        x -= twoPi * std::floor ((x + pi) / twoPi);
        return x;
    }

    //==========================================================================
    void processFrame (const TunerParams& p)
    {
        constexpr float twoPi = 6.28318530717959f;
        const int N = N_, H = H_;

        // ---- analysis: window, rotate to zero phase, FFT -----------------------------
        for (int j = 0; j < N; ++j)
            frame_[(size_t) ((j + H) & mask_)] = inRing_[(size_t) ((inPos_ + j) & mask_)] * win_[(size_t) j];
        fft_.forwardReal (frame_.data(), re_.data(), im_.data());

        const float expect = twoPi * (float) hop_ / (float) N; // phase advance per bin per hop
        const float toBins = (float) N / (twoPi * (float) hop_);
        float maxMag = 0.0f;
        for (int k = 0; k <= H; ++k)
        {
            const float r = re_[(size_t) k], i = im_[(size_t) k];
            const float m = std::sqrt (r * r + i * i);
            const float ph = std::atan2 (i, r);
            mag_[(size_t) k] = m;
            phase_[(size_t) k] = ph;
            const float base = expect * (float) (k & 7); // k*expect mod 2pi (expect = pi/4, overlap 8)
            const float dev = princArg (ph - prevPhase_[(size_t) k] - base);
            adv_[(size_t) k] = (float) k * expect + dev;
            instBin_[(size_t) k] = (float) k + dev * toBins;
            prevPhase_[(size_t) k] = ph;
            maxMag = std::max (maxMag, m);
        }

        frameMaxMag_ = maxMag;
        // Onset detection (level-independent spectral flux): new energy in this frame relative to the
        // frame's total. On an onset the shifted partials take the analysis phases (phase reset)
        // instead of the propagated ones, so a transient keeps its shape and position (without it a
        // pluck or consonant smeared into pre-echo and its peak grew by up to +2.5 dB).
        {
            double e = 0.0, fl = 0.0;
            for (int k = 0; k <= H; ++k)
            {
                const float m = mag_[(size_t) k], d = m - prevMag_[(size_t) k];
                e += (double) m * m;
                if (d > 0.0f) fl += (double) d * d;
                prevMag_[(size_t) k] = m;
            }
            // >= 12 % new energy and >= +1 dB total energy within one hop (a +-100 cent 6.5 Hz vibrato
            // reaches 9 % / +0.6 dB, a re-plucked string 17 % / +2.7 dB)
            onset_ = e > 0.0 && fl > 0.12 * e && e > 1.25 * prevEnergy_;
            prevEnergy_ = e;
        }
        // breath / sibilant features: spectral flatness and centroid above 100 Hz, level, zero crossings
        float featDb = -200.0f, featCentroid = 0.0f, featFlat = 0.0f, featZcr = 0.0f;
        {
            const int k0 = std::max (1, (int) std::ceil (100.0f / binHz_));
            double sp = 0.0, sfp = 0.0, slog = 0.0, eAll = 0.0;
            int cnt = 0;
            for (int k = 0; k <= H; ++k)
            {
                const double pw = (double) mag_[(size_t) k] * mag_[(size_t) k];
                eAll += (k == 0 || k == H) ? pw : 2.0 * pw;
                if (k < k0) continue;
                sp += pw; sfp += pw * (double) k; slog += std::log (pw + 1.0e-30); ++cnt;
            }
            // Parseval: sum (x w)^2 = eAll / N; sum w^2 = 3 N / 8 for the periodic Hann
            const double ms = eAll / (double) N / (0.375 * (double) N);
            featDb = (float) (10.0 * std::log10 (ms + 1.0e-20));
            if (sp > 1.0e-30 && cnt > 0)
            {
                featCentroid = (float) (sfp / sp) * binHz_;
                featFlat = (float) (std::exp (slog / (double) cnt) / (sp / (double) cnt));
            }
            int zc = 0;
            const int L = N / 2;
            float prev = inRing_[(size_t) ((inPos_ - L - 1) & mask_)];
            for (int j = 0; j < L; ++j)
            {
                const float x = inRing_[(size_t) ((inPos_ - L + j) & mask_)];
                if ((x >= 0.0f) != (prev >= 0.0f)) ++zc;
                prev = x;
            }
            featZcr = (float) zc / (float) L;
        }
        const float ampScale = 4.0f / (float) N;
        const float silentFloor = 1.0e-7f; // ~ -140 dBFS
        int nPeaks = 0;
        if (maxMag * ampScale > silentFloor)
            nPeaks = findPeaks (silentFloor / ampScale);

        // ---- multi-pitch estimation + tracking --------------------------------------
        const int maxV = std::max (1, std::min (p.maxVoices, kMaxVoices));
        int nDet = 0;
        nElig_ = 0;
        if (nPeaks > 0) nDet = estimatePitches (p, nPeaks, maxV);
        curNDet_ = nDet;
        trackVoices (p, nDet, maxV);
        {
            bool periodic = false;
            for (const auto& V : voices_) periodic = periodic || (V.active && V.confirmed && V.seen);
            const int kind = classifyNoise (periodic, featDb, featCentroid, featFlat, featZcr);
            noiseAtomic_.store (kind, std::memory_order_relaxed);
            noiseKind_ = p.breathProtect ? kind : 0;
            noiseCentroid_ = featCentroid;
        }
        if (p.hooks != nullptr)
        {
            float dm[kMaxVoices], da[kMaxVoices];
            for (int d = 0; d < nDet; ++d)
            {
                dm[d] = hzToMidi (det_[(size_t) d].f0, p.referenceA4);
                da[d] = voiceRms (det_[(size_t) d]);
            }
            p.hooks->onDetected (frameTime_, dm, da, nDet);
        }
#ifdef POLYTUNE_DEBUG
        POLYTUNE_DEBUG ((*this), nDet);
#endif

        // ---- ratios + partial assignment --------------------------------------------
        const float baseRatio = (p.transposeSemis == 0.0f) ? 1.0f : std::exp2 (p.transposeSemis / 12.0f);
        assignPartials (nPeaks);
        const int nRealPeaks = nPeaks;
        nPeaks = splitRegions (nPeaks);

        float fHigh = 0.0f;
        bool anyShift = false;
        for (int pk = 0; pk < nPeaks; ++pk)
        {
            const Peak& P = peaks_[(size_t) pk];
            const float r = P.voice >= 0 ? voices_[(size_t) P.voice].ratio : baseRatio;
            if (r != 1.0f) anyShift = true;
        }
        for (const auto& v : voices_) if (v.active && v.confirmed) fHigh = std::max (fHigh, v.f0);

        // ---- spectral envelope (formants) -------------------------------------------
        const float phi = (p.formantShiftSemis == 0.0f) ? 1.0f : std::exp2 (p.formantShiftSemis / 12.0f);
        bool noteFmt = false;   // a note-editor formant edit on any voice
        for (const auto& v : voices_) if (v.active && v.noteInvPhi != 1.0f) noteFmt = true;
        const bool needEnv = nPeaks > 0 && ((p.preserveFormants && anyShift) || phi != 1.0f || noteFmt);
        if (needEnv) computeEnvelope (fHigh, nRealPeaks);
        else envValid_ = false;
        envMode_ = needEnv ? (p.preserveFormants ? 1 : 2) : 0;
        invPhi_ = 1.0f / phi;

        // ---- synthesis --------------------------------------------------------------
        std::fill (outRe_.begin(), outRe_.end(), 0.0f);
        std::fill (outIm_.begin(), outIm_.end(), 0.0f);
        if (nPeaks == 0)
        {
            for (int k = 0; k <= H; ++k) { outRe_[(size_t) k] = re_[(size_t) k]; outIm_[(size_t) k] = im_[(size_t) k]; }
        }
        else
        {
            // Formant correction gain per peak, then a per-voice loudness match: the envelope
            // correction redistributes a voice's energy over its partials but must not change how
            // loud the voice is (pitch-down with preserved formants packs more partials under the
            // envelope, formant shifts move partials into envelope peaks: up to +6 dB before).
            float ein[kMaxVoices + 1] {}, eout[kMaxVoices + 1] {};
            for (int pk = 0; pk < nPeaks; ++pk)
            {
                const Peak& P = peaks_[(size_t) pk];
                const float r = P.voice >= 0 ? voices_[(size_t) P.voice].ratio : baseRatio;
                float g = 1.0f;
                if (envMode_ != 0) g = envGain (P.freqBin * r, P.freqBin, P.voice >= 0 ? voices_[(size_t) P.voice].noteInvPhi : 1.0f);
                peakGain_[(size_t) pk] = g;
                const int slot = P.voice >= 0 ? P.voice : kMaxVoices;
                const float a = mag_[(size_t) P.bin];
                ein[slot] += a * a; eout[slot] += a * a * g * g;
            }
            const float nc = std::exp (-1.0f / (0.02f * frameRate_));
            float vg[kMaxVoices + 1];
            for (int v = 0; v <= kMaxVoices; ++v)
            {
                float& nrm = v < kMaxVoices ? voices_[(size_t) v].fmtNorm : otherNorm_;
                if (envMode_ != 0 && ein[v] > 0.0f && eout[v] > 0.0f)
                {
                    float t = std::sqrt (ein[v] / eout[v]);
                    if (t < 0.25f) t = 0.25f;
                    if (t > 4.0f) t = 4.0f;
                    // a voice that had no partials last frame starts at its target (no lag at onsets)
                    nrm = normLive_[v] ? nc * nrm + (1.0f - nc) * t : t;
                    normLive_[v] = true;
                }
                else { if (envMode_ == 0) nrm = 1.0f; normLive_[v] = false; }
                vg[v] = nrm * (v < kMaxVoices ? voices_[(size_t) v].ampGain * voices_[(size_t) v].noteGain : 1.0f);
            }
            for (int pk = 0; pk < nPeaks; ++pk)
            {
                const Peak& P = peaks_[(size_t) pk];
                const float r = P.voice >= 0 ? voices_[(size_t) P.voice].ratio : baseRatio;
                synthRegion (P, r, peakGain_[(size_t) pk] * vg[P.voice >= 0 ? P.voice : kMaxVoices], P.voice >= 0 ? &voices_[(size_t) P.voice] : nullptr);
            }
        }
        if (noiseKind_ != 0)
        {
            // protected breath / sibilant: the unmodified input spectrum (times its gain)
            const float g = noiseGainFor (noiseKind_, noiseCentroid_, p);
            for (int k = 0; k <= H; ++k) { outRe_[(size_t) k] = re_[(size_t) k] * g; outIm_[(size_t) k] = im_[(size_t) k] * g; }
        }
        outIm_[0] = 0.0f; outIm_[(size_t) H] = 0.0f;
        for (int k = 0; k <= H; ++k)
            prevSyn_[(size_t) k] = std::atan2 (outIm_[(size_t) k], outRe_[(size_t) k]);

        fft_.inverseReal (outRe_.data(), outIm_.data(), frame_.data());
        for (int j = 0; j < N; ++j)
            ola_[(size_t) j] += frame_[(size_t) ((j + H) & mask_)] * synWin_[(size_t) j];

        std::memcpy (outReady_.data(), ola_.data(), sizeof (float) * (size_t) hop_);
        std::memmove (ola_.data(), ola_.data() + hop_, sizeof (float) * (size_t) (N - hop_));
        std::fill (ola_.begin() + (N - hop_), ola_.end(), 0.0f);

        publishGui();
    }

    //==========================================================================
    // Local maxima (larger than the 2 neighbours on each side) and their regions of influence.
    int findPeaks (float magFloor)
    {
        const int H = H_;
        const float* m = mag_.data();
        int n = 0;
        const int cap = (int) peaks_.size();
        const float* ibins = instBin_.data();
        for (int k = 2; k <= H - 2 && n < cap; ++k)
        {
            const float v = m[k];
            if (v <= magFloor || ! (v > m[k - 1] && v >= m[k + 1])) continue;
            Peak& P = peaks_[(size_t) n++];
            P = Peak {};
            P.bin = k;
            // parabolic interpolation on log magnitude for a stable reference position
            const float a = std::log (m[k - 1] + 1e-30f), b = std::log (v + 1e-30f), c = std::log (m[k + 1] + 1e-30f);
            const float den = a - 2.0f * b + c;
            const float off = den < 0.0f ? std::clamp (0.5f * (a - c) / den, -0.5f, 0.5f) : 0.0f;
            const float ib = ibins[k];
            P.tonal = std::fabs (ib - ((float) k + off)) < tonalTol_;
            // a stationary sinusoid gives the same instantaneous frequency in all main-lobe bins
            const float spread = std::max (std::fabs (ibins[k - 1] - ib), std::fabs (ibins[k + 1] - ib));
            P.cons = std::clamp (1.0f - spread / 0.6f, 0.05f, 1.0f);
            if (std::fabs (ib - (float) k) <= 1.5f)
            {
                if (spread < 0.3f)
                {
                    const float w0 = m[k - 1] * m[k - 1], w1 = v * v, w2 = m[k + 1] * m[k + 1];
                    P.freqBin = (w0 * ibins[k - 1] + w1 * ib + w2 * ibins[k + 1]) / (w0 + w1 + w2);
                }
                else P.freqBin = ib;
            }
            else P.freqBin = (float) k + off;
            P.freqHz = P.freqBin * binHz_;
            // amplitude, corrected for Hann scalloping with the parabolic offset
            P.amp = v * (4.0f / (float) N_) / (1.0f - 0.6f * off * off);
        }
        // drop window sidelobes: much weaker local maxima right next to a strong peak
        {
            int w = 0;
            for (int i = 0; i < n; ++i)
            {
                const Peak& P = peaks_[(size_t) i];
                bool side = false;
                for (int j = i - 1; j >= 0 && P.bin - peaks_[(size_t) j].bin <= 3 && ! side; --j)
                    side = m[peaks_[(size_t) j].bin] > 12.0f * m[P.bin];
                for (int j = i + 1; j < n && peaks_[(size_t) j].bin - P.bin <= 3 && ! side; ++j)
                    side = m[peaks_[(size_t) j].bin] > 12.0f * m[P.bin];
                if (! side) peaks_[(size_t) w++] = P;
            }
            n = w;
        }
        // isolation: distance to the nearest comparable neighbour peak
        for (int i = 0; i < n; ++i)
        {
            Peak& P = peaks_[(size_t) i];
            float gap = 8.0f;
            for (int j = i - 1; j >= 0 && P.bin - peaks_[(size_t) j].bin < 8; --j)
                if (m[peaks_[(size_t) j].bin] > 0.1f * m[P.bin]) { gap = std::min (gap, P.freqBin - peaks_[(size_t) j].freqBin); break; }
            for (int j = i + 1; j < n && peaks_[(size_t) j].bin - P.bin < 8; ++j)
                if (m[peaks_[(size_t) j].bin] > 0.1f * m[P.bin]) { gap = std::min (gap, peaks_[(size_t) j].freqBin - P.freqBin); break; }
            P.iso = std::clamp ((gap - 1.8f) / 2.2f, 0.05f, 1.0f);
        }
        // regions: boundary at the magnitude minimum between neighbouring peaks
        for (int i = 0; i < n; ++i)
        {
            Peak& P = peaks_[(size_t) i];
            if (i == 0) P.lo = 0;
            if (i + 1 < n)
            {
                Peak& Q = peaks_[(size_t) (i + 1)];
                int mn = P.bin + 1;
                for (int k = P.bin + 1; k < Q.bin; ++k) if (m[k] < m[mn]) mn = k;
                P.hi = mn - 1 >= P.bin ? mn - 1 : P.bin;
                Q.lo = P.hi + 1;
            }
            else P.hi = H;
        }
        return n;
    }

    //==========================================================================
    // Iterative harmonic-sum multi-pitch estimation over the eligible (tonal, loud enough) peaks.
    int estimatePitches (const TunerParams& p, int nPeaks, int maxV)
    {
        const float nyq = (float) (sr_ * 0.5);
        const float minF = std::max (20.0f, std::min (p.minFreqHz, p.maxFreqHz));
        const float maxF = std::max (minF * 1.05f, std::min (p.maxFreqHz, nyq * 0.4f));
        fTop_ = std::min (maxF * 8.0f, nyq * 0.92f);
        const float sens = std::clamp (p.sensitivity, 0.0f, 1.0f);

        float maxAmp = 0.0f;
        for (int i = 0; i < nPeaks; ++i)
        {
            const Peak& P = peaks_[(size_t) i];
            if (P.freqHz >= minF * 0.97f && P.freqHz <= fTop_) maxAmp = std::max (maxAmp, P.amp);
        }
        const float absFloor = std::pow (10.0f, -(50.0f + 40.0f * sens) / 20.0f);
        const float relFloor = std::pow (10.0f, -(35.0f + 30.0f * sens) / 20.0f);
        const float thr = std::max (absFloor, maxAmp * relFloor);
        if (maxAmp < absFloor) return 0;

        nElig_ = 0;
        for (int i = 0; i < nPeaks; ++i)
        {
            const Peak& P = peaks_[(size_t) i];
            if (P.tonal && P.amp >= thr && P.freqHz >= minF * 0.97f && P.freqHz <= fTop_)
                elig_[(size_t) nElig_++] = i;
        }
        // insertion sort by frequency (almost sorted already)
        for (int a = 1; a < nElig_; ++a)
        {
            const int v = elig_[(size_t) a];
            const float f = peaks_[(size_t) v].freqHz;
            int b = a - 1;
            while (b >= 0 && peaks_[(size_t) elig_[(size_t) b]].freqHz > f) { elig_[(size_t) (b + 1)] = elig_[(size_t) b]; --b; }
            elig_[(size_t) (b + 1)] = v;
        }
        std::fill (eligUsed_.begin(), eligUsed_.begin() + nElig_, (char) 0);
        for (int e = 0; e < nElig_; ++e) eligF_[(size_t) e] = peaks_[(size_t) elig_[(size_t) e]].freqHz;
        frameMaxAmp_ = maxAmp;

        const float stopFrac = 0.25f - 0.17f * sens;
        voicedCons_ = 0.45f - 0.2f * sens;
        float firstScore = 0.0f;
        int nDet = 0, hitPos = 0;
        const int hitCap = (int) detHits_.size();

        for (int guard = 0; nDet < maxV && guard < maxV + 8; ++guard)
        {
            // candidates: strongest unused peaks / {1,2,3,4} and existing voice pitches
            int top[8]; int nTop = 0;
            for (int e = 0; e < nElig_; ++e)
            {
                if (eligUsed_[(size_t) e]) continue;
                const float a = peaks_[(size_t) elig_[(size_t) e]].amp;
                if (peaks_[(size_t) elig_[(size_t) e]].freqHz > maxF * 4.2f) continue;
                if (nTop < 8) { top[nTop++] = e; }
                else
                {
                    int w = 0;
                    for (int t = 1; t < nTop; ++t) if (peaks_[(size_t) elig_[(size_t) top[t]]].amp < peaks_[(size_t) elig_[(size_t) top[w]]].amp) w = t;
                    if (a > peaks_[(size_t) elig_[(size_t) top[w]]].amp) top[w] = e;
                }
            }
            if (nTop == 0) break;

            nDetSoFar_ = nDet;
            Cand best; Cand c;
            // 1) gather de-duplicated candidates with a cheap loose-match pre-score
            constexpr int kMaxCand = 64, kFull = 5;
            float cf[kMaxCand]; float pre[kMaxCand]; bool cp[kMaxCand]; int nc = 0;
            auto gather = [&] (float f0, bool fromVoice)
            {
                if (f0 < minF || f0 > maxF || nc >= kMaxCand) return;
                for (int i = 0; i < nc; ++i)
                    if (std::fabs (f0 / cf[i] - 1.0f) < 0.006f) { if (fromVoice) cp[i] = true; return; }
                bool prior = fromVoice;
                for (int v = 0; v < kMaxVoices && ! prior; ++v)
                {
                    const Voice& V = voices_[(size_t) v];
                    prior = V.active && V.confirmed && std::fabs (f0 / V.f0 - 1.0f) < 0.03f;
                }
                matchHarmonics (f0, c, false);
                float sc = 0.0f; bool low = false;
                for (int h = 0; h < c.n; ++h)
                {
                    sc += std::sqrt (peaks_[(size_t) elig_[(size_t) c.idx[h]]].amp) / std::sqrt ((float) c.k[h]);
                    low = low || c.k[h] <= 2;
                }
                if (! low) return;
                cf[nc] = f0; pre[nc] = sc * (prior ? 1.15f : 1.0f); cp[nc] = prior; ++nc;
            };
            for (const auto& v : voices_) if (v.active && v.confirmed) gather (v.f0, true);
            for (int t = 0; t < nTop; ++t)
            {
                const float f = peaks_[(size_t) elig_[(size_t) top[t]]].freqHz;
                for (int d = 1; d <= 4; ++d) gather (f / (float) d, false);
            }
            // 2) full evaluation of the best pre-scored candidates and of all voice continuations
            for (int pass = 0; pass < kFull + kMaxVoices && nc > 0; ++pass)
            {
                int bi = -1;
                for (int i = 0; i < nc; ++i)
                    if (pre[i] >= 0.0f && (pass < kFull || cp[i]) && (bi < 0 || pre[i] > pre[bi])) bi = i;
                if (bi < 0) break;
                pre[bi] = -1.0f;
                evalCandidate (cf[bi], c, cp[bi]);
                if (c.score <= 0.0f) continue;
                c.prior = cp[bi];
                if (c.prior) c.score *= 1.15f;
                if (c.score > best.score) best = c;
            }

            if (best.score <= 0.0f) break;
            if (p.octaveGuard && ! best.prior && octaveGuard (best, nDet))
            {
                // subharmonic of a voice already found in this frame: its partials follow that voice
                for (int h = 0; h < best.n; ++h) eligUsed_[(size_t) best.idx[h]] = 1;
                continue;
            }
            if (firstScore == 0.0f) firstScore = best.score;
            else if (best.score < stopFrac * firstScore) break;

            float wc = 0.0f, wa = 0.0f; int clean = 0;
            for (int h = 0; h < best.n; ++h)
            {
                const Peak& P = peaks_[(size_t) elig_[(size_t) best.idx[h]]];
                wc += P.amp * P.cons; wa += P.amp;
                if (P.cons >= 0.7f) ++clean;
            }
            // strong secondary candidates next to an already voiced voice (dense low chords, where most
            // partials interfere) need less evidence than the first voice of a frame
            const bool voiced = best.n == 1 || (clean >= 2 && (wc >= voicedCons_ * wa || clean * 3 >= best.n))
                                || (nDet > 0 && clean >= 1 && best.score >= 0.4f * firstScore);
            if (! best.prior && (best.n == 2 || ! voiced))
            {
                // new voices need >= 3 partials (or a clean pure tone) whose instantaneous frequencies
                // are stable across the main lobe (noise is not); two-partial leftovers of merged /
                // shared peaks and noise are consumed without creating a voice
                for (int h = 0; h < best.n; ++h) eligUsed_[(size_t) best.idx[h]] = 1;
                continue;
            }

            const float f0 = best.f0;
#ifdef POLYTUNE_DEBUG_REFINE
            POLYTUNE_DEBUG_REFINE ((*this), best, f0);
#endif

            Detection& D = det_[(size_t) nDet];
            D.f0 = f0; D.score = best.score; D.hitStart = hitPos; D.hitCount = 0; D.voice = -1; D.subharm = false;
            {
                float wcs = 0.0f, was = 0.0f;
                for (int h = 0; h < best.n; ++h)
                {
                    const Peak& P = peaks_[(size_t) elig_[(size_t) best.idx[h]]];
                    wcs += P.amp * P.cons * P.iso; was += P.amp;
                }
                float cf = was > 0.0f ? wcs / was : 0.0f;
                if (best.n < 3) cf *= 0.5f + 0.25f * (float) best.n;
                D.conf = cf < 0.0f ? 0.0f : (cf > 1.0f ? 1.0f : cf);
                D.a1 = firstPartialAmp (best);
            }
            // mark every partial of this f0 up to fTop as used
            const int Kall = (int) (fTop_ / f0);
            for (int k = 1; k <= Kall; ++k)
            {
                const float t = (float) k * f0;
                const int e = findNearest (t, tolTight (t));
                if (e < 0) continue;
                eligUsed_[(size_t) e] = 1;
                if (hitPos < hitCap) { detHits_[(size_t) hitPos++] = elig_[(size_t) e]; ++D.hitCount; }
            }
            for (int h = 0; h < best.n; ++h)
                if (! eligUsed_[(size_t) best.idx[h]])
                {
                    eligUsed_[(size_t) best.idx[h]] = 1;
                    if (hitPos < hitCap) { detHits_[(size_t) hitPos++] = elig_[(size_t) best.idx[h]]; ++D.hitCount; }
                }
            ++nDet;
        }
        return nDet;
    }

    float firstPartialAmp (const Cand& c) const noexcept
    {
        for (int h = 0; h < c.n; ++h) if (c.k[h] == 1) return peaks_[(size_t) elig_[(size_t) c.idx[h]]].amp;
        return 0.0f;
    }

    // Octave guard (see the header): may replace `best` by the continuation of an established voice
    // whose pitch is an octave (or two) away from it.
    // Returns true when `best` is a subharmonic of a voice already detected in this frame (fry /
    // alternating periods), which must not become a voice of its own.
    bool octaveGuard (Cand& best, int nDet) noexcept
    {
        for (int v = 0; v < kMaxVoices; ++v)
        {
            const Voice& V = voices_[(size_t) v];
            if (! V.active || ! V.confirmed || ! (V.f0 > 0.0f)) continue;
            const float q = std::log2 (best.f0 / V.f0);
            const float k = std::round (q);
            if (k == 0.0f || std::fabs (q - k) > 0.05f) continue;
            if (k < 0.0f)
                for (int d = 0; d < nDet; ++d)
                {
                    // a candidate an octave below a voice found in this frame, whose fundamental is much
                    // weaker than that voice's (< 50 %): its subharmonic (fry / alternating periods), not
                    // a note of its own (a real lower-octave chord note has a strong fundamental)
                    const Detection& U = det_[(size_t) d];
                    if (std::fabs (std::log2 (U.f0 / V.f0)) < 0.03f && firstPartialAmp (best) < 0.5f * U.a1)
                    { det_[(size_t) d].subharm = true; return true; }
                }
            Cand c;
            evalCandidate (V.f0, c, true);
            const float old = c.score > 0.0f ? c.score * 1.15f : 0.0f;
            bool keepOld = old >= 0.6f * best.score;
            if (k > 0.0f && keepOld)
            {
                // the voice's own fundamental is still strong (>= 50 % of the new pitch's): a real note an
                // octave above it (octave chord), not a weak-fundamental octave error
                const int e = findNearest (V.f0, tolTight (V.f0));
                const float aOld = e >= 0 ? peaks_[(size_t) elig_[(size_t) e]].amp : 0.0f;
                if (aOld >= 0.5f * firstPartialAmp (best)) keepOld = false;
            }
            if (k > 0.0f && ! keepOld) continue;   // higher octave clearly better: a real leap up
            if (k < 0.0f && ! keepOld)
            {
                // lower octave: real only if its odd partials (absent from the old pitch) are strong
                const float tot = best.odd + best.even;
                keepOld = tot > 0.0f && best.odd < 0.45f * tot && old > 0.0f;
            }
            if (keepOld)
            {
                c.prior = true;
                c.score = old;
                best = c;
                return false;
            }
        }
        return false;
    }

    // Time-domain RMS of one detected voice from the partials assigned to it (detHits_).
    // A sinusoid of amplitude A gives an FFT peak |X| = A * N/2 * cg (Hann coherent gain
    // cg = 0.5); Peak::amp is |X| * 2 / (N * cg) = A, corrected for scalloping, so a voice's
    // RMS is sqrt (sum A_k^2 / 2). One full-scale sine reads 0.707. Allocation-free.
    float voiceRms (const Detection& D) const noexcept
    {
        double s = 0.0;
        for (int h = 0; h < D.hitCount; ++h)
        {
            const float a = peaks_[(size_t) detHits_[(size_t) (D.hitStart + h)]].amp;
            s += (double) a * (double) a;
        }
        return (float) std::sqrt (0.5 * s);
    }

    // ~30 cents, but never more than 8 % of the harmonic spacing (high partials of other voices)
    float tolLoose (float f, float f0) const noexcept { return std::max (std::min (f * 0.0175f, 0.08f * f0), 1.2f); }
    float tolTight (float f) const noexcept { return std::max (f * 0.006f, 0.15f * binHz_); }  // ~10 cents

    // nearest unused eligible peak within tol of f, returns index into elig_ or -1
    int findNearest (float f, float tol) const noexcept
    {
        int lo = 0, hi = nElig_;
        while (lo < hi)
        {
            const int mid = (lo + hi) >> 1;
            if (eligF_[(size_t) mid] < f) lo = mid + 1; else hi = mid;
        }
        int best = -1; float bd = tol;
        for (int e = lo; e < nElig_; ++e)
        {
            const float d = eligF_[(size_t) e] - f;
            if (d > bd) break;
            if (! eligUsed_[(size_t) e] && d <= bd) { bd = d; best = e; }
        }
        for (int e = lo - 1; e >= 0; --e)
        {
            const float d = f - eligF_[(size_t) e];
            if (d > bd) break;
            if (! eligUsed_[(size_t) e] && d <= bd) { bd = d; best = e; }
        }
        return best;
    }

    void matchHarmonics (float f0, Cand& c, bool tight) const noexcept
    {
        c.n = 0;
        const int K = std::min (kMaxHarm, (int) (fTop_ / f0));
        const float* ef = eligF_.data();
        int pos = 0;
        for (int k = 1; k <= K; ++k)
        {
            const float t = (float) k * f0;
            const float tol = tight ? tolTight (t) : tolLoose (t, f0);
            // harmonics increase monotonically: walk the sorted list instead of searching
            while (pos < nElig_ && ef[pos] < t - tol) ++pos;
            int e = -1; float bd = tol;
            for (int j = pos; j < nElig_ && ef[j] <= t + tol; ++j)
            {
                const float d = std::fabs (ef[j] - t);
                if (d <= bd && ! eligUsed_[(size_t) j]) { bd = d; e = j; }
            }
            if (e < 0 && tight && k <= 3)
            {
                // low partials disturbed by a close neighbour: accept them loosely, they get
                // little weight in the f0 fit anyway, but they must count as present
                e = findNearest (t, tolLoose (t, f0));
                if (e >= 0)
                {
                    const Peak& P = peaks_[(size_t) elig_[(size_t) e]];
                    if (P.cons * P.iso >= 0.5f) e = -1;
                }
            }
            if (e < 0) continue;
            c.idx[c.n] = e; c.k[c.n] = k; ++c.n;
        }
    }

    void evalCandidate (float f0, Cand& c, bool prior) const noexcept
    {
        c.score = -1.0f;
        matchHarmonics (f0, c, false);
        if (c.n == 0) return;
        if (c.n >= 2)
        {
            const float f1 = robustF0 (c, f0);
            if (std::fabs (f1 / f0 - 1.0f) < 0.012f) f0 = f1;
        }
        for (int pass = 0; pass < 2; ++pass)
        {
            matchHarmonics (f0, c, true);
            if (c.n == 0) return;
            if (c.n >= 2) f0 = robustF0 (c, f0);
        }
        matchHarmonics (f0, c, true); // final set, consistent with the final f0
        if (c.n == 0) return;
        c.f0 = f0;

        float score = 0.0f, odd = 0.0f, even = 0.0f, a1 = 0.0f, amax = 0.0f;
        bool has2 = false;
        for (int h = 0; h < c.n; ++h)
        {
            const Peak& P = peaks_[(size_t) elig_[(size_t) c.idx[h]]];
            const int k = c.k[h];
            const float s = std::sqrt (P.amp) * (0.6f + 0.4f * P.cons) / std::sqrt ((float) k);
            score += s;
            if (k & 1) odd += s; else even += s;
            if (k == 1) a1 = P.amp;
            if (k == 2) has2 = true;
            amax = std::max (amax, P.amp);
        }
        if (a1 <= 0.0f && ! has2) return;                          // needs a 1st or 2nd partial
        if (c.n == 1)
        {
            // a lone partial is only a voice if it is a strong, clean pure tone
            const Peak& P = peaks_[(size_t) elig_[(size_t) c.idx[0]]];
            const bool ok = a1 > 0.0f && P.cons * P.iso > 0.7f
                            && (nDetSoFar_ == 0 ? a1 >= 0.2f * frameMaxAmp_ : a1 >= 0.5f * frameMaxAmp_);
            if (! ok) return;
        }
        if (a1 <= 0.0f) score *= prior ? 0.85f : 0.3f;             // missing fundamental (beating, masking)
        else if (a1 < 0.08f * amax) score *= 0.6f;                 // very weak fundamental
        if (c.n >= 3 && odd < 0.5f * even) score *= std::max (0.15f, 2.0f * odd / even); // subharmonic
        c.score = score;
        c.odd = odd; c.even = even;
    }

    // Weighted median of f_k / k (weights amp * reliability), then the weighted LS fit over the
    // partials that agree with it within 0.3 %. Robust to merged / shared partials.
    float robustF0 (const Cand& c, float fallback) const noexcept
    {
        float est[kMaxHarm], w[kMaxHarm];
        float wSum = 0.0f;
        for (int h = 0; h < c.n; ++h)
        {
            const Peak& P = peaks_[(size_t) elig_[(size_t) c.idx[h]]];
            est[h] = P.freqHz / (float) c.k[h];
            w[h] = P.amp * P.cons * P.iso + 1.0e-12f;
            wSum += w[h];
        }
        // insertion sort by estimate (n <= 20)
        for (int i = 1; i < c.n; ++i)
        {
            const float e = est[i], ww = w[i];
            int j = i - 1;
            while (j >= 0 && est[j] > e) { est[j + 1] = est[j]; w[j + 1] = w[j]; --j; }
            est[j + 1] = e; w[j + 1] = ww;
        }
        float acc = 0.0f, med = fallback;
        for (int i = 0; i < c.n; ++i) { acc += w[i]; if (acc >= 0.5f * wSum) { med = est[i]; break; } }
        double sw = 0.0, swe = 0.0;
        for (int h = 0; h < c.n; ++h)
        {
            const Peak& P = peaks_[(size_t) elig_[(size_t) c.idx[h]]];
            const float k = (float) c.k[h];
            const float e = P.freqHz / k;
            if (std::fabs (e / med - 1.0f) > 0.003f) continue;
            const double ww = (double) (P.amp * P.cons * P.iso) * (double) (k * k); // LS weights for f/k
            sw += ww; swe += ww * e;
        }
        return sw > 0.0 ? (float) (swe / sw) : med;
    }

    //==========================================================================
    void trackVoices (const TunerParams& p, int nDet, int maxV)
    {
        for (auto& v : voices_) v.seen = false;

        // greedy nearest matching in semitones
        bool detUsed[kMaxVoices] {};
        for (int iter = 0; iter < nDet; ++iter)
        {
            float bd = 1.2f; int bv = -1, bdI = -1;
            for (int d = 0; d < nDet; ++d)
            {
                if (detUsed[d]) continue;
                const float dm = hzToMidi (det_[(size_t) d].f0, p.referenceA4);
                for (int v = 0; v < kMaxVoices; ++v)
                {
                    const Voice& V = voices_[(size_t) v];
                    if (! V.active || V.seen) continue;
                    const float dist = std::fabs (dm - V.hist[2]);
                    if (dist < bd) { bd = dist; bv = v; bdI = d; }
                }
            }
            if (bv < 0) break;
            detUsed[bdI] = true;
            Voice& V = voices_[(size_t) bv];
            V.seen = true; V.miss = 0; ++V.age;
            V.f0 = det_[(size_t) bdI].f0;
            V.hist[0] = V.hist[1]; V.hist[1] = V.hist[2]; V.hist[2] = hzToMidi (V.f0, p.referenceA4);
            {
                // median of 3 only as an outlier guard: the median lags one frame, which left
                // ~+-9 c of a 5.5 Hz vibrato in robot mode
                const float med = std::max (std::min (V.hist[0], V.hist[1]), std::min (std::max (V.hist[0], V.hist[1]), V.hist[2]));
                V.midi = std::fabs (V.hist[2] - med) < 0.25f ? V.hist[2] : med;
            }
            if (V.age >= 3) V.confirmed = true;
            V.conf = det_[(size_t) bdI].conf;
            det_[(size_t) bdI].voice = bv;
        }
        // births
        for (int d = 0; d < nDet; ++d)
        {
            if (detUsed[d]) continue;
            int slot = -1;
            for (int v = 0; v < kMaxVoices; ++v) if (! voices_[(size_t) v].active) { slot = v; break; }
            if (slot < 0) break;
            Voice& V = voices_[(size_t) slot];
            V = Voice {};
            V.active = true; V.seen = true; V.age = 1;
            V.f0 = det_[(size_t) d].f0; V.midi = hzToMidi (V.f0, p.referenceA4);
            V.hist[0] = V.hist[1] = V.hist[2] = V.midi;
            V.conf = det_[(size_t) d].conf;
            det_[(size_t) d].voice = slot;
        }
        // deaths (and keep at most maxV voices alive)
        const int hold = std::max (1, (int) std::lround (0.05f * frameRate_));
        int alive = 0;
        for (auto& V : voices_)
        {
            if (! V.active) continue;
            if (! V.seen && ++V.miss > hold) { V = Voice {}; continue; }
            if (! V.confirmed && ! V.seen && V.miss > 1) { V = Voice {}; continue; } // unconfirmed births die fast
            ++alive;
        }
        if (alive > maxV + 2)
            for (auto& V : voices_) if (V.active && ! V.seen && alive > maxV + 2) { V = Voice {}; --alive; }

        // corrections (polytune::VoiceCorrector, identical control law to the mono engine)
        const float base = std::isfinite (p.transposeSemis) ? p.transposeSemis : 0.0f;
        const float frameDt = 1.0f / frameRate_;
        for (int vi = 0; vi < kMaxVoices; ++vi)
        {
            Voice& V = voices_[(size_t) vi];
            if (! V.active) continue;
            if (V.seen)
            {
                // manual editor override (amount / humanize / flex / vibrato do not apply), else auto target
                float tgt = 0.0f;
                const bool ov = p.hooks != nullptr && p.hooks->overrideTarget (frameTime_, V.midi, tgt) && std::isfinite (tgt);
                if (V.age == 1) V.corrector.setSeed ((uint32_t) vi * 7919u + 17u);
                const CorrectionResult cr = V.corrector.process (V.midi, frameDt * (float) V.sinceSeen, p, ov, tgt);
                V.sinceSeen = 0;
                if (V.confirmed) { V.corr = cr.shift; V.ampGain = cr.ampGain; V.target = cr.target; }
                else { V.corr = 0.0f; V.ampGain = 1.0f; V.target = V.midi; }
                float nf = 0.0f, ng = 1.0f;   // note editor: per-note formant / gain of the note this voice sings
                if (p.hooks != nullptr && p.hooks->noteExtras (frameTime_, V.midi, nf, ng) && std::isfinite (nf) && std::isfinite (ng))
                {
                    V.noteGain = ng < 0.0f ? 0.0f : (ng > 16.0f ? 16.0f : ng);
                    V.noteInvPhi = (nf == 0.0f) ? 1.0f : std::exp2 (-(nf < -24.0f ? -24.0f : (nf > 24.0f ? 24.0f : nf)) / 12.0f);
                }
                else { V.noteGain = 1.0f; V.noteInvPhi = 1.0f; }
            }
            ++V.sinceSeen;
            const float semis = V.confirmed ? V.corr + base : base;
            V.ratio = (semis == 0.0f) ? 1.0f : std::exp2 (semis / 12.0f);
            // shape-invariant phase offset of this voice (fundamental phase out - in, wrapped)
            if (V.f0 > 0.0f)
                V.dphi = princArg (V.dphi + 6.28318530717959f * V.f0 * (V.ratio - 1.0f) * (float) hop_ / (float) sr_);
        }
    }

    //==========================================================================
    void assignPartials (int nPeaks)
    {
        for (int i = 0; i < nPeaks; ++i) peaks_[(size_t) i].voice = -1;
        // partials found by the estimator
        for (int d = 0; d < kMaxVoices && d < curNDet_; ++d)
        {
            const Detection& D = det_[(size_t) d];
            if (D.voice < 0 || ! voices_[(size_t) D.voice].confirmed) continue; // births don't steal partials
            for (int h = 0; h < D.hitCount; ++h)
                peaks_[(size_t) detHits_[(size_t) (D.hitStart + h)]].voice = D.voice;
        }
        // everything else: nearest harmonic of any active voice, if close enough
        int act[kMaxVoices]; int nAct = 0;
        for (int v = 0; v < kMaxVoices; ++v)
            if (voices_[(size_t) v].active && voices_[(size_t) v].confirmed && voices_[(size_t) v].f0 > 0.0f) act[nAct++] = v;
        if (nAct == 0) return;
        bool half[kMaxVoices] {};
        for (int d = 0; d < kMaxVoices && d < curNDet_; ++d)
            if (det_[(size_t) d].subharm && det_[(size_t) d].voice >= 0) half[det_[(size_t) d].voice] = true;
        for (int i = 0; i < nPeaks; ++i)
        {
            Peak& P = peaks_[(size_t) i];
            if (P.voice >= 0) continue;
            float bd = 0.25f; int bv = -1;
            for (int a = 0; a < nAct; ++a)
            {
                const float f0 = voices_[(size_t) act[a]].f0;
                const float q = P.freqHz / f0;
                if (q < 0.75f) continue;
                // a suppressed subharmonic (octave guard, fry): half-integer multiples follow the voice
                const float d = half[act[a]] ? std::fabs (2.0f * q - std::round (2.0f * q))
                                             : std::fabs (q - std::round (q));
                if (d < bd) { bd = d; bv = act[a]; }
            }
            P.voice = bv;
        }
    }

    //==========================================================================
    // Harmonic-guided region splitting: when a tracked voice predicts a partial inside another
    // peak's region (two partials closer than the window can resolve as separate maxima) and
    // there is real energy at that position, the region is cut at the midpoint so each part
    // moves with its own voice. Pseudo-peaks are appended after the real ones.
    int splitRegions (int nPeaks)
    {
        int act[kMaxVoices]; int nAct = 0;
        for (int v = 0; v < kMaxVoices; ++v)
            if (voices_[(size_t) v].active && voices_[(size_t) v].confirmed && voices_[(size_t) v].f0 > 0.0f) act[nAct++] = v;
        if (nAct < 2) return nPeaks;
        const int cap = (int) peaks_.size();
        int n = nPeaks;
        const float* m = mag_.data();
        for (int i = 0; i < nPeaks && n < cap; ++i)
        {
            Peak& P = peaks_[(size_t) i];
            if (P.hi - P.lo < 3) continue;
            for (int a = 0; a < nAct && n < cap; ++a)
            {
                const int v = act[a];
                if (v == P.voice) continue;
                const float f0b = voices_[(size_t) v].f0 / binHz_; // f0 in bins
                const int h = (int) std::lround (P.freqBin / f0b);
                for (int hh = std::max (1, h - 1); hh <= h + 1; ++hh)
                {
                    const float pb = (float) hh * f0b;
                    if (std::fabs (pb - P.freqBin) < 1.5f) continue;
                    if (pb < (float) P.lo + 0.5f || pb > (float) P.hi - 0.5f) continue;
                    const int qb = std::clamp ((int) std::lround (pb), P.lo, P.hi);
                    if (m[qb] < 0.25f * m[P.bin]) continue;
                    Peak& Q = peaks_[(size_t) n];
                    Q = P;
                    Q.bin = qb; Q.voice = v;
                    Q.freqBin = std::fabs (instBin_[(size_t) qb] - pb) < 0.7f ? instBin_[(size_t) qb] : pb;
                    Q.freqHz = Q.freqBin * binHz_;
                    const int b = (int) std::floor (0.5f * (P.freqBin + pb));
                    if (pb > P.freqBin)
                    {
                        if (b < P.bin || b >= qb) continue;
                        Q.lo = b + 1; Q.hi = P.hi; P.hi = b;
                    }
                    else
                    {
                        if (b < qb || b >= P.bin) continue;
                        Q.hi = b; Q.lo = P.lo; P.lo = b + 1;
                    }
                    ++n;
                    break;
                }
            }
        }
        return n;
    }

    //==========================================================================
    // Spectral envelope for formant preservation / shift, level- and phase-independent:
    //  1. log magnitudes of the spectral peaks (the upper hull: peaks more than 12 dB below the line
    //     through their neighbours, i.e. noise maxima between partials, are dropped), linearly
    //     interpolated across the bins, held constant beyond the first / last peak. Using only the
    //     peak tops makes the envelope steady on a steady sound (the valleys between partials change
    //     from frame to frame with the partials' relative phases and made the old envelope, and every
    //     formant gain, flutter by ~0.7 dB per frame = audible roughness / -35 dB THD+N), and
    //     independent of the input level. A lone sinusoid gets a flat envelope (gain 1).
    //  2. cepstral smoothing, lifter below the highest voice period.
    void computeEnvelope (float fHigh, int nPeaks)
    {
        const int N = N_, H = H_;
        int nh = 0;
        int* hull = hull_.data();
        const float floorMag = frameMaxMag_ * 1.0e-5f + 1.0e-20f;  // -100 dB re. the frame maximum
        auto lm = [&] (int i) { return std::log (mag_[(size_t) peaks_[(size_t) i].bin] + floorMag); };
        const float drop = 1.3862944f;              // ln 4 = 12 dB
        const float minMag = frameMaxMag_ * 3.1622777e-4f;          // peaks within 70 dB of the maximum
        for (int i = 0; i < nPeaks && nh < (int) hull_.size(); ++i)
        {
            const int bi0 = peaks_[(size_t) i].bin;
            const float mi = mag_[(size_t) bi0];
            if (mi < minMag) continue;
            // window sidelobes of a stronger neighbour are not part of the envelope (a lone sine would
            // otherwise get a "formant" bump). Hann sidelobes fall from -31 dB at 1.5 bins by 18 dB/oct;
            // anything below 2x that bound next to a stronger peak counts as a sidelobe.
            bool side = false;
            for (int j = i - 1; j >= 0 && ! side && bi0 - peaks_[(size_t) j].bin <= 24; --j)
            {
                const float d = (float) (bi0 - peaks_[(size_t) j].bin), q = 1.5f / d;
                side = mi < 0.056f * q * q * q * mag_[(size_t) peaks_[(size_t) j].bin];
            }
            for (int j = i + 1; j < nPeaks && ! side && peaks_[(size_t) j].bin - bi0 <= 24; ++j)
            {
                const float d = (float) (peaks_[(size_t) j].bin - bi0), q = 1.5f / d;
                side = mi < 0.056f * q * q * q * mag_[(size_t) peaks_[(size_t) j].bin];
            }
            if (side) continue;
            const float li = lm (i);
            // pop the top while it lies more than 12 dB below the line from the one before it to i
            while (nh >= 2)
            {
                const int a = hull[nh - 2], b = hull[nh - 1];
                const float ba = (float) peaks_[(size_t) a].bin, bb = (float) peaks_[(size_t) b].bin, bi = (float) peaks_[(size_t) i].bin;
                const float t = (bb - ba) / (bi - ba > 0.0f ? bi - ba : 1.0f);
                const float line = lm (a) + t * (li - lm (a));
                if (lm (b) < line - drop) --nh; else break;
            }
            hull[nh++] = i;
        }
        if (nh == 0)
        {
            for (int k = 0; k <= H; ++k) logEnv_[(size_t) k] = 0.0f;
            envValid_ = false;
            return;
        }
        {
            int h = 0;
            const int b0 = peaks_[(size_t) hull[0]].bin;
            const float l0 = lm (hull[0]);
            for (int k = 0; k <= H; ++k)
            {
                while (h + 1 < nh && peaks_[(size_t) hull[h + 1]].bin <= k) ++h;
                float v;
                if (k <= b0) v = l0;
                else if (h + 1 >= nh) v = lm (hull[nh - 1]);
                else
                {
                    const int ka = peaks_[(size_t) hull[h]].bin, kb = peaks_[(size_t) hull[h + 1]].bin;
                    const float t = (float) (k - ka) / (float) (kb - ka);
                    v = lm (hull[h]) + t * (lm (hull[h + 1]) - lm (hull[h]));
                }
                cepRe_[(size_t) k] = v; cepIm_[(size_t) k] = 0.0f;
            }
        }
        fft_.inverseReal (cepRe_.data(), cepIm_.data(), cep_.data());   // N * cepstrum
        const float fh = fHigh > 0.0f ? fHigh : 400.0f;
        int qc = (int) (0.6f * (float) sr_ / fh);
        { const int qLo = (int) (sr_ * 0.0006) > 6 ? (int) (sr_ * 0.0006) : 6, qHi = (int) (sr_ * 0.003) > 8 ? (int) (sr_ * 0.003) : 8;
          qc = qc < qLo ? qLo : (qc > qHi ? qHi : qc); }
        qc = std::min (qc, H - 1);
        const float invN = 1.0f / (float) N;
        cep_[0] *= invN;
        for (int q = 1; q < N - q && q <= H; ++q)
        {
            float w = 0.0f;
            if (q < qc) { const float x = (float) q / (float) qc; w = 0.5f + 0.5f * std::cos (3.14159265f * x); }
            cep_[(size_t) q] *= w * invN;
            cep_[(size_t) (N - q)] *= w * invN;
        }
        cep_[(size_t) H] = 0.0f;
        fft_.forwardReal (cep_.data(), cepRe_.data(), cepIm_.data());
        // temporal smoothing (40 ms, restarted at onsets) against peaks that come and go between frames
        const float ec = (envValid_ && ! onset_) ? std::exp (-1.0f / (0.04f * frameRate_)) : 0.0f;
        for (int k = 0; k <= H; ++k) logEnv_[(size_t) k] = ec * logEnv_[(size_t) k] + (1.0f - ec) * cepRe_[(size_t) k];
        envValid_ = true;
    }

    float envAt (float pos) const noexcept
    {
        pos = std::clamp (pos, 0.0f, (float) H_);
        const int i = std::min ((int) pos, H_ - 1);
        const float f = pos - (float) i;
        return logEnv_[(size_t) i] + f * (logEnv_[(size_t) (i + 1)] - logEnv_[(size_t) i]);
    }

    float envGain (float m, float s, float noteInvPhi = 1.0f) const noexcept
    {
        const float ip = invPhi_ * noteInvPhi;
        const float target = envMode_ == 1 ? m * ip : s * ip;
        const float g = std::exp (envAt (target) - envAt (s));
        return std::clamp (g, 0.063f, 8.0f);
    }

    //==========================================================================
    // gain: formant (envelope) correction for this whole region, one value per peak so the
    // main-lobe shape of the partial is kept (per-bin gains reshape the lobe -> AM / spurious tones).
    // Partials of a tracked voice are synthesised shape-invariantly: phase = input phase +
    // h * (accumulated fundamental phase offset), h = harmonic number. This keeps the relative
    // phases of the harmonics (the waveform shape, like PSOLA), so a voice keeps its crest factor
    // and its transients (no phasiness, no pre-echo, no peak build-up), and the frequency of
    // harmonic h moves by exactly h * (r - 1) * f0. Other peaks use classic peak phase locking.
    void synthRegion (const Peak& P, float r, float gain, const Voice* V)
    {
        const int H = H_;
        float* oR = outRe_.data();
        float* oI = outIm_.data();
        if (r == 1.0f)
        {
            if (gain == 1.0f)
                for (int m = P.lo; m <= P.hi; ++m) { oR[m] += re_[(size_t) m]; oI[m] += im_[(size_t) m]; }
            else
                for (int m = P.lo; m <= P.hi; ++m) { oR[m] += re_[(size_t) m] * gain; oI[m] += im_[(size_t) m] * gain; }
            return;
        }

        // Shift the whole region by an integer number of bins (Laroche & Dolson): the main lobe is
        // copied unchanged, the exact new frequency comes from the phase advance r * adv. (Linear
        // interpolation of the magnitudes at fractional offsets flattened the lobe: -0.6 dB level
        // loss and a +-0.15 dB flutter on a pure tone.)
        const float delta = P.freqBin * (r - 1.0f);
        const int kd = (int) std::lround (delta);
        const int mPeak = P.bin + kd;
        if (mPeak < 0 || mPeak > H) return; // shifted out of range
        const float ref = phase_[(size_t) P.bin];
        float phiPeak;
        if (V != nullptr && V->confirmed && V->f0 > 0.0f)
        {
            int h = (int) std::lround (P.freqHz / V->f0);
            if (h < 1) h = 1;
            phiPeak = ref + princArg ((float) h * V->dphi);
        }
        else
            phiPeak = onset_ ? ref : prevSyn_[(size_t) mPeak] + r * adv_[(size_t) P.bin];
        const int mStart = P.lo + kd < 0 ? 0 : P.lo + kd;
        const int mEnd = P.hi + kd > H ? H : P.hi + kd;
        for (int m = mStart; m <= mEnd; ++m)
        {
            const int src = m - kd;
            const float a = mag_[(size_t) src] * gain;
            const float ph = phiPeak + (phase_[(size_t) src] - ref);
            oR[m] += a * std::cos (ph);
            oI[m] += a * std::sin (ph);
        }
    }

    //==========================================================================
    void publishGui() noexcept
    {
        int n = 0;
        for (const auto& V : voices_)
        {
            if (! V.active || ! V.confirmed) continue;
            guiDet_[(size_t) n].store (V.midi, std::memory_order_relaxed);
            guiTgt_[(size_t) n].store (V.target, std::memory_order_relaxed);
            guiConf_[(size_t) n].store (V.seen ? V.conf : 0.0f, std::memory_order_relaxed);
            ++n;
        }
        for (int i = n; i < kMaxVoices; ++i)
        {
            guiConf_[(size_t) i].store (0.0f, std::memory_order_relaxed);
            guiDet_[(size_t) i].store (NAN, std::memory_order_relaxed);
            guiTgt_[(size_t) i].store (NAN, std::memory_order_relaxed);
        }
        guiCount_.store (n, std::memory_order_relaxed);
    }

    //==========================================================================
    int quality_ = 1;
    double sr_ = 0.0;
    int N_ = 0, H_ = 0, hop_ = 0, mask_ = 0;
    float binHz_ = 0.0f, frameRate_ = 0.0f, fTop_ = 0.0f, frameMaxAmp_ = 0.0f;
    float tonalTol_ = 0.35f;
    int nDetSoFar_ = 0;
    float voicedCons_ = 0.55f;
    int envMode_ = 0; float invPhi_ = 1.0f;
    double frameTime_ = 0.0;   // input-timeline time of the current analysis-window centre

    FFT fft_;
    std::vector<float> win_, synWin_, inRing_, frame_, ola_, outReady_;
    std::vector<float> re_, im_, mag_, prevMag_, phase_, prevPhase_, adv_, instBin_;
    std::vector<float> outRe_, outIm_, prevSyn_, logEnv_, cepRe_, cepIm_, cep_;
    int inPos_ = 0, hopCount_ = 0, readPos_ = 0;

    std::vector<Peak> peaks_;
    std::vector<int> elig_;
    std::vector<float> eligF_;
    std::vector<char> eligUsed_;
    std::vector<float> peakGain_;
    std::vector<int> hull_;
    float otherNorm_ = 1.0f, frameMaxMag_ = 0.0f;
    bool normLive_[kMaxVoices + 1] {};
    bool envValid_ = false, onset_ = false;
    double prevEnergy_ = 0.0;
    int nElig_ = 0;
    std::vector<int> detHits_;
    Detection det_[kMaxVoices] {};
    int curNDet_ = 0;
    Voice voices_[kMaxVoices] {};

    std::atomic<int> guiCount_ { 0 };
    std::atomic<float> peakAtomic_ { 0.0f };
    std::array<std::atomic<float>, kMaxVoices> guiDet_ {}, guiTgt_ {}, guiConf_ {};
    std::atomic<int> noiseAtomic_ { 0 };
    int noiseKind_ = 0;
    float noiseCentroid_ = 0.0f;
};

} // namespace polytune
