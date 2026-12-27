/* sshd_together.c - see sshd_together.h */
#include "sshd_together.h"

#include <string.h>

static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }

int sshd_tog_stage_kind(const char *stage) {
    if (!stage || !stage[0]) return SSHD_STAGE_OTHER;  // ("": stage[1] would be past its end)
    bool digit = stage[1] >= '0' && stage[1] <= '9';
    if (stage[0] == 'S' && digit) return SSHD_STAGE_REALM;
    if (stage[0] == 'B' && digit) return SSHD_STAGE_BOSS;
    return SSHD_STAGE_OTHER;
}
uint8_t sshd_tog_effective(uint8_t mine, uint8_t theirs) { return (uint8_t)(mine & theirs & 7); }

void sshd_tog_hello_encode(const SshdTogHello *m, uint8_t o[SSHD_TOG_HELLO_SIZE]) { o[0] = 1, o[1] = m->modes, o[2] = o[3] = 0; }
bool sshd_tog_hello_decode(const uint8_t *in, int len, SshdTogHello *m) {
    if (len < SSHD_TOG_HELLO_SIZE || in[0] != 1) return false;
    m->modes = in[1] & 7;
    return true;
}
void sshd_tog_realm_encode(const SshdTogRealm *m, uint8_t o[SSHD_TOG_REALM_SIZE]) {
    o[0] = 1, o[1] = m->op, p16(o + 2, m->stage), p32(o + 4, m->key), o[8] = m->n, o[9] = 0;
}
bool sshd_tog_realm_decode(const uint8_t *in, int len, SshdTogRealm *m) {
    if (len < SSHD_TOG_REALM_SIZE || in[0] != 1 || in[1] < SSHD_REALM_TEAR || in[1] > SSHD_REALM_LEFT) return false;
    m->op = in[1], m->stage = g16(in + 2), m->key = g32(in + 4), m->n = in[8];
    return true;
}
void sshd_tog_boss_encode(const SshdTogBoss *m, uint8_t o[SSHD_TOG_BOSS_SIZE]) {
    o[0] = 1, o[1] = m->op, p16(o + 2, m->stage), p32(o + 4, m->key), p16(o + 8, m->hp), o[10] = m->epoch, o[11] = 0;
}
bool sshd_tog_boss_decode(const uint8_t *in, int len, SshdTogBoss *m) {
    if (len < SSHD_TOG_BOSS_SIZE || in[0] != 1 || in[1] < SSHD_BOSS_HP || in[1] > SSHD_BOSS_SYNC) return false;
    m->op = in[1], m->stage = g16(in + 2), m->key = g32(in + 4), m->hp = g16(in + 8), m->epoch = in[10];
    return true;
}

void sshd_tears_clear(SshdTearSet *s) { memset(s, 0, sizeof *s); }
int sshd_tears_add(SshdTearSet *s, uint32_t key, bool mine) {
    for (int i = 0; i < s->n; i++)
        if (s->key[i] == key) return 0;
    if (s->n >= SSHD_TEARS_MAX) return -1;
    s->key[s->n] = key, s->mine[s->n] = mine, s->n++;
    return 1;
}
bool sshd_tears_has(const SshdTearSet *s, uint32_t key) {
    for (int i = 0; i < s->n; i++)
        if (s->key[i] == key) return true;
    return false;
}
int sshd_tears_total(const SshdTearSet *s) { return s->n; }

bool sshd_boss_hp_plausible(uint16_t hp) { return hp > 0 && hp <= 0x400; }
bool sshd_boss_local_update(SshdBossLocal *b, uint16_t hp, uint8_t *epoch_out) {
    if (!b->have) {  /* the first reading is the baseline: nothing to say yet */
        b->have = true, b->last_hp = b->max_hp = hp;
        *epoch_out = b->epoch;
        return false;
    }
    bool send = false;
    if (hp >= b->last_hp + SSHD_BOSS_HEAL_JUMP && b->last_hp * 2 <= b->max_hp && hp * 4 >= b->max_hp * 3) b->epoch++, send = true;    /* refilled: the next phase */
    else if (hp < b->last_hp) send = true;                                  /* a hit */
    b->last_hp = hp;
    if (hp > b->max_hp) b->max_hp = hp;
    *epoch_out = b->epoch;
    return send;
}
uint16_t sshd_boss_apply_remote(const SshdBossLocal *b, uint16_t my_hp, uint16_t remote_hp, uint8_t remote_epoch) {
    if (!b->have || my_hp == 0 || remote_epoch != b->epoch) return my_hp;
    if (remote_hp >= my_hp) return my_hp;
    return remote_hp < SSHD_BOSS_FLOOR ? SSHD_BOSS_FLOOR : remote_hp;
}
