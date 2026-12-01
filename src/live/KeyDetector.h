#pragma once
// =====================================================================================
//  PolyTune - key detection from the sung pitch (Krumhansl-Schmuckler).
//  A pitch-class histogram weighted by duration (seconds each pitch class was sung) is correlated
//  (Pearson) with the 24 rotations of the Krumhansl-Kessler major and minor key profiles; the best
//  rotation is the key. Plain C++17, no allocation.
// =====================================================================================

#include <array>
#include <cmath>

namespace polytune {

struct KeyResult
{
    int   key = 0;          // tonic pitch class, 0 = C
    bool  minor = false;
    float correlation = 0.0f;   // Pearson r of the best key (-1..1)
    float margin = 0.0f;        // r(best) - r(second best key)
    float confidence = 0.0f;    // 0..1: r scaled by how clearly it beats the runner-up
    bool  valid = false;        // enough sung material (>= 2 s over >= 3 pitch classes)
};

class KeyDetector
{
public:
    static const std::array<double, 12>& majorProfile()
    {
        static const std::array<double, 12> p { 6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88 };
        return p;
    }
    static const std::array<double, 12>& minorProfile()
    {
        static const std::array<double, 12> p { 6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17 };
        return p;
    }

    // Pitch class (0..11) of a fractional MIDI note, or -1 if not finite.
    static int pitchClass (float midi) noexcept
    {
        if (! std::isfinite (midi)) return -1;
        const long n = std::lround (midi);
        return (int) (((n % 12) + 12) % 12);
    }

    static double pearson (const std::array<double, 12>& h, const std::array<double, 12>& prof, int rot) noexcept
    {
        double mh = 0, mp = 0;
        for (int i = 0; i < 12; ++i) { mh += h[(size_t) i]; mp += prof[(size_t) i]; }
        mh /= 12.0; mp /= 12.0;
        double sxy = 0, sxx = 0, syy = 0;
        for (int i = 0; i < 12; ++i)
        {
            const double x = h[(size_t) ((i + rot) % 12)] - mh, y = prof[(size_t) i] - mp;
            sxy += x * y; sxx += x * x; syy += y * y;
        }
        return (sxx > 0 && syy > 0) ? sxy / std::sqrt (sxx * syy) : 0.0;
    }

    // hist: seconds per pitch class.
    static KeyResult detect (const std::array<double, 12>& hist) noexcept
    {
        KeyResult r;
        double total = 0; int used = 0;
        for (double v : hist) { total += v > 0 ? v : 0; if (v > 0.05) ++used; }
        double best = -2, second = -2; int bk = 0; bool bm = false;
        for (int m = 0; m < 2; ++m)
            for (int k = 0; k < 12; ++k)
            {
                const double c = pearson (hist, m ? minorProfile() : majorProfile(), k);
                if (c > best) { second = best; best = c; bk = k; bm = m == 1; }
                else if (c > second) second = c;
            }
        r.key = bk; r.minor = bm;
        r.correlation = (float) best;
        r.margin = (float) (best - second);
        double conf = best < 0 ? 0 : best;
        double mg = r.margin / 0.15; mg = mg < 0 ? 0 : (mg > 1 ? 1 : mg);
        conf *= 0.5 + 0.5 * mg;
        r.confidence = (float) (conf > 1 ? 1 : conf);
        r.valid = total >= 2.0 && used >= 3;
        return r;
    }
};

} // namespace polytune
