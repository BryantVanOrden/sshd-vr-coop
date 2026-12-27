/* The pure parts of the per-hand motion feed (runtime/hle/motion.h, motion_hands.h, motion_test.h): gravity convention, XR -> Switch axes, linear acceleration
 * from velocity, integration over real time, the scripted swing / stab, and the stick circle clamp. No game, no device. */
#include <stdio.h>
#include <string.h>

#include "../../runtime/hle/motion.h"
#include "../../runtime/hle/motion_hands.h"
#include "../../runtime/hle/motion_test.h"
#include "../../runtime/hle/stick.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static int near(float a, float b, float e) { return fabsf(a - b) <= e; }

int main(void) {
    /* gravity: level = z -1 for the tracked hand, and the same number the rest state uses (the identity pose) */
    float id[4] = {0, 0, 0, 1}, d[9], acc[3];
    motion_dir_from_q(id, d);
    motion_hand_accel(d, NULL, acc);
    CHECK(near(acc[0], 0, 1e-6f) && near(acc[1], 0, 1e-6f) && near(acc[2], -1, 1e-6f));
    /* pitched up 90 degrees (pointing at the ceiling): the controller's y axis is the world's up, gravity reads on y: -(up in the controller frame) = y -1 ... */
    float up[4] = {0.70710678f, 0, 0, 0.70710678f};   /* +90 about x: the controller's y axis goes to the world's z */
    motion_dir_from_q(up, d);
    motion_hand_accel(d, NULL, acc);
    CHECK(near(acc[0], 0, 1e-5f) && near(acc[1], -1, 1e-5f) && near(acc[2], 0, 1e-5f));
    /* a tracking drop: level hand -> rest state, no jump (the rest state is the identity's) */
    float rest[3] = {0, 0, -1}, lvl[3];
    motion_dir_from_q(id, d);
    motion_hand_accel(d, NULL, lvl);
    CHECK(!memcmp(rest, lvl, sizeof rest));
    /* own acceleration adds */
    float lin[3] = {0.5f, 2.0f, 0}, sum[3];
    motion_hand_accel(d, lin, sum);
    CHECK(near(sum[0], 0.5f, 1e-6f) && near(sum[1], 2.0f, 1e-6f) && near(sum[2], -1, 1e-6f));

    /* axis conversion: XR (right, up, back) -> Switch (right, forward, up) */
    float fwd[3] = {0, 0, -1}, o[3];
    motion_xr_to_switch(fwd, o);
    CHECK(o[0] == 0 && o[1] == 1 && o[2] == 0);
    float xup[3] = {0, 1, 0}, xr[3] = {1, 0, 0};
    motion_xr_to_switch(xup, o);
    CHECK(o[0] == 0 && o[1] == 0 && o[2] == 1);
    motion_xr_to_switch(xr, o);
    CHECK(o[0] == 1 && o[1] == 0 && o[2] == 0);

    /* linear acceleration from velocity: 1 g forward (XR -z) for 0.5 s at 90 Hz, hand level */
    MotionAccelFilter f;
    motion_accel_reset(&f);
    float g1[3] = {0, 0, 0};
    uint64_t t = 1000000000ull;
    bool first = true;
    for (int i = 0; i < 45; i++, t += 11111111ull) {
        float v[3] = {0, 0, -9.80665f * (i * 0.0111111f)};
        bool ok = motion_accel_update(&f, v, t, id, g1);
        if (first) { CHECK(!ok); first = false; }
    }
    CHECK(near(g1[1], 1.0f, 0.02f) && near(g1[0], 0, 0.02f) && near(g1[2], 0, 0.02f));
    /* the same acceleration with the controller yawed 90 degrees left (its forward is the world's -x): the world's -z acceleration is the controller's right (+x) */
    float yaw90[4] = {0, 0.70710678f, 0, 0.70710678f};   /* XR yaw about +y, left positive: forward (-z) turns to -x */
    motion_accel_reset(&f);
    t = 1000000000ull;
    for (int i = 0; i < 45; i++, t += 11111111ull) {
        float v[3] = {0, 0, -9.80665f * (i * 0.0111111f)};
        motion_accel_update(&f, v, t, yaw90, g1);
    }
    CHECK(near(g1[0], 1.0f, 0.02f) && near(g1[1], 0, 0.02f));
    /* a gap resets, a clamp holds */
    float big[3] = {0, 0, -1000.0f};
    CHECK(!motion_accel_update(&f, big, t + 500000000ull, id, g1) && g1[1] == 0);
    float big2[3] = {0, 0, -2000.0f};
    CHECK(motion_accel_update(&f, big2, t + 500000000ull + 11111111ull, id, g1) && near(g1[1], 8.0f, 1e-6f));

    /* integration over real time, not per call: three reads inside one 16.7 ms frame turn the angle once */
    float angle[3] = {0, 0, 0}, w[3] = {0, 0, 0.5f};
    uint64_t last = 0, now = 5000000000ull;
    for (int frame = 0; frame < 60; frame++) {
        now += 16666667ull;
        for (int call = 0; call < 3; call++) motion_angle_step(angle, w, motion_dt(&last, now + (uint64_t)call * 1000, 0.1f));
    }
    CHECK(near(angle[2], 0.5f * 0.99f, 0.02f));   /* 0.5 rot/s for ~1 s (the first read has no dt) */
    last = 100; CHECK(motion_dt(&last, 100 + 300000000ull, 0.1f) == 0);   /* a gap */

    /* the clamp */
    float cx = 1, cy = 1;
    motion_clamp_unit(&cx, &cy);
    CHECK(near(cx * cx + cy * cy, 1, 1e-5f));
    cx = 0.3f, cy = 0.4f;
    motion_clamp_unit(&cx, &cy);
    CHECK(cx == 0.3f && cy == 0.4f);
    int32_t sx = 32767, sy = 32767;
    input_stick_circle(&sx, &sy);
    CHECK((int64_t)sx * sx + (int64_t)sy * sy <= 32767ll * 32767 + 70000);

    /* the scripted hand: the sweep part is the old one (no acceleration); the swing's peak turn rate and the stab's forward push are there */
    float q[4], tw[3], ta[3], maxw = 0, maxax = 0, maxay = 0, minay = 0;
    motion_test_pose(1.0, 1, q, tw, ta);
    CHECK(ta[0] == 0 && ta[1] == 0 && ta[2] == 0);
    for (double s = 4.0; s < 8.0; s += 0.002) {
        motion_test_pose(s, 1, q, tw, ta);
        if (fabsf(tw[2]) > maxw) maxw = fabsf(tw[2]);
        if (fabsf(ta[0]) > maxax) maxax = fabsf(ta[0]);
        if (ta[1] > maxay) maxay = ta[1];
        if (ta[1] < minay) minay = ta[1];
        CHECK(near(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3], 1, 1e-5f));
    }
    CHECK(maxw * 360 > 500 && maxw * 360 < 800);   /* deg / s */
    CHECK(maxax > 1.0f && maxay > 4.0f && minay < -4.0f);   /* swing and stab accelerations, g */
    motion_test_pose(3.0, 0, q, tw, ta);   /* gestures off: the sweep goes on past 4 s */
    CHECK(ta[0] == 0 && ta[1] == 0 && (fabsf(q[2]) > 0.01f || fabsf(q[0]) > 0.01f));

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
