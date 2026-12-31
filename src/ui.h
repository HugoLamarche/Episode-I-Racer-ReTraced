#pragma once

#include "gpu.h"

#include <imgui.h>

#include <functional>
#include <map>
#include <vector>

union SDL_Event;
struct SDL_Window;

// Dear ImGui on SDL3 + Vulkan. The UI is rendered into its own layer (an RGBA8
// image at display size, premultiplied alpha) that the encode pass blends over
// the tonemapped scene, so it shows at paper white on HDR10 as well as SDR.
class Ui {
public:
    static constexpr VkFormat LayerFormat = VK_FORMAT_R8G8B8A8_UNORM;

    bool init(Gpu& gpu, SDL_Window* window);
    void shutdown();
    // Returns true when ImGui wants this event (the game should ignore it).
    bool processEvent(const SDL_Event& event);
    // displaySize: the UI's size when not the window's (EP1ReTraced's picture inside the game); feed:
    // input events to add after the window's (the game's mouse and keys).
    void beginFrame(const ImVec2* displaySize = nullptr, const std::function<void(ImGuiIO&)>& feed = {});
    // Sizes and fonts at this scale (1 = ImGui's own), instead of the display's.
    void setScale(float scale);
    // Ends the ImGui frame; call after building windows, before recording.
    void endFrame();
    // Records the current draw data into cmd, rendering into the UI layer (cleared first).
    void record(VkCommandBuffer cmd, VkImageView layer, VkExtent2D extent);
    // A small picture for ImGui::Image (RGBA8 texels, sRGB, row by row, shown with nearest
    // filtering) in one of a few slots, replacing what the slot showed. A new size waits for the
    // GPU; the same size only refills it.
    // smooth: linear filtering (for pictures drawn scaled, like sprites).
    // Slots: 0 the picked texture, 1 the light streaks' sprite, 2 and 3 the flare sprites, 4 to 6
    // the material editor's (mask, result, normal map).
    static constexpr int PreviewSlots = 7;
    ImTextureID setPreview(int slot, uint32_t width, uint32_t height, const uint32_t* texels, bool smooth = false);
    // A picture refreshed often (the game's frames): kept from call to call while its size stays.
    ImTextureID streamPicture(uint32_t width, uint32_t height, const uint32_t* texels);
    // Many small pictures made often (the material editor's strip of the selection), kept by key:
    // new texels are queued (its picture made when new; a new size waits for the GPU) and
    // uploaded all together by flushThumbnails, once a frame. thumbnail(key) alone: the one kept.
    ImTextureID thumbnail(uint64_t key, uint32_t width, uint32_t height, const uint32_t* texels);
    ImTextureID thumbnail(uint64_t key) const;
    void flushThumbnails();

private:
    void destroyPreview(int slot);
    void refill(Image& image, uint32_t width, uint32_t height, const uint32_t* texels);

    bool initialized_ = false;
    Gpu* gpu_ = nullptr;
    Image preview_[PreviewSlots];
    VkSampler previewSampler_ = VK_NULL_HANDLE, smoothSampler_ = VK_NULL_HANDLE;
    VkDescriptorSet previewSet_[PreviewSlots]{};
    bool previewSmooth_[PreviewSlots]{};
    Image stream_;
    VkDescriptorSet streamSet_ = VK_NULL_HANDLE;
    struct Thumbnail {
        Image image;
        VkDescriptorSet set = VK_NULL_HANDLE;
        bool fresh = true; // not filled yet (its layout still undefined)
    };
    std::map<uint64_t, Thumbnail> thumbnails_;
    std::vector<std::pair<uint64_t, std::vector<uint32_t>>> pendingThumbnails_;
};
