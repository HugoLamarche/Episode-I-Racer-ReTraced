// Playing a recording's drawing (swe1r_capture.h, version 2) through the renderer, without the
// game: the game's own picture (its frames drawn with its whole world), or the frames drawn with
// EP1ReTraced (the game's HUD and effects alone). From a 32-bit rundll32:
//
//   C:\Windows\SysWOW64\rundll32.exe <path>\ddraw.dll,EP1ReTracedReplay <file.swcap> [options]
//
// --from <at>: start there; --speed <x>; --hud: the frames drawn with EP1ReTraced instead; --all: every
// frame; --skip <a-b,c>: those draws of each frame left out; --pt <EP1ReTraced.exe>: those frames over EP1ReTraced's picture of them, as in the game (EP1ReTraced plays
// the recording too, the frame this shows); --shots <at>[,<at>...] --out <dir>: each saved as <dir>\<at>.bmp, then it ends (no window
// shown). <at>: a frame number or a tag ("mark2", "race-start#2", "race:#1"), then "+N" / "-N"
// frames. Space pauses, Left / Right step a frame, Shift+Left / Right 5 seconds, Home the start,
// Escape ends. Its log: ep1-retraced\replay.log next to
// the DLL.
//
// For a video (movie/movie.py): --export <first>-<last> --to <a pipe or file>: every frame shown from
// one recorded frame to another (numbers), its pixels one after the other (Renderer::exportFrame),
// then it ends (no window shown); --preroll <n>: this many played before the first (the path traced
// picture settles); --hdr: in HDR10 (--paper-white <nits>); --pt-args "...": more arguments for EP1ReTraced; --no-hud: without what
// the game draws over both pictures (a capture whose frames hold both alone).
#include "game.h"
#include "render.h"
#include "surface.h"

#include "swe1r_capture.h"

#include <compressapi.h>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

void logTo(const char* name);

namespace {

struct Gfx {
    Swe1rCaptureGfx header;
    long long data;
};
struct Blob {
    Swe1rCaptureBlob header;
    long long data;
};
struct Tag {
    uint32_t frame; // the recorded frame's index
    std::string name;
};

FILE* g_file = nullptr;
DECOMPRESSOR_HANDLE g_decompressor = nullptr;
std::vector<Gfx> g_gfx;           // the frames to show
std::map<uint64_t, Blob> g_blobs;
std::map<uint64_t, Surface*> g_textures;
std::vector<Tag> g_tags;
Picture* g_picture = nullptr; // with --pt: EP1ReTraced's pictures
bool g_quit = false, g_paused = false;
bool g_noHud = false; // --no-hud
int g_mode = 0; // 0 the game's own picture, 1 with EP1ReTraced (its HUD), 2 every frame
std::vector<std::pair<int, int>> g_skip; // --skip: draws left out (numbered from 1 in each frame, as capinfo.py --draws)
int g_step = 0;         // frames to step (Left -1, Right +1)
double g_jump = 0.0;    // seconds to jump (Shift+Left / Right)
bool g_home = false;

bool readPacked(long long at, uint32_t packed, uint32_t raw, std::vector<BYTE>& out) {
    std::vector<BYTE> in(packed);
    _fseeki64(g_file, at, SEEK_SET);
    if (std::fread(in.data(), 1, packed, g_file) != packed) return false;
    out.resize(raw);
    if (packed == raw) {
        std::memcpy(out.data(), in.data(), raw);
        return true;
    }
    SIZE_T got = 0;
    return Decompress(g_decompressor, in.data(), packed, out.data(), raw, &got) && got == raw;
}

const std::vector<BYTE>* blobPixels(uint64_t hash, const Swe1rCaptureBlob*& header) {
    static std::map<uint64_t, std::vector<BYTE>> cache; // (back buffer writes and blits: few)
    auto b = g_blobs.find(hash);
    if (b == g_blobs.end()) return nullptr;
    header = &b->second.header;
    auto c = cache.find(hash);
    if (c != cache.end()) return &c->second;
    if (cache.size() > 64) cache.clear();
    std::vector<BYTE> pixels;
    if (!readPacked(b->second.data, header->packedSize, header->rawSize, pixels)) return nullptr; // (not kept)
    return &(cache[hash] = std::move(pixels));
}

Surface* texture(uint64_t hash, uint32_t flags) {
    if (!hash) return nullptr;
    const uint64_t key = hash ^ (uint64_t(flags) << 62);
    auto t = g_textures.find(key);
    if (t != g_textures.end()) return t->second;
    Surface* s = nullptr;
    auto b = g_blobs.find(hash);
    if (b != g_blobs.end() && b->second.header.kind == SWE1R_BLOB_RGBA) {
        const Swe1rCaptureBlob& h = b->second.header;
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_CAPS;
        desc.dwWidth = h.width;
        desc.dwHeight = h.height;
        desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
        DDPIXELFORMAT& f = desc.ddpfPixelFormat;
        f.dwSize = sizeof(f);
        f.dwFlags = DDPF_RGB | ((flags & 1) ? DDPF_ALPHAPIXELS : 0);
        f.dwRGBBitCount = 32;
        f.dwRBitMask = 0xff;
        f.dwGBitMask = 0xff00;
        f.dwBBitMask = 0xff0000;
        f.dwRGBAlphaBitMask = (flags & 1) ? 0xff000000u : 0u;
        s = new Surface(SurfaceKind::Texture, desc);
        s->rgbaPixels = true;
        s->hasSourceKey = (flags & 2) != 0;
        if (!readPacked(b->second.data, h.packedSize, h.rawSize, s->pixels)) s->pixels.assign(size_t(h.width) * h.height * 4, 0xff);
    } else {
        logf("replay: no texture %016llx\n", hash);
    }
    g_textures[key] = s;
    return s;
}

// With --pt: EP1ReTraced's picture of a recorded frame, waited for (up to timeoutMs; the ones before it
// taken and let go, else EP1ReTraced waits for them to be).
bool waitPicture(uint32_t frame, DWORD timeoutMs) {
    if (!g_picture || !g_picture->block()) return false;
    g_picture->block()->replayFrame = frame + 1;
    const DWORD start = GetTickCount();
    for (;;) {
        if (g_picture->acquire() && g_picture->currentFrame() == frame + 1) return true;
        if (GetTickCount() - start > timeoutMs || g_quit) return false;
        g_renderer.endPictureFrame();
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        Sleep(1);
    }
}

// Starts EP1ReTraced playing the recording into the picture block (its output: ep1-retraced\replay_ep1retraced.log).
bool launchTracer(const std::string& exe, const std::string& recording, const std::string& block, HWND window, const std::string& more) {
    std::string dir = exe.substr(0, exe.find_last_of("\\/") == std::string::npos ? 0 : exe.find_last_of("\\/"));
    std::string cmd = "\"" + exe + "\" --swe1r-picture --swe1r-picture-name " + block + " --swe1r-replay \"" + recording + "\"" +
                      game::tracerArguments(window) + (more.empty() ? "" : " " + more);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileA((std::string(modDir()) + "\\replay_ep1retraced.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    if (out != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
    }
    PROCESS_INFORMATION pi{};
    const bool ok = CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, out != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr,
                                   dir.empty() ? nullptr : dir.c_str(), &si, &pi) != 0;
    logf("replay: %s %s\n", ok ? "started" : "could not start", cmd.c_str());
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    return ok;
}

// One frame's commands through the renderer. The file may come from anyone: every size in it is checked against what
// is there, in 64 bits (this DLL's size_t is 32).
void play(const Gfx& g) try {
    std::vector<BYTE> cmds;
    if (!readPacked(g.data, g.header.packedSize, g.header.rawSize, cmds)) {
        logf("replay: frame %u unreadable\n", g.header.frame);
        return;
    }
    if (g.header.width != g_renderer.width() || g.header.height != g_renderer.height()) g_renderer.resize(g.header.width, g.header.height);
    const BYTE* p = cmds.data();
    const BYTE* end = p + cmds.size();
    int draws = 0;
    bool laid = false; // something drawn: EP1ReTraced's picture is laid under it
    // A frame of both pictures: what is for the other one left out (its states count).
    const uint32_t wanted = g_mode == 0 ? 1u : 2u;
    bool drawn = true, forBoth = (g.header.flags & SWE1R_CAPTURE_GFX_BOTH) != 0;
    if ((g.header.flags & SWE1R_CAPTURE_GFX_BOTH) && g_mode == 0) { // (begun as the game's own is: Renderer::drawHeld)
        g_renderer.fill(nullptr, 0, 0, 0);
        g_renderer.clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f);
    }
    auto take = [&](size_t bytes) -> const BYTE* {
        if (size_t(end - p) < bytes) {
            p = end;
            return nullptr;
        }
        const BYTE* at = p;
        p += std::min((bytes + 3) & ~size_t(3), size_t(end - p));
        return at;
    };
    auto u32 = [](const BYTE* at, int i) {
        uint32_t v;
        std::memcpy(&v, at + i * 4, 4);
        return v;
    };
    while (p + 4 <= end) {
        const uint32_t op = u32(take(4), 0);
        switch (op) {
        case SWE1R_OP_FOR:
            if (const BYTE* f = take(4)) drawn = u32(f, 0) == 0 || u32(f, 0) == wanted, forBoth = u32(f, 0) == 0;
            break;
        case SWE1R_OP_SNAPSHOT: {
            const BYTE* f = take(4 * (256 + 32));
            if (!f) break;
            for (DWORD i = 0; i < 256; ++i) g_renderer.setRenderState(i, u32(f, int(i)));
            for (DWORD i = 0; i < 32; ++i) g_renderer.setTextureStageState(0, i, u32(f, 256 + int(i)));
            break;
        }
        case SWE1R_OP_STATE:
            if (const BYTE* f = take(8)) g_renderer.setRenderState(u32(f, 0), u32(f, 1));
            break;
        case SWE1R_OP_STAGE:
            if (const BYTE* f = take(12)) g_renderer.setTextureStageState(u32(f, 0), u32(f, 1), u32(f, 2));
            break;
        case SWE1R_OP_VIEWPORT:
            if (const BYTE* f = take(sizeof(D3DVIEWPORT2))) {
                D3DVIEWPORT2 v;
                std::memcpy(&v, f, sizeof(v));
                g_renderer.setViewport(v);
            }
            break;
        case SWE1R_OP_TEXTURE:
            if (const BYTE* f = take(12)) g_renderer.setTexture(texture(uint64_t(u32(f, 0)) | uint64_t(u32(f, 1)) << 32, u32(f, 2)));
            break;
        case SWE1R_OP_DRAW: {
            const BYTE* f = take(16);
            if (!f) break;
            const DWORD type = u32(f, 0), fvf = u32(f, 1), vertexCount = u32(f, 2), indexCount = u32(f, 3);
            const bool rhw = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
            const DWORD texCount = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
            const size_t stride = 12 + (rhw ? 4 : 0) + ((fvf & D3DFVF_DIFFUSE) ? 4 : 0) + ((fvf & D3DFVF_SPECULAR) ? 4 : 0) + 8 * texCount;
            const uint64_t wantedBytes = uint64_t(stride) * vertexCount + uint64_t(indexCount) * 2;
            if (uint64_t(end - p) < wantedBytes) {
                p = end;
                break;
            }
            const size_t vertexBytes = stride * vertexCount, indexBytes = size_t(indexCount) * 2;
            const BYTE* vertices = p;
            const WORD* indices = indexCount ? reinterpret_cast<const WORD*>(p + vertexBytes) : nullptr;
            p += std::min((vertexBytes + indexBytes + 3) & ~size_t(3), size_t(end - p));
            ++draws;
            bool skip = !drawn || (g_noHud && forBoth);
            for (DWORD i = 0; i < indexCount && !skip; ++i) skip = indices[i] >= vertexCount; // (damaged: not drawn)
            for (const auto& [a, b] : g_skip) skip |= draws >= a && draws <= b;
            if (!skip) g_renderer.draw(D3DPRIMITIVETYPE(type), fvf, vertices, vertexCount, indices, indexCount), laid = true;
            break;
        }
        case SWE1R_OP_CLEAR: {
            const BYTE* f = take(16);
            if (!f) break;
            const DWORD count = u32(f, 0);
            float z;
            std::memcpy(&z, f + 12, 4);
            if (uint64_t(end - p) < uint64_t(count) * sizeof(D3DRECT)) {
                p = end;
                break;
            }
            const BYTE* rects = count ? take(count * sizeof(D3DRECT)) : nullptr;
            std::vector<D3DRECT> r(count);
            if (rects) std::memcpy(r.data(), rects, count * sizeof(D3DRECT));
            if (drawn) g_renderer.clear(count, count ? r.data() : nullptr, u32(f, 1), u32(f, 2), z);
            break;
        }
        case SWE1R_OP_FILL:
            if (const BYTE* f = take(32); f && drawn) {
                const RECT r{LONG(u32(f, 1)), LONG(u32(f, 2)), LONG(u32(f, 3)), LONG(u32(f, 4))};
                g_renderer.fill(u32(f, 0) ? &r : nullptr, BYTE(u32(f, 5)), BYTE(u32(f, 6)), BYTE(u32(f, 7)));
            }
            break;
        case SWE1R_OP_WRITE:
            if (const BYTE* f = take(28); f && drawn) {
                const Swe1rCaptureBlob* h = nullptr;
                const std::vector<BYTE>* rows = blobPixels(uint64_t(u32(f, 0)) | uint64_t(u32(f, 1)) << 32, h);
                const RECT r{LONG(u32(f, 3)), LONG(u32(f, 4)), LONG(u32(f, 5)), LONG(u32(f, 6))};
                const UINT w = g_renderer.width(), ht = g_renderer.height();
                if (!rows || h->kind != SWE1R_BLOB_RGB565 || r.right - r.left != LONG(h->width) || r.bottom - r.top != LONG(h->height) ||
                    r.left < 0 || r.top < 0 || UINT(r.right) > w || UINT(r.bottom) > ht)
                    break;
                std::vector<uint16_t> full(size_t(w) * ht);
                for (UINT y = 0; y < h->height; ++y)
                    std::memcpy(&full[size_t(r.top + y) * w + r.left], rows->data() + size_t(y) * h->width * 2, h->width * 2);
                g_renderer.writeBack(full.data(), w * 2, &r);
            }
            break;
        case SWE1R_OP_BLIT:
            if (const BYTE* f = take(40); f && drawn && !(g_noHud && forBoth)) {
                const Swe1rCaptureBlob* h = nullptr;
                const std::vector<BYTE>* rgba = blobPixels(uint64_t(u32(f, 0)) | uint64_t(u32(f, 1)) << 32, h);
                if (!rgba || h->kind != SWE1R_BLOB_RGBA) break;
                const RECT src{LONG(u32(f, 2)), LONG(u32(f, 3)), LONG(u32(f, 4)), LONG(u32(f, 5))};
                const RECT dst{LONG(u32(f, 6)), LONG(u32(f, 7)), LONG(u32(f, 8)), LONG(u32(f, 9))};
                g_renderer.blit(reinterpret_cast<const uint32_t*>(rgba->data()), h->width, h->height, src, dst);
            }
            break;
        default:
            logf("replay: frame %u: unknown command %u\n", g.header.frame, op);
            p = end;
            break;
        }
    }
    if (g_noHud && !laid) { // (all of it left out: EP1ReTraced's picture alone, under a triangle of no size)
        const struct { float x, y, z, rhw; } none[3] = {{0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}};
        g_renderer.draw(D3DPT_TRIANGLELIST, D3DFVF_XYZRHW, none, 3, nullptr, 0);
    }
    g_renderer.setTexture(nullptr);
} catch (const std::exception& e) { // (no memory for what it asks)
    logf("replay: frame %u: %s\n", g.header.frame, e.what());
    g_renderer.setTexture(nullptr);
}

LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) g_quit = true;
        else if (wp == VK_SPACE) g_paused = !g_paused;
        else if (wp == VK_HOME) g_home = true;
        else if (wp == VK_LEFT || wp == VK_RIGHT) {
            const int way = wp == VK_LEFT ? -1 : 1;
            if (GetKeyState(VK_SHIFT) & 0x8000) g_jump += 5.0 * way;
            else g_step += way, g_paused = true;
        }
        return 0;
    case WM_CLOSE:
        g_quit = true;
        return 0;
    default:
        return DefWindowProcA(w, msg, wp, lp);
    }
}

// The arguments, split as a command line is (quotes kept together).
std::vector<std::string> split(const char* line) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false, any = false;
    for (const char* c = line; c && *c; ++c) {
        if (*c == '"') quoted = !quoted, any = true;
        else if ((*c == ' ' || *c == '\t') && !quoted) {
            if (any) out.push_back(cur);
            cur.clear();
            any = false;
        } else {
            cur += *c;
            any = true;
        }
    }
    if (any) out.push_back(cur);
    return out;
}

// A recorded frame's index by its position (see the top), -1 when there is none.
long long findFrame(const std::string& position, uint32_t lastFrame) {
    std::string name = position;
    long long offset = 0;
    const size_t sign = name.find_last_of("+-");
    if (sign != std::string::npos && sign > 0 && sign + 1 < name.size() && name.find_first_not_of("0123456789", sign + 1) == std::string::npos) {
        offset = std::atoll(name.c_str() + sign + 1) * (name[sign] == '-' ? -1 : 1);
        name.resize(sign);
    }
    if (name.rfind("frame:", 0) == 0) name.erase(0, 6);
    long long frame = -1;
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string::npos) {
        frame = std::atoll(name.c_str());
    } else {
        int nth = 1;
        const size_t hash = name.find('#');
        if (hash != std::string::npos) {
            nth = std::max(1, std::atoi(name.c_str() + hash + 1));
            name.resize(hash);
        }
        const bool prefix = !name.empty() && name.back() == ':';
        for (const Tag& t : g_tags) {
            if (prefix ? t.name.rfind(name, 0) != 0 : t.name != name) continue;
            if (--nth == 0) {
                frame = t.frame;
                break;
            }
        }
        if (frame < 0) return -1;
    }
    return std::clamp<long long>(frame + offset, 0, lastFrame);
}

// The first frame shown at or after a recorded frame.
size_t gfxAt(long long frame) {
    auto it = std::lower_bound(g_gfx.begin(), g_gfx.end(), frame, [](const Gfx& g, long long f) { return g.header.frame < f; });
    return std::min<size_t>(size_t(it - g_gfx.begin()), g_gfx.size() - 1);
}

bool open(const std::string& path, int mode, std::string& error) try {
    if (fopen_s(&g_file, path.c_str(), "rb") != 0 || !g_file) {
        error = "cannot open " + path;
        return false;
    }
    Swe1rCaptureHeader h{};
    if (std::fread(&h, sizeof(h), 1, g_file) != 1 || h.magic != SWE1R_CAPTURE_MAGIC) {
        error = path + " is not a recording";
        return false;
    }
    if (h.version < 2) {
        error = "recorded before the game's drawing was (version " + std::to_string(h.version) + ")";
        return false;
    }
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &g_decompressor)) {
        error = "no decompressor";
        return false;
    }
    _fseeki64(g_file, 0, SEEK_END);
    const long long end = _ftelli64(g_file);
    long long at = sizeof(h);
    while (at + long long(sizeof(Swe1rCaptureChunk)) <= end) {
        Swe1rCaptureChunk chunk{};
        _fseeki64(g_file, at, SEEK_SET);
        if (std::fread(&chunk, sizeof(chunk), 1, g_file) != 1) break;
        const long long payload = at + long long(sizeof(chunk));
        if (payload + chunk.size > end) break;
        if (chunk.type == SWE1R_CAPTURE_GFX && chunk.size >= sizeof(Swe1rCaptureGfx)) {
            Gfx g{};
            std::fread(&g.header, sizeof(g.header), 1, g_file);
            g.data = payload + long long(sizeof(g.header));
            const bool world = (g.header.flags & SWE1R_CAPTURE_GFX_WORLD) != 0;
            // (sizes as the chunk holds them, else left out: a file cut short or damaged)
            const bool fits = g.header.packedSize <= chunk.size - sizeof(g.header) && g.header.rawSize <= (256u << 20) &&
                              g.header.width && g.header.height && g.header.width <= 16384 && g.header.height <= 16384 &&
                              std::isfinite(g.header.time);
            if (fits && (mode == 2 || (g.header.flags & SWE1R_CAPTURE_GFX_BOTH) || (mode == 0) == world)) g_gfx.push_back(g);
        } else if (chunk.type == SWE1R_CAPTURE_BLOB && chunk.size >= sizeof(Swe1rCaptureBlob)) {
            Blob b{};
            std::fread(&b.header, sizeof(b.header), 1, g_file);
            b.data = payload + long long(sizeof(b.header));
            // (its pixels exactly its size, the size sane, as the chunk holds them: else left out)
            const Swe1rCaptureBlob& h = b.header;
            const uint64_t pixelBytes = h.kind == SWE1R_BLOB_RGB565 ? 2 : 4;
            if (h.width && h.height && h.width <= 16384 && h.height <= 16384 &&
                uint64_t(h.width) * h.height * pixelBytes <= (256u << 20) && uint64_t(h.rawSize) == uint64_t(h.width) * h.height * pixelBytes && h.packedSize <= chunk.size - sizeof(h))
                g_blobs[h.hash] = b;
        } else if (chunk.type == SWE1R_CAPTURE_TAG && chunk.size >= sizeof(Swe1rCaptureTag)) {
            Swe1rCaptureTag t{};
            std::fread(&t, sizeof(t), 1, g_file);
            t.name[sizeof(t.name) - 1] = 0;
            g_tags.push_back({t.frame, t.name});
        }
        at = payload + chunk.size;
    }
    if (g_gfx.empty()) {
        error = "no frames of that kind in " + path;
        return false;
    }
    return true;
} catch (const std::exception& e) {
    error = path + ": " + e.what();
    return false;
}

} // namespace

extern "C" void CALLBACK EP1ReTracedReplay(HWND, HINSTANCE, LPSTR line, int) {
    logTo("replay.log");
    const std::vector<std::string> args = split(line);
    if (args.empty()) {
        logf("replay: no recording named\n");
        return;
    }
    std::string from, shots, out = ".", tracer, tracerMore, exportTo;
    long long exportFirst = -1, exportLast = -1;
    int preroll = 0;
    float paperWhite = 200.0f;
    bool hdrTest = false; // (the frame and pictures in float, as HDR has them)
    double speed = 1.0;
    int mode = 0; // 0 the game's own world, 1 with EP1ReTraced (its HUD), 2 every frame
    for (size_t i = 1; i < args.size(); ++i) {
        const bool more = i + 1 < args.size();
        if (args[i] == "--from" && more) from = args[++i];
        else if (args[i] == "--speed" && more) speed = std::max(0.05, std::atof(args[++i].c_str()));
        else if (args[i] == "--shots" && more) shots = args[++i];
        else if (args[i] == "--out" && more) out = args[++i];
        else if (args[i] == "--hud") mode = 1;
        else if (args[i] == "--all") mode = 2;
        else if (args[i] == "--pt" && more) tracer = args[++i], mode = 1;
        else if (args[i] == "--hdr") hdrTest = true;
        else if (args[i] == "--no-hud") g_noHud = true;
        else if (args[i] == "--paper-white" && more) paperWhite = std::clamp(float(std::atof(args[++i].c_str())), 80.0f, 1000.0f);
        else if (args[i] == "--pt-args" && more) tracerMore = args[++i];
        else if (args[i] == "--export" && more) {
            if (std::sscanf(args[++i].c_str(), "%lld-%lld", &exportFirst, &exportLast) != 2) exportFirst = exportLast = -1;
        } else if (args[i] == "--to" && more) exportTo = args[++i];
        else if (args[i] == "--preroll" && more) preroll = std::max(0, std::atoi(args[++i].c_str()));
        else if (args[i] == "--skip" && more) {
            // "a-b,c": those draws of each frame left out (to find what draws what).
            const std::string list = args[++i];
            for (size_t at = 0; at < list.size();) {
                size_t comma = list.find(',', at);
                if (comma == std::string::npos) comma = list.size();
                const std::string r = list.substr(at, comma - at);
                const size_t dash = r.find('-');
                const int a = std::atoi(r.c_str()), b = dash == std::string::npos ? a : std::atoi(r.c_str() + dash + 1);
                if (a > 0) g_skip.push_back({a, b});
                at = comma + 1;
            }
        }
    }
    std::string error;
    g_mode = mode;
    if (!open(args[0], mode, error)) {
        logf("replay: %s\n", error.c_str());
        if (exportTo.empty()) MessageBoxA(nullptr, error.c_str(), "EP1ReTraced replay", MB_ICONERROR);
        return;
    }
    const uint32_t lastFrame = g_gfx.back().header.frame;
    logf("replay: %s, %zu frames shown, %zu pictures, %zu tags\n", args[0].c_str(), g_gfx.size(), g_blobs.size(), g_tags.size());
    for (const Tag& t : g_tags) logf("replay: tag %s at frame %u\n", t.name.c_str(), t.frame);

    // The window: the recording's shape, most of the screen's height.
    const UINT gw = g_gfx[0].header.width ? g_gfx[0].header.width : 640, gh = g_gfx[0].header.height ? g_gfx[0].header.height : 480;
    WNDCLASSA wc{};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = "EP1ReTracedReplay";
    RegisterClassA(&wc);
    const int screenH = GetSystemMetrics(SM_CYSCREEN);
    const int ch = std::min<int>(int(gh), screenH * 3 / 4), cw = int(float(ch) * float(gw) / float(gh));
    RECT r{0, 0, cw, ch};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND window = CreateWindowA("EP1ReTracedReplay", "EP1ReTraced replay", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                                r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    char block[64];
    std::snprintf(block, sizeof(block), "Local\\EP1ReTraced_Picture_Replay_%lu", GetCurrentProcessId());
    g_renderer.setReplay(true, tracer.empty() ? nullptr : block);
    if (!window || !g_renderer.init(window, gw, gh)) {
        logf("replay: no window or renderer\n");
        return;
    }
    if (hdrTest && (!tracer.empty() || !exportTo.empty())) g_renderer.forceHdr(paperWhite);
    if (!tracer.empty()) {
        g_picture = &g_renderer.picture();
        if (!launchTracer(tracer, args[0], block, window, tracerMore)) g_picture = nullptr;
    }

    // Frames for a video.
    if (!exportTo.empty()) {
        const HANDLE file = CreateFileA(exportTo.c_str(), GENERIC_WRITE, 0, nullptr,
                                        exportTo.rfind("\\\\.\\pipe\\", 0) == 0 ? OPEN_EXISTING : CREATE_ALWAYS, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE || exportFirst < 0) {
            logf("replay: nothing to export to (%s)\n", exportTo.c_str());
        } else {
            const size_t first = gfxAt(exportFirst);
            size_t begin = first > size_t(preroll) ? first - size_t(preroll) : 0;
            int written = 0, missing = 0;
            for (size_t i = begin; i < g_gfx.size() && (i == first || long long(g_gfx[i].header.frame) <= exportLast) && !g_quit; ++i) {
                if (g_picture) {
                    // (the first settles, as a picture asked for does: EP1ReTraced loads the scene meanwhile)
                    for (int k = i == begin ? 64 : 1; k > 0; --k) {
                        if (!waitPicture(g_gfx[i].header.frame, i == begin ? 120000 : 10000)) {
                            missing += i >= first;
                            break;
                        }
                        if (k == 1) break;
                        play(g_gfx[i]);
                        g_renderer.presentReplay();
                    }
                }
                play(g_gfx[i]);
                if (i >= first) {
                    if (!g_renderer.exportFrame(file)) {
                        logf("replay: export cut short (error %lu)\n", GetLastError());
                        break;
                    }
                    ++written;
                }
                g_renderer.presentReplay();
            }
            FlushFileBuffers(file);
            logf("replay: exported %d frames %ux%u %s, %d without EP1ReTraced's picture\n", written, g_renderer.width(), g_renderer.height(),
                 g_renderer.hdr() ? "HDR10" : "SDR", missing);
        }
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        DestroyWindow(window);
        return;
    }

    // Pictures asked for: each saved, then the end.
    std::vector<std::pair<size_t, std::string>> targets;
    for (size_t at = 0; at < shots.size();) {
        size_t comma = shots.find(',', at);
        if (comma == std::string::npos) comma = shots.size();
        const std::string name = shots.substr(at, comma - at);
        at = comma + 1;
        const long long frame = name.empty() ? -1 : findFrame(name, lastFrame);
        if (frame < 0) logf("replay: no %s\n", name.c_str());
        else targets.push_back({gfxAt(frame), name});
    }
    if (!shots.empty()) {
        CreateDirectoryA(out.c_str(), nullptr);
        for (const auto& [index, name] : targets) {
            if (g_picture) {
                // EP1ReTraced's picture of it, once it has settled (64 of them: it accumulates while the
                // frame stays; the first can take long, EP1ReTraced loading the scene).
                for (int k = 0; k < 64; ++k) {
                    if (!waitPicture(g_gfx[index].header.frame, k == 0 ? 120000 : 5000)) break;
                    play(g_gfx[index]);
                    g_renderer.presentReplay();
                }
            }
            play(g_gfx[index]);
            std::string file = name;
            for (char& c : file)
                if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '+' && c != '_') c = '_';
            const std::string path = out + "\\" + file + ".bmp";
            logf("replay: %s (frame %u) -> %s %s\n", name.c_str(), g_gfx[index].header.frame, path.c_str(),
                 g_renderer.saveBackBuffer(path.c_str()) ? "saved" : "NOT SAVED");
        }
        DestroyWindow(window);
        return;
    }

    ShowWindow(window, SW_SHOW);
    size_t index = 0;
    if (!from.empty()) {
        const long long frame = findFrame(from, lastFrame);
        if (frame >= 0) index = gfxAt(frame);
        else logf("replay: no %s, from the start\n", from.c_str());
    }
    LARGE_INTEGER frequency, before, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    double clock = g_gfx[index].header.time;
    size_t shown = SIZE_MAX;
    DWORD titled = 0;
    while (!g_quit) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        QueryPerformanceCounter(&now);
        const double dt = std::min(0.25, double(now.QuadPart - before.QuadPart) / double(frequency.QuadPart));
        before = now;
        if (g_home) {
            g_home = false;
            index = 0;
            clock = g_gfx[0].header.time;
        } else if (g_jump != 0.0) {
            // Seconds back or ahead: the frame due then.
            clock = std::max(g_gfx[0].header.time, clock + g_jump);
            g_jump = 0.0;
            auto it = std::upper_bound(g_gfx.begin(), g_gfx.end(), clock, [](double t, const Gfx& g) { return t < g.header.time; });
            index = it == g_gfx.begin() ? 0 : size_t(it - g_gfx.begin()) - 1;
        } else if (g_step) {
            index = size_t(std::clamp<long long>(static_cast<long long>(index) + g_step, 0, static_cast<long long>(g_gfx.size()) - 1));
            g_step = 0;
            clock = g_gfx[index].header.time;
        } else if (!g_paused) {
            // At the recording's own pace (the newest frame due).
            clock += dt * speed;
            while (index + 1 < g_gfx.size() && g_gfx[index + 1].header.time <= clock) ++index;
        }
        if (g_picture) {
            // Each frame over EP1ReTraced's picture of it (as long as EP1ReTraced takes: a second at most).
            waitPicture(g_gfx[index].header.frame, shown == SIZE_MAX ? 60000 : 1000);
            play(g_gfx[index]);
            shown = index;
        } else if (index != shown) {
            play(g_gfx[index]);
            shown = index;
        }
        g_renderer.presentReplay();
        if (GetTickCount() - titled > 250) {
            titled = GetTickCount();
            std::string tag;
            for (const Tag& t : g_tags)
                if (t.frame <= g_gfx[index].header.frame) tag = t.name;
            char title[160];
            std::snprintf(title, sizeof(title), "EP1ReTraced replay  %.2f s  frame %u  %s%s   (Space pause, Left/Right step, Shift 5 s, Home start, Esc quit)",
                          g_gfx[index].header.time, g_gfx[index].header.frame, tag.c_str(), g_paused ? "  [paused]" : "");
            SetWindowTextA(window, title);
        }
    }
    DestroyWindow(window);
}
