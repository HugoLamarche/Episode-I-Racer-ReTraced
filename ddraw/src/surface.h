// DirectDraw surfaces. Their pixels live on the CPU in the format the game asked for, except the
// back buffer's, which live on the GPU (the Renderer's render target): locking it reads them back.
// Textures get a GPU copy, refreshed when their pixels change.
#pragma once

#include "stubs.h"

#include <vector>

struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;

enum class SurfaceKind { Primary, BackBuffer, ZBuffer, Texture, Offscreen };

struct Surface : Stub_IDirectDrawSurface4 {
    // The same surface as a Direct3D texture (QueryInterface IID_IDirect3DTexture2).
    struct Texture : Stub_IDirect3DTexture2 {
        Surface* owner = nullptr;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override { return owner->QueryInterface(riid, out); }
        ULONG STDMETHODCALLTYPE AddRef() override { return owner->AddRef(); }
        ULONG STDMETHODCALLTYPE Release() override { return owner->Release(); }
        HRESULT STDMETHODCALLTYPE GetHandle(LPDIRECT3DDEVICE2, LPD3DTEXTUREHANDLE handle) override;
        HRESULT STDMETHODCALLTYPE PaletteChanged(DWORD, DWORD) override { return DD_OK; }
        HRESULT STDMETHODCALLTYPE Load(LPDIRECT3DTEXTURE2 source) override;
    } texture;

    Surface(SurfaceKind kind, const DDSURFACEDESC2& desc);
    ~Surface() override;
    static Surface* fromTexture(IDirect3DTexture2* t) { return t ? static_cast<Texture*>(t)->owner : nullptr; }

    SurfaceKind kind;
    DDSURFACEDESC2 desc{};
    std::vector<uint8_t> pixels; // desc.lPitch * height (not used for the back buffer's colour)
    Surface* backBuffer = nullptr; // the primary's
    Surface* zBuffer = nullptr;    // attached to the back buffer
    Surface* nextMip = nullptr;
    DDCOLORKEY sourceKey{};
    bool hasSourceKey = false;
    bool locked = false, lockedReadOnly = false;
    // The back buffer's: the renderer's colour count when these pixels were last the same as its (read back or
    // written: none read again until it changes), and the pixels as locked (only the rows and columns that
    // changed written back at the unlock).
    uint64_t syncedAt = 0;
    std::vector<uint8_t> lockedPixels;
    // A texture's GPU copy (Renderer::textureView).
    ID3D11Texture2D* gpu = nullptr;
    ID3D11ShaderResourceView* gpuView = nullptr;
    bool dirty = true;
    uint64_t contentHash = 0; // of its pixels as last made into its GPU copy (a recording names it so)
    uint32_t heldFrame = 0;   // a held draw of that frame uses its GPU copy (changed: a new copy, see Renderer::holding)
    bool rgbaPixels = false;  // its pixels are RGBA8 already (a recording's picture played back)
    HDC dc = nullptr;
    HBITMAP dcBitmap = nullptr;
    void* dcBits = nullptr;

    // Its pixels as RGBA8 (the source colour key made transparent).
    void toRgba(std::vector<uint32_t>& out) const;
    UINT bytesPerPixel() const { return desc.ddpfPixelFormat.dwRGBBitCount / 8; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* out) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override;
    // IDirectDrawSurface4
    HRESULT STDMETHODCALLTYPE AddAttachedSurface(LPDIRECTDRAWSURFACE4) override;
    HRESULT STDMETHODCALLTYPE Blt(LPRECT, LPDIRECTDRAWSURFACE4, LPRECT, DWORD, LPDDBLTFX) override;
    HRESULT STDMETHODCALLTYPE BltFast(DWORD, DWORD, LPDIRECTDRAWSURFACE4, LPRECT, DWORD) override;
    HRESULT STDMETHODCALLTYPE Flip(LPDIRECTDRAWSURFACE4, DWORD) override;
    HRESULT STDMETHODCALLTYPE GetAttachedSurface(LPDDSCAPS2, LPDIRECTDRAWSURFACE4*) override;
    HRESULT STDMETHODCALLTYPE GetBltStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDSCAPS2 caps) override;
    HRESULT STDMETHODCALLTYPE GetColorKey(DWORD, LPDDCOLORKEY) override;
    HRESULT STDMETHODCALLTYPE GetDC(HDC*) override;
    HRESULT STDMETHODCALLTYPE GetFlipStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(LPDDPIXELFORMAT) override;
    HRESULT STDMETHODCALLTYPE GetSurfaceDesc(LPDDSURFACEDESC2) override;
    HRESULT STDMETHODCALLTYPE IsLost() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE Lock(LPRECT, LPDDSURFACEDESC2, DWORD, HANDLE) override;
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override;
    HRESULT STDMETHODCALLTYPE Restore() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetClipper(LPDIRECTDRAWCLIPPER) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetColorKey(DWORD, LPDDCOLORKEY) override;
    HRESULT STDMETHODCALLTYPE SetPalette(LPDIRECTDRAWPALETTE) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE Unlock(LPRECT) override;
    HRESULT STDMETHODCALLTYPE PageLock(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE PageUnlock(DWORD) override { return DD_OK; }

private:
    volatile LONG refs_ = 1;
};

// The pixel format of 16-bit 565 colour (the display mode's).
DDPIXELFORMAT format565();
