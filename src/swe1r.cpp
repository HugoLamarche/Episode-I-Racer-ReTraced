#include "swe1r.h"
#include "swe1r_bridge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_map>

namespace swe1r {
namespace {

// Everything in the files is big-endian (the format comes from the N64 version).
struct Reader {
    const std::vector<uint8_t>& data;
    bool ok(size_t offset, size_t size) const { return offset + size <= data.size(); }
    uint8_t u8(size_t o) const { return ok(o, 1) ? data[o] : 0; }
    uint16_t u16(size_t o) const { return ok(o, 2) ? uint16_t(data[o] << 8 | data[o + 1]) : 0; }
    int16_t i16(size_t o) const { return int16_t(u16(o)); }
    uint32_t u32(size_t o) const {
        return ok(o, 4) ? uint32_t(data[o]) << 24 | uint32_t(data[o + 1]) << 16 | uint32_t(data[o + 2]) << 8 | data[o + 3]
                        : 0;
    }
    int32_t i32(size_t o) const { return int32_t(u32(o)); }
    float f32(size_t o) const {
        uint32_t bits = u32(o);
        float f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }
    bool tag(size_t o, const char* t) const { return ok(o, 4) && std::memcmp(&data[o], t, 4) == 0; }
};

bool readFile(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return false;
    out.resize(size_t(file.tellg()));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
    return bool(file);
}

// A block: u32 count, then `parts` offsets per entry and an end offset. Empty parts are 0.
struct Block {
    std::vector<uint8_t> raw;
    uint32_t parts = 2;

    uint32_t count() const { return Reader{raw}.u32(0); }
    std::vector<uint8_t> chunk(uint32_t index, uint32_t part) const {
        Reader r{raw};
        size_t o = 4 + (size_t(index) * parts + part) * 4;
        uint32_t start = r.u32(o);
        if (!start) return {};
        uint32_t end = 0;
        for (o += 4; o + 4 <= raw.size() && !(end = r.u32(o)); o += 4) {}
        if (end <= start || end > raw.size()) return {};
        return std::vector<uint8_t>(raw.begin() + start, raw.begin() + end);
    }
};

// Scene graph node types.
constexpr uint32_t NodeMeshGroup = 0x3064, NodeGroup = 0x5064, NodeSelector = 0x5065, NodeLod = 0x5066,
                   NodeTransform = 0xD064, NodeTransformPivot = 0xD065,
                   // Every track has one: the sky dome, a small dome round the model origin that
                   // the game draws round the camera (first, behind everything) like a skybox.
                   NodeSky = 0xD066;

// 3x4 affine matrix as rows A, B, C, T: p' = x*A + y*B + z*C + T.
using Affine = std::array<float, 12>;
constexpr Affine Identity = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};

// a, then b.
Affine compose(const Affine& a, const Affine& b) {
    auto vec = [&](const float* v) {
        return std::array<float, 3>{v[0] * b[0] + v[1] * b[3] + v[2] * b[6], v[0] * b[1] + v[1] * b[4] + v[2] * b[7],
                                    v[0] * b[2] + v[1] * b[5] + v[2] * b[8]};
    };
    Affine r{};
    for (int row = 0; row < 4; ++row) {
        auto v = vec(&a[row * 3]);
        for (int k = 0; k < 3; ++k) r[row * 3 + k] = v[k] + (row == 3 ? b[9 + k] : 0.0f);
    }
    return r;
}

std::array<float, 3> transformPoint(const Affine& m, float x, float y, float z) {
    return {x * m[0] + y * m[3] + z * m[6] + m[9], x * m[1] + y * m[4] + z * m[7] + m[10],
            x * m[2] + y * m[5] + z * m[8] + m[11]};
}

struct Texture {
    uint32_t index = 0, format = 0, width = 0, height = 0;
};

// One visual mesh, in model space, with the transform that places it in its group's frame
// (the model's, or an animated node's).
struct RawMesh {
    Affine transform;
    uint32_t group = 0;          // 0 = static, else 1 + its animated node (ModelParser::animated)
    uint32_t materialOffset = 0; // the material in the file (texture scrolling targets it)
    bool lightStreak = false;    // made here: the glowing shape at a light streak
    bool podExhaust = false;     // a pod's exhaust smoke (PodExhaustTexture)
    bool copyTint = false;       // its group's own material, tinted per copy every frame (EngineFireModel, RockShardModel)
    bool ownMaterial = false;    // a material of its own (per mesh), its look set every frame (PodDebrisModel)
    bool pod = false;            // part of a podracer (its pod or cockpit: MeshScene::podTextures)
    int texture = -1; // texture block index
    Texture tex;
    uint32_t mirror = 0; // its sampler's addressing: 0x10 u, 0x01 v mirrored; 0x20 u, 0x02 v clamped
    bool lit = false;
    bool translucent = false; // its render mode blends (FORCE_BL): alpha from the texture
    uint32_t meshOffset = 0;  // the mesh in the file
    uint32_t node = 0;        // its mesh group node in the file
    // A lit translucent one's opacity besides: its shader's primitive colour's alpha (+0x25),
    // squared, when set (1..254): the game lights a cockpit's chrome sheen (texture 35 over the
    // hull) at 16 from 64. (Unlit ones keep their texture's alpha: the engines' fire, 64 too, is
    // drawn whole.)
    uint32_t opacity = 255;
    // A lit untextured one's colour: its shader's primitive colour (RGB at +0x22; 0 = none).
    uint32_t color = 0;
    std::vector<MeshVertex> vertices; // positions still in model space
    // Bone animation (a character's joint): its first boneSplit vertices are the referenced mesh
    // group's (boneRef, a node of the same model), placed by that group, the rest by its own.
    uint32_t boneRef = 0, boneSplit = 0;
    // A pod's cable (readCable): its header slot less 10 (-1: none), the bend it was built with and
    // each vertex's sideways (z) shift per unit of bend.
    int cableSlot = -1;
    float cableBuiltBend = 0.0f;
    std::vector<float> cableShift;
    uint32_t boneGroup = 0; // filled in: the scene group of boneRef (the same copy)
    int sourceModel = -1;   // one of the game's other models it is from (generic groups)
    std::vector<std::array<uint32_t, 3>> triangles;
};

class ModelParser {
public:
    ModelParser(const std::vector<uint8_t>& data) : r_{data} {}

    // How a pod's parts are put together (see assemblePod); empty for other models.
    std::map<uint32_t, Affine> placed;   // node -> its transform instead of the file's
    std::set<uint32_t> hidden;           // nodes left out with what is below them
    std::map<uint32_t, int> selected;    // selector node -> the child shown
    // A pod's cables (its header slots 10-13): the game draws each one bent, a tube it builds
    // itself each frame (0x481c30) in its own copy of the mesh, never in the model's data; read
    // here as that tube, with this bend (the game's: 0.3 in a race near the camera, up to 1 in a
    // hard turn; 0.5 for a pod shown in the menus, 1.3 while the game animates it).
    std::map<uint32_t, int> cableNodes; // node -> its cable's header slot less 10
    float cableBend = 0.3f;
    // Nodes the game never draws on this track, left out with what is below them: the game
    // draws a node only when its first flags word (node + 4) has every bit of requiredFlags and
    // one of the zone bits (0xffffff00; the viewport masks set at a race's start, 0x465795).
    // 0 = no such test (pods, cockpits, other models).
    uint32_t requiredFlags = 0;
    // A child pointer of this model (its address) -> another model's node drawn there instead.
    std::map<uint32_t, std::pair<ModelParser*, uint32_t>> spliced;

    std::vector<uint32_t> header; // the header's entries (node offsets; the game's part list)
    std::vector<uint32_t> altn;   // the AltN section

    // A subtree of this model, placed by m (no animation).
    void walkFrom(uint32_t o, const Affine& m) {
        walkRoot_ = o;
        walk(o, m, -1, 0);
    }
    // Nodes where a walk stops (other than the one it starts from), each recorded in `detached`
    // with the transforms that led there: parts placed on their own (a pod's moving pieces).
    std::map<uint32_t, int> detachAt; // node -> its header slot
    struct Detached {
        int slot;
        Affine above;
    };
    std::vector<Detached> detached;
    uint32_t root() const { return root_; }
    const std::string& kind() const { return kind_; }
    // `child` is one of `node`'s children.
    bool hasChild(uint32_t node, uint32_t child) const {
        if (!node || !r_.ok(node, 28)) return false;
        const uint32_t count = std::min(r_.u32(node + 20), 4096u), list = r_.u32(node + 24);
        for (uint32_t i = 0; i < count && r_.ok(list + i * 4, 4); ++i)
            if (r_.u32(list + i * 4) == child) return true;
        return false;
    }

    // walkRoots false: only the header (to look up nodes before walking).
    bool parse(std::string& error, bool walkRoots = true) {
        const char* kinds[] = {"Trak", "Podd", "MAlt", "Modl", "Part", "Pupp", "Scen"};
        kind_ = std::string(reinterpret_cast<const char*>(r_.data.data()), std::min<size_t>(4, r_.data.size()));
        if (std::none_of(std::begin(kinds), std::end(kinds), [&](const char* k) { return kind_ == k; })) {
            error = "not a model (type '" + kind_ + "')";
            return false;
        }
        size_t o = 4;
        for (; r_.ok(o, 4) && r_.i32(o) != -1; o += 4) header.push_back(r_.u32(o));
        o += 4;
        while (r_.ok(o, 4) && !r_.tag(o, "HEnd")) {
            if (r_.tag(o, "Data")) {
                // Words, among them 'LStr' entries: a light streak (flare) at x, y, z.
                size_t end = o + 8 + size_t(r_.u32(o + 4)) * 4;
                for (o += 8; o + 4 <= end && r_.ok(o, 4);) {
                    if (r_.tag(o, "LStr") && o + 16 <= end) {
                        lightStreaks.push_back({r_.f32(o + 4), r_.f32(o + 8), r_.f32(o + 12)});
                        o += 16;
                    } else {
                        o += 4;
                    }
                }
                o = end;
            } else if (r_.tag(o, "Anim") || r_.tag(o, "AltN")) {
                bool isAltn = r_.tag(o, "AltN");
                for (o += 4; r_.ok(o, 4) && r_.u32(o); o += 4) {
                    (isAltn ? altn : anims).push_back(r_.u32(o));
                }
                o += 4;
            } else {
                error = "unknown model header section";
                return false;
            }
        }
        if (!r_.ok(o, 4)) {
            error = "truncated model header";
            return false;
        }
        root_ = uint32_t(o + 4);
        if (kind_ == "Trak") {
            // The pieces the game can take away during a race (its triggers' targets): each in a
            // group of its own (see removableAnim).
            std::set<uint32_t> seen;
            findTriggerTargets(root_, 0, seen);
        }
        if (kind_ == "Podd") {
            // (each one and every node below it: the game's other models are read from a mesh group)
            std::vector<std::pair<uint32_t, int>> todo;
            for (size_t i = 10; i <= 13 && i < header.size(); ++i)
                if (header[i] && header[i] != 0xFFFFFFFFu) todo.push_back({header[i], int(i - 10)});
            while (!todo.empty() && cableNodes.size() < 256) {
                const auto [n, slot] = todo.back();
                todo.pop_back();
                if (!r_.ok(n, 28) || !cableNodes.emplace(n, slot).second) continue;
                const uint32_t type = r_.u32(n);
                if (type == NodeMeshGroup) continue; // (its children are meshes)
                const uint32_t count = std::min(r_.u32(n + 20), 64u), list = r_.u32(n + 24);
                for (uint32_t k = 0; k < count && r_.ok(list + k * 4, 4); ++k)
                    if (const uint32_t child = r_.u32(list + k * 4)) todo.push_back({child, slot});
            }
        }
        if (!walkRoots) return true;
        // Animations: keyframes for transform nodes (rotation, position) and materials
        // (texture scrolling). See Anim below.
        for (uint32_t a : anims) {
            if (!r_.ok(a, 300)) continue;
            uint32_t type = r_.u16(a + 258), target = r_.u32(a + 292);
            if (type == AnimRotation) nodeAnims_[target].first = a;
            else if (type == AnimPosition) nodeAnims_[target].second = a;
        }
        walk(root_, Identity, -1, 0);
        // Cockpit models ('MAlt') keep their geometry in the AltN roots.
        if (kind_ != "Podd") {
            for (uint32_t a : altn) walk(a, Identity, -1, 0);
        }
        return true;
    }

    // Animation records (offsets 244..299): duration, (2 floats), flags, type, key count,
    // (5 floats), key times, key values, target.
    static constexpr uint32_t AnimRotation = 56, AnimPosition = 57, AnimScrollU = 27, AnimScrollV = 28;
    struct Animated {
        int parent;           // index in `animated`, -1 = none
        Affine rest, above;   // its own matrix; the static chain up to `parent`'s frame
        uint32_t rotation, position; // animation records, 0 = none
    };
    MeshTrack track(uint32_t a, uint32_t stride) const {
        MeshTrack t;
        t.duration = r_.f32(a + 244);
        t.stride = stride;
        uint32_t keys = std::min(r_.u32(a + 260), 100000u), times = r_.u32(a + 284), values = r_.u32(a + 288);
        for (uint32_t k = 0; k < keys; ++k) {
            t.times.push_back(times ? r_.f32(times + k * 4) : 0.0f);
            for (uint32_t c = 0; c < stride; ++c) t.values.push_back(values ? r_.f32(values + (k * stride + c) * 4) : 0.0f);
        }
        return t;
    }

    // Below `o`: the nodes the track's triggers act on that the game can take away (break, open:
    // swrModel_NodeModifyFlags(node, 2, -4)), from each mesh's behaviour (+4; its triggers at +60, a
    // list: +32 the node, +36 the kind, +40 the next).
    void findTriggerTargets(uint32_t o, int depth, std::set<uint32_t>& seen) {
        if (depth > 64 || !r_.ok(o, 28) || !seen.insert(o).second) return;
        const uint32_t type = r_.u32(o), count = std::min(r_.u32(o + 20), 4096u), list = r_.u32(o + 24);
        for (uint32_t i = 0; i < count && r_.ok(list + i * 4, 4); ++i) {
            const uint32_t child = r_.u32(list + i * 4);
            if (!child) continue;
            if (type != NodeMeshGroup) {
                findTriggerTargets(child, depth + 1, seen);
                continue;
            }
            const uint32_t behaviour = r_.ok(child, 8) ? r_.u32(child + 4) : 0;
            if (!behaviour || !r_.ok(behaviour, 64)) continue;
            uint32_t t = r_.u32(behaviour + 60);
            for (int n = 0; t && r_.ok(t, 44) && n < 256; ++n, t = r_.u32(t + 40)) {
                const uint32_t node = r_.u32(t + 32), kind = r_.u16(t + 36);
                // (broken: ice, asteroids, rocks, trees; taken away: the tent, an earthquake's; the
                // slalom flag's)
                const bool takenAway = kind == 100 || kind == 102 || kind == 103 || kind == 108 || kind == 201 ||
                                       kind == 202 || kind == 212 || kind == 213 || kind == 306;
                if (node && takenAway && r_.ok(node, 28)) removable_.insert(node);
            }
        }
    }

    // A mesh group node's meshes in its own frame (the game places it); false when the node is
    // not a mesh group.
    bool readGroup(uint32_t node) {
        if (!r_.ok(node, 28) || r_.u32(node) != NodeMeshGroup) return false;
        uint32_t count = r_.u32(node + 20), list = r_.u32(node + 24);
        meshGroup_ = node;
        const bool wasCable = inCable_;
        const int wasSlot = cableSlot_;
        const auto cable = cableNodes.find(node); // (a pod's cable: see cableNodes)
        inCable_ = cable != cableNodes.end();
        if (inCable_) cableSlot_ = cable->second;
        for (uint32_t i = 0; i < count && i < 4096; ++i) {
            uint32_t child = r_.u32(list + i * 4);
            if (child) readMesh(child, Identity, -1);
        }
        inCable_ = wasCable;
        cableSlot_ = wasSlot;
        return true;
    }

    // The mesh group node that has `mesh` among its children, 0 = none (a copy the game made of
    // it is known by its mesh).
    uint32_t groupWithMesh(uint32_t mesh) const {
        std::set<uint32_t> seen;
        std::vector<uint32_t> todo{root_};
        todo.insert(todo.end(), header.begin(), header.end());
        todo.insert(todo.end(), altn.begin(), altn.end());
        while (!todo.empty() && seen.size() < 200000) {
            const uint32_t o = todo.back();
            todo.pop_back();
            if (!o || !r_.ok(o, 28) || !seen.insert(o).second) continue;
            const uint32_t type = r_.u32(o), count = std::min(r_.u32(o + 20), 4096u), list = r_.u32(o + 24);
            if (type != NodeMeshGroup && type != NodeGroup && type != NodeSelector && type != NodeLod &&
                type != NodeTransform && type != NodeTransformPivot && type != NodeSky)
                continue;
            for (uint32_t i = 0; i < count && r_.ok(list + i * 4, 4); ++i) {
                const uint32_t child = r_.u32(list + i * 4);
                if (type == NodeMeshGroup && child == mesh) return o;
                if (type != NodeMeshGroup) todo.push_back(child);
            }
        }
        return 0;
    }

    // Each mesh group node under the root with its rest placement (the transforms above it, no
    // animation): the model as it is in the file.
    std::map<uint32_t, Affine> restPlaces() const {
        std::map<uint32_t, Affine> places;
        // From the root, then the header's entries (parts placed by the game: their own frame).
        std::vector<std::pair<uint32_t, Affine>> todo;
        for (uint32_t h : header) todo.push_back({h, Identity});
        todo.push_back({root_, Identity});
        size_t visits = 0;
        while (!todo.empty() && ++visits < 200000) {
            auto [o, m] = todo.back();
            todo.pop_back();
            if (!o || !r_.ok(o, 28)) continue;
            const uint32_t type = r_.u32(o), count = std::min(r_.u32(o + 20), 4096u), list = r_.u32(o + 24);
            if (type == NodeMeshGroup) {
                places[o] = m; // (the root's placement over a header entry's)
                continue;
            }
            if (type == NodeTransform || type == NodeTransformPivot) {
                Affine local;
                for (int i = 0; i < 12; ++i) local[i] = r_.f32(o + 28 + i * 4);
                m = compose(local, m);
            } else if (type != NodeGroup && type != NodeSelector && type != NodeLod && type != NodeSky) { // (0xD066: also a billboard)
                continue;
            }
            for (uint32_t i = 0; i < count && r_.ok(list + i * 4, 4); ++i) todo.push_back({r_.u32(list + i * 4), m});
        }
        return places;
    }

    // Every mesh group node of the model (its whole tree, from the root, the header and AltN).
    std::vector<uint32_t> meshGroups() const {
        std::vector<uint32_t> groups;
        std::set<uint32_t> seen;
        std::vector<uint32_t> todo{root_};
        todo.insert(todo.end(), header.begin(), header.end());
        todo.insert(todo.end(), altn.begin(), altn.end());
        while (!todo.empty() && seen.size() < 200000) {
            const uint32_t o = todo.back();
            todo.pop_back();
            if (!o || !r_.ok(o, 28) || !seen.insert(o).second) continue;
            const uint32_t type = r_.u32(o), count = std::min(r_.u32(o + 20), 4096u), list = r_.u32(o + 24);
            if (type == NodeMeshGroup) {
                groups.push_back(o);
                continue;
            }
            if (type != NodeGroup && type != NodeSelector && type != NodeLod && type != NodeTransform && type != NodeTransformPivot &&
                type != NodeSky)
                continue;
            for (uint32_t i = 0; i < count && r_.ok(list + i * 4, 4); ++i) todo.push_back(r_.u32(list + i * 4));
        }
        std::sort(groups.begin(), groups.end());
        return groups;
    }

    // Its texture flipbooks (animation records of type 18): a material's texture over time.
    static constexpr uint32_t AnimTexture = 18;
    struct Flipbook {
        uint32_t material;
        float duration;
        std::vector<float> times;
        std::vector<Texture> frames;
        std::vector<uint32_t> records; // each frame's texture record (offset)
    };
    std::vector<Flipbook> flipbooks() const {
        std::vector<Flipbook> out;
        for (uint32_t a : anims) {
            if (!r_.ok(a, 300) || r_.u16(a + 258) != AnimTexture) continue;
            const uint32_t keys = std::min(r_.u32(a + 260), 256u), times = r_.u32(a + 284), values = r_.u32(a + 288);
            // Its target: a record whose first word is the material.
            const uint32_t target = r_.u32(a + 292);
            Flipbook f{r_.ok(target, 4) ? r_.u32(target) : 0u, r_.f32(a + 244), {}, {}, {}};
            for (uint32_t k = 0; k < keys && values; ++k) {
                const uint32_t tex = r_.u32(values + k * 4);
                if (!r_.ok(tex, 60) || (r_.u32(tex + 56) >> 16) != 0x0A00) continue;
                f.times.push_back(times ? r_.f32(times + k * 4) : 0.0f);
                f.frames.push_back({r_.u32(tex + 56) & 0xFFFF, r_.u16(tex + 12), r_.u16(tex + 16), r_.u16(tex + 18)});
                f.records.push_back(tex);
            }
            if (!f.frames.empty() && f.material) out.push_back(std::move(f));
        }
        return out;
    }

    std::vector<uint32_t> anims;     // every animation record
    std::vector<std::array<float, 3>> lightStreaks; // the Data section's light flares (game space)
    std::vector<RawMesh> meshes;
    std::vector<RawMesh> skyMeshes; // the sky dome, kept apart from the scene
    std::vector<Animated> animated; // animated nodes, parents first
    // The fog the track's surfaces set (their collision tags: the game takes the one under the pod), each (colour,
    // end) with its collision triangles' count.
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> fogs;
    // The mesh groups (their nodes) below an animated node: that node (an index in `animated`) and
    // the static chain from it down to the group. The game adds such a group with that chain, then
    // the node's own transform (Swe1rBridge::trackGroups).
    std::map<uint32_t, std::pair<int, Affine>> groupPlaces;
    std::map<uint32_t, int> removableAnim; // a node the game can take away -> its index in `animated`

private:
    // m: the transforms so far, into the frame of the nearest animated node above (`anim`),
    // or the model's when there is none.
    void walk(uint32_t o, Affine m, int anim, int depth) {
        // Shared subtrees are walked once per reference (they can be placed more than once).
        if (!o || depth > 64 || !r_.ok(o, 28) || ++visits_ > 1000000 || hidden.count(o)) return;
        auto detach = detachAt.find(o);
        if (detach != detachAt.end() && o != walkRoot_) {
            detached.push_back({detach->second, m});
            return;
        }
        uint32_t type = r_.u32(o), count = r_.u32(o + 20), list = r_.u32(o + 24);
        // A node the game does not draw: nothing below it either, but its sky dome, which the game
        // draws apart (round the camera) and keeps under such a node.
        const bool wasHidden = hidden_;
        if (requiredFlags && !inSky_ && type != NodeSky) {
            const uint32_t flags = r_.u32(o + 4);
            if ((flags & requiredFlags) != requiredFlags || !(flags & 0xffffff00u)) hidden_ = true;
        }
        struct Restore {
            bool& flag;
            bool value;
            ~Restore() { flag = value; }
        } restore{hidden_, wasHidden}, restoreCable{inCable_, inCable_};
        struct RestoreSlot {
            int& slot;
            int value;
            ~RestoreSlot() { slot = value; }
        } restoreSlot{cableSlot_, cableSlot_};
        if (const auto cable = cableNodes.find(o); cable != cableNodes.end()) inCable_ = true, cableSlot_ = cable->second;
        if (type == NodeTransform || type == NodeTransformPivot) {
            Affine local;
            for (int i = 0; i < 12; ++i) local[i] = r_.f32(o + 28 + i * 4);
            auto place = placed.find(o);
            if (place != placed.end()) local = place->second;
            auto animation = nodeAnims_.find(o);
            const bool removable = removable_.count(o) > 0;
            if ((animation != nodeAnims_.end() || removable) && !inSky_) {
                // An animated node: what is below it moves with it, in its own frame. (Or one the
                // game can take away: in a group of its own, at rest.)
                animated.push_back({anim, local, m, animation != nodeAnims_.end() ? animation->second.first : 0u,
                                    animation != nodeAnims_.end() ? animation->second.second : 0u});
                anim = int(animated.size()) - 1;
                m = Identity;
                if (removable) removableAnim[o] = anim;
            } else {
                m = compose(local, m);
            }
        } else if (type == NodeSky) {
            // Not part of the scene (traced as geometry it would float mid-track and cast
            // shadows): its meshes go to skyMeshes.
            inSky_ = true;
            for (uint32_t i = 0; i < count && i < 4096; ++i) walk(r_.u32(list + i * 4), m, anim, depth + 1);
            inSky_ = false;
            return;
        } else if (type != NodeMeshGroup && type != NodeGroup && type != NodeSelector && type != NodeLod) {
            return;
        }
        if (type != NodeTransform && type != NodeTransformPivot && removable_.count(o) && !inSky_) {
            // One the game can take away (no matrix of its own): in a group of its own, at rest.
            animated.push_back({anim, Identity, m, 0u, 0u});
            anim = int(animated.size()) - 1;
            m = Identity;
            removableAnim[o] = anim;
        }
        auto choice = type == NodeSelector ? selected.find(o) : selected.end();
        if (type == NodeMeshGroup) {
            meshGroup_ = o;
            if (anim >= 0 && !inSky_) groupPlaces[o] = {anim, m};
        }
        for (uint32_t i = 0; i < count && i < 4096; ++i) {
            if (choice != selected.end() && int(i) != choice->second) continue;
            auto splice = spliced.find(list + i * 4);
            if (splice != spliced.end()) {
                ModelParser& other = *splice->second.first;
                size_t first = other.meshes.size();
                other.walkFrom(splice->second.second, m);
                for (size_t k = first; k < other.meshes.size(); ++k) {
                    other.meshes[k].group = uint32_t(anim + 1);
                    meshes.push_back(std::move(other.meshes[k]));
                }
                other.meshes.resize(first);
                continue;
            }
            uint32_t child = r_.u32(list + i * 4);
            if (!child) continue;
            if (type == NodeMeshGroup) {
                readMesh(child, m, anim);
            } else {
                walk(child, m, anim, depth + 1);
                if (type == NodeLod) break; // the most detailed level only
            }
        }
    }

    // A pod's cable as the game draws it (0x481c30, the templates at 0x4c7c30 / 0x4c7c78): a
    // triangular tube of 9 rings along -y (100 units: the cable's own frame, stretched from the
    // cockpit to the engine by its node), the rings eased along it and bent sideways (z) as a
    // full sine, grey along its top edge and black along the other two.
    void readCable(uint32_t o, const Affine& m, int anim) {
        RawMesh mesh;
        mesh.meshOffset = o;
        mesh.node = meshGroup_;
        mesh.transform = m;
        mesh.group = uint32_t(anim + 1);
        mesh.cableSlot = cableSlot_;
        mesh.cableBuiltBend = cableBend;
        const float crossX[3] = {0.0f, 20.0f, -20.0f}, crossZ[3] = {0.0f, -20.0f, -20.0f};
        const uint32_t colour[3] = {0xFF808080u, 0xFF000000u, 0xFF000000u};
        for (int ring = 0; ring <= 8; ++ring) {
            float u = float(ring) / 8.0f;
            if (u > 0.1f && u < 0.4f) u = (u - 0.25f) * 0.75f + 0.25f;
            else if (u > 0.6f && u < 0.99f) u = (u - 0.75f) * 0.75f + 0.75f;
            const float y = std::trunc(-100.0f * u);
            const float shift = ring >= 1 && ring <= 7 ? -100.0f * std::sin(u * 6.28318531f) : 0.0f; // (per unit of bend)
            const float bend = std::trunc(cableBend * shift);
            for (int c = 0; c < 3; ++c) {
                MeshVertex vertex{};
                vertex.position[0] = crossX[c];
                vertex.position[1] = y;
                vertex.position[2] = crossZ[c] + bend;
                vertex.color = colour[c];
                mesh.vertices.push_back(vertex);
                mesh.cableShift.push_back(shift);
            }
        }
        for (uint32_t ring = 0; ring < 8; ++ring)
            for (uint32_t c = 0; c < 3; ++c) {
                const uint32_t a = ring * 3 + c, b = ring * 3 + (c + 1) % 3;
                mesh.triangles.push_back({a, b, b + 3});
                mesh.triangles.push_back({a, b + 3, a + 3});
            }
        meshes.push_back(std::move(mesh));
    }

    void readMesh(uint32_t o, const Affine& m, int anim) {
        if (!r_.ok(o, 64) || (hidden_ && !inSky_)) return;
        if (inCable_ && !inSky_) {
            readCable(o, m, anim);
            return;
        }
        uint32_t material = r_.u32(o);
        // Its collision tags: +2 fog flags, +3 its colour (RGB), +6 where it starts, +8 where it is whole (u16).
        if (const uint32_t tags = r_.u32(o + 4); tags && r_.ok(tags, 12)) {
            const uint32_t colour = r_.u32(tags + 2) & 0xFFFFFFu, end = r_.u16(tags + 8);
            if (end > r_.u16(tags + 6)) fogs[{colour, end}] += std::max<uint32_t>(r_.u16(o + 56), 1u);
        }
        uint32_t visIndices = r_.u32(o + 48), visVertices = r_.u32(o + 52);
        uint32_t vertexCount = r_.u16(o + 58);
        if (!visIndices || !visVertices || !vertexCount) return;
        RawMesh mesh;
        mesh.meshOffset = o;
        mesh.node = meshGroup_;
        mesh.transform = m;
        mesh.group = inSky_ ? 0u : uint32_t(anim + 1);
        mesh.materialOffset = material;
        if (material) {
            // Formats with 7 in their low bits (7, 15, 23, 31, 71, 87) are lit at runtime from
            // per-vertex normals (their vertex colours are unit normals, every one).
            uint32_t format = r_.u32(material);
            mesh.lit = (format & 7) == 7;
            // Its N64-style shader: the second render mode word forces blending (FORCE_BL,
            // 0x4000) on translucent surfaces: water sheets, spray, flags, light cones.
            uint32_t shader = r_.u32(material + 12);
            if (shader) mesh.translucent = (r_.u32(shader + 28) & 0x4000) != 0;
            if (shader && mesh.translucent && mesh.lit && r_.ok(shader + 0x24, 4)) {
                const uint32_t alpha = (r_.u32(shader + 0x24) >> 16) & 0xFF; // (primitive colour: RGBA at +0x22)
                if (alpha > 0 && alpha < 255) mesh.opacity = alpha * alpha / 255;
            }
            // (Untextured lit faces are that colour: the engines' chrome tubes, light blue-grey.)
            if (shader && mesh.lit && !r_.u32(material + 8) && r_.ok(shader + 0x20, 8))
                mesh.color = 0xFF000000u | ((r_.u32(shader + 0x20) >> 8) & 0xFFu) | (r_.u32(shader + 0x20) & 0xFFu) << 8 |
                             (r_.u32(shader + 0x24) >> 24) << 16; // (R, G, B as the tint packs them)
            uint32_t tex = r_.u32(material + 8);
            if (tex && (r_.u32(tex + 56) >> 16) == 0x0A00) {
                mesh.texture = int(r_.u32(tex + 56) & 0xFFFF);
                mesh.tex = {uint32_t(mesh.texture), r_.u16(tex + 12), r_.u16(tex + 16), r_.u16(tex + 18)};
                uint32_t sampler = r_.u32(tex + 28);
                if (sampler) mesh.mirror = r_.u16(sampler + 2) & 0x33;
            }
        }
        for (uint32_t i = 0; i < vertexCount; ++i) {
            size_t v = visVertices + size_t(i) * 16;
            MeshVertex vertex{};
            vertex.position[0] = float(r_.i16(v));
            vertex.position[1] = float(r_.i16(v + 2));
            vertex.position[2] = float(r_.i16(v + 4));
            vertex.uv[0] = float(r_.i16(v + 8)) / 4096.0f;
            vertex.uv[1] = float(r_.i16(v + 10)) / 4096.0f;
            vertex.color = uint32_t(r_.u8(v + 12)) | uint32_t(r_.u8(v + 13)) << 8 | uint32_t(r_.u8(v + 14)) << 16 |
                           uint32_t(r_.u8(v + 15)) << 24;
            mesh.vertices.push_back(vertex);
        }
        // N64-style display list (F3DEX2), 8 bytes per command: 0x01 loads n vertices (a pointer
        // into the vertex buffer) into the vertex cache from slot v0 (word: n << 12 | (v0 + n) << 1),
        // 0x05 one triangle, 0x06 two (cache slots * 2), 0x03 cull test, 0xDF end. A mesh with bone
        // animation (a referenced mesh group at +40, its vertex_base_offset at +62) starts with
        // slots below that offset holding the bone next to it's vertices: its own first ones,
        // copies of them in that bone's frame.
        uint32_t cache[64];
        std::fill(std::begin(cache), std::end(cache), UINT32_MAX);
        const int16_t boneBase = r_.i16(o + 62);
        const uint32_t boneRef = r_.u32(o + 40);
        if (boneBase > 0 && boneRef && r_.ok(boneRef, 28) && r_.u32(boneRef) == NodeMeshGroup && !inSky_) {
            mesh.boneRef = boneRef;
            mesh.boneSplit = std::min<uint32_t>(uint32_t(boneBase), vertexCount);
            for (uint32_t s = 0; s < mesh.boneSplit && s < 64; ++s) cache[s] = s;
        }
        for (size_t c = visIndices; r_.ok(c, 8) && r_.u8(c) != 0xDF; c += 8) {
            uint8_t cmd = r_.u8(c);
            if (cmd == 0x01) {
                const uint32_t word = r_.u32(c), n = (word >> 12) & 0xFF, end = (word >> 1) & 0x7F;
                const uint32_t v0 = end >= n ? end - n : 0, from = (r_.u32(c + 4) - visVertices) / 16;
                for (uint32_t k = 0; k < n && v0 + k < 64; ++k) cache[v0 + k] = from + k;
            } else if (cmd == 0x05 || cmd == 0x06) {
                for (int t = 0; t < (cmd == 0x06 ? 2 : 1); ++t) {
                    size_t f = c + 1 + size_t(t) * 4;
                    const uint32_t a = r_.u8(f) / 2u, b = r_.u8(f + 1) / 2u, d = r_.u8(f + 2) / 2u;
                    if (a >= 64 || b >= 64 || d >= 64) continue;
                    std::array<uint32_t, 3> tri{cache[a], cache[b], cache[d]};
                    if (std::max({tri[0], tri[1], tri[2]}) < vertexCount) mesh.triangles.push_back(tri);
                }
            }
            if (c - visIndices > 65536 * 8) break;
        }
        if (!mesh.triangles.empty()) (inSky_ ? skyMeshes : meshes).push_back(std::move(mesh));
    }

    Reader r_;
    std::string kind_;
    uint32_t root_ = 0, walkRoot_ = 0;
    bool hidden_ = false; // walking below a node the game does not draw (see requiredFlags)
    size_t visits_ = 0;
    bool inSky_ = false;
    bool inCable_ = false;   // walking below one of a pod's cables (cableNodes)
    std::set<uint32_t> removable_; // the track's nodes the game can take away (findTriggerTargets)
    int cableSlot_ = -1;     // and its slot
    uint32_t meshGroup_ = 0; // the mesh group node being read
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> nodeAnims_; // node -> rotation, position records
};

// RGBA5551 palette entry -> RGBA8. Many palettes clear the alpha bit of entries that are
// plainly meant to show (a few percent of the texels of ordinary walls and ground); only
// black entries without alpha are holes.
uint32_t rgba5551(uint16_t c) {
    uint32_t r = ((c >> 11) & 31) * 255 / 31, g = ((c >> 6) & 31) * 255 / 31, b = ((c >> 1) & 31) * 255 / 31;
    bool opaque = (c & 1) || (r | g | b) != 0;
    return r | g << 8 | b << 16 | (opaque ? 0xFF000000u : 0u);
}

// Texture formats: 3 RGBA32, 512 CI4, 513 CI8 (RGBA5551 palette), 1024 I4, 1025 I8.
bool decodeTexture(const Block& block, const Texture& t, std::vector<uint32_t>& out) {
    std::vector<uint8_t> pixels = block.chunk(t.index, 0);
    size_t n = size_t(t.width) * t.height;
    if (n == 0 || n > 4096 * 4096) return false;
    out.assign(n, 0xFFFF00FFu); // magenta where data is missing
    auto byte = [&](size_t i) -> uint8_t { return i < pixels.size() ? pixels[i] : 0; };
    if (t.format == 3) {
        for (size_t i = 0; i < n; ++i)
            out[i] = uint32_t(byte(i * 4)) | uint32_t(byte(i * 4 + 1)) << 8 | uint32_t(byte(i * 4 + 2)) << 16 |
                     uint32_t(byte(i * 4 + 3)) << 24;
    } else if (t.format == 512 || t.format == 513) {
        std::vector<uint8_t> raw = block.chunk(t.index, 1);
        std::vector<uint32_t> palette(raw.size() / 2);
        for (size_t i = 0; i < palette.size(); ++i) palette[i] = rgba5551(uint16_t(raw[i * 2] << 8 | raw[i * 2 + 1]));
        for (size_t i = 0; i < n; ++i) {
            uint32_t index = t.format == 512 ? (i & 1 ? byte(i / 2) & 15u : byte(i / 2) >> 4) : byte(i);
            if (index < palette.size()) out[i] = palette[index];
        }
    } else if (t.format == 1024 || t.format == 1025) {
        // Intensity: on the N64 it is the alpha too (light cones fade out with it); only
        // translucent materials use it.
        for (size_t i = 0; i < n; ++i) {
            uint32_t v = t.format == 1024 ? (i & 1 ? byte(i / 2) & 15u : byte(i / 2) >> 4) * 17u : byte(i);
            out[i] = v | v << 8 | v << 16 | v << 24;
        }
    } else {
        return false;
    }
    return true;
}

float srgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

std::array<float, 4> unpackRgba8(uint32_t c) {
    return {float(c & 255u) / 255.0f, float((c >> 8) & 255u) / 255.0f, float((c >> 16) & 255u) / 255.0f,
            float(c >> 24) / 255.0f};
}

// Texture lookup like the path tracer's (repeat, mirrored repeat or clamped, bilinear in linear colour).
std::array<float, 4> sampleTexture(const MeshScene& scene, const MeshMaterial& m, float u, float v) {
    auto wrap = [](int i, int n, bool mirror, bool clamp) {
        if (clamp) return std::clamp(i, 0, n - 1);
        if (!mirror) return ((i % n) + n) % n;
        int k = ((i % (2 * n)) + 2 * n) % (2 * n);
        return k < n ? k : 2 * n - 1 - k;
    };
    auto texel = [&](int x, int y) {
        x = wrap(x, int(m.width), m.flags & MeshMirrorU, m.flags & MeshClampU);
        y = wrap(y, int(m.height), m.flags & MeshMirrorV, m.flags & MeshClampV);
        auto c = unpackRgba8(scene.texels[m.texelOffset + size_t(y) * m.width + size_t(x)]);
        return std::array<float, 4>{srgbToLinear(c[0]), srgbToLinear(c[1]), srgbToLinear(c[2]), c[3]};
    };
    float tx = u * float(m.width) - 0.5f, ty = v * float(m.height) - 0.5f;
    float bx = std::floor(tx), by = std::floor(ty), fx = tx - bx, fy = ty - by;
    auto a = texel(int(bx), int(by)), b = texel(int(bx) + 1, int(by));
    auto c = texel(int(bx), int(by) + 1), d = texel(int(bx) + 1, int(by) + 1);
    std::array<float, 4> out;
    for (int k = 0; k < 4; ++k) out[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
    return out;
}

// Bakes the sky dome (triangles [first, end) of the scene, round the origin) into the
// scene's sky table: per direction the nearest solid layer seen from the dome's centre,
// texture times vertex colour. Directions the dome does not cover (under its rim) repeat
// the lowest row it does.
void bakeSky(MeshScene& scene, uint32_t first, uint32_t end, uint32_t width, uint32_t height) {
    constexpr float Pi = 3.14159265358979f;
    std::vector<float> rgb(size_t(width) * height * 3, -1.0f);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            float phi = (float(x) + 0.5f) / float(width) * 2.0f * Pi - Pi, theta = (float(y) + 0.5f) / float(height) * Pi;
            float d[3] = {std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)};
            // As the game paints its sky: no depth test, each piece in its drawing order (the
            // triangles' order) over what is before, by its alpha.
            bool hit = false;
            float out[3] = {0, 0, 0};
            for (uint32_t t = first; t < end; ++t) {
                const MeshVertex& a = scene.vertices[scene.indices[t * 3]];
                const MeshVertex& b = scene.vertices[scene.indices[t * 3 + 1]];
                const MeshVertex& c = scene.vertices[scene.indices[t * 3 + 2]];
                float e1[3], e2[3], o[3];
                for (int k = 0; k < 3; ++k) e1[k] = b.position[k] - a.position[k], e2[k] = c.position[k] - a.position[k], o[k] = -a.position[k];
                float p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
                float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
                if (std::fabs(det) < 1e-12f) continue;
                float u = (o[0] * p[0] + o[1] * p[1] + o[2] * p[2]) / det;
                if (u < 0.0f || u > 1.0f) continue;
                float q[3] = {o[1] * e1[2] - o[2] * e1[1], o[2] * e1[0] - o[0] * e1[2], o[0] * e1[1] - o[1] * e1[0]};
                float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / det;
                if (v < 0.0f || u + v > 1.0f) continue;
                float dist = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
                if (dist <= 0.0f) continue;
                const MeshMaterial& m = scene.materials[scene.triangleMaterials[t]];
                float w0 = 1.0f - u - v;
                std::array<float, 4> tex{1, 1, 1, 1};
                if (m.flags & MeshTextured)
                    tex = sampleTexture(scene, m, a.uv[0] * w0 + b.uv[0] * u + c.uv[0] * v, a.uv[1] * w0 + b.uv[1] * u + c.uv[1] * v);
                const float alpha = (m.flags & (MeshCutout | MeshTranslucent)) ? tex[3] : 1.0f;
                if (alpha <= 0.0f) continue;
                auto ca = unpackRgba8(a.color), cb = unpackRgba8(b.color), cc = unpackRgba8(c.color);
                for (int k = 0; k < 3; ++k) out[k] = out[k] * (1.0f - alpha) + tex[k] * srgbToLinear(ca[k] * w0 + cb[k] * u + cc[k] * v) * alpha;
                hit = true;
            }
            if (hit)
                for (int k = 0; k < 3; ++k) rgb[(size_t(y) * width + x) * 3 + k] = out[k];
        }
    // Under the dome's rim: the lowest covered row of that column.
    for (uint32_t x = 0; x < width; ++x)
        for (uint32_t y = 1; y < height; ++y)
            if (rgb[(size_t(y) * width + x) * 3] < 0.0f)
                for (int k = 0; k < 3; ++k) rgb[(size_t(y) * width + x) * 3 + k] = rgb[(size_t(y - 1) * width + x) * 3 + k];
    for (float& c : rgb) c = std::max(c, 0.0f);

    // Sampling weights and the cumulative distributions (see MeshScene::skyTable).
    std::vector<float>& table = scene.skyTable;
    table.assign(4 + size_t(width) * height * 5 + height, 0.0f);
    float* texels = &table[4];
    float* columns = texels + size_t(width) * height * 4;
    float* rows = columns + size_t(width) * height;
    double total = 0.0;
    std::vector<double> rowSums(height);
    for (uint32_t y = 0; y < height; ++y) {
        float sinTheta = std::sin((float(y) + 0.5f) / float(height) * Pi);
        double sum = 0.0;
        for (uint32_t x = 0; x < width; ++x) {
            const float* c = &rgb[(size_t(y) * width + x) * 3];
            float weight = (0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]) * sinTheta + 1e-6f;
            float* t = &texels[(size_t(y) * width + x) * 4];
            t[0] = c[0], t[1] = c[1], t[2] = c[2], t[3] = weight;
            sum += weight;
            columns[size_t(y) * width + x] = float(sum);
        }
        for (uint32_t x = 0; x < width; ++x) columns[size_t(y) * width + x] /= float(sum);
        rowSums[y] = sum;
        total += sum;
    }
    double running = 0.0;
    for (uint32_t y = 0; y < height; ++y) rows[y] = float((running += rowSums[y]) / total);

    // Its brightest spot above the horizon (luminance blurred over 5x5 texels), between 5 and
    // 85 degrees up, against the average up there.
    auto luminanceAt = [&](int x, int y) {
        x = ((x % int(width)) + int(width)) % int(width);
        y = std::clamp(y, 0, int(height) - 1);
        const float* c = &rgb[(size_t(y) * width + size_t(x)) * 3];
        return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    };
    float best = -1.0f, sum = 0.0f;
    int bestX = 0, bestY = 0, counted = 0;
    for (int y = int(height * 5 / 180); y < int(height * 85 / 180); ++y)
        for (int x = 0; x < int(width); ++x) {
            float l = 0.0f;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) l += luminanceAt(x + dx, y + dy);
            sum += luminanceAt(x, y);
            ++counted;
            if (l > best) best = l, bestX = x, bestY = y;
        }
    float phi = (float(bestX) + 0.5f) / float(width) * 2.0f * Pi - Pi, theta = (float(bestY) + 0.5f) / float(height) * Pi;
    scene.skyBrightest[0] = std::sin(theta) * std::cos(phi);
    scene.skyBrightest[1] = std::cos(theta);
    scene.skyBrightest[2] = std::sin(theta) * std::sin(phi);
    scene.skyBrightestContrast = sum > 0.0f ? (best / 25.0f) / (sum / float(counted)) : 0.0f;
    table[0] = float(width);
    table[1] = float(height);
    table[2] = float(total);
    scene.skyWidth = width;
    scene.skyHeight = height;
}

} // namespace

std::map<uint32_t, std::array<float, 12>> meshGroupRestPlaces(const std::string& dataDir, int model) {
    Block models;
    if (model < 0 || !readFile(dataDir + "/out_modelblock.bin", models.raw) || uint32_t(model) >= models.count()) return {};
    std::vector<uint8_t> data = models.chunk(uint32_t(model), 1);
    ModelParser parser(data);
    std::string ignored;
    if (!parser.parse(ignored, false)) return {};
    std::map<uint32_t, std::array<float, 12>> places;
    for (const auto& [node, m] : parser.restPlaces()) std::copy(m.begin(), m.end(), places[node].begin());
    return places;
}

std::vector<uint32_t> meshGroupNodes(const std::string& dataDir, int model) {
    Block models;
    if (model < 0 || !readFile(dataDir + "/out_modelblock.bin", models.raw) || uint32_t(model) >= models.count()) return {};
    std::vector<uint8_t> data = models.chunk(uint32_t(model), 1);
    ModelParser parser(data);
    std::string ignored;
    if (!parser.parse(ignored, false)) return {};
    return parser.meshGroups();
}

std::map<int, std::set<int>> modelTextures(const std::string& dataDir, const std::vector<int>& models) {
    std::map<int, std::set<int>> textures;
    Block block;
    if (!readFile(dataDir + "/out_modelblock.bin", block.raw)) return textures;
    for (int model : models) {
        if (model < 0 || uint32_t(model) >= block.count() || textures.count(model)) continue;
        std::vector<uint8_t> data = block.chunk(uint32_t(model), 1);
        ModelParser parser(data);
        std::string ignored;
        std::set<int>& used = textures[model];
        if (!parser.parse(ignored)) continue;
        // (its sky dome and its scrolling textures' frames too)
        for (const std::vector<RawMesh>* list : {&parser.meshes, &parser.skyMeshes})
            for (const RawMesh& mesh : *list)
                if (mesh.texture >= 0) used.insert(mesh.texture);
        for (const ModelParser::Flipbook& f : parser.flipbooks())
            for (const Texture& frame : f.frames) used.insert(int(frame.index));
    }
    return textures;
}

std::string defaultDataDir() {
    return "C:/Program Files (x86)/Steam/steamapps/common/Star Wars Episode I Racer/data/lev01";
}

// out_spriteblock.bin: u32 count, one offset per sprite. A sprite: u16 width, height, format, 0,
// u32 palette offset, u16 page count, u16 32, u32 ?, then per page u16 width, height, u32 pixel
// offset. Pages tile left to right, then top to bottom; their rows are stored bottom up and padded
// (CI4/I4 to 16, CI8/I8 to 8 pixels). Formats: 0x0003 RGBA32, 0x0200 CI4, 0x0201 CI8 (RGBA5551
// palette), 0x0400 I4, 0x0401 I8.
bool loadSprite(const std::string& dataDir, int index, uint32_t& width, uint32_t& height, std::vector<uint32_t>& rgba) {
    std::vector<uint8_t> raw;
    if (!readFile(dataDir + "/out_spriteblock.bin", raw)) return false;
    Reader r{raw};
    if (index < 0 || uint32_t(index) >= r.u32(0)) return false;
    uint32_t a = r.u32(4 + uint32_t(index) * 4);
    if (!r.ok(a, 20)) return false;
    width = r.u16(a);
    height = r.u16(a + 2);
    uint32_t format = r.u16(a + 4), paletteOffset = r.u32(a + 8), pages = r.u16(a + 12);
    if (width == 0 || height == 0 || width > 4096 || height > 4096) return false;
    std::vector<uint32_t> palette;
    if (format == 0x0200 || format == 0x0201) {
        for (uint32_t i = 0; i < (format == 0x0200 ? 16u : 256u); ++i) palette.push_back(rgba5551(r.u16(a + paletteOffset + i * 2)));
    }
    rgba.assign(size_t(width) * height, 0);
    uint32_t x = 0, y = 0;
    for (uint32_t p = 0; p < pages; ++p) {
        uint32_t pw = r.u16(a + 20 + p * 8), ph = r.u16(a + 22 + p * 8), po = a + r.u32(a + 24 + p * 8);
        uint32_t pad = format == 0x0200 || format == 0x0400 ? 16 : format == 0x0201 || format == 0x0401 ? 8 : 1;
        uint32_t stride = (pw + pad - 1) / pad * pad;
        for (uint32_t py = 0; py < ph; ++py)
            for (uint32_t px = 0; px < stride; ++px) {
                uint32_t i = py * stride + px, c = 0xFFFF00FFu;
                if (format == 0x0003) {
                    c = uint32_t(r.u8(po + i * 4)) | uint32_t(r.u8(po + i * 4 + 1)) << 8 | uint32_t(r.u8(po + i * 4 + 2)) << 16 |
                        uint32_t(r.u8(po + i * 4 + 3)) << 24;
                } else if (format == 0x0200 || format == 0x0400) {
                    uint32_t v = i % 2 == 0 ? r.u8(po + i / 2) >> 4 : r.u8(po + i / 2) & 15u;
                    c = format == 0x0200 ? (v < palette.size() ? palette[v] : 0u) : (v * 17u) * 0x01010101u;
                } else if (format == 0x0201 || format == 0x0401) {
                    uint32_t v = r.u8(po + i);
                    c = format == 0x0201 ? (v < palette.size() ? palette[v] : 0u) : v * 0x01010101u;
                }
                uint32_t ax = x + px, ay = y + (ph - 1 - py);
                if (ax < width && ay < height) rgba[size_t(ay) * width + ax] = c;
            }
        x += stride;
        if (x >= width) {
            x = 0;
            y += ph;
        }
    }
    return true;
}

int spriteCount(const std::string& dataDir) {
    std::vector<uint8_t> raw;
    if (!readFile(dataDir + "/out_spriteblock.bin", raw)) return 0;
    return int(Reader{raw}.u32(0));
}

bool spriteColor(const std::string& dataDir, int index, float rgb[3]) {
    uint32_t w, h;
    std::vector<uint32_t> px;
    if (!loadSprite(dataDir, index, w, h, px)) return false;
    double sum[3] = {}, weight = 0.0;
    for (uint32_t c : px) {
        double a = double(c >> 24) / 255.0;
        for (int k = 0; k < 3; ++k) sum[k] += double((c >> (8 * k)) & 255u) / 255.0 * a;
        weight += a;
    }
    if (weight <= 0.0) return false;
    double peak = std::max({sum[0], sum[1], sum[2]});
    if (peak <= 0.0) return false;
    for (int k = 0; k < 3; ++k) rgb[k] = float(sum[k] / peak);
    return true;
}

namespace {

// The user's SWEP1RCR.EXE next to the data (dataDir is its data/lev01). Its .data section is
// not encrypted on disk: the game's tables are read from there (little-endian).
struct Exe {
    std::vector<uint8_t> bytes;
    bool load(const std::string& dataDir) { return readFile(dataDir + "/../../SWEP1RCR.EXE", bytes) && bytes.size() >= 0x400; }
    uint32_t u16(size_t o) const { return o + 2 <= bytes.size() ? uint32_t(bytes[o] | bytes[o + 1] << 8) : 0u; }
    uint32_t u32(size_t o) const { return o + 4 <= bytes.size() ? uint32_t(u16(o) | u16(o + 2) << 16) : 0u; }
    float f32(size_t o) const {
        uint32_t bits = u32(o);
        float f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }
    // Virtual address -> file offset through the PE section table (0 = not in the file).
    size_t offset(uint32_t va) const {
        uint32_t pe = u32(0x3c), sections = u16(pe + 6), optionalSize = u16(pe + 20), imageBase = u32(pe + 24 + 28);
        uint32_t rva = va - imageBase;
        for (uint32_t i = 0; i < sections; ++i) {
            size_t s = pe + 24 + optionalSize + size_t(i) * 40;
            uint32_t sectionVa = u32(s + 12), rawSize = u32(s + 16), raw = u32(s + 20);
            if (rva >= sectionVa && rva < sectionVa + rawSize) return raw + (rva - sectionVa);
        }
        return 0;
    }
    std::string string(uint32_t va) const {
        std::string s;
        for (size_t o = offset(va); o && o < bytes.size() && bytes[o] && s.size() < 256; ++o) s += char(bytes[o]);
        return s;
    }
};

} // namespace

std::vector<TrackInfo> readTrackTable(const std::string& dataDir) {
    std::vector<TrackInfo> tracks;
    Exe exe;
    if (!exe.load(dataDir)) return tracks;
    size_t table = exe.offset(0x4bfee8);
    if (!table || table + 25 * 12 > exe.bytes.size()) return tracks;
    for (int i = 0; i < 25; ++i) {
        size_t o = table + size_t(i) * 12;
        TrackInfo t;
        t.model = int32_t(exe.u32(o));
        t.spline = int32_t(exe.u32(o + 4));
        t.planetTrackNumber = exe.bytes[o + 8];
        t.planet = exe.bytes[o + 9];
        tracks.push_back(t);
    }
    return tracks;
}

std::vector<RacerInfo> readRacers(const std::string& dataDir) {
    std::vector<RacerInfo> racers;
    Exe exe;
    if (!exe.load(dataDir)) return racers;
    size_t data = exe.offset(0x4c2700), visual = exe.offset(0x4c7088);
    if (!data || !visual || data + 23 * 0x34 > exe.bytes.size() || visual + 23 * 0x6c > exe.bytes.size()) return racers;
    for (int i = 0; i < 23; ++i) {
        size_t o = data + size_t(i) * 0x34;
        RacerInfo r;
        r.id = int32_t(exe.u32(o));
        r.podModel = int32_t(exe.u32(o + 4));
        r.cockpitModel = int32_t(exe.u32(o + 8));
        r.farModel = int32_t(exe.u32(o + 12));
        // First and last name: text ids with the English text after "~~".
        for (uint32_t field : {0x14u, 0x18u}) {
            std::string s = exe.string(exe.u32(o + field));
            size_t tilde = s.rfind("~~");
            if (tilde != std::string::npos) s = s.substr(tilde + 2);
            if (!s.empty()) r.name += (r.name.empty() ? "" : " ") + s;
        }
        if (r.name.empty()) r.name = "Racer " + std::to_string(i);
        for (int k = 0; k < 27; ++k) r.layout[k] = exe.f32(visual + size_t(i) * 0x6c + size_t(k) * 4);
        racers.push_back(r);
    }
    return racers;
}

namespace {

// A podracer put together the way the game shows it in the hangar (0x4337e0 in the exe; the
// race moves the same parts about the same rest pose). Its pod model's parts are nodes the
// header lists, at identity in the file: [0] the selector of detail (child 0 the parts, 1 a
// one-piece far version), [1]/[2] the engines, [3]/[4] second engines, [5] the cockpit,
// [10..13] the cables, [62..64] blob shadows, [67..70] the energy binder, [71] another copy.
// The cockpit model's AltN roots go where the pod's AltN entries point (0x448c70). Meshes in
// pod space: game units, +y forward, +z up.
// heat: per engine, the hot air behind it (pod space): its back end, a point further back, a radius.
bool assemblePod(const Block& models, const RacerInfo& racer, std::vector<RawMesh>& out, std::string& error,
                 std::vector<std::array<float, 7>>* heat = nullptr) {
    if (racer.podModel < 0 || uint32_t(racer.podModel) >= models.count()) {
        error = "no pod model for " + racer.name;
        return false;
    }
    std::vector<uint8_t> podData = models.chunk(uint32_t(racer.podModel), 1), cockpitData;
    ModelParser pod(podData);
    if (!pod.parse(error, false)) return false;
    std::unique_ptr<ModelParser> cockpit;
    if (racer.cockpitModel >= 0 && uint32_t(racer.cockpitModel) < models.count()) {
        cockpitData = models.chunk(uint32_t(racer.cockpitModel), 1);
        cockpit = std::make_unique<ModelParser>(cockpitData);
        std::string ignored;
        if (!cockpit->parse(ignored, false)) cockpit.reset();
    }
    if (cockpit) {
        for (size_t i = 0; i < pod.altn.size() && i < cockpit->altn.size(); ++i) pod.spliced[pod.altn[i]] = {cockpit.get(), cockpit->altn[i]};
    }
    auto slot = [&](size_t i) -> uint32_t { return i < pod.header.size() && pod.header[i] != 0xFFFFFFFFu ? pod.header[i] : 0u; };
    using Vec = std::array<float, 3>;
    auto at = [](const Vec& p) {
        Affine a = Identity;
        a[9] = p[0], a[10] = p[1], a[11] = p[2];
        return a;
    };
    auto add = [](const Vec& a, const Vec& b) { return Vec{a[0] + b[0], a[1] + b[1], a[2] + b[2]}; };
    const float* v = racer.layout;
    Vec cockpitAt{v[0], v[1], v[2]}, engineR{v[3], v[4], v[5]}, engineL{-v[3], v[4], v[5]};
    if (v[1] == 0.0f) engineR = engineL = cockpitAt; // one-piece pods (Neva Kee): the engines are the cockpit's (0x4341ad)
    // Second engines behind the first, by a constant offset (0x4c7a40: 1.5, 0, 3).
    Vec rearR = add(engineR, {1.5f, 0.0f, 3.0f}), rearL = add(engineL, {-1.5f, 0.0f, 3.0f});
    if (slot(0)) pod.selected[slot(0)] = 0;
    const std::pair<size_t, Vec> parts[] = {{1, engineR}, {2, engineL}, {3, rearR}, {4, rearL}, {5, cockpitAt}};
    for (const auto& [i, p] : parts)
        if (slot(i)) pod.placed[slot(i)] = at(p);
    if (heat) {
        // Each engine alone: its box; the air behind its back end (-y), about as long as it.
        for (size_t i = 1; i <= 4; ++i) {
            if (!slot(i)) continue;
            ModelParser engine(podData);
            std::string ignored;
            if (!engine.parse(ignored, false)) continue;
            engine.walkFrom(slot(i), at(parts[i - 1].second));
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (const RawMesh& m : engine.meshes)
                for (const MeshVertex& v : m.vertices) {
                    const auto p = transformPoint(m.transform, v.position[0], v.position[1], v.position[2]);
                    for (int c = 0; c < 3; ++c) lo[c] = std::min(lo[c], p[size_t(c)]), hi[c] = std::max(hi[c], p[size_t(c)]);
                }
            if (lo[0] > hi[0]) continue;
            const float cx = 0.5f * (lo[0] + hi[0]), cz = 0.5f * (lo[2] + hi[2]), length = hi[1] - lo[1];
            // (just behind the nozzle: half the engine's length, a third of its width round)
            heat->push_back({cx, lo[1], cz, cx, lo[1] - 0.5f * length, cz, 0.35f * std::max(hi[0] - lo[0], hi[2] - lo[2])});
        }
    }
    // Cables: a 100-unit-long mesh along -y stretched from a point on the cockpit to one on
    // the engine (the left ones mirrored), 0.004 thick (0x434375).
    const struct { size_t slot; Vec engine; float side; } cables[] = {{10, engineR, 1}, {11, engineL, -1}, {12, rearR, 1}, {13, rearL, -1}};
    for (const auto& c : cables) {
        if (!slot(c.slot)) continue;
        Vec a = add(cockpitAt, {c.side * v[9], v[10], v[11]}), b = add(c.engine, {c.side * v[12], v[13], v[14]});
        Vec d{a[0] - b[0], a[1] - b[1], a[2] - b[2]};
        float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (length < 1e-4f) {
            pod.hidden.insert(slot(c.slot)); // no cables (Neva Kee's ends meet)
            continue;
        }
        Vec y{d[0] / length, d[1] / length, d[2] / length};
        auto cross = [](const Vec& p, const Vec& q) { return Vec{p[1] * q[2] - p[2] * q[1], p[2] * q[0] - p[0] * q[2], p[0] * q[1] - p[1] * q[0]}; };
        Vec x = cross(y, {0.0f, 0.0f, 1.0f});
        Vec z = cross(x, y);
        const float thick = 0.004f, along = length * 0.01f;
        pod.placed[slot(c.slot)] = {x[0] * thick, x[1] * thick, x[2] * thick, y[0] * along, y[1] * along, y[2] * along,
                                    z[0] * thick, z[1] * thick, z[2] * thick, a[0], a[1], a[2]};
    }
    // Not drawn: the blob shadows (the path tracer has real ones), the energy binder (lit
    // and placed by the race), the empty and duplicate nodes.
    for (size_t i = 62; i <= 73; ++i)
        if (slot(i)) pod.hidden.insert(slot(i));
    pod.walkFrom(slot(0) ? slot(0) : pod.root(), Identity);
    if (pod.meshes.empty()) {
        error = "the pod of " + racer.name + " has no visible triangles";
        return false;
    }
    for (RawMesh& mesh : pod.meshes) {
        mesh.materialOffset = 0; // another file's: never one of the track's scrolling materials
        out.push_back(std::move(mesh));
    }
    return true;
}

// The parts the game moves about in a race (header slots, see assemblePod): engines, second
// engines, cockpit, cables, the engine fire glows (69, 70: a billboard quad each, inside the
// exhaust nodes 67, 68) and the far one-piece body; each in its own frame.
constexpr int LivePodSlots[] = {1, 2, 3, 4, 5, 10, 11, 12, 13, 69, 70, 74};

// A part of a pod as the game moves it: its meshes in its own frame; for a part inside another
// (parentSlot >= 0) the fixed transforms from the parent's frame to its own.
struct PodPart {
    int slot = 0, parentSlot = -1;
    Affine above = Identity;
    std::vector<RawMesh> meshes;
};

// Parents before their children. Any header slot inside a part (a transform node the race code
// may move: an engine's spinning ring, its flame stretching with the throttle) is a part of its own.
bool podPartMeshes(const Block& models, const RacerInfo& racer, std::vector<PodPart>& parts, std::string& error) {
    if (racer.podModel < 0 || uint32_t(racer.podModel) >= models.count()) {
        error = "no pod model for " + racer.name;
        return false;
    }
    std::vector<uint8_t> podData = models.chunk(uint32_t(racer.podModel), 1), cockpitData;
    ModelParser pod(podData);
    if (!pod.parse(error, false)) return false;
    std::unique_ptr<ModelParser> cockpit;
    if (racer.cockpitModel >= 0 && uint32_t(racer.cockpitModel) < models.count()) {
        cockpitData = models.chunk(uint32_t(racer.cockpitModel), 1);
        cockpit = std::make_unique<ModelParser>(cockpitData);
        std::string ignored;
        if (!cockpit->parse(ignored, false)) cockpit.reset();
    }
    if (cockpit) {
        for (size_t i = 0; i < pod.altn.size() && i < cockpit->altn.size(); ++i) pod.spliced[pod.altn[i]] = {cockpit.get(), cockpit->altn[i]};
    }
    for (size_t i = 62; i <= 73; ++i)
        if (i != 69 && i != 70 && i < pod.header.size() && pod.header[i]) pod.hidden.insert(pod.header[i]);
    Reader r{podData};
    for (size_t i = 1; i < pod.header.size(); ++i) {
        uint32_t node = pod.header[i];
        uint32_t type = node && r.ok(node, 4) ? r.u32(node) : 0;
        if ((type == NodeTransform || type == NodeTransformPivot) && !pod.hidden.count(node)) pod.detachAt.emplace(node, int(i));
    }
    std::set<int> done;
    std::vector<PodPart> queue;
    for (int s : LivePodSlots) {
        PodPart part;
        part.slot = s;
        queue.push_back(part);
        done.insert(s);
    }
    for (size_t q = 0; q < queue.size(); ++q) {
        const int s = queue[q].slot;
        if (size_t(s) >= pod.header.size() || !pod.header[size_t(s)]) continue;
        pod.detached.clear();
        size_t first = pod.meshes.size();
        pod.walkFrom(pod.header[size_t(s)], Identity);
        for (size_t k = first; k < pod.meshes.size(); ++k) {
            pod.meshes[k].materialOffset = 0;
            pod.meshes[k].podExhaust = s == 69 || s == 70;
            queue[q].meshes.push_back(std::move(pod.meshes[k]));
        }
        pod.meshes.resize(first);
        for (const ModelParser::Detached& d : pod.detached) {
            if (!done.insert(d.slot).second) continue; // placed already (from elsewhere)
            PodPart child;
            child.slot = d.slot;
            child.parentSlot = s;
            child.above = d.above;
            queue.push_back(std::move(child));
        }
    }
    for (PodPart& part : queue)
        if (!part.meshes.empty() || part.parentSlot < 0) parts.push_back(std::move(part));
    return true;
}

// The first point of a track's spline (out_splineblock.bin: per spline a 16-byte header, then
// 84-byte points, position at +16 and up at +28) and the direction to the next one.
bool splineStart(const std::string& dataDir, int spline, std::array<float, 3>& position, std::array<float, 3>& forward,
                 std::array<float, 3>& up) {
    Block splines;
    splines.parts = 1;
    if (spline < 0 || !readFile(dataDir + "/out_splineblock.bin", splines.raw) || uint32_t(spline) >= splines.count()) return false;
    std::vector<uint8_t> data = splines.chunk(uint32_t(spline), 0);
    Reader r{data};
    if (!r.ok(16 + 2 * 84, 0)) return false;
    std::array<float, 3> next;
    for (int k = 0; k < 3; ++k) {
        position[size_t(k)] = r.f32(16 + 16 + size_t(k) * 4);
        up[size_t(k)] = r.f32(16 + 28 + size_t(k) * 4);
        next[size_t(k)] = r.f32(16 + 84 + 16 + size_t(k) * 4);
    }
    float len = 0.0f;
    for (int k = 0; k < 3; ++k) len += (forward[size_t(k)] = next[size_t(k)] - position[size_t(k)]) * forward[size_t(k)];
    len = std::sqrt(len);
    if (len < 1e-4f) return false;
    for (float& f : forward) f /= len;
    return true;
}

// Points along a track's spline, the lap's way (each point names the next: from the first, round to it again),
// at the given shares of its length: where, which way along it, which way is up.
struct SplinePoint {
    std::array<float, 3> position, forward, up;
    std::array<float, 3> behind; // the point `back` units before it along the lap (on the race line: never in the ground)
    std::array<float, 3> behindUp;
};
std::vector<SplinePoint> splineAlong(const std::string& dataDir, int spline, const std::vector<float>& shares, float back = 0.0f) {
    std::vector<SplinePoint> out;
    Block splines;
    splines.parts = 1;
    if (spline < 0 || !readFile(dataDir + "/out_splineblock.bin", splines.raw) || uint32_t(spline) >= splines.count()) return out;
    std::vector<uint8_t> data = splines.chunk(uint32_t(spline), 0);
    Reader r{data};
    if (!r.ok(16, 0)) return out;
    const uint32_t count = r.u32(4);
    if (count < 2 || !r.ok(16 + size_t(count) * 84, 0)) return out;
    // A point: i16 next count, previous count, next, ... ; its position at +16, up at +28.
    std::vector<uint32_t> chain;
    std::vector<bool> seen(count, false);
    for (uint32_t p = 0; p < count && !seen[p];) {
        seen[p] = true;
        chain.push_back(p);
        const int next = int16_t(r.u16(16 + size_t(p) * 84 + 4));
        if (next < 0 || uint32_t(next) >= count || r.u16(16 + size_t(p) * 84) == 0) break;
        p = uint32_t(next);
    }
    if (chain.size() < 2) return out;
    auto at = [&](uint32_t p, size_t field) {
        std::array<float, 3> v{};
        for (int k = 0; k < 3; ++k) v[size_t(k)] = r.f32(16 + size_t(p) * 84 + field + size_t(k) * 4);
        return v;
    };
    // Each segment a cubic curve: the point, its outgoing handle (+52), the next point's incoming handle (+40), the
    // next point. (Straight lines between the points, hundreds of units apart, went under the ground where it bulges.)
    auto curve = [&](size_t i, float t) {
        const auto p0 = at(chain[i], 16), h0 = at(chain[i], 52);
        const auto h1 = at(chain[(i + 1) % chain.size()], 40), p1 = at(chain[(i + 1) % chain.size()], 16);
        const float u = 1.0f - t;
        std::array<float, 3> v{};
        for (int k = 0; k < 3; ++k)
            v[size_t(k)] = u * u * u * p0[size_t(k)] + 3.0f * u * u * t * h0[size_t(k)] + 3.0f * u * t * t * h1[size_t(k)] +
                           t * t * t * p1[size_t(k)];
        return v;
    };
    // The lap's length, each segment in a few steps along its curve (back to the first point).
    constexpr int Steps = 16;
    std::vector<float> lengths;
    float total = 0.0f;
    for (size_t i = 0; i < chain.size(); ++i) {
        float l = 0.0f;
        auto last = curve(i, 0.0f);
        for (int k = 1; k <= Steps; ++k) {
            const auto next = curve(i, float(k) / Steps);
            l += std::sqrt((next[0] - last[0]) * (next[0] - last[0]) + (next[1] - last[1]) * (next[1] - last[1]) +
                           (next[2] - last[2]) * (next[2] - last[2]));
            last = next;
        }
        lengths.push_back(l);
        total += l;
    }
    if (total <= 0.0f) return out;
    // Where along the lap a distance is: on the curve (its parameter taken as the share of the segment's length).
    auto locate = [&](float distance, size_t& i, float& t) {
        float want = std::fmod(std::fmod(distance, total) + total, total);
        i = 0;
        while (i + 1 < lengths.size() && want > lengths[i]) want -= lengths[i++];
        t = lengths[i] > 0.0f ? std::clamp(want / lengths[i], 0.0f, 1.0f) : 0.0f;
    };
    for (float share : shares) {
        const float distance = std::fmod(std::max(share, 0.0f), 1.0f) * total;
        size_t i = 0, j = 0;
        float t = 0.0f, u = 0.0f;
        locate(distance, i, t);
        locate(distance - back, j, u);
        SplinePoint s;
        s.position = curve(i, t);
        const auto ahead = curve(i, std::min(t + 0.02f, 1.0f)), before = curve(i, std::max(t - 0.02f, 0.0f));
        float len = 0.0f;
        for (int k = 0; k < 3; ++k) {
            s.forward[size_t(k)] = ahead[size_t(k)] - before[size_t(k)];
            len += s.forward[size_t(k)] * s.forward[size_t(k)];
        }
        len = std::sqrt(len);
        if (len < 1e-4f) continue;
        for (float& f : s.forward) f /= len;
        s.up = at(chain[i], 28);
        s.behind = curve(j, u);
        s.behindUp = at(chain[j], 28);
        out.push_back(s);
    }
    return out;
}

} // namespace

std::vector<GameSun> gameSuns(int planet, int planetTrackNumber) {
    std::vector<GameSun> suns;
    if (planet == 5 || planet == 7) return suns; // Mon Gazza, Malastare: no sun (0x464036)
    GameSun main{{0.0f, 512.0f, 230.0f}, 1.2f, {255, 255, 255, 255}, 63}; // the default (0x464372)
    switch (planet) {
    case 0: main = {{-220.0f, 512.0f, 260.0f}, 1.2f, {255, 253, 225, 255}, 63}; break;     // Tatooine (0x464210)
    case 1: main = {{278.13f, -121.01f, 213.05f}, 0.3f, {205, 240, 255, 255}, 63}; break;   // Ando Prime
    case 2: main = {{0.0f, 512.0f, 230.0f}, 1.2f, {255, 244, 190, 255}, 63}; break;        // Aquilaris
    case 3: main = {{278.13f, -121.01f, 213.05f}, 1.44f, {255, 218, 204, 255}, 63}; break; // Ord Ibanna
    case 4: // Baroo; Inferno (its fourth track) a dim, low one
        main = planetTrackNumber == 3 ? GameSun{{-144.9f, 84.0f, 35.0f}, 0.48f, {128, 115, 90, 100}, 63}
                                      : GameSun{{-144.9f, 84.0f, 35.0f}, 1.44f, {255, 230, 180, 255}, 63};
        break;
    case 6: main = {{-145.08f, 69.15f, 126.97f}, 0.24f, {240, 240, 255, 255}, 63}; break; // Oovo IV
    default: break;
    }
    suns.push_back(main);
    if (planet == 0) suns.push_back({{-360.0f, 512.0f, 200.0f}, 0.9f, {255, 220, 190, 255}, 64}); // Tatooine's second sun
    return suns;
}

const TrackInfo* findTrack(const std::vector<TrackInfo>& tracks, int model) {
    for (const TrackInfo& t : tracks)
        if (t.model == model) return &t;
    return nullptr;
}

const char* trackName(int model) {
    static const std::map<int, const char*> names = {
        {1, "The Boonta Classic"},     {115, "Boonta Training Course"}, {128, "Ando Prime Centrum"},
        {129, "Inferno"},              {130, "Beedo's Wild Ride"},      {131, "Howler Gorge"},
        {132, "Andobi Mountain Run"},  {133, "Aquilaris Classic"},      {134, "Sunken City"},
        {135, "Bumpy's Breakers"},     {136, "Scrapper's Run"},         {137, "Dethro's Revenge"},
        {138, "Abyss"},                {139, "Baroo Coast"},            {140, "Grabvine Gateway"},
        {141, "Fire Mountain Rally"},  {142, "Mon Gazza Speedway"},     {143, "Spice Mine Run"},
        {144, "Zugga Challenge"},      {145, "Vengeance"},              {148, "Executioner"},
        {231, "The Gauntlet"},         {232, "Malastare 100"},          {233, "Dug Derby"},
        {315, "Sebulba's Legacy"},
    };
    auto it = names.find(model);
    return it == names.end() ? nullptr : it->second;
}

std::array<PodNose, 3> podNoses(const std::string& dataDir, const RacerInfo& racer) {
    std::array<PodNose, 3> noses;
    Block models;
    if (!readFile(dataDir + "/out_modelblock.bin", models.raw) || racer.podModel < 0 || uint32_t(racer.podModel) >= models.count()) return noses;
    auto noseOf = [](const std::vector<RawMesh>& meshes) {
        PodNose nose;
        float back = 1e30f, front = -1e30f, sum[2] = {0.0f, 0.0f}, count = 0.0f;
        for (int pass = 0; pass < 2; ++pass)
            for (const RawMesh& m : meshes)
                for (const MeshVertex& v : m.vertices) {
                    const auto p = transformPoint(m.transform, v.position[0], v.position[1], v.position[2]);
                    if (pass == 0) back = std::min(back, p[1]), front = std::max(front, p[1]);
                    else if (p[1] >= front - 0.1f * (front - back)) sum[0] += p[0], sum[1] += p[2], count += 1.0f; // (its foremost tenth)
                }
        if (count > 0.0f) nose.valid = true, nose.at = {sum[0] / count, front, sum[1] / count};
        return nose;
    };
    const std::vector<uint8_t> podData = models.chunk(uint32_t(racer.podModel), 1);
    std::string ignored;
    for (size_t side = 0; side < 2; ++side) {
        ModelParser engine(podData);
        if (!engine.parse(ignored, false) || engine.header.size() <= side + 1) continue;
        const uint32_t node = engine.header[side + 1];
        if (!node || node == 0xFFFFFFFFu) continue;
        engine.walkFrom(node, Identity);
        noses[side] = noseOf(engine.meshes);
        for (const RawMesh& m : engine.meshes) noses[side].nodes.push_back(m.node);
    }
    std::vector<RawMesh> pod;
    if (assemblePod(models, racer, pod, ignored)) noses[2] = noseOf(pod);
    return noses;
}

std::vector<std::string> modelKinds(const std::string& dataDir) {
    Block models;
    std::vector<std::string> kinds;
    if (!readFile(dataDir + "/out_modelblock.bin", models.raw)) return kinds;
    for (uint32_t i = 0; i < models.count(); ++i) {
        std::vector<uint8_t> chunk = models.chunk(i, 1);
        kinds.push_back(chunk.size() >= 4 ? std::string(reinterpret_cast<const char*>(chunk.data()), 4) : std::string());
    }
    return kinds;
}

std::vector<int> trackModels(const std::string& dataDir) {
    Block models;
    std::vector<int> tracks;
    if (!readFile(dataDir + "/out_modelblock.bin", models.raw)) return tracks;
    for (uint32_t i = 0; i < models.count(); ++i) {
        std::vector<uint8_t> chunk = models.chunk(i, 1);
        if (chunk.size() >= 4 && std::memcmp(chunk.data(), "Trak", 4) == 0) tracks.push_back(int(i));
    }
    return tracks;
}

bool loadModel(const std::string& dataDir, int modelIndex, const LoadOptions& options, MeshScene& scene,
               std::string& error) {
    scene = {};
    Block models, textures;
    if (!readFile(dataDir + "/out_modelblock.bin", models.raw) ||
        !readFile(dataDir + "/out_textureblock.bin", textures.raw)) {
        error = "cannot read out_modelblock.bin / out_textureblock.bin in " + dataDir;
        return false;
    }
    if (modelIndex < NoTrack || (modelIndex >= 0 && uint32_t(modelIndex) >= models.count())) {
        error = "model index out of range (0.." + std::to_string(models.count() - 1) + ")";
        return false;
    }
    // NoTrack: only the game's other models (the menus' pods, characters and parts).
    std::vector<uint8_t> data = modelIndex >= 0 ? models.chunk(uint32_t(modelIndex), 1) : std::vector<uint8_t>{};
    ModelParser parser(data);
    if (options.track) {
        // What the game draws of this model on this track: bits 2 and 4, and the variant bit of
        // its track number on the planet (0x10, 0x20, 0x40; the fourth track is the first's).
        const int number = options.track->planetTrackNumber;
        parser.requiredFlags = 0x6u | (number == 1 ? 0x20u : number == 2 ? 0x40u : 0x10u);
    }
    if (modelIndex >= 0 && !parser.parse(error)) return false;

    // A texture's settings for one of its uses (a mesh group, "model:node"): the table's, with that
    // use's own (MeshScene::triangleUses names them the same).
    auto overrideFor = [&](int texture, const std::string& use) -> const MaterialOverride* {
        if (!options.uses || use.empty()) return nullptr;
        auto t = options.uses->find(texture);
        if (t == options.uses->end()) return nullptr;
        auto u = t->second.find(use);
        return u != t->second.end() ? &u->second : nullptr;
    };
    auto paramsFor = [&](int texture, const std::string& use) {
        MaterialParams base;
        if (options.glowing) {
            auto it = options.glowing->find(texture);
            if (it != options.glowing->end()) base = it->second;
        }
        return material::effective(base, overrideFor(texture, use));
    };
    // A mesh's use: its model (the track, one of the game's others, "pod" for the podracers built
    // from their parts) and its mesh group node.
    auto useOf = [&](const RawMesh& m) -> std::string {
        if (m.lightStreak || m.texture < 0) return {};
        if (m.sourceModel >= 0) return std::to_string(m.sourceModel) + ":" + std::to_string(m.node);
        if (m.pod) return "pod:" + std::to_string(m.node);
        return std::to_string(modelIndex) + ":" + std::to_string(m.node);
    };

    // A podracer at the start: on the spline's first point, facing the next.
    std::array<float, 3> startPosition{}, startForward{}, startUp{};
    const bool hasStart = options.track && splineStart(dataDir, options.track->spline, startPosition, startForward, startUp);
    std::vector<std::array<float, 7>> podHeat; // pod space, then game space
    if (options.pod && options.track) {
        std::array<float, 3> position = startPosition, forward = startForward, up = startUp;
        std::vector<RawMesh> pod;
        std::string podError;
        if (!hasStart) {
            std::printf("SWE1R: no start point for the pod (spline %d)\n", options.track->spline);
        } else if (!assemblePod(models, *options.pod, pod, podError, &podHeat)) {
            std::printf("SWE1R: %s\n", podError.c_str());
        } else {
            // Pod space -> game space: x right, y forward, z up.
            std::array<float, 3> right{forward[1] * up[2] - forward[2] * up[1], forward[2] * up[0] - forward[0] * up[2],
                                       forward[0] * up[1] - forward[1] * up[0]};
            float len = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
            for (float& f : right) f /= std::max(len, 1e-6f);
            std::array<float, 3> trueUp{right[1] * forward[2] - right[2] * forward[1], right[2] * forward[0] - right[0] * forward[2],
                                        right[0] * forward[1] - right[1] * forward[0]};
            Affine place = {right[0], right[1], right[2], forward[0], forward[1], forward[2],
                            trueUp[0], trueUp[1], trueUp[2], position[0], position[1], position[2]};
            for (auto& h : podHeat) {
                const auto a = transformPoint(place, h[0], h[1], h[2]), b = transformPoint(place, h[3], h[4], h[5]);
                h = {a[0], a[1], a[2], b[0], b[1], b[2], h[6]};
            }
            for (RawMesh& mesh : pod) {
                mesh.transform = compose(mesh.transform, place);
                mesh.group = 0;
                mesh.pod = true;
                parser.meshes.push_back(std::move(mesh));
            }
            std::printf("SWE1R: %s's pod at (%.0f, %.0f, %.0f)\n", options.pod->name.c_str(), position[0], position[1], position[2]);
        }
    }

    // Light streaks: a small glowing octahedron at each (static, in game space), in the colour
    // of the game's flare sprite (or the one chosen).
    uint32_t streakColor = 0xFFFFFFFFu;
    {
        float rgb[3] = {1.0f, 1.0f, 1.0f};
        const LightStreakLook& look = options.lightStreaks;
        float second[3];
        if (look.customColor) {
            std::copy(std::begin(look.color), std::end(look.color), rgb);
        } else if (spriteColor(dataDir, look.sprite, rgb) && look.sprite2 >= 0 && spriteColor(dataDir, look.sprite2, second)) {
            // The game layers both: their mean.
            float peak = 0.0f;
            for (int k = 0; k < 3; ++k) peak = std::max(peak, rgb[k] = 0.5f * (rgb[k] + second[k]));
            for (float& c : rgb) c /= std::max(peak, 1e-6f);
        }
        auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        streakColor = byte(rgb[0]) | byte(rgb[1]) << 8 | byte(rgb[2]) << 16 | 0xFF000000u;
    }
    const bool streaksShown = options.allLightStreaks || !options.track || options.track->planet != 1 ||
                              options.track->planetTrackNumber == 3;
    std::vector<std::array<float, 3>> flarePoints; // game space
    for (const auto& p : parser.lightStreaks) {
        if (!streaksShown) break;
        flarePoints.push_back(p);
        const float r = std::max(options.lightStreaks.radius, 0.5f); // game units
        RawMesh streak;
        streak.transform = Identity;
        streak.lightStreak = true;
        const float corners[6][3] = {{r, 0, 0}, {-r, 0, 0}, {0, r, 0}, {0, -r, 0}, {0, 0, r}, {0, 0, -r}};
        for (const auto& c : corners) {
            MeshVertex v{};
            for (int k = 0; k < 3; ++k) v.position[k] = p[size_t(k)] + c[k];
            v.color = streakColor;
            streak.vertices.push_back(v);
        }
        const uint32_t faces[8][3] = {{0, 2, 4}, {2, 1, 4}, {1, 3, 4}, {3, 0, 4}, {2, 0, 5}, {1, 2, 5}, {3, 1, 5}, {0, 3, 5}};
        for (const auto& f : faces) streak.triangles.push_back({f[0], f[1], f[2]});
        parser.meshes.push_back(streak);
    }

    // The running game's pods: one group per part, after the animated ones.
    std::vector<MeshPlacedGroup> placed;
    for (size_t p = 0; p < options.livePods.size(); ++p) {
        if (!options.livePods[p]) continue;
        std::vector<PodPart> parts;
        std::string podError;
        if (!podPartMeshes(models, *options.livePods[p], parts, podError)) {
            std::printf("SWE1R: %s\n", podError.c_str());
            continue;
        }
        for (PodPart& part : parts) {
            uint32_t group = uint32_t(parser.animated.size() + 1 + placed.size());
            MeshPlacedGroup g;
            g.group = group;
            g.object = int(p);
            g.part = part.slot;
            g.parentPart = part.parentSlot;
            g.above = part.above;
            placed.push_back(g);
            for (RawMesh& mesh : part.meshes) {
                mesh.group = group;
                mesh.pod = true;
                parser.meshes.push_back(std::move(mesh));
            }
        }
    }

    // The running game's pods assembled whole (detailed, as in the hangar): one group each, placed on its pod while
    // the game shows its far body.
    std::vector<uint8_t> binderData;
    std::unique_ptr<ModelParser> binderModel;
    if (!options.assembledPods.empty() && uint32_t(BinderModel) < models.count()) {
        binderData = models.chunk(uint32_t(BinderModel), 1);
        binderModel = std::make_unique<ModelParser>(binderData);
        std::string ignored;
        // (its beam's two mesh groups, those the game places for a pod: 0xd8, 0x288; not its glow card, 0x424)
        if (binderModel->parse(ignored, false)) {
            binderModel->walkFrom(0xd8, Identity);
            binderModel->walkFrom(0x288, Identity);
        }
        if (binderModel->meshes.empty()) binderModel.reset();
    }
    for (size_t p = 0; p < options.assembledPods.size(); ++p) {
        if (!options.assembledPods[p]) continue;
        std::vector<RawMesh> pod;
        std::string podError;
        if (!assemblePod(models, *options.assembledPods[p], pod, podError)) {
            std::printf("SWE1R: %s\n", podError.c_str());
            continue;
        }
        // Its energy binder (model 146, as the race places it for the pod it draws detailed, measured there): from
        // each engine (layout [3..5], the left mirrored) moved in by layout [15], forward [16], up [17]; the model's
        // beam (20 units long along its z) scaled to span those ends, its z along +x, its y forward, its x down.
        // (Not the game's twist and pulse of it.)
        const float* v = options.assembledPods[p]->layout;
        const float span = 2.0f * (v[3] - v[15]), s = span / 20.0f;
        if (binderModel && options.traceBinder && v[1] != 0.0f && span > 0.0f) {
            const Affine place = {0, 0, -s, 0, s, 0, s, 0, 0, 0.0f, v[4] + v[16], v[5] + v[17]};
            for (const RawMesh& beam : binderModel->meshes) {
                if (beam.texture == BinderHaloTexture) continue; // (its glow card: the game's, as for the pod it draws)
                RawMesh m = beam;
                m.transform = compose(m.transform, place);
                m.sourceModel = BinderModel;
                pod.push_back(std::move(m));
            }
        }
        const uint32_t group = uint32_t(parser.animated.size() + 1 + placed.size());
        MeshPlacedGroup g;
        g.group = group;
        g.object = int(p);
        g.part = AssembledPodPart;
        placed.push_back(g);
        for (RawMesh& mesh : pod) {
            mesh.group = group;
            mesh.pod = true;
            parser.meshes.push_back(std::move(mesh));
        }
    }

    // The game's other models: each mesh group asked for, as many copies as asked (the game may
    // draw it more than once), placed every frame where the game draws them.
    std::map<int, std::unique_ptr<ModelParser>> genericParsers;
    std::map<int, std::vector<uint8_t>> genericData;
    std::set<std::pair<int, uint32_t>> effects;
    struct Skinned {
        int model, copy;
        RawMesh mesh;
    };
    std::vector<Skinned> skinned;
    for (const LoadOptions::GenericGroup& want : options.generic) {
        if (want.model < 0 || uint32_t(want.model) >= models.count()) continue;
        auto parserIt = genericParsers.find(want.model);
        if (parserIt == genericParsers.end()) {
            genericData[want.model] = models.chunk(uint32_t(want.model), 1);
            auto p = std::make_unique<ModelParser>(genericData[want.model]);
            p->cableBend = 0.5f; // (a pod in the menus: the game's bend for one shown still there, as pod selection)
            std::string ignored;
            if (!p->parse(ignored, false)) p.reset();
            parserIt = genericParsers.emplace(want.model, std::move(p)).first;
        }
        if (!parserIt->second) continue;
        ModelParser& other = *parserIt->second;
        other.meshes.clear();
        // The game's offset is from the start of the memory it loaded the model into, which can be
        // a few bytes before the model's data (alignment): the mesh group nearest within 16 bytes.
        // A copy the game made (debris, explosions): the model's group with that first mesh.
        const bool byMesh = want.node & SWE1R_BRIDGE_NODE_BY_MESH;
        const uint32_t at = want.node & ~SWE1R_BRIDGE_NODE_BY_MESH;
        bool found = false;
        uint32_t node = 0; // the group's offset in the file
        for (int shift : {0, -4, 4, -8, 8, -12, 12, -16, 16}) {
            if (found) break;
            if (int64_t(at) + shift < 0) continue;
            const uint32_t o = uint32_t(int64_t(at) + shift);
            node = byMesh ? other.groupWithMesh(o) : o;
            found = node && other.readGroup(node);
        }
        if (!found) {
            // Not one EP1ReTraced can load: the game keeps drawing it.
            std::printf("SWE1R: model %d has no mesh group %s 0x%x (left to the game)\n", want.model, byMesh ? "with the mesh" : "at", at);
            effects.insert({want.model, want.node});
            continue;
        }
        // A pod's blob shadows (header slots 62 to 64: a transform over the mesh group): drawn by
        // neither (the path tracer's shadows are real); the game leaves them out with the rest of
        // the model.
        if (found && other.kind() == "Podd") {
            bool shadow = false;
            for (size_t slot = 62; slot <= 64 && slot < other.header.size(); ++slot)
                shadow |= other.header[slot] == node || other.hasChild(other.header[slot], node);
            if (shadow) continue;
        }
        // Path traced, blended or not (rock shards, debris), but what stays the game's: a texture
        // marked so in the material table, or groups only blended with light and no colour of their
        // own (intensity textures or none: the exhaust smoke, glows, light cones) or only blended
        // cards (the binder's beam and its glow, model 146; sprite-like); unless they glow (a light,
        // like the engines' fire).
        auto option = [&](const RawMesh& m) { return paramsFor(m.texture, std::to_string(want.model) + ":" + std::to_string(m.node)); };
        auto lightOnly = [&](const RawMesh& m) {
            return m.translucent && (m.texture < 0 || m.tex.format == 1024 || m.tex.format == 1025 || m.vertices.size() <= 4) &&
                   !option(m).glows() && !option(m).traced;
        };
        const bool binder = want.model == BinderModel && options.traceBinder &&
                            !std::all_of(other.meshes.begin(), other.meshes.end(), [](const RawMesh& m) { return m.texture == BinderHaloTexture; });
        if (std::any_of(other.meshes.begin(), other.meshes.end(), [&](const RawMesh& m) { return option(m).gameDraws; }) ||
            (!binder && !other.meshes.empty() && std::all_of(other.meshes.begin(), other.meshes.end(), lightOnly))) {
            effects.insert({want.model, want.node});
            continue;
        }
        for (int copy = 0; copy < want.copies; ++copy) {
            MeshPlacedGroup g;
            g.group = uint32_t(parser.animated.size() + 1 + placed.size());
            g.object = -1;
            g.part = -1;
            g.genericModel = want.model;
            g.genericNode = want.node;
            g.genericCopy = copy;
            placed.push_back(g);
            for (const RawMesh& mesh : other.meshes) {
                RawMesh m = mesh;
                m.group = g.group;
                // A pod's exhaust smoke: its own material, animated like the live pods' (the
                // game darkens it when the engines overheat).
                m.podExhaust = m.texture == 118;
                m.copyTint = want.model == EngineFireModel || want.model == RockShardModel;
                m.ownMaterial = want.model == PodDebrisModel;
                m.sourceModel = want.model;
                m.pod = other.kind() == "Podd" || other.kind() == "MAlt";
                if (m.cableSlot >= 0 && other.kind() == "Podd") {
                    // A pod's cable: in the skinned group, its own group's, its bend set every frame.
                    placed.back().cableSlot = m.cableSlot;
                    m.boneRef = m.boneSplit = 0;
                    skinned.push_back({want.model, copy, std::move(m)});
                    continue;
                }
                if (m.boneRef) {
                    // A joint: skinned, with the bone next to it found once every group is placed
                    // (the game's offset of it: the file's, shifted as this group's).
                    m.boneRef = uint32_t(int64_t(m.boneRef) + int64_t(want.node & ~SWE1R_BRIDGE_NODE_BY_MESH) - int64_t(node));
                    skinned.push_back({want.model, copy, std::move(m)});
                    continue;
                }
                parser.meshes.push_back(std::move(m));
            }
        }
    }
    // The joints: each in the skinned group, its first vertices moved by the bone next to it (the
    // same copy of it), the rest by its own; a bone not in the scene: its own.
    uint32_t skinGroup = 0;
    if (!skinned.empty()) {
        skinGroup = uint32_t(parser.animated.size() + 1 + placed.size());
        for (Skinned& s : skinned) {
            s.mesh.boneGroup = s.mesh.group;
            for (const MeshPlacedGroup& p : placed)
                if (p.genericModel == s.model && p.genericNode == s.mesh.boneRef && p.genericCopy == s.copy) s.mesh.boneGroup = p.group;
            s.mesh.boneRef = s.mesh.group; // (now: its own group)
            s.mesh.group = skinGroup;
            parser.meshes.push_back(std::move(s.mesh));
        }
    }

    if (options.effectGroups) *options.effectGroups = effects;

    // Texture scrolling: per material in the file, which records move u and v.
    std::map<uint32_t, std::array<uint32_t, 2>> scrolling;
    for (uint32_t a : parser.anims) {
        Reader r{data};
        uint32_t type = r.u16(a + 258);
        if (type == ModelParser::AnimScrollU || type == ModelParser::AnimScrollV) {
            scrolling[r.u32(a + 292)][type == ModelParser::AnimScrollU ? 0 : 1] = a;
        }
    }

    // Texture flipbooks: the track's (model -1) and its other models'; their materials stay their own.
    std::map<std::pair<int, uint32_t>, ModelParser::Flipbook> flips;
    if (modelIndex >= 0)
        for (ModelParser::Flipbook& f : parser.flipbooks()) flips.emplace(std::make_pair(-1, f.material), std::move(f));
    for (const auto& [model, other] : genericParsers)
        if (other)
            for (ModelParser::Flipbook& f : other->flipbooks()) flips.emplace(std::make_pair(model, f.material), std::move(f));
    std::map<std::pair<int, uint32_t>, uint32_t> flipMaterials; // (model, file material) -> material

    // Materials: one per distinct texture / wrap / lighting combination (a scrolling one
    // stays its own).
    std::map<std::array<uint32_t, 7>, uint32_t> materialIds;
    std::map<std::string, uint32_t> overriddenUses; // the uses with settings of their own, numbered from 1
    std::map<uint32_t, uint32_t> scrollingMaterials; // file material -> material
    std::unordered_map<uint32_t, std::pair<uint32_t, bool>> decoded; // texture -> texel offset, has holes
    auto materialFor = [&](const RawMesh& mesh) -> uint32_t {
        bool scrolls = scrolling.count(mesh.materialOffset) > 0;
        const bool flips_ = mesh.materialOffset && flips.count({mesh.sourceModel, mesh.materialOffset}) > 0;
        // A pod's smoke has a material of its own (its group): the game animates each one.
        // A use with its own settings: its own material.
        const std::string use = useOf(mesh);
        const bool overridden = overrideFor(mesh.texture, use) != nullptr;
        const uint32_t useId = overridden ? overriddenUses.emplace(use, uint32_t(overriddenUses.size() + 1)).first->second : 0u;
        std::array<uint32_t, 7> key{mesh.podExhaust || mesh.copyTint ? mesh.group
                                    : mesh.ownMaterial                   ? 0x40000000u | mesh.meshOffset
                                    : flips_ ? 0x80000000u | uint32_t(mesh.sourceModel + 1) : 0u,
                                    uint32_t(mesh.texture), mesh.mirror | (mesh.color & 0xFFFFFFu) << 8,
                                    (mesh.lit ? 1u : 0u) | (mesh.translucent ? 2u : 0u) | (mesh.lightStreak ? 4u : 0u) |
                                        (mesh.podExhaust ? 8u : 0u) | mesh.opacity << 8,
                                    mesh.tex.format, scrolls || flips_ ? mesh.materialOffset : 0u, useId};
        auto found = materialIds.find(key);
        if (found != materialIds.end()) return found->second;
        MeshMaterial material{};
        if (mesh.lit) material.flags |= MeshLit;
        if (mesh.translucent) material.flags |= MeshTranslucent;
        if (mesh.opacity < 255) material.tint = 0x00FFFFFFu | mesh.opacity << 24; // (white: only its opacity)
        if (mesh.color) material.tint = (mesh.color & 0xFFFFFFu) | mesh.opacity << 24;
        if (mesh.lightStreak) material.flags |= MeshCameraHidden; // the flare sprites show it
        if (mesh.texture >= 0) {
            auto it = decoded.find(uint32_t(mesh.texture));
            if (it == decoded.end()) {
                std::vector<uint32_t> texels;
                if (decodeTexture(textures, mesh.tex, texels)) {
                    // Holes: palette or RGBA texels without alpha (an intensity texture's alpha
                    // only matters where the material blends).
                    bool intensity = mesh.tex.format == 1024 || mesh.tex.format == 1025;
                    bool holes = !intensity && std::any_of(texels.begin(), texels.end(), [](uint32_t t) { return (t >> 24) < 128; });
                    it = decoded.emplace(uint32_t(mesh.texture), std::make_pair(uint32_t(scene.texels.size()), holes)).first;
                    scene.texels.insert(scene.texels.end(), texels.begin(), texels.end());
                }
            }
            if (it != decoded.end()) {
                material.texelOffset = it->second.first;
                material.width = mesh.tex.width;
                material.height = mesh.tex.height;
                material.flags |= MeshTextured | (it->second.second ? MeshCutout : 0u);
                if (mesh.mirror & 0x10) material.flags |= MeshMirrorU;
                if (mesh.mirror & 0x01) material.flags |= MeshMirrorV;
                if (mesh.mirror & 0x20) material.flags |= MeshClampU;
                if (mesh.mirror & 0x02) material.flags |= MeshClampV;
            }
            // Its alpha ignored when the table says so (a see-through water made a solid surface).
            if (paramsFor(mesh.texture, use).opaque) material.flags &= ~(MeshCutout | MeshTranslucent);
        }
        uint32_t id = uint32_t(scene.materials.size());
        scene.materials.push_back(material);
        scene.materialTextures.push_back(mesh.lightStreak  ? LightStreakTexture
                                         : mesh.podExhaust ? PodExhaustTexture
                                         : material.flags & MeshTextured ? mesh.texture
                                                                         : -1);
        scene.materialUses.push_back(overridden ? use : std::string());
        materialIds.emplace(key, id);
        if (scrolls) scrollingMaterials[mesh.materialOffset] = id;
        if (flips_) flipMaterials[{mesh.sourceModel, mesh.materialOffset}] = id;
        return id;
    };

    // Game space is Z up; EP1ReTraced is Y up: (x, y, z) -> (x, z, -y), scaled. Groups one after
    // the other (0 = static, then one per animated node), each with its opaque triangles
    // first; an animated group's vertices stay in its node's frame.
    const uint32_t groupCount = uint32_t(parser.animated.size() + 1 + placed.size()) + (skinGroup ? 1u : 0u);
    scene.groups.assign(groupCount, MeshGroup{});
    std::vector<uint32_t> groupFirstVertex(groupCount + 1, 0);
    scene.useNames.assign(1, std::string()); // (0: none)
    std::map<std::string, uint32_t> useIds{{std::string(), 0u}};
    for (uint32_t g = 0; g < groupCount; ++g) {
        MeshGroup& group = scene.groups[g];
        group.firstTriangle = scene.triangleCount();
        groupFirstVertex[g] = uint32_t(scene.vertices.size());
        std::vector<uint32_t> cutoutIndices, cutoutMaterials, cutoutUses;
        for (const RawMesh& mesh : parser.meshes) {
            if (mesh.group != g) continue;
            uint32_t material = materialFor(mesh);
            const std::string use = useOf(mesh);
            auto named = useIds.find(use);
            if (named == useIds.end()) {
                named = useIds.emplace(use, uint32_t(scene.useNames.size())).first;
                scene.useNames.push_back(use);
            }
            if (mesh.pod && mesh.texture >= 0) scene.podTextures.insert(mesh.texture);
            // (the pods' motion blur: the pods and cockpits, their exhaust, their binder between the engines)
            if (mesh.pod || mesh.podExhaust || mesh.sourceModel == BinderModel) scene.materials[material].flags |= MeshPod;
            if (mesh.sourceModel >= 0 && mesh.materialOffset && !mesh.ownMaterial)
                scene.gameMaterials.emplace(std::make_pair(mesh.sourceModel, mesh.materialOffset), material);
            if (mesh.ownMaterial) scene.gameMeshMaterials.emplace(std::make_pair(mesh.sourceModel, mesh.meshOffset), material);
            if (mesh.podExhaust || mesh.copyTint) {
                for (MeshPlacedGroup& p : placed)
                    if (p.group == g) p.material = int(material);
            }
            uint32_t base = uint32_t(scene.vertices.size());
            MeshCable* cable = nullptr;
            if (g == skinGroup && skinGroup && mesh.cableSlot >= 0 && mesh.cableShift.size() == mesh.vertices.size()) {
                cable = &scene.cables.emplace_back();
                cable->group = mesh.boneRef; // (its own group)
                cable->skinFirst = uint32_t(scene.skin.size());
                cable->count = uint32_t(mesh.vertices.size());
                cable->builtBend = mesh.cableBuiltBend;
            }
            for (MeshVertex v : mesh.vertices) {
                if (cable) {
                    // Straight, and the shift a unit of bend makes (scene axes and scale).
                    const size_t k = size_t(scene.vertices.size() - base);
                    const float z = v.position[2] - std::trunc(mesh.cableBuiltBend * mesh.cableShift[k]);
                    const auto a = transformPoint(mesh.transform, v.position[0], v.position[1], z);
                    const auto b = transformPoint(mesh.transform, v.position[0], v.position[1], z + mesh.cableShift[k]);
                    for (const float f : {a[0], a[2], -a[1]}) cable->straight.push_back(f * options.scale);
                    for (const float f : {b[0] - a[0], b[2] - a[2], a[1] - b[1]}) cable->perBend.push_back(f * options.scale);
                }
                auto p = transformPoint(mesh.transform, v.position[0], v.position[1], v.position[2]);
                v.position[0] = p[0] * options.scale;
                v.position[1] = p[2] * options.scale;
                v.position[2] = -p[1] * options.scale;
                v.smooth = 0;
                if (mesh.lit) { // (a joint's too: turned with its bone every frame, MeshSkinVertex::restSmooth)
                    // The game's vertex normal (its colour's signed bytes), turned as the mesh is.
                    const float nx = float(int8_t(v.color & 255u)), ny = float(int8_t(v.color >> 8 & 255u)),
                                nz = float(int8_t(v.color >> 16 & 255u));
                    const auto o = transformPoint(mesh.transform, 0.0f, 0.0f, 0.0f);
                    const auto d = transformPoint(mesh.transform, nx, ny, nz);
                    v.smooth = packSmooth(d[0] - o[0], d[2] - o[2], o[1] - d[1], 1u);
                }
                if (g == skinGroup && skinGroup) {
                    // A joint's vertex: its bone's (the first boneSplit) or its own group's.
                    const uint32_t k = uint32_t(scene.vertices.size()) - base;
                    const bool bone = k < mesh.boneSplit;
                    scene.skin.push_back({uint32_t(scene.vertices.size()), bone ? mesh.boneGroup : mesh.boneRef,
                                          bone ? mesh.boneRef : mesh.boneGroup, {v.position[0], v.position[1], v.position[2]},
                                          v.smooth});
                }
                scene.vertices.push_back(v);
            }
            bool cutout = scene.materials[material].flags & (MeshCutout | MeshTranslucent | MeshCameraHidden);
            for (const auto& t : mesh.triangles) {
                auto& indices = cutout ? cutoutIndices : scene.indices;
                indices.insert(indices.end(), {base + t[0], base + t[1], base + t[2]});
                (cutout ? cutoutMaterials : scene.triangleMaterials).push_back(material);
                (cutout ? cutoutUses : scene.triangleUses).push_back(named->second);
            }
        }
        group.opaqueTriangles = scene.triangleCount() - group.firstTriangle;
        group.nonOpaqueTriangles = uint32_t(cutoutIndices.size() / 3);
        scene.indices.insert(scene.indices.end(), cutoutIndices.begin(), cutoutIndices.end());
        scene.triangleMaterials.insert(scene.triangleMaterials.end(), cutoutMaterials.begin(), cutoutMaterials.end());
        scene.triangleUses.insert(scene.triangleUses.end(), cutoutUses.begin(), cutoutUses.end());
        if (!(skinGroup && g == skinGroup)) {
            // Smooth normals for the meshes without the game's (the track, its scenery), as a smoothing
            // angle does: each triangle's corner the faces of the group at that position within 45
            // degrees of its own averaged (by area): a gentle fold blends, a wall never pulls a floor.
            // A vertex two of its triangles want different normals at is split (the copy at the end of
            // this group's, before the next group's: nothing else's numbers move). (Not a joint's: it
            // moves every frame.)
            const uint32_t first = group.firstTriangle, end = scene.triangleCount(), vertexEnd = uint32_t(scene.vertices.size());
            const float grid = std::max(options.scale * 0.25f, 1e-7f); // (a quarter of a source unit)
            using Key = std::tuple<int64_t, int64_t, int64_t>;
            auto keyOf = [&](uint32_t vertex) {
                const float* q = scene.vertices[vertex].position;
                return Key{std::llround(q[0] / grid), std::llround(q[1] / grid), std::llround(q[2] / grid)};
            };
            std::vector<std::array<float, 3>> area(end - first), unit(end - first);
            std::vector<char> smoothed(end - first, 0);
            std::map<Key, std::vector<uint32_t>> facesAt;
            for (uint32_t tri = first; tri < end; ++tri) {
                if (scene.materials[scene.triangleMaterials[tri]].flags & MeshLit) continue; // (the game's own normals)
                const float* p0 = scene.vertices[scene.indices[size_t(tri) * 3]].position;
                const float* p1 = scene.vertices[scene.indices[size_t(tri) * 3 + 1]].position;
                const float* p2 = scene.vertices[scene.indices[size_t(tri) * 3 + 2]].position;
                const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]}, e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
                const std::array<float, 3> n = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (!(l > 0.0f)) continue; // (no area: no direction of its own)
                area[tri - first] = n;
                unit[tri - first] = {n[0] / l, n[1] / l, n[2] / l};
                smoothed[tri - first] = 1;
                for (int k = 0; k < 3; ++k) facesAt[keyOf(scene.indices[size_t(tri) * 3 + size_t(k)])].push_back(tri);
            }
            const float limit = 0.7071068f; // cos 45 degrees
            std::vector<char> given(vertexEnd - groupFirstVertex[g], 0);
            std::map<std::pair<uint32_t, uint32_t>, uint32_t> splits; // (vertex, normal) -> its copy
            for (uint32_t tri = first; tri < end; ++tri) {
                if (!smoothed[tri - first]) continue;
                const auto& own = unit[tri - first];
                for (int k = 0; k < 3; ++k) {
                    uint32_t& index = scene.indices[size_t(tri) * 3 + size_t(k)];
                    double sum[3] = {0.0, 0.0, 0.0};
                    for (uint32_t f : facesAt[keyOf(index)]) {
                        const auto& u = unit[f - first];
                        // (either way round: the same surface whichever way its triangles are wound)
                        const float c = own[0] * u[0] + own[1] * u[1] + own[2] * u[2];
                        if (std::fabs(c) < limit) continue;
                        const float s = c < 0.0f ? -1.0f : 1.0f;
                        for (int i = 0; i < 3; ++i) sum[i] += double(area[f - first][size_t(i)]) * s;
                    }
                    const uint32_t packed = packSmooth(float(sum[0]), float(sum[1]), float(sum[2]), 2u);
                    if (!packed || index < groupFirstVertex[g] || index >= vertexEnd) continue;
                    MeshVertex& v = scene.vertices[index];
                    if (!given[index - groupFirstVertex[g]]) {
                        given[index - groupFirstVertex[g]] = 1;
                        v.smooth = packed;
                    } else if (v.smooth != packed) {
                        // Another normal here: this corner on a copy of the vertex.
                        auto split = splits.find({index, packed});
                        if (split == splits.end()) {
                            MeshVertex copy = v;
                            copy.smooth = packed;
                            split = splits.emplace(std::make_pair(index, packed), uint32_t(scene.vertices.size())).first;
                            scene.vertices.push_back(copy);
                        }
                        index = split->second;
                    }
                }
            }
        }
    }
    groupFirstVertex[groupCount] = uint32_t(scene.vertices.size());
    if (scene.indices.empty() && modelIndex != NoTrack) { // (a menu: its models come as the game draws them)
        error = "the model has no visible triangles";
        return false;
    }

    // Centre the static part's footprint, its lowest point at center[1]; the animated parts
    // get the same shift through their transforms.
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t i = groupFirstVertex[0]; i < groupFirstVertex[1]; ++i)
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], scene.vertices[i].position[k]);
            hi[k] = std::max(hi[k], scene.vertices[i].position[k]);
        }
    if (lo[0] > hi[0]) lo[0] = lo[1] = lo[2] = hi[0] = hi[1] = hi[2] = 0.0f; // nothing static
    float shift[3] = {options.center[0] - 0.5f * (lo[0] + hi[0]), options.center[1] - lo[1],
                      options.center[2] - 0.5f * (lo[2] + hi[2])};
    for (uint32_t i = groupFirstVertex[0]; i < groupFirstVertex[1]; ++i)
        for (int k = 0; k < 3; ++k) scene.vertices[i].position[k] += shift[k];
    for (int k = 0; k < 3; ++k) scene.boundsMin[k] = lo[k] + shift[k], scene.boundsMax[k] = hi[k] + shift[k];
    for (const auto& p : flarePoints)
        scene.flares.push_back({p[0] * options.scale + shift[0], p[2] * options.scale + shift[1], -p[1] * options.scale + shift[2]});
    for (const auto& h : podHeat)
        scene.heatSegments.push_back({h[0] * options.scale + shift[0], h[2] * options.scale + shift[1], -h[1] * options.scale + shift[2],
                                      h[3] * options.scale + shift[0], h[5] * options.scale + shift[1], -h[4] * options.scale + shift[2],
                                      h[6] * options.scale});
    if (hasStart) {
        // From where the game's chase camera would be with the pod there (its racer's trail
        // and height, layout[19] and [20]), else from behind and above, looking ahead.
        auto toScene = [&](float x, float y, float z, float* out) {
            out[0] = x * options.scale + shift[0];
            out[1] = z * options.scale + shift[1];
            out[2] = -y * options.scale + shift[2];
        };
        const auto& p = startPosition;
        const auto& f = startForward;
        const float trail = options.pod ? options.pod->layout[19] : 30.0f, height = options.pod ? options.pod->layout[20] : 12.0f;
        toScene(p[0] - f[0] * trail, p[1] - f[1] * trail, p[2] - f[2] * trail + height, scene.startEye);
        toScene(p[0] + f[0] * 10.0f, p[1] + f[1] * 10.0f, p[2] + f[2] * 10.0f, scene.startTarget);
        scene.hasStartView = true;
        // Views along the lap, the same way (the chase camera's place behind each point, looking along the race).
        // (from the race line `trail` back along the lap, lifted along the track's up there: a straight line back
        // from a climbing stretch went into the ground)
        std::vector<float> along = {0.0f, 0.25f, 0.5f, 0.75f};
        const size_t lapViewCount = along.size();
        for (int i = 0; i < 64; ++i) along.push_back(float(i) / 64.0f);
        for (const SplinePoint& s : splineAlong(dataDir, options.track->spline, along, trail)) {
            std::array<float, 6> v{};
            toScene(s.behind[0] + s.behindUp[0] * height, s.behind[1] + s.behindUp[1] * height,
                    s.behind[2] + s.behindUp[2] * height, v.data());
            toScene(s.position[0] + s.forward[0] * 10.0f, s.position[1] + s.forward[1] * 10.0f, s.position[2] + s.forward[2] * 10.0f,
                    v.data() + 3);
            (scene.lapViews.size() < lapViewCount ? scene.lapViews : scene.lapLine).push_back(v);
        }
        along.clear();
        for (int i = 0; i < 1024; ++i) along.push_back(float(i) / 1024.0f);
        for (const SplinePoint& s : splineAlong(dataDir, options.track->spline, along)) {
            std::array<float, 3> v{};
            toScene(s.position[0], s.position[1], s.position[2], v.data());
            scene.raceLine.push_back(v);
        }
    }

    // The game's fog: the one most of the track's surfaces set. Drawn by the game from 125 units, whole at
    // 125 + 0.7 * (end - 125) (measured: Boonta's 3500 drawn to 2487.5, 2500 to 1787.5, 2000 to 1437.5, 1500 to
    // 1087.5); the tags' own start (996) is not what it draws with.
    if (!parser.fogs.empty()) {
        const auto most = std::max_element(parser.fogs.begin(), parser.fogs.end(),
                                           [](const auto& a, const auto& b) { return a.second < b.second; });
        scene.gameFogColour = most->first.first;
        scene.gameFogStart = 125.0f;
        scene.gameFogEnd = 125.0f + 0.7f * (float(most->first.second) - 125.0f);
    }

    // The animation, evaluated every frame by MeshScene::animate.
    const float axes[9] = {1, 0, 0, 0, 0, -1, 0, 1, 0}; // columns: where game x, y, z go
    std::copy(std::begin(axes), std::end(axes), scene.sourceAxes);
    scene.sourceScale = options.scale;
    std::copy(std::begin(shift), std::end(shift), scene.sourceShift);
    for (size_t i = 0; i < parser.animated.size(); ++i) {
        const ModelParser::Animated& a = parser.animated[i];
        MeshAnimatedNode node;
        node.parent = a.parent;
        node.rest = a.rest;
        node.above = a.above;
        node.group = uint32_t(i + 1);
        if (a.rotation) {
            node.rotationTrack = int(scene.tracks.size());
            scene.tracks.push_back(parser.track(a.rotation, 4));
        }
        if (a.position) {
            node.positionTrack = int(scene.tracks.size());
            scene.tracks.push_back(parser.track(a.position, 3));
        }
        scene.animatedNodes.push_back(node);
    }
    for (const auto& [node, place] : parser.groupPlaces) scene.gameGroups[node] = {place.first, place.second};
    for (const auto& [node, a] : parser.removableAnim) scene.removableNodes[node] = uint32_t(a);
    scene.placedGroups = placed;
    // The flipbooks' frames, each texture decoded once.
    for (const auto& [key, f] : flips) {
        auto material = flipMaterials.find(key);
        if (material == flipMaterials.end()) continue;
        MeshFlipbook book;
        book.material = material->second;
        book.duration = f.duration > 0.0f ? f.duration : 1.0f;
        book.model = key.first;
        book.fileMaterial = key.second;
        for (size_t k = 0; k < f.frames.size(); ++k) {
            const Texture& t = f.frames[k];
            auto it = decoded.find(t.index);
            if (it == decoded.end()) {
                std::vector<uint32_t> texels;
                if (!decodeTexture(textures, t, texels)) continue;
                it = decoded.emplace(t.index, std::make_pair(uint32_t(scene.texels.size()), false)).first;
                scene.texels.insert(scene.texels.end(), texels.begin(), texels.end());
            }
            book.times.push_back(f.times[k]);
            book.frames.push_back({it->second.first, t.width, t.height});
            book.frameRecords.push_back(f.records[k]);
        }
        if (!book.frames.empty()) scene.flipbooks.push_back(std::move(book));
    }
    if (!scene.flipbooks.empty()) std::printf("SWE1R: %zu texture flipbooks\n", scene.flipbooks.size());
    scene.skinGroup = skinGroup;
    for (const auto& [fileMaterial, records] : scrolling) {
        auto it = scrollingMaterials.find(fileMaterial);
        if (it == scrollingMaterials.end()) continue;
        for (int axis = 0; axis < 2; ++axis) {
            if (!records[size_t(axis)]) continue;
            scene.uvTracks.push_back({it->second, axis, int(scene.tracks.size())});
            scene.tracks.push_back(parser.track(records[size_t(axis)], 1));
        }
    }

    // The sky dome after everything else, round the origin as the game draws it round the
    // camera; only directions from its centre matter.
    const uint32_t skyFirstTriangle = scene.triangleCount();
    // Its pieces below a transform of their own (turning: the asteroid belts) move as the game has
    // them (see MeshScene::skyPieces); per triangle, its piece (1 + an index there, 0 = still).
    std::vector<uint32_t> skyTrianglePiece;
    for (const RawMesh& mesh : parser.skyMeshes) {
        uint32_t piece = 0;
        if (mesh.transform == Identity) {
            if (!scene.skyAnchorNode) scene.skyAnchorNode = mesh.node;
        } else {
            auto known = std::find_if(scene.skyPieces.begin(), scene.skyPieces.end(),
                                      [&](const MeshSkyPiece& p) { return p.node == mesh.node; });
            if (known != scene.skyPieces.end()) piece = uint32_t(known - scene.skyPieces.begin()) + 1;
            else if (scene.skyPieces.size() < MeshSkyPieces) {
                scene.skyPieces.push_back({mesh.node, mesh.transform});
                piece = uint32_t(scene.skyPieces.size());
            }
        }
        uint32_t material = materialFor(mesh);
        uint32_t base = uint32_t(scene.vertices.size());
        for (MeshVertex v : mesh.vertices) {
            auto p = transformPoint(mesh.transform, v.position[0], v.position[1], v.position[2]);
            v.position[0] = p[0] * options.scale;
            v.position[1] = p[2] * options.scale;
            v.position[2] = -p[1] * options.scale;
            scene.vertices.push_back(v);
        }
        for (const auto& t : mesh.triangles) {
            scene.indices.insert(scene.indices.end(), {base + t[0], base + t[1], base + t[2]});
            scene.triangleMaterials.push_back(material);
            skyTrianglePiece.push_back(piece);
        }
    }
    scene.skyDomeTriangles = scene.triangleCount() - skyFirstTriangle;
    // The dome is only needed baked into the sky table: its triangles leave the scene again.
    if (scene.skyDomeTriangles > 0) {
        bakeSky(scene, skyFirstTriangle, scene.triangleCount(), 256, 128);
        // The dome itself after the tables (the camera sees it at full resolution: the table is for
        // the light): per triangle, each vertex's position, uv and colour (its bits), its material,
        // its piece.
        std::vector<float>& table = scene.skyTable;
        table[3] = float(scene.skyDomeTriangles);
        auto bits = [](uint32_t u) {
            float f;
            std::memcpy(&f, &u, 4);
            return f;
        };
        for (uint32_t t = skyFirstTriangle; t < scene.triangleCount(); ++t) {
            for (int k = 0; k < 3; ++k) {
                const MeshVertex& v = scene.vertices[scene.indices[size_t(t) * 3 + size_t(k)]];
                table.insert(table.end(), {v.position[0], v.position[1], v.position[2], v.uv[0], v.uv[1], bits(v.color)});
            }
            table.push_back(bits(scene.triangleMaterials[t]));
            table.push_back(float(skyTrianglePiece[t - skyFirstTriangle]));
        }
        uint32_t firstVertex = scene.indices[size_t(skyFirstTriangle) * 3];
        for (size_t i = size_t(skyFirstTriangle) * 3; i < scene.indices.size(); ++i) {
            firstVertex = std::min(firstVertex, scene.indices[i]);
        }
        scene.indices.resize(size_t(skyFirstTriangle) * 3);
        scene.triangleMaterials.resize(skyFirstTriangle);
        scene.vertices.resize(firstVertex);
    }
    if (scene.texels.empty()) scene.texels.push_back(0xFFFFFFFFu);
    scene.triangleUses.resize(scene.triangleCount(), 0u); // (the sky's taken out)
    // (its materials' maps: MeshScene::applyMaterials, by the caller with the table)
    return true;
}

} // namespace swe1r
