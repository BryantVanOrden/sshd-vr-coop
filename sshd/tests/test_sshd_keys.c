/* Small keys for two games (coop/sshd_keys.h), through the real flag router: every order of picking up and using a key by either player, each message
 * delivered, lost, repeated or late. After every step: the two counts together cover the doors that are still locked, and nothing that arrived lowered a count. */
#include <stdio.h>
#include <string.h>
#include "../coop/sshd_flags.h"
#include "../coop/sshd_keys.h"

static int g_checks, g_fails;
#define CHECK(x) do { g_checks++; if (!(x)) { if (g_fails++ < 20) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)
#define BLOCK 7      /* a block the table does not list (no small keys there): the count is only raised */
#define SB ((4 << 4) | 3)   /* any place: word 1, bits 4..7 */
static int g_block = BLOCK;
#define WORD 1
enum { OK_, LOST, TWICE, LATE };

typedef struct { uint16_t type, len; uint8_t d[128]; } Msg;
typedef struct Game {
    SshdFlagSync sync;
    uint16_t dun[8], scene[8];
    uint32_t tbox;                 /* the block's chest flags: each player's own */
    SshdKeys keys;
    SshdKeyWatch watch;
    Msg out[64]; int n_out;
    Msg late[512]; int n_late;
    uint32_t nonce;
} Game;
static Game H, G;
static const char *g_st = "D301";

static void h_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) {
    Game *g = u;
    uint16_t *w = set == SSHD_FS_SCENE ? g->scene : set == SSHD_FS_DUNGEON ? g->dun : NULL;
    (void)st;
    if (!w || id >= 128) return;
    w[id / 16] = (uint16_t)(v ? w[id / 16] | 1u << (id % 16) : w[id / 16] & ~(1u << (id % 16)));
    if (set == SSHD_FS_SCENE && v) g->watch.scene[id / 16] |= (uint16_t)(1u << (id % 16));
}
static bool h_in_stage(void *u, const char st[8]) { (void)u; return !strncmp(st, g_st, 8); }
static bool h_send(void *u, uint16_t type, const void *d, int len) {
    Game *g = u;
    if (g->n_out < 64 && len <= 128) g->out[g->n_out].type = type, g->out[g->n_out].len = (uint16_t)len, memcpy(g->out[g->n_out++].d, d, (size_t)len);
    return true;
}
static uint32_t h_nonce(void *u) { Game *g = u; return ++g->nonce; }
static void game_init(Game *g, uint32_t seed) {
    g_block = BLOCK, g_st = "D301";
    memset(g, 0, sizeof *g);
    SshdFlagHooks h = {0};
    h.apply_flag = h_apply, h.in_stage = h_in_stage, h.send = h_send, h.user = g;
    sshd_flags_init(&g->sync, &h, true);
    g->sync.dun_private[WORD] = 0xf << (SB >> 4);
    sshd_flags_stage_changed(&g->sync, "D301");
    g->nonce = seed;
}
static int count(const Game *g) { return sshd_keys_read(g->dun, WORD, SB); }
static void set_count(Game *g, int n) {
    for (int id = WORD * 16 + (SB >> 4), b = 0; b < 4; b++, id++) {
        uint16_t v = (uint16_t)(n >> b & 1);
        if (((g->dun[WORD] >> (id % 16)) & 1) != v) h_apply(g, SSHD_FS_DUNGEON, g_st, (uint16_t)id, v), sshd_flags_local_change(&g->sync, SSHD_FS_DUNGEON, g_st, (uint16_t)id, v);
    }
}
static void look(Game *g) {
    int n = sshd_keys_look(&g->keys, &g->watch, (uint16_t)g_block, count(g), g->scene, g->tbox, false, h_nonce, g);
    if (n != count(g)) sshd_keys_write(g->dun, WORD, SB, n);
}
static bool door_open(const Game *g, int d) { return g->scene[d / 16] >> (d % 16) & 1; }
static void pick(Game *g) { set_count(g, count(g) + 1); look(g); sshd_flags_flush(&g->sync); }
static bool use(Game *g, int d) {
    if (!count(g) || door_open(g, d)) return false;
    g->scene[d / 16] |= (uint16_t)(1u << (d % 16));
    sshd_flags_local_change(&g->sync, SSHD_FS_SCENE, g_st, (uint16_t)d, 1);
    set_count(g, count(g) - 1);
    look(g);
    sshd_flags_flush(&g->sync);
    return true;
}
static void one(Game *to, const Msg *m) {
    int before = count(to);
    if (m->type == SSHD_EV_KEYS) sshd_keys_receive(&to->keys, m->d, m->len);
    else sshd_flags_on_event(&to->sync, m->type, m->d, m->len);
    look(to);
    CHECK(g_block != BLOCK || count(to) >= before);   /* an unlisted block: nothing from the partner lowers my count */
}
static void deliver(Game *from, Game *to, int how) {
    uint8_t b[128];
    for (int at = 0, len; (len = sshd_keys_encode(&from->keys, at, b)) > 0; at += SSHD_KEYS_PER_EVENT) h_send(from, SSHD_EV_KEYS, b, len);
    for (int i = 0; i < from->n_out; i++) {
        if (how == LOST) continue;
        if (how == LATE) { if (from->n_late < 512) from->late[from->n_late++] = from->out[i]; continue; }
        one(to, &from->out[i]);
        if (how == TWICE) one(to, &from->out[i]);
    }
    from->n_out = 0;
}
static int bits(const uint16_t a[8]) { int n = 0; for (int i = 0; i < 128; i++) n += a[i / 16] >> (i % 16) & 1; return n; }

/* what the game sends again at a connect: the flags of its stage that are set */
static void stage_again(Game *g) { int at = 0; while (!sshd_flags_send_snapshot(&g->sync, SSHD_FS_SCENE, g_st, g->scene, 8, 0, 128, &at, 8)) {} }
enum { PICK_H, PICK_G, USE_H, USE_G, USE_BOTH, N_ACT };
static int run(const int *act, const int *how, int n) {
    game_init(&H, 1000), game_init(&G, 2000);
    look(&H), look(&G);
    int picked = 0, door = 0;
    bool twice_paid = false;   /* both spent a key of their own at ONE door: one of the two comes back when they have heard from each other */
    for (int i = 0; i < n; i++) {
        if (act[i] == PICK_H) pick(&H), picked++;
        else if (act[i] == PICK_G) pick(&G), picked++;
        else if (act[i] == USE_H) use(&H, 40 + door++);
        else if (act[i] == USE_G) use(&G, 40 + door++);
        else { bool a = use(&H, 40 + door), b = use(&G, 40 + door); twice_paid |= a && b; door++; }
        deliver(&H, &G, how[i]), deliver(&G, &H, how[i]);
        uint16_t open[8];
        for (int w = 0; w < 8; w++) open[w] = H.scene[w] | G.scene[w];
        if (!twice_paid) CHECK(count(&H) + count(&G) >= picked - bits(open));   /* never too few, whatever is still on the way */
    }
    /* the late ones arrive (old news after new), then the periodic resend: both converge */
    for (int i = 0; i < H.n_late; i++) one(&G, &H.late[i]);
    for (int i = 0; i < G.n_late; i++) one(&H, &G.late[i]);
    deliver(&H, &G, OK_), deliver(&G, &H, OK_);
    stage_again(&H), stage_again(&G), deliver(&H, &G, OK_), deliver(&G, &H, OK_);
    CHECK(!memcmp(H.scene, G.scene, sizeof H.scene));
    int left = picked - bits(H.scene);
    if (left < 0) left = 0;
    CHECK(count(&H) >= sshd_keys_floor(&H.keys, BLOCK, H.scene) && count(&G) >= sshd_keys_floor(&G.keys, BLOCK, G.scene));
    return count(&H) + count(&G) - left;
}

static void talk(int how) { deliver(&H, &G, how), deliver(&G, &H, how), look(&H), look(&G); }
static void flush_late(void) {
    for (int i = 0; i < H.n_late; i++) one(&G, &H.late[i]);
    for (int i = 0; i < G.n_late; i++) one(&H, &G.late[i]);
    H.n_late = G.n_late = 0, talk(OK_);
}
/* both games hold some keys already when they first meet */
static void meet(int h, int g) {
    game_init(&H, 1000), game_init(&G, 2000);
    set_count(&H, h), set_count(&G, g), H.n_out = G.n_out = 0;
    look(&H), look(&G), talk(OK_), talk(OK_);
}
/* another dungeon's stage: its own count, as the game loads it */
static void enter(Game *g, int block, int keys) {
    g_block = block;
    sshd_keys_write(g->dun, WORD, SB, keys), g->watch.armed = false;
    memset(g->scene, 0, sizeof g->scene);
    look(g), look(g);
}
/* leave and load again: the game's memory is new; the save holds the count and the flags; the ledger is in its file (or lost) */
static void reload(Game *g, Game *partner, int partner_first, int lost) {
    uint16_t dun[8], scene[8];
    SshdKeys file = g->keys;
    uint32_t nonce = g->nonce + 100;
    memcpy(dun, g->dun, sizeof dun), memcpy(scene, g->scene, sizeof scene);
    game_init(g, nonce);
    memcpy(g->dun, dun, sizeof dun), memcpy(g->scene, scene, sizeof scene);
    partner->n_out = 0;
    if (partner_first) deliver(partner, g, OK_);   /* (the partner's ledger is here before mine is read) */
    if (!lost) {
        for (int i = 0; i < file.n; i++) sshd_keys_line(&g->keys, file.e[i].block, file.e[i].kind, file.e[i].id);
        for (unsigned b = 0; b < 32; b++) if (file.seen >> b & 1) sshd_keys_line(&g->keys, b, SSHD_KEY_LINE_SEEN, 0);
    }
    look(g), look(g);
    deliver(partner, g, OK_), look(g);
}
/* ---- Skyview (block 11): chest flags 3 and 4, key doors on scene flags 7 and 6 (first visit): both known, so the count is exact ---- */
#define SKY 11
#define CHEST_A 3
#define CHEST_B 4
static void sync_both(int how) { deliver(&H, &G, how), deliver(&G, &H, how); }
static void wait_(int n) { for (int i = 0; i < n; i++) look(&H), look(&G); }
static void settle(void) { flush_late(); sync_both(OK_); wait_(SSHD_KEYS_SETTLE + 5); sync_both(OK_); wait_(SSHD_KEYS_SETTLE + 5); }
static void sky_init(void) {
    game_init(&H, 1000), game_init(&G, 2000);
    g_block = SKY, g_st = "D100";
    sshd_flags_stage_changed(&H.sync, "D100"), sshd_flags_stage_changed(&G.sync, "D100");
    look(&H), look(&G);
}
/* the game: the chest's flag first, its key some seconds later */
static bool chest_begin(Game *g, int c) { if (g->tbox >> c & 1) return false; g->tbox |= 1u << c; look(g); return true; }
static void chest_end(Game *g) { for (int i = 0; i < 300; i++) look(g); set_count(g, count(g) + 1); look(g); sshd_flags_flush(&g->sync); }
static void chest(Game *g, int c) { if (chest_begin(g, c)) chest_end(g); }
typedef struct { uint16_t dun[8], scene[8]; uint32_t tbox; } Save;
static Save save_of(const Game *g) { Save s; memcpy(s.dun, g->dun, sizeof s.dun), memcpy(s.scene, g->scene, sizeof s.scene), s.tbox = g->tbox; return s; }
static void load(Game *g, Save s) { memcpy(g->dun, s.dun, sizeof s.dun), memcpy(g->scene, s.scene, sizeof s.scene), g->tbox = s.tbox, g->watch.armed = false; look(g); }
static void both(int n, const char *what) {
    if (count(&H) != n || count(&G) != n) printf("keys: %s: host %d, guest %d, right is %d\n", what, count(&H), count(&G), n);
    CHECK(count(&H) == n && count(&G) == n);
}
static void two_chests_two_doors(void) {
    sky_init();
    chest(&H, CHEST_A), sync_both(OK_), wait_(100);        /* the host's chest */
    chest(&G, CHEST_A), settle();                          /* the SAME chest in the guest's world */
    both(1, "both opened one chest");
    CHECK(use(&G, 6)); settle();                           /* the guest opens the inner door */
    both(0, "the guest opened a door");
    bool used = use(&H, 7);                                /* the host must not have a key left for the next door */
    CHECK(!used);
    chest(&G, CHEST_B), settle();                          /* the second chest */
    both(1, "the second chest");
    CHECK(use(&H, 7)); settle();
    both(0, "both doors open");
    printf("keys: two chests, two doors -> host %d, guest %d\n", count(&H), count(&G));
}
/* saves and ledger file in the older format */
static void old_files(void) {
    static const struct { unsigned kind; uint32_t id; } L[] = {{0, 1582947922u}, {0, 711653074u}, {1, 2147483654u}, {0, 1937742535u}, {9, 0}};
    for (int guest_has_a = 0; guest_has_a < 2; guest_has_a++)
        for (int alone = 0; alone < 3; alone++) {          /* together, host only, guest only */
            sky_init();
            Game *g[2] = {&H, &G};
            for (int p = 0; p < 2; p++) {
                memset(&g[p]->keys, 0, sizeof g[p]->keys);
                for (unsigned i = 0; i < 5; i++) sshd_keys_line(&g[p]->keys, SKY, L[i].kind, L[i].id);
                g[p]->scene[0] |= 1 << 6 | 1 << 7;
                g[p]->tbox = !p ? 1u << CHEST_A : 1u << CHEST_B | (guest_has_a ? 1u << CHEST_A : 0);
                set_count(g[p], 2), g[p]->watch.armed = false;
            }
            H.n_out = G.n_out = 0;
            if (!alone) { wait_(1), settle(); both(0, "older files"); }
            else { for (int i = 0; i < 100; i++) look(g[alone - 1]); CHECK(count(g[alone - 1]) == 0); }
        }
    printf("keys: older saves (count 2 each) with the old ledger file -> 0 each\n");
}
static void complete_cases(void) {
    for (int order = 0; order < 2; order++) {
        Game *a = order ? &G : &H, *b = order ? &H : &G;
        /* one chest in both worlds, the second opening before the partner's message */
        sky_init(), chest(a, CHEST_A), chest(b, CHEST_A), settle(), both(1, "one chest, unheard");
        /* both at one door at once */
        CHECK(use(a, 6) && use(b, 6)); settle(); both(0, "one door at once");
        /* two doors, one key each, at once, before they heard of the other's chest */
        sky_init(), chest(a, CHEST_A), chest(b, CHEST_B), settle(), both(2, "two chests");
        CHECK(use(a, 6) && use(b, 7)); settle(); both(0, "two doors at once");
        /* one key, two doors at once: both open, nothing left, and nothing left to need */
        sky_init(), chest(a, CHEST_A), settle(); CHECK(use(a, 6) && use(b, 7)); settle(); both(0, "one key, two doors");
        chest(b, CHEST_B), settle(), both(0, "the second key after both doors");
        const SshdKeyDungeon *d = sshd_keys_dungeon(SKY);
        CHECK(sshd_keys_stage_fits(d, "D100\0\0\0", 1) && sshd_keys_stage_fits(d, "D100\0\0\0", 2));
        CHECK(!sshd_keys_stage_fits(d, "D100\0\0\0", -1) && !sshd_keys_stage_fits(d, "D300\0\0\0", 1));
        /* reload: a save from before the chest, from between, from before the door */
        sky_init();
        Save s0 = save_of(b);
        chest(a, CHEST_A), settle();
        Save s1 = save_of(b);
        load(b, s0), settle(), both(1, "older save, the key is there");
        chest(b, CHEST_A), settle(), both(1, "older save, the chest again");
        CHECK(use(a, 6)); settle(); load(b, s1), settle();
        CHECK(door_open(b, 6) == false && count(b) == 1 && count(a) == 0);   /* (her door is shut again until his flags reach her) */
        stage_again(a), settle(), both(0, "older save, then his flags");
        /* partner away and back */
        sky_init();
        chest(a, CHEST_A), chest(b, CHEST_B); CHECK(use(a, 6)); H.n_out = G.n_out = 0;
        wait_(100); CHECK(count(a) == 0 && count(b) == 1);
        stage_again(&H), stage_again(&G), settle(), both(1, "back together");
        /* the ledger file lost: partner there, or not */
        for (int here = 0; here < 2; here++) {
            sky_init(), chest(a, CHEST_A), settle(), chest(b, CHEST_B), settle(), both(2, "two");
            memset(&a->keys, 0, sizeof a->keys), a->watch.armed = false;
            if (!here) { for (int i = 0; i < 200; i++) look(a); CHECK(count(a) == 2); }
            settle(), both(2, "lost file");
        }
        /* file lost, partner away, a door arrives by the flags later: never lowered below what closed doors need */
        sky_init(), chest(a, CHEST_A), settle();
        memset(&b->keys, 0, sizeof b->keys), b->watch.armed = false, a->n_out = 0;
        for (int i = 0; i < 200; i++) look(b);
        CHECK(count(b) == 1);
        /* a key that no listed chest explains: that dungeon is not lowered any more */
        sky_init(), chest(a, CHEST_A), settle();
        set_count(a, 2), look(a), settle(); CHECK(count(a) == 2 && count(b) == 1);
        wait_(SSHD_KEYS_CHEST_WAIT + 5); CHECK(a->keys.unsure >> SKY & 1 && count(a) == 2);
        /* no write in a scene, nor between a chest's flag and its key */
        sky_init(), chest(a, CHEST_A), sync_both(OK_);
        for (int i = 0; i < 200; i++) {
            int n = sshd_keys_look(&b->keys, &b->watch, SKY, count(b), b->scene, b->tbox, true, h_nonce, b);
            CHECK(n == count(b));
        }
        wait_(SSHD_KEYS_SETTLE + 5), both(1, "after the scene");
    }
}
static void stages(void) {
    const SshdKeyDungeon *d = sshd_keys_dungeon(SKY);
    CHECK(d && sshd_keys_stage_fits(d, "D100\0\0\0", 1) && sshd_keys_stage_fits(d, "B100\0\0\0", 1));
    CHECK(!sshd_keys_stage_fits(d, "F101\0\0\0", 1) && !sshd_keys_stage_fits(d, "\0\0\0\0\0\0\0", 1));
    CHECK(!sshd_keys_dungeon(BLOCK) && !sshd_keys_dungeon(8) && !sshd_keys_dungeon(14));
}
/* two games at random: chests, doors, scenes, lost and late messages, saves and loads, absences */
static uint32_t g_rnd = 1;
static int rnd(int n) { g_rnd ^= g_rnd << 13, g_rnd ^= g_rnd >> 17, g_rnd ^= g_rnd << 5; return (int)(g_rnd % (uint32_t)n); }
static void never_locked(const Game *g) {
    int shut = !door_open(g, 7) + !door_open(g, 6);
    int unfound = !(g->tbox >> CHEST_A & 1) + !(g->tbox >> CHEST_B & 1);
    CHECK(count(g) + unfound >= shut);   /* my closed doors can all be opened: keys in hand + chests still shut in MY world */
}
static void random_runs(int runs) {
    for (int r = 0; r < runs; r++) {
        sky_init();
        Game *g[2] = {&H, &G};
        Save sv[2] = {save_of(&H), save_of(&G)};
        for (int step = 0; step < 20; step++) {
            int p = rnd(2);
            switch (rnd(7)) {
            case 0: chest(g[p], rnd(2) ? CHEST_A : CHEST_B); break;
            case 1: use(g[p], rnd(2) ? 6 : 7); break;
            case 2: sync_both(rnd(4)); break;
            case 3: sv[p] = save_of(g[p]); break;
            case 4: load(g[p], sv[p]); if (rnd(2)) memset(&g[p]->keys, 0, sizeof g[p]->keys); break;
            case 5: H.n_out = G.n_out = 0; break;
            default: flush_late(); break;
            }
            wait_(rnd(3) ? SSHD_KEYS_SETTLE + 2 : rnd(5));
            wait_(SSHD_KEYS_SETTLE + 2);
            never_locked(&H), never_locked(&G);
        }
        /* everything arrives */
        stage_again(&H), stage_again(&G), settle(), stage_again(&H), stage_again(&G), settle();
        uint32_t backed[2] = {H.keys.backed, G.keys.backed};
        /* picked up = every chest either ledger knows (a save loaded back does not take a key out of the game) */
        int picked = 0;
        for (int c = CHEST_A; c <= CHEST_B; c++) picked += sshd_keys_add(&H.keys, (SshdKeyEv){SKY, SSHD_KEY_PICKED, SSHD_KEY_CHEST | (uint32_t)c}) == false;
        int open = door_open(&H, 7) + door_open(&H, 6);
        int right = picked - open < 0 ? 0 : picked - open;
        never_locked(&H), never_locked(&G);
        CHECK(!memcmp(H.scene, G.scene, sizeof H.scene));
        /* exact; but a game whose ledger file is gone and that has heard of no key from the partner keeps what its save holds (too many, never too few) */
        for (int p = 0; p < 2; p++) CHECK(backed[p] >> SKY & 1 ? count(g[p]) == right : count(g[p]) >= right);
    }
    printf("keys: %d random runs of two games\n", runs);
}

#include "test_sshd_keys_dungeons.inc"

int main(int argc, char **argv) {
    int only = argc > 1 ? argv[1][0] : 0;
    if (!only || only == 's') {
        two_chests_two_doors(), old_files(), complete_cases(), stages(), random_runs(3000);
        if (only) { printf("test_sshd_keys (Skyview): %d checks, %d failed\n", g_checks, g_fails); return g_fails ? 1 : 0; }
    }
    if (!only || only == 'd') {
        dungeons();
        if (only) { printf("test_sshd_keys (every dungeon): %d checks, %d failed\n", g_checks, g_fails); return g_fails ? 1 : 0; }
    }
    int act[4], how[4], runs = 0, short_alone = 0;
    for (int a = 0; a < N_ACT * N_ACT * N_ACT * N_ACT; a++)
        for (int m = 0; m < 4 * 4 * 4 * 4; m++) {
            for (int i = 0, x = a, y = m; i < 4; i++, x /= N_ACT, y /= 4) act[i] = x % N_ACT, how[i] = y % 4;
            CHECK(run(act, how, 4) >= 0);   /* in the end never too few, the two-at-one-door case included */
            runs++;
        }
    printf("keys: %d orders of pick up / use x host / guest x delivered / lost / repeated / late\n", runs);
    /* the plain cases, delivered: what each player holds */
    static const struct { const char *what; int n, act[3], h, g; } T[] = {
        {"one key, host uses it", 2, {PICK_H, USE_H}, 0, 1},   /* the guest keeps a copy: one too many, harmless */
        {"one key, guest picks it up and uses it", 2, {PICK_G, USE_G}, 1, 0},
        {"one key, both at one door at once", 2, {PICK_H, USE_BOTH}, 0, 0},
        {"two keys, one each", 2, {PICK_H, PICK_G}, 2, 2},
    };
    for (unsigned t = 0; t < sizeof T / sizeof T[0]; t++) {
        int ok[3] = {OK_, OK_, OK_};
        run(T[t].act, ok, T[t].n);
        printf("keys: %s -> host %d, guest %d\n", T[t].what, count(&H), count(&G));
        CHECK(count(&H) == T[t].h && count(&G) == T[t].g);
    }
    {   /* two keys, one each, not heard of yet, both used at the same door at once: ONE key was needed, the other comes back */
        int act2[3] = {PICK_H, PICK_G, USE_BOTH}, how2[3] = {LOST, LOST, OK_};
        run(act2, how2, 3);
        printf("keys: two keys, one each, both at one door before they heard of each other -> host %d, guest %d\n", count(&H), count(&G));
        CHECK(count(&H) == 1 && count(&G) == 1);
    }
    /* she is alone afterwards: what he picked up is in her game too (the world's key is gone for her) */
    game_init(&H, 1), game_init(&G, 2), look(&H), look(&G);
    pick(&H), deliver(&H, &G, OK_);
    short_alone += count(&G) != 1;
    /* a late joiner: nothing was delivered while she was away, the whole ledger comes at connect */
    game_init(&H, 1), game_init(&G, 2), look(&H), look(&G);
    pick(&H), pick(&H), use(&H, 40), H.n_out = 0, stage_again(&H), deliver(&H, &G, OK_);   /* (at a connect: the stage's flags, then the ledger) */
    CHECK(count(&G) == 1 && door_open(&G, 40));
    /* her save loaded back to before the key: the ledger (kept beside the save) gives it again */
    memset(G.dun, 0, sizeof G.dun), G.watch.armed = false, look(&G), look(&G);
    CHECK(count(&G) == 1);
    /* his save loaded back to before he used it: he has the floor again, and may use the door's key again */
    H.scene[40 / 16] = 0, memset(H.dun, 0, sizeof H.dun), H.watch.armed = false, look(&H), look(&H);
    CHECK(count(&H) == 2);   /* the door is shut again in his game: both keys are his again */
    /* she used a key HE had picked up, then loads a save from before both: the door is shut again, so the key is given again */
    game_init(&H, 1), game_init(&G, 2), look(&H), look(&G);
    pick(&H), deliver(&H, &G, OK_);
    CHECK(count(&G) == 1 && use(&G, 40));
    memset(G.dun, 0, sizeof G.dun), memset(G.scene, 0, sizeof G.scene), G.watch.armed = false, look(&G), look(&G);
    CHECK(count(&G) == 1);
    /* ---- keys held before the meeting, each pair of actions in both orders, delivered at once or late */
    for (int order = 0; order < 2; order++)
        for (int late = 0; late < 2; late++) {
            int how = late ? LATE : OK_;
            /* one world: both start with 1 */
            meet(1, 1);
            CHECK(count(&H) == 1 && count(&G) == 1);
            CHECK(use(order ? &G : &H, 40));
            talk(how), pick(order ? &H : &G), talk(how), flush_late();
            CHECK(count(&H) >= 1 && count(&G) >= 1);   /* one door open, one new key: both hold one */
            /* own saves: 2 and 0: the poorer gets them, and the next pick-up on top */
            meet(order ? 0 : 2, order ? 2 : 0);
            CHECK(count(&H) == 2 && count(&G) == 2);
            pick(order ? &G : &H), talk(how), flush_late();
            CHECK(count(&H) == 3 && count(&G) == 3);
            /* one start key, two different doors at once: never negative, both doors open, and a later key still reaches both */
            meet(1, 1);
            CHECK(use(order ? &G : &H, 40) && use(order ? &H : &G, 41));
            talk(how), flush_late();
            CHECK(door_open(&H, 40) && door_open(&H, 41) && door_open(&G, 40) && door_open(&G, 41) && count(&H) == 0 && count(&G) == 0);
            pick(order ? &G : &H), talk(how), flush_late();
            CHECK(count(&H) == 1 && count(&G) == 1);
            /* the guest leaves, both play on, the guest comes back: everything is sent again */
            meet(1, 1);
            if (order) pick(&G), pick(&H); else pick(&H), pick(&G);
            CHECK(use(&H, 40));
            H.n_out = G.n_out = 0;   /* (nothing of it was sent) */
            stage_again(&H), stage_again(&G), talk(how), flush_late(), talk(OK_), talk(OK_);
            CHECK(count(&H) >= 2 && count(&G) >= 2);   /* 1 + 2 - 1 */
            CHECK(count(&H) <= 3 && count(&G) <= 3);   /* and the resends did not add again */
            /* a third dungeon in between: each block has its own count */
            meet(1, 1);
            pick(order ? &G : &H), talk(how), flush_late();
            enter(&H, 8, 0), enter(&G, 8, 0), talk(how), flush_late();
            CHECK(count(&H) == 0 && count(&G) == 0);
            pick(order ? &H : &G), talk(how), flush_late();
            CHECK(count(&H) == 1 && count(&G) == 1);
            enter(&H, BLOCK, 2), enter(&G, BLOCK, 2), talk(OK_), talk(OK_);
            CHECK(count(&H) == 2 && count(&G) == 2);
            /* one side saves, the partner picks up, that side loads the save: the key is there again */
            meet(1, 1);
            Game *a = order ? &G : &H, *b = order ? &H : &G;
            uint16_t save[8];
            memcpy(save, a->dun, sizeof save);
            pick(b), talk(how), flush_late();
            CHECK(count(a) == 2);
            memcpy(a->dun, save, sizeof save), a->watch.armed = false, look(a), look(a);
            CHECK(count(a) == 2);
        }
    /* the guest joins with a COPY of a world that holds a picked-up key: exact if the ledger is there first, one too many if it comes later */
    for (int first = 0; first < 2; first++) {
        game_init(&H, 1), game_init(&G, 2), look(&H);
        pick(&H), H.n_out = 0;
        set_count(&G, 1);
        if (first) deliver(&H, &G, OK_), look(&G);
        else look(&G);
        talk(OK_), talk(OK_);
        CHECK(first ? count(&H) == 1 && count(&G) == 1 : count(&H) == 2 && count(&G) == 2);
    }
    /* ---- save and leave, load again: the counts stay, whatever arrives when (the two-device run had a host go from 3 to 6) */
    for (int who = 0; who < 3; who++)            /* host reloads, guest reloads, both */
        for (int partner_first = 0; partner_first < 2; partner_first++)
            for (int lost = 0; lost < 2; lost++) {   /* the ledger file is missing */
                meet(1, 1);
                CHECK(use(&H, 40)); talk(OK_), pick(&G), talk(OK_), talk(OK_);
                pick(&H), pick(&G), talk(OK_), talk(OK_);
                int h = count(&H), g = count(&G);
                CHECK(h == 3 && g == 3);   /* 1 + 3 - 1, and no more: nothing is added to a count */
                for (int again = 0; again < 3; again++) {
                    int gone = lost && again == 0;   /* lost once; the file is written again while playing */
                    if (who != 1) reload(&H, &G, partner_first, gone);
                    if (who != 0) reload(&G, &H, partner_first, gone);
                    talk(OK_), talk(OK_);
                    /* exact, except: the file lost AND the partner's ledger late, once, at most the picked-up keys again */
                    if (again == 0 && (!lost || partner_first)) CHECK(count(&H) == h && count(&G) == g);
                    if (again == 0) { CHECK(count(&H) >= h && count(&G) >= g && count(&H) <= h + 2 && count(&G) <= g + 2); h = count(&H), g = count(&G); }
                    CHECK(count(&H) == h && count(&G) == g);
                }
            }
    /* never above 15, never into the neighbouring bits */
    meet(14, 14);
    H.dun[WORD] |= 0xff0f;   /* the other flags of that word */
    pick(&H), pick(&G), talk(OK_), talk(OK_);
    CHECK(count(&H) == 15 && count(&G) == 15 && (H.dun[WORD] & 0xff0f) == 0xff0f && (G.dun[WORD] & 0xff0f) == 0);
    /* a new ledger (another adventure, or an older build's partner): nothing is given, nothing is taken */
    game_init(&H, 1), game_init(&G, 2), look(&H), look(&G);
    pick(&G), G.n_out = 0;
    sshd_flags_local_change(&H.sync, SSHD_FS_DUNGEON, "D301", WORD * 16 + (SB >> 4), 0);   /* the count's bits are never sent */
    CHECK(sshd_flags_flush(&H.sync) == 0 && H.n_out == 0 && count(&G) == 1);
    CHECK(!short_alone);
    /* the store: sizes, junk */
    SshdKeys k = {0};
    uint8_t b[128];
    for (int i = 0; i < 200; i++) sshd_keys_add(&k, (SshdKeyEv){BLOCK, SSHD_KEY_PICKED, (uint32_t)i});
    CHECK(k.n == SSHD_KEYS_MAX && sshd_keys_floor(&k, BLOCK, H.scene) == 15);
    CHECK(sshd_keys_encode(&k, 0, b) <= SSHD_INBOX_DATA && sshd_keys_receive(&k, b, 3) == -1 && sshd_keys_receive(&k, b, 12) == -1);
    printf("test_sshd_keys: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
