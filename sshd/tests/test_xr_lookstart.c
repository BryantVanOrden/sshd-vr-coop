// xr_lookstart.h: the heading is given at the start of dowsing / looking, and only there.
#include <stdio.h>
#include "../../runtime/xr/xr_lookstart.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) failed++, printf("FAIL line %d: %s\n", __LINE__, #x); } while (0)

int main(void) {
    CHECK(xr_look_action(0x68) && xr_look_action(0x56));
    CHECK(!xr_look_action(0x45) && !xr_look_action(0x46) && !xr_look_action(0x5f) && !xr_look_action(0x69) && !xr_look_action(0));
    XrLookStart s = {0};
    CHECK(xr_look_start(&s, 0, true));   // (the very first call, even at present 0)
    CHECK(xr_look_start(&s, 1, true) && xr_look_start(&s, 2, true));
    for (uint64_t t = 3; t < 500; t++) CHECK(!xr_look_start(&s, t, true));   // the stick and the hand steer it now
    CHECK(!xr_look_start(&s, 505, true));                                    // a short stall is not a new start
    CHECK(xr_look_start(&s, 600, true));                                     // dowsing again
    XrLookStart n = {0};
    CHECK(!xr_look_start(&n, 100, false));                                   // the hand aims it, or third person ...
    for (uint64_t t = 101; t < 200; t++) CHECK(!xr_look_start(&n, t, true));  // ... and it is not taken over later
    CHECK(xr_look_yaw16(0.0f) == 0 && xr_look_yaw16(1.57079633f) == 16384 && xr_look_yaw16(-1.57079633f) == -16384);
    CHECK(xr_look_yaw16(3.14159265f) == -32768 && xr_look_yaw16(4.71238898f) == -16384);   // wraps
    printf("test_xr_lookstart: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
