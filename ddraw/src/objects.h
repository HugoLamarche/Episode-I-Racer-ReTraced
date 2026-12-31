// The DirectDraw object (and its older interfaces), Direct3D, the device, viewports, palettes and
// clippers: what the game creates.
#pragma once

#include "stubs.h"

struct Surface;
struct Direct3D;

// Reference counting shared by every COM object here.
template <typename Base> struct Counted : Base {
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return ULONG(n < 0 ? 0 : n);
    }
    volatile LONG refs = 1;
};

struct DirectDraw : Counted<Stub_IDirectDraw4> {
    // The same object as IDirectDraw (what DirectDrawCreate gives) and IDirectDraw2.
    struct V1 : Stub_IDirectDraw {
        DirectDraw* owner = nullptr;
        volatile LONG refs = 0;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override { return owner->QueryInterface(riid, out); }
        ULONG STDMETHODCALLTYPE AddRef() override { return owner->retain(refs); }
        ULONG STDMETHODCALLTYPE Release() override { return owner->drop(refs); }
        HRESULT STDMETHODCALLTYPE GetCaps(LPDDCAPS hal, LPDDCAPS hel) override { return owner->GetCaps(hal, hel); }
        HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND w, DWORD f) override { return owner->SetCooperativeLevel(w, f); }
        HRESULT STDMETHODCALLTYPE SetDisplayMode(DWORD w, DWORD h, DWORD bpp) override { return owner->SetDisplayMode(w, h, bpp, 0, 0); }
        HRESULT STDMETHODCALLTYPE RestoreDisplayMode() override { return owner->RestoreDisplayMode(); }
    } v1;
    struct V2 : Stub_IDirectDraw2 {
        DirectDraw* owner = nullptr;
        volatile LONG refs = 0;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override { return owner->QueryInterface(riid, out); }
        ULONG STDMETHODCALLTYPE AddRef() override { return owner->retain(refs); }
        ULONG STDMETHODCALLTYPE Release() override { return owner->drop(refs); }
        HRESULT STDMETHODCALLTYPE GetCaps(LPDDCAPS hal, LPDDCAPS hel) override { return owner->GetCaps(hal, hel); }
        HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND w, DWORD f) override { return owner->SetCooperativeLevel(w, f); }
        HRESULT STDMETHODCALLTYPE SetDisplayMode(DWORD w, DWORD h, DWORD bpp, DWORD r, DWORD f) override { return owner->SetDisplayMode(w, h, bpp, r, f); }
        HRESULT STDMETHODCALLTYPE RestoreDisplayMode() override { return owner->RestoreDisplayMode(); }
        HRESULT STDMETHODCALLTYPE GetAvailableVidMem(LPDDSCAPS caps, LPDWORD total, LPDWORD free) override;
    } v2;

    DirectDraw();
    ~DirectDraw() override;

    // Each interface counts its own references, as DirectDraw's do (the game releases IDirectDraw
    // after getting IDirectDraw4 and wants 0 back); the object lives while any is held (refs).
    volatile LONG refs4 = 0;
    ULONG retain(volatile LONG& count) {
        InterlockedIncrement(&refs);
        return ULONG(InterlockedIncrement(&count));
    }
    ULONG drop(volatile LONG& count) {
        const LONG n = InterlockedDecrement(&count);
        if (InterlockedDecrement(&refs) == 0) delete this;
        return ULONG(n < 0 ? 0 : n);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return retain(refs4); }
    ULONG STDMETHODCALLTYPE Release() override { return drop(refs4); }

    HWND window = nullptr;
    DWORD cooperation = 0;
    DWORD modeWidth = 640, modeHeight = 480, modeBits = 16;
    Direct3D* direct3D = nullptr;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE CreateClipper(DWORD, LPDIRECTDRAWCLIPPER*, IUnknown*) override;
    HRESULT STDMETHODCALLTYPE CreatePalette(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*, IUnknown*) override;
    HRESULT STDMETHODCALLTYPE CreateSurface(LPDDSURFACEDESC2, LPDIRECTDRAWSURFACE4*, IUnknown*) override;
    HRESULT STDMETHODCALLTYPE EnumDisplayModes(DWORD, LPDDSURFACEDESC2, LPVOID, LPDDENUMMODESCALLBACK2) override;
    HRESULT STDMETHODCALLTYPE FlipToGDISurface() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDCAPS, LPDDCAPS) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(LPDDSURFACEDESC2) override;
    HRESULT STDMETHODCALLTYPE GetMonitorFrequency(LPDWORD f) override;
    HRESULT STDMETHODCALLTYPE GetVerticalBlankStatus(LPBOOL b) override;
    HRESULT STDMETHODCALLTYPE RestoreDisplayMode() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND, DWORD) override;
    HRESULT STDMETHODCALLTYPE SetDisplayMode(DWORD, DWORD, DWORD, DWORD, DWORD) override;
    HRESULT STDMETHODCALLTYPE WaitForVerticalBlank(DWORD, HANDLE) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetAvailableVidMem(LPDDSCAPS2, LPDWORD, LPDWORD) override;
    HRESULT STDMETHODCALLTYPE RestoreAllSurfaces() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceIdentifier(LPDDDEVICEIDENTIFIER, DWORD) override;
};

struct Palette : Counted<Stub_IDirectDrawPalette> {
    PALETTEENTRY entries[256]{};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE GetCaps(LPDWORD caps) override;
    HRESULT STDMETHODCALLTYPE GetEntries(DWORD, DWORD, DWORD, LPPALETTEENTRY) override;
    HRESULT STDMETHODCALLTYPE SetEntries(DWORD, DWORD, DWORD, LPPALETTEENTRY) override;
};

struct Clipper : Counted<Stub_IDirectDrawClipper> {
    HWND window = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE GetHWnd(HWND* w) override;
    HRESULT STDMETHODCALLTYPE SetHWnd(DWORD, HWND w) override;
    HRESULT STDMETHODCALLTYPE IsClipListChanged(BOOL* b) override;
};

struct Direct3D : Counted<Stub_IDirect3D3> {
    DirectDraw* owner = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE EnumDevices(LPD3DENUMDEVICESCALLBACK, LPVOID) override;
    HRESULT STDMETHODCALLTYPE CreateViewport(LPDIRECT3DVIEWPORT3*, LPUNKNOWN) override;
    HRESULT STDMETHODCALLTYPE CreateDevice(REFCLSID, LPDIRECTDRAWSURFACE4, LPDIRECT3DDEVICE3*, LPUNKNOWN) override;
    HRESULT STDMETHODCALLTYPE EnumZBufferFormats(REFCLSID, LPD3DENUMPIXELFORMATSCALLBACK, LPVOID) override;
    HRESULT STDMETHODCALLTYPE EvictManagedTextures() override { return D3D_OK; }
};

struct Viewport : Counted<Stub_IDirect3DViewport3> {
    D3DVIEWPORT2 data{};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE Initialize(LPDIRECT3D) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetViewport(LPD3DVIEWPORT) override;
    HRESULT STDMETHODCALLTYPE SetViewport(LPD3DVIEWPORT) override;
    HRESULT STDMETHODCALLTYPE GetViewport2(LPD3DVIEWPORT2) override;
    HRESULT STDMETHODCALLTYPE SetViewport2(LPD3DVIEWPORT2) override;
    HRESULT STDMETHODCALLTYPE Clear(DWORD, LPD3DRECT, DWORD) override;
    HRESULT STDMETHODCALLTYPE Clear2(DWORD, LPD3DRECT, DWORD, D3DCOLOR, D3DVALUE, DWORD) override;
    HRESULT STDMETHODCALLTYPE SetBackground(D3DMATERIALHANDLE) override { return D3D_OK; }
};

struct Device : Counted<Stub_IDirect3DDevice3> {
    Direct3D* direct3D = nullptr;
    Surface* target = nullptr;
    Viewport* viewport = nullptr;
    DWORD lightStates[16]{};
    D3DMATRIX transforms[4]{};
    ~Device() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE GetCaps(LPD3DDEVICEDESC, LPD3DDEVICEDESC) override;
    HRESULT STDMETHODCALLTYPE GetStats(LPD3DSTATS) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE AddViewport(LPDIRECT3DVIEWPORT3) override;
    HRESULT STDMETHODCALLTYPE DeleteViewport(LPDIRECT3DVIEWPORT3) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EnumTextureFormats(LPD3DENUMPIXELFORMATSCALLBACK, LPVOID) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(LPDIRECT3D3*) override;
    HRESULT STDMETHODCALLTYPE SetCurrentViewport(LPDIRECT3DVIEWPORT3) override;
    HRESULT STDMETHODCALLTYPE GetCurrentViewport(LPDIRECT3DVIEWPORT3*) override;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(LPDIRECTDRAWSURFACE4, DWORD) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(LPDIRECTDRAWSURFACE4*) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE, LPDWORD) override;
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE, DWORD) override;
    HRESULT STDMETHODCALLTYPE GetLightState(D3DLIGHTSTATETYPE, LPDWORD) override;
    HRESULT STDMETHODCALLTYPE SetLightState(D3DLIGHTSTATETYPE, DWORD) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, LPD3DMATRIX) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE, LPD3DMATRIX) override;
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE, LPD3DMATRIX) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE, DWORD, LPVOID, DWORD, DWORD) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE, DWORD, LPVOID, DWORD, LPWORD, DWORD, DWORD) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(LPD3DCLIPSTATUS) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipStatus(LPD3DCLIPSTATUS) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD, LPDIRECT3DTEXTURE2*) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD, LPDIRECT3DTEXTURE2) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, LPDWORD) override;
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD, D3DTEXTURESTAGESTATETYPE, DWORD) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(LPDWORD passes) override;
};

// What the device offers (the game reads its caps from EnumDevices / GetCaps).
void deviceDescription(D3DDEVICEDESC& desc);
