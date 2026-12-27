// When to ask the runtime for the GPU's boost level (XR_EXT_performance_settings), from the GPU's load. Pure: sshd/tests/test_xr_gpugov.c.
// Boost only when the load stays above 88 % for 2 s; back to sustained-high when it stays below 80 % for 10 s. In between: as it is.
#ifndef XR_GPUGOV_H
#define XR_GPUGOV_H
#include <stdbool.h>

typedef struct { bool boost; float above_s, below_s; } XrGpuGov;

// load_pct: the GPU's load over the last dt_s seconds (< 0: not known, both timers start over). true: the level changed (g->boost says to what).
static inline bool xr_gpugov_step(XrGpuGov *g, float load_pct, float dt_s) {
    g->above_s = load_pct > 88.0f ? g->above_s + dt_s : 0.0f;
    g->below_s = load_pct >= 0.0f && load_pct < 80.0f ? g->below_s + dt_s : 0.0f;
    bool was = g->boost;
    if (!g->boost && g->above_s >= 2.0f) g->boost = true;
    else if (g->boost && g->below_s >= 10.0f) g->boost = false;
    return was != g->boost;
}

// Holding the game's frames back while the GPU is too full for the headset's own compositor. Measured on the Quest 3 (Lanayru): at 91 to 93 % load the
// display keeps its 72 Hz, from 94 % on it falls to 59 to 66 Hz in bursts, which is judder in every direction the head turns, worse than a few game frames less.
// extra_ms is added to the present pacer's 16.7 ms (hle/framepace.c): at most 4.1 ms (48 fps), up 0.5 ms a second, down after 2 s with room by as
// much as fits (0.25 to 2 ms; a fixed 0.25 kept Faron and Lanayru at 52 to 58 fps for 10 to 25 s after an area's loading peak, with the load at 79 %).
#define XR_GPUPACE_MAX_MS 4.1f
typedef struct { float extra_ms, room_s; } XrGpuPace;

// Once a second: load_pct as above, loops = display frames a second made, hz = the display's rate (0: not known), drawing = the game gave eye pictures in that second
// (a loading screen's load says nothing about play). true: extra_ms changed.
static inline bool xr_gpupace_step(XrGpuPace *p, float load_pct, float loops, float hz, bool drawing, float dt_s) {
    float was = p->extra_ms;
    if (!drawing || load_pct < 0.0f) { p->room_s = 0.0f; return false; }
    bool drops = hz > 0.0f && loops < hz * 0.96f;
    if (load_pct >= 94.0f || (drops && load_pct >= 90.0f)) {
        p->room_s = 0.0f;
        p->extra_ms += 0.5f;
        if (p->extra_ms > XR_GPUPACE_MAX_MS) p->extra_ms = XR_GPUPACE_MAX_MS;
    } else {
        p->room_s = load_pct < 89.0f ? p->room_s + dt_s : 0.0f;
        if (p->room_s >= 2.0f && p->extra_ms > 0.0f) {
            // as much as the load leaves room for (a frame shortened by `step` raises the load in proportion; 88 % is the aim), 0.25 ms at least, 2 at most
            const float frame = 1000.0f / 60.0f + p->extra_ms;
            float step = frame - load_pct * frame / 88.0f;
            step = step < 0.25f ? 0.25f : step > 2.0f ? 2.0f : step;
            p->extra_ms -= step, p->room_s = 0.0f;
            if (p->extra_ms < 0.0f) p->extra_ms = 0.0f;
        }
    }
    return was != p->extra_ms;
}
#endif
