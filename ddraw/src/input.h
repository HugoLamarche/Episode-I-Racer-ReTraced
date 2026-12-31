// EP1ReTraced's menu inside the game: Alt+M opens and closes it (the left Alt held: open while held); while it is open the game gets no
// input (its DirectInput devices read as idle, its window hears no keys or mouse) and the
// mouse and keys go to EP1ReTraced through the picture block (swe1r_picture.h).
#pragma once

#include "common.h"

#include "swe1r_picture.h"

namespace input {

// Once: hooks DirectInput's device methods (shared by the game's devices, whenever it makes them).
void install();
// The game's window: its keys and mouse messages pass here first.
void attach(HWND window);
// Where the menu's state and input go.
void setBlock(Swe1rPicture* block);
// Every game frame (Flip): the cursor kept on the picture (its size in pixels) and written out.
void frame(UINT width, UINT height);
bool menuOpen();
// Photo mode (Alt+P in the game): the game stands still (Renderer::photoLoop), EP1ReTraced's picture alone
// is shown, the keys and the mouse's movement go to EP1ReTraced (it flies about).
bool photo();
void endPhoto();
// Each photo frame: the mouse's movement since the last, into the picture block (the pointer kept
// in the window's middle).
void photoFrame();

} // namespace input
