#pragma once

#include "mesh_scene.h"

#include <map>
#include <set>
#include <utility>
#include <string>
#include <vector>

// Star Wars Episode I Racer levels, read straight from the game's install
// (data/lev01/out_modelblock.bin and out_textureblock.bin); nothing of the game ships
// with EP1ReTraced. The formats are described where they are read, in swe1r.cpp.
namespace swe1r {

// The usual Steam location of the level files.
std::string defaultDataDir();

// The pseudo texture of the light streaks (the 'LStr' points of a track's Data section, where
// the game draws a light flare): small glowing shapes, tuned like a texture in the material table.
constexpr int LightStreakTexture = -2;
// The pods' exhaust smoke (texture 118 on the billboards in header slots 69 and 70): tuned like a
// texture of its own (the engines' fire is their textures 116 and 117).
constexpr int PodExhaustTexture = -3;

// Model indices of the tracks ('Trak' models) in the model block.
std::vector<int> trackModels(const std::string& dataDir);
// The textures (texture block numbers) each of these models' meshes use, every node walked (all
// the game may show of it: every zone of a track, every part of a pod). One read of the file.
std::map<int, std::set<int>> modelTextures(const std::string& dataDir, const std::vector<int>& models);
// The race a track model is used for, or nullptr when it is not a known track.
const char* trackName(int model);

// How the light streaks look: the colour of the game's flare sprites (out_spriteblock.bin; the
// game draws sprites 127 and 128 on top of each other at each, set up at 0x4645a5 in the exe)
// unless a colour is given, and the size of the glowing shape (game units). Their brightness is
// the LightStreakTexture entry of the material table. Part of a track's look (data/swe1r_looks.txt).
struct LightStreakLook {
    int sprite = 127;
    int sprite2 = 128; // -1 = none
    float radius = 6.0f;
    bool customColor = false;
    float color[3] = {1.0f, 1.0f, 1.0f}; // sRGB 0..1
};

// A sprite of out_spriteblock.bin as RGBA8 (sRGB, rows top to bottom). False when missing.
bool loadSprite(const std::string& dataDir, int index, uint32_t& width, uint32_t& height, std::vector<uint32_t>& rgba);
int spriteCount(const std::string& dataDir);
// Its alpha-weighted mean colour, scaled so the brightest channel is 1 (sRGB).
bool spriteColor(const std::string& dataDir, int index, float rgb[3]);

// The game's track table (g_aTrackInfos, 25 x 12 bytes at 0x4bfee8 in SWEP1RCR.EXE's .data,
// which is not encrypted on disk): read from the user's exe, never shipped.
struct TrackInfo {
    int model = -1;            // its model in out_modelblock.bin
    int spline = -1;           // its spline in out_splineblock.bin
    int planetTrackNumber = 0; // 0..3: which of its planet's tracks it is
    int planet = 0;            // 0 Tatooine, 1 Ando Prime, 2 Aquilaris, 3 Ord Ibanna, 4 Baroo,
                               // 5 Mon Gazza, 6 Oovo IV, 7 Malastare
};
// The exe next to the data (dataDir is its data/lev01). Empty when it cannot be read.
std::vector<TrackInfo> readTrackTable(const std::string& dataDir);
// The entry for a track model, or nullptr.
const TrackInfo* findTrack(const std::vector<TrackInfo>& tracks, int model);

// The game's sun for a track: the glow sprite it draws (SetSunSprite, 0x42c2e0) at a fixed
// direction from the camera, set per planet in the race HUD setup (0x4641c9..0x4643c3 in the
// exe; Mon Gazza and Malastare have none, Tatooine a second one). Values transcribed from that
// code (they are instruction immediates, not data).
struct GameSun {
    float direction[3]; // game space (Z up), not normalised
    float size;         // the sprite's scale
    uint8_t rgba[4];
    int sprite;         // out_spriteblock.bin
};
std::vector<GameSun> gameSuns(int planet, int planetTrackNumber);

// A racer, from the game's tables in its exe (swrRacer_PodData, 23 x 0x34 at 0x4c2700, and
// swrRacer_PodVisualData, 23 x 0x6c at 0x4c7088): read from the user's exe, never shipped.
struct RacerInfo {
    int id = -1;
    int podModel = -1;     // its 'Podd' model in out_modelblock.bin: the pod's parts
    int cockpitModel = -1; // its 'MAlt' model: the detailed cockpit and pilot
    int farModel = -1;     // its one-piece body seen from afar (a 'Part' model)
    std::string name;
    // Where its parts go (game units, pod space: +y forward, +z up): [0..2] the cockpit,
    // [3..5] the right engine (the left one mirrored), [9..11] and [12..14] the ends of the
    // cables on the cockpit and on the engines; the rest is camera and animation data.
    float layout[27] = {};
};
std::vector<RacerInfo> readRacers(const std::string& dataDir);

// The front ends of a racer's pod, for its headlights: [0] and [1] its right and left engine's (each in its engine's
// own frame, header slots 1 and 2: +y forward), [2] the whole pod's (pod space); valid when there is one.
struct PodNose {
    bool valid = false;
    std::array<float, 3> at{0.0f, 0.0f, 0.0f}; // the middle of its foremost part, y its very front
    std::vector<uint32_t> nodes; // its mesh groups in the pod's model (an engine's: the two may share them, one mirrored)
};
std::array<PodNose, 3> podNoses(const std::string& dataDir, const RacerInfo& racer);

// The pods' energy binder: its beam and glow, drawn by the game as blended cards (model 146).
constexpr int BinderModel = 146;
// The engines' fire and smoke puffs (model 147): one material the game draws each copy with a grey
// of its own (bright fire to near-black smoke, a damaged engine's trail) and an opacity; each copy
// here has a material of its own, tinted every frame with its copy's (MeshPlacedGroup::material).
constexpr int EngineFireModel = 147;
// A destroyed pod's debris (fx_podasx_part): the game draws its pieces with the pod's own materials
// (MeshScene::gameMeshMaterials).
constexpr int PodDebrisModel = 318;
constexpr int PodDebrisModel2 = 251; // (drawn as many at a time as the other)
constexpr int RockShardModel = 314;
// The binder's halo: a card (texture 1411, a soft pink-white oval) the game blends over the beam as a
// faint haze; it stays the game's even when the beam is path traced (lit by the beam, it would show
// as a white disc).
constexpr int BinderHaloTexture = 1411;
struct LoadOptions {
    float scale = 0.05f;     // game units -> scene units (metres)
    bool traceBinder = true; // the binder's beam path traced (else the game's, like other cards)
    const RacerInfo* pod = nullptr; // a podracer to put at the start of the track (its spline's first point)
    // The running game's pods, in its order: each one's parts become groups placed every frame
    // (MeshScene::placedGroups: object = its index here, part = the pod model's header slot).
    std::vector<const RacerInfo*> livePods;
    // The running game's pods again, each assembled whole as in the hangar (its detailed parts at their places,
    // pod space): one group each (object = its index here, part = AssembledPodPart), placed on the pod while the
    // game shows only its far body (the other racers: always), instead of that low-detail stand-in.
    std::vector<const RacerInfo*> assembledPods;
    LightStreakLook lightStreaks;
    // The game sets up its light flares (0x46458b in the exe) on every planet but Ando Prime,
    // where only its fourth track (Ando Prime Centrum) gets them; the other Ando Prime tracks
    // list none anyway. true adds them whatever the track.
    bool allLightStreaks = false;
    const TrackInfo* track = nullptr; // the model's entry in the track table, if it is a track
    float center[3] = {128.0f, 0.0f, 128.0f}; // the model's footprint is centred on x/z here,
                                              // and its lowest point put at y
    // Mesh groups of the game's other models, placed every frame where the game draws them
    // (MeshScene::placedGroups with genericModel set): each with this many copies.
    struct GenericGroup {
        int model = -1;
        uint32_t node = 0; // the mesh group node's offset in the model's data
        int copies = 1;
    };
    std::vector<GenericGroup> generic;
    // Filled in: those of them left to the game, effects drawn only blended (a pod's exhaust
    // smoke and fire, the binder's beam, flashes), which path tracing would show as plain
    // see-through surfaces: model and node.
    std::set<std::pair<int, uint32_t>>* effectGroups = nullptr;
    // Textures that glow (the material table): a blended group with one of them is no effect but
    // a light (the engines' fire), drawn here.
    const MaterialTable* glowing = nullptr;
    // And their uses' own settings (a mesh group's, over its texture's): a mesh with one gets a
    // material of its own (MeshScene::materialUses).
    const UseTable* uses = nullptr;
};

// MeshPlacedGroup::part of a pod assembled whole (LoadOptions::assembledPods).
constexpr int AssembledPodPart = -2;

// Each model's kind ('Trak', 'Podd', 'MAlt', 'Modl', 'Part', ...), by index.
std::vector<std::string> modelKinds(const std::string& dataDir);

// Loads one model of the model block as a mesh scene. Returns false with a message on error.
// Every mesh group node (its offset in the model's data) of a model, sorted.
std::vector<uint32_t> meshGroupNodes(const std::string& dataDir, int model);
// Each mesh group node under the model's root with its rest placement (the transforms above it;
// rows A, B, C, T, game space).
std::map<uint32_t, std::array<float, 12>> meshGroupRestPlaces(const std::string& dataDir, int model);
// loadModel's model for a scene of the game's other models alone (LoadOptions::generic), no track.
constexpr int NoTrack = -1;
bool loadModel(const std::string& dataDir, int modelIndex, const LoadOptions& options, MeshScene& scene,
               std::string& error);


} // namespace swe1r
