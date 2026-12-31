// The movie's drawing over a finished frame (src/movie.cpp), one operation a dispatch, in the picture's own
// encoded values: a capture's two pictures side by side, a title, a flat colour, a mix with another frame.

[[vk::binding(0, 0)]] [format("rgba16f")] RWTexture2D<float4> gPicture;
[[vk::binding(1, 0)]] Texture2D<float4> gA;
[[vk::binding(2, 0)]] Texture2D<float4> gB;
[[vk::binding(3, 0)]] [format("rgba16f")] RWTexture2D<float4> gShown;

struct Push {
    int x0, y0, x1, y1; // where it is drawn
    float4 colour;      // FILL
    float amount;       // how much of it
    int op;             // 0 SIDES, 1 SPRITE, 2 FILL, 3 MIX, 4 SHOW, 5 TAKE
    int cut;            // SIDES: gA left of it, gB from it on (columns)
    uint hdr;
    float paperWhite;
    int spriteX, spriteY;
    float soft; // SIDES, MIX: the wipe's edge (0: none, a cut or an even mix); colour.xy its way, colour.z how far it is (0..1)
};
[[vk::push_constant]] ConstantBuffer<Push> pc;

static const float3x3 BT709_TO_BT2020 = float3x3(0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612,
                                                0.0163916, 0.0880132, 0.8955950);

// An sRGB colour (0..1, 1 = paper white) as the picture holds it.
float3 encoded(float3 c) {
    if (pc.hdr == 0) return c;
    float3 lin = select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4));
    float3 y = pow(saturate(mul(BT709_TO_BT2020, lin) * pc.paperWhite / 10000.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}

// How much of what the wipe brings is at p: it goes across the picture along colour.xy.
float wiped(int2 p) {
    uint w, h;
    gPicture.GetDimensions(w, h);
    const float2 half = float2(w, h) * 0.5;
    const float d = dot(float2(p) + 0.5 - half, pc.colour.xy) / dot(half, abs(pc.colour.xy));
    const float edge = -1.0 - pc.soft + pc.colour.z * (2.0 + 2.0 * pc.soft);
    return 1.0 - smoothstep(edge - pc.soft, edge + pc.soft, d);
}

float4 cubic(float t) { // (Catmull-Rom)
    float t2 = t * t, t3 = t2 * t;
    return 0.5 * float4(-t3 + 2.0 * t2 - t, 3.0 * t3 - 5.0 * t2 + 2.0, -3.0 * t3 + 4.0 * t2 + t, t3 - t2);
}

// A picture of any size at the output's pixel p.
float3 fitted(Texture2D<float4> t, int2 p, uint2 size) {
    uint w, h;
    t.GetDimensions(w, h);
    if (w == size.x && h == size.y) return t.Load(int3(p, 0)).rgb;
    float2 at = (float2(p) + 0.5) * float2(w, h) / float2(size) - 0.5;
    int2 base = int2(floor(at));
    float4 wx = cubic(at.x - float(base.x)), wy = cubic(at.y - float(base.y));
    float3 sum = 0.0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            sum += t.Load(int3(clamp(base + int2(i - 1, j - 1), int2(0), int2(w, h) - 1), 0)).rgb * wx[i] * wy[j];
    return saturate(sum);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid: SV_DispatchThreadID) {
    const int2 p = int2(tid.xy) + int2(pc.x0, pc.y0);
    if (p.x >= pc.x1 || p.y >= pc.y1) return;
    if (pc.op == 0) {
        uint w, h;
        gPicture.GetDimensions(w, h);
        if (pc.soft > 0.0) { // (gA over gB)
            const float k = wiped(p);
            float3 c = k < 1.0 ? fitted(gB, p, uint2(w, h)) : 0.0;
            if (k > 0.0) c = lerp(c, fitted(gA, p, uint2(w, h)), k);
            gPicture[p] = float4(c, 1.0);
            return;
        }
        gPicture[p] = float4(p.x < pc.cut ? fitted(gA, p, uint2(w, h)) : fitted(gB, p, uint2(w, h)), 1.0);
    } else if (pc.op == 1) {
        const float4 s = gA.Load(int3(p - int2(pc.spriteX, pc.spriteY), 0));
        gPicture[p] = float4(lerp(gPicture[p].rgb, encoded(s.rgb), s.a * pc.amount), 1.0);
    } else if (pc.op == 2) {
        gPicture[p] = float4(lerp(gPicture[p].rgb, encoded(pc.colour.rgb), pc.amount), 1.0);
    } else if (pc.op == 3) {
        gPicture[p] = float4(lerp(gA.Load(int3(p, 0)).rgb, gPicture[p].rgb, pc.soft > 0.0 ? wiped(p) : pc.amount), 1.0);
    } else if (pc.op == 5) { // TAKE: the window's picture, EP1ReTraced's menu on it
        gPicture[p] = float4(gShown[p].rgb, 1.0);
    } else {
        gShown[p] = gPicture[p];
    }
}
