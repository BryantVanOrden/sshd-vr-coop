// xr_gamecam.h: a camera pushed close by a wall is not an item camera; the item cameras are.
#include <stdio.h>
#include "../../runtime/xr/xr_gamecam.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) failed++, printf("FAIL line %d: %s\n", __LINE__, #x); } while (0)

int main(void) {
    // back to a wall / corner / door: standing, walking, running, rolling, jumping, pushing, climbing, rope, hanging - however close the camera is
    static const uint32_t plain[] = {0x0, 0x1, 0x2, 0x3, 0x4, 0x5, 0x6, 0x7, 0x8, 0xa, 0x10, 0x14, 0x15, 0x1b, 0x1c, 0x21, 0x24, 0x29, 0x2d, 0x36, 0x43, 0x60, 0x81, 0x82};
    for (unsigned i = 0; i < sizeof plain / sizeof plain[0]; i++) CHECK(!xr_gamecam_item(plain[i], 10.0f * 10.0f, false));
    // every aim action of xr_aim.c's table, the camera at his head
    static const uint32_t aim[] = {0x26, 0x45, 0x46, 0x56, 0x59, 0x5c, 0x5e, 0x5f, 0x68, 0x69, 0x9a, 0xae};
    for (unsigned i = 0; i < sizeof aim / sizeof aim[0]; i++) {
        CHECK(xr_gamecam_item(aim[i], 10.0f * 10.0f, false));
        CHECK(!xr_gamecam_item(aim[i], 200.0f * 200.0f, false));   // the camera still (or again) behind him
        CHECK(!xr_gamecam_item(aim[i], 10.0f * 10.0f, true));      // the Fatal Blow
    }
    CHECK(xr_gamecam_item(0x68, 59.0f * 59.0f, false) && !xr_gamecam_item(0x68, 61.0f * 61.0f, false));
    printf("test_xr_gamecam: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
