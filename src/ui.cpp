#include "ui.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <cstring>

bool Ui::init(Gpu& gpu, SDL_Window* window) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // no imgui.ini next to the game
    ImGui::StyleColorsDark();
    // Scale for the display (the window may be on a 240% 4K monitor).
    float scale = SDL_GetWindowDisplayScale(window);
    if (scale > 0.0f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale);
        style.FontScaleDpi = scale;
    }
    if (!ImGui_ImplSDL3_InitForVulkan(window)) return false;

    VkFormat format = LayerFormat;
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = gpu.instance;
    info.PhysicalDevice = gpu.physicalDevice;
    info.Device = gpu.device;
    info.QueueFamily = gpu.queueFamily;
    info.Queue = gpu.queue;
    info.DescriptorPoolSize = 1024; // (a picture each: the material editor's strip makes hundreds)
    // Its own ring of vertex/index buffers; more than our frames in flight.
    info.MinImageCount = 3;
    info.ImageCount = 3;
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &format;
    if (!ImGui_ImplVulkan_Init(&info)) return false;
    gpu_ = &gpu;
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_NEAREST; // texels stay crisp when enlarged
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(gpu.device, &samplerInfo, nullptr, &previewSampler_));
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
    VK_CHECK(vkCreateSampler(gpu.device, &samplerInfo, nullptr, &smoothSampler_));
    initialized_ = true;
    return true;
}

void Ui::destroyPreview(int slot) {
    if (previewSet_[slot]) ImGui_ImplVulkan_RemoveTexture(previewSet_[slot]);
    previewSet_[slot] = VK_NULL_HANDLE;
    gpu_->destroyImage(preview_[slot]);
}

// New texels into a picture, after every earlier use of it (the frames before draw it).
void Ui::refill(Image& image, uint32_t width, uint32_t height, const uint32_t* texels) {
    Buffer staging = gpu_->createHostBufferWithData(texels, VkDeviceSize(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    gpu_->immediateSubmit([&](VkCommandBuffer cmd) {
        imageBarrier(cmd, image.image, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT,
                     VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        imageBarrier(cmd, image.image, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_GENERAL);
    });
    gpu_->destroyBuffer(staging);
}

ImTextureID Ui::setPreview(int slot, uint32_t width, uint32_t height, const uint32_t* texels, bool smooth) {
    if (!initialized_ || width == 0 || height == 0 || slot < 0 || slot >= PreviewSlots) return ImTextureID{};
    if (previewSet_[slot] && preview_[slot].extent.width == width && preview_[slot].extent.height == height &&
        previewSmooth_[slot] == smooth) {
        // The same size: its texels replaced (the picture ImGui may already draw stays valid).
        refill(preview_[slot], width, height, texels);
        return ImTextureID(previewSet_[slot]);
    }
    vkDeviceWaitIdle(gpu_->device); // the previous picture may still be drawn
    destroyPreview(slot);
    Image& preview_ = this->preview_[slot];
    // The UI layer is UNORM and read back as sRGB, so sRGB texels go in unchanged.
    if (!gpu_->tryCreateImage(VK_FORMAT_R8G8B8A8_UNORM, {width, height},
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, preview_)) {
        return ImTextureID{}; // no picture this time
    }
    Buffer staging = gpu_->createHostBufferWithData(texels, VkDeviceSize(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    gpu_->immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, preview_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    });
    gpu_->destroyBuffer(staging);
    previewSet_[slot] = ImGui_ImplVulkan_AddTexture(smooth ? smoothSampler_ : previewSampler_, preview_.view, VK_IMAGE_LAYOUT_GENERAL);
    previewSmooth_[slot] = smooth;
    return ImTextureID(previewSet_[slot]);
}

ImTextureID Ui::streamPicture(uint32_t width, uint32_t height, const uint32_t* texels) {
    if (!initialized_ || width == 0 || height == 0) return ImTextureID{};
    if (stream_.extent.width != width || stream_.extent.height != height) {
        vkDeviceWaitIdle(gpu_->device);
        if (streamSet_) ImGui_ImplVulkan_RemoveTexture(streamSet_);
        streamSet_ = VK_NULL_HANDLE;
        gpu_->destroyImage(stream_);
        if (!gpu_->tryCreateImage(VK_FORMAT_R8G8B8A8_UNORM, {width, height},
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, stream_)) {
            return ImTextureID{};
        }
        streamSet_ = ImGui_ImplVulkan_AddTexture(smoothSampler_, stream_.view, VK_IMAGE_LAYOUT_GENERAL);
    }
    Buffer staging = gpu_->createHostBufferWithData(texels, VkDeviceSize(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    gpu_->immediateSubmit([&](VkCommandBuffer cmd) {
        // After every earlier use of the picture (the frames before draw it).
        imageBarrier(cmd, stream_.image, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT,
                     VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, stream_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        imageBarrier(cmd, stream_.image, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_GENERAL);
    });
    gpu_->destroyBuffer(staging);
    return ImTextureID(streamSet_);
}

ImTextureID Ui::thumbnail(uint64_t key, uint32_t width, uint32_t height, const uint32_t* texels) {
    if (!initialized_ || width == 0 || height == 0) return ImTextureID{};
    Thumbnail& t = thumbnails_[key];
    if (t.set && (t.image.extent.width != width || t.image.extent.height != height)) {
        vkDeviceWaitIdle(gpu_->device); // (it may still be drawn)
        ImGui_ImplVulkan_RemoveTexture(t.set);
        gpu_->destroyImage(t.image);
        t = {};
    }
    if (!t.set) {
        if (!gpu_->tryCreateImage(VK_FORMAT_R8G8B8A8_UNORM, {width, height},
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, t.image)) {
            thumbnails_.erase(key);
            return ImTextureID{};
        }
        t.set = ImGui_ImplVulkan_AddTexture(previewSampler_, t.image.view, VK_IMAGE_LAYOUT_GENERAL);
        t.fresh = true;
    }
    pendingThumbnails_.emplace_back(key, std::vector<uint32_t>(texels, texels + size_t(width) * height));
    return ImTextureID(t.set);
}

ImTextureID Ui::thumbnail(uint64_t key) const {
    auto it = thumbnails_.find(key);
    return it != thumbnails_.end() ? ImTextureID(it->second.set) : ImTextureID{};
}

void Ui::flushThumbnails() {
    if (pendingThumbnails_.empty()) return;
    // All of them through one buffer and one submission.
    std::vector<uint32_t> all;
    std::vector<size_t> offsets;
    for (const auto& [key, texels] : pendingThumbnails_) {
        offsets.push_back(all.size());
        all.insert(all.end(), texels.begin(), texels.end());
    }
    Buffer staging = gpu_->createHostBufferWithData(all.data(), all.size() * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    gpu_->immediateSubmit([&](VkCommandBuffer cmd) {
        for (size_t i = 0; i < pendingThumbnails_.size(); ++i) {
            Thumbnail& t = thumbnails_[pendingThumbnails_[i].first];
            if (!t.set) continue;
            imageBarrier(cmd, t.image.image, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT,
                         VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         t.fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
            VkBufferImageCopy region{};
            region.bufferOffset = VkDeviceSize(offsets[i]) * sizeof(uint32_t);
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {t.image.extent.width, t.image.extent.height, 1};
            vkCmdCopyBufferToImage(cmd, staging.buffer, t.image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            imageBarrier(cmd, t.image.image, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_GENERAL);
            t.fresh = false;
        }
    });
    gpu_->destroyBuffer(staging);
    pendingThumbnails_.clear();
}

void Ui::shutdown() {
    if (!initialized_) return;
    vkDeviceWaitIdle(gpu_->device);
    for (int slot = 0; slot < PreviewSlots; ++slot) destroyPreview(slot);
    for (auto& [key, t] : thumbnails_) {
        if (t.set) ImGui_ImplVulkan_RemoveTexture(t.set);
        gpu_->destroyImage(t.image);
    }
    thumbnails_.clear();
    if (streamSet_) ImGui_ImplVulkan_RemoveTexture(streamSet_);
    gpu_->destroyImage(stream_);
    vkDestroySampler(gpu_->device, previewSampler_, nullptr);
    vkDestroySampler(gpu_->device, smoothSampler_, nullptr);
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    initialized_ = false;
}

bool Ui::processEvent(const SDL_Event& event) {
    if (!initialized_) return false;
    ImGui_ImplSDL3_ProcessEvent(&event);
    const ImGuiIO& io = ImGui::GetIO();
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL: return io.WantCaptureMouse;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT: return io.WantCaptureKeyboard;
    default: return false;
    }
}

void Ui::beginFrame(const ImVec2* displaySize, const std::function<void(ImGuiIO&)>& feed) {
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGuiIO& io = ImGui::GetIO();
    if (displaySize) {
        io.DisplaySize = *displaySize;
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    }
    if (feed) feed(io);
    ImGui::NewFrame();
}

void Ui::setScale(float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    ImGui::StyleColorsDark(&style);
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

void Ui::endFrame() {
    ImGui::Render();
}

void Ui::record(VkCommandBuffer cmd, VkImageView layer, VkExtent2D extent) {
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = layer;
    attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, extent};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(cmd, &rendering);
    if (initialized_) {
        ImDrawData* drawData = ImGui::GetDrawData();
        if (drawData && drawData->CmdListsCount > 0) ImGui_ImplVulkan_RenderDrawData(drawData, cmd);
    }
    vkCmdEndRendering(cmd);
}
