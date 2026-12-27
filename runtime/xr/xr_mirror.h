// The mirror floor's picture for the eyes (the Demise arena, B400). The game draws it with its OWN camera (before first person and the head
// turned it), mirrored at the floor and flipped upright: V_m = F V_game R (F = view y flip, R = the floor's reflection), and samples it at the
// screen position, upside down. Per eye the same draws need S P' V_out R (S = clip y flip, P' = the eye's projection with its E, V_out = the
// camera really shown), which is S P' (V_out V_game^-1) F times what the game's view gives. Pure (unit test: sshd/tests/test_xr_mirror.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>
// world -> view rows of a camera looking from pos to at, no roll: B (right, up, back)
static inline bool xr_mirror_basis(const float pos[3], const float at[3], float B[9]) {
    float f[3] = {at[0] - pos[0], at[1] - pos[1], at[2] - pos[2]};
    float l = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]), h = sqrtf(f[0] * f[0] + f[2] * f[2]);
    if (!(l > 1e-3f) || !(h > 1e-3f)) return false;
    float r[3] = {-f[2] / h, 0.0f, f[0] / h};
    for (int i = 0; i < 3; i++) f[i] /= l;
    B[0] = r[0], B[1] = r[1], B[2] = r[2];
    B[3] = r[1] * f[2] - r[2] * f[1], B[4] = r[2] * f[0] - r[0] * f[2], B[5] = r[0] * f[1] - r[1] * f[0];
    B[6] = -f[0], B[7] = -f[1], B[8] = -f[2];
    return true;
}
// C = V_out V_game^-1 (3x4); identity when either camera is unusable
static inline void xr_mirror_camera(const float gpos[3], const float gat[3], const float pos[3], const float at[3], float C[12]) {
    static const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    float G[9], O[9];
    memcpy(C, I, 48);
    if (!xr_mirror_basis(gpos, gat, G) || !xr_mirror_basis(pos, at, O)) return;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) C[r * 4 + c] = O[r * 3] * G[c * 3] + O[r * 3 + 1] * G[c * 3 + 1] + O[r * 3 + 2] * G[c * 3 + 2];
        C[r * 4 + 3] = O[r * 3] * (gpos[0] - pos[0]) + O[r * 3 + 1] * (gpos[1] - pos[1]) + O[r * 3 + 2] * (gpos[2] - pos[2]);
    }
}
// M (4x4 row-major, the eye's P E) := S M C F, in place
// Is M a perspective projection of the game's (row 3 = 0 0 -1 0, x / y rows without mixing)? Inside the mirror pass every such draw gets
// the swap, recognised camera or not: one program left on the game's camera shows the sky of another view in the floor.
static inline bool xr_mirror_proj(const float M[16]) {
    return M[0] != 0.0f && M[5] != 0.0f && M[1] == 0.0f && M[3] == 0.0f && M[4] == 0.0f && M[7] == 0.0f && M[8] == 0.0f && M[9] == 0.0f &&
           M[12] == 0.0f && M[13] == 0.0f && M[14] == -1.0f && M[15] == 0.0f;
}
// Are two projections (16 floats) the same camera's? The game builds some cameras' P on their own: the sky dome's P[0][0] came out ONE unit in
// the last place off the main camera's (B400, 3ec95421 against 3ec95420; its scaled model-view cannot be recognised by itself), so a bit-for-bit
// compare left the dome on the game's camera: no head, no eye, no per-eye field, "the sky moves with your head" (seen on a Quest 3).
// Equal within a relative 1e-5 (a field of view 0.001 degrees apart is already further than that).
static inline bool xr_same_proj(const float a[16], const float b[16]) {
    for (int i = 0; i < 16; i++) if (!(fabsf(a[i] - b[i]) <= 1e-5f * fmaxf(fabsf(a[i]), fabsf(b[i])))) return false;
    return true;
}
static inline void xr_mirror_patch(float M[16], const float C[12]) {
    float o[16];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) o[r * 4 + c] = M[r * 4] * C[c] + M[r * 4 + 1] * C[4 + c] + M[r * 4 + 2] * C[8 + c] + (c == 3 ? M[r * 4 + 3] : 0.0f);
        o[r * 4 + 1] = -o[r * 4 + 1];
    }
    for (int c = 0; c < 4; c++) o[4 + c] = -o[4 + c];
    memcpy(M, o, sizeof o);
}
