// First person, knocked down (actions 0x36 flung back, 0x37 lying and getting up): his head somersaults to within 8 units of the ground; the eye must not. Pure
// (unit test: sshd/tests/test_xr_knockdown.c). The eye is kept as an offset over HIS PLACE (he is flung some 800 units at 80..130 a present: a low pass on the world
// position, as the Fatal Blow's glide has, would leave the eye behind and show him flying): his place is followed 1:1, the offset moves at most XR_KNOCK_STEP a
// present and never lower than XR_KNOCK_FLOOR over his feet, nor than XR_KNOCK_FLOOR over the ground under the eye (a slope: the caller measures it). The horizon is held anyway (no pitch or roll of his is ever taken).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#define XR_KNOCK_FLOOR 40.0f
#define XR_KNOCK_STEP 6.0f
typedef struct { float off[3]; bool on; } XrKnock;
// once a present; eye: where the head would put the eye, over his place (changed while true is returned); down: his action is a knock-down;
// ground: the ground under the eye over his feet (0 on level floor or when not known)
static inline bool xr_knock_step(XrKnock *k, float eye[3], bool down, float ground) {
    float low = XR_KNOCK_FLOOR + (ground > 0.0f ? fminf(ground, 100.0f) : 0.0f);
    if (!k->on) {
        if (!down) { for (int i = 0; i < 3; i++) k->off[i] = eye[i]; return false; }   // (where the eye was before the hit)
        k->on = true;
    }
    float far2 = 0;
    for (int i = 0; i < 3; i++) {
        float want = i == 1 && eye[1] < low ? low : eye[i];
        float d = (want - k->off[i]) * (i == 1 ? 0.12f : 0.2f);
        d = fmaxf(-XR_KNOCK_STEP, fminf(XR_KNOCK_STEP, d));
        k->off[i] += d;
        far2 += (want - k->off[i]) * (want - k->off[i]);
    }
    if (!down && far2 < XR_KNOCK_STEP * XR_KNOCK_STEP) { k->on = false; for (int i = 0; i < 3; i++) k->off[i] = eye[i]; return false; }   // (back on his head)
    for (int i = 0; i < 3; i++) eye[i] = k->off[i];
    return true;
}
// A head sample taken while he was getting up must not teach the eye his standing height (xr_eyeheight.h keeps learning it while he stands, and a sample stays
// "fresh" for 0.3 s: the eye ended at 141..149 instead of where it had been). True: take no sample now. *down_ms: when he was last knocked down, 0 = never.
#define XR_KNOCK_STALE_MS 400
static inline bool xr_knock_stale(uint64_t *down_ms, uint64_t now_ms, bool down) {
    if (down) { *down_ms = now_ms; return false; }
    return *down_ms && now_ms - *down_ms < XR_KNOCK_STALE_MS;
}
