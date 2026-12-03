#pragma once

#include "../rsx_spirv.h"
#include "vk_device.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vk {

struct shader_sample {
    bool fragment;
    rsx_spv_fp_key key;
    std::vector<uint32_t> words;
};

bool read_prepared(const std::string& path, const vk_device& d, uint64_t content, std::vector<shader_sample>& samples);
bool write_prepared(const std::string& path, const vk_device& d, uint64_t content, const std::vector<shader_sample>& samples);

}
