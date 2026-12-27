/* sshd_flags.c - see sshd_flags.h */
#include "sshd_flags.h"
#include "sshd_share.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool stage_keyed(int set) { return set == SSHD_FS_SCENE || set == SSHD_FS_DUNGEON; }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void copy_stage(char out[SSHD_STAGE8], const char *in) {
    memset(out, 0, SSHD_STAGE8);
    if (in) for (int i = 0; i < SSHD_STAGE8 - 1 && in[i]; i++) out[i] = in[i];  /* (always NUL terminated: 7 characters at most, the game's are 4-5) */
}
static bool stage_eq(const char a[SSHD_STAGE8], const char b[SSHD_STAGE8]) { return !memcmp(a, b, SSHD_STAGE8); }
/* every stage name per flag block, read from the stage files (STIF byte 13); Demo, F021 and F405 have none */
static const char *const STAGE_BLOCKS[] = {
    " D000 F000 F001r F002r F004r F005r F006r F007r F008r F009r F012r F013r F014r F015r F016r F017r F018r ",
    " F100 F100_1 F101 ",
    " F102 F102_1 F102_2 ",
    " F103 F103_1 ",
    " F200 F202_3 F202_4 F210 F211 ",
    " F201_1 F201_2 F201_3 F201_4 F202 F202_1 F202_2 F221 ",
    " F300 F300_1 F300_2 F300_3 F300_4 ",
    " F301 F301_1 F301_2 F301_3 F301_4 F301_5 F301_6 F301_7 ",
    " F302 F303 ",
    " B400 F400 F401 F402 F403 F404 F406 F407 ",
    " B100 B100_1 D100 ",
    " B101 B101_1 D101 ",
    " B200 B210 D200 ",
    " B201 B201_1 D201 D201_1 ",
    " B300 D300 D300_1 F300_5 ",
    " B301 D301 D301_1 ",
    " D003_0 D003_1 D003_2 D003_3 D003_4 D003_5 D003_6 D003_7 D003_8 ",
    " F010r F011r F019r F020 F023 ",
    " S100 ",
    " S200 ",
    " S300 ",
    " S000 ",
};
static int stage_block(const char st[SSHD_STAGE8]) {
    char key[SSHD_STAGE8 + 3] = " ";
    int n = 0;
    while (n < SSHD_STAGE8 && st[n]) { key[1 + n] = st[n]; n++; }
    if (!n) return -1;
    key[1 + n] = ' ', key[2 + n] = 0;
    for (int i = 0; i < (int)(sizeof STAGE_BLOCKS / sizeof *STAGE_BLOCKS); i++)
        if (strstr(STAGE_BLOCKS[i], key)) return i;
    return -1;
}
bool sshd_stage_same_block(const char a[SSHD_STAGE8], const char b[SSHD_STAGE8]) {
    if (!strncmp(a, b, SSHD_STAGE8)) return true;
    int k = stage_block(a);
    return k >= 0 && k == stage_block(b);
}

static void slog(SshdFlagSync *s, const char *fmt, ...) {
    if (!s->h.log) return;
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    s->h.log(s->h.user, b);
}
static uint64_t clock_ms(const SshdFlagSync *s) { return s->h.now_ms ? s->h.now_ms(s->h.user) : 0; }

/* The brake window: a ring of the times of the latest clears. Without a clock every call is "now" and the caller restarts the ring per batch. */
static int ring_count(const uint64_t *r, int n, uint64_t now, bool timed) {
    int c = 0;
    for (int i = 0; i < n && i < 16; i++) if (!timed || now - r[i] <= SSHD_BRAKE_WINDOW_MS) c++;
    return c;
}
static void ring_add(uint64_t *r, int *n, uint64_t now, int add) {
    for (int i = 0; i < add; i++) r[(*n)++ % 16] = now;
    if (*n > 1 << 20) *n = 16;
}

const char *sshd_flag_set_name(int set) {
    static const char *const n[SSHD_FS_COUNT] = {"story", "item", "tbox", "scene", "dungeon", "skip", "enemy"};
    return set >= 0 && set < SSHD_FS_COUNT ? n[set] : "?";
}

void sshd_flags_init(SshdFlagSync *s, const SshdFlagHooks *h, bool enabled) {
    memset(s, 0, sizeof *s);
    if (h) s->h = *h;
    s->enabled = enabled;
    if (enabled) s->step = s->partner_step = -1, s->step_sent = -2;   /* (a disabled router stays all zero) */
}

/* done: the story flag my own win sets (zeldaret/ss storyflag_map.h; 812 is also the arena's "won" layer rule in B300's LYSE table). started: for a stage that is
 * also used outside the fight, the flag its fight sets. held: what the partner's win sets. */
static const struct { char stage[SSHD_STAGE8]; uint16_t done, started, held[3]; } BOSS_GATES[] = {
    {"B300", 812, 0, {812}},              /* Moldarach */
    {"B400", 490, 0, {488, 490}},         /* Demise (game complete) */
    {"F401", 131, 143, {131, 149}},       /* the Imprisoned, first fight */
    {"F401", 132, 144, {132}},            /* second */
    {"F401", 133, 145, {133, 485}},       /* third */
    {"F023", 200, 368, {200}},            /* Levias' parasite */
    {"F403", 486, 787, {486, 225, 489}},  /* Ghirahim 3 */
};
#define N_GATES (int)(sizeof BOSS_GATES / sizeof BOSS_GATES[0])
static bool mine_set(const SshdFlagSync *s, uint16_t id) { return s->h.my_story(s->h.user, id) > 0; }
bool sshd_flags_boss_held(const SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    if (s->boss_go_on || !s->h.my_story) return false;
    for (int g = 0; g < N_GATES; g++) {
        if (set == SSHD_FS_STORY) {
            if (!value) continue;
            for (int i = 0; i < 3; i++)
                if (BOSS_GATES[g].held[i] && BOSS_GATES[g].held[i] == id && !mine_set(s, BOSS_GATES[g].done)) return true;
        } else if ((set == SSHD_FS_SCENE || set == SSHD_FS_DUNGEON) && stage_eq(BOSS_GATES[g].stage, stage)) {
            if (!mine_set(s, BOSS_GATES[g].done) && (!BOSS_GATES[g].started || mine_set(s, BOSS_GATES[g].started))) return true;
        }
    }
    return false;
}
static void boss_local_story(SshdFlagSync *s, uint16_t id, uint16_t value) {
    if (!value || !s->boss_held) return;
    for (int g = 0; g < N_GATES; g++)
        if (BOSS_GATES[g].done == id) {
            slog(s, "[coopflags] my own win (story #%u): asking the partner for its state again (%u flags were kept back)", id, s->boss_held);
            s->boss_held = 0;
            sshd_flags_request_resync(s, 3);
            return;
        }
}
void sshd_flags_boss_wait(SshdFlagSync *s, bool wait) {
    bool go_on = !wait;
    if (go_on == s->boss_go_on) return;
    s->boss_go_on = go_on;
    if (go_on && s->boss_held) {
        slog(s, "[coopflags] going on without my own boss fight: asking the partner for its state again (%u flags were kept back)", s->boss_held);
        s->boss_held = 0;
        sshd_flags_request_resync(s, 3);
    }
}

bool sshd_flags_add_pickup(SshdFlagSync *s, const char *stage, uint16_t id) {
    if (s->n_pickups >= SSHD_MAX_PICKUPS) return false;
    copy_stage(s->pickups[s->n_pickups].stage, stage);
    s->pickups[s->n_pickups++].id = id;
    return true;
}
bool sshd_flags_add_reward(SshdFlagSync *s, uint16_t story_flag, uint16_t item, uint16_t count) {
    if (s->n_rewards >= SSHD_MAX_REWARDS) return false;
    s->rewards[s->n_rewards++] = (SshdReward){story_flag, item, count};
    return true;
}

bool sshd_flags_add_mirror_item(SshdFlagSync *s, uint16_t item) {
    for (int i = 0; i < s->n_mirror; i++) if (s->mirror_items[i] == item) return true;
    if (s->n_mirror >= SSHD_MAX_MIRROR) return false;
    s->mirror_items[s->n_mirror++] = item;
    return true;
}
bool sshd_flags_add_personal_story(SshdFlagSync *s, uint16_t flag) {
    for (int i = 0; i < s->n_personal; i++) if (s->personal_story[i] == flag) return true;
    if (s->n_personal >= SSHD_MAX_PERSONAL) return false;
    s->personal_story[s->n_personal++] = flag;
    return true;
}
static bool is_personal_story(const SshdFlagSync *s, uint16_t id) {
    for (int i = 0; i < s->n_personal; i++) if (s->personal_story[i] == id) return true;
    return false;
}

/* a shop's "sold out" mark is shared once what one player buys reaches both (sshd_share.h) */
static bool shop_shared(const SshdFlagSync *s, uint16_t id) { return s->share_items && sshd_share_shop_mark(id); }

SshdFlagRoute sshd_flag_route(const SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id) {
    switch (set) {
    case SSHD_FS_STORY: return !shop_shared(s, id) && (is_personal_story(s, id) || sshd_story_class(id) == SSHD_SC_PERSONAL) ? SSHD_ROUTE_PER_PLAYER : SSHD_ROUTE_SHARED;
    case SSHD_FS_DUNGEON: return id < 128 && s->dun_private[id / 16] >> (id % 16) & 1 ? SSHD_ROUTE_PER_PLAYER : SSHD_ROUTE_SHARED;   /* (the small-key count: sshd_keys.h) */
    case SSHD_FS_ENEMY: return SSHD_ROUTE_SHARED;
    case SSHD_FS_SCENE: {
        char st[SSHD_STAGE8];
        copy_stage(st, stage);
        for (int i = 0; i < s->n_pickups; i++)
            if (s->pickups[i].id == id && sshd_stage_same_block(s->pickups[i].stage, st)) return SSHD_ROUTE_PER_PLAYER;
        return SSHD_ROUTE_SHARED;
    }
    default: return SSHD_ROUTE_PER_PLAYER;  /* item, tbox, skip (and anything unknown: never cross the wire) */
    }
}

/* ---- codecs */
int sshd_flags_encode(int set, const char stage[SSHD_STAGE8], const SshdFlagChange *c, int n, uint8_t *out) {
    if (set < 0 || set >= SSHD_FS_COUNT || n < 1 || n > SSHD_FLAGS_PER_EVENT) return 0;
    memset(out, 0, SSHD_FLAGS_HDR + 4 * n);
    out[0] = 1, out[1] = (uint8_t)set, out[2] = (uint8_t)n;
    if (stage_keyed(set)) copy_stage((char *)out + 4, stage);
    for (int i = 0; i < n; i++) put16(out + SSHD_FLAGS_HDR + 4 * i, c[i].id), put16(out + SSHD_FLAGS_HDR + 4 * i + 2, c[i].value);
    return SSHD_FLAGS_HDR + 4 * n;
}
bool sshd_flags_decode(const uint8_t *in, int len, int *set, char stage[SSHD_STAGE8], SshdFlagChange *c, int *n) {
    if (!in || len < SSHD_FLAGS_HDR + 4 || in[0] != 1 || in[1] >= SSHD_FS_COUNT) return false;
    int cnt = in[2];
    if (cnt < 1 || cnt > SSHD_FLAGS_PER_EVENT || len != SSHD_FLAGS_HDR + 4 * cnt) return false;
    for (int i = 4; i < 12; i++) {  /* the stage: printable ASCII, NUL padded, NUL terminated */
        if (in[i] == 0) { for (int j = i; j < 12; j++) if (in[j]) return false; break; }
        if (in[i] < 0x20 || in[i] > 0x7e || i == 11) return false;
    }
    *set = in[1];
    memcpy(stage, in + 4, SSHD_STAGE8);
    for (int i = 0; i < cnt; i++) c[i].id = get16(in + SSHD_FLAGS_HDR + 4 * i), c[i].value = get16(in + SSHD_FLAGS_HDR + 4 * i + 2);
    *n = cnt;
    return true;
}

int sshd_flags_event_flags(const uint8_t *in, int len) {
    int set, n;
    char st[SSHD_STAGE8];
    SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
    return in && sshd_flags_decode(in, len, &set, st, c, &n) ? in[3] : 0;
}

/* ---- story steps */
static bool bit_get(const uint8_t *b, unsigned i) { return (b[i / 8] >> (i % 8)) & 1; }
static void bit_put(uint8_t *b, unsigned i, bool v) { if (v) b[i / 8] |= (uint8_t)(1u << (i % 8)); else b[i / 8] &= (uint8_t)~(1u << (i % 8)); }
void sshd_flags_story_gate(SshdFlagSync *s, bool on) { s->story_off = !on; }
bool sshd_flags_story_gated(const SshdFlagSync *s) { return s->enabled && !s->story_off && s->h.my_story != NULL; }
static int story_my(void *u, uint16_t id) { SshdFlagSync *s = u; return s->h.my_story(s->h.user, id); }
int sshd_flags_story_held(const SshdFlagSync *s) { return s->n_story_held; }
bool sshd_flags_menu_stage(const char *stage) { return stage && !strncmp(stage, "F405", 4) && (stage[4] == 0 || stage[4] == '_'); }

int sshd_flags_story_partner_ahead(const SshdFlagSync *s) {
    if (!sshd_flags_story_gated(s) || s->step < 0 || s->partner_step < 0) return 0;
    return s->partner_step > s->step ? 1 : s->partner_step < s->step ? -1 : 0;
}
/* my step as the game has it NOW, not as last looked at (another file may have been loaded since); what is stamped on what goes to the partner */
static int step_now(const SshdFlagSync *s) { return sshd_story_step(story_my, (void *)(uintptr_t)s); }
void sshd_flags_stamp_step(const SshdFlagSync *s, uint8_t *ev) {
    if (!sshd_flags_story_gated(s)) return;
    int step = step_now(s);
    if (step >= 0) ev[3] = (uint8_t)((ev[3] & 1) | ((step + 1) << 1));
}
static void story_unhold(SshdFlagSync *s, uint16_t id) {
    if (id < SSHD_STORY_IDS && bit_get(s->hold_has, id)) bit_put(s->hold_has, id, false), s->n_story_held--;
}
static bool adv_rx(SshdFlagSync *s, const uint8_t *b, int len);
static void adv_send(SshdFlagSync *s, bool answer);
static void ahead_put(SshdFlagSync *s, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value, int tag);
static void mark_drop(SshdFlagSync *s, const char stage[SSHD_STAGE8], uint16_t id) {
    for (int i = 0; i < s->n_mark; i++)
        if (s->mark[i].id == id && sshd_stage_same_block(s->mark[i].stage, stage)) { memmove(s->mark + i, s->mark + i + 1, sizeof s->mark[0] * (size_t)(--s->n_mark - i)); return; }
}
static void mark_hold(SshdFlagSync *s, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value, int tag) {
    for (int i = 0; i < s->n_mark; i++)
        if (s->mark[i].id == id && sshd_stage_same_block(s->mark[i].stage, stage)) { s->mark[i].value = value; if (tag < s->mark[i].tag) s->mark[i].tag = (uint8_t)tag; return; }
    if (s->n_mark == SSHD_MARKQ) return;   /* (more than the table holds: cannot happen) */
    memcpy(s->mark[s->n_mark].stage, stage, SSHD_STAGE8);
    s->mark[s->n_mark].id = id, s->mark[s->n_mark].value = value, s->mark[s->n_mark++].tag = (uint8_t)tag;
    slog(s, "[coopflags] story steps: %.8s scene flag #%u marks a cutscene as played: held, so my own copy of the scene still starts", stage, id);
}
static void story_local(SshdFlagSync *s, uint16_t id) {   /* my own game changed this flag: it is mine now, and my game has played that part itself */
    if (id >= SSHD_STORY_IDS) return;
    bit_put(s->from_partner, id, false);
    story_unhold(s, id);
}
void sshd_flags_applied_story(SshdFlagSync *s, uint16_t id, uint16_t value, uint16_t now, uint16_t *seen) {
    if (now != value) return;   /* (the game did not take it as written: the watcher sees what it did) */
    *seen = now;
    sshd_flags_local_change(s, SSHD_FS_STORY, "", id, now);   /* (the echo the watcher would have reported: its suppression is used up here) */
}
void sshd_flags_story_loaded(SshdFlagSync *s) {
    memset(s->from_partner, 0, sizeof s->from_partner);
    /* cutscene marks still waiting for their stage were judged against the step of the game I had before the load: drop them (the partner's snapshot brings them
     * again when I get there, and they are judged against the file I am in now) */
    int k = 0;
    for (int i = 0; i < s->n_pend; i++)
        if (!(s->pend[i].set == SSHD_FS_SCENE && sshd_story_event_mark(s->pend[i].stage, s->pend[i].id))) s->pend[k++] = s->pend[i];
    s->n_pend = k;
}
void sshd_flags_story_forget(SshdFlagSync *s) {
    memset(s->from_partner, 0, sizeof s->from_partner), memset(s->hold_has, 0, sizeof s->hold_has);
    s->n_story_held = s->n_mark = 0;
    s->n_ahead = 0;
}
int sshd_flags_story_update(SshdFlagSync *s) {
    if (!sshd_flags_story_gated(s)) return -1;
    int old = s->step;
    s->step = sshd_story_step(story_my, s);
    if (s->step != old && old >= 0 && s->step >= 0)
        slog(s, "[coopflags] story step %d -> %d (%s %s)", old, s->step, s->step > old ? "done:" : "back before:", sshd_story_step_name(s->step > old ? s->step - 1 : s->step));
    if (s->step >= 0 && s->step != s->step_sent && s->h.send) {
        uint8_t b[SSHD_STEP_SIZE] = {1, (uint8_t)(s->step + 1), 0, 0};
        if (s->h.send(s->h.user, SSHD_EV_STEP, b, sizeof b)) s->step_sent = s->step;
    }
    /* I came up to where the partner is (or was): its stage flags were dropped while it was ahead, and its story flags carry its newest step: ask again */
    if (old >= 0 && s->step > old && s->partner_step >= old) sshd_flags_request_resync(s, 4);
    return s->step;
}
/* Another adventure (SSHD_STORY_FAR): tag = the step the partner sent with */
static bool step_far(const SshdFlagSync *s, int tag) { return s->adv != SSHD_ADV_SAME && tag != SSHD_STEP_UNKNOWN && tag >= 0 && s->step >= 0 && tag - s->step > SSHD_STORY_FAR; }
/* The partner's story flag: 0 = apply it now, 1 = held / nothing to do / refused. */
static int story_gate_rx(SshdFlagSync *s, uint16_t id, uint16_t value, int tag) {
    int mine = s->h.my_story(s->h.user, id);
    if (mine < 0 || id >= SSHD_STORY_IDS) return mine < 0 ? 1 : 0;   /* (not a flag of this game: nothing to apply) */
    if (value == mine) { story_unhold(s, id); return 1; }
    SshdStoryClass cls = shop_shared(s, id) ? SSHD_SC_SIDE : sshd_story_class(id);
    bool far = step_far(s, tag);
    int ms = sshd_story_milestone_step(id);
    if (ms >= 0) tag = ms;   /* (a milestone carries its own step: it can only be "passed" by a game that has it) */
    if ((cls != SSHD_SC_SIDE || far) && !(tag != SSHD_STEP_UNKNOWN && s->step >= 0 && s->step > tag)) {
        /* (the same value again, as every resync sends it, keeps the EARLIEST step it was seen with; a new value carries its own) */
        if (!bit_get(s->hold_has, id)) bit_put(s->hold_has, id, true), s->n_story_held++, s->hold_tag[id] = (uint8_t)tag;
        else if (s->hold_val[id] != value || tag < s->hold_tag[id]) s->hold_tag[id] = (uint8_t)tag;
        s->hold_val[id] = value;
        if (!s->story_held++) slog(s, "[coopflags] story steps: the partner's story #%u=%u (its step %d, mine %d) is HELD, not applied; later ones are counted", id, value, tag == SSHD_STEP_UNKNOWN ? -1 : tag, s->step);
        return 1;
    }
    if (value < mine && !bit_get(s->from_partner, id) && !sshd_story_cleared_by_story(id)) {
        if (!s->back_refused++) slog(s, "[coopflags] never backwards: the partner's story #%u=%u is lower than my own %d: refused; later ones are counted", id, value, mine);
        return 1;
    }
    story_unhold(s, id);
    return 0;
}

/* ---- quest rewards handled in this save */
static void remember_applied(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value);
bool sshd_item_needs_pouch(uint16_t item) { return item == 116 || item == 125 || item == 153 || item == 100; }   /* Wooden / Hylian Shield, Bottle, Heart Medal */
bool sshd_flags_reward_marked(const SshdFlagSync *s, uint16_t f) { return f < SSHD_STORY_IDS && bit_get(s->reward_done, f); }
void sshd_flags_reward_mark(SshdFlagSync *s, uint16_t f) { if (f < SSHD_STORY_IDS) bit_put(s->reward_done, f, true); }
static void reward_handled(SshdFlagSync *s, uint16_t f) {
    if (f >= SSHD_STORY_IDS || bit_get(s->reward_done, f)) return;
    bit_put(s->reward_done, f, true);
    if (s->h.reward_note) s->h.reward_note(s->h.user, f);
}
int sshd_flags_repair_next(SshdFlagSync *s, bool have_pouch, int free_places, SshdReward *out) {
    char none[SSHD_STAGE8];
    copy_stage(none, NULL);
    while (s->n_repq) {
        SshdReward r = s->repq[0];
        bool drop = sshd_flags_reward_marked(s, r.story_flag) || (s->h.my_item && s->h.my_item(s->h.user, r.item) != 0);   /* (it came another way meanwhile) */
        if (!drop) {
            if (out) *out = r;
            if (sshd_item_needs_pouch(r.item) && !have_pouch) return -1;
            if (sshd_item_needs_pouch(r.item) && free_places < 1) return -2;
        }
        memmove(s->repq, s->repq + 1, sizeof s->repq[0] * (size_t)--s->n_repq);
        if (drop) { reward_handled(s, r.story_flag); continue; }
        reward_handled(s, r.story_flag);
        remember_applied(s, SSHD_FS_ITEM, none, r.item, 1);
        s->repair_grants++;
        return 1;
    }
    return 0;
}

/* ---- local side */
static bool suppressed(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    for (int i = 0; i < SSHD_SUPPRESS; i++)
        if (s->sup[i].set == set + 1 && s->sup[i].id == id && s->sup[i].value == value && (stage_keyed(set) ? sshd_stage_same_block(s->sup[i].stage, stage) : stage_eq(s->sup[i].stage, stage))) {
            s->sup[i].set = 0;  /* (once: the next real change of that flag goes out) */
            return true;
        }
    return false;
}
static void remember_applied(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    int i = s->sup_next++ % SSHD_SUPPRESS;
    s->sup[i].set = (uint8_t)(set + 1), s->sup[i].id = id, s->sup[i].value = value;
    memcpy(s->sup[i].stage, stage, SSHD_STAGE8);
}

void sshd_flags_not_applied(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    (void)suppressed(s, set, stage, id, value);   /* (nothing was written, so no echo comes: my own later change of this flag must go out) */
}

bool sshd_flags_local_grant(SshdFlagSync *s, uint16_t item, uint16_t count, uint16_t story_flag) {
    if (!s->enabled || !s->h.send) return false;
    uint8_t b[SSHD_GRANT_SIZE] = {1};
    s->tx_serial++;
    put32(b + 4, s->tx_serial), put16(b + 8, item), put16(b + 10, count), put16(b + 12, story_flag);
    if (!s->h.send(s->h.user, SSHD_EV_GRANT, b, sizeof b)) { s->tx_serial--; return false; }
    s->tx_grants++;
    return true;
}

bool sshd_flags_local_change(SshdFlagSync *s, int set, const char stage_in[SSHD_STAGE8], uint16_t id, uint16_t value) {
    if (!s->enabled || set < 0 || set >= SSHD_FS_COUNT) return false;
    char stage[SSHD_STAGE8];
    copy_stage(stage, stage_keyed(set) ? stage_in : NULL);
    if (sshd_flag_route(s, set, stage_in, id) != SSHD_ROUTE_SHARED) return false;
    if (suppressed(s, set, stage, id, value)) return false;
    if (set == SSHD_FS_STORY) story_local(s, id);
    if (set == SSHD_FS_SCENE) mark_drop(s, stage, id), ahead_put(s, stage, id, 0, 0);   /* (my own change: nothing older of the partner's comes over it) */
    if (set == SSHD_FS_STORY) boss_local_story(s, id, value);
    if (value == 0 && (set == SSHD_FS_STORY || set == SSHD_FS_DUNGEON || set == SSHD_FS_SCENE || set == SSHD_FS_ENEMY)) {
        /* mass-clear brake (outgoing): a burst of clears is a reset / a load / a bug, not play. Nothing of it goes to the partner (it keeps its progress);
         * the clears already queued in this burst are taken back too. */
        uint64_t now = clock_ms(s);
        bool timed = s->h.now_ms != NULL;
        ring_add(s->clr_tx, &s->clr_tx_n, now, 1);
        if (ring_count(s->clr_tx, s->clr_tx_n, now, timed) >= SSHD_BRAKE_CLEARS) {
            int k = 0;
            for (int i = 0; i < s->n_out; i++) if (s->outq[i].c.value != 0 || s->outq[i].set == SSHD_FS_ITEM) s->outq[k++] = s->outq[i];
            s->n_out = k;
            if (!s->brake_tx) slog(s, "[coopflags] clear brake: %d flags cleared within %d ms in my game (a load or a reset): not sent to the partner", SSHD_BRAKE_CLEARS, SSHD_BRAKE_WINDOW_MS);
            s->brake_tx++;
            return false;
        }
    }
    if (s->n_out >= SSHD_OUTQ) sshd_flags_flush(s);
    if (s->n_out >= SSHD_OUTQ) return false;  /* (nowhere to send: dropped, the next full sync repairs it) */
    SshdFlagOut *o = &s->outq[s->n_out++];
    o->set = (uint8_t)set, o->c.id = id, o->c.value = value;
    memcpy(o->stage, stage, SSHD_STAGE8);
    if (set == SSHD_FS_STORY && value)
        for (int i = 0; i < s->n_rewards; i++)
            if (s->rewards[i].story_flag == id) { sshd_flags_local_grant(s, s->rewards[i].item, s->rewards[i].count, id); reward_handled(s, id); }
    return true;
}

bool sshd_flags_local_item(SshdFlagSync *s, uint16_t item_flag, uint16_t before, uint16_t now) {
    if (!s->enabled || before != 0 || now == 0) return false;
    bool reg = false;
    for (int i = 0; i < s->n_mirror && !reg; i++) reg = s->mirror_items[i] == item_flag;
    if (!reg) return false;
    char none[SSHD_STAGE8];
    copy_stage(none, NULL);
    if (suppressed(s, SSHD_FS_ITEM, none, item_flag, 1)) return false;  /* it came from the partner's grant */
    return sshd_flags_local_grant(s, item_flag, 1, 0);
}

int sshd_flags_flush(SshdFlagSync *s) {
    int events = 0;
    bool done[SSHD_OUTQ] = {0};
    for (int i = 0; i < s->n_out; i++) {
        if (done[i]) continue;
        SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
        int n = 0;
        for (int j = i; j < s->n_out && n < SSHD_FLAGS_PER_EVENT; j++)
            if (!done[j] && s->outq[j].set == s->outq[i].set && stage_eq(s->outq[j].stage, s->outq[i].stage)) {
                /* (the same flag changed twice before the flush: only the newest value matters, but keep order of first appearance) */
                int k = 0;
                while (k < n && c[k].id != s->outq[j].c.id) k++;
                if (k == n) c[n++] = s->outq[j].c; else c[k] = s->outq[j].c;
                done[j] = true;
            }
        uint8_t b[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];
        int len = sshd_flags_encode(s->outq[i].set, s->outq[i].stage, c, n, b);
        if (len) sshd_flags_stamp_step(s, b);
        if (len && s->h.send && s->h.send(s->h.user, SSHD_EV_FLAGS, b, len)) events++, s->tx_flags += (uint32_t)n;
    }
    s->n_out = 0;
    if (!s->h.now_ms) s->clr_tx_n = 0;
    return events;
}

/* polled only while a game file is in play, so the total told here is never a title screen's or a load's */
static void purse_send(SshdFlagSync *s, uint32_t total) {
    if (!s->purse_due || !s->adv_have || s->adv != SSHD_ADV_SAME || !s->h.send) return;
    uint8_t b[SSHD_PURSE_SIZE] = {1};
    put32(b + 4, total);
    if (s->h.send(s->h.user, SSHD_EV_PURSE, b, sizeof b)) s->purse_due = false;
}
bool sshd_flags_wallet_poll(SshdFlagSync *s, uint32_t total) {
    if (!s->enabled) return false;
    if (!s->have_wallet) { s->have_wallet = true, s->wallet_last = total; purse_send(s, total); return false; }
    if (total == s->wallet_last) { purse_send(s, total); return false; }
    if (s->adv_have && s->adv != SSHD_ADV_SAME) { s->wallet_last = total; return false; }   /* (not known to be one adventure: my rupees stay mine) */
    int32_t delta = (int32_t)total - (int32_t)s->wallet_last;
    uint8_t b[SSHD_WALLET_SIZE] = {1};
    s->wallet_last = total;
    put32(b + 4, ++s->tx_serial), put32(b + 8, (uint32_t)delta), put32(b + 12, total);
    if (s->h.send && s->h.send(s->h.user, SSHD_EV_WALLET, b, sizeof b)) { s->tx_wallet++; purse_send(s, total); return true; }   /* (the total after its delta: the order is kept) */
    return false;
}

void sshd_flags_wallet_reset(SshdFlagSync *s, uint32_t total) { s->have_wallet = true, s->wallet_last = total; }

/* ---- remote side */
static bool keep_back(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    if (!sshd_flags_boss_held(s, set, stage, id, value)) return false;
    if (!s->boss_held++) slog(s, "[coopflags] boss rule: I still have my own fight: the partner's %s #%u=%u (%.8s) is kept back", sshd_flag_set_name(set), id, value, stage);
    return true;
}
static bool keep_for_fight(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    if (!s->fight || !(set == SSHD_FS_STORY || (stage_keyed(set) && stage_eq(stage, s->fight_stage)))) return false;
    for (int i = 0; i < s->n_keep; i++)
        if (s->keep[i].set == set && s->keep[i].id == id && stage_eq(s->keep[i].stage, stage)) { s->keep[i].value = value; return true; }
    if (s->n_keep == SSHD_KEEPQ) return false;  /* (full: let it through rather than lose it) */
    s->keep[s->n_keep] = (SshdFlagPending){(uint8_t)set, {0}, id, value};
    memcpy(s->keep[s->n_keep++].stage, stage, SSHD_STAGE8);
    return true;
}
static void apply_one(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value) {
    if (stage_keyed(set) && s->h.in_stage && !s->h.in_stage(s->h.user, stage)) {  /* another stage: keep it for when I get there (same flag again: newest wins) */
        for (int i = 0; i < s->n_pend; i++)
            if (s->pend[i].set == set && s->pend[i].id == id && sshd_stage_same_block(s->pend[i].stage, stage)) { s->pend[i].value = value; s->deferred++; return; }
        if (s->n_pend == SSHD_PENDQ) { memmove(s->pend, s->pend + 1, sizeof s->pend[0] * (SSHD_PENDQ - 1)); s->n_pend--; }
        s->pend[s->n_pend++] = (SshdFlagPending){(uint8_t)set, {0}, id, value};
        memcpy(s->pend[s->n_pend - 1].stage, stage, SSHD_STAGE8);
        s->deferred++;
        return;
    }
    if (keep_back(s, set, stage, id, value)) return;
    if (keep_for_fight(s, set, stage, id, value)) return;
    remember_applied(s, set, stage, id, value);
    if (set == SSHD_FS_STORY && id < SSHD_STORY_IDS) bit_put(s->from_partner, id, true);
    if (s->h.apply_flag) s->h.apply_flag(s->h.user, set, stage, id, value);
    s->applied++;
}
/* release the held cutscene marks my step has passed */
static int marks_release(SshdFlagSync *s) {
    int n = 0;
    for (int i = 0; i < s->n_mark;) {
        if (s->mark[i].tag == SSHD_STEP_UNKNOWN || s->step <= s->mark[i].tag) { i++; continue; }
        char st[SSHD_STAGE8];
        memcpy(st, s->mark[i].stage, SSHD_STAGE8);
        uint16_t id = s->mark[i].id, v = s->mark[i].value;
        mark_drop(s, st, id);
        apply_one(s, SSHD_FS_SCENE, st, id, v);
        n++;
    }
    return n;
}
int sshd_flags_story_release(SshdFlagSync *s) {
    if (!sshd_flags_story_gated(s) || (!s->n_story_held && !s->n_mark) || s->step < 0) return 0;
    char none[SSHD_STAGE8];
    copy_stage(none, NULL);
    int n = 0;
    marks_release(s);
    for (unsigned id = 0; id < SSHD_STORY_IDS && s->n_story_held; id++) {
        if (!bit_get(s->hold_has, id) || s->hold_tag[id] == SSHD_STEP_UNKNOWN || s->step <= s->hold_tag[id]) continue;
        uint16_t v = s->hold_val[id];
        if (story_gate_rx(s, (uint16_t)id, v, s->hold_tag[id])) { story_unhold(s, (uint16_t)id); continue; }   /* (I have it, or it would take me back) */
        apply_one(s, SSHD_FS_STORY, none, (uint16_t)id, v);
        s->story_released++, n++;
    }
    if (n) slog(s, "[coopflags] story steps: my step is %d now: %d of the partner's held story flags applied, %d still wait", s->step, n, s->n_story_held);
    return n;
}

void sshd_flags_fight(SshdFlagSync *s, const char *stage) {
    if (stage) {
        if (!s->fight) slog(s, "[coopflags] my boss stands (%.8s): the partner's story and arena flags wait until it is gone", stage);
        s->fight = true, copy_stage(s->fight_stage, stage);
        return;
    }
    if (!s->fight) return;
    s->fight = false;
    int n = s->n_keep;
    s->n_keep = 0;
    slog(s, "[coopflags] my boss fight is over: applying %d flags that waited", n);
    for (int i = 0; i < n; i++) { SshdFlagPending p = s->keep[i]; apply_one(s, p.set, p.stage, p.id, p.value); }  /* (fight is false: none is kept again) */
}
/* The partner-ahead store: newest wins per (stage, flag); only sets are kept (a clear takes the set back). Full: the oldest goes. */
static void ahead_put(SshdFlagSync *s, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value, int tag) {
    int i = 0;
    uint8_t told = 0;
    while (i < s->n_ahead && !(s->ahead[i].id == id && sshd_stage_same_block(s->ahead[i].stage, stage))) i++;
    if (i < s->n_ahead) { memmove(s->ahead + i, s->ahead + i + 1, sizeof s->ahead[0] * (size_t)(s->n_ahead - i - 1)); memmove(s->ahead_tag + i, s->ahead_tag + i + 1, (size_t)(s->n_ahead - i - 1)); told = s->ahead_told[i]; memmove(s->ahead_told + i, s->ahead_told + i + 1, (size_t)(s->n_ahead - i - 1)); s->n_ahead--; }
    if (!value) return;
    if (s->n_ahead == SSHD_AHEADQ) { memmove(s->ahead, s->ahead + 1, sizeof s->ahead[0] * (SSHD_AHEADQ - 1)); memmove(s->ahead_tag, s->ahead_tag + 1, SSHD_AHEADQ - 1); memmove(s->ahead_told, s->ahead_told + 1, SSHD_AHEADQ - 1); s->n_ahead--; }
    s->ahead[s->n_ahead] = (SshdFlagPending){SSHD_FS_SCENE, {0}, id, value};
    memcpy(s->ahead[s->n_ahead].stage, stage, SSHD_STAGE8);
    s->ahead_told[s->n_ahead] = told;
    s->ahead_tag[s->n_ahead++] = (uint8_t)tag;
}
int sshd_flags_ahead_release(SshdFlagSync *s) {
    if (!s->enabled) return 0;
    int n = 0;
    for (int i = 0; i < s->n_ahead;) {
        SshdFlagPending p = s->ahead[i];
        bool passed = !sshd_flags_story_gated(s) || (s->step >= 0 && s->step >= s->ahead_tag[i]);
        int kind = !passed && !step_far(s, s->ahead_tag[i]) && s->h.door_reads && s->h.in_stage && s->h.in_stage(s->h.user, p.stage) ? s->h.door_reads(s->h.user, p.id) : SSHD_DOOR_NONE;
        bool door = kind == SSHD_DOOR_OPENS;
        if (kind == SSHD_DOOR_STORY && !s->ahead_told[i]) {
            s->ahead_told[i] = 1, s->door_gated++;
            slog(s, "[coopflags] story steps: the partner (further on) opened a door here that leads on (scene #%u, %.8s): it stays as my own story has it", p.id, p.stage);
        }
        if (!passed && !door) { i++; continue; }
        memmove(s->ahead + i, s->ahead + i + 1, sizeof s->ahead[0] * (size_t)(s->n_ahead - i - 1));
        memmove(s->ahead_tag + i, s->ahead_tag + i + 1, (size_t)(s->n_ahead - i - 1));
        memmove(s->ahead_told + i, s->ahead_told + i + 1, (size_t)(s->n_ahead - i - 1));
        s->n_ahead--;
        if (door) s->door_opened++, slog(s, "[coopflags] story steps: a door here reads scene #%u (%.8s), which the partner (further on) has set: applied", p.id, p.stage);
        apply_one(s, p.set, p.stage, p.id, p.value);
        n++;
    }
    return n;
}

int sshd_flags_stage_changed(SshdFlagSync *s, const char stage_in[SSHD_STAGE8]) {
    copy_stage(s->stage, stage_in);
    if (!s->enabled) return 0;
    int applied = 0;
    for (int i = 0; i < s->n_pend;) {
        if (stage_keyed(s->pend[i].set) ? sshd_stage_same_block(s->pend[i].stage, s->stage) : stage_eq(s->pend[i].stage, s->stage)) {
            SshdFlagPending p = s->pend[i];
            memmove(s->pend + i, s->pend + i + 1, sizeof s->pend[0] * (size_t)(s->n_pend - i - 1));
            s->n_pend--;
            if (keep_back(s, p.set, p.stage, p.id, p.value)) continue;
            if (keep_for_fight(s, p.set, p.stage, p.id, p.value)) continue;
            remember_applied(s, p.set, p.stage, p.id, p.value);
            if (s->h.apply_flag) s->h.apply_flag(s->h.user, p.set, p.stage, p.id, p.value);
            s->applied++, applied++;
        } else i++;
    }
    return applied;
}

static void take_item(SshdFlagSync *s, uint16_t item) {   /* the partner owns it: mine too when the rules say so */
        char none[SSHD_STAGE8];
        copy_stage(none, NULL);
        bool reg = false;
        for (int k = 0; k < s->n_mirror && !reg; k++) reg = s->mirror_items[k] == item;
        if (!reg) {   /* a quest reward the partner holds: mine too when its "given" flag is set here and its reward never reached this save */
            for (int k = 0; k < s->n_rewards && s->h.my_story; k++) {
                const SshdReward *r = &s->rewards[k];
                if (r->item != item || s->h.my_story(s->h.user, r->story_flag) <= 0 || s->h.my_item(s->h.user, item) != 0 || sshd_flags_reward_marked(s, r->story_flag)) continue;
                bool queued = false;
                for (int q = 0; q < s->n_repq && !queued; q++) queued = s->repq[q].story_flag == r->story_flag;
                if (queued || s->n_repq == SSHD_REPAIRQ) continue;
                s->repq[s->n_repq++] = *r;
                slog(s, "[coopflags] story #%u (reward given) is set here, the partner holds item %u and I never got it: it will be given", r->story_flag, item);
            }
            return;
        }
        if (s->h.my_item(s->h.user, item) != 0) return;   /* (I have it / not readable) */
        remember_applied(s, SSHD_FS_ITEM, none, item, 1);
        slog(s, "[coopflags] the partner owns key item %u and I do not (a grant that never came): giving it now", item);
        if (s->h.grant) s->h.grant(s->h.user, item, 1);
        s->repair_grants++;
}
int sshd_flags_solo_items(SshdFlagSync *s, const int16_t *step, int n) {
    if (!s->enabled || !s->h.my_item || !sshd_flags_story_gated(s)) return 0;
    s->step = step_now(s);
    if (s->step < 0) return 0;
    uint32_t was = s->repair_grants;
    int q = s->n_repq;
    for (int i = 0; i < n && i < 512; i++) if (step[i] >= 0 && step[i] <= s->step) take_item(s, (uint16_t)i);
    return (int)(s->repair_grants - was) + s->n_repq - q;
}
/* ---- one adventure or two */
static void adv_send(SshdFlagSync *s, bool answer) {
    if (!s->adv_have || !s->h.send) return;
    uint8_t b[SSHD_ADV_SIZE] = {1, (uint8_t)((answer ? 1 : 0) | (s->adv_my_ok ? 2 : 0)), 0, 0};
    int step = sshd_flags_story_gated(s) ? step_now(s) : -1;
    b[2] = (uint8_t)(step >= 0 ? step + 1 : 0);
    for (int i = 0; i < 8; i++) b[4 + i] = (uint8_t)(s->adv_mark >> (8 * i)), b[12 + i] = (uint8_t)(s->adv_nonce >> (8 * i));
    s->h.send(s->h.user, SSHD_EV_ADV, b, sizeof b);
}
/* both sides work this out alone from the same two messages and come to the same answer and the same number */
static void adv_decide(SshdFlagSync *s) {
    if (!s->adv_have || !s->adv_peer_have) { s->adv = SSHD_ADV_UNKNOWN; return; }
    int mine = sshd_flags_story_gated(s) ? step_now(s) : -1, theirs = s->partner_step >= 0 ? s->partner_step : s->adv_peer_step, was = s->adv;
    bool same = s->adv_mark && s->adv_mark == s->adv_peer_mark;
    bool close = mine < 0 || theirs < 0 || (mine - theirs <= SSHD_STORY_FAR && theirs - mine <= SSHD_STORY_FAR);
    if (same || close || (s->adv_my_ok && s->adv_peer_ok)) {
        if (!same) {
            uint64_t m = s->adv_mark > s->adv_peer_mark ? s->adv_mark : s->adv_peer_mark;
            s->adv_mark = m ? m : ((s->adv_nonce ^ s->adv_peer_nonce) | 1);
            s->adv_peer_mark = s->adv_mark;   /* (the other side works out the same) */
        }
        s->adv = SSHD_ADV_SAME;
        if (was == SSHD_ADV_OTHER) sshd_flags_request_resync(s, 7);
    } else {
        s->adv = SSHD_ADV_OTHER;
        memset(s->hold_has, 0, sizeof s->hold_has), s->n_story_held = s->n_mark = s->n_ahead = 0;
    }
    if (s->adv == SSHD_ADV_SAME && was != SSHD_ADV_SAME) s->purse_due = true;
    if (s->adv != was) slog(s, "[coopflags] adventure: %s (my step %d, the partner's %d)", s->adv == SSHD_ADV_SAME ? "one and the same" : "TWO DIFFERENT: nothing is shared", mine, theirs);
}
static bool adv_rx(SshdFlagSync *s, const uint8_t *b, int len) {
    if (len != SSHD_ADV_SIZE || b[0] != 1) { s->rejected++; return false; }
    uint64_t m = 0, n = 0;
    for (int i = 7; i >= 0; i--) m = m << 8 | b[4 + i], n = n << 8 | b[12 + i];
    s->adv_peer_have = true, s->adv_peer_ok = (b[1] & 2) != 0, s->adv_peer_mark = m, s->adv_peer_nonce = n;
    s->adv_peer_step = b[2] ? b[2] - 1 : -1;
    if (s->adv_peer_step >= 0) s->partner_step = s->adv_peer_step;
    if (b[1] & 1) adv_send(s, false);
    adv_decide(s);
    if ((b[1] & 1) && s->adv == SSHD_ADV_SAME) s->purse_due = true;   /* (the partner's game has just (re)started: it is told my total) */
    return true;
}
void sshd_flags_adv_identity(SshdFlagSync *s, uint64_t mark, uint64_t nonce) {
    if (!s->enabled) return;
    s->adv_have = true, s->adv_mark = mark, s->adv_nonce = nonce;
    s->adv_my_ok = false, s->adv = SSHD_ADV_UNKNOWN;
    adv_send(s, true);
    adv_decide(s);
}
void sshd_flags_adv_none(SshdFlagSync *s) { s->adv_have = false, s->adv_my_ok = false, s->adv = SSHD_ADV_UNKNOWN; }
bool sshd_flags_adv_confirm(SshdFlagSync *s) {
    if (s->adv != SSHD_ADV_OTHER) return false;
    if (s->h.backup && !s->h.backup(s->h.user)) return false;
    s->adv_my_ok = true;
    adv_send(s, false);
    adv_decide(s);
    return true;
}
/* the text store: "<slot> <name, 32 hex> <first play time> <last step> <mark, 16 hex>" per line, or "carry <mark>" */
static void name_hex(const uint8_t n[16], char out[33]) { for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", n[i]); }
typedef struct { int slot; char name[33]; long long first; int first_step, step; unsigned long long mark; } AdvLine;
static bool adv_line(const char *p, AdvLine *l) { return sscanf(p, "%d %32s %lld %d %d %llx", &l->slot, l->name, &l->first, &l->first_step, &l->step, &l->mark) == 6; }
#define ADV_AUTOSAVE 3   /* the game's file index of the autosave: a copy of whatever file is being played */
static const char *next_line(const char *p) { const char *e = strchr(p, '\n'); return e ? e + 1 : p + strlen(p); }
uint64_t sshd_adv_lookup(const char *text, const SshdFileId *f) {
    unsigned long long c;
    char name[33];
    name_hex(f->name, name);
    for (const char *p = text; *p; p = next_line(p))
        if (sscanf(p, "carry %llx", &c) == 1) return c;
    for (int pass = 0; pass < 2; pass++)   /* the same file first, then the autosave <-> a file */
        for (const char *p = text; *p; p = next_line(p)) {
            AdvLine l;
            if (!adv_line(p, &l) || strcmp(l.name, name) || (pass ? l.slot != ADV_AUTOSAVE && f->slot != ADV_AUTOSAVE : l.slot != f->slot)) continue;
            if (f->playtime >= l.first && f->step >= l.first_step && f->step <= l.step + SSHD_STORY_FAR) return l.mark;
        }
    return 0;
}
/* drops the lines of a slot (name NULL: all its names) and any carry line */
static void adv_drop(char *text, int slot, const char *name) {
    char *out = text;
    for (const char *p = text; *p;) {
        const char *q = next_line(p);
        AdvLine l;
        bool drop = !strncmp(p, "carry ", 6) || (adv_line(p, &l) && l.slot == slot && (!name || !strcmp(l.name, name)));
        if (!drop) memmove(out, p, (size_t)(q - p)), out += q - p;
        p = q;
    }
    *out = 0;
}
bool sshd_adv_store(char *text, size_t cap, const SshdFileId *f, uint64_t mark) {
    char name[33], line[120];
    name_hex(f->name, name);
    long long first = f->playtime;
    int first_step = f->step;
    for (const char *p = text; *p; p = next_line(p)) {   /* (the play time of the first marking stays: a backup from after it is still this adventure) */
        AdvLine l;
        if (!adv_line(p, &l) || l.slot != f->slot || strcmp(l.name, name) || l.mark != mark) continue;
        if (l.first < first) first = l.first;
        if (l.first_step < first_step) first_step = l.first_step;
    }
    adv_drop(text, f->slot, name);
    int n = snprintf(line, sizeof line, "%d %s %lld %d %d %llx\n", f->slot, name, first, first_step, f->step, (unsigned long long)mark);
    size_t have = strlen(text);
    if (have + (size_t)n + 1 > cap) return false;
    memcpy(text + have, line, (size_t)n + 1);
    return true;
}
void sshd_adv_forget(char *text, int slot) { adv_drop(text, slot, NULL); }
bool sshd_adv_carry(char *text, size_t cap, uint64_t mark) {
    char line[40];
    int n = snprintf(line, sizeof line, "carry %llx\n", (unsigned long long)mark);
    size_t have = strlen(text);
    if (have + (size_t)n + 1 > cap) return false;
    memcpy(text + have, line, (size_t)n + 1);
    return true;
}

bool sshd_flags_on_event(SshdFlagSync *s, uint16_t type, const void *data, int len) {
    if (!s->enabled) return false;
    const uint8_t *b = data;
    if (type == SSHD_EV_ADV) return adv_rx(s, b, len);
    if (s->adv == SSHD_ADV_OTHER && (type == SSHD_EV_FLAGS || type == SSHD_EV_GRANT || type == SSHD_EV_WALLET || type == SSHD_EV_OWNED || type == SSHD_EV_PURSE)) {   /* (step and resync still count: the menu offers Join) */
        if (type == SSHD_EV_FLAGS && len >= 4 && !(b[3] & SSHD_FLAGS_F_SNAPSHOT) && b[3] >> 1) s->partner_step = (b[3] >> 1) - 1;
        if (!s->adv_dropped++) slog(s, "[coopflags] another adventure: what the partner sends is not taken; later events are counted");
        return true;
    }
    if (type == SSHD_EV_FLAGS) {
        int set, n;
        char stage[SSHD_STAGE8];
        SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
        if (!sshd_flags_decode(b, len, &set, stage, c, &n)) { s->rejected++; return false; }
        if (set != SSHD_FS_DUNGEON && sshd_flag_route(s, set, stage, 0) == SSHD_ROUTE_PER_PLAYER && !(set == SSHD_FS_SCENE)) { s->rejected++; return false; }  /* a per-player set must never arrive */
        bool snapshot = (b[3] & SSHD_FLAGS_F_SNAPSHOT) != 0;
        bool gated = sshd_flags_story_gated(s);
        int tag = b[3] >> 1 ? (b[3] >> 1) - 1 : SSHD_STEP_UNKNOWN;
        if (gated) {
            s->step = sshd_story_step(story_my, s);
            if (tag != SSHD_STEP_UNKNOWN && !snapshot) s->partner_step = tag;
            /* a stage / enemy flag of a partner who is further in the story: that stage is in another state there (another layer, a later visit): not mine to take */
            if (set != SSHD_FS_STORY && tag != SSHD_STEP_UNKNOWN && s->step >= 0 && tag > s->step) {
                if (!s->ahead_dropped) slog(s, "[coopflags] story steps: the partner is ahead (step %d, mine %d): its %s flags of %.8s are not taken; later ones are counted", tag, s->step, sshd_flag_set_name(set), stage);
                s->ahead_dropped += (uint32_t)n;
                if (set == SSHD_FS_SCENE) {   /* not dropped outright: a door in front of me may need it (sshd_flags_ahead_release) */
                    for (int i = 0; i < n; i++) {
                        if (sshd_flag_route(s, set, stage, c[i].id) != SSHD_ROUTE_SHARED || (snapshot && !c[i].value)) continue;
                        /* a cutscene trigger's flag is no door's: it waits until my step is PAST the partner's, and no door applies it (it would switch my scene off) */
                        if (gated && sshd_story_event_mark(stage, c[i].id)) mark_hold(s, stage, c[i].id, c[i].value, tag);
                        else ahead_put(s, stage, c[i].id, c[i].value, tag);
                    }
                    sshd_flags_ahead_release(s);
                }
                return true;
            }
        }
        if (snapshot && stage_keyed(set) && s->h.in_stage && !s->h.in_stage(s->h.user, stage)) { s->snap_rx_dropped++; return true; }  /* not my stage: nothing to learn */
        uint64_t now = clock_ms(s);
        bool timed = s->h.now_ms != NULL;
        if (!timed) s->clr_rx_n = 0;
        int clears = 0;
        for (int i = 0; i < n; i++) clears += c[i].value == 0 && !snapshot;
        bool brake = false;
        if (clears) {
            brake = ring_count(s->clr_rx, s->clr_rx_n, now, timed) + clears >= SSHD_BRAKE_CLEARS;
            ring_add(s->clr_rx, &s->clr_rx_n, now, clears);
        }
        for (int i = 0; i < n; i++) {
            if (sshd_flag_route(s, set, stage, c[i].id) != SSHD_ROUTE_SHARED) { s->rejected++; continue; }  /* (a scene pickup id: mine alone) */
            if (brake && c[i].value == 0) {   /* held until confirmed */
                if (s->n_held == SSHD_HELDQ) { memmove(s->held, s->held + 1, sizeof s->held[0] * (SSHD_HELDQ - 1)); s->n_held--; s->held_dropped++; }
                SshdFlagPending *hp = &s->held[s->n_held++];
                hp->set = (uint8_t)set, hp->id = c[i].id, hp->value = 0;
                memcpy(hp->stage, stage, SSHD_STAGE8);
                s->brake_rx++;
                continue;
            }
            if (snapshot && c[i].value == 0) continue;   /* (a snapshot carries sets only) */
            if (gated && set == SSHD_FS_STORY && story_gate_rx(s, c[i].id, c[i].value, tag)) continue;
            if (gated && set == SSHD_FS_SCENE && sshd_story_event_mark(stage, c[i].id)) {
                if (tag == SSHD_STEP_UNKNOWN || s->step < 0 || s->step <= tag) { mark_hold(s, stage, c[i].id, c[i].value, tag); continue; }
                mark_drop(s, stage, c[i].id);
            }
            apply_one(s, set, stage, c[i].id, c[i].value);
            s->rx_flags++;
        }
        if (brake) slog(s, "[coopflags] clear brake: the partner cleared %d shared flags at once (%s %.8s): HELD, not applied (%d held in all)", clears, sshd_flag_set_name(set), stage, s->n_held);
        return true;
    }
    if (type == SSHD_EV_STEP) {
        if (len != SSHD_STEP_SIZE || b[0] != 1 || b[1] == 0 || b[1] > SSHD_STORY_MAX_STEP + 1) { s->rejected++; return false; }
        s->partner_step = b[1] - 1;
        return true;
    }
    if (type == SSHD_EV_OWNED) {
        if (len < 4 || b[0] != 1 || b[1] > SSHD_OWNED_MAX || len != 4 + 2 * b[1]) { s->rejected++; return false; }
        for (int i = 0; i < b[1]; i++) { uint16_t it = get16(b + 4 + 2 * i); if (it < 512) bit_put(s->partner_items, it, true); }   /* (kept for a take-over) */
        int tag = b[2] ? b[2] - 1 : SSHD_STEP_UNKNOWN;
        if (!s->h.my_item) return true;
        if (sshd_flags_story_gated(s)) {
            s->step = sshd_story_step(story_my, s);
            if (tag == SSHD_STEP_UNKNOWN || s->step < 0 || tag > s->step) return true;   /* a partner ahead of me: its items come when I get there */
        }
        for (int i = 0; i < b[1]; i++) take_item(s, get16(b + 4 + 2 * i));
        return true;
    }
    if (type == SSHD_EV_RESYNC) {
        if (len != SSHD_RESYNC_SIZE || b[0] != 1) { s->rejected++; return false; }
        s->resync_wanted = true, s->resync_rx++;
        if (b[1] == 1) {   /* the partner loaded a file: what I hold of it is from before that load and may not be its state any more: drop it, ask again */
            memset(s->hold_has, 0, sizeof s->hold_has);
            s->n_story_held = s->n_mark = s->n_ahead = 0;
            sshd_flags_request_resync(s, 6);
        }
        return true;
    }
    if (type == SSHD_EV_GRANT) {
        if (len != SSHD_GRANT_SIZE || b[0] != 1 || b[1] != 0) { s->rejected++; return false; }
        uint32_t serial = get32(b + 4);
        if (get16(b + 8) < 512) bit_put(s->partner_items, get16(b + 8), true);   /* (it owns it: a take-over gives it to me if this grant is lost on me) */
        if (serial <= s->rx_serial) { s->dup_grants++; return true; }  /* a resend: already given */
        s->rx_serial = serial;
        if (sshd_flags_story_gated(s) && (s->step = step_now(s)) >= 0 && step_far(s, s->partner_step)) return true;   /* (another adventure: no presents from it) */
        /* the partner earned this quest's reward AGAIN (it reloaded a save from before it, or runs a new program): mine came the first time. "Came" = handled in
         * this save and the quest's flag is still set here (the grant goes out before the flag does, so on the first time it is not set yet; after a load of my
         * own from before the quest it is not set either, and the reward is rightly given again) */
        if (get16(b + 12) && sshd_flags_reward_marked(s, get16(b + 12)) && s->h.my_story && s->h.my_story(s->h.user, get16(b + 12)) > 0) { s->dup_grants++; return true; }
        char none[SSHD_STAGE8];
        copy_stage(none, NULL);
        remember_applied(s, SSHD_FS_ITEM, none, get16(b + 8), 1);  /* (the item flag that follows from this grant is not mirrored back) */
        if (s->h.grant) s->h.grant(s->h.user, get16(b + 8), get16(b + 10));
        if (get16(b + 12)) reward_handled(s, get16(b + 12));   /* (a quest reward: handled in this save from now on) */
        s->rx_grants++;
        return true;
    }
    if (type == SSHD_EV_PURSE) {
        if (len != SSHD_PURSE_SIZE || b[0] != 1) { s->rejected++; return false; }
        if (!s->adv_have || s->adv != SSHD_ADV_SAME || !s->have_wallet) return true;   /* (not in play: my own hello asks the partner again) */
        uint32_t theirs = get32(b + 4), mine = s->wallet_last;
        int size = s->h.wallet_max ? s->h.wallet_max(s->h.user) : 0;
        uint32_t to = size > 0 && theirs > (uint32_t)size ? (uint32_t)size : theirs;
        if (to > mine) {
            if (s->h.wallet_add) s->h.wallet_add(s->h.user, (int32_t)(to - mine));
            s->wallet_last = to;   /* (not "earned": nothing of it goes back) */
        }
        slog(s, "[coopflags] shared wallet, together again: mine %u, the partner's %u, my wallet holds %d -> %u", mine, theirs, size, to > mine ? to : mine);
        return true;
    }
    if (type == SSHD_EV_WALLET) {
        if (len != SSHD_WALLET_SIZE || b[0] != 1) { s->rejected++; return false; }
        uint32_t serial = get32(b + 4);
        if (serial <= s->rx_wallet_serial) return true;
        s->rx_wallet_serial = serial;
        if (s->adv_have && s->adv != SSHD_ADV_SAME) return true;
        int32_t delta = (int32_t)get32(b + 8);
        if (s->have_wallet) s->wallet_last = (uint32_t)((int32_t)s->wallet_last + delta);  /* (so the game's own change that follows is not sent back) */
        if (s->h.wallet_add) s->h.wallet_add(s->h.user, delta);
        s->rx_wallet++;
        return true;
    }
    return false;
}

int sshd_flags_send_owned(SshdFlagSync *s, const uint16_t *owned, int n) {
    if (!s->enabled || !s->h.send) return 0;
    int events = 0, k = 0;
    uint8_t b[4 + 2 * SSHD_OWNED_MAX] = {1};
    for (int i = 0; i <= n; i++) {
        bool reg = false;
        if (i < n) for (int m = 0; m < s->n_mirror && !reg; m++) reg = s->mirror_items[m] == owned[i];
        if (i < n) for (int m = 0; m < s->n_rewards && !reg; m++) reg = s->rewards[m].item == owned[i];
        if (reg) put16(b + 4 + 2 * k, owned[i]), k++;
        if (k == SSHD_OWNED_MAX || (i == n && k)) {
            b[1] = (uint8_t)k, b[2] = (uint8_t)(sshd_flags_story_gated(s) && step_now(s) >= 0 ? step_now(s) + 1 : 0), b[3] = 0;
            if (s->h.send(s->h.user, SSHD_EV_OWNED, b, 4 + 2 * k)) events++;
            k = 0;
        }
    }
    return events;
}

/* ---- take over the partner's finished step */
int sshd_flags_take_over(SshdFlagSync *s) {
    if (!sshd_flags_story_gated(s) || !s->h.send) return SSHD_TAKE_OFF;
    s->step = sshd_story_step(story_my, s);
    if (s->step < 0) return SSHD_TAKE_OFF;
    if (s->partner_step < 0 || s->partner_step < s->step) return SSHD_TAKE_BEHIND;
    if (s->fight) return SSHD_TAKE_FIGHT;
    if (step_far(s, s->partner_step)) return SSHD_TAKE_FAR;
    bool items = false;
    for (int i = 0; i < s->n_mirror && !items && s->h.my_item; i++) {
        uint16_t it = s->mirror_items[i];
        items = it < 512 && bit_get(s->partner_items, it) && s->h.my_item(s->h.user, it) == 0;
    }
    if (!s->n_story_held && !items) return 0;
    if (s->h.backup && !s->h.backup(s->h.user)) return SSHD_TAKE_NO_BACKUP;
    char none[SSHD_STAGE8];
    copy_stage(none, NULL);
    bool go_on = s->boss_go_on;
    s->boss_go_on = true;   /* (the player chose to take the partner's win too) */
    int n = 0;
    /* the plain flags first, then the milestones in step order: a game saved half way through never claims a step without what goes with it */
    for (int pass = -1; pass < SSHD_STORY_MAX_STEP; pass++)
        for (unsigned id = 0; id < SSHD_STORY_IDS && s->n_story_held; id++) {
            if (!bit_get(s->hold_has, id) || sshd_story_milestone_step((uint16_t)id) != pass) continue;
            if (s->hold_tag[id] == SSHD_STEP_UNKNOWN || s->hold_tag[id] > s->partner_step) continue;   /* (from further on than the partner is now: not its state) */
            uint16_t v = s->hold_val[id];
            int mine = s->h.my_story(s->h.user, (uint16_t)id);
            story_unhold(s, (uint16_t)id);
            if (mine < 0 || mine == v || (v < mine && !bit_get(s->from_partner, id) && !sshd_story_cleared_by_story((uint16_t)id))) continue;
            apply_one(s, SSHD_FS_STORY, none, (uint16_t)id, v);
            n++;
        }
    s->boss_go_on = go_on, s->boss_held = 0;
    for (uint16_t it = 0; it < 512 && s->h.my_item; it++) if (bit_get(s->partner_items, it)) take_item(s, it);
    /* the cutscene marks of the steps I have now passed; a mark of the step still going stays held: should the partner's copy of that flag be stale (it reloaded),
     * my own scene must still be able to start */
    s->step = sshd_story_step(story_my, s);
    n += marks_release(s);
    n += sshd_flags_ahead_release(s);   /* and its stage flags that waited for my step */
    slog(s, "[coopflags] take-over: %d of the partner's flags are mine now (my step %d, the partner's %d)", n, s->step, s->partner_step);
    sshd_flags_story_update(s);
    sshd_flags_request_resync(s, 5);
    return n;
}

/* ---- safeguards */
int sshd_flags_held_count(const SshdFlagSync *s) { return s->n_held; }
int sshd_flags_held_confirm(SshdFlagSync *s) {
    int n = s->n_held;
    SshdFlagPending q[SSHD_HELDQ];
    memcpy(q, s->held, sizeof q[0] * (size_t)n);
    s->n_held = 0;
    for (int i = 0; i < n; i++) apply_one(s, q[i].set, q[i].stage, q[i].id, q[i].value);
    if (n) slog(s, "[coopflags] clear brake: %d held clears confirmed and applied", n);
    return n;
}
int sshd_flags_held_discard(SshdFlagSync *s) {
    int n = s->n_held;
    s->n_held = 0;
    if (n) slog(s, "[coopflags] clear brake: %d held clears discarded", n);
    return n;
}
void sshd_flags_connection_changed(SshdFlagSync *s, bool up) {
    /* a new connection: the partner may be a new program counting its grants from the start again (without this every grant and rupee of a partner that had
     * restarted was taken for a resend and dropped), and it sends its whole state: what was held of the old one goes */
    s->rx_serial = s->rx_wallet_serial = 0;
    if (up) memset(s->hold_has, 0, sizeof s->hold_has), s->n_story_held = s->n_mark = s->n_ahead = 0;
    sshd_flags_held_discard(s);
    s->clr_tx_n = s->clr_rx_n = 0;
    s->resync_wanted = false;
    s->step_sent = -2;       /* (say my step again) */
    if (!up) s->partner_step = -1, memset(s->partner_items, 0, sizeof s->partner_items);
    if (up) adv_send(s, true);   /* (before the story state: the transport is ordered; what the partner already said stays) */
    else s->adv = SSHD_ADV_UNKNOWN, s->adv_peer_have = s->adv_peer_ok = s->adv_my_ok = s->purse_due = false;
}
bool sshd_flags_request_resync(SshdFlagSync *s, uint8_t reason) {
    if (!s->enabled || !s->h.send) return false;
    uint8_t b[SSHD_RESYNC_SIZE] = {1, reason, 0, 0};
    if (!s->h.send(s->h.user, SSHD_EV_RESYNC, b, sizeof b)) return false;
    s->resync_tx++;
    return true;
}
bool sshd_flags_take_resync(SshdFlagSync *s) {
    bool w = s->resync_wanted;
    s->resync_wanted = false;
    return w;
}
bool sshd_flags_send_snapshot(SshdFlagSync *s, int set, const char stage_in[SSHD_STAGE8], const uint16_t *words, int nwords, int first_id, int id_limit, int *cursor, int max_events) {
    if (!s->enabled || !s->h.send || set < 0 || set >= SSHD_FS_COUNT) return true;
    char stage[SSHD_STAGE8];
    copy_stage(stage, stage_keyed(set) ? stage_in : NULL);
    int events = 0, bit = *cursor, total = nwords * 16;
    while (bit < total) {
        SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
        int n = 0, next = bit;
        for (; next < total && n < SSHD_FLAGS_PER_EVENT; next++) {
            int id = first_id + next;
            if (id_limit && id >= id_limit) { next = total; break; }
            if (!((words[next / 16] >> (next % 16)) & 1)) continue;
            if (sshd_flag_route(s, set, stage_in, (uint16_t)id) != SSHD_ROUTE_SHARED) continue;
            c[n].id = (uint16_t)id, c[n].value = 1, n++;
        }
        if (n) {
            uint8_t b[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];
            int len = sshd_flags_encode(set, stage, c, n, b);
            b[3] = SSHD_FLAGS_F_SNAPSHOT;
            sshd_flags_stamp_step(s, b);
            if (!len || !s->h.send(s->h.user, SSHD_EV_FLAGS, b, len)) { *cursor = bit; return false; }
            s->tx_flags += (uint32_t)n, events++;
        }
        bit = next;
        if (max_events && events >= max_events && bit < total) { *cursor = bit; return false; }
    }
    *cursor = total;
    return true;
}

bool sshd_flags_send_story(SshdFlagSync *s, int (*value)(void *user, uint16_t id), void *user, unsigned count, unsigned *cursor, int *sent) {
    if (!s->enabled || !s->h.send) return true;
    SshdFlagChange c[SSHD_FLAGS_PER_EVENT];
    int n = 0;
    unsigned from = *cursor;
    for (unsigned i = *cursor; i <= count; i++) {
        int v = i < count ? value(user, (uint16_t)i) : 0;
        if (v > 0 && sshd_flag_route(s, SSHD_FS_STORY, "", (uint16_t)i) == SSHD_ROUTE_SHARED) {
            if (!n) from = i;
            c[n].id = (uint16_t)i, c[n++].value = (uint16_t)v;
        }
        if (n == SSHD_FLAGS_PER_EVENT || (i == count && n)) {
            uint8_t b[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT];
            int len = sshd_flags_encode(SSHD_FS_STORY, "", c, n, b);
            if (len) sshd_flags_stamp_step(s, b);
            if (len && !s->h.send(s->h.user, SSHD_EV_FLAGS, b, len)) { *cursor = from; return false; }
            if (sent) *sent += n;
            n = 0;
        }
    }
    *cursor = count + 1;
    return true;
}
int sshd_flags_entry_diff(const uint16_t *entry, const uint16_t *now, int nwords, uint16_t ids[SSHD_ENTRY_MAX]) {
    int n = 0;
    for (int w = 0; w < nwords; w++)
        for (int b = 0; b < 16; b++) {
            if (!(((now[w] & ~entry[w]) >> b) & 1)) continue;
            if (n == SSHD_ENTRY_MAX) return 0;
            ids[n++] = (uint16_t)(w * 16 + b);
        }
    return n;
}
bool sshd_flags_inbox_put(SshdFlagInbox *q, uint16_t type, const uint8_t *data, int len) {
    if (len < 0 || len > SSHD_INBOX_DATA) return false;
    if (q->n == SSHD_INBOX) { q->lost++; return false; }
    int i = (q->head + q->n++) % SSHD_INBOX;
    q->e[i].type = type, q->e[i].len = (uint16_t)len;
    memcpy(q->e[i].data, data, (size_t)len);
    return true;
}
bool sshd_flags_inbox_take(SshdFlagInbox *q, uint16_t *type, uint8_t data[SSHD_INBOX_DATA], uint16_t *len) {
    if (!q->n) return false;
    *type = q->e[q->head].type, *len = q->e[q->head].len;
    memcpy(data, q->e[q->head].data, q->e[q->head].len);
    q->head = (q->head + 1) % SSHD_INBOX, q->n--;
    return true;
}
void sshd_flags_reset_session(SshdFlagSync *s) {
    sshd_flags_connection_changed(s, false);
    sshd_flags_story_forget(s);
    s->n_pend = s->n_keep = s->n_out = s->n_repq = 0;
    s->fight = false, s->have_wallet = false, s->step = -1;
    s->adv_have = false, s->adv_mark = 0;
}

/* ---- rule tables (text) */
static const char *skip_ws(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static bool num(const char **p, unsigned long *v) {
    *p = skip_ws(*p);
    char *end;
    if (**p < '0' || **p > '9') return false;
    *v = strtoul(*p, &end, 0);
    if (end == *p) return false;
    *p = end;
    return true;
}
int sshd_flags_load_table(SshdFlagSync *s, const char *kind, const char *text, int *bad) {
    int k = !strcmp(kind, "rewards") ? 0 : !strcmp(kind, "pickups") ? 1 : !strcmp(kind, "personal") ? 2 : !strcmp(kind, "mirror") ? 3 : -1;
    if (k < 0) return -1;
    int added = 0, nbad = 0;
    for (const char *p = text; *p;) {
        const char *eol = p;
        while (*eol && *eol != '\n') eol++;
        char line[160];
        size_t n = (size_t)(eol - p);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n), line[n] = 0;
        p = *eol ? eol + 1 : eol;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        const char *q = skip_ws(line);
        if (!*q || *q == '\r' || *q == '\n') continue;
        unsigned long a = 0, b = 0, c = 1;
        bool ok = false;
        if (k == 1) {
            char st[SSHD_STAGE8] = {0};
            int i = 0;
            while (*q && *q != ' ' && *q != '\t' && i < SSHD_STAGE8 - 1) st[i++] = *q++;
            if (i && num(&q, &a) && a < 192) ok = sshd_flags_add_pickup(s, st, (uint16_t)a);
        } else if (num(&q, &a) && a < 0x10000) {
            if (k == 0) ok = num(&q, &b) && b < 0x10000 && (num(&q, &c) || true) && c > 0 && c < 0x10000 && sshd_flags_add_reward(s, (uint16_t)a, (uint16_t)b, (uint16_t)c);
            else if (k == 2) ok = sshd_flags_add_personal_story(s, (uint16_t)a);
            else ok = sshd_flags_add_mirror_item(s, (uint16_t)a);
        }
        if (ok) added++; else nbad++;
    }
    if (bad) *bad = nbad;
    return added;
}

/* ---- the save */
const SshdSaveRegion sshd_save_regions[] = {
    {0x08e4, 0x0100, SSHD_FS_STORY, true, "story flags"},
    {0x09e4, 0x0080, SSHD_FS_ITEM, false, "item flags"},
    {0x0a64, 0x0160, SSHD_FS_DUNGEON, true, "dungeon flags"},
    {0x1a64, 0x01a0, SSHD_FS_SCENE, true, "scene flags"},
    {0x2a64, 0x0500, SSHD_FS_TBOX, false, "chest flags (0x40 bytes read by the game, the rest up to 0x2f64 is padding in the decomp: kept per player)"},
    {0x32f4, 0x2000, SSHD_FS_ENEMY, true, "enemy flags"},
};
const int sshd_save_region_count = (int)(sizeof sshd_save_regions / sizeof sshd_save_regions[0]);

void sshd_save_overlay_world(uint8_t *dst, const uint8_t *src) {
    for (int i = 0; i < sshd_save_region_count; i++)
        if (sshd_save_regions[i].world) memcpy(dst + sshd_save_regions[i].off, src + sshd_save_regions[i].off, sshd_save_regions[i].size);
}
