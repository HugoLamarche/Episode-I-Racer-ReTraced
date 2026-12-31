#pragma once

#include "gpu.h"
#include "mesh_scene.h"
#include "streamline.h"

#include <array>
#include <tuple>
#include <vector>
#include <functional>
#include <map>
#include <string>

// Matches FrameConstants in shaders/common.slang (std140: all 16-byte vectors).
struct FrameConstants {
    float camPos[4];
    float camRight[4];
    float camUp[4];
    float camForward[4];
    float prevCamPos[4];   // filled by the renderer
    float prevCamRight[4]; // filled by the renderer
    float prevCamUp[4];    // filled by the renderer
    float sunDir[4];
    float sunColor[4];
    float display[4];
    float time[4];         // x = time (s), w = accumulation window
    uint32_t frame[4];     // x = accumulated frames, y = max bounces, zw = size (filled)
    uint32_t flags[4];     // x = denoiser on, y/z/w filled by the renderer
    float jitter[4];       // xyz filled by the renderer (DLSS sub-pixel jitter)
    uint32_t output[4];    // filled by the renderer (display size)
    float sky[4];          // xyz = true sun direction (scattering), w = time in seconds (clouds)
    float skyParams[4];    // xyz = solar irradiance above the atmosphere, w = cloud coverage
    float clouds[4];       // x = 1 / cloud size, yz = wind drift so far (scene units), w = shadow strength
    float prevCamForward[4]; // filled by the renderer
    uint32_t view[4];      // y = blend the UI layer, z unused, w = view index (all filled)
    uint32_t mesh[4];      // filled by the renderer: mesh scene instance, opaque triangle count,
                           // its sky table's width and height (0 = none)
    uint32_t meshLights[4]; // filled by the renderer: its glowing triangles, total weight (float bits),
                            // the moving ones (placed groups), their total weight
    float meshLook[4];     // x = baked vertex colour tint (0..1), y = albedo scale, z = its sky's brightness (0 black)
                           // (0 = the physical sky), w = the physical sun's strength under its sky
    float sun2Dir[4];      // a second sun (Tatooine's): xyz towards it, w = cos(angular radius)
    float sun2Color[4];    // rgb = its irradiance relative to the first's, w = the chance a sample picks it (0 = none)
    float sunLook[4];      // x = 1: the suns' disks not seen straight from the camera (still lighting, in reflections)
    float fog[4];          // height fog: rgb its colour (linear, the light it scatters), w its density at fogShape.y
                           // (per scene unit; 0 = none)
    float fogShape[4];     // x = how fast it thins with height (1 / scene units), y = its ground level (scene y),
                           // z = the sun's strength in it (light shafts), w = the share scattered forwards (towards the sun)
    float fogGlow[4];      // rgb = the light the fog gives off itself (a cave's hot haze; 0 = none), w = how much the baked
                           // vertex colours' hue alone tints the albedo (0..1)
    // Heat haze behind the pods' engines: hot air bends the camera's rays (the scene behind
    // ripples and blurs). heat: x = how many sources, y = the bend (radians at full strength),
    // z = the ripples' speed, w = the blur (part of the bend that is random). Each source a
    // capsule: heatA xyz one end, w its radius; heatB xyz the other end, w its strength.
    float heat[4];
    float heatA[16][4];
    float heatB[16][4];
    // The bright light's glare (see glareDown in denoise.slang): x strength (0 = none), y threshold
    // (exposed scene units: 1 = paper white), z levels (its size), w the least of the sun's disk
    // the height fog lets through (a hazy sky still shows the sun).
    float glare[4];
    // Its star (glareStreak): x strength (0 = none), y what is left one quarter-size texel along
    // (the length), z points (2 per line), w angle (radians).
    float streak[4];
    // The game's sky's moving pieces (MeshScene::skyPieces), 3 rows each: from where each is now
    // back to where it is at rest (MeshScene::skyPieceMotion).
    float skyPieces[12][4];
    // The materials' maps scaled at shading: x roughness, y metallic, z emission; w = what the
    // picture shows (0 the path traced one, else one map: MaterialView).
    float materialLook[4] = {1.0f, 1.0f, 1.0f, 0.0f};
    // Scalability: x = relief (0 flat, 1 normal maps only, 2 parallax on what the camera sees, 3
    // parallax everywhere), y = parallax's most steps.
    uint32_t quality[4] = {3, 16, 0, 0};
    // Motion blur per pixel, along its motion: x the track's, y the podracers' (shares of a frame's
    // motion), z samples, w the longest (a share of the picture's width).
    float motionBlur[4] = {0.0f, 0.0f, 12.0f, 0.05f};
    // The skinned group's last frame vertices (its own motion, for the motion vectors): x its group
    // (0 = none), y its first vertex, z how many, w where the last frame's start in the vertices.
    uint32_t skinMotion[4] = {0, 0, 0, 0};
    // The track's placed lights (point lights, the looks' lightN): x how many (up to 64). Each: levelLightPos xyz
    // where (scene), w its radius (negative: its bulb seen); levelLightColor rgb its intensity (irradiance at 1
    // scene unit), w its range (scene units: its light smoothly gone there).
    float levelLights[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float levelLightPos[64][4] = {};
    float levelLightColor[64][4] = {};
    // The pod's headlights: the last levelLightSpot[0].w of the lights are spots, the way each shines in its xyz.
    float levelLightSpot[2][4] = {};
    // The classic picture (the game's look, drawn here where its own picture is not to be had: EP1ReTraced on its own, a
    // replay, flying about in the game): x its share of the width (0..1), y 1 = it on the left, z the line between
    // (pixels), w bits: 1 draw it (the comparison), 2 also into classicImage() (recorded).
    float classic[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    // Its fog, the game's (linear over the view depth): rgb its colour (display values, 0..1), w 1 = on; classicFogRange
    // x where it starts, y where it is whole (scene units).
    float classicFog[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float classicFogRange[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};
static_assert(sizeof(FrameConstants) == 1264 + 16 + 16 + 2 * 64 * 16 + 32 + 48, "FrameConstants layout must match the shader");
// What a scene's upload needs that is only computed (Renderer::prepareScene: in the background, with the load; it takes
// ten times as long as the upload itself, which holds up a frame).
struct PreparedScene {
    std::map<std::tuple<const uint32_t*, uint32_t, uint32_t, bool>, std::vector<std::vector<uint32_t>>> mips; // (where, size, sRGB)
    std::vector<int32_t> ommIndices; // the cutouts' opacity micromaps (empty: none made)
    std::vector<VkMicromapTriangleEXT> ommTriangles;
    std::vector<uint8_t> ommData;
    std::map<uint32_t, uint32_t> ommLevels;
    std::vector<std::vector<VkMicromapUsageEXT>> ommUsage;
    size_t ommOpaque = 0, ommEmpty = 0, ommMapped = 0, ommWhy[4] = {0, 0, 0, 0};
};

class Renderer {
public:
    // streamline may be inactive (no DLSS); it must outlive the renderer.
    bool init(Gpu& gpu, Streamline& streamline, const std::string& shaderDir);
    // DLSS upscaling mode; changes the render resolution and recreates render targets.
    // rayReconstruction: DLSS-RR denoises and upscales (the SVGF passes are skipped).
    void setUpscaleMode(Streamline::UpscaleMode mode, bool rayReconstruction);
    bool rayReconstruction() const { return streamline_->rayReconstructionActive(); }
    Streamline::UpscaleMode upscaleMode() const {
        return views_[0].dlssActive ? streamline_->activeUpscaleMode() : Streamline::UpscaleMode::Off;
    }
    VkExtent2D renderExtent() const { return views_[0].renderExtent; }
    VkExtent2D outputExtent() const { return views_[0].outputExtent; }
    void shutdown();
    // Call after Gpu::createSwapchain recreated the swapchain.
    void onSwapchainRecreated();
    // Off: frames are not shown in the window (no swapchain image is taken or presented); the
    // caller takes displayedImage() after drawFrame (EP1ReTraced's picture inside the game).
    void setPresenting(bool presenting) { presenting_ = presenting; }
    // Not presenting: Streamline frees the DLSS resources let go a few presents later (else at
    // shutdown, through its plugins already unloaded: a crash). So for a few frames after the render
    // targets are rebuilt (resources let go), and when asked (before shutdown), the frames are
    // presented to the window anyway (nothing drawn into it, the window hidden).
    void setPresentEmpty(bool on) { presentEmpty_ = on; }
    void presentEmptyFrames(uint32_t frames) {
        if (presentEmpty_) emptyPresentsLeft_ = std::max(emptyPresentsLeft_, frames);
    }
    static constexpr uint32_t EmptyPresentsToFree = 8;
    // The display size when not the window's (0 x 0 = the window's); onSwapchainRecreated applies it.
    void setDisplayExtent(VkExtent2D extent) { displayOverride_ = extent; }
    VkExtent2D displayExtent() const { return displayExtent_; }
    // What the window shows: the view's output (window size); display-encoded, VK_IMAGE_LAYOUT_GENERAL.
    const Image& displayedImage() const { return views_[0].output; }
    // The desktop view's output without the UI layer (display-encoded, display size, RGBA16F,
    // VK_IMAGE_LAYOUT_GENERAL): what recordings take.
    const Image& hudlessImage() const { return hudlessEncoded_; }
    // The classic picture alone (FrameConstants::classic bit 2), display-encoded as hudlessImage(): what the second
    // recording takes where the game's own picture is not to be had.
    const Image& classicImage() const { return classicOut_; }
    // The desktop view's depth (render size, R32F, VK_IMAGE_LAYOUT_GENERAL): perspective, d = a - a * near / z
    // for the view depth z (scene units), 1 = sky; with DepthNear and DepthA.
    const Image& depthImage() const { return views_[0].depth; }
    // The UI layer (RGBA8, premultiplied, display size, VK_IMAGE_LAYOUT_GENERAL) and whether it is
    // blended into the output (off: the caller shows it some other way, EP1ReTraced's picture mode).
    const Image& uiImage() const { return ui_; }
    void setUiBlended(bool blended) { uiBlended_ = blended; }
    // Drawn over the finished frame, in its command buffer (the movie's titles and transitions); empty: nothing.
    void setOverFrame(std::function<void(VkCommandBuffer)> draw) { overFrame_ = std::move(draw); }
    static constexpr float DepthNear = 0.5f, DepthFar = 20000.0f; // PERSPECTIVE_NEAR / _FAR in denoise.slang
    static constexpr float DepthA = DepthFar / (DepthFar - DepthNear);
    // A camera cut: the denoiser and DLSS start their history afresh (cuts are also
    // detected from the camera jumping between frames).
    void resetHistory() {
        for (View& view : views_) view.resetHistory = true;
    }
    // Replaces the triangle mesh scene (an empty scene removes it). keepHistory: the same place
    // again (a reload: a few things added or changed), so the denoiser and DLSS keep their history
    // (else they start afresh, a noisy moment).
    // prepared: what of it is only computed (prepareScene, on any thread); none: here, now.
    void setMeshScene(const MeshScene& scene, bool keepHistory = false, const PreparedScene* prepared = nullptr);
    static PreparedScene prepareScene(const MeshScene& scene, bool opacityMicromaps);
    // Replaces only the mesh scene's materials and light list (same scene, edited materials), and
    // of its maps (MeshScene::mapTexels) those mapTexels from firstMapTexel (all of them when
    // the count changed).
    void updateMeshMaterials(const MeshScene& scene, uint32_t firstMapTexel, uint32_t mapTexels);
    // The textures' filtering: 0 bilinear (the full-size texture, as before), 1 trilinear (mipmaps, each ray its
    // footprint's level), 2 / 4 / 8 / 16 anisotropic (the footprint's stretch on slanted surfaces as well).
    void setTextureFilter(int filter);
    // Opacity micromaps (Gpu::omm) used or not, live (for comparing: F8); whether the scene has them, how many of its
    // see-through triangles.
    void setOpacityMicromaps(bool on);
    bool opacityMicromaps() const { return ommOn_; }
    bool hasOpacityMicromaps() const { return micromap_ != VK_NULL_HANDLE; }
    size_t opacityMicromapTriangles() const { return ommMapped_; }
    int textureFilter() const { return textureFilter_; }
    // Per frame, for an animated mesh scene: its groups' transforms (MeshScene::animate) and,
    // when textures scroll, its materials (same count and order as loaded). Applied in the
    // next frame's commands, before the TLAS is rebuilt.
    void setMeshFrame(const std::vector<std::array<float, 12>>& groupTransforms, const std::vector<MeshMaterial>* materials);
    // The placed groups' glowing triangles this frame: (triangle, group) pairs then their
    // cumulative distribution (count floats, last = 1), and their total weight (area in the
    // scene times the material's emissionAverage).
    void setMeshMovingLights(const std::vector<uint32_t>& lights, uint32_t count, float power);
    // Per frame, for a scene with a skinned group (MeshScene::skinGroup): its vertices in scene
    // space (count of them from vertex first); its BLAS is built again from them.
    void setMeshSkin(uint32_t first, uint32_t count, const MeshVertex* vertices);
    uint32_t meshTriangleCount() const { return meshTriangles_; }
    bool meshHasSky() const { return skyWidth_ > 0; }
    // Returns false when the swapchain is out of date and must be recreated.
    // Records the UI into the UI layer (RGBA8, display size, VK_IMAGE_LAYOUT_GENERAL).
    using UiRecorder = std::function<void(VkCommandBuffer, VkImageView, VkExtent2D)>;
    std::function<void(VkCommandBuffer)> overFrame_;
    bool drawFrame(FrameConstants constants, const UiRecorder& recordUi = {});
    // One FrameConstants per view (one view: the camera at window size).
    bool drawViews(const FrameConstants* viewConstants, const UiRecorder& recordUi);

    // Inside the game, EP1ReTraced showing the game's frames (HostWindow): the game's finished frame (shared
    // with it, VK_IMAGE_LAYOUT_GENERAL, taken from its queue family; hdrFrame: float, sRGB-encoded,
    // 1 = paper white) fitted into the swapchain, the UI layer over it, presented, with frame
    // generation's inputs (the desktop view's depth and motion: that frame's picture made them, so
    // this comes before the next frame is drawn). False: the swapchain must be made again.
    // under: EP1ReTraced's picture the frame was drawn over (the same size), or null (see hostframe.slang).
    bool presentHostFrame(VkImage frame, VkImage under, VkExtent2D extent, bool hdrFrame, float paperWhite);

    // Reads back the last displayed image (display-encoded; meaningful for SDR) as a PNG.
    // texts: kept in the PNG (its tEXt chunks: key, text), e.g. how to find its view again.
    bool saveScreenshot(const char* path, const std::vector<std::pair<std::string, std::string>>& texts = {});
    // Display-encoded output, RGBA float, display size (waits for the GPU).
    void readOutput(std::vector<float>& rgba);
    // An image's pixels (RGBA, 16-bit float each), as they are after the frame just submitted.
    void readHalves(const Image& image, std::vector<uint16_t>& rgba);
    // GPU time per pass in ms, smoothed: the scene's updates and acceleration structure builds, sky + path
    // trace, temporal, a-trous, composite, DLSS, UI + encode, total.
    enum TimerPass { TimerScene, TimerPathTrace, TimerTemporal, TimerAtrous, TimerComposite, TimerUpscale, TimerUi,
                     TimerTotal, TimerCount };
    const float* gpuTimings() const { return gpuMs_; }
    // How long the last frame waited on the CPU for the GPU and the display (its frame slot's fence,
    // the swapchain's image, the present), ms: the rest of a frame's time is CPU work.
    float lastWaitMs() const { return waitMs_; }
    // The scene's mean log luminance as last measured (a frame or two behind; after exposure,
    // before the tonemap); false before the first measure.
    bool sceneLuminance(float& logAverage) const {
        logAverage = sceneLogLuminance_;
        return sceneMetered_;
    }
    // How open the camera's surroundings are: the share of those rays that reach the sky (1 before the first).
    float openAround() const { return openAround_; }
    static const char* timerName(int pass);

private:
    struct Blas {
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
        Buffer storage;
    };
    void destroyBlas(Blas& blas);
    void buildTlas();
    // Per frame, in the frame's command buffer: the TLAS over the mesh scene's groups, as posed.
    void recordTlasBuild(VkCommandBuffer cmd);
    // Scene updates are recorded here and submitted ahead of the next frame, so
    // editing never stalls the CPU on the GPU.
    VkCommandBuffer sceneCommands();
    // Device-local buffer filled through a staging copy recorded into the scene commands.
    Buffer uploadBuffer(const void* data, VkDeviceSize size, VkBufferUsageFlags usage);
    // Destroys a buffer / acceleration structure once the frames that may use it are done.
    void retire(Buffer& buffer);
    void retire(Blas& blas);
    // The mesh scene's textures as GPU images (sampled, mipmapped): each material's texture and maps.
    void buildMeshImages(const MeshScene& scene);
    void updateMeshImageMaps(const MeshScene& scene, uint32_t first, uint32_t count);
    uint32_t addMeshImage(const uint32_t* texels, uint32_t w, uint32_t h, bool srgb);
    void writeMeshImage(Image& image, const uint32_t* texels, uint32_t w, uint32_t h, bool srgb, bool fresh);
    void retireMeshImages();
    std::vector<MeshMaterial> withImages(const std::vector<MeshMaterial>& materials) const;
    void createMeshSamplers();
    void destroyMeshSamplers();
    // The cutouts' opacity micromaps (Gpu::omm): made with the scene, before its BLASes.
    void buildOpacityMicromap(const MeshScene& scene, const PreparedScene& prepared);
    void freeRetired(bool all);
    bool createPipelines(const std::string& shaderDir);
    void createRenderTargets();
    void destroyRenderTargets();
    void uploadMeshLights(const MeshScene& scene);
    void writeDescriptors();
    void writeDescriptorSet(uint32_t view, uint32_t frame);
    void prepareView(uint32_t view, FrameConstants constants, uint32_t frameSlot);
    void createSwapchainSemaphores();
    void destroySwapchainSemaphores();

    static constexpr uint32_t FramesInFlight = 2;
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBuffer sceneCmd = VK_NULL_HANDLE; // scene updates submitted ahead of cmd
        VkSemaphore imageAcquired = VK_NULL_HANDLE;
        VkFence inFlight = VK_NULL_HANDLE;
        Buffer meterReadback;           // host-visible copy of the eye adaptation's measure
        bool meterReadbackPending = false;
    };

    // Everything that depends on the camera: render targets and history (pairs are
    // ping-ponged: frame N writes [N % 2], reads [(N + 1) % 2]), the previous camera,
    // DLSS state, and per-frame-slot constants and descriptor sets.
    static constexpr uint32_t MaxViews = Streamline::MaxViews;
    struct View {
        VkExtent2D renderExtent{}; // path tracing / denoising resolution
        VkExtent2D outputExtent{}; // window or eye resolution
        bool dlssActive = false;   // DLSS upscales this view (render < output, or DLAA)
        bool resetHistory = true;
        float prevCam[4][4]{};     // pos, right, up, forward of the previous frame
        Image noisy, albedo, atrousA, atrousB, accum, output;
        Image glareA, glareB, glareSum, glareS; // a quarter of the output size
        Image color, depth, motion, scaled; // upscaler inputs (render size) and output (output size)
        Image diffuseAlbedo, specularAlbedo, normalRoughness, specularHitDistance; // DLSS-RR guides
        Image gbuffer[2], historyColor[2], historyMoments[2];
        Buffer constants[FramesInFlight]; // host-visible FrameConstants
        VkDescriptorSet descriptorSets[FramesInFlight]{};
        bool descriptorsDirty[FramesInFlight]{};
    };

    // presentHostFrame's own: its pass (hostframe.slang), the frame and UI fitted into the swapchain's
    // size (hostScene_ then the HUD-less copy, hostUi_ the UI layer, hostFinal_ both), frame
    // generation's HUD-less copy in the swapchain's format, and its command slots.
    bool createHostPass(const std::string& shaderDir);
    void destroyHostTargets();
    VkDescriptorSetLayout hostSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout hostPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline hostPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool hostPool_ = VK_NULL_HANDLE;
    VkDescriptorSet hostSet_ = VK_NULL_HANDLE;
    VkCommandPool hostCommandPool_ = VK_NULL_HANDLE;
    struct HostSlot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence done = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
    } hostSlots_[2];
    uint32_t hostIndex_ = 0;
    Image hostScene_, hostUi_, hostFinal_, hostHudless_;
    Image hostUnder_, hostUiOut_, hostHudOut_; // (frame generation: the picture under it, its UI layer, HUD-less)
    VkExtent2D hostExtent_{};
    VkFormat hostFormat_ = VK_FORMAT_UNDEFINED;

    Gpu* gpu_ = nullptr;
    Streamline* streamline_ = nullptr;
    Streamline::UpscaleMode upscaleMode_ = Streamline::UpscaleMode::Off;
    bool rayReconstruction_ = false;
    VkExtent2D displayExtent_{};   // swapchain resolution (or displayOverride_)
    VkExtent2D displayOverride_{};
    bool presenting_ = true;
    bool presentEmpty_ = false;
    uint32_t emptyPresentsLeft_ = 0;
    bool uiBlended_ = true;
    View views_[MaxViews];
    uint32_t viewCount_ = 1;
    Frame frames_[FramesInFlight]{};
    uint64_t frameCounter_ = 0;
    std::vector<VkSemaphore> renderFinished_; // one per swapchain image
    // Timestamps per frame slot: start, the end of each pass of the first view, then the end of all views.
    static constexpr uint32_t QueriesPerFrame = TimerTotal + 2;
    VkQueryPool queryPool_ = VK_NULL_HANDLE;
    bool queryWritten_[FramesInFlight]{};
    float gpuMs_[TimerCount]{};
    float waitMs_ = 0.0f;

    // Scene.
    Buffer meterBuffer_, instanceBuffer_, tlasStorage_, tlasScratch_;
    uint32_t tlasInstanceCount_ = 0;
    // The triangle mesh scene (setMeshScene): one BLAS with two geometries, opaque triangles
    // and alpha-tested cutouts, and the buffers the path tracer shades them from. Small
    // placeholders when there is none, so the descriptors are always valid.
    std::vector<Blas> meshBlases_; // one per group (MeshGroup), empty for groups without triangles
    Buffer meshBlasStorage_;       // all of them (their own storage stays empty)
    Buffer meshVertices_, meshIndices_, meshTriangleMaterials_, meshMaterials_, meshTexels_, meshSky_, meshLights_,
        meshMaps_, meshGroups_, meshMovingLights_, meshGroupTransforms_;
    uint32_t meshMapTexels_ = 0; // meshMaps_'s size
    std::vector<uint32_t> movingLights_; // the next frame's (setMeshMovingLights)
    // The skinned group: its BLAS's two geometries (first triangle, count), its scratch, and the
    // next frame's vertices (setMeshSkin).
    uint32_t skinGroup_ = 0, skinFirst_ = 0, meshVertexCount_ = 0;
    uint32_t skinRanges_[2][2]{};
    Buffer skinScratch_;
    std::vector<MeshVertex> skinVertices_;
    bool skinDirty_ = false;
    void recordSkinBuild(VkCommandBuffer cmd);
    uint32_t movingLightCount_ = 0;
    float movingLightPower_ = 0.0f;
    std::vector<std::array<float, 12>> meshTransforms_; // per group, the next frame's (setMeshFrame)
    // The ones the last frame used: gMeshGroupTransforms' second half (the moving parts' own motion,
    // for the motion vectors); meshGroupCount_ groups in each half.
    std::vector<std::array<float, 12>> previousTransforms_;
    uint32_t meshGroupCount_ = 0;
    // The skinned group's vertices as the last frame placed them, after all the others in
    // meshVertices_ (room for previousSkinRoom_ of them): their own motion, for the motion vectors.
    std::vector<MeshVertex> previousSkin_;
    uint32_t previousSkinRoom_ = 0;
    bool previousSkinStill_ = false; // (last frame's written as this frame's: they did not move)
    std::vector<MeshMaterial> meshFrameMaterials_;      // the next frame's scrolling materials
    std::vector<uint32_t> meshGroupInstances_;          // per group, its TLAS instance (UINT32_MAX = none)
    uint32_t meshLightCount_ = 0;
    float meshLightPower_ = 0.0f;
    uint32_t meshTriangles_ = 0;
    uint32_t skyWidth_ = 0, skyHeight_ = 0; // its own sky (MeshScene::skyTable), 0 = none
    uint32_t meshFirstInstance_ = 0, meshInstanceCount_ = 0; // its TLAS instances, one per group with triangles
    VkAccelerationStructureKHR tlas_ = VK_NULL_HANDLE;
    struct Retired {
        uint64_t lastFrame; // last frame that may still use it
        Buffer buffer;
        VkAccelerationStructureKHR structure;
    };
    std::vector<Retired> retired_;
    std::vector<Image> meshImages_;                          // the textures' array (gMeshImages)
    std::map<std::array<uint32_t, 3>, uint32_t> albedoImages_; // each texture's image by where it is (offset, w, h)
    bool meshImagesBuilt_ = false;
    struct MapImages {
        uint32_t first, width, height;
    };
    std::map<uint32_t, MapImages> mapImages_;                // by the maps' offset (MeshMaterial::mapOffset)
    std::vector<std::pair<uint64_t, Image>> retiredImages_;  // (as retired_)
    VkSampler meshSamplers_[9]{};
    VkMicromapEXT micromap_ = VK_NULL_HANDLE;     // the scene's opacity micromaps (VK_NULL_HANDLE: none)
    bool ommOn_ = true;                            // used (else the instances disable them: F8)
    size_t ommMapped_ = 0;
    Buffer micromapStorage_, ommIndices_;          // its storage; each triangle's micromap index (or a whole state)
    const decltype(PreparedScene::mips)* preparedMips_ = nullptr; // (while a scene is set)
    std::vector<std::vector<VkMicromapUsageEXT>> ommUsage_; // per group: its cutouts' micromaps by level
    std::vector<std::pair<uint64_t, VkMicromapEXT>> retiredMicromaps_;
    int textureFilter_ = 0;
    bool sceneRecording_ = false;
    uint32_t sceneSlot_ = 0;

    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pathTracePipeline_ = VK_NULL_HANDLE;
    VkPipeline temporalPipeline_ = VK_NULL_HANDLE;
    VkPipeline atrousPipeline_ = VK_NULL_HANDLE;
    VkPipeline compositePipeline_ = VK_NULL_HANDLE;
    VkPipeline encodePipeline_ = VK_NULL_HANDLE;
    VkPipeline glareDownPipeline_ = VK_NULL_HANDLE;
    VkPipeline glareBlurPipeline_ = VK_NULL_HANDLE;
    VkPipeline glareStreakPipeline_ = VK_NULL_HANDLE;
    VkPipeline meterPipeline_ = VK_NULL_HANDLE;
    // SER (Gpu::ser): the path tracer as a ray tracing pipeline (its ray generation shader alone) and its shader
    // binding table (the ray generation group's handle).
    VkPipeline serPipeline_ = VK_NULL_HANDLE;
    Buffer serTable_;
    VkStridedDeviceAddressRegionKHR serRaygen_{};
    VkShaderStageFlags shaderStages_ = VK_SHADER_STAGE_COMPUTE_BIT; // (the descriptors' and push constants' stages)
    float sceneLogLuminance_ = 0.0f; // eye adaptation: the last measured mean log luminance
    bool sceneMetered_ = false;
    float openAround_ = 1.0f;
    float aroundParts_[8][2] = {};
    uint32_t aroundSeen_ = 0;
    VkPipeline skyPipeline_ = VK_NULL_HANDLE;
    Image skyView_, skyLight_;
    Image ui_; // UI layer, display size
    // Frame generation: the encoded image without UI, and its copy in the backbuffer format.
    Image hudlessEncoded_, hudless_;
    // The classic picture (linear) and it display-encoded (recorded); its pass.
    Image classic_, classicOut_;
    VkPipeline classicPipeline_ = VK_NULL_HANDLE;
    VkSampler skySampler_ = VK_NULL_HANDLE;
};
