// Render-thread research probe (LARECOMP_RT_PROBE=1; off: one predictable branch per hook). See sshd/docs/render-thread.md.
// It answers, on the running game, the questions a render thread depends on:
//  1. the frame's timeline on the game thread: logic, command recording, list execution (our translation), fence waits, present;
//  2. S check ("streaming"): is the memory a draw reads at execution the same as when the draw was RECORDED? (constant
//     buffers, index data, the head of each vertex stream: copied at record time, compared at execution);
//  3. P check ("pipelining"): is the memory frame N's execution read still the same when the game has finished frame N+1's
//     logic (deadline A: its first recorded draw) and when it presents frame N+1 (deadline B)? That is how long a render
//     thread running one frame behind needs it.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../platform.h"
#include "../rt.h"
#include "nvn.h"
#include "rt_probe.h"

int g_rtp = -1;
static int rtp_check = 1;  // LARECOMP_RT_PROBE_CHECK=0: the timeline only (no copies, no hashes: true timings)
static uint64_t rtp_every = 600;

typedef struct { uint64_t t; uint32_t kind; uint64_t a, b; } Ev;
static Ev ev[8192];
static int nev;
static uint64_t frame_no, t_prev_present_end, t_first_draw, t_present_begin, exec_ns, sync_ns, t_exec0, present_ns;
static uint32_t draws_rec, nsubmit, nlists, nsync;
static struct { double logic, record, exec, sync, present, total; uint64_t frames, draws, submits, lists, syncs; } acc;

// ---- record-time shadow of the binds and copies of what a draw will read
typedef struct { uint64_t addr, size; } R2;
static R2 sh_ub[6][18], sh_vb[16];
typedef struct { uint64_t addr; uint32_t len, off; } Cp;       // a record-time copy: arena[off .. off+len)
typedef struct { const void *rec; uint32_t first, n; } RecDraw;  // its copies: cps[first .. first+n)
#define ARENA (96u << 20)
#define MAXCP (1u << 18)
#define MAXRD (1u << 14)
static uint8_t *arena;
static uint32_t arena_used;
static Cp *cps;
static uint32_t ncp;
static RecDraw *rds;
static uint32_t nrd;
static uint32_t rd_tab[1 << 15];  // rec pointer -> index + 1
static const RecDraw *cur_rd;

// ---- execution-time reads (the P check)
typedef struct { uint64_t addr, hash; uint32_t size, kind; } Rd;
#define MAXREAD (1u << 17)
static Rd *reads[2];
static uint32_t nreads[2];
static int cur;  // reads[cur]: the frame being executed; reads[!cur]: the frame before
static uint32_t read_tab[1 << 18];
static bool a_done;
static const char *kname[RTP_KINDS] = {"cbuf", "index", "vertex", "cmd"};
static struct { uint64_t n, s_same, s_diff, s_nocopy, a_diff, b_diff, bytes; } k[RTP_KINDS];
static int said_s, said_p;

static uint64_t hash_bytes(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 0xff51afd7ed558ccdull; h ^= h >> 29; }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001b3ull;
    return h;
}

void rtp_init(void) {
    const char *e = getenv("LARECOMP_RT_PROBE");
    g_rtp = e && atoi(e) != 0;
    if (!g_rtp) return;
    if (atoi(e) > 1) rtp_every = (uint64_t)atoi(e);
    { const char *c = getenv("LARECOMP_RT_PROBE_CHECK"); rtp_check = !c || atoi(c) != 0; }
    arena = malloc(ARENA), cps = malloc(MAXCP * sizeof *cps), rds = malloc(MAXRD * sizeof *rds);
    reads[0] = malloc(MAXREAD * sizeof(Rd)), reads[1] = malloc(MAXREAD * sizeof(Rd));
    LOG("[rtp] render-thread probe on (a report every %llu frames)\n", (unsigned long long)rtp_every);
}

void rtp_ev_(uint32_t kind, uint64_t a, uint64_t b) {
    if (nev < 8192) ev[nev++] = (Ev){plat_now_ns(), kind, a, b};
}

void rtp_bind_ubuf_(int stage, uint64_t first, uint64_t n, const void *ranges) {
    const R2 *r = ranges;
    for (uint64_t i = 0; i < n && first + i < 18 && stage < 6; i++) sh_ub[stage][first + i] = r[i];
}
void rtp_bind_vbuf_(uint64_t first, uint64_t n, const void *ranges) {
    const R2 *r = ranges;
    for (uint64_t i = 0; i < n && first + i < 16; i++) sh_vb[first + i] = r[i];
}
static void copy_range(uint64_t addr, uint64_t size, uint32_t cap) {
    if (!addr || !size || ncp >= MAXCP) return;
    uint32_t len = size > cap ? cap : (uint32_t)size;
    if (arena_used + len > ARENA) return;
    memcpy(arena + arena_used, (const void *)(uintptr_t)addr, len);
    cps[ncp++] = (Cp){addr, len, arena_used};
    arena_used += len;
}
static void p_check(int which);
void rtp_rec_draw_(const void *rec, int indexed, uint32_t itype, uint64_t iaddr, uint64_t count) {
    if (!draws_rec) {
        t_first_draw = plat_now_ns();
        rtp_ev_(RTP_FIRST_DRAW, 0, 0);
        if (!a_done) { a_done = true; p_check(0); }
    }
    draws_rec++;
    if (nrd >= MAXRD || !rtp_check) return;
    RecDraw *d = &rds[nrd];
    d->rec = rec, d->first = ncp;
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 18; i++) copy_range(sh_ub[s][i].addr, sh_ub[s][i].size, 4096);
    for (int i = 0; i < 16; i++) copy_range(sh_vb[i].addr, sh_vb[i].size, 4096);
    if (indexed) copy_range(iaddr, count * (itype == 0 ? 1 : itype == 1 ? 2 : 4), 65536);
    d->n = ncp - d->first;
    uint32_t h = (uint32_t)(((uintptr_t)rec * 0x9E3779B97F4A7C15ull) >> 49);
    while (rd_tab[h]) h = (h + 1) & 0x7FFF;
    rd_tab[h] = ++nrd;
}

void rtp_exec_draw_(const void *rec) {
    cur_rd = NULL;
    uint32_t h = (uint32_t)(((uintptr_t)rec * 0x9E3779B97F4A7C15ull) >> 49);
    for (; rd_tab[h]; h = (h + 1) & 0x7FFF)
        if (rds[rd_tab[h] - 1].rec == rec) { cur_rd = &rds[rd_tab[h] - 1]; return; }
}

void rtp_read_(int kind, uint64_t addr, uint64_t size) {
    if (!addr || !size || !rtp_check) return;
    uint32_t cap = kind == RTP_VERTEX ? 4096 : 1u << 20;  // (a vertex range is bound with the buffer's size, which may run past what is mapped)
    uint32_t len = size > cap ? cap : (uint32_t)size;
    k[kind].n++, k[kind].bytes += len;
    if (kind != RTP_CMD) {  // S: against the record-time copy
        const Cp *c = NULL;
        for (uint32_t i = 0; cur_rd && i < cur_rd->n; i++) if (cps[cur_rd->first + i].addr == addr) { c = &cps[cur_rd->first + i]; break; }
        if (!c) k[kind].s_nocopy++;
        else {
            uint32_t m = c->len < len ? c->len : len;
            if (!memcmp(arena + c->off, (const void *)(uintptr_t)addr, m)) k[kind].s_same++;
            else {
                k[kind].s_diff++;
                if (said_s++ < 30) {
                    uint32_t at = 0;
                    const uint8_t *x = arena + c->off, *y = (const uint8_t *)(uintptr_t)addr;
                    while (at < m && x[at] == y[at]) at++;
                    LOG("[rtp] S diff: %s %llx+%u changed between record and execution (first byte %u; frame %llu, draw record %p)\n", kname[kind],
                        (unsigned long long)addr, m, at, (unsigned long long)frame_no, cur_rd->rec);
                }
            }
        }
    }
    // P: remember what was read (each range once a frame)
    uint32_t h = (uint32_t)(((addr ^ ((uint64_t)len << 40)) * 0x9E3779B97F4A7C15ull) >> 46);
    for (; read_tab[h]; h = (h + 1) & 0x3FFFF) {
        const Rd *r = &reads[cur][read_tab[h] - 1];
        if (r->addr == addr && r->size == len) return;
    }
    if (nreads[cur] >= MAXREAD) return;
    reads[cur][nreads[cur]] = (Rd){addr, hash_bytes((const void *)(uintptr_t)addr, len), len, (uint32_t)kind};
    read_tab[h] = ++nreads[cur];
}

static void p_check(int which) {  // 0: A (the next frame's first recorded draw), 1: B (the next frame's present)
    const Rd *r = reads[!cur];
    for (uint32_t i = 0; i < nreads[!cur]; i++) {
        if (hash_bytes((const void *)(uintptr_t)r[i].addr, r[i].size) == r[i].hash) continue;
        if (which) k[r[i].kind].b_diff++; else k[r[i].kind].a_diff++;
        if (said_p++ < 40)
            LOG("[rtp] P diff (%s): %s %llx+%u read by frame %llu's execution was rewritten before frame %llu's %s\n", which ? "B" : "A", kname[r[i].kind],
                (unsigned long long)r[i].addr, r[i].size, (unsigned long long)frame_no - 1, (unsigned long long)frame_no, which ? "present" : "first recorded draw");
    }
}

void rtp_exec_(int begin, uint64_t n) {
    uint64_t now = plat_now_ns();
    if (begin) { t_exec0 = now; nsubmit++, nlists += (uint32_t)n; rtp_ev_(RTP_SUBMIT, n, draws_rec); }
    else { exec_ns += now - t_exec0; rtp_ev_(RTP_SUBMIT_END, 0, 0); }
}
void rtp_sync_(uint64_t ns, uint64_t sync) { sync_ns += ns; nsync++; rtp_ev_(RTP_SYNC_WAIT, sync, ns); }

void rtp_present_(int begin) {
    uint64_t now = plat_now_ns();
    if (begin) {
        t_present_begin = now;
        rtp_ev_(RTP_PRESENT, 0, 0);
        if (!a_done) { a_done = true; p_check(0); }
        p_check(1);
        return;
    }
    rtp_ev_(RTP_PRESENT_END, 0, 0);
    present_ns = now - t_present_begin;
    if (t_prev_present_end && draws_rec) {
        double logic = (double)(t_first_draw - t_prev_present_end), all = (double)(t_present_begin - t_first_draw);
        acc.logic += logic, acc.exec += (double)exec_ns, acc.sync += (double)sync_ns, acc.present += (double)present_ns;
        acc.record += all - (double)exec_ns - (double)sync_ns, acc.total += (double)(now - t_prev_present_end);
        acc.frames++, acc.draws += draws_rec, acc.submits += nsubmit, acc.lists += nlists, acc.syncs += nsync;
    }
    frame_no++;
    if (frame_no % rtp_every == 0 && acc.frames) {
        double f = (double)acc.frames * 1e6;
        LOG("[rtp] %llu frames: frame %.2f ms = logic %.2f + record %.2f + execute %.2f + fence waits %.2f + present %.2f | per frame: %.0f draws recorded, %.1f submits, %.1f lists, %.1f waits\n",
            (unsigned long long)acc.frames, acc.total / f, acc.logic / f, acc.record / f, acc.exec / f, acc.sync / f, acc.present / f, (double)acc.draws / acc.frames,
            (double)acc.submits / acc.frames, (double)acc.lists / acc.frames, (double)acc.syncs / acc.frames);
        for (int i = 0; i < RTP_KINDS; i++)
            LOG("[rtp]   %-6s %8llu reads %7.1f MB | S: same %llu, CHANGED %llu, no record copy %llu | P: rewritten before A %llu, before B %llu\n", kname[i],
                (unsigned long long)k[i].n, k[i].bytes / 1048576.0, (unsigned long long)k[i].s_same, (unsigned long long)k[i].s_diff, (unsigned long long)k[i].s_nocopy,
                (unsigned long long)k[i].a_diff, (unsigned long long)k[i].b_diff);
        memset(&acc, 0, sizeof acc);
        memset(k, 0, sizeof k);
        said_s = said_p = 0;
    }
    if (frame_no % rtp_every <= 1) {  // two frames in a row: what alternates between frames (command memory, buffers) shows
        static const char *en[] = {"?", "begin recording", "end recording", "first draw recorded", "submit", "submit done", "fence wait", "queue fence", "queue finish",
                                   "present", "present done", "acquire", "add command memory", "command list fence", "counter", "mark"};
        uint64_t t0 = nev ? ev[0].t : 0;
        LOG("[rtp] timeline of frame %llu (ms after the previous present returned):\n", (unsigned long long)frame_no - 1);
        for (int i = 0; i < nev && i < 200; i++)
            LOG("[rtp]   %7.3f %s %llx %llu\n", (double)(ev[i].t - (t_prev_present_end ? t_prev_present_end : t0)) / 1e6, en[ev[i].kind < 16 ? ev[i].kind : 0],
                (unsigned long long)ev[i].a, (unsigned long long)ev[i].b);
    }
    // the next frame
    t_prev_present_end = plat_now_ns();
    nev = 0, draws_rec = nsubmit = nlists = nsync = 0, exec_ns = sync_ns = 0;
    ncp = nrd = arena_used = 0, cur_rd = NULL;
    memset(rd_tab, 0, sizeof rd_tab);
    cur = !cur, nreads[cur] = 0, a_done = false;
    memset(read_tab, 0, sizeof read_tab);
}
