// sshd-quest: the turn that puts a held item's own axis (nozzle, barrel) on the hand's aim line. Pure: sshd/tests/test_item_axis.c.
// Why: a held item is drawn at the game's own offset from Link's game hand (xr_body.c held_any), and the game holds several items at another angle than the controller points:
// the Gust Bellows' nozzle 57 degrees off the ray, mostly upward (measured from its vertices in the hand's frame, sshd/tools/item_axis.py).
#pragma once
#include <math.h>
#include <stdbool.h>

// n = the item's axis and m = its mouth (the front end), in the hand's frame (the game hand's block; game units = cm). Measured per model and hand.
typedef struct { unsigned count; int side; float n[3], m[3]; const char *name; } XrItemAxis;

static inline void xr_ia_norm(float v[3]) { float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 1e-6f) v[0] /= l, v[1] /= l, v[2] /= l; }
// the least rotation that takes unit a to unit b (row major); opposite directions: left as it is
static inline void xr_ia_between(const float a[3], const float b[3], float R[9]) {
    float v[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}, c = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    static const float I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    if (c < -0.99f) { for (int i = 0; i < 9; i++) R[i] = I[i]; return; }
    const float K[9] = {0, -v[2], v[1], v[2], 0, -v[0], -v[1], v[0], 0};
    for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) {
        float kk = K[r * 3] * K[k] + K[r * 3 + 1] * K[3 + k] + K[r * 3 + 2] * K[6 + k];
        R[r * 3 + k] = I[r * 3 + k] + K[r * 3 + k] + kk / (1.0f + c);
    }
}
// MV = the drawn hand (hand frame -> view, row-major 3x4). ray = the hand's aim direction in view space; point = the aim point in view space or NULL (then along ray).
// C (3x4, view -> view) turns about the hand's origin (the grip stays in the fist) so that the line from the turned mouth to the point runs along the turned axis.
static inline void xr_item_turn(const float MV[12], const float n[3], const float m[3], const float ray[3], const float *point, float C[12]) {
    float p[3] = {MV[3], MV[7], MV[11]}, nv[3], mv[3], R[9];
    for (int r = 0; r < 3; r++) nv[r] = MV[r * 4] * n[0] + MV[r * 4 + 1] * n[1] + MV[r * 4 + 2] * n[2], mv[r] = MV[r * 4] * m[0] + MV[r * 4 + 1] * m[1] + MV[r * 4 + 2] * m[2];
    xr_ia_norm(nv);
    float t[3] = {ray[0], ray[1], ray[2]};
    xr_ia_norm(t);
    xr_ia_between(nv, t, R);
    for (int it = 0; point && it < 3; it++) {   // (the mouth moves with the turn: aim again from where it is now)
        float u[3];
        for (int r = 0; r < 3; r++) u[r] = point[r] - (p[r] + R[r * 3] * mv[0] + R[r * 3 + 1] * mv[1] + R[r * 3 + 2] * mv[2]);
        if (u[0] * u[0] + u[1] * u[1] + u[2] * u[2] < 100.0f * 100.0f || u[0] * t[0] + u[1] * t[1] + u[2] * t[2] < 0) break;   // (a point right at the mouth or behind it: along the ray)
        xr_ia_norm(u);
        xr_ia_between(nv, u, R);
    }
    for (int r = 0; r < 3; r++) {
        C[r * 4] = R[r * 3], C[r * 4 + 1] = R[r * 3 + 1], C[r * 4 + 2] = R[r * 3 + 2];
        C[r * 4 + 3] = p[r] - (R[r * 3] * p[0] + R[r * 3 + 1] * p[1] + R[r * 3 + 2] * p[2]);
    }
}
