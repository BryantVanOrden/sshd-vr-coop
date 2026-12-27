// the turn of a held item onto the aim line (runtime/xr/xr_item_axis.h)
#include <stdio.h>
#include "xr/xr_item_axis.h"
static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void app(const float C[12], const float v[3], float w, float o[3]) { for (int r = 0; r < 3; r++) o[r] = C[r * 4] * v[0] + C[r * 4 + 1] * v[1] + C[r * 4 + 2] * v[2] + C[r * 4 + 3] * w; }
int main(void) {
    const float n[3] = {0.541f, 0.814f, -0.211f}, m[3] = {40.4f, 47.3f, -10.9f};   // the Gust Bellows
    const float MV[12] = {0, 0, 1, 16.8f, 0, 1, 0, -35.0f, -1, 0, 0, -34.5f};
    const float rays[5][3] = {{0, 0, -1}, {0, -0.5f, -0.866f}, {0, 0.5f, -0.866f}, {-0.5f, 0, -0.866f}, {0.5f, 0, -0.866f}};
    for (int k = 0; k < 5; k++) for (int with = 0; with < 2; with++) {
        float point[3], C[12], p[3] = {MV[3], MV[7], MV[11]}, q[3], nv[3], mv[3], nn[3], mm[3];
        for (int i = 0; i < 3; i++) point[i] = p[i] + rays[k][i] * 400.0f;
        xr_item_turn(MV, n, m, rays[k], with ? point : NULL, C);
        app(C, p, 1, q);
        CHECK(fabsf(q[0] - p[0]) + fabsf(q[1] - p[1]) + fabsf(q[2] - p[2]) < 1e-2f, "the grip stays: %.2f %.2f %.2f", (double)q[0], (double)q[1], (double)q[2]);
        for (int r = 0; r < 3; r++) nv[r] = MV[r * 4] * n[0] + MV[r * 4 + 1] * n[1] + MV[r * 4 + 2] * n[2], mv[r] = MV[r * 4] * m[0] + MV[r * 4 + 1] * m[1] + MV[r * 4 + 2] * m[2] + MV[r * 4 + 3];
        xr_ia_norm(nv);
        app(C, nv, 0, nn), app(C, mv, 1, mm);
        float want[3] = {rays[k][0], rays[k][1], rays[k][2]};
        if (with) for (int i = 0; i < 3; i++) want[i] = point[i] - mm[i];
        xr_ia_norm(want), xr_ia_norm(nn);
        float deg = acosf(fminf(1.0f, nn[0] * want[0] + nn[1] * want[1] + nn[2] * want[2])) * 57.29578f;
        CHECK(deg < 0.3f, "ray %d point %d: nozzle %.2f degrees off", k, with, (double)deg);
    }
    printf("test_item_axis: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
