// The Skyward Strike's light on OUR blade, so that it stays on it and follows it. The game makes the charge's particles around its own sword: Link's
// update pins an effect to the sword line (Link+0x2470, while raising), charged two more (+0x25f0, +0x2650; +0x26b0 while the charge runs out). The headset draws the sword at the controller.
// Here nothing of the game is changed: when a particle draw is about to happen, the instances that are particles of those emitters go through the very transform the sword's own draw of this
// present got (drawn = A x game, view space). So the light is where the blade is drawn in the same frame, whether a particle follows its emitter or stays where it was born.
// (If the game thread moves the emitters onto the last published blade: a frame or more late, particles already born stayed behind, and the blade was published from a transform
// that with the Goddess Sword was never made - nothing moved at all, the glow stayed 45 units from the blade.)
// Only first person with the sword at the controller (A is only made then); only particles within FX_NEAR of one of Link's sword emitters' own particles, so the beam (which leaves), other
// effects and enemies' effects are left alone. LARECOMP_SSHD_FP_FX=0: off. LARECOMP_SSHD_FX_LOG=1: what was moved, and its distance from the drawn blade before and after.
#include "xr_fx.h"
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "../nvn/render_thread.h"
#include "xr_view.h"
#include "xr_firstperson.h"
#include "xr_fx_math.h"

extern uint64_t renderer_present_count(void);
#define LINK_LINE 0x66e4   // the game's sword line in Link: tip, base
static const uint32_t SLOT[4] = {0x2470, 0x25f0, 0x2650, 0x26b0};
#define FX_MAX 384
#define FX_NEAR 2.0f       // an instance this near (units = cm) to a sword particle's place is that particle (measured: it is exactly there)

// the sword emitters' living particles (world) and the game's blade, as they were when the frame being drawn was queued
static struct { int n; float line[6], at[FX_MAX][3]; } g_snap[2];
RTHR_SHARE_CTOR(g_snap, false)

static bool on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_SSHD_FP_FX"); v = !(e && atoi(e) == 0); }
    return v;
}
static bool logging(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SSHD_FX_LOG") != NULL;
    return v;
}
static bool guest(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }

// into g_snap[0] (game thread; with the render thread off, the draw thread is the game thread)
static void fx_capture(void) {
    g_snap[0].n = 0;
    if (!on() || !g_is_skyward_100) return;
    const uint64_t link = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + 0x1826AD0ull);
    if (!guest(link) || *(volatile uint64_t *)(uintptr_t)link != MAIN_BASE + 0x1637D28ull) return;
    const float *line = (const float *)(uintptr_t)(link + LINK_LINE);
    memcpy(g_snap[0].line, line, sizeof g_snap[0].line);
    float g[3], gl = 0;
    for (int i = 0; i < 3; i++) g[i] = line[i] - line[3 + i], gl += g[i] * g[i];
    if (!(gl > 100.0f)) return;
    gl = sqrtf(gl);
    for (int i = 0; i < 3; i++) g[i] /= gl;
    int n = 0;
    for (int s = 0; s < 4; s++) {
        uint64_t e = *(volatile uint64_t *)(uintptr_t)(link + SLOT[s]);
        for (int k = 0; k < 8 && guest(e); k++, e = *(volatile uint64_t *)(uintptr_t)(e + 0xd0)) {
            // only an emitter that sits on the game's blade right now (a slot can still point at one that was freed and given to someone else's effect)
            const float *at = (const float *)(uintptr_t)(e + 0xb4);
            float d[3], along = 0, off = 0;
            for (int i = 0; i < 3; i++) d[i] = at[i] - line[3 + i], along += d[i] * g[i];
            for (int i = 0; i < 3; i++) off += (d[i] - along * g[i]) * (d[i] - along * g[i]);
            if (!(off < 25.0f * 25.0f) || !(along > -30.0f && along < gl + 30.0f)) continue;
            for (int list = 0; list < 2; list++) {   // the emitter's particles and their children: list node -> next at +8, the place at +0x10
                uint64_t p = *(volatile uint64_t *)(uintptr_t)(e + 0xe0 + 0x18 * list);
                for (int c = 0; c < 128 && guest(p) && n < FX_MAX; c++, p = *(volatile uint64_t *)(uintptr_t)(p + 8)) memcpy(g_snap[0].at[n++], (const void *)(uintptr_t)(p + 0x10), 12);
            }
        }
    }
    g_snap[0].n = n;
}
__attribute__((constructor)) static void fx_capture_ctor(void) { rthr_capture(fx_capture); }

static float g_A[12];
static uint64_t g_A_at;   // the present it was made for

void xr_fx_sword(const float A[12]) { memcpy(g_A, A, sizeof g_A), g_A_at = renderer_present_count(); }

bool xr_fx_particles(uint8_t *inst, uint32_t stride, uint32_t count, const int off[6], const float *cam) {
    const uint64_t now = renderer_present_count();
    if (!on() || g_A_at != now || !count) return false;
    static uint64_t taken;
    if (!rthr_render() && taken != now) taken = now, fx_capture();
    const int side = rthr_render() ? 1 : 0, n = g_snap[side].n;
    static const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    float V[12];
    if (!n || !xr_fp_to_view(I, V)) return false;
    static float view[FX_MAX][3];
    static uint64_t view_at;
    static int view_n;
    if (view_at != now || view_n != n) {
        view_at = now, view_n = n;
        for (int k = 0; k < n; k++) xfx_point(V, g_snap[side].at[k], view[k]);
    }
    float line[2][3], drawn[2][3];
    if (logging()) {
        for (int k = 0; k < 2; k++) xfx_point(V, g_snap[side].line + 3 * k, line[k]), xfx_point(g_A, line[k], drawn[k]);
    }
    int moved = 0;
    float near_most = 0, before = 0, before_max = 0, after = 0, after_max = 0, game = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *q = inst + (size_t)i * stride;
        float m[12];
        for (int r = 0; r < 3; r++) memcpy(m + 4 * r, q + off[r], 16);
        const float at[3] = {m[3], m[7], m[11]};
        float best = 1e30f;
        for (int k = 0; k < n; k++) {
            const float x = at[0] - view[k][0], y = at[1] - view[k][1], z = at[2] - view[k][2], d = x * x + y * y + z * z;
            if (d < best) best = d;
        }
        if (!(best <= FX_NEAR * FX_NEAR)) continue;
        float s[12];
        bool screen = false;
        if (cam && off[3] >= 0) {
            for (int r = 0; r < 3; r++) memcpy(s + 4 * r, q + off[3 + r], 16);
            screen = xfx_is_screen(cam, m, s);
        }
        xfx_move(g_A, m);
        for (int r = 0; r < 3; r++) memcpy(q + off[r], m + 4 * r, 16);
        if (screen) {
            xfx_screen(cam, m, s);
            for (int r = 0; r < 3; r++) memcpy(q + off[3 + r], s + 4 * r, 16);
        }
        moved++;
        if (logging()) {
            const float to[3] = {m[3], m[7], m[11]};
            const float b = xfx_seg_dist(at, drawn[0], drawn[1]), a = xfx_seg_dist(to, drawn[0], drawn[1]);
            before += b, before_max = fmaxf(before_max, b), after += a, after_max = fmaxf(after_max, a), game += xfx_seg_dist(at, line[0], line[1]), near_most = fmaxf(near_most, sqrtf(best));
        }
    }
    if (moved && logging()) {
        static int said;
        if (said++ < 20000)
            LOG("[fx] f%llu %d of %u instances: to the drawn blade before mean %.1f max %.1f, after mean %.1f max %.1f (the game's own to its blade %.1f; matched within %.1f; %d sword particles) blade tip %.1f %.1f %.1f base %.1f %.1f %.1f\n",
                (unsigned long long)now, moved, count, before / moved, before_max, after / moved, after_max, game / moved, near_most, n, drawn[0][0], drawn[0][1], drawn[0][2], drawn[1][0], drawn[1][1], drawn[1][2]);
    }
    return moved != 0;
}
