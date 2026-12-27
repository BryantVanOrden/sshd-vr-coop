// Where a flat picture hangs, from a head pose (OpenXR axes: +x right, +y up, -z forward; q = x,y,z,w). Pure, header only: the stream client's flat screen,
// the compute's reference heading, and sshd/tests/test_screen_place.c.
#pragma once
#include <math.h>

static inline void xr_place_rotate(const float q[4], const float v[3], float o[3]) {
    const float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + q[1] * t[2] - q[2] * t[1];
    o[1] = v[1] + q[3] * t[1] + q[2] * t[0] - q[0] * t[2];
    o[2] = v[2] + q[3] * t[2] + q[0] * t[1] - q[1] * t[0];
}
// The head's heading about +y. Taken from its right ear axis, which pitching does not turn: the forward axis' azimuth jumps by 180 degrees once the head is
// past straight down (or up), and what was placed with it showed upside down (a resting headset). A head on its side (the ear axis near the
// vertical) has nothing level there: the forward axis then.
static inline float xr_place_heading(const float q[4]) {
    const float x[3] = {1, 0, 0}, z[3] = {0, 0, -1};
    float r[3], f[3];
    xr_place_rotate(q, x, r);
    if (r[0] * r[0] + r[2] * r[2] > 0.25f) return atan2f(-r[2], r[0]);
    xr_place_rotate(q, z, f);
    return atan2f(-f[0], -f[2]);
}
// The screen's pose `dist` m from the head (p): upright at head height in the head's heading; looking well up or down (or past the vertical) it goes where
// they look, turned with the head, as the start menu does.
static inline void xr_place_screen(const float q[4], const float p[3], float dist, float out_q[4], float out_p[3]) {
    const float y[3] = {0, 1, 0}, z[3] = {0, 0, -1};
    float u[3], f[3];
    xr_place_rotate(q, y, u);
    xr_place_rotate(q, z, f);
    if (fabsf(f[1]) <= 0.5f && u[1] > 0) {
        const float yaw = xr_place_heading(q);
        out_q[0] = 0, out_q[1] = sinf(yaw * 0.5f), out_q[2] = 0, out_q[3] = cosf(yaw * 0.5f);
        out_p[0] = p[0] - sinf(yaw) * dist, out_p[1] = p[1], out_p[2] = p[2] - cosf(yaw) * dist;
        return;
    }
    for (int i = 0; i < 4; i++) out_q[i] = q[i];
    for (int i = 0; i < 3; i++) out_p[i] = p[i] + f[i] * dist;
}
// A screen that was placed earlier and is about to be shown: place it again? Always when the head would see it standing on its head; and when it is being
// opened (a menu, the map) while the head looks well up or down, or after it was hung tilted for a head that did: it then goes where they look now.
static inline int xr_place_again(const float screen_q[4], const float q[4], int opening);
// Would the head (q) see the screen (screen_q) standing on its head? Then it is placed again.
/* is a point within about 50 degrees of where the head looks? */
static inline int xr_place_visible(const float at[3], const float head_q[4], const float head_p[3]) {
    const float x = head_q[0], y = head_q[1], z = head_q[2], w = head_q[3];
    const float f[3] = {-2 * (x * z + w * y), -2 * (y * z - w * x), -(1 - 2 * (x * x + y * y))};
    const float d[3] = {at[0] - head_p[0], at[1] - head_p[1], at[2] - head_p[2]};
    const float l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    return l < 1e-4f || (f[0] * d[0] + f[1] * d[1] + f[2] * d[2]) / l > 0.64f;
}
static inline int xr_place_inverted(const float screen_q[4], const float q[4]) {
    const float y[3] = {0, 1, 0};
    float a[3], b[3];
    xr_place_rotate(screen_q, y, a);
    xr_place_rotate(q, y, b);
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] < -0.1f;
}
static inline int xr_place_again(const float screen_q[4], const float q[4], int opening) {
    if (xr_place_inverted(screen_q, q)) return 1;
    if (!opening) return 0;
    const float y[3] = {0, 1, 0}, z[3] = {0, 0, -1};
    float u[3], f[3];
    xr_place_rotate(screen_q, y, u);
    xr_place_rotate(q, z, f);
    return fabsf(f[1]) > 0.5f || u[1] < 0.95f;
}
