#pragma once
// Minimal, dependency-free radix-2 FFT for PolyTune.
//
//  - complex FFT on split real/imag arrays (size M, power of two)
//  - real FFT of size N via one complex FFT of size N/2 plus a split step
//
// All memory is allocated in prepare(); the transforms never allocate.
// Transforms are unnormalised: inverseReal(forwardReal(x)) == N * x.

#include <cmath>
#include <algorithm>
#include <cstddef>
#include <vector>

namespace polytune {

class FFT
{
public:
    FFT() = default;
    explicit FFT (int n) { prepare (n); }

    // n must be a power of two >= 4.
    void prepare (int n)
    {
        n_ = n;
        m_ = n / 2;
        const double twoPi = 6.283185307179586476925286766559;

        // Twiddles e^{-2 pi i k / n}, k = 0 .. n/2 - 1. The half-size complex FFT
        // uses every second entry, the real split step uses all of them.
        cosT_.resize ((size_t) m_);
        sinT_.resize ((size_t) m_);
        for (int k = 0; k < m_; ++k)
        {
            cosT_[(size_t) k] = (float) std::cos (twoPi * k / n);
            sinT_[(size_t) k] = (float) -std::sin (twoPi * k / n);
        }

        // Bit reversal permutation for the size-m complex FFT.
        bitrev_.resize ((size_t) m_);
        int bits = 0;
        while ((1 << bits) < m_) ++bits;
        for (int i = 0; i < m_; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev_[(size_t) i] = r;
        }

        // Per-stage contiguous twiddles for the size-m FFT: stage of length L uses
        // entries [L/2, L), entry L/2 + j = e^{-2 pi i j / L}.
        stCos_.assign ((size_t) std::max (m_, 2), 1.0f);
        stSin_.assign ((size_t) std::max (m_, 2), 0.0f);
        for (int len = 2; len <= m_; len <<= 1)
            for (int j = 0; j < len / 2; ++j)
            {
                stCos_[(size_t) (len / 2 + j)] = (float) std::cos (twoPi * j / len);
                stSin_[(size_t) (len / 2 + j)] = (float) -std::sin (twoPi * j / len);
            }

        zr_.assign ((size_t) m_, 0.0f);
        zi_.assign ((size_t) m_, 0.0f);
    }

    int size() const noexcept { return n_; }

    // In-place complex FFT of size n/2 on split arrays. Unnormalised.
    void complexHalf (float* re, float* im, bool inverse) const noexcept
    {
        if (inverse) complexImpl<true> (re, im); else complexImpl<false> (re, im);
    }

    // Real forward transform. in[n] -> re[n/2 + 1], im[n/2 + 1].
    void forwardReal (const float* in, float* re, float* im) noexcept
    {
        const int m = m_;
        float* zr = zr_.data();
        float* zi = zi_.data();
        for (int i = 0; i < m; ++i) { zr[i] = in[2 * i]; zi[i] = in[2 * i + 1]; }
        complexHalf (zr, zi, false);

        // X[k] = E[k] + W^k O[k], E = (Z[k] + conj Z[m-k]) / 2, O = (Z[k] - conj Z[m-k]) / 2i
        re[0] = zr[0] + zi[0]; im[0] = 0.0f;
        re[m] = zr[0] - zi[0]; im[m] = 0.0f;
        for (int k = 1; k < m; ++k)
        {
            const float ar = zr[k], ai = zi[k];
            const float br = zr[m - k], bi = -zi[m - k]; // conj Z[m-k]
            const float er = 0.5f * (ar + br), ei = 0.5f * (ai + bi);
            // (a - b) / (2i) = (ai - bi)/2 - i (ar - br)/2
            const float or_ = 0.5f * (ai - bi), oi = -0.5f * (ar - br);
            const float wr = cosT_[(size_t) k], wi = sinT_[(size_t) k];
            re[k] = er + (or_ * wr - oi * wi);
            im[k] = ei + (or_ * wi + oi * wr);
        }
    }

    // Real inverse transform. re/im[n/2 + 1] -> out[n]. Unnormalised (returns n * x).
    // The imaginary parts of the DC and Nyquist bins are ignored.
    void inverseReal (const float* re, const float* im, float* out) noexcept
    {
        const int m = m_;
        float* zr = zr_.data();
        float* zi = zi_.data();
        // E[k] = X[k] + conj X[m-k], O[k] = (X[k] - conj X[m-k]) W^{-k}; Z = E + i O
        for (int k = 0; k < m; ++k)
        {
            const float ar = re[k], ai = (k == 0) ? 0.0f : im[k];
            const float br = re[m - k], bi = (k == 0) ? 0.0f : -im[m - k];
            const float er = ar + br, ei = ai + bi;
            const float dr = ar - br, di = ai - bi;
            const float wr = cosT_[(size_t) k], wi = -sinT_[(size_t) k]; // e^{+2 pi i k / n}
            const float or_ = dr * wr - di * wi, oi = dr * wi + di * wr;
            zr[k] = er - oi;   // E + i O
            zi[k] = ei + or_;
        }
        complexHalf (zr, zi, true);
        for (int i = 0; i < m; ++i) { out[2 * i] = zr[i]; out[2 * i + 1] = zi[i]; }
    }

private:
    template <bool Inverse>
    void complexImpl (float* __restrict re, float* __restrict im) const noexcept
    {
        const int m = m_;
        const int* br = bitrev_.data();
        for (int i = 0; i < m; ++i)
        {
            const int j = br[i];
            if (j > i)
            {
                float t = re[i]; re[i] = re[j]; re[j] = t;
                t = im[i]; im[i] = im[j]; im[j] = t;
            }
        }
        // stage 1 (len 2): trivial twiddles
        for (int a = 0; a + 1 < m; a += 2)
        {
            const float xr = re[a + 1], xi = im[a + 1];
            re[a + 1] = re[a] - xr; im[a + 1] = im[a] - xi;
            re[a] += xr; im[a] += xi;
        }
        // stage 2 (len 4): twiddles 1 and -i (forward) / +i (inverse)
        if (m >= 4)
            for (int a = 0; a < m; a += 4)
            {
                float xr = re[a + 2], xi = im[a + 2];
                re[a + 2] = re[a] - xr; im[a + 2] = im[a] - xi;
                re[a] += xr; im[a] += xi;
                const float yr0 = re[a + 3], yi0 = im[a + 3];
                const float yr = Inverse ? -yi0 : yi0;   // (-i) * y forward, (+i) * y inverse
                const float yi = Inverse ? yr0 : -yr0;
                re[a + 3] = re[a + 1] - yr; im[a + 3] = im[a + 1] - yi;
                re[a + 1] += yr; im[a + 1] += yi;
            }
        const float* tc = stCos_.data();
        const float* ts = stSin_.data();
        for (int len = 8; len <= m; len <<= 1)
        {
            const int half = len >> 1;
            const float* wc = tc + half;
            const float* ws = ts + half;
            for (int start = 0; start < m; start += len)
            {
                float* __restrict ar = re + start;
                float* __restrict ai = im + start;
                float* __restrict br_ = re + start + half;
                float* __restrict bi = im + start + half;
                for (int j = 0; j < half; ++j)
                {
                    const float wr = wc[j];
                    const float wi = Inverse ? -ws[j] : ws[j];
                    const float xr = br_[j] * wr - bi[j] * wi;
                    const float xi = br_[j] * wi + bi[j] * wr;
                    br_[j] = ar[j] - xr; bi[j] = ai[j] - xi;
                    ar[j] += xr;         ai[j] += xi;
                }
            }
        }
    }

    int n_ = 0, m_ = 0;
    std::vector<float> cosT_, sinT_, stCos_, stSin_, zr_, zi_;
    std::vector<int> bitrev_;
};

} // namespace polytune
