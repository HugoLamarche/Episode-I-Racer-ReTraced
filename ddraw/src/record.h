// Recording a session (swe1r_capture.h): Alt+L in the game starts and stops it, Alt+T tags the
// frame (mark1, mark2...); the game's state tags itself (a race, its intro, its start, the menus,
// photo mode). Each frame's bridge, input and drawing go to a writer thread that packs them into
// ep1-retraced\captures\YYYYMMDD-HHMMSS.swcap.
#pragma once

#include "common.h"

#include "swe1r_bridge.h"
#include "swe1r_picture.h"

#include <cstddef>

namespace record {

void toggle();
// A manual tag on the next frame recorded (only while recording).
void mark();
bool active();
// How long the capture going on has been (seconds).
double seconds();
// Whether the next frame is one the game draws with its whole world, hidden (recorded only: the
// game's own picture); asked once per frame.
bool worldNext();
// Every frame the game made (after game::frame()) and every photo mode frame: the bridge as it
// is now, the picture block's input (null: none), the back buffer's size; whether the game drew
// its own world this frame (hidden), whether it drew at all (photo mode: no), and whether it drew
// both pictures (SWE1R_CAPTURE_GFX_BOTH).
void frame(const Swe1rBridge* bridge, const Swe1rPicture* block, UINT width, UINT height, bool photo, bool world, bool drew,
           bool both = false);
// While recording, with a frame rate in ep1-retraced\capture_fps.txt: waits until the next frame is due (evenly
// timed frames, for a video made from the capture).
void pace();

// The renderer's calls this frame (while recording): an op (SWE1R_OP_*) and its fields, in up to
// three pieces (the last padded to 4 bytes).
void command(uint32_t op, const void* a = nullptr, size_t aSize = 0, const void* b = nullptr, size_t bSize = 0,
             const void* c = nullptr, size_t cSize = 0);
// The pictures they use, each once: already in the recording (or not recording)?
bool hasBlob(uint64_t hash);
// No command yet this frame (the next begins with a snapshot of every state).
bool empty();
void blob(uint64_t hash, uint32_t kind, UINT width, UINT height, const void* data, size_t size);
uint64_t hash(const void* data, size_t size);

} // namespace record
