/* Treadmill math (treadmill.c, SSHD_TREADMILL_PURE): speed / heading -> left stick, per player. No SDL, no device.
 * The expectations are worked out from the geometry (where the body points relative to the camera), not copied from the code's constants. */
#define SSHD_TREADMILL_PURE 1
#include "../kat/treadmill.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define NEAR(a, b) (fabsf((a) - (b)) < 0.01f)
#define HALF_PI 1.5707963f

static KatState ks(float speed, float heading) {
    KatState k; memset(&k, 0, sizeof k);
    k.connected = true; k.streaming = true; k.speed = speed; k.heading = heading; k.has_heading = true;
    return k;
}
/* the angle of a stick (lx, ly) away from straight ahead, left positive */
static float stick_angle(float lx, float ly) { return atan2f(-lx, ly); }
static float wrap(float a) { return remainderf(a, 6.2831853f); }

int main(void) {
    SshdTreadmillCfg c;
    sshd_treadmill_default_cfg(&c);
    float lx = 9, ly = 9;
    bool dash;
    KatState k = ks(0, 0);

    /* not connected / idle: the treadmill does not own the stick */
    KatState off = ks(3, 0); off.connected = false;
    CHECK(!sshd_treadmill_map(0, &c, &off, 0, &lx, &ly, &dash) && lx == 9 && ly == 9);
    KatState idle = ks(3, 0); idle.idle = true;
    CHECK(!sshd_treadmill_map(0, &c, &idle, 0, &lx, &ly, &dash));
    CHECK(!sshd_treadmill_map(0, &c, NULL, 0, &lx, &ly, &dash));

    /* standing: owns the stick, zero; below the dead zone: zero */
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && lx == 0 && ly == 0 && !dash);
    k = ks(0.5f * c.run_mps * c.deadzone, 0);
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && ly == 0);
    /* the curve (the measured shape): points, monotonic, never above 1 */
    CHECK(NEAR(sshd_treadmill_curve(0.07f), 0.30f) && NEAR(sshd_treadmill_curve(0.43f), 0.50f) && NEAR(sshd_treadmill_curve(1.0f), 1.0f) && NEAR(sshd_treadmill_curve(3.0f), 1.0f));
    float prev = 0;
    for (float x = 0; x <= 1.2f; x += 0.01f) { float m = sshd_treadmill_curve(x); CHECK(m + 1e-6f >= prev && m <= 1.0f); prev = m; }
    /* forward walks forward, backward walks backward, at every speed (a negative speed is never forward) */
    for (float f = 0.1f; f <= 1.6f; f += 0.1f) {
        KatState fw = ks(f * c.run_mps, 0), bw = ks(-f * c.run_mps, 0);
        float fy, by;
        CHECK(sshd_treadmill_map(0, &c, &fw, 0, &lx, &fy, &dash) && fy > 0);
        CHECK(sshd_treadmill_map(0, &c, &bw, 0, &lx, &by, &dash) && by < 0 && NEAR(by, -fy) && !dash);
    }
    /* a raw stick (the simulation's calibration steps) is a signed magnitude: negative is backward, never forward, and never a dash */
    k = ks(0.6f, 0); k.raw_stick = true;
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && NEAR(ly, 0.6f));
    k = ks(-0.6f, 0); k.raw_stick = true; k.raw_sprint = true;
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && NEAR(ly, -0.6f) && !dash);
    k = ks(-7.0f, 0); k.raw_stick = true;
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && NEAR(ly, -1.0f));
    /* garbage numbers from a device never reach the game as NaN */
    k = ks(NAN, NAN);
    CHECK(sshd_treadmill_map(0, &c, &k, NAN, &lx, &ly, &dash) && lx == 0 && ly == 0);
    k = ks(INFINITY, 0);
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && isfinite(lx) && isfinite(ly));

    /* dash: only forward; on at dash_mps, stays on down to 90 percent, off below. Each player has their own hysteresis */
    k = ks(c.dash_mps, 0);
    CHECK(sshd_treadmill_map(1, &c, &k, 0, &lx, &ly, &dash) && dash);
    k = ks(0.95f * c.dash_mps, 0);
    CHECK(sshd_treadmill_map(1, &c, &k, 0, &lx, &ly, &dash) && dash);
    CHECK(sshd_treadmill_map(2, &c, &k, 0, &lx, &ly, &dash) && !dash);   /* player 2 never reached the dash: no hysteresis for them */
    k = ks(0.85f * c.dash_mps, 0);
    CHECK(sshd_treadmill_map(1, &c, &k, 0, &lx, &ly, &dash) && !dash);
    k = ks(-c.dash_mps, 0);
    CHECK(sshd_treadmill_map(1, &c, &k, 0, &lx, &ly, &dash) && !dash && ly < 0);   /* running backward is no dash */

    /* camera mode (default): the heading and the camera yaw are ignored */
    k = ks(c.run_mps, 1.0f);
    CHECK(sshd_treadmill_map(0, &c, &k, 2.0f, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));

    /* body mode: plug and play (the first sample is "straight ahead", whatever the heading and the camera were) */
    c.dir = SSHD_TM_DIR_BODY;
    k = ks(c.run_mps, 0.3f);
    CHECK(sshd_treadmill_map(3, &c, &k, 2.0f, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));
    /* the body turns 90 degrees left, the camera stays: Link goes to the left of the camera */
    k = ks(c.run_mps, 0.3f + HALF_PI);
    CHECK(sshd_treadmill_map(3, &c, &k, 2.0f, &lx, &ly, &dash) && NEAR(lx, -1.0f) && NEAR(ly, 0));
    /* the head turns 90 degrees left too (the camera follows): Link goes straight on in the camera's view */
    CHECK(sshd_treadmill_map(3, &c, &k, 2.0f + HALF_PI, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));
    /* the head turns left, the body does not: the body's direction holds, so the stick points to the RIGHT of the camera */
    k = ks(c.run_mps, 0.3f);
    CHECK(sshd_treadmill_map(3, &c, &k, 2.0f + HALF_PI, &lx, &ly, &dash) && NEAR(lx, 1.0f) && NEAR(ly, 0));
    /* recenter: this heading and this camera are straight ahead from now on */
    sshd_treadmill_recenter(3);
    CHECK(sshd_treadmill_map(3, &c, &k, 2.0f + HALF_PI, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));
    /* the device's own recenter flag does the same */
    k = ks(c.run_mps, 1.0f); k.recenter = true;
    CHECK(sshd_treadmill_map(3, &c, &k, -1.0f, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));
    /* the angle follows (body turn - camera turn) for any combination, and the stick stays inside the unit circle; backward points the opposite way */
    sshd_treadmill_reset(0);
    k = ks(c.run_mps, 0.0f);
    sshd_treadmill_map(0, &c, &k, 0.0f, &lx, &ly, &dash);   /* first sample: zero point */
    for (float body = -3.0f; body <= 3.0f; body += 0.37f)
        for (float cam = -3.0f; cam <= 3.0f; cam += 0.53f) {
            k = ks(c.run_mps, body);
            CHECK(sshd_treadmill_map(0, &c, &k, cam, &lx, &ly, &dash) && NEAR(wrap(stick_angle(lx, ly) - (body - cam)), 0) && lx * lx + ly * ly <= 1.0001f);
            k = ks(-c.run_mps, body);
            float bx, by;
            CHECK(sshd_treadmill_map(0, &c, &k, cam, &bx, &by, &dash) && NEAR(bx, -lx) && NEAR(by, -ly));
        }
    /* without a heading from the device there is nothing to turn by */
    k = ks(c.run_mps, 1.0f); k.has_heading = false;
    CHECK(sshd_treadmill_map(0, &c, &k, 0.5f, &lx, &ly, &dash) && NEAR(lx, 0) && NEAR(ly, 1.0f));

    /* scale and the clamp */
    sshd_treadmill_default_cfg(&c); c.scale = 0.5f;
    k = ks(c.run_mps, 0);
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && NEAR(ly, 0.5f));
    c.scale = 4.0f;
    CHECK(sshd_treadmill_map(0, &c, &k, 0, &lx, &ly, &dash) && NEAR(ly, 1.0f));

    /* ---- per player: config, state and bad players ---- */
    SshdTreadmillCfg a, b, g;
    sshd_treadmill_default_cfg(&a); sshd_treadmill_default_cfg(&b);
    a.scale = 0.5f; a.dir = SSHD_TM_DIR_BODY;       /* player 1 */
    b.scale = 1.0f; b.run_mps = 3.0f; b.dash_mps = 4.0f;   /* player 2: a slower treadmill unit */
    CHECK(sshd_treadmill_set_player_cfg(0, &a) && sshd_treadmill_set_player_cfg(1, &b));
    CHECK(sshd_treadmill_get_player_cfg(0, &g) && g.scale == 0.5f && g.dir == SSHD_TM_DIR_BODY);
    CHECK(sshd_treadmill_get_player_cfg(1, &g) && g.scale == 1.0f && g.run_mps == 3.0f && g.dir == SSHD_TM_DIR_CAMERA);
    sshd_treadmill_reset(0); sshd_treadmill_reset(1);
    k = ks(3.0f, 0.0f);   /* the same treadmill reading for both: 3 m/s */
    float x0, y0, x1, y1;
    bool d0 = false, d1 = false;
    x0 = y0 = x1 = y1 = 0;
    CHECK(sshd_treadmill_step(0, true, &k, 0, &x0, &y0, &d0) && sshd_treadmill_step(1, true, &k, 0, &x1, &y1, &d1));
    CHECK(NEAR(y1, 1.0f) && NEAR(y0, 0.30f));   /* player 2's 3 m/s is a full run; for player 1 it is half of the run speed: 0.60 on the curve, times the scale 0.5 */
    CHECK(!d1 && !d0);                           /* 3 m/s is below the dash speed (4 m/s) */
    k = ks(4.0f, 0.0f);
    CHECK(sshd_treadmill_step(1, true, &k, 0, &x1, &y1, &d1) && d1);   /* hers dashes at 4 m/s ... */
    CHECK(sshd_treadmill_step(0, true, &k, 0, &x0, &y0, &d0) && !d0);   /* ... player 1's does not (dash at 8.5) */
    /* body mode does not leak into the other player: turn both bodies 90 degrees left */
    k = ks(6.0f, 0.0f);
    sshd_treadmill_step(0, true, &k, 0, &x0, &y0, &d0); sshd_treadmill_step(1, true, &k, 0, &x1, &y1, &d1);
    k = ks(6.0f, HALF_PI);
    CHECK(sshd_treadmill_step(0, true, &k, 0, &x0, &y0, &d0) && sshd_treadmill_step(1, true, &k, 0, &x1, &y1, &d1));
    CHECK(x0 < -0.2f && fabsf(x1) < 0.01f);   /* body mode turns, camera mode does not */
    /* not in the world: the treadmill keeps out; a bad player index never has a treadmill and never touches another player */
    x0 = y0 = 7;
    CHECK(!sshd_treadmill_step(0, false, &k, 0, &x0, &y0, &d0) && x0 == 7 && y0 == 7 && !d0);
    CHECK(!sshd_treadmill_step(-1, true, &k, 0, &x0, &y0, &d0) && !sshd_treadmill_step(SSHD_TM_MAX_PLAYERS, true, &k, 0, &x0, &y0, &d0) && x0 == 7);
    CHECK(!sshd_treadmill_set_player_cfg(-1, &a) && !sshd_treadmill_set_player_cfg(SSHD_TM_MAX_PLAYERS, &a) && !sshd_treadmill_get_player_cfg(9, &g));
    /* a bad config is made safe, not trusted */
    SshdTreadmillCfg bad = {0, -5, NAN, -3, 77};
    CHECK(sshd_treadmill_set_player_cfg(2, &bad) && sshd_treadmill_get_player_cfg(2, &g));
    CHECK(g.run_mps > 0 && g.dash_mps >= g.run_mps && g.deadzone >= 0 && g.deadzone <= 0.9f && g.scale >= 0 && (g.dir == SSHD_TM_DIR_CAMERA || g.dir == SSHD_TM_DIR_BODY));
    k = ks(6.0f, 0);
    CHECK(sshd_treadmill_step(2, true, &k, 0, &x0, &y0, &d0) && isfinite(x0) && isfinite(y0));
    /* set_cfg for everybody */
    sshd_treadmill_default_cfg(&a); a.scale = 0.25f;
    sshd_treadmill_set_cfg(&a);
    for (int p = 0; p < SSHD_TM_MAX_PLAYERS; p++) CHECK(sshd_treadmill_get_player_cfg(p, &g) && g.scale == 0.25f);
    /* the walk / run thresholds */
    CHECK(sshd_treadmill_gait(0) == SSHD_GAIT_STAND && sshd_treadmill_gait(0.3f) == SSHD_GAIT_WALK && sshd_treadmill_gait(0.9f) == SSHD_GAIT_RUN);
    printf("test_treadmill: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
