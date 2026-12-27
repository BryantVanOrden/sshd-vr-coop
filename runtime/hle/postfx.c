// The game's own post-effect programs, switched from the game side (no draw skipping): "Painterly blur" and "Bloom".
//
// The post-process manager loads its screen programs by name at boot (main+0xe2d0a0; the name / program table is at
// main+0x1772e70, 30 entries of 16 bytes: Blit_*, DebugHUD, Paint_NearFar, Paint_Far, Paint_Bypass, Paint_Constant,
// Paint_Constant_NewKernel, Paint_NearFarDebug, Paint_FarDebug, BloomMask_Default, BloomMask_Custom, TimeArea_*,
// Downsample_Depth, Particle_Composite, Sobel_Filter, Dof_FogToAlpha, Dof_MaskNear, GaussianBlur_Vertical / _Horizontal)
// into an array of {program*, loaded flag} at main+0x56e3af8, indexed the same way. The game picks the entry of the
// effect it wants each frame. "Paint" is the painterly (watercolour) softening of the picture; Paint_Bypass (index 13)
// is the variant with the effect off. Pointing the other Paint entries at the bypass program turns the painterly
// look off at the source; restoring the saved originals turns it back on. Live, per frame (qol_tick).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"

#define POST_ARRAY (MAIN_BASE + 0x56e3af8ull)
#define POST_N 30
#define PAINT_BYPASS 13

static uint64_t g_orig[POST_N][2];   // the game's own entries (program, flag)
static bool g_have[POST_N];
static uint64_t g_set[POST_N][2];    // what we wrote last (to tell a fresh load from our own write)
static bool g_set_valid[POST_N];
static int g_logged;
RT_ON_RESET(postfx_reset) { memset(g_have, 0, sizeof g_have); memset(g_set_valid, 0, sizeof g_set_valid); g_logged = 0; }

static const char *const NAMES[POST_N] = {
    "Blit_RGBA", "Blit_RA00", "Blit_GB00", "Blit_B000", "Blit_A000", "Blit_RGB1", "Blit_IA", "Blit_Z_HML1", "Blit_Z_ML11",
    "Blit_Z_L111", "DebugHUD", "Paint_NearFar", "Paint_Far", "Paint_Bypass", "Paint_Constant", "Paint_Constant_NewKernel",
    "Paint_NearFarDebug", "Paint_FarDebug", "BloomMask_Default", "BloomMask_Custom", "TimeArea_StencilToAlpha",
    "TimeArea_DrawEdges", "TimeArea_BlitInside", "Downsample_Depth", "Particle_Composite", "Sobel_Filter", "Dof_FogToAlpha",
    "Dof_MaskNear", "GaussianBlur_Vertical", "GaussianBlur_Horizontal"};

// target[i]: -1 = the game's own program, else the index whose program is used instead
static void apply(const int *target, uint64_t now) {
    for (int i = 0; i < POST_N; i++) {
        uint64_t a = POST_ARRAY + (uint64_t)i * 16;
        uint64_t cur[2] = {LD64(a), LD64(a + 8)};
        if (!cur[0]) continue;  // (not loaded yet)
        if (!g_set_valid[i] || cur[0] != g_set[i][0]) { memcpy(g_orig[i], cur, 16); g_have[i] = true; g_set_valid[i] = false; }  // the game's own
    }
    for (int i = 0; i < POST_N; i++) {
        if (!g_have[i]) continue;
        int t = target[i];
        const uint64_t *want = (t < 0 || t >= POST_N || !g_have[t]) ? g_orig[i] : g_orig[t];
        uint64_t a = POST_ARRAY + (uint64_t)i * 16;
        if (LD64(a) != want[0]) LOG("[postfx] f%llu entry %d %s -> %s\n", (unsigned long long)now, i, NAMES[i], want == g_orig[i] ? "its own program" : NAMES[t]);
        ST64(a, want[0]);
        ST64(a + 8, want[1]);
        memcpy(g_set[i], want, 16);
        g_set_valid[i] = true;
    }
}

// LARECOMP_POST_ALIAS_AT="from-to:i=j,i=j;from-to:..." (research): between those present frames entry i uses entry j's program
static int parse_windows(uint64_t now, int *target) {
    static const char *spec;
    static int init;
    if (!init) { init = 1; spec = getenv("LARECOMP_POST_ALIAS_AT"); }
    if (!spec) return 0;
    int any = 0;
    for (const char *p = spec; *p;) {
        unsigned long long a, b;
        int n = 0;
        if (sscanf(p, "%llu-%llu:%n", &a, &b, &n) != 2 || !n) break;
        p += n;
        bool on = now >= a && now < b;
        while (*p && *p != ';') {
            int i, j, m = 0;
            if (sscanf(p, "%d=%d%n", &i, &j, &m) != 2) { p++; continue; }
            p += m;
            if (on && i >= 0 && i < POST_N) { target[i] = j; any = 1; }
            if (*p == ',') p++;
        }
        if (*p == ';') p++;
    }
    return any;
}

void postfx_tick(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    static int env_paint = -1;  // LARECOMP_PAINTERLY=0/1: test override
    if (env_paint < 0) { const char *e = getenv("LARECOMP_PAINTERLY"); env_paint = e ? atoi(e) != 0 : 2; }
    bool painterly = env_paint == 2 ? g_settings.painterly : env_paint;
    int target[POST_N];
    for (int i = 0; i < POST_N; i++) target[i] = -1;
    if (!painterly)
        for (int i = PAINT_BYPASS - 2; i <= PAINT_BYPASS + 4; i++)
            if (i != PAINT_BYPASS) target[i] = PAINT_BYPASS;
    parse_windows(now, target);
    apply(target, now);
    if (!g_logged && now > 900) {
        g_logged = 1;
        for (int i = 0; i < POST_N; i++) LOG("[postfx] entry %2d %-26s program %llx flag %llx\n", i, NAMES[i], (unsigned long long)LD64(POST_ARRAY + i * 16ull), (unsigned long long)LD64(POST_ARRAY + i * 16ull + 8));
    }
}

// Bloom mode for the renderer (runtime/nvn/vulkan/exec.c draw_): LARECOMP_BLOOM=0/1/2 overrides the setting
int bloom_mode(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_BLOOM"); env = e ? atoi(e) : -1; }
    {   // LARECOMP_BLOOM_AT="from-to:mode;from-to:mode" (test): the mode between those present frames
        static const char *spec;
        static int init;
        if (!init) { init = 1; spec = getenv("LARECOMP_BLOOM_AT"); }
        extern uint64_t renderer_present_count(void);
        uint64_t now = renderer_present_count();
        for (const char *p = spec; p && *p;) {
            unsigned long long a, b; int m, n = 0;
            if (sscanf(p, "%llu-%llu:%d%n", &a, &b, &m, &n) != 3) break;
            if (now >= a && now < b) return m;
            p += n;
            while (*p == ';') p++;
        }
    }
    return env >= 0 ? env : g_settings.bloom;
}
