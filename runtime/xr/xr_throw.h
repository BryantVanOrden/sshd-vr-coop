// sshd-quest: the direction of a thrown thing (xr_aim.c xr_carry_tick). Pure: sshd/tests/test_throw.c.
#pragma once
#include <math.h>
#include <stdint.h>

// The direction of a throw (pure; unit vectors' horizontal parts in, a yaw in degrees out, 0 = +z, 90 = +x): the hand's horizontal velocity when it is fast enough
// (units a second), else where the hand points; either more than 60 degrees off his facing: his facing. The game lets go 10 frames after the swing began, when the
// hand may already point down or back (seen: 45 degrees down, the bomb hit the ground at his feet), so the pointing alone must not decide and the climb stays the game's.
// A CLEAR push or toss (moved = vel is the recognised movement's peak, and that peak is fast) counts up to 120 degrees off: who tosses flat to the side expects it there.
// Further back still his facing (no bomb at his own feet). THROW_FAST as the line: the scripted hand motions of the Quest tests move at most 1.07 m/s over the ground
// while only carrying, their pushes and tosses 2.0 m/s (no run has measured a person's hand).
#define THROW_FAST 150.0f
#define THROW_OFF_DEG 60.0f
#define THROW_OFF_MOVED_DEG 120.0f
static inline float xr_throw_yaw(const float vel[3], const float point[3], float facing_deg, int moved, int *used) {
    float vh = sqrtf(vel[0] * vel[0] + vel[2] * vel[2]), ph = sqrtf(point[0] * point[0] + point[2] * point[2]), yaw = facing_deg; int u = 0;
    if (vh >= THROW_FAST) yaw = atan2f(vel[0], vel[2]) * 57.29578f, u = 1;
    else if (ph > 0.2f) yaw = atan2f(point[0], point[2]) * 57.29578f, u = 2;
    float off = fmodf(yaw - facing_deg + 540.0f, 360.0f) - 180.0f;
    if (fabsf(off) > (moved && u == 1 ? THROW_OFF_MOVED_DEG : THROW_OFF_DEG)) yaw = facing_deg, u = 0;
    if (used) *used = u;
    return yaw;
}

// A throwing movement of the hand that carries something (pure). The game throws only when ITS value at Link+0x6534 is under 0.3 or over 0.7 in the frame it sees a
// swing, and does nothing between (main+0xadbf6c / 0xadbf9c). Measured: the value rests at 0.5 and is 0.0 while the hand is tipped up 50 degrees or more,
// where the overhand swing throws; a hand held level or tipped 40 degrees down stays at 0.5: a flat toss falls into the dead zone. vel = the hand's velocity in his heading
// frame (XR axes: x right, y up, -z ahead; metres a second), below = how far the hand is under the head (metres). 0 = no throwing movement (the game's value stays),
// 1 = throw (feed 0.0), 2 = the low one (feed 1.0, the code's other side, not yet seen). A throw moves the hand ahead or sideways: straight up, straight down (lowering the arm) and
// backwards (the wind-up) are none.
#define THROW_FEED_SPEED 1.5f
#define THROW_FEED_LOW 0.45f
static inline int xr_throw_feed(const float vel[3], float below) {
    float sp = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]), h = sqrtf(vel[0] * vel[0] + vel[2] * vel[2]), ahead = -vel[2];
    if (sp < THROW_FEED_SPEED) return 0;
    if (h < 0.6f * sp) return 0;          // mostly up or down: raising or lowering the arm
    if (ahead < -0.3f * h) return 0;      // backwards: the wind-up, or pulling the hand in
    return below >= THROW_FEED_LOW && ahead > 0.5f * h ? 2 : 1;
}

// A direction in the hands' frame (XR axes turned by the head's yaw) in the world, for the rendered view's heading (radians, 0 = +z): the turn xr_fp_hand_ray makes.
static inline void xr_throw_world(const float v[3], float heading, float w[3]) {
    float sb = sinf(heading), cb = cosf(heading), x = v[0], z = v[2];
    w[0] = -cb * x - sb * z, w[1] = v[1], w[2] = sb * x - cb * z;
}

// Where a push or a toss MOVED: by the time the thing leaves the hand (the game's swing, 10 frames after it began) the hand has stopped or is on its way back, and at the
// game's frame rate the speed seen when the movement is recognised is still tiny. So the input side keeps its own samples and, at recognition, takes the fastest one
// (over the ground) of the last 150 ms. vel = XR axes turned by the head's yaw (x right, y up, -z ahead), metres a second, the frame of the hands (xr_firstperson.c).
#define THROW_PEAK_NS 150000000ull
#define THROW_PEAK_N 64
typedef struct { struct { uint64_t ns; float v[3]; } s[THROW_PEAK_N]; unsigned n; float best[3]; uint64_t until; } XrThrowPeak;
static inline void xr_throw_peak_add(XrThrowPeak *p, const float vel[3], uint64_t ns) {
    unsigned i = p->n++ % THROW_PEAK_N;
    p->s[i].ns = ns, p->s[i].v[0] = vel[0], p->s[i].v[1] = vel[1], p->s[i].v[2] = vel[2];
    if (ns < p->until && vel[0] * vel[0] + vel[2] * vel[2] > p->best[0] * p->best[0] + p->best[2] * p->best[2]) p->best[0] = vel[0], p->best[1] = vel[1], p->best[2] = vel[2];
}
static inline void xr_throw_peak_get(const XrThrowPeak *p, uint64_t ns, float out[3]) {
    float best = 0;
    out[0] = out[1] = out[2] = 0;
    for (unsigned i = 0; i < THROW_PEAK_N && i < p->n; i++) {
        float h = p->s[i].v[0] * p->s[i].v[0] + p->s[i].v[2] * p->s[i].v[2];
        if (ns - p->s[i].ns <= THROW_PEAK_NS && h > best) best = h, out[0] = p->s[i].v[0], out[1] = p->s[i].v[1], out[2] = p->s[i].v[2];
    }
}
// The movement is recognised now: best = the fastest of the last 150 ms, and it goes on taking faster samples for 150 ms more (a real hand is still speeding up).
static inline void xr_throw_peak_hit(XrThrowPeak *p, uint64_t ns) {
    if (ns < p->until) return;   // (the same movement)
    xr_throw_peak_get(p, ns, p->best);
    p->until = ns + THROW_PEAK_NS;
}
