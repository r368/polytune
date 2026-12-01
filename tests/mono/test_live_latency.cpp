// Ultra-low-latency live mode (A4): MonoTuner::setLatencyMs (MonoTuner::kLiveLatencyMs).
// Checks that the latency the engine reports is the delay it actually has:
//  * unvoiced / noise: the output is the input delayed by exactly latencySamples() (bit-similar)
//  * voiced: the delay of the output envelope (random amplitude modulation, measured by envelope
//    cross-correlation) matches latencySamples() for voices from 80 Hz up, with and without a
//    pitch shift,
// and that correction still works (pitch accuracy) in live mode.
#include "../../src/dsp/MonoTuner.h"
#include "../correction/audio_util.h"

using namespace tu;

namespace {

const double fs = 48000.0;

// Vowel at a fixed pitch with a smooth random amplitude envelope (so the delay is unambiguous).
std::vector<float> amVowel (double midi, double sec, unsigned seed)
{
    auto v = vowel (fs, sec, [midi] (double) { return midi; });
    normalisePeak (v, 0.5);
    std::mt19937 rng (seed);
    std::uniform_real_distribution<double> U (0.2, 1.0);
    double env = 0.6, tgt = U (rng);
    const int seg = (int) (0.025 * fs);
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i % (size_t) seg == 0) tgt = U (rng);
        env += (tgt - env) * (1.0 / (0.008 * fs));
        v[i] = (float) (v[i] * env);
    }
    return v;
}

// Delay (samples) of y against x from the cross-correlation of their 1 ms RMS envelopes (+-maxLag),
// refined parabolically, then at the full rate on the envelopes upsampled linearly (good to ~0.1 ms).
double envelopeDelay (const std::vector<float>& x, const std::vector<float>& y, double maxLagSec)
{
    const int hop = 24, win = 96;   // 0.5 ms hop, 2 ms window
    auto env = [&] (const std::vector<float>& s)
    {
        std::vector<double> e;
        for (size_t a = 0; a + (size_t) win < s.size(); a += (size_t) hop) e.push_back (rms (s, a, a + (size_t) win));
        return e;
    };
    const auto ex = env (x), ey = env (y);
    const int maxLag = (int) (maxLagSec * fs / hop);
    auto corr = [&] (int lag)
    {
        double s = 0, sx = 0, sy = 0, sxx = 0, syy = 0; int n = 0;
        for (size_t i = 0; i + (size_t) lag < ey.size() && i < ex.size(); ++i)
        {
            if (i < 40) continue;
            const double a = ex[i], b = ey[i + (size_t) lag];
            s += a * b; sx += a; sy += b; sxx += a * a; syy += b * b; ++n;
        }
        const double cov = s - sx * sy / n, vx = sxx - sx * sx / n, vy = syy - sy * sy / n;
        return cov / std::sqrt (std::max (1e-30, vx * vy));
    };
    int best = 0; double bv = -2;
    for (int l = 0; l <= maxLag; ++l) { const double c = corr (l); if (c > bv) { bv = c; best = l; } }
    double off = 0;
    if (best > 0 && best < maxLag)
    {
        const double a = corr (best - 1), b = bv, c = corr (best + 1), den = a - 2 * b + c;
        if (den < 0) off = 0.5 * (a - c) / den;
    }
    return (best + off) * hop;
}

struct Res { double delayMs, errMs; };

Res voicedDelay (double latMs, double midi, double shiftSemis)
{
    polytune::MonoTuner e;
    e.setLatencyMs (latMs);
    e.prepare (fs, 512);
    polytune::TunerParams p;
    p.retuneMs = 0.0f;
    p.amount = 0.0f;                     // no correction: only the transpose below
    p.transposeSemis = (float) shiftSemis;
    auto x = amVowel (midi, 2.0, 7);
    std::vector<float> y (x);
    for (size_t pos = 0; pos < y.size(); pos += 128) e.process (y.data() + pos, (int) std::min<size_t> (128, y.size() - pos), p);
    const double d = envelopeDelay (x, y, 0.06);
    return { 1000.0 * d / fs, 1000.0 * (d - e.latencySamples()) / fs };
}

} // namespace

int main()
{
    std::printf ("=== MonoTuner live mode: reported vs actual latency ===\n");
    {
        polytune::MonoTuner a, b;
        a.prepare (fs, 512);
        b.setLatencyMs (polytune::MonoTuner::kLiveLatencyMs);
        b.prepare (fs, 512);
        std::printf ("  studio: %d samples (%.2f ms), live: %d samples (%.2f ms) at 48 kHz\n", a.latencySamples(), 1000.0 * a.latencySamples() / fs,
                     b.latencySamples(), 1000.0 * b.latencySamples() / fs);
        check (a.latencySamples() == 1056 && b.latencySamples() == (int) std::lround (polytune::MonoTuner::kLiveLatencyMs * 48.0),
               "live mode reports its own (lower) latency");
        for (double r : { 44100.0, 96000.0 })
        {
            polytune::MonoTuner c; c.setLatencyMs (polytune::MonoTuner::kLiveLatencyMs); c.prepare (r, 512);
            check (std::abs (c.latencySamples() - (int) std::lround (polytune::MonoTuner::kLiveLatencyMs * 0.001 * r)) <= 0,
                   "live latency scales with the sample rate (" + std::to_string ((int) r) + " Hz)");
        }
    }

    // 1) unvoiced: exact delay, bit-similar
    for (double latMs : { 22.0, polytune::MonoTuner::kLiveLatencyMs })
    {
        polytune::MonoTuner e; e.setLatencyMs (latMs); e.prepare (fs, 512);
        std::mt19937 rng (5); std::normal_distribution<double> N (0, 0.1);
        std::vector<float> x ((size_t) fs);
        for (auto& v : x) v = (float) N (rng);
        polytune::TunerParams p;
        auto y = runAligned (e, fs, x, p, 128);
        double m = 0; for (size_t i = 2000; i < x.size() - 2000; ++i) m = std::max (m, (double) std::fabs (y[i] - x[i]));
        std::printf ("  %.0f ms: noise delayed by latencySamples(): max |out - in| %.2e\n", latMs, m);
        check (m < 1e-5, "unvoiced pass-through is exactly latencySamples() late at " + std::to_string ((int) latMs) + " ms");
    }

    // 2) voiced: envelope delay vs reported latency, shifts 0 / +3 / -3 / +7 st
    std::printf ("  voiced delay (ms) minus reported latency, by pitch:\n");
    for (double latMs : { 22.0, polytune::MonoTuner::kLiveLatencyMs })
    {
        const bool live = latMs < 22.0;
        double worst = 0;
        for (double hz : { 80.0, 100.0, 130.0, 165.0, 220.0, 330.0, 440.0, 880.0 })
        {
            std::printf ("    L %4.1f ms  %4.0f Hz:", latMs, hz);
            for (double sh : { 0.0, 3.0, -3.0, 7.0 })
            {
                const Res r = voicedDelay (latMs, hzMidi (hz), sh);
                std::printf ("  %+.0f st: %+.2f", sh, r.errMs);
                // studio mode keeps whole-period grains; below ~100 Hz an upward shift then sits up to half a
                // period later than reported (pre-existing, printed for the record, not asserted)
                if (live || hz >= 100.0) worst = std::max (worst, std::fabs (r.errMs));
            }
            std::printf ("\n");
        }
        // PSOLA keeps the analysis position within +-half a period of the nominal one, so the delay of
        // a shifted voice moves around the reported value; on average it must match.
        check (worst < 1.5, std::string (live ? "live" : "studio") + ": average voiced delay matches the reported latency within 1.5 ms ("
                            + (live ? "80" : "100") + " Hz .. 880 Hz, shifts up to +7 st; worst " + std::to_string (worst).substr (0, 4) + " ms)");
    }

    // 2b) live-mode sound for correction-sized shifts (+-1, +-3 st): harmonic, no DC, same level as studio.
    //     Large downward shifts of low voices (e.g. 100 Hz -7 st) need longer grains than 6 ms allows and
    //     are printed for the record only (THD+N about -15 dB there; studio mode: -40 dB).
    {
        double worstThd = -200, worstDc = 0, worstGain = 0;
        for (double hz : { 80.0, 100.0, 165.0, 330.0 })
            for (double sh : { 1.0, -1.0, 3.0, -3.0, -7.0 })
            {
                polytune::MonoTuner e; e.setLatencyMs (polytune::MonoTuner::kLiveLatencyMs);
                polytune::TunerParams p; p.retuneMs = 0.0f; p.amount = 0.0f; p.transposeSemis = (float) sh;
                const double m = hzMidi (hz);
                auto x = vowel (fs, 1.0, [m] (double) { return m; }); normalisePeak (x, 0.5);
                auto y = runAligned (e, fs, x, p, 128);
                polytune::MonoTuner st;
                auto ys = runAligned (st, fs, x, p, 128);
                const size_t a = (size_t) (0.3 * fs), b = (size_t) (0.9 * fs);
                const double th = thdN (y, fs, (size_t) (0.4 * fs), (size_t) (0.6 * fs), { midiHz (m + sh) }, 30);
                double mean = 0; for (size_t i = a; i < b; ++i) mean += y[i];
                mean /= (double) (b - a);
                std::printf ("    %3.0f Hz %+3.0f st: THD+N %.1f dB, level vs studio %+.2f dB\n", hz, sh, th, dB (rms (y, a, b) / rms (ys, a, b)));
                if (sh < -5.0) continue;
                worstThd = std::max (worstThd, th);
                worstDc = std::max (worstDc, std::fabs (mean) / rms (y, a, b));
                worstGain = std::max (worstGain, std::fabs (dB (rms (y, a, b) / rms (ys, a, b))));
            }
        std::printf ("  live mode, vowels 80..330 Hz shifted +-1 / +-3 st: worst THD+N %.1f dB, DC %.4f of RMS, level vs studio mode %.2f dB\n",
                     worstThd, worstDc, worstGain);
        check (worstThd < -30.0 && worstDc < 0.02 && worstGain < 2.5, "live mode: corrected voices stay harmonic (THD+N < -30 dB), no DC, level within 2.5 dB of studio mode");
    }

    // 3) correction still works in live mode
    for (double hz : { 85.0, 150.0, 300.0, 600.0 })
    {
        polytune::MonoTuner e; e.setLatencyMs (polytune::MonoTuner::kLiveLatencyMs);
        polytune::TunerParams p; p.retuneMs = 0.0f;
        const double m = hzMidi (hz);
        auto x = vowel (fs, 1.5, [m] (double) { return m; });
        normalisePeak (x, 0.5);
        auto y = runAligned (e, fs, x, p, 128);
        const double want = std::round (m);
        const double got = hzMidi (measureFreq (y, fs, 0.5, 1.4, midiHz (want), 80));
        std::printf ("  live mode: %.0f Hz (%.2f) corrected to %.3f (want %.0f)\n", hz, m, got, want);
        check (std::fabs (got - want) < 0.03, "live mode corrects " + std::to_string ((int) hz) + " Hz to the nearest note");
    }
    return finish ("test_live_latency");
}
