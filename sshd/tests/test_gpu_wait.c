// gpu_wait_progress (runtime/gpu_wait.h) against a fake GPU: a slow GPU that keeps advancing is waited for, a missed wake-up is
// recovered from the counter, a stalled counter gives up after the limit, a real error is passed on.
#include <stdio.h>
#include <string.h>
#include "../../runtime/gpu_wait.h"

typedef struct {
    uint64_t now, counter;
    uint64_t advance_every, advance_by;  // the counter grows by advance_by each advance_every ns (0: never)
    uint64_t next_adv, stop_at;          // the counter stops growing at stop_at ns (0: never)
    uint64_t wake_miss;                  // the wait reports timeout this many times even though the value is reached
    int err_after;                       // slices before a device-lost error (0: none)
    int slices, notes;
} Fake;

static void tick(Fake *f, uint64_t ns) {
    f->now += ns;
    while (f->advance_every && f->now >= f->next_adv && (!f->stop_at || f->next_adv < f->stop_at)) f->counter += f->advance_by, f->next_adv += f->advance_every;
}
static int f_wait(void *c, uint64_t seq, uint64_t ns) {
    Fake *f = c;
    f->slices++;
    if (f->err_after && f->slices >= f->err_after) return -4;
    tick(f, ns);
    if (f->counter >= seq) { if (f->wake_miss) { f->wake_miss--; return 1; } return 0; }
    return 1;
}
static uint64_t f_counter(void *c) { return ((Fake *)c)->counter; }
static uint64_t f_now(void *c) { return ((Fake *)c)->now; }
static void f_note(void *c, uint64_t a, uint64_t b, uint64_t d) { (void)a, (void)b, (void)d; ((Fake *)c)->notes++; }
static const GpuWaitOps ops = {f_wait, f_counter, f_now, f_note};
#define MS 1000000ull
#define S 1000000000ull
static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

int main(void) {
    Fake f;
    // 1. a very slow GPU (a step every 2 s, 100 steps needed = 200 s) is waited for far past the old 10 s limit
    memset(&f, 0, sizeof f);
    f.advance_every = 2 * S, f.advance_by = 1, f.next_adv = 2 * S;
    CHECK(gpu_wait_progress(&ops, &f, 100, 8 * MS, 60 * S) == GPU_WAIT_OK);
    CHECK(f.now > 100 * S);
    CHECK(f.notes > 50);
    // 2. the counter stops after 30 s: gives up 60 s after the last step, not before
    memset(&f, 0, sizeof f);
    f.advance_every = S, f.advance_by = 1, f.next_adv = S, f.stop_at = 30 * S;
    CHECK(gpu_wait_progress(&ops, &f, 1000, 8 * MS, 60 * S) == GPU_WAIT_STALLED);
    CHECK(f.now >= 89 * S && f.now < 92 * S);
    // 3. no progress at all from the start: 60 s
    memset(&f, 0, sizeof f);
    CHECK(gpu_wait_progress(&ops, &f, 5, 8 * MS, 60 * S) == GPU_WAIT_STALLED);
    CHECK(f.now >= 60 * S && f.now < 61 * S);
    // 4. a wait that is not woken although the value is reached: the counter read finishes it in the first slice
    memset(&f, 0, sizeof f);
    f.counter = 10, f.wake_miss = 1000;
    CHECK(gpu_wait_progress(&ops, &f, 7, 8 * MS, 60 * S) == GPU_WAIT_OK);
    CHECK(f.slices == 1);
    // 5. a real error is passed on at once
    memset(&f, 0, sizeof f);
    f.err_after = 3;
    CHECK(gpu_wait_progress(&ops, &f, 5, 8 * MS, 60 * S) == -4);
    CHECK(f.slices == 3);
    // 6. giveup 0 = never: still waiting after 10 minutes of nothing (stopped by the error)
    memset(&f, 0, sizeof f);
    f.err_after = 100000;
    CHECK(gpu_wait_progress(&ops, &f, 5, 8 * MS, 0) == -4);
    CHECK(f.now > 600 * S);
    if (fails) { printf("test_gpu_wait: %d FAILED\n", fails); return 1; }
    printf("test_gpu_wait: ok\n");
    return 0;
}
