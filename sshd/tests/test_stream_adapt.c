// The bitrate rule of sshd/stream/stream_adapt.h: loss burst, recovery, floor, a configured cap under the floor, no traffic, a picture far under the cap.
#include <stdio.h>
#include "../stream/stream_adapt.h"

static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static StreamAdapt a;
static uint32_t shown, missed;
static void start(int cap) { stream_adapt_reset(&a, cap), shown = missed = 0; }
static int step(int cap, int floor, uint32_t s, uint32_t m, int actual) { shown += s, missed += m; return stream_adapt_report(&a, cap, floor, shown, missed, actual); }

int main(void) {
    const int F = STREAM_ADAPT_FLOOR_KBPS;
    // loss burst: the first report is only the baseline, then down x0.7 each bad second, to the floor and no further
    start(80000);
    CHECK(step(80000, F, 60, 30, 80000) == 0);
    CHECK(step(80000, F, 50, 10, 80000) == 56000);
    CHECK(step(80000, F, 50, 10, 56000) == 39200);
    CHECK(step(80000, F, 50, 10, 39000) == F);
    CHECK(step(80000, F, 50, 10, 30000) == 0 && a.cur_kbps == F);
    // recovery: 5 calm reports, then x1.25 every third, up to the configured cap
    int ups[8], n = 0;
    for (int i = 0; i < 30; i++) { int w = step(80000, F, 60, 0, 30000); if (w && n < 8) ups[n++] = w; if (i < 4) CHECK(w == 0); }
    CHECK(n == 5 && ups[0] == 37500 && ups[1] == 46875 && ups[4] == 80000 && a.cur_kbps == 80000);
    // between 2 % and 6 %: nothing moves, and the calm count starts again
    start(80000), step(80000, F, 60, 0, 0), step(80000, F, 50, 10, 0);
    for (int i = 0; i < 4; i++) CHECK(step(80000, F, 60, 0, 0) == 0);
    CHECK(step(80000, F, 96, 4, 0) == 0);
    for (int i = 0; i < 4; i++) CHECK(step(80000, F, 60, 0, 0) == 0);
    CHECK(step(80000, F, 60, 0, 0) == 70000);
    // the picture far under the cap: down to 1.1 x what is sent, not under the floor
    start(150000), step(150000, F, 60, 0, 0);
    CHECK(step(150000, F, 50, 10, 40000) == 44000);
    start(150000), step(150000, F, 60, 0, 0);
    CHECK(step(150000, F, 50, 10, 5000) == F);
    // a configured cap under (or at) the floor: never touched, never raised to the floor
    start(20000);
    for (int i = 0; i < 20; i++) CHECK(step(20000, F, 30, 30, 20000) == 0);
    for (int i = 0; i < 20; i++) CHECK(step(20000, F, 60, 0, 20000) == 0);
    CHECK(a.cur_kbps == 20000);
    start(F), step(F, F, 60, 0, 0);
    CHECK(step(F, F, 0, 60, 0) == 0);
    // no traffic (or a few frames): no judgement
    start(80000), step(80000, F, 60, 0, 0);
    for (int i = 0; i < 10; i++) CHECK(step(80000, F, 0, 0, 0) == 0);
    CHECK(step(80000, F, 5, 5, 1000) == 0 && a.cur_kbps == 80000);
    // the headset counts anew: a baseline again, not a burst
    CHECK(stream_adapt_report(&a, 80000, F, 3, 1, 80000) == 0 && a.cur_kbps == 80000);
    // a rate set from outside is the new cap
    start(80000), step(80000, F, 60, 0, 0), step(80000, F, 0, 60, 80000);
    stream_adapt_reset(&a, 40000);
    step(40000, F, 60, 0, 0);
    for (int i = 0; i < 20; i++) CHECK(step(40000, F, 60, 0, 40000) == 0);
    CHECK(a.cur_kbps == 40000);
    printf(fails ? "test_stream_adapt: %d FAILED\n" : "test_stream_adapt: all ok\n", fails);
    return fails != 0;
}
