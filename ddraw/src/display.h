#pragma once

// The game's display as EP1ReTraced's settings set it (the Settings tab, [in the game]), whatever the game's own:
// its resolution (the registry's Display Width / Height it reads, answered from the settings, its own
// changes not kept; the only mode it is offered), and its window (borderless over a monitor, or a window
// of a size).

#include "common.h"

namespace display {

// At the DLL's loading: the game's registry calls hooked (nothing else there: the settings and the monitors
// are read the first time they are needed, out of the loader's lock).
void prepare();
// The resolution the game is given (0 x 0: the game's own).
DWORD width();
DWORD height();
// The game going to full screen: its window placed as the settings say (once; again only if the game
// changed it).
void placeWindow(HWND window);
// Each frame: the game's window not one over all others (see display.cpp).
void keepOffTop(HWND window);

} // namespace display
