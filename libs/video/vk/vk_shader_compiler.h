#pragma once

#include "vk_pipeline.h"
#include "vk_shader_store.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace vk {

class shader_compiler {
public:
    bool open(const std::string& cache_dir, std::function<void(uint32_t, uint32_t)> progress);
    void fragment(const uint32_t* words, uint32_t count, uint32_t control, uint32_t cube_units, uint32_t targets, bool global);
    void vertex(const uint32_t* words, uint32_t count);
    void scanned();
    void close(uint64_t content);

private:
    struct job {
        std::shared_ptr<const std::vector<uint32_t>> program;
        rsx_spv_fp_key key;
        bool fragment;
    };

    bool start_device();
    void stop_device();
    void worker();
    void compile(const job& j);
    void capture(VkPipeline library, uint64_t hash);
    void push(std::shared_ptr<const std::vector<uint32_t>> program, const rsx_spv_fp_key& key, bool fragment, uint64_t hash);

    std::string m_cache_dir;
    std::function<void(uint32_t, uint32_t)> m_progress;
    std::unique_ptr<vk_device> m_d;
    library_setup m_setup;
    shader_store m_store;
    bool m_binaries = false;
    uint64_t m_memory_limit = 0;
    std::chrono::steady_clock::time_point m_started;

    std::mutex m_lock;
    std::condition_variable m_wake;
    std::condition_variable m_idle;
    std::deque<job> m_jobs;
    unsigned m_busy = 0;
    bool m_recycle = false;
    bool m_closing = false;
    bool m_failed = false;
    bool m_scanned = false;
    std::unordered_set<uint64_t> m_seen;
    std::unordered_set<uint64_t> m_codes;
    uint32_t m_queued = 0;
    uint32_t m_done = 0;
    std::vector<std::thread> m_workers;
};

}
