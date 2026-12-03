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

struct build_progress {
    uint32_t done, total;
    uint64_t cost_done, cost_total;
};

class shader_compiler {
public:
    bool open(const std::string& cache_dir, std::function<void()> first_miss);
    void fragment(const uint32_t* words, uint32_t count, uint32_t control, uint32_t cube_units, uint32_t targets, bool global);
    void vertex(const uint32_t* words, uint32_t count);
    bool finish();
    uint32_t checked() const { return m_checked; }
    uint32_t missing() const { return (uint32_t)m_missing.size(); }
    double seconds() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_opened).count(); }
    bool build(std::function<bool(const build_progress&)> progress);
    bool mark(const std::string& path, uint64_t content) const;
    void close();

private:
    struct job {
        std::shared_ptr<const std::vector<uint32_t>> program;
        rsx_spv_fp_key key;
        bool fragment;
        uint32_t cost;
    };

    bool start_device();
    void stop_device();
    void worker();
    void run(const job& j);
    void push(std::shared_ptr<const std::vector<uint32_t>> program, const rsx_spv_fp_key& key, bool fragment, uint64_t hash);
    std::vector<shader_sample> sample(size_t count) const;

    std::string m_cache_dir;
    std::function<void()> m_first_miss;
    std::function<bool(const build_progress&)> m_progress;
    std::unique_ptr<vk_device> m_d;
    library_setup m_setup;
    uint64_t m_memory_limit = 0;
    std::chrono::steady_clock::time_point m_opened;

    std::mutex m_lock;
    std::condition_variable m_wake;
    std::condition_variable m_idle;
    std::deque<job> m_jobs;
    std::vector<job> m_missing;
    std::vector<job> m_present;
    unsigned m_busy = 0;
    bool m_building = false;
    bool m_recycle = false;
    bool m_closing = false;
    bool m_failed = false;
    std::unordered_set<uint64_t> m_seen;
    std::unordered_set<uint64_t> m_codes;
    uint32_t m_checked = 0;
    build_progress m_built{};
    std::vector<std::thread> m_workers;
};

}
