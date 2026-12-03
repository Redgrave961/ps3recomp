#include "vk_shader_compiler.h"
#include "vk_shaders.h"
#include "vk_upscaler.h"

#include <algorithm>
#include <cstdio>
#include <random>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace vk {

namespace {

constexpr uint32_t k_fragment_cost = 1000, k_fragment_word_cost = 11, k_vertex_cost = 16000;
constexpr size_t k_samples = 32;

uint64_t private_bytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
    return pmc.PrivateUsage;
#else
    unsigned long size = 0, resident = 0, shared = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%lu %lu %lu", &size, &resident, &shared) != 3) resident = shared = 0;
        std::fclose(f);
    }
    return (uint64_t)(resident - std::min(resident, shared)) * (uint64_t)sysconf(_SC_PAGESIZE);
#endif
}

uint64_t physical_memory()
{
#ifdef _WIN32
    MEMORYSTATUSEX ms{ sizeof ms };
    GlobalMemoryStatusEx(&ms);
    return ms.ullTotalPhys;
#else
    return (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
#endif
}

}

bool shader_compiler::open(const std::string& cache_dir, std::function<void()> first_miss)
{
    m_cache_dir = cache_dir;
    m_first_miss = std::move(first_miss);
    m_opened = std::chrono::steady_clock::now();
    if (!start_device()) return false;
    const unsigned n = std::max(1u, std::thread::hardware_concurrency());
    for (unsigned i = 0; i < n; i++) m_workers.emplace_back([this] { worker(); });
    return true;
}

bool shader_compiler::start_device()
{
    m_d = std::make_unique<vk_device>();
    vk_device& d = *m_d;
    const char* const surface = VK_KHR_SURFACE_EXTENSION_NAME;
    bool ok = vk_instance_create(d, &surface, 1, ngx_vulkan_extensions(VK_NULL_HANDLE, VK_NULL_HANDLE, m_cache_dir)) &&
              vk_device_create(d, VK_NULL_HANDLE, [&](VkPhysicalDevice gpu) { return ngx_vulkan_extensions(d.instance, gpu, m_cache_dir); }, true);
    if (ok) {
        ok = m_setup.create_setup(d);
        if (ok && !m_setup.fast_link()) {
            m_setup.destroy_setup();
            ok = false;
        }
    }
    if (!ok) {
        vk_device_destroy(d);
        m_d.reset();
        return false;
    }
    rsx_spv_preserve_inf_nan(d.caps.inf_nan_preserve);
    m_memory_limit = private_bytes() + physical_memory() / 16u;
    return true;
}

void shader_compiler::stop_device()
{
    m_setup.destroy_setup();
    vk_device_destroy(*m_d);
    m_d.reset();
}

void shader_compiler::push(std::shared_ptr<const std::vector<uint32_t>> program, const rsx_spv_fp_key& key, bool fragment, uint64_t hash)
{
    const uint32_t cost = fragment ? k_fragment_cost + k_fragment_word_cost * (uint32_t)program->size() : k_vertex_cost;
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (m_failed || !m_seen.insert(hash).second) return;
        m_jobs.push_back({ std::move(program), key, fragment, cost });
    }
    m_wake.notify_one();
}

void shader_compiler::fragment(const uint32_t* words, uint32_t count, uint32_t control, uint32_t cube_units, uint32_t targets, bool global)
{
    rsx_spv_fp_info scan{};
    std::vector<uint32_t> normalized;
    if (!shader_cache::fragment_words(words, count, scan, normalized)) return;
    uint32_t dims = 0x55555555u;
    for (uint32_t m = cube_units; m; m &= m - 1u) {
        const uint32_t shift = (uint32_t)__builtin_ctz(m) * 2u;
        dims = (dims & ~(3u << shift)) | ((uint32_t)RSX_SPV_TEX_CUBE << shift);
    }
    const auto program = std::make_shared<const std::vector<uint32_t>>(std::move(normalized));
    const uint32_t shadows[2] = { scan.projective_mask, 0u };
    for (uint32_t alpha = 0; alpha <= (global ? 1u : 0u); alpha++)
        for (uint32_t outputs = 0; outputs < 2u; outputs++)
            if (targets >> outputs & 1u)
                for (uint32_t s = 0; s < (scan.projective_mask ? 2u : 1u); s++) {
                    const rsx_spv_fp_key mk = shader_cache::fragment_key(
                        scan, { control, dims, shadows[s], outputs | (alpha ? (uint32_t)RSX_SPV_FPOUT_ALPHA_TEST : 0u) });
                    push(program, mk, true, shader_cache::fragment_hash(*program, mk));
                }
}

void shader_compiler::vertex(const uint32_t* words, uint32_t count)
{
    auto program = std::make_shared<std::vector<uint32_t>>(RSX_SPV_VP_SLOTS * 4u, 0u);
    std::copy_n(words, std::min<size_t>(count, program->size()), program->begin());
    const rsx_spv_vp_key key{};
    const uint64_t h = shader_cache::hash(&key, sizeof key, shader_cache::program_hash(program->data(), 0u));
    push(std::move(program), {}, false, h);
}

void shader_compiler::run(const job& j)
{
    rsx_spv_blob blob{};
    const std::vector<uint32_t>& w = *j.program;
    const rsx_spv_vp_key vkey{};
    const int rc = j.fragment ? rsx_spv_fragment(w.data(), (u32)w.size(), &j.key, &blob, nullptr) : rsx_spv_vertex(w.data(), &vkey, &blob, nullptr);
    bool fresh = rc == 0 && m_building;
    if (rc == 0 && !m_building) {
        std::lock_guard<std::mutex> hold(m_lock);
        fresh = m_codes.insert(shader_cache::code_hash(blob)).second;
        m_checked += fresh ? 1u : 0u;
    }
    if (fresh) {
        VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = (size_t)blob.count * 4u;
        ci.pCode = blob.words;
        VkShaderModule module;
        const VolkDeviceTable& vk = m_d->vd;
        if (vk.vkCreateShaderModule(m_d->dev, &ci, nullptr, &module) == VK_SUCCESS) {
            const VkPipeline lib = m_setup.library(module, j.fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, !m_building);
            if (lib) vk.vkDestroyPipeline(m_d->dev, lib, nullptr);
            vk.vkDestroyShaderModule(m_d->dev, module, nullptr);
            if (!m_building) {
                bool first = false;
                {
                    std::lock_guard<std::mutex> hold(m_lock);
                    if (lib) m_present.push_back(j);
                    else {
                        first = m_missing.empty();
                        m_missing.push_back(j);
                    }
                }
                if (first) m_first_miss();
            }
        }
    }
    rsx_spv_blob_free(&blob);
}

void shader_compiler::worker()
{
    std::unique_lock<std::mutex> hold(m_lock);
    for (;;) {
        m_wake.wait(hold, [this] { return (!m_jobs.empty() && !m_recycle) || (m_closing && m_jobs.empty()); });
        if (m_jobs.empty()) return;
        const job j = std::move(m_jobs.front());
        m_jobs.pop_front();
        m_busy++;
        hold.unlock();
        run(j);
        const bool over = private_bytes() > m_memory_limit;
        hold.lock();
        m_busy--;
        if (m_setup.lost()) {
            m_failed = true;
            m_jobs.clear();
        }
        m_recycle |= over && !m_failed;
        if (m_recycle && !m_busy) {
            stop_device();
            if (!start_device()) {
                m_failed = true;
                m_jobs.clear();
            }
            m_recycle = false;
            m_wake.notify_all();
        }
        if (m_jobs.empty() && !m_busy) m_idle.notify_all();
        if (!m_building) continue;
        m_built.done++;
        m_built.cost_done += j.cost;
        const build_progress now = m_built;
        hold.unlock();
        const bool wanted = m_progress(now);
        hold.lock();
        if (!wanted) {
            m_failed = true;
            m_jobs.clear();
        }
    }
}

bool shader_compiler::finish()
{
    std::unique_lock<std::mutex> hold(m_lock);
    m_idle.wait(hold, [this] { return m_jobs.empty() && !m_busy; });
    return !m_failed;
}

bool shader_compiler::build(std::function<bool(const build_progress&)> progress)
{
    m_progress = std::move(progress);
    build_progress start{};
    {
        std::lock_guard<std::mutex> hold(m_lock);
        m_building = true;
        std::shuffle(m_missing.begin(), m_missing.end(), std::mt19937(0x56414A52u));
        start.total = (uint32_t)m_missing.size();
        for (const job& j : m_missing) start.cost_total += j.cost;
        m_built = start;
        m_jobs.assign(m_missing.begin(), m_missing.end());
    }
    if (!m_progress(start)) return false;
    m_wake.notify_all();
    return finish();
}

std::vector<shader_sample> shader_compiler::sample(size_t count) const
{
    std::vector<const job*> pool;
    for (const std::vector<job>* list : { &m_present, &m_missing })
        for (const job& j : *list) pool.push_back(&j);
    std::shuffle(pool.begin(), pool.end(), std::mt19937(0x43414E59u));
    pool.resize(std::min(pool.size(), count));
    std::vector<shader_sample> out;
    for (const job* j : pool) out.push_back({ j->fragment, j->key, *j->program });
    return out;
}

bool shader_compiler::mark(const std::string& path, uint64_t content) const
{
    return write_prepared(path, *m_d, content, sample(k_samples));
}

void shader_compiler::close()
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        m_closing = true;
        m_jobs.clear();
    }
    m_wake.notify_all();
    for (std::thread& t : m_workers) t.join();
    if (m_d) stop_device();
}

}
