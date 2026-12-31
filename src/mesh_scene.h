#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "material.h"

// The triangle scene the path tracer traces (one TLAS instance per group): scene-space
// vertices, a material per triangle, and every texture's texels back to back in one buffer
// (the shader wraps and filters them itself). Optionally its own sky, as a lat-long radiance
// map with the tables to importance-sample it (see SkyTable).
// Keep the layouts in sync with MeshVertex / MeshMaterial in shaders/common.slang.

struct MeshVertex {
    float position[3];
    float uv[2];
    uint32_t color; // RGBA8; for MeshLit materials a signed normal (model space) instead
    // Its smooth normal (its group's space, scene axes): signed bytes x, y, z, then its kind: 0 none (the
    // triangle's own normal), 1 the game's vertex normal (a lit mesh), 2 the faces round it averaged.
    uint32_t smooth;
    uint32_t pad;
};
static_assert(sizeof(MeshVertex) == 32, "MeshVertex layout must match the shader");

// A normal as MeshVertex::smooth packs it (0 when it has no length).
inline uint32_t packSmooth(float x, float y, float z, uint32_t kind) {
    const float l = std::sqrt(x * x + y * y + z * z);
    if (!(l > 1e-12f)) return 0;
    auto q = [&](float c) { return uint32_t(uint8_t(int8_t(std::lround(std::clamp(c / l, -1.0f, 1.0f) * 127.0f)))); };
    return q(x) | q(y) << 8 | q(z) << 16 | kind << 24;
}

enum MeshMaterialFlags : uint32_t {
    MeshTextured = 1u << 0,
    MeshMirrorU = 1u << 1, // mirrored repeat along u (else plain repeat)
    MeshMirrorV = 1u << 2,
    MeshCutout = 1u << 3,  // texels with alpha < 0.5 are holes (alpha-tested in the ray query)
    MeshLit = 1u << 4,     // the vertex colour holds a normal, not a baked colour
    MeshTranslucent = 1u << 5, // blended by its texture's alpha (a ray passes with probability 1 - alpha)
    MeshCameraHidden = 1u << 6, // a light only: not seen from the camera and casts no shadow (alpha-tested
                                // list, so the shaders can skip it)
    MeshClampU = 1u << 7, // clamped to its edge texels along u (the sky's pieces: the planet's tiles)
    MeshClampV = 1u << 8,
    MeshRelief = 1u << 9, // its height map is not flat: normal mapped (and parallax when heightScale > 0)
    MeshHighlight = 1u << 10, // shown in its texture's colour (the editor's: hovered, the selection), that
                              // colour in bits 12 and up (6 bits each: red, green, blue)
    MeshPod = 1u << 11,       // part of a podracer (its motion blur apart from the track's)
    MeshGlowPainted = 1u << 30, // its glow in the hue of its vertex colours (MaterialParams::emissivePainted)
};

struct MeshMaterial {
    uint32_t texelOffset; // into MeshScene::texels
    uint32_t width, height;
    uint32_t flags;       // MeshMaterialFlags
    // Its maps (material::generate), in MeshScene::mapTexels from here, each the texture's size
    // (1 x 1 untextured), one after the other: surface (height, roughness, metallic), emissive
    // (colour, mask), normal, and the halo's blurred glow (linear).
    uint32_t mapOffset = 0;
    // Emitted radiance where its emissive mask is 1 (0 = none).
    float emission = 0.0f;
    float emissionAverage = 0.0f; // mean emitted luminance over the texture (mask and halo included):
                                  // with a triangle's area, its weight in the light list
    // Halo: the texels that do not glow are lit by the ones that do around them (a sign's
    // board by its neon letters, which a flat surface cannot do for itself): their colour
    // times the blurred glow times halo.
    float halo = 0.0f;
    float heightScale = 0.0f; // its relief's depth for parallax (scene units; 0 = flat)
    float uvOffset[2]{}; // scrolling textures (animated every frame)
    uint32_t tint = 0;   // RGBA8 (sRGB) the texel is multiplied by, alpha its opacity (set at run time
                         // from the source, like the pods' smoke colour); 0 = none
    // Filled by the renderer (its GPU textures): its texture's image and its maps' first one (~0 none).
    uint32_t albedoImage = ~0u, mapImage = ~0u;
};
static_assert(sizeof(MeshMaterial) == 56, "MeshMaterial layout must match the shader");

// Triangles that move together: group 0 is everything static (vertices in scene space), the
// others are animated parts (vertices in the part's own frame, placed every frame by
// MeshScene::animate). Each group's triangles are contiguous: the opaque ones, then the
// cutout and translucent ones.
struct MeshGroup {
    uint32_t firstTriangle = 0, opaqueTriangles = 0, nonOpaqueTriangles = 0;
    uint32_t triangleCount() const { return opaqueTriangles + nonOpaqueTriangles; }
};

// Keyframes looping over `duration` seconds; `stride` floats per key.
struct MeshTrack {
    float duration = 0.0f;
    uint32_t stride = 1;
    std::vector<float> times, values;
};

// Animation in the source's own space, where an affine transform is 12 floats, rows A, B, C, T
// (p' = x*A + y*B + z*C + T, as in SWE1R's files).
struct MeshAnimatedNode {
    int parent = -1;                  // the nearest animated ancestor (an index here), -1 = none
    std::array<float, 12> rest{};     // its own transform in the file
    std::array<float, 12> above{};    // the static chain from its parent up to that ancestor (or the root)
    int rotationTrack = -1;           // keys: axis xyz, angle in degrees (rotation rows = R transposed)
    int positionTrack = -1;           // keys: translation
    uint32_t group = 0;               // its triangles, in its own frame (its transform excluded)
};

// A group placed from outside every frame (a pod's part, moved by the running game): which
// object and which of its parts.
struct MeshPlacedGroup {
    uint32_t group = 0;
    int object = 0; // e.g. the game's pod index
    int part = 0;   // e.g. the pod model's header slot
    int material = -1; // its own material the source animates (the pods' smoke), -1 = none
    // A part inside another (an engine's flame or spinning ring): its parent's part, and the
    // fixed transforms between that part's frame and its own (source space, rows A, B, C, T).
    // Its placement is then its own (local) transform, these, and its parent's placement.
    int parentPart = -1;
    std::array<float, 12> above{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    // Or one of the game's mesh groups, wherever the game draws it (object and part unused): its
    // model, its node in that model's data, and which of the copies made of it.
    int genericModel = -1;
    uint32_t genericNode = 0;
    int genericCopy = 0;
    int cableSlot = -1; // a pod's cable (its header slot less 10): bent every frame (MeshScene::cables)
};

// A texture flipbook (the binder's beam, screens): the material shows frames[k] from times[k] on,
// over and over every duration seconds (texel offset, width, height of each frame).
struct MeshFlipbook {
    uint32_t material = 0;
    float duration = 1.0f;
    std::vector<float> times;
    std::vector<std::array<uint32_t, 3>> frames;
    // One of the game's other models' (the game says which frame it shows: model, its material
    // in the model's data, each frame's texture record there); else played by time (the track's).
    int model = -1;
    uint32_t fileMaterial = 0;
    std::vector<uint32_t> frameRecords;
    int shown = -1; // the frame the game shows, -1 = not known yet
    std::vector<uint32_t> frameMaps; // each frame's maps (MeshMaterial::mapOffset), set by applyMaterials
};

// A track's mesh group the game places itself (Swe1rBridge::trackGroups): the animated node it
// moves with (an index in MeshScene::animatedNodes) and the static chain from that node down to it
// (source space): the game adds it with that chain, then the node's transform.
struct MeshGameGroup {
    int animated = -1;
    std::array<float, 12> below{};
};

// An animated node's transform as the game has it (from a group of it the game drew), when known.
struct MeshNodePlace {
    bool known = false;
    std::array<float, 12> world{};
};

// A piece of the sky that moves on its own (an asteroid belt turning): its mesh group node and its
// chain at rest from the model's root (source space).
struct MeshSkyPiece {
    uint32_t node = 0;
    std::array<float, 12> rest{};
};
constexpr uint32_t MeshSkyPieces = 4; // (keep in sync with SKY_PIECES in common.slang)

struct MeshUvTrack {
    uint32_t material = 0;
    int axis = 0; // 0 = u, 1 = v
    int track = -1;
};

// A vertex moved by one of the groups (a character's joints: a mesh stitched to the bone next to
// it): scene.vertices[vertex] is placed every frame from its rest position (that group's frame).
struct MeshSkinVertex {
    uint32_t vertex = 0, group = 0;
    uint32_t other = 0; // its mesh's other group (bone or own): put away, the whole mesh goes with it
    float rest[3]{};
    uint32_t restSmooth = 0; // its smooth normal in that frame (as MeshVertex::smooth), turned with it every frame
};

// A pod's cable: skin vertices (scene.skin[skinFirst, skinFirst + count)) of its own group whose
// rest positions are set every frame for its bend (the game's, 0x481c30): straight + bend * perBend
// (3 floats a vertex each); builtBend when the game's is not known (the menus).
struct MeshCable {
    uint32_t group = 0;
    uint32_t skinFirst = 0, count = 0;
    float builtBend = 0.0f;
    std::vector<float> straight, perBend;
};

struct MeshScene {
    std::vector<MeshVertex> vertices;
    std::vector<uint32_t> indices;           // 3 per triangle: the opaque ones first, then the cutouts
                                             // and translucent ones (both alpha-tested by the shaders)
    std::vector<uint32_t> triangleMaterials; // per triangle, same order (grouped: see MeshGroup)
    std::vector<MeshMaterial> materials;
    std::vector<int> materialTextures; // per material, the texture it was made from (-1 = none)
    std::set<int> podTextures; // the textures on its podracers (pods and cockpits)
    // Per material, the use (mesh group, "model:node") it was made for when that use has settings of
    // its own over its texture's (else ""); per triangle, its use (an index in useNames, 0 = none).
    std::vector<std::string> materialUses;
    std::vector<std::string> useNames;
    std::vector<uint32_t> triangleUses;
    std::vector<uint32_t> texels; // RGBA8 sRGB, row by row
    std::vector<uint32_t> mapTexels; // the materials' maps (MeshMaterial::mapOffset), RGBA8
    // Where each texture's maps are in mapTexels: (texture, its texels' offset, the use with settings
    // of its own or "") -> the first map.
    std::map<std::tuple<int, uint32_t, std::string>, uint32_t> mapsAt;
    float boundsMin[3]{}, boundsMax[3]{};
    // Points where the source draws a light flare (a camera-facing sprite), scene space.
    std::vector<std::array<float, 3>> flares;
    // The game's fog on the track (for the classic picture): its colour (0xRRGGBB), where it starts and where it is
    // whole (the game's units of distance), as the game draws with it; gameFogEnd 0 = none.
    uint32_t gameFogColour = 0;
    float gameFogStart = 0.0f, gameFogEnd = 0.0f;
    // The skinned group (0 = none): its vertices (contiguous, from skin[0].vertex) placed every
    // frame from the groups in skin, in scene space (the group's own transform is the identity).
    std::vector<MeshFlipbook> flipbooks;
    uint32_t skinGroup = 0;
    // The game's other models' materials: (model, its material's offset in that model's data) -> the
    // scene's material, animated every frame as the game animates them.
    std::map<std::pair<int, uint32_t>, uint32_t> gameMaterials;
    // Meshes the game may draw with another model's material (a destroyed pod's debris takes the
    // pod's: Swe1rBridge::materials): (model, the mesh's offset in its data) -> the scene's material,
    // their own, made each frame the look of the material the game says.
    std::map<std::pair<int, uint32_t>, uint32_t> gameMeshMaterials;
    std::vector<MeshSkinVertex> skin;
    std::vector<MeshCable> cables;
    // Heat haze behind the start pod's engines (it has no live exhaust): a, b, radius (scene space).
    std::vector<std::array<float, 7>> heatSegments;
    // Where a view of the start can look from and at (scene space), when the source has one.
    bool hasStartView = false;
    float startEye[3]{}, startTarget[3]{};
    // Views along the lap (the track's spline split equally: 0, 1/4, 1/2, 3/4 of its length), each from where the
    // chase camera would be, looking along the race: eye xyz, target xyz (scene space). The smoke test's.
    std::vector<std::array<float, 6>> lapViews;
    std::vector<std::array<float, 6>> lapLine; // the same, 64 of them (the control channel's lap)
    std::vector<std::array<float, 3>> raceLine; // the spline itself, 1024 places evenly along the lap (its "lapline")
    // The scene's own sky (none when skyWidth is 0), as one float buffer (gMeshSky):
    //   [0..3]      width, height, total sampling weight, the dome's triangles
    //   then        per texel (row by row, v = 0 straight up): linear r, g, b, sampling weight
    //               (luminance * sin(theta))
    //   then        per row, the cumulative distribution over its columns (width floats, last = 1)
    //   then        the cumulative distribution over rows (height floats, last = 1)
    //   then        the dome itself ([3] triangles): per triangle 3 x (position xyz, uv, colour bits),
    //               then its material (bits), then its piece (1 + an index in skyPieces, 0 = still):
    //               20 floats
    // u = (atan2(z, x) + pi) / (2 pi), v = acos(y) / pi.
    uint32_t skyWidth = 0, skyHeight = 0;
    std::vector<float> skyTable;
    uint32_t skyDomeTriangles = 0; // what it was baked from
    // Its pieces that move (the game turns them), and a still one's node (the dome's) and chain at
    // rest: what the game adds it with tells where it has put the sky this frame.
    std::vector<MeshSkyPiece> skyPieces;
    uint32_t skyAnchorNode = 0;
    // A piece where the game has it (its transform and the still one's, from trackGroups): scene
    // space, from where it is now to where it is at rest (3x4, row-major).
    std::array<float, 12> skyPieceMotion(size_t piece, const float* now, const float* anchorNow) const;
    // Where the sky is brightest (unit direction, above the horizon) and how much brighter
    // than average it is there: a hint where its sun would be.
    float skyBrightest[3] = {0.0f, 1.0f, 0.0f};
    float skyBrightestContrast = 0.0f;

    // The glowing triangles, for next-event estimation: each with its share of the light
    // (area * its material's emissionAverage) as a cumulative distribution (last = 1).
    std::vector<uint32_t> lightTriangles;
    std::vector<float> lightCdf;
    float lightPower = 0.0f; // the sum of the weights

    // Animation (see MeshGroup). Source space -> scene space: p_scene = sourceScale * sourceAxes * p + sourceShift
    // (sourceAxes column-major 3x3, a rotation).
    std::vector<MeshGroup> groups{MeshGroup{}};
    std::vector<MeshAnimatedNode> animatedNodes;
    std::vector<MeshTrack> tracks;
    std::vector<MeshUvTrack> uvTracks;
    std::vector<MeshPlacedGroup> placedGroups; // their transforms come from groupTransform()
    std::map<uint32_t, MeshGameGroup> gameGroups; // by node: the track's groups below animated nodes
    // The track's nodes the game can take away during a race (a trigger's target: a rock broken, a
    // shortcut opened) -> their animated node (a group of their own): put away while the game has
    // them taken away (Swe1rBridge::removedNodes).
    std::map<uint32_t, uint32_t> removableNodes;
    // Where a game group's animated node is (source space), from the transform the game added it with.
    std::array<float, 12> gameNodeWorld(const MeshGameGroup& g, const float* transform) const;
    // Per group, its glowing triangles when it is a placed group (they move: the renderer gets
    // them every frame with their current share, see Renderer::setMeshMovingLights).
    std::vector<std::vector<uint32_t>> movingLights;
    float sourceAxes[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    float sourceScale = 1.0f;
    float sourceShift[3]{};
    bool animated() const { return !animatedNodes.empty() || !uvTracks.empty() || !placedGroups.empty() || !flipbooks.empty(); }
    // A group's instance transform for a source-space placement w (12 floats, rows A, B, C, T),
    // its vertices being stored as s * Axes * p.
    std::array<float, 12> groupTransform(const std::array<float, 12>& w) const;

    // At time t (seconds): each group's transform into scene space (3x4, row-major, as
    // VkTransformMatrixKHR; group 0 is the identity) and the scrolling materials' offsets. game:
    // per animated node, where the game has it, when known (else its keys at t).
    void animate(float t, std::vector<std::array<float, 12>>& groupTransforms, const std::vector<MeshNodePlace>* game = nullptr);
    // The scene-space position of a vertex of a group under a transform from animate().
    static std::array<float, 3> place(const std::array<float, 12>& m, const float p[3]) {
        return {m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3], m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
                m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]};
    }
    uint32_t groupOf(uint32_t triangle) const {
        for (uint32_t g = 0; g < groups.size(); ++g)
            if (triangle >= groups[g].firstTriangle && triangle < groups[g].firstTriangle + groups[g].triangleCount()) return g;
        return 0;
    }

    // Every material's maps and finish from its texture's entry in the table (the defaults when it
    // has none), then the light list.
    void applyMaterials(const MaterialTable& table, const UseTable& uses);
    // One texture's only (an edit): its maps written again in place, its materials and the light
    // list updated. Returns the range of mapTexels written (first, count; count 0 = none).
    std::pair<uint32_t, uint32_t> applyMaterial(int texture, const MaterialParams& params, const UseOverrides* uses,
                                                bool lights = true);
    // The light list (lightTriangles, lightCdf, movingLights) from the materials' emissionAverage.
    void buildLights();
    // The use a material was made for (its settings over its texture's), "" when none.
    const std::string& useOf(size_t material) const {
        static const std::string none;
        return material < materialUses.size() ? materialUses[material] : none;
    }
    // Texels per map of a material (1 untextured).
    static uint32_t mapSize(const MeshMaterial& m) {
        return (m.flags & MeshTextured) && m.width && m.height ? m.width * m.height : 1u;
    }

    float triangleArea(uint32_t t) const {
        const float* a = vertices[indices[t * 3]].position;
        const float* b = vertices[indices[t * 3 + 1]].position;
        const float* c = vertices[indices[t * 3 + 2]].position;
        float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        float x = e1[1] * e2[2] - e1[2] * e2[1], y = e1[2] * e2[0] - e1[0] * e2[2], z = e1[0] * e2[1] - e1[1] * e2[0];
        return 0.5f * std::sqrt(x * x + y * y + z * z);
    }

    bool empty() const { return indices.empty(); }
    uint32_t triangleCount() const { return uint32_t(indices.size() / 3); }
};

// Segment queries against a scene's static opaque triangles, on the CPU through a uniform
// grid: enough for a few tests a frame (whether a light flare is hidden, as the game's own
// depth test decides).
class MeshOccluder {
public:
    // The static group's opaque triangles, but those of materials made from skipTexture.
    void build(const MeshScene& scene, int skipTexture);
    bool blocked(const float from[3], const float to[3]) const;
    bool empty() const { return triangles_.empty(); }

private:
    float min_[3]{}, cell_ = 1.0f;
    int dim_[3]{};
    std::vector<uint32_t> cellStart_, cellTriangles_;
    std::vector<std::array<float, 9>> triangles_;
};

