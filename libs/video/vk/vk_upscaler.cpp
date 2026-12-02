#include "vk_upscaler.h"
#include "../rsx_spirv.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <ffx_api.h>
#include <ffx_upscale.h>
#include <vk/ffx_api_vk.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>

namespace vk {

namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
constexpr const char* k_ffx_modules[] = { "amd_fidelityfx_loader_vk.dll" };
constexpr const char* k_dlss_module = "nvngx_dlss.dll";

void* lib_open(const fs::path& p) { return LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH); }
void* lib_sym(void* m, const char* name) { return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(m), name)); }
void lib_close(void* m) { FreeLibrary(static_cast<HMODULE>(m)); }

fs::path exe_dir()
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return n && n < MAX_PATH ? fs::path(buf).parent_path() : fs::path(L".");
}

enum ngx_slot : size_t { k_set_void = 0, k_set_i = 3, k_set_ui = 4, k_set_f = 6, k_get_void = 8, k_get_i = 11, k_get_ui = 12 };
#else
constexpr const char* k_ffx_modules[] = { "amd_fidelityfx_upscaler_vk.so", "amd_fidelityfx_fsr3_vk.so" };
constexpr const char* k_dlss_module = "libnvidia-ngx-dlss.so";

void* lib_open(const fs::path& p) { return dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL); }
void* lib_sym(void* m, const char* name) { return dlsym(m, name); }
void lib_close(void* m) { dlclose(m); }

fs::path exe_dir()
{
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path(".") : p.parent_path();
}

enum ngx_slot : size_t { k_set_f = 1, k_set_ui = 3, k_set_i = 4, k_set_void = 7, k_get_ui = 11, k_get_i = 12, k_get_void = 15 };

bool fp8_matrix(const VkPhysicalDeviceFeatures2& f)
{
    for (auto* s = static_cast<const VkBaseInStructure*>(f.pNext); s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT) {
            const auto* f8 = reinterpret_cast<const VkPhysicalDeviceShaderFloat8FeaturesEXT*>(s);
            return f8->shaderFloat8 && f8->shaderFloat8CooperativeMatrix;
        }
    return false;
}
#endif

using ngx_init_fn = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, VkInstance, VkPhysicalDevice,
                                                  VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version,
                                                  const NVSDK_NGX_FeatureCommonInfo*);
constexpr const char* k_ngx_project = "a9f4c2e1-7b38-4d5a-9c12-6e8f0a4b2c7d";

template <typename R, typename... A>
R ngx_call(NVSDK_NGX_Parameter* p, size_t slot, A... a)
{
    using fn = R (*)(NVSDK_NGX_Parameter*, A...);
    return (*reinterpret_cast<fn* const*>(p))[slot](p, a...);
}

void ngx_set(NVSDK_NGX_Parameter* p, const char* n, unsigned int v) { ngx_call<void>(p, k_set_ui, n, v); }
void ngx_set(NVSDK_NGX_Parameter* p, const char* n, int v) { ngx_call<void>(p, k_set_i, n, v); }
void ngx_set(NVSDK_NGX_Parameter* p, const char* n, float v) { ngx_call<void>(p, k_set_f, n, v); }
void ngx_set(NVSDK_NGX_Parameter* p, const char* n, void* v) { ngx_call<void>(p, k_set_void, n, v); }
NVSDK_NGX_Result ngx_get(NVSDK_NGX_Parameter* p, const char* n, int* v) { return ngx_call<NVSDK_NGX_Result>(p, k_get_i, n, v); }
NVSDK_NGX_Result ngx_get(NVSDK_NGX_Parameter* p, const char* n, unsigned int* v) { return ngx_call<NVSDK_NGX_Result>(p, k_get_ui, n, v); }
NVSDK_NGX_Result ngx_get(NVSDK_NGX_Parameter* p, const char* n, void** v) { return ngx_call<NVSDK_NGX_Result>(p, k_get_void, n, v); }

fs::path upscaler_dir() { return exe_dir() / "upscalers"; }

template <typename F>
bool load(void* m, const char* name, F& out)
{
    out = reinterpret_cast<F>(lib_sym(m, name));
    return out != nullptr;
}

void* open_bundled(const char* name)
{
#ifdef _WIN32
    SetDllDirectoryW(upscaler_dir().c_str());
#endif
    for (const fs::path& dir : { upscaler_dir(), exe_dir() })
        if (void* m = lib_open(dir / name)) return m;
    return nullptr;
}

bool bundled(const char* prefix)
{
    for (const fs::path& dir : { upscaler_dir(), exe_dir() }) {
        std::error_code ec;
        for (const fs::directory_entry& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind(prefix, 0) == 0) return true;
    }
    return false;
}

void* open_ngx_core()
{
#ifdef _WIN32
    if (void* m = open_bundled("_nvngx.dll")) return m;
    if (HMODULE m = LoadLibraryW(L"_nvngx.dll")) return m;
    static const wchar_t* const k_keys[3] = {
        L"System\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore",
        L"System\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
        L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
    };
    for (const wchar_t* k : k_keys) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, k, 0, KEY_READ, &hk) != ERROR_SUCCESS) continue;
        for (const wchar_t* v : { L"NGXPath", L"FullPath" }) {
            wchar_t path[MAX_PATH]{};
            DWORD sz = sizeof path;
            if (RegQueryValueExW(hk, v, nullptr, nullptr, reinterpret_cast<LPBYTE>(path), &sz) != ERROR_SUCCESS || !path[0]) continue;
            if (void* m = lib_open(fs::path(path) / L"_nvngx.dll")) {
                RegCloseKey(hk);
                return m;
            }
        }
        RegCloseKey(hk);
    }
    wchar_t sysdir[MAX_PATH]{};
    if (!GetSystemDirectoryW(sysdir, MAX_PATH)) return nullptr;
    std::error_code ec;
    for (const fs::directory_entry& e :
         fs::directory_iterator(fs::path(sysdir) / L"DriverStore" / L"FileRepository", fs::directory_options::skip_permission_denied, ec))
        if (e.path().filename().wstring().rfind(L"nv_", 0) == 0)
            if (void* m = lib_open(e.path() / L"_nvngx.dll")) return m;
    return nullptr;
#else
    return dlopen("libnvidia-ngx.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
}

void* ngx_core()
{
    static void* const core = bundled(k_dlss_module) ? open_ngx_core() : nullptr;
    return core;
}

struct ngx_paths {
    std::wstring data_dir;
    std::wstring dirs[2];
    const wchar_t* list[2];
    NVSDK_NGX_FeatureCommonInfo common{};

    explicit ngx_paths(const std::string& cache_dir)
        : data_dir(fs::path(reinterpret_cast<const char8_t*>(cache_dir.c_str())).wstring()),
          dirs{ upscaler_dir().wstring(), exe_dir().wstring() }, list{ dirs[0].c_str(), dirs[1].c_str() }
    {
        common.PathListInfo.Path = list;
        common.PathListInfo.Length = 2;
    }
};

struct ffx_api {
    void* lib = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

ffx_api g_ffx_api[std::size(k_ffx_modules)];

const ffx_api& ffx_of(const upscaler::fsr_provider& p) { return g_ffx_api[p.api]; }
std::atomic<bool> g_ffx_pipeline_failed{ false };

VKAPI_ATTR VkResult VKAPI_CALL ffx_create_compute_pipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
                                                            const VkAllocationCallbacks* alloc, VkPipeline* out)
{
    const VkResult r = vk_pipelines_valid(vkDestroyPipeline, dev, vkCreateComputePipelines(dev, cache, count, infos, alloc, out), count, out, alloc);
    if (r != VK_SUCCESS) {
        g_ffx_pipeline_failed.store(true, std::memory_order_relaxed);
        std::fprintf(stderr, "[vk] FSR: the graphics driver could not build compute shader '%s' (%d)\n", count ? infos[0].stage.pName : "", (int)r);
    }
    return r;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ffx_device_proc(VkDevice dev, const char* name)
{
    if (!std::strcmp(name, "vkCreateComputePipelines")) return reinterpret_cast<PFN_vkVoidFunction>(&ffx_create_compute_pipelines);
    return vkGetDeviceProcAddr(dev, name);
}

struct {
    ngx_init_fn init = nullptr;
    decltype(&NVSDK_NGX_VULKAN_Shutdown1) shutdown = nullptr;
    decltype(&NVSDK_NGX_VULKAN_GetCapabilityParameters) get_cap_params = nullptr;
    decltype(&NVSDK_NGX_VULKAN_DestroyParameters) destroy_params = nullptr;
    decltype(&NVSDK_NGX_VULKAN_CreateFeature1) create = nullptr;
    decltype(&NVSDK_NGX_VULKAN_ReleaseFeature) release = nullptr;
    decltype(&NVSDK_NGX_VULKAN_EvaluateFeature) eval = nullptr;
} g_ngx;

float halton(uint32_t index, uint32_t base)
{
    float f = 1.f, r = 0.f;
    while (index > 0) {
        f /= (float)base;
        r += f * (float)(index % base);
        index /= base;
    }
    return r;
}

float mode_ratio(int mode)
{
    constexpr float k_ratio[] = { 1.0f, 1.5f, 1.7f, 2.0f };
    return mode == RSX_VK_UPSCALE_OFF ? 1.0f : k_ratio[rsx_vk_mode_quality(mode)];
}

bool is_fsr(rsx_vk_upscaler u)
{
    return u == RSX_VK_UPSCALER_FSR4 || u == RSX_VK_UPSCALER_FSR3;
}

bool is_dlss_mode(int mode)
{
    return rsx_vk_mode_upscaler(mode) == RSX_VK_UPSCALER_DLSS;
}

uint32_t fsr_quality_mode(int mode)
{
    constexpr uint32_t k_quality[] = { FFX_UPSCALE_QUALITY_MODE_NATIVEAA, FFX_UPSCALE_QUALITY_MODE_QUALITY, FFX_UPSCALE_QUALITY_MODE_BALANCED,
                                       FFX_UPSCALE_QUALITY_MODE_PERFORMANCE };
    return k_quality[rsx_vk_mode_quality(mode)];
}

NVSDK_NGX_PerfQuality_Value dlss_quality_mode(int mode)
{
    constexpr NVSDK_NGX_PerfQuality_Value k_quality[] = { NVSDK_NGX_PerfQuality_Value_DLAA, NVSDK_NGX_PerfQuality_Value_MaxQuality,
                                                          NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf };
    return k_quality[rsx_vk_mode_quality(mode)];
}

bool dlss_optimal(NVSDK_NGX_Parameter* p, uint32_t display_w, uint32_t display_h, NVSDK_NGX_PerfQuality_Value quality, uint32_t& out_w,
                  uint32_t& out_h)
{
    void* callback = nullptr;
    ngx_get(p, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback);
    if (!callback) return false;
    ngx_set(p, NVSDK_NGX_Parameter_Width, display_w);
    ngx_set(p, NVSDK_NGX_Parameter_Height, display_h);
    ngx_set(p, NVSDK_NGX_Parameter_PerfQualityValue, (int)quality);
    ngx_set(p, NVSDK_NGX_Parameter_RTXValue, 0);
    if (NVSDK_NGX_FAILED(reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback)(p))) return false;
    unsigned int w = 0, h = 0;
    ngx_get(p, NVSDK_NGX_Parameter_OutWidth, &w);
    ngx_get(p, NVSDK_NGX_Parameter_OutHeight, &h);
    out_w = w;
    out_h = h;
    return w && h;
}

void mat4_mul_transpose_f64(const float a[16], const float b[16], float out[16])
{
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++)
                s += (double)a[r * 4 + k] * (double)b[k * 4 + c];
            out[c * 4 + r] = (float)s;
        }
    }
}

FfxApiResource ffx_resource(const upscale_image& img, uint32_t usage, uint32_t state)
{
    FfxApiResource r{};
    r.resource = img.image;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffxApiGetSurfaceFormatVK(img.format);
    r.description.width = img.width;
    r.description.height = img.height;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    r.state = state;
    return r;
}

ffxReturnCode_t ffx_upscale(const ffx_api& api, void* context, VkCommandBuffer cmd, const upscale_image& color, const upscale_image& depth,
                            const upscale_image& mv, const upscale_image& output, const rsx_vk_upscale_frame& frame)
{
    ffxDispatchDescUpscale dd{};
    dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = cmd;
    dd.color = ffx_resource(color, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const uint32_t depth_usage = FFX_API_RESOURCE_USAGE_READ_ONLY | FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                                 (ffxApiIsStencilFormat(depth.format) ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0u);
    dd.depth = ffx_resource(depth, depth_usage, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.motionVectors = ffx_resource(mv, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.output = ffx_resource(output, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.jitterOffset = { frame.jitter_x, frame.jitter_y };
    dd.motionVectorScale = { 1.f, 1.f };
    dd.renderSize = { color.width, color.height };
    dd.upscaleSize = { output.width, output.height };
    dd.frameTimeDelta = std::max(frame.dt_ms, 0.1f);
    dd.preExposure = 1.f;
    dd.reset = frame.reset != 0;
    dd.cameraNear = std::max(frame.near_clip, 0.01f);
    dd.cameraFar = std::max(frame.far_clip, dd.cameraNear + 1.f);
    dd.cameraFovAngleVertical = frame.fov_y > 0.01f ? frame.fov_y : 1.0f;
    dd.viewSpaceToMetersFactor = 0.02f;
    ffxContext ctx = static_cast<ffxContext>(context);
    return api.dispatch(&ctx, &dd.header);
}

}

std::vector<std::string> ngx_vulkan_extensions(VkInstance instance, VkPhysicalDevice gpu, const std::string& cache_dir)
{
    if (gpu) {
        const auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
        VkPhysicalDeviceProperties props;
        get_props(gpu, &props);
        if (props.vendorID != 0x10DEu) return {};
    }
    void* core = ngx_core();
    if (!core) return {};
    const ngx_paths paths(cache_dir);
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = { k_ngx_project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0" };
    info.ApplicationDataPath = paths.data_dir.c_str();
    info.FeatureInfo = &paths.common;
    uint32_t count = 0;
    VkExtensionProperties* props = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
    if (gpu) {
        decltype(&NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements) fn = nullptr;
        if (load(core, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements", fn)) r = fn(instance, gpu, &info, &count, &props);
    } else {
        decltype(&NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements) fn = nullptr;
        if (load(core, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements", fn)) r = fn(&info, &count, &props);
    }
    std::vector<std::string> out;
    if (NVSDK_NGX_SUCCEED(r) && props)
        for (uint32_t i = 0; i < count; i++) out.emplace_back(props[i].extensionName);
    for (const std::string& e : out) std::fprintf(stderr, "[vk] DLSS requires %s extension %s\n", gpu ? "device" : "instance", e.c_str());
    return out;
}

void upscaler::retire(std::function<void()> release)
{
    m_retired.emplace_back(*m_submitted + 1u, std::move(release));
}

void upscaler::retire_async(std::function<void()> release)
{
    m_retired_async.emplace_back(*m_submitted + 1u, std::move(release));
}

void upscaler::collect(uint64_t reached)
{
    while (!m_retired.empty() && m_retired.front().first <= reached) {
        m_retired.front().second();
        m_retired.pop_front();
    }
    if (m_retired_async.empty() || m_retired_async.front().first > reached || m_prep_busy.load(std::memory_order_acquire)) return;
    std::vector<std::function<void()>> jobs;
    while (!m_retired_async.empty() && m_retired_async.front().first <= reached) {
        jobs.push_back(std::move(m_retired_async.front().second));
        m_retired_async.pop_front();
    }
    join_prep();
    m_prep_busy.store(true, std::memory_order_relaxed);
    m_prep_thread = std::thread([this, jobs = std::move(jobs)] {
        for (const std::function<void()>& job : jobs) job();
        m_prep_busy.store(false, std::memory_order_release);
    });
}

bool upscaler::init_mv_pipeline()
{
    m_sampler = make_sampler(m_d->dev, VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    const VkDescriptorType sampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    return m_sampler &&
           push_layout(m_d->dev, { sampled, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, sampled }, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_COMPUTE_BIT,
                       96, m_mv_set, m_mv_layout) &&
           compute_pipeline(*m_d, m_mv_layout, rsx_spv_motion_vectors, m_mv_pipe) &&
           compute_pipeline(*m_d, m_mv_layout, rsx_spv_upscale_alpha, m_alpha_pipe) &&
           compute_pipeline(*m_d, m_mv_layout, rsx_spv_upscale_decode, m_decode_pipe) &&
           compute_pipeline(*m_d, m_mv_layout, rsx_spv_upscale_encode, m_encode_pipe);
}

bool upscaler::ensure_image(work_image& img, VkFormat format, uint32_t width, uint32_t height)
{
    if (img.image && img.format == format && img.w == width && img.h == height) return true;
    destroy_image(img);
    if (!pass_image_create(*m_d, img, format, width, height, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return false;
    img.format = format;
    img.w = width;
    img.h = height;
    return true;
}

void upscaler::destroy_image(work_image& img)
{
    if (img.image)
        retire([this, view = img.view, image = img.image, mem = img.mem] {
            if (view) vkDestroyImageView(m_d->dev, view, nullptr);
            vmaDestroyImage(m_d->vma, image, mem);
        });
    img = {};
}

bool upscaler::init_ffx()
{
    VkDeviceContext dev_ctx{ m_d->dev, m_d->gpu, ffx_device_proc };
    for (size_t i = 0; i < std::size(k_ffx_modules); i++) {
        ffx_api& api = g_ffx_api[i];
        api.lib = open_bundled(k_ffx_modules[i]);
        if (!api.lib) continue;
        uint64_t count = 0;
        ffxQueryDescGetVersions qv{};
        qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        qv.device = &dev_ctx;
        qv.outputCount = &count;
        std::vector<uint64_t> ids;
        std::vector<const char*> names;
        if (load(api.lib, "ffxCreateContext", api.create) && load(api.lib, "ffxDestroyContext", api.destroy) &&
            load(api.lib, "ffxQuery", api.query) && load(api.lib, "ffxDispatch", api.dispatch) &&
            api.query(nullptr, &qv.header) == FFX_API_RETURN_OK && count) {
            ids.resize((size_t)count);
            names.resize((size_t)count);
            qv.versionIds = ids.data();
            qv.versionNames = names.data();
            if (api.query(nullptr, &qv.header) != FFX_API_RETURN_OK) names.clear();
        }
        const char* newest = !names.empty() && names[0] ? std::strpbrk(names[0], "0123456789") : nullptr;
        const int major = newest ? std::atoi(newest) : 0;
        const rsx_vk_upscaler u = major == 4 ? RSX_VK_UPSCALER_FSR4 : major == 3 ? RSX_VK_UPSCALER_FSR3 : RSX_VK_UPSCALER_NONE;
        if (u == RSX_VK_UPSCALER_NONE || m_fsr[u].api >= 0) {
            lib_close(api.lib);
            api = {};
            continue;
        }
        m_fsr[u].api = (int)i;
#ifdef _WIN32
        constexpr const char* lite = "";
#else
        const char* lite = u == RSX_VK_UPSCALER_FSR4 && !fp8_matrix(m_d->features) ? " Lite" : "";
#endif
        std::snprintf(m_fsr[u].version, sizeof m_fsr[u].version, "%.*s%s", (int)std::strcspn(newest, " "), newest, lite);
    }
    return m_fsr[RSX_VK_UPSCALER_FSR4].api >= 0 || m_fsr[RSX_VK_UPSCALER_FSR3].api >= 0;
}

void upscaler::destroy_ffx_context()
{
    if (m_ffx_ctx)
        retire_async([api = &ffx_of(m_fsr[m_ffx_upscaler]), ctx = static_cast<ffxContext>(m_ffx_ctx)]() mutable { api->destroy(&ctx, nullptr); });
    m_ffx_ctx = nullptr;
    m_ffx_upscaler = RSX_VK_UPSCALER_NONE;
    m_ffx_dw = m_ffx_dh = 0;
}

void* upscaler::create_ffx_context(rsx_vk_upscaler u, uint32_t max_w, uint32_t max_h)
{
    const ffx_api& api = ffx_of(m_fsr[u]);
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext.vkDevice = m_d->dev;
    backend.deviceContext.vkPhysicalDevice = m_d->gpu;
    backend.deviceContext.vkDeviceProcAddr = ffx_device_proc;

    ffxCreateContextDescUpscaleVersion ver{};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.header.pNext = &backend.header;
    ver.version = FFX_UPSCALER_VERSION;

    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &ver.header;
    desc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    desc.fpMessage = [](uint32_t, const wchar_t* message) { std::fprintf(stderr, "[ffx] %ls\n", message); };
    desc.maxRenderSize = { max_w, max_h };
    desc.maxUpscaleSize = { max_w, max_h };

    ffxContext ctx = nullptr;
    g_ffx_pipeline_failed.store(false, std::memory_order_relaxed);
    ffxReturnCode_t rc = api.create(&ctx, &desc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !ctx) {
        desc.header.pNext = &backend.header;
        g_ffx_pipeline_failed.store(false, std::memory_order_relaxed);
        rc = api.create(&ctx, &desc.header, nullptr);
    }
    if (ctx && g_ffx_pipeline_failed.load(std::memory_order_relaxed)) {
        api.destroy(&ctx, nullptr);
        ctx = nullptr;
    }
    if (rc != FFX_API_RETURN_OK || !ctx) {
        std::fprintf(stderr, "[vk] FSR %s context creation failed: code %d, output %ux%u\n", m_fsr[u].version, (int)rc, max_w, max_h);
        return nullptr;
    }
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (api.query(&ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
        std::fprintf(stderr, "[vk] FSR %s context for %ux%u\n", pv.versionName, max_w, max_h);
    return ctx;
}

bool upscaler::submit_once(const std::function<bool(VkCommandBuffer)>& record)
{
    VkCommandPoolCreateInfo pi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pi.queueFamilyIndex = m_d->family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(m_d->dev, &pi, nullptr, &pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    const VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    const VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    bool ok = vkAllocateCommandBuffers(m_d->dev, &ai, &cmd) == VK_SUCCESS && vkCreateFence(m_d->dev, &fi, nullptr, &fence) == VK_SUCCESS &&
              vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS;
    ok = ok && record(cmd);
    if (cmd && vkEndCommandBuffer(cmd) != VK_SUCCESS) ok = false;
    if (ok) {
        VkCommandBufferSubmitInfo ci{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
        ci.commandBuffer = cmd;
        VkSubmitInfo2 si{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &ci;
        VkResult r;
        {
            std::lock_guard<std::mutex> hold(m_d->queue_lock);
            r = vkQueueSubmit2(m_d->queue, 1, &si, fence);
        }
        ok = r == VK_SUCCESS && vkWaitForFences(m_d->dev, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    }
    if (fence) vkDestroyFence(m_d->dev, fence, nullptr);
    vkDestroyCommandPool(m_d->dev, pool, nullptr);
    return ok;
}

bool upscaler::warm_ffx(rsx_vk_upscaler u, void* ctx, const prepared& key)
{
    struct spec {
        VkFormat format;
        uint32_t w, h;
        VkImageUsageFlags usage;
        VkImageAspectFlags aspect;
        VkImageAspectFlags view_aspect;
    };
    constexpr VkImageUsageFlags k_input = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    constexpr VkImageAspectFlags k_color = VK_IMAGE_ASPECT_COLOR_BIT;
    const spec specs[4] = {
        { VK_FORMAT_R16G16B16A16_SFLOAT, key.render_w, key.render_h, k_input, k_color, k_color },
        { VK_FORMAT_D32_SFLOAT_S8_UINT, key.render_w, key.render_h, k_input, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_ASPECT_DEPTH_BIT },
        { VK_FORMAT_R16G16_SFLOAT, key.render_w, key.render_h, k_input, k_color, k_color },
        { VK_FORMAT_R16G16B16A16_SFLOAT, key.display_w, key.display_h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, k_color, k_color },
    };
    pass_image img[4];
    bool ok = true;
    for (int i = 0; i < 4 && ok; i++)
        ok = pass_image_create(*m_d, img[i], specs[i].format, specs[i].w, specs[i].h, specs[i].usage, specs[i].view_aspect);
    if (ok)
        ok = submit_once([&](VkCommandBuffer cmd) {
            const VkClearColorValue zero{};
            const VkClearDepthStencilValue far_depth{ 1.f, 0 };
            for (int i = 0; i < 3; i++) {
                const VkImageSubresourceRange sr{ specs[i].aspect, 0, 1, 0, 1 };
                transition(cmd, img[i].image, specs[i].aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                if (specs[i].aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
                    vkCmdClearDepthStencilImage(cmd, img[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_depth, 1, &sr);
                else
                    vkCmdClearColorImage(cmd, img[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &sr);
                transition(cmd, img[i].image, specs[i].aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            transition(cmd, img[3].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            rsx_vk_upscale_frame frame{};
            frame.reset = 1;
            frame.dt_ms = 16.7f;
            return ffx_upscale(ffx_of(m_fsr[u]), ctx, cmd, { img[0].image, img[0].view, specs[0].format, specs[0].w, specs[0].h },
                               { img[1].image, img[1].view, specs[1].format, specs[1].w, specs[1].h },
                               { img[2].image, img[2].view, specs[2].format, specs[2].w, specs[2].h },
                               { img[3].image, img[3].view, specs[3].format, specs[3].w, specs[3].h }, frame) == FFX_API_RETURN_OK;
        });
    for (pass_image& s : img) pass_image_destroy(*m_d, s);
    return ok;
}

bool upscaler::ffx_live(rsx_vk_upscaler u, uint32_t display_w, uint32_t display_h) const
{
    return m_ffx_ctx && m_ffx_upscaler == u && m_ffx_dw == display_w && m_ffx_dh == display_h;
}

bool upscaler::ensure_ffx_context(rsx_vk_upscaler u, uint32_t max_w, uint32_t max_h)
{
    if (m_ffx_ctx && m_ffx_upscaler == u && m_ffx_dw == max_w && m_ffx_dh == max_h) return true;
    destroy_ffx_context();
    m_ffx_ctx = create_ffx_context(u, max_w, max_h);
    if (!m_ffx_ctx) return false;
    m_ffx_upscaler = u;
    m_ffx_dw = max_w;
    m_ffx_dh = max_h;
    return true;
}

bool upscaler::init_ngx(const std::string& cache_dir)
{
    if (m_d->props.vendorID != 0x10DEu) return false;
    void* mod = ngx_core();
    if (!mod) return false;
    const ngx_paths paths(cache_dir);
    if (!load(mod, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext", g_ngx.init) || !load(mod, "NVSDK_NGX_VULKAN_Shutdown1", g_ngx.shutdown) ||
        !load(mod, "NVSDK_NGX_VULKAN_GetCapabilityParameters", g_ngx.get_cap_params) ||
        !load(mod, "NVSDK_NGX_VULKAN_DestroyParameters", g_ngx.destroy_params) ||
        !load(mod, "NVSDK_NGX_VULKAN_CreateFeature1", g_ngx.create) || !load(mod, "NVSDK_NGX_VULKAN_ReleaseFeature", g_ngx.release) ||
        !load(mod, "NVSDK_NGX_VULKAN_EvaluateFeature", g_ngx.eval)) {
        std::fprintf(stderr, "[vk] DLSS unavailable: the NVIDIA driver's NGX runtime lacks the Vulkan entry points, update the NVIDIA driver\n");
        return false;
    }
    const NVSDK_NGX_Result init = g_ngx.init(k_ngx_project, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", paths.data_dir.c_str(), m_d->instance, m_d->gpu,
                                             m_d->dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, NVSDK_NGX_Version_API, &paths.common);
    if (NVSDK_NGX_FAILED(init)) {
        std::fprintf(stderr, "[vk] DLSS unavailable: NGX initialisation failed (0x%08X)\n", (unsigned)init);
        return false;
    }
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Parameter* aux = nullptr;
    const char* why = nullptr;
    int needs_driver = 0, available = 0, init_result = 0;
    unsigned int min_major = 0, min_minor = 0;
    if (NVSDK_NGX_FAILED(g_ngx.get_cap_params(&params)) || !params || NVSDK_NGX_FAILED(g_ngx.get_cap_params(&aux)) || !aux) {
        why = "update the NVIDIA driver";
    } else if (NVSDK_NGX_SUCCEED(ngx_get(params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_driver)) && needs_driver) {
        ngx_get(params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &min_major);
        ngx_get(params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &min_minor);
        why = "update the NVIDIA driver";
    } else if (NVSDK_NGX_FAILED(ngx_get(params, NVSDK_NGX_Parameter_SuperSampling_Available, &available)) || !available) {
        why = "not supported on this GPU";
    } else if (NVSDK_NGX_FAILED(ngx_get(params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result)) || !init_result) {
        why = "denied by the NVIDIA driver";
    }
    if (why) {
        if (min_major) std::fprintf(stderr, "[vk] DLSS unavailable: %s (driver %u.%u or newer required)\n", why, min_major, min_minor);
        else std::fprintf(stderr, "[vk] DLSS unavailable: %s\n", why);
        if (params) g_ngx.destroy_params(params);
        if (aux) g_ngx.destroy_params(aux);
        g_ngx.shutdown(m_d->dev);
        return false;
    }
    m_ngx_mod = mod;
    m_ngx_params = params;
    m_ngx_aux = aux;
    return true;
}

void upscaler::destroy_ngx_feature()
{
    if (m_ngx_handle)
        retire([this, handle = static_cast<NVSDK_NGX_Handle*>(m_ngx_handle)] {
            std::lock_guard<std::mutex> hold(m_d->queue_lock);
            g_ngx.release(handle);
        });
    m_ngx_handle = nullptr;
    m_ngx_key = {};
}

void* upscaler::create_ngx_feature(VkCommandBuffer cmd, const prepared& key)
{
    static constexpr std::pair<const char*, unsigned int> k_default_presets[] = {
        { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, 0x8000000Bu },
        { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, 0x8000000Bu },
        { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, 0x8000000Bu },
        { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, 0x8000000Du },
    };
    std::lock_guard<std::mutex> hold(m_ngx_aux_lock);
    auto* p = static_cast<NVSDK_NGX_Parameter*>(m_ngx_aux);
    ngx_set(p, NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    ngx_set(p, NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    ngx_set(p, NVSDK_NGX_Parameter_Width, key.render_w);
    ngx_set(p, NVSDK_NGX_Parameter_Height, key.render_h);
    ngx_set(p, NVSDK_NGX_Parameter_OutWidth, key.display_w);
    ngx_set(p, NVSDK_NGX_Parameter_OutHeight, key.display_h);
    ngx_set(p, NVSDK_NGX_Parameter_PerfQualityValue, (int)dlss_quality_mode(key.mode));
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
            (int)(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure));
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    for (const auto& [name, preset] : k_default_presets) ngx_set(p, name, preset);
    NVSDK_NGX_Handle* handle = nullptr;
    const NVSDK_NGX_Result r = g_ngx.create(m_d->dev, cmd, NVSDK_NGX_Feature_SuperSampling, p, &handle);
    if (NVSDK_NGX_FAILED(r) || !handle) {
        std::fprintf(stderr, "[vk] DLSS feature creation failed (0x%08X) for %ux%u -> %ux%u\n", (unsigned)r, key.render_w, key.render_h, key.display_w,
                     key.display_h);
        return nullptr;
    }
    return handle;
}

bool upscaler::ensure_ngx_feature(VkCommandBuffer cmd, const prepared& key)
{
    if (m_ngx_handle && m_ngx_key == key) return true;
    destroy_ngx_feature();
    m_ngx_handle = create_ngx_feature(cmd, key);
    if (!m_ngx_handle) return false;
    m_ngx_key = key;
    return true;
}

bool upscaler::create(vk_device& d, const std::string& cache_dir, const uint64_t* submitted)
{
    m_d = &d;
    m_submitted = submitted;
    const bool fsr = init_ffx();
    const bool dlss = init_ngx(cache_dir);
    const fsr_provider& fsr4 = m_fsr[RSX_VK_UPSCALER_FSR4];
    const fsr_provider& fsr3 = m_fsr[RSX_VK_UPSCALER_FSR3];
    std::fprintf(stderr, "[vk] upscalers: FSR 4 %s, FSR 3 %s, DLSS %s\n", fsr4.api >= 0 ? fsr4.version : "unavailable",
                 fsr3.api >= 0 ? fsr3.version : "unavailable", dlss ? "available" : "unavailable");
    if ((fsr || dlss) && !init_mv_pipeline()) {
        destroy();
        return false;
    }
    int caps = dlss ? rsx_vk_upscaler_cap(RSX_VK_UPSCALER_DLSS) : 0;
    for (const rsx_vk_upscaler u : { RSX_VK_UPSCALER_FSR4, RSX_VK_UPSCALER_FSR3 })
        if (m_fsr[u].api >= 0) caps |= rsx_vk_upscaler_cap(u);
    m_caps.store(caps, std::memory_order_release);
    return true;
}

void upscaler::join_prep()
{
    if (m_prep_thread.joinable()) m_prep_thread.join();
}

void upscaler::release_upscaler(rsx_vk_upscaler u)
{
    if (u == RSX_VK_UPSCALER_DLSS) {
        std::fprintf(stderr, "[vk] DLSS unavailable on this device, disabling it\n");
        release_ngx();
    } else {
        std::fprintf(stderr, "[vk] FSR %s unavailable on this device, disabling it\n", m_fsr[u].version);
        release_ffx(u);
    }
}

void upscaler::release_ffx(rsx_vk_upscaler u)
{
    join_prep();
    m_caps.fetch_and(~rsx_vk_upscaler_cap(u), std::memory_order_acq_rel);
    if (m_ffx_upscaler == u) destroy_ffx_context();
}

void upscaler::release_ngx()
{
    join_prep();
    m_caps.fetch_and(~rsx_vk_upscaler_cap(RSX_VK_UPSCALER_DLSS), std::memory_order_acq_rel);
    destroy_ngx_feature();
    if (m_ngx_mod)
        retire([this, params = static_cast<NVSDK_NGX_Parameter*>(m_ngx_params), aux = static_cast<NVSDK_NGX_Parameter*>(m_ngx_aux)] {
            std::lock_guard<std::mutex> hold(m_d->queue_lock);
            g_ngx.destroy_params(params);
            g_ngx.destroy_params(aux);
            g_ngx.shutdown(m_d->dev);
        });
    m_ngx_params = nullptr;
    {
        std::lock_guard<std::mutex> hold(m_ngx_aux_lock);
        m_ngx_aux = nullptr;
    }
    m_ngx_mod = nullptr;
}

void upscaler::release_unused(int mode)
{
    if (m_ffx_upscaler != rsx_vk_mode_upscaler(mode)) destroy_ffx_context();
    if (!is_dlss_mode(mode)) destroy_ngx_feature();
    if (!is_fsr(rsx_vk_mode_upscaler(mode))) destroy_image(m_linear);
    if (mode == RSX_VK_UPSCALE_OFF) {
        destroy_image(m_mv);
        destroy_image(m_upscaled);
    }
}

void upscaler::destroy()
{
    if (!m_d) return;
    join_prep();
    destroy_prepared();
    for (const rsx_vk_upscaler u : { RSX_VK_UPSCALER_FSR4, RSX_VK_UPSCALER_FSR3 }) release_ffx(u);
    release_ngx();
    destroy_image(m_mv);
    destroy_image(m_upscaled);
    destroy_image(m_linear);
    collect(UINT64_MAX);
    join_prep();
    for (ffx_api& api : g_ffx_api) {
        if (api.lib) lib_close(api.lib);
        api = {};
    }
    m_fsr = {};
    if (m_mv_pipe) vkDestroyPipeline(m_d->dev, m_mv_pipe, nullptr);
    for (VkPipeline* pipe : { &m_alpha_pipe, &m_decode_pipe, &m_encode_pipe }) {
        if (*pipe) vkDestroyPipeline(m_d->dev, *pipe, nullptr);
        *pipe = VK_NULL_HANDLE;
    }
    if (m_mv_layout) vkDestroyPipelineLayout(m_d->dev, m_mv_layout, nullptr);
    if (m_mv_set) vkDestroyDescriptorSetLayout(m_d->dev, m_mv_set, nullptr);
    if (m_sampler) vkDestroySampler(m_d->dev, m_sampler, nullptr);
    m_mv_pipe = VK_NULL_HANDLE;
    m_mv_layout = VK_NULL_HANDLE;
    m_mv_set = VK_NULL_HANDLE;
    m_sampler = VK_NULL_HANDLE;
    m_d = nullptr;
}

void upscaler::render_size(uint32_t display_w, uint32_t display_h, int mode, uint32_t& out_w, uint32_t& out_h) const
{
    const rsx_vk_upscaler u = rsx_vk_mode_upscaler(mode);
    if (is_fsr(u) && (caps() & rsx_vk_upscaler_cap(u))) {
        uint32_t rw = 0, rh = 0;
        ffxQueryDescUpscaleGetRenderResolutionFromQualityMode q{};
        q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
        q.displayWidth = display_w;
        q.displayHeight = display_h;
        q.qualityMode = fsr_quality_mode(mode);
        q.pOutRenderWidth = &rw;
        q.pOutRenderHeight = &rh;
        if (ffx_of(m_fsr[u]).query(nullptr, &q.header) == FFX_API_RETURN_OK && rw && rh) {
            out_w = rw;
            out_h = rh;
            return;
        }
    }
    if (u == RSX_VK_UPSCALER_DLSS && rsx_vk_mode_quality(mode) != RSX_VK_UPSCALE_NATIVE && (caps() & rsx_vk_upscaler_cap(u))) {
        {
            std::lock_guard<std::mutex> hold(m_dlss_sizes_lock);
            for (const std::array<uint32_t, 5>& e : m_dlss_sizes)
                if (e[0] == display_w && e[1] == display_h && e[2] == (uint32_t)mode) {
                    out_w = e[3];
                    out_h = e[4];
                    return;
                }
        }
        uint32_t rw = 0, rh = 0;
        bool found;
        {
            std::lock_guard<std::mutex> hold(m_ngx_aux_lock);
            found = m_ngx_aux && dlss_optimal(static_cast<NVSDK_NGX_Parameter*>(m_ngx_aux), display_w, display_h, dlss_quality_mode(mode), rw, rh);
        }
        if (found) {
            std::lock_guard<std::mutex> hold(m_dlss_sizes_lock);
            m_dlss_sizes.push_back({ display_w, display_h, (uint32_t)mode, rw, rh });
            out_w = rw;
            out_h = rh;
            return;
        }
    }
    const float r = mode_ratio(mode);
    out_w = std::max(1u, (uint32_t)std::lround((double)display_w / r));
    out_h = std::max(1u, (uint32_t)std::lround((double)display_h / r));
}

void upscaler::jitter(int mode, uint32_t render_w, uint32_t display_w, uint32_t frame_index, float& out_jx, float& out_jy) const
{
    if (mode == RSX_VK_UPSCALE_OFF || !render_w || !display_w) {
        out_jx = out_jy = 0.f;
        return;
    }
    const rsx_vk_upscaler u = rsx_vk_mode_upscaler(mode);
    if (is_fsr(u) && (caps() & rsx_vk_upscaler_cap(u))) {
        int32_t phase_count = 0;
        ffxQueryDescUpscaleGetJitterPhaseCount qp{};
        qp.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
        qp.renderWidth = render_w;
        qp.displayWidth = display_w;
        qp.pOutPhaseCount = &phase_count;
        if (ffx_of(m_fsr[u]).query(nullptr, &qp.header) == FFX_API_RETURN_OK && phase_count > 0) {
            float jx = 0.f, jy = 0.f;
            ffxQueryDescUpscaleGetJitterOffset qo{};
            qo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
            qo.index = (int32_t)(frame_index % (uint32_t)phase_count);
            qo.phaseCount = phase_count;
            qo.pOutX = &jx;
            qo.pOutY = &jy;
            if (ffx_of(m_fsr[u]).query(nullptr, &qo.header) == FFX_API_RETURN_OK) {
                out_jx = jx;
                out_jy = jy;
                return;
            }
        }
    }
    const double ratio = (double)display_w / (double)render_w;
    const uint32_t phases = std::max(8u, (uint32_t)std::ceil(8.0 * ratio * ratio));
    const uint32_t idx = (frame_index % phases) + 1u;
    out_jx = halton(idx, 2u) - 0.5f;
    out_jy = halton(idx, 3u) - 0.5f;
}

upscaler::prepared upscaler::key_for(int mode, uint32_t display_w, uint32_t display_h) const
{
    prepared key{ mode, display_w, display_h, display_w, display_h, nullptr };
    render_size(display_w, display_h, mode, key.render_w, key.render_h);
    return key;
}

void upscaler::prepare(prepared key)
{
    m_prep_key = key;
    m_prep_failed = false;
    m_prep_busy.store(true, std::memory_order_relaxed);
    m_prep_thread = std::thread([this, key] {
        prepared done = key;
        const rsx_vk_upscaler u = rsx_vk_mode_upscaler(key.mode);
        if (is_fsr(u)) {
            done.handle = create_ffx_context(u, key.display_w, key.display_h);
            if (done.handle && !warm_ffx(u, done.handle, key)) std::fprintf(stderr, "[vk] FSR %s warm-up dispatch failed\n", m_fsr[u].version);
        } else {
            submit_once([&](VkCommandBuffer cmd) { return (done.handle = create_ngx_feature(cmd, key)) != nullptr; });
        }
        m_prep_done = done;
        m_prep_failed = done.handle == nullptr;
        m_prep_busy.store(false, std::memory_order_release);
    });
}

void upscaler::destroy_prepared()
{
    if (!m_prep_done.handle) return;
    const rsx_vk_upscaler u = rsx_vk_mode_upscaler(m_prep_done.mode);
    if (is_fsr(u)) {
        ffxContext ctx = static_cast<ffxContext>(m_prep_done.handle);
        ffx_of(m_fsr[u]).destroy(&ctx, nullptr);
    } else {
        g_ngx.release(static_cast<NVSDK_NGX_Handle*>(m_prep_done.handle));
    }
    m_prep_done = {};
}

bool upscaler::ready(int mode, uint32_t display_w, uint32_t display_h)
{
    const rsx_vk_upscaler u = rsx_vk_mode_upscaler(mode);
    if (!(caps() & rsx_vk_upscaler_cap(u))) return mode == RSX_VK_UPSCALE_OFF;
    const prepared key = key_for(mode, display_w, display_h);
    const auto live = [&] { return is_fsr(u) ? ffx_live(u, display_w, display_h) : (m_ngx_handle && m_ngx_key == key); };
    if (live()) return true;
    if (m_prep_busy.load(std::memory_order_acquire)) return false;
    join_prep();
    if (m_prep_done.handle) {
        const rsx_vk_upscaler done = rsx_vk_mode_upscaler(m_prep_done.mode);
        if (is_fsr(done)) {
            destroy_ffx_context();
            m_ffx_ctx = m_prep_done.handle;
            m_ffx_upscaler = done;
            m_ffx_dw = m_prep_done.display_w;
            m_ffx_dh = m_prep_done.display_h;
        } else {
            destroy_ngx_feature();
            m_ngx_handle = m_prep_done.handle;
            m_ngx_key = m_prep_done;
            m_ngx_key.handle = nullptr;
        }
        m_prep_done = {};
        if (live()) return true;
    } else if (m_prep_failed && m_prep_key == key) {
        m_prep_failed = false;
        release_upscaler(u);
        return false;
    }
    prepare(key);
    return false;
}

bool upscaler::dispatch(VkCommandBuffer cmd, int mode, const upscale_image& color, const upscale_image& depth, VkImageView velocity,
                        const upscale_image& output, const rsx_vk_upscale_frame& frame)
{
    const uint32_t render_w = color.width, render_h = color.height, display_w = output.width, display_h = output.height;
    const rsx_vk_upscaler u = rsx_vk_mode_upscaler(mode);
    const bool fsr = is_fsr(u);
    if (!m_mv_pipe || !(caps() & rsx_vk_upscaler_cap(u)) || !ensure_image(m_mv, VK_FORMAT_R16G16_SFLOAT, render_w, render_h)) return false;
    if (fsr ? !ensure_ffx_context(u, display_w, display_h)
            : !ensure_ngx_feature(cmd, { mode, render_w, render_h, display_w, display_h, nullptr })) {
        release_upscaler(u);
        return false;
    }

    transition(cmd, m_mv.image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    struct mv_pc {
        float reproj[16];
        uint32_t w, h;
        float inv_w, inv_h;
        float vel_sx, vel_sy;
        float djx, djy;
    } pc{};
    mat4_mul_transpose_f64(frame.inv_curr_vp, frame.prev_vp, pc.reproj);
    pc.w = render_w;
    pc.h = render_h;
    pc.inv_w = 1.f / (float)render_w;
    pc.inv_h = 1.f / (float)render_h;
    pc.vel_sx = frame.vel_scale_x;
    pc.vel_sy = frame.vel_scale_y;
    pc.djx = frame.reset ? 0.f : (frame.prev_jitter_x - frame.jitter_x);
    pc.djy = frame.reset ? 0.f : (frame.prev_jitter_y - frame.jitter_y);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mv_pipe);
    push_images(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mv_layout,
                { { m_sampler, depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                  { VK_NULL_HANDLE, m_mv.view, VK_IMAGE_LAYOUT_GENERAL },
                  { m_sampler, velocity, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } });
    vkCmdPushConstants(cmd, m_mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, (render_w + 7u) / 8u, (render_h + 7u) / 8u, 1);

    transition(cmd, m_mv.image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    const upscale_image mv{ m_mv.image, m_mv.view, VK_FORMAT_R16G16_SFLOAT, m_mv.w, m_mv.h };
    const bool hdr = frame.hdr != 0;
    upscale_image target = output;
    if (hdr || fsr) {
        if (!m_alpha_pipe || !ensure_image(m_upscaled, VK_FORMAT_R16G16B16A16_SFLOAT, display_w, display_h)) return false;
        transition(cmd, m_upscaled.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        target = { m_upscaled.image, m_upscaled.view, VK_FORMAT_R16G16B16A16_SFLOAT, display_w, display_h };
    }
    if (fsr) {
        upscale_image input = color;
        if (!hdr) {
            if (!m_decode_pipe || !m_encode_pipe || !ensure_image(m_linear, VK_FORMAT_R16G16B16A16_SFLOAT, render_w, render_h)) return false;
            transition(cmd, m_linear.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            input = { m_linear.image, m_linear.view, VK_FORMAT_R16G16B16A16_SFLOAT, render_w, render_h };
            transfer(cmd, m_decode_pipe, color, input);
            transition(cmd, m_linear.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        if (ffx_upscale(ffx_of(m_fsr[u]), m_ffx_ctx, cmd, input, depth, mv, target, frame) == FFX_API_RETURN_OK) {
            if (hdr) {
                merge_alpha(cmd, color, output, frame);
            } else {
                transition(cmd, m_upscaled.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                transfer(cmd, m_encode_pipe, target, output);
            }
            return true;
        }
        std::fprintf(stderr, "[vk] FSR %s dispatch rejected, disabling it\n", m_fsr[u].version);
        release_ffx(u);
        return false;
    }

    const VkImageSubresourceRange color_sr{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    const VkImageSubresourceRange depth_sr{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    NVSDK_NGX_Resource_VK r_color = NVSDK_NGX_Create_ImageView_Resource_VK(color.view, color.image, color_sr, color.format, color.width, color.height, false);
    NVSDK_NGX_Resource_VK r_depth = NVSDK_NGX_Create_ImageView_Resource_VK(depth.view, depth.image, depth_sr, depth.format, depth.width, depth.height, false);
    NVSDK_NGX_Resource_VK r_mv = NVSDK_NGX_Create_ImageView_Resource_VK(mv.view, mv.image, color_sr, mv.format, mv.width, mv.height, false);
    NVSDK_NGX_Resource_VK r_out = NVSDK_NGX_Create_ImageView_Resource_VK(target.view, target.image, color_sr, target.format, target.width, target.height, true);
    auto* p = static_cast<NVSDK_NGX_Parameter*>(m_ngx_params);
    ngx_set(p, NVSDK_NGX_Parameter_Color, static_cast<void*>(&r_color));
    ngx_set(p, NVSDK_NGX_Parameter_Output, static_cast<void*>(&r_out));
    ngx_set(p, NVSDK_NGX_Parameter_Depth, static_cast<void*>(&r_depth));
    ngx_set(p, NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&r_mv));
    ngx_set(p, NVSDK_NGX_Parameter_Jitter_Offset_X, frame.jitter_x);
    ngx_set(p, NVSDK_NGX_Parameter_Jitter_Offset_Y, frame.jitter_y);
    ngx_set(p, NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
    ngx_set(p, NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
    ngx_set(p, NVSDK_NGX_Parameter_Reset, frame.reset ? 1 : 0);
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render_w);
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render_h);
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
    ngx_set(p, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
    ngx_set(p, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, std::max(frame.dt_ms, 0.1f));
    if (NVSDK_NGX_SUCCEED(g_ngx.eval(cmd, static_cast<NVSDK_NGX_Handle*>(m_ngx_handle), p, nullptr))) {
        if (hdr) merge_alpha(cmd, color, output, frame);
        return true;
    }
    std::fprintf(stderr, "[vk] DLSS evaluate rejected, disabling it\n");
    release_ngx();
    return false;
}

void upscaler::merge_alpha(VkCommandBuffer cmd, const upscale_image& color, const upscale_image& output, const rsx_vk_upscale_frame& frame)
{
    transition(cmd, m_upscaled.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    struct {
        uint32_t w, h;
        float inv_w, inv_h;
        float jx, jy;
    } pc{ output.width, output.height, 1.f / (float)output.width, 1.f / (float)output.height, frame.jitter_x / (float)color.width,
          frame.jitter_y / (float)color.height };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_alpha_pipe);
    push_images(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mv_layout,
                { { m_sampler, m_upscaled.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                  { VK_NULL_HANDLE, output.view, VK_IMAGE_LAYOUT_GENERAL },
                  { m_sampler, color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } });
    vkCmdPushConstants(cmd, m_mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, (output.width + 7u) / 8u, (output.height + 7u) / 8u, 1);
}

void upscaler::transfer(VkCommandBuffer cmd, VkPipeline pipe, const upscale_image& src, const upscale_image& dst)
{
    const uint32_t pc[2] = { dst.width, dst.height };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    push_images(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mv_layout,
                { { m_sampler, src.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { VK_NULL_HANDLE, dst.view, VK_IMAGE_LAYOUT_GENERAL } });
    vkCmdPushConstants(cmd, m_mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cmd, (dst.width + 7u) / 8u, (dst.height + 7u) / 8u, 1);
}

}