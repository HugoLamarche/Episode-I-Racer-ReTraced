/* The link with the running game: a block of shared memory the EP1ReTraced probe (a dinput.dll
 * proxy inside the 32-bit game) fills from the game's own state every frame, and EP1ReTraced reads.
 * Plain C, only 4-byte fields: the layout is the same in both processes.
 *
 * Writing: sequence goes odd, the fields are written, sequence goes even again. A reader
 * copies the block and keeps the copy only if sequence was even and unchanged around it. */
#ifndef SWE1R_BRIDGE_H
#define SWE1R_BRIDGE_H

#include <stdint.h>

#define SWE1R_BRIDGE_NAME "Local\\EP1ReTraced_Bridge"
#define SWE1R_BRIDGE_MAGIC 0x52425753u /* "SWBR" */
#define SWE1R_BRIDGE_VERSION 19u
#define SWE1R_BRIDGE_MAX_PODS 20
#define SWE1R_BRIDGE_POD_PARTS 75
#define SWE1R_BRIDGE_LOADED_MODELS 64
#define SWE1R_BRIDGE_MAX_INSTANCES 4096
#define SWE1R_BRIDGE_MODEL_MASK_WORDS 16 /* model ids 0..511 */
#define SWE1R_BRIDGE_MAX_KEPT 256
#define SWE1R_BRIDGE_MAX_MATERIALS 1024
#define SWE1R_BRIDGE_MAX_TRACK_GROUPS 2048
#define SWE1R_BRIDGE_MAX_REMOVED 200 /* the game's triggers: up to 200 */

#define SWE1R_BRIDGE_POD_LOCAL 2u     /* flags: the local player's (none in older recordings) */
#define SWE1R_BRIDGE_POD_PARTS_SET 1u /* flags: it has its parts (else only a far, one-piece body) */

typedef struct Swe1rBridgePod {
    int32_t podModel; /* its pod model in out_modelblock.bin (the loaded model holding its part list,
                       * swrRace +0x344), -1 = not known */
    uint32_t flags;   /* SWE1R_BRIDGE_POD_PARTS_SET, _POD_LOCAL; bits 8..31: its LOD distance (+0x1998; the game
                       * shows the far body from 101) */
    /* Its exhaust smoke (the quads of header slots 69, 70; right, left), animated by the race code
     * (0x471760) through their material: its texture scroll (material +4, +6, in vertex uv units)
     * and colour (its shader's primitive colour, +0x22, RGBA; alpha its opacity). */
    int16_t smokeUv[2][2];
    uint8_t smokeColor[2][4];
    /* (podModel: from the part list, else the far body node +0x348, else the detail selector +0x34c.)
     * Its transform (swrRace +0x20) and its parts' (the 75 matrices from +0x350, index-aligned
     * with the pod model's header): rdMatrix44, rows x, y (forward), z (up), position. */
    float transform[16];
    float parts[SWE1R_BRIDGE_POD_PARTS][16];
} Swe1rBridgePod;

/* Swe1rBridgeInstance::node with this bit: a mesh group the game made outside any model (a copy:
 * debris, effects), known by its first mesh instead, whose offset the rest is. */
#define SWE1R_BRIDGE_NODE_BY_MESH 0x80000000u

/* The game's viewports (swrViewport_array, 0xdfb040, 0x16c each): the race shows in [1]; the
 * menus' 3D (pods, characters, the shop's parts) in one of them. */
#define SWE1R_BRIDGE_VIEWPORTS 4
typedef struct Swe1rBridgeViewport {
    uint32_t flags;           /* +0 */
    int32_t rect[4];          /* +0x20: x1, y1, x2, y2 in pixels */
    float camera[16];         /* +0x70: rows right, forward, up, position (game space, z up) */
    float fovDegrees;         /* +0x134 */
    float aspectRatio;        /* +0x138 */
    int32_t rootModel;        /* the model its scene root (+0x168) is in, -1 = none known */
    uint32_t nodeFlags[2];    /* +0x15c, +0x160: what of the scene it shows */
} Swe1rBridgeViewport;

typedef struct Swe1rBridgeInstance {
    int32_t model;
    uint32_t node;
    float transform[12];
} Swe1rBridgeInstance;

typedef struct Swe1rBridgeTrackGroup {
    uint32_t node;
    float transform[12];
} Swe1rBridgeTrackGroup;

typedef struct Swe1rBridgeGroup {
    int32_t model;
    uint32_t node;
} Swe1rBridgeGroup;

typedef struct Swe1rBridge {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t sequence;
    uint32_t frame;           /* counts the game's frames (EndScene) */
    uint32_t racing;          /* 1 while a race is set up (its judge object exists) */
    int32_t planet;           /* the judge's planetId (+0x1ac) */
    int32_t planetTrackNumber; /* and planet_track_number (+0x1c0): with the track table, the track */
    /* The camera: swrViewport_array[1] (0xdfb040 + 0x16c), the main race view. Its model
     * matrix (+0x70): rows right, forward, up, position, in game space (z up). */
    float camera[16];
    float fovDegrees;         /* +0x134: the horizontal angle once the aspect is applied (0x482f10) */
    float aspectRatio;        /* +0x138 */
    int32_t viewport[4];      /* +0x20: x1, y1, x2, y2 in pixels */
    float nearClip, farClip;  /* +0x140, +0x144 */
    /* EP1ReTraced -> game: EP1ReTraced draws the track and the pods itself, so the game leaves them out
     * (the probe skips their mesh groups as the engine adds them to its scene, 0x44ca00 and
     * 0x44ceb0) and draws only the rest: effects, sprites, the HUD. A heartbeat: EP1ReTraced writes
     * GetTickCount() (made odd, never 0) every frame; the game obeys it only while it is under a
     * second old, so an EP1ReTraced that quits or crashes gives the game its world back. 0 = no. */
    uint32_t replaceWorld;
    /* EP1ReTraced -> game, the same kind of heartbeat: EP1ReTraced is there and follows the game, so the
     * game plays from EP1ReTraced's window (its input keeps coming while EP1ReTraced has the focus, and it
     * does not hear that it lost the focus). */
    uint32_t playFromTracer;
    /* EP1ReTraced -> game, a heartbeat too: EP1ReTraced flies its camera about, so the game's keyboard
     * reads as nothing pressed (and its other devices as they were) and the pod does not move.
     * Whenever EP1ReTraced is there (playFromTracer), F1 and F3 are EP1ReTraced's: the game never sees them. */
    uint32_t gameInputHeld;
    /* EP1ReTraced -> game, a heartbeat too: EP1ReTraced shows the game's own picture (menus, anything but
     * the race it renders), so the probe copies each finished frame into the frame block. */
    uint32_t wantFrames;
    /* EP1ReTraced -> game: where EP1ReTraced shows the picture on the screens (its client area, physical
     * pixels: x, y, width, height; 0 width = none). The probe maps the game's cursor between it
     * and the game's own window (GetCursorPos / SetCursorPos, mouse messages), so the two windows
     * need not line up. */
    int32_t tracerArea[4];
    /* EP1ReTraced -> game: EP1ReTraced's window (an HWND): while EP1ReTraced is there the probe hands it the
     * focus back whenever the game's window takes it (the game maximises its window when it is
     * activated, 0x423ae0, and the wrapper may bring it forward). */
    uint32_t tracerWindow;
    /* Game -> EP1ReTraced, the last frame: mesh groups the engine added, and those left out. */
    uint32_t meshGroupsDrawn, meshGroupsSkipped;
    /* The models loaded since the race began (swrModel_LoadFromId, 0x448780), oldest first. */
    uint32_t loadedModelCount;
    int32_t loadedModels[SWE1R_BRIDGE_LOADED_MODELS];
    uint32_t podCount;        /* the 'Test' objects: the pods in the race */
    Swe1rBridgePod pods[SWE1R_BRIDGE_MAX_PODS];
    /* Game -> EP1ReTraced, the last frame: every mesh group the engine added to its scene (0x44ca00,
     * 0x44ceb0), whatever its model: its model, the mesh group node's offset in that model's data
     * (the same in the file: the game loads a model and fixes its pointers in place) and the world
     * transform it was added with (the top of the engine's matrix stack: rows A, B, C, T, game
     * space). EP1ReTraced can draw any of them where the game does. */
    uint32_t instanceCount;
    Swe1rBridgeInstance instances[SWE1R_BRIDGE_MAX_INSTANCES];
    /* EP1ReTraced -> game: the models EP1ReTraced draws from that list (bit id % 32 of word id / 32): the game
     * leaves their mesh groups out too, while EP1ReTraced replaces its world (replaceWorld). */
    uint32_t drawnModels[SWE1R_BRIDGE_MODEL_MASK_WORDS];
    /* EP1ReTraced -> game: mesh groups of those models the game still draws (effects drawn only
     * blended: a pod's exhaust smoke and fire, the binder's beam). Written with keptCount 0 while
     * changing. */
    volatile uint32_t keptCount;
    Swe1rBridgeGroup kept[SWE1R_BRIDGE_MAX_KEPT];
    Swe1rBridgeViewport viewports[SWE1R_BRIDGE_VIEWPORTS];
    /* EP1ReTraced -> game: how much of each sun EP1ReTraced's track covers, as the game measures it itself
     * from its depth buffer (0x42bea0: covered pixels of an 8 x 8 block round it, 0xe9a3c0; 50 or
     * more hides the sun and its flares): the game's track is EP1ReTraced's, so it measures nothing.
     * sunCoverBeat: a heartbeat; -1 = not known. */
    uint32_t sunCoverBeat;
    int32_t sunCover[2];
    /* Game -> EP1ReTraced, every frame: the materials of the mesh groups it drew (its other models), as
     * it has them now: its model, the material's offset in its data, its texture scroll (+4, +6,
     * vertex uv units) and its shader's primitive colour (+0x22, RGBA). The game animates some of
     * them (the binder's beam, the smoke, screens).
     * A mesh drawn with another model's material (a destroyed pod's debris, model 318, takes the
     * pod's): material is the mesh's offset in its own model | SWE1R_BRIDGE_NODE_BY_MESH, uv[0] the
     * model the material is in, texture the material's offset there (uv[1] 0); color as above. */
    uint32_t materialCount;
    struct {
        int32_t model;
        uint32_t material;
        int16_t uv[2];
        uint8_t color[4];
        uint32_t texture; /* its texture record now (+8: the game's flipbooks switch it), offset in the data */
    } materials[SWE1R_BRIDGE_MAX_MATERIALS];
    /* Game -> EP1ReTraced, every frame: each pod's turn rate (swrRace +0x1ec, as pods[]), which bends
     * its cables in a turn (0x481c30). In the place of a list of meshes the game rewrites, never
     * filled (the captures of this version before it have 0 here: no turn). */
    float podTurnRates[SWE1R_BRIDGE_MAX_PODS];
    /* Game -> EP1ReTraced, every frame: the track's pieces the game has taken away, their nodes' offsets
     * in the track's data: its triggers' targets (swrObjTrig_TriggerDescriptionArray, 0xe25ac0) whose
     * visible bit (node +4, 0x2) is cleared: a rock, ice or tree broken, a shortcut opened (the tent's,
     * an earthquake's). (Also in the place of the old list: older captures have none.) */
    uint32_t removedNodeCount;
    uint32_t removedNodes[SWE1R_BRIDGE_MAX_REMOVED];
    uint32_t unused[16642 - SWE1R_BRIDGE_MAX_PODS - 1 - SWE1R_BRIDGE_MAX_REMOVED]; /* always 0 */
    /* Game -> EP1ReTraced, the last frame: the track's own mesh groups the engine added (those it did
     * not cull; its sky's too), in its order: the node's offset in the track's data and the world
     * transform it was added with (as instances): where the game's animation has them now. */
    uint32_t trackGroupCount;
    Swe1rBridgeTrackGroup trackGroups[SWE1R_BRIDGE_MAX_TRACK_GROUPS];
} Swe1rBridge;

/* The game's finished frames (its back buffer just before it is shown), in a block of their own:
 * written only while EP1ReTraced asks for them (wantFrames). Same sequence rule as the bridge. */
#define SWE1R_FRAME_NAME "Local\\EP1ReTraced_Frame"
#define SWE1R_FRAME_MAX_BYTES (3840u * 2160u * 4u)

typedef struct Swe1rFrame {
    volatile uint32_t sequence;
    uint32_t frame;           /* counts the frames copied */
    uint32_t width, height;
    uint32_t pitch;           /* bytes per row in pixels[] */
    uint32_t bitsPerPixel;    /* 16 or 32 */
    uint32_t redMask, greenMask, blueMask;
    uint32_t pad[7];
    uint8_t pixels[SWE1R_FRAME_MAX_BYTES];
} Swe1rFrame;

/* The same size in the 32-bit DLL and in 64-bit EP1ReTraced (no pointers, size_t or padding that
 * differs): a change that breaks this fails to build. After a change on purpose: the new size here
 * (both builds agree), and the version up. */
#ifdef __cplusplus
static_assert(sizeof(Swe1rBridgePod) == 4888, "Swe1rBridgePod: its layout changed (see above)");
static_assert(sizeof(Swe1rBridgeViewport) == 104, "Swe1rBridgeViewport: its layout changed (see above)");
static_assert(sizeof(Swe1rBridgeInstance) == 56, "Swe1rBridgeInstance: its layout changed (see above)");
static_assert(sizeof(Swe1rBridgeTrackGroup) == 52, "Swe1rBridgeTrackGroup: its layout changed (see above)");
static_assert(sizeof(Swe1rBridgeGroup) == 8, "Swe1rBridgeGroup: its layout changed (see above)");
static_assert(sizeof(Swe1rBridge) == 523668, "Swe1rBridge: its layout changed (see above)");
#endif

#endif
