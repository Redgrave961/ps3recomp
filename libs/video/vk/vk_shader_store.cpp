#include "vk_shader_store.h"
#include "vk_file.h"

#include <zlib.h>

#include <cstddef>
#include <cstring>

namespace vk {

namespace {

constexpr char k_magic[8] = { 'V', 'K', 'S', 'H', 'B', 'I', 'N', 'S' };
constexpr uint32_t k_version = 2;

}

shader_store::~shader_store()
{
    close();
}

shader_store::header shader_store::expected(const vk_device& d, uint64_t features) const
{
    header h{};
    std::memcpy(h.magic, k_magic, sizeof h.magic);
    h.version = k_version;
    h.vendor = d.props.vendorID;
    h.features = features;
    h.device = d.props.deviceID;
    h.driver_version = d.props.driverVersion;
    h.driver_id = (uint32_t)d.driver.driverID;
    VkPipelineBinaryKeyKHR key{ VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR };
    if (!d.caps.pipeline_binary) {
        h.global_key_size = VK_UUID_SIZE;
        std::memcpy(h.global_key, d.props.pipelineCacheUUID, VK_UUID_SIZE);
    } else if (d.vd.vkGetPipelineKeyKHR(d.dev, nullptr, &key) == VK_SUCCESS) {
        h.global_key_size = key.keySize;
        std::memcpy(h.global_key, key.key, key.keySize);
    }
    return h;
}

bool shader_store::open(const std::string& path, const vk_device& d, uint64_t features)
{
    close();
    m_d = &d;
    m_file = open_utf8(path, "rb");
    if (!m_file) return false;
    header have{};
    const header want = expected(d, features);
    std::vector<entry> index;
    const uint64_t size = file_size(m_file);
    bool ok = std::fread(&have, sizeof have, 1, m_file) == 1 && !std::memcmp(&have, &want, offsetof(header, content)) && have.global_key_size &&
              have.index_offset <= size && have.count == (size - have.index_offset) / sizeof(entry);
    if (ok) {
        index.resize(have.count);
        ok = seek_file(m_file, have.index_offset) && std::fread(index.data(), sizeof(entry), index.size(), m_file) == index.size();
    }
    if (!ok) {
        close();
        return false;
    }
    m_index.reserve(index.size());
    for (const entry& e : index) m_index.emplace(e.hash, e);
    m_content = have.content;
    return true;
}

bool shader_store::begin(const std::string& path, const vk_device& d, uint64_t features)
{
    close();
    m_d = &d;
    m_path = path;
    m_header = expected(d, features);
    VkPhysicalDevicePipelineBinaryPropertiesKHR binaries{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 props{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &binaries };
    if (d.caps.pipeline_binary) d.vi.vkGetPhysicalDeviceProperties2(d.gpu, &props);
    m_compress = !binaries.pipelineBinaryCompressedData;
    m_file = open_utf8(path + ".tmp", "wb");
    if (!m_file || !m_header.global_key_size || std::fwrite(&m_header, sizeof m_header, 1, m_file) != 1) {
        close();
        return false;
    }
    m_end = sizeof m_header;
    return true;
}

void shader_store::add(uint64_t hash, const VkPipelineBinaryKeyKHR& key, const void* data, size_t size)
{
    thread_local std::vector<uint8_t> packed;
    uLongf packed_size = (uLongf)size;
    const void* bytes = data;
    if (m_compress) {
        packed_size = compressBound((uLong)size);
        packed.resize(packed_size);
        if (compress2(packed.data(), &packed_size, static_cast<const Bytef*>(data), (uLong)size, Z_DEFAULT_COMPRESSION) != Z_OK) return;
        if (packed_size < size) bytes = packed.data();
        else packed_size = (uLongf)size;
    }
    std::lock_guard<std::mutex> hold(m_lock);
    if (!m_file) return;
    if (std::fwrite(bytes, 1, packed_size, m_file) != packed_size) {
        std::fclose(m_file);
        m_file = nullptr;
        return;
    }
    entry e{ hash, m_end, (uint32_t)packed_size, (uint32_t)size, key.keySize, {} };
    std::memcpy(e.key, key.key, key.keySize);
    m_written.push_back(e);
    m_end += packed_size;
}

bool shader_store::commit(uint64_t content)
{
    std::lock_guard<std::mutex> hold(m_lock);
    if (!m_file) return false;
    m_header.content = content;
    m_header.count = m_written.size();
    m_header.index_offset = m_end;
    bool ok = std::fwrite(m_written.data(), sizeof(entry), m_written.size(), m_file) == m_written.size();
    ok = ok && seek_file(m_file, 0) && std::fwrite(&m_header, sizeof m_header, 1, m_file) == 1;
    ok = std::fclose(m_file) == 0 && ok;
    m_file = nullptr;
    m_written.clear();
    const std::string path = std::move(m_path);
    m_path.clear();
    if (ok && replace_file_utf8(path + ".tmp", path)) return true;
    remove_file_utf8(path + ".tmp");
    return false;
}

void shader_store::close()
{
    if (m_file) std::fclose(m_file);
    if (!m_path.empty()) remove_file_utf8(m_path + ".tmp");
    m_path.clear();
    m_file = nullptr;
    m_index.clear();
    m_written.clear();
    m_content = 0;
}

VkPipelineBinaryKHR shader_store::binary(uint64_t hash) const
{
    const auto it = m_index.find(hash);
    if (it == m_index.end()) return VK_NULL_HANDLE;
    const entry& e = it->second;
    thread_local std::vector<uint8_t> packed, raw;
    raw.resize(e.raw_size);
    if (e.size == e.raw_size) {
        if (!read_file_at(m_file, e.offset, raw.data(), e.size)) return VK_NULL_HANDLE;
    } else {
        packed.resize(e.size);
        uLongf raw_size = e.raw_size;
        if (!read_file_at(m_file, e.offset, packed.data(), e.size) || uncompress(raw.data(), &raw_size, packed.data(), e.size) != Z_OK || raw_size != e.raw_size)
            return VK_NULL_HANDLE;
    }
    VkPipelineBinaryKeyKHR key{ VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR };
    key.keySize = e.key_size;
    std::memcpy(key.key, e.key, e.key_size);
    VkPipelineBinaryDataKHR data{ e.raw_size, raw.data() };
    VkPipelineBinaryKeysAndDataKHR kd{ 1, &key, &data };
    VkPipelineBinaryCreateInfoKHR ci{ VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR };
    ci.pKeysAndDataInfo = &kd;
    VkPipelineBinaryKHR binary = VK_NULL_HANDLE;
    VkPipelineBinaryHandlesInfoKHR handles{ VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR };
    handles.pipelineBinaryCount = 1;
    handles.pPipelineBinaries = &binary;
    return m_d->vd.vkCreatePipelineBinariesKHR(m_d->dev, &ci, nullptr, &handles) == VK_SUCCESS ? binary : VK_NULL_HANDLE;
}

}
