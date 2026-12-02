#include "vk_pipeline.h"
#include "vk_file.h"
#include "vk_formats.h"
#include "vk_shaders.h"
#include "ps3emu/thread_name.h"

#include <algorithm>
#include <cstring>
#include <thread>
#include <unordered_set>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace vk {

namespace {

constexpr unsigned k_urgent_workers = 2;

constexpr char k_index_magic[8] = { 'V', 'K', 'P', 'I', 'P', 'E', 'I', 'X' };
constexpr uint32_t k_cache_version = 2;

struct index_header {
    char magic[8];
    uint64_t features;
    uint32_t version;
    uint8_t reserved[36];
};
static_assert(sizeof(index_header) == 56);

void lowest_priority()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
    setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
#endif
}

constexpr VkPipelineCreateFlags k_library_flags =
    VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;

uint64_t key_hash(const pipeline_key& k) { return shader_cache::hash(&k, sizeof k, 0x50495045u); }

}

void add_placeholder_colors(pipeline_key& k)
{
    uint32_t count = 1;
    for (uint32_t i = 0; i < 4; i++)
        if (k.color_format[i] != VK_FORMAT_UNDEFINED) count = i + 1u;
    for (uint32_t i = 0; i < count; i++)
        if (k.color_format[i] == VK_FORMAT_UNDEFINED) k.color_format[i] = VK_FORMAT_R8_UNORM;
}

bool library_setup::create_setup(vk_device& d)
{
    m_d = &d;

    std::vector<VkDescriptorSetLayoutBinding> buffers, textures;
    auto add = [](std::vector<VkDescriptorSetLayoutBinding>& b, uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages) {
        VkDescriptorSetLayoutBinding x{};
        x.binding = binding;
        x.descriptorType = type;
        x.descriptorCount = 1;
        x.stageFlags = stages;
        b.push_back(x);
    };
    add(buffers, RSX_SPV_BIND_VP_CONSTANTS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_VERTEX_BIT);
    add(buffers, RSX_SPV_BIND_VERTEX_LAYOUT, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_VERTEX_BIT);
    add(buffers, RSX_SPV_BIND_VERTEX_DATA, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_SHADER_STAGE_VERTEX_BIT);
    add(buffers, RSX_SPV_BIND_FP_CONSTANTS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);
    add(buffers, RSX_SPV_BIND_FP_STATE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_SHADER_STAGE_FRAGMENT_BIT);
    for (uint32_t i = 0; i < RSX_SPV_TEXTURE_UNITS; i++)
        add(textures, RSX_SPV_BIND_TEXTURE0 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_FRAGMENT_BIT);
    for (uint32_t i = 0; i < RSX_SPV_VERTEX_TEXTURE_UNITS; i++)
        add(textures, RSX_SPV_BIND_VERTEX_TEXTURE0 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_SHADER_STAGE_VERTEX_BIT);
    VkDescriptorSetLayoutCreateInfo si{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    si.bindingCount = (uint32_t)buffers.size();
    si.pBindings = buffers.data();
    VK_TRY(d.vd.vkCreateDescriptorSetLayout(d.dev, &si, nullptr, &m_sets[RSX_SPV_SET_BUFFERS]));
    si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    si.bindingCount = (uint32_t)textures.size();
    si.pBindings = textures.data();
    VK_TRY(d.vd.vkCreateDescriptorSetLayout(d.dev, &si, nullptr, &m_sets[RSX_SPV_SET_TEXTURES]));
    VkPipelineLayoutCreateInfo li{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 2;
    li.pSetLayouts = m_sets;
    VK_TRY(d.vd.vkCreatePipelineLayout(d.dev, &li, nullptr, &m_layout));

    m_dynamic = {
        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_LINE_WIDTH,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BOUNDS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
    };
    if (const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT* e = d.dynamic_state3) {
        if (e->extendedDynamicState3ColorBlendEnable && e->extendedDynamicState3ColorBlendEquation &&
            e->extendedDynamicState3ColorWriteMask) {
            m_dynamic_blend = true;
            m_dynamic.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
            m_dynamic.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
            m_dynamic.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
        }
        if (e->extendedDynamicState3PolygonMode) {
            m_dynamic_polygon = true;
            m_dynamic.push_back(VK_DYNAMIC_STATE_POLYGON_MODE_EXT);
        }
        if (e->extendedDynamicState3DepthClampEnable) {
            m_dynamic_clamp = true;
            m_dynamic.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
        }
        if (e->extendedDynamicState3DepthClipEnable && d.caps.depth_clip_enable) {
            m_dynamic_clip = true;
            m_dynamic.push_back(VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT);
        }
        if (e->extendedDynamicState3LogicOpEnable && d.dynamic_state2 && d.dynamic_state2->extendedDynamicState2LogicOp &&
            d.features.features.logicOp) {
            m_dynamic_logic = true;
            m_dynamic.push_back(VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT);
            m_dynamic.push_back(VK_DYNAMIC_STATE_LOGIC_OP_EXT);
        }
    }

    if (d.caps.pipeline_library) {
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gp{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &gp };
        d.vi.vkGetPhysicalDeviceProperties2(d.gpu, &p2);
        m_libraries = gp.graphicsPipelineLibraryFastLinking && m_dynamic_blend && m_dynamic_polygon && m_dynamic_clamp &&
                      (m_dynamic_clip || !d.caps.depth_clip_enable);
    }
    const uint32_t features[] = { m_dynamic_blend, m_dynamic_polygon, m_dynamic_clamp, m_dynamic_clip, m_dynamic_logic,
                                  d.caps.depth_clip_enable, d.caps.provoking_vertex, d.caps.rgba16_unorm,
                                  (uint32_t)sizeof(pipeline_key), (uint32_t)sizeof(rsx_spv_vp_key), (uint32_t)sizeof(rsx_spv_fp_key),
                                  RSX_SPV_VP_SLOTS, RSX_SPV_TRANSLATOR_VERSION };
    m_features = shader_cache::hash(features, sizeof features, k_cache_version);
    return true;
}

void library_setup::destroy_setup()
{
    m_d->vd.vkDestroyPipelineLayout(m_d->dev, m_layout, nullptr);
    for (VkDescriptorSetLayout set : m_sets) m_d->vd.vkDestroyDescriptorSetLayout(m_d->dev, set, nullptr);
}

bool pipelines::create(vk_device& d, const std::string& cache_dir)
{
    if (!create_setup(d)) return false;
    m_index_path = cache_dir + "/vk_pipelines.idx";
    open_index();
    if (m_libraries) {
        for (uint32_t c = 0; c < 3; c++)
            if (!(m_input[c] = input_library(c))) m_libraries = false;
    }
    if (m_libraries) build_output_libraries();

    const unsigned n = std::max(k_urgent_workers + 1u, std::thread::hardware_concurrency());
    m_background_limit = d.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2u : n - k_urgent_workers;
    for (unsigned i = 0; i < n; i++)
        std::thread([this, i] {
            const bool urgent_only = i < k_urgent_workers;
            ps3_thread_name(urgent_only ? "vk pipeline urgent %u" : "vk pipeline %u", i);
            if (!urgent_only) lowest_priority();
            worker(urgent_only);
        }).detach();
    std::fprintf(stderr, "[vk] pipelines: %s, %u urgent + %u background compile threads\n", m_libraries ? "libraries with fast link" : "monolithic",
                 k_urgent_workers, n - k_urgent_workers);
    return true;
}

void pipelines::worker(bool urgent_only)
{
    for (;;) {
        std::function<void()> task;
        bool urgent;
        {
            std::unique_lock<std::mutex> hold(m_work_lock);
            const auto overflow = [this] { return !m_urgent.empty() && m_urgent_busy >= k_urgent_workers; };
            if (urgent_only)
                m_urgent_cv.wait(hold, [this] { return !m_urgent.empty(); });
            else
                m_work_cv.wait(hold, [&] { return overflow() || (!m_background.empty() && m_background_running < m_background_limit); });
            urgent = urgent_only || overflow();
            std::deque<std::function<void()>>& q = urgent ? m_urgent : m_background;
            task = std::move(q.front());
            q.pop_front();
            (urgent ? m_urgent_busy : m_background_running)++;
        }
        task();
        {
            std::lock_guard<std::mutex> hold(m_work_lock);
            (urgent ? m_urgent_busy : m_background_running)--;
        }
        if (!urgent) m_work_cv.notify_one();
    }
}

void pipelines::work(std::function<void()> task, bool urgent)
{
    bool overflow;
    {
        std::lock_guard<std::mutex> hold(m_work_lock);
        (urgent ? m_urgent : m_background).push_back(std::move(task));
        overflow = urgent && m_urgent_busy >= k_urgent_workers;
    }
    if (urgent) m_urgent_cv.notify_one();
    if (!urgent || overflow) m_work_cv.notify_one();
}

pipeline_key pipelines::normalize(const pipeline_key& key) const{
    pipeline_key k = key;
    if (m_dynamic_blend) {
        std::memset(k.blend, 0, sizeof k.blend);
    } else {
        for (blend_attachment& b : k.blend) {
            if (!b.enable) {
                b.src_color = VK_BLEND_FACTOR_ZERO;
                b.dst_color = VK_BLEND_FACTOR_ZERO;
                b.color_op = VK_BLEND_OP_ADD;
                b.src_alpha = VK_BLEND_FACTOR_ZERO;
                b.dst_alpha = VK_BLEND_FACTOR_ZERO;
                b.alpha_op = VK_BLEND_OP_ADD;
            }
        }
    }
    if (m_dynamic_polygon) k.polygon_mode = 0;
    if (m_dynamic_clamp) k.depth_clamp = 0;
    if (m_dynamic_clip) k.depth_clip = 0;
    if (m_dynamic_logic) {
        k.logic_enable = 0;
        k.logic_op = 0;
    }
    k.pad = 0;
    return k;
}

void pipelines::open_index()
{
    index_header want{};
    std::memcpy(want.magic, k_index_magic, sizeof want.magic);
    want.features = m_features;
    want.version = k_cache_version;
    if (FILE* f = open_utf8(m_index_path, "rb")) {
        index_header have{};
        if (std::fread(&have, sizeof have, 1, f) == 1 && !std::memcmp(&have, &want, sizeof want))
            for (uint64_t k; std::fread(&k, sizeof k, 1, f) == 1;) m_known.insert(k);
        std::fclose(f);
    }
    if (m_known.empty())
        if (FILE* f = open_utf8(m_index_path, "wb")) {
            std::fwrite(&want, sizeof want, 1, f);
            std::fclose(f);
        }
    m_index = open_utf8(m_index_path, "ab");
}

void pipelines::remember(uint64_t key)
{
    std::lock_guard<std::mutex> hold(m_index_lock);
    if (!m_index || !m_known.insert(key).second) return;
    std::fwrite(&key, sizeof key, 1, m_index);
    std::fflush(m_index);
}

void pipelines::fill_raster(const pipeline_key& k, VkPipelineRasterizationStateCreateInfo& rs, VkPipelineRasterizationDepthClipStateCreateInfoEXT& clip,
                            VkPipelineRasterizationProvokingVertexStateCreateInfoEXT& prov) const
{
    rs.polygonMode = (VkPolygonMode)k.polygon_mode;
    rs.depthClampEnable = k.depth_clamp;
    rs.lineWidth = 1.0f;
    const void** tail = const_cast<const void**>(&rs.pNext);
    if (m_d->caps.depth_clip_enable && !m_dynamic_clip) {
        clip.depthClipEnable = k.depth_clip;
        *tail = &clip;
        tail = const_cast<const void**>(&clip.pNext);
    }
    if (m_d->caps.provoking_vertex) {
        prov.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        *tail = &prov;
    }
}

void pipelines::fill_output(const pipeline_key& k, VkPipelineColorBlendStateCreateInfo& cb, VkPipelineColorBlendAttachmentState* att,
                            VkPipelineRenderingCreateInfo& ri, VkFormat* formats) const
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < 4; i++) {
        formats[i] = (VkFormat)k.color_format[i];
        if (formats[i] != VK_FORMAT_UNDEFINED) count = i + 1u;
        const blend_attachment& a = k.blend[i];
        att[i].blendEnable = a.enable;
        att[i].srcColorBlendFactor = (VkBlendFactor)a.src_color;
        att[i].dstColorBlendFactor = (VkBlendFactor)a.dst_color;
        att[i].colorBlendOp = (VkBlendOp)a.color_op;
        att[i].srcAlphaBlendFactor = (VkBlendFactor)a.src_alpha;
        att[i].dstAlphaBlendFactor = (VkBlendFactor)a.dst_alpha;
        att[i].alphaBlendOp = (VkBlendOp)a.alpha_op;
        att[i].colorWriteMask = a.write_mask;
    }
    cb.logicOpEnable = k.logic_enable;
    cb.logicOp = (VkLogicOp)k.logic_op;
    cb.attachmentCount = count;
    cb.pAttachments = att;
    ri.colorAttachmentCount = count;
    ri.pColorAttachmentFormats = formats;
    const VkFormat depth = (VkFormat)k.depth_format;
    ri.depthAttachmentFormat = depth;
    ri.stencilAttachmentFormat = (depth == VK_FORMAT_D32_SFLOAT_S8_UINT || depth == VK_FORMAT_D24_UNORM_S8_UINT) ? depth : VK_FORMAT_UNDEFINED;
}

VkPipeline library_setup::create_pipeline(VkGraphicsPipelineCreateInfo pi, bool cached_only) const
{
    if (cached_only) pi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = vk_create_pipeline(*m_d, pi, p);
    if (r == VK_ERROR_DEVICE_LOST) {
        if (m_d->fatal) vk_fatal(*m_d, r, "vkCreateGraphicsPipelines");
        m_lost.store(true, std::memory_order_relaxed);
        return VK_NULL_HANDLE;
    }
    if (r == VK_PIPELINE_COMPILE_REQUIRED) return VK_NULL_HANDLE;
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] the graphics driver could not build a pipeline (%d); its draws are skipped\n", (int)r);
        return VK_NULL_HANDLE;
    }
    return p;
}

VkPipeline pipelines::monolithic(const pipeline_key& k, const shader& vs, const shader& fs, bool cached_only) const
{
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs.module, "main" };
    stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs.module, "main" };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = k.topology_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : k.topology_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                        : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineRasterizationDepthClipStateCreateInfoEXT clip{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT };
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT prov{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT };
    fill_raster(k, rs, clip, prov);
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState att[4]{};
    VkFormat formats[4]{};
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    fill_output(k, cb, att, ri, formats);
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = (uint32_t)m_dynamic.size();
    dy.pDynamicStates = m_dynamic.data();
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri };
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = m_layout;
    return create_pipeline(pi, cached_only);
}

bool pipelines::shader_library(shader& s, VkShaderStageFlagBits stage, VkPipelineBinaryKHR binary, bool cached_only)
{
    if (!m_libraries) return true;
    s.library = library(s.module, stage, false, binary, cached_only);
    return s.library != VK_NULL_HANDLE;
}

VkPipeline library_setup::library(VkShaderModule module, VkShaderStageFlagBits stage, bool capture, VkPipelineBinaryKHR binary, bool cached_only) const
{
    const bool vertex = stage == VK_SHADER_STAGE_VERTEX_BIT;
    VkPipelineBinaryInfoKHR binaries{ VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR };
    binaries.binaryCount = 1;
    binaries.pPipelineBinaries = &binary;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, binary ? &binaries : nullptr };
    VkGraphicsPipelineLibraryCreateInfoEXT gl{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &ri };
    gl.flags = vertex ? VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
    const VkPipelineShaderStageCreateInfo st{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, stage, module, "main" };
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.lineWidth = 1.0f;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT prov{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT };
    if (vertex && m_d->caps.provoking_vertex) {
        prov.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        rs.pNext = &prov;
    }
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = (uint32_t)m_dynamic.size();
    dy.pDynamicStates = m_dynamic.data();
    VkPipelineCreateFlags2CreateInfoKHR flags2{ VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, &gl };
    flags2.flags = (VkPipelineCreateFlags2KHR)k_library_flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, capture ? (const void*)&flags2 : &gl };
    pi.flags = k_library_flags;
    pi.stageCount = 1;
    pi.pStages = &st;
    if (vertex) {
        pi.pViewportState = &vp;
        pi.pRasterizationState = &rs;
    } else {
        pi.pMultisampleState = &ms;
        pi.pDepthStencilState = &ds;
    }
    pi.pDynamicState = &dy;
    pi.layout = m_layout;
    return create_pipeline(pi, cached_only);
}

VkPipeline pipelines::input_library(uint32_t topology_class)
{
    VkGraphicsPipelineLibraryCreateInfoEXT gl{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT };
    gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = topology_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : topology_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                      : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = (uint32_t)m_dynamic.size();
    dy.pDynamicStates = m_dynamic.data();
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &gl };
    pi.flags = k_library_flags;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pDynamicState = &dy;
    return create_pipeline(pi);
}

void pipelines::build_output_libraries()
{
    const auto build = [this](pipeline_key k) {
        if (m_d->caps.placeholder_color) add_placeholder_colors(k);
        for (uint32_t f : k.color_format)
            if (!format_has(m_d->gpu, (VkFormat)f, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return;
        if (format_has(m_d->gpu, (VkFormat)k.depth_format, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) output_library(k);
    };
    const auto build_targets = [&](VkFormat color, VkFormat depth) {
        for (const surface_target& t : k_surface_targets) {
            pipeline_key k{};
            for (uint32_t i = 0; i < 4; i++)
                if (t.slots & (1u << i)) k.color_format[i] = color;
            k.depth_format = depth;
            build(k);
        }
    };
    VkFormat depths[std::size(k_surface_depth_codes) + 1] = { VK_FORMAT_UNDEFINED };
    for (size_t i = 0; i < std::size(k_surface_depth_codes); i++) depths[i + 1] = surface_depth_format(k_surface_depth_codes[i]);
    for (VkFormat depth : depths) {
        if (depth != VK_FORMAT_UNDEFINED) {
            pipeline_key k{};
            k.depth_format = depth;
            build(k);
        }
        for (uint32_t gcm = 0; gcm < k_surface_color_codes; gcm++) build_targets(surface_color_format(gcm), depth);
        if (m_d->caps.rgba16_unorm) build_targets(k_promoted_color_format, depth);
    }
}

VkPipeline pipelines::output_library(const pipeline_key& k)
{
    pipeline_key o{};
    std::memcpy(o.color_format, k.color_format, sizeof o.color_format);
    o.depth_format = k.depth_format;
    o.logic_enable = k.logic_enable;
    o.logic_op = k.logic_op;
    std::lock_guard<std::mutex> hold(m_lib_lock);
    if (const VkPipeline* found = m_output.find(o)) return *found;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineLibraryCreateInfoEXT gl{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &ri };
    gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
    VkPipelineColorBlendAttachmentState att[4]{};
    VkFormat formats[4]{};
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    fill_output(o, cb, att, ri, formats);
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = (uint32_t)m_dynamic.size();
    dy.pDynamicStates = m_dynamic.data();
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &gl };
    pi.flags = k_library_flags;
    pi.pColorBlendState = &cb;
    pi.pMultisampleState = &ms;
    pi.pDynamicState = &dy;
    const VkPipeline p = create_pipeline(pi);
    m_output[o] = p;
    return p;
}

VkPipeline pipelines::link(const pipeline_key& k, const shader& vs, const shader& fs, bool optimized, bool cached_only)
{
    const VkPipeline out = output_library(k);
    if (!out || !vs.library || !fs.library) return VK_NULL_HANDLE;
    const VkPipeline libs[4] = { m_input[k.topology_class < 3 ? k.topology_class : 2], vs.library, fs.library, out };
    VkPipelineLibraryCreateInfoKHR li{ VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR };
    li.libraryCount = 4;
    li.pLibraries = libs;
    VkGraphicsPipelineCreateInfo pi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &li };
    pi.flags = optimized ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0;
    pi.layout = m_layout;
    return create_pipeline(pi, cached_only);
}

VkPipeline pipelines::get(const pipeline_key& key, const shader& vs, const shader& fs, bool sync)
{
    if (m_last_entry && std::memcmp(&m_last_raw_key, &key, sizeof key) == 0 && m_last_entry->done.load(std::memory_order_acquire))
        return m_last_entry->pipe.load(std::memory_order_acquire);
    const pipeline_key k = normalize(key);
    const size_t l1_idx = (size_t)hash_key(k) & (k_l1_size - 1u);
    const l1_slot& slot1 = m_l1[l1_idx];
    if (slot1.e && std::memcmp(&slot1.key, &k, sizeof k) == 0 && slot1.e->done.load(std::memory_order_acquire)) {
        m_last_raw_key = key;
        m_last_entry = slot1.e;
        return slot1.e->pipe.load(std::memory_order_acquire);
    }
    entry* e;
    bool owner;
    {
        std::lock_guard<std::mutex> hold(m_map_lock);
        std::unique_ptr<entry>& slot = m_map[k];
        owner = !slot;
        if (owner) slot = std::make_unique<entry>();
        e = slot.get();
    }
    if (!owner) {
        if (!e->done.load(std::memory_order_acquire)) {
            if (!sync) return VK_NULL_HANDLE;
            e->done.wait(false, std::memory_order_acquire);
        }
        m_l1[l1_idx].key = k;
        m_l1[l1_idx].e = e;
        m_last_raw_key = key;
        m_last_entry = e;
        return e->pipe.load(std::memory_order_acquire);
    }
    const auto publish = [e](VkPipeline p) {
        e->pipe.store(p, std::memory_order_release);
        e->done.store(true, std::memory_order_release);
        e->done.notify_all();
    };
    const uint64_t kh = key_hash(k);
    bool known;
    {
        std::lock_guard<std::mutex> hold(m_index_lock);
        known = m_known.count(kh) != 0;
    }
    if (known)
        if (const VkPipeline p = m_libraries ? link(k, vs, fs, true, true) : monolithic(k, vs, fs, true)) {
            publish(p);
            return p;
        }
    if (!m_libraries) {
        const auto build = [this, k, kh, v = vs, f = fs, publish] {
            const VkPipeline p = monolithic(k, v, f, false);
            publish(p);
            if (p) remember(kh);
        };
        if (sync) build();
        else work(build, true);
        return sync ? e->pipe.load(std::memory_order_acquire) : VK_NULL_HANDLE;
    }
    const VkPipeline p = link(k, vs, fs, false);
    e->fast = p;
    publish(p);
    if (p)
        work([this, k, kh, v = vs, f = fs, e] {
            if (const VkPipeline opt = link(k, v, f, true)) {
                e->pipe.store(opt, std::memory_order_release);
                remember(kh);
            }
        }, false);
    return p;
}

}