/* sshd_share.c - see sshd_share.h */
#include "sshd_share.h"
#include "sshd_flags.h"   /* sshd_stage_same_block */
#include <stdio.h>
#include <string.h>

#define I_POUCH_EXP 113
#define I_EXTRA_WALLET 199
#define I_BOTTLE 153
static const uint16_t MEDAL[6] = {100, 101, 102, 103, 104, 114};
static const uint16_t NET[2] = {71, 140};

static int medal_of(uint16_t id) {
    if (id == 155) id = 100;
    if (id == 154) id = 101;
    for (int i = 0; i < 6; i++) if (MEDAL[i] == id) return i;
    return -1;
}
static bool is_bottle(uint16_t id) {
    return id == 54 || id == 55 || id == 65 || id == 66 || id == 72 || id == 74 || (id >= 78 && id <= 81) || (id >= 83 && id <= 88) || id == 126 || id == 127 || id == I_BOTTLE || (id >= 194 && id <= 196);
}
static bool is_shield(uint16_t id) { return id >= 116 && id <= 125; }
static bool is_bag(uint16_t id) { return id >= 128 && id <= 136; }
/* shields upgrade inside their family: wooden 116..118, iron 119..121, sacred 122..124, Hylian 125 */
static int family(uint16_t id) { return is_shield(id) ? (id - 116) / 3 : -1; }
static uint32_t slot_at(const SshdOwn *o, int i) { return i < SSHD_POUCH_SLOTS ? o->pouch[i] : o->check[i - SSHD_POUCH_SLOTS]; }
static int held(const SshdOwn *o, uint16_t id) {
    int n = 0;
    for (int i = 0; i < SSHD_POUCH_SLOTS + SSHD_CHECK_SLOTS; i++) n += (slot_at(o, i) & 0xffff) == id;
    return n;
}
static void bump(uint8_t *p) { if (*p < 250) (*p)++; }

void sshd_share_hold(const SshdOwn *o, SshdHold *h) {
    memset(h, 0, sizeof *h);
    h->n[SSHD_SH_PIECES] = (uint8_t)(o->pieces > 24 ? 24 : o->pieces);
    int c = (int)o->capacity / 4 - 6 - (int)o->pieces / 4;
    h->n[SSHD_SH_CONTAINERS] = (uint8_t)(sshd_own_flag(o, 93) && c > 0 && c <= 14 ? c : 0);
    h->n[SSHD_SH_POUCH] = (uint8_t)(o->pouch_exp > 4 ? 4 : o->pouch_exp);
    h->n[SSHD_SH_WALLETS] = (uint8_t)(o->wallets > 3 ? 3 : o->wallets);
    for (int i = 0; i < SSHD_POUCH_SLOTS + SSHD_CHECK_SLOTS; i++) {
        uint16_t id = (uint16_t)(slot_at(o, i) & 0xffff);
        if (is_bottle(id)) bump(&h->n[SSHD_SH_BOTTLES]);
        else if (medal_of(id) >= 0) bump(&h->n[SSHD_SH_MEDAL + medal_of(id)]);
        else if (is_bag(id)) bump(&h->n[SSHD_SH_BAG + id - 128]);
    }
    for (int i = 0; i < 2; i++) h->n[SSHD_SH_NET + i] = sshd_own_flag(o, NET[i]);
    for (int i = 0; i < 10; i++) h->n[SSHD_SH_SHIELD + i] = sshd_own_flag(o, 116u + i) || held(o, (uint16_t)(116 + i));
}

const char *sshd_share_name(int key) {
    static const char *const N[SSHD_SH_KEYS] = {"a Heart Piece", "a Heart Container", "a pouch slot", "an Extra Wallet", "a Bottle",
        "the Heart Medal", "the Rupee Medal", "the Treasure Medal", "the Potion Medal", "the Cursed Medal", "the Life Medal",
        "a Small Seed Satchel", "a Medium Seed Satchel", "a Large Seed Satchel", "a Small Quiver", "a Medium Quiver", "a Large Quiver",
        "a Small Bomb Bag", "a Medium Bomb Bag", "a Large Bomb Bag", "the Bug Net", "the Big Bug Net",
        "the Wooden Shield", "the Banded Shield", "the Braced Shield", "the Iron Shield", "the Reinforced Shield", "the Fortified Shield",
        "the Sacred Shield", "the Divine Shield", "the Goddess Shield", "the Hylian Shield"};
    return key >= 0 && key < SSHD_SH_KEYS ? N[key] : "a bought thing";
}
bool sshd_share_covers(uint16_t item) { return is_shield(item) || is_bag(item) || medal_of(item) >= 0 || item == I_BOTTLE || item == 71 || item == 140 || item == 93 || item == 94 || item == I_POUCH_EXP || item == I_EXTRA_WALLET; }

static int pouch_free(const SshdOwn *o) {
    int n = 4 + (o->pouch_exp > 4 ? 4 : o->pouch_exp);
    for (int i = 0; i < n; i++) if (!(o->pouch[i] & 0xffff)) return i;
    return -1;
}
/* a pouch thing: give it, or say why it waits */
static SshdAct pouch_item(const SshdOwn *o, uint16_t item, int key) {
    SshdAct a = {SSHD_ACT_ITEM, item, 1, 0, -1, key, 0, 0};
    a.slot = pouch_free(o);
    if (!o->have_pouch) a.kind = SSHD_ACT_WAIT, a.why = 2;
    else if (a.slot < 0) a.kind = SSHD_ACT_WAIT, a.why = 1;
    return a;
}
/* my entry of `from` becomes `to` (the high half, durability or ammo, stays mine) */
static bool upgrade(const SshdOwn *o, uint16_t from, uint16_t to, int key, SshdAct *a) {
    for (int i = 0; i < SSHD_POUCH_SLOTS + SSHD_CHECK_SLOTS; i++)
        if ((slot_at(o, i) & 0xffff) == from) {
            *a = (SshdAct){SSHD_ACT_UPGRADE, to, 1, i >= SSHD_POUCH_SLOTS, i >= SSHD_POUCH_SLOTS ? i - SSHD_POUCH_SLOTS : i, key, 0, (slot_at(o, i) & 0xffff0000u) | to};
            return true;
        }
    return false;
}

SshdAct sshd_share_next(const SshdOwn *o, const SshdHold *t, uint64_t skip) {
    SshdHold m;
    sshd_share_hold(o, &m);
    SshdAct none = {0}, wait = {0}, a;
#define LACK(k) (t->n[k] > m.n[k] && !(skip >> (k) & 1))
#define TRY(x) do { a = (x); if (a.kind != SSHD_ACT_WAIT) return a; if (!wait.kind) wait = a; } while (0)
    /* (my own note first: a shield I hold counts as had, so that once it breaks it does not come back) */
    for (int i = 0; i < 10; i++)
        if (held(o, (uint16_t)(116 + i)) && !sshd_own_flag(o, 116u + i) && !(skip >> (SSHD_SH_SHIELD + i) & 1))
            return (SshdAct){SSHD_ACT_FLAG, (uint16_t)(116 + i), 1, 0, -1, SSHD_SH_SHIELD + i, 0, 0};
    if (LACK(SSHD_SH_POUCH) && t->n[SSHD_SH_POUCH] <= 4) return (SshdAct){SSHD_ACT_POUCH, I_POUCH_EXP, 1, 0, -1, SSHD_SH_POUCH, 0, 0};
    if (LACK(SSHD_SH_WALLETS) && t->n[SSHD_SH_WALLETS] <= 3) return (SshdAct){SSHD_ACT_WALLET, I_EXTRA_WALLET, 1, 0, -1, SSHD_SH_WALLETS, 0, 0};
    if (LACK(SSHD_SH_PIECES) && t->n[SSHD_SH_PIECES] <= 24) return (SshdAct){SSHD_ACT_PIECE, 94, 1, 0, -1, SSHD_SH_PIECES, 0, 0};
    if (LACK(SSHD_SH_CONTAINERS) && t->n[SSHD_SH_CONTAINERS] <= 14) return (SshdAct){SSHD_ACT_CONTAINER, 93, 1, 0, -1, SSHD_SH_CONTAINERS, 0, 0};
    for (int i = 0; i < 2; i++)
        if (LACK(SSHD_SH_NET + i)) return (SshdAct){SSHD_ACT_FLAG, NET[i], 1, 0, -1, SSHD_SH_NET + i, 0, 0};
    /* bags: compare the two sets from the largest down; a smaller one of mine grows, a missing one is given */
    for (int f = 0; f < 3; f++) {
        int mi = 2, mleft = m.n[SSHD_SH_BAG + 3 * f + 2];
        for (int ti = 2; ti >= 0; ti--)
            for (int k = 0; k < t->n[SSHD_SH_BAG + 3 * f + ti]; k++) {
                while (mi >= 0 && !mleft) mi--, mleft = mi >= 0 ? m.n[SSHD_SH_BAG + 3 * f + mi] : 0;
                int key = SSHD_SH_BAG + 3 * f + ti;
                if (mi >= 0 && mi >= ti) { mleft--; continue; }
                if (skip >> key & 1) { if (mi >= 0) mleft--; continue; }
                if (mi >= 0 && upgrade(o, (uint16_t)(128 + 3 * f + mi), (uint16_t)(128 + 3 * f + ti), key, &a)) return a;
                TRY(pouch_item(o, (uint16_t)(128 + 3 * f + ti), key));
                k = t->n[key], ti = -1;   /* (waits: on to the next family) */
                break;
            }
    }
    if (LACK(SSHD_SH_BOTTLES)) TRY(pouch_item(o, I_BOTTLE, SSHD_SH_BOTTLES));
    for (int i = 0; i < 6; i++)
        if (LACK(SSHD_SH_MEDAL + i)) TRY(pouch_item(o, MEDAL[i], SSHD_SH_MEDAL + i));
    for (int f = 0; f < 4; f++) {
        int mb = -1, tb = -1;
        for (int i = 0; i < 10; i++) {
            if (family((uint16_t)(116 + i)) != f) continue;
            if (m.n[SSHD_SH_SHIELD + i]) mb = i;
            if (t->n[SSHD_SH_SHIELD + i]) tb = i;
        }
        if (tb <= mb || (skip >> (SSHD_SH_SHIELD + tb) & 1)) continue;
        for (int i = tb - 1; i >= 0 && family((uint16_t)(116 + i)) == f; i--)
            if (upgrade(o, (uint16_t)(116 + i), (uint16_t)(116 + tb), SSHD_SH_SHIELD + tb, &a)) return a;
        TRY(pouch_item(o, (uint16_t)(116 + tb), SSHD_SH_SHIELD + tb));
    }
    return wait.kind ? wait : none;
#undef LACK
#undef TRY
}

SshdAct sshd_share_buy_act(const SshdOwn *o, const SshdBuy *b) {
    SshdAct a = {SSHD_ACT_REFUSE, b->item, b->amount, 0, -1, b->key, 0, 0};
    if (b->kind == SSHD_BUY_SHIELD && is_shield(b->item)) {
        if (held(o, b->item)) { a.why = 5; return a; }
        for (int i = b->item - 117; i >= 0 && family((uint16_t)(116 + i)) == family(b->item); i--)
            if (upgrade(o, (uint16_t)(116 + i), b->item, b->key, &a)) return a;
        for (int i = b->item - 115; i < 10 && family((uint16_t)(116 + i)) == family(b->item); i++)
            if (held(o, (uint16_t)(116 + i))) { a.why = 5; return a; }
        return pouch_item(o, b->item, b->key);
    }
    if (b->kind == SSHD_BUY_POTION && is_bottle(b->item) && b->item != I_BOTTLE) {
        for (int i = 0; i < SSHD_POUCH_SLOTS; i++)
            if ((o->pouch[i] & 0xffff) == I_BOTTLE) return (SshdAct){SSHD_ACT_ENTRY, b->item, 1, 0, i, b->key, 0, (b->entry & 0xffff0000u) | b->item};
        a.why = 3;
        return a;
    }
    if (b->kind == SSHD_BUY_AMMO) {
        int w = b->item == 57 ? 0 : b->item == 7 ? 1 : b->item == 40 ? 2 : -1;
        if (w < 0 || !o->have_weapon[w]) { a.why = 4; return a; }
        a.kind = SSHD_ACT_AMMO;
        return a;
    }
    a.why = 5;
    return a;
}

/* ---- the watcher */
void sshd_share_watch_rebase(SshdBuyWatch *w, const SshdOwn *now, uint32_t rupees) { w->armed = true, w->last = *now, w->rupees = rupees; }
static void arrived(SshdBuyWatch *w, SshdBuy b, uint64_t frame) {
    int k = 0;
    for (int i = 0; i < SSHD_BUY_OPEN; i++) {
        if (!w->open[i].used) { k = i; break; }
        if (w->open[i].at < w->open[k].at) k = i;
    }
    w->open[k].b = b, w->open[k].at = frame, w->open[k].used = true;
}
int sshd_share_watch(SshdBuyWatch *w, const SshdOwn *now, uint32_t rupees, uint64_t frame, SshdBuy *out, int max) {
    if (!w->armed) { memset(w, 0, sizeof *w), sshd_share_watch_rebase(w, now, rupees); return 0; }
    if (rupees < w->rupees) {
        if (frame - w->spent_at > SSHD_BUY_WINDOW) w->spent = 0;
        w->spent += w->rupees - rupees, w->spent_at = frame;
    }
    SshdHold a, b;
    sshd_share_hold(&w->last, &a), sshd_share_hold(now, &b);
    for (int k = 0; k < SSHD_SH_KEYS; k++)
        if (b.n[k] > a.n[k] && k < SSHD_SH_SHIELD) arrived(w, (SshdBuy){SSHD_BUY_ONCE, (uint8_t)k, b.n[k], 0, 1, 0, 0, 0}, frame);
    for (uint16_t id = 116; id <= 125; id++)
        if (held(now, id) > held(&w->last, id)) arrived(w, (SshdBuy){SSHD_BUY_SHIELD, (uint8_t)(SSHD_SH_SHIELD + id - 116), 1, id, 1, 0, id, 0}, frame);
    for (int i = 0; i < SSHD_POUCH_SLOTS + SSHD_CHECK_SLOTS; i++) {
        uint32_t e = slot_at(now, i);
        uint16_t id = (uint16_t)(e & 0xffff);
        if (id != I_BOTTLE && is_bottle(id) && held(now, id) > held(&w->last, id) && (slot_at(&w->last, i) & 0xffff) != id)
            arrived(w, (SshdBuy){SSHD_BUY_POTION, SSHD_SH_BOTTLES, 0, id, 1, 0, e, 0}, frame);
    }
    static const uint16_t UNIT[3] = {57, 7, 40};   /* 5 seeds, 1 arrow, 5 bombs: the ids of the ammo (amount is in units of ammunition) */
    for (int i = 0; i < 3; i++)
        if (now->ammo[i] > w->last.ammo[i] && now->have_weapon[i] && w->last.have_weapon[i])
            arrived(w, (SshdBuy){SSHD_BUY_AMMO, 0, 0, UNIT[i], (uint16_t)(now->ammo[i] - w->last.ammo[i]), 0, 0, 0}, frame);
    sshd_share_watch_rebase(w, now, rupees);
    int n = 0;
    for (int i = 0; i < SSHD_BUY_OPEN; i++) {
        if (!w->open[i].used) continue;
        if (frame - w->open[i].at > SSHD_BUY_WINDOW) { w->open[i].used = false; continue; }
        if (!w->spent || frame - w->spent_at > SSHD_BUY_WINDOW || n >= max) continue;
        out[n] = w->open[i].b, out[n].price = (uint16_t)(w->spent > 0xffff ? 0xffff : w->spent), n++;
        w->open[i].used = false;
    }
    /* (one price can bring two changes at once, e.g. a heart piece and its container; the money is used up when the frame's arrivals are matched) */
    if (n) w->spent = 0;
    return n;
}

/* ---- the ledger */
void sshd_share_out_add(SshdShare *s, SshdBuy b) {
    if (s->n_out >= SSHD_SHARE_OUT) memmove(s->out, s->out + 1, sizeof *s->out * (SSHD_SHARE_OUT - 1)), s->n_out--;
    s->out[s->n_out++] = b;
}
void sshd_share_ack(SshdShare *s, uint32_t serial) {
    for (int i = 0; i < s->n_out; i++)
        if (s->out[i].serial == serial) { memmove(s->out + i, s->out + i + 1, sizeof *s->out * (size_t)(s->n_out - i - 1)), s->n_out--; return; }
}
static bool was_done(const SshdShare *s, uint32_t serial) {
    for (int i = 0; i < s->n_done; i++) if (s->done[i] == serial) return true;
    return false;
}
int sshd_share_in_add(SshdShare *s, const SshdBuy *b) {
    if (was_done(s, b->serial)) return 0;
    for (int i = 0; i < s->n_in; i++) if (s->in[i].serial == b->serial) return 1;
    if (s->n_in < SSHD_SHARE_OUT) s->in[s->n_in++] = *b;   /* (full: not taken, the sender says it again) */
    return 1;
}
void sshd_share_in_done(SshdShare *s, uint32_t serial) {
    for (int i = 0; i < s->n_in; i++)
        if (s->in[i].serial == serial) { memmove(s->in + i, s->in + i + 1, sizeof *s->in * (size_t)(s->n_in - i - 1)), s->n_in--; break; }
    if (was_done(s, serial)) return;
    s->done[s->done_next] = serial;
    s->done_next = (s->done_next + 1) % SSHD_SHARE_DONE;
    if (s->n_done < SSHD_SHARE_DONE) s->n_done++;
}
uint16_t sshd_share_once(SshdShare *s, const SshdBuy *b, bool peer) {
    for (int i = 0; i < 16; i++)
        if (s->once[i].price && !s->once[i].refunded && s->once[i].key == b->key && s->once[i].level == b->level && s->once[i].peer != (uint8_t)peer) {
            s->once[i].refunded = 1;
            return peer ? s->once[i].price : b->price;   /* (mine: what I paid) */
        }
    int k = s->once_next++ % 16;
    s->once[k].key = b->key, s->once[k].level = b->level, s->once[k].price = b->price, s->once[k].peer = peer, s->once[k].refunded = 0;
    return 0;
}
bool sshd_share_mark_add(SshdShare *s, const char *stage, uint8_t flag, uint8_t key, uint8_t level, bool chest) {
    SshdMark m = {{0}, flag, key, level, chest};
    for (int i = 0; i < 7 && stage[i]; i++) m.stage[i] = stage[i];
    if (!m.stage[0] || flag >= 128 || key >= SSHD_SH_KEYS || !level) return false;
    for (int i = 0; i < s->n_mark; i++)
        if (s->mark[i].flag == flag && !memcmp(s->mark[i].stage, m.stage, 8)) return false;
    if (s->n_mark >= SSHD_SHARE_MARKS) return false;
    s->mark[s->n_mark++] = m;
    return true;
}
void sshd_share_line(SshdShare *s, const char *line) {
    unsigned kind, key, level, item, amount, price, entry, serial, flag, chest;
    char st[8] = "";
    if ((line[0] == 'o' || line[0] == 'i') && sscanf(line + 1, "%u %u %u %u %u %u %u %u", &kind, &key, &level, &item, &amount, &price, &entry, &serial) == 8) {
        SshdBuy b = {(uint8_t)kind, (uint8_t)key, (uint8_t)level, (uint16_t)item, (uint16_t)amount, (uint16_t)price, entry, serial};
        if (line[0] == 'o') { sshd_share_ack(s, serial); sshd_share_out_add(s, b); }
        else sshd_share_in_add(s, &b);
    } else if (line[0] == 'd' && sscanf(line + 1, "%u", &serial) == 1) sshd_share_in_done(s, serial);
    else if (line[0] == 'm' && sscanf(line + 1, "%7s %u %u %u %u", st, &flag, &key, &level, &chest) == 5) sshd_share_mark_add(s, st, (uint8_t)flag, (uint8_t)key, (uint8_t)level, chest != 0);
}
int sshd_share_write(const SshdShare *s, unsigned long long adv, char *out, size_t cap) {
    size_t n = 0;
#define PUT(...) do { int k = snprintf(out + n, cap - n, __VA_ARGS__); if (k < 0 || (size_t)k >= cap - n) return (int)n; n += (size_t)k; } while (0)
    if (cap) out[0] = 0;
    for (int w = 0; w < 2; w++) {
        const SshdBuy *q = w ? s->in : s->out;
        for (int i = 0; i < (w ? s->n_in : s->n_out); i++)
            PUT("%llx %c %u %u %u %u %u %u %u %u\n", adv, w ? 'i' : 'o', q[i].kind, q[i].key, q[i].level, q[i].item, q[i].amount, q[i].price, (unsigned)q[i].entry, (unsigned)q[i].serial);
    }
    for (int i = 0; i < s->n_done; i++) PUT("%llx d %u\n", adv, (unsigned)s->done[(s->done_next + SSHD_SHARE_DONE - s->n_done + i) % SSHD_SHARE_DONE]);
    for (int i = 0; i < s->n_mark; i++) PUT("%llx m %s %u %u %u %u\n", adv, s->mark[i].stage, s->mark[i].flag, s->mark[i].key, s->mark[i].level, s->mark[i].chest);
#undef PUT
    return (int)n;
}

/* ---- where a gain came from */
static bool pairs(int type, int key, uint64_t a, uint64_t b) {
    uint64_t apart = a > b ? a - b : b - a;
    if (type == SSHD_SPOT_PICKUP) return apart <= 10;
    if (type == SSHD_SPOT_HEART) return key == SSHD_SH_CONTAINERS && apart <= 900;
    return apart <= 900;
}
void sshd_share_spot(SshdSpots *p, SshdShare *s, const char *stage, uint8_t flag, int type, uint64_t frame) {
    for (int i = 0; i < 6; i++)
        if (p->rise[i].level && pairs(type, p->rise[i].key, frame, p->rise[i].at)) {
            sshd_share_mark_add(s, stage, flag, p->rise[i].key, p->rise[i].level, type == SSHD_SPOT_CHEST);
            p->rise[i].level = 0;
            return;
        }
    int k = p->spot_next++ % 4;
    memset(p->spot[k].stage, 0, 8);
    for (int i = 0; i < 7 && stage[i]; i++) p->spot[k].stage[i] = stage[i];
    p->spot[k].flag = flag, p->spot[k].type = (uint8_t)type, p->spot[k].at = frame;
}
void sshd_share_rise(SshdSpots *p, SshdShare *s, const char *stage, uint8_t key, uint8_t level, uint64_t frame) {
    for (int i = 0; i < 4; i++)
        if (p->spot[i].type && pairs(p->spot[i].type, key, frame, p->spot[i].at) && sshd_stage_same_block(p->spot[i].stage, stage)) {
            sshd_share_mark_add(s, p->spot[i].stage, p->spot[i].flag, key, level, p->spot[i].type == SSHD_SPOT_CHEST);
            p->spot[i].type = 0;
            return;
        }
    int k = p->rise_next++ % 6;
    p->rise[k].key = key, p->rise[k].level = level, p->rise[k].at = frame;
}
static bool mark_open(const SshdMark *m, const char *stage, const uint16_t scene[8]) {
    return sshd_stage_same_block(m->stage, stage) && !(scene[m->flag / 16] >> (m->flag % 16) & 1);
}
bool sshd_share_mark_due(const SshdShare *s, const SshdHold *mine, const char *stage, const uint16_t scene[8], int *from, SshdMark *out) {
    for (; *from < s->n_mark; ++*from) {
        const SshdMark *m = &s->mark[*from];
        if (mine->n[m->key] >= m->level && mark_open(m, stage, scene)) { *out = *m, ++*from; return true; }
    }
    return false;
}
uint64_t sshd_share_chest_wait(const SshdShare *s, const SshdHold *mine, const char *stage, const uint16_t scene[8]) {
    uint64_t keys = 0;
    for (int i = 0; i < s->n_mark; i++)
        if (s->mark[i].chest && mine->n[s->mark[i].key] < s->mark[i].level && mark_open(&s->mark[i], stage, scene)) keys |= 1ull << s->mark[i].key;
    return keys;
}

/* ---- wire */
static void put(uint8_t *p, uint64_t v, int n) { for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> 8 * i); }
static uint64_t get(const uint8_t *p, int n) { uint64_t v = 0; for (int i = n - 1; i >= 0; i--) v = v << 8 | p[i]; return v; }
void sshd_share_encode_hold(const SshdHold *h, uint64_t mark, uint8_t *out) {
    memset(out, 0, SSHD_HOLD_SIZE), out[0] = 1;
    put(out + 4, mark, 8), memcpy(out + 12, h->n, SSHD_SH_KEYS);
}
bool sshd_share_decode_hold(const uint8_t *in, int len, uint64_t *mark, SshdHold *h) {
    if (len != SSHD_HOLD_SIZE || in[0] != 1) return false;
    *mark = get(in + 4, 8), memcpy(h->n, in + 12, SSHD_SH_KEYS);
    return true;
}
void sshd_share_encode_buy(const SshdBuy *b, uint64_t mark, uint8_t *o) {
    memset(o, 0, SSHD_BUY_SIZE), o[0] = 1, o[1] = b->kind, o[2] = b->key, o[3] = b->level;
    put(o + 4, mark, 8), put(o + 12, b->serial, 4), put(o + 16, b->entry, 4), put(o + 20, b->item, 2), put(o + 22, b->amount, 2), put(o + 24, b->price, 2);
}
bool sshd_share_decode_buy(const uint8_t *in, int len, uint64_t *mark, SshdBuy *b) {
    if (len != SSHD_BUY_SIZE || in[0] != 1 || in[1] < SSHD_BUY_SHIELD || in[1] > SSHD_BUY_ONCE || in[2] >= SSHD_SH_KEYS) return false;
    *mark = get(in + 4, 8);
    *b = (SshdBuy){in[1], in[2], in[3], (uint16_t)get(in + 20, 2), (uint16_t)get(in + 22, 2), (uint16_t)get(in + 24, 2), (uint32_t)get(in + 16, 4), (uint32_t)get(in + 12, 4)};
    return true;
}
void sshd_share_encode_ack(uint32_t serial, uint8_t *out) { memset(out, 0, SSHD_BUYACK_SIZE), out[0] = 1, put(out + 4, serial, 4); }
bool sshd_share_decode_ack(const uint8_t *in, int len, uint32_t *serial) {
    if (len != SSHD_BUYACK_SIZE || in[0] != 1) return false;
    *serial = (uint32_t)get(in + 4, 4);
    return true;
}
int sshd_share_encode_marks(const SshdShare *s, uint64_t mark, int from, uint8_t *o) {
    int n = s->n_mark - from;
    if (n <= 0) return 0;
    if (n > SSHD_MARKS_PER_EVENT) n = SSHD_MARKS_PER_EVENT;
    memset(o, 0, 12 + 12 * (size_t)n), o[0] = 1, o[1] = (uint8_t)n, put(o + 4, mark, 8);
    for (int i = 0; i < n; i++) {
        const SshdMark *m = &s->mark[from + i];
        uint8_t *p = o + 12 + 12 * i;
        memcpy(p, m->stage, 8), p[8] = m->flag, p[9] = m->key, p[10] = m->level, p[11] = m->chest;
    }
    return 12 + 12 * n;
}
int sshd_share_decode_marks(SshdShare *s, const uint8_t *in, int len, uint64_t mark) {
    if (len < 24 || in[0] != 1 || in[1] < 1 || in[1] > SSHD_MARKS_PER_EVENT || len != 12 + 12 * in[1] || get(in + 4, 8) != mark) return -1;
    int added = 0;
    for (int i = 0; i < in[1]; i++) {
        const uint8_t *p = in + 12 + 12 * i;
        char st[9] = {0};
        memcpy(st, p, 8);
        added += sshd_share_mark_add(s, st, p[8], p[9], p[10], p[11] != 0);
    }
    return added;
}
