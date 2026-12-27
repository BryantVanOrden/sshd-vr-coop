// sshd-quest VR: per-eye camera through the projection in vertex constant buffer 0 (see xr_eye.h).
// Test switches (no headset): LARECOMP_SSHD_EYE_X=<game units, + = right eye; 1 unit ~ 1 cm>,
// LARECOMP_SSHD_EYE_YAW=<degrees, + = look left>, LARECOMP_SSHD_EYE_PITCH=<degrees, + = look up>.
// LARECOMP_SSHD_EYE=0 switches the patch off whatever else is set.
#include "xr_eye.h"
#include "xr_mirror.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_firstperson.h"

// (render thread, nvn/render_thread.h: a shared pair. The game thread sets the eyes of its NEXT frame while the render thread still draws
// the frame before with its own: each queued frame carries the eyes it was latched with)
#include "../nvn/render_thread.h"
static struct EyeShared {
    float e[16];          // written under the seqlock below (xr_eye_set may run on an XR thread)
    float e2[16];         // the right eye's, multiview only (xr_eye_set_pair); xr_eye_set makes it the same as g_e
    atomic_int on;        // -1: not read yet
    float fit[2][4];      // per-eye {tan left, right, up, down}; written under the seqlock
    bool fit_on;
} g_eye_sh[2] = {{.on = -1}, {.on = -1}};
RTHR_SHARE_CTOR(g_eye_sh, false)
#define g_e (g_eye_sh[rthr_side()].e)
#define g_e2 (g_eye_sh[rthr_side()].e2)
#define g_on (g_eye_sh[rthr_side()].on)
#define g_fit (g_eye_sh[rthr_side()].fit)
#define g_fit_on (g_eye_sh[rthr_side()].fit_on)
static atomic_uint g_e_seq;    // odd while being written

static void mul44(const float *a, const float *b, float *o) {  // o = a * b, row-major
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
}

static void build_e(float dx, float yaw, float pitch) {
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    float R[16] = {cy, sy * sp, sy * cp, 0, 0, cp, -sp, 0, -sy, cy * sp, cy * cp, 0, 0, 0, 0, 1};  // Ry(yaw) * Rx(pitch)
    float Rt[16], T[16] = {1, 0, 0, -dx, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) Rt[r * 4 + c] = R[c * 4 + r];
    mul44(Rt, T, g_e);
}

// LARECOMP_SSHD_EYE_CYCLE=<frame>: test cycle from that present frame, 60 frames each: off, x +30, yaw +20, pitch +15, off
static long g_cycle = -2;
static int cycle_mode(void) {
    if (g_cycle == -2) { const char *c = getenv("LARECOMP_SSHD_EYE_CYCLE"); g_cycle = c ? atol(c) : -1; }
    if (g_cycle < 0) return -1;
    extern uint64_t renderer_present_count(void);
    long t = (long)renderer_present_count() - g_cycle;
    if (t < 0 || t >= 300) return 0;
    return (int)(t / 60);
}

static void env_init(void) {
    const char *x = getenv("LARECOMP_SSHD_EYE_X"), *y = getenv("LARECOMP_SSHD_EYE_YAW"), *p = getenv("LARECOMP_SSHD_EYE_PITCH");
    const char *off = getenv("LARECOMP_SSHD_EYE");
    if ((off && atoi(off) == 0) || (!x && !y && !p)) { atomic_store(&g_on, 0); return; }
    float dx = x ? (float)atof(x) : 0, yaw = y ? (float)atof(y) * 3.14159265f / 180 : 0, pitch = p ? (float)atof(p) * 3.14159265f / 180 : 0;
    // eye pose in view space (view: x right, y up, looking down -z): rotate yaw about y, pitch about x, offset dx on x.
    // E = inverse(pose) = R^T * T(-d)
    build_e(dx, yaw, pitch);
    LOG("[xr_eye] test eye: x %.2f units, yaw %.1f, pitch %.1f deg (main-pass projection * eye transform)\n", dx,
        yaw * 180 / 3.14159265f, pitch * 180 / 3.14159265f);
    atomic_store(&g_on, 1);
}

void xr_eye_set_pair_fit(const float el[16], const float er[16], const float fit[2][4]) {
    if (el && er) {
        atomic_fetch_add(&g_e_seq, 1);
        memcpy(g_e, el, sizeof g_e);
        memcpy(g_e2, er, sizeof g_e2);
        g_fit_on = fit != NULL;
        if (fit) memcpy(g_fit, fit, sizeof g_fit);
        atomic_fetch_add(&g_e_seq, 1);
    }
    atomic_store(&g_on, el && er ? 1 : 0);
}
bool xr_eye_get_fit(int eye, float f[4]) {
    for (;;) {
        unsigned a = atomic_load(&g_e_seq);
        if (a & 1) continue;
        const bool on = g_fit_on;
        memcpy(f, g_fit[eye ? 1 : 0], 4 * sizeof *f);
        if (atomic_load(&g_e_seq) == a) return on;
    }
}
// S: x' = (x + cx z) / (hx |P00|), y' = (y + cy z) / (hy |P11|), z, w unchanged, with c = half the difference and h = half the sum of the
// eye's tangents: P * S maps the eye's own tangent range to [-1, 1] in x and y (a symmetric P keeps its sign convention).
static bool fit_s(int eye, float p00, float p11, float s[4]) {   // kx, cx*kx, ky, cy*ky
    bool on;
    float f[4];
    for (;;) {
        unsigned a = atomic_load(&g_e_seq);
        if (a & 1) continue;
        on = g_fit_on;
        memcpy(f, g_fit[eye ? 1 : 0], sizeof f);
        if (atomic_load(&g_e_seq) == a) break;
    }
    if (!on || fabsf(p00) < 1e-4f || fabsf(p11) < 1e-4f) return false;
    float cx = (f[1] - f[0]) * 0.5f, hx = (f[0] + f[1]) * 0.5f, cy = (f[2] - f[3]) * 0.5f, hy = (f[2] + f[3]) * 0.5f;
    if (hx < 0.05f || hy < 0.05f) return false;
    s[0] = 1.0f / (hx * fabsf(p00)), s[1] = s[0] * cx, s[2] = 1.0f / (hy * fabsf(p11)), s[3] = s[2] * cy;
    return true;
}
void xr_eye_fit_proj(int eye, double p[16]) {
    float s[4];
    if (!fit_s(eye, (float)p[0], (float)p[5], s)) return;
    for (int r = 0; r < 4; r++) {
        double a = p[r * 4], b = p[r * 4 + 1];
        p[r * 4] = a * s[0], p[r * 4 + 1] = b * s[2];
        p[r * 4 + 2] += a * s[1] + b * s[3];
    }
}
bool xr_eye_is_pair(void) { return memcmp(g_e, g_e2, sizeof g_e) != 0 || g_fit_on; }
void xr_eye_set_pair(const float el[16], const float er[16]) {
    if (el && er) {
        atomic_fetch_add(&g_e_seq, 1);
        memcpy(g_e, el, sizeof g_e);
        memcpy(g_e2, er, sizeof g_e2);
        g_fit_on = false;
        atomic_fetch_add(&g_e_seq, 1);
    }
    atomic_store(&g_on, el && er ? 1 : 0);
}
void xr_eye_set(const float e[16]) {
    if (e) {
        atomic_fetch_add(&g_e_seq, 1);
        g_fit_on = false;
        memcpy(g_e, e, sizeof g_e);
        memcpy(g_e2, e, sizeof g_e2);
        atomic_fetch_add(&g_e_seq, 1);
    }
    atomic_store(&g_on, e ? 1 : 0);
}
static void read_e_eye(float out[16], int eye) {
    for (;;) {
        unsigned a = atomic_load(&g_e_seq);
        if (a & 1) continue;
        memcpy(out, eye ? g_e2 : g_e, sizeof g_e);
        if (atomic_load(&g_e_seq) == a) return;
    }
}
static void read_e(float out[16]) { read_e_eye(out, 0); }

bool xr_eye_active(void) {
    int m = cycle_mode();
    if (m >= 0) {
        static int last = -1;
        if (m != last) {
            static const float k[5][3] = {{0, 0, 0}, {30, 0, 0}, {0, 20, 0}, {0, 0, 15}, {0, 0, 0}};
            build_e(k[m][0], k[m][1] * 3.14159265f / 180, k[m][2] * 3.14159265f / 180);
            LOG("[xr_eye] cycle step %d: x %.0f yaw %.0f pitch %.0f\n", m, k[m][0], k[m][1], k[m][2]);
            last = m;
        }
        return m == 1 || m == 2 || m == 3;
    }
    if (atomic_load(&g_on) < 0) env_init();
    return atomic_load(&g_on) == 1;
}

static bool near0(float a, float b) { return fabsf(a - b) < 1e-4f; }

// The main camera's projection, as last recognised (P + orthonormal view). Draws whose buffer 0 starts with exactly
// these 16 floats use the main camera too, whatever follows (Link's hair, hands and eyes carry no plain view there).
// The latch expires when no draw re-confirmed it for 3 presents (a camera change, a menu), and only draws into the
// main render target (the size the main camera was recognised in) are patched: shadow maps, reflection / menu-model
// cameras that render elsewhere keep theirs.
// (render thread: an "up" pair. The draw path writes it; the game thread gets the copy of the newest finished frame)
static struct EyeLatch {
    float main_p[16];
    uint64_t p_frame;          // present count when the latch was last confirmed
    unsigned rt_w, rt_h;       // the main render target's size
    uint32_t latch_gen;        // bumped whenever g_main_p / g_rt_w / g_rt_h change (the per-eye patch memo below)
    bool rec_main;             // the last xr_eye_recognize that returned true took the main path (it confirmed the latch)
} g_eye_latch[2];
RTHR_SHARE_CTOR(g_eye_latch, true)
#define g_main_p (g_eye_latch[rthr_side()].main_p)
#define g_p_frame (g_eye_latch[rthr_side()].p_frame)
#define g_rt_w (g_eye_latch[rthr_side()].rt_w)
#define g_rt_h (g_eye_latch[rthr_side()].rt_h)
#define g_latch_gen (g_eye_latch[rthr_side()].latch_gen)
#define g_rec_main (g_eye_latch[rthr_side()].rec_main)

// A planar-reflection camera (the lake): a smaller target drawn with a MIRRORED copy of the main camera (the view's rotation has a negative determinant) or the same
// field as the main one. The water samples that picture with screen coordinates of ITS OWN eye image, so the picture has to be drawn per eye through the same eye
// transform (P * E, fitted) as the main camera, not once from the head centre (else the water in the lake reflects the wrong things and looks
// green"). Never re-latches the main camera. LARECOMP_SSHD_MV_REFL=0 turns it off (the old behaviour: the reflection stays mono).
static bool refl_camera(const float *u, uint64_t size, unsigned rt_w, unsigned rt_h) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_MV_REFL"); on = !(e && atoi(e) == 0); }
    if (!on || !g_p_frame || size < 28 * 4 || rt_w < 128 || rt_h < 128) return false;
    if (!(near0(u[12], 0) && near0(u[13], 0) && near0(u[14], -1) && near0(u[15], 0) && fabsf(u[0]) > 0.1f && fabsf(u[5]) > 0.1f)) {
        static unsigned seen_sz[16];
        static int ns;
        unsigned key = rt_w * 4099u + rt_h;
        bool have = false;
        for (int i = 0; i < ns; i++) have |= seen_sz[i] == key;
        if (!have && ns < 16) { seen_sz[ns++] = key; LOG("[xr_eye] draw in a smaller %ux%u target whose cbuf 0 is not a perspective camera: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n", rt_w, rt_h,
            (double)u[0], (double)u[1], (double)u[2], (double)u[3], (double)u[4], (double)u[5], (double)u[6], (double)u[7], (double)u[8], (double)u[9], (double)u[10], (double)u[11], (double)u[12], (double)u[13], (double)u[14], (double)u[15]); }
        return false;
    }
    const float *v = u + 16;
    for (int r = 0; r < 3; r++) if (fabsf(v[r * 4] * v[r * 4] + v[r * 4 + 1] * v[r * 4 + 1] + v[r * 4 + 2] * v[r * 4 + 2] - 1) > 1e-3f) return false;
    float det = v[0] * (v[5] * v[10] - v[6] * v[9]) - v[1] * (v[4] * v[10] - v[6] * v[8]) + v[2] * (v[4] * v[9] - v[5] * v[8]);
    bool same_fov = fabsf(fabsf(u[0]) - fabsf(g_main_p[0])) < 0.03f * fabsf(g_main_p[0]) && fabsf(fabsf(u[5]) - fabsf(g_main_p[5])) < 0.03f * fabsf(g_main_p[5]);
    bool ok = det < 0 || same_fov;
    static int said;
    static uint32_t keys[48];
    uint32_t key = (rt_w * 31u + rt_h) * 7u + (det < 0 ? 1u : 0u) + ((uint32_t)(fabsf(u[0]) * 1000.0f) << 12);   // one line per kind of camera (size, field, mirrored), not per draw
    bool seen = false;
    for (int i = 0; i < said; i++) seen |= keys[i] == key;
    if (!seen && said < 48) {
        keys[said++] = key;
        LOG("[xr_eye] camera in a %ux%u target (main %ux%u): P00 %.3f P11 %.3f (main %.3f %.3f), view det %+.2f -> %s\n", rt_w, rt_h, g_rt_w, g_rt_h, (double)u[0], (double)u[5],
            (double)g_main_p[0], (double)g_main_p[5], (double)det, ok ? "reflection camera: drawn per eye" : "not the eyes' camera");
    }
    return ok;
}

// The latched projection, up to the game's own rounding (xr_same_proj). LARECOMP_SSHD_EYE_PROJ_EXACT=1: bit for bit, as before (test).
static bool latched_proj(const float *u) {
    if (!memcmp(u, g_main_p, sizeof g_main_p)) return true;
    static int exact = -1;
    if (exact < 0) { const char *e = getenv("LARECOMP_SSHD_EYE_PROJ_EXACT"); exact = e && atoi(e) != 0; }
    if (exact || !xr_same_proj(u, g_main_p)) return false;
    static int said;
    if (!said++) LOG("[xr_eye] a camera whose projection differs from the main one only by rounding (P00 %.9g against %.9g) is taken as the main camera (the sky dome)\n", (double)u[0], (double)g_main_p[0]);
    return true;
}

// Recognition only (no patch): is this vertex cbuf 0 the main camera's? Same latch as the patch below; also used by the
// multiview inventory / promotion (runtime/nvn/vulkan/exec.c) when the per-eye patch is not active.
bool xr_eye_recognize(const void *src, uint64_t size, unsigned rt_w, unsigned rt_h) {
    if (size < 16 * 4) return false;
    const float *u = (const float *)src;
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    bool have = g_p_frame && now <= g_p_frame + 3;
    bool other_rt = have && (rt_w != g_rt_w || rt_h != g_rt_h);
    // another target: only a LARGER one may take the latch over (the main pass is the biggest perspective target)
    if (other_rt && (uint64_t)rt_w * rt_h <= (uint64_t)g_rt_w * g_rt_h) { g_rec_main = false; return refl_camera(u, size, rt_w, rt_h); }
    bool same_p = have && !other_rt && latched_proj(u);
    if (!same_p) {
        // perspective (rows 2-3 as SSHD writes them: 0 0 0 1 / 0 0 -1 0, or a conventional 0 0 a b / 0 0 -1 0)
        if (size < 28 * 4 || !(near0(u[12], 0) && near0(u[13], 0) && near0(u[14], -1) && near0(u[15], 0) && fabsf(u[0]) > 0.1f && fabsf(u[5]) > 0.1f))
            return false;
        const float *v = u + 16;  // the view's rotation rows must be unit length (not a shadow / UI setup)
        for (int r = 0; r < 3; r++) if (fabsf(v[r * 4] * v[r * 4] + v[r * 4 + 1] * v[r * 4 + 1] + v[r * 4 + 2] * v[r * 4 + 2] - 1) > 1e-3f) return false;
        memcpy(g_main_p, u, sizeof g_main_p);  // (render thread only)
        g_rt_w = rt_w, g_rt_h = rt_h;
        g_latch_gen++;
    }
    g_p_frame = now ? now : 1;
    g_rec_main = true;
    return true;
}

// Every draw asks this up to three times (buffer 0 for eye 0, and both eyes' rows for the multiview shaders), and nearly
// all of them with the same camera block: 3.5 % of the game thread in Skyloft on the Quest 3. The answer depends only on
// what is compared below - the block's first 28 floats (the patch replaces the first 16, recognition reads 28), the
// target size, the eye, the latch (g_latch_gen), the eye transforms and fit (g_e_seq: they may change on an XR thread at
// any time) and the first-person near plane - so the last few answers of this present are kept per eye. Render thread only.
// LARECOMP_SSHD_EYE_MEMO=0: computed every time, as before.
typedef struct { bool used, ok, main_path; uint8_t nbytes; uint64_t frame; uint32_t latch; unsigned seq, rw, rh; float near_u; float u[28], out[16]; bool mirror; } EyeMemo;
static EyeMemo g_memo[2][4];
static unsigned g_memo_next[2];

// The mirror floor's pass (B400): the next draws are its picture, to be made for the eyes (xr_mirror.h). LARECOMP_SSHD_MIRROR_EYE=0: off.
static bool g_mirror_draw;                                               // render thread
// shown camera x game camera^-1. The camera hook writes it on the game thread; a shared pair (nvn/render_thread.h), so every queued frame
// is drawn with the cameras it was queued with - never half of the next one's.
static struct MirrorShared { float c[12]; } g_mirror_sh[2] = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}}, {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}}};
RTHR_SHARE_CTOR(g_mirror_sh, false)
#define g_mirror_c (g_mirror_sh[rthr_side()].c)
void xr_eye_mirror_cameras(const float gpos[3], const float gat[3], const float pos[3], const float at[3]) { xr_mirror_camera(gpos, gat, pos, at, g_mirror_c); }
// Where a mirrored draw's view-space point t lands in the shown camera's view (false: this draw is not being swapped).
bool xr_eye_mirror_point(const float t[3], float p[3]) {
    if (!g_mirror_draw) return false;
    for (int r = 0; r < 3; r++) p[r] = g_mirror_c[r * 4] * t[0] - g_mirror_c[r * 4 + 1] * t[1] + g_mirror_c[r * 4 + 2] * t[2] + g_mirror_c[r * 4 + 3];
    return true;
}
void xr_eye_mirror_draw(bool on) {
    static int en = -1;
    if (en < 0) { const char *e = getenv("LARECOMP_SSHD_MIRROR_EYE"); en = !(e && atoi(e) == 0); }
    g_mirror_draw = on && en;
}
bool xr_eye_patch_cbuf0_eye(const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h, int eye) {
    if (!xr_eye_active() || size < 16 * 4 || size > cap) return false;
    const float *u = (const float *)src;
    static int memo_on = -1;
    if (memo_on < 0) { const char *e = getenv("LARECOMP_SSHD_EYE_MEMO"); memo_on = !(e && atoi(e) == 0); }
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    unsigned seq = atomic_load(&g_e_seq);
    float near_u = xr_fp_near_units();
    uint8_t nbytes = size >= 28 * 4 ? 28 * 4 : 16 * 4;  // (what recognition and the patch read; between the two sizes recognition only reads 16 floats)
    // The latched projection again, in the latched target: xr_eye_recognize says yes without reading the view rows
    // (floats 16..27 - the draw's own model-view for props and skinned meshes), so they are not part of the question.
    bool same_p = g_p_frame && now <= g_p_frame + 3 && rt_w == g_rt_w && rt_h == g_rt_h && latched_proj(u);
    if (same_p) nbytes = 16 * 4 + 1;  // (its own kind of entry: 16 floats compared)
    int ei = eye ? 1 : 0;
    if (memo_on && !(seq & 1)) {
        for (int i = 0; i < 4; i++) {
            EyeMemo *m = &g_memo[ei][i];
            if (!m->used || m->mirror != g_mirror_draw || m->frame != now || m->latch != g_latch_gen || m->seq != seq || m->rw != rt_w || m->rh != rt_h || m->nbytes != nbytes ||
                memcmp(&m->near_u, &near_u, sizeof near_u) || memcmp(m->u, u, nbytes & ~1u)) continue;
            if (!m->ok) return false;
            if (m->main_path) g_p_frame = now ? now : 1;  // (what xr_eye_recognize does when it confirms the latch)
            memcpy(dst, src, size);
            memcpy(dst, m->out, sizeof m->out);
            return true;
        }
    }
    uint32_t latch0 = g_latch_gen;
    bool ok = xr_eye_recognize(src, size, rt_w, rt_h);
    // The mirror pass: recognition leaves some of its programs out (the sky dome and a sky plane, measured), and a program left on the
    // game's camera paints another view's sky into the floor. So the pass decides, not the program.
    if (!ok && g_mirror_draw && g_p_frame && rt_w == g_rt_w && rt_h == g_rt_h && xr_mirror_proj(u)) ok = true;
    if (ok) {
        float e[16];
        read_e_eye(e, eye);
        memcpy(dst, src, size);
        float pf[16];
        memcpy(pf, u, sizeof pf);
        double pd[16];
        for (int i = 0; i < 16; i++) pd[i] = pf[i];
        xr_eye_fit_proj(eye, pd);
        for (int i = 0; i < 16; i++) pf[i] = (float)pd[i];
        xr_eye_near_patch(pf);   // (first person: the near plane moved out, same stored depth: see below)
        mul44(pf, e, (float *)dst);
        if (g_mirror_draw) xr_mirror_patch((float *)dst, g_mirror_c);
    }
    // kept only if nothing it depends on moved while it was computed (the latch by this very call: the next identical
    // call takes the "same projection" path, which gives the same answer, so the new generation is the one to keep)
    if (memo_on && !(seq & 1) && atomic_load(&g_e_seq) == seq && (g_latch_gen == latch0 || ok)) {
        float near2 = xr_fp_near_units();
        if (!memcmp(&near2, &near_u, sizeof near_u)) {
            EyeMemo *m = &g_memo[ei][g_memo_next[ei]++ & 3];
            m->mirror = g_mirror_draw, m->used = true, m->ok = ok, m->main_path = ok && g_rec_main, m->nbytes = nbytes, m->frame = now, m->latch = g_latch_gen, m->seq = seq, m->rw = rt_w, m->rh = rt_h, m->near_u = near_u;
            memcpy(m->u, u, nbytes & ~1u);
            if (ok) memcpy(m->out, dst, sizeof m->out);
        }
    }
    return ok;
}

// Near plane. SSHD's main camera is a reverse-Z projection with depth = 1 / distance: P row 2 = (0, 0, a, 1), a = 1 / far (160000), so the near clip (z_clip <= w) is at 1 / (1 + a) = 1 unit.
// The game's own frustum near is not a field we can raise (the dCamera object holds no {fov, tan, near, far} row: searched +0x20..+0x700), so the projection is rewritten:
// row 2 = (0, 0, a', b') with b' = n / (1 - n / far), a' = b' / far clips at distance n and far, and writes ndc = b' / d - a'. The viewport's depth range is then [0, 1 / n]
// (xr_eye_near_depth_scale, exec.c draw_ for these draws): stored depth = ndc / n = 1 / d - a' / n ~ 1 / d - a again, so every depth-reading effect sees the values it always saw.
bool xr_eye_near_patch(float p[16]) {
    float n = xr_fp_near_units();
    if (!(n > 1.5f) || fabsf(p[11] - 1.0f) > 1e-3f || !(p[10] > 1e-9f && p[10] < 0.01f)) return false;
    float far_ = p[11] / p[10];
    if (n > far_ * 0.01f) return false;
    float b = n / (1.0f - n / far_);
    { static int said; if (said++ == 0) LOG("[xr_eye] first person near plane %.0f: projection z row (%g, %g) -> (%g, %g), far %.0f, viewport depth range max 1/%.0f\n", (double)n, (double)p[10], (double)p[11], (double)(b / far_), (double)b, (double)far_, (double)n); }
    p[10] = b / far_, p[11] = b;
    return true;
}
float xr_eye_near_depth_scale(void) {   // the viewport's depth range maximum for a main-camera draw: 1 / n (0 = leave the viewport alone)
    float n = xr_fp_near_units();
    return n > 1.5f ? 1.0f / n : 0.0f;
}

bool xr_eye_patch_cbuf0(const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h) {
    return xr_eye_patch_cbuf0_eye(src, size, dst, cap, rt_w, rt_h, 0);
}

bool xr_eye_current(float e[16]) {
    if (!xr_eye_active()) return false;
    read_e(e);
    return true;
}
bool xr_eye_current_eye(int eye, float e[16]) {
    if (!xr_eye_active()) return false;
    read_e_eye(e, eye ? 1 : 0);
    return true;
}

// For the HUD depth (xr_hud.c). Returns 0: no stereo / no main camera ever seen; 1: the main camera was already
// recognised during this present (what is drawn now comes after the 3D pass); 2: no main camera for 3+ presents
// (a menu / pause screen: the HUD is all there is). Gives the last main camera's P[0][0] and render target size and
// the eye's view-space x offset (E[0][3] = -eye x).
int xr_eye_main_state(float *p00, unsigned *rt_w, unsigned *rt_h, float *eye_x) { return xr_eye_main_state_eye(0, p00, rt_w, rt_h, eye_x); }
int xr_eye_main_state_eye(int eye, float *p00, unsigned *rt_w, unsigned *rt_h, float *eye_x) {
    extern uint64_t renderer_present_count(void);
    if (!xr_eye_active() || !g_p_frame) return 0;
    uint64_t now = renderer_present_count();
    int st = now == g_p_frame ? 1 : now > g_p_frame + 2 ? 2 : 0;
    if (!st) return 0;
    float e[16];
    read_e_eye(e, eye);
    *p00 = g_main_p[0], *rt_w = g_rt_w, *rt_h = g_rt_h, *eye_x = e[3];
    return st;
}

// The last recognised main camera's field: P[0][0], P[1][1] (tan of the half angles are 1 / |P00|, 1 / |P11|), and how many presents ago
// it was last confirmed (0 = this present). False when none was ever seen. Works whether or not an eye transform is active.
// The last recognised main camera's third matrix row {0, 0, a, b}: the depth the game stores is (b / dist - a) for the view-space distance dist along the camera axis
// (SSHD writes a = 0, b = 1: stored = 1 / dist, reverse Z, 0 = infinity). Only the stream host's depth strip reads it (the eye shear / E leave this row alone).
bool xr_eye_main_zrow(float *a, float *b) {
    if (!g_p_frame) return false;
    *a = g_main_p[10], *b = g_main_p[11];
    return true;
}
bool xr_eye_main_fov(float *p00, float *p11, uint64_t *age) {
    extern uint64_t renderer_present_count(void);
    if (!g_p_frame) return false;
    uint64_t now = renderer_present_count();
    *p00 = g_main_p[0], *p11 = g_main_p[5], *age = now > g_p_frame ? now - g_p_frame : 0;
    if (!rthr_render()) { uint64_t lag = rthr_feedback_lag(); *age = *age > lag ? *age - lag : 0; }  // (the game thread's copy is from an older frame: not the camera's age)
    return true;
}

// Where straight ahead lands in this eye's fitted image (NDC), for 2D layers drawn in the eye images (the HUD): the asymmetric
// per-eye fit moves the view centre off the image centre (Quest 3: 54 deg out / 40 deg in, about 0.24 NDC), so a HUD at NDC 0 in both
// eyes points in two directions and reads cross-eyed. False without a per-eye fit.
bool xr_eye_fit_center(int eye, float *ox, float *oy) {
    float s[4];
    if (!fit_s(eye, g_main_p[0], g_main_p[5], s)) return false;
    // straight ahead (x = y = 0): x' = cx z / (hx |P00|), NDC = P00 x' / w with w = -z (or z): the sign comes from P00 / P11
    *ox = -(g_main_p[0] < 0 ? -1.0f : 1.0f) * s[1] * fabsf(g_main_p[0]);
    *oy = -(g_main_p[5] < 0 ? -1.0f : 1.0f) * s[3] * fabsf(g_main_p[5]);
    return true;
}
