#pragma once

#include "vk_device.h"
#include "vk_formats.h"
#include "../rsx_spirv.h"

#include <initializer_list>
#include <iterator>

namespace vk {

struct pass_image {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation mem = nullptr;
    VkImageView view = VK_NULL_HANDLE;
};

struct pass_state {
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkPipelineColorBlendAttachmentState* blend = nullptr;
    VkFormat stencil_format = VK_FORMAT_UNDEFINED;
    const VkPipelineDepthStencilStateCreateInfo* depth_stencil = nullptr;
};

struct pass_target {
    VkImageView view = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkRect2D viewport{};
    const VkRenderingAttachmentInfo* stencil = nullptr;
};

VkShaderModule shader_module(VkDevice dev, const uint32_t* words, size_t count);

template <class Build> VkShaderModule shader_module(VkDevice dev, Build&& build)
{
    rsx_spv_blob blob{};
    const VkShaderModule mod = build(&blob) == 0 ? shader_module(dev, blob.words, blob.count) : VK_NULL_HANDLE;
    rsx_spv_blob_free(&blob);
    return mod;
}

VkSampler make_sampler(VkDevice dev, VkFilter filter, VkSamplerAddressMode address);
bool push_layout(VkDevice dev, std::initializer_list<VkDescriptorType> bindings, VkShaderStageFlags stages, VkShaderStageFlags pc_stages,
                 uint32_t pc_size, VkDescriptorSetLayout& set, VkPipelineLayout& layout);
bool compute_pipeline(vk_device& d, VkPipelineLayout layout, VkShaderModule mod, VkPipeline& out);

template <class Build> bool compute_pipeline(vk_device& d, VkPipelineLayout layout, Build&& build, VkPipeline& out)
{
    return compute_pipeline(d, layout, shader_module(d.dev, build), out);
}

VkPipeline pass_pipeline(vk_device& d, VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, VkFormat color, const pass_state& state = {});
bool overlay_pipelines(vk_device& d, VkPipelineLayout layout, VkPipeline (&out)[std::size(k_present_formats)]);
bool pass_image_create(vk_device& d, pass_image& img, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage,
                       VkImageAspectFlags view_aspect = VK_IMAGE_ASPECT_COLOR_BIT);
void pass_image_destroy(vk_device& d, pass_image& img);

VkImageMemoryBarrier2 image_barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout,
                                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                                    VkAccessFlags2 dst_access);
void barrier(VkCommandBuffer cmd, std::initializer_list<VkImageMemoryBarrier2> barriers);
void transition(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout,
                VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
void push_images(VkCommandBuffer cmd, VkPipelineBindPoint bind, VkPipelineLayout layout, std::initializer_list<VkDescriptorImageInfo> images);
void begin_pass(VkCommandBuffer cmd, const pass_target& target);
void draw(VkCommandBuffer cmd, VkPipeline pipe, VkPipelineLayout layout, std::initializer_list<VkDescriptorImageInfo> images, VkShaderStageFlags pc_stages,
          const void* pc, uint32_t pc_size, uint32_t vertices = 3);
void draw_pass(VkCommandBuffer cmd, const pass_target& target, VkPipeline pipe, VkPipelineLayout layout,
               std::initializer_list<VkDescriptorImageInfo> images, VkShaderStageFlags pc_stages, const void* pc, uint32_t pc_size,
               uint32_t vertices = 3);

}
