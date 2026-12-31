#include "gpu.h"

#include <cstdlib>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstring>

bool Gpu::init(SDL_Window* window, PFN_vkGetInstanceProcAddr loader, const uint8_t* deviceLuid, void* presentWindow) {
    if (loader) volkInitializeCustom(loader);
    else VK_CHECK(volkInitialize());

    vkb::InstanceBuilder instanceBuilder = loader ? vkb::InstanceBuilder(loader) : vkb::InstanceBuilder();
    instanceBuilder.set_app_name("EP1ReTraced").require_api_version(1, 3, 0);
    Uint32 sdlExtensionCount = 0;
    const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlExtensionCount);
    for (Uint32 i = 0; i < sdlExtensionCount; ++i) {
        instanceBuilder.enable_extension(sdlExtensions[i]);
    }
    // Exposes HDR color spaces (HDR10/PQ) on the surface.
    auto systemInfo = loader ? vkb::SystemInfo::get_system_info(loader) : vkb::SystemInfo::get_system_info();
    if (systemInfo && systemInfo->is_extension_available(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
        instanceBuilder.enable_extension(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }
#ifndef NDEBUG
    instanceBuilder.request_validation_layers(true).use_default_debug_messenger();
#endif
    auto instanceResult = instanceBuilder.build();
    if (!instanceResult) {
        std::fprintf(stderr, "Failed to create Vulkan instance: %s\n",
                     instanceResult.error().message().c_str());
        return false;
    }
    vkbInstance = instanceResult.value();
    instance = vkbInstance.instance;
    volkLoadInstance(instance);

    // Create the surface through volk rather than SDL's own loader so that it goes
    // through the same (possibly Streamline-proxied) entry points as the swapchain.
    VkWin32SurfaceCreateInfoKHR surfaceInfo{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    SDL_PropertiesID windowProps = SDL_GetWindowProperties(window);
    surfaceInfo.hwnd = presentWindow ? static_cast<HWND>(presentWindow)
                                     : static_cast<HWND>(SDL_GetPointerProperty(windowProps, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    surfaceInfo.hinstance =
        static_cast<HINSTANCE>(SDL_GetPointerProperty(windowProps, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr));
    if (vkCreateWin32SurfaceKHR(instance, &surfaceInfo, nullptr, &surface) != VK_SUCCESS) {
        std::fprintf(stderr, "Failed to create Win32 surface\n");
        return false;
    }

    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features13.synchronization2 = VK_TRUE;
    features13.privateData = VK_TRUE;      // used by Streamline
    features13.dynamicRendering = VK_TRUE; // ImGui draws the UI layer with dynamic rendering
    VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    features12.bufferDeviceAddress = VK_TRUE;
    features12.scalarBlockLayout = VK_TRUE;
    // The mesh textures as an array of sampled images, each material its own (Renderer: buildMeshImages).
    features12.runtimeDescriptorArray = VK_TRUE;
    features12.descriptorBindingPartiallyBound = VK_TRUE;
    features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    asFeatures.accelerationStructure = VK_TRUE;
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    rayQueryFeatures.rayQuery = VK_TRUE;

    VkPhysicalDeviceFeatures features10{};
    features10.shaderStorageImageExtendedFormats = VK_TRUE; // rg16f motion vectors
    features10.samplerAnisotropy = VK_TRUE;                 // the textures' anisotropic filtering

    vkb::PhysicalDeviceSelector selector(vkbInstance);
    auto physicalResult = selector.set_minimum_version(1, 3)
                              .set_required_features(features10)
                              .set_surface(surface)
                              .set_required_features_13(features13)
                              .set_required_features_12(features12)
                              .add_required_extension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)
                              .add_required_extension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)
                              .add_required_extension(VK_KHR_RAY_QUERY_EXTENSION_NAME)
                              .add_required_extension_features(asFeatures)
                              .add_required_extension_features(rayQueryFeatures)
                              .prefer_gpu_device_type(vkb::PreferredDeviceType::discrete)
                              .select_devices();
    if (!physicalResult || physicalResult.value().empty()) {
        std::fprintf(stderr, "No GPU with Vulkan 1.3 + ray query support: %s\n",
                     physicalResult ? "none found" : physicalResult.error().message().c_str());
        return false;
    }
    // Best match first.
    vkbPhysicalDevice = physicalResult.value()[0];
    // Inside the game: the GPU its frames are made on (the textures it shares cannot cross GPUs).
    if (deviceLuid) {
        bool found = false;
        for (const vkb::PhysicalDevice& candidate : physicalResult.value()) {
            VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            props.pNext = &ids;
            vkGetPhysicalDeviceProperties2(candidate.physical_device, &props);
            if (ids.deviceLUIDValid && std::memcmp(ids.deviceLUID, deviceLuid, VK_LUID_SIZE) == 0) {
                vkbPhysicalDevice = candidate;
                found = true;
            }
        }
        if (!found) {
            std::fprintf(stderr, "The game's GPU cannot path trace (no Vulkan 1.3 with ray queries on it): EP1ReTraced stops\n");
            return false;
        }
    }
    physicalDevice = vkbPhysicalDevice.physical_device;
    // Streamline's Reflex enables VK_NV_low_latency2, which depends on present id.
    VkPhysicalDevicePresentIdFeaturesKHR presentIdFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    presentIdFeatures.presentId = VK_TRUE;
    if (vkbPhysicalDevice.enable_extension_if_present(VK_KHR_PRESENT_ID_EXTENSION_NAME)) {
        vkbPhysicalDevice.enable_extension_features_if_present(presentIdFeatures);
    }
    // What Windows lets us use of the video memory (it can shrink for programs not in front).
    memoryBudget = vkbPhysicalDevice.enable_extension_if_present(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    externalMemoryWin32 = vkbPhysicalDevice.enable_extension_if_present(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
    {
        // Shader execution reordering: a ray tracing pipeline (its ray generation shader alone, still tracing with
        // ray queries) and the reorder extension.
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        rtFeatures.rayTracingPipeline = VK_TRUE;
        VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT serFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_FEATURES_EXT};
        serFeatures.rayTracingInvocationReorder = VK_TRUE;
        if (vkbPhysicalDevice.is_extension_present(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
            ser = vkbPhysicalDevice.enable_extension_if_present(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) &&
                  vkbPhysicalDevice.enable_extension_features_if_present(rtFeatures);
            // (the reorder itself only for the experiment, EP1RETRACED_SER_NOREORDER left out of the shader's build)
            if (ser && vkbPhysicalDevice.enable_extension_if_present(VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME))
                vkbPhysicalDevice.enable_extension_features_if_present(serFeatures);
        }
        std::printf("Path tracer as a ray tracing pipeline: %s\n", ser ? "yes" : "not available");
    }
    {
        VkPhysicalDeviceOpacityMicromapFeaturesEXT ommFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
        ommFeatures.micromap = VK_TRUE;
        omm = vkbPhysicalDevice.is_extension_present(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME) &&
              vkbPhysicalDevice.enable_extension_if_present(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME) &&
              vkbPhysicalDevice.enable_extension_features_if_present(ommFeatures);
        std::printf("Opacity micromaps: %s\n", omm ? "available" : "not available (the shaders test every cutout)");
    }
    // Recordings: Vulkan Video encoding, the codecs the driver has.
    if (vkbPhysicalDevice.enable_extension_if_present(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) &&
        vkbPhysicalDevice.enable_extension_if_present(VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME)) {
        encodeH264 = vkbPhysicalDevice.enable_extension_if_present(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME);
        encodeH265 = vkbPhysicalDevice.enable_extension_if_present(VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME);
        encodeAV1 = vkbPhysicalDevice.enable_extension_if_present(VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME);
        if (encodeAV1) {
            VkPhysicalDeviceVideoEncodeAV1FeaturesKHR av1Features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR};
            av1Features.videoEncodeAV1 = VK_TRUE;
            encodeAV1 = vkbPhysicalDevice.enable_extension_features_if_present(av1Features);
        }
    }

    // One queue from one graphics+compute family that can present. vk-bootstrap
    // would otherwise create a queue in every family, colliding with the extra
    // queues (frame generation, optical flow) Streamline adds at device creation.
    std::vector<VkQueueFamilyProperties> families = vkbPhysicalDevice.get_queue_families();
    uint32_t graphicsFamily = UINT32_MAX;
    for (uint32_t i = 0; i < families.size() && graphicsFamily == UINT32_MAX; ++i) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, i, surface, &present);
        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) {
            graphicsFamily = i;
        }
    }
    if (graphicsFamily == UINT32_MAX) {
        std::fprintf(stderr, "No graphics queue family that can present\n");
        return false;
    }
    std::vector<vkb::CustomQueueDescription> queues = {vkb::CustomQueueDescription(graphicsFamily, {1.0f})};
    // And one in the video encoding family (the recordings).
    if (encodeH264 || encodeH265 || encodeAV1) {
        for (uint32_t i = 0; i < families.size() && encodeQueueFamily == UINT32_MAX; ++i)
            if (families[i].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) encodeQueueFamily = i;
        if (encodeQueueFamily != UINT32_MAX && encodeQueueFamily != graphicsFamily)
            queues.push_back(vkb::CustomQueueDescription(
                encodeQueueFamily, std::vector<float>(std::min(families[encodeQueueFamily].queueCount, 2u), 1.0f)));
        else if (encodeQueueFamily == UINT32_MAX)
            encodeH264 = encodeH265 = encodeAV1 = false;
    }
    auto deviceResult = vkb::DeviceBuilder(vkbPhysicalDevice).custom_queue_setup(queues).build();
    if (!deviceResult) {
        std::fprintf(stderr, "Failed to create device: %s\n", deviceResult.error().message().c_str());
        return false;
    }
    vkbDevice = deviceResult.value();
    device = vkbDevice.device;
    volkLoadDevice(device);

    queueFamily = graphicsFamily;
    vkGetDeviceQueue(device, queueFamily, 0, &queue);
    if (encodeQueueFamily != UINT32_MAX && encodeQueueFamily != graphicsFamily) {
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, families.data());
        for (uint32_t i = 0; i < 2; ++i)
            vkGetDeviceQueue(device, encodeQueueFamily, std::min(i, families[encodeQueueFamily].queueCount - 1), &encodeQueues[i]);
    } else encodeQueueFamily = UINT32_MAX, encodeH264 = encodeH265 = encodeAV1 = false; // (one family for both: not handled)
    std::printf("Video encoding: %s%s%s%s\n", encodeH264 ? "H.264 " : "", encodeH265 ? "H.265 " : "", encodeAV1 ? "AV1" : "",
                encodeH264 || encodeH265 || encodeAV1 ? "" : "none");

    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &asProperties;
    if (ser) asProperties.pNext = &rtProperties;
    vkGetPhysicalDeviceProperties2(physicalDevice, &properties);
    {
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 idProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        idProps.pNext = &ids;
        vkGetPhysicalDeviceProperties2(physicalDevice, &idProps);
        uint32_t luid[2] = {};
        if (ids.deviceLUIDValid) std::memcpy(luid, ids.deviceLUID, sizeof(luid));
        std::printf("GPU: %s (LUID %08x:%08x)\n", properties.properties.deviceName, luid[0], luid[1]);
    }
    timestampPeriodNs = properties.properties.limits.timestampPeriod;

    VmaVulkanFunctions vmaFunctions{};
    vmaFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vmaFunctions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo allocatorInfo{};
    allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
                          (memoryBudget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0);
    allocatorInfo.physicalDevice = physicalDevice;
    allocatorInfo.device = device;
    allocatorInfo.instance = instance;
    allocatorInfo.vulkanApiVersion = VK_API_VERSION_1_3;
    allocatorInfo.pVulkanFunctions = &vmaFunctions;
    VK_CHECK(vmaCreateAllocator(&allocatorInfo, &allocator));

    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamily;
    VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &uploadPool));

    uint32_t formatCount = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, formats.data()));
    for (const VkSurfaceFormatKHR& format : formats) {
        if (format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
            (format.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
             format.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) {
            hdr10Format = format;
            hdrSupported = true;
            break;
        }
    }
    std::printf("HDR10 swapchain: %s\n", hdrSupported ? "supported" : "not supported");
    return true;
}

void Gpu::shutdown() {
    if (device) {
        vkDeviceWaitIdle(device);
        vkDestroyCommandPool(device, uploadPool, nullptr);
        vmaDestroyAllocator(allocator);
        if (vkbSwapchain.swapchain) {
            vkb::destroy_swapchain(vkbSwapchain);
        }
        vkb::destroy_device(vkbDevice);
    }
    if (surface) {
        vkDestroySurfaceKHR(instance, surface, nullptr);
    }
    if (instance) {
        vkb::destroy_instance(vkbInstance);
    }
}

void Gpu::destroySwapchain() {
    if (vkbSwapchain.swapchain) vkb::destroy_swapchain(vkbSwapchain);
    vkbSwapchain = {};
    swapchainImages.clear();
}

bool Gpu::createSwapchain(uint32_t width, uint32_t height, bool wantHdr, bool vsync) {
    // A window hidden or minimised for a moment has no size to present to (its surface says
    // 0 x 0): no swapchain then (the caller tries again), not one with empty images.
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) == VK_SUCCESS &&
        (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)) {
        return false;
    }
    vkb::Swapchain oldSwapchain = vkbSwapchain;
    const VkSurfaceFormatKHR sdrFormat{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    auto result = vkb::SwapchainBuilder(vkbDevice)
                      .set_old_swapchain(oldSwapchain)
                      .set_desired_format(wantHdr && hdrSupported ? hdr10Format : sdrFormat)
                      .add_fallback_format(sdrFormat)
                      .add_fallback_format({VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
                      .set_desired_present_mode(vsync ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR)
                      .add_fallback_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR)
                      .add_fallback_present_mode(VK_PRESENT_MODE_FIFO_KHR)
                      // We only blit into it; frame generation also creates views of its
                      // internal copies of the backbuffers, which need view-compatible usage.
                      .set_image_usage_flags(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
                      .set_desired_extent(width, height)
                      .build();
    if (!result) {
        std::fprintf(stderr, "Failed to create swapchain: %s\n", result.error().message().c_str());
        return false;
    }
    if (oldSwapchain.swapchain) {
        vkb::destroy_swapchain(oldSwapchain);
    }
    vkbSwapchain = result.value();
    swapchainImages = vkbSwapchain.get_images().value();
    hdrActive = vkbSwapchain.color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT;
    return true;
}

Buffer Gpu::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible,
                         VkDeviceSize alignment) {
    Buffer buffer;
    buffer.size = size;

    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = size;
    bufferInfo.usage = usage;
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    if (hostVisible) {
        allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                          VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo info{};
    if (alignment > 0) {
        VK_CHECK(vmaCreateBufferWithAlignment(allocator, &bufferInfo, &allocInfo, alignment,
                                              &buffer.buffer, &buffer.allocation, &info));
    } else {
        VK_CHECK(vmaCreateBuffer(allocator, &bufferInfo, &allocInfo, &buffer.buffer,
                                 &buffer.allocation, &info));
    }
    buffer.mapped = info.pMappedData;

    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        VkBufferDeviceAddressInfo addressInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addressInfo.buffer = buffer.buffer;
        buffer.address = vkGetBufferDeviceAddress(device, &addressInfo);
    }
    return buffer;
}

Buffer Gpu::createBufferWithData(const void* data, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer staging = createHostBufferWithData(data, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Buffer buffer = createBuffer(size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferCopy region{0, 0, size};
        vkCmdCopyBuffer(cmd, staging.buffer, buffer.buffer, 1, &region);
    });
    destroyBuffer(staging);
    return buffer;
}

Buffer Gpu::createHostBufferWithData(const void* data, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer buffer = createBuffer(size, usage, true);
    std::memcpy(buffer.mapped, data, size);
    VK_CHECK(vmaFlushAllocation(allocator, buffer.allocation, 0, VK_WHOLE_SIZE));
    return buffer;
}

void Gpu::destroyBuffer(Buffer& buffer) {
    if (buffer.buffer) {
        vmaDestroyBuffer(allocator, buffer.buffer, buffer.allocation);
    }
    buffer = {};
}

void Gpu::videoMemory(uint64_t& used, uint64_t& budget) const {
    used = budget = 0;
    if (!allocator) return;
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(allocator, &props);
    for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
        if (!(props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        used += budgets[h].usage;
        budget += budgets[h].budget;
    }
}

bool Gpu::tryCreateImage(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage, Image& out) {
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {extent.width, extent.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkResult result = vmaCreateImage(allocator, &imageInfo, &allocInfo, &image, &allocation, nullptr);
    if (result != VK_SUCCESS) {
        uint64_t used, budget;
        videoMemory(used, budget);
        std::printf("Could not create a %ux%u image (Vulkan error %d); video memory %.0f of %.0f MB\n", extent.width,
                    extent.height, int(result), double(used) / 1048576.0, double(budget) / 1048576.0);
        return false;
    }
    vmaDestroyImage(allocator, image, allocation);
    out = createImage(format, extent, usage);
    return true;
}

Image Gpu::createImage(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage) {
    Image image;
    image.format = format;
    image.extent = extent;

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {extent.width, extent.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    VkResult created = vmaCreateImage(allocator, &imageInfo, &allocInfo, &image.image, &image.allocation, nullptr);
    if (created != VK_SUCCESS) {
        uint64_t used, budget;
        videoMemory(used, budget);
        std::printf("Out of video memory creating a %ux%u image: %.0f of %.0f MB used\n", extent.width, extent.height,
                    double(used) / 1048576.0, double(budget) / 1048576.0);
    }
    VK_CHECK(created);

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &image.view));

    immediateSubmit([&](VkCommandBuffer cmd) {
        imageBarrier(cmd, image.image, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    });
    return image;
}

void Gpu::destroyImage(Image& image) {
    if (image.image) {
        vkDestroyImageView(device, image.view, nullptr);
        vmaDestroyImage(allocator, image.image, image.allocation);
    }
    image = {};
}

void Gpu::immediateSubmit(const std::function<void(VkCommandBuffer)>& record) {
    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = uploadPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VK_CHECK(vkAllocateCommandBuffers(device, &allocInfo, &cmd));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));
    record(cmd);
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    VK_CHECK(vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue));
    vkFreeCommandBuffers(device, uploadPool, 1, &cmd);
}

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkPipelineStageFlags2 srcStage,
                  VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                  VkAccessFlags2 dstAccess, VkImageLayout oldLayout, VkImageLayout newLayout) {
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStage;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
}

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                   VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStage;
    barrier.dstAccessMask = dstAccess;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
}
