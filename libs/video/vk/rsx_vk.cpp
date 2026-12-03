#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#else
#define VK_USE_PLATFORM_XLIB_KHR
#define VK_USE_PLATFORM_WAYLAND_KHR
#endif
#include "rsx_vk.h"
#include "vk_device.h"
#include "vk_renderer.h"
#include "vk_rcas.h"
#include "vk_smaa.h"
#include "vk_trophy_toast.h"
#include "vk_prepare_screen.h"
#include "vk_shader_compiler.h"
#include "vk_shader_store.h"
#include "../../input/pad_bindings.h"
#include "../../system/sysPrxForUser.h"
#include "ps3emu/thread_name.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace {

constexpr uint32_t k_slots = 4;
constexpr uint32_t k_present_frames = 3;
constexpr int k_exit_no_renderer = 9;


int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct slot {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VmaAllocation mem = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    bool fitted = false;
    uint64_t rendered = 0;
    std::atomic<uint64_t> released{ 0 };
};

struct present_frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool fenced = false;
    uint64_t done = 0;
};

struct swapchain {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkSurfaceFormatKHR format{ VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkPresentModeKHR> modes;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> ready;
    uint64_t presented = 0;
    uint64_t waited = 0;
    bool suboptimal = false;
    bool after_suboptimal = false;
};

struct vblank_pll {
    double nominal = 0.0;
    double period = 0.0;
    double anchor = 0.0;
    uint32_t good = 0;
    uint32_t bad = 0;

    void reset(double p)
    {
        nominal = period = p;
        anchor = 0.0;
        good = bad = 0;
    }

    bool sample(double t)
    {
        if (anchor == 0.0) {
            anchor = t;
            return false;
        }
        const double n = std::round((t - anchor) / period);
        const double err = t - anchor - n * period;
        if (n < 0.0 || std::fabs(err) > period * 0.125) {
            if (++bad >= 8u) {
                anchor = t;
                good = bad = 0;
            }
            return false;
        }
        bad = 0;
        anchor += n * period + err * 0.05;
        if (n > 0.0) period = std::clamp(period + err / n * 0.002, nominal * 0.98, nominal * 1.02);
        return ++good >= 16u;
    }
};

struct pacing {
    std::mutex lock;
    std::condition_variable cv;
    uint32_t gen = 0;
    bool locked = false;
    double nominal = 0.0;
};

struct state {
    std::string title;
    std::string cache_dir;
    std::string icon_path;
    std::mutex lock;
    std::condition_variable cv;
    bool ready = false;
    std::thread::id window_thread;
    std::atomic<uint32_t> fatal_event{ 0 };
    std::once_flag failed_once;
    std::atomic<int> failure{ VK_SUCCESS };
    const char* failed_call = "";
    SDL_Window* window = nullptr;
    std::atomic<uint32_t> pixel_w{ 0 };
    std::atomic<uint32_t> pixel_h{ 0 };
    std::atomic<bool> resized{ false };
    std::atomic<bool> display_changed{ false };
    std::atomic<double> refresh{ 0.0 };
    pacing pace;
    vblank_pll pll;
    uint32_t pll_gen = 0;
    bool suboptimal_rebuild = false;

    vk_device d;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    bool surface_lost = false;
    swapchain sc;
    uint64_t present_id = 0;
    VkSemaphore timeline = VK_NULL_HANDLE;
    uint64_t submitted = 0;
    vk::renderer r;
    vk::smaa smaa;
    vk::rcas rcas;
    vk::trophy_toast toast;
    vk::prepare_screen screen;
    std::atomic<bool> screen_shown{ false };
    uint32_t prompt_event_type = 0;
    bool prompt_active = false;
    std::vector<SDL_Gamepad*> prompt_pads;

    slot slots[k_slots];
    std::atomic<uint64_t> fit{ 0 };
    std::mutex queue_lock;
    std::condition_variable queue_cv;
    int queued = -1;
    int latest = -1;
    bool latest_new = false;
    int shown = -1;
    uint64_t tick = 0;

    VkSemaphore present_timeline = VK_NULL_HANDLE;
    std::atomic<uint64_t> presented{ 0 };
    present_frame frames[k_present_frames];
    uint32_t frame_index = 0;
    std::atomic<uint32_t> frame_rate{ 0 };
    std::atomic<bool> replan{ true };
    std::atomic<bool> free_flips{ false };
    std::atomic<rsx_vk_display> display{ RSX_VK_BORDERLESS };
    rsx_vk_display last_fullscreen = RSX_VK_BORDERLESS;
    std::atomic<void (*)(rsx_vk_display)> display_listener{ nullptr };
    std::atomic<uint32_t> display_event{ 0 };
    std::atomic<uint32_t> resize_event{ 0 };
    std::atomic<u32> want_win_w{ 0 };
    std::atomic<u32> want_win_h{ 0 };
    std::atomic<void (*)(u32, u32)> resize_listener{ nullptr };
    std::atomic<uint64_t> scale{ (3ull << 48) | (1ull << 32) | (3ull << 16) | 1u };
    std::atomic<rsx_vk_aa> aa{ RSX_VK_AA_SMAA };
    std::atomic<float> sharpness{ 0.f };
    std::atomic<int> upscale{ RSX_VK_UPSCALE_OFF };
    std::atomic<int> upscale_active{ RSX_VK_UPSCALE_OFF };
    std::atomic<bool> upscale_next{ false };
    std::mutex modes_lock;
    std::vector<rsx_vk_mode> modes;
    rsx_vk_mode desktop_mode{};
    std::atomic<void (*)()> modes_listener{ nullptr };
    std::mutex mouse_lock;
    float mouse_dx = 0.f, mouse_dy = 0.f, mouse_travel = 0.f;
    int mouse_wheel = 0;
};

state g;

bool stats_on()
{
    static const bool on = [] { const char* e = std::getenv("PS3_VK_STATS"); return e && *e && *e != '0'; }();
    return on;
}

double since_start()
{
    static const int64_t t0 = now_ns();
    return (double)(now_ns() - t0) / 1e9;
}

void mark(const char* what)
{
    if (stats_on()) std::fprintf(stderr, "[vk] %.3f s %s\n", since_start(), what);
}

[[noreturn]] void fail_exit()
{
    const VkResult r = (VkResult)g.failure.load(std::memory_order_acquire);
    const char* reason = r == VK_ERROR_DEVICE_LOST           ? "The graphics driver stopped responding."
                         : r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? "The graphics card ran out of video memory."
                         : r == VK_ERROR_OUT_OF_HOST_MEMORY   ? "The graphics driver ran out of system memory."
                                                              : "The graphics driver reported an unrecoverable error.";
    char text[1024];
    std::snprintf(text, sizeof text,
                  "%s\n\n%s returned %d.\nGPU: %s\nDriver: %s %s\n\nThe game will now close. If this keeps happening, update the graphics driver.",
                  reason, g.failed_call, (int)r, g.d.props.deviceName, g.d.driver.driverName, g.d.driver.driverInfo);
    SDL_SetWindowRelativeMouseMode(g.window, false);
    SDL_ShowCursor();
    SDL_SetWindowFullscreen(g.window, false);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, g.title.c_str(), text, g.window);
    ps3_process_exit(EXIT_FAILURE);
}

[[noreturn]] void start_failed()
{
    const std::string reason = !g.d.unsupported.empty() ? g.d.unsupported
                               : !g.window             ? "The game window could not be created: " + std::string(SDL_GetError()) + "\n"
                                                       : "The graphics driver could not start Vulkan.\n";
    std::fprintf(stderr, "[vk] renderer cannot start: %s", reason.c_str());
    const std::string text = "Vajra cannot start its renderer.\n\n" + reason +
                             "\nIt needs a graphics card and driver with Vulkan 1.3. Updating the graphics driver from NVIDIA, AMD or Intel usually fixes this.";
    if (g.window) {
        SDL_SetWindowFullscreen(g.window, false);
        SDL_ShowCursor();
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, g.title.c_str(), text.c_str(), g.window);
    ps3_process_exit(k_exit_no_renderer);
}

void device_failed(VkResult result, const char* call)
{
    std::call_once(g.failed_once, [&] {
        g.failed_call = call;
        g.failure.store(result, std::memory_order_release);
    });
    if (std::this_thread::get_id() == g.window_thread) fail_exit();
    SDL_Event e{};
    e.type = g.fatal_event;
    SDL_PushEvent(&e);
}

void read_refresh()
{
    const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g.window));
    const double hz = !m ? 0.0
                      : m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0 ? (double)m->refresh_rate_numerator / m->refresh_rate_denominator
                                                                                        : (double)m->refresh_rate;
    if (g.refresh.exchange(hz) == hz) return;
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        g.replan = true;
    }
    g.queue_cv.notify_one();
}

void display_moved()
{
    read_refresh();
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        g.display_changed = true;
        g.resized = true;
    }
    g.queue_cv.notify_one();
}

void pace_sample(vblank_pll& pll, uint32_t& seen, uint64_t t)
{
    std::lock_guard<std::mutex> hold(g.pace.lock);
    if (!g.pace.locked) return;
    if (seen != g.pace.gen) {
        seen = g.pace.gen;
        pll.reset(g.pace.nominal);
    }
    if (pll.sample((double)t)) rsx_core_set_frame_limit((u64)std::llround(pll.period), (u64)std::llround(pll.anchor));
}

vk::ratio clamp_scale(uint32_t num, uint32_t den)
{
    const vk::ratio r = vk::ratio::of(num, den), top{ 12, 1 };
    return r > top ? top : vk::ratio{} > r ? vk::ratio{} : r;
}

vk::scale2d resolution_scale()
{
    const uint64_t v = g.scale.load(std::memory_order_relaxed);
    return { clamp_scale((uint32_t)(v >> 48), (uint32_t)(v >> 32) & 0xFFFFu),
             clamp_scale((uint32_t)(v >> 16) & 0xFFFFu, (uint32_t)v & 0xFFFFu) };
}

vk::ratio clamp_render_scale(uint32_t num, uint32_t den)
{
    const vk::ratio r = vk::ratio::of(num, den), top{ 12, 1 }, bot{ 1, 4 };
    return r > top ? top : bot > r ? bot : r;
}

int supported_upscale(int mode)
{
    return (g.r.upscaler_caps() & rsx_vk_upscaler_cap(rsx_vk_mode_upscaler(mode))) ? mode : RSX_VK_UPSCALE_OFF;
}

void compute_scales(vk::scale2d& disp, vk::scale2d& rend, int mode)
{
    disp = resolution_scale();
    if (mode == RSX_VK_UPSCALE_OFF) {
        rend = disp;
        return;
    }
    const u32 dw = disp.x.edge(1280u), dh = disp.y.edge(720u);
    u32 rw = dw, rh = dh;
    g.r.upscale_render_size(dw, dh, mode, rw, rh);
    rend = { clamp_render_scale(rw, 1280u), clamp_render_scale(rh, 720u) };
}

int ready_upscale(vk::scale2d& disp, vk::scale2d& rend)
{
    const int want = supported_upscale(g.upscale.load(std::memory_order_relaxed));
    compute_scales(disp, rend, want);
    if (g.r.upscaler_ready(want, disp.x.edge(1280u), disp.y.edge(720u))) return want;
    rend = disp;
    return RSX_VK_UPSCALE_OFF;
}

void read_modes()
{
    const SDL_DisplayID display = SDL_GetDisplayForWindow(g.window);
    rsx_vk_mode desk{};
    if (const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(display))
        desk = { (u32)std::lround(dm->w * dm->pixel_density), (u32)std::lround(dm->h * dm->pixel_density), dm->refresh_rate };
    int n = 0;
    SDL_DisplayMode** list = SDL_GetFullscreenDisplayModes(display, &n);
    std::vector<rsx_vk_mode> modes;
    modes.reserve((size_t)n);
    for (int i = 0; i < n; i++)
        modes.push_back({ (u32)std::lround(list[i]->w * list[i]->pixel_density), (u32)std::lround(list[i]->h * list[i]->pixel_density), list[i]->refresh_rate });
    SDL_free(list);
    {
        std::lock_guard<std::mutex> hold(g.modes_lock);
        const bool same_desk = desk.width == g.desktop_mode.width && desk.height == g.desktop_mode.height && desk.refresh == g.desktop_mode.refresh;
        if (same_desk && modes.size() == g.modes.size() && std::equal(modes.begin(), modes.end(), g.modes.begin(), [](const rsx_vk_mode& a, const rsx_vk_mode& b) {
                return a.width == b.width && a.height == b.height && a.refresh == b.refresh;
            }))
            return;
        g.desktop_mode = desk;
        g.modes = std::move(modes);
    }
    if (const auto listener = g.modes_listener.load()) listener();
}

void report_scale()
{
    const vk::scale2d& s = g.r.resolution_scale;
    std::fprintf(stderr, "[vk] resolution %ux%u for a 1280x720 frame (scale %u/%u x %u/%u)\n",
                 s.x.edge(1280), s.y.edge(720), s.x.num, s.x.den, s.y.num, s.y.den);
}

bool exclusive_mode(SDL_DisplayMode& out)
{
    const SDL_DisplayID display = SDL_GetDisplayForWindow(g.window);
    const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display);
    if (!desktop) return false;
    out = *desktop;
    int n = 0;
    SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &n);
    for (int i = 0; i < n; i++)
        if (modes[i]->w == out.w && modes[i]->h == out.h && modes[i]->pixel_density == out.pixel_density && modes[i]->refresh_rate > out.refresh_rate)
            out = *modes[i];
    SDL_free(modes);
    return true;
}

void apply_display()
{
    const rsx_vk_display display = g.display;
    if (display == RSX_VK_WINDOWED) {
        SDL_SetWindowFullscreen(g.window, false);
        return;
    }
    g.last_fullscreen = display;
    SDL_DisplayMode exclusive;
    SDL_SetWindowFullscreenMode(g.window, display == RSX_VK_FULLSCREEN && exclusive_mode(exclusive) ? &exclusive : nullptr);
    SDL_SetWindowFullscreen(g.window, true);
}

bool is_present_format(VkFormat f) { return vk::format_index(vk::k_present_formats, f) >= 0; }

bool ten_bit(VkFormat f)
{
    return f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
}

bool is_smaa_source_format(VkFormat f) { return vk::format_index(vk::k_post_formats, f) >= 0; }

bool format_supports_present(VkFormat f)
{
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g.d.gpu, f, &fp);
    constexpr VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                          VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (fp.optimalTilingFeatures & need) == need;
}

VkSurfaceFormatKHR pick_format()
{
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.d.gpu, g.surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> list(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.d.gpu, g.surface, &n, list.data());
    for (VkFormat want : vk::k_present_formats) {
        if (ten_bit(want) && !format_supports_present(want)) continue;
        for (const VkSurfaceFormatKHR& f : list)
            if (f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return f;
    }
    if (list.empty() || list[0].format == VK_FORMAT_UNDEFINED) return { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    return list[0];
}

bool uncapped() { return g.free_flips && !g.frame_rate.load(); }

VkPresentModeKHR pick_mode()
{
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.d.gpu, g.surface, &n, nullptr);
    std::vector<VkPresentModeKHR> list(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.d.gpu, g.surface, &n, list.data());
    auto has = [&](VkPresentModeKHR m) { return std::find(list.begin(), list.end(), m) != list.end(); };
    if (!g.free_flips || g.screen_shown) return VK_PRESENT_MODE_FIFO_KHR;
    if (uncapped() && has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    const bool latest = g.d.caps.fifo_latest_ready && has(VK_PRESENT_MODE_FIFO_LATEST_READY_KHR);
    if (g.pace.locked && latest) return VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
    if (has(VK_PRESENT_MODE_MAILBOX_KHR)) return VK_PRESENT_MODE_MAILBOX_KHR;
    return latest ? VK_PRESENT_MODE_FIFO_LATEST_READY_KHR : VK_PRESENT_MODE_FIFO_KHR;
}

void bound_images(const VkSurfaceCapabilitiesKHR& caps, uint32_t& min_images, uint32_t& max_images)
{
    min_images = std::max(min_images, caps.minImageCount);
    if (caps.maxImageCount) max_images = max_images ? std::min(max_images, caps.maxImageCount) : caps.maxImageCount;
}

std::vector<VkPresentModeKHR> switchable_modes(VkPresentModeKHR mode, uint32_t& min_images, uint32_t& max_images)
{
    VkSurfacePresentModeKHR pm{ VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR, nullptr, mode };
    const VkPhysicalDeviceSurfaceInfo2KHR si{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &pm, g.surface };
    VkSurfacePresentModeCompatibilityKHR compat{ VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR };
    VkSurfaceCapabilities2KHR caps{ VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &compat };
    std::vector<VkPresentModeKHR> all;
    if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(g.d.gpu, &si, &caps) == VK_SUCCESS) {
        all.resize(compat.presentModeCount);
        compat.pPresentModes = all.data();
        if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(g.d.gpu, &si, &caps) != VK_SUCCESS) compat.presentModeCount = 0;
        all.resize(compat.presentModeCount);
    }
    std::vector<VkPresentModeKHR> out{ mode };
    for (VkPresentModeKHR m : all) {
        const bool used = m == VK_PRESENT_MODE_IMMEDIATE_KHR || m == VK_PRESENT_MODE_MAILBOX_KHR || m == VK_PRESENT_MODE_FIFO_KHR ||
                          (m == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR && g.d.caps.fifo_latest_ready);
        if (!used || m == mode) continue;
        pm.presentMode = m;
        VkSurfaceCapabilities2KHR mc{ VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR };
        if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(g.d.gpu, &si, &mc) != VK_SUCCESS) continue;
        bound_images(mc.surfaceCapabilities, min_images, max_images);
        out.push_back(m);
    }
    return out;
}

void apply_plan()
{
    const double hz = g.refresh.load();
    const bool flips = g.free_flips;
    const uint32_t cap = flips ? g.frame_rate.load() : 30u;
    const bool locked = flips && cap && hz > 0.0 && std::fabs((double)cap - hz) <= hz * 0.005;
    {
        std::lock_guard<std::mutex> hold(g.pace.lock);
        g.pace.gen++;
        g.pace.locked = locked;
        g.pace.nominal = locked ? 1e9 / hz : 0.0;
        rsx_core_set_frame_limit(flips && cap ? (u64)std::llround(1e9 / (locked ? hz : (double)cap)) : 0u, 0u);
    }
    g.pace.cv.notify_all();
    const VkPresentModeKHR mode = pick_mode();
    if (std::find(g.sc.modes.begin(), g.sc.modes.end(), mode) != g.sc.modes.end()) g.sc.mode = mode;
    else if (mode != g.sc.mode) g.resized = true;
    std::fprintf(stderr, "[vk] %.3f Hz display, %u fps cap: %s, %s\n", hz, cap,
                 mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : mode == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR ? "fifo latest ready" : "fifo",
                 !flips ? "59.94 Hz console clock" : !cap ? "uncapped" : locked ? "locked to vblank" : "timer limited");
}

void fence_wait(present_frame& f)
{
    if (!std::exchange(f.fenced, false)) return;
    vk_must(g.d, vkWaitForFences(g.d.dev, 1, &f.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    vk_must(g.d, vkResetFences(g.d.dev, 1, &f.fence), "vkResetFences");
}

void swapchain_destroy(VkSwapchainKHR handle)
{
    if (!handle) return;
    if (g.d.caps.swapchain_maintenance1) {
        for (present_frame& f : g.frames) fence_wait(f);
    } else {
        VkResult r;
        {
            std::lock_guard<std::mutex> hold(g.d.queue_lock);
            r = vkQueueWaitIdle(g.d.queue);
        }
        vk_must(g.d, r, "vkQueueWaitIdle");
    }
    for (VkImageView v : g.sc.views)
        if (v) vkDestroyImageView(g.d.dev, v, nullptr);
    g.sc.views.clear();
    vkDestroySwapchainKHR(g.d.dev, handle, nullptr);
}

VkExtent2D surface_extent(const VkSurfaceCapabilitiesKHR& caps)
{
    if (caps.currentExtent.width != UINT32_MAX) return caps.currentExtent;
    return { std::clamp(g.pixel_w.load(), caps.minImageExtent.width, caps.maxImageExtent.width),
             std::clamp(g.pixel_h.load(), caps.minImageExtent.height, caps.maxImageExtent.height) };
}

VkResult swapchain_build()
{
    g.fit.store(0, std::memory_order_release);
    g.sc.extent = { 0, 0 };
    if (g.sc.format.format == VK_FORMAT_UNDEFINED) {
        g.sc.format = pick_format();
        std::fprintf(stderr, "[vk] swapchain format %d (%s sRGB)\n", (int)g.sc.format.format, ten_bit(g.sc.format.format) ? "10-bit" : "8-bit");
    }
    g.sc.mode = pick_mode();
    uint32_t min_images = 0, max_images = 0;
    g.sc.modes.clear();
    if (g.d.caps.swapchain_maintenance1) g.sc.modes = switchable_modes(g.sc.mode, min_images, max_images);
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.d.gpu, g.surface, &caps);
    if (r != VK_SUCCESS) return r;
    const VkExtent2D extent = surface_extent(caps);
    if (!extent.width || !extent.height) return VK_SUCCESS;
    bound_images(caps, min_images, max_images);
    uint32_t count = std::max(min_images + 1u, 3u);
    if (max_images) count = std::min(count, max_images);
    VkSwapchainPresentModesCreateInfoKHR modes{ VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR, nullptr, (uint32_t)g.sc.modes.size(), g.sc.modes.data() };
    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, g.sc.modes.empty() ? nullptr : &modes };
    ci.surface = g.surface;
    ci.minImageCount = count;
    ci.imageFormat = g.sc.format.format;
    ci.imageColorSpace = g.sc.format.colorSpace;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) & caps.supportedUsageFlags;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
        : VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & (0u - caps.supportedCompositeAlpha));
    ci.presentMode = g.sc.mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = g.sc.handle;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(g.d.dev, &ci, nullptr, &made);
    if (r != VK_SUCCESS && ten_bit(g.sc.format.format)) {
        g.sc.format = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        ci.imageFormat = g.sc.format.format;
        ci.imageColorSpace = g.sc.format.colorSpace;
        ci.oldSwapchain = VK_NULL_HANDLE;
        std::fprintf(stderr, "[vk] 10-bit swapchain rejected (%d), falling back to 8-bit sRGB\n", (int)r);
        r = vkCreateSwapchainKHR(g.d.dev, &ci, nullptr, &made);
    }
    swapchain_destroy(std::exchange(g.sc.handle, made));
    g.sc.presented = g.sc.waited = 0;
    g.sc.suboptimal = false;
    g.sc.after_suboptimal = std::exchange(g.suboptimal_rebuild, false);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0;
    r = vkGetSwapchainImagesKHR(g.d.dev, made, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    g.sc.images.resize(n);
    r = vkGetSwapchainImagesKHR(g.d.dev, made, &n, g.sc.images.data());
    if (r != VK_SUCCESS) return r;
    g.sc.views.assign(n, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < n; i++) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = g.sc.images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = g.sc.format.format;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        r = vkCreateImageView(g.d.dev, &vi, nullptr, &g.sc.views[i]);
        if (r != VK_SUCCESS) return r;
    }
    while (g.sc.ready.size() < n) {
        VkSemaphoreCreateInfo si{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkSemaphore s;
        r = vkCreateSemaphore(g.d.dev, &si, nullptr, &s);
        if (r != VK_SUCCESS) return r;
        g.sc.ready.push_back(s);
    }
    g.sc.extent = extent;
    const VkFormat f = g.sc.format.format;
    if (is_present_format(f))
        g.fit.store((uint64_t)extent.width << 40 | (uint64_t)extent.height << 20 | (uint64_t)f, std::memory_order_release);
    return VK_SUCCESS;
}

bool timeline_create(VkSemaphore& out)
{
    VkSemaphoreTypeCreateInfo ti{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo ci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti };
    VK_TRY(vkCreateSemaphore(g.d.dev, &ci, nullptr, &out));
    return true;
}

void timeline_wait(VkSemaphore s, uint64_t value)
{
    if (value) vk_wait(g.d, s, value);
}

bool presenter_build()
{
    if (!timeline_create(g.timeline) || !timeline_create(g.present_timeline)) return false;
    for (present_frame& f : g.frames) {
        VkCommandPoolCreateInfo pi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = g.d.family;
        VK_TRY(vkCreateCommandPool(g.d.dev, &pi, nullptr, &f.pool));
        VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = f.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VK_TRY(vkAllocateCommandBuffers(g.d.dev, &ai, &f.cmd));
        VkSemaphoreCreateInfo si{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VK_TRY(vkCreateSemaphore(g.d.dev, &si, nullptr, &f.acquired));
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (g.d.caps.swapchain_maintenance1) VK_TRY(vkCreateFence(g.d.dev, &fi, nullptr, &f.fence));
    }
    g.r.display_scale = resolution_scale();
    g.r.resolution_scale = g.r.display_scale;
    g.r.stats.timed = stats_on();
    if (!g.r.open(g.d, g.timeline, &g.submitted, g.cache_dir.c_str())) return false;
    {
        vk::scale2d disp, rend;
        const int mode = ready_upscale(disp, rend);
        g.r.display_scale = disp;
        g.r.resolution_scale = rend;
        g.r.upscale_mode = mode;
        g.upscale_active.store(mode, std::memory_order_relaxed);
    }
    report_scale();
    g.smaa.create(g.d);
    g.rcas.create(g.d);
    g.toast.create(g.d);
    g.screen.create(g.d, [] {
        const bool shown = g.screen.active();
        {
            std::lock_guard<std::mutex> hold(g.queue_lock);
            if (g.screen_shown.exchange(shown) != shown) g.replan = true;
        }
        g.queue_cv.notify_one();
    });
    return true;
}

VkSurfaceKHR create_surface()
{
    const SDL_PropertiesID props = SDL_GetWindowProperties(g.window);
    VkSurfaceKHR made = VK_NULL_HANDLE;
#ifdef _WIN32
    VkWin32SurfaceCreateInfoKHR ci{ VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    ci.hinstance = static_cast<HINSTANCE>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr));
    ci.hwnd = static_cast<HWND>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    auto make = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(vkGetInstanceProcAddr(g.d.instance, "vkCreateWin32SurfaceKHR"));
    return ci.hwnd && make && make(g.d.instance, &ci, nullptr, &made) == VK_SUCCESS ? made : VK_NULL_HANDLE;
#else
    if (void* display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) {
        VkWaylandSurfaceCreateInfoKHR ci{ VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR };
        ci.display = static_cast<wl_display*>(display);
        ci.surface = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
        auto make = reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(vkGetInstanceProcAddr(g.d.instance, "vkCreateWaylandSurfaceKHR"));
        return ci.surface && make && make(g.d.instance, &ci, nullptr, &made) == VK_SUCCESS ? made : VK_NULL_HANDLE;
    }
    VkXlibSurfaceCreateInfoKHR ci{ VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR };
    ci.dpy = static_cast<Display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    ci.window = (Window)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    auto make = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(vkGetInstanceProcAddr(g.d.instance, "vkCreateXlibSurfaceKHR"));
    return ci.dpy && make && make(g.d.instance, &ci, nullptr, &made) == VK_SUCCESS ? made : VK_NULL_HANDLE;
#endif
}

VkResult surface_rebuild()
{
    swapchain_destroy(std::exchange(g.sc.handle, VK_NULL_HANDLE));
    g.sc.extent = { 0, 0 };
    g.fit.store(0, std::memory_order_release);
    const VkSurfaceKHR made = create_surface();
    if (!made) return VK_ERROR_SURFACE_LOST_KHR;
    vkDestroySurfaceKHR(g.d.instance, std::exchange(g.surface, made), nullptr);
    g.sc.format.format = VK_FORMAT_UNDEFINED;
    g.surface_lost = false;
    VkBool32 supported = VK_FALSE;
    const VkResult r = vkGetPhysicalDeviceSurfaceSupportKHR(g.d.gpu, g.d.family, g.surface, &supported);
    return r != VK_SUCCESS ? r : supported ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
}

VkResult swapchain_rebuild()
{
    VkResult r = g.surface_lost ? surface_rebuild() : VK_SUCCESS;
    if (r == VK_SUCCESS) r = swapchain_build();
    if (r == VK_ERROR_SURFACE_LOST_KHR) g.surface_lost = true;
    else if (r == VK_ERROR_DEVICE_LOST) vk_fatal(g.d, r, "vkCreateSwapchainKHR");
    return r;
}

void swapchain_failed(VkResult r, const char* call)
{
    if (r == VK_ERROR_SURFACE_LOST_KHR) g.surface_lost = true;
    else if (r != VK_ERROR_OUT_OF_DATE_KHR) vk_fatal(g.d, r, call);
    g.resized = true;
}

VkImageMemoryBarrier2 to_transfer_dst(VkImage image, VkPipelineStageFlags2 src_stage, VkPipelineStageFlags2 dst_stage)
{
    VkImageMemoryBarrier2 b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    b.srcStageMask = src_stage;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    return b;
}

void barrier_one(VkCommandBuffer cmd, const VkImageMemoryBarrier2& b)
{
    VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
}

void blit_fitted(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, VkImage dst, VkExtent2D out)
{
    const float scale = std::min((float)out.width / (float)sw, (float)out.height / (float)sh);
    const int32_t dw = std::max(1, (int32_t)std::lround((float)sw * scale));
    const int32_t dh = std::max(1, (int32_t)std::lround((float)sh * scale));
    const int32_t x0 = ((int32_t)out.width - dw) / 2, y0 = ((int32_t)out.height - dh) / 2;
    if (dw != (int32_t)out.width || dh != (int32_t)out.height) {
        const VkClearColorValue black{};
        const VkImageSubresourceRange whole{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
        VkImageMemoryBarrier2 b = to_transfer_dst(dst, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier_one(cmd, b);
    }
    VkImageBlit region{};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffsets[1] = { (int32_t)sw, (int32_t)sh, 1 };
    region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.dstOffsets[0] = { x0, y0, 0 };
    region.dstOffsets[1] = { x0 + dw, y0 + dh, 1 };
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
}

void record_present(VkCommandBuffer cmd, const slot& s, VkImage target, VkImageView target_view)
{
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_must(g.d, vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    VkImageMemoryBarrier2 b = to_transfer_dst(target, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
    barrier_one(cmd, b);
    const VkExtent2D out = g.sc.extent;
    if (s.fitted && s.width == out.width && s.height == out.height && s.format == g.sc.format.format) {
        VkImageCopy region{};
        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.extent = { out.width, out.height, 1 };
        vkCmdCopyImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        blit_fitted(cmd, s.image, s.width, s.height, target, out);
    }
    if (!g.toast.record(cmd, target, target_view, out, g.sc.format.format)) {
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier_one(cmd, b);
    }
    vk_must(g.d, vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
}

void record_screen(VkCommandBuffer cmd, VkImage target, VkImageView target_view)
{
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_must(g.d, vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    if (!g.screen.record(cmd, target, target_view, g.sc.extent, g.sc.format.format)) {
        VkImageMemoryBarrier2 b = to_transfer_dst(target, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
        barrier_one(cmd, b);
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier_one(cmd, b);
    }
    vk_must(g.d, vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
}

bool swapchain_extent_changed()
{
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.d.gpu, g.surface, &caps) != VK_SUCCESS) return true;
    const VkExtent2D extent = surface_extent(caps);
    return extent.width != g.sc.extent.width || extent.height != g.sc.extent.height;
}

void note_suboptimal()
{
    if (std::exchange(g.sc.suboptimal, true)) return;
    if (g.sc.after_suboptimal && !swapchain_extent_changed()) return;
    g.suboptimal_rebuild = true;
    g.resized = true;
}

void await_present()
{
    const bool fifo = g.sc.mode == VK_PRESENT_MODE_FIFO_KHR;
    if (!g.d.caps.present_wait || !g.sc.handle || g.sc.presented <= g.sc.waited || !(fifo || g.pace.locked)) return;
    g.sc.waited = g.sc.presented;
    const uint64_t start = rsx_core_clock_ns();
    const VkResult w = vkWaitForPresentKHR(g.d.dev, g.sc.handle, g.sc.presented, fifo ? 100000000ull : (uint64_t)g.pace.nominal);
    if (w < VK_SUCCESS) swapchain_failed(w, "vkWaitForPresentKHR");
    const uint64_t done = rsx_core_clock_ns();
    if (w >= VK_SUCCESS && w != VK_TIMEOUT && done - start > 100000u) pace_sample(g.pll, g.pll_gen, done);
}

bool present_image(slot* s)
{
    if (!g.sc.handle || !g.sc.extent.width || !g.sc.extent.height) return false;
    present_frame& f = g.frames[g.frame_index];
    timeline_wait(g.present_timeline, f.done);
    fence_wait(f);
    uint32_t index = 0;
    const VkResult a = vkAcquireNextImageKHR(g.d.dev, g.sc.handle, 100000000ull, f.acquired, VK_NULL_HANDLE, &index);
    if (a != VK_SUCCESS && a != VK_SUBOPTIMAL_KHR) {
        if (a != VK_TIMEOUT && a != VK_NOT_READY) swapchain_failed(a, "vkAcquireNextImageKHR");
        return false;
    }
    if (a == VK_SUBOPTIMAL_KHR) note_suboptimal();
    vk_must(g.d, vkResetCommandPool(g.d.dev, f.pool, 0), "vkResetCommandPool");
    if (s) record_present(f.cmd, *s, g.sc.images[index], g.sc.views[index]);
    else record_screen(f.cmd, g.sc.images[index], g.sc.views[index]);

    const uint64_t value = g.presented.load() + 1u;
    VkSemaphoreSubmitInfo waits[2] = { { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO }, { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO } };
    waits[0].semaphore = f.acquired;
    waits[0].stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    waits[1].semaphore = g.timeline;
    waits[1].value = s ? s->rendered : 0u;
    waits[1].stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkSemaphoreSubmitInfo signals[2] = { { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO }, { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO } };
    signals[0].semaphore = g.sc.ready[index];
    signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signals[1].semaphore = g.present_timeline;
    signals[1].value = value;
    signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
    cb.commandBuffer = f.cmd;
    VkSubmitInfo2 si{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
    si.waitSemaphoreInfoCount = s ? 2u : 1u;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    si.signalSemaphoreInfoCount = 2;
    si.pSignalSemaphoreInfos = signals;

    const uint64_t id = ++g.present_id;
    const VkSwapchainPresentFenceInfoKHR fence{ VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR, nullptr, 1, &f.fence };
    const VkSwapchainPresentModeInfoKHR mode{ VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR, &fence, 1, &g.sc.mode };
    const void* const maintenance = g.d.caps.swapchain_maintenance1 ? &mode : nullptr;
    const VkPresentIdKHR present_id{ VK_STRUCTURE_TYPE_PRESENT_ID_KHR, maintenance, 1, &id };
    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, g.d.caps.present_wait ? &present_id : maintenance };
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g.sc.ready[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.sc.handle;
    pi.pImageIndices = &index;
    vk_submit(g.d, si);
    VkResult r;
    {
        std::lock_guard<std::mutex> hold(g.d.queue_lock);
        r = vkQueuePresentKHR(g.d.queue, &pi);
    }
    f.fenced = g.d.caps.swapchain_maintenance1;
    g.sc.presented = id;
    {
        static int64_t last, lo = INT64_MAX, hi, sum, sq;
        static uint32_t n;
        const int64_t now = now_ns();
        if (last && stats_on()) {
            const int64_t d = now - last;
            lo = std::min(lo, d);
            hi = std::max(hi, d);
            sum += d;
            sq += (d / 1000) * (d / 1000);
            static int64_t seq[120];
            static uint32_t sn, dumped;
            if (dumped < 2 && n >= 300) {
                seq[sn++] = d;
                if (sn == 120) {
                    std::string line = "[vk] intervals:";
                    for (uint32_t k = 0; k < 120; k++) line += " " + std::to_string((int)(seq[k] / 100000) / 10.0).substr(0, 4);
                    std::fprintf(stderr, "%s\n", line.c_str());
                    sn = 0;
                    dumped++;
                }
            }
            if (++n == 600) {
                const double mean = (double)sum / n / 1e6, var = (double)sq / n / 1e6 - mean * mean;
                std::fprintf(stderr, "[vk] present interval mean %.3f ms, sd %.3f, min %.3f, max %.3f\n", mean, std::sqrt(std::max(var, 0.0)),
                             lo / 1e6, hi / 1e6);
                n = 0;
                lo = INT64_MAX;
                hi = sum = sq = 0;
            }
        }
        last = now;
    }
    g.presented = value;
    f.done = value;
    if (s) s->released.store(value, std::memory_order_release);
    g.frame_index = (g.frame_index + 1u) % k_present_frames;
    if (r == VK_SUBOPTIMAL_KHR) note_suboptimal();
    else if (r != VK_SUCCESS) swapchain_failed(r, "vkQueuePresentKHR");

    static bool first = true;
    if (first) {
        first = false;
        mark("first present");
    }
    return true;
}

void present_main()
{
    ps3_thread_name("vk present");
    uint64_t seen = 0;
    bool stale = true, rebuilt = false, screen_resources = false;
    uint32_t failures = 0;
    std::chrono::steady_clock::time_point retry{};
    for (;;) {
        await_present();
        uint64_t tick;
        {
            std::unique_lock<std::mutex> hold(g.queue_lock);
            const auto woken = [&] { return g.tick != seen || g.resized.load() || g.display_changed.load() || g.replan.load() || g.screen.needs_frame(); };
            if (stale) g.queue_cv.wait_until(hold, retry, woken);
            else g.queue_cv.wait(hold, woken);
            tick = g.tick;
        }
        if (g.display_changed.exchange(false)) {
            g.sc.format.format = VK_FORMAT_UNDEFINED;
            g.replan = true;
        }
        if (g.replan.exchange(false)) apply_plan();
        if (g.resized.exchange(false)) {
            stale = true;
            retry = {};
        }
        if (stale && std::chrono::steady_clock::now() >= retry) {
            const VkResult r = swapchain_rebuild();
            stale = r != VK_SUCCESS;
            if (!stale) {
                failures = 0;
                rebuilt = true;
                mark("swapchain");
            } else {
                if (!failures) std::fprintf(stderr, "[vk] swapchain creation failed: %d, retrying\n", (int)r);
                retry = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(16u << std::min(failures, 6u), 1000u));
                failures++;
            }
        }
        if (g.screen.active()) {
            if (!stale && (rebuilt || g.screen.needs_frame()) && present_image(nullptr)) {
                rebuilt = false;
                screen_resources = true;
            }
            continue;
        }
        if (screen_resources) {
            timeline_wait(g.present_timeline, g.presented.load());
            g.screen.release_resources();
            screen_resources = false;
        }
        if (tick == seen && !rebuilt) continue;
        seen = tick;
        int pick = -1;
        {
            std::lock_guard<std::mutex> hold(g.queue_lock);
            if (g.latest_new) {
                g.shown = g.latest;
                g.latest_new = false;
                pick = g.shown;
            } else if (rebuilt) {
                pick = g.shown;
            }
        }
        if (pick < 0) continue;
        rebuilt = false;
        present_image(&g.slots[pick]);
    }
}

void vk_vblank(void*, u64 count)
{
    if (g.free_flips) return;
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        g.tick = count;
        if (g.queued >= 0) {
            g.latest = g.queued;
            g.latest_new = true;
            g.queued = -1;
        }
    }
    g.queue_cv.notify_one();
}
bool slot_reserve(slot& s, uint32_t w, uint32_t h, VkFormat format)
{
    if (s.image && s.width == w && s.height == h && s.format == format) return true;
    timeline_wait(g.present_timeline, g.presented.load());
    timeline_wait(g.timeline, s.rendered);
    if (s.view) vkDestroyImageView(g.d.dev, s.view, nullptr);
    s.view = VK_NULL_HANDLE;
    if (s.image) vmaDestroyImage(g.d.vma, s.image, s.mem);
    s.image = VK_NULL_HANDLE;
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = { w, h, 1 };
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_TRY(vmaCreateImage(g.d.vma, &ii, &ai, &s.image, &s.mem, nullptr));
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = s.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(g.d.dev, &vi, nullptr, &s.view) != VK_SUCCESS) s.view = VK_NULL_HANDLE;
    s.format = format;
    s.width = w;
    s.height = h;
    s.released = 0;
    return true;
}

bool vulkan_open()
{
#ifdef _WIN32
    const char* ext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
#else
    const bool wayland = SDL_GetPointerProperty(SDL_GetWindowProperties(g.window), SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr) != nullptr;
    const char* ext[] = { VK_KHR_SURFACE_EXTENSION_NAME, wayland ? VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME : VK_KHR_XLIB_SURFACE_EXTENSION_NAME };
#endif
    mark("window");
    g.d.fatal = device_failed;
    if (!vk_instance_create(g.d, ext, (uint32_t)std::size(ext), vk::ngx_vulkan_extensions(VK_NULL_HANDLE, VK_NULL_HANDLE, g.cache_dir))) return false;
    mark("instance");
    g.surface = create_surface();
    if (!g.surface) {
        std::fprintf(stderr, "[vk] surface creation failed\n");
        return false;
    }
    if (!vk_device_create(g.d, g.surface, [](VkPhysicalDevice gpu) { return vk::ngx_vulkan_extensions(g.d.instance, gpu, g.cache_dir); }, false)) return false;
    mark("device");
    if (!presenter_build()) return false;
    mark("renderer");
    read_refresh();
    return true;
}

#ifdef _WIN32
struct kmt_open_adapter {
    HDC dc;
    UINT adapter;
    LUID luid;
    UINT source;
};

struct kmt_vblank {
    UINT adapter;
    UINT device;
    UINT source;
};

void vblank_main(HWND hwnd)
{
    ps3_thread_name("vk vblank");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    const auto open = gdi ? reinterpret_cast<LONG(APIENTRY*)(kmt_open_adapter*)>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc")) : nullptr;
    const auto wait = gdi ? reinterpret_cast<LONG(APIENTRY*)(const kmt_vblank*)>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent")) : nullptr;
    const auto close = gdi ? reinterpret_cast<LONG(APIENTRY*)(const UINT*)>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
    if (!open || !wait || !close) return;
    vblank_pll pll;
    uint32_t seen = 0, opened = 0;
    kmt_vblank vb{};
    for (;;) {
        uint32_t gen;
        {
            std::unique_lock<std::mutex> hold(g.pace.lock);
            g.pace.cv.wait(hold, [] { return g.pace.locked; });
            gen = g.pace.gen;
        }
        if (gen != opened) {
            if (vb.adapter) close(&vb.adapter);
            vb = {};
            opened = gen;
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof mi;
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
                if (const HDC dc = CreateDCW(nullptr, mi.szDevice, nullptr, nullptr)) {
                    kmt_open_adapter oa{ dc, 0, {}, 0 };
                    if (open(&oa) == 0) vb = { oa.adapter, 0, oa.source };
                    DeleteDC(dc);
                }
        }
        if (!vb.adapter || wait(&vb) != 0) {
            opened = 0;
            Sleep(100);
            continue;
        }
        pace_sample(pll, seen, rsx_core_clock_ns());
    }
}
#endif

void update_hidden()
{
    const bool hidden = (SDL_GetWindowFlags(g.window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) != 0;
    rsx_core_set_hidden_refresh(hidden ? std::max(1u, (u32)std::lround(g.refresh.load())) : 0u);
}

bool prompt_event(const SDL_Event& e)
{
    using input = vk::prepare_screen::input;
    const float density = SDL_GetWindowPixelDensity(g.window);
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
        if (e.key.key == SDLK_LEFT || e.key.key == SDLK_A) g.screen.handle(input::left);
        else if (e.key.key == SDLK_RIGHT || e.key.key == SDLK_D) g.screen.handle(input::right);
        else if (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER || e.key.key == SDLK_SPACE) g.screen.handle(input::confirm);
        else return false;
        return true;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (SDL_Gamepad* pad = SDL_OpenGamepad(e.gdevice.which)) g.prompt_pads.push_back(pad);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_LEFT) g.screen.handle(input::left);
        else if (e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT) g.screen.handle(input::right);
        else if (e.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) g.screen.handle(input::confirm);
        return true;
    case SDL_EVENT_MOUSE_MOTION:
        g.screen.handle(input::pointer_move, e.motion.x * density, e.motion.y * density);
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (e.button.button == SDL_BUTTON_LEFT) g.screen.handle(input::pointer_press, e.button.x * density, e.button.y * density);
        return true;
    default:
        return false;
    }
}

void prompt_input(bool on)
{
    if (on == g.prompt_active) return;
    g.prompt_active = on;
    if (!on) {
        SDL_HideCursor();
        for (SDL_Gamepad* pad : g.prompt_pads) SDL_CloseGamepad(pad);
        g.prompt_pads.clear();
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return;
    }
    SDL_ShowCursor();
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) return;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++)
            if (SDL_Gamepad* pad = SDL_OpenGamepad(ids[i])) g.prompt_pads.push_back(pad);
        SDL_free(ids);
    }
}

void window_main()
{
    ps3_thread_name("vk window");
    g.window_thread = std::this_thread::get_id();
    bool ok = false;
    since_start();
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        mark("sdl video");
        g.display_event = SDL_RegisterEvents(1);
        g.resize_event = SDL_RegisterEvents(1);
        g.fatal_event = SDL_RegisterEvents(1);
        g.window = SDL_CreateWindow(g.title.c_str(), 1280, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
        if (g.window) {
            if (SDL_Surface* icon = g.icon_path.empty() ? nullptr : SDL_LoadPNG(g.icon_path.c_str())) {
                SDL_SetWindowIcon(g.window, icon);
                SDL_DestroySurface(icon);
            }
            apply_display();
            SDL_HideCursor();
            SDL_ShowWindow(g.window);
            SDL_RaiseWindow(g.window);
            SDL_SyncWindow(g.window);
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(g.window, &w, &h);
            g.pixel_w = (uint32_t)w;
            g.pixel_h = (uint32_t)h;
            if (const auto fn = g.resize_listener.load()) fn((u32)w, (u32)h);
            ok = vulkan_open();
        }
    }
    if (!ok) start_failed();
    g.prompt_event_type = SDL_RegisterEvents(1);
    std::thread(present_main).detach();
#ifdef _WIN32
    if (!g.d.caps.present_wait)
        std::thread(vblank_main, static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(g.window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))).detach();
#endif
    {
        std::lock_guard<std::mutex> hold(g.lock);
        g.ready = true;
    }
    g.cv.notify_all();
    if (ok) read_modes();
    SDL_Event e;
    bool relative = false;
    for (;;) {
        const bool got = SDL_WaitEventTimeout(&e, 50);
        const bool look = (SDL_GetWindowFlags(g.window) & SDL_WINDOW_INPUT_FOCUS) && !pad_menu_active() && !g.prompt_active;
        if (look != relative) {
            relative = look;
            SDL_SetWindowRelativeMouseMode(g.window, look);
            std::lock_guard<std::mutex> hold(g.mouse_lock);
            g.mouse_dx = g.mouse_dy = 0.f;
        }
        if (!got) continue;
        if (e.type == g.prompt_event_type) {
            prompt_input(g.screen.prompting());
            continue;
        }
        if (g.prompt_active && prompt_event(e)) continue;
        if (e.type == SDL_EVENT_MOUSE_MOTION) {
            std::lock_guard<std::mutex> hold(g.mouse_lock);
            g.mouse_travel += std::fabs(e.motion.xrel) + std::fabs(e.motion.yrel);
            if (relative) {
                g.mouse_dx += e.motion.xrel;
                g.mouse_dy += e.motion.yrel;
            }
            continue;
        }
        if (e.type == SDL_EVENT_MOUSE_WHEEL) {
            std::lock_guard<std::mutex> hold(g.mouse_lock);
            g.mouse_wheel += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.integer_y : e.wheel.integer_y;
            continue;
        }
        if (e.type == g.fatal_event) fail_exit();
        if (e.type == g.display_event) {
            apply_display();
            continue;
        }
        if (e.type == g.resize_event) {
            if (g.display == RSX_VK_WINDOWED) {
                const u32 rw = g.want_win_w.load(std::memory_order_relaxed);
                const u32 rh = g.want_win_h.load(std::memory_order_relaxed);
                if (rw && rh) {
                    const SDL_DisplayID disp = SDL_GetDisplayForWindow(g.window);
                    SDL_Rect usable{};
                    int tw = (int)rw, th = (int)rh;
                    if (SDL_GetDisplayUsableBounds(disp, &usable) && usable.w > 0 && usable.h > 0) {
                        const int max_w = std::max(320, usable.w - 32), max_h = std::max(180, usable.h - 48);
                        if (tw > max_w || th > max_h) {
                            const double s = std::min((double)max_w / tw, (double)max_h / th);
                            tw = std::max(320, (int)std::lround(tw * s));
                            th = std::max(180, (int)std::lround(th * s));
                        }
                    }
                    SDL_SetWindowSize(g.window, tw, th);
                    SDL_SetWindowPosition(g.window, SDL_WINDOWPOS_CENTERED_DISPLAY(disp), SDL_WINDOWPOS_CENTERED_DISPLAY(disp));
                }
            }
            continue;
        }
        switch (e.type) {
        case SDL_EVENT_QUIT:
            ps3_process_exit(EXIT_SUCCESS);
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            g.pixel_w = (uint32_t)e.window.data1;
            g.pixel_h = (uint32_t)e.window.data2;
            {
                std::lock_guard<std::mutex> hold(g.queue_lock);
                g.resized = true;
            }
            g.queue_cv.notify_one();
            if (const auto fn = g.resize_listener.load()) fn((u32)e.window.data1, (u32)e.window.data2);
            break;
        case SDL_EVENT_DISPLAY_ADDED:
        case SDL_EVENT_DISPLAY_REMOVED:
        case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
            read_modes();
            read_refresh();
            break;
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            read_modes();
            display_moved();
            break;
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_OCCLUDED:
        case SDL_EVENT_WINDOW_EXPOSED:
            update_hidden();
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            update_hidden();
            if (g.display == RSX_VK_FULLSCREEN) display_moved();
            else read_refresh();
            break;
        case SDL_EVENT_WINDOW_MINIMIZED:
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            update_hidden();
            display_moved();
            break;
        case SDL_EVENT_KEY_DOWN:
            if (e.key.repeat) break;
            if (e.key.key == SDLK_F12) g.r.trace_frames.store(1, std::memory_order_relaxed);
            if (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))) {
                const rsx_vk_display next = g.display == RSX_VK_WINDOWED ? g.last_fullscreen : RSX_VK_WINDOWED;
                g.display = next;
                apply_display();
                if (const auto listener = g.display_listener.load()) listener(next);
            }
            break;
        default:
            break;
        }
    }
}

void vk_open(void*)
{
    std::unique_lock<std::mutex> hold(g.lock);
    g.cv.wait(hold, [] { return g.ready; });
}

std::atomic<int64_t> g_rsx_cpu_ns{ 0 };

int64_t thread_cpu_ns()
{
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
    return (int64_t)((((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) + (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime)) * 100;
#else
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
#endif
}

void vk_methods(void*, u32 reg, u32 inc, const u32* be, u32 count)
{
    g.r.methods(reg, inc, be, count);
}

void vk_flush(void*)
{
    g.r.flush();
}

void vk_reset(void*)
{
    if (stats_on()) g_rsx_cpu_ns.store(thread_cpu_ns(), std::memory_order_relaxed);
    g.r.flip_reset();
    const int prev_mode = g.r.upscale_mode;
    vk::scale2d disp, rend;
    const int mode = ready_upscale(disp, rend);
    g.r.display_scale = disp;
    g.r.upscale_mode = mode;
    g.upscale_active.store(mode, std::memory_order_relaxed);
    if (mode != prev_mode) g.r.release_upscaler(mode);
    if (rend != g.r.resolution_scale || (prev_mode == RSX_VK_UPSCALE_OFF) != (mode == RSX_VK_UPSCALE_OFF)) {
        g.r.rescale(rend);
        report_scale();
    }
    g.upscale_next.store(g.r.next_frame_upscaled(), std::memory_order_release);
}

void vk_sync(void*)
{
    g.r.drain();
}

int vk_report(void*, u32 type, u32 ea)
{
    return g.r.report(type, ea) ? 1 : 0;
}

int vk_defer(void*, const rsx_write* w)
{
    return g.r.defer(*w) ? 1 : 0;
}

void vk_read_back(void*, u32 ea, u32 size)
{
    g.r.read_back(ea, size);
}

void vk_settle(void*, u32 ea, u32 size)
{
    g.r.settle(ea, size);
}

void vk_wrote(void*, u32 ea, u32 size)
{
    g.r.wrote(ea, size);
}

int vk_blit(void*, const rsx_blit* b)
{
    return g.r.blit(*b) ? 1 : 0;
}

void write_bmp(const char* path, const uint8_t* bgra, uint32_t w, uint32_t h)
{
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    const uint32_t bytes = w * h * 4u;
    uint8_t hdr[54] = { 'B', 'M' };
    const uint32_t fields[] = { 54u + bytes, 0, 54, 40, w, (uint32_t)-(int32_t)h };
    std::memcpy(hdr + 2, &fields[0], 4);
    std::memcpy(hdr + 10, &fields[2], 4);
    std::memcpy(hdr + 14, &fields[3], 4);
    std::memcpy(hdr + 18, &fields[4], 4);
    std::memcpy(hdr + 22, &fields[5], 4);
    hdr[26] = 1;
    hdr[28] = 32;
    std::fwrite(hdr, 1, sizeof hdr, f);
    std::fwrite(bgra, 1, bytes, f);
    std::fclose(f);
}

int vk_present(void*, u32, const rsx_display_buffer* db)
{
    const uint32_t w = db->width, h = db->height, pitch = db->pitch;
    static uint32_t last_w, last_h, last_p;
    if (w != last_w || h != last_h || pitch != last_p) {
        last_w = w;
        last_h = h;
        last_p = pitch;
        std::fprintf(stderr, "[vk] display buffer %ux%u pitch %u offset 0x%08X\n", w, h, pitch, db->offset);
    }
    const u32 ea = (w && h && pitch >= w * 4u) ? rsx_address(RSX_DMA_LOCAL, db->offset, pitch * h) : 0u;
    static u64 shown, shown_fit;
    static rsx_vk_aa shown_aa = RSX_VK_AA_OFF;
    static int shown_upscale = RSX_VK_UPSCALE_OFF;
    static vk::scale2d shown_scale;
    static float shown_sharpness;
    const u64 content = ea ? g.r.content(ea, pitch) : 0;
    const uint64_t fit = g.fit.load(std::memory_order_acquire);
    rsx_vk_aa aa_mode = g.aa.load(std::memory_order_relaxed);
    if (aa_mode == RSX_VK_AA_OFF && g.upscale.load(std::memory_order_relaxed) != RSX_VK_UPSCALE_OFF &&
        (g.r.upscale_mode == RSX_VK_UPSCALE_OFF || g.r.last_frame_skipped()))
        aa_mode = RSX_VK_AA_SMAA;
    const int up_mode = g.r.upscale_mode;
    const vk::scale2d cur_scale = g.r.resolution_scale;
    const float sharpness = g.sharpness.load(std::memory_order_relaxed);
    if (!ea || (content && content == shown && fit == shown_fit && aa_mode == shown_aa && up_mode == shown_upscale && cur_scale == shown_scale &&
                sharpness == shown_sharpness)) {
        g.r.flush();
        return 0;
    }

    uint32_t i = 0;
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        while ((int)i == g.shown || (int)i == g.latest || (int)i == g.queued) i++;
    }
    slot& s = g.slots[i];
    timeline_wait(g.present_timeline, s.released.load(std::memory_order_acquire));
    vk::image* src = nullptr;
    vk::scale2d scale;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    g.r.present_source(ea, w, h, pitch, src, scale, cmd);
    shown = content;
    shown_fit = fit;
    shown_aa = aa_mode;
    shown_upscale = up_mode;
    shown_scale = cur_scale;
    shown_sharpness = sharpness;
    const uint32_t sw =std::min(scale.x.edge(w), src ? src->width : 0u), sh = std::min(scale.y.edge(h), src ? src->height : 0u);
    if (!src) {
        g.r.flush();
        return 0;
    }
    static const char* capture = std::getenv("PS3_VK_CAPTURE");
    static uint64_t flips;
    ++flips;
    const char* capture_path = nullptr;
    if (capture && flips == std::strtoull(capture, const_cast<char**>(&capture_path), 10) && *capture_path == ':') capture_path++;
    else capture_path = nullptr;
    const VkExtent2D out{ (uint32_t)(fit >> 40), (uint32_t)(fit >> 20) & 0xFFFFFu };
    const VkFormat out_format = (VkFormat)(fit & 0xFFFFFu);
    const bool fitted = fit && !capture_path && src->width == sw && src->height == sh && is_smaa_source_format(src->format);
    if (!(fitted ? slot_reserve(s, out.width, out.height, out_format) : slot_reserve(s, sw, sh, VK_FORMAT_B8G8R8A8_UNORM))) {
        g.r.flush();
        return 0;
    }
    s.fitted = fitted;
    std::optional<vk::trace_span> span;
    if (g.r.tracing()) {
        if (fitted) span.emplace(g.r, cmd, "present scale %ux%u to %ux%u", sw, sh, out.width, out.height);
        else span.emplace(g.r, cmd, "present copy %ux%u", sw, sh);
    }
    g.smaa.collect(g.r.reached());
    g.rcas.collect(g.r.reached());
    const bool aa_ok = !g.r.last_frame_dispatched() && aa_mode == RSX_VK_AA_SMAA && src->width == sw && src->height == sh && src->view && is_smaa_source_format(src->format);
    if (aa_mode == RSX_VK_AA_OFF || g.r.last_frame_dispatched()) g.smaa.release_targets();
    const bool sharpen = g.r.last_frame_dispatched() && sharpness > 0.f && src->width == sw && src->height == sh && src->view && is_smaa_source_format(src->format);
    if (sharpness <= 0.f || up_mode == RSX_VK_UPSCALE_OFF) g.rcas.release_target();
    const VkExtent2D present_out = fitted ? out : VkExtent2D{ sw, sh };
    const bool same_size_fmt = sw == present_out.width && sh == present_out.height && src->format == s.format;
    const bool want_present_filter = !same_size_fmt && s.view && src->view && src->width == sw && src->height == sh &&
                                     is_smaa_source_format(src->format) && is_present_format(s.format);

    VkImage blit_src = src->handle;
    VkImageView sample_src = VK_NULL_HANDLE;
    bool filtered = false;
    if (aa_ok || sharpen) {
        vk::renderer::barrier(cmd, *src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        const bool direct = same_size_fmt && !want_present_filter && s.view;
        const VkImage direct_img = direct ? s.image : VK_NULL_HANDLE;
        const VkImageView direct_view = direct ? s.view : VK_NULL_HANDLE;
        const vk::smaa::output res = sharpen ? g.rcas.record(cmd, src->view, src->format, sw, sh, sharpness, want_present_filter, g.submitted + 1u, direct_img, direct_view)
                                             : g.smaa.record(cmd, src->view, src->format, sw, sh, want_present_filter, g.submitted + 1u, direct_img, direct_view);
        g.r.invalidate_graphics_state();
        if (res.image) {
            blit_src = res.image;
            sample_src = res.view;
            if (direct && res.image == s.image) filtered = true;
        }
    }
    if (want_present_filter) {
        if (!sample_src) {
            vk::renderer::barrier(cmd, *src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            sample_src = src->view;
        }
        filtered = g.smaa.downscale(cmd, sample_src, sw, sh, s.image, s.view, s.format, present_out);
        if (filtered) g.r.invalidate_graphics_state();
    }
    if (!filtered) {
        if (blit_src == src->handle)
            vk::renderer::barrier(cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        else if (want_present_filter) {
            VkImageMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            mb.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT;
            mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            mb.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            mb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            mb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mb.image = blit_src;
            mb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            barrier_one(cmd, mb);
        }
        VkImageMemoryBarrier2 b = to_transfer_dst(s.image, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
        barrier_one(cmd, b);
        if (same_size_fmt) {
            VkImageCopy region{};
            region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.extent = { sw, sh, 1 };
            vkCmdCopyImage(cmd, blit_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        } else if (fitted) {
            blit_fitted(cmd, blit_src, sw, sh, s.image, out);
        } else {
            VkImageBlit region{};
            region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.srcOffsets[1] = { (int32_t)sw, (int32_t)sh, 1 };
            region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.dstOffsets[1] = { (int32_t)sw, (int32_t)sh, 1 };
            vkCmdBlitImage(cmd, blit_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                           VK_FILTER_NEAREST);
        }
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier_one(cmd, b);
    }
    span.reset();
    VkBuffer cap_buf = VK_NULL_HANDLE;
    VmaAllocation cap_mem = nullptr;
    VmaAllocationInfo cap_info{};
    if (capture_path) {
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = (VkDeviceSize)sw * sh * 4u;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        if (vmaCreateBuffer(g.d.vma, &bi, &ai, &cap_buf, &cap_mem, &cap_info) == VK_SUCCESS) {
            VkBufferImageCopy rg{};
            rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            rg.imageExtent = { sw, sh, 1 };
            vkCmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cap_buf, 1, &rg);
            VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo hd{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            hd.memoryBarrierCount = 1;
            hd.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cmd, &hd);
        }
    }
    g.r.flush();
    s.rendered = g.submitted;
    if (cap_buf) {
        timeline_wait(g.timeline, s.rendered);
        vmaInvalidateAllocation(g.d.vma, cap_mem, 0, VK_WHOLE_SIZE);
        write_bmp(capture_path, static_cast<const uint8_t*>(cap_info.pMappedData), sw, sh);
        vmaDestroyBuffer(g.d.vma, cap_buf, cap_mem);
        std::fprintf(stderr, "[vk] captured flip %llu to %s\n", (unsigned long long)flips, capture_path);
    }
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        if (g.free_flips) {
            g.latest = (int)i;
            g.latest_new = true;
            g.tick++;
        } else {
            g.queued = (int)i;
        }
    }
    g.queue_cv.notify_one();

    struct counters_snapshot { u64 epochs, watch_calls, watch_bytes, copy_bytes, reuse_bytes, scans, write_stalls, surface_stalls, stall_ns, stall_bytes, deferred_transfers, deferred_labels, scan_ns, changed_pages; };
    static uint64_t presents;
    if (stats_on() && ++presents % 600u == 0) {
        static int64_t last_rsx_cpu;
        const int64_t rsx_cpu = g_rsx_cpu_ns.load(std::memory_order_relaxed);
        const auto& st = g.r.stats;
        std::fprintf(stderr, "[vk] frames %llu draws %llu clears %llu uploads %llu gpu blits %llu surface downloads %llu surface loads %llu, rsx thread cpu %.3f ms/frame\n", (unsigned long long)presents,
                     (unsigned long long)st.draws, (unsigned long long)st.clears, (unsigned long long)st.uploads,
                     (unsigned long long)st.blits, (unsigned long long)st.downloads, (unsigned long long)st.surface_loads,
                     (double)(rsx_cpu - last_rsx_cpu) / 600.0 / 1e6);
        static counters_snapshot last;
        std::fprintf(stderr, "[vk] per frame: %.1f epochs, %.1f memory checks over %.2f MB, %.1f write scans, %.2f MB vertex copies, %.2f MB vertex reused\n",
                     (st.epochs - last.epochs) / 600.0, (st.watch_calls - last.watch_calls) / 600.0,
                     (st.watch_bytes - last.watch_bytes) / 600.0 / 1048576.0, (st.scans - last.scans) / 600.0, (st.copy_bytes - last.copy_bytes) / 600.0 / 1048576.0,
                     (st.reuse_bytes - last.reuse_bytes) / 600.0 / 1048576.0);
        std::fprintf(stderr, "[vk] per frame: %.2f deferred transfers, %.2f deferred labels, %.2f pending-write stalls, %.2f surface downloads (%.2f MB), %.3f ms stalled; last at 0x%08X size 0x%X\n",
                     (st.deferred_transfers - last.deferred_transfers) / 600.0, (st.deferred_labels - last.deferred_labels) / 600.0,
                     (st.write_stalls - last.write_stalls) / 600.0, (st.surface_stalls - last.surface_stalls) / 600.0,
                     (st.stall_bytes - last.stall_bytes) / 600.0 / 1048576.0, (st.stall_ns - last.stall_ns) / 600.0 / 1e6, st.stall_ea, st.stall_size);
        std::fprintf(stderr, "[vk] per frame: %.3f ms scanning writes (%.1f us per scan), %.1f pages changed\n",
                     (st.scan_ns - last.scan_ns) / 600.0 / 1e6,
                     st.scans > last.scans ? (st.scan_ns - last.scan_ns) / 1e3 / (double)(st.scans - last.scans) : 0.0,
                     (st.changed_pages - last.changed_pages) / 600.0);
        last = { st.epochs, st.watch_calls, st.watch_bytes, st.copy_bytes, st.reuse_bytes, st.scans, st.write_stalls, st.surface_stalls, st.stall_ns, st.stall_bytes,
                 st.deferred_transfers, st.deferred_labels, st.scan_ns, st.changed_pages };
        last_rsx_cpu = rsx_cpu;
    }
    return 1;
}

}

extern "C" const rsx_renderer* rsx_vk_renderer(const char* title, const char* cache_dir, const char* icon_path)
{
    static const rsx_renderer renderer = {
        nullptr, vk_open, vk_methods, vk_flush, vk_sync, vk_reset, vk_report, vk_defer, vk_present, vk_read_back, vk_settle, vk_wrote, vk_blit, vk_vblank,
    };
    static std::once_flag started;
    std::call_once(started, [title, cache_dir, icon_path] {
        g.title = title && *title ? title : "ps3recomp";
        g.cache_dir = cache_dir ? cache_dir : "";
        g.icon_path = icon_path ? icon_path : "";
        std::thread(window_main).detach();
    });
    return &renderer;
}

extern "C" void rsx_vk_set_resolution_scale(u32 num_x, u32 den_x, u32 num_y, u32 den_y)
{
    if (!num_x || !den_x || !num_y || !den_y) return;
    const vk::ratio rx = clamp_scale(num_x, den_x), ry = clamp_scale(num_y, den_y);
    if (rx.num > 0xFFFFu || rx.den > 0xFFFFu || ry.num > 0xFFFFu || ry.den > 0xFFFFu) return;
    g.scale.store(((uint64_t)rx.num << 48) | ((uint64_t)rx.den << 32) | ((uint64_t)ry.num << 16) | ry.den,
                  std::memory_order_relaxed);
}

extern "C" void rsx_vk_set_aa(enum rsx_vk_aa aa)
{
    g.aa.store(aa, std::memory_order_relaxed);
}

extern "C" void rsx_vk_set_sharpness(float sharpness)
{
    g.sharpness.store(sharpness, std::memory_order_relaxed);
}

extern "C" void rsx_vk_set_upscaler(int mode)
{
    g.upscale.store(mode, std::memory_order_relaxed);
}

extern "C" int rsx_vk_upscaler_active(void)
{
    return g.upscale_active.load(std::memory_order_relaxed);
}

extern "C" int rsx_vk_upscale_next(void)
{
    return g.upscale_next.load(std::memory_order_acquire) ? 1 : 0;
}

extern "C" int rsx_vk_upscaler_caps(void)
{
    return g.r.upscaler_caps();
}

extern "C" const char* rsx_vk_upscaler_version(enum rsx_vk_upscaler upscaler)
{
    return g.r.upscaler_version(upscaler);
}

extern "C" void rsx_vk_upscale_render_size(u32 display_w, u32 display_h, int mode, u32* out_w, u32* out_h)
{
    u32 rw = display_w, rh = display_h;
    g.r.upscale_render_size(display_w, display_h, mode, rw, rh);
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
}

extern "C" void rsx_vk_upscale_jitter(int mode, u32 render_w, u32 display_w, u32 frame_index, float* out_jx, float* out_jy)
{
    float jx = 0.f, jy = 0.f;
    g.r.upscale_jitter(mode, render_w, display_w, frame_index, jx, jy);
    if (out_jx) *out_jx = jx;
    if (out_jy) *out_jy = jy;
}

extern "C" void rsx_vk_upscale_capture_velocity(int keep_copy)
{
    if (g.upscale_active.load(std::memory_order_relaxed) == RSX_VK_UPSCALE_OFF) return;
    const int keep = keep_copy ? 1 : 0;
    rsx_core_call_ordered([](const void* p) { g.r.capture_velocity(*static_cast<const int*>(p) != 0); }, &keep, sizeof keep);
}

extern "C" void rsx_vk_upscale_trigger(const rsx_vk_upscale_frame* frame)
{
    static_assert(sizeof *frame <= RSX_CORE_CALL_ARG);
    if (!frame || g.upscale_active.load(std::memory_order_relaxed) == RSX_VK_UPSCALE_OFF) return;
    rsx_core_call_ordered([](const void* p) { g.r.run_upscale(*static_cast<const rsx_vk_upscale_frame*>(p)); }, frame, sizeof *frame);
}

extern "C" void rsx_vk_set_display(rsx_vk_display display)
{
    g.display = display;
    SDL_Event e{};
    e.type = g.display_event;
    if (e.type) SDL_PushEvent(&e);
}

extern "C" void rsx_vk_on_display_toggle(void (*listener)(rsx_vk_display))
{
    g.display_listener = listener;
}

extern "C" u32 rsx_vk_display_modes(rsx_vk_mode* out, u32 capacity)
{
    std::lock_guard<std::mutex> hold(g.modes_lock);
    std::copy_n(g.modes.begin(), std::min<size_t>(capacity, g.modes.size()), out);
    return (u32)g.modes.size();
}

extern "C" int rsx_vk_desktop_mode(rsx_vk_mode* out)
{
    std::lock_guard<std::mutex> hold(g.modes_lock);
    if (!g.desktop_mode.width || !g.desktop_mode.height) return 0;
    if (out) *out = g.desktop_mode;
    return 1;
}

extern "C" void rsx_vk_on_display_modes(void (*listener)(void))
{
    g.modes_listener = listener;
}

extern "C" void rsx_vk_on_window_resize(void (*listener)(u32 w, u32 h))
{
    g.resize_listener = listener;
}

extern "C" void rsx_vk_resize_window(u32 w, u32 h)
{
    g.want_win_w.store(w, std::memory_order_relaxed);
    g.want_win_h.store(h, std::memory_order_relaxed);
    SDL_Event e{};
    e.type = g.resize_event;
    if (e.type) SDL_PushEvent(&e);
}

extern "C" void rsx_vk_mouse_motion(float* dx, float* dy)
{
    std::lock_guard<std::mutex> hold(g.mouse_lock);
    *dx = g.mouse_dx;
    *dy = g.mouse_dy;
    g.mouse_dx = g.mouse_dy = 0.f;
}

extern "C" void rsx_vk_mouse_input(int* wheel, float* travel)
{
    std::lock_guard<std::mutex> hold(g.mouse_lock);
    *wheel = g.mouse_wheel;
    *travel = g.mouse_travel;
    g.mouse_wheel = 0;
    g.mouse_travel = 0.f;
}

extern "C" void rsx_vk_set_frame_rate(int free_flips, u32 hz)
{
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        const bool rate = g.frame_rate.exchange(hz) != hz, flips = g.free_flips.exchange(free_flips != 0) != (free_flips != 0);
        if (!rate && !flips) return;
        if (flips && g.queued >= 0) {
            g.latest = g.queued;
            g.latest_new = true;
            g.queued = -1;
            g.tick++;
        }
        g.replan = true;
    }
    g.queue_cv.notify_one();
}

extern "C" int rsx_vk_prepare_state(uint64_t content)
{
    vk_open(nullptr);
    if (g.failure.load() != VK_SUCCESS || !g.screen.ready() || !g.r.can_prepare()) {
        std::fprintf(stderr, "[vk] shader prepare unavailable\n");
        return -1;
    }
    std::vector<vk::shader_sample> samples;
    if (!vk::read_prepared(g.cache_dir + "/vk_shaders.bin", g.d, content, samples)) return 1;
    const size_t lost = (size_t)std::count_if(samples.begin(), samples.end(), [](const vk::shader_sample& s) { return !g.r.shader_cached(s); });
    if (lost) {
        std::fprintf(stderr, "[vk] %zu of %zu sampled shaders left the driver cache\n", lost, samples.size());
        return 1;
    }
    g.r.set_prepared(true);
    std::fprintf(stderr, "[vk] using prepared shaders\n");
    return 0;
}

extern "C" int rsx_vk_prepare_prompt(const uint8_t* rgba, u32 width, u32 height)
{
    if (rgba && width && height) g.screen.set_backdrop(rgba, width, height);
    g.screen.show_prompt();
    SDL_Event e{};
    e.type = g.prompt_event_type;
    SDL_PushEvent(&e);
    const int choice = g.screen.wait_choice();
    SDL_PushEvent(&e);
    return choice;
}

extern "C" void rsx_vk_prepare_progress(u32 done, u32 total, uint64_t cost_done, uint64_t cost_total)
{
    g.screen.show_building(done, total, cost_done, cost_total);
}

extern "C" void rsx_vk_prepare_finish(int prepared)
{
    g.r.set_prepared(prepared != 0);
    std::fprintf(stderr, prepared ? "[vk] using prepared shaders\n" : "[vk] shaders not prepared\n");
    g.screen.hide();
}

extern "C" rsx_vk_shader_compiler* rsx_vk_compiler_open(const char* cache_dir, void (*first_miss)(void* user), void* user)
{
    auto c = std::make_unique<vk::shader_compiler>();
    if (!c->open(cache_dir, [first_miss, user] { first_miss(user); })) {
        std::fprintf(stderr, "[vk] could not start the shader compiler\n");
        return nullptr;
    }
    return reinterpret_cast<rsx_vk_shader_compiler*>(c.release());
}

extern "C" void rsx_vk_compiler_fragment(rsx_vk_shader_compiler* c, const u32* words, u32 count, u32 control, u32 cube_units, u32 targets, int global)
{
    reinterpret_cast<vk::shader_compiler*>(c)->fragment(words, count, control, cube_units, targets, global != 0);
}

extern "C" void rsx_vk_compiler_vertex(rsx_vk_shader_compiler* c, const u32* words, u32 count)
{
    reinterpret_cast<vk::shader_compiler*>(c)->vertex(words, count);
}

extern "C" int rsx_vk_compiler_missing(rsx_vk_shader_compiler* c, u32* checked)
{
    vk::shader_compiler* sc = reinterpret_cast<vk::shader_compiler*>(c);
    if (!sc->finish()) return -1;
    *checked = sc->checked();
    std::fprintf(stderr, "[vk] shader check: %u of %u shaders not in the driver cache (%.2f s)\n", sc->missing(), sc->checked(), sc->seconds());
    return (int)sc->missing();
}

extern "C" int rsx_vk_compiler_build(rsx_vk_shader_compiler* c, int (*progress)(void* user, u32 done, u32 total, uint64_t cost_done, uint64_t cost_total), void* user)
{
    vk::shader_compiler* sc = reinterpret_cast<vk::shader_compiler*>(c);
    const double started = sc->seconds();
    const bool built = sc->build([progress, user](const vk::build_progress& p) { return progress(user, p.done, p.total, p.cost_done, p.cost_total) != 0; });
    if (built) std::fprintf(stderr, "[vk] prepared %u shaders in %.1f s\n", sc->missing(), sc->seconds() - started);
    return built;
}

extern "C" int rsx_vk_compiler_mark(rsx_vk_shader_compiler* c, const char* cache_dir, uint64_t content)
{
    vk::shader_compiler* sc = reinterpret_cast<vk::shader_compiler*>(c);
    return sc->mark(std::string(cache_dir) + "/vk_shaders.bin", content);
}

extern "C" void rsx_vk_compiler_close(rsx_vk_shader_compiler* c)
{
    std::unique_ptr<vk::shader_compiler> owned(reinterpret_cast<vk::shader_compiler*>(c));
    owned->close();
}
