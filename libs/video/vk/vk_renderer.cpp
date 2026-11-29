#include "vk_renderer.h"
#include <immintrin.h>
#include "../../../runtime/memory/vm_track.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <functional>

namespace vk {

namespace {

enum fb_context : u32 { FB_DRAW = 0, FB_CLEAR_COLOR = 1, FB_CLEAR_DEPTH = 2 };

enum : u32 {
    CLEAR_Z = 0x01u, CLEAR_S = 0x02u,
    CLEAR_RGBA = 0xF0u, CLEAR_ANY = 0xF3u,
};

constexpr u32 k_color_dma[4] = { rsx::M_DMA_COLOR_A, rsx::M_DMA_COLOR_B, rsx::M_DMA_COLOR_C, rsx::M_DMA_COLOR_D };
constexpr u32 k_color_offset[4] = { rsx::M_SURFACE_COLOR_A, rsx::M_SURFACE_COLOR_B, rsx::M_SURFACE_COLOR_C, rsx::M_SURFACE_COLOR_D };
constexpr u32 k_color_pitch[4] = { rsx::M_SURFACE_PITCH_A, rsx::M_SURFACE_PITCH_B, rsx::M_SURFACE_PITCH_C, rsx::M_SURFACE_PITCH_D };

u32 color_bpp(u32 fmt)
{
    switch (fmt) {
    case 1: case 2: case 3: case 10: return 2;
    case 9: return 1;
    case 11: return 8;
    case 12: return 16;
    default: return 4;
    }
}

VkFormat color_format(u32 fmt)
{
    switch (fmt) {
    case 1: case 2: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 3: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 9: return VK_FORMAT_R8_UNORM;
    case 10: return VK_FORMAT_R8G8_UNORM;
    case 11: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 12: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 13: return VK_FORMAT_R32_SFLOAT;
    case 14: case 15: case 16: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_B8G8R8A8_UNORM;
    }
}

u32 target_indexes(u32 target, u32 out[4])
{
    switch (target) {
    case 0x01: out[0] = 0; return 1;
    case 0x02: out[0] = 1; return 1;
    case 0x13: out[0] = 0; out[1] = 1; return 2;
    case 0x17: out[0] = 0; out[1] = 1; out[2] = 2; return 3;
    case 0x1F: out[0] = 0; out[1] = 1; out[2] = 2; out[3] = 3; return 4;
    default: return 0;
    }
}

bool stencil_writes(const rsx::frontend& f, bool back)
{
    const u32 base = back ? rsx::M_BACK_STENCIL_MASK : rsx::M_STENCIL_MASK;
    const u32 fail = back ? rsx::M_BACK_STENCIL_FAIL : rsx::M_STENCIL_FAIL;
    if (!(f.r(base) & 0xFFu)) return false;
    for (u32 i = 0; i < 3; i++)
        if (f.r(fail + i * 4u) != 0x1E00u) return true;
    return false;
}

bool ranges_overlap(u32 a, u32 an, u32 b, u32 bn)
{
    return an && bn && (uint64_t)a < (uint64_t)b + bn && (uint64_t)b < (uint64_t)a + an;
}

bool scaled_edge(float x, const ratio& s, int32_t& out)
{
    if (x >= 0.f && x == std::floor(x)) {
        out = (int32_t)s.edge((u32)x);
        return true;
    }
    const float v = x * s.value();
    out = (int32_t)std::lround(v);
    return std::fabs(v - (float)out) <= 1e-3f;
}

VkImageUsageFlags surface_usage(bool depth, bool storage = false)
{
    return VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
           (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
           (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
}

constexpr VkFormat k_bgra8_views[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB };
constexpr VkFormat k_rgba8_views[] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB };
constexpr VkFormat k_8bit_views[] = { VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_SRGB };
constexpr VkFormat k_16bit_views[] = {
    VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_FORMAT_B4G4R4A4_UNORM_PACK16, VK_FORMAT_R5G6B5_UNORM_PACK16,
    VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_SRGB, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_SFLOAT,
    VK_FORMAT_R16_UINT,
};
constexpr VkFormat k_32bit_views[] = {
    VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM,
    VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT,
};
static_assert(std::size(k_16bit_views) <= std::size(k_32bit_views));

template <size_t N>
uint32_t listed(const VkFormat (&list)[N], const VkFormat*& out)
{
    out = list;
    return (uint32_t)N;
}

uint32_t sampled_views(VkFormat format, const VkFormat*& out)
{
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM: return listed(k_bgra8_views, out);
    case VK_FORMAT_R8G8B8A8_UNORM: return listed(k_rgba8_views, out);
    case VK_FORMAT_R8_UNORM: return listed(k_8bit_views, out);
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R16_UINT: return listed(k_16bit_views, out);
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R32_UINT: return listed(k_32bit_views, out);
    default: return 0;
    }
}

}

bool framebuffer::same_pass(const framebuffer& o) const
{
    if (width != o.width || height != o.height || aa_u != o.aa_u || aa_v != o.aa_v || scale != o.scale || count != o.count || depth != o.depth)
        return false;
    for (u32 i = 0; i < 4; i++)
        if (color[i] != o.color[i]) return false;
    return true;
}

bool renderer::open(vk_device& d, VkSemaphore timeline, uint64_t* submitted, const char* cache_path)
{
    m_d = &d;
    m_timeline = timeline;
    m_submitted = submitted;
    for (submission& s : m_submissions) {
        VkCommandPoolCreateInfo pi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = d.family;
        VK_TRY(vkCreateCommandPool(d.dev, &pi, nullptr, &s.pool));
        VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = s.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VK_TRY(vkAllocateCommandBuffers(d.dev, &ai, &s.cmd));
    }
    m_ubo_align = std::max<VkDeviceSize>(16, d.props.limits.minUniformBufferOffsetAlignment);
    m_shaders.init(d, m_pipelines);
    const VkPhysicalDeviceMemoryProperties* memory = nullptr;
    vmaGetMemoryProperties(d.vma, &memory);
    for (u32 i = 0; i < memory->memoryHeapCount; i++) {
        const VkMemoryHeap& h = memory->memoryHeaps[i];
        const VkMemoryHeap& best = memory->memoryHeaps[m_vram_heap];
        if ((h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && (!(best.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || h.size > best.size)) m_vram_heap = i;
    }
    const VkDeviceSize ring_want = d.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? (128ull << 20) : (256ull << 20);
    const VkDeviceSize ring_half = std::min(ring_want, ((VkDeviceSize)d.props.limits.maxStorageBufferRange / 2u) & ~VkDeviceSize(0xFFFF));
    if (!m_ring.create(d, ring_half, ring_half, timeline) || !m_pipelines.create(d, cache_path) || !create_buffer_set() || !create_dummies() ||
        !m_occlusion.create(d, timeline) || !m_depth_pack.create(d, m_pipelines.cache()) || !m_downscale.create(d, m_pipelines.cache()))
        return false;
    m_pipelines.precompile(m_shaders);
    m_upscaler.create(d, m_pipelines.cache(), cache_path, m_submitted);
    return true;
}

constexpr VkAccessFlags2 k_writes = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                    VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
constexpr u32 k_trace_queries = 8192;
constexpr u32 k_trace_points = 8192;
constexpr u32 k_pass_start = ~0u;

bool renderer::readable(const image& img, VkPipelineStageFlags2 stage)
{
    return img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !(img.access & k_writes) && (img.stage & stage) == stage;
}

void renderer::trace_begin(VkCommandBuffer c)
{
    if (!m_trace_timed || m_trace_open || !m_trace_pool || (m_trace_spans.size() + 1u) * 2u > k_trace_queries) return;
    vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, m_trace_pool, (u32)m_trace_spans.size() * 2u);
    m_trace_open = true;
}

void renderer::trace_end(VkCommandBuffer c, const char* fmt, ...)
{
    if (!m_trace_open) return;
    vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, m_trace_pool, (u32)m_trace_spans.size() * 2u + 1u);
    char label[192];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(label, sizeof label, fmt, args);
    va_end(args);
    m_trace_spans.emplace_back(label);
    m_trace_open = false;
}

void renderer::trace_mark(VkCommandBuffer c, u32 id)
{
    if (!m_trace_timed || !m_trace_pool || m_trace_points.size() >= k_trace_points) return;
    vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, m_trace_pool, k_trace_queries + (u32)m_trace_points.size());
    const scale2d& sc = m_fb.scale;
    m_trace_points.push_back({ id, m_vp ? m_vp->hash : 0, m_fp ? m_fp->hash : 0, sc.x.edge(m_fb.width * m_fb.aa_u), sc.y.edge(m_fb.height * m_fb.aa_v) });
}

trace_span::trace_span(renderer& r, VkCommandBuffer c, const char* fmt, ...)
{
    if (!r.tracing()) return;
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(m_label, sizeof m_label, fmt, args);
    va_end(args);
    m_r = &r;
    m_c = c;
    r.trace_begin(c);
}

trace_span::~trace_span()
{
    if (m_r) m_r->trace_end(m_c, "%s", m_label);
}

void renderer::trace_report()
{
    const u32 n = (u32)m_trace_spans.size(), m = (u32)m_trace_points.size();
    if (!n && !m) return;
    flush();
    const double us = (double)m_d->props.limits.timestampPeriod / 1000.0;
    std::vector<uint64_t> p(m);
    if (m && vkGetQueryPoolResults(m_d->dev, m_trace_pool, k_trace_queries, m, p.size() * sizeof(uint64_t), p.data(), sizeof(uint64_t),
                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        for (u32 i = 1; i < m; i++) {
            const trace_point& d = m_trace_points[i];
            if (d.id == k_pass_start) continue;
            std::fprintf(m_trace, "[gpu-draw] %u %9.2f us %ux%u vp %016llX fp %016llX\n", d.id, p[i] > p[i - 1] ? (double)(p[i] - p[i - 1]) * us : 0.0,
                         d.width, d.height, (unsigned long long)d.vp, (unsigned long long)d.fp);
        }
    std::vector<uint64_t> t((size_t)n * 2u);
    if (!n || vkGetQueryPoolResults(m_d->dev, m_trace_pool, 0, n * 2u, t.size() * sizeof(uint64_t), t.data(), sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
        return;
    std::vector<std::pair<double, u32>> busy(n);
    uint64_t done = t[0];
    double total = 0;
    for (u32 i = 0; i < n; i++) {
        const uint64_t start = std::max(t[i * 2u], done), end = std::max(t[i * 2u + 1u], start);
        busy[i] = { (double)(end - start) * us, i };
        total += busy[i].first;
        done = end;
        std::fprintf(m_trace, "[gpu] %u %9.1f us at %9.1f us  %s\n", i, busy[i].first, (double)(start - t[0]) * us, m_trace_spans[i].c_str());
    }
    std::fprintf(m_trace, "[gpu] busy %.1f us over %.1f us, %u spans\n", total, (double)(done - t[0]) * us, n);
    std::sort(busy.begin(), busy.end(), std::greater<>());
    for (u32 i = 0; i < n && i < 20u; i++)
        std::fprintf(m_trace, "[gpu] top %2u %9.1f us %5.1f%%  %u %s\n", i + 1u, busy[i].first, total > 0 ? 100.0 * busy[i].first / total : 0.0,
                     busy[i].second, m_trace_spans[busy[i].second].c_str());
}

void renderer::barrier(VkCommandBuffer cmd, image& img, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access)
{
    constexpr VkAccessFlags2 writes = k_writes;
    if (img.layout == layout && !(img.access & writes) && !(access & writes) &&
        (img.stage & stage) == stage && (img.access & access) == access) {
        return;
    }
    const bool to_shader_read = layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !(access & writes);
    const VkPipelineStageFlags2 dst_stage = to_shader_read ? (stage | k_shader_read_stages) : stage;
    VkImageMemoryBarrier2 b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    b.srcStageMask = img.stage ? img.stage : VK_PIPELINE_STAGE_2_NONE;
    b.srcAccessMask = img.access & writes;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = access;
    b.oldLayout = img.layout;
    b.newLayout = layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.handle;
    b.subresourceRange = { img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
    img.layout = layout;
    img.stage = dst_stage;
    img.access = access;
}

void renderer::memory_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                              VkAccessFlags2 dst_access)
{
    VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    mb.srcStageMask = src_stage;
    mb.srcAccessMask = src_access;
    mb.dstStageMask = dst_stage;
    mb.dstAccessMask = dst_access;
    VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &di);
}

VkCommandBuffer renderer::cmd()
{
    submission& s = m_submissions[m_submission];
    if (m_recording) return s.cmd;
    if (s.done > m_reached) m_reached = vk_reached(*m_d, m_timeline);
    if (s.done > m_reached) {
        vk_wait(*m_d, m_timeline, s.done);
        m_reached = s.done;
    }
    vk_must(*m_d, vkResetCommandPool(m_d->dev, s.pool, 0), "vkResetCommandPool");
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_must(*m_d, vkBeginCommandBuffer(s.cmd, &bi), "vkBeginCommandBuffer");
    invalidate_graphics_state();
    m_recording = true;
    return s.cmd;
}

void renderer::invalidate_graphics_state()
{
    m_dynamic.valid = false;
    m_dyn_dirty = ~0u;
    m_bound.valid = false;
    m_bound.pipeline = VK_NULL_HANDLE;
}

void renderer::submit()
{
    VkCommandBuffer c = cmd();
    end_rendering();
    vk_must(*m_d, vkEndCommandBuffer(c), "vkEndCommandBuffer");
    const uint64_t value = ++*m_submitted;
    VkSemaphoreSubmitInfo signal{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
    signal.semaphore = m_timeline;
    signal.value = value;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
    cb.commandBuffer = c;
    VkSubmitInfo2 si{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    m_ring.flush();
    vk_submit(*m_d, si);
    m_submissions[m_submission].done = value;
    m_submission = (m_submission + 1u) % (u32)m_submissions.size();
    m_recording = false;
    invalidate_graphics_state();
    m_constants_sub = 0;
    std::memset(m_constants_valid, 0, sizeof m_constants_valid);
    m_ring.close(value);
    m_occlusion.submitted(value);

    m_reached = vk_reached(*m_d, m_timeline);
    release_held();
    m_upscaler.collect(m_reached);
    auto keep = std::remove_if(m_garbage.begin(), m_garbage.end(), [&](std::pair<uint64_t, image>& g) {
        if (g.first > m_reached) return false;
        destroy_image(g.second);
        return true;
    });
    m_garbage.erase(keep, m_garbage.end());
    auto kept = std::remove_if(m_scratch_garbage.begin(), m_scratch_garbage.end(), [&](std::pair<uint64_t, scratch>& g) {
        if (g.first > m_reached) return false;
        vmaDestroyBuffer(m_d->vma, g.second.buffer, g.second.mem);
        return true;
    });
    m_scratch_garbage.erase(kept, m_scratch_garbage.end());
}

void renderer::flush()
{
    if (m_recording) submit();
}

bool renderer::create_image(image& img, VkFormat format, u32 width, u32 height, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageFormatListCreateInfo views{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    VkFormat view_formats[std::size(k_32bit_views)];
    const VkFormat* candidates = nullptr;
    const u32 candidate_count = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? sampled_views(format, candidates) : 0u;
    for (u32 i = 0; i < candidate_count; i++)
        if (candidates[i] == format || (format_features(candidates[i]) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            view_formats[views.viewFormatCount++] = candidates[i];
    if (views.viewFormatCount > 1) {
        ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        views.pViewFormats = view_formats;
        ii.pNext = &views;
    }
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = { width, height, 1 };
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    if (!image_supported(ii)) return false;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_TRY(vmaCreateImage(m_d->vma, &ii, &ai, &img.handle, &img.mem, nullptr));
    img.view = VK_NULL_HANDLE;
    if (usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = img.handle;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = { aspect, 0, 1, 0, 1 };
        if (vkCreateImageView(m_d->dev, &vi, nullptr, &img.view) != VK_SUCCESS) {
            vmaDestroyImage(m_d->vma, img.handle, img.mem);
            img = image{};
            return false;
        }
    }
    img.format = format;
    img.aspect = aspect;
    img.usage = usage;
    img.width = width;
    img.height = height;
    img.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    img.stage = VK_PIPELINE_STAGE_2_NONE;
    img.access = 0;
    return true;
}

bool renderer::create_scratch(scratch& s, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_TRY(vmaCreateBuffer(m_d->vma, &bi, &ai, &s.buffer, &s.mem, nullptr));
    s.size = size;
    return true;
}

void renderer::destroy_image(image& img)
{
    for (auto& v : img.views) vkDestroyImageView(m_d->dev, v.second, nullptr);
    if (img.view) vkDestroyImageView(m_d->dev, img.view, nullptr);
    if (img.handle) vmaDestroyImage(m_d->vma, img.handle, img.mem);
    img = image{};
}

void renderer::discard(image& img)
{
    if (img.handle) m_garbage.emplace_back(*m_submitted + 1u, std::move(img));
    img = image{};
}

void renderer::retire(surface* s)
{
    bool was_bound = false;
    if (m_fb.depth == s) {
        m_fb.depth = nullptr;
        was_bound = true;
    }
    for (surface*& b : m_fb.color) {
        if (b == s) {
            b = nullptr;
            was_bound = true;
        }
    }
    if (m_scene_color == s) m_scene_color = nullptr;
    if (m_scene_depth == s) m_scene_depth = nullptr;
    if (m_scene_velocity == s) m_scene_velocity = nullptr;
    if (m_hdr_scene == s) m_hdr_scene = nullptr;
    if (was_bound) {
        m_fb_valid = false;
        m_fb_dirty = true;
    }
    discard(s->img);
    discard(s->snapshot);
    discard(s->as_color);
    discard(s->native);
    discard(s->alt);
    auto it = std::find_if(m_surfaces.begin(), m_surfaces.end(), [s](const std::unique_ptr<surface>& p) { return p.get() == s; });
    if (it != m_surfaces.end()) m_surfaces.erase(it);
    m_binding_gen++;
}

scale2d renderer::scale_for(u32 width, u32 height, u32 aa_u, u32 aa_v, bool depth, bool depth_only) const
{
    if (depth && depth_only && width == height && width >= 512u) return {};
    const scale2d& base = rendering_reduced() ? resolution_scale : display_scale;
    if (base.unit()) return {};
    if (std::max(width, height) < 128u || std::min(width, height) < 64u) return {};
    if (width <= 640u && height <= 360u) return {};
    const bool wide = (width * aa_u) * 10u >= (height * aa_v) * 15u;
    const scale2d s = wide ? base : scale2d{ base.iso(), base.iso() };
    const u32 max_dim = m_d ? m_d->props.limits.maxImageDimension2D : 4096u;
    if (s.x.edge(width * aa_u) > max_dim || s.y.edge(height * aa_v) > max_dim) return {};
    return s;
}

surface* renderer::surface_for(u32 ea, u32 pitch, u32 width, u32 height, u32 format, bool depth, u32 aa_u, u32 aa_v,
                               const surface* const* keep, u32 keep_count, bool depth_only)
{
    surface* grow_from = nullptr;
    for (size_t si = m_surfaces.size(); si-- > 0;) {
        surface* s = m_surfaces[si].get();
        if (s->ea != ea || s->depth != depth) continue;
        if (s->gcm_format != format || s->pitch != pitch || s->aa_u != aa_u || s->aa_v != aa_v) continue;
        const bool fits = s->width >= width && s->height >= height;
        if (!fits && grow_from) continue;
        const scale2d want = scale_for(std::max(s->width, width), std::max(s->height, height), aa_u, aa_v, depth, depth_only);
        if (s->scale != want) {
            end_rendering();
            const bool cleared = (m_clear_discard & (depth ? 2u : 1u)) && s->width == width && s->height == height;
            rescale_surface(cmd(), *s, want, !cleared);
            m_binding_gen++;
        }
        if (s->scale != want) continue;
        if (fits) return s;
        grow_from = s;
    }
    auto made = std::make_unique<surface>();
    surface* s = made.get();
    s->ea = ea;
    s->pitch = pitch;
    s->width = std::max(width, grow_from ? grow_from->width : 0u);
    s->height = std::max(height, grow_from ? grow_from->height : 0u);
    s->gcm_format = format;
    s->depth = depth;
    s->depth_only = depth && depth_only;
    s->aa_u = aa_u;
    s->aa_v = aa_v;
    const scale2d scale = scale_for(s->width, s->height, aa_u, aa_v, depth, depth_only);
    s->scale = scale;
    s->aux_used = m_flips;
    s->bpp = depth ? (format == 1 ? 2u : 4u) : color_bpp(format);
    const bool depth_float = (r(rsx::M_CONTROL0) >> 12) & 1u;
    s->depth_float = depth && depth_float;
    VkFormat vf;
    VkImageAspectFlags aspect;
    if (depth) {
        vf = format == 1 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        aspect = format == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    } else {
        vf = color_format(format);
        if (m_d && m_d->caps.rgba16_unorm && (vf == VK_FORMAT_B8G8R8A8_UNORM || vf == VK_FORMAT_R8G8B8A8_UNORM) &&
            s->width >= 1280u && s->height >= 720u)
            vf = VK_FORMAT_R16G16B16A16_UNORM;
        aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    }
    if (!create_image(s->img, vf, scale.x.edge(s->width * aa_u), scale.y.edge(s->height * aa_v), surface_usage(depth), aspect)) return nullptr;

    VkCommandBuffer c = cmd();
    if (grow_from) {
        end_rendering();
        const trace_span span(*this, c, "surface grow %ux%u", s->img.width, s->img.height);
        if (grow_from->img.format == s->img.format) {
            barrier(c, grow_from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            barrier(c, s->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy region{};
            region.srcSubresource = { aspect, 0, 0, 1 };
            region.dstSubresource = { aspect, 0, 0, 1 };
            region.extent = { grow_from->img.width, grow_from->img.height, 1 };
            vkCmdCopyImage(c, grow_from->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->img.handle,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        } else {
            barrier(c, grow_from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            barrier(c, s->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageBlit region{};
            region.srcSubresource = { aspect, 0, 0, 1 };
            region.srcOffsets[1] = { (int32_t)grow_from->img.width, (int32_t)grow_from->img.height, 1 };
            region.dstSubresource = { aspect, 0, 0, 1 };
            region.dstOffsets[1] = { (int32_t)grow_from->img.width, (int32_t)grow_from->img.height, 1 };
            vkCmdBlitImage(c, grow_from->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->img.handle,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
        }
        s->state = grow_from->state;
        s->gpu_dirty = grow_from->gpu_dirty;
        s->version = ++m_content_clock;
        s->depth_version = s->version;
        retire(grow_from);
        m_fb_dirty = true;
    }

    const u32 bytes = s->bytes();
    for (size_t i = 0; i < m_surfaces.size();) {
        surface* o = m_surfaces[i].get();
        bool kept_s = false;
        for (u32 k = 0; k < keep_count; k++) kept_s |= o == keep[k];
        if (!kept_s && ranges_overlap(o->ea, o->bytes(), ea, bytes)) {
            if (o == m_fb.depth || o == m_fb.color[0] || o == m_fb.color[1] || o == m_fb.color[2] || o == m_fb.color[3])
                end_rendering();
            retire(o);
            continue;
        }
        i++;
    }
    m_surfaces.push_back(std::move(made));
    m_binding_gen++;
    return s;
}

void renderer::scale_blit(VkCommandBuffer c, image& src, image& dst, VkFilter filter)
{
    barrier(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit region{};
    region.srcSubresource = { src.aspect, 0, 0, 1 };
    region.srcOffsets[1] = { (int32_t)src.width, (int32_t)src.height, 1 };
    region.dstSubresource = { dst.aspect, 0, 0, 1 };
    region.dstOffsets[1] = { (int32_t)dst.width, (int32_t)dst.height, 1 };
    vkCmdBlitImage(c, src.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, filter);
}

bool renderer::fit_scratch(image& img, VkFormat format, u32 width, u32 height)
{
    if (img.handle && img.width >= width && img.height >= height) return true;
    const u32 w = std::max(width, img.width), h = std::max(height, img.height);
    discard(img);
    return create_image(img, format, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
}

void renderer::release_depth_copy()
{
    for (depth_copy& t : m_depth_copy) {
        discard(t.from);
        discard(t.to);
    }
    if (m_depth_buffer.buffer) m_scratch_garbage.emplace_back(*m_submitted + 1u, m_depth_buffer);
    m_depth_buffer = {};
}

bool renderer::scale_depth(VkCommandBuffer c, image& src, image& dst)
{
    constexpr VkPipelineStageFlags2 xfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    constexpr VkFormat k_formats[3] = { VK_FORMAT_R8_UINT, VK_FORMAT_R16_UINT, VK_FORMAT_R32_UINT };
    const VkDeviceSize bytes = 4u * std::max((VkDeviceSize)src.width * src.height, (VkDeviceSize)dst.width * dst.height);
    if (m_depth_buffer.size < bytes) {
        if (m_depth_buffer.buffer) m_scratch_garbage.emplace_back(*m_submitted + 1u, m_depth_buffer);
        m_depth_buffer = {};
        if (!create_scratch(m_depth_buffer, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return false;
    }
    m_depth_copy_flip = m_flips;
    const VkBuffer buffer = m_depth_buffer.buffer;
    for (const VkImageAspectFlags aspect : { VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT }) {
        if (!(src.aspect & aspect)) continue;
        const u32 kind = aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 0u : src.format == VK_FORMAT_D16_UNORM ? 1u : 2u;
        depth_copy& t = m_depth_copy[kind];
        if (!fit_scratch(t.from, k_formats[kind], src.width, src.height) || !fit_scratch(t.to, k_formats[kind], dst.width, dst.height))
            return false;
        memory_barrier(c, xfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, xfer, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = { aspect, 0, 0, 1 };
        region.imageExtent = { src.width, src.height, 1 };
        barrier(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(c, src.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
        memory_barrier(c, xfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, xfer, VK_ACCESS_2_TRANSFER_READ_BIT);
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier(c, t.from, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyBufferToImage(c, buffer, t.from.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(c, t.from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        barrier(c, t.to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit blit{};
        blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        blit.srcOffsets[1] = { (int32_t)src.width, (int32_t)src.height, 1 };
        blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        blit.dstOffsets[1] = { (int32_t)dst.width, (int32_t)dst.height, 1 };
        vkCmdBlitImage(c, t.from.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.to.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_NEAREST);
        region.imageExtent = { dst.width, dst.height, 1 };
        barrier(c, t.to, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(c, t.to.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
        memory_barrier(c, xfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, xfer, VK_ACCESS_2_TRANSFER_READ_BIT);
        region.imageSubresource.aspectMask = aspect;
        barrier(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyBufferToImage(c, buffer, dst.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    return true;
}

static inline void bswap16_row(uint8_t* out, const uint8_t* in, u32 row)
{
    u32 x = 0;
#ifdef __AVX2__
    const __m256i shuf = _mm256_setr_epi8(
        1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14,
        1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    for (; x + 32u <= row; x += 32u)
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x),
                            _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + x)), shuf));
#endif
    for (; x + 2u <= row; x += 2u) {
        uint16_t v;
        std::memcpy(&v, in + x, 2);
        v = __builtin_bswap16(v);
        std::memcpy(out + x, &v, 2);
    }
}

static inline void bswap32_row(uint8_t* out, const uint8_t* in, u32 row)
{
    u32 x = 0;
#ifdef __AVX2__
    const __m256i shuf = _mm256_setr_epi8(
        3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
        3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    for (; x + 32u <= row; x += 32u)
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x),
                            _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + x)), shuf));
#endif
    for (; x + 4u <= row; x += 4u) {
        uint32_t v;
        std::memcpy(&v, in + x, 4);
        v = __builtin_bswap32(v);
        std::memcpy(out + x, &v, 4);
    }
}

bool renderer::load_surface(surface& s)
{
    stats.surface_loads++;
    const u32 w = s.width * s.aa_u, h = s.height * s.aa_v;
    if (s.depth) {
        VkCommandBuffer c = cmd();
        end_rendering();
        const trace_span span(*this, c, "surface load %ux%u depth", s.img.width, s.img.height);
        barrier(c, s.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkImageSubresourceRange range{ s.img.aspect, 0, 1, 0, 1 };
        const VkClearDepthStencilValue v{ 1.0f, 0u };
        vkCmdClearDepthStencilImage(c, s.img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
    } else {
        const u32 row = w * s.bpp;
        settle(s.ea, s.bytes());
        const vk_slice slice = ring_alloc((VkDeviceSize)row * h, 16);
        if (!slice.ptr) return false;
        const uint8_t* src = vm_base + s.ea;
        for (u32 y = 0; y < h; y++) {
            const uint8_t* in = src + (size_t)y * s.pitch;
            uint8_t* out = slice.ptr + (size_t)y * row;
            switch (s.bpp) {
            case 1:
                std::memcpy(out, in, row);
                break;
            case 2: case 8:
                bswap16_row(out, in, row);
                break;
            default:
                bswap32_row(out, in, row);
                break;
            }
        }
        image native{};
        image* target = &s.img;
        const VkFormat native_fmt = color_format(s.gcm_format);
        if (!s.scale.unit() || s.img.format != native_fmt) {
            if (!create_image(native, native_fmt, w, h, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
                return false;
            target = &native;
        }
        VkCommandBuffer c = cmd();
        end_rendering();
        const trace_span span(*this, c, "surface load %ux%u color", s.img.width, s.img.height);
        barrier(c, *target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = slice.offset;
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { w, h, 1 };
        vkCmdCopyBufferToImage(c, slice.buffer, target->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        if (target == &native) {
            const VkFilter flt = (!s.scale.unit() && supports_linear_blit(native.format) && supports_linear_blit(s.img.format))
                                     ? VK_FILTER_LINEAR
                                     : VK_FILTER_NEAREST;
            scale_blit(c, native, s.img, flt);
            discard(native);
        }
    }
    s.state = SURFACE_VALID;
    s.version = ++m_content_clock;
    s.depth_version = s.version;
    return true;
}

void renderer::load_attachments()
{
    if (m_rendering) return;
    for (u32 k = 0; k < m_fb.count; k++)
        if (surface* s = m_fb.color[k]; s && s->state == SURFACE_UNINITIALIZED) load_surface(*s);
    surface* d = m_fb.depth;
    if (d && d->state == SURFACE_UNINITIALIZED &&
        (m_fb.scale.x.edge(m_fb.width * m_fb.aa_u) != d->img.width || m_fb.scale.y.edge(m_fb.height * m_fb.aa_v) != d->img.height))
        load_surface(*d);
}

void renderer::download_surfaces()
{
    VkDeviceSize bytes = 0;
    for (auto& [s, offset] : m_downloads) {
        offset = bytes;
        bytes += ((VkDeviceSize)s->width * s->aa_u * s->bpp * s->height * s->aa_v + 15u) & ~VkDeviceSize(15);
    }
    if (bytes > m_readback_size) {
        if (m_readback) {
            vmaDestroyBuffer(m_d->vma, m_readback, m_readback_alloc);
            m_readback = VK_NULL_HANDLE;
            m_readback_alloc = nullptr;
            m_readback_map = nullptr;
            m_readback_size = 0;
        }
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(m_d->vma, &bi, &ai, &m_readback, &m_readback_alloc, &info) != VK_SUCCESS)
            return;
        if (!info.pMappedData) {
            vmaDestroyBuffer(m_d->vma, m_readback, m_readback_alloc);
            m_readback = VK_NULL_HANDLE;
            m_readback_alloc = nullptr;
            return;
        }
        m_readback_map = static_cast<uint8_t*>(info.pMappedData);
        m_readback_size = bytes;
    }
    VkCommandBuffer c = cmd();
    end_rendering();
    u32 recorded = 0;
    for (auto& [s, offset] : m_downloads) {
        const u32 w = s->width * s->aa_u, h = s->height * s->aa_v;
        image* source = s->scale.unit() ? &s->img : native_image(*s, s->img);
        image conv{};
        const VkFormat native_fmt = color_format(s->gcm_format);
        if (source && source->format != native_fmt) {
            if (create_image(conv, native_fmt, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
                scale_blit(c, *source, conv, VK_FILTER_NEAREST);
            source = conv.handle ? &conv : nullptr;
        }
        if (!source) {
            offset = ~VkDeviceSize(0);
            continue;
        }
        const trace_span span(*this, c, "surface download %ux%u", w, h);
        barrier(c, *source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { w, h, 1 };
        vkCmdCopyImageToBuffer(c, source->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_readback, 1, &region);
        discard(conv);
        recorded++;
    }
    if (!recorded) return;
    memory_barrier(c, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    stats.downloads += recorded;
    submit();
    vk_wait(*m_d, m_timeline, *m_submitted);
    vmaInvalidateAllocation(m_d->vma, m_readback_alloc, 0, bytes);
    for (const auto& [s, offset] : m_downloads) {
        if (offset == ~VkDeviceSize(0)) continue;
        const u32 h = s->height * s->aa_v, row = s->width * s->aa_u * s->bpp;
        await_writes(s->ea, s->pitch * h);
        uint8_t* dst = vm_base + s->ea;
        mark_written(s->ea, s->pitch * h);
        for (u32 y = 0; y < h; y++) {
            const uint8_t* in = m_readback_map + offset + (size_t)y * row;
            uint8_t* out = dst + (size_t)y * s->pitch;
            switch (s->bpp) {
            case 1:
                std::memcpy(out, in, row);
                break;
            case 2: case 8:
                bswap16_row(out, in, row);
                break;
            default:
                bswap32_row(out, in, row);
                break;
            }
        }
        vm_track_write(s->ea, s->pitch * h);
        s->gpu_dirty = false;
    }
}

void renderer::end_rendering()
{
    if (!m_rendering) return;
    VkCommandBuffer c = cmd();
    if (m_occlusion.active()) m_occlusion.end(c);
    vkCmdEndRendering(c);
    m_rendering = false;
    if (m_trace_open) {
        const scale2d& sc = m_fb.scale;
        trace_end(c, "pass %ux%u color %u fmt %d depth fmt %d draws %u-%u", sc.x.edge(m_fb.width * m_fb.aa_u), sc.y.edge(m_fb.height * m_fb.aa_v),
                  m_fb.count, (int)m_fb.color_format[0], (int)m_fb.depth_format, m_trace_pass_first, m_trace_draws);
    }
}

bool renderer::bind_framebuffer(u32 context)
{
    constexpr u32 k_fb_mask = rsx::D_SURFACE | rsx::D_FB_STATE;
    const u32 fb_bits = dirty & k_fb_mask;
    if (!m_fb_dirty && !fb_bits && m_fb_context == context) return m_fb_valid;
    m_dyn_dirty |= fb_bits;
    dirty &= ~k_fb_mask;
    m_fb_dirty = false;
    m_fb_context = context;

    framebuffer fb{};
    const u32 clip_h = r(rsx::M_SURFACE_CLIP_H), clip_v = r(rsx::M_SURFACE_CLIP_V);
    u32 width = clip_h >> 16, height = clip_v >> 16;
    if (!width || !height) {
        m_fb_valid = false;
        return false;
    }
    const u32 fmt = r(rsx::M_SURFACE_FORMAT);
    const u32 color_fmt = fmt & 0x1Fu, depth_fmt = (fmt >> 5) & 7u, raster = (fmt >> 8) & 0xFu, aa = (fmt >> 12) & 0xFu;
    const u32 aa_u = aa == 0 ? 1u : 2u;
    const u32 aa_v = (aa == 0 || aa == 3) ? 1u : 2u;
    const u32 depth_texel = (depth_fmt == 1 ? 2u : 4u) * aa_u;
    const u32 color_texel = color_bpp(color_fmt) * aa_u;
    const bool stencil_test = depth_fmt == 2 && r(rsx::M_STENCIL_TEST_ENABLE);
    const bool depth_test = r(rsx::M_DEPTH_TEST_ENABLE) != 0;
    const bool depth_write = r(rsx::M_DEPTH_MASK) != 0;

    u32 color_ea[4] = {}, color_pitch[4], idx[4];
    for (u32 i = 0; i < 4; i++) {
        color_ea[i] = rsx_address(r(k_color_dma[i]), r(k_color_offset[i]), 0);
        color_pitch[i] = r(k_color_pitch[i]);
    }
    u32 zeta_ea = rsx_address(r(rsx::M_DMA_ZETA), r(rsx::M_SURFACE_ZETA), 0);
    u32 zeta_pitch = r(rsx::M_SURFACE_PITCH_Z);
    const u32 target = r(rsx::M_SURFACE_TARGET);
    const u32 n = target_indexes(target, idx);

    bool zeta_write = (context & FB_CLEAR_DEPTH) != 0 || (depth_test && depth_write);
    if (!zeta_write && stencil_test) zeta_write = stencil_writes(*this, false) || (r(rsx::M_TWO_SIDED_STENCIL) && stencil_writes(*this, true));

    bool color_write_any = false;
    for (u32 i = 0; i < n; i++) {
        const bool on = i == 0 ? r(rsx::M_COLOR_MASK) != 0 : ((r(rsx::M_COLOR_MASK_MRT) >> (i * 4u)) & 0xFu) != 0;
        fb.color_write[idx[i]] = on;
        color_write_any |= on;
    }

    bool depth_unused = false, color_unused = false;
    if (context == FB_CLEAR_DEPTH) color_unused = true;
    else if (context == FB_CLEAR_COLOR) depth_unused = true;
    else if (context == FB_DRAW) {
        if (!stencil_test) {
            if (!depth_test) depth_unused = true;
            else if (!depth_write) {
                const u32 func = r(rsx::M_DEPTH_FUNC);
                if (func == 0x207u) depth_unused = true;
            }
            if (depth_unused && r(rsx::M_DEPTH_BOUNDS_ENABLE) &&
                (f(rsx::M_DEPTH_BOUNDS_MIN) > 0.f || f(rsx::M_DEPTH_BOUNDS_MAX) < 1.f))
                depth_unused = false;
        }
        color_unused = !color_write_any || n == 0;
    }

    const bool packed = raster == 2u;
    if (!packed) {
        const u32 scissor_h = r(rsx::M_SCISSOR_H);
        const u32 write_limit = std::min(width, (scissor_h & 0xFFFFu) + (scissor_h >> 16));
        const u32 min_color = color_texel * write_limit, min_zeta = depth_texel * write_limit;
        u32 corrected = 0xFFFFu;
        bool fix_zeta = false, fix_color[4] = {};
        if (!depth_unused) {
            if (zeta_pitch < min_zeta) {
                if (zeta_pitch > 64u) {
                    corrected = zeta_pitch / depth_texel;
                    fix_zeta = true;
                } else {
                    zeta_ea = 0;
                }
            } else if (width * depth_texel > zeta_pitch) {
                corrected = zeta_pitch / depth_texel;
            }
        }
        if (!color_unused) {
            for (u32 i = 0; i < n; i++) {
                const u32 k = idx[i];
                if (color_pitch[k] < min_color) {
                    if (color_pitch[k] > 64u) {
                        corrected = std::min(corrected, color_pitch[k] / color_texel);
                        fix_color[k] = true;
                    } else {
                        color_ea[k] = 0;
                    }
                    continue;
                }
                if (width * color_texel > color_pitch[k]) corrected = std::min(corrected, color_pitch[k] / color_texel);
            }
        }
        if (corrected != 0xFFFFu) {
            width = corrected;
            if (fix_zeta) zeta_pitch = depth_texel * width;
            for (u32 k = 0; k < 4; k++)
                if (fix_color[k]) color_pitch[k] = color_texel * width;
        }
    }
    if (depth_unused) zeta_ea = 0;
    else if (packed) zeta_pitch = width * depth_texel;

    bool any = false;
    bool use[4] = {};
    for (u32 i = 0; i < n; i++) {
        const u32 k = idx[i];
        if (color_unused || !color_ea[k]) continue;
        if (color_pitch[k] < 64u) continue;
        if (color_ea[k] == zeta_ea) {
            if (depth_test || stencil_test || (!fb.color_write[k] && zeta_write)) continue;
            zeta_ea = 0;
        }
        const u32 pitch = packed ? width * color_texel : color_pitch[k];
        use[k] = true;
        color_pitch[k] = pitch;
        any = true;
    }
    if (!any && !zeta_ea) {
        m_fb_valid = false;
        return false;
    }

    const u32 wox = r(rsx::M_WINDOW_OFFSET) & 0xFFFFu, woy = r(rsx::M_WINDOW_OFFSET) >> 16;
    fb.width = width;
    fb.height = height;
    fb.aa_u = aa_u;
    fb.aa_v = aa_v;
    fb.depth_write = zeta_write;
    const surface* kept[4]{};
    u32 nkept = 0;
    for (u32 k = 0; k < 4; k++) {
        if (!use[k]) continue;
        const u32 ea = color_ea[k] + color_pitch[k] * woy + color_texel * wox;
        fb.color[k] = surface_for(ea, color_pitch[k], width, height, color_fmt, false, aa_u, aa_v, kept, nkept);
        if (!fb.color[k]) continue;
        kept[nkept++] = fb.color[k];
        fb.color_format[k] = fb.color[k]->img.format;
        fb.scale = fb.color[k]->scale;
        fb.count = k + 1u;
    }
    if (zeta_ea) {
        const u32 ea = zeta_ea + zeta_pitch * woy + depth_texel * wox;
        fb.depth = surface_for(ea, zeta_pitch, width, height, depth_fmt ? depth_fmt : 2u, true, aa_u, aa_v, kept, nkept, fb.count == 0);
        if (fb.depth) {
            fb.depth_format = fb.depth->img.format;
            fb.scale = fb.depth->scale;
        }
    }
    if (!m_fb_valid || !fb.same_pass(m_fb)) {
        end_rendering();
        m_fb = fb;
        m_dyn_dirty = ~0u;
    } else {
        m_fb.depth_write = fb.depth_write;
        for (u32 k = 0; k < 4; k++) m_fb.color_write[k] = fb.color_write[k];
    }
    if (!m_upscaled_this_frame) {
        if (fb.color[0] && fb.color[0]->width >= 1024u && fb.color[0]->height >= 576u && fb.color[0]->width != fb.color[0]->height)
            m_scene_color = fb.color[0];
        if (fb.color[0] && fb.color[0]->img.format == VK_FORMAT_R16G16B16A16_SFLOAT && fb.color[0]->width >= 1024u && fb.color[0]->height >= 576u &&
            fb.color[0]->width != fb.color[0]->height)
            m_hdr_scene = fb.color[0];
        if (fb.depth && fb.depth->width >= 1024u && fb.depth->height >= 576u && fb.depth->width != fb.depth->height)
            m_scene_depth = fb.depth;
    }
    m_fb_valid = true;
    return true;
}

void renderer::begin_rendering(u32 clear_color_mask, const VkClearValue* clear_color,
                               VkImageAspectFlags clear_ds_mask, const VkClearValue* clear_ds)
{
    if (m_rendering) return;
    load_attachments();
    VkCommandBuffer c = cmd();
    VkRenderingAttachmentInfo color[4]{};
    VkImageMemoryBarrier2 barriers[5]{};
    u32 nb = 0;
    auto push_barrier = [&](image& img, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
        VkImageMemoryBarrier2& b = barriers[nb++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = img.stage ? img.stage : VK_PIPELINE_STAGE_2_NONE;
        b.srcAccessMask = img.access & k_writes;
        b.dstStageMask = stage;
        b.dstAccessMask = access;
        b.oldLayout = img.layout;
        b.newLayout = layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.handle;
        b.subresourceRange = { img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        img.layout = layout;
        img.stage = stage;
        img.access = access;
    };
    const u32 ra_w = m_fb.scale.x.edge(m_fb.width * m_fb.aa_u);
    const u32 ra_h = m_fb.scale.y.edge(m_fb.height * m_fb.aa_v);
    const u32 count = m_d->caps.placeholder_color ? std::max(m_fb.count, 1u) : m_fb.count;
    for (u32 k = 0; k < count; k++) {
        color[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        surface* s = k < m_fb.count ? m_fb.color[k] : nullptr;
        if (!s) {
            if (!m_d->caps.placeholder_color) continue;
            if (m_placeholder.width < ra_w || m_placeholder.height < ra_h) {
                const u32 w = std::max(m_placeholder.width, ra_w), h = std::max(m_placeholder.height, ra_h);
                discard(m_placeholder);
                if (!create_image(m_placeholder, VK_FORMAT_R8_UNORM, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) continue;
            }
            push_barrier(m_placeholder, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            color[k].imageView = m_placeholder.view;
            color[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color[k].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color[k].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            continue;
        }
        push_barrier(s->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        color[k].imageView = s->img.view;
        color[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (clear_color && ((clear_color_mask >> k) & 1u)) {
            color[k].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color[k].clearValue = *clear_color;
        } else {
            color[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        color[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo stencil{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    if (surface* s = m_fb.depth) {
        const bool full_depth_init = s->state == SURFACE_UNINITIALIZED && ra_w == s->img.width && ra_h == s->img.height;
        if (full_depth_init) s->state = SURFACE_VALID;
        push_barrier(s->img, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        depth.imageView = s->img.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (clear_ds && (clear_ds_mask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth.clearValue = *clear_ds;
        } else if (full_depth_init) {
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth.clearValue.depthStencil = { 1.0f, 0u };
        } else {
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (s->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
            stencil = depth;
            if (clear_ds && (clear_ds_mask & VK_IMAGE_ASPECT_STENCIL_BIT)) {
                stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                stencil.clearValue = *clear_ds;
            } else if (full_depth_init) {
                stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                stencil.clearValue.depthStencil = { 1.0f, 0u };
            } else {
                stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            }
        }
    }
    if (nb) {
        VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        di.imageMemoryBarrierCount = nb;
        di.pImageMemoryBarriers = barriers;
        vkCmdPipelineBarrier2(c, &di);
    }
    VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = { { 0, 0 }, { ra_w, ra_h } };
    ri.layerCount = 1;
    ri.colorAttachmentCount = count;
    ri.pColorAttachments = color;
    ri.pDepthAttachment = m_fb.depth ? &depth : nullptr;
    ri.pStencilAttachment = stencil.imageView ? &stencil : nullptr;
    trace_begin(c);
    trace_mark(c, k_pass_start);
    m_trace_pass_first = m_trace_draws;
    vkCmdBeginRendering(c, &ri);
    m_rendering = true;
}

void renderer::on_clear(u32 mask)
{
    if (!(r(rsx::M_STENCIL_MASK) & 0xFFu)) mask &= ~CLEAR_S;
    if (!(mask & CLEAR_ANY)) return;
    u32 context = 0;
    if (mask & CLEAR_RGBA) context |= FB_CLEAR_COLOR;
    if (mask & (CLEAR_Z | CLEAR_S)) context |= FB_CLEAR_DEPTH;
    const u32 sh = r(rsx::M_SCISSOR_H), sv = r(rsx::M_SCISSOR_V);
    const u32 fmt = r(rsx::M_SURFACE_FORMAT);
    const u32 color_fmt = fmt & 0x1Fu, depth_fmt = (fmt >> 5) & 7u;
    const bool covers = !(sh & 0xFFFFu) && !(sv & 0xFFFFu) && (sh >> 16) >= (r(rsx::M_SURFACE_CLIP_H) >> 16) &&
                        (sv >> 16) >= (r(rsx::M_SURFACE_CLIP_V) >> 16);
    if (covers) {
        if ((mask & CLEAR_RGBA) == CLEAR_RGBA && color_fmt != 11 && color_fmt != 12 && color_fmt != 13) m_clear_discard |= 1u;
        if ((mask & CLEAR_Z) && (depth_fmt == 1 || (depth_fmt == 2 && (mask & CLEAR_S)))) m_clear_discard |= 2u;
    }
    const bool bound = bind_framebuffer(context == (FB_CLEAR_COLOR | FB_CLEAR_DEPTH) ? 3u : context);
    m_clear_discard = 0;
    if (!bound) return;

    const u32 x0 = std::min(sh & 0xFFFFu, m_fb.width), y0 = std::min(sv & 0xFFFFu, m_fb.height);
    const u32 x1 = std::min((sh & 0xFFFFu) + (sh >> 16), m_fb.width), y1 = std::min((sv & 0xFFFFu) + (sv >> 16), m_fb.height);
    if (x1 <= x0 || y1 <= y0) return;
    const bool full = x0 == 0 && y0 == 0 && x1 == m_fb.width && y1 == m_fb.height;

    u32 color_mask = mask & CLEAR_RGBA;
    if (color_fmt == 11 || color_fmt == 12 || color_fmt == 13) color_mask = 0;
    const bool full_color = color_mask == CLEAR_RGBA;

    VkClearAttachment att[5]{};
    u32 count = 0;
    if (color_mask) {
        const u32 cv = r(rsx::M_COLOR_CLEAR_VALUE);
        VkClearValue value{};
        const float a = (float)(cv >> 24) / 255.f, rr = (float)((cv >> 16) & 0xFFu) / 255.f;
        const float g = (float)((cv >> 8) & 0xFFu) / 255.f, b = (float)(cv & 0xFFu) / 255.f;
        value.color.float32[0] = rr;
        value.color.float32[1] = g;
        value.color.float32[2] = b;
        value.color.float32[3] = a;
        for (u32 k = 0; k < m_fb.count; k++) {
            surface* s = m_fb.color[k];
            if (!s) continue;
            if (full && full_color && m_fb.width == s->width && m_fb.height == s->height) s->state = SURFACE_VALID;
            s->gpu_dirty = true;
            s->version = ++m_content_clock;
            att[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            att[count].colorAttachment = k;
            att[count].clearValue = value;
            count++;
        }
    }
    if ((mask & (CLEAR_Z | CLEAR_S)) && m_fb.depth) {
        surface* s = m_fb.depth;
        const u32 zv = r(rsx::M_ZSTENCIL_CLEAR_VALUE);
        VkClearAttachment& d = att[count];
        if (mask & CLEAR_Z) {
            d.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
            d.clearValue.depthStencil.depth = depth_fmt == 1 ? (float)(zv & 0xFFFFu) / 65535.f : (float)(zv >> 8) / 16777215.f;
        }
        if ((mask & CLEAR_S) && depth_fmt == 2) {
            d.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            d.clearValue.depthStencil.stencil = zv & 0xFFu;
        }
        const bool whole = (d.aspectMask == s->img.aspect) && full && m_fb.width == s->width && m_fb.height == s->height;
        if (whole) s->state = SURFACE_VALID;
        s->gpu_dirty = true;
        s->version = ++m_content_clock;
        if (d.aspectMask) {
            s->depth_version = s->version;
            count++;
        }
    }
    if (!count) return;
    if (!m_rendering && full && (!color_mask || full_color)) {
        u32 cmask = 0;
        VkClearValue cval{};
        VkImageAspectFlags dmask = 0;
        VkClearValue dval{};
        for (u32 i = 0; i < count; i++) {
            if (att[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
                cmask |= 1u << att[i].colorAttachment;
                cval = att[i].clearValue;
            } else {
                dmask |= att[i].aspectMask;
                dval = att[i].clearValue;
            }
        }
        if (cmask || dmask) {
            begin_rendering(cmask, cmask ? &cval : nullptr, dmask, dmask ? &dval : nullptr);
            stats.clears++;
            return;
        }
    }
    begin_rendering();
    const scale2d& sc = m_fb.scale;
    const u32 rx = sc.x.edge(x0 * m_fb.aa_u), ry = sc.y.edge(y0 * m_fb.aa_v);
    const VkClearRect rect{ { { (int32_t)rx, (int32_t)ry }, { sc.x.edge(x1 * m_fb.aa_u) - rx, sc.y.edge(y1 * m_fb.aa_v) - ry } }, 0, 1 };
    vkCmdClearAttachments(cmd(), count, att, 1, &rect);
    stats.clears++;
}

void renderer::on_draw(const rsx::draw_clause& clause)
{
    const u32 id = m_trace_draws++;
    if (!bind_framebuffer(FB_DRAW)) {
        if (m_trace)
            std::fprintf(m_trace, "[trace] %u dropped: no render target (clip %ux%u format %08X target %X color %08X zeta %08X)\n", id,
                         r(rsx::M_SURFACE_CLIP_H) >> 16, r(rsx::M_SURFACE_CLIP_V) >> 16, r(rsx::M_SURFACE_FORMAT),
                         r(rsx::M_SURFACE_TARGET), r(rsx::M_SURFACE_COLOR_A), r(rsx::M_SURFACE_ZETA));
        return;
    }
    load_attachments();
    if (!draw_setup()) {
        m_occlusion.note_dropped();
        if (m_trace) std::fprintf(m_trace, "[trace] %u skipped: %s program compiling or failed\n", id, m_vp ? "fragment" : "vertex");
        return;
    }
    draw_execute(clause, id);
}

void renderer::trace_draw(u32 id, u32 prim, u32 count, bool indexed) const
{
    const u32 ch = r(rsx::M_SURFACE_CLIP_H), cv = r(rsx::M_SURFACE_CLIP_V), sh = r(rsx::M_SCISSOR_H), sv = r(rsx::M_SCISSOR_V);
    const u32 wo = r(rsx::M_WINDOW_OFFSET);
    std::fprintf(m_trace,
                 "[trace] %u prim %u %s %u | color %08X fmt %d %ux%u aa %ux%u depth %08X fmt %d | clip %u,%u %ux%u win %u,%u scissor %u,%u %ux%u"
                 " | vp scale %.2f %.2f %.4f offset %.2f %.2f %.4f | z test %u write %u func %X stencil %u | cmask %08X blend %u atest %u func %X ref %X"
                 " | cull %u face %X | vp %016llX fp %016llX\n",
                 id, prim, indexed ? "idx" : "arr", count, m_fb.color[0] ? m_fb.color[0]->ea : 0u, (int)m_fb.color_format[0], m_fb.width,
                 m_fb.height, m_fb.aa_u, m_fb.aa_v, m_fb.depth ? m_fb.depth->ea : 0u, (int)m_fb.depth_format, ch & 0xFFFFu, cv & 0xFFFFu, ch >> 16,
                 cv >> 16, wo & 0xFFFFu, wo >> 16, sh & 0xFFFFu, sv & 0xFFFFu, sh >> 16, sv >> 16, f(rsx::M_VIEWPORT_SCALE),
                 f(rsx::M_VIEWPORT_SCALE + 4u), f(rsx::M_VIEWPORT_SCALE + 8u), f(rsx::M_VIEWPORT_OFFSET), f(rsx::M_VIEWPORT_OFFSET + 4u),
                 f(rsx::M_VIEWPORT_OFFSET + 8u), r(rsx::M_DEPTH_TEST_ENABLE), r(rsx::M_DEPTH_MASK), r(rsx::M_DEPTH_FUNC),
                 r(rsx::M_STENCIL_TEST_ENABLE), r(rsx::M_COLOR_MASK), r(rsx::M_BLEND_ENABLE), r(rsx::M_ALPHA_TEST_ENABLE), r(rsx::M_ALPHA_FUNC),
                 r(rsx::M_ALPHA_REF), r(rsx::M_CULL_FACE_ENABLE), r(rsx::M_CULL_FACE), (unsigned long long)(m_vp ? m_vp->hash : 0),
                 (unsigned long long)(m_fp ? m_fp->hash : 0));
    if (r(rsx::M_STENCIL_TEST_ENABLE)) {
        std::fprintf(m_trace,
                     "[trace] %u   stencil mask %02X func %X ref %02X cmp %02X ops %X/%X/%X | 2side %u back mask %02X func %X ref %02X cmp %02X ops %X/%X/%X | zsclear %08X\n",
                     id, r(rsx::M_STENCIL_MASK) & 0xFFu, r(rsx::M_STENCIL_MASK + 4u), r(rsx::M_STENCIL_MASK + 8u) & 0xFFu,
                     r(rsx::M_STENCIL_MASK + 12u) & 0xFFu, r(rsx::M_STENCIL_FAIL), r(rsx::M_STENCIL_FAIL + 4u), r(rsx::M_STENCIL_FAIL + 8u),
                     r(rsx::M_TWO_SIDED_STENCIL), r(rsx::M_BACK_STENCIL_MASK) & 0xFFu, r(rsx::M_BACK_STENCIL_MASK + 4u),
                     r(rsx::M_BACK_STENCIL_MASK + 8u) & 0xFFu, r(rsx::M_BACK_STENCIL_MASK + 12u) & 0xFFu, r(rsx::M_BACK_STENCIL_FAIL),
                     r(rsx::M_BACK_STENCIL_FAIL + 4u), r(rsx::M_BACK_STENCIL_ZPASS), r(rsx::M_ZSTENCIL_CLEAR_VALUE));
    }
    for (u32 k = 0; k < rsx::ATTRIBS; k++) {
        const u32 fmt = r(rsx::M_VERTEX_ARRAY_FORMAT + k * 4u), off = r(rsx::M_VERTEX_ARRAY_OFFSET + k * 4u);
        if (!((fmt >> 4) & 0xFu)) continue;
        const u32 ea = rsx_address((off >> 31) ? RSX_DMA_MAIN : RSX_DMA_LOCAL, off & 0x7FFFFFFFu, 16);
        u32 w[2] = {};
        if (ea) std::memcpy(w, vm_base + ea, 8);
        std::fprintf(m_trace, "[trace] %u   attr%u type %u size %u stride %u offset %08X first %08X %08X\n", id, k, fmt & 0xFu, (fmt >> 4) & 0xFu,
                     (fmt >> 8) & 0xFFu, off, __builtin_bswap32(w[0]), __builtin_bswap32(w[1]));
    }
    if (m_vp)
        for (u32 w = 0; w < std::size(m_vp->info.constants_used); w++)
            for (u32 bits = m_vp->info.constants_used[w]; bits; bits &= bits - 1u) {
                const u32 i = w * 32u + (u32)__builtin_ctz(bits);
                float c[4];
                std::memcpy(c, constants + (size_t)i * 4u, sizeof c);
                std::fprintf(m_trace, "[trace] %u   vpconst%u %.4f %.4f %.4f %.4f\n", id, i, c[0], c[1], c[2], c[3]);
            }
    if (m_fp) {
        const u32* ucode = reinterpret_cast<const u32*>(vm_base + m_fp_ea);
        for (u32 i = 0; i < m_fp->info.constant_count; i++) {
            float c[4];
            for (u32 w = 0; w < 4; w++) {
                u32 v = __builtin_bswap32(ucode[m_fp->info.constant_word[i] + w]);
                v = (v << 16) | (v >> 16);
                std::memcpy(&c[w], &v, 4);
            }
            std::fprintf(m_trace, "[trace] %u   fpconst%u %.4f %.4f %.4f %.4f\n", id, i, c[0], c[1], c[2], c[3]);
        }
    }
    const u32 used = m_fp ? m_fp->info.texture_mask : 0u;
    for (u32 u = 0; u < rsx::TEXTURES; u++) {
        if (!((used >> u) & 1u) || !m_units[u].valid) continue;
        const unit_binding& b = m_units[u];
        std::fprintf(m_trace, "[trace] %u   tex%u %s | %08X gcm %02X %ux%u lv %u vk %d %s | filter %08X address %08X ctrl0 %08X remap %08X ctrl3 %08X\n", id, u,
                     m_texture_path[u] ? m_texture_path[u] : "?", b.desc.offset, b.desc.gcm_format, b.desc.width, b.desc.height, b.desc.levels, (int)b.desc.format,
                     b.desc.linear ? "lin" : "swz", b.regs.filter, b.regs.address, b.regs.control0, b.regs.control1, b.regs.control3);
    }
}

void renderer::on_report(u32 method, u32 value)
{
    switch (method) {
    case rsx::M_ZPASS_PIXEL_COUNT_ENABLE:
        if (!value && m_occlusion.active()) m_occlusion.end(cmd());
        m_occlusion.enable(value != 0);
        break;
    case rsx::M_CLEAR_REPORT_VALUE:
        if (value != 1u) break;
        if (m_occlusion.active()) m_occlusion.end(cmd());
        m_occlusion.clear();
        queued();
        break;
    default:
        break;
    }
}

bool renderer::report(u32 type, u32 ea)
{
    const bool counted = type == 1u;
    if (counted && m_occlusion.active()) m_occlusion.end(cmd());
    if (m_occlusion.report(ea, counted) && !hle_window(ea, 16u)) flush();
    queued();
    return true;
}

bool renderer::defer(const rsx_write& w)
{
    if (!m_occlusion.ordered(w)) return false;
    const bool flush_reports = w.barrier && m_occlusion.has_pending_reports();
    download(w.src, w.src_size);
    m_occlusion.defer(w);
    if (flush_reports || !hle_window(w.ea, w.size) || !hle_window(w.src, w.src_size)) flush();
    queued();
    if (w.barrier) stats.deferred_labels++;
    else stats.deferred_transfers++;
    return true;
}

void renderer::queued()
{
    if (!m_recording) m_occlusion.submitted(*m_submitted);
}

surface* renderer::scanout_surface(u32 ea, u32 pitch) const
{
    for (const auto& p : m_surfaces)
        if (!p->depth && p->ea == ea && p->state == SURFACE_VALID && p->bpp == 4 && p->pitch == pitch) return p.get();
    return nullptr;
}

u64 renderer::content(u32 ea, u32 pitch) const
{
    const surface* s = scanout_surface(ea, pitch);
    return s ? s->version : 0;
}

void renderer::present_source(u32 ea, u32 width, u32 height, u32 pitch, image*& out, scale2d& scale, VkCommandBuffer& c)
{
    out = nullptr;
    scale = {};
    if (surface* s = scanout_surface(ea, pitch)) {
        c = cmd();
        end_rendering();
        out = &s->img;
        scale = s->scale;
        if (m_trace) std::fprintf(m_trace, "[trace] scanout surface %08X %ux%u image %ux%u\n", ea, width, height, s->img.width, s->img.height);
        return;
    }
    if (m_trace) std::fprintf(m_trace, "[trace] scanout memory %08X %ux%u pitch %u\n", ea, width, height, pitch);
    if (m_display.width != width || m_display.height != height) {
        discard(m_display);
        if (!create_image(m_display, VK_FORMAT_B8G8R8A8_UNORM, width, height,
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT))
            return;
    }
    settle(ea, pitch * height);
    const vk_slice slice = ring_alloc((VkDeviceSize)width * height * 4u, 16);
    if (!slice.ptr) return;
    c = cmd();
    end_rendering();
    const uint8_t* src = vm_base + ea;
    for (u32 y = 0; y < height; y++)
        bswap32_row(slice.ptr + (size_t)y * width * 4u, src + (size_t)y * pitch, width * 4u);
    const trace_span span(*this, c, "scanout upload %ux%u", width, height);
    barrier(c, m_display, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = slice.offset;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { width, height, 1 };
    vkCmdCopyBufferToImage(c, slice.buffer, m_display.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    out = &m_display;
}

void renderer::read_back(u32 ea, u32 size)
{
    settle(ea, size);
    download(ea, size);
}

void renderer::download(u32 ea, u32 size)
{
    m_downloads.clear();
    for (auto& p : m_surfaces)
        if (p->gpu_dirty && !p->depth && ranges_overlap(p->ea, p->bytes(), ea, size)) {
            m_downloads.emplace_back(p.get(), 0);
            stats.surface_stalls++;
            stats.stall_bytes += p->bytes();
        }
    if (m_downloads.empty()) return;
    const auto start = std::chrono::steady_clock::now();
    download_surfaces();
    stall(start, ea, size);
}

void renderer::settle(u32 ea, u32 size)
{
    if (!m_occlusion.pending(ea, size)) return;
    flush();
    queued();
    await_writes(ea, size);
}

void renderer::await_writes(u32 ea, u32 size)
{
    if (!m_occlusion.pending(ea, size)) return;
    const auto start = std::chrono::steady_clock::now();
    m_occlusion.settle(ea, size);
    stats.write_stalls++;
    stall(start, ea, size);
}

void renderer::drain()
{
    if (m_occlusion.idle()) return;
    flush();
    queued();
    const auto start = std::chrono::steady_clock::now();
    m_occlusion.drain();
    stats.write_stalls++;
    stall(start, 0, 0);
}

void renderer::stall(std::chrono::steady_clock::time_point start, u32 ea, u32 size)
{
    stats.stall_ns += (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    stats.stall_ea = ea;
    stats.stall_size = size;
}

void renderer::wrote(u32 ea, u32 size)
{
    mark_written(ea, size);
    bool changed = false;
    for (auto& p : m_surfaces) {
        if (!ranges_overlap(p->ea, p->bytes(), ea, size)) continue;
        if (p.get() == m_fb.depth) continue;
        bool bound = false;
        for (surface* b : m_fb.color) bound |= b == p.get();
        if (bound) continue;
        p->state = SURFACE_UNINITIALIZED;
        p->gpu_dirty = false;
        changed = true;
    }
    if (changed) m_binding_gen++;
}

surface* renderer::surface_at(u32 ea, u32 pitch, u32 bpp, u32& x, u32& y)
{
    for (auto& p : m_surfaces) {
        surface* s = p.get();
        if (s->depth || s->pitch != pitch || s->bpp != bpp || s->aa_u != 1u || s->aa_v != 1u || ea < s->ea || ea - s->ea >= s->bytes()) continue;
        const u32 rel = ea - s->ea;
        if ((rel % pitch) % bpp) continue;
        x = (rel % pitch) / bpp;
        y = rel / pitch;
        return s;
    }
    return nullptr;
}

bool renderer::blit(const rsx_blit& b)
{
    u32 sx = 0, sy = 0;
    surface* src = surface_at(b.src_ea, b.src_pitch, b.bpp, sx, sy);
    if (!src || src->state != SURFACE_VALID || (float)sx + b.src_x1 > (float)src->width || (float)sy + b.src_y1 > (float)src->height)
        return false;
    int32_t so[4];
    const float sf[4] = { (float)sx + b.src_x0, (float)sy + b.src_y0, (float)sx + b.src_x1, (float)sy + b.src_y1 };
    for (int i = 0; i < 4; i++)
        if (!scaled_edge(sf[i], (i & 1) ? src->scale.y : src->scale.x, so[i])) return false;
    const u32 dst_bytes = b.dst_pitch * (b.dst_y + b.dst_h);
    if (ranges_overlap(src->ea, src->bytes(), b.dst_ea, dst_bytes)) return false;
    const VkFormat native = color_format(src->gcm_format);
    if (!blittable(src->img.format, native, b.bilinear)) return false;
    u32 dx = 0, dy = 0;
    surface* dst = surface_at(b.dst_ea, b.dst_pitch, b.bpp, dx, dy);
    if (dst && (dx + b.dst_x + b.dst_w > dst->width || dy + b.dst_y + b.dst_h > dst->height || color_format(dst->gcm_format) != native ||
                !blittable(src->img.format, dst->img.format, b.bilinear)))
        return false;
    const bool created = !dst;
    if (created) {
        dst = surface_for(b.dst_ea, b.dst_pitch, b.dst_x + b.dst_w, b.dst_y + b.dst_h, src->gcm_format, false, 1, 1);
        if (!dst) return false;
    }
    dx += b.dst_x;
    dy += b.dst_y;
    if (dst->state != SURFACE_VALID) {
        if ((dx || dy || b.dst_w != dst->width || b.dst_h != dst->height) && !load_surface(*dst)) {
            if (created) retire(dst);
            return false;
        }
        dst->state = SURFACE_VALID;
    }
    VkCommandBuffer c = cmd();
    end_rendering();
    const trace_span span(*this, c, "blit %ux%u to %ux%u", b.src_x1 > b.src_x0 ? (u32)(b.src_x1 - b.src_x0) : 0u,
                          b.src_y1 > b.src_y0 ? (u32)(b.src_y1 - b.src_y0) : 0u, b.dst_w, b.dst_h);
    barrier(c, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const scale2d& ds = dst->scale;
    VkImageBlit region{};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffsets[0] = { so[0], so[1], 0 };
    region.srcOffsets[1] = { so[2], so[3], 1 };
    region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstOffsets[0] = { (int32_t)ds.x.edge(dx), (int32_t)ds.y.edge(dy), 0 };
    region.dstOffsets[1] = { (int32_t)ds.x.edge(dx + b.dst_w), (int32_t)ds.y.edge(dy + b.dst_h), 1 };
    vkCmdBlitImage(c, src->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   b.bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    dst->gpu_dirty = true;
    dst->version = ++m_content_clock;
    stats.blits++;
    return true;
}

void renderer::flip_reset()
{
    end_rendering();
    if (m_trace) {
        std::fprintf(m_trace, "[trace] frame end, %u draws\n", m_trace_draws);
        if (m_trace_timed) trace_report();
        if (m_trace_pool) vkResetQueryPool(m_d->dev, m_trace_pool, 0, k_trace_queries + k_trace_points);
        m_trace_spans.clear();
        m_trace_points.clear();
        m_trace_open = false;
        if (trace_frames.fetch_sub(1, std::memory_order_relaxed) <= 1) {
            trace_frames.store(0, std::memory_order_relaxed);
            std::fclose(m_trace);
            m_trace = nullptr;
            m_trace_timed = false;
        } else {
            std::fprintf(m_trace, "[trace] frame %llu\n", (unsigned long long)m_flips);
        }
    }
    m_trace_draws = 0;
    if (!m_trace && trace_frames.load(std::memory_order_relaxed)) {
        char name[48];
        std::snprintf(name, sizeof name, "trace_%llu.txt", (unsigned long long)m_flips);
        m_trace = std::fopen(name, "w");
        if (m_trace) {
            std::setvbuf(m_trace, nullptr, _IOFBF, 4u << 20);
            std::fprintf(m_trace, "[trace] frame %llu\n", (unsigned long long)m_flips);
            std::fprintf(stderr, "[vk] F12 trace -> %s\n", name);
            m_trace_timed = true;
        }
        if (m_trace && !m_trace_pool) {
            VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = k_trace_queries + k_trace_points;
            if (vkCreateQueryPool(m_d->dev, &qi, nullptr, &m_trace_pool) != VK_SUCCESS) m_trace_pool = VK_NULL_HANDLE;
        }
        if (m_trace_pool) vkResetQueryPool(m_d->dev, m_trace_pool, 0, k_trace_queries + k_trace_points);
    }
    frontend::reset();
    if (upscale_mode != RSX_VK_UPSCALE_OFF && ++m_up_frames == 300u) {
        u32 calls = 0;
        for (u32 n : m_up_count) calls += n;
        std::fprintf(stderr,
                     "[vk] upscale %u frames: upscaled %u (%u before post-processing), full-res %u, backoff %u, no request %u, failed: no scene %u, velocity %u, "
                     "invalid %u, depth size %u, dispatch %u | last %ux%u -> %ux%u\n",
                     m_up_frames, m_up_count[UP_OK], m_up_hdr, m_up_count[UP_SKIPPED], m_up_count[UP_BACKOFF], m_up_frames - std::min(calls, m_up_frames),
                     m_up_count[UP_NO_SCENE], m_up_count[UP_VELOCITY], m_up_count[UP_INVALID], m_up_count[UP_DEPTH_SIZE],
                     m_up_count[UP_DISPATCH], m_up_in[0], m_up_in[1], m_up_out[0], m_up_out[1]);
        m_up_frames = 0;
        m_up_hdr = 0;
        std::memset(m_up_count, 0, sizeof m_up_count);
    }
    if (m_up_backoff) m_up_backoff--;
    m_last_frame_upscaled = m_upscaled_this_frame;
    m_upscaled_this_frame = false;
    m_last_frame_dispatched = m_dispatched_this_frame;
    m_dispatched_this_frame = false;
    m_scene_color = nullptr;
    m_scene_depth = nullptr;
    m_scene_velocity = nullptr;
    m_hdr_scene = nullptr;
    m_velocity_copied = false;
    for (unit_binding& b : m_units) b.sampler = VK_NULL_HANDLE;
    m_fb_valid = false;
    m_fb_dirty = true;
    m_dyn_dirty = ~0u;
    const bool tight = (++m_flips & 15u) == 0 && memory_tight();
    if (tight || (m_flips & 255u) == 0) {
        const u64 texture_age = tight ? 60u : 1800u, alt_age = tight ? 8u : 256u;
        m_textures.erase_if([&](uint64_t, const std::unique_ptr<texture_entry>& e) {
            if (m_flips - e->used <= texture_age) return false;
            discard(e->img);
            m_binding_gen++;
            return true;
        });
        for (auto& p : m_surfaces) {
            surface& s = *p;
            if (m_flips - s.alt_flip > alt_age) discard(s.alt);
            if (tight && m_flips - s.aux_used > alt_age && (s.snapshot.handle || s.as_color.handle || s.native.handle)) {
                discard(s.snapshot);
                discard(s.as_color);
                discard(s.native);
                m_binding_gen++;
            }
        }
        if (tight && m_flips - m_box_flip > alt_age) discard(m_box);
        if (m_flips - m_depth_copy_flip > alt_age) release_depth_copy();
    }
    if ((m_flips & 63u) == 0) evict(64);
}

bool renderer::memory_tight()
{
    vmaSetCurrentFrameIndex(m_d->vma, (uint32_t)m_flips);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(m_d->vma, budgets);
    const VmaBudget& b = budgets[m_vram_heap];
    const bool tight = b.usage > b.budget / 10u * 9u;
    if (tight && !m_memory_tight)
        std::fprintf(stderr, "[vk] video memory %llu of %llu MB in use, releasing idle textures early\n", (unsigned long long)(b.usage >> 20),
                     (unsigned long long)(b.budget >> 20));
    m_memory_tight = tight;
    return tight;
}

void renderer::release_upscaler(int mode)
{
    m_upscaler.release_unused(mode);
    discard(m_upscale_src);
    discard(m_upscale_out);
    discard(m_velocity_copy);
    m_velocity_copied = false;
}

bool renderer::upscale_failed(upscale_result r)
{
    m_up_count[r]++;
    if (rendering_reduced()) m_up_backoff = 120;
    return false;
}

void renderer::capture_velocity(bool keep_copy)
{
    if (m_upscaled_this_frame || !m_fb.color[0]) return;
    m_scene_velocity = m_fb.color[0];
    m_velocity_copied = false;
    if (!keep_copy) return;
    surface& v = *m_scene_velocity;
    if (v.state != SURFACE_VALID || !v.img.handle || !v.img.width || !v.img.height) return;
    if (m_velocity_copy.width != v.img.width || m_velocity_copy.height != v.img.height || m_velocity_copy.format != v.img.format) {
        discard(m_velocity_copy);
        if (!create_image(m_velocity_copy, v.img.format, v.img.width, v.img.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT))
            return;
    }
    end_rendering();
    VkCommandBuffer c = cmd();
    barrier(c, v.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, m_velocity_copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy region{};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.extent = { v.img.width, v.img.height, 1 };
    vkCmdCopyImage(c, v.img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_velocity_copy.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    m_velocity_copied = true;
}

bool renderer::run_upscale(const rsx_vk_upscale_frame& frame)
{
    if (upscale_mode == RSX_VK_UPSCALE_OFF || m_upscaled_this_frame) return false;
    surface* const scene_src = frame.hdr ? m_hdr_scene : m_scene_color;
    if (!scene_src || !m_scene_depth) return upscale_failed(UP_NO_SCENE);
    if (scene_src == m_scene_velocity) return upscale_failed(UP_VELOCITY);
    if (scene_src->state != SURFACE_VALID || m_scene_depth->state != SURFACE_VALID || !scene_src->img.handle ||
        !m_scene_depth->img.handle)
        return upscale_failed(UP_INVALID);
    if (m_scene_depth->scale != scene_src->scale || m_scene_depth->img.width < scene_src->img.width ||
        m_scene_depth->img.height < scene_src->img.height)
        return upscale_failed(UP_DEPTH_SIZE);

    const bool wide = (scene_src->width * scene_src->aa_u) * 10u >= (scene_src->height * scene_src->aa_v) * 15u;
    const scale2d dst_scale = display_scale.unit() ? scale2d{} : (wide ? display_scale : scale2d{ display_scale.iso(), display_scale.iso() });
    const u32 out_w = dst_scale.x.edge(scene_src->width * scene_src->aa_u);
    const u32 out_h = dst_scale.y.edge(scene_src->height * scene_src->aa_v);
    if (!out_w || !out_h) return upscale_failed(UP_INVALID);
    if (scene_src->scale == dst_scale && resolution_scale != display_scale) {
        if (m_up_backoff) return upscale_failed(UP_BACKOFF);
        m_up_count[UP_SKIPPED]++;
        m_upscaled_this_frame = true;
        m_upscale_resync = true;
        return true;
    }

    constexpr VkFormat k_up_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    surface& scene = *scene_src;
    const VkFormat scene_fmt = scene.img.format;
    const bool direct_in = scene_fmt == k_up_fmt || scene_fmt == VK_FORMAT_R8G8B8A8_UNORM || scene_fmt == VK_FORMAT_B8G8R8A8_UNORM;
    const bool direct_out = scene_fmt == k_up_fmt || scene_fmt == VK_FORMAT_R8G8B8A8_UNORM;

    end_rendering();
    VkCommandBuffer c = cmd();
    image* color_in = &scene.img;
    if (!direct_in) {
        if (m_upscale_src.width != scene.img.width || m_upscale_src.height != scene.img.height) {
            discard(m_upscale_src);
            if (!create_image(m_upscale_src, k_up_fmt, scene.img.width, scene.img.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT))
                return false;
        }
        scale_blit(c, scene.img, m_upscale_src, VK_FILTER_NEAREST);
        color_in = &m_upscale_src;
    }

    image& target = scene.alt;
    if (!target.handle || target.width != out_w || target.height != out_h || target.format != scene_fmt ||
        (direct_out && !(target.usage & VK_IMAGE_USAGE_STORAGE_BIT))) {
        discard(target);
        if (!create_image(target, scene_fmt, out_w, out_h, surface_usage(false, direct_out), VK_IMAGE_ASPECT_COLOR_BIT)) return false;
    }
    image* out = &target;
    if (!direct_out) {
        if (m_upscale_out.width != out_w || m_upscale_out.height != out_h) {
            discard(m_upscale_out);
            if (!create_image(m_upscale_out, k_up_fmt, out_w, out_h, surface_usage(false, true), VK_IMAGE_ASPECT_COLOR_BIT)) return false;
        }
        out = &m_upscale_out;
    }

    const VkImageView depth_view = (m_scene_depth->img.aspect == VK_IMAGE_ASPECT_DEPTH_BIT)
        ? m_scene_depth->img.view
        : view_for(m_scene_depth->img, VK_IMAGE_VIEW_TYPE_2D, m_scene_depth->img.format, VK_IMAGE_ASPECT_DEPTH_BIT, {});

    rsx_vk_upscale_frame f = frame;
    if (std::exchange(m_upscale_resync, false)) f.reset = 1;
    if (std::exchange(m_last_upscale_hdr, frame.hdr ? 1 : 0) != (frame.hdr ? 1 : 0)) f.reset = 1;
    f.jitter_x *= (float)scene.aa_u;
    f.prev_jitter_x *= (float)scene.aa_u;
    f.vel_scale_x *= (float)scene.aa_u;
    f.jitter_y *= (float)scene.aa_v;
    f.prev_jitter_y *= (float)scene.aa_v;
    f.vel_scale_y *= (float)scene.aa_v;
    VkImageView vel_view = m_dummy[0].view;
    if (m_velocity_copied && m_velocity_copy.handle) {
        barrier(c, m_velocity_copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
        vel_view = m_velocity_copy.view;
    } else if (m_scene_velocity && m_scene_velocity != scene_src && m_scene_velocity->state == SURFACE_VALID &&
        m_scene_velocity->img.handle && m_scene_velocity->img.width && m_scene_velocity->img.height) {
        barrier(c, m_scene_velocity->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
        vel_view = m_scene_velocity->img.view;
    } else {
        f.vel_scale_x = 0.f;
        f.vel_scale_y = 0.f;
    }

    barrier(c, *color_in, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
    barrier(c, m_scene_depth->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
    barrier(c, *out, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

    const bool ok = m_upscaler.dispatch(
        c, upscale_mode, { color_in->handle, color_in->view, color_in->format, color_in->width, color_in->height },
        { m_scene_depth->img.handle, depth_view, m_scene_depth->img.format, m_scene_depth->img.width, m_scene_depth->img.height }, vel_view,
        { out->handle, out->view, out->format, out->width, out->height }, f);

    invalidate_graphics_state();
    if (!ok) {
        std::fprintf(stderr, "[vk] upscale dispatch failed: mode=%d in=%ux%u(fmt=%d) depth=%ux%u(fmt=%d) out=%ux%u(fmt=%d)\n",
                     upscale_mode, color_in->width, color_in->height, (int)color_in->format,
                     m_scene_depth->img.width, m_scene_depth->img.height, (int)m_scene_depth->img.format,
                     out_w, out_h, (int)out->format);
        return upscale_failed(UP_DISPATCH);
    }
    m_up_count[UP_OK]++;
    if (frame.hdr) m_up_hdr++;
    m_up_in[0] = color_in->width;
    m_up_in[1] = color_in->height;
    m_up_out[0] = out_w;
    m_up_out[1] = out_h;

    out->layout = VK_IMAGE_LAYOUT_GENERAL;
    out->stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    out->access = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    if (!direct_out) scale_blit(c, m_upscale_out, target, VK_FILTER_NEAREST);

    std::swap(scene.img, scene.alt);
    scene.alt_scale = scene.scale;
    scene.alt_flip = m_flips;
    discard(scene.snapshot);
    discard(scene.as_color);
    discard(scene.native);
    scene.scale = dst_scale;
    scene.version = ++m_content_clock;
    m_upscaled_this_frame = true;
    m_dispatched_this_frame = true;
    for (unit_binding& b : m_units) b.sampler = VK_NULL_HANDLE;
    m_fb_valid = false;
    m_fb_dirty = true;
    m_binding_gen++;
    dirty |= rsx::D_TEXTURES;
    return true;
}

void renderer::rescale(scale2d scale)
{
    resolution_scale = scale;
    for (unit_binding& b : m_units) b.sampler = VK_NULL_HANDLE;
    m_binding_gen++;
    m_fb_dirty = true;
    m_dyn_dirty = ~0u;
    m_fp_tex_valid = false;
    dirty |= rsx::D_TEXTURES;
    VkCommandBuffer c = cmd();
    end_rendering();
    for (auto& p : m_surfaces) {
        rescale_surface(c, *p, scale_for(p->width, p->height, p->aa_u, p->aa_v, p->depth, p->depth_only));
        discard(p->alt);
    }
}

void renderer::rescale_surface(VkCommandBuffer c, surface& s, scale2d to, bool keep)
{
    if (to == s.scale) return;
    const u32 w = to.x.edge(s.width * s.aa_u), h = to.y.edge(s.height * s.aa_v);
    image img{};
    if (s.alt.handle && s.alt_scale == to && s.alt.width == w && s.alt.height == h && s.alt.format == s.img.format) {
        img = std::move(s.alt);
        s.alt = image{};
    } else if (!create_image(img, s.img.format, w, h, surface_usage(s.depth), s.img.aspect)) {
        discard(img);
        return;
    }
    if (!keep) {
        s.state = SURFACE_UNINITIALIZED;
    } else if (s.state == SURFACE_VALID) {
        if (!s.depth) scale_blit(c, s.img, img, supports_linear_blit(s.img.format) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        else if (!scale_depth(c, s.img, img)) s.state = SURFACE_UNINITIALIZED;
    }
    discard(s.alt);
    discard(s.snapshot);
    discard(s.as_color);
    if (to.unit()) discard(s.native);
    s.alt = std::move(s.img);
    s.alt_scale = s.scale;
    s.alt_flip = m_flips;
    s.img = std::move(img);
    s.scale = to;
    s.version = ++m_content_clock;
    s.depth_version = s.version;
}


}
