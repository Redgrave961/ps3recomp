#pragma once

#include "vk_pass.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace vk {

class prepare_screen {
public:
    enum class input { left, right, confirm, pointer_move, pointer_press };

    bool create(vk_device& d, std::function<void()> changed);
    bool ready() const { return m_ready; }
    void set_backdrop(const uint8_t* rgba, uint32_t width, uint32_t height);
    void show_prompt();
    int wait_choice();
    void show_building(uint32_t done, uint32_t total, uint64_t cost_done, uint64_t cost_total);
    void hide();
    bool active() const;
    bool prompting() const;
    bool needs_frame() const;
    void release_resources();
    void handle(input what, float x = 0.f, float y = 0.f);
    bool record(VkCommandBuffer cmd, VkImage target, VkImageView target_view, VkExtent2D extent, VkFormat format);

private:
    enum class mode { hidden, prompt, building };
    struct button_rect {
        float x0 = 0.f, y0 = 0.f, x1 = 0.f, y1 = 0.f;
    };
    struct retired_image {
        pass_image img;
        VkBuffer stage = VK_NULL_HANDLE;
        VmaAllocation stage_mem = nullptr;
        uint32_t age = 0;
    };

    void enter(mode m);
    float target_fraction() const;
    std::string remaining() const;
    void rasterize_band(uint32_t width, uint32_t height);
    void rasterize_strip(uint32_t width, uint32_t height);
    bool upload(VkCommandBuffer cmd, pass_image& img, VkBuffer& stage, VmaAllocation& stage_mem, const std::vector<uint8_t>& pixels, uint32_t w,
                uint32_t h);
    void release(pass_image& img, VkBuffer& stage, VmaAllocation& stage_mem);

    bool m_ready = false;
    vk_device* m_d = nullptr;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_set = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkPipeline m_pipes[std::size(k_present_formats)]{};
    std::function<void()> m_changed;

    mutable std::mutex m_lock;
    std::condition_variable m_chosen;
    mode m_mode = mode::hidden;
    int m_selected = 0;
    int m_choice = -1;
    uint32_t m_done = 0, m_total = 0;
    uint64_t m_cost_done = 0, m_cost_total = 0;
    std::chrono::steady_clock::time_point m_started{};
    std::chrono::steady_clock::time_point m_phase_started{};
    std::deque<std::pair<double, uint64_t>> m_rate_samples;
    float m_shown = 0.f;
    std::chrono::steady_clock::time_point m_strip_time{};
    uint64_t m_revision = 1;
    button_rect m_buttons[2];

    std::vector<uint8_t> m_backdrop_pixels;
    uint32_t m_backdrop_w = 0, m_backdrop_h = 0;
    bool m_backdrop_dirty = false;
    pass_image m_backdrop;
    VkBuffer m_backdrop_stage = VK_NULL_HANDLE;
    VmaAllocation m_backdrop_stage_mem = nullptr;

    std::vector<uint8_t> m_band_pixels;
    uint32_t m_band_w = 0, m_band_h = 0;
    uint64_t m_band_revision = 0;
    pass_image m_band;
    VkBuffer m_band_stage = VK_NULL_HANDLE;
    VmaAllocation m_band_stage_mem = nullptr;

    std::vector<uint8_t> m_strip_pixels;
    uint32_t m_strip_y = 0, m_strip_h = 0;
    pass_image m_strip;
    VkBuffer m_strip_stage = VK_NULL_HANDLE;
    VmaAllocation m_strip_stage_mem = nullptr;
    std::vector<retired_image> m_retired;
};

}
