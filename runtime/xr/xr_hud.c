// sshd-quest VR: HUD depth (see xr_hud.h for the recognition rule).
// Depth math: a point D game units in front of the eye, eye offset x_e (view space, E[0][3] = -x_e), projects to
// NDC x = P00 * (x + E03) / D, so the disparity of a fixed-depth plane is E03 * P00 / D in NDC per eye (+ for the left
// eye, E03 = +ipd/2). The HUD ortho has w = 1, so adding that to row 0's translation column (P[0][3]) moves every
// vertex by it. D = metres * 100 (game units ~ cm: the IPD 6.4 is 6.4 cm). Between the eyes the HUD differs by
// ipd * P00 / D NDC = ipd/D * P00 * (image width / 2) pixels: 6.4 / 200 * 0.9727 * 960 = 29.9 px at 1920 wide.
#include "xr_hud.h"
#include "../settings.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xr_eye.h"
#include "xr_hudpanel.h"
#include "xr_comfort.h"
#include "xr_view.h"
#include "../rt.h"

static void diag(int idx, const float *u, uint64_t size, unsigned rt_w, unsigned rt_h) {
    static long at = -2;
    if (at == -2) { const char *e = getenv("LARECOMP_SSHD_HUD_LOG"); at = e ? atol(e) : -1; }
    if (at < 0) return;
    extern uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    static uint64_t cur; static int n;
    if (f < (uint64_t)at || f >= (uint64_t)at + 2) return;
    if (f != cur) { cur = f; n = 0; }
    if (n++ < 400)
        LOG("[hud] f%llu #%d idx %d rt %ux%u size %llu: %9.5f %9.5f %9.5f %9.5f | %9.5f %9.5f %9.5f %9.5f | %9.5f %9.5f %9.5f %9.5f | %9.5f %9.5f %9.5f %9.5f\n",
            (unsigned long long)f, n, idx, rt_w, rt_h, (unsigned long long)size, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

// The recognition rule (see xr_hud.h): 0 = not a HUD draw, 1 = a HUD draw after the 3D pass, 2 = a menu's (no main camera for 3+ presents).
int xr_hud_match(const float *u, uint64_t size, unsigned rt_w, unsigned rt_h, float *p00, float *eye_x) {
    return xr_hud_match_eye(0, u, size, rt_w, rt_h, p00, eye_x);
}
// (multiview: the main camera of that eye - xr_eye_main_state_eye)
int xr_hud_match_eye(int eye, const float *u, uint64_t size, unsigned rt_w, unsigned rt_h, float *p00, float *eye_x) {
    unsigned mw, mh;
    int state = xr_eye_main_state_eye(eye, p00, &mw, &mh, eye_x);
    if (!state || rt_w != mw || rt_h != mh || size < 64) return 0;
    // orthographic, centred, no rotation
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1) return 0;
    if (fabsf(u[0]) < 1e-5f || fabsf(u[5]) < 1e-5f || fabsf(u[1]) > 1e-6f || fabsf(u[4]) > 1e-6f || fabsf(u[2]) > 1e-6f || fabsf(u[6]) > 1e-6f) return 0;
    if (fabsf(u[3]) > 1e-3f || fabsf(u[7]) > 1e-3f) return 0;  // corner-origin full-screen passes
    return state;
}

// Readable small text (play tests: the rupee count, the D-pad "Help" and the "Examine" prompt were a few pixels tall in the headset; the HUD's
// overall place and size are hand tuned and stay). The HUD is nn::ui2d / nw4r layout: 608 x 456 units about the centre, one draw per pane, the pane's
// matrix (3x4, floats 16..27 of the same constant buffer) giving its centre. Corner groups and the prompt are each enlarged about their OWN anchor, so nothing
// else moves: the panes of a group keep their places relative to each other, and the anchors are on the group's outer side, so it grows toward the open middle.
// The hearts (top left) are not touched. The width gets an extra factor: the game draws every pane 0.75 as wide (its 16:9 correction of the 4:3 layout), which
// only comes out right on a 16:9 screen; in an eye image it made the glyphs tall and thin.
//   LARECOMP_SSHD_HUD_TEXT_SCALE (height factor, default 1.5; 1 = as before), LARECOMP_SSHD_HUD_TEXT_WIDE (the extra width factor; default: from the eye's field).
extern int xr_view_state_int(void);   // runtime/xr/xr_view.c (XV_PLAY = 0)
static void hud_group_scale(int eye, const float *src, float *o, float kx, float ky) {
    static float g = -1, wide = -1;
    if (g < 0) {
        const char *a = getenv("LARECOMP_SSHD_HUD_TEXT_SCALE"), *b = getenv("LARECOMP_SSHD_HUD_TEXT_WIDE");
        g = a && atof(a) >= 0.8 && atof(a) <= 2.5 ? (float)atof(a) : 1.5f;
        wide = b && atof(b) >= 0.5 && atof(b) <= 2.5 ? (float)atof(b) : 0.0f;
    }
    if (g == 1.0f || xr_view_state_int() != 0) return;   // (play only: in a conversation or a shop the message window reaches into the corners)
    const float x = src[19], y = src[23];                // the pane's centre, layout units (y up)
    if (fabsf(x) > 320 || fabsf(y) > 240) return;        // (full-screen panes: vignettes, bars)
    float ax, ay;
    if (x < -180 && y < -40) ax = -305, ay = -155;       // lower left: D-pad and its hint, the pouch item, the rupee counter
    else if (fabsf(x) < 100 && y < -130) ax = 0, ay = -192;   // the action prompt ("Examine")
    else if (x > 150 && y < -60) ax = 300, ay = -195;    // lower right
    else if (x > 150 && y > 60) ax = 300, ay = 198;      // upper right: item / button hints
    else return;
    float w = wide;
    if (w == 0.0f) {
        float f[4];
        xr_comfort_image_field(eye, f);
        const float ux = kx * (f[0] + f[1]) / 608.0f, uy = ky * (f[2] + f[3]) / 456.0f;   // tangent per layout unit
        w = ux > 1e-6f ? (4.0f / 3.0f) * uy / ux : 1.0f;
        if (w < 1.0f) w = 1.0f;
        if (w > 1.7f) w = 1.7f;
    }
    const float gx = g * w;
    o[3] += o[0] * (1.0f - gx) * ax;
    o[7] += o[5] * (1.0f - g) * ay;
    o[0] *= gx;
    o[5] *= g;
}

// The in-eye HUD's place: the env wins, else the VR menu's settings (skyrecomp.ini vr_hud_*). ky: 0.76 of kx unless set (the Quest default).
// A stream host takes the headset's own values instead (xr_hud_remote), so its eye pictures lay the HUD out as the headset would.
static float g_rkx, g_rky, g_rup, g_rdepth;   // written by the stream's receive thread; g_rkx 0 = none
void xr_hud_remote(float kx, float ky, float up, float depth_m) { g_rky = ky, g_rup = up, g_rdepth = depth_m, g_rkx = kx; }
static float env_num(const char *name, float lo, float hi, float none) { const char *e = getenv(name); float v = e ? (float)atof(e) : none; return e && v > lo && v <= hi ? v : none; }
void xr_hud_own(float *kx, float *ky, float *up, float *depth_m) {
    const float sx = env_num("LARECOMP_SSHD_HUD_EYE_SCALE", 0.2f, 1.5f, 0), sy = env_num("LARECOMP_SSHD_HUD_EYE_SCALE_Y", 0.2f, 1.5f, 0), d = env_num("LARECOMP_SSHD_HUD_DEPTH_M", 0.05f, 100.0f, 0);
    const float k = sx > 0 ? sx : g_settings.vr_hud_scale < 0.2f ? 0.2f : g_settings.vr_hud_scale > 1.5f ? 1.5f : g_settings.vr_hud_scale;
    const float tall = g_settings.vr_hud_tall > 0.2f && g_settings.vr_hud_tall <= 1.5f ? g_settings.vr_hud_tall : 0.76f;
    *kx = k, *ky = sy > 0 ? sy : k * tall;
    *up = getenv("LARECOMP_SSHD_HUD_EYE_UP") ? (float)atof(getenv("LARECOMP_SSHD_HUD_EYE_UP")) : g_settings.vr_hud_up;
    *depth_m = d > 0 ? d : g_settings.vr_hud_depth > 0.05f ? g_settings.vr_hud_depth : 2.0f;
}

bool xr_hud_patch_cbuf0(int idx, const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h) {
    return xr_hud_patch_cbuf0_eye(0, idx, src, size, dst, cap, rt_w, rt_h);
}
bool xr_hud_patch_cbuf0_eye(int eye, int idx, const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h) {
    // (the VR menu's HUD depth / scale / raise are live: skyrecomp.ini vr_hud_*; the env vars win)
    static float depth_env = -1;
    static bool depth_off;
    if (depth_env < 0) {
        const char *off = getenv("LARECOMP_SSHD_HUD_DEPTH"), *d = getenv("LARECOMP_SSHD_HUD_DEPTH_M");
        depth_off = off && atoi(off) == 0;
        depth_env = d && atof(d) > 0.05 ? (float)atof(d) : 0.0f;
    }
    float depth_m = depth_off ? 0 : depth_env > 0 ? depth_env : g_settings.vr_hud_depth > 0.05f ? g_settings.vr_hud_depth : 2.0f;
    const float *u = (const float *)src;
    if (size >= 64) diag(idx, u, size, rt_w, rt_h);
    const float rkx = g_rkx;   // (a headset being streamed to: its values)
    if (rkx > 0 && !depth_off) depth_m = g_rdepth;
    if (depth_m == 0 || idx != 0 || size < 64 || size > cap) return false;
    if (xr_hudpanel_active()) return false;  // (the HUD goes to its own panel image: both eyes the same, placed by the compositor)
    float p00, eye_x;
    int state = xr_hud_match_eye(eye, u, size, rt_w, rt_h, &p00, &eye_x);
    if (!state) return false;
    float shift = eye_x * p00 / (depth_m * 100.0f);
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[xr_hud] HUD depth on: %.2f m, shift %+.5f NDC per eye (P00 %.4f, eye offset %+.2f units); LARECOMP_SSHD_HUD_DEPTH=0 turns it off\n",
            depth_m, shift, p00, eye_x);
    }
    memcpy(dst, src, size);
    // Quest 3 play test: the HUD and message box sat at the lens edges (they should be nearer the
    // centre). In the eye images the gameplay HUD layer is shrunk toward the view centre and raised:
    //   LARECOMP_SSHD_HUD_EYE_SCALE (default 0.72; 1 = the game's own layout), LARECOMP_SSHD_HUD_EYE_UP (NDC, default 0.10; the sign
    //   follows the ortho's y axis so positive is always up on screen).
    static int ku_env = -1;
    static float k_env, up_env;
    if (ku_env < 0) {
        const char *e = getenv("LARECOMP_SSHD_HUD_EYE_SCALE"), *f = getenv("LARECOMP_SSHD_HUD_EYE_UP");
        ku_env = (e ? 1 : 0) | (f ? 2 : 0);
        k_env = e && atof(e) > 0.2 && atof(e) <= 1.5 ? (float)atof(e) : 0.72f;
        up_env = f ? (float)atof(f) : 0.10f;
        LOG("[xr_hud] in-eye HUD scale %.2f, raised %.2f NDC (VR menu / LARECOMP_SSHD_HUD_EYE_SCALE / _UP)\n", (ku_env & 1) ? k_env : g_settings.vr_hud_scale, (ku_env & 2) ? up_env : g_settings.vr_hud_up);
    }
    float k = (ku_env & 1) ? k_env : g_settings.vr_hud_scale < 0.2f ? 0.2f : g_settings.vr_hud_scale > 1.5f ? 1.5f : g_settings.vr_hud_scale;
    float up = (ku_env & 2) ? up_env : g_settings.vr_hud_up;
    extern bool xr_view_screen_mode(void);
    const bool world = state == 1 && !xr_view_screen_mode();   // (the flat screen - title, file select, menus - is shown as the game drew it)
    if (world) {
        float *o = (float *)dst;
        static float ky = -1;   // LARECOMP_SSHD_HUD_EYE_SCALE_Y: the height on its own (default = the scale; lower values compress it height-wise)
        if (ky < 0) { const char *e = getenv("LARECOMP_SSHD_HUD_EYE_SCALE_Y"); ky = e && atof(e) > 0.2 && atof(e) <= 1.5 ? (float)atof(e) : 0; }
#ifdef SKY_XR
        const float kh = ky > 0 ? ky : k * (g_settings.vr_hud_tall > 0.2f && g_settings.vr_hud_tall <= 1.5f ? g_settings.vr_hud_tall : 0.76f);   // the Quest default: the HUD a bit flatter than wide (tuned 0.50 x 0.38), and the slider moves both
#else
        const float kh = ky > 0 ? ky : k;
#endif
        const float hx = rkx > 0 ? rkx : k, hy = rkx > 0 ? g_rky : kh, hu = rkx > 0 ? g_rup : up;
        if (size >= 28 * sizeof(float)) hud_group_scale(eye, u, o, hx, hy);
        o[0] *= hx; o[5] *= hy; o[3] *= hx; o[7] *= hy;
        o[7] += (o[5] < 0 ? -hu : hu);
    }
    ((float *)dst)[3] += shift;
    {   // the per-eye fit's off-centre view (xr_eye_fit_center): the HUD follows straight ahead in each eye. LARECOMP_SSHD_HUD_EYE_FIT=<k> (1 default, -1 flips, 0 off)
        static float fk = -9;
        if (fk == -9) { const char *e = getenv("LARECOMP_SSHD_HUD_EYE_FIT"); fk = e ? (float)atof(e) : 1.0f; }
        extern bool xr_eye_fit_center(int eye, float *ox, float *oy);
        float ox, oy;
        if (fk != 0 && world && xr_eye_fit_center(eye, &ox, &oy)) {
            ((float *)dst)[3] += fk * ox, ((float *)dst)[7] += fk * oy;
            static int said[2];
            if (!said[eye ? 1 : 0]++) LOG("[xr_hud] eye %d: HUD moved to the eye's straight ahead %+.3f, %+.3f NDC (x%.1f; LARECOMP_SSHD_HUD_EYE_FIT)\n", eye, fk * ox, fk * oy, fk);
        }
    }
    // Menus: the room snapshot behind them is a full-screen layout pane with this same ortho, so it would show an edge
    // (the clear colour) on one side. Widen the whole menu layer by |shift| about the centre: the pane's edge at
    // +-1 lands at +-(1 + |s|) + s, which covers +-1 for both signs (menu elements grow ~1.7%, the same in both eyes).
    // (Gameplay HUD is not widened: its corner elements would move ~16 px.)
    if (state == 2) ((float *)dst)[0] *= 1.0f + fabsf(shift);
    return true;
}
