#include "vk_smaa.h"
#include "vk_smaa_data.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vk {

namespace {

enum class stencil_use { none, write, test };

VkPipeline smaa_pipeline(vk_device& d, VkPipelineCache cache, VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, VkFormat color,
                         VkFormat stencil_format = VK_FORMAT_UNDEFINED, stencil_use stencil = stencil_use::none)
{
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    if (stencil != stencil_use::none) {
        const bool write = stencil == stencil_use::write;
        ds.stencilTestEnable = VK_TRUE;
        VkStencilOpState st{};
        st.failOp = VK_STENCIL_OP_KEEP;
        st.depthFailOp = VK_STENCIL_OP_KEEP;
        st.passOp = write ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP;
        st.compareOp = write ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL;
        st.compareMask = 0xFFu;
        st.writeMask = write ? 0xFFu : 0x00u;
        st.reference = 1u;
        ds.front = st;
        ds.back = st;
    }
    pass_state state;
    state.stencil_format = stencil_format;
    state.depth_stencil = &ds;
    return pass_pipeline(d, cache, layout, vs, fs, color, state);
}

int down_mode(float rx, float ry)
{
    if (rx <= 1.001f && ry <= 1.001f) return RSX_SPV_SSAA_COPY;
    if (std::fabs(rx - 2.f) < 0.01f && std::fabs(ry - 2.f) < 0.01f) return RSX_SPV_SSAA_HALF;
    const float r = std::max({ rx, ry, 1.f });
    if (r > 2.25f) return RSX_SPV_SSAA_BOX;
    return r * 2.f <= 3.f ? RSX_SPV_SSAA_MITCHELL6 : RSX_SPV_SSAA_MITCHELL8;
}

constexpr VkShaderStageFlags k_pc_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

}

bool smaa::create_downscale()
{
    const VkShaderModule vs = shader_module(m_d->dev, rsx_spv_ssaa_vs);
    bool ok = vs != VK_NULL_HANDLE;
    for (int mode = RSX_SPV_SSAA_COPY; ok && mode <= RSX_SPV_SSAA_MITCHELL8; mode++)
        for (int ten_bit = 0; ok && ten_bit < 2; ten_bit++) {
            const VkShaderModule fs = shader_module(m_d->dev, [&](rsx_spv_blob* b) { return rsx_spv_ssaa_fs(mode, ten_bit, b); });
            ok = fs != VK_NULL_HANDLE;
            for (size_t f = 0; ok && f < std::size(k_down_formats); f++) {
                VkFormatProperties fp{};
                vkGetPhysicalDeviceFormatProperties(m_d->gpu, k_down_formats[f], &fp);
                const bool ten = k_down_formats[f] == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || k_down_formats[f] == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
                if (ten != (ten_bit != 0) || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
                m_pipe_down[f][mode] = smaa_pipeline(*m_d, m_cache, m_layout, vs, fs, k_down_formats[f]);
                ok = m_pipe_down[f][mode] != VK_NULL_HANDLE;
            }
            if (fs) vkDestroyShaderModule(m_d->dev, fs, nullptr);
        }
    if (vs) vkDestroyShaderModule(m_d->dev, vs, nullptr);
    return ok;
}

bool smaa::create(vk_device& d, VkPipelineCache cache)
{
    m_d = &d;
    m_cache = cache;

    for (VkFormat f : { VK_FORMAT_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT }) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(d.gpu, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            m_stencil_format = f;
            m_stencil_aspect = f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
            break;
        }
    }
    m_sampler = make_sampler(d.dev, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    const VkDescriptorType sampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    if (m_stencil_format == VK_FORMAT_UNDEFINED || !m_sampler ||
        !push_layout(d.dev, { sampled, sampled, sampled }, VK_SHADER_STAGE_FRAGMENT_BIT, k_pc_stages, 16, m_set, m_layout)) {
        destroy();
        return false;
    }

    m_edge_vs = shader_module(d.dev, smaa_data::k_smaa_edge_vs, std::size(smaa_data::k_smaa_edge_vs));
    m_edge_fs = shader_module(d.dev, smaa_data::k_smaa_edge_fs, std::size(smaa_data::k_smaa_edge_fs));
    m_weight_vs = shader_module(d.dev, smaa_data::k_smaa_weight_vs, std::size(smaa_data::k_smaa_weight_vs));
    m_weight_fs = shader_module(d.dev, smaa_data::k_smaa_weight_fs, std::size(smaa_data::k_smaa_weight_fs));
    m_blend_vs = shader_module(d.dev, smaa_data::k_smaa_blend_vs, std::size(smaa_data::k_smaa_blend_vs));
    m_blend_fs = shader_module(d.dev, smaa_data::k_smaa_blend_fs, std::size(smaa_data::k_smaa_blend_fs));
    m_pipe_edge = smaa_pipeline(d, m_cache, m_layout, m_edge_vs, m_edge_fs, VK_FORMAT_R8G8_UNORM, m_stencil_format, stencil_use::write);
    m_pipe_weight = smaa_pipeline(d, m_cache, m_layout, m_weight_vs, m_weight_fs, VK_FORMAT_R8G8B8A8_UNORM, m_stencil_format, stencil_use::test);
    constexpr VkImageUsageFlags lut = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!m_blend_vs || !m_blend_fs || !m_pipe_edge || !m_pipe_weight || !create_downscale() ||
        !pass_image_create(d, m_area, VK_FORMAT_R8G8_UNORM, smaa_data::k_area_width, smaa_data::k_area_height, lut) ||
        !pass_image_create(d, m_search, VK_FORMAT_R8_UNORM, smaa_data::k_search_width, smaa_data::k_search_height, lut)) {
        destroy();
        return false;
    }

    const VkDeviceSize stage_size = sizeof(smaa_data::k_area_tex) + sizeof(smaa_data::k_search_tex);
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = stage_size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo bai{};
    bai.usage = VMA_MEMORY_USAGE_AUTO;
    bai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(d.vma, &bi, &bai, &m_lut_stage, &m_lut_stage_mem, &info) != VK_SUCCESS || !info.pMappedData) {
        destroy();
        return false;
    }
    auto* dst = static_cast<uint8_t*>(info.pMappedData);
    std::memcpy(dst, smaa_data::k_area_tex, sizeof(smaa_data::k_area_tex));
    std::memcpy(dst + sizeof(smaa_data::k_area_tex), smaa_data::k_search_tex, sizeof(smaa_data::k_search_tex));
    vmaFlushAllocation(d.vma, m_lut_stage_mem, 0, stage_size);
    return true;
}

void smaa::retire(pass_image& t)
{
    if (t.image) m_retired.emplace_back(m_used, t);
    t = {};
}

void smaa::release_targets()
{
    retire(m_edges);
    retire(m_blend);
    retire(m_stencil);
    retire(m_out);
    m_width = 0;
    m_height = 0;
    m_out_format = VK_FORMAT_UNDEFINED;
}

void smaa::collect(uint64_t reached)
{
    if (m_lut_stage && m_luts_uploaded && reached >= m_lut_upload_ticket) {
        vmaDestroyBuffer(m_d->vma, m_lut_stage, m_lut_stage_mem);
        m_lut_stage = VK_NULL_HANDLE;
        m_lut_stage_mem = nullptr;
    }
    const auto kept = std::remove_if(m_retired.begin(), m_retired.end(), [&](std::pair<uint64_t, pass_image>& r) {
        if (r.first > reached) return false;
        pass_image_destroy(*m_d, r.second);
        return true;
    });
    m_retired.erase(kept, m_retired.end());
}

void smaa::destroy()
{
    if (!m_d) return;
    release_targets();
    for (std::pair<uint64_t, pass_image>& r : m_retired) pass_image_destroy(*m_d, r.second);
    m_retired.clear();
    m_used = 0;
    pass_image_destroy(*m_d, m_area);
    pass_image_destroy(*m_d, m_search);
    if (m_lut_stage) vmaDestroyBuffer(m_d->vma, m_lut_stage, m_lut_stage_mem);
    m_lut_stage = VK_NULL_HANDLE;
    m_lut_stage_mem = nullptr;
    m_lut_upload_ticket = 0;
    m_luts_uploaded = false;
    for (auto& row : m_pipe_down)
        for (VkPipeline& pipe : row) {
            if (pipe) vkDestroyPipeline(m_d->dev, pipe, nullptr);
            pipe = VK_NULL_HANDLE;
        }
    for (const auto& [format, pipe] : m_pipe_blend) vkDestroyPipeline(m_d->dev, pipe, nullptr);
    m_pipe_blend.clear();
    for (VkPipeline* p : { &m_pipe_weight, &m_pipe_edge }) {
        if (*p) vkDestroyPipeline(m_d->dev, *p, nullptr);
        *p = VK_NULL_HANDLE;
    }
    for (VkShaderModule* m : { &m_blend_fs, &m_blend_vs, &m_weight_fs, &m_weight_vs, &m_edge_fs, &m_edge_vs }) {
        if (*m) vkDestroyShaderModule(m_d->dev, *m, nullptr);
        *m = VK_NULL_HANDLE;
    }
    if (m_layout) vkDestroyPipelineLayout(m_d->dev, m_layout, nullptr);
    if (m_set) vkDestroyDescriptorSetLayout(m_d->dev, m_set, nullptr);
    if (m_sampler) vkDestroySampler(m_d->dev, m_sampler, nullptr);
    m_layout = VK_NULL_HANDLE;
    m_set = VK_NULL_HANDLE;
    m_sampler = VK_NULL_HANDLE;
    m_d = nullptr;
}

VkPipeline smaa::blend_pipeline(VkFormat format)
{
    for (const auto& [f, pipe] : m_pipe_blend)
        if (f == format) return pipe;
    const VkPipeline pipe = smaa_pipeline(*m_d, m_cache, m_layout, m_blend_vs, m_blend_fs, format);
    if (pipe) m_pipe_blend.emplace_back(format, pipe);
    return pipe;
}

bool smaa::ensure_targets(uint32_t w, uint32_t h, VkFormat out_format, bool need_out)
{
    constexpr VkImageUsageFlags out_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    constexpr VkImageUsageFlags pass_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool base_ok = m_width == w && m_height == h && m_edges.image;
    if (base_ok && (!need_out || (m_out.image && m_out_format == out_format))) return true;
    if (base_ok) {
        retire(m_out);
        if (!pass_image_create(*m_d, m_out, out_format, w, h, out_usage)) return false;
        m_out_format = out_format;
        return true;
    }
    release_targets();
    if (!pass_image_create(*m_d, m_edges, VK_FORMAT_R8G8_UNORM, w, h, pass_usage) ||
        !pass_image_create(*m_d, m_blend, VK_FORMAT_R8G8B8A8_UNORM, w, h, pass_usage) ||
        !pass_image_create(*m_d, m_stencil, m_stencil_format, w, h, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_STENCIL_BIT) ||
        (need_out && !pass_image_create(*m_d, m_out, out_format, w, h, out_usage))) {
        release_targets();
        return false;
    }
    m_width = w;
    m_height = h;
    m_out_format = need_out ? out_format : VK_FORMAT_UNDEFINED;
    return true;
}

void smaa::upload_luts(VkCommandBuffer cmd, uint64_t submit_ticket)
{
    if (m_luts_uploaded) return;
    const auto to_copy = [](VkImage img) {
        return image_barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    };
    const auto to_read = [](VkImage img) {
        return image_barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    barrier(cmd, { to_copy(m_area.image), to_copy(m_search.image) });
    VkBufferImageCopy r{};
    r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    r.imageExtent = { smaa_data::k_area_width, smaa_data::k_area_height, 1 };
    vkCmdCopyBufferToImage(cmd, m_lut_stage, m_area.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    r.bufferOffset = sizeof(smaa_data::k_area_tex);
    r.imageExtent = { smaa_data::k_search_width, smaa_data::k_search_height, 1 };
    vkCmdCopyBufferToImage(cmd, m_lut_stage, m_search.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(cmd, { to_read(m_area.image), to_read(m_search.image) });
    m_lut_upload_ticket = submit_ticket;
    m_luts_uploaded = true;
}

smaa::output smaa::record(VkCommandBuffer cmd, VkImageView src_view, VkFormat src_format, uint32_t width, uint32_t height,
                          bool for_sample, uint64_t submit_ticket, VkImage direct_img, VkImageView direct_view)
{
    const bool direct = direct_img && direct_view && !for_sample;
    if (!m_d || !m_pipe_edge || !width || !height || !src_view) return {};
    const VkPipeline blend = blend_pipeline(src_format);
    if (!blend || !ensure_targets(width, height, src_format, !direct)) return {};
    m_used = submit_ticket;
    upload_luts(cmd, submit_ticket);
    const VkImage out_img = direct ? direct_img : m_out.image;
    const VkImageView out_view = direct ? direct_view : m_out.view;
    const float rt_metrics[4] = { 1.f / (float)width, 1.f / (float)height, (float)width, (float)height };
    const VkExtent2D extent{ width, height };
    constexpr VkPipelineStageFlags2 fragment_tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    const auto sampled = [&](VkImageView view) { return VkDescriptorImageInfo{ m_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }; };

    barrier(cmd, { image_barrier(m_edges.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
                   image_barrier(m_stencil.image, m_stencil_aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                 fragment_tests, 0, fragment_tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) });
    VkRenderingAttachmentInfo stencil{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    stencil.imageView = m_stencil.view;
    stencil.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    stencil.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    draw_pass(cmd, { m_edges.view, extent, VK_ATTACHMENT_LOAD_OP_CLEAR, {}, &stencil }, m_pipe_edge, m_layout, { sampled(src_view) },
              k_pc_stages, rt_metrics, sizeof rt_metrics);

    barrier(cmd, { image_barrier(m_edges.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
                   image_barrier(m_stencil.image, m_stencil_aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, fragment_tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                 fragment_tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT),
                   image_barrier(m_blend.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) });
    stencil.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    stencil.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    draw_pass(cmd, { m_blend.view, extent, VK_ATTACHMENT_LOAD_OP_CLEAR, {}, &stencil }, m_pipe_weight, m_layout,
              { sampled(m_edges.view), sampled(m_area.view), sampled(m_search.view) }, k_pc_stages, rt_metrics, sizeof rt_metrics);

    barrier(cmd, { image_barrier(m_blend.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
                   image_barrier(out_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) });
    draw_pass(cmd, { out_view, extent }, blend, m_layout, { sampled(src_view), sampled(m_blend.view) }, k_pc_stages, rt_metrics,
              sizeof rt_metrics);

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

bool smaa::downscale(VkCommandBuffer cmd, VkImageView src_view, uint32_t sw, uint32_t sh,
                     VkImage dst_img, VkImageView dst_view, VkFormat dst_format, VkExtent2D out)
{
    const auto fmt = std::find(std::begin(k_down_formats), std::end(k_down_formats), dst_format);
    if (!m_d || fmt == std::end(k_down_formats) || !src_view || !dst_img || !dst_view || !sw || !sh || !out.width || !out.height) return false;

    const float scale = std::min((float)out.width / (float)sw, (float)out.height / (float)sh);
    const uint32_t dw = std::min(out.width, (uint32_t)std::max(1, (int32_t)std::lround((float)sw * scale)));
    const uint32_t dh = std::min(out.height, (uint32_t)std::max(1, (int32_t)std::lround((float)sh * scale)));
    const int32_t x0 = ((int32_t)out.width - (int32_t)dw) / 2;
    const int32_t y0 = ((int32_t)out.height - (int32_t)dh) / 2;
    const bool letterboxed = dw != out.width || dh != out.height;
    const float params[4] = { 1.f / (float)sw, 1.f / (float)sh, (float)sw / (float)dw, (float)sh / (float)dh };
    const VkPipeline pipe = m_pipe_down[fmt - std::begin(k_down_formats)][down_mode(params[2], params[3])];
    if (!pipe) return false;

    barrier(cmd, { image_barrier(dst_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) });
    draw_pass(cmd, { dst_view, out, letterboxed ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE, { { x0, y0 }, { dw, dh } } },
              pipe, m_layout, { { m_sampler, src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } }, k_pc_stages, params, sizeof params);
    barrier(cmd, { image_barrier(dst_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT) });
    return true;
}

}
