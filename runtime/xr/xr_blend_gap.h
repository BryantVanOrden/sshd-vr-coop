// sshd-quest VR: the "blend gap" of first person, as a pure function (unit test: sshd/tests/test_blend_gap.c).
// In a blend into or out of first person his body is hidden from blend 0.35 on and his hands are at the controllers from 0.9 on; in between, what he holds is hidden with him
// (xr_body.c). That may only last while the blend is RUNNING: the value must have changed within the last 30 presents, and the gap ends after the blend's own time plus one
// second whatever happens, so a blend stuck at a middle value (a pause, a loading, a cut) lets go.
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { float last_b; uint64_t changed, since; bool init; } XrBlendGap;
// in_window: first person, the arms rule wanted, not the game's aim mode; b: the blend now; now: the present count; blend_s: the blend's length in seconds
static inline bool xr_blend_gap_step(XrBlendGap *g, bool in_window, float b, uint64_t now, float blend_s) {
    if (!g->init || b != g->last_b) {
        if (g->init && now > g->changed + 30) g->since = 0;   // (it stood still and runs again: a new gap, with its own cap)
        g->last_b = b, g->changed = now, g->init = true;
    }
    if (!in_window || !(b >= 0.35f && b < 0.9f)) { g->since = 0; return false; }
    if (!g->since) g->since = now ? now : 1;
    uint64_t cap = 60 + (uint64_t)((blend_s > 0.0f ? blend_s : 0.0f) * 60.0f);
    return now <= g->changed + 30 && now <= g->since + cap;
}
