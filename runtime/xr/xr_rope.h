// The tightrope in first person (xr_firstperson.c, xr_controls.c; sshd/tests/test_xr_rope.c; sshd/docs/first-person.md "Tightrope"). Pure decisions.
//
// The game (1.0.0, its rope-walk action 0x81 at main+0xa3d104): Link's tilt IS his roll, actor angle z (+0x140, s16). Held at 0xe39 (20 deg) for 80 game
// ticks he drops and hangs; from 0x71c (10 deg) he wobbles. The game drives it by where the RIGHT controller points (past 17 deg) with a drift that never
// stops. Here the roll is ours: a small gentle sway while he walks, the hands as a balancing pole (the lower hand's side is where he leans: raise it to
// come back), back to the middle by itself, and the drop only after a steep tilt held on purpose. + = he leans to HIS right.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XR_ROPE_ACTION 0x81u     // walking on the tightrope (0x82, 0x83 hang under it, 0x84 climbs on)
#define XR_ROPE_LEAN 0x600       // full ordinary lean: 8.4 deg, under the game's wobble (0x71c)
#define XR_ROPE_MAX 0xe39        // the game's limit: held there it counts to the fall
#define XR_ROPE_HARD 0.9f        // this much input counts as leaning far ...
#define XR_ROPE_HARD_S 0.7f      // ... and after this long he really tips over (then the game's own 80 ticks: he drops and hangs)
#define XR_ROPE_SWAY 0.65f       // the sway's peak, in full ordinary leans (5.5 deg)
#define XR_ROPE_SWAY_EVERY 5.0f  // seconds of walking between two sways, which go to alternate sides
#define XR_ROPE_SWAY_S 3.0f      // one sway's length
#define XR_ROPE_EASE 0.6f        // under this (or to the other side) he is saved
#define XR_ROPE_TAU 0.25f        // seconds: how fast the roll follows
#define XR_ROPE_PUSH 0x200       // the game changed his roll by more than this since our write (a hit): take its value and ease back from there

typedef struct { float roll, over_s; int16_t wrote; bool have; int falling; float walk_s, sway; } XrRope;   // falling: 0, or the side (+-1) he is tipping to

// The pole: the two grips (any yaw frame with y up, metres). Right hand lower than the left = lean right. 6 deg are ignored, 30 deg is everything.
// Hands closer than 20 cm across say nothing.
static inline float xr_rope_hands(const float l[3], const float r[3]) {
    float dx = r[0] - l[0], dy = r[1] - l[1], dz = r[2] - l[2], across = sqrtf(dx * dx + dz * dz);
    if (!(across >= 0.2f)) return 0.0f;
    float deg = -atan2f(dy, across) * 57.29578f, m = (fabsf(deg) - 6.0f) / 24.0f;
    if (!(m > 0.0f)) return 0.0f;
    return copysignf(m > 1.0f ? 1.0f : m, deg);
}
// The sway of this update (-1..1 ordinary leans): only walking brings it on; standing, it fades away.
static inline float xr_rope_sway(XrRope *s, bool walking, float dt) {
    if (!walking) { s->sway *= expf(-dt / 0.4f); return s->sway; }
    s->walk_s += dt;
    const float t = fmodf(s->walk_s, XR_ROPE_SWAY_EVERY * 2.0f), side = t < XR_ROPE_SWAY_EVERY ? 1.0f : -1.0f, u = fmodf(t, XR_ROPE_SWAY_EVERY) - (XR_ROPE_SWAY_EVERY - XR_ROPE_SWAY_S);
    s->sway = u > 0.0f ? side * XR_ROPE_SWAY * sinf(3.14159265f * u / XR_ROPE_SWAY_S) : 0.0f;
    return s->sway;
}
// One game update. game_roll: his roll as the game has it now; input -1..1 (+ = right), the hands; s->sway (xr_rope_sway) comes on top, never past an
// ordinary lean. Returns the roll to write.
static inline int16_t xr_rope_step(XrRope *s, float input, int16_t game_roll, float dt) {
    if (!s->have || abs((int)game_roll - (int)s->wrote) > XR_ROPE_PUSH) s->roll = (float)game_roll;
    if (!s->have) s->over_s = 0.0f, s->falling = 0, s->walk_s = 0.0f, s->sway = 0.0f, s->have = true;
    if (!(dt > 0.0f)) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    const int side = input > 0 ? 1 : -1;
    if (s->falling && (side != s->falling || fabsf(input) < XR_ROPE_EASE)) s->falling = 0, s->over_s = 0.0f;
    if (fabsf(input) >= XR_ROPE_HARD) {
        if (s->over_s * (float)side < 0) s->over_s = 0.0f;
        s->over_s += (float)side * dt;
        if (fabsf(s->over_s) >= XR_ROPE_HARD_S) s->falling = side;
    } else if (!s->falling) s->over_s = 0.0f;
    float sum = input + s->sway;
    if (sum > 1.0f) sum = 1.0f;
    if (sum < -1.0f) sum = -1.0f;
    const float want = s->falling ? (float)(s->falling * XR_ROPE_MAX) : sum * (float)XR_ROPE_LEAN;
    s->roll += (want - s->roll) * (1.0f - expf(-dt / XR_ROPE_TAU));
    if (fabsf(want - s->roll) < 24.0f) s->roll = want;
    s->wrote = (int16_t)lroundf(s->roll);
    return s->wrote;
}

// LARECOMP_SSHD_FP_TP's rope words: bit 0 = the swinging rope, bit 1 = the tightrope. "rope" alone (the old word) means both.
static inline int xr_rope_tp_bits(const char *list) {
    int bits = 0;
    for (const char *p = list; p && *p;) {
        const char *end = strchr(p, ',');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == 4 && !strncmp(p, "rope", 4)) bits |= 3;
        if (n == 9 && !strncmp(p, "swingrope", 9)) bits |= 1;
        if (n == 9 && !strncmp(p, "tightrope", 9)) bits |= 2;
        p = end ? end + 1 : NULL;
    }
    return bits;
}

// The left stick on the rope (pad units, x right, y forward; before any turning): any roughly forward stick walks on, pulling back goes back, sideways
// does nothing. view_off = the view's heading minus his (radians): looking back along the rope (past 110 deg, until within 70) "forward" is that way.
static inline void xr_rope_stick(int32_t *lx, int32_t *ly, float view_off, bool *looking_back) {
    const float x = (float)*lx, y = (float)*ly, m = sqrtf(x * x + y * y), off = fabsf(remainderf(view_off, 6.28318531f));
    if (off > 1.92f) *looking_back = true;
    else if (off < 1.22f) *looking_back = false;
    *lx = *ly = 0;
    if (!(m > 0.3f * 32767.0f)) return;
    const float a = fabsf(atan2f(x, y));   // 0 = forward
    const float n = m > 32767.0f ? 32767.0f : m;
    if (a < 1.31f) *ly = (int32_t)(*looking_back ? -n : n);
    else if (a > 2.09f) *ly = (int32_t)(*looking_back ? n : -n);
}

// A shake of a controller: three quick strokes back and forth (two reversals), each within 0.35 s of the one before. true once per shake.
typedef struct { float v[3]; uint64_t ns; int turns; } XrShake;
static inline bool xr_shake_step(XrShake *s, const float vel[3], uint64_t now_ns) {
    if (!(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2] > 0.9f * 0.9f)) return false;
    const bool recent = s->ns && now_ns - s->ns < 350000000ull;
    if (!recent) s->turns = 0;
    else if (vel[0] * s->v[0] + vel[1] * s->v[1] + vel[2] * s->v[2] < 0.0f) s->turns++;
    s->v[0] = vel[0], s->v[1] = vel[1], s->v[2] = vel[2], s->ns = now_ns;
    if (s->turns < 2) return false;
    s->turns = 0, s->ns = 0;
    return true;
}

// The felt cue of the lean: short ticks on the side he tips to, stronger the further he is (nothing under 3 deg). roll as written, + = right.
static inline float xr_rope_cue_amp(int roll, int *hand) {
    *hand = roll > 0;
    const float m = ((float)abs(roll) - 0x220) / (float)(XR_ROPE_LEAN - 0x220);
    return m > 0.0f ? 0.12f + 0.45f * (m > 1.0f ? 1.0f : m) : 0.0f;
}
