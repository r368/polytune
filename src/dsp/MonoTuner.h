#pragma once
// =====================================================================================
//  PolyTune - MonoTuner
//  Monophonic real-time pitch correction ("Auto-Tune" style), plain C++17, no deps.
//
//  Signal flow (all per sample, so the output is independent of the block size):
//
//    in --> ring buffer (raw) ----------------------------------------+
//      \--> 8th-order Butterworth LP (~0.33*fs/D) --> full-rate LP ring --+--> refine
//                                                  \--> decimate by D --> YIN (coarse)
//
//  1. Pitch detection, every `hop` samples (~4 ms):
//     - coarse YIN (difference function + cumulative mean normalised difference, absolute
//       threshold, first-dip + local-min walk, parabolic interpolation) on the signal
//       decimated to ~11-12.6 kHz (D = round(fs/12000)), so a 20..30 Hz bass costs the same at
//       192 kHz as at 48 kHz. The YIN window ends at the newest sample.
//     - refinement at the full sample rate on the low-passed signal: the difference function is
//       scanned around D*tauCoarse and parabolically interpolated. This gives sub-cent precision.
//     - sensitivity (0..1) -> YIN threshold 0.05..0.30 and RMS gate -30..-75 dBFS, with hysteresis
//       (threshold x1.5 while voiced) and a one-hop hold before declaring "unvoiced".
//
//  2. Correction: polytune::VoiceCorrector (Correction.h, shared with PolyTuner) turns the
//     detected pitch into a shift in semitones: note centre tracking, target choice
//     (targetMidiFor + 10-cent note hysteresis), amount / tolerance / flex-tune / humanize /
//     onset grace, retune smoothing (retuneMs = 0 -> perfectly flat "robot" snap), natural
//     vibrato scaling, scale detune, created vibrato and its tremolo gain (applied per grain).
//     Manual overrides use manualRetuneMs and skip all of the above. transposeSemis is added
//     afterwards. A voicing gain (attack 3 ms,
//     release 15 ms) fades the total shift to 0 when the signal becomes unvoiced, so the
//     pitch ratio returns smoothly to 1.
//     Every analysis frame is stored with a time stamp in a small history, and each synthesis
//     grain uses the frame closest to the audio it reads, which aligns the control data with
//     the delayed audio (good for vibrato with fast retune).
//
//  3. Pitch shifting: streaming TD-PSOLA.
//     Synthesis grains are placed every P/(r*M) output samples, analysis positions advance by
//     P/M input samples (P = detected period, r = pitch ratio). M = 1 is classic PSOLA
//     (one grain per period, two-sided Hann window of +-1 period, asymmetric halves so the
//     windows sum to exactly 1). For very low notes whose period does not fit into the
//     latency budget, M > 1 grains per period are used (sub-period PSOLA): the output is still
//     exactly periodic at P/r but grains are shorter.
//     The analysis position is kept within one period of the "nominal" position (output time -
//     latency) by jumping +-P (= repeating / dropping a period, the essence of PSOLA).
//     Overlap-add uses an accumulated window sum and divides by max(sum, 0.5), which removes
//     the amplitude ripple of capped windows. Voiced grains have their window-weighted mean
//     removed (weights = the grain's share of the normalised sum, averaged over recent grains),
//     otherwise grains cut at arbitrary phases leave a pitch-dependent DC / sub-harmonic
//     component that costs headroom and adds distortion at high levels. The engine never
//     clips or limits; takeOutputPeak() reports the output peak.
//     Unvoiced / silent input: grains are taken from exactly (output time - latency) with a
//     fixed 5 ms spacing and ratio 1, so the output is bit-for-bit (up to float rounding) the
//     input delayed by latencySamples(). This is the "dry path" and it is inherently aligned.
//
//  4. Formants:
//     - preserveFormants = true : grains are not resampled -> spectral envelope preserved.
//     - formantShiftSemis      : each grain is read at speed g = 2^(formantShift/12) (Hermite
//       interpolation) before overlap-add, moving the envelope by g independently of pitch.
//       Applied to unvoiced material too, so the voice character stays consistent.
//     - preserveFormants = false: grains are resampled by g = r * 2^(formantShift/12), i.e.
//       formants move with the pitch (classic resampling "chipmunk" shifter).
//
//  Manual editor (TunerParams::hooks): every hop calls hooks->onDetected(time, &midi, &amp, 1)
//  for voiced frames (count 0 and amplitudes nullptr for unvoiced), and hooks->overrideTarget() may replace the
//  auto target; overridden targets bypass hysteresis/amount/humanize and are smoothed with
//  manualRetuneMs. time = blockStartTime + (analysis window centre - first sample of this
//  process() call) / fs, so it may be negative; it is exact for any block size.
//  amp = RMS of the raw full-rate input over the analysis window centred on that time: a
//  Hann-weighted mean square over a whole number of detected periods (as many as fit in the
//  refinement span Wr + P), so a steady tone reads a ripple-free level (full-scale sine ~0.707).
//
//  Breath / sibilant protection (TunerParams::breathProtect): every hop the newest 8 ms of raw
//  input are classified (polytune::classifyNoise: YIN voicing + aperiodicity, zero-crossing rate,
//  spectral centroid from the first-difference energy). Frames classified as breath / sibilant are
//  synthesised with formant factor 1 (no formant shift), so with gain 0 dB they are the input
//  delayed by latencySamples() bit for bit; breathGainDb / deEss set a gain (one-pole, 5 ms) applied
//  to those grains. The voiced shift still fades out with the 15 ms voicing release, and grain
//  overlap-add crossfades the boundaries.
//
//  Octave guard (TunerParams::octaveGuard): a YIN candidate an octave (or two) away from the period
//  of the previous voiced frame (within 120 ms) is only taken when the old period has become
//  implausible: an octave DOWN needs CMND(old lag) >= 0.6 (the old period is gone, not just a
//  subharmonic / alternating-period fry), an octave UP needs CMND(new) <= CMND(old) + 0.02 (as
//  periodic as the old period, not a weak fundamental). Either must hold for 2 consecutive hops
//  (hysteresis); otherwise the dip at the old lag is used. getConfidence() = 1 - CMND at the
//  chosen lag (0 when unvoiced).
//
//  Latency: constant, 22 ms by default (latencySamples() = round(0.022 * fs)); setLatencyMs() before
//  prepare() selects a lower value for live tracking (see kLiveLatencyMs): grains are then capped to
//  fit (sub-period PSOLA for low notes) and the unvoiced pass-through spacing shrinks so the dry path
//  stays exactly latencySamples() late.
//  Real-time safety: all memory is allocated in prepare(); process() does no allocation, no
//  locks, no system calls. getDetected() reads two std::atomic<float> and is GUI-thread safe.
// =====================================================================================

#include "Correction.h"
#include "TunerParams.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace polytune {

class MonoTuner : public TunerEngine
{
public:
    static constexpr double kLatencyMs    = 22.0;   // constant engine latency
    static constexpr float  kMinFreqLimit = 20.0f;  // buffers are sized for this lowest pitch
    static constexpr double kHopMs        = 4.0;    // analysis hop
    static constexpr double kPassPeriodMs = 5.0;    // grain spacing for unvoiced pass-through
    static constexpr float  kNoteHyst     = 0.10f;  // semitones of note-choice hysteresis
    static constexpr double kLiveLatencyMs = 6.0;   // ultra-low latency live mode (see README / tests/mono/test_live_latency.cpp)
    static constexpr double kMinLatencyMs  = 3.0;
    static constexpr double kLiveGrainFloor = 0.15;  // smallest grain budget (fraction) when reserving half a period

    MonoTuner() = default;

    static constexpr double kOfflineLatencyMs = 80.0;  // HQ render: room for whole-period grains down to ~25 Hz

    // Engine latency in ms (takes effect at the next prepare()). 22 ms = studio default. Values above
    // 22 ms (up to kOfflineLatencyMs) are for offline renders: the grain budget grows with it, so low
    // notes keep classic one-grain-per-period PSOLA instead of sub-period grains.
    void setLatencyMs (double ms) noexcept
    {
        latencyMs = std::isfinite (ms) ? (ms < kMinLatencyMs ? kMinLatencyMs : (ms > kOfflineLatencyMs ? kOfflineLatencyMs : ms)) : kLatencyMs;
    }
    double getLatencyMs() const noexcept { return latencyMs; }

    // ---------------------------------------------------------------------------------
    void prepare (double sampleRate, int maxBlockSize) override
    {
        (void) maxBlockSize; // processing is per sample; any block size works
        fs = (sampleRate > 1000.0 && std::isfinite (sampleRate)) ? sampleRate : 44100.0;

        D        = std::max (1, (int) std::lround (fs / 12000.0));
        fsd      = fs / (double) D;
        hopDec   = std::max (1, (int) std::lround (kHopMs * 0.001 * fsd));
        hop      = hopDec * D;
        hopsPerSec = (float) (fs / (double) hop);
        latency  = (int) std::lround (latencyMs * 0.001 * fs);
        // Unvoiced pass-through grains must fit the latency exactly: s - n <= passPeriod and the grain
        // reads up to hR = passPeriod past its centre, so latency >= 2 passPeriod + 3.
        passPeriod = std::max (8.0, std::round (kPassPeriodMs * 0.001 * fs));
        { const double cap = std::floor (((double) latency - 6.0) * 0.5); if (passPeriod > cap) passPeriod = cap > 8.0 ? cap : 8.0; }
        maxPeriod  = fs / (double) kMinFreqLimit;

        tauMaxAlloc = (int) std::ceil (fsd / (double) kMinFreqLimit) + 2;
        wMaxDec     = std::max ((tauMaxAlloc + 1) / 2, (int) std::ceil (0.012 * fsd)) + 2;
        wRefMin     = std::max (16, (int) std::lround (0.005 * fs));
        wRefMax     = std::max (wRefMin, (int) std::lround (0.012 * fs));

        const int maxLagFull = (int) std::ceil (maxPeriod * 1.1) + 4 * D + 16;

        inSize  = nextPow2 (3 * latency + 2 * (int) std::ceil (maxPeriod) + 1024);
        olaSize = nextPow2 (2 * latency + 1024);
        lpSize  = nextPow2 (wRefMax + maxLagFull + 64);
        decSize = nextPow2 (wMaxDec + tauMaxAlloc + 64);

        inBuf.assign ((size_t) inSize, 0.0f);
        olaBuf.assign ((size_t) olaSize, 0.0f);
        wBuf.assign ((size_t) olaSize, 0.0f);
        lpBuf.assign ((size_t) lpSize, 0.0f);
        decBuf.assign ((size_t) decSize, 0.0f);
        yinX.assign ((size_t) (wMaxDec + tauMaxAlloc + 8), 0.0f);
        yinD.assign ((size_t) (tauMaxAlloc + 8), 0.0f);
        yinC.assign ((size_t) (tauMaxAlloc + 8), 1.0f);
        refX.assign ((size_t) (wRefMax + maxLagFull + 8), 0.0f);
        frames.assign ((size_t) kFrameRing, Frame {});
        grainW.assign ((size_t) olaSize, 0.0f);
        grainV.assign ((size_t) olaSize, 0.0f);

        designFilter();
        prepared = true;
        reset();
    }

    // ---------------------------------------------------------------------------------
    void reset() override
    {
        std::fill (inBuf.begin(), inBuf.end(), 0.0f);
        std::fill (olaBuf.begin(), olaBuf.end(), 0.0f);
        std::fill (wBuf.begin(), wBuf.end(), 0.0f);
        std::fill (lpBuf.begin(), lpBuf.end(), 0.0f);
        std::fill (decBuf.begin(), decBuf.end(), 0.0f);
        for (auto& b : biq) b.z1 = b.z2 = 0.0;

        n = 0; decCount = 0; decPhase = 0; hopPhase = 0;
        frameCount = 0; lastTc = -1.0e18;

        voiced = false; unvoicedRun = 0; period = 0.0; detMidi = 0.0f;
        lastGoodPeriod = 0.0; hopsSinceGood = 1000; octRun = 0; noiseGain = 1.0f; noiseKind = 0;
        confAtomic.store (0.0f, std::memory_order_relaxed);
        noiseAtomic.store (0, std::memory_order_relaxed);
        corr = 0.0f; vGain = 0.0f; ampGain = 1.0f; hopsSinceRaw = 1;
        corrector.reset();

        sPrev = -passPeriod; sNext = 0.0; aPrev = 0.0; prevHR = passPeriod; prevActive = false; meanCount = 0;
        nextCreate = std::numeric_limits<int64_t>::min();

        detAtomic.store (std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
        tgtAtomic.store (std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
        shiftAtomic.store (0.0f, std::memory_order_relaxed);
    }

    // ---------------------------------------------------------------------------------
    void process (float* data, int numSamples, const TunerParams& params) override
    {
        if (data == nullptr || numSamples <= 0) return;
        if (! prepared) return; // pass-through untouched if never prepared

        cacheParams (params);
        blockStartN = n; // hook times are relative to the first sample of this call
        float blockPeak = 0.0f;

        const int64_t inMask  = inSize - 1;
        const int64_t lpMask  = lpSize - 1;
        const int64_t decMask = decSize - 1;
        const int64_t olaMask = olaSize - 1;

        for (int i = 0; i < numSamples; ++i)
        {
            float x = data[i];
            if (! std::isfinite (x)) x = 0.0f;
            x = std::clamp (x, -64.0f, 64.0f);

            inBuf[(size_t) (n & inMask)] = x;

            // anti-alias low-pass (also used for refinement at the full rate)
            double y = x;
            for (auto& b : biq) y = b.process (y);
            if (std::abs (y) < 1.0e-30) y = 0.0;
            lpBuf[(size_t) (n & lpMask)] = (float) y;

            if (++decPhase >= D)
            {
                decPhase = 0;
                decBuf[(size_t) (decCount & decMask)] = (float) y;
                ++decCount;
            }

            if (++hopPhase >= hop)
            {
                hopPhase = 0;
                analyse (params);
            }

            while (n >= nextCreate)
                createGrain();

            const size_t oi = (size_t) (n & olaMask);
            const float w = wBuf[oi];
            const float out = olaBuf[oi] / std::max (w, 0.5f);
            olaBuf[oi] = 0.0f;
            wBuf[oi] = 0.0f;
            data[i] = out;
            const float ao = std::fabs (out);
            if (ao > blockPeak) blockPeak = ao;
            ++n;
        }
        publishPeak (blockPeak);

        shiftAtomic.store (lastShift, std::memory_order_relaxed);
    }

    int latencySamples() const override { return latency; }

    float takeOutputPeak() noexcept override { return peakAtomic.exchange (0.0f, std::memory_order_relaxed); }

    int getDetected (float* detectedMidi, float* targetMidi, int maxCount) const override
    {
        if (maxCount < 1 || detectedMidi == nullptr || targetMidi == nullptr) return 0;
        detectedMidi[0] = detAtomic.load (std::memory_order_relaxed);
        targetMidi[0]   = tgtAtomic.load (std::memory_order_relaxed);
        return 1;
    }

    int getConfidence (float* conf, int maxCount) const override
    {
        if (conf == nullptr || maxCount < 1) return 0;
        conf[0] = confAtomic.load (std::memory_order_relaxed);
        return 1;
    }
    int noiseClass() const override { return noiseAtomic.load (std::memory_order_relaxed); }

    // ---- diagnostics (not part of TunerEngine) ----
    float currentShiftSemis() const { return shiftAtomic.load (std::memory_order_relaxed); }
    int   hopSize() const { return hop; }
    int   decimation() const { return D; }

private:
    // ---------------------------------------------------------------------------------
    struct Biquad
    {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        inline double process (double x)
        {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };

    struct Frame
    {
        double tc = 0.0;      // time (input sample index) this analysis describes
        float  period = 0.0f; // full-rate period in samples
        float  shift = 0.0f;  // total pitch shift in semitones
        float  gain = 1.0f;   // created-vibrato tremolo gain (<= 1)
        float  ngain = 1.0f;  // breath / de-ess gain
        bool   active = false;
        float  noteFmt = 0.0f, noteGain = 1.0f;   // note editor: per-note formant (st) / gain (PitchHooks::noteExtras)
        bool   noise = false; // breath / sibilant frame under protection: no formant processing
    };

    static constexpr int kFrameRing = 256;
    static constexpr int kMeanHist = 64;

    static int nextPow2 (int v) { int p = 1; while (p < v) p <<= 1; return p; }

    void designFilter()
    {
        // 8th-order Butterworth low-pass as 4 RBJ biquads.
        const double fc = std::min (0.33 * fsd, 0.45 * fs);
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

    void cacheParams (const TunerParams& p)
    {
        const float fmt = std::isfinite (p.formantShiftSemis) ? std::clamp (p.formantShiftSemis, -24.0f, 24.0f) : 0.0f;
        formantFactor = std::exp2 ((double) fmt / 12.0);
        preserveFormants = p.preserveFormants;
    }

    // ---------------------------------------------------------------------------------
    // Octave guard: returns the YIN lag to use (maybe the dip at the previous period), updating tf.
    template <class Interp>
    int octaveGuard (int best, double& tf, int tauMin, int tauMax, Interp&& interp)
    {
        const int guardHops = (int) std::lround (0.120 * (double) hopsPerSec);
        if (! (lastGoodPeriod > 0.0) || hopsSinceGood > guardHops) { octRun = 0; return best; }
        const double q = std::log2 (tf * (double) D / lastGoodPeriod);
        const double k = std::round (q);
        if (k == 0.0 || std::fabs (q - k) > 0.15) { octRun = 0; return best; }
        // the candidate's own lag moved back to the previous octave (does not drift with jitter)
        const double tPrev = tf / std::exp2 (k);
        const int lo = std::max (tauMin > 1 ? tauMin : 2, (int) std::floor (tPrev * 0.94));
        const int hi = std::min (tauMax - 1, (int) std::ceil (tPrev * 1.06));
        if (lo >= hi) { octRun = 0; return best; }
        int bm = lo;
        for (int t = lo + 1; t <= hi; ++t) if (yinC[(size_t) t] < yinC[(size_t) bm]) bm = t;
        const float cPrev = yinC[(size_t) bm], cNew = yinC[(size_t) best];
        bool accept = k > 0.0 ? cPrev >= 0.6f : cNew <= cPrev + 0.02f;
        if (accept) { if (++octRun < 2) accept = false; }
        else octRun = 0;
        if (accept) { octRun = 0; return best; }
        tf = interp (bm);
        return bm;
    }

    // ---------------------------------------------------------------------------------
    // Full-rate refinement of the period around k0 (full-rate samples). Returns <= 0 on failure.
    double refinePeriod (double k0)
    {
        const int Wr = std::clamp ((int) std::lround (1.5 * k0), wRefMin, wRefMax);
        const int R  = D + 2 + (int) (0.015 * k0);
        const int maxLag = (int) refX.size() - Wr - 4;
        const int kLo = std::max (2, (int) std::floor (k0) - R);
        const int kHi = std::min (maxLag, (int) std::ceil (k0) + R);
        if (kHi - kLo < 3) return k0;

        const int span = Wr + kHi + 2;
        if ((int64_t) span > n + 1) return k0; // not enough history yet
        const int64_t lpMask = lpSize - 1;
        const int64_t start = n - span + 1;
        for (int i = 0; i < span; ++i) refX[(size_t) i] = lpBuf[(size_t) ((start + i) & lpMask)];

        const float* xe = refX.data() + (span - Wr); // newest Wr samples
        auto dAt = [&] (int k) -> double
        {
            const float* xl = xe - k;
            double s = 0.0;
            for (int j = 0; j < Wr; ++j) { const double df = (double) xe[j] - (double) xl[j]; s += df * df; }
            return s;
        };

        const int step = std::max (1, D / 4);
        int kb = kLo; double db = 1.0e300;
        for (int k = kLo; k <= kHi; k += step) { const double dv = dAt (k); if (dv < db) { db = dv; kb = k; } }
        int kf = kb; double dfb = db;
        for (int k = std::max (kLo, kb - step + 1); k <= std::min (kHi, kb + step - 1); ++k)
            if (k != kb) { const double dv = dAt (k); if (dv < dfb) { dfb = dv; kf = k; } }

        if (kf <= kLo || kf >= kHi) return k0; // minimum on the border, keep coarse estimate
        const double dm = dAt (kf - 1), dp = dAt (kf + 1);
        const double den = dm - 2.0 * dfb + dp;
        double delta = 0.0;
        if (den > 0.0) delta = std::clamp (0.5 * (dm - dp) / den, -1.0, 1.0);
        lastWr = Wr;
        return (double) kf + delta;
    }

    // ---------------------------------------------------------------------------------
    void analyse (const TunerParams& p)
    {
        const float minF = std::isfinite (p.minFreqHz) ? std::clamp (p.minFreqHz, kMinFreqLimit, 1000.0f) : 30.0f;
        const float maxHzLimit = (float) std::min (4000.0, fsd * 0.25);
        const float maxLo = minF * 1.5f < maxHzLimit ? minF * 1.5f : maxHzLimit;   // value maths (MSVC-safe)
        const float maxF = std::isfinite (p.maxFreqHz) ? (p.maxFreqHz < maxLo ? maxLo : (p.maxFreqHz > maxHzLimit ? maxHzLimit : p.maxFreqHz)) : 2000.0f;
        const int tauMax = std::min (tauMaxAlloc - 2, (int) std::ceil (fsd / (double) minF));
        const int tauMin = std::max (2, std::min (tauMax - 2, (int) std::floor (fsd / (double) maxF)));
        const int W = std::min (wMaxDec, std::max ((tauMax + 1) / 2, (int) std::ceil (0.012 * fsd)));
        const int N = W + tauMax + 1;
        const float sens = std::isfinite (p.sensitivity) ? std::clamp (p.sensitivity, 0.0f, 1.0f) : 0.5f;

        bool raw = false;
        double newPeriod = 0.0;
        float aper = -1.0f, cmndChosen = 1.0f;

        if (decCount >= (int64_t) N)
        {
            const int64_t decMask = decSize - 1;
            const int64_t start = decCount - N;
            for (int i = 0; i < N; ++i) yinX[(size_t) i] = decBuf[(size_t) ((start + i) & decMask)];

            const float* xe = yinX.data() + (N - W);
            double e = 0.0;
            for (int j = 0; j < W; ++j) e += (double) xe[j] * xe[j];
            const double rms = std::sqrt (e / (double) W);
            const double gate = std::pow (10.0, (-30.0 - 45.0 * (double) sens) / 20.0);
            float thr = 0.05f + 0.25f * sens;
            if (voiced) thr = std::min (0.5f, thr * 1.5f);

            if (rms > gate)
            {
                for (int tau = 1; tau <= tauMax; ++tau)
                {
                    const float* xl = xe - tau;
                    float s = 0.0f;
                    for (int j = 0; j < W; ++j) { const float df = xe[j] - xl[j]; s += df * df; }
                    yinD[(size_t) tau] = s;
                }
                yinC[0] = 1.0f;
                double run = 0.0;
                for (int tau = 1; tau <= tauMax; ++tau)
                {
                    run += yinD[(size_t) tau];
                    yinC[(size_t) tau] = run > 0.0 ? (float) (yinD[(size_t) tau] * (double) tau / run) : 1.0f;
                }
                int best = -1;
                {
                    float mn = 1.0e9f;
                    for (int tau = tauMin; tau <= tauMax; ++tau) if (yinC[(size_t) tau] < mn) mn = yinC[(size_t) tau];
                    aper = mn;
                }
                for (int tau = tauMin; tau <= tauMax; ++tau)
                {
                    if (yinC[(size_t) tau] < thr)
                    {
                        while (tau + 1 <= tauMax && yinC[(size_t) (tau + 1)] < yinC[(size_t) tau]) ++tau;
                        best = tau;
                        break;
                    }
                }
                if (best > 0 && best < tauMax)
                {
                    auto interp = [this] (int b0) -> double
                    {
                        double t = b0;
                        if (b0 > 1)
                        {
                            const double a = yinC[(size_t) (b0 - 1)], b = yinC[(size_t) b0], c = yinC[(size_t) (b0 + 1)];
                            const double den = a - 2.0 * b + c;
                            if (den > 0.0) t += std::clamp (0.5 * (a - c) / den, -1.0, 1.0);
                        }
                        return t;
                    };
                    double tf = interp (best);
                    if (p.octaveGuard)
                        best = octaveGuard (best, tf, tauMin, tauMax, interp);
                    cmndChosen = yinC[(size_t) best];
                    newPeriod = refinePeriod (tf * (double) D);
                    const double pMin = fs / (double) maxF * 0.85;
                    raw = std::isfinite (newPeriod) && newPeriod >= std::max (2.0, pMin) && newPeriod <= maxPeriod;
                }
            }
        }

        if (raw) { voiced = true; unvoicedRun = 0; period = newPeriod; lastGoodPeriod = newPeriod; hopsSinceGood = 0; }
        else
        {
            if (voiced && ++unvoicedRun >= 2) voiced = false;
            if (hopsSinceGood < 100000) ++hopsSinceGood;
            octRun = 0;
        }
        {
            float cf = 1.0f - cmndChosen;
            cf = cf < 0.0f ? 0.0f : (cf > 1.0f ? 1.0f : cf);
            if (raw) confAtomic.store (cf, std::memory_order_relaxed);
            else if (! voiced) confAtomic.store (0.0f, std::memory_order_relaxed);
        }

        // breath / sibilant classification of the newest 8 ms of raw input
        {
            const int L8 = std::max (16, (int) std::lround (0.008 * fs));
            const int64_t inMask = inSize - 1;
            double e = 0.0, ed = 0.0;
            int zc = 0;
            float prev = inBuf[(size_t) ((n - L8) & inMask)];
            for (int j = 0; j < L8; ++j)
            {
                const float x = inBuf[(size_t) ((n - L8 + 1 + j) & inMask)];
                e += (double) x * x;
                const double d = (double) x - (double) prev;
                ed += d * d;
                if ((x >= 0.0f) != (prev >= 0.0f)) ++zc;
                prev = x;
            }
            const float rmsDb = (float) (10.0 * std::log10 (e / (double) L8 + 1.0e-20));
            const float centroid = e > 1.0e-20 ? (float) (fs / (2.0 * 3.14159265358979323846) * std::sqrt (ed / e)) : 0.0f;
            const int kind = classifyNoise (voiced, rmsDb, centroid, -1.0f, (float) zc / (float) L8, aper);
            noiseKind = p.breathProtect ? kind : 0;
            noiseAtomic.store (kind, std::memory_order_relaxed);
            const float want = noiseGainFor (noiseKind, centroid, p);
            const float ga = std::exp (-1.0f / (hopsPerSec * 0.005f));
            noiseGain = ga * noiseGain + (1.0f - ga) * want;
            if (std::fabs (noiseGain - 1.0f) < 1.0e-6f && want == 1.0f) noiseGain = 1.0f;
        }

        // Centre of the analysis (refinement) window, in input samples, and as host time.
        const double delay = voiced ? 0.5 * ((double) lastWr + period) : 0.5 * ((double) wRefMin + passPeriod);
        const double centre = (double) n - delay;
        const double hostTime = p.blockStartTime + (centre - (double) blockStartN) / fs;

        const float hopSec = 1.0f / hopsPerSec;
        const float transpose = std::isfinite (p.transposeSemis) ? std::clamp (p.transposeSemis, -24.0f, 24.0f) : 0.0f;

        if (voiced)
        {
            if (raw)
            {
                detMidi = hzToMidi ((float) (fs / period), p.referenceA4 > 1.0f ? p.referenceA4 : 440.0f);
                float tgt = 0.0f;
                const bool manual = p.hooks != nullptr && p.hooks->overrideTarget (hostTime, detMidi, tgt) && std::isfinite (tgt);
                const CorrectionResult cr = corrector.process (detMidi, hopSec * (float) hopsSinceRaw, p, manual, tgt);
                corr = cr.shift;
                ampGain = cr.ampGain;
                hopsSinceRaw = 0;
            }
            const float att = std::exp (-hopSec / 0.003f);
            vGain = att * vGain + (1.0f - att);
        }
        else
        {
            if (corrector.isActive()) corrector.noteOff();
            hopsSinceRaw = 0;   // the next note's first frame counts as one hop
            const float rel = std::exp (-hopSec / 0.015f);
            vGain *= rel;
            if (vGain < 1.0e-3f) vGain = 0.0f;
        }
        if (hopsSinceRaw < 1000) ++hopsSinceRaw;

        const bool active = voiced || vGain > 0.0f;
        const float shift = active ? vGain * (corr + transpose) : 0.0f;
        lastShift = shift;

        if (p.hooks != nullptr)
        {
            if (voiced)
            {
                const float amp = windowRms (centre, (double) lastWr + period, period);
                p.hooks->onDetected (hostTime, &detMidi, &amp, 1);
            }
            else
                p.hooks->onDetected (hostTime, &detMidi, nullptr, 0);
        }

        // time stamp for grain lookup (kept monotonic)
        double tc = centre;
        if (tc <= lastTc) tc = lastTc + 1.0;
        lastTc = tc;

        Frame& f = frames[(size_t) (frameCount & (kFrameRing - 1))];
        f.tc = tc;
        f.period = active ? (float) period : (float) passPeriod;
        f.shift = shift;
        f.gain = active ? 1.0f + vGain * (ampGain - 1.0f) : 1.0f;
        f.active = active && period > 1.0;
        f.noteFmt = 0.0f; f.noteGain = 1.0f;
        if (p.hooks != nullptr)   // note editor: per-note formant / gain (unvoiced: the note covering this time)
        {
            float nf = 0.0f, ng = 1.0f;
            if (p.hooks->noteExtras (hostTime, voiced ? detMidi : std::numeric_limits<float>::quiet_NaN(), nf, ng)
                && std::isfinite (nf) && std::isfinite (ng))
            {
                f.noteFmt = nf < -24.0f ? -24.0f : (nf > 24.0f ? 24.0f : nf);
                f.noteGain = ng < 0.0f ? 0.0f : (ng > 16.0f ? 16.0f : ng);
            }
        }
        f.noise = noiseKind != 0;
        f.ngain = noiseGain;
        ++frameCount;

        if (voiced)
        {
            detAtomic.store (detMidi, std::memory_order_relaxed);
            tgtAtomic.store (detMidi + corr, std::memory_order_relaxed);
        }
        else
        {
            detAtomic.store (std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
            tgtAtomic.store (std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
        }
    }

    // RMS of the raw input around input position c: Hann-weighted mean square over a whole
    // number of periods P (as many as fit into span, at least one). With an integer number of
    // periods the Hann weighting cancels the 2f ripple of x^2, so a steady tone reads steadily.
    // The window [c - L/2, c + L/2] never extends past the newest sample when span <= 2 (n - c).
    float windowRms (double c, double span, double P) const
    {
        const double Pc = std::clamp (P, 2.0, maxPeriod);
        const double m  = std::max (1.0, std::floor (span / Pc + 1.0e-6));
        const double L  = std::max (4.0, m * Pc);
        const int64_t j0 = (int64_t) std::ceil (c - 0.5 * L);
        const int64_t j1 = std::min<int64_t> (n, (int64_t) std::floor (c + 0.5 * L));
        const int64_t mask = inSize - 1;
        const double k = 2.0 * 3.14159265358979323846 / L;
        double sw = 0.0, swx = 0.0;
        for (int64_t j = j0; j <= j1; ++j)
        {
            const double w = 0.5 + 0.5 * std::cos (k * ((double) j - c));
            const double x = inBuf[(size_t) (j & mask)];
            sw += w; swx += w * x * x;
        }
        return sw > 0.0 ? (float) std::sqrt (swx / sw) : 0.0f;
    }

    Frame lookupFrame (double t) const
    {
        Frame pass;
        pass.period = (float) passPeriod;
        if (frameCount == 0) return pass;
        const int64_t newest = frameCount - 1;
        const int64_t oldest = std::max<int64_t> (0, frameCount - kFrameRing + 1);
        int64_t i = newest;
        while (i > oldest && frames[(size_t) (i & (kFrameRing - 1))].tc > t) --i;
        const Frame& fi = frames[(size_t) (i & (kFrameRing - 1))];
        if (i < newest)
        {
            const Frame& fn = frames[(size_t) ((i + 1) & (kFrameRing - 1))];
            if (std::abs (fn.tc - t) < std::abs (fi.tc - t)) return fn;
        }
        return fi;
    }

    // ---------------------------------------------------------------------------------
    inline float readIn (double pos) const
    {
        const double fl = std::floor (pos);
        const int64_t i = (int64_t) fl;
        const float t = (float) (pos - fl);
        const int64_t m = inSize - 1;
        const float xm1 = inBuf[(size_t) ((i - 1) & m)];
        const float x0  = inBuf[(size_t) (i & m)];
        const float x1  = inBuf[(size_t) ((i + 1) & m)];
        const float x2  = inBuf[(size_t) ((i + 2) & m)];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * t + c2) * t + c1) * t + x0;
    }

    void createGrain()
    {
        const double s  = sNext;
        const double t0 = s - (double) latency; // nominal input position for this output time
        const Frame f = lookupFrame (t0);
        const bool active = f.active;
        const float grainGain = f.gain * f.ngain * f.noteGain;

        const double P = active ? std::clamp ((double) f.period, 2.0, maxPeriod) : passPeriod;
        const double r = active ? std::clamp (std::exp2 ((double) f.shift / 12.0), 0.25, 4.0) : 1.0;
        double g = preserveFormants ? formantFactor : r * formantFactor;
        if (f.noteFmt != 0.0f) g *= std::exp2 ((double) f.noteFmt / 12.0);
        if (f.noise) g = preserveFormants ? 1.0 : r;   // protected breath / sibilant: no formant processing
        g = std::clamp (g, 0.25, 4.0);

        const double Pout = P / r;
        // Grain size cap. In live mode (latency below the studio value) half a period is reserved so the
        // analysis position can stay centred on the nominal one (c up to +P/2): the average delay of
        // shifted voiced audio then equals latencySamples() (sub-period grains for low notes).
        double budget = (double) latency - 6.0;
        if (active && latencyMs < kLatencyMs - 1.0e-6)
        {
            const double b2 = budget - 0.5 * P;
            const double floorB = kLiveGrainFloor * budget;
            budget = b2 > floorB ? b2 : floorB;
        }
        const double Hcap = std::max (2.0, budget / (1.0 + g));
        const int M = std::max (1, (int) std::ceil (Pout / Hcap));
        const double ds = Pout / (double) M;   // synthesis spacing (output samples)
        const double da = P / (double) M;      // analysis step (input samples)
        const double inCap = da / g;           // keep input half-span <= one analysis step

        const double hL = std::max (1.0, std::min ({ s - sPrev, inCap, Hcap }));
        const double hR = std::max (1.0, std::min ({ ds, inCap, Hcap }));

        const double availMax = (double) n - 3.0 - hR * g; // newest usable grain centre
        double a;
        if (! active || ! prevActive)
        {
            a = std::min (t0, availMax);
        }
        else
        {
            a = aPrev + da;
            const double cHi = std::min (0.5 * P, availMax - t0);
            double c = a - t0;
            if (c > cHi)      c -= P * std::ceil ((c - cHi) / P);
            if (c < cHi - P)  c += P * std::ceil ((cHi - P - c) / P);
            if (c > cHi)      c -= P; // numerical safety
            a = t0 + c;
        }

        // overlap-add the grain
        const int64_t olaMask = olaSize - 1;
        const int64_t j0 = std::max<int64_t> (n, (int64_t) std::ceil (s - hL));
        const int64_t j1 = std::min<int64_t> (n + olaSize - 1, (int64_t) std::floor (s + hR));
        const double piL = 3.14159265358979323846 / hL, piR = 3.14159265358979323846 / hR;
        // Grains of a shifted voice are cut at arbitrary points of the waveform, so a grain shorter
        // than ~2 periods has a non-zero (window-weighted) mean; overlap-added at the new spacing these
        // means become a DC offset of up to 25 % of full scale (pure tone, +7 st) that moves with the
        // pitch: lost headroom, asymmetric clipping and low-frequency thumps. Remove each voiced
        // grain's weighted mean (only for whole-period grains, M == 1, so sub-period grains of very low
        // notes keep their fundamental). The unvoiced dry path stays bit-exact.
        // The output is sum (w v) / max (sum w, 0.5), so the mean is taken with the effective weight
        // w / max (w + w_neighbours, 0.5), the neighbours being the previous grain (its right half) and
        // the next grain (left half = hR in steady state). This also covers pitch-down, where the
        // windows leave gaps (sum w < 1) and the normalisation reshapes each grain.
        // For sub-period grains (M > 1, very low notes) the grain means carry the fundamental itself,
        // so only their average over the last M grains (one output period = the true DC) is removed.
        // Unvoiced grains are exact copies (bit-exact dry path) unless a formant shift resamples them;
        // then their means are removed as a running average over 8 grains (40 ms: a ~25 Hz DC blocker).
        const bool removeMean = active || g != 1.0;
        const double dl = s - sPrev;
        const double piPrev = 3.14159265358979323846 / prevHR;
        double sw = 0.0, swv = 0.0;
        for (int64_t j = j0; j <= j1; ++j)
        {
            const double u = (double) j - s;
            const double w = 0.5 + 0.5 * std::cos (u < 0.0 ? u * piL : u * piR);
            const size_t gi = (size_t) (j - j0);
            if (gi >= grainW.size()) break;
            if (w <= 0.0) { grainW[gi] = 0.0f; grainV[gi] = 0.0f; continue; }
            const float v = readIn (a + u * g);
            grainW[gi] = (float) w; grainV[gi] = v;
            if (removeMean)
            {
                double wn = 0.0;
                const double ul = u + dl;            // offset from the previous grain's centre
                if (ul >= 0.0 && ul < prevHR) wn += 0.5 + 0.5 * std::cos (ul * piPrev);
                const double ur = u - ds;            // offset from the next grain's centre
                if (ur <= 0.0 && ur > -hR) wn += 0.5 + 0.5 * std::cos (ur * piR);
                const double den = w + wn;
                const double e = w / (den > 0.5 ? den : 0.5);
                sw += e; swv += e * (double) v;
            }
        }
        float mean = 0.0f;
        if (removeMean && sw > 0.0)
        {
            const float gm = (float) (swv / sw);
            if (active != prevActive) meanCount = 0;
            meanHist[(size_t) (meanCount & (kMeanHist - 1))] = gm;
            ++meanCount;
            const int kWant = active ? M : 8;
            const int k = kWant < kMeanHist ? kWant : kMeanHist;
            const int use = meanCount < k ? meanCount : k;
            float acc = 0.0f;
            for (int q = 0; q < use; ++q) acc += meanHist[(size_t) ((meanCount - 1 - q) & (kMeanHist - 1))];
            mean = acc / (float) use;
        }
        for (int64_t j = j0; j <= j1 && (j - j0) < (int64_t) grainW.size(); ++j)
        {
            const size_t gi = (size_t) (j - j0);
            const float w = grainW[gi];
            if (w <= 0.0f) continue;
            const size_t oi = (size_t) (j & olaMask);
            olaBuf[oi] += w * (grainV[gi] - mean) * grainGain;
            wBuf[oi]   += w;
        }

        aPrev = a;
        prevHR = hR;
        prevActive = active;
        sPrev = s;
        sNext = s + ds;
        nextCreate = (int64_t) std::floor (sPrev);
    }

    // ---------------------------------------------------------------------------------
    bool prepared = false;
    double fs = 44100.0, fsd = 11025.0;
    int D = 4, hopDec = 44, hop = 176, latency = 970;
    float hopsPerSec = 250.0f;
    double passPeriod = 220.0, maxPeriod = 2205.0;
    int tauMaxAlloc = 0, wMaxDec = 0, wRefMin = 0, wRefMax = 0, lastWr = 256;

    int inSize = 0, olaSize = 0, lpSize = 0, decSize = 0;
    std::vector<float> inBuf, olaBuf, wBuf, lpBuf, decBuf, yinX, yinD, yinC, refX, grainW, grainV;
    std::vector<Frame> frames;
    std::array<Biquad, 4> biq {};

    int64_t n = 0, decCount = 0, frameCount = 0, blockStartN = 0;
    int decPhase = 0, hopPhase = 0;
    double lastTc = -1.0e18;

    // detector / control state
    bool voiced = false;
    int unvoicedRun = 0;
    double period = 0.0;
    float detMidi = 0.0f, corr = 0.0f, vGain = 0.0f, lastShift = 0.0f, ampGain = 1.0f;
    double lastGoodPeriod = 0.0, latencyMs = kLatencyMs;
    int hopsSinceGood = 1000, octRun = 0, noiseKind = 0;
    float noiseGain = 1.0f;
    std::atomic<float> confAtomic { 0.0f };
    std::atomic<int> noiseAtomic { 0 };
    int hopsSinceRaw = 1;
    VoiceCorrector corrector { kNoteHyst, 1u };

    // synthesis state
    double sPrev = 0.0, sNext = 0.0, aPrev = 0.0, prevHR = 1.0;
    bool prevActive = false;
    int64_t nextCreate = 0;
    std::array<float, kMeanHist> meanHist {};
    int meanCount = 0;
    double formantFactor = 1.0;
    bool preserveFormants = true;

    std::atomic<float> detAtomic { std::numeric_limits<float>::quiet_NaN() };
    std::atomic<float> tgtAtomic { std::numeric_limits<float>::quiet_NaN() };
    std::atomic<float> shiftAtomic { 0.0f };
    std::atomic<float> peakAtomic { 0.0f };

    void publishPeak (float pk) noexcept
    {
        float cur = peakAtomic.load (std::memory_order_relaxed);
        while (pk > cur && ! peakAtomic.compare_exchange_weak (cur, pk, std::memory_order_relaxed)) {}
    }
};

} // namespace polytune
