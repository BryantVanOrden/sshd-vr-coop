// xr_eyeheight.h: the eye's height without head samples
#include <stdio.h>
#include "../../runtime/xr/xr_eyeheight.h"

static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)
static uint32_t act;   // his action number
static float run(XrEyeHeight *e, int frames, bool fresh, float head, bool ground, bool low) {
    float y = 0;
    for (int i = 0; i < frames; i++) y = xr_eh_step(e, fresh, head, ground, low, false, act, 1.0f / 60.0f);
    return y;
}

int main(void) {
    XrEyeHeight e = {0};
    CHECK(run(&e, 1, false, 0, false, false) == XR_EH_DEFAULT);
    CHECK(fabsf(run(&e, 300, true, 143, true, false) - 143) < 0.01f);
    CHECK(fabsf(e.stand - 143) < 0.5f);
    CHECK(run(&e, 120, true, 12, false, true) == 12);        // swimming: the head as it is
    CHECK(fabsf(e.stand - 143) < 0.5f);                      // and nothing learned from it
    CHECK(run(&e, 120, false, 0, false, true) == 12);        // samples stop in the water: kept
    float y = run(&e, 30, false, 0, true, false);            // on land, still none: standing within 0.5 s
    CHECK(fabsf(y - 143) < 3.0f);
    CHECK(y > 12 && y <= 143);
    run(&e, 200, true, 60, true, false);                     // a low head on the ground (bending) is not a standing height
    CHECK(fabsf(e.stand - 143) < 0.5f);
    run(&e, 200, true, 175, false, false);                   // nor is one in the air
    CHECK(fabsf(e.stand - 143) < 0.5f);
    xr_eh_reset(&e);
    CHECK(e.stand == XR_EH_DEFAULT && e.y == XR_EH_DEFAULT);
    CHECK(xr_eh_sample_ok(10, 145, 20));
    CHECK(xr_eh_sample_ok(0, 0, 0));                         // swimming
    CHECK(!xr_eh_sample_ok(150, 145, 0));                    // someone else's
    CHECK(!xr_eh_sample_ok(0, -200, 0));
    // hanging from the Clawshots (F300_1): his place is the hold at y 1972, the head measured 52 under it, the standing height 150
    xr_eh_reset(&e);
    act = 0x5e;
    for (int i = 0; i < 120; i++) y = xr_eh_step(&e, false, 0, false, false, true, act, 1.0f / 60.0f);   // no sample yet: the hang's height
    CHECK(fabsf(y - XR_EH_HANG) < 1.0f);
    CHECK(fabsf((1972 + y) - 1920) < 5.0f);                   // the eye at his head (the standing height: 2122, 2 m above it)
    for (int i = 0; i < 60; i++) y = xr_eh_step(&e, true, -52, false, false, true, act, 1.0f / 60.0f);
    for (int i = 0; i < 120; i++) y = xr_eh_step(&e, false, 0, false, false, true, act, 1.0f / 60.0f);   // the samples stop: the last one stays
    CHECK(fabsf(y + 52) < 0.1f);
    act = 0;
    CHECK(fabsf(run(&e, 40, false, 0, true, false) - XR_EH_DEFAULT) < 3.0f);   // let go: standing again within 0.5 s
    // the sample still fresh from the action before is not this action's (0.3 s)
    xr_eh_reset(&e);
    act = 0, run(&e, 60, true, 150, true, false);
    act = 0x5e;
    for (int i = 0; i < 10; i++) xr_eh_step(&e, true, 150, false, false, true, act, 1.0f / 60.0f);
    for (int i = 0; i < 120; i++) y = xr_eh_step(&e, false, 0, false, false, true, act, 1.0f / 60.0f);
    CHECK(fabsf(y - XR_EH_HANG) < 1.0f);
    // any other action off the ground (a seat, a ledge, a pole): its own last height, not the standing one
    act = 0x30, run(&e, 60, true, 90, false, false);
    CHECK(fabsf(run(&e, 120, false, 0, false, false) - 90) < 0.1f);
    act = 0x31;
    CHECK(fabsf(run(&e, 60, false, 0, false, false) - e.stand) < 1.0f);   // the next action, no sample yet: the fixed one
    // across the ground: hanging, the head 98 units from the hold toward where he faces (-x) and 21 to the side; the samples stop: it stays
    float x, z;
    xr_eh_reset(&e);
    act = 0x5e, run(&e, 60, true, -52, false, false);
    xr_eh_across(&e, true, -98, 21, -1.5707963f, false, &x, &z);
    CHECK(x == -98 && z == 21);
    run(&e, 30, false, 0, false, false);
    xr_eh_across(&e, false, 0, 0, -1.5707963f, false, &x, &z);
    CHECK(fabsf(x + 98) < 0.1f && fabsf(z - 21) < 0.1f);       // (without the rule: 0 0, a jump of 1 m and back with every sample)
    xr_eh_across(&e, false, 0, 0, 0.0f, false, &x, &z);        // he turns a quarter: the offset turns with him
    CHECK(fabsf(x - 21) < 0.1f && fabsf(z - 98) < 0.1f);
    act = 0, run(&e, 2, false, 0, true, false);                // on the ground again: none
    xr_eh_across(&e, false, 0, 0, 0.0f, true, &x, &z);
    CHECK(x == 0 && z == 0);
    // hanging while the game says swimming or crawling: still the hang's height, not the one from before
    xr_eh_reset(&e);
    act = 0x5e;
    for (int i = 0; i < 120; i++) y = xr_eh_step(&e, false, 0, false, true, true, act, 1.0f / 60.0f);
    CHECK(fabsf(y - XR_EH_HANG) < 1.0f);
    // his head's place in his object (hanging: Link at 3535 1972 32936, facing -x)
    XrEyePlace ep = {0};
    const float his[3] = {3535, 1972, 32936}, yaw = -1.5707963f;
    float at[3] = {3434, 1929, 32950}, head[3] = {-99, -52, 14};
    CHECK(xr_eh_from_place(&ep, true, false, true, his, at, yaw, 0x5e, head) && head[0] == -99);   // a sample: taken as it is, the difference learned
    float at2[3] = {3443, 1928, 32901}, h2[3] = {0, 0, 0};                                        // no sample, and he has swung: it follows
    CHECK(xr_eh_from_place(&ep, false, false, true, his, at2, yaw, 0x5e, h2));
    CHECK(fabsf(h2[0] + 90) < 0.1f && fabsf(h2[1] + 53) < 0.1f && fabsf(h2[2] + 35) < 0.1f);
    float at3[3] = {3535 + 101, 1929, 32936 - 14}, h3[3];                                         // turned half round: the difference turns with him
    CHECK(xr_eh_from_place(&ep, false, false, true, his, at3, yaw + 3.14159265f, 0x5e, h3) && fabsf(h3[0] - 99) < 0.1f && fabsf(h3[2] + 14) < 0.1f);
    CHECK(xr_eh_from_place(&ep, false, false, true, his, at2, yaw, 0x5d, h2) && fabsf(h2[1] + 52) < 0.1f);   // claw, no sample of this action: 8 under
    CHECK(!xr_eh_from_place(&ep, false, false, false, his, at2, yaw, 0x30, h2));                  // any other action: only after a sample of it agreed
    float h4[3] = {-90, -44, 14};
    CHECK(xr_eh_from_place(&ep, true, false, false, his, at, yaw, 0x30, h4));
    CHECK(xr_eh_from_place(&ep, false, false, false, his, at2, yaw, 0x30, h2));
    CHECK(!xr_eh_from_place(&ep, false, true, false, his, at2, yaw, 0x30, h2));                   // on the ground: the rules as before
    const float none[3] = {0, 0, 0}, away[3] = {900, 600, 32936}, moved[3] = {3735, 1972, 32936};
    CHECK(!xr_eh_from_place(&ep, false, false, true, his, none, yaw, 0x5e, h2));                  // (an empty field is not a place)
    CHECK(!xr_eh_from_place(&ep, false, false, true, his, away, yaw, 0x5e, h2));                  // (nor one that is not over his feet)
    xr_eh_from_place(&ep, false, false, true, his, at, yaw, 0x5e, h2);
    CHECK(!xr_eh_from_place(&ep, false, false, true, moved, at, yaw, 0x5e, h2));                  // (nor one that stood still while he went 2 m)
    printf("eyeheight: %s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
