// What the DLL does with the game itself (once it has started): the bridge EP1ReTraced
// follows (swe1r_bridge.h), the engine hooks that leave the track and the pods to EP1ReTraced, and
// starting EP1ReTraced.
#pragma once

#include "common.h"

#include "swe1r_bridge.h"

#include <string>

struct IDXGIAdapter1;

namespace game {

// Once, when the game first asks for DirectDraw: the bridge's shared memory, the engine hooks.
void start();
// The local racer's boost indicator (0 not ready, 1 charging, 2 ready; 0 when not racing).
uint32_t localBoostState();
// The local racer drives: a race's countdown or its laps, not paused (else its menus: the pause menu, the
// results, the front end, cutscenes).
bool driving();
// A text being typed in the game (a racer's name, the chat): every letter is the game's then.
bool typing();
// Once the game has its window: starts EP1ReTraced (ep1-retraced\ep1retraced.txt names it) to render into it.
void launchTracer(HWND window);
// What went wrong with EP1ReTraced, said on the game's screen (empty: nothing): not installed, could not be started,
// or stopped (its exit code and the last line of its log, ep1-retraced\ep1retraced.log, which says why).
std::string tracerProblem();
// The GPU the game's frames are made on: the high-performance one (a laptop's discrete GPU), else the
// first; EP1ReTraced is told to use the same (the shared textures cannot go from one GPU to another).
// Its adapter (to release) and LUID; false: none found (the default then).
bool gameAdapter(IDXGIAdapter1** adapter, LUID* luid);
// The command line arguments that tell EP1ReTraced the game's GPU, process and window (" --swe1r-game-pid ...";
// window: the one EP1ReTraced may show the game's frames in, none: not said).
std::string tracerArguments(HWND window = nullptr);
// Every game frame (Flip): the game's state into the bridge.
void frame();
// EP1ReTraced draws the track and the pods this frame (the game leaves them out): its picture is
// the background.
bool worldReplaced();
// The bridge says the game is still there without a new frame of it (photo mode: it stands still).
void keepAlive();
// The bridge (null: no shared memory), for the recording.
const Swe1rBridge* bridge();
// EP1ReTraced asks to draw the world (whatever this frame shows: the comparison's other half too).
bool tracerDrawsWorld();
// The game keeps its whole world whatever EP1ReTraced asks (EP1ReTraced's picture shown as an inset).
void keepWorld(bool keep);
// This frame the game draws its own world whatever EP1ReTraced asks (the comparison's other half).
void showOriginal(bool original);
// The next frame the game's 3D view is drawn twice, its own world and the one over EP1ReTraced's picture (both
// shown or recorded: Renderer::beginTogether). canDrawTogether: the hook that does it is in.
void drawTogether(bool together);
bool canDrawTogether();

} // namespace game
