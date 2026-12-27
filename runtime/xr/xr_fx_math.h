// The arithmetic of xr_fx.c (no game, no GPU: sshd/tests/test_xr_fx.c). Matrices are 3x4 row-major, rigid where said.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>

static inline void xfx_point(const float m[12], const float p[3], float o[3]) {
    for (int i = 0; i < 3; i++) o[i] = m[i * 4] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3];
}
static inline float xfx_seg_dist(const float p[3], const float a[3], const float b[3]) {
    float u[3], w[3], uu = 0, t = 0, s = 0;
    for (int i = 0; i < 3; i++) u[i] = b[i] - a[i], w[i] = p[i] - a[i], uu += u[i] * u[i], t += u[i] * w[i];
    t = uu > 0 ? t / uu : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    for (int i = 0; i < 3; i++) s += (w[i] - t * u[i]) * (w[i] - t * u[i]);
    return sqrtf(s);
}
// One particle: m = its model -> view rows as the game made them, D = the sword's "game -> drawn" transform in view space (rigid). Its place goes through D. Its orientation: a sprite that faces
// the camera (its normal, column 2, along the view's z) stays facing it and takes only D's turn about that axis; any other (a plane set in the world, along the blade) takes D's whole turn.
static inline void xfx_move(const float D[12], float m[12]) {
    float p[3] = {m[3], m[7], m[11]}, q[3], r[12];
    xfx_point(D, p, q);
    const float nx = m[2], ny = m[6], nz = m[10], nl = sqrtf(nx * nx + ny * ny + nz * nz);
    float T[9] = {D[0], D[1], D[2], D[4], D[5], D[6], D[8], D[9], D[10]};
    if (nl > 0 && fabsf(nz) > 0.999f * nl) {
        const float c = D[0] + D[5], s = D[4] - D[1], l = sqrtf(c * c + s * s);   // the nearest turn about z
        const float cs = l > 1e-6f ? c / l : 1.0f, sn = l > 1e-6f ? s / l : 0.0f;
        const float Z[9] = {cs, -sn, 0, sn, cs, 0, 0, 0, 1};
        memcpy(T, Z, sizeof T);
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) r[i * 4 + j] = T[i * 3] * m[j] + T[i * 3 + 1] * m[4 + j] + T[i * 3 + 2] * m[8 + j];
        r[i * 4 + 3] = q[i];
    }
    memcpy(m, r, sizeof r);
}
// The screen matrix some particles carry beside their rows (distortion: exec.c mv_ptex): bias x P x model-view, rows 5..7. P = the camera's 4x4.
static inline void xfx_screen(const float P[16], const float m[12], float o[12]) {
    float c[4][4];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) c[r][j] = P[r * 4] * m[j] + P[r * 4 + 1] * m[4 + j] + P[r * 4 + 2] * m[8 + j] + (j == 3 ? P[r * 4 + 3] : 0);
    for (int j = 0; j < 4; j++) o[j] = 0.5f * (c[0][j] + c[3][j]), o[4 + j] = 0.5f * (c[3][j] - c[1][j]), o[8 + j] = c[3][j];
}
static inline bool xfx_is_screen(const float P[16], const float m[12], const float s[12]) {
    float o[12], err = 0, size = 0;
    xfx_screen(P, m, o);
    for (int k = 0; k < 12; k++) err = fmaxf(err, fabsf(o[k] - s[k]));
    for (int j = 0; j < 4; j++) size = fmaxf(size, fabsf(o[8 + j]));
    return err < 2e-3f * (1.0f + size);
}
