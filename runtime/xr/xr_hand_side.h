// sshd-quest: which side of the palm axis Link's thumb lies on, from a hand mesh's triangles. Pure: sshd/tests/test_hand_side.c.
// His hand pieces are rigid on the hand bone: fingers +x, thumb +y, and the palm is +z on a LEFT hand, -z on a RIGHT one. The surface centroid lies to the palm side on most
// shapes, but NOT on the F shapes (HandLF / HandRF, the fingers bent back: centroid z -2.66 / +2.66), so xr_body.c's centroid rule named the right F hand LEFT and drew it
// on top of the left one: no right hand while he holds a bottle. The thumb itself always lies on the palm side. Over all 28 hand shapes of al_hands / pl_hands (Alink.arc,
// the mean z of the surface with y over 0.6 of the largest y is +1.6 .. +3.0 on every left shape and -1.6 .. -3.0 on every right one.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

#define XR_HAND_THUMB_Y 0.6f   // the thumb's part of the mesh: y over this share of the largest y
#define XR_HAND_THUMB_Z 0.8f   // nearer to the middle plane than this: no answer

// pos: `count` positions (3 floats each, `stride` bytes apart), a triangle list. +1: the thumb (= the palm) is at +z (a left hand), -1: at -z (a right hand), 0: no answer.
static inline int xr_hand_thumb_z(const void *pos, uint32_t stride, uint32_t count) {
    const uint8_t *p = (const uint8_t *)pos;
    float ymax = 0;
    for (uint32_t i = 0; i < count; i++) { float v[3]; memcpy(v, p + (size_t)i * stride, sizeof v); if (v[1] > ymax) ymax = v[1]; }
    double sum = 0, area = 0;
    for (uint32_t t = 0; t + 2 < count; t += 3) {
        float a[3], b[3], c[3];
        memcpy(a, p + (size_t)t * stride, sizeof a), memcpy(b, p + (size_t)(t + 1) * stride, sizeof b), memcpy(c, p + (size_t)(t + 2) * stride, sizeof c);
        if ((a[1] + b[1] + c[1]) / 3.0f <= XR_HAND_THUMB_Y * ymax) continue;
        double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        double x[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        double ar = 0.5 * sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
        sum += ar * (a[2] + b[2] + c[2]) / 3.0, area += ar;
    }
    if (!(area > 1e-9)) return 0;
    double z = sum / area;
    return z > XR_HAND_THUMB_Z ? 1 : z < -XR_HAND_THUMB_Z ? -1 : 0;
}
