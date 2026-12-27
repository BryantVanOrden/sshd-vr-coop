// The controller's motion for the game's six-axis sensor (runtime/hle/input.c): SDL's gamepad axes to the Switch's,
// the orientation the gyro integrates to, and the sensor state's direction matrix (tools/test_motion.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// Switch axis i = sign[i] * SDL axis idx[i]. SDL: x right, y up, z toward the player; Switch: x right, y away from
// the player, z up - "x,-z,y", as Switch emulators map it. LARECOMP_GYRO_MAP overrides it (a sign or an axis that
// turns out wrong in game, fixed without a rebuild).
typedef struct { int idx[3]; float sign[3]; } MotionMap;

static inline bool motion_parse_map(const char *s, MotionMap *m) {  // "x,-z,y"
    for (int i = 0; i < 3; i++) {
        m->sign[i] = *s == '-' ? -1.0f : 1.0f;
        if (*s == '-' || *s == '+') s++;
        if (*s < 'x' || *s > 'z') return false;
        m->idx[i] = *s++ - 'x';
        if (i < 2 && *s++ != ',') return false;
    }
    return *s == 0;
}

static inline void motion_map(const MotionMap *m, const float in[3], float out[3]) {
    for (int i = 0; i < 3; i++) out[i] = m->sign[i] * in[m->idx[i]];
}

// q (x, y, z, w: the controller in the world) turned by w (rotations / s, about the controller's own axes) for dt s
static inline void motion_integrate(float q[4], const float w[3], float dt) {
    float h[3] = {w[0] * (float)M_PI * dt, w[1] * (float)M_PI * dt, w[2] * (float)M_PI * dt};  // (half the angle)
    float n = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
    if (n == 0) return;
    float k = sinf(n) / n, c = cosf(n), ax = h[0] * k, ay = h[1] * k, az = h[2] * k;
    float x = q[0], y = q[1], z = q[2], s = q[3];  // q * (ax, ay, az, c)
    q[0] = s * ax + x * c + y * az - z * ay;
    q[1] = s * ay + y * c + z * ax - x * az;
    q[2] = s * az + z * c + x * ay - y * ax;
    q[3] = s * c - x * ax - y * ay - z * az;
    float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);  // (rounding, over thousands of steps)
    for (int i = 0; i < 4; i++) q[i] /= len;
}

// The state's direction: the controller's x, y and z axes in the world (d[0..2], d[3..5], d[6..8]), identity at rest
static inline void motion_dir_from_q(const float q[4], float d[9]) {
    float x = q[0], y = q[1], z = q[2], s = q[3];
    d[0] = 1 - 2 * (y * y + z * z), d[1] = 2 * (x * y + z * s), d[2] = 2 * (x * z - y * s);
    d[3] = 2 * (x * y - z * s), d[4] = 1 - 2 * (x * x + z * z), d[5] = 2 * (y * z + x * s);
    d[6] = 2 * (x * z + y * s), d[7] = 2 * (y * z - x * s), d[8] = 1 - 2 * (x * x + y * y);
}

static inline void motion_q_from_dir(const float d[9], float q[4]) {
#define R(i, j) d[3 * (j) + (i)]
    float t = R(0, 0) + R(1, 1) + R(2, 2), s;
    if (t > 0) {
        s = sqrtf(t + 1) * 2;
        q[0] = (R(2, 1) - R(1, 2)) / s, q[1] = (R(0, 2) - R(2, 0)) / s, q[2] = (R(1, 0) - R(0, 1)) / s, q[3] = s / 4;
    } else if (R(0, 0) > R(1, 1) && R(0, 0) > R(2, 2)) {
        s = sqrtf(1 + R(0, 0) - R(1, 1) - R(2, 2)) * 2;
        q[0] = s / 4, q[1] = (R(0, 1) + R(1, 0)) / s, q[2] = (R(0, 2) + R(2, 0)) / s, q[3] = (R(2, 1) - R(1, 2)) / s;
    } else if (R(1, 1) > R(2, 2)) {
        s = sqrtf(1 + R(1, 1) - R(0, 0) - R(2, 2)) * 2;
        q[0] = (R(0, 1) + R(1, 0)) / s, q[1] = s / 4, q[2] = (R(1, 2) + R(2, 1)) / s, q[3] = (R(0, 2) - R(2, 0)) / s;
    } else {
        s = sqrtf(1 + R(2, 2) - R(0, 0) - R(1, 1)) * 2;
        q[0] = (R(0, 2) + R(2, 0)) / s, q[1] = (R(1, 2) + R(2, 1)) / s, q[2] = s / 4, q[3] = (R(1, 0) - R(0, 1)) / s;
    }
#undef R
}

// ---- per-hand feed (motion_hands.h): the pure parts, tested by tools/test_motion.c
// Gravity convention (one for every path). The game's acceleration is in g, Switch axes (x right, y away from the player, z up) in the
// controller's own frame, and is what the sensor MEASURES: a controller lying level at rest reads (0, 0, -1) (yuzu's rest value too).
// Evidence in this tree: the SDL path (input.c motion_sample) stores acc = -(SDL accel mapped by "x,-z,y") / g; SDL's accelerometer reads +g on
// the axis that points UP (SDL_sensor.h: "a positive Y value" for a controller held in front of you), and the map sends SDL y to Switch z,
// so an upright-neutral pad gives z = -1. The tracked hands use -(world up in the controller frame) = (-d[2], -d[5], -d[8]) = z = -1 when
// level. The untracked state used to say y = -1 (a 90 degree jump on a tracking drop): it says z = -1 now.
static inline void motion_hand_accel(const float d[9], const float lin_g[3], float out[3]) {  // gravity + the hand's own acceleration (g)
    for (int i = 0; i < 3; i++) out[i] = -d[3 * i + 2] + (lin_g ? lin_g[i] : 0.0f);
}
// OpenXR (x right, y up, -z forward) vector -> Switch (x right, y forward, z up): (a, b, c) -> (a, -c, b)
static inline void motion_xr_to_switch(const float v[3], float out[3]) {
    float a = v[0], b = v[1], c = v[2];
    out[0] = a, out[1] = -c, out[2] = b;
}
// A circle clamp (a Switch stick reports inside the unit circle): v scaled down to length 1 when longer
static inline void motion_clamp_unit(float *x, float *y) {
    float n2 = *x * *x + *y * *y;
    if (n2 > 1.0f) { float k = 1.0f / sqrtf(n2); *x *= k, *y *= k; }
}
// Real time between two reads of one hand (seconds): 0 for the first read and after a gap > max_s (the hand was lost / the game paused).
// Angles integrate over this, so the game reading the sensor twice in a frame (or three times) does not turn them twice.
static inline float motion_dt(uint64_t *last_ns, uint64_t now_ns, float max_s) {
    float dt = 0;
    if (*last_ns && now_ns > *last_ns) { dt = (float)((double)(now_ns - *last_ns) * 1e-9); if (dt > max_s) dt = 0; }
    *last_ns = now_ns;
    return dt;
}
static inline void motion_angle_step(float angle[3], const float w[3], float dt) {  // rotations
    for (int i = 0; i < 3; i++) angle[i] += w[i] * dt;
}

// ---- robustness of the SDL controller / phone sensor path (input.c motion_sample); ported in spirit from the sister Breath of the Wild project's
// hle/motion.c (d038d38b: rest-bias learning and the hardware / host clock ratio). Pure, tested by tools/test_motion.c.

// Rest bias of a gyro (rad/s, the Switch's axes): the mean of the samples while it has been still (every axis under
// 0.08 rad/s and within `tol` of the window's mean, the acceleration within 0.03 g) for 1.5 s. The bias is then taken
// off every sample; a later still window of the same length re-learns it (drift with temperature).
typedef struct { float bias[3]; double sum[3], asum[3]; int n; uint64_t t0; bool ready; } MotionBias;
#define MOTION_BIAS_STILL_NS 1500000000ull
static inline void motion_bias_restart(MotionBias *b) { b->n = 0; memset(b->sum, 0, sizeof b->sum); memset(b->asum, 0, sizeof b->asum); b->t0 = 0; }
static inline void motion_bias_feed(MotionBias *b, const float w[3], const float acc[3], uint64_t host_ns) {
    for (int i = 0; i < 3; i++) if (!isfinite(w[i]) || !isfinite(acc[i])) { motion_bias_restart(b); return; }
    for (int i = 0; i < 3; i++) if (fabsf(w[i]) > 0.08f) { motion_bias_restart(b); return; }  // (a real turn)
    if (b->n > 0) {
        for (int i = 0; i < 3; i++)
            if (fabsf(w[i] - (float)(b->sum[i] / b->n)) > 0.015f || fabsf(acc[i] - (float)(b->asum[i] / b->n)) > 0.03f) { motion_bias_restart(b); break; }
    }
    if (b->n == 0) b->t0 = host_ns;
    for (int i = 0; i < 3; i++) b->sum[i] += w[i], b->asum[i] += acc[i];
    b->n++;
    if (host_ns - b->t0 >= MOTION_BIAS_STILL_NS && b->n >= 20) {
        for (int i = 0; i < 3; i++) b->bias[i] = (float)(b->sum[i] / b->n);
        b->ready = true;
        motion_bias_restart(b);
    }
}

// dt of one gyro sample from the sensor's own clock `hw_ns`, corrected by the measured ratio of that clock to the host's
// (`host_ns`): some controller drivers stamp samples with a clock that runs ~1.9x real time, which inflated every turn.
// Returns seconds (0: the first sample, or a gap over 0.1 s). Uses the host's delta until the ratio is known (0.5 s).
typedef struct { uint64_t prev_hw, prev_host, win_hw, win_host; int win_n; float scale; } MotionClock;
static inline float motion_clock_dt(MotionClock *c, uint64_t hw_ns, uint64_t host_ns) {
    if (!c->prev_host || host_ns <= c->prev_host || host_ns - c->prev_host > 100000000ull) {  // first / backwards / gap
        c->prev_hw = hw_ns, c->prev_host = host_ns, c->win_hw = c->win_host = 0, c->win_n = 0;
        return 0;
    }
    float dt_host = (float)((double)(host_ns - c->prev_host) * 1e-9);
    if (!hw_ns || hw_ns <= c->prev_hw || hw_ns - c->prev_hw > 250000000ull) {  // no usable sensor clock: the host's
        c->prev_hw = hw_ns, c->prev_host = host_ns, c->win_hw = c->win_host = 0, c->win_n = 0;
        return dt_host;
    }
    uint64_t dh = hw_ns - c->prev_hw, dc = host_ns - c->prev_host;
    c->prev_hw = hw_ns, c->prev_host = host_ns;
    c->win_hw += dh, c->win_host += dc, c->win_n++;
    if (c->win_host >= 500000000ull && c->win_n >= 10) {
        double r = (double)c->win_hw / (double)c->win_host;
        if (r > 0.2 && r < 5.0) {
            if (fabs(r - 1.0) < 0.08) r = 1.0;
            c->scale = c->scale == 0.0f ? (float)r : c->scale * 0.7f + (float)r * 0.3f;
        }
        c->win_hw = c->win_host = 0, c->win_n = 0;
    }
    float dt_hw = (float)((double)dh * 1e-9);
    float dt = c->scale > 0.0f ? dt_hw / c->scale : (dt_host < dt_hw ? dt_host : dt_hw);
    return dt > 0.0f && dt <= 0.1f ? dt : 0;
}
