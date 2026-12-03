#include "vk_prepare_screen.h"
#include "vk_overlay_raster.h"
#include "../../../runtime/platform/host_font.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace vk {

namespace {

using steady = std::chrono::steady_clock;

constexpr uint8_t k_ember[3] = { 255, 51, 0 };
constexpr uint8_t k_shade[3] = { 22, 5, 0 };
constexpr float k_glow = 16.f;
constexpr uint32_t k_band_percent = 34;
constexpr float k_fade_seconds = 0.6f;
constexpr float k_push_seconds = 10.f;
constexpr float k_ease_seconds = 0.3f;
constexpr float k_sheen_seconds = 2.4f;
constexpr auto k_strip_interval = std::chrono::milliseconds(33);
constexpr double k_rate_window = 60.0;
constexpr double k_rate_warmup = 3.0;
constexpr double k_estimate_after = 6.0;

std::string grouped(uint32_t v)
{
    std::string digits = std::to_string(v), out;
    for (size_t i = 0; i < digits.size(); i++) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

void fill_round_rect(std::vector<uint8_t>& buf, int bw, int bh, float x0, float y0, float x1, float y1, float radius, uint8_t r, uint8_t g,
                     uint8_t b, float a, float soft = 0.f)
{
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
    const int grow = (int)std::ceil(soft) + 1;
    for (int y = std::max(0, (int)std::floor(y0) - grow); y < std::min(bh, (int)std::ceil(y1) + grow); y++)
        for (int x = std::max(0, (int)std::floor(x0) - grow); x < std::min(bw, (int)std::ceil(x1) + grow); x++) {
            const float sd = sd_round_rect(x + 0.5f, y + 0.5f, cx, cy, hx, hy, radius);
            const float fall = soft > 0.f ? std::max(0.f, 1.f - std::max(sd, 0.f) / soft) : 0.f;
            const float cover = soft > 0.f ? fall * fall : std::clamp(0.5f - sd, 0.f, 1.f);
            if (cover > 0.f) blend_px(&buf[((size_t)y * bw + x) * 4], r, g, b, a * cover);
        }
}

void stroke_round_rect(std::vector<uint8_t>& buf, int bw, int bh, float x0, float y0, float x1, float y1, float radius, float width, uint8_t r,
                       uint8_t g, uint8_t b, float a)
{
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
    for (int y = std::max(0, (int)std::floor(y0) - 1); y < std::min(bh, (int)std::ceil(y1) + 1); y++)
        for (int x = std::max(0, (int)std::floor(x0) - 1); x < std::min(bw, (int)std::ceil(x1) + 1); x++) {
            const float d = std::fabs(sd_round_rect(x + 0.5f, y + 0.5f, cx, cy, hx, hy, radius) + width * 0.5f);
            const float cover = std::clamp(width * 0.5f + 0.5f - d, 0.f, 1.f);
            if (cover > 0.f) blend_px(&buf[((size_t)y * bw + x) * 4], r, g, b, a * cover);
        }
}

void paint_fill(std::vector<uint8_t>& buf, int bw, int bh, float x0, float y0, float x1, float y1, float glow, float sheen_x, float sheen_w)
{
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f, radius = hy;
    fill_round_rect(buf, bw, bh, x0, y0, x1, y1, radius, k_ember[0], k_ember[1], k_ember[2], 0.5f, glow);
    for (int y = std::max(0, (int)std::floor(y0)); y < std::min(bh, (int)std::ceil(y1)); y++)
        for (int x = std::max(0, (int)std::floor(x0)); x < std::min(bw, (int)std::ceil(x1)); x++) {
            const float cover = std::clamp(0.5f - sd_round_rect(x + 0.5f, y + 0.5f, cx, cy, hx, hy, radius), 0.f, 1.f);
            if (cover <= 0.f) continue;
            const float d = (x + 0.5f - sheen_x) / sheen_w, s = 0.55f * std::exp(-d * d);
            blend_px(&buf[((size_t)y * bw + x) * 4], clamp_u8(k_ember[0] + (255 - k_ember[0]) * s), clamp_u8(k_ember[1] + (214 - k_ember[1]) * s),
                     clamp_u8(k_ember[2] + (170 - k_ember[2]) * s), cover);
        }
}

struct fonts {
    font regular, bold;
    bool loaded = false, have_regular = false, have_bold = false;

    const stbtt_fontinfo* get(bool heavy)
    {
        if (!loaded) {
            loaded = true;
            have_regular = load_font(regular, font_weight::regular);
            have_bold = load_font(bold, font_weight::bold);
        }
        if (heavy && have_bold) return &bold.info;
        return have_regular ? &regular.info : nullptr;
    }
};

fonts& screen_fonts()
{
    static fonts f;
    return f;
}

struct text_style {
    const stbtt_fontinfo* face;
    float scale;
    int ascent;
};

text_style style(bool heavy, float px)
{
    const stbtt_fontinfo* face = screen_fonts().get(heavy);
    const float scale = face ? stbtt_ScaleForPixelHeight(face, px) : px;
    int ascent = (int)px;
    if (face) {
        int a = 0;
        stbtt_GetFontVMetrics(face, &a, nullptr, nullptr);
        ascent = (int)std::lround(a * scale);
    }
    return { face, scale, ascent };
}

struct layout {
    float k, right, bottom, title_y, body_y, bar_w, bar_h, bar_y0, bar_y1, status_y, margin;
    text_style title, body, small, figure, unit;
};

layout layout_for(uint32_t width, uint32_t height, uint32_t band_h)
{
    layout l;
    l.k = (float)height / 1080.f;
    l.right = (float)width - 96.f * l.k;
    l.bottom = (float)band_h - 84.f * l.k;
    l.title_y = l.bottom - 190.f * l.k;
    l.body_y = l.bottom - 128.f * l.k;
    l.bar_w = std::min(760.f * l.k, (float)width * 0.44f);
    l.bar_h = 11.f * l.k;
    l.bar_y1 = l.bottom - 34.f * l.k;
    l.bar_y0 = l.bar_y1 - l.bar_h;
    l.status_y = l.bottom - 2.f * l.k;
    l.margin = k_glow * l.k * 2.f;
    l.title = style(true, 46.f * l.k);
    l.body = style(false, 25.f * l.k);
    l.small = style(false, 21.f * l.k);
    l.figure = style(true, 40.f * l.k);
    l.unit = style(true, 24.f * l.k);
    return l;
}

}

bool prepare_screen::create(vk_device& d, std::function<void()> changed)
{
    m_d = &d;
    m_changed = std::move(changed);
    m_sampler = make_sampler(d.dev, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    m_ready = m_sampler && screen_fonts().get(false) &&
              push_layout(d.dev, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER }, VK_SHADER_STAGE_FRAGMENT_BIT,
                          VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 20, m_set, m_layout) &&
              overlay_pipelines(d, m_layout, m_pipes);
    return m_ready;
}

void prepare_screen::set_backdrop(const uint8_t* rgba, uint32_t width, uint32_t height)
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        m_backdrop_pixels.assign(rgba, rgba + (size_t)width * height * 4u);
        m_backdrop_w = width;
        m_backdrop_h = height;
        m_backdrop_dirty = true;
        m_revision++;
    }
    m_changed();
}

void prepare_screen::enter(mode m)
{
    const auto now = steady::now();
    if (m_mode == mode::hidden) m_started = now;
    if (m_mode == m) return;
    m_mode = m;
    m_phase_started = now;
    m_shown = 0.f;
    m_rate_samples.clear();
    m_revision++;
}

void prepare_screen::show_prompt()
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        enter(mode::prompt);
        m_selected = 0;
        m_choice = -1;
        m_revision++;
    }
    m_changed();
}

int prepare_screen::wait_choice()
{
    std::unique_lock<std::mutex> hold(m_lock);
    m_chosen.wait(hold, [this] { return m_choice >= 0; });
    return m_choice;
}

void prepare_screen::show_building(uint32_t done, uint32_t total, uint64_t cost_done, uint64_t cost_total)
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        enter(mode::building);
        m_done = std::max(m_done, done);
        m_total = total;
        m_cost_done = std::max(m_cost_done, cost_done);
        m_cost_total = cost_total;
        const double t = std::chrono::duration<double>(steady::now() - m_phase_started).count();
        if (t >= k_rate_warmup) m_rate_samples.emplace_back(t, m_cost_done);
        while (m_rate_samples.size() > 2 && m_rate_samples[1].first <= t - k_rate_window) m_rate_samples.pop_front();
    }
    m_changed();
}

void prepare_screen::hide()
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        m_mode = mode::hidden;
        m_revision++;
    }
    m_changed();
}

bool prepare_screen::active() const
{
    std::lock_guard<std::mutex> hold(m_lock);
    return m_mode != mode::hidden;
}

bool prepare_screen::prompting() const
{
    std::lock_guard<std::mutex> hold(m_lock);
    return m_mode == mode::prompt && m_choice < 0;
}

bool prepare_screen::needs_frame() const
{
    std::lock_guard<std::mutex> hold(m_lock);
    if (m_mode == mode::hidden) return false;
    const bool moving = std::chrono::duration<float>(steady::now() - m_started).count() < k_push_seconds;
    return moving || m_mode == mode::building || m_band_revision != m_revision;
}

void prepare_screen::handle(input what, float x, float y)
{
    std::unique_lock<std::mutex> hold(m_lock);
    if (m_mode != mode::prompt || m_choice >= 0) return;
    const auto hit = [&](int i) { return x >= m_buttons[i].x0 && x < m_buttons[i].x1 && y >= m_buttons[i].y0 && y < m_buttons[i].y1; };
    const int selected = m_selected;
    int pick = -1;
    switch (what) {
    case input::left: m_selected = 0; break;
    case input::right: m_selected = 1; break;
    case input::confirm: pick = m_selected; break;
    case input::pointer_move:
        for (int i = 0; i < 2; i++)
            if (hit(i)) m_selected = i;
        break;
    case input::pointer_press:
        for (int i = 0; i < 2; i++)
            if (hit(i)) pick = i;
        break;
    }
    if (pick < 0 && selected == m_selected) return;
    m_revision++;
    if (pick >= 0) {
        m_choice = pick == 0 ? 1 : 0;
        if (m_choice) enter(mode::building);
        else m_mode = mode::hidden;
        m_chosen.notify_all();
    }
    hold.unlock();
    m_changed();
}

float prepare_screen::target_fraction() const
{
    return m_cost_total ? std::clamp((float)((double)m_cost_done / (double)m_cost_total), 0.f, 1.f) : 0.f;
}

std::string prepare_screen::remaining() const
{
    if (m_total && m_done >= m_total) return "Finishing";
    const double t = std::chrono::duration<double>(steady::now() - m_phase_started).count();
    if (t < k_estimate_after || m_rate_samples.size() < 2) return "Estimating time left";
    const auto& [t0, c0] = m_rate_samples.front();
    const auto& [t1, c1] = m_rate_samples.back();
    if (t1 <= t0 || c1 <= c0) return "Estimating time left";
    const double left = std::max(0.0, (double)(m_cost_total - m_cost_done) * (t1 - t0) / (double)(c1 - c0) - (t - t1));
    if (left >= 90.0) return "About " + std::to_string((int)std::lround(left / 60.0)) + " min left";
    if (left >= 50.0) return "About 1 min left";
    if (left >= 10.0) return "About " + std::to_string(5 * (int)std::lround(left / 5.0)) + " s left";
    return "A few seconds left";
}

void prepare_screen::rasterize_band(uint32_t width, uint32_t height)
{
    const uint32_t band_h = height * k_band_percent / 100u;
    m_band_w = width;
    m_band_h = band_h;
    m_band_pixels.assign((size_t)width * band_h * 4u, 0);
    std::vector<uint8_t>& px = m_band_pixels;
    const int bw = (int)width, bh = (int)band_h;
    for (int y = 0; y < bh; y++) {
        const float t = (float)y / (float)std::max(bh - 1, 1);
        const uint8_t av = clamp_u8(0.84f * t * t * (3.f - 2.f * t) * 255.f);
        for (int x = 0; x < bw; x++) {
            uint8_t* p = &px[((size_t)y * bw + x) * 4];
            p[0] = k_shade[0];
            p[1] = k_shade[1];
            p[2] = k_shade[2];
            p[3] = av;
        }
    }

    const layout l = layout_for(width, height, band_h);
    const auto text_right = [&](const text_style& st, float y, const std::string& s, float alpha) {
        const float w = measure_text(st.face, st.scale, s);
        draw_text(px, bw, bh, st.face, st.scale, st.ascent, l.right - w, y, s, clamp_u8(255.f * alpha), clamp_u8(255.f * alpha), clamp_u8(255.f * alpha), 0.f);
    };

    if (m_mode == mode::building) {
        text_right(l.title, l.body_y - 8.f * l.k, "Preparing shaders", 1.f);
        return;
    }

    text_right(l.title, l.title_y, "Prepare shaders now?", 1.f);
    text_right(l.body, l.body_y, "Builds the game's shaders once. Afterwards the game runs without shader stutter.", 0.86f);
    const char* labels[2] = { "Prepare now", "Later" };
    const float k = l.k, bh_px = 58.f * k, pad = 34.f * k, gap = 18.f * k, radius = bh_px * 0.5f;
    float widths[2];
    for (int i = 0; i < 2; i++) widths[i] = measure_text(l.body.face, l.body.scale, labels[i]) + pad * 2.f;
    float x1 = l.right;
    const float y1 = l.bottom, y0 = l.bottom - bh_px;
    for (int i = 1; i >= 0; i--) {
        const float x0 = x1 - widths[i];
        if (m_selected == i) {
            fill_round_rect(px, bw, bh, x0, y0, x1, y1, radius, k_ember[0], k_ember[1], k_ember[2], 0.45f, k_glow * k);
            fill_round_rect(px, bw, bh, x0, y0, x1, y1, radius, k_ember[0], k_ember[1], k_ember[2], 1.f);
        } else stroke_round_rect(px, bw, bh, x0, y0, x1, y1, radius, std::max(2.f * k, 1.5f), 255, 255, 255, 0.55f);
        const float tw = measure_text(l.body.face, l.body.scale, labels[i]);
        draw_text(px, bw, bh, l.body.face, l.body.scale, l.body.ascent, x0 + (widths[i] - tw) * 0.5f, y0 + (bh_px - l.body.ascent * 1.32f) * 0.5f,
                  labels[i], 255, 255, 255, 0.f);
        m_buttons[i] = { x0, (float)(height - band_h) + y0, x1, (float)(height - band_h) + y1 };
        x1 = x0 - gap;
    }
}

void prepare_screen::rasterize_strip(uint32_t width, uint32_t height)
{
    const auto now = steady::now();
    const float dt = m_strip_time == steady::time_point{} ? 0.f : std::chrono::duration<float>(now - m_strip_time).count();
    m_strip_time = now;
    m_shown = std::max(m_shown, m_shown + (target_fraction() - m_shown) * (1.f - std::exp(-dt / k_ease_seconds)));

    const uint32_t band_h = height * k_band_percent / 100u;
    const layout l = layout_for(width, height, band_h);
    m_strip_y = (uint32_t)std::max(0.f, std::floor(l.bar_y0 - l.margin));
    m_strip_h = std::min(band_h, (uint32_t)std::ceil(l.status_y + 1.4f * 21.f * l.k)) - m_strip_y;
    m_strip_pixels.assign((size_t)width * m_strip_h * 4u, 0);
    std::vector<uint8_t>& px = m_strip_pixels;
    const int sw = (int)width, sh = (int)m_strip_h;
    const float oy = (float)m_strip_y, x0 = l.right - l.bar_w, y0 = l.bar_y0 - oy, y1 = l.bar_y1 - oy;

    fill_round_rect(px, sw, sh, x0, y0, l.right, y1, l.bar_h * 0.5f, 255, 255, 255, 0.16f);
    if (m_shown > 0.f) {
        const float x1 = x0 + std::max(l.bar_w * m_shown, l.bar_h), sheen_w = 60.f * l.k;
        const float phase = std::fmod(std::chrono::duration<float>(now - m_phase_started).count() / k_sheen_seconds, 1.f);
        paint_fill(px, sw, sh, x0, y0, x1, y1, k_glow * l.k, x0 - sheen_w + (x1 - x0 + 2.f * sheen_w) * phase, sheen_w);
    }

    const std::string number = std::to_string((int)(target_fraction() * 100.f));
    int digit_top = 0;
    stbtt_GetCodepointBox(l.figure.face, '0', nullptr, nullptr, nullptr, &digit_top);
    const float baseline = (y0 + y1) * 0.5f + digit_top * l.figure.scale * 0.5f;
    const float unit_x = x0 - 18.f * l.k - measure_text(l.unit.face, l.unit.scale, "%");
    const float number_x = unit_x - 3.f * l.k - measure_text(l.figure.face, l.figure.scale, number);
    draw_text(px, sw, sh, l.figure.face, l.figure.scale, l.figure.ascent, number_x, baseline - (float)l.figure.ascent, number, k_ember[0], k_ember[1],
              k_ember[2], 0.f);
    draw_text(px, sw, sh, l.unit.face, l.unit.scale, l.unit.ascent, unit_x, baseline - (float)l.unit.ascent, "%", clamp_u8(k_ember[0] * 0.8f),
              clamp_u8(k_ember[1] * 0.8f + 255.f * 0.2f), clamp_u8(k_ember[2] * 0.8f + 255.f * 0.2f), 0.f);
    const std::string left = m_total ? grouped(m_done) + " of " + grouped(m_total) + " shaders" : "Finding the shaders to build";
    const std::string right = remaining();
    const uint8_t dim = clamp_u8(255.f * 0.8f);
    const float ty = l.status_y - oy;
    draw_text(px, sw, sh, l.small.face, l.small.scale, l.small.ascent, x0, ty, left, dim, dim, dim, 0.f);
    draw_text(px, sw, sh, l.small.face, l.small.scale, l.small.ascent, l.right - measure_text(l.small.face, l.small.scale, right), ty, right, dim, dim, dim, 0.f);
}

void prepare_screen::release_resources()
{
    std::lock_guard<std::mutex> hold(m_lock);
    release(m_backdrop, m_backdrop_stage, m_backdrop_stage_mem);
    release(m_band, m_band_stage, m_band_stage_mem);
    release(m_strip, m_strip_stage, m_strip_stage_mem);
    for (retired_image& r : m_retired) {
        pass_image_destroy(*m_d, r.img);
        if (r.stage) vmaDestroyBuffer(m_d->vma, r.stage, r.stage_mem);
    }
    m_retired.clear();
    std::vector<uint8_t>().swap(m_backdrop_pixels);
    std::vector<uint8_t>().swap(m_band_pixels);
    std::vector<uint8_t>().swap(m_strip_pixels);
    m_backdrop_dirty = false;
    m_band_w = m_band_h = 0;
}

void prepare_screen::release(pass_image& img, VkBuffer& stage, VmaAllocation& stage_mem)
{
    if (img.image || stage) m_retired.push_back({ img, stage, stage_mem, 0 });
    img = {};
    stage = VK_NULL_HANDLE;
    stage_mem = nullptr;
}

bool prepare_screen::upload(VkCommandBuffer cmd, pass_image& img, VkBuffer& stage, VmaAllocation& stage_mem, const std::vector<uint8_t>& pixels,
                            uint32_t w, uint32_t h)
{
    release(img, stage, stage_mem);
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = pixels.size();
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo ba{};
    ba.usage = VMA_MEMORY_USAGE_AUTO;
    ba.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(m_d->vma, &bi, &ba, &stage, &stage_mem, &info) != VK_SUCCESS) return false;
    std::memcpy(info.pMappedData, pixels.data(), pixels.size());
    vmaFlushAllocation(m_d->vma, stage_mem, 0, pixels.size());
    if (!pass_image_create(*m_d, img, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return false;
    barrier(cmd, { image_barrier(img.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT) });
    VkBufferImageCopy region{};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { w, h, 1 };
    vkCmdCopyBufferToImage(cmd, stage, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(cmd, { image_barrier(img.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) });
    return true;
}

bool prepare_screen::record(VkCommandBuffer cmd, VkImage target, VkImageView target_view, VkExtent2D extent, VkFormat format)
{
    std::lock_guard<std::mutex> hold(m_lock);
    if (m_mode == mode::hidden || !m_d) return false;
    const auto now = steady::now();
    const float t = std::chrono::duration<float>(now - m_started).count();
    const int index = format_index(k_present_formats, format);
    const VkPipeline pipe = index >= 0 ? m_pipes[index] : VK_NULL_HANDLE;
    if (!pipe) return false;
    for (auto it = m_retired.begin(); it != m_retired.end();) {
        if (++it->age < 8u) {
            ++it;
            continue;
        }
        pass_image_destroy(*m_d, it->img);
        if (it->stage) vmaDestroyBuffer(m_d->vma, it->stage, it->stage_mem);
        it = m_retired.erase(it);
    }
    if (m_backdrop_dirty) {
        m_backdrop_dirty = false;
        upload(cmd, m_backdrop, m_backdrop_stage, m_backdrop_stage_mem, m_backdrop_pixels, m_backdrop_w, m_backdrop_h);
    }
    const bool resized = m_band_w != extent.width || m_band_h != extent.height * k_band_percent / 100u;
    if (resized || m_band_revision != m_revision || !m_band.view) {
        rasterize_band(extent.width, extent.height);
        m_band_revision = m_revision;
        upload(cmd, m_band, m_band_stage, m_band_stage_mem, m_band_pixels, m_band_w, m_band_h);
    }
    if (m_mode == mode::building && (resized || !m_strip.view || now - m_strip_time >= k_strip_interval)) {
        rasterize_strip(extent.width, extent.height);
        upload(cmd, m_strip, m_strip_stage, m_strip_stage_mem, m_strip_pixels, m_band_w, m_strip_h);
    }

    const float fade = std::clamp(t / k_fade_seconds, 0.f, 1.f);
    const float W = (float)extent.width, H = (float)extent.height;
    const auto ndc = [&](float x0, float y0, float x1, float y1, float alpha) {
        return std::array<float, 5>{ x0 / W * 2.f - 1.f, y0 / H * 2.f - 1.f, x1 / W * 2.f - 1.f, y1 / H * 2.f - 1.f, alpha };
    };
    barrier(cmd, { image_barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) });
    constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const auto layer = [&](const pass_image& img, const std::array<float, 5>& pc) {
        draw(cmd, pipe, m_layout, { { m_sampler, img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } }, stages, pc.data(), sizeof(float) * 5u, 4);
    };
    begin_pass(cmd, { target_view, extent, VK_ATTACHMENT_LOAD_OP_CLEAR });
    if (m_backdrop.view) {
        const float push = 1.f - std::clamp(t / k_push_seconds, 0.f, 1.f);
        const float zoom = 1.f + 0.06f * (1.f - push * push * push);
        const float s = std::max(W / (float)m_backdrop_w, H / (float)m_backdrop_h) * zoom;
        const float dw = (float)m_backdrop_w * s, dh = (float)m_backdrop_h * s;
        layer(m_backdrop, ndc((W - dw) * 0.5f, (H - dh) * 0.5f, (W + dw) * 0.5f, (H + dh) * 0.5f, fade));
    }
    if (m_band.view) layer(m_band, ndc(0.f, H - (float)m_band_h, W, H, fade));
    if (m_mode == mode::building && m_strip.view) {
        const float y0 = H - (float)m_band_h + (float)m_strip_y;
        layer(m_strip, ndc(0.f, y0, W, y0 + (float)m_strip_h, fade));
    }
    vkCmdEndRendering(cmd);
    barrier(cmd, { image_barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0) });
    return true;
}

}
