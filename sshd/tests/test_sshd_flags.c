/* test_sshd_flags.c - the co-op flag rules (sshd/coop/sshd_flags.[ch]) with two simulated games wired together in memory:
 * chests are per player, quest rewards mirror once, story / scene flags are shared, the wallet is shared, one-time shop stock is per player,
 * single player (router off) is byte-for-byte untouched, and the save overlay keeps each player's own sets. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../coop/sshd_flags.h"
#include "../stream/sshd_save.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define IDS 64
typedef struct Game Game;
struct Game {
    const char *name;
    char stage[SSHD_STAGE8];
    uint16_t story[IDS], item[IDS], skip[IDS], enemy[IDS];
    uint16_t tbox[4][IDS], scene[4][IDS], dungeon[4][IDS];  /* per stage index */
    int items[256];              /* item id -> count in my pouch / inventory */
    uint32_t rupees;
    int shop_bought[16];         /* one-time stock bought by me */
    SshdFlagSync sync;
    Game *peer;
    int ev_sent;
    int drop;                    /* test: drop the next n outgoing events (never delivered) */
    bool dup;                    /* test: deliver every event twice (a resend) */
    uint16_t wire_log[256]; int n_wire;
};

static int stage_index(const char *st) { return !strcmp(st, "F000") ? 0 : !strcmp(st, "F001") ? 1 : !strcmp(st, "D100") ? 2 : 3; }

static bool g_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u;
    g->ev_sent++;
    if (g->n_wire < 256) g->wire_log[g->n_wire++] = type;
    if (g->drop > 0) { g->drop--; return true; }
    sshd_flags_on_event(&g->peer->sync, type, d, len);
    if (g->dup) sshd_flags_on_event(&g->peer->sync, type, d, len);
    return true;
}
static void g_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) {
    Game *g = u;
    int si = stage_index(st);
    switch (set) {
    case SSHD_FS_STORY: g->story[id] = v; break;
    case SSHD_FS_ENEMY: g->enemy[id] = v; break;
    case SSHD_FS_SCENE: g->scene[si][id] = v; break;
    case SSHD_FS_DUNGEON: g->dungeon[si][id] = v; break;
    default: printf("FAIL: per-player set %d applied\n", set); g_fail++;
    }
}
static void g_grant(void *u, uint16_t item, uint16_t count) { Game *g = u; g->items[item & 255] += count; }
static void g_wallet(void *u, int32_t d) { Game *g = u; g->rupees = (uint32_t)((int32_t)g->rupees + d); }
static bool g_in_stage(void *u, const char st[8]) { Game *g = u; return !strncmp(g->stage, st, 8); }

static void game_init(Game *g, const char *name, Game *peer, bool on) {
    memset(g, 0, sizeof *g);
    g->name = name, g->peer = peer;
    strcpy(g->stage, "F000");
    SshdFlagHooks h = {g_apply, g_grant, g_wallet, g_in_stage, g_send, g};
    sshd_flags_init(&g->sync, &h, on);
    sshd_flags_add_reward(&g->sync, 9, 77, 1);       /* story flag 9 = "Owlan's quest done": reward item 77 */
    sshd_flags_add_reward(&g->sync, 10, 78, 5);
    sshd_flags_add_pickup(&g->sync, "F000", 5);      /* scene flag 5 in F000 = a heart piece */
}

/* the game's own actions (what the runtime hooks would see) */
static void set_flag(Game *g, int set, uint16_t id, uint16_t v) {
    int si = stage_index(g->stage);
    switch (set) {
    case SSHD_FS_STORY: g->story[id] = v; break;
    case SSHD_FS_ITEM: g->item[id] = v; break;
    case SSHD_FS_SKIP: g->skip[id] = v; break;
    case SSHD_FS_ENEMY: g->enemy[id] = v; break;
    case SSHD_FS_TBOX: g->tbox[si][id] = v; break;
    case SSHD_FS_SCENE: g->scene[si][id] = v; break;
    case SSHD_FS_DUNGEON: g->dungeon[si][id] = v; break;
    }
    sshd_flags_local_change(&g->sync, set, g->stage, id, v);
    sshd_flags_flush(&g->sync);
}
/* a chest: opens once for me, gives the item to me only */
static bool open_chest(Game *g, uint16_t chest, uint16_t item) {
    int si = stage_index(g->stage);
    if (g->tbox[si][chest]) return false;
    set_flag(g, SSHD_FS_TBOX, chest, 1);
    g->items[item & 255]++;
    return true;
}
/* a one-time shop item: per-player stock, paid from the shared wallet */
static bool buy_once(Game *g, int slot, uint16_t item, uint32_t price) {
    if (g->shop_bought[slot] || g->rupees < price) return false;
    g->rupees -= price;
    g->shop_bought[slot] = 1;
    g->items[item & 255]++;
    sshd_flags_wallet_poll(&g->sync, g->rupees);
    return true;
}
/* finishing a quest: sets the shared story flag; the game's own reward goes to me */
static void finish_quest(Game *g, uint16_t story_flag, uint16_t item, uint16_t count) {
    g->items[item & 255] += count;
    set_flag(g, SSHD_FS_STORY, story_flag, 1);
}

static void test_chests(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    CHECK(open_chest(&a, 3, 40));
    CHECK(a.items[40] == 1);
    CHECK(b.tbox[0][3] == 0);                 /* the chest is still closed for B ... */
    CHECK(b.items[40] == 0);
    CHECK(!open_chest(&a, 3, 40));            /* ... and A cannot open it twice */
    CHECK(open_chest(&b, 3, 40));             /* B opens his own copy */
    CHECK(b.items[40] == 1 && a.items[40] == 1);
    CHECK(a.ev_sent == 0 && b.ev_sent == 0);  /* chest flags never crossed the wire */
    /* same for item flags and skip flags */
    set_flag(&a, SSHD_FS_ITEM, 7, 1), set_flag(&a, SSHD_FS_SKIP, 2, 1);
    CHECK(b.item[7] == 0 && b.skip[2] == 0 && a.ev_sent == 0);
    /* the per-player route, asked directly */
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_TBOX, "F000", 3) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_ITEM, "F000", 3) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_SKIP, "F000", 3) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_STORY, "", 3) == SSHD_ROUTE_SHARED);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_DUNGEON, "D100", 3) == SSHD_ROUTE_SHARED);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_ENEMY, "", 3) == SSHD_ROUTE_SHARED);
}

static void test_story_scene(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    set_flag(&b, SSHD_FS_STORY, 20, 1);       /* B sets a story flag, A sees it */
    CHECK(a.story[20] == 1);
    set_flag(&a, SSHD_FS_STORY, 21, 3);       /* a counter value */
    CHECK(b.story[21] == 3);
    CHECK(a.sync.tx_flags == 1 && a.sync.rx_flags == 1);
    /* no echo: A applying B's flag did not send it back (B sent exactly one event) */
    CHECK(b.ev_sent == 1 && a.ev_sent == 1);
    /* clearing is shared too */
    set_flag(&b, SSHD_FS_STORY, 20, 0);
    CHECK(a.story[20] == 0);
    /* scene flags: a door switch is shared, a heart piece (registered pickup) is per player */
    set_flag(&a, SSHD_FS_SCENE, 4, 1);
    CHECK(b.scene[0][4] == 1);
    int before = a.ev_sent;
    set_flag(&a, SSHD_FS_SCENE, 5, 1);        /* F000 flag 5 = the heart piece */
    CHECK(a.ev_sent == before && b.scene[0][5] == 0);
    /* a heart piece id in another stage is just a switch */
    strcpy(a.stage, "F001"), strcpy(b.stage, "F001");
    set_flag(&a, SSHD_FS_SCENE, 5, 1);
    CHECK(b.scene[1][5] == 1);
    /* dungeon and enemy flags are shared */
    strcpy(a.stage, "D100"), strcpy(b.stage, "D100");
    set_flag(&a, SSHD_FS_DUNGEON, 2, 1), set_flag(&b, SSHD_FS_ENEMY, 11, 1);
    CHECK(b.dungeon[2][2] == 1 && a.enemy[11] == 1);
}

static void test_other_stage(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    strcpy(b.stage, "F001");                  /* B is in Faron, A opens a door in Skyloft */
    set_flag(&a, SSHD_FS_SCENE, 8, 1);
    CHECK(b.scene[0][8] == 0 && b.sync.deferred == 1);   /* waits */
    set_flag(&a, SSHD_FS_SCENE, 8, 0);                   /* and changes its mind: newest wins */
    set_flag(&a, SSHD_FS_SCENE, 9, 1);
    CHECK(b.sync.n_pend == 2);
    strcpy(b.stage, "F000");
    CHECK(sshd_flags_stage_changed(&b.sync, "F000") == 2);
    CHECK(b.scene[0][8] == 0 && b.scene[0][9] == 1 && b.sync.n_pend == 0);
    /* applying the queued flags did not echo them */
    CHECK(b.ev_sent == 0);
    CHECK(sshd_flags_local_change(&b.sync, SSHD_FS_SCENE, "F000", 9, 1) == false);   /* suppressed once ... */
    CHECK(sshd_flags_local_change(&b.sync, SSHD_FS_SCENE, "F000", 9, 1) == true);    /* ... then a real change goes out */
    sshd_flags_flush(&b.sync);
}

static void test_rewards(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    finish_quest(&a, 9, 77, 1);               /* A earns reward 77 */
    CHECK(a.items[77] == 1 && b.items[77] == 1);          /* B got the same item */
    CHECK(b.story[9] == 1);                               /* the quest is done for the world */
    CHECK(a.sync.tx_grants == 1 && b.sync.rx_grants == 1 && b.sync.tx_grants == 0);   /* B's apply did not grant back */
    /* B reaching the same quest later does not pay twice: the NPC's flag is already set for the world, so the game never runs the reward */
    CHECK(b.story[9] == 1);
    /* reverse direction, a count */
    finish_quest(&b, 10, 78, 5);
    CHECK(b.items[78] == 5 && a.items[78] == 5);
    /* a resend of the same grant (the transport resends until acked) lands once */
    a.dup = true;
    Game a2, b2;
    game_init(&a2, "A2", &b2, true), game_init(&b2, "B2", &a2, true);
    a2.dup = true;
    finish_quest(&a2, 9, 77, 1);
    CHECK(b2.items[77] == 1 && b2.sync.dup_grants == 1);
    /* a flag with no reward rule grants nothing */
    set_flag(&a, SSHD_FS_STORY, 30, 1);
    CHECK(a.sync.tx_grants == 1 + 0 && b.items[30] == 0);
    /* clearing a reward flag grants nothing */
    uint32_t g0 = a.sync.tx_grants;
    set_flag(&a, SSHD_FS_STORY, 9, 0);
    CHECK(a.sync.tx_grants == g0);
}

static void test_wallet_shop(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    a.rupees = b.rupees = 500;
    sshd_flags_wallet_poll(&a.sync, a.rupees), sshd_flags_wallet_poll(&b.sync, b.rupees);   /* both learn the start */
    CHECK(buy_once(&a, 0, 55, 300));          /* A buys Beedle's one-time item */
    CHECK(a.rupees == 200 && b.rupees == 200);            /* paid from the shared wallet */
    CHECK(!buy_once(&a, 0, 55, 300));                      /* A cannot buy it twice, and cannot afford it either */
    a.rupees = 600;                                         /* (A finds rupees: B's wallet is the same wallet) */
    sshd_flags_wallet_poll(&a.sync, a.rupees);
    CHECK(b.rupees == 600);
    CHECK(b.shop_bought[0] == 0);                          /* the stock is still there for B */
    CHECK(buy_once(&b, 0, 55, 300));
    CHECK(b.items[55] == 1 && a.items[55] == 1);
    CHECK(a.rupees == 300 && b.rupees == 300);             /* two items, paid twice */
    CHECK(!buy_once(&b, 0, 55, 100));
    /* both earn rupees "at once": the deltas add up, nobody loses one */
    a.rupees += 20; b.rupees += 5;
    sshd_flags_wallet_poll(&a.sync, a.rupees);
    sshd_flags_wallet_poll(&b.sync, b.rupees);
    CHECK(a.rupees == 325 && b.rupees == 325);
    /* a poll with nothing new sends nothing */
    int sent = a.ev_sent;
    CHECK(!sshd_flags_wallet_poll(&a.sync, a.rupees));
    CHECK(a.ev_sent == sent);
}

static void test_off_and_robust(void) {
    /* single player: the router is off, nothing is reported, queued, sent or applied */
    Game a, b;
    game_init(&a, "A", &b, false), game_init(&b, "B", &a, false);
    CHECK(!sshd_flags_local_change(&a.sync, SSHD_FS_STORY, "F000", 1, 1));
    CHECK(!sshd_flags_wallet_poll(&a.sync, 10));
    CHECK(!sshd_flags_local_grant(&a.sync, 1, 1, 0));
    CHECK(sshd_flags_flush(&a.sync) == 0);
    uint8_t ev[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];  // (the largest event: 21 entries are encoded below)
    SshdFlagChange c = {5, 1};
    int len = sshd_flags_encode(SSHD_FS_STORY, "", &c, 1, ev);
    CHECK(len == 16);
    CHECK(!sshd_flags_on_event(&a.sync, SSHD_EV_FLAGS, ev, len));
    CHECK(sshd_flags_stage_changed(&a.sync, "F001") == 0);
    CHECK(a.ev_sent == 0 && a.story[5] == 0);
    SshdFlagSync zero, off;
    memset(&zero, 0, sizeof zero);
    sshd_flags_init(&off, NULL, false);
    CHECK(!memcmp(&zero.n_out, &off.n_out, sizeof off - offsetof(SshdFlagSync, n_out)));   /* a disabled router is all zero state */
    /* the wire decoder: garbage never applies */
    Game c1, c2;
    game_init(&c1, "C1", &c2, true), game_init(&c2, "C2", &c1, true);
    CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, 15));                       /* short */
    ev[0] = 2; CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, len)); ev[0] = 1;  /* version */
    ev[1] = 99; CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, len)); ev[1] = 0;  /* set */
    ev[2] = 0; CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, len)); ev[2] = 1;   /* count 0 */
    ev[4] = 'F'; ev[5] = 1; CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, len)); memset(ev + 4, 0, 8);  /* unprintable stage */
    CHECK(c2.story[5] == 0 && c2.sync.rejected == 5);
    /* a per-player set sent by a buggy / old peer is refused */
    int n = sshd_flags_encode(SSHD_FS_TBOX, "", &c, 1, ev);
    CHECK(n == 16 && !sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, n));
    n = sshd_flags_encode(SSHD_FS_ITEM, "", &c, 1, ev);
    CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, n));
    /* a scene pickup id from the peer is refused (it is mine alone) */
    SshdFlagChange pk = {5, 1};
    n = sshd_flags_encode(SSHD_FS_SCENE, "F000", &pk, 1, ev);
    sshd_flags_on_event(&c2.sync, SSHD_EV_FLAGS, ev, n);
    CHECK(c2.scene[0][5] == 0);
    /* too many entries / zero entries cannot be encoded */
    SshdFlagChange many[30] = {{0}};
    CHECK(sshd_flags_encode(SSHD_FS_STORY, "", many, 22, ev) == 0 && sshd_flags_encode(SSHD_FS_STORY, "", many, 0, ev) == 0);
    CHECK(sshd_flags_encode(SSHD_FS_STORY, "", many, 21, ev) == 12 + 84);
    /* a grant with a bad size */
    CHECK(!sshd_flags_on_event(&c2.sync, SSHD_EV_GRANT, ev, 8));
    CHECK(!sshd_flags_on_event(&c2.sync, 999, ev, 16));
    /* a burst: more changes than one event holds are split, all arrive */
    Game d1, d2;
    game_init(&d1, "D1", &d2, true), game_init(&d2, "D2", &d1, true);
    for (int i = 0; i < 50; i++) { d1.story[i] = 1; sshd_flags_local_change(&d1.sync, SSHD_FS_STORY, "", (uint16_t)i, 1); }
    CHECK(sshd_flags_flush(&d1.sync) == 3);
    for (int i = 0; i < 50; i++) CHECK(d2.story[i] == (sshd_story_class((uint16_t)i) != SSHD_SC_PERSONAL));   /* (#43 is one player's own: sshd_story.c) */
    /* the same flag changed twice before the flush: one entry, the newest value */
    sshd_flags_local_change(&d1.sync, SSHD_FS_STORY, "", 60, 1);
    sshd_flags_local_change(&d1.sync, SSHD_FS_STORY, "", 60, 2);
    CHECK(sshd_flags_flush(&d1.sync) == 1 && d2.story[60] == 2);
}

static void test_save_overlay(void) {
    /* the host's world goes to the guest at join; the guest keeps his chests, items and pouch */
    static uint8_t host[SSHD_SAVE_SLOT_STRIDE], guest[SSHD_SAVE_SLOT_STRIDE], expect[SSHD_SAVE_SLOT_STRIDE];
    memset(host, 0xAA, sizeof host), memset(guest, 0x55, sizeof guest);
    memcpy(expect, guest, sizeof expect);
    sshd_save_overlay_world(guest, host);
    int world = 0, per = 0;
    for (int i = 0; i < sshd_save_region_count; i++) {
        const SshdSaveRegion *r = &sshd_save_regions[i];
        CHECK(r->off + r->size <= SSHD_SAVE_SLOT_DATA);
        for (uint32_t k = 0; k < r->size; k++) {
            if (r->world) CHECK(guest[r->off + k] == 0xAA); else CHECK(guest[r->off + k] == 0x55);
        }
        r->world ? world++ : per++;
    }
    CHECK(world == 4 && per == 2);
    /* nothing outside the regions changed (name, pouch, health, position stay the guest's) */
    int outside_changed = 0;
    for (uint32_t k = 0; k < SSHD_SAVE_SLOT_STRIDE; k++) {
        bool in = false;
        for (int i = 0; i < sshd_save_region_count; i++) if (sshd_save_regions[i].world && k >= sshd_save_regions[i].off && k < sshd_save_regions[i].off + sshd_save_regions[i].size) in = true;
        if (!in && guest[k] != expect[k]) outside_changed++;
    }
    CHECK(outside_changed == 0);
    /* regions do not overlap */
    for (int i = 0; i < sshd_save_region_count; i++)
        for (int j = i + 1; j < sshd_save_region_count; j++) {
            const SshdSaveRegion *p = &sshd_save_regions[i], *q = &sshd_save_regions[j];
            CHECK(p->off + p->size <= q->off || q->off + q->size <= p->off);
        }
    /* whole-file use: overlay slot 3 (the autosave) of a real-size file and fix its CRC */
    static uint8_t fh[SSHD_SAVE_SIZE], fg[SSHD_SAVE_SIZE];
    memcpy(fh, "PROJ", 4), memcpy(fg, "PROJ", 4);
    fh[0x1C] = fg[0x1C] = 43;
    memset(fh + SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE, 0xAA, SSHD_SAVE_SLOT_STRIDE);
    memset(fg + SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE, 0x55, SSHD_SAVE_SLOT_STRIDE);
    sshd_save_overlay_world(fg + SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE, fh + SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE);
    sshd_save_fix_crc(fg, 3);
    CHECK(fg[SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE + 0x8e4] == 0xAA && fg[SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE + 0x9e4] == 0x55);
}

/* Two-device run: Zelda stood in the Sealed Temple (F402) and nothing was shared, because every "F4.." stage counted as the title screen. */
static void test_menu_stage(void) {
    static const char *play[] = {"F400", "F401", "F402", "F403", "F404", "F406", "F407", "F000", "F100", "F001r", "D100", "B100", "S000", ""};
    for (unsigned i = 0; i < sizeof play / sizeof *play; i++) CHECK(!sshd_flags_menu_stage(play[i]));
    CHECK(sshd_flags_menu_stage("F405"));
    CHECK(!sshd_flags_menu_stage(NULL));
}

/* Two-device run: both files held 196 rupees and the host ended with 392, because title (0) -> loaded file (196) was sent as "+196". */
static void test_wallet_load(void) {
    Game a, b;
    game_init(&a, "A", &b, true), game_init(&b, "B", &a, true);
    sshd_flags_wallet_reset(&a.sync, 0), sshd_flags_wallet_reset(&b.sync, 0);         /* both on the title screen */
    a.rupees = b.rupees = 196;
    sshd_flags_wallet_reset(&a.sync, 196), sshd_flags_wallet_reset(&b.sync, 196);     /* both files loaded */
    CHECK(!sshd_flags_wallet_poll(&a.sync, a.rupees) && !sshd_flags_wallet_poll(&b.sync, b.rupees));
    CHECK(a.rupees == 196 && b.rupees == 196);
    sshd_flags_wallet_reset(&a.sync, 0);                                              /* A goes back to the title: B keeps the money */
    CHECK(!sshd_flags_wallet_poll(&a.sync, 0) && b.rupees == 196);
    sshd_flags_wallet_reset(&a.sync, 196);
    a.rupees = 201;                                                                   /* a real find is still shared */
    CHECK(sshd_flags_wallet_poll(&a.sync, a.rupees) && b.rupees == 201);
}

int main(void) {
    test_menu_stage();
    test_wallet_load();
    test_chests();
    test_story_scene();
    test_other_stage();
    test_rewards();
    test_wallet_shop();
    test_off_and_robust();
    test_save_overlay();
    printf("test_sshd_flags: %d checks, %d failed\n", g_checks, g_fail);
    if (!g_fail) printf("test_sshd_flags: ok\n");
    return g_fail ? 1 : 0;
}
