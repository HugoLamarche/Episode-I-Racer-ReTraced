#include "render.h"

#include "game.h"
#include "input.h"
#include "record.h"
#include "surface.h"

#include "swe1r_capture.h"

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

Renderer g_renderer;

namespace {

template <typename T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// A float frame's value (half precision, 1 = paper white) as a byte, as SDR shows it.
BYTE toByte(uint16_t half) {
    const float f = DirectX::PackedVector::XMConvertHalfToFloat(half);
    return BYTE(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// The game's vertices as the shaders take them (whatever its FVF carried, the rest defaulted).
struct Vertex {
    float x, y, z, rhw;
    DWORD diffuse, specular; // D3DCOLOR: B, G, R, A in memory
    float u, v;
};

struct Constants {
    float targetSize[2];
    float pad0[2];
    float pictureDepth[4]; // EP1ReTraced's depth: a, near, scale, 1 = in use (else 0)
    float fogColor[4];
    float fogStart, fogEnd;
    UINT flags;
    float alphaRef;
};
// Constants::flags
enum : UINT {
    Textured = 1u,
    ModulateAlpha = 2u,      // D3DTBLEND_MODULATEALPHA (else MODULATE)
    Fog = 4u,
    AlphaTest = 8u,
    FogFromDepth = 16u,      // table fog (else the vertex's specular alpha)
    FogUsesW = 32u,          // table fog over the eye distance (else z)
    TextureHasAlpha = 64u,   // MODULATE takes the texture's alpha (else the vertex's)
    Specular = 128u,         // D3DRENDERSTATE_SPECULARENABLE
    AlphaFuncShift = 8u,     // bits 8..11: D3DCMPFUNC of the alpha test
};

const char* kShaders = R"(
cbuffer State : register(b0) {
    float2 targetSize; float2 pad0;
    float4 pictureDepth;
    float4 fogColor;
    float fogStart, fogEnd;
    uint flags;
    float alphaRef;
};
Texture2D tex : register(t0);
Texture2D<float> pictureDepthTex : register(t1); // EP1ReTraced's depth under this frame
SamplerState samp : register(s0);

struct VSIn { float4 pos : POSITION; float4 diffuse : COLOR0; float4 specular : COLOR1; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 diffuse : COLOR0; float4 specular : COLOR1; float2 uv : TEXCOORD0; float2 depth : TEXCOORD1; };

// Pre-transformed vertices: screen pixels (Direct3D 6 pixel centres on integers), z in 0..1 and
// 1/w. Back to clip space with w, so textures and colours stay perspective-correct.
VSOut vs(VSIn i) {
    VSOut o;
    float w = i.pos.w > 0.0 ? 1.0 / i.pos.w : 1.0;
    float2 ndc = float2((i.pos.x + 0.5) / targetSize.x * 2.0 - 1.0, 1.0 - (i.pos.y + 0.5) / targetSize.y * 2.0);
    o.pos = float4(ndc * w, i.pos.z * w, w);
    o.diffuse = i.diffuse;
    o.specular = i.specular;
    o.uv = i.uv;
    o.depth = float2(i.pos.z, w);
    return o;
}

bool passes(uint func, float a, float ref) {
    switch (func) {
    case 1: return false;
    case 2: return a < ref;
    case 3: return a == ref;
    case 4: return a <= ref;
    case 5: return a > ref;
    case 6: return a != ref;
    case 7: return a >= ref;
    default: return true;
    }
}

float4 ps(VSOut i) : SV_Target {
    // Behind EP1ReTraced's track and pods (its view depth here, in game units, against this pixel's w):
    // hidden, as the game's own would have hidden it.
    if (pictureDepth.w > 0.0) {
        float d = pictureDepthTex.Load(int3(i.pos.xy, 0));
        float z = pictureDepth.y * pictureDepth.x / max(pictureDepth.x - d, 1e-7) / pictureDepth.z;
        if (d < 1.0 && i.depth.y > z * 1.002 + 0.05) discard;
    }
    float4 c = i.diffuse;
    if (flags & 1) {
        float4 t = tex.Sample(samp, i.uv);
        if (flags & 2) c = t * i.diffuse;
        else c = float4(t.rgb * i.diffuse.rgb, (flags & 64) ? t.a : i.diffuse.a);
    }
    if (flags & 128) c.rgb = saturate(c.rgb + i.specular.rgb);
    if ((flags & 8) && !passes((flags >> 8) & 15, round(c.a * 255.0), alphaRef)) discard;
    if (flags & 4) {
        float f = i.specular.a;
        if (flags & 16) {
            float d = (flags & 32) ? i.depth.y : i.depth.x;
            f = saturate((fogEnd - d) / max(fogEnd - fogStart, 1e-6));
        }
        c.rgb = lerp(fogColor.rgb, c.rgb, f);
    }
    return c;
}

// A picture onto part of the target: src in texture UVs, dst in clip space (b0 reused).
cbuffer Blit : register(b1) { float4 srcRect; float4 dstRect; };
struct BlitOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
BlitOut blitVs(uint id : SV_VertexID) {
    float2 t = float2(id & 1, id >> 1);
    BlitOut o;
    o.pos = float4(lerp(dstRect.xy, dstRect.zw, t), 0.0, 1.0);
    o.uv = lerp(srcRect.xy, srcRect.zw, t);
    return o;
}
float4 blitPs(BlitOut i) : SV_Target { return tex.Sample(samp, i.uv); }
// Onto an HDR (scRGB) swap chain: the frame's sRGB encoding (1 = paper white, above for highlights)
// to linear light, times paper white in scRGB units (80 nits each).
cbuffer Display : register(b2) { float hdrScale; float hdrPq; float2 pad2; };
float toLinear(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
// HDR10: BT.2020 primaries, PQ (SMPTE ST 2084) of nits.
float3 pqEncode(float3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}
float4 blitHdrPs(BlitOut i) : SV_Target {
    float4 c = max(tex.Sample(samp, i.uv), 0.0);
    float3 l = float3(toLinear(c.r), toLinear(c.g), toLinear(c.b)) * hdrScale; // scRGB (80 nits each)
    if (hdrPq > 0.5) {
        const float3x3 toBt2020 = float3x3(0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612,
                                           0.0163916, 0.0880132, 0.8955950);
        return float4(pqEncode(mul(toBt2020, l) * 80.0), c.a);
    }
    return float4(l, c.a);
}
)";

ID3DBlob* compile(const char* entry, const char* target) {
    ID3DBlob *code = nullptr, *errors = nullptr;
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "ddraw", nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        logf("shader %s: %s\n", entry, errors ? (const char*)errors->GetBufferPointer() : "?");
        release(errors);
        return nullptr;
    }
    release(errors);
    return code;
}

D3D11_BLEND blendOf(DWORD b) {
    switch (b) {
    case D3DBLEND_ZERO: return D3D11_BLEND_ZERO;
    case D3DBLEND_ONE: return D3D11_BLEND_ONE;
    case D3DBLEND_SRCCOLOR: return D3D11_BLEND_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR: return D3D11_BLEND_INV_SRC_COLOR;
    case D3DBLEND_SRCALPHA: return D3D11_BLEND_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3DBLEND_DESTALPHA: return D3D11_BLEND_DEST_ALPHA;
    case D3DBLEND_INVDESTALPHA: return D3D11_BLEND_INV_DEST_ALPHA;
    case D3DBLEND_DESTCOLOR: return D3D11_BLEND_DEST_COLOR;
    case D3DBLEND_INVDESTCOLOR: return D3D11_BLEND_INV_DEST_COLOR;
    case D3DBLEND_SRCALPHASAT: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ONE;
    }
}

float asFloat(DWORD bits) {
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

std::map<uint64_t, ID3D11BlendState*> g_blends;
std::map<uint64_t, ID3D11DepthStencilState*> g_depths;
std::map<uint64_t, ID3D11SamplerState*> g_samplers;
ID3D11RasterizerState* g_raster = nullptr;

} // namespace

bool Renderer::init(HWND window, UINT width, UINT height) {
    if (device_) return true;
    window_ = window;
    width_ = width ? width : 640;
    height_ = height ? height : 480;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ID3D11DeviceContext* context = nullptr;
    // On the GPU EP1ReTraced is told to use (game::gameAdapter), else the default.
    IDXGIAdapter1* gpu = nullptr;
    LUID luid{};
    HRESULT created = E_FAIL;
    if (game::gameAdapter(&gpu, &luid)) {
        DXGI_ADAPTER_DESC1 desc{};
        gpu->GetDesc1(&desc);
        created = D3D11CreateDevice(gpu, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &device_, nullptr, &context);
        logf("renderer: %ls (LUID %08lx:%08lx)%s\n", desc.Description, luid.LowPart, unsigned long(luid.HighPart),
             SUCCEEDED(created) ? "" : ", could not make a device on it: the default GPU");
        gpu->Release();
    }
    if (FAILED(created) && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                                    &device_, nullptr, &context))) {
        logf("D3D11CreateDevice failed\n");
        return false;
    }
    context->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&context_);
    release(context);
    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    device_->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    dxgiDevice->GetAdapter(&adapter);
    adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);
    DXGI_SWAP_CHAIN_DESC1 sc{};
    sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 2;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // Tearing allowed (for vsync off) where the system supports it.
    IDXGIFactory5* factory5 = nullptr;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&factory5))) {
        if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) tearing = FALSE;
        release(factory5);
    }
    swapFlags_ = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    sc.Flags = swapFlags_;
    HRESULT hr = factory->CreateSwapChainForHwnd(device_, window_, &sc, nullptr, nullptr, &swapchain_);
    factory->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);
    release(factory);
    release(adapter);
    release(dxgiDevice);
    if (FAILED(hr)) {
        logf("CreateSwapChainForHwnd failed (%08lX)\n", hr);
        return false;
    }
    if (!createShaders() || !createTargets()) return false;
    if (!replay_) setUpGameSide();
    else if (replayPicture_) picture_.create(device_, context_, width_, height_);
    // Direct3D 6 defaults.
    renderStates_[D3DRENDERSTATE_ZENABLE] = 1;
    renderStates_[D3DRENDERSTATE_ZWRITEENABLE] = 1;
    renderStates_[D3DRENDERSTATE_ZFUNC] = D3DCMP_LESSEQUAL;
    renderStates_[D3DRENDERSTATE_SRCBLEND] = D3DBLEND_ONE;
    renderStates_[D3DRENDERSTATE_DESTBLEND] = D3DBLEND_ZERO;
    renderStates_[D3DRENDERSTATE_TEXTUREMAPBLEND] = D3DTBLEND_MODULATE;
    renderStates_[D3DRENDERSTATE_ALPHAFUNC] = D3DCMP_ALWAYS;
    stageStates_[D3DTSS_ADDRESSU] = stageStates_[D3DTSS_ADDRESSV] = D3DTADDRESS_WRAP;
    stageStates_[D3DTSS_MAGFILTER] = D3DTFG_LINEAR;
    stageStates_[D3DTSS_MINFILTER] = D3DTFN_LINEAR;
    logf("renderer: %ux%u back buffer\n", width_, height_);
    return true;
}

void Renderer::setUpGameSide() {
    picture_.create(device_, context_, width_, height_);
    inset_ = GetFileAttributesA((std::string(modDir()) + "\\picture_inset.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (inset_) logf("picture: shown as an inset (ep1-retraced\\picture_inset.txt)\n");
    blend_ = GetFileAttributesA((std::string(modDir()) + "\\picture_blend.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (blend_) logf("picture: blended over the game's own world (ep1-retraced\\picture_blend.txt)\n");
    game::keepWorld(inset_ || blend_);
    input::setBlock(picture_.block());
}

void Renderer::presentFrame() {
    const Swe1rPicture* block = picture_.block();
    const bool vsync = !block || block->vsyncOff == 0;
    const HRESULT presented = swapchain_->Present(vsync ? 1 : 0, !vsync && swapFlags_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (presented == DXGI_ERROR_DEVICE_REMOVED || presented == DXGI_ERROR_DEVICE_RESET) deviceLost();
}

void Renderer::deviceLost() {
    static bool said = false;
    if (said) return;
    said = true;
    logf("renderer: the GPU was reset or removed (%08lx): the game's picture stops; start the game again\n",
         unsigned long(device_ ? device_->GetDeviceRemovedReason() : 0));
}

bool Renderer::backBuffer(ID3D11Texture2D*& back, ID3D11RenderTargetView*& view) {
    back = nullptr;
    view = nullptr;
    if (FAILED(swapchain_->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back ||
        FAILED(device_->CreateRenderTargetView(back, nullptr, &view)) || !view) {
        release(back);
        deviceLost();
        return false;
    }
    return true;
}

bool Renderer::createShaders() {
    ID3DBlob* vs = compile("vs", "vs_4_0");
    ID3DBlob* ps = compile("ps", "ps_4_0");
    ID3DBlob* bvs = compile("blitVs", "vs_4_0");
    ID3DBlob* bps = compile("blitPs", "ps_4_0");
    if (!vs || !ps || !bvs || !bps) return false;
    device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_);
    device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &ps_);
    device_->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &blitVs_);
    device_->CreatePixelShader(bps->GetBufferPointer(), bps->GetBufferSize(), nullptr, &blitPs_);
    if (ID3DBlob* hps = compile("blitHdrPs", "ps_4_0")) {
        device_->CreatePixelShader(hps->GetBufferPointer(), hps->GetBufferSize(), nullptr, &blitHdrPs_);
        release(hps);
    }
    D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 1, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    device_->CreateInputLayout(elements, 4, vs->GetBufferPointer(), vs->GetBufferSize(), &layout_);
    release(vs);
    release(ps);
    release(bvs);
    release(bps);
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 64;
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device_->CreateBuffer(&cb, nullptr, &constants_);
    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = FALSE; // pre-transformed: the game clipped already
    device_->CreateRasterizerState(&rs, &g_raster);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    device_->CreateSamplerState(&sd, &linearClamp_);
    return vs_ && ps_ && layout_ && blitVs_ && blitPs_;
}

bool Renderer::createTargets() {
    shownRead_ = nullptr; // (they may be among the textures made again)
    shownTexture_ = nullptr;
    for (int i = 0; i < 2; ++i) {
        release(compareRead_[i]);
        release(compare_[i]);
        compareHave_[i] = false;
    }
    release(colorRead_);
    release(colorView_);
    release(color_);
    for (int i = 0; i < 3; ++i) {
        release(probe_[i]);
        probeUsed_[i] = false;
    }
    release(depthView_);
    release(depth_);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = colorFormat();
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &color_))) return false;
    ++colourChanges_;
    device_->CreateRenderTargetView(color_, nullptr, &colorView_);
    device_->CreateShaderResourceView(color_, nullptr, &colorRead_);
    for (int i = 0; i < 2; ++i) {
        if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &compare_[i])))
            device_->CreateShaderResourceView(compare_[i], nullptr, &compareRead_[i]);
    }
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &depth_))) return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(depth_, &dv, &depthView_);
    float black[4] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(colorView_, black);
    context_->ClearDepthStencilView(depthView_, D3D11_CLEAR_DEPTH, 1.0f, 0);
    return true;
}

void Renderer::resize(UINT width, UINT height) {
    if (!device_ || !width || !height || (width == width_ && height == height_)) return;
    width_ = width;
    height_ = height;
    createTargets();
    if (!replay_ || replayPicture_) picture_.create(device_, context_, width_, height_, colorFormat());
    logf("renderer: %ux%u back buffer\n", width_, height_);
}

void Renderer::setRenderState(DWORD state, DWORD value) {
    const bool held = holding(); // (before the change: the frame's first call keeps the states as they were)
    if (state < 256) renderStates_[state] = value;
    const uint32_t f[2] = {state, value};
    recordCommand(SWE1R_OP_STATE, f, sizeof(f));
    if (held) {
        HeldCall call{HeldCall::State};
        call.a = state;
        call.b = value;
        hold(call);
    }
}

void Renderer::setTextureStageState(DWORD stage, DWORD type, DWORD value) {
    const bool held = holding();
    if (stage == 0 && type < 32) stageStates_[type] = value;
    const uint32_t f[3] = {stage, type, value};
    recordCommand(SWE1R_OP_STAGE, f, sizeof(f));
    if (held) {
        HeldCall call{HeldCall::Stage};
        call.a = stage;
        call.b = type;
        call.c = value;
        hold(call);
    }
}

bool Renderer::holding() {
    if (drawingHeld_) return false;
    if (!holdDecided_) {
        holdDecided_ = true;
        holding_ = device_ && !replay_ && !inset_ && !blend_ && picture_.inStep() && game::worldReplaced();
        if (holding_) {
            std::memcpy(heldStates_, renderStates_, sizeof(heldStates_));
            std::memcpy(heldStages_, stageStates_, sizeof(heldStages_));
            ++holdFrame_;
        }
    }
    return holding_;
}

size_t Renderer::holdData(const void* data, size_t bytes) {
    const size_t at = heldData_.size();
    if (bytes) heldData_.insert(heldData_.end(), static_cast<const BYTE*>(data), static_cast<const BYTE*>(data) + bytes);
    return at;
}

void Renderer::hold(HeldCall& call) {
    call.drawFor = drawFor_;
    held_.push_back(call);
}

bool Renderer::beginTogether() {
    if (!holding()) return false; // (decides it, should this be the frame's first call)
    together_ = true;
    return true;
}

void Renderer::drawHeld() {
    if (!holding_) return;
    holding_ = false;
    drawingHeld_ = true;
    if (together_ && compare_[1]) {
        // The game's own picture first, kept; then EP1ReTraced's, the frame's.
        const float black[4] = {0, 0, 0, 1};
        const bool done = backgroundDone_;
        drawingOriginal_ = backgroundDone_ = true;
        context_->ClearRenderTargetView(colorView_, black);
        context_->ClearDepthStencilView(depthView_, D3D11_CLEAR_DEPTH, 1.0f, 0);
        playHeld(ForOriginal);
        context_->CopyResource(compare_[1], color_);
        compareHave_[1] = true;
        drawingOriginal_ = false;
        backgroundDone_ = done;
        context_->ClearRenderTargetView(colorView_, black);
        context_->ClearDepthStencilView(depthView_, D3D11_CLEAR_DEPTH, 1.0f, 0);
    }
    playHeld(ForTracer);
    for (HeldCall& call : held_) release(call.view);
    held_.clear();
    heldData_.clear();
    drawingHeld_ = false;
}

void Renderer::playHeld(DrawFor which) {
    // The calls in order, from the states the frame began with (back to the frame's last at the end).
    DWORD states[256], stages[32];
    std::memcpy(states, renderStates_, sizeof(states));
    std::memcpy(stages, stageStates_, sizeof(stages));
    std::memcpy(renderStates_, heldStates_, sizeof(heldStates_));
    std::memcpy(stageStates_, heldStages_, sizeof(heldStages_));
    for (HeldCall& call : held_) {
        const bool state = call.kind == HeldCall::State || call.kind == HeldCall::Stage;
        if (!state && call.drawFor != ForBoth && call.drawFor != which) continue;
        const BYTE* data = heldData_.data() + call.at;
        switch (call.kind) {
        case HeldCall::State:
            if (call.a < 256) renderStates_[call.a] = call.b;
            break;
        case HeldCall::Stage:
            if (call.a == 0 && call.b < 32) stageStates_[call.b] = call.c;
            break;
        case HeldCall::Draw:
            if (!backgroundDone_) background();
            submitDraw(data, UINT(call.bytes), reinterpret_cast<const WORD*>(heldData_.data() + call.at2), UINT(call.bytes2 / 2),
                       UINT(call.a), call.view, call.textureAlpha, call.textureKey);
            break;
        case HeldCall::Clear:
            clearNow(call.a, call.bytes ? reinterpret_cast<const D3DRECT*>(data) : nullptr, call.b, call.c, call.z);
            break;
        case HeldCall::Fill:
            fillNow(call.d ? &call.r1 : nullptr, BYTE(call.a), BYTE(call.b), BYTE(call.c));
            break;
        case HeldCall::Blit:
            blitNow(reinterpret_cast<const uint32_t*>(data), call.a, call.b, call.r1, call.r2);
            break;
        case HeldCall::Write:
            writeBackNow(reinterpret_cast<const uint16_t*>(data), call.a, call.r1, call.r2);
            break;
        }
    }
    std::memcpy(renderStates_, states, sizeof(states));
    std::memcpy(stageStates_, stages, sizeof(stages));
}

void Renderer::setViewport(const D3DVIEWPORT2& viewport) {
    viewport_ = viewport;
    recordCommand(SWE1R_OP_VIEWPORT, &viewport, sizeof(viewport));
}

void Renderer::recordCommand(uint32_t op, const void* a, size_t aSize, const void* b, size_t bSize, const void* c, size_t cSize) {
    if (!record::active()) return;
    if (record::empty()) {
        // A frame's first: every state as it is (a frame plays back alone).
        record::command(SWE1R_OP_SNAPSHOT, renderStates_, sizeof(renderStates_), stageStates_, sizeof(stageStates_));
        record::command(SWE1R_OP_VIEWPORT, &viewport_, sizeof(viewport_));
        recordedTexture_ = ~0ull;
        recordedFor_ = ForBoth;
    }
    if (recordedFor_ != drawFor_) {
        recordedFor_ = drawFor_;
        const uint32_t which = drawFor_ == ForOriginal ? 1u : drawFor_ == ForTracer ? 2u : 0u;
        record::command(SWE1R_OP_FOR, &which, sizeof(which));
    }
    record::command(op, a, aSize, b, bSize, c, cSize);
}

void Renderer::recordTexture() {
    // The texture drawn with: its pixels once, and which it is when that changes.
    if (!record::active()) return;
    uint64_t hash = 0;
    uint32_t flags = 0;
    if (texture_ && texture_->gpuView) {
        hash = texture_->contentHash;
        flags = (texture_->desc.ddpfPixelFormat.dwRGBAlphaBitMask ? 1u : 0u) | (texture_->hasSourceKey ? 2u : 0u);
        if (!record::hasBlob(hash)) {
            std::vector<uint32_t> rgba;
            texture_->toRgba(rgba);
            record::blob(hash, SWE1R_BLOB_RGBA, texture_->desc.dwWidth, texture_->desc.dwHeight, rgba.data(), rgba.size() * 4);
        }
    }
    const uint64_t key = hash ^ (uint64_t(flags) << 62);
    if (!record::empty() && key == recordedTexture_) return;
    const uint32_t f[3] = {uint32_t(hash), uint32_t(hash >> 32), flags};
    recordCommand(SWE1R_OP_TEXTURE, f, sizeof(f));
    recordedTexture_ = key;
}

ID3D11ShaderResourceView* Renderer::textureView(Surface* s) {
    if (!s || !device_) return nullptr;
    if (s->gpuView && !s->dirty) return s->gpuView;
    std::vector<uint32_t> rgba;
    s->toRgba(rgba);
    const UINT w = s->desc.dwWidth, h = s->desc.dwHeight;
    if (rgba.empty() || !w || !h) return nullptr;
    s->contentHash = record::hash(rgba.data(), rgba.size() * 4);
    D3D11_TEXTURE2D_DESC existing{};
    if (s->gpu) s->gpu->GetDesc(&existing);
    // (a held draw still to come uses this copy as it is: a new one, the held draw keeping the old)
    const bool inUse = holding_ && s->heldFrame == holdFrame_;
    if (!s->gpu || existing.Width != w || existing.Height != h || inUse) {
        if (s->gpuView) s->gpuView->Release();
        if (s->gpu) s->gpu->Release();
        s->gpu = nullptr;
        s->gpuView = nullptr;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{rgba.data(), w * 4, 0};
        if (FAILED(device_->CreateTexture2D(&td, &data, &s->gpu))) return nullptr;
        device_->CreateShaderResourceView(s->gpu, nullptr, &s->gpuView);
    } else {
        context_->UpdateSubresource(s->gpu, 0, nullptr, rgba.data(), w * 4, 0);
    }
    s->dirty = false;
    return s->gpuView;
}

void Renderer::applyState(bool textured, bool textureAlpha, bool textureKey) {
    const DWORD* rs = renderStates_;
    // Blend.
    const bool blend = rs[D3DRENDERSTATE_ALPHABLENDENABLE] != 0;
    DWORD src = rs[D3DRENDERSTATE_SRCBLEND], dst = rs[D3DRENDERSTATE_DESTBLEND];
    if (src == D3DBLEND_BOTHSRCALPHA) src = D3DBLEND_SRCALPHA, dst = D3DBLEND_INVSRCALPHA;
    if (src == D3DBLEND_BOTHINVSRCALPHA) src = D3DBLEND_INVSRCALPHA, dst = D3DBLEND_SRCALPHA;
    const uint64_t blendKey = (blend ? 1ull : 0ull) | uint64_t(src) << 8 | uint64_t(dst) << 16;
    ID3D11BlendState*& bs = g_blends[blendKey];
    if (!bs) {
        D3D11_BLEND_DESC bd{};
        auto& t = bd.RenderTarget[0];
        t.BlendEnable = blend;
        t.SrcBlend = blendOf(src);
        t.DestBlend = blendOf(dst);
        t.BlendOp = D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ONE;
        t.DestBlendAlpha = D3D11_BLEND_ZERO;
        t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &bs);
    }
    context_->OMSetBlendState(bs, nullptr, 0xffffffff);
    // Depth.
    const bool zTest = rs[D3DRENDERSTATE_ZENABLE] != 0;
    const bool zWrite = rs[D3DRENDERSTATE_ZWRITEENABLE] != 0;
    DWORD func = rs[D3DRENDERSTATE_ZFUNC];
    if (func < 1 || func > 8) func = D3DCMP_LESSEQUAL;
    const uint64_t depthKey = (zTest ? 1ull : 0ull) | (zWrite ? 2ull : 0ull) | uint64_t(func) << 8;
    ID3D11DepthStencilState*& ds = g_depths[depthKey];
    if (!ds) {
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = zTest || zWrite;
        dd.DepthWriteMask = zWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = zTest ? D3D11_COMPARISON_FUNC(func) : D3D11_COMPARISON_ALWAYS;
        device_->CreateDepthStencilState(&dd, &ds);
    }
    context_->OMSetDepthStencilState(ds, 0);
    context_->RSSetState(g_raster);
    // Sampler.
    const DWORD* ts = stageStates_;
    const bool linear = ts[D3DTSS_MAGFILTER] != D3DTFG_POINT || ts[D3DTSS_MINFILTER] != D3DTFN_POINT;
    auto address = [](DWORD a) {
        return a == D3DTADDRESS_CLAMP ? D3D11_TEXTURE_ADDRESS_CLAMP
               : a == D3DTADDRESS_MIRROR ? D3D11_TEXTURE_ADDRESS_MIRROR
                                         : D3D11_TEXTURE_ADDRESS_WRAP;
    };
    const uint64_t samplerKey = (linear ? 1ull : 0ull) | uint64_t(ts[D3DTSS_ADDRESSU]) << 8 | uint64_t(ts[D3DTSS_ADDRESSV]) << 16;
    ID3D11SamplerState*& ss = g_samplers[samplerKey];
    if (!ss) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = address(ts[D3DTSS_ADDRESSU]);
        sd.AddressV = address(ts[D3DTSS_ADDRESSV]);
        sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device_->CreateSamplerState(&sd, &ss);
    }
    context_->PSSetSamplers(0, 1, &ss);
    // Constants.
    Constants c{};
    c.targetSize[0] = float(width_);
    c.targetSize[1] = float(height_);
    const DWORD fog = rs[D3DRENDERSTATE_FOGCOLOR];
    c.fogColor[0] = float((fog >> 16) & 0xff) / 255.0f;
    c.fogColor[1] = float((fog >> 8) & 0xff) / 255.0f;
    c.fogColor[2] = float(fog & 0xff) / 255.0f;
    c.fogColor[3] = 1.0f;
    c.fogStart = asFloat(rs[D3DRENDERSTATE_FOGTABLESTART]);
    c.fogEnd = asFloat(rs[D3DRENDERSTATE_FOGTABLEEND]);
    c.alphaRef = float(rs[D3DRENDERSTATE_ALPHAREF] & 0xff);
    // EP1ReTraced's depth, while its picture stands for the game's track and pods.
    ID3D11ShaderResourceView* pictureDepth = nullptr;
    if (!inset_ && !blend_ && !drawingOriginal_ && (replayPicture_ || game::worldReplaced())) pictureDepth = picture_.depth(c.pictureDepth);
    c.pictureDepth[3] = pictureDepth ? 1.0f : 0.0f;
    context_->PSSetShaderResources(1, 1, &pictureDepth);
    UINT flags = 0;
    if (textured) {
        flags |= Textured;
        if (rs[D3DRENDERSTATE_TEXTUREMAPBLEND] == D3DTBLEND_MODULATEALPHA) flags |= ModulateAlpha;
        if (textureAlpha) flags |= TextureHasAlpha;
        if (textureKey && rs[D3DRENDERSTATE_COLORKEYENABLE]) flags |= TextureHasAlpha;
    }
    if (rs[D3DRENDERSTATE_FOGENABLE]) {
        flags |= Fog;
        if (rs[D3DRENDERSTATE_FOGTABLEMODE] != D3DFOG_NONE) {
            flags |= FogFromDepth;
            if (c.fogEnd > 1.0f) flags |= FogUsesW;
            // (for EP1ReTraced's classic picture: the game's fog as it draws with it)
            if (Swe1rPicture* block = picture_.block()) {
                block->fogStart = c.fogStart;
                block->fogEnd = c.fogEnd;
                block->fogColor = rs[D3DRENDERSTATE_FOGCOLOR] | 0xff000000u;
            }
        }
    }
    if (rs[D3DRENDERSTATE_SPECULARENABLE]) flags |= Specular;
    if (rs[D3DRENDERSTATE_ALPHATESTENABLE]) flags |= AlphaTest | (rs[D3DRENDERSTATE_ALPHAFUNC] & 15) << AlphaFuncShift;
    // Colour-keyed textures without alpha test still drop their keyed texels.
    if (textured && textureKey && rs[D3DRENDERSTATE_COLORKEYENABLE] && !(flags & AlphaTest))
        flags |= AlphaTest | (D3DCMP_NOTEQUAL << AlphaFuncShift);
    c.flags = flags;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(context_->Map(constants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &c, sizeof(c));
        context_->Unmap(constants_, 0);
    }
    context_->VSSetConstantBuffers(0, 1, &constants_);
    context_->PSSetConstantBuffers(0, 1, &constants_);
}

void Renderer::draw(D3DPRIMITIVETYPE type, DWORD fvf, const void* data, DWORD vertexCount, const WORD* indices,
                    DWORD indexCount) {
    if (!device_ || !data || !vertexCount) return;
    ++colourChanges_;
    const bool held = holding();
    if (!held && !backgroundDone_) background();
    if (record::active()) {
        // (the texture once its GPU copy is made, below)
        drawRecordPending_ = true;
    }
    // The vertices in the shaders' layout.
    static std::vector<Vertex> verts;
    verts.resize(vertexCount);
    const BYTE* p = static_cast<const BYTE*>(data);
    const bool rhw = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    for (DWORD i = 0; i < vertexCount; ++i) {
        Vertex& v = verts[i];
        std::memcpy(&v.x, p, 12);
        p += 12;
        v.rhw = 1.0f;
        if (rhw) {
            std::memcpy(&v.rhw, p, 4);
            p += 4;
        }
        v.diffuse = 0xffffffff;
        v.specular = 0xff000000;
        if (fvf & D3DFVF_DIFFUSE) {
            std::memcpy(&v.diffuse, p, 4);
            p += 4;
        }
        if (fvf & D3DFVF_SPECULAR) {
            std::memcpy(&v.specular, p, 4);
            p += 4;
        }
        v.u = v.v = 0.0f;
        const DWORD texCount = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
        if (texCount) {
            std::memcpy(&v.u, p, 8);
            p += 8 * texCount;
        }
    }
    // Indices as a list (fans become lists).
    static std::vector<WORD> list;
    list.clear();
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    auto index = [&](DWORD i) -> WORD { return indices ? indices[i] : WORD(i); };
    const DWORD count = indices ? indexCount : vertexCount;
    switch (type) {
    case D3DPT_TRIANGLEFAN:
        for (DWORD i = 2; i < count; ++i) list.insert(list.end(), {index(0), index(i - 1), index(i)});
        break;
    case D3DPT_TRIANGLESTRIP: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
    case D3DPT_LINELIST: topology = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; break;
    case D3DPT_LINESTRIP: topology = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
    case D3DPT_POINTLIST: topology = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; break;
    default: break;
    }
    if (list.empty())
        for (DWORD i = 0; i < count; ++i) list.push_back(index(i));
    if (list.empty()) return;
    ID3D11ShaderResourceView* view = texture_ ? textureView(texture_) : nullptr;
    if (drawRecordPending_) {
        drawRecordPending_ = false;
        recordTexture();
        const DWORD texCount = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
        const size_t stride = 12 + (rhw ? 4 : 0) + ((fvf & D3DFVF_DIFFUSE) ? 4 : 0) + ((fvf & D3DFVF_SPECULAR) ? 4 : 0) + 8 * texCount;
        const uint32_t f[4] = {uint32_t(type), fvf, vertexCount, indices ? indexCount : 0u};
        recordCommand(SWE1R_OP_DRAW, f, sizeof(f), data, stride * vertexCount, indices, indices ? indexCount * 2 : 0);
    }
    const bool textureAlpha = view && texture_->desc.ddpfPixelFormat.dwRGBAlphaBitMask;
    const bool textureKey = view && texture_->hasSourceKey;
    if (held) {
        HeldCall call{HeldCall::Draw};
        call.a = DWORD(topology);
        call.bytes = verts.size() * sizeof(Vertex);
        call.at = holdData(verts.data(), call.bytes);
        call.bytes2 = list.size() * sizeof(WORD);
        call.at2 = holdData(list.data(), call.bytes2);
        call.view = view;
        if (view) {
            view->AddRef();
            texture_->heldFrame = holdFrame_;
        }
        call.textureAlpha = textureAlpha;
        call.textureKey = textureKey;
        hold(call);
        return;
    }
    submitDraw(verts.data(), UINT(verts.size() * sizeof(Vertex)), list.data(), UINT(list.size()), UINT(topology), view,
               textureAlpha, textureKey);
}

void Renderer::submitDraw(const void* vertices, UINT vertexBytes, const WORD* list, UINT indexCount, UINT topology,
                          ID3D11ShaderResourceView* view, bool textureAlpha, bool textureKey) {
    // Upload (buffers grow as needed).
    auto upload = [&](ID3D11Buffer*& buffer, UINT bind, const void* src, UINT bytes) {
        D3D11_BUFFER_DESC bd{};
        if (buffer) buffer->GetDesc(&bd);
        if (!buffer || bd.ByteWidth < bytes) {
            release(buffer);
            bd = {};
            bd.ByteWidth = std::max<UINT>(bytes * 2, 64 * 1024);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = bind;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            device_->CreateBuffer(&bd, nullptr, &buffer);
        }
        D3D11_MAPPED_SUBRESOURCE m;
        if (buffer && SUCCEEDED(context_->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, src, bytes);
            context_->Unmap(buffer, 0);
        }
    };
    upload(vertices_, D3D11_BIND_VERTEX_BUFFER, vertices, vertexBytes);
    upload(indices_, D3D11_BIND_INDEX_BUFFER, list, indexCount * UINT(sizeof(WORD)));
    applyState(view != nullptr, textureAlpha, textureKey);
    UINT stride = sizeof(Vertex), offset = 0;
    context_->IASetVertexBuffers(0, 1, &vertices_, &stride, &offset);
    context_->IASetIndexBuffer(indices_, DXGI_FORMAT_R16_UINT, 0);
    context_->IASetInputLayout(layout_);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY(topology));
    context_->VSSetShader(vs_, nullptr, 0);
    context_->PSSetShader(ps_, nullptr, 0);
    context_->PSSetShaderResources(0, 1, &view);
    D3D11_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &colorView_, depthView_);
    context_->DrawIndexed(indexCount, 0, 0);
}

void Renderer::clear(DWORD count, const D3DRECT* rects, DWORD flags, DWORD color, float z) {
    if (!device_) return;
    if (flags & D3DCLEAR_TARGET) ++colourChanges_;
    if (record::active()) {
        const DWORD n = rects ? count : 0;
        uint32_t f[4] = {n, flags, color, 0};
        std::memcpy(&f[3], &z, 4);
        recordCommand(SWE1R_OP_CLEAR, f, sizeof(f), rects, n * sizeof(D3DRECT));
    }
    if (holding()) {
        HeldCall call{HeldCall::Clear};
        call.a = rects ? count : 0;
        call.b = flags;
        call.c = color;
        call.z = z;
        call.bytes = rects ? count * sizeof(D3DRECT) : 0;
        call.at = holdData(rects, call.bytes);
        hold(call);
        return;
    }
    clearNow(count, rects, flags, color, z);
}

void Renderer::clearNow(DWORD count, const D3DRECT* rects, DWORD flags, DWORD color, float z) {
    const float c[4] = {float((color >> 16) & 0xff) / 255.0f, float((color >> 8) & 0xff) / 255.0f, float(color & 0xff) / 255.0f,
                        float((color >> 24) & 0xff) / 255.0f};
    if (flags & D3DCLEAR_TARGET) {
        if (count && rects) {
            for (DWORD i = 0; i < count; ++i) {
                D3D11_RECT r{rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2};
                context_->ClearView(colorView_, c, &r, 1);
            }
        } else {
            context_->ClearRenderTargetView(colorView_, c);
        }
        background();
    }
    if (flags & D3DCLEAR_ZBUFFER) context_->ClearDepthStencilView(depthView_, D3D11_CLEAR_DEPTH, z, 0);
}

void Renderer::fill(const RECT* rect, BYTE r, BYTE g, BYTE b) {
    if (!device_) return;
    ++colourChanges_;
    if (record::active()) {
        const uint32_t f[8] = {rect ? 1u : 0u, uint32_t(rect ? rect->left : 0), uint32_t(rect ? rect->top : 0),
                               uint32_t(rect ? rect->right : 0), uint32_t(rect ? rect->bottom : 0), r, g, b};
        recordCommand(SWE1R_OP_FILL, f, sizeof(f));
    }
    if (holding()) {
        HeldCall call{HeldCall::Fill};
        call.a = r;
        call.b = g;
        call.c = b;
        call.d = rect ? 1u : 0u;
        if (rect) call.r1 = *rect;
        hold(call);
        return;
    }
    fillNow(rect, r, g, b);
}

void Renderer::fillNow(const RECT* rect, BYTE r, BYTE g, BYTE b) {
    const float c[4] = {r / 255.0f, g / 255.0f, b / 255.0f, 1.0f};
    if (rect) {
        D3D11_RECT d{rect->left, rect->top, rect->right, rect->bottom};
        context_->ClearView(colorView_, c, &d, 1);
    } else {
        context_->ClearRenderTargetView(colorView_, c);
    }
}

void Renderer::present() {
    if (!device_) return;
    // In step with EP1ReTraced: this frame's state to it first, its picture of that very state waited for
    // (at most 50 ms, as when the game waits for the frame before), then the frame held drawn over it.
    bool handedOver = false;
    if (holding_) {
        input::frame(width_, height_);
        game::frame();
        handedOver = true;
        if (const Swe1rBridge* bridge = game::bridge()) frameWaitMs_ += picture_.waitForPictureOf(bridge->frame, 50.0);
        pictureWaited_ = true;
        drawHeld();
        pictureWaited_ = false;
    }
    holdDecided_ = false; // (the next frame decides again at its first call)
    if (!backgroundDone_) background(); // a frame without 3D draws
    const bool world = !game::worldReplaced(); // (this frame's: the game drew its own world)
    if (hiddenFrame_) {
        // Drawn by the game with its whole world for the recording only: not shown.
        picture_.endFrame(context_);
        backgroundDone_ = false;
        input::frame(width_, height_);
        markUnusedState(true);
        game::frame();
        record::frame(game::bridge(), picture_.block(), width_, height_, input::photo(), world, true);
        hiddenFrame_ = false;
        originalFrame_ = originalShown_;
        game::showOriginal(originalFrame_);
        if (input::photo()) photoLoop();
        return;
    }
    // The window's size: the swap chain follows it.
    RECT client{};
    GetClientRect(window_, &client);
    UINT w = UINT(std::max<LONG>(client.right, 1)), h = UINT(std::max<LONG>(client.bottom, 1));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    swapchain_->GetDesc1(&sd);
    if (sd.Width != w || sd.Height != h) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        swapchain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swapFlags_);
    }
    if (blend_) {
        // Half and half over the whole frame.
        if (ID3D11ShaderResourceView* picture = picture_.acquire()) {
            D3D11_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
            const float full[4] = {0, 0, 1, 1};
            blitTo(colorView_, picture, vp, full, 0.5f);
            picture_.drawn(context_);
        }
    }
    if (inset_) {
        // The top right corner, a third of the size.
        if (ID3D11ShaderResourceView* picture = picture_.acquire()) {
            const float w = float(width_) / 3.0f, h = float(height_) / 3.0f;
            D3D11_VIEWPORT inset{float(width_) - w - 16.0f, 16.0f, w, h, 0, 1};
            const float full[4] = {0, 0, 1, 1};
            blitTo(colorView_, picture, inset, full);
            picture_.drawn(context_);
        }
    }
    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* backView = nullptr;
    if (!backBuffer(back, backView)) return;
    const float black[4] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(backView, black);
    // The back buffer, its shape kept, as large as the window allows.
    float scale = std::min(float(w) / float(width_), float(h) / float(height_));
    float bw = float(width_) * scale, bh = float(height_) * scale;
    D3D11_VIEWPORT vp{(float(w) - bw) * 0.5f, (float(h) - bh) * 0.5f, bw, bh, 0, 1};
    const float full[4] = {0, 0, 1, 1};
    // The comparison: this frame kept as its kind's latest; the two side by side, EP1ReTraced's on the
    // left (its share from EP1ReTraced's menu, or its wipe), the game's own on the right (or the left).
    const UINT gameSide = (inset_ || blend_) ? 0 : picture_.gameSide();
    const bool split = gameSide > 0 && gameSide < 10000;
    // Recording both (EP1ReTraced's picture and the game's own, two files): the same way.
    const bool both = !inset_ && !blend_ && picture_.captureBoth();
    // EP1ReTraced shows the frames (its window inside the game's): each one copied for it, none presented here.
    // The window then leaves EP1ReTraced's alone when it paints (WS_CLIPCHILDREN).
    // Only frames with EP1ReTraced's 3D under them (a video or a menu without 3D: presented here, EP1ReTraced's window
    // hidden). EP1ReTraced's asking, not this frame's own: recording both's frames of the game's own world too.
    // Not while the comparison shows any of the game's own picture (a wipe, all the game's): those frames
    // are the game's, at its own pace, no frame generation for them.
    const bool tracerPresents = picture_.tracerPresents() && !inset_ && !blend_ && game::tracerDrawsWorld() && gameSide == 0;
    if (Swe1rPicture* block = picture_.block()) block->hostShown = tracerPresents ? 1u : 0u;
    clipChildren(tracerPresents);
    const int kind = originalFrame_ ? 1 : 0;
    if ((split || both) && compare_[kind]) {
        context_->CopyResource(compare_[kind], color_);
        compareHave_[kind] = true;
    }
    splitCut_ = -1.0f;
    if (split && compareHave_[0] && compareHave_[1]) {
        splitGameLeft_ = picture_.gameSideLeft();
        splitCut_ = splitGameLeft_ ? float(gameSide) / 10000.0f : float(10000 - gameSide) / 10000.0f;
        drawSplit(backView, vp, true);
    } else {
        // Just after a comparison (a wipe's end), or recording both, this frame may be of the other
        // kind: the last one of the kind now wanted instead, until one comes (no flicker).
        const int want = gameSide >= 10000 ? 1 : 0;
        const bool stale = !split && kind != want && compareHave_[want] && compareRead_[want];
        shownRead_ = stale ? compareRead_[want] : colorRead_;
        shownTexture_ = stale ? compare_[want] : color_;
        blitTo(backView, shownRead_, vp, full, 1.0f, false, true);
        if (!split && !both && !stale) compareHave_[0] = compareHave_[1] = false;
    }
    if (split) shownRead_ = colorRead_, shownTexture_ = color_;
    drawNotice(backView, vp);
    // The next frame: while comparing (or recording both, or in a session capture, which keeps both) the
    // game draws both in it, or, not in step (nothing held to draw twice), they take turns;
    // else all the game's (100) or all EP1ReTraced's. Asked for and not done (no 3D view in this frame, or not
    // held): the next one is the game's alone, then asked for again.
    const bool together = (split || both || record::active()) && picture_.inStep() && game::canDrawTogether() &&
                          game::tracerDrawsWorld() && (!togetherAsked_ || together_);
    togetherAsked_ = together;
    originalFrame_ = !together && ((split || both) ? !originalFrame_ : gameSide >= 10000);
    game::drawTogether(together);
    // Recording: now and then a frame with the game's whole world, not shown (the game's own picture).
    originalShown_ = originalFrame_;
    // (not when it draws both)
    if (!originalFrame_ && !together && record::worldNext()) originalFrame_ = hiddenFrame_ = true;
    game::showOriginal(originalFrame_);
    probeCursorColour();
    // EP1ReTraced's recording: this frame as shown (at the game's size, its own encoding), before the overlay;
    // recording both: this frame as drawn, whichever kind it is.
    {
        int slot = -1;
        if (both && together_ && compareRead_[1]) {
            // (the game's own of this same frame, for its file)
            if (ID3D11RenderTargetView* capture = picture_.beginCapture(slot)) {
                const D3D11_VIEWPORT whole{0.0f, 0.0f, float(width_), float(height_), 0.0f, 1.0f};
                blitTo(capture, compareRead_[1], whole, full, 1.0f, false, false);
                picture_.endCapture(context_, slot, 1);
            }
        }
        if (ID3D11RenderTargetView* capture = picture_.beginCapture(slot)) {
            const D3D11_VIEWPORT whole{0.0f, 0.0f, float(width_), float(height_), 0.0f, 1.0f};
            if (both) {
                blitTo(capture, colorRead_, whole, full, 1.0f, false, false);
            } else if (splitCut_ >= 0.0f) {
                drawSplit(capture, whole, false);
            } else {
                blitTo(capture, shownRead_ ? shownRead_ : colorRead_, whole, full, 1.0f, false, false);
            }
            picture_.endCapture(context_, slot, both ? kind : 0);
            if (tracerPresents) picture_.finishCapture(context_, slot);
        }
    }
    tellSessionCapture();
    // Where the frame goes in the window: EP1ReTraced's own window goes there when it shows the frames.
    if (Swe1rPicture* block = picture_.block()) {
        block->presentRect[0] = int32_t(vp.TopLeftX);
        block->presentRect[1] = int32_t(vp.TopLeftY);
        block->presentRect[2] = int32_t(vp.Width + 0.5f);
        block->presentRect[3] = int32_t(vp.Height + 0.5f);
    }
    if (!tracerPresents) {
        // EP1ReTraced's UI (its menu) over everything, last.
        if (ID3D11ShaderResourceView* overlay = picture_.overlay()) blitTo(backView, overlay, vp, full, 1.0f, true, true);
        recordingDot(backView, vp);
    }
    if (!handedOver) {
        input::frame(width_, height_);
        // This frame's state to EP1ReTraced now, before Present (which may wait for the display): its next
        // picture starts sooner. (In step, the game's own world this frame while the two take turns: no
        // picture of it wanted. All the game's own: EP1ReTraced goes on, so that its pictures are there at once.)
        markUnusedState(kind == 1 && (split || both));
        game::frame();
    }
    if (!tracerPresents) presentFrame();
    release(backView);
    release(back);
    picture_.endFrame(context_);
    measurePacing(handedOver);
    updateHdr();
    backgroundDone_ = false;
    const bool drewBoth = together_;
    together_ = false;
    record::frame(game::bridge(), picture_.block(), width_, height_, input::photo(), world, true, drewBoth);
    record::pace();
    if (input::photo()) photoLoop();
}

void Renderer::photoLoop() {
    while (input::photo()) {
        // The window's messages (the game's own window procedure, through ours: the Ctrl shortcuts, keys).
        MSG msg;
        bool quit = false;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                PostQuitMessage(int(msg.wParam)); // for the game's own loop
                quit = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (quit) {
            input::endPhoto();
            break;
        }
        input::photoFrame();
        input::frame(width_, height_);
        game::keepAlive();
        record::frame(game::bridge(), picture_.block(), width_, height_, input::photo(), false, false);
        // EP1ReTraced's newest picture, and its menu over it, the window's size, its shape kept.
        ID3D11ShaderResourceView* picture = picture_.acquire();
        RECT client{};
        GetClientRect(window_, &client);
        const UINT w = UINT(std::max<LONG>(client.right, 1)), h = UINT(std::max<LONG>(client.bottom, 1));
        ID3D11Texture2D* back = nullptr;
        ID3D11RenderTargetView* backView = nullptr;
        if (!backBuffer(back, backView)) {
            Sleep(16); // (no picture to show: not spinning)
            continue;
        }
        const float black[4] = {0, 0, 0, 1};
        context_->ClearRenderTargetView(backView, black);
        const float scale = std::min(float(w) / float(width_), float(h) / float(height_));
        const float bw = float(width_) * scale, bh = float(height_) * scale;
        D3D11_VIEWPORT vp{(float(w) - bw) * 0.5f, (float(h) - bh) * 0.5f, bw, bh, 0, 1};
        const float full[4] = {0, 0, 1, 1};
        tellSessionCapture();
        // (EP1ReTraced showing the frames: each new picture once, none presented here)
        const bool tracerPresents = picture_.tracerPresents(), fresh = picture_.tookNewer();
        if (Swe1rPicture* block = picture_.block()) block->hostShown = tracerPresents ? 1u : 0u;
        if (picture) {
            blitTo(backView, picture, vp, full, 1.0f, false, true);
            // (EP1ReTraced's recording: the picture as shown)
            int slot = -1;
            if (ID3D11RenderTargetView* capture = !tracerPresents || fresh ? picture_.beginCapture(slot) : nullptr) {
                const D3D11_VIEWPORT whole{0.0f, 0.0f, float(width_), float(height_), 0.0f, 1.0f};
                blitTo(capture, picture, whole, full, 1.0f, false, false);
                picture_.endCapture(context_, slot);
                if (tracerPresents) picture_.finishCapture(context_, slot);
            }
            picture_.drawn(context_);
        }
        if (tracerPresents) {
            // (EP1ReTraced shows it; nothing presented here: a moment's rest instead of the display's wait)
            if (!fresh) Sleep(1);
        } else {
            if (ID3D11ShaderResourceView* overlay = picture_.overlay()) blitTo(backView, overlay, vp, full, 1.0f, true, true);
            recordingDot(backView, vp);
            presentFrame();
        }
        release(backView);
        release(back);
        picture_.endFrame(context_);
        updateHdr(); // (HDR switched in EP1ReTraced's menu here too)
    }
}

void Renderer::drawSplit(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp, bool display) {
    const float cut = splitCut_;
    D3D11_VIEWPORT left = vp, right = vp;
    left.Width = vp.Width * cut;
    right.TopLeftX = vp.TopLeftX + left.Width;
    right.Width = vp.Width - left.Width;
    const float leftSrc[4] = {0, 0, cut, 1}, rightSrc[4] = {cut, 0, 1, 1};
    // (compareRead_[0]: EP1ReTraced's frames, [1]: the game's own)
    if (left.Width > 0.0f) blitTo(target, compareRead_[splitGameLeft_ ? 1 : 0], left, leftSrc, 1.0f, false, display);
    if (right.Width > 0.0f) blitTo(target, compareRead_[splitGameLeft_ ? 0 : 1], right, rightSrc, 1.0f, false, display);
    // The line between (picture pixels, scaled as the picture is).
    const UINT pixels = picture_.dividerPixels();
    if (pixels > 0) {
        const float scale = vp.Width / float(width_);
        const float half = std::max(float(pixels) * scale * 0.5f, 0.5f);
        const float x = right.TopLeftX;
        const float white[4] = {1, 1, 1, 1};
        const D3D11_RECT line{LONG(x - half + 0.5f), LONG(vp.TopLeftY), LONG(x + half + 0.5f), LONG(vp.TopLeftY + vp.Height)};
        context_->ClearView(target, white, &line, 1);
    }
}

void Renderer::measurePacing(bool held) {
    Swe1rPicture* block = picture_.block();
    const Swe1rBridge* bridge = game::bridge();
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const double ms = lastPresent_ ? double(now.QuadPart - lastPresent_) * 1000.0 / double(frequency.QuadPart) : 0.0;
    lastPresent_ = now.QuadPart;
    if (!pacing_.since) pacing_.since = now.QuadPart;
    // EP1ReTraced's picture this frame: the game frame whose state it was made from (+ 1), and whether
    // it is newer than the last frame's.
    const uint32_t made = picture_.currentFrame();
    const bool newer = picture_.tookNewer();
    const bool pictured = made && bridge && game::worldReplaced();
    const uint32_t age = pictured ? bridge->frame - (made - 1) : 0;
    const double waited = frameWaitMs_;
    frameWaitMs_ = 0.0;
    if (ms > 0.0 && ms < 250.0) { // (pauses left out)
        ++pacing_.frames;
        if (held) ++pacing_.held;
        pacing_.frameMs += ms;
        pacing_.waitMs += waited;
        pacing_.maxFrameMs = std::max(pacing_.maxFrameMs, ms);
        if (pictured && age < 1000) {
            ++pacing_.pictured;
            pacing_.ages += age;
            pacing_.maxAge = std::max(pacing_.maxAge, age);
            if (!newer) ++pacing_.repeats;
        }
        if (block) {
            const float k = 0.05f;
            block->gameFrameMs += (float(ms) - block->gameFrameMs) * k;
            block->gameWaitMs += (float(waited) - block->gameWaitMs) * k;
            if (pictured && age < 1000) {
                block->pictureAge += (float(age) - block->pictureAge) * k;
                block->pictureRepeats += ((newer ? 0.0f : 1.0f) - block->pictureRepeats) * k;
            }
        }
    }
    const double seconds = double(now.QuadPart - pacing_.since) / double(frequency.QuadPart);
    if (seconds >= 5.0) {
        if (pacing_.frames) {
            const double mean = pacing_.frameMs / pacing_.frames;
            if (pacing_.pictured)
                logf("pacing: game %.0f fps (%.2f ms, longest %.1f; waited for EP1ReTraced %.2f ms a frame), EP1ReTraced's picture %.2f "
                     "frames old (at most %u), %.0f%% of frames with no newer one; in step %.0f%% of frames (%u drawn early)\n",
                     1000.0 / mean, mean, pacing_.maxFrameMs, pacing_.waitMs / pacing_.frames, pacing_.ages / pacing_.pictured,
                     pacing_.maxAge, 100.0 * pacing_.repeats / pacing_.pictured, 100.0 * pacing_.held / pacing_.frames, heldEarly_);
            else
                logf("pacing: game %.0f fps (%.2f ms, longest %.1f), EP1ReTraced's picture not shown\n", 1000.0 / mean, mean,
                     pacing_.maxFrameMs);
        }
        heldEarly_ = 0;
        pacing_ = Pacing{};
        pacing_.since = now.QuadPart;
    }
}

void Renderer::background() {
    backgroundDone_ = true;
    if (drawingOriginal_) return; // (the game's own picture of a frame that has both)
    if (replay_) {
        // A recording's frame drawn with EP1ReTraced: its picture under it.
        if (ID3D11ShaderResourceView* picture = replayPicture_ ? picture_.acquire() : nullptr) {
            D3D11_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
            const float full[4] = {0, 0, 1, 1};
            blitTo(colorView_, picture, vp, full);
            picture_.drawn(context_);
        }
        return;
    }
    if (inset_ || blend_) return;
    // The game at EP1ReTraced's pace (when EP1ReTraced asks): its picture of the frame before, made from the
    // state handed over at that frame's end, waited for (at most 50 ms: a stall in EP1ReTraced, like a
    // scene load, never holds the game long).
    if (game::worldReplaced() && !pictureWaited_)
        if (const Swe1rBridge* bridge = game::bridge()) frameWaitMs_ += picture_.waitForPictureOf(bridge->frame, 50.0);
    // Taken every frame (EP1ReTraced waits for that to make the next), drawn only while the game
    // leaves its track and pods to EP1ReTraced (else they would hide it anyway).
    ID3D11ShaderResourceView* picture = picture_.acquire();
    if (!picture || !game::worldReplaced()) return;
    D3D11_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
    const float full[4] = {0, 0, 1, 1};
    blitTo(colorView_, picture, vp, full);
    picture_.drawn(context_);
}

void Renderer::blitTo(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* source, const D3D11_VIEWPORT& vp,
                      const float src[4], float opacity, bool premultiplied, bool display) {
    if (target == colorView_) ++colourChanges_; // (the game's frame changed: EP1ReTraced's picture under it, the blend, the inset)
    struct {
        float src[4], dst[4];
    } rects{{src[0], src[1], src[2], src[3]}, {-1, 1, 1, -1}};
    static ID3D11Buffer* blitConstants = nullptr;
    if (!blitConstants) {
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(rects);
        cb.Usage = D3D11_USAGE_DYNAMIC;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        device_->CreateBuffer(&cb, nullptr, &blitConstants);
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(context_->Map(blitConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &rects, sizeof(rects));
        context_->Unmap(blitConstants, 0);
    }
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->RSSetViewports(1, &vp);
    context_->RSSetState(g_raster);
    static ID3D11BlendState* mix = nullptr;
    if (!mix) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &mix);
    }
    static ID3D11BlendState* over = nullptr; // premultiplied alpha
    if (!over) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device_->CreateBlendState(&bd, &over);
    }
    const float factor[4] = {opacity, opacity, opacity, opacity};
    context_->OMSetBlendState(premultiplied ? over : opacity < 1.0f ? mix : nullptr, factor, 0xffffffff);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->VSSetShader(blitVs_, nullptr, 0);
    const bool hdr = display && hdr_ && blitHdrPs_;
    if (hdr) {
        if (!hdrConstants_) {
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = 16;
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            device_->CreateBuffer(&cb, nullptr, &hdrConstants_);
        }
        D3D11_MAPPED_SUBRESOURCE hm;
        if (hdrConstants_ && SUCCEEDED(context_->Map(hdrConstants_, 0, D3D11_MAP_WRITE_DISCARD, 0, &hm))) {
            const float k[4] = {hdrScale_, hdrScrgb_ ? 0.0f : 1.0f, 0, 0};
            std::memcpy(hm.pData, k, sizeof(k));
            context_->Unmap(hdrConstants_, 0);
        }
        context_->PSSetConstantBuffers(2, 1, &hdrConstants_);
    }
    context_->PSSetShader(hdr ? blitHdrPs_ : blitPs_, nullptr, 0);
    context_->VSSetConstantBuffers(1, 1, &blitConstants);
    context_->PSSetShaderResources(0, 1, &source);
    context_->PSSetSamplers(0, 1, &linearClamp_);
    context_->Draw(4, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context_->PSSetShaderResources(0, 1, &none);
}

void Renderer::drawNotice(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp) {
    const std::string text = game::tracerProblem();
    if (text.empty()) return;
    if (text != noticeText_) {
        // Its picture: the text in white on a dark box, drawn with GDI, premultiplied alpha.
        noticeText_ = text;
        noticeSince_ = GetTickCount();
        release(noticeView_);
        release(noticeTexture_);
        wchar_t wide[1024] = {};
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide, 1024);
        HDC dc = CreateCompatibleDC(nullptr);
        const int size = std::max(14, int(vp.Height / 40.0f));
        HFONT font = CreateFontW(-size, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);
        RECT r{0, 0, LONG(vp.Width * 0.9f), 0};
        DrawTextW(dc, wide, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        const int pad = size / 2;
        noticeWidth_ = UINT(r.right + 2 * pad), noticeHeight_ = UINT(r.bottom + 2 * pad);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = LONG(noticeWidth_);
        bi.bmiHeader.biHeight = -LONG(noticeHeight_); // (top down)
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bitmap && bits) {
            HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
            std::memset(bits, 0, size_t(noticeWidth_) * noticeHeight_ * 4);
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkMode(dc, TRANSPARENT);
            RECT t{pad, pad, LONG(noticeWidth_) - pad, LONG(noticeHeight_) - pad};
            DrawTextW(dc, wide, -1, &t, DT_WORDBREAK | DT_NOPREFIX);
            GdiFlush();
            // White text over black at 70%: premultiplied, the text's coverage its brightness.
            uint32_t* p = static_cast<uint32_t*>(bits);
            for (size_t i = 0; i < size_t(noticeWidth_) * noticeHeight_; ++i) {
                const uint32_t c = (p[i] >> 8) & 0xff; // (green: the coverage)
                const uint32_t a = 179 + c * (255 - 179) / 255;
                p[i] = c | c << 8 | c << 16 | a << 24; // (RGBA in memory: R, G, B, A)
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = noticeWidth_;
            td.Height = noticeHeight_;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{bits, noticeWidth_ * 4, 0};
            if (SUCCEEDED(device_->CreateTexture2D(&td, &data, &noticeTexture_)))
                device_->CreateShaderResourceView(noticeTexture_, nullptr, &noticeView_);
            SelectObject(dc, oldBitmap);
            DeleteObject(bitmap);
        }
        SelectObject(dc, oldFont);
        DeleteObject(font);
        DeleteDC(dc);
        logf("notice: %s\n", text.c_str());
    }
    if (!noticeView_ || GetTickCount() - noticeSince_ > 20000) return;
    const D3D11_VIEWPORT at{vp.TopLeftX + 16.0f, vp.TopLeftY + 16.0f, float(noticeWidth_), float(noticeHeight_), 0, 1};
    const float full[4] = {0, 0, 1, 1};
    blitTo(target, noticeView_, at, full, 1.0f, true);
}

void Renderer::probeCursorColour() {
    Swe1rPicture* block = picture_.block();
    if (!block || !input::menuOpen()) return;
    if (!probe_[0]) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = td.Height = 1;
        td.MipLevels = td.ArraySize = 1;
        td.Format = colorFormat();
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (ID3D11Texture2D*& t : probe_) device_->CreateTexture2D(&td, nullptr, &t);
    }
    // The oldest copy, if the GPU is done with it.
    const int oldest = (probeIndex_ + 1) % 3;
    D3D11_MAPPED_SUBRESOURCE m;
    if (probeUsed_[oldest] && probe_[oldest] &&
        SUCCEEDED(context_->Map(probe_[oldest], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
        if (hdr_) {
            const uint16_t* h = static_cast<const uint16_t*>(m.pData);
            block->cursorColor = uint32_t(toByte(h[0])) | uint32_t(toByte(h[1])) << 8 | uint32_t(toByte(h[2])) << 16 | 0xFF000000u;
        } else {
            block->cursorColor = *static_cast<const uint32_t*>(m.pData);
        }
        context_->Unmap(probe_[oldest], 0);
    }
    // This frame's pixel under the cursor.
    const UINT x = UINT(std::clamp<int32_t>(int32_t(block->cursor[0]), 0, int32_t(width_) - 1));
    const UINT y = UINT(std::clamp<int32_t>(int32_t(block->cursor[1]), 0, int32_t(height_) - 1));
    D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
    // What is shown there: either side of a comparison, else the frame.
    ID3D11Texture2D* shown = shownTexture_ ? shownTexture_ : color_;
    if (splitCut_ >= 0.0f) shown = (float(x) < splitCut_ * float(width_)) != splitGameLeft_ ? compare_[0] : compare_[1];
    if (probe_[probeIndex_] && shown) {
        context_->CopySubresourceRegion(probe_[probeIndex_], 0, 0, 0, 0, shown, 0, &box);
        probeUsed_[probeIndex_] = true;
    }
    probeIndex_ = (probeIndex_ + 1) % 3;
}

void Renderer::tellSessionCapture() {
    // A capture (Alt+L) going on: said to EP1ReTraced every frame (whoever presents), which shows it with its
    // own recording's (amber).
    if (Swe1rPicture* block = picture_.block()) {
        block->sessionCaptureSeconds = uint32_t(record::seconds());
        block->sessionCapture = record::active() ? 1u : 0u;
    }
}

void Renderer::recordingDot(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp) {
    // A capture going on without EP1ReTraced: a red square in the picture's top left corner.
    if (!record::active() || !picture_.producerGone()) return;
    const float red[4] = {0.9f, 0.05f, 0.05f, 1.0f};
    const LONG x = LONG(vp.TopLeftX) + 12, y = LONG(vp.TopLeftY) + 12;
    const D3D11_RECT dot{x, y, x + 14, y + 14};
    context_->ClearView(target, red, &dot, 1);
}

void Renderer::updateHdr() {
    Swe1rPicture* block = picture_.block();
    if ((!block && !hdrForced_) || replay_ || !swapchain_) return;
    // The window's display in HDR? (Once a second: it may move to another, or HDR be switched.)
    if (GetTickCount() - hdrChecked_ > 1000 && !replayPicture_ && !hdrForced_) {
        hdrChecked_ = GetTickCount();
        bool available = false;
        IDXGIOutput* output = nullptr;
        if (SUCCEEDED(swapchain_->GetContainingOutput(&output))) {
            IDXGIOutput6* output6 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void**)&output6))) {
                DXGI_OUTPUT_DESC1 desc{};
                available = SUCCEEDED(output6->GetDesc1(&desc)) && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                release(output6);
            }
            release(output);
        }
        if (available != hdrAvailable_) logf("hdr: the window's display is %s\n", available ? "in HDR" : "in SDR");
        hdrAvailable_ = available;
        block->hdrAvailable = available ? 1u : 0u;
    }
    if (block && block->paperWhiteNits >= 80.0f && block->paperWhiteNits <= 1000.0f) hdrScale_ = block->paperWhiteNits / 80.0f;
    const bool want = hdrAvailable_ && (hdrForced_ || block->hdrWanted);
    if (want == hdr_) return;
    // Between frames: the frame, the pictures (a new generation) and the swap chain in the other format.
    hdr_ = want;
    hdrScrgb_ = GetFileAttributesA((std::string(modDir()) + "\\hdr_scrgb.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
    createTargets();
    if (block) picture_.create(device_, context_, width_, height_, colorFormat());
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    context_->Flush();
    const DXGI_FORMAT backFormat = !hdr_ ? DXGI_FORMAT_B8G8R8A8_UNORM : hdrScrgb_ ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    if (FAILED(swapchain_->ResizeBuffers(0, 0, 0, backFormat, swapFlags_))) logf("hdr: the swap chain stays as it was\n");
    IDXGISwapChain3* swapchain3 = nullptr;
    if (SUCCEEDED(swapchain_->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&swapchain3))) {
        const DXGI_COLOR_SPACE_TYPE space = !hdr_ ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                                            : hdrScrgb_ ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        UINT support = 0;
        swapchain3->CheckColorSpaceSupport(space, &support);
        const HRESULT set = swapchain3->SetColorSpace1(space);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        swapchain_->GetDesc1(&sd);
        logf("hdr: swap chain format %d, colour space %d supported %s, set %s (%08lX)\n", int(sd.Format), int(space),
             (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ? "yes" : "NO", SUCCEEDED(set) ? "ok" : "FAILED", set);
        release(swapchain3);
    }
    logf("hdr: %s (paper white %.0f nits)\n", !hdr_ ? "off" : hdrScrgb_ ? "on, scRGB" : "on, HDR10", hdrScale_ * 80.0f);
}

void Renderer::markUnusedState(bool unused) {
    Swe1rPicture* block = picture_.block();
    const Swe1rBridge* bridge = game::bridge();
    if (!block || !bridge) return;
    // (the frame number game::frame() is about to hand over with this state)
    block->unusedStateFrame = unused && picture_.inStep() ? bridge->frame + 1 : 0u;
    MemoryBarrier();
}

void Renderer::clipChildren(bool on) {
    if (!window_ || on == clipping_) return;
    clipping_ = on;
    const LONG_PTR style = GetWindowLongPtrW(window_, GWL_STYLE);
    SetWindowLongPtrW(window_, GWL_STYLE, on ? style | WS_CLIPCHILDREN : style & ~LONG_PTR(WS_CLIPCHILDREN));
}

void Renderer::presentReplay() {
    if (!device_) return;
    RECT client{};
    GetClientRect(window_, &client);
    const UINT w = UINT(std::max<LONG>(client.right, 1)), h = UINT(std::max<LONG>(client.bottom, 1));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    swapchain_->GetDesc1(&sd);
    if (sd.Width != w || sd.Height != h) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        swapchain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swapFlags_);
    }
    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* backView = nullptr;
    if (!backBuffer(back, backView)) return;
    const float black[4] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(backView, black);
    const float scale = std::min(float(w) / float(width_), float(h) / float(height_));
    const float bw = float(width_) * scale, bh = float(height_) * scale;
    D3D11_VIEWPORT vp{(float(w) - bw) * 0.5f, (float(h) - bh) * 0.5f, bw, bh, 0, 1};
    const float full[4] = {0, 0, 1, 1};
    blitTo(backView, colorRead_, vp, full, 1.0f, false, true);
    // EP1ReTraced's recording (of a replay played with it), or EP1ReTraced showing it: the frame as shown.
    int slot = -1;
    const bool tracerPresents = replayPicture_ && picture_.tracerPresents();
    if (Swe1rPicture* block = picture_.block()) block->hostShown = tracerPresents ? 1u : 0u;
    clipChildren(tracerPresents);
    if (replayPicture_) {
        if (ID3D11RenderTargetView* capture = picture_.beginCapture(slot)) {
            const D3D11_VIEWPORT whole{0.0f, 0.0f, float(width_), float(height_), 0.0f, 1.0f};
            blitTo(capture, colorRead_, whole, full, 1.0f, false, false);
            picture_.endCapture(context_, slot);
            if (tracerPresents) picture_.finishCapture(context_, slot);
        }
        if (Swe1rPicture* block = picture_.block()) {
            block->presentRect[0] = int32_t(vp.TopLeftX);
            block->presentRect[1] = int32_t(vp.TopLeftY);
            block->presentRect[2] = int32_t(vp.Width + 0.5f);
            block->presentRect[3] = int32_t(vp.Height + 0.5f);
        }
    }
    if (!tracerPresents) swapchain_->Present(1, 0);
    else Sleep(1); // (EP1ReTraced shows it)
    release(backView);
    release(back);
    if (replayPicture_) picture_.endFrame(context_);
    backgroundDone_ = false;
}

bool Renderer::exportFrame(HANDLE file) {
    if (!device_) return false;
    static ID3D11Texture2D *shown = nullptr, *staging = nullptr;
    static ID3D11RenderTargetView* shownView = nullptr;
    static UINT w = 0, h = 0;
    static bool made = false;
    if (!staging || w != width_ || h != height_ || made != hdr_) {
        release(shownView);
        release(shown);
        release(staging);
        w = width_, h = height_, made = hdr_;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = hdr_ ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &shown)) || FAILED(device_->CreateRenderTargetView(shown, nullptr, &shownView)))
            return false;
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging))) return false;
    }
    const D3D11_VIEWPORT whole{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
    const float full[4] = {0, 0, 1, 1};
    blitTo(shownView, colorRead_, whole, full, 1.0f, false, true);
    context_->CopyResource(staging, shown);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<BYTE> pixels(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y) std::memcpy(&pixels[size_t(y) * w * 4], static_cast<const BYTE*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * 4);
    context_->Unmap(staging, 0);
    for (size_t at = 0; at < pixels.size();) {
        DWORD done = 0;
        if (!WriteFile(file, &pixels[at], DWORD(std::min<size_t>(pixels.size() - at, 1 << 20)), &done, nullptr) || !done) return false;
        at += done;
    }
    return true;
}

bool Renderer::saveBackBuffer(const char* path) {
    if (!device_) return false;
    D3D11_TEXTURE2D_DESC td{};
    color_->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging))) return false;
    context_->CopyResource(staging, color_);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = false;
    if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        // A 24-bit bottom-up BMP.
        const UINT w = td.Width, h = td.Height, rowBytes = (w * 3 + 3) & ~3u;
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER ih{};
        ih.biSize = sizeof(ih);
        ih.biWidth = LONG(w);
        ih.biHeight = LONG(h);
        ih.biPlanes = 1;
        ih.biBitCount = 24;
        ih.biSizeImage = rowBytes * h;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + ih.biSizeImage;
        if (FILE* f = std::fopen(path, "wb")) {
            std::fwrite(&fh, sizeof(fh), 1, f);
            std::fwrite(&ih, sizeof(ih), 1, f);
            std::vector<BYTE> row(rowBytes, 0);
            for (UINT y = 0; y < h; ++y) {
                const BYTE* src = static_cast<const BYTE*>(m.pData) + size_t(h - 1 - y) * m.RowPitch;
                for (UINT x = 0; x < w; ++x) {
                    const uint16_t* h = reinterpret_cast<const uint16_t*>(src) + x * 4;
                    row[x * 3] = hdr_ ? toByte(h[2]) : src[x * 4 + 2];
                    row[x * 3 + 1] = hdr_ ? toByte(h[1]) : src[x * 4 + 1];
                    row[x * 3 + 2] = hdr_ ? toByte(h[0]) : src[x * 4];
                }
                std::fwrite(row.data(), 1, rowBytes, f);
            }
            ok = std::fclose(f) == 0;
        }
        context_->Unmap(staging, 0);
    }
    release(staging);
    return ok;
}

void Renderer::readBack(uint16_t* pixels, UINT pitch) {
    if (!device_) return;
    // (the frame held: drawn now, over the picture there is, and not held further)
    if (holding_) {
        drawHeld();
        ++heldEarly_;
    }
    D3D11_TEXTURE2D_DESC td{};
    color_->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging))) return;
    context_->CopyResource(staging, color_);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        for (UINT y = 0; y < height_; ++y) {
            const BYTE* src = static_cast<const BYTE*>(m.pData) + size_t(y) * m.RowPitch;
            uint16_t* dst = reinterpret_cast<uint16_t*>(reinterpret_cast<BYTE*>(pixels) + size_t(y) * pitch);
            for (UINT x = 0; x < width_; ++x) {
                BYTE c[3];
                for (int k = 0; k < 3; ++k) c[k] = hdr_ ? toByte(reinterpret_cast<const uint16_t*>(src)[x * 4 + k]) : src[x * 4 + k];
                dst[x] = uint16_t((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | (c[2] >> 3));
            }
        }
        context_->Unmap(staging, 0);
    }
    release(staging);
}

void Renderer::writeBack(const uint16_t* pixels, UINT pitch, const RECT* rect) {
    if (!device_) return;
    RECT r = rect ? *rect : RECT{0, 0, LONG(width_), LONG(height_)};
    r.left = std::max<LONG>(r.left, 0);
    r.top = std::max<LONG>(r.top, 0);
    r.right = std::min<LONG>(r.right, LONG(width_));
    r.bottom = std::min<LONG>(r.bottom, LONG(height_));
    if (r.right <= r.left || r.bottom <= r.top) return;
    ++colourChanges_;
    const UINT w = UINT(r.right - r.left), h = UINT(r.bottom - r.top);
    if (record::active()) {
        // Its pixels (the rectangle's rows, 565) once, and where.
        std::vector<uint16_t> rows(size_t(w) * h);
        for (UINT y = 0; y < h; ++y)
            std::memcpy(&rows[size_t(y) * w], reinterpret_cast<const BYTE*>(pixels) + size_t(r.top + y) * pitch + size_t(r.left) * 2, w * 2);
        const uint64_t hash = record::hash(rows.data(), rows.size() * 2);
        record::blob(hash, SWE1R_BLOB_RGB565, w, h, rows.data(), rows.size() * 2);
        const uint32_t f[7] = {uint32_t(hash), uint32_t(hash >> 32), 1u, uint32_t(r.left), uint32_t(r.top), uint32_t(r.right), uint32_t(r.bottom)};
        recordCommand(SWE1R_OP_WRITE, f, sizeof(f));
    }
    if (holding()) {
        // (the rectangle's rows, at their own pitch)
        HeldCall call{HeldCall::Write};
        call.a = w * 2;
        call.r1 = {0, 0, LONG(w), LONG(h)};
        call.r2 = r;
        call.at = heldData_.size();
        call.bytes = size_t(w) * h * 2;
        for (UINT y = 0; y < h; ++y)
            holdData(reinterpret_cast<const BYTE*>(pixels) + size_t(r.top + y) * pitch + size_t(r.left) * 2, w * 2);
        hold(call);
        return;
    }
    writeBackNow(pixels, pitch, r, r);
}

// from: the rectangle in pixels (565, pitch bytes a row); r: where it goes in the back buffer (its size).
void Renderer::writeBackNow(const uint16_t* pixels, UINT pitch, const RECT& from, const RECT& r) {
    const UINT w = UINT(r.right - r.left), h = UINT(r.bottom - r.top);
    std::vector<uint32_t> rgba(size_t(w) * h);
    for (UINT y = 0; y < h; ++y) {
        const uint16_t* src = reinterpret_cast<const uint16_t*>(reinterpret_cast<const BYTE*>(pixels) + size_t(from.top + y) * pitch) + from.left;
        for (UINT x = 0; x < w; ++x) {
            const uint16_t p = src[x];
            const uint32_t R = (p >> 11) * 255 / 31, G = ((p >> 5) & 63) * 255 / 63, B = (p & 31) * 255 / 31;
            rgba[size_t(y) * w + x] = R | G << 8 | B << 16 | 0xff000000u;
        }
    }
    D3D11_BOX box{UINT(r.left), UINT(r.top), 0, UINT(r.right), UINT(r.bottom), 1};
    if (hdr_) {
        std::vector<uint16_t> half(rgba.size() * 4);
        for (size_t i = 0; i < rgba.size(); ++i)
            for (int k = 0; k < 4; ++k) half[i * 4 + k] = DirectX::PackedVector::XMConvertFloatToHalf(float((rgba[i] >> (8 * k)) & 255u) / 255.0f);
        context_->UpdateSubresource(color_, 0, &box, half.data(), w * 8, 0);
        return;
    }
    context_->UpdateSubresource(color_, 0, &box, rgba.data(), w * 4, 0);
}

void Renderer::blit(const uint32_t* rgba, UINT width, UINT height, const RECT& src, const RECT& dst) {
    if (!device_ || !width || !height) return;
    ++colourChanges_;
    if (record::active()) {
        const uint64_t hash = record::hash(rgba, size_t(width) * height * 4);
        record::blob(hash, SWE1R_BLOB_RGBA, width, height, rgba, size_t(width) * height * 4);
        const uint32_t f[10] = {uint32_t(hash), uint32_t(hash >> 32), uint32_t(src.left), uint32_t(src.top), uint32_t(src.right),
                                uint32_t(src.bottom), uint32_t(dst.left), uint32_t(dst.top), uint32_t(dst.right), uint32_t(dst.bottom)};
        recordCommand(SWE1R_OP_BLIT, f, sizeof(f));
    }
    if (holding()) {
        HeldCall call{HeldCall::Blit};
        call.a = width;
        call.b = height;
        call.r1 = src;
        call.r2 = dst;
        call.bytes = size_t(width) * height * 4;
        call.at = holdData(rgba, call.bytes);
        hold(call);
        return;
    }
    blitNow(rgba, width, height, src, dst);
}

void Renderer::blitNow(const uint32_t* rgba, UINT width, UINT height, const RECT& src, const RECT& dst) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{rgba, width * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, &data, &tex))) return;
    device_->CreateShaderResourceView(tex, nullptr, &view);
    D3D11_VIEWPORT vp{float(dst.left), float(dst.top), float(dst.right - dst.left), float(dst.bottom - dst.top), 0, 1};
    const float uv[4] = {float(src.left) / width, float(src.top) / height, float(src.right) / width, float(src.bottom) / height};
    blitTo(colorView_, view, vp, uv);
    release(view);
    release(tex);
}

void Renderer::readDepth(uint16_t* pixels, UINT pitch) {
    if (!device_) return;
    // The frame held: nothing drawn yet. The game reads its depth for its suns' cover, which
    // EP1ReTraced's own measure stands for while it draws the world (game.cpp, hookPlaceSuns): far.
    if (holding_) {
        for (UINT y = 0; y < height_; ++y)
            std::fill_n(reinterpret_cast<uint16_t*>(reinterpret_cast<BYTE*>(pixels) + size_t(y) * pitch), width_, uint16_t(0xFFFF));
        return;
    }
    D3D11_TEXTURE2D_DESC td{};
    depth_->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging))) return;
    context_->CopyResource(staging, depth_);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(context_->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        for (UINT y = 0; y < height_; ++y) {
            const float* src = reinterpret_cast<const float*>(static_cast<const BYTE*>(m.pData) + size_t(y) * m.RowPitch);
            uint16_t* dst = reinterpret_cast<uint16_t*>(reinterpret_cast<BYTE*>(pixels) + size_t(y) * pitch);
            for (UINT x = 0; x < width_; ++x) dst[x] = uint16_t(std::clamp(src[x], 0.0f, 1.0f) * 65535.0f + 0.5f);
        }
        context_->Unmap(staging, 0);
    }
    release(staging);
}
