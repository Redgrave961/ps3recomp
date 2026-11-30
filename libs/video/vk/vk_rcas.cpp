#include "vk_rcas.h"

#include <algorithm>
#include <cmath>

namespace vk {

bool rcas::create(vk_device& d, VkPipelineCache cache)
{
    m_d = &d;
    m_cache = cache;
    m_sampler = make_sampler(d.dev, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    if (!m_sampler ||
        !push_layout(d.dev, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER }, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, 12, m_set,
                     m_layout))
        return false;
    m_vs = shader_module(d.dev, rsx_spv_box_down_vs);
    m_fs = shader_module(d.dev, rsx_spv_rcas_fs);
    return m_vs && m_fs;
}

VkPipeline rcas::pipeline_for(VkFormat format)
{
    for (const auto& [f, pipe] : m_pipes)
        if (f == format) return pipe;
    const VkPipeline pipe = pass_pipeline(*m_d, m_cache, m_layout, m_vs, m_fs, format);
    if (pipe) m_pipes.emplace_back(format, pipe);
    return pipe;
}

void rcas::release_target()
{
    if (m_target.image) m_retired.emplace_back(m_used, m_target);
    m_target = {};
}

void rcas::collect(uint64_t reached)
{
    const auto kept = std::remove_if(m_retired.begin(), m_retired.end(), [&](std::pair<uint64_t, pass_image>& r) {
        if (r.first > reached) return false;
        pass_image_destroy(*m_d, r.second);
        return true;
    });
    m_retired.erase(kept, m_retired.end());
}

bool rcas::ensure_target(VkFormat format, uint32_t width, uint32_t height)
{
    if (m_target.image && m_format == format && m_width == width && m_height == height) return true;
    release_target();
    if (!pass_image_create(*m_d, m_target, format, width, height,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;
    m_format = format;
    m_width = width;
    m_height = height;
    return true;
}

smaa::output rcas::record(VkCommandBuffer cmd, VkImageView src_view, VkFormat format, uint32_t width, uint32_t height, float sharpness,
                          bool for_sample, uint64_t submit_ticket, VkImage direct_img, VkImageView direct_view)
{
    const bool direct = direct_img && direct_view && !for_sample;
    if (!m_d || !src_view || !width || !height) return {};
    const VkPipeline pipe = pipeline_for(format);
    if (!pipe || (!direct && !ensure_target(format, width, height))) return {};
    if (!direct) m_used = submit_ticket;
    const VkImage out_img = direct ? direct_img : m_target.image;
    const VkImageView out_view = direct ? direct_view : m_target.view;

    barrier(cmd, { image_barrier(out_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) });
    const struct {
        float con;
        int32_t max_x, max_y;
    } pc{ std::exp2(-(2.f - 2.f * sharpness)), (int32_t)width - 1, (int32_t)height - 1 };
    draw_pass(cmd, { out_view, { width, height } }, pipe, m_layout, { { m_sampler, src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } },
              VK_SHADER_STAGE_FRAGMENT_BIT, &pc, sizeof pc);

    if (for_sample)
        barrier(cmd, { image_barrier(out_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) });
    else
        barrier(cmd, { image_barrier(out_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                                     VK_ACCESS_2_TRANSFER_READ_BIT) });
    return { out_img, out_view };
}

}
