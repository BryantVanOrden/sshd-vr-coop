/* What the game's door actors read, and how a standing one follows its flag (docs/coop-objects.md, "Doors"). The pointer is the actor's memory: profile u16 +0x10,
 * params1 u32 +0xc. All from reading the 1.0.0 code of each class. */
#ifndef SSHD_DOORS_H
#define SSHD_DOORS_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline uint16_t sshd_door_u16(const uint8_t *a, unsigned off) { uint16_t v; memcpy(&v, a + off, 2); return v; }
static inline uint32_t sshd_door_u32(const uint8_t *a, unsigned off) { uint32_t v; memcpy(&v, a + off, 4); return v; }

/* does this actor read scene flag `id` as "I am open"? */
static inline bool sshd_door_reads(const uint8_t *a, unsigned id) {
    uint32_t p1 = sshd_door_u32(a, 0xc);
    switch (sshd_door_u16(a, 0x10)) {
    case 202: return a[0x7fa] == id || a[0x7fb] == id;                    /* bars (SHUTTER): taken from the placement's x rotation at creation */
    case 205: return a[0x7ba] == id;                                      /* ordinary door with a flag lock */
    case 204: return ((p1 >> 6) & 0xff) == id;                            /* boss door */
    case 203: return ((p1 >> 10) & 0xff) == id;                           /* the shutter in front of a stage exit */
    case 34: case 156: return (p1 & 0xff) == id;                          /* Earth Temple door, Ancient Cistern boss door */
    case 35: return ((p1 >> 8) & 0xff) == id || ((p1 >> 16) & 0xff) == id;   /* dungeon entrance door */
    default: return false;
    }
}

/* A fight room's bars must not shut the partner out (docs/coop-objects.md, "Fight rooms"). A shutter has two faces, i = 0 front and 1 back: face i bars the
 * people in room a[0x7fc + i] on scene flag a[0x7fa + i] (a[0x80c + i]: this face has bars at all; a[0x803] == 1: barred while the flag is SET, the other way
 * round). The room a face's bars close up is the one on the other side, a[0x7fc + 1 - i]. So a partner's 1 -> 0 of `id` is not for me while I am outside that
 * room and it is a fight room: it holds an "all enemies dead" tag (fight_rooms, bit = room number), or I cannot tell because nothing of it is loaded here
 * (loaded_rooms). Returns that room, -1 when the clear is to be applied as usual. A room without the tag (a switch puzzle) stays the same in both games.
 * my_room < 0 (not known, as while changing rooms) is "outside": a face held open costs nothing (my own A press clears it), one wrongly barred can shut
 * me out for good. */
static inline int sshd_door_bars_shut_out(const uint8_t *a, unsigned id, int my_room, uint64_t fight_rooms, uint64_t loaded_rooms) {
    if (sshd_door_u16(a, 0x10) != 202 || id >= 0xff || a[0x803] == 1) return -1;
    for (int i = 0; i < 2; i++) {
        unsigned r = a[0x7fc + 1 - i];
        if (!a[0x80c + i] || a[0x7fa + i] != id || r >= 63 || (int)r == my_room) continue;
        if ((fight_rooms >> r & 1) || !(loaded_rooms >> r & 1)) return (int)r;
    }
    return -1;
}

/* The other direction: my set flag stays out of a state I send while the partner is in the room its bars close up (`room` from the function above). Neither
 * side of the comparison may be "none": no such bars is -1 and a partner between rooms reads -1 too. */
static inline bool sshd_door_bars_keep_back(int room, int partner_room) { return room >= 0 && room == partner_room; }

/* The Ancient Cistern boss door (156) reads its flag only where it is made (0 or 450: how far its two leaves stand apart, +0xc80) and places the leaves from that
 * number every frame. Give a shut one, standing in front of me, what a load with the flag set gives it. +0xc84 is the height it last built its collision for: a
 * value it cannot have makes its next frame build the collision again. false: not this door, another flag, or open already. */
#define SSHD_DOOR156_OPEN 450.0f
static inline bool sshd_door156_open(uint8_t *a, unsigned id) {
    if (sshd_door_u16(a, 0x10) != 156 || id >= 0xff || !sshd_door_reads(a, id)) return false;
    float apart, open = SSHD_DOOR156_OPEN, other = 1e9f;
    memcpy(&apart, a + 0xc80, 4);
    if (apart != 0.0f) return false;
    memcpy(a + 0xc80, &open, 4);
    memcpy(a + 0xc84, &other, 4);
    return true;
}
/* ---- An ordinary door (205) seen swinging on the partner's screen (docs/coop-objects.md, "A door the partner goes through"). Its leaves follow the door's own
 * animation set (+0x488) every frame; the door's own opening sets that animation to Link's frame and notes the frame in +0x530. So: who opens sends that
 * number, who watches sets the same animation on the same door and puts it back as the door was made. No event, no Link, no flag, no collision. */
#define SSHD_EV_DOORSWING 73
#define SSHD_DOORMSG_SIZE 32
enum { SSHD_DOOR_PULL, SSHD_DOOR_PUSH, SSHD_DOOR_F_OPEN, SSHD_DOOR_F_CLOSE, SSHD_DOOR_SHUTTER, SSHD_DOOR_ANIMS };
typedef struct { char stage[8]; float pos[3], frame; uint16_t roty; uint8_t anim, on; } SshdDoorMsg;

static inline void sshd_door_msg_put(uint8_t *b, const SshdDoorMsg *m) {
    memset(b, 0, SSHD_DOORMSG_SIZE);
    b[0] = 1, b[1] = m->anim, b[2] = m->on;
    memcpy(b + 4, &m->frame, 4), memcpy(b + 8, m->pos, 12), memcpy(b + 20, &m->roty, 2), memcpy(b + 24, m->stage, 8);
}
static inline bool sshd_door_msg_get(const uint8_t *b, int len, SshdDoorMsg *m) {
    if (len < SSHD_DOORMSG_SIZE || b[0] != 1 || b[1] >= SSHD_DOOR_ANIMS) return false;
    m->anim = b[1], m->on = b[2] != 0;
    memcpy(&m->frame, b + 4, 4), memcpy(m->pos, b + 8, 12), memcpy(&m->roty, b + 20, 2), memcpy(m->stage, b + 24, 8);
    return m->frame >= 0.0f && m->frame < 10000.0f;   /* (also false for NaN) */
}
/* A dungeon room's shutter (`TstShtr`, 202) is the same kind of door: its opening event writes Link's animation frame into its own frame controller (+0x580)
 * and into +0x5c8; closed is the frame it keeps in +0x5c4. It is sent as animation SSHD_DOOR_SHUTTER with its placement's direction (+0x7f8: +0x13e turns to
 * face each player, so it differs between the two games). */

/* which side Link stands on, as the door decides between "DoorPull" and "DoorPush" (main+0x78caac): within a quarter turn of the door's own direction = pull.
 * to_link = the game's 16-bit angle of (Link - door) = atan2(dx, dz). */
static inline unsigned sshd_door_side_anim(uint16_t roty, uint16_t to_link) {
    int16_t d = (int16_t)(uint16_t)(roty - to_link);
    return (d < 0 ? -(int)d : d) <= 0x4000 ? SSHD_DOOR_PULL : SSHD_DOOR_PUSH;
}

/* the opener's side, one per door: feed it +0x530 every tick. Returns true when *send is to be sent. */
#define SSHD_DOOR_SEND_MS 60
#define SSHD_DOOR_STILL_MS 500
#define SSHD_DOOR_PAIR_MS 8000    /* a DoorF's close follows its open within this */
typedef struct { bool seen, on; float last; uint8_t anim; uint64_t moved_ms, sent_ms, open_ms; } SshdDoorWatch;
static inline bool sshd_door_watch(SshdDoorWatch *w, float f, bool in_event, bool typef, unsigned side, uint64_t now, SshdDoorMsg *send) {
    bool moved = w->seen && f != w->last, back = w->seen && f < w->last - 1.0f;
    w->seen = true;
    bool out = false;
    if (moved && !w->on && in_event) {   /* (only a door's own opening writes the number during play; in_event keeps a load out) */
        w->on = true, w->sent_ms = 0;
        w->anim = (uint8_t)(!typef ? side : w->open_ms && now - w->open_ms < SSHD_DOOR_PAIR_MS ? SSHD_DOOR_F_CLOSE : SSHD_DOOR_F_OPEN);
    } else if (w->on && back && w->anim == SSHD_DOOR_F_OPEN) w->anim = SSHD_DOOR_F_CLOSE, w->sent_ms = 0;
    if (w->on) {
        if (moved) w->moved_ms = now;
        bool end = !moved && now - w->moved_ms > SSHD_DOOR_STILL_MS;
        if (end || !w->sent_ms || (moved && now - w->sent_ms >= SSHD_DOOR_SEND_MS)) {
            send->anim = w->anim, send->on = !end, send->frame = f;
            w->sent_ms = now ? now : 1, out = true;
        }
        if (end) { w->on = false; w->open_ms = w->anim == SSHD_DOOR_F_OPEN ? now : 0; }
    }
    w->last = f;
    return out;
}

/* the watcher's side, one per swinging door: messages in, the frame to show out */
#define SSHD_DOOR_RATE 0.03f        /* animation frames per ms until two messages have told (30 per second) */
#define SSHD_DOOR_AHEAD_MS 150      /* run this far ahead of the last message, no further (the opener's number stops; past the end is not a picture) */
#define SSHD_DOOR_LOST_MS 1500      /* nothing from the opener: put the door back */
#define SSHD_DOOR_HOLD_MS 5000      /* a DoorF stands open this long at most, waiting for its close */
typedef struct { bool on, ended; uint8_t anim; float got, shown, rate; uint64_t got_ms; } SshdDoorShow;
static inline void sshd_door_show_msg(SshdDoorShow *s, const SshdDoorMsg *m, uint64_t now) {
    if (!s->on || s->anim != m->anim) {
        if (!m->on) return;   /* (the end of a swing I did not see: nothing to show) */
        s->on = true, s->anim = m->anim, s->shown = m->frame, s->rate = SSHD_DOOR_RATE;
    } else if (now > s->got_ms && m->frame > s->got) {
        float r = (m->frame - s->got) / (float)(now - s->got_ms);
        r = r < 0.005f ? 0.005f : r > 0.2f ? 0.2f : r;
        s->rate += (r - s->rate) * 0.3f;
    }
    s->got = m->frame, s->got_ms = now, s->ended = !m->on;
}
/* true: show *frame. false: over, put the door back. */
static inline bool sshd_door_show_step(SshdDoorShow *s, uint64_t now, float *frame) {
    if (!s->on) return false;
    uint64_t age = now - s->got_ms;
    bool hold = s->anim == SSHD_DOOR_F_OPEN;
    float f = s->got + s->rate * (float)(age > SSHD_DOOR_AHEAD_MS ? SSHD_DOOR_AHEAD_MS : age);
    if (s->ended) {
        if (f > s->got) f = s->got;
        if (s->shown >= s->got && (!hold || age > SSHD_DOOR_HOLD_MS)) return s->on = false;
        float g = s->shown + s->rate * 33.0f;   /* (catch up to the last frame at the animation's own pace) */
        f = g < s->got ? g : s->got;
    } else if (age > (hold ? SSHD_DOOR_HOLD_MS : SSHD_DOOR_LOST_MS)) return s->on = false;
    if (f > s->shown) s->shown = f;
    *frame = s->shown;
    return true;
}
#endif
