// sshd-quest: the slingshot's pouch and bands follow OUR hands. Pure: sshd/tests/test_sling.c.
// Why: the sling is skinned to bones that the game puts at Link's pulling hand (behind his cheek). The held item is drawn at the right controller, so the drawn bands ran off to
// the side (seen). The model (PLCompItem/EquipPachinkoA, 1284 vertices, 5 palette bones): bone 0 = fork and handle, with the bands' prong ends; bones 1..4 = pouch and
// the bands' pouch ends (bone 1's origin = the pouch's middle). Moving bones 1..4 by one vector stretches the bands, nothing else.
#pragma once
#include <math.h>
#include <stdbool.h>
#define XR_SLING_VERTS 1284u
#define XR_SLING_BONES 5u
// the middle between the two prong tips, in bone 0's frame (measured from the drawn model: tips at 25.2, 1.55, +-12.1)
static const float XR_SLING_MID[3] = {25.19f, 1.55f, 0.0f};
#define XR_SLING_REST 13.0f    // pouch this near the prongs' middle: as in the game (relaxed: 11.3)
#define XR_SLING_FULL 19.0f    // from here on fully ours; between the two it blends
#define XR_SLING_MAX 80.0f     // longest draw, and how far from the fork the other hand may be to take the pouch
#define XR_SLING_CONE 0.643f   // the other hand counts when it is within 50 degrees of "straight back" (cos)
#define XR_SLING_PULL 30.0f    // with nothing to hold the pouch, the longest draw straight back,
#define XR_SLING_FRONT 25.0f   // and shorter still so the pouch stays this far in front of the eyes (the game's own draw length ends behind them)

// fork = bone 0 (view space, row-major 3x4), pouch = the game's bone 1 origin (view), aim = the aim direction (view), other = the other controller (view) or NULL.
// The eyes are at the view's origin, looking down -z.
// delta = what to add to the translation of bones 1..4. Returns how much of it is ours (0: the game's sling, delta zero).
static inline float xr_sling_delta(const float fork[12], const float pouch[3], const float aim[3], const float *other, float delta[3]) {
    float mid[3], a[3] = {aim[0], aim[1], aim[2]}, to[3];
    delta[0] = delta[1] = delta[2] = 0;
    for (int r = 0; r < 3; r++) mid[r] = fork[r * 4] * XR_SLING_MID[0] + fork[r * 4 + 1] * XR_SLING_MID[1] + fork[r * 4 + 2] * XR_SLING_MID[2] + fork[r * 4 + 3];
    float al = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    float len = sqrtf((pouch[0] - mid[0]) * (pouch[0] - mid[0]) + (pouch[1] - mid[1]) * (pouch[1] - mid[1]) + (pouch[2] - mid[2]) * (pouch[2] - mid[2]));
    float k = (len - XR_SLING_REST) / (XR_SLING_FULL - XR_SLING_REST);
    if (!(al > 1e-6f) || !(k > 0)) return 0;
    if (k > 1) k = 1;
    if (len > XR_SLING_MAX) len = XR_SLING_MAX;
    for (int r = 0; r < 3; r++) a[r] /= al;
    float back = len < XR_SLING_PULL ? len : XR_SLING_PULL;
    if (a[2] < -0.01f) {   // drawing back comes towards the eyes
        float front = (-XR_SLING_FRONT - mid[2]) / -a[2];
        if (front < XR_SLING_REST) front = XR_SLING_REST;   // (a fork held at the face: no longer than relaxed)
        if (back > front) back = front;
    }
    for (int r = 0; r < 3; r++) to[r] = mid[r] - a[r] * back;
    if (other) {
        float v[3] = {other[0] - mid[0], other[1] - mid[1], other[2] - mid[2]}, d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (d > 1.0f && d <= XR_SLING_MAX && -(v[0] * a[0] + v[1] * a[1] + v[2] * a[2]) >= XR_SLING_CONE * d) to[0] = other[0], to[1] = other[1], to[2] = other[2];
    }
    for (int r = 0; r < 3; r++) delta[r] = k * (to[r] - pouch[r]);
    return k;
}
