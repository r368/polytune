#pragma once
// =====================================================================================
//  OfflineRender: the engine loop of PolyTune's offline render (RENDER / exports / RENDER HQ) as a
//  free function, so the plug-in's renderOffline() and the ARA playback renderer (src/ara) run the
//  very same correction path. JUCE-free; message / background thread (allocates).
//
//  renderCorrected() renders out samples [s0, s1) of one channel: the input comes from readSrc
//  (sample index -> input), it is fed from s0 - preRoll so the engine has settled at s0, the
//  engine's latency is compensated (output sample i is the input from `latency` samples earlier),
//  then the dry/wet mix (against the same input), the output gain and fades of `edgeFade` samples
//  at both ends are applied. perBlock (optional) may adjust the params for the block starting at
//  input time t (CHORD TARGETS in the plug-in).
//  CHARACTER (F4): a non-neutral `character` shapes the tuned / dry mix with a VoiceCharacter fed by
//  the engine's voicing hints, as the live lead path does; neutral (default) leaves this loop untouched.
// =====================================================================================
#include "../dsp/MonoTuner.h"
#include "../dsp/PolyTuner.h"
#include "../dsp/VoiceCharacter.h"   // CHARACTER (F4)

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace polytune::notes {

struct OfflineRenderSettings
{
    int mode = 0;                    // 0 mono engine, 1 poly engine
    int quality = 1;                 // poly quality (0 low latency, 1 high quality)
    bool hq = false;                 // RENDER HQ: the phase vocoder with an 8192-sample window
    polytune::TunerParams params;    // the plug-in's settings (hooks / blockStartTime are set here)
    float mix = 1.0f;                // dry / wet (1 = wet)
    float gain = 1.0f;               // output gain (linear)
    int edgeFade = 0;                // fade in / out at the ends (samples)
    int block = 512;
    double preRollSec = 0.5;         // input fed before s0 so detection and smoothing have settled
    polytune::CharacterSettings character;   // CHARACTER (F4): the lead's voice character (neutral = off)
};

using RenderInput = std::function<void (int64_t s0, float* dst, int len)>;   // zeros where nothing exists
using RenderPerBlock = std::function<void (polytune::TunerParams& p, double t)>;

inline std::unique_ptr<polytune::TunerEngine> makeRenderEngine (const OfflineRenderSettings& st)
{
    if (st.hq)
    {   // RENDER HQ: the phase vocoder with an 8192-sample window (one voice in mono mode)
        auto pt = std::make_unique<polytune::PolyTuner>();
        pt->setQuality (2);
        return pt;
    }
    if (st.mode == 0) return std::make_unique<polytune::MonoTuner>();
    auto pt = std::make_unique<polytune::PolyTuner>();
    pt->setQuality (st.quality);
    return pt;
}

// Returns false if the range is empty or the rate is invalid. shouldStop (optional) is polled once
// per block; when it returns true the render stops and false is returned.
inline bool renderCorrected (const RenderInput& readSrc, double rate, int64_t s0, int64_t s1,
                             const OfflineRenderSettings& st, polytune::PitchHooks* hooks, float* out,
                             const RenderPerBlock& perBlock = {}, const std::function<bool()>& shouldStop = {})
{
    if (! (rate > 0.0) || s1 <= s0 || out == nullptr) return false;
    auto eng = makeRenderEngine (st);
    const int block = st.block > 0 ? st.block : 512;
    eng->prepare (rate, block);
    polytune::TunerParams p = st.params;
    p.useMidiTargets = false;   // no MIDI while rendering offline
    if (st.hq && st.mode == 0) p.maxVoices = 1;
    p.hooks = hooks;
    const int lat = eng->latencySamples();
    const int64_t pre = (int64_t) (rate * st.preRollSec);
    const int64_t len = s1 - s0;
    for (int64_t i = 0; i < len; ++i) out[i] = 0.0f;
    std::vector<float> buf ((size_t) block);
    // ---- CHARACTER (F4): mix tuned / dry per block (the input delayed by the latency), then shape ----
    const bool chrOn = ! st.character.neutral();
    polytune::VoiceCharacter chrFx;
    std::vector<float> dryLine;
    size_t dryPos = 0;
    if (chrOn) { chrFx.prepare (rate, true); dryLine.assign ((size_t) (lat + block), 0.0f); }
    const bool monoEngine = ! st.hq && st.mode == 0;
    for (int64_t idx = s0 - pre; idx < s1 + lat; idx += block)
    {
        if (shouldStop && shouldStop()) return false;
        const double t = (double) idx / rate;
        readSrc (idx, buf.data(), block);
        if (chrOn)
            for (int i = 0; i < block; ++i) dryLine[(dryPos + (size_t) lat + (size_t) i) % dryLine.size()] = buf[(size_t) i];
        p.blockStartTime = t;
        if (perBlock) perBlock (p, t);
        eng->process (buf.data(), block, p);
        if (chrOn)
        {
            for (int i = 0; i < block; ++i)
                buf[(size_t) i] = st.mix * buf[(size_t) i] + (1.0f - st.mix) * dryLine[(dryPos + (size_t) i) % dryLine.size()];
            dryPos = (dryPos + (size_t) block) % dryLine.size();
            float* chs[1] { buf.data() };
            chrFx.process (chs, 1, block, st.character, polytune::characterHint (*eng, p.transposeSemis, p.referenceA4),
                           polytune::characterHintDelay (lat, monoEngine, rate));
        }
        for (int i = 0; i < block; ++i)
        {
            const int64_t outIdx = idx + i - lat;   // output sample i is the input from `lat` samples earlier
            if (outIdx < s0 || outIdx >= s1) continue;
            out[outIdx - s0] = buf[(size_t) i];
        }
    }
    if (st.mix < 0.999f && ! chrOn)   // (CHARACTER on: the dry part was mixed in above)
    {
        std::vector<float> d ((size_t) len);
        readSrc (s0, d.data(), (int) len);
        for (int64_t i = 0; i < len; ++i) out[i] = st.mix * out[i] + (1.0f - st.mix) * d[(size_t) i];
    }
    const int64_t fade = st.edgeFade < len / 2 ? (int64_t) st.edgeFade : len / 2;
    for (int64_t i = 0; i < len; ++i)
    {
        float f = st.gain;
        if (i < fade) f *= (float) i / (float) fade;
        if (len - 1 - i < fade) f *= (float) (len - 1 - i) / (float) fade;
        out[i] *= f;
    }
    return true;
}

} // namespace polytune::notes
