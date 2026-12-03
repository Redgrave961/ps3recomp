#include "vk_shader_store.h"
#include "vk_file.h"

#include <cstring>

namespace vk {

namespace {

constexpr char k_magic[8] = { 'V', 'K', 'P', 'R', 'E', 'P', 'A', 'R' };
constexpr uint32_t k_version = 5;
constexpr uint32_t k_max_words = 1u << 16;

struct record {
    char magic[8];
    uint32_t version;
    uint32_t vendor;
    uint32_t device;
    uint32_t driver_version;
    uint32_t driver_id;
    uint32_t samples;
    uint64_t content;
    uint8_t cache_uuid[VK_UUID_SIZE];
};
static_assert(sizeof(record) == 56);

struct sample_head {
    uint32_t fragment;
    uint32_t words;
    rsx_spv_fp_key key;
};

record expected(const vk_device& d, uint64_t content, uint32_t samples)
{
    record r{};
    std::memcpy(r.magic, k_magic, sizeof r.magic);
    r.version = k_version;
    r.vendor = d.props.vendorID;
    r.device = d.props.deviceID;
    r.driver_version = d.props.driverVersion;
    r.driver_id = (uint32_t)d.driver.driverID;
    r.samples = samples;
    r.content = content;
    std::memcpy(r.cache_uuid, d.props.pipelineCacheUUID, VK_UUID_SIZE);
    return r;
}

}

bool read_prepared(const std::string& path, const vk_device& d, uint64_t content, std::vector<shader_sample>& samples)
{
    FILE* f = open_utf8(path, "rb");
    if (!f) return false;
    record have{};
    bool ok = std::fread(&have, sizeof have, 1, f) == 1 && have.samples <= 1024u;
    const record want = expected(d, content, have.samples);
    ok = ok && !std::memcmp(&have, &want, sizeof want);
    for (uint32_t i = 0; ok && i < have.samples; i++) {
        sample_head h{};
        ok = std::fread(&h, sizeof h, 1, f) == 1 && h.words && h.words <= k_max_words;
        if (!ok) break;
        shader_sample& s = samples.emplace_back(shader_sample{ h.fragment != 0, h.key, std::vector<uint32_t>(h.words) });
        ok = std::fread(s.words.data(), sizeof(uint32_t), h.words, f) == h.words;
    }
    ok = ok && std::fgetc(f) == EOF;
    std::fclose(f);
    return ok;
}

bool write_prepared(const std::string& path, const vk_device& d, uint64_t content, const std::vector<shader_sample>& samples)
{
    FILE* f = open_utf8(path, "wb");
    if (!f) return false;
    const record r = expected(d, content, (uint32_t)samples.size());
    bool ok = std::fwrite(&r, sizeof r, 1, f) == 1;
    for (const shader_sample& s : samples) {
        const sample_head h{ s.fragment ? 1u : 0u, (uint32_t)s.words.size(), s.key };
        ok = ok && std::fwrite(&h, sizeof h, 1, f) == 1 && std::fwrite(s.words.data(), sizeof(uint32_t), s.words.size(), f) == s.words.size();
    }
    return std::fclose(f) == 0 && ok;
}

}
