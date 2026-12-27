// xr_fp_face.h: when first person turns Link to the view, and what the stick is relative to
#include <stdio.h>
#include "../../runtime/xr/xr_fp_face.h"

static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)

int main(void) {
    CHECK(xr_face_idle_start(0.7854f, false, true) == 0.7854f);   // nothing special in his hand: 45 degrees
    CHECK(xr_face_idle_start(0.7854f, true, true) < 0.09f);       // the Bug Net: he follows the view closely
    CHECK(xr_face_idle_start(0.7854f, true, false) == 0.7854f);   // LARECOMP_SSHD_NET_FACE=0
    CHECK(xr_face_idle_start(0.05f, true, true) == 0.05f);        // a follow already set tighter stays
    CHECK(xr_face_may_turn(0x00, 0x90081185u));    // standing
    CHECK(xr_face_may_turn(0x03, 0x10001184u));    // walking
    CHECK(xr_face_may_turn(0x31, 0x08000202u));    // a sword swing goes where he looks
    CHECK(xr_face_may_turn(0x43, 0x80081185u));    // carrying
    CHECK(xr_face_may_turn(0x4f, 0x00040105u));    // swimming
    CHECK(xr_face_may_turn(0xbb, 0));              // unknown: as before
    CHECK(!xr_face_may_turn(0x6a, 0x80202001u));   // holding a block
    CHECK(!xr_face_may_turn(0x6c, 0x8020a000u));   // pushing it
    CHECK(!xr_face_may_turn(0x16, 0x80100001u));   // walked to a place by the game
    CHECK(!xr_face_may_turn(0x41, 0x80100201u));
    CHECK(!xr_face_may_turn(0x17, 0x00004041u));   // on a ledge
    CHECK(!xr_face_may_turn(0x1d, 0x80000001u));   // climbing up
    CHECK(!xr_face_may_turn(0x22, 0x00010000u));   // vines
    CHECK(!xr_face_may_turn(0x61, 0x88002001u));   // the Fatal Blow
    CHECK(!xr_face_may_turn(0x5a, 0x00006002u) && !xr_face_may_turn(0x5d, 0x00006800u) && !xr_face_may_turn(0x5e, 0x00006800u));   // Clawshots flight, hang
    CHECK(xr_face_may_turn(0x59, 0xe4081085u));    // aiming them on the ground goes where he looks
    CHECK(!xr_face_may_turn(0x36, 0x0000000au) && !xr_face_may_turn(0x37, 0x0a008008u));   // knocked back
    CHECK(!xr_face_may_turn(0x42, 0x80100001u) && !xr_face_may_turn(0x44, 0x80000001u));   // putting down
    {
        int blocked = 0;   // the whole table: nothing but these is taken away
        for (uint32_t a = 0; a <= 0xbd; a++) blocked += !xr_face_may_turn(a, 0);
        CHECK(blocked == 1 + 0x19 + 4 + 5 + 4 + 3 + 4);   // (last: the tightrope, 0x81..0x84)
        CHECK(!xr_face_may_turn(0x81, 0x80800001u));
    }
    CHECK(xr_face_forward(0x80202001u, 1.0f, 0.2f, 0.9f, true) == 1.0f);    // holding: his yaw, whatever the head does
    CHECK(xr_face_forward(0x90081185u, 1.0f, 0.25f, 0.5f, true) == 0.75f);  // free: where he looks
    CHECK(xr_face_forward(0x90081185u, 1.0f, 0.25f, 0.5f, false) == 0.25f); // body movement
    CHECK(xr_face_may_turn(0x31, 0x08000202u));    // a sword swing goes where he looks
    CHECK(!xr_face_may_turn(0x41, 0x80100201u));   // the game walks him somewhere
    {
        const float D = 3.14159265f / 180, log[3] = {-7873, 100, -4138};
        float at[3] = {-7683, 100, -4154}, out = 0;                                  // 190 units off its long side (it rolls at 95 deg)
        CHECK(xr_face_log_grab(at, -85 * D, -85 * D, log, 95 * D, &out) && fabsf(out - -85 * D) < 0.01f);
        CHECK(xr_face_log_grab(at, -140 * D, -135 * D, log, 95 * D, &out));          // view 50 off: still
        CHECK(xr_face_log_grab(at, -85 * D, 90 * D, log, 95 * D, &out));             // he faces it, the head looks away
        CHECK(!xr_face_log_grab(at, 20 * D, 40 * D, log, 95 * D, &out));             // neither does
        CHECK(xr_face_log_grab(at, -25 * D, -25 * D, log, 95 * D, &out));           // 60 off: the measured edge, inside
        float far[3] = {-7373, 100, -4182}, end[3] = {-7850, 100, -3700};
        CHECK(!xr_face_log_grab(far, -85 * D, -85 * D, log, 95 * D, &out));
        CHECK(!xr_face_log_grab(end, -175 * D, -175 * D, log, 95 * D, &out));        // at its end
    }
    {   // the slow follow while he stands
        float held = 0; bool turning = false;
        CHECK(xr_face_idle_may(true, 0, 0x24));      // nothing offered: he may turn
        CHECK(!xr_face_idle_may(true, 1, 0x24));     // a prompt is offered: he waits
        CHECK(!xr_face_idle_may(true, 0, 0x22));   // "Move" at a log
        CHECK(!xr_face_idle_may(false, 0, 0x24));    // not standing
        CHECK(!xr_face_idle_follow(0.7f, 0.1f, 0.7854f, 0.0f, &held, &turning));      // 40 degrees, default 45: stays
        CHECK(xr_face_idle_follow(0.9f, 0.014f, 0.7854f, 0.0f, &held, &turning));     // past 45: at once
        CHECK(xr_face_idle_follow(0.3f, 0.014f, 0.7854f, 0.0f, &held, &turning));     // and all the way round
        CHECK(!xr_face_idle_follow(0.01f, 0.014f, 0.7854f, 0.0f, &held, &turning));
        CHECK(!xr_face_idle_follow(0.6f, 0.2f, 0.4363f, 0.33f, &held, &turning));     // 25 degrees, a third of a second: not yet
        CHECK(!xr_face_idle_follow(0.2f, 0.2f, 0.4363f, 0.33f, &held, &turning));     // back inside: the count starts over
        CHECK(!xr_face_idle_follow(0.6f, 0.2f, 0.4363f, 0.33f, &held, &turning));
        CHECK(xr_face_idle_follow(0.6f, 0.2f, 0.4363f, 0.33f, &held, &turning));
    }
    printf(bad ? "test_fp_face: %d FAILED\n" : "test_fp_face: ok\n", bad);
    return bad != 0;
}
