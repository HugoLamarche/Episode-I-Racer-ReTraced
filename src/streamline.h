#pragma once

#include <volk.h>

#include <cstdint>

// Thin wrapper around NVIDIA Streamline: DLSS Super Resolution (DLSS 4.5
// models), DLSS Frame Generation, and Reflex/PCL markers that FG requires.
//
// Streamline sits between the app and the Vulkan loader: volk and vk-bootstrap
// fetch every function through Streamline's vkGetInstanceProcAddr, so SL can
// add the queues/extensions it needs at device creation and intercept the
// swapchain and present calls for frame generation. When sl.interposer.dll is
// missing (it is delay-loaded) or SL fails to start, everything falls back to
// the plain Vulkan loader and the DLSS features report unsupported.
class Streamline {
public:
    enum class UpscaleMode { Off, DLAA, Quality, Balanced, Performance, UltraPerformance, Count };

    // Call before any Vulkan function.
    // presenting: EP1ReTraced presents its frames (else, inside the game, frame generation, Reflex and PCL
    // are neither loaded nor marked: they live on presents).
    bool init(bool presenting = true);
    void shutdown();
    bool active() const { return active_; }
    // Loader entry point to hand to volk / vk-bootstrap; nullptr when SL is inactive.
    PFN_vkGetInstanceProcAddr instanceProcAddr() const { return instanceProcAddr_; }

    // Call once the Vulkan device exists: checks feature support, enables Reflex.
    void onDeviceCreated(VkPhysicalDevice physicalDevice);
    bool dlssSupported() const { return dlssSupported_; }
    bool frameGenSupported() const { return frameGenSupported_; }

    // Per frame, in order: beginFrame (Reflex sleep + simulation markers), then the
    // renderer calls setConstants / evaluateDlss / tagFrameGen while recording, and
    // the submit/present markers around vkQueueSubmit2 / vkQueuePresentKHR.
    // sleep = false skips the Reflex sleep.
    void beginFrame(bool sleep = true);
    void markRenderSubmit(bool start);
    void markPresent(bool start);

    // Each view is its own DLSS viewport with its own history (EP1ReTraced has one).
    static constexpr uint32_t MaxViews = 2;

    struct CameraState {
        float pos[3], right[3], up[3], forward[3]; // world space, unit vectors
        float tanCenter[2], tanHalf[2];           // frustum centre and half extent as view-plane tangents (x, y)
    };
    // Camera constants for DLSS/FG. jitter is in render pixels.
    void setConstants(uint32_t view, const CameraState& current, const CameraState& previous, float jitterX,
                      float jitterY, uint32_t renderWidth, uint32_t renderHeight, bool reset);

    // Chooses the render resolution for an upscale mode and output size. With
    // rayReconstruction, DLSS-RR (denoise + upscale) is configured instead of DLSS SR,
    // and mode Off becomes DLAA (RR always runs). Returns false (render == output)
    // when the requested DLSS feature is off or unavailable.
    bool configureUpscaler(uint32_t view, UpscaleMode mode, bool rayReconstruction, uint32_t outputWidth,
                           uint32_t outputHeight, uint32_t& renderWidth, uint32_t& renderHeight);
    // Turns DLSS off for a view that is no longer rendered and frees its resources.
    void releaseView(uint32_t view);
    bool rayReconstructionSupported() const { return rrSupported_; }
    bool rayReconstructionActive() const { return rrActive_; }
    // Mode actually running (RR turns a requested Off into DLAA).
    UpscaleMode activeUpscaleMode() const { return upscaleMode_; }

    struct Image {
        VkImage image;
        VkImageView view;
        VkFormat format;
        uint32_t width, height;
        VkImageUsageFlags usage;
    };
    // Records DLSS into cmd. All images must be in VK_IMAGE_LAYOUT_GENERAL. The caller
    // must re-bind its pipeline and descriptor sets afterwards.
    bool evaluateDlss(uint32_t view, VkCommandBuffer cmd, const Image& colorIn, const Image& colorOut,
                      const Image& depth, const Image& motion);

    // DLSS Ray Reconstruction inputs beyond the DLSS SR ones (all render size).
    struct RayReconstructionInputs {
        Image diffuseAlbedo, specularAlbedo, normalRoughness, specularHitDistance;
    };
    // Records DLSS-RR into cmd: noisy colorIn -> denoised, upscaled colorOut.
    bool evaluateRayReconstruction(uint32_t view, VkCommandBuffer cmd, const Image& colorIn, const Image& colorOut,
                                   const Image& depth, const Image& motion, const RayReconstructionInputs& guides);

    // Frame generation inputs for the current frame (copied by SL): depth, motion vectors,
    // the final image without UI (backbuffer format) and the UI layer (premultiplied RGBA),
    // so generated frames interpolate the scene and redraw the UI on top.
    void tagFrameGen(VkCommandBuffer cmd, const Image& depth, const Image& motion, const Image& hudless,
                     const Image& ui);
    // Loads/unloads the FG plugin. Only while it is loaded does SL wrap the swapchain
    // (with an off-screen copy and a pacing queue), so unload it when FG is off. Call
    // with no swapchain alive, i.e. right before (re)creating it.
    void setFrameGenLoaded(bool loaded);
    // Turns interpolation on/off; FG must be loaded. Must be off while the swapchain is recreated.
    void setFrameGen(bool enabled);
    bool frameGenEnabled() const { return frameGenEnabled_; }
    bool frameGenLoaded() const { return active_ && frameGenSupported_ && frameGenLoaded_; }
    // Frames presented per rendered frame (1 when FG is off), from the FG state.
    uint32_t presentedFramesPerRender() const;

    static const char* upscaleModeName(UpscaleMode mode);

private:
    bool active_ = false;
    bool latency_ = true; // Reflex and PCL loaded (presenting)
    bool dlssSupported_ = false;
    bool frameGenSupported_ = false;
    bool rrSupported_ = false;
    bool rrActive_ = false;
    float worldToView_[MaxViews][16]{}; // current camera per view, row-major, for DLSS-RR options
    float viewToWorld_[MaxViews][16]{};
    bool frameGenEnabled_ = false;
    bool frameGenLoaded_ = true; // slInit loads every requested feature
    UpscaleMode upscaleMode_ = UpscaleMode::Off;
    uint32_t outputSize_[MaxViews][2]{};
    void* module_ = nullptr;
    PFN_vkGetInstanceProcAddr instanceProcAddr_ = nullptr;
    void* frameToken_ = nullptr; // sl::FrameToken*
};
