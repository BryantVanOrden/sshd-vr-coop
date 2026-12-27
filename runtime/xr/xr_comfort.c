// sshd-quest VR: the comfortable view (see xr_comfort.h).
#include "xr_comfort.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_eye.h"
#include "xr_fov.h"
#include "xr_firstperson.h"

#define DEG 0.01745329252f
#define RAD 57.29577951f

static struct { bool init, on; float screen_deg, overlay_deg, hud_h, hud_v; bool hud_low; float lens[4]; float mask_n; } C;
// (render thread: a shared pair, set by the game thread with the next frame's head latch)
#include "../nvn/render_thread.h"
static struct { float fov[2][4]; bool have; atomic_int wide; } g_comfort_sh[2];   // the runtime's per-eye field (tangents); have: valid
RTHR_SHARE_CTOR(g_comfort_sh, false)
#define g_fov (g_comfort_sh[rthr_side()].fov)
#define g_have (g_comfort_sh[rthr_side()].have)
#define g_wide (g_comfort_sh[rthr_side()].wide)

static void init(void) {
    C.init = true;
    const char *e;
    C.on = !((e = getenv("LARECOMP_SSHD_COMFORT")) && atoi(e) == 0);
    C.screen_deg = (e = getenv("LARECOMP_SSHD_COMFORT_SCREEN_DEG")) && atof(e) > 5 ? (float)atof(e) : 60.0f;
    C.overlay_deg = (e = getenv("LARECOMP_SSHD_COMFORT_OVERLAY_DEG")) && atof(e) > 5 ? (float)atof(e) : 60.0f;
    C.hud_h = (e = getenv("LARECOMP_SSHD_COMFORT_HUD_H_DEG")) && atof(e) > 3 ? (float)atof(e) : 18.0f;   // (tuned on a Quest 3 to stay readable: 18 x 13, centred, 2.5 m)
    C.hud_v = (e = getenv("LARECOMP_SSHD_COMFORT_HUD_V_DEG")) && atof(e) > 3 ? (float)atof(e) : 13.0f;
    C.hud_low = (e = getenv("LARECOMP_SSHD_COMFORT_HUD_LOW")) && atoi(e) != 0;
    float d[4] = {54, 40, 44, 55};   // Quest 3, left eye: out (left) 54, in (right) 40, up 44, down 55 (measured)
    if ((e = getenv("LARECOMP_SSHD_LENS_FOV"))) { float a, b, c, f; if (sscanf(e, "%f,%f,%f,%f", &a, &b, &c, &f) == 4 && a > 5 && b > 5 && c > 5 && f > 5) d[0] = a, d[1] = b, d[2] = c, d[3] = f; }
    for (int i = 0; i < 4; i++) C.lens[i] = tanf(d[i] * DEG);
    C.mask_n = 0;
    if ((e = getenv("LARECOMP_SSHD_LENS_MASK")) && atoi(e) != 0) {
        C.mask_n = 4.0f;   // a squircle: corners cut, the middle of the edges kept
        if ((e = getenv("LARECOMP_SSHD_LENS_MASK_N")) && atof(e) >= 2) C.mask_n = (float)atof(e);
    }
    LOG("[xr_comfort] %s: screen %.0f deg wide, overlays %.0f deg, HUD +-%.0f x +-%.0f deg%s; default lens field (left eye) %.0f out / %.0f in / %.0f up / %.0f down deg; lens mask %s\n",
        C.on ? "on" : "OFF (LARECOMP_SSHD_COMFORT=0)", (double)C.screen_deg, (double)C.overlay_deg, (double)C.hud_h, (double)C.hud_v, C.hud_low ? " (hung low)" : "",
        (double)d[0], (double)d[1], (double)d[2], (double)d[3], C.mask_n > 0 ? "on" : "off");
}
bool xr_comfort_enabled(void) { if (!C.init) init(); return C.on; }
float xr_comfort_lens_mask(void) { if (!C.init) init(); return C.mask_n; }

void xr_comfort_set_headset_fov(const float fov[2][4]) {
    if (!C.init) init();
    if (!fov) { g_have = false; return; }
    for (int e = 0; e < 2; e++) for (int k = 0; k < 4; k++) if (!(fov[e][k] > 0.05f)) return;
    if (!g_have || memcmp(g_fov, fov, sizeof g_fov)) {
        memcpy(g_fov, fov, sizeof g_fov);
        g_have = true;
        LOG("[xr_comfort] headset field per eye (deg out/in/up/down): L %.0f/%.0f/%.0f/%.0f  R %.0f/%.0f/%.0f/%.0f\n", (double)(atanf(fov[0][0]) * RAD), (double)(atanf(fov[0][1]) * RAD),
            (double)(atanf(fov[0][2]) * RAD), (double)(atanf(fov[0][3]) * RAD), (double)(atanf(fov[1][1]) * RAD), (double)(atanf(fov[1][0]) * RAD), (double)(atanf(fov[1][2]) * RAD), (double)(atanf(fov[1][3]) * RAD));
    }
}
void xr_comfort_headset_field(int eye, float f[4]) {
    if (!C.init) init();
    if (g_have) { memcpy(f, g_fov[eye ? 1 : 0], 4 * sizeof *f); return; }
    // default: the left eye as given, the right eye mirrored (left <-> right)
    if (eye) f[0] = C.lens[1], f[1] = C.lens[0]; else f[0] = C.lens[0], f[1] = C.lens[1];
    f[2] = C.lens[2], f[3] = C.lens[3];
}
void xr_comfort_set_wide(bool on) {
    int v = on ? 1 : 0;
    if (atomic_exchange(&g_wide, v) != v) LOG("[xr_comfort] eye images %s\n", on ? "drawn to the headset's own field (game camera widened, off-axis fit)" : "drawn with the game camera's own field");
}
bool xr_comfort_wide(void) { return atomic_load(&g_wide) != 0; }
void xr_comfort_image_field(int eye, float f[4]) {
    if (xr_comfort_enabled() && xr_comfort_wide()) { if (!xr_eye_get_fit(eye, f)) xr_comfort_headset_field(eye, f); return; }   // (the fit: a stream host adds overscan while the head turns)
    float p00 = 0.9727f, p11 = 1.729f;
    uint64_t age;
    if (!xr_eye_main_fov(&p00, &p11, &age) || p00 == 0 || p11 == 0) p00 = 0.9727f, p11 = 1.729f;
    f[0] = f[1] = 1.0f / fabsf(p00);
    f[2] = f[3] = 1.0f / fabsf(p11);
}

// the box of a kind: half angles and where its centre is
static void box(XrComfortKind k, float *half_w, float *half_h) {
    if (k == XC_HUD) { *half_w = C.hud_h; *half_h = C.hud_v; }
    else { *half_w = (k == XC_OVERLAY ? C.overlay_deg : C.screen_deg) * 0.5f; *half_h = 60.0f; }
}
void xr_comfort_extent_deg(XrComfortKind k, float aspect, float *width_deg, float *cy_deg) {
    if (!C.init) init();
    float hw, hh;
    box(k, &hw, &hh);
    float tw = tanf(hw * DEG), th = tanf(hh * DEG);
    if (aspect < 0.2f) aspect = 16.0f / 9.0f;
    float cy = 0, drop_deg = -1;   // drop_deg: the first-person drop (the panel's centre below the view axis)
    if (k == XC_HUD) {
        float fs, fd;
        if (xr_fp_hud(&fs, &fd)) {   // first person: smaller and lower, relative to the third-person default (fraction 0.85 of the eye image)
            float r = fs / 0.85f;
            if (r > 0.2f && r < 1.5f) tw *= r, th *= r;
            drop_deg = fd * (atanf(C.lens[2]) + atanf(C.lens[3])) * RAD;   // (the drop is a fraction of the eye image's height)
        }
    }
    if (k == XC_HUD) {   // a conversation / shop: the message window is the HUD, and it must be READABLE: a bigger panel (the 36 deg HUD box is for hearts and buttons)
        extern int xr_view_state_int(void);
        int vs = xr_view_state_int();   // XV_TALK 6, XV_SHOP 7
        if (vs == 6 || vs == 7) { tw *= 1.7f; th *= 1.7f; if (tw > 0.577f) th *= 0.577f / tw, tw = 0.577f; }
    }
    if (tw > th * aspect) tw = th * aspect;   // the panel's width is the limit unless the box is too short for it
    if (k == XC_HUD) {
        float ph_deg = atanf(tw / aspect) * RAD, low = -(hh - ph_deg);   // low: the panel's bottom edge on the bottom of the (third-person) box
        if (low > 0) low = 0;
        cy = C.hud_low ? low : 0;
        if (drop_deg >= 0) cy = -drop_deg < low ? low : -drop_deg;   // first person: its own drop, but never below the box
    }
    if (width_deg) *width_deg = 2.0f * atanf(tw) * RAD;
    if (cy_deg) *cy_deg = cy;
}
bool xr_comfort_rect(XrComfortKind k, float aspect, const float f[4], float rect[4]) {
    if (!xr_comfort_enabled()) return false;
    float wd, cy;
    xr_comfort_extent_deg(k, aspect, &wd, &cy);
    if (aspect < 0.2f) aspect = 16.0f / 9.0f;
    float tw = tanf(wd * 0.5f * DEG), th = tw / aspect, tc = tanf(cy * DEG);
    float spanx = f[0] + f[1], spany = f[2] + f[3];
    if (spanx < 0.05f || spany < 0.05f) return false;
    // x: the view axis is f[0] from the image's left edge; y: f[2] from its top edge
    float x0 = (f[0] - tw) / spanx, x1 = (f[0] + tw) / spanx;
    float y0 = (f[2] - (tc + th)) / spany, y1 = (f[2] - (tc - th)) / spany;
    rect[0] = x0, rect[1] = y0, rect[2] = x1 - x0, rect[3] = y1 - y0;
    {   // the angles used, once per kind and shape (the log the proof runs are read from)
        static float seen_w[XC_KINDS], seen_c[XC_KINDS];
        if (fabsf(seen_w[k] - wd) > 0.2f || fabsf(seen_c[k] - cy) > 0.2f) {
            seen_w[k] = wd, seen_c[k] = cy;
            static const char *nm[XC_KINDS] = {"screen", "overlay", "HUD"};
            LOG("[xr_comfort] %s: %.1f deg wide x %.1f deg tall, centre %.1f deg %s the view axis; in an image of field %.0f/%.0f/%.0f/%.0f deg (out/in/up/down) it is x %.2f..%.2f, y %.2f..%.2f of the image\n",
                nm[k], (double)wd, (double)(2.0f * atanf(th) * RAD), (double)fabsf(cy), cy < 0 ? "below" : "on", (double)(atanf(f[0]) * RAD), (double)(atanf(f[1]) * RAD),
                (double)(atanf(f[2]) * RAD), (double)(atanf(f[3]) * RAD), (double)x0, (double)x1, (double)y0, (double)y1);
        }
    }
    return true;
}

static float g_req_h, g_req_v;   // what xr_fov_request was last given
bool xr_comfort_preview_pair(const float el[16], const float er[16], bool flat) {
    if (!xr_comfort_enabled()) { xr_comfort_set_wide(false); xr_eye_set_pair(el, er); return false; }
    static int mode = -1;   // LARECOMP_SSHD_XR_FOV in the preview: off | eye (default)
    if (mode < 0) { const char *e = getenv("LARECOMP_SSHD_XR_FOV"); mode = e && (!strcmp(e, "off") || !strcmp(e, "0")) ? 0 : 1; }
    if (flat || !mode) { xr_comfort_set_wide(flat && mode);   /* (a flat frame is still laid out against the lens's field: the screen / overlay sizes must not jump) */ if (g_req_h) xr_fov_release(), g_req_h = g_req_v = 0; xr_eye_set_pair(el, er); return false; }
    float f[2][4], mh = 0, mv = 0;
    for (int e = 0; e < 2; e++) {
        xr_comfort_headset_field(e, f[e]);
        for (int k = 0; k < 2; k++) if (f[e][k] > mh) mh = f[e][k];
        for (int k = 2; k < 4; k++) if (f[e][k] > mv) mv = f[e][k];
    }
    float rh = 2 * atanf(mh) * RAD, rv = 2 * atanf(mv) * RAD;   // the game camera covers the widest side of either eye (as xr_stereo.c)
    if (fabsf(rh - g_req_h) > 0.5f || fabsf(rv - g_req_v) > 0.5f) {
        g_req_h = rh, g_req_v = rv;
        xr_fov_request(rh, rv);
        LOG("[xr_comfort] preview: game camera widened to %.1f x %.1f deg, each eye image fitted to its own field\n", (double)rh, (double)rv);
    }
    xr_eye_set_pair_fit(el, er, f);
    xr_comfort_set_wide(true);
    return true;
}
