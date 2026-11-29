#pragma once

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <volk.h>
#include <vk_mem_alloc.h>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define VK_TRY(expr) \
    do { const VkResult vk_try_r = (expr); if (vk_try_r != VK_SUCCESS) { std::fprintf(stderr, "[vk] %s failed: %d\n", #expr, (int)vk_try_r); return false; } } while (0)

struct vk_caps {
    bool validation;
    bool push_descriptor;
    bool dynamic_state3;
    bool pipeline_library;
    bool custom_border_color;
    bool custom_border_without_format;
    bool border_color_swizzle;
    bool depth_clip_enable;
    bool provoking_vertex;
    bool maintenance5;
    bool memory_budget;
    bool buffer_address;
    bool fifo_latest_ready;
    bool present_id;
    bool present_wait;
    bool mirror_clamp_to_edge;
    bool rgba16_unorm;
    bool r8_srgb;
    bool r8g8_srgb;
    bool bgra8_snorm;
    bool r16g16_snorm;
    bool r16_uint_storage;
    bool placeholder_color;
    uint32_t max_custom_border_samplers;
};

struct vk_device {
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::mutex queue_lock;
    uint32_t family = 0;
    VmaAllocator vma = nullptr;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceDriverProperties driver{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceFeatures2 features{};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT* dynamic_state2 = nullptr;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT* dynamic_state3 = nullptr;
    vk_caps caps{};
    uint8_t luid[8]{};
    bool luid_valid = false;
    std::vector<std::unique_ptr<uint8_t[]>> chain;
    std::string unsupported;
    void (*fatal)(VkResult result, const char* call) = nullptr;
};

bool vk_instance_create(vk_device& d, const char* const* extensions, uint32_t count, const std::vector<std::string>& optional);
bool vk_device_create(vk_device& d, VkSurfaceKHR surface, const std::function<std::vector<std::string>(VkPhysicalDevice)>& optional);
[[noreturn]] void vk_fatal(const vk_device& d, VkResult result, const char* call);
inline void vk_must(const vk_device& d, VkResult result, const char* call)
{
    if (result != VK_SUCCESS) vk_fatal(d, result, call);
}
void vk_wait(const vk_device& d, VkSemaphore timeline, uint64_t value);
uint64_t vk_reached(const vk_device& d, VkSemaphore timeline);
void vk_submit(vk_device& d, const VkSubmitInfo2& submit);
