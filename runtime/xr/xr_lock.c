// sshd-quest VR: lock-on feedback (see xr_lock.h).
//
// The AttentionManager is a member of a big game object (0x10018 bytes, vtable main+0x1678d18; the manager's create() is in that vtable at 0x1678da8) at +0xe7a0.
// Found in create() (main+0xe16ab4): mGroups[6] of 0x2d8 bytes from A+0x1e8 (a group = two 0x168-byte pools + the pool selector at +0x2d0), then
// mTargeted A+0x12f8, mHoldingZ +0x12f9, mCurrentTargetInfoIdx +0x1304, mState +0x1308 (a 4-char tag: none / off / keep / next / on / away).
// A pool: 8 refs of 0x18 bytes, then 8 infos of 0x14 bytes from +0xc0 (the target's position is 3 floats at +8 of an info), the used count at +0x160.
// The target is group 1's OTHER pool's info[idx] (decomp: getTargetedActorUnchecked). The object's global is found by scanning the module's data / bss for a pointer
// to an object whose first word is that vtable (only the first word of each pointee is read).
#include "xr_lock.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_view.h"

#define VT_PARENT 0x1678d18ull
#define PARENT_TO_A 0xe7a0ull
#define A_GROUP1_POOLS 0x4c0ull
#define A_WHICH1 0x790ull
#define A_TARGETED 0x12f8ull
#define A_IDX 0x1304ull
#define A_STATE 0x1308ull
#define SCAN_LO 0x181d000ull
#define SCAN_HI 0x2c40000ull
#define BTN_ZL_BIT 8

extern volatile uint64_t g_pad_last_buttons;   // runtime/hle/input.c: the buttons the game was last given (pad + touch + script)

// (reads of the game's memory: the render thread doing one is reported in its check mode, nvn/render_thread.h)
#include "../nvn/render_thread.h"
#define rd64(a) (rthr_live_note(a), rd64_(a))
#define rd32(a) (rthr_live_note(a), rd32_(a))
static uint64_t rd64_(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static bool plausible(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }

// (render thread: a shared pair. The game thread's camera hook and per-present tick write it, the marker is drawn by the render thread)
#include "../nvn/render_thread.h"
static struct {
    struct { float pos[3], at[3]; _Atomic uint64_t seen; } cam;
    bool held, has_t, last_targeted, last_holding;
    uint64_t since, acquire;   // present counts
    float fade;
    float tp[3];
} g_lock_sh[2];
RTHR_SHARE_CTOR(g_lock_sh, false)
#define g_cam (g_lock_sh[rthr_side()].cam)
#define g_held (g_lock_sh[rthr_side()].held)
#define g_has_t (g_lock_sh[rthr_side()].has_t)
#define g_last_targeted (g_lock_sh[rthr_side()].last_targeted)
#define g_last_holding (g_lock_sh[rthr_side()].last_holding)
#define g_since (g_lock_sh[rthr_side()].since)
#define g_acquire (g_lock_sh[rthr_side()].acquire)
#define g_fade (g_lock_sh[rthr_side()].fade)
#define g_tp (g_lock_sh[rthr_side()].tp)
static int g_cfg = -1, g_log;
static float g_tint = 0.75f;
static long g_force_a = -1, g_force_b = -1;
static uint64_t g_mgr, g_next_scan;

void xr_lock_camera(const float pos[3], const float at[3]) {
    memcpy(g_cam.pos, pos, 12), memcpy(g_cam.at, at, 12);
    extern uint64_t renderer_present_count(void);
    atomic_store(&g_cam.seen, renderer_present_count() + 1);
}

static void cfg(void) {
    g_cfg = 1;
    const char *e = getenv("LARECOMP_SSHD_LOCKON");
    if (e && atoi(e) == 0) g_cfg = 0;
    if (getenv("LARECOMP_SSHD_LOCKON_VIGNETTE")) g_tint = (float)atof(getenv("LARECOMP_SSHD_LOCKON_VIGNETTE"));
    if (getenv("LARECOMP_SSHD_LOCKON_LOG")) g_log = atoi(getenv("LARECOMP_SSHD_LOCKON_LOG"));
    const char *f = getenv("LARECOMP_SSHD_LOCKON_FORCE");
    if (f) sscanf(f, "%ld:%ld", &g_force_a, &g_force_b);
    LOG("[xr_lock] lock-on feedback %s: blue edge tint %.2f, corner brackets on the target, a centre reticle without one (LARECOMP_SSHD_LOCKON=0 turns it off)\n", g_cfg ? "on" : "off", (double)g_tint);
}

static uint32_t bswap(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24); }
static bool tag_ok(uint32_t v) {   // 'none' 'off ' 'keep' 'next' 'on  ' 'away' (either byte order)
    static const uint32_t t[] = {0x6e6f6e65u, 0x6f666620u, 0x6b656570u, 0x6e657874u, 0x6f6e2020u, 0x61776179u};
    for (int i = 0; i < 6; i++) if (v == t[i] || v == bswap(t[i])) return true;
    return false;
}
static bool mgr_valid(uint64_t a) {
    return plausible(a) && tag_ok(rd32(a + A_STATE)) && *(volatile uint8_t *)(uintptr_t)(a + A_TARGETED) <= 1 && *(volatile uint8_t *)(uintptr_t)(a + A_TARGETED + 1) <= 1;
}
static void find_manager(uint64_t frame) {
    if (g_mgr && mgr_valid(g_mgr)) return;
    g_mgr = 0;
    if (frame < g_next_scan) return;
    g_next_scan = frame + 240;
    {   // the global a second reader found: AttentionManager::sInstance at main+0x1827368 (addTarget at main+0xb15e08); the pointer itself, or the big object holding the manager at +0xe7a0
        uint64_t p = rd64(MAIN_BASE + 0x1827368ull);
        static bool said;
        if (plausible(p)) {
            if (mgr_valid(p)) { g_mgr = p; if (!said++) LOG("[xr_lock] attention manager = main+0x1827368 -> %llx (the manager itself)\n", (unsigned long long)p); return; }
            if (mgr_valid(p - 0x198ull)) { g_mgr = p - 0x198ull; if (!said++) LOG("[xr_lock] attention manager = main+0x1827368 -> %llx - 0x198 (measured: that pointer is 0x198 into the structure my offsets start from)\n", (unsigned long long)p); return; }
            if (mgr_valid(p + PARENT_TO_A)) { g_mgr = p + PARENT_TO_A; if (!said++) LOG("[xr_lock] attention manager = main+0x1827368 -> %llx + 0xe7a0\n", (unsigned long long)p); return; }
            if (!said++) LOG("[xr_lock] main+0x1827368 holds %llx, neither the manager (tag %08x) nor its parent: scanning for the big object\n", (unsigned long long)p, rd32(p + A_STATE));
        }
    }
    for (uint64_t g = MAIN_BASE + SCAN_LO; g < MAIN_BASE + SCAN_HI; g += 8) {
        uint64_t o = rd64(g);
        if (!plausible(o) || o < MAIN_BASE + SCAN_HI) continue;   // (heap objects only)
        if (rd64(o) != MAIN_BASE + VT_PARENT) continue;
        uint64_t a = o + PARENT_TO_A;
        if (mgr_valid(a)) {
            g_mgr = a;
            LOG("[xr_lock] attention manager found: object %llx (global main+%llx), state tag %08x\n", (unsigned long long)o, (unsigned long long)(g - MAIN_BASE), rd32(a + A_STATE));
            return;
        }
    }
}
// mTargeted, mHoldingZ and (when targeted) the position of group 1's current target.
static bool read_lock(float pos[3], bool *targeted, bool *holding) {
    *targeted = *holding = false;
    if (!g_mgr) return false;
    *targeted = *(volatile uint8_t *)(uintptr_t)(g_mgr + A_TARGETED) != 0;
    *holding = *(volatile uint8_t *)(uintptr_t)(g_mgr + A_TARGETED + 1) != 0;
    if (!*targeted) return false;
    int32_t idx = (int32_t)rd32(g_mgr + A_IDX);
    uint32_t which = rd32(g_mgr + A_WHICH1) & 1;
    uint64_t pool = g_mgr + A_GROUP1_POOLS + (uint64_t)(which ^ 1) * 0x168;
    int32_t used = (int32_t)rd32(pool + 0x160);
    if (idx < 0 || idx >= 8 || idx >= used) return false;
    for (int i = 0; i < 3; i++) {
        uint32_t u = rd32(pool + 0xc0 + (uint64_t)idx * 0x14 + 8 + 4 * (uint64_t)i);
        memcpy(&pos[i], &u, 4);
        if (!isfinite(pos[i]) || fabsf(pos[i]) > 1e6f) return false;
    }
    return true;
}

void xr_lock_tick(uint64_t frame, bool stereo, bool world) {
    if (g_cfg < 0) cfg();
    if (!g_cfg || !stereo) { g_fade = 0; g_held = false; g_has_t = false; return; }
    find_manager(frame);
    float t[3];
    bool targeted = false, holding = false;
    bool ok = read_lock(t, &targeted, &holding);
    bool zl = (g_pad_last_buttons >> BTN_ZL_BIT) & 1;
    if (g_force_a >= 0) zl = (long)frame >= g_force_a && (long)frame < g_force_b;
    if (g_force_a >= 0 && zl) world = !xr_view_screen_mode() && xr_view_state() != XV_TITLE && xr_view_state() != XV_LOADING;   // (test: the forced lock also shows in cutscenes / talk, which are 3D)
    // the effect: ZL held (focus), or the game says it is locked on
    bool on = world && (zl || targeted);
    if (g_log && (targeted != g_last_targeted || holding != g_last_holding || on != g_held)) {
        LOG("[xr_lock] frame %llu: ZL %d, manager %llx: targeted %d holding Z %d%s -> feedback %s\n", (unsigned long long)frame, zl, (unsigned long long)g_mgr, targeted, holding, ok ? "" : " (no position)", on ? "on" : "off");
        if (ok) LOG("[xr_lock]   target at %.0f %.0f %.0f\n", (double)t[0], (double)t[1], (double)t[2]);
    }
    g_last_targeted = targeted, g_last_holding = holding;
    if (on && !g_held) g_since = frame, g_acquire = frame;
    g_held = on;
    float k = on ? 1.0f : 0.0f;
    g_fade += (k - g_fade) * 0.2f * 2.0f / 3.0f;   // (~0.2 s to 90% at 60 presents/s)
    if (g_fade < 0.002f) g_fade = 0;
    if (ok && on) {
        memcpy(g_tp, t, 12);
        if (!g_has_t) g_acquire = frame;   // the snap: when the game's lock is acquired
        g_has_t = true;
    } else g_has_t = false;
}

float xr_lock_vignette(void) {
    if (g_fade <= 0.0f) return 0.0f;
    extern uint64_t renderer_present_count(void);
    float t = (float)(renderer_present_count() - g_acquire) / 60.0f;
    float snap = t >= 0 && t < 0.25f ? (1.0f - t / 0.25f) * 0.35f : 0.0f;
    float v = (g_tint + snap) * g_fade;
    return v > 1.0f ? 1.0f : v;
}

// A world point in one eye's picture, through the camera of this frame (the one the lock marker uses): u, v in 0..1 of the eye image, z = its distance along the view (game units).
// eye_x: that eye's sideways offset (game units, the left eye's is +), so the point shows the parallax of a real thing at its depth. False: behind the eye or no camera yet.
bool xr_lock_project(const float p[3], const float field[4], float eye_x, float *u, float *v, float *zo) {
    float span_x = field[0] + field[1], span_y = field[2] + field[3];
    if (span_x < 0.05f || span_y < 0.05f || !atomic_load(&g_cam.seen)) return false;
    float f[3] = {g_cam.at[0] - g_cam.pos[0], g_cam.at[1] - g_cam.pos[1], g_cam.at[2] - g_cam.pos[2]};
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (!(fl > 1e-3f)) return false;
    for (int i = 0; i < 3; i++) f[i] /= fl;
    float r[3] = {-f[2], 0.0f, f[0]};
    float rl = sqrtf(r[0] * r[0] + r[2] * r[2]);
    if (rl < 1e-4f) return false;
    r[0] /= rl, r[2] /= rl;
    float up[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
    float d[3] = {p[0] - g_cam.pos[0], p[1] - g_cam.pos[1], p[2] - g_cam.pos[2]};
    float z = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
    if (z < 10.0f) return false;
    float x = d[0] * r[0] + d[1] * r[1] + d[2] * r[2], y = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    *u = ((x + eye_x) / z + field[0]) / span_x;
    *v = (field[2] - y / z) / span_y;
    if (zo) *zo = z;
    return true;
}

bool xr_lock_marker(const float field[4], float eye_x, float *u, float *v, float *radius, float *alpha) {
    if (!g_held) return false;
    float span_x = field[0] + field[1], span_y = field[2] + field[3];
    if (span_x < 0.05f || span_y < 0.05f) return false;
    extern uint64_t renderer_present_count(void);
    float t = (float)(renderer_present_count() - g_acquire) / 60.0f;
    float pulse = t >= 0 && t < 0.3f ? 1.0f + (1.0f - t / 0.3f) * 0.6f : 1.0f;   // the snap: the ring closes in from 1.6x
    float a = g_fade * (t < 0.1f ? 0.5f + t * 5.0f : 1.0f);
    if (!g_has_t || !atomic_load(&g_cam.seen)) {
        // no target: a small reticle straight ahead, 3 m out (the same parallax as a real object there), so a lock is always visible
        float tx = eye_x / 300.0f;
        *u = (tx + field[0]) / span_x, *v = field[2] / span_y;
        *radius = 0.06f * pulse, *alpha = a;
        return true;
    }
    float f[3] = {g_cam.at[0] - g_cam.pos[0], g_cam.at[1] - g_cam.pos[1], g_cam.at[2] - g_cam.pos[2]};
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (!(fl > 1e-3f)) return false;
    for (int i = 0; i < 3; i++) f[i] /= fl;
    // right = f x up (right-handed world, y up); up2 = right x f
    float r[3] = {-f[2], 0.0f, f[0]};
    float rl = sqrtf(r[0] * r[0] + r[2] * r[2]);
    if (rl < 1e-4f) return false;
    r[0] /= rl, r[2] /= rl;
    float up[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
    float d[3] = {g_tp[0] - g_cam.pos[0], g_tp[1] - g_cam.pos[1], g_tp[2] - g_cam.pos[2]};   // (the attention point is already the middle of the actor)
    float z = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
    if (z < 20.0f) return false;
    float x = d[0] * r[0] + d[1] * r[1] + d[2] * r[2], y = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    float tx = (x + eye_x) / z, ty = y / z;   // (the left eye's x offset is +)
    *u = (tx + field[0]) / span_x;
    *v = (field[2] - ty) / span_y;
    if (*u < -0.1f || *u > 1.1f || *v < -0.1f || *v > 1.1f) return false;
    // LARECOMP_SSHD_LOCKON_SIZE: the ring's size (default 1.35: a little larger than 1)
    static float size_k = -1;
    if (size_k < 0) { const char *e = getenv("LARECOMP_SSHD_LOCKON_SIZE"); size_k = e && atof(e) > 0.2 && atof(e) < 4 ? (float)atof(e) : 1.35f; }
    float rad = size_k * (110.0f / z) / span_y;   // a 1.1 m ring around the target (times the size)
    *radius = (rad < 0.035f * size_k ? 0.035f * size_k : rad > 0.22f * size_k ? 0.22f * size_k : rad) * pulse;
    *alpha = a;
    return true;
}
