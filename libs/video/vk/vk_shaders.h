#pragma once

#include "../rsx_spirv.h"
#include "vk_pipeline.h"
#include "vk_shader_store.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vk {

struct vertex_program {
    uint64_t hash = 0;
    shader code;
    rsx_spv_vp_info info{};
};

struct fragment_program {
    uint64_t hash = 0;
    shader code;
    rsx_spv_fp_info info{};
};

class shader_cache {
public:
    void init(vk_device& d, pipelines& p, const std::string& cache_dir)
    {
        m_d = &d;
        m_pipes = &p;
        m_store_path = cache_dir + "/vk_shaders.bin";
        rsx_spv_preserve_inf_nan(d.caps.inf_nan_preserve);
    }
    bool load_prepared(uint64_t content);
    const vertex_program* vertex(const uint32_t* program, const rsx_spv_vp_key& key, uint64_t program_hash, bool async);
    const fragment_program* fragment(const uint32_t* ucode, uint32_t max_words, const rsx_spv_fp_key& key, bool async);
    static uint64_t hash(const void* data, size_t bytes, uint64_t seed);
    static uint64_t program_hash(const uint32_t* program, uint32_t start);
    static uint64_t code_hash(const rsx_spv_blob& blob);
    static bool fragment_words(const uint32_t* ucode, uint32_t max_words, rsx_spv_fp_info& scan, std::vector<uint32_t>& words);
    static rsx_spv_fp_key fragment_key(const rsx_spv_fp_info& scan, const rsx_spv_fp_key& key);
    static uint64_t fragment_hash(const std::vector<uint32_t>& words, const rsx_spv_fp_key& mk);

private:
    template <typename T>
    const T* resolve(std::unordered_map<uint64_t, std::unique_ptr<T>>& map, uint64_t h, bool async, std::function<std::unique_ptr<T>(bool)> build);
    template <typename T>
    std::function<std::unique_ptr<T>(bool)> builder(uint64_t h, VkShaderStageFlagBits stage, std::function<bool(T&, rsx_spv_blob&)> translate);
    bool make_module(shader& s, const rsx_spv_blob& blob);
    bool link(shader& s, VkShaderStageFlagBits stage, uint64_t hash, bool prepared_only);

    vk_device* m_d = nullptr;
    pipelines* m_pipes = nullptr;
    shader_store m_store;
    std::string m_store_path;
    bool m_driver_cache = false;
    std::atomic<bool> m_missed{ false };
    std::mutex m_lock;
    std::condition_variable m_built;
    std::unordered_set<uint64_t> m_building;
    std::unordered_map<uint64_t, std::unique_ptr<vertex_program>> m_vertex;
    std::unordered_map<uint64_t, std::unique_ptr<fragment_program>> m_fragment;
};

}
