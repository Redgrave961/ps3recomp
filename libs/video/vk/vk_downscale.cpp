#include "vk_downscale.h"

#include <algorithm>
#include <cstring>
#include <numeric>

namespace vk {

bool downscale::create(vk_device& d)
{
    m_sampler = make_sampler(d.dev, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    if (!m_sampler ||
        !push_layout(d.dev, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE }, VK_SHADER_STAGE_COMPUTE_BIT,
                     VK_SHADER_STAGE_COMPUTE_BIT, 28, m_set, m_layout) ||
        !compute_pipeline(d, m_layout, rsx_spv_box_down, m_pipe))
        return false;
    m_linear = make_sampler(d.dev, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    if (!m_linear || !push_layout(d.dev, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER }, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                  8, m_gfx_set, m_gfx_layout))
        return true;
    VkFormat formats[k_surface_color_codes + 1];
    for (uint32_t gcm = 0; gcm < k_surface_color_codes; gcm++) formats[gcm] = surface_color_format(gcm);
    formats[k_surface_color_codes] = k_promoted_color_format;
    const VkShaderModule vs = shader_module(d.dev, rsx_spv_box_down_vs);
    for (uint32_t scale = k_min_direct_scale; scale <= k_max_direct_scale; scale++) {
        const VkShaderModule fs = shader_module(d.dev, [scale](rsx_spv_blob* b) { return rsx_spv_box_down_fs((int)scale, b); });
        for (VkFormat f : formats) {
            const bool built = std::any_of(m_gfx_pipes.begin(), m_gfx_pipes.end(), [&](const gfx_pipe& p) { return p.format == f && p.scale == scale; });
            if (built || !format_has(d.gpu, f, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
            if (const VkPipeline pipe = pass_pipeline(d, m_gfx_layout, vs, fs, f)) m_gfx_pipes.push_back({ f, scale, pipe });
        }
        if (fs) vkDestroyShaderModule(d.dev, fs, nullptr);
    }
    if (vs) vkDestroyShaderModule(d.dev, vs, nullptr);
    return true;
}

bool downscale::record_direct(VkCommandBuffer cmd, VkImageView src, VkImageView dst, VkFormat dst_format, uint32_t width, uint32_t height,
                              uint32_t scale)
{
    VkPipeline pipe = VK_NULL_HANDLE;
    for (const gfx_pipe& p : m_gfx_pipes)
        if (p.format == dst_format && p.scale == scale) pipe = p.pipe;
    if (!pipe) return false;
    const float pc[2] = { 1.f / (float)(width * scale), 1.f / (float)(height * scale) };
    draw_pass(cmd, { dst, { width, height } }, pipe, m_gfx_layout, { { m_linear, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } },
              VK_SHADER_STAGE_FRAGMENT_BIT, pc, sizeof pc);
    return true;
}

void downscale::record(VkCommandBuffer cmd, VkImageView src, VkImageView dst, uint32_t width, uint32_t height, uint32_t src_width,
                       uint32_t src_height) const
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipe);
    push_images(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout,
                { { m_sampler, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL } });
    const uint32_t gx = std::gcd(src_width, width), gy = std::gcd(src_height, height);
    const float weight = 1.f / ((float)(src_width / gx) * (float)(src_height / gy));
    uint32_t pc[7] = { width, height, src_width / gx, width / gx, src_height / gy, height / gy };
    std::memcpy(&pc[6], &weight, sizeof weight);
    vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1);
}

}
