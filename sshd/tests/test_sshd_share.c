/* test_sshd_share.c - what one player buys or gains reaches the other (sshd/coop/sshd_share.[ch]): the reported case, pouch / shield / bag rules,
 * bought consumables, the purchase watcher, the ledger, marks, and random runs of two games with lost, repeated and reordered messages and reloaded saves. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../coop/sshd_share.h"
#include "../coop/sshd_flags.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { if (g_fail++ < 40) printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- a game: the save's own things; do_act is coop_share.inc's share_do */
static void item(SshdOwn *o, uint16_t id) { sshd_own_flag_set(o, id); }
static SshdOwn fresh(void) {
    SshdOwn o;
    memset(&o, 0, sizeof o);
    o.capacity = 24, o.have_pouch = true;
    return o;
}
static int free_slot(const SshdOwn *o) {
    for (int i = 0; i < 4 + o->pouch_exp && i < SSHD_POUCH_SLOTS; i++) if (!(o->pouch[i] & 0xffff)) return i;
    return -1;
}
static void put_pouch(SshdOwn *o, uint32_t e) { int i = free_slot(o); CHECK(i >= 0); if (i >= 0) o->pouch[i] = e; }
static void do_act(SshdOwn *o, const SshdAct *a) {
    switch (a->kind) {
    case SSHD_ACT_ITEM: put_pouch(o, a->item); break;
    case SSHD_ACT_FLAG: item(o, a->item); break;
    case SSHD_ACT_UPGRADE: case SSHD_ACT_ENTRY:
        CHECK((a->entry & 0xffff) == a->item);
        if (a->area) o->check[a->slot] = a->entry; else o->pouch[a->slot] = a->entry;
        if (a->kind == SSHD_ACT_UPGRADE) item(o, a->item);
        break;
    case SSHD_ACT_PIECE: o->pieces++; if (o->pieces % 4 == 0) o->capacity += 4; break;
    case SSHD_ACT_CONTAINER: item(o, 93), o->capacity += 4; break;
    case SSHD_ACT_POUCH: o->pouch_exp++; item(o, 113); break;
    case SSHD_ACT_WALLET: o->wallets++; item(o, 199); break;
    default: break;
    }
}
static int level(SshdOwn *me, const SshdOwn *them) {   /* level until nothing more: how many things were done */
    SshdHold h;
    sshd_share_hold(them, &h);
    int n = 0;
    while (n < 100) {
        SshdAct a = sshd_share_next(me, &h, 0);
        if (a.kind == SSHD_ACT_NONE || a.kind == SSHD_ACT_WAIT) break;
        do_act(me, &a), n++;
    }
    CHECK(n < 100);
    return n;
}
static int count_id(const SshdOwn *o, uint16_t id) {
    int n = 0;
    for (int i = 0; i < SSHD_POUCH_SLOTS; i++) n += (o->pouch[i] & 0xffff) == id;
    for (int i = 0; i < SSHD_CHECK_SLOTS; i++) n += (o->check[i] & 0xffff) == id;
    return n;
}

/* the saves of the reported case (decoded from both files; pouch entries: id | durability or content << 16) */
static void owners_case(void) {
    SshdOwn h = fresh(), g = fresh();
    h.pouch[0] = 0x000c0074, h.pouch[1] = 0x00010058, h.pouch[2] = 0x00070080, h.pouch[3] = 0x00180077;
    g.pouch[0] = 0x00010099, g.pouch[1] = 0x00080074, g.pouch[2] = 0x00010099, g.pouch[3] = 0x00000080, g.pouch[4] = 0x00180077;
    h.pouch_exp = g.pouch_exp = 1;
    for (unsigned id = 112; id <= 113; id++) item(&h, id), item(&g, id);
    item(&h, 116), item(&h, 119), item(&g, 119), item(&h, 71), item(&h, 93), item(&h, 199);
    h.wallets = 2, h.capacity = 28, h.pieces = 3, g.pieces = 2;
    SshdHold hh, gh;
    sshd_share_hold(&h, &hh), sshd_share_hold(&g, &gh);
    CHECK(hh.n[SSHD_SH_CONTAINERS] == 1 && gh.n[SSHD_SH_CONTAINERS] == 0);
    CHECK(hh.n[SSHD_SH_BOTTLES] == 1 && gh.n[SSHD_SH_BOTTLES] == 2);
    SshdOwn g2 = g;
    level(&g2, &h);
    CHECK(g2.wallets == 2 && g2.capacity == 28 && g2.pieces == 3 && sshd_own_flag(&g2, 71) && sshd_own_flag(&g2, 199) && sshd_own_flag(&g2, 93));
    CHECK(sshd_own_flag(&g2, 116));   /* (her own note: she holds a Wooden Shield) */
    CHECK(count_id(&g2, 116) == 1 && count_id(&g2, 119) == 1 && count_id(&g2, 128) == 1 && count_id(&g2, 153) == 2);
    CHECK(level(&g2, &h) == 0);
    /* the other way: only the second bottle, and there is no free slot of 5: it waits, nothing is overwritten */
    SshdOwn h2 = h;
    level(&h2, &g);
    CHECK(count_id(&h2, 153) == 1 && h2.wallets == 2 && h2.capacity == 28);   /* (slot 5 of 5 was free) */
    CHECK(level(&h2, &g) == 0);
}

static void shields_and_pouch(void) {
    SshdOwn a = fresh(), b = fresh();
    item(&a, 112), item(&b, 112);
    a.pouch[0] = 0x00180077, item(&a, 119);
    level(&b, &a);
    CHECK(count_id(&b, 119) == 1 && sshd_own_flag(&b, 119));
    b.pouch[0] = 0;                       /* B's breaks */
    CHECK(level(&b, &a) == 0);            /* not given again */
    level(&a, &b);
    CHECK(count_id(&a, 119) == 1);        /* and A's stays */
    /* bought again by A: B gets one, A's purchase being an event */
    SshdBuy buy = {SSHD_BUY_SHIELD, SSHD_SH_SHIELD + 3, 1, 119, 1, 100, 119, 7};
    SshdAct act = sshd_share_buy_act(&b, &buy);
    CHECK(act.kind == SSHD_ACT_ITEM && act.item == 119);
    do_act(&b, &act);
    CHECK(sshd_share_buy_act(&b, &buy).kind == SSHD_ACT_REFUSE);
    /* an upgrade takes the place of the lower one, durability stays mine */
    b.pouch[0] = 0x00050077;
    a.pouch[0] = 0x00200078, item(&a, 120);
    level(&b, &a);
    CHECK(count_id(&b, 119) == 0 && count_id(&b, 120) == 1 && b.pouch[0] == 0x00050078);
    /* a player whose better shield broke does not get the lower one */
    b.pouch[0] = 0;
    a.pouch[0] = 0x00180077;
    CHECK(level(&b, &a) == 0);
    /* full pouch: it waits, and comes when a slot is free */
    SshdOwn f = fresh();
    item(&f, 112);
    for (int i = 0; i < 4; i++) f.pouch[i] = 0x00010058;
    for (int i = 4; i < 8; i++) f.pouch[i] = 0;
    a = fresh(), a.pouch[0] = 0x0018007d, item(&a, 125), item(&a, 112);
    for (int i = 1; i < 4; i++) a.pouch[i] = 0x00010058;
    SshdHold h;
    sshd_share_hold(&a, &h);
    SshdAct w = sshd_share_next(&f, &h, 0);
    CHECK(w.kind == SSHD_ACT_WAIT && w.why == 1);
    f.pouch[2] = 0;
    w = sshd_share_next(&f, &h, 0);
    CHECK(w.kind == SSHD_ACT_ITEM && w.item == 125);
    /* no Adventure Pouch yet */
    SshdOwn n = fresh();
    n.have_pouch = false;
    w = sshd_share_next(&n, &h, 0);
    CHECK(w.kind == SSHD_ACT_WAIT && w.why == 2);
    /* what is in the item check counts as held */
    SshdOwn c = fresh();
    c.check[10] = 0x0018007d, c.check[11] = 0x00010058, c.pouch[0] = 0x00010058, c.pouch[1] = 0x00010058, c.pouch[2] = 0x00010058, c.pouch[3] = 0x00010058, item(&c, 125), item(&c, 112);
    CHECK(sshd_share_next(&c, &h, 0).kind == SSHD_ACT_NONE);
}

static void bags(void) {
    SshdOwn a = fresh(), b = fresh();
    a.pouch[0] = 0x00000081, a.pouch[1] = 0x00000080, a.pouch[2] = 0x00000083;   /* medium + small satchel, small quiver */
    b.pouch[0] = 0x00050080;
    level(&b, &a);
    CHECK(count_id(&b, 129) == 1 && count_id(&b, 128) == 1 && count_id(&b, 131) == 1);
    CHECK(b.pouch[0] == 0x00050081);   /* the old small one grew, its seeds stayed */
    CHECK(level(&b, &a) == 0 && level(&a, &b) == 0);
}

static void bought(void) {
    SshdOwn o = fresh();
    SshdBuy pot = {SSHD_BUY_POTION, SSHD_SH_BOTTLES, 0, 78, 1, 20, 0x0002004e, 1};
    CHECK(sshd_share_buy_act(&o, &pot).why == 3);   /* no empty bottle */
    o.pouch[0] = 0x00010058, o.pouch[2] = 0x00010099;
    SshdAct a = sshd_share_buy_act(&o, &pot);
    CHECK(a.kind == SSHD_ACT_ENTRY && a.slot == 2 && a.entry == 0x0002004e);
    do_act(&o, &a);
    CHECK(sshd_share_buy_act(&o, &pot).why == 3 && o.pouch[0] == 0x00010058);
    SshdBuy ar = {SSHD_BUY_AMMO, 0, 0, 7, 10, 30, 0, 2};
    CHECK(sshd_share_buy_act(&o, &ar).why == 4);
    o.have_weapon[1] = true;
    a = sshd_share_buy_act(&o, &ar);
    CHECK(a.kind == SSHD_ACT_AMMO && a.count == 10);
}

static void watcher(void) {
    SshdBuyWatch w;
    memset(&w, 0, sizeof w);
    SshdOwn o = fresh();
    SshdBuy out[4];
    uint64_t f = 1000;
    o.pouch[1] = 0x00010099;
    CHECK(sshd_share_watch(&w, &o, 500, f, out, 4) == 0);
    /* the item first, the money a second later */
    o.pouch[0] = 0x00180077, item(&o, 119);
    CHECK(sshd_share_watch(&w, &o, 500, ++f, out, 4) == 0);
    int n = sshd_share_watch(&w, &o, 400, f += 60, out, 4);
    CHECK(n == 1 && out[0].kind == SSHD_BUY_SHIELD && out[0].item == 119 && out[0].price == 100);
    /* the money first, then a potion into the empty bottle */
    CHECK(sshd_share_watch(&w, &o, 380, f += 1000, out, 4) == 0);
    o.pouch[1] = 0x0002004e;
    n = sshd_share_watch(&w, &o, 380, f += 30, out, 4);
    CHECK(n == 1 && out[0].kind == SSHD_BUY_POTION && out[0].item == 78 && out[0].price == 20 && out[0].entry == 0x0002004e);
    /* found, not bought */
    o.wallets = 1;
    CHECK(sshd_share_watch(&w, &o, 380, f += 1000, out, 4) == 0);
    CHECK(sshd_share_watch(&w, &o, 370, f += 1000, out, 4) == 0);   /* money long after: nothing */
    /* an extra wallet bought: a one-time thing */
    o.wallets = 2;
    n = sshd_share_watch(&w, &o, 70, f += 10, out, 4);
    CHECK(n == 1 && out[0].kind == SSHD_BUY_ONCE && out[0].key == SSHD_SH_WALLETS && out[0].level == 2);
    /* arrows */
    o.have_weapon[1] = true;
    CHECK(sshd_share_watch(&w, &o, 70, f += 1000, out, 4) == 0);
    o.ammo[1] = 10;
    n = sshd_share_watch(&w, &o, 40, f += 1, out, 4);
    CHECK(n == 1 && out[0].kind == SSHD_BUY_AMMO && out[0].item == 7 && out[0].amount == 10);
}

static void ledger(void) {
    static SshdShare s, r, again;
    SshdBuy b = {SSHD_BUY_AMMO, 0, 0, 7, 10, 30, 0, 0xabcd1234u};
    sshd_share_out_add(&s, b);
    uint8_t w[SSHD_BUY_SIZE];
    sshd_share_encode_buy(&s.out[0], 42, w);
    SshdBuy got;
    uint64_t mark;
    CHECK(sshd_share_decode_buy(w, sizeof w, &mark, &got) && mark == 42 && got.serial == b.serial && got.amount == 10 && got.price == 30);
    CHECK(sshd_share_in_add(&r, &got) == 1 && sshd_share_in_add(&r, &got) == 1 && r.n_in == 1);
    sshd_share_in_done(&r, got.serial);
    CHECK(sshd_share_in_add(&r, &got) == 0 && r.n_in == 0);   /* said again (the answer was lost): answered, not taken */
    /* through a restart: the file */
    static char text[20000];
    CHECK(sshd_share_mark_add(&r, "D100", 103, SSHD_SH_PIECES, 3, true));
    CHECK(!sshd_share_mark_add(&r, "D100", 103, SSHD_SH_PIECES, 3, true));
    CHECK(sshd_share_write(&r, 42, text, sizeof text) > 0);
    for (char *p = strtok(text, "\n"); p; p = strtok(NULL, "\n")) sshd_share_line(&again, strchr(p, ' ') + 1);
    CHECK(sshd_share_in_add(&again, &got) == 0 && again.n_mark == 1 && again.mark[0].flag == 103 && again.mark[0].chest == 1);
    sshd_share_ack(&s, b.serial);
    CHECK(s.n_out == 0);
    /* both bought the same one-time thing: the price back, once, in either order */
    static SshdShare g1, g2;
    SshdBuy mine = {SSHD_BUY_ONCE, SSHD_SH_WALLETS, 2, 0, 1, 300, 0, 1}, theirs = {SSHD_BUY_ONCE, SSHD_SH_WALLETS, 2, 0, 1, 300, 0, 2};
    CHECK(sshd_share_once(&g1, &mine, false) == 0 && sshd_share_once(&g1, &theirs, true) == 300 && sshd_share_once(&g1, &theirs, true) == 0);
    CHECK(sshd_share_once(&g2, &theirs, true) == 0 && sshd_share_once(&g2, &mine, false) == 300);
    SshdBuy later = theirs;
    later.level = 3;
    static SshdShare g3;
    CHECK(sshd_share_once(&g3, &mine, false) == 0 && sshd_share_once(&g3, &later, true) == 0);
}

static void marks(void) {
    static SshdShare a, b;
    SshdSpots sp;
    memset(&sp, 0, sizeof sp);
    sshd_share_spot(&sp, &a, "D100", 11, SSHD_SPOT_CHEST, 100);
    sshd_share_rise(&sp, &a, "D100", SSHD_SH_MEDAL, 1, 250);
    CHECK(a.n_mark == 1 && a.mark[0].flag == 11 && a.mark[0].chest);
    sshd_share_rise(&sp, &a, "B100", SSHD_SH_CONTAINERS, 1, 1000);   /* the container: capacity first, its flag later */
    sshd_share_spot(&sp, &a, "B100", 102, SSHD_SPOT_HEART, 1100);
    CHECK(a.n_mark == 2 && a.mark[1].flag == 102 && a.mark[1].key == SSHD_SH_CONTAINERS);
    sshd_share_spot(&sp, &a, "D100", 66, SSHD_SPOT_PICKUP, 5000);   /* a rupee spot: no rise with it, no mark */
    sshd_share_rise(&sp, &a, "D100", SSHD_SH_BOTTLES, 2, 5400);
    CHECK(a.n_mark == 2);
    uint8_t w[96];
    int len = sshd_share_encode_marks(&a, 42, 0, w);
    CHECK(sshd_share_decode_marks(&b, w, len, 42) == 2 && sshd_share_decode_marks(&b, w, len, 42) == 0 && sshd_share_decode_marks(&b, w, len, 43) == -1);
    SshdHold h;
    memset(&h, 0, sizeof h);
    uint16_t scene[8] = {0};
    SshdMark m;
    int from = 0;
    CHECK(!sshd_share_mark_due(&b, &h, "D100", scene, &from, &m));   /* I hold nothing (an older save): nothing is taken from me */
    CHECK(sshd_share_chest_wait(&b, &h, "D100", scene) == 1ull << SSHD_SH_MEDAL);
    CHECK(sshd_share_chest_wait(&b, &h, "F000", scene) == 0);
    h.n[SSHD_SH_MEDAL] = 1, h.n[SSHD_SH_CONTAINERS] = 1;
    from = 0;
    CHECK(sshd_share_mark_due(&b, &h, "B100", scene, &from, &m) && m.flag == 11);   /* B100 and D100 share their flags */
    CHECK(sshd_share_mark_due(&b, &h, "B100", scene, &from, &m) && m.flag == 102);
    scene[11 / 16] |= 1u << 11, scene[102 / 16] |= 1u << (102 % 16);
    from = 0;
    CHECK(!sshd_share_mark_due(&b, &h, "B100", scene, &from, &m));
}

static void route(void) {
    static SshdFlagSync s;
    SshdFlagHooks h = {0};
    sshd_flags_init(&s, &h, true);
    sshd_flags_add_personal_story(&s, 849);
    CHECK(sshd_flag_route(&s, SSHD_FS_STORY, "", 849) == SSHD_ROUTE_PER_PLAYER);
    CHECK(sshd_flag_route(&s, SSHD_FS_STORY, "", 813) == SSHD_ROUTE_PER_PLAYER);
    s.share_items = true;
    CHECK(sshd_flag_route(&s, SSHD_FS_STORY, "", 849) == SSHD_ROUTE_SHARED && sshd_flag_route(&s, SSHD_FS_STORY, "", 813) == SSHD_ROUTE_SHARED);
    CHECK(sshd_flag_route(&s, SSHD_FS_STORY, "", 478) == SSHD_ROUTE_PER_PLAYER);
    for (int id = 116; id <= 136; id++) CHECK(sshd_share_covers((uint16_t)id) == (id != 126 && id != 127));
    CHECK(sshd_share_covers(153) && !sshd_share_covers(35) && !sshd_share_covers(158) && !sshd_share_covers(112) && !sshd_share_covers(108));
}

/* ---- random runs: two games, things found, bought, broken and upgraded, saves reloaded, holdings that arrive late, twice, out of order or never */
static unsigned rnd_state;
static unsigned rnd(unsigned n) { rnd_state = rnd_state * 1103515245u + 12345u; return (rnd_state >> 16) % n; }
typedef struct { int to; SshdHold h; } Msg;

static int family_total(const SshdHold *h, int f) { return h->n[SSHD_SH_BAG + 3 * f] + h->n[SSHD_SH_BAG + 3 * f + 1] + h->n[SSHD_SH_BAG + 3 * f + 2]; }
static void random_run(unsigned seed) {
    rnd_state = seed;
    SshdOwn g[2] = {fresh(), fresh()}, saved[2];
    SshdHold top;   /* the most either game ever reached by itself: nothing may go past it */
    int bags_top[3] = {0};
    memset(&top, 0, sizeof top);
    for (int i = 0; i < 2; i++) item(&g[i], 112), saved[i] = g[i];
    static Msg q[64];
    int nq = 0;
    for (int step = 0; step < 600; step++) {
        int p = (int)rnd(2);
        SshdOwn *o = &g[p];
        switch (rnd(12)) {
        case 0: {   /* gains something */
            SshdOwn before = *o;
            switch (rnd(9)) {
            case 0: if (o->pouch_exp < 4) o->pouch_exp++; break;
            case 1: if (o->wallets < 3) o->wallets++; break;
            case 2: if (o->pieces < 8) { o->pieces++; if (o->pieces % 4 == 0) o->capacity += 4; } break;
            case 3: if (o->capacity < 24 + 4 * (o->pieces / 4) + 12) item(o, 93), o->capacity += 4; break;
            case 4: item(o, rnd(2) ? 71 : 140); break;
            case 5: { SshdHold h; sshd_share_hold(o, &h); if (h.n[SSHD_SH_BOTTLES] < 1 + rnd(2) && free_slot(o) >= 0) put_pouch(o, 0x00010099); } break;
            case 6: { uint16_t id = (uint16_t)(116 + rnd(10)); if (free_slot(o) >= 0 && !count_id(o, id) && !sshd_own_flag(o, id)) put_pouch(o, id | 0x00100000u), item(o, id); } break;
            case 7: { uint16_t id = (uint16_t)(128 + 3 * rnd(3)); if (free_slot(o) >= 0 && !count_id(o, id) && !count_id(o, (uint16_t)(id + 1))) put_pouch(o, id); } break;
            case 8:     /* the scrap shop: a satchel or quiver grows */
                for (int i = 0; i < 8; i++) { uint16_t id = (uint16_t)o->pouch[i]; if (id >= 128 && id <= 136 && (id - 128) % 3 < 2) { o->pouch[i]++; break; } }
                break;
            }
            SshdHold now, was;
            sshd_share_hold(o, &now), sshd_share_hold(&before, &was);
            for (int k = 0; k < SSHD_SH_KEYS; k++) if (now.n[k] > was.n[k] && now.n[k] > top.n[k]) top.n[k] = now.n[k];
            for (int f = 0; f < 3; f++) if (family_total(&now, f) > bags_top[f]) bags_top[f] = family_total(&now, f);
        } break;
        case 1:     /* a shield breaks */
            for (int i = 0; i < 8; i++) { uint16_t id = (uint16_t)o->pouch[i]; if (id >= 116 && id <= 125 && sshd_own_flag(o, id)) { o->pouch[i] = 0; break; } }
            break;
        case 2: saved[p] = *o; break;
        case 3: if (rnd(4) == 0) *o = saved[p]; break;   /* an older save */
        case 4: case 5: case 6: if (nq < 64) q[nq].to = !p, sshd_share_hold(o, &q[nq].h), nq++; break;
        default:
            if (nq) {
                int i = (int)rnd((unsigned)nq);
                Msg m = q[i];
                if (rnd(4)) q[i] = q[--nq];   /* (else it arrives again later) */
                if (rnd(5) == 0) break;       /* lost */
                SshdAct a = sshd_share_next(&g[m.to], &m.h, 0);
                if (a.kind == SSHD_ACT_ITEM && a.item >= 116 && a.item <= 125) CHECK(!sshd_own_flag(&g[m.to], a.item));   /* a shield I ever had does not come again */
                if (a.kind != SSHD_ACT_NONE && a.kind != SSHD_ACT_WAIT) do_act(&g[m.to], &a);
            }
        }
        /* never past what somebody really reached (a bag or shield that grows counts under its new size: checked by family) */
        for (int i = 0; i < 2; i++) {
            SshdHold h;
            sshd_share_hold(&g[i], &h);
            for (int k = 0; k < SSHD_SH_BAG; k++) CHECK(h.n[k] <= top.n[k]);
            for (int f = 0; f < 3; f++) CHECK(family_total(&h, f) <= bags_top[f]);
        }
    }
    /* together again, calm: both say what they hold until nothing moves */
    for (int r = 0; r < 4; r++) level(&g[0], &g[1]), level(&g[1], &g[0]);
    SshdHold a, b;
    sshd_share_hold(&g[0], &a), sshd_share_hold(&g[1], &b);
    bool full = free_slot(&g[0]) < 0 || free_slot(&g[1]) < 0;
    for (int k = 0; k < SSHD_SH_BOTTLES; k++) CHECK(a.n[k] == b.n[k]);
    for (int k = SSHD_SH_NET; k < SSHD_SH_SHIELD; k++) CHECK(a.n[k] == b.n[k]);
    if (!full) CHECK(a.n[SSHD_SH_BOTTLES] == b.n[SSHD_SH_BOTTLES]);
    if (!full)
        for (int fam = 0; fam < 4; fam++) {   /* shields: the same best tier in each family */
            int ma = -1, mb = -1;
            for (int i = 0; i < 10; i++) if (i / 3 == fam) { if (a.n[SSHD_SH_SHIELD + i]) ma = i; if (b.n[SSHD_SH_SHIELD + i]) mb = i; }
            CHECK(ma == mb);
        }
    CHECK(level(&g[0], &g[1]) == 0 && level(&g[1], &g[0]) == 0);
    for (int f = 0; f < 3; f++) if (!full) CHECK(family_total(&a, f) == family_total(&b, f));
}

static void buy_link(unsigned seed) {
    rnd_state = seed;
    static SshdShare from, to;
    memset(&from, 0, sizeof from), memset(&to, 0, sizeof to);
    static int taken[41];
    memset(taken, 0, sizeof taken);
    static struct { int ack; SshdBuy b; } q[32];
    int nq = 0, made = 0;
    for (int step = 0; step < 4000 && (made < 40 || from.n_out || to.n_in); step++) {
        if (made < 40 && from.n_out < 8 && !rnd(20)) sshd_share_out_add(&from, (SshdBuy){SSHD_BUY_AMMO, 0, 0, 7, 10, 5, 0, (uint32_t)++made});
        if (from.n_out && nq < 32 && !rnd(5)) q[nq].ack = 0, q[nq].b = from.out[rnd((unsigned)from.n_out)], nq++;
        if (nq && rnd(2)) {
            int i = (int)rnd((unsigned)nq), ack = q[i].ack;
            SshdBuy b = q[i].b;
            if (rnd(3)) q[i] = q[--nq];
            if (!rnd(4)) continue;
            if (ack) sshd_share_ack(&from, b.serial);
            else if (!sshd_share_in_add(&to, &b) && nq < 32) q[nq].ack = 1, q[nq].b = b, nq++;
        }
        if (to.n_in && !rnd(3)) {
            SshdBuy b = to.in[0];
            taken[b.serial]++;
            sshd_share_in_done(&to, b.serial);
            if (nq < 32) q[nq].ack = 1, q[nq].b = b, nq++;
        }
    }
    CHECK(made == 40 && !from.n_out && !to.n_in);
    for (int i = 1; i <= 40; i++) CHECK(taken[i] == 1);
}

int main(int argc, char **argv) {
    owners_case();
    shields_and_pouch();
    bags();
    bought();
    watcher();
    ledger();
    marks();
    route();
    int runs = argc > 1 ? atoi(argv[1]) : 3000;
    for (int i = 0; i < runs; i++) random_run(1u + (unsigned)i * 2654435761u), buy_link(7u + (unsigned)i * 2246822519u);
    printf("test_sshd_share: %d checks, %d failed (%d random runs)\n", g_checks, g_fail, runs);
    return g_fail != 0;
}
