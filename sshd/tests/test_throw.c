// The direction of a throw (runtime/xr/xr_throw.h): the hand's movement when fast, else its pointing, else his facing; never more than 60 degrees off his facing.
#include <stdio.h>
#include <string.h>
#include "xr/xr_throw.h"
static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void dir(float deg, float len, float y, float v[3]) { v[0] = sinf(deg / 57.29578f) * len, v[1] = y, v[2] = cosf(deg / 57.29578f) * len; }
int main(void) {
    int u; float vel[3], pt[3], yaw;
    for (float facing = -170; facing <= 170; facing += 20) {
        // a fast hand moving 30 degrees right of his facing, pointing DOWN and back (the stroke's end): the movement decides
        dir(facing + 30, 300, -200, vel), dir(facing + 180, 0.3f, -0.95f, pt);
        yaw = xr_throw_yaw(vel, pt, facing, 0, &u);
        CHECK(u == 1 && fabsf(fmodf(yaw - facing - 30 + 540, 360) - 180) < 0.5f, "facing %.0f: fast hand 30 right: yaw %.1f used %d", (double)facing, (double)yaw, u);
        // both sides of the speed threshold: just under it the pointing decides (45 left), just over it the movement
        dir(facing + 30, THROW_FAST - 1, 0, vel), dir(facing - 45, 0.9f, 0.1f, pt);
        yaw = xr_throw_yaw(vel, pt, facing, 0, &u);
        CHECK(u == 2 && fabsf(fmodf(yaw - facing + 45 + 540, 360) - 180) < 0.5f, "facing %.0f: under the threshold: yaw %.1f used %d", (double)facing, (double)yaw, u);
        dir(facing + 30, THROW_FAST + 1, 0, vel);
        yaw = xr_throw_yaw(vel, pt, facing, 0, &u);
        CHECK(u == 1 && fabsf(fmodf(yaw - facing - 30 + 540, 360) - 180) < 0.5f, "facing %.0f: over the threshold: yaw %.1f used %d", (double)facing, (double)yaw, u);
        // a hand moving or pointing backwards (the wind-up behind the head) never sends it backwards: his facing
        dir(facing + 150, 400, 0, vel), dir(facing, 1, 0, pt);
        yaw = xr_throw_yaw(vel, pt, facing, 0, &u);
        CHECK(u == 0 && fabsf(fmodf(yaw - facing + 540, 360) - 180) < 0.5f, "facing %.0f: hand moving back: yaw %.1f used %d", (double)facing, (double)yaw, u);
        dir(0, 0, 0, vel), dir(facing - 100, 1, 0, pt);
        yaw = xr_throw_yaw(vel, pt, facing, 0, &u);
        CHECK(u == 0 && fabsf(fmodf(yaw - facing + 540, 360) - 180) < 0.5f, "facing %.0f: still hand pointing 100 left: yaw %.1f used %d", (double)facing, (double)yaw, u);
        // both sides of the 60 degrees
        dir(facing + 59, 1, 0, pt); yaw = xr_throw_yaw(vel, pt, facing, 0, &u); CHECK(u == 2, "facing %.0f: 59 degrees off must be taken (used %d)", (double)facing, u);
        dir(facing + 61, 1, 0, pt); yaw = xr_throw_yaw(vel, pt, facing, 0, &u); CHECK(u == 0, "facing %.0f: 61 degrees off must not be taken (used %d)", (double)facing, u);
        // a still hand pointing straight up or down: no direction in it, his facing
        dir(facing + 40, 0.05f, -1, pt); yaw = xr_throw_yaw(vel, pt, facing, 0, &u); CHECK(u == 0, "facing %.0f: pointing straight down: used %d", (double)facing, u);
    }
    {   // the throwing movement (xr_throw_feed): both sides of the speed threshold, high and low hand, sideways toss, pulled back, lowering, raising
        float v[3];
        v[0] = 0, v[1] = 0, v[2] = -(THROW_FEED_SPEED + 0.05f); CHECK(xr_throw_feed(v, 0.1f) == 1, "ahead just over the speed, hand high: throw wanted");
        v[2] = -(THROW_FEED_SPEED - 0.05f); CHECK(xr_throw_feed(v, 0.1f) == 0, "ahead just under the speed: nothing wanted");
        v[2] = -3; CHECK(xr_throw_feed(v, THROW_FEED_LOW + 0.05f) == 2, "ahead, hand low: the low one wanted");
        CHECK(xr_throw_feed(v, THROW_FEED_LOW - 0.05f) == 1, "ahead, hand just above the low line: throw wanted");
        v[0] = 3, v[2] = 0; CHECK(xr_throw_feed(v, 0.1f) == 1, "sideways toss to the right: throw wanted");
        v[0] = -3; CHECK(xr_throw_feed(v, 0.6f) == 1, "sideways toss to the left with a low hand: throw wanted (the low one only goes ahead)");
        v[0] = 0, v[2] = 3; CHECK(xr_throw_feed(v, 0.1f) == 0, "hand pulled back: nothing wanted");
        v[2] = 0, v[1] = -3; CHECK(xr_throw_feed(v, 0.3f) == 0, "lowering the arm: nothing wanted");
        v[1] = 3; CHECK(xr_throw_feed(v, 0.3f) == 0, "raising the arm: nothing wanted");
        v[0] = 0, v[1] = -2, v[2] = -2.5f; CHECK(xr_throw_feed(v, 0.0f) == 1, "overhand: ahead and down: throw wanted");
        v[0] = 0.2f, v[1] = 0.1f, v[2] = -0.3f; CHECK(xr_throw_feed(v, 0.3f) == 0, "swaying as in walking: nothing wanted");
    }
    // a push or a toss flies where it MOVED: the fastest sample of the last 150 ms, turned into the world like the hands, then the existing rule
    {
        const float facing = 81.3f, heading = 81.3f / 57.29578f, point[3] = {sinf(81.3f / 57.29578f), 0, cosf(81.3f / 57.29578f)};
        // degrees off straight ahead in the hands' frame, + = to the right (yaw falls); peak = m/s; moved as xr_aim.c passes it
        const struct { float side, peak, want; int used; const char *name; } T[] = {
            {0, 2.0f, 81.3f, 1, "straight push"}, {40, 2.0f, 41.3f, 1, "toss to the right"}, {-40, 2.0f, 121.3f, 1, "toss to the left"},
            {90, 2.0f, -8.7f, 1, "flat to the right, fast"}, {-90, 2.0f, 171.3f, 1, "flat to the left, fast"},
            {90, 1.2f, 81.3f, 2, "to the right, slow: where the hand points"}, {-90, 1.2f, 81.3f, 2, "to the left, slow"},
            {150, 2.5f, 81.3f, 0, "150 degrees back: his facing"}, {-150, 2.5f, 81.3f, 0, "150 back, left"}, {115, 2.0f, -33.7f, 1, "115"}, {125, 2.0f, 81.3f, 0, "125"}};
        for (int t = 0; t < (int)(sizeof T / sizeof T[0]); t++) {
            static XrThrowPeak p; memset(&p, 0, sizeof p);
            const float a = T[t].side / 57.29578f, frac[] = {0.02f, 0.2f, 0.75f, 1.0f, 0.8f};
            float w[3];
            uint64_t ns = 5000000000ull;
            const float old[3] = {-3, 0, 0};
            xr_throw_peak_add(&p, old, ns - 400000000ull);   // (older than 150 ms: not this movement)
            for (int i = 0; i < 5; i++, ns += 14000000ull) {   // recognised at the third sample, still speeding up
                const float v[3] = {sinf(a) * T[t].peak * frac[i], 0.1f, -cosf(a) * T[t].peak * frac[i]};
                xr_throw_peak_add(&p, v, ns);
                if (i == 2) xr_throw_peak_hit(&p, ns);
            }
            xr_throw_world(p.best, heading, w);
            for (int k = 0; k < 3; k++) w[k] *= 100.0f;
            CHECK(fabsf(sqrtf(w[0] * w[0] + w[2] * w[2]) - T[t].peak * 100.0f) < 0.1f, "%s: the peak is kept: %.0f", T[t].name, (double)sqrtf(w[0] * w[0] + w[2] * w[2]));
            int used;
            float yaw = xr_throw_yaw(w, point, facing, 1, &used);
            CHECK(fabsf(fmodf(yaw - T[t].want + 540.0f, 360.0f) - 180.0f) < 0.1f && used == T[t].used, "%s: yaw %.1f used %d, want %.1f %d", T[t].name, (double)yaw, used, (double)T[t].want, T[t].used);
        }
        {   // the overhand swing and every throw without a recognised movement: the 60 degree rule as before
            const float side[3] = {-200.0f * cosf(81.3f / 57.29578f), 0, 200.0f * sinf(81.3f / 57.29578f)};
            int used;
            float yaw = xr_throw_yaw(side, point, facing, 0, &used);
            CHECK(fabsf(yaw - facing) < 0.1f && used == 0, "overhand, hand moving 90 off at the release: %.1f %d", (double)yaw, used);
        }
        static XrThrowPeak q;
        float none[3];
        xr_throw_peak_get(&q, 1000, none);
        CHECK(none[0] == 0 && none[2] == 0, "no samples: no movement");
        for (int i = 0; i < 200; i++) { const float v[3] = {0, 0, i < 100 ? -5.0f : -1.0f}; xr_throw_peak_add(&q, v, 1000000000ull + (uint64_t)i * 14000000ull); }
        xr_throw_peak_get(&q, 1000000000ull + 199ull * 14000000ull, none);
        CHECK(none[2] == -1.0f, "the ring wraps and forgets: %.1f", (double)none[2]);
    }
    printf("test_throw: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
