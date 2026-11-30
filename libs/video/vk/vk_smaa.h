#pragma once

#include "vk_device.h"
#include "../rsx_spirv.h"

#include <iterator>
#include <utility>
#include <vector>

namespace vk {

class smaa {
public:
    struct output {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };

    bool create(vk_device& d, VkPipelineCache cache = VK_NULL_HANDLE);
    void destroy();
    void release_targets();
    void collect(uint64_t reached);

    output record(VkCommandBuffer cmd, VkImageView src_view, VkFormat src_format, uint32_t width, uint32_t height,
                  bool for_sample, uint64_t submit_ticket,
                  VkImage direct_img = VK_NULL_HANDLE, VkImageView direct_view = VK_NULL_HANDLE);

    bool downscale(VkCommandBuffer cmd, VkImageView src_view, uint32_t sw, uint32_t sh,
                   VkImage dst_img, VkImageView dst_view, VkFormat dst_format, VkExtent2D out);

private:
    struct tex {
        VkImage handle = VK_NULL_HANDLE;
        VmaAllocation mem = nullptr;
        VkImageView view = VK_NULL_HANDLE;
    };

    bool create_image(tex& out, VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags view_aspect);
    void destroy_image(tex& t);
    void retire(tex& t);
    bool ensure_targets(uint32_t w, uint32_t h, VkFormat out_format, bool need_out);
    VkPipeline blend_pipeline(VkFormat format);
    bool upload_luts(VkCommandBuffer cmd, uint64_t submit_ticket);
    bool create_downscale();

    static constexpr VkFormat k_down_formats[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM,
                                                   VK_FORMAT_R8G8B8A8_UNORM };

    vk_device* m_d = nullptr;
    VkPipelineCache m_cache = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkShaderModule m_edge_vs = VK_NULL_HANDLE;
    VkShaderModule m_edge_fs = VK_NULL_HANDLE;
    VkShaderModule m_weight_vs = VK_NULL_HANDLE;
    VkShaderModule m_weight_fs = VK_NULL_HANDLE;
    VkShaderModule m_blend_vs = VK_NULL_HANDLE;
    VkShaderModule m_blend_fs = VK_NULL_HANDLE;
    VkPipeline m_pipe_edge = VK_NULL_HANDLE;
    VkPipeline m_pipe_weight = VK_NULL_HANDLE;
    std::vector<std::pair<VkFormat, VkPipeline>> m_pipe_blend;
    VkPipeline m_pipe_down[std::size(k_down_formats)][RSX_SPV_SSAA_MITCHELL8 + 1] = {};

    VkFormat m_stencil_format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags m_stencil_aspect = VK_IMAGE_ASPECT_STENCIL_BIT;

    tex m_area;
    tex m_search;
    VkBuffer m_lut_stage = VK_NULL_HANDLE;
    VmaAllocation m_lut_stage_mem = nullptr;
    uint64_t m_lut_upload_ticket = 0;
    bool m_luts_uploaded = false;

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    VkFormat m_out_format = VK_FORMAT_UNDEFINED;
    tex m_edges;
    tex m_blend;
    tex m_stencil;
    tex m_out;
    uint64_t m_used = 0;
    std::vector<std::pair<uint64_t, tex>> m_retired;
};

}
