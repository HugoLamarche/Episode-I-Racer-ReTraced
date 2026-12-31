#include "input.h"
#include "game.h"
#include "display.h"

#include "record.h"
#include "vpad.h"

#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>

// Points one import of the exe at a hook; the function it pointed to, or null (none, or already the hook).
void* patchImport(const char* dll, const char* name, void* hook) {
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll)) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name)) continue;
            if (slots->u1.Function == reinterpret_cast<UINT_PTR>(hook)) return nullptr;
            void* original = reinterpret_cast<void*>(slots->u1.Function);
            DWORD old;
            VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            slots->u1.Function = reinterpret_cast<UINT_PTR>(hook);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return original;
        }
    }
    logf("no import %s!%s\n", dll, name);
    return nullptr;
}

namespace input {

namespace {

Swe1rPicture* g_block = nullptr;
bool g_menu = false;
bool g_menuHeld = false; // the menu open only while the left Alt is held
bool g_photo = false;
int g_photoHidden = 0; // ShowCursor(FALSE) calls made for photo mode
// Photo mode with Ctrl held (EP1ReTraced's menu closed): the pointer shown and free, to Ctrl+click
// textures into EP1ReTraced's selection; the view does not turn meanwhile.
bool g_photoSelecting = false;
int g_selectShown = 0; // ShowCursor(TRUE) calls made for it
float g_cursor[2] = {0, 0};
UINT g_width = 640, g_height = 480;
uint32_t g_buttons = 0;
int32_t g_wheel = 0;
WNDPROC g_gameProc = nullptr;
HWND g_window = nullptr;

// The game's cursor functions (its imports). It takes the Windows pointer's place on the desktop as a place in
// its menus' space, 640 x 480 stretched over its picture (right only on a 640 x 480 screen), and puts
// its own pointer there: so the place is given in that space, through the window's picture. While EP1ReTraced's menu is
// open the Windows pointer is the menu's, so the game neither moves it nor sees it move.
using GetCursorPosFn = BOOL(WINAPI*)(LPPOINT);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
GetCursorPosFn o_GetCursorPos = ::GetCursorPos;
SetCursorPosFn o_SetCursorPos = ::SetCursorPos;
POINT g_gameCursor{}; // where the game last saw it before the menu opened (its menus' space)
constexpr float MenuWidth = 640.0f, MenuHeight = 480.0f;

// The picture in the window: as large as it fits, centred (client pixels).
struct Shown {
    float left, top, width, height;
};
bool shownPicture(Shown& s) {
    RECT client;
    if (!g_window || !GetClientRect(g_window, &client) || client.right <= 0 || client.bottom <= 0) return false;
    const float scale = std::min(float(client.right) / float(g_width), float(client.bottom) / float(g_height));
    s.width = float(g_width) * scale;
    s.height = float(g_height) * scale;
    s.left = (float(client.right) - s.width) * 0.5f;
    s.top = (float(client.bottom) - s.height) * 0.5f;
    return true;
}

// The Windows pointer in the game's menus' space; outside the picture (a window's border, its title), off it.
bool menuCursor(POINT& p) {
    Shown s;
    if (!o_GetCursorPos(&p)) return false;
    if (!shownPicture(s) || !ScreenToClient(g_window, &p)) return true;
    const float x = (float(p.x) + 0.5f - s.left) / s.width, y = (float(p.y) + 0.5f - s.top) / s.height;
    if (x < 0.0f || y < 0.0f || x >= 1.0f || y >= 1.0f) p = {-100, -100};
    else p = {LONG(x * MenuWidth), LONG(y * MenuHeight)};
    return true;
}

BOOL WINAPI hookGetCursorPos(LPPOINT p) {
    if (!p) return FALSE;
    if (!g_menu) return menuCursor(*p) ? TRUE : FALSE;
    *p = g_gameCursor;
    return TRUE;
}

BOOL WINAPI hookSetCursorPos(int x, int y) {
    if (g_menu) {
        g_gameCursor = {x, y};
        return TRUE;
    }
    // (the middle of that place's pixels: read back as the same place)
    Shown s;
    if (!shownPicture(s)) return o_SetCursorPos(x, y);
    POINT p{LONG(s.left + (float(x) + 0.5f) / MenuWidth * s.width), LONG(s.top + (float(y) + 0.5f) / MenuHeight * s.height)};
    ClientToScreen(g_window, &p);
    return o_SetCursorPos(p.x, p.y);
}

// DirectInput device methods (IDirectInputDeviceA and later: GetDeviceState 9, GetDeviceData
// 10, SetDataFormat 11), hooked in their method tables, which every device of a kind shares.
using GetDeviceState = HRESULT(WINAPI*)(void*, DWORD, void*);
using GetDeviceData = HRESULT(WINAPI*)(void*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
using SetDataFormat = HRESULT(WINAPI*)(void*, const DIDATAFORMAT*);
struct Table {
    void** vt;
    GetDeviceState getState;
    GetDeviceData getData;
    SetDataFormat setFormat;
};
Table g_tables[8];
int g_tableCount = 0;

const Table* tableOf(void* device) {
    void** vt = *static_cast<void***>(device);
    for (int i = 0; i < g_tableCount; ++i)
        if (g_tables[i].vt == vt) return &g_tables[i];
    return nullptr;
}

// What each device of the game's is, from its data format (its state's size).
enum Kind { Unknown, Keyboard, Mouse, Other };
struct Device {
    void* device;
    Kind kind;
    DWORD size;
    BYTE held[512]; // its state when the menu opened (controllers keep reading as that)
    bool haveHeld;
};
Device g_devices[16];
int g_deviceCount = 0;

Device* deviceOf(void* device) {
    for (int i = 0; i < g_deviceCount; ++i)
        if (g_devices[i].device == device) return &g_devices[i];
    if (g_deviceCount == 16) return nullptr;
    Device& d = g_devices[g_deviceCount++];
    std::memset(&d, 0, sizeof(d));
    d.device = device;
    return &d;
}

Kind kindOfSize(DWORD size) {
    if (size == 256) return Keyboard;
    if (size == sizeof(DIMOUSESTATE) || size == sizeof(DIMOUSESTATE2)) return Mouse;
    return Other;
}

// The keys the controller presses for the game (as a keyboard would): Escape (Start, B in the menus), Enter
// (A in the menus), the arrows (the D-pad in the menus).
constexpr int PadKeys = 6;
const DWORD g_padKeys[PadKeys] = {DIK_ESCAPE, DIK_RETURN, DIK_UP, DIK_DOWN, DIK_LEFT, DIK_RIGHT};
bool g_padKeyDown[PadKeys] = {}; // as the keyboard's events gave them

bool padKey(int i) {
    if (!vpad::padLive() || g_menu || g_photo) return false;
    const uint32_t bits[PadKeys] = {1u << SWE1R_ACTION_MENU, SWE1R_PAD_ENTER, SWE1R_PAD_UP, SWE1R_PAD_DOWN, SWE1R_PAD_LEFT, SWE1R_PAD_RIGHT};
    return (g_block->padButtons & bits[i]) != 0;
}

bool padKeysChanged() {
    for (int i = 0; i < PadKeys; ++i)
        if (padKey(i) != g_padKeyDown[i]) return true;
    return false;
}

bool padKeysHeld() {
    for (int i = 0; i < PadKeys; ++i)
        if (padKey(i)) return true;
    return false;
}

// The arrow keys (the D-pad in the menus) as a keyboard gives them to the window too: some of the game's
// menus (the first one, the options) move on its window's key messages, the others on DirectInput's. A key
// down, again while held as Windows repeats it (after 400 ms, every 80 ms), then up.
void padArrowMessages() {
    struct Arrow {
        int key;           // in g_padKeys
        WPARAM vk;
        UINT scan;
        bool down;
        DWORD next;        // the next repeat
    };
    static Arrow arrows[4] = {{2, VK_UP, 0x48, false, 0}, {3, VK_DOWN, 0x50, false, 0}, {4, VK_LEFT, 0x4b, false, 0},
                              {5, VK_RIGHT, 0x4d, false, 0}};
    if (!g_window) return;
    const DWORD now = GetTickCount();
    for (Arrow& a : arrows) {
        const bool want = padKey(a.key);
        const LPARAM base = 1 | LPARAM(a.scan) << 16 | LPARAM(1) << 24; // (once, its scan code, an extended key)
        if (want && !a.down) {
            PostMessageA(g_window, WM_KEYDOWN, a.vk, base);
            a.down = true;
            a.next = now + 400;
        } else if (want && int32_t(now - a.next) >= 0) {
            PostMessageA(g_window, WM_KEYDOWN, a.vk, base | LPARAM(1) << 30); // (a repeat: it was down)
            a.next = now + 80;
        } else if (!want && a.down) {
            PostMessageA(g_window, WM_KEYUP, a.vk, base | LPARAM(1) << 30 | LPARAM(1) << 31);
            a.down = false;
        }
    }
}

void pushKey(uint32_t event) {
    if (!g_block) return;
    g_block->keys[g_block->keyCount % SWE1R_PICTURE_KEYS] = event;
    MemoryBarrier();
    g_block->keyCount = g_block->keyCount + 1;
}

// ShowCursor calls made to show the pointer for the menu (the game may hide it while racing).
int g_cursorShown = 0;

void setMenu(bool open) {
    if (open == g_menu) return;
    g_menu = open;
    if (open) {
        int count;
        do {
            count = ShowCursor(TRUE);
            ++g_cursorShown; // undone when the menu closes
        } while (count < 0 && g_cursorShown < 16);
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
    } else {
        for (; g_cursorShown > 0; --g_cursorShown) ShowCursor(FALSE);
        SetCursor(nullptr); // (the game's own pointer again)
    }
    if (open) {
        menuCursor(g_gameCursor);
        g_buttons = 0;
        for (int i = 0; i < g_deviceCount; ++i) g_devices[i].haveHeld = false;
    }
    if (!open) g_menuHeld = false;
    if (g_block) {
        g_block->menuHeld = g_menuHeld ? 1u : 0u;
        g_block->menuOpen = open ? 1u : 0u;
    }
    logf("menu: EP1ReTraced's %s\n", open ? "open" : "closed");
}

// While EP1ReTraced runs (its menu closed): the keys that are EP1ReTraced's, not the game's. U, O and P (the
// wipe) but while a text is typed in the game (a racer's name); with the left Alt held, EP1ReTraced's shortcut letters (M P I R F H T L: some are the
// game's own, R repairs, I and L steer). DirectInput key codes.
bool tracerKey(DWORD dik) {
    if (!g_block || int32_t(GetTickCount() - g_block->producerAlive) >= 1000) return false;
    if ((dik == 0x16 || dik == 0x18 || dik == 0x19) && !game::typing()) return true; // U, O, P
    if (dik == 0x42) return true;                                 // F8 (opacity micromaps on or off)
    if (!(GetAsyncKeyState(VK_LMENU) & 0x8000)) return false;
    switch (dik) {
    case 0x32: case 0x19: case 0x17: case 0x13: case 0x21: case 0x23: case 0x14: case 0x26: return true; // M P I R F H T L
    default: return false;
    }
}

HRESULT WINAPI hookGetDeviceState(void* device, DWORD size, void* data) {
    const Table* t = tableOf(device);
    if (!t) return DIERR_GENERIC;
    HRESULT hr = t->getState(device, size, data);
    if (FAILED(hr) && data && size >= 256 && !g_menu) {
        // (the keyboard not the game's now, its window not in front: the controller's keys still, as its
        // joystick is read in the background too)
        Device* k = deviceOf(device);
        if (k && k->kind == Keyboard && padKeysHeld()) {
            std::memset(data, 0, size);
            hr = DI_OK;
        }
    }
    if (FAILED(hr) || !data) return hr;
    Device* d = deviceOf(device);
    if (!d) return hr;
    if (d->kind == Unknown) d->kind = kindOfSize(size);
    if (!g_menu) {
        // Controllers: their last state, for while the menu is open.
        if (d->kind == Other && size <= sizeof(d->held)) {
            std::memcpy(d->held, data, size);
            d->size = size;
            d->haveHeld = true;
        }
        if (d->kind == Keyboard && size >= 256) {
            BYTE* keys = static_cast<BYTE*>(data);
            for (DWORD k = 0; k < 256; ++k)
                if ((keys[k] & 0x80) && tracerKey(k)) keys[k] = 0; // (up, for the game)
            for (int i = 0; i < PadKeys; ++i)
                if (padKey(i)) keys[g_padKeys[i]] = 0x80; // (the controller's)
        }
        return hr;
    }
    if (d->kind == Mouse) {
        DIMOUSESTATE* m = static_cast<DIMOUSESTATE*>(data);
        g_wheel += m->lZ;
        g_buttons = (m->rgbButtons[0] & 0x80 ? 1u : 0u) | (m->rgbButtons[1] & 0x80 ? 2u : 0u) | (m->rgbButtons[2] & 0x80 ? 4u : 0u);
        std::memset(data, 0, size);
    } else if (d->kind == Keyboard) {
        std::memset(data, 0, size);
    } else if (d->haveHeld && d->size == size) {
        std::memcpy(data, d->held, size);
    }
    return hr;
}

HRESULT WINAPI hookGetDeviceData(void* device, DWORD itemSize, DIDEVICEOBJECTDATA* items, DWORD* count, DWORD flags) {
    const Table* t = tableOf(device);
    if (!t) return DIERR_GENERIC;
    const DWORD room = count ? *count : 0;
    HRESULT hr = t->getData(device, itemSize, items, count, flags);
    if (FAILED(hr) && items && count && !(flags & DIGDD_PEEK) && !g_menu) {
        // (the keyboard not the game's now, the game's window not in front: the controller's keys still)
        Device* k = deviceOf(device);
        if (k && k->kind == Keyboard && padKeysChanged()) {
            *count = 0;
            hr = DI_OK;
        }
    }
    if (FAILED(hr) || !items || !count || (flags & DIGDD_PEEK)) return hr;
    if (!g_menu) {
        Device* k = deviceOf(device);
        if (k && k->kind == Keyboard && itemSize >= sizeof(DIDEVICEOBJECTDATA)) {
            // (the controller's keys as the keyboard's events, when they change)
            for (int i = 0; i < PadKeys; ++i) {
                const bool want = padKey(i);
                if (want == g_padKeyDown[i] || *count >= room) continue;
                DIDEVICEOBJECTDATA* item = reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(items) + size_t(*count) * itemSize);
                std::memset(item, 0, itemSize);
                item->dwOfs = g_padKeys[i];
                item->dwData = want ? 0x80 : 0;
                item->dwTimeStamp = GetTickCount();
                ++*count;
                g_padKeyDown[i] = want;
            }
        }
        // The keyboard's events: EP1ReTraced's keys pressed left out (their releases kept: a key the game
        // saw pressed never stays down).
        Device* d = deviceOf(device);
        if (d && d->kind == Keyboard && itemSize >= sizeof(DWORD) * 2) {
            DWORD kept = 0;
            for (DWORD i = 0; i < *count; ++i) {
                BYTE* item = reinterpret_cast<BYTE*>(items) + size_t(i) * itemSize;
                const DWORD offset = *reinterpret_cast<const DWORD*>(item);
                const DWORD value = *reinterpret_cast<const DWORD*>(item + 4);
                if ((value & 0x80) && tracerKey(offset)) continue;
                if (kept != i) std::memmove(reinterpret_cast<BYTE*>(items) + size_t(kept) * itemSize, item, itemSize);
                ++kept;
            }
            *count = kept;
        }
        return hr;
    }
    Device* d = deviceOf(device);
    if (d && d->kind == Mouse && itemSize >= sizeof(DWORD) * 2) {
        // The mouse read event by event: the same movement and buttons.
        for (DWORD i = 0; i < *count; ++i) {
            const BYTE* item = reinterpret_cast<const BYTE*>(items) + size_t(i) * itemSize;
            const DWORD offset = *reinterpret_cast<const DWORD*>(item);
            const LONG value = *reinterpret_cast<const LONG*>(item + 4);
            if (offset == DIMOFS_Z) g_wheel += value;
            else if (offset >= DIMOFS_BUTTON0 && offset <= DIMOFS_BUTTON2) {
                const uint32_t bit = 1u << (offset - DIMOFS_BUTTON0);
                g_buttons = (value & 0x80) ? (g_buttons | bit) : (g_buttons & ~bit);
            }
        }
    }
    *count = 0; // the game hears nothing
    return hr;
}

HRESULT WINAPI hookSetDataFormat(void* device, const DIDATAFORMAT* format) {
    const Table* t = tableOf(device);
    if (!t) return DIERR_GENERIC;
    HRESULT hr = t->setFormat(device, format);
    if (SUCCEEDED(hr) && format) {
        if (Device* d = deviceOf(device)) d->kind = kindOfSize(format->dwDataSize);
    }
    return hr;
}

void patchSlot(void** vt, int slot, void* hook) {
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vt[slot] = hook;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
}

void hookTable(void* device) {
    void** vt = *static_cast<void***>(device);
    if (tableOf(device) || g_tableCount == 8 || vt[9] == reinterpret_cast<void*>(hookGetDeviceState)) return;
    Table& t = g_tables[g_tableCount++];
    t.vt = vt;
    t.getState = reinterpret_cast<GetDeviceState>(vt[9]);
    t.getData = reinterpret_cast<GetDeviceData>(vt[10]);
    t.setFormat = reinterpret_cast<SetDataFormat>(vt[11]);
    patchSlot(vt, 9, reinterpret_cast<void*>(hookGetDeviceState));
    patchSlot(vt, 10, reinterpret_cast<void*>(hookGetDeviceData));
    patchSlot(vt, 11, reinterpret_cast<void*>(hookSetDataFormat));
}

void setPhoto(bool on) {
    if (on == g_photo) return;
    g_photo = on;
    if (on) {
        while (ShowCursor(FALSE) >= 0 && g_photoHidden < 16) ++g_photoHidden;
        ++g_photoHidden;
    } else {
        for (; g_photoHidden > 0; --g_photoHidden) ShowCursor(TRUE);
        // (its Ctrl+click pointer gone with it)
        for (; g_selectShown > 0; --g_selectShown) ShowCursor(FALSE);
        g_photoSelecting = false;
        g_buttons = 0;
    }
    // Photo mode's mouse is how far the cursor moved from the window's middle (photoFrame): it starts
    // there, or the first frame would count the cursor's distance from it as a turn.
    RECT client;
    if (on && g_window && GetClientRect(g_window, &client)) {
        POINT middle{client.right / 2, client.bottom / 2};
        ClientToScreen(g_window, &middle);
        o_SetCursorPos(middle.x, middle.y);
    }
    if (g_block) {
        // (The count first: EP1ReTraced never sees photo mode with the last session's count.)
        g_block->mouseDelta[0] = g_block->mouseDelta[1] = 0;
        MemoryBarrier();
        g_block->photo = on ? 1u : 0u;
    }
    logf("photo: %s\n", on ? "on (the game stands still)" : "off");
}

LRESULT CALLBACK gameWindowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ACTIVATEAPP) {
        // Another program in front (Alt+Tab, a page opened from the menu): the menu closed meanwhile, open again on coming
        // back (left open, a click on the game in the taskbar did not bring it to the front); one held with Alt, closed.
        static bool reopen = false;
        logf("window: %s, the menu %s\n", wp ? "in front" : "behind another program", g_menuHeld ? "held" : g_menu ? "open" : "closed");
        if (!wp) {
            reopen = g_menu && !g_menuHeld;
            setMenu(false);
        } else if (reopen) {
            reopen = false;
            setMenu(true);
        }
    }
    if (msg == WM_SYSCOMMAND) logf("window: system command %04x\n", unsigned(wp & 0xFFF0));
    const bool keyDown = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    const bool keyUp = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    // Alt+F4: Windows' (the window's close, SC_CLOSE, to the game as from its own menu), whatever
    // is open (the menu held with Alt would take it).
    if ((msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && wp == VK_F4) {
        if (g_menuHeld) setMenu(false);
        return DefWindowProcA(w, msg, wp, lp);
    }
    // (The game's default keys use both Ctrls, never Alt: EP1ReTraced's is the left Alt.)
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU) return 0; // (Alt alone: no window menu, the game goes on)
    if (msg == WM_SYSCHAR) {
        // Alt+a letter: no beep, nothing typed (EP1ReTraced's shortcuts are the key presses).
        const wchar_t c = wchar_t(wp | 0x20);
        if (c == 'm' || c == 'p' || c == 'i' || c == 'r' || c == 'f' || c == 'h' || c == 't' || c == 'l' || g_menu) return 0;
    }
    if ((keyDown || keyUp) && wp == VK_MENU && !(lp & (1 << 24))) {
        // The left Alt held: EP1ReTraced's menu while it is (on its Keys tab, or the tab last chosen
        // that way), to look at or click in (Alt+click: a texture in or out of the selection); let
        // go, closed. (Then on, as any key.)
        if (keyDown && !(lp & (1 << 30)) && !g_menu) {
            g_menuHeld = true;
            setMenu(true);
        } else if (keyUp && g_menuHeld) {
            setMenu(false);
        }
    }
    if ((keyDown || keyUp) && (wp == 'O' || wp == 'P' || wp == 'U') && !(GetKeyState(VK_LMENU) & 0x8000) && !g_menu && g_block &&
        !game::typing() && int32_t(GetTickCount() - g_block->producerAlive) < 1000) {
        // O / P (EP1ReTraced there, its menu closed): the comparison to the game's own picture (original)
        // or to EP1ReTraced's (path traced); U to half and half. Held: once. (The game's default keys use
        // none of them.)
        if (keyDown && !(lp & (1 << 30))) {
            if (wp == 'O') g_block->originalRequests = g_block->originalRequests + 1;
            else if (wp == 'U') g_block->halfRequests = g_block->halfRequests + 1;
            else g_block->pathTracedRequests = g_block->pathTracedRequests + 1;
        }
        return 0;
    }
    if (keyDown && !(lp & (1 << 30)) && wp == 'F' && !(GetKeyState(VK_LMENU) & 0x8000) && !g_menu && g_block &&
        g_block->padDriving && !game::typing() && int32_t(GetTickCount() - g_block->producerAlive) < 1000) {
        // F while driving: EP1ReTraced's headlights on or off (none of the game's default keys; on to the game too, should
        // the player have given it one).
        g_block->lampRequests = g_block->lampRequests + 1;
    }
    if ((keyDown || keyUp) && (GetKeyState(VK_LMENU) & 0x8000) &&
        (wp == 'M' || wp == 'P' || wp == 'I' || wp == 'R' || wp == 'F' || wp == 'T' || wp == 'L')) {
        // EP1ReTraced's shortcuts with the left Alt, as on its own (the game never sees them): M its
        // menu, P photo mode, I its picture saved, R video recording, F its stats, T a tag in the
        // session capture, L the session capture on and off.
        if (keyDown && !(lp & (1 << 30))) {
            switch (wp) {
            case 'M':
                if (g_menuHeld) { // (held open: now open for good)
                    g_menuHeld = false;
                    if (g_block) g_block->menuHeld = 0u;
                } else {
                    setMenu(!g_menu);
                }
                break;
            case 'P':
                // (on only with EP1ReTraced there: photo mode is its picture; off always)
                if (g_photo || (g_block && int32_t(GetTickCount() - g_block->producerAlive) < 1000)) setPhoto(!g_photo);
                break;
            case 'T': record::mark(); break;
            case 'L': record::toggle(); break;
            default:
                if (!g_block) break;
                if (wp == 'F') g_block->statsShown = g_block->statsShown ? 0u : 1u;
                else if (wp == 'I') g_block->pictureRequests = g_block->pictureRequests + 1;
                else if (wp == 'R') g_block->recordToggles = g_block->recordToggles + 1;
                break;
            }
        }
        return 0;
    }
    if (g_photo && !g_menu) {
        // Photo mode: the keys are EP1ReTraced's (it flies), the wheel its speed; the pointer hidden.
        if (keyDown || keyUp) {
            pushKey(uint32_t(wp & 0xffff) | (keyDown ? SWE1R_KEY_DOWN : 0u));
            return 0;
        }
        if (msg == WM_MOUSEWHEEL) {
            g_wheel += GET_WHEEL_DELTA_WPARAM(wp);
            return 0;
        }
        if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_CHAR || msg == WM_SYSCHAR) return 0;
        if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
            SetCursor(g_photoSelecting ? LoadCursor(nullptr, IDC_ARROW) : nullptr); // (Alt held: the pointer picks)
            return TRUE;
        }
    }
    if (g_menu) {
        if (msg == WM_CHAR || msg == WM_SYSCHAR) {
            if (wp >= 32) pushKey(SWE1R_KEY_CHAR | uint32_t(wp & 0xffff));
            return 0;
        }
        if (keyDown || keyUp) {
            pushKey(uint32_t(wp & 0xffff) | (keyDown ? SWE1R_KEY_DOWN : 0u));
            return 0;
        }
        if (msg == WM_MOUSEWHEEL && g_photo) g_wheel += GET_WHEEL_DELTA_WPARAM(wp); // (the game stands still: no DirectInput)
        if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_DEADCHAR) return 0;
        // The Windows arrow is the menu's pointer.
        if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            return TRUE;
        }
    }
    if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
        SetCursor(nullptr); // (the game draws its own pointer, in the menus that have one)
        return TRUE;
    }
    return CallWindowProcA(g_gameProc, w, msg, wp, lp);
}

} // namespace

void install() {
    static bool done = false;
    if (done) return;
    done = true;
    // Devices of our own, only to reach the method tables the game's devices will share.
    HMODULE dinput = LoadLibraryA("dinput.dll");
    using Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, LPDIRECTINPUTA*, LPUNKNOWN);
    Create create = dinput ? reinterpret_cast<Create>(GetProcAddress(dinput, "DirectInputCreateA")) : nullptr;
    LPDIRECTINPUTA di = nullptr;
    if (!create || FAILED(create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, &di, nullptr)) || !di) {
        logf("input: no DirectInput, EP1ReTraced's menu gets no input\n");
        return;
    }
    vpad::install(reinterpret_cast<IDirectInputA*>(di)); // (the EP1ReTraced Gamepad among the game's devices)
    for (const GUID* kind : {&GUID_SysKeyboard, &GUID_SysMouse}) {
        LPDIRECTINPUTDEVICEA device = nullptr;
        if (FAILED(di->CreateDevice(*kind, &device, nullptr)) || !device) continue;
        hookTable(device);
        for (const IID* iid : {&IID_IDirectInputDevice2A, &IID_IDirectInputDevice7A}) {
            void* other = nullptr;
            if (SUCCEEDED(device->QueryInterface(*iid, &other)) && other) hookTable(other);
        }
    }
    logf("input: %d DirectInput method tables hooked\n", g_tableCount);
    if (void* p = patchImport("user32.dll", "GetCursorPos", reinterpret_cast<void*>(hookGetCursorPos)))
        o_GetCursorPos = reinterpret_cast<GetCursorPosFn>(p);
    if (void* p = patchImport("user32.dll", "SetCursorPos", reinterpret_cast<void*>(hookSetCursorPos)))
        o_SetCursorPos = reinterpret_cast<SetCursorPosFn>(p);
}

void attach(HWND window) {
    if (g_gameProc || !window) return;
    g_window = window;
    g_gameProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrA(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(gameWindowProc)));
}

void setBlock(Swe1rPicture* block) {
    g_block = block;
    vpad::setBlock(block);
}

void frame(UINT width, UINT height) {
    g_width = width;
    g_height = height;
    display::keepOffTop(g_window);
    vpad::setHeld(g_menu || g_photo);
    vpad::frame(); // (the game's force feedback, into rumble)
    if (!g_block) return;
    padArrowMessages();
    if ((g_menu || g_photoSelecting) && g_window) {
        // The Windows pointer, through the window's picture (shown as large as it fits, centred).
        POINT p;
        Shown s;
        if (o_GetCursorPos(&p) && ScreenToClient(g_window, &p) && shownPicture(s)) {
            g_cursor[0] = (float(p.x) - s.left) * float(width) / s.width;
            g_cursor[1] = (float(p.y) - s.top) * float(height) / s.height;
        }
    }
    if (g_cursor[0] < 0) g_cursor[0] = 0;
    if (g_cursor[1] < 0) g_cursor[1] = 0;
    if (g_cursor[0] > float(width - 1)) g_cursor[0] = float(width - 1);
    if (g_cursor[1] > float(height - 1)) g_cursor[1] = float(height - 1);
    g_block->cursor[0] = int32_t(g_cursor[0]);
    g_block->cursor[1] = int32_t(g_cursor[1]);
    g_block->buttons = g_buttons;
    g_block->wheel = g_wheel;
    // EP1ReTraced's own close button, or its menu opened as the game starts.
    if (const uint32_t request = g_block->menuRequest) {
        g_block->menuRequest = 0;
        // (3: only the program in front may let another one come to the front, until the next click)
        if (request == 3) AllowSetForegroundWindow(ASFW_ANY);
        else setMenu(request == 2);
    }
    // Held open, the left Alt let go unseen (the window lost the focus meanwhile): closed.
    if (g_menuHeld && !(GetAsyncKeyState(VK_LMENU) & 0x8000)) setMenu(false);
    g_block->menuOpen = g_menu ? 1u : 0u;
    g_block->menuHeld = g_menuHeld ? 1u : 0u;
}

bool menuOpen() { return g_menu; }

bool photo() { return g_photo; }

void endPhoto() { setPhoto(false); }

void photoFrame() {
    // EP1ReTraced gone (quit, crashed): photo mode ends, the game goes on (else it stands still on black).
    if (g_photo && (!g_block || int32_t(GetTickCount() - g_block->producerAlive) >= 3000)) {
        logf("photo: EP1ReTraced is gone, photo mode ends\n");
        setPhoto(false);
        return;
    }
    if (!g_photo || !g_window || !g_block || GetForegroundWindow() != g_window) return;
    // Alt held (the menu closed): the pointer shown, where it is, for EP1ReTraced's Alt+click; let go,
    // hidden again and back in the middle (the view's turn counts from there: no jump).
    const bool selecting = !g_menu && (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
    if (selecting != g_photoSelecting) {
        g_photoSelecting = selecting;
        if (selecting) {
            int count;
            do {
                count = ShowCursor(TRUE);
                ++g_selectShown;
            } while (count < 0 && g_selectShown < 16);
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
        } else {
            for (; g_selectShown > 0; --g_selectShown) ShowCursor(FALSE);
            g_buttons = 0;
            RECT c;
            if (GetClientRect(g_window, &c)) {
                POINT middle{c.right / 2, c.bottom / 2};
                ClientToScreen(g_window, &middle);
                o_SetCursorPos(middle.x, middle.y);
            }
        }
    }
    if (g_menu || g_photoSelecting) {
        // The game stands still, so its DirectInput mouse is not read: the menu's buttons from
        // Windows (the wheel comes as messages).
        g_buttons = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1u : 0u) | ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) ? 2u : 0u) |
                    ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) ? 4u : 0u);
        return;
    }
    RECT client;
    if (!GetClientRect(g_window, &client)) return;
    POINT middle{client.right / 2, client.bottom / 2};
    ClientToScreen(g_window, &middle);
    POINT p;
    if (!o_GetCursorPos(&p)) return;
    g_block->mouseDelta[0] = g_block->mouseDelta[0] + (p.x - middle.x);
    g_block->mouseDelta[1] = g_block->mouseDelta[1] + (p.y - middle.y);
    o_SetCursorPos(middle.x, middle.y);
}

} // namespace input
