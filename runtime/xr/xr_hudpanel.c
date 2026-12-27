// sshd-quest VR: the HUD on its own panel (see xr_hudpanel.h).
// Parallax: a point D game units in front of the eye, eye offset x_e (view space), projects to NDC x = P00 * (x + x_e) / D, so a fixed-depth
// plane is displaced by x_e * P00 / D in NDC per eye (+ for the left eye, x_e = +ipd/2): the same formula xr_hud.c used inside the eye image.
#include "xr_hudpanel.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "../rt.h"
#include "xr_eye.h"
#include "xr_hud.h"
#include "xr_view.h"
#include "xr_firstperson.h"
#include "xr_comfort.h"

static atomic_int g_consumer;
static atomic_int g_active;
static int g_env = -1;
static float g_depth_m = 2.5f, g_scale = 0.85f, g_drop = 0.075f;   // (was 2 m / 0.6 / 0: small and floating mid-view)

static bool g_depth_env;
static float hud_depth_m(void);
static void env_init(void) {
    const char *e = getenv("LARECOMP_SSHD_HUD_PANEL"), *d = getenv("LARECOMP_SSHD_HUD_DEPTH_M"), *s = getenv("LARECOMP_SSHD_HUD_SCALE");
    g_env = !(e && atoi(e) == 0);
    if (d && atof(d) > 0.05) g_depth_m = (float)atof(d), g_depth_env = true;
    if (s && atof(s) > 0.05) g_scale = (float)atof(s);
    if ((s = getenv("LARECOMP_SSHD_HUD_DROP"))) g_drop = (float)atof(s);
}

static float hud_depth_m(void) { return !g_depth_env && g_settings.vr_hud_depth > 0.05f ? g_settings.vr_hud_depth : g_depth_m; }   // (VR menu: HUD depth, live)

static atomic_int g_text, g_frame_text;
void xr_hudpanel_set_text(bool on) { const char *e = getenv("LARECOMP_SSHD_XR_TEXT"); atomic_store(&g_text, on && !(e && atoi(e) == 0) ? 1 : 0); }
bool xr_hudpanel_text_on(void) { return atomic_load(&g_text) != 0 && g_settings.vr_sharp_text; }   // (VR menu: Sharper text, live)
bool xr_hudpanel_reading(void) { extern int xr_view_state_int(void); if (!xr_hudpanel_text_on()) return false; const int s = xr_view_state_int(); return s == XV_TALK || s == XV_SHOP; }
void xr_hudpanel_set_frame_text(bool text) { atomic_store(&g_frame_text, text ? 1 : 0); }
bool xr_hudpanel_frame_text(void) { return atomic_load(&g_frame_text) != 0; }

void xr_hudpanel_set_consumer(bool on) {
    atomic_store(&g_consumer, on ? 1 : 0);
    static int said;
    if (on && !said++) { if (g_env < 0) env_init(); LOG("[xr_hudpanel] a consumer is registered: %s (panel %.2f m away, size %.2f of the eye image)\n", g_env ? "HUD panel on" : "off by LARECOMP_SSHD_HUD_PANEL=0", g_depth_m, g_scale); }
}
bool xr_hudpanel_enabled(void) {
    if (g_env < 0) env_init();
    // LARECOMP_SSHD_HUD_PANEL_OFF_AT=<present frame>: from there on the old way (test: a before / after pair in one run)
    static long off_at = -2;
    if (off_at == -2) { const char *e = getenv("LARECOMP_SSHD_HUD_PANEL_OFF_AT"); off_at = e ? atol(e) : -1; }
    if (off_at >= 0) { extern uint64_t renderer_present_count(void); if ((long)renderer_present_count() >= off_at) return false; }
    return g_env && (atomic_load(&g_consumer) || xr_hudpanel_reading());
}
void xr_hudpanel_set_active(bool on) { atomic_store(&g_active, on ? 1 : 0); }
bool xr_hudpanel_active(void) { return atomic_load(&g_active) != 0; }

#include "../nvn/render_thread.h"
static struct { atomic_int flat_frame; } g_hudpanel_sh[2];   // (render thread: a shared pair, set for the game thread's next frame)
RTHR_SHARE_CTOR(g_hudpanel_sh, false)
#define g_flat_frame (g_hudpanel_sh[rthr_side()].flat_frame)
// device.c: the frame being built is a FLAT one (the Quest's screen quad, drawn at the larger screen size): its HUD stays in the picture. (A flat frame that split its HUD made the HUD quad's swapchain
// the screen size, and every stereo frame's 1280x720 HUD image was then refused: "HUD images 0", a missing HUD.)
void xr_hudpanel_set_flat_frame(bool flat) { atomic_store(&g_flat_frame, flat ? 1 : 0); }
bool xr_hudpanel_trigger(const float *u, uint64_t size, unsigned rt_w, unsigned rt_h) {
    if (!xr_hudpanel_enabled() || xr_view_screen_mode() || atomic_load(&g_flat_frame) || !u) return false;
    float p00, eye_x;
    return xr_hud_match(u, size, rt_w, rt_h, &p00, &eye_x) == 1;   // (state 1: after the 3D pass of a world frame; menus are screen mode)
}

// The panel's size and place come from the comfortable view (xr_comfort.h: +-25 x +-18 degrees, hung low; first person: smaller, xr_fp_hud), not from a
// fraction of the eye image. LARECOMP_SSHD_COMFORT=0: the old fractions (0.85 / 0.075; first person xr_fp_hud's own).
float xr_hudpanel_scale(void) {   // the panel's width as a fraction of an eye image of the field of eye 0
    if (g_env < 0) env_init();
    float f[4], r[4];
    xr_comfort_image_field(0, f);
    if (xr_comfort_rect(XC_HUD, 16.0f / 9.0f, f, r)) return r[2];
    float s, d;
    return xr_fp_hud(&s, &d) ? s : g_scale;
}
float xr_hudpanel_drop(void) {   // the panel's centre below the view axis, as a fraction of the panel's own height (xr.c hangs the quad at -drop * height)
    if (g_env < 0) env_init();
    float wd, cy;
    if (xr_comfort_enabled()) {
        xr_comfort_extent_deg(XC_HUD, 16.0f / 9.0f, &wd, &cy);
        float tw = tanf(wd * 0.5f * 0.01745329f), th = tw * 9.0f / 16.0f;
        return -tanf(cy * 0.01745329f) / (2.0f * th);
    }
    float s, d;
    return xr_fp_hud(&s, &d) ? d : g_drop;
}
// The panel's parallax: a fixed-depth plane D metres away is displaced by the eye's offset / D in tangent, per eye. eye_x > 0 is the left eye. Returns NDC of that eye's image.
float xr_hudpanel_shift_ndc(float eye_x) {
    if (g_env < 0) env_init();
    float f[4];
    xr_comfort_image_field(eye_x > 0 ? 0 : 1, f);
    float span = f[0] + f[1];
    if (span < 0.05f) span = 2.0f / 0.9727f;
    return 2.0f * eye_x / (hud_depth_m() * 100.0f) / span;
}

static float in_eye(const char *name, float other) { const char *e = getenv(name); const float v = e ? (float)atof(e) : 0; return v > 0.2f && v <= 1.5f ? v : other; }
// The reading panel's centre above the view axis, metres: where the in-eye HUD's centre is (LARECOMP_SSHD_HUD_EYE_UP, a fraction of the eye image's half height).
float xr_hudpanel_text_raise(void) {
    float f[4];
    xr_comfort_headset_field(0, f);
    const char *e = getenv("LARECOMP_SSHD_HUD_EYE_UP");
    return hud_depth_m() * (e ? (float)atof(e) : g_settings.vr_hud_up) * 0.5f * (f[2] + f[3]);
}

void xr_hud_panel_layout(float *dist_m, float *width_m, float *height_m) {
    if (g_env < 0) env_init();
    float wd, cy;
    float w;
    if (xr_hudpanel_frame_text()) {   // reading text: the height the in-eye HUD gives it (the tuned numbers), the width from the HUD's own 16:9 shape
        float f[4];
        xr_comfort_headset_field(0, f);
        const float k = in_eye("LARECOMP_SSHD_HUD_EYE_SCALE", g_settings.vr_hud_scale), ky = in_eye("LARECOMP_SSHD_HUD_EYE_SCALE_Y", k * (g_settings.vr_hud_tall > 0.2f && g_settings.vr_hud_tall <= 1.5f ? g_settings.vr_hud_tall : 0.76f));
        float h = hud_depth_m() * ky * (f[2] + f[3]);
        w = h * 16.0f / 9.0f;
        const float widest = 2.0f * hud_depth_m() * 0.81f;   // +-39 degrees: inside what the lenses show
        if (w > widest) w = widest;
    } else if (xr_comfort_enabled()) {
        xr_comfort_extent_deg(XC_HUD, 16.0f / 9.0f, &wd, &cy);
        w = 2.0f * hud_depth_m() * tanf(wd * 0.5f * 0.01745329f);   // the width the comfort box gives the HUD, at the panel's distance
    } else {
        float p00 = 0.9727f, p11 = 1.7f;
        uint64_t age;
        xr_eye_main_fov(&p00, &p11, &age);
        float fs, fd;
        w = 2.0f * hud_depth_m() / fabsf(p00) * (xr_fp_hud(&fs, &fd) ? fs : g_scale);   // the eye image spans 2 * D / P00 metres at distance D
    }
    if (dist_m) *dist_m = hud_depth_m();
    if (width_m) *width_m = w;
    if (height_m) *height_m = w * 9.0f / 16.0f;
}

// (nvn/vulkan/exec.c) the newest HUD image the renderer made
extern bool vk_hudpanel_image(uint64_t *image, uint32_t *w, uint32_t *h, int *fmt, uint64_t *frame);
extern bool renderer_origin_lower_left(void);
bool xr_hud_image(XrHudImage *out) {
    uint64_t frame;
    extern uint64_t renderer_present_count(void);
    if (!out || !vk_hudpanel_image(&out->vk_image, &out->width, &out->height, &out->vk_format, &frame)) return false;
    // only the previous present's HUD or the frame in progress counts: older means the frames since had no HUD
    if (renderer_present_count() > frame + 2) return false;
    out->frame = frame;
    out->origin_lower_left = renderer_origin_lower_left();
    return true;
}
