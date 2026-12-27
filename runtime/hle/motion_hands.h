// sshd-quest: per-hand six-axis input for SSHD's dual Joy-Con motion controls (runtime/hle/input.c,
// LARECOMP_SSHD_JOYDUAL=1). The VR layer feeds each controller here: hand 0 = left Joy-Con (shield / Nunchuk shake),
// hand 1 = right Joy-Con (sword, pointer). Switch axes: x right, y away from the player, z up (motion.h).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// q: the controller in the world (x y z w); w: angular velocity in rotations per second about the controller's own
// axes. Gravity and the direction matrix are derived from q. on = false: the hand reports a controller at rest
// (acceleration (0, 0, -1) g, identity direction, no turn).
void input_motion_hand(int hand, bool on, const float q[4], const float w[3]);

// The hand's own (linear) acceleration, in g, Switch axes, in the controller's OWN frame, WITHOUT gravity (the runtime adds the gravity
// term from q). The game detects stabs, shield bashes and shakes from the sensor's acceleration. Call it right after input_motion_hand each
// pose; a value older than 150 ms is dropped (a stale feed reads as no motion), a hand that is not on has none. Clamped to +-8 g.
void input_motion_hand_accel(int hand, const float a_g[3]);

// What the stream host (runtime/xr/xr_stream_win.c hand_motion, owned elsewhere) must do, per hand, per pose, after input_motion_hand:
//     static MotionAccelFilter acc_f[2];                          // (file scope: one per hand)
//     float vrel[3], a_g[3];
//     qrot(rc, c->lin_vel, vrel);                                 // the same rotation hand_motion applies to ang_vel: tracking space -> the session's yaw frame
//     if (motion_accel_update(&acc_f[h], vrel, now_ns(), qrel, a_g)) input_motion_hand_accel(h, a_g);
//     // and when the hand is not valid:   motion_accel_reset(&acc_f[h]);
// qrel is the aim orientation relative to the reference yaw (the one hand_motion already computes, XR axes). lin_vel is StreamController.lin_vel
// (m/s, tracking space). If only positions are known, differentiate them once into a velocity first (the filter differentiates the velocity).

// Finite-difference acceleration of the controller's velocity, low-passed (time constant 30 ms: a 72-90 Hz pose feed is noisy once differentiated).
typedef struct { bool have; uint64_t t_ns; float v[3], a[3]; } MotionAccelFilter;  // v, a: XR axes, the yaw frame (a in m/s^2)
static inline void motion_accel_reset(MotionAccelFilter *f) { f->have = false; f->t_ns = 0; for (int i = 0; i < 3; i++) f->v[i] = f->a[i] = 0; }
// v_xr: velocity (m/s, XR axes, any fixed frame), q_xr: the controller's orientation in that same frame (x y z w; the aim pose), now_ns: the
// pose's time. Writes the acceleration in g, Switch axes, controller frame, gravity NOT included. Returns false on the first sample and after a gap
// of more than 200 ms (nothing to difference yet).
static inline bool motion_accel_update(MotionAccelFilter *f, const float v_xr[3], uint64_t now_ns, const float q_xr[4], float out_g[3]) {
    float dt = (f->have && now_ns > f->t_ns) ? (float)((double)(now_ns - f->t_ns) * 1e-9) : 0.0f;
    bool ok = dt > 0.0005f && dt <= 0.2f;
    if (ok) {
        float k = 1.0f - expf(-dt / 0.030f);
        for (int i = 0; i < 3; i++) f->a[i] += k * ((v_xr[i] - f->v[i]) / dt - f->a[i]);
    } else for (int i = 0; i < 3; i++) f->a[i] = 0;
    for (int i = 0; i < 3; i++) f->v[i] = v_xr[i];
    f->have = true, f->t_ns = now_ns;
    if (!ok) { out_g[0] = out_g[1] = out_g[2] = 0; return false; }
    // world -> controller: rotate by conj(q); v' = v + 2 u x (u x v + w v) with u = -q.xyz
    float ux = -q_xr[0], uy = -q_xr[1], uz = -q_xr[2], w = q_xr[3], a0 = f->a[0], a1 = f->a[1], a2 = f->a[2];
    float cx = uy * a2 - uz * a1 + w * a0, cy = uz * a0 - ux * a2 + w * a1, cz = ux * a1 - uy * a0 + w * a2;
    float r[3] = {a0 + 2 * (uy * cz - uz * cy), a1 + 2 * (uz * cx - ux * cz), a2 + 2 * (ux * cy - uy * cx)};
    out_g[0] = r[0] / 9.80665f, out_g[1] = -r[2] / 9.80665f, out_g[2] = r[1] / 9.80665f;  // XR (a, b, c) -> Switch (a, -c, b)
    for (int i = 0; i < 3; i++) out_g[i] = out_g[i] > 8.0f ? 8.0f : out_g[i] < -8.0f ? -8.0f : out_g[i];
    return true;
}
