#pragma once

#include "vk_device.h"
#include "vk_flat_map.h"
#include "../rsx_spirv.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace vk {

struct blend_attachment {
    uint32_t enable;
    uint32_t src_color;
    uint32_t dst_color;
    uint32_t color_op;
    uint32_t src_alpha;
    uint32_t dst_alpha;
    uint32_t alpha_op;
    uint32_t write_mask;
};

struct pipeline_key {
    uint64_t vs;
    uint64_t fs;
    uint32_t color_format[4];
    uint32_t depth_format;
    uint32_t topology_class;
    uint32_t polygon_mode;
    uint32_t logic_enable;
    uint32_t logic_op;
    uint32_t depth_clamp;
    uint32_t depth_clip;
    uint32_t pad;
    blend_attachment blend[4];
};

void add_placeholder_colors(pipeline_key& k);

struct shader {
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline library = VK_NULL_HANDLE;
};

class library_setup {
public:
    bool create_setup(vk_device& d);
    void destroy_setup();
    VkPipeline library(VkShaderModule module, VkShaderStageFlagBits stage, bool capture, VkPipelineBinaryKHR binary, bool cached_only) const;
    uint64_t features() const { return m_features; }
    bool lost() const { return m_lost.load(std::memory_order_relaxed); }
    bool fast_link() const { return m_libraries; }

protected:
    VkPipeline create_pipeline(VkGraphicsPipelineCreateInfo pi, bool cached_only = false) const;

    vk_device* m_d = nullptr;
    mutable std::atomic<bool> m_lost{ false };
    uint64_t m_features = 0;
    VkDescriptorSetLayout m_sets[2] = {};
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    std::vector<VkDynamicState> m_dynamic;
    bool m_libraries = false;
    bool m_dynamic_blend = false;
    bool m_dynamic_polygon = false;
    bool m_dynamic_clamp = false;
    bool m_dynamic_clip = false;
    bool m_dynamic_logic = false;
};

class pipelines : public library_setup {
public:
    bool create(vk_device& d, const std::string& cache_dir);
    VkPipelineLayout layout() const { return m_layout; }
    VkDescriptorSetLayout buffer_set_layout() const { return m_sets[RSX_SPV_SET_BUFFERS]; }
    VkPipeline get(const pipeline_key& key, const shader& vs, const shader& fs, bool sync = false);
    bool dynamic_blend() const { return m_dynamic_blend; }
    bool dynamic_polygon_mode() const { return m_dynamic_polygon; }
    bool dynamic_depth_clamp() const { return m_dynamic_clamp; }
    bool dynamic_depth_clip() const { return m_dynamic_clip; }
    bool dynamic_logic() const { return m_dynamic_logic; }
    pipeline_key normalize(const pipeline_key& key) const;

    bool shader_library(shader& s, VkShaderStageFlagBits stage, VkPipelineBinaryKHR binary, bool cached_only);
    void work(std::function<void()> task, bool urgent);

private:
    struct entry {
        std::atomic<VkPipeline> pipe{ VK_NULL_HANDLE };
        std::atomic<bool> done{ false };
        VkPipeline fast = VK_NULL_HANDLE;
    };

    void worker(bool urgent_only);
    void open_index();
    void remember(uint64_t key);
    VkPipeline monolithic(const pipeline_key& k, const shader& vs, const shader& fs, bool cached_only) const;
    VkPipeline link(const pipeline_key& k, const shader& vs, const shader& fs, bool optimized, bool cached_only = false);
    VkPipeline output_library(const pipeline_key& k);
    void build_output_libraries();
    VkPipeline input_library(uint32_t topology_class);
    void fill_output(const pipeline_key& k, VkPipelineColorBlendStateCreateInfo& cb, VkPipelineColorBlendAttachmentState* att,
                     VkPipelineRenderingCreateInfo& ri, VkFormat* formats) const;
    void fill_raster(const pipeline_key& k, VkPipelineRasterizationStateCreateInfo& rs, VkPipelineRasterizationDepthClipStateCreateInfoEXT& clip,
                     VkPipelineRasterizationProvokingVertexStateCreateInfoEXT& prov) const;

    struct l1_slot {
        pipeline_key key{};
        const entry* e = nullptr;
    };
    static constexpr size_t k_l1_size = 256;
    l1_slot m_l1[k_l1_size]{};
    pipeline_key m_last_raw_key{};
    const entry* m_last_entry = nullptr;

    std::mutex m_map_lock;
    flat_map<pipeline_key, std::unique_ptr<entry>> m_map;
    std::mutex m_lib_lock;
    flat_map<pipeline_key, VkPipeline> m_output;
    VkPipeline m_input[3] = {};

    std::mutex m_index_lock;
    std::string m_index_path;
    FILE* m_index = nullptr;
    std::unordered_set<uint64_t> m_known;

    std::mutex m_work_lock;
    std::condition_variable m_work_cv;
    std::condition_variable m_urgent_cv;
    std::deque<std::function<void()>> m_urgent;
    std::deque<std::function<void()>> m_background;
    unsigned m_background_running = 0;
    unsigned m_background_limit = 1;
    unsigned m_urgent_busy = 0;
};

}
