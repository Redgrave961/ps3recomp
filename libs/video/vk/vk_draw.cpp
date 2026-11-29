#include "vk_renderer.h"
#include "vk_geometry.h"
#include "vk_state.h"


#include <algorithm>
#include <cstring>
#include <immintrin.h>

namespace vk {

namespace {

constexpr u32 k_index_type_u32 = 0;
constexpr u32 k_vertex_slack = 256;
constexpr u32 k_gfx_pos_reg = 203;
constexpr u32 k_shade_flat = 0x1D00;

u32 host_size(u32 type, u32 size)
{
    switch (type) {
    case rsx::VT_F: return size * 4u;
    case rsx::VT_UB: return size == 3u ? 4u : size;
    case rsx::VT_CMP: case rsx::VT_UB256: return 4u;
    default: return size == 3u ? 8u : size * 2u;
    }
}

struct copied {
    u32 src;
    u32 end;
    u32 dst;
};

u32 texture_dims(const rsx::texture_desc& d, bool valid)
{
    if (!valid) return RSX_SPV_TEX_2D;
    if (d.cube) return RSX_SPV_TEX_CUBE;
    if (d.dimension == 3u) return RSX_SPV_TEX_3D;
    if (d.dimension == 1u) return RSX_SPV_TEX_1D;
    return RSX_SPV_TEX_2D;
}

bool program_matches(const u32* ucode, const u32* code, u32 count)
{
    u32 i = 0;
#ifdef __AVX2__
    for (; i + 8u <= count; i += 8u, code += 16) {
        const __m256i u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ucode + i));
        const __m256i m = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(code + 8));
        const __m256i x = _mm256_xor_si256(_mm256_and_si256(u, m), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(code)));
        if (!_mm256_testz_si256(x, x)) return false;
    }
    if (i == count) return true;
    const __m256i lanes = _mm256_cmpgt_epi32(_mm256_set1_epi32((int)(count - i)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    const __m256i u = _mm256_maskload_epi32(reinterpret_cast<const int*>(ucode + i), lanes);
    const __m256i m = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(code + 8));
    const __m256i x = _mm256_xor_si256(_mm256_and_si256(u, m), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(code)));
    return _mm256_testz_si256(x, x);
#else
    for (; i < count; i++) {
        const u32 base = (i & ~7u) * 2u + (i & 7u);
        if ((ucode[i] & code[base + 8u]) != code[base]) return false;
    }
    return true;
#endif
}

float half_bits(uint16_t h)
{
    const uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    uint32_t bits;
    if (e == 0) {
        if (m == 0) {
            bits = s;
        } else {
            uint32_t mm = m, ee = 113;
            while (!(mm & 0x400u)) { mm <<= 1; ee--; }
            bits = s | (ee << 23) | ((mm & 0x3FFu) << 13);
        }
    } else if (e == 31) {
        bits = s | 0x7F800000u | (m << 13);
    } else {
        bits = s | ((e + 112u) << 23) | (m << 13);
    }
    float v;
    std::memcpy(&v, &bits, 4);
    return v;
}

}

bool renderer::create_dummies()
{
    for (u32 i = 0; i < std::size(m_dummy); i++) {
        image& img = m_dummy[i];
        const bool depth = i >= k_dummy_shadow_2d;
        const bool cube = i == k_dummy_cube || i == k_dummy_shadow_cube;
        VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ii.imageType = i == k_dummy_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ii.format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = { 1, 1, 1 };
        ii.mipLevels = 1;
        ii.arrayLayers = cube ? 6u : 1u;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        VK_TRY(vmaCreateImage(m_d->vma, &ii, &ai, &img.handle, &img.mem, nullptr));
        img.format = ii.format;
        img.aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        img.width = img.height = 1;
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = img.handle;
        vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : i == k_dummy_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = { img.aspect, 0, 1, 0, ii.arrayLayers };
        VK_TRY(vkCreateImageView(m_d->dev, &vi, nullptr, &img.view));
        VkCommandBuffer c = cmd();
        barrier(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkImageSubresourceRange range{ img.aspect, 0, 1, 0, ii.arrayLayers };
        if (depth) {
            const VkClearDepthStencilValue far_plane{ 1.f, 0u };
            vkCmdClearDepthStencilImage(c, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_plane, 1, &range);
        } else {
            const VkClearColorValue opaque_black{ { 0.f, 0.f, 0.f, 1.f } };
            vkCmdClearColorImage(c, img.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &opaque_black, 1, &range);
        }
        barrier(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    VK_TRY(vkCreateSampler(m_d->dev, &si, nullptr, &m_dummy_sampler));
    si.compareEnable = VK_TRUE;
    si.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VK_TRY(vkCreateSampler(m_d->dev, &si, nullptr, &m_dummy_shadow_sampler));
    return true;
}

VkDescriptorImageInfo renderer::dummy_image(u32 unit) const
{
    const u32 dims = texture_dims(m_units[unit].desc, m_units[unit].valid);
    if (unit < rsx::TEXTURES && ((m_fp_tex_shadow >> unit) & 1u))
        return { m_dummy_shadow_sampler, m_dummy[dims == RSX_SPV_TEX_CUBE ? k_dummy_shadow_cube : k_dummy_shadow_2d].view,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    const u32 i = dims == RSX_SPV_TEX_CUBE ? k_dummy_cube : dims == RSX_SPV_TEX_3D ? k_dummy_3d : k_dummy_2d;
    return { m_dummy_sampler, m_dummy[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
}

vk_slice renderer::ring_alloc(VkDeviceSize size, VkDeviceSize align)
{
    const vk_slice s = m_ring.alloc(size, align);
    if (s.ptr || !m_ring.fits(size)) return s;
    flush();
    return m_ring.alloc(size, align);
}

bool renderer::create_buffer_set()
{
    VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } };
    VkDescriptorPoolCreateInfo pi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.maxSets = 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = sizes;
    VK_TRY(vkCreateDescriptorPool(m_d->dev, &pi, nullptr, &m_buffer_pool));
    const VkDescriptorSetLayout layout = m_pipelines.buffer_set_layout();
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = m_buffer_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    VK_TRY(vkAllocateDescriptorSets(m_d->dev, &ai, &m_buffer_set));
    const VkBuffer ring = m_ring.buffer();
    const VkDescriptorBufferInfo infos[5] = {
        { ring, 0, sizeof constants },
        { ring, 0, sizeof(rsx_spv_vertex_layout) },
        { ring, 0, m_ring.capacity() },
        { ring, 0, RSX_SPV_FP_MAX_CONSTANTS * 16u },
        { ring, 0, sizeof(rsx_spv_fragment_state) },
    };
    const u32 bindings[5] = { RSX_SPV_BIND_VP_CONSTANTS, RSX_SPV_BIND_VERTEX_LAYOUT, RSX_SPV_BIND_VERTEX_DATA, RSX_SPV_BIND_FP_CONSTANTS,
                              RSX_SPV_BIND_FP_STATE };
    VkWriteDescriptorSet w[5]{};
    for (u32 i = 0; i < 5; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = m_buffer_set;
        w[i].dstBinding = bindings[i];
        w[i].descriptorCount = 1;
        w[i].descriptorType = bindings[i] == RSX_SPV_BIND_VERTEX_DATA ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(m_d->dev, 5, w, 0, nullptr);
    return true;
}

bool renderer::upload_vertices(const rsx::draw_clause& clause, u32 first, u32 count, u32 vertex_base, VkDescriptorBufferInfo& layout_info)
{
    rsx_spv_vertex_layout layout{};
    const u32 input_mask = r(rsx::M_VERTEX_ATTRIB_INPUT_MASK) & (m_vp ? m_vp->info.input_mask : 0xFFFFu);
    const u32 base_offset = r(rsx::M_VERTEX_BASE_OFFSET);
    const u32 modulo_mask = r(rsx::M_FREQUENCY_DIVIDER_OPERATION);
    const bool immediate_arrays = clause.immediate && clause.kind != rsx::draw_kind::indexed;

    const uint8_t* inline_ptr = nullptr;
    u32 inline_bytes = 0;
    u32 total = 0;
    copied regions[rsx::ATTRIBS + 1];
    u32 nregions = 0;

    u32 inline_stride = 0;
    u32 inline_offset[rsx::ATTRIBS]{};
    if (clause.kind == rsx::draw_kind::inlined) {
        for (u32 k = 0; k < rsx::ATTRIBS; k++) {
            const u32 fmt = r(rsx::M_VERTEX_ARRAY_FORMAT + k * 4u);
            const u32 size = (fmt >> 4) & 0xFu;
            if (!size) continue;
            inline_offset[k] = inline_stride;
            inline_stride += host_size(fmt & 0xFu, size);
        }
        inline_ptr = reinterpret_cast<const uint8_t*>(clause.inline_words.data());
        inline_bytes = (u32)clause.inline_words.size() * 4u;
        total = (inline_bytes + 15u) & ~15u;
    }

    u32 inline_mask = 0;
    struct pending_attr {
        u32 k;
        u32 type;
        u32 size;
        u32 stride;
        u32 format_bits;
        u32 freq;
        int region;
        u32 inner;
    };
    pending_attr pend[rsx::ATTRIBS];
    u32 npend = 0;
    std::vector<uint8_t>& regbytes = m_regbytes;
    regbytes.clear();

    for (u32 bits = input_mask; bits; bits &= bits - 1u) {
        const u32 k = (u32)__builtin_ctz(bits);
        const u32 fmt = r(rsx::M_VERTEX_ARRAY_FORMAT + k * 4u);
        u32 type = fmt & 0xFu, size = (fmt >> 4) & 0xFu, stride = (fmt >> 8) & 0xFFu, freq = fmt >> 16;
        rsx_spv_vertex_attrib& a = layout.attrib[k];

        if (immediate_arrays) {
            const rsx::push_attribute& p = push[k];
            if (p.vertices > 1 && p.size) {
                const u32 words = p.type == rsx::VT_F ? p.size : (p.type == rsx::VT_UB || p.type == rsx::VT_UB256) ? 1u : (p.size + 1u) / 2u;
                const u32 need = push[0].vertices;
                const size_t at = regbytes.size();
                regbytes.resize(at + (p.data.size() + (size_t)(need > p.vertices ? need - p.vertices : 0) * words) * 4u);
                std::memcpy(regbytes.data() + at, p.data.data(), p.data.size() * 4u);
                for (u32 v = p.vertices, o = (u32)(at + p.data.size() * 4u); v < need; v++, o += words * 4u)
                    std::memcpy(regbytes.data() + o, attribute[k].data, words * 4u);
                pend[npend++] = { k, p.type, p.size, words * 4u, 0u, 0u, -2, (u32)at };
                continue;
            }
            size = 0;
        }

        if (clause.kind == rsx::draw_kind::inlined && size) {
            a.offset = inline_offset[k];
            a.stride = inline_stride;
            a.format = type | (size << RSX_SPV_VFMT_SIZE_SHIFT);
            a.frequency = 0;
            inline_mask |= 1u << k;
            continue;
        }

        if (!size) {
            const rsx::register_attribute& reg_attr = attribute[k];
            if (!reg_attr.size) continue;
            const size_t at = regbytes.size();
            regbytes.resize(at + 16u);
            std::memcpy(regbytes.data() + at, reg_attr.data, 16u);
            pend[npend++] = { k, reg_attr.type, reg_attr.size, 0u, 0u, 0u, -2, (u32)at };
            continue;
        }

        const u32 off = r(rsx::M_VERTEX_ARRAY_OFFSET + k * 4u);
        const u32 dma = (off >> 31) ? RSX_DMA_MAIN : RSX_DMA_LOCAL;
        const u32 elem = host_size(type, size);
        uint64_t e0 = first, n = count;
        u32 format_bits = 0, f = 0;
        if (!stride) {
            e0 = 0;
            n = 1;
        } else if (freq > 1u && (modulo_mask & (1u << k))) {
            e0 = 0;
            n = freq;
            format_bits = RSX_SPV_VFMT_MODULO;
            f = freq;
        } else if (freq > 1u) {
            e0 = first / freq;
            n = ((uint64_t)first + count - 1u) / freq - e0 + 1u;
            f = freq;
        }
        const uint64_t at = (uint64_t)((base_offset + (off & 0x7FFFFFFFu)) & 0x7FFFFFFFu) + e0 * stride;
        const uint64_t need = (n - 1u) * stride + elem;
        if (at + need + k_vertex_slack > 0xFFFFFFFFull) continue;
        u32 span = (u32)need + k_vertex_slack;
        u32 start = rsx_address(dma, (u32)at, span);
        if (!start) {
            span = (u32)need;
            start = rsx_address(dma, (u32)at, span);
        }
        if (!start) continue;
        int region = -1;
        for (u32 i = 0; i < nregions; i++)
            if (start >= regions[i].src && start + (u32)need <= regions[i].end) {
                region = (int)i;
                break;
            }
        if (region < 0) {
            regions[nregions] = { start, start + span, 0 };
            region = (int)nregions++;
        }
        pend[npend++] = { k, type, size, stride, format_bits, f, region, start - regions[region].src };
    }

    for (u32 i = 0; i < nregions; i++) {
        const u32 bytes = regions[i].end - regions[i].src;
        const uint64_t vkey = (uint64_t)regions[i].src << 32 | bytes;
        const u32 l1_i = ((((u32)(vkey >> 36) ^ (u32)vkey) * 0x9E3779B1u) >> 26) & 63u;
        vcache_l1& slot = m_vcache_l1[l1_i];
        cached* ep = (slot.val && slot.key == vkey) ? slot.val : nullptr;
        if (!ep) {
            ep = &m_vertex_cache[vkey];
            const size_t cap = m_vertex_cache.capacity();
            if (cap != m_vcache_cap) {
                std::memset(m_vcache_l1, 0, sizeof m_vcache_l1);
                m_vcache_cap = cap;
            }
            m_vcache_l1[l1_i] = { vkey, ep };
        }
        cached& e = *ep;
        u32 offset = 0, fresh = 0;
        uint8_t* out = nullptr;
        if (!cache_place(e, regions[i].src, bytes, bytes, offset, out)) return false;
        if (out) {
            std::memcpy(out, vm_base + regions[i].src, bytes);
            fresh = bytes;
            e.stamp = m_stamp;
            e.checked_stamp = m_stamp;
        }
        stats.copy_bytes += fresh;
        stats.reuse_bytes += bytes - fresh;
        regions[i].dst = offset;
    }
    const u32 reg_base = total;
    total += (u32)regbytes.size();

    u32 transient = 0;
    if (total) {
        const vk_slice slice = ring_alloc(total, 16);
        if (!slice.ptr) return false;
        transient = (u32)slice.offset;
        if (inline_ptr) std::memcpy(slice.ptr, inline_ptr, inline_bytes);
        if (!regbytes.empty()) std::memcpy(slice.ptr + reg_base, regbytes.data(), regbytes.size());
    }

    for (u32 bits = inline_mask; bits; bits &= bits - 1u)
        layout.attrib[(u32)__builtin_ctz(bits)].offset += transient;
    for (u32 i = 0; i < npend; i++) {
        const pending_attr& p = pend[i];
        rsx_spv_vertex_attrib& a = layout.attrib[p.k];
        a.offset = p.region == -2 ? transient + reg_base + p.inner : regions[p.region].dst + p.inner;
        a.stride = p.stride;
        a.format = p.type | (p.size << RSX_SPV_VFMT_SIZE_SHIFT) | p.format_bits;
        a.frequency = p.freq;
    }

    const float clip_w = (float)(r(rsx::M_SURFACE_CLIP_H) >> 16), clip_h = (float)(r(rsx::M_SURFACE_CLIP_V) >> 16);
    const float sx = f(rsx::M_VIEWPORT_SCALE) / (clip_w / 2.f);
    const float ox = (f(rsx::M_VIEWPORT_OFFSET) - clip_w / 2.f) / (clip_w / 2.f);
    const float sy = f(rsx::M_VIEWPORT_SCALE + 4u) / (clip_h / 2.f);
    const float oy = (f(rsx::M_VIEWPORT_OFFSET + 4u) - clip_h / 2.f) / (clip_h / 2.f);
    float z_bias = 0.f;
    if (m_fb.depth && !m_fb.depth->depth_float) {
        const u32 bias_reg = polygon_offset_register(clause.primitive, r(rsx::M_FRONT_POLYGON_MODE));
        if (bias_reg && r(bias_reg) != 0) {
            const float unorm_div = m_fb.depth->gcm_format == 1 ? 65535.f : 16777215.f;
            z_bias = f(rsx::M_POLY_OFFSET_BIAS) / unorm_div;
        }
    }
    const float m[4][4] = {
        { sx, 0.f, 0.f, ox },
        { 0.f, sy, 0.f, oy },
        { 0.f, 0.f, f(rsx::M_VIEWPORT_SCALE + 8u), f(rsx::M_VIEWPORT_OFFSET + 8u) + z_bias },
        { 0.f, 0.f, 0.f, 1.f },
    };
    std::memcpy(layout.scale_offset, m, sizeof m);
    layout.vertex_base = vertex_base;
    layout.instance_base = 0;
    const u32 ucp = r(rsx::M_USER_CLIP_PLANE_CONTROL);
    u32 planes = 0;
    if (__builtin_expect(ucp != 0u, 0)) {
        for (u32 i = 0; i < 6; i++) {
            const u32 op = (ucp >> (i * 4u)) & 0xFu;
            const u32 enc = op == 1u ? (u32)RSX_SPV_CLIP_LT : op == 2u ? (u32)RSX_SPV_CLIP_GE : (u32)RSX_SPV_CLIP_DISABLED;
            planes |= enc << (i * 2u);
        }
    }
    layout.clip_planes = planes;
    layout.transform_branch_bits = r(rsx::M_TRANSFORM_BRANCH_BITS);
    layout.point_size = f(rsx::M_POINT_SIZE);
    layout.point_scale = m_fb.scale.iso().value();

    return upload(m_layout_upload, &layout, sizeof layout, layout_info);
}

static inline u32 bytes_diff_pos(const uint8_t* a, const uint8_t* b, u32 n)
{
#ifdef __AVX2__
    u32 i = 0;
    for (; i + 32u <= n; i += 32u) {
        const __m256i d = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + i)),
                                           _mm256_loadu_si256((const __m256i*)(b + i)));
        if (!_mm256_testz_si256(d, d)) return i;
    }
    return (i == n || std::memcmp(a + i, b + i, n - i) == 0) ? n : i;
#else
    return std::memcmp(a, b, n) == 0 ? n : 0u;
#endif
}

bool renderer::upload(reused_upload& u, const void* data, u32 size, VkDescriptorBufferInfo& out)
{
    const uint64_t submission = *m_submitted + 1u;
    u32 diff = 0u;
    if (u.submission == submission && u.bytes.size() == size) {
        diff = bytes_diff_pos(u.bytes.data(), (const uint8_t*)data, size);
        if (diff == size) {
            out = u.info;
            return true;
        }
    } else {
        u.bytes.resize(size);
    }
    const vk_slice s = ring_alloc(size, m_ubo_align);
    if (!s.ptr) return false;
    std::memcpy(s.ptr, data, size);
    std::memcpy(u.bytes.data() + diff, (const uint8_t*)data + diff, size - diff);
    u.submission = *m_submitted + 1u;
    u.info = { s.buffer, s.offset, size };
    out = u.info;
    return true;
}

bool renderer::cache_place(cached& e, u32 ea, u32 size, u32 bytes, u32& offset, uint8_t*& out)
{
    bool changed = !e.seen;
    if (!changed && size) {
        if (__builtin_expect(e.watched, 1)) {
            changed = memory_changed_watched(ea, size, e.stamp, e.checked_stamp);
        } else {
            changed = memory_changed(ea, size, e.stamp);
            e.watched = true;
            if (!changed) e.checked_stamp = m_stamp;
        }
    }
    e.seen = true;
    e.used = m_flips;
    if (e.alloc && !changed) {
        e.submission = *m_submitted + 1u;
        offset = e.offset;
        out = nullptr;
        return true;
    }
    if (e.alloc) m_held_garbage.emplace_back(e.submission, std::exchange(e.alloc, VK_NULL_HANDLE));
    e.stamp = 0;
    e.checked_stamp = 0;
    VkDeviceSize at = 0;
    if (!changed && m_ring.hold(bytes, e.alloc, at)) {
        e.offset = (u32)at;
        e.submission = *m_submitted + 1u;
        offset = e.offset;
        out = m_ring.data() + at;
        return true;
    }
    const vk_slice s = ring_alloc(bytes, 16);
    offset = (u32)s.offset;
    out = s.ptr;
    return s.ptr != nullptr;
}

void renderer::evict(u64 age)
{
    const auto drop = [&](auto& cache) {
        cache.erase_if([&](const auto&, const cached& e) {
            if (m_flips - e.used < age) return false;
            if (e.alloc) m_held_garbage.emplace_back(e.submission, e.alloc);
            return true;
        });
    };
    drop(m_vertex_cache);
    drop(m_index_cache);
    std::memset(m_vcache_l1, 0, sizeof m_vcache_l1);
    std::memset(m_icache_l1, 0, sizeof m_icache_l1);
    m_reached = vk_reached(*m_d, m_timeline);
    release_held();
}

void renderer::release_held()
{
    auto keep = std::remove_if(m_held_garbage.begin(), m_held_garbage.end(), [&](const std::pair<uint64_t, VmaVirtualAllocation>& g) {
        if (g.first > m_reached) return false;
        m_ring.release(g.second);
        return true;
    });
    m_held_garbage.erase(keep, m_held_garbage.end());
}

bool renderer::draw_setup()
{
    if (const u64 progress = rsx_core_progress(); progress != m_progress) {
        m_progress = progress;
        m_epoch++;
        stats.epochs++;
        if (!m_page_stamp.empty()) {
            const u64 batch = rsx_core_batch();
            if (batch != m_scan_batch) prescan(batch);
        }
    }
    const u32 tex_dirty = dirty & (rsx::D_TEXTURES | rsx::D_VERTEX_TEXTURES);
    if ((tex_dirty & rsx::D_TEXTURES) || !m_fp_tex_valid) {
        u32 mask = m_fp_tex_valid ? (dirty_tex & 0xFFFFu) : 0xFFFFu;
        dirty_tex &= ~0xFFFFu;
        if (mask) {
            u32 fdims = m_fp_tex_valid ? m_fp_tex_dims : 0u;
            u32 fshadow = m_fp_tex_valid ? m_fp_tex_shadow : 0u;
            u32 fak_mask = m_fp_tex_valid ? m_fp_tex_alphakill_mask : 0u;
            while (mask) {
                const u32 u = (u32)__builtin_ctz(mask);
                mask &= mask - 1u;
                describe_units(u, u + 1u);
                const u32 shift = u * 2u;
                fdims = (fdims & ~(3u << shift)) | (texture_dims(m_units[u].desc, m_units[u].valid) << shift);
                if (m_units[u].valid && m_units[u].desc.ops.depth_compare) fshadow |= 1u << u;
                else fshadow &= ~(1u << u);
                if (m_units[u].valid && ((m_units[u].regs.control0 >> 2) & 1u)) fak_mask |= 1u << u;
                else fak_mask &= ~(1u << u);
            }
            m_fp_tex_dims = fdims;
            m_fp_tex_shadow = fshadow;
            m_fp_tex_alphakill = fak_mask ? RSX_SPV_FPOUT_ALPHAKILL : 0u;
            m_fp_tex_alphakill_mask = fak_mask;
            m_fp_tex_valid = true;
        }
    }
    if (tex_dirty & rsx::D_VERTEX_TEXTURES) {
        u32 mask = (dirty_tex >> rsx::TEXTURES) & 0xFu;
        dirty_tex &= ~(0xFu << rsx::TEXTURES);
        if (mask) {
            u32 vdims = m_vertex_dims;
            while (mask) {
                const u32 u = (u32)__builtin_ctz(mask);
                mask &= mask - 1u;
                describe_units(rsx::TEXTURES + u, rsx::TEXTURES + u + 1u);
                const u32 shift = u * 2u;
                vdims = (vdims & ~(3u << shift)) | (texture_dims(m_units[rsx::TEXTURES + u].desc, m_units[rsx::TEXTURES + u].valid) << shift);
            }
            if (vdims != m_vertex_dims) {
                m_vertex_dims = vdims;
                dirty |= rsx::D_VERTEX_PROGRAM;
            }
        }
    }
    dirty &= ~(rsx::D_TEXTURES | rsx::D_VERTEX_TEXTURES);
    if ((dirty & rsx::D_VERTEX_PROGRAM) || !m_vp) {
        rsx_spv_vp_key key{};
        key.start = r(rsx::M_TRANSFORM_PROGRAM_START);
        if (vp_code_dirty) {
            for (vp_hash_slot& s : m_vp_hashes) s.start = ~0u;
            vp_code_dirty = false;
        }
        vp_hash_slot& hs = m_vp_hashes[key.start & 63u];
        uint64_t program_hash;
        if (hs.start == key.start) {
            program_hash = hs.hash;
        } else {
            program_hash = shader_cache::program_hash(program, key.start);
            hs.start = key.start;
            hs.hash = program_hash;
        }
        key.output_mask = r(rsx::M_VERTEX_ATTRIB_OUTPUT_MASK);
        key.texture_dims = m_vertex_dims;

        const u32 vp_i = ((((u32)(program_hash ^ (program_hash >> 32)) ^ key.output_mask ^ (key.start * 31u)) * 0x9E3779B1u) >> 26) & 63u;
        vp_l1_slot& vl = m_vp_l1[vp_i];
        if (vl.vp && vl.program_hash == program_hash && !std::memcmp(&vl.key, &key, sizeof key)) {
            m_vp = vl.vp;
        } else {
            const bool sync_shader = m_fb.count > 0 && !m_fb.depth;
            m_vp = m_shaders.vertex(program, key, program_hash, !sync_shader);
            if (m_vp) {
                vl.program_hash = program_hash;
                vl.key = key;
                vl.vp = m_vp;
            }
        }
        dirty &= ~rsx::D_VERTEX_PROGRAM;
    }

    const u32 sp = r(rsx::M_SHADER_PROGRAM);
    const u32 location = (sp & 3u) - 1u;
    m_fp_ea = rsx_address(location ? RSX_DMA_MAIN : RSX_DMA_LOCAL, sp & ~3u, 16);
    if (!m_fp_ea) {
        static int n = 0;
        if (n++ < 5) std::fprintf(stderr, "[vk] fragment program address unresolved: 0x%08X\n", sp);
        return false;
    }
    const u32* ucode = reinterpret_cast<const u32*>(vm_base + m_fp_ea);
    fp_seen_key seen_key{};
    seen_key.ea = m_fp_ea;
    rsx_spv_fp_key& fk = seen_key.key;
    const u32 raw_ctl = r(rsx::M_SHADER_CONTROL);
    fk.control = ((raw_ctl & RSX_SPV_FPCTL_DEPTH_EXPORT) ? RSX_SPV_FPCTL_DEPTH_EXPORT : 0u) |
                 (raw_ctl & (RSX_SPV_FPCTL_32BIT_EXPORTS | RSX_SPV_FPCTL_FLAT_SHADING)) |
                 (r(rsx::M_SHADE_MODE) == k_shade_flat ? RSX_SPV_FPCTL_FLAT_SHADING : 0u);
    fk.texture_dims = m_fp_tex_dims;
    fk.texture_shadow = m_fp_tex_shadow;
    fk.output_mask = m_fp_tex_alphakill | m_fp_tex_alphakill_mask * RSX_SPV_FPOUT_ALPHAKILL_UNIT0;
    for (u32 k = 0; k < 4; k++)
        if (m_fb.color_format[k] != VK_FORMAT_UNDEFINED) fk.output_mask |= 1u << k;
    if (r(rsx::M_ALPHA_TEST_ENABLE)) fk.output_mask |= RSX_SPV_FPOUT_ALPHA_TEST;
    if (m_fp_last && seen_key == m_fp_last_key) {
        if (m_fp && m_fp_last_epoch == m_epoch) return m_vp != nullptr;
    }
    const u32 set_idx = ((((seen_key.ea >> 4) ^ (seen_key.key.control * 31u) ^ (seen_key.key.output_mask * 131u) ^ seen_key.key.texture_dims) * 0x9E3779B1u) >> 24) & 255u;
    fp_l1_set& l1s = m_fp_l1[set_idx];
    fp_l1_entry* l1e = nullptr;
    if (l1s.ways[0].val && l1s.ways[0].key == seen_key) {
        l1e = &l1s.ways[0];
    } else if (l1s.ways[1].val && l1s.ways[1].key == seen_key) {
        l1e = &l1s.ways[1];
    }
    if (l1e && l1e->verified_epoch == m_epoch) {
        m_fp = l1e->fp;
        m_fp_last = l1e->val;
        m_fp_last_key = seen_key;
        m_fp_last_epoch = m_epoch;
        return m_vp != nullptr;
    }
    fp_lookup* found = l1e ? l1e->val : nullptr;
    if (!found) {
        fp_lookup*& slot = m_fp_seen[seen_key];
        if (!slot) slot = &m_fp_pool.emplace_back();
        found = slot;
        l1e = &l1s.ways[l1s.next_way];
        l1s.next_way ^= 1u;
        l1e->key = seen_key;
        l1e->val = found;
        l1e->fp = nullptr;
        l1e->verified_epoch = 0;
    }
    m_fp_last = found;
    m_fp_last_key = seen_key;
    fp_lookup& seen = *found;
    auto finish_fp = [&](const fragment_program* fp) {
        m_fp = fp;
        m_fp_last_epoch = m_epoch;
        l1e->fp = fp;
        l1e->verified_epoch = m_epoch;
        return m_vp != nullptr;
    };
    {
        fp_candidate& c = seen.slots[seen.last_slot];
        if (c.tmpl) {
            if (c.verified_epoch == m_epoch) return finish_fp(c.tmpl->fp);
            if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(m_fp_ea, c.tmpl->count * 4u);
            if (program_matches(ucode, c.tmpl->code.data(), c.tmpl->count)) {
                c.verified_epoch = m_epoch;
                return finish_fp(c.tmpl->fp);
            }
        }
    }
    for (u32 k = 1; k <= 8u; k++) {
        const u32 idx = (seen.next + 8u - k) & 7u;
        if (idx == seen.last_slot) continue;
        fp_candidate& c = seen.slots[idx];
        if (!c.tmpl) continue;
        if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(m_fp_ea, c.tmpl->count * 4u);
        if (program_matches(ucode, c.tmpl->code.data(), c.tmpl->count)) {
            c.verified_epoch = m_epoch;
            seen.last_slot = idx;
            return finish_fp(c.tmpl->fp);
        }
    }
    if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(m_fp_ea, 16u);
    const u32 p0 = ucode[0], p1 = ucode[1], p2 = ucode[2], p3 = ucode[3];
    const u32 sig_idx = ((p0 ^ (p1 * 31u) ^ (p2 * 131u) ^ (p3 * 1313u) ^ fk.control ^ fk.output_mask ^ fk.texture_dims) * 0x9E3779B1u) >> 24;
    fp_sig_slot& sig = m_fp_sig[sig_idx];
    if (sig.tmpl && sig.prefix[0] == p0 && sig.prefix[1] == p1 && sig.prefix[2] == p2 && sig.prefix[3] == p3 &&
        std::memcmp(&sig.key, &fk, sizeof fk) == 0) {
        if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(m_fp_ea, sig.tmpl->count * 4u);
        if (program_matches(ucode, sig.tmpl->code.data(), sig.tmpl->count)) {
            const u32 slot_idx = seen.next;
            seen.slots[slot_idx] = { sig.tmpl, m_epoch };
            seen.next = (slot_idx + 1u) & 7u;
            seen.last_slot = slot_idx;
            return finish_fp(sig.tmpl->fp);
        }
    }
    if (__builtin_expect(!m_occlusion.idle(), 0)) await_writes(m_fp_ea, RSX_SPV_FP_MAX_INSTRUCTIONS * 16u);
    const bool sync_shader = m_fb.count > 0 && !m_fb.depth;
    m_fp = m_shaders.fragment(ucode, RSX_SPV_FP_MAX_INSTRUCTIONS * 4u, fk, !sync_shader);
    if (!m_fp) return false;
    const fp_template*& tmpl_ref = m_fp_tmpl_by_fp[m_fp];
    if (!tmpl_ref) {
        fp_template& t = m_fp_templates.emplace_back();
        t.fp = m_fp;
        t.count = m_fp->info.ucode_words;
        t.prefix[0] = p0; t.prefix[1] = p1; t.prefix[2] = p2; t.prefix[3] = p3;
        t.key = fk;
        t.code.assign(((t.count + 7u) & ~size_t(7)) * 2u, 0u);
        for (u32 i = 0; i < t.count; i++) {
            t.code[(i & ~7u) * 2u + (i & 7u)] = ucode[i];
            t.code[(i & ~7u) * 2u + 8u + (i & 7u)] = ~0u;
        }
        for (u32 i = 0; i < m_fp->info.constant_count; i++)
            for (u32 w = m_fp->info.constant_word[i]; w < m_fp->info.constant_word[i] + 4u && w < t.count; w++) {
                t.code[(w & ~7u) * 2u + (w & 7u)] = 0u;
                t.code[(w & ~7u) * 2u + 8u + (w & 7u)] = 0u;
            }
        tmpl_ref = &t;
    }
    sig.prefix[0] = p0; sig.prefix[1] = p1; sig.prefix[2] = p2; sig.prefix[3] = p3;
    sig.key = fk;
    sig.tmpl = tmpl_ref;
    const u32 slot_idx = seen.next;
    seen.slots[slot_idx] = { tmpl_ref, m_epoch };
    seen.next = (slot_idx + 1u) & 7u;
    seen.last_slot = slot_idx;
    return finish_fp(m_fp);
}

renderer::stage_result renderer::stage_draw(const rsx::draw_clause& clause, const rsx_spv_texture_state* textures, const qte_patch& qte,
                                            staged_draw& staged)
{
    const u32 prim = clause.primitive;
    bool emulated = false;
    primitive_topology(prim, emulated);

    std::vector<draw_sub>& subs = m_subs;
    subs.clear();
    staged.index_type = VK_INDEX_TYPE_UINT32;
    staged.restart = false;
    u32 e0 = 0, ecount = 0, vb = 0;

    if (clause.kind == rsx::draw_kind::indexed) {
        const u32 dma = r(rsx::M_INDEX_ARRAY_DMA);
        const bool wide = clause.immediate || ((dma >> 4) & 0xFu) == k_index_type_u32;
        const index_format format = index_format_for(prim, wide, r(rsx::M_RESTART_INDEX_ENABLE) != 0, r(rsx::M_RESTART_INDEX));
        const u32 isize = format.in_size(), osize = format.out_size();
        uint64_t first_elem = ~0ull, end_elem = 0;
        for (const rsx::draw_range& rg : clause.ranges) {
            first_elem = std::min<uint64_t>(first_elem, rg.first);
            end_elem = std::max<uint64_t>(end_elem, (uint64_t)rg.first + rg.count);
        }
        if (end_elem <= first_elem) return stage_result::empty;
        const uint8_t* base = nullptr;
        u32 source = 0;
        if (clause.immediate) {
            const size_t n = clause.elements.size();
            m_index_scratch.resize(n * 4u);
            size_t i = 0;
#ifdef __AVX2__
            const __m256i shuf = _mm256_setr_epi8(
                3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
                3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
            for (; i + 8u <= n; i += 8u) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(clause.elements.data() + i));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(m_index_scratch.data() + i * 4u), _mm256_shuffle_epi8(v, shuf));
            }
#endif
            for (; i < n; i++) {
                const u32 v = __builtin_bswap32(clause.elements[i]);
                std::memcpy(m_index_scratch.data() + i * 4u, &v, 4u);
            }
            base = m_index_scratch.data() + first_elem * 4u;
        } else {
            const uint64_t at = (uint64_t)(r(rsx::M_INDEX_ARRAY_ADDRESS) & ~(isize - 1u)) + first_elem * isize;
            const uint64_t bytes = (end_elem - first_elem) * isize;
            if (at + bytes > 0xFFFFFFFFull) return stage_result::empty;
            source = rsx_address((dma & 0xFu) ? RSX_DMA_MAIN : RSX_DMA_LOCAL, (u32)at, (u32)bytes);
            if (!source) return stage_result::empty;
            base = vm_base + source;
        }
        staged.index_type = osize == 4u ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        staged.restart = format.sentinel;
        uint64_t total = 0;
        for (const rsx::draw_range& rg : clause.ranges) total += index_capacity(prim, rg.count) + 1u;
        cached* e = nullptr;
        u32 offset = 0;
        uint8_t* out = nullptr;
        if (source && clause.ranges.size() == 1) {
            const rsx::draw_range& rg = clause.ranges[0];
            const index_key ik{ source, rg.first, rg.count, prim, format.restart_index, (u32)format.wide | (u32)format.restart << 1 };
            const u32 l1_i = ((((ik.source >> 4) ^ (ik.first * 31u) ^ (ik.count * 131u) ^ ik.prim ^ ik.flags) * 0x9E3779B1u) >> 27) & 31u;
            icache_l1& slot = m_icache_l1[l1_i];
            if (slot.val && !std::memcmp(&slot.key, &ik, sizeof ik)) {
                e = slot.val;
            } else {
                e = &m_index_cache[ik];
                const size_t cap = m_index_cache.capacity();
                if (cap != m_icache_cap) {
                    std::memset(m_icache_l1, 0, sizeof m_icache_l1);
                    m_icache_cap = cap;
                }
                m_icache_l1[l1_i] = { ik, e };
            }
            if (!cache_place(*e, source, rg.count * isize, (u32)(total * osize), offset, out)) return stage_result::failed;
        } else {
            const vk_slice s = ring_alloc(total * osize, 16);
            if (!s.ptr) return stage_result::failed;
            offset = (u32)s.offset;
            out = s.ptr;
        }
        u32 lo = out ? 0xFFFFFFFFu : e->min, hi = out ? 0 : e->max;
        if (!out) {
            subs.push_back({ offset / osize, e->count, 0, true });
        } else {
            const u32 first = offset / osize;
            u32 at = 0;
            for (const rsx::draw_range& rg : clause.ranges) {
                const index_result res = convert_indices(prim, format, base + (size_t)(rg.first - first_elem) * isize, rg.count,
                                                         out + (size_t)at * osize);
                if (!res.count || res.min > res.max) continue;
                lo = std::min(lo, res.min);
                hi = std::max(hi, res.max);
                subs.push_back({ first + at, res.count, 0, true });
                at += res.count;
            }
            if (e) {
                e->stamp = m_stamp;
                e->checked_stamp = m_stamp;
                e->count = at;
                e->min = lo;
                e->max = hi;
            }
        }
        if (subs.empty() || lo > hi) return stage_result::empty;
        const u32 base_index = r(rsx::M_VERTEX_BASE_INDEX);
        e0 = lo + base_index;
        ecount = hi - lo + 1u;
        vb = e0;
        for (draw_sub& s : subs) s.vertex_offset = (int32_t)base_index;
    } else {
        u32 first = 0, last = 0;
        if (clause.kind == rsx::draw_kind::inlined) {
            u32 stride = 0;
            for (u32 k = 0; k < rsx::ATTRIBS; k++) {
                const u32 fmt = r(rsx::M_VERTEX_ARRAY_FORMAT + k * 4u);
                if ((fmt >> 4) & 0xFu) stride += host_size(fmt & 0xFu, (fmt >> 4) & 0xFu);
            }
            if (!stride) return stage_result::empty;
            last = (u32)clause.inline_words.size() * 4u / stride;
            subs.push_back({ 0u, last, 0, false });
        } else {
            first = 0xFFFFFFFFu;
            for (const rsx::draw_range& rg : clause.ranges) {
                first = std::min(first, rg.first);
                last = std::max(last, rg.first + rg.count);
                subs.push_back({ rg.first, rg.count, 0, false });
            }
        }
        if (subs.empty() || last <= first) return stage_result::empty;
        e0 = first;
        ecount = last - first;
        vb = first;
        if (emulated) {
            for (draw_sub& s : subs) {
                const u32 n = expanded_index_count(prim, s.count);
                const index_key ik{ 0u, 0u, s.count, prim, 0u, 0u };
                const u32 l1_i = ((((ik.count * 131u) ^ ik.prim) * 0x9E3779B1u) >> 27) & 31u;
                icache_l1& slot = m_icache_l1[l1_i];
                cached* ep = (slot.val && !std::memcmp(&slot.key, &ik, sizeof ik)) ? slot.val : nullptr;
                if (!ep) {
                    ep = &m_index_cache[ik];
                    const size_t cap = m_index_cache.capacity();
                    if (cap != m_icache_cap) {
                        std::memset(m_icache_l1, 0, sizeof m_icache_l1);
                        m_icache_cap = cap;
                    }
                    m_icache_l1[l1_i] = { ik, ep };
                }
                cached& e = *ep;
                u32 offset = 0;
                uint8_t* out = nullptr;
                if (!cache_place(e, 0, 0, (n + 1u) * 4u, offset, out)) return stage_result::failed;
                if (out) generate_indices(prim, s.count, reinterpret_cast<u32*>(out));
                s.vertex_offset = (int32_t)s.first;
                s.first = offset / 4u;
                s.count = n;
                s.indexed = true;
            }
        }
    }

    VkDescriptorBufferInfo vlayout{};
    if (!upload_vertices(clause, e0, ecount, vb, vlayout)) return stage_result::failed;

    const uint64_t cur_sub = *m_submitted + 1u;
    if (dirty & rsx::D_VERTEX_CONSTANTS) {
        for (u32 w = 0; w < std::size(m_constants_valid); w++) {
            m_constants_valid[w] &= ~const_dirty[w];
            const_dirty[w] = 0;
        }
        dirty &= ~rsx::D_VERTEX_CONSTANTS;
    }
    const rsx_spv_vp_info& vi = m_vp->info;
    bool need_consts = m_constants_sub != cur_sub;
    if (!need_consts) {
        if (vi.constants_relative) {
            for (u32 w = 0; w < std::size(m_constants_valid); w++)
                if (m_constants_valid[w] != ~0u) { need_consts = true; break; }
        } else {
            for (u32 w = 0; w < std::size(vi.constants_used); w++)
                if ((vi.constants_used[w] & ~m_constants_valid[w]) != 0u) { need_consts = true; break; }
        }
    }
    if (need_consts) {
        const u32 cbytes = vi.constants_relative ? (u32)sizeof constants : std::max<u32>(16u, (vi.max_const + 1u) * 16u);
        const vk_slice cs = ring_alloc(cbytes, m_ubo_align);
        if (!cs.ptr) return stage_result::failed;
        if (vi.constants_relative) {
            std::memcpy(cs.ptr, constants, sizeof constants);
            std::memset(m_constants_valid, 0xFF, sizeof m_constants_valid);
        } else {
            std::memset(m_constants_valid, 0, sizeof m_constants_valid);
            for (u32 w = 0; w < std::size(vi.constants_used); w++) {
                m_constants_valid[w] = vi.constants_used[w];
                for (u32 bits = vi.constants_used[w]; bits;) {
                    const u32 first = (u32)__builtin_ctz(bits);
                    const u32 ones = ~(bits >> first);
                    const u32 n = ones ? (u32)__builtin_ctz(ones) : 32u;
                    std::memcpy(cs.ptr + (size_t)(w * 32u + first) * 16u, constants + (size_t)(w * 32u + first) * 4u, (size_t)n * 16u);
                    bits &= n == 32u ? 0u : ~(((1u << n) - 1u) << first);
                }
            }
        }
        m_constants_offset = (u32)cs.offset;
        m_constants_sub = cur_sub;
    }

    const rsx_spv_fp_info& fi = m_fp->info;
    VkDescriptorBufferInfo fp_consts{};
    if (fi.constant_count) {
        fp_const_slot& fcs = m_fp_const_cache[(m_fp_ea >> 4) & 63u];
        if (fcs.fp == m_fp && fcs.ea == m_fp_ea && fcs.epoch == m_epoch && fcs.sub == cur_sub) {
            fp_consts = fcs.info;
        } else {
            m_fp_constants.resize((size_t)fi.constant_count * 4u);
            const u32* ucode = reinterpret_cast<const u32*>(vm_base + m_fp_ea);
#ifdef __SSSE3__
            const __m128i swap16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
            for (u32 i = 0; i < fi.constant_count; i++) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ucode + fi.constant_word[i]));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(m_fp_constants.data() + i * 4u), _mm_shuffle_epi8(v, swap16));
            }
#else
            for (u32 i = 0; i < fi.constant_count; i++)
                for (u32 w = 0; w < 4u; w++) {
                    const u32 v = ucode[fi.constant_word[i] + w];
                    m_fp_constants[i * 4u + w] = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
                }
#endif
            if (!upload(m_fp_constant_upload, m_fp_constants.data(), fi.constant_count * 16u, fp_consts)) return stage_result::failed;
            fcs = { m_fp, m_fp_ea, m_epoch, cur_sub, fp_consts };
        }
    } else {
        fp_consts.offset = m_bound.valid ? m_bound.offsets[2] : 0u;
    }

    rsx_spv_fragment_state fs;
    if (m_fp_state_upload.submission == cur_sub && m_fp_state_upload.bytes.size() == sizeof fs)
        std::memcpy(&fs, m_fp_state_upload.bytes.data(), sizeof fs);
    else
        fs = {};
    u32 fs_flags = 0;
    const bool alpha_test = r(rsx::M_ALPHA_TEST_ENABLE) != 0;
    if (alpha_test) fs_flags |= RSX_SPV_FPF_ALPHA_TEST;
    if (r(rsx::M_TWO_SIDE_LIGHT)) fs_flags |= RSX_SPV_FPF_TWO_SIDED;
    const u32 window = r(rsx::M_SHADER_WINDOW);
    if (((window >> 16) & 0xFu) == 1u) fs_flags |= RSX_SPV_FPF_PIXEL_CENTER_INTEGER;
    fs.flags = fs_flags;
    if (alpha_test) {
        fs.alpha_func = r(rsx::M_ALPHA_FUNC);
        const u32 aref = r(rsx::M_ALPHA_REF);
        const VkFormat target = m_fb.color_format[0];
        if (target == VK_FORMAT_R16G16B16A16_SFLOAT) fs.alpha_ref = half_bits((uint16_t)(aref & 0xFFFFu));
        else if (target == VK_FORMAT_R32G32B32A32_SFLOAT || target == VK_FORMAT_R32_SFLOAT) std::memcpy(&fs.alpha_ref, &aref, 4);
        else fs.alpha_ref = (float)(aref & 0xFFu) / 255.f;
    }
    if (fi.input_mask & 8u) {
        fs.fog_mode = r(rsx::M_FOG_MODE);
        fs.fog_param[0] = f(rsx::M_FOG_PARAMS);
        fs.fog_param[1] = f(rsx::M_FOG_PARAMS + 4u);
    }
    const bool bottom = ((window >> 12) & 0xFu) != 0;
    fs.wpos_scale = (bottom ? -(float)m_fb.scale.y.den : (float)m_fb.scale.y.den) / (float)m_fb.scale.y.num;
    fs.wpos_scale_x = (float)m_fb.scale.x.den / (float)m_fb.scale.x.num;
    fs.wpos_bias = bottom ? (float)(window & 0xFFFu) : 0.f;
    for (u32 bits = fi.texture_mask & 0xFFFFu; bits; bits &= bits - 1u) {
        const u32 u = (u32)__builtin_ctz(bits);
        fs.texture[u] = textures[u];
    }
    if (__builtin_expect(qte.snapped || qte.rotated, 0)) {
        const vk_slice cs = ring_alloc(sizeof constants, m_ubo_align);
        if (!cs.ptr) return stage_result::failed;
        std::memcpy(cs.ptr, constants, sizeof constants);
        if (qte.rotated) {
            const float z = 0.f;
            std::memcpy(cs.ptr + 200u * 16u + 0u, &qte.sx, 4);
            std::memcpy(cs.ptr + 200u * 16u + 4u, &z, 4);
            std::memcpy(cs.ptr + 201u * 16u + 0u, &z, 4);
            std::memcpy(cs.ptr + 201u * 16u + 4u, &qte.sy, 4);
        }
        if (qte.snapped) {
            std::memcpy(cs.ptr + k_gfx_pos_reg * 16u, &qte.x, 4);
            std::memcpy(cs.ptr + k_gfx_pos_reg * 16u + 4u, &qte.y, 4);
        }
        m_constants_offset = (u32)cs.offset;
        m_constants_sub = 0;
    }
    if (!m_tcc_valid || (dirty & rsx::D_FRAGMENT_STATE)) {
        u32 tcc = 0;
        for (u32 i = 0; i < 10; i++)
            if (r(rsx::M_TEX_COORD_CONTROL + i * 4u) & 1u) tcc |= 1u << i;
        const u32 sprite = r(rsx::M_POINT_SPRITE_CONTROL);
        if (sprite & 1u) tcc |= ((sprite >> 8) & 0x3FFu) << 16;
        m_tcc = tcc;
        m_tcc_valid = true;
        dirty &= ~rsx::D_FRAGMENT_STATE;
    }
    fs.texcoord_control = m_tcc;
    VkDescriptorBufferInfo fp_state{};
    if (!upload(m_fp_state_upload, &fs, sizeof fs, fp_state)) return stage_result::failed;
    staged.offsets[0] = m_constants_offset;
    staged.offsets[1] = (u32)vlayout.offset;
    staged.offsets[2] = (u32)fp_consts.offset;
    staged.offsets[3] = (u32)fp_state.offset;
    return stage_result::ok;
}

renderer::qte_patch renderer::qte_rings(u8 unit0_tag)
{
    qte_patch qte{};
    if (m_qte_ring_epoch != m_epoch) {
        m_qte_rings_prev = std::move(m_qte_rings_cur);
        m_qte_rings_cur.clear();
        m_qte_ring_epoch = m_epoch;
    }
    if (!((m_vp->info.constants_used[k_gfx_pos_reg / 32u] >> (k_gfx_pos_reg % 32u)) & 1u)) return qte;
    float c203[4];
    std::memcpy(c203, constants + k_gfx_pos_reg * 4u, sizeof c203);
    const float cx = c203[0], cy = c203[1];
    if (unit0_tag == 2u) {
        m_qte_rings_cur.push_back({ cx, cy });
        return qte;
    }
    if (unit0_tag != 3u) return qte;
    auto find_ring = [&](const std::vector<qte_anchor>& list, float& rx, float& ry) -> bool {
        float best = 1e9f;
        bool found = false;
        for (const qte_anchor& a : list) {
            const float dx = std::fabs(cx - a.cx), dy = std::fabs(cy - a.cy);
            if (dx < 0.28f && dy < 0.38f && dx * dx + dy * dy < best) {
                best = dx * dx + dy * dy;
                rx = a.cx;
                ry = a.cy;
                found = true;
            }
        }
        return found;
    };
    qte.x = cx;
    qte.y = cy;
    qte.snapped = find_ring(m_qte_rings_cur, qte.x, qte.y) || find_ring(m_qte_rings_prev, qte.x, qte.y);
    float c200[4], c201[4];
    std::memcpy(c200, constants + 200u * 4u, sizeof c200);
    std::memcpy(c201, constants + 201u * 4u, sizeof c201);
    qte.rotated = std::fabs(c200[1]) > 1e-5f || std::fabs(c201[0]) > 1e-5f;
    if (qte.rotated) {
        const float det = c200[0] * c201[1] - c200[1] * c201[0];
        qte.sx = std::hypot(c200[0], c200[1]);
        qte.sy = (det < 0.f ? -1.f : 1.f) * std::hypot(c201[0], c201[1]);
    }
    return qte;
}

void renderer::draw_execute(const rsx::draw_clause& clause, u32 id)
{
    const u32 prim = clause.primitive;
    VkDescriptorImageInfo images[rsx::TEXTURES + rsx::VERTEX_TEXTURES];
    rsx_spv_texture_state textures[rsx::TEXTURES];
    u8 unit0_tag = 0;
    const u32 used_tex_mask = (m_fp->info.texture_mask & 0xFFFFu) | ((m_vp->info.texture_mask & 0xFu) << rsx::TEXTURES);
    const u32 check_tex_mask = m_bound.valid ? used_tex_mask : ((1u << (rsx::TEXTURES + rsx::VERTEX_TEXTURES)) - 1u);
    for (u32 bits = check_tex_mask; bits; bits &= bits - 1u) {
        const u32 u = (u32)__builtin_ctz(bits);
        const bool vertex_unit = u >= rsx::TEXTURES;
        const u32 unit = vertex_unit ? u - rsx::TEXTURES : u;
        rsx_spv_texture_state scratch{};
        rsx_spv_texture_state& st = vertex_unit ? scratch : textures[u];
        if ((used_tex_mask >> u) & 1u) {
            st = {};
            st.scale[0] = st.scale[1] = 1.f;
            if (resolve_texture(unit, vertex_unit, images[u], st, u == 0 ? &unit0_tag : nullptr)) continue;
        }
        images[u] = dummy_image(u);
    }
    const qte_patch qte = __builtin_expect(unit0_tag >= 2u, 0) ? qte_rings(unit0_tag) : qte_patch{};

    staged_draw staged;
    const uint64_t before = *m_submitted;
    stage_result result = stage_draw(clause, textures, qte, staged);
    if (result == stage_result::ok && *m_submitted != before) {
        const uint64_t flushed = *m_submitted;
        result = stage_draw(clause, textures, qte, staged);
        if (result == stage_result::ok && *m_submitted != flushed) result = stage_result::failed;
    }
    if (result == stage_result::empty) return;
    if (result == stage_result::failed) {
        m_occlusion.note_dropped();
        if (m_trace) std::fprintf(m_trace, "[trace] %u dropped: draw data does not fit the upload ring\n", id);
        return;
    }
    const std::vector<draw_sub>& subs = m_subs;

    constexpr u32 k_dyn_mask = rsx::D_SURFACE | rsx::D_VIEWPORT | rsx::D_RASTER | rsx::D_DEPTH_STENCIL | rsx::D_BLEND;
    constexpr u32 k_pipe_mask = rsx::D_SURFACE | rsx::D_RASTER | rsx::D_BLEND;
    const bool dyn_changed = !m_dynamic.valid || m_dyn_dirty || (dirty & k_dyn_mask) || m_last_dyn_prim != prim || m_last_dyn_restart != staged.restart;
    draw_target t{};
    if (dyn_changed) {
        t.width = m_fb.width;
        t.height = m_fb.height;
        t.aa_u = m_fb.aa_u;
        t.aa_v = m_fb.aa_v;
        t.scale = m_fb.scale;
        t.depth = m_fb.depth != nullptr;
        t.stencil = m_fb.depth && (m_fb.depth->img.aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
        t.depth_float = m_fb.depth && m_fb.depth->depth_float;
        t.shadow_map = m_fb.depth && m_fb.depth->depth_only && m_fb.depth->width == m_fb.depth->height && m_fb.depth->width >= 512u;
        for (u32 k = 0; k < 4; k++) t.color_format[k] = m_fb.color_format[k];
        if (!m_dynamic.valid || ((m_dyn_dirty | dirty) & k_pipe_mask) || topology_class(m_last_dyn_prim) != topology_class(prim)) {
            m_last_pipe_key = {};
            fill_pipeline_state(*this, *m_d, t, prim, m_last_pipe_key);
        }
    }

    pipeline_key key = m_last_pipe_key;
    key.vs = m_vp->hash;
    key.fs = m_fp->hash;
    key.depth_format = m_fb.depth_format;
    const bool sync_pipe = !m_pipelines.fast_link() && m_fb.count > 0 && !m_fb.depth;
    const VkPipeline pipe = m_pipelines.get(key, m_vp->code, m_fp->code, sync_pipe);
    if (!pipe) {
        m_occlusion.note_dropped();
        if (m_trace) std::fprintf(m_trace, "[trace] %u skipped: pipeline compiling or failed\n", id);
        return;
    }

    begin_rendering();
    VkCommandBuffer c = cmd();
    if (m_occlusion.enabled() && !m_occlusion.active()) m_occlusion.begin(c, m_fb.scale);
    if (pipe != m_bound.pipeline) {
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        m_bound.pipeline = pipe;
    }
    if (dyn_changed) {
        set_dynamic_state(c, *this, *m_d, m_pipelines, t, prim, staged.restart, key, m_dynamic);
        m_dyn_dirty = 0;
        dirty &= ~k_dyn_mask;
        m_last_dyn_prim = prim;
        m_last_dyn_restart = staged.restart;
    }

    const bool all = !m_bound.valid;
    if (all || std::memcmp(m_bound.offsets, staged.offsets, sizeof staged.offsets)) {
        std::memcpy(m_bound.offsets, staged.offsets, sizeof staged.offsets);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelines.layout(), RSX_SPV_SET_BUFFERS, 1, &m_buffer_set, 4, staged.offsets);
    }
    VkWriteDescriptorSet w[rsx::TEXTURES + rsx::VERTEX_TEXTURES];
    u32 nw = 0;
    const u32 bind_tex_mask = all ? ((1u << (rsx::TEXTURES + rsx::VERTEX_TEXTURES)) - 1u) : check_tex_mask;
    for (u32 bits = bind_tex_mask; bits; bits &= bits - 1u) {
        const u32 u = (u32)__builtin_ctz(bits);
        const VkDescriptorImageInfo img = ((check_tex_mask >> u) & 1u) ? images[u] : dummy_image(u);
        VkDescriptorImageInfo& last = m_bound.images[u];
        if (!all && last.sampler == img.sampler && last.imageView == img.imageView && last.imageLayout == img.imageLayout) continue;
        last = img;
        VkWriteDescriptorSet& x = w[nw++];
        x = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        x.dstBinding = u >= rsx::TEXTURES ? RSX_SPV_BIND_VERTEX_TEXTURE0 + (u - rsx::TEXTURES) : RSX_SPV_BIND_TEXTURE0 + u;
        x.descriptorCount = 1;
        x.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        x.pImageInfo = &last;
    }
    m_bound.valid = true;
    if (all) m_bound.index_type = VK_INDEX_TYPE_MAX_ENUM;
    if (nw) vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelines.layout(), RSX_SPV_SET_TEXTURES, nw, w);

    if (subs.front().indexed && m_bound.index_type != staged.index_type) {
        vkCmdBindIndexBuffer(c, m_ring.buffer(), 0, staged.index_type);
        m_bound.index_type = staged.index_type;
    }
    for (const draw_sub& s : subs) {
        if (s.indexed) vkCmdDrawIndexed(c, s.count, 1, s.first, s.vertex_offset, 0);
        else vkCmdDraw(c, s.count, 1, s.first, 0);
    }
    trace_mark(c, id);

    for (u32 k = 0; k < m_fb.count; k++)
        if (m_fb.color[k] && m_fb.color_write[k]) {
            m_fb.color[k]->gpu_dirty = true;
            m_fb.color[k]->version = ++m_content_clock;
        }
    if (m_fb.depth && m_fb.depth_write) {
        m_fb.depth->gpu_dirty = true;
        m_fb.depth->depth_version = ++m_content_clock;
    }
    stats.draws++;
    if (m_trace) {
        u32 n = 0;
        for (const draw_sub& s : subs) n += s.count;
        trace_draw(id, prim, n, subs.front().indexed);
    }
}

}
