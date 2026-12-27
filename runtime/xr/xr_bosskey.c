// sshd-quest VR: the boss door's key puzzle by hand. The door is high up and at a bad angle, so a small
// copy of the lock and key appears on the left hand, and the right hand moves the key around in 3D.
//
// The puzzle is the boss door actor's state CorrectKey (main+0x78e7fc). What is changed, all of it in the headset only (sshd/docs/vr-boss-key.md):
//   * the key's turn (which the game makes from the motion sensor) is the key hand's turn since the grab, one to one, no drift;
//   * the fit (the game's own: two axes within 10 degrees) takes 18 degrees, the key is drawn gently to the place from 35 on, and held there 0.2 s it snaps in (buzz);
//   * pushing the hand forward then presses A (the game's own "put it in"); its A, B (cancel) and ZR (reset) work as before;
//   * a small copy of the lock and key is drawn at the other hand (runtime/nvn/vulkan/exec_bosskey.inc; setting vr_key_mini).
// The game's own check, animation, flags and sound run as they are; the puzzle is local in co-op (the door's flags are what is shared).
// LARECOMP_SSHD_KEY=0: all of it off. LARECOMP_SSHD_KEY_HAND=left: the left hand turns the key. LARECOMP_SSHD_KEY_MINI=0|1 (over the setting),
// LARECOMP_SSHD_KEY_MINI_SCALE (0.1), LARECOMP_SSHD_KEY_MINI_GAP (game units the small key hangs further out, 0). LARECOMP_SSHD_KEY_LOG=1.
#include "xr_bosskey.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../hle.h"
#include "../rt.h"
#include "../settings.h"
#include "../nvn/render_thread.h"
#include "xr_bosskey_math.h"

#define CORRECT_KEY (MAIN_BASE + 0x78e7fcull)
#define D_PARAMS 0xc
#define D_YAW 0x13e
#define D_KEY_MODEL 0x6e8
#define D_KEY_TURN 0x10f8
#define D_PUSH 0x13dc
#define D_SUB 0x1434                        // 0 idle, 1 held (turning), 2 fits (waiting for A), 3 going in, 4 turning back
#define D_SNAP 0x13c6                       // 3 x s16
#define D_GLOW 0x1440                       // the key is in place (the game's shine)
#define START_ROT (MAIN_BASE + 0x1823cc0ull)
#define SNAP_TABLE (MAIN_BASE + 0x1823da4ull)
#define AXIS_A (MAIN_BASE + 0x1823ce4ull)
#define AXIS_B (MAIN_BASE + 0x1823d2cull)
#define PAD_A (1ull << 0)
#define KEY_OUT 100.0f

extern uint64_t renderer_present_count(void);

static int g_on = -1, g_log, g_hand = 1, g_mini_env = -1;
static float g_size = 0.1f, g_gap = 0.0f;
static bool g_hooked;

// the headset's poses (any thread writes: the input side; the game and draw threads read)
static struct { atomic_uint seq; uint64_t ns; bool head, valid[2]; float hq[4], hp[3], q[2][4], p[2][3]; } P;

void xr_bosskey_pose(const StreamPoseMsg *m) {
    atomic_fetch_add(&P.seq, 1);
    P.head = (m->flags & STREAM_POSE_HEAD_VALID) != 0;
    memcpy(P.hq, m->head.q, 16), memcpy(P.hp, m->head.p, 12);
    for (int h = 0; h < 2; h++) {
        P.valid[h] = (m->flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) != 0;
        memcpy(P.q[h], m->ctl[h].grip.q, 16), memcpy(P.p[h], m->ctl[h].grip.p, 12);
    }
    P.ns = plat_now_ns();
    atomic_fetch_add(&P.seq, 1);
}
typedef struct { bool head, valid[2]; float hq[4], hp[3], q[2][4], p[2][3]; } Pose;
static bool pose_read(Pose *o) {
    uint64_t ns;
    for (;;) {
        unsigned a = atomic_load(&P.seq);
        if (a & 1) continue;
        ns = P.ns, o->head = P.head;
        memcpy(o->hq, P.hq, 16), memcpy(o->hp, P.hp, 12), memcpy(o->valid, P.valid, sizeof o->valid), memcpy(o->q, P.q, sizeof o->q), memcpy(o->p, P.p, sizeof o->p);
        if (atomic_load(&P.seq) == a) break;
    }
    return o->head && ns && plat_now_ns() - ns < 500000000ull;
}

// the puzzle as the game thread last saw it
static struct {
    uint64_t door, seen;         // the present CorrectKey last ran (0: never)
    int sub;
    float yaw;                   // where the player looked when the puzzle began (tracking space)
    bool held;                   // h0 / m0 are those of the grab going on
    float h0[4], m0[9];
    float err;                   // how far the hand's key is from the fit (radians; 10 when not known)
    double fit_since;
    bool fits;                   // ... for this frame's check
    BkPush push, toward;
    double pulse_at;             // the push's A press began (0: none)
    atomic_bool swallow;         // A is still held from the grab when the key snaps: the game would take it as "put it in" at once
} K = {.err = 10};
static _Atomic int g_buzz_ms;
static float g_buzz_amp;

static struct XrKeyShared { uint64_t frame; int sub; float yaw, door_yaw, key[3], lock[3]; } g_sh[2];
RTHR_SHARE_CTOR(g_sh, false)

static double now_s(void) { return (double)plat_now_ns() * 1e-9; }
static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 3); }
static void rd34(uint64_t a, float m[9]) { const float *f = (const float *)(uintptr_t)a; for (int r = 0; r < 3; r++) memcpy(m + r * 3, f + r * 4, 12); }
static void wr34(uint64_t a, const float m[9]) { float *f = (float *)(uintptr_t)a; for (int r = 0; r < 3; r++) memcpy(f + r * 4, m + r * 3, 12); }
static int door_type(uint64_t door) { return (int)(*(const uint32_t *)(uintptr_t)(door + D_PARAMS) & 0x3f); }
static bool mini_on(void) { return g_mini_env >= 0 ? g_mini_env != 0 : g_settings.vr_key_mini; }
static void buzz(float amp, int ms) { g_buzz_amp = amp; atomic_store(&g_buzz_ms, ms); }

bool xr_bosskey_take_buzz(float *amp, int *ms) {
    int v = atomic_exchange(&g_buzz_ms, 0);
    if (!v) return false;
    *amp = g_buzz_amp, *ms = v;
    return true;
}

// The key's start turn: Ry(y) Rx(x) Rz(z) of the s16 angles in the game's table (as main+0xf28568 builds it)
static void start_turn(int t, float out[9]) {
    const int16_t *a = (const int16_t *)(uintptr_t)(START_ROT + 6u * (unsigned)t);
    float x[9], y[9], z[9];
    bk_rx((float)(uint16_t)a[0] * BK_PI / 32768.0f, x), bk_ry((float)(uint16_t)a[1] * BK_PI / 32768.0f, y), bk_rz((float)(uint16_t)a[2] * BK_PI / 32768.0f, z);
    bk_mul(y, x, out), bk_mul(out, z, out);
}
static bool target_of(uint64_t door, float out[9]) {
    const int t = door_type(door);
    if (t > 5) return false;
    float A[3], B[3], S[9];
    memcpy(A, (const void *)(uintptr_t)(AXIS_A + 12u * (unsigned)t), 12), memcpy(B, (const void *)(uintptr_t)(AXIS_B + 12u * (unsigned)t), 12);
    start_turn(t, S);
    return bk_target(A, B, S, out);
}

// The key in the hand, after the game's own frame (which turned it by the motion sensor): the hand's turn since the grab instead.
static void hand_turn(uint64_t door, const Pose *p) {
    const uint64_t mat = door + D_KEY_TURN;
    float t[9];
    const bool known = target_of(door, t);
    if (!K.held) {
        K.held = true, K.fit_since = 0;
        memcpy(K.h0, p->q[g_hand], 16);
        rd34(mat, K.m0);
        if (g_log && known) {   // (tests: the hand turn that solves it, about an axis of the player's)
            float f[9], l[9], fx[9], m0t[9], fxt[9], d[9];
            bk_ry(BK_PI, f), bk_rx(mini_on() ? -BK_TILT_DEG * BK_PI / 180 : 0, l), bk_mul(l, f, fx), bk_tr(fx, fxt), bk_tr(K.m0, m0t);
            bk_mul(fx, t, d), bk_mul(d, m0t, d), bk_mul(d, fxt, d);
            const float a = acosf(fminf(1, fmaxf(-1, 0.5f * (d[0] + d[4] + d[8] - 1)))), ax[3] = {d[7] - d[5], d[2] - d[6], d[3] - d[1]};
            const float n = fmaxf(1e-6f, sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]));
            LOG("[bosskey] grab (door type %d): to solve, turn the hand rrot=%.3f,%.3f,%.3f,%.0f\n", door_type(door), (double)(ax[0] / n), (double)(ax[1] / n), (double)(ax[2] / n), (double)(a * 180 / BK_PI));
        } else if (g_log) LOG("[bosskey] grab (door type %d), the fit not known\n", door_type(door));
    }
    float m[9];
    bk_key_rot(K.m0, K.h0, p->q[g_hand], K.yaw, mini_on() ? BK_TILT_DEG * BK_PI / 180 : 0, m);
    K.err = 10, K.fits = false;
    if (known) {
        K.err = bk_angle(m, t);
        K.fits = K.err <= BK_TOL_DEG * BK_PI / 180;
        const float w = bk_pull(K.err);
        if (w > 0) bk_toward(m, t, w, m);
    }
    wr34(mat, m);
}
// the fit: what the game's own check does on success (the angles the key settles to)
static void set_fit(uint64_t door, const float tg[9]) {
    wr34(door + D_KEY_TURN, tg);
    memcpy((void *)(uintptr_t)(door + D_SNAP), (const void *)(uintptr_t)(SNAP_TABLE + 6u * (unsigned)door_type(door)), 6);
}

static void correct_key_hook(Cpu *c) {
    const uint64_t door = c->x[0];
    if (!gp(door)) { dispatch_lookup(CORRECT_KEY)(c); return; }
    const uint64_t now = renderer_present_count();
    Pose p;
    const bool have = pose_read(&p);
    if (door != K.door || !K.seen || now > K.seen + 10) {   // the puzzle begins
        K.door = door, K.held = false, K.err = 10, K.fits = false, K.fit_since = 0, K.pulse_at = 0, atomic_store(&K.swallow, false);
        K.yaw = have ? bk_yaw_of(p.hq) : 0;
        LOG("[bosskey] f%llu the lock of door type %d: the key hand is the %s one, small copy %s\n", (unsigned long long)now, door_type(door), g_hand ? "right" : "left", mini_on() ? "on" : "off");
    }
    K.seen = now;
    uint8_t *sub = (uint8_t *)(uintptr_t)(door + D_SUB);
    const int before = *sub;
    dispatch_lookup(CORRECT_KEY)(c);
    float tg[9];
    if (*sub == 1 && have && p.valid[g_hand]) hand_turn(door, &p);
    else K.held = false;
    if (*sub == 1) *(uint8_t *)(uintptr_t)(door + D_GLOW) = K.fits;
    if (before == 1 && *sub == 0 && K.fits && target_of(door, tg)) set_fit(door, tg), *sub = 2, buzz(0.8f, 150);   // (let go within the wider fit)
    if (*sub == 1 && K.fits) {
        if (!K.fit_since) K.fit_since = now_s(), buzz(0.25f, 30);
        else if (now_s() - K.fit_since >= BK_DWELL_S && target_of(door, tg)) {
            set_fit(door, tg);
            atomic_store(&K.swallow, true);
            *sub = 2, K.held = false, K.fit_since = 0;
            buzz(0.8f, 150);
            LOG("[bosskey] f%llu the key fits (%.0f degrees off at the snap)\n", (unsigned long long)now, (double)(K.err * 180 / BK_PI));
        }
    } else K.fit_since = 0;
    if (*sub != K.sub) {
        if (g_log) LOG("[bosskey] f%llu state %d -> %d (%.0f degrees off)\n", (unsigned long long)now, K.sub, *sub, (double)(K.err * 180 / BK_PI));
        if (*sub == 2) memset(&K.push, 0, sizeof K.push), memset(&K.toward, 0, sizeof K.toward);
    }
    K.sub = *sub;
    if (*sub == 2 && have && p.valid[g_hand] && !K.pulse_at) {   // the push: forward, or toward the other hand (where the small lock is)
        float fwd[3] = {-sinf(K.yaw), 0, -cosf(K.yaw)};
        bool in = bk_push(&K.push, p.p[g_hand], now_s(), fwd);
        if (p.valid[1 - g_hand]) {
            float d[3], n = 0;
            for (int i = 0; i < 3; i++) d[i] = p.p[1 - g_hand][i] - p.p[g_hand][i], n += d[i] * d[i];
            n = sqrtf(n);
            if (n > 0.08f && mini_on()) { for (int i = 0; i < 3; i++) d[i] /= n; in |= bk_push(&K.toward, p.p[g_hand], now_s(), d); }
        }
        if (in) K.pulse_at = now_s(), buzz(0.5f, 60), LOG("[bosskey] f%llu pushed in\n", (unsigned long long)now);
    }
}

void xr_bosskey_buttons(uint64_t *b) {
    if (atomic_load(&K.swallow)) {   // until A is let go once
        if (*b & PAD_A) *b &= ~PAD_A;
        else atomic_store(&K.swallow, false);
    }
    if (!K.pulse_at) return;
    const double t = now_s() - K.pulse_at;
    if (t < 0.1) *b &= ~PAD_A;                 // (the grab may still hold it: the game needs a fresh press)
    else if (t < 0.3) *b |= PAD_A;
    else K.pulse_at = 0;
}

// (test) LARECOMP_SSHD_KEY_FACE=<degrees>: 700 presents after the world is loaded the first-person view is turned to this heading (at a door)
static uint64_t g_face_first;
static bool g_face_done;
static void face_aid(uint64_t now) {
    const char *e = g_face_done ? NULL : getenv("LARECOMP_SSHD_KEY_FACE");
    extern uint64_t autoload_t0(void);
    if (!e || !autoload_t0()) return;
    if (!g_face_first) g_face_first = now;
    if (now < g_face_first + 700) return;
    extern void xr_fp_test_base(float heading);
    xr_fp_test_base((float)atof(e) * BK_PI / 180);
    g_face_done = true;
    LOG("[bosskey] f%llu test: the view turned to %s degrees\n", (unsigned long long)now, e);
}

// an in-place reboot (seed switch, co-op join, title): the door and everything read from it are gone
RT_ON_RESET(bosskey_reset) {
    memset(&K, 0, sizeof K), K.err = 10;
    memset(g_sh, 0, sizeof g_sh);
    atomic_store(&g_buzz_ms, 0);
    g_face_first = 0, g_face_done = false;
}

static void key_capture(void) {
    struct XrKeyShared *s = &g_sh[0];
    const uint64_t now = renderer_present_count();
    s->frame = 0;
    face_aid(now);
    if (!K.seen || now > K.seen + 3 || K.sub > 2 || !gp(K.door)) return;
    const uint64_t model = *(const uint64_t *)(uintptr_t)(K.door + D_KEY_MODEL);
    if (!gp(model)) return;
    const float *m = (const float *)(uintptr_t)(model + 0x18);
    s->door_yaw = (float)*(const int16_t *)(uintptr_t)(K.door + D_YAW) * BK_PI / 32768.0f;
    const float n[3] = {sinf(s->door_yaw), 0, cosf(s->door_yaw)};
    const float d = *(const float *)(uintptr_t)(K.door + D_PUSH) + (door_type(K.door) == 3 ? 97.0f : -33.0f);
    for (int i = 0; i < 3; i++) s->key[i] = m[i * 4 + 3], s->lock[i] = s->key[i] - n[i] * d;
    s->yaw = K.yaw, s->sub = K.sub, s->frame = now;
}

bool xr_bosskey_mini(XrBossKeyMini *o) {
    const struct XrKeyShared *s = &g_sh[rthr_side()];
    Pose p;
    if (g_on <= 0 || !s->frame || renderer_present_count() > s->frame + 4 || !mini_on() || !pose_read(&p)) return false;
    const float *v = (const float *)(uintptr_t)(MAIN_BASE + 0x5b30e78ull);   // the game's current 3x4 view matrix
    float V[9] = {v[0], v[1], v[2], v[4], v[5], v[6], v[8], v[9], v[10]};
    for (int r = 0; r < 3; r++) {
        o->from[r] = v[r * 4] * s->lock[0] + v[r * 4 + 1] * s->lock[1] + v[r * 4 + 2] * s->lock[2] + v[r * 4 + 3];
        o->key[r] = v[r * 4] * s->key[0] + v[r * 4 + 1] * s->key[1] + v[r * 4 + 2] * s->key[2] + v[r * 4 + 3];
    }
    float H[9], Ht[9], Y[9], T[9], R[9], D[9], F[9], Ft[9];
    bk_qmat(p.hq, H), bk_tr(H, Ht);
    bk_ry(s->yaw, Y), bk_rx(-BK_TILT_DEG * BK_PI / 180, T);
    bk_mul(Ht, Y, R), bk_mul(R, T, R);                    // the small lock's lean, in view space
    bk_ry(s->door_yaw, D), bk_mul(V, D, F), bk_tr(F, Ft);  // the door's frame in view space
    bk_mul(R, Ft, o->rm);
    o->size = g_size;
    const int other = 1 - g_hand;
    float at[3] = {-12, -14, -45};
    if (p.valid[other]) {
        float d[3] = {p.p[other][0] - p.hp[0], p.p[other][1] - p.hp[1], p.p[other][2] - p.hp[2]};
        bk_app(Ht, d, at);
        for (int i = 0; i < 3; i++) at[i] *= 100.0f;
        at[1] += 9.0f;                                    // held above the hand
        at[0] = fminf(fmaxf(at[0], -14), 14), at[1] = fminf(fmaxf(at[1], -20), -8), at[2] = fminf(fmaxf(at[2], -60), -38);
    }
    memcpy(o->to, at, 12);
    // the key hangs at most KEY_OUT units before its lock in the copy (the Ancient Cistern's is 227: it would be in the player's face)
    float v3[3] = {o->key[0] - o->from[0], o->key[1] - o->from[1], o->key[2] - o->from[2]}, far[3];
    const float n = sqrtf(v3[0] * v3[0] + v3[1] * v3[1] + v3[2] * v3[2]);
    bk_app(o->rm, v3, far);
    const float pull = n > KEY_OUT ? KEY_OUT / n - 1 : 0;
    const float out[3] = {0, 0, g_gap * g_size};
    bk_app(R, out, o->gap);
    for (int i = 0; i < 3; i++) o->gap[i] += far[i] * o->size * pull;
    o->log = g_log;
    return true;
}

void xr_bosskey_boot(void) {
    extern bool g_is_skyward_100;
    const char *e = getenv("LARECOMP_SSHD_KEY");
    g_on = !(e && !strcmp(e, "0"));
    if (!g_on || !g_is_skyward_100 || g_hooked) return;
    g_hooked = true;
    g_log = (e = getenv("LARECOMP_SSHD_KEY_LOG")) && atoi(e) != 0;
    g_hand = (e = getenv("LARECOMP_SSHD_KEY_HAND")) && !strcmp(e, "left") ? 0 : 1;
    if ((e = getenv("LARECOMP_SSHD_KEY_MINI"))) g_mini_env = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_KEY_MINI_SCALE"))) g_size = (float)atof(e);
    if ((e = getenv("LARECOMP_SSHD_KEY_MINI_GAP"))) g_gap = (float)atof(e);
    hle_override(CORRECT_KEY, correct_key_hook, "xr_bosskey_correct_key");
    rthr_capture(key_capture);
}
