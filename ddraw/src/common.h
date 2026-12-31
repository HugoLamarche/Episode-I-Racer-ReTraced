// The replacement ddraw.dll for Star Wars Episode I Racer: DirectDraw 6 / Direct3D 6 (the parts
// the game uses) on top of Direct3D 11. Shared declarations.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>

#include <cstdint>
#include <string>

// The ep1-retraced folder next to the DLL (the game's folder): the log, settings.
const char* modDir();
// The same as wide characters: a game folder in any language (the code page's char path may not
// hold it).
const wchar_t* modDirW();
// One of EP1ReTraced's settings, [in the game] in its settings file (EP1RETRACED_SETTINGS in tests, else
// %APPDATA%\EP1ReTraced\settings.ini), as UTF-8; "" when it is not there. Wide calls: any user name.
std::string tracerSetting(const char* key);
// The log: ddraw.log next to the game.
void logf(const char* fmt, ...);
// The game crashing: said in the log, with the file and place (Windows' own report is still made). Called again
// later: another may have taken the place.
void watchCrashes();
// Points one import of the game's exe at a hook (input.cpp): the function it pointed to, or null (no such
// import, or already the hook).
void* patchImport(const char* dll, const char* name, void* hook);
// A method the game called that is not there (yet): logged the first time, E_NOTIMPL.
HRESULT notImplemented(const char* what);
