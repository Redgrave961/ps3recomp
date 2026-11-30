#include "vk_depth_pack.h"

namespace vk {

bool depth_pack::create(vk_device& d, VkPipelineCache cache)
{
    m_sampler = make_sampler(d.dev, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    if (!m_sampler ||
        !push_layout(d.dev, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE },
                     VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_COMPUTE_BIT, 12, m_set, m_layout))
        return false;
    for (int v = 0; v < 2; v++)
        if (!compute_pipeline(d, cache, m_layout, [v](rsx_spv_blob* b) { return rsx_spv_depth_pack(v, b); }, m_pipe[v])) return false;
    return true;
}

void depth_pack::record(VkCommandBuffer cmd, VkImageView depth, VkImageView stencil, VkImageView out, uint32_t width, uint32_t height,
                        bool d16, bool is_float) const
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipe[d16 ? 1 : 0]);
    push_images(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout,
                { { m_sampler, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                  { m_sampler, d16 ? VK_NULL_HANDLE : stencil, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                  { VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL } });
    const uint32_t pc[3] = { width, height, is_float ? 1u : 0u };
    vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1);
}

}
