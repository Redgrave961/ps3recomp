#pragma once

#include "vk_device.h"

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vk {

class shader_store {
public:
    ~shader_store();
    bool open(const std::string& path, const vk_device& d, uint64_t features);
    bool begin(const std::string& path, const vk_device& d, uint64_t features);
    void add(uint64_t hash, const VkPipelineBinaryKeyKHR& key, const void* data, size_t size);
    bool commit(uint64_t content);
    void close();
    uint64_t content() const { return m_content; }
    VkPipelineBinaryKHR binary(uint64_t hash) const;

    struct header {
        char magic[8];
        uint32_t version;
        uint32_t vendor;
        uint64_t features;
        uint32_t device;
        uint32_t driver_version;
        uint32_t driver_id;
        uint32_t global_key_size;
        uint8_t global_key[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR];
        uint64_t content;
        uint64_t count;
        uint64_t index_offset;
    };
    struct entry {
        uint64_t hash;
        uint64_t offset;
        uint32_t size;
        uint32_t raw_size;
        uint32_t key_size;
        uint8_t key[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR];
    };

private:
    header expected(const vk_device& d, uint64_t features) const;

    const vk_device* m_d = nullptr;
    std::string m_path;
    FILE* m_file = nullptr;
    std::mutex m_lock;
    std::unordered_map<uint64_t, entry> m_index;
    std::vector<entry> m_written;
    uint64_t m_end = 0;
    uint64_t m_content = 0;
    header m_header{};
    bool m_compress = true;
};

}
