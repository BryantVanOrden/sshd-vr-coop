// One controller sample per present for everything that is drawn at it (the fists, the sword's parts, the shield). Read at every draw, a new sample could arrive between two draws of
// one present and put the fist and the hilt in different places (PC, B400). Only the SAMPLE is kept: each draw still works it into the view with the camera of its own frame.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { float p[3], q[4], qa[4]; } XrHandSample;
typedef struct { uint64_t at; XrHandSample s; } XrHandLatch;   // (at: the present + 1; 0 = nothing kept)

// The sample for this present: the kept one, else `fresh` (read by the caller; NULL = no pose now), which is kept from then on.
static inline bool xr_hand_latch(XrHandLatch *l, uint64_t present, const XrHandSample *fresh, XrHandSample *out) {
    if (l->at == present + 1) { *out = l->s; return true; }
    if (!fresh) return false;
    l->s = *fresh, l->at = present + 1, *out = *fresh;
    return true;
}
