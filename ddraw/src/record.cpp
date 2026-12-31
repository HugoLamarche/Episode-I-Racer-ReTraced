#include "record.h"

#include "swe1r_capture.h"

#include <compressapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

namespace record {

namespace {

// One chunk for the writer thread: a frame (its header, key events and raw bridge, packed there),
// its drawing (raw commands, packed there), a picture it uses, or a tag.
struct Item {
    uint32_t type = 0;
    Swe1rCaptureFrame frame{};
    std::vector<uint32_t> keys;
    std::vector<BYTE> bridge;
    Swe1rCaptureTag tag{};
    Swe1rCaptureGfx gfx{};
    Swe1rCaptureBlob blob{};
    Swe1rCaptureCamera camera{};
    std::vector<BYTE> data; // the drawing's commands, a blob's pixels
};

// The writer: a queue the game's thread fills and a thread that empties it into the file. A
// full queue drops frames and their drawing (the next frame is packed against the last one
// written: nothing breaks); never a picture (later drawing names it).
constexpr size_t MaxQueued = 16;
CRITICAL_SECTION g_lock;
CONDITION_VARIABLE g_wake;
std::deque<Item> g_queue;
std::vector<std::vector<BYTE>> g_spare; // bridge buffers to use again
bool g_stopping = false;
HANDLE g_thread = nullptr;
FILE* g_file = nullptr;
std::string g_path;
std::atomic<uint64_t> g_written{0}; // the file's size (the writer's)
// A capture forgotten stops on its own: at this size or after this long.
constexpr uint64_t MaxBytes = 8ull << 30;
constexpr double MaxSeconds = 30.0 * 60.0;

bool g_active = false;
uint32_t g_index = 0;   // the next frame's
uint32_t g_marks = 0;   // Alt+T tags so far
bool g_markAsked = false;
bool g_startAsked = false;
LARGE_INTEGER g_start{}, g_frequency{};
uint32_t g_keysSeen = 0; // the picture block's keyCount at the last frame
uint32_t g_dropped = 0;

// This frame's drawing so far, and the pictures already in the file.
std::vector<BYTE> g_commands;
std::unordered_set<uint64_t> g_blobs;
double g_lastWorld = -1.0;   // when the last frame with the game's own world was
uint32_t g_framesSinceWorld = 0;
uint64_t g_gfxBytes = 0, g_blobBytes = 0; // raw, for the log

uint32_t g_cameraSeen = 0; // Swe1rPicture::photoCameraCount of the last camera kept

// What the game's state was last frame, for its tags.
struct Seen {
    bool racing = false, intro = false, photo = false;
    int32_t planet = -1, track = -1;
} g_seen;

double now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_start.QuadPart) / double(g_frequency.QuadPart);
}

void writeChunk(uint32_t type, const void* a, uint32_t aSize, const void* b = nullptr, uint32_t bSize = 0, const void* c = nullptr,
                uint32_t cSize = 0) {
    const Swe1rCaptureChunk chunk{type, aSize + bSize + cSize};
    g_written += sizeof(chunk) + uint64_t(aSize) + bSize + cSize;
    std::fwrite(&chunk, sizeof(chunk), 1, g_file);
    if (aSize) std::fwrite(a, 1, aSize, g_file);
    if (bSize) std::fwrite(b, 1, bSize, g_file);
    if (cSize) std::fwrite(c, 1, cSize, g_file);
}

DWORD WINAPI writer(void*) {
    COMPRESSOR_HANDLE compressor = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &compressor)) compressor = nullptr;
    std::vector<BYTE> last(sizeof(Swe1rBridge), 0), work(sizeof(Swe1rBridge)), packed;
    uint32_t sinceKey = SWE1R_CAPTURE_KEY_INTERVAL;
    // Packed into `packed` (as it is when that does not make it smaller): its size.
    auto pack = [&](const BYTE* data, size_t size) -> uint32_t {
        packed.resize(size + 4096);
        SIZE_T out = 0;
        if (!compressor || !Compress(compressor, data, size, packed.data(), packed.size(), &out) || out >= size) {
            std::memcpy(packed.data(), data, size);
            out = size;
        }
        return uint32_t(out);
    };
    DWORD flushed = 0;
    for (;;) {
        EnterCriticalSection(&g_lock);
        while (g_queue.empty() && !g_stopping) SleepConditionVariableCS(&g_wake, &g_lock, INFINITE);
        if (g_queue.empty()) {
            LeaveCriticalSection(&g_lock);
            break;
        }
        Item item = std::move(g_queue.front());
        g_queue.pop_front();
        LeaveCriticalSection(&g_lock);

        if (item.type == SWE1R_CAPTURE_TAG) {
            writeChunk(SWE1R_CAPTURE_TAG, &item.tag, sizeof(item.tag));
        } else if (item.type == SWE1R_CAPTURE_CAMERA) {
            writeChunk(SWE1R_CAPTURE_CAMERA, &item.camera, sizeof(item.camera));
        } else if (item.type == SWE1R_CAPTURE_BLOB) {
            item.blob.rawSize = uint32_t(item.data.size());
            item.blob.packedSize = pack(item.data.data(), item.data.size());
            writeChunk(SWE1R_CAPTURE_BLOB, &item.blob, sizeof(item.blob), packed.data(), item.blob.packedSize);
        } else if (item.type == SWE1R_CAPTURE_GFX) {
            item.gfx.rawSize = uint32_t(item.data.size());
            item.gfx.packedSize = pack(item.data.data(), item.data.size());
            writeChunk(SWE1R_CAPTURE_GFX, &item.gfx, sizeof(item.gfx), packed.data(), item.gfx.packedSize);
        } else {
            const bool key = ++sinceKey >= SWE1R_CAPTURE_KEY_INTERVAL;
            if (key) sinceKey = 0;
            const BYTE* state = item.bridge.data();
            for (size_t i = 0; i < work.size(); ++i) work[i] = key ? state[i] : BYTE(state[i] ^ last[i]);
            std::memcpy(last.data(), state, last.size());
            item.frame.flags |= key ? SWE1R_CAPTURE_KEYFRAME : 0u;
            item.frame.keyEvents = uint32_t(item.keys.size());
            item.frame.bridgeSize = uint32_t(work.size());
            item.frame.packedSize = pack(work.data(), work.size());
            writeChunk(SWE1R_CAPTURE_FRAME, &item.frame, sizeof(item.frame), item.keys.data(), uint32_t(item.keys.size() * 4),
                       packed.data(), item.frame.packedSize);
        }
        // On disk every second or so (its size shows it growing; a crash loses little).
        if (GetTickCount() - flushed > 1000) {
            std::fflush(g_file);
            flushed = GetTickCount();
        }
        EnterCriticalSection(&g_lock);
        if (!item.bridge.empty()) g_spare.push_back(std::move(item.bridge));
        LeaveCriticalSection(&g_lock);
    }
    if (compressor) CloseCompressor(compressor);
    return 0;
}

void push(Item&& item) {
    EnterCriticalSection(&g_lock);
    g_queue.push_back(std::move(item));
    LeaveCriticalSection(&g_lock);
    WakeConditionVariable(&g_wake);
}

// EP1ReTraced's camera in photo mode, when it is a new one (and whole: EP1ReTraced may be writing it).
void camera(const Swe1rPicture& block) {
    for (int tries = 0; tries < 4; ++tries) {
        const uint32_t count = block.photoCameraCount;
        if (count == 0 || count == g_cameraSeen) return;
        if (count & 1) {
            YieldProcessor();
            continue;
        }
        MemoryBarrier();
        float c[7];
        for (int i = 0; i < 7; ++i) c[i] = block.photoCamera[i];
        const int64_t when = block.photoCameraTime;
        MemoryBarrier();
        if (block.photoCameraCount != count) continue;
        g_cameraSeen = count;
        Item item;
        item.type = SWE1R_CAPTURE_CAMERA;
        item.camera.time = double(when - g_start.QuadPart) / double(g_frequency.QuadPart);
        item.camera.frame = g_index;
        std::memcpy(item.camera.eye, c, 12);
        std::memcpy(item.camera.forward, c + 3, 12);
        item.camera.fov = c[6];
        push(std::move(item));
        return;
    }
}

uint32_t modelBlockSize() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (char* slash = std::strrchr(path, '\\')) *slash = 0;
    std::strcat(path, "\\data\\lev01\\out_modelblock.bin");
    WIN32_FILE_ATTRIBUTE_DATA a{};
    return GetFileAttributesExA(path, GetFileExInfoStandard, &a) ? a.nFileSizeLow : 0u;
}

void start(UINT width, UINT height) {
    static bool once = false;
    if (!once) {
        once = true;
        InitializeCriticalSection(&g_lock);
        InitializeConditionVariable(&g_wake);
    }
    const std::string dir = std::string(modDir()) + "\\captures";
    CreateDirectoryA(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[64];
    std::snprintf(name, sizeof(name), "\\%04u%02u%02u-%02u%02u%02u.swcap", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    g_path = dir + name;
    for (int n = 2; GetFileAttributesA(g_path.c_str()) != INVALID_FILE_ATTRIBUTES && n < 1000; ++n) {
        std::string numbered = name;
        numbered.insert(numbered.size() - 6, "_" + std::to_string(n)); // (before ".swcap")
        g_path = dir + numbered;
    }
    g_file = std::fopen(g_path.c_str(), "wb");
    if (!g_file) {
        logf("record: cannot write %s\n", g_path.c_str());
        return;
    }
    std::setvbuf(g_file, nullptr, _IOFBF, 1 << 20);
    Swe1rCaptureHeader h{};
    h.magic = SWE1R_CAPTURE_MAGIC;
    h.version = SWE1R_CAPTURE_VERSION;
    h.bridgeVersion = SWE1R_BRIDGE_VERSION;
    h.bridgeSize = sizeof(Swe1rBridge);
    h.width = width;
    h.height = height;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    h.started = uint64_t(ft.dwHighDateTime) << 32 | ft.dwLowDateTime;
    h.modelBlockSize = modelBlockSize();
    std::fwrite(&h, sizeof(h), 1, g_file);
    g_written = sizeof(h);
    g_stopping = false;
    g_thread = CreateThread(nullptr, 0, writer, nullptr, 0, nullptr);
    g_index = g_marks = g_dropped = 0;
    g_markAsked = false;
    g_seen = Seen{};
    g_commands.clear();
    g_blobs.clear();
    g_cameraSeen = 0;
    g_lastWorld = -1.0;
    g_framesSinceWorld = 0;
    g_gfxBytes = g_blobBytes = 0;
    QueryPerformanceFrequency(&g_frequency);
    QueryPerformanceCounter(&g_start);
    g_active = true;
    logf("record: recording into %s\n", g_path.c_str());
}

void stop() {
    g_active = false;
    EnterCriticalSection(&g_lock);
    g_stopping = true;
    LeaveCriticalSection(&g_lock);
    WakeConditionVariable(&g_wake);
    if (g_thread) {
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_file) {
        const long long bytes = _ftelli64(g_file);
        std::fclose(g_file);
        g_file = nullptr;
        logf("record: %s done, %u frames (%u dropped), %lld KB (drawing %llu MB, pictures %llu MB before packing)\n", g_path.c_str(),
             g_index, g_dropped, bytes / 1024, g_gfxBytes >> 20, g_blobBytes >> 20);
    }
    g_spare.clear();
    g_commands.clear();
    g_blobs.clear();
}

void tag(const char* name, bool manual) {
    Item item;
    item.type = SWE1R_CAPTURE_TAG;
    item.tag.frame = g_index;
    item.tag.manual = manual ? 1u : 0u;
    std::snprintf(item.tag.name, sizeof(item.tag.name), "%s", name);
    push(std::move(item));
    logf("record: tag %s at frame %u\n", name, g_index);
}

// The game's state tags itself: a race (its planet and track), its intro (the race viewport
// letterboxed), its start, back to the menus, photo mode.
void autoTags(const Swe1rBridge* b, bool photo) {
    const bool racing = b && b->racing;
    const bool intro = racing && b->viewports[1].rect[1] > 8;
    char name[40];
    if (racing && (!g_seen.racing || b->planet != g_seen.planet || b->planetTrackNumber != g_seen.track)) {
        std::snprintf(name, sizeof(name), "race:%d.%d", b->planet, b->planetTrackNumber);
        tag(name, false);
    }
    if (!racing && g_seen.racing) tag("menu", false);
    if (intro && !g_seen.intro) tag("intro", false);
    if (racing && !intro && g_seen.intro) tag("race-start", false);
    if (photo != g_seen.photo) tag(photo ? "photo" : "photo-end", false);
    g_seen.racing = racing;
    g_seen.intro = intro;
    g_seen.photo = photo;
    g_seen.planet = racing ? b->planet : -1;
    g_seen.track = racing ? b->planetTrackNumber : -1;
}

} // namespace

void toggle() {
    if (g_active) stop();
    else g_startAsked = !g_startAsked; // (begun with the next frame: its size goes in the header)
}

void mark() {
    if (g_active) g_markAsked = true;
}

bool active() { return g_active; }

double seconds() { return g_active ? now() : 0.0; }

bool worldNext() {
    // About 30 a second, and never more than one frame in three (a slow game keeps most of its
    // frames for EP1ReTraced's picture).
    if (!g_active) return false;
    ++g_framesSinceWorld;
    const double t = now();
    if (g_framesSinceWorld < 3 || (g_lastWorld >= 0.0 && t - g_lastWorld < 1.0 / 30.0)) return false;
    g_lastWorld = t;
    g_framesSinceWorld = 0;
    return true;
}

void command(uint32_t op, const void* a, size_t aSize, const void* b, size_t bSize, const void* c, size_t cSize) {
    if (!g_active) return;
    const size_t at = g_commands.size();
    const size_t padded = (cSize + 3) & ~size_t(3);
    g_commands.resize(at + 4 + aSize + bSize + padded, 0);
    BYTE* p = g_commands.data() + at;
    std::memcpy(p, &op, 4);
    if (aSize) std::memcpy(p + 4, a, aSize);
    if (bSize) std::memcpy(p + 4 + aSize, b, bSize);
    if (cSize) std::memcpy(p + 4 + aSize + bSize, c, cSize);
}

bool empty() { return g_commands.empty(); }

bool hasBlob(uint64_t hash) { return !g_active || g_blobs.count(hash) > 0; }

void blob(uint64_t hash, uint32_t kind, UINT width, UINT height, const void* data, size_t size) {
    if (!g_active || !g_blobs.insert(hash).second) return;
    Item item;
    item.type = SWE1R_CAPTURE_BLOB;
    item.blob.hash = hash;
    item.blob.kind = kind;
    item.blob.width = width;
    item.blob.height = height;
    item.data.assign(static_cast<const BYTE*>(data), static_cast<const BYTE*>(data) + size);
    g_blobBytes += size;
    push(std::move(item));
}

uint64_t hash(const void* data, size_t size) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ size;
    const BYTE* p = static_cast<const BYTE*>(data);
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = _rotl64(h ^ w, 27) * 0xff51afd7ed558ccdull;
    }
    for (; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    h ^= h >> 33;
    return h ? h : 1;
}

void pace() {
    static LONGLONG due = 0;
    static double fps = 0.0;
    static bool was = false;
    if (g_active != was) {
        was = g_active;
        due = 0;
        fps = 0.0;
        if (FILE* f = g_active ? std::fopen((std::string(modDir()) + "\\capture_fps.txt").c_str(), "rb") : nullptr) {
            if (std::fscanf(f, "%lf", &fps) != 1 || fps < 10.0 || fps > 500.0) fps = 0.0;
            std::fclose(f);
            if (fps > 0.0) logf("record: %.3g frames a second (ep1-retraced\\capture_fps.txt)\n", fps);
        }
    }
    if (!g_active || fps <= 0.0) return;
    const LONGLONG step = LONGLONG(double(g_frequency.QuadPart) / fps + 0.5);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    if (!due || t.QuadPart - due > step) due = t.QuadPart; // (the first, or late by a whole frame: from now on)
    while (t.QuadPart < due) {
        if (due - t.QuadPart > g_frequency.QuadPart / 500) Sleep(1);
        else YieldProcessor();
        QueryPerformanceCounter(&t);
    }
    due += step;
}

void frame(const Swe1rBridge* bridge, const Swe1rPicture* block, UINT width, UINT height, bool photo, bool world, bool drew, bool both) {
    if (g_startAsked && bridge) {
        g_startAsked = false;
        start(width, height);
        g_commands.clear(); // (begun mid-frame: from the next one)
        return;
    }
    if (!g_active || !bridge) return;
    if (g_written >= MaxBytes || now() >= MaxSeconds) {
        logf("record: stopped at %llu MB / %.0f s (the most a capture takes)\n", (unsigned long long)(g_written >> 20), now());
        stop();
        return;
    }
    autoTags(bridge, photo);
    if (g_markAsked) {
        g_markAsked = false;
        char name[16];
        std::snprintf(name, sizeof(name), "mark%u", ++g_marks);
        tag(name, true);
    }
    EnterCriticalSection(&g_lock);
    const bool full = g_queue.size() >= MaxQueued;
    std::vector<BYTE> spare;
    if (!full && !g_spare.empty()) {
        spare = std::move(g_spare.back());
        g_spare.pop_back();
    }
    LeaveCriticalSection(&g_lock);
    if (full) {
        ++g_dropped;
        g_commands.clear();
        return;
    }
    const double t = now();
    if (drew && !g_commands.empty()) {
        Item gfx;
        gfx.type = SWE1R_CAPTURE_GFX;
        gfx.gfx.frame = g_index;
        gfx.gfx.flags = both ? SWE1R_CAPTURE_GFX_BOTH : world ? SWE1R_CAPTURE_GFX_WORLD : 0u;
        gfx.gfx.time = t;
        gfx.gfx.width = width;
        gfx.gfx.height = height;
        g_gfxBytes += g_commands.size();
        gfx.data.swap(g_commands);
        push(std::move(gfx));
    }
    g_commands.clear();
    if (photo && block) camera(*block);
    Item item;
    item.type = SWE1R_CAPTURE_FRAME;
    item.bridge = std::move(spare);
    Swe1rCaptureFrame& f = item.frame;
    f.index = g_index++;
    f.time = t;
    f.width = width;
    f.height = height;
    if (photo) f.flags |= SWE1R_CAPTURE_PHOTO;
    if (block) {
        if (block->menuOpen) f.flags |= SWE1R_CAPTURE_MENU;
        Swe1rCaptureInput& in = f.input;
        in.cursor[0] = block->cursor[0];
        in.cursor[1] = block->cursor[1];
        in.buttons = block->buttons;
        in.wheel = block->wheel;
        in.mouseDelta[0] = block->mouseDelta[0];
        in.mouseDelta[1] = block->mouseDelta[1];
        const uint32_t count = block->keyCount;
        in.keyCount = count;
        if (f.index == 0) g_keysSeen = count; // (only what comes while recording)
        if (count - g_keysSeen > SWE1R_PICTURE_KEYS) g_keysSeen = count - SWE1R_PICTURE_KEYS;
        for (; g_keysSeen != count; ++g_keysSeen) item.keys.push_back(uint32_t(block->keys[g_keysSeen % SWE1R_PICTURE_KEYS]));
    }
    item.bridge.resize(sizeof(Swe1rBridge));
    std::memcpy(item.bridge.data(), bridge, sizeof(Swe1rBridge));
    push(std::move(item));
}

} // namespace record
