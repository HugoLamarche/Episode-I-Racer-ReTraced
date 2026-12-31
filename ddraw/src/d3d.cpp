// Direct3D 6: the object, the device (its state goes to the Renderer), viewports.
#include "objects.h"
#include "render.h"
#include "surface.h"

#include <cstring>

void deviceDescription(D3DDEVICEDESC& d) {
    std::memset(&d, 0, sizeof(d));
    d.dwSize = sizeof(d);
    d.dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRANSFORMCAPS | D3DDD_LIGHTINGCAPS | D3DDD_BCLIPPING |
                D3DDD_LINECAPS | D3DDD_TRICAPS | D3DDD_DEVICERENDERBITDEPTH | D3DDD_DEVICEZBUFFERBITDEPTH |
                D3DDD_MAXBUFFERSIZE | D3DDD_MAXVERTEXCOUNT;
    d.dcmColorModel = D3DCOLOR_RGB;
    d.dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                  D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP |
                  D3DDEVCAPS_TEXTURENONLOCALVIDMEM | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_HWRASTERIZATION;
    d.dtcTransformCaps.dwSize = sizeof(d.dtcTransformCaps);
    d.dtcTransformCaps.dwCaps = D3DTRANSFORMCAPS_CLIP;
    d.bClipping = TRUE;
    d.dlcLightingCaps.dwSize = sizeof(d.dlcLightingCaps);
    d.dlcLightingCaps.dwCaps = D3DLIGHTCAPS_POINT | D3DLIGHTCAPS_SPOT | D3DLIGHTCAPS_DIRECTIONAL;
    d.dlcLightingCaps.dwLightingModel = D3DLIGHTINGMODEL_RGB;
    D3DPRIMCAPS p{};
    p.dwSize = sizeof(p);
    p.dwMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_MASKZ;
    // Table fog (per pixel, by eye distance: the game prefers it), vertex fog too.
    p.dwRasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_FOGVERTEX |
                     D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_MIPMAPLODBIAS;
    p.dwZCmpCaps = p.dwAlphaCmpCaps = 0xFF; // every comparison
    p.dwSrcBlendCaps = p.dwDestBlendCaps = 0x1FFF;
    p.dwShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                    D3DPSHADECAPS_FOGGOURAUD;
    p.dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TRANSPARENCY |
                      D3DPTEXTURECAPS_BORDER | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE;
    p.dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_LINEAR | D3DPTFILTERCAPS_MIPNEAREST |
                            D3DPTFILTERCAPS_MIPLINEAR | D3DPTFILTERCAPS_LINEARMIPNEAREST | D3DPTFILTERCAPS_LINEARMIPLINEAR |
                            D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                            D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR;
    // MODULATEALPHA among them: the game shows its lens flares only then.
    p.dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE | D3DPTBLENDCAPS_DECALALPHA |
                           D3DPTBLENDCAPS_MODULATEALPHA | D3DPTBLENDCAPS_DECALMASK | D3DPTBLENDCAPS_MODULATEMASK |
                           D3DPTBLENDCAPS_COPY | D3DPTBLENDCAPS_ADD;
    p.dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
                             D3DPTADDRESSCAPS_INDEPENDENTUV;
    d.dpcTriCaps = p;
    d.dpcLineCaps = p;
    d.dwDeviceRenderBitDepth = DDBD_16 | DDBD_32;
    d.dwDeviceZBufferBitDepth = DDBD_16;
    d.dwMaxBufferSize = 0;
    d.dwMaxVertexCount = 65535;
    d.dwMinTextureWidth = d.dwMinTextureHeight = 1;
    d.dwMaxTextureWidth = d.dwMaxTextureHeight = 4096;
    d.dwMaxTextureRepeat = 8192;
    d.dwMaxTextureAspectRatio = 4096;
    d.dwMaxAnisotropy = 1;
    d.dvGuardBandLeft = d.dvGuardBandTop = -8192.0f;
    d.dvGuardBandRight = d.dvGuardBandBottom = 8192.0f;
    d.dwFVFCaps = 1;
    d.dwTextureOpCaps = 0x00FFFFFF;
    d.wMaxTextureBlendStages = 2;
    d.wMaxSimultaneousTextures = 1;
}

// ---------------------------------------------------------------- Direct3D

HRESULT Direct3D::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3D3) {
        *out = static_cast<IDirect3D3*>(this);
        AddRef();
        return S_OK;
    }
    if (owner) return owner->QueryInterface(riid, out);
    *out = nullptr;
    return E_NOINTERFACE;
}

HRESULT Direct3D::EnumDevices(LPD3DENUMDEVICESCALLBACK callback, LPVOID context) {
    logf("EnumDevices\n");
    if (!callback) return DDERR_INVALIDPARAMS;
    D3DDEVICEDESC hal, hel;
    deviceDescription(hal);
    deviceDescription(hel);
    GUID id = IID_IDirect3DHALDevice;
    callback(&id, const_cast<LPSTR>("Direct3D HAL"), const_cast<LPSTR>("EP1ReTraced (Direct3D 11)"), &hal, &hel, context);
    return D3D_OK;
}

HRESULT Direct3D::EnumZBufferFormats(REFCLSID, LPD3DENUMPIXELFORMATSCALLBACK callback, LPVOID context) {
    if (!callback) return DDERR_INVALIDPARAMS;
    // 16 bits: what a Lock of the Z buffer gives back.
    DDPIXELFORMAT z{};
    z.dwSize = sizeof(z);
    z.dwFlags = DDPF_ZBUFFER;
    z.dwZBufferBitDepth = 16;
    z.dwZBitMask = 0xFFFF;
    callback(&z, context);
    return D3D_OK;
}

HRESULT Direct3D::CreateDevice(REFCLSID, LPDIRECTDRAWSURFACE4 surface, LPDIRECT3DDEVICE3* out, LPUNKNOWN) {
    if (!out) return DDERR_INVALIDPARAMS;
    Device* d = new Device();
    d->direct3D = this;
    AddRef();
    d->target = static_cast<Surface*>(surface);
    if (d->target) d->target->AddRef();
    *out = d;
    logf("CreateDevice\n");
    watchCrashes();
    return D3D_OK;
}

HRESULT Direct3D::CreateViewport(LPDIRECT3DVIEWPORT3* out, LPUNKNOWN) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = new Viewport();
    return D3D_OK;
}

// ---------------------------------------------------------------- viewport

HRESULT Viewport::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DViewport3 || riid == IID_IDirect3DViewport2 || riid == IID_IDirect3DViewport) {
        *out = static_cast<IDirect3DViewport3*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

HRESULT Viewport::GetViewport2(LPD3DVIEWPORT2 v) {
    if (!v) return DDERR_INVALIDPARAMS;
    *v = data;
    return D3D_OK;
}

HRESULT Viewport::SetViewport2(LPD3DVIEWPORT2 v) {
    if (!v) return DDERR_INVALIDPARAMS;
    data = *v;
    data.dwSize = sizeof(data);
    g_renderer.setViewport(data);
    return D3D_OK;
}

HRESULT Viewport::GetViewport(LPD3DVIEWPORT v) {
    if (!v) return DDERR_INVALIDPARAMS;
    std::memset(v, 0, sizeof(*v));
    v->dwSize = sizeof(*v);
    v->dwX = data.dwX;
    v->dwY = data.dwY;
    v->dwWidth = data.dwWidth;
    v->dwHeight = data.dwHeight;
    v->dvMinZ = data.dvMinZ;
    v->dvMaxZ = data.dvMaxZ;
    return D3D_OK;
}

HRESULT Viewport::SetViewport(LPD3DVIEWPORT v) {
    if (!v) return DDERR_INVALIDPARAMS;
    data.dwX = v->dwX;
    data.dwY = v->dwY;
    data.dwWidth = v->dwWidth;
    data.dwHeight = v->dwHeight;
    data.dvMinZ = v->dvMinZ;
    data.dvMaxZ = v->dvMaxZ;
    return D3D_OK;
}

HRESULT Viewport::Clear(DWORD count, LPD3DRECT rects, DWORD flags) {
    g_renderer.clear(count, rects, flags, 0, 1.0f);
    return D3D_OK;
}

HRESULT Viewport::Clear2(DWORD count, LPD3DRECT rects, DWORD flags, D3DCOLOR color, D3DVALUE z, DWORD) {
    g_renderer.clear(count, rects, flags, color, z);
    return D3D_OK;
}

// ---------------------------------------------------------------- device

Device::~Device() {
    if (viewport) viewport->Release();
    if (target) target->Release();
    if (direct3D) direct3D->Release();
}

HRESULT Device::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DDevice3) {
        *out = static_cast<IDirect3DDevice3*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    logf("IDirect3DDevice3::QueryInterface: unsupported interface {%08lX-...}\n", riid.Data1);
    return E_NOINTERFACE;
}

HRESULT Device::GetCaps(LPD3DDEVICEDESC hal, LPD3DDEVICEDESC hel) {
    D3DDEVICEDESC desc;
    deviceDescription(desc);
    for (LPD3DDEVICEDESC d : {hal, hel}) {
        if (!d) continue;
        const DWORD size = d->dwSize && d->dwSize < sizeof(desc) ? d->dwSize : sizeof(desc);
        std::memcpy(d, &desc, size);
        d->dwSize = size;
    }
    return D3D_OK;
}

HRESULT Device::AddViewport(LPDIRECT3DVIEWPORT3 v) {
    if (!v) return DDERR_INVALIDPARAMS;
    if (!viewport) {
        viewport = static_cast<Viewport*>(v);
        viewport->AddRef();
    }
    return D3D_OK;
}

HRESULT Device::EnumTextureFormats(LPD3DENUMPIXELFORMATSCALLBACK callback, LPVOID context) {
    if (!callback) return DDERR_INVALIDPARAMS;
    struct Format {
        DWORD bits, a, r, g, b;
    };
    // The game looks for 565, 1555 and 4444; 8888 too.
    static const Format formats[] = {{16, 0, 0xF800, 0x07E0, 0x001F},
                                     {16, 0x8000, 0x7C00, 0x03E0, 0x001F},
                                     {16, 0xF000, 0x0F00, 0x00F0, 0x000F},
                                     {32, 0xFF000000, 0x00FF0000, 0x0000FF00, 0x000000FF}};
    for (const Format& f : formats) {
        DDPIXELFORMAT p{};
        p.dwSize = sizeof(p);
        p.dwFlags = DDPF_RGB | (f.a ? DDPF_ALPHAPIXELS : 0);
        p.dwRGBBitCount = f.bits;
        p.dwRBitMask = f.r;
        p.dwGBitMask = f.g;
        p.dwBBitMask = f.b;
        p.dwRGBAlphaBitMask = f.a;
        if (callback(&p, context) == D3DENUMRET_CANCEL) break;
    }
    return D3D_OK;
}

HRESULT Device::GetDirect3D(LPDIRECT3D3* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = direct3D;
    if (direct3D) direct3D->AddRef();
    return D3D_OK;
}

HRESULT Device::SetCurrentViewport(LPDIRECT3DVIEWPORT3 v) {
    Viewport* vp = static_cast<Viewport*>(v);
    if (vp != viewport) {
        if (vp) vp->AddRef();
        if (viewport) viewport->Release();
        viewport = vp;
    }
    if (viewport) g_renderer.setViewport(viewport->data);
    return D3D_OK;
}

HRESULT Device::GetCurrentViewport(LPDIRECT3DVIEWPORT3* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = viewport;
    if (viewport) viewport->AddRef();
    return viewport ? D3D_OK : D3DERR_NOCURRENTVIEWPORT;
}

HRESULT Device::GetRenderTarget(LPDIRECTDRAWSURFACE4* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = target;
    if (target) target->AddRef();
    return D3D_OK;
}

HRESULT Device::GetRenderState(D3DRENDERSTATETYPE s, LPDWORD v) {
    if (!v) return DDERR_INVALIDPARAMS;
    *v = g_renderer.renderState(DWORD(s));
    return D3D_OK;
}

HRESULT Device::SetRenderState(D3DRENDERSTATETYPE s, DWORD v) {
    g_renderer.setRenderState(DWORD(s), v);
    return D3D_OK;
}

HRESULT Device::GetLightState(D3DLIGHTSTATETYPE s, LPDWORD v) {
    if (!v) return DDERR_INVALIDPARAMS;
    *v = DWORD(s) < 16 ? lightStates[s] : 0;
    return D3D_OK;
}

HRESULT Device::SetLightState(D3DLIGHTSTATETYPE s, DWORD v) {
    if (DWORD(s) < 16) lightStates[s] = v;
    return D3D_OK;
}

HRESULT Device::SetTransform(D3DTRANSFORMSTATETYPE t, LPD3DMATRIX m) {
    if (m && DWORD(t) >= 1 && DWORD(t) <= 3) transforms[t] = *m;
    return D3D_OK;
}

HRESULT Device::GetTransform(D3DTRANSFORMSTATETYPE t, LPD3DMATRIX m) {
    if (m && DWORD(t) >= 1 && DWORD(t) <= 3) *m = transforms[t];
    return D3D_OK;
}

HRESULT Device::DrawPrimitive(D3DPRIMITIVETYPE type, DWORD fvf, LPVOID vertices, DWORD count, DWORD) {
    g_renderer.draw(type, fvf, vertices, count, nullptr, 0);
    return D3D_OK;
}

HRESULT Device::DrawIndexedPrimitive(D3DPRIMITIVETYPE type, DWORD fvf, LPVOID vertices, DWORD vertexCount, LPWORD indices,
                                     DWORD indexCount, DWORD) {
    g_renderer.draw(type, fvf, vertices, vertexCount, indices, indexCount);
    return D3D_OK;
}

HRESULT Device::GetTexture(DWORD stage, LPDIRECT3DTEXTURE2* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    Surface* t = stage == 0 ? g_renderer.texture() : nullptr;
    *out = t ? static_cast<IDirect3DTexture2*>(&t->texture) : nullptr;
    if (t) t->AddRef();
    return D3D_OK;
}

HRESULT Device::SetTexture(DWORD stage, LPDIRECT3DTEXTURE2 texture) {
    if (stage == 0) g_renderer.setTexture(Surface::fromTexture(texture));
    return D3D_OK;
}

HRESULT Device::GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, LPDWORD v) {
    if (!v) return DDERR_INVALIDPARAMS;
    *v = g_renderer.textureStageState(stage, DWORD(type));
    return D3D_OK;
}

HRESULT Device::SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v) {
    g_renderer.setTextureStageState(stage, DWORD(type), v);
    return D3D_OK;
}

HRESULT Device::ValidateDevice(LPDWORD passes) {
    if (passes) *passes = 1;
    return D3D_OK;
}
