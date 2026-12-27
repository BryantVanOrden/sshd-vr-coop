// Skyward Sword HD co-op: a second Link actor (profile PLAYER 200) as the partner's body. Off unless LARECOMP_COOP_AVATAR=link2|zelda-link.
// How every address below was found, and what was observed: sshd/docs/partner-avatar.md section 8.
//
// The game assumes ONE player: the dAcPy_c constructor stores `this` in the global PLAYER (main+0x1826AD0), and the camera, the HUD, the
// enemies and nearly all game code read that global. So the second Link (P2) is built by the game's own fBase_make, the global is put back
// to Link 1 right after the constructor, and P2's primary vtable is replaced by a copy whose every slot is a host stub: a virtual call on P2
// (create, execute, draw, delete, ...) sets PLAYER = P2 for the duration of the call (so P2's own code, which reads the global for "itself", sees
// itself), runs the original function, and puts PLAYER back to Link 1. Everything outside P2's own virtual calls (camera, HUD, enemy AI) keeps seeing Link 1.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "coop_sshd.h"
#include "partner_link.h"
#include "sshd_wire.h"

extern uint64_t renderer_present_count(void);

#define FBASE_MAKE (MAIN_BASE + 0xf101b0ull)
#define PROFILE_LIST (MAIN_BASE + 0x2bfe658ull)
#define NOW_LOOP_PROC (MAIN_BASE + 0x1688528ull)
#define STAGE_MGR (MAIN_BASE + 0x2bf9d90ull)
#define S_POS (MAIN_BASE + 0x2bfd8c0ull)
#define S_ROT (MAIN_BASE + 0x2bfd8c8ull)
#define S_SCALE (MAIN_BASE + 0x2bfd8d0ull)
#define S_PARENT (MAIN_BASE + 0x2bfd8d8ull)
#define S_SUBTYPE (MAIN_BASE + 0x2bfd8b8ull)
#define S_ACTORINFO (MAIN_BASE + 0x2bfd8b0ull)
#define S_PARAMS2 (MAIN_BASE + 0x16854b8ull)
#define S_ROOMID (MAIN_BASE + 0x16854c4ull)
#define S_UNKFLAGS (MAIN_BASE + 0x16854bcull)
#define S_VIEWCLIP (MAIN_BASE + 0x16854c0ull)
#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define LINK2 (MAIN_BASE + 0x2bf9940ull)   // the second player global (dAcPy_c::LINK2): set by actorPostCreate (main+0xab6e28), cleared by the delete (0xaaf498); ~3000 readers
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define PLAYER_VT_SLOTS 209  // main+0x1637D28 .. +0x688: the primary vtable (the next words are the secondary bases' tables)
#define F_ID 0x00
#define F_PARAMS 0x0c  // (fBase on the Switch: vtable +0, unique id +8, params1 +0xc, profile +0x10 (u16), lifecycle +0x12, delete request +0x13; the old +4 was the vtable pointer HIGH word = 0x71)
#define F_LIFE 0x12
#define F_DELETE 0x13
#define A_ROTATION 0x13c
#define A_POSITION 0x144
#define A_ROOMID 0x17c

// (reads of the game's memory: the render thread doing one is reported in its check mode, nvn/render_thread.h)
#include "../nvn/render_thread.h"
#define rd16(a) (rthr_live_note(a), rd16_(a))
#define rd64(a) (rthr_live_note(a), rd64_(a))
#define rd32(a) (rthr_live_note(a), rd32_(a))
static uint16_t rd16_(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint64_t rd64_(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint8_t rd8x(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static void wr64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }
static void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static void wr16(uint64_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)a = v; }
static void wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }

static struct {
    uint64_t actor;       // P2
    uint64_t link1;       // P1 when P2 was made
    uint64_t vt_copy;     // the wrapped vtable (guest memory, kept for the process)
    uint32_t id;
    int id_set;
    char stage[8];
    int8_t room, layer;
    uint64_t spawn_frame;
} g_p2;

// ---- P2's own hearts. The game keeps ONE health value (the save's current health, u16 quarter hearts at main+0x5AF0056+4, capacity at +0; the same words runtime/ui/cheats.mm and coop_sshd.c use). During each
// outermost P2 call the value is swapped for P2's own, so the hits P2's damage code takes lower P2's hearts and Link 1's stay as they were; afterwards it is swapped back. P2's hearts are shown by a row of
// small hearts at the top right (runtime/ui/coop_radar.mm) and a toast; reaching 0 does not start the game's death / game-over (that would end Link 1's game): P2 is "knocked out", logged, and is back
// up with full hearts a moment later (LARECOMP_P2_HP=<quarter hearts> starts P2 with fewer hearts, for tests).
#define SAVE_HEALTH (MAIN_BASE + 0x5AF0056ull)
extern void coop_p2_hearts_set(int hp, int cap, int flash);
extern void coop_toast_push(const char *text);
static int32_t g_p2hp = -1, g_p2hp_init;
static uint16_t g_l1hp;
static uint64_t g_p2_hit_frame;
static int g_p2_hits, g_p2_downs;
static int p2hp_valid(void) { uint16_t cap = rd16(SAVE_HEALTH), hp = rd16(SAVE_HEALTH + 4); return cap >= 12 && cap <= 80 && cap % 4 == 0 && hp <= cap; }
static void p2hp_enter(void) {
    if (!p2hp_valid()) { g_l1hp = 0xffff; return; }
    uint16_t cap = rd16(SAVE_HEALTH);
    if (g_p2hp < 0) g_p2hp = g_p2hp_init > 0 && g_p2hp_init < cap ? g_p2hp_init : cap;
    if (g_p2hp > cap) g_p2hp = cap;
    g_l1hp = rd16(SAVE_HEALTH + 4);
    wr16(SAVE_HEALTH + 4, (uint16_t)g_p2hp);
}
static void p2hp_leave(void) {
    if (g_l1hp == 0xffff) return;
    uint16_t now = rd16(SAVE_HEALTH + 4), cap = rd16(SAVE_HEALTH);
    wr16(SAVE_HEALTH + 4, g_l1hp);
    if ((int32_t)now != g_p2hp) {
        uint64_t f = renderer_present_count();
        if (now < g_p2hp) { g_p2_hits++; g_p2_hit_frame = f; }
        LOG("[p2hp] f%llu P2 hearts %d -> %u (of %u quarter hearts), Link 1's %u untouched\n", (unsigned long long)f, g_p2hp, now, cap, g_l1hp);
        if (now < g_p2hp) { char m[64]; snprintf(m, sizeof m, "P2 hurt: %u / %u hearts", (now + 3) / 4, cap / 4); coop_toast_push(m); }
    }
    g_p2hp = now;
    if (now == 0) {   // knocked out: back up with full hearts (the game's own death would be a game over for Link 1)
        g_p2_downs++;
        LOG("[p2hp] f%llu P2 knocked out (%d so far): hearts refilled to %u\n", (unsigned long long)renderer_present_count(), g_p2_downs, cap);
        coop_toast_push("P2 was knocked out - back up with full hearts");
        g_p2hp = cap;
    }
}
// ---- P2's own copy of the game's global input state ("G"). The sword swing (and the L-target / HUD logic) reads, besides the pad object, a block of globals that the game's per-frame input code (the big function main+0xdc9cf0, the
// stick part at +0xdca424..0xdca548) fills from pad 0 and the player code then uses to recognise stick gestures: the stick words (main+0x192fd88..0x192fda8: left x y magnitude angle, right x y magnitude angle),
// the gesture ring buffers and flags around main+0x1932000, flags around main+0x1939750. P2 used to read Link 1's copy (P2 swung when Link 1 flicked its stick, found with LARECOMP_P2_MEMWIN / _FNWIN).
// Around each outermost P2 call these pages are swapped for P2's persistent copy and the stick words are recomputed from P2's own pad window the way the game's code does (atan2 = main+0xf0ef10).
// LARECOMP_P2_GSWAP=0 turns it off.
static const struct { uint64_t off, len; } g_gr[] = {{0x192f000, 0x4000}, {0x1939000, 0x1000}};
#define G_TOTAL 0x5000
static uint8_t g_g1[G_TOTAL], g_g2[G_TOTAL];
static int g_gswap = 1, g_g2_init, g_gswap_live;
static uint64_t g_glog_lo, g_glog_hi;   // LARECOMP_P2_GLOG=from:to (frames since P2 appeared): log how each outermost P2 call changed its G copy, and the stick words it was given
// ---- gesture macros. The recogniser itself cannot be run for P2 (running its host function main+0xdc9cf0 freezes the game, see LARECOMP_P2_FRUN), so P2 is given a RECORDED run of it: LARECOMP_P2_GREC="rel:len:d,..."
// (d = r / l / u / d, frames since P2 appeared) copies the live G pages (Link 1's) each frame of a window in which Link 1 is scripted to flick its stick in that direction (LARECOMP_P1_SCRIPT). Later, when P2's own
// right stick goes from neutral to that direction, the recorded frames are installed as P2's G copy one per frame, so P2's own swing code sees exactly what Link 1's saw during a real flick.
#define GR_MAX 4
#define GR_FRAMES 48
static uint8_t (*g_grec)[GR_FRAMES][G_TOTAL];
static struct { uint64_t lo, len; int dir; int n; } g_grec_win[6];
static int g_ngrec, g_grec_have[GR_MAX];
static int g_rep_dir = -1;
static uint64_t g_rep_start;
static int dir_index(char d) { return d == 'r' ? 0 : d == 'u' ? 1 : d == 'l' ? 2 : d == 'd' ? 3 : -1; }
static void grec_capture(uint64_t rel) {
    for (int k = 0; k < g_ngrec; k++) {
        if (rel < g_grec_win[k].lo || rel >= g_grec_win[k].lo + g_grec_win[k].len || rel - g_grec_win[k].lo >= GR_FRAMES) continue;
        if (!g_grec) g_grec = calloc(GR_MAX, sizeof *g_grec);
        if (!g_grec) return;
        int i = (int)(rel - g_grec_win[k].lo), d = g_grec_win[k].dir;
        size_t o = 0;
        for (size_t q = 0; q < sizeof g_gr / sizeof *g_gr; q++) { memcpy(g_grec[d][i] + o, (void *)(uintptr_t)(MAIN_BASE + g_gr[q].off), g_gr[q].len); o += g_gr[q].len; }
        if (i + 1 > g_grec_win[k].n) g_grec_win[k].n = i + 1;
        g_grec_have[d] = g_grec_win[k].n;
        if (i == 0) LOG("[grec] recording direction %d from rel %llu\n", d, (unsigned long long)rel);
    }
}
static void grec_replay_prepare(void) {   // (once per outermost call: pick this frame's recorded G as P2's copy)
    if (g_rep_dir < 0 || !g_grec) return;
    uint64_t i = renderer_present_count() - g_rep_start;
    if (i >= (uint64_t)g_grec_have[g_rep_dir]) { g_rep_dir = -1; return; }
    memcpy(g_g2, g_grec[g_rep_dir][i], G_TOTAL);
}
static void gswap_enter(Cpu *c, const uint8_t *padwin) {
    size_t o = 0;
    for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) { memcpy(g_g1 + o, (void *)(uintptr_t)(MAIN_BASE + g_gr[k].off), g_gr[k].len); o += g_gr[k].len; }
    if (!g_g2_init) { memcpy(g_g2, g_g1, G_TOTAL); g_g2_init = 1; }
    grec_replay_prepare();
    o = 0;
    for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) { memcpy((void *)(uintptr_t)(MAIN_BASE + g_gr[k].off), g_g2 + o, g_gr[k].len); o += g_gr[k].len; }
    if (!padwin) return;
    float v[4] = {0, 0, 0, 0}; uint8_t type = padwin[0x84];
    if (type) { memcpy(&v[0], padwin + 0x88, 4); memcpy(&v[1], padwin + 0x8c, 4); }
    if (type <= 9 && ((1u << type) & 0x340)) { memcpy(&v[2], padwin + 0x90, 4); memcpy(&v[3], padwin + 0x94, 4); }
    float ml = sqrtf(v[0] * v[0] + v[1] * v[1]), mr = sqrtf(v[2] * v[2] + v[3] * v[3]);
    Cpu saved = *c;
    int16_t ang[2];
    for (int k = 0; k < 2; k++) {
        float fx = v[2 * k], fy = v[2 * k + 1]; uint32_t ux, uy; memcpy(&ux, &fx, 4); memcpy(&uy, &fy, 4);
        c->v[0] = ux; c->v[1] = uy;
        guest_call(c, MAIN_BASE + 0xf0ef10ull);
        ang[k] = (int16_t)(-(int32_t)c->x[0]);
        *c = saved;
    }
    uint64_t b = MAIN_BASE + 0x192fd88ull;
    if (g_glog_hi && g_p2.actor) { uint64_t rel = renderer_present_count() - g_p2.spawn_frame; if (rel >= g_glog_lo && rel < g_glog_hi) LOG("[glog] rel %llu stick words for P2: L %.2f %.2f |%.2f| ang %d  R %.2f %.2f |%.2f| ang %d  (type %u)\n", (unsigned long long)rel, v[0], v[1], ml, ang[0], v[2], v[3], mr, ang[1], type); }
    memcpy((void *)(uintptr_t)(b), &v[0], 4); memcpy((void *)(uintptr_t)(b + 4), &v[1], 4); memcpy((void *)(uintptr_t)(b + 8), &ml, 4); memcpy((void *)(uintptr_t)(b + 0xc), &ang[0], 2);
    memcpy((void *)(uintptr_t)(b + 0x10), &v[2], 4); memcpy((void *)(uintptr_t)(b + 0x14), &v[3], 4); memcpy((void *)(uintptr_t)(b + 0x18), &mr, 4); memcpy((void *)(uintptr_t)(b + 0x1c), &ang[1], 2);
}
// LARECOMP_P2_FRUN=1: the stick-gesture recogniser (swing detection: ring buffers around main+0x1932000) is not run by the player's execute but by the game's once-per-frame input function
// main+0xdc9cf0 (called from main+0xe37ccc, ~6.7k instructions, it also touches many unrelated globals). Once per frame, inside P2's first outermost call (P2's pad window, P2's G copy, PLAYER = P2), it is run again
// for P2; every word of the main module's data / bss it changed outside the G pages is put back afterwards, so only P2's G copy keeps the result.
#define D_LO 0x1600000ull
#define D_LEN 0x1680000ull
static int g_frun;
static uint8_t *g_dsnap;
static uint64_t g_frun_frame = ~0ull, g_frun_reverted, g_frun_calls;
static int in_g(uint64_t off) { for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) if (off >= g_gr[k].off && off < g_gr[k].off + g_gr[k].len) return 1; return 0; }
static void frun(Cpu *c) {
    uint64_t f = renderer_present_count();
    if (f == g_frun_frame) return;
    g_frun_frame = f;
    if (!g_dsnap) g_dsnap = malloc(D_LEN);
    if (!g_dsnap) return;
    memcpy(g_dsnap, (void *)(uintptr_t)(MAIN_BASE + D_LO), D_LEN);
    Cpu saved = *c;
    guest_call(c, MAIN_BASE + 0xdc9cf0ull);
    *c = saved;
    uint32_t *cur = (uint32_t *)(uintptr_t)(MAIN_BASE + D_LO), *old = (uint32_t *)g_dsnap;
    uint64_t n = 0;
    for (uint64_t i = 0; i < D_LEN / 4; i++) if (cur[i] != old[i] && !in_g(D_LO + i * 4)) { if (g_frun_calls < 3 && n < 60) LOG("[frun] revert main+%#llx %#x -> %#x\n", (unsigned long long)(D_LO + i * 4), old[i], cur[i]); cur[i] = old[i]; n++; }
    g_frun_reverted += n; g_frun_calls++;
    if (g_frun_calls <= 3 || g_frun_calls % 600 == 0) LOG("[frun] call %llu: %llu words outside G put back\n", (unsigned long long)g_frun_calls, (unsigned long long)n);
}
static void gswap_leave(void) {
    if (g_glog_hi && g_p2.actor) {
        uint64_t rel = renderer_present_count() - g_p2.spawn_frame;
        if (rel >= g_glog_lo && rel < g_glog_hi) {
            size_t o = 0; int n = 0;
            for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) {
                for (size_t q = 0; q + 4 <= g_gr[k].len && n < 40; q += 4) {
                    uint32_t a, b; memcpy(&a, g_g2 + o + q, 4); b = rd32(MAIN_BASE + g_gr[k].off + q);
                    if (a != b) { LOG("[glog] rel %llu G2 main+%#llx: %#x -> %#x\n", (unsigned long long)rel, (unsigned long long)(g_gr[k].off + q), a, b); n++; }
                }
                o += g_gr[k].len;
            }
        }
    }
    size_t o = 0;
    for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) { memcpy(g_g2 + o, (void *)(uintptr_t)(MAIN_BASE + g_gr[k].off), g_gr[k].len); o += g_gr[k].len; }
    o = 0;
    for (size_t k = 0; k < sizeof g_gr / sizeof *g_gr; k++) { memcpy((void *)(uintptr_t)(MAIN_BASE + g_gr[k].off), g_g1 + o, g_gr[k].len); o += g_gr[k].len; }
}
static uint64_t g_orig[PLAYER_VT_SLOTS];     // original slot targets
static uint64_t g_stub[PLAYER_VT_SLOTS];     // HLE stub address per slot
static int g_stubs_ready;
static uint64_t g_wrap_calls, g_wrap_p1_calls;
static uint64_t g_slot_ns[PLAYER_VT_SLOTS], g_slot_calls[PLAYER_VT_SLOTS], g_p2_ns;
static int g_wrap_log, g_wrap_log_max = 120;
// LARECOMP_P2_DIFF=1: around every outermost P2 call in P2's frames 60..62, log the words of the main module's data / bss that the call changed
// (to find global state P2 touches that Link 1 does not expect, e.g. HUD / control flags)
#define DIFF_LO 0x1600000ull
#define DIFF_HI 0x2c80000ull
static int g_diff_on;
static uint8_t *g_diff_buf;
static uint64_t g_diff_from, g_diff_to;
// "Current player" caches the player's execute writes each frame (found with LARECOMP_P2_DIFF: they hold the executing Link's world matrices / position, and the camera
// and HUD read them): after each outermost P2 call they are put back to what Link 1 had, so only Link 1 drives the camera and the HUD.
static const struct { uint64_t lo, hi; } g_keep[] = {{0x2c57924, 0x2c5797c}, {0x2c234fc, 0x2c23524}, {0x2c23d38, 0x2c23d68}, {0x182ab64, 0x182ab68}};
static int g_keep_on = 1, g_no_fi = 1;
static uint64_t g_share_until;
static int g_p2_input;  // 1: P2 runs on g_p2pad (else it shares Link 1's pad)
static volatile int g_in_p2;                 // nesting depth of P2 virtual calls

// ---- LARECOMP_P2_TRACE=<n>[,<m>...]: for one whole frame (P2 frame n) every guest function entry whose x0 lies inside Link 1's or P2's object is recorded (address, count per object,
// lowest x0 offset, caller); the table is logged at the end of the frame. Functions that Link 1 runs and P2 does not (or the reverse) show what P2's frame is missing
// (ground / BG check methods have x0 = the player's dBgS_Acch, which is a member of the object).
extern volatile int g_fn_trace_on, g_fnprof;
extern volatile int g_fnprof_hooks;
#define TR_MAX 3000
static struct { uint64_t addr, lr; uint32_t n1, n2; uint32_t lo1, lo2; } g_tr[TR_MAX];
static int g_tr_n;
static uint64_t g_tr_p1, g_tr_p2;
#define TR_RANGE 0x6700ull
// BG query entry points (found in the dump): cBgS::GroundCross main+0xfa7fd0 (x0 = dBgS, x1 = the ground check inside the caller), cBgS::LineCross main+0xfa7de8; counted with the
// "inside a P2 call" flag, because their x0 is the global dBgS (not an object of the player)
static uint64_t g_bgs_ptr;
static struct { uint64_t addr, lr; uint32_t in_p2, other; } g_bgq[40];
static int g_bgq_n;
static const uint64_t g_bgq_addr[] = {0xfa7fd0, 0xfa7de8};
// ---- LARECOMP_P2_FNWIN="from:to[,from:to...]" (presented frames since P2 appeared): every guest function entered in the window is recorded (address, calls inside P2's virtual calls / outside, first caller,
// first x0) and written to build/fnwin_<k>.txt at the window's end. Diffing an idle window against a swing window shows which game code a swing runs (and whether P2's calls ran it too).
#define FW_HASH (1 << 17)
static struct { uint64_t from, to; } g_fw[6];
static int g_nfw, g_fw_cur = -1;
static volatile int g_fw_on;
static struct { uint64_t addr, lr, x0; uint32_t in_p2, out; } *g_fwt;
static uint64_t g_pad;   // (defined below)
// LARECOMP_P2_WATCH="m:<hex off>,p:<hex off>,...": while a fn window is open, a word of the main module (m:, offset from its base) or of the pad object (p:) that changes between two function entries is logged
// together with the last 6 functions entered (the writer is among them): finds which code writes a global input word.
static struct { int pad; uint64_t off; uint32_t last; int init; } g_watch[8];
static int g_nwatch;
static struct { uint64_t a, lr; } g_fring[8];
static int g_fring_n, g_watch_logs;
static void watch_check(uint64_t a, uint64_t lr) {
    g_fring[g_fring_n & 7].a = a; g_fring[g_fring_n & 7].lr = lr; g_fring_n++;
    for (int i = 0; i < g_nwatch; i++) {
        uint64_t addr = g_watch[i].pad ? g_pad + g_watch[i].off : MAIN_BASE + g_watch[i].off;
        if (g_watch[i].pad && !g_pad) continue;
        uint32_t v = rd32(addr);
        if (!g_watch[i].init) { g_watch[i].init = 1; g_watch[i].last = v; continue; }
        if (v != g_watch[i].last) {
            if (g_watch_logs++ < 400) {
                LOG("[watch] f%llu %c:%#llx %#x -> %#x; last entries:", (unsigned long long)renderer_present_count(), g_watch[i].pad ? 'p' : 'm', (unsigned long long)g_watch[i].off, g_watch[i].last, v);
                for (int k = 1; k <= 6 && k <= g_fring_n; k++) LOG(" %llx(lr %llx)", (unsigned long long)(g_fring[(g_fring_n - k) & 7].a - MAIN_BASE), (unsigned long long)(g_fring[(g_fring_n - k) & 7].lr - MAIN_BASE));
                LOG("\n");
            }
            g_watch[i].last = v;
        }
    }
}
static void fw_record(uint64_t a, uint64_t lr, uint64_t x0) {
    if (g_nwatch) watch_check(a, lr);
    uint32_t h = (uint32_t)((a >> 2) * 0x9E3779B1u) & (FW_HASH - 1);
    for (int n = 0; n < FW_HASH; n++, h = (h + 1) & (FW_HASH - 1)) {
        if (g_fwt[h].addr == a) break;
        if (!g_fwt[h].addr) { g_fwt[h].addr = a; g_fwt[h].lr = lr; g_fwt[h].x0 = x0; break; }
    }
    if (g_in_p2) g_fwt[h].in_p2++; else g_fwt[h].out++;
}
static void fnwin_tick(uint64_t frame) {
    if (!g_nfw || !g_p2.actor) return;
    uint64_t rel = frame - g_p2.spawn_frame;
    if (g_fw_cur >= 0 && rel >= g_fw[g_fw_cur].to) {
        char path[64]; snprintf(path, sizeof path, "build/fnwin_%d.txt", g_fw_cur);
        FILE *f = fopen(path, "w"); int n = 0;
        g_fw_on = 0; g_fn_trace_on = 0; g_fnprof = g_fnprof_hooks;
        if (f) { for (int i = 0; i < FW_HASH; i++) if (g_fwt[i].addr) { fprintf(f, "%llx %u %u %llx %llx\n", (unsigned long long)(g_fwt[i].addr - MAIN_BASE), g_fwt[i].in_p2, g_fwt[i].out, (unsigned long long)(g_fwt[i].lr - MAIN_BASE), (unsigned long long)g_fwt[i].x0); n++; } fclose(f); }
        LOG("[partner_link] fn window %d (rel %llu..%llu, frame %llu): %d functions -> %s\n", g_fw_cur, (unsigned long long)g_fw[g_fw_cur].from, (unsigned long long)g_fw[g_fw_cur].to, (unsigned long long)frame, n, path);
        g_fw_cur = -1;
    }
    if (g_fw_cur < 0) for (int k = 0; k < g_nfw; k++) if (rel == g_fw[k].from) {
        if (!g_fwt) g_fwt = calloc(FW_HASH, sizeof *g_fwt); else memset(g_fwt, 0, FW_HASH * sizeof *g_fwt);
        if (!g_fwt) return;
        g_fw_cur = k; g_fw_on = 1; g_fnprof = 1; g_fn_trace_on = 1;
        LOG("[partner_link] fn window %d starts (frame %llu)\n", k, (unsigned long long)frame);
    }
}
void partner_trace_hit(uint64_t a, uint64_t lr, uint64_t x0) {
    if (g_fw_on) { fw_record(a, lr, x0); return; }
    for (size_t k = 0; k < sizeof g_bgq_addr / sizeof *g_bgq_addr; k++) if (a == MAIN_BASE + g_bgq_addr[k]) {
        g_bgs_ptr = x0;
        int i;
        for (i = 0; i < g_bgq_n; i++) if (g_bgq[i].addr == a && g_bgq[i].lr == lr) break;
        if (i == g_bgq_n && g_bgq_n < 40) { g_bgq[i].addr = a; g_bgq[i].lr = lr; g_bgq_n++; }
        if (i < g_bgq_n) { if (g_in_p2) g_bgq[i].in_p2++; else g_bgq[i].other++; }
        return;
    }
    int w1 = x0 >= g_tr_p1 && x0 < g_tr_p1 + TR_RANGE, w2 = g_tr_p2 && x0 >= g_tr_p2 && x0 < g_tr_p2 + TR_RANGE;
    if (!w1 && !w2) return;
    int i;
    for (i = 0; i < g_tr_n; i++) if (g_tr[i].addr == a) break;
    if (i == g_tr_n) { if (g_tr_n >= TR_MAX) return; g_tr[i].addr = a; g_tr[i].lr = lr; g_tr[i].lo1 = g_tr[i].lo2 = ~0u; g_tr_n++; }
    if (w1) { g_tr[i].n1++; uint32_t o = (uint32_t)(x0 - g_tr_p1); if (o < g_tr[i].lo1) g_tr[i].lo1 = o; }
    if (w2) { g_tr[i].n2++; uint32_t o = (uint32_t)(x0 - g_tr_p2); if (o < g_tr[i].lo2) g_tr[i].lo2 = o; }
}
static void trace_begin(uint64_t p1, uint64_t p2) { g_tr_n = 0; g_tr_p1 = p1; g_tr_p2 = p2; g_fnprof = 1; g_fn_trace_on = 1; }
static void trace_end(const char *tag) {
    g_fn_trace_on = 0;
    g_fnprof = g_fnprof_hooks;
    for (int i = 0; i < g_bgq_n; i++) LOG("[p2trace] BG query main+%llx called from lr main+%llx: %u times inside P2's calls, %u outside\n", (unsigned long long)(g_bgq[i].addr - MAIN_BASE), (unsigned long long)(g_bgq[i].lr - MAIN_BASE), g_bgq[i].in_p2, g_bgq[i].other);
    memset(g_bgq, 0, sizeof g_bgq); g_bgq_n = 0;
    if (g_bgs_ptr) {
        uint64_t b = g_bgs_ptr; int32_t cnt = (int32_t)rd32(b + 0x5dc8);
        LOG("[p2trace] dBgS %#llx: %d elements; Link 1 id %#x, P2 id %#x\n", (unsigned long long)b, cnt, rd32(g_tr_p1 + 8), g_tr_p2 ? rd32(g_tr_p2 + 8) : 0);
        for (int i = 0, k = 0; i < cnt && i < 256 && k < 60; i++) {
            uint64_t bgw = rd64(b + 0x10 + 0x28ull * i), act = rd64(b + 0x28 + 0x28ull * i);
            if (!bgw) continue;
            k++;
            LOG("[p2trace]   bg[%d] bgw %#llx obj %#llx id %#x prof %u prop %#x | masks x %#x y %#x z %#x f0C %#x f0E %#x\n", i, (unsigned long long)bgw, (unsigned long long)act, act ? rd32(act + 8) : 0,
                act ? (unsigned)(*(volatile uint16_t *)(uintptr_t)(act + 0x10)) : 0, act ? rd32(act + 0x15c) : 0, rd32(bgw + 0x18), rd32(bgw + 0x1c), rd32(bgw + 0x20),
                (unsigned)*(volatile uint16_t *)(uintptr_t)(bgw + 0x38), (unsigned)*(volatile uint16_t *)(uintptr_t)(bgw + 0x3a));
        }
    }
    LOG("[p2trace] %s: %d functions with x0 inside an object (main+addr  L1 count/lowest off | P2 count/lowest off | caller)\n", tag, g_tr_n);
    for (int i = 0; i < g_tr_n; i++) {
        // sort by address (insertion into a small index pass: print in address order)
    }
    for (int pass = 0; pass < g_tr_n; pass++) {
        int best = -1;
        for (int i = 0; i < g_tr_n; i++) if (g_tr[i].addr && (best < 0 || g_tr[i].addr < g_tr[best].addr)) best = i;
        if (best < 0) break;
        LOG("[p2trace]  %llx  L1 %u/%#x | P2 %u/%#x | lr %llx\n", (unsigned long long)(g_tr[best].addr - MAIN_BASE), g_tr[best].n1, g_tr[best].lo1 == ~0u ? 0 : g_tr[best].lo1,
            g_tr[best].n2, g_tr[best].lo2 == ~0u ? 0 : g_tr[best].lo2, (unsigned long long)(g_tr[best].lr - MAIN_BASE));
        g_tr[best].addr = 0;
    }
}
static uint64_t g_trace_frames[8];
static int g_trace_nframes, g_trace_active;

// ---- diagnostics (LARECOMP_P2_DIAG=1): who starts the event. EventManager::sInstance = main+0x182ded8 (read by dAcBase_c::execute at main+0xec61d8: state word at +0x248, 0 = no event,
// 7 = also "not in event" for execute); snapshots of the manager and of Link 1's object before / after each of P2's outermost calls, differences logged (capped).
// LARECOMP_P2_EMFIX=1: put the manager's snapshot back when a P2 call left it in an event it was not in before (stops the event for P2's calls only).
#define EM_PTR (MAIN_BASE + 0x182ded8ull)
#define EM_STATE 0x248
#define EM_SNAP 0x400
#define L1_SNAP 0x6700
static int g_diag, g_emfix, g_waitfree;
static uint64_t g_actlog_lo, g_actlog_hi;   // LARECOMP_P2_ACTLOG=from:to (frames since P2 appeared): one line per frame with both Links' action / flag words
static int g_diag_lines;
static uint32_t g_override_params;
static int g_have_override_params;
static uint64_t g_em_diag_until;      // diagnostics for P2's outermost calls until this many frames after P2 appeared
static uint8_t g_em_snap[EM_SNAP], g_l1_snap[L1_SNAP], g_p2_snap[L1_SNAP];
// ---- enemies that can target P2 (LARECOMP_P2_ETARGET=1): the game's AI reads the global PLAYER / LINK2 (Link 1). Every enemy / boss profile (E_* and B_* of the decomp's
// fProfile::PROFILE_NAME_e) gets its class-init pointer (first word of the profile, called by fBase_make as `blr [profile]`) replaced by a host stub: it runs the original (the
// `new` + constructor), then replaces the new object's vtable by a per-class copy whose execute slot (6) is a host stub. While an enemy's execute runs, PLAYER and LINK2 point at
// whichever of Link 1 / P2 is closer to the enemy (P2 only when it is alive and ours), and are put back afterwards. Enemies that already exist are not wrapped (hooked from the first tick).
static int g_etarget;
static bool p2_still_ours(void);
static const uint16_t g_eprof[] = {110, 165, 166, 167, 168, 169, 171, 184, 185, 186, 192, 193, 194, 195, 196, 197, 327, 332, 333, 335, 341, 342, 344, 345, 346, 348, 349, 351, 354, 355, 356, 358, 359, 360, 361,
    362, 365, 366, 367, 368, 369, 370, 371, 372, 373, 374, 375, 376, 377, 378, 379, 380, 382, 383, 384, 385, 386, 388, 389, 390, 391, 392, 394, 395, 396, 397, 398, 400, 402, 403, 404, 405, 406, 407,
    408, 413, 420, 421};
#define EN_VT_SLOTS 330
static uint64_t g_prof_orig[0x400], g_prof_stub, g_en_exec_stub;
static int g_prof_hooked;
static struct { uint64_t vt_orig, vt_copy, exec; } g_ecls[96];
static int g_necls;
static uint64_t g_en_wrapped, g_en_retargeted;
static void en_exec_wrap(Cpu *c) {
    uint64_t self = c->x[0], vt = rd64(self), exec = 0;
    for (int i = 0; i < g_necls; i++) if (g_ecls[i].vt_copy == vt) { exec = g_ecls[i].exec; break; }
    if (!exec) FATAL("[partner_link] enemy execute stub on an unknown vtable %#llx\n", (unsigned long long)vt);
    uint64_t sp = rd64(PLAYER), sp2 = rd64(LINK2), choose = 0;
    if (g_p2.actor && p2_still_ours() && g_p2.link1 && sp == g_p2.link1 && !g_in_p2) {
        float *e = (float *)(uintptr_t)(self + A_POSITION), *a = (float *)(uintptr_t)(g_p2.link1 + A_POSITION), *b = (float *)(uintptr_t)(g_p2.actor + A_POSITION);
        float da = (e[0] - a[0]) * (e[0] - a[0]) + (e[2] - a[2]) * (e[2] - a[2]), db = (e[0] - b[0]) * (e[0] - b[0]) + (e[2] - b[2]) * (e[2] - b[2]);
        if (db < da) choose = g_p2.actor;
    }
    if (choose) { wr64(PLAYER, choose); wr64(LINK2, choose); g_en_retargeted++; }
    c->pc = exec;
    rt_dispatch(c);
    if (choose) { wr64(PLAYER, sp); wr64(LINK2, sp2); }
}
// A reboot in this process starts the game's memory and the HLE heap over: the vtable copies are gone and the profiles have to be hooked again (see coop_enemy.c).
RT_ON_RESET(partner_link_tables_reset) { g_necls = 0, g_prof_hooked = 0, g_p2.vt_copy = 0; }
static void wrap_enemy(uint64_t obj) {
    uint64_t vt = rd64(obj);
    if (!vt) return;
    int k;
    for (k = 0; k < g_necls; k++) if (g_ecls[k].vt_orig == vt) break;
    if (k == g_necls) {
        if (g_necls >= 96) return;
        uint64_t cp = (uint64_t)(uintptr_t)hle_alloc(8ull * (EN_VT_SLOTS + 4));
        for (int i = -2; i < EN_VT_SLOTS; i++) wr64(cp + 16 + 8ll * i, rd64(vt + 8ll * i));
        g_ecls[k].vt_orig = vt; g_ecls[k].vt_copy = cp + 16; g_ecls[k].exec = rd64(vt + 8 * 6);
        wr64(cp + 16 + 8 * 6, g_en_exec_stub);
        g_necls++;
    }
    wr64(obj, g_ecls[k].vt_copy);
    g_en_wrapped++;
}
static void prof_class_init(Cpu *c) {
    uint64_t id = c->x[0] & 0xffff;
    c->pc = g_prof_orig[id & 0x3ff];
    rt_dispatch(c);
    if (c->x[0]) wrap_enemy(c->x[0]);
}
static void hook_enemy_profiles(void) {
    if (g_prof_hooked) return;
    uint64_t list = rd64(PROFILE_LIST);
    if (!list) return;
    if (!g_prof_stub) { g_prof_stub = hle_register("sshd_p2_prof_init", prof_class_init); g_en_exec_stub = hle_register("sshd_p2_en_exec", en_exec_wrap); }
    int n = 0;
    for (size_t i = 0; i < sizeof g_eprof / sizeof *g_eprof; i++) {
        uint64_t prof = rd64(list + 8ull * g_eprof[i]);
        if (!prof) continue;
        uint64_t fn = rd64(prof);
        if (!fn || fn == g_prof_stub) continue;
        g_prof_orig[g_eprof[i]] = fn; wr64(prof, g_prof_stub); n++;
    }
    g_prof_hooked = 1;
    LOG("[partner_link] enemy targeting: %d enemy profiles hooked\n", n);
}

// ---- P2's look (LARECOMP_P2_TUNIC=1|2): loadBodyModels (main+0xab1334) indexes four name tables with the tunic byte (player+0x1a2b; 0 = "al" Link, 1 = "pl_body", 2 = "Sl" silent realm):
// sBodyMdls main+0x1671d30, sHeadMdls +0x1671d48, sFaceMdls +0x1671d60, sHandMdls +0x1671d78 (3 pointers each). Entry 0 is overwritten with entry n while P2 runs.
// LARECOMP_P2_SWORD=<level>: dAcPy_c::sCurrentSword (main+0x1671c6c, 0 practice .. 5 true master, 6 none; the pause screen, the damage and the blade model loaded by createHeap read it) is held at
// <level> from LARECOMP_P2_FROM on, so a new game (no sword yet) gives P2 a blade: its createHeap loads the model and its swing does damage. (see doc coop-story-design.md, coopwheel)
#define SWORD_BYTE (MAIN_BASE + 0x1671c6cull)
static int g_sword = -1;
static int g_tunic;
static int g_zelda, g_hide_draw;   // LARECOMP_P2_ZELDA / _HIDE: skip P2's draw (vtable slot 9), Zelda puppet
static uint64_t g_tunic_saved[4];
static const uint64_t g_tunic_tab[4] = {0x1671d30, 0x1671d48, 0x1671d60, 0x1671d78};
static void tunic_swap(int on) {
    if (!g_tunic) return;
    { static int told; if (on && told++ < 3) LOG("[partner_link] tunic swap on: table entry 0 -> entry %d (%s)\n", g_tunic, (const char *)(uintptr_t)rd64(MAIN_BASE + g_tunic_tab[0] + 8ull * g_tunic)); }
    for (int i = 0; i < 4; i++) {
        uint64_t a = MAIN_BASE + g_tunic_tab[i];
        if (on) { g_tunic_saved[i] = rd64(a); wr64(a, rd64(a + 8ull * g_tunic)); } else wr64(a, g_tunic_saved[i]);
    }
}
static uint64_t em_ptr(void) { return rd64(EM_PTR); }
static void em_strings(const char *tag, uint64_t base, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && *(volatile uint8_t *)(uintptr_t)(base + j) >= 0x20 && *(volatile uint8_t *)(uintptr_t)(base + j) < 0x7f) j++;
        if (j - i >= 4) { char buf[64]; size_t m = j - i < 63 ? j - i : 63; memcpy(buf, (void *)(uintptr_t)(base + i), m); buf[m] = 0; LOG("[p2diag] %s string at +%#zx: \"%s\"\n", tag, i, buf); }
        i = j + 1;
    }
}
static void diag_diff(const char *tag, const uint8_t *old, uint64_t base, size_t n, int cap) {
    int k = 0;
    for (size_t o = 0; o + 4 <= n && k < cap; o += 4) {
        uint32_t a, b; memcpy(&a, old + o, 4); b = rd32(base + o);
        if (a != b) { LOG("[p2diag] %s +%#zx: %#x -> %#x\n", tag, o, a, b); k++; }
    }
    if (k) g_diag_lines += k;
}

static int slot_of(uint64_t pc) {
    uint64_t d = pc - g_stub[0];
    if (d % 16 == 0 && d / 16 < PLAYER_VT_SLOTS && g_stub[d / 16] == pc) return (int)(d / 16);
    for (int i = 0; i < PLAYER_VT_SLOTS; i++) if (g_stub[i] == pc) return i;
    return -1;
}


// ---- the game's pad object (class with vtable main+0x1686188, update = slot 0 = main+0xed53b8): left stick floats at +0x88 / +0x8c, right stick
// +0x90 / +0x94, held-button word at +0x28 (found in the update's tail, partner-avatar.md section 8). The update is hooked (an early override: it is
// called through the vtable, so the dispatcher sees it) only to learn the object; P2's calls run with a P2 copy of the object's input window.
#define PAD_UPDATE (MAIN_BASE + 0xed53b8ull)
#define PAD_WIN_LO 0x08   // (from +0x08: the derived stick words at +0x0c..+0x24 are part of the input: left stick hold / trigger / release +0xc / +0x10 / +0x14, right stick +0x18 / +0x1c / +0x20)
#define PAD_WIN_HI 0x1100
static uint64_t g_pad, g_pad_calls;
static uint8_t g_p2pad[PAD_WIN_HI];   // P2's input window (same layout as the object's)
static void pad_update_hook(Cpu *c) {
    uint64_t self = c->x[0];
    GuestFn f = dispatch_lookup(PAD_UPDATE);
    f(c);
    if (!g_pad) LOG("[partner_link] pad object %#llx\n", (unsigned long long)self);
    if (g_pad && self != g_pad) { static int n; if (n++ < 5) LOG("[partner_link] another pad object %#llx (first %#llx)\n", (unsigned long long)self, (unsigned long long)g_pad); return; }
    g_pad = self;
    g_pad_calls++;
}
// Link 1's own execute-phase calls (counted through early overrides of the player's vtable slots 6 / 7 / 8 / 9): tells "Link 1 is locked" from "Link 1 is not run at all"
static uint64_t g_p1_calls[4], g_link1_seen;
static const uint64_t g_cnt_addr[4] = {0xeca1d8, 0xab34ac, 0xddc88c, 0xab4310};
static void cnt_common(Cpu *c, int k) {
    if (c->x[0] == g_link1_seen && g_link1_seen) g_p1_calls[k]++;
    dispatch_lookup(MAIN_BASE + g_cnt_addr[k])(c);
}
static void cnt0(Cpu *c) { cnt_common(c, 0); }
static void cnt1(Cpu *c) { cnt_common(c, 1); }
static void cnt2(Cpu *c) { cnt_common(c, 2); }
static void cnt3(Cpu *c) { cnt_common(c, 3); }
static void __attribute__((constructor)) partner_link_early(void) {
    const char *e = getenv("LARECOMP_COOP_AVATAR");
    if (e && (!strcmp(e, "link2") || !strcmp(e, "zelda-link"))) { hle_override(PAD_UPDATE, pad_update_hook, "sshd_p2_pad_update"); hle_override(MAIN_BASE + g_cnt_addr[0], cnt0, "p2cnt0"); hle_override(MAIN_BASE + g_cnt_addr[1], cnt1, "p2cnt1"); hle_override(MAIN_BASE + g_cnt_addr[2], cnt2, "p2cnt2"); hle_override(MAIN_BASE + g_cnt_addr[3], cnt3, "p2cnt3"); }
}

// LARECOMP_P2_PADLOG=1: log the pad object's changing words (to see which words hold the buttons)
static void pad_log(uint64_t frame) {
    static uint8_t prev[PAD_WIN_HI];
    static int n;
    static uint64_t from = 0;
    if (!from) { const char *e = getenv("LARECOMP_P2_PADLOG"); from = e ? strtoull(e, NULL, 0) : 0; if (from <= 1) from = 12900; }
    if (!g_pad || n > 4000 || frame < from) return;
    uint8_t cur[PAD_WIN_HI];
    memcpy(cur, (const void *)(uintptr_t)g_pad, PAD_WIN_HI);
    for (int o = PAD_WIN_LO; o + 4 <= PAD_WIN_HI; o += 4)
        if (memcmp(cur + o, prev + o, 4)) {
            uint32_t a, b; memcpy(&a, prev + o, 4); memcpy(&b, cur + o, 4);
            float fb; memcpy(&fb, cur + o, 4);
            LOG("[padlog] f%llu pad+%#x: %#x -> %#x (%g)\n", (unsigned long long)frame, o, a, b, fb);
            n++;
        }
    memcpy(prev, cur, PAD_WIN_HI);
}


// LARECOMP_P2_PADWIN=from:to (frames since P2 appeared): the words of Link 1's real pad object (+0x08 ..) that change from frame to frame in that window, one line each (what a flick writes: stick floats,
// direction bits, motion / history words).
static uint64_t g_padwin_lo, g_padwin_hi;
static void padwin_log(uint64_t frame) {
    static uint8_t prev[PAD_WIN_HI];
    static int n;
    if (!g_padwin_hi || !g_pad || !g_p2.actor || frame < g_p2.spawn_frame) return;
    uint64_t rel = frame - g_p2.spawn_frame;
    if (rel < g_padwin_lo || rel >= g_padwin_hi || n > 20000) return;
    uint8_t cur[PAD_WIN_HI];
    memcpy(cur, (const void *)(uintptr_t)g_pad, PAD_WIN_HI);
    if (rel > g_padwin_lo)
        for (int o = PAD_WIN_LO; o + 4 <= PAD_WIN_HI; o += 4)
            if (memcmp(cur + o, prev + o, 4)) { uint32_t a, b; float fb; memcpy(&a, prev + o, 4); memcpy(&b, cur + o, 4); memcpy(&fb, cur + o, 4); LOG("[padwin] rel %llu pad+%#x: %#x -> %#x (%g)\n", (unsigned long long)rel, o, a, b, fb); n++; }
    memcpy(prev, cur, PAD_WIN_HI);
}
// LARECOMP_P2_MEMWIN=from:to (frames since P2 appeared): every frame in the window the words that changed since the previous frame are written to build/memwin.txt ("<rel> <region> <offset> <old> <new>")
// for: region 0 = the main module's data / bss (main+0x1600000 ..), 1 = the 64 KB of heap around the pad objects, 2 = Link 1's object, 3 = P2's object. Words that change in a swing window and not in an idle one are
// the swing's input / output state (post-processed offline).
static uint64_t g_mw_lo, g_mw_hi;
static struct { uint64_t base, len; uint8_t *prev; } g_mw[4];
static FILE *g_mw_f;
static void memwin_tick(uint64_t frame, uint64_t link1) {
    if (!g_mw_hi || !g_p2.actor || !g_pad || frame < g_p2.spawn_frame) return;
    uint64_t rel = frame - g_p2.spawn_frame;
    if (rel < g_mw_lo || rel >= g_mw_hi) { if (rel == g_mw_hi && g_mw_f) { fclose(g_mw_f); g_mw_f = NULL; LOG("[partner_link] memwin closed\n"); } return; }
    if (rel == g_mw_lo) {
        g_mw[0].base = MAIN_BASE + 0x1600000ull; g_mw[0].len = 0x1680000ull;
        g_mw[1].base = (g_pad - 0x8000) & ~0xfffull; g_mw[1].len = 0x10000;
        g_mw[2].base = link1; g_mw[2].len = 0x6700;
        g_mw[3].base = g_p2.actor; g_mw[3].len = 0x6700;
        for (int i = 0; i < 4; i++) { free(g_mw[i].prev); g_mw[i].prev = malloc(g_mw[i].len); }
        g_mw_f = fopen("build/memwin.txt", "w");
        LOG("[partner_link] memwin open (pad %#llx, Link 1 %#llx, P2 %#llx)\n", (unsigned long long)g_pad, (unsigned long long)link1, (unsigned long long)g_p2.actor);
    }
    for (int i = 0; i < 4; i++) {
        if (!g_mw[i].prev) continue;
        const uint32_t *cur = (const uint32_t *)(uintptr_t)g_mw[i].base; uint32_t *pv = (uint32_t *)g_mw[i].prev;
        size_t n = g_mw[i].len / 4;
        if (rel > g_mw_lo && g_mw_f) for (size_t k = 0; k < n; k++) if (cur[k] != pv[k]) fprintf(g_mw_f, "%llu %d %zx %x %x\n", (unsigned long long)rel, i, k * 4, pv[k], cur[k]);
        memcpy(pv, cur, g_mw[i].len);
    }
}
// ---- P2's scripted input (LARECOMP_P2_SCRIPT="start/len/lx/ly/rx/ry/BTN+BTN,..." in presented frames since P2 appeared; stick -1..1, buttons by name). The game's
// held-button word (pad+0x28) uses the Wii bit layout: Left 1, Right 2, Down 4, Up 8, Plus 0x10, Y 0x100, X 0x200, B 0x400, A 0x800, Minus 0x1000,
// ZL 0x2000, L 0x4000, LClick 0x10000, RClick 0x20000, R 0x40000, ZR 0x80000; the left stick's four direction bits are 0x0f000000 (right stick 0x00f00000).
// trigger = pad+0x2c (hold & ~previous), release = pad+0x30; sticks as floats at +0x88 / +0x8c (left) and +0x90 / +0x94 (right).
typedef struct { uint64_t start, len; float lx, ly, rx, ry; uint32_t btn; } P2Step;
static P2Step g_steps[256];
static int g_nsteps;
static int g_parse_p1;   // 1: parse buttons as Link 1's script bits (runtime/hle/input.c numbering: A 0, B 1, X 2, Y 3, LSTICK 4, RSTICK 5, L 6, R 7, ZL 8, ZR 9, PLUS 10, MINUS 11, LEFT 12, UP 13, RIGHT 14, DOWN 15)
static uint32_t btn_bit(const char *n, size_t len) {
    if (g_parse_p1) {
        static const char *const nm[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
        if (len == 1 && *n == '-') return 0;
        for (int i = 0; i < 16; i++) if (strlen(nm[i]) == len && !strncmp(nm[i], n, len)) return 1u << i;
        LOG("[partner_link] unknown button '%.*s'\n", (int)len, n);
        return 0;
    }
    static const struct { const char *n; uint32_t b; } t[] = {{"LEFT", 1}, {"RIGHT", 2}, {"DOWN", 4}, {"UP", 8}, {"PLUS", 0x10}, {"Y", 0x100}, {"X", 0x200}, {"B", 0x400}, {"A", 0x800},
        {"MINUS", 0x1000}, {"ZL", 0x2000}, {"L", 0x4000}, {"LCLICK", 0x10000}, {"RCLICK", 0x20000}, {"R", 0x40000}, {"ZR", 0x80000}};
    if (len == 1 && *n == '-') return 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (strlen(t[i].n) == len && !strncmp(t[i].n, n, len)) return t[i].b;
    LOG("[partner_link] unknown button '%.*s'\n", (int)len, n);
    return 0;
}
static P2Step g_p1steps[128];
static int g_np1steps;
static void parse_script(const char *s) {
    P2Step *arr = g_parse_p1 ? g_p1steps : g_steps;
    int *np = g_parse_p1 ? &g_np1steps : &g_nsteps;
    int cap = g_parse_p1 ? 128 : 256;
    while (*s && *np < cap) {
        P2Step st = {0};
        char *e;
        st.start = strtoull(s, &e, 0); if (*e != '/') break; s = e + 1;
        st.len = strtoull(s, &e, 0); if (*e != '/') break; s = e + 1;
        st.lx = strtof(s, &e); if (*e != '/') break; s = e + 1;
        st.ly = strtof(s, &e); if (*e != '/') break; s = e + 1;
        st.rx = strtof(s, &e); if (*e != '/') break; s = e + 1;
        st.ry = strtof(s, &e); if (*e != '/') break; s = e + 1;
        while (*s && *s != ',') {
            const char *b = s;
            while (*s && *s != ',' && *s != '+') s++;
            st.btn |= btn_bit(b, (size_t)(s - b));
            if (*s == '+') s++;
        }
        arr[(*np)++] = st;
        if (*s == ',') s++;
    }
    LOG("[partner_link] %s script: %d steps\n", g_parse_p1 ? "Link 1" : "P2", *np);
}
// ---- gesture replay (LARECOMP_P2_REPLAY="capFrom:capLen:rel[:rel...]"): the sword swing is recognised from derived pad fields that only the game's own pad update computes from the raw
// right stick, so a scripted stick alone does not swing P2's sword. Link 1's real pad window for the presented frames capFrom .. capFrom+capLen-1 (where Link 1 is scripted to flick the
// right stick) is recorded, and then replayed verbatim as P2's pad window starting at each `rel` (presented frames since P2 appeared).
#define REPLAY_MAX 40
static uint8_t g_cap[REPLAY_MAX][PAD_WIN_HI];
static uint64_t g_cap_from, g_cap_len, g_rel_start[8];
static int g_n_rel;
static int g_cap_rel;   // LARECOMP_P2_REPLAY_REL=1: the capture start is in frames since P2 appeared
static void replay_capture(uint64_t frame) {
    if (g_cap_rel) { if (!g_p2.actor || frame < g_p2.spawn_frame) return; frame -= g_p2.spawn_frame; }
    if (!g_cap_len || !g_pad || frame < g_cap_from || frame >= g_cap_from + g_cap_len || g_cap_len > REPLAY_MAX) return;
    memcpy(g_cap[frame - g_cap_from], (const void *)(uintptr_t)g_pad, PAD_WIN_HI);
    if (frame == g_cap_from) LOG("[partner_link] replay: capturing Link 1's pad window for %llu frames from %llu\n", (unsigned long long)g_cap_len, (unsigned long long)g_cap_from);
}
static void parse_replay(const char *e) {
    char *q;
    g_cap_from = strtoull(e, &q, 0); if (*q != ':') return; e = q + 1;
    g_cap_len = strtoull(e, &q, 0); e = q;
    while (*e == ':' && g_n_rel < 8) { e++; g_rel_start[g_n_rel++] = strtoull(e, &q, 0); e = q; }
    g_p2_input = 1;
    LOG("[partner_link] replay: capture %llu..+%llu, %d replays\n", (unsigned long long)g_cap_from, (unsigned long long)g_cap_len, g_n_rel);
}
// ---- live feed (rt_partner_link_feed, partner_link.h): the co-op layer (or a second local pad) hands P2 its sticks / buttons; it overrides the script while fresh (< 20 presented frames old).
static struct { float lx, ly, rx, ry; uint32_t btn; uint64_t frame; volatile uint32_t seq; } g_feed;
void rt_partner_link_feed(float lx, float ly, float rx, float ry, uint32_t buttons) {
    g_feed.seq++;                                   // (odd = being written)
    g_feed.lx = lx; g_feed.ly = ly; g_feed.rx = rx; g_feed.ry = ry; g_feed.btn = buttons;
    g_feed.frame = renderer_present_count() + 1;    // (+1: 0 means "never")
    g_feed.seq++;
}
// Link 1's own scripted input relative to P2's appearance (LARECOMP_P1_SCRIPT, same syntax as LARECOMP_P2_SCRIPT, buttons by runtime/hle/input.c's names): added to the file / driver input
// by runtime/hle/input.c each frame, so a swing of Link 1 and one of P2 can be timed against each other whatever the load time was.
void rt_partner_link_p1_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (!g_np1steps || !g_p2.actor) return;
    uint64_t frame = renderer_present_count();
    if (frame < g_p2.spawn_frame) return;
    uint64_t rel = frame - g_p2.spawn_frame;
    for (int i = 0; i < g_np1steps; i++) {
        const P2Step *st = &g_p1steps[i];
        if (rel < st->start || rel >= st->start + st->len) continue;
        *btn |= st->btn;
        if (st->lx != 0) *lx = (int32_t)(st->lx * 32767.0f);
        if (st->ly != 0) *ly = (int32_t)(st->ly * 32767.0f);
        if (st->rx != 0) *rx = (int32_t)(st->rx * 32767.0f);
        if (st->ry != 0) *ry = (int32_t)(st->ry * 32767.0f);
    }
}
static uint32_t g_p2_prev_hold;
static void build_p2_pad(uint64_t frame) {
    if (!g_pad) return;
    P2Step cur = {0};
    uint64_t rel = g_p2.actor && frame >= g_p2.spawn_frame ? frame - g_p2.spawn_frame : ~0ull;  // (script times count presented frames since P2 appeared)
    for (int i = 0; i < g_nsteps; i++) if (rel >= g_steps[i].start && rel < g_steps[i].start + g_steps[i].len) cur = g_steps[i];
    if (g_feed.frame && frame + 1 < g_feed.frame + 20) {   // a fresh live feed wins over the script
        uint32_t q;
        do { q = g_feed.seq; cur.lx = g_feed.lx; cur.ly = g_feed.ly; cur.rx = g_feed.rx; cur.ry = g_feed.ry; cur.btn = g_feed.btn; } while ((q & 1) || q != g_feed.seq);
    }
    memcpy(g_p2pad, (const void *)(uintptr_t)g_pad, PAD_WIN_HI);  // (P1's derived fields as the base)
    uint32_t hold = cur.btn;
    float lx = cur.lx, ly = cur.ly, rx = cur.rx, ry = cur.ry;
    // (left stick: down 0x02000000 and left 0x04000000 were seen in the pad log; up 0x01000000 / right 0x08000000 and the right stick's bits are guesses to check)
    if (lx < -0.5f) hold |= 0x04000000; if (lx > 0.5f) hold |= 0x08000000; if (ly < -0.5f) hold |= 0x02000000; if (ly > 0.5f) hold |= 0x01000000;
    if (rx < -0.5f) hold |= 0x00400000; if (rx > 0.5f) hold |= 0x00800000; if (ry < -0.5f) hold |= 0x00200000; if (ry > 0.5f) hold |= 0x00100000;
    uint32_t trig = hold & ~g_p2_prev_hold, relbits = g_p2_prev_hold & ~hold;
    {   // the pad update's derived stick words (main+0xed6508..): left stick hold / trigger / release at +0xc / +0x10 / +0x14, right stick at +0x18 / +0x1c / +0x20
        uint32_t lh = hold & 0x0f000000u, plh = g_p2_prev_hold & 0x0f000000u, rh = hold & 0x00f00000u, prh = g_p2_prev_hold & 0x00f00000u;
        uint32_t w[6] = {lh, lh & ~plh, plh & ~lh, rh, rh & ~prh, prh & ~rh};
        memcpy(g_p2pad + 0x0c, w, sizeof w);
    }
    {   // a right-stick press that has a recorded gesture starts its replay (the swing then comes from P2's own code reading P2's G copy)
        uint32_t nw = hold & ~g_p2_prev_hold;
        int d = (nw & 0x800000) ? 0 : (nw & 0x100000) ? 1 : (nw & 0x400000) ? 2 : (nw & 0x200000) ? 3 : -1;
        if (d >= 0 && g_grec_have[d] && g_rep_dir < 0) { g_rep_dir = d; g_rep_start = frame; LOG("[grec] replaying direction %d at frame %llu\n", d, (unsigned long long)frame); }
    }
    g_p2_prev_hold = hold;
    memcpy(g_p2pad + 0x28, &hold, 4); memcpy(g_p2pad + 0x2c, &trig, 4); memcpy(g_p2pad + 0x30, &relbits, 4);
    memcpy(g_p2pad + 0x88, &lx, 4); memcpy(g_p2pad + 0x8c, &ly, 4); memcpy(g_p2pad + 0x90, &rx, 4); memcpy(g_p2pad + 0x94, &ry, 4);
    for (int k = 0; k < g_n_rel; k++)
        if (rel != ~0ull && rel >= g_rel_start[k] && rel < g_rel_start[k] + g_cap_len && g_cap_len <= REPLAY_MAX) { memcpy(g_p2pad + PAD_WIN_LO, g_cap[rel - g_rel_start[k]] + PAD_WIN_LO, PAD_WIN_HI - PAD_WIN_LO); break; }
}

// Every virtual call of P2 comes here (x0 = this). Calls on another object that shares the stub (never: the stubs are only in P2's table) fall through.
static void p2_wrap(Cpu *c) {
    int s = slot_of(c->pc);
    if (s < 0) FATAL("[partner_link] stub without a slot (pc %llx)\n", (unsigned long long)c->pc);
    uint64_t self = c->x[0], orig = g_orig[s];
    uint64_t saved = rd64(PLAYER), saved2 = rd64(LINK2);
    g_wrap_calls++;
    bool me = self == g_p2.actor;
    int log_this = 0;
    if (me && g_wrap_log < g_wrap_log_max) {
        g_wrap_log++; log_this = 1;
        LOG("[partner_link] f%llu call slot %d (%#llx) x1=%#llx | life %02x %02x %02x %02x %02x %02x | +53c8 %#llx | PLAYER %#llx\n", (unsigned long long)renderer_present_count(), s, (unsigned long long)orig,
            (unsigned long long)c->x[1], *(volatile uint8_t *)(uintptr_t)(self + 0x10), *(volatile uint8_t *)(uintptr_t)(self + 0x11), *(volatile uint8_t *)(uintptr_t)(self + 0x12),
            *(volatile uint8_t *)(uintptr_t)(self + 0x13), *(volatile uint8_t *)(uintptr_t)(self + 0x14), *(volatile uint8_t *)(uintptr_t)(self + 0x15), (unsigned long long)rd64(self + 0x53c8), (unsigned long long)rd64(PLAYER));
    }
    uint8_t keep[PAD_WIN_HI];
    if (me) {
        if (!g_in_p2 && g_pad && g_p2_input) { memcpy(keep, (void *)(uintptr_t)g_pad, PAD_WIN_HI); memcpy((void *)(uintptr_t)(g_pad + PAD_WIN_LO), g_p2pad + PAD_WIN_LO, PAD_WIN_HI - PAD_WIN_LO); }
        if (!g_in_p2) { p2hp_enter(); if (g_gswap && g_pad && g_p2_input) { gswap_enter(c, g_p2pad); g_gswap_live = 1; } }
        wr64(PLAYER, g_p2.actor); wr64(LINK2, g_p2.actor); g_in_p2++;
        if (g_in_p2 == 1 && g_gswap_live && g_frun) frun(c);
        if (!rd64(self + 0x53c8) && g_p2.link1 && rd64(g_p2.link1 + 0x53c8)) wr64(self + 0x53c8, rd64(g_p2.link1 + 0x53c8));  // (Fi: only one exists, see the doc)
    } else g_wrap_p1_calls++;
    int diffing = me && g_in_p2 == 1 && g_diff_on && g_p2.actor && renderer_present_count() >= g_p2.spawn_frame + g_diff_from && renderer_present_count() < g_p2.spawn_frame + g_diff_to;
    if (diffing) { if (!g_diff_buf) g_diff_buf = malloc(DIFF_HI - DIFF_LO); if (g_diff_buf) memcpy(g_diff_buf, (void *)(uintptr_t)(MAIN_BASE + DIFF_LO), DIFF_HI - DIFF_LO); else diffing = 0; }
    // P2's postCreate spawns its own Fi (profile 260, NPC_TALK_KENSEI); a second Fi appears to start an event (letterbox, HUD off, Link 1 locked: seen
    // right after P2 appeared). Hide the profile from fBase_make during P2's outermost calls, so no second Fi is made (P2 then shares Link 1's reference).
    uint64_t *fi_slot = NULL, fi_saved = 0;
    if (me && g_in_p2 == 1 && g_no_fi) { uint64_t list = rd64(PROFILE_LIST); if (list) { fi_slot = (uint64_t *)(uintptr_t)(list + 8ull * 260); fi_saved = *fi_slot; *fi_slot = 0; } }
    uint8_t kept[0x200]; size_t kn = 0;
    if (me && g_in_p2 == 1 && g_keep_on) for (size_t k = 0; k < sizeof g_keep / sizeof *g_keep; k++) { memcpy(kept + kn, (void *)(uintptr_t)(MAIN_BASE + g_keep[k].lo), g_keep[k].hi - g_keep[k].lo); kn += g_keep[k].hi - g_keep[k].lo; }
    int dg = me && g_in_p2 == 1 && (g_diag || g_emfix) && g_p2.actor && renderer_present_count() <= g_p2.spawn_frame + g_em_diag_until && g_diag_lines < 600;
    uint64_t emp = em_ptr();
    uint32_t em_before = emp ? rd32(emp + EM_STATE) : 0;
    if (dg && emp) { memcpy(g_em_snap, (void *)(uintptr_t)emp, EM_SNAP); memcpy(g_l1_snap, (void *)(uintptr_t)g_p2.link1, L1_SNAP); memcpy(g_p2_snap, (void *)(uintptr_t)self, L1_SNAP); }
    uint64_t t0 = me && g_in_p2 == 1 ? plat_now_ns() : 0;
    if (me && g_in_p2 == 1) tunic_swap(1);
    if (me && g_hide_draw && s == 9) { c->x[0] = 1; }
    else {
    c->pc = orig;
    rt_dispatch(c);
    }
    if (me && g_in_p2 == 1) tunic_swap(0);
    if (dg && emp) {
        uint32_t em_after = rd32(emp + EM_STATE);
        int before = g_diag_lines;
        diag_diff("EM", g_em_snap, emp, EM_SNAP, 40);
        diag_diff("L1", g_l1_snap, g_p2.link1, L1_SNAP, 30);
        if (g_diag_lines != before) LOG("[p2diag] ^ f%llu slot %d (orig %#llx): event state %u -> %u, %d changed words\n", (unsigned long long)renderer_present_count(), s, (unsigned long long)(orig - MAIN_BASE), em_before, em_after, g_diag_lines - before);
        if (em_before == 0 && em_after != 0) { LOG("[p2diag] EVENT STARTED by P2 slot %d at f%llu (state %u)\n", s, (unsigned long long)renderer_present_count(), em_after); em_strings("EM", emp, 0x300); if (g_emfix) { memcpy((void *)(uintptr_t)emp, g_em_snap, EM_SNAP); LOG("[p2diag] EM snapshot restored\n"); } }
    }
    if (t0) { uint64_t d = plat_now_ns() - t0; g_slot_ns[s] += d; g_slot_calls[s]++; g_p2_ns += d; }
    if (fi_slot) *fi_slot = fi_saved;
    if (kn) { size_t o = 0; for (size_t k = 0; k < sizeof g_keep / sizeof *g_keep; k++) { memcpy((void *)(uintptr_t)(MAIN_BASE + g_keep[k].lo), kept + o, g_keep[k].hi - g_keep[k].lo); o += g_keep[k].hi - g_keep[k].lo; } }
    if (diffing) {
        int n = 0;
        for (uint64_t o = 0; o + 4 <= DIFF_HI - DIFF_LO && n < 40; o += 4) {
            uint32_t a, b; memcpy(&a, g_diff_buf + o, 4); b = rd32(MAIN_BASE + DIFF_LO + o);
            if (a != b) { LOG("[p2diff] f%llu slot %d: main+%#llx %#x -> %#x\n", (unsigned long long)renderer_present_count(), s, (unsigned long long)(DIFF_LO + o), a, b); n++; }
        }
    }
    if (log_this) LOG("[partner_link]   slot %d returned x0=%#llx\n", s, (unsigned long long)c->x[0]);
    if (me) {
        g_in_p2--; wr64(PLAYER, saved); wr64(LINK2, saved2);
        if (!g_in_p2) { p2hp_leave(); if (g_gswap_live) { gswap_leave(); g_gswap_live = 0; } }
        if (!g_in_p2 && g_pad && g_p2_input) memcpy((void *)(uintptr_t)(g_pad + PAD_WIN_LO), keep + PAD_WIN_LO, PAD_WIN_HI - PAD_WIN_LO);
    }
}

static void make_stubs(void) {
    if (g_stubs_ready) return;
    for (int i = 0; i < PLAYER_VT_SLOTS; i++) {
        char nm[32];
        snprintf(nm, sizeof nm, "sshd_p2_vt_%d", i);
        g_stub[i] = hle_register(nm, p2_wrap);
    }
    g_stubs_ready = 1;
}

static void install_vtable(uint64_t a) {
    make_stubs();
    if (!g_p2.vt_copy) g_p2.vt_copy = (uint64_t)(uintptr_t)hle_alloc(8ull * (PLAYER_VT_SLOTS + 4));
    uint64_t vt = rd64(a);
    if (vt != PLAYER_VTABLE) LOG("[partner_link] note: P2's vtable %#llx != the player's %#llx\n", (unsigned long long)vt, (unsigned long long)PLAYER_VTABLE);
    // (the two words before the table are the RTTI / offset words: copy them too, `vtable` points at slot 0)
    for (int i = 0; i < PLAYER_VT_SLOTS; i++) {
        g_orig[i] = rd64(vt + 8ull * i);
        wr64(g_p2.vt_copy + 16 + 8ull * i, g_orig[i] ? g_stub[i] : 0);
    }
    wr64(a, g_p2.vt_copy + 16);
}

static uint64_t gcall_fbase(Cpu *c, uint64_t profile, uint64_t parent_node, uint32_t params) {
    Cpu saved = *c;
    c->x[0] = profile; c->x[1] = parent_node; c->x[2] = params; c->x[3] = 2;
    guest_call(c, FBASE_MAKE);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

static float g_spawn_pos[4];
static int16_t g_spawn_rot[4];

static char g_why[160];
static bool p2_still_ours(void) { return g_p2.actor && rd64(g_p2.actor) == g_p2.vt_copy + 16 && !*(volatile uint8_t *)(uintptr_t)(g_p2.actor + F_DELETE) && *(volatile uint8_t *)(uintptr_t)(g_p2.actor + F_LIFE) != 2; }
static bool p2_alive(uint64_t frame) {
    if (!g_p2.actor) return false;
    uint64_t a = g_p2.actor;
    if (frame > g_p2.spawn_frame + 2 && !g_p2.id_set) { g_p2.id = rd32(a + F_ID); g_p2.id_set = 1; }  // (the unique id is given during create, not at fBase_make)
    uint8_t del = *(volatile uint8_t *)(uintptr_t)(a + F_DELETE), life = *(volatile uint8_t *)(uintptr_t)(a + F_LIFE);
    bool ok = !del && life != 2 && rd64(a) == g_p2.vt_copy + 16;
    if (!ok) snprintf(g_why, sizeof g_why, "id %#x (was %#x, set %d), deleteRequest %u, lifecycle %u, vtable %#llx (ours %#llx)", rd32(a + F_ID), g_p2.id, g_p2.id_set, del, life, (unsigned long long)rd64(a), (unsigned long long)(g_p2.vt_copy + 16));
    return ok;
}

static void p2_forget(const char *why) {
    if (g_p2.actor) {
        LOG("[partner_link] P2 %#llx forgotten: %s\n", (unsigned long long)g_p2.actor, why);
        if (strcmp(why, "dead") && p2_still_ours()) wr8(g_p2.actor + F_DELETE, 1);  // (it still lives: ask the game to delete it; never leave a ghost)
    }
    g_p2.actor = 0;
}

// ---- extra actors for P2 to hit (LARECOMP_P2_EXTRA="profile:params:relframe:ahead[,...]": at P2 frame relframe, a game object `ahead` units in front of P2): 496 = OBJ_TUBO (pot; Tubo.arc is in
// the ObjectPack), 382 = E_BC (an enemy). Logged: pointer, then alive / position every 30 frames.
typedef struct { int profile; uint32_t params; uint64_t rel; float ahead; uint64_t actor; int done; uint32_t id; } ExtraSpec;
static ExtraSpec g_extra[6];
static int g_nextra;
static float g_xpos[4];
static int16_t g_xrot[4];
static uint32_t g_xparams2 = 0xffffffffu;
static uint64_t make_actor(Cpu *c, int profile, uint32_t params, const float pos[3], int16_t yaw, int room) {
    uint64_t list = rd64(PROFILE_LIST), stage = rd64(STAGE_MGR);
    if (!list || !rd64(list + 8ull * profile) || !stage || rd32(NOW_LOOP_PROC) == 5) return 0;
    uint64_t parent = room == -1 ? stage : rd64(stage + 0xf0 + 8ull * (int64_t)room);
    if (!parent || rd8x(parent + F_DELETE) || rd8x(parent + F_LIFE) == 2) return 0;
    memcpy(g_xpos, pos, 12); memset(g_xrot, 0, sizeof g_xrot); g_xrot[1] = yaw;
    wr64(S_POS, (uint64_t)(uintptr_t)g_xpos); wr64(S_ROT, (uint64_t)(uintptr_t)g_xrot); wr64(S_SCALE, 0); wr64(S_PARENT, 0); wr8(S_SUBTYPE, 0); wr64(S_ACTORINFO, 0);
    wr32(S_PARAMS2, g_xparams2); wr32(S_ROOMID, (uint32_t)room); wr16(S_UNKFLAGS, 0xffff); wr8(S_VIEWCLIP, 0xff);
    uint64_t act = gcall_fbase(c, (uint64_t)profile, parent + 0x18, params);
    LOG("[partner_link] extra actor: fBase_make(profile %d, params %#x, room %d) -> %#llx\n", profile, params, room, (unsigned long long)act);
    return act;
}
static void parse_extra(const char *e) {
    while (*e && g_nextra < 6) {
        ExtraSpec x = {0};
        char *q;
        x.profile = (int)strtol(e, &q, 0); if (*q != ':') break; e = q + 1;
        x.params = (uint32_t)strtoull(e, &q, 0); if (*q != ':') break; e = q + 1;
        x.rel = strtoull(e, &q, 0); if (*q != ':') break; e = q + 1;
        x.ahead = (float)strtod(e, &q); e = q;
        g_extra[g_nextra++] = x;
        if (*e == ',') e++;
    }
    LOG("[partner_link] %d extra actor(s) scripted\n", g_nextra);
}
static void extras_tick(Cpu *c, uint64_t frame, int8_t room) {
    if (!g_p2.actor || !g_nextra) return;
    uint64_t rel = frame - g_p2.spawn_frame;
    for (int i = 0; i < g_nextra; i++) {
        ExtraSpec *x = &g_extra[i];
        if (!x->done && rel >= x->rel) {
            x->done = 1;
            float *p = (float *)(uintptr_t)(g_p2.actor + A_POSITION);
            int16_t yaw = (int16_t)rd32(g_p2.actor + A_ROTATION + 2);
            float yr = (float)yaw * (3.14159265f / 32768.0f);
            float pos[3] = {p[0] + x->ahead * sinf(yr), p[1] + 5.0f, p[2] + x->ahead * cosf(yr)};
            x->actor = make_actor(c, x->profile, x->params, pos, yaw, room);
            if (x->actor) x->id = rd32(x->actor + 8);
        } else if (x->actor && rel % 30 == 0) {
            LOG("[partner_link] extra %d (profile %d) %#llx: life %u del %u pos %.0f %.0f %.0f\n", i, x->profile, (unsigned long long)x->actor, rd8x(x->actor + F_LIFE), rd8x(x->actor + F_DELETE),
                *(float *)(uintptr_t)(x->actor + A_POSITION), *(float *)(uintptr_t)(x->actor + A_POSITION + 4), *(float *)(uintptr_t)(x->actor + A_POSITION + 8));
        }
    }
}

// ---- the Zelda look as a puppet (LARECOMP_P2_ZELDA=1): P2's own draw (vtable slot 9) is skipped, and the game's Zelda NPC (profile 223, variant 1 = the standing Skyloft Zelda:
// params1 0x053ffdff, params2 0xff5ffff1, see section 6 of the doc) is put at P2's position / yaw every frame. P2 keeps all the Link logic (input, sword, collision, damage),
// Zelda is only the body that is drawn; she does not play Link's animations (she idles / walks by her own state machine).
static uint64_t g_zpup, g_zpup_vt;
static int g_zpup_fails;
static bool zpup_alive(void) { return g_zpup && rd64(g_zpup) == g_zpup_vt && !rd8x(g_zpup + F_DELETE) && rd8x(g_zpup + F_LIFE) != 2; }
static void zelda_tick(Cpu *c, uint64_t frame, int8_t room) {
    if (!g_zelda || !g_p2.actor) { if (g_zpup && !g_p2.actor) { if (zpup_alive()) wr8(g_zpup + F_DELETE, 1); g_zpup = 0; } return; }
    if (g_zpup && !zpup_alive()) { LOG("[partner_link] Zelda puppet %#llx gone\n", (unsigned long long)g_zpup); g_zpup = 0; }
    float *p = (float *)(uintptr_t)(g_p2.actor + A_POSITION);
    int16_t yaw = (int16_t)rd32(g_p2.actor + A_ROTATION + 2);
    if (!g_zpup) {
        if (frame < g_p2.spawn_frame + 20 || g_zpup_fails >= 4) return;
        uint32_t save = g_xparams2; g_xparams2 = 0xff5ffff1u;
        g_zpup = make_actor(c, 223, 0x053ffdffu, p, yaw, room);
        g_xparams2 = save;
        if (!g_zpup) { g_zpup_fails++; return; }
        g_zpup_vt = rd64(g_zpup);
        return;
    }
    wr32(g_zpup + A_POSITION, *(uint32_t *)&p[0]); wr32(g_zpup + A_POSITION + 4, *(uint32_t *)&p[1]); wr32(g_zpup + A_POSITION + 8, *(uint32_t *)&p[2]);
    wr16(g_zpup + A_ROTATION + 2, (uint16_t)yaw);
}

// The item flag behind the sword level (updateCurrentSword main+0xddd3dc, run by the player's createHeap, recomputes sCurrentSword from the item flags 0xa practice / 0xb goddess / 0xc long /
// 9 white / 0xd master / 0xe true master): written with the item manager's own setFlagOrCounterToValue (vtable +0x48), as coop_flags.c does for the shared wallet, so that P2's createHeap
// finds a sword and loads its blade.
static void give_sword_flag(Cpu *c) {
    static const uint8_t flag_of[6] = {0xa, 0xb, 0xc, 9, 0xd, 0xe};
    if (g_sword < 0 || g_sword > 5) return;
    uint64_t m = rd64(MAIN_BASE + 0x182e168ull);
    if (!m) { LOG("[partner_link] sword: item manager not there yet\n"); return; }
    Cpu saved = *c;
    c->x[0] = m; c->x[1] = flag_of[g_sword]; c->x[2] = 1; c->x[3] = 0;
    guest_call(c, rd64(rd64(m) + 0x48));
    *c = saved;
    LOG("[partner_link] sword: item flag %#x set (sCurrentSword now %u)\n", flag_of[g_sword], rd8x(SWORD_BYTE));
}

static bool spawn_p2(Cpu *c, uint64_t link1, const float pos[3], int16_t yaw) {
    uint64_t list = rd64(PROFILE_LIST), stage = rd64(STAGE_MGR);
    if (!list || !rd64(list + 8ull * 200) || !stage) return false;
    if (rd32(NOW_LOOP_PROC) == 5) return false;
    if (*(volatile uint8_t *)(uintptr_t)(stage + F_DELETE) || *(volatile uint8_t *)(uintptr_t)(stage + F_LIFE) == 2) return false;
    memcpy(g_spawn_pos, pos, 12);
    memset(g_spawn_rot, 0, sizeof g_spawn_rot);
    g_spawn_rot[1] = yaw;
    wr64(S_POS, (uint64_t)(uintptr_t)g_spawn_pos);
    wr64(S_ROT, (uint64_t)(uintptr_t)g_spawn_rot);
    wr64(S_SCALE, 0);
    wr64(S_PARENT, 0);
    wr8(S_SUBTYPE, 0);
    wr64(S_ACTORINFO, 0);
    wr32(S_PARAMS2, 0xffffffffu);
    wr32(S_ROOMID, 0xffffffffu);  // (-1 like the stage's own Link creation at main+0xe0c2b0)
    wr16(S_UNKFLAGS, 0xffff);
    wr8(S_VIEWCLIP, 0xff);
    uint32_t params = g_have_override_params ? g_override_params : rd32(link1 + F_PARAMS);
    uint64_t emp0 = em_ptr();
    if (g_diag || g_emfix) { memcpy(g_em_snap, (void *)(uintptr_t)emp0, EM_SNAP); memcpy(g_l1_snap, (void *)(uintptr_t)link1, L1_SNAP); LOG("[p2diag] before spawn: EM %#llx state %u, Link 1 params +0xc %#x (+4 %#x) action +0x468 %u\n", (unsigned long long)emp0, emp0 ? rd32(emp0 + EM_STATE) : 0, rd32(link1 + 0xc), rd32(link1 + 4), rd32(link1 + 0x468)); }
    LOG("[partner_link] frame %llu: fBase_make(PLAYER 200, params %#x) next to Link %#llx (PLAYER global %#llx)\n", (unsigned long long)renderer_present_count(), params,
        (unsigned long long)link1, (unsigned long long)rd64(PLAYER));
    uint64_t link2 = rd64(LINK2);
    uint64_t *fi_slot = g_no_fi ? (uint64_t *)(uintptr_t)(list + 8ull * 260) : NULL, fi_saved = fi_slot ? *fi_slot : 0;
    if (fi_slot) *fi_slot = 0;
    give_sword_flag(c);
    tunic_swap(1);
    uint64_t act = gcall_fbase(c, 200, stage + 0x18, params);
    tunic_swap(0);
    if (fi_slot) *fi_slot = fi_saved;
    uint64_t after = rd64(PLAYER), after2 = rd64(LINK2);
    LOG("[partner_link] LINK2 global before %#llx after %#llx\n", (unsigned long long)link2, (unsigned long long)after2);
    if ((g_diag || g_emfix) && emp0) {
        uint32_t st = rd32(emp0 + EM_STATE);
        diag_diff("EM(create)", g_em_snap, emp0, EM_SNAP, 60);
        diag_diff("L1(create)", g_l1_snap, link1, L1_SNAP, 40);
        LOG("[p2diag] after fBase_make: EM state %u\n", st);
        if (st) { em_strings("EM", emp0, 0x300); if (g_emfix) { memcpy((void *)(uintptr_t)emp0, g_em_snap, EM_SNAP); LOG("[p2diag] EM snapshot restored after the creation\n"); } }
        else if (g_emfix >= 2) { memcpy((void *)(uintptr_t)emp0, g_em_snap, EM_SNAP); LOG("[p2diag] EMFIX=2: the event request of P2's creation (\"SkipOnly\") withdrawn\n"); }
        if (act) {   // where is P2's dBgS_Acch? words equal to &P2.pos (mpPos) / P2 itself (mpMyObj) in its object
            int k = 0;
            for (uint64_t o = 0; o < L1_SNAP && k < 24; o += 8) { uint64_t v = rd64(act + o); if (v == act + A_POSITION) { LOG("[p2diag] P2+%#llx = &P2.pos\n", (unsigned long long)o); k++; } else if (v == act && o) { LOG("[p2diag] P2+%#llx = P2 (self)\n", (unsigned long long)o); k++; } }
            LOG("[p2diag] P2 params +0xc %#x, action +0x468 %u, room %d, Link1 room %d\n", rd32(act + 0xc), rd32(act + 0x468), (int)(int8_t)rd8x(act + A_ROOMID), (int)(int8_t)rd8x(link1 + A_ROOMID));
        }
    }
    wr64(LINK2, link2);
    LOG("[partner_link] fBase_make -> %#llx; PLAYER global after = %#llx (Link 1 = %#llx)\n", (unsigned long long)act, (unsigned long long)after, (unsigned long long)link1);
    wr64(PLAYER, link1);  // the constructor made P2 "the player": give the global back to Link 1
    if (!act) return false;
    g_p2.actor = act;
    g_p2.link1 = link1;
    if (act && !rd64(act + 0x53c8) && rd64(link1 + 0x53c8)) { wr64(act + 0x53c8, rd64(link1 + 0x53c8)); LOG("[partner_link] P2 has no Fi reference: shares Link 1's (%#llx)\n", (unsigned long long)rd64(link1 + 0x53c8)); }
    g_p2.id = rd32(act + F_ID);
    g_p2.spawn_frame = renderer_present_count();
    install_vtable(act);
    return true;
}

// who holds the pad object pointers (one-time dump): the globals the player code loads before reading input
static void dump_pad_owners(void) {
    static int done;
    if (done || !g_pad) return;
    done = 1;
    uint64_t g = rd64(MAIN_BASE + 0x182ded8ull);
    LOG("[partner_link] global main+0x182ded8 = %#llx (g_pad %#llx)\n", (unsigned long long)g, (unsigned long long)g_pad);
    if (g > 0x1000) for (int o = 0; o < 0x400; o += 8) { uint64_t v = rd64(g + o); if (v && (v == g_pad || (v >= g_pad - 0x4400 && v < g_pad + 0x4400))) LOG("[partner_link]   obj+%#x = %#llx (pad-ish, +%lld from pad 0)\n", o, (unsigned long long)v, (long long)(v - g_pad)); }
    // scan the data / bss window of the main module for pointers into the pad objects
    for (uint64_t a = MAIN_BASE + 0x1600000ull; a < MAIN_BASE + 0x2c80000ull; a += 8) { uint64_t v = rd64(a); if (v >= g_pad && v < g_pad + 0x4400 && !(v & 7)) LOG("[partner_link]   module word at main+%#llx = %#llx (pad0 +%#llx)\n", (unsigned long long)(a - MAIN_BASE), (unsigned long long)v, (unsigned long long)(v - g_pad)); }
}

static void dump_p2(uint64_t frame, uint64_t link1) {
    dump_pad_owners();
    static uint64_t last;
    if (last && frame - last < 40) return;
    { int top[3] = {-1, -1, -1};   // where the time goes: outermost P2 calls, top 3 slots
      for (int k = 0; k < 3; k++) { uint64_t best = 0; for (int i = 0; i < PLAYER_VT_SLOTS; i++) { int used = 0; for (int j = 0; j < k; j++) if (top[j] == i) used = 1; if (!used && g_slot_ns[i] > best) { best = g_slot_ns[i]; top[k] = i; } } }
      LOG("[partner_link] time in P2's outer virtual calls: %.1f ms total; top slots", g_p2_ns / 1e6);
      for (int k = 0; k < 3; k++) if (top[k] >= 0) LOG(" %d (%#llx): %.1f ms / %llu calls;", top[k], (unsigned long long)g_orig[top[k]], g_slot_ns[top[k]] / 1e6, (unsigned long long)g_slot_calls[top[k]]);
      LOG("\n"); memset(g_slot_ns, 0, sizeof g_slot_ns); memset(g_slot_calls, 0, sizeof g_slot_calls); g_p2_ns = 0; }
    last = frame;
    uint64_t a = g_p2.actor;
    float *p = (float *)(uintptr_t)(a + A_POSITION), *q = (float *)(uintptr_t)(link1 + A_POSITION);
    if (g_etarget) LOG("[partner_link] enemies: %llu wrapped, %llu executes with P2 as the target\n", (unsigned long long)g_en_wrapped, (unsigned long long)g_en_retargeted);
    LOG("[partner_link] Link 1 calls so far: execute %llu pre %llu post %llu slot9 %llu\n", (unsigned long long)g_p1_calls[0], (unsigned long long)g_p1_calls[1], (unsigned long long)g_p1_calls[2], (unsigned long long)g_p1_calls[3]);
    LOG("[partner_link] f%llu P2 %#llx life %u del %u pos %.0f %.0f %.0f yaw %d room %d | Link1 pos %.0f %.0f %.0f | wrapped calls %llu (%llu on other objects) PLAYER=%#llx\n",
        (unsigned long long)frame, (unsigned long long)a, *(volatile uint8_t *)(uintptr_t)(a + F_LIFE), *(volatile uint8_t *)(uintptr_t)(a + F_DELETE), p[0], p[1], p[2],
        (int)(int16_t)*(volatile uint16_t *)(uintptr_t)(a + A_ROTATION + 2), *(volatile int8_t *)(uintptr_t)(a + A_ROOMID), q[0], q[1], q[2],
        (unsigned long long)g_wrap_calls, (unsigned long long)g_wrap_p1_calls, (unsigned long long)rd64(PLAYER));
}

bool rt_partner_link_tick(Cpu *c) {
    static int on = -1;
    static uint64_t from_frame, last_frame = ~0ull, next_try_ms;
    static int fails, test;
    static float ahead = 200.0f, yoff = 0, side = 60.0f;
    static char want_stage[9];
    static uint64_t settle_frames = 240;
    static int want_layer = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_COOP_AVATAR");
        on = e && (!strcmp(e, "link2") || !strcmp(e, "zelda-link"));
        if (on) {
            if ((e = getenv("LARECOMP_P2_FROM")) && *e) from_frame = strtoull(e, NULL, 0);
            if ((e = getenv("LARECOMP_P2_YOFF")) && *e) yoff = (float)atof(e);
            if ((e = getenv("LARECOMP_P2_AHEAD")) && *e) ahead = (float)atof(e);
            if ((e = getenv("LARECOMP_P2_SIDE")) && *e) side = (float)atof(e);
            if ((e = getenv("LARECOMP_P2_TEST")) && *e) test = atoi(e);
            if ((e = getenv("LARECOMP_P2_STAGE")) && *e) snprintf(want_stage, sizeof want_stage, "%s", e);
            if ((e = getenv("LARECOMP_P2_LAYER")) && *e) want_layer = atoi(e);
            if ((e = getenv("LARECOMP_P2_SETTLE")) && *e) settle_frames = strtoull(e, NULL, 0);
            if ((e = getenv("LARECOMP_P2_NOFI")) && *e) g_no_fi = atoi(e);
            if ((e = getenv("LARECOMP_P2_KEEPGLOBALS")) && *e) g_keep_on = atoi(e);
            if ((e = getenv("LARECOMP_P2_DIFF")) && *e) { g_diff_on = 1; g_diff_from = 1; g_diff_to = 5; }
            if ((e = getenv("LARECOMP_P2_ZELDA")) && *e) { g_zelda = atoi(e); g_hide_draw = g_zelda; }
            if ((e = getenv("LARECOMP_P2_SKIN")) && !strcmp(e, "zelda")) { g_zelda = 1; g_hide_draw = 0; }   // the Zelda skin (zelda_skin.c): her puppet is spawned, P2 stays drawn (the renderer takes his palette and hides him)
            if ((e = getenv("LARECOMP_P2_HIDE")) && *e) g_hide_draw = atoi(e);
            if ((e = getenv("LARECOMP_P2_ETARGET")) && *e) g_etarget = atoi(e);
            if ((e = getenv("LARECOMP_P2_SWORD")) && *e) g_sword = atoi(e);
            if ((e = getenv("LARECOMP_P2_TUNIC")) && *e) g_tunic = atoi(e);
            if ((e = getenv("LARECOMP_P2_EXTRA")) && *e) parse_extra(e);
            if ((e = getenv("LARECOMP_P2_TRACE")) && *e) { for (const char *q = e; *q && g_trace_nframes < 8;) { g_trace_frames[g_trace_nframes++] = strtoull(q, (char **)&q, 0); if (*q == ',') q++; } }
            if ((e = getenv("LARECOMP_P2_DIAG")) && *e) { g_diag = atoi(e); g_em_diag_until = 6; }
            if ((e = getenv("LARECOMP_P2_DIAG_FRAMES")) && *e) g_em_diag_until = strtoull(e, NULL, 0);
            if ((e = getenv("LARECOMP_P2_EMFIX")) && *e) { g_emfix = atoi(e); if (!g_em_diag_until) g_em_diag_until = 6; }
            if ((e = getenv("LARECOMP_P2_PARAMS")) && *e) { g_override_params = (uint32_t)strtoull(e, NULL, 0); g_have_override_params = 1; }
            if ((e = getenv("LARECOMP_P2_SHARE_UNTIL")) && *e) g_share_until = strtoull(e, NULL, 0);
            if ((e = getenv("LARECOMP_P2_REPLAY_REL")) && *e) g_cap_rel = atoi(e);
            if ((e = getenv("LARECOMP_P2_REPLAY")) && *e) parse_replay(e);
            if ((e = getenv("LARECOMP_P1_SCRIPT")) && *e) { g_parse_p1 = 1; parse_script(e); g_parse_p1 = 0; }
            if ((e = getenv("LARECOMP_P2_WAITFREE")) && *e) g_waitfree = atoi(e);
            if ((e = getenv("LARECOMP_P2_GSWAP")) && *e) g_gswap = atoi(e);
            if ((e = getenv("LARECOMP_P2_GREC")) && *e) for (const char *q = e; *q && g_ngrec < 6;) { char *t; g_grec_win[g_ngrec].lo = strtoull(q, &t, 0); q = t + 1; g_grec_win[g_ngrec].len = strtoull(q, &t, 0); q = t + 1; g_grec_win[g_ngrec].dir = dir_index(*q); if (*q) q++; if (g_grec_win[g_ngrec].dir >= 0) g_ngrec++; if (*q == ',') q++; }
            if ((e = getenv("LARECOMP_P2_FRUN")) && *e) g_frun = atoi(e);
            if ((e = getenv("LARECOMP_P2_GLOG")) && *e) { char *q; g_glog_lo = strtoull(e, &q, 0); if (*q == ':') g_glog_hi = strtoull(q + 1, NULL, 0); }
            if ((e = getenv("LARECOMP_P2_WATCH")) && *e) for (const char *q = e; *q && g_nwatch < 8;) { g_watch[g_nwatch].pad = *q == 'p'; q += 2; g_watch[g_nwatch].off = strtoull(q, (char **)&q, 16); g_nwatch++; if (*q == ',') q++; }
            if ((e = getenv("LARECOMP_P2_MEMWIN")) && *e) { char *q; g_mw_lo = strtoull(e, &q, 0); if (*q == ':') g_mw_hi = strtoull(q + 1, NULL, 0); }
            if ((e = getenv("LARECOMP_P2_PADWIN")) && *e) { char *q; g_padwin_lo = strtoull(e, &q, 0); if (*q == ':') g_padwin_hi = strtoull(q + 1, NULL, 0); }
            if ((e = getenv("LARECOMP_P2_HP")) && *e) g_p2hp_init = atoi(e);
            if ((e = getenv("LARECOMP_P2_ACTLOG")) && *e) { char *q; g_actlog_lo = strtoull(e, &q, 0); if (*q == ':') g_actlog_hi = strtoull(q + 1, NULL, 0); }
            if ((e = getenv("LARECOMP_P2_FNWIN")) && *e) { for (const char *q = e; *q && g_nfw < 6;) { g_fw[g_nfw].from = strtoull(q, (char **)&q, 0); if (*q == ':') q++; g_fw[g_nfw].to = strtoull(q, (char **)&q, 0); g_nfw++; if (*q == ',') q++; } }
            if ((e = getenv("LARECOMP_P2_LIVE")) && *e) g_p2_input = 1;
            if ((e = getenv("LARECOMP_P2_SCRIPT")) && *e) { parse_script(e); g_p2_input = !g_share_until; }
            LOG("[partner_link] on (second Link), spawn from frame %llu, stage \"%s\"\n", (unsigned long long)from_frame, want_stage);
        }
    }
    if (!on) return false;
    if (!g_is_skyward_100) return true;
    uint64_t frame = renderer_present_count();
    if (frame == last_frame) return true;
    last_frame = frame;
    if (getenv("LARECOMP_P2_PADLOG")) pad_log(frame);
    replay_capture(frame);
    padwin_log(frame);
    if (g_nsteps) {  // (LARECOMP_P2_SHARE_UNTIL=<n>: for the first n frames P2 reads Link 1's pad, to tell "P2 does not read this pad object" from "P2 cannot move")
        uint64_t rel = g_p2.actor && frame >= g_p2.spawn_frame ? frame - g_p2.spawn_frame : 0;
        g_p2_input = rel >= g_share_until;
    }
    if (g_p2_input) build_p2_pad(frame);
    if (frame < from_frame) return true;
    if (g_etarget) hook_enemy_profiles();
    if (g_sword >= 0 && rd8x(SWORD_BYTE) != (uint8_t)g_sword) { static int told; if (told++ < 3) LOG("[partner_link] dAcPy_c::sCurrentSword %u -> %d\n", rd8x(SWORD_BYTE), g_sword); wr8(SWORD_BYTE, (uint8_t)g_sword); }
    uint64_t link1 = rd64(PLAYER);
    if (g_p2.actor && rd64(LINK2) == g_p2.actor) { wr64(LINK2, g_p2.link1); LOG("[partner_link] LINK2 global was P2 outside a P2 call: restored\n"); }
    if (g_p2.actor && link1 == g_p2.actor) { wr64(PLAYER, g_p2.link1); link1 = g_p2.link1; LOG("[partner_link] PLAYER global was P2 outside a P2 call: restored\n"); }
    if (link1 && rd64(link1) == PLAYER_VTABLE && !g_p2.actor) g_link1_seen = link1;
    if (!link1 || rd64(link1) != PLAYER_VTABLE) { if (g_p2.actor) p2_forget("no Link 1"); return true; }
    char stage[8];
    int8_t room = 0, layer = 0;
    if (!coop_sshd_live_stage(stage, &room, &layer)) return true;
    { static char last[8]; static int8_t lr = -9, ll = -9; static uint64_t since;
      if (memcmp(last, stage, 8) || lr != room || ll != layer) { memcpy(last, stage, 8); lr = room; ll = layer; since = frame; LOG("[partner_link] frame %llu: stage %.8s room %d layer %d\n", (unsigned long long)frame, stage, room, layer); }
      if (frame - since < settle_frames) return true;   // (let the stage load: Link's own create is long done by then)
      if (want_stage[0] && strncmp(stage, want_stage, 8)) return true;
      if (want_layer >= 0 && layer != want_layer) return true; }
    if (g_p2.actor && (link1 != g_p2.link1 || memcmp(stage, g_p2.stage, 8) || room != g_p2.room || layer != g_p2.layer)) p2_forget("stage / room / Link 1 changed");
    if (g_p2.actor && !p2_alive(frame)) { LOG("[partner_link] frame %llu: P2 died after %llu frames: %s\n", (unsigned long long)frame, (unsigned long long)(frame - g_p2.spawn_frame), g_why); p2_forget("dead"); }
    if (g_diag && g_p2.actor && (frame - g_p2.spawn_frame == 5 || frame - g_p2.spawn_frame == 27)) {   // the whole dBgS_Acch (object +0x3ca8 ..): every word that differs, Link 1 vs P2
        uint64_t a2 = g_p2.actor, a1 = link1; int k = 0;
        for (uint64_t q = 0x3ca8; q < 0x4900 && k < 220; q += 4) {
            uint32_t x = rd32(a2 + q), y = rd32(a1 + q);
            if (x == y) continue;
            if ((q & 7) == 0) { uint64_t xw = rd64(a2 + q), yw = rd64(a1 + q); if (xw - a2 < L1_SNAP && yw - a1 < L1_SNAP && xw - a2 == yw - a1) continue; }
            float fx, fy; memcpy(&fx, &x, 4); memcpy(&fy, &y, 4);
            LOG("[p2diag] acch +%#llx (Acch+%#llx): P2 %#x (%g) L1 %#x (%g)\n", (unsigned long long)q, (unsigned long long)(q - 0x3ca8), x, fx, y, fy); k++;
        }
    }
    if (g_diag && g_p2.actor && (frame - g_p2.spawn_frame == 4 || frame - g_p2.spawn_frame == 26)) {  // where are the +-1e9 floats (dBgS_Acch ground / roof heights) and the 120.0 ground-check offset: Link 1 vs P2
        uint64_t a2 = g_p2.actor, a1 = link1;
        int k = 0;
        for (uint64_t o = 0; o < L1_SNAP && k < 120; o += 4) {
            uint32_t x = rd32(a2 + o), y = rd32(a1 + o);
            if (x == 0x4e6e6b28u || x == 0xce6e6b28u || y == 0x4e6e6b28u || y == 0xce6e6b28u || (x == 0x42f00000u && y == 0x42f00000u)) {
                float fx, fy; memcpy(&fx, &x, 4); memcpy(&fy, &y, 4);
                LOG("[p2diag] 1e9-scan +%#llx: P2 %#x (%g) L1 %#x (%g)\n", (unsigned long long)o, x, fx, y, fy); k++;
            }
        }
        for (uint64_t o = 0x140; o < L1_SNAP; o += 8) {   // pointers into the own object that point at position-like fields
            uint64_t v2 = rd64(a2 + o), v1 = rd64(a1 + o);
            if (v2 >= a2 + 0x100 && v2 < a2 + 0x600 && v1 >= a1 + 0x100 && v1 < a1 + 0x600 && v2 - a2 == v1 - a1) { LOG("[p2diag] self-ptr +%#llx -> +%#llx\n", (unsigned long long)o, (unsigned long long)(v2 - a2)); if (++k > 200) break; }
        }
    }
    if (g_diag && g_p2.actor && (frame - g_p2.spawn_frame == 3 || frame - g_p2.spawn_frame == 25)) {  // dBgS_Acch of P2 vs Link 1: the words that differ (pointers into the own object are shown as offsets)
        uint64_t a2 = g_p2.actor, a1 = link1;
        for (uint64_t o = 0x100; o < L1_SNAP; o += 8) if (rd64(a2 + o) == a2 + A_POSITION && rd64(a1 + o) == a1 + A_POSITION) {
            LOG("[p2diag] Acch candidate: mpPos at object +%#llx; comparing +%#llx..+%#llx (P2 vs Link 1)\n", (unsigned long long)o, (unsigned long long)(o - 0x40), (unsigned long long)(o + 0x300));
            int k = 0;
            for (uint64_t q = o - 0x40; q < o + 0x300 && k < 90; q += 4) {
                uint32_t x = rd32(a2 + q), y = rd32(a1 + q);
                if (x == y) continue;
                uint64_t xw = rd64(a2 + (q & ~7ull)), yw = rd64(a1 + (q & ~7ull));
                if ((q & 7) == 0 && xw - a2 < L1_SNAP && yw - a1 < L1_SNAP && xw - a2 == yw - a1) continue;
                float fx, fy; memcpy(&fx, &x, 4); memcpy(&fy, &y, 4);
                LOG("[p2diag]   +%#llx: P2 %#x (%g)  L1 %#x (%g)\n", (unsigned long long)q, x, fx, y, fy); k++;
            }
            break;
        }
    }
    if (g_trace_active) { trace_end("window"); g_trace_active = 0; }
    extras_tick(c, frame, room);
    zelda_tick(c, frame, room);
    fnwin_tick(frame);
    memwin_tick(frame, link1);
    if (g_ngrec && g_p2.actor && frame >= g_p2.spawn_frame) grec_capture(frame - g_p2.spawn_frame);
    if (g_p2.actor && g_p2hp >= 0) coop_p2_hearts_set(g_p2hp, rd16(SAVE_HEALTH), frame < g_p2_hit_frame + 24 && ((frame / 4) & 1));
    else if (!g_p2.actor) coop_p2_hearts_set(-1, 0, 0);
    if (g_p2.actor && g_actlog_hi && frame - g_p2.spawn_frame >= g_actlog_lo && frame - g_p2.spawn_frame < g_actlog_hi) {
        uint64_t a1 = link1, a2 = g_p2.actor;
        LOG("[p2act] f%llu rel %llu | L1 act %u f43c %#x f444 %#x pos %.0f %.0f %.0f | P2 act %u f43c %#x f444 %#x pos %.0f %.0f %.0f | pad hold %#x trig %#x r %#x/%#x | sword %u\n", (unsigned long long)frame, (unsigned long long)(frame - g_p2.spawn_frame),
            rd32(a1 + 0x468), rd32(a1 + 0x43c), rd32(a1 + 0x444), *(float *)(uintptr_t)(a1 + A_POSITION), *(float *)(uintptr_t)(a1 + A_POSITION + 4), *(float *)(uintptr_t)(a1 + A_POSITION + 8),
            rd32(a2 + 0x468), rd32(a2 + 0x43c), rd32(a2 + 0x444), *(float *)(uintptr_t)(a2 + A_POSITION), *(float *)(uintptr_t)(a2 + A_POSITION + 4), *(float *)(uintptr_t)(a2 + A_POSITION + 8),
            g_pad ? rd32(g_pad + 0x28) : 0, g_pad ? rd32(g_pad + 0x2c) : 0, g_pad ? rd32(g_pad + 0x18) : 0, g_pad ? rd32(g_pad + 0x1c) : 0, rd8x(SWORD_BYTE));
    }
    if (g_p2.actor) for (int k = 0; k < g_trace_nframes; k++) if (frame - g_p2.spawn_frame == g_trace_frames[k]) { trace_begin(link1, g_p2.actor); g_trace_active = 1; }
    if (g_diag) {  // event state changes (any time) and a per-frame line for the first 90 frames after P2 appeared
        static uint32_t last_st = ~0u; static int nlog;
        uint64_t emp = em_ptr(); uint32_t st = emp ? rd32(emp + EM_STATE) : 0;
        if (st != last_st && nlog++ < 200) { LOG("[p2diag] f%llu event state %u -> %u (flags +0x24c %#x)\n", (unsigned long long)frame, last_st, st, emp ? rd32(emp + 0x24c) : 0); if (st) em_strings("EM", emp, 0x300); }
        last_st = st;
        if (g_p2.actor && frame - g_p2.spawn_frame <= 90) {
            float *p = (float *)(uintptr_t)(g_p2.actor + A_POSITION), *q = (float *)(uintptr_t)(link1 + A_POSITION);
            LOG("[p2diag] f%llu (+%llu) EM %u | P2 y %.1f act %u flags43c %#x | L1 y %.1f act %u flags43c %#x\n", (unsigned long long)frame, (unsigned long long)(frame - g_p2.spawn_frame), st, p[1], rd32(g_p2.actor + 0x468), rd32(g_p2.actor + 0x43c), q[1], rd32(link1 + 0x468), rd32(link1 + 0x43c));
        }
    }
    if (g_p2.actor) { dump_p2(frame, link1); return true; }
    if (g_waitfree) {   // (LARECOMP_P2_WAITFREE=1: spawn only once no game event has run for 120 frames: the scene after a load is over)
        static uint64_t free_since;
        uint64_t emp = em_ptr(); uint32_t st = emp ? rd32(emp + EM_STATE) : 0;
        if (st != 0 && st != 7) free_since = 0; else if (!free_since) free_since = frame;
        if (!free_since || frame - free_since < 120) return true;
    }
    { static uint64_t lastc; if (frame - lastc >= 300) { lastc = frame; LOG("[partner_link] f%llu (no P2 yet) Link 1 calls: execute %llu pre %llu post %llu\n", (unsigned long long)frame, (unsigned long long)g_p1_calls[0], (unsigned long long)g_p1_calls[1], (unsigned long long)g_p1_calls[2]); } }
    uint64_t t = plat_now_ns() / 1000000ull;
    if (t < next_try_ms || fails >= 5) return true;
    next_try_ms = t + 2000;
    float lp[3];
    for (int i = 0; i < 3; i++) lp[i] = *(volatile float *)(uintptr_t)(link1 + A_POSITION + 4 * i);
    int16_t yaw = (int16_t)rd32(link1 + A_ROTATION + 2);
    float yr = (float)yaw * (3.14159265f / 32768.0f), fx = sinf(yr), fz = cosf(yr);
    float pos[3] = {lp[0] + ahead * fx + side * fz, lp[1] + yoff, lp[2] + ahead * fz - side * fx};
    if (!spawn_p2(c, link1, pos, yaw)) { fails++; return true; }
    memcpy(g_p2.stage, stage, 8);
    g_p2.room = room;
    g_p2.layer = layer;
    (void)test;
    return true;
}

// For the renderer (zelda_skin.c): P2's position while its actor exists (false otherwise). Game thread writes, render thread reads: a few stale words are harmless.
// (render thread, nvn/render_thread.h: it gets the position as it was when the frame it draws was queued)
#include "../nvn/render_thread.h"
static struct { bool ok; float pos[3]; } g_p2pos_sh[2];
RTHR_SHARE_CTOR(g_p2pos_sh, false)
static bool partner_link_pos_live(float pos[3]);
static void p2pos_capture(void) { g_p2pos_sh[0].ok = partner_link_pos_live(g_p2pos_sh[0].pos); }
__attribute__((constructor)) static void p2pos_capture_ctor(void) { rthr_capture(p2pos_capture); }
bool rt_partner_link_pos(float pos[3]) {
    if (!rthr_render()) return partner_link_pos_live(pos);
    if (g_p2pos_sh[1].ok) memcpy(pos, g_p2pos_sh[1].pos, 12);
    return g_p2pos_sh[1].ok;
}
static bool partner_link_pos_live(float pos[3]) {
    uint64_t a = g_p2.actor;
    if (!a) return false;
    for (int i = 0; i < 3; i++) { uint32_t u = rd32(a + A_POSITION + 4 * i); memcpy(&pos[i], &u, 4); if (!isfinite(pos[i])) return false; }
    return true;
}

// (the developer modes' second Link, LARECOMP_COOP_AVATAR=link2 / zelda-link: the actors, the pad object and the global pages copied belong to the boot that made them)
RT_ON_RESET(partner_link_actors_reset) {
    g_p2.actor = g_p2.link1 = 0, g_p2.spawn_frame = 0, memset(g_p2.stage, 0, sizeof g_p2.stage);
    g_pad = 0, g_zpup = 0, g_g2_init = 0, g_link1_seen = 0, g_p2hp = -1;
}
