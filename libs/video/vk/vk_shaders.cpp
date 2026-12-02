#include "vk_shaders.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace vk {

uint64_t shader_cache::hash(const void* data, size_t bytes, uint64_t seed)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed ^ (bytes * 0x9E3779B97F4A7C15ull);
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        w *= 0x87C37B91114253D5ull;
        w = (w << 31) | (w >> 33);
        h ^= w * 0x4CF5AD432745937Full;
        h = ((h << 27) | (h >> 37)) * 5u + 0x52DCE729u;
    }
    for (; i < bytes; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

uint64_t shader_cache::program_hash(const uint32_t* program, uint32_t start)
{
    uint8_t reach[RSX_SPV_VP_SLOTS];
    const int dynamic = rsx_spv_vertex_reach(program, start, reach);
    if (dynamic) return hash(program, RSX_SPV_VP_SLOTS * 16u, 0x5650u);
    uint64_t h = 0x5650u ^ start;
    for (uint32_t base = 0; base < RSX_SPV_VP_SLOTS; base += 8u) {
        uint64_t w;
        std::memcpy(&w, reach + base, 8u);
        if (!w) continue;
        for (uint32_t j = 0; j < 8u; j++) {
            if (reach[base + j]) {
                const uint32_t pc = base + j;
                h = hash(program + pc * 4u, 16u, h ^ pc);
            }
        }
    }
    return h;
}
uint64_t shader_cache::code_hash(const rsx_spv_blob& blob)
{
    return hash(blob.words, (size_t)blob.count * 4u, 0x53505256u);
}

bool shader_cache::load_prepared(uint64_t content)
{
    const bool ready = m_store.open(m_store_path, *m_d, m_pipes->features()) && m_store.content() == content;
    if (!ready) m_store.close();
    m_driver_cache = ready && !m_d->caps.pipeline_binary;
    return ready;
}

bool shader_cache::make_module(shader& s, const rsx_spv_blob& blob)
{
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = (size_t)blob.count * 4u;
    ci.pCode = blob.words;
    return vkCreateShaderModule(m_d->dev, &ci, nullptr, &s.module) == VK_SUCCESS;
}

bool shader_cache::link(shader& s, VkShaderStageFlagBits stage, uint64_t hash, bool prepared_only)
{
    if (!prepared_only) return m_pipes->shader_library(s, stage, VK_NULL_HANDLE, false);
    if (const VkPipelineBinaryKHR binary = m_store.binary(hash)) {
        const bool made = m_pipes->shader_library(s, stage, binary, false);
        vkDestroyPipelineBinaryKHR(m_d->dev, binary, nullptr);
        return made;
    }
    return m_driver_cache && m_pipes->shader_library(s, stage, VK_NULL_HANDLE, true);
}

template <typename T>
std::function<std::unique_ptr<T>(bool)> shader_cache::builder(uint64_t h, VkShaderStageFlagBits stage, std::function<bool(T&, rsx_spv_blob&)> translate)
{
    return [this, h, stage, translate = std::move(translate), made = std::shared_ptr<T>(), code = uint64_t{ 0 }, failed = false](bool prepared_only) mutable -> std::unique_ptr<T> {
        if (failed) return nullptr;
        if (!made) {
            auto program = std::make_shared<T>();
            program->hash = h;
            rsx_spv_blob blob{};
            const bool ok = translate(*program, blob) && make_module(program->code, blob);
            code = code_hash(blob);
            rsx_spv_blob_free(&blob);
            if (!ok) {
                failed = true;
                return nullptr;
            }
            made = std::move(program);
        }
        if (link(made->code, stage, code, prepared_only)) {
            auto done = std::make_unique<T>(std::move(*made));
            made.reset();
            return done;
        }
        if (!prepared_only) {
            vkDestroyShaderModule(m_d->dev, made->code.module, nullptr);
            made.reset();
            failed = true;
        }
        return nullptr;
    };
}

template <typename T>
const T* shader_cache::resolve(std::unordered_map<uint64_t, std::unique_ptr<T>>& map, uint64_t h, bool async, std::function<std::unique_ptr<T>(bool)> build)
{
    auto finish = [this, &map, h](std::unique_ptr<T> made) {
        std::lock_guard<std::mutex> hold(m_lock);
        const T* p = map.emplace(h, std::move(made)).first->second.get();
        m_building.erase(h);
        m_built.notify_all();
        return p;
    };
    {
        std::unique_lock<std::mutex> hold(m_lock);
        if (auto it = map.find(h); it != map.end()) return it->second.get();
        if (m_building.count(h)) {
            if (async) return nullptr;
            m_built.wait(hold, [&] { return !m_building.count(h); });
            if (auto it = map.find(h); it != map.end()) return it->second.get();
        }
        m_building.insert(h);
    }
    if (m_store.content()) {
        if (std::unique_ptr<T> made = build(true)) return finish(std::move(made));
        if (!m_driver_cache || !m_missed.exchange(true))
            std::fprintf(stderr, "[vk] shader %016llx was not prepared, compiling it\n", (unsigned long long)h);
    }
    if (async) {
        m_pipes->work([finish, build]() mutable { finish(build(false)); }, true);
        return nullptr;
    }
    return finish(build(false));
}

const vertex_program* shader_cache::vertex(const uint32_t* program_in, const rsx_spv_vp_key& key, uint64_t program_hash, bool async)
{
    const rsx_spv_vp_key mk = key;
    const uint64_t h = hash(&mk, sizeof mk, program_hash);
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (auto it = m_vertex.find(h); it != m_vertex.end()) return it->second.get();
    }
    std::vector<uint32_t> words(program_in, program_in + RSX_SPV_VP_SLOTS * 4u);
    return resolve<vertex_program>(m_vertex, h, async, builder<vertex_program>(h, VK_SHADER_STAGE_VERTEX_BIT, [mk, words = std::move(words)](vertex_program& vp, rsx_spv_blob& blob) {
        if (rsx_spv_vertex(words.data(), &mk, &blob, &vp.info) == 0) return true;
        std::fprintf(stderr, "[vk] vertex program at slot %u failed to translate\n", mk.start);
        return false;
    }));
}

bool shader_cache::fragment_words(const uint32_t* ucode, uint32_t max_words, rsx_spv_fp_info& scan, std::vector<uint32_t>& words)
{
    const uint32_t end = rsx_spv_fragment_scan(ucode, max_words, &scan) == 0 ? std::min(scan.ucode_words, max_words) : 0;
    if (!end) {
        static std::atomic<int> reported{ 0 };
        if (reported.fetch_add(1) < 8 && max_words >= 4)
            std::fprintf(stderr, "[vk] fragment program scan failed: %08X %08X %08X %08X\n", ucode[0], ucode[1], ucode[2], ucode[3]);
        return false;
    }
    words.assign(ucode, ucode + end);
    for (uint32_t i = 0; i < scan.constant_count; i++)
        for (uint32_t w = 0; w < 4 && scan.constant_word[i] + w < end; w++) words[scan.constant_word[i] + w] = 0;
    return true;
}

rsx_spv_fp_key shader_cache::fragment_key(const rsx_spv_fp_info& scan, const rsx_spv_fp_key& key)
{
    rsx_spv_fp_key mk = key;
    const u32 ctl = mk.control;
    mk.control = ((ctl & RSX_SPV_FPCTL_DEPTH_EXPORT) ? RSX_SPV_FPCTL_DEPTH_EXPORT : 0u) |
                 (ctl & RSX_SPV_FPCTL_32BIT_EXPORTS) |
                 ((scan.input_mask & 6u) ? (ctl & RSX_SPV_FPCTL_FLAT_SHADING) : 0u);
    uint32_t dim_mask = 0u;
    for (uint32_t u = 0; u < 16u; u++)
        if (scan.texture_mask & (1u << u)) dim_mask |= 3u << (u * 2u);
    mk.texture_dims &= dim_mask;
    mk.texture_shadow &= scan.texture_mask;
    const uint32_t alphakill_units = mk.output_mask / RSX_SPV_FPOUT_ALPHAKILL_UNIT0;
    mk.output_mask %= RSX_SPV_FPOUT_ALPHAKILL_UNIT0;
    if (alphakill_units && !(alphakill_units & scan.texture_mask)) mk.output_mask &= ~RSX_SPV_FPOUT_ALPHAKILL;
    return mk;
}

uint64_t shader_cache::fragment_hash(const std::vector<uint32_t>& words, const rsx_spv_fp_key& mk)
{
    return hash(words.data(), words.size() * 4u, hash(&mk, sizeof mk, 0x46504650u));
}

const fragment_program* shader_cache::fragment(const uint32_t* ucode, uint32_t max_words, const rsx_spv_fp_key& key, bool async)
{
    thread_local std::vector<uint32_t> scratch;
    rsx_spv_fp_info scan{};
    if (!fragment_words(ucode, max_words, scan, scratch)) return nullptr;
    const rsx_spv_fp_key mk = fragment_key(scan, key);
    const uint64_t h = fragment_hash(scratch, mk);
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (auto it = m_fragment.find(h); it != m_fragment.end()) return it->second.get();
    }
    return resolve<fragment_program>(m_fragment, h, async, builder<fragment_program>(h, VK_SHADER_STAGE_FRAGMENT_BIT, [mk, words = scratch](fragment_program& fp, rsx_spv_blob& blob) {
        if (rsx_spv_fragment(words.data(), (uint32_t)words.size(), &mk, &blob, &fp.info) == 0) return true;
        std::fprintf(stderr, "[vk] fragment program failed to translate\n");
        return false;
    }));
}

}
