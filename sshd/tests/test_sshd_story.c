/* test_sshd_story.c - the story steps (sshd/coop/sshd_story.c) and the hold / never-backwards rules of the flag router (sshd/coop/sshd_flags.c).
 * Two pretend games, each with its own story flags, wired router to router. Ends with the flags of the Wing Ceremony, host ahead of the guest: without
 * the story steps the guest's game is handed the ceremony's flags before its own ceremony (the race then starts again for ever) and the host's
 * counter is taken back; under the story steps neither happens. */
#include "../coop/sshd_flags.h"
#include "../coop/sshd_story.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_fails;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct Game {
    const char *name;
    SshdFlagSync sync;
    uint16_t story[SSHD_STORY_IDS];
    uint16_t scene[192];
    char stage[8];
    struct Game *peer;
    bool legacy_tx;          /* strip the step from what I send (an older build) */
    int applied_story, applied_scene;
    uint16_t item[512]; int granted;
    int rupees, holds;                  /* the wallet */
    bool watched;                       /* the runtime's watcher: it keeps what it last saw (see watch()) */
    uint16_t seen[SSHD_STORY_IDS];
    char last_log[240];
} Game;

static int h_my(void *u, uint16_t id) { Game *g = u; return id < SSHD_STORY_IDS ? g->story[id] : -1; }
static bool h_in_stage(void *u, const char st[8]) { Game *g = u; return !strncmp(g->stage, st, 8); }
static void h_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) {
    Game *g = u;
    (void)st;
    if (set == SSHD_FS_STORY) {
        g->story[id] = v, g->applied_story++;
        if (g->watched) { sshd_flags_applied_story(&g->sync, id, v, g->story[id], &g->seen[id]); return; }
        /* the game's watcher sees the write on its next frame and reports it: the router knows it as its own echo */
        sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", id, v);
    } else if (set == SSHD_FS_SCENE) g->scene[id] = v, g->applied_scene++;
}
static bool h_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u;
    uint8_t b[128];
    memcpy(b, d, (size_t)len);
    if (g->legacy_tx) { if (type == SSHD_EV_STEP) return true; if (type == SSHD_EV_FLAGS) b[3] &= 1; }
    if (g->peer) sshd_flags_on_event(&g->peer->sync, type, b, len);
    return true;
}
static int h_item(void *u, uint16_t id) { Game *g = u; return id < 512 ? g->item[id] : -1; }
static void h_grant(void *u, uint16_t item, uint16_t count) { Game *g = u; (void)count; if (item < 512) g->item[item] = 1; g->granted++; }
static void h_log(void *u, const char *line) { Game *g = u; snprintf(g->last_log, sizeof g->last_log, "%s", line); }

static void game_init(Game *g, const char *name, Game *peer, bool gate) {
    memset(g, 0, sizeof *g);
    g->name = name, g->peer = peer;
    strcpy(g->stage, "F000");
    SshdFlagHooks h = {h_apply, h_grant, NULL, h_in_stage, h_send, g, NULL, h_log, h_my, h_item, NULL, NULL};
    sshd_flags_init(&g->sync, &h, true);
    sshd_flags_story_gate(&g->sync, gate);
    sshd_flags_stage_changed(&g->sync, g->stage);
}
/* one frame of a game: what its own play changed goes out, then its step is read again, then (a calm moment) the held flags it has passed are applied */
static void frame(Game *g) {
    sshd_flags_flush(&g->sync);
    sshd_flags_story_update(&g->sync);
    sshd_flags_story_release(&g->sync);
}
/* the game itself (the player's own play) sets a story flag */
static void play(Game *g, uint16_t id, uint16_t v) {
    g->story[id] = v;
    sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", id, v);
    frame(g);
}
static void play_scene(Game *g, uint16_t id, uint16_t v) {
    g->scene[id] = v;
    sshd_flags_local_change(&g->sync, SSHD_FS_SCENE, g->stage, id, v);
    frame(g);
}
static void pair(Game *a, Game *b, bool gate) {
    game_init(a, "Link", b, gate), game_init(b, "Zelda", a, gate);
    frame(a), frame(b);
}
static void connect_pair(Game *a, Game *b) {
    sshd_flags_connection_changed(&a->sync, true), sshd_flags_connection_changed(&b->sync, true);
    frame(a), frame(b);
}

static void test_table(void) {
    /* classes */
    CHECK(sshd_story_class(39) == SSHD_SC_MILESTONE && sshd_story_milestone_step(39) == 1);
    CHECK(sshd_story_class(27) == SSHD_SC_MILESTONE && sshd_story_milestone_step(27) == 0);
    CHECK(sshd_story_class(217) == SSHD_SC_CHAIN && sshd_story_class(40) == SSHD_SC_CHAIN && sshd_story_class(32) == SSHD_SC_CHAIN);
    CHECK(sshd_story_class(119) == SSHD_SC_PERSONAL && sshd_story_class(847) == SSHD_SC_PERSONAL && sshd_story_class(568) == SSHD_SC_PERSONAL);
    CHECK(sshd_story_class(43) == SSHD_SC_PERSONAL && sshd_story_class(167) == SSHD_SC_PERSONAL && sshd_story_class(849) == SSHD_SC_PERSONAL);
    CHECK(sshd_story_class(228) == SSHD_SC_SIDE && sshd_story_class(387) == SSHD_SC_SIDE && sshd_story_class(714) == SSHD_SC_SIDE);
    CHECK(sshd_story_milestone_step(16) == 34 && sshd_story_milestone_step(170) == 34 && sshd_story_milestone_step(21) == 34);
    CHECK(sshd_story_cleared_by_story(55) && !sshd_story_cleared_by_story(217));
    /* every step has 1..3 flags, no flag twice, none of them personal or side */
    int seen[SSHD_STORY_IDS] = {0}, steps = 0;
    for (int s = 0;; s++) {
        uint16_t ids[3]; uint8_t w[3], sh[3];
        int n = sshd_story_step_flags(s, ids, w, sh);
        if (!n) break;
        steps++;
        CHECK(n <= 3 && sshd_story_step_name(s)[0]);
        for (int k = 0; k < n; k++) { CHECK(ids[k] < SSHD_STORY_IDS && !seen[ids[k]]++ && w[k] < 128 && sh[k] < 16 && sshd_story_milestone_step(ids[k]) == s); }
    }
    CHECK(steps == SSHD_STORY_MAX_STEP && SSHD_STORY_MAX_STEP + 1 <= 127);
    /* the step counts from the start and never looks past a gap */
    Game g;
    game_init(&g, "x", NULL, true);
    CHECK(sshd_story_step(h_my, &g) == 0);
    g.story[39] = 1;                         /* the second milestone without the first (an edited save): still step 0 */
    CHECK(sshd_story_step(h_my, &g) == 0);
    g.story[27] = 1;
    CHECK(sshd_story_step(h_my, &g) == 2);
    g.story[5] = 1;                          /* Skyview beaten "too early": not counted until the ones before it are there */
    CHECK(sshd_story_step(h_my, &g) == 2);
    for (int s = 0; s < 34; s++) { uint16_t ids[3]; sshd_story_step_flags(s, ids, NULL, NULL); g.story[ids[0]] = 1; }
    CHECK(sshd_story_step(h_my, &g) == 34);
    g.story[170] = 1, g.story[21] = 1;       /* two of the three dragons: the step is not done */
    CHECK(sshd_story_step(h_my, &g) == 34);
    g.story[16] = 1;
    CHECK(sshd_story_step(h_my, &g) == 35);
    /* the same from a save's game file */
    static uint8_t slot[0x53c0];
    CHECK(sshd_story_step_of_slot(slot) == 0);
    for (int s = 0; s < 2; s++) { uint16_t ids[3]; uint8_t w[3], sh[3]; sshd_story_step_flags(s, ids, w, sh); slot[0x8e4 + 2 * w[0] + sh[0] / 8] |= (uint8_t)(1u << (sh[0] % 8)); }
    CHECK(sshd_story_step_of_slot(slot) == 2);
    CHECK(slot[0x8e4 + 3] == 0x08 && slot[0x8e4 + 12] == 0x20);   /* #27 = word 1 bit 11, #39 = word 6 bit 5 (the flag map's US addresses 805A9ADA 0x08, 805A9AE5 0x20) */
}

static void test_hold_and_release(void) {
    Game a, b;
    pair(&a, &b, true);
    connect_pair(&a, &b);
    CHECK(a.sync.step == 0 && b.sync.step == 0 && b.sync.partner_step == 0);
    /* level: a chain flag of the partner waits (each plays the scene alone) */
    play(&a, 217, 2);
    CHECK(b.story[217] == 0 && sshd_flags_story_held(&b.sync) == 1);
    /* a side flag (a Goddess Cube) is shared at once, as before */
    play(&a, 228, 1);
    CHECK(b.story[228] == 1);
    /* a personal flag never leaves */
    play(&a, 119, 1);
    CHECK(b.story[119] == 0 && sshd_flags_story_held(&b.sync) == 1);
    /* the partner passes a milestone: I am told, I am behind, nothing of it is applied */
    play(&a, 27, 1);
    CHECK(a.sync.step == 1 && b.sync.partner_step == 1 && sshd_flags_story_partner_ahead(&b.sync) == 1 && sshd_flags_story_partner_ahead(&a.sync) == -1);
    CHECK(b.story[27] == 0 && sshd_flags_story_held(&b.sync) == 2);
    play(&a, 41, 1);                           /* (set in the partner's step 1) */
    CHECK(b.story[41] == 0 && sshd_flags_story_held(&b.sync) == 3);
    /* I reach the milestone by myself: what the partner did in the step I have now finished comes in; what it did after it still waits */
    play(&b, 27, 1);
    CHECK(b.sync.step == 1 && b.story[217] == 2 && b.story[41] == 0 && sshd_flags_story_held(&b.sync) == 1);
    CHECK(sshd_flags_story_partner_ahead(&b.sync) == 0);
    /* my own change of a held flag drops it: my game has played that part */
    play(&b, 41, 1);
    CHECK(sshd_flags_story_held(&b.sync) == 0);
    /* a partner behind me: its chain flags come at once (I am past its step) */
    play(&b, 39, 1);
    CHECK(b.sync.step == 2 && a.story[39] == 0);
    play(&a, 31, 1);
    CHECK(b.story[31] == 1);
    /* ... and mine wait in its game */
    play(&b, 40, 1);
    CHECK(a.story[40] == 0 && sshd_flags_story_held(&a.sync) >= 1);
}

/* "Join" takes the state the host is PLAYING. The host then quits without saving: the joiner has a milestone the host no longer has. It must not come back by itself. */
static void test_joiner_ahead_of_a_host_that_lost_progress(void) {
    static Game a, b;
    pair(&a, &b, true);
    b.story[27] = 1, b.story[217] = 2, b.story[41] = 1;   /* what the joiner loaded: the host's unsaved step 1 */
    frame(&b);
    connect_pair(&a, &b);                                 /* the host, restarted on its older save */
    for (int i = 0; i < 20; i++) frame(&a), frame(&b);
    CHECK(a.sync.step == 0 && b.sync.step == 1 && sshd_flags_story_partner_ahead(&a.sync) == 1);
    CHECK(a.story[27] == 0 && a.story[217] == 0 && a.story[41] == 0);
    play(&b, 41, 2), play(&b, 228, 1);                    /* the joiner goes on playing */
    CHECK(a.story[27] == 0 && a.story[41] == 0 && a.sync.step == 0);
}

static void test_never_backwards(void) {
    Game a, b;
    pair(&a, &b, true);
    connect_pair(&a, &b);
    a.story[27] = b.story[27] = 1, a.story[39] = b.story[39] = 1;   /* both past the ceremony; b one step further */
    b.story[3] = 1;
    frame(&a), frame(&b);
    CHECK(a.sync.step == 2 && b.sync.step == 3);
    /* a counter of my own is not lowered by the partner */
    play(&b, 217, 2);
    play(&a, 217, 1);                          /* a's own, lower: b is past a's step, so only the value rule stands in the way */
    CHECK(b.story[217] == 2 && b.sync.back_refused == 1);
    /* a flag of my own is not cleared by the partner (its replay of the scene) */
    play(&b, 44, 1);
    play(&a, 44, 1);
    play(&a, 44, 0);
    CHECK(b.story[44] == 1 && b.sync.back_refused == 2);
    /* what the partner gave me, it may take back (a flag it sets for one scene) */
    play(&a, 1050, 1);
    CHECK(b.story[1050] == 1);
    play(&a, 1050, 0);
    CHECK(b.story[1050] == 0);
    /* ... but not once my own game has set it too */
    play(&a, 1051, 1);
    CHECK(b.story[1051] == 1);
    b.story[1051] = 0; sshd_flags_local_change(&b.sync, SSHD_FS_STORY, "", 1051, 0); frame(&b);
    play(&b, 1051, 1);
    play(&a, 1051, 0);
    CHECK(b.story[1051] == 1);
    /* a flag the story itself clears (Erla located, cleared after the Tadtones): the clear is progress */
    play(&b, 55, 1);
    play(&a, 55, 1);
    play(&a, 55, 0);
    CHECK(b.story[55] == 0);
    /* after a load every value is the file's own: the partner cannot lower it any more */
    play(&a, 1052, 1);
    CHECK(b.story[1052] == 1);
    sshd_flags_story_loaded(&b.sync);
    play(&a, 1052, 0);
    CHECK(b.story[1052] == 1);
}

static void test_stage_flags_and_old_builds(void) {
    Game a, b;
    pair(&a, &b, true);
    connect_pair(&a, &b);
    /* level: a door one opens is open for the other (as before) */
    play_scene(&a, 7, 1);
    CHECK(b.scene[7] == 1);
    /* the partner is ahead: its stage flags are not mine to take */
    play(&a, 27, 1);
    play_scene(&a, 8, 1);
    CHECK(b.scene[8] == 0 && b.sync.ahead_dropped == 1);
    /* ... the other way they still come */
    play_scene(&b, 9, 1);
    CHECK(a.scene[9] == 1);
    /* I catch up: the partner is asked for its state again */
    uint32_t asked = b.sync.resync_tx;
    play(&b, 27, 1);
    CHECK(b.sync.resync_tx == asked + 1 && sshd_flags_take_resync(&a.sync));
    play_scene(&a, 10, 1);
    CHECK(b.scene[10] == 1);
    /* an older build says no step: its story flags wait (a side flag still comes), its stage flags come as before */
    a.legacy_tx = true;
    play(&a, 1060, 1);
    CHECK(b.story[1060] == 0 && sshd_flags_story_held(&b.sync) == 1);
    play(&a, 229, 1);
    CHECK(b.story[229] == 1);
    play_scene(&a, 11, 1);
    CHECK(b.scene[11] == 1);
    play(&b, 39, 1);                            /* my step passes: a flag with no step said is still not released */
    CHECK(b.story[1060] == 0);
    /* the same value sent again with a later step (every resync does that) keeps the step it was first held with */
    a.legacy_tx = false;
    Game c, d;
    pair(&c, &d, true);
    connect_pair(&c, &d);
    play(&c, 1061, 1);                          /* held in d with step 0 */
    play(&c, 27, 1);
    SshdFlagChange ch = {1061, 1};
    uint8_t ev[SSHD_FLAGS_HDR + 4];
    int len = sshd_flags_encode(SSHD_FS_STORY, "", &ch, 1, ev);
    sshd_flags_stamp_step(&c.sync, ev);         /* the resync: step 1 */
    sshd_flags_on_event(&d.sync, SSHD_EV_FLAGS, ev, len);
    play(&d, 27, 1);                            /* d finishes step 0: the flag from c's step 0 comes */
    CHECK(d.story[1061] == 1);
    /* the gate off = the old rules */
    Game e, f;
    pair(&e, &f, false);
    connect_pair(&e, &f);
    play(&e, 39, 1);
    CHECK(f.story[39] == 1);
}

/* The reported case: one player opened a door first and the other did not see it open. He is further in the story; he opens bars / a locked door (a scene flag);
 * her copy of the same door must open too, whether she stands in front of it or walks into its room later. The rest of his stage flags still wait. */
static int g_door[2] = {-1, -1};
static int g_way_on = -1;                             /* a door here that leads on (dungeon entrance, boss door, stage exit) */
static int h_door(void *u, uint16_t id) { (void)u; return id == g_way_on ? SSHD_DOOR_STORY : id == g_door[0] || id == g_door[1] ? SSHD_DOOR_OPENS : SSHD_DOOR_NONE; }
static void test_door_of_a_partner_ahead(void) {
    Game a, b;
    pair(&a, &b, true);
    b.sync.h.door_reads = h_door;
    connect_pair(&a, &b);
    play(&a, 27, 1);                                  /* he is one story step on */
    g_door[0] = 19, g_door[1] = -1;                   /* the bars in front of her read scene flag 19 */
    play_scene(&a, 19, 1);                            /* he opens them */
    CHECK(b.scene[19] == 1 && b.sync.door_opened == 1);
    play_scene(&a, 8, 1);                             /* a switch no door of hers reads: not taken */
    CHECK(b.scene[8] == 0);
    play_scene(&a, 21, 1);                            /* a door in a room she has not loaded yet */
    CHECK(b.scene[21] == 0);
    g_door[1] = 21;                                   /* she walks into that room */
    CHECK(sshd_flags_ahead_release(&b.sync) == 1 && b.scene[21] == 1 && b.sync.door_opened == 2);
    /* he sets and takes back a flag: nothing is left of it */
    play_scene(&a, 22, 1), play_scene(&a, 22, 0);
    g_door[1] = 22;
    CHECK(sshd_flags_ahead_release(&b.sync) == 0 && b.scene[22] == 0);
    /* a door that leads on stays as her story has it: she is told once, and it comes when her story gets there */
    g_way_on = 23;
    uint32_t opened = b.sync.door_opened;
    play_scene(&a, 23, 1);
    CHECK(b.scene[23] == 0 && b.sync.door_gated == 1 && b.sync.door_opened == opened);
    play_scene(&a, 23, 1), sshd_flags_ahead_release(&b.sync);
    CHECK(b.scene[23] == 0 && b.sync.door_gated == 1);
    g_way_on = -1;
    /* she is elsewhere: the door rule does not reach into another stage */
    strcpy(a.stage, "D100"), sshd_flags_stage_changed(&a.sync, a.stage);
    g_door[1] = 5;
    play_scene(&a, 5, 1);
    CHECK(b.scene[5] == 0 && sshd_flags_ahead_release(&b.sync) == 0);
    /* she catches up: everything that was kept comes, also for the stage she is not in (on arrival), and it does not come back to him */
    play(&b, 27, 1);
    int applied = b.applied_scene;
    sshd_flags_ahead_release(&b.sync);
    CHECK(b.scene[8] == 1 && b.scene[23] == 1 && b.applied_scene == applied + 2 && b.sync.n_ahead == 0);
    strcpy(b.stage, "D100");
    CHECK(sshd_flags_stage_changed(&b.sync, b.stage) == 1);
}

/* Key items one player got while no rule table was loaded (seen in play: the host has the Adventure Pouch, the guest does not): given at connect. */
static void test_owned_repair(void) {
    Game a, b;
    pair(&a, &b, true);
    sshd_flags_add_mirror_item(&a.sync, 112), sshd_flags_add_mirror_item(&b.sync, 112);   /* Adventure Pouch */
    sshd_flags_add_mirror_item(&a.sync, 52), sshd_flags_add_mirror_item(&b.sync, 52);     /* Slingshot */
    sshd_flags_add_mirror_item(&a.sync, 15), sshd_flags_add_mirror_item(&b.sync, 15);     /* Sailcloth */
    connect_pair(&a, &b);
    a.item[112] = 1, a.item[15] = 1, b.item[15] = 1, a.item[116] = 1;                     /* (116, the Wooden Shield, is not a registered key item) */
    uint16_t own[] = {112, 15, 116};
    CHECK(sshd_flags_send_owned(&a.sync, own, 3) == 1);
    CHECK(b.item[112] == 1 && b.granted == 1 && b.item[116] == 0 && b.sync.repair_grants == 1);
    CHECK(sshd_flags_send_owned(&a.sync, own, 3) == 1 && b.granted == 1);                 /* again (every resync): nothing twice */
    /* the grant that follows in b's game is not sent back as a new get */
    CHECK(!sshd_flags_local_item(&b.sync, 112, 0, 1));
    /* a partner ahead in the story: its items are not handed to the one behind */
    play(&a, 27, 1);
    a.item[52] = 1;
    uint16_t own2[] = {52};
    sshd_flags_send_owned(&a.sync, own2, 1);
    CHECK(b.item[52] == 0);
    play(&b, 27, 1);
    sshd_flags_send_owned(&a.sync, own2, 1);
    CHECK(b.item[52] == 1 && b.sync.repair_grants == 2);
    /* more than one event's worth, a malformed event */
    uint16_t many[60];
    for (int i = 0; i < 60; i++) many[i] = (uint16_t)(200 + i), sshd_flags_add_mirror_item(&a.sync, many[i]);
    CHECK(sshd_flags_send_owned(&a.sync, many, 60) == 2);
    uint8_t bad[6] = {1, 5, 1, 0, 112, 0};
    CHECK(!sshd_flags_on_event(&b.sync, SSHD_EV_OWNED, bad, sizeof bad));
}

/* Two players' saves (decoded: story flags and item flags of both autosaves). Host: story #30 (pouch
 * unlocked), #289 (Owlan's shield given), #35 (potion lady's bottle given) set; he owns the Adventure Pouch 112, the Wooden Shield 116, the Bottle 153.
 * Guest: the same three story flags set (shared), none of the three items. Both at story step 7. The rules: reward_rules.txt (#289 -> 116, #35 -> 153),
 * mirror_items.txt (112). All three must reach her: the pouch at connect, then the two rewards, each once, only with a free place. */
static int g_noted[8], g_n_noted;
static void h_note(void *u, uint16_t f) { (void)u; if (g_n_noted < 8) g_noted[g_n_noted++] = f; }
static void night_saves(Game *h, Game *z) {
    static const uint16_t BOTH[] = {3, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 44, 46, 87, 100, 130, 137, 138, 147, 148, 171, 197, 198, 199, 202, 203, 204, 226, 289, 358, 492, 494, 672, 679, 714, 715, 724, 761, 762, 770, 789, 792, 793, 797, 842};
    static const uint16_t HOST_ONLY[] = {50, 51, 52, 59, 119, 759, 767, 800, 1081};
    static const uint16_t HOST_ITEMS[] = {10, 11, 15, 21, 42, 88, 112, 116, 142, 153, 167, 170, 177}, GUEST_ITEMS[] = {10, 11, 15, 21, 42, 170, 177};
    pair(h, z, true);
    for (unsigned i = 0; i < sizeof BOTH / sizeof BOTH[0]; i++) h->story[BOTH[i]] = z->story[BOTH[i]] = 1;
    for (unsigned i = 0; i < sizeof HOST_ONLY / sizeof HOST_ONLY[0]; i++) h->story[HOST_ONLY[i]] = 1;
    for (unsigned i = 0; i < sizeof HOST_ITEMS / sizeof HOST_ITEMS[0]; i++) h->item[HOST_ITEMS[i]] = 1;
    for (unsigned i = 0; i < sizeof GUEST_ITEMS / sizeof GUEST_ITEMS[0]; i++) z->item[GUEST_ITEMS[i]] = 1;
    for (int k = 0; k < 2; k++) {
        Game *g = k ? z : h;
        g->sync.h.reward_note = h_note;
        CHECK(sshd_flags_load_table(&g->sync, "rewards", sshd_flags_builtin_table("rewards"), NULL) == 14);
        CHECK(sshd_flags_load_table(&g->sync, "mirror", sshd_flags_builtin_table("mirror"), NULL) == 48);
    }
    connect_pair(h, z);
}
static void test_final_saves_repair(void) {
    static Game h, z;
    g_n_noted = 0;
    night_saves(&h, &z);
    CHECK(h.sync.step == 7 && z.sync.step == 7);
    uint16_t hown[] = {11, 15, 21, 112, 116, 153, 177}, zown[] = {11, 15, 21, 177};   /* what each game's runtime lists: its key items and reward items it holds */
    sshd_flags_send_owned(&z.sync, zown, 4);
    CHECK(h.granted == 0 && h.sync.n_repq == 0);                      /* the host lacks nothing */
    sshd_flags_send_owned(&h.sync, hown, 7);
    CHECK(z.item[112] == 1 && z.granted == 1);                        /* the pouch: at once (a key item) */
    CHECK(z.sync.n_repq == 2 && z.item[116] == 0 && z.item[153] == 0);
    z.item[112] = 0;                                                  /* (as if the pouch had not arrived yet) */
    SshdReward r;
    CHECK(sshd_flags_repair_next(&z.sync, false, 4, &r) == -1 && z.sync.n_repq == 2);   /* the pouch first */
    z.item[112] = 1;
    CHECK(sshd_flags_repair_next(&z.sync, true, 0, &r) == -2 && z.sync.n_repq == 2 && (r.item == 116 || r.item == 153));   /* no free place: waits, the notice names it */
    CHECK(sshd_flags_repair_next(&z.sync, true, 2, &r) == 1); uint16_t first = r.item; z.item[first] = 1;
    CHECK(sshd_flags_repair_next(&z.sync, true, 1, &r) == 1 && r.item != first); z.item[r.item] = 1;
    CHECK(z.item[116] == 1 && z.item[153] == 1 && sshd_flags_repair_next(&z.sync, true, 4, &r) == 0);
    CHECK(g_n_noted == 2 && sshd_flags_reward_marked(&z.sync, 289) && sshd_flags_reward_marked(&z.sync, 35) && z.sync.repair_grants == 3);
    CHECK(!sshd_flags_local_item(&z.sync, 116, 0, 1));                /* her new shield is not announced as a new get */
    /* once: her shield burns (the item is gone again), the host says again what it owns: nothing comes back */
    z.item[116] = 0;
    sshd_flags_send_owned(&h.sync, hown, 7);
    CHECK(z.sync.n_repq == 0 && sshd_flags_repair_next(&z.sync, true, 4, &r) == 0);
    /* ... also after the game was closed: the runtime reads the notes of that save back */
    static Game h2, z2;
    night_saves(&h2, &z2);
    z2.item[112] = 1;
    sshd_flags_reward_mark(&z2.sync, 289), sshd_flags_reward_mark(&z2.sync, 35);
    sshd_flags_send_owned(&h2.sync, hown, 7);
    CHECK(z2.sync.n_repq == 0);
    /* a reward earned while the tables ARE loaded is handled at once on both sides and never repaired later */
    static Game a, b;
    night_saves(&a, &b);
    g_n_noted = 0;
    play(&a, 512, 1);                                                 /* Hylian Shield from the Thunder Dragon (#512 -> 125) */
    CHECK(b.story[512] == 1 && b.granted >= 1 && sshd_flags_reward_marked(&a.sync, 512) && sshd_flags_reward_marked(&b.sync, 512) && g_n_noted == 2);
    /* a reward that is not a thing one holds (5 Gratitude Crystals: no item flag on the sender's side) is never listed, so never repaired */
    a.story[326] = b.story[326] = 1;
    sshd_flags_send_owned(&a.sync, hown, 7);
    for (int i = 0; i < b.sync.n_repq; i++) CHECK(b.sync.repq[i].item != 35);
    /* the flag is NOT set here (the partner did a quest I have not been given): nothing */
    static Game c, d;
    night_saves(&c, &d);
    d.story[289] = 0, d.item[112] = 1;
    sshd_flags_send_owned(&c.sync, hown, 7);
    CHECK(d.sync.n_repq == 1 && d.sync.repq[0].item == 153);
}

/* ---- the Wing Ceremony. H = the host (Link), Z = the guest (Zelda). The host is ahead: he plays the ceremony's scenes (#41, #31, #217, #39, #40, #32)
 * while the guest still flies the race and has the statue scene to come; the guest's game then clears #217 and sends that.
 * Both start from the same file: the flags below. */
static const uint16_t CEREMONY_BASE[] = {23, 25, 28, 29, 33, 37, 171, 197, 199, 204, 226, 714, 761, 762, 770, 842};
typedef struct { char who; uint16_t id, value; const char *what; } CeremonyEv;
static const CeremonyEv CEREMONY[] = {
    {'H', 26, 1, ""}, {'H', 27, 1, "Loftwing rescued"}, {'H', 43, 1, ""}, {'H', 43, 0, ""},
    {'Z', 119, 0, ""}, {'Z', 43, 1, ""}, {'Z', 43, 0, ""},
    {'H', 41, 1, "ceremony scene 1 (the guest is flying the race)"}, {'H', 31, 1, "ceremony scene 2"},
    {'H', 217, 2, "statue scene"}, {'H', 39, 1, "Wing Ceremony completed"}, {'H', 40, 1, ""}, {'H', 32, 1, ""},
    {'*', 0, 0, "the guest's statue scene ends here"},
    {'Z', 217, 0, "the guest's game restarts the race"},
    {'H', 203, 1, ""}, {'H', 44, 1, ""},
};
#define N_CEREMONY (int)(sizeof CEREMONY / sizeof CEREMONY[0])

static void ceremony(bool steps, Game *h, Game *z, int *given_before_scene, int *host_217_after) {
    pair(h, z, steps);
    for (unsigned i = 0; i < sizeof CEREMONY_BASE / sizeof CEREMONY_BASE[0]; i++) h->story[CEREMONY_BASE[i]] = z->story[CEREMONY_BASE[i]] = 1;
    z->story[119] = 1;
    connect_pair(h, z);
    for (int i = 0; i < N_CEREMONY; i++) {
        if (CEREMONY[i].who == '*') {
            /* What decides the end of the guest's statue scene: the game goes on to the next event only if the ceremony's flags are NOT there yet (it sets them itself).
             * Count the ones the guest's game holds that it did not set by its own play. */
            *given_before_scene = (z->story[217] != 0) + (z->story[39] != 0) + (z->story[40] != 0) + (z->story[32] != 0);
            continue;
        }
        play(CEREMONY[i].who == 'H' ? h : z, CEREMONY[i].id, CEREMONY[i].value);
    }
    *host_217_after = h->story[217];
}

static void test_ceremony(void) {
    static Game h, z;
    int given, host217;
    /* before: the old rules */
    ceremony(false, &h, &z, &given, &host217);
    printf("  old rules:   ceremony flags in the guest's game before its own statue scene ended: %d of 4 | the host's #217 after the guest's replay: %d | the guest's #27 (given, never played): %d\n", given, host217, z.story[27]);
    CHECK(given == 4);          /* the loop: the guest's game was told the ceremony was over before playing it */
    CHECK(host217 == 0);         /* and the guest's replay took the host's counter back */
    CHECK(z.story[27] == 1 && z.story[41] == 1 && z.story[31] == 1);
    /* after: story steps */
    ceremony(true, &h, &z, &given, &host217);
    printf("  story steps: ceremony flags in the guest's game before its own statue scene ended: %d of 4 | the host's #217 after the guest's replay: %d | held for the guest: %d | the host is ahead: %d\n", given, host217,
           sshd_flags_story_held(&z.sync), sshd_flags_story_partner_ahead(&z.sync));
    CHECK(given == 0);
    CHECK(host217 == 2 && h.sync.back_refused == 1);
    CHECK(z.story[27] == 0 && z.story[41] == 0 && z.story[31] == 0 && z.story[39] == 0 && z.story[203] == 0 && z.story[44] == 0);
    CHECK(h.sync.step == 2 && z.sync.step == 0 && sshd_flags_story_partner_ahead(&z.sync) == 1 && sshd_flags_story_partner_ahead(&h.sync) == -1);
    CHECK(sshd_flags_story_held(&z.sync) == 9);   /* 26 27 41 31 39 40 32 203 44 (217: her own change dropped it) */
    /* she now plays the same story by herself: every scene's own flags are hers, in her own time, and nothing of his comes in between */
    static const uint16_t HERS[] = {27, 41, 31};
    for (unsigned i = 0; i < 3; i++) play(&z, HERS[i], 1);
    CHECK(z.sync.step == 1 && z.story[26] == 1);           /* (#26: what he did in step 0 came when she finished step 0) */
    CHECK(z.story[39] == 0 && z.story[40] == 0 && z.story[32] == 0);
    play(&z, 217, 2);                                      /* her statue scene */
    CHECK(z.story[39] == 0);                               /* still hers to set */
    play(&z, 39, 1), play(&z, 40, 1), play(&z, 32, 1);     /* the follow-up runs: she lands, the story goes on */
    CHECK(z.sync.step == 2 && sshd_flags_story_partner_ahead(&z.sync) == 0);
    CHECK(h.story[217] == 2 && h.story[39] == 1);
    play(&h, 3, 1);                                        /* he goes on: what waited from his step 2 comes to her only when she has passed it too */
    CHECK(z.story[203] == 0 && z.story[44] == 0 && sshd_flags_story_held(&z.sync) == 3);
    play(&z, 3, 1);
    CHECK(z.story[203] == 1 && z.story[44] == 1 && sshd_flags_story_held(&z.sync) == 0);
}

/* one frame of the runtime's watcher (coop_flags.c): -1 = taken for a load (new baseline), else how many changes of my own went out to the router */
static int watch(Game *g) {
    unsigned changed = 0, downs = 0;
    for (unsigned id = 0; id < SSHD_STORY_IDS; id++)
        if (g->story[id] != g->seen[id]) changed++, downs += g->seen[id] && !g->story[id];
    if (sshd_flags_watch_is_load(changed, downs)) {
        sshd_flags_story_loaded(&g->sync);
        memcpy(g->seen, g->story, sizeof g->seen);
        return -1;
    }
    int sent = 0;
    for (unsigned id = 0; id < SSHD_STORY_IDS; id++)
        if (g->story[id] != g->seen[id]) {
            g->seen[id] = g->story[id];
            sent += sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", (uint16_t)id, g->story[id]);
        }
    frame(g);
    return sent;
}
/* 50 of the partner's flags released at once (a WSL run took that for a save load) */
static void test_bulk_release(void) {
    static Game a, b;
    pair(&a, &b, true);
    connect_pair(&a, &b);
    b.watched = true;
    uint16_t ids[50], own = 0;
    int n = 0;
    for (uint16_t id = 600; id < SSHD_STORY_IDS; id++) {
        if (sshd_story_class(id) != SSHD_SC_CHAIN) continue;
        if (n < 50) ids[n++] = id, play(&a, id, 1);
        else { own = id; break; }
    }
    CHECK(n == 50 && own);
    CHECK(sshd_flags_story_held(&b.sync) >= 50 && b.story[ids[0]] == 0);
    b.story[27] = 1;
    CHECK(watch(&b) == 1);              /* my own milestone; in its frame() the 50 are released */
    CHECK(b.sync.story_released == 50 && b.story[ids[49]] == 1);
    uint32_t tx = b.sync.tx_flags;
    b.story[own] = 1;                   /* a change of my own in the same frame as the release, not yet seen */
    CHECK(watch(&b) == 1);              /* not a load, and exactly that one goes out */
    CHECK(b.sync.tx_flags == tx + 1);
    int marked = 0;
    for (int i = 0; i < 50; i++) marked += b.sync.from_partner[ids[i] / 8] >> (ids[i] % 8) & 1;
    CHECK(marked == 50);
    CHECK(watch(&b) == 0);
    /* a real load (many values change with nothing applied) is still one */
    for (uint16_t id = 100; id < 140; id++) b.story[id] ^= 1;
    CHECK(watch(&b) == -1);
}

/* ---- found by test_sshd_story_sim */
static void test_restarted_partner(void) {   /* a partner who quit and started the game again counts its grants from 1: they were all dropped as resends */
    static Game a, b;
    pair(&a, &b, true);
    sshd_flags_add_mirror_item(&a.sync, 11), sshd_flags_add_mirror_item(&b.sync, 11), sshd_flags_add_mirror_item(&a.sync, 52), sshd_flags_add_mirror_item(&b.sync, 52);
    connect_pair(&a, &b);
    a.item[11] = 1, sshd_flags_local_item(&a.sync, 11, 0, 1);
    CHECK(b.item[11] == 1);
    game_init(&a, "Link", &b, true);        /* the host's program again */
    sshd_flags_add_mirror_item(&a.sync, 52);
    connect_pair(&a, &b);
    a.item[52] = 1, sshd_flags_local_item(&a.sync, 52, 0, 1);
    CHECK(b.item[52] == 1);
}
static void test_cutscene_mark(void) {   /* the partner saw an area's intro scene: its trigger's scene flag must not switch MY scene off */
    static Game a, b;
    pair(&a, &b, true);
    CHECK(sshd_story_event_mark("F200", 16) && !sshd_story_event_mark("F200", 17) && !sshd_story_event_mark("D101", 3));
    strcpy(a.stage, "F200"), strcpy(b.stage, "F200");
    sshd_flags_stage_changed(&a.sync, a.stage), sshd_flags_stage_changed(&b.sync, b.stage);
    play_scene(&a, 16, 1);
    CHECK(b.scene[16] == 0);                 /* level: her own scene still starts */
    play_scene(&a, 17, 1);
    CHECK(b.scene[17] == 1);                 /* an ordinary switch is shared as before */
    play(&b, 27, 1);                         /* she passes the step it was set in: now it comes */
    CHECK(b.scene[16] == 1);
}
static void test_take_over(void) {
    static Game a, b;
    pair(&a, &b, true);
    sshd_flags_add_mirror_item(&a.sync, 11), sshd_flags_add_mirror_item(&b.sync, 11);
    connect_pair(&a, &b);
    strcpy(a.stage, "F200"), strcpy(b.stage, "F200");
    sshd_flags_stage_changed(&a.sync, a.stage), sshd_flags_stage_changed(&b.sync, b.stage);
    CHECK(sshd_flags_take_over(&b.sync) == 0);                 /* nothing to take */
    play(&a, 601, 1), play_scene(&a, 16, 1), play(&a, 27, 1), play(&a, 602, 1);
    a.item[11] = 1, sshd_flags_local_item(&a.sync, 11, 0, 1);
    b.item[11] = 0;                                            /* (her grant was lost) */
    CHECK(sshd_flags_take_over(&a.sync) == SSHD_TAKE_BEHIND);
    CHECK(b.story[601] == 0 && b.story[27] == 0 && b.scene[16] == 0);
    int n = sshd_flags_take_over(&b.sync);
    CHECK(n >= 4);
    CHECK(b.story[601] == 1 && b.story[27] == 1 && b.story[602] == 1 && b.scene[16] == 1 && b.item[11] == 1);
    CHECK(sshd_flags_take_over(&b.sync) == 0);
}
/* Skyloft outdoors and its houses, a dungeon and its boss room: one block of scene flags, several stage names */
static void test_sibling_stages(void) {
    CHECK(sshd_stage_same_block("F000\0\0\0", "F001r\0\0"));
    CHECK(sshd_stage_same_block("D100\0\0\0", "B100\0\0\0"));
    CHECK(sshd_stage_same_block("F000\0\0\0", "D000\0\0\0"));
    CHECK(!sshd_stage_same_block("F000\0\0\0", "F100\0\0\0"));
    CHECK(!sshd_stage_same_block("D100\0\0\0", "D101\0\0\0"));
    CHECK(!sshd_stage_same_block("F10\0\0\0\0", "F100\0\0\0"));
    CHECK(sshd_stage_same_block("Demo\0\0\0", "Demo\0\0\0"));
    CHECK(!sshd_stage_same_block("Demo\0\0\0", "F405\0\0\0"));
}

/* both rules at once: a door of a partner ahead opens here; its cutscene trigger's flag opens nothing and waits until I am past that step */
static void test_door_and_cutscene(void) {
    static Game a, b;
    pair(&a, &b, true);
    b.sync.h.door_reads = h_door;
    connect_pair(&a, &b);
    strcpy(a.stage, "F200"), strcpy(b.stage, "F200");
    sshd_flags_stage_changed(&a.sync, a.stage), sshd_flags_stage_changed(&b.sync, b.stage);
    play(&a, 27, 1);
    g_door[0] = 16, g_door[1] = 19, g_way_on = -1;     /* (16 is F200's intro trigger: even a "door" reading it must not take it) */
    play_scene(&a, 16, 1), play_scene(&a, 19, 1);
    CHECK(b.scene[19] == 1 && b.scene[16] == 0);
    CHECK(sshd_flags_ahead_release(&b.sync) == 0 && b.scene[16] == 0);
    play(&b, 27, 1);                                   /* level: still hers to play */
    sshd_flags_story_release(&b.sync), sshd_flags_ahead_release(&b.sync);
    CHECK(b.scene[16] == 0);
    play(&b, 39, 1), sshd_flags_story_release(&b.sync);
    CHECK(b.scene[16] == 1);
    g_door[0] = g_door[1] = -1;
}
/* "someone tries another slot, a 100% save": nothing of that file's story reaches the new game beside it */
static int full_of(void *u, uint16_t id) { Game *g = u; return g->story[id]; }
static void test_another_file(void) {
    static Game a, b;
    pair(&a, &b, true);
    b.sync.h.door_reads = h_door;
    sshd_flags_add_mirror_item(&a.sync, 11), sshd_flags_add_mirror_item(&b.sync, 11);
    sshd_flags_add_reward(&a.sync, 387, 35, 1), sshd_flags_add_reward(&b.sync, 387, 35, 1);
    connect_pair(&a, &b);                             /* both new */
    /* the host loads a finished file: every milestone, side quests, key items (nothing is "local": a load) */
    for (int k = 0; k < SSHD_STORY_MAX_STEP; k++) { uint16_t ids[3]; int n = sshd_story_step_flags(k, ids, NULL, NULL); for (int i = 0; i < n; i++) a.story[ids[i]] = 1; }
    a.story[387] = 1, a.story[601] = 1, a.item[11] = 1;
    sshd_flags_story_loaded(&a.sync);
    sshd_flags_request_resync(&a.sync, 1);
    b.item[11] = 0;
    g_door[0] = 19, g_door[1] = 16, g_way_on = -1;
    /* everything the runtime sends after that: the whole story, the key items, live changes, a grant, a stage's switches */
    unsigned cur = 0;
    int sent = 0;
    CHECK(sshd_flags_send_story(&a.sync, full_of, &a, SSHD_STORY_IDS, &cur, &sent) && sent > 40);
    uint16_t own = 11;
    sshd_flags_send_owned(&a.sync, &own, 1);
    play(&a, 602, 1);
    sshd_flags_local_grant(&a.sync, 11, 1, 0);
    play_scene(&a, 19, 1), play_scene(&a, 8, 1);
    sshd_flags_story_release(&b.sync), sshd_flags_ahead_release(&b.sync);
    int got = 0;
    for (int i = 0; i < SSHD_STORY_IDS; i++) got += b.story[i] != 0;
    CHECK(got == 0 && b.scene[19] == 0 && b.scene[8] == 0 && b.item[11] == 0 && b.granted == 0);
    CHECK(sshd_flags_take_over(&b.sync) == SSHD_TAKE_FAR && b.story[27] == 0);
    CHECK(sshd_flags_story_partner_ahead(&b.sync) == 1);   /* (the menu offers "Join", which asks) */
    /* the other way round: nothing of the new game takes anything from the finished file */
    cur = 0;
    sshd_flags_send_story(&b.sync, full_of, &b, SSHD_STORY_IDS, &cur, &sent);
    CHECK(a.story[387] == 1 && a.story[27] == 1);
    /* the host goes back to its own file: the two share again */
    memset(a.story, 0, sizeof a.story);
    sshd_flags_story_loaded(&a.sync);
    sshd_flags_request_resync(&a.sync, 1);
    g_door[0] = g_door[1] = -1;
    play(&a, 387, 1);
    CHECK(b.story[387] == 1);
    /* a load frame: play only when the story stayed where it was or went one step */
    CHECK(sshd_flags_load_may_send(5, 5, 0) && sshd_flags_load_may_send(5, 6, 3));
    CHECK(!sshd_flags_load_may_send(0, 44, 20) && !sshd_flags_load_may_send(5, 4, 0) && !sshd_flags_load_may_send(-1, 0, 0) && !sshd_flags_load_may_send(5, 5, 25));
}
/* what the runtime had without a test: the inbox, a story send that did not fit, the reset after Join / title, the first frames of a stage */
static int g_room;
static bool h_send_small(void *u, uint16_t type, const void *d, int len) { if (g_room <= 0) return false; g_room--; return h_send(u, type, d, len); }
static void test_glue(void) {
    static SshdFlagInbox q;
    uint8_t d[SSHD_INBOX_DATA] = {0}, out[SSHD_INBOX_DATA];
    uint16_t type, len;
    for (int i = 0; i < SSHD_INBOX; i++) { d[0] = (uint8_t)i, d[1] = (uint8_t)(i >> 8); CHECK(sshd_flags_inbox_put(&q, SSHD_EV_FLAGS, d, 8) || (i = SSHD_INBOX, false)); }
    CHECK(!sshd_flags_inbox_put(&q, SSHD_EV_FLAGS, d, 8) && q.lost == 1);
    int in_order = 0;
    for (int i = 0; sshd_flags_inbox_take(&q, &type, out, &len); i++) in_order += len == 8 && (out[0] | out[1] << 8) == i;
    CHECK(in_order == SSHD_INBOX && q.n == 0);
    static Game a, b;
    pair(&a, &b, true);
    connect_pair(&a, &b);
    for (int i = 0; i < 200; i++) a.story[1000 + i] = 1;          /* (side flags, not milestones) */
    a.sync.h.send = h_send_small;
    unsigned cur = 0;
    int sent = 0, rounds = 1;
    g_room = 2;
    while (!sshd_flags_send_story(&a.sync, full_of, &a, SSHD_STORY_IDS, &cur, &sent) && rounds < 100) g_room = 2, rounds++;
    int held = sshd_flags_story_held(&b.sync), have = 0;
    for (int i = 0; i < 200; i++) have += b.story[1000 + i] != 0;
    CHECK(rounds > 1 && sent == 200 && have + held == 200);
    a.sync.h.send = h_send;
    /* Join / title: what was queued, held, kept for other stages or ahead goes; the grant serials start again */
    play(&a, 27, 1), play(&a, 601, 1), play_scene(&a, 8, 1);
    CHECK(sshd_flags_story_held(&b.sync) > 0 && b.sync.n_ahead > 0);
    b.sync.rx_serial = 50, b.sync.n_pend = 3, b.sync.fight = true, b.sync.have_wallet = true;
    sshd_flags_reset_session(&b.sync);
    CHECK(!sshd_flags_story_held(&b.sync) && !b.sync.n_ahead && !b.sync.n_mark && !b.sync.n_pend && !b.sync.n_out && !b.sync.fight && !b.sync.have_wallet);
    CHECK(b.sync.rx_serial == 0 && b.sync.partner_step == -1 && b.sync.step == -1);
    uint16_t entry[2] = {0x0001, 0x8000}, now[2] = {0x0003, 0x8000}, ids[SSHD_ENTRY_MAX];
    CHECK(sshd_flags_entry_diff(entry, now, 2, ids) == 1 && ids[0] == 1);
    now[0] = 0x0001, now[1] = 0x0000;
    CHECK(sshd_flags_entry_diff(entry, now, 2, ids) == 0);          /* (a clear is not a set) */
    now[0] = 0x00ff, now[1] = 0x80ff;
    CHECK(sshd_flags_entry_diff(entry, now, 2, ids) == 0);          /* (the stage's own flags arriving) */
}
/* ---- one adventure or two */
static int g_wallet_got, g_backups;
static bool g_backup_fails;
static void h_money(void *u, int32_t d) { (void)u; g_wallet_got += d; }
static bool h_copy(void *u) { (void)u; g_backups++; return !g_backup_fails; }
static void adv_pair(Game *a, Game *b) {
    pair(a, b, true);
    a->sync.h.wallet_add = b->sync.h.wallet_add = h_money;
    a->sync.h.backup = b->sync.h.backup = h_copy;
    sshd_flags_add_mirror_item(&a->sync, 11), sshd_flags_add_mirror_item(&b->sync, 11);
    sshd_flags_wallet_reset(&a->sync, 0), sshd_flags_wallet_reset(&b->sync, 0);
}
static void to_step(Game *g, int to) {
    for (int k = 0; k < to; k++) { uint16_t ids[3]; int n = sshd_story_step_flags(k, ids, NULL, NULL); for (int i = 0; i < n; i++) if (!g->story[ids[i]]) play(g, ids[i], 1); }
}
static void meet(Game *a, Game *b, uint64_t mark_a, uint64_t mark_b) {
    sshd_flags_adv_identity(&a->sync, mark_a, 111), sshd_flags_adv_identity(&b->sync, mark_b, 222);
    connect_pair(a, b);
}
static void test_adventure(void) {
    static Game a, b;
    /* 1. close and unmarked: one adventure, the same number on both */
    adv_pair(&a, &b);
    meet(&a, &b, 0, 0);
    CHECK(a.sync.adv == SSHD_ADV_SAME && b.sync.adv == SSHD_ADV_SAME && a.sync.adv_mark && a.sync.adv_mark == b.sync.adv_mark);
    uint64_t mark = a.sync.adv_mark;
    /* one runs ten steps ahead: switches, doors, side quests, rupees still pass (story flags by the held rules) */
    to_step(&a, 10);
    play_scene(&a, 8, 1), play(&a, 387, 1), sshd_flags_wallet_poll(&a.sync, 20), sshd_flags_ahead_release(&b.sync);
    CHECK(b.story[387] == 1 && g_wallet_got == 20 && b.story[27] == 0);
    g_door[0] = 19, g_door[1] = -1, g_way_on = -1;
    b.sync.h.door_reads = h_door;
    play_scene(&a, 19, 1);
    CHECK(b.scene[19] == 1);
    g_door[0] = -1;
    CHECK(sshd_flags_take_over(&b.sync) > 0 && b.story[27] == 1);
    /* the same number again another day, far apart: the same */
    adv_pair(&a, &b);
    to_step(&a, 20);
    meet(&a, &b, mark, mark);
    CHECK(a.sync.adv == SSHD_ADV_SAME && b.sync.adv == SSHD_ADV_SAME);
    play(&a, 387, 1);
    CHECK(b.story[387] == 1);
    /* 2 + 4. a finished file beside a new game, no number or another one: nothing passes, the wallet neither */
    static const uint64_t others[2][2] = {{0, 0}, {77, 88}};
    for (int v = 0; v < 2; v++) {
        g_wallet_got = 0;
        adv_pair(&a, &b);
        to_step(&a, 44);
        a.story[387] = 1, a.item[11] = 1;
        meet(&a, &b, others[v][0], others[v][1]);
        CHECK(a.sync.adv == SSHD_ADV_OTHER && b.sync.adv == SSHD_ADV_OTHER);
        play(&a, 388, 1), play_scene(&a, 8, 1), sshd_flags_wallet_poll(&a.sync, 9900), sshd_flags_local_grant(&a.sync, 11, 1, 0);
        uint16_t own = 11;
        sshd_flags_send_owned(&a.sync, &own, 1);
        unsigned cur = 0;
        int sent = 0;
        sshd_flags_send_story(&a.sync, full_of, &a, SSHD_STORY_IDS, &cur, &sent);
        sshd_flags_story_release(&b.sync), sshd_flags_ahead_release(&b.sync);
        int got = 0;
        for (int i = 0; i < SSHD_STORY_IDS; i++) got += b.story[i] != 0;
        CHECK(got == 0 && b.scene[8] == 0 && b.item[11] == 0 && b.granted == 0 && g_wallet_got == 0 && b.sync.adv_dropped > 0);
        CHECK(sshd_flags_story_partner_ahead(&b.sync) == 1);                       /* (Join is offered) */
        sshd_flags_wallet_poll(&b.sync, 30);
        CHECK(g_wallet_got == 0);                                                  /* (and nothing of mine goes into the finished file) */
    }
    /* 3. "This is our shared adventure": both must press it, each save is copied first */
    g_backups = 0, g_backup_fails = true;
    CHECK(!sshd_flags_adv_confirm(&b.sync) && b.sync.adv == SSHD_ADV_OTHER);
    g_backup_fails = false;
    CHECK(sshd_flags_adv_confirm(&b.sync) && b.sync.adv == SSHD_ADV_OTHER && a.sync.adv == SSHD_ADV_OTHER);
    CHECK(sshd_flags_adv_confirm(&a.sync) && a.sync.adv == SSHD_ADV_SAME && b.sync.adv == SSHD_ADV_SAME && a.sync.adv_mark == b.sync.adv_mark && a.sync.adv_mark);
    CHECK(g_backups == 3);
    play(&a, 389, 1);
    CHECK(b.story[389] == 1);
    /* loading another file ends it: the new identity is judged again */
    sshd_flags_adv_identity(&a.sync, 0, 333);
    CHECK(a.sync.adv == SSHD_ADV_OTHER && b.sync.adv == SSHD_ADV_OTHER);
}
/* the wallet when the two meet again: the larger total, never a sum */
static void h_coins(void *u, int32_t d) { ((Game *)u)->rupees += d; }
static int h_holds(void *u) { return ((Game *)u)->holds; }
static void polls(Game *a, Game *b) { for (int i = 0; i < 2; i++) sshd_flags_wallet_poll(&a->sync, (uint32_t)a->rupees), sshd_flags_wallet_poll(&b->sync, (uint32_t)b->rupees); }
/* a session in which `guest` came back with its own file: both baselines, then connected and identified, as the runtime does it */
static void come_back(Game *a, Game *b, int ra, int rb, uint64_t mark_a, uint64_t mark_b, int step_a) {
    pair(a, b, true);
    a->sync.h.wallet_add = b->sync.h.wallet_add = h_coins;
    a->sync.h.wallet_max = b->sync.h.wallet_max = h_holds;
    a->rupees = ra, b->rupees = rb, a->holds = b->holds = 5000;
    to_step(a, step_a);
    sshd_flags_wallet_reset(&a->sync, (uint32_t)ra), sshd_flags_wallet_reset(&b->sync, (uint32_t)rb);
    meet(a, b, mark_a, mark_b);
}
static void test_purse(void) {
    static Game a, b;
    come_back(&a, &b, 4354, 4334, 9, 9, 0);   /* the guest came back older */
    polls(&a, &b);
    CHECK(a.rupees == 4354 && b.rupees == 4354);
    b.rupees += 10;                            /* a find afterwards is shared as ever, and nothing of the levelling went back as "earned" */
    polls(&a, &b);
    CHECK(a.rupees == 4364 && b.rupees == 4364);
    come_back(&a, &b, 100, 700, 9, 9, 0);     /* the host is the older one */
    polls(&a, &b);
    CHECK(a.rupees == 700 && b.rupees == 700);
    come_back(&a, &b, 250, 250, 9, 9, 0);     /* equal */
    polls(&a, &b);
    CHECK(a.rupees == 250 && b.rupees == 250);
    come_back(&a, &b, 900, 40, 9, 9, 0);      /* a resync twice in a row, and a second reconnect: no doubling */
    sshd_flags_adv_identity(&b.sync, 9, 5), sshd_flags_adv_identity(&b.sync, 9, 6);
    polls(&a, &b);
    connect_pair(&a, &b);
    polls(&a, &b);
    CHECK(a.rupees == 900 && b.rupees == 900);
    pair(&a, &b, true);                        /* my wallet is smaller than the partner's total: filled up, no more */
    a.sync.h.wallet_add = b.sync.h.wallet_add = h_coins, a.sync.h.wallet_max = b.sync.h.wallet_max = h_holds;
    a.rupees = 800, b.rupees = 40, a.holds = 1000, b.holds = 500;
    sshd_flags_wallet_reset(&a.sync, 800), sshd_flags_wallet_reset(&b.sync, 40);
    meet(&a, &b, 9, 9);
    polls(&a, &b);
    CHECK(a.rupees == 800 && b.rupees == 500);
    come_back(&a, &b, 9900, 20, 9, 8, 44);     /* two different adventures: nothing */
    polls(&a, &b);
    CHECK(a.sync.adv == SSHD_ADV_OTHER && a.rupees == 9900 && b.rupees == 20);
    come_back(&a, &b, 600, 50, 9, 9, 0);       /* one goes back to the title before the polls: its file is not in play, nothing reaches or leaves it */
    a.sync.purse_due = b.sync.purse_due = true;
    sshd_flags_adv_none(&b.sync), sshd_flags_wallet_reset(&b.sync, 0), b.rupees = 0;
    sshd_flags_wallet_poll(&a.sync, 600);
    CHECK(b.rupees == 0 && a.rupees == 600);
    b.rupees = 50;                             /* ... and it levels when its file is loaded again */
    sshd_flags_wallet_reset(&b.sync, 50), sshd_flags_adv_identity(&b.sync, 9, 7);
    polls(&a, &b);
    CHECK(a.rupees == 600 && b.rupees == 600);
}
/* 5. the marks in the co-op folder */
static void test_adventure_store(void) {
    char t[512] = "";
    SshdFileId f = {1, {'L', 0, 'i', 0}, 10000, 5};
    CHECK(sshd_adv_lookup(t, &f) == 0 && sshd_adv_store(t, sizeof t, &f, 0xabc) && sshd_adv_lookup(t, &f) == 0xabc);
    SshdFileId later = f;
    later.playtime = 90000, later.step = 9;
    CHECK(sshd_adv_lookup(t, &later) == 0xabc && sshd_adv_store(t, sizeof t, &later, 0xabc));
    SshdFileId backup = f;
    backup.playtime = 40000, backup.step = 6;
    CHECK(sshd_adv_lookup(t, &backup) == 0xabc);                  /* a restored backup keeps it */
    CHECK(sshd_adv_lookup(t, &f) == 0xabc);                       /* (also the one from the day it was marked) */
    SshdFileId fresh = f;
    fresh.playtime = 500, fresh.step = 0;
    CHECK(sshd_adv_lookup(t, &fresh) == 0);                       /* a new game in the same slot is not the old one */
    SshdFileId full = later;
    full.step = 44, full.playtime = 900000;
    CHECK(sshd_adv_lookup(t, &full) == 0);                        /* a finished file copied into the slot neither */
    SshdFileId other = later;
    other.slot = 2;
    CHECK(sshd_adv_lookup(t, &other) == 0);
    other = later, other.name[0] = 'Z';
    CHECK(sshd_adv_lookup(t, &other) == 0);
    SshdFileId auto_ = later;
    auto_.slot = 3;
    CHECK(sshd_adv_lookup(t, &auto_) == 0xabc);                   /* the autosave of this file */
    SshdFileId before = f;
    before.step = 2;
    CHECK(sshd_adv_lookup(t, &before) == 0);                      /* a story point before the first marking: not known to be this one */
    SshdFileId s3 = later;
    s3.slot = 3;
    CHECK(sshd_adv_store(t, sizeof t, &s3, 0xabc) && sshd_adv_lookup(t, &s3) == 0xabc && sshd_adv_lookup(t, &later) == 0xabc);
    CHECK(sshd_adv_carry(t, sizeof t, 0x5e5) && sshd_adv_lookup(t, &full) == 0x5e5);   /* after "Join": the file that comes carries the partner's */
    CHECK(sshd_adv_store(t, sizeof t, &full, 0x5e5) && sshd_adv_lookup(t, &full) == 0x5e5 && !strstr(t, "carry"));
    sshd_adv_forget(t, 1);
    CHECK(sshd_adv_lookup(t, &full) == 0 && sshd_adv_lookup(t, &s3) == 0xabc);
    char small[8] = "";
    CHECK(!sshd_adv_store(small, sizeof small, &f, 1) && !small[0]);
}
/* the guest plays alone on a save whose story is past quests it never got the items of (played away from the host): the note of the partner's items repairs it */
static void test_solo_items(void) {
    static Game b;
    int16_t step[512];
    for (int i = 0; i < 512; i++) step[i] = -1;
    step[112] = 0, step[52] = 1, step[116] = 0, step[153] = 0, step[200] = 0;
    game_init(&b, "alone", NULL, true);
    sshd_flags_add_mirror_item(&b.sync, 112), sshd_flags_add_mirror_item(&b.sync, 52);
    sshd_flags_add_reward(&b.sync, 289, 116, 1), sshd_flags_add_reward(&b.sync, 35, 153, 1);
    b.story[289] = 1;                                                          /* the shield's quest is done here; the bottle's (#35) is not */
    CHECK(sshd_flags_solo_items(&b.sync, step, 512) == 2);
    CHECK(b.item[112] == 1 && b.item[52] == 0 && b.sync.n_repq == 1);          /* the pouch now; the Slingshot belongs to a later step; the shield waits for a calm moment */
    SshdReward r;
    CHECK(sshd_flags_repair_next(&b.sync, false, 4, &r) == -1);                /* (no pouch yet) */
    CHECK(sshd_flags_repair_next(&b.sync, true, 4, &r) == 1 && r.item == 116);
    b.item[116] = 1;
    CHECK(sshd_flags_solo_items(&b.sync, step, 512) == 0 && b.sync.n_repq == 0);
    b.item[116] = 0;                                                           /* the shield burned: it is not given a second time */
    CHECK(sshd_flags_solo_items(&b.sync, step, 512) == 0 && b.sync.n_repq == 0);
    b.story[27] = 1;
    CHECK(sshd_flags_solo_items(&b.sync, step, 512) == 1 && b.item[52] == 1);  /* my own game got to that step */
}
int main(void) {
    test_table();
    test_bulk_release();
    test_hold_and_release();
    test_never_backwards();
    test_stage_flags_and_old_builds();
    test_door_of_a_partner_ahead();
    test_joiner_ahead_of_a_host_that_lost_progress();
    test_sibling_stages();
    test_owned_repair();
    test_solo_items();
    test_final_saves_repair();
    test_ceremony();
    test_restarted_partner(), test_cutscene_mark(), test_take_over(), test_door_and_cutscene();
    test_another_file(), test_glue();
    CHECK(sshd_flags_door_live(NULL) && sshd_flags_door_live("") && !sshd_flags_door_live("0") && sshd_flags_door_live("00") && sshd_flags_door_live("1"));
    test_adventure(), test_purse(), test_adventure_store();
    printf("test_sshd_story: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
