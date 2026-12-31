// Single translation unit holding the VMA implementation. Functions are fetched
// through vkGetInstanceProcAddr/vkGetDeviceProcAddr provided by volk.
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <volk.h>
#include <vk_mem_alloc.h>
