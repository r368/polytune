#pragma once
// Minimal mono/multichannel WAV reader/writer (16-bit PCM or 32-bit float). No dependencies.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wav {

inline void put32 (std::FILE* f, uint32_t v) { unsigned char b[4] = { (unsigned char) v, (unsigned char) (v >> 8), (unsigned char) (v >> 16), (unsigned char) (v >> 24) }; std::fwrite (b, 1, 4, f); }
inline void put16 (std::FILE* f, uint16_t v) { unsigned char b[2] = { (unsigned char) v, (unsigned char) (v >> 8) }; std::fwrite (b, 1, 2, f); }

// Writes 32-bit float mono WAV.
inline bool writeMono (const std::string& path, const std::vector<float>& x, int sr)
{
    std::FILE* f = std::fopen (path.c_str(), "wb");
    if (! f) return false;
    const uint32_t dataBytes = (uint32_t) (x.size() * 4);
    std::fwrite ("RIFF", 1, 4, f); put32 (f, 36 + dataBytes); std::fwrite ("WAVE", 1, 4, f);
    std::fwrite ("fmt ", 1, 4, f); put32 (f, 16); put16 (f, 3); put16 (f, 1);
    put32 (f, (uint32_t) sr); put32 (f, (uint32_t) sr * 4); put16 (f, 4); put16 (f, 32);
    std::fwrite ("data", 1, 4, f); put32 (f, dataBytes);
    std::fwrite (x.data(), 4, x.size(), f);
    std::fclose (f);
    return true;
}

// Reads PCM16/24/32 or float32 WAV, returns the first channel.
inline bool readMono (const std::string& path, std::vector<float>& out, int& sr)
{
    std::FILE* f = std::fopen (path.c_str(), "rb");
    if (! f) return false;
    std::vector<unsigned char> d;
    unsigned char buf[65536]; size_t n;
    while ((n = std::fread (buf, 1, sizeof buf, f)) > 0) d.insert (d.end(), buf, buf + n);
    std::fclose (f);
    auto u32 = [&] (size_t o) { return (uint32_t) d[o] | ((uint32_t) d[o + 1] << 8) | ((uint32_t) d[o + 2] << 16) | ((uint32_t) d[o + 3] << 24); };
    auto u16 = [&] (size_t o) { return (uint16_t) (d[o] | (d[o + 1] << 8)); };
    if (d.size() < 12 || std::memcmp (d.data(), "RIFF", 4) || std::memcmp (d.data() + 8, "WAVE", 4)) return false;
    size_t pos = 12; int fmt = 0, ch = 0, bits = 0;
    while (pos + 8 <= d.size())
    {
        const uint32_t len = u32 (pos + 4);
        if (! std::memcmp (d.data() + pos, "fmt ", 4))
        {
            fmt = u16 (pos + 8); ch = u16 (pos + 10); sr = (int) u32 (pos + 12); bits = u16 (pos + 22);
            if (fmt == 0xFFFE) fmt = u16 (pos + 32);
        }
        else if (! std::memcmp (d.data() + pos, "data", 4))
        {
            const int bps = bits / 8;
            if (ch <= 0 || bps <= 0) return false;
            const size_t frames = std::min ((size_t) len, d.size() - pos - 8) / (size_t) (bps * ch);
            out.resize (frames);
            const unsigned char* p = d.data() + pos + 8;
            for (size_t i = 0; i < frames; ++i, p += bps * ch)
            {
                if (fmt == 3 && bits == 32) { float v; std::memcpy (&v, p, 4); out[i] = v; }
                else if (bits == 16) out[i] = (float) (int16_t) (p[0] | (p[1] << 8)) / 32768.0f;
                else if (bits == 24) out[i] = (float) ((int32_t) ((p[0] << 8) | (p[1] << 16) | (p[2] << 24)) >> 8) / 8388608.0f;
                else if (bits == 32) out[i] = (float) (int32_t) (p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24)) / 2147483648.0f;
                else return false;
            }
            return true;
        }
        pos += 8 + len + (len & 1);
    }
    return false;
}

} // namespace wav
