/* sshd_enemy.c - the pure part of co-op enemy sharing (see sshd_enemy.h and sshd/docs/coop-enemies.md). */
#include "sshd_enemy.h"

#include <math.h>
#include <string.h>

static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static void pf(uint8_t *p, float f) { uint32_t u; memcpy(&u, &f, 4); p32(p, u); }
static float gf(const uint8_t *p) { uint32_t u = g32(p); float f; memcpy(&f, &u, 4); return f; }

static uint32_t fnv(uint32_t h, const void *d, int n) {
    const uint8_t *b = d;
    for (int i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

uint32_t sshd_enemy_key(uint16_t profile, int8_t room, uint16_t objid, uint32_t params2, const float spawn[3]) {
    uint32_t h = 2166136261u;
    uint8_t b[2];
    p16(b, profile), h = fnv(h, b, 2);
    h = fnv(h, &room, 1);
    p16(b, objid), h = fnv(h, b, 2);
    uint8_t q[4];
    p32(q, params2), h = fnv(h, q, 4);
    for (int i = 0; i < 3; i++) {  /* spawn position on a 64-unit grid: the same floats on both devices, so the same cell; a code-made enemy has nothing else to be known by */
        float f = isfinite(spawn[i]) && fabsf(spawn[i]) < 1.0e7f ? spawn[i] : 0.0f;
        int32_t cell = (int32_t)floorf(f / 64.0f);
        p32(q, (uint32_t)cell), h = fnv(h, q, 4);
    }
    return h ? h : 1;  /* 0 means "no key" to the callers */
}

uint32_t sshd_enemy_soft_key(uint16_t profile, int8_t room, const float spawn[3]) {
    uint32_t h = ~sshd_enemy_key(profile, room, 0, 0, spawn);
    return h ? h : 1;
}

void sshd_enemy_wire_keys(const uint32_t *exact, const uint32_t *soft, const bool *living, uint32_t *wire, int n, bool layers_differ) {
    for (int i = 0; i < n; i++) {
        if (!living[i]) continue;
        int same = 0;
        for (int k = 0; layers_differ && soft[i] && k < n; k++) same += living[k] && soft[k] == soft[i];
        wire[i] = same == 1 ? soft[i] : exact[i];
    }
}

int sshd_enemy_find(uint32_t key, const uint32_t *exact, const uint32_t *wire, const bool *living, const bool *usable, int n) {
    if (!key) return -1;
    for (int pass = 0; pass < 4; pass++) {
        const uint32_t *k = pass < 2 ? exact : wire;
        for (int i = 0; i < n; i++)
            if (k[i] == key && usable[i] && (living[i] || (pass & 1))) return i;
    }
    return -1;
}

uint16_t sshd_enemy_stage_hash(const char *stage) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 8 && stage[i]; i++) h = (h ^ (uint8_t)stage[i]) * 16777619u;
    return (uint16_t)(h ^ (h >> 16));
}

SshdEnemyOwn sshd_enemy_own_initial(void) { SshdEnemyOwn o = {0, 0, SSHD_OWN_INIT}; return o; }

bool sshd_enemy_own_apply(SshdEnemyOwn *cur, const SshdEnemyOwn *m) {
    if (m->owner > 1 || m->reason > SSHD_OWN_HIT) return false;
    int8_t d = (int8_t)(uint8_t)(m->epoch - cur->epoch);
    bool take = d > 0;
    if (d == 0) {
        if (m->reason != cur->reason) take = m->reason > cur->reason;
        else take = m->owner < cur->owner;  /* the host wins a tie */
    }
    if (!take) return false;
    bool changed = cur->owner != m->owner || cur->epoch != m->epoch || cur->reason != m->reason;
    *cur = *m;
    return changed;
}

SshdEnemyOwn sshd_enemy_own_next(const SshdEnemyOwn *cur, uint8_t new_owner, uint8_t reason) {
    SshdEnemyOwn o = {new_owner, (uint8_t)(cur->epoch + 1), reason};
    return o;
}

bool sshd_enemy_should_handover(float d2_mine, float d2_partner, uint32_t ms_since_change, bool busy) {
    if (busy || ms_since_change < SSHD_HANDOVER_DWELL_MS) return false;
    if (!(d2_mine >= 0) || !(d2_partner >= 0)) return false;
    float dm = sqrtf(d2_mine), dp = sqrtf(d2_partner);
    if (dp > SSHD_HANDOVER_RANGE) return false;
    return dp + SSHD_HANDOVER_MARGIN < dm;
}

void sshd_enemy_own_encode(const SshdEnemyOwnMsg *m, uint8_t o[SSHD_ENEMY_OWN_SIZE]) {
    p16(o, m->stage), p32(o + 2, m->key), o[6] = m->own.epoch, o[7] = m->own.owner, o[8] = m->own.reason;
}
bool sshd_enemy_own_decode(const uint8_t *in, int len, SshdEnemyOwnMsg *m) {
    if (len != SSHD_ENEMY_OWN_SIZE) return false;
    m->stage = g16(in), m->key = g32(in + 2), m->own.epoch = in[6], m->own.owner = in[7], m->own.reason = in[8];
    return m->key != 0 && m->own.owner <= 1 && m->own.reason <= SSHD_OWN_HIT;
}
void sshd_enemy_hit_encode(const SshdEnemyHit *m, uint8_t o[SSHD_ENEMY_HIT_SIZE]) {
    p16(o, m->stage), p32(o + 2, m->key), o[6] = m->epoch, p16(o + 7, m->hp_after), p16(o + 9, m->damage), p16(o + 11, (uint16_t)m->yaw), o[13] = m->flags;
}
bool sshd_enemy_hit_decode(const uint8_t *in, int len, SshdEnemyHit *m) {
    if (len != SSHD_ENEMY_HIT_SIZE) return false;
    m->stage = g16(in), m->key = g32(in + 2), m->epoch = in[6], m->hp_after = g16(in + 7), m->damage = g16(in + 9), m->yaw = (int16_t)g16(in + 11), m->flags = in[13];
    return m->key != 0 && m->hp_after <= SSHD_ENEMY_HP_MAX;
}
void sshd_enemy_dead_encode(const SshdEnemyDead *m, uint8_t o[SSHD_ENEMY_DEAD_SIZE]) { p16(o, m->stage), p32(o + 2, m->key), o[6] = m->epoch; }
bool sshd_enemy_dead_decode(const uint8_t *in, int len, SshdEnemyDead *m) {
    if (len != SSHD_ENEMY_DEAD_SIZE) return false;
    m->stage = g16(in), m->key = g32(in + 2), m->epoch = in[6];
    return m->key != 0;
}

void sshd_enemy_drop_encode(const SshdEnemyDrop *m, uint8_t o[SSHD_ENEMY_DROP_SIZE]) {
    p16(o, m->stage), p32(o + 2, m->key), p32(o + 6, m->params1), p32(o + 10, m->params2);
    for (int k = 0; k < 3; k++) pf(o + 14 + 4 * k, m->pos[k]);
}
bool sshd_enemy_drop_decode(const uint8_t *in, int len, SshdEnemyDrop *m) {
    if (len != SSHD_ENEMY_DROP_SIZE) return false;
    m->stage = g16(in), m->key = g32(in + 2), m->params1 = g32(in + 6), m->params2 = g32(in + 10);
    for (int k = 0; k < 3; k++) {
        m->pos[k] = gf(in + 14 + 4 * k);
        if (!isfinite(m->pos[k]) || fabsf(m->pos[k]) > 1.0e7f) return false;
    }
    return m->key != 0;
}

int sshd_enemy_snap_encode(const SshdEnemySnap *s, uint8_t *out, int cap) {
    if (s->n < 1 || s->n > SSHD_ENEMY_SNAP_MAX) return 0;
    int need = SSHD_ENEMY_SNAP_HEAD + s->n * SSHD_ENEMY_SNAP_ENTRY;
    if (cap < need) return 0;
    out[0] = SSHD_AUX_ENEMY, p16(out + 1, s->stage), p16(out + 3, s->seq), out[5] = (uint8_t)s->n;
    uint8_t *w = out + SSHD_ENEMY_SNAP_HEAD;
    for (int i = 0; i < s->n; i++, w += SSHD_ENEMY_SNAP_ENTRY) {
        const SshdEnemySnapEntry *e = &s->e[i];
        p32(w, e->key), w[4] = e->epoch, w[5] = e->flags, p16(w + 6, e->hp);
        for (int k = 0; k < 3; k++) pf(w + 8 + 4 * k, e->pos[k]);
        for (int k = 0; k < 3; k++) p16(w + 20 + 2 * k, (uint16_t)e->rot[k]);
        p16(w + 26, e->state);
    }
    return need;
}

bool sshd_enemy_snap_decode(const uint8_t *in, int len, SshdEnemySnap *s) {
    if (len < SSHD_ENEMY_SNAP_HEAD || in[0] != SSHD_AUX_ENEMY) return false;
    int n = in[5];
    if (n < 1 || n > SSHD_ENEMY_SNAP_MAX || len != SSHD_ENEMY_SNAP_HEAD + n * SSHD_ENEMY_SNAP_ENTRY) return false;
    s->stage = g16(in + 1), s->seq = g16(in + 3), s->n = 0;
    const uint8_t *r = in + SSHD_ENEMY_SNAP_HEAD;
    for (int i = 0; i < n; i++, r += SSHD_ENEMY_SNAP_ENTRY) {
        SshdEnemySnapEntry e;
        e.key = g32(r), e.epoch = r[4], e.flags = r[5], e.hp = g16(r + 6);
        bool ok = e.key != 0 && e.hp <= SSHD_ENEMY_HP_MAX;
        for (int k = 0; k < 3; k++) {
            e.pos[k] = gf(r + 8 + 4 * k);
            if (!isfinite(e.pos[k]) || fabsf(e.pos[k]) > 1.0e7f) ok = false;
            e.rot[k] = (int16_t)g16(r + 20 + 2 * k);
        }
        e.state = g16(r + 26);
        if (ok) s->e[s->n++] = e;
    }
    return true;
}

uint16_t sshd_enemy_state_hash(const char *name) {
    uint32_t h = 2166136261u;
    for (; name && *name; name++) h = (h ^ (uint8_t)*name) * 16777619u;
    uint16_t v = (uint16_t)(h ^ (h >> 16));
    return v ? v : 1;
}

void sshd_enemy_lerp(const SshdEnemySnapEntry *a, const SshdEnemySnapEntry *b, float t, float pos[3], int16_t rot[3]) {
    if (!(t > 0)) t = 0;
    if (t > 1) t = 1;
    float d2 = 0;
    for (int k = 0; k < 3; k++) d2 += (b->pos[k] - a->pos[k]) * (b->pos[k] - a->pos[k]);
    if (d2 > SSHD_ENEMY_TELEPORT * SSHD_ENEMY_TELEPORT) t = 1;
    for (int k = 0; k < 3; k++) pos[k] = a->pos[k] + (b->pos[k] - a->pos[k]) * t;
    for (int k = 0; k < 3; k++) {
        int16_t d = (int16_t)(uint16_t)((uint16_t)b->rot[k] - (uint16_t)a->rot[k]);  /* the short way round */
        rot[k] = (int16_t)(a->rot[k] + (int)lroundf((float)d * t));
    }
}
