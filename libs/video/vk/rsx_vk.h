#ifndef PS3RECOMP_RSX_VK_H
#define PS3RECOMP_RSX_VK_H

#include "../rsx_core.h"

#ifdef __cplusplus
extern "C" {
#endif

enum rsx_vk_display { RSX_VK_WINDOWED, RSX_VK_BORDERLESS, RSX_VK_FULLSCREEN };
enum rsx_vk_aa { RSX_VK_AA_OFF, RSX_VK_AA_SMAA };

typedef struct rsx_vk_mode {
    u32 width;
    u32 height;
    float refresh;
} rsx_vk_mode;

typedef struct rsx_vk_texture_patch {
    u32 (*variant)(void);
    int (*apply)(u32 variant, u32 gcm_format, u32 width, u32 height, const uint8_t* guest, uint64_t guest_size,
                 uint8_t* staging);
} rsx_vk_texture_patch;

const rsx_renderer* rsx_vk_renderer(const char* title, const char* cache_dir, const char* icon_path);
void rsx_vk_set_texture_patch(const rsx_vk_texture_patch* patch);
void rsx_vk_set_resolution_scale(u32 num_x, u32 den_x, u32 num_y, u32 den_y);
void rsx_vk_set_aa(enum rsx_vk_aa aa);
void rsx_vk_set_sharpness(float sharpness);
void rsx_vk_set_display(enum rsx_vk_display display);
void rsx_vk_on_display_toggle(void (*listener)(enum rsx_vk_display display));
void rsx_vk_set_frame_rate(int free_flips, u32 hz);
void rsx_vk_mouse_motion(float* dx, float* dy);
void rsx_vk_mouse_input(int* wheel, float* travel);
u32 rsx_vk_display_modes(rsx_vk_mode* out, u32 capacity);
int rsx_vk_desktop_mode(rsx_vk_mode* out);
void rsx_vk_on_display_modes(void (*listener)(void));
void rsx_vk_on_window_resize(void (*listener)(u32 w, u32 h));
void rsx_vk_resize_window(u32 w, u32 h);

enum rsx_vk_upscaler { RSX_VK_UPSCALER_NONE, RSX_VK_UPSCALER_FSR4, RSX_VK_UPSCALER_FSR3, RSX_VK_UPSCALER_DLSS, RSX_VK_UPSCALER_COUNT };
enum rsx_vk_upscale_quality { RSX_VK_UPSCALE_NATIVE, RSX_VK_UPSCALE_QUALITY, RSX_VK_UPSCALE_BALANCED, RSX_VK_UPSCALE_PERFORMANCE };

#define RSX_VK_UPSCALE_OFF 0
#define RSX_VK_UPSCALE(upscaler, quality) ((int)(upscaler) << 2 | (int)(quality))

static inline enum rsx_vk_upscaler rsx_vk_mode_upscaler(int mode) { return (enum rsx_vk_upscaler)(mode >> 2); }
static inline enum rsx_vk_upscale_quality rsx_vk_mode_quality(int mode) { return (enum rsx_vk_upscale_quality)(mode & 3); }
static inline int rsx_vk_upscaler_cap(enum rsx_vk_upscaler upscaler) { return upscaler ? 1 << (upscaler - 1) : 0; }

typedef struct rsx_vk_upscale_frame {
    float inv_curr_vp[16];
    float prev_vp[16];
    float jitter_x;
    float jitter_y;
    float near_clip;
    float far_clip;
    float fov_y;
    float dt_ms;
    float vel_scale_x;
    float vel_scale_y;
    float prev_jitter_x;
    float prev_jitter_y;
    int   reset;
    int   hdr;
} rsx_vk_upscale_frame;

void rsx_vk_set_upscaler(int mode);
int  rsx_vk_upscaler_active(void);
int  rsx_vk_upscale_next(void);
int  rsx_vk_upscaler_caps(void);
const char* rsx_vk_upscaler_version(enum rsx_vk_upscaler upscaler);
void rsx_vk_upscale_render_size(u32 display_w, u32 display_h, int mode, u32* out_w, u32* out_h);
void rsx_vk_upscale_jitter(int mode, u32 render_w, u32 display_w, u32 frame_index, float* out_jx, float* out_jy);
void rsx_vk_upscale_capture_velocity(int keep_copy);
void rsx_vk_upscale_trigger(const rsx_vk_upscale_frame* frame);

int  rsx_vk_prepare_state(uint64_t content);
int  rsx_vk_prepare_prompt(const uint8_t* rgba, u32 width, u32 height);
void rsx_vk_prepare_progress(u32 done, u32 total, uint64_t cost_done, uint64_t cost_total);
void rsx_vk_prepare_finish(int prepared);

typedef struct rsx_vk_shader_compiler rsx_vk_shader_compiler;
rsx_vk_shader_compiler* rsx_vk_compiler_open(const char* cache_dir, void (*first_miss)(void* user), void* user);
void rsx_vk_compiler_fragment(rsx_vk_shader_compiler* c, const u32* words, u32 count, u32 control, u32 cube_units, u32 targets, int global);
void rsx_vk_compiler_vertex(rsx_vk_shader_compiler* c, const u32* words, u32 count);
int  rsx_vk_compiler_missing(rsx_vk_shader_compiler* c, u32* checked);
int  rsx_vk_compiler_build(rsx_vk_shader_compiler* c, int (*progress)(void* user, u32 done, u32 total, uint64_t cost_done, uint64_t cost_total), void* user);
int  rsx_vk_compiler_mark(rsx_vk_shader_compiler* c, const char* cache_dir, uint64_t content);
void rsx_vk_compiler_close(rsx_vk_shader_compiler* c);

#ifdef __cplusplus
}
#endif

#endif
