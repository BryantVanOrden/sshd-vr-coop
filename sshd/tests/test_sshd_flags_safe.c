/* test_sshd_flags_safe.c - the flag-sync safeguards (sshd/coop/sshd_flags.[ch]), ideas from ss-coop's flag_sync.py (CC0):
 *   - a receiver replays exactly the flags that changed (two players setting different bits of one word both keep theirs),
 *   - the mass-clear brake (outgoing: a burst of clears is not sent; incoming: held until confirmed; sets always pass),
 *   - snapshots (the full state of a set, sets only) for a reconnect / after a load: only for the stage the receiver is in, chunked, resumable,
 *   - RESYNC requests, and a connection change forgets held clears. Two simulated games in memory, a fake clock. */
#include <stdio.h>
#include <string.h>

#include "../coop/sshd_flags.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t g_clock;
typedef struct Game Game;
struct Game {
    char stage[SSHD_STAGE8];
    uint16_t story[256];
    uint16_t scene[8];       /* the live scene words of my stage: bit-exact like the runtime's or_bits */
    SshdFlagSync sync;
    Game *peer;
    bool hold;               /* test: do not deliver (the partner's game is "busy"), collect instead */
    uint8_t q[64][96]; int ql[64], qt[64], nq;
    int sent, refuse_after;  /* refuse_after > 0: the n-th send fails */
    char log[8][200]; int nlog;
};
static bool g_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u;
    if (g->refuse_after && g->sent >= g->refuse_after) return false;
    g->sent++;
    if (g->hold) { memcpy(g->q[g->nq], d, (size_t)len), g->ql[g->nq] = len, g->qt[g->nq++] = type; return true; }
    sshd_flags_on_event(&g->peer->sync, type, d, len);
    return true;
}
static void deliver(Game *g) { for (int i = 0; i < g->nq; i++) sshd_flags_on_event(&g->peer->sync, (uint16_t)g->qt[i], g->q[i], g->ql[i]); g->nq = 0; }
static void g_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) {
    Game *g = u;
    if (set == SSHD_FS_STORY) g->story[id] = v;
    else if (set == SSHD_FS_SCENE) g->scene[id / 16] = v ? (uint16_t)(g->scene[id / 16] | (1u << (id % 16))) : (uint16_t)(g->scene[id / 16] & ~(1u << (id % 16)));
}
static bool g_in(void *u, const char st[8]) { return !strncmp(((Game *)u)->stage, st, 8); }
static uint64_t g_now(void *u) { (void)u; return g_clock; }
static void g_log(void *u, const char *l) { Game *g = u; if (g->nlog < 8) snprintf(g->log[g->nlog++], 200, "%s", l); }

static void mk(Game *g, Game *peer, const char *stage) {
    memset(g, 0, sizeof *g);
    g->peer = peer;
    snprintf(g->stage, sizeof g->stage, "%s", stage);
    SshdFlagHooks h = {g_apply, NULL, NULL, g_in, g_send, g, g_now, g_log};
    sshd_flags_init(&g->sync, &h, true);
    sshd_flags_stage_changed(&g->sync, stage);
}
static void local_scene(Game *g, int id, int v) {
    g->scene[id / 16] = v ? (uint16_t)(g->scene[id / 16] | (1u << (id % 16))) : (uint16_t)(g->scene[id / 16] & ~(1u << (id % 16)));
    sshd_flags_local_change(&g->sync, SSHD_FS_SCENE, g->stage, (uint16_t)id, (uint16_t)v);
    sshd_flags_flush(&g->sync);
}

static void test_exact_bits(void) {
    Game a, b;
    mk(&a, &b, "F000"), mk(&b, &a, "F000");
    a.hold = b.hold = true;                     /* both set a different bit of word 2 before either arrives */
    local_scene(&a, 2 * 16 + 3, 1);
    local_scene(&b, 2 * 16 + 5, 1);
    deliver(&a), deliver(&b);
    CHECK(a.scene[2] == ((1u << 3) | (1u << 5)) && b.scene[2] == ((1u << 3) | (1u << 5)));
    /* one clears its bit: only that bit changes at the partner, the other keeps its own */
    a.hold = false, b.hold = false;
    local_scene(&a, 2 * 16 + 3, 0);
    CHECK(b.scene[2] == (1u << 5) && a.scene[2] == (1u << 5));
    b.scene[2] |= 1u << 9;                      /* a bit only B has: a clear of bit 5 must not touch it */
    local_scene(&a, 2 * 16 + 5, 0);
    CHECK(b.scene[2] == (1u << 9));
}

static void test_brake_out(void) {
    Game a, b;
    mk(&a, &b, "F000"), mk(&b, &a, "F000");
    for (int i = 0; i < 20; i++) a.story[i] = b.story[i] = 1;
    g_clock = 10000;
    for (int i = 0; i < 3; i++) sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "", (uint16_t)i, 0), g_clock += 100;
    sshd_flags_flush(&a.sync);                  /* 3 clears in 300 ms: play, they go */
    CHECK(b.story[0] == 0 && b.story[1] == 0 && b.story[2] == 0 && a.sync.brake_tx == 0);
    g_clock = 20000;
    for (int i = 3; i < 12; i++) sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "", (uint16_t)i, 0), g_clock += 50;
    sshd_flags_flush(&a.sync);                  /* a reset: 9 clears in 450 ms */
    for (int i = 3; i < 12; i++) CHECK(b.story[i] == 1);
    CHECK(a.sync.brake_tx >= 1 && a.nlog == 1);
    /* the burst took back the 3 that were queued before it tripped; sets in the meantime still pass */
    sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "", 100, 1);
    sshd_flags_flush(&a.sync);
    CHECK(b.story[100] == 1);
    /* later, quiet: a single clear goes again */
    g_clock += 5000;
    sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "", 15, 0);
    sshd_flags_flush(&a.sync);
    CHECK(b.story[15] == 0);
}

static void send_clears(Game *from, int first, int n, int set_extra) {
    SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
    uint8_t buf[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];
    for (int i = 0; i < n; i++) c[i].id = (uint16_t)(first + i), c[i].value = 0;
    if (set_extra) c[n].id = 200, c[n].value = 1, n++;
    int len = sshd_flags_encode(SSHD_FS_STORY, "", c, n, buf);
    sshd_flags_on_event(&from->peer->sync, SSHD_EV_FLAGS, buf, len);
}
static void test_brake_in(void) {
    Game a, b;
    mk(&a, &b, "F000"), mk(&b, &a, "F000");
    for (int i = 0; i < 40; i++) b.story[i] = 1;
    g_clock = 50000;
    send_clears(&a, 0, 3, 0);                   /* 3: below the brake */
    CHECK(b.story[0] == 0 && b.story[2] == 0 && sshd_flags_held_count(&b.sync) == 0);
    g_clock += 3000;
    send_clears(&a, 10, 6, 1);                  /* 6 in one event + a set: the clears are held, the set applies */
    CHECK(b.story[10] == 1 && b.story[15] == 1 && sshd_flags_held_count(&b.sync) == 6 && b.story[200] == 1);
    CHECK(b.nlog == 1 && b.sync.brake_rx == 6);
    g_clock += 400;
    send_clears(&a, 20, 1, 0);                  /* the burst is still going: this one is held too */
    CHECK(b.story[20] == 1 && sshd_flags_held_count(&b.sync) == 7);
    int n = sshd_flags_held_confirm(&b.sync);   /* the owner confirms: all applied */
    CHECK(n == 7 && b.story[10] == 0 && b.story[15] == 0 && b.story[20] == 0 && sshd_flags_held_count(&b.sync) == 0);
    /* discard instead */
    for (int i = 0; i < 40; i++) b.story[i] = 1;
    g_clock += 10000;
    send_clears(&a, 0, 5, 0);
    CHECK(sshd_flags_held_count(&b.sync) == 5 && b.story[0] == 1);
    CHECK(sshd_flags_held_discard(&b.sync) == 5 && b.story[0] == 1 && sshd_flags_held_count(&b.sync) == 0);
    /* a reconnect forgets what was held */
    g_clock += 10000;
    send_clears(&a, 0, 5, 0);
    CHECK(sshd_flags_held_count(&b.sync) == 5);
    sshd_flags_connection_changed(&b.sync, true);
    CHECK(sshd_flags_held_count(&b.sync) == 0 && sshd_flags_held_confirm(&b.sync) == 0 && b.story[0] == 1);
    /* quiet again: a single clear applies at once */
    g_clock += 10000;
    send_clears(&a, 7, 1, 0);
    CHECK(b.story[7] == 0);
}

static void test_snapshot(void) {
    Game a, b, c;
    mk(&a, &b, "F000"), mk(&b, &a, "F000"), mk(&c, &a, "F001");
    a.scene[0] = 0x8001, a.scene[3] = 0x0100, a.scene[7] = 0x00f0;   /* ids 0, 15, 56, 116..119 */
    sshd_flags_add_pickup(&a.sync, "F000", 15);                         /* a pickup: per player, never in a snapshot */
    sshd_flags_add_pickup(&b.sync, "F000", 15);
    int cur = 0;
    CHECK(sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", a.scene, 8, 0, 0, &cur, 0) && cur == 128);
    CHECK(b.scene[0] == 0x0001 && b.scene[3] == 0x0100 && b.scene[7] == 0x00f0 && b.sync.rx_flags == 6);
    /* the same snapshot to a game in another stage: dropped, not queued */
    Game *oldpeer = a.peer;
    a.peer = &c;
    cur = 0;
    CHECK(sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", a.scene, 8, 0, 0, &cur, 0));
    CHECK(c.scene[0] == 0 && c.sync.n_pend == 0 && c.sync.snap_rx_dropped == 1);
    a.peer = oldpeer;
    /* ids at or above id_limit are not sent (the temporary flags) */
    memset(b.scene, 0, sizeof b.scene), cur = 0;
    CHECK(sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", a.scene, 8, 0, 100, &cur, 0));
    CHECK(b.scene[7] == 0 && b.scene[3] == 0x0100);
    /* chunked: 90 set bits, 2 events per call, resumable; a refused send keeps the cursor */
    uint16_t w[8];
    memset(w, 0xff, sizeof w);
    memset(b.scene, 0, sizeof b.scene);
    a.sent = 0;
    cur = 0;
    int calls = 0;
    while (!sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", w, 8, 0, 0, &cur, 2) && calls < 20) calls++;
    CHECK(calls == 3 && cur == 128);            /* 127 flags (the pickup id 15 is skipped) = 7 events of 21 -> 3 full calls + the last */
    CHECK(b.scene[0] == 0xffff - 0x8000 && b.scene[5] == 0xffff && b.scene[7] == 0xffff);
    memset(b.scene, 0, sizeof b.scene);
    a.sent = 0, a.refuse_after = 2, cur = 0;
    CHECK(!sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", w, 8, 0, 0, &cur, 0) && cur > 0 && cur < 128);
    int stuck = cur;
    a.refuse_after = 0;
    CHECK(sshd_flags_send_snapshot(&a.sync, SSHD_FS_SCENE, "F000", w, 8, 0, 0, &cur, 0) && cur == 128 && stuck > 0 && b.scene[5] == 0xffff && b.scene[0] == 0x7fff);
    /* a snapshot carries sets only: an entry with value 0 is ignored */
    SshdFlagChange ch = {5, 0};
    uint8_t buf[SSHD_FLAGS_HDR + 4];
    int len = sshd_flags_encode(SSHD_FS_SCENE, "F000", &ch, 1, buf);
    buf[3] = SSHD_FLAGS_F_SNAPSHOT;
    CHECK(sshd_flags_event_flags(buf, len) == SSHD_FLAGS_F_SNAPSHOT);
    sshd_flags_on_event(&b.sync, SSHD_EV_FLAGS, buf, len);
    CHECK(b.scene[0] & (1u << 5));
    /* a plain event (no snapshot bit) for another stage is still queued as before */
    len = sshd_flags_encode(SSHD_FS_SCENE, "F000", &ch, 1, buf);
    ch.value = 1, len = sshd_flags_encode(SSHD_FS_SCENE, "F000", &ch, 1, buf);
    sshd_flags_on_event(&c.sync, SSHD_EV_FLAGS, buf, len);
    CHECK(c.sync.n_pend == 1);
}

static void test_resync(void) {
    Game a, b;
    mk(&a, &b, "F000"), mk(&b, &a, "F000");
    CHECK(!sshd_flags_take_resync(&b.sync));
    CHECK(sshd_flags_request_resync(&a.sync, 1));
    CHECK(sshd_flags_take_resync(&b.sync) && !sshd_flags_take_resync(&b.sync) && b.sync.resync_rx == 1);
    /* malformed / disabled */
    uint8_t bad[3] = {1, 0, 0};
    CHECK(!sshd_flags_on_event(&b.sync, SSHD_EV_RESYNC, bad, 3));
    sshd_flags_request_resync(&a.sync, 0);
    sshd_flags_connection_changed(&b.sync, false);
    CHECK(!sshd_flags_take_resync(&b.sync));
    SshdFlagSync off;
    sshd_flags_init(&off, NULL, false);
    CHECK(!sshd_flags_request_resync(&off, 0));
}

static void test_no_clock(void) {
    /* without a clock the brake counts one batch (one event / one flush) at a time */
    Game a, b;
    mk(&a, &b, "F000"), mk(&b, &a, "F000");
    a.sync.h.now_ms = NULL, b.sync.h.now_ms = NULL;
    for (int i = 0; i < 40; i++) b.story[i] = 1;
    send_clears(&a, 0, 2, 0);
    send_clears(&a, 2, 2, 0);
    send_clears(&a, 4, 2, 0);                   /* 2 per event, never 4 in one: all apply */
    CHECK(b.story[5] == 0 && sshd_flags_held_count(&b.sync) == 0);
    send_clears(&a, 10, 5, 0);
    CHECK(sshd_flags_held_count(&b.sync) == 5 && b.story[10] == 1);
}

/* The bosses that stay per player: what the partner's win sets is kept back while I still have the fight. */
static int g_mine(void *u, uint16_t id) { return ((Game *)u)->story[id % 256 == id ? id : 0]; }
static uint16_t g_big[1024];   /* story flags above 255 (Moldarach 812) */
static int g_story_of(void *u, uint16_t id) { Game *g = u; return id < 256 ? g->story[id] : id < 1024 ? g_big[id] : 0; }
static void boss_game(Game *g, Game *peer, const char *stage) {
    mk(g, peer, stage);
    g->sync.h.my_story = g_story_of;
    sshd_flags_story_gate(&g->sync, false);   /* the boss rule by itself (with the story steps on, a win's milestone flag is never taken from the partner anyway: test_sshd_story.c) */
}
static void from_partner_story(Game *me, uint16_t id) {
    SshdFlagChange c = {id, 1};
    uint8_t b[SSHD_FLAGS_HDR + 4];
    int n = sshd_flags_encode(SSHD_FS_STORY, "", &c, 1, b);
    sshd_flags_on_event(&me->sync, SSHD_EV_FLAGS, b, n);
}
static void from_partner_scene(Game *me, const char *stage, uint16_t id) {
    SshdFlagChange c = {id, 1};
    uint8_t b[SSHD_FLAGS_HDR + 4];
    int n = sshd_flags_encode(SSHD_FS_SCENE, stage, &c, 1, b);
    sshd_flags_on_event(&me->sync, SSHD_EV_FLAGS, b, n);
}
static void test_boss_rule(void) {
    Game a, b;
    (void)g_mine;
    /* during my fight: the arena's scene flags and the win's story flag are kept back; other flags pass */
    boss_game(&a, &b, "F401"), boss_game(&b, &a, "F401");
    a.story[143] = 1;                                 /* my first fight has started */
    from_partner_scene(&a, "F401", 5), from_partner_story(&a, 131), from_partner_story(&a, 149), from_partner_story(&a, 60);
    CHECK(a.scene[0] == 0 && a.story[131] == 0 && a.story[149] == 0 && a.story[60] == 1 && a.sync.boss_held == 3);
    /* a death and retry, leaving and coming back, a reload, a disconnect: nothing is stored, my own flags decide again */
    sshd_flags_stage_changed(&a.sync, "F000"), sshd_flags_stage_changed(&a.sync, "F401");
    sshd_flags_connection_changed(&a.sync, false), sshd_flags_connection_changed(&a.sync, true);
    from_partner_scene(&a, "F401", 5), from_partner_story(&a, 131);
    CHECK(a.scene[0] == 0 && a.story[131] == 0);
    /* a flag queued for a stage I am not in is judged when it would be applied */
    boss_game(&a, &b, "F000");
    a.story[143] = 1;
    from_partner_scene(&a, "F401", 6);
    snprintf(a.stage, sizeof a.stage, "F401"), sshd_flags_stage_changed(&a.sync, "F401");
    CHECK(a.scene[0] == 0 && a.sync.boss_held == 1);
    /* a shared stage is not held before my fight has started */
    boss_game(&a, &b, "F401");
    from_partner_scene(&a, "F401", 5);
    CHECK(a.scene[0] == 1u << 5);
    /* a player who had won before the session: nothing is kept back */
    boss_game(&a, &b, "F401");
    a.story[143] = a.story[131] = 1;
    from_partner_scene(&a, "F401", 5), from_partner_story(&a, 131), from_partner_story(&a, 149);
    CHECK(a.scene[0] == 1u << 5 && a.story[149] == 1 && a.sync.boss_held == 0);
    /* my own win: the partner is asked for its state again, and it is taken */
    boss_game(&a, &b, "F023"), boss_game(&b, &a, "F023");
    from_partner_story(&a, 200);
    CHECK(a.story[200] == 0 && a.sync.boss_held == 1);
    a.story[200] = 1;
    sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "F023", 200, 1), sshd_flags_flush(&a.sync);
    CHECK(sshd_flags_take_resync(&b.sync));
    from_partner_scene(&a, "F023", 9);
    CHECK(a.scene[0] == 1u << 9);
    /* "go on without it": asked again, then taken; a boss-only arena is held whenever the fight is pending */
    boss_game(&a, &b, "B300"), boss_game(&b, &a, "B300");
    memset(g_big, 0, sizeof g_big);
    from_partner_scene(&a, "B300", 3), from_partner_story(&a, 812);
    CHECK(a.scene[0] == 0 && a.sync.boss_held == 2);
    sshd_flags_boss_wait(&a.sync, false);
    CHECK(sshd_flags_take_resync(&b.sync));
    from_partner_scene(&a, "B300", 3);
    CHECK(a.scene[0] == 1u << 3 && a.sync.boss_held == 0);
    /* a shared-health boss: while mine stands the partner's win waits, and everything is applied when mine is gone */
    boss_game(&a, &b, "B200");
    sshd_flags_fight(&a.sync, "B200");
    from_partner_scene(&a, "B200", 36), from_partner_story(&a, 100), from_partner_story(&a, 100);
    CHECK(a.scene[2] == 0 && a.story[100] == 0 && a.sync.n_keep == 2);
    sshd_flags_fight(&a.sync, "B200");
    CHECK(a.sync.n_keep == 2);
    sshd_flags_fight(&a.sync, NULL);                  /* my own blow, or I left the room */
    CHECK(a.scene[2] == 1u << 4 && a.story[100] == 1 && a.sync.n_keep == 0);
    /* without the hook (older callers) nothing changes */
    mk(&a, &b, "B300");
    from_partner_scene(&a, "B300", 3);
    CHECK(a.scene[0] == 1u << 3);
}

int main(void) {
    test_boss_rule();
    test_exact_bits();
    test_brake_out();
    test_brake_in();
    test_snapshot();
    test_resync();
    test_no_clock();
    printf("%s: test_sshd_flags_safe (%d checks, %d failed)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
