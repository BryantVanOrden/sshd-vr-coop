#include "touch_overlay.h"
#include <imgui.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
static void trigger_touch_haptic(void) {
    if (touch_overlay_get_haptics()) {
        SDL_SendAndroidMessage(0x8001, 0);
    }
}
#else
static void trigger_touch_haptic(void) {}
#endif

extern "C" void menu_toggle(void);
extern "C" bool input_has_gamepad(void);
extern "C" bool menu_input_captured(void);  // runtime/ui/menu.mm: the in-game menu / name entry is up

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN,
    CTRL_LSTICK = 16,
    CTRL_RSTICK = 17,
    CTRL_MENU = 18,
    CTRL_FLOATL = 19,  // a finger down in the free left part of the screen: a floating move stick under the thumb
    CTRL_FLOATR = 20,  // a finger down in the free right part: a floating sword / camera stick (flick = swing)
    CTRL_COUNT = 21
};

struct TouchFinger {
    SDL_FingerID id;
    float start_x, start_y;
    float current_x, current_y;
    int control_id;
    bool active;
};

#define MAX_FINGERS 10
static TouchFinger g_fingers[MAX_FINGERS];
#ifdef SKY_XR
static bool g_enabled = false;   // a headset has no touch screen: the on-screen buttons only showed in VR when no controller was active
#else
static bool g_enabled = true;
#endif
static bool g_auto_hide = false;
static bool g_user_haptics = true;
static float g_user_opacity = 0.65f;
static float g_user_scale = 1.0f;
static float g_safe_inset = 0.0f;
static float g_lstick_x = 0.0f, g_lstick_y = 0.0f;
static float g_rstick_x = 0.0f, g_rstick_y = 0.0f;
static float g_face_x = 0.0f, g_face_y = 0.0f;
static float g_dpad_x = 0.0f, g_dpad_y = 0.0f;
static uint64_t g_active_buttons = 0;
static int32_t g_stick_lx = 0, g_stick_ly = 0;
static int32_t g_stick_rx = 0, g_stick_ry = 0;
static float g_cur_w = 1920.0f, g_cur_h = 1080.0f;
static float g_base_s = 0.0f;  // pixels per design unit (before the user's scale), set by the renderer

// Pixels per design unit: the controls are designed in 1080p units, but on a phone the size has to follow the
// physical size (thumbs), so the display's content scale (dp density) leads: 1 unit ~ 0.62 dp.
static float base_scale(float H) {
    float lo = H / 1080.0f * 0.8f, hi = H / 1080.0f * 2.2f, s = H / 1080.0f;
#if defined(__ANDROID__)
    float d = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (d > 1.0f) s = 0.62f * d;
#endif
    return s < lo ? lo : s > hi ? hi : s;
}

// A very quick tap can be over between two of the game's pad samples: a released button stays down this long (ms)
static uint64_t g_hold_until[16];
#define TAP_HOLD_MS 70

static uint64_t g_last_lstick_tap = 0;
static uint64_t g_last_rstick_tap = 0;
static uint64_t g_stick_click_until = 0;
static int g_stick_clicked_btn = -1;

float touch_overlay_get_opacity(void) { return g_user_opacity; }
void touch_overlay_set_opacity(float opacity) {
    if (opacity < 0.1f) opacity = 0.1f;
    if (opacity > 1.0f) opacity = 1.0f;
    g_user_opacity = opacity;
}

float touch_overlay_get_scale(void) { return g_user_scale; }
void touch_overlay_set_scale(float scale) {
    if (scale < 0.5f) scale = 0.5f;
    if (scale > 2.0f) scale = 2.0f;
    g_user_scale = scale;
}

bool touch_overlay_get_haptics(void) { return g_user_haptics; }
void touch_overlay_set_haptics(bool enabled) { g_user_haptics = enabled; }

void touch_overlay_get_offsets(float *lx, float *ly, float *rx, float *ry, float *fx, float *fy, float *dx, float *dy) {
    if (lx) *lx = g_lstick_x;
    if (ly) *ly = g_lstick_y;
    if (rx) *rx = g_rstick_x;
    if (ry) *ry = g_rstick_y;
    if (fx) *fx = g_face_x;
    if (fy) *fy = g_face_y;
    if (dx) *dx = g_dpad_x;
    if (dy) *dy = g_dpad_y;
}

void touch_overlay_set_offsets(float lx, float ly, float rx, float ry, float fx, float fy, float dx, float dy) {
    g_lstick_x = lx;
    g_lstick_y = ly;
    g_rstick_x = rx;
    g_rstick_y = ry;
    g_face_x = fx;
    g_face_y = fy;
    g_dpad_x = dx;
    g_dpad_y = dy;
}

float touch_overlay_get_safe_inset(void) { return g_safe_inset; }
void touch_overlay_set_safe_inset(float inset) {
    if (inset < 0.0f) inset = 0.0f;
    if (inset > 120.0f) inset = 120.0f;
    g_safe_inset = inset;
}

void touch_overlay_reset_offsets(void) {
    g_safe_inset = 0.0f;
    g_lstick_x = g_lstick_y = 0.0f;
    g_rstick_x = g_rstick_y = 0.0f;
    g_face_x = g_face_y = 0.0f;
    g_dpad_x = g_dpad_y = 0.0f;
}

static inline ImU32 modulate_alpha(ImU32 col, float factor) {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(col);
    c.w *= factor;
    return ImGui::ColorConvertFloat4ToU32(c);
}

void touch_overlay_init(void) {
    memset(g_fingers, 0, sizeof(g_fingers));
    memset(g_hold_until, 0, sizeof(g_hold_until));
    g_active_buttons = 0;
    g_stick_lx = g_stick_ly = 0;
    g_stick_rx = g_stick_ry = 0;
    touch_set_buttons(0);
    touch_set_sticks(0, 0, 0, 0);
}

bool touch_overlay_is_enabled(void) {
    return g_enabled;
}

void touch_overlay_set_enabled(bool enabled) {
#ifdef SKY_XR
    enabled = false;   // (never in the headset build, whatever the saved setting says)
#endif
    g_enabled = enabled;
    if (!enabled) {
        touch_overlay_init();
    }
}

bool touch_overlay_get_auto_hide(void) {
    return g_auto_hide;
}

void touch_overlay_set_auto_hide(bool auto_hide) {
    g_auto_hide = auto_hide;
}

static inline float dist_sq(float x1, float y1, float x2, float y2) {
    float dx = x1 - x2;
    float dy = y1 - y2;
    return dx * dx + dy * dy;
}

static int hit_test(float px, float py, float W, float H, float s) {
    s *= g_user_scale;
    // 1. Left Stick (Base center)
    float lx = (140.0f + g_lstick_x + g_safe_inset) * s, ly = (H - 140.0f * s) + g_lstick_y * s, lr = 90.0f * s;
    if (dist_sq(px, py, lx, ly) <= lr * lr) return CTRL_LSTICK;

    // 2. Right Stick (Base center)
    float rx = (W - (280.0f + g_safe_inset) * s) + g_rstick_x * s, ry = (H - 140.0f * s) + g_rstick_y * s, rr = 80.0f * s;
    if (dist_sq(px, py, rx, ry) <= rr * rr) return CTRL_RSTICK;

    // 3. Face buttons (A, B, X, Y)
    float fcx = (W - (110.0f + g_safe_inset) * s) + g_face_x * s, fcy = (H - 140.0f * s) + g_face_y * s;
    float foff = 46.0f * s, fr = 32.0f * s;
    if (dist_sq(px, py, fcx + foff, fcy) <= fr * fr) return BTN_A;
    if (dist_sq(px, py, fcx, fcy + foff) <= fr * fr) return BTN_B;
    if (dist_sq(px, py, fcx, fcy - foff) <= fr * fr) return BTN_X;
    if (dist_sq(px, py, fcx - foff, fcy) <= fr * fr) return BTN_Y;

    // 4. D-Pad (Up, Down, Left, Right)
    float dcx = (140.0f + g_dpad_x + g_safe_inset) * s, dcy = (H - 290.0f * s) + g_dpad_y * s;
    float doff = 42.0f * s, dr = 28.0f * s;
    if (dist_sq(px, py, dcx, dcy - doff) <= dr * dr) return BTN_UP;
    if (dist_sq(px, py, dcx, dcy + doff) <= dr * dr) return BTN_DOWN;
    if (dist_sq(px, py, dcx - doff, dcy) <= dr * dr) return BTN_LEFT;
    if (dist_sq(px, py, dcx + doff, dcy) <= dr * dr) return BTN_RIGHT;

    // 5. Shoulder buttons: L / R in the corners, ZL / ZR under them (the game's hearts sit right of the corner)
    float sh_w = 90.0f * s, sh_h = 42.0f * s, inset = 30.0f + g_safe_inset;
    float yl = 30.0f * s, yz = 82.0f * s;
    if (px >= inset * s && px <= inset * s + sh_w) {
        if (py >= yl && py <= yl + sh_h) return BTN_L;
        if (py >= yz && py <= yz + sh_h) return BTN_ZL;
    }
    if (px >= W - inset * s - sh_w && px <= W - inset * s) {
        if (py >= yl && py <= yl + sh_h) return BTN_R;
        if (py >= yz && py <= yz + sh_h) return BTN_ZR;
    }

    // 6. Utility (Minus, Menu, Plus)
    float ut_r = 26.0f * s;
    if (dist_sq(px, py, W * 0.40f, 40.0f * s) <= ut_r * ut_r) return BTN_MINUS;
    if (dist_sq(px, py, W * 0.60f, 40.0f * s) <= ut_r * ut_r) return BTN_PLUS;
    if (dist_sq(px, py, W * 0.50f, 40.0f * s) <= ut_r * ut_r) return CTRL_MENU;

    // 7. Free screen: left part = floating move stick, right part = floating sword stick
    if (py > 90.0f * s) {
        if (px < W * 0.38f) return CTRL_FLOATL;
        if (px > W * 0.45f) return CTRL_FLOATR;
    }
    return -1;
}

static void update_state(float W, float H, float s) {
    s *= g_user_scale;
    uint64_t buttons = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;

    float l_cx = (140.0f + g_lstick_x + g_safe_inset) * s, l_cy = (H - 140.0f * s) + g_lstick_y * s, l_r = 75.0f * s;
    float r_cx = (W - (280.0f + g_safe_inset) * s) + g_rstick_x * s, r_cy = (H - 140.0f * s) + g_rstick_y * s, r_r = 65.0f * s;

    for (int i = 0; i < MAX_FINGERS; i++) {
        if (!g_fingers[i].active) continue;
        int cid = g_fingers[i].control_id;
        if (cid >= 0 && cid < 16) {
            buttons |= (1ull << cid);
        } else if (cid == CTRL_LSTICK || cid == CTRL_FLOATL || cid == CTRL_RSTICK || cid == CTRL_FLOATR) {
            bool left = cid == CTRL_LSTICK || cid == CTRL_FLOATL;
            bool fl = cid == CTRL_FLOATL || cid == CTRL_FLOATR;
            float cx = fl ? g_fingers[i].start_x : left ? l_cx : r_cx;
            float cy = fl ? g_fingers[i].start_y : left ? l_cy : r_cy;
            float rad = fl ? 60.0f * s : left ? l_r : r_r;
            float dx = g_fingers[i].current_x - cx;
            float dy = g_fingers[i].current_y - cy;
            float len = sqrtf(dx * dx + dy * dy);
            float deadzone = (fl && !left ? 0.06f : 0.12f) * rad;
            int32_t ox = 0, oy = 0;
            if (len > deadzone) {
                float norm_len = (len - deadzone) / (rad - deadzone);
                if (norm_len > 1.0f) norm_len = 1.0f;
                ox = (int32_t)(dx / len * norm_len * 32767.0f);
                oy = (int32_t)(-dy / len * norm_len * 32767.0f);  // Switch convention: up is positive
            }
            if (left) lx = ox, ly = oy;
            else rx = ox, ry = oy;
        }
    }

    uint64_t tnow = SDL_GetTicks();
    for (int b = 0; b < 16; b++)
        if (tnow < g_hold_until[b]) buttons |= (1ull << b);
    if (SDL_GetTicks() < g_stick_click_until && g_stick_clicked_btn >= 0) {
        buttons |= (1ull << g_stick_clicked_btn);
    }

    g_active_buttons = buttons;
    g_stick_lx = lx;
    g_stick_ly = ly;
    g_stick_rx = rx;
    g_stick_ry = ry;

    touch_set_buttons(buttons);
    touch_set_sticks(lx, ly, rx, ry);
}

bool touch_overlay_handle_event(const SDL_Event *e) {
    if (!g_enabled) return false;
    if (g_auto_hide && input_has_gamepad()) return false;
    if (menu_input_captured()) {  // the menu has the touches (as mouse clicks): let go of everything held
        if (g_active_buttons || g_stick_lx || g_stick_ly || g_stick_rx || g_stick_ry) touch_overlay_init();
        return false;
    }

    float W = g_cur_w, H = g_cur_h;
    float s = g_base_s > 0 ? g_base_s : base_scale(H);

    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN: {
        float px = e->tfinger.x * W;
        float py = e->tfinger.y * H;
        int cid = hit_test(px, py, W, H, s);
        if (getenv("SSHD_TOUCH_LOG")) fprintf(stderr, "[touch] down %.0f,%.0f of %.0fx%.0f s=%.2f -> control %d\n", px, py, W, H, s, cid);
        if (cid < 0) return false;

        trigger_touch_haptic();

        if (cid == CTRL_MENU) {
            menu_toggle();
            return true;
        }

        if (cid == CTRL_LSTICK) {
            uint64_t now = SDL_GetTicks();
            if (now - g_last_lstick_tap < 350) {
                g_stick_clicked_btn = BTN_LSTICK;
                g_stick_click_until = now + 180;
                g_last_lstick_tap = 0;
            } else {
                g_last_lstick_tap = now;
            }
        } else if (cid == CTRL_RSTICK) {
            uint64_t now = SDL_GetTicks();
            if (now - g_last_rstick_tap < 350) {
                g_stick_clicked_btn = BTN_RSTICK;
                g_stick_click_until = now + 180;
                g_last_rstick_tap = 0;
            } else {
                g_last_rstick_tap = now;
            }
        }

        for (int i = 0; i < MAX_FINGERS; i++) {
            if (!g_fingers[i].active) {
                g_fingers[i].id = e->tfinger.fingerID;
                g_fingers[i].start_x = px;
                g_fingers[i].start_y = py;
                g_fingers[i].current_x = px;
                g_fingers[i].current_y = py;
                g_fingers[i].control_id = cid;
                g_fingers[i].active = true;
                break;
            }
        }
        update_state(W, H, s);
        return true;
    }
    case SDL_EVENT_FINGER_MOTION: {
        float px = e->tfinger.x * W;
        float py = e->tfinger.y * H;
        bool found = false;
        for (int i = 0; i < MAX_FINGERS; i++) {
            if (g_fingers[i].active && g_fingers[i].id == e->tfinger.fingerID) {
                g_fingers[i].current_x = px;
                g_fingers[i].current_y = py;
                found = true;
                break;
            }
        }
        if (found) {
            update_state(W, H, s);
            return true;
        }
        return false;
    }
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED: {
        bool found = false;
        for (int i = 0; i < MAX_FINGERS; i++) {
            if (g_fingers[i].active && g_fingers[i].id == e->tfinger.fingerID) {
                g_fingers[i].active = false;
                if (g_fingers[i].control_id >= 0 && g_fingers[i].control_id < 16)
                    g_hold_until[g_fingers[i].control_id] = SDL_GetTicks() + TAP_HOLD_MS;
                found = true;
                break;
            }
        }
        if (found) {
            update_state(W, H, s);
            return true;
        }
        return false;
    }
    default:
        break;
    }
    return false;
}

static void draw_btn(ImDrawList *dl, float cx, float cy, float r, const char *label, bool active, ImU32 col_active) {
    ImU32 bg = active ? col_active : IM_COL32(30, 30, 30, 110);
    ImU32 border = active ? IM_COL32(255, 255, 255, 220) : IM_COL32(200, 200, 200, 130);
    bg = modulate_alpha(bg, g_user_opacity);
    border = modulate_alpha(border, g_user_opacity);
    dl->AddCircleFilled(ImVec2(cx, cy), r, bg);
    dl->AddCircle(ImVec2(cx, cy), r, border, 0, 2.0f);

    ImVec2 txt_sz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(cx - txt_sz.x * 0.5f, cy - txt_sz.y * 0.5f), modulate_alpha(IM_COL32(255, 255, 255, 220), g_user_opacity), label);
}

static void draw_capsule_btn(ImDrawList *dl, float x, float y, float w, float h, const char *label, bool active) {
    ImU32 bg = active ? IM_COL32(236, 194, 84, 180) : IM_COL32(30, 30, 30, 110);
    ImU32 border = active ? IM_COL32(255, 255, 255, 220) : IM_COL32(200, 200, 200, 130);
    bg = modulate_alpha(bg, g_user_opacity);
    border = modulate_alpha(border, g_user_opacity);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), bg, h * 0.5f);
    dl->AddRect(ImVec2(x, y), ImVec2(x + w, y + h), border, h * 0.5f, 0, 2.0f);

    ImVec2 txt_sz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(x + (w - txt_sz.x) * 0.5f, y + (h - txt_sz.y) * 0.5f), modulate_alpha(IM_COL32(255, 255, 255, 220), g_user_opacity), label);
}

void touch_overlay_render(float display_w, float display_h, float scale) {
    if (!g_enabled) return;
    if (g_auto_hide && input_has_gamepad()) return;

    g_cur_w = display_w;
    g_cur_h = display_h;
    (void)scale;
    float W = display_w, H = display_h;
    g_base_s = base_scale(H);
    float s = g_base_s * g_user_scale;
    update_state(W, H, g_base_s);  // (lets the tap holds run out)

    ImDrawList *dl = ImGui::GetForegroundDrawList();

    // floating sticks: base where the finger went down, thumb under it
    for (int i = 0; i < MAX_FINGERS; i++) {
        if (!g_fingers[i].active) continue;
        int cid = g_fingers[i].control_id;
        if (cid != CTRL_FLOATL && cid != CTRL_FLOATR) continue;
        float r = 60.0f * s;
        float dx = g_fingers[i].current_x - g_fingers[i].start_x, dy = g_fingers[i].current_y - g_fingers[i].start_y;
        float len = sqrtf(dx * dx + dy * dy);
        if (len > r) dx *= r / len, dy *= r / len;
        ImVec2 c(g_fingers[i].start_x, g_fingers[i].start_y);
        dl->AddCircleFilled(c, r, modulate_alpha(IM_COL32(25, 25, 25, 80), g_user_opacity));
        dl->AddCircle(c, r, modulate_alpha(IM_COL32(180, 180, 180, 100), g_user_opacity), 0, 2.0f);
        dl->AddCircleFilled(ImVec2(c.x + dx, c.y + dy), 28.0f * s, modulate_alpha(IM_COL32(200, 200, 200, 140), g_user_opacity));
    }

    // 1. Left Analog Stick (Movement)
    float lx = (140.0f + g_lstick_x + g_safe_inset) * s, ly = (H - 140.0f * s) + g_lstick_y * s, lr = 75.0f * s;
    dl->AddCircleFilled(ImVec2(lx, ly), lr, modulate_alpha(IM_COL32(25, 25, 25, 80), g_user_opacity));
    dl->AddCircle(ImVec2(lx, ly), lr, modulate_alpha(IM_COL32(180, 180, 180, 100), g_user_opacity), 0, 2.0f);

    float thumb_lx = lx + ((float)g_stick_lx / 32767.0f) * lr;
    float thumb_ly = ly - ((float)g_stick_ly / 32767.0f) * lr;
    dl->AddCircleFilled(ImVec2(thumb_lx, thumb_ly), 32.0f * s, modulate_alpha(IM_COL32(200, 200, 200, 140), g_user_opacity));
    dl->AddCircle(ImVec2(thumb_lx, thumb_ly), 32.0f * s, modulate_alpha(IM_COL32(255, 255, 255, 200), g_user_opacity), 0, 2.0f);

    // 2. Right Analog Stick (Camera / Sword)
    float rx = (W - (280.0f + g_safe_inset) * s) + g_rstick_x * s, ry = (H - 140.0f * s) + g_rstick_y * s, rr = 65.0f * s;
    dl->AddCircleFilled(ImVec2(rx, ry), rr, modulate_alpha(IM_COL32(25, 25, 25, 80), g_user_opacity));
    dl->AddCircle(ImVec2(rx, ry), rr, modulate_alpha(IM_COL32(180, 180, 180, 100), g_user_opacity), 0, 2.0f);

    float thumb_rx = rx + ((float)g_stick_rx / 32767.0f) * rr;
    float thumb_ry = ry - ((float)g_stick_ry / 32767.0f) * rr;
    dl->AddCircleFilled(ImVec2(thumb_rx, thumb_ry), 28.0f * s, modulate_alpha(IM_COL32(200, 200, 200, 140), g_user_opacity));
    dl->AddCircle(ImVec2(thumb_rx, thumb_ry), 28.0f * s, modulate_alpha(IM_COL32(255, 255, 255, 200), g_user_opacity), 0, 2.0f);

    // 3. Face buttons (A, B, X, Y)
    float fcx = (W - (110.0f + g_safe_inset) * s) + g_face_x * s, fcy = (H - 140.0f * s) + g_face_y * s;
    float foff = 46.0f * s, fr = 26.0f * s;
    draw_btn(dl, fcx + foff, fcy, fr, "A", (g_active_buttons & (1ull << BTN_A)) != 0, IM_COL32(230, 50, 50, 190));
    draw_btn(dl, fcx, fcy + foff, fr, "B", (g_active_buttons & (1ull << BTN_B)) != 0, IM_COL32(230, 180, 40, 190));
    draw_btn(dl, fcx, fcy - foff, fr, "X", (g_active_buttons & (1ull << BTN_X)) != 0, IM_COL32(50, 120, 230, 190));
    draw_btn(dl, fcx - foff, fcy, fr, "Y", (g_active_buttons & (1ull << BTN_Y)) != 0, IM_COL32(40, 190, 80, 190));

    // 4. D-Pad (Up, Down, Left, Right)
    float dcx = (140.0f + g_dpad_x + g_safe_inset) * s, dcy = (H - 290.0f * s) + g_dpad_y * s;
    float doff = 42.0f * s, dr = 24.0f * s;
    draw_btn(dl, dcx, dcy - doff, dr, "^", (g_active_buttons & (1ull << BTN_UP)) != 0, IM_COL32(236, 194, 84, 180));
    draw_btn(dl, dcx, dcy + doff, dr, "v", (g_active_buttons & (1ull << BTN_DOWN)) != 0, IM_COL32(236, 194, 84, 180));
    draw_btn(dl, dcx - doff, dcy, dr, "<", (g_active_buttons & (1ull << BTN_LEFT)) != 0, IM_COL32(236, 194, 84, 180));
    draw_btn(dl, dcx + doff, dcy, dr, ">", (g_active_buttons & (1ull << BTN_RIGHT)) != 0, IM_COL32(236, 194, 84, 180));

    // 5. Shoulder buttons (L / R in the corners, ZL / ZR under them)
    float sh_w = 90.0f * s, sh_h = 38.0f * s, inset = (30.0f + g_safe_inset) * s;
    draw_capsule_btn(dl, inset, 30.0f * s, sh_w, sh_h, "L", (g_active_buttons & (1ull << BTN_L)) != 0);
    draw_capsule_btn(dl, inset, 82.0f * s, sh_w, sh_h, "ZL", (g_active_buttons & (1ull << BTN_ZL)) != 0);
    draw_capsule_btn(dl, W - inset - sh_w, 30.0f * s, sh_w, sh_h, "R", (g_active_buttons & (1ull << BTN_R)) != 0);
    draw_capsule_btn(dl, W - inset - sh_w, 82.0f * s, sh_w, sh_h, "ZR", (g_active_buttons & (1ull << BTN_ZR)) != 0);

    // 6. Utility (Minus, Menu, Plus)
    float ut_r = 22.0f * s;
    draw_btn(dl, W * 0.40f, 40.0f * s, ut_r, "-", (g_active_buttons & (1ull << BTN_MINUS)) != 0, IM_COL32(236, 194, 84, 180));
    draw_btn(dl, W * 0.60f, 40.0f * s, ut_r, "+", (g_active_buttons & (1ull << BTN_PLUS)) != 0, IM_COL32(236, 194, 84, 180));
    draw_btn(dl, W * 0.50f, 40.0f * s, ut_r, "M", false, IM_COL32(236, 194, 84, 180));
}

// The renderer draws the overlay only when it is wanted (menu.mm skips the whole ImGui pass otherwise).
extern "C" bool touch_overlay_wanted(void) {
    return g_enabled && !(g_auto_hide && input_has_gamepad());
}
