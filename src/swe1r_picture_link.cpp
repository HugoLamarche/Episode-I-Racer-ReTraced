#include "swe1r_picture_link.h"

#include <windows.h>

namespace swe1r {

namespace {

volatile LONG* word(volatile int32_t& v) { return reinterpret_cast<volatile LONG*>(&v); }

// The game's textures are opened as Direct3D 11 textures (they are shared by NT handle).
constexpr VkExternalMemoryHandleTypeFlagBits HandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

} // namespace

void PictureLink::poll(Gpu& gpu) {
    device_ = gpu.device;
    if (!block_) {
        const uint64_t now = GetTickCount64();
        if (now < nextOpenMs_) return;
        nextOpenMs_ = now + 1000;
        if (!gpu.externalMemoryWin32) {
            unusable_ = "this GPU's driver cannot share textures with the game (no VK_KHR_external_memory_win32)";
            return;
        }
        if (!mapping_) mapping_ = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name_.c_str());
        if (!mapping_) return;
        block_ = static_cast<Swe1rPicture*>(MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Swe1rPicture)));
        if (!block_) return;
        if (block_->magic != SWE1R_PICTURE_MAGIC || block_->version != SWE1R_PICTURE_VERSION) {
            std::printf("SWE1R picture: the game's ddraw.dll speaks another version (%u, EP1ReTraced %u)\n", block_->version,
                        SWE1R_PICTURE_VERSION);
            unusable_ = "the game's ddraw.dll and EP1ReTraced are not the same version (install them together)";
            UnmapViewOfFile(block_);
            block_ = nullptr;
            nextOpenMs_ = UINT64_MAX;
            return;
        }
    }
    block_->producerAlive = GetTickCount();
    block_->producerProcess = GetCurrentProcessId(); // the game copies its handles to us
    // The game this block belongs to (watched from now on, textures open or not).
    if (block_->gameProcess != watchedProcess_) {
        if (gameHandle_) CloseHandle(gameHandle_);
        gameHandle_ = OpenProcess(SYNCHRONIZE, FALSE, block_->gameProcess);
        watchedProcess_ = block_->gameProcess;
    }

    // EP1ReTraced's pictures taken by the game (it takes the newest every frame, shown or not; only the
    // game marks a picture READING, and keeps the last one so until a newer one): when a new one was
    // last seen taken.
    if (block_->generation == generation_)
        for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i)
            if (block_->state[i] == SWE1R_SLOT_READING && block_->sequence[i] != takenSequence_) {
                takenSequence_ = block_->sequence[i];
                takenAtMs_ = GetTickCount64();
            }

    // Recorded frames read: the game may draw into them again.
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        CaptureSlot& slot = captures_[i];
        if (!slot.reading || vkGetFenceStatus(device_, slot.fence) != VK_SUCCESS) continue;
        slot.reading = false;
        if (block_->generation == generation_) InterlockedCompareExchange(word(block_->captureState[i]), SWE1R_SLOT_FREE, SWE1R_SLOT_READING);
    }

    // Copies the GPU has finished: the game may show them.
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        Slot& slot = slots_[i];
        if (!slot.writing || vkGetFenceStatus(device_, slot.fence) != VK_SUCCESS) continue;
        slot.writing = false;
        if (block_->generation != generation_) continue; // its textures are gone
        block_->slotFrame[i] = slot.frame;
        block_->sequence[i] = ++sequence_;
        if (slot.kept >= 0) keptSequence_[slot.kept] = sequence_;
        MemoryBarrier();
        InterlockedExchange(word(block_->state[i]), SWE1R_SLOT_READY);
        lastReady_ = i;
    }

    // New textures (another size, or the game started again): open them.
    const uint32_t generation = block_->generation;
    if (generation != generation_ || block_->gameProcess != gameProcess_) {
        close();
        const bool handlesHere = block_->handlesFor == GetCurrentProcessId();
        if (generation != 0 && generation % 2 == 0 && handlesHere && GetTickCount64() >= nextOpenMs_ && !open(gpu)) {
            nextOpenMs_ = GetTickCount64() + 1000; // try again in a while
        }
    }
}

bool PictureLink::importTexture(void* handle, VkFormat format, VkExtent2D extent, VkImage& image, VkDeviceMemory& memory,
                                VkImageUsageFlags usage) {
    if (!handle) return false;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = HandleType;
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.pNext = &external;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format; // the game's DXGI format
    imageInfo.extent = {extent.width, extent.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool ok = vkCreateImage(device_, &imageInfo, nullptr, &image) == VK_SUCCESS;

    VkMemoryWin32HandlePropertiesKHR handleProps{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    if (ok) ok = vkGetMemoryWin32HandlePropertiesKHR(device_, HandleType, handle, &handleProps) == VK_SUCCESS;
    VkMemoryRequirements requirements{};
    if (ok) vkGetImageMemoryRequirements(device_, image, &requirements);
    uint32_t typeBits = handleProps.memoryTypeBits & requirements.memoryTypeBits;
    if (!typeBits) typeBits = requirements.memoryTypeBits;
    uint32_t type = 0;
    while (type < 32 && !(typeBits & (1u << type))) ++type;
    if (ok && type < 32) {
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = image;
        VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        import.pNext = &dedicated;
        import.handleType = HandleType;
        import.handle = handle;
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.pNext = &import;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = type;
        ok = vkAllocateMemory(device_, &allocInfo, nullptr, &memory) == VK_SUCCESS &&
             vkBindImageMemory(device_, image, memory, 0) == VK_SUCCESS;
    } else {
        ok = false;
    }
    CloseHandle(handle); // importing a Win32 handle does not take it over
    return ok;
}

bool PictureLink::open(Gpu& gpu) {
    const uint32_t generation = block_->generation;
    MemoryBarrier();
    const VkExtent2D extent{block_->width, block_->height};
    if (extent.width == 0 || extent.height == 0) return false;
    if (!pool_) {
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = gpu.queueFamily;
        VK_CHECK(vkCreateCommandPool(device_, &poolInfo, nullptr, &pool_));
    }
    bool ok = true;
    colorFormat_ = block_->colorFormat;
    const VkFormat colorFormat = colorFormat_ == 10u ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM; // (DXGI 10: HDR)
    // Ours (the game copied them into this process); each closed by importTexture, so all of them
    // are tried even after one failed (else the rest would be left open).
    // (each taken from the block by an exchange: closed by whoever takes it, here or the DLL)
    auto take = [](uint64_t& field) {
        return HANDLE(uintptr_t(uint64_t(InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&field), 0))));
    };
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        Slot& slot = slots_[i];
        const bool color = importTexture(take(block_->textures[i]), colorFormat, extent, slot.image, slot.memory);
        const bool depth = importTexture(take(block_->depthTextures[i]), VK_FORMAT_R32_SFLOAT, extent, slot.depthImage,
                                         slot.depthMemory);
        const bool overlay = importTexture(take(block_->overlayTextures[i]), VK_FORMAT_R8G8B8A8_UNORM, extent, slot.overlayImage,
                                           slot.overlayMemory);
        ok = ok && color && depth && overlay;
        if (ok) {
            VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cmdInfo.commandPool = pool_;
            cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cmdInfo.commandBufferCount = 1;
            VK_CHECK(vkAllocateCommandBuffers(device_, &cmdInfo, &slot.cmd));
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VK_CHECK(vkCreateFence(device_, &fenceInfo, nullptr, &slot.fence));
        }
    }
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        CaptureSlot& slot = captures_[i];
        const bool capture = importTexture(take(block_->captureTextures[i]), colorFormat, extent, slot.image, slot.memory,
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        ok = ok && capture;
        if (ok) {
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VK_CHECK(vkCreateFence(device_, &fenceInfo, nullptr, &slot.fence));
        }
    }
    if (!ok || block_->generation != generation) {
        if (!ok) {
            std::printf("SWE1R picture: could not open the game's textures\n");
            // (again and again: not on this machine, the game drawing on its own)
            if (++openFailures_ >= 3) unusable_ = "the game's textures could not be opened (3 times)";
        }
        block_->handlesFor = 0; // ours are closed: the game copies them again
        close();
        return false;
    }
    generation_ = generation;
    openFailures_ = 0;
    gpu_ = &gpu;
    for (int k = 0; k < Kept; ++k) {
        kept_[k] = gpu.createImage(colorFormat, extent, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        keptSequence_[k] = 0;
    }
    // (nothing of ours in flight now: a slot WRITING was taken just as the textures changed, and
    // would stay so forever)
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i)
        InterlockedCompareExchange(word(block_->state[i]), SWE1R_SLOT_FREE, SWE1R_SLOT_WRITING);
    gameProcess_ = block_->gameProcess;
    extent_ = extent;
    // Numbers after the ones already handed over (EP1ReTraced may have been started again).
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        if (int32_t(block_->sequence[i] - sequence_) > 0) sequence_ = block_->sequence[i];
    }
    std::printf("SWE1R picture: the game's %ux%u textures are open\n", extent.width, extent.height);
    return true;
}

void PictureLink::close() {
    if (gpu_ && kept_[0].image) {
        vkDeviceWaitIdle(device_); // (a frame shown may still read one)
        for (Image& image : kept_)
            if (image.image) gpu_->destroyImage(image);
    }
    for (uint32_t& s : keptSequence_) s = 0;
    for (Slot& slot : slots_) slot.kept = -1;
    for (Slot& slot : slots_) {
        if (slot.writing) vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, UINT64_MAX); // (never freed in use)
        if (slot.fence) vkDestroyFence(device_, slot.fence, nullptr);
        if (slot.cmd) vkFreeCommandBuffers(device_, pool_, 1, &slot.cmd);
        if (slot.image) vkDestroyImage(device_, slot.image, nullptr);
        if (slot.memory) vkFreeMemory(device_, slot.memory, nullptr);
        if (slot.depthImage) vkDestroyImage(device_, slot.depthImage, nullptr);
        if (slot.depthMemory) vkFreeMemory(device_, slot.depthMemory, nullptr);
        if (slot.overlayImage) vkDestroyImage(device_, slot.overlayImage, nullptr);
        if (slot.overlayMemory) vkFreeMemory(device_, slot.overlayMemory, nullptr);
        slot = {};
    }
    for (CaptureSlot& slot : captures_) {
        if (slot.reading) vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        if (slot.fence) vkDestroyFence(device_, slot.fence, nullptr);
        if (slot.image) vkDestroyImage(device_, slot.image, nullptr);
        if (slot.memory) vkFreeMemory(device_, slot.memory, nullptr);
        slot = {};
    }
    generation_ = 0;
    extent_ = {};
    lastReady_ = -1;
    captureTaken_[0] = captureTaken_[1] = -1;
}

bool PictureLink::waitingForGame() const {
    if (!block_ || generation_ == 0 || lastReady_ < 0) return false;
    // Still READY with our number (not taken, nor taken back for a newer one).
    return block_->state[lastReady_] == SWE1R_SLOT_READY && block_->sequence[lastReady_] == sequence_;
}

void PictureLink::watchGame(uint32_t processId) {
    if (!processId || processId == watchedProcess_) return;
    if (gameHandle_) CloseHandle(gameHandle_);
    gameHandle_ = OpenProcess(SYNCHRONIZE, FALSE, processId);
    watchedProcess_ = processId;
    if (!gameHandle_) unusable_ = "the game that started EP1ReTraced is not running";
}

bool PictureLink::flowing() const { return ready() && GetTickCount64() - takenAtMs_ < 1000; }

bool PictureLink::gameExited() const {
    // No such process any more counts too (it quit before EP1ReTraced looked).
    if (block_ && watchedProcess_ && !gameHandle_) return true;
    return gameHandle_ && WaitForSingleObject(gameHandle_, 0) == WAIT_OBJECT_0;
}

void PictureLink::shutdown() {
    if (gameHandle_) CloseHandle(gameHandle_);
    gameHandle_ = nullptr;
    if (!device_) return;
    close();
    if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    if (block_) UnmapViewOfFile(block_);
    block_ = nullptr;
    if (mapping_) CloseHandle(mapping_);
    mapping_ = nullptr;
}

int PictureLink::takeSlot() {
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        if (block_->state[i] == SWE1R_SLOT_FREE &&
            InterlockedCompareExchange(word(block_->state[i]), SWE1R_SLOT_WRITING, SWE1R_SLOT_FREE) == SWE1R_SLOT_FREE) {
            return i;
        }
    }
    // None free: the oldest picture the game has not taken yet (a newer one is READY or coming).
    int oldest = -1;
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        if (block_->state[i] != SWE1R_SLOT_READY) continue;
        if (oldest < 0 || int32_t(block_->sequence[i] - block_->sequence[oldest]) < 0) oldest = i;
    }
    if (oldest >= 0 &&
        InterlockedCompareExchange(word(block_->state[oldest]), SWE1R_SLOT_WRITING, SWE1R_SLOT_READY) == SWE1R_SLOT_READY) {
        return oldest;
    }
    return -1;
}

template <typename Record> void PictureLink::submit(Gpu& gpu, Record record) {
    if (!block_ || generation_ == 0 || block_->generation != generation_) return;
    const int index = takeSlot();
    if (index < 0) return;
    Slot& slot = slots_[index];
    VK_CHECK(vkResetFences(device_, 1, &slot.fence));
    VK_CHECK(vkResetCommandBuffer(slot.cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(slot.cmd, &beginInfo));
    // From the game (their old contents are not needed), and the frame finished on this queue.
    VkImageMemoryBarrier2 barriers[3]{};
    const VkImage images[3] = {slot.image, slot.depthImage, slot.overlayImage};
    for (int i = 0; i < 3; ++i) {
        VkImageMemoryBarrier2& barrier = barriers[i];
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        barrier.dstQueueFamilyIndex = gpu.queueFamily;
        barrier.image = images[i];
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    VkMemoryBarrier2 frameDone{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    frameDone.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    frameDone.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    frameDone.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    frameDone.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &frameDone;
    dependency.imageMemoryBarrierCount = 3;
    dependency.pImageMemoryBarriers = barriers;
    vkCmdPipelineBarrier2(slot.cmd, &dependency);

    record(slot.cmd, slot, index);

    // Back to the game.
    for (VkImageMemoryBarrier2& barrier : barriers) {
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
        barrier.dstAccessMask = VK_ACCESS_2_NONE;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = gpu.queueFamily;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    }
    dependency.memoryBarrierCount = 0;
    vkCmdPipelineBarrier2(slot.cmd, &dependency);
    VK_CHECK(vkEndCommandBuffer(slot.cmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &slot.cmd;
    VK_CHECK(vkQueueSubmit(gpu.queue, 1, &submitInfo, slot.fence));
    slot.writing = true;
    slot.frame = pictureFrame_;
    if (!loggedFirst_) {
        std::printf("SWE1R picture: first frame handed to the game\n");
        loggedFirst_ = true;
    }
}

void PictureLink::publish(Gpu& gpu, const Picture& picture) {
    const VkExtent2D target = extent_;
    submit(gpu, [&](VkCommandBuffer cmd, Slot& slot, int index) {
        auto blit = [&](VkImage source, VkExtent2D size, VkImage image, VkFilter filter) {
            VkImageBlit region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = {int32_t(size.width), int32_t(size.height), 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstOffsets[1] = {int32_t(target.width), int32_t(target.height), 1};
            vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                           filter);
        };
        blit(picture.color, picture.colorExtent, slot.image, VK_FILTER_LINEAR);
        // Ours too, made the same way (the same texels): see kept_.
        slot.kept = -1;
        if (kept_[0].image) {
            const int k = keptNext_++ % Kept;
            keptSequence_[k] = 0;
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // (all of it written)
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = kept_[k].image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmd, &dependency);
            VkImageBlit region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = {int32_t(picture.colorExtent.width), int32_t(picture.colorExtent.height), 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstOffsets[1] = {int32_t(target.width), int32_t(target.height), 1};
            vkCmdBlitImage(cmd, picture.color, VK_IMAGE_LAYOUT_GENERAL, kept_[k].image, VK_IMAGE_LAYOUT_GENERAL, 1, &region,
                           VK_FILTER_LINEAR);
            slot.kept = k;
        }
        if (picture.depth) {
            blit(picture.depth, picture.depthExtent, slot.depthImage, VK_FILTER_NEAREST); // depths are not averaged
            for (int i = 0; i < 4; ++i) block_->depthParams[index][i] = picture.depthParams[i];
        } else {
            VkClearColorValue sky{};
            sky.float32[0] = 1.0f; // nothing hides the game's
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, slot.depthImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &sky, 1, &range);
            block_->depthParams[index][0] = 0.0f; // none
        }
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (picture.overlay) {
            blit(picture.overlay, picture.overlayExtent, slot.overlayImage, VK_FILTER_LINEAR);
        } else {
            VkClearColorValue none{};
            vkCmdClearColorImage(cmd, slot.overlayImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &none, 1, &range);
        }
    });
}

void PictureLink::publishColor(Gpu& gpu, const float rgba[4]) {
    submit(gpu, [&](VkCommandBuffer cmd, Slot& slot, int index) {
        VkClearColorValue color{};
        for (int i = 0; i < 4; ++i) color.float32[i] = rgba[i];
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, slot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        VkClearColorValue sky{};
        sky.float32[0] = 1.0f;
        vkCmdClearColorImage(cmd, slot.depthImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &sky, 1, &range);
        VkClearColorValue none{};
        vkCmdClearColorImage(cmd, slot.overlayImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &none, 1, &range);
        block_->depthParams[index][0] = 0.0f;
    });
}

PictureLink::Captured PictureLink::takeCapture(int kind) {
    Captured frame;
    kind = kind ? 1 : 0;
    if (!block_ || generation_ == 0 || block_->generation != generation_ || captureTaken_[kind] >= 0) return frame;
    // The newest READY one of the kind newer than the last of it taken.
    int newest = -1;
    uint32_t best = captureSequence_[kind];
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        if (block_->captureState[i] == SWE1R_SLOT_READY && (block_->captureKind[i] ? 1 : 0) == kind &&
            int32_t(block_->captureSequence[i] - best) > 0 && !captures_[i].reading) {
            newest = i;
            best = block_->captureSequence[i];
        }
    }
    if (newest < 0 ||
        InterlockedCompareExchange(word(block_->captureState[newest]), SWE1R_SLOT_READING, SWE1R_SLOT_READY) != SWE1R_SLOT_READY)
        return frame;
    MemoryBarrier();
    if ((block_->captureKind[newest] ? 1 : 0) != kind) { // (rewritten as another kind just before: given back)
        InterlockedCompareExchange(word(block_->captureState[newest]), SWE1R_SLOT_READY, SWE1R_SLOT_READING);
        return frame;
    }
    captureSequence_[kind] = best;
    captureTaken_[kind] = newest;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    frame.image = captures_[newest].image;
    frame.extent = extent_;
    frame.hdr = colorFormat_ == 10u;
    frame.paperWhite = block_->paperWhiteNits > 0.0f ? block_->paperWhiteNits : 200.0f;
    frame.peakNits = block_->peakNits > 0.0f ? block_->peakNits : 1000.0f;
    frame.timeUs = int64_t(double(block_->captureTime[newest]) * 1e6 / double(frequency.QuadPart));
    const uint32_t under = block_->captureUnder[newest];
    for (int k = 0; k < Kept && under; ++k)
        if (keptSequence_[k] == under && kept_[k].image) frame.under = kept_[k].image;
    return frame;
}

void PictureLink::releaseCapture(Gpu& gpu) {
    // Free once the queue has done what was submitted with them (a fence after it).
    for (int& taken : captureTaken_) {
        if (taken < 0) continue;
        CaptureSlot& slot = captures_[taken];
        taken = -1;
        VK_CHECK(vkResetFences(device_, 1, &slot.fence));
        VK_CHECK(vkQueueSubmit(gpu.queue, 0, nullptr, slot.fence));
        slot.reading = true;
    }
}

} // namespace swe1r
