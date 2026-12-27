/* test_sshd_story_sim.c - two players, each a small model of the game, with the REAL flag router (sshd/coop/sshd_flags.c, sshd_story.c) between them.
 *
 * The model of the story: the 44 milestones of sshd_story.c, each step made of three events a game has to play in its own stage:
 *   talk   someone asks for something (needs the step before; sets a chain flag)
 *   deed   the thing asked for: either a CUTSCENE TRIGGER (starts only while its scene flag, a real (stage, id) of sshd_story_event_mark, is unset) or an
 *          ENCOUNTER (starts only while its enemy flag is unset: the thing is gone once somebody beat it in this world)
 *   scene  ends the step: the milestone flag(s), a "tail" chain flag set after it (the next step's talk needs it, as the Fi chase needs #32), sometimes a key item
 * The flag numbers inside a step are made up; the real chain of the game is far longer and only partly known (coop-story-design.md, "The story as data").
 *
 * A run is a list of random actions (seeded) on two games: play, walk, save, die / reload, quit, come back, late join, packets held back and delivered later,
 * lost on a disconnect, rupees, a side quest; then an end phase in which both just play on. What must hold:
 *   1 NOBODY STUCK   every player reaches the end. A player whose next request cannot be done any more (the partner did it) may take the step over
 *                    (sshd_flags_take_over, or a reload of their own save); needing anything more is a failure
 *   2 NO REPEAT      a game never plays an event whose flag it already has, and its story step never falls without a load
 *   3 OWN STEP       a partner's main-story flag or cutscene mark reaches my game only when my step is past the step it was set in, or by my take-over
 *   4 ITEMS          a key item a step needs is there; no quest reward twice
 *   6 THE OWNER'S CASE  whenever a player would be asked for something the pair has already done (the partner is further on), ONE action gets them out: the
 *                    take-over, or "Join" when the partner is more than SSHD_STORY_FAR steps on
 *   5 SAME END       both finish with the same story; rupees equal when nobody reloaded or dropped out
 * On a failure the action list is cut down to the shortest one that still fails, and printed.
 *
 *   test_sshd_story_sim [seeds] [--chaos]      (--chaos also reorders and drops packets inside a connection, which the transport does not do)
 *   test_sshd_story_sim --seed <n>             one seed, with its actions printed */
#include "../coop/sshd_flags.h"
#include "../coop/sshd_story.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STEPS SSHD_STORY_MAX_STEP
#define EV (STEPS * 3)
#define NSCENE 8          /* stages that carry flags in the model */
#define NETQ 2048

static const struct { char stage[8]; uint8_t id; } TAGS[STEPS / 2] = {
    {"F000", 131}, {"F200", 16}, {"F300", 55}, {"F300_1", 6}, {"F302", 16}, {"F303", 105}, {"F100_1", 19}, {"F100", 31}, {"F103", 9}, {"F103", 24}, {"F202", 34},
    {"F202", 36}, {"F102", 47}, {"F102", 41}, {"F201_3", 96}, {"F101", 30}, {"F400", 27}, {"F009r", 87}, {"F002r", 9}, {"F201_2", 61}, {"F102", 44}, {"F200", 57},
};
typedef struct {
    uint16_t story[SSHD_STORY_IDS];
    uint8_t scene[EV], enemy[STEPS];   /* scene[k]: the trigger flag of step k's deed; enemy[k]: its encounter */
    uint8_t item[512];
    int rupees, crystals;
} Save;

typedef struct Game {
    int me;
    SshdFlagSync sync;
    Save live, saved;
    int stage;                 /* the step whose stage I am in (a stage per step) */
    bool up, on;               /* connected / the game is running */
    int step_seen;             /* highest step this save lineage reached */
    bool gate, legacy, taking;
    int loads, takeovers;
    uint8_t noted[SSHD_STORY_IDS];   /* rewards handled: the runtime keeps them in a file beside the save, across restarts */
} Game;

typedef struct { uint16_t type, len; uint8_t d[112]; } Pkt;
static struct { Pkt q[NETQ]; int head, n; } net[2];   /* net[i]: on the way to game i */
static Game G[2];
static const char *g_fail;
static int g_fail_who;
static bool g_chaos, g_verbose;
static bool g_apart;   /* --apart: one adventure (marked at the start), then one player runs far ahead of the other before the random play */
static bool g_world;   /* --world: an encounter's enemies are a SHARED one-time flag (else each game's own, as the runtime's "all enemies dead" tags are) */
static void dump(const char *what);
static unsigned long g_need_takeover, g_need_reload, g_asked, g_joined;

static void fail(int who, const char *why) { if (!g_fail) { g_fail = why, g_fail_who = who; if (g_verbose) dump(why); } }

/* ---- the model's flags */
static uint16_t chain_id(int k, int which) { return (uint16_t)(900 + k * 3 + which); }   /* 0 asked, 1 done, 2 tail */
static void mile(int k, uint16_t ids[3], int *n) { *n = sshd_story_step_flags(k, ids, NULL, NULL); }
static int step_of(const Save *s) {
    int k = 0;
    for (; k < STEPS; k++) { uint16_t ids[3]; int n; mile(k, ids, &n); for (int i = 0; i < n; i++) if (!s->story[ids[i]]) return k; }
    return k;
}
static uint16_t step_item(int k) { return k % 5 == 2 ? (uint16_t)(k == 2 ? 11 : k == 7 ? 52 : k == 12 ? 92 : k == 17 ? 16 : k == 22 ? 68 : k == 27 ? 138 : k == 32 ? 98 : k == 37 ? 180 : 95) : 0; }
static const char *stage_name(int k, char buf[8]) {
    if (k % 2 == 0 && k / 2 < STEPS / 2) { memcpy(buf, TAGS[k / 2].stage, 8); return buf; }
    snprintf(buf, 8, "S%02d", k); return buf;
}
static uint16_t scene_id(int k) { return k % 2 == 0 ? TAGS[k / 2].id : 0; }

static void dump(const char *what) {
    for (int i = 0; i < 2; i++) {
        Game *g = &G[i];
        int k = step_of(&g->live);
        printf("  [%s] player %d: step %d (saved %d) partner_step %d held %d marks %d on %d up %d", what, i, k, step_of(&g->saved), g->sync.partner_step, g->sync.n_story_held, g->sync.n_mark, g->on, g->up);
        if (k < STEPS) printf(" | step %d: tail-before %d asked %d done %d scene %d enemy %d item %d", k, k ? g->live.story[chain_id(k - 1, 2)] : 1, g->live.story[chain_id(k, 0)], g->live.story[chain_id(k, 1)], g->live.scene[k], g->live.enemy[k], k && step_item(k - 1) ? g->live.item[step_item(k - 1)] : -1);
        printf("\n");
    }
}

/* ---- hooks */
static int h_my(void *u, uint16_t id) { Game *g = u; return id < SSHD_STORY_IDS ? g->live.story[id] : -1; }
static int h_item(void *u, uint16_t id) { Game *g = u; return id < 512 ? g->live.item[id] : -1; }
static bool h_in_stage(void *u, const char st[8]) { Game *g = u; char b[8] = {0}; return g->on && !strncmp(stage_name(g->stage, b), st, 7); }
static uint64_t h_clock(void *u) { (void)u; static uint64_t t; return t += 700; }
static bool h_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u, *p = &G[!g->me];
    if (!g->up || !p->up || !g->on || !p->on) return false;
    if (net[p->me].n == NETQ) { fail(g->me, "test queue full"); return false; }
    Pkt *k = &net[p->me].q[(net[p->me].head + net[p->me].n++) % NETQ];
    k->type = type, k->len = (uint16_t)len;
    memcpy(k->d, d, (size_t)len);
    if (g->legacy) { if (type == SSHD_EV_STEP) net[p->me].n--; if (type == SSHD_EV_FLAGS) k->d[3] &= 1; }
    return true;
}
static void h_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) {
    Game *g = u;
    int mine = step_of(&g->live);
    if (set == SSHD_FS_STORY) {
        /* invariant 3: which step does this flag belong to? */
        int belongs = -1;
        if (id >= 900 && id < 900 + 3 * STEPS) belongs = (id - 900) / 3; else belongs = sshd_story_milestone_step(id);
        if (g->gate && !g->taking && !G[!g->me].legacy && belongs >= 0 && v && !(mine > belongs)) {
            if (g_verbose) printf("  flag #%u=%u, my step %d\n", id, v, mine);
            fail(g->me, "a partner's main-story flag was applied before my own step");
        }
        g->live.story[id] = v;
        sshd_flags_applied_story(&g->sync, id, v, v, &(uint16_t){0});
    } else if (set == SSHD_FS_SCENE || set == SSHD_FS_ENEMY) {
        for (int k = 0; k < STEPS; k++) {
            char b[8] = {0};
            if (set == SSHD_FS_SCENE && k % 2 == 0 && id == scene_id(k) && !strncmp(st, stage_name(k, b), 7)) {
                if (g->gate && !g->taking && !G[!g->me].legacy && v && mine < k) fail(g->me, "a cutscene mark of a step ahead of me was applied");
                g->live.scene[k] = (uint8_t)v;
            }
            if (set == SSHD_FS_ENEMY && k % 2 == 1 && id == 100 + k) g->live.enemy[k] = (uint8_t)v;
        }
        sshd_flags_local_change(&g->sync, set, st, id, v);   /* (the watcher's echo: consumed by the suppression) */
    }
}
static void h_grant(void *u, uint16_t item, uint16_t count) {
    Game *g = u;
    (void)count;
    if (item == 35) { g->live.crystals++; return; }
    if (item < 512) {
        g->live.item[item] = 1;
        sshd_flags_local_item(&g->sync, item, 0, 1);   /* (the watcher sees the item flag: must not bounce back) */
    }
}
static void h_wallet(void *u, int32_t d) { Game *g = u; g->live.rupees += d; }
static bool h_backup(void *u) { (void)u; return true; }
static void h_note(void *u, uint16_t f) { Game *g = u; if (f < SSHD_STORY_IDS) g->noted[f] = 1; }

/* ---- what the runtime does around the router (runtime/coop/coop_flags.c) */
static void send_full(Game *g) {
    SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
    int n = 0;
    for (int i = 0; i <= SSHD_STORY_IDS; i++) {
        if (i < SSHD_STORY_IDS && g->live.story[i] && sshd_flag_route(&g->sync, SSHD_FS_STORY, "", (uint16_t)i) == SSHD_ROUTE_SHARED) c[n].id = (uint16_t)i, c[n++].value = g->live.story[i];
        if (n == SSHD_FLAGS_PER_EVENT || (i == SSHD_STORY_IDS && n)) {
            uint8_t b[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];
            int len = sshd_flags_encode(SSHD_FS_STORY, "", c, n, b);
            sshd_flags_stamp_step(&g->sync, b);
            h_send(g, SSHD_EV_FLAGS, b, len);
            n = 0;
        }
    }
    uint16_t own[64];
    int no = 0;
    for (int i = 0; i < g->sync.n_mirror; i++) if (g->live.item[g->sync.mirror_items[i]]) own[no++] = g->sync.mirror_items[i];
    if (no) sshd_flags_send_owned(&g->sync, own, no);
    /* snapshots: the scene flags of my stage, the enemy flags */
    uint16_t w[16] = {0};
    char b[8] = {0};
    stage_name(g->stage, b);
    if (g->stage % 2 == 0 && g->stage < STEPS && g->live.scene[g->stage]) w[scene_id(g->stage) / 16] |= (uint16_t)(1u << (scene_id(g->stage) % 16));
    int cur = 0;
    sshd_flags_send_snapshot(&g->sync, SSHD_FS_SCENE, b, w, 16, 0, 256, &cur, 0);
    uint16_t en[10] = {0};
    for (int k = 1; k < STEPS; k += 2) if (g_world && g->live.enemy[k]) en[(100 + k) / 16] |= (uint16_t)(1u << ((100 + k) % 16));
    cur = 0;
    sshd_flags_send_snapshot(&g->sync, SSHD_FS_ENEMY, "", en, 10, 0, 0, &cur, 0);
}
static void tick(Game *g) {   /* one calm frame */
    if (!g->on) return;
    sshd_flags_flush(&g->sync);
    sshd_flags_story_update(&g->sync);
    if (g->up && sshd_flags_take_resync(&g->sync)) send_full(g);
    sshd_flags_story_release(&g->sync);
    sshd_flags_wallet_poll(&g->sync, (uint32_t)g->live.rupees);
    int now = step_of(&g->live);
    if (now < g->step_seen) fail(g->me, "a story step was lost without a load");
    g->step_seen = now;
}
static void deliver(int to, int max, unsigned *rng) {
    Game *g = &G[to];
    for (int i = 0; i < max && net[to].n && g->on && g->up; i++) {
        if (g_chaos && net[to].n > 1 && rng) {
            *rng = *rng * 1103515245u + 12345u;
            if ((*rng >> 16) % 8 == 0) { Pkt t = net[to].q[net[to].head]; net[to].q[net[to].head] = net[to].q[(net[to].head + 1) % NETQ]; net[to].q[(net[to].head + 1) % NETQ] = t; }
            if ((*rng >> 8) % 32 == 0) { net[to].head = (net[to].head + 1) % NETQ, net[to].n--; continue; }
        }
        Pkt p = net[to].q[net[to].head];
        net[to].head = (net[to].head + 1) % NETQ, net[to].n--;
        sshd_flags_on_event(&g->sync, p.type, p.d, p.len);
        if (p.type == SSHD_EV_GRANT) { max++; continue; }   /* (a grant and the flags of its quest leave in one frame: the game takes both before it runs on) */
        tick(g);
    }
}
static void settle(void) { for (int i = 0; i < 40 && (net[0].n || net[1].n); i++) deliver(0, 64, NULL), deliver(1, 64, NULL); tick(&G[0]), tick(&G[1]); }
static void enter_stage(Game *g, int k) {
    g->stage = k;
    char b[8] = {0};
    sshd_flags_stage_changed(&g->sync, stage_name(k, b));
    if (g->up) sshd_flags_request_resync(&g->sync, 2);
}
static void router_init(Game *g) {
    SshdFlagHooks h = {h_apply, h_grant, h_wallet, h_in_stage, h_send, g, h_clock, NULL, h_my, h_item, h_note, h_backup};
    sshd_flags_init(&g->sync, &h, true);
    sshd_flags_story_gate(&g->sync, g->gate);
    static const uint16_t items[] = {11, 52, 92, 16, 68, 138, 98, 180, 95};
    for (size_t i = 0; i < sizeof items / sizeof items[0]; i++) sshd_flags_add_mirror_item(&g->sync, items[i]);
    sshd_flags_add_reward(&g->sync, 387, 35, 1);
    for (int i = 0; i < SSHD_STORY_IDS; i++) if (g->noted[i]) sshd_flags_reward_mark(&g->sync, (uint16_t)i);
    sshd_flags_wallet_reset(&g->sync, (uint32_t)g->live.rupees);
}
/* the runtime says which adventure its file is when the file is in play; the mark is kept beside the save */
static uint64_t g_mark[2];
static unsigned g_nonce;
static void identify(Game *g) {
    if (G[0].legacy || G[1].legacy) return;
    sshd_flags_adv_identity(&g->sync, g_mark[g->me], ++g_nonce);
}
static void adventure_check(void) {
    for (int i = 0; i < 2; i++) {
        if (!G[i].on) continue;
        if (G[i].sync.adv == SSHD_ADV_OTHER) fail(i, "one adventure was taken for two");
        if (G[i].sync.adv == SSHD_ADV_SAME) g_mark[i] = G[i].sync.adv_mark;
    }
}
static void connect_both(void) {
    for (int i = 0; i < 2; i++) G[i].up = G[i].on;
    if (!G[0].on || !G[1].on) return;
    for (int i = 0; i < 2; i++) sshd_flags_connection_changed(&G[i].sync, true);
    for (int i = 0; i < 2; i++) identify(&G[i]);
    settle();
    adventure_check();
    for (int i = 0; i < 2; i++) sshd_flags_story_update(&G[i].sync), send_full(&G[i]);
}
static void disconnect(void) {
    net[0].n = net[1].n = 0;   /* what was on the way is lost */
    for (int i = 0; i < 2; i++) G[i].up = false, sshd_flags_connection_changed(&G[i].sync, false);
}
static void load_save(Game *g) {
    g->live = g->saved;
    g->loads++;
    g->step_seen = step_of(&g->live);
    sshd_flags_story_loaded(&g->sync);
    sshd_flags_wallet_reset(&g->sync, (uint32_t)g->live.rupees);
    enter_stage(g, g->step_seen < STEPS ? g->step_seen : STEPS - 1);
    if (g->up) identify(g), sshd_flags_request_resync(&g->sync, 1);
}

/* ---- playing: the next event of my own game. 1 = played, 0 = nothing left, -1 = it cannot start (asked for something that is gone) */
static int play_one(Game *g) {
    int k = step_of(&g->live);
    if (k >= STEPS) return 0;
    if (g->stage != k) { enter_stage(g, k); tick(g); return 1; }
    char b[8] = {0};
    stage_name(k, b);
    Save *s = &g->live;
    if (k > 0 && !s->story[chain_id(k - 1, 2)]) {   /* the tail of the step before: the same place plays it */
        s->story[chain_id(k - 1, 2)] = 1;
        sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", chain_id(k - 1, 2), 1);
    } else if (!s->story[chain_id(k, 0)]) {
        if (k > 0 && step_item(k - 1) && !s->item[step_item(k - 1)]) { fail(g->me, "the step needs a key item that never came"); return -1; }
        s->story[chain_id(k, 0)] = 1;
        sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", chain_id(k, 0), 1);
    } else if (!s->story[chain_id(k, 1)]) {
        if (k % 2 == 0) {
            if (s->scene[k]) return -1;
            s->scene[k] = 1, s->story[chain_id(k, 1)] = 1;
            sshd_flags_local_change(&g->sync, SSHD_FS_SCENE, b, scene_id(k), 1);
        } else {
            if (s->enemy[k]) return -1;
            s->enemy[k] = 1, s->story[chain_id(k, 1)] = 1;
            if (g_world) sshd_flags_local_change(&g->sync, SSHD_FS_ENEMY, "", (uint16_t)(100 + k), 1);
        }
        sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", chain_id(k, 1), 1);
    } else {
        uint16_t ids[3];
        int n;
        mile(k, ids, &n);
        for (int i = 0; i < n; i++) if (!s->story[ids[i]]) { s->story[ids[i]] = 1; sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", ids[i], 1); }
        uint16_t it = step_item(k);
        if (it && !s->item[it]) { s->item[it] = 1; sshd_flags_local_item(&g->sync, it, 0, 1); }
    }
    tick(g);
    return 1;
}
static void side_quest(Game *g) {   /* Bertie's rattle: one shared side flag, a mirrored reward */
    if (g->live.story[387]) return;
    g->live.story[387] = 1;
    g->live.crystals++;
    sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", 387, 1);
    tick(g);
}

/* "Join <partner> here": the partner's world (its story and world flags) with my own things */
static void join_partner(Game *g) {
    Game *p = &G[!g->me];
    Save mine = g->live;
    g->live = p->live;
    for (int i = 0; i < 512; i++) g->live.item[i] |= mine.item[i];
    g->live.crystals = mine.crystals;
    sshd_flags_story_forget(&g->sync);
    g->saved = g->live;
    load_save(g);
}
/* the reported case (invariant 6) */
static void asked_for_done(Game *g) {
    Game *p = &G[!g->me];
    if (!g->on || !g->up || !p->on || !g->gate || !p->gate || g->legacy || p->legacy) return;
    settle();
    int want = step_of(&p->live);
    if (step_of(&g->live) >= want) return;   /* (nothing I am asked for is done) */
    g_asked++;
    g->taking = true;
    int n = sshd_flags_take_over(&g->sync);
    settle();
    if (n == SSHD_TAKE_FAR && want - step_of(&g->live) > SSHD_STORY_FAR) join_partner(g), g_joined++, settle();
    g->taking = false;
    g->step_seen = step_of(&g->live);
    if (g->step_seen < want) {
        if (g_verbose) printf("  take-over answered %d, my step %d, the partner's %d\n", n, g->step_seen, want);
        fail(g->me, "asked for something the pair has done, and no way out");
    }
}

/* ---- actions */
enum { A_PLAY0, A_PLAY1, A_DELIVER0, A_DELIVER1, A_SAVE0, A_SAVE1, A_LOAD0, A_LOAD1, A_DROP, A_RECONNECT, A_QUIT0, A_QUIT1, A_TAKE0, A_TAKE1, A_WALK0, A_WALK1, A_RUPEE0, A_RUPEE1, A_SIDE0, A_SIDE1, A_ASK0, A_ASK1, A_N };
static const char *const ANAME[] = {"host plays", "guest plays", "packets reach host", "packets reach guest", "host saves", "guest saves", "host dies / reloads", "guest dies / reloads",
    "connection drops", "reconnect", "host quits / starts", "guest quits / starts", "host takes over", "guest takes over", "host walks", "guest walks", "host rupees", "guest rupees",
    "host side quest", "guest side quest",
    "host is asked for what is done", "guest is asked for what is done"};
typedef struct { uint8_t a, arg; } Act;
typedef struct { bool gate[2], legacy[2]; unsigned seed; int n; Act a[600]; } Run;

static const char *run_one(const Run *r) {
    g_fail = NULL;
    memset(net, 0, sizeof net);
    memset(G, 0, sizeof G);
    for (int i = 0; i < 2; i++) {
        G[i].me = i, G[i].gate = r->gate[i], G[i].legacy = r->legacy[i], G[i].on = true;
        router_init(&G[i]);
        enter_stage(&G[i], 0);
    }
    memset(g_mark, 0, sizeof g_mark);
    connect_both();
    if (g_apart) {   /* one of the two plays on alone for a long stretch of the story, then they meet again */
        int w = (int)(r->seed & 1), far = SSHD_STORY_FAR + 1 + (int)(r->seed / 2 % 20);
        disconnect();
        while (step_of(&G[w].live) < far && !g_fail) if (play_one(&G[w]) <= 0) break;
        connect_both();
    }
    unsigned rng = r->seed * 2654435761u + 7;
    int rupee_sum = 0;
    bool clean = true;
    for (int t = 0; t < r->n && !g_fail; t++) {
        int a = r->a[t].a, arg = r->a[t].arg, w = a & 1;
        Game *g = &G[w];
        switch (a) {
        case A_PLAY0: case A_PLAY1: for (int i = 0; i <= arg % 12 && g->on && !g_fail; i++) if (play_one(g) <= 0) break; break;
        case A_DELIVER0: case A_DELIVER1: deliver(w, 1 + arg % 16, &rng); break;
        case A_SAVE0: case A_SAVE1: if (g->on) g->saved = g->live; break;
        case A_LOAD0: case A_LOAD1: if (g->on) clean = false, load_save(g); break;
        case A_DROP: clean = false, disconnect(); break;
        case A_RECONNECT: if (!G[0].up || !G[1].up) connect_both(); break;
        case A_QUIT0: case A_QUIT1:
            clean = false;
            disconnect();
            if (g->on) g->on = false;
            else { g->on = true; router_init(g); g->saved.rupees = g->saved.rupees; load_save(g); }   /* (a new program: the router starts empty) */
            break;
        case A_TAKE0: case A_TAKE1:
            if (g->on && g->up) {
                settle();
                g->taking = true;
                if (sshd_flags_take_over(&g->sync) > 0) g->takeovers++, g->step_seen = step_of(&g->live);
                settle();
                g->taking = false;
            }
            break;
        case A_WALK0: case A_WALK1: if (g->on) enter_stage(g, arg % STEPS), tick(g); break;
        case A_RUPEE0: case A_RUPEE1: if (g->on && g->up) { g->live.rupees += 1 + arg % 20; rupee_sum += 1 + arg % 20; tick(g); } break;
        case A_SIDE0: case A_SIDE1: if (g->on) side_quest(g); break;
        case A_ASK0: case A_ASK1: clean = false; asked_for_done(g); break;
        }
        for (int i = 0; i < 2; i++) if (G[i].live.crystals > 1) fail(i, "a quest reward came twice into one save");
        adventure_check();
    }
    if (g_fail) return g_fail;
    if (clean && !g_chaos) {
        settle();
        for (int i = 0; i < 2; i++) if (G[i].live.rupees != rupee_sum) { fail(i, "the shared wallet is wrong"); return g_fail; }
    }
    /* the end phase: both are here and just play on */
    for (int i = 0; i < 2; i++) if (!G[i].on) { G[i].on = true; router_init(&G[i]); load_save(&G[i]); }
    disconnect();
    connect_both();
    settle();
    for (int round = 0; round < 2000 && !g_fail; round++) {
        bool done = true, moved = false;
        for (int i = 0; i < 2 && !g_fail; i++) {
            Game *g = &G[i];
            int rc = play_one(g);
            deliver(!i, 64, &rng);
            if (rc != 0) done = false;
            if (rc > 0) moved = true;
            if (rc < 0 && !g_fail) {   /* the way out: take the partner's step over, else my own save from before */
                settle();
                g->taking = true;
                int n = sshd_flags_take_over(&g->sync);
                settle();
                g->taking = false;
                if (n > 0 && play_one(g) >= 0) { moved = true, g_need_takeover++; g->step_seen = step_of(&g->live); continue; }
                /* partner behind or nothing held: a reload of my own save brings the thing back if I had not saved since */
                int k = step_of(&g->live);
                Save s = g->saved;
                if (k < STEPS && ((k % 2 == 0 && !s.scene[k]) || (k % 2 == 1 && !s.enemy[k]))) { load_save(g); g_need_reload++; settle(); moved = true; continue; }
                if (!moved) { /* the partner may still be on the way there: let it play first */
                    if (round > 1500) fail(i, "stuck for good: the request cannot be done, nothing to take over, own save no help");
                }
            }
        }
        if (done) break;
    }
    if (g_fail) return g_fail;
    for (int i = 0; i < 2; i++) if (step_of(&G[i].live) < STEPS) { fail(i, "stuck: the story never ends for this player"); return g_fail; }
    settle();
    for (int k = 0; k < STEPS; k++) {
        uint16_t ids[3];
        int n;
        mile(k, ids, &n);
        for (int i = 0; i < n; i++) if (!G[0].live.story[ids[i]] != !G[1].live.story[ids[i]]) { fail(0, "the two finished with different stories"); return g_fail; }
    }
    return g_fail;
}

static void make_run(Run *r, unsigned seed) {
    memset(r, 0, sizeof *r);
    r->seed = seed;
    unsigned x = seed * 747796405u + 2891336453u;
#define RND(n) (x = x * 1664525u + 1013904223u, (x >> 12) % (n))
    int mode = (int)RND(10);
    r->gate[0] = r->gate[1] = true;
    if (mode == 8) r->gate[RND(2)] = false;    /* one side with story steps off */
    if (mode == 9) r->legacy[RND(2)] = true;   /* one side on an older build */
    r->n = 20 + (int)RND(280);
    if (g_apart) r->gate[0] = r->gate[1] = true, r->legacy[0] = r->legacy[1] = false;
    int late = RND(8) == 0 ? (int)RND(r->n) : -1;
    static const uint8_t W[A_N] = {22, 22, 14, 14, 3, 3, 2, 2, 1, 3, 1, 1, 2, 2, 3, 3, 2, 2, 1, 1, 2, 2};
    int total = 0;
    for (int i = 0; i < A_N; i++) total += W[i];
    for (int t = 0; t < r->n; t++) {
        int v = (int)RND(total), a = 0;
        while (v >= W[a]) v -= W[a++];
        r->a[t].a = (uint8_t)a, r->a[t].arg = (uint8_t)RND(256);
    }
    if (late >= 0) r->a[0].a = A_QUIT1, r->a[late].a = A_QUIT1;
#undef RND
}
/* cut actions out while the same failure stays */
static void shrink(Run *r, const char *why) {
    for (int chunk = r->n / 2; chunk >= 1; chunk /= 2)
        for (int at = 0; at + chunk <= r->n;) {
            Run t = *r;
            memmove(t.a + at, t.a + at + chunk, sizeof t.a[0] * (size_t)(t.n - at - chunk));
            t.n -= chunk;
            const char *f = run_one(&t);
            if (f && !strcmp(f, why)) *r = t; else at += chunk;
        }
}
static void print_run(const Run *r) {
    printf("  seed %u, story steps host %s guest %s%s%s, %d actions:\n", r->seed, r->gate[0] ? "on" : "off", r->gate[1] ? "on" : "off", r->legacy[0] ? ", host older build" : "",
           r->legacy[1] ? ", guest older build" : "", r->n);
    for (int i = 0; i < r->n && i < 60; i++) printf("    %2d %s (%d)\n", i, ANAME[r->a[i].a], r->a[i].arg);
}

int main(int argc, char **argv) {
    unsigned seeds = 4000, one = 0;
    bool single = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--chaos")) g_chaos = true;
        else if (!strcmp(argv[i], "--world")) g_world = true;
        else if (!strcmp(argv[i], "--apart")) g_apart = true;
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) one = (unsigned)atoi(argv[++i]), single = true;
        else seeds = (unsigned)atoi(argv[i]);
    }
    static Run r, best;
    if (single) {
        make_run(&r, one);
        g_verbose = true;
        const char *f = run_one(&r);
        printf("seed %u: %s (player %d)\n", one, f ? f : "ok", g_fail_who);
        print_run(&r);
        return f != NULL;
    }
    /* failure kinds: the count and the shortest run of each */
    static struct { const char *why; unsigned n, first; int len; int mode; } K[16];
    int nk = 0;
    unsigned fails = 0;
    for (unsigned s = 1; s <= seeds; s++) {
        make_run(&r, s);
        const char *f = run_one(&r);
        if (!f) continue;
        fails++;
        int k = 0;
        while (k < nk && strcmp(K[k].why, f)) k++;
        int mode = !r.gate[0] || !r.gate[1] ? 1 : r.legacy[0] || r.legacy[1] ? 2 : 0;
        if (k == nk && nk < 16) K[nk].why = f, K[nk].first = s, K[nk].len = r.n, K[nk].mode = mode, nk++;
        if (k < nk) { K[k].n++; if (mode < K[k].mode || (mode == K[k].mode && r.n < K[k].len)) K[k].first = s, K[k].len = r.n, K[k].mode = mode; }
    }
    int bad = 0;
    for (int k = 0; k < nk; k++) {
        /* a mixed or older pair is known to be weaker (story flags wait for a Join): counted, not a failure of the rules under test */
        printf("%s: %u seeds, %s\n", K[k].why, K[k].n, K[k].mode == 0 ? "both on this build" : K[k].mode == 1 ? "only with story steps off on one side" : "only with an older build on one side");
        if (K[k].mode == 0) bad++;
        make_run(&best, K[k].first);
        shrink(&best, K[k].why);
        print_run(&best);
    }
    printf("test_sshd_story_sim%s: %u seeds, %u failing runs, %d failure kinds with both players on this build; end phase needed %lu take-overs and %lu reloads; asked for a done thing %lu times (%lu by Join)\n", g_apart ? " (far apart, same adventure)" : "", seeds, fails, bad, g_need_takeover, g_need_reload, g_asked, g_joined);
    return bad != 0;
}
