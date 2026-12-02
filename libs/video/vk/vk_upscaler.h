#pragma once

#include "rsx_vk.h"
#include "vk_pass.h"

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace vk {

struct upscale_image {
    VkImage image;
    VkImageView view;
    VkFormat format;
    uint32_t width;
    uint32_t height;
};

std::vector<std::string> ngx_vulkan_extensions(VkInstance instance, VkPhysicalDevice gpu, const std::string& cache_dir);

class upscaler {
public:
    struct fsr_provider {
        int api = -1;
        char version[32] = "";
    };

    bool create(vk_device& d, const std::string& cache_dir, const uint64_t* submitted);
    void destroy();
    void collect(uint64_t reached);
    void release_unused(int mode);
    int caps() const { return m_caps.load(std::memory_order_acquire); }
    const char* version(rsx_vk_upscaler u) const { return u < RSX_VK_UPSCALER_COUNT ? m_fsr[u].version : ""; }
    void render_size(uint32_t display_w, uint32_t display_h, int mode, uint32_t& out_w, uint32_t& out_h) const;
    void jitter(int mode, uint32_t render_w, uint32_t display_w, uint32_t frame_index, float& out_jx, float& out_jy) const;
    bool ready(int mode, uint32_t display_w, uint32_t display_h);
    bool dispatch(VkCommandBuffer cmd, int mode, const upscale_image& color, const upscale_image& depth, VkImageView velocity,
                  const upscale_image& output, const rsx_vk_upscale_frame& frame);

private:
    struct prepared {
        int mode = RSX_VK_UPSCALE_OFF;
        uint32_t render_w = 0, render_h = 0, display_w = 0, display_h = 0;
        void* handle = nullptr;
        bool operator==(const prepared& o) const
        {
            return mode == o.mode && render_w == o.render_w && render_h == o.render_h && display_w == o.display_w && display_h == o.display_h;
        }
    };

    void retire(std::function<void()> release);
    void retire_async(std::function<void()> release);
    bool init_mv_pipeline();
    struct work_image : pass_image {
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t w = 0, h = 0;
    };
    bool ensure_image(work_image& img, VkFormat format, uint32_t width, uint32_t height);
    void destroy_image(work_image& img);
    void merge_alpha(VkCommandBuffer cmd, const upscale_image& color, const upscale_image& output, const rsx_vk_upscale_frame& frame);
    void transfer(VkCommandBuffer cmd, VkPipeline pipe, const upscale_image& src, const upscale_image& dst);
    bool init_ffx();
    void destroy_ffx_context();
    void* create_ffx_context(rsx_vk_upscaler u, uint32_t max_w, uint32_t max_h);
    bool warm_ffx(rsx_vk_upscaler u, void* ctx, const prepared& key);
    bool ensure_ffx_context(rsx_vk_upscaler u, uint32_t max_w, uint32_t max_h);
    bool ffx_live(rsx_vk_upscaler u, uint32_t display_w, uint32_t display_h) const;
    void destroy_prepared();
    bool init_ngx(const std::string& cache_dir);
    void release_upscaler(rsx_vk_upscaler u);
    void release_ffx(rsx_vk_upscaler u);
    void release_ngx();
    void destroy_ngx_feature();
    void* create_ngx_feature(VkCommandBuffer cmd, const prepared& key);
    bool ensure_ngx_feature(VkCommandBuffer cmd, const prepared& key);
    prepared key_for(int mode, uint32_t display_w, uint32_t display_h) const;
    void prepare(prepared key);
    void join_prep();
    bool submit_once(const std::function<bool(VkCommandBuffer)>& record);

    vk_device* m_d = nullptr;
    const uint64_t* m_submitted = nullptr;
    std::deque<std::pair<uint64_t, std::function<void()>>> m_retired;
    std::deque<std::pair<uint64_t, std::function<void()>>> m_retired_async;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_mv_set = VK_NULL_HANDLE;
    VkPipelineLayout m_mv_layout = VK_NULL_HANDLE;
    VkPipeline m_mv_pipe = VK_NULL_HANDLE;
    VkPipeline m_alpha_pipe = VK_NULL_HANDLE;
    VkPipeline m_decode_pipe = VK_NULL_HANDLE;
    VkPipeline m_encode_pipe = VK_NULL_HANDLE;
    work_image m_mv;
    work_image m_upscaled;
    work_image m_linear;

    std::array<fsr_provider, RSX_VK_UPSCALER_COUNT> m_fsr{};
    void* m_ffx_ctx = nullptr;
    rsx_vk_upscaler m_ffx_upscaler = RSX_VK_UPSCALER_NONE;
    uint32_t m_ffx_dw = 0, m_ffx_dh = 0;

    void* m_ngx_mod = nullptr;
    void* m_ngx_params = nullptr;
    void* m_ngx_aux = nullptr;
    mutable std::mutex m_ngx_aux_lock;
    mutable std::mutex m_dlss_sizes_lock;
    mutable std::vector<std::array<uint32_t, 5>> m_dlss_sizes;
    void* m_ngx_handle = nullptr;
    prepared m_ngx_key;
    std::atomic<int> m_caps{ 0 };

    std::thread m_prep_thread;
    std::atomic<bool> m_prep_busy{ false };
    prepared m_prep_key;
    prepared m_prep_done;
    bool m_prep_failed = false;
};

}
