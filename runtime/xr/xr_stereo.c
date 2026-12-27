// sshd-quest VR: Quest stereo mode, the game thread's side (LARECOMP_SSHD_XR_MODE=stereo, quest flavor; see runtime/xr/xr.h and README.md).
// One game frame per eye (alternate frames, the same loop as the SBS preview: device.c sbs_set_eye): after every present this picks the eye
// of the next frame, takes the head pose the frame thread located at the predicted display time (xr.c locate_head), latches it for the pair
// (at the left eye; the right eye reuses it, so both eyes show one moment), and turns it into
//   * the game camera's yaw / pitch (xr_head.c: culling, aiming follow the head; LARECOMP_SSHD_XR_HEAD_GAME=0: render side only),
//   * the eye transform E (xr_eye.c: P * E) with the runtime's own eye offset (the real IPD, not a fixed one),
//   * the pose and field the finished image is submitted with (XrEyeMeta; the compositor reprojects it to the display-time pose).
// Flat view (menus, cutscenes, no 3D camera): E = identity and the frame goes to the virtual screen. `xr_view_wants_flat()` is the hook of the
// view-state code (runtime/xr/xr_view.c, another branch); this file's weak default says false, so only the "no main camera" rule applies here.
// Test without a head: LARECOMP_SSHD_XR_FAKEHEAD=yaw-sweep | pitch-sweep | move-sweep (+-40 deg / +-20 deg / +-0.3 m, 10 s period) moves the
// rendered view while the submitted pose stays the real one, so the picture sweeps in the headset even when nobody wears it.
#ifdef SKY_XR
#include <math.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "xr.h"
#include "xr_place.h"
#include "xr_comfort.h"
#include "xr_eye.h"
#include "xr_fov.h"
#include "xr_head.h"
#include "../rt.h"
#include "../nvn/render_thread.h"
#include <stdatomic.h>
static float g_test_look[2];   // (test) the level head turned by the drive file
static atomic_int g_test_look_n;
void xr_stereo_test_look(float yaw_deg, float pitch_deg) { g_test_look[0] = yaw_deg, g_test_look[1] = pitch_deg; atomic_fetch_add(&g_test_look_n, 1); }

__attribute__((weak)) bool xr_view_wants_flat(void) { return false; }

static struct {
    bool init;
    int fov_mode;                   // 0 off, 1 eye, 2 fixed
    bool fit;                       // the eye images cover each headset eye's own (asymmetric) field (LARECOMP_SSHD_XR_FIT, needs the widened game FOV)
    bool head_game;                 // yaw / pitch into the game camera
    int fake;                       // 0 off, 1 yaw, 2 pitch, 3 move
    float units_per_m;              // game units per metre (1 unit ~ 1 cm)
    bool ref_set;                   // the reference (what looks straight ahead in the game)
    float ref_q[4], ref_p[3];
    uint32_t recenter;
    bool flat, was_flat;
    int eye;                        // the eye of the frame being drawn now (-1 flat)
    XrHeadSample latch;             // the pair's head sample
    uint64_t latch_ns;              // when it was taken (CLOCK_MONOTONIC ns)
    bool latched;
    XrEyeMeta meta;                 // what the frame being drawn is submitted with
    XrEyeMeta meta_e[2];            // multiview: each eye's (one game frame, two images)
    float yaw, pitch;               // the last head yaw / pitch (log)
    bool yp_applied;                // the game camera takes them: they are left out of E
    bool pair_fit;                  // (the last latch: a multiview pair with the per-eye fit)
    uint64_t relatch_key;           // render thread: the latch_ns of the game latch the copy below was re-latched for
    uint64_t pairs, flat_frames, no_head;
    double t0;
} g_stereo_sh[2];
// (render thread: a shared pair. The game thread latches the head for its next frame here; the frame being rendered is submitted with the
// pose and field it was latched with: its own copy, taken when its present was queued)
RTHR_SHARE_CTOR(g_stereo_sh, false)
#define S (g_stereo_sh[rthr_side()])

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static void qmul(const float a[4], const float b[4], float o[4]) {   // x y z w
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void qrot(const float q[4], const float v[3], float o[3]) {   // q * v * q^-1
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}

static void init(void) {
    S.init = true;
    const char *hg = getenv("LARECOMP_SSHD_XR_HEAD_GAME"), *fk = getenv("LARECOMP_SSHD_XR_FAKEHEAD"), *sc = getenv("LARECOMP_SSHD_XR_UNITS_PER_M");
    S.head_game = !(hg && atoi(hg) == 0);
    S.fake = !fk ? 0 : !strcmp(fk, "yaw-sweep") ? 1 : !strcmp(fk, "pitch-sweep") ? 2 : !strcmp(fk, "move-sweep") ? 3 : 0;
    S.units_per_m = sc && atof(sc) > 1 ? (float)atof(sc) : 100.0f;
    { const char *ft = getenv("LARECOMP_SSHD_XR_FIT"); S.fit = !(ft && atoi(ft) == 0); }
    S.eye = -1, S.t0 = now_s();
    xr_log("stereo: head into the game camera %s, %.0f game units per metre, fake head %s", S.head_game ? "on" : "off", (double)S.units_per_m, fk ? fk : "off");
}

// The eye transform E (4x4 row-major, view space -> eye space, as xr_eye.h) and the submitted meta for one eye of the latched pair.
// re: the render thread's re-latch (xr_stereo_relatch): a newer head sample, the yaw / pitch the game camera took and the reference stay the game latch's.
static void eye_transform(int eye, float e[16], bool re) {
    const XrHeadSample *h = &S.latch;
    if (!re && (!S.ref_set || S.recenter != h->recenter)) {   // the first stereo pair, a recenter, or back from the screen: straight ahead = the game's forward
        float qq[4] = {h->head.q[0], h->head.q[1], h->head.q[2], h->head.q[3]};
        const float yaw = xr_place_heading(qq);   // (the body's heading, also from a headset that lies past the vertical)
        S.ref_q[0] = 0, S.ref_q[1] = sinf(yaw * 0.5f), S.ref_q[2] = 0, S.ref_q[3] = cosf(yaw * 0.5f);
        memcpy(S.ref_p, h->head.p, sizeof S.ref_p);
        S.ref_set = true, S.recenter = h->recenter;
        xr_log("stereo: reference pose set: yaw %.1f deg, head at %.2f %.2f %.2f m", (double)(yaw * 57.29578f), (double)h->head.p[0], (double)h->head.p[1],
               (double)h->head.p[2]);
    }
    {   // the head as the headset reports it, every 2 s (a test run on a headset nobody should be wearing ends itself when it moves)
        static double last;
        double t = now_s();
        if (t - last >= 2.0) last = t, xr_log("realhead %.3f %.3f %.3f q %.3f %.3f %.3f %.3f", (double)h->head.p[0], (double)h->head.p[1], (double)h->head.p[2], (double)h->head.q[0], (double)h->head.q[1], (double)h->head.q[2], (double)h->head.q[3]);
    }
    float rc[4] = {-S.ref_q[0], -S.ref_q[1], -S.ref_q[2], S.ref_q[3]}, q[4], d[3], p[3];
    for (int i = 0; i < 3; i++) d[i] = h->head.p[i] - S.ref_p[i];
    qmul(rc, h->head.q, q);
    qrot(rc, d, p);
    // the fake head moves what is rendered, not what is submitted: the picture sweeps while the real (still) head does not
    if (S.fake) {
        float t = (float)(now_s() - S.t0), s = sinf(t * 6.2831853f / 10.0f);
        if (S.fake == 1) { float a = 40.0f * 0.0174533f * s, r[4] = {0, sinf(a * 0.5f), 0, cosf(a * 0.5f)}, o[4]; qmul(r, q, o); memcpy(q, o, sizeof o); }
        else if (S.fake == 2) { float a = 20.0f * 0.0174533f * s, r[4] = {sinf(a * 0.5f), 0, 0, cosf(a * 0.5f)}, o[4]; qmul(q, r, o); memcpy(q, o, sizeof o); }
        else p[0] += 0.3f * s;
    }
    {   // LARECOMP_SSHD_XR_HEAD_LEVEL=1 (test, nobody wearing it): the rendered view is level and straight ahead whatever way the headset lies; the submitted pose stays the real one
        static int lvl = -1; static float ly, lp; static int seen;   // =1[,<yaw deg>[,<pitch deg>]]: also turned by that much (to look away from a wall, or down at the hands)
        if (lvl < 0) { const char *e = getenv("LARECOMP_SSHD_XR_HEAD_LEVEL"); lvl = e && atoi(e) != 0; if (lvl) sscanf(e, "%*d,%f,%f", &ly, &lp); }
        if (lvl) {
            if (seen != atomic_load(&g_test_look_n)) seen = atomic_load(&g_test_look_n), ly = g_test_look[0], lp = g_test_look[1];   // (" look=<yaw>,<pitch> " in xrdrive.txt)
            float a = ly * 0.00872664626f, b = lp * 0.00872664626f, qy[4] = {0, sinf(a), 0, cosf(a)}, qp[4] = {sinf(b), 0, 0, cosf(b)};
            qmul(qy, qp, q), p[0] = p[1] = p[2] = 0;
        }
    }
    {   // LARECOMP_SSHD_HEAD_SEQ (test, xr_head.c): a level, still head turned as the script says, in place of the tracked one
        extern bool xr_head_test_pose(float *yaw, float *pitch, float *roll);
        float ty, tp, tr;
        if (xr_head_test_pose(&ty, &tp, &tr)) {
            float qy[4] = {0, sinf(ty * 0.5f), 0, cosf(ty * 0.5f)}, qp[4] = {sinf(tp * 0.5f), 0, 0, cosf(tp * 0.5f)}, qr[4] = {0, 0, sinf(tr * 0.5f), cosf(tr * 0.5f)}, qyp[4];
            qmul(qy, qp, qyp);
            qmul(qyp, qr, q);
            p[0] = p[1] = p[2] = 0;
        }
    }
    if (S.head_game) {
        float f0[3] = {0, 0, -1}, f[3];
        qrot(q, f0, f);
        float yaw = atan2f(-f[0], -f[2]), pitch = asinf(f[1] < -1 ? -1 : f[1] > 1 ? 1 : f[1]);
        if (re) yaw = S.yaw, pitch = S.pitch;   // (what the game camera of this frame was given)
        else {
            S.yaw = yaw, S.pitch = pitch;
            xr_head_set(true, yaw, pitch);
            { extern void kat_sshd_set_cam_yaw(float yaw); kat_sshd_set_cam_yaw(yaw); }   // (treadmill body mode: the camera turned by the head)
            // only take yaw / pitch out of E while the game camera really takes them (else the picture would lose them)
            extern uint64_t renderer_present_count(void);
            uint64_t pc = renderer_present_count();
            S.yp_applied = xr_head_applied_since(pc > 3 ? pc - 3 : 0);
        }
        if (S.yp_applied) {
            float qy[4] = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)}, qp[4] = {sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f)}, qyp[4], qi[4], qr[4], pr[3];
            qmul(qy, qp, qyp);
            qi[0] = -qyp[0], qi[1] = -qyp[1], qi[2] = -qyp[2], qi[3] = qyp[3];
            qmul(qi, q, qr);      // the residual rotation (roll)
            qrot(qi, p, pr);      // the head's movement, in the turned camera's frame
            memcpy(q, qr, sizeof qr);
            memcpy(p, pr, sizeof pr);
        }
    }
    // the eye: the runtime's offset in head space, turned by the head
    float ro[3];
    qrot(q, h->eye_pos[eye], ro);
    float pe[3] = {p[0] * S.units_per_m + ro[0] * S.units_per_m, p[1] * S.units_per_m + ro[1] * S.units_per_m, p[2] * S.units_per_m + ro[2] * S.units_per_m};
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                     {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                     {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    memset(e, 0, 16 * sizeof *e);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) e[i * 4 + j] = r[j][i];   // R^T
        e[i * 4 + 3] = -(r[0][i] * pe[0] + r[1][i] * pe[1] + r[2][i] * pe[2]);
    }
    e[15] = 1;
    // submitted with: the REAL head orientation and the eye's real position in LOCAL space, and the field the game's camera has
    float real_off[3];
    qrot(h->head.q, h->eye_pos[eye], real_off);
    S.meta.pose.q[0] = h->head.q[0], S.meta.pose.q[1] = h->head.q[1], S.meta.pose.q[2] = h->head.q[2], S.meta.pose.q[3] = h->head.q[3];
    for (int i = 0; i < 3; i++) S.meta.pose.p[i] = h->head.p[i] + real_off[i];
    S.meta.latch_ns = S.latch_ns, S.meta.for_time = h->for_time;
}

// Game FOV (xr_fov.h): LARECOMP_SSHD_XR_FOV = eye (the headset's per-eye field, scaled by LARECOMP_SSHD_XR_FOV_SCALE, default 1) | <h>x<v> degrees | off (default).
// (quality.c only touches the active world camera, never the menu / map cameras.)
static void fov_update(const XrHeadSample *h) {
    static int mode = -1;   // 0 off, 1 eye, 2 fixed (file-level S.fov_mode)
    static float fh, fv, scale = 1;
    static bool on;
    if (mode < 0) {
        const char *e = getenv("LARECOMP_SSHD_XR_FOV");
        const char *sc = getenv("LARECOMP_SSHD_XR_FOV_SCALE");
        if (sc && atof(sc) > 0.1) scale = (float)atof(sc);
        mode = 1;   // default: the headset's per-eye field (the "zoom out": the world is drawn to what each eye really sees); off | 0 = the game's own camera
        if (e && (!strcmp(e, "off") || !strcmp(e, "0"))) mode = 0;
        else if (e && sscanf(e, "%fx%f", &fh, &fv) == 2) mode = 2;
        xr_log("[fov] game FOV request: %s", mode == 0 ? "off (LARECOMP_SSHD_XR_FOV=eye | <h>x<v> to widen the game camera)" : mode == 1 ? "the headset's per-eye field (default)" : "fixed");
    }
    S.fov_mode = mode;
    if (!mode) return;
    float rh = fh, rv = fv;
    if (mode == 1) {
        float a = atanf(h->fov[0][0]) + atanf(h->fov[0][1]), b = atanf(h->fov[1][0]) + atanf(h->fov[1][1]);
        rh = (a > b ? a : b) * 57.29578f * scale;
        rv = (atanf(h->fov[0][2]) + atanf(h->fov[0][3])) * 57.29578f * scale;
        if (S.fit) {   // the game camera (culling, LOD) must cover the widest side of either eye, both ways: twice the largest half angle
            float mh = 0, mv = 0;
            for (int e = 0; e < 2; e++) {
                for (int k = 0; k < 2; k++) { float t = atanf(h->fov[e][k]); if (t > mh) mh = t; }
                for (int k = 2; k < 4; k++) { float t = atanf(h->fov[e][k]); if (t > mv) mv = t; }
            }
            rh = 2 * mh * 57.29578f * scale, rv = 2 * mv * 57.29578f * scale;
        }
    }
    if (!on || fabsf(rh - fh) > 0.5f || fabsf(rv - fv) > 0.5f) {
        fh = rh, fv = rv, on = true;
        xr_fov_request(rh, rv);
        xr_log("[fov] xr_fov_request(%.1f x %.1f deg)%s", (double)rh, (double)rv, mode == 1 ? " from the headset's eye field" : "");
    }
}
// The eye of the next frame, set up as the game will draw it: returns 0 / 1, or -1 for the flat view (E = identity, the virtual screen).
static int next_impl(uint64_t next_frame, bool pair);
int xr_stereo_next(uint64_t next_frame) { return next_impl(next_frame, false); }
// Multiview (one game frame draws both eyes, device.c): both eyes' E from ONE head sample; 0 = stereo, -1 = the flat view.
int xr_stereo_next_pair(uint64_t next_frame) { return next_impl(next_frame, true); }
static int next_impl(uint64_t next_frame, bool pair) {
    if (!S.init) init();
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // the flat view: asked for by the view-state code, or no 3D camera was drawn for 3+ presents (menu, title, loading)
    float p00, p11;
    uint64_t age = 0;
    bool seen = xr_eye_main_fov(&p00, &p11, &age);
    bool want_flat = xr_view_wants_flat() || !seen || age >= 3;
    XrHeadSample hs;
    bool head = xr_head_sample(&hs);
    if (!head) { want_flat = true; S.no_head++; }
    {   // hysteresis: once flat (menu, loading), stay flat until the stereo conditions have held 6 pairs in a row: no flicker between the screen quad and the eye layers
        static int calm;
        if (S.flat && !want_flat) { if (++calm < 6) want_flat = true; } else calm = 0;
    }
    if (head) xr_comfort_set_headset_fov(hs.fov), fov_update(&hs);
    if (want_flat != S.flat || !S.init) {
        xr_log("stereo: view -> %s (present %llu, main camera %s, age %llu)", want_flat ? "flat" : "stereo", (unsigned long long)next_frame,
               seen ? "seen" : "never seen", (unsigned long long)age);
        S.flat = want_flat;
        if (want_flat) S.ref_set = false;   // (the next stereo view looks straight ahead again)
    }
    xr_stereo_set_flat(S.flat);
    if (S.flat) {
        xr_eye_set(ident);               // (active, so the main camera is still recognised: the way back into stereo)
        xr_head_set(false, 0, 0);
        S.eye = -1, S.latched = false, S.flat_frames++;
        return -1;
    }
    if (pair) {
        S.latch = hs, S.latched = true, S.latch_ns = (uint64_t)(now_s() * 1e9);
        S.pairs++;
        float e0[16], e1[16];
        eye_transform(0, e0, false);
        S.meta_e[0] = S.meta;
        eye_transform(1, e1, false);
        S.meta_e[1] = S.meta;
        // fit: P * S makes each eye image cover that eye's own tangent range; the layer is submitted with exactly that field (no resample into the display's)
        bool fit = S.fit && S.fov_mode != 0 && hs.fov[0][0] > 0.1f && hs.fov[1][0] > 0.1f;
        xr_eye_set_pair_fit(e0, e1, fit ? hs.fov : NULL);
        S.pair_fit = fit;
        xr_comfort_set_wide(fit);   // (the 2D sizes in xr_comfort.h are laid out against the field the eye images cover)
        for (int k = 0; k < 2; k++) {
            S.meta_e[k].valid = seen && p00 != 0 && p11 != 0;
            if (fit) for (int j = 0; j < 4; j++) S.meta_e[k].fov[j] = hs.fov[k][j];
            else {
                S.meta_e[k].fov[0] = S.meta_e[k].fov[1] = 1.0f / fabsf(p00);
                S.meta_e[k].fov[2] = S.meta_e[k].fov[3] = 1.0f / fabsf(p11);
            }
        }
        S.meta = S.meta_e[0];
        S.eye = 0;
        static double last_logp;
        double tp = now_s();
        if (tp - last_logp > 2.0) {
            last_logp = tp;
            xr_log("stereo (multiview): pair %llu head yaw %.1f pitch %.1f deg, game fov %.1f x %.1f deg, eye x %.1f / %.1f units, flat frames %llu, head at %.3f %.3f %.3f m", (unsigned long long)S.pairs,
                   (double)(S.yaw * 57.29578f), (double)(S.pitch * 57.29578f), (double)((atanf(S.meta.fov[0]) + atanf(S.meta.fov[1])) * 57.29578f), (double)((atanf(S.meta.fov[2]) + atanf(S.meta.fov[3])) * 57.29578f),
                   (double)-e0[3], (double)-e1[3], (unsigned long long)S.flat_frames, (double)hs.head.p[0], (double)hs.head.p[1], (double)hs.head.p[2]);
        }
        return 0;
    }
    int eye = (int)(next_frame & 1);
    if (eye == 0 || !S.latched) {   // the pair's pose is taken before its left eye and kept for the right
        S.latch = hs, S.latched = true, S.latch_ns = (uint64_t)(now_s() * 1e9);
        S.pairs++;
    }
    float e[16];
    eye_transform(eye, e, false);
    xr_eye_set(e);
    xr_comfort_set_wide(false);
    // the field the game's camera renders (the layer is submitted with exactly it)
    S.meta.valid = seen && p00 != 0 && p11 != 0;
    S.meta.fov[0] = S.meta.fov[1] = 1.0f / fabsf(p00);
    S.meta.fov[2] = S.meta.fov[3] = 1.0f / fabsf(p11);
    S.eye = eye;
    static double last_log;
    double t = now_s();
    if (t - last_log > 2.0) {
        last_log = t;
        xr_log("stereo: pair %llu eye %d head yaw %.1f pitch %.1f deg, game fov %.1f x %.1f deg, eye x %.1f units, flat frames %llu", (unsigned long long)S.pairs, eye,
               (double)(S.yaw * 57.29578f), (double)(S.pitch * 57.29578f), (double)(2 * atanf(S.meta.fov[0]) * 57.29578f), (double)(2 * atanf(S.meta.fov[2]) * 57.29578f),
               (double)-e[3], (unsigned long long)S.flat_frames);
    }
    return eye;
}

// The render thread's re-latch (nvn/render_thread.h; multiview pairs only). The game thread latched the head when it STARTED the frame (its camera took
// the yaw / pitch, E the rest); the render thread draws that frame a game frame's work later. Here, after each queued item's copies were made
// current, the frame's eye transforms and submitted poses are made again from the NEWEST head sample, once per game latch (every item of the
// frame gets the same ones): what the game camera took stays, the head's turn and movement since then go into E. The picture is drawn for, and
// submitted with, a head that is one command-list execution old instead of a whole game frame. LARECOMP_RENDER_THREAD_RELATCH=0: off.
static void stereo_relatch(void) {
    static int use = -1;
    static struct { uint64_t key; XrHeadSample hs; uint64_t ns; } R;
    if (use < 0) { const char *e = getenv("LARECOMP_RENDER_THREAD_RELATCH"); use = !(e && atoi(e) == 0); }
    if (!use || !S.init || S.flat || S.eye < 0 || !S.latched || !S.latch_ns || !xr_eye_is_pair()) return;
    if (R.key != S.latch_ns) {   // a new game frame: its sample
        XrHeadSample hs;
        if (!xr_head_sample(&hs) || hs.recenter != S.latch.recenter || hs.seq == S.latch.seq) { R.key = S.latch_ns, R.hs = S.latch, R.ns = S.latch_ns; }
        else R.key = S.latch_ns, R.hs = hs, R.ns = (uint64_t)(now_s() * 1e9);
    }
    if (R.hs.seq == S.latch.seq) return;   // (nothing newer)
    bool valid = S.meta_e[0].valid;
    float fov[2][4];
    for (int k = 0; k < 2; k++) memcpy(fov[k], S.meta_e[k].fov, sizeof fov[k]);
    S.latch = R.hs, S.latch_ns = R.ns;
    float e0[16], e1[16];
    eye_transform(0, e0, true);
    S.meta_e[0] = S.meta;
    eye_transform(1, e1, true);
    S.meta_e[1] = S.meta;
    xr_eye_set_pair_fit(e0, e1, S.pair_fit ? S.latch.fov : NULL);
    for (int k = 0; k < 2; k++) {
        S.meta_e[k].valid = valid;
        if (S.pair_fit) for (int j = 0; j < 4; j++) S.meta_e[k].fov[j] = S.latch.fov[k][j];
        else memcpy(S.meta_e[k].fov, fov[k], sizeof fov[k]);
    }
    S.meta = S.meta_e[0];
}
__attribute__((constructor)) static void stereo_relatch_ctor(void) { rthr_applied(stereo_relatch); }

// What the frame just drawn (the eye xr_stereo_next returned) is submitted with.
bool xr_stereo_meta_eye(int eye, XrEyeMeta *m) {
    if (S.eye < 0 || eye < 0 || eye > 1 || !S.meta_e[eye].valid) return false;
    *m = S.meta_e[eye];
    return true;
}
bool xr_stereo_meta(XrEyeMeta *m) {
    if (S.eye < 0 || !S.meta.valid) return false;
    *m = S.meta;
    return true;
}
#else
typedef int xr_stereo_translation_unit_is_empty_without_SKY_XR;
#endif
