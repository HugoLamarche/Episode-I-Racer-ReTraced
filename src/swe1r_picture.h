/* EP1ReTraced's picture inside the game: the EP1ReTraced ddraw.dll (32-bit, in the game) makes a few
 * shared GPU textures at its back buffer's size and draws the newest one EP1ReTraced finished under
 * each frame (the game's HUD and effects then draw on top); EP1ReTraced (64-bit, headless) opens
 * them and copies its frames in. This block of shared memory, made by the DLL, says where
 * they are and who has which.
 * Plain C, fixed-size fields: the layout is the same in both processes.
 *
 * No GPU waits between the two: each slot has a state, changed only by compare-and-swap.
 * EP1ReTraced takes a FREE slot (else the oldest READY one) to WRITING, copies a frame in and, once
 * its own GPU work is done, stamps it with the next sequence number and makes it READY. The
 * DLL takes the newest READY slot to READING and draws it every frame until a newer one is
 * READY; its own GPU done with the old one, it makes that FREE. */
#ifndef SWE1R_PICTURE_H
#define SWE1R_PICTURE_H

#include <stdint.h>

#define SWE1R_PICTURE_NAME "Local\\EP1ReTraced_Picture"
#define SWE1R_PICTURE_MAGIC 0x50525753u /* "SWRP" */
#define SWE1R_PICTURE_VERSION 36u
#define SWE1R_PICTURE_SLOTS 4
#define SWE1R_CAPTURE_SLOTS 6 /* (recording both fills two a frame) */

#define SWE1R_PICTURE_KEYS 64
#define SWE1R_KEY_DOWN 0x80000000u
#define SWE1R_KEY_CHAR 0x40000000u

/* The game's actions (Swe1rPicture::padButtons bits): on the EP1ReTraced Gamepad's buttons in this order (the
   game's fixed joystick mapping, vpad.cpp), but SWE1R_ACTION_MENU (the game's Escape). */
enum {
    SWE1R_ACTION_THRUST, SWE1R_ACTION_BRAKE, SWE1R_ACTION_BOOST, SWE1R_ACTION_REPAIR, SWE1R_ACTION_SLIDE,
    SWE1R_ACTION_SPECIAL, SWE1R_ACTION_CAMERA, SWE1R_ACTION_LOOK_BACK, SWE1R_ACTION_ROLL_LEFT,
    SWE1R_ACTION_ROLL_RIGHT, SWE1R_ACTION_MENU, SWE1R_ACTIONS
};
/* Swe1rPicture::padButtons: besides the actions, the game's Enter (a menu's confirm, a cutscene's skip) and
   its arrow keys (the D-pad in the menus). */
#define SWE1R_PAD_ENTER (1u << 16)
#define SWE1R_PAD_UP (1u << 17)
#define SWE1R_PAD_DOWN (1u << 18)
#define SWE1R_PAD_LEFT (1u << 19)
#define SWE1R_PAD_RIGHT (1u << 20)
/* The force feedback's categories (Swe1rPicture::ffbGains), as the game's menu has them (and auto-centring). */
enum {
    SWE1R_FFB_COLLISIONS, SWE1R_FFB_DAMAGE, SWE1R_FFB_TERRAIN, SWE1R_FFB_POD_ACTIONS, SWE1R_FFB_GFORCES,
    SWE1R_FFB_ENGINE, SWE1R_FFB_AUTOCENTER, SWE1R_FFB_OTHER, SWE1R_FFB_CATEGORIES
};

enum { SWE1R_SLOT_FREE = 0, SWE1R_SLOT_WRITING = 1, SWE1R_SLOT_READY = 2, SWE1R_SLOT_READING = 3 };

typedef struct Swe1rPicture {
    uint32_t magic;
    uint32_t version;
    uint32_t gameProcess; /* the game's process id */
    /* The textures (DXGI_FORMAT_R8G8B8A8_UNORM, display-encoded colour, opaque) at the game's back
     * buffer size; a new generation (new size) means new textures and handles. Written by the
     * DLL with generation odd while it changes them. */
    volatile uint32_t generation;
    uint32_t width, height;
    /* Their NT handles (D3D11 shared) as EP1ReTraced's own: EP1ReTraced writes its process id in
     * producerProcess; the DLL copies the handles into that process (the game's process does not
     * let others take them out), then sets handlesFor to that id. Again for each generation. */
    volatile uint32_t producerProcess;
    volatile uint32_t handlesFor;
    uint64_t textures[SWE1R_PICTURE_SLOTS];
    /* With each picture its depth (DXGI_FORMAT_R32_FLOAT, the same size; handles given the same
     * way): d in 0..1 (1 = sky), and how to read it, written by EP1ReTraced with the picture: the view
     * depth in game units is near * a / (a - d) / scale, from depthParams {a, near, scale, 0}.
     * The game hides what it draws behind it (its effects behind EP1ReTraced's track and pods). */
    uint64_t depthTextures[SWE1R_PICTURE_SLOTS];
    float depthParams[SWE1R_PICTURE_SLOTS][4];
    volatile int32_t state[SWE1R_PICTURE_SLOTS];
    volatile uint32_t sequence[SWE1R_PICTURE_SLOTS]; /* when each was made READY (newest = largest) */
    volatile uint32_t producerAlive; /* EP1ReTraced: GetTickCount() at its last frame */
    volatile uint32_t consumerAlive; /* the DLL: GetTickCount() at the game's last frame */
    volatile uint32_t shown;         /* the DLL: frames that showed EP1ReTraced's picture */
    /* EP1ReTraced's menu inside the game (Alt+M opens and closes it; the left Alt held shows it while held), from the DLL: while it
     * is open the game gets no input, the mouse moves this cursor (picture pixels) and the keys
     * go to EP1ReTraced. keys[] is a ring of keyCount events so far: SWE1R_KEY_CHAR | a UTF-16 unit
     * typed, else a Windows virtual key, | SWE1R_KEY_DOWN when pressed. */
    volatile uint32_t menuOpen;
    volatile int32_t cursor[2];
    volatile uint32_t buttons;       /* bit 0 left, 1 right, 2 middle */
    volatile int32_t wheel;          /* WHEEL_DELTA units turned so far */
    volatile uint32_t keyCount;
    volatile uint32_t keys[SWE1R_PICTURE_KEYS];
    /* From EP1ReTraced: how much of the picture (ten-thousandths of its width, from the right, or from
     * the left with gameSideLeft) shows the game as it draws without EP1ReTraced, to compare; 0 = none
     * (all EP1ReTraced's), 10000 = all the game's. dividerPixels: the line between the two (picture
     * pixels; 0 = none). */
    volatile uint32_t gameSide;
    /* From EP1ReTraced: 1 = close the menu (its own close button), 2 = open it (as the game starts), 3 = a page or folder
     * is about to open (a button of the menu): the game, in front, lets it come to the front. The DLL does it and sets 0. */
    volatile uint32_t menuRequest;
    /* With each picture EP1ReTraced's UI (DXGI_FORMAT_R8G8B8A8_UNORM, premultiplied alpha, display-
     * encoded, the same size; handles given like the others): drawn over everything the game
     * draws, last. */
    uint64_t overlayTextures[SWE1R_PICTURE_SLOTS];
    /* From the DLL while the menu is open: the colour shown under the cursor (EP1ReTraced's picture
     * with the game's over it, or either side of a comparison; under the menu), RGBA8, sRGB, a
     * frame or two late: for EP1ReTraced's colour pickers. */
    volatile uint32_t cursorColor;
    /* From the DLL: photo mode (Alt+P in the game): the game stands still and shows EP1ReTraced's picture
     * alone; the keys go to EP1ReTraced (keys[], as for the menu), the mouse's movement too (mouseDelta,
     * pixels so far) and its wheel (wheel), and EP1ReTraced flies about. */
    volatile uint32_t photo;
    volatile int32_t mouseDelta[2];
    /* A recording played by the DLL (EP1ReTracedReplay --pt, its own block: another name, given to EP1ReTraced
     * with --swe1r-picture-name): the frame it shows (Swe1rCaptureFrame::index + 1; 0 = none), and
     * from EP1ReTraced the frame each picture is of (the same way). In the game, slotFrame is the game's
     * frame (Swe1rBridge::frame) whose state the picture was made from, + 1. */
    volatile uint32_t replayFrame;
    volatile uint32_t slotFrame[SWE1R_PICTURE_SLOTS];
    /* HDR inside the game: the DLL says whether the game's window is on a display in HDR
     * (hdrAvailable); EP1ReTraced asks for it (hdrWanted) with its paper white and peak (nits). The DLL
     * then makes its frame and the pictures (a new generation) in the format colorFormat says
     * (a DXGI_FORMAT: 28 R8G8B8A8_UNORM, 10 R16G16B16A16_FLOAT) and shows the frame as scRGB. In
     * float a picture holds what it holds in SDR (sRGB-encoded, 1 = paper white) and above 1 the
     * highlights (the same curve, extended); the game's own drawing stays in 0..1 over it. */
    volatile uint32_t hdrAvailable;
    volatile uint32_t hdrWanted;
    volatile float paperWhiteNits;
    volatile float peakNits;
    volatile uint32_t colorFormat;
    /* From EP1ReTraced: 1 = the DLL presents the game's frames without waiting for the display's
     * refresh (tearing where the display allows it); 0 (the default) = vsync. */
    volatile uint32_t vsyncOff;
    /* From the DLL: 1 = EP1ReTraced's stats shown in the picture's top right corner (Alt+F in the game). */
    volatile uint32_t statsShown;
    /* From the DLL, every frame (smoothed): the game's frame time (ms, from present to present);
     * how old EP1ReTraced's picture is in the frame showing it (game frames since the frame whose state
     * it was made from: 1 = the one before); the share of frames that took no newer picture than
     * the frame before (0..1). */
    volatile float gameFrameMs;
    volatile float pictureAge;
    volatile float pictureRepeats;
    /* From EP1ReTraced: 1 = the game waits (at most ~50 ms) at each frame's start for EP1ReTraced's picture of
     * the frame before, so it runs at EP1ReTraced's pace with a new picture every frame (1 frame old);
     * 0 = it never waits (the picture as EP1ReTraced keeps up); 2 = in step: the DLL holds the game's calls
     * of a frame, hands its state over at the flip, waits (at most ~50 ms) for EP1ReTraced's picture of
     * that very state and draws the frame over it (0 frames old). From the DLL: how long it waited
     * (ms per frame, smoothed). */
    volatile uint32_t waitForPicture;
    volatile float gameWaitMs;
    /* From the DLL: EP1ReTraced's own shortcuts pressed in the game, each a count so far (EP1ReTraced acts on
     * each new one): Alt+I its picture saved, Alt+R video recording on / off. */
    volatile uint32_t pictureRequests;
    volatile uint32_t recordToggles;
    /* From the DLL: F pressed in the game while the racer drives (no Alt), a count so far: the headlights on
     * or off. */
    volatile uint32_t lampRequests;
    /* From the DLL: 1 = the menu is open only while the left Alt is held (it closes when let go). */
    volatile uint32_t menuHeld;
    /* EP1ReTraced's video recordings inside the game: EP1ReTraced sets captureWanted while it records; the DLL
     * then copies each frame it shows, as shown but before EP1ReTraced's overlay (the game's HUD over
     * EP1ReTraced's picture, or the comparison), into one of these textures (colorFormat, width x height;
     * handles given like the others), with the time it was shown (QueryPerformanceCounter). The
     * slots' states as the pictures', the other way round: the DLL writes, EP1ReTraced reads. */
    volatile uint32_t captureWanted;
    uint64_t captureTextures[SWE1R_CAPTURE_SLOTS];
    volatile int32_t captureState[SWE1R_CAPTURE_SLOTS];
    volatile uint32_t captureSequence[SWE1R_CAPTURE_SLOTS];
    volatile int64_t captureTime[SWE1R_CAPTURE_SLOTS];
    volatile uint32_t gameSideLeft;
    volatile uint32_t dividerPixels;
    /* From the DLL: O and P pressed in the game (EP1ReTraced there, its menu closed), counts so far: the
     * comparison wiped to the game's own picture (O, original) or to EP1ReTraced's (P, path traced). */
    volatile uint32_t originalRequests;
    volatile uint32_t pathTracedRequests;
    /* From the DLL: a session capture (Alt+L) going on (1, else 0) and for how long (seconds), for
     * EP1ReTraced's indicator. */
    volatile uint32_t sessionCapture;
    volatile uint32_t sessionCaptureSeconds;
    /* From EP1ReTraced, with captureWanted: 1 = the game's own picture recorded too (a second file). The
     * DLL then has both drawn in each frame, as for a comparison (not in step: taking turns, one frame
     * with EP1ReTraced's picture, the next drawn by the game alone); the screen keeps showing the kind
     * wanted, and each goes into a capture slot, captureKind saying which it is: 0 EP1ReTraced's (the game's HUD
     * over EP1ReTraced's picture; without captureBoth, the frame as shown), 1 the game's own. */
    volatile uint32_t captureBoth;
    volatile uint32_t captureKind[SWE1R_CAPTURE_SLOTS];
    /* From EP1ReTraced: 1 = EP1ReTraced shows the game's frames (in a window of its own inside the game's, for
     * its frame generation). The DLL then copies every frame it would show into a capture slot (as
     * shown, before EP1ReTraced's overlay, kind 0), waits for the copy and makes it READY at once (the
     * frame is EP1ReTraced's before the game's next one starts), and presents nothing itself; it gives
     * presentRect, where the frame goes in the game's window (client pixels: x, y, width, height,
     * its shape kept). Only for the frames with EP1ReTraced's picture under them (the game's 3D: a race,
     * a menu's 3D): hostShown, from the DLL, says whether this frame is one (else the DLL presents
     * it itself, a video, a menu without 3D, and EP1ReTraced hides its window). */
    volatile uint32_t tracerPresents;
    volatile int32_t presentRect[4];
    volatile uint32_t hostShown;
    /* From the DLL, in step (waitForPicture 2): the game frame (Swe1rBridge::frame, as handed over) whose
     * state no picture of EP1ReTraced's will be shown for (0 = none): a frame the game drew its own world in
     * (the comparison's, recording both's, a session capture's hidden one). The next frame waits for a
     * picture of its own state, so EP1ReTraced does not draw that one (it would only delay it). Written
     * before the frame's state is handed over. */
    volatile uint32_t unusedStateFrame;
    /* From the DLL: U pressed in the game (as O and P), count so far: the comparison wiped to half
     * and half. */
    volatile uint32_t halfRequests;
    /* From the DLL, with each capture slot: the picture it was drawn over (that picture's sequence[];
     * 0 = none). EP1ReTraced compares the two: where they differ the game drew (its HUD), which frame
     * generation then leaves as it is (its UI layer). */
    volatile uint32_t captureUnder[SWE1R_CAPTURE_SLOTS];
    /* From EP1ReTraced, every frame: the game's actions from the controller as EP1ReTraced's layout gives them (its
     * Controller tab), for the game's "EP1ReTraced Gamepad" (the DLL's virtual joystick, vpad.cpp).
     * padConnected: 1 when there is one. padButtons: the actions held (SWE1R_ACTION_*). padAxes: turn,
     * pitch, roll (-32768..32767: right, down, right), unused, unused (the brake is its action), throttle
     * (0..32767). At rest while
     * EP1ReTraced's menu, photo mode or its free fly has the controller. */
    volatile uint32_t padConnected;
    volatile uint32_t padButtons;
    volatile int16_t padAxes[6];
    /* From the DLL, every frame: what the game's force feedback effects make now (0..65535): the heavy
     * and light motors, the left and right trigger motors (Xbox); the triggers' resistance left, right
     * (DualSense). */
    volatile uint16_t rumble[4];
    volatile uint16_t triggerResistance[2];
    /* From the DLL, every frame: the same effects as up to four voices for the DualSense's haptics (its
     * actuators, played as sound): each a frequency (Hz; 0 = none), a level (0..65535) and a side
     * (-32767 left .. 32767 right), the strongest first. */
    struct {
        uint16_t hz;
        uint16_t level;
        int16_t side;
        uint16_t unused;
    } volatile voices[4];
    /* From EP1ReTraced: each force feedback category's strength (SWE1R_FFB_*; 10000 = as the game makes it,
     * 0 = off, up to 20000). */
    volatile uint16_t ffbGains[8];
    /* From the DLL, every frame: the local racer's boost (its indicator: 0 not ready, 1 charging, 2 ready). */
    volatile uint32_t boostState;
    /* From the DLL, every frame: 1 while the local racer drives (a race's countdown or its laps, not paused);
     * else the game's menus (its pause menu, results, the front end, cutscenes): the controller as menus. */
    volatile uint32_t padDriving;
    /* From the DLL: the game's fog as it last drew with it (linear table fog: D3DRENDERSTATE_FOGCOLOR, its
     * start and end, the game's units of distance); fogColor 0 = none seen yet. EP1ReTraced's classic picture (the
     * game's look where its own picture is not to be had: flying about) fogs as the game does. */
    volatile uint32_t fogColor;
    volatile float fogStart, fogEnd;
    /* From EP1ReTraced in photo mode, every picture: its camera, for a session capture. photoCameraCount goes up
     * by one before it is written and by one after (odd: being written). The eye (EP1ReTraced's axes: x, up, -y of
     * the game's; the game's units), the way it looks, its vertical angle (degrees), and when it was there
     * (QueryPerformanceCounter). */
    volatile uint32_t photoCameraCount;
    volatile float photoCamera[7];
    volatile int64_t photoCameraTime;
} Swe1rPicture;

/* The same size in the 32-bit DLL and in 64-bit EP1ReTraced (no pointers, size_t or padding that
 * differs): a change that breaks this fails to build. After a change on purpose: the new size here
 * (both builds agree), and the version up. */
#ifdef __cplusplus
static_assert(sizeof(Swe1rPicture) == 1024, "Swe1rPicture: its layout changed (see above)");
#endif

#endif
