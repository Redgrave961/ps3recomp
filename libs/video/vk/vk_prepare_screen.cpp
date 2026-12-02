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

std::string grouped(uint32_t v)
{
    std::string digits = std::to_string(v), out;
    for (size_t i = 0; i < digits.size(); i++) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

std::string remaining_text(double seconds)
{
    if (seconds < 60.0) return "less than a minute left";
    const int minutes = (int)std::ceil(seconds / 60.0);
    return "about " + std::to_string(minutes) + (minutes == 1 ? " minute left" : " minutes left");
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
    float k, right, bottom, title_y, body_y, bar_w, bar_h, bar_y0, bar_y1, status_y;
    text_style title, body, small;
};

layout layout_for(uint32_t width, uint32_t height, uint32_t band_h)
{
    layout l;
    l.k = (float)height / 1080.f;
    l.right = (float)width - 96.f * l.k;
    l.bottom = (float)band_h - 84.f * l.k;
    l.title_y = l.bottom - 190.f * l.k;
    l.body_y = l.bottom - 128.f * l.k;
    l.bar_w = std::min(720.f * l.k, (float)width * 0.42f);
    l.bar_h = 9.f * l.k;
    l.bar_y1 = l.bottom - 34.f * l.k;
    l.bar_y0 = l.bar_y1 - l.bar_h;
    l.status_y = l.bottom - 2.f * l.k;
    l.title = style(true, 46.f * l.k);
    l.body = style(false, 25.f * l.k);
    l.small = style(false, 21.f * l.k);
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

void prepare_screen::show_prompt()
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (m_mode == mode::hidden) m_started = steady::now();
        m_mode = mode::prompt;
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

void prepare_screen::show_reading(uint64_t done, uint64_t total)
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (m_mode != mode::reading) {
            if (m_mode == mode::hidden) m_started = steady::now();
            m_mode = mode::reading;
            m_revision++;
        }
        m_read = done;
        m_read_total = total;
        m_progress_revision++;
    }
    m_changed();
}

void prepare_screen::show_progress(uint32_t done, uint32_t total)
{
    {
        std::lock_guard<std::mutex> hold(m_lock);
        if (m_mode != mode::progress) {
            if (m_mode == mode::hidden) m_started = steady::now();
            m_mode = mode::progress;
            m_progress_started = steady::now();
            m_done_at_start = done;
            m_revision++;
        }
        m_done = std::max(m_done, done);
        m_total = total;
        m_progress_revision++;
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
    return moving || m_band_revision != m_revision || (m_mode != mode::prompt && m_strip_revision != m_progress_revision);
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
        if (!m_choice) m_mode = mode::hidden;
        m_chosen.notify_all();
    }
    hold.unlock();
    m_changed();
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
        const float a = 0.84f * t * t * (3.f - 2.f * t);
        const uint8_t av = clamp_u8(a * 255.f);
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

    if (m_mode == mode::prompt) {
        text_right(l.title, l.title_y, "Prepare shaders now?", 1.f);
        text_right(l.body, l.body_y, "Builds every shader once. Afterwards the game runs without shader stutter.", 0.86f);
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
        return;
    }

    text_right(l.title, l.title_y, "Preparing shaders", 1.f);
    fill_round_rect(px, bw, bh, l.right - l.bar_w, l.bar_y0, l.right, l.bar_y1, l.bar_h * 0.5f, 255, 255, 255, 0.18f);
    text_right(l.body, l.body_y, m_mode == mode::reading ? "Reading the game files..." : "One-time setup so the game runs without shader stutter.", 0.86f);
}

void prepare_screen::rasterize_strip(uint32_t width, uint32_t height)
{
    const uint32_t band_h = height * k_band_percent / 100u;
    const layout l = layout_for(width, height, band_h);
    m_strip_y = (uint32_t)std::max(0.f, std::floor(l.bar_y0 - k_glow * l.k) - 1.f);
    m_strip_h = std::min(band_h, (uint32_t)std::ceil(l.status_y + 1.4f * 21.f * l.k)) - m_strip_y;
    m_strip_pixels.assign((size_t)width * m_strip_h * 4u, 0);
    std::vector<uint8_t>& px = m_strip_pixels;
    const int sw = (int)width, sh = (int)m_strip_h;
    const float oy = (float)m_strip_y;
    const bool reading = m_mode == mode::reading;
    const float frac = reading ? (m_read_total ? std::clamp((float)((double)m_read / (double)m_read_total), 0.f, 1.f) : 0.f)
                               : (m_total ? std::clamp((float)m_done / (float)m_total, 0.f, 1.f) : 0.f);
    if (frac > 0.f) {
        const float x0 = l.right - l.bar_w, x1 = x0 + std::max(l.bar_w * frac, l.bar_h);
        fill_round_rect(px, sw, sh, x0, l.bar_y0 - oy, x1, l.bar_y1 - oy, l.bar_h * 0.5f, k_ember[0], k_ember[1], k_ember[2], 0.5f, k_glow * l.k);
        fill_round_rect(px, sw, sh, x0, l.bar_y0 - oy, x1, l.bar_y1 - oy, l.bar_h * 0.5f, k_ember[0], k_ember[1], k_ember[2], 1.f);
    }
    std::string status = reading ? std::to_string((int)(frac * 100.f)) + "%" : grouped(m_done) + " / " + grouped(m_total);
    const double elapsed = std::chrono::duration<double>(steady::now() - m_progress_started).count();
    const uint32_t built = m_done - std::min(m_done, m_done_at_start);
    if (!reading && built > 0 && m_done < m_total && elapsed > 3.0)
        status += "  \xC2\xB7  " + remaining_text(elapsed * (double)(m_total - m_done) / (double)built);
    const float w = measure_text(l.small.face, l.small.scale, status);
    const uint8_t c = clamp_u8(255.f * 0.74f);
    draw_text(px, sw, sh, l.small.face, l.small.scale, l.small.ascent, l.right - w, l.status_y - oy, status, c, c, c, 0.f);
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
    const auto now = steady::now();
    const bool resized = m_band_w != extent.width || m_band_h != extent.height * k_band_percent / 100u;
    if (resized || m_band_revision != m_revision || !m_band.view) {
        rasterize_band(extent.width, extent.height);
        m_band_revision = m_revision;
        upload(cmd, m_band, m_band_stage, m_band_stage_mem, m_band_pixels, m_band_w, m_band_h);
    }
    if ((m_mode == mode::reading || m_mode == mode::progress) && (resized || m_strip_revision != m_progress_revision || !m_strip.view)) {
        rasterize_strip(extent.width, extent.height);
        m_strip_revision = m_progress_revision;
        upload(cmd, m_strip, m_strip_stage, m_strip_stage_mem, m_strip_pixels, m_band_w, m_strip_h);
    }

    const float t = std::chrono::duration<float>(now - m_started).count();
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
    if ((m_mode == mode::reading || m_mode == mode::progress) && m_strip.view) {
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
