/* runtime/xr/xr_arm_pose.h: the arms run from the hand over the elbow back to the body, for reach poses, and nothing goes into the face.
 * The eye at (0, 150, 0), looking along +z (heading 0): the right hand's side is -x. */
#include <stdio.h>
#include "../../runtime/xr/xr_arm_pose.h"
#include "../../runtime/xr/xr_sleeve.h"
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const float EYE[3] = {0, 150, 0};
/* in the view of a level head (about 48 degrees to each side of the middle, a Quest lens)? */
static bool in_view(const float p[3]) { float f = p[2], r = p[0], u = p[1] - 150.0f; return f > 1.0f && fabsf(u) < 1.11f * f && fabsf(r) < 1.11f * f; }
int main(void) {
    static const struct { const char *name; float r, u, f; } P[] = {   /* the hand from the eye: right, up, forward */
        {"forward", 20, -20, 55}, {"stretched", 18, -10, 65}, {"far", 18, -15, 75}, {"far down", 20, -45, 70}, {"chest", 15, -35, 30}, {"up", 20, 35, 20}, {"high up", 12, 55, 5},
        {"sideways", 60, -20, 10}, {"across", -20, -20, 40}, {"across high", -12, -8, 36}, {"down", 25, -70, 10},
    };
    for (int side = 0; side < 2; side++)
        for (unsigned i = 0; i < sizeof P / sizeof P[0]; i++) {
            const float sx = side ? -1.0f : 1.0f;
            const float W[12] = {0, 0, 1, sx * P[i].r, 0, 1, 0, 150 + P[i].u, -1, 0, 0, P[i].f};   /* thumb up */
            float F[12], U[12];
            bool f = xr_arm_forearm(side, W, EYE, 0, F);
            CHECK(f, "%s side %d: no forearm", P[i].name, side);
            if (!f) continue;
            bool u = xr_arm_upper(side, F, EYE, 0, U);
            CHECK(u, "%s side %d: no upper arm", P[i].name, side);
            if (!u) continue;
            /* joined at the elbow: the upper arm's far end is the forearm's start */
            float end[3];
            for (int k = 0; k < 3; k++) end[k] = U[k * 4 + 3] + U[k * 4] * XR_UPPER_LEN;
            CHECK(fabsf(end[0] - F[3]) + fabsf(end[1] - F[7]) + fabsf(end[2] - F[11]) < 0.01f, "%s: elbow apart", P[i].name);
            float st[3] = {U[3], U[7], U[11]};
            CHECK(!in_view(st), "%s side %d: the open end at %.0f %.0f %.0f is in the view", P[i].name, side, (double)st[0], (double)st[1], (double)st[2]);
            /* nor any part of its open edge (a ring about 9 units round the end): it lies behind the eye, wherever the lens ends */
            CHECK(st[2] + 9.0f * sqrtf(fmaxf(0, 1 - U[8] * U[8] / (U[0] * U[0] + U[4] * U[4] + U[8] * U[8]))) < 1.0f, "%s side %d: the sleeve's edge at %.0f is in front of the eye", P[i].name, side, (double)st[2]);
            float len = sqrtf(U[0] * U[0] + U[4] * U[4] + U[8] * U[8]);
            CHECK(len > 0.999f && len <= XR_UPPER_STRETCH + 0.001f, "%s: stretch %.2f", P[i].name, (double)len);
        }
    /* close to the face: nothing of the arm, or only parts that stay clear of it */
    static const float C[][3] = {{5, -5, 15}, {0, 0, 12}, {10, 0, 20}, {3, -12, 18}};
    for (unsigned i = 0; i < 4; i++) {
        const float W[12] = {0, 0, 1, -C[i][0], 0, 1, 0, 150 + C[i][1], -1, 0, 0, C[i][2]};
        float F[12], U[12], ahead;
        if (!xr_arm_forearm(1, W, EYE, 0, F)) { checks++; continue; }
        float e[3] = {F[3], F[7], F[11]}, wr[3] = {W[3], W[7], W[11]};
        CHECK(xr_arm_near(e, wr, EYE, 0, NULL) >= 20.0f, "face %u: forearm too near", i);
        if (xr_arm_upper(1, F, EYE, 0, U)) { float st[3] = {U[3], U[7], U[11]}; float n = xr_arm_near(st, e, EYE, 0, &ahead); CHECK(n >= 14.0f && (ahead <= 6.0f || n >= 16.0f), "face %u: upper arm too near", i); }
    }
    /* a sleeve that covers only a part of the bone: that part's end is where the whole bone's end would be, and the elbow stays joined */
    {
        const float W[12] = {0, 0, 1, -20, 0, 1, 0, 130, -1, 0, 0, 55};
        float F[12], A[12], B[12];
        CHECK(xr_arm_forearm(1, W, EYE, 0, F) && xr_arm_upper(1, F, EYE, 0, A) && xr_arm_upper_cover(1, F, EYE, 0, 17.0f, B), "cover: no arm");
        for (int k = 0; k < 3; k++) {
            CHECK(fabsf(B[k * 4 + 3] + B[k * 4] * XR_UPPER_LEN - F[k * 4 + 3]) < 0.01f, "cover: elbow apart");
            CHECK(fabsf(B[k * 4 + 3] + B[k * 4] * (XR_UPPER_LEN - 17.0f) - A[k * 4 + 3]) < 0.01f, "cover: the ring is not at the shoulder");
        }
    }
    /* a six-sided open sleeve with a slanted shoulder end: x 8 to 13 there, 28 at the elbow; the shoulder end is found, not the elbow's */
    {
        float tri[12 * 9], lo = 0, hi = 0;
        for (int i = 0; i < 6; i++) {
            float q[4][3];
            for (int c = 0; c < 4; c++) {
                const int k = (i + (c & 1)) % 6;
                const float a = (float)k * 1.0471976f;
                q[c][0] = c < 2 ? 10.5f + 2.5f * cosf(a) : 28.0f, q[c][1] = 5 * cosf(a), q[c][2] = 5 * sinf(a);
            }
            const int o[6] = {0, 1, 2, 1, 3, 2};
            for (int v = 0; v < 6; v++) for (int k = 0; k < 3; k++) tri[i * 18 + v * 3 + k] = q[o[v]][k];
        }
        CHECK(xr_sleeve_rim(tri, 12, &lo, &hi) && fabsf(lo - 8) < 0.01f && fabsf(hi - 13) < 0.01f, "sleeve rim %.1f to %.1f", (double)lo, (double)hi);
        CHECK(!xr_sleeve_rim(tri, 0, &lo, &hi), "no sleeve, no rim");
    }
    /* every place a hand can be: a cut-off sleeve end stands in the view almost nowhere (14.7 % before the fix) */
    for (int side = 0; side < 2; side++) {
        int n = 0, cut = 0;
        for (int r = -30; r <= 60; r += 3) for (int u = -50; u <= 40; u += 3) for (int f = 12; f <= 75; f += 5) {
            const float d = sqrtf((float)(r * r + u * u + f * f)), sx = side ? -1.0f : 1.0f;
            const float W[12] = {0, 0, 1, sx * (float)r, 0, 1, 0, 150.0f + (float)u, -1, 0, 0, (float)f};
            float F[12], U[12];
            if (d > 80 || d < 18 || !xr_arm_forearm(side, W, EYE, 0, F)) continue;
            n++;
            float e[3];
            if (xr_arm_upper(side, F, EYE, 0, U)) for (int k = 0; k < 3; k++) e[k] = U[k * 4 + 3];
            else for (int k = 0; k < 3; k++) e[k] = F[k * 4 + 3] - F[k * 4] * XR_SLEEVE_CAP;
            cut += in_view(e);
        }
        CHECK(n > 9000 && cut * 100 < 2 * n, "side %d: the sleeve ends in the view in %d of %d places", side, cut, n);
        printf("side %d: sleeve end in view in %d of %d places\n", side, cut, n);
    }
    printf("test_arm_pose: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
