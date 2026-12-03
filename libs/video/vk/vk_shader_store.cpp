#include "vk_shader_store.h"
#include "vk_file.h"

#include <cstring>

namespace vk {

namespace {

constexpr char k_magic[8] = { 'V', 'K', 'P', 'R', 'E', 'P', 'A', 'R' };
constexpr uint32_t k_version = 4;

struct record {
    char magic[8];
    uint32_t version;
    uint32_t vendor;
    uint32_t device;
    uint32_t driver_version;
    uint32_t driver_id;
    uint32_t reserved;
    uint64_t content;
    uint8_t cache_uuid[VK_UUID_SIZE];
};
static_assert(sizeof(record) == 56);

record expected(const vk_device& d, uint64_t content)
{
    record r{};
    std::memcpy(r.magic, k_magic, sizeof r.magic);
    r.version = k_version;
    r.vendor = d.props.vendorID;
    r.device = d.props.deviceID;
    r.driver_version = d.props.driverVersion;
    r.driver_id = (uint32_t)d.driver.driverID;
    r.content = content;
    std::memcpy(r.cache_uuid, d.props.pipelineCacheUUID, VK_UUID_SIZE);
    return r;
}

}

bool prepared_matches(const std::string& path, const vk_device& d, uint64_t content)
{
    FILE* f = open_utf8(path, "rb");
    if (!f) return false;
    record have{};
    const bool read = std::fread(&have, sizeof have, 1, f) == 1 && std::fgetc(f) == EOF;
    std::fclose(f);
    const record want = expected(d, content);
    return read && !std::memcmp(&have, &want, sizeof want);
}

bool write_prepared(const std::string& path, const vk_device& d, uint64_t content)
{
    FILE* f = open_utf8(path, "wb");
    if (!f) return false;
    const record r = expected(d, content);
    const bool written = std::fwrite(&r, sizeof r, 1, f) == 1;
    return std::fclose(f) == 0 && written;
}

}
