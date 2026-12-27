// The boss door's key puzzle in VR: the math (pure, no game, no headset; sshd/tests/test_bosskey.c). See sshd/docs/vr-boss-key.md.
// Rotations are row-major 3x3 (a column is the image of an axis); quaternions are x, y, z, w.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>

#define BK_PI 3.14159265358979f
#define BK_TOL_DEG 18.0f    // the key fits within this of the hole (the game's own rule: two axes within 10 degrees each)
#define BK_PULL_DEG 35.0f   // from here on the key is drawn gently toward the right place
#define BK_PULL_MAX 0.5f    // ... by at most this share of the way, at the edge of the fit
#define BK_DWELL_S 0.2f     // held in the fit this long: it snaps in
#define BK_TILT_DEG 30.0f   // the small lock leans back to the eyes by this
#define BK_PUSH_M 0.12f     // the right hand pushed this far ...
#define BK_PUSH_S 0.5f      // ... within this time: in it goes

static inline void bk_mul(const float a[9], const float b[9], float o[9]) {
    float t[9];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) t[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
    memcpy(o, t, sizeof t);
}
static inline void bk_tr(const float a[9], float o[9]) {
    float t[9] = {a[0], a[3], a[6], a[1], a[4], a[7], a[2], a[5], a[8]};
    memcpy(o, t, sizeof t);
}
static inline void bk_app(const float m[9], const float v[3], float o[3]) {
    float t[3];
    for (int r = 0; r < 3; r++) t[r] = m[r * 3] * v[0] + m[r * 3 + 1] * v[1] + m[r * 3 + 2] * v[2];
    memcpy(o, t, sizeof t);
}
static inline void bk_rx(float a, float m[9]) { float s = sinf(a), c = cosf(a); float t[9] = {1, 0, 0, 0, c, -s, 0, s, c}; memcpy(m, t, sizeof t); }
static inline void bk_ry(float a, float m[9]) { float s = sinf(a), c = cosf(a); float t[9] = {c, 0, s, 0, 1, 0, -s, 0, c}; memcpy(m, t, sizeof t); }
static inline void bk_rz(float a, float m[9]) { float s = sinf(a), c = cosf(a); float t[9] = {c, -s, 0, s, c, 0, 0, 0, 1}; memcpy(m, t, sizeof t); }
static inline void bk_qmat(const float q[4], float m[9]) {
    float x = q[0], y = q[1], z = q[2], w = q[3], n = x * x + y * y + z * z + w * w;
    float s = n > 1e-9f ? 2.0f / n : 0.0f;
    float t[9] = {1 - s * (y * y + z * z), s * (x * y - z * w), s * (x * z + y * w),
                  s * (x * y + z * w), 1 - s * (x * x + z * z), s * (y * z - x * w),
                  s * (x * z - y * w), s * (y * z + x * w), 1 - s * (x * x + y * y)};
    memcpy(m, t, sizeof t);
}
static inline float bk_yaw_of(const float q[4]) { return atan2f(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[1] * q[1] + q[0] * q[0])); }

// The key's rotation M for the hand's: h0, h = the key hand's orientation (tracking space) at the grab and now; yaw = where the player looked at the grab;
// tilt = the lock's lean toward the eyes (radians, 0 for the big key alone). The game draws the key as (frame) M (shape), where the frame is the door's turned by
// 180 degrees about y; the hand's turn since the grab, seen by the player, is carried into that frame: M = Y180 T^-1 D T Y180 M0.
static inline void bk_key_rot(const float m0[9], const float h0[4], const float h[4], float yaw, float tilt, float out[9]) {
    float a[9], b[9], at[9], d[9], y[9], yt[9], t[9], tt[9], f[9], fx[9];
    bk_qmat(h0, a), bk_qmat(h, b), bk_tr(a, at), bk_mul(b, at, d);                   // D = H H0^-1 (tracking space)
    bk_ry(yaw, y), bk_tr(y, yt), bk_mul(yt, d, d), bk_mul(d, y, d);                  // ... as the player saw it at the grab
    bk_ry(BK_PI, f), bk_rx(-tilt, t), bk_mul(t, f, fx);                              // key frame -> player frame: T Y180
    bk_tr(fx, tt);
    bk_mul(tt, d, out), bk_mul(out, fx, out), bk_mul(out, m0, out);
}
// The angle (radians) between two rotations
static inline float bk_angle(const float a[9], const float b[9]) {
    float tr = 0;
    for (int i = 0; i < 9; i++) tr += a[i] * b[i];
    float c = 0.5f * (tr - 1.0f);
    return acosf(c > 1 ? 1 : c < -1 ? -1 : c);
}
// The rotation that fits: the game asks column 0 of M S along axis A and column 1 along axis B (S = the key's start turn). false = the tables are not right angles
// of unit length (not read correctly): no help then, the game's own rule alone.
static inline bool bk_target(const float A[3], const float B[3], const float S[9], float out[9]) {
    float na = sqrtf(A[0] * A[0] + A[1] * A[1] + A[2] * A[2]), nb = sqrtf(B[0] * B[0] + B[1] * B[1] + B[2] * B[2]);
    if (!(fabsf(na - 1) < 0.03f && fabsf(nb - 1) < 0.03f)) return false;
    float x[3], y[3], z[3], d = 0;
    for (int i = 0; i < 3; i++) x[i] = A[i] / na, d += x[i] * B[i] / nb;
    if (!(fabsf(d) < 0.12f)) return false;
    float l = 0;
    for (int i = 0; i < 3; i++) y[i] = B[i] / nb - d * x[i], l += y[i] * y[i];
    l = sqrtf(l);
    for (int i = 0; i < 3; i++) y[i] /= l;
    z[0] = x[1] * y[2] - x[2] * y[1], z[1] = x[2] * y[0] - x[0] * y[2], z[2] = x[0] * y[1] - x[1] * y[0];
    float F[9] = {x[0], y[0], z[0], x[1], y[1], z[1], x[2], y[2], z[2]}, St[9];
    bk_tr(S, St), bk_mul(F, St, out);
    return true;
}
// a share w of the way from a to b (w 0..1), along the shortest turn
static inline void bk_toward(const float a[9], const float b[9], float w, float out[9]) {
    float at[9], d[9];
    bk_tr(a, at), bk_mul(b, at, d);                      // b = d a
    float c = 0.5f * (d[0] + d[4] + d[8] - 1.0f), ang = acosf(c > 1 ? 1 : c < -1 ? -1 : c);
    float ax[3] = {d[7] - d[5], d[2] - d[6], d[3] - d[1]}, n = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    if (!(n > 1e-5f)) { memcpy(out, w > 0.5f ? b : a, 36); return; }
    float h = 0.5f * ang * w, s = sinf(h) / n, q[4] = {ax[0] * s, ax[1] * s, ax[2] * s, cosf(h)}, r[9];
    bk_qmat(q, r), bk_mul(r, a, out);
}
// how strongly the key is drawn to the fit when it is err radians off
static inline float bk_pull(float err) {
    float d = err * 180.0f / BK_PI;
    if (d >= BK_PULL_DEG) return 0;
    float t = (BK_PULL_DEG - d) / (BK_PULL_DEG - BK_TOL_DEG);
    if (t > 1) t = 1;
    return BK_PULL_MAX * t * t * (3 - 2 * t);
}

// The push: the key hand's places over the last moments; true when it went BK_PUSH_M along dir (unit) within BK_PUSH_S.
typedef struct { float p[32][3]; double t[32]; int n, at; } BkPush;
static inline bool bk_push(BkPush *s, const float p[3], double now, const float dir[3]) {
    if (s->n && now - s->t[(s->at + 31) % 32] < BK_PUSH_S / 30.0f) return false;
    memcpy(s->p[s->at], p, 12), s->t[s->at] = now, s->at = (s->at + 1) % 32;
    if (s->n < 32) s->n++;
    for (int k = 0; k < s->n; k++) {
        int i = (s->at + 31 - k + 64) % 32;
        if (now - s->t[i] > BK_PUSH_S) break;
        if ((p[0] - s->p[i][0]) * dir[0] + (p[1] - s->p[i][1]) * dir[1] + (p[2] - s->p[i][2]) * dir[2] >= BK_PUSH_M) { s->n = 0; return true; }
    }
    return false;
}

// The small copy: where a thing of the lock's, at view-space place p with rotation-and-size R, goes. rm = the turn (view space), s = the size, from = the hole's
// place, to = the hand's. R' = s rm R; p' = to + s rm (p - from).  m and out are 3x4 rows (view space).
static inline void bk_mini(const float m[12], const float rm[9], float s, const float from[3], const float to[3], float out[12]) {
    float t[12];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) t[r * 4 + c] = s * (rm[r * 3] * m[c] + rm[r * 3 + 1] * m[4 + c] + rm[r * 3 + 2] * m[8 + c]);
    const float d[3] = {m[3] - from[0], m[7] - from[1], m[11] - from[2]};
    for (int r = 0; r < 3; r++) t[r * 4 + 3] = to[r] + s * (rm[r * 3] * d[0] + rm[r * 3 + 1] * d[1] + rm[r * 3 + 2] * d[2]);
    memcpy(out, t, sizeof t);
}
