// Recording: a frame (display-encoded, at the recording's size) into 4:2:0 (or 4:4:4) Y'CbCr,
// limited range, for the video encoder (VideoEncoder's slot images: luma at the coded size, chroma
// at half, or the same in 4:4:4).
// record8.slang / record10.slang set YUV_TEN_BIT (8-bit BT.709, or 10-bit BT.2020 in the high bits).
#ifndef YUV_TEN_BIT
#define YUV_TEN_BIT 0
#endif
#if YUV_TEN_BIT
#define LUMA_FORMAT "r16"
#define CHROMA_FORMAT "rg16"
#else
#define LUMA_FORMAT "r8"
#define CHROMA_FORMAT "rg8"
#endif

[[vk::binding(0, 0)]] [format("rgba16f")] RWTexture2D<float4> gFrame;
[[vk::binding(1, 0)]] [format(LUMA_FORMAT)] RWTexture2D<float> gLuma;
[[vk::binding(2, 0)]] [format(CHROMA_FORMAT)] RWTexture2D<float2> gChroma;

struct RecordPush {
    uint width, height;           // the frame (gFrame)
    uint codedWidth, codedHeight; // the encoder's (the frame's edge repeated past it)
    uint mode;                    // 0 SDR (sRGB-encoded BT.709), 1 HDR10 (PQ BT.2020), 2 the game's HDR (sRGB-encoded,
                                  // 1 = paper white, highlights above)
    float paperWhite;             // nits (mode 2)
    uint chroma444;               // 1: chroma at every pixel (4:4:4), else per 2x2 block
    uint pad0;
};
[[vk::push_constant]] ConstantBuffer<RecordPush> rp;

static const float3x3 BT709_TO_BT2020 = float3x3(0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612,
                                                0.0163916, 0.0880132, 0.8955950);

float srgbToLinearSigned(float c) {
    float a = abs(c);
    float l = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);
    return c < 0.0 ? -l : l;
}

float3 pqOf(float3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

// The pixel's non-linear R'G'B' in the recording's colour space (0..1).
float3 encodedAt(int2 p) {
    p = min(p, int2(rp.width - 1, rp.height - 1));
    float3 c = gFrame[p].rgb;
    if (rp.mode != 2) return saturate(c);
    float3 l = float3(srgbToLinearSigned(c.r), srgbToLinearSigned(c.g), srgbToLinearSigned(c.b));
    return pqOf(max(mul(BT709_TO_BT2020, l), 0.0) * rp.paperWhite);
}

float lumaCode(float y) {
#if YUV_TEN_BIT
    return (64.0 + 876.0 * saturate(y)) * 64.0 / 65535.0;
#else
    return (16.0 + 219.0 * saturate(y)) / 255.0;
#endif
}

float chromaCode(float c) {
#if YUV_TEN_BIT
    return (512.0 + 896.0 * clamp(c, -0.5, 0.5)) * 64.0 / 65535.0;
#else
    return (128.0 + 224.0 * clamp(c, -0.5, 0.5)) / 255.0;
#endif
}

// One thread per 2x2 block: its four lumas and their mean chroma (4:4:4: each pixel's).
[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid: SV_DispatchThreadID) {
    const uint2 block = tid.xy;
    if (block.x * 2 >= rp.codedWidth || block.y * 2 >= rp.codedHeight) return;
    const bool bt2020 = rp.mode != 0;
    const float kr = bt2020 ? 0.2627 : 0.2126, kb = bt2020 ? 0.0593 : 0.0722;
    float cb = 0.0, cr = 0.0;
    for (int dy = 0; dy < 2; ++dy) {
        for (int dx = 0; dx < 2; ++dx) {
            const int2 p = int2(block * 2) + int2(dx, dy);
            const float3 e = encodedAt(p);
            const float y = kr * e.r + (1.0 - kr - kb) * e.g + kb * e.b;
            const float pb = (e.b - y) / (2.0 * (1.0 - kb)), pr = (e.r - y) / (2.0 * (1.0 - kr));
            cb += pb;
            cr += pr;
            if (uint(p.x) < rp.codedWidth && uint(p.y) < rp.codedHeight) {
                gLuma[p] = lumaCode(y);
                if (rp.chroma444 != 0) gChroma[p] = float2(chromaCode(pb), chromaCode(pr));
            }
        }
    }
    if (rp.chroma444 == 0) gChroma[block] = float2(chromaCode(cb * 0.25), chromaCode(cr * 0.25));
}
