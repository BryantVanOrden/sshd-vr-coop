// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <unistd.h>
#include "../../gpu_wait.h"
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "../../kernel.h"
#include "shaders.h"
#include "shader_prep.h"
#include "vk.h"
#include "scale_size.h"
#include "../../xr/xr_eye.h"
#include "../../xr/xr_view.h"
#include "../../xr/xr_hud.h"
#include "../../xr/xr_view.h"
#include "../../xr/xr_hudpanel.h"
#include "../../xr/xr_body.h"
#include "../../xr/xr_maincopy.h"
#include "../../xr/xr_fx.h"
#include "../../coop/zelda_skin.h"
#include "../renderer.h"
#include "../../settings.h"
#include "../../frame_rate.h"
#include "../output_scale.h"
#include "../rt_probe.h"
#include "../render_thread.h"

uint64_t g_draws_total;  // (closeup: runtime/quality.c cycle statistics) every draw, never reset
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_upload_bytes;
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 8
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[64];
    int npools, cur_pool;
    // Descriptor sets are kept per layout and written again by the slot's next submission (vk_alloc_set) instead of being
    // freed (vkResetDescriptorPool) and allocated one by one: the driver's allocation was 2.7 % of the game thread in
    // Skyloft on the Quest 3 (~1500 sets a frame). bins: open addressing by layout; a bin's used count is stale (0) until
    // its gen is the slot's.
    struct SetBin { VkDescriptorSetLayout layout; VkDescriptorSet *sets; uint32_t n, cap, used, gen; } *bins;
    uint32_t bin_cap, bin_n, set_gen, set_epoch;
    uint64_t sets_kept;
    bool sets_drop;  // free everything at the slot's next reuse (layouts were destroyed; also done when more than 24000 are kept)
} Sub;
static uint32_t set_layout_epoch = 1;  // bumped when descriptor set layouts are destroyed: kept sets of every slot are dropped
static int set_reuse = -1;             // LARECOMP_VK_SET_REUSE=0: allocate and reset as before
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static uint64_t stat_folded, stat_overwrite;  // (begin late: clears turned into loadOps, colour loads skipped)

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

// The wait on the GPU's timeline runs in 8 ms slices (runtime/gpu_wait.h, unit-tested): the counter is read after each, the wait goes on
// while it advances, and gives up only after 60 s with no progress at all. It used to give up at the first 10 s timeout and call that a lost
// device, which froze the game for good when the GPU was only slow; and a driver did not always wake a long timeline wait whose value was
// reached (from the sister Breath of the Wild project). LARECOMP_TL_WAIT_SLICE_MS (0: one slice = the give-up time), LARECOMP_GPU_WAIT_GIVEUP_S
// (0 = never), LARECOMP_DEVLOST_EXIT=0 keeps the process after a device loss (a debugger).
typedef struct { uint64_t seq; VkResult last; } VkWaitCtx;
static int vkw_wait(void *c, uint64_t seq, uint64_t ns) {
    VkWaitCtx *w = c;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline, .pValues = &seq};
    w->last = vkWaitSemaphores(g_vk.dev, &wi, ns);
    return w->last == VK_SUCCESS ? 0 : w->last == VK_TIMEOUT ? 1 : (int)w->last == 1 ? 5 : (int)w->last;
}
static uint64_t vkw_counter(void *c) { (void)c; return vk_completed_seq(); }
static uint64_t vkw_now(void *c) { (void)c; return SDL_GetTicksNS(); }
static void vkw_note(void *c, uint64_t seq, uint64_t counter, uint64_t idle_s) {
    (void)c;
    static uint64_t n;
    if (n++ < 20 || n % 60 == 0)
        LOG("[vk] slow GPU: submission %llu not finished (the driver's counter reads %llu, no progress for %llu s)\n", (unsigned long long)seq,
            (unsigned long long)counter, (unsigned long long)idle_s);
}

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    static int slice_ms = -1, giveup_s = -1;
    if (slice_ms < 0) {
        const char *e = getenv("LARECOMP_TL_WAIT_SLICE_MS"), *g = getenv("LARECOMP_GPU_WAIT_GIVEUP_S");
        slice_ms = e ? atoi(e) : 8;
        giveup_s = g ? atoi(g) : 60;
    }
    static const GpuWaitOps ops = {vkw_wait, vkw_counter, vkw_now, vkw_note};
    VkWaitCtx w = {seq, VK_SUCCESS};
    uint64_t t0 = SDL_GetTicksNS();
    int r = gpu_wait_progress(&ops, &w, seq, slice_ms > 0 ? (uint64_t)slice_ms * 1000000ull : 60ull * 1000000000ull,
                              giveup_s > 0 ? (uint64_t)giveup_s * 1000000000ull : 0);
    uint64_t dt = SDL_GetTicksNS() - t0;
    stat_wait_ns += dt;
    cum_wait += dt;
    wait_account(dt);
    if (r == GPU_WAIT_OK) { cq_resolve_done(seq); return; }  // (the game reads its timing counters after waiting)
    extern void vk_devlost_dump(void);
    vk_devlost_dump();
    vk_device_fault_report();
    {   // The GPU context is gone (or answered nothing for the whole give-up time) and the process used to stay up as a frozen zombie: end it, so a
        // restart is possible. LARECOMP_DEVLOST_EXIT=0 keeps the old behaviour.
        const char *e = getenv("LARECOMP_DEVLOST_EXIT");
        if (!e || atoi(e) != 0) {
            LOG("[vk] device lost (%s, submission %llu): ending the process (LARECOMP_DEVLOST_EXIT=0 keeps it)\n",
                r == GPU_WAIT_STALLED ? "no GPU progress" : "vkWaitSemaphores error", (unsigned long long)seq);
            fflush(stdout), fflush(stderr);
            _exit(3);
        }
    }
    FATAL("vkWaitSemaphores: %d (device lost)\n", r == GPU_WAIT_STALLED ? (int)VK_TIMEOUT : (int)w.last);
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// LARECOMP_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
static bool pace_slow;
static uint64_t stat_pace_over;

void vk_pace_frame(void) {
    extern void rt_present_pace(void);
    rt_present_pace();  // (runtime/hle/framepace.c: the game's swap interval, shared with metal.m)
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_PACE"); on = e && atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
    if (log) LOG("[pace] period %.2f blocked %.2f busy %.2f ms\n", p / 1e6, wt / 1e6, busy);
    int o = busy > 16.2;
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        if (set_reuse < 0) { const char *e = getenv("LARECOMP_VK_SET_REUSE"); set_reuse = !e || atoi(e) != 0; }
        if (!set_reuse || s->sets_drop || s->set_epoch != set_layout_epoch || s->sets_kept > 24000) {
            for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
            s->cur_pool = 0;
            for (uint32_t i = 0; i < s->bin_cap; i++) free(s->bins[i].sets);
            if (s->bins) memset(s->bins, 0, s->bin_cap * sizeof *s->bins);
            s->bin_n = 0, s->sets_kept = 0, s->sets_drop = false, s->set_epoch = set_layout_epoch;
        }
        s->set_gen++;  // (every kept set is free again: the submission that used it is done)
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

uint64_t renderer_present_count(void);
void vk_full_barrier(VkCommandBuffer cb) {
    // Every copy and blit is preceded by this: inside the window image's rendering none of them may be recorded (rescale_live did, and the device was lost).
    if (vk_window_rendering(cb)) {
        static int said, stop = -1;
        if (stop < 0) stop = getenv("LARECOMP_VK_ASSERT") != NULL;
        if (stop) FATAL("[vk] a copy or barrier inside the window image's rendering");
        if (!said++) LOG("[vk] a copy or barrier inside the window image's rendering (present %llu): wrap it in vk_frame_suspend / vk_frame_resume\n", (unsigned long long)renderer_present_count());
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
static char gp_label[512][112];
static uint32_t gp_draws[512];
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= 511) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 512};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, 512);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    uint64_t t[512];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
// frame generation (device.c vk_frame_end): the next vk_submit_extra also waits for / signals these (a second window image is presented)
static VkSemaphore g_more_wait, g_more_signal;
void vk_submit_more(VkSemaphore wait, VkSemaphore signal) { g_more_wait = wait, g_more_signal = signal; }

void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[3] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_more_signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                    .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT},
                                   {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_more_wait,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    uint32_t nsig = 1, nwait = 0;
    if (signal) sig[nsig++] = sig[1];
    if (g_more_signal) sig[nsig++] = sig[2];
    if (wait) wt[nwait++] = wt[0];
    if (g_more_wait) wt[nwait++] = wt[1];
    g_more_wait = g_more_signal = VK_NULL_HANDLE;
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = nsig, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = nwait, .pWaitSemaphoreInfos = wt};
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    pthread_mutex_unlock(&seq_lock);
    cur_sub = (cur_sub + 1) % SUBS;
    stat_flushes++;
    cum_submits++;
    ring_retire();
    vk_collect_dead();
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
}

static struct SetBin *set_bin(Sub *s, VkDescriptorSetLayout layout) {
    if (s->bin_n * 2 >= s->bin_cap) {  // grow (rehash)
        uint32_t cap = s->bin_cap ? s->bin_cap * 2 : 1024;
        struct SetBin *nb = calloc(cap, sizeof *nb);
        for (uint32_t i = 0; i < s->bin_cap; i++) {
            if (!s->bins[i].layout) continue;
            uint32_t k = (uint32_t)(((uint64_t)(uintptr_t)s->bins[i].layout * 0x9E3779B97F4A7C15ull) >> 40) & (cap - 1);
            while (nb[k].layout) k = (k + 1) & (cap - 1);
            nb[k] = s->bins[i];
        }
        free(s->bins);
        s->bins = nb, s->bin_cap = cap;
    }
    uint32_t k = (uint32_t)(((uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull) >> 40) & (s->bin_cap - 1);
    while (s->bins[k].layout && s->bins[k].layout != layout) k = (k + 1) & (s->bin_cap - 1);
    if (!s->bins[k].layout) { s->bins[k].layout = layout; s->bin_n++; }
    return &s->bins[k];
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    struct SetBin *bin = NULL;
    if (set_reuse < 0) { const char *e = getenv("LARECOMP_VK_SET_REUSE"); set_reuse = !e || atoi(e) != 0; }
    if (set_reuse > 0) {
        if (s->set_epoch != set_layout_epoch) {
            // Layouts were destroyed while this slot records: a new layout may get an old one's handle, so the kept
            // sets are forgotten now (they stay allocated: recorded commands may use them) and freed at the next reuse.
            for (uint32_t i = 0; i < s->bin_cap; i++) free(s->bins[i].sets);
            if (s->bins) memset(s->bins, 0, s->bin_cap * sizeof *s->bins);
            s->bin_n = 0, s->sets_drop = true, s->set_epoch = set_layout_epoch;
        }
        bin = set_bin(s, layout);
        if (bin->gen != s->set_gen) bin->gen = s->set_gen, bin->used = 0;
        if (bin->used < bin->n) return bin->sets[bin->used++];
    }
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 64) FATAL("descriptor pools exhausted (64 pools)\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 6, .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            if (bin) {
                if (bin->n == bin->cap) { bin->cap = bin->cap ? bin->cap * 2 : 8; bin->sets = realloc(bin->sets, bin->cap * sizeof *bin->sets); }
                bin->sets[bin->n++] = set;
                bin->used = bin->n;
                s->sets_kept++;
            }
            return set;
        }
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed.
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

// (Quest SpaceWarp, exec_motion.inc) the frame's recorded draws point into the ring until the motion vector pass at present: chunks last used at or after this
// submission number are not reused (~0: nothing held)
static uint64_t ring_hold = ~0ull;
#ifdef SKY_XR
struct MoCap;
static struct MoCap *mo_cap;      // set while draw_inner builds a recorded draw's vertex set: stage_set notes every buffer binding in it
static void *mo_last_ptr;         // the CPU address of the span ubo_span last returned
static float mo_vp[6];            // the last viewport the game's draws set (x, y, w, h, near, far; before the y flip)
static void mo_cap_add(uint32_t binding, VkDescriptorType type, VkDescriptorBufferInfo bi);
static void mo_cap_image(uint32_t binding, VkDescriptorType type, VkDescriptorImageInfo ii);
static void mo_note_cam(const float *cbmv, const float *cb3, uint64_t size);
static int mo_cbmv_kind;
#endif

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult vr = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    if (vr != VK_SUCCESS) {
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    }
    c->ptr = info.pMappedData;
    c->size = size;
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

void vk_ring_stats(int *n, uint64_t *bytes, int *busy) {  // (chunks are never freed: n is the high-water mark)
    uint64_t done = vk_completed_seq(), b = 0;
    int k = 0;
    for (int i = 0; i < nchunks; i++) b += chunks[i].size, k += chunks[i].seq > done;
    *n = nchunks, *bytes = b, *busy = k;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].seq < ring_hold && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_TAB];
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) return gcopy[slot].span;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// Settings > Video > Shader compilation (shader_compile_mode): wait builds everything inline before drawing; async
// queues builds here and skips draws until they're ready; hybrid (draw_must_wait) skips only draws that are redrawn
// every frame, because a skipped shadow-map update or compute result can be reused for many frames.
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

static void *worker(void *a) {
    (void)a;
    vk_fp_thread("vk-compile");  // (made from a game thread: its FPCR - fp_host.c)
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j = jobs_head;
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}

static bool sync_shaders(void) { return shader_compile_mode() == SHADERS_WAIT; }

// Whether a draw into `target` (NULL: compute) waits for its shaders and pipeline. Under hybrid, a landscape target
// (the scene, its half/quarter-res effect buffers, the window image) is redrawn every frame, so its draws are skipped
// while they build; square or portrait ones (shadow maps, cube faces, atlases) may be drawn once and reused.
// ponytail: aspect-ratio heuristic; track which targets get read before they're redrawn if a skipped draw sticks.
static bool draw_must_wait(NvnTexture *target) {
    int m = shader_compile_mode();
    return m == SHADERS_WAIT || (m == SHADERS_HYBRID && !(target && target->width > target->height));
}

// A waiting draw whose build was already queued by a skippable one: block until a worker finishes it
// ... but never for long (shaderprep): the frame's waits share a budget (LARECOMP_SHADER_WAIT_BUDGET_MS, default 100, 0 =
// unbounded, as the wait compile mode always is); once it is spent the draw is skipped while its shader builds, as the
// scene draws always were (the sister project's shader_wait_budget_ms). Callers check the state afterwards and skip a draw that is not ready.
static uint64_t wait_frame_ns;  // spent in this frame (reset at present: vk_prof_frame)
static void wait_built(_Atomic int *state) {
    if (atomic_load(state) != 0) return;
    static long budget_ms = -1;
    if (budget_ms < 0) { const char *e = getenv("LARECOMP_SHADER_WAIT_BUDGET_MS"); budget_ms = e && *e ? atol(e) : 100; }
    uint64_t lim = budget_ms > 0 && shader_compile_mode() != SHADERS_WAIT ? (uint64_t)budget_ms * 1000000ull : 0;
    uint64_t t0 = SDL_GetTicksNS(), now = t0;
    bool cut = false;
    while (atomic_load(state) == 0) {
        if (lim && wait_frame_ns + (now - t0) >= lim) { cut = true; break; }
        SDL_DelayNS(50000);
        now = SDL_GetTicksNS();
    }
    wait_frame_ns += now - t0;
    shader_prep_stat_add(SPS_WAITS, 1);
    shader_prep_stat_add(SPS_WAIT_NS, now - t0);
    if (cut) { shader_prep_stat_add(SPS_CUTS, 1); shader_prep_stat_add(SPS_CUT_NS, now - t0); }
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    vk_fp_thread("vk-translate");  // (made from a game thread: its FPCR - fp_host.c)
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; pthread_create(&t, NULL, translator, NULL); }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) {
        started = true;
        // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
        int n = SDL_GetNumLogicalCPUCores() - 4;
        if (n < 4) n = 4;
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
    }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    float alpha_ref;
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart, depth_clamp;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    wait_frame_ns = 0;
    shader_prep_frame();
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0);
    stat_feedback_copies = stat_upload_bytes = 0;
    {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", clears folded %llu, loads skipped %llu", (unsigned long long)stat_folded, (unsigned long long)stat_overwrite);
        stat_folded = stat_overwrite = 0;
    }
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            {
                extern uint64_t prof_vc_conflicts, prof_vc_snapshots, prof_vc_stale;
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " | staged: %llu refreshed, %llu ranges written between lists (copied), %llu STALE", (unsigned long long)prof_vc_snapshots,
                         (unsigned long long)prof_vc_conflicts, (unsigned long long)prof_vc_stale);
                prof_vc_conflicts = prof_vc_snapshots = 0;
                extern uint64_t prof_dsc_hits, prof_dsc_new;
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " | sets: %llu written, %llu shared", (unsigned long long)prof_dsc_new, (unsigned long long)prof_dsc_hits);
                prof_dsc_hits = prof_dsc_new = 0;
            }
            {
                extern uint64_t vk_vcache_bytes(void);
                static uint64_t last[8];
                uint64_t w[8];
                plat_write_track_stats(w);
                n = strlen(stats_text);
                if (w[5]) snprintf(stats_text + n, sizeof stats_text - n, " | vcache holds %.1f MB | write track: %llu faults (%llu retried), %llu protects (%llu refused), %llu hot reports, %llu queries, %llu pages opened for file reads",
                                   vk_vcache_bytes() / 1048576.0, (unsigned long long)(w[0] - last[0]), (unsigned long long)(w[4] - last[4]), (unsigned long long)(w[1] - last[1]),
                                   (unsigned long long)(w[6] - last[6]), (unsigned long long)(w[2] - last[2]), (unsigned long long)(w[3] - last[3]), (unsigned long long)(w[7] - last[7]));
                memcpy(last, w, sizeof last);
            }
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.color_state[1] = VK_LOGIC_OP_COPY;
    st.color_state[2] = 8;  // alpha test ALWAYS
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static uint32_t pass_view_mask;  // multiview (LARECOMP_SSHD_MV=1): 3 when every attachment of the pass is a 2-layer scene target
static int debug_pass_no;
// multiview pass inventory + scene-target promotion (defined after the program code, below)
static void inv_pass_begin(void);
static void inv_pass_end(void);
static void inv_ev(const char *fmt, ...);
static bool inv_active(void);

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

static bool ct_on(void);
static uint32_t ct_pass_draws;  // (LARECOMP_COPY_TRACE: draws in the open pass)
// ---- a pass is begun late (at its first draw, or at its end): a clear that comes before any draw and covers the whole pass becomes the attachment's loadOp
// (the tiler then neither loads the old contents from memory nor draws the clear). Same pixels: vkCmdClearAttachments over the whole render area writes
// what loadOp CLEAR writes. LARECOMP_VK_CLEAR_FOLD=0: begun at once, clears recorded as before.
static struct {
    bool on;  // begun as far as exec.c is concerned (in_pass), vkCmdBeginRendering not recorded yet
    VkRenderingInfo ri;
    VkRenderingAttachmentInfo ca[8], da, sa;
} late;
// (test) LARECOMP_VK_LATE_CYCLE=<n>: both changes on only in every other block of n frames (counted from the autoloaded stage), so pictures with
// and without them come from one run and one world state
static bool late_cycle_off(void) {
    static int n = -1;
    if (n < 0) { const char *e = getenv("LARECOMP_VK_LATE_CYCLE"); n = e ? atoi(e) : 0; }
    if (!n) return false;
    extern bool autoload_script_frame(uint64_t *frame);
    uint64_t f = renderer_present_count();
    autoload_script_frame(&f);
    return !((f / (uint64_t)n) & 1);
}
static void pass_commit(void) {
    if (!late.on) return;
    late.on = false;
    VkExtent2D area = vk_begin_rendering(vk_cmd(), &late.ri, "game pass");
    pass_w = area.width, pass_h = area.height;
}
static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    if (ct_on()) LOG("[ct] pass end (line %d, %u draws)\n", line, ct_pass_draws);
    pass_commit();  // (a pass of clears alone still happens)
    vkCmdEndRendering(vk_cmd());
    in_pass = false;
    inv_pass_end();
    if (g_debug_frame && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(st.rt.color[0]->backend, path);
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

// multiview: 3 when EVERY attachment of the current render target is a 2-layer scene target (textures.c vk_make_stereo), else 0.
// nstereo: how many attachments are 2-layer (a mixed pass, 0 < nstereo, mask 0, draws the left layer only)
static uint32_t rt_mv_mask(int *nstereo) {
    int n = 0, ns = 0;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        n++;
        ns += t->backend && ((TexBackend *)t->backend)->stereo;
    }
    if (st.rt.depth) {
        n++;
        ns += st.rt.depth->backend && ((TexBackend *)st.rt.depth->backend)->stereo;
    }
    if (nstereo) *nstereo = ns;
    return n && n == ns ? 3 : 0;
}
// LARECOMP_SSHD_MV_DBG (bisecting): bit 1 no per-eye camera block, bit 2 no array sampling, bit 4 raw camera rows in CBMV (no eye transform).
// LARECOMP_SSHD_MV_DBG_CYCLE=<present frame>: from there every 200 presents the next of the values 3 2 6 1 0 (with LARECOMP_SCREENSHOT_EVERY=200)
static int mv_dbg(void) {
    static int v = -2;
    static long cyc = -2;
    if (v == -2) { v = getenv("LARECOMP_SSHD_MV_DBG") ? atoi(getenv("LARECOMP_SSHD_MV_DBG")) : 0; cyc = getenv("LARECOMP_SSHD_MV_DBG_CYCLE") ? atol(getenv("LARECOMP_SSHD_MV_DBG_CYCLE")) : -1; }
    {   // LARECOMP_SSHD_MV_DBG_FILE=<path>: a file holding the value, re-read every 30 presents (change it live: adb push)
        static const char *path = (const char *)1;
        static int fv = -1;
        static uint64_t last;
        if (path == (const char *)1) path = getenv("LARECOMP_SSHD_MV_DBG_FILE");
        uint64_t now = renderer_present_count();
        if (path && now >= last + 30) {
            last = now;
            FILE *f = fopen(path, "r");
            if (f) { int x; if (fscanf(f, "%d", &x) == 1) { if (x != fv) LOG("[mv] debug value now %d (present %llu)\n", x, (unsigned long long)now); fv = x; } fclose(f); }
        }
        if (fv >= 0) return fv;
    }
    if (cyc >= 0 && (long)renderer_present_count() >= cyc) {
        static const int tab[6] = {3, 2, 10, 16, 8, 1};
        long k = ((long)renderer_present_count() - cyc) / 200;
        return tab[k % 6];
    }
    return v;
}
static bool mv_frame_bad;      // this frame has something the right eye cannot show right (vk_mv_clean)
static void mv_bad(const char *why);

static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    st.rt_dirty = false;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);  // passes, copies and dispatches see each other's results
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    // multiview: viewMask 3 only when EVERY attachment is a 2-layer scene target (textures.c vk_make_stereo); a mixed pass
    // draws layer 0 only, through single-layer views, and keeps viewMask 0
    pass_view_mask = 0;
    vk_mv_attach = false;
    if (g_vk.multiview) {
        int ns = 0;
        if (rt_mv_mask(&ns)) pass_view_mask = 3, vk_mv_attach = true;
        else if (ns && g_mv_stereo) mv_bad("mixed pass (some attachments 2-layer, some not)");
    }
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    pass_w = minw; pass_h = minh;
    vk_mv_attach = false;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .viewMask = pass_view_mask, .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    static int fold = -1;
    if (fold < 0) { const char *e = getenv("LARECOMP_VK_CLEAR_FOLD"); fold = !e || atoi(e) != 0; }
    VkExtent2D area = {minw, minh};
    if (fold && !late_cycle_off()) {
        late.on = true;
        late.ri = ri;
        memcpy(late.ca, ca, sizeof late.ca);
        late.da = da, late.sa = sa;
        late.ri.pColorAttachments = late.ca;
        late.ri.pDepthAttachment = has_d ? &late.da : NULL;
        late.ri.pStencilAttachment = has_s ? &late.sa : NULL;
    } else area = vk_begin_rendering(cb, &ri, "game pass");
    ct_pass_draws = 0;
    if (ct_on()) {
        LOG("[ct] pass begin %ux%u mask %u:", minw, minh, pass_view_mask);
        for (uint32_t i = 0; i < pass_ncolor; i++)
            if (pass_color[i] != VK_FORMAT_UNDEFINED) LOG(" c%u=%p/%#x load %d", i, (void *)st.rt.color[i], st.rt.color[i]->format, (int)ca[i].loadOp);
        if (has_d || has_s) LOG(" d=%p/%#x", (void *)st.rt.depth, st.rt.depth->format);
        LOG("\n");
    }
    pass_w = area.width, pass_h = area.height;
    inv_pass_begin();
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    if (*w) *w = (int)vk_scaled_size((uint32_t)*w, pass_sx), *h = (int)vk_scaled_size((uint32_t)*h, pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    vkCmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
#ifdef SKY_XR
    mo_vp[0] = x, mo_vp[1] = y, mo_vp[2] = w, mo_vp[3] = h, mo_vp[4] = zn, mo_vp[5] = zf;
#endif
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    vkCmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples); MIX(pass_view_mask);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil, .viewMask = pass_view_mask};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (late.on && !rect.offset.x && !rect.offset.y && rect.extent.width == pass_w && rect.extent.height == pass_h) {   // nothing drawn yet, whole pass
            if (index >= 0) { late.ca[index].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; memcpy(late.ca[index].clearValue.color.float32, color, 16); stat_folded++; }
            if (dsa & VK_IMAGE_ASPECT_DEPTH_BIT) { late.da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; late.da.clearValue.depthStencil = (VkClearDepthStencilValue){dval, sval}; stat_folded++; }
            if (dsa & VK_IMAGE_ASPECT_STENCIL_BIT) { late.sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; late.sa.clearValue.depthStencil = (VkClearDepthStencilValue){dval, sval}; stat_folded++; }
            if (ct_on()) LOG("[ct] clear folded into loadOp (color %d, ds aspects %#x)\n", index, dsa);
            return;
        }
        pass_commit();
        if (n) vkCmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    pass_commit();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    // Dynamic uniform buffers (make_layout): the descriptor holds buffer + range, the offset is given when the set is
    // bound, so draws whose sets differ only in where their constants sit in the upload ring share one set (stage_set).
    bool dyn;
    uint8_t ndyn[2], dyn_bind[2][32];  // per set: its uniform buffer bindings, ascending (the order of the offsets)
    bool vs_uses_vid;
    bool inline_build;  // first wanted by a draw that waits (draw_must_wait): translate and compile right away
    uint64_t vh, fh;    // hashes of the two stages' code (shader_prep.h; 0: unknown)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    uint8_t keep;       // (vk_exec_reset) a pipeline built from it is still building: it is not freed
    uint8_t prepared;   // (owned by the prepared table: found by shader content, shared by several prog_tab slots, kept across reboots)
} Prog;

// LARECOMP_VK_DYN_UBO=0 / 1: draw programs' uniform buffers as plain / dynamic descriptors (default: dynamic on Android,
// plain elsewhere - not tried on a desktop driver yet). A program with more of them than the device's
// maxDescriptorSetUniformBuffersDynamic (Quest 3: 32) keeps plain ones.
static bool dyn_ubo_on(void) {
    static _Atomic int v = -1;
    int on = atomic_load(&v);
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_DYN_UBO");
#ifdef __ANDROID__
        on = !e || atoi(e) != 0;
#else
        on = e && atoi(e) != 0;
#endif
        atomic_store(&v, on);
    }
    return on;
}

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    VkBindingInfo lb[MAX_BIND];
    memcpy(lb, p->binds, sizeof lb);
    if (nsets == 2 && dyn_ubo_on()) {
        uint32_t nubo = 0;
        bool ok = true;
        for (int i = 0; i < p->nbinds; i++)
            if (p->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) { nubo++; ok &= p->binds[i].binding < 32 && p->binds[i].set < 2; }
        if (ok && nubo && nubo <= 64 && nubo <= g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic) {
            p->dyn = true;
            for (int i = 0; i < p->nbinds; i++) {
                if (p->binds[i].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
                lb[i].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                uint32_t st_ = p->binds[i].set;
                int k = p->ndyn[st_]++;
                while (k > 0 && p->dyn_bind[st_][k - 1] > p->binds[i].binding) { p->dyn_bind[st_][k] = p->dyn_bind[st_][k - 1]; k--; }
                p->dyn_bind[st_][k] = (uint8_t)p->binds[i].binding;
            }
        }
    }
    p->set_layout[0] = vk_set_layout(lb, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(lb, p->nbinds, 1, s1);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

static void compile_program(void *arg) {
    Prog *p = arg;
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(p->fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
    if (!sv || !sf) { free(sv); free(sf); atomic_store(&p->state, 2); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&p->state, p->vs && p->fs ? 1 : 2);
}

static void translate_program(void *arg) {
    Prog *p = arg;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    pthread_mutex_lock(&translate_lock);
    uint64_t tr_t0 = plat_now_ns();
    p->vi = maxwell_translate((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = maxwell_translate((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey);
    }
    vk_shader_build_add(plat_now_ns() - tr_t0);
    pthread_mutex_unlock(&translate_lock);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        atomic_store(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        atomic_store(&p->state, 2);
        return;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    if (p->inline_build) compile_program(p);
    else run_job(compile_program, p);
}

// ---- prepared programs and pipelines (shaderprep; exec_prep.inc builds them ahead of the game's own first use)
// A prepared program is found by the content of its shaders + the same key fields get_program hashes (never by code
// address: the game loads its shaders somewhere else every run). Looked up on a program table miss only.
static uint64_t prog_ckey(uint64_t vh, uint64_t fh, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = i ? fh : vh; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    h ^= fkey->alpha_func; h *= 0x100000001B3ull;
    h ^= fkey->dual_source; h *= 0x100000001B3ull;
    for (int i = 0; i < 4; i++) { h ^= (fkey->mv_tex >> (i * 8)) & 0xFF; h *= 0x100000001B3ull; }
    h ^= fkey->multiview; h *= 0x100000001B3ull;
    return h ? h : 1;
}
#define PREP_TAB 16384
static struct { uint64_t key; void *p; } prep_progs[PREP_TAB], prep_pipes[PREP_TAB];  // (a Prog, a Pipe)
static pthread_mutex_t prep_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int prep_count;  // entries in prep_progs (0: nothing prepared: no lookups)
static void *prep_find(typeof(prep_progs) tab, uint64_t key) {
    void *r = NULL;
    pthread_mutex_lock(&prep_lock);
    for (uint32_t i = (uint32_t)(key ^ (key >> 29)) & (PREP_TAB - 1); tab[i].key; i = (i + 1) & (PREP_TAB - 1))
        if (tab[i].key == key) { r = tab[i].p; break; }
    pthread_mutex_unlock(&prep_lock);
    return r;
}
static bool prep_add(typeof(prep_progs) tab, uint64_t key, void *p) {  // false: full
    bool ok = true;
    pthread_mutex_lock(&prep_lock);
    uint32_t i = (uint32_t)(key ^ (key >> 29)) & (PREP_TAB - 1), n = 0;
    while (tab[i].key && tab[i].key != key && n++ < PREP_TAB) i = (i + 1) & (PREP_TAB - 1);
    if (n >= PREP_TAB) ok = false;
    else tab[i].key = key, tab[i].p = p;
    pthread_mutex_unlock(&prep_lock);
    return ok;
}
static uint64_t fs_hash_epoch = 1;  // (fs_code_hash: bumped by a reboot)
static uint64_t hash_words(uint64_t h, const void *p, size_t n);
static uint64_t stage_code_hash(const NvnShaderStage *s) {  // (the code up to its constants: all the translator reads)
    return s->code_addr && s->const_offset ? shader_code_hash((const uint8_t *)(uintptr_t)s->code_addr, s->const_offset) : 0;
}
static void shader_prep_start(void);

#define PROG_TAB 16384  // (was 4096; a full table is now survived: see get_program)
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];

static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey, bool wait) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    // (the same fields as ever, 8 bytes a step instead of one: this runs up to three times a draw and was ~1.6 % of the
    // game thread in Skyloft on the Quest 3; the value only names a slot of prog_tab)
    struct { uint64_t code[2]; uint8_t rt_kind[8]; uint32_t mv_tex; uint8_t alpha_func, dual_source, multiview, pad; } fk = {
        .code = {np->stages[0].code_addr, np->stages[1].code_addr}, .mv_tex = fkey->mv_tex, .alpha_func = (uint8_t)fkey->alpha_func,
        .dual_source = (uint8_t)fkey->dual_source, .multiview = (uint8_t)fkey->multiview};
    memcpy(fk.rt_kind, fkey->rt_kind, 8);
    uint64_t h = hash_words(hash_words(0xcbf29ce484222325ull, &fk, sizeof fk), vkey, sizeof *vkey);
    if (!h) h = 1;
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    uint32_t probes = 0;
    while (prog_tab[slot].key && prog_tab[slot].key != h && probes < PROG_TAB) slot = (slot + 1) & (PROG_TAB - 1), probes++;
    bool tab_full = probes >= PROG_TAB;  // (no free slot: the program is built but not remembered - logged once)
    if (tab_full) { static bool told; if (!told) { told = true; LOG("[shader] program table full (%d): programs are rebuilt on every use\n", PROG_TAB); } }
    else if (prog_tab[slot].key) return prog_tab[slot].prog;
    shader_prep_start();  // (once: the key log and the prewarm)
    uint64_t vh = stage_code_hash(&np->stages[0]), fh = stage_code_hash(&np->stages[1]);
    if (vh && fh && atomic_load(&prep_count)) {
        Prog *pre = prep_find(prep_progs, prog_ckey(vh, fh, vkey, fkey));
        if (pre) {
            if (!tab_full) { prog_tab[slot].key = h; prog_tab[slot].prog = pre; }
            shader_prep_stat_add(SPS_PROG_HIT, 1);
            return pre;
        }
    }
    shader_prep_stat_add(SPS_PROG_NEW, 1);
    Prog *p = calloc(1, sizeof *p);
    p->vh = vh, p->fh = fh;
    if (!tab_full) { prog_tab[slot].key = h; prog_tab[slot].prog = p; }
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    p->inline_build = wait;
    if (wait) translate_program(p);
    else run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return g_vk.has_dual_src_blend ? VK_BLEND_FACTOR_SRC1_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
    case 0x11: return g_vk.has_dual_src_blend ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x12: return g_vk.has_dual_src_blend ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x13: return g_vk.has_dual_src_blend ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples, view_mask;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill, depth_clamp, logic_op, or_max;
    uint32_t write_mask[8];
} PipeKey;

typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; uint64_t retry_ns; uint8_t oom; uint8_t prepared; } Pipe;  // state: 0 building, 1 ready, 2 failed
#define PIPE_TAB 32768  // (was 8192; a full table is survived: see the draw path)
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
// Long inputs (the ~700-byte PipeKey of every draw) go through four independent lanes: the single multiply chain was
// 1.3 % of the game thread in Skyloft on the Quest 3.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    if (n >= 64) {
        uint64_t a0 = h, a1 = h ^ 0xC2B2AE3D27D4EB4Full, a2 = h ^ 0x165667B19E3779F9ull, a3 = h ^ 0x27D4EB2F165667C5ull;
        for (; n >= 32; n -= 32, b += 32) {
            uint64_t w[4];
            memcpy(w, b, 32);
            a0 = (a0 ^ w[0]) * 0x9E3779B97F4A7C15ull; a0 ^= a0 >> 29;
            a1 = (a1 ^ w[1]) * 0x9E3779B97F4A7C15ull; a1 ^= a1 >> 29;
            a2 = (a2 ^ w[2]) * 0x9E3779B97F4A7C15ull; a2 ^= a2 >> 29;
            a3 = (a3 ^ w[3]) * 0x9E3779B97F4A7C15ull; a3 ^= a3 >> 29;
        }
        h = a0;
        h = (h ^ a1) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
        h = (h ^ a2) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
        h = (h ^ a3) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    }
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .depthClampEnable = k->depth_clamp && g_vk.has_depth_clamp,
                                                 .polygonMode = (k->poly_fill || !g_vk.has_fill_mode_non_solid) ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
        if ((k->or_max >> i) & 1) {  // logic op OR without the logicOp feature: max blending (see the key below)
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = cba[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba[i].srcAlphaBlendFactor = cba[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba[i].colorBlendOp = cba[i].alphaBlendOp = VK_BLEND_OP_MAX;
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .logicOpEnable = k->logic_op != VK_LOGIC_OP_COPY,
                                              .logicOp = (VkLogicOp)k->logic_op,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil, .viewMask = k->view_mask};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = k->prog->layout};
    uint64_t pipe_t0 = plat_now_ns();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pp->pipe);
    vk_shader_build_add(plat_now_ns() - pipe_t0);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) {  // not permanent: tried again at a use after 5 s
            pp->oom = 1;
            pp->retry_ns = SDL_GetTicksNS() + 5000000000ull;
        }
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

#include "exec_prep.inc"

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static VkImageView feedback_view_arr[4];  // (multiview) both layers of the snapshot of a 2-layer attachment, else NULL
static int nfeedback;
static uint64_t g_cur_fs_hash;
static bool g_screen_quad;   // this draw covers the picture and samples the same eye's picture: its own matrices, no eye transform (dof_skip)
// A haze layer of a story scene (Ghirahim's talk, stage F403). It is built for the flat game's 16:9 framing of that room, and in a VR eye
// picture wider than that it was a lighter rectangle over the middle with straight edges (widening its viewport did not move them). Left
// out in stereo, like the background blur; the flat picture is not touched. LARECOMP_SSHD_HAZE=1 draws it.
static bool haze_skip(uint64_t fs_hash) {
    extern bool vk_stereo_on(void);
    static int keep = -1;
    if ((fs_hash != 0xcde75c4eaaf4d626ull && fs_hash != 0x95457dc55459daebull) || !vk_stereo_on()) return false;
    if (keep < 0) {
        const char *e = getenv("LARECOMP_SSHD_HAZE");
        keep = e && atoi(e);
        LOG("[haze] the story haze in stereo: %s\n", keep ? "drawn" : "left out (LARECOMP_SSHD_HAZE=1 draws it)");
    }
    return !keep;
}

// ---- the game's depth of field in VR (sshd/docs/vr-dof.md). After the scene the game lays a blurred half-size copy of the picture over it with one
// quad that fills the screen at the focus depth (the depth test keeps it off the near things). It uses the main camera's projection, so it looked
// like scenery to the runtime and got the eye's transform: the copy landed at another size and place, a see-through double picture on everything
// far. A quad that covers the picture and samples the same eye's picture keeps its own matrices, so it lies 1:1 over each eye. In a headset the
// eyes do the focusing: in stereo the blur is off unless the player asks for it ("Background blur in cutscenes"). Flat: nothing changes.
// LARECOMP_SSHD_DOF=0/1 overrides the setting.
#define DOF_COMPOSITE_FS 0x5baac408d0a0e46eull
static bool dof_skip(uint64_t fs_hash) {
    extern bool vk_stereo_on(void);
    static int env = -2;
    g_screen_quad = fs_hash == DOF_COMPOSITE_FS && vk_stereo_on();
    if (!g_screen_quad) return false;
    if (env == -2) { const char *e = getenv("LARECOMP_SSHD_DOF"); env = e ? atoi(e) != 0 : -1; }
    bool on = env >= 0 ? env : g_settings.vr_cut_blur;
    static int said = -1;
    if (said != on) { said = on; LOG("[dof] the background blur in stereo: %s\n", on ? "on, 1:1 over each eye's picture" : "off (LARECOMP_SSHD_DOF=1 or the menu turns it on)"); }
    return !on;
}
// ---- the game's screen warp in VR (under water; sshd/docs/vr-quality.md). After the scene the game copies the picture and lays it back over the whole screen
// with one wavy full-screen quad, drawn with the 2D layout's orthographic matrix. The in-eye HUD rule (xr_hud.c) took it for HUD and shrank it to the HUD's
// size: under water each eye showed a second, small picture of the whole view in its middle. Like the quads above it keeps its own
// matrices and lies 1:1 over each eye, and it never goes to the HUD panel. LARECOMP_SSHD_SCREEN_WARP=0 leaves the warp out. Flat: nothing changes.
#define SCREEN_WARP_FS 0xac087a3e8a968efcull
static bool g_screen_warp;   // this draw is that quad
static bool screen_warp_skip(uint64_t fs_hash) {
    extern bool vk_stereo_on(void);
    g_screen_warp = false;
    // the log says when the game draws it and from where its camera looks (it shows "sometimes in shallow water": the game's camera decides, not the player's eye)
    static uint64_t first, last;
    static int said;
    if (last && fs_hash != SCREEN_WARP_FS && renderer_present_count() > last + 3) {
        LOG("[warp] gone: drawn from present %llu to %llu\n", (unsigned long long)first, (unsigned long long)last);
        last = 0;
    }
    if (fs_hash != SCREEN_WARP_FS || !vk_stereo_on() || !st.ubuf[0][0].addr || st.ubuf[0][0].size < 64) return false;
    const float *u = (const float *)(uintptr_t)st.ubuf[0][0].addr;
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1) return false;   // (orthographic only: with the camera's projection it is scenery and gets the eye)
    static int keep = -1;
    if (keep < 0) {
        const char *e = getenv("LARECOMP_SSHD_SCREEN_WARP");
        keep = !(e && atoi(e) == 0);
        LOG("[warp] the screen warp (under water) in stereo: %s\n", keep ? "1:1 over each eye's picture (LARECOMP_SSHD_SCREEN_WARP=0 leaves it out)" : "left out");
    }
    const uint64_t now = renderer_present_count();
    if (!last && said < 200) {
        const float *m = xr_view_game_cam();   // (view matrix, 3x4 rows: the camera sits at -R^T t)
        said++, first = now;
        LOG("[warp] drawn from present %llu; the game's camera at %.0f %.0f %.0f\n", (unsigned long long)now,
            m ? (double)-(m[0] * m[3] + m[4] * m[7] + m[8] * m[11]) : 0.0, m ? (double)-(m[1] * m[3] + m[5] * m[7] + m[9] * m[11]) : 0.0,
            m ? (double)-(m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) : 0.0);
    }
    last = now;
    g_screen_warp = g_screen_quad = keep;
    return !keep;
}
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

static NvnTexture *pose_swap_from, *pose_swap_to;  // co-op pose replay (exec_pose.inc): while the partner's draw runs, this texture reads as that one (the skin hook)
static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
    if (stage == 1 && t && t == pose_swap_from) return pose_swap_to;
    return t;
}


// "a,b,c" or "a-b" present-frame lists for the multiview debug logs (LARECOMP_SSHD_MV_INV / _MV_LOG)
static bool mv_frame_listed(const char *e, long f) {
    for (const char *p = e; p && *p;) {
        char *q;
        long a = strtol(p, &q, 10);
        if (q == p) return false;
        long b = a;
        if (*q == '-') { b = strtol(q + 1, &q, 10); }
        if (f >= a && f <= b) return true;
        if (*q == ',') p = q + 1; else break;
    }
    return false;
}
// ================================================================== multiview: pass inventory + scene targets
// LARECOMP_SSHD_MV_INV=<present frame>: for that frame, log every render pass (targets, size / format, whether it draws with
// the main camera - xr_eye's recognition - what it samples) and every copy / blit / clear / readback / dispatch in between
// as "[mvinv]" lines: the evidence for which targets must become 2-layer images (sshd/docs/multiview-port-map.md).
static const char *inv_list = (const char *)1;
// LARECOMP_SSHD_MV_INV_VIEW=<n>: also the inventory of frames 20 and 90 after each entry into a view state (talk, cutscene, ...), at most n per state
static bool inv_view_frame(void) {
    static long n = -2;
    if (n == -2) { const char *e = getenv("LARECOMP_SSHD_MV_INV_VIEW"); n = e ? atol(e) : 0; }
    if (n <= 0) return false;
    static uint64_t memo_f = ~0ull, enter_f;
    static bool memo;
    static int last_state = -1, cnt[16];
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    int s = (int)xr_view_state();
    if (s != last_state) { last_state = s; enter_f = f; }
    if ((f == enter_f + 20 || f == enter_f + 90) && s >= 0 && s < 16 && cnt[s] < n) { cnt[s]++; memo = true; }
    return memo;
}
static bool inv_active(void) {
    if (inv_list == (const char *)1) inv_list = getenv("LARECOMP_SSHD_MV_INV");
    return (inv_list && mv_frame_listed(inv_list, (long)renderer_present_count())) || inv_view_frame();
}
static NvnTexture *inv_tex[256];
static int inv_ntex;
static long inv_tex_frame = -1;
static int inv_id(NvnTexture *t) {
    if (inv_tex_frame != (long)renderer_present_count()) { inv_tex_frame = (long)renderer_present_count(); inv_ntex = 0; }
    for (int i = 0; i < inv_ntex; i++) if (inv_tex[i] == t) return i;
    if (inv_ntex < 256) inv_tex[inv_ntex] = t;
    return inv_ntex < 256 ? inv_ntex++ : 255;
}
static const char *inv_name(NvnTexture *t) {
    static char buf[8][128];
    static int k;
    char *o = buf[k++ & 7];
    if (!t) { snprintf(o, 128, "-"); return o; }
    TexBackend *b = t->backend;
    snprintf(o, 128, "T%d[%ux%u f%#x%s%s%s%s%s]", inv_id(t), t->width, t->height, t->format, renderer_format_is_depth(t->format) ? " D" : "",
             t->samples > 1 ? " msaa" : "", t->flags & 0x10 ? " linear" : "", b && b->presented ? " presented" : "", b && b->stereo ? " STEREO" : "");
    return o;
}
static void inv_ev(const char *fmt, ...) {
    if (!inv_active()) return;
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    LOG("[mvinv]   %s\n", line);
}
static struct {
    int no, ndraws, nmain, nstereo_samp;
    bool open;
    NvnTexture *samp[24];
    int nsamp, nother;
} inv_p;
static int inv_pass_no;
static long inv_pass_frame = -1;
static void inv_pass_begin(void) {
    if (!inv_active()) return;
    if (inv_pass_frame != (long)renderer_present_count()) { inv_pass_frame = (long)renderer_present_count(); inv_pass_no = 0; LOG("[mvinv] ===== frame %ld =====\n", inv_pass_frame); }
    memset(&inv_p, 0, sizeof inv_p);
    inv_p.no = inv_pass_no++;
    inv_p.open = true;
    char cs[300] = "";
    for (int i = 0; i < st.rt.ncolor; i++) {
        size_t n = strlen(cs);
        snprintf(cs + n, sizeof cs - n, " c%d=%s", i, inv_name(st.rt.color[i]));
    }
    LOG("[mvinv] pass %d:%s depth=%s view_mask=%u scissor %d,%d %dx%d\n", inv_p.no, cs, inv_name(st.rt.depth), pass_view_mask,
        st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
}
static void inv_pass_end(void) {
    if (!inv_p.open) return;
    inv_p.open = false;
    char ss[900] = "";
    for (int i = 0; i < inv_p.nsamp; i++) {
        size_t n = strlen(ss);
        snprintf(ss + n, sizeof ss - n, " %s", inv_name(inv_p.samp[i]));
    }
    LOG("[mvinv]   end pass %d: %d draws, %d with the main camera; samples %d render-written textures:%s; +%d other textures\n", inv_p.no,
        inv_p.ndraws, inv_p.nmain, inv_p.nsamp, ss, inv_p.nother);
}
// recognition of the main camera in this draw's vertex cbuf 0 (same inputs as cbuf_info's patch)
static bool main_cam_draw(Prog *pr) {
    Range r = st.ubuf[0][0];
    if (!r.addr) return false;
    uint64_t size = pr->vi->cbuf_size[3] ? pr->vi->cbuf_size[3] : 256;
    if (r.size && size > r.size) size = r.size;
    if (size > 0x1000 || size < 64) return false;
    unsigned rw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0;
    unsigned rh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0;
    return xr_eye_recognize((const void *)(uintptr_t)r.addr, size, rw, rh);
}
static void inv_draw(Prog *pr, bool main_cam) {
    if (!inv_p.open) return;
    inv_p.ndraws++;
    inv_p.nmain += main_cam;
    {
        char ts[500] = "";
        ShaderInfo *in2[2] = {pr->vi, pr->fi};
        for (int sg = 0; sg < 2; sg++)
            for (int i = 0; i < in2[sg]->ntex; i++) {
                size_t n = strlen(ts);
                snprintf(ts + n, sizeof ts - n, " %s", inv_name(shader_texture_object(sg, &in2[sg]->tex[i])));
            }
        LOG("[mvinv]     draw fs %016llx main camera %d:%s\n", (unsigned long long)g_cur_fs_hash, main_cam, ts);
        // the full-screen question (VR: which quads are meant to cover the picture): an orthographic draw's matrices and the first vertices of stream 0
        Range cr = st.ubuf[0][0];
        const float *u = (const float *)(uintptr_t)cr.addr;
        if (u && pr->vi->cbuf_size[3] >= 64 && u[12] == 0 && u[13] == 0 && u[14] == 0 && u[15] == 1) {
            char l[1400];
            int n = snprintf(l, sizeof l, "proj %g %g %g %g | cb3 16..", u[0], u[3], u[5], u[7]);
            for (unsigned i = 16; i < pr->vi->cbuf_size[3] / 4 && i < 48 && n < 900; i++) n += snprintf(l + n, sizeof l - n, " %g", u[i]);
            uint32_t stride = st.nstream ? st.stream[0][0] : 0;
            const uint8_t *v = (const uint8_t *)(uintptr_t)st.vbuf[0].addr;
            n += snprintf(l + n, sizeof l - n, " | stride %u vbuf", stride);
            for (int k = 0; v && stride >= 8 && k < 4 && (uint64_t)(k + 1) * stride <= st.vbuf[0].size; k++) {
                const float *f = (const float *)(v + (size_t)k * stride);
                n += snprintf(l + n, sizeof l - n, " (%g %g)", f[0], f[1]);
            }
            LOG("[mvinv]       ortho: %s\n", l);
        }
    }
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!t) continue;
            TexBackend *b = t->backend;
            if (!b || !b->gpu_owned) { inv_p.nother++; continue; }
            bool have = false;
            for (int k = 0; k < inv_p.nsamp; k++) have |= inv_p.samp[k] == t;
            if (!have && inv_p.nsamp < 24) inv_p.samp[inv_p.nsamp++] = t;
        }
}

// ---- water / refraction diagnosis (LARECOMP_SSHD_MV_WATER=log|skip): draws of a multiview pass that sample the picture being drawn (a feedback snapshot of an attachment:
// the water's refraction, heat haze, glass). log: once per (vertex, fragment) program, the vertex cbuf 0 rows (cb3 rows >= 4 are NOT per-eye: a texture matrix built from the left
// camera would smear the refraction) and the first fragment cbuf rows. skip: those draws are not drawn (to see which draws they are).
// LARECOMP_SSHD_DUMP_DIR=<dir> (with MV_WATER=log / the MV_LAKE programs): the translated GLSL of the lake's vertex and fragment programs, <dir>/fs_<hash>.glsl and vs_<hash>.glsl
static void mv_dump_glsl(Prog *pr) {
    const char *dir = getenv("LARECOMP_SSHD_DUMP_DIR");
    if (!dir || !pr || !pr->fi || !pr->vi || !pr->fi->msl || !pr->vi->msl) return;
    static uint64_t done[96];
    static int nd;
    for (int i = 0; i < nd; i++) if (done[i] == g_cur_fs_hash) return;
    if (nd >= 96) return;
    done[nd++] = g_cur_fs_hash;
    for (int k = 0; k < 2; k++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s_%016llx.glsl", dir, k ? "fs" : "vs", (unsigned long long)g_cur_fs_hash);
        FILE *f = fopen(path, "wb");
        if (!f) { LOG("[mvwater] cannot write %s\n", path); continue; }
        fputs(k ? pr->fi->msl : pr->vi->msl, f);
        fclose(f);
        chmod(path, 0666);   // (the adb shell user must be able to pull it)
        LOG("[mvwater] wrote %s\n", path);
    }
}
static bool is_attachment(NvnTexture *t);
// LARECOMP_SSHD_MV_SCREEN=<present>: from that present on, every program of a multiview pass whose fragment stage reads a screen-sized 2-layer picture (a copy of the scene: distortion
// effects, water) is said once, with its constant buffers, and dumped (LARECOMP_SSHD_DUMP_DIR)
static void mv_screen_note(Prog *pr, bool mc) {
    static long from = -2;
    if (from == -2) { const char *e = getenv("LARECOMP_SSHD_MV_SCREEN"); from = e ? atol(e) : -1; }
    if (from < 0 || !pass_view_mask || !pr->fi || (long)renderer_present_count() < from) return;
    NvnTexture *read = NULL;
    int slot = 0;
    for (int i = 0; i < pr->fi->ntex && !read; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        TexBackend *b = t ? t->backend : NULL;
        if (b && (b->gpu_owned || b->stereo) && t->width >= 256 && t->height >= 256) read = t, slot = i;
    }
    if (!read) return;
    static uint64_t seen[96][2];
    static int ns;
    const uint64_t vs = st.program->stages[0].code_addr, fs = g_cur_fs_hash;
    for (int i = 0; i < ns; i++) if (seen[i][0] == vs && seen[i][1] == fs) return;
    if (ns >= 96) return;
    seen[ns][0] = vs, seen[ns][1] = fs, ns++;
    TexBackend *rb = read->backend;
    LOG("[mvscreen] #%d present %llu vs %llx fs %016llx main-camera %d rt %ux%u reads tex %d %ux%u fmt %#x stereo %d attachment %d feedback %d\n", ns, (unsigned long long)renderer_present_count(),
        (unsigned long long)vs, (unsigned long long)fs, mc, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, slot, read->width,
        read->height, read->format, rb->stereo, is_attachment(read), nfeedback);
    for (int sg = 0; sg < 6; sg++)
        for (int k = 0; k < 8; k++) {
            const Range q = st.ubuf[sg][k];
            if (!q.addr || !q.size) continue;
            const float *f = (const float *)(uintptr_t)q.addr;
            LOG("[mvscreen]  #%d stage %d cb%d size %llu\n", ns, sg, k, (unsigned long long)q.size);
            for (unsigned row = 0; row < 20 && (row + 1) * 16 <= q.size; row++)
                LOG("[mvscreen]   #%d s%d c%d r%u %10.4f %10.4f %10.4f %10.4f\n", ns, sg, k, row, f[row * 4], f[row * 4 + 1], f[row * 4 + 2], f[row * 4 + 3]);
        }
    mv_dump_glsl(pr);
}
static void mv_water_note(Prog *pr, bool mc, bool *skip) {
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("LARECOMP_SSHD_MV_WATER"); mode = !e ? 0 : !strcmp(e, "skip") ? 2 : !strcmp(e, "log") ? 1 : 0; }
    if (mode == 1 && mc && pass_view_mask && pr->fi) {   // main-camera draws that read a MONO render target (a planar reflection drawn once from the head centre, read by both eyes)
        static uint64_t mseen[24][2];
        static int nm;
        for (int sg = 0; sg < 2; sg++) {
            ShaderInfo *si = sg ? pr->fi : pr->vi;
            for (int i = 0; i < si->ntex; i++) {
                NvnTexture *t = shader_texture_object(sg, &si->tex[i]);
                TexBackend *b = t ? t->backend : NULL;
                if (!b || !b->gpu_owned || b->stereo || t->width < 128 || t->height < 128 || is_attachment(t)) continue;
                bool have = false;
                for (int k = 0; k < nm; k++) have |= mseen[k][0] == g_cur_fs_hash && mseen[k][1] == (uint64_t)(uintptr_t)t;
                if (have || nm >= 24) continue;
                mseen[nm][0] = g_cur_fs_hash, mseen[nm][1] = (uint64_t)(uintptr_t)t;
                nm++;
                LOG("[mvwater] mono target read by a main-camera multiview draw: present %llu fs %016llx reads %p %ux%u fmt %#x (stage %d, written this frame: %d)\n", (unsigned long long)renderer_present_count(),
                    (unsigned long long)g_cur_fs_hash, (void *)t, t->width, t->height, t->format, sg, b->mv_dep == renderer_present_count());
            }
        }
    }
    if (mode == 1 && pass_view_mask && st.ubuf[0][0].addr && st.ubuf[0][0].size >= 28 * 4) {   // mirrored models (a reflection drawn as a flipped copy of Link / the sailcloth): negative determinant of the modelview
        const float *c = (const float *)(uintptr_t)st.ubuf[0][0].addr;
        double det = (double)c[16] * (c[21] * c[26] - c[22] * c[25]) - (double)c[17] * (c[20] * c[26] - c[22] * c[24]) + (double)c[18] * (c[20] * c[25] - c[21] * c[24]);
        static uint64_t mseen2[24];
        static int nm2;
        uint64_t vsa = st.program->stages[0].code_addr;
        bool have = false;
        for (int k = 0; k < nm2; k++) have |= mseen2[k] == vsa;
        if (det < 0 && !have && nm2 < 24) {
            mseen2[nm2++] = vsa;
            LOG("[mvmirror] present %llu vs %llx fs %016llx: modelview det %.3g, recognised as the main camera %d, rt %ux%u, cb3 size %llu\n", (unsigned long long)renderer_present_count(), (unsigned long long)vsa,
                (unsigned long long)g_cur_fs_hash, det, mc, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, (unsigned long long)st.ubuf[0][0].size);
            for (int r = 0; r < 8; r++) LOG("[mvmirror]   cb3 row %d: %10.4f %10.4f %10.4f %10.4f\n", r, c[r * 4], c[r * 4 + 1], c[r * 4 + 2], c[r * 4 + 3]);
        }
    }
    {   // LARECOMP_SSHD_MV_SKIP_COPYBACK=1: skip the draws that paste a small scene copy back over the scene in a scissored corner (the 303x303 copy drawn into a 605x606 rectangle of the main target)
        static int cb = -1;
        if (cb < 0) { const char *e = getenv("LARECOMP_SSHD_MV_SKIP_COPYBACK"); cb = e && atoi(e) != 0; }
        if (cb && pass_view_mask && pr->fi && st.scissor[0][2] > 0 && st.scissor[0][2] < 800) {
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                if (t && t->width < 400 && t->width >= 200 && t->backend && ((TexBackend *)t->backend)->stereo) { *skip = true; return; }
            }
        }
    }
    {   // LARECOMP_SSHD_MV_SKIP_RANGE=<a>-<b>: bisecting which draw paints something: the draws a..b (counted per present, multiview passes only) are not drawn
        static long ra = -2, rb;
        static uint64_t cf = ~0ull;
        static long idx;
        if (ra == -2) { const char *e = getenv("LARECOMP_SSHD_MV_SKIP_RANGE"); ra = -1; if (e && sscanf(e, "%ld-%ld", &ra, &rb) != 2) ra = -1; }
        if (ra >= 0 && pass_view_mask && renderer_present_count() >= 500) {   // (from present 500: the world has loaded)
            uint64_t f = renderer_present_count();
            if (f != cf) { cf = f; idx = 0; }
            long i = idx++;
            if (i >= ra && i <= rb) { *skip = true; return; }
        }
    }
    if (!mode || !nfeedback || !pass_view_mask) return;
    if (mode == 2) { *skip = true; return; }
    static uint64_t seen[32][2];
    static int ns;
    uint64_t vs = st.program->stages[0].code_addr, fs = g_cur_fs_hash;
    for (int i = 0; i < ns; i++) if (seen[i][0] == vs && seen[i][1] == fs) return;
    if (ns >= 32) return;
    seen[ns][0] = vs, seen[ns][1] = fs;
    ns++;
    mv_dump_glsl(pr);
    Range r = st.ubuf[0][0];
    LOG("[mvwater] #%d present %llu vs %llx fs %016llx main-camera %d rt %ux%u feedback %d cb3 size %llu fragment textures %d\n", ns, (unsigned long long)renderer_present_count(), (unsigned long long)vs,
        (unsigned long long)fs, mc, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, nfeedback, (unsigned long long)r.size, pr->fi ? pr->fi->ntex : 0);
    if (r.addr) {
        const float *f = (const float *)(uintptr_t)r.addr;
        for (unsigned row = 0; row < 24 && (row + 1) * 16 <= r.size; row++)
            LOG("[mvwater]   v%u %9.4f %9.4f %9.4f %9.4f\n", row, f[row * 4], f[row * 4 + 1], f[row * 4 + 2], f[row * 4 + 3]);
    }
    for (int k = 0; k < 3; k++) {
        Range q = st.ubuf[1][k];
        if (!q.addr) continue;
        const float *f = (const float *)(uintptr_t)q.addr;
        for (unsigned row = 0; row < 8 && (row + 1) * 16 <= q.size; row++)
            LOG("[mvwater]   f%d.%u %9.4f %9.4f %9.4f %9.4f\n", k, row, f[row * 4], f[row * 4 + 1], f[row * 4 + 2], f[row * 4 + 3]);
    }
}
// ---- scene targets (LARECOMP_SSHD_MV=1): textures a main-camera draw rendered into become 2-layer images at the next frame boundary
static NvnTexture *mv_pend[32];
static int mv_npend;
static const char *mv_why = "main camera";
static void mv_mark(NvnTexture *t) {
    if (!t || !t->backend || ((TexBackend *)t->backend)->stereo) return;
    {   // The title scene and the file menus are always the flat screen: one eye's picture is all that is shown. Two layers there cost the Quest 3 half its GPU time
        // (39 fps at 97 % load). The targets are promoted when the game is entered. LARECOMP_SSHD_MV_TITLE=1 = two layers there too, as before.
        static int title = -1;
        if (title < 0) { const char *e = getenv("LARECOMP_SSHD_MV_TITLE"); title = e && atoi(e) != 0; }
        if (!title && g_mv_stereo && xr_view_state() == XV_TITLE) return;
    }
    for (int i = 0; i < mv_npend; i++) if (mv_pend[i] == t) return;
    LOG("[mv] present %llu: %p %ux%u fmt %#x becomes 2-layer at the frame end (%s)\n", (unsigned long long)renderer_present_count(), (void *)t, t->width, t->height, t->format, mv_why);
    if (mv_npend < 32) mv_pend[mv_npend++] = t;
}
// A texture is being destroyed (textures.c backend_texture_destroyed): it leaves the promote list. The list kept the pointer of a texture
// the game finalized between the frame's draws and its end; vk_make_stereo then read freed memory (a Quest 3S crash).
void vk_mv_forget_texture(NvnTexture *t) {
    for (int i = 0; i < mv_npend; i++)
        if (mv_pend[i] == t) mv_pend[i] = mv_pend[--mv_npend], i--;
}
// device.c backend_present, after the frame: promote what was marked (no pass is open)
void vk_mv_frame_end(void) {
    if (!g_vk.multiview) return;
    vk_end_pass();
    for (int i = 0; i < mv_npend; i++) vk_make_stereo(mv_pend[i]);
    mv_npend = 0;
    if (g_mv_stereo) {
        static unsigned nfr, nclean;
        nfr++, nclean += !mv_frame_bad;
        if (nfr == 600) { LOG("[mv] stereo frames: %u of %u clean (both eyes from one frame), the rest showed the left eye twice\n", nclean, nfr); nfr = nclean = 0; }
    }
    mv_frame_bad = false;
}
int vk_mv_clean(void) { return !mv_frame_bad; }
static void mv_bad(const char *why) {
    if (!g_mv_stereo) return;
    static uint64_t last_frame;
    bool first_this_frame = !mv_frame_bad;
    mv_frame_bad = true;
    static unsigned n;
    if (first_this_frame && (n++ < 400 || n % 1200 == 0)) LOG("[mv] frame %llu not clean (#%u): %s\n", (unsigned long long)renderer_present_count(), n, why);
}
void vk_inv_present(NvnTexture *t) {
    if (inv_active()) LOG("[mvinv] present %s\n", inv_name(t));
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

// ---- multiview stereo (g_mv_stereo): which textures a draw reads as 2-layer images, and what its output depends on
static uint32_t mv_kmask[2];  // [0] vertex, [1] fragment stage: bound handle slots read as sampler2DArray at layer gl_ViewIndex (ShaderKey.mv_tex)
static uint32_t mv_slot_mask(int stage, ShaderInfo *si) {
    uint32_t m = 0;
    for (int i = 0; i < si->ntex; i++) {
        ShaderTexture *t = &si->tex[i];
        int hs = ((int)t->handle_offset - 0x20) / 8;
        if (hs < 0 || hs >= 32 || t->type != TEXTYPE_2D || t->shadow || t->is_image) continue;
        NvnTexture *tx = shader_texture_object(stage, t);
        if (!tx || !tx->backend || !((TexBackend *)tx->backend)->stereo) continue;
        m |= 1u << hs;   // (an attachment sampled while attached: resolve_feedback gives it a 2-layer snapshot)
    }
    return m;
}
// After the program is known: a draw whose inputs are per-eye (the main camera, a 2-layer texture, a target written from such) makes its targets
// per-eye too (they become 2-layer at the frame's end); in a pass that cannot draw both eyes the frame is marked not clean (the right eye would be wrong).
static NvnTexture *mv_scene_depth;  // the depth target of the last main-camera draw (the Quest depth layer copies it)
TexBackend *vk_mv_scene_depth(void) { return mv_scene_depth ? vk_tex(mv_scene_depth, true) : NULL; }
static const char *mv_inel(NvnTexture *t) { return t && t->backend && !((TexBackend *)t->backend)->stereo && !vk_stereo_eligible(t) ? " INELIGIBLE" : ""; }
static void mv_draw_note(Prog *pr, bool main_cam, uint32_t mvm) {
    if (main_cam && st.rt.depth) mv_scene_depth = st.rt.depth;
    uint64_t now = renderer_present_count();
    bool src = main_cam;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            ShaderTexture *t = &infos[sg]->tex[i];
            NvnTexture *tx = shader_texture_object(sg, t);
            if (!tx || !tx->backend) continue;
            TexBackend *b = tx->backend;
            if (!b->stereo && b->mv_dep != now) continue;
            src = true;
            int hs = ((int)t->handle_offset - 0x20) / 8;
            bool arr = hs >= 0 && hs < 32 && ((mv_kmask[sg] >> hs) & 1);
            if (mvm && !arr) mv_bad(b->stereo ? "a multiview pass reads a 2-layer texture that is not sampled as an array (attachment / shadow / other type)"
                                              : "a multiview pass reads a mono texture written from per-eye inputs this frame");
        }
    if (!src) return;
    if (!mvm) {
        mv_bad("a draw with per-eye inputs in a pass that is not multiview");
        static int nnot;
        if (nnot < 64) {   // which pass it was: its targets (a mono or an ineligible one keeps the whole pass from running both eyes), the program, what the draw read
            nnot++;
            char cs[400] = "";
            for (int i = 0; i < st.rt.ncolor; i++) {
                size_t n = strlen(cs);
                snprintf(cs + n, sizeof cs - n, " c%d=%s%s", i, inv_name(st.rt.color[i]), mv_inel(st.rt.color[i]));
            }
            LOG("[mvnot] present %llu fs %016llx main-camera %d:%s depth=%s%s msaa %u\n", (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash, main_cam, cs, inv_name(st.rt.depth),
                mv_inel(st.rt.depth), st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->samples : 0);
        }
    }
    mv_why = main_cam ? "drawn with the main camera" : "its draw reads a per-eye texture";
    int nt = 0;
    NvnTexture *tt[9];
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) tt[nt++] = st.rt.color[i];
    if (st.rt.depth) tt[nt++] = st.rt.depth;
    for (int i = 0; i < nt; i++) {
        TexBackend *b = tt[i]->backend;
        if (!b) continue;
        b->mv_dep = now;
        if (!b->stereo) {
            if (vk_stereo_eligible(tt[i])) mv_mark(tt[i]);
            else mv_bad("a per-eye target cannot be a 2-layer image (small, linear, mipmapped, multisampled)");
        }
    }
}
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size);
// ---- screen-projected textures per eye (the lake's refraction). Measured (Quest 3, save lake_f000): the water surface (vertex program 3edf83800, fragment bfc2287ba468fc7f, one
// blended main-camera draw that reads the full-size scene copy twice) computes v2 = cb4 rows 3..5 * (cb4 rows 0..2 * local position). Rows 0..2 are the model -> VIEW matrix (the same 12 floats
// as cb3 rows 4..6) and rows 3..5 a projective texture matrix built from the CENTRE camera's projection: (P00/2, 0, -1/2, ~0), (0, -P11/2, -1/2, ~0), (0, 0, -1, ~0); the fragment program samples
// the scene copy at v2.xy / v2.z. The eye images are drawn with P' = P * S * E (the per-eye fit: x scaled about 2.3 and sheared on a Quest 3), so those coordinates pointed at another part of
// the picture: the right eye's lake showed a magnified copy of the screen centre (Link and his sailcloth lying on the water), the left eye's a wrong piece of lake.
// Fix: rows 3..5 = M * (P0, P1, P3) for a 3x3 M (solved from the game's rows and its P); each eye gets M * (P'0, P'1, P'3) through CBMV, which lands on the same picture point the eye drew.
// Applied only when rows 0..2 really are the draw's view matrix: the lake's shadow layer (3ee0e9700, fragment 98797b201cbb3ba3) runs the same code with a top-down world -> texture map in
// rows 0..2 (-0.002 x + 13.6, -0.002 z - 20.8, 1) and the identity in rows 3..5: that one is the same for both eyes and keeps its rows (per-eye rows for it are wrong).
// Which draws: any multiview draw whose buffers hold exactly that (mv_texgen_draw: rows 0..2 = the view matrix, rows 3..5 = a projection to the screen), whatever its vertex program: the
// code addresses are guest heap addresses and other water (Faron Woods: 3ee0c2f00 / fragment 01eeacd8151bbd1b) does the same. Its vertex program is then translated with the mv_cb4 key.
// LARECOMP_SSHD_MV_TEXGEN=0 turns it off; =<vertex code address hex>[,...] adds vertex programs by address (tests).
static int mv_texgen_mode(uint64_t vs) {   // 0 off, 1 by the draw's data, 2 listed
    static uint64_t list[8];
    static int n = -1, off;
    if (n < 0) {
        n = 0;
        const char *e = getenv("LARECOMP_SSHD_MV_TEXGEN");
        if (e && !strcmp(e, "0")) off = 1;
        else for (const char *p = e; p && *p && n < 8;) { char *q; list[n++] = strtoull(p, &q, 16); if (q == p) { n--; break; } p = *q == ',' ? q + 1 : q; }
    }
    if (off) return 0;
    for (int i = 0; i < n; i++) if (list[i] == vs) return 2;
    return 1;
}
// is cb4 rows 0..2 the draw's own model -> view matrix (cb3 rows 4..6) and cb3 rows 0..3 a perspective projection? Then cb4 rows 3..5 project the view position.
static bool mv_texgen_view_source(const float *cb3, const float *cb4) {
    for (int i = 0; i < 12; i++) if (fabsf(cb4[i] - cb3[16 + i]) > 1e-4f * (1.0f + fabsf(cb3[16 + i]))) return false;
    return fabsf(cb3[0]) > 1e-4f && fabsf(cb3[5]) > 1e-4f && fabsf(cb3[1]) < 1e-6f && fabsf(cb3[3]) < 1e-6f && fabsf(cb3[4]) < 1e-6f && fabsf(cb3[7]) < 1e-6f &&
           fabsf(cb3[12]) < 1e-6f && fabsf(cb3[13]) < 1e-6f && fabsf(cb3[14] + 1.0f) < 1e-4f && fabsf(cb3[15]) < 1e-6f;
}
// cb3: P rows 0..3 of the main camera, view rows 4..6; cb4: model->view rows 0..2, texture rows 3..5; peye: this eye's patched P (16 floats). out12: the eye's rows 3..5.
static bool mv_texgen_eye(const float *cb3, const float *cb4, const float *peye, float *out12) {
    if (!mv_texgen_view_source(cb3, cb4)) return false;
    float p00 = cb3[0], p11 = cb3[5], p02 = cb3[2], p12 = cb3[6];
    for (int i = 0; i < 3; i++) {
        const float *t = cb4 + 12 + i * 4;
        float m0 = t[0] / p00, m1 = t[1] / p11, m2 = -(t[2] - m0 * p02 - m1 * p12);   // row i = m0 P0 + m1 P1 + m2 P3 (P3 = 0 0 -1 0) + the game's own small offset in column 3
        for (int k = 0; k < 4; k++) out12[i * 4 + k] = m0 * peye[k] + m1 * peye[4 + k] + m2 * peye[12 + k];
        out12[i * 4 + 3] += t[3];
    }
    return true;
}
// the current draw's vertex buffers 0 / 1 hold a screen projection of the view position (see above): its cb4 rows 3..5 are read per eye
static bool mv_texgen_draw(void) {
    Range r3 = st.ubuf[0][0], r4 = st.ubuf[0][1];
    if (!r3.addr || !r4.addr || r3.size < 28 * 4 || r4.size < 24 * 4) return false;
    const float *c3 = (const float *)(uintptr_t)r3.addr, *c4 = (const float *)(uintptr_t)r4.addr;
    if (fabsf(c4[22] + 1.0f) > 1e-3f || fabsf(c4[20]) > 1e-6f || fabsf(c4[21]) > 1e-6f || fabsf(c4[13]) > 1e-6f || fabsf(c4[16]) > 1e-6f) return false;   // rows 3..5: (a 0 . .) (0 b . .) (0 0 -1 .)
    if (fabsf(fabsf(c4[12]) - 0.5f * fabsf(c3[0])) > 1e-3f || fabsf(fabsf(c4[17]) - 0.5f * fabsf(c3[5])) > 1e-3f) return false;                             // a = +-P00 / 2, b = +-P11 / 2
    return mv_texgen_view_source(c3, c4);
}
// ---- particles that read the scene copy (distortion: the Bellows' wind, heat haze, explosions). Measured (PC, program vs 72ee68a100 / fs f6349aa00351c1a8): each particle carries
// its model -> view rows in attributes 2..4 and, made by the game's CPU, its screen matrix in 5..7 = bias x P(game camera) x those. The eyes are drawn with their own P, so each eye read
// the picture somewhere else (an enlarged, shifted copy of the whole view, another one per eye). Recognised by the numbers themselves, not by program: the draw's first element has exactly
// that product. Such a program is translated with mv_cb4 = 2 (translate.c: 5..7 are made per eye from 2..4 and CBMV). LARECOMP_SSHD_MV_PTEX=0 off; =2 off and on by turns (proof runs).
static struct { uint64_t calls, formats, ns, remade, present; unsigned here, most; } g_ptex;   // (the render thread's own)
static bool mv_ptex_match(void) {
    const Range r3 = st.ubuf[0][0];
    if (st.nattrib < 8 || !r3.addr || r3.size < 16 * 4) return false;
    float a[6][4];
    for (int k = 0; k < 6; k++) {   // attributes 2..7
        const uint32_t q = st.attrib[2 + k], fmt = q & 0xFF, stream = (q >> 8) & 0x1F, off = q >> 13;
        if (!fmt || stream >= 16 || vertex_format(fmt) != VK_FORMAT_R32G32B32A32_SFLOAT || !st.vbuf[stream].addr || st.vbuf[stream].size < off + 16) return false;
        memcpy(a[k], (const void *)(uintptr_t)(st.vbuf[stream].addr + off), 16);
    }
    g_ptex.formats++;
    const float *P = (const float *)(uintptr_t)r3.addr;
    if (!(fabsf(P[0]) > 1e-4f) || fabsf(P[14] + 1.0f) > 1e-4f) return false;   // a perspective camera
    float c[4][4];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) c[r][j] = P[r * 4] * a[0][j] + P[r * 4 + 1] * a[1][j] + P[r * 4 + 2] * a[2][j] + (j == 3 ? P[r * 4 + 3] : 0);
    float err = 0, size = 0;
    for (int j = 0; j < 4; j++) {
        const float w5 = 0.5f * (c[0][j] + c[3][j]), w6 = 0.5f * (c[3][j] - c[1][j]), w7 = c[3][j];
        err = fmaxf(err, fmaxf(fabsf(a[3][j] - w5), fmaxf(fabsf(a[4][j] - w6), fabsf(a[5][j] - w7)))), size = fmaxf(size, fabsf(w7));
    }
    const bool is = err < 2e-3f * (1.0f + size);
    static int said[2];
    const float *w = a[3];
    if (said[is] < (is ? 3 : 4) && renderer_present_count() > 300 && (is || fabsf(w[0]) + fabsf(w[1]) + fabsf(w[2]) > 0)) {
        said[is]++;
        LOG("[mvptex] present %llu vs %llx: %s (error %.3g) | a5 %.4f %.4f %.4f %.4f a6 %.4f %.4f %.4f %.4f a7 %.4f %.4f %.4f %.4f | a2 %.4f %.4f %.4f %.4f a4 %.4f %.4f %.4f %.4f\n", (unsigned long long)renderer_present_count(),
            (unsigned long long)st.program->stages[0].code_addr, is ? "a screen matrix of the game camera, made per eye" : "not one", (double)err, (double)a[3][0], (double)a[3][1], (double)a[3][2], (double)a[3][3], (double)a[4][0], (double)a[4][1],
            (double)a[4][2], (double)a[4][3], (double)a[5][0], (double)a[5][1], (double)a[5][2], (double)a[5][3], (double)a[0][0], (double)a[0][1], (double)a[0][2], (double)a[0][3], (double)a[2][0], (double)a[2][1], (double)a[2][2], (double)a[2][3]);
    }
    return is;
}
// the test, with what it cost and how often it said yes, said every 600 presents
static bool mv_ptex_draw(void) {
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("LARECOMP_SSHD_MV_PTEX"); mode = e ? atoi(e) : 1; }
    if (!mode) return false;
    const uint64_t now = renderer_present_count(), t0 = plat_now_ns();
    const bool is = mv_ptex_match();
    g_ptex.ns += plat_now_ns() - t0, g_ptex.calls++;
    if (now != g_ptex.present) g_ptex.present = now, g_ptex.here = 0;
    if (is) g_ptex.remade++, g_ptex.here++, g_ptex.most = g_ptex.here > g_ptex.most ? g_ptex.here : g_ptex.most;
    static uint64_t said;
    if (now >= said + 600) {
        said = now;
        LOG("[mvptex] present %llu: since the last line %llu draws tested (%llu with six float4 attributes), %.0f ns a draw, %llu screen matrices remade, at most %u in a present\n", (unsigned long long)now,
            (unsigned long long)g_ptex.calls, (unsigned long long)g_ptex.formats, g_ptex.calls ? (double)g_ptex.ns / (double)g_ptex.calls : 0.0, (unsigned long long)g_ptex.remade, g_ptex.most);
        g_ptex.calls = g_ptex.formats = g_ptex.ns = g_ptex.remade = 0, g_ptex.most = 0;
    }
    return is && (mode != 2 || ((now / 100) & 1));
}
// A main-camera draw of both eyes that reads a screen-sized copy of the scene and got no screen matrix of its own per eye (neither the water's nor a particle's): said once per program, so
// that explosions, portals, heat haze show up in a normal log by themselves. (It may well be right: a program that takes the coordinate from its own clip position needs nothing.)
static void mv_screen_unknown(Prog *pr) {
    static uint64_t seen[48];
    static int n;
    const uint64_t vs = st.program->stages[0].code_addr, key = vs ^ g_cur_fs_hash;
    for (int i = 0; i < n; i++) if (seen[i] == key) return;
    if (n >= 48 || !pr->fi) return;
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        TexBackend *b = t ? t->backend : NULL;
        if (!b || !b->stereo || t->width < 1024 || t->height < 512) continue;
        seen[n++] = key;
        LOG("[mvscreen-unknown] #%d present %llu: vs %llx fs %016llx reads the scene copy (%ux%u) with no per-eye screen matrix\n", n, (unsigned long long)renderer_present_count(), (unsigned long long)vs,
            (unsigned long long)g_cur_fs_hash, t->width, t->height);
        return;
    }
}
// cb3 rows 0..3 of each eye for the multiview vertex shaders (CBMV, binding 22): the main camera's P * E, the HUD's shifted ortho, or the draw's own rows
static VkDescriptorBufferInfo cbmv_info(ShaderInfo *si) {
    uint8_t out[256];
    memset(out, 0, sizeof out);
    Range r = st.ubuf[0][0];
    uint64_t size = si->cbuf_size[3] ? si->cbuf_size[3] : 256;
    if (r.size && size > r.size) size = r.size;
    if (size < 16) size = 16;  // (as cbuf_info: a 8-byte binding still copies 16 bytes - the full-screen quad at the end of the scene pass reads its constants this way; zeros there covered the whole scene with its colour)
    if (r.addr) {
        static _Thread_local uint8_t dst[0x1000];
        const void *src = (const void *)(uintptr_t)r.addr;
        unsigned rw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0;
        unsigned rh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0;
        int main_eyes = 0, hud_eyes = 0;
        for (int e = 0; e < 2; e++) {
            if (!g_screen_quad && size >= 64 && size <= 0x1000 && !(mv_dbg() & 4) && xr_hud_patch_cbuf0_eye(e, 0, src, size, dst, sizeof dst, rw, rh))
                memcpy(out + e * 64, dst, 64), hud_eyes++;
            else if (!g_screen_quad && size >= 64 && size <= 0x1000 && !(mv_dbg() & 4) && xr_eye_patch_cbuf0_eye(src, size, dst, sizeof dst, rw, rh, e)) {
                extern bool motion_jitter_apply(void *buf, uint64_t size, int eye);   // multiview temporal AA: each eye's own jitter on its P * E
                extern bool motion_enabled(void);
                if (motion_enabled()) motion_jitter_apply(dst, size, e);
                memcpy(out + e * 64, dst, 64);
                main_eyes++;
            }
            else memcpy(out + e * 64, src, size < 64 ? size : 64);
        }
#ifdef SKY_XR
        if (main_eyes == 2) mo_note_cam((const float *)out, (const float *)src, r.size);   // (Quest SpaceWarp: the camera of this frame as the draws carry it)
        mo_cbmv_kind = main_eyes == 2 ? 1 : hud_eyes == 2 ? 2 : 0;
#else
        (void)main_eyes, (void)hud_eyes;
#endif
    }
    if (si->uses_cb4mv && r.addr && st.ubuf[0][1].addr && r.size >= 28 * 4 && st.ubuf[0][1].size >= 24 * 4) {   // the screen texture matrix of each eye (cb4 rows 3..5)
        const float *c3 = (const float *)(uintptr_t)r.addr, *c4 = (const float *)(uintptr_t)st.ubuf[0][1].addr;
        float *o = (float *)out + 32;
        static int dumped4;
        if (dumped4++ < 2) {
            for (int rr = 0; rr < 8; rr++) LOG("[mvtexgen]   cb4 row %d: %10.4f %10.4f %10.4f %10.4f\n", rr, c4[rr * 4], c4[rr * 4 + 1], c4[rr * 4 + 2], c4[rr * 4 + 3]);
            for (int rr = 0; rr < 8; rr++) LOG("[mvtexgen]   cb3 row %d: %10.4f %10.4f %10.4f %10.4f\n", rr, c3[rr * 4], c3[rr * 4 + 1], c3[rr * 4 + 2], c3[rr * 4 + 3]);
        }
        for (int e = 0; e < 2; e++) {
            float t[12];
            const float *pe = (const float *)out + e * 16;
            bool ok = mv_texgen_eye(c3, c4, pe, t);
            memcpy(o + e * 12, ok ? t : c4 + 12, 12 * sizeof(float));
            static int said[2];
            if (said[ok] < 4 && e == 1 && renderer_present_count() > 300) { said[ok]++; LOG("[mvtexgen] present %llu vs %llx: screen coordinates per eye %s (eye 1 rows: %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f)\n", (unsigned long long)renderer_present_count(), (unsigned long long)st.program->stages[0].code_addr,
                ok ? "applied" : "NOT applied: cb4 rows 0..2 are not the view matrix (not a screen projection)", (double)o[12], (double)o[13], (double)o[14], (double)o[15], (double)o[16], (double)o[17], (double)o[18], (double)o[19], (double)o[20], (double)o[21], (double)o[22], (double)o[23]); }
        }
    }
    {
        static const char *mvlog = (const char *)1;
        if (mvlog == (const char *)1) mvlog = getenv("LARECOMP_SSHD_MV_LOG");
        if (mvlog && mv_frame_listed(mvlog, (long)renderer_present_count())) {
            const float *o = (const float *)out;
            LOG("[mvcbmv] size %llu addr %llx | e0 %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / ... %.3f %.3f %.3f %.3f | e1 %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / ... %.3f %.3f %.3f %.3f\n", (unsigned long long)size, (unsigned long long)r.addr,
                o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[12], o[13], o[14], o[15], o[16], o[17], o[18], o[19], o[20], o[21], o[22], o[23], o[28], o[29], o[30], o[31]);
        }
    }
    return ubo_span(vk_transient_copy(out, sizeof out, 256), sizeof out);
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->stereo != src->stereo)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = src->stereo ? 2u : 1u,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult vr = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
        if (vr != VK_SUCCESS) {
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        }
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D; d->stereo = src->stereo;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// ---- the lake (seen on a Quest 3): the water's fragment shader samples a small (303x303) 2-layer target each eye at its own layer and the two eyes disagree
// (left blue, right green foliage). While that is unsolved, the listed fragment programs read the LEFT eye's layer of every small 2-layer target they sample, in both
// eyes (a copy of layer 0 into both layers of a scratch image bound in its place), so both eyes show the same refraction source.
// LARECOMP_SSHD_MV_LAKE=<hex fragment hash>[,<hash>...] replaces the list (default: none; the lake's own fix is LARECOMP_SSHD_MV_TEXGEN).
static bool mv_lake_fs(uint64_t fs) {
    static uint64_t list[8];
    static int n = -1;
    if (n < 0) {
        n = 0;
        const char *e = getenv("LARECOMP_SSHD_MV_LAKE");
        if (!e) { /* off by default since the per-eye screen coordinates (mv_texgen_*) fix the lake at its cause */ }
        else if (strcmp(e, "0")) for (const char *p = e; *p && n < 8;) { char *q; list[n++] = strtoull(p, &q, 16); if (q == p) { n--; break; } p = *q == ',' ? q + 1 : q; }
    }
    for (int i = 0; i < n; i++) if (list[i] == fs) return true;
    return false;
}
static void mv_same_eyes_textures(Prog *pr) {
    if (!g_mv_stereo || !pr->fi || !mv_lake_fs(g_cur_fs_hash)) return;
    static int all = -1, dumped;
    if (all < 0) { const char *e = getenv("LARECOMP_SSHD_MV_LAKE_ALL"); all = e && atoi(e) != 0; }
    mv_dump_glsl(pr);
    if (dumped < 6) {   // everything the lake's fragment program reads, per slot (Quest 3: the right eye shows the lake bed, the water layer seems missing there)
        dumped++;
        for (int sg = 0; sg < 2; sg++) {
            ShaderInfo *si = sg ? pr->fi : pr->vi;
            for (int i = 0; i < si->ntex; i++) {
                NvnTexture *t = shader_texture_object(sg, &si->tex[i]);
                TexBackend *b = t ? t->backend : NULL;
                bool fb = false;
                for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == t;
                LOG("[mvlake] draw %d stage %d slot %d: %s %ux%u fmt %#x stereo %d attachment %d feedback %d depth %d written-this-frame %d type %d shadow %d\n", dumped, sg, i,
                    t ? "tex" : "none", t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, b && b->stereo, t && is_attachment(t), fb, b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0,
                    b && b->mv_dep == renderer_present_count(), (int)si->tex[i].type, (int)si->tex[i].shadow);
            }
        }
    }
    if (all) {   // LARECOMP_SSHD_MV_LAKE_ALL=1: the feedback snapshots of attachments (the scene colour / depth the water reads while drawing) show the left eye's layer in both eyes too
        for (int k = 0; k < nfeedback; k++) {
            Snap *sn = NULL;
            for (int j = 0; j < nsnaps; j++) if (snaps[j].key == feedback_tex[k] && snaps[j].copy.image && snaps[j].copy.stereo) sn = &snaps[j];
            if (!sn) continue;
            vk_end_pass();
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            VkImageCopy rg = {.srcSubresource = {sn->copy.aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sn->copy.aspect, 0, 0, 1},
                              .dstSubresource = {sn->copy.aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sn->copy.aspect, 0, 1, 1}, .extent = {sn->copy.width, sn->copy.height, 1}};
            vkCmdCopyImage(cb, sn->copy.image, VK_IMAGE_LAYOUT_GENERAL, sn->copy.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            vk_full_barrier(cb);
            st.rt_dirty = true;
            static int said;
            if (said++ < 4) LOG("[mvlake] feedback snapshot %ux%u: layer 1 := layer 0 (LARECOMP_SSHD_MV_LAKE_ALL)\n", sn->copy.width, sn->copy.height);
        }
    }
    for (int i = 0; i < pr->fi->ntex && nfeedback < 4; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        TexBackend *src = t ? t->backend : NULL;
        if (!src || !src->image || !src->stereo || t->width > 512 || t->height > 512 || is_attachment(t) || (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) continue;
        bool have = false;
        for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
        if (have) continue;
        static const VkComponentMapping id = {0};
        vk_end_pass();
        TexBackend *dst = snapshot_image(t, src);
        if (!dst->stereo) continue;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkImageCopy rg[2];
        for (int l = 0; l < 2; l++)
            rg[l] = (VkImageCopy){.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, (uint32_t)l, 1}, .extent = {src->width, src->height, 1}};
        vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 2, rg);
        vk_full_barrier(cb);
        feedback_tex[nfeedback] = t;
        feedback_view_arr[nfeedback] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, 2, id, src->aspect);
        feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, src->aspect);
        st.rt_dirty = true;
        static int said;
        if (said++ < 4) LOG("[mvlake] present %llu fs %016llx: %ux%u target read at the left eye's layer in both eyes\n", (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash, t->width, t->height);
    }
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static uint32_t ct_count;
static void ct_draw(Prog *pr, const char *what) {
    ct_pass_draws++;
    LOG("[ct] %s fs %016llx dt %d dw %d func %u sten %u blend %02x discard %d fragdepth %d a2c %d n %llu af %u ref %.3f rt", what, (unsigned long long)g_cur_fs_hash, st.ds[0], st.ds[1], st.ds[2], st.ds[3],
        st.color_state[0] & 0xff, pr->fi && pr->fi->msl && strstr(pr->fi->msl, "discard") != NULL, pr->fi && pr->fi->msl && strstr(pr->fi->msl, "gl_FragDepth") != NULL, st.ms[0xC] != 0,
        (unsigned long long)ct_count, st.color_state[2], (double)st.alpha_ref);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    for (const char *d = pr->fi && pr->fi->msl ? strstr(pr->fi->msl, "discard;") : NULL; d; d = strstr(d + 8, "discard;")) {
        const char *q = d;   // the compare in front of this kill, and the constant it compares with (maxwell cbN = NVN fragment buffer N - 3)
        while (q > pr->fi->msl && strncmp(q, "bool cmp = (", 12)) q--;
        unsigned cn = 0, ci = 0, cj = 0;
        char line[120];
        snprintf(line, sizeof line, "%.*s", (int)strcspn(q, ";"), q);
        const char *c = strstr(line, "cb");
        float v = -999.0f;
        if (c && sscanf(c, "cb%u[%u][%u]", &cn, &ci, &cj) == 3 && cn >= 3 && cn < 21 && st.ubuf[1][cn - 3].addr && st.ubuf[1][cn - 3].size >= ci * 16 + cj * 4 + 4)
            v = ((const float *)(uintptr_t)st.ubuf[1][cn - 3].addr)[ci * 4 + cj];
        LOG(" | kill %s => %g", line, (double)v);
    }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->stereo || d->stereo || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

static void mv_same_eyes_textures(Prog *pr);
static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && existing && existing->copy.stereo == src->stereo) {
                feedback_tex[nfeedback] = t;
                feedback_view_arr[nfeedback] = src->stereo && existing->copy.stereo ? vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, 2, id, sa) : VK_NULL_HANDLE;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            inv_ev("feedback snapshot of attachment %s (sampled while attached)", inv_name(t));
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, src->stereo && dst->stereo ? 2u : 1u}, .dstSubresource = {src->aspect, 0, 0, src->stereo && dst->stereo ? 2u : 1u},
                              .extent = {src->width, src->height, 1}};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_view_arr[nfeedback] = src->stereo && dst->stereo ? vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D_ARRAY, src->format, 0, 1, 0, 2, id, sa) : VK_NULL_HANDLE;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            st.rt_dirty = true;
        }
    mv_same_eyes_textures(pr);
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
#ifdef SKY_XR
    mo_last_ptr = s.ptr;
#endif
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint32_t drv[0x800 / 4] = {0};
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    rtp_read(RTP_CBUF, r.addr, size);
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    if (stage == 0 && (idx <= 1 || (idx >= 3 && idx <= 5)) && idx >= 0 && size <= 0x10000) {  // sshd-quest co-op: the retargeted bone palette of a Zelda draw, or the matrix of one of her rigid pieces in buffers 0 / 1 (runtime/coop/zelda_skin.c)
        static _Thread_local uint8_t zs_buf[0x10000];
        if (zskin_patch_cbuf(stage, idx, r.addr, r.size, zs_buf, sizeof zs_buf)) {
            uint64_t zn = r.size < size ? r.size : size;
            return ubo_span(vk_transient_copy(zs_buf, zn, 256), size);
        }
    }
    if (stage == 0 && idx >= 0 && idx < 4 && size <= 0x1000 && size >= 64) {  // sshd-quest VR: HUD depth (runtime/xr/xr_hud.c)
        static _Thread_local uint8_t hud_buf[0x1000];
        unsigned hw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0;
        unsigned hh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0;
        if (!g_screen_quad && xr_hud_patch_cbuf0(idx, (const void *)(uintptr_t)r.addr, size, hud_buf, sizeof hud_buf, hw, hh))
            return ubo_span(vk_transient_copy(hud_buf, size, 256), size);
    }
    if (stage == 0 && idx == 0 && size <= 0x1000 && !g_screen_quad) {  // sshd-quest VR: the main camera per eye (runtime/xr/xr_eye.c)
        static _Thread_local uint8_t eye_buf[0x1000];
        unsigned rw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0;
        unsigned rh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0;
        extern bool motion_jitter_cbuf0(void *buf, uint64_t size, unsigned rt_w, unsigned rt_h);  // temporal upscaling: sub-pixel jitter of the main camera
        extern bool motion_jitter_apply(void *buf, uint64_t size, int eye);
        extern bool motion_enabled(void);
        static int mot_on = -1;
        if (mot_on < 0) mot_on = motion_enabled();
        if (xr_eye_patch_cbuf0((const void *)(uintptr_t)r.addr, size, eye_buf, sizeof eye_buf, rw, rh)) {
            if (mot_on) motion_jitter_apply(eye_buf, size, 0);   // stereo temporal AA: the sub-pixel jitter on top of P * E (alternate-frame eyes)
            return ubo_span(vk_transient_copy(eye_buf, size, 256), size);
        }
        if (size >= 64 && xr_eye_near_depth_scale() > 0.0f && xr_eye_recognize((const void *)(uintptr_t)r.addr, size, rw, rh)) {   // flat / no eye transform: only the near plane
            memcpy(eye_buf, (const void *)(uintptr_t)r.addr, size);
            xr_eye_near_patch((float *)eye_buf);
            return ubo_span(vk_transient_copy(eye_buf, size, 256), size);
        }
        if (mot_on && size >= 28 * 4) {
            memcpy(eye_buf, (const void *)(uintptr_t)r.addr, size);
            unsigned jw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0;
            unsigned jh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0;
            if (motion_jitter_cbuf0(eye_buf, size, jw, jh)) return ubo_span(vk_transient_copy(eye_buf, size, 256), size);
        }
    }
    return ubo_span(guest_copy(r.addr, size), size);
}

// Guest heap as GPU buffers (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer. An import pins its
// pages - the driver faults in every page of the range - so what is imported is resident whether the game touched it
// or not, where Metal's newBufferWithBytesNoCopy leaves untouched pages alone. Importing the whole heap the game set up
// (SetHeapSize, ~3 GB) at the first draw put the process RSS at ~4.2 GB on Linux against ~1.1 GB on macOS. So two kinds:
//  - gmem_buf, the whole heap: only for shader global memory (LDG/STG, maxwell_gmem_base = HEAP_BASE: one SSBO the
//    shader indexes by guest address, which can't be split), made when a shader that uses it first runs, so compute
//    results land in guest memory.
//  - chunks (gch): vertex / index data (guest_direct) is read from 32 MB slices of the heap imported on first use, so
//    only the slices the game actually draws from get pinned.
// LARECOMP_VK_IMPORT_HEAP=1: import the whole heap at the first draw and serve everything from it (the old behaviour).
// LARECOMP_VK_NO_GMEM=1: no imports (global memory reads return zero, vertices / indices are copied).
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
static int gmem_off = -1;  // 1: imports unavailable or switched off
static bool gmem_failed;   // the whole-heap import failed (chunks may still work: they are far smaller)

static bool gmem_disabled(void) {
    if (gmem_off < 0) {
        gmem_off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
        const char *e = getenv("LARECOMP_VK_HOST_IMPORT");  // 0: no imports (the copy path), 1: imports whatever the RAM
        if (e && !atoi(e) && !gmem_off) { gmem_off = 1; LOG("[vk] guest heap import off (LARECOMP_VK_HOST_IMPORT=0): vertices / indices are copied\n"); }
#ifdef __ANDROID__
        // An import pins its pages: on a phone with less than 10 GB RAM the app was killed at the end of shader prep (LAS #708: the
        // whole ~3.2 GB heap pinned), and the Quest 3 (8 GB) ran out of memory continuing a save. Those use the copy path.
        // (device.c only enables the extension; every import goes through here.)
        if (!gmem_off && !(e && atoi(e))) {
            uint64_t ram = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
            if (ram < (10ull << 30)) {
                gmem_off = 1;
                LOG("[vk] guest heap import off: %llu MB RAM is under 10 GB (copy path; LARECOMP_VK_HOST_IMPORT=1 forces it on)\n", (unsigned long long)(ram >> 20));
            }
        }
#endif
    }
    return gmem_off;
}

// Host memory [HEAP_BASE + lo, + size) as a buffer (lo and size page multiples). Nothing stays allocated on failure.
static bool host_import(uint64_t lo, uint64_t size, VkBuffer *buf, VkDeviceMemory *mem) {
    void *host = (void *)(uintptr_t)(HEAP_BASE + lo);
    plat_commit(HEAP_BASE + lo, size);  // An external host-memory import must cover committed pages.
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = host};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, mem) != VK_SUCCESS) return false;
    vk_memory_allocated(size);
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, *mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, *buf, *mem, 0);
    return true;
}

static bool gmem_import(uint64_t size, const char *why) {
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(0, size, &buf, &mem)) return false;
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] whole guest heap imported (%s): %llu MB resident\n", why, (unsigned long long)(size >> 20));
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (guest_src re-imports in the eager mode)

// The whole heap for a shader's global memory (why: for the log - what made the first import).
static VkDescriptorBufferInfo gmem_info(const char *why) {
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!gmem_disabled() && !gmem_failed && want > gmem_size && !gmem_import(want, why)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        gmem_failed = true;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// Chunk c imports heap offsets [c * GCH_SIZE, + GCH_SIZE + GCH_TAIL). The tail overlaps the next chunk (its pages are
// shared, nothing is pinned twice), so a buffer starting near the end of a chunk is still served by it: only bindings
// longer than the tail that start late in a chunk fall back to copies. 32 MB: a smaller slice wastes less on pages the
// game never touched, a larger one imports less often (each import is an allocation the driver pins up front).
// Never destroyed before a reboot (vk_exec_reset): submitted work and vertex cache entries refer to them.
#define GCH_SHIFT 25
#define GCH_SIZE (1ull << GCH_SHIFT)
#define GCH_TAIL (8ull << 20)
#define GCH_N (HEAP_MAX >> GCH_SHIFT)
static struct { VkBuffer buf; VkDeviceMemory mem; bool bad; } gch[GCH_N];
static uint64_t gch_bytes;  // imported so far (the log)

static bool gch_import(uint64_t c) {
    uint64_t lo = c << GCH_SHIFT, len = GCH_SIZE + GCH_TAIL;
    if (len > HEAP_MAX - lo) len = HEAP_MAX - lo;
    if (!host_import(lo, len, &gch[c].buf, &gch[c].mem)) {
        gch[c].bad = true;  // (not retried at every draw)
        LOG("[vk] guest heap chunk %llu import failed: its vertices / indices are copied\n", (unsigned long long)c);
        return false;
    }
    gch_bytes += len;
    LOG("[vk] guest heap chunk %llu (offset %llu MB) imported for vertex / index data: %llu MB in chunks\n", (unsigned long long)c,
        (unsigned long long)(lo >> 20), (unsigned long long)(gch_bytes >> 20));
    return true;
}

// The zero-copy source of guest memory [addr, addr + size), addr >= HEAP_BASE: its buffer, and that buffer's heap
// offset *base. The whole-heap import when there is one, else the chunk holding addr (imported on first use). False:
// copy the data instead (outside the heap the game set up, a binding running past its chunk's tail, imports off or
// failed). Sources are page-aligned at both ends, so a page-rounded range inside the binding is inside the source too.
static bool guest_src(uint64_t addr, uint64_t size, VkBuffer *buf, uint64_t *base) {
    static int eager = -1;
    if (eager < 0) eager = getenv("LARECOMP_VK_IMPORT_HEAP") != NULL;
    if (gmem_disabled()) return false;
    if (eager && addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) {
        gmem_tried = kernel_heap_size();
        gmem_info("LARECOMP_VK_IMPORT_HEAP");
    }
    if (gmem_buf && addr + size <= HEAP_BASE + gmem_size) {  // (a shader made the whole import: one buffer for everything)
        *buf = gmem_buf;
        *base = 0;
        return true;
    }
    if (eager) return false;
    uint64_t lo = addr - HEAP_BASE, c = lo >> GCH_SHIFT, cb = c << GCH_SHIFT;
    if (lo >= HEAP_MAX || size > HEAP_MAX || lo + size > kernel_heap_size() || lo - cb + size > GCH_SIZE + GCH_TAIL) return false;
    if (!gch[c].buf && (gch[c].bad || !gch_import(c))) return false;
    *buf = gch[c].buf;
    *base = cb;
    return true;
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gmem_info("compute shader with global memory");  // (the whole-heap import, made on first use)
    gfast_info();
    if (!on || !gmem_buf) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    vkCmdCopyBuffer(cb, gmem_buf, gfast_buf, (uint32_t)m, cp);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    vkCmdCopyBuffer(cb, gfast_buf, gmem_buf, (uint32_t)gfast_n, back);
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
// Without imports (the Quest 3 and phones under 10 GB: gmem_disabled) there is no heap buffer to copy from, and every draw
// copied its vertices and scanned its indices for the copy size (Skyloft on the Quest 3: ~13 MB and ~740 draws a frame).
// There the entries are "staged": the written pages go through the submission's upload memory (one memcpy, one GPU copy
// each), so static geometry is uploaded once. They are refreshed at their first draw of a submission, not in vc_flush:
// see vc_staged_use. Linux / Android only track writes while imports are off (platform/linux.c).
// LARECOMP_VK_VCACHE_STAGED=0 / 1: off / on (default: on, except on Windows, where the copy path stays as it was).
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#ifdef __ANDROID__
#define VC_BUDGET (256ull << 20)      // (shared memory on a phone / headset)
#else
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
#endif
// (src / sbase: the imported chunk the copies are made from and its heap offset; src null: the whole-heap import, base 0)
// (staged: no import - the written pages are copied through upload memory; list / vol_seq: see vc_staged_use)
typedef struct { uint64_t lo, hi, used_seq, sbase, vol_seq, list, wgen; uint32_t gen, epoch; VkBuffer buf, src; VmaAllocation mem; bool gpu, staged, quiet; uint8_t *shadow; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
uint64_t vk_vcache_bytes(void) { return vc_bytes; }
// Bumped wherever guest memory may have changed between two draws as the game sees it: each command list the game
// submits (backend_execute), and the commands that write guest memory themselves. Staged entries ask the write
// tracking again when it moved (vc_staged_use).
static uint64_t vc_list_epoch = 1;
uint64_t prof_vc_conflicts, prof_vc_snapshots;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    free(e->shadow);
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
#if !defined(_WIN32)
    // Tracking by page protection and host-memory imports don't go together (platform/linux.c): only without imports.
    if (!gmem_disabled()) { pt_state = 0; LOG("[vk] no page write tracking (the guest heap is imported)\n"); return false; }
#endif
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    LOG("[vk] page write tracking on\n");
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

// A staged entry must give every draw what the copy path gave it: the guest memory as it is when the draw is executed
// from the game's command list (the copy path copied right there). The imported heap is read by the GPU later anyway,
// so vc_flush may refresh those entries at submission; a staged entry refreshed at submission showed a draw the bytes
// the game wrote AFTER submitting the draw's list, when a later list of the same Vulkan submission reused the buffer
// (Quest 3: the boot screen's backdrop in a random colour in about one start out of three). So:
//  - first use in a Vulkan submission: the pages written since the entry's last refresh are copied now (upload memory,
//    GPU copy in the upload buffer, which runs before every draw of the submission);
//  - a later use in the same game list: nothing has changed, served;
//  - a later use in another game list (vc_list_epoch moved): the write tracking is asked again. Pages written since the
//    refresh: the upload buffer cannot hold two versions, so this draw and the rest of the submission's draws from this
//    range are copied as before the cache (false), and the next submission refreshes the entry.
// Pages that are always reported (hot, platform/linux_write_track.inc) take the copy path from the second list on.
// LARECOMP_VK_VCACHE_VERIFY=1 (test): a CPU copy of what each staged entry holds, compared with the guest memory at
// every draw served from it; a difference is a write the tracking did not report ("[vk] vertex cache STALE").
static int vc_verify = -1;
uint64_t prof_vc_stale;
static bool vc_verified(VcEnt *e, const char *where) {
    if (vc_verify <= 0 || !e->shadow) return true;
    const uint8_t *mem = (const uint8_t *)(uintptr_t)(HEAP_BASE + e->lo);
    if (!memcmp(e->shadow, mem, e->hi - e->lo)) return true;
    uint64_t p = 0, np = (e->hi - e->lo) / VC_PAGE, nbad = 0, firstbad = ~0ull;
    for (; p < np; p++) if (memcmp(e->shadow + p * VC_PAGE, mem + p * VC_PAGE, VC_PAGE)) { nbad++; if (firstbad == ~0ull) firstbad = p; }
    prof_vc_stale++;
    static int said;
    if (said++ < 40) LOG("[vk] vertex cache STALE (%s): range %llx-%llx, %llu of %llu pages differ, first heap page %llu (page gen %u, entry gen %u, present %llu)\n", where,
                         (unsigned long long)e->lo, (unsigned long long)e->hi, (unsigned long long)nbad, (unsigned long long)np, (unsigned long long)(e->lo / VC_PAGE + firstbad),
                         vc_page_gen[e->lo / VC_PAGE + firstbad], e->gen, (unsigned long long)renderer_present_count());
    return false;
}

static bool vc_staged_use(VcEnt *e, uint64_t pend) {
    bool first = e->used_seq != pend;
    if (vc_verify < 0) vc_verify = getenv("LARECOMP_VK_VCACHE_VERIFY") != NULL;
    if (!first) {
        if (e->vol_seq == pend) return false;
        if (e->list == vc_list_epoch) { vc_verified(e, "same list"); return true; }
    }
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE, p0 = e->lo / VC_PAGE, p1 = e->hi / VC_PAGE;
    // Nothing to ask when the last query over this range reported no page and left the entry current (quiet), and no page
    // anywhere has been written or opened since (plat_write_gen): no page of the range can have a written mark, so no
    // other query (a texture check, an overlapping entry) can have taken one either. Static geometry takes this path at
    // every draw list (the query itself was ~1.5 us per range and list).
    uint64_t wg = plat_write_gen();
    if (e->quiet && e->gen && e->wgen == wg) {
        e->list = vc_list_epoch;
        if (first) { e->used_seq = pend; vc_verified(e, "first use, quiet"); }
        return true;
    }
    int n = plat_written_pages(HEAP_BASE + e->lo, e->hi - e->lo, pages, 4096, &pg);
    prof_vc_queries++;
    uint32_t g = ++vc_gen;
    e->quiet = n == 0, e->wgen = wg;
    if (n < 0 || n >= 4096) for (uint64_t p = p0; p < p1; p++) vc_page_gen[p] = g;  // (all)
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    if (n > 0) prof_vc_scan_pages += (uint64_t)n;
    e->list = vc_list_epoch;
    if (!first) {  // (stamps of other queries count too: a texture check or an overlapping entry took the written mark)
        for (uint64_t p = p0; p < p1; p++)
            if (vc_page_gen[p] > e->gen) { e->vol_seq = pend; e->quiet = false; prof_vc_conflicts++; return false; }
        vc_verified(e, "later list");
        return true;
    }
    if (vc_verify > 0 && !e->shadow) e->shadow = malloc(e->hi - e->lo);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (uint64_t p = p0; p < p1; p++) {  // runs of written pages: guest memory -> upload memory -> the entry
        if (e->gen && vc_page_gen[p] <= e->gen) continue;
        uint64_t q = p + 1;
        while (q < p1 && !(e->gen && vc_page_gen[q] <= e->gen)) q++;
        uint64_t len = (q - p) * VC_PAGE;
        VkSpan sp = vk_transient_copy((const void *)(uintptr_t)(HEAP_BASE + p * VC_PAGE), len, 16);
        VkBufferCopy one = {sp.off, p * VC_PAGE - e->lo, len};
        if (!cb) cb = vk_upload_cmd();
        vkCmdCopyBuffer(cb, sp.buf, e->buf, 1, &one);
        if (e->shadow) memcpy(e->shadow + (p * VC_PAGE - e->lo), sp.ptr, len);
        prof_vc_copied += len;
        p = q;
    }
    vc_verified(e, "first use");
    prof_vc_snapshots++;
    e->gen = g;
    e->used_seq = pend;
    return true;
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer src, uint64_t sbase, bool staged, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi && c->staged == staged) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi; e->sbase = sbase; e->staged = staged;
        e->src = src == gmem_buf ? VK_NULL_HANDLE : src;  // (null: the whole-heap import, which a grown heap replaces)
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (staged) {
        if (!vc_staged_use(e, pend)) { prof_vc_bypass++; return false; }
        prof_vc_hits++;
        *buf = e->buf;
        *off = addr - HEAP_BASE - lo;
        return true;
    }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

// (a query over pages nobody draws from is free on Windows; by page protection it would watch them: a fault at their next write)
#ifdef _WIN32
#define VC_QUERY_GAP 64
#else
#define VC_QUERY_GAP 0
#endif
static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + VC_QUERY_GAP * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE - e->sbase;  // (offset in the source buffer)
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo - e->sbase, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, p * VC_PAGE - e->lo, VC_PAGE};
        }
        if (nc) {
            vkCmdCopyBuffer(cb, e->src ? e->src : gmem_buf, e->buf, (uint32_t)nc, cp);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place from the chunk of the heap (guest_src) holding it - no per-draw copy, no
// index scan for the copy size. The game fences its CPU writes as on the Switch. Falls back to copies outside the heap,
// past a chunk's tail or without the import; LARECOMP_VK_COPY_VERTICES=1 forces copies.
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) {
        copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
#ifdef _WIN32
        MEMORYSTATUSEX memory = {.dwLength = sizeof memory};
        // WDDM charges another heap-sized commitment for this optional zero-copy import.
        if (!copy && GlobalMemoryStatusEx(&memory) && memory.ullAvailPageFile < kernel_heap_size() * 2 + (4ull << 30)) {
            copy = 1;
            LOG("[vk] using copied vertices to preserve Windows memory headroom\n");
        }
#endif
    }
    if (copy || addr < HEAP_BASE) return false;
    VkBuffer src;
    uint64_t base;
    if (!guest_src(addr, size, &src, &base)) {  // no import to read from: the staged cache, else the caller copies
        static int staged = -1;
        if (staged < 0) {
            const char *e = getenv("LARECOMP_VK_VCACHE_STAGED");
#ifdef _WIN32
            staged = e && atoi(e) != 0;
#else
            staged = !e || atoi(e) != 0;
#endif
        }
        uint64_t lo = addr - HEAP_BASE;
        return staged && lo < HEAP_MAX && size <= HEAP_MAX && lo + size <= kernel_heap_size() &&
               vcache_lookup(addr, size, VK_NULL_HANDLE, 0, true, buf, off);
    }
    if (vcache_lookup(addr, size, src, base, false, buf, off)) return true;
    *buf = src;
    *off = addr - HEAP_BASE - base;
    return true;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap imports (whole and chunks): their pages are replaced (re-imported on first use).
// Reboot (GPU idle, the guest stopped): every program, pipeline and module the old boot made goes. The tables used to be cleared and the
// objects left, so each in-place reboot leaked them all (as found in the sister project). What is still building stays leaked (its job holds the pointer),
// and so does a program a still-building pipeline was made from. Over the compute table, g_cs_tab, too.
static int cs_free_all(int *nkept);  // (compute programs, below)
static void exec_free_programs(void) {
    int nfree_p = 0, nfree_g = 0, nfree_c = 0, nkept = 0;
    for (int i = 0; i < PIPE_TAB; i++) {  // (pass 1: a pipeline still building pins its program)
        Pipe *pp = pipe_tab[i].pipe;
        if (pp && atomic_load(&pp->state) == 0 && pp->k.prog) pp->k.prog->keep = 1;
    }
    for (int i = 0; i < PIPE_TAB; i++) {
        Pipe *pp = pipe_tab[i].pipe;
        if (!pp) continue;
        if (atomic_load(&pp->state) == 0 || pp->prepared) { nkept++; continue; }
        if (pp->pipe) vkDestroyPipeline(g_vk.dev, pp->pipe, NULL);
        free(pp);
        nfree_g++;
    }
    for (int i = 0; i < PROG_TAB; i++) {
        Prog *p = prog_tab[i].prog;
        if (!p) continue;
        if (atomic_load(&p->state) == 0 || p->keep || p->prepared) { nkept++; continue; }   // (freeing a prepared one freed it once per slot: heap corruption)
        if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        for (int k = 0; k < 2; k++)
            if (p->set_layout[k]) { vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[k], NULL); set_layout_epoch++; }
        maxwell_free(p->vi);
        maxwell_free(p->fi);
        free(p);
        nfree_p++;
    }
    nfree_c = cs_free_all(&nkept);
    LOG("[vk] reboot: %d programs, %d pipelines, %d compute programs freed, %d prepared or still building kept\n", nfree_p, nfree_g, nfree_c, nkept);
}

static void reboot_forget_textures(void);   // (below, after the last of them is declared)
void vk_exec_reset(void) {
    reboot_forget_textures();
    exec_free_programs();
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    fs_hash_epoch++;
    g_cs_n = 0;  // (cs_free_all cleared the table)
    ss_forget();
    gcopy_gen++;
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
    gmem_failed = false;
    for (int i = 0; i < (int)GCH_N; i++) {
        if (gch[i].buf) {
            vkDestroyBuffer(g_vk.dev, gch[i].buf, NULL);
            vkFreeMemory(g_vk.dev, gch[i].mem, NULL);
        }
    }
    memset(gch, 0, sizeof gch);
    gch_bytes = 0;
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) { vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem); free(vc_tab[i].shadow); }
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    st_defaults();
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    bool mv_arr = slot >= 0 && slot < 32 && (stage == 0 || stage == 1) && ((mv_kmask[stage] >> slot) & 1);  // (2-layer image, sampler2DArray)
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            // A deferred depth copy can change which image owns this texture's
            // contents within the same frame. Cache the resolved source, not
            // the destination object (otherwise a shadow lookup can reuse old depth).
            NvnTexture *read_tex = naliases ? alias_read(e->tex) : e->tex;
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint8_t mty = (uint8_t)(st_->type | (mv_arr ? 0x40 : 0));
            uint32_t ms = (uint32_t)((((uintptr_t)read_tex >> 4) ^ vh ^ (uint64_t)mty * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == read_tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == mty && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                vk_mv_sample_array = mv_arr;
                view = vk_view(read_tex, &e->view, e->has_view, false, st_->type);
                vk_mv_sample_array = false;
                memo[ms].tex = read_tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = mty; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = mv_arr && feedback_view_arr[k] ? feedback_view_arr[k] : feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
        }
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) smp = vk_sampler(&((NvnSamplerDesc *)st.spool->entries)[tsc]);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

// Sets of this Vulkan submission by what they hold (programs with dynamic uniform buffers only): the layout and, per
// binding, buffer + range or sampler + view. A draw whose set would hold the same things gets the same set and only its
// own offsets - no allocation, no vkUpdateDescriptorSets (together 4.5 % of the game thread in Skyloft on the Quest 3,
// two sets a draw). Nothing lives past the submission, as before: views and buffers are only freed after it.
// LARECOMP_VK_SET_CACHE=0: every draw writes its own sets.
#define DSC_TAB 8192
#define DSC_KEYS (1u << 17)
static struct { uint64_t hash, seq; uint32_t koff, klen; VkDescriptorSet set; } dsc_tab[DSC_TAB];
static uint64_t dsc_keys[DSC_KEYS], dsc_seq;
static uint32_t dsc_nkeys, dsc_count;
uint64_t prof_dsc_hits, prof_dsc_new;

// dyn: where the set's dynamic offsets go (p->ndyn[set] of them), for a program with dynamic uniform buffers (p->dyn).
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii, uint32_t *dyn) {
    bool dynp = p->dyn && dyn;
    uint32_t dyn_at[32] = {0};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w;
    rs[65][1] = st.alpha_ref;
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            w[n].pImageInfo = &ii[n];
#ifdef SKY_XR
            if (mo_cap) mo_cap_image(b->binding, b->type, ii[n]);
#endif
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            w[n].pBufferInfo = &bi[n];
#ifdef SKY_XR
            if (mo_cap) mo_cap_add(b->binding, b->type, bi[n]);
#endif
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info(stage == 5 ? "compute shader with global memory" : "draw shader with global memory");
            w[n].pBufferInfo = &bi[n];
#ifdef SKY_XR
            mo_last_ptr = NULL;
            if (mo_cap) mo_cap_add(b->binding, b->type, bi[n]);
#endif
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != CBMV_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == CBMV_BUFFER_INDEX) {  // (multiview vertex shader) both eyes' camera rows
            bi[n] = cbmv_info(si);
#ifdef SKY_XR
            if (mo_cap) mo_cap_add(b->binding, b->type, bi[n]);
#endif
        } else if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
            bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else {
            float zero[8] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
#ifdef SKY_XR
        if (mo_cap && b->binding != CBMV_BUFFER_INDEX) mo_cap_add(b->binding, b->type, bi[n]);
#endif
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    uint64_t key[2 + MAX_BIND * 4], kh = 0;
    uint32_t nk = 0, slot = 0;
    static int cache_on = -1;
    if (cache_on < 0) { const char *e = getenv("LARECOMP_VK_SET_CACHE"); cache_on = !e || atoi(e) != 0; }
    if (dynp) {
        for (int i = 0; i < n; i++) {
            if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            dyn_at[w[i].dstBinding & 31] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
        for (int k = 0; k < p->ndyn[set]; k++) dyn[k] = dyn_at[p->dyn_bind[set][k]];
        if (cache_on) {
            uint64_t pend = vk_pending_seq();
            if (pend != dsc_seq) dsc_seq = pend, dsc_nkeys = 0, dsc_count = 0;
            key[nk++] = (uint64_t)(uintptr_t)layout;
            for (int i = 0; i < n; i++) {
                key[nk++] = (uint64_t)w[i].dstBinding << 32 | (uint32_t)w[i].descriptorType;
                if (w[i].pBufferInfo) {
                    key[nk++] = (uint64_t)(uintptr_t)w[i].pBufferInfo->buffer;
                    key[nk++] = w[i].pBufferInfo->offset;
                    key[nk++] = w[i].pBufferInfo->range;
                } else {
                    key[nk++] = (uint64_t)(uintptr_t)w[i].pImageInfo->sampler;
                    key[nk++] = (uint64_t)(uintptr_t)w[i].pImageInfo->imageView;
                    key[nk++] = (uint64_t)w[i].pImageInfo->imageLayout;
                }
            }
            kh = hash_words(0x9E3779B97F4A7C15ull, key, nk * 8);
            slot = (uint32_t)(kh ^ (kh >> 29)) & (DSC_TAB - 1);
            for (int probe = 0; probe < 8; probe++, slot = (slot + 1) & (DSC_TAB - 1)) {
                if (dsc_tab[slot].seq != pend) break;  // (free: first unused slot of this submission)
                if (dsc_tab[slot].hash == kh && dsc_tab[slot].klen == nk && !memcmp(&dsc_keys[dsc_tab[slot].koff], key, nk * 8)) {
                    prof_dsc_hits++;
                    return dsc_tab[slot].set;
                }
            }
        }
    }
    ds = vk_alloc_set(layout);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    if (nk && dsc_tab[slot].seq != dsc_seq && dsc_nkeys + nk <= DSC_KEYS && dsc_count < DSC_TAB / 2) {  // remembered (unless 8 probes found no free slot, or it is full)
        dsc_tab[slot].seq = dsc_seq, dsc_tab[slot].hash = kh, dsc_tab[slot].koff = dsc_nkeys, dsc_tab[slot].klen = nk, dsc_tab[slot].set = ds;
        memcpy(&dsc_keys[dsc_nkeys], key, nk * 8);
        dsc_nkeys += nk, dsc_count++;
    }
    prof_dsc_new++;
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { atomic_store(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    uint64_t pipe_t0 = plat_now_ns();
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    vk_shader_build_add(plat_now_ns() - pipe_t0);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    if (r != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", r);
}

static struct CsEnt { uint64_t addr; CsProg *cp; } g_cs_tab[1024];  // compute programs by code address

static int cs_free_all(int *nkept) {
    int n = 0;
    for (int i = 0; i < g_cs_n && i < (int)(sizeof g_cs_tab / sizeof g_cs_tab[0]); i++) {   // (each slot owns its program: one per code address, none prepared)
        CsProg *cp = g_cs_tab[i].cp;
        if (!cp) continue;
        if (atomic_load(&cp->p.state) == 0) { (*nkept)++; continue; }
        if (cp->pipe) vkDestroyPipeline(g_vk.dev, cp->pipe, NULL);
        if (cp->p.layout) vkDestroyPipelineLayout(g_vk.dev, cp->p.layout, NULL);
        if (cp->p.set_layout[0]) { vkDestroyDescriptorSetLayout(g_vk.dev, cp->p.set_layout[0], NULL); set_layout_epoch++; }
        maxwell_free(cp->si);
        free(cp);
        n++;
    }
    memset(g_cs_tab, 0, sizeof g_cs_tab);
    return n;
}

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++) if (tab[i].addr == ss->code_addr) return tab[i].cp;
    CsProg *cp = calloc(1, sizeof *cp);
    if (n >= (int)(sizeof g_cs_tab / sizeof g_cs_tab[0])) { static bool told; if (!told) { told = true; LOG("[compute] program table full (1024): programs are translated on every dispatch\n"); } }
    if (n < (int)(sizeof g_cs_tab / sizeof g_cs_tab[0])) { tab[n].addr = ss->code_addr; tab[n].cp = cp; g_cs_n = n + 1; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    pthread_mutex_lock(&translate_lock);
    uint64_t tr_t0 = plat_now_ns();
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, STAGE_COMPUTE, &k);
    vk_shader_build_add(plat_now_ns() - tr_t0);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    if (draw_must_wait(NULL)) build_compute(cp);
    else run_job(build_compute, cp);
    return cp;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    if (inv_active()) {
        vk_end_pass();
        inv_ev("DISPATCH %u x %u x %u", gx, gy, gz);
    }
    CsProg *cp = compute_program(st.program);
    if (cp && draw_must_wait(NULL)) wait_built(&cp->p.state);
    if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { stat_skipped++; return; }
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    mv_kmask[0] = mv_kmask[1] = 0;
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, gx, gy, gz);
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5);
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// ================================================================== sshd-quest VR HUD panel (runtime/xr/xr_hudpanel.h)
// In a stereo world frame the HUD (the draws into the main target from the first centred-ortho one on) goes to a transparent image of its own,
// hud_fake_tex (the main target's description, no guest memory), and the eye image stays HUD-less. The blend of those draws is turned into
// "over" with premultiplied colour (the game's colour blend, alpha ONE / ONE_MINUS_SRC_ALPHA): a HUD over nothing then holds exact colour and
// coverage, and the compositor does  eye * (1 - a) + hud.rgb  (present_hud.frag, a premultiplied blend). Additive blends keep alpha and add colour.
// A draw that reads the picture behind it (a blur of the scene) is not drawn there. Ends at the present (vk_hudpanel_frame_end).
extern int xr_view_state_int(void);
static int xr_view_state_int2(void) { return xr_view_state_int(); }
static NvnTexture hud_fake_tex;
static struct { NvnTexture *out_rt; bool redirect, fresh; uint32_t draws, skipped; uint64_t made_frame; bool said; NvnTexture *drop_rt; uint64_t kept_frame, text_last; uint32_t text_n; } hudp;
// Reboot (GPU idle): the game textures remembered across draws and frames are the old game's (device.c backend_reset has the rule, and the note on copies of these).
static void reboot_forget_textures(void) {
    nfeedback = 0;
    memset(feedback_tex, 0, sizeof feedback_tex), memset(feedback_view, 0, sizeof feedback_view), memset(feedback_view_arr, 0, sizeof feedback_view_arr);
    memset(snap_tex, 0, sizeof snap_tex), memset(snap_ok, 0, sizeof snap_ok);
    for (int i = 0; i < nsnaps; i++) snaps[i].key = NULL;   // (their images stay, to be reused)
    pose_swap_from = pose_swap_to = NULL;
    inv_ntex = 0, inv_tex_frame = -1;
    mv_npend = 0;
    mv_scene_depth = NULL;
    hudp.out_rt = hudp.drop_rt = NULL, hudp.redirect = hudp.fresh = false;
    hudp.kept_frame = hudp.text_last = 0, hudp.text_n = 0;
}

static void hud_redirect_begin(void) {
    NvnTexture *o = hudp.out_rt;
    if (!o) return;
    if (hudp.fresh) {
        if (hud_fake_tex.format && (hud_fake_tex.width != o->width || hud_fake_tex.height != o->height || hud_fake_tex.format != o->format)) {
            // (the output size or format changed: a new image; the old one goes with its backend when the texture is destroyed)
            backend_texture_destroyed(&hud_fake_tex);
            memset(&hud_fake_tex, 0, sizeof hud_fake_tex);
        }
        if (!hud_fake_tex.format) {
            hud_fake_tex = *o;
            hud_fake_tex.backend = NULL, hud_fake_tex.pool = NULL, hud_fake_tex.addr = 0, hud_fake_tex.pool_offset = 0, hud_fake_tex.stride = 0;
            hud_fake_tex.pending_rgba = NULL, hud_fake_tex.video_uploaded = false;
            hud_fake_tex.flags &= ~0x10u;  // (no linear read-back: there is no guest memory behind it)
            snprintf(hud_fake_tex.label, sizeof hud_fake_tex.label, "hud-panel");
        }
        TexBackend *fb = vk_tex(&hud_fake_tex, true);
        if (!fb || !fb->image) { hudp.redirect = false; xr_hudpanel_set_active(false); return; }
        vk_end_pass();
        // multiview: the scene target is a 2-layer image and the HUD pass runs with viewMask 3 only when EVERY attachment is 2-layer, so the panel image is
        // 2-layer too (the HUD is drawn into both layers with the same, unshifted camera block: the panel is the same for both eyes, placed by the compositor)
        TexBackend *ob = o->backend;
        if (g_vk.multiview && ob && ob->stereo && !fb->stereo) {
            if (vk_make_stereo(&hud_fake_tex)) fb = vk_tex(&hud_fake_tex, true);
            if (!fb || !fb->image || !fb->stereo) { hudp.redirect = false; xr_hudpanel_set_active(false); LOG("[xr_hudpanel] multiview: the panel image cannot be 2-layer: the HUD stays in the eye images\n"); return; }
        }
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, fb->stereo ? 2u : 1u};
        vkCmdClearColorImage(cb, fb->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        vk_full_barrier(cb);
        hudp.fresh = false;
        if (!hudp.said) {
            hudp.said = true;
            LOG("[xr_hudpanel] the HUD's draws go to their own %ux%u image (format %#x%s) from the first HUD draw of a world frame\n", fb->width, fb->height, o->format, fb->stereo ? ", 2 layers (multiview)" : "");
        }
    }
    st.rt.color[0] = &hud_fake_tex;
    st.rt.has_cview[0] = false;
    st.rt_dirty = true;
}

// The frame ends: the main target is bound again, and the HUD image is complete if anything was drawn into it.
void vk_hudpanel_frame_end(uint64_t frame) {
    if (hudp.redirect && st.rt.ncolor && st.rt.color[0] == &hud_fake_tex && hudp.out_rt) {
        st.rt.color[0] = hudp.out_rt;
        st.rt_dirty = true;
    }
    if (hudp.redirect && hudp.draws) hudp.made_frame = frame + 1;   // (+1: 0 means never)
    hudp.redirect = hudp.fresh = false;
    if (hudp.drop_rt) hudp.kept_frame = frame + 1;
    hudp.out_rt = hudp.drop_rt = NULL;
    xr_hudpanel_set_active(false);
}
// True when the frame (present count) drew a HUD image.
bool vk_hudpanel_ready(uint64_t frame) {
    TexBackend *b = hud_fake_tex.backend;
    return hudp.made_frame == frame + 1 && b && b->image;
}
// True when the frame's HUD is reading text that was not redrawn: the quad keeps showing the last image.
bool vk_hudpanel_kept(uint64_t frame) { return hudp.kept_frame == frame + 1; }
// Reading text hardly changes from frame to frame and the panel is head-locked, so it is redrawn every third frame only (LARECOMP_SSHD_XR_TEXT_EVERY, 1 = every
// frame): the panel's own pass, clear and copy are what it costs. The first frame of a text is always drawn.
static bool hud_text_skip_frame(void) {
    static int every = -1;
    if (every < 0) { const char *e = getenv("LARECOMP_SSHD_XR_TEXT_EVERY"); every = e ? atoi(e) : 3; if (every < 1) every = 1; if (every > 6) every = 6; }
    extern uint64_t renderer_present_count(void);
    const uint64_t now = renderer_present_count();
    hudp.text_n = now - hudp.text_last > 2 ? 0 : hudp.text_n + 1;
    hudp.text_last = now;
    extern bool xr_view_text_live(void);
    if (xr_view_text_live()) hudp.text_n = 0;   // (a window opening, typing, turning a page or closing is drawn at once: no stale or half-typed box stays up)
    return hudp.text_n % (uint32_t)every != 0;
}
bool vk_hudpanel_image(uint64_t *image, uint32_t *w, uint32_t *h, int *fmt, uint64_t *frame) {
    TexBackend *b = hud_fake_tex.backend;
    if (!hudp.made_frame || !b || !b->image) return false;
    *image = (uint64_t)(uintptr_t)b->image, *w = b->width, *h = b->height, *fmt = (int)b->format, *frame = hudp.made_frame - 1;
    return true;
}
// Panes of the 2D layout (centred ortho, unit quad x a diagonal model matrix in cbuf 0 rows 4 and 5). Returns 0 (anything else),
// 1: a letterbox bar (the whole layout's width, no more than a quarter of its height, flush with the top or bottom edge: the talk / cutscene bars
// 812 x 30 and Z-targeting's; untextured), 2: a pane over the whole screen (fade, flash, wipe; textured or not, unless it samples a picture the
// game rendered: that one is the message box's scene copy, handled below). Stereo only, and not on menus or the 3D-screen mode (flat pictures).
// No black bars in VR. In the eye pictures and on the HUD panel a bar is a strip across the view; a fade has to cover the whole eye.
static int hud_flat_pane(Prog *pr) {
    extern bool vk_stereo_on(void);
    if (!vk_stereo_on() || !pr || !pr->fi || !st.ubuf[0][0].addr || st.ubuf[0][0].size < 24 * 4 || xr_view_screen_mode()) return 0;
    const float *u = (const float *)(uintptr_t)st.ubuf[0][0].addr;
    if (!(u[0] > 1e-4f && fabsf(u[5]) > 1e-4f && u[1] == 0 && u[3] == 0 && u[4] == 0 && u[7] == 0 && u[12] == 0 && u[13] == 0 && u[14] == 0 && u[15] == 1)) return 0;
    if (u[0] > 0.02f || fabsf(u[5]) > 0.02f || u[17] != 0 || u[20] != 0) return 0;   // (a layout in pixels, no rotation)
    const float hw = 1.0f / u[0], hh = 1.0f / fabsf(u[5]);
    const float x0 = fminf(u[19], u[19] + u[16]), x1 = fmaxf(u[19], u[19] + u[16]), y0 = fminf(u[23], u[23] + u[21]), y1 = fmaxf(u[23], u[23] + u[21]);
    if (x0 > -hw + 1 || x1 < hw - 1) return 0;
    if (y0 <= -hh + 1 && y1 >= hh - 1) {
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            TexBackend *b = t ? (TexBackend *)t->backend : NULL;
            if (b && b->scalable) return 0;
        }
        return 2;
    }
    return !pr->fi->ntex && y1 - y0 <= 0.5f * hh && (y1 >= hh - 1 || y0 <= -hh + 1) ? 1 : 0;
}
// A HUD draw that samples the picture behind it would paint the scene, opaque, onto the panel.
// The extra "no scene copy" rule (below) only runs in cutscenes / conversations, where the ghost was seen: in play the HUD's own draws may sample screen-shaped render targets too (the first guard
// dropped the whole HUD on the Quest 3: "HUD images 0").
static bool hud_scene_copy_guard(void) {
    extern int xr_view_state_int(void);
    int s = xr_view_state_int();   // XV_CUTSCENE 1, XV_TALK 6
    return s == 1 || s == 6;
}
static bool hud_reads_picture(Prog *pr) {
    for (int i = 0; i < pr->fi->ntex && i < 64; i++)
{
            NvnTexture *so = shader_texture_object(1, &pr->fi->tex[i]);
            if (so == hudp.out_rt) return true;
            // any 16:9 render target the HUD pass samples is the SCENE in some form (a cutscene's blur / fade / depth-of-field copy of it): the panel holds 2D HUD only, never a scene copy (seen in a
            // Quest 3 talk screenshot: a ghost Zelda face in the HUD quad)
            TexBackend *sb = so ? (TexBackend *)so->backend : NULL;
            if (sb && sb->scalable && hud_scene_copy_guard()) return true;
        }
    return false;
}
// A draw with the HUD's matrix that samples a per-eye picture of the scene, while playing, is either another screen warp like the under-water one
// (screen_warp_skip) or a frosted backdrop: it is shrunk with the HUD. Each program is named once, so a log from play finds the next one.
static void hud_picture_reader_note(Prog *pr) {
    static uint64_t done[16];
    static int nd;
    if (!pr->fi || nd >= 16) return;
    for (int i = 0; i < nd; i++) if (done[i] == g_cur_fs_hash) return;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        TexBackend *b = t ? (TexBackend *)t->backend : NULL;
        if (b && b->stereo && b->scalable && t->width >= 256) {
            done[nd++] = g_cur_fs_hash;
            LOG("[warp-unknown] present %llu: a HUD-matrix draw samples a per-eye scene picture %ux%u (fs %016llx)\n", (unsigned long long)renderer_present_count(), t->width, t->height, (unsigned long long)g_cur_fs_hash);
            return;
        }
    }
}
// The blend of a draw into the panel image (see above): alpha factors from the colour blend's destination factor.
static void hud_panel_blend(uint8_t *b) {
    if (b[2] == 2) b[3] = 1, b[4] = 2;           // additive (dst ONE): colour adds, the panel's alpha stays
    else b[3] = 2, b[4] = b[2] == 1 ? 1 : 6;     // "over": alpha ONE, ONE_MINUS_SRC_ALPHA (a replace, dst ZERO, keeps ZERO)
    b[6] = 1;
}

static void draw_(CmdRec *r, bool indexed);
static bool g_hand_tint_on; static uint8_t g_hand_tint_b[8]; static float g_hand_tint_c[4]; static uint32_t g_hand_tint_cs;
static void linear_rt_writeback(void);
static VkImageView raw_view(TexBackend *b);
#include "exec_motion.inc"  // Quest Application SpaceWarp: the motion vector / depth pass (the moving draws again with last frame's matrices)
#include "exec_pose.inc"  // co-op pose replay: the partner's Link, from the bone matrices of this player's own
#include "exec_bosskey.inc"  // VR: the small copy of the boss lock and key at the hand
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    if (rtp_on()) rtp_exec_draw_(r);
    draw_(r, indexed);
    if (g_hand_tint_on) { g_hand_tint_on = false; st.color_state[0] = g_hand_tint_cs; memcpy(st.blend[0], g_hand_tint_b, 8); memcpy(st.blend_color, g_hand_tint_c, 16); }
    const uint64_t moved0 = st.ubuf[0][0].addr, moved3 = st.ubuf[0][3].addr;   // (what the draw used: first person may have put this piece in a hand)
    xr_body_after_draw();   // (first person: the arm mask's palette copy goes back to the game's, so the co-op capture below sees his whole body)
    pose_moved0 = moved0 != st.ubuf[0][0].addr ? moved0 : 0, pose_moved3 = moved3 != st.ubuf[0][3].addr ? moved3 : 0;
    Prog *drawn = g_pose_prog;
    pose_after_draw(r, indexed);
    bosskey_after_draw(drawn, r, indexed);
    linear_rt_writeback();
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
static bool camscan_env(void) { static int on = -1; if (on < 0) on = getenv("LARECOMP_SSHD_CAMSCAN") != NULL; return on; }  // (was a getenv per draw: 2 % of the Quest game thread)
static void draw_inner(CmdRec *r, bool indexed);
// The hash of a fragment program's first 0x200 code bytes (fs: its code address, not 0). It was hashed again at every
// change of program - most draws, twice (here and in draw_inner): 6.6 % of the game thread in Skyloft on the Quest 3.
// Now kept per code address, as prog_tab keeps the translated program per code address (the game does not rewrite a
// program in place). Still checked: the first 32 hashed bytes must be the same, every entry is hashed again after 256
// presents, and a reboot (vk_exec_reset) forgets them all.
static uint64_t fs_code_hash(uint64_t fs) {
    static struct { uint64_t fs, hash, frame; uint8_t guard[32]; } tab[1024];
    uint64_t now = (renderer_present_count() >> 8) + (fs_hash_epoch << 40);
    uint32_t slot = (uint32_t)(((fs >> 3) * 0x9E3779B97F4A7C15ull) >> 54);
    const void *code = (const void *)(uintptr_t)(fs + 0x30);
    if (tab[slot].fs == fs && tab[slot].frame == now && !memcmp(tab[slot].guard, code, sizeof tab[slot].guard)) return tab[slot].hash;
    tab[slot].fs = fs, tab[slot].frame = now;
    memcpy(tab[slot].guard, code, sizeof tab[slot].guard);
    return tab[slot].hash = hmix(1469598103934665603ull, code, 0x200);
}
// The game's bloom: the draw that adds the blurred 480x270 glow onto the scene (fragment hash 8e6c006313fee204, found by the pass dump,
// docs/visual-options.md). Settings > Video > Bloom: Off skips it, Low adds it at a third of the strength (a constant-colour src factor), Normal leaves it.
static void draw_(CmdRec *r, bool indexed) {
    extern int bloom_mode(void);  // runtime/hle/postfx.c: BLOOM_OFF / LOW / NORMAL
    static uint64_t last_fs, last_hash;
    int bm = (st.program && st.program->stages[1].code_addr) ? bloom_mode() : 2;
    if (bm != 2) {
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) { last_fs = fs; last_hash = fs_code_hash(fs); }
        if (last_hash == 0x8e6c006313fee204ull) {
            if (bm == 0) { stat_skipped++; return; }
            uint8_t sb[8]; float sc[4];
            memcpy(sb, st.blend[0], 8); memcpy(sc, st.blend_color, 16);
            st.blend[0][1] = 0x61; st.blend_color[0] = st.blend_color[1] = st.blend_color[2] = st.blend_color[3] = 0.35f;
            draw_inner(r, indexed);
            memcpy(st.blend[0], sb, 8); memcpy(st.blend_color, sc, 16);
            return;
        }
    }
    draw_inner(r, indexed);
}
// VR: particles of the Skyward Strike on the drawn sword (runtime/xr/xr_fx.c). An instanced draw whose instances carry model -> view rows (float4 attributes 2..4, one per instance): its
// instance stream is copied, the sword's particles moved in the copy, and the copy bound for this draw.
static struct { uint32_t stream; uint64_t size; uint8_t *data; } g_fxvb;
static void fx_particles_draw(CmdRec *r, bool indexed) {
    g_fxvb.data = NULL;
    if (st.nattrib < 5) return;
    int off[6] = {-1, -1, -1, -1, -1, -1};
    uint32_t stream = 0;
    for (int k = 0; k < 6 && 2 + k < st.nattrib && 2 + k < 16; k++) {
        const uint32_t q = st.attrib[2 + k], fmt = q & 0xFF, s = (q >> 8) & 0x1F;
        if (!fmt || s >= 16 || (k && s != stream) || vertex_format(fmt) != VK_FORMAT_R32G32B32A32_SFLOAT) { if (k < 3) return; break; }
        stream = s, off[k] = (int)(q >> 13);
    }
    if (stream >= (uint32_t)st.nstream || st.stream[stream][1] != 1) return;
    if (off[5] < 0) off[3] = off[4] = -1;
    const uint32_t stride = st.stream[stream][0];
    const uint32_t count = indexed ? (uint32_t)r->x[6] : (uint32_t)r->x[4], base = indexed ? (uint32_t)r->x[5] : (uint32_t)r->x[3];
    const Range v = st.vbuf[stream];
    static uint8_t copy[0x10000];
    if (!stride || !count || count > 256 || !v.addr) return;
    for (int k = 0; k < 6; k++) if (off[k] >= 0 && (uint32_t)off[k] + 16 > stride) return;
    const uint64_t end = (uint64_t)(base + count) * stride;
    if (end > v.size || end > sizeof copy) return;
    rtp_read(RTP_VERTEX, v.addr, end);
    memcpy(copy, (const void *)(uintptr_t)v.addr, end);
    const Range c = st.ubuf[0][0];
    const float *cam = c.addr && c.size >= 64 ? (const float *)(uintptr_t)c.addr : NULL;
    if (xr_fx_particles(copy + (size_t)base * stride, stride, count, off, cam)) g_fxvb.stream = stream, g_fxvb.size = end, g_fxvb.data = copy;
}
static void draw_inner(CmdRec *r, bool indexed) {
    g_pose_prog = NULL;
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { stat_skipped++; return; }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    fkey.alpha_func = st.color_state[2] < 8 ? st.color_state[2] : 0;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    // SRC1 factors consume a second fragment output at location 0, index 1.
    // Treating it as MRT location 1 leaves the blend mask undefined (SSHD eyes).
    if ((st.color_state[0] & 1) && st.rt.ncolor == 1) {
        const uint8_t *b = st.blend[0];
        for (int i = 1; i <= 4; i++)
            if (b[i] >= 0x10 && b[i] <= 0x13) fkey.dual_source = true;
        if (fkey.dual_source) fkey.rt_kind[1] = fkey.rt_kind[0];
    }
    bool wait = draw_must_wait(st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth);
    uint32_t mvm = g_mv_stereo ? rt_mv_mask(NULL) : 0;  // multiview stereo: this draw is drawn once for both eyes
    uint32_t dbg_dup = 0;
    mv_kmask[0] = mv_kmask[1] = 0;
    int mvdbg = mv_dbg();
    vkey.multiview = fkey.multiview = mvm != 0 && !(mvdbg & 1);
    if (vkey.multiview && (mvdbg & 8)) vkey.multiview = 2;  // (debug) CBMV read without gl_ViewIndex
    if (vkey.multiview && (mvdbg & 16)) vkey.multiview = 3;  // (debug) CBMV declared and touched, cb3 read as before
    if (vkey.multiview && (mvdbg & 256)) vkey.multiview = 0;   // (debug) only the fragment key says multiview
    if (mvm && (mvdbg & 512)) fkey.multiview = 0;              // (debug) only the vertex key
    if (mvm && (mvdbg & 1024)) { vkey.multiview = fkey.multiview = 0; dbg_dup = 0x80000000u; vkey.mv_tex = fkey.mv_tex = dbg_dup; }   // (debug) a second Prog of the same code, nothing else
    {   // (debug) LARECOMP_SSHD_MV_NOVS=<vs code addr hex>,...: those vertex programs read cb3 (no CBMV); LARECOMP_SSHD_MV_NOVS_CYCLE=<present frame>: from there every 200
        // presents only the next one of the list is excluded (the last period: none)
        static uint64_t nov[16];
        static int nnov = -1;
        static long ncyc = -2;
        if (nnov < 0) {
            nnov = 0;
            for (const char *p = getenv("LARECOMP_SSHD_MV_NOVS"); p && *p && nnov < 16;) { nov[nnov++] = strtoull(p, (char **)&p, 16); while (*p == ',') p++; }
            ncyc = getenv("LARECOMP_SSHD_MV_NOVS_CYCLE") ? atol(getenv("LARECOMP_SSHD_MV_NOVS_CYCLE")) : -1;
        }
        uint64_t vsa = st.program->stages[0].code_addr;
        for (int i = 0; vkey.multiview && i < nnov; i++) {
            bool on = ncyc < 0 ? true : (long)renderer_present_count() >= ncyc && (((long)renderer_present_count() - ncyc) / 200) % (nnov + 1) == i;
            if (on && nov[i] == vsa) vkey.multiview = 0;
        }
    }
    if (vkey.multiview == 1) {
        int tm = mv_texgen_mode(st.program->stages[0].code_addr);
        vkey.mv_cb4 = tm == 2 || (tm == 1 && mv_texgen_draw());
        if (!vkey.mv_cb4 && mv_ptex_draw()) vkey.mv_cb4 = 2;
    }
    {   // (debug) 64: multiview shaders only for draws into the presented target, 128: only for the others
        bool pres = st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]);
        if (vkey.multiview && ((mvdbg & 64) && !pres)) vkey.multiview = 0;
        if (vkey.multiview && ((mvdbg & 128) && pres)) vkey.multiview = 0;
    }
    Prog *pr = get_program(st.program, &vkey, &fkey, wait);
    if (pr && wait) wait_built(&pr->state);
    if (!pr || atomic_load(&pr->state) != 1) { stat_skipped++; return; }
    g_pose_prog = pr;  // (for the co-op pose replay: pose_after_draw, also when first person then skips the draw)
    if (mvm) {  // the textures of this draw that are 2-layer images: their samplers become arrays (a second variant of the program)
        uint32_t vm = mv_slot_mask(0, pr->vi), fm = mv_slot_mask(1, pr->fi);
        if (mvdbg & 2) vm = fm = 0;
        if (vm | fm) {
            vkey.mv_tex = vm, fkey.mv_tex = fm;
            pr = get_program(st.program, &vkey, &fkey, wait);
            if (pr && wait) wait_built(&pr->state);
            if (!pr || atomic_load(&pr->state) != 1) { stat_skipped++; return; }
            mv_kmask[0] = vm, mv_kmask[1] = fm;
        }
    }
    g_mirror_w = 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && t0->width == st.rt.color[0]->width && t0->height == st.rt.color[0]->height;
        }
        if (mirror_draw(composite)) {
            vkey.flip_x = fkey.flip_x = true;
            pr = get_program(st.program, &vkey, &fkey, wait);
            if (pr && wait) wait_built(&pr->state);
            if (!pr || atomic_load(&pr->state) != 1) { stat_skipped++; return; }
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            last_hash = fs ? fs_code_hash(fs) : 0;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { stat_skipped++; return; }
        {   // LARECOMP_SKIP_FSHASH_AT="from-to:hash;from-to:hash" (research): skip that fragment shader's draws only between those present frames
            static struct { uint64_t from, to, hash; } at[24];
            static int nat = -1;
            if (nat < 0) {
                nat = 0;
                const char *e = getenv("LARECOMP_SKIP_FSHASH_AT");
                for (const char *p = e; p && *p && nat < 24;) {
                    unsigned long long a, b, h;
                    int n = 0;
                    if (sscanf(p, "%llu-%llu:%llx%n", &a, &b, &h, &n) != 3) break;
                    at[nat].from = a, at[nat].to = b, at[nat].hash = h, nat++;
                    p += n;
                    while (*p == ';' || *p == ',') p++;
                }
            }
            if (nat) {
                uint64_t pc = renderer_present_count();
                for (int i = 0; i < nat; i++) if (last_hash == at[i].hash && pc >= at[i].from && pc < at[i].to) { stat_skipped++; return; }
            }
        }
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) { stat_skipped++; return; }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        if (dof_skip(last_hash)) { stat_skipped++; return; }
        if (screen_warp_skip(last_hash)) { stat_skipped++; return; }
        if (haze_skip(last_hash)) { stat_skipped++; return; }
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
        extern void sshd_camscan_draw(int stage, const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h);  // runtime/xr/camscan.c
        sshd_camscan_draw(0, (const uint64_t *)st.ubuf[0], 18, last_hash, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0,
                          st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0);
        if (camscan_env()) {  // (research: which constant buffers this program's vertex shader reads)
            static uint64_t told_v[256]; static int ntold_v;
            bool t = false;
            for (int i = 0; i < ntold_v; i++) if (told_v[i] == last_hash) t = true;
            if (!t && ntold_v < 256) {
                told_v[ntold_v++] = last_hash;
                LOG("[camscan] fs %016llx vs cbuf_mask %#x sizes", (unsigned long long)last_hash, pr->vi->cbuf_mask);
                for (int k = 0; k < 18; k++) if ((pr->vi->cbuf_mask >> k) & 1) LOG(" c%d:%u", k, (unsigned)pr->vi->cbuf_size[k]);
                LOG("\n");
            }
        }
        if (camscan_env())  // (research: geometry / tessellation stages' constant buffers too)
            for (int sg = 2; sg <= 4; sg++)
                if (st.program->stages[sg].code_addr) {
                    static uint64_t told[64]; static int ntold;
                    bool t = false;
                    for (int i = 0; i < ntold; i++) if (told[i] == (last_hash ^ (uint64_t)sg)) t = true;
                    if (!t && ntold < 64) { told[ntold++] = last_hash ^ (uint64_t)sg; LOG("[camscan] fs %016llx has stage %d\n", (unsigned long long)last_hash, sg); }
                    sshd_camscan_draw(sg, (const uint64_t *)st.ubuf[sg], 18, last_hash, 0, 0);
                }
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_count = (uint32_t)r->x[2], ct_draw(pr, "draw");
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    {   // sshd-quest temporal foundation (runtime/nvn/vulkan/motion.c, off unless fsr3 upscaling / frame generation / MV debug is on)
        extern bool motion_enabled(void);
        extern void motion_draw(NvnTexture *color, NvnTexture *depth, const void *u0, uint64_t u0size, uint64_t fs_hash);
        static int mot_on = -1;
        if (mot_on < 0) mot_on = motion_enabled();
        if (mot_on) motion_draw(st.rt.ncolor ? st.rt.color[0] : NULL, st.rt.depth, (const void *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, g_cur_fs_hash);
    }
    {   // sshd-quest visual stack hook (runtime/nvn/vulkan/vfx.c, off unless enabled): runs the effects before the HUD's first draw
        extern bool vfx_enabled(void);
        extern void vfx_draw(NvnTexture *color, NvnTexture *depth, const void *u0, uint64_t u0size, uint64_t fs_hash);
        static int vfx_on = -1;
        if (vfx_on < 0) vfx_on = vfx_enabled();
        if (vfx_on) vfx_draw(st.rt.ncolor ? st.rt.color[0] : NULL, st.rt.depth, (const void *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, g_cur_fs_hash);
    }
    {   // light direction finder (research, vfx.c): LARECOMP_VFX_LIGHTSCAN=<present>,...
        static int ls_on = -1;
        if (ls_on < 0) ls_on = getenv("LARECOMP_VFX_LIGHTSCAN") != NULL;
        if (ls_on) { extern void vfx_lightscan(const uint64_t *ub, uint64_t fs_hash); vfx_lightscan((const uint64_t *)st.ubuf, g_cur_fs_hash); }
    }
    {   // LARECOMP_SSHD_HUD_DRAWLOG=<present>: every draw of that present into a target of the main size: redirected or not, the target's layers, the camera block's first rows
        static long at = -2, at2 = -1;
        static int n;
        if (at == -2) { const char *e = getenv("LARECOMP_SSHD_HUD_DRAWLOG"); at = e ? atol(e) : -1; if (e && strchr(e, ',')) at2 = atol(strchr(e, ',') + 1); }
        extern uint64_t renderer_present_count(void);
        if (at >= 0 && ((long)renderer_present_count() == at || (long)renderer_present_count() == at2) && n < 800 && st.rt.ncolor && st.rt.color[0] && st.ubuf[0][0].addr && st.ubuf[0][0].size >= 64) {
            const float *u = (const float *)(uintptr_t)st.ubuf[0][0].addr;
            TexBackend *tb = (TexBackend *)st.rt.color[0]->backend;
            n++;
            LOG("[hudlog] #%d rt %ux%u%s%s redirect %d state %d cbuf0 %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f | %.1f %.1f %.1f %.1f size %llu\n", n, st.rt.color[0]->width, st.rt.color[0]->height, tb && tb->stereo ? " 2-layer" : "",
                st.rt.color[0] == &hud_fake_tex ? " HUDTEX" : "", (int)hudp.redirect, xr_view_state_int2(), u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[12], u[13], u[14], u[15], (unsigned long long)st.ubuf[0][0].size);
        }
    }
    const int flat_pane = hud_flat_pane(pr);
    if (flat_pane == 1) {
        static int said;
        if (!said++) LOG("[bars] letterbox bars are not drawn in VR\n");
        stat_skipped++;
        return;
    }
    if (flat_pane == 2 || g_screen_warp) {   // over the whole eye picture with its own matrices: never on the HUD panel, never shrunk with the HUD
        g_screen_quad = true;
        static int said;
        if (flat_pane == 2 && !said++) LOG("[bars] a full-screen pane (fade / flash) covers the whole eye\n");
        if (hudp.redirect && st.rt.ncolor && st.rt.color[0] == &hud_fake_tex && hudp.out_rt) st.rt.color[0] = hudp.out_rt, st.rt_dirty = true;   // (the next HUD draw goes to the panel again)
    } else
    {   // sshd-quest VR HUD panel (runtime/xr/xr_hudpanel.c): after the visual stack (it works on the scene image), the HUD's draws go to their own image
        if (hudp.drop_rt) {
            if (st.rt.ncolor && st.rt.color[0] == hudp.drop_rt) { stat_skipped++; return; }
        } else if (hudp.redirect) {
            if (st.rt.ncolor && st.rt.color[0] == hudp.out_rt) hud_redirect_begin();
        } else if (xr_hudpanel_enabled() && st.rt.ncolor && st.rt.color[0] && st.rt.color[0] != &hud_fake_tex && st.ubuf[0][0].addr &&
                   xr_hudpanel_trigger((const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, st.rt.color[0]->width, st.rt.color[0]->height)) {
            xr_hudpanel_set_frame_text(xr_hudpanel_reading());
            if (xr_hudpanel_frame_text() && hud_text_skip_frame()) { hudp.drop_rt = st.rt.color[0]; stat_skipped++; return; }
            hudp.out_rt = st.rt.color[0], hudp.redirect = hudp.fresh = true, hudp.draws = hudp.skipped = 0;
            xr_hudpanel_set_active(true);
            hud_redirect_begin();
        }
        if (hudp.redirect && st.rt.ncolor && st.rt.color[0] == &hud_fake_tex) {
            if (hud_reads_picture(pr)) { hudp.skipped++; stat_skipped++; return; }
            if (pr->fi && pr->fi->ntex == 0) { hudp.skipped++; stat_skipped++; return; }   // (solid panes smaller than the screen: never on the panel; they showed as black boxes since it writes alpha)
            hudp.draws++;
        } else if (!hudp.redirect && pr && st.ubuf[0][0].addr && st.ubuf[0][0].size >= 64 && st.rt.ncolor && st.rt.color[0] && xr_eye_active() && !xr_view_screen_mode()) {
            // In-eye HUD (no panel) in conversations / cutscenes: the message window's frosted backdrop is a full-screen pane that samples a
            // copy of the scene. The in-eye HUD is scaled toward the centre for VR (xr_hud.c), which would shrink that pane into a second, smaller
            // scene with a black edge (seen on a Quest 3). Not drawn in VR: the box keeps its own panel.
            static int nocopy = -1;
            if (nocopy < 0) { const char *e = getenv("LARECOMP_SSHD_HUD_EYE_NOCOPY"); nocopy = !(e && atoi(e) == 0); }
            extern int xr_hud_match_eye(int eye, const float *u, uint64_t size, unsigned rt_w, unsigned rt_h, float *p00, float *eye_x);
            float p00, ex;
            if (nocopy && xr_hud_match_eye(0, (const float *)(uintptr_t)st.ubuf[0][0].addr, st.ubuf[0][0].size, st.rt.color[0]->width, st.rt.color[0]->height, &p00, &ex) == 1) {
                hud_picture_reader_note(pr);
                if (hud_scene_copy_guard() && hud_reads_picture(pr)) { stat_skipped++; return; }
                // other solid panes smaller than the screen stay left out in the eye pictures, as before (letterbox bars and full-screen panes: above)
                if (pr->fi && pr->fi->ntex == 0) { stat_skipped++; return; }
            }
        }
    }
    {   // sshd-quest VR first person (runtime/xr/xr_body.c): Link's own head / hair / hat are not drawn (and the research log of the draws)
        XrBodyDraw bd;
        bd.n = 0;
        for (int i = 0; i < st.nattrib && i < 16; i++) {
            uint32_t a = st.attrib[i], fmt = a & 0xFF, stream = (a >> 8) & 0x1F;
            if (!(pr->vi->attr_mask & (1u << i)) || fmt == 0 || stream >= 16) continue;
            bd.a[bd.n].loc = (uint8_t)i, bd.a[bd.n].fmt = (uint8_t)fmt, bd.a[bd.n].off = a >> 13;
            bd.a[bd.n].stride = stream < (uint32_t)st.nstream ? st.stream[stream][0] : 0;
            bd.a[bd.n].base = st.vbuf[stream].addr, bd.a[bd.n].size = st.vbuf[stream].size;
            bd.n++;
        }
        bd.indexed = indexed;
        bd.count = (uint32_t)r->x[2];
        bd.first = indexed ? 0 : (uint32_t)r->x[1];
        bd.iaddr = indexed ? r->x[3] : 0;
        bd.itype = indexed ? (uint32_t)r->x[1] : 0;
        bd.base_vertex = indexed ? (int32_t)r->x[4] : 0;
        bd.small_view = st.rt.ncolor && st.rt.color[0] && xr_mirror_viewport(st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.rt.color[0]->width, st.rt.color[0]->height);
        xr_eye_mirror_draw(bd.small_view);
        if (bd.small_view) {   // (which scenes have this pass at all: a line per stage, again after 600 presents without it. His own
            static uint64_t last;   // reflection is judged for a floor at height 0, measured in B400 only: another stage here means a look at it)
            static char was[9];
            uint64_t now = renderer_present_count();
            char stage[9];
            xr_view_stage(stage);
            if (!last || now > last + 600 || strcmp(stage, was)) LOG("[mirror] the mirror floor's pass is drawn (stage %s, present %llu, viewport %.0f %.0f %.0f of %u)\n", stage, (unsigned long long)now, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.rt.color[0]->width);
            last = now;
            memcpy(was, stage, sizeof was);
        }
        if (!pose_drawing && zskin_draw((const uint64_t *)st.ubuf[0], &bd, g_cur_fs_hash, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0,
                                      st.rt.ncolor && st.rt.color[0] ? (st.rt.color[0]->height | 0x80000000u) : st.rt.depth ? st.rt.depth->height : 0)) {
            xr_body_note_skipped((const uint64_t *)st.ubuf[0], &bd, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0);
            stat_skipped++; return; }   // sshd-quest co-op: P2's Zelda skin (runtime/coop/zelda_skin.c; off unless LARECOMP_P2_SKIN=zelda)
        if (!pose_drawing && xr_body_hide_draw((const uint64_t *)st.ubuf[0], 18, g_cur_fs_hash,
                              st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0,
                              st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0, &bd)) { stat_skipped++; return; }
        if (!pose_drawing && zskin_hide_late(&bd)) { xr_body_after_draw(); stat_skipped++; return; }   // (the local Zelda's own hands stand in for Link's in first person)
        {   // debug (LARECOMP_SSHD_FP_HAND_TINT): a first-person hand drawn times a constant colour; draw() puts the blend state back
            extern bool xr_body_hand_tint(float rgba[4]);
            float tc[4];
            if (!pose_drawing && !g_hand_tint_on && xr_body_hand_tint(tc)) {
                g_hand_tint_on = true, g_hand_tint_cs = st.color_state[0];
                memcpy(g_hand_tint_b, st.blend[0], 8), memcpy(g_hand_tint_c, st.blend_color, 16);
                st.color_state[0] |= 1;
                st.blend[0][1] = 0x61, st.blend[0][2] = 1, st.blend[0][3] = 2, st.blend[0][4] = 1, st.blend[0][5] = 1, st.blend[0][6] = 1;   // src * constant colour, dst ZERO; alpha kept
                memcpy(st.blend_color, tc, 16);
            }
        }
    }
    // VR: the moon is a quad the game builds parallel to the SCREEN at the moon's view-space position. On a flat screen at 45 deg that is a round moon; in a headset
    // a plane-parallel disc away from the middle of the view is foreshortened (30 deg wide ahead, 25.7 deg at 34 deg off), so it changed shape and its edge slid
    // over the buildings behind it as the head turned (it looked as if the moon moved with the view). Its centre was already right. The quad is turned to
    // face the eye, upright in the world. Two draws: the disc (2000 units wide) and its glow (3500), both at 3716 units. LARECOMP_SSHD_SKY_FACE=0: as the game built it; =1: also without a headset (tests).
    if ((g_cur_fs_hash == 0xa2109f17127705e8ull || g_cur_fs_hash == 0xe9b84cc0aebb7adaull) && !indexed && (unsigned)r->x[2] == 4 && st.ubuf[0][0].addr && st.ubuf[0][0].size >= 28 * 4) {
        static int face = -2;
        if (face == -2) { const char *e = getenv("LARECOMP_SSHD_SKY_FACE"); face = e ? atoi(e) : -1; }
        if (face == 1 || (face == -1 && xr_eye_active())) {
            extern float xr_head_cam_elevation(void);
            float *m = (float *)(uintptr_t)st.ubuf[0][0].addr + 16;   // model-view, 3 rows of 4
            float s = m[10], tx = m[3], ty = m[7], tz = m[11];
            float d = sqrtf(tx * tx + ty * ty + tz * tz);
            // only the game's own screen-parallel form (which also makes this idempotent): z column (0, 0, s), in front of the camera
            if ((s == 2000.0f || s == 3500.0f) && d > 3500.0f && d < 3900.0f && m[2] == 0.0f && m[6] == 0.0f && m[8] == 0.0f && m[9] == 0.0f && tz < 0.0f) {
                float el = xr_head_cam_elevation();
                float n[3] = {-tx / d, -ty / d, -tz / d}, up[3] = {0.0f, cosf(el), -sinf(el)};
                float rt[3] = {up[1] * n[2] - up[2] * n[1], up[2] * n[0] - up[0] * n[2], up[0] * n[1] - up[1] * n[0]};
                float len = sqrtf(rt[0] * rt[0] + rt[1] * rt[1] + rt[2] * rt[2]);
                if (len > 1e-3f) {
                    for (int k = 0; k < 3; k++) rt[k] /= len;
                    float u[3] = {n[1] * rt[2] - n[2] * rt[1], n[2] * rt[0] - n[0] * rt[2], n[0] * rt[1] - n[1] * rt[0]};
                    float roll = atan2f(m[4], m[0]), c = cosf(roll), sn = sinf(roll);   // the game's own turn of the disc is kept
                    for (int k = 0; k < 3; k++) {
                        m[k * 4] = s * (c * rt[k] + sn * u[k]);
                        m[k * 4 + 1] = s * (c * u[k] - sn * rt[k]);
                        m[k * 4 + 2] = s * n[k];
                    }
                    // ... and far away: the game puts it 3716 units (~38 m) from the camera, close enough for the two eyes and for leaning to see it move against the
                    // stars and the skyline. Position and size scaled together: the same direction and apparent size from the camera, under the 160000 far plane.
                    for (int k = 0; k < 3; k++) { for (int j = 0; j < 4; j++) m[k * 4 + j] *= 8.0f; }
                    static int said;
                    if (!said++) LOG("[sky] the moon's quad turned to face the eye (%.0f deg off the view axis, camera elevation %.0f)\n", (double)(acosf(-tz / d) * 180.0f / 3.14159265f), (double)(el * 180.0f / 3.14159265f));
                }
            }
        }
    }
    fx_particles_draw(r, indexed);   // (the sword's light goes with the drawn sword)
    begin_pass();
    if (g_vk.multiview || inv_active()) {
        bool mc = main_cam_draw(pr);
        if (inv_active()) inv_draw(pr, mc);
        if (g_mv_stereo) mv_draw_note(pr, mc, pass_view_mask);
        if (g_mv_stereo) { bool wskip = false; if (mc && pass_view_mask && vkey.multiview == 1 && !vkey.mv_cb4) mv_screen_unknown(pr); mv_screen_note(pr, mc); mv_water_note(pr, mc, &wskip); if (wskip) { stat_skipped++; return; } }
        if (g_mv_stereo && pass_view_mask) {   // which draw paints it (found the lake's refraction draw): LARECOMP_SSHD_MV_DRAWLOG=<present list>: every multiview draw of those frames as "[mvdl]"
            static const char *dl = (const char *)1;   // (index, target, programs, main camera, viewport / scissor, the render targets it reads); LARECOMP_SSHD_MV_SKIP_FS=<fragment hash hex>[,...]: not drawn
            static uint64_t skl[16];
            static int nsk;
            static uint64_t cf = ~0ull;
            static long idx;
            if (dl == (const char *)1) {
                dl = getenv("LARECOMP_SSHD_MV_DRAWLOG");
                for (const char *q = getenv("LARECOMP_SSHD_MV_SKIP_FS"); q && *q && nsk < 16;) { char *e2; skl[nsk++] = strtoull(q, &e2, 16); if (e2 == q) { nsk--; break; } q = *e2 == ',' ? e2 + 1 : e2; }
            }
            if (dl || nsk) {
                uint64_t f = renderer_present_count();
                if (f != cf) { cf = f; idx = 0; }
                long i = idx++;
                if (dl && mv_frame_listed(dl, (long)f)) {
                    char tx[400];
                    int n = 0;
                    tx[0] = 0;
                    ShaderInfo *infos[2] = {pr->vi, pr->fi};
                    for (int sg = 0; sg < 2; sg++)
                        for (int k = 0; k < infos[sg]->ntex && n < 340; k++) {
                            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[k]);
                            TexBackend *b = t ? t->backend : NULL;
                            if (!b || !b->gpu_owned) continue;
                            n += snprintf(tx + n, sizeof tx - (size_t)n, " %p:%ux%u%s%s", (void *)t, t->width, t->height, b->stereo ? "S" : "", is_attachment(t) ? "A" : "");
                        }
                    const float *c = st.ubuf[0][0].addr && st.ubuf[0][0].size >= 64 ? (const float *)(uintptr_t)st.ubuf[0][0].addr : NULL;
                    LOG("[mvdl] %ld rt %p %ux%u vs %llx fs %016llx mc %d blend %02x vp %.0f,%.0f %.0fx%.0f sc %d,%d %dx%d p00 %.4f p32 %.1f reads%s\n", i, (void *)(st.rt.ncolor ? st.rt.color[0] : NULL),
                        st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, (unsigned long long)st.program->stages[0].code_addr,
                        (unsigned long long)g_cur_fs_hash, mc, st.color_state[0], (double)st.viewport[0][0], (double)st.viewport[0][1], (double)st.viewport[0][2], (double)st.viewport[0][3],
                        (int)st.scissor[0][0], (int)st.scissor[0][1], (int)st.scissor[0][2], (int)st.scissor[0][3], c ? (double)c[0] : 0.0, c ? (double)c[14] : 0.0, tx);
                }
                for (int k = 0; k < nsk; k++) if (skl[k] == g_cur_fs_hash) { stat_skipped++; return; }
            }
        }
        {   // LARECOMP_SSHD_MV_LOG=<present frame>: what each draw of the frame got (bisecting the per-eye camera)
            static const char *mvlog = (const char *)1;
            if (mvlog == (const char *)1) mvlog = getenv("LARECOMP_SSHD_MV_LOG");
            if (mvlog && mv_frame_listed(mvlog, (long)renderer_present_count())) {
                Range r0 = st.ubuf[0][0];
                const float *f = (const float *)(uintptr_t)r0.addr;
                LOG("[mvdraw] vs %llx rt %ux%u mask %u mc %d cbmv %d viewidx %d cb3size %u dyn %d r.size %llu cb3 %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n", (unsigned long long)st.program->stages[0].code_addr,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0, pass_view_mask, mc, pr->vi->uses_cbmv, pr->vi->uses_viewindex,
                    pr->vi->cbuf_size[3], (pr->vi->cbuf_dynamic >> 3) & 1, (unsigned long long)r0.size, r0.addr ? f[0] : 0, r0.addr ? f[1] : 0, r0.addr ? f[2] : 0, r0.addr ? f[3] : 0,
                    r0.addr ? f[4] : 0, r0.addr ? f[5] : 0, r0.addr ? f[6] : 0, r0.addr ? f[7] : 0);
            }
        }
        if (g_vk.multiview && mc) {
            for (int i = 0; i < st.rt.ncolor; i++) mv_mark(st.rt.color[i]);
            mv_mark(st.rt.depth);
        }
    }
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { stat_skipped++; return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr;
    k.ncolor = pass_ncolor;
    memcpy(k.color, pass_color, sizeof k.color);
    k.depth = pass_depth;
    k.stencil = pass_stencil;
    k.samples = pass_samples;
    k.view_mask = pass_view_mask;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k.attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            k.attr_bind[i] = ZERO_BINDING;
            k.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        k.attr_off[i] = off;
        k.attr_bind[i] = stream;
        k.used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
        if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
    }
    for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
        if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes.
        k.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (st.rt.color[i] == &hud_fake_tex && (k.write_mask[i] & 7)) k.write_mask[i] |= 8;   // (the game draws its HUD with alpha writes off; the panel IS its alpha, or the boxes' dark backing is added as light)
        if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
            k.blend_on |= (uint8_t)(1u << i);
            memcpy(k.blend[i], st.blend[i], 8);
            if (st.rt.color[i] == &hud_fake_tex) hud_panel_blend(k.blend[i]);   // (the HUD panel's image: premultiplied "over")
        }
    }
    k.a2c = st.ms[0xC] != 0;
    // NVN and Vulkan use the same logic-op values; OR preserves overlapping shadow-mask channels. A GPU without the
    // logicOp feature (device.c) gets OR as max blending, as on Metal (renderer.m): exact for channels that are 0 or 1 -
    // the shadow masks, where each caster ORs its own channel into a shared target (Link's red, an NPC's green).
    k.logic_op = g_vk.logic_op ? st.color_state[1] & 15 : VK_LOGIC_OP_COPY;
    if (!g_vk.logic_op && (st.color_state[1] & 15) == VK_LOGIC_OP_OR)
        for (int i = 0; i < st.rt.ncolor && i < 8; i++)
            if (st.rt.color[i] && !rt_kind(st.rt.color[i]->format)) k.or_max |= (uint8_t)(1u << i);
    k.topo_class = cls;
    k.poly_fill = st.poly[2] != 1;
    k.depth_clamp = st.depth_clamp;
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
    if (!ph) ph = 1;
    uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    uint32_t pprobes = 0;
    while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph && pprobes < PIPE_TAB) pslot = (pslot + 1) & (PIPE_TAB - 1), pprobes++;
    bool ptab_full = pprobes >= PIPE_TAB;
    if (ptab_full) { static bool told; if (!told) { told = true; LOG("[vk] pipeline table full (%d): pipelines are rebuilt on every use\n", PIPE_TAB); } }
    Pipe *pp = ptab_full ? NULL : pipe_tab[pslot].pipe;
    if (!pp) {
        pp = atomic_load(&prep_count) ? prep_find(prep_pipes, ph) : NULL;  // built ahead (exec_prep.inc)?
        if (pp) {
            shader_prep_stat_add(SPS_PIPE_HIT, 1);
            if (!ptab_full) { pipe_tab[pslot].key = ph; pipe_tab[pslot].pipe = pp; }
        } else {
            pp = calloc(1, sizeof *pp);
            pp->k = k;
            if (!ptab_full) { pipe_tab[pslot].key = ph; pipe_tab[pslot].pipe = pp; }
            shader_prep_stat_add(SPS_PIPE_NEW, 1);
            if (pr->vh && pr->fh) {  // the key log: the next run prepares this one ahead
                PipeKey kc = k;
                kc.prog = NULL;
                shader_keys_note(pr->vh, pr->fh, &pr->vkey, sizeof pr->vkey, &pr->fkey, sizeof pr->fkey, &kc, sizeof kc);
            }
            if (wait) build_pipeline(pp);
            else run_job(build_pipeline, pp);
        }
    }
    if (atomic_load(&pp->state) == 2 && pp->oom && SDL_GetTicksNS() >= pp->retry_ns) {  // out of memory last time: try again
        pp->oom = 0;
        atomic_store(&pp->state, 0);
        if (wait) build_pipeline(pp);
        else run_job(build_pipeline, pp);
    }
    if (wait) wait_built(&pp->state);
    if (atomic_load(&pp->state) != 1) { extern bool zskin_patched(void); extern void zskin_note_unbuilt(void); if (zskin_patched()) zskin_note_unbuilt(); stat_skipped++; return; }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; vkCmdSetDepthTestEnable(cb, dt); }
    VkBool32 dw = dt && st.ds[1];
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; vkCmdSetDepthWriteEnable(cb, dw); }
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; vkCmdSetDepthCompareOp(cb, dop); }
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; vkCmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            vkCmdSetStencilCompareMask(cb, face, v[4]);
            vkCmdSetStencilWriteMask(cb, face, v[5]);
            vkCmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); vkCmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    // (NVN Face: 1 front, 2 back, 3 front and back. 3 is how the game hides a material's polygons - the Remlit's night
    // face and claws by day (zeldaret/ss d_a_e_remly.cpp applyScaryMat) - and was drawn as none)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT
                       : cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; vkCmdSetCullMode(cb, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; vkCmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; vkCmdSetPrimitiveTopology(cb, tp); }
    // Primitive restart on LIST topologies (points / lines / triangles: Lanayru's sand floor draws triangle lists with
    // restart indices in them). Vulkan only allows it with VK_EXT_primitive_topology_list_restart and the default
    // restart index (all ones for the index type); else the restart indices are stripped on the CPU below.
    // Ported from SkywardRecomp fa6f816 (MIT).
    bool list_mode = mode == 0 || mode == 1 || mode == 4;
    bool hw_list_restart = g_vk.list_restart && (!indexed || (uint32_t)r->x[1] == 0 ||
        ((uint32_t)r->x[1] == 1 ? (st.restart_index & 0xFFFFu) == 0xFFFFu : st.restart_index == 0xFFFFFFFFu));
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5 || (list_mode && hw_list_restart));
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; vkCmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; vkCmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); vkCmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    {   // first person near plane (xr_eye.c xr_eye_near_patch): the main camera's draws keep the depth they always wrote through a depth range of [0, 1 / n]
        float ks = xr_eye_near_depth_scale();
        if (ks > 0.0f && main_cam_draw(pr)) zf = zn + (zf - zn) * ks;
    }
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor())
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) { stat_skipped++; return; }
            }
    }
    float tint[8] = {0};
    if (pr->fi->uses_tint) {
        zskin_tint(tint);   // (sshd-quest co-op: LARECOMP_P2_SKIN=recolor)
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        if (st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)(uintptr_t)st.ubuf[0][2].addr, tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 ? 3 : 0;  // (the fairy model: its bone matrices, for where it stands - souls.c)
            escape_bottle_tint(bottle, (const float *)(uintptr_t)st.ubuf[0][u].addr, (uint32_t)st.ubuf[0][u].size, tint);
        }
        if (pose_tint_on) memcpy(tint, pose_tint, sizeof tint);  // (the partner's Link, exec_pose.inc)
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
#ifdef SKY_XR
    // Quest SpaceWarp (exec_motion.inc): an opaque main-camera draw of the multiview scene pass is recorded; if it turns out to move it is drawn again into the motion vector image
    MoCap mcap;
    bool mo_cand = false;
    uint64_t mo_need[16] = {0};
    if (MO.on && mo_recording() && pass_view_mask == 3 && vkey.multiview == 1 && dt && dw && !(st.color_state[0] & 1) && pr->vi->ntex == 0 && pr->vi->uses_cbmv && !vkey.flip_x &&
        st.rt.depth && st.rt.depth == mv_scene_depth && main_cam_draw(pr)) {
        mo_cand = true, mcap.n = 0, mcap.over = false, mo_cap = &mcap;
    }
    // ... and a draw of the in-eye HUD (the shifted ortho camera, into the scene image) is recorded with both its sets: drawn again to zero the vectors under it
    MoCap fcap;
    bool mo_hudc = false;
    if (!mo_cand && MO.on && MO.hud && mo_recording() && pass_view_mask == 3 && vkey.multiview == 1 && pr->vi->ntex == 0 && pr->vi->uses_cbmv && !vkey.flip_x && !fkey.dual_source &&
        st.rt.ncolor == 1 && st.rt.color[0] && st.rt.color[0] != &hud_fake_tex && mv_scene_depth && st.rt.color[0]->width == mv_scene_depth->width && st.rt.color[0]->height == mv_scene_depth->height) {
        mo_hudc = true, mcap.n = 0, mcap.over = false, mo_cap = &mcap, mo_cbmv_kind = 0;
        MO.dbg_hud[0]++;
    } else if (!mo_cand && MO.on && pass_view_mask == 3 && vkey.multiview == 1 && pr->vi->uses_cbmv) {
        MO.dbg_hud[2]++;
        if (!(st.rt.ncolor == 1 && st.rt.color[0] && mv_scene_depth && st.rt.color[0]->width == mv_scene_depth->width && st.rt.color[0]->height == mv_scene_depth->height)) MO.dbg_hud[3]++;
        if (pr->vi->ntex) MO.dbg_hud[4]++;
        if (st.rt.color[0] == &hud_fake_tex) MO.dbg_hud[5]++;
    }
#endif
    // (stage_set notes every binding with its ABSOLUTE offset before it turns the offsets into dynamic ones and looks the set up in its cache: a shared set still gives this draw's own capture)
    uint32_t dyn_off[64];  // (the vertex set's dynamic offsets, then the fragment set's)
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn_off);
#ifdef SKY_XR
    mo_cap = NULL;
    mo_hudc = mo_hudc && mo_cbmv_kind == 2;
    if (mo_hudc) MO.dbg_hud[1]++;
#endif
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    // Sky draws depth-tested scene geometry on the presented target; it must not be boxed like UI.
    if ((g_is_las || !st.ds[0]) && fabsf(pass_sx - pass_sy) > 0.01f * pass_sy &&
        st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        set_viewport(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
#ifdef SKY_XR
    if (mo_hudc) fcap.n = 0, fcap.over = false, mo_cap = &fcap;
#endif
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn_off + pr->ndyn[0]);
#ifdef SKY_XR
    mo_cap = NULL;
#endif
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, pr->dyn ? (uint32_t)(pr->ndyn[0] + pr->ndyn[1]) : 0, dyn_off);
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        rtp_read(RTP_INDEX, iaddr, (uint64_t)count * (itype == 0 ? 1 : itype == 1 ? 2 : 4));
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            if (st.prim_restart && list_mode && !hw_list_restart) {
                // No VK_EXT_primitive_topology_list_restart (or a custom restart index): strip the restart indices and
                // the incomplete primitive before each one (SkywardRecomp fa6f816).
                uint32_t step = mode == 4 ? 3 : mode == 1 ? 2 : 1;
                ib = vk_transient((uint64_t)count * isz + 4, 4);
                uint32_t n = 0, k = 0;
                if (isz == 2) {
                    const uint16_t *s = src;
                    uint16_t *w = ib.ptr, rst = (uint16_t)restart;
                    for (uint32_t i = 0; i < count; i++) {
                        uint16_t v = s[i];
                        if (v == rst) { n -= k; k = 0; continue; }
                        w[n++] = v;
                        if (++k == step) k = 0;
                        if (v > max_index) max_index = v;
                    }
                } else {
                    const uint32_t *s = src;
                    uint32_t *w = ib.ptr;
                    for (uint32_t i = 0; i < count; i++) {
                        uint32_t v = s[i];
                        if (v == restart) { n -= k; k = 0; continue; }
                        w[n++] = v;
                        if (++k == step) k = 0;
                        if (v > max_index) max_index = v;
                    }
                }
                n -= k;
                icount = n;
            } else {
                icount = count;
                if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                    scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
                } else {
                    ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                    if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                    else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
                }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        vkCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else if (g_fxvb.data && s == (int)g_fxvb.stream) {   // (the particles moved onto the drawn sword, this draw only)
            sp = vk_transient_copy(g_fxvb.data, g_fxvb.size, 16);
        } else {
            Range v = st.vbuf[s];
            rtp_read(RTP_VERTEX, v.addr, v.size);
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = k.stride[s], need;
            if (!stride) need = 256;
            else if (k.divisor[s]) need = ((uint64_t)base_inst + inst + k.divisor[s] - 1) / k.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
#ifdef SKY_XR
            if (s < 16) mo_need[s] = need ? need : 16;
#endif
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && inst > 1 && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)(uintptr_t)st.sbuf[0][0].addr;
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    if (late.on) {
        // The scene copy that opens the second scene pass (a full-screen quad over every pixel of its one colour target, no blend, all channels, no
        // depth / stencil test, no discard): what the target held before is never seen, so the tiler need not load it from memory.
        // LARECOMP_VK_OVERWRITE=0: loaded as before; =2 (test): cleared to magenta instead, so any pixel the draw leaves shows in a picture.
        static int ow = -1;
        if (ow < 0) { const char *e = getenv("LARECOMP_VK_OVERWRITE"); ow = e ? atoi(e) : 1; }
        if (ow && g_cur_fs_hash == 0x2cd97c4774b026aaull && !indexed && count == 4 && inst == 1 && pass_ncolor == 1 && late.ca[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
            !dt && !sten && !k.blend_on && k.write_mask[0] == 0xF && !k.a2c && !cm && !strstr(pr->fi->msl, "discard")) {
            VkRect2D sr = scissor_rect();
            if (!sr.offset.x && !sr.offset.y && sr.extent.width == pass_w && sr.extent.height == pass_h && ss.vp.x <= 0 && ss.vp.x + ss.vp.width >= (float)pass_w &&
                ss.vp.y + ss.vp.height <= 0 && ss.vp.y >= (float)pass_h) {
                late.ca[0].loadOp = ow == 2 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                late.ca[0].clearValue.color = (VkClearColorValue){{1, 0, 1, 1}};
                stat_overwrite++;
                if (ct_on()) LOG("[ct] full overwrite: colour not loaded\n");
            }
        }
        pass_commit();
    }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[8] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            uint32_t rdyn[32];
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii, rdyn);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, pr->dyn ? pr->ndyn[1] : 0, rdyn);
        }
        if (!use_index) vkCmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else vkCmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
    }
#ifdef SKY_XR
    // (indexed with a topology Vulkan has: the plain 16 / 32-bit index buffer only; any other topology is expanded again at the pass)
    bool mo_rec_ok = !native ? (mode == 6 || mode == 7 || mode == 9) : indexed ? (uint32_t)r->x[1] != 0 && icount == count && ib.buf && !(st.prim_restart && list_mode && !hw_list_restart) : true;
    mo_rec_mode = mode, mo_rec_native = native;
    if (mo_cand && nruns == 1 && inst >= 1 && mo_rec_ok)
        mo_record(pr, &vkey, &fkey, &k, &mcap, tp, pre, indexed, indexed ? (uint32_t)r->x[1] : 0, indexed ? r->x[3] : 0, count, first, base_vertex, inst, base_inst, mo_need);
    if (mo_hudc && nruns == 1 && inst >= 1 && mo_rec_ok)
        mo_record_hud(pr, &vkey, &fkey, &k, &mcap, &fcap, tp, pre, indexed, indexed ? (uint32_t)r->x[1] : 0, indexed ? r->x[3] : 0, count, first, base_vertex, inst, base_inst, mo_need);
#endif
    stat_draws++;
    g_draws_total++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 96 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

// The guard of the buffer <-> image copies: a region that leaves its image level makes the NVIDIA driver draw past the target ("WIDTH CT violation", the device is lost).
// A render target below the game's size (internal resolution) is such a level. Held inside and logged; false: nothing left to copy.
static bool copy_fits(const TexBackend *b, uint32_t lv, VkBufferImageCopy *c, const NvnTexture *t, const char *what) {
    uint32_t w = level_extent(b->width, lv), h = level_extent(b->height, lv), fw = c->imageExtent.width, fh = c->imageExtent.height;
    VkOffset3D o = c->imageOffset;
    bool in = vk_fit_copy(w, h, (uint32_t)o.x, (uint32_t)o.y, &fw, &fh, &c->bufferRowLength, &c->bufferImageHeight);
    if (in && fw == c->imageExtent.width && fh == c->imageExtent.height) return true;
    static int nlog;
    if (nlog++ < 8)
        LOG("[vk] %s: region %d,%d %ux%u leaves level %u (%ux%u) of texture %p (%ux%u, scale %.3f) at present %llu: clamped\n", what, o.x, o.y, c->imageExtent.width, c->imageExtent.height, lv, w, h,
            (const void *)t, t->width, t->height, (double)b->sx, (unsigned long long)renderer_present_count());
    c->imageExtent.width = fw, c->imageExtent.height = fh;
    return in;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    if (inv_active() && t->backend && ((TexBackend *)t->backend)->gpu_owned) inv_ev("upload guest memory -> render target %s", inv_name(t));
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    if (copy_fits(b, (uint32_t)level, &c, t, "buffer -> texture"))
        vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    vk_end_pass();
    inv_ev("READBACK texture -> guest memory %s", inv_name(t));
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    if (small_mem || copy_fits(b, (uint32_t)level, &c, t, "texture -> buffer"))  // (small_mem: a guest-sized copy of it)
        vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

// Linear render targets (NVN flag 0x10) are ones the CPU reads straight from memory: the save files' thumbnails - the
// game draws the last presented frame into a 256x144 linear target and memcpy's it into save/<n>.screenshot, which was
// saved black (the texels stayed in the Vulkan image). So a draw into one is read back into guest memory, at the
// target's own row pitch, before the submit returns (renderer.m does the same on Metal). Only the thumbnails so far,
// so the wait costs nothing in play.
// ponytail: a readback per draw - batch per pass if a game draws a lot into linear targets.
static void linear_rt_writeback(void) {
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
        NvnTexture *t = st.rt.color[i];
        const FormatInfo *fi = t ? nvn_format_info(t->format) : NULL;
        if (!t || !(t->flags & 0x10) || !fi || !fi->bpb || !t->stride || t->stride < (uint64_t)t->width * fi->bpb ||
            t->addr < HEAP_BASE || t->addr + (uint64_t)t->stride * t->height > HEAP_BASE + HEAP_MAX)
            continue;
        TexRefRec ref = {.tex = (uint64_t)(uintptr_t)t};
        uint64_t rs = st.copy_row_stride, is = st.copy_image_stride;
        st.copy_row_stride = t->stride, st.copy_image_stride = 0;
        copy_texture_to_buffer(&ref, t->addr);
        st.copy_row_stride = rs, st.copy_image_stride = is;
    }
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    inv_ev("copy/blit texture %s -> %s  src region %d,%d %dx%d lv%u, dst %d,%d %dx%d lv%u flags %#llx", inv_name(st_), inv_name(dt),
           src->region[0], src->region[1], src->region[3], src->region[4], src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0,
           dst->region[0], dst->region[1], dst->region[3], dst->region[4], dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0,
           (unsigned long long)flags);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    const uint32_t nl = s->stereo && d->stereo ? 2 : 1;      // multiview: a 2-layer source into a 2-layer target moves both eyes
    const bool dup = !s->stereo && d->stereo;                // a mono source into a 2-layer target fills both layers
    if (g_mv_stereo && (s->stereo || s->mv_dep == renderer_present_count()) && !d->stereo) {   // per-eye data into a mono image: its right eye would be the left
        d->mv_dep = renderer_present_count();
        if (vk_stereo_eligible(dt)) mv_mark(dt);
        mv_bad("copy of a per-eye image into a mono target");
    }
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    const uint32_t dly_base = dly;
    for (int rep = 0; rep < (dup ? 2 : 1); rep++) {  // (a mono source into a 2-layer target: both layers)
    dly = dly_base + (uint32_t)rep;
        VkImageAspectFlags sa = s->aspect, da = d->aspect;
        if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
            VkImageResolve rv = {.srcSubresource = {sa, slv, sly, nl}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, nl},
                                 .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
            vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
            continue;
        }
        if (s->samples != d->samples) continue;
        if (sw == dw && sh == dh && s->format == d->format) {
            VkImageCopy c = {.srcSubresource = {sa, slv, sly, nl}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, nl},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
            vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            continue;
        }
        // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
        bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        if (depth && s->format != d->format) continue;
        VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, nl},
                          .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                          .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, nl},
                          .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
        bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
        dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
                s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
        vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline_v(VkFormat fmt, bool hud);
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_v(fmt, false); }
// hud: the HUD panel's draw (present_hud.frag: the premultiplied RGBA as it is, blended over what is there: ONE, ONE_MINUS_SRC_ALPHA)
static VkPipeline present_pipeline_v(VkFormat fmt, bool hud) {
    static struct { VkFormat f; bool hud; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && cache[i].hud == hud) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(hud ? "present_hud.frag" : "present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    if (hud) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.colorBlendOp = cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].hud = hud; cache[i].p = p; break; }
    return p;
}

// present.vert's flip + crop (pv), then present.frag's colour matrix (Color blind mode: output_scale.c)
static void present_push(VkCommandBuffer cb, const float pv[8]) {
    float pc[20];
    memcpy(pc, pv, 8 * sizeof(float));
    output_color_matrix(pc + 8);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, b->stereo ? (uint32_t)vk_eye_layer : 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs) {
    static struct { const char *fs; VkPipeline p; } cache[16];
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].fs == fs) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    static TexBackend img[5];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult vr = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
        if (vr != VK_SUCCESS) {
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        }
        d->format = VK_FORMAT_R8G8B8A8_UNORM; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult vr = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
        if (vr != VK_SUCCESS) {
            ai.usage = VMA_MEMORY_USAGE_AUTO;
            VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    VkPipeline pipe = post_pipeline(fs);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "exec.c:5598");
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA, fxaa = g_settings.antialias == AA_FXAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    extern bool motion_present_ready(TexBackend *game, uint32_t ow, uint32_t oh);
    extern VkImageView motion_composite(VkCommandBuffer cb, VkImageView fin, VkImageView fallback, uint32_t ow, uint32_t oh);
    bool tm = motion_present_ready(b, ow, oh);  // FSR 3 temporal: an upscaled picture of this frame exists; the ordinary upscale only serves the HUD
    if (tm) smaa = fxaa = false;
    bool fsr = (g_settings.upscaler == UPSCALE_FSR1 || tm) && (ow > b->width + 1 || oh > b->height + 1);  // (an upscale only)
    bool nis = !tm && g_settings.upscaler == UPSCALE_NIS && (ow > b->width + 1 || oh > b->height + 1);
    if (!smaa && !fxaa && !fsr && !nis && !tm) return v;
    bool open = vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    } else if (fxaa) {
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "fxaa.frag", in, 1, out, m, false);
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    } else if (nis) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "nis_easu.frag", ei, 1, e, pe, false);
        float pr[8] = {0.35f, 0, 0, 0, (float)ow, (float)oh};  // (NVIDIA NIS sharpness: 0.35)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "nis_rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    vk_full_barrier(cb);
    if (tm) v = motion_composite(cb, raw_view(b), v, ow, oh);
    if (open) vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pup = -1;
        int up = fsr ? 1 : nis ? 2 : 0, aa = smaa ? 1 : fxaa ? 2 : 0;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || aa != psm || up != pup)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : fxaa ? " fxaa" : "", fsr ? " fsr1" : nis ? " nis" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = aa; pup = up;
    }
    return v;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    VkImageView src = post_process(cb, b, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    present_push(cb, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// sshd-quest VR HUD panel: the HUD image over the picture already in the window, in the rectangle (vx, vy, vw, vh); pv as the picture's draw
// (same flip / crop, so the HUD lines up with its eye image).
static void present_hud_draw(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8]);
void vk_present_hud(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8]) { present_hud_draw(cb, vx, vy, vw, vh, pv); }
// The first-person comfort vignette over one eye's rectangle (xr_firstperson.h): the HUD panel's shader with a.y = strength draws black edges, no texture read.
void vk_present_vignette(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float strength) {
    float p2[8];
    memcpy(p2, pv, sizeof p2);
    p2[1] = strength > 0.001f ? strength : 0.001f;
    present_hud_draw(cb, vx, vy, vw, vh, p2);
}
// A uniform black veil of this alpha over one eye's rectangle (present_hud.frag a.y < 0): the dimmed world behind a flat menu, the fade after a cutscene cut (xr_view.h).
void vk_present_dim(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float alpha) {
    float p2[8];
    memcpy(p2, pv, sizeof p2);
    p2[1] = -(alpha < 0.001f ? 0.001f : alpha > 1.0f ? 1.0f : alpha);
    present_hud_draw(cb, vx, vy, vw, vh, p2);
}
// The lock-on edge tint over one eye's rectangle (present_hud.frag a.y <= -2).
void vk_present_tint(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float k) {
    float p2[8];
    memcpy(p2, pv, sizeof p2);
    p2[1] = -2.0f - (k > 1.0f ? 1.0f : k < 0.001f ? 0.001f : k);
    present_hud_draw(cb, vx, vy, vw, vh, p2);
}
// The lock-on marker (xr_lock.h): corner brackets in a square of half-size hs window pixels centred on (cx, cy); the viewport is that square, so the shader's uv is the square.
void vk_present_ring(VkCommandBuffer cb, float cx, float cy, float hsx, float hsy, const float pv[8], float alpha) {
    // one square of half-size (hsx, hsy) around (cx, cy), the arcs made in the shader (present_hud.frag a.y <= -30). alpha over 1: a grabbable target (alpha - 1): closed and green.
    bool grab = alpha > 1.0f;
    if (grab) alpha -= 1.0f;
    float p2[8] = {0, -(grab ? 40.0f : 30.0f) - (alpha > 1.0f ? 1.0f : alpha < 0.01f ? 0.01f : alpha), 0, 0, 0, 0, 1, 1};
    (void)pv;
    float hx = hsx < 7.0f ? 7.0f : hsx, hy = hsy < 7.0f ? 7.0f : hsy;
    present_hud_draw(cb, cx - hx, cy - hy, 2 * hx, 2 * hy, p2);
}
// ---- the frozen world behind a flat menu / map (xr_view.h): a copy of the last 3D world image (one per slot: both eyes' layers under multiview, else one image per eye),
// made at the end of every world frame, before the present's render pass. A fake texture like the HUD panel's: the description of the scene target, no guest memory.
static NvnTexture world_fake[2];
static uint64_t world_snap_frame[2];
void vk_world_snapshot(NvnTexture *t, int slot, uint64_t frame) {
    if (!t || slot < 0 || slot > 1) return;
    TexBackend *sb = vk_tex(t, true);
    if (!sb || !sb->image || sb->samples > 1 || (sb->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    NvnTexture *w = &world_fake[slot];
    if (w->format && (w->width != t->width || w->height != t->height || w->format != t->format)) {
        backend_texture_destroyed(w);
        memset(w, 0, sizeof *w);
    }
    if (!w->format) {
        *w = *t;
        w->backend = NULL, w->pool = NULL, w->addr = 0, w->pool_offset = 0, w->stride = 0;
        w->pending_rgba = NULL, w->video_uploaded = false;
        w->flags &= ~0x10u;
        snprintf(w->label, sizeof w->label, "world-backdrop%d", slot);
    }
    TexBackend *db = vk_tex(w, true);
    if (!db || !db->image) return;
    if (sb->stereo && !db->stereo && g_vk.multiview) { if (vk_make_stereo(w)) db = vk_tex(w, true); }
    if (!db || !db->image || db->stereo != sb->stereo) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, sb->stereo ? 2u : 1u}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, sb->stereo ? 2u : 1u},
                      .extent = {sb->width < db->width ? sb->width : db->width, sb->height < db->height ? sb->height : db->height, 1}};
    vkCmdCopyImage(cb, sb->image, VK_IMAGE_LAYOUT_GENERAL, db->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    world_snap_frame[slot] = frame + 1;
    static bool said;
    if (!said) said = true, LOG("[xr_view] the last world frame is kept as the menu backdrop: %ux%u, %s\n", db->width, db->height, db->stereo ? "2 layers (multiview)" : "1 layer");
}
// The snapshot of this slot, or NULL when none was made yet.
TexBackend *vk_world_snapshot_tex(int slot) {
    if (slot < 0 || slot > 1 || !world_snap_frame[slot]) return NULL;
    TexBackend *b = world_fake[slot].backend;
    return b && b->image ? b : NULL;
}
// The PC preview's lens-view outline over one eye's rectangle (xr_comfort_lens_mask): the HUD panel's shader with a.z = the superellipse exponent darkens what is outside
// the lens's visible shape; the picture b only supplies a descriptor (no texture read).
static void present_flag_draw(VkCommandBuffer cb, TexBackend *pic, float vx, float vy, float vw, float vh, const float p2[8]) {
    if (!pic || !pic->image) return;
    VkPipeline p = present_pipeline_v(g_vk.sc_format, true);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(pic), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    present_push(cb, p2);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}
void vk_present_lensmask(VkCommandBuffer cb, TexBackend *pic, float vx, float vy, float vw, float vh, const float pv[8], float n) {
    float p2[8];
    memcpy(p2, pv, sizeof p2);
    p2[1] = 0, p2[2] = n, p2[3] = 0;
    present_flag_draw(cb, pic, vx, vy, vw, vh, p2);
}
// A dark rounded rectangle under the message window of a conversation (the panel is see-through where the game's frosted backdrop was dropped).
void vk_present_backing(VkCommandBuffer cb, TexBackend *pic, float vx, float vy, float vw, float vh, const float pv[8], float alpha) {
    float p2[8];
    memcpy(p2, pv, sizeof p2);
    p2[1] = 0, p2[2] = 0, p2[3] = alpha;
    present_flag_draw(cb, pic, vx, vy, vw, vh, p2);
}
// The stream host's overlay image: our ImGui overlays (menu, name dialog + keyboard, toasts, radar) drawn into a transparent image of the eye size (the window format: the ImGui pipeline's), then drawn over the
// eye images / the flat picture the encoder copies (vk_overlay_inset). The image holds premultiplied colour (ImGui's blend over transparent black).
static struct { VkImage img; VmaAllocation mem; VkImageView view; uint32_t w, h; VkFormat fmt; } ovl;
bool vk_overlay_rt_begin(uint32_t w, uint32_t h) {
    if (ovl.img && (ovl.w != w || ovl.h != h || ovl.fmt != g_vk.sc_format)) {
        vkDeviceWaitIdle(g_vk.dev);
        vkDestroyImageView(g_vk.dev, ovl.view, NULL);
        vmaDestroyImage(g_vk.vma, ovl.img, ovl.mem);
        memset(&ovl, 0, sizeof ovl);
    }
    if (!ovl.img) {
        VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_vk.sc_format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                 .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ici, &aci, &ovl.img, &ovl.mem, NULL));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = ovl.img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_vk.sc_format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &ovl.view));
        ovl.w = w, ovl.h = h, ovl.fmt = g_vk.sc_format;
        VkCommandBuffer c0 = vk_cmd();
        vk_image_init_layout(c0, ovl.img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = ovl.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 0}}}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "exec.c:5853");
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    return true;
}
void vk_overlay_rt_end(void) {
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
}
// The overlay image over layer `layer` of the eye image dst (whole image). flip: dst's rows are stored bottom first (the overlay's are top first).
void vk_overlay_inset(TexBackend *dst, int layer, bool flip) {
    if (!ovl.img || !dst || !dst->image || (dst->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkFormat f = dst->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : dst->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : dst->format;
    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, dst->stereo ? (uint32_t)layer : 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "exec.c:5877");
    VkPipeline p = present_pipeline_v(f, true);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), ovl.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {flip ? 1.0f : 0.0f, 0, 0, 0, 0, 0, 1, 1};
    present_push(cb, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
}
// The stream host's HUD inset (xr_stream_win.c has no way to see the HUD panel: the eye images the encoder copies are HUD-less once the HUD is split off): the HUD image is drawn
// back INTO one layer of the eye image `dst`, in the rectangle (x, y, w, h) of that image's own pixels (rows as stored), as a head-locked panel of the comfort box (xr_comfort.h).
// hud_layer: the HUD image's layer (both alike). The same present_hud.frag as the preview, blended over what is there.
void vk_hud_inset(TexBackend *dst, int layer, int hud_layer, float x, float y, float w, float h) {
    TexBackend *hb = hud_fake_tex.backend;
    if (!dst || !dst->image || !hb || !hb->image || (dst->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkFormat f = dst->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : dst->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : dst->format;   // (the bytes are already encoded: write them raw)
    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, dst->stereo ? (uint32_t)layer : 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "exec.c:5911");
    VkPipeline p = present_pipeline_v(f, true);
    int keep = vk_eye_layer;
    vk_eye_layer = hud_layer;
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(hb), VK_IMAGE_LAYOUT_GENERAL};
    vk_eye_layer = keep;
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {x, y, w, h, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {0, 0, 0, 0, 0, 0, 1, 1};   // (the HUD image and the eye image are stored alike: no flip, whole image)
    present_push(cb, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
}
// The picture that supplies a descriptor to the HUD shader's non-texture modes (vignette, veil, tint, brackets, lens mask) when there is no HUD panel image
// (the HUD left in the eye images, LARECOMP_SSHD_XR_HUDQUAD=0: hud_fake_tex never exists, and those overlays used to vanish silently on the Quest).
static TexBackend *overlay_pic;
void vk_set_overlay_pic(TexBackend *b) { overlay_pic = b; }
static void present_hud_draw(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8]) {
    TexBackend *b = hud_fake_tex.backend;
    if ((!b || !b->image) && (pv[1] != 0.0f || pv[2] != 0.0f)) b = overlay_pic;
    if (!b || !b->image) return;
    VkPipeline p = present_pipeline_v(g_vk.sc_format, true);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    // (the panel may hang partly outside its eye's half: the scissor keeps it inside the half, set by the caller's clip rectangle)
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    present_push(cb, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Test recording: LARECOMP_VIDEO=<file.mkv> (with LARECOMP_AUDIO_WAV, whose length is the clock: a picture is repeated or left out so that the file keeps 30
// pictures per second of recorded sound), from the first present the WAV has sound at, or LARECOMP_VIDEO_FROM=<frame> on. Needs ffmpeg in the PATH; the log line says
// where in the WAV the film begins (the two can be joined afterwards). Costs a wait for the graphics card per picture: for films, not for speed.
static FILE *video_pipe;
static uint64_t video_start, video_n;
#if defined(_WIN32)
#define VIDEO_OPEN(cmd) _popen(cmd, "wb")
#else
#define VIDEO_OPEN(cmd) popen(cmd, "w")
#endif
static void video_write(const void *px, uint32_t w, uint32_t h, uint64_t want) {
    static uint32_t vw, vh;
    if (!video_pipe) {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt rgba -s %ux%u -r 30 -i - -vf scale=1280:720 -c:v libx264 -preset ultrafast -crf 15 -pix_fmt yuv420p \"%s\"", w, h, getenv("LARECOMP_VIDEO"));
        video_pipe = VIDEO_OPEN(cmd);
        vw = w, vh = h;
        LOG("[video] recording %ux%u from wav frame %llu: %s\n", w, h, (unsigned long long)video_start, video_pipe ? "ok" : "could not start ffmpeg");
    }
    if (!video_pipe || w != vw || h != vh) return;
    for (; video_n < want; video_n++)
        if (fwrite(px, (size_t)w * h * 4, 1, video_pipe) != 1) { LOG("[video] ended at picture %llu\n", (unsigned long long)video_n); video_n = ~0ull; return; }
    fflush(video_pipe);
}
void renderer_save_texture_tex(TexBackend *b, const char *path);
static uint64_t video_want;   // (not 0: the next saved picture goes to the film)
void renderer_video_frame(TexBackend *b, uint64_t frame) {
    extern _Atomic uint64_t g_audio_wav_frames;
    extern _Atomic uint32_t g_audio_wav_rate;
    static int on = -1;
    static uint64_t from;
    if (on < 0) { const char *e = getenv("LARECOMP_VIDEO"), *f = getenv("LARECOMP_VIDEO_FROM"); on = e && *e, from = f ? strtoull(f, NULL, 10) : 1; }
    const uint32_t rate = g_audio_wav_rate;
    if (!on || !rate || frame < from || video_n == ~0ull) return;
    const uint64_t at = g_audio_wav_frames;
    if (!video_start) video_start = at ? at : 1;
    const uint64_t want = (at - (video_start > at ? at : video_start)) * 30 / rate + 1;
    if (want <= video_n) return;
    video_want = want;
    renderer_save_texture_tex(b, "frame_video");
    video_want = 0;
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "exec.c:5985");
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    present_push(cb, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    if (video_want) video_write(out.ptr, w, h, video_want);
    else vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        rtp_read(RTP_CMD, (uint64_t)(uintptr_t)r, r->size ? r->size : sizeof *r);
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_BARRIER:
            if (r->x[0]) {
                // NVN barriers can order attachment writes and subsequent texture reads.
                // A Vulkan memory barrier must be outside dynamic rendering.
                vk_end_pass();
                st.rt_dirty = true;
                vk_full_barrier(vk_cmd());
                guest_copy_flush();
            }
            break;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: st.program = (NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; break;
        case CMD_SET_DEPTH_CLAMP: st.depth_clamp = r->x[0] != 0; break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (index < st.rt.ncolor) inv_ev("clear color %d of %s", index, inv_name(st.rt.color[index]));
            if (getenv("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t || t->video_uploaded) break;
            inv_ev("clear texture %s", inv_name(t));
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            inv_ev("clear depth/stencil of %s", inv_name(st.rt.depth));
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); vc_list_epoch++; break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            vc_list_epoch++;
            break;
        case CMD_FENCE_SYNC: {
            vc_list_epoch++;
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            // (nvnCommandBufferFenceSync(cmd, sync, condition, flush): the sync is r->x[0]. This read r->x[1], the condition, which is 0: a fence
            // in a command list was never set and every wait on it returned at once. Kept that way without the render thread (the old path's
            // timing is unchanged); the render thread needs the real fence: it is what holds the game back from the buffers a queued frame reads.)
            if (rthr_on()) { if (r->x[0]) nvn_sync_set_seq(r->x[0], renderer_fence_seq()); }
            else if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            vc_list_epoch++;
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            out[0] = 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); vc_list_epoch++; break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            vc_list_epoch++;
            break;
        default: break;
        }
        p += r->size;
    }
}

void backend_execute(uint64_t handle) {
    PROF_T0();
    vc_list_epoch++;  // (a command list of the game: its draws see guest memory as it is now)
    exec_list(handle, 0);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
}
