#pragma once

#include "vk_device.h"

#include <cstdint>
#include <string>

namespace vk {

bool prepared_matches(const std::string& path, const vk_device& d, uint64_t features, uint64_t content);
bool write_prepared(const std::string& path, const vk_device& d, uint64_t features, uint64_t content);

}
