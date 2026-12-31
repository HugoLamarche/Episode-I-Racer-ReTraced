#include "display.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace display {

namespace {

DWORD g_width = 0, g_height = 0;                  // the game's resolution (0: its own)
bool g_windowed = false;                          // a window (else borderless over the monitor)
DWORD g_windowWidth = 0, g_windowHeight = 0;      // its client size (0: the resolution, fitted to the monitor)
std::string g_monitorName;                        // the monitor chosen: its device name ("\\.\DISPLAY2")
POINT g_monitorAt{0, 0};                          // or a point of it (the settings of before)
bool g_monitorAtGiven = false;
INIT_ONCE g_loaded = INIT_ONCE_STATIC_INIT;
HWND g_placed = nullptr;                          // the window placed once (then only if the game changed it)

// EP1ReTraced's settings (its settings file: EP1RETRACED_SETTINGS in tests, else %APPDATA%\EP1ReTraced), [in the game].
std::string setting(const char* key) { return tracerSetting(key); }

// A size "WxH" (320 x 200 .. 8192 x 8192: past 8K the 32-bit game's frame copies would not fit its memory).
bool size(const std::string& text, DWORD& w, DWORD& h) {
    unsigned a = 0, b = 0;
    if (std::sscanf(text.c_str(), "%ux%u", &a, &b) != 2 || a < 320 || b < 200 || a > 8192 || b > 8192) return false;
    w = a, h = b;
    return true;
}

// The monitor chosen: by its device name, else the point given, else (or not there) the primary.
HMONITOR monitor() {
    struct Find {
        const std::string* name;
        HMONITOR found;
    } find{&g_monitorName, nullptr};
    if (!g_monitorName.empty()) {
        EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
                Find* f = reinterpret_cast<Find*>(p);
                MONITORINFOEXA info{};
                info.cbSize = sizeof(info);
                if (GetMonitorInfoA(m, &info) && _stricmp(info.szDevice, f->name->c_str()) == 0) {
                    f->found = m;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&find));
        if (find.found) return find.found;
    }
    return MonitorFromPoint(g_monitorAtGiven ? g_monitorAt : POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

bool monitorPixels(DWORD& w, DWORD& h) {
    MONITORINFOEXA info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoA(monitor(), &info)) return false;
    DEVMODEA mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsA(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmPelsWidth && mode.dmPelsHeight) {
        w = mode.dmPelsWidth, h = mode.dmPelsHeight;
        return true;
    }
    w = DWORD(info.rcMonitor.right - info.rcMonitor.left), h = DWORD(info.rcMonitor.bottom - info.rcMonitor.top);
    return w && h;
}

// ---------------------------------------------------------------- the game's registry

using QueryFn = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using SetFn = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
using OpenFn = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
using CloseFn = LSTATUS(WINAPI*)(HKEY);
QueryFn o_query = nullptr;
SetFn o_set = nullptr;
OpenFn o_open = nullptr;
CloseFn o_close = nullptr;
// The game's key when it cannot be opened (its display values then ours, the others none): a handle of ours.
HKEY const OurKey = reinterpret_cast<HKEY>(uintptr_t(0x5eed0001));

void load();

// Its value for one of the display's names, or false.
bool ours(LPCSTR name, DWORD& value) {
    load();
    if (!name || !g_width) return false;
    if (_stricmp(name, "Display Width") == 0) return value = g_width, true;
    if (_stricmp(name, "Display Height") == 0) return value = g_height, true;
    if (_stricmp(name, "FullScreen") == 0) return value = 1, true; // (the window as the settings say: placeWindow)
    return false;
}

LSTATUS WINAPI hookQuery(HKEY key, LPCSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD bytes) {
    DWORD value;
    if (!ours(name, value)) return key == OurKey ? ERROR_FILE_NOT_FOUND : o_query(key, name, reserved, type, data, bytes);
    if (type) *type = REG_DWORD;
    if (!data) {
        if (bytes) *bytes = sizeof(DWORD);
        return ERROR_SUCCESS;
    }
    if (!bytes || *bytes < sizeof(DWORD)) {
        if (bytes) *bytes = sizeof(DWORD);
        return ERROR_MORE_DATA;
    }
    std::memcpy(data, &value, sizeof(value));
    *bytes = sizeof(DWORD);
    return ERROR_SUCCESS;
}

LSTATUS WINAPI hookSet(HKEY key, LPCSTR name, DWORD reserved, DWORD type, const BYTE* data, DWORD bytes) {
    DWORD value;
    if (ours(name, value) || key == OurKey) return ERROR_SUCCESS; // (the game's own choice not kept: EP1ReTraced's settings set it)
    return o_set(key, name, reserved, type, data, bytes);
}

// The game's key opened (for all access, as it asks): when that fails, read only, else a handle of ours, so
// that its display values are still ours (else it would take its own resolution, not the one mode offered).
LSTATUS WINAPI hookOpen(HKEY root, LPCSTR sub, DWORD options, REGSAM access, PHKEY out) {
    const LSTATUS r = o_open(root, sub, options, access, out);
    if (r == ERROR_SUCCESS || !out || !sub || !std::strstr(sub, "Star Wars: Episode I Racer")) return r;
    load();
    if (!g_width) return r;
    if (o_open(root, sub, options, KEY_READ, out) == ERROR_SUCCESS) return ERROR_SUCCESS;
    *out = OurKey;
    logf("display: the game's registry key not there: its display values answered all the same\n");
    return ERROR_SUCCESS;
}

LSTATUS WINAPI hookClose(HKEY key) { return key == OurKey ? ERROR_SUCCESS : o_close(key); }

// The settings, once (the first time they are needed: not inside DllMain, under the loader's lock).
void load() {
    InitOnceExecuteOnce(
        &g_loaded,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            // The monitor: its device name (a point of it in the settings of before).
            const std::string at = setting("gameMonitor");
            long x = 0, y = 0;
            if (at.rfind("\\\\.\\", 0) == 0) g_monitorName = at;
            else if (std::sscanf(at.c_str(), "%ld,%ld", &x, &y) == 2) g_monitorAt = {x, y}, g_monitorAtGiven = true;
            // The resolution: "auto" (or none) the monitor's, up to 16:9 (a wider one: the widest 16:9 at its
            // height; the game's HUD and menus are made for 4:3 and 16:9), "game" its own, or a size given.
            const std::string resolution = setting("gameResolution");
            if (resolution == "game") {
                g_width = g_height = 0;
            } else if (!size(resolution, g_width, g_height)) {
                DWORD w = 0, h = 0;
                if (monitorPixels(w, h)) {
                    if (w * 9 > h * 16) w = h * 16 / 9;
                    w = std::min<DWORD>(w, 8192), h = std::min<DWORD>(h, 8192);
                    g_width = w & ~1u, g_height = h & ~1u;
                }
            }
            g_windowed = std::atoi(setting("gameWindowed").c_str()) != 0;
            if (!size(setting("gameWindowSize"), g_windowWidth, g_windowHeight)) g_windowWidth = g_windowHeight = 0;
            if (!o_query) g_width = g_height = 0; // (not hooked: the game's own, as it would not know ours)
            if (g_width) logf("display: the game at %lu x %lu\n", g_width, g_height);
            const HDC screen = GetDC(nullptr);
            logf("display: in real pixels: %s, scale %d %%, desktop %d x %d\n", IsProcessDPIAware() ? "yes" : "no",
                 GetDeviceCaps(screen, LOGPIXELSX) * 100 / 96, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
            ReleaseDC(nullptr, screen);
            return TRUE;
        },
        nullptr, nullptr);
}

// The game's window the active one (its keyboard, read only while it is, the game's from the start), as its
// own full screen made it; logged when Windows keeps another in front.
void activate(HWND w) {
    if (GetForegroundWindow() == w) return;
    SetForegroundWindow(w);
    if (GetForegroundWindow() != w) logf("display: the game's window not made the active one (another stays in front)\n");
}

// One hook taken back (its partner not hooked).
template <typename Fn> void unhook(const char* name, Fn& original) {
    if (original) patchImport("advapi32.dll", name, reinterpret_cast<void*>(original));
    original = nullptr;
}

} // namespace

void prepare() {
    // The game knows nothing of the display's scale (150 %...): Windows would enlarge its window, and EP1ReTraced's
    // in it. In real pixels instead, said before any window is made (refused when already set: the exe's compatibility
    // settings). By name: not in every Windows 10.
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    using SetContextFn = BOOL(WINAPI*)(HANDLE);
    const auto setContext = user ? reinterpret_cast<SetContextFn>(GetProcAddress(user, "SetProcessDpiAwarenessContext")) : nullptr;
    if (!setContext || !setContext(reinterpret_cast<HANDLE>(INT_PTR(-4)))) SetProcessDPIAware(); // (-4: per monitor, v2)
    if (void* p = patchImport("advapi32.dll", "RegQueryValueExA", reinterpret_cast<void*>(hookQuery))) o_query = reinterpret_cast<QueryFn>(p);
    if (void* p = patchImport("advapi32.dll", "RegSetValueExA", reinterpret_cast<void*>(hookSet))) o_set = reinterpret_cast<SetFn>(p);
    if (void* p = patchImport("advapi32.dll", "RegOpenKeyExA", reinterpret_cast<void*>(hookOpen))) o_open = reinterpret_cast<OpenFn>(p);
    if (void* p = patchImport("advapi32.dll", "RegCloseKey", reinterpret_cast<void*>(hookClose))) o_close = reinterpret_cast<CloseFn>(p);
    // (the hooks go in pairs: the reads with the writes, the open with the close)
    if (!o_query || !o_set) unhook("RegQueryValueExA", o_query), unhook("RegSetValueExA", o_set);
    if (!o_open || !o_close) unhook("RegOpenKeyExA", o_open), unhook("RegCloseKey", o_close);
}

DWORD width() {
    load();
    return g_width;
}

DWORD height() {
    load();
    return g_height;
}

// The game makes its window one that stays over all others: an ordinary one instead (Alt+Tab, a page opened from the
// menu), whenever it is found so. Only this call does it: Windows ignores the style's bit set by hand.
void keepOffTop(HWND w) {
    if (!w || !(GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST)) return;
    SetWindowPos(w, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    static int said = 0;
    if (said++ < 5) logf("display: the game's window no longer over all others\n");
}

void placeWindow(HWND w) {
    load();
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(monitor(), &info);
    const bool first = g_placed != w;
    if (!g_windowed) {
        // A borderless window over the whole monitor (no display mode change); again only if the game changed it.
        const RECT& m = info.rcMonitor;
        RECT now{};
        GetWindowRect(w, &now);
        const LONG_PTR want = WS_POPUP | WS_VISIBLE;
        if (!first && (GetWindowLongPtrW(w, GWL_STYLE) & ~LONG_PTR(WS_CLIPSIBLINGS | WS_CLIPCHILDREN)) == want && EqualRect(&now, &m)) return;
        SetWindowLongPtrW(w, GWL_STYLE, want);
        SetWindowPos(w, HWND_NOTOPMOST, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        if (first) activate(w);
        g_placed = w;
        logf("display: borderless over the monitor (%ld x %ld)\n", m.right - m.left, m.bottom - m.top);
        return;
    }
    // A window: its client the size given, else the resolution (fitted into the monitor's work area, its shape
    // kept), centred on that monitor; once (moved or resized since: left so), again only if the game changed
    // its style.
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    if (!first && (DWORD(GetWindowLongPtrW(w, GWL_STYLE)) & style) == style) return;
    const RECT& work = info.rcWork;
    const long room[2] = {(work.right - work.left) * 9 / 10, (work.bottom - work.top) * 9 / 10};
    long cw = long(g_windowWidth), ch = long(g_windowHeight);
    if (!cw || !ch) {
        cw = long(g_width ? g_width : 1280), ch = long(g_height ? g_height : 720);
        const double fit = std::min({1.0, double(room[0]) / double(cw), double(room[1]) / double(ch)});
        cw = long(cw * fit), ch = long(ch * fit);
    }
    SetWindowLongPtrW(w, GWL_STYLE, style);
    RECT r{0, 0, cw, ch};
    AdjustWindowRectEx(&r, style, FALSE, DWORD(GetWindowLongPtrW(w, GWL_EXSTYLE)));
    const long ww = r.right - r.left, wh = r.bottom - r.top;
    const long left = work.left + ((work.right - work.left) - ww) / 2, top = work.top + ((work.bottom - work.top) - wh) / 2;
    SetWindowPos(w, HWND_NOTOPMOST, left, std::max(top, work.top), ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    if (first) activate(w);
    g_placed = w;
    logf("display: a window of %ld x %ld\n", cw, ch);
}

} // namespace display
