#pragma once

#include <volk.h>
#include <vk_mem_alloc.h>
#include <VkBootstrap.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

struct SDL_Window;

// The source file's name alone (not the build machine's folders).
constexpr const char* vkCheckFileName(const char* path) {
    const char* name = path;
    for (const char* p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    return name;
}

#define VK_CHECK(expr)                                                                       \
    do {                                                                                     \
        VkResult vkCheckResult_ = (expr);                                                    \
        if (vkCheckResult_ != VK_SUCCESS) {                                                  \
            std::fprintf(stderr, "Vulkan error %d at %s:%d\n", (int)vkCheckResult_,          \
                         vkCheckFileName(__FILE__), __LINE__);                               \
            std::abort();                                                                    \
        }                                                                                    \
    } while (0)

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkDeviceAddress address = 0;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
};

// Owns the Vulkan instance, device, queue, allocator and swapchain.
class Gpu {
public:
    // loader: vkGetInstanceProcAddr to load Vulkan through (Streamline's proxy), or
    // nullptr for the system Vulkan loader.
    // deviceLuid: the GPU to use (the game's, whose textures are shared: 8 bytes, a Windows LUID);
    // false when it cannot path trace. presentWindow: a window (HWND) of EP1ReTraced's own to present to
    // instead of the SDL one (inside the game, the one in the game's window: HostWindow).
    bool init(SDL_Window* window, PFN_vkGetInstanceProcAddr loader, const uint8_t* deviceLuid = nullptr,
              void* presentWindow = nullptr);
    void shutdown();
    // Creates an HDR10 (PQ, Rec.2020) swapchain when wantHdr and supported, else 8-bit sRGB.
    // vsync: frames wait for the display's refresh (FIFO); off, mailbox (else immediate).
    bool createSwapchain(uint32_t width, uint32_t height, bool wantHdr, bool vsync = true);
    // Destroys the swapchain outright (createSwapchain then starts fresh, no old swapchain).
    void destroySwapchain();

    Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible,
                        VkDeviceSize alignment = 0);
    // Device-local buffer filled through a staging copy.
    Buffer createBufferWithData(const void* data, VkDeviceSize size, VkBufferUsageFlags usage);
    // Host-visible buffer filled directly (small or per-build inputs).
    Buffer createHostBufferWithData(const void* data, VkDeviceSize size, VkBufferUsageFlags usage);
    void destroyBuffer(Buffer& buffer);

    // Creates a 2D image and transitions it to VK_IMAGE_LAYOUT_GENERAL.
    Image createImage(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage);
    // The same, but false (and nothing made) when the memory is not there, instead of stopping.
    bool tryCreateImage(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage, Image& out);
    // Device-local video memory in use by EP1ReTraced and what Windows allows it (bytes; the budget
    // is an estimate without VK_EXT_memory_budget).
    void videoMemory(uint64_t& used, uint64_t& budget) const;
    bool memoryBudget = false;
    // Memory shared by Win32 handle can be opened (the game's textures, swe1r_picture.h).
    bool externalMemoryWin32 = false;
    // The path tracer as a ray tracing pipeline's ray generation shader (still tracing with ray queries): 16%
    // faster than the compute shader on an RTX 4090, the same picture (VK_KHR_ray_tracing_pipeline). Its threads regrouped after each hit (shader execution reordering,
    // VK_EXT_ray_tracing_invocation_reorder) only in the experiment's build: that cost more than it saved.
    // Its shader group handles' size and alignments.
    bool ser = false;
    // Opacity micromaps (VK_EXT_opacity_micromap): the cutouts' holes and solid parts in the acceleration
    // structures, the shaders' alpha test only along their edges (Renderer::buildOpacityMicromap; without the
    // extension the shaders test every cutout hit, as before).
    bool omm = false;
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
    void destroyImage(Image& image);

    // Records and submits a command buffer, then waits for the queue to go idle.
    void immediateSubmit(const std::function<void(VkCommandBuffer)>& record);

    vkb::Instance vkbInstance;
    vkb::PhysicalDevice vkbPhysicalDevice;
    vkb::Device vkbDevice;
    vkb::Swapchain vkbSwapchain;

    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    // Video encoding (Vulkan Video, the recordings): its own queue family, when the GPU has one, and
    // the codecs the driver encodes.
    VkQueue encodeQueues[2] = {}; // (each an encoder of its own where the GPU has two; else the same one twice)
    uint32_t encodeQueueFamily = UINT32_MAX;
    bool encodeH264 = false, encodeH265 = false, encodeAV1 = false;
    VmaAllocator allocator = nullptr;
    VkCommandPool uploadPool = VK_NULL_HANDLE;

    float timestampPeriodNs = 1.0f;
    std::vector<VkImage> swapchainImages;
    bool hdrSupported = false; // surface offers a 10-bit HDR10/ST2084 format
    bool hdrActive = false;    // current swapchain uses it
    VkSurfaceFormatKHR hdr10Format{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
};

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkPipelineStageFlags2 srcStage,
                  VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                  VkAccessFlags2 dstAccess, VkImageLayout oldLayout, VkImageLayout newLayout);

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                   VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess);
