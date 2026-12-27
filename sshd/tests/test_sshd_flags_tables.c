/* test_sshd_flags_tables.c - the real rule tables (the txt files in sshd/coop/data) driven through the router with two simulated games:
 * one-time shop stock per player (Bug Net, story flag 849), key items mirrored once without echo, Gratitude Crystal / NPC rewards mirrored once,
 * personal story flags refused from the wire, learned scene pickups, malformed table lines. usage: test_sshd_flags_tables <data dir> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../coop/sshd_flags.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct Game Game;
struct Game {
    SshdFlagSync sync;
    Game *peer;
    uint16_t story[2048], item[512];
    int owned[512];                 /* how many of item id I hold (a grant adds, a pick-up adds) */
    int rupees;
    int sent_flags, sent_grants, sent_wallet;
    int picked_scene[256];
};
static bool g_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u;
    if (type == SSHD_EV_FLAGS) g->sent_flags++; else if (type == SSHD_EV_GRANT) g->sent_grants++; else g->sent_wallet++;
    sshd_flags_on_event(&g->peer->sync, type, d, len);
    return true;
}
static void g_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) { Game *g = u; if (set == SSHD_FS_STORY) g->story[id] = v; }
static void g_grant(void *u, uint16_t item, uint16_t count) {  /* the game's give-item: the item arrives, its item flag goes up (and is seen by the watcher) */
    Game *g = u;
    g->owned[item] += count;
    uint16_t before = g->item[item];
    g->item[item] = 1;
    sshd_flags_local_item(&g->sync, item, before, 1);  /* what coop_flags.c's watcher does when it sees the flag change */
}
static void g_wallet(void *u, int32_t d) { Game *g = u; g->rupees += d; }
static bool g_in(void *u, const char st[8]) { (void)u; (void)st; return true; }

static char *slurp(const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL: cannot open %s\n", path); g_fail++; return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    fclose(f);
    return b;
}
static void game_init(Game *g, Game *peer, const char *dir) {
    memset(g, 0, sizeof *g);
    g->peer = peer;
    SshdFlagHooks h = {g_apply, g_grant, g_wallet, g_in, g_send, g};
    sshd_flags_init(&g->sync, &h, true);
    static const struct { const char *kind, *file; } T[] = {{"rewards", "reward_rules.txt"}, {"mirror", "mirror_items.txt"}, {"personal", "personal_story.txt"}, {"pickups", "scene_pickups.txt"}};
    for (int i = 0; i < 4; i++) {
        char *t = slurp(dir, T[i].file);
        if (!t) continue;
        int bad = 0;
        int n = sshd_flags_load_table(&g->sync, T[i].kind, t, &bad);
        CHECK(bad == 0);
        if (i != 3) CHECK(n > 0);
        free(t);
    }
}
/* the game sets a story flag locally (the watcher reports it) */
static void story_set(Game *g, uint16_t id) {
    g->story[id] = 1;
    sshd_flags_local_change(&g->sync, SSHD_FS_STORY, "", id, 1);
    sshd_flags_flush(&g->sync);
}
static void item_set(Game *g, uint16_t id) {  /* I pick up / open / get item `id` myself */
    uint16_t before = g->item[id];
    g->item[id] = 1;
    g->owned[id]++;
    sshd_flags_local_change(&g->sync, SSHD_FS_ITEM, "", id, 1);
    sshd_flags_local_item(&g->sync, id, before, 1);
}
/* Beedle's one-time Bug Net: sold out when the (story) flag 849 says so, else costs 150 from the shared wallet */
static bool buy_bug_net(Game *g) {
    if (g->story[849] || g->rupees < 150) return false;
    g->rupees -= 150;
    sshd_flags_wallet_poll(&g->sync, (uint32_t)g->rupees);
    story_set(g, 849);
    item_set(g, 71 /* ITEM_BUG_NET */);
    return true;
}

static void test_tables_load(const char *dir) {
    Game a, b;
    game_init(&a, &b, dir);
    CHECK(a.sync.n_rewards >= 10 && a.sync.n_mirror >= 40 && a.sync.n_personal >= 1);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_STORY, "", 849) == SSHD_ROUTE_PER_PLAYER);   /* Bug Net Purchased */
    /* decisions compared with other projects' policy notes (personal_story.txt): receipts of one player's own shop / pouch / letter */
    static const int personal[] = {58, 478, 813, 814, 395, 552, 555};
    for (unsigned i = 0; i < sizeof personal / sizeof personal[0]; i++) CHECK(sshd_flag_route(&a.sync, SSHD_FS_STORY, "", (uint16_t)personal[i]) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_STORY, "", 210) == SSHD_ROUTE_SHARED && sshd_flag_route(&a.sync, SSHD_FS_STORY, "", 477) == SSHD_ROUTE_SHARED);  /* Silent Realm / cage: the world's */
    CHECK(sshd_flag_route(&a.sync, SSHD_FS_STORY, "", 850) == SSHD_ROUTE_SHARED);
    /* a bad line is skipped and counted, never half applied */
    SshdFlagSync s;
    sshd_flags_init(&s, NULL, true);
    int bad = 0;
    CHECK(sshd_flags_load_table(&s, "rewards", "12 34 5 # ok\nxx\n  7  8   # default count\n99999 1 1\n\n# only a comment\n", &bad) == 2 && bad == 2);
    CHECK(s.rewards[1].story_flag == 7 && s.rewards[1].item == 8 && s.rewards[1].count == 1);
    CHECK(sshd_flags_load_table(&s, "pickups", "F000 5\nF001r 0x10 # hex\nF000 300\n", &bad) == 2 && bad == 1);
    CHECK(sshd_flag_route(&s, SSHD_FS_SCENE, "F001r", 16) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flags_load_table(&s, "nonsense", "1\n", &bad) == -1);
}

static void test_shop_one_time(const char *dir) {
    Game a, b;
    game_init(&a, &b, dir), game_init(&b, &a, dir);
    a.rupees = b.rupees = 400;
    sshd_flags_wallet_poll(&a.sync, 400), sshd_flags_wallet_poll(&b.sync, 400);
    CHECK(buy_bug_net(&a));
    CHECK(a.story[849] == 1 && a.owned[71] == 1);
    CHECK(b.story[849] == 0);                          /* B's shop still has the net: the "sold out" mark did not cross */
    CHECK(a.rupees == 250 && b.rupees == 250);         /* paid from the shared wallet */
    CHECK(!buy_bug_net(&a));                           /* A cannot buy it again */
    CHECK(buy_bug_net(&b));                            /* B can */
    CHECK(b.owned[71] == 1 && a.owned[71] == 1 && a.rupees == 100 && b.rupees == 100);
    CHECK(a.sent_grants == 0 && b.sent_grants == 0);   /* the net is not a key item: no grant */
    /* control: a story flag that is NOT personal does cross */
    story_set(&a, 850);
    CHECK(b.story[850] == 1);
    /* an event that claims to set the personal flag in my game is refused */
    SshdFlagChange c = {849, 1};
    uint8_t buf[SSHD_FLAGS_HDR + 4];
    Game x, y;
    game_init(&x, &y, dir), game_init(&y, &x, dir);
    int n = sshd_flags_encode(SSHD_FS_STORY, "", &c, 1, buf);
    uint32_t rej = x.sync.rejected;
    sshd_flags_on_event(&x.sync, SSHD_EV_FLAGS, buf, n);
    CHECK(x.story[849] == 0 && x.sync.rejected > rej);
}

static void test_key_items(const char *dir) {
    Game a, b;
    game_init(&a, &b, dir), game_init(&b, &a, dir);
    item_set(&a, 53);                                  /* ITEM_BEETLE: A opens the chest in the Bokoblin... anywhere */
    CHECK(a.owned[53] == 1 && b.owned[53] == 1);       /* B got one copy of the Beetle */
    CHECK(a.sent_grants == 1 && b.sent_grants == 0);   /* ... and it did not bounce back */
    item_set(&b, 53);                                  /* B finds the beetle chest herself later: she already owns it, A is not given a second one */
    CHECK(a.owned[53] == 1);
    /* a consumable / personal item is not mirrored */
    item_set(&a, 8 /* bundle of arrows */);
    CHECK(b.owned[8] == 0 && a.sent_grants == 1);
    /* B's own key item goes the other way once */
    item_set(&b, 15 /* sailcloth */);
    CHECK(a.owned[15] == 1 && b.sent_grants == 1);
    /* a resend of the same grant (same serial) is given once */
    Game c, d;
    game_init(&c, &d, dir), game_init(&d, &c, dir);
    uint8_t g[SSHD_GRANT_SIZE] = {1, 0, 0, 0, 5, 0, 0, 0, 53, 0, 1, 0};
    sshd_flags_on_event(&d.sync, SSHD_EV_GRANT, g, sizeof g);
    sshd_flags_on_event(&d.sync, SSHD_EV_GRANT, g, sizeof g);
    CHECK(d.owned[53] == 1 && d.sync.dup_grants == 1);
}

static void test_quest_rewards(const char *dir) {
    Game a, b;
    game_init(&a, &b, dir), game_init(&b, &a, dir);
    a.owned[35] += 1;                                  /* the game gives A the 5 Gratitude Crystals (ITEM_5_CRYSTALS = 35) */
    story_set(&a, 387);                                /* Bertie: Rattle handed over */
    CHECK(b.story[387] == 1);                          /* B sees the quest done (so Bertie will not ask again) ... */
    CHECK(b.owned[35] == 1 && a.owned[35] == 1);       /* ... and B got her crystals once */
    story_set(&a, 387);                                /* the flag set again (a reload): another GRANT is sent, B is given it again? no: set again = new serial */
    /* (a story flag is only reported when it changes 0 -> 1, the game never sets it twice; the watcher's own rule) */
    Game c, d;
    game_init(&c, &d, dir), game_init(&d, &c, dir);
    story_set(&c, 841);                                /* Heart Medal (hero mode) */
    CHECK(d.owned[100] == 1);
    /* the same quest finished by BOTH (race): each side's flag change is the other's echo, but each reward is a distinct item for a distinct player */
    Game e, f;
    game_init(&e, &f, dir), game_init(&f, &e, dir);
    story_set(&e, 326);
    CHECK(f.owned[35] == 1 && f.story[326] == 1);
}

static void test_pickups(const char *dir) {
    Game a, b;
    game_init(&a, &b, dir), game_init(&b, &a, dir);
    /* a heart piece lying in F000: the router treats the flag as per player once it is registered (the runtime registers it when it sees it set with a pick-up) */
    sshd_flags_add_pickup(&a.sync, "F000", 77);
    sshd_flags_add_pickup(&b.sync, "F000", 77);
    CHECK(!sshd_flags_local_change(&a.sync, SSHD_FS_SCENE, "F000", 77, 1));
    CHECK(sshd_flags_local_change(&a.sync, SSHD_FS_SCENE, "F000", 78, 1));   /* a door switch next to it crosses */
    sshd_flags_flush(&a.sync);
    CHECK(a.sent_flags == 1);
}

/* The key-item grant loads the item's model archive first (runtime/coop/coop_flags.c arc_name): the archive-name table has ARC_MAX_ITEM (200) entries and the
 * on-screen notice takes its text from the "# name" comment of each mirror_items.txt line, so every mirrored id must be under 200 and have a name, and no
 * id may be listed twice (a second grant of the same item would be a second item actor). */
static void test_mirror_table_shape(const char *dir) {
    char *t = slurp(dir, "mirror_items.txt");
    CHECK(t != NULL);
    if (!t) return;
    int seen[256] = {0}, n = 0;
    for (const char *p = t; *p;) {
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        char line[200];
        size_t len = (size_t)(eol - p);
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len), line[len] = 0;
        p = *eol ? eol + 1 : eol;
        char *end;
        unsigned long id = strtoul(line, &end, 10);
        if (end == line) continue;
        n++;
        CHECK(id < 200);
        char *hash = strchr(end, '#');
        CHECK(hash && hash[1] && hash[2]);
        if (id < 256) { CHECK(!seen[id]); seen[id] = 1; }
    }
    CHECK(n == 48);
    free(t);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "sshd/coop/data";
    {   /* the built-in copy (sshd_tables_builtin.c) is the files' text: a device without the data folder has the same rules */
        static const char *const K[4][2] = {{"rewards", "reward_rules.txt"}, {"mirror", "mirror_items.txt"}, {"personal", "personal_story.txt"}, {"pickups", "scene_pickups.txt"}};
        for (int k = 0; k < 4; k++) {
            char path[600], *file = NULL;
            snprintf(path, sizeof path, "%s/%s", dir, K[k][1]);
            FILE *f = fopen(path, "rb");
            long n = 0;
            if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); file = calloc(1, (size_t)n + 1); if (fread(file, 1, (size_t)n, f) != (size_t)n) n = -1; fclose(f); }
            const char *b = sshd_flags_builtin_table(K[k][0]);
            static SshdFlagSync s1, s2;
            sshd_flags_init(&s1, NULL, true), sshd_flags_init(&s2, NULL, true);
            int bad1 = 0, bad2 = 0, n1 = file ? sshd_flags_load_table(&s1, K[k][0], file, &bad1) : -9, n2 = b ? sshd_flags_load_table(&s2, K[k][0], b, &bad2) : -8;
            if (n1 != n2 || bad1 != bad2 || memcmp(s1.rewards, s2.rewards, sizeof s1.rewards) || memcmp(s1.mirror_items, s2.mirror_items, sizeof s1.mirror_items) ||
                memcmp(s1.personal_story, s2.personal_story, sizeof s1.personal_story) || memcmp(s1.pickups, s2.pickups, sizeof s1.pickups)) {
                printf("FAIL: the built-in %s table differs from %s (%d vs %d rules): run python -I sshd/tools/gen_coop_tables.py\n", K[k][0], path, n2, n1);
                return 1;
            }
            printf("built-in %s = %s: %d rules\n", K[k][0], K[k][1], n2);
            free(file);
        }
        if (sshd_flags_builtin_table("nonsense")) { printf("FAIL: unknown kind\n"); return 1; }
    }
    test_tables_load(dir);
    test_shop_one_time(dir);
    test_key_items(dir);
    test_quest_rewards(dir);
    test_pickups(dir);
    test_mirror_table_shape(dir);
    printf("test_sshd_flags_tables: %d checks, %d failed\n", g_checks, g_fail);
    if (!g_fail) printf("test_sshd_flags_tables: ok\n");
    return g_fail ? 1 : 0;
}
