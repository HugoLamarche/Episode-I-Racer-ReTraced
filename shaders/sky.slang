// Physically based sky (single scattering, Hillaire 2020 Earth parameters).
// Renders a sky-view LUT (radiance per direction, seen from the ground) and the
// light that reaches the ground from the sun or moon after the atmosphere. The
// path tracer samples both for every ray that leaves the world, so reflections,
// ambient light and sunset colours all come from here.

#include "common.slang"

// Earth and atmosphere, in kilometres.
static const float GROUND_RADIUS = 6360.0;
static const float TOP_RADIUS = 6460.0;
static const float VIEWER_ALTITUDE = 0.2;
static const float3 RAYLEIGH_SCATTERING = float3(5.802, 13.558, 33.1) * 1e-3;
static const float MIE_SCATTERING = 3.996e-3;
static const float MIE_EXTINCTION = 4.40e-3;
static const float3 OZONE_ABSORPTION = float3(0.650, 1.881, 0.085) * 1e-3;
static const float GROUND_ALBEDO = 0.3;

struct Medium {
    float3 rayleigh;
    float mie;
    float3 extinction;
};

Medium sampleMedium(float altitude) {
    float rayleighDensity = exp(-altitude / 8.0);
    float mieDensity = exp(-altitude / 1.2);
    float ozoneDensity = max(0.0, 1.0 - abs(altitude - 25.0) / 15.0);
    Medium m;
    m.rayleigh = RAYLEIGH_SCATTERING * rayleighDensity;
    m.mie = MIE_SCATTERING * mieDensity;
    m.extinction = m.rayleigh + MIE_EXTINCTION * mieDensity + OZONE_ABSORPTION * ozoneDensity;
    return m;
}

// Distance along d from p (inside the sphere) to where it leaves a sphere of radius r.
float sphereExit(float3 p, float3 d, float r) {
    float b = dot(p, d);
    float c = dot(p, p) - r * r;
    return -b + sqrt(max(b * b - c, 0.0));
}

// Distance to the ground sphere, or -1 when the ray misses it.
float groundHit(float3 p, float3 d) {
    float b = dot(p, d);
    float c = dot(p, p) - GROUND_RADIUS * GROUND_RADIUS;
    float disc = b * b - c;
    if (disc < 0.0) return -1.0;
    float t = -b - sqrt(disc);
    return t > 0.0 ? t : -1.0;
}

float3 transmittanceToSpace(float3 p, float3 d) {
    if (groundHit(p, d) > 0.0) return float3(0.0);
    const int STEPS = 12;
    float dt = sphereExit(p, d, TOP_RADIUS) / float(STEPS);
    float3 opticalDepth = float3(0.0);
    for (int i = 0; i < STEPS; ++i) {
        float altitude = length(p + d * ((float(i) + 0.5) * dt)) - GROUND_RADIUS;
        opticalDepth += sampleMedium(altitude).extinction * dt;
    }
    return exp(-opticalDepth);
}

float rayleighPhase(float c) {
    return 3.0 / (16.0 * PI) * (1.0 + c * c);
}

float miePhase(float c) {
    const float g = 0.8; // Cornette-Shanks
    float g2 = g * g;
    return 3.0 / (8.0 * PI) * (1.0 - g2) * (1.0 + c * c) / ((2.0 + g2) * pow(1.0 + g2 - 2.0 * g * c, 1.5));
}

// Radiance along dir per unit solar irradiance.
float3 integrateSky(float3 dir, float3 sunDir) {
    float3 origin = float3(0.0, GROUND_RADIUS + VIEWER_ALTITUDE, 0.0);
    float tGround = groundHit(origin, dir);
    bool hitsGround = tGround > 0.0;
    float tMax = hitsGround ? tGround : sphereExit(origin, dir, TOP_RADIUS);
    float cosTheta = dot(dir, sunDir);
    float phaseRayleigh = rayleighPhase(cosTheta);
    float phaseMie = miePhase(cosTheta);

    const int STEPS = 32;
    float dt = tMax / float(STEPS);
    float3 radiance = float3(0.0);
    float3 throughput = float3(1.0);
    for (int i = 0; i < STEPS; ++i) {
        float3 p = origin + dir * ((float(i) + 0.5) * dt);
        Medium m = sampleMedium(length(p) - GROUND_RADIUS);
        float3 sunTransmittance = transmittanceToSpace(p, sunDir);
        // Single scattering, plus a crude isotropic multiple-scattering term so the
        // horizon and twilight do not go unnaturally dark.
        float3 scattering = (m.rayleigh * phaseRayleigh + m.mie * phaseMie) * sunTransmittance +
                            (m.rayleigh + m.mie) * (0.15 / (4.0 * PI)) * sunTransmittance;
        float3 stepTransmittance = exp(-m.extinction * dt);
        // Energy-conserving integration over the step.
        radiance += throughput * scattering * (1.0 - stepTransmittance) / max(m.extinction, 1e-7);
        throughput *= stepTransmittance;
    }
    if (hitsGround) {
        float3 p = origin + dir * tGround;
        float3 up = normalize(p);
        radiance += throughput * (GROUND_ALBEDO / PI) * transmittanceToSpace(p, sunDir) * saturate(dot(up, sunDir));
    }
    return radiance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void skyView(uint3 tid: SV_DispatchThreadID) {
    if (tid.x < SKY_VIEW_WIDTH && tid.y < SKY_VIEW_HEIGHT) {
        float2 uv = (float2(tid.xy) + 0.5) / float2(SKY_VIEW_WIDTH, SKY_VIEW_HEIGHT);
        float3 radiance = integrateSky(skyDirectionFromUv(uv), fc.sky.xyz) * fc.skyParams.xyz;
        gSkyView[tid.xy] = float4(radiance, 1.0);
    }
    if (tid.x == 0 && tid.y == 0) {
        // Sun or moon light (fc.sunDir / fc.sunColor) after the atmosphere, at the island.
        float3 viewer = float3(0.0, GROUND_RADIUS + VIEWER_ALTITUDE, 0.0);
        gSkyLight[int2(0, 0)] = float4(fc.sunColor.rgb * transmittanceToSpace(viewer, fc.sunDir.xyz), 1.0);
    }
}
