#pragma once
// =====================================================================================
//  TakeBank: comping (D9). JUCE-free, MESSAGE THREAD ONLY.
//
//  A take is one captured performance of a section of the song: its audio (16-bit mono at the
//  store rate, first sample at t0), its pitch frames and 1 ms waveform bins. The note editor's
//  session and the AudioStore always hold the COMP: for every comp section the material of the
//  take chosen there. Choosing another take for a section copies that take's audio and frames
//  into the store / session (PolyTuneProcessor::useTake). A section the user chose a take for is
//  "locked": PolyTune plays it from the stored audio (StorePlayback) whatever the DAW's track
//  plays there. A freshly recorded take is active but not locked (the DAW plays it).
//
//  Persistence: serialize() holds everything but the audio (version 1); the audio goes into the
//  saved-audio sidecar (AudioSidecar, index version 2).
// =====================================================================================
#include "PitchCapture.h"
#include "TimeMap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace polytune::notes {

struct Take
{
    uint32_t id = 0;
    int number = 0;                     // shown as "Take <number>"
    double t0 = 0.0, t1 = 0.0;          // song time range
    int rate = 0;                       // audio sample rate
    std::vector<int16_t> audio;         // mono, first sample at t0
    std::vector<CaptureFrame> frames;   // pitch frames in [t0, t1]
    std::vector<WaveBin> bins;          // waveform bins in [t0, t1]

    // n samples at time t (silence outside the take)
    void read (double t, float* out, int n) const
    {
        const int64_t i0 = (int64_t) std::llround ((t - t0) * (double) rate);
        for (int i = 0; i < n; ++i)
        {
            const int64_t k = i0 + i;
            out[i] = k >= 0 && k < (int64_t) audio.size() ? (float) audio[(size_t) k] * (1.0f / 32767.0f) : 0.0f;
        }
    }
    void setAudio (const float* x, size_t n)
    {
        audio.resize (n);
        for (size_t i = 0; i < n; ++i)
        {
            float v = x[i] * 32767.0f;
            v = v > 32767.0f ? 32767.0f : (v < -32767.0f ? -32767.0f : v);
            audio[i] = (int16_t) std::lrint (v);
        }
    }
};

struct CompSection
{
    double t0 = 0.0, t1 = 0.0;
    uint32_t take = 0;
    bool locked = false;                // played from the store (chosen by the user)
    bool operator== (const CompSection& o) const { return t0 == o.t0 && t1 == o.t1 && take == o.take && locked == o.locked; }
};

class TakeBank
{
public:
    std::vector<Take> takes;
    std::vector<CompSection> comp;      // sorted, disjoint
    uint32_t nextId = 1;
    int nextNumber = 1;

    uint64_t revision() const { return revision_; }
    void touch() { ++revision_; }
    bool empty() const { return takes.empty(); }

    const Take* find (uint32_t id) const
    {
        for (const Take& t : takes) if (t.id == id) return &t;
        return nullptr;
    }
    Take* find (uint32_t id)
    {
        for (Take& t : takes) if (t.id == id) return &t;
        return nullptr;
    }
    // Adds a take (id and number assigned); returns its id.
    uint32_t add (Take t)
    {
        t.id = nextId++;
        t.number = nextNumber++;
        takes.push_back (std::move (t));
        std::sort (takes.begin(), takes.end(), [] (const Take& a, const Take& b) { return a.number < b.number; });
        touch();
        return nextId - 1;
    }
    // Takes that hold audio at time t, by number.
    std::vector<uint32_t> takesAt (double t) const
    {
        std::vector<uint32_t> out;
        for (const Take& k : takes) if (t >= k.t0 && t < k.t1) out.push_back (k.id);
        return out;
    }
    // Sets [t0, t1) to take (cutting the sections it overlaps).
    void setSection (double t0, double t1, uint32_t take, bool locked)
    {
        if (! (t1 > t0)) return;
        std::vector<CompSection> out;
        for (const CompSection& c : comp)
        {
            if (c.t1 <= t0 || c.t0 >= t1) { out.push_back (c); continue; }
            if (c.t0 < t0) out.push_back ({ c.t0, t0, c.take, c.locked });
            if (c.t1 > t1) out.push_back ({ t1, c.t1, c.take, c.locked });
        }
        out.push_back ({ t0, t1, take, locked });
        std::sort (out.begin(), out.end(), [] (const CompSection& a, const CompSection& b) { return a.t0 < b.t0; });
        // join neighbours with the same take and lock
        std::vector<CompSection> m;
        for (const CompSection& c : out)
            if (! m.empty() && m.back().take == c.take && m.back().locked == c.locked && std::fabs (m.back().t1 - c.t0) < 1.0e-9) m.back().t1 = c.t1;
            else m.push_back (c);
        comp = std::move (m);
        touch();
    }
    const CompSection* sectionAt (double t) const
    {
        for (const CompSection& c : comp) if (t >= c.t0 && t < c.t1) return &c;
        return nullptr;
    }
    std::vector<CompSection> sectionsIn (double t0, double t1) const
    {
        std::vector<CompSection> out;
        for (const CompSection& c : comp)
            if (c.t1 > t0 && c.t0 < t1) out.push_back ({ std::max (c.t0, t0), std::min (c.t1, t1), c.take, c.locked });
        return out;
    }
    // Parts of [t0, t1) not in any comp section.
    std::vector<std::pair<double, double>> uncovered (double t0, double t1) const
    {
        std::vector<std::pair<double, double>> out;
        double a = t0;
        for (const CompSection& c : comp)
        {
            if (c.t1 <= a || c.t0 >= t1) continue;
            if (c.t0 > a) out.push_back ({ a, std::min (c.t0, t1) });
            a = std::max (a, c.t1);
        }
        if (a < t1) out.push_back ({ a, t1 });
        return out;
    }
    std::vector<std::pair<double, double>> lockedRanges() const
    {
        std::vector<std::pair<double, double>> out;
        for (const CompSection& c : comp) if (c.locked) out.push_back ({ c.t0, c.t1 });
        return out;
    }
    void clear() { takes.clear(); comp.clear(); touch(); }

    // Moves takes and sections that START in [t0, t1] by delta (a moved clip, B4).
    void shift (double t0, double t1, double delta)
    {
        for (Take& k : takes)
            if (k.t0 >= t0 - 1.0e-9 && k.t0 <= t1)
            {
                k.t0 += delta; k.t1 += delta;
                for (CaptureFrame& f : k.frames) f.time += delta;
                const int64_t dk = (int64_t) std::llround (delta * kWaveBinsPerSecond);
                for (WaveBin& b : k.bins) b.bin += dk;
            }
        for (CompSection& c : comp)
            if (c.t0 >= t0 - 1.0e-9 && c.t0 <= t1) { c.t0 += delta; c.t1 += delta; }
        std::sort (comp.begin(), comp.end(), [] (const CompSection& a, const CompSection& b) { return a.t0 < b.t0; });
        touch();
    }
    // Moves everything through a monotonic time map (B5 tempo lock). The caller re-renders the
    // take audio (it needs the time stretcher); frames, bins and sections are mapped here.
    void warpTimes (const PiecewiseMap& w)
    {
        for (Take& k : takes)
        {
            k.t0 = w.map (k.t0); k.t1 = w.map (k.t1);
            for (CaptureFrame& f : k.frames) f.time = std::llround (w.map (f.time) * 1.0e6) * 1.0e-6;
            std::vector<WaveBin> nb;
            if (! k.bins.empty())
            {
                const int64_t a = (int64_t) std::floor (w.map ((double) k.bins.front().bin / kWaveBinsPerSecond) * kWaveBinsPerSecond);
                const int64_t b = (int64_t) std::ceil (w.map ((double) (k.bins.back().bin + 1) / kWaveBinsPerSecond) * kWaveBinsPerSecond) - 1;
                size_t j = 0;
                for (int64_t q = a; q <= b; ++q)
                {
                    const int64_t src = (int64_t) std::floor (w.inverse (((double) q + 0.5) / kWaveBinsPerSecond) * kWaveBinsPerSecond);
                    while (j + 1 < k.bins.size() && k.bins[j + 1].bin <= src) ++j;
                    if (k.bins[j].bin == src) nb.push_back ({ q, k.bins[j].mn, k.bins[j].mx });
                }
            }
            k.bins = std::move (nb);
        }
        for (CompSection& c : comp) { c.t0 = w.map (c.t0); c.t1 = w.map (c.t1); }
        touch();
    }

    // ---- persistence (no audio) ------------------------------------------------------------
    std::string serialize() const
    {
        std::string s;
        auto u8 = [&s] (uint8_t v) { s.push_back ((char) v); };
        auto u32 = [&u8] (uint32_t v) { for (int i = 0; i < 4; ++i) u8 ((uint8_t) (v >> (8 * i))); };
        auto u64 = [&u8] (uint64_t v) { for (int i = 0; i < 8; ++i) u8 ((uint8_t) (v >> (8 * i))); };
        auto f64 = [&u64] (double d) { uint64_t v; std::memcpy (&v, &d, 8); u64 (v); };
        auto f32 = [&u32] (float f) { uint32_t v; std::memcpy (&v, &f, 4); u32 (v); };
        s.append ("PTTK", 4);
        u8 (1);
        u32 (nextId); u32 ((uint32_t) nextNumber);
        u32 ((uint32_t) takes.size());
        for (const Take& k : takes)
        {
            u32 (k.id); u32 ((uint32_t) k.number); f64 (k.t0); f64 (k.t1); u32 ((uint32_t) k.rate); u64 (k.audio.size());
            u32 ((uint32_t) k.frames.size());
            for (const CaptureFrame& f : k.frames)
            {
                f64 (f.time); u8 ((uint8_t) f.count);
                for (int v = 0; v < f.count; ++v) { f32 (f.midi[v]); f32 (f.amp[v]); }
            }
            u32 ((uint32_t) k.bins.size());
            for (const WaveBin& b : k.bins) { u64 ((uint64_t) b.bin); f32 (b.mn); f32 (b.mx); }
        }
        u32 ((uint32_t) comp.size());
        for (const CompSection& c : comp) { f64 (c.t0); f64 (c.t1); u32 (c.take); u8 (c.locked ? 1 : 0); }
        return s;
    }
    // Takes come back without audio (audioLength() tells how much the sidecar must provide).
    bool deserialize (const std::string& data)
    {
        const unsigned char* p = (const unsigned char*) data.data();
        const unsigned char* e = p + data.size();
        bool ok = true;
        auto u8 = [&] () -> uint8_t { if (p >= e) { ok = false; return 0; } return *p++; };
        auto u32 = [&] () { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t) u8() << (8 * i); return v; };
        auto u64 = [&] () { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (uint64_t) u8() << (8 * i); return v; };
        auto f64 = [&] () { const uint64_t v = u64(); double d; std::memcpy (&d, &v, 8); return d; };
        auto f32 = [&] () { const uint32_t v = u32(); float f; std::memcpy (&f, &v, 4); return f; };
        if (data.size() < 5 || std::memcmp (data.data(), "PTTK", 4) != 0) return false;
        p += 4;
        if (u8() != 1) return false;
        TakeBank b;
        b.nextId = u32(); b.nextNumber = (int) u32();
        const uint32_t nT = u32();
        if (! ok || nT > 4096) return false;
        for (uint32_t i = 0; i < nT && ok; ++i)
        {
            Take k;
            k.id = u32(); k.number = (int) u32(); k.t0 = f64(); k.t1 = f64(); k.rate = (int) u32();
            const uint64_t alen = u64();
            if (! ok || k.id == 0 || k.id >= b.nextId || ! (k.t1 > k.t0) || ! std::isfinite (k.t0) || k.rate < 0 || alen > (uint64_t) 1 << 34) return false;
            k.audio.clear();
            audioLen_.push_back (alen);
            const uint32_t nF = u32();
            if (! ok || (uint64_t) nF * 9 > (uint64_t) (e - p)) return false;
            k.frames.resize (nF);
            for (CaptureFrame& f : k.frames)
            {
                f.time = f64(); f.count = u8();
                if (f.count > CaptureFrame::kMaxVoices) return false;
                for (int v = 0; v < f.count; ++v) { f.midi[v] = f32(); f.amp[v] = f32(); }
            }
            const uint32_t nB = u32();
            if (! ok || (uint64_t) nB * 16 > (uint64_t) (e - p)) return false;
            k.bins.resize (nB);
            for (WaveBin& w : k.bins) { w.bin = (int64_t) u64(); w.mn = f32(); w.mx = f32(); }
            b.takes.push_back (std::move (k));
        }
        const uint32_t nC = u32();
        if (! ok || nC > 1u << 20) return false;
        for (uint32_t i = 0; i < nC && ok; ++i)
        {
            CompSection c;
            c.t0 = f64(); c.t1 = f64(); c.take = u32(); c.locked = u8() != 0;
            if (! (c.t1 > c.t0)) return false;
            b.comp.push_back (c);
        }
        if (! ok) return false;
        std::vector<uint64_t> lens = std::move (audioLen_);
        audioLen_.clear();
        takes = std::move (b.takes); comp = std::move (b.comp); nextId = b.nextId; nextNumber = b.nextNumber;
        expectedLen_ = std::move (lens);
        touch();
        return true;
    }
    // After deserialize(): the audio length each take (in order) had when saved.
    const std::vector<uint64_t>& expectedAudioLengths() const { return expectedLen_; }

private:
    uint64_t revision_ = 0;
    std::vector<uint64_t> audioLen_, expectedLen_;
};

} // namespace polytune::notes
