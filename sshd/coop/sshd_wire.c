/* sshd_wire.c - see sshd_wire.h. */
#include "sshd_wire.h"

#include <math.h>
#include <string.h>

#define PI_F 3.14159265358979323846f

float sshd_angle_to_rad(int16_t a) { return (float)a * (PI_F / 32768.0f); }
int16_t sshd_rad_to_angle(float r) {
    double t = fmod((double)r / (double)PI_F * 32768.0, 65536.0);
    long v = lround(t);
    v = ((v % 65536) + 65536) % 65536;
    return (int16_t)(v >= 32768 ? v - 65536 : v);
}

static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void pf(uint8_t *p, float f) { uint32_t u; memcpy(&u, &f, 4); p32(p, u); }
static float gf(const uint8_t *p) { uint32_t u = g32(p); float f; memcpy(&f, &u, 4); return f; }

void sshd_wire_encode(const SshdPlayerState *s, uint8_t o[SSHD_WIRE_SIZE]) {
    memset(o, 0, SSHD_WIRE_SIZE);
    o[0] = SSHD_WIRE_VERSION, o[1] = s->role, o[2] = s->flags, o[3] = s->sword_state;
    p32(o + 4, s->frame);
    memcpy(o + 8, s->stage, SSHD_STAGE_LEN);
    o[8 + SSHD_STAGE_LEN - 1] = 0;
    o[16] = (uint8_t)s->room, o[17] = (uint8_t)s->layer;
    for (int i = 0; i < 3; i++) pf(o + 20 + 4 * i, s->pos[i]), pf(o + 40 + 4 * i, s->vel[i]), pf(o + 64 + 4 * i, s->bird_pos[i]);
    p16(o + 32, (uint16_t)s->angle_y);
    pf(o + 36, s->yaw);
    p16(o + 52, s->anim_id), p16(o + 54, s->anim_frame), p16(o + 56, s->held_item);
    p16(o + 58, s->health), p16(o + 60, s->max_health);
    p16(o + 76, (uint16_t)s->bird_yaw), p16(o + 78, (uint16_t)s->bird_pitch), p16(o + 80, (uint16_t)s->bird_roll);
    o[82] = s->bird_flags, o[83] = s->sword_progress, o[84] = s->stamina;
}

static bool fin(float f, float lim) { return isfinite(f) && fabsf(f) <= lim; }

float sshd_vel_clamp(float v) {
    if (v != v) return 0.0f;   /* NaN */
    return v > SSHD_VEL_MAX ? SSHD_VEL_MAX : v < -SSHD_VEL_MAX ? -SSHD_VEL_MAX : v;
}

/* Structure (size, version, role, stage text) is checked hard: without it the message is not ours. Every numeric field is sanitised instead of failing
 * the whole state (a warp, a Loftwing dive or one corrupt float must not hide the partner's stage / health / facing): see SSHD_SAN_*. */
bool sshd_wire_decode(const uint8_t *in, int len, SshdPlayerState *s) {
    if (len != SSHD_WIRE_SIZE || in[0] != SSHD_WIRE_VERSION) return false;
    if (in[1] >= SSHD_ROLE_COUNT) return false;
    memset(s, 0, sizeof *s);
    s->role = in[1], s->flags = in[2], s->sword_state = in[3], s->frame = g32(in + 4);
    memcpy(s->stage, in + 8, SSHD_STAGE_LEN);
    int i = 0;
    while (i < SSHD_STAGE_LEN && s->stage[i]) {
        if ((unsigned char)s->stage[i] < 0x21 || (unsigned char)s->stage[i] > 0x7e) return false;
        i++;
    }
    if (i == SSHD_STAGE_LEN) return false;                      /* not NUL terminated */
    for (int k = i; k < SSHD_STAGE_LEN; k++) if (s->stage[k]) return false;
    if (s->flags & ~SSHD_PF_ALL) s->flags &= SSHD_PF_ALL, s->sanitized |= SSHD_SAN_ENUM;
    if (s->sword_state >= SSHD_SWORD_COUNT) s->sword_state = SSHD_SWORD_NONE, s->sanitized |= SSHD_SAN_ENUM;
    s->room = (int8_t)in[16], s->layer = (int8_t)in[17];
    for (int k = 0; k < 3; k++) {
        s->pos[k] = gf(in + 20 + 4 * k), s->vel[k] = gf(in + 40 + 4 * k), s->bird_pos[k] = gf(in + 64 + 4 * k);
        if (!fin(s->vel[k], SSHD_VEL_MAX)) s->vel[k] = sshd_vel_clamp(s->vel[k]), s->sanitized |= SSHD_SAN_VEL;
    }
    if (!fin(s->pos[0], SSHD_POS_MAX) || !fin(s->pos[1], SSHD_POS_MAX) || !fin(s->pos[2], SSHD_POS_MAX))
        memset(s->pos, 0, sizeof s->pos), s->sanitized |= SSHD_SAN_POS;
    if (!fin(s->bird_pos[0], SSHD_POS_MAX) || !fin(s->bird_pos[1], SSHD_POS_MAX) || !fin(s->bird_pos[2], SSHD_POS_MAX))
        memset(s->bird_pos, 0, sizeof s->bird_pos), s->sanitized |= SSHD_SAN_BIRD;
    s->angle_y = (int16_t)g16(in + 32);
    s->yaw = gf(in + 36);
    if (!fin(s->yaw, 4.0f)) s->yaw = sshd_angle_to_rad(s->angle_y), s->sanitized |= SSHD_SAN_YAW;
    s->anim_id = g16(in + 52), s->anim_frame = g16(in + 54), s->held_item = g16(in + 56);
    s->health = g16(in + 58), s->max_health = g16(in + 60);
    if (s->max_health > 400) s->max_health = 400, s->sanitized |= SSHD_SAN_HEALTH;
    if (s->health > s->max_health) s->health = s->max_health, s->sanitized |= SSHD_SAN_HEALTH;
    s->bird_yaw = (int16_t)g16(in + 76), s->bird_pitch = (int16_t)g16(in + 78), s->bird_roll = (int16_t)g16(in + 80);
    s->bird_flags = in[82], s->sword_progress = in[83], s->stamina = in[84];
    if (s->bird_flags & ~SSHD_BIRD_ALL) s->bird_flags &= SSHD_BIRD_ALL, s->sanitized |= SSHD_SAN_ENUM;
    if (s->stamina > 100) s->stamina = 100, s->sanitized |= SSHD_SAN_ENUM;
    return true;
}

void sshd_world_encode(const SshdWorldId *w, uint8_t o[SSHD_WORLD_SIZE]) {
    memset(o, 0, SSHD_WORLD_SIZE);
    memcpy(o, w->stage, SSHD_STAGE_LEN);
    o[SSHD_STAGE_LEN - 1] = 0;
    o[8] = (uint8_t)w->room, o[9] = (uint8_t)w->layer, o[11] = 1;
}
bool sshd_world_decode(const uint8_t *in, int len, SshdWorldId *w) {
    if (len != SSHD_WORLD_SIZE || in[11] != 1 || in[10]) return false;
    memset(w, 0, sizeof *w);
    memcpy(w->stage, in, SSHD_STAGE_LEN);
    int i = 0;
    while (i < SSHD_STAGE_LEN && w->stage[i]) {
        if ((unsigned char)w->stage[i] < 0x21 || (unsigned char)w->stage[i] > 0x7e) return false;
        i++;
    }
    if (i == SSHD_STAGE_LEN) return false;
    for (int k = i; k < SSHD_STAGE_LEN; k++) if (w->stage[k]) return false;
    w->room = (int8_t)in[8], w->layer = (int8_t)in[9];
    return true;
}
bool sshd_world_same(const SshdWorldId *a, const SshdWorldId *b) { return !strncmp(a->stage, b->stage, SSHD_STAGE_LEN) && a->room == b->room; }
