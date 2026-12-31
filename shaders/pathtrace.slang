// Path tracer for a textured triangle scene (src/mesh_scene.h): perspective primary rays, inline
// ray queries against one BLAS per group (an opaque geometry and an alpha-tested one), the
// textures sampled here.
//
// Surfaces are Lambert with next-event estimation for the sun(s), the glowing triangles and the
// scene's own sky, plus an optional GGX lobe per texture (metallic, roughness). Height fog and
// heat haze along the camera ray.
//
// Writes demodulated radiance, a G-buffer for the denoiser and the DLSS Ray Reconstruction guides.

#include "common.slang"

// ---------------------------------------------------------------- sampling

void orthonormalBasis(float3 n, out float3 t, out float3 b) {
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (s + n.z);
    float c = n.x * n.y * a;
    t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}

float3 sampleCosineHemisphere(float3 n, float2 u) {
    float r = sqrt(u.x);
    float phi = 2.0 * PI * u.y;
    float3 t, b;
    orthonormalBasis(n, t, b);
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0, 1.0 - u.x)));
}

float3 sampleCone(float3 axis, float cosMax, float2 u) {
    float cosTheta = lerp(1.0, cosMax, u.x);
    float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    float phi = 2.0 * PI * u.y;
    float3 t, b;
    orthonormalBasis(axis, t, b);
    return normalize(t * (cos(phi) * sinTheta) + b * (sin(phi) * sinTheta) + axis * cosTheta);
}

// Heitz 2018, "Sampling the GGX Distribution of Visible Normals". Local frame, z = normal.
float3 sampleGgxVndf(float3 v, float alpha, float2 u) {
    float3 vh = normalize(float3(alpha * v.x, alpha * v.y, v.z));
    float lenSq = vh.x * vh.x + vh.y * vh.y;
    float3 t1 = lenSq > 0.0 ? float3(-vh.y, vh.x, 0.0) / sqrt(lenSq) : float3(1.0, 0.0, 0.0);
    float3 t2 = cross(vh, t1);
    float r = sqrt(u.x);
    float phi = 2.0 * PI * u.y;
    float p1 = r * cos(phi);
    float p2 = r * sin(phi);
    float s = 0.5 * (1.0 + vh.z);
    p2 = (1.0 - s) * sqrt(max(0.0, 1.0 - p1 * p1)) + s * p2;
    float3 nh = p1 * t1 + p2 * t2 + sqrt(max(0.0, 1.0 - p1 * p1 - p2 * p2)) * vh;
    return normalize(float3(alpha * nh.x, alpha * nh.y, max(0.0, nh.z)));
}

float smithG1(float cosTheta, float alpha) {
    float c2 = cosTheta * cosTheta;
    float lambda = (-1.0 + sqrt(1.0 + alpha * alpha * (1.0 - c2) / max(c2, 1e-6))) * 0.5;
    return 1.0 / (1.0 + lambda);
}

float3 fresnelSchlick(float3 f0, float cosTheta) {
    return f0 + (1.0 - f0) * pow(1.0 - saturate(cosTheta), 5.0);
}

// ---------------------------------------------------------------- tracing

struct Hit {
    float t;
    float3 normal;   // geometric normal, facing the ray
    float3 shading;  // the normal its normal map bends (facing the ray's side too)
    float3 albedo;   // from its texture (and vertex colour)
    float3 emission; // its glowing texels
    float metallic, roughness, height; // and its finish (meshFinish)
    uint triangle;   // the mesh scene's triangle that was hit
    uint group;      // and its group (0 = static)
    float3 objectPosition; // the point hit in its group's own space (where it was last frame: meshPlacePrevious)
    float2 bary;           // and on its triangle (the skinned group's: its corners last frame)
    float3 lift;           // from the point hit to where its smooth surface is (world; rays leave from there)
};

// ---------------------------------------------------------------- mesh scene

float4 unpackRgba8(uint c) {
    return float4(float(c & 255u), float((c >> 8) & 255u), float((c >> 16) & 255u), float(c >> 24)) / 255.0;
}

float3 srgbToLinear3(float3 c) {
    return float3(srgbToLinear(c.r), srgbToLinear(c.g), srgbToLinear(c.b));
}

// Texel coordinate wrapped like the game's samplers: repeat, mirrored repeat, or clamped.
int wrapTexel(int i, int n, bool mirror, bool clamp) {
    if (clamp) return min(max(i, 0), n - 1);
    if (!mirror) return ((i % n) + n) % n;
    int period = 2 * n;
    int k = ((i % period) + period) % period;
    return k < n ? k : period - 1 - k;
}

// The mesh textures as GPU images (the renderer's buildMeshImages): each material's texture (sRGB) and its four
// maps, mipmapped, sampled with the filter chosen (bilinear: the full-size one alone, as gMeshTexels gave it).
[[vk::binding(43, 0)]] Texture2D gMeshImages[];
[[vk::binding(44, 0)]] SamplerState gMeshSamplers[9]; // the game's wrap modes: u (repeat, mirrored, clamped) + 3 * v

// The texture footprint of the hit being shaded: its texture coordinates' change across the ray's width, along
// the two axes of its footprint on the surface (SampleGrad; 0: the full-size texture). Set by traceClosest from
// the ray's cone (gConeWidth at its start, growing by gConeSpread per unit along it).
static float2 gUvDx = float2(0.0), gUvDy = float2(0.0);
static float gConeWidth = 0.0, gConeSpread = 0.0;

uint meshSamplerIndex(uint flags) {
    const uint u = (flags & MESH_CLAMP_U) != 0u ? 2u : (flags & MESH_MIRROR_U) != 0u ? 1u : 0u;
    const uint v = (flags & MESH_CLAMP_V) != 0u ? 2u : (flags & MESH_MIRROR_V) != 0u ? 1u : 0u;
    return u + 3u * v;
}

float4 meshImage(uint image, uint flags, float2 uv) {
    return gMeshImages[NonUniformResourceIndex(image)].SampleGrad(gMeshSamplers[NonUniformResourceIndex(meshSamplerIndex(flags))], uv, gUvDx, gUvDy);
}

// A triangle's footprint (its own space): the ray's width w at the hit, across the view and stretched along it
// on a slanted surface (1 / cos), as texture coordinates through the triangle's own mapping.
void meshFootprint(uint triangle, float3 dir, float w) {
    gUvDx = float2(0.0);
    gUvDy = float2(0.0);
    if (w <= 0.0) return;
    const MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
    const MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    const MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    const float3 pa = float3(a.px, a.py, a.pz);
    const float3 e1 = float3(b.px, b.py, b.pz) - pa, e2 = float3(c.px, c.py, c.pz) - pa;
    const float2 d1 = float2(b.u - a.u, b.v - a.v), d2 = float2(c.u - a.u, c.v - a.v);
    const float a11 = dot(e1, e1), a12 = dot(e1, e2), a22 = dot(e2, e2);
    const float det = a11 * a22 - a12 * a12;
    if (det <= 1e-20) return;
    const float3 n = normalize(cross(e1, e2));
    const float3 v = normalize(dir);
    float3 across = cross(n, v);
    const float l = length(across);
    across = l > 1e-4 ? across / l : normalize(e1);
    const float3 along = cross(across, n);
    const float stretch = 1.0 / max(abs(dot(n, v)), 0.02);
    // (a vector in the plane as s e1 + t e2: its texture coordinates' change s d1 + t d2)
    float3 x = across * w, y = along * (w * stretch);
    float b1 = dot(x, e1), b2 = dot(x, e2);
    gUvDx = d1 * ((a22 * b1 - a12 * b2) / det) + d2 * ((a11 * b2 - a12 * b1) / det);
    b1 = dot(y, e1); b2 = dot(y, e2);
    gUvDy = d1 * ((a22 * b1 - a12 * b2) / det) + d2 * ((a11 * b2 - a12 * b1) / det);
}

float4 meshTexel(MeshMaterial m, int2 p) {
    int x = wrapTexel(p.x, int(m.width), (m.flags & MESH_MIRROR_U) != 0, (m.flags & MESH_CLAMP_U) != 0);
    int y = wrapTexel(p.y, int(m.height), (m.flags & MESH_MIRROR_V) != 0, (m.flags & MESH_CLAMP_V) != 0);
    float4 c = unpackRgba8(gMeshTexels[m.texelOffset + uint(y) * m.width + uint(x)]);
    return float4(srgbToLinear3(c.rgb), c.a);
}

// A material's map (0 surface, 1 emissive, 2 normal, 3 the halo's glow: see MeshMaterial) at a
// texel, wrapped like its texture; untextured materials have one texel.
float4 meshMapTexel(MeshMaterial m, uint map, int2 p) {
    if ((m.flags & MESH_TEXTURED) == 0u || m.width == 0u || m.height == 0u) return unpackRgba8(gMeshMaps[m.mapOffset + map]);
    int x = wrapTexel(p.x, int(m.width), (m.flags & MESH_MIRROR_U) != 0, (m.flags & MESH_CLAMP_U) != 0);
    int y = wrapTexel(p.y, int(m.height), (m.flags & MESH_MIRROR_V) != 0, (m.flags & MESH_CLAMP_V) != 0);
    return unpackRgba8(gMeshMaps[m.mapOffset + map * m.width * m.height + uint(y) * m.width + uint(x)]);
}

// Bilinear (its image's, with the filter chosen; else by hand from gMeshMaps).
float4 sampleMeshMap(MeshMaterial m, uint map, float2 uv) {
    if (m.mapImage != ~0u && (m.flags & MESH_TEXTURED) != 0u) return meshImage(m.mapImage + map, m.flags, uv);
    float2 t = uv * float2(float(m.width), float(m.height)) - 0.5;
    float2 base = floor(t);
    float2 f = t - base;
    int2 i = int2(base);
    return lerp(lerp(meshMapTexel(m, map, i), meshMapTexel(m, map, i + int2(1, 0)), f.x),
                lerp(meshMapTexel(m, map, i + int2(0, 1)), meshMapTexel(m, map, i + int2(1, 1)), f.x), f.y);
}

// Bilinear, in linear colour (its sRGB image's, with the filter chosen; else by hand from gMeshTexels).
float4 sampleMeshTexture(MeshMaterial m, float2 uv) {
    if (m.albedoImage != ~0u) return meshImage(m.albedoImage, m.flags, uv);
    float2 t = uv * float2(float(m.width), float(m.height)) - 0.5;
    float2 base = floor(t);
    float2 f = t - base;
    int2 i = int2(base);
    float4 a = meshTexel(m, i), b = meshTexel(m, i + int2(1, 0));
    float4 c = meshTexel(m, i + int2(0, 1)), d = meshTexel(m, i + int2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Index of a mesh triangle from a hit in a group's geometry 0 (opaque) or 1 (cutout,
// translucent).
uint meshTriangle(uint group, uint geometry, uint primitive) {
    uint4 g = gMeshGroups[group];
    return g.x + primitive + (geometry == 1 ? g.y : 0u);
}

// A mesh triangle's texture coordinates at barycentrics (b1, b2), scrolled.
float2 meshUv(uint triangle, float2 bary, MeshMaterial m) {
    MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
    MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    return float2(a.u, a.v) * w.x + float2(b.u, b.v) * w.y + float2(c.u, c.v) * w.z + float2(m.uOffset, m.vOffset);
}

// A mesh triangle's finish at barycentrics (b1, b2) (its texture coordinates moved by shift: the
// parallax): metallic, roughness and height from its surface map, scaled by the look.
void meshFinish(uint triangle, float2 bary, float2 shift, out float metallic, out float roughness, out float height) {
    MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
    float4 s = sampleMeshMap(m, 0u, meshUv(triangle, bary, m) + shift);
    height = s.r;
    roughness = saturate(s.g * fc.materialLook.x);
    metallic = saturate(s.b * fc.materialLook.y);
}

// The hue of a triangle's vertex colours at a point (as bright as white; black ones: white).
float3 meshPaintedHue(MeshVertex a, MeshVertex b, MeshVertex c, float3 w) {
    const float3 baked = srgbToLinear3((unpackRgba8(a.color) * w.x + unpackRgba8(b.color) * w.y + unpackRgba8(c.color) * w.z).rgb);
    const float most = max(baked.r, max(baked.g, baked.b));
    return lerp(float3(1.0), baked / max(most, 1e-4), smoothstep(0.0, 0.02, most));
}

// The surface of a mesh triangle at barycentrics (b1, b2): albedo, alpha, emitted radiance
// and the geometric normal (world space: the instance is not transformed). shift moves its
// texture coordinates (the parallax).
void meshSurface(uint triangle, float2 bary, out float3 albedo, out float alpha, out float3 emission,
                 out float3 normal, float2 shift = float2(0.0)) {
    MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
    MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
    float4 texel = float4(1.0);
    float2 uv = float2(a.u, a.v) * w.x + float2(b.u, b.v) * w.y + float2(c.u, c.v) * w.z + float2(m.uOffset, m.vOffset) + shift;
    if ((m.flags & MESH_TEXTURED) != 0) texel = sampleMeshTexture(m, uv);
    // The run-time colour (the game's animation: a blue explosion): the texture and its glow
    // both, the glowing texels chosen by the texture's own colour.
    const float4 own = texel;
    float3 tintRgb = float3(1.0);
    if (m.tint != 0u) {
        float4 t = unpackRgba8(m.tint);
        tintRgb = srgbToLinear3(t.rgb);
        texel = float4(texel.rgb * tintRgb, texel.a * t.a);
    }
    alpha = texel.a;
    // Glowing textures: their emissive map (its colour where its mask is); the rest of the
    // texture lit by that glow round it (the halo).
    emission = float3(0.0);
    if (m.emission > 0.0) {
        float4 e = sampleMeshMap(m, 1u, uv);
        const float strength = m.emission * fc.materialLook.z;
        emission = srgbToLinear3(e.rgb) * e.a * tintRgb * strength;
        if ((m.flags & (MESH_GLOW_PAINTED | MESH_LIT)) == MESH_GLOW_PAINTED) emission *= meshPaintedHue(a, b, c, w);
        if ((m.flags & MESH_TEXTURED) == 0) {
            // Untextured (the light streaks): their vertex colour.
            emission *= srgbToLinear3((unpackRgba8(a.color) * w.x + unpackRgba8(b.color) * w.y + unpackRgba8(c.color) * w.z).rgb);
        }
        if (m.halo > 0.0 && (m.flags & MESH_TEXTURED) != 0) {
            emission += own.rgb * tintRgb * sampleMeshMap(m, 3u, uv).rgb * strength * m.halo * (1.0 - e.a);
        }
    }
    if ((m.flags & MESH_LIT) != 0) {
        albedo = texel.rgb; // its vertex colours are normals
    } else {
        float3 baked = srgbToLinear3((unpackRgba8(a.color) * w.x + unpackRgba8(b.color) * w.y +
                                      unpackRgba8(c.color) * w.z).rgb);
        // Untextured faces only have their vertex colour; textured ones are tinted by
        // it as much as the setting says (it also carries the game's baked lighting).
        albedo = (m.flags & MESH_TEXTURED) != 0 ? texel.rgb * lerp(float3(1.0), baked, fc.meshLook.x) : baked;
        if (fc.fogGlow.w > 0.0 && (m.flags & MESH_TEXTURED) != 0) {
            // Their hue alone: the colours the track is painted in, not its baked shadows.
            albedo *= lerp(float3(1.0), meshPaintedHue(a, b, c, w), fc.fogGlow.w);
        }
    }
    albedo = min(albedo * fc.meshLook.y, float3(0.95));
    float3 pa = float3(a.px, a.py, a.pz);
    normal = normalize(cross(float3(b.px, b.py, b.pz) - pa, float3(c.px, c.py, c.pz) - pa));
}

// A textured triangle with relief (MESH_RELIEF), seen along dir (its own space, the instance's
// rotation undone): the shift of its texture coordinates its height makes (parallax: the first
// point under the height the view ray reaches, marched to and refined, the view's slope limited
// at grazing angles), and its normal bent by its normal map there (its own space, the geometric
// one when it has no relief).
static bool gCameraVertex = false; // tracing from the camera (the relief's parallax there only, at quality 2)
// A triangle's smooth normal at bary (its own space, on geometric's side): its vertices' (MeshVertex::smooth)
// interpolated, each but where it is far from the triangle's own (a guard: the averaged ones are made
// within a 45 degree smoothing angle of their triangle), blending to that.
// A vertex's smooth normal as its triangle uses it (see meshSmooth).
float3 meshVertexSmooth(uint s, float3 geometric) {
    const uint kind = s >> 24;
    if (kind == 0u) return geometric; // (none)
    float3 vn = normalize(float3(float(int(s << 24) >> 24), float(int(s << 16) >> 24), float(int(s << 8) >> 24)) / 127.0);
    float c = dot(vn, geometric);
    if (c < 0.0) { vn = -vn; c = -c; } // (a normal the other way round: the triangle's side)
    const float keep = kind == 1u ? smoothstep(0.25, 0.45, c) : smoothstep(0.55, 0.65, c); // (the averaged: within 45 degrees already)
    return normalize(lerp(geometric, vn, keep));
}

float3 meshSmooth(uint triangle, float2 bary, float3 geometric) {
    const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    float3 n = float3(0.0);
    for (uint k = 0u; k < 3u; ++k) n += meshVertexSmooth(gMeshVertices[gMeshIndices[triangle * 3u + k]].smooth, geometric) * w[k];
    return normalize(n);
}

// Where the smooth surface is at the point p of a triangle (its own space): p on each vertex's
// tangent plane (its smooth normal's), interpolated; returned as the move from p (Hanika, "Hacking
// the shadow terminator"). Rays leaving from there do not see the flat triangles' steps: no
// stepped shadow edges where the smooth shading turns away from the light.
float3 meshLift(uint triangle, float2 bary, float3 geometric, float3 p) {
    const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    float3 q = float3(0.0);
    for (uint k = 0u; k < 3u; ++k) {
        const MeshVertex v = gMeshVertices[gMeshIndices[triangle * 3u + k]];
        const float3 vp = float3(v.px, v.py, v.pz), vn = meshVertexSmooth(v.smooth, geometric);
        q += (p - vn * dot(p - vp, vn)) * w[k];
    }
    return q - p;
}

float2 meshRelief(uint triangle, float2 bary, float3 dir, float3 geometric, float3 smooth, out float3 shading) {
    shading = smooth;
    MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
    if ((m.flags & MESH_RELIEF) == 0u || (m.flags & MESH_TEXTURED) == 0u || fc.quality.x == 0u) return float2(0.0);
    // (the scalability's: parallax everywhere, only from the camera, or none: the normal map alone)
    const bool parallax = fc.quality.x >= 3u || (fc.quality.x == 2u && gCameraVertex);
    MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
    MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    const float3 pa = float3(a.px, a.py, a.pz);
    const float3 e1 = float3(b.px, b.py, b.pz) - pa, e2 = float3(c.px, c.py, c.pz) - pa;
    const float2 d1 = float2(b.u - a.u, b.v - a.v), d2 = float2(c.u - a.u, c.v - a.v);
    const float det = d1.x * d2.y - d1.y * d2.x;
    if (abs(det) < 1e-12) return float2(0.0);
    // How the surface moves along u and v (scene units per unit of texture coordinate).
    const float3 dpdu = (e1 * d2.y - e2 * d1.y) / det, dpdv = (e2 * d1.x - e1 * d2.x) / det;
    const float lu = length(dpdu), lv = length(dpdv);
    if (lu < 1e-12 || lv < 1e-12) return float2(0.0);
    // (the normal map round the smooth normal: our maps bend the game's smooth shading)
    const float3 t = normalize(dpdu - smooth * dot(smooth, dpdu));
    const float3 bt = normalize(dpdv - smooth * dot(smooth, dpdv));
    float2 shift = float2(0.0);
    const float2 uv = meshUv(triangle, bary, m);
    if (m.heightScale > 0.0 && parallax) {
        // The point seen is the first one under the surface (at depth (0.5 - height) * scale, the
        // triangle at mid height) the view ray reaches: marched to from above the highest relief in
        // even steps (more at grazing angles), then refined between the last two. (Fixed-point
        // steps instead jump between solutions where the shift spans many texels: flat islands
        // with hard edges.)
        const float3 v = -dir;
        const float side = dot(v, geometric) >= 0.0 ? 1.0 : -1.0; // (seen from its back: below is the other way)
        const float vz = max(abs(dot(v, geometric)), 0.25);
        const float2 slope = float2(dot(v, t), dot(v, bt)) / vz / float2(lu, lv) * m.heightScale * side;
        // The ray at depth s (-0.5 above the highest relief .. 0.5 at its lowest) is at uv - slope * s;
        // under the surface there when s >= 0.5 - height.
        // (the most at grazing angles, three eighths of it seen straight on; at least 2)
        const float most = float(max(fc.quality.y, 2u));
        const int steps = int(lerp(most, max(most * 0.375, 2.0), vz));
        const float ds = 1.0 / float(steps);
        float before = -0.5, gapBefore = -0.5 - (0.5 - sampleMeshMap(m, 0u, uv + slope * 0.5).r);
        float s = before, gap = gapBefore;
        for (int i = 0; i < steps && gap < 0.0; ++i) {
            before = s;
            gapBefore = gap;
            s += ds;
            gap = s - (0.5 - sampleMeshMap(m, 0u, uv - slope * s).r);
        }
        // (between the last step above and the first under: where the straight gap crosses 0)
        if (gap >= 0.0 && gap - gapBefore > 1e-6) s = before + (s - before) * (-gapBefore / (gap - gapBefore));
        shift = -slope * s;
    }
    const float3 n = sampleMeshMap(m, 2u, uv + shift).xyz * 2.0 - 1.0;
    shading = normalize(t * n.x + bt * n.y + smooth * max(n.z, 1e-3));
    return shift;
}

// Random numbers for the translucent surfaces' coverage, seeded per pixel in main (the
// ray queries' candidate tests have no rng of their own).
static uint gCoverageSeed = 0;
// Set while tracing camera rays and shadow rays: MESH_CAMERA_HIDDEN triangles (lights drawn
// some other way, like the light streaks' flare sprites) let them through.
static bool gHideFromCamera = false;
// Set while tracing a shadow ray towards a glowing triangle: the glowing see-through layers (the
// engines' fire) let it through (light does not shadow light, and their alpha tests are skipped).
static bool gLightRay = false;
// Camera rays: the glowing translucent surfaces (the engines' fire) are blended as the game blends
// them (their glow times alpha over what is behind, dimmed by 1 - alpha), not stochastic: the
// layers met (the nearest MAX_GLOW_LAYERS, by triangle), then composed in front of the closest hit (traceClosest).
static const uint MAX_GLOW_LAYERS = 12; // (a crash's fireball: many see-through shells, one in the other)
static bool gGlowLayers = false;
static uint gLayerCount = 0;
static float gLayerT[MAX_GLOW_LAYERS];
static float gLayerAlpha[MAX_GLOW_LAYERS];
static float3 gLayerGlow[MAX_GLOW_LAYERS];
static uint gLayerTriangle[MAX_GLOW_LAYERS];
static uint gLayerGroup[MAX_GLOW_LAYERS];
static float2 gLayerBary[MAX_GLOW_LAYERS];
// From the camera: the glowing layer that covers most of the pixel (the engines' fire), when it
// covers a good part of it: the pixel moves as it does (the motion vectors, its motion blur).
static bool gCameraLayer = false;
static Hit gCameraLayerHit;
static float3 gCameraLayerPosition = float3(0.0);
static bool gCameraLayerPod = false;
static float3 gGlowRadiance = float3(0.0);     // the layers' light, in front of the hit
static float3 gGlowTransmittance = float3(1.0); // what of the hit (or sky) shows through them

// Alpha test of a cutout or translucent candidate (an any-hit, inline). Cutouts are solid
// where alpha >= 0.5; translucent surfaces stop a ray with probability alpha (stochastic
// transparency: light cones, water sheets, spray), so they also cast partial shadows.
bool meshCandidateSolid(uint group, uint geometry, uint primitive, float2 bary, float t = 0.0) {
    float3 albedo, emission, normal;
    float alpha;
    uint triangle = meshTriangle(group, geometry, primitive);
    uint flags = gMeshMaterials[gMeshTriangleMaterials[triangle]].flags;
    if ((flags & MESH_CAMERA_HIDDEN) != 0) return !gHideFromCamera;
    if (gLightRay && (flags & MESH_TRANSLUCENT) != 0 && gMeshMaterials[gMeshTriangleMaterials[triangle]].emission > 0.0) return false;
    if ((flags & MESH_TRANSLUCENT) == 0) {
        // A cutout: its texture's alpha alone (and its tint's), the full-size texture.
        const MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
        float coverage = 1.0;
        if ((m.flags & MESH_TEXTURED) != 0u) {
            const float2 uv = meshUv(triangle, bary, m);
            coverage = m.albedoImage != ~0u
                           ? gMeshImages[NonUniformResourceIndex(m.albedoImage)].SampleLevel(gMeshSamplers[NonUniformResourceIndex(meshSamplerIndex(m.flags))], uv, 0.0).a
                           : sampleMeshTexture(m, uv).a;
        }
        if (m.tint != 0u) coverage *= unpackRgba8(m.tint).a;
        return coverage >= 0.5;
    }
    gUvDx = float2(0.0);
    gUvDy = float2(0.0);
    meshSurface(triangle, bary, albedo, alpha, emission, normal);
    if (gGlowLayers && any(emission > 0.0)) {
        bool seen = false;
        for (uint i = 0; i < gLayerCount; ++i) seen = seen || gLayerTriangle[i] == triangle;
        if (!seen) {
            // No room: in the place of the farthest, if nearer (whichever order the triangles come in: any other rule
            // drops one here and another there, holes that flicker).
            uint at = gLayerCount;
            if (gLayerCount == MAX_GLOW_LAYERS) {
                at = 0;
                for (uint i = 1; i < MAX_GLOW_LAYERS; ++i)
                    if (gLayerT[i] > gLayerT[at]) at = i;
                if (t >= gLayerT[at]) return false;
            } else {
                ++gLayerCount;
            }
            gLayerT[at] = t;
            gLayerAlpha[at] = saturate(alpha);
            gLayerGlow[at] = emission;
            gLayerTriangle[at] = triangle;
            gLayerGroup[at] = group;
            gLayerBary[at] = bary;
        }
        return false;
    }
    gCoverageSeed = pcgHash(gCoverageSeed ^ (triangle * 9781u));
    return float(gCoverageSeed) * (1.0 / 4294967296.0) < alpha;
}

// A point of the scene in a group's own space, where the group is this frame (its transform a
// rotation and a move: the rotation's transpose undoes it; group 0 does not move).
float3 meshUnplace(uint group, float3 p) {
    if (group == 0) return p;
    const float4 r0 = gMeshGroupTransforms[group * 3u], r1 = gMeshGroupTransforms[group * 3u + 1u], r2 = gMeshGroupTransforms[group * 3u + 2u];
    const float3 d = p - float3(r0.w, r1.w, r2.w);
    return r0.xyz * d.x + r1.xyz * d.y + r2.xyz * d.z; // (the rows' transpose times d)
}

// Closest hit. Opaque triangles are resolved by the RT hardware; the alpha-tested ones come back
// to the shader as candidates.
bool traceClosest(float3 origin, float3 dir, out Hit hit) {
    hit.t = 1e30;
    hit.normal = float3(0.0, 1.0, 0.0);
    hit.shading = hit.normal;
    hit.albedo = float3(0.0);
    hit.metallic = 0.0;
    hit.roughness = 1.0;
    hit.height = 0.5;
    hit.emission = float3(0.0);
    hit.triangle = 0;
    hit.group = 0;
    hit.lift = float3(0.0);
    hit.objectPosition = float3(0.0);
    hit.bary = float2(0.0);

    RayDesc ray;
    ray.Origin = origin;
    ray.TMin = 0.0;
    ray.Direction = dir;
    ray.TMax = 1e30;

    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(gScene, RAY_FLAG_NONE, MASK_OPAQUE, ray);
    gLayerCount = 0;
    while (query.Proceed()) {
        // Only the alpha-tested triangles come back here.
        if (meshCandidateSolid(query.CandidateInstanceID(), query.CandidateGeometryIndex(),
                               query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(),
                               query.CandidateTriangleRayT())) {
            query.CommitNonOpaqueTriangleHit();
        }
    }

    uint status = query.CommittedStatus();
    // The glowing layers in front of what was hit, nearest first.
    gGlowRadiance = float3(0.0);
    gGlowTransmittance = float3(1.0);
    if (gLayerCount > 0) {
        const float closest = status == COMMITTED_NOTHING ? 1e30 : query.CommittedRayT();
        for (uint i = 1; i < gLayerCount; ++i)
            for (uint j = i; j > 0 && gLayerT[j - 1] > gLayerT[j]; --j) {
                float t = gLayerT[j]; gLayerT[j] = gLayerT[j - 1]; gLayerT[j - 1] = t;
                float a = gLayerAlpha[j]; gLayerAlpha[j] = gLayerAlpha[j - 1]; gLayerAlpha[j - 1] = a;
                float3 g = gLayerGlow[j]; gLayerGlow[j] = gLayerGlow[j - 1]; gLayerGlow[j - 1] = g;
                uint k = gLayerTriangle[j]; gLayerTriangle[j] = gLayerTriangle[j - 1]; gLayerTriangle[j - 1] = k;
                k = gLayerGroup[j]; gLayerGroup[j] = gLayerGroup[j - 1]; gLayerGroup[j - 1] = k;
                float2 b = gLayerBary[j]; gLayerBary[j] = gLayerBary[j - 1]; gLayerBary[j - 1] = b;
            }
        float most = 0.0;
        uint mostAt = 0;
        for (uint i = 0; i < gLayerCount; ++i) {
            if (gLayerT[i] >= closest) break;
            const float covers = gLayerAlpha[i] * dot(gGlowTransmittance, float3(1.0 / 3.0));
            if (covers > most) { most = covers; mostAt = i; }
            gGlowRadiance += gGlowTransmittance * gLayerGlow[i] * gLayerAlpha[i];
            gGlowTransmittance *= 1.0 - gLayerAlpha[i];
        }
        if (gGlowLayers && most > 0.25) {
            // (the camera's ray: the pixel moves with that layer; its point in its group's own space)
            gCameraLayer = true;
            gCameraLayerPosition = origin + dir * gLayerT[mostAt];
            gCameraLayerHit.group = gLayerGroup[mostAt];
            gCameraLayerHit.triangle = gLayerTriangle[mostAt];
            gCameraLayerHit.bary = gLayerBary[mostAt];
            gCameraLayerHit.objectPosition = meshUnplace(gLayerGroup[mostAt], gCameraLayerPosition);
            gCameraLayerPod = (gMeshMaterials[gMeshTriangleMaterials[gLayerTriangle[mostAt]]].flags & MESH_POD) != 0u;
        }
    }
    if (status != COMMITTED_TRIANGLE_HIT) return false;
    float alpha;
    float3 normal;
    hit.group = query.CommittedInstanceID();
    hit.triangle = meshTriangle(hit.group, query.CommittedGeometryIndex(), query.CommittedPrimitiveIndex());
    const float2 bary = query.CommittedTriangleBarycentrics();
    // Animated groups are posed by their instance (rotation only: no scaling).
    const float3x3 toWorld = (float3x3)query.CommittedObjectToWorld3x4();
    float3 shading;
    float3 geometric;
    {
        const MeshVertex a = gMeshVertices[gMeshIndices[hit.triangle * 3u]];
        const MeshVertex b = gMeshVertices[gMeshIndices[hit.triangle * 3u + 1u]];
        const MeshVertex c = gMeshVertices[gMeshIndices[hit.triangle * 3u + 2u]];
        const float3 pa = float3(a.px, a.py, a.pz);
        geometric = normalize(cross(float3(b.px, b.py, b.pz) - pa, float3(c.px, c.py, c.pz) - pa));
    }
    // Its texture footprint (the ray's cone at the hit), then its relief: the parallax shift and the bent normal,
    // in its own space.
    meshFootprint(hit.triangle, mul(dir, toWorld), gConeWidth + query.CommittedRayT() * gConeSpread);
    const float3 smooth = meshSmooth(hit.triangle, bary, geometric);
    const float2 shift = meshRelief(hit.triangle, bary, mul(dir, toWorld), geometric, smooth, shading);
    meshSurface(hit.triangle, bary, hit.albedo, alpha, hit.emission, normal, shift);
    meshFinish(hit.triangle, bary, shift, hit.metallic, hit.roughness, hit.height);
    normal = normalize(mul(toWorld, normal));
    shading = normalize(mul(toWorld, shading));
    hit.t = query.CommittedRayT();
    hit.objectPosition = query.CommittedObjectRayOrigin() + query.CommittedObjectRayDirection() * hit.t;
    hit.bary = bary;
    const bool back = dot(normal, dir) > 0.0;
    hit.normal = back ? -normal : normal; // two-sided: face the ray
    hit.shading = back ? -shading : shading;
    // A bent normal facing away from the ray (or nearly: seen edge on) would see nothing: bent back
    // towards it just enough to face it, smoothly (a switch to the geometric normal instead drew
    // flat islands with hard, dark edges where a normal map is seen at a grazing angle).
    const float3 toEye = -dir;
    const float least = 0.5 * dot(hit.normal, toEye); // (half the geometric normal's own facing)
    const float facing = dot(hit.shading, toEye);
    if (facing < least) hit.shading = normalize(hit.shading + toEye * (least - facing));
    // (where its smooth surface is: only off its side the ray came from)
    const float3 lift = mul(toWorld, meshLift(hit.triangle, bary, geometric, hit.objectPosition));
    hit.lift = dot(lift, hit.normal) > 0.0 ? lift : float3(0.0);
    return true;
}

// Where a ray leaving a surface towards d starts: from where its smooth surface is (hit.lift) only as
// the flat face turns away from d (the shadow terminator, where the flat triangles' steps would shadow
// the smooth shading); facing d, from the face itself (the lift, large on coarse triangles and
// different on each, moved the shadows cast on them: split at the triangles' edges).
float3 rayFrom(float3 offsetOrigin, Hit hit, float3 d) {
    const float k = saturate(1.0 - dot(hit.normal, d) / 0.25);
    return offsetOrigin + hit.lift * (k * k);
}

// Shadow rays: any hit ends them (the alpha-tested triangles are tested as for camera rays).
bool traceOccluded(float3 origin, float3 dir, float maxT) {
    RayDesc ray;
    ray.Origin = origin;
    ray.TMin = 0.0;
    ray.Direction = dir;
    ray.TMax = maxT;

    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(gScene, RAY_FLAG_NONE, MASK_OPAQUE, ray);
    gHideFromCamera = true;
    const float2 keptDx = gUvDx, keptDy = gUvDy; // (the hit being shaded keeps its footprint)
    while (query.Proceed()) {
        if (meshCandidateSolid(query.CandidateInstanceID(), query.CandidateGeometryIndex(),
                               query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics())) {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    gHideFromCamera = false;
    gUvDx = keptDx;
    gUvDy = keptDy;
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// ---------------------------------------------------------------- lighting

// Sun or moon irradiance at the ground, after the atmosphere (sky.slang).
float3 lightIrradiance();

// ------------------------------------------------ the mesh scene's own sky
// A lat-long radiance map baked from the sky dome the game draws round the camera, with the
// tables to importance-sample it (layout: MeshScene::skyTable): u = (atan2(z, x) + pi) / 2pi,
// v = acos(y) / pi. It is the background and, sampled at every diffuse vertex (MIS with the
// cosine bounce), the light. Its brightness follows the physical sun's: a white sky would light
// a flat ground as much as the sun overhead would, so the exposure suits it and it still darkens
// at night.

bool hasGameSky() {
    return fc.mesh.z != 0 && fc.meshLook.z >= 0.0; // (0: there, but black)
}

static const uint SKY_TEXELS = 4; // after the header

float2 gameSkyUv(float3 d) {
    return float2((atan2(d.z, d.x) + PI) / (2.0 * PI), acos(clamp(d.y, -1.0, 1.0)) / PI);
}

float3 gameSkyDirection(float2 uv) {
    float phi = uv.x * 2.0 * PI - PI, theta = uv.y * PI;
    return float3(sin(theta) * cos(phi), cos(theta), sin(theta) * sin(phi));
}

float3 gameSkyTexel(int x, int y) {
    uint w = fc.mesh.z, h = fc.mesh.w;
    uint i = SKY_TEXELS + (uint(clamp(y, 0, int(h) - 1)) * w + uint(((x % int(w)) + int(w)) % int(w))) * 4u;
    return float3(gMeshSky[i], gMeshSky[i + 1], gMeshSky[i + 2]);
}

float gameSkyScale() {
    return luminance(gSkyLight[int2(0, 0)].rgb) / PI * fc.meshLook.z;
}

// Bilinear, wrapping round in u.
float3 gameSkyRadiance(float3 dir) {
    float2 t = gameSkyUv(dir) * float2(float(fc.mesh.z), float(fc.mesh.w)) - 0.5;
    float2 base = floor(t);
    float2 f = t - base;
    int2 i = int2(base);
    float3 c = lerp(lerp(gameSkyTexel(i.x, i.y), gameSkyTexel(i.x + 1, i.y), f.x),
                    lerp(gameSkyTexel(i.x, i.y + 1), gameSkyTexel(i.x + 1, i.y + 1), f.x), f.y);
    return c * gameSkyScale();
}

// The game's sky dome itself (its triangles after the tables, 20 floats each) seen from its centre
// along dir: its textures at full resolution, as the game draws it (the table, a few texels a
// degree, is for the light). The game paints its sky without a depth test, piece after piece in
// its drawing order (the dome, then an asteroid belt over it, wherever each is): each triangle here
// in that order over what is before, by its alpha. False where no part of it is (under its rim).
bool gameSkyDome(float3 dir, out float3 radiance) {
    radiance = float3(0.0);
    const uint count = uint(gMeshSky[3]);
    if (count == 0u) return false;
    const uint base = SKY_TEXELS + fc.mesh.z * fc.mesh.w * 5u + fc.mesh.w;
    bool hit = false;
    for (uint t = 0; t < count; ++t) {
        const uint o = base + t * 20u;
        const float3 a = float3(gMeshSky[o], gMeshSky[o + 1], gMeshSky[o + 2]);
        const float3 b = float3(gMeshSky[o + 6], gMeshSky[o + 7], gMeshSky[o + 8]);
        const float3 c = float3(gMeshSky[o + 12], gMeshSky[o + 13], gMeshSky[o + 14]);
        // A piece the game moves (a belt turning): the ray taken back to where the piece is at rest.
        float3 from = float3(0.0), d = dir;
        const uint piece = uint(gMeshSky[o + 19]);
        if (piece > 0u && piece <= SKY_PIECES) {
            const float4 r0 = fc.skyPieces[(piece - 1u) * 3u], r1 = fc.skyPieces[(piece - 1u) * 3u + 1u],
                         r2 = fc.skyPieces[(piece - 1u) * 3u + 2u];
            from = float3(r0.w, r1.w, r2.w);
            d = float3(dot(r0.xyz, dir), dot(r1.xyz, dir), dot(r2.xyz, dir));
        }
        const float3 e1 = b - a, e2 = c - a, s = from - a;
        const float3 p = cross(d, e2);
        const float det = dot(e1, p);
        if (abs(det) < 1e-12) continue;
        const float u = dot(s, p) / det;
        if (u < 0.0 || u > 1.0) continue;
        const float3 q = cross(s, e1);
        const float v = dot(d, q) / det;
        if (v < 0.0 || u + v > 1.0) continue;
        const float dist = dot(e2, q) / det;
        if (dist <= 0.0) continue;
        const MeshMaterial m = gMeshMaterials[asuint(gMeshSky[o + 18])];
        const float w = 1.0 - u - v;
        float4 tex = float4(1.0);
        if ((m.flags & MESH_TEXTURED) != 0) {
            const float2 uv = float2(gMeshSky[o + 3], gMeshSky[o + 4]) * w + float2(gMeshSky[o + 9], gMeshSky[o + 10]) * u +
                              float2(gMeshSky[o + 15], gMeshSky[o + 16]) * v + float2(m.uOffset, m.vOffset);
            tex = sampleMeshTexture(m, uv);
        }
        const bool seeThrough = (m.flags & (MESH_CUTOUT | MESH_TRANSLUCENT)) != 0;
        const float alpha = seeThrough ? tex.a : 1.0;
        if (alpha <= 0.0) continue;
        const float3 colour = (unpackRgba8(asuint(gMeshSky[o + 5])) * w + unpackRgba8(asuint(gMeshSky[o + 11])) * u +
                               unpackRgba8(asuint(gMeshSky[o + 17])) * v).rgb;
        radiance = lerp(radiance, tex.rgb * srgbToLinear3(colour), alpha);
        hit = true;
    }
    radiance *= gameSkyScale();
    return hit;
}

// Solid-angle density of sampleGameSky for a direction.
float gameSkyPdf(float3 dir) {
    uint w = fc.mesh.z, h = fc.mesh.w;
    float2 uv = gameSkyUv(dir);
    uint x = min(uint(uv.x * float(w)), w - 1), y = min(uint(uv.y * float(h)), h - 1);
    float sinTheta = sin((float(y) + 0.5) / float(h) * PI);
    if (sinTheta <= 0.0) return 0.0;
    float weight = gMeshSky[SKY_TEXELS + (y * w + x) * 4u + 3u];
    return weight / gMeshSky[2] * float(w * h) / (2.0 * PI * PI * sinTheta);
}

// First index in [0, count) whose cumulative value exceeds u.
uint searchCdf(uint offset, uint count, float u) {
    uint lo = 0, hi = count - 1;
    while (lo < hi) {
        uint mid = (lo + hi) / 2;
        if (gMeshSky[offset + mid] > u) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

// A direction distributed like the sky's brightness (times sin(theta)), and its density.
float3 sampleGameSky(float2 u, out float pdf) {
    uint w = fc.mesh.z, h = fc.mesh.w;
    uint columns = SKY_TEXELS + w * h * 4u, rows = columns + w * h;
    uint y = searchCdf(rows, h, u.x);
    float rowLow = y > 0 ? gMeshSky[rows + y - 1] : 0.0, rowHigh = gMeshSky[rows + y];
    uint x = searchCdf(columns + y * w, w, u.y);
    float colLow = x > 0 ? gMeshSky[columns + y * w + x - 1] : 0.0, colHigh = gMeshSky[columns + y * w + x];
    // Where in the texel, from where u fell inside its interval.
    float2 within = float2(saturate((u.y - colLow) / max(colHigh - colLow, 1e-7)),
                           saturate((u.x - rowLow) / max(rowHigh - rowLow, 1e-7)));
    float3 dir = gameSkyDirection((float2(float(x), float(y)) + within) / float2(float(w), float(h)));
    pdf = gameSkyPdf(dir);
    return dir;
}

float3 lightIrradiance() {
    // Under the mesh scene's own sky the physical sun is only what the setting keeps of it.
    return gSkyLight[int2(0, 0)].rgb * (hasGameSky() ? fc.meshLook.w : 1.0);
}

// ------------------------------------------------ clouds (one drifting layer)

static const float CLOUD_HEIGHT = 300.0; // scene units above the origin

float valueNoise2(float2 p) {
    float2 i = floor(p);
    float2 f = p - i;
    f = f * f * (3.0 - 2.0 * f);
    uint2 c = uint2(int2(i) + 32768);
    float a = float(pcgHash(c.x * 1973u + c.y * 9277u) & 0xFFFFu) / 65535.0;
    float b = float(pcgHash((c.x + 1u) * 1973u + c.y * 9277u) & 0xFFFFu) / 65535.0;
    float d = float(pcgHash(c.x * 1973u + (c.y + 1u) * 9277u) & 0xFFFFu) / 65535.0;
    float e = float(pcgHash((c.x + 1u) * 1973u + (c.y + 1u) * 9277u) & 0xFFFFu) / 65535.0;
    return lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y);
}

// Cloud density (0..1) at a point of the cloud layer, in world xz.
float cloudDensity(float2 xz) {
    // Drift is accumulated on the CPU so changing the wind never makes clouds jump.
    float2 p = (xz - fc.clouds.yz) * fc.clouds.x;
    float n = 0.0, amplitude = 0.5;
    for (int octave = 0; octave < 5; ++octave) {
        n += amplitude * valueNoise2(p);
        p = p * 2.03 + float2(17.1, 9.7);
        amplitude *= 0.5;
    }
    float coverage = fc.skyParams.w;
    return smoothstep(1.0 - coverage - 0.12, 1.0 - coverage + 0.18, n);
}

// Fraction of the sun/moon light that gets through the cloud layer above a point. The clouds belong
// to the physical sky: under the scene's own sky there are none.
float cloudShadow(float3 position, float3 lightDir) {
    if (hasGameSky() || lightDir.y < 0.02) return 1.0;
    float t = (CLOUD_HEIGHT - position.y) / lightDir.y;
    if (t <= 0.0) return 1.0;
    return 1.0 - fc.clouds.w * cloudDensity(position.xz + lightDir.xz * t);
}

// Sky as seen along dir from origin: the mesh scene's own sky when it has one, else the
// atmosphere LUT, stars at night, clouds.
float3 skyRadiance(float3 origin, float3 dir) {
    if (hasGameSky()) return gameSkyRadiance(dir);
    float3 radiance = gSkyViewSampled.SampleLevel(skyUv(dir), 0.0).rgb;
    if (dir.y <= 0.0) return radiance;

    // Stars, fading in once the sun is well below the horizon.
    float night = saturate(-fc.sky.y * 6.0);
    if (night > 0.0) {
        float3 cell = floor(dir * 220.0);
        uint h = pcgHash(uint(int(cell.x) + 4096) * 73856093u ^ uint(int(cell.y) + 4096) * 19349663u ^
                         uint(int(cell.z) + 4096) * 83492791u);
        if ((h & 0xFFFFu) < 40u) radiance += night * 0.4 * float(h >> 24u) / 255.0;
    }

    float t = (CLOUD_HEIGHT - origin.y) / dir.y;
    if (t <= 0.0) return radiance;
    float2 xz = origin.xz + dir.xz * t;
    float density = cloudDensity(xz) * exp(-t * 0.00025); // thin out towards the horizon
    if (density <= 0.0) return radiance;
    // Lit side vs. self-shadowed side: compare with the density towards the light.
    float3 lightDir = fc.sunDir.xyz;
    float towardLight = cloudDensity(xz + lightDir.xz * (0.25 / fc.clouds.x)); // a quarter cloud towards the light
    float lit = exp(-towardLight * 2.2);
    float3 ambient = gSkyViewSampled.SampleLevel(skyUv(float3(0.0, 1.0, 0.0)), 0.0).rgb;
    float3 cloud = (0.9 / PI) * lightIrradiance() * (0.25 + 0.75 * lit) * (0.35 + 0.65 * saturate(lightDir.y + 0.2)) +
                   ambient * 0.9;
    return lerp(radiance, cloud, density * 0.95);
}

// Sun (or moon) disk radiance, only reachable by specular paths (diffuse uses NEE).
float3 sunRadiance(float3 origin, float3 dir) {
    float3 radiance = float3(0.0);
    if (dot(dir, fc.sunDir.xyz) >= fc.sunDir.w)
        radiance += lightIrradiance() * cloudShadow(origin, dir) / (2.0 * PI * (1.0 - fc.sunDir.w));
    if (fc.sun2Color.w > 0.0 && dot(dir, fc.sun2Dir.xyz) >= fc.sun2Dir.w)
        radiance += lightIrradiance() * fc.sun2Color.rgb * cloudShadow(origin, dir) / (2.0 * PI * (1.0 - fc.sun2Dir.w));
    return radiance;
}

// A direction towards a sun for next-event estimation and the irradiance that sample stands
// for. With a second sun, one of the two is picked at random (by brightness): no more shadow
// rays than with one, only a little more noise. Without it the branch is uniform and free.
float3 sampleSun(inout uint rng, out float3 irradiance) {
    float pick = fc.sun2Color.w;
    if (pick > 0.0) {
        if (random(rng) < pick) {
            irradiance = lightIrradiance() * fc.sun2Color.rgb / pick;
            return sampleCone(fc.sun2Dir.xyz, fc.sun2Dir.w, float2(random(rng), random(rng)));
        }
        irradiance = lightIrradiance() / (1.0 - pick);
    } else {
        irradiance = lightIrradiance();
    }
    return sampleCone(fc.sunDir.xyz, fc.sunDir.w, float2(random(rng), random(rng)));
}

// ------------------------------------------------ the mesh scene's glowing triangles

float meshTriangleArea(uint triangle, out float3 normal) {
    MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
    MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    float3 pa = float3(a.px, a.py, a.pz);
    float3 n = cross(float3(b.px, b.py, b.pz) - pa, float3(c.px, c.py, c.pz) - pa);
    float twice = length(n);
    normal = n / max(twice, 1e-12);
    return 0.5 * twice;
}

// Density (per unit area) with which sampleMeshLights picks a point of this triangle.
// A point of a group in the scene (group 0 does not move).
float3 meshPlace(uint group, float3 p) {
    if (group == 0) return p;
    float4 r0 = gMeshGroupTransforms[group * 3u], r1 = gMeshGroupTransforms[group * 3u + 1u], r2 = gMeshGroupTransforms[group * 3u + 2u];
    return float3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w);
}

// The same where the group was last frame (gMeshGroupTransforms' second half, after fc.quality.z
// groups): a moving part's own motion, for the motion vectors.
float3 meshPlacePrevious(uint group, float3 p) {
    if (group == 0 || fc.quality.z == 0u) return p;
    if (group == fc.skinMotion.x) return p; // (the skinned group's vertices move, not the group: meshPointPrevious)
    const uint at = (fc.quality.z + group) * 3u;
    float4 r0 = gMeshGroupTransforms[at], r1 = gMeshGroupTransforms[at + 1u], r2 = gMeshGroupTransforms[at + 2u];
    return float3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w);
}

// A point hit (at position this frame) where it was last frame: on the skinned group (the pods'
// cables and binder, the characters), the same point of its triangle between its corners as they
// were (fc.skinMotion); on a moving group, where the group was; else where it is (the scenery).
float3 meshPointPrevious(Hit hit, float3 position) {
    if (hit.group == 0) return position;
    if (hit.group == fc.skinMotion.x && fc.skinMotion.z > 0u) {
        const uint first = fc.skinMotion.y, count = fc.skinMotion.z;
        float3 corners[3];
        for (uint k = 0; k < 3; ++k) {
            const uint v = gMeshIndices[hit.triangle * 3u + k];
            const MeshVertex mv = gMeshVertices[v >= first && v < first + count ? fc.skinMotion.w + (v - first) : v];
            corners[k] = float3(mv.px, mv.py, mv.pz);
        }
        return corners[0] * (1.0 - hit.bary.x - hit.bary.y) + corners[1] * hit.bary.x + corners[2] * hit.bary.y;
    }
    return meshPlacePrevious(hit.group, hit.objectPosition);
}

// A triangle's corners where its group is this frame.
void meshCorners(uint triangle, uint group, out float3 a, out float3 b, out float3 c) {
    MeshVertex va = gMeshVertices[gMeshIndices[triangle * 3u]];
    MeshVertex vb = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    MeshVertex vc = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    a = meshPlace(group, float3(va.px, va.py, va.pz));
    b = meshPlace(group, float3(vb.px, vb.py, vb.pz));
    c = meshPlace(group, float3(vc.px, vc.py, vc.pz));
}

// What a glowing triangle emits at barycentrics (b1, b2), its corners given: meshSurface's emission
// alone (its emissive map; its texture only for a halo), for the light sampling, which runs at every
// diffuse vertex.
float3 meshLightEmission(uint triangle, float2 bary, MeshVertex a, MeshVertex b, MeshVertex c) {
    const MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
    if (m.emission <= 0.0) return float3(0.0);
    const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    const float2 uv = float2(a.u, a.v) * w.x + float2(b.u, b.v) * w.y + float2(c.u, c.v) * w.z + float2(m.uOffset, m.vOffset);
    const float3 tintRgb = m.tint != 0u ? srgbToLinear3(unpackRgba8(m.tint).rgb) : float3(1.0);
    const float strength = m.emission * fc.materialLook.z;
    // (a light's own texels full size, as before: the point lit keeps its footprint)
    const float2 keptDx = gUvDx, keptDy = gUvDy;
    gUvDx = float2(0.0);
    gUvDy = float2(0.0);
    const float4 e = sampleMeshMap(m, 1u, uv);
    float3 emission = srgbToLinear3(e.rgb) * e.a * tintRgb * strength;
    if ((m.flags & (MESH_GLOW_PAINTED | MESH_LIT)) == MESH_GLOW_PAINTED) emission *= meshPaintedHue(a, b, c, w);
    if ((m.flags & MESH_TEXTURED) == 0) {
        emission *= srgbToLinear3((unpackRgba8(a.color) * w.x + unpackRgba8(b.color) * w.y + unpackRgba8(c.color) * w.z).rgb);
    } else if (m.halo > 0.0) {
        const float3 own = sampleMeshTexture(m, uv).rgb;
        emission += own * tintRgb * sampleMeshMap(m, 3u, uv).rgb * strength * m.halo * (1.0 - e.a);
    }
    gUvDx = keptDx;
    gUvDy = keptDy;
    return emission;
}

// The chance a vertex samples this light list (one shadow ray for both): by their power, each at
// least a quarter (bright track lights never starve the pods' fire of samples); 1 when it is alone.
float meshLightListChance(bool moving) {
    const bool hasStatic = fc.meshLights.x > 0 && asfloat(fc.meshLights.y) > 0.0;
    const bool hasMoving = fc.meshLights.z > 0 && asfloat(fc.meshLights.w) > 0.0;
    if (!(moving ? hasMoving : hasStatic)) return 0.0;
    if (!(hasStatic && hasMoving)) return 1.0;
    const float staticShare = clamp(asfloat(fc.meshLights.y) / (asfloat(fc.meshLights.y) + asfloat(fc.meshLights.w)), 0.25, 0.75);
    return moving ? 1.0 - staticShare : staticShare;
}

// Each light list (static, moving) picks a glowing triangle by its share of the list's weight
// (area * emissionAverage), then a uniform point on it: per unit area that is the material's
// emissionAverage over the list's total. The two lists are sampled separately (one shadow ray
// each), so bright track lights never starve the pods' fire of samples.
float meshLightAreaPdf(uint triangle, bool moving) {
    float total = asfloat(moving ? fc.meshLights.w : fc.meshLights.y);
    return gMeshMaterials[gMeshTriangleMaterials[triangle]].emissionAverage / max(total, 1e-12) * meshLightListChance(moving);
}

// Whether a group's glowing triangles are in a light list (so a bounce that finds them is
// weighted against it).
bool meshGroupLit(uint group) {
    return group == 0 ? fc.meshLights.x > 0 : (gMeshGroups[group].w != 0u && fc.meshLights.z > 0);
}

// Next-event estimation for the glowing triangles: one picked by its share of the light
// (area * its texture's mean glow), a uniform point on it, one shadow ray; MIS (power
// heuristic) against the cosine bounce, which may hit it too. Glowing faces shine both ways.
float3 sampleMeshLightList(bool movingList, float3 position, float3 normal, float3 geometric, float3 albedo, float weight, inout uint rng) {
    uint count = fc.meshLights.x, moving = fc.meshLights.z;
    if ((movingList ? moving : count) == 0u) return float3(0.0);
    float u = min(random(rng), 0.99999994);
    uint triangle, group = 0;
    if (!movingList) {
        uint lo = 0, hi = count - 1;
        while (lo < hi) {
            uint mid = (lo + hi) / 2;
            if (asfloat(gMeshLights[count + mid]) > u) hi = mid;
            else lo = mid + 1;
        }
        triangle = gMeshLights[lo];
    } else {
        uint lo = 0, hi = moving - 1;
        while (lo < hi) {
            uint mid = (lo + hi) / 2;
            if (asfloat(gMeshMovingLights[moving * 2u + mid]) > u) hi = mid;
            else lo = mid + 1;
        }
        triangle = gMeshMovingLights[lo * 2u];
        group = gMeshMovingLights[lo * 2u + 1u];
    }
    // Uniform point on the triangle, where its group is: its emission alone (meshLightEmission).
    float su = sqrt(random(rng)), v = random(rng);
    float2 bary = float2(su * (1.0 - v), su * v);
    const MeshVertex va = gMeshVertices[gMeshIndices[triangle * 3u]];
    const MeshVertex vb = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
    const MeshVertex vc = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
    const float3 emission = meshLightEmission(triangle, bary, va, vb, vc);
    if (all(emission <= 0.0)) return float3(0.0);
    const float3 a = meshPlace(group, float3(va.px, va.py, va.pz));
    const float3 b = meshPlace(group, float3(vb.px, vb.py, vb.pz));
    const float3 c = meshPlace(group, float3(vc.px, vc.py, vc.pz));
    const float3 point = a * (1.0 - bary.x - bary.y) + b * bary.x + c * bary.y;
    const float3 lightNormal = normalize(cross(b - a, c - a));
    float3 toLight = point - position;
    float distSq = dot(toLight, toLight);
    float dist = sqrt(distSq);
    float3 wi = toLight / dist;
    float cosSurface = dot(geometric, wi) > 0.0 ? dot(normal, wi) : 0.0;
    float cosLight = abs(dot(lightNormal, wi));
    if (cosSurface <= 0.0 || cosLight <= 1e-4) return float3(0.0);
    float pl = meshLightAreaPdf(triangle, movingList) * distSq / cosLight; // solid angle
    float pb = cosSurface / PI;
    float3 light = albedo * (1.0 / PI) * emission * cosSurface / pl * (pl * pl / (pl * pl + pb * pb));
    // Faint light (a far flame on a wall): its shadow ray traced only with a chance in proportion,
    // the light weighted up when it is (unbiased; the noise only in light too faint to see).
    // weight: what the path carries to the camera, exposed (1 = paper white).
    const float faint = 0.02;
    const float seen = luminance(light) * weight;
    if (seen < faint) {
        const float chance = max(seen / faint, 1e-3);
        if (random(rng) >= chance) return float3(0.0);
        light /= chance;
    }
    gLightRay = true;
    const bool blocked = traceOccluded(position, wi, dist * 0.999 - 2e-3);
    gLightRay = false;
    return blocked ? float3(0.0) : light;
}

// One shadow ray: a list picked (meshLightListChance), then a light in it.
float3 sampleMeshLights(float3 position, float3 normal, float3 geometric, float3 albedo, float weight, inout uint rng) {
    const float staticChance = meshLightListChance(false);
    if (staticChance <= 0.0 && meshLightListChance(true) <= 0.0) return float3(0.0);
    const bool moving = staticChance < 1.0 && random(rng) >= staticChance; // (random() may round to 1)
    return sampleMeshLightList(moving, position, normal, geometric, albedo, weight, rng);
}

// ---------------------------------------------------------------- path tracing

// ------------------------------------------------ the track's placed lights (point lights: the looks' lightN)

static const float HEADLIGHT_CORE = 0.970; // (cosines: whole within 14 degrees of where it points, none past 42)
static const float HEADLIGHT_EDGE = 0.743;
// (the pod's headlights are the last ones, main.cpp)
uint headlightCount() { return fc.levelLights.w > 0.5 ? uint(fc.levelLightSpot[0].w) : 0u; }
uint levelLightCount() { return min(uint(fc.levelLights.x), 64u); }
bool isHeadlight(uint i) { return i + headlightCount() >= uint(fc.levelLights.x); }

// A light's reach at a distance: inverse square, smoothly cut to nothing at its range (w of its colour).
float levelLightWindow(uint i, float d2) {
    const float range = fc.levelLightColor[i].w;
    const float x = d2 / max(range * range, 1e-6);
    const float k = saturate(1.0 - x * x);
    return k * k;
}

// Its falloff: inverse square from its size out; the headlights (levelLights.w: 1 + their softening's
// square) flatter near it, so the road at the camera is not burnt out where it lights the way far ahead.
float levelLightFalloff(uint i, float d2) {
    const float r = fc.levelLightPos[i].w;
    if (isHeadlight(i)) return 1.0 / (d2 + fc.levelLights.w - 1.0);
    return 1.0 / max(d2, r * r);
}

// A headlight's cone: all of it in the middle, none past its edge (toPoint: from the light, any length); 1 for the others.
float levelLightCone(uint i, float3 toPoint) {
    if (!isHeadlight(i)) return 1.0;
    const float c = dot(normalize(toPoint), fc.levelLightSpot[i + headlightCount() - uint(fc.levelLights.x)].xyz);
    const float k = saturate((c - HEADLIGHT_EDGE) / (HEADLIGHT_CORE - HEADLIGHT_EDGE));
    return k * k * (3.0 - 2.0 * k);
}

// How much light i could give a point (for picking one).
float levelLightWeight(uint i, float3 position, float3 geometric) {
    const float3 d = fc.levelLightPos[i].xyz - position;
    const float d2 = max(dot(d, d), 1e-6);
    if (dot(geometric, d) <= 0.0) return 0.0; // (behind the surface)
    return luminance(fc.levelLightColor[i].rgb) * levelLightWindow(i, d2) * levelLightFalloff(i, d2) * levelLightCone(i, -d);
}

// One of the lights for a point (picked by levelLightWeight): a direction to a point of it, how far, and the
// irradiance that sample stands for (over the chance of the pick); false when none reaches it.
bool sampleLevelLight(float3 position, float3 geometric, inout uint rng, out float3 toLight, out float dist, out float3 irradiance) {
    toLight = float3(0.0, 1.0, 0.0);
    dist = 0.0;
    irradiance = float3(0.0);
    const uint count = levelLightCount();
    if (count == 0u) return false;
    float total = 0.0;
    for (uint i = 0u; i < count; ++i) total += levelLightWeight(i, position, geometric);
    if (total <= 0.0) return false;
    float pick = random(rng) * total;
    uint chosen = count - 1u;
    float chosenWeight = 0.0;
    for (uint i = 0u; i < count; ++i) {
        const float w = levelLightWeight(i, position, geometric);
        chosen = i;
        chosenWeight = w;
        if (pick < w) break;
        pick -= w;
    }
    if (chosenWeight <= 0.0) return false;
    // A point in its sphere (soft shadows as wide as it).
    const float r = abs(fc.levelLightPos[chosen].w);
    const float z = 1.0 - 2.0 * random(rng), phi = 2.0 * PI * random(rng);
    const float s = sqrt(max(1.0 - z * z, 0.0));
    const float3 at = fc.levelLightPos[chosen].xyz + float3(s * cos(phi), z, s * sin(phi)) * (r * pow(random(rng), 1.0 / 3.0));
    const float3 d = at - position;
    dist = length(d);
    if (dist < 1e-4) return false;
    toLight = d / dist;
    const float d2 = dist * dist;
    irradiance = fc.levelLightColor[chosen].rgb * levelLightWindow(chosen, d2) * levelLightFalloff(chosen, d2) * levelLightCone(chosen, -d) * (total / chosenWeight);
    return true;
}

// The bulbs seen along a ray (camera or mirror rays), nearer than tMax: the lights shown as glowing spheres
// (their radius negative: shown), of radiance intensity / (pi r^2).
float3 levelLightBulbs(float3 origin, float3 dir, float tMax) {
    float3 seen = float3(0.0);
    const uint count = levelLightCount();
    for (uint i = 0u; i < count; ++i) {
        if (fc.levelLightPos[i].w >= 0.0) continue;
        const float r = -fc.levelLightPos[i].w;
        const float3 oc = origin - fc.levelLightPos[i].xyz;
        const float b = dot(oc, dir), c = dot(oc, oc) - r * r;
        const float h = b * b - c;
        if (h < 0.0) continue;
        const float t = -b - sqrt(h);
        if (t <= 0.0 || t >= tMax) continue;
        seen += fc.levelLightColor[i].rgb / (PI * max(r * r, 1e-6));
    }
    return seen;
}

struct PrimarySurface {
    float3 position;
    float3 normal;
    float3 albedo;
    bool hit;
    // DLSS Ray Reconstruction guides.
    float3 diffuseAlbedo;
    float3 specularAlbedo;
    float roughness;
    float specularHitDistance; // primary surface -> hit of its specular bounce (0 if none)
    float3 view; // the map the picture shows instead (fc.materialLook.w: MATERIAL_VIEW_*), 0..1
    bool highlight; // its material is shown in its texture's colour (MESH_HIGHLIGHT)
    float3 highlightColour;
    bool pod; // a podracer's (MESH_POD)
    float3 previousPosition; // the point seen where it was last frame (a moving part's own motion)
};

// What a material view shows of a surface (fc.materialLook.w).
float3 materialView(Hit hit) {
    const uint mode = uint(fc.materialLook.w + 0.5);
    if (mode == MATERIAL_VIEW_ALBEDO) return hit.albedo;
    if (mode == MATERIAL_VIEW_ROUGHNESS) return float3(srgbToLinear(hit.roughness));
    if (mode == MATERIAL_VIEW_METALLIC) return float3(srgbToLinear(hit.metallic));
    if (mode == MATERIAL_VIEW_EMISSIVE) return hit.emission / (1.0 + hit.emission);
    if (mode == MATERIAL_VIEW_HEIGHT) return float3(srgbToLinear(hit.height));
    return srgbToLinear3(hit.shading * 0.5 + 0.5); // MATERIAL_VIEW_NORMAL (world space)
}

// Directional albedo of a GGX specular lobe, for DLSS Ray Reconstruction's specular albedo input: after EnvBRDFApprox2
// in the DLSS-RR programming guide of NVIDIA Streamline, which takes the fit from Ray Tracing Gems, chapter 32.
// Copyright (c) 2023 NVIDIA CORPORATION. All rights reserved. Under the MIT licence: the same terms as this project's
// LICENSE file, with that copyright notice.
float3 envBrdfApprox(float3 specularColor, float alpha, float nDotV) {
    nDotV = abs(nDotV);
    float4 x = float4(1.0, nDotV, nDotV * nDotV, nDotV * nDotV * nDotV);
    float4 y = float4(1.0, alpha, alpha * alpha, alpha * alpha * alpha);
    float2x2 m1 = float2x2(0.99044, -1.28514, 1.29678, -0.755907);
    float3x3 m2 = float3x3(1.0, 2.92338, 59.4188, 20.3225, -27.0302, 222.592, 121.563, 626.13, 316.627);
    float2x2 m3 = float2x2(0.0365463, 3.32707, 9.0632, -9.04756);
    float3x3 m4 = float3x3(1.0, 3.59685, -1.36772, 9.04401, -16.3174, 9.22949, 5.56589, 19.7886, -20.2123);
    float bias = dot(mul(m1, x.xy), y.xy) / dot(mul(m2, x.xyw), y.xyw);
    float scale = dot(mul(m3, x.xy), y.xy) / dot(mul(m4, x.xzw), y.xyw);
    bias *= saturate(specularColor.g * 50.0);
    return specularColor * max(0.0, scale) + max(0.0, bias);
}

// The light the height fog lets through along a ray, up to tEnd (see applyFog).
float fogTransmittance(float3 origin, float3 dir, float tEnd) {
    const float k = max(fc.fogShape.x, 1e-6);
    const float a = fc.fog.w * exp(-k * (origin.y - fc.fogShape.y));
    const float b = k * dir.y;
    const float tau = abs(b) > 1e-6 ? a * (1.0 - exp(-b * tEnd)) / b : a * tEnd;
    return exp(-min(tau, 50.0));
}

// How far the fog goes along a ray that meets nothing: to the track's lowest point (under it only the painted sky,
// the clouds below a floating track), or as good as for ever.
float fogEnd(float3 origin, float3 dir) {
    return dir.y < -1e-5 ? clamp((origin.y - fc.fogShape.y) / -dir.y, 0.0, 1e5) : 1e5;
}

float3 pathTrace(float3 origin, float3 dir, inout uint rng, out PrimarySurface primary) {
    primary.position = float3(0.0);
    primary.normal = float3(0.0);
    primary.albedo = float3(1.0);
    primary.hit = false;
    primary.diffuseAlbedo = float3(1.0); // sky / background passes straight through
    primary.specularAlbedo = float3(0.0);
    primary.roughness = 1.0;
    primary.specularHitDistance = 0.0;
    primary.view = float3(0.0);
    primary.highlight = false;
    primary.highlightColour = float3(0.0);
    primary.pod = false;
    primary.previousPosition = float3(0.0);
    bool recordSpecularHit = false;

    float3 radiance = float3(0.0);
    float3 throughput = float3(1.0);
    bool specularPath = true; // no diffuse vertex yet: emitters and the sun disk count on hit
    bool afterDiffuse = false;
    float bouncePdf = -1.0; // the last bounce's cosine pdf when it was diffuse (MIS with the sky)
    bool primaryRecorded = false;

    // `bounce` counts the surfaces scattered off (vertex 0 is the camera's).
    uint bounce = 0;
    // The ray's cone (the textures' footprint): a pixel's angle from the camera (the render's pixel, at the
    // output's: DLSS shows the output's detail), widened at each bounce.
    gConeWidth = 0.0;
    gConeSpread = 2.0 * length(fc.camUp.xyz) / max(length(fc.camForward.xyz), 1e-6) / float(max(fc.frame.w, 1u)) *
                  float(fc.frame.z) / float(max(fc.output.x, 1u));
    for (uint vertex = 0; vertex < 24; ++vertex) {
        Hit hit;
        gHideFromCamera = vertex == 0;
        gGlowLayers = vertex == 0;
        gCameraVertex = vertex == 0;
        bool found = traceClosest(origin, dir, hit);
        gCameraVertex = false;
        gHideFromCamera = false;
        gGlowLayers = false;
        if (vertex == 0) {
            // The glowing layers in front (the engines' fire), blended over what is behind them.
            radiance += throughput * gGlowRadiance;
            throughput *= gGlowTransmittance;
        }
        if (recordSpecularHit) {
            primary.specularHitDistance = found ? hit.t : 1000.0;
            recordSpecularHit = false;
        }
        if (vertex > 0u && any(fc.fogGlow.rgb > 0.0)) {
            // The glowing haze a bounced ray crosses lights where it comes from (no more rays: its path is known).
            const float3 haze = throughput * fc.fogGlow.rgb * (1.0 - fogTransmittance(origin, dir, found ? hit.t : fogEnd(origin, dir)));
            radiance += afterDiffuse ? min(haze, float3(20.0)) : haze;
        }
        if (specularPath) radiance += throughput * levelLightBulbs(origin, dir, found ? hit.t : 1e30); // (placed lights' bulbs)
#if defined(EP1RETRACED_SER) && !defined(EP1RETRACED_SER_NOREORDER)
        // (pass.pad, the experiment: 0 no reordering, 1 once after the first bounce, 2 after every bounce)
        if (vertex > 0u && (pass.pad == 2u || (pass.pad == 1u && vertex == 1u))) {
            // Shader execution reordering: the threads regrouped by what they go on to do from here (the sky, or a
            // surface: shiny or not, glowing or not, and its material, for its textures).
            uint hint = 0u;
            if (found) {
                const uint material = gMeshTriangleMaterials[hit.triangle];
                hint = 1u | ((hit.metallic > 0.0 || hit.roughness < 1.0) ? 2u : 0u) | (any(hit.emission > 0.0) ? 4u : 0u) | ((material & 31u) << 3);
            }
            ReorderThread(hint, 8u);
        }
#endif
        if (!found) {
            // (The disk straight from the camera can be left out: the game draws its own suns.)
            bool showDisk = specularPath && !(vertex == 0 && fc.sunLook.x > 0.5);
            // (With fog, the disk straight from the camera is added after it: main.)
            const bool diskAfterFog = showDisk && vertex == 0 && fc.fog.w > 0.0;
            float3 sky = skyRadiance(origin, dir) + (showDisk && !diskAfterFog ? sunRadiance(origin, dir) : float3(0.0));
            // Straight from the camera, the game's own sky as it draws it (at full resolution).
            float3 dome;
            if (vertex == 0 && hasGameSky() && gameSkyDome(dir, dome))
                sky = dome + (showDisk && !diskAfterFog ? sunRadiance(origin, dir) : float3(0.0));
            if (hasGameSky() && bouncePdf > 0.0) {
                // The sky was also sampled directly at that diffuse vertex: power heuristic.
                float pl = gameSkyPdf(dir);
                sky *= bouncePdf * bouncePdf / (bouncePdf * bouncePdf + pl * pl);
            }
            float3 contribution = throughput * sky;
            radiance += afterDiffuse ? min(contribution, float3(20.0)) : contribution;
            break;
        }

        float3 position = origin + dir * hit.t;
        float3 albedo = hit.albedo;
        gConeWidth += hit.t * gConeSpread; // (its width here: the next ray starts as wide)
        const float3 n = hit.shading; // (the geometric normal hit.normal for offsets and the side)
        // A texture with a finish (metallic, roughness): a GGX lobe over its Lambert one, its
        // reflectance at normal incidence from a dielectric's (0.04) to its colour (a metal's).
        const bool shiny = hit.metallic > 0.0 || hit.roughness < 1.0;

        if (!primaryRecorded) {
            primaryRecorded = true;
            primary.position = position;
            // (a moving part's point where the part was last frame: its own motion, not only the camera's)
            primary.previousPosition = meshPointPrevious(hit, position);
            primary.normal = n;
            primary.albedo = albedo;
            primary.hit = true;
            const uint hitFlags = gMeshMaterials[gMeshTriangleMaterials[hit.triangle]].flags;
            primary.highlight = (hitFlags & MESH_HIGHLIGHT) != 0u;
            primary.highlightColour = meshHighlightColour(hitFlags);
            primary.pod = (hitFlags & MESH_POD) != 0u;
            if (fc.materialLook.w > 0.5) primary.view = materialView(hit);
            // Ray Reconstruction splits radiance into diffuse and specular parts.
            float nDotV = abs(dot(n, dir));
            if (shiny) {
                primary.diffuseAlbedo = albedo * (1.0 - hit.metallic);
                primary.specularAlbedo = envBrdfApprox(lerp(float3(0.04), albedo, hit.metallic), hit.roughness * hit.roughness, nDotV);
                primary.roughness = hit.roughness;
            } else {
                primary.diffuseAlbedo = albedo;
                primary.specularAlbedo = float3(0.0);
                primary.roughness = 1.0;
            }
        }

        // Glowing texels: counted where a bounce finds them, MIS-weighted against the light lists
        // that sampled them at the last diffuse vertex.
        if (any(hit.emission > 0.0)) {
            float3 glow = throughput * hit.emission;
            if (bouncePdf > 0.0 && meshGroupLit(hit.group)) {
                // The light lists also sampled it at that diffuse vertex: power heuristic.
                float3 la, lb, lc;
                meshCorners(hit.triangle, hit.group, la, lb, lc);
                float3 lightNormal = normalize(cross(lb - la, lc - la));
                float cosLight = abs(dot(lightNormal, dir));
                float pl = cosLight > 1e-4 ? meshLightAreaPdf(hit.triangle, hit.group != 0) * hit.t * hit.t / cosLight : 0.0;
                glow *= bouncePdf * bouncePdf / (bouncePdf * bouncePdf + pl * pl);
            }
            glow = afterDiffuse ? min(glow, float3(20.0)) : glow;
            radiance += glow;
        }
        if (bounce >= fc.frame.y) break;
        float3 offsetOrigin = position + hit.normal * RAY_EPSILON;

        // The finish's lobe or the Lambert one, chosen by how much the surface reflects: a metal
        // always, a dielectric by Fresnel (the Lambert lobe then keeps its weight: what the coat
        // lets through, over the chance of choosing it, is 1).
        float shinyPick = 0.0;
        if (shiny) shinyPick = lerp(0.04 + 0.96 * pow(1.0 - saturate(dot(n, -dir)), 5.0), 1.0, hit.metallic);
        if (shiny && random(rng) < shinyPick) {
            const float3 f0 = lerp(float3(0.04), albedo, hit.metallic);
            float alpha = max(hit.roughness * hit.roughness, 1e-3);
            float3 t, b;
            orthonormalBasis(n, t, b);
            float3 v = -dir;
            float3 vLocal = float3(dot(v, t), dot(v, b), dot(v, n));
            float3 h = sampleGgxVndf(vLocal, alpha, float2(random(rng), random(rng)));
            float3 lLocal = reflect(-vLocal, h);
            if (lLocal.z <= 0.0) break;
            throughput *= fresnelSchlick(f0, dot(vLocal, h)) * smithG1(lLocal.z, alpha) / shinyPick;
            dir = normalize(t * lLocal.x + b * lLocal.y + n * lLocal.z);
            if (dot(dir, hit.normal) <= 0.0) break; // (bent below the surface)
            origin = rayFrom(offsetOrigin, hit, dir);
            gConeSpread += 2.0 * alpha; // (a glossy lobe spreads it by about its width)
            bouncePdf = -1.0; // (no MIS, as metal)
            if (vertex == 0) recordSpecularHit = true;
        } else {
            // Lambert with next-event estimation for the sun(s), the glowing triangles and the sky.
            float3 sunIrradiance;
            float3 sunDir = sampleSun(rng, sunIrradiance);
            float nDotL = dot(hit.normal, sunDir) > 0.0 ? dot(n, sunDir) : 0.0;
            float3 direct = float3(0.0);
            if (nDotL > 0.0 && !traceOccluded(rayFrom(offsetOrigin, hit, sunDir), sunDir, 1e30)) {
                direct += albedo * (1.0 / PI) * sunIrradiance * nDotL * cloudShadow(offsetOrigin, sunDir);
            }
            direct += sampleMeshLights(offsetOrigin, n, hit.normal, albedo, luminance(throughput) * fc.sunColor.w, rng);
            {
                // The track's placed lights: one of them (by how much each can give here), unless something is in the way.
                float3 toLight, lightIrradianceHere;
                float lightDistance;
                if (sampleLevelLight(offsetOrigin, hit.normal, rng, toLight, lightDistance, lightIrradianceHere)) {
                    const float cosLight = dot(hit.normal, toLight) > 0.0 ? dot(n, toLight) : 0.0;
                    if (cosLight > 0.0 && !traceOccluded(rayFrom(offsetOrigin, hit, toLight), toLight, max(lightDistance - 1e-3, 0.0))) {
                        direct += albedo * (1.0 / PI) * lightIrradianceHere * cosLight;
                    }
                }
            }
            if (hasGameSky()) {
                // The mesh scene's own sky as the light: sampled by its brightness, MIS-weighted
                // against the cosine bounce (which may also find it).
                float pl;
                float3 skyDir = sampleGameSky(float2(random(rng), random(rng)), pl);
                float cosSky = dot(hit.normal, skyDir) > 0.0 ? dot(n, skyDir) : 0.0;
                if (cosSky > 0.0 && pl > 0.0 && !traceOccluded(rayFrom(offsetOrigin, hit, skyDir), skyDir, 1e30)) {
                    float pb = cosSky / PI;
                    direct += albedo * (1.0 / PI) * gameSkyRadiance(skyDir) * cosSky / pl * (pl * pl / (pl * pl + pb * pb));
                }
            }
            float3 contribution = throughput * direct;
            radiance += afterDiffuse ? min(contribution, float3(20.0)) : contribution;

            throughput *= albedo;
            dir = sampleCosineHemisphere(n, float2(random(rng), random(rng)));
            if (dot(dir, hit.normal) <= 0.0) break; // (bent below the surface)
            bouncePdf = max(dot(n, dir), 1e-6) / PI;
            origin = rayFrom(offsetOrigin, hit, dir);
            gConeSpread += 0.25; // (a diffuse bounce: a wide cone; the textures there coarse)
            specularPath = false;
            afterDiffuse = true;
        }

        if (bounce >= 2u) {
            float survive = min(max(throughput.r, max(throughput.g, throughput.b)), 0.95);
            if (random(rng) > survive) break;
            throughput /= survive;
        }
        ++bounce;
    }
    return radiance;
}

// Smooth value noise in [-1, 1], one per channel (three decorrelated lattices).
float3 heatNoise(float3 p) {
    const int3 i = int3(floor(p));
    float3 f = p - float3(i);
    f = f * f * (3.0 - 2.0 * f);
    float3 result = float3(0.0);
    [unroll] for (int c = 0; c < 8; ++c) {
        const int3 o = int3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        const int3 q = i + o;
        const uint h = pcgHash(uint(q.x) * 73856093u ^ uint(q.y) * 19349663u ^ uint(q.z) * 83492791u);
        const float3 v = float3(float(h & 1023u), float((h >> 10) & 1023u), float((h >> 20) & 1023u)) / 511.5 - 1.0;
        const float3 w = lerp(1.0 - f, f, float3(o));
        result += v * (w.x * w.y * w.z);
    }
    return result;
}

// Heat haze: the camera ray bent by the hot air it passes through (fc.heat, a few capsules behind
// the engines). Where it comes closest to a capsule's axis, rippling noise (rising, moving with
// time) turns it, more near the axis; part of the turn is random (a blur once averaged).
float3 heatHaze(float3 origin, float3 dir, inout uint rng) {
    float3 bend = float3(0.0);
    const uint count = min(uint(fc.heat.x), 16u);
    for (uint i = 0; i < count; ++i) {
        const float3 a = fc.heatA[i].xyz, b = fc.heatB[i].xyz;
        const float radius = fc.heatA[i].w;
        // Closest points of the ray (t >= 0) and the segment a-b.
        const float3 u = dir, v = b - a, w0 = origin - a;
        const float uv = dot(u, v), vv = max(dot(v, v), 1e-8), uw = dot(u, w0), vw = dot(v, w0);
        const float denom = vv - uv * uv;
        float s = denom > 1e-8 ? saturate((vw - uv * uw) / denom) : 0.0;
        float t = max(uv * s - uw, 0.0);
        s = saturate((dot(v, origin + u * t - a)) / vv);
        const float3 onRay = origin + u * t, onAxis = a + v * s;
        const float d = distance(onRay, onAxis);
        if (d >= radius) continue;
        const float k = 1.0 - d / radius;
        const float3 p = onRay / max(radius * 0.6, 1e-4) - float3(0.0, fc.sky.w * fc.heat.z, 0.0);
        bend += heatNoise(p) * (k * k * k * fc.heatB[i].w); // (cubed: strong at the core, gone well inside its edge)
    }
    bend -= dir * dot(bend, dir);
    const float amount = length(bend);
    if (amount < 1e-5) return dir;
    const float3 jitter = float3(random(rng), random(rng), random(rng)) * 2.0 - 1.0;
    return normalize(dir + fc.heat.y * (bend * (1.0 - fc.heat.w) + jitter * (amount * fc.heat.w)));
}

// Height fog along the camera ray, up to tEnd (the first hit, or far away for the sky): density
// d(y) = fog.w * exp(-fogShape.x * (y - fogShape.y)), so the optical depth has a closed form and
// a scattering point can be drawn in proportion to it. There the fog scatters the sun's light
// (a shadow ray: light shafts; Henyey-Greenstein, forwards) and the sky's, tinted by its colour;
// what lies behind is dimmed by the light that gets through.
float3 applyFog(float3 origin, float3 dir, float tEnd, float3 radiance, inout uint rng) {
    const float k = max(fc.fogShape.x, 1e-6);
    const float a = fc.fog.w * exp(-k * (origin.y - fc.fogShape.y)); // density at the eye
    const float b = k * dir.y;
    float tau = abs(b) > 1e-6 ? a * (1.0 - exp(-b * tEnd)) / b : a * tEnd;
    tau = min(tau, 50.0);
    const float through = exp(-tau);
    // (none to speak of: skipped; the bar low, as a bright fog's last thousandth still shows as a line where
    // it is cut, moving with the camera)
    if (tau < 1e-6) return radiance;
    // A point drawn by optical depth within [0, tEnd].
    const float tauS = -log(max(1.0 - random(rng) * (1.0 - through), 1e-7));
    float s = abs(b) > 1e-6 ? -log(max(1.0 - b * tauS / max(a, 1e-12), 1e-7)) / b : tauS / max(a, 1e-12);
    s = clamp(s, 0.0, tEnd);
    const float3 p = origin + dir * s;
    // The sun there (either of two), unless something is in the way.
    float3 sunIrradiance;
    const float3 toSun = sampleSun(rng, sunIrradiance);
    // Two lobes: an even one (the fog as bright all round) and a forward one (Henyey-Greenstein,
    // g 0.85: the glow and shafts towards the sun), fogShape.w of the light in the forward one.
    const float g = 0.85;
    const float cosTheta = dot(dir, toSun);
    const float forward = (1.0 - g * g) / (4.0 * PI * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4), 1.5));
    const float phase = lerp(1.0 / (4.0 * PI), forward, saturate(fc.fogShape.w));
    float3 inscatter = float3(0.0);
    if (toSun.y > -0.1 && !traceOccluded(p, toSun, 1e6)) inscatter = sunIrradiance * phase * fc.fogShape.z;
    // The sky's light, from a random direction above (about its mean; the ground below gives little).
    const float2 u = float2(random(rng), random(rng));
    const float z = u.x, r = sqrt(max(1.0 - z * z, 0.0)), phi = 2.0 * PI * u.y;
    const float3 toSky = float3(r * cos(phi), z, r * sin(phi));
    // (unless something is in the way: in a tunnel the fog sees no sky, it is not lit by it; the shadow ray only
    // where the camera is shut in, by how much, levelLights.z: in the open, the fog's sky light as it always was, for
    // nothing)
    const float unshadowed = fc.levelLights.z > 0.0 && traceOccluded(p, toSky, 1e6) ? 1.0 - fc.levelLights.z : 1.0;
    if (unshadowed > 0.0) inscatter += skyRadiance(p, toSky) * (0.6 * unshadowed);
    return radiance * through + (1.0 - through) * (fc.fog.rgb * inscatter + fc.fogGlow.rgb);
}

// One pixel's path (the compute entry point's thread, or the ray generation shader's launch).
void pathTracePixel(uint3 tid) {
    if (tid.x >= fc.frame.z || tid.y >= fc.frame.w) return;
    if (tid.x == 0u && tid.y == 0u && fc.levelLights.y > 0.5) {
        // How open the camera's surroundings are (the fog's sky light shadowed only where it is shut in, main.cpp):
        // the share of 64 rays from it, spread evenly all round (a fixed pattern), that get out; eight a frame (the
        // frame's eighth; main.cpp adds them up). What moves (a pod, a block passing the camera) does not count.
        const uint part = fc.flags.y % 8u;
        float open = 0.0, counted = 0.0;
        for (uint i = 0u; i < 8u; ++i) {
            const uint k = part * 8u + i;
            const float z = 1.0 - (float(k) + 0.5) / 32.0; // (the whole sphere, evenly)
            const float r = sqrt(max(1.0 - z * z, 0.0)), phi = float(k) * 2.39996323;
            const float3 d = float3(r * cos(phi), z, r * sin(phi));
            Hit seen;
            if (!traceClosest(fc.camPos.xyz, d, seen)) { open += 1.0; counted += 1.0; }
            else if (seen.group == 0u) counted += 1.0;
        }
        gMeter[1] = float4(0.0, open, float(part) + 1.0, counted);
    }

    uint rng = pcgHash(tid.x + pcgHash(tid.y + pcgHash(fc.flags.y)));
    gCoverageSeed = pcgHash(rng + 0x9E3779B9u);
    gCameraLayer = false;
    // DLSS needs a known sub-pixel jitter sequence; otherwise any random offset works.
    float2 jitter = fc.jitter.z > 0.5 ? fc.jitter.xy + 0.5 : float2(random(rng), random(rng));
    float2 ndc = (float2(tid.xy) + jitter) / float2(fc.frame.zw) * 2.0 - 1.0;
    ndc.y = -ndc.y;

    float3 origin, dir;
    cameraRay(ndc, origin, dir);
    if (fc.heat.x > 0.5) dir = heatHaze(origin, dir, rng);
    PrimarySurface primary;
    float3 radiance = pathTrace(origin, dir, rng, primary);
    if (fc.fog.w > 0.0) {
        radiance = applyFog(origin, dir, primary.hit ? distance(origin, primary.position) : fogEnd(origin, dir), radiance, rng);
        // The sun's disk through the fog: dimmed by it, but never below what the look lets through (glare.w).
        if (!primary.hit && fc.sunLook.x < 0.5)
            radiance += sunRadiance(origin, dir) * max(fogTransmittance(origin, dir, fogEnd(origin, dir)), fc.glare.w);
    }
    if (any(isnan(radiance)) || any(isinf(radiance))) radiance = float3(0.0);
    // The sun's disk (seen directly or as a glint) is tens of
    // thousands bright: past half float range once divided by the albedo. One infinite
    // pixel then poisons the denoiser's and DLSS's history for good, so cap it well
    // above anything the display can still tell apart (keeping its hue).
    float peak = max(radiance.r, max(radiance.g, radiance.b));
    float cap = 256.0 / max(fc.sunColor.w, 1e-3);
    if (peak > cap) radiance *= cap / peak;

    if (primary.highlight) {
        // The editor's textures (hovered, the selection): each its own colour over it, whatever its light.
        // (mostly the colour, so two of them tell apart whatever the light; a little of it left to see the shapes)
        radiance = lerp(radiance, srgbToLinear3(primary.highlightColour) / max(fc.sunColor.w, 1e-6), 0.85);
    }
    if (fc.materialLook.w > 0.5) {
        // A material view: the map itself, as it is (undoing the exposure), no lighting.
        radiance = primary.view / max(fc.sunColor.w, 1e-6);
        primary.albedo = float3(1.0);
        primary.diffuseAlbedo = float3(1.0);
        primary.specularAlbedo = float3(0.0);
        primary.roughness = 1.0;
    }
    float3 albedo = max(primary.albedo, float3(0.02));
    gNoisy[tid.xy] = float4(min(radiance / albedo, float3(60000.0)), 1.0);
    gAlbedo[tid.xy] = float4(albedo, 1.0);
    if (gCameraLayer) primary.pod = gCameraLayerPod; // (a glowing layer over most of it: its kind)
    gGBufferCur[tid.xy] = encodeGBuffer(primary.position, primary.normal, primary.hit, primary.pod);
    {
        // The motion vector (to the previous frame, render pixels): the point seen through the
        // pixel's (jittered) sample where it was last frame, through last frame's camera; a moving
        // part's point where the part was (its own motion with the camera's), the sky a point far
        // along the view. The jitter cancels out.
        const float2 samplePixel = float2(tid.xy) + 0.5 + (fc.jitter.z > 0.5 ? fc.jitter.xy : float2(0.0));
        float3 then = primary.previousPosition;
        if (gCameraLayer) {
            then = meshPointPrevious(gCameraLayerHit, gCameraLayerPosition); // (the engines' fire over it: its motion)
        } else if (!primary.hit) {
            const float2 v = samplePixel / float2(fc.frame.zw) * 2.0 - 1.0;
            then = fc.camPos.xyz + (fc.camForward.xyz + fc.camRight.xyz * v.x - fc.camUp.xyz * v.y) * 20000.0;
        }
        gMotion[tid.xy] = reprojectToPrevious(then) - samplePixel;
    }
    gDiffuseAlbedo[tid.xy] = float4(primary.diffuseAlbedo, 1.0);
    gSpecularAlbedo[tid.xy] = float4(primary.specularAlbedo, 1.0);
    gNormalRoughness[tid.xy] = float4(primary.hit ? primary.normal : -dir, primary.roughness);
    gSpecularHitDistance[tid.xy] = primary.specularHitDistance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid: SV_DispatchThreadID) {
    pathTracePixel(tid);
}

// ---------------------------------------------------------------- the classic picture
// The scene as the game draws it, for the comparison where the game's own picture is not to be had (EP1ReTraced on its
// own, a replay, flying about in the game): no light but what the game bakes, each triangle its texture times its
// vertex colour (untextured: the colour alone), the see-through ones blended over what is behind (the glowing
// ones added), the game's sky dome round it, the game's fog over the rest. One ray per output pixel, no noise.
// Blended and fogged in display values (sRGB), as the game's 1999 hardware did.
float3 classicDisplay(float3 linearColour) {
    linearColour = saturate(linearColour);
    return float3(linearToSrgb(linearColour.r), linearToSrgb(linearColour.g), linearToSrgb(linearColour.b));
}
float3 classicFogged(float3 display, float depth) {
    if (fc.classicFog.w < 0.5) return display;
    const float f = saturate((fc.classicFogRange.y - depth) / max(fc.classicFogRange.y - fc.classicFogRange.x, 1e-6));
    return lerp(fc.classicFog.rgb, display, f);
}
[shader("compute")]
[numthreads(8, 8, 1)]
void classic(uint3 tid: SV_DispatchThreadID) {
    if (tid.x >= fc.output.x || tid.y >= fc.output.y) return;
    float2 ndc = (float2(tid.xy) + 0.5) / float2(fc.output.xy) * 2.0 - 1.0;
    ndc.y = -ndc.y;
    float3 origin, dir;
    cameraRay(ndc, origin, dir);
    gHideFromCamera = true;
    gGlowLayers = false;
    gLightRay = false;
    gCoverageSeed = pcgHash(tid.x + pcgHash(tid.y));
    const float spread = 2.0 * length(fc.camUp.xyz) / max(length(fc.camForward.xyz), 1e-6) / float(max(fc.output.y, 1u));
    const float axial = dot(dir, cameraAxis(fc.camRight.xyz, fc.camUp.xyz, fc.camForward.xyz)); // (view depth per unit along dir)
    float3 colour = float3(0.0);
    float through = 1.0;
    float tMin = 0.0;
    for (uint layer = 0; layer < 12 && through > 0.004; ++layer) {
        RayDesc ray;
        ray.Origin = origin;
        ray.TMin = tMin;
        ray.Direction = dir;
        ray.TMax = 1e30;
        RayQuery<RAY_FLAG_NONE> query;
        query.TraceRayInline(gScene, RAY_FLAG_NONE, MASK_OPAQUE, ray);
        while (query.Proceed()) {
            const uint group = query.CandidateInstanceID();
            const uint triangle = meshTriangle(group, query.CandidateGeometryIndex(), query.CandidatePrimitiveIndex());
            const uint flags = gMeshMaterials[gMeshTriangleMaterials[triangle]].flags;
            if ((flags & MESH_CAMERA_HIDDEN) != 0u) continue;
            // The see-through ones: the nearest, peeled one after another; cutouts by their alpha.
            if ((flags & MESH_TRANSLUCENT) != 0u ||
                meshCandidateSolid(group, query.CandidateGeometryIndex(), query.CandidatePrimitiveIndex(),
                                   query.CandidateTriangleBarycentrics(), query.CandidateTriangleRayT()))
                query.CommitNonOpaqueTriangleHit();
        }
        if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
            float3 sky = float3(0.0);
            if (fc.mesh.z != 0u && gameSkyDome(dir, sky)) sky /= max(gameSkyScale(), 1e-6);
            colour += through * classicDisplay(sky); // (the game's sky: no fog)
            break;
        }
        const uint group = query.CommittedInstanceID();
        const uint triangle = meshTriangle(group, query.CommittedGeometryIndex(), query.CommittedPrimitiveIndex());
        const float2 bary = query.CommittedTriangleBarycentrics();
        const float t = query.CommittedRayT();
        const float3x3 toWorld = (float3x3)query.CommittedObjectToWorld3x4();
        const MeshMaterial m = gMeshMaterials[gMeshTriangleMaterials[triangle]];
        const MeshVertex a = gMeshVertices[gMeshIndices[triangle * 3u]];
        const MeshVertex b = gMeshVertices[gMeshIndices[triangle * 3u + 1u]];
        const MeshVertex c = gMeshVertices[gMeshIndices[triangle * 3u + 2u]];
        const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
        meshFootprint(triangle, mul(dir, toWorld), t * spread);
        float4 texel = float4(1.0);
        if ((m.flags & MESH_TEXTURED) != 0u) texel = sampleMeshTexture(m, meshUv(triangle, bary, m));
        if (m.tint != 0u) {
            const float4 tint = unpackRgba8(m.tint);
            texel = float4(texel.rgb * srgbToLinear3(tint.rgb), texel.a * tint.a);
        }
        float3 surface;
        if ((m.flags & MESH_LIT) != 0u) {
            // (its vertex colours are normals: the game lights it, here a light from the sun's side)
            const float3 pa = float3(a.px, a.py, a.pz);
            float3 n = normalize(mul(toWorld, cross(float3(b.px, b.py, b.pz) - pa, float3(c.px, c.py, c.pz) - pa)));
            if (dot(n, dir) > 0.0) n = -n;
            surface = texel.rgb * (0.45 + 0.55 * saturate(dot(n, fc.sunDir.xyz)));
        } else {
            const float3 baked = srgbToLinear3((unpackRgba8(a.color) * w.x + unpackRgba8(b.color) * w.y + unpackRgba8(c.color) * w.z).rgb);
            surface = (m.flags & MESH_TEXTURED) != 0u ? texel.rgb * baked : baked;
        }
        surface = classicFogged(classicDisplay(surface), t * axial);
        if ((m.flags & MESH_TRANSLUCENT) == 0u) {
            colour += through * surface;
            through = 0.0;
            break;
        }
        const float alpha = saturate(texel.a);
        colour += through * surface * alpha;
        if (m.emission <= 0.0) through *= 1.0 - alpha; // (the glowing ones added over what is behind)
        tMin = t + max(t * 1e-5, 1e-3);
    }
    colour = saturate(colour);
    gClassic[tid.xy] = float4(srgbToLinear(colour.r), srgbToLinear(colour.g), srgbToLinear(colour.b), 1.0);
}

#ifdef EP1RETRACED_SER
// The same as a ray tracing pipeline's ray generation shader (Gpu::ser): its threads regrouped after each hit.
[shader("raygeneration")]
void raygenMain() {
    pathTracePixel(DispatchRaysIndex());
}
#endif
