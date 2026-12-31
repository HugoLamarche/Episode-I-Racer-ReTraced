#include "streamline.h"

#include <windows.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_d.h>
#include <sl_dlss_g.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

const sl::ViewportHandle kViewport{0}; // the desktop view (frame generation only ever runs on it)
sl::ViewportHandle viewport(uint32_t view) { return sl::ViewportHandle(view); }

sl::FrameToken& token(void* p) { return *static_cast<sl::FrameToken*>(p); }

void logMessage(sl::LogType type, const char* message) {
    if (type == sl::LogType::eError || type == sl::LogType::eWarn) std::printf("[Streamline] %s", message);
}

std::wstring exeDirectory() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path);
    return s.substr(0, s.find_last_of(L"\\/"));
}

sl::DLSSMode toSlMode(Streamline::UpscaleMode mode) {
    switch (mode) {
    case Streamline::UpscaleMode::DLAA: return sl::DLSSMode::eDLAA;
    case Streamline::UpscaleMode::Quality: return sl::DLSSMode::eMaxQuality;
    case Streamline::UpscaleMode::Balanced: return sl::DLSSMode::eBalanced;
    case Streamline::UpscaleMode::Performance: return sl::DLSSMode::eMaxPerformance;
    case Streamline::UpscaleMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
    default: return sl::DLSSMode::eOff;
    }
}

sl::float3 vec3(const float v[3]) { return sl::float3(v[0], v[1], v[2]); }
float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Row-vector convention (v * M) as Streamline expects. View space: x = right, y = up,
// z = forward. Clip z / w = (A z + B) / z, 0 at the near plane and 1 at the far plane.
// Keep the range in sync with PERSPECTIVE_* in shaders/denoise.slang.
constexpr float kNear = 0.5f;
constexpr float kFar = 20000.0f;

sl::float4x4 worldToView(const Streamline::CameraState& c) {
    sl::float4x4 m;
    m[0] = sl::float4(c.right[0], c.up[0], c.forward[0], 0.0f);
    m[1] = sl::float4(c.right[1], c.up[1], c.forward[1], 0.0f);
    m[2] = sl::float4(c.right[2], c.up[2], c.forward[2], 0.0f);
    m[3] = sl::float4(-dot3(c.pos, c.right), -dot3(c.pos, c.up), -dot3(c.pos, c.forward), 1.0f);
    return m;
}

sl::float4x4 viewToClip(const Streamline::CameraState& c) {
    sl::float4x4 m;
    // Asymmetric frustum: clip.x = (x - cx z) / hx with w = z.
    const float a = kFar / (kFar - kNear), b = -kNear * a;
    m[0] = sl::float4(1.0f / c.tanHalf[0], 0.0f, 0.0f, 0.0f);
    m[1] = sl::float4(0.0f, 1.0f / c.tanHalf[1], 0.0f, 0.0f);
    m[2] = sl::float4(-c.tanCenter[0] / c.tanHalf[0], -c.tanCenter[1] / c.tanHalf[1], a, 1.0f);
    m[3] = sl::float4(0.0f, 0.0f, b, 0.0f);
    return m;
}

sl::Resource toResource(const Streamline::Image& image) {
    sl::Resource r(sl::ResourceType::eTex2d, image.image, nullptr, image.view, VK_IMAGE_LAYOUT_GENERAL);
    r.width = image.width;
    r.height = image.height;
    r.nativeFormat = uint32_t(image.format);
    r.mipLevels = 1;
    r.arrayLayers = 1;
    r.flags = 0;
    r.usage = uint32_t(image.usage);
    return r;
}

} // namespace

const char* Streamline::upscaleModeName(UpscaleMode mode) {
    static const char* names[] = {"off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
    return names[int(mode)];
}

bool Streamline::init(bool presenting) {
    std::wstring dir = exeDirectory();
    std::wstring interposer = dir + L"\\sl.interposer.dll";
    if (GetFileAttributesW(interposer.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::printf("Streamline: sl.interposer.dll not found next to the executable, DLSS disabled\n");
        return false;
    }
    // Loading it ourselves also resolves the delay-loaded sl* imports to this module.
    HMODULE module = LoadLibraryW(interposer.c_str());
    if (!module) {
        std::printf("Streamline: failed to load sl.interposer.dll (%lu)\n", GetLastError());
        return false;
    }
    module_ = module;

    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eDefault;
    pref.logMessageCallback = logMessage;
    const wchar_t* pluginPaths[] = {dir.c_str()};
    pref.pathsToPlugins = pluginPaths;
    pref.numPathsToPlugins = 1;
    const sl::Feature features[] = {sl::kFeatureDLSS, sl::kFeatureDLSS_RR, sl::kFeatureDLSS_G, sl::kFeatureReflex,
                                    sl::kFeaturePCL};
    latency_ = presenting;
    frameGenLoaded_ = presenting;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = presenting ? uint32_t(std::size(features)) : 2u; // (DLSS and DLSS-RR alone)
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = "0.1";
    pref.projectId = "5c1f2a7e-8b3d-4e6a-9f21-7d4c3b2a1e90";
    pref.renderAPI = sl::RenderAPI::eVulkan;
    // No over-the-air downloads: ship exactly the DLSS binaries we were built with.
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    sl::Result result = slInit(pref);
    if (result != sl::Result::eOk) {
        std::printf("Streamline: slInit failed (%d), DLSS disabled\n", int(result));
        return false;
    }
    instanceProcAddr_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    active_ = instanceProcAddr_ != nullptr;
    return active_;
}

void Streamline::shutdown() {
    if (active_) slShutdown();
    active_ = false;
}

void Streamline::onDeviceCreated(VkPhysicalDevice physicalDevice) {
    if (!active_) return;
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = physicalDevice;
    dlssSupported_ = slIsFeatureSupported(sl::kFeatureDLSS, adapter) == sl::Result::eOk;
    rrSupported_ = slIsFeatureSupported(sl::kFeatureDLSS_RR, adapter) == sl::Result::eOk;
    sl::Result fgResult = latency_ ? slIsFeatureSupported(sl::kFeatureDLSS_G, adapter) : sl::Result::eErrorFeatureMissing;
    frameGenSupported_ = fgResult == sl::Result::eOk;
    std::printf("Streamline: DLSS Super Resolution %s, Ray Reconstruction %s, Frame Generation %s",
                dlssSupported_ ? "supported" : "unsupported", rrSupported_ ? "supported" : "unsupported",
                frameGenSupported_ ? "supported" : "unsupported");
    if (!frameGenSupported_) std::printf(" (result %d)", int(fgResult));
    std::printf("\n");

    if (latency_) {
        sl::ReflexOptions reflex{};
        reflex.mode = sl::ReflexMode::eLowLatency;
        slReflexSetOptions(reflex);
    }
}

void Streamline::beginFrame(bool sleep) {
    if (!active_) return;
    sl::FrameToken* frame = nullptr;
    slGetNewFrameToken(frame);
    frameToken_ = frame;
    if (!latency_) return;
    if (sleep) slReflexSleep(*frame);
    slPCLSetMarker(sl::PCLMarker::eSimulationStart, *frame);
    // Simulation is trivial (camera + input); end it right away.
    slPCLSetMarker(sl::PCLMarker::eSimulationEnd, *frame);
}

void Streamline::markRenderSubmit(bool start) {
    if (!active_ || !frameToken_ || !latency_) return;
    slPCLSetMarker(start ? sl::PCLMarker::eRenderSubmitStart : sl::PCLMarker::eRenderSubmitEnd, token(frameToken_));
}

void Streamline::markPresent(bool start) {
    if (!active_ || !frameToken_ || !latency_) return;
    slPCLSetMarker(start ? sl::PCLMarker::ePresentStart : sl::PCLMarker::ePresentEnd, token(frameToken_));
}

void Streamline::setConstants(uint32_t viewIndex, const CameraState& current, const CameraState& previous, float jitterX,
                              float jitterY, uint32_t renderWidth, uint32_t renderHeight, bool reset) {
    if (!active_ || !frameToken_) return;
    sl::Constants c{};
    sl::float4x4 view = worldToView(current), proj = viewToClip(current);
    sl::float4x4 prevView = worldToView(previous), prevProj = viewToClip(previous);
    sl::float4x4 viewInverse, projInverse;
    sl::matrixFullInvert(viewInverse, view);
    std::memcpy(worldToView_[viewIndex], &view, sizeof(worldToView_[viewIndex]));
    std::memcpy(viewToWorld_[viewIndex], &viewInverse, sizeof(viewToWorld_[viewIndex]));
    sl::matrixFullInvert(projInverse, proj);
    c.cameraViewToClip = proj;
    c.clipToCameraView = projInverse;
    // clipToPrevClip = clipToView * viewToWorld * worldToPrevView * prevViewToClip
    sl::float4x4 clipToWorld, clipToPrevView;
    sl::matrixMul(clipToWorld, projInverse, viewInverse);
    sl::matrixMul(clipToPrevView, clipToWorld, prevView);
    sl::matrixMul(c.clipToPrevClip, clipToPrevView, prevProj);
    sl::matrixFullInvert(c.prevClipToClip, c.clipToPrevClip);
    c.jitterOffset = sl::float2(jitterX, jitterY);
    c.mvecScale = sl::float2(1.0f / float(renderWidth), 1.0f / float(renderHeight)); // motion is in render pixels
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    c.cameraPos = vec3(current.pos);
    c.cameraUp = vec3(current.up);
    c.cameraRight = vec3(current.right);
    c.cameraFwd = vec3(current.forward);
    c.cameraNear = kNear;
    c.cameraFar = kFar;
    c.cameraFOV = std::atan(current.tanCenter[1] + current.tanHalf[1]) - std::atan(current.tanCenter[1] - current.tanHalf[1]);
    c.cameraAspectRatio = current.tanHalf[0] / current.tanHalf[1];
    c.motionVectorsInvalidValue = 0.0f;
    c.depthInverted = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    slSetConstants(c, token(frameToken_), viewport(viewIndex));
}

namespace {

sl::DLSSDOptions rayReconstructionOptions(Streamline::UpscaleMode mode, uint32_t outputWidth, uint32_t outputHeight) {
    sl::DLSSDOptions options{};
    options.mode = toSlMode(mode);
    options.outputWidth = outputWidth;
    options.outputHeight = outputHeight;
    options.colorBuffersHDR = sl::Boolean::eTrue;
    options.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::ePacked; // roughness in normal.w
    // Latest transformer Ray Reconstruction model in every mode.
    options.dlaaPreset = sl::DLSSDPreset::ePresetF;
    options.qualityPreset = sl::DLSSDPreset::ePresetF;
    options.balancedPreset = sl::DLSSDPreset::ePresetF;
    options.performancePreset = sl::DLSSDPreset::ePresetF;
    options.ultraPerformancePreset = sl::DLSSDPreset::ePresetF;
    return options;
}

} // namespace

bool Streamline::configureUpscaler(uint32_t view, UpscaleMode mode, bool rayReconstruction, uint32_t outputWidth,
                                   uint32_t outputHeight, uint32_t& renderWidth, uint32_t& renderHeight) {
    const sl::ViewportHandle kViewport = viewport(view);
    renderWidth = outputWidth;
    renderHeight = outputHeight;
    upscaleMode_ = UpscaleMode::Off;
    rrActive_ = false;
    if (!active_) return false;

    if (rayReconstruction && rrSupported_) {
        if (mode == UpscaleMode::Off) mode = UpscaleMode::DLAA; // RR always denoises
        sl::DLSSDOptions options = rayReconstructionOptions(mode, outputWidth, outputHeight);
        sl::DLSSDOptimalSettings settings{};
        if (slDLSSDGetOptimalSettings(options, settings) != sl::Result::eOk) return false;
        renderWidth = settings.optimalRenderWidth;
        renderHeight = settings.optimalRenderHeight;
        if (slDLSSDSetOptions(kViewport, options) != sl::Result::eOk) return false;
        // Make sure plain DLSS SR is not also running.
        sl::DLSSOptions off{};
        off.mode = sl::DLSSMode::eOff;
        if (dlssSupported_) slDLSSSetOptions(kViewport, off);
        upscaleMode_ = mode;
        rrActive_ = true;
        outputSize_[view][0] = outputWidth;
        outputSize_[view][1] = outputHeight;
        return true;
    }
    if (!dlssSupported_) return false;
    if (rrSupported_) {
        sl::DLSSDOptions off{};
        off.mode = sl::DLSSMode::eOff;
        slDLSSDSetOptions(kViewport, off);
    }

    sl::DLSSOptions options{};
    options.mode = toSlMode(mode);
    options.outputWidth = outputWidth;
    options.outputHeight = outputHeight;
    options.colorBuffersHDR = sl::Boolean::eTrue;
    options.useAutoExposure = sl::Boolean::eFalse;
    // DLSS 4.5 second-generation transformer models: M for every mode except
    // Ultra Performance, which uses L.
    options.dlaaPreset = sl::DLSSPreset::ePresetM;
    options.qualityPreset = sl::DLSSPreset::ePresetM;
    options.balancedPreset = sl::DLSSPreset::ePresetM;
    options.performancePreset = sl::DLSSPreset::ePresetM;
    options.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
    if (mode != UpscaleMode::Off) {
        sl::DLSSOptimalSettings settings{};
        if (slDLSSGetOptimalSettings(options, settings) != sl::Result::eOk) return false;
        renderWidth = settings.optimalRenderWidth;
        renderHeight = settings.optimalRenderHeight;
    }
    if (slDLSSSetOptions(kViewport, options) != sl::Result::eOk) return false;
    upscaleMode_ = mode;
    outputSize_[view][0] = outputWidth;
    outputSize_[view][1] = outputHeight;
    return mode != UpscaleMode::Off;
}

void Streamline::releaseView(uint32_t view) {
    if (!active_) return;
    if (rrSupported_) {
        sl::DLSSDOptions off{};
        off.mode = sl::DLSSMode::eOff;
        slDLSSDSetOptions(viewport(view), off);
        slFreeResources(sl::kFeatureDLSS_RR, viewport(view));
    }
    if (dlssSupported_) {
        sl::DLSSOptions off{};
        off.mode = sl::DLSSMode::eOff;
        slDLSSSetOptions(viewport(view), off);
        slFreeResources(sl::kFeatureDLSS, viewport(view));
    }
}

bool Streamline::evaluateDlss(uint32_t view, VkCommandBuffer cmd, const Image& colorIn, const Image& colorOut,
                              const Image& depth, const Image& motion) {
    const sl::ViewportHandle kViewport = viewport(view);
    if (!active_ || !frameToken_ || upscaleMode_ == UpscaleMode::Off) return false;
    sl::Resource resources[4] = {toResource(colorIn), toResource(colorOut), toResource(depth), toResource(motion)};
    sl::ResourceTag tags[4] = {
        sl::ResourceTag(&resources[0], sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[1], sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[2], sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[3], sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate),
    };
    const sl::BaseStructure* inputs[] = {&kViewport, &tags[0], &tags[1], &tags[2], &tags[3]};
    sl::Result result = slEvaluateFeature(sl::kFeatureDLSS, token(frameToken_), inputs, uint32_t(std::size(inputs)),
                                          reinterpret_cast<sl::CommandBuffer*>(cmd));
    return result == sl::Result::eOk;
}

bool Streamline::evaluateRayReconstruction(uint32_t view, VkCommandBuffer cmd, const Image& colorIn,
                                           const Image& colorOut, const Image& depth, const Image& motion,
                                           const RayReconstructionInputs& guides) {
    if (!active_ || !frameToken_ || !rrActive_) return false;
    const sl::ViewportHandle kViewport = viewport(view);
    // The camera matrices are per-frame options (used with the specular hit distance).
    sl::DLSSDOptions options = rayReconstructionOptions(upscaleMode_, outputSize_[view][0], outputSize_[view][1]);
    std::memcpy(&options.worldToCameraView, worldToView_[view], sizeof(worldToView_[view]));
    std::memcpy(&options.cameraViewToWorld, viewToWorld_[view], sizeof(viewToWorld_[view]));
    slDLSSDSetOptions(kViewport, options);

    sl::Resource resources[8] = {
        toResource(colorIn),
        toResource(colorOut),
        toResource(depth),
        toResource(motion),
        toResource(guides.diffuseAlbedo),
        toResource(guides.specularAlbedo),
        toResource(guides.normalRoughness),
        toResource(guides.specularHitDistance),
    };
    const sl::BufferType types[8] = {
        sl::kBufferTypeScalingInputColor, sl::kBufferTypeScalingOutputColor, sl::kBufferTypeDepth,
        sl::kBufferTypeMotionVectors,     sl::kBufferTypeAlbedo,              sl::kBufferTypeSpecularAlbedo,
        sl::kBufferTypeNormalRoughness,   sl::kBufferTypeSpecularHitDistance,
    };
    sl::ResourceTag tags[8] = {
        sl::ResourceTag(&resources[0], types[0], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[1], types[1], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[2], types[2], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[3], types[3], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[4], types[4], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[5], types[5], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[6], types[6], sl::ResourceLifecycle::eValidUntilEvaluate),
        sl::ResourceTag(&resources[7], types[7], sl::ResourceLifecycle::eValidUntilEvaluate),
    };
    const sl::BaseStructure* inputs[] = {&kViewport, &tags[0], &tags[1], &tags[2], &tags[3],
                                         &tags[4],   &tags[5], &tags[6], &tags[7]};
    sl::Result result = slEvaluateFeature(sl::kFeatureDLSS_RR, token(frameToken_), inputs,
                                          uint32_t(std::size(inputs)), reinterpret_cast<sl::CommandBuffer*>(cmd));
    return result == sl::Result::eOk;
}

void Streamline::tagFrameGen(VkCommandBuffer cmd, const Image& depth, const Image& motion, const Image& hudless,
                             const Image& ui) {
    if (!active_ || !frameToken_ || !frameGenEnabled_) return;
    sl::Resource resources[4] = {toResource(depth), toResource(motion), toResource(hudless), toResource(ui)};
    // These images are rewritten next frame, possibly before FG runs at present: let SL copy them.
    sl::ResourceTag tags[4] = {
        sl::ResourceTag(&resources[0], sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow),
        sl::ResourceTag(&resources[1], sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow),
        sl::ResourceTag(&resources[2], sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow),
        sl::ResourceTag(&resources[3], sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eOnlyValidNow),
    };
    slSetTagForFrame(token(frameToken_), kViewport, tags, 4, reinterpret_cast<sl::CommandBuffer*>(cmd));
}

void Streamline::setFrameGenLoaded(bool loaded) {
    if (!active_ || !frameGenSupported_ || loaded == frameGenLoaded_) return;
    if (slSetFeatureLoaded(sl::kFeatureDLSS_G, loaded) == sl::Result::eOk) frameGenLoaded_ = loaded;
    if (!frameGenLoaded_) frameGenEnabled_ = false;
}

void Streamline::setFrameGen(bool enabled) {
    if (!active_ || !frameGenSupported_ || !frameGenLoaded_) {
        frameGenEnabled_ = false;
        return;
    }
    sl::DLSSGOptions options{};
    options.mode = enabled ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    options.numFramesToGenerate = 1;
    options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    if (slDLSSGSetOptions(kViewport, options) == sl::Result::eOk) frameGenEnabled_ = enabled;
}

uint32_t Streamline::presentedFramesPerRender() const {
    if (!active_ || !frameGenEnabled_) return 1;
    sl::DLSSGState state{};
    if (slDLSSGGetState(kViewport, state, nullptr) != sl::Result::eOk) return 1;
    return state.numFramesActuallyPresented > 0 ? state.numFramesActuallyPresented : 1;
}
