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
//  2. Target: targetMidiFor() (via a small 10-cent note hysteresis so a pitch sitting on the
//     boundary between two notes does not chatter), then the *correction* (target - detected,
//     in semitones) is smoothed with retuneCoeff(retuneMs, hopRate). retuneMs = 0 -> coeff 0 ->
//     instant hard snap. transposeSemis is added afterwards. A voicing gain (attack 3 ms,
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
//     the amplitude ripple of capped windows.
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
//  Latency: constant 22 ms (latencySamples() = round(0.022 * fs)).
//  Real-time safety: all memory is allocated in prepare(); process() does no allocation, no
//  locks, no system calls. getDetected() reads two std::atomic<float> and is GUI-thread safe.
// =====================================================================================

#include "TunerParams.h"

#include <algorithm>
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

    MonoTuner() = default;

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
        latency  = (int) std::lround (kLatencyMs * 0.001 * fs);
        passPeriod = std::max (8.0, std::round (kPassPeriodMs * 0.001 * fs));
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
        corr = 0.0f; vGain = 0.0f; haveNote = false; lastNote = 0;

        sPrev = -passPeriod; sNext = 0.0; aPrev = 0.0; prevActive = false;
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
            ++n;
        }

        shiftAtomic.store (lastShift, std::memory_order_relaxed);
    }

    int latencySamples() const override { return latency; }

    int getDetected (float* detectedMidi, float* targetMidi, int maxCount) const override
    {
        if (maxCount < 1 || detectedMidi == nullptr || targetMidi == nullptr) return 0;
        detectedMidi[0] = detAtomic.load (std::memory_order_relaxed);
        targetMidi[0]   = tgtAtomic.load (std::memory_order_relaxed);
        return 1;
    }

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
        bool   active = false;
    };

    static constexpr int kFrameRing = 256;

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
    // Target note choice with a small hysteresis around the previously chosen note.
    float chooseTarget (float det, const TunerParams& p)
    {
        float biased = det;
        if (haveNote)
            biased = det + std::clamp ((float) lastNote - det, -kNoteHyst, kNoteHyst);

        const float t = targetMidiFor (biased, p);
        const float amount = std::clamp (p.amount, 0.0f, 1.0f);

        if (! std::isfinite (t) || amount <= 1.0e-4f || t == biased)
        {
            haveNote = false;
            const float t2 = targetMidiFor (det, p);
            return std::isfinite (t2) ? t2 : det;
        }

        const int note = (int) std::lround (biased + (t - biased) / amount);
        haveNote = true;
        lastNote = note;
        if (std::abs ((float) note - det) * 100.0f <= p.humanizeCents) return det;
        return det + amount * ((float) note - det);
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
                    double tf = best;
                    if (best > 1)
                    {
                        const double a = yinC[(size_t) (best - 1)], b = yinC[(size_t) best], c = yinC[(size_t) (best + 1)];
                        const double den = a - 2.0 * b + c;
                        if (den > 0.0) tf += std::clamp (0.5 * (a - c) / den, -1.0, 1.0);
                    }
                    newPeriod = refinePeriod (tf * (double) D);
                    const double pMin = fs / (double) maxF * 0.85;
                    raw = std::isfinite (newPeriod) && newPeriod >= std::max (2.0, pMin) && newPeriod <= maxPeriod;
                }
            }
        }

        const bool onset = raw && ! voiced;
        if (raw) { voiced = true; unvoicedRun = 0; period = newPeriod; }
        else if (voiced && ++unvoicedRun >= 2) voiced = false;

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
                bool manual = false;
                if (p.hooks != nullptr && p.hooks->overrideTarget (hostTime, detMidi, tgt) && std::isfinite (tgt))
                    manual = true;            // manual note editor wins: no hysteresis/amount/humanize
                else
                    tgt = chooseTarget (detMidi, p);
                const float want = std::isfinite (tgt) ? tgt - detMidi : 0.0f;
                const float rtRaw = manual ? p.manualRetuneMs : p.retuneMs;
                const float rt = std::isfinite (rtRaw) ? rtRaw : 0.0f;
                const float coeff = retuneCoeff (rt, hopsPerSec);
                if (onset) corr = (coeff <= 0.0f) ? want : 0.0f;
                corr = coeff * corr + (1.0f - coeff) * want;
            }
            const float att = std::exp (-hopSec / 0.003f);
            vGain = att * vGain + (1.0f - att);
        }
        else
        {
            const float rel = std::exp (-hopSec / 0.015f);
            vGain *= rel;
            if (vGain < 1.0e-3f) { vGain = 0.0f; haveNote = false; }
        }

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
        f.active = active && period > 1.0;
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

        const double P = active ? std::clamp ((double) f.period, 2.0, maxPeriod) : passPeriod;
        const double r = active ? std::clamp (std::exp2 ((double) f.shift / 12.0), 0.25, 4.0) : 1.0;
        double g = preserveFormants ? formantFactor : r * formantFactor;
        g = std::clamp (g, 0.25, 4.0);

        const double Pout = P / r;
        const double Hcap = std::max (2.0, ((double) latency - 6.0) / (1.0 + g));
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
        for (int64_t j = j0; j <= j1; ++j)
        {
            const double u = (double) j - s;
            const double w = 0.5 + 0.5 * std::cos (u < 0.0 ? u * piL : u * piR);
            if (w <= 0.0) continue;
            const float v = readIn (a + u * g);
            const size_t oi = (size_t) (j & olaMask);
            olaBuf[oi] += (float) w * v;
            wBuf[oi]   += (float) w;
        }

        aPrev = a;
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
    std::vector<float> inBuf, olaBuf, wBuf, lpBuf, decBuf, yinX, yinD, yinC, refX;
    std::vector<Frame> frames;
    std::array<Biquad, 4> biq {};

    int64_t n = 0, decCount = 0, frameCount = 0, blockStartN = 0;
    int decPhase = 0, hopPhase = 0;
    double lastTc = -1.0e18;

    // detector / control state
    bool voiced = false;
    int unvoicedRun = 0;
    double period = 0.0;
    float detMidi = 0.0f, corr = 0.0f, vGain = 0.0f, lastShift = 0.0f;
    bool haveNote = false;
    int lastNote = 0;

    // synthesis state
    double sPrev = 0.0, sNext = 0.0, aPrev = 0.0;
    bool prevActive = false;
    int64_t nextCreate = 0;
    double formantFactor = 1.0;
    bool preserveFormants = true;

    std::atomic<float> detAtomic { std::numeric_limits<float>::quiet_NaN() };
    std::atomic<float> tgtAtomic { std::numeric_limits<float>::quiet_NaN() };
    std::atomic<float> shiftAtomic { 0.0f };
};

} // namespace polytune
