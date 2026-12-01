#pragma once

#include "vk_device.h"

#include <cstddef>
#include <cstdint>

namespace vk {

inline constexpr VkFormat k_present_formats[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32,
                                                  VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };

inline constexpr VkFormat k_post_formats[] = { VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
                                               VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32,
                                               VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };

template <size_t N> constexpr int format_index(const VkFormat (&list)[N], VkFormat f)
{
    for (size_t i = 0; i < N; i++)
        if (list[i] == f) return (int)i;
    return -1;
}

inline constexpr uint32_t k_surface_color_codes = 17;

constexpr VkFormat surface_color_format(uint32_t gcm)
{
    switch (gcm) {
    case 1: case 2: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 3: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 9: return VK_FORMAT_R8_UNORM;
    case 10: return VK_FORMAT_R8G8_UNORM;
    case 11: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 12: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 13: return VK_FORMAT_R32_SFLOAT;
    case 14: case 15: case 16: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_B8G8R8A8_UNORM;
    }
}

inline constexpr VkFormat k_promoted_color_format = VK_FORMAT_R16G16B16A16_UNORM;

constexpr bool promotable_color_format(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_R8G8B8A8_UNORM; }

inline constexpr uint32_t k_surface_depth_codes[] = { 1, 2 };

constexpr VkFormat surface_depth_format(uint32_t gcm) { return gcm == 1 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D32_SFLOAT_S8_UINT; }

struct surface_target {
    uint32_t rsx;
    uint32_t slots;
};

inline constexpr surface_target k_surface_targets[] = { { 0x01, 0x1 }, { 0x02, 0x2 }, { 0x13, 0x3 }, { 0x17, 0x7 }, { 0x1F, 0xF } };

bool format_has(VkPhysicalDevice gpu, VkFormat f, VkFormatFeatureFlags need);

}
