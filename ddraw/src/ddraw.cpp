// The DirectDraw object, palettes, clippers and the DLL's exports.
#include "display.h"
#include "game.h"
#include "input.h"
#include "objects.h"
#include "render.h"
#include "surface.h"

#include <cstring>

DirectDraw::DirectDraw() {
    v1.owner = this;
    v2.owner = this;
}

DirectDraw::~DirectDraw() {
    if (direct3D) direct3D->owner = nullptr;
}

HRESULT DirectDraw::QueryInterface(REFIID riid, LPVOID* out) {
    logf("IDirectDraw::QueryInterface {%08lX-...}\n", riid.Data1);
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid == IID_IUnknown || riid == IID_IDirectDraw) *out = static_cast<IDirectDraw*>(&v1);
    else if (riid == IID_IDirectDraw2) *out = static_cast<IDirectDraw2*>(&v2);
    else if (riid == IID_IDirectDraw4) *out = static_cast<IDirectDraw4*>(this);
    else if (riid == IID_IDirect3D3) {
        if (!direct3D) {
            direct3D = new Direct3D();
            direct3D->owner = this;
        } else {
            direct3D->AddRef();
        }
        *out = static_cast<IDirect3D3*>(direct3D);
        InterlockedIncrement(&refs); // Direct3D keeps the object alive
        return S_OK;
    }
    if (!*out) {
        logf("IDirectDraw::QueryInterface: unsupported interface {%08lX-...}\n", riid.Data1);
        return E_NOINTERFACE;
    }
    static_cast<IUnknown*>(*out)->AddRef();
    return S_OK;
}

HRESULT DirectDraw::SetCooperativeLevel(HWND w, DWORD flags) {
    window = w;
    cooperation = flags;
    logf("SetCooperativeLevel(%p, %#lx)\n", w, flags);
    if (w && (flags & DDSCL_FULLSCREEN)) {
        // Borderless over the monitor, or a window, as EP1ReTraced's settings say (no display mode change).
        display::placeWindow(w);
        game::launchTracer(w);
        input::attach(w);
    }
    return DD_OK;
}

HRESULT DirectDraw::SetDisplayMode(DWORD w, DWORD h, DWORD bpp, DWORD, DWORD) {
    logf("SetDisplayMode(%lu x %lu x %lu)\n", w, h, bpp);
    modeWidth = w;
    modeHeight = h;
    modeBits = bpp;
    g_renderer.resize(w, h);
    return DD_OK;
}

HRESULT DirectDraw::GetDisplayMode(LPDDSURFACEDESC2 d) {
    if (!d) return DDERR_INVALIDPARAMS;
    std::memset(d, 0, sizeof(*d));
    d->dwSize = sizeof(*d);
    d->dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
    d->dwWidth = modeWidth;
    d->dwHeight = modeHeight;
    d->lPitch = LONG(modeWidth * 2);
    d->dwRefreshRate = 60;
    d->ddpfPixelFormat = format565();
    return DD_OK;
}

HRESULT DirectDraw::EnumDisplayModes(DWORD, LPDDSURFACEDESC2, LPVOID context, LPDDENUMMODESCALLBACK2 callback) {
    if (!callback) return DDERR_INVALIDPARAMS;
    // The resolution EP1ReTraced's settings give the game (its only mode: its menu cannot change it).
    if (display::width()) {
        DDSURFACEDESC2 d{};
        d.dwSize = sizeof(d);
        d.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
        d.dwWidth = display::width();
        d.dwHeight = display::height();
        d.lPitch = LONG(d.dwWidth * 2);
        d.dwRefreshRate = 60;
        d.ddpfPixelFormat = format565();
        callback(&d, context);
        return DD_OK;
    }
    // 16-bit modes (the game's own), up to the screen's size.
    static const DWORD modes[][2] = {{640, 480},   {800, 600},   {1024, 768},  {1280, 720},  {1280, 960},
                                     {1280, 1024}, {1600, 900},  {1600, 1200}, {1920, 1080}, {1920, 1200},
                                     {2560, 1440}, {3840, 2160}};
    for (const auto& m : modes) {
        DDSURFACEDESC2 d{};
        d.dwSize = sizeof(d);
        d.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
        d.dwWidth = m[0];
        d.dwHeight = m[1];
        d.lPitch = LONG(m[0] * 2);
        d.dwRefreshRate = 60;
        d.ddpfPixelFormat = format565();
        if (callback(&d, context) == DDENUMRET_CANCEL) break;
    }
    return DD_OK;
}

HRESULT DirectDraw::GetCaps(LPDDCAPS hal, LPDDCAPS hel) {
    logf("GetCaps(%p, %p)\n", hal, hel);
    for (LPDDCAPS c : {hal, hel}) {
        if (!c) continue;
        const DWORD size = c->dwSize ? c->dwSize : sizeof(DDCAPS);
        std::memset(c, 0, size);
        c->dwSize = size;
        c->dwCaps = DDCAPS_3D | DDCAPS_BLT | DDCAPS_BLTCOLORFILL | DDCAPS_BLTDEPTHFILL | DDCAPS_BLTSTRETCH | DDCAPS_COLORKEY |
                    DDCAPS_ZBLTS | DDCAPS_CANBLTSYSMEM | DDCAPS_CANCLIP;
        c->dwCaps2 = DDCAPS2_WIDESURFACES | DDCAPS2_NOPAGELOCKREQUIRED | DDCAPS2_CANRENDERWINDOWED;
        c->dwCKeyCaps = DDCKEYCAPS_SRCBLT;
        c->dwVidMemTotal = 512u << 20;
        c->dwVidMemFree = 512u << 20;
        c->ddsOldCaps.dwCaps = DDSCAPS_3DDEVICE | DDSCAPS_BACKBUFFER | DDSCAPS_COMPLEX | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER |
                               DDSCAPS_OFFSCREENPLAIN | DDSCAPS_PRIMARYSURFACE | DDSCAPS_SYSTEMMEMORY | DDSCAPS_TEXTURE |
                               DDSCAPS_VIDEOMEMORY | DDSCAPS_ZBUFFER | DDSCAPS_MIPMAP;
        if (size >= offsetof(DDCAPS, ddsCaps) + sizeof(DDSCAPS2)) c->ddsCaps.dwCaps = c->ddsOldCaps.dwCaps;
    }
    return DD_OK;
}

HRESULT DirectDraw::GetAvailableVidMem(LPDDSCAPS2, LPDWORD total, LPDWORD free) {
    if (total) *total = 512u << 20;
    if (free) *free = 512u << 20;
    return DD_OK;
}

HRESULT DirectDraw::V2::GetAvailableVidMem(LPDDSCAPS, LPDWORD total, LPDWORD free) {
    if (total) *total = 512u << 20;
    if (free) *free = 512u << 20;
    return DD_OK;
}

HRESULT DirectDraw::GetMonitorFrequency(LPDWORD f) {
    if (f) *f = 60;
    return DD_OK;
}

HRESULT DirectDraw::GetVerticalBlankStatus(LPBOOL b) {
    if (b) *b = TRUE;
    return DD_OK;
}

HRESULT DirectDraw::GetDeviceIdentifier(LPDDDEVICEIDENTIFIER id, DWORD) {
    logf("GetDeviceIdentifier\n");
    if (!id) return DDERR_INVALIDPARAMS;
    std::memset(id, 0, sizeof(*id));
    std::strcpy(id->szDriver, "ep1retraced_ddraw.dll");
    std::strcpy(id->szDescription, "EP1ReTraced (Direct3D 11)");
    return DD_OK;
}

HRESULT DirectDraw::CreateSurface(LPDDSURFACEDESC2 d, LPDIRECTDRAWSURFACE4* out, IUnknown*) {
    if (!d || !out) return DDERR_INVALIDPARAMS;
    DDSURFACEDESC2 desc = *d;
    const DWORD caps = desc.ddsCaps.dwCaps;
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        desc.dwWidth = modeWidth;
        desc.dwHeight = modeHeight;
        desc.ddsCaps.dwCaps |= DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE;
        Surface* primary = new Surface(SurfaceKind::Primary, desc);
        if (g_renderer.ready()) g_renderer.resize(modeWidth, modeHeight);
        else if (!g_renderer.init(window, modeWidth, modeHeight)) logf("renderer: could not start\n");
        if ((desc.dwFlags & DDSD_BACKBUFFERCOUNT) && desc.dwBackBufferCount) {
            DDSURFACEDESC2 back = desc;
            back.dwFlags &= ~DDSD_BACKBUFFERCOUNT;
            back.ddsCaps.dwCaps = (caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE)) | DDSCAPS_BACKBUFFER |
                                  DDSCAPS_3DDEVICE | DDSCAPS_FLIP | DDSCAPS_VIDEOMEMORY;
            primary->backBuffer = new Surface(SurfaceKind::BackBuffer, back);
        }
        logf("primary %lux%lu, %s back buffer\n", desc.dwWidth, desc.dwHeight, primary->backBuffer ? "a" : "no");
        *out = primary;
        return DD_OK;
    }
    if (!(desc.dwFlags & DDSD_WIDTH) || !(desc.dwFlags & DDSD_HEIGHT)) {
        desc.dwWidth = modeWidth;
        desc.dwHeight = modeHeight;
    }
    SurfaceKind kind = (caps & DDSCAPS_ZBUFFER)   ? SurfaceKind::ZBuffer
                       : (caps & DDSCAPS_TEXTURE) ? SurfaceKind::Texture
                                                  : SurfaceKind::Offscreen;
    Surface* s = new Surface(kind, desc);
    // Mipmaps: a chain of halves.
    if (kind == SurfaceKind::Texture && (desc.dwFlags & DDSD_MIPMAPCOUNT) && desc.dwMipMapCount > 1) {
        Surface* level = s;
        DDSURFACEDESC2 m = desc;
        for (DWORD i = 1; i < desc.dwMipMapCount; ++i) {
            m.dwWidth = m.dwWidth > 1 ? m.dwWidth / 2 : 1;
            m.dwHeight = m.dwHeight > 1 ? m.dwHeight / 2 : 1;
            level->nextMip = new Surface(SurfaceKind::Texture, m);
            level = level->nextMip;
        }
    }
    *out = s;
    return DD_OK;
}

HRESULT DirectDraw::CreatePalette(DWORD, LPPALETTEENTRY entries, LPDIRECTDRAWPALETTE* out, IUnknown*) {
    if (!out) return DDERR_INVALIDPARAMS;
    Palette* p = new Palette();
    if (entries) std::memcpy(p->entries, entries, sizeof(p->entries));
    *out = p;
    return DD_OK;
}

HRESULT DirectDraw::CreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = new Clipper();
    return DD_OK;
}

// ---------------------------------------------------------------- palette, clipper

HRESULT Palette::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirectDrawPalette) {
        *out = static_cast<IDirectDrawPalette*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

HRESULT Palette::GetCaps(LPDWORD caps) {
    if (caps) *caps = DDPCAPS_8BIT | DDPCAPS_ALLOW256;
    return DD_OK;
}

HRESULT Palette::GetEntries(DWORD, DWORD start, DWORD count, LPPALETTEENTRY e) {
    if (!e || start + count > 256) return DDERR_INVALIDPARAMS;
    std::memcpy(e, entries + start, count * sizeof(PALETTEENTRY));
    return DD_OK;
}

HRESULT Palette::SetEntries(DWORD, DWORD start, DWORD count, LPPALETTEENTRY e) {
    if (!e || start + count > 256) return DDERR_INVALIDPARAMS;
    std::memcpy(entries + start, e, count * sizeof(PALETTEENTRY));
    return DD_OK;
}

HRESULT Clipper::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirectDrawClipper) {
        *out = static_cast<IDirectDrawClipper*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

HRESULT Clipper::GetHWnd(HWND* w) {
    if (w) *w = window;
    return DD_OK;
}

HRESULT Clipper::SetHWnd(DWORD, HWND w) {
    window = w;
    return DD_OK;
}

HRESULT Clipper::IsClipListChanged(BOOL* b) {
    if (b) *b = FALSE;
    return DD_OK;
}

// ---------------------------------------------------------------- exports

extern "C" HRESULT WINAPI DirectDrawCreate(GUID*, LPDIRECTDRAW* out, IUnknown*) {
    logf("DirectDrawCreate\n");
    game::start();
    if (!out) return DDERR_INVALIDPARAMS;
    DirectDraw* dd = new DirectDraw();
    dd->v1.refs = 1; // the one reference (refs) is this interface's
    *out = static_cast<IDirectDraw*>(&dd->v1);
    return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawCreateEx(GUID*, LPVOID* out, REFIID, IUnknown*) {
    if (out) *out = nullptr;
    return notImplemented("DirectDrawCreateEx");
}

extern "C" HRESULT WINAPI DirectDrawEnumerateA(LPDDENUMCALLBACKA callback, LPVOID context) {
    if (callback) callback(nullptr, const_cast<LPSTR>("Primary Display Driver"), const_cast<LPSTR>("display"), context);
    return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateExA(LPDDENUMCALLBACKEXA callback, LPVOID context, DWORD) {
    if (callback) callback(nullptr, const_cast<LPSTR>("Primary Display Driver"), const_cast<LPSTR>("display"), context, nullptr);
    return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawCreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = new Clipper();
    return DD_OK;
}
