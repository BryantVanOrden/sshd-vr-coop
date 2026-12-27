// The knock-down eye (runtime/xr/xr_knockdown.h): never low, no step over XR_KNOCK_STEP over his place, back on the head afterwards.
#include <stdio.h>
#include <string.h>
#include "../../runtime/xr/xr_knockdown.h"
#include "../../runtime/xr/xr_eyeheight.h"
static int n, bad;
#define CHECK(x) do { n++; if (!(x)) bad++, printf("FAIL line %d: %s\n", __LINE__, #x); } while (0)
int main(void) {
    XrKnock k = {0};
    float stand[3] = {0, 150, 0}, lie[3] = {3, 14, 54}, e[3], last[3];
    memcpy(e, stand, sizeof e);
    CHECK(!xr_knock_step(&k, e, false, 0));
    CHECK(e[1] == 150);
    memcpy(last, stand, sizeof last);
    float low = 1e9f, step = 0;
    for (int f = 0; f < 200; f++) {
        bool down = f < 110;
        memcpy(e, f < 100 ? lie : stand, sizeof e);
        xr_knock_step(&k, e, down, 0);
        float s = sqrtf((e[0] - last[0]) * (e[0] - last[0]) + (e[1] - last[1]) * (e[1] - last[1]) + (e[2] - last[2]) * (e[2] - last[2]));
        if (s > step) step = s;
        if (e[1] < low) low = e[1];
        memcpy(last, e, sizeof last);
    }
    CHECK(low >= XR_KNOCK_FLOOR - 0.01f);
    CHECK(low < XR_KNOCK_FLOOR + 3);
    CHECK(step <= XR_KNOCK_STEP * 1.75f);   // (three axes at the limit at once)
    CHECK(!k.on);
    CHECK(e[1] == 150);
    XrKnock s = {0};   // lying on a slope: the ground under the eye 30 over his feet
    memcpy(e, stand, sizeof e), xr_knock_step(&s, e, false, 0);
    for (int f = 0; f < 100; f++) memcpy(e, lie, sizeof e), xr_knock_step(&s, e, true, 30);
    CHECK(e[1] >= XR_KNOCK_FLOOR + 30 && e[1] < XR_KNOCK_FLOOR + 33);
    // standing at 150 the eye never saw a sample; the get-up's last samples (still bent) must not become his standing height
    XrEyeHeight eh; xr_eh_reset(&eh);
    uint64_t at = 0;
    for (int i = 0; i < 60; i++) { bool stale = xr_knock_stale(&at, 1000 + 25 * i, true); CHECK(!stale); xr_eh_step(&eh, true, 130.0f, false, false, false, 0x37, 0.025f); }
    for (int i = 0; i < 80; i++) {   // on his feet: the last sample is still "fresh" for 0.3 s
        bool fresh = i < 12 && !xr_knock_stale(&at, 2475 + 25 * (i + 1), false);
        xr_eh_step(&eh, fresh, 130.0f, true, false, false, 0, 0.025f);
    }
    CHECK(fabsf(eh.y - 150.0f) < 0.5f); CHECK(fabsf(eh.stand - 150.0f) < 0.01f);
    CHECK(!xr_knock_stale(&at, 9000, false));
    printf("test_xr_knockdown: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
