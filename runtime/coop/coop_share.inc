// What one player buys or gains reaches the other: the game side of sshd/coop/sshd_share.[ch] (included by coop_flags.c; rules in
// sshd/docs/coop-story-design.md, "Bought or gained by either"). LARECOMP_COOP_SHARE_ITEMS=0 = off.
// The pouch, item check and health capacity are read and written in the live file (its base: the rupee word - 0xa5e); counters and item flags through the
// game's item manager; a pouch thing is made with the game's own item actor, so that the game fills in durability and contents.

#define LIVE_FILE (SAVE_RUPEES - 0xa5eull)
#define F_POUCH 0x7c0
#define F_CHECK 0x7e0
#define F_CAPACITY 0x5302
#define F_HEALTH 0x5306
#define PROFILE_ITEM 641

static SshdShare g_shr;                 // the ledger of this adventure
static uint64_t g_shr_mark;             // the adventure it belongs to (0 = none yet)
static bool g_shr_store;
static SshdBuyWatch g_watch;
static SshdSpots g_spots;
static SshdOwn g_own, g_own_prev;
static SshdHold g_peer;
// g_peer_have (declared above): the partner's holdings, of this adventure, on this connection
static uint64_t g_own_since;            // the frame my holdings last changed
static uint64_t g_quiet_until;          // the watcher takes what arrives until then for the co-op layer's own doing
static uint64_t g_skip_until[SSHD_SH_KEYS];
static struct { int key, level, tries; uint64_t at; SshdActKind kind; } g_give = {-1, 0, 0, 0, SSHD_ACT_NONE};
static uint8_t g_heart_flag[8];         // Heart Container "collected" flags seen in this stage
static int g_n_heart;
static uint32_t g_shr_serial;
static uint64_t g_shr_waited;           // bit per key: "it waits" has been said

// a log budget per kind, apart from the change lines (they were used up long before the first purchase)
enum { SL_BUY, SL_GIVE, SL_WAIT, SL_REFUSE, SL_MARK, SL_KINDS };
static unsigned g_slog[SL_KINDS];
#define SHLOG(kind, ...) do { if (g_slog[kind] < 400) { g_slog[kind]++; LOG(__VA_ARGS__); } } while (0)

static void share_read(SshdOwn *o) {
    memset(o, 0, sizeof *o);
    for (int i = 0; i < SSHD_POUCH_SLOTS; i++) o->pouch[i] = *(volatile uint32_t *)(uintptr_t)(LIVE_FILE + F_POUCH + 4ull * i);
    for (int i = 0; i < SSHD_CHECK_SLOTS; i++) o->check[i] = *(volatile uint32_t *)(uintptr_t)(LIVE_FILE + F_CHECK + 4ull * i);
    o->capacity = rd16(LIVE_FILE + F_CAPACITY);
    for (unsigned id = 1; id < 200; id++) { uint16_t v = item_value(id); if (v && v != 0xffff) sshd_own_flag_set(o, id); }
#define NUM(id) (item_value(id) == 0xffff ? 0 : item_value(id))
    o->pieces = NUM(509), o->pouch_exp = NUM(490), o->wallets = NUM(508);
    o->ammo[0] = NUM(493), o->ammo[1] = NUM(498), o->ammo[2] = NUM(499);
#undef NUM
    o->have_weapon[0] = sshd_own_flag(o, 52) || sshd_own_flag(o, 105);
    o->have_weapon[1] = sshd_own_flag(o, 19) || sshd_own_flag(o, 90) || sshd_own_flag(o, 91);
    o->have_weapon[2] = sshd_own_flag(o, 92);
    o->have_pouch = sshd_own_flag(o, 112) && story_value(SSHD_STORY_POUCH_UNLOCKED) > 0 && story_value(SSHD_STORY_POUCH_UNLOCKED) != 0xffff;
}

// ---- the ledger's file: <co-op folder>/coop_share.txt, one line per entry, the adventure first; other adventures' lines are kept
static void share_path(char *out, size_t cap, const char *tail) { const char *e = getenv("LARECOMP_SAVE_DIR"); snprintf(out, cap, "%s/coop_share.txt%s", e && *e ? e : g_save_dir, tail); }
static void share_file(uint64_t mark, bool load) {
    static char text[48000];
    char path[600], tmp[600], line[200];
    share_path(path, sizeof path, ""), share_path(tmp, sizeof tmp, ".tmp");
    FILE *in = fopen(path, "rb");
    if (!in && rename(tmp, path) == 0) in = fopen(path, "rb");
    FILE *out = load ? NULL : fopen(tmp, "wb");
    while (in && fgets(line, sizeof line, in)) {
        char *end;
        uint64_t m = strtoull(line, &end, 16);
        while (*end == ' ') end++;
        if (m != mark) { if (out) fputs(line, out); }
        else if (load) sshd_share_line(&g_shr, end);
    }
    if (in) fclose(in);
    if (load) return;
    if (!out) { SHLOG(SL_REFUSE, "[coopshare] the ledger could not be written to %s\n", tmp); return; }
    sshd_share_write(&g_shr, (unsigned long long)mark, text, sizeof text);
    fputs(text, out);
    if (fclose(out)) return;
    if (rename(tmp, path) != 0) remove(path), rename(tmp, path);
}

static void set_item_value(unsigned id, unsigned value) {
    uint64_t m = rd64(M_ITEM);
    if (!m) return;
    gcall(rd64(rd64(m) + VT_SETVAL), m, id, value);
    commit_flags();
}
static void capacity_up(void) {   // one heart more, and full (the game's own pick-up heals)
    uint16_t c = rd16(LIVE_FILE + F_CAPACITY);
    if (c >= 80) return;
    wr16(LIVE_FILE + F_CAPACITY, (uint16_t)(c + 4));
    wr16(LIVE_FILE + F_HEALTH, (uint16_t)(c + 4));
}
// Does what the act asks. false: it could not be done now (no actor made).
static bool share_do(const SshdAct *a) {
    switch (a->kind) {
    case SSHD_ACT_ITEM: return give_item_real(a->item, 4);
    case SSHD_ACT_FLAG:
        set_item_value(a->item, 1);
        if (a->item == 71 || a->item == 140) post_grant(a->item);
        return true;
    case SSHD_ACT_UPGRADE: case SSHD_ACT_ENTRY:
        wr32(LIVE_FILE + (a->area ? F_CHECK : F_POUCH) + 4ull * (unsigned)a->slot, a->entry);
        if (a->kind == SSHD_ACT_UPGRADE) set_item_value(a->item, 1);
        return true;
    case SSHD_ACT_PIECE: {
        unsigned p = (unsigned)g_own.pieces + 1;
        set_item_value(509, p), set_item_value(489, p % 4), set_item_value(94, 1);
        if (p % 4 == 0) capacity_up();
        return true;
    }
    case SSHD_ACT_CONTAINER: set_item_value(93, 1); capacity_up(); return true;
    case SSHD_ACT_POUCH: set_item_value(490, (unsigned)g_own.pouch_exp + 1), set_item_value(113, 1); return true;
    case SSHD_ACT_WALLET: set_item_value(508, (unsigned)g_own.wallets + 1), set_item_value(199, 1); return true;
    case SSHD_ACT_AMMO: {
        static const struct { uint16_t of, id, n; } B[] = {{57, 60, 10}, {57, 57, 5}, {7, 8, 10}, {7, 7, 1}, {40, 41, 10}, {40, 40, 5}};
        int left = a->count, made = 0;
        for (unsigned i = 0; i < sizeof B / sizeof *B; i++)
            while (B[i].of == a->item && left >= B[i].n && made < 12) { if (!give_item_real(B[i].id, 4)) return made > 0; left -= B[i].n, made++; }
        return true;
    }
    default: return false;
    }
}

// ---- the partner's events
static void share_receive(uint16_t type, const uint8_t *d, int len) {
    if (!g_share_items || g_sync.adv == SSHD_ADV_OTHER || !g_sync.adv_mark || g_shr_mark != g_sync.adv_mark) return;   // (said again)
    uint64_t mark = 0;
    if (type == SSHD_EV_HOLD) {
        SshdHold h;
        if (g_sync.adv == SSHD_ADV_SAME && sshd_share_decode_hold(d, len, &mark, &h) && mark == g_shr_mark) g_peer = h, g_peer_have = true;
    } else if (type == SSHD_EV_MARKS) {
        int n = sshd_share_decode_marks(&g_shr, d, len, g_shr_mark);
        if (n > 0) { g_shr_store = true; SHLOG(SL_MARK, "[coopshare] %d places the partner has taken something from are noted\n", n); }
    } else if (type == SSHD_EV_BUY) {
        SshdBuy b;
        if (!sshd_share_decode_buy(d, len, &mark, &b) || mark != g_shr_mark) return;
        bool fresh = true;
        for (int i = 0; i < g_shr.n_in; i++) fresh &= g_shr.in[i].serial != b.serial;
        if (b.kind != SSHD_BUY_ONCE && sshd_share_in_add(&g_shr, &b)) {
            if (fresh) {
                g_shr_store = true;
                SHLOG(SL_BUY, "[coopshare] the partner bought %s (item %u x%u, %u rupees): it is given to me as well\n",
                      b.kind == SSHD_BUY_SHIELD ? sshd_share_name(b.key) : b.kind == SSHD_BUY_AMMO ? "ammunition" : "a potion", b.item, b.amount, b.price);
            }
            return;
        }
        if (b.kind == SSHD_BUY_ONCE) {   // (the levelling gives the thing; here only: did we both pay for it?)
            bool seen = false;
            for (int i = 0; i < g_shr.n_done; i++) seen |= g_shr.done[i] == b.serial;
            CoopSshdView v;
            if (!seen) {
                sshd_share_in_done(&g_shr, b.serial), g_shr_store = true;
                SHLOG(SL_BUY, "[coopshare] the partner bought %s for %u rupees: it becomes mine too\n", sshd_share_name(b.key), b.price);
                if (coop_sshd_view(&v) && !v.host) {
                    uint16_t back = sshd_share_once(&g_shr, &b, true);
                    int cur = wallet_now();
                    if (back && cur >= 0) { set_item_value(RUPEE_FLAG, (unsigned)(cur + back)); SHLOG(SL_BUY, "[coopshare] we both bought %s: my %u rupees go back to the wallet\n", sshd_share_name(b.key), back); }
                }
            }
        }
        uint8_t ack[SSHD_BUYACK_SIZE];
        sshd_share_encode_ack(b.serial, ack);
        h_send(NULL, SSHD_EV_BUYACK, ack, sizeof ack);
    } else if (type == SSHD_EV_BUYACK) {
        uint32_t serial;
        if (sshd_share_decode_ack(d, len, &serial)) sshd_share_ack(&g_shr, serial), g_shr_store = true;
    }
}

// delete the item / Heart Container actor of a pick-up that has been taken for both
static void share_remove_actor(unsigned flag) {
    uint64_t pl = rd64(PLAYER);
    if (!pl) return;
    uint64_t n = actor_list_head(pl);
    for (int i = 0; i < 8192 && n >= GUEST_LO && n < GUEST_HI && !(n % 8); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (a < GUEST_LO || a >= GUEST_HI || a % 8) continue;
        unsigned prof = rd16(a + 0x10);
        uint32_t p = *(volatile uint32_t *)(uintptr_t)(a + 0xc);
        if ((prof == PROFILE_HEART_CONTAINER && ((p >> 8) & 0xff) == flag) || (prof == PROFILE_ITEM && (p & 0x1ff) == 94 && ((p >> 10) & 0xff) == flag)) {
            gcall4(DELETE_REQUEST, a, 0, 0, 0);
            SHLOG(SL_MARK, "[coopshare] the %s here was taken for both of us: removed (scene #%u)\n", prof == PROFILE_ITEM ? "Heart Piece" : "Heart Container", flag);
        }
    }
}
// report(): a scene flag of my own went up (id < 128)
static void share_scene_up(uint64_t frame, uint16_t id) {
    if (!g_share_items) return;
    int type = g_tbox_change_frame == frame ? SSHD_SPOT_CHEST : g_item_change_frame == frame ? SSHD_SPOT_PICKUP : 0;
    for (int i = 0; i < g_n_heart; i++) if (g_heart_flag[i] == id) type = SSHD_SPOT_HEART;
    int n = g_shr.n_mark;
    if (type) sshd_share_spot(&g_spots, &g_shr, g_stage, (uint8_t)id, type, frame);
    if (g_shr.n_mark != n) g_shr_store = true;
}
static void share_heart_seen(unsigned id) {
    for (int i = 0; i < g_n_heart; i++) if (g_heart_flag[i] == id) return;
    if (g_n_heart < 8) g_heart_flag[g_n_heart++] = (uint8_t)id;
}
static void share_reset(void) {   // the game's memory is another one now
    memset(&g_watch, 0, sizeof g_watch), memset(&g_spots, 0, sizeof g_spots);
    g_peer_have = false, g_give.key = -1, g_own_since = 0, g_quiet_until = 0, g_n_heart = 0, g_shr_waited = 0;
    memset(g_skip_until, 0, sizeof g_skip_until);
}
static void share_buys_in(uint64_t frame) {   // the partner's bought things, one at a time, when I can take them
    if (frame % 90 || g_give.key >= 0 || frame < g_quiet_until) return;   // (one thing at a time: the levelling and a bought thing must not both give it)
    for (int i = 0; i < g_shr.n_in; i++) {
        SshdBuy b = g_shr.in[i];
        SshdAct a = sshd_share_buy_act(&g_own, &b);
        const char *what = b.kind == SSHD_BUY_SHIELD ? sshd_share_name(b.key) : b.kind == SSHD_BUY_AMMO ? "the ammunition" : "the potion";
        if (a.kind == SSHD_ACT_WAIT) {
            if (!(g_shr_waited >> b.key & 1)) {
                g_shr_waited |= 1ull << b.key;
                SHLOG(SL_WAIT, "[coopshare] %s bought by the partner waits: %s\n", what, a.why == 1 ? "my pouch is full" : "I have no Adventure Pouch yet");
                char msg[96];
                snprintf(msg, sizeof msg, "%s: free a pouch slot to get %s", a.why == 1 ? "Pouch full" : "No pouch yet", what);
                coop_toast_push(msg);
            }
            continue;
        }
        if (a.kind == SSHD_ACT_REFUSE) {
            SHLOG(SL_REFUSE, "[coopshare] %s bought by the partner: not given (%s). The buyer keeps theirs, nothing more was paid\n", what,
                  a.why == 3 ? "I have no empty bottle" : a.why == 4 ? "I do not have the weapon for it" : "I hold one already");
            if (a.why == 3 || a.why == 4) {   // (nothing is missing for somebody who holds one already)
                char msg[96];
                snprintf(msg, sizeof msg, "Your partner bought %s: you have no %s", what, a.why == 3 ? "empty bottle for yours" : "weapon for it yet");
                coop_toast_push(msg);
            }
        } else if (!share_do(&a)) continue;
        else {
            SHLOG(SL_GIVE, "[coopshare] given: %s, bought by the partner (item %u x%u)\n", what, a.item, a.count);
            char msg[96];
            snprintf(msg, sizeof msg, "Your partner bought %s for both of you", what);
            coop_toast_push(msg);
            g_quiet_until = frame + 300;
        }
        uint8_t ack[SSHD_BUYACK_SIZE];
        sshd_share_encode_ack(b.serial, ack);
        sshd_share_in_done(&g_shr, b.serial), g_shr_store = true;
        h_send(NULL, SSHD_EV_BUYACK, ack, sizeof ack);
        return;
    }
}

static void share_level(uint64_t frame, const SshdHold *mine) {
    if (g_give.key >= 0) {   // one at a time: wait until it shows in my own save
        if (mine->n[g_give.key] >= g_give.level) {
            SHLOG(SL_GIVE, "[coopshare] f%llu now mine: %s\n", (unsigned long long)frame, sshd_share_name(g_give.key));
            g_give.key = -1;
        } else if (frame - g_give.at > 420) {
            if (++g_give.tries >= 3) {
                SHLOG(SL_REFUSE, "[coopshare] f%llu %s did not arrive after 3 tries: tried again in a minute\n", (unsigned long long)frame, sshd_share_name(g_give.key));
                g_skip_until[g_give.key] = frame + 3600, g_give.tries = 0;
            }
            g_give.key = -1;
        }
        g_quiet_until = frame + 120;
        return;
    }
    if (frame % 30 || frame < g_quiet_until) return;
    uint16_t scene[8];
    for (int i = 0; i < 8; i++) scene[i] = rd16(W_SCENE + 2 * i);
    uint64_t skip = sshd_share_chest_wait(&g_shr, mine, g_stage, scene);
    for (int k = 0; k < SSHD_SH_KEYS; k++) if (frame < g_skip_until[k]) skip |= 1ull << k;
    SshdAct a = sshd_share_next(&g_own, &g_peer, skip);
    if (a.kind == SSHD_ACT_NONE) return;
    if (a.kind == SSHD_ACT_WAIT) {
        if (!(g_shr_waited >> a.key & 1)) {
            g_shr_waited |= 1ull << a.key;
            SHLOG(SL_WAIT, "[coopshare] f%llu %s from the partner waits: %s\n", (unsigned long long)frame, sshd_share_name(a.key), a.why == 1 ? "my pouch is full" : "I have no Adventure Pouch yet");
            if (a.why == 1) {
                char msg[96];
                snprintf(msg, sizeof msg, "Pouch full: free a slot to get %s", sshd_share_name(a.key));
                coop_toast_push(msg);
            }
        }
        return;
    }
    bool note = a.kind == SSHD_ACT_FLAG && a.key >= SSHD_SH_SHIELD && mine->n[a.key];   // (only writing down a shield I hold)
    int level = mine->n[a.key] + 1;
    if (a.kind == SSHD_ACT_UPGRADE && a.key >= SSHD_SH_SHIELD) level = 1;
    if (!share_do(&a)) return;
    g_quiet_until = frame + 120;
    if (note) return;
    SHLOG(SL_GIVE, "[coopshare] f%llu the partner has %s and I do not: giving it (item %u, %s)\n", (unsigned long long)frame, sshd_share_name(a.key), a.item,
          a.kind == SSHD_ACT_ITEM ? "the game's item" : a.kind == SSHD_ACT_UPGRADE ? "mine grows a size" : "counter / flag");
    g_shr_waited &= ~(1ull << a.key);
    char msg[96];
    snprintf(msg, sizeof msg, "You get %s, as your partner", sshd_share_name(a.key));
    coop_toast_push(msg);
    g_give.key = a.key, g_give.level = level, g_give.at = frame, g_give.kind = a.kind;
}

static void share_tick(uint64_t frame) {
    if (!g_share_items || g_title || g_log_only || g_loop) return;
    if (g_sync.adv_mark && g_sync.adv != SSHD_ADV_OTHER && g_sync.adv_mark != g_shr_mark) {
        memset(&g_shr, 0, sizeof g_shr), share_reset();
        g_shr_mark = g_sync.adv_mark;
        share_file(g_shr_mark, true);
        g_shr_store = false;
    }
    if (!coop_sshd_partner_up()) g_peer_have = false;
    // (a Silent Realm takes the items away for its length: nothing is read there)
    if (!g_shr_mark || g_shr_mark != g_sync.adv_mark || g_sync.adv == SSHD_ADV_OTHER || g_frames_in_play < 120 || g_stage[0] == 'S') { g_watch.armed = false, g_own_since = frame; return; }
    share_read(&g_own);
    int money = wallet_now();
    if (money < 0) return;
    if (g_quiet_money) g_watch.rupees = (uint32_t)money, g_quiet_money = false;   // (the partner's rupees came or went: not my purchase)
    SshdHold mine, was;
    sshd_share_hold(&g_own, &mine);
    if (!g_watch.armed) g_own_prev = g_own, g_own_since = frame;
    sshd_share_hold(&g_own_prev, &was);
    if (memcmp(&mine, &was, sizeof mine)) {
        g_own_since = frame;
        if (frame >= g_quiet_until && g_watch.armed)
            for (int k = 0; k < SSHD_SH_NET; k++)
                if (mine.n[k] > was.n[k]) {
                    int n = g_shr.n_mark;
                    sshd_share_rise(&g_spots, &g_shr, g_stage, (uint8_t)k, mine.n[k], frame);
                    if (g_shr.n_mark != n) g_shr_store = true;
                }
    }
    g_own_prev = g_own;
    // purchases
    if (frame < g_quiet_until && g_watch.armed) {
        uint32_t spent = g_watch.spent;
        sshd_share_watch_rebase(&g_watch, &g_own, (uint32_t)money);
        g_watch.spent = spent;
    } else {
        SshdBuy b[4];
        int n = sshd_share_watch(&g_watch, &g_own, (uint32_t)money, frame, b, 4);
        for (int i = 0; i < n; i++) {
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            b[i].serial = ((uint32_t)t.tv_sec * 2654435761u) ^ (uint32_t)t.tv_nsec ^ (++g_shr_serial * 0x9e3779b9u);
            SHLOG(SL_BUY, "[coopshare] f%llu I bought %s (item %u x%u) for %u rupees: for the partner too\n", (unsigned long long)frame,
                  b[i].kind == SSHD_BUY_AMMO ? "ammunition" : b[i].kind == SSHD_BUY_POTION ? "a potion" : sshd_share_name(b[i].key), b[i].item, b[i].amount, b[i].price);
            sshd_share_out_add(&g_shr, b[i]), g_shr_store = true;
            CoopSshdView v;
            if (b[i].kind == SSHD_BUY_ONCE && coop_sshd_view(&v) && !v.host) {
                uint16_t back = sshd_share_once(&g_shr, &b[i], false);
                if (back) { set_item_value(RUPEE_FLAG, (unsigned)(money + back)); SHLOG(SL_BUY, "[coopshare] we both bought %s: my %u rupees go back to the wallet\n", sshd_share_name(b[i].key), back); }
            }
        }
    }
    bool calm = !in_event() && frame - g_own_since >= 180 && g_frames_in_play >= 180 && g_n_pg == 0;
    // the places I took something from that the partner holds too, and the partner's that I hold: set here, so nothing is there twice
    if (calm && frame % 60 == 0) {
        uint16_t scene[8];
        for (int i = 0; i < 8; i++) scene[i] = rd16(W_SCENE + 2 * i);
        SshdMark m;
        for (int from = 0; sshd_share_mark_due(&g_shr, &mine, g_stage, scene, &from, &m);) {
            or_bits(W_SCENE, m.flag, 1);
            g_snap.scene[m.flag / 16] |= (uint16_t)(1u << (m.flag % 16));
            scene[m.flag / 16] |= (uint16_t)(1u << (m.flag % 16));
            if (rd64(M_SCENE)) wr8(rd64(M_SCENE) + 0x4c, 1);
            SHLOG(SL_MARK, "[coopshare] f%llu %s from scene flag #%u of %.8s was given to me: taken here too\n", (unsigned long long)frame, sshd_share_name(m.key), m.flag, g_stage);
            share_remove_actor(m.flag);
        }
    }
    if (coop_sshd_partner_up()) {
        static uint64_t said_at;
        static SshdHold said;
        if (calm && (frame - said_at >= 300 || frame < said_at || memcmp(&said, &mine, sizeof said))) {
            uint8_t b[96];
            for (int from = 0, len; (len = sshd_share_encode_marks(&g_shr, g_shr_mark, from, b)) > 0; from += SSHD_MARKS_PER_EVENT) h_send(NULL, SSHD_EV_MARKS, b, len);
            if (g_sync.adv == SSHD_ADV_SAME) sshd_share_encode_hold(&mine, g_shr_mark, b), h_send(NULL, SSHD_EV_HOLD, b, SSHD_HOLD_SIZE);
            said = mine, said_at = frame;
        }
        if (frame % 180 == 0)
            for (int i = 0; i < g_shr.n_out; i++) {
                uint8_t b[SSHD_BUY_SIZE];
                sshd_share_encode_buy(&g_shr.out[i], g_shr_mark, b);
                h_send(NULL, SSHD_EV_BUY, b, sizeof b);
            }
    }
    if (calm && g_sync.adv == SSHD_ADV_SAME) {
        share_buys_in(frame);
        if (g_peer_have && coop_sshd_partner_up()) share_level(frame, &mine);
    } else if (g_give.key >= 0) share_level(frame, &mine);
    if (g_shr_store) share_file(g_shr_mark, false), g_shr_store = false;
}
