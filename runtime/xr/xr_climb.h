// Climbing in first person (ladders, vines, a ledge he hangs from): where the eye is, the view's first turn to the wall, and climbing by pulling with
// the hands (xr_firstperson.c, xr_controls.c; sshd/tests/test_xr_climb.c; sshd/docs/first-person.md "Climbing"). Pure decisions.
//
// The eye does not sit in his head (his body is flat against the wall, the head bone in or at it) and does not ride the animation: it is held XR_CLIMB_DIST
// units out from the wall he faces, at his head's height (filtered), following his place smoothly, so that the rungs do not bob the picture.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define XR_CLIMB_DIST 70.0f     // the eye's distance from the wall (game units = cm; vine leaves stand well out from it). LARECOMP_SSHD_FP_CLIMB_DIST
#define XR_CLIMB_DIST_VINES 95.0f   // the leaves stand out from the wall and hide his arms from closer (compared 70, 95, 120 on a Faron vine)
#define XR_CLIMB_WALL 15.0f     // the wall this far ahead of his place until a ray has found it
#define XR_CLIMB_IN_S 0.35f     // the eye moves over from his head (and back) in this time

typedef struct { float w, h, d, eye[3]; bool have; } XrClimb;
typedef bool (*XrClimbLine)(void *ctx, const float a[3], const float b[3], float hit[3]);   // the first wall between a and b

// One present. on: he climbs; lp: his place; yaw: his facing (radians, the wall is that way); head_dy: his head's height over his place now.
// Returns the weight of the climbing eye (0..1, already eased); eye = its place, safe = a point just outside the wall (open air) for the wall check.
static inline float xr_climb_step(XrClimb *c, bool on, const float lp[3], float yaw, float head_dy, float dt, float dist, XrClimbLine line, void *ctx, float eye[3], float safe[3]) {
    if (!(dt > 0.0f)) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    if (!on && c->w <= 0.0f) { c->have = false; return 0.0f; }
    const float f[3] = {sinf(yaw), 0.0f, cosf(yaw)};
    if (head_dy < -60.0f) head_dy = -60.0f;
    if (head_dy > 190.0f) head_dy = 190.0f;
    const bool fresh = !c->have;
    if (fresh) c->h = head_dy, c->d = XR_CLIMB_WALL;
    if (on) {
        c->h += (head_dy - c->h) * (1.0f - expf(-dt / 0.6f));
        static const float K[3] = {0.0f, -45.0f, -90.0f};   // (at a ledge his head is over the wall's top: lower down it is found)
        for (int i = 0; i < 3 && line; i++) {
            const float a[3] = {lp[0] - f[0] * 60.0f, lp[1] + c->h + K[i], lp[2] - f[2] * 60.0f}, b[3] = {a[0] + f[0] * 150.0f, a[1], a[2] + f[2] * 150.0f};
            float hit[3];
            if (!line(ctx, a, b, hit)) continue;
            const float d = (hit[0] - lp[0]) * f[0] + (hit[2] - lp[2]) * f[2];
            c->d += (d - c->d) * (fresh ? 1.0f : 1.0f - expf(-dt / 0.25f));
            break;
        }
    }
    const float t[3] = {lp[0] + f[0] * (c->d - dist), lp[1] + c->h, lp[2] + f[2] * (c->d - dist)};
    float far2 = 0.0f;
    for (int i = 0; i < 3; i++) far2 += (t[i] - c->eye[i]) * (t[i] - c->eye[i]);
    const float k = fresh || far2 > 250.0f * 250.0f ? 1.0f : 1.0f - expf(-dt / 0.14f);
    for (int i = 0; i < 3; i++) c->eye[i] += (t[i] - c->eye[i]) * k;
    c->have = true;
    c->w += (on ? dt : -dt) / XR_CLIMB_IN_S;
    c->w = c->w < 0.0f ? 0.0f : c->w > 1.0f ? 1.0f : c->w;
    for (int i = 0; i < 3; i++) eye[i] = c->eye[i];
    safe[0] = lp[0] + f[0] * (c->d - 4.0f), safe[1] = lp[1] + c->h, safe[2] = lp[2] + f[2] * (c->d - 4.0f);
    return c->w * c->w * (3.0f - 2.0f * c->w);
}

// The view's turn to where he faces, once, at the start of a hold: from `base` towards `want` (radians). At most 150 deg/s, slowing at the end;
// snap = at once (the comfort setting's snap turn). *done when there.
static inline float xr_climb_face(float base, float want, float dt, bool snap, bool *done) {
    const float err = remainderf(want - base, 6.28318531f);
    if (snap || fabsf(err) < 0.02f) { *done = true; return want; }
    float step = err * (1.0f - expf(-dt / 0.18f));
    const float max = 2.618f * dt;
    step = step > max ? max : step < -max ? -max : step;
    *done = false;
    return base + step;
}

// Climbing by hand: a squeezed hand that moves takes him the other way, as if it held a rung. The distance is banked and played out as stick input
// (the game climbs at its own pace); a pushed stick always wins. hand: the grip in tracking space; head_yaw: radians, + = left.
#define XR_PULL_DEAD 0.004f     // a movement per update under this is noise
#define XR_PULL_M_PER_S 0.55f   // the bank runs out at this rate while the stick is held over (about his climbing speed)
#define XR_PULL_MAX 0.6f        // no more than this is remembered (metres): he stops soon after the hands stop
typedef struct { float last[2][3]; bool held[2]; float bank[2]; } XrPull;
static inline void xr_pull_step(XrPull *p, bool on, const bool squeeze[2], float hand[2][3], float head_yaw, float dt, int32_t *lx, int32_t *ly) {
    if (!on) { p->held[0] = p->held[1] = false, p->bank[0] = p->bank[1] = 0.0f; return; }
    const float cs = cosf(head_yaw), sn = sinf(head_yaw);
    for (int h = 0; h < 2; h++) {
        if (squeeze[h] && p->held[h]) {
            const float dx = hand[h][0] - p->last[h][0], dy = hand[h][1] - p->last[h][1], dz = hand[h][2] - p->last[h][2];
            const float right = cs * dx - sn * dz;
            if (fabsf(dy) > XR_PULL_DEAD) p->bank[1] -= dy;
            if (fabsf(right) > XR_PULL_DEAD) p->bank[0] -= right;
        }
        p->held[h] = squeeze[h];
        for (int i = 0; i < 3; i++) p->last[h][i] = hand[h][i];
    }
    for (int i = 0; i < 2; i++) p->bank[i] = p->bank[i] > XR_PULL_MAX ? XR_PULL_MAX : p->bank[i] < -XR_PULL_MAX ? -XR_PULL_MAX : p->bank[i];
    if (*lx || *ly) { p->bank[0] = p->bank[1] = 0.0f; return; }
    const int a = fabsf(p->bank[1]) >= fabsf(p->bank[0]);   // one direction at a time: up / down before sideways
    float *b = &p->bank[a];
    if (fabsf(*b) > 0.03f) {
        *(a ? ly : lx) = *b > 0 ? 32767 : -32767;
        const float used = XR_PULL_M_PER_S * (dt > 0.1f ? 0.1f : dt);
        *b = fabsf(*b) <= used ? 0.0f : *b - copysignf(used, *b);
        p->bank[!a] *= 0.9f;
    }
}

// What his body does, from mActionFlags and the action (xr_firstperson.c): the states in which the stick is the game's own and the arms are his.
enum { XR_BODY_FREE = 0, XR_BODY_ROPE_WALK, XR_BODY_ROPE_HANG, XR_BODY_CLIMB, XR_BODY_LEDGE };
static inline int xr_body_state(uint32_t flags, uint32_t action) {
    if (flags & 0x800000u) return action == 0x81u ? XR_BODY_ROPE_WALK : action >= 0x82u && action <= 0x84u ? XR_BODY_ROPE_HANG : XR_BODY_FREE;
    if (flags & 0x30000u) return XR_BODY_CLIMB;   // ladder, vines
    if (flags & 0x40u) return XR_BODY_LEDGE;
    return XR_BODY_FREE;
}
