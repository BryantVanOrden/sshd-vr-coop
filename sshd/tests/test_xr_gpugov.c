// xr_gpugov.h: boost after 2 s above 88 %, back after 10 s below 80 %.
#include <stdio.h>
#include "../../runtime/xr/xr_gpugov.h"

static int n, bad;
#define CHECK(c) do { n++; if (!(c)) bad++, printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } while (0)

int main(void) {
    XrGpuGov g = {0};
    CHECK(!xr_gpugov_step(&g, 95, 1) && !g.boost);             // one second is not enough
    CHECK(!xr_gpugov_step(&g, 87, 1));                         // and a dip starts the two seconds over
    CHECK(!xr_gpugov_step(&g, 95, 1));
    CHECK(xr_gpugov_step(&g, 89, 1) && g.boost);
    CHECK(!xr_gpugov_step(&g, 88, 1) && g.boost);
    for (int i = 0; i < 30; i++) xr_gpugov_step(&g, 84, 1);    // between 80 and 88 it stays
    CHECK(g.boost);
    for (int i = 0; i < 9; i++) xr_gpugov_step(&g, 70, 1);
    CHECK(g.boost);
    xr_gpugov_step(&g, 80, 1);                                 // 80 is not below 80: the ten seconds start over
    for (int i = 0; i < 9; i++) xr_gpugov_step(&g, 70, 1);
    CHECK(g.boost);
    CHECK(xr_gpugov_step(&g, 70, 1) && !g.boost);
    XrGpuGov u = {0};
    CHECK(!xr_gpugov_step(&u, -1, 100) && !u.boost);           // load not known: nothing happens
    XrGpuPace p = {0};
    CHECK(!xr_gpupace_step(&p, 93, 72, 72, true, 1) && p.extra_ms == 0);       // full but the display keeps up: nothing held back
    CHECK(xr_gpupace_step(&p, 95, 72, 72, true, 1) && p.extra_ms == 0.5f);
    CHECK(xr_gpupace_step(&p, 91, 63, 72, true, 1) && p.extra_ms == 1.0f);     // the display drops frames with a full GPU
    CHECK(!xr_gpupace_step(&p, 60, 40, 72, true, 1) && p.extra_ms == 1.0f);    // it drops frames for another reason: not ours to cure
    CHECK(!xr_gpupace_step(&p, 97, 40, 72, false, 1) && p.extra_ms == 1.0f);   // a loading screen
    CHECK(!xr_gpupace_step(&p, -1, 40, 72, true, 1) && p.extra_ms == 1.0f);    // load not known
    CHECK(!xr_gpupace_step(&p, 91, 72, 72, true, 1) && p.extra_ms == 1.0f);    // between: as it is
    for (int i = 0; i < 20; i++) xr_gpupace_step(&p, 99, 50, 72, true, 1);
    CHECK(p.extra_ms == XR_GPUPACE_MAX_MS);
    CHECK(!xr_gpupace_step(&p, 80, 72, 72, true, 1));                          // room for one second only
    CHECK(xr_gpupace_step(&p, 80, 72, 72, true, 1) && p.extra_ms < XR_GPUPACE_MAX_MS);
    CHECK(p.extra_ms > 2.0f && p.extra_ms < 2.5f);                             // 80 % leaves room for 1.9 ms at once
    float at = p.extra_ms;
    xr_gpupace_step(&p, 88.5f, 72, 72, true, 1), xr_gpupace_step(&p, 88.5f, 72, 72, true, 1);
    CHECK(p.extra_ms == at - 0.25f);                                           // hardly any room: a small step
    {   // the load rises as the hold is let go (a scene that needs 86 % at 60 fps): gone within 8 s, never above 90 %
        XrGpuPace q = {XR_GPUPACE_MAX_MS, 0};
        float most = 0;
        for (int i = 0; i < 8; i++) { float l = 86.0f * (1000.0f / 60.0f) / (1000.0f / 60.0f + q.extra_ms); if (l > most) most = l; xr_gpupace_step(&q, l, 72, 72, true, 1); }
        CHECK(q.extra_ms < 0.3f && most <= 90.0f);
    }
    for (int i = 0; i < 60; i++) xr_gpupace_step(&p, 50, 72, 72, true, 1);
    CHECK(p.extra_ms == 0);
    printf("%s: test_xr_gpugov (%d checks, %d failed)\n", bad ? "FAIL" : "PASS", n, bad);
    return bad != 0;
}
