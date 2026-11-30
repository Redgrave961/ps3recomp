#pragma once

#include "vk_smaa.h"

#include <utility>
#include <vector>

namespace vk {

class rcas {
public:
    bool create(vk_device& d, VkPipelineCache cache);
    void release_target();
    void collect(uint64_t reached);
    smaa::output record(VkCommandBuffer cmd, VkImageView src_view, VkFormat format, uint32_t width, uint32_t height, float sharpness,
                        bool for_sample, uint64_t submit_ticket, VkImage direct_img = VK_NULL_HANDLE, VkImageView direct_view = VK_NULL_HANDLE);

private:
    struct retired_target {
        uint64_t at;
        VkImage image;
        VmaAllocation mem;
        VkImageView view;
    };

    VkPipeline pipeline_for(VkFormat format);
    bool ensure_target(VkFormat format, uint32_t width, uint32_t height);

    vk_device* m_d = nullptr;
    VkPipelineCache m_cache = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkShaderModule m_vs = VK_NULL_HANDLE;
    VkShaderModule m_fs = VK_NULL_HANDLE;
    std::vector<std::pair<VkFormat, VkPipeline>> m_pipes;
    VkImage m_image = VK_NULL_HANDLE;
    VmaAllocation m_mem = nullptr;
    VkImageView m_view = VK_NULL_HANDLE;
    VkFormat m_format = VK_FORMAT_UNDEFINED;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    uint64_t m_used = 0;
    std::vector<retired_target> m_retired;
};

}
