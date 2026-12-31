// Declarations shared by every pass: frame constants, bindings, helpers.
// All passes use one descriptor set layout; each pass touches a subset.

static const float PI = 3.14159265359;
static const float RAY_EPSILON = 1e-3;
static const uint ATROUS_ITERATIONS = 5; // final result lands in gAtrousB

// Matches FrameConstants in src/renderer.h.
// The camera is a perspective one: camPos = the eye, camForward = direction through the
// frustum centre (unit axis + off-centre tangents), camRight/camUp = unit axes scaled by the
// half extents as tangents, so dir = camForward + camRight * ndc.x + camUp * ndc.y.
struct FrameConstants {
    float4 camPos;
    float4 camRight;
    float4 camUp;
    float4 camForward;
    float4 prevCamPos;  // previous frame, for reprojection
    float4 prevCamRight;
    float4 prevCamUp;
    float4 sunDir;      // xyz towards the light used for NEE (sun, or moon at night), w = cos(angular radius)
    float4 sunColor;    // rgb = that light's irradiance above the atmosphere, w = exposure
    float4 display;     // x = paper white nits, y = peak nits, z = 1 for HDR10 output
    float4 time;        // x = time (s, animation), w = accumulation window in frames while animating (0 = unlimited)
    uint4 frame;        // x = accumulated frames (raw mode), y = max bounces, z = width, w = height
    uint4 flags;        // x = denoiser on, y = monotonic frame counter, z = max history, w = reset history
    float4 jitter;      // xy = primary sample offset from the pixel centre (render pixels), z = 1 when set (DLSS)
    uint4 output;       // xy = display (swapchain) size; frame.zw is the render size
    float4 sky;         // xyz = true sun direction (drives scattering), w = time in seconds (clouds)
    float4 skyParams;   // xyz = solar irradiance above the atmosphere, w = cloud coverage (0..1)
    float4 clouds;      // x = 1 / cloud size (scene units), yz = wind drift so far, w = shadow strength
    float4 prevCamForward; // previous frame, for reprojection
    uint4 view;         // y = 1 to blend the UI layer, z unused, w = view index
    uint4 mesh;          // the triangle mesh scene: x = its first TLAS instance, y = how many (one per
                         // group, the group in the custom index), zw = its own sky's table size
                         // (gMeshSky; 0 = none)
    uint4 meshLights;    // x = its glowing triangles (gMeshLights), y = their total weight (float bits),
                         // z = the moving ones (gMeshMovingLights), w = their total weight
    float4 meshLook;     // x = how much the baked vertex colours tint the albedo (0..1), y = albedo scale,
                         // z = its sky's brightness (0 = black; < 0 = the physical sky instead), w = the physical
                         // sun's strength under its sky
    float4 sun2Dir;      // a second sun (Tatooine's): xyz towards it, w = cos(angular radius)
    float4 sun2Color;    // rgb = its irradiance relative to the first sun's, w = the chance a light
                         // sample picks it instead of the first (0 = no second sun)
    float4 sunLook;      // x = 1: the suns' disks are not seen straight from the camera (they still
                         // light and shine in reflections; the game draws its own sun sprites)
    float4 fog;          // height fog: rgb its colour (linear), w its density at fogShape.y (per unit; 0 = none)
    float4 fogShape;     // x = thinning with height (1 / units), y = ground level, z = sun strength, w = forward share
    float4 fogGlow;      // rgb = the light the fog gives off itself (0 = none), w = the vertex colours' hue in the albedo (0..1)
    float4 heat;         // heat haze: x = sources, y = bend (radians), z = ripple speed, w = blur share
    float4 heatA[16];    // per source (a capsule): one end, w its radius
    float4 heatB[16];    // the other end, w its strength
    float4 glare;        // the bright light's glare: x strength (0 = none), y threshold (exposed scene units), z levels,
                         // w the least of the sun's disk the fog hides (its transmittance)
    float4 streak;       // its star: x strength (0 = none), y what is left one texel along, z points, w angle (radians)
    float4 skyPieces[12]; // the game's sky's moving pieces (SKY_PIECES), 3 rows each: from now back to rest
    float4 materialLook; // the materials' maps scaled at shading: x roughness, y metallic, z emission;
                         // w = what the picture shows (0 the path traced one, else a map: MATERIAL_VIEW_*)
    uint4 quality;       // scalability: x = relief (0 flat, 1 normal maps only, 2 parallax on what the camera
                         // sees, 3 parallax everywhere: reflections and bounces too), y = parallax's most steps
    float4 motionBlur;   // per pixel, along its motion: x the track's (and the sky's), y the podracers' (each a
                         // share of a frame's motion: 0 none, 1 all of it), z samples, w the longest (a share
                         // of the picture's width)
    uint4 skinMotion;    // the skinned group's last frame vertices (its own motion): x its group (0 = none),
                         // y its first vertex, z how many, w where the last frame's start in gMeshVertices
    float4 levelLights;  // the track's placed lights: x how many (renderer.h); z: how shut in the camera is (the fog's sky light); w: the headlights' softened falloff (1 + its square), 0 = none on
    float4 levelLightPos[64];   // xyz where, w radius (negative: bulb seen)
    float4 levelLightColor[64]; // rgb intensity, w range
    float4 levelLightSpot[2];   // the headlights (the last [0].w of the lights): xyz the way each shines
    float4 classic;      // the classic picture (the game's look, drawn here where its own picture is not to be had):
                         // x its share of the width (0..1), y 1 = it on the left, z the line between (pixels),
                         // w bits: 1 draw it (the classic pass), 2 also into gClassicOut (recorded)
    float4 classicFog;   // its fog, the game's (linear over the view depth): rgb its colour (display values), w 1 = on
    float4 classicFogRange; // x where it starts, y where it is whole (scene units)
};
static const uint MATERIAL_VIEW_ALBEDO = 1u;
static const uint MATERIAL_VIEW_ROUGHNESS = 2u;
static const uint MATERIAL_VIEW_METALLIC = 3u;
static const uint MATERIAL_VIEW_EMISSIVE = 4u;
static const uint MATERIAL_VIEW_HEIGHT = 5u;
static const uint MATERIAL_VIEW_NORMAL = 6u;
static const uint SKY_PIECES = 4u;

// Instance mask of everything traced (shadow rays included).
static const uint MASK_OPAQUE = 0x01;

// Octahedral normal encoding (unit vector <-> [-1, 1]^2).
float2 octEncode(float3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 p = n.xy;
    if (n.z < 0.0) p = (1.0 - abs(p.yx)) * float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    return p;
}

float3 octDecode(float2 p) {
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

// G-buffer texel: xyz = world position, w = a code (an integer, exact in a float):
// bit 0 hit, then the normal octahedral-encoded in two 10-bit fields.
struct GBuffer {
    float3 position;
    float3 normal;
    bool hit;
    bool pod; // part of a podracer (MESH_POD: its motion blur apart from the track's)
};

// w: a code kept exact in a float (under 2^24): bit 0 hit, 1..20 the normal, 21 a podracer's.
float4 encodeGBuffer(float3 position, float3 normal, bool hit, bool pod = false) {
    if (!hit) return float4(position, 0.0);
    uint2 q = uint2(clamp(octEncode(normal) * 0.5 + 0.5, 0.0, 1.0) * 1023.0 + 0.5);
    uint code = 1u | (q.x << 1) | (q.y << 11) | (pod ? 1u << 21 : 0u);
    return float4(position, float(code));
}

GBuffer decodeGBuffer(float4 texel) {
    GBuffer g;
    g.position = texel.xyz;
    uint code = uint(texel.w + 0.5);
    g.hit = (code & 1u) != 0;
    g.pod = (code & (1u << 21)) != 0;
    float2 q = float2(float((code >> 1) & 1023u), float((code >> 11) & 1023u)) / 1023.0;
    g.normal = g.hit ? octDecode(q * 2.0 - 1.0) : float3(0.0);
    return g;
}

[[vk::binding(0, 0)]] RaytracingAccelerationStructure gScene;
[[vk::binding(1, 0)]] ConstantBuffer<FrameConstants> fc;
// Eye adaptation's measure (the meter pass in denoise.slang): x = sum of log luminance, y = count;
// read back by the renderer.
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> gMeter; // [0] the scene's luminance (meter), [1] round the camera

// Path tracer outputs (current frame).
[[vk::binding(3, 0)]] [format("rgba16f")] RWTexture2D<float4> gNoisy;  // radiance / primary albedo
[[vk::binding(4, 0)]] [format("rgba16f")] RWTexture2D<float4> gAlbedo; // primary albedo (demodulation)
// G-buffer (see encodeGBuffer), current and previous frame (swapped every frame by descriptor set).
[[vk::binding(5, 0)]] [format("rgba32f")] RWTexture2D<float4> gGBufferCur;
[[vk::binding(6, 0)]] [format("rgba32f")] RWTexture2D<float4> gGBufferPrev;
// Denoiser history.
[[vk::binding(7, 0)]] [format("rgba16f")] RWTexture2D<float4> gHistColorCur; // rgb, a = history length
[[vk::binding(8, 0)]] [format("rgba16f")] RWTexture2D<float4> gHistColorPrev;
[[vk::binding(9, 0)]] [format("rgba16f")] RWTexture2D<float4> gHistMomentsCur; // xy = luminance moments
[[vk::binding(10, 0)]] [format("rgba16f")] RWTexture2D<float4> gHistMomentsPrev;
[[vk::binding(11, 0)]] [format("rgba16f")] RWTexture2D<float4> gAtrousA; // rgb, a = variance
[[vk::binding(12, 0)]] [format("rgba16f")] RWTexture2D<float4> gAtrousB;
[[vk::binding(13, 0)]] [format("rgba32f")] RWTexture2D<float4> gAccum;  // raw progressive mode
[[vk::binding(14, 0)]] [format("rgba16f")] RWTexture2D<float4> gOutput; // display-encoded, display size
// Upscaler interface (render size unless noted).
[[vk::binding(15, 0)]] [format("rgba16f")] RWTexture2D<float4> gColor;  // exposed linear HDR colour (DLSS input)
[[vk::binding(16, 0)]] [format("r32f")] RWTexture2D<float> gDepth;      // perspective clip depth, 1 = far
[[vk::binding(17, 0)]] [format("rg16f")] RWTexture2D<float2> gMotion;   // to previous frame, render pixels
[[vk::binding(18, 0)]] [format("rgba16f")] RWTexture2D<float4> gScaled; // display size: DLSS output, or gColor when off
// DLSS Ray Reconstruction guides (render size), written by the path tracer.
[[vk::binding(19, 0)]] [format("rgba16f")] RWTexture2D<float4> gDiffuseAlbedo;
[[vk::binding(20, 0)]] [format("rgba16f")] RWTexture2D<float4> gSpecularAlbedo;
[[vk::binding(21, 0)]] [format("rgba16f")] RWTexture2D<float4> gNormalRoughness; // world normal, w = linear roughness
[[vk::binding(22, 0)]] [format("r16f")] RWTexture2D<float> gSpecularHitDistance;  // primary -> specular bounce hit

// Sky (sky.slang writes these each frame).
[[vk::binding(23, 0)]] [format("rgba16f")] RWTexture2D<float4> gSkyView;  // radiance per direction, see skyUv
[[vk::binding(24, 0)]] [format("rgba16f")] RWTexture2D<float4> gSkyLight; // (0,0): sun/moon irradiance at the ground
[[vk::binding(25, 0)]] [format("rgba8")] RWTexture2D<float4> gUi;         // UI layer, display size, premultiplied
[[vk::binding(26, 0)]] Sampler2D<float4> gSkyViewSampled;                  // same image as gSkyView, filtered
[[vk::binding(45, 0)]] [format("rgba16f")] RWTexture2D<float4> gClassic;    // display size: the classic picture (linear, 1 = white)
[[vk::binding(46, 0)]] [format("rgba16f")] RWTexture2D<float4> gClassicOut; // and display-encoded, without the UI (recorded)
[[vk::binding(27, 0)]] [format("rgba16f")] RWTexture2D<float4> gHudless;  // display size: gOutput without the UI (frame generation)

// The triangle mesh scene (src/mesh_scene.h): world-space vertices, 3 indices per triangle
// (opaque triangles first, then the alpha-tested cutouts), a material per triangle, and all
// textures' RGBA8 (sRGB) texels back to back.
// Scalars only: a float3 followed by a float2 would be padded apart (std430), unlike in C++.
struct MeshVertex {
    float px, py, pz;
    float u, v;
    uint color; // RGBA8 baked colour, or a signed normal for MESH_LIT materials
    uint smooth; // its smooth normal: signed bytes x, y, z, its kind (0 none, 1 the game's, 2 the faces' averaged)
    uint pad1;
};
struct MeshMaterial {
    uint texelOffset;
    uint width, height;
    uint flags;
    uint mapOffset;          // its maps in gMeshMaps, each its texture's size (1 x 1 untextured), in turn:
                             // surface (r height, g roughness, b metallic), emissive (rgb colour sRGB, a mask),
                             // normal (tangent space * 0.5 + 0.5), the halo's blurred glow (linear)
    float emission;          // emitted radiance where its emissive mask is 1 (0 = none)
    float emissionAverage;   // mean emitted luminance over the texture (halo included): times a
                             // triangle's area, its weight in the light list
    float halo;              // how much the glowing texels light the rest of the texture round them
    float heightScale;       // its relief's depth for parallax (scene units; 0 = none)
    float uOffset, vOffset;  // scrolling textures (animated every frame)
    uint tint;               // RGBA8 (sRGB) multiplier set at run time (alpha: opacity); 0 = none
    uint albedoImage;        // its texture in gMeshImages (sRGB, mipmapped; ~0 none: gMeshTexels instead)
    uint mapImage;           // its four maps there, in turn from this one (~0 none: gMeshMaps instead)
};
static const uint MESH_TEXTURED = 1u;
static const uint MESH_MIRROR_U = 2u;
static const uint MESH_MIRROR_V = 4u;
static const uint MESH_CUTOUT = 8u;
static const uint MESH_LIT = 16u;
static const uint MESH_TRANSLUCENT = 32u;
static const uint MESH_CAMERA_HIDDEN = 64u;
static const uint MESH_CLAMP_U = 128u;
static const uint MESH_CLAMP_V = 256u;
static const uint MESH_RELIEF = 512u; // its height map is not flat: normal mapped (parallax when heightScale > 0)
static const uint MESH_HIGHLIGHT = 1024u; // shown in its texture's colour (the editor's: hovered, the selection)
static const uint MESH_POD = 2048u; // part of a podracer (its motion blur apart from the track's)
static const uint MESH_GLOW_PAINTED = 1u << 30; // its glow in the hue of its vertex colours
// With MESH_HIGHLIGHT, that colour in the flags' upper bits: 6 bits each, red from bit 12, green
// from 18, blue from 24.
float3 meshHighlightColour(uint flags) {
    return float3(float((flags >> 12) & 63u), float((flags >> 18) & 63u), float((flags >> 24) & 63u)) / 63.0;
}
[[vk::binding(28, 0)]] StructuredBuffer<MeshVertex> gMeshVertices;
[[vk::binding(29, 0)]] StructuredBuffer<uint> gMeshIndices;
[[vk::binding(30, 0)]] StructuredBuffer<uint> gMeshTriangleMaterials;
[[vk::binding(31, 0)]] StructuredBuffer<MeshMaterial> gMeshMaterials;
[[vk::binding(32, 0)]] StructuredBuffer<uint> gMeshTexels;
// Its own sky, a lat-long radiance map with its sampling tables (layout: MeshScene::skyTable).
[[vk::binding(33, 0)]] StructuredBuffer<float> gMeshSky;
// Its glowing triangles: fc.meshLights.x triangle indices, then as many cumulative weights (float bits).
[[vk::binding(34, 0)]] StructuredBuffer<uint> gMeshLights;
[[vk::binding(35, 0)]] StructuredBuffer<uint> gMeshMaps;
// Its groups (src/mesh_scene.h MeshGroup): first triangle, opaque count, the others' count.
// Group 0 is static (scene space); the others are animated parts posed by their instances.
[[vk::binding(36, 0)]] StructuredBuffer<uint4> gMeshGroups;
// The placed groups' glowing triangles this frame: (triangle, group) pairs, then the cumulative
// distribution (asfloat), meshLights.z of them.
[[vk::binding(37, 0)]] StructuredBuffer<uint> gMeshMovingLights;
// Every group's transform this frame, 3 rows (x, y, z of a 3x4), as its TLAS instance's.
[[vk::binding(38, 0)]] StructuredBuffer<float4> gMeshGroupTransforms;
// The glare (a quarter of the display size): the bright light, blurred wider each pass (A and B in
// turn), every pass's result summed.
[[vk::binding(39, 0)]] [format("rgba16f")] RWTexture2D<float4> gGlareA;
[[vk::binding(40, 0)]] [format("rgba16f")] RWTexture2D<float4> gGlareB;
[[vk::binding(41, 0)]] [format("rgba16f")] RWTexture2D<float4> gGlareSum;
[[vk::binding(42, 0)]] [format("rgba16f")] RWTexture2D<float4> gGlareS;

static const uint SKY_VIEW_WIDTH = 256;
static const uint SKY_VIEW_HEIGHT = 128;

// Sky-view LUT mapping: u = azimuth, v = elevation squeezed towards the horizon
// (where the sky changes fastest).
float2 skyUv(float3 dir) {
    float azimuth = atan2(dir.z, dir.x);
    float elevation = asin(clamp(dir.y, -1.0, 1.0));
    float v = 0.5 + 0.5 * sign(elevation) * sqrt(abs(elevation) / (0.5 * PI));
    return float2(azimuth / (2.0 * PI) + 0.5, v);
}

float3 skyDirectionFromUv(float2 uv) {
    float azimuth = (uv.x - 0.5) * 2.0 * PI;
    float v = uv.y * 2.0 - 1.0;
    float elevation = sign(v) * v * v * 0.5 * PI;
    return float3(cos(elevation) * cos(azimuth), sin(elevation), cos(elevation) * sin(azimuth));
}

// Denoiser selection in FrameConstants.flags.x.
static const uint DENOISER_OFF = 0;  // progressive accumulation
static const uint DENOISER_SVGF = 1;
static const uint DENOISER_DLSS_RR = 2; // DLSS Ray Reconstruction denoises (and upscales) the raw samples

struct PassConstants {
    uint iteration;
    uint width, height; // mirror pass: window size
    uint pad;           // a uint3 here would be 16-byte aligned and overflow the 16-byte range
};
[[vk::push_constant]] ConstantBuffer<PassConstants> pass;

// Unit forward axis of a camera from its right/up vectors, oriented like `forward`.
float3 cameraAxis(float3 right, float3 up, float3 forward) {
    float3 axis = normalize(cross(right, up));
    return dot(axis, forward) < 0.0 ? -axis : axis;
}

// Previous-frame pixel coordinate (continuous, pixel centres at +0.5).
float2 reprojectToPrevious(float3 worldPos) {
    float3 d = worldPos - fc.prevCamPos.xyz;
    float3 right = fc.prevCamRight.xyz, up = fc.prevCamUp.xyz;
    // d = t * (forward + right * ndc.x + up * ndc.y), with t the depth along the axis.
    float3 forward = fc.prevCamForward.xyz;
    float t = dot(d, cameraAxis(right, up, forward));
    if (t <= 1e-4) return float2(-1e4); // behind the previous eye
    float2 ndc = float2((dot(d, right) / t - dot(forward, right)) / dot(right, right),
                        (dot(d, up) / t - dot(forward, up)) / dot(up, up));
    return float2((ndc.x + 1.0) * 0.5, (1.0 - ndc.y) * 0.5) * float2(fc.frame.zw);
}

// Primary ray through a point of the view (ndc in -1..1, y up).
void cameraRay(float2 ndc, out float3 origin, out float3 dir) {
    origin = fc.camPos.xyz;
    dir = normalize(fc.camForward.xyz + fc.camRight.xyz * ndc.x + fc.camUp.xyz * ndc.y);
}

bool inViewport(int2 p) {
    return p.x >= 0 && p.y >= 0 && p.x < int(fc.frame.z) && p.y < int(fc.frame.w);
}

float luminance(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// ---------------------------------------------------------------- random

uint pcgHash(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float random(inout uint state) {
    state = pcgHash(state);
    return float(state) * (1.0 / 4294967296.0);
}

// ---------------------------------------------------------------- display

float linearToSrgb(float c) {
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

// Shared by SDR and HDR so shadows and midtones match: 1.0 = paper white.
// Values pass through linearly up to a knee, then roll off exponentially
// towards the display peak (peakRatio = peak / paper white, 1 for SDR). SDR
// compresses sunlit highlights early; HDR keeps them linear up to half the
// peak, which is where its extra range shows. Scaling by the max channel
// keeps hue.
float3 tonemap(float3 c, float peakRatio) {
    float m = max(c.r, max(c.g, c.b));
    float knee = max(0.35, 0.5 * peakRatio - 0.15);
    if (m <= knee) return c;
    float range = peakRatio - knee;
    float mapped = knee + range * (1.0 - exp(-(m - knee) / range));
    // Far past what the display can show the colour washes out to white, as on film and in the
    // eye: from 4 times its peak, white at 32 times. A sun reads white-hot against an orange
    // haze (only a few times paper white) that would otherwise reach the same near-white.
    float white = saturate((m / peakRatio - 4.0) / 28.0);
    return lerp(c * (mapped / m), float3(mapped, mapped, mapped), white);
}

static const float3x3 REC709_TO_REC2020 = float3x3(
    0.6274040, 0.3292820, 0.0433136,
    0.0690970, 0.9195400, 0.0113612,
    0.0163916, 0.0880132, 0.8955950);

// SMPTE ST 2084 (PQ) inverse EOTF, input in nits.
float3 pqEncode(float3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

float srgbToLinear(float c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

// The classic picture (linear, 0..1 as the game shows it: no exposure, no tonemapping) encoded as the scene is,
// paper white its white, with the UI layer over it.
float3 encodeClassic(float3 c, float4 ui) {
    c = saturate(c);
    if (fc.display.z > 0.5 && fc.display.z < 1.5) {
        float3 uiLinear = float3(srgbToLinear(ui.r), srgbToLinear(ui.g), srgbToLinear(ui.b));
        return pqEncode(mul(REC709_TO_REC2020, c * (1.0 - ui.a) + uiLinear) * fc.display.x);
    }
    float3 srgb = float3(linearToSrgb(c.r), linearToSrgb(c.g), linearToSrgb(c.b));
    return srgb * (1.0 - ui.a) + ui.rgb;
}

// Tonemaps the scene and composites the UI layer (premultiplied sRGB) on top: in
// sRGB for SDR, and in linear light at paper white before PQ encoding for HDR10. Inside the game
// in HDR (display.z 2): sRGB as in SDR (1 = paper white), the highlights above 1 (the same curve,
// extended), for the game's DLL to show as scRGB. The glare (linear, exposed): in HDR added to
// the light; in SDR, where the light round a sun is already near white, screened over the
// tonemapped picture (it only brightens, towards white), so it shows over a bright sky too.
float3 encodeForDisplay(float3 sceneLinear, float4 ui, float3 glare = float3(0.0)) {
    sceneLinear = max(sceneLinear, 0.0);
    glare = max(glare, 0.0);
    if (fc.display.z > 1.5) {
        float3 c = tonemap(sceneLinear + glare, fc.display.y / fc.display.x);
        float3 srgb = float3(linearToSrgb(c.r), linearToSrgb(c.g), linearToSrgb(c.b));
        return srgb * (1.0 - ui.a) + ui.rgb;
    }
    if (fc.display.z > 0.5) {
        sceneLinear += glare;
        float paperWhite = fc.display.x;
        float3 relative = tonemap(sceneLinear, fc.display.y / paperWhite);
        float3 uiLinear = float3(srgbToLinear(ui.r), srgbToLinear(ui.g), srgbToLinear(ui.b));
        relative = relative * (1.0 - ui.a) + uiLinear;
        return pqEncode(mul(REC709_TO_REC2020, relative) * paperWhite);
    }
    float3 c = saturate(tonemap(sceneLinear, 1.0));
    c = 1.0 - (1.0 - c) * exp(-glare); // (the glare screened: 1 - e^-g of what is left to white)
    float3 srgb = float3(linearToSrgb(c.r), linearToSrgb(c.g), linearToSrgb(c.b));
    return srgb * (1.0 - ui.a) + ui.rgb;
}
