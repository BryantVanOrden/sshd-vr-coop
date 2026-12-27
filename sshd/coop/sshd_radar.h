/* sshd_radar.h - where the partner is, relative to me and my facing (header only, pure math, tested in tests/test_sshd_wire.c).
 * SSHD / Wii-era convention (right handed, Y up): a yaw of 0 faces +Z, forward = (sin yaw, cos yaw) in (x, z), and the angle grows toward +X.
 * Radar axes: out_right is the partner's offset to the right of my facing, out_fwd is ahead of it (both in game units), dist the flat distance. */
#ifndef SSHD_RADAR_H
#define SSHD_RADAR_H
#include <math.h>

static inline void sshd_radar_rel(const float self_pos[3], float self_yaw, const float other_pos[3], float *out_right, float *out_fwd, float *dist) {
    float dx = other_pos[0] - self_pos[0], dz = other_pos[2] - self_pos[2];
    float fx = sinf(self_yaw), fz = cosf(self_yaw);
    if (out_fwd) *out_fwd = dx * fx + dz * fz;
    if (out_right) *out_right = dz * fx - dx * fz;   /* right = forward x up = (-fz, fx) in (x, z): facing +Z, right is -X */
    if (dist) *dist = sqrtf(dx * dx + dz * dz);
}

/* The word for that place: "ahead" within 30 degrees of the view, "behind" beyond 150, else the side. prev = the last answer (-1: none): a border is
 * crossed only SSHD_RADAR_HYST degrees beyond it, so the word does not flicker. */
enum { SSHD_RADAR_AHEAD, SSHD_RADAR_RIGHT, SSHD_RADAR_LEFT, SSHD_RADAR_BEHIND };
#define SSHD_RADAR_HYST 4.0f
static inline int sshd_radar_dir(float right, float fwd, int prev) {
    const float a = atan2f(right, fwd) * 57.29578f, b = fabsf(a);
    const int side = a >= 0 ? SSHD_RADAR_RIGHT : SSHD_RADAR_LEFT;
    if (prev == SSHD_RADAR_AHEAD && b < 30 + SSHD_RADAR_HYST) return prev;
    if (prev == SSHD_RADAR_BEHIND && b > 150 - SSHD_RADAR_HYST) return prev;
    if (prev == side && b > 30 - SSHD_RADAR_HYST && b < 150 + SSHD_RADAR_HYST) return prev;
    return b <= 30 ? SSHD_RADAR_AHEAD : b > 150 ? SSHD_RADAR_BEHIND : side;
}
static inline const char *sshd_radar_word(int dir) {
    return dir == SSHD_RADAR_AHEAD ? "ahead" : dir == SSHD_RADAR_BEHIND ? "behind" : dir == SSHD_RADAR_LEFT ? "left" : "right";
}
#endif
