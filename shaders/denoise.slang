// SVGF-style denoiser (Schied et al. 2017) for demodulated radiance:
//   temporal  - reproject history through the previous camera,
//               blend colour and luminance moments, estimate variance
//   atrous    - 5 edge-aware a-trous iterations (3x3 taps at growing
//               strides; normal, plane distance, variance-scaled luminance);
//               iteration 0 feeds the history
//   composite - remodulate albedo (or progressive accumulation when the
//               denoiser is off), tonemap and encode for the display
// The G-buffer is one texel per pixel (position + normal code), so each tap
// costs one geometry fetch and one colour fetch.

#include "common.slang"


// Distance along the view axis: scales pixel footprints.
float viewDistanceScale(float3 worldPos) {
    return max(dot(worldPos - fc.camPos.xyz, cameraAxis(fc.camRight.xyz, fc.camUp.xyz, fc.camForward.xyz)), 1e-3);
}

// `expected` is where the current surface point was last frame.
bool historyConsistent(int2 q, GBuffer current, float3 expected, float tolerance) {
    if (!inViewport(q)) return false;
    GBuffer prev = decodeGBuffer(gGBufferPrev[q]);
    return prev.hit && dot(prev.normal, current.normal) > 0.9 &&
           abs(dot(prev.position - expected, current.normal)) < 0.08 && length(prev.position - expected) < tolerance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void temporal(uint3 tid: SV_DispatchThreadID) {
    int2 px = int2(tid.xy);
    if (!inViewport(px)) return;

    float3 color = gNoisy[px].rgb;
    float lum = luminance(color);
    // Half floats overflow at 65504: a bright pixel's squared luminance must not.
    float2 moments = float2(lum, min(lum * lum, 60000.0));
    GBuffer g = decodeGBuffer(gGBufferCur[px]);

    float3 historyColor = float3(0.0);
    float2 historyMoments = float2(0.0);
    float historyLength = 0.0;

    if (g.hit && fc.flags.w == 0) {
        // World-space size of one pixel, for the position tolerance.
        float pixelSize = 2.0 * length(fc.camUp.xyz) * viewDistanceScale(g.position) / float(fc.frame.w);
        float tolerance = 3.0 * pixelSize + 0.05;
        float3 expected = g.position;
        float2 prev = reprojectToPrevious(expected) - 0.5;
        int2 base = int2(floor(prev));
        float2 f = prev - float2(base);
        float weightSum = 0.0;
        for (int i = 0; i < 4; ++i) {
            int2 offset = int2(i & 1, i >> 1);
            int2 q = base + offset;
            float w = (offset.x == 1 ? f.x : 1.0 - f.x) * (offset.y == 1 ? f.y : 1.0 - f.y);
            if (w <= 0.0 || !historyConsistent(q, g, expected, tolerance)) continue;
            float4 h = gHistColorPrev[q];
            historyColor += h.rgb * w;
            historyLength += h.a * w;
            historyMoments += gHistMomentsPrev[q].xy * w;
            weightSum += w;
        }
        bool finite = !any(isnan(historyColor)) && !any(isinf(historyColor)) && !any(isnan(historyMoments)) &&
                      !any(isinf(historyMoments));
        if (weightSum > 0.01 && finite) {
            historyColor /= weightSum;
            historyMoments /= weightSum;
            historyLength /= weightSum;
        } else {
            historyLength = 0.0;
        }
    }

    float maxHistory = float(fc.flags.z);
    float histLen = min(floor(historyLength + 0.5) + 1.0, maxHistory);
    float alpha = 1.0 / histLen;
    float3 outColor = lerp(historyColor, color, alpha);
    float2 outMoments = lerp(historyMoments, moments, alpha);

    float variance;
    if (histLen >= 4.0) {
        variance = max(outMoments.y - outMoments.x * outMoments.x, 0.0);
    } else {
        // Too little history: estimate variance spatially from the noisy input.
        float2 m = float2(0.0);
        float count = 0.0;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x) {
                int2 q = px + int2(x, y);
                if (!inViewport(q)) continue;
                float l = luminance(gNoisy[q].rgb);
                m += float2(l, l * l);
                count += 1.0;
            }
        m /= count;
        variance = max(m.y - m.x * m.x, 0.0) * (4.0 / histLen);
    }
    // Variance of the accumulated mean, so converged pixels stop blurring.
    variance /= histLen;

    gHistColorCur[px] = float4(outColor, histLen);
    gHistMomentsCur[px] = float4(outMoments, 0.0, 0.0);
    gAtrousA[px] = float4(outColor, min(variance, 60000.0));
}

float4 loadAtrous(int2 p, bool fromA) {
    return fromA ? gAtrousA[p] : gAtrousB[p];
}

[shader("compute")]
[numthreads(8, 8, 1)]
void atrous(uint3 tid: SV_DispatchThreadID) {
    int2 px = int2(tid.xy);
    if (!inViewport(px)) return;
    bool fromA = (pass.iteration & 1) == 0;
    int step = 1 << pass.iteration;

    float4 center = loadAtrous(px, fromA);
    GBuffer g = decodeGBuffer(gGBufferCur[px]);
    float4 result = center;
    if (g.hit) {
        // Variance prefilter on the first iteration only; later iterations
        // already see filtered variance.
        float variance = center.a;
        if (pass.iteration == 0) {
            variance = 0.0;
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x) {
                    int2 q = clamp(px + int2(x, y), int2(0), int2(fc.frame.zw) - 1);
                    variance += loadAtrous(q, fromA).a * (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
                }
        }
        float lumCenter = luminance(center.rgb);
        float lumSigma = 4.0 * sqrt(max(variance, 0.0)) + 1e-4;

        const float kernel[2] = { 0.5, 0.25 };
        float3 colorSum = center.rgb * 0.25;
        float varianceSum = center.a * 0.0625;
        float weightSum = 0.25;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x) {
                if (x == 0 && y == 0) continue;
                int2 q = px + int2(x, y) * step;
                if (!inViewport(q)) continue;
                GBuffer gq = decodeGBuffer(gGBufferCur[q]);
                if (!gq.hit) continue;
                float4 tap = loadAtrous(q, fromA);
                float wNormal = dot(g.normal, gq.normal) > 0.9 ? 1.0 : 0.0;
                float wPlane = exp(-abs(dot(gq.position - g.position, g.normal)) / 0.05);
                float wLum = exp(-abs(luminance(tap.rgb) - lumCenter) / lumSigma);
                float w = kernel[abs(x)] * kernel[abs(y)] * wNormal * wPlane * wLum;
                colorSum += tap.rgb * w;
                varianceSum += tap.a * w * w;
                weightSum += w;
            }
        result = float4(colorSum / weightSum, varianceSum / (weightSum * weightSum));
    }

    if (fromA) gAtrousB[px] = result;
    else gAtrousA[px] = result;
    // Filtered colour after the first iteration becomes next frame's history.
    if (pass.iteration == 0) gHistColorCur[px] = float4(result.rgb, gHistColorCur[px].a);
}

// Camera depth range shared with src/streamline.cpp (kNear, kFar) and src/renderer.h (DepthNear, DepthFar).
static const float PERSPECTIVE_NEAR = 0.5;
static const float PERSPECTIVE_FAR = 20000.0;

// Remodulates albedo and writes the upscaler inputs at render resolution:
// exposed linear colour, depth and motion vectors.
[shader("compute")]
[numthreads(8, 8, 1)]
void composite(uint3 tid: SV_DispatchThreadID) {
    int2 px = int2(tid.xy);
    if (!inViewport(px)) return;
    float3 albedo = gAlbedo[px].rgb;
    float3 color;
    if (fc.flags.x == DENOISER_DLSS_RR) {
        color = gNoisy[px].rgb * albedo; // raw one-sample radiance; DLSS-RR does the rest
    } else if (fc.flags.x == DENOISER_SVGF) {
        float4 denoised = (ATROUS_ITERATIONS & 1) == 1 ? gAtrousB[px] : gAtrousA[px];
        color = denoised.rgb * albedo;
    } else {
        float4 accumulated = float4(gNoisy[px].rgb * albedo, 1.0);
        if (fc.frame.x > 0) {
            // Animated scene: cap the history weight so the average follows the motion.
            float4 history = gAccum[px];
            float window = fc.time.w;
            if (window > 0.0 && history.w > window - 1.0) history *= (window - 1.0) / history.w;
            accumulated += history;
        }
        gAccum[px] = accumulated;
        color = accumulated.rgb / accumulated.w;
    }
    color *= fc.sunColor.w;
    if (any(isnan(color)) || any(isinf(color))) color = float3(0.0); // never hand DLSS a non-finite pixel
    gColor[px] = float4(min(color, float3(1000.0)), 1.0);

    // The world point seen through this pixel's (jittered) sample: the hit, or a
    // point on the far plane for sky. Projecting it with both cameras gives
    // un-jittered motion, since the jitter cancels out.
    GBuffer g = decodeGBuffer(gGBufferCur[px]);
    float2 samplePixel = float2(px) + 0.5 + (fc.jitter.z > 0.5 ? fc.jitter.xy : float2(0.0));
    float3 position = g.position;
    float2 ndc = samplePixel / float2(fc.frame.zw) * 2.0 - 1.0;
    // Hardware-style depth (A + B / z), sky on the far plane.
    float3 axis = cameraAxis(fc.camRight.xyz, fc.camUp.xyz, fc.camForward.xyz);
    if (!g.hit) {
        float3 dir = fc.camForward.xyz + fc.camRight.xyz * ndc.x - fc.camUp.xyz * ndc.y;
        position = fc.camPos.xyz + dir * PERSPECTIVE_FAR; // the axis component of dir is 1
    }
    float z = max(dot(position - fc.camPos.xyz, axis), PERSPECTIVE_NEAR);
    float a = PERSPECTIVE_FAR / (PERSPECTIVE_FAR - PERSPECTIVE_NEAR);
    gDepth[px] = saturate(a - a * PERSPECTIVE_NEAR / z);
    // (the motion vectors: written by the path tracer, which knows the moving parts' own motion)
}

// Eye adaptation: the scene's mean log luminance over a 32 x 32 grid of the display-size colour
// (after exposure, before the tonemap), in one workgroup, into gMeter (sum, count; read back).
groupshared float2 meterSums[64];
[shader("compute")]
[numthreads(8, 8, 1)]
void meter(uint3 tid: SV_GroupThreadID) {
    uint i = tid.y * 8 + tid.x;
    float2 sum = float2(0.0);
    for (uint k = 0; k < 16; ++k) {
        uint cell = i * 16 + k; // 0..1023
        uint2 p = uint2((float2(cell % 32, cell / 32) + 0.5) / 32.0 * float2(fc.output.xy));
        float l = dot(gScaled[p].rgb, float3(0.2126, 0.7152, 0.0722));
        if (!(l >= 0.0) || isinf(l)) continue;
        sum += float2(log(max(l, 1e-4)), 1.0);
    }
    meterSums[i] = sum;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 32; s > 0; s >>= 1) {
        if (i < s) meterSums[i] += meterSums[i + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (i == 0) gMeter[0] = float4(meterSums[0], 0.0, 0.0); // (gMeter[1]: round the camera, the path trace's)
}

// ---------------------------------------------------------------- glare
// What a bright light does in an eye or a lens: the light above a threshold spreads round it (a
// sharp core and a long soft tail) and along a few lines (a star). At a quarter of the display
// size: the bright part (A); each line of the star blurred along itself (three passes, each step
// four times the last: B and S in turn), added; then the glow: Gaussian blurs, across then down,
// each level twice as wide as the last and blurring the one before (A, B), every level added. The
// encode pass adds the sum (gGlareSum, already weighted). Only what is seen spreads, so whatever
// covers a light covers its glare too.

uint2 glareSize() { return (uint2(fc.output.xy) + 3u) / 4u; }

// 0 A, 1 B, 2 the sum, 3 S.
float3 glareLoad(uint which, int2 p) {
    p = clamp(p, int2(0), int2(glareSize()) - 1);
    return which == 0 ? gGlareA[p].rgb : which == 1 ? gGlareB[p].rgb : which == 2 ? gGlareSum[p].rgb : gGlareS[p].rgb;
}

// Bilinear, at a position in texels (centres at +0.5).
float3 glareSample(uint which, float2 pos) {
    float2 q = pos - 0.5;
    int2 i = int2(floor(q));
    float2 f = q - floor(q);
    return lerp(lerp(glareLoad(which, i), glareLoad(which, i + int2(1, 0)), f.x),
                lerp(glareLoad(which, i + int2(0, 1)), glareLoad(which, i + int2(1, 1)), f.x), f.y);
}

void glareStore(uint which, uint2 p, float3 c) {
    if (which == 0) gGlareA[p] = float4(c, 1.0);
    else if (which == 1) gGlareB[p] = float4(c, 1.0);
    else gGlareS[p] = float4(c, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void glareDown(uint3 tid: SV_DispatchThreadID) {
    if (any(tid.xy >= glareSize())) return;
    float3 sum = float3(0.0);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) sum += max(gScaled[min(int2(tid.xy) * 4 + int2(x, y), int2(fc.output.xy) - 1)].rgb, 0.0);
    float3 c = sum / 16.0;
    // Above the threshold, eased in (no hard edge where it starts).
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float t = fc.glare.y;
    float over = l > t ? l - t : 0.0;
    over = over < t ? over * over / max(2.0 * t, 1e-4) : over - 0.5 * t;
    gGlareA[tid.xy] = float4(l > 0.0 ? min(c * (over / l), float3(1000.0)) : float3(0.0), 1.0);
    gGlareSum[tid.xy] = float4(0.0);
}

// A line of the star (pass.iteration = line * 3 + step): the bright part blurred along the line,
// both ways, each tap fainter (streak.y: how much is left one texel along).
[shader("compute")]
[numthreads(8, 8, 1)]
void glareStreak(uint3 tid: SV_DispatchThreadID) {
    if (any(tid.xy >= glareSize())) return;
    const uint lines = max(uint(fc.streak.z) / 2u, 1u);
    const uint line = pass.iteration / 3u, step = pass.iteration % 3u;
    const float angle = fc.streak.w + PI * float(line) / float(lines);
    const float2 dir = float2(cos(angle), sin(angle));
    const float spacing = pow(4.0, float(step)); // 1, 4, 16 texels
    const uint from = step == 0 ? 0u : step == 1 ? 1u : 3u, to = step == 1 ? 3u : 1u;
    const float2 p = float2(tid.xy) + 0.5;
    float3 c = glareLoad(from, int2(tid.xy));
    float weight = 1.0;
    for (int k = 1; k <= 4; ++k) {
        const float w = pow(saturate(fc.streak.y), spacing * float(k));
        c += w * (glareSample(from, p + dir * spacing * float(k)) + glareSample(from, p - dir * spacing * float(k)));
        weight += 2.0 * w;
    }
    c /= weight;
    glareStore(to, tid.xy, c);
    if (step == 2) gGlareSum[tid.xy] += float4(c * fc.streak.x, 0.0);
}

// The glow, one level (pass.iteration = level * 2 + down): a Gaussian blur across (A to B) or down
// (B to A, then added), sigma doubling every level.
[shader("compute")]
[numthreads(8, 8, 1)]
void glareBlur(uint3 tid: SV_DispatchThreadID) {
    if (any(tid.xy >= glareSize())) return;
    const uint level = pass.iteration / 2u;
    const bool down = (pass.iteration % 2u) == 1u;
    const float sigma = pow(2.0, float(level));
    const float2 dir = down ? float2(0.0, 1.0) : float2(1.0, 0.0);
    const float2 p = float2(tid.xy) + 0.5;
    const uint from = down ? 1u : 0u;
    float3 c = float3(0.0);
    float weight = 0.0;
    for (int k = -6; k <= 6; ++k) {
        const float x = 0.5 * sigma * float(k); // +-3 sigma
        const float w = exp(-0.5 * (x / sigma) * (x / sigma));
        c += w * glareSample(from, p + dir * x);
        weight += w;
    }
    c /= weight;
    if (down) {
        gGlareA[tid.xy] = float4(c, 1.0);
        gGlareSum[tid.xy] += float4(c * fc.glare.x / max(fc.glare.z, 1.0), 0.0);
    } else {
        gGlareB[tid.xy] = float4(c, 1.0);
    }
}

// Motion blur, per pixel (fc.motionBlur): the colour averaged along the pixel's motion over the
// frame (its motion vector, at render size, scaled to the display), times the track's share or the
// podracers' (the G-buffer's), centred on it. Only the samples of the same kind (pod or not) count,
// so a pod does not smear over the track behind it, nor the track over a pod.
float3 motionBlurred(int2 px, float3 scene) {
    if (fc.motionBlur.x <= 0.0 && fc.motionBlur.y <= 0.0) return scene;
    const float2 toRender = float2(fc.frame.zw) / float2(fc.output.xy);
    const int2 last = int2(fc.frame.zw) - 1;
    const int2 rp = min(int2((float2(px) + 0.5) * toRender), last);
    const bool pod = decodeGBuffer(gGBufferCur[rp]).pod;
    const float share = pod ? fc.motionBlur.y : fc.motionBlur.x;
    if (share <= 0.0) return scene;
    float2 motion = gMotion[rp] / toRender * share; // display pixels
    const float longest = fc.motionBlur.w * float(fc.output.x);
    const float length0 = length(motion);
    if (length0 < 0.5) return scene;
    if (length0 > longest) motion *= longest / length0;
    const int n = clamp(int(fc.motionBlur.z), 2, 32);
    float3 sum = scene;
    float count = 1.0;
    for (int i = 0; i < n; ++i) {
        const float t = (float(i) + 0.5) / float(n) - 0.5;
        const int2 p = clamp(int2(float2(px) + 0.5 + motion * t), int2(0), int2(fc.output.xy) - 1);
        const int2 q = min(int2((float2(p) + 0.5) * toRender), last);
        if (decodeGBuffer(gGBufferCur[q]).pod != pod) continue;
        sum += gScaled[p].rgb;
        count += 1.0;
    }
    return sum / count;
}

// Display resolution: tonemap + encode the (upscaled) colour.
[shader("compute")]
[numthreads(8, 8, 1)]
void encode(uint3 tid: SV_DispatchThreadID) {
    if (tid.x >= fc.output.x || tid.y >= fc.output.y) return;
    float3 scene = gScaled[tid.xy].rgb;
    scene = motionBlurred(int2(tid.xy), scene);
    const float3 glare = (fc.glare.x > 0.0 && fc.glare.z > 0.0) || fc.streak.x > 0.0 ? glareSample(2, (float2(tid.xy) + 0.5) / 4.0) : float3(0.0);
    float4 ui = fc.view.y != 0 ? gUi[tid.xy] : float4(0.0);
    const uint classicBits = uint(fc.classic.w + 0.5);
    if ((classicBits & 2u) != 0u) gClassicOut[tid.xy] = float4(encodeClassic(gClassic[tid.xy].rgb, float4(0.0)), 1.0);
    if ((classicBits & 1u) != 0u && fc.classic.x > 0.0) {
        // The comparison: the classic picture on its side of the wipe, a dark line between.
        const float width = float(fc.output.x), x = float(tid.x) + 0.5;
        const float edge = fc.classic.y > 0.5 ? fc.classic.x * width : (1.0 - fc.classic.x) * width;
        const bool classicSide = fc.classic.y > 0.5 ? x < edge : x >= edge;
        if (fc.classic.z > 0.0 && fc.classic.x < 1.0 && abs(x - edge) < fc.classic.z * 0.5) {
            gOutput[tid.xy] = float4(encodeClassic(float3(0.0), ui), 1.0);
            gHudless[tid.xy] = float4(encodeClassic(float3(0.0), float4(0.0)), 1.0);
            return;
        }
        if (classicSide) {
            const float3 c = gClassic[tid.xy].rgb;
            gOutput[tid.xy] = float4(encodeClassic(c, ui), 1.0);
            gHudless[tid.xy] = float4(encodeClassic(c, float4(0.0)), 1.0);
            return;
        }
    }
    gOutput[tid.xy] = float4(encodeForDisplay(scene, ui, glare), 1.0);
    gHudless[tid.xy] = float4(encodeForDisplay(scene, float4(0.0), glare), 1.0);
}
