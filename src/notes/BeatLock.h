#pragma once
// =====================================================================================
//  BeatLock: LOCK TO BEATS (B5). JUCE-free.
//
//  The note editor keeps its material in seconds. With LOCK TO BEATS on, PolyTune also remembers
//  the tempo map the material was placed with (lockMap: seconds -> quarter notes, learned from the
//  host's playhead: time + ppq + bpm every block). When the DAW later reports a different quarter
//  note position for the same second (the song tempo or the tempo map changed), the material is
//  moved so every note keeps its bar position:
//      newSec(s) = newMap^-1 (lockMap (s))
//  newMap is learned from the blocks played since the change (a tempo map is followed piece by
//  piece where the DAW reports it; outside what was played the last tempo continues). Moving is
//  idempotent: the next mismatch moves again from the beat positions, so a tempo map that is only
//  partly known converges as it is played.
//
//  AUDIO THREAD: push() (lock-free SPSC ring). MESSAGE THREAD: everything else.
// =====================================================================================
#include "PitchCapture.h"
#include "TimeMap.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace polytune::notes {

struct BeatObs
{
    double sec = 0.0, ppq = 0.0, bpm = 0.0;
};

// A tempo map learned from playhead observations: anchors where the tempo changes.
struct TempoLearner
{
    PiecewiseMap map;            // sec -> ppq; slopes = the tempo (quarters per second) at the ends
    double lastSec = -1.0e18, lastPpq = 0.0, lastBpm = 0.0;
    bool have = false;

    void reset() { map.clear(); have = false; lastSec = -1.0e18; }

    // Adds an observation (blocks in time order within one pass). A jump starts over only if it
    // contradicts what was learned.
    void add (const BeatObs& o)
    {
        if (! (o.bpm > 0.0) || ! std::isfinite (o.sec) || ! std::isfinite (o.ppq)) return;
        const double q = o.bpm / 60.0;
        if (! have)
        {
            map.clear();
            map.add (o.sec, o.ppq);
            map.slopeLo = map.slopeHi = q;
            have = true;
        }
        else
        {
            const double pred = map.map (o.sec);
            if (std::fabs (pred - o.ppq) > 1.0e-4)
            {
                if (o.sec > map.x.back() && o.ppq > map.y.back())
                {
                    // the tempo changed between the previous block and this one: put the corner where
                    // the old line (slopeHi) meets the new one (this block's tempo through this block)
                    const double qo = map.slopeHi, qn = q;
                    const double lo = std::max (lastSec, map.x.back());
                    if (std::fabs (qo - qn) > 1.0e-9)
                    {
                        const double bs = ((o.ppq - qn * o.sec) - (map.map (lo) - qo * lo)) / (qo - qn);
                        if (bs > lo + 1.0e-9 && bs < o.sec - 1.0e-9) map.add (bs, map.map (bs));
                        else if (lo > map.x.back()) map.add (lo, map.map (lo));
                    }
                    else if (lo > map.x.back()) map.add (lo, map.map (lo));
                    map.add (o.sec, o.ppq);
                }
                else if (o.sec < map.x.front() && o.ppq < map.y.front())
                {
                    map.x.insert (map.x.begin(), o.sec); map.y.insert (map.y.begin(), o.ppq);
                }
                else { reset(); add (o); return; }   // contradicts the learned map
            }
            if (o.sec >= map.x.back()) map.slopeHi = q;
            if (o.sec <= map.x.front()) map.slopeLo = q;
        }
        lastSec = o.sec; lastPpq = o.ppq; lastBpm = o.bpm;
    }
};

// old seconds -> new seconds for material placed with lockMap that must keep its beats under newMap.
inline PiecewiseMap beatWarp (const PiecewiseMap& lockMap, const PiecewiseMap& newMap)
{
    std::vector<double> xs = lockMap.x;
    for (double q : newMap.y) xs.push_back (lockMap.inverse (q));
    if (xs.empty()) xs.push_back (0.0);
    std::sort (xs.begin(), xs.end());
    PiecewiseMap w;
    for (double s : xs) w.add (s, newMap.inverse (lockMap.map (s)));
    w.slopeLo = newMap.slopeLo > 0.0 ? lockMap.slopeLo / newMap.slopeLo : 1.0;
    w.slopeHi = newMap.slopeHi > 0.0 ? lockMap.slopeHi / newMap.slopeHi : 1.0;
    return w;
}

inline PiecewiseMap invertMap (const PiecewiseMap& m)
{
    PiecewiseMap r;
    r.x = m.y; r.y = m.x;
    r.slopeLo = m.slopeLo > 0.0 ? 1.0 / m.slopeLo : 1.0;
    r.slopeHi = m.slopeHi > 0.0 ? 1.0 / m.slopeHi : 1.0;
    return r;
}

inline std::string mapToString (const PiecewiseMap& m)
{
    std::string s;
    char buf[96];
    std::snprintf (buf, sizeof (buf), "%.17g %.17g", m.slopeLo, m.slopeHi);
    s += buf;
    for (size_t i = 0; i < m.x.size(); ++i) { std::snprintf (buf, sizeof (buf), " %.17g %.17g", m.x[i], m.y[i]); s += buf; }
    return s;
}

inline bool mapFromString (const std::string& s, PiecewiseMap& m)
{
    m.clear();
    std::vector<double> v;
    const char* p = s.c_str();
    char* e = nullptr;
    for (;;)
    {
        const double d = std::strtod (p, &e);
        if (e == p) break;
        v.push_back (d);
        p = e;
    }
    if (v.size() < 2 || v.size() % 2 != 0) return false;
    m.slopeLo = v[0]; m.slopeHi = v[1];
    for (size_t i = 2; i + 1 < v.size(); i += 2) if (! m.add (v[i], v[i + 1])) { m.clear(); return false; }
    return m.slopeLo > 0.0 && m.slopeHi > 0.0;
}

} // namespace polytune::notes
