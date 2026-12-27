/* Every block of the key table, part of test_sshd_keys.c. A source is a chest (each player opens their own) or a one-off scene flag (shared: who does not get
 * the key from it in their own world gets it by the count). The stage file's order of rooms is not modelled: any door may be opened by whoever holds a key,
 * which is more than the game allows. After every step, delivered: both hold exactly sources taken - doors open. */
typedef struct { const char *name, *stage; int block; } Dun;
static const Dun DUN[] = {
    {"Lanayru Caves", "F303", 9}, {"Skyview", "D100", 11}, {"Ancient Cistern", "D101", 12}, {"Fire Sanctuary", "D201", 15},
    {"Mining Facility", "D300", 17}, {"Sandship", "D301", 18}, {"Sky Keep", "D003_0", 20},
};
static const SshdKeyDungeon *g_d;
static int g_chest[8], g_nchest, g_nsrc;   /* g_nsrc = all sources: the chests first, then the flags */
static void dun_init(const Dun *u) {
    game_init(&H, 1000), game_init(&G, 2000);
    g_block = u->block, g_st = u->stage;
    sshd_flags_stage_changed(&H.sync, u->stage), sshd_flags_stage_changed(&G.sync, u->stage);
    g_d = sshd_keys_dungeon((uint16_t)u->block);
    g_nchest = 0;
    for (int c = 0; c < 32; c++) if (g_d->chests >> c & 1) g_chest[g_nchest++] = c;
    g_nsrc = g_nchest + g_d->n_src;
    look(&H), look(&G);
}
static bool flag_on(const Game *g, int f) { return g->scene[f / 16] >> (f % 16) & 1; }
static bool can_take(const Game *g, int s) { return s < g_nchest ? !(g->tbox >> g_chest[s] & 1) : !flag_on(g, g_d->src[s - g_nchest]); }
static void set_flag(Game *g, int f) {
    g->scene[f / 16] |= (uint16_t)(1u << (f % 16));
    sshd_flags_local_change(&g->sync, SSHD_FS_SCENE, g_st, (uint16_t)f, 1);
}
static void give(Game *g) { set_count(g, count(g) + 1); look(g); sshd_flags_flush(&g->sync); }
static void frames(Game *g, int n) { for (int i = 0; i < n; i++) look(g); }
/* the three parts of a take: what shows first, then (some seconds later) the rest. key_first: the source that gives its key before it sets its flag */
static void take_begin(Game *g, int s, bool key_first) {
    if (s < g_nchest) g->tbox |= 1u << g_chest[s], look(g);
    else if (key_first) give(g);
    else set_flag(g, g_d->src[s - g_nchest]), look(g);
}
static void take_end(Game *g, int s, bool key_first) {
    frames(g, 300);
    if (s >= g_nchest && key_first) set_flag(g, g_d->src[s - g_nchest]), look(g), sshd_flags_flush(&g->sync);
    else give(g);
}
static bool take(Game *g, int s, bool key_first) {
    if (!can_take(g, s)) return false;
    take_begin(g, s, key_first), take_end(g, s, key_first);
    return true;
}
static int shut_doors(const Game *g) { int n = 0; for (int i = 0; i < g_d->n_doors; i++) n += !door_open(g, g_d->door[i][0]); return n; }
static void locked_out(const Game *g) {
    int untaken = 0;
    for (int s = 0; s < g_nsrc; s++) untaken += can_take(g, s);
    CHECK(count(g) + untaken >= shut_doors(g));
}
static void no_doubt(void) { CHECK(!H.keys.unsure && !G.keys.unsure); }
static void quiet_(void) { sync_both(OK_); wait_(SSHD_KEYS_SETTLE + 3); sync_both(OK_); wait_(SSHD_KEYS_SETTLE + 3); }

/* every order of sources and doors with a key in hand, and for each step the host, the guest, or both at once */
static int g_seq[8], g_who[8], g_orders;
static void play(const Dun *u, int n, bool key_first) {
    dun_init(u);
    int taken = 0, opened = 0;
    for (int i = 0; i < n; i++) {
        int x = g_seq[i], who = g_who[i];
        if (x < g_nsrc) {
            if (who < 2) take(who ? &G : &H, x, key_first);
            else {   /* both, before either heard of the other */
                take_begin(&H, x, key_first), take_begin(&G, x, key_first);
                take_end(&H, x, key_first), take_end(&G, x, key_first);
            }
            taken++;
        } else {
            int f = g_d->door[x - g_nsrc][0];
            if (who < 2) CHECK(use(who ? &G : &H, f));
            else { bool a = use(&H, f), b = use(&G, f); CHECK(a && b); }
            opened++;
        }
        quiet_();
        both(taken - opened, u->name);
        locked_out(&H), locked_out(&G);
    }
    CHECK(shut_doors(&H) == 0 && shut_doors(&G) == 0);
    no_doubt();
    g_orders++;
}
static void orders(const Dun *u, int n, int at, unsigned used, int held, int actors) {
    if (at == n) {
        for (int w = 0, total = 1; w < total; w++) {
            if (!w) for (int i = 0; i < n; i++) total *= actors;
            for (int i = 0, x = w; i < n; i++, x /= actors) g_who[i] = x % actors;
            play(u, n, w & 1);
        }
        return;
    }
    for (int x = 0; x < n; x++) {
        bool source = x < g_nsrc;
        if (used >> x & 1 || (!source && !held)) continue;
        g_seq[at] = x;
        orders(u, n, at + 1, used | 1u << x, held + (source ? 1 : -1), actors);
    }
}
/* at random: losses, late and repeated messages, saves and loads, a lost ledger file, absences, a flag of the partner's in the middle of my own take */
static void dun_random(const Dun *u, int runs) {
    for (int r = 0; r < runs; r++) {
        dun_init(u);
        Game *g[2] = {&H, &G};
        Save sv[2] = {save_of(&H), save_of(&G)};
        bool key_first = r & 1;
        for (int step = 0; step < 24; step++) {
            int p = rnd(2);
            switch (rnd(8)) {
            case 0: take(g[p], rnd(g_nsrc), key_first); break;
            case 1: use(g[p], g_d->door[rnd(g_d->n_doors)][0]); break;
            case 2: sync_both(rnd(4)); break;
            case 3: sv[p] = save_of(g[p]); break;
            case 4: load(g[p], sv[p]); if (rnd(2)) memset(&g[p]->keys, 0, sizeof g[p]->keys); break;
            case 5: H.n_out = G.n_out = 0; break;
            case 6: {   /* both at one source, the partner's word arrives in the middle of mine */
                int s = rnd(g_nsrc);
                if (!can_take(g[p], s) || !can_take(g[!p], s)) break;
                take_begin(g[p], s, key_first), take(g[!p], s, key_first), sync_both(OK_), take_end(g[p], s, key_first);
                break;
            }
            default: flush_late(); break;
            }
            wait_(rnd(3) ? SSHD_KEYS_SETTLE + 2 : rnd(5));
            wait_(SSHD_KEYS_SETTLE + 2);
            locked_out(&H), locked_out(&G);
        }
        stage_again(&H), stage_again(&G), settle(), stage_again(&H), stage_again(&G), settle();
        uint32_t backed[2] = {H.keys.backed, G.keys.backed};
        int known_n = 0, open = g_d->n_doors - shut_doors(&H);
        for (int s = 0; s < g_nsrc; s++) {
            SshdKeyEv e = {(uint16_t)u->block, SSHD_KEY_PICKED, s < g_nchest ? SSHD_KEY_CHEST | (uint32_t)g_chest[s] : SSHD_KEY_FLAG | g_d->src[s - g_nchest]};
            known_n += !sshd_keys_add(&H.keys, e);
        }
        int right = known_n - open < 0 ? 0 : known_n - open;
        locked_out(&H), locked_out(&G);
        CHECK(!memcmp(H.scene, G.scene, sizeof H.scene));
        no_doubt();
        for (int p = 0; p < 2; p++) CHECK(backed[p] >> u->block & 1 ? count(g[p]) == right : count(g[p]) >= right);
        /* and it can always be finished: take what is still there, open what is shut */
        for (int round = 0; round < 8 && (shut_doors(&H) || shut_doors(&G)); round++) {
            for (int s = 0; s < g_nsrc; s++) take(&H, s, key_first), take(&G, s, key_first);
            quiet_();
            for (int i = 0; i < g_d->n_doors; i++) use(&H, g_d->door[i][0]);
            stage_again(&H), stage_again(&G), settle();
        }
        CHECK(!shut_doors(&H) && !shut_doors(&G));
    }
}
/* a save that already holds too many or too few keys; a partner offline or in another dungeon; an older ledger of the raise-only kind */
static void heals(const Dun *u) {
    for (int wrong = 0; wrong <= 6; wrong++) {
        dun_init(u);
        take(&H, 0, false), quiet_();
        int doors = 0;
        if (g_nsrc > 1) { take(&G, 1, false); quiet_(); CHECK(use(&H, g_d->door[0][0])); quiet_(); doors = 1; }
        int right = (g_nsrc > 1 ? 2 : 1) - doors;
        set_count(&G, wrong), G.watch.armed = false, H.n_out = G.n_out = 0;   /* loaded like this, the host away */
        frames(&G, SSHD_KEYS_SETTLE + 5);
        CHECK(count(&G) == right);
    }
}
static void dungeons(void) {
    g_rnd = 7;
    for (unsigned i = 0; i < sizeof DUN / sizeof DUN[0]; i++) {
        const Dun *u = &DUN[i];
        int before = g_fails;
        dun_init(u);
        CHECK(g_d && g_nsrc == g_d->n_doors);
        CHECK(sshd_keys_stage_fits(g_d, u->stage[0] == 'D' && u->stage[1] == '0' ? "D003_0\0" : u->stage, 1));
        g_orders = 0;
        orders(u, g_nsrc + g_d->n_doors, 0, 0, 0, 3);
        dun_random(u, 600);
        heals(u);
        printf("keys: %-16s block %2d: %d source(s), %d door(s): %d plays of every order x who, 600 random runs%s\n", u->name, u->block, g_nsrc,
               g_d->n_doors, g_orders, g_fails == before ? "" : "  FAILED");
        fflush(stdout);
    }
}
