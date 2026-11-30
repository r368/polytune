#pragma once
// Minimal mono WAV reader/writer (PCM16 / PCM24 / PCM32 / float32 read, float32 or PCM16 write). No deps.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wav {

inline bool write (const std::string& path, const std::vector<float>& x, int sampleRate, bool asFloat = true)
{
    FILE* f = std::fopen (path.c_str(), "wb");
    if (! f) return false;
    const uint16_t fmtTag = asFloat ? 3 : 1, ch = 1, bits = asFloat ? 32 : 16;
    const uint32_t sr = (uint32_t) sampleRate, blockAlign = ch * bits / 8, byteRate = sr * blockAlign;
    const uint32_t dataBytes = (uint32_t) x.size() * blockAlign;
    const uint32_t riffSize = 4 + (8 + 16) + (8 + dataBytes);
    auto w32 = [&] (uint32_t v) { std::fwrite (&v, 4, 1, f); };
    auto w16 = [&] (uint16_t v) { std::fwrite (&v, 2, 1, f); };
    std::fwrite ("RIFF", 1, 4, f); w32 (riffSize); std::fwrite ("WAVE", 1, 4, f);
    std::fwrite ("fmt ", 1, 4, f); w32 (16); w16 (fmtTag); w16 (ch); w32 (sr); w32 (byteRate); w16 ((uint16_t) blockAlign); w16 (bits);
    std::fwrite ("data", 1, 4, f); w32 (dataBytes);
    if (asFloat) std::fwrite (x.data(), 4, x.size(), f);
    else
        for (float v : x)
        {
            float c = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
            int16_t s = (int16_t) (c * 32767.0f);
            std::fwrite (&s, 2, 1, f);
        }
    std::fclose (f);
    return true;
}

// Reads the first channel. Returns false on unsupported format.
inline bool read (const std::string& path, std::vector<float>& out, int& sampleRate)
{
    FILE* f = std::fopen (path.c_str(), "rb");
    if (! f) return false;
    char id[4]; uint32_t sz;
    if (std::fread (id, 1, 4, f) != 4 || std::memcmp (id, "RIFF", 4) != 0) { std::fclose (f); return false; }
    if (std::fread (&sz, 4, 1, f) != 1 || std::fread (id, 1, 4, f) != 4 || std::memcmp (id, "WAVE", 4) != 0) { std::fclose (f); return false; }
    uint16_t fmtTag = 0, ch = 0, bits = 0; uint32_t sr = 0; bool haveFmt = false;
    while (std::fread (id, 1, 4, f) == 4 && std::fread (&sz, 4, 1, f) == 1)
    {
        if (std::memcmp (id, "fmt ", 4) == 0)
        {
            std::vector<uint8_t> b (sz);
            if (std::fread (b.data(), 1, sz, f) != sz) break;
            std::memcpy (&fmtTag, &b[0], 2); std::memcpy (&ch, &b[2], 2); std::memcpy (&sr, &b[4], 4); std::memcpy (&bits, &b[14], 2);
            if (fmtTag == 0xFFFE && sz >= 26) std::memcpy (&fmtTag, &b[24], 2); // WAVE_FORMAT_EXTENSIBLE
            haveFmt = true;
        }
        else if (std::memcmp (id, "data", 4) == 0 && haveFmt && ch > 0)
        {
            const int bps = bits / 8; const size_t frames = sz / (size_t) (bps * ch);
            std::vector<uint8_t> b (sz);
            const size_t got = std::fread (b.data(), 1, sz, f);
            out.resize (std::min (frames, got / (size_t) (bps * ch)));
            for (size_t i = 0; i < out.size(); ++i)
            {
                const uint8_t* p = &b[i * (size_t) bps * ch];
                float v = 0.0f;
                if (fmtTag == 3 && bits == 32) std::memcpy (&v, p, 4);
                else if (fmtTag == 1 && bits == 16) { int16_t s; std::memcpy (&s, p, 2); v = s / 32768.0f; }
                else if (fmtTag == 1 && bits == 24) { int32_t s = (int32_t) ((uint32_t) p[0] << 8 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 24) >> 8; v = (float) s / 8388608.0f; }
                else if (fmtTag == 1 && bits == 32) { int32_t s; std::memcpy (&s, p, 4); v = (float) ((double) s / 2147483648.0); }
                else { std::fclose (f); return false; }
                out[i] = v;
            }
            sampleRate = (int) sr;
            std::fclose (f);
            return true;
        }
        else
            std::fseek (f, (long) (sz + (sz & 1)), SEEK_CUR);
    }
    std::fclose (f);
    return false;
}

} // namespace wav
