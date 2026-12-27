// Climbing in first person (runtime/xr/xr_climb.h).
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../../runtime/xr/xr_climb.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

// a wall across z = *ctx, up to y = 1000
static bool wall(void *ctx, const float a[3], const float b[3], float hit[3]) {
    const float z = *(float *)ctx;
    if (a[1] > 1000.0f || (a[2] - z) * (b[2] - z) > 0.0f || a[2] == b[2]) return false;
    const float k = (z - a[2]) / (b[2] - a[2]);
    for (int i = 0; i < 3; i++) hit[i] = a[i] + (b[i] - a[i]) * k;
    return true;
}

int main(void) {
    {   // the eye: DIST out from the wall at head height, over 0.35 s; rung bobbing of the head hardly moves it; climbing, it follows him
        XrClimb c = {0};
        float z = 30.0f, lp[3] = {0, 500, 0}, eye[3], safe[3], w = 0, ymin = 1e9f, ymax = -1e9f;
        w = xr_climb_step(&c, true, lp, 0.0f, 140.0f, 1.0f / 60, 42.0f, wall, &z, eye, safe);
        CHECK(w > 0.0f && w < 0.1f);
        for (int i = 0; i < 300; i++) {
            w = xr_climb_step(&c, true, lp, 0.0f, 140.0f + 12.0f * sinf(i * 0.2f), 1.0f / 60, 42.0f, wall, &z, eye, safe);
            if (i > 100) ymin = fminf(ymin, eye[1]), ymax = fmaxf(ymax, eye[1]);
        }
        CHECK(w == 1.0f && fabsf(eye[2] - (30.0f - 42.0f)) < 1.0f && fabsf(eye[0]) < 0.01f);
        CHECK(ymax - ymin < 5.0f && fabsf(ymin - 640.0f) < 8.0f);
        CHECK(safe[2] < 30.0f && safe[2] > 20.0f);
        for (int i = 0; i < 120; i++) lp[1] += 2.0f, w = xr_climb_step(&c, true, lp, 0.0f, 140.0f, 1.0f / 60, 42.0f, wall, &z, eye, safe);
        CHECK(fabsf(eye[1] - (lp[1] + 140.0f)) < 25.0f);
        // over the top: the weight goes back to the head's view in the same time, then nothing
        for (int i = 0; i < 10; i++) w = xr_climb_step(&c, false, lp, 0.0f, 140.0f, 1.0f / 60, 42.0f, wall, &z, eye, safe);
        CHECK(w > 0.0f && w < 1.0f);
        for (int i = 0; i < 30; i++) w = xr_climb_step(&c, false, lp, 0.0f, 140.0f, 1.0f / 60, 42.0f, wall, &z, eye, safe);
        CHECK(w == 0.0f && !c.have);
    }
    {   // no wall found (a free ladder): a little behind his place
        XrClimb c = {0};
        float lp[3] = {100, 0, 100}, eye[3], safe[3];
        xr_climb_step(&c, true, lp, 1.5707963f, 150.0f, 1.0f / 60, 42.0f, NULL, NULL, eye, safe);
        CHECK(fabsf(eye[0] - (100 + XR_CLIMB_WALL - 42)) < 0.5f && fabsf(eye[2] - 100) < 0.5f);
    }
    {   // the view's turn: smooth, never faster than 150 deg/s, there within 2 s; snap at once
        float b = 0.0f, prev = 0.0f;
        bool done = false;
        for (int i = 0; i < 120 && !done; i++) { b = xr_climb_face(b, 3.0f, 1.0f / 60, false, &done); CHECK(fabsf(b - prev) < 2.62f / 60 + 0.03f); prev = b; }
        CHECK(done && b == 3.0f);
        CHECK(xr_climb_face(0.0f, -2.0f, 1.0f / 60, true, &done) == -2.0f && done);
        CHECK(xr_climb_face(3.1f, -3.1f, 1.0f / 60, false, &done) > 3.1f);   // (the short way round)
    }
    {   // pulling: a squeezed hand pulled down climbs up, about as long as the distance; hands open do nothing; the stick wins
        XrPull p = {0};
        const bool grab[2] = {false, true}, open[2] = {false, false};
        float h[2][3] = {{0, 1, 0}, {0, 1.6f, 0}};
        int32_t x = 0, y = 0;
        xr_pull_step(&p, true, grab, h, 0, 1.0f / 90, &x, &y);
        int up = 0;
        for (int i = 0; i < 300; i++) {
            if (i < 45) h[1][1] -= 0.4f / 45;
            x = y = 0;
            xr_pull_step(&p, true, grab, h, 0, 1.0f / 90, &x, &y);
            CHECK(x == 0 && y >= 0);
            if (y) up++;
        }
        CHECK(up > 45 && up < 90);   // (0.4 m at 0.55 m/s = 0.73 s = 65 updates)
        x = y = 0;
        for (int i = 0; i < 45; i++) h[1][1] -= 0.01f, xr_pull_step(&p, true, open, h, 0, 1.0f / 90, &x, &y);
        CHECK(x == 0 && y == 0);
        xr_pull_step(&p, true, grab, h, 0, 1.0f / 90, &x, &y);
        h[1][0] -= 0.2f, x = y = 0;   // pulled to his left: he goes right
        xr_pull_step(&p, true, grab, h, 0, 1.0f / 90, &x, &y);
        CHECK(x > 0 && y == 0);
        x = 0, y = -20000;
        xr_pull_step(&p, true, grab, h, 0, 1.0f / 90, &x, &y);
        CHECK(y == -20000 && x == 0 && p.bank[0] == 0.0f);
        x = y = 0;
        xr_pull_step(&p, false, grab, h, 0, 1.0f / 90, &x, &y);
        CHECK(!p.held[1] && x == 0);
    }
    CHECK(xr_body_state(0x80804000u, 0x81) == XR_BODY_ROPE_WALK && xr_body_state(0x806800u, 0x82) == XR_BODY_ROPE_HANG && xr_body_state(0x800000u, 0x84) == XR_BODY_ROPE_HANG && xr_body_state(0x20000u, 0x29) == XR_BODY_CLIMB &&
          xr_body_state(0x16800u, 0x26) == XR_BODY_CLIMB && xr_body_state(0x4040u, 0x1a) == XR_BODY_LEDGE && xr_body_state(0x10001184u, 3) == XR_BODY_FREE);
    printf("test_xr_climb: %s\n", fails ? "FAILED" : "OK");
    return fails != 0;
}
