// Key detection (E1): synthetic sung melodies go through the real pitch detector (MonoTuner, and
// PolyTuner for a chordal check); the detected pitch, weighted by duration, builds the pitch-class
// histogram that polytune::KeyDetector correlates with the Krumhansl-Kessler profiles.
#include "../../src/dsp/MonoTuner.h"
#include "../../src/dsp/PolyTuner.h"
#include "../../src/live/KeyDetector.h"
#include "../correction/audio_util.h"

#include <memory>

using namespace tu;

namespace {

const double fs = 48000.0;
const char* kNames[12] { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

struct Note { double midi, sec; };

std::vector<float> melody (const std::vector<Note>& notes)
{
    std::vector<float> x;
    for (const auto& n : notes)
    {
        auto v = vowel (fs, n.sec, [n] (double t) { return n.midi + 0.15 * std::sin (2 * kPi * 5.0 * t) - 0.1; }); // vibrato, 10 c flat
        normalisePeak (v, 0.4);
        x.insert (x.end(), v.begin(), v.end());
        x.insert (x.end(), (size_t) (0.04 * fs), 0.0f);    // breath gap
    }
    return x;
}

template <class Engine>
std::array<double, 12> histogram (Engine& e, const std::vector<float>& x)
{
    e.prepare (fs, 512);
    polytune::TunerParams p;
    std::vector<float> buf (x);
    std::array<double, 12> h {};
    for (size_t pos = 0; pos + 256 <= buf.size(); pos += 256)
    {
        e.process (buf.data() + pos, 256, p);
        float d[8], t[8];
        const int k = e.getDetected (d, t, 8);
        for (int i = 0; i < k; ++i)
        {
            const int pc = polytune::KeyDetector::pitchClass (d[i]);
            if (pc >= 0) h[(size_t) pc] += 256.0 / fs;
        }
    }
    return h;
}

void expectKey (const char* what, const std::array<double, 12>& h, int key, bool minor)
{
    const auto r = polytune::KeyDetector::detect (h);
    std::printf ("  %-44s -> %s %s  r %.2f margin %.2f confidence %.0f %%  (hist:", what, kNames[r.key], r.minor ? "minor" : "major",
                 r.correlation, r.margin, 100 * r.confidence);
    for (double v : h) std::printf (" %.1f", v);
    std::printf (")\n");
    check (r.valid && r.key == key && r.minor == minor, std::string (what) + ": detected " + kNames[key] + (minor ? " minor" : " major"));
}

} // namespace

int main()
{
    std::printf ("=== key detection ===\n");
    // D major scale melody up and down, tonic and dominant a little longer (as melodies do)
    const std::vector<Note> dmaj { { 62, 0.6 }, { 64, 0.3 }, { 66, 0.3 }, { 67, 0.3 }, { 69, 0.6 }, { 71, 0.3 }, { 73, 0.3 }, { 74, 0.6 },
                                   { 73, 0.3 }, { 71, 0.3 }, { 69, 0.5 }, { 67, 0.3 }, { 66, 0.3 }, { 64, 0.3 }, { 62, 0.8 } };
    polytune::MonoTuner m1;
    expectKey ("D major scale melody (MonoTuner detection)", histogram (m1, melody (dmaj)), 2, false);

    // A natural minor melody: A C E emphasised
    const std::vector<Note> amin { { 57, 0.6 }, { 59, 0.3 }, { 60, 0.5 }, { 62, 0.3 }, { 64, 0.6 }, { 65, 0.3 }, { 67, 0.3 }, { 69, 0.6 },
                                   { 67, 0.3 }, { 65, 0.3 }, { 64, 0.5 }, { 62, 0.3 }, { 60, 0.4 }, { 59, 0.3 }, { 57, 0.8 } };
    polytune::MonoTuner m2;
    expectKey ("A minor melody (same notes as C major)", histogram (m2, melody (amin)), 9, true);

    // Bb major arpeggio-heavy melody in a low voice
    std::vector<Note> bb;
    for (double m : { 46.0, 50.0, 53.0, 58.0, 57.0, 55.0, 53.0, 51.0, 50.0, 48.0, 46.0, 53.0, 46.0 }) bb.push_back ({ m, 0.4 });
    polytune::MonoTuner m3;
    expectKey ("Bb major melody, low voice", histogram (m3, melody (bb)), 10, false);

    // through the polyphonic detector
    polytune::PolyTuner p1 (1);
    expectKey ("D major scale melody (PolyTuner detection)", histogram (p1, melody (dmaj)), 2, false);

    // too little material is not a valid result
    std::array<double, 12> few {}; few[2] = 0.5; few[9] = 0.3;
    check (! polytune::KeyDetector::detect (few).valid, "less than 2 s of singing is reported as not enough material");
    return finish ("test_keydetect");
}
