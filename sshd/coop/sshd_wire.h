/* sshd_wire.h - the first SSHD co-op player-state message (wire version 1) and the world id event.
 * Both players send it every frame (20..30 Hz) as the payload of coop_net_send_state(). Fixed size, little endian, explicit field offsets (no struct
 * punning, so the layout is the same on x86-64 Windows, Android arm64 and Linux). A version byte comes first; a decoder refuses any other version, an unknown role and a
 * stage name that is not printable ASCII; bad numbers are repaired, not fatal (see sshd_wire_decode).
 *
 *   off size field
 *    0  1   version (SSHD_WIRE_VERSION = 1)
 *    1  1   role: 0 Link, 1 Zelda
 *    2  1   flags: SSHD_PF_*
 *    3  1   sword state: SSHD_SWORD_*
 *    4  4   frame counter (the sender's game frame, wraps)
 *    8  8   stage name, NUL padded ("F000", "D100"...: the game's stage archive name)
 *   16  1   room (signed; -1 = none)        17  1 layer (signed; -1 = none / default)   18  2 reserved
 *   20  12  position xyz (floats, metres in game units)
 *   32  2   facing: SSHD's s16 angle (65536 = full circle, 0x4000 = 90 degrees)   34  2 reserved
 *   36  4   facing as float, radians (-pi..pi), the same direction
 *   40  12  velocity xyz (floats, units per second)
 *   52  2   animation / action id (the game's action or animation index; opaque to the transport)
 *   54  2   animation frame
 *   56  2   held item id (0 none)
 *   58  2   health, in quarter hearts       60  2 max health (quarter hearts)   62  2 reserved
 *   64  12  Loftwing position xyz (valid with SSHD_PF_RIDING)
 *   76  2   Loftwing yaw s16   78  2 pitch s16   80  2 roll s16
 *   82  1   Loftwing flags: SSHD_BIRD_*       83  1 sword progress 0..255 (of the current swing)
 *   84  1   stamina percent 0..100            85  11 reserved (zero)
 *  = 96 bytes. */
#ifndef SSHD_WIRE_H
#define SSHD_WIRE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_WIRE_VERSION 1
#define SSHD_WIRE_SIZE 96
#define SSHD_STAGE_LEN 8

enum { SSHD_ROLE_LINK = 0, SSHD_ROLE_ZELDA = 1, SSHD_ROLE_COUNT };
enum {
    SSHD_PF_ON_GROUND = 1,
    SSHD_PF_RIDING = 2,     /* riding a Loftwing: the bird fields are valid and pos is the rider's */
    SSHD_PF_SWORD_DRAWN = 4,
    SSHD_PF_DEAD = 8,
    SSHD_PF_VR = 16,        /* the sender plays in VR (the avatar may show a head and hands later) */
    SSHD_PF_IN_CUTSCENE = 32,
    SSHD_PF_ALL = 63
};
enum {
    SSHD_SWORD_NONE, SSHD_SWORD_DRAWN, SSHD_SWORD_HORIZONTAL, SSHD_SWORD_VERTICAL, SSHD_SWORD_DIAGONAL, SSHD_SWORD_STAB,
    SSHD_SWORD_SPIN, SSHD_SWORD_SKYWARD_CHARGE, SSHD_SWORD_SKYWARD_STRIKE, SSHD_SWORD_SHEATHING, SSHD_SWORD_COUNT
};
enum { SSHD_BIRD_DIVING = 1, SSHD_BIRD_SPIRAL = 2, SSHD_BIRD_BOOST = 4, SSHD_BIRD_ALL = 7 };

#define SSHD_VEL_MAX 30000.0f    /* units / s per axis; the sender clamps to it (a Loftwing dive is ~15,000, a warp is not a speed), the decoder clamps too */
#define SSHD_POS_MAX 1.0e7f
enum { SSHD_SAN_POS = 1, SSHD_SAN_VEL = 2, SSHD_SAN_BIRD = 4, SSHD_SAN_YAW = 8, SSHD_SAN_HEALTH = 16, SSHD_SAN_ENUM = 32 };
/* NaN -> 0, otherwise (inf too) clamped to +-SSHD_VEL_MAX */
float sshd_vel_clamp(float v);

typedef struct {
    uint8_t role, flags, sword_state, sword_progress;
    uint32_t frame;
    char stage[SSHD_STAGE_LEN];  /* NUL padded; "" unknown */
    int8_t room, layer;
    float pos[3];
    int16_t angle_y;             /* SSHD's s16 angle */
    float yaw;                   /* radians, same direction as angle_y */
    float vel[3];
    uint16_t anim_id, anim_frame, held_item;
    uint16_t health, max_health; /* quarter hearts */
    float bird_pos[3];
    int16_t bird_yaw, bird_pitch, bird_roll;
    uint8_t bird_flags, stamina;
    uint8_t sanitized;           /* decoder output only (not on the wire): SSHD_SAN_* bits of the fields it had to repair, 0 = the message was clean */
} SshdPlayerState;

/* SSHD's s16 angle (65536 per turn) and radians */
float sshd_angle_to_rad(int16_t a);
int16_t sshd_rad_to_angle(float r);

void sshd_wire_encode(const SshdPlayerState *s, uint8_t out[SSHD_WIRE_SIZE]);
/* false only for a message that is not ours: wrong size / version / role, or a stage that is not printable NUL padded ASCII. Numeric fields that are out of
 * range (NaN, inf, a velocity past SSHD_VEL_MAX, health above max, unknown flag bits) are repaired in place and reported in s->sanitized; a position that is
 * not finite is zeroed and flagged SSHD_SAN_POS (do not draw it). *s is unspecified after false. */
bool sshd_wire_decode(const uint8_t *in, int len, SshdPlayerState *s);

/* The world a player is in: sent as the reliable event COOP_EV_WORLD whenever it changes (loading a stage / room), so the partner knows whether the
 * avatar is in the same place and the runtime can follow. 12 bytes: stage[8], room, layer, flags(u8, reserved 0), version(u8 = 1). */
#define SSHD_WORLD_SIZE 12
typedef struct { char stage[SSHD_STAGE_LEN]; int8_t room, layer; } SshdWorldId;
void sshd_world_encode(const SshdWorldId *w, uint8_t out[SSHD_WORLD_SIZE]);
bool sshd_world_decode(const uint8_t *in, int len, SshdWorldId *w);
bool sshd_world_same(const SshdWorldId *a, const SshdWorldId *b);  /* same stage and room (layer is a story state, it may differ) */

#ifdef __cplusplus
}
#endif
#endif
