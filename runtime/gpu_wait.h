// The wait for a GPU submission, as pure logic (no Vulkan types: sshd/tests/test_gpu_wait.c runs it against a fake GPU).
// From the sister Breath of the Wild project: the old wait gave up after one 10 s timeout and treated it as a lost device, which froze the game for good
// when the GPU was only slow, and a driver did not always wake a timeline wait whose value was reached. Now: ask in short slices,
// re-read the counter after each, keep waiting while it advances, give up after `giveup_ns` with no progress at all.
#pragma once
#include <stdint.h>

typedef struct {
    // wait up to ns for the counter to reach seq: 0 reached, 1 timeout, anything else a real error (device lost)
    int (*wait)(void *ctx, uint64_t seq, uint64_t ns);
    uint64_t (*counter)(void *ctx);  // the timeline's current value
    uint64_t (*now_ns)(void *ctx);   // a monotonic clock
    void (*note)(void *ctx, uint64_t seq, uint64_t counter, uint64_t idle_s);  // optional: once a second of waiting, for the log
} GpuWaitOps;

#define GPU_WAIT_OK 0
#define GPU_WAIT_STALLED 1  // no progress for giveup_ns (giveup_ns 0: never gives up)

// Returns GPU_WAIT_OK, GPU_WAIT_STALLED, or the error the driver returned.
static inline int gpu_wait_progress(const GpuWaitOps *o, void *ctx, uint64_t seq, uint64_t slice_ns, uint64_t giveup_ns) {
    uint64_t last = 0, t_prog = o->now_ns(ctx), noted = t_prog;
    int first = 1;
    for (;;) {
        int r = o->wait(ctx, seq, slice_ns);
        if (r == 0) return GPU_WAIT_OK;
        if (r != 1) return r;
        uint64_t v = o->counter(ctx), now = o->now_ns(ctx);
        if (v >= seq) return GPU_WAIT_OK;  // (reached, but the wait was not woken: the counter says)
        if (first || v != last) last = v, t_prog = now, first = 0;
        if (o->note && now - noted >= 1000000000ull) { noted = now; o->note(ctx, seq, v, (now - t_prog) / 1000000000ull); }
        if (giveup_ns && now - t_prog >= giveup_ns) return GPU_WAIT_STALLED;
    }
}
