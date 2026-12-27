#include "sshd_keys.h"
#include <string.h>

bool sshd_keys_add(SshdKeys *k, SshdKeyEv ev) {
    for (int i = 0; i < k->n; i++) if (k->e[i].block == ev.block && k->e[i].kind == ev.kind && k->e[i].id == ev.id) return false;
    if (k->n >= SSHD_KEYS_MAX || ev.kind > SSHD_KEY_FORGIVEN) return false;
    k->e[k->n++] = ev;
    return true;
}
/* From the game's own files (romfs: Stage/<stage> with sshd/tools/stage/list_actors.py, the event flows in US/Object/en_US/<n>.arc):
 *  - a key chest is a `TBox` whose item (angle z & 0x1ff) is 1; its chest flag is (angle z >> 9) & 31;
 *  - a key door is a `TstShtr` with params1 & 0xf 2 or 12 (flag: rotation x & 0xff), a `Door` with params1 bit 6 (flag: rotation x >> 8; Sandship) or a
 *    `ShtCS` with params1 & 0xf 3 (flag: params1 >> 10 & 0xff; Fire Sanctuary). Only these take a key in the game's code;
 *  - a key that is no chest is listed by the scene flag it leaves set:
 *      Skyview, second visit    Mogma soil (D100 r4 layer 2, direct give, drop table 0x29)                       flag 15
 *      Ancient Cistern          the one Bokoblin carrying a key (`EBc` params1 & 0xc = 8, D101 r4)                flag 69 (angle z & 0xff)
 *      Sandship                 the robot's event (flow 401-DesertD2, entry 401_06: item 1, then the flag)        flag 108
 *      Lanayru Caves (block 9)  an `Item` actor (F302 r0 layer 1)                                                flag 9
 *                               the Goron's talk (flow 404-DesertF3, entry 404_55: item 1, then the flag)         flag 107
 * Sources and doors balance in every block. Earth Temple and Lanayru's other places have no small key (the Earth Temple's KEY PIECES are another counter,
 * one per player: their soils are per player, coop/data/scene_pickups.txt). Skyview's second visit locks the inner door AGAIN, on its own flag (69). */
static const SshdKeyDungeon DUNGEONS[] = {
    {9, 0, 2, {9, 107}, 2, {{14, 14}, {28, 28}}, "F302 F303"},                                  /* Lanayru Caves / Gorge */
    {11, 1u << 3 | 1u << 4, 1, {15}, 3, {{7, 7}, {6, 6}, {69, 69}}, "D100 B100"},               /* Skyview Temple */
    {12, 1u << 3, 1, {69}, 2, {{113, 113}, {40, 40}}, "D101 B101"},                             /* Ancient Cistern */
    {15, 1u << 0 | 1u << 5 | 1u << 7, 0, {0}, 3, {{85, 85}, {2, 2}, {57, 57}}, "D201 B201"},    /* Fire Sanctuary */
    {17, 1u << 6, 0, {0}, 1, {{0, 0}}, "D300 B300"},                                            /* Lanayru Mining Facility */
    {18, 1u << 5, 1, {108}, 2, {{121, 121}, {119, 119}}, "D301 B301"},                          /* Sandship */
    {20, 1u << 1, 0, {0}, 1, {{63, 63}}, "D003"},                                               /* Sky Keep */
};
const SshdKeyDungeon *sshd_keys_dungeon(uint16_t block) {
    for (unsigned i = 0; i < sizeof DUNGEONS / sizeof DUNGEONS[0]; i++) if (DUNGEONS[i].block == block) return &DUNGEONS[i];
    return NULL;
}
bool sshd_keys_stage_fits(const SshdKeyDungeon *d, const char stage[8], int layer) {
    if (layer < 0) return false;   /* (no live stage) */
    char s[5] = {stage[0], stage[1], stage[2], stage[3], 0};
    return d->stages && strlen(s) == 4 && strstr(d->stages, s);
}
static bool flag_set(const uint16_t scene[8], unsigned f) { return f < 128 && scene[f / 16] >> (f % 16) & 1; }
static bool known(const SshdKeys *k, uint16_t block, uint8_t kind, uint32_t id) {
    for (int i = 0; i < k->n; i++) if (k->e[i].block == block && k->e[i].kind == kind && k->e[i].id == id) return true;
    return false;
}
int sshd_keys_exact(const SshdKeys *k, const SshdKeyDungeon *d, const uint16_t scene[8]) {
    int v = 0;
    for (unsigned c = 0; c < 32; c++) if (d->chests >> c & 1) v += known(k, d->block, SSHD_KEY_PICKED, SSHD_KEY_CHEST | c);
    for (int i = 0; i < d->n_src; i++) v += known(k, d->block, SSHD_KEY_PICKED, SSHD_KEY_FLAG | d->src[i]);
    for (int i = 0; i < d->n_doors; i++) v -= flag_set(scene, d->door[i][0]) || flag_set(scene, d->door[i][1]);
    return v < 0 ? 0 : v > 15 ? 15 : v;
}
static int ledger_sum(const SshdKeys *k, uint16_t block, const uint16_t scene[8], int *forgiven) {
    int v = 0, held = 0, f = 0;
    for (int i = 0; i < k->n; i++) {
        const SshdKeyEv *e = &k->e[i];
        if (e->block != block) continue;
        if (e->kind == SSHD_KEY_PICKED) v++;
        else if (e->kind == SSHD_KEY_FORGIVEN) v++, f++;
        else if (e->kind == SSHD_KEY_HELD) held = (int)(e->id & 15) > held ? (int)(e->id & 15) : held;
        else if (e->id & SSHD_KEY_DOOR && (e->id & 0x7f) < 128 && scene[(e->id & 0x7f) / 16] >> (e->id % 16) & 1) v--;
    }
    if (forgiven) *forgiven = f;
    return v + held;
}
int sshd_keys_floor(const SshdKeys *k, uint16_t block, const uint16_t scene[8]) {
    int v = ledger_sum(k, block, scene, NULL);
    return v < 0 ? 0 : v > 15 ? 15 : v;
}
void sshd_keys_line(SshdKeys *k, unsigned block, unsigned kind, uint32_t id) {
    if (block < 32 && (kind <= SSHD_KEY_FORGIVEN || kind == SSHD_KEY_LINE_SEEN)) k->backed |= 1u << block;
    if (kind == SSHD_KEY_LINE_SEEN) k->seen |= block < 32 ? 1u << block : 0;
    else if (kind == SSHD_KEY_LINE_UNSURE) k->unsure |= block < 32 ? 1u << block : 0;
    else if (kind <= SSHD_KEY_FORGIVEN) sshd_keys_add(k, (SshdKeyEv){(uint16_t)block, (uint8_t)kind, id});
}
int sshd_keys_encode(const SshdKeys *k, int from, uint8_t *out) {
    int n = k->n - from;
    if (from < 0 || n <= 0) return 0;
    if (n > SSHD_KEYS_PER_EVENT) n = SSHD_KEYS_PER_EVENT;
    memset(out, 0, (size_t)(4 + 8 * n));
    out[0] = 1, out[1] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        uint8_t *p = out + 4 + 8 * i;
        const SshdKeyEv *e = &k->e[from + i];
        p[0] = (uint8_t)e->block, p[1] = (uint8_t)(e->block >> 8), p[2] = e->kind;
        for (int b = 0; b < 4; b++) p[4 + b] = (uint8_t)(e->id >> (8 * b));
    }
    return 4 + 8 * n;
}
int sshd_keys_receive(SshdKeys *k, const uint8_t *d, int len) {
    if (!d || len < 4 || d[0] != 1 || len != 4 + 8 * d[1]) return -1;
    int added = 0;
    for (int i = 0; i < d[1]; i++) {
        const uint8_t *p = d + 4 + 8 * i;
        SshdKeyEv e = {(uint16_t)(p[0] | p[1] << 8), p[2], (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24};
        added += sshd_keys_add(k, e);
        if (e.block < 32) k->backed |= 1u << e.block;
    }
    return added;
}
int sshd_keys_watch(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count, const uint16_t scene[8], uint32_t (*nonce)(void *), void *u) {
    int added = 0;
    if (w->armed && w->block == block && count != w->count) {
        if (count > w->count)
            for (int i = w->count; i < count; i++)
                added += sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_PICKED, nonce(u) & ~SSHD_KEY_DOOR});
        else {
            int flag = -1;   /* the game's unlock sets the door's flag and takes the key in the same call: the flag that came with this look names the door */
            for (int i = 127; i >= 0; i--) if ((scene[i / 16] & ~w->scene[i / 16]) >> (i % 16) & 1) flag = i;
            // keys above what the ledger gives (held before it, or one too many) are spent first and are not written down: counted against
            // the ledger they would swallow a later key of the partner's
            int spare = w->count - sshd_keys_floor(k, block, w->scene);
            for (int i = w->count - (spare > 0 ? spare : 0) - 1; i >= count; i--)
                added += sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_SPENT, flag >= 0 && i == count ? SSHD_KEY_DOOR | (uint32_t)flag : nonce(u) & ~SSHD_KEY_DOOR});
        }
    }
    w->armed = true, w->block = block, w->count = count;
    memcpy(w->scene, scene, sizeof w->scene);
    if (block < 32 && !(k->seen >> block & 1)) {   /* keys I have that the ledger does not explain (own save, played without co-op) */
        k->seen |= 1u << block;
        if (count > sshd_keys_floor(k, block, scene)) added += sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_HELD, nonce(u) << 8 | (uint32_t)(count > 15 ? 15 : count)});
    }
    return added;
}
int sshd_keys_raise(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count) {
    if (!w->armed || w->block != block) return count;
    int forgiven, f = ledger_sum(k, block, w->scene, &forgiven);
    /* more doors paid than there were keys: two players paid with one key. The same entries on both sides, so once. */
    for (; f < 0 && forgiven < 15; f++, forgiven++)
        if (!sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_FORGIVEN, (uint32_t)forgiven})) break;
    f = f < 0 ? 0 : f > 15 ? 15 : f;
    if (f <= count) return count;
    w->count = f;
    return f;
}
static bool claim(SshdKeyWatch *w, unsigned set) {
    unsigned open = set & ~(unsigned)w->claimed;
    if (!open) return false;
    w->claimed |= (uint8_t)(open & (0u - open)), w->src_wait = 0;
    return true;
}
int sshd_keys_look(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count, const uint16_t scene[8], uint32_t tbox, bool event,
                   uint32_t (*nonce)(void *), void *u) {
    const SshdKeyDungeon *d = sshd_keys_dungeon(block);
    if (!d) {   /* nothing known of this block: keys are only ever added */
        sshd_keys_watch(k, w, block, count, scene, nonce, u);
        return event ? count : sshd_keys_raise(k, w, block, count);
    }
    bool fresh = !w->armed || w->block != block;
    int before = fresh ? count : w->count;
    if (fresh) w->tbox = tbox, w->chest_wait = w->src_wait = w->owed = w->owed_wait = 0, w->mine = 0, w->quiet = 0, w->target = -1;
    if (tbox & ~w->tbox & d->chests) w->chest_wait = SSHD_KEYS_CHEST_WAIT;
    w->tbox = tbox;
    for (unsigned c = 0; c < 32; c++) if (tbox & d->chests & 1u << c) sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_PICKED, SSHD_KEY_CHEST | c});
    unsigned set = 0;
    for (int i = 0; i < d->n_src; i++)
        if (flag_set(scene, d->src[i])) {
            set |= 1u << i;
            sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_PICKED, SSHD_KEY_FLAG | d->src[i]});
            if (!fresh && !flag_set(w->scene, d->src[i])) w->mine |= (uint8_t)(1u << i), w->src_wait = SSHD_KEYS_CHEST_WAIT;   /* (a partner's flag is in w->scene already) */
        }
    if (fresh) w->claimed = (uint8_t)set;
    for (int i = 0; i < d->n_doors; i++)
        if (flag_set(scene, d->door[i][0]) || flag_set(scene, d->door[i][1])) sshd_keys_add(k, (SshdKeyEv){block, SSHD_KEY_SPENT, SSHD_KEY_DOOR | d->door[i][0]});
    w->armed = true, w->block = block, w->count = count;
    memcpy(w->scene, scene, sizeof w->scene);
    /* A key my game gave: my chest's, or that of a source whose flag MY game set. Some sources give the key first and set the flag after their talk, so it
     * is waited for; only a while later is it put down to a flag that came from the partner (both at one source). Nothing is written meanwhile. */
    for (int i = before; i < count; i++) {
        if (w->chest_wait) w->chest_wait = 0;
        else if (!claim(w, set & w->mine)) w->owed++, w->owed_wait = d->n_src ? SSHD_KEYS_CHEST_WAIT : 0;
    }
    while (w->owed && claim(w, set & w->mine)) w->owed--;
    while (w->owed && w->owed_wait <= SSHD_KEYS_CHEST_WAIT - SSHD_KEYS_OWED_GRACE && claim(w, set)) w->owed--;
    if (w->chest_wait && !event) w->chest_wait--;
    if (w->src_wait && !event) w->src_wait--;
    /* no listed source explains it: the list is wrong for this game, so nothing is taken away here any more */
    if (w->owed && (!d->n_src || (!event && --w->owed_wait <= 0))) w->owed = 0, k->unsure |= block < 32 ? 1u << block : 0;
    /* written only when count and result have both stood for a second outside every scene: not in the moment the game writes the count itself, not in the
     * middle of an unlock, and not between a source's flag and its key */
    int target = sshd_keys_exact(k, d, scene);
    if (event || count != before || target != w->target || w->chest_wait || w->src_wait) w->quiet = 0;
    else if (w->quiet < SSHD_KEYS_SETTLE) w->quiet++;
    w->target = target;
    if (w->quiet < SSHD_KEYS_SETTLE || target == count) return count;
    /* (not lowered: a key of mine waits for its source's flag, the ledger file is missing and nothing came from the partner yet, or the list did not
     * explain a key) */
    if (target < count && (w->owed || !(k->backed >> block & 1) || k->unsure >> block & 1)) return count;
    w->count = target, w->quiet = 0;
    return target;
}
int sshd_keys_read(const uint16_t words[8], uint8_t word, uint8_t sb) {
    return word < 8 ? (words[word] >> (sb >> 4)) & ((2 << (sb & 15)) - 1) : 0;
}
void sshd_keys_write(uint16_t words[8], uint8_t word, uint8_t sb, int value) {
    if (word >= 8) return;
    uint16_t mask = (uint16_t)(((2 << (sb & 15)) - 1) << (sb >> 4));
    words[word] = (uint16_t)((words[word] & ~mask) | ((value << (sb >> 4)) & mask));
}
