#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct stbtt_fontinfo;

namespace vk {

uint8_t clamp_u8(float v);
void blend_px(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, float a);
float sd_round_rect(float px, float py, float cx, float cy, float hx, float hy, float r);
float measure_text(const stbtt_fontinfo* font, float scale, const std::string& s);
void draw_text(std::vector<uint8_t>& buf, int bw, int bh, const stbtt_fontinfo* font, float scale, int ascent_px,
               float x, float y, const std::string& s, uint8_t r, uint8_t g, uint8_t b, float max_w);

}
