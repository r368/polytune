#pragma once
// =====================================================================================
//  WSOLA time stretching (JUCE-free; message / background thread, allocates).
//
//  renderWarped() writes y[i] for out sample o = outS0 + i (i < n) such that y follows the source
//  through a time map without changing pitch:
//      y(o) ~ src(map(o / rate) * rate)
//  Waveform Similarity Overlap-Add: periodic Hann frames of length L = 2H at a fixed synthesis
//  hop H (the windows sum to exactly 1). The source frame for each output frame is searched in
//  +-tol samples around its nominal position (the map of the frame centre) for the best
//  normalised cross-correlation with the "natural continuation" of the previous frame (previous
//  source position + H). The search runs on a 4x box-decimated copy first, then +-4 samples at the
//  full rate. Where the natural continuation is inside the tolerance it is taken directly (it is
//  the perfect match), so a map with slope 1 reproduces the source exactly (up to float rounding)
//  and costs no search.
//  Defaults at 48 kHz: H = 512 (10.7 ms), L = 1024, tol = 512 (covers the period of a 47 Hz voice).
// =====================================================================================
#include "TimeMap.h"

#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace polytune::notes {

struct WsolaConfig
{
    double hopSec = 0.01067;     // synthesis hop H (s)
    double tolSec = 0.01067;     // search tolerance (s)
};

// readSrc(s0, dst, len): source samples [s0, s0 + len) (zeros outside what exists).
using SourceReader = std::function<void (int64_t s0, float* dst, int len)>;

inline void renderWarped (const SourceReader& readSrc, const PiecewiseMap& outToSrc, double rate,
                          int64_t outS0, int n, float* out, const WsolaConfig& cfg = {})
{
    if (n <= 0 || out == nullptr) return;
    for (int i = 0; i < n; ++i) out[i] = 0.0f;
    if (! (rate > 0.0)) return;
    const int H = std::max (16, (int) std::lround (cfg.hopSec * rate));
    const int L = 2 * H;
    const int tol = std::max (4, (int) std::lround (cfg.tolSec * rate));
    constexpr int kDec = 4;
    const int Ld = L / kDec, told = tol / kDec;

    std::vector<float> win ((size_t) L);
    const double twoPi = 6.283185307179586476925;
    for (int i = 0; i < L; ++i) win[(size_t) i] = (float) (0.5 - 0.5 * std::cos (twoPi * i / L));   // periodic Hann

    // frames start at oF = o0 + k H, with o0 <= outS0 - L so every output sample is covered twice
    const int64_t o0 = outS0 - L;
    const int frames = (int) ((n + 2 * L) / H) + 2;
    std::vector<float> acc ((size_t) (frames * H + L), 0.0f);
    std::vector<float> seg ((size_t) (L + 2 * tol + 8)), nat ((size_t) L);
    std::vector<float> segD ((size_t) ((L + 2 * tol) / kDec + 4)), natD ((size_t) Ld + 2);
    int64_t prevA = 0;
    bool havePrev = false;
    for (int k = 0; k < frames; ++k)
    {
        const int64_t oF = o0 + (int64_t) k * H;
        const double centreSrc = outToSrc.map ((double) (oF + H) / rate) * rate;
        const int64_t nominal = (int64_t) std::llround (centreSrc) - H;
        int64_t a = nominal;
        if (havePrev)
        {
            const int64_t natural = prevA + H;
            if (natural == nominal) a = natural;
            else if (natural >= nominal - tol && natural <= nominal + tol)
            {
                // perfect match available - unless one side is silence: then the map's own position
                // keeps onsets and note ends on time (no drift of up to tol into or out of a note)
                readSrc (natural, nat.data(), L);
                readSrc (nominal, seg.data(), L);
                double en = 0.0, eo = 0.0;
                for (int i = 0; i < L; ++i) { en += (double) nat[(size_t) i] * nat[(size_t) i]; eo += (double) seg[(size_t) i] * seg[(size_t) i]; }
                const double quiet = 1.0e-7 * L;   // RMS ~ -70 dBFS
                // ... or the two see different amounts of an onset / note end (a transient inside the frame)
                a = (en < quiet || eo < quiet || en > 2.0 * eo || eo > 2.0 * en) ? nominal : natural;
            }
            else
            {
                readSrc (natural, nat.data(), L);
                readSrc (nominal - tol, seg.data(), L + 2 * tol);
                double en = 0.0;
                for (int i = 0; i < L; ++i) en += (double) nat[(size_t) i] * nat[(size_t) i];
                if (en > 1.0e-12)
                {
                    // coarse search on 4x box-decimated copies
                    for (int i = 0; i < Ld; ++i)
                    {
                        float s = 0.0f;
                        for (int j = 0; j < kDec; ++j) s += nat[(size_t) (i * kDec + j)];
                        natD[(size_t) i] = s;
                    }
                    const int segDn = (L + 2 * tol) / kDec;
                    for (int i = 0; i < segDn; ++i)
                    {
                        float s = 0.0f;
                        for (int j = 0; j < kDec; ++j) s += seg[(size_t) (i * kDec + j)];
                        segD[(size_t) i] = s;
                    }
                    auto score = [] (const float* p, const float* q, int len, int step)
                    {
                        double c = 0.0, e = 0.0;
                        for (int i = 0; i < len; i += step) { c += (double) p[i] * q[i]; e += (double) p[i] * p[i]; }
                        return e > 1.0e-12 ? c / std::sqrt (e) : -1.0e30;
                    };
                    int bestD = told;
                    double best = -1.0e30;
                    for (int d = 0; d <= 2 * told && d + Ld <= segDn; ++d)
                    {
                        const double sc = score (segD.data() + d, natD.data(), Ld, 1);
                        if (sc > best) { best = sc; bestD = d; }
                    }
                    int bestF = bestD * kDec;
                    best = -1.0e30;
                    const int c0 = std::max (0, bestD * kDec - kDec), c1 = std::min (2 * tol, bestD * kDec + kDec);
                    for (int d = c0; d <= c1; ++d)
                    {
                        const double sc = score (seg.data() + d, nat.data(), L, 1);
                        if (sc > best) { best = sc; bestF = d; }
                    }
                    a = nominal - tol + bestF;
                }
            }
        }
        prevA = a;
        havePrev = true;
        readSrc (a, seg.data(), L);
        float* dst = acc.data() + (size_t) k * (size_t) H;
        for (int i = 0; i < L; ++i) dst[i] += win[(size_t) i] * seg[(size_t) i];
    }
    // acc[j] is out sample o0 + j
    const int64_t off = outS0 - o0;
    for (int i = 0; i < n; ++i) out[i] = acc[(size_t) (off + i)];
}

} // namespace polytune::notes
