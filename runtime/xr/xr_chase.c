// sshd-quest VR: the Loftwing chase camera (see xr_chase.h).
#include "xr_chase.h"
#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_view.h"

#define OFF_PLAYER 0x1826ad0ull
#define OFF_ACTION 0x468ull       // dAcPy_c::mCurrentAction (u32)
#define ACTION_ON_BIRD 0x8au

static int g_init, g_mode = CHASE_CHASE, g_force, g_log;
static long g_force_at = -1, g_force_off = -1;  // LARECOMP_SSHD_FORCE_LOFTWING_AT=<frame>[:<frame>]: forced riding between those present frames
static float g_dist = 650, g_height = 220, g_ahead = 1000;

static void init(void) {
    g_init = 1;
    const char *m = getenv("LARECOMP_SSHD_LOFTWING");
    if (m && !strcmp(m, "screen")) g_mode = CHASE_SCREEN;
    else if (m && !strcmp(m, "game")) g_mode = CHASE_GAME;
    const char *f = getenv("LARECOMP_SSHD_FORCE_LOFTWING");
    g_force = f && atoi(f) != 0;
    const char *fa = getenv("LARECOMP_SSHD_FORCE_LOFTWING_AT");
    if (fa) { g_force_at = atol(fa); if (strchr(fa, ':')) g_force_off = atol(strchr(fa, ':') + 1); }
    const char *l = getenv("LARECOMP_SSHD_CHASE_LOG");
    g_log = l && atoi(l) != 0;
    if (getenv("LARECOMP_SSHD_CHASE_DIST")) g_dist = (float)atof(getenv("LARECOMP_SSHD_CHASE_DIST"));
    if (getenv("LARECOMP_SSHD_CHASE_HEIGHT")) g_height = (float)atof(getenv("LARECOMP_SSHD_CHASE_HEIGHT"));
    if (getenv("LARECOMP_SSHD_CHASE_AHEAD")) g_ahead = (float)atof(getenv("LARECOMP_SSHD_CHASE_AHEAD"));
    LOG("[xr_chase] Loftwing mode %s%s: chase %.0f behind, %.0f above, look %.0f ahead\n", g_mode == CHASE_CHASE ? "chase" : g_mode == CHASE_SCREEN ? "screen" : "game",
        g_force ? " (FORCED riding, test)" : "", g_dist, g_height, g_ahead);
}

// (reads of the game's memory: the render thread doing one is reported in its check mode, nvn/render_thread.h)
#include "../nvn/render_thread.h"
#define rd64(a) (rthr_live_note(a), rd64_(a))
#define rd32(a) (rthr_live_note(a), rd32_(a))
static uint64_t rd64_(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }

XrChaseMode xr_chase_mode(void) { if (!g_init) init(); return (XrChaseMode)g_mode; }

static _Atomic bool g_riding_seen;
bool xr_chase_riding_seen(void) { return atomic_load(&g_riding_seen); }
// riding for 4+ presents in a row (a one-frame action id while dismounting must not flick the camera)
bool xr_chase_riding(void) {
    if (!g_init) init();
    extern uint64_t renderer_present_count(void);
    static uint64_t last_frame = ~0ull;
    static int run;
    static bool riding;
    uint64_t now = renderer_present_count();
    if (now != last_frame) {  // (once per present)
        last_frame = now;
        bool r = false;
        float pos[3], yaw;
        if (xr_view_player(pos, &yaw)) {
            if (g_force || (g_force_at >= 0 && (long)now >= g_force_at && (g_force_off < 0 || (long)now < g_force_off))) r = true;
            else {
                uint64_t p = rd64(MAIN_BASE + OFF_PLAYER);
                r = rd32(p + OFF_ACTION) == ACTION_ON_BIRD;
            }
        }
        run = r ? (run < 100 ? run + 1 : run) : 0;
        bool nr = run >= 4;
        if (nr != riding && (g_log || nr)) LOG("[xr_chase] frame %llu: riding the Loftwing: %s\n", (unsigned long long)now, nr ? "yes" : "no");
        riding = nr;
        atomic_store(&g_riding_seen, nr);
    }
    return riding;
}

bool xr_chase_wants_screen(void) {
    return xr_chase_mode() == CHASE_SCREEN && xr_view_stereo() && xr_chase_riding();
}

// Heading: the horizontal direction Link moves in (the bird's), turned toward slowly; kept when he is (nearly) still.
bool xr_chase_camera(const float pos[3], const float at[3], float opos[3], float oat[3], float oup[3]) {
    (void)at;
    if (xr_chase_mode() != CHASE_CHASE || !xr_chase_riding()) return false;
    if (!xr_view_stereo() && !getenv("LARECOMP_SSHD_CHASE")) return false;
    float lp[3], ly;
    if (!xr_view_player(lp, &ly)) return false;
    // only the cameras that look at Link's world (within 30 m of him: not a map / menu-model camera)
    if (fabsf(pos[0] - lp[0]) > 3000 || fabsf(pos[1] - lp[1]) > 3000 || fabsf(pos[2] - lp[2]) > 3000) return false;
    extern uint64_t renderer_present_count(void);
    static uint64_t last_frame = ~0ull;
    static float last_lp[3], heading, hv;
    static bool have;
    uint64_t now = renderer_present_count();
    if (now != last_frame) {
        last_frame = now;
        if (!have) { heading = ly, hv = 0; memcpy(last_lp, lp, sizeof lp); have = true; }
        float dx = lp[0] - last_lp[0], dz = lp[2] - last_lp[2], sp = sqrtf(dx * dx + dz * dz);
        memcpy(last_lp, lp, sizeof lp);
        if (sp > 0.5f && sp < 2000.0f) {  // (a jump of more than 20 m in a frame is a warp, not flight)
            float want = atan2f(dx, dz), d = want - heading;
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            float step = d * 0.04f;                  // about 0.4 s to settle
            if (step > 0.03f) step = 0.03f;          // at most ~100 degrees a second
            if (step < -0.03f) step = -0.03f;
            heading += step;
            hv = sp;
        } else if (sp >= 2000.0f) heading = ly;
        if (g_log && now % 30 == 0) LOG("[xr_chase] f%llu heading %.2f rad speed %.1f/frame\n", (unsigned long long)now, heading, hv);
    }
    float fx = sinf(heading), fz = cosf(heading);
    opos[0] = lp[0] - fx * g_dist, opos[1] = lp[1] + g_height, opos[2] = lp[2] - fz * g_dist;
    oat[0] = lp[0] + fx * g_ahead, oat[1] = opos[1], oat[2] = lp[2] + fz * g_ahead;   // level: the headset gives the pitch (a camera tilted down tilted the whole world)
    oup[0] = 0, oup[1] = 1, oup[2] = 0;
    return true;
}
