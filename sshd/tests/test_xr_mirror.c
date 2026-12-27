// The mirror floor's picture per eye (runtime/xr/xr_mirror.h): what the patched draw puts on the screen is what the shown camera sees in the mirror.
#include <stdint.h>
#include "../../runtime/xr/xr_mirror.h"
#include <stdio.h>
static int bad, n;
#define NEAR(a, b) do { n++; if (!(fabsf((a) - (b)) < 1e-2f)) bad++, printf("FAIL %d: %g %g\n", __LINE__, (double)(a), (double)(b)); } while (0)
static void view(const float p[3], const float B[9], const float x[3], float v[3]) {
    for (int r = 0; r < 3; r++) v[r] = B[r * 3] * (x[0] - p[0]) + B[r * 3 + 1] * (x[1] - p[1]) + B[r * 3 + 2] * (x[2] - p[2]);
}
static void clip(const float M[16], const float v[3], float c[4]) {
    for (int r = 0; r < 4; r++) c[r] = M[r * 4] * v[0] + M[r * 4 + 1] * v[1] + M[r * 4 + 2] * v[2] + M[r * 4 + 3];
}
int main(void) {
    const float gp[3] = {20, 180, 430}, ga[3] = {0, 100, 0}, op[3] = {5, 150, 10}, oa[3] = {40, 40, -200};   // the game's camera; the shown one (in his head, looking down)
    const float P[16] = {0.9f, 0, 0.12f, 0, 0, 0.8f, -0.11f, 0, 0, 0, 0, 1, 0, 0, -1, 0};   // (an eye's off-centre projection)
    float G[9], O[9], C[12], M[16];
    xr_mirror_basis(gp, ga, G), xr_mirror_basis(op, oa, O);
    xr_mirror_camera(gp, ga, op, oa, C);
    memcpy(M, P, sizeof M), xr_mirror_patch(M, C);
    const float pts[][3] = {{0, 90, -100}, {-300, 500, -900}, {50, 10, 20}};
    for (int i = 0; i < 3; i++) {
        const float m[3] = {pts[i][0], -pts[i][1], pts[i][2]};   // mirrored at a floor at y = 0
        float vg[3], vo[3], got[4], want[4];
        view(gp, G, m, vg), vg[1] = -vg[1];   // what the game's own mirror pass has in view space
        view(op, O, m, vo);
        clip(M, vg, got), clip(P, vo, want);
        NEAR(got[0], want[0]); NEAR(got[1], -want[1]); NEAR(got[3], want[3]);
    }
    xr_mirror_camera(gp, ga, gp, ga, C);
    for (int i = 0; i < 12; i++) NEAR(C[i], i % 5 == 0 ? 1.0f : 0.0f);
    const float Pm[16] = {0.39322f, 0, 0, 0, 0, 0.700207f, 0, 0, 0, 0, 6.19888e-06f, 1.00001f, 0, 0, -1, 0};   // the mirror pass's projection (B400)
    const float ortho[16] = {0.001f, 0, 0, -1, 0, 0.002f, 0, -1, 0, 0, 1, 0, 0, 0, 0, 1};
    NEAR(xr_mirror_proj(Pm) ? 1.0f : 0.0f, 1.0f); NEAR(xr_mirror_proj(ortho) ? 1.0f : 0.0f, 0.0f);
    {   // xr_same_proj: the B400 sky dome's P[0][0] is one unit in the last place off the main camera's (bits from the run's log)
        float main_p[16] = {0}, sky[16];
        const uint32_t mbits = 0x3ec95420u, sbits = 0x3ec95421u;
        memcpy(&main_p[0], &mbits, 4);
        main_p[5] = 0.700207f, main_p[10] = 6.19888e-06f, main_p[11] = 1.00001f, main_p[14] = -1.0f;
        memcpy(sky, main_p, sizeof sky), memcpy(&sky[0], &sbits, 4);
        NEAR(memcmp(sky, main_p, sizeof sky) != 0 ? 1.0f : 0.0f, 1.0f);   // (not the same bits ...)
        NEAR(xr_same_proj(sky, main_p) ? 1.0f : 0.0f, 1.0f);              // (... and the same camera)
        sky[0] = main_p[0] * 1.001f; NEAR(xr_same_proj(sky, main_p) ? 1.0f : 0.0f, 0.0f);   // (another field of view)
        sky[0] = main_p[0]; sky[10] = main_p[10] * 2.0f; NEAR(xr_same_proj(sky, main_p) ? 1.0f : 0.0f, 0.0f);   // (another far plane, however small the number)
        sky[10] = main_p[10]; sky[2] = 0.12f; NEAR(xr_same_proj(sky, main_p) ? 1.0f : 0.0f, 0.0f);   // (off centre against centred)
    }
    printf("test_xr_mirror: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
