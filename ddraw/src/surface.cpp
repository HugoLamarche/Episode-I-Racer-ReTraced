#include "surface.h"

#include "render.h"

#include <d3d11.h>

#include <algorithm>
#include <cstring>

DDPIXELFORMAT format565() {
    DDPIXELFORMAT f{};
    f.dwSize = sizeof(f);
    f.dwFlags = DDPF_RGB;
    f.dwRGBBitCount = 16;
    f.dwRBitMask = 0xF800;
    f.dwGBitMask = 0x07E0;
    f.dwBBitMask = 0x001F;
    return f;
}

Surface::Surface(SurfaceKind k, const DDSURFACEDESC2& d) : kind(k), desc(d) {
    texture.owner = this;
    desc.dwSize = sizeof(desc);
    if (!(desc.dwFlags & DDSD_PIXELFORMAT) || kind == SurfaceKind::Primary || kind == SurfaceKind::BackBuffer ||
        kind == SurfaceKind::Offscreen) {
        if (kind == SurfaceKind::ZBuffer) {
            DDPIXELFORMAT z{};
            z.dwSize = sizeof(z);
            z.dwFlags = DDPF_ZBUFFER;
            z.dwZBufferBitDepth = 16;
            z.dwZBitMask = 0xFFFF;
            if (!(desc.dwFlags & DDSD_PIXELFORMAT)) desc.ddpfPixelFormat = z;
        } else if (!(desc.dwFlags & DDSD_PIXELFORMAT)) {
            desc.ddpfPixelFormat = format565();
        }
    }
    desc.dwFlags |= DDSD_PIXELFORMAT | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_CAPS;
    UINT bpp = desc.ddpfPixelFormat.dwRGBBitCount;
    if (kind == SurfaceKind::ZBuffer) bpp = desc.ddpfPixelFormat.dwZBufferBitDepth ? desc.ddpfPixelFormat.dwZBufferBitDepth : 16;
    if (!bpp) bpp = 16;
    desc.lPitch = LONG(((desc.dwWidth * (bpp / 8)) + 3) & ~3u);
    pixels.assign(size_t(desc.lPitch) * desc.dwHeight, 0);
    // Where the game is told it lives.
    if (!(desc.ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY)) desc.ddsCaps.dwCaps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
}

Surface::~Surface() {
    if (gpuView) gpuView->Release();
    if (gpu) gpu->Release();
    if (backBuffer) backBuffer->Release();
    if (zBuffer) zBuffer->Release();
    if (nextMip) nextMip->Release();
    if (dc) DeleteDC(dc);
    if (dcBitmap) DeleteObject(dcBitmap);
}

ULONG Surface::Release() {
    LONG n = InterlockedDecrement(&refs_);
    if (n == 0) delete this;
    return ULONG(n < 0 ? 0 : n);
}

HRESULT Surface::QueryInterface(REFIID riid, LPVOID* out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirectDrawSurface4) {
        *out = static_cast<IDirectDrawSurface4*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IDirect3DTexture2) {
        *out = static_cast<IDirect3DTexture2*>(&texture);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    logf("IDirectDrawSurface4::QueryInterface: unsupported interface {%08lX-...}\n", riid.Data1);
    return E_NOINTERFACE;
}

void Surface::toRgba(std::vector<uint32_t>& out) const {
    const UINT w = desc.dwWidth, h = desc.dwHeight, bpp = desc.ddpfPixelFormat.dwRGBBitCount;
    if (rgbaPixels) {
        out.resize(size_t(w) * h);
        std::memcpy(out.data(), pixels.data(), std::min(pixels.size(), out.size() * 4));
        return;
    }
    out.assign(size_t(w) * h, 0xff000000u);
    if (bpp != 16 && bpp != 32) return;
    const DDPIXELFORMAT& f = desc.ddpfPixelFormat;
    auto channel = [](uint32_t p, uint32_t mask, uint32_t missing) -> uint32_t {
        if (!mask) return missing;
        unsigned long lo = 0, hi = 0;
        _BitScanForward(&lo, mask);
        _BitScanReverse(&hi, mask);
        const uint32_t max = (1u << (hi - lo + 1)) - 1u;
        return ((p & mask) >> lo) * 255u / max;
    };
    for (UINT y = 0; y < h; ++y) {
        const BYTE* row = pixels.data() + size_t(y) * desc.lPitch;
        for (UINT x = 0; x < w; ++x) {
            const uint32_t p = bpp == 16 ? uint32_t(row[x * 2] | row[x * 2 + 1] << 8) : *reinterpret_cast<const uint32_t*>(row + x * 4);
            uint32_t a = channel(p, (f.dwFlags & DDPF_ALPHAPIXELS) ? f.dwRGBAlphaBitMask : 0, 255);
            if (hasSourceKey && p >= sourceKey.dwColorSpaceLowValue && p <= sourceKey.dwColorSpaceHighValue) a = 0;
            out[size_t(y) * w + x] = channel(p, f.dwRBitMask, 0) | channel(p, f.dwGBitMask, 0) << 8 |
                                     channel(p, f.dwBBitMask, 0) << 16 | a << 24;
        }
    }
}

HRESULT Surface::AddAttachedSurface(LPDIRECTDRAWSURFACE4 other) {
    Surface* s = static_cast<Surface*>(other);
    if (!s) return DDERR_INVALIDPARAMS;
    if (s->kind == SurfaceKind::ZBuffer) {
        if (zBuffer) zBuffer->Release();
        zBuffer = s;
        s->AddRef();
        return DD_OK;
    }
    logf("AddAttachedSurface: kind %d not attached\n", int(s->kind));
    return DD_OK;
}

HRESULT Surface::GetAttachedSurface(LPDDSCAPS2 caps, LPDIRECTDRAWSURFACE4* out) {
    if (!caps || !out) return DDERR_INVALIDPARAMS;
    Surface* found = nullptr;
    if (caps->dwCaps & DDSCAPS_BACKBUFFER) found = backBuffer;
    else if (caps->dwCaps & DDSCAPS_ZBUFFER) found = zBuffer ? zBuffer : (backBuffer ? backBuffer->zBuffer : nullptr);
    else if (caps->dwCaps & DDSCAPS_MIPMAP) found = nextMip;
    if (!found) {
        *out = nullptr;
        return DDERR_NOTFOUND;
    }
    found->AddRef();
    *out = found;
    return DD_OK;
}

HRESULT Surface::GetCaps(LPDDSCAPS2 caps) {
    if (!caps) return DDERR_INVALIDPARAMS;
    *caps = desc.ddsCaps;
    return DD_OK;
}

HRESULT Surface::GetColorKey(DWORD flags, LPDDCOLORKEY key) {
    if (!key) return DDERR_INVALIDPARAMS;
    if (!(flags & DDCKEY_SRCBLT) || !hasSourceKey) return DDERR_NOCOLORKEY;
    *key = sourceKey;
    return DD_OK;
}

HRESULT Surface::SetColorKey(DWORD flags, LPDDCOLORKEY key) {
    if (flags & DDCKEY_SRCBLT) {
        hasSourceKey = key != nullptr;
        if (key) sourceKey = *key;
        dirty = true;
    }
    return DD_OK;
}

HRESULT Surface::GetPixelFormat(LPDDPIXELFORMAT f) {
    if (!f) return DDERR_INVALIDPARAMS;
    *f = desc.ddpfPixelFormat;
    return DD_OK;
}

HRESULT Surface::GetSurfaceDesc(LPDDSURFACEDESC2 d) {
    if (!d) return DDERR_INVALIDPARAMS;
    *d = desc;
    d->lpSurface = nullptr;
    return DD_OK;
}

HRESULT Surface::Lock(LPRECT rect, LPDDSURFACEDESC2 d, DWORD flags, HANDLE) {
    if (!d) return DDERR_INVALIDPARAMS;
    // The back buffer's pixels are the GPU's: read them back (unless only written).
    if ((kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary) && !(flags & DDLOCK_WRITEONLY) &&
        syncedAt != g_renderer.colourChanges()) {
        g_renderer.readBack(reinterpret_cast<uint16_t*>(pixels.data()), UINT(desc.lPitch));
        syncedAt = g_renderer.colourChanges();
    }
    if ((kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary) && !(flags & DDLOCK_READONLY))
        lockedPixels.assign(pixels.begin(), pixels.end());
    if (kind == SurfaceKind::ZBuffer) g_renderer.readDepth(reinterpret_cast<uint16_t*>(pixels.data()), UINT(desc.lPitch));
    *d = desc;
    BYTE* p = pixels.data();
    if (rect) p += size_t(rect->top) * desc.lPitch + size_t(rect->left) * std::max<UINT>(bytesPerPixel(), 2);
    d->lpSurface = p;
    d->dwFlags |= DDSD_LPSURFACE;
    locked = true;
    lockedReadOnly = (flags & DDLOCK_READONLY) != 0;
    return DD_OK;
}

HRESULT Surface::Unlock(LPRECT) {
    if (!locked) return DD_OK;
    locked = false;
    if (lockedReadOnly) return DD_OK;
    if (kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary) {
        // Only what changed since the lock (its rows, then their columns), when known.
        RECT changed{0, 0, LONG(desc.dwWidth), LONG(desc.dwHeight)};
        if (lockedPixels.size() == pixels.size() && syncedAt == g_renderer.colourChanges()) {
            const size_t pitch = size_t(desc.lPitch), rowBytes = size_t(desc.dwWidth) * 2;
            LONG top = -1, bottom = -1, left = LONG(desc.dwWidth), right = 0;
            for (LONG y = 0; y < LONG(desc.dwHeight); ++y) {
                const uint8_t* now = pixels.data() + size_t(y) * pitch;
                const uint8_t* was = lockedPixels.data() + size_t(y) * pitch;
                if (std::memcmp(now, was, rowBytes) == 0) continue;
                if (top < 0) top = y;
                bottom = y + 1;
                const uint16_t* a = reinterpret_cast<const uint16_t*>(now);
                const uint16_t* b = reinterpret_cast<const uint16_t*>(was);
                LONG x0 = 0, x1 = LONG(desc.dwWidth);
                while (x0 < x1 && a[x0] == b[x0]) ++x0;
                while (x1 > x0 && a[x1 - 1] == b[x1 - 1]) --x1;
                left = std::min(left, x0), right = std::max(right, x1);
            }
            if (top < 0) changed = RECT{0, 0, 0, 0};
            else changed = RECT{left, top, right, bottom};
        }
        if (changed.right > changed.left && changed.bottom > changed.top)
            g_renderer.writeBack(reinterpret_cast<const uint16_t*>(pixels.data()), UINT(desc.lPitch), &changed);
        syncedAt = g_renderer.colourChanges(); // (the GPU's now these pixels)
        lockedPixels.clear();
    }
    dirty = true;
    return DD_OK;
}

HRESULT Surface::Blt(LPRECT dstRect, LPDIRECTDRAWSURFACE4 srcSurface, LPRECT srcRect, DWORD flags, LPDDBLTFX fx) {
    const RECT whole{0, 0, LONG(desc.dwWidth), LONG(desc.dwHeight)};
    const RECT dst = dstRect ? *dstRect : whole;
    const bool gpuTarget = kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary;
    if (flags & DDBLT_COLORFILL) {
        const DWORD c = fx ? fx->dwFillColor : 0;
        if (gpuTarget) {
            g_renderer.fill(dstRect, BYTE((c >> 11) * 255 / 31), BYTE(((c >> 5) & 63) * 255 / 63), BYTE((c & 31) * 255 / 31));
        } else {
            const UINT bpp = std::max<UINT>(bytesPerPixel(), 2);
            for (LONG y = std::max<LONG>(dst.top, 0); y < std::min<LONG>(dst.bottom, LONG(desc.dwHeight)); ++y)
                for (LONG x = std::max<LONG>(dst.left, 0); x < std::min<LONG>(dst.right, LONG(desc.dwWidth)); ++x)
                    std::memcpy(pixels.data() + size_t(y) * desc.lPitch + size_t(x) * bpp, &c, bpp);
            dirty = true;
        }
        return DD_OK;
    }
    if (flags & DDBLT_DEPTHFILL) {
        g_renderer.clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, fx ? float(fx->dwFillDepth & 0xFFFF) / 65535.0f : 1.0f);
        return DD_OK;
    }
    Surface* src = static_cast<Surface*>(srcSurface);
    if (!src) return DDERR_INVALIDPARAMS;
    const RECT whole2{0, 0, LONG(src->desc.dwWidth), LONG(src->desc.dwHeight)};
    const RECT from = srcRect ? *srcRect : whole2;
    if (gpuTarget && src->kind != SurfaceKind::BackBuffer && src->kind != SurfaceKind::Primary) {
        // A picture onto the back buffer (videos, the loading bar).
        std::vector<uint32_t> rgba;
        src->toRgba(rgba);
        g_renderer.blit(rgba.data(), src->desc.dwWidth, src->desc.dwHeight, from, dst);
        return DD_OK;
    }
    if (gpuTarget) return DD_OK; // back buffer onto itself / the primary: shown at the flip
    // CPU to CPU (stretched, nearest; the source key skipped).
    if (src->kind == SurfaceKind::BackBuffer || src->kind == SurfaceKind::Primary)
        g_renderer.readBack(reinterpret_cast<uint16_t*>(src->pixels.data()), UINT(src->desc.lPitch));
    const UINT bpp = std::max<UINT>(bytesPerPixel(), 2);
    if (bpp != std::max<UINT>(src->bytesPerPixel(), 2)) {
        logf("Blt between formats (%u / %u bits) not done\n", desc.ddpfPixelFormat.dwRGBBitCount, src->desc.ddpfPixelFormat.dwRGBBitCount);
        return DD_OK;
    }
    const bool keyed = (flags & DDBLT_KEYSRC) && src->hasSourceKey;
    const LONG dw = dst.right - dst.left, dh = dst.bottom - dst.top, sw = from.right - from.left, sh = from.bottom - from.top;
    for (LONG y = 0; y < dh; ++y) {
        const LONG ty = dst.top + y, sy = from.top + (dh ? y * sh / dh : 0);
        if (ty < 0 || ty >= LONG(desc.dwHeight) || sy < 0 || sy >= LONG(src->desc.dwHeight)) continue;
        for (LONG x = 0; x < dw; ++x) {
            const LONG tx = dst.left + x, sx = from.left + (dw ? x * sw / dw : 0);
            if (tx < 0 || tx >= LONG(desc.dwWidth) || sx < 0 || sx >= LONG(src->desc.dwWidth)) continue;
            uint32_t p = 0;
            std::memcpy(&p, src->pixels.data() + size_t(sy) * src->desc.lPitch + size_t(sx) * bpp, bpp);
            if (keyed && p >= src->sourceKey.dwColorSpaceLowValue && p <= src->sourceKey.dwColorSpaceHighValue) continue;
            std::memcpy(pixels.data() + size_t(ty) * desc.lPitch + size_t(tx) * bpp, &p, bpp);
        }
    }
    dirty = true;
    return DD_OK;
}

HRESULT Surface::BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE4 src, LPRECT srcRect, DWORD trans) {
    Surface* s = static_cast<Surface*>(src);
    if (!s) return DDERR_INVALIDPARAMS;
    RECT from = srcRect ? *srcRect : RECT{0, 0, LONG(s->desc.dwWidth), LONG(s->desc.dwHeight)};
    RECT dst{LONG(x), LONG(y), LONG(x) + (from.right - from.left), LONG(y) + (from.bottom - from.top)};
    return Blt(&dst, src, &from, (trans & DDBLTFAST_SRCCOLORKEY) ? DDBLT_KEYSRC : 0, nullptr);
}

HRESULT Surface::Flip(LPDIRECTDRAWSURFACE4, DWORD) {
    g_renderer.present();
    return DD_OK;
}

HRESULT Surface::GetDC(HDC* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    const UINT w = desc.dwWidth, h = desc.dwHeight;
    if (kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary)
        g_renderer.readBack(reinterpret_cast<uint16_t*>(pixels.data()), UINT(desc.lPitch));
    struct {
        BITMAPINFOHEADER h;
        DWORD masks[3];
    } bi{};
    bi.h.biSize = sizeof(BITMAPINFOHEADER);
    bi.h.biWidth = LONG(w);
    bi.h.biHeight = -LONG(h);
    bi.h.biPlanes = 1;
    bi.h.biBitCount = 16;
    bi.h.biCompression = BI_BITFIELDS;
    bi.masks[0] = 0xF800, bi.masks[1] = 0x07E0, bi.masks[2] = 0x001F;
    dc = CreateCompatibleDC(nullptr);
    dcBitmap = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &dcBits, nullptr, 0);
    if (!dc || !dcBitmap) return DDERR_GENERIC;
    SelectObject(dc, dcBitmap);
    const UINT dibPitch = (w * 2 + 3) & ~3u;
    for (UINT y = 0; y < h; ++y) std::memcpy(static_cast<BYTE*>(dcBits) + size_t(y) * dibPitch, pixels.data() + size_t(y) * desc.lPitch, w * 2);
    *out = dc;
    return DD_OK;
}

HRESULT Surface::ReleaseDC(HDC) {
    if (!dc) return DD_OK;
    GdiFlush();
    const UINT w = desc.dwWidth, h = desc.dwHeight, dibPitch = (w * 2 + 3) & ~3u;
    for (UINT y = 0; y < h; ++y) std::memcpy(pixels.data() + size_t(y) * desc.lPitch, static_cast<BYTE*>(dcBits) + size_t(y) * dibPitch, w * 2);
    DeleteDC(dc);
    DeleteObject(dcBitmap);
    dc = nullptr;
    dcBitmap = nullptr;
    dcBits = nullptr;
    if (kind == SurfaceKind::BackBuffer || kind == SurfaceKind::Primary)
        g_renderer.writeBack(reinterpret_cast<const uint16_t*>(pixels.data()), UINT(desc.lPitch), nullptr);
    dirty = true;
    return DD_OK;
}

HRESULT Surface::Texture::GetHandle(LPDIRECT3DDEVICE2, LPD3DTEXTUREHANDLE handle) {
    if (!handle) return DDERR_INVALIDPARAMS;
    *handle = D3DTEXTUREHANDLE(reinterpret_cast<uintptr_t>(owner));
    return D3D_OK;
}

HRESULT Surface::Texture::Load(LPDIRECT3DTEXTURE2 source) {
    Surface* src = Surface::fromTexture(source);
    if (!src) return DDERR_INVALIDPARAMS;
    owner->desc.dwWidth = src->desc.dwWidth;
    owner->desc.dwHeight = src->desc.dwHeight;
    owner->desc.lPitch = src->desc.lPitch;
    owner->desc.ddpfPixelFormat = src->desc.ddpfPixelFormat;
    owner->pixels = src->pixels;
    if (src->hasSourceKey && !owner->hasSourceKey) {
        owner->hasSourceKey = true;
        owner->sourceKey = src->sourceKey;
    }
    owner->dirty = true;
    return D3D_OK;
}
