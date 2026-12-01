#pragma once
// =====================================================================================
//  Aligner: finds where a snippet of live input sits inside imported audio (IMPORT AUDIO's
//  "auto-align to the playing input"). JUCE-free; runs on a background thread (allocates).
//
//  Both signals are decimated to ~4 kHz (box average). The normalised cross-correlation
//      c(o) = sum_i live[i] ref[o + i] / (|live| * |ref[o .. o + n)|)
//  is evaluated for every offset o with one FFT convolution; the best o is refined to a
//  fraction of a sample with a parabola through its neighbours. The result is the shift that
//  moves the imported material onto the live input:
//      delta = liveT0 - (refT0 + o / rate)
//  ok only if the best c >= minQuality and the snippet is not silent.
// =====================================================================================
#include "../dsp/FFT.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace polytune::notes {

constexpr double kAlignRate = 4000.0;

// Factor for decimating `rate` to about kAlignRate (>= 1).
inline int alignDecimation (double rate) { const int k = (int) std::lround (rate / kAlignRate); return k < 1 ? 1 : k; }

// Box-average decimation by k (the last partial block is dropped).
inline std::vector<float> decimateForAlign (const float* x, size_t n, int k)
{
    std::vector<float> out;
    if (k < 1) k = 1;
    out.reserve (n / (size_t) k);
    for (size_t i = 0; i + (size_t) k <= n; i += (size_t) k)
    {
        double s = 0.0;
        for (int j = 0; j < k; ++j) s += x[i + (size_t) j];
        out.push_back ((float) (s / k));
    }
    return out;
}

struct AlignResult
{
    bool ok = false;
    double delta = 0.0;       // seconds to move the imported material by
    float quality = 0.0f;     // normalised correlation at the best offset (0..1)
};

// rate = sample rate of both decimated signals. The snippet must be shorter than the reference.
inline AlignResult alignOffset (const std::vector<float>& ref, const std::vector<float>& live, double rate,
                                double refT0, double liveT0, float minQuality = 0.5f)
{
    AlignResult res;
    const size_t nr = ref.size(), nl = live.size();
    if (nl < 64 || nr < nl || ! (rate > 0.0)) return res;
    double el = 0.0;
    for (float v : live) el += (double) v * v;
    if (el < 1.0e-10 * (double) nl) return res;   // silent snippet

    int n = 4;
    while ((size_t) n < nr + nl) n <<= 1;
    polytune::FFT fft (n);
    std::vector<float> a ((size_t) n, 0.0f), b ((size_t) n, 0.0f);
    std::vector<float> ar ((size_t) n / 2 + 1), ai ((size_t) n / 2 + 1), br ((size_t) n / 2 + 1), bi ((size_t) n / 2 + 1);
    std::copy (ref.begin(), ref.end(), a.begin());
    for (size_t i = 0; i < nl; ++i) b[i] = live[nl - 1 - i];          // reversed: convolution = correlation
    fft.forwardReal (a.data(), ar.data(), ai.data());
    fft.forwardReal (b.data(), br.data(), bi.data());
    for (size_t k = 0; k <= (size_t) n / 2; ++k)
    {
        const float r = ar[k] * br[k] - ai[k] * bi[k], i = ar[k] * bi[k] + ai[k] * br[k];
        ar[k] = r; ai[k] = i;
    }
    fft.inverseReal (ar.data(), ai.data(), a.data());
    // a[nl - 1 + o] = n * sum_i live[i] ref[o + i]
    std::vector<double> pre (nr + 1, 0.0);
    for (size_t i = 0; i < nr; ++i) pre[i + 1] = pre[i] + (double) ref[i] * ref[i];
    const size_t nOff = nr - nl + 1;
    std::vector<double> c (nOff, 0.0);
    size_t best = 0;
    double bestC = -1.0;
    for (size_t o = 0; o < nOff; ++o)
    {
        const double er = pre[o + nl] - pre[o];
        const double v = er > 1.0e-12 ? (double) a[nl - 1 + o] / (double) n / std::sqrt (er * el) : 0.0;
        c[o] = v;
        if (v > bestC) { bestC = v; best = o; }
    }
    // exact normalised correlation at the best offset (the FFT value is single precision)
    double dot = 0.0;
    for (size_t i = 0; i < nl; ++i) dot += (double) live[i] * ref[best + i];
    const double er = pre[best + nl] - pre[best];
    res.quality = er > 0.0 ? (float) (dot / std::sqrt (er * el)) : 0.0f;
    double frac = 0.0;
    if (best > 0 && best + 1 < nOff)
    {
        const double y0 = c[best - 1], y1 = c[best], y2 = c[best + 1];
        const double den = y0 - 2.0 * y1 + y2;
        if (den < 0.0) frac = std::max (-0.5, std::min (0.5, 0.5 * (y0 - y2) / den));
    }
    res.delta = liveT0 - (refT0 + ((double) best + frac) / rate);
    res.ok = res.quality >= minQuality;
    return res;
}

} // namespace polytune::notes
