#include "game.h"

#include "input.h"
#include "render.h"

#include "swe1r_bridge.h"
#include "ep1retraced_version.h" // (made at build time: tools\version.ps1)

#include <dxgi1_6.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>

namespace game {

namespace {

// ---------------------------------------------------------------- the bridge

HANDLE g_bridgeMap = nullptr;
Swe1rBridge* g_bridge = nullptr;

// Where each loaded model lies in the asset buffer, and whether EP1ReTraced draws it.
struct LoadedModel {
    BYTE *start, *end;
    int id;
    bool world;
    bool track; // a 'Trak': EP1ReTraced draws it from the file, not from the instance list
};
// A race loads many small models (parts, effects): room for all, and when full the oldest one
// the game draws itself goes first, never a track or a pod (it would come back on screen).
constexpr int MaxModels = 1024;
LoadedModel g_models[MaxModels];
int g_modelCount = 0;
DWORD g_meshDrawn = 0, g_meshSkipped = 0;

// A heartbeat under a second old. EP1ReTraced makes its beats odd (never 0), so one can be a
// millisecond ahead of this clock: a signed age.
// The racers' models (swrRacer_PodData, 0x4c2700: 23 entries of 0x34 bytes): +4 its pod
// ('Podd'), +0xc the one-piece body the game shows from afar (a 'Part').
constexpr int RacerCount = 23;
int racerField(int racer, int field) { return reinterpret_cast<const int32_t*>(0x4c2700 + racer * 0x34)[field]; }

// A racer's far body: the pod it stands for (-1 = none).
int podOfFarBody(int id) {
    for (int r = 0; r < RacerCount; ++r)
        if (racerField(r, 3) == id) return racerField(r, 1);
    return -1;
}

bool fresh(uint32_t beat) { return beat && int32_t(GetTickCount() - beat) < 1000; }

void openBridge() {
    logf("EP1ReTraced %s\n", EP1RETRACED_VERSION);
    g_bridgeMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Swe1rBridge), SWE1R_BRIDGE_NAME);
    if (!g_bridgeMap) {
        logf("bridge: no shared memory (%lu)\n", GetLastError());
        return;
    }
    g_bridge = static_cast<Swe1rBridge*>(MapViewOfFile(g_bridgeMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Swe1rBridge)));
    if (!g_bridge) return;
    std::memset(g_bridge, 0, sizeof(*g_bridge));
    g_bridge->magic = SWE1R_BRIDGE_MAGIC;
    g_bridge->version = SWE1R_BRIDGE_VERSION;
    logf("bridge: %s, %u bytes\n", SWE1R_BRIDGE_NAME, unsigned(sizeof(Swe1rBridge)));
}

// The game's objects live in per-type arrays: eventManagerMain (0x4bfec0) points to a null-
// terminated list of managers {tag, flags, count, size, head, ...} (0x450b30).
constexpr uint32_t tag(char a, char b, char c, char d) {
    return uint32_t(BYTE(a)) << 24 | uint32_t(BYTE(b)) << 16 | uint32_t(BYTE(c)) << 8 | uint32_t(BYTE(d));
}

BYTE* gameObjects(uint32_t which, int& count, int& size) {
    uint32_t** list = *reinterpret_cast<uint32_t***>(0x4bfec0);
    count = size = 0;
    if (!list) return nullptr;
    for (; *list; ++list) {
        uint32_t* m = *list;
        if (m[0] != which) continue;
        count = int(m[2]);
        size = int(m[3]);
        return reinterpret_cast<BYTE*>(uintptr_t(m[4]));
    }
    return nullptr;
}

void fillBridge(Swe1rBridge* b) {
    int jdgeCount = 0, jdgeSize = 0, testCount = 0, testSize = 0;
    BYTE* jdge = gameObjects(tag('J', 'd', 'g', 'e'), jdgeCount, jdgeSize);
    BYTE* test = gameObjects(tag('T', 'e', 's', 't'), testCount, testSize);
    const BYTE* vp = reinterpret_cast<const BYTE*>(0xdfb040) + 0x16c; // swrViewport_array[1]

    b->racing = jdge && jdgeCount > 0 && test && testCount > 0;
    b->planet = jdge && jdgeCount > 0 ? *reinterpret_cast<int32_t*>(jdge + 0x1ac) : -1;
    b->planetTrackNumber = jdge && jdgeCount > 0 ? *reinterpret_cast<int32_t*>(jdge + 0x1c0) : -1;
    std::memcpy(b->camera, vp + 0x70, sizeof(b->camera));
    b->fovDegrees = *reinterpret_cast<const float*>(vp + 0x134);
    b->aspectRatio = *reinterpret_cast<const float*>(vp + 0x138);
    std::memcpy(b->viewport, vp + 0x20, sizeof(b->viewport));
    b->nearClip = *reinterpret_cast<const float*>(vp + 0x140);
    b->farClip = *reinterpret_cast<const float*>(vp + 0x144);
    if (!test || testCount < 0) testCount = 0;
    if (testCount > SWE1R_BRIDGE_MAX_PODS) testCount = SWE1R_BRIDGE_MAX_PODS;
    for (int i = 0; i < testCount; ++i) {
        const BYTE* t = test + size_t(i) * size_t(testSize);
        const BYTE* parts = *reinterpret_cast<BYTE* const*>(t + 0x344);
        int32_t lod = *reinterpret_cast<const int32_t*>(t + 0x1998);
        Swe1rBridgePod& pod = b->pods[i];
        // Its pod model, from whichever of its model pointers is set: the part list (none while
        // it shows its far body), the far body node, the detail selector.
        pod.podModel = -1;
        const BYTE* refs[3] = {parts, *reinterpret_cast<BYTE* const*>(t + 0x348), *reinterpret_cast<BYTE* const*>(t + 0x34c)};
        for (int r = 0; r < 3 && pod.podModel < 0; ++r) {
            for (int m = 0; refs[r] && m < g_modelCount; ++m) {
                if (refs[r] >= g_models[m].start && refs[r] < g_models[m].end) pod.podModel = g_models[m].id;
            }
        }
        // Showing its far body (a model of its own): EP1ReTraced knows it by its pod.
        if (pod.podModel >= 0) {
            const int podd = podOfFarBody(pod.podModel);
            if (podd >= 0) pod.podModel = podd;
        }
        if (lod < 0) lod = 0;
        if (lod > 0xffffff) lod = 0xffffff;
        pod.flags = (parts ? SWE1R_BRIDGE_POD_PARTS_SET : 0u) |
                    // (swrRace +0x60: its flags, 0x20 a local human)
                    ((*reinterpret_cast<const uint32_t*>(t + 0x60) & 0x20u) ? SWE1R_BRIDGE_POD_LOCAL : 0u) | uint32_t(lod) << 8;
        b->podTurnRates[i] = *reinterpret_cast<const float*>(t + 0x1ec);
        // The smoke quads' materials (swrModel_NodeFindFirstMeshMaterial, 0x42b560).
        using FirstMaterial = BYTE*(__cdecl*)(void*);
        const FirstMaterial firstMaterial = reinterpret_cast<FirstMaterial>(0x42b560);
        for (int side = 0; side < 2; ++side) {
            void* node = parts ? *reinterpret_cast<void* const*>(parts + (69 + side) * 4) : nullptr;
            BYTE* material = node ? firstMaterial(node) : nullptr;
            BYTE* shader = material ? *reinterpret_cast<BYTE**>(material + 0xc) : nullptr;
            pod.smokeUv[side][0] = material ? *reinterpret_cast<int16_t*>(material + 4) : 0;
            pod.smokeUv[side][1] = material ? *reinterpret_cast<int16_t*>(material + 6) : 0;
            if (shader) std::memcpy(pod.smokeColor[side], shader + 0x22, 4);
            else std::memset(pod.smokeColor[side], 255, 4);
        }
        std::memcpy(pod.transform, t + 0x20, sizeof(pod.transform));
        std::memcpy(pod.parts, t + 0x350, sizeof(pod.parts));
    }
    b->podCount = uint32_t(testCount);
}

// No C++ objects here: structured exception handling around reading the game's memory.
bool fillBridgeSafely(Swe1rBridge* b) {
    __try {
        fillBridge(b);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        b->racing = 0;
        b->podCount = 0;
        return false;
    }
}

// ---------------------------------------------------------------- engine hooks

BYTE* g_modelBlock = nullptr; // out_modelblock.bin, read once
DWORD g_modelBlockSize = 0;

void readModelBlock() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (char* slash = std::strrchr(path, '\\')) *slash = 0;
    std::strcat(path, "\\data\\lev01\\out_modelblock.bin");
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        logf("hooks: cannot read %s\n", path);
        return;
    }
    std::fseek(f, 0, SEEK_END);
    g_modelBlockSize = DWORD(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    g_modelBlock = static_cast<BYTE*>(std::malloc(g_modelBlockSize));
    if (g_modelBlock && std::fread(g_modelBlock, 1, g_modelBlockSize, f) != g_modelBlockSize) {
        std::free(g_modelBlock);
        g_modelBlock = nullptr;
    }
    std::fclose(f);
}

DWORD be32(const BYTE* p) { return DWORD(p[0]) << 24 | DWORD(p[1]) << 16 | DWORD(p[2]) << 8 | p[3]; }

bool modelIsTrack(int id) {
    if (!g_modelBlock || id < 0) return false;
    const DWORD count = be32(g_modelBlock);
    if (DWORD(id) >= count) return false;
    const DWORD start = be32(g_modelBlock + 4 + DWORD(id) * 8 + 4);
    return start + 4 <= g_modelBlockSize && !std::memcmp(g_modelBlock + start, "Trak", 4);
}

// A track ('Trak'), pod ('Podd'), cockpit ('MAlt') or a pod's far body: EP1ReTraced draws those.
bool modelIsWorld(int id) {
    if (podOfFarBody(id) >= 0) return true;
    if (!g_modelBlock || id < 0) return false;
    const DWORD count = be32(g_modelBlock);
    if (DWORD(id) >= count) return false;
    const DWORD start = be32(g_modelBlock + 4 + DWORD(id) * 8 + 4);
    if (start + 4 > g_modelBlockSize) return false;
    const BYTE* k = g_modelBlock + start;
    return !std::memcmp(k, "Trak", 4) || !std::memcmp(k, "Podd", 4) || !std::memcmp(k, "MAlt", 4);
}

using GetBuffer = BYTE*(__cdecl*)();
using LoadModel = void*(__cdecl*)(int);
using AddMeshGroup = void(__cdecl*)(void*);
LoadModel o_LoadModel = nullptr; // trampoline to swrModel_LoadFromId
const AddMeshGroup o_AddMeshGroup = reinterpret_cast<AddMeshGroup>(0x44ca00);
const AddMeshGroup o_AddMeshGroup2 = reinterpret_cast<AddMeshGroup>(0x44ceb0);

void* __cdecl hookLoadModel(int id) {
    const GetBuffer buffer = reinterpret_cast<GetBuffer>(0x445b40); // swrAssetBuffer_GetBuffer
    BYTE* before = buffer();
    void* header = o_LoadModel(id);
    BYTE* after = buffer();
    if (header && after > before) {
        // What was there before is gone (the buffer is reused between races).
        int j = 0;
        for (int i = 0; i < g_modelCount; ++i) {
            if (g_models[i].end <= before || g_models[i].start >= after) g_models[j++] = g_models[i];
        }
        g_modelCount = j;
        if (g_modelCount == MaxModels) {
            int drop = 0;
            while (drop < g_modelCount - 1 && g_models[drop].world) ++drop;
            std::memmove(g_models + drop, g_models + drop + 1, sizeof(g_models[0]) * size_t(g_modelCount - drop - 1));
            --g_modelCount;
        }
        // Its data: where its type tag is ('Podd', 'Part'... as in the file, or byte-swapped), a few
        // bytes into what the buffer gave it, so offsets from there are the file's.
        BYTE* start = before;
        for (BYTE* p = before; p + 4 <= after && p < before + 64; p += 4) {
            bool tag = false;
            for (const char* t : {"Trak", "Podd", "MAlt", "Modl", "Part", "Pupp", "Scen"})
                tag |= std::memcmp(p, t, 4) == 0 || (p[0] == BYTE(t[3]) && p[1] == BYTE(t[2]) && p[2] == BYTE(t[1]) && p[3] == BYTE(t[0]));
            if (tag) {
                start = p;
                break;
            }
        }
        if (start != before) logf("model %d: its data %d bytes into the buffer's\n", id, int(start - before));
        g_models[g_modelCount++] = {start, after, id, modelIsWorld(id), modelIsTrack(id)};
    }
    return header;
}

// This frame's mesh groups so far, for the bridge (Swe1rBridge::instances).
Swe1rBridgeInstance g_instances[SWE1R_BRIDGE_MAX_INSTANCES];
uint32_t g_instanceCount = 0;
// The track's own mesh groups this frame (Swe1rBridge::trackGroups).
Swe1rBridgeTrackGroup g_trackGroups[SWE1R_BRIDGE_MAX_TRACK_GROUPS];
uint32_t g_trackGroupCount = 0;
// And their materials as they are now (each once: a small hash of their addresses).
std::remove_reference_t<decltype(Swe1rBridge::materials[0])> g_materials[SWE1R_BRIDGE_MAX_MATERIALS];
uint32_t g_materialCount = 0;
const void* g_materialSeen[4096];

const LoadedModel* modelOf(const void* node); // (below)

void addMaterials(const void* group, const BYTE* start, const BYTE* end, int model) {
    __try {
        const BYTE* n = static_cast<const BYTE*>(group);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(n + 20);
        const BYTE* const* list = *reinterpret_cast<const BYTE* const* const*>(n + 24);
        if (!list || count > 64) return;
        for (uint32_t i = 0; i < count && g_materialCount < SWE1R_BRIDGE_MAX_MATERIALS; ++i) {
            const BYTE* mesh = list[i];
            if (!mesh) continue;
            const BYTE* material = *reinterpret_cast<const BYTE* const*>(mesh);
            if (!material) continue;
            // Another model's material (a destroyed pod's debris takes the pod's): said by the mesh,
            // with where the material is (Swe1rBridge::materials).
            const LoadedModel* owner = nullptr;
            if (material < start || material + 16 > end) {
                owner = modelOf(material);
                if (!owner || material + 16 > owner->end || mesh < start || mesh >= end) continue;
            }
            const void* key = owner ? static_cast<const void*>(mesh) : static_cast<const void*>(material);
            size_t h = (reinterpret_cast<uintptr_t>(key) >> 2) & 4095;
            while (g_materialSeen[h] && g_materialSeen[h] != key) h = (h + 1) & 4095;
            if (g_materialSeen[h]) continue;
            g_materialSeen[h] = key;
            auto& out = g_materials[g_materialCount++];
            out.model = model;
            out.material = owner ? uint32_t(mesh - start) | SWE1R_BRIDGE_NODE_BY_MESH : uint32_t(material - start);
            out.uv[0] = *reinterpret_cast<const int16_t*>(material + 4);
            out.uv[1] = *reinterpret_cast<const int16_t*>(material + 6);
            const BYTE* shader = *reinterpret_cast<const BYTE* const*>(material + 12);
            if (shader) std::memcpy(out.color, shader + 0x22, 4);
            else std::memset(out.color, 255, 4);
            const BYTE* texture = *reinterpret_cast<const BYTE* const*>(material + 8);
            out.texture = texture >= start && texture < end ? uint32_t(texture - start) : 0u;
            if (owner) { // (the model it is in, and where in it)
                out.uv[0] = int16_t(owner->id);
                out.uv[1] = 0;
                out.texture = uint32_t(material - owner->start);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

const LoadedModel* modelOf(const void* node) {
    for (int i = g_modelCount - 1; i >= 0; --i)
        if (node >= g_models[i].start && node < g_models[i].end) return &g_models[i];
    return nullptr;
}

// What EP1ReTraced draws itself: tracks, pods, cockpits (by kind), and the models it asks for.
bool drawnByTracer(const LoadedModel& m) {
    const uint32_t id = uint32_t(m.id);
    const bool has = id < 32 * SWE1R_BRIDGE_MODEL_MASK_WORDS && g_bridge && (g_bridge->drawnModels[id / 32] >> (id % 32)) & 1u;
    // A track, pod or cockpit: EP1ReTraced's in a race (from the race's own data); outside one (the menus'
    // 3D) only once EP1ReTraced has it in its scene: a pod just chosen is the game's until then (a moment
    // while EP1ReTraced loads it), not nobody's.
    if (m.world) return has || (g_bridge && g_bridge->racing);
    return has;
}

// Each mesh group: kept for the bridge with the transform it is added with (the top of the
// engine's matrix stack, 0xe375c0 + 48 * [0x50c6f4], world space: its first entry is the
// identity, 0x44bb40); left out when EP1ReTraced draws it.
// The first model mesh among a node's children (count at +20, the list at +24: pointers once
// loaded), nullptr when none.
const void* firstModelChild(const void* node, const LoadedModel*& m) {
    __try {
        const BYTE* n = static_cast<const BYTE*>(node);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(n + 20);
        void* const* list = *reinterpret_cast<void* const* const*>(n + 24);
        if (!list || count == 0 || count > 4096) return nullptr;
        for (uint32_t i = 0; i < count && i < 8; ++i)
            if (list[i] && (m = modelOf(list[i]))) return list[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    m = nullptr;
    return nullptr;
}

// Which model a mesh group is of, and where: its offset in the model; or for a copy the game
// made outside any model (debris, explosions), its first mesh's offset with
// SWE1R_BRIDGE_NODE_BY_MESH (a copy's meshes are the model's own). False when neither.
bool identify(const void* node, const LoadedModel*& m, uint32_t& offset) {
    if ((m = modelOf(node))) {
        offset = uint32_t(static_cast<const BYTE*>(node) - m->start);
        return true;
    }
    const void* child = firstModelChild(node, m);
    if (!child) return false;
    offset = uint32_t(static_cast<const BYTE*>(child) - m->start) | SWE1R_BRIDGE_NODE_BY_MESH;
    return true;
}

// The 3D view drawn a second time in the same frame (hookRenderView): its groups are listed already.
bool g_secondView = false;
bool g_keepWorld = false;
bool g_original = false;
bool g_together = false;       // the next 3D view is drawn twice
bool g_canDrawTogether = false; // its call is hooked

bool skipMeshGroup(const void* node) {
    const LoadedModel* m = nullptr;
    uint32_t offset = 0;
    identify(node, m, offset);
    // The track's own (not a copy the game made): where its animation has it.
    if (!g_secondView && m && m->track && !(offset & SWE1R_BRIDGE_NODE_BY_MESH) && g_trackGroupCount < SWE1R_BRIDGE_MAX_TRACK_GROUPS) {
        auto& g = g_trackGroups[g_trackGroupCount++];
        g.node = offset;
        const int index = *reinterpret_cast<const int32_t*>(0x50c6f4);
        std::memcpy(g.transform, reinterpret_cast<const float*>(0xe375c0 + 48 * index), sizeof(g.transform));
    }
    // A group EP1ReTraced could not be told about (the list full) stays the game's.
    bool listed = !m || m->track;
    if (g_secondView) {
        listed = listed || g_instanceCount < SWE1R_BRIDGE_MAX_INSTANCES; // (all of them the first time)
    } else if (m && !m->track && g_instanceCount < SWE1R_BRIDGE_MAX_INSTANCES) {
        listed = true;
        Swe1rBridgeInstance& in = g_instances[g_instanceCount++];
        in.model = m->id;
        in.node = offset;
        addMaterials(node, m->start, m->end, m->id);
        const int index = *reinterpret_cast<const int32_t*>(0x50c6f4);
        std::memcpy(in.transform, reinterpret_cast<const float*>(0xe375c0 + 48 * index), sizeof(in.transform));
    }
    if (!m || !listed || !worldReplaced() || !drawnByTracer(*m)) return false;
    // Its effects (only blended) stay the game's: the groups EP1ReTraced lists.
    if (g_bridge) { // (pods too: their smoke, a light-only effect, stays the game's)
        const uint32_t kept = g_bridge->keptCount < SWE1R_BRIDGE_MAX_KEPT ? g_bridge->keptCount : SWE1R_BRIDGE_MAX_KEPT;
        for (uint32_t i = 0; i < kept; ++i)
            if (g_bridge->kept[i].model == m->id && g_bridge->kept[i].node == offset) return false;
    }
    return true;
}

// The suns (0x42c1a0, from 0x42d49f): drawn with their flares unless their cover (0xe9a3c0, the
// game's 8 x 8 depth test round each, 50 or more hides one) says they are hidden. The game's
// track is EP1ReTraced's, so its depth buffer covers nothing: EP1ReTraced's measure instead.
using PlaceSuns = void(__cdecl*)();
const PlaceSuns o_PlaceSuns = reinterpret_cast<PlaceSuns>(0x42c1a0);

void __cdecl hookPlaceSuns() {
    Swe1rBridge* b = g_bridge;
    if (b && worldReplaced() && fresh(b->sunCoverBeat)) {
        for (int i = 0; i < 2; ++i)
            if (b->sunCover[i] >= 0) reinterpret_cast<int32_t*>(0xe9a3c0)[i] = b->sunCover[i];
    }
    o_PlaceSuns();
}

void __cdecl hookAddMeshGroup(void* node) {
    if (skipMeshGroup(node)) {
        g_meshSkipped++;
        return;
    }
    g_meshDrawn++;
    o_AddMeshGroup(node);
}

void __cdecl hookAddMeshGroup2(void* node) {
    if (skipMeshGroup(node)) {
        g_meshSkipped++;
        return;
    }
    g_meshDrawn++;
    o_AddMeshGroup2(node);
}

// The 3D view (swrViewport_Render 0x483a90, called from 0x483ed5, once per player's viewport): it queues
// its faces, sent when the queue is full and at the frame's end (rdCache_Flush 0x48dce0 the solid ones,
// rdCache_FlushAlpha 0x48dd80 the blended ones). Drawn twice when the game's own picture and EP1ReTraced's are
// both wanted: the queue sent before, between and after, so that the renderer knows whose each draw is.
using RenderView = void(__cdecl*)(int);
using FlushFaces = void(__cdecl*)();
const RenderView o_RenderView = reinterpret_cast<RenderView>(0x483a90);

void flushFaces() {
    reinterpret_cast<FlushFaces>(0x48dce0)();
    reinterpret_cast<FlushFaces>(0x48dd80)();
}

void __cdecl hookRenderView(int viewport) {
    if (!g_together || g_original || !g_renderer.beginTogether()) {
        o_RenderView(viewport);
        return;
    }
    flushFaces();
    g_renderer.drawingFor(Renderer::ForOriginal);
    g_original = true;
    o_RenderView(viewport);
    flushFaces();
    g_original = false;
    g_renderer.drawingFor(Renderer::ForTracer);
    g_secondView = true;
    o_RenderView(viewport);
    flushFaces();
    g_secondView = false;
    g_renderer.drawingFor(Renderer::ForBoth);
}

// Points the rel32 of a call (E8) or jump (E9) at `to`.
void writeBranch(BYTE* at, BYTE op, const void* to) {
    DWORD old;
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    at[0] = op;
    *reinterpret_cast<int32_t*>(at + 1) = int32_t(static_cast<const BYTE*>(to) - (at + 5));
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
}

// Called when the game asks for DirectDraw, once it has started by itself: each place changed is
// checked against what is expected first.
bool g_expectedExe = false; // installHooks found the exe it expects (else nothing of the game's is read)

bool installHooks() {
    static const BYTE loadPrologue[5] = {0x83, 0xEC, 0x14, 0x53, 0x55}; // sub esp,14h; push ebx; push ebp
    BYTE* load = reinterpret_cast<BYTE*>(0x448780);
    BYTE* call1 = reinterpret_cast<BYTE*>(0x44d86a);
    BYTE* call2 = reinterpret_cast<BYTE*>(0x44db52);
    readModelBlock();
    if (std::memcmp(load, loadPrologue, 5) || call1[0] != 0xE8 || call2[0] != 0xE8 ||
        call1 + 5 + *reinterpret_cast<int32_t*>(call1 + 1) != reinterpret_cast<BYTE*>(0x44ca00) ||
        call2 + 5 + *reinterpret_cast<int32_t*>(call2 + 1) != reinterpret_cast<BYTE*>(0x44ceb0)) {
        logf("hooks: the exe is not the expected one (the 1.1 US release: Steam's, GOG's): no engine hooks, no bridge, EP1ReTraced not "
             "started; the game runs as it is\n");
        return false;
    }
    BYTE* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, load, 5);
    writeBranch(tramp + 5, 0xE9, load + 5);
    o_LoadModel = reinterpret_cast<LoadModel>(tramp);
    writeBranch(load, 0xE9, reinterpret_cast<const void*>(hookLoadModel));
    writeBranch(call1, 0xE8, reinterpret_cast<const void*>(hookAddMeshGroup));
    writeBranch(call2, 0xE8, reinterpret_cast<const void*>(hookAddMeshGroup2));
    BYTE* suns = reinterpret_cast<BYTE*>(0x42d49f);
    if (suns[0] == 0xE8 && suns + 5 + *reinterpret_cast<int32_t*>(suns + 1) == reinterpret_cast<BYTE*>(0x42c1a0))
        writeBranch(suns, 0xE8, reinterpret_cast<const void*>(hookPlaceSuns));
    // (the flushes checked too: mov eax, their count of faces; push esi)
    BYTE* view = reinterpret_cast<BYTE*>(0x483ed5);
    static const BYTE flush[6] = {0xA1, 0xC8, 0x30, 0x69, 0x00, 0x56}, flushAlpha[6] = {0xA1, 0xD8, 0x30, 0xAF, 0x00, 0x56};
    if (view[0] == 0xE8 && view + 5 + *reinterpret_cast<int32_t*>(view + 1) == reinterpret_cast<BYTE*>(0x483a90) &&
        !std::memcmp(reinterpret_cast<BYTE*>(0x48dce0), flush, sizeof(flush)) &&
        !std::memcmp(reinterpret_cast<BYTE*>(0x48dd80), flushAlpha, sizeof(flushAlpha))) {
        writeBranch(view, 0xE8, reinterpret_cast<const void*>(hookRenderView));
        g_canDrawTogether = true;
    }
    // The videos (640x480), as large as the screen fits, their shape kept: the game's own way on a screen smaller than
    // them, else left at their size in its middle (0x4252a0: cmp esi, 640; jb: always taken).
    BYTE* video = reinterpret_cast<BYTE*>(0x4252c7);
    static const BYTE smaller[8] = {0x81, 0xFE, 0x80, 0x02, 0x00, 0x00, 0x72, 0x16};
    DWORD was;
    if (!std::memcmp(video, smaller, sizeof(smaller)) && VirtualProtect(video + 6, 1, PAGE_EXECUTE_READWRITE, &was)) {
        video[6] = 0xEB; // jmp
        VirtualProtect(video + 6, 1, was, &was);
        FlushInstructionCache(GetCurrentProcess(), video + 6, 1);
        logf("hooks: the videos as large as the screen\n");
    }
    logf("hooks: model loads, mesh groups and suns hooked%s\n", g_canDrawTogether ? ", the 3D view too" : "");
    return true;
}

} // namespace

void start() {
    static bool started = false;
    if (started) return;
    started = true;
    // (the exe checked first: the bridge reads the game's memory at fixed places)
    g_expectedExe = installHooks();
    if (g_expectedExe) openBridge();
    input::install();
}

bool gameAdapter(IDXGIAdapter1** adapter, LUID* luid) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) return false;
    IDXGIAdapter1* chosen = nullptr;
    IDXGIFactory6* factory6 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory6), (void**)&factory6))) {
        for (UINT i = 0; !chosen; ++i) {
            IDXGIAdapter1* a = nullptr;
            if (FAILED(factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1),
                                                            (void**)&a)))
                break;
            DXGI_ADAPTER_DESC1 desc{};
            a->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) a->Release();
            else chosen = a;
        }
        factory6->Release();
    }
    if (!chosen) factory->EnumAdapters1(0, &chosen); // (no IDXGIFactory6: the first)
    factory->Release();
    if (!chosen) return false;
    DXGI_ADAPTER_DESC1 desc{};
    chosen->GetDesc1(&desc);
    if (luid) *luid = desc.AdapterLuid;
    if (adapter) *adapter = chosen;
    else chosen->Release();
    return true;
}

std::string tracerArguments(HWND window) {
    char text[96];
    std::snprintf(text, sizeof(text), " --swe1r-game-pid %lu", GetCurrentProcessId());
    std::string arguments = text;
    if (window) {
        std::snprintf(text, sizeof(text), " --swe1r-window %llx", (unsigned long long)(uintptr_t)window);
        arguments += text;
    }
    LUID luid{};
    if (gameAdapter(nullptr, &luid)) {
        std::snprintf(text, sizeof(text), " --swe1r-adapter %08lx:%08lx", luid.LowPart, unsigned long(luid.HighPart));
        arguments += text;
    }
    return arguments;
}

HANDLE g_tracer = nullptr;  // EP1ReTraced's process, once started
std::string g_tracerProblem; // (set once)

std::string tracerProblem() {
    if (g_tracerProblem.empty() && g_tracer && WaitForSingleObject(g_tracer, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(g_tracer, &code);
        // Its log's last line (it says why: no ray tracing GPU, a missing file...).
        std::string last;
        if (FILE* f = _wfopen((std::wstring(modDirW()) + L"\\ep1retraced.log").c_str(), L"rb")) {
            char line[512];
            while (std::fgets(line, sizeof(line), f)) {
                std::string l = line;
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
                if (!l.empty()) last = l;
            }
            std::fclose(f);
        }
        if (last.size() > 140) last = last.substr(0, 137) + "...";
        char text[768];
        std::snprintf(text, sizeof(text), "EP1ReTraced: the path tracer stopped (exit code %lu): %s\nIts log: ep1-retraced\\ep1retraced.log",
                      code, last.empty() ? "no message" : last.c_str());
        g_tracerProblem = text;
        logf("tracer: exited (%lu)\n", code);
    }
    return g_tracerProblem;
}

void launchTracer(HWND window) {
    static bool launched = false;
    if (launched) return;
    launched = true;
    if (!g_expectedExe) return; // (not the exe expected: no EP1ReTraced, see installHooks)
    // Its path: the first line of ep1-retraced\ep1retraced.txt (a development build, UTF-8), else the one
    // installed with the game, ep1-retraced\app\EP1ReTraced.exe (none: nothing starts); its output goes to
    // ep1-retraced\ep1retraced.log. Wide characters throughout: a game folder in any language.
    const std::wstring dir = modDirW();
    std::wstring exe;
    if (FILE* f = _wfopen((dir + L"\\ep1retraced.txt").c_str(), L"rb")) {
        char line[1024] = {};
        if (!std::fgets(line, sizeof(line), f)) line[0] = 0;
        std::fclose(f);
        wchar_t wide[1024] = {};
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, wide, 1024))
            MultiByteToWideChar(CP_ACP, 0, line, -1, wide, 1024); // (not UTF-8: the code page's)
        exe = wide;
    } else {
        const std::wstring installed = dir + L"\\app\\EP1ReTraced.exe";
        if (GetFileAttributesW(installed.c_str()) == INVALID_FILE_ATTRIBUTES) {
            logf("tracer: no ep1-retraced\\ep1retraced.txt nor ep1-retraced\\app\\EP1ReTraced.exe, not started\n");
            g_tracerProblem = "EP1ReTraced: the path tracer is not installed (ep1-retraced\\app\\EP1ReTraced.exe): run the setup again";
            return;
        }
        exe = installed;
    }
    while (!exe.empty() && (exe.back() == L'\n' || exe.back() == L'\r' || exe.back() == L' ')) exe.pop_back();
    if (!exe.empty() && exe[0] == 0xFEFF) exe.erase(0, 1); // (a BOM)
    if (exe.empty()) return;
    const size_t slash = exe.find_last_of(L'\\');
    const std::wstring workDir = slash == std::wstring::npos ? std::wstring() : exe.substr(0, slash);
    const std::string arguments = std::string(" --swe1r-picture") + tracerArguments(window); // (ASCII)
    std::wstring cmd = L"\"" + exe + L"\"" + std::wstring(arguments.begin(), arguments.end());
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW((dir + L"\\ep1retraced.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    // Only its log handle goes to EP1ReTraced (not every inheritable handle of the game's).
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    SIZE_T listSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
    std::string listMemory(listSize, '\0');
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(&listMemory[0]);
    bool inherit = false;
    if (out != INVALID_HANDLE_VALUE) {
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
        inherit = InitializeProcThreadAttributeList(list, 1, 0, &listSize) &&
                  UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &out, sizeof(out), nullptr, nullptr);
        if (inherit) si.lpAttributeList = list;
    }
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, inherit, CREATE_NO_WINDOW | (inherit ? EXTENDED_STARTUPINFO_PRESENT : 0),
                       nullptr, workDir.empty() ? nullptr : workDir.c_str(), &si.StartupInfo, &pi)) {
        logf("tracer: started %ls (pid %lu)\n", cmd.c_str(), pi.dwProcessId);
        CloseHandle(pi.hThread);
        g_tracer = pi.hProcess; // (kept: said on screen if it stops)
    } else {
        const DWORD error = GetLastError();
        logf("tracer: could not start %ls (%lu)\n", cmd.c_str(), error);
        char text[256];
        std::snprintf(text, sizeof(text), "EP1ReTraced: the path tracer could not be started (error %lu): see ddraw.log", error);
        g_tracerProblem = text;
    }
    if (inherit) DeleteProcThreadAttributeList(list);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
}

void frame() {
    Swe1rBridge* b = g_bridge;
    if (!b) return;
    static int faults = 0;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&b->sequence)); // odd: writing
    if (!fillBridgeSafely(b) && faults++ < 5) logf("bridge: fault reading the game's state\n");
    const int n = g_modelCount < SWE1R_BRIDGE_LOADED_MODELS ? g_modelCount : SWE1R_BRIDGE_LOADED_MODELS;
    for (int i = 0; i < SWE1R_BRIDGE_VIEWPORTS; ++i) {
        // The viewports: the menus' 3D shows in one of them.
        const BYTE* vp = reinterpret_cast<const BYTE*>(0xdfb040) + 0x16c * i;
        Swe1rBridgeViewport& v = b->viewports[i];
        v.flags = *reinterpret_cast<const uint32_t*>(vp);
        std::memcpy(v.rect, vp + 0x20, sizeof(v.rect));
        std::memcpy(v.camera, vp + 0x70, sizeof(v.camera));
        v.fovDegrees = *reinterpret_cast<const float*>(vp + 0x134);
        v.aspectRatio = *reinterpret_cast<const float*>(vp + 0x138);
        const LoadedModel* root = modelOf(*reinterpret_cast<void* const*>(vp + 0x168));
        v.rootModel = root ? root->id : -1;
        std::memcpy(v.nodeFlags, vp + 0x15c, sizeof(v.nodeFlags));
    }
    std::memcpy(b->materials, g_materials, sizeof(g_materials[0]) * g_materialCount);
    b->materialCount = g_materialCount;
    g_materialCount = 0;
    std::memset(g_materialSeen, 0, sizeof(g_materialSeen));
    b->meshGroupsDrawn = g_meshDrawn;
    b->meshGroupsSkipped = g_meshSkipped;
    g_meshDrawn = g_meshSkipped = 0;
    for (int i = 0; i < n; ++i) b->loadedModels[i] = g_models[g_modelCount - n + i].id;
    b->loadedModelCount = uint32_t(n);
    std::memcpy(b->instances, g_instances, sizeof(Swe1rBridgeInstance) * g_instanceCount);
    b->instanceCount = g_instanceCount;
    g_instanceCount = 0;
    std::memcpy(b->trackGroups, g_trackGroups, sizeof(g_trackGroups[0]) * g_trackGroupCount);
    b->trackGroupCount = g_trackGroupCount;
    // The track's pieces the game has taken away: its triggers' targets (each trigger description:
    // +32 the node it acts on) whose visible bit is cleared (swrModel_NodeModifyFlags(node, 2, -4):
    // a rock broken, a shortcut opened).
    uint32_t removed = 0;
    __try {
        const int32_t triggers = *reinterpret_cast<const int32_t*>(0x50cb54);
        const BYTE* const* descriptions = reinterpret_cast<const BYTE* const*>(0xe25ac0);
        for (int32_t i = 0; i < triggers && i < 200 && removed < SWE1R_BRIDGE_MAX_REMOVED; ++i) {
            const BYTE* d = descriptions[i];
            const BYTE* node = d ? *reinterpret_cast<const BYTE* const*>(d + 32) : nullptr;
            const LoadedModel* m = node ? modelOf(node) : nullptr;
            if (!m || !m->track || node + 8 > m->end || (*reinterpret_cast<const uint32_t*>(node + 4) & 2u)) continue;
            const uint32_t offset = uint32_t(node - m->start);
            bool listed = false;
            for (uint32_t k = 0; k < removed; ++k) listed |= b->removedNodes[k] == offset;
            if (!listed) b->removedNodes[removed++] = offset;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    b->removedNodeCount = removed;
    g_trackGroupCount = 0;
    b->frame++;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&b->sequence)); // even: done
}

void keepAlive() {
    Swe1rBridge* b = g_bridge;
    if (!b) return;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&b->sequence));
    b->frame++;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&b->sequence));
}

bool worldReplaced() {
    // EP1ReTraced asks for it every frame (in a race, and in the menus showing 3D); an EP1ReTraced that quits
    // or crashes gives the game its world back.
    return !g_keepWorld && !g_original && g_bridge && fresh(g_bridge->replaceWorld);
}

void keepWorld(bool keep) { g_keepWorld = keep; }

bool tracerDrawsWorld() { return !g_keepWorld && g_bridge && fresh(g_bridge->replaceWorld); }

const Swe1rBridge* bridge() { return g_bridge; }

void showOriginal(bool original) { g_original = original; }

void drawTogether(bool together) { g_together = together; }

bool canDrawTogether() { return g_canDrawTogether; }

uint32_t localBoostState() {
    if (!g_expectedExe) return 0;
    int count = 0, size = 0;
    const BYTE* test = gameObjects(tag('T', 'e', 's', 't'), count, size);
    if (!test || count <= 0 || size <= 0x214) return 0;
    for (int i = 0; i < count && i < SWE1R_BRIDGE_MAX_PODS; ++i) {
        const BYTE* t = test + size_t(i) * size_t(size);
        // (swrRace: +0x60 its flags, 0x20 a local human; +0x210 its boost indicator)
        if (*reinterpret_cast<const uint32_t*>(t + 0x60) & 0x20u) return *reinterpret_cast<const uint32_t*>(t + 0x210);
    }
    return 0;
}

bool driving() {
    if (!g_expectedExe) return false;
    int count = 0, size = 0;
    const BYTE* jdge = gameObjects(tag('J', 'd', 'g', 'e'), count, size);
    // (swrObjJdge +0x8: its state in the low four bits: 0 the countdown, 1 the laps (0x20: a demo or the
    // intro), 2 the finish, 4 the camera's sweep, 5 the results, 6 the end; pauseState 0x50c5f0: 0 not paused).
    // The front end keeps one at 0 with no other bit: a race's countdown has its start lights' bits (0xf00).
    const uint32_t flag = jdge && count > 0 && size > 0x8 ? *reinterpret_cast<const uint32_t*>(jdge + 0x8) : 0xffffffffu;
    const int32_t paused = *reinterpret_cast<const int32_t*>(0x50c5f0);
    const uint32_t state = flag & 0xf;
    return flag != 0xffffffffu && ((state == 0 && (flag & 0xf00u)) || (state == 1 && !(flag & 0x20u))) && paused == 0;
}

bool typing() {
    // (0x4d87bc: its text cursor on, set by 0x411730 as a text box or the multiplayer chat gets the keys and
    // cleared as it loses them)
    return g_expectedExe && *reinterpret_cast<const int32_t*>(0x4d87bc) != 0;
}

} // namespace game
