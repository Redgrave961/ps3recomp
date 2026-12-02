#include "vk_pass.h"

namespace vk {

bool format_has(VkPhysicalDevice gpu, VkFormat f, VkFormatFeatureFlags need)
{
    if (f == VK_FORMAT_UNDEFINED) return true;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
    return (fp.optimalTilingFeatures & need) == need;
}

VkShaderModule shader_module(VkDevice dev, const uint32_t* words, size_t count)
{
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = count * sizeof(uint32_t);
    ci.pCode = words;
    VkShaderModule mod = VK_NULL_HANDLE;
    return vkCreateShaderModule(dev, &ci, nullptr, &mod) == VK_SUCCESS ? mod : VK_NULL_HANDLE;
}

VkSampler make_sampler(VkDevice dev, VkFilter filter, VkSamplerAddressMode address)
{
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = filter;
    si.minFilter = filter;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address;
    si.addressModeV = address;
    si.addressModeW = address;
    VkSampler sampler = VK_NULL_HANDLE;
    return vkCreateSampler(dev, &si, nullptr, &sampler) == VK_SUCCESS ? sampler : VK_NULL_HANDLE;
}

bool push_layout(VkDevice dev, std::initializer_list<VkDescriptorType> bindings, VkShaderStageFlags stages, VkShaderStageFlags pc_stages,
                 uint32_t pc_size, VkDescriptorSetLayout& set, VkPipelineLayout& layout)
{
    VkDescriptorSetLayoutBinding b[4]{};
    uint32_t n = 0;
    for (VkDescriptorType type : bindings) {
        b[n] = { n, type, 1, stages, nullptr };
        n++;
    }
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = n;
    li.pBindings = b;
    VK_TRY(vkCreateDescriptorSetLayout(dev, &li, nullptr, &set));
    const VkPushConstantRange pc{ pc_stages, 0, pc_size };
    VkPipelineLayoutCreateInfo pi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &set;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pc;
    VK_TRY(vkCreatePipelineLayout(dev, &pi, nullptr, &layout));
    return true;
}

bool compute_pipeline(vk_device& d, VkPipelineLayout layout, VkShaderModule mod, VkPipeline& out)
{
    if (!mod) return false;
    VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main" };
    ci.layout = layout;
    const VkResult r = vk_create_pipeline(d, ci, out);
    vkDestroyShaderModule(d.dev, mod, nullptr);
    VK_TRY(r);
    return true;
}

VkPipeline pass_pipeline(vk_device& d, VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs, VkFormat color, const pass_state& state)
{
    if (!vs || !fs) return VK_NULL_HANDLE;
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr },
    };
    const VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = state.topology;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState opaque{};
    opaque.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = state.blend ? state.blend : &opaque;
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &color;
    ri.stencilAttachmentFormat = state.stencil_format;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri };
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = state.depth_stencil;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    return vk_create_pipeline(d, gi, pipe) == VK_SUCCESS ? pipe : VK_NULL_HANDLE;
}

bool overlay_pipelines(vk_device& d, VkPipelineLayout layout, VkPipeline (&out)[std::size(k_present_formats)])
{
    const VkShaderModule vs = shader_module(d.dev, rsx_spv_overlay_vs);
    const VkShaderModule fs = shader_module(d.dev, rsx_spv_overlay_fs);
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    pass_state state;
    state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    state.blend = &ba;
    for (size_t i = 0; i < std::size(k_present_formats); i++)
        if (format_has(d.gpu, k_present_formats[i], VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
            out[i] = pass_pipeline(d, layout, vs, fs, k_present_formats[i], state);
    if (vs) vkDestroyShaderModule(d.dev, vs, nullptr);
    if (fs) vkDestroyShaderModule(d.dev, fs, nullptr);
    return vs && fs;
}

bool pass_image_create(vk_device& d, pass_image& img, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage,
                       VkImageAspectFlags view_aspect)
{
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = { width, height, 1 };
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    img = {};
    VK_TRY(vmaCreateImage(d.vma, &ii, &ai, &img.image, &img.mem, nullptr));
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = { view_aspect, 0, 1, 0, 1 };
    if (vkCreateImageView(d.dev, &vi, nullptr, &img.view) != VK_SUCCESS) {
        vmaDestroyImage(d.vma, img.image, img.mem);
        img = {};
        return false;
    }
    return true;
}

void pass_image_destroy(vk_device& d, pass_image& img)
{
    if (img.view) vkDestroyImageView(d.dev, img.view, nullptr);
    if (img.image) vmaDestroyImage(d.vma, img.image, img.mem);
    img = {};
}

VkImageMemoryBarrier2 image_barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout,
                                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                                    VkAccessFlags2 dst_access)
{
    VkImageMemoryBarrier2 b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = { aspect, 0, 1, 0, 1 };
    return b;
}

void barrier(VkCommandBuffer cmd, std::initializer_list<VkImageMemoryBarrier2> barriers)
{
    VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    dep.imageMemoryBarrierCount = (uint32_t)barriers.size();
    dep.pImageMemoryBarriers = barriers.begin();
    vkCmdPipelineBarrier2(cmd, &dep);
}

void transition(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout,
                VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
    barrier(cmd, { image_barrier(img, aspect, old_layout, new_layout, src_stage, src_access, dst_stage, dst_access) });
}

void push_images(VkCommandBuffer cmd, VkPipelineBindPoint bind, VkPipelineLayout layout, std::initializer_list<VkDescriptorImageInfo> images)
{
    VkWriteDescriptorSet w[4]{};
    uint32_t n = 0, binding = 0;
    for (const VkDescriptorImageInfo& img : images) {
        if (img.imageView) {
            w[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, binding, 0, 1,
                     img.sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &img, nullptr, nullptr };
            n++;
        }
        binding++;
    }
    vkCmdPushDescriptorSetKHR(cmd, bind, layout, 0, n, w);
}

void begin_pass(VkCommandBuffer cmd, const pass_target& target)
{
    VkRenderingAttachmentInfo ca{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    ca.imageView = target.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = target.load;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = { { 0, 0 }, target.extent };
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    ri.pStencilAttachment = target.stencil;
    const VkRect2D rect = target.viewport.extent.width ? target.viewport : ri.renderArea;
    const VkViewport vp{ (float)rect.offset.x, (float)rect.offset.y, (float)rect.extent.width, (float)rect.extent.height, 0.f, 1.f };
    vkCmdBeginRendering(cmd, &ri);
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &rect);
}

void draw(VkCommandBuffer cmd, VkPipeline pipe, VkPipelineLayout layout, std::initializer_list<VkDescriptorImageInfo> images, VkShaderStageFlags pc_stages,
          const void* pc, uint32_t pc_size, uint32_t vertices)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    push_images(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, images);
    vkCmdPushConstants(cmd, layout, pc_stages, 0, pc_size, pc);
    vkCmdDraw(cmd, vertices, 1, 0, 0);
}

void draw_pass(VkCommandBuffer cmd, const pass_target& target, VkPipeline pipe, VkPipelineLayout layout,
               std::initializer_list<VkDescriptorImageInfo> images, VkShaderStageFlags pc_stages, const void* pc, uint32_t pc_size,
               uint32_t vertices)
{
    begin_pass(cmd, target);
    draw(cmd, pipe, layout, images, pc_stages, pc, pc_size, vertices);
    vkCmdEndRendering(cmd);
}

}
