// The render thread: see render_thread.h and sshd/docs/render-thread.md.
#define _GNU_SOURCE  // (dl_iterate_phdr / struct dl_phdr_info on Linux)
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform.h"
#include "../rt.h"
#include "render_thread.h"

_Thread_local int g_rthr_side;
int g_rthr_check;
static int on = -1;

typedef struct { void *game, *render; size_t size, off; bool up; const char *name; } Pair;
#define MAX_PAIRS 64
static Pair pairs[MAX_PAIRS];
static int npairs;
static size_t down_size, up_size;
static void (*captures[32])(void);
static int ncaptures;

typedef struct { void (*fn)(void *); uint8_t data[96]; uint8_t *snap; } Item;
#define QN 256
static Item q[QN];
static uint64_t q_tail, q_done;  // tickets: an item's ticket is its 1-based position; q_done = the last finished
static bool busy;
static int pause_req, paused;
static pthread_t pause_owner;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER, up_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_work = PTHREAD_COND_INITIALIZER, cv_done = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static bool started;
static uint8_t *up_stage;
static uint64_t up_gen, up_taken, up_frame;
static _Atomic uint64_t st_game_frames, fb_frame;
static _Atomic uint64_t st_items, st_snaps, st_pauses, st_waits, st_wait_ns, st_start_sleep_ns, st_depth_wait_ns, st_frames;

bool rthr_on(void) {
    if (on < 0) {
        const char *e = getenv("LARECOMP_RENDER_THREAD"), *c = getenv("LARECOMP_RENDER_THREAD_CHECK");
        // Default: ON in the Quest app (the quest flavor: Android + OpenXR), where it was measured (sshd/docs/render-thread.md); off everywhere
        // else until someone measures it there. LARECOMP_RENDER_THREAD=0 in sshd.env turns it off without a rebuild, =1 turns it on anywhere.
#if defined(__ANDROID__) && defined(SKY_XR)
        on = !(e && *e && atoi(e) == 0);
#else
        on = e && atoi(e) != 0;
#endif
        g_rthr_check = on && c ? atoi(c) : 0;
        if (on) LOG("[rthr] render thread on: command lists and present run one frame behind the game thread%s\n", g_rthr_check ? " (check mode)" : "");
    }
    return on;
}

void rthr_share(void *game, void *render, size_t size, bool up, const char *name) {
    if (npairs == MAX_PAIRS) { LOG("[rthr] too many shared pairs (%s)\n", name); abort(); }
    size_t *total = up ? &up_size : &down_size;
    pairs[npairs++] = (Pair){game, render, size, *total, up, name};
    *total += (size + 15) & ~(size_t)15;
}
void rthr_capture(void (*fn)(void)) { if (ncaptures < 32) captures[ncaptures++] = fn; }
static void (*applieds[8])(void);
static int napplieds;
void rthr_applied(void (*fn)(void)) { if (napplieds < 8) applieds[napplieds++] = fn; }

static uint8_t *snapshot(void) {
    for (int i = 0; i < ncaptures; i++) captures[i]();
    uint8_t *s = malloc(down_size ? down_size : 16);
    for (int i = 0; i < npairs; i++) if (!pairs[i].up) memcpy(s + pairs[i].off, pairs[i].game, pairs[i].size);
    atomic_fetch_add(&st_snaps, 1);
    return s;
}
static void apply(const uint8_t *s) {
    for (int i = 0; i < npairs; i++) if (!pairs[i].up) memcpy(pairs[i].render, s + pairs[i].off, pairs[i].size);
}
static void up_publish(void) {  // render thread, end of a frame
    pthread_mutex_lock(&up_mu);
    if (!up_stage) up_stage = malloc(up_size ? up_size : 16);
    for (int i = 0; i < npairs; i++) if (pairs[i].up) memcpy(up_stage + pairs[i].off, pairs[i].render, pairs[i].size);
    up_gen++;
    up_frame = atomic_load(&st_frames);
    pthread_mutex_unlock(&up_mu);
}
uint64_t rthr_feedback_lag(void) { uint64_t g = atomic_load(&st_game_frames), f = atomic_load(&fb_frame); return on > 0 && g > f ? g - f : 0; }
void rthr_feedback(void) {
    if (!rthr_on()) return;
    pthread_mutex_lock(&up_mu);
    if (up_gen != up_taken && up_stage) {
        for (int i = 0; i < npairs; i++) if (pairs[i].up) memcpy(pairs[i].game, up_stage + pairs[i].off, pairs[i].size);
        up_taken = up_gen;
        atomic_store(&fb_frame, up_frame);
    }
    pthread_mutex_unlock(&up_mu);
}

// ---- pacing
static _Atomic uint64_t frame_start_ns;   // render thread: when the frame in work was begun (0: between frames)
static _Atomic uint64_t render_ema_ns;    // one frame on the render thread, begin to end (with its pacing sleeps)
static uint64_t game_ema_ns, game_start_ns, prev_present, cur_present;
static int late_start = -1;
static void rthr_wait_quiet(uint64_t ticket);
static bool item_is_first_of_frame = true;

void rthr_frame_rendered(void) {
    uint64_t t0 = atomic_load(&frame_start_ns), now = plat_now_ns();
    if (t0 && now - t0 < 200000000ull) {
        uint64_t e = atomic_load(&render_ema_ns), d = now - t0;
        atomic_store(&render_ema_ns, e ? e + (uint64_t)(((int64_t)d - (int64_t)e) / 5) : d);
    }
    atomic_store(&frame_start_ns, 0);
    item_is_first_of_frame = true;
    atomic_fetch_add(&st_frames, 1);
    up_publish();
}
void rthr_frame_queued(uint64_t present_ticket) {
    uint64_t now = plat_now_ns();
    if (game_start_ns && now - game_start_ns < 200000000ull) {
        uint64_t d = now - game_start_ns;
        game_ema_ns = game_ema_ns ? game_ema_ns + (uint64_t)(((int64_t)d - (int64_t)game_ema_ns) / 5) : d;
    }
    prev_present = cur_present, cur_present = present_ticket;
    atomic_fetch_add(&st_game_frames, 1);
}
void rthr_frame_start_wait(void) {
    if (!rthr_on()) return;
    if (late_start < 0) { const char *e = getenv("LARECOMP_RENDER_THREAD_LATE_START"); late_start = !e || atoi(e) != 0; }
    uint64_t t0 = plat_now_ns();
    rthr_wait_quiet(prev_present);  // depth: the frame before the one just queued is done (the render thread is in the queued one now, or about to be)
    uint64_t t1 = plat_now_ns();
    atomic_fetch_add(&st_depth_wait_ns, t1 - t0);
    if (late_start && !rthr_idle()) {
        // the render thread is free again at about (start of the queued frame + one render frame): start so that this game frame is ready just then
        uint64_t s = atomic_load(&frame_start_ns), r = atomic_load(&render_ema_ns), margin = 1000000ull;
        if (!s) s = t1;
        uint64_t free_at = s + r, need = game_ema_ns + margin;
        if (r && game_ema_ns && free_at > t1 + need && free_at - need - t1 < 50000000ull) {
            plat_sleep_until_ns(free_at - need);
            atomic_fetch_add(&st_start_sleep_ns, plat_now_ns() - t1);
        }
    }
    game_start_ns = plat_now_ns();
}

// ---- check mode 2 (LARECOMP_RENDER_THREAD_CHECK=2, Linux / Android): which statics of the runtime does the game thread write, and which
// the render thread? Every queued item is run in lockstep (the game thread waits for it), and the library's writable data is compared
// with a copy before and after each: what changed while the game thread ran is "game", while the render thread ran "render" (other threads'
// writes land in either). Logged as library offsets every 1800 frames; sshd/tools/rthr_check.py names them and lists the ones that are
// written by the game thread, are not a shared pair and belong to a file the draw path uses: the candidates for a missed snapshot.
#if !defined(_WIN32)
#include <link.h>
static struct { uintptr_t lo, hi, bias; } chk_seg[8];
static int chk_nseg;
static uint8_t *chk_shadow[8], *chk_flags[8];
static int chk_phdr(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size, (void)data;
    uintptr_t me = (uintptr_t)&g_rthr_check;
    bool mine = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_LOAD && me >= info->dlpi_addr + ph->p_vaddr && me < info->dlpi_addr + ph->p_vaddr + ph->p_memsz) mine = true;
    }
    if (!mine) return 0;
    for (int i = 0; i < info->dlpi_phnum && chk_nseg < 8; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_W)) continue;
        chk_seg[chk_nseg].lo = (info->dlpi_addr + ph->p_vaddr + 15) & ~(uintptr_t)15;
        chk_seg[chk_nseg].hi = (info->dlpi_addr + ph->p_vaddr + ph->p_memsz) & ~(uintptr_t)15;
        chk_seg[chk_nseg].bias = info->dlpi_addr;
        chk_nseg++;
    }
    return 1;
}
static void chk_diff(int who) {  // who: 1 the game thread ran since the last call, 2 the render thread did, 0: only take the copy
    static bool init;
    if (!init) {
        init = true;
        dl_iterate_phdr(chk_phdr, NULL);
        for (int i = 0; i < chk_nseg; i++) {
            size_t n = chk_seg[i].hi - chk_seg[i].lo;
            chk_shadow[i] = malloc(n), chk_flags[i] = calloc(n / 16 + 1, 1);
            memcpy(chk_shadow[i], (void *)chk_seg[i].lo, n);
            LOG("[rthr] CHECK statics: data segment %d, %zu KB at library offset %#zx\n", i, n / 1024, (size_t)(chk_seg[i].lo - chk_seg[i].bias));
        }
        return;
    }
    for (int i = 0; i < chk_nseg; i++) {
        size_t n = chk_seg[i].hi - chk_seg[i].lo;
        const uint64_t *cur = (const uint64_t *)chk_seg[i].lo;
        uint64_t *sh = (uint64_t *)chk_shadow[i];
        for (size_t k = 0; k < n / 16; k++)
            if (cur[2 * k] != sh[2 * k] || cur[2 * k + 1] != sh[2 * k + 1]) { chk_flags[i][k] |= (uint8_t)who; sh[2 * k] = cur[2 * k], sh[2 * k + 1] = cur[2 * k + 1]; }
    }
}
static void chk_report(void) {
    int lines = 0;
    for (int i = 0; i < chk_nseg; i++) {
        size_t n = (chk_seg[i].hi - chk_seg[i].lo) / 16;
        for (int p = 0; p < npairs; p++) {  // (the shared pairs: flag 4)
            for (int c = 0; c < 2; c++) {
                uintptr_t a = (uintptr_t)(c ? pairs[p].render : pairs[p].game);
                if (a < chk_seg[i].lo || a >= chk_seg[i].hi) continue;
                for (size_t k = (a - chk_seg[i].lo) / 16; k <= (a + pairs[p].size - 1 - chk_seg[i].lo) / 16 && k < n; k++) chk_flags[i][k] |= 4;
            }
        }
        for (size_t k = 0; k < n && lines < 6000;) {
            uint8_t f = chk_flags[i][k];
            if (!(f & 3)) { k++; continue; }
            size_t e = k + 1;
            while (e < n && chk_flags[i][e] == f) e++;
            LOG("[rthr] CHECK static %#zx len %zu written by %s%s\n", (size_t)(chk_seg[i].lo + k * 16 - chk_seg[i].bias), (e - k) * 16,
                (f & 3) == 3 ? "both" : (f & 1) ? "game" : "render", f & 4 ? " (shared pair)" : "");
            lines++, k = e;
        }
    }
    LOG("[rthr] CHECK statics: %d ranges listed (cumulative; sshd/tools/rthr_check.py <log> <unstripped libmain.so> names them)\n", lines);
}
#else
static void chk_diff(int who) { (void)who; }
static void chk_report(void) {}
#endif

// ---- the queue
extern void vk_fp_thread(const char *name) __attribute__((weak));
static void test_delay(void);
static void *render_main(void *arg) {
    (void)arg;
    if (vk_fp_thread) vk_fp_thread("sky-render");
    g_rthr_side = 1;
    pthread_mutex_lock(&mu);
    for (;;) {
        for (;;) {  // (a pause is granted only with the queue empty, and holds until its owner resumes)
            if (!pause_req) paused = 0;
            else if (q_done == q_tail && !paused) { paused = 1; pthread_cond_broadcast(&cv_done); }
            if (q_done != q_tail && !paused) break;
            pthread_cond_wait(&cv_work, &mu);
        }
        Item it = q[q_done % QN];
        busy = true;
        pthread_mutex_unlock(&mu);
        if (item_is_first_of_frame) { item_is_first_of_frame = false; atomic_store(&frame_start_ns, plat_now_ns()); }
        test_delay();
        if (it.snap) { apply(it.snap); free(it.snap); for (int i = 0; i < napplieds; i++) applieds[i](); }
        it.fn(it.data);
        atomic_fetch_add(&st_items, 1);
        pthread_mutex_lock(&mu);
        busy = false;
        q_done++;
        pthread_cond_broadcast(&cv_done);
    }
    return NULL;
}

static _Atomic int fallback_req;
static const char *fallback_why;
void rthr_request_fallback(const char *why) {
    static int use = -1;
    if (use < 0) { const char *e = getenv("LARECOMP_RENDER_THREAD_RECOVER"); use = !(e && atoi(e) == 0); }
    if (!use || on <= 0 || atomic_exchange(&fallback_req, 1)) return;
    fallback_why = why;
    LOG("[rthr] RECOVERY asked for: %s. The render thread is turned off at the next queued item.\n", why);
}
uint64_t rthr_frames_rendered(void) { return atomic_load(&st_frames); }
static _Atomic int resume_req, recovered_off;
static int resumes;
bool rthr_recovered_off(void) { return atomic_load(&recovered_off) != 0; }
void rthr_request_resume(void) { if (atomic_load(&recovered_off)) atomic_store(&resume_req, 1); }
bool rthr_try_resume(void) {
    if (on != 0 || !atomic_load(&recovered_off) || !atomic_load(&resume_req) || g_rthr_side) return false;
    atomic_store(&resume_req, 0);
    if (resumes >= 3) { static bool said; if (!said) { said = true; LOG("[rthr] the render thread stays off: it was recovered 3 times in this session\n"); } return false; }
    resumes++;
    for (int i = 0; i < npairs; i++) if (pairs[i].up) memcpy(pairs[i].render, pairs[i].game, pairs[i].size);  // (what the draw path learned while it ran inline)
    atomic_store(&fallback_req, 0);   // (armed again: without this the next queued item turned the thread off at once, run r_win_rec)
    atomic_store(&recovered_off, 0);
    on = 1;
    LOG("[rthr] the swapchain image waits are quick again: render thread ON again (resume %d of 3)\n", resumes);
    return true;
}
// (test) LARECOMP_RENDER_THREAD_TEST_DELAY=<ms>:<from>:<to>: the render thread sleeps that long before every item of its frames from..to (a starved thread during a stage load)
static void test_delay(void) {
    static int ms = -1;
    static uint64_t from, to;
    if (ms < 0) { const char *e = getenv("LARECOMP_RENDER_THREAD_TEST_DELAY"); unsigned long long a = 0, b = 0; ms = 0; if (e) sscanf(e, "%d:%llu:%llu", &ms, &a, &b); from = a, to = b; }
    uint64_t f = atomic_load(&st_frames);
    if (ms > 0 && f >= from && f < to) plat_sleep_until_ns(plat_now_ns() + (uint64_t)ms * 1000000ull);
}
uint64_t rthr_post(void (*fn)(void *), const void *data, size_t size, bool snap) {
    if (size > sizeof q[0].data) { LOG("[rthr] item too large (%zu)\n", size); abort(); }
    if (!g_rthr_side && atomic_load(&fallback_req) && on > 0) {  // recovery: everything queued first, then never again
        static pthread_mutex_t fb_mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&fb_mu);
        if (on > 0) {
            uint64_t t0 = plat_now_ns();
            rthr_wait(rthr_last_ticket());
            rthr_feedback();
            on = 0;
            atomic_store(&recovered_off, 1), atomic_store(&resume_req, 0);
            LOG("[rthr] RECOVERY: render thread OFF until the waits are quick again (%s); the queue ran empty in %.0f ms; lists and present run inside the game's calls again\n",
                fallback_why ? fallback_why : "?", (plat_now_ns() - t0) / 1e6);
        }
        pthread_mutex_unlock(&fb_mu);
    }
    if (on == 0) {  // (turned off by a recovery while the caller was on its way here)
        uint8_t tmp[96];
        if (size) memcpy(tmp, data, size);
        fn(tmp);
        return 0;
    }
    if (g_rthr_side) {  // from the render thread itself (or inside a pause): now
        uint8_t tmp[96];
        if (size) memcpy(tmp, data, size);
        fn(tmp);
        return 0;
    }
    uint8_t *s = snap ? snapshot() : NULL;
    static pthread_mutex_t chk_mu = PTHREAD_MUTEX_INITIALIZER;  // (check mode 2: one posting thread at a time, or the render thread's writes for one would count as the other's)
    if (g_rthr_check >= 2) { pthread_mutex_lock(&chk_mu); if (started) chk_diff(1); }
    pthread_mutex_lock(&mu);
    if (!started) {
        started = true;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 8u << 20);
        if (pthread_create(&thread, &at, render_main, NULL)) { LOG("[rthr] pthread_create failed\n"); abort(); }
    }
    while (q_tail - q_done >= QN) pthread_cond_wait(&cv_done, &mu);
    Item *it = &q[q_tail % QN];
    it->fn = fn, it->snap = s;
    if (size) memcpy(it->data, data, size);
    uint64_t t = ++q_tail;
    pthread_cond_signal(&cv_work);
    pthread_mutex_unlock(&mu);
    if (g_rthr_check >= 2) {  // (lockstep: see chk_diff)
        rthr_wait(t);
        chk_diff(2);
        static uint64_t n;
        if (++n % 3000 == 0) chk_report();
        pthread_mutex_unlock(&chk_mu);
    }
    return t;
}
void rthr_wait(uint64_t ticket) {
    if (!ticket || g_rthr_side) return;
    pthread_mutex_lock(&mu);
    if (q_done < ticket) {
        uint64_t t0 = plat_now_ns();
        while (q_done < ticket) pthread_cond_wait(&cv_done, &mu);
        atomic_fetch_add(&st_waits, 1), atomic_fetch_add(&st_wait_ns, plat_now_ns() - t0);
    }
    pthread_mutex_unlock(&mu);
}
static void rthr_wait_quiet(uint64_t ticket) {
    if (!ticket || g_rthr_side) return;
    pthread_mutex_lock(&mu);
    while (q_done < ticket) pthread_cond_wait(&cv_done, &mu);
    pthread_mutex_unlock(&mu);
}
uint64_t rthr_last_ticket(void) { pthread_mutex_lock(&mu); uint64_t t = q_tail; pthread_mutex_unlock(&mu); return t; }
uint64_t rthr_done_ticket(void) { pthread_mutex_lock(&mu); uint64_t t = q_done; pthread_mutex_unlock(&mu); return t; }
bool rthr_idle(void) { pthread_mutex_lock(&mu); bool i = q_done == q_tail && !busy; pthread_mutex_unlock(&mu); return i; }
void rthr_notify(void) { pthread_mutex_lock(&mu); pthread_cond_broadcast(&cv_done); pthread_mutex_unlock(&mu); }
void rthr_wait_until(bool (*pred)(void *), void *arg) {
    if (g_rthr_side) return;
    pthread_mutex_lock(&mu);
    if (!pred(arg) && !(q_done == q_tail && !busy)) {
        uint64_t t0 = plat_now_ns();
        while (!pred(arg) && !(q_done == q_tail && !busy)) pthread_cond_wait(&cv_done, &mu);
        atomic_fetch_add(&st_waits, 1), atomic_fetch_add(&st_wait_ns, plat_now_ns() - t0);
    }
    pthread_mutex_unlock(&mu);
}

// Pause: the caller becomes the renderer's only user, with the render thread's copies made current (and the feedback taken after).
static _Thread_local int pause_depth;
static _Thread_local bool pause_fake;
void rthr_pause(void) {
    if (!rthr_on()) return;
    if (g_rthr_side && !pause_depth) return;  // the render thread itself
    if (pause_depth++) return;
    uint8_t *s = snapshot();
    pthread_mutex_lock(&mu);
    if (!started) {  // (nothing was queued yet: there is no thread to hold)
        pthread_mutex_unlock(&mu);
        apply(s), free(s);
        g_rthr_side = 1, pause_fake = true;
        return;
    }
    while (pause_req && !pthread_equal(pause_owner, pthread_self())) pthread_cond_wait(&cv_done, &mu);  // (another thread's pause)
    pause_req++;
    pause_owner = pthread_self();
    while (q_done != q_tail || busy || !paused) { pthread_cond_broadcast(&cv_work); pthread_cond_wait(&cv_done, &mu); }
    pthread_mutex_unlock(&mu);
    apply(s);
    free(s);
    g_rthr_side = 1;
    atomic_fetch_add(&st_pauses, 1);
}
void rthr_resume(void) {
    if (!rthr_on() || !pause_depth) return;
    if (--pause_depth) return;
    g_rthr_side = 0;
    for (int i = 0; i < npairs; i++) if (pairs[i].up) memcpy(pairs[i].game, pairs[i].render, pairs[i].size);
    if (pause_fake) { pause_fake = false; return; }
    pthread_mutex_lock(&mu);
    pause_req--;
    pthread_cond_broadcast(&cv_work);
    pthread_cond_broadcast(&cv_done);
    pthread_mutex_unlock(&mu);
}

void rthr_live_(const char *file, int line, uint64_t addr) {
    static struct { const char *file; int line; uint64_t n; } seen[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    if (pause_depth) return;  // (inside a pause the game thread stands still: live = what the frame was queued with)
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) {
        if (seen[i].file == file && seen[i].line == line) { seen[i].n++; break; }
        if (!seen[i].file) {
            seen[i].file = file, seen[i].line = line, seen[i].n = 1;
            LOG("[rthr] CHECK: the render thread reads the game's memory directly at %s:%d (address %llx): capture it on the game thread (render_thread.h)\n", file, line,
                (unsigned long long)addr);
            break;
        }
    }
    pthread_mutex_unlock(&m);
}

const char *rthr_stats(void) {
    static char s[256];
    static uint64_t last_frames, last_sleep, last_depth, last_wait;
    uint64_t f = atomic_load(&st_frames), sl = atomic_load(&st_start_sleep_ns), dp = atomic_load(&st_depth_wait_ns), w = atomic_load(&st_wait_ns);
    uint64_t n = f - last_frames ? f - last_frames : 1;
    snprintf(s, sizeof s, "render thread: frame %.1f ms, game %.1f ms; per frame: late start %.1f ms, waiting for the frame before %.1f ms, other waits %.1f ms; %llu pauses",
             atomic_load(&render_ema_ns) / 1e6, game_ema_ns / 1e6, (double)(sl - last_sleep) / n / 1e6, (double)(dp - last_depth) / n / 1e6,
             (double)(w - last_wait) / n / 1e6, (unsigned long long)atomic_load(&st_pauses));
    last_frames = f, last_sleep = sl, last_depth = dp, last_wait = w;
    return s;
}
