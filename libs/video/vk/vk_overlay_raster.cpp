#include "vk_overlay_raster.h"

#include "../../../runtime/platform/host_font.h"

#include <algorithm>
#include <cmath>

namespace vk {

uint8_t clamp_u8(float v)
{
    return v <= 0.f ? 0 : (v >= 255.f ? 255 : (uint8_t)(v + 0.5f));
}

void blend_px(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, float a)
{
    if (a <= 0.001f) return;
    if (a > 1.f) a = 1.f;
    const float da = dst[3] / 255.f;
    const float oa = a + da * (1.f - a);
    if (oa <= 1e-5f) return;
    const float inv = 1.f / oa;
    dst[0] = clamp_u8((r * a + dst[0] * da * (1.f - a)) * inv);
    dst[1] = clamp_u8((g * a + dst[1] * da * (1.f - a)) * inv);
    dst[2] = clamp_u8((b * a + dst[2] * da * (1.f - a)) * inv);
    dst[3] = clamp_u8(oa * 255.f);
}

float sd_round_rect(float px, float py, float cx, float cy, float hx, float hy, float r)
{
    const float qx = std::fabs(px - cx) - (hx - r);
    const float qy = std::fabs(py - cy) - (hy - r);
    const float ox = std::max(qx, 0.f);
    const float oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
}

float measure_text(const stbtt_fontinfo* font, float scale, const std::string& s)
{
    if (!font) return (float)s.size() * scale * 0.55f;
    float w = 0.f;
    uint32_t prev = 0;
    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = next_cp(s, i);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(font, (int)cp, &adv, &lsb);
        if (prev) w += stbtt_GetCodepointKernAdvance(font, (int)prev, (int)cp) * scale;
        w += adv * scale;
        prev = cp;
    }
    return w;
}

void draw_text(std::vector<uint8_t>& buf, int bw, int bh, const stbtt_fontinfo* font, float scale, int ascent_px,
               float x, float y, const std::string& s, uint8_t r, uint8_t g, uint8_t b, float max_w)
{
    if (!font) return;
    std::string clipped(s);
    if (max_w > 0.f && measure_text(font, scale, clipped) > max_w) {
        const float dots = measure_text(font, scale, "...");
        while (!clipped.empty() && measure_text(font, scale, clipped) + dots > max_w) {
            clipped.pop_back();
            while (!clipped.empty() && (((unsigned char)clipped.back() & 0xC0) == 0x80)) clipped.pop_back();
        }
        clipped += "...";
    }
    float cur_x = x;
    uint32_t prev = 0;
    for (size_t i = 0; i < clipped.size();) {
        const uint32_t cp = next_cp(clipped, i);
        if (prev) cur_x += stbtt_GetCodepointKernAdvance(font, (int)prev, (int)cp) * scale;
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(font, (int)cp, &adv, &lsb);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetCodepointBitmapBox(font, (int)cp, scale, scale, &x0, &y0, &x1, &y1);
        const int gw = x1 - x0, gh = y1 - y0;
        if (gw > 0 && gh > 0) {
            std::vector<uint8_t> glyph((size_t)gw * gh);
            stbtt_MakeCodepointBitmap(font, glyph.data(), gw, gh, gw, scale, scale, (int)cp);
            const int gx = (int)std::floor(cur_x) + x0;
            const int gy = (int)std::floor(y) + ascent_px + y0;
            for (int row = 0; row < gh; row++) {
                const int dy = gy + row + 1;
                if (dy < 0 || dy >= bh) continue;
                for (int col = 0; col < gw; col++) {
                    const int dx = gx + col + 1;
                    if (dx < 0 || dx >= bw) continue;
                    const float a = glyph[(size_t)row * gw + col] / 255.f;
                    if (a > 0.02f) blend_px(&buf[((size_t)dy * bw + dx) * 4], 0, 0, 0, a * 0.55f);
                }
            }
            for (int row = 0; row < gh; row++) {
                const int dy = gy + row;
                if (dy < 0 || dy >= bh) continue;
                for (int col = 0; col < gw; col++) {
                    const int dx = gx + col;
                    if (dx < 0 || dx >= bw) continue;
                    const float a = glyph[(size_t)row * gw + col] / 255.f;
                    if (a > 0.01f) blend_px(&buf[((size_t)dy * bw + dx) * 4], r, g, b, a);
                }
            }
        }
        cur_x += adv * scale;
        prev = cp;
    }
}

}
