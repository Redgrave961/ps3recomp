#include "vk_renderer.h"
#include "rsx_vk.h"
#include "../../../runtime/memory/vm_track.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace vk {

namespace {

std::atomic<const rsx_vk_texture_patch*> g_patch{ nullptr };

constexpr u32 k_page_shift = 12;

u32 texel_bytes(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_SRGB: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_SFLOAT: return 2;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_B8G8R8A8_SNORM: case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}

struct page_stamper {
    std::vector<u32>& stamps;
    std::vector<u32>& chunks;
    u32& clock;
    u32 stamp;
};

void stamp_page(void* user, uint32_t page)
{
    page_stamper& s = *static_cast<page_stamper*>(user);
    if (!s.stamp) s.stamp = ++s.clock;
    s.stamps[page] = s.stamp;
    s.chunks[page >> 6] = s.stamp;
}

uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

uint64_t texture_key(const rsx::texture_desc& d, u32 ea)
{
    uint64_t h = ea;
    h = mix(h, d.gcm_format | ((u32)d.linear << 8) | ((u32)d.cube << 9) | ((u32)d.border << 10) | (d.dimension << 12));
    h = mix(h, ((uint64_t)d.width << 32) | d.height);
    h = mix(h, ((uint64_t)d.depth_slices << 32) | (d.levels << 8) | d.layers);
    h = mix(h, ((uint64_t)d.pitch << 32) | (u32)d.format);
    return h;
}

VkBool32 srgb_format(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: return VK_TRUE;
    default: return VK_FALSE;
    }
}

uint64_t swizzle_key(VkImageViewType type, VkFormat format, VkImageAspectFlags aspect, const VkComponentMapping& s)
{
    return ((uint64_t)type << 56) ^ ((uint64_t)format << 24) ^ ((uint64_t)aspect << 20) ^ ((uint64_t)s.r << 12) ^ ((uint64_t)s.g << 8) ^
           ((uint64_t)s.b << 4) ^ (uint64_t)s.a;
}

}

void renderer::mark_written(u32 ea, u32 size)
{
    if (!size) return;
    m_epoch++;
    if (m_page_stamp.empty()) return;
    const u32 stamp = ++m_stamp;
    for (uint64_t p = ea >> k_page_shift; p <= ((uint64_t)ea + size - 1u) >> k_page_shift && p < m_page_stamp.size(); p++) {
        m_page_stamp[p] = stamp;
        m_chunk_stamp[p >> 6] = stamp;
    }
}

void renderer::watch(u32 ea, u32 size)
{
    if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(ea, size);
    stats.watch_calls++;
    stats.watch_bytes += size;
    if (m_page_stamp.empty()) {
        m_page_stamp.assign(1u << (32 - k_page_shift), 0u);
        m_chunk_stamp.assign(1u << (32 - k_page_shift - 6), 0u);
    }
    const u64 batch = rsx_core_batch();
    if (batch != m_scan_batch) prescan(batch);
    page_stamper s{ m_page_stamp, m_chunk_stamp, m_stamp, 0 };
    vm_track(ea, size, stamp_page, &s);
}

void renderer::prescan(u64 batch)
{
    m_scan_batch = batch;
    const auto start = stats.timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    page_stamper s{ m_page_stamp, m_chunk_stamp, m_stamp, 0 };
    stats.changed_pages += vm_track_drain(stamp_page, &s);
    stats.scans++;
    if (stats.timed)
        stats.scan_ns += (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
}

bool renderer::memory_changed(u32 ea, u32 size, u32 stamp)
{
    if (!size) return false;
    watch(ea, size);
    const uint64_t first = ea >> k_page_shift;
    const uint64_t last = std::min<uint64_t>(((uint64_t)ea + size - 1u) >> k_page_shift, m_page_stamp.size() - 1u);
    for (uint64_t c = first >> 6, c_end = last >> 6; c <= c_end; c++) {
        if (m_chunk_stamp[c] <= stamp) continue;
        const uint64_t p0 = std::max(first, c << 6);
        const uint64_t p1 = std::min(last, (c << 6) + 63u);
        for (uint64_t p = p0; p <= p1; p++)
            if (m_page_stamp[p] > stamp) return true;
    }
    return false;
}

bool renderer::memory_changed_watched(u32 ea, u32 size, u32 stamp, u32& checked_stamp)
{
    if (!size) return false;
    if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(ea, size);
    if (m_page_stamp.empty()) return false;
    const u64 batch = rsx_core_batch();
    if (batch != m_scan_batch) prescan(batch);
    if (__builtin_expect(checked_stamp == m_stamp, 1)) return false;
    const uint64_t first = ea >> k_page_shift;
    const uint64_t last = std::min<uint64_t>(((uint64_t)ea + size - 1u) >> k_page_shift, m_page_stamp.size() - 1u);
    for (uint64_t c = first >> 6, c_end = last >> 6; c <= c_end; c++) {
        if (m_chunk_stamp[c] <= stamp) continue;
        const uint64_t p0 = std::max(first, c << 6);
        const uint64_t p1 = std::min(last, (c << 6) + 63u);
        for (uint64_t p = p0; p <= p1; p++)
            if (m_page_stamp[p] > stamp) return true;
    }
    checked_stamp = m_stamp;
    return false;
}

VkImageView renderer::view_for(image& img, VkImageViewType type, VkFormat format, VkImageAspectFlags aspect, const VkComponentMapping& swizzle)
{
    const uint64_t key = swizzle_key(type, format, aspect, swizzle);
    for (auto& [k, v] : img.views)
        if (k == key) return v;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img.handle;
    vi.viewType = type;
    vi.format = format;
    vi.components = swizzle;
    vi.subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    constexpr VkImageUsageFlags k_strip = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    const VkImageViewUsageCreateInfo usage{ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr, VK_IMAGE_USAGE_SAMPLED_BIT };
    if (img.usage & k_strip) vi.pNext = &usage;
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(m_d->dev, &vi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    img.views.emplace_back(key, view);
    return view;
}

VkSampler renderer::sampler_for(const VkSamplerCreateInfo& info, const VkSamplerCustomBorderColorCreateInfoEXT* border,
                                const VkSamplerBorderColorComponentMappingCreateInfoEXT* mapping, bool allow_lod_bias)
{
    VkSamplerCreateInfo ci = info;
    if (!m_d->caps.mirror_clamp_to_edge) {
        if (ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (ci.addressModeW == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
    if (ci.anisotropyEnable && !m_d->features.features.samplerAnisotropy) {
        ci.anisotropyEnable = VK_FALSE;
        ci.maxAnisotropy = 1.f;
    } else if (ci.anisotropyEnable) {
        ci.maxAnisotropy = std::clamp(ci.maxAnisotropy, 1.f, std::max(m_d->props.limits.maxSamplerAnisotropy, 1.f));
    }
    if (allow_lod_bias && rendering_reduced() && ci.maxLod > 0.f)
        ci.mipLodBias += std::log2((float)resolution_scale.x.edge(1280u) / (float)display_scale.x.edge(1280u)) - 1.f;
    const float max_bias = m_d->props.limits.maxSamplerLodBias;
    ci.mipLodBias = std::clamp(std::floor(ci.mipLodBias * 16.f + 0.5f) * 0.0625f, -max_bias, max_bias);
    if (ci.mipLodBias == 0.f) ci.mipLodBias = 0.f;

    const u32 max_custom = m_d->caps.max_custom_border_samplers > 16u ? m_d->caps.max_custom_border_samplers - 16u : 0u;
    if (border && (!m_d->caps.custom_border_color || m_custom_border_count >= max_custom)) {
        border = nullptr;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }

    const uint64_t h = rsx::sampler_key(ci, border, mapping);
    if (const VkSampler* found = m_samplers.find(h)) return *found;

    const VkSampler fallback = ci.compareEnable ? m_dummy_shadow_sampler : m_dummy_sampler;
    const u32 limit = m_d->props.limits.maxSamplerAllocationCount > 64u ? m_d->props.limits.maxSamplerAllocationCount - 64u : 64u;
    if (m_sampler_count >= limit) {
        ci.mipLodBias = 0.f;
        border = nullptr;
        if (ci.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT || ci.borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT)
            ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        const uint64_t fh = rsx::sampler_key(ci, nullptr, mapping);
        if (const VkSampler* found = m_samplers.find(fh)) return *found;
        return fallback;
    }

    VkSamplerBorderColorComponentMappingCreateInfoEXT chained{};
    if (mapping) {
        chained = *mapping;
        chained.pNext = border;
        ci.pNext = &chained;
    } else {
        ci.pNext = border;
    }
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(m_d->dev, &ci, nullptr, &s) != VK_SUCCESS || !s) {
        if (border) {
            border = nullptr;
            chained.pNext = nullptr;
            ci.pNext = mapping ? &chained : nullptr;
            ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            const uint64_t fh = rsx::sampler_key(ci, nullptr, mapping);
            if (const VkSampler* found = m_samplers.find(fh)) return *found;
            if (vkCreateSampler(m_d->dev, &ci, nullptr, &s) == VK_SUCCESS && s) {
                m_samplers[fh] = s;
                m_sampler_count++;
                return s;
            }
        }
        return fallback;
    }
    m_samplers[h] = s;
    m_sampler_count++;
    if (border) m_custom_border_count++;
    return s;
}

void renderer::describe_units(u32 first, u32 last)
{
    const VkPhysicalDeviceLimits& lim = m_d->props.limits;
    const vk_caps& caps = m_d->caps;
    const rsx::texture_support support{ lim.maxImageDimension2D, lim.maxImageDimension3D, lim.maxImageDimensionCube, caps.r8_srgb,
                                        caps.r8g8_srgb, caps.bgra8_snorm, caps.r16g16_snorm };
    for (u32 u = first; u < last; u++) {
        unit_binding& b = m_units[u];
        const rsx::texture_regs g = unit_regs(u);
        if (b.described && !std::memcmp(&g, &b.regs, sizeof g)) continue;
        const bool vertex = u >= rsx::TEXTURES;
        const bool had_sampler = b.described && b.valid && b.sampler != VK_NULL_HANDLE;
        const rsx::texture_regs old_regs = b.regs;
        const rsx::texture_desc old_desc = b.desc;
        b.regs = g;
        b.described = true;
        b.valid = rsx::texture_describe(g, vertex, support, b.desc);
        const bool keep_sampler = had_sampler && b.valid &&
            old_regs.address == g.address && old_regs.control0 == g.control0 &&
            old_regs.control1 == g.control1 && old_regs.control3 == g.control3 &&
            old_regs.filter == g.filter && old_regs.border == g.border &&
            (!vertex || old_regs.format == g.format) &&
            old_desc.dimension == b.desc.dimension && old_desc.cube == b.desc.cube &&
            old_desc.levels == b.desc.levels && old_desc.depth == b.desc.depth &&
            old_desc.gcm_format == b.desc.gcm_format && old_desc.format == b.desc.format &&
            old_desc.ops.sign_mask == b.desc.ops.sign_mask &&
            old_desc.ops.depth_compare == b.desc.ops.depth_compare &&
            old_desc.ops.unnormalized == b.desc.ops.unnormalized;
        if (!keep_sampler) b.sampler = VK_NULL_HANDLE;
    }
}

rsx::texture_regs renderer::unit_regs(u32 u) const
{
    const bool vertex = u >= rsx::TEXTURES;
    const u32 base = vertex ? rsx::M_VTEX_OFFSET + (u - rsx::TEXTURES) * 0x20u : rsx::M_TEXTURE_OFFSET + u * 0x20u;
    rsx::texture_regs g{};
    g.offset = r(base);
    g.format = r(base + 0x04u);
    g.address = r(base + 0x08u);
    g.control0 = r(base + 0x0Cu);
    g.filter = r(base + 0x14u);
    g.image_rect = r(base + 0x18u);
    g.border = r(base + 0x1Cu);
    if (vertex) {
        g.control3 = r(base + 0x10u);
    } else {
        g.control1 = r(base + 0x10u);
        g.control2 = r(rsx::M_TEXTURE_CONTROL2 + u * 4u);
        g.control3 = r(rsx::M_TEXTURE_CONTROL3 + u * 4u);
    }
    return g;
}

image* renderer::depth_as_color(surface& s)
{
    image& dst = s.as_color;
    s.aux_used = m_flips;
    const bool d16 = s.bpp == 2;
    if (d16 && !m_d->caps.r16_uint_storage) return nullptr;
    const VkFormat packed = d16 ? VK_FORMAT_R16_UINT : VK_FORMAT_R32_UINT;
    if (dst.width != s.img.width || dst.height != s.img.height || dst.format != packed) {
        discard(dst);
        if (!create_image(dst, packed, s.img.width, s.img.height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT))
            return nullptr;
        s.as_color_version = ~0ull;
    }
    if (s.as_color_version == s.depth_version) return &dst;
    const u32 w = s.img.width, h = s.img.height;
    const VkComponentMapping identity{};
    const VkImageView dv = view_for(s.img, VK_IMAGE_VIEW_TYPE_2D, s.img.format, VK_IMAGE_ASPECT_DEPTH_BIT, identity);
    const VkImageView sv = d16 ? dv : view_for(s.img, VK_IMAGE_VIEW_TYPE_2D, s.img.format, VK_IMAGE_ASPECT_STENCIL_BIT, identity);
    if (!dv || !sv) return nullptr;
    VkCommandBuffer c = cmd();
    end_rendering();
    const trace_span span(*this, c, "depth pack %ux%u", w, h);
    barrier(c, s.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(c, dst, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    m_depth_pack.record(c, dv, sv, dst.view, w, h, d16, s.depth_float);
    s.as_color_version = s.depth_version;
    return &dst;
}

VkFormatFeatureFlags renderer::format_features(VkFormat format)
{
    if (const VkFormatFeatureFlags* cached = m_format_features.find(format)) return *cached;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(m_d->gpu, format, &fp);
    m_format_features[format] = fp.optimalTilingFeatures;
    return fp.optimalTilingFeatures;
}

bool renderer::supports_linear_blit(VkFormat format)
{
    constexpr VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (format_features(format) & need) == need;
}

bool renderer::blittable(VkFormat src, VkFormat dst, bool linear)
{
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | (linear ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0u);
    return (format_features(src) & need) == need && (format_features(dst) & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

bool renderer::image_supported(const VkImageCreateInfo& ii)
{
    const image_query key{ (u32)ii.format, (u32)ii.imageType, (u32)ii.tiling, ii.usage, ii.flags };
    const VkImageFormatProperties* caps = m_image_caps.find(key);
    if (!caps) {
        VkImageFormatProperties p{};
        if (vkGetPhysicalDeviceImageFormatProperties(m_d->gpu, ii.format, ii.imageType, ii.tiling, ii.usage, ii.flags, &p) != VK_SUCCESS) {
            p = {};
            std::fprintf(stderr, "[vk] image format %d type %d usage 0x%X flags 0x%X is not supported\n", (int)ii.format, (int)ii.imageType,
                         ii.usage, ii.flags);
        }
        caps = &(m_image_caps[key] = p);
    }
    return ii.extent.width <= caps->maxExtent.width && ii.extent.height <= caps->maxExtent.height &&
           ii.extent.depth <= caps->maxExtent.depth && ii.mipLevels <= caps->maxMipLevels && ii.arrayLayers <= caps->maxArrayLayers &&
           (caps->sampleCounts & ii.samples);
}

image* renderer::native_image(surface& s, image& source)
{
    image& low = s.native;
    s.aux_used = m_flips;
    const u32 w = s.width * s.aa_u, h = s.height * s.aa_v;
    if (low.width != w || low.height != h || low.format != s.img.format) {
        discard(low);
        if (!create_image(low, s.img.format, w, h,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT))
            return nullptr;
        s.native_version = ~0ull;
    }
    if (s.native_version == s.version) return &low;
    const u32 sx = w ? source.width / w : 0u, sy = h ? source.height / h : 0u;
    const bool direct_ok = sx == sy && sx >= downscale::k_min_direct_scale && sx <= downscale::k_max_direct_scale && sx * w == source.width &&
                           sy * h == source.height;
    VkCommandBuffer c = cmd();
    end_rendering();
    if (direct_ok) {
        const trace_span span(*this, c, "box downscale %ux%u to %ux%u", source.width, source.height, w, h);
        barrier(c, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        barrier(c, low, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        if (m_downscale.record_direct(c, source.view, low.view, low.format, w, h, sx)) {
            invalidate_graphics_state();
            s.native_version = s.version;
            return &low;
        }
    }
    if (!direct_ok && source.width <= w * 2u && source.height <= h * 2u && supports_linear_blit(source.format)) {
        const trace_span span(*this, c, "linear downscale %ux%u to %ux%u", source.width, source.height, w, h);
        scale_blit(c, source, low, VK_FILTER_LINEAR);
        s.native_version = s.version;
        return &low;
    }
    m_box_flip = m_flips;
    if (m_box.width < w || m_box.height < h) {
        const u32 bw = std::max(m_box.width, w), bh = std::max(m_box.height, h);
        discard(m_box);
        if (!create_image(m_box, VK_FORMAT_R32G32B32A32_SFLOAT, bw, bh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT))
            return nullptr;
    }
    const trace_span span(*this, c, "box downscale %ux%u to %ux%u", source.width, source.height, w, h);
    barrier(c, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(c, m_box, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    m_downscale.record(c, source.view, m_box.view, w, h, source.width, source.height);
    barrier(c, m_box, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(c, low, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit region{};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
    region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
    vkCmdBlitImage(c, m_box.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, low.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    s.native_version = s.version;
    return &low;
}

bool renderer::resolve_texture(u32 unit, bool vertex, VkDescriptorImageInfo& out, rsx_spv_texture_state& state, u8* patch_tag)
{
    if (patch_tag) *patch_tag = 0;
    const u32 slot = vertex ? rsx::TEXTURES + unit : unit;
    unit_binding& b = m_units[slot];
    const char*& path = m_texture_path[slot];
    path = "dummy: unit disabled";
    if (!b.valid) return false;
    const rsx::texture_desc& d = b.desc;
    const u32 ea = rsx_address(d.location ? RSX_DMA_MAIN : RSX_DMA_LOCAL, d.offset, d.guest_size);
    path = "dummy: address out of range";
    if (!ea) return false;

    const VkPipelineStageFlags2 read_stage = vertex ? VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    const rsx_vk_texture_patch* const patch = g_patch.load(std::memory_order_acquire);
    u32 cur_variant = 0u;
    bool variant_ready = false;
    auto get_variant = [&]() -> u32 {
        if (!variant_ready) {
            cur_variant = patch ? patch->variant() : 0u;
            variant_ready = true;
        }
        return cur_variant;
    };
    unit_resolved& cached = m_resolved[slot];
    if (!m_trace && cached.valid && cached.ea == ea && cached.generation == m_binding_gen &&
        !std::memcmp(&cached.regs, &b.regs, sizeof b.regs)) {
        if (cached.surf) {
            surface* cs = cached.surf;
            bool bound = cs == m_fb.depth;
            for (u32 k = 0; k < m_fb.count && !bound; k++)
                if (m_fb.color[k] == cs) bound = true;
            const u64 ver = cs->depth ? cs->depth_version : cs->version;
            if (!bound && cs->state == SURFACE_VALID && cached.surf_version == ver && cached.fb_scale == m_fb.scale && readable(*cached.surf_img, read_stage)) {
                if (cached.surf_img != &cs->img) cs->aux_used = m_flips;
                path = "surface";
                out = cached.info;
                state = cached.state;
                return true;
            }
        } else if (cached.patch_tag == 0 || cached.variant == get_variant()) {
            texture_entry* ce = cached.entry;
            bool fresh = cached.epoch == m_epoch;
            if (!fresh && ce->img.layout != VK_IMAGE_LAYOUT_UNDEFINED) {
                if (ce->checked == m_epoch) {
                    cached.epoch = m_epoch;
                    fresh = true;
                } else if (!memory_changed_watched(ea, d.guest_size, ce->stamp, ce->checked_stamp)) {
                    ce->checked = m_epoch;
                    cached.epoch = m_epoch;
                    fresh = true;
                }
            }
            if (fresh && readable(ce->img, read_stage)) {
                ce->used = m_flips;
                path = "memory";
                out = cached.info;
                state = cached.state;
                if (patch_tag) *patch_tag = cached.patch_tag;
                return true;
            }
        }
    }
    cached.valid = false;

    const auto unit_sampler = [&](VkFormat view) {
        if (b.sampler && (b.sampler_format == VK_FORMAT_UNDEFINED || b.sampler_format == view)) return b.sampler;
        VkSamplerCustomBorderColorCreateInfoEXT border{ VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT };
        VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        rsx::texture_sampler(b.regs, vertex, d, m_d->props.limits.maxSamplerAnisotropy, m_d->caps.border_color_swizzle, si, border);
        const bool custom = si.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT || si.borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT;
        const bool formatted = custom && (!m_d->caps.custom_border_without_format || view == VK_FORMAT_B4G4R4A4_UNORM_PACK16);
        border.format = formatted ? view : VK_FORMAT_UNDEFINED;
        const bool clamped = si.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || si.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                             si.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        const VkComponentMapping& sw = d.swizzle;
        const bool mapped = clamped && m_d->caps.border_color_swizzle &&
                            !((sw.r == VK_COMPONENT_SWIZZLE_IDENTITY || sw.r == VK_COMPONENT_SWIZZLE_R) &&
                              (sw.g == VK_COMPONENT_SWIZZLE_IDENTITY || sw.g == VK_COMPONENT_SWIZZLE_G) &&
                              (sw.b == VK_COMPONENT_SWIZZLE_IDENTITY || sw.b == VK_COMPONENT_SWIZZLE_B) &&
                              (sw.a == VK_COMPONENT_SWIZZLE_IDENTITY || sw.a == VK_COMPONENT_SWIZZLE_A));
        const VkSamplerBorderColorComponentMappingCreateInfoEXT mapping{ VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT,
                                                                         nullptr, sw, srgb_format(view) };
        b.sampler = sampler_for(si, custom ? &border : nullptr, mapped ? &mapping : nullptr, !vertex);
        b.sampler_format = formatted || mapped ? view : VK_FORMAT_UNDEFINED;
        return b.sampler;
    };

    u32 control = (u32)(d.ops.gamma_mask & 0xFu) << RSX_SPV_TEXC_GAMMA_SHIFT;
    control |= (u32)(d.ops.bx2_mask & 0xFu) << RSX_SPV_TEXC_EXPAND_SHIFT;
    control |= (u32)(d.ops.sign_mask & 0xFu) << RSX_SPV_TEXC_SEXT_SHIFT;
    if (!vertex && ((b.regs.control0 >> 2) & 1u)) control |= RSX_SPV_TEXC_ALPHAKILL;
    if (d.gcm_format == 0x91u || d.gcm_format == 0x93u) control |= RSX_SPV_TEXC_DEPTH_FLOAT;
    if (d.gcm_format == 0x94u || d.gcm_format == 0x95u) control |= RSX_SPV_TEXC_CHANNELS16;
    if (d.ops.unnormalized) control |= RSX_SPV_TEXC_UNNORMALIZED;
    state.control = control;
    state.remap = 0;
    state.scale[0] = (d.ops.unnormalized || d.ops.depth_compare) ? 1.0f / (float)std::max(d.width, 1u) : 1.0f;
    state.scale[1] = (d.ops.unnormalized || d.ops.depth_compare) ? 1.0f / (float)std::max(d.height, 1u) : 1.0f;

    const VkImageViewType type = d.cube ? VK_IMAGE_VIEW_TYPE_CUBE : d.dimension == 3 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkCommandBuffer c = cmd();

    const char* skipped = nullptr;
    for (size_t si = m_surfaces.size(); si-- > 0;) {
        surface* s = m_surfaces[si].get();
        if (s->ea != ea) continue;
        if (s->state != SURFACE_VALID) { skipped = "memory: surface not valid"; continue; }
        if (d.cube || d.dimension == 3) { skipped = "memory: surface sampled as cube/3D"; continue; }
        if (d.converted) { skipped = "memory: surface sampled through a converted format"; continue; }
        if (s->depth && !d.depth) {
            if (d.compressed || s->bpp != texel_bytes(d.format)) {
                skipped = "memory: depth surface sampled as color of another size";
                continue;
            }
            image* packed = depth_as_color(*s);
            path = "dummy: depth pack failed";
            if (!packed) return false;
            if (!readable(*packed, read_stage)) end_rendering();
            barrier(c, *packed, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    read_stage, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            const VkImageView view = view_for(*packed, VK_IMAGE_VIEW_TYPE_2D, d.format, VK_IMAGE_ASPECT_COLOR_BIT, d.swizzle);
            if (!view) return false;
            path = "depth packed as color";
            out = { unit_sampler(d.format), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            cached = { true, 0, 0, b.regs, ea, 0, m_binding_gen, nullptr, s, packed, s->depth_version, m_fb.scale, out, state };
            return true;
        }
        if (s->depth != d.depth) { skipped = "memory: color surface sampled as depth"; continue; }
        const bool promoted = !s->depth && s->img.format == VK_FORMAT_R16G16B16A16_UNORM && s->bpp == 4u;
        const bool rgba8_tex = d.format == VK_FORMAT_B8G8R8A8_UNORM || d.format == VK_FORMAT_B8G8R8A8_SRGB ||
                               d.format == VK_FORMAT_B8G8R8A8_SNORM || d.format == VK_FORMAT_R8G8B8A8_UNORM ||
                               d.format == VK_FORMAT_R8G8B8A8_SRGB || d.format == VK_FORMAT_R8G8B8A8_SNORM;
        const bool listed_8 = !s->depth && (s->img.format == VK_FORMAT_B8G8R8A8_UNORM || s->img.format == VK_FORMAT_R8G8B8A8_UNORM);
        const VkFormat srgb_pair = s->img.format == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
        const VkFormat snorm_pair = s->img.format == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SNORM : VK_FORMAT_R8G8B8A8_SNORM;
        const bool listed_snorm = listed_8 && d.format == snorm_pair;
        const bool listed_ok = !listed_8 || d.format == s->img.format || d.format == srgb_pair || listed_snorm;
        if (!s->depth && (d.compressed || (promoted ? !rgba8_tex : (!listed_ok || texel_bytes(s->img.format) == 0 || texel_bytes(s->img.format) != texel_bytes(d.format))))) {
            skipped = "memory: surface texel size differs";
            continue;
        }
        bool bound = s == m_fb.depth;
        for (surface* f : m_fb.color) bound |= f == s;
        const VkImageAspectFlags aspect = s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        image* source = &s->img;
        if (bound) {
            image& snap = s->snapshot;
            s->aux_used = m_flips;
            path = "dummy: snapshot creation failed";
            if (snap.width != s->img.width || snap.height != s->img.height || snap.format != s->img.format) {
                discard(snap);
                if (!create_image(snap, s->img.format, s->img.width, s->img.height,
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                  s->img.aspect))
                    return false;
                s->snapshot_version = ~0ull;
            }
            const u64 content = s->depth ? s->depth_version : s->version;
            if (s->snapshot_version != content) {
                end_rendering();
                const trace_span span(*this, c, "snapshot %ux%u", s->img.width, s->img.height);
                barrier(c, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                barrier(c, snap, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkImageCopy region{};
                region.srcSubresource = { aspect, 0, 0, 1 };
                region.dstSubresource = { aspect, 0, 0, 1 };
                region.extent = { s->img.width, s->img.height, 1 };
                vkCmdCopyImage(c, s->img.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &region);
                s->snapshot_version = content;
            }
            source = &snap;
        }
        if (!s->depth && (s->scale.x > m_fb.scale.x || s->scale.y > m_fb.scale.y)) {
            VkSamplerCreateInfo si;
            VkSamplerCustomBorderColorCreateInfoEXT border;
            rsx::texture_sampler(b.regs, vertex, d, 1.f, false, si, border);
            if (si.minFilter == VK_FILTER_LINEAR || si.unnormalizedCoordinates) {
                path = "dummy: rescale creation failed";
                source = native_image(*s, *source);
                if (!source) return false;
            } else {
                state.bias[0] = 0.25f / (float)(s->scale.x.den * source->width);
                state.bias[1] = 0.25f / (float)(s->scale.y.den * source->height);
            }
        }
        if (!readable(*source, read_stage)) end_rendering();
        barrier(c, *source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                read_stage, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        const VkFormat view_format = (s->depth || promoted || listed_snorm) ? s->img.format : d.format;
        const VkImageView view = view_for(*source, VK_IMAGE_VIEW_TYPE_2D, view_format, aspect, d.swizzle);
        path = "dummy: surface view failed";
        if (!view) return false;
        if (promoted) {
            if (d.format == VK_FORMAT_B8G8R8A8_SRGB || d.format == VK_FORMAT_R8G8B8A8_SRGB)
                state.control |= 0x7u << RSX_SPV_TEXC_GAMMA_SHIFT;
            else if (d.format == VK_FORMAT_B8G8R8A8_SNORM || d.format == VK_FORMAT_R8G8B8A8_SNORM)
                state.control |= 0xFu << RSX_SPV_TEXC_SEXT_SHIFT;
        } else if (listed_snorm) {
            state.control |= 0xFu << RSX_SPV_TEXC_SEXT_SHIFT;
        }
        if (s->depth && d.ops.depth_compare) {
            const float sc = std::max(s->scale.iso().value(), 1.0f);
            const float pcf_rad = sc > 1.0f ? std::min(1.0f, (sc - 1.0f) * 0.5f) : 0.0f;
            std::memcpy(&state.remap, &pcf_rad, sizeof pcf_rad);
        }
        path = source == &s->native ? "surface rescaled" : bound ? "surface snapshot" : "surface";
        out = { unit_sampler(view_format), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        if (!bound)
            cached = { true, 0, 0, b.regs, ea, 0, m_binding_gen, nullptr, s, source, s->depth ? s->depth_version : s->version, m_fb.scale, out, state };
        return true;
    }
    path = "dummy: texture creation failed";

    const uint64_t key = texture_key(d, ea);
    const std::unique_ptr<texture_entry>* found = m_textures.find(key);
    texture_entry* e = found ? found->get() : nullptr;
    if (e) e->used = m_flips;
    bool upload = false;
    if (!e) {
        auto made = std::make_unique<texture_entry>();
        e = made.get();
        e->used = m_flips;
        VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = d.dimension == 3 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ii.flags = d.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ii.format = d.format;
        ii.extent = { std::max(d.width, 1u), std::max(d.height, 1u), d.dimension == 3 ? std::max(d.depth_slices, 1u) : 1u };
        ii.mipLevels = std::max(d.levels, 1u);
        ii.arrayLayers = std::max(d.layers, 1u);
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!image_supported(ii)) return false;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(m_d->vma, &ii, &ai, &e->img.handle, &e->img.mem, nullptr) != VK_SUCCESS) return false;
        e->img.format = d.format;
        e->img.aspect = d.aspect;
        e->img.width = ii.extent.width;
        e->img.height = ii.extent.height;
        m_textures[key] = std::move(made);
        watch(ea, d.guest_size);
        upload = true;
    } else if (e->img.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        upload = true;
    } else if (e->patch_tag != 0 && patch && e->variant != get_variant()) {
        upload = true;
    } else if (e->checked != m_epoch) {
        e->checked = m_epoch;
        upload = memory_changed_watched(ea, d.guest_size, e->stamp, e->checked_stamp);
    }

    if (upload) {
        stats.uploads++;
        const uint64_t bytes = rsx::texture_staging_size(d);
        const vk_slice slice = ring_alloc(bytes, 16);
        if (!slice.ptr) return false;
        c = cmd();
        m_copies.clear();
        e->stamp = m_stamp;
        e->checked_stamp = m_stamp;
        e->checked = m_epoch;
        rsx::texture_convert(d, vm_base + ea, slice.ptr, m_copies);
        e->patch_tag = 0;
        if (patch) {
            e->variant = get_variant();
            e->patch_tag = (u8)patch->apply(e->variant, d.gcm_format, d.width, d.height, vm_base + ea, d.guest_size, slice.ptr);
        }
        end_rendering();
        const trace_span span(*this, c, "texture upload %ux%u fmt %d %llu bytes", e->img.width, e->img.height, (int)d.format,
                              (unsigned long long)bytes);
        barrier(c, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        m_copy_regions.resize(m_copies.size());
        for (size_t i = 0; i < m_copies.size(); i++) {
            const rsx::texture_copy& cp = m_copies[i];
            VkBufferImageCopy& rg = m_copy_regions[i];
            rg = {};
            rg.bufferOffset = slice.offset + cp.offset;
            rg.bufferRowLength = cp.row_texels;
            rg.bufferImageHeight = cp.rows;
            rg.imageSubresource = { d.aspect, cp.level, cp.layer, 1 };
            rg.imageExtent = { cp.width, cp.height, std::max(cp.depth, 1u) };
        }
        if (!m_copy_regions.empty())
            vkCmdCopyBufferToImage(c, slice.buffer, e->img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (u32)m_copy_regions.size(),
                                   m_copy_regions.data());
    }
    if (!readable(e->img, read_stage)) {
        end_rendering();
        barrier(c, e->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                read_stage, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    const VkImageView view = view_for(e->img, type, d.format, d.aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : d.aspect, d.swizzle);
    if (!view) return false;
    path = skipped ? skipped : "memory";
    out = { unit_sampler(d.format), view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    if (patch_tag) *patch_tag = e->patch_tag;
    if (!skipped) cached = { true, e->patch_tag, e->variant, b.regs, ea, m_epoch, m_binding_gen, e, nullptr, nullptr, 0, {}, out, state };
    return true;
}

}

extern "C" void rsx_vk_set_texture_patch(const rsx_vk_texture_patch* patch)
{
    vk::g_patch.store(patch, std::memory_order_release);
}
