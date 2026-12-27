/* sshd_wire round trips and hostile input. No network. */
#include "../coop/sshd_wire.h"
#include "../coop/sshd_radar.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static SshdPlayerState sample(void) {
    SshdPlayerState s;
    memset(&s, 0, sizeof s);
    s.role = SSHD_ROLE_ZELDA, s.flags = SSHD_PF_ON_GROUND | SSHD_PF_SWORD_DRAWN | SSHD_PF_VR, s.sword_state = SSHD_SWORD_VERTICAL, s.sword_progress = 200;
    s.frame = 0xfffffff0u;
    strcpy(s.stage, "F000");
    s.room = 3, s.layer = -1;
    s.pos[0] = 1234.5f, s.pos[1] = -20.25f, s.pos[2] = 99999.0f;
    s.angle_y = -12345, s.yaw = sshd_angle_to_rad(-12345);
    s.vel[0] = 1.5f, s.vel[1] = -9.8f, s.vel[2] = 0.0f;
    s.anim_id = 0x1234, s.anim_frame = 65535, s.held_item = 17;
    s.health = 24, s.max_health = 24;
    s.bird_pos[0] = -5000.0f, s.bird_pos[1] = 3000.0f, s.bird_pos[2] = 12.0f;
    s.bird_yaw = 32767, s.bird_pitch = -32768, s.bird_roll = 1;
    s.bird_flags = SSHD_BIRD_DIVING | SSHD_BIRD_BOOST, s.stamina = 100;
    return s;
}

int main(void) {
    CHECK(SSHD_WIRE_SIZE == 96);
    SshdPlayerState a = sample(), b;
    uint8_t w[SSHD_WIRE_SIZE], w2[SSHD_WIRE_SIZE];
    sshd_wire_encode(&a, w);
    CHECK(w[0] == SSHD_WIRE_VERSION && w[1] == 1);
    CHECK(sshd_wire_decode(w, SSHD_WIRE_SIZE, &b));
    CHECK(!memcmp(&a, &b, sizeof a));   /* every field survives, bit for bit */
    sshd_wire_encode(&b, w2);
    CHECK(!memcmp(w, w2, sizeof w));
    /* little endian layout is fixed: spot checks of the documented offsets */
    CHECK(w[4] == 0xf0 && w[5] == 0xff && w[6] == 0xff && w[7] == 0xff);
    CHECK(!memcmp(w + 8, "F000\0\0\0\0", 8) && w[16] == 3 && w[17] == 0xff);
    CHECK(w[32] == (uint8_t)(-12345 & 0xff) && w[33] == (uint8_t)((-12345 >> 8) & 0xff));
    CHECK(w[52] == 0x34 && w[53] == 0x12 && w[54] == 0xff && w[55] == 0xff && w[82] == 5 && w[83] == 200 && w[84] == 100);
    for (int i = 85; i < 96; i++) CHECK(w[i] == 0);
    /* a Link on foot: no bird, empty stage is legal */
    SshdPlayerState c;
    memset(&c, 0, sizeof c);
    c.max_health = 12, c.health = 3;
    sshd_wire_encode(&c, w);
    CHECK(sshd_wire_decode(w, SSHD_WIRE_SIZE, &b) && !memcmp(&c, &b, sizeof c) && b.role == SSHD_ROLE_LINK);
    /* 1000 pseudo random valid states */
    uint32_t r = 12345;
#define RND() (r = r * 1664525u + 1013904223u, r >> 8)
    for (int i = 0; i < 1000; i++) {
        SshdPlayerState s;
        memset(&s, 0, sizeof s);
        s.role = (uint8_t)(RND() & 1), s.flags = (uint8_t)(RND() & SSHD_PF_ALL), s.sword_state = (uint8_t)(RND() % SSHD_SWORD_COUNT), s.sword_progress = (uint8_t)RND();
        s.frame = (uint32_t)RND();
        snprintf(s.stage, sizeof s.stage, "D%03u", (unsigned)(RND() % 400));
        s.room = (int8_t)RND(), s.layer = (int8_t)RND();
        for (int k = 0; k < 3; k++) {
            s.pos[k] = (float)((int)(RND() % 2000000) - 1000000) / 8.0f, s.vel[k] = (float)((int)(RND() % 2000) - 1000) / 16.0f;
            s.bird_pos[k] = (float)((int)(RND() % 2000000) - 1000000) / 8.0f;
        }
        s.angle_y = (int16_t)RND(), s.yaw = sshd_angle_to_rad(s.angle_y);
        s.anim_id = (uint16_t)RND(), s.anim_frame = (uint16_t)RND(), s.held_item = (uint16_t)RND();
        s.max_health = (uint16_t)(RND() % 400), s.health = s.max_health ? (uint16_t)(RND() % (s.max_health + 1)) : 0;
        s.bird_yaw = (int16_t)RND(), s.bird_pitch = (int16_t)RND(), s.bird_roll = (int16_t)RND();
        s.bird_flags = (uint8_t)(RND() & SSHD_BIRD_ALL), s.stamina = (uint8_t)(RND() % 101);
        sshd_wire_encode(&s, w);
        CHECK(sshd_wire_decode(w, SSHD_WIRE_SIZE, &b) && !memcmp(&s, &b, sizeof s));
    }
    /* angles */
    CHECK(sshd_rad_to_angle(sshd_angle_to_rad(0x4000)) == 0x4000 && sshd_rad_to_angle(0.0f) == 0);
    CHECK(fabsf(sshd_angle_to_rad(0x4000) - 1.5707963f) < 1e-5f);
    CHECK(sshd_rad_to_angle(3.14159265f) == -32768 || sshd_rad_to_angle(3.14159265f) == 32767);
    for (int i = -32768; i < 32768; i += 7) CHECK(sshd_rad_to_angle(sshd_angle_to_rad((int16_t)i)) == i);
    /* hostile input */
    a = sample();
    sshd_wire_encode(&a, w);
    CHECK(!sshd_wire_decode(w, SSHD_WIRE_SIZE - 1, &b) && !sshd_wire_decode(w, SSHD_WIRE_SIZE + 1, &b) && !sshd_wire_decode(w, 0, &b));
    memcpy(w2, w, sizeof w), w2[0] = 2;
    CHECK(!sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b));           /* another version */
    memcpy(w2, w, sizeof w), w2[1] = 2;
    CHECK(!sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b));           /* role */
    memcpy(w2, w, sizeof w), w2[2] = 0x80;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && !(b.flags & 0x80) && (b.sanitized & SSHD_SAN_ENUM) && !strcmp(b.stage, "F000"));  /* unknown flag: repaired */
    memcpy(w2, w, sizeof w), w2[3] = SSHD_SWORD_COUNT;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && b.sword_state == SSHD_SWORD_NONE && (b.sanitized & SSHD_SAN_ENUM));   /* sword state */
    memcpy(w2, w, sizeof w), w2[8] = 0x07;
    CHECK(!sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b));           /* control character in the stage */
    memcpy(w2, w, sizeof w), memset(w2 + 8, 'A', 8);
    CHECK(!sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b));           /* stage not NUL terminated */
    memcpy(w2, w, sizeof w), w2[10] = 0, w2[11] = 'x';
    CHECK(!sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b));           /* junk after the NUL */
    for (int off = 20; off < 32; off += 4) {                    /* NaN / inf position: state kept, position zeroed + flagged */
        memcpy(w2, w, sizeof w), w2[off] = 0, w2[off + 1] = 0, w2[off + 2] = 0xc0, w2[off + 3] = 0x7f;
        CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && (b.sanitized & SSHD_SAN_POS) && b.pos[0] == 0 && b.pos[2] == 0 && b.health == 24 && !strcmp(b.stage, "F000"));
        memcpy(w2, w, sizeof w), w2[off] = 0, w2[off + 1] = 0, w2[off + 2] = 0x80, w2[off + 3] = 0x7f;
        CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && (b.sanitized & SSHD_SAN_POS));
    }
    {   /* velocity extremes: the sender's own clamp and the decoder agree, nothing is dropped */
        SshdPlayerState v = sample();
        float ext[] = {0.0f, 15000.0f, -15000.0f, SSHD_VEL_MAX, -SSHD_VEL_MAX, 1e5f, -1e9f, 3.4e38f, INFINITY, -INFINITY, NAN};
        for (unsigned e = 0; e < sizeof ext / sizeof *ext; e++) {
            v.vel[0] = ext[e], v.vel[1] = -ext[e], v.vel[2] = sshd_vel_clamp(ext[e]);
            sshd_wire_encode(&v, w2);
            CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && !strcmp(b.stage, "F000") && b.health == 24 && b.pos[0] == v.pos[0]);
            for (int k = 0; k < 3; k++) CHECK(isfinite(b.vel[k]) && fabsf(b.vel[k]) <= SSHD_VEL_MAX);
            CHECK(b.vel[2] == sshd_vel_clamp(ext[e]) && !(b.sanitized & ~SSHD_SAN_VEL));
            if (isfinite(ext[e]) && fabsf(ext[e]) <= SSHD_VEL_MAX) CHECK(b.sanitized == 0 && b.vel[0] == ext[e]);   /* in range: bit for bit */
        }
        CHECK(sshd_vel_clamp(NAN) == 0.0f && sshd_vel_clamp(1e30f) == SSHD_VEL_MAX && sshd_vel_clamp(-INFINITY) == -SSHD_VEL_MAX);
        v = sample();
        v.pos[1] = 5e7f, v.bird_pos[0] = NAN;                   /* a warp-size position and a bad Loftwing position: both zeroed, the rest stays */
        sshd_wire_encode(&v, w2);
        CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && (b.sanitized & SSHD_SAN_POS) && (b.sanitized & SSHD_SAN_BIRD) && b.angle_y == v.angle_y);
    }
    memcpy(w2, w, sizeof w), w2[39] = 0x7f, w2[38] = 0x80, w2[37] = w2[36] = 0;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && (b.sanitized & SSHD_SAN_YAW) && fabsf(b.yaw - sshd_angle_to_rad(b.angle_y)) < 1e-6f);   /* yaw inf */
    memcpy(w2, w, sizeof w), w2[58] = 25, w2[59] = 0;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && b.health == 24 && b.max_health == 24 && (b.sanitized & SSHD_SAN_HEALTH));   /* health above max (24) */
    memcpy(w2, w, sizeof w), w2[82] = 0x80;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && !(b.bird_flags & 0x80));   /* bird flag */
    memcpy(w2, w, sizeof w), w2[84] = 101;
    CHECK(sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b) && b.stamina == 100);   /* stamina */
    for (int i = 0; i < 96; i++) { memcpy(w2, w, sizeof w); w2[i] ^= 0xff; (void)sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b); }   /* no crash */
    for (int i = 0; i < 20000; i++) { for (int k = 0; k < 96; k++) w2[k] = (uint8_t)RND(); w2[0] = 1; (void)sshd_wire_decode(w2, SSHD_WIRE_SIZE, &b); }

    /* radar: forward = (sin yaw, cos yaw); right-handed, Y up, so facing +Z the right hand is -X */
    {
        float o[3] = {0, 0, 0}, p1[3] = {0, 5, 100}, p2[3] = {-100, 0, 0}, p3[3] = {0, 0, -100}, p4[3] = {300, 0, 400}, q[3] = {1000, 0, 2000}, q2[3] = {1000, 0, 2300};
        float r, f, d;
        sshd_radar_rel(o, 0.0f, p1, &r, &f, &d);
        CHECK(fabsf(r) < 1e-3f && fabsf(f - 100) < 1e-3f && fabsf(d - 100) < 1e-3f);
        sshd_radar_rel(o, 0.0f, p2, &r, &f, &d);
        CHECK(fabsf(r - 100) < 1e-3f && fabsf(f) < 1e-3f);
        sshd_radar_rel(o, 1.5707963f, p3, &r, &f, &d);                 /* facing +X: -Z is on the left */
        CHECK(fabsf(r + 100) < 1e-2f && fabsf(f) < 1e-2f);
        sshd_radar_rel(o, 3.14159265f, p1, &r, &f, &d);                /* facing -Z: +Z is behind */
        CHECK(fabsf(f + 100) < 1e-2f && fabsf(r) < 1e-2f);
        sshd_radar_rel(o, 0.0f, p4, &r, &f, &d);
        CHECK(fabsf(d - 500) < 1e-2f && f == 400.0f);
        sshd_radar_rel(q, sshd_angle_to_rad(0x4000), q2, &r, &f, &d);  /* facing +X, partner 300 toward +Z = to the right */
        CHECK(fabsf(r - 300) < 1e-2f && fabsf(f) < 1e-2f);
        sshd_radar_rel(q, 0.0f, q, &r, &f, &d);
        CHECK(r == 0 && f == 0 && d == 0);
    }

    /* the radar's word, at its borders (30 and 150 degrees, 4 of hysteresis) */
    {
#define AT(deg, prev) sshd_radar_dir(200 * sinf((deg) * 0.01745329f), 200 * cosf((deg) * 0.01745329f), (prev))
        CHECK(AT(0, -1) == SSHD_RADAR_AHEAD && AT(29, -1) == SSHD_RADAR_AHEAD && AT(-29, -1) == SSHD_RADAR_AHEAD);
        CHECK(AT(31, -1) == SSHD_RADAR_RIGHT && AT(-31, -1) == SSHD_RADAR_LEFT && AT(149, -1) == SSHD_RADAR_RIGHT);
        CHECK(AT(151, -1) == SSHD_RADAR_BEHIND && AT(-151, -1) == SSHD_RADAR_BEHIND && AT(180, -1) == SSHD_RADAR_BEHIND);
        CHECK(AT(33, SSHD_RADAR_AHEAD) == SSHD_RADAR_AHEAD && AT(35, SSHD_RADAR_AHEAD) == SSHD_RADAR_RIGHT);
        CHECK(AT(27, SSHD_RADAR_RIGHT) == SSHD_RADAR_RIGHT && AT(25, SSHD_RADAR_RIGHT) == SSHD_RADAR_AHEAD);
        CHECK(AT(153, SSHD_RADAR_LEFT) == SSHD_RADAR_BEHIND);                        /* other side: no holding on */
        CHECK(AT(-153, SSHD_RADAR_LEFT) == SSHD_RADAR_LEFT && AT(-155, SSHD_RADAR_LEFT) == SSHD_RADAR_BEHIND);
        CHECK(AT(147, SSHD_RADAR_BEHIND) == SSHD_RADAR_BEHIND && AT(145, SSHD_RADAR_BEHIND) == SSHD_RADAR_RIGHT);
        CHECK(AT(-40, SSHD_RADAR_RIGHT) == SSHD_RADAR_LEFT);
        CHECK(!strcmp(sshd_radar_word(SSHD_RADAR_AHEAD), "ahead") && !strcmp(sshd_radar_word(SSHD_RADAR_BEHIND), "behind"));
#undef AT
    }

    /* world id */
    SshdWorldId x, y;
    uint8_t wb[SSHD_WORLD_SIZE];
    memset(&x, 0, sizeof x);
    strcpy(x.stage, "D100"), x.room = 2, x.layer = 0;
    sshd_world_encode(&x, wb);
    CHECK(sshd_world_decode(wb, SSHD_WORLD_SIZE, &y) && !memcmp(&x, &y, sizeof x) && sshd_world_same(&x, &y));
    y.layer = 5;
    CHECK(sshd_world_same(&x, &y));
    y.room = 3;
    CHECK(!sshd_world_same(&x, &y));
    wb[11] = 2;
    CHECK(!sshd_world_decode(wb, SSHD_WORLD_SIZE, &y));
    sshd_world_encode(&x, wb);
    CHECK(!sshd_world_decode(wb, SSHD_WORLD_SIZE - 1, &y));
    wb[0] = 1;
    CHECK(!sshd_world_decode(wb, SSHD_WORLD_SIZE, &y));

    printf("%s: test_sshd_wire (%d checks, %d failed)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
