// xr_fx_math.h: a sword particle goes with the sword's own transform.
#include <math.h>
#include <stdio.h>
#include "../../runtime/xr/xr_fx_math.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void rot(float out[12], float yaw, float pitch, float roll, float x, float y, float z) {
    const float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), cr = cosf(roll), sr = sinf(roll);
    const float m[12] = {cy * cr + sy * sp * sr, -cy * sr + sy * sp * cr, sy * cp, x, cp * sr, cp * cr, -sp, y, -sy * cr + cy * sp * sr, sy * sr + cy * sp * cr, cy * cp, z};
    memcpy(out, m, sizeof m);
}
int main(void) {
    float D[12];
    rot(D, 0.5f, 0.3f, -0.6f, 37, -12, 8);
    const float tip[3] = {17, 69, -41}, base[3] = {17, 1, -41}, at[3] = {21, 30, -44};
    float tip2[3], base2[3];
    xfx_point(D, tip, tip2), xfx_point(D, base, base2);
    // a plane set along the blade (normal across the view): place and every axis go through D
    float m[12] = {0, 0, 2, at[0], 0, 3, 0, at[1], -1, 0, 0, at[2]}, was[12];
    memcpy(was, m, sizeof m);
    xfx_move(D, m);
    const float to[3] = {m[3], m[7], m[11]};
    CHECK(fabsf(xfx_seg_dist(to, base2, tip2) - xfx_seg_dist(at, base, tip)) < 1e-3f, "distance to the blade %f", xfx_seg_dist(to, base2, tip2));
    for (int j = 0; j < 3; j++) {
        float x = was[j], y = was[4 + j], z = was[8 + j];
        for (int i = 0; i < 3; i++) CHECK(fabsf(m[i * 4 + j] - (D[i * 4] * x + D[i * 4 + 1] * y + D[i * 4 + 2] * z)) < 1e-4f, "axis %d row %d", j, i);
    }
    // a sprite that faces the camera keeps facing it, takes D's roll and its sizes, and goes to D's place
    float f[12] = {4, 0, 0, at[0], 0, 5, 0, at[1], 0, 0, 1, at[2]};
    xfx_move(D, f);
    CHECK(fabsf(f[2]) < 1e-5f && fabsf(f[6]) < 1e-5f && fabsf(f[10] - 1) < 1e-5f, "normal %f %f %f", f[2], f[6], f[10]);
    CHECK(fabsf(hypotf(f[0], f[4]) - 4) < 1e-4f && fabsf(hypotf(f[1], f[5]) - 5) < 1e-4f, "sizes");
    CHECK(fabsf(f[3] - to[0]) < 1e-3f && fabsf(f[7] - to[1]) < 1e-3f && fabsf(f[11] - to[2]) < 1e-3f, "place");
    float R[12];
    rot(R, 0, 0, 0.7f, 0, 0, 0);
    float g[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -50};
    xfx_move(R, g);
    CHECK(fabsf(g[0] - cosf(0.7f)) < 1e-4f && fabsf(g[4] - sinf(0.7f)) < 1e-4f, "roll %f %f", g[0], g[4]);
    // the screen matrix beside the rows: recognised, and not when it is something else
    const float P[16] = {1.3f, 0, 0.02f, 0, 0, 2.3f, 0.01f, 0, 0, 0, 0.001f, 24, 0, 0, -1, 0};
    float s[12];
    xfx_screen(P, was, s);
    CHECK(xfx_is_screen(P, was, s), "own screen matrix");
    CHECK(!xfx_is_screen(P, m, s), "another place's screen matrix");
    printf(fails ? "test_xr_fx: %d FAILED\n" : "test_xr_fx: ok\n", fails);
    return fails != 0;
}
