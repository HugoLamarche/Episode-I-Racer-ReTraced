#pragma once

// The "EP1ReTraced Gamepad": a joystick of our own the game finds among its DirectInput devices, fed with the
// controller EP1ReTraced reads (SDL: Xbox, DualSense...; Swe1rPicture::pad*), with force feedback: the game
// plays its own effects on it (Immersion's, as DirectInput effects), which are worked out here into
// rumble for EP1ReTraced to play on the controller (Swe1rPicture::rumble, triggerResistance).

#include "swe1r_picture.h"

struct IDirectInputA;

namespace vpad {

// Hooks the methods of the DirectInput object's kind (CreateDevice, EnumDevices, GetDeviceStatus) through
// one of ours (the game's shares its method table). Whether the real joysticks are left out of the game's
// list (the controller would come twice) is read from EP1ReTraced's settings (padThroughTracer, on by default).
void install(IDirectInputA* ours);
void setBlock(Swe1rPicture* block);
// Once a game frame: the effects playing now worked out into the block's rumble.
void frame();
// EP1ReTraced's menu or photo mode has the input: the game's controller reads at rest.
void setHeld(bool held);
// The controller there and EP1ReTraced alive (its block written in the last 2 s: one that crashed or hangs
// leaves no button or axis held).
bool padLive();

} // namespace vpad
