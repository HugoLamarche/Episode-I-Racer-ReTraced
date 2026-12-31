#pragma once

// The few Windows calls EP1ReTraced makes outside SDL (here so that windows.h and its macros stay out of the
// rest).

#include <string>

// From now on, if the process has not ended within this many seconds, it ends (exit code 3), after a line
// in the log: its exit's last steps (the GPU's, Streamline's) hanging never leave it behind the game.
void armExitWatchdog(unsigned seconds);

// A monitor's Windows device name ("\\.\DISPLAY1") from its handle (SDL's
// SDL_PROP_DISPLAY_WINDOWS_HMONITOR_POINTER); empty when not known.
std::string monitorDeviceName(void* monitor);
