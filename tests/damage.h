// Damaged captures for the tests: a real one (swe1r_capture.h) with random harm done to it. Half of them get it in their
// bytes as they are; the others in the drawing commands and headers themselves (unpacked, harmed, stored as is), which
// a flipped packed byte rarely reaches.
#pragma once
#include <windows.h>
#include <compressapi.h>
#include "swe1r_capture.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

struct Damage {
    std::vector<uint8_t> whole;
    std::mt19937 rng;
    DECOMPRESSOR_HANDLE unpacker = nullptr;

    static std::vector<uint8_t> read(const char* path, size_t most) {
        std::vector<uint8_t> b;
        FILE* f = std::fopen(path, "rb");
        if (!f) return b;
        b.resize(most);
        b.resize(std::fread(b.data(), 1, most, f));
        std::fclose(f);
        return b;
    }
    uint32_t pick(uint32_t n) { return n ? rng() % n : 0; }
    // A number likely to be mishandled, or any.
    uint32_t nasty() {
        static const uint32_t k[] = {0, 1, 2, 3, 0x7f, 0xff, 0xffff, 0x10000, 0x7fffffff, 0x80000000u, 0xffffffffu, 0xfffffffdu, 0x10000000,
                                     0x20000000, 0x40000000, 0x15555556, 0x7fc00000, 0x7f800000, 16384, 16385, 4096, 0xF00, 0x1C4};
        return pick(4) ? k[pick(sizeof(k) / 4)] : rng();
    }
    void harm(uint8_t* p, size_t n) {
        if (n < 4) return;
        for (uint32_t times = 1 + pick(6); times; --times) {
            const size_t at = size_t(rng()) % (n - 3);
            const uint32_t v = nasty();
            if (pick(3)) std::memcpy(p + (at & ~size_t(3)), &v, 4);
            else p[at] ^= uint8_t(1u << pick(8));
        }
    }
    std::vector<uint8_t> next() {
        std::vector<uint8_t> out;
        if (pick(2) == 0) {
            out = whole;
            const bool start = pick(2) == 0;
            harm(out.data(), start ? std::min<size_t>(out.size(), 4096) : out.size());
            if (pick(4) == 0) out.resize(size_t(rng()) % out.size());
            return out;
        }
        out.assign(whole.begin(), whole.begin() + sizeof(Swe1rCaptureHeader));
        size_t at = sizeof(Swe1rCaptureHeader);
        while (at + 8 <= whole.size()) {
            Swe1rCaptureChunk c;
            std::memcpy(&c, &whole[at], 8);
            if (at + 8 + c.size > whole.size()) break;
            std::vector<uint8_t> body(whole.begin() + at + 8, whole.begin() + at + 8 + c.size);
            size_t head = c.type == SWE1R_CAPTURE_GFX ? sizeof(Swe1rCaptureGfx) : c.type == SWE1R_CAPTURE_BLOB ? sizeof(Swe1rCaptureBlob)
                          : c.type == SWE1R_CAPTURE_FRAME ? sizeof(Swe1rCaptureFrame) : body.size();
            if (c.type == SWE1R_CAPTURE_GFX && pick(2)) {
                Swe1rCaptureGfx g;
                std::memcpy(&g, body.data(), sizeof(g));
                std::vector<uint8_t> raw(g.rawSize);
                SIZE_T got = 0;
                if (Decompress(unpacker, body.data() + sizeof(g), g.packedSize, raw.data(), raw.size(), &got) && got == raw.size()) {
                    harm(raw.data(), pick(2) ? raw.size() : std::min<size_t>(raw.size(), 4000));
                    if (pick(8) == 0) raw.resize(size_t(rng()) % raw.size());
                    g.rawSize = g.packedSize = uint32_t(raw.size());
                    body.assign(reinterpret_cast<uint8_t*>(&g), reinterpret_cast<uint8_t*>(&g) + sizeof(g));
                    body.insert(body.end(), raw.begin(), raw.end());
                }
            }
            if (pick(12) == 0) harm(body.data(), std::min(head, body.size()));
            c.size = uint32_t(body.size());
            out.insert(out.end(), reinterpret_cast<uint8_t*>(&c), reinterpret_cast<uint8_t*>(&c) + 8);
            out.insert(out.end(), body.begin(), body.end());
            at += 8 + size_t(whole.size() - at >= 8 ? *reinterpret_cast<const uint32_t*>(&whole[at + 4]) : 0);
        }
        return out;
    }
    bool begin(const char* path, uint32_t seed, size_t most) {
        whole = read(path, most);
        rng.seed(seed);
        return whole.size() > 4096 && CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &unpacker);
    }
    static void write(const std::string& path, const std::vector<uint8_t>& b) {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) std::abort();
        std::fwrite(b.data(), 1, b.size(), f);
        std::fclose(f);
    }
};
