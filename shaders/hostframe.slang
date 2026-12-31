// Inside the game, EP1ReTraced showing the game's frames (Renderer::presentHostFrame): the game's frame and
// EP1ReTraced's UI layer, both already fitted into the window at the swapchain's size, into what the
// swapchain shows. SDR: as they are (sRGB-encoded). HDR10: the game's frame (sRGB-encoded; in HDR
// float, 1 = paper white, highlights above) into PQ BT.2020, the UI at paper white.
// gFinal has the UI over the frame. For frame generation: gHudless without any HUD (EP1ReTraced's picture
// the frame was drawn over, gUnder, when known; else the frame) and gUiOut what it leaves as it is:
// where the frame differs from that picture (the game drew there: its HUD, a pixel round it for its
// soft edges) the frame, opaque, and EP1ReTraced's UI over it.

[[vk::binding(0, 0)]] [format("rgba16f")] RWTexture2D<float4> gScene;
[[vk::binding(1, 0)]] [format("rgba8")] RWTexture2D<float4> gUi;
[[vk::binding(2, 0)]] [format("rgba16f")] RWTexture2D<float4> gFinal;
[[vk::binding(3, 0)]] [format("rgba16f")] RWTexture2D<float4> gUnder;
[[vk::binding(4, 0)]] [format("rgba8")] RWTexture2D<float4> gUiOut;
[[vk::binding(5, 0)]] [format("rgba16f")] RWTexture2D<float4> gHudless;

struct HostPush {
    uint width, height; // the swapchain's
    uint outputHdr;     // 1: the swapchain is HDR10 (PQ BT.2020), else SDR (sRGB-encoded)
    float paperWhite;   // nits (HDR10)
    uint under;         // 1: gUnder holds the picture the frame was drawn over
    uint pad0, pad1, pad2;
};
[[vk::push_constant]] ConstantBuffer<HostPush> hp;

static const float3x3 BT709_TO_BT2020 = float3x3(0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612,
                                                0.0163916, 0.0880132, 0.8955950);

float srgbToLinearSigned(float c) {
    float a = abs(c);
    float l = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);
    return c < 0.0 ? -l : l;
}

float3 srgbToLinear(float3 c) { return float3(srgbToLinearSigned(c.r), srgbToLinearSigned(c.g), srgbToLinearSigned(c.b)); }

float3 pqOf(float3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid: SV_DispatchThreadID) {
    const uint2 p = tid.xy;
    if (p.x >= hp.width || p.y >= hp.height) return;
    const float3 scene = gScene[p].rgb;
    const float4 ui = gUi[p]; // premultiplied, sRGB-encoded
    float3 hudless = scene;
    float4 uiOut = ui;
    if (hp.under != 0) {
        bool drawn = false;
        const int r = 1; // (a pixel round: its soft edges)
        for (int dy = -r; dy <= r && !drawn; ++dy)
            for (int dx = -r; dx <= r && !drawn; ++dx) {
                const uint2 q = uint2(clamp(int2(p) + int2(dx, dy), int2(0, 0), int2(hp.width - 1, hp.height - 1)));
                const float3 f = gScene[q].rgb, u = gUnder[q].rgb;
                const float3 d = abs(f - u);
                drawn = drawn || max(d.r, max(d.g, d.b)) > max(1.5 / 255.0, 0.004 * max(u.r, max(u.g, u.b)));
            }
        hudless = gUnder[p].rgb;
        if (drawn) uiOut = float4(ui.rgb + saturate(scene) * (1.0 - ui.a), 1.0);
    }
    gUiOut[p] = uiOut;
    if (hp.outputHdr == 0) {
        const float3 s = saturate(scene);
        gHudless[p] = float4(saturate(hudless), 1.0);
        gFinal[p] = float4(s * (1.0 - ui.a) + ui.rgb, 1.0);
        return;
    }
    // In linear light, BT.709 (1 = paper white), then PQ.
    const float3 lin = srgbToLinear(scene);
    const float3 uiLin = ui.a > 0.0 ? srgbToLinear(saturate(ui.rgb / ui.a)) * ui.a : float3(0.0, 0.0, 0.0);
    gHudless[p] = float4(pqOf(max(mul(BT709_TO_BT2020, srgbToLinear(hudless)), 0.0) * hp.paperWhite), 1.0);
    gFinal[p] = float4(pqOf(max(mul(BT709_TO_BT2020, lin * (1.0 - ui.a) + uiLin), 0.0) * hp.paperWhite), 1.0);
}
