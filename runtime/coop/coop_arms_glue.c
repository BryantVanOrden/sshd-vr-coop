// "My real arms": what the sender's own first-person view does with its hands, handed to the solve (coop_arms.c), which changes the captured pose before it is sent.
//
// The rule (when the partner sees the controllers instead of the game's animation) is the sender's view itself: first person blended in, the hands following the
// controllers (xr_fp_hide_arms && xr_fp_hands_follow) and a tracked controller (xr_fp_hand_world). Climbing, swimming, riding, the game's item camera, cutscenes
// and a flat player switch that off, and the arms blend back to the game's animation in COOP_ARMS_BLEND_MS.
//
//   settings "vr_coop_arms" (VR menu "Show my real arms to my partner", on) / LARECOMP_COOP_REAL_ARMS=0|1
//   LARECOMP_COOP_ARMS_LOG=1        a line a second: what follows what
//   LARECOMP_COOP_ARMS_FAKE=<spec>  TEST: scripted hands instead of controllers. <spec>: a pose name, "cycle:<first present frame>:<frames each>", "clock:<seconds each>", or
//                                   "<frame>:<name>,<frame>:<name>,...". Names: see FAKE below. The gates above are not asked (a flat PC instance can send them).
//   LARECOMP_COOP_ARMS_FAKE_XR=1    ... and they go in as controller poses (xr_fp_hands_pose), so that the real path and its gates are used (needs first person)
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../platform.h"
#include "../hle.h"
#include "../rt.h"
#include "../settings.h"
#include "../xr/xr_firstperson.h"
#include "../xr/xr_view.h"
#include "coop_arms.h"
#include "coop_arms_glue.h"
#include "coop_pose.h"

extern uint64_t renderer_present_count(void);

static _Atomic float g_hq[4];
static _Atomic uint64_t g_hq_ns;
static const float *g_moved;
static float g_head_rel[3];
static bool g_head_have;
static float g_shift[3];   // what the hands were moved by, from the sender's eyes to the model's: things the view placed go the same way

void coop_arms_note_head(const float q[4]) {
    for (int i = 0; i < 4; i++) atomic_store(&g_hq[i], q[i]);
    atomic_store(&g_hq_ns, plat_now_ns());
}
void coop_arms_note_moved(const float *m) { g_moved = m; }

void coop_arms_note_mesh(const uint8_t *ids, uint32_t id_stride, const uint8_t *pos, uint32_t pos_stride, uint32_t count) {
    static struct { const uint8_t *ids, *pos; uint32_t count; } seen[64];
    static int next;
    if (!id_stride || !pos_stride || count < 3 || count > 40000) return;
    for (int i = 0; i < 64; i++)
        if (seen[i].ids == ids && seen[i].pos == pos && seen[i].count == count) return;
    seen[next].ids = ids, seen[next].pos = pos, seen[next].count = count, next = (next + 1) % 64;
    static float sum[COOP_ARMS_MAX_IDS][2];
    static uint32_t num[COOP_ARMS_MAX_IDS];
    memset(sum, 0, sizeof sum), memset(num, 0, sizeof num);
    for (uint32_t v = 0; v < count; v++) {
        uint32_t id;
        float p[3];
        memcpy(&id, ids + (size_t)v * id_stride, 4);
        memcpy(p, pos + (size_t)v * pos_stride, 12);
        if (id >= COOP_ARMS_MAX_IDS) return;   // (not matrix ids after all)
        if (!(fabsf(p[0]) < 1000 && fabsf(p[1]) < 1000)) return;
        sum[id][0] += p[0], sum[id][1] += p[1], num[id]++;
    }
    for (uint32_t id = 0; id < COOP_ARMS_MAX_IDS; id++)
        if (num[id]) coop_arms_weights_set(id, coop_arms_weight_of(id, sum[id][0] / (float)num[id], sum[id][1] / (float)num[id]));
}

static bool wanted(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_COOP_REAL_ARMS"); env = e && *e ? atoi(e) != 0 : -1; }
    static int live = -1, n;   // (the test aid "file": a file arms_off in the data folder switches the real arms off while it is there)
    static bool off;
    if (live < 0) { const char *e = getenv("LARECOMP_COOP_ARMS_FAKE"); live = e && !strcmp(e, "file"); }
    if (live && n++ % 30 == 0) { FILE *f = fopen("arms_off", "r"); off = f != NULL; if (f) fclose(f); }
    if (off) return false;
    return env >= 0 ? env : g_settings.vr_coop_arms;
}

// ---------------------------------------------------------------------------------------------------------------- the test aid
// x, y, z: from the eye in metres (x right, y up, z back); yaw / pitch / roll of the controller in degrees (0: fingers forward, thumb up; yaw + left, pitch + up,
// roll + takes the thumb to the left). L first, then R. head: pitch (+ up), roll (+ right), yaw (+ left).
typedef struct { const char *name; float l[6], r[6], head[3]; bool wave, off; } Fake;
#define L_SIDE {-0.24f, -0.62f, -0.05f, 0, -80, 0}
#define R_SIDE {0.24f, -0.62f, -0.05f, 0, -80, 0}
static const Fake FAKE[] = {
    {"idle", L_SIDE, R_SIDE, {0, 0, 0}, false, false},
    {"wave", L_SIDE, {0.36f, 0.02f, -0.22f, 0, 85, 90}, {0, 0, 0}, true, false},
    {"out", {-0.72f, -0.18f, -0.02f, 90, 0, -90}, {0.72f, -0.18f, -0.02f, -90, 0, 90}, {0, 0, 0}, false, false},
    {"hips", {-0.2f, -0.5f, -0.02f, -50, -55, -90}, {0.2f, -0.5f, -0.02f, 50, -55, 90}, {0, 0, 0}, false, false},
    {"thumbs", L_SIDE, {0.16f, -0.24f, -0.38f, 0, 0, 0}, {0, 0, 0}, false, false},
    {"point", L_SIDE, {0.16f, -0.16f, -0.55f, 0, 5, 90}, {0, 0, 0}, false, false},
    {"lookup", L_SIDE, R_SIDE, {40, 0, 0}, false, false},
    {"lookdown", L_SIDE, R_SIDE, {-40, 0, 0}, false, false},
    {"tilt", L_SIDE, R_SIDE, {0, 28, 35}, false, false},
    {"sword", L_SIDE, {0.26f, 0.08f, -0.3f, 0, 70, 0}, {0, 0, 0}, false, false},
    {"shield", {-0.1f, -0.28f, -0.34f, -60, 20, -90}, R_SIDE, {0, 0, 0}, false, false},
    {"forward", {-0.18f, -0.22f, -0.5f, 0, 0, -90}, {0.18f, -0.22f, -0.5f, 0, 0, 90}, {0, 0, 0}, false, false},
    {"off", L_SIDE, R_SIDE, {0, 0, 0}, false, true},
    {"up", {-0.26f, 0.34f, -0.12f, 0, 85, -90}, {0.26f, 0.34f, -0.12f, 0, 85, 90}, {0, 0, 0}, false, false},
    {"swing", L_SIDE, {0.26f, -0.1f, -0.4f, 0, 30, 0}, {0, 0, 0}, true, false},   // (the right hand chops up and down: the game draws the sword)
    {"left", L_SIDE, R_SIDE, {0, 0, 50}, false, false},
    // shield and sword held up in front at three turns (to compare the turn drawn on both screens)
    {"turn0", {-0.1f, -0.28f, -0.34f, -60, 20, -90}, {0.26f, 0.0f, -0.32f, 0, 70, 0}, {0, 0, 0}, false, false},
    {"turn45", {-0.1f, -0.28f, -0.34f, -60, 20, -45}, {0.26f, 0.0f, -0.32f, 0, 45, 0}, {0, 0, 0}, false, false},
    {"turnflat", {-0.1f, -0.28f, -0.34f, -60, 20, 0}, {0.26f, 0.0f, -0.32f, 0, 0, 0}, {0, 0, 0}, false, false},
};
#define NFAKE (int)(sizeof FAKE / sizeof *FAKE)
static const char *fake_spec(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) { e = getenv("LARECOMP_COOP_ARMS_FAKE"); if (e && !*e) e = NULL; }
    return e;
}
static const Fake *fake_named(const char *n, size_t len) {
    for (int i = 0; i < NFAKE; i++) if (strlen(FAKE[i].name) == len && !strncmp(FAKE[i].name, n, len)) return &FAKE[i];
    return NULL;
}
// this frame's scripted pose (a copy: the wave moves), false: none
static bool fake_now(Fake *out) {
    const char *e = fake_spec();
    if (!e) return false;
    const uint64_t now = renderer_present_count();
    const Fake *f = NULL;
    long first, each;
    if (!strcmp(e, "file")) {   // live: the pose named in the file arms_pose in the data folder (none, or an unknown name: no scripted pose)
        static char name[32];
        static unsigned n;
        if (n++ % 15 == 0) {
            FILE *fp = fopen("arms_pose", "r");
            name[0] = 0;
            if (fp) { if (fscanf(fp, "%31s", name) != 1) name[0] = 0; fclose(fp); }
        }
        for (int i = 0; i < NFAKE; i++) if (!strcmp(name, FAKE[i].name)) f = &FAKE[i];
    } else if (sscanf(e, "clock:%ld", &each) == 1) {   // by the wall clock: two instances on one PC do the same pose at the same time
        if (each <= 0) return false;
        f = &FAKE[((long)time(NULL) / each) % NFAKE];
    } else if (sscanf(e, "cycle:%ld:%ld", &first, &each) == 2) {
        if ((long)now < first || each <= 0) return false;
        f = &FAKE[(((long)now - first) / each) % NFAKE];
    } else if (strchr(e, ':')) {
        for (const char *q = e; q && *q;) {
            char *end;
            const long at = strtol(q, &end, 10);
            if (*end != ':') break;
            const char *n = end + 1, *c = strchr(n, ',');
            if ((long)now >= at) f = fake_named(n, c ? (size_t)(c - n) : strlen(n));
            q = c ? c + 1 : NULL;
        }
    } else
        f = fake_named(e, strlen(e));
    if (!f) return false;
    *out = *f;
    if (out->wave && !strcmp(out->name, "swing")) out->r[1] += 0.45f * sinf((float)(plat_now_ns() % 500000000ull) * 12.5664e-9f);
    else if (out->wave) out->r[0] += 0.13f * sinf((float)(plat_now_ns() % 1000000000ull) * 6.2832e-9f);
    static const Fake *said;
    if (said != f) said = f, LOG("[arms] f%llu scripted pose %s\n", (unsigned long long)now, f->name);
    return true;
}
static void quat_ypr(float q[4], float yaw, float pitch, float roll) {   // degrees; Ry * Rx * Rz
    const float d = 0.00872664626f;
    const float a[4] = {0, sinf(yaw * d), 0, cosf(yaw * d)}, b[4] = {sinf(pitch * d), 0, 0, cosf(pitch * d)}, c[4] = {0, 0, sinf(roll * d), cosf(roll * d)};
    float ab[4];
#define QM(o, p, r) (o[0] = p[3] * r[0] + p[0] * r[3] + p[1] * r[2] - p[2] * r[1], o[1] = p[3] * r[1] - p[0] * r[2] + p[1] * r[3] + p[2] * r[0], \
                     o[2] = p[3] * r[2] + p[0] * r[1] - p[1] * r[0] + p[2] * r[3], o[3] = p[3] * r[3] - p[0] * r[0] - p[1] * r[1] - p[2] * r[2])
    QM(ab, a, b);
    QM(q, ab, c);
}
static void quat_vec(const float q[4], float x, float y, float z, float o[3]) {
    const float tx = 2 * (q[1] * z - q[2] * y), ty = 2 * (q[2] * x - q[0] * z), tz = 2 * (q[0] * y - q[1] * x);
    o[0] = x + q[3] * tx + (q[1] * tz - q[2] * ty), o[1] = y + q[3] * ty + (q[2] * tx - q[0] * tz), o[2] = z + q[3] * tz + (q[0] * ty - q[1] * tx);
}
static bool fake_xr(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_COOP_ARMS_FAKE_XR"); on = e && atoi(e); }
    return on;
}
#include "stream_proto.h"
static void fake_feed_xr(const Fake *f) {
    StreamPoseMsg m;
    float ref[4] = {0, 0, 0, 1};
    memset(&m, 0, sizeof m);
    m.flags = STREAM_POSE_HEAD_VALID | (f->off ? 0 : STREAM_POSE_L_VALID | STREAM_POSE_R_VALID);
    m.head.p[1] = 1.6f;
    quat_ypr(m.head.q, f->head[2], f->head[0], -f->head[1]);
    for (int h = 0; h < 2; h++) {
        const float *v = h ? f->r : f->l;
        for (int i = 0; i < 3; i++) m.ctl[h].grip.p[i] = m.head.p[i] + v[i];
        quat_ypr(m.ctl[h].grip.q, v[3], v[4], v[5]);
        memcpy(m.ctl[h].aim.q, m.ctl[h].grip.q, 16);
        xr_fp_hand_tracked(h, !f->off);
    }
    xr_fp_hands_pose(&m, ref);
}

// The headset build: the scripted pose goes into the controllers' message where they are read (xr_quest_input.c), so that the whole real path runs. Placed from the
// real head's position and yaw. false: no scripted pose now.
bool coop_arms_fake_quest(StreamPoseMsg *m) {
    Fake f;
    if (!fake_xr() || !fake_now(&f) || f.off) return false;
    const float *h = m->head.q;
    const float yaw = atan2f(2.0f * (h[3] * h[1] + h[0] * h[2]), 1.0f - 2.0f * (h[1] * h[1] + h[0] * h[0])), cy = cosf(yaw), sy = sinf(yaw);
    const float qy[4] = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)};
    for (int s = 0; s < 2; s++) {
        const float *v = s ? f.r : f.l;
        float q[4];
        quat_ypr(q, v[3], v[4], v[5]);
        QM(m->ctl[s].grip.q, qy, q);
        m->ctl[s].grip.p[0] = m->head.p[0] + cy * v[0] + sy * v[2], m->ctl[s].grip.p[1] = m->head.p[1] + v[1], m->ctl[s].grip.p[2] = m->head.p[2] - sy * v[0] + cy * v[2];
        m->ctl[s].aim = m->ctl[s].grip;
    }
    if (f.head[0] != 0 || f.head[1] != 0 || f.head[2] != 0) {
        float q[4], o[4];
        quat_ypr(q, f.head[2], f.head[0], -f.head[1]);
        QM(o, qy, q);
        memcpy(m->head.q, o, sizeof o);
    }
    m->flags |= STREAM_POSE_L_VALID | STREAM_POSE_R_VALID;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- per frame
static void to_rel(float m[12], const float feet[3], float yaw) {   // a world 3x4 into the pose's space
    const float c = cosf(yaw), s = sinf(yaw);
    for (int i = 0; i < 3; i++) m[i * 4 + 3] -= feet[i];
    for (int k = 0; k < 4; k++) {
        const float a = m[k], b = m[8 + k];
        m[k] = c * a - s * b, m[8 + k] = s * a + c * b;
    }
}
static float wrapf(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }

static void frame_inputs(const float feet[3], float yaw) {
    CoopArmsIn in;
    memset(&in, 0, sizeof in);
    in.now_ms = (uint32_t)coop_pose_now_ms();
    Fake fk;
    memset(g_shift, 0, sizeof g_shift);
    const bool fake = fake_now(&fk);
    // the sender's eyes on the model: his head bone, a little up and forward
    const float anchor[3] = {g_head_have ? g_head_rel[0] : 0, g_head_have ? g_head_rel[1] + 3.0f : 152.0f, g_head_have ? g_head_rel[2] : 0};
#ifndef __ANDROID__   // (the headset feeds them where the controllers are read, coop_arms_fake_quest)
    if (fake && fake_xr()) fake_feed_xr(&fk);
#endif
    if (fake && !fake_xr()) {
        for (int s = 0; s < 2 && !fk.off && wanted(); s++) {
            const float *v = s ? fk.r : fk.l;
            float q[4], x[3], y[3];
            quat_ypr(q, v[3], v[4], v[5]);
            quat_vec(q, 0, 0, -1, x), quat_vec(q, 0, 1, 0, y);
            const float X[3] = {-x[0], x[1], -x[2]}, Y[3] = {-y[0], y[1], -y[2]}, P[3] = {anchor[0] - v[0] * 100, anchor[1] + v[1] * 100, anchor[2] + 8 - v[2] * 100};
            float *m = in.hand[s];
            for (int i = 0; i < 3; i++) m[i * 4] = X[i], m[i * 4 + 1] = Y[i], m[i * 4 + 3] = P[i];
            m[2] = X[1] * Y[2] - X[2] * Y[1], m[6] = X[2] * Y[0] - X[0] * Y[2], m[10] = X[0] * Y[1] - X[1] * Y[0];
            in.on[s] = true;
        }
        in.head_on = !fk.off && wanted();
        in.head_pitch = fk.head[0] * 0.0174533f, in.head_roll = fk.head[1] * 0.0174533f, in.head_yaw = fk.head[2] * 0.0174533f;
    } else if (wanted() && xr_view_first_person()) {
        float heading = 0, eye[3];
        const bool have_heading = xr_fp_view_heading(&heading);
        const float dyaw = have_heading ? wrapf(heading - yaw) : 0;
        if (xr_fp_hide_arms() && xr_fp_hands_follow() && have_heading) {
            for (int s = 0; s < 2; s++) {
                float W[12];
                if (!xr_fp_hand_world(s, W) || !xr_fp_eye_world(eye)) continue;
                // from the sender's eyes (wherever a step in the room or a wall pushed them) to the model's
                float E[12] = {1, 0, 0, eye[0], 0, 1, 0, eye[1], 0, 0, 1, eye[2]};
                to_rel(E, feet, yaw), to_rel(W, feet, yaw);
                g_shift[0] = anchor[0] + sinf(dyaw) * 8.0f - E[3], g_shift[1] = anchor[1] - E[7], g_shift[2] = anchor[2] + cosf(dyaw) * 8.0f - E[11];
                for (int i = 0; i < 3; i++) W[i * 4 + 3] += g_shift[i];
                memcpy(in.hand[s], W, 48);
                in.on[s] = true;
            }
        }
        if (xr_fp_hide_head() && have_heading && plat_now_ns() - atomic_load(&g_hq_ns) < 500000000ull) {
            float q[4], f[3], u[3];
            for (int i = 0; i < 4; i++) q[i] = atomic_load(&g_hq[i]);
            quat_vec(q, 0, 0, -1, f), quat_vec(q, 0, 1, 0, u);
            in.head_on = true, in.head_yaw = dyaw;
            coop_arms_head_angles(f, u, &in.head_pitch, &in.head_roll);
        }
    }
    coop_arms_begin_frame(&in);
    static int log_on = -1;
    static uint32_t next_log;
    if (log_on < 0) log_on = getenv("LARECOMP_COOP_ARMS_LOG") != NULL;
    if (log_on && in.now_ms >= next_log) {
        next_log = in.now_ms + 1000;
        LOG("[arms] f%llu follow L %d R %d head %d (yaw %.0f pitch %.0f roll %.0f) | hands from his feet L %.0f %.0f %.0f R %.0f %.0f %.0f | head bone %.0f %.0f %.0f\n",
            (unsigned long long)renderer_present_count(), in.on[0], in.on[1], in.head_on, (double)(in.head_yaw * 57.3f), (double)(in.head_pitch * 57.3f), (double)(in.head_roll * 57.3f),
            (double)in.hand[0][3], (double)in.hand[0][7], (double)in.hand[0][11], (double)in.hand[1][3], (double)in.hand[1][7], (double)in.hand[1][11],
            (double)g_head_rel[0], (double)g_head_rel[1], (double)g_head_rel[2]);
    }
}

static void seen(uint64_t frame, uint32_t v, const float *m) {   // (LARECOMP_COOP_NORMAL_LOG: the partner's shield and sword as drawn here)
    static int say = -1;
    if (say < 0) say = getenv("LARECOMP_COOP_NORMAL_LOG") != NULL;
    if (say && frame % 60 == 0 && (v == 2550 || v == 408 || v == 2352 || v == 1056))
        LOG("[turn] f%llu drawn v%u %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", (unsigned long long)frame, v, m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]);
}

// LARECOMP_COOP_ARMS_LOG: what the edit costs the sender, the time in edit() per presented frame, a line every 600 frames (with the real arms switched off too)
static void edit_body_of(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, float (*bones)[12], uint32_t count, const float view[12], const float feet[3], float yaw);
static void edit(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, float (*bones)[12], uint32_t count, const float view[12], const float feet[3], float yaw) {
    static int say = -1;
    static uint64_t ns, last, from, frames, pieces;
    if (say < 0) say = getenv("LARECOMP_COOP_ARMS_LOG") != NULL;
    const uint64_t t0 = say ? plat_now_ns() : 0;
    edit_body_of(frame, vertices, tag, rigid, bones, count, view, feet, yaw);
    if (!say) return;
    ns += plat_now_ns() - t0, pieces++;
    if (frame != last) last = frame, frames++;
    if (frame >= from + 600) {
        if (from) LOG("[arms] f%llu cost %.3f ms a frame (%llu pieces a frame, real arms %s)\n", (unsigned long long)frame, (double)ns / 1e6 / (double)frames, (unsigned long long)(pieces / frames), wanted() ? "on" : "off");
        from = frame, ns = frames = pieces = 0;
    }
}

static void edit_body_of(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, float (*bones)[12], uint32_t count, const float view[12], const float feet[3], float yaw) {
    static uint64_t last = ~0ull;
    if (frame != last) last = frame, frame_inputs(feet, yaw);
    if (!rigid && count >= COOP_ARMS_BODY_NBONES) g_head_rel[0] = bones[1][3], g_head_rel[1] = bones[1][7], g_head_rel[2] = bones[1][11], g_head_have = true;
    const float *moved = g_moved;
    g_moved = NULL;
    float mv[12];
    if (moved) {
        coop_pose_to_relative(mv, moved, view, feet, yaw);
        for (int i = 0; i < 3; i++) mv[i * 4 + 3] += g_shift[i];
    }
    const CoopArmsDraw d = {vertices, tag, rigid, coop_pose_piece_kind(vertices, rigid, tag), moved ? mv : NULL};
    coop_arms_edit(&d, bones, count);
    // LARECOMP_COOP_NORMAL_LOG=1: how a thing in his hand is turned, in his own body's frame: where his first-person view draws it, and what is sent. The other end
    // logs what it draws (coop_pose.c). One line a second for each piece.
    static int say = -1;
    if (say < 0) say = getenv("LARECOMP_COOP_NORMAL_LOG") != NULL;
    if (say && moved && rigid && frame % 60 == 0)
        LOG("[turn] f%llu own v%u %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f sent %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", (unsigned long long)frame, vertices,
            mv[0], mv[1], mv[2], mv[4], mv[5], mv[6], mv[8], mv[9], mv[10], bones[0][0], bones[0][1], bones[0][2], bones[0][4], bones[0][5], bones[0][6], bones[0][8], bones[0][9], bones[0][10]);
}

void coop_arms_glue_init(void) { coop_pose_set_edit_hook(edit), coop_pose_set_seen_hook(seen); }
__attribute__((constructor)) static void coop_arms_register(void) { coop_arms_glue_init(); }

// A reboot in this process: the meshes whose arm weights were remembered by buffer are loaded again, and a buffer of that name may now be another mesh.
RT_ON_RESET(coop_arms_glue_reset) { coop_arms_reset(); }
