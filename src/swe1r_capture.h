/* A recording of a session in the game (EP1ReTraced ddraw.dll, Alt+L in the game): what EP1ReTraced follows
 * frame by frame (the bridge, the picture block's input) and tags, so EP1ReTraced can play it again
 * without the game (--swe1r-replay). ep1-retraced\captures\YYYYMMDD-HHMMSS.swcap next to the game.
 *
 * The file: a Swe1rCaptureHeader, then chunks, each a Swe1rCaptureChunk and its payload, in the
 * order they happened (no index: a reader walks the chunk headers). A FRAME chunk: a
 * Swe1rCaptureFrame, its key events (uint32_t each, as Swe1rPicture::keys), then the bridge
 * compressed (Windows Compression API, XPRESS_HUFF): the whole Swe1rBridge on a key frame, else
 * its bytes XOR the previous frame's. A TAG chunk: a Swe1rCaptureTag, from the frame it is in.
 * Plain C, fixed-size fields: written by the 32-bit DLL, read by the 64-bit EP1ReTraced. */
#ifndef SWE1R_CAPTURE_H
#define SWE1R_CAPTURE_H

#include <stdint.h>

#define SWE1R_CAPTURE_MAGIC 0x50435753u /* "SWCP" */
#define SWE1R_CAPTURE_VERSION 2u
#define SWE1R_CAPTURE_KEY_INTERVAL 120 /* a key frame every so many frames */

#define SWE1R_CAPTURE_FRAME 0x4d415246u /* "FRAM" */
#define SWE1R_CAPTURE_TAG 0x20474154u   /* "TAG " */
#define SWE1R_CAPTURE_CAMERA 0x524d4143u /* "CAMR": photo mode's camera (Swe1rCaptureCamera), before its FRAME */

#define SWE1R_CAPTURE_KEYFRAME 1u /* Swe1rCaptureFrame::flags: the bridge whole, not XOR the last */
#define SWE1R_CAPTURE_PHOTO 2u    /* in photo mode (the game stands still) */
#define SWE1R_CAPTURE_MENU 4u     /* EP1ReTraced's menu open */

typedef struct Swe1rCaptureHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t bridgeVersion;  /* SWE1R_BRIDGE_VERSION */
    uint32_t bridgeSize;     /* sizeof(Swe1rBridge) */
    uint32_t width, height;  /* the game's back buffer */
    uint64_t started;        /* FILETIME (UTC) */
    uint32_t modelBlockSize; /* data\lev01\out_modelblock.bin's size: the game data it was made with */
    uint32_t pad[7];
} Swe1rCaptureHeader;

typedef struct Swe1rCaptureChunk {
    uint32_t type;
    uint32_t size; /* of the payload that follows */
} Swe1rCaptureChunk;

/* The picture block's input as it was (Swe1rPicture), the key events since the last frame apart. */
typedef struct Swe1rCaptureInput {
    int32_t cursor[2];
    uint32_t buttons;
    int32_t wheel;
    int32_t mouseDelta[2];
    uint32_t keyCount;
    uint32_t pad;
} Swe1rCaptureInput;

typedef struct Swe1rCaptureFrame {
    uint32_t index;      /* counts the recording's frames from 0 */
    uint32_t flags;      /* SWE1R_CAPTURE_KEYFRAME, _PHOTO, _MENU */
    double time;         /* seconds since the recording began */
    uint32_t width, height;
    Swe1rCaptureInput input;
    uint32_t keyEvents;  /* key events (uint32_t) after this */
    uint32_t bridgeSize; /* the bridge's bytes once decompressed (bridgeSize of the header) */
    uint32_t packedSize; /* its compressed bytes, after the key events */
    uint32_t pad;
} Swe1rCaptureFrame;

typedef struct Swe1rCaptureTag {
    uint32_t frame;  /* the frame it marks (Swe1rCaptureFrame::index) */
    uint32_t manual; /* 1: Alt+T in the game, else found from the game's state */
    char name[40];   /* "mark3", "race:1.0", "intro", "race-start", "menu", "photo", "photo-end" */
} Swe1rCaptureTag;

/* Where EP1ReTraced's camera was in photo mode (Swe1rPicture::photoCamera), once for each new place it said. */
typedef struct Swe1rCaptureCamera {
    double time;    /* seconds since the recording began: when it was there (not when it was written) */
    uint32_t frame; /* the FRAME (Swe1rCaptureFrame::index) it came with */
    float eye[3], forward[3];
    float fov;      /* vertical, degrees */
} Swe1rCaptureCamera;

/* Version 2: the game's drawing too. A GFX chunk (before its FRAME): a Swe1rCaptureGfx, then that
 * frame's drawing commands compressed (XPRESS_HUFF): the DLL renderer's calls, each a uint32_t op
 * and its fields (below), the first a SNAPSHOT of every state. The pictures they use (textures,
 * the back buffer's pixels written by the CPU, CPU surfaces blitted) are BLOB chunks, each once,
 * before the first command that names it by its hash. While recording, a frame now and then
 * (SWE1R_CAPTURE_GFX_WORLD) is drawn by the game with its whole world and not shown: those make
 * the game's own picture without EP1ReTraced. In step with EP1ReTraced, every frame holds both instead
 * (SWE1R_CAPTURE_GFX_BOTH): SWE1R_OP_FOR says which picture the draws after it are for. */
#define SWE1R_CAPTURE_GFX 0x20584647u  /* "GFX " */
#define SWE1R_CAPTURE_BLOB 0x424f4c42u /* "BLOB" */

#define SWE1R_CAPTURE_GFX_WORLD 1u /* Swe1rCaptureGfx::flags: the game drew its own world (hidden) */
#define SWE1R_CAPTURE_GFX_BOTH 2u  /* both pictures' drawing (SWE1R_OP_FOR) */

typedef struct Swe1rCaptureGfx {
    uint32_t frame; /* the FRAME (Swe1rCaptureFrame::index) it belongs to */
    uint32_t flags; /* SWE1R_CAPTURE_GFX_WORLD */
    double time;    /* seconds since the recording began */
    uint32_t width, height; /* the back buffer */
    uint32_t rawSize, packedSize;
} Swe1rCaptureGfx;

#define SWE1R_BLOB_RGBA 1u   /* RGBA8 (a texture as the renderer has it: its colour key in alpha) */
#define SWE1R_BLOB_RGB565 2u /* 16-bit 565, rows of width * 2 bytes */

typedef struct Swe1rCaptureBlob {
    uint64_t hash; /* never 0 */
    uint32_t kind; /* SWE1R_BLOB_RGBA, SWE1R_BLOB_RGB565 */
    uint32_t width, height;
    uint32_t rawSize, packedSize; /* (packedSize == rawSize: stored as is) */
    uint32_t pad;
} Swe1rCaptureBlob;

/* The commands: an op, then its fields (all 4-byte words). */
enum {
    SWE1R_OP_SNAPSHOT = 1, /* uint32_t renderStates[256], stageStates[32] */
    SWE1R_OP_STATE = 2,    /* state, value */
    SWE1R_OP_STAGE = 3,    /* stage, type, value */
    SWE1R_OP_TEXTURE = 4,  /* uint64_t hash (0 = none), flags (1 its format has alpha, 2 a source colour key) */
    SWE1R_OP_VIEWPORT = 5, /* D3DVIEWPORT2 (44 bytes) */
    SWE1R_OP_DRAW = 6,     /* type, fvf, vertexCount, indexCount, the vertices (the FVF's size each), the
                            * indices (uint16_t, padded to 4 bytes) */
    SWE1R_OP_CLEAR = 7,    /* count, flags, colour, float z, count x D3DRECT */
    SWE1R_OP_FILL = 8,     /* has a rectangle, RECT, r, g, b */
    SWE1R_OP_WRITE = 9,    /* uint64_t hash (an RGB565 blob: the whole back buffer from the CPU), has a rectangle, RECT */
    SWE1R_OP_BLIT = 10,    /* uint64_t hash (an RGBA blob), RECT source, RECT destination */
    SWE1R_OP_FOR = 11      /* what follows is drawn for: 0 both pictures (as each frame begins), 1 the game's
                            * own, 2 the one with EP1ReTraced's (states, textures and viewports count for both) */
};

/* The same size in the 32-bit DLL and in 64-bit EP1ReTraced (no pointers, size_t or padding that
 * differs): a change that breaks this fails to build. After a change on purpose: the new size here
 * (both builds agree), and the version up. */
#ifdef __cplusplus
static_assert(sizeof(Swe1rCaptureHeader) == 64, "Swe1rCaptureHeader: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureChunk) == 8, "Swe1rCaptureChunk: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureInput) == 32, "Swe1rCaptureInput: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureFrame) == 72, "Swe1rCaptureFrame: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureTag) == 48, "Swe1rCaptureTag: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureGfx) == 32, "Swe1rCaptureGfx: its layout changed (see above)");
static_assert(sizeof(Swe1rCaptureBlob) == 32, "Swe1rCaptureBlob: its layout changed (see above)");
#endif

#endif
