// The flat screen's placement (runtime/xr/xr_place.h) from fake head poses: it is never seen upside down, and the heading does not flip past the vertical.
#include <stdio.h>
#include "xr_place.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) fails++, printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } while (0)
#define DEG 0.01745329252f

static void mul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void head(float yaw, float pitch, float roll, float q[4]) {   /* degrees; pitch < 0 looks down */
    const float y[4] = {0, sinf(yaw * DEG / 2), 0, cosf(yaw * DEG / 2)}, x[4] = {sinf(pitch * DEG / 2), 0, 0, cosf(pitch * DEG / 2)},
                z[4] = {0, 0, sinf(roll * DEG / 2), cosf(roll * DEG / 2)};
    float t[4];
    mul(y, x, t);
    mul(t, z, q);
}
/* the screen's up as the head sees it (1 upright, -1 upside down) */
static float upright(const float s[4], const float q[4]) {
    const float y[3] = {0, 1, 0}, inv[4] = {-q[0], -q[1], -q[2], q[3]};
    float w[3], v[3];
    xr_place_rotate(s, y, w);
    xr_place_rotate(inv, w, v);
    return v[1] / sqrtf(v[0] * v[0] + v[1] * v[1] + 1e-9f);
}

int main(void) {
    static const float pitches[] = {0, -20, -45, -60, -85, -90, -95, -120, -150, 45, 60, 85, 95, 120};
    static const float yaws[] = {0, 90, -151.6f, 179};
    const float p[3] = {0.4f, -1.16f, -0.26f};
    for (unsigned i = 0; i < sizeof pitches / sizeof *pitches; i++)
        for (unsigned k = 0; k < sizeof yaws / sizeof *yaws; k++)
            for (int roll = -30; roll <= 30; roll += 30) {
                float q[4], s[4], at[3];
                head(yaws[k], pitches[i], (float)roll, q);
                xr_place_screen(q, p, 2.5f, s, at);
                CHECK(upright(s, q) > 0.8f);                       /* never upside down (a small roll of the head stays a roll) */
                CHECK(!xr_place_inverted(s, q));
                if (!roll) {                                       /* the heading is the body's, also past the vertical */
                    float d = xr_place_heading(q) - yaws[k] * DEG;
                    CHECK(cosf(d) > 0.999f);
                }
                if (fabsf(pitches[i]) < 25 && !roll) {             /* level: ahead at head height, upright in the room */
                    CHECK(fabsf(at[1] - p[1]) < 1e-4f);
                    CHECK(fabsf(at[0] - (p[0] - sinf(yaws[k] * DEG) * 2.5f)) < 1e-3f && fabsf(at[2] - (p[2] - cosf(yaws[k] * DEG) * 2.5f)) < 1e-3f);
                }
            }
    /* placed by a headset lying past the vertical, then picked up: it would now be upside down behind, so it is placed again; a level one is left alone */
    float q0[4], q1[4], s[4], at[3];
    head(0, -120, 0, q0);
    head(0, 0, 0, q1);
    xr_place_screen(q0, p, 2.5f, s, at);
    CHECK(xr_place_inverted(s, q1));
    xr_place_screen(q1, p, 2.5f, s, at);
    CHECK(!xr_place_inverted(s, q1));
    head(120, -40, 0, q0);                                         /* looking round does not move it */
    CHECK(!xr_place_inverted(s, q0));
    /* a menu opened later: it keeps its place for a level head, and comes to a head that lies back or looks down */
    head(0, 0, 0, q0);
    xr_place_screen(q0, p, 1.8f, s, at);
    head(40, -10, 0, q1);
    CHECK(!xr_place_again(s, q1, 1) && !xr_place_again(s, q1, 0));
    head(0, 75, 0, q1);
    CHECK(!xr_place_again(s, q1, 0) && xr_place_again(s, q1, 1));
    head(0, -60, 0, q1);
    CHECK(xr_place_again(s, q1, 1));
    xr_place_screen(q1, p, 1.8f, s, at);
    CHECK(!xr_place_again(s, q1, 0) && upright(s, q1) > 0.99f);
    head(0, 0, 0, q0);                                             /* sat up again: the tilted screen is hung level at the next opening */
    CHECK(xr_place_again(s, q0, 1));
    printf("test_screen_place: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
