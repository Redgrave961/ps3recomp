#pragma once

#include "vk_pass.h"
#include "vk_smaa.h"

#include <utility>
#include <vector>

namespace vk {

class rcas {
public:
    bool create(vk_device& d);
    void release_target();
    void collect(uint64_t reached);
    smaa::output record(VkCommandBuffer cmd, VkImageView src_view, VkFormat format, uint32_t width, uint32_t height, float sharpness,
                        bool for_sample, uint64_t submit_ticket, VkImage direct_img = VK_NULL_HANDLE, VkImageView direct_view = VK_NULL_HANDLE);

private:
    bool ensure_target(VkFormat format, uint32_t width, uint32_t height);

    vk_device* m_d = nullptr;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkPipeline m_pipes[std::size(k_post_formats)]{};
    pass_image m_target;
    VkFormat m_format = VK_FORMAT_UNDEFINED;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    uint64_t m_used = 0;
    std::vector<std::pair<uint64_t, pass_image>> m_retired;
};

}
