#ifndef PS3RECOMP_PAD_BINDINGS_H
#define PS3RECOMP_PAD_BINDINGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAD_INPUT_NONE 0
#define PAD_INPUT_MOUSE(button) (0x1000 + (button))
#define PAD_INPUT_WHEEL_UP 0x1100
#define PAD_INPUT_WHEEL_DOWN 0x1101
#define PAD_BINDING_SLOTS 2
#define PAD_CONTEXT_UI 1
#define PAD_CONTEXT_START 2

enum pad_action {
    PAD_CROSS, PAD_CIRCLE, PAD_SQUARE, PAD_TRIANGLE,
    PAD_L1, PAD_R1, PAD_L2, PAD_R2, PAD_L3, PAD_R3,
    PAD_START, PAD_SELECT,
    PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT,
    PAD_MOVE_UP, PAD_MOVE_DOWN, PAD_MOVE_LEFT, PAD_MOVE_RIGHT,
    PAD_LOOK_UP, PAD_LOOK_DOWN, PAD_LOOK_LEFT, PAD_LOOK_RIGHT,
    PAD_MENU_CONFIRM, PAD_MENU_BACK, PAD_MENU_PREV, PAD_MENU_NEXT, PAD_MENU_EXTRA,
    PAD_ACTION_COUNT
};

int pad_kbm_last(void);
uint32_t pad_bindings_version(void);
int pad_binding(int action, int slot);
const char* pad_input_name(int input);

enum pad_style { PAD_STYLE_AUTO = -1, PAD_STYLE_PLAYSTATION, PAD_STYLE_XBOX, PAD_STYLE_NINTENDO };
int pad_gamepad_style(void);
void pad_force_gamepad_style(int style);
int pad_menu_active(void);
int pad_prompt_input(int action, int menu);

#define PAD_TOGGLE_DEPTH 16
#define PAD_TOGGLE_WINDOW_NS 500000000ull
#define PAD_TOGGLE_BACKLOG 4u

typedef struct pad_toggles {
    uint64_t at[PAD_TOGGLE_DEPTH];
    uint8_t head, count, target, shown;
} pad_toggles;

static inline void pad_toggles_set(pad_toggles* t, int on, uint64_t now)
{
    if ((uint8_t)(on != 0) == t->target) return;
    t->target = (uint8_t)(on != 0);
    if (t->count == PAD_TOGGLE_DEPTH) {
        t->head = (uint8_t)((t->head + 2) % PAD_TOGGLE_DEPTH);
        t->count -= 2;
    }
    t->at[(t->head + t->count) % PAD_TOGGLE_DEPTH] = now;
    t->count++;
}

static inline int pad_toggles_take(pad_toggles* t, uint64_t now)
{
    while (t->count >= 2 && (t->count > PAD_TOGGLE_BACKLOG || now > t->at[t->head] + PAD_TOGGLE_WINDOW_NS)) {
        t->head = (uint8_t)((t->head + 2) % PAD_TOGGLE_DEPTH);
        t->count -= 2;
    }
    if (t->count) {
        t->shown ^= 1u;
        t->head = (uint8_t)((t->head + 1) % PAD_TOGGLE_DEPTH);
        t->count--;
    }
    return t->shown;
}

typedef struct pad_kbm_state {
    uint16_t buttons;
    uint8_t lx, ly, rx, ry;
} pad_kbm_state;

void pad_kbm_init(void);
void pad_kbm_poll(int focused, pad_kbm_state* out);
void pad_gamepad_seen(int sdl_gamepad_type, int used);
void pad_set_menu_probe(int (*probe)(void));
void pad_set_layout_probe(int (*probe)(void));
enum pad_mouse_route { PAD_MOUSE_RIGHT_STICK, PAD_MOUSE_LEFT_STICK, PAD_MOUSE_CAMERA };
void pad_set_mouse_route_probe(int (*probe)(void));
void pad_binding_set(int action, int slot, int input);
void pad_bindings_reset(void);
void pad_capture(int action, int slot);
int pad_capturing(void);
int pad_last_swap(int* input);

#ifdef __cplusplus
}
#endif

#endif
