// sshd-quest close-range quality options. See quality.h and sshd/docs/visual-stack.md.
#include "quality.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "settings.h"
#include <stdbool.h>
#include "hle.h"

enum { K_MIPBIAS, K_LOD, K_DRAWDIST, K_SHADOWRES, K_SSAA, K_GAMEFOV, K_N };
static const char *const k_name[K_N] = {"mip_bias", "lod", "draw_distance", "shadow_res", "ssaa", "game_fov"};
static const char *const k_env[K_N] = {"LARECOMP_MIP_BIAS", "LARECOMP_LOD", "LARECOMP_DRAW_DISTANCE", "LARECOMP_SHADOW_RES",
                                       "LARECOMP_SSAA", "LARECOMP_GAME_FOV"};
static char g_ini[K_N][48];

bool quality_ini(const char *key, const char *val) {
    for (int i = 0; i < K_N; i++)
        if (!strcmp(key, k_name[i])) { snprintf(g_ini[i], sizeof g_ini[i], "%s", val); return true; }
    return false;
}
void quality_ini_save(void *file) {
    FILE *f = file;
    for (int i = 0; i < K_N; i++) if (g_ini[i][0]) fprintf(f, "%s = %s\n", k_name[i], g_ini[i]);
}

static const char *opt(int i) {
    settings_load();
    const char *e = getenv(k_env[i]);
    if (e && *e) return e;
    return g_ini[i][0] ? g_ini[i] : NULL;
}

bool quality_ultra(void) {
    static int u = -1;
    if (u < 0) {
        settings_load();
        const char *v = getenv("LARECOMP_VISUAL");
        if (!v || !*v) v = g_settings.visual;
        u = !strcmp(v, "ultra");
        if (u) LOG("[quality] visual = ultra: aniso 16, lod max, draw distance x2, shadow maps x4, supersampling 1.5 (single keys override)\n");
    }
    return u;
}

// ------------------------------------------------------------------------------------------------ A/B cycle
// LARECOMP_Q_CYCLE=<from frame>:<frames per state> steps the live options through states from that present, so a shot of each state is
// the same moment of the scene: 0 game, 1 aniso 16, 2 game fov 110 (vertical), 3 aniso + fov, 4 draw distance x4 + aniso + fov, then it stays at 4
// (the draw distance cannot be taken back: actors keep the scaled value). "[qcycle]" lines give the draws per frame at the end of each state.
static long g_cyc_from = -2, g_cyc_per = 40;
extern uint64_t g_draws_total;
static int cyc_state(void) {
    if (g_cyc_from == -2) {
        g_cyc_from = -1;
        const char *e = getenv("LARECOMP_Q_CYCLE");
        if (e && sscanf(e, "%ld:%ld", &g_cyc_from, &g_cyc_per) >= 1 && g_cyc_per < 5) g_cyc_per = 40;
        if (g_cyc_from >= 0) LOG("[quality] A/B cycle from present %ld, %ld frames per state: game / aniso 16 / fov 110 / aniso + fov / + draw distance x4\n", g_cyc_from, g_cyc_per);
    }
    if (g_cyc_from < 0) return -1;
    extern uint64_t renderer_present_count(void);
    long t = (long)renderer_present_count() - g_cyc_from;
    if (t < 0) return -1;
    long s = t / g_cyc_per;
    return s > 4 ? 4 : (int)s;
}

int quality_aniso(void) {  // (not cached: the in-game menu changes g_settings.aniso)
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("LARECOMP_ANISO");
        env = e && *e ? (!strcmp(e, "game") ? 0 : atoi(e)) : -1;
        if (env > 0) LOG("[quality] anisotropic filtering %dx (LARECOMP_ANISO)\n", env >= 16 ? 16 : env);
    }
    int cs = cyc_state();
    if (cs >= 0) return cs == 1 || cs >= 3 ? 16 : g_settings.aniso;
    int v = env >= 0 ? env : g_settings.aniso;
    if (env < 0 && !v && quality_ultra()) v = 16;
    return v >= 16 ? 16 : v >= 8 ? 8 : v >= 4 ? 4 : v >= 2 ? 2 : 0;
}

float quality_mip_bias(void) {
    static float b = 1e9f;
    if (b > 1e8f) {
        const char *s = opt(K_MIPBIAS);
        b = s ? (float)atof(s) : 0.0f;
        if (b < -4.0f) b = -4.0f;
        if (b > 4.0f) b = 4.0f;
        if (b != 0) LOG("[quality] mip LOD bias %+.2f on mipmapped colour samplers\n", b);
    }
    return b;
}

int quality_lod(void) {
    static int l = -1;
    if (l < 0) {
        const char *s = opt(K_LOD);
        l = s ? (!strcmp(s, "max") ? 2 : !strcmp(s, "high") ? 1 : 0) : quality_ultra() ? 2 : 0;
    }
    return l;
}

#if defined(__ANDROID__)
static const float g_pc_default_draw = 1.0f;
#else
static const float g_pc_default_draw = 2.5f;   // PC remaster default (docs/remaster.md)
#endif   // (the PC default of the remaster is set where settings are defaulted: see quality_pc_defaults)
#if defined(__ANDROID__)
#define g_pc_default_shadow 1
#else
#define g_pc_default_shadow 4
#endif
float quality_draw_distance(void) {
    int cs = cyc_state();
    if (cs >= 0) return cs >= 4 ? 4.0f : 1.0f;
    static float d = -1;
    if (d < 0) {
        const char *s = opt(K_DRAWDIST);
        d = s ? (float)atof(s) : quality_ultra() ? 2.0f : g_pc_default_draw;
        if (d < 0.25f) d = 0.25f;
        if (d > 16.0f) d = 16.0f;
    }
    extern bool vfx_ab_baseline(void);   // vfx.c: the A/B schedule is in its baseline state (the whole remaster off, for the proof shots)
    return d != 1.0f && vfx_ab_baseline() ? 1.0f : d;
}

int quality_shadow_res(void) {
    static int r = -1;
    if (r < 0) {
        const char *s = opt(K_SHADOWRES);
        r = s ? atoi(s) : quality_ultra() ? 4 : getenv("LARECOMP_SSHD_PRESET_ACTIVE") ? 2 : g_pc_default_shadow;   // (the headset preset: 128 px)
        r = r >= 8 ? 8 : r >= 4 ? 4 : r >= 2 ? 2 : 1;
        if (r > 1) LOG("[quality] projected-shadow textures x%d\n", r);
    }
    return r;
}

float g_vrq_ssaa;  // test hook (device.c vrq_phases, LARECOMP_SSAA_AT): a frame-timed supersampling factor
float quality_ssaa(void) {
    if (g_vrq_ssaa >= 1.0f) return g_vrq_ssaa > 3.0f ? 3.0f : g_vrq_ssaa;
    static float s = -1;
    if (s < 0) {
        const char *o = opt(K_SSAA);
        s = o ? (float)atof(o) : quality_ultra() ? 1.5f : 1.0f;
        if (s < 1.0f) s = 1.0f;
        if (s > 3.0f) s = 3.0f;
        if (s > 1.0f) LOG("[quality] supersampling x%.2f of the internal resolution\n", s);
    }
    return s;
}

bool quality_game_fov(float *h, float *v) {
    int cs = cyc_state();
    if (cs >= 0) { if (cs < 2) return false; *h = 0, *v = 110; return true; }
    static int st = -1;
    static float fh, fv;
    if (st < 0) {
        st = 0;
        const char *s = opt(K_GAMEFOV);
        float a = 0, b = 0;
        if (s) {
            int n = sscanf(s, "%fx%f", &a, &b);
            if (n == 1) { b = a; a = 0; }  // a single number: the vertical angle, the horizontal follows the aspect
            if (n >= 1 && b > 10 && b < 170 && (a == 0 || (a > 10 && a < 175))) { fh = a; fv = b; st = 1; }
        }
    }
    if (st != 1) return false;
    *h = fh, *v = fv;
    return true;
}

float quality_texture_scale(uint32_t target, uint32_t samples, uint32_t flags, uint32_t w, uint32_t h) {
    int r = quality_shadow_res();
    if (r <= 1 || target != 1 || samples > 1 || !(flags & 8) || w != h || w < 32 || w > 256) return 1.0f;
    return (float)r;
}

// ------------------------------------------------------------------------------------------------ camera tick
static void dump(uint64_t obj) {
    static int done;
    const char *e = getenv("LARECOMP_Q_DUMP");
    extern uint64_t renderer_present_count(void);
    if (done || !e || (long)renderer_present_count() < atol(e)) return;
    done = 1;
    long before = getenv("LARECOMP_Q_DUMP_BEFORE") ? atol(getenv("LARECOMP_Q_DUMP_BEFORE")) : 0x400;
    LOG("[qdump] lookat %llx (main+%llx), %ld bytes before, 0x100 after\n", (unsigned long long)obj, (unsigned long long)(obj - MAIN_BASE), before);
    for (long o = -before; o < 0x100; o += 8) {
        uint64_t q = LD64(obj + o);
        if (!q) continue;
        float f0, f1;
        uint32_t lo = (uint32_t)q, hi = (uint32_t)(q >> 32);
        memcpy(&f0, &lo, 4), memcpy(&f1, &hi, 4);
        bool ptr = q > 0x7000000000ull && q < 0x7400000000ull;
        LOG("[qdump] %+5ld  %016llx  %12g %12g%s\n", o, (unsigned long long)q, f0, f1, ptr ? (q >= MAIN_BASE && q < MAIN_BASE + 0x2000000 ? "  <- main+" : "  <- ptr") : "");
    }
}

// ------------------------------------------------------------------------------------------------ game FOV
// Switch layout of dCamera_c (found in updateView, main+0xb65420: the LookAtCamera is passed as this+0x268, the camera's view
// is read from this+0xc0): mView = +0xc0 {mPosition +0xc0, mTarget +0xcc, mFov +0xd8, mTilt +0xdc}, mFrustum_c = +0xf0 (its near /
// far at +0x160 / +0x164). The active camera object is the pointer at main+0x2bf9958 (the actor cull test, main+0xdf9994, reads
// the frustum through it).
#define DC_LOOKAT 0x268
#define DC_FOV 0xd8
#define G_ACTIVE_CAMERA 0x2bf9958
void xr_fov_set_applied(float fovy);
float xr_fov_game_fovy(float aspect);

static void fov_tick(uint64_t obj) {
    float want_h, want_v;
    extern bool xr_fov_wanted(float *, float *);
    if (!xr_fov_wanted(&want_h, &want_v)) return;
    uint64_t dc = obj - DC_LOOKAT;
    static int checked;
    uint64_t active = LD64(MAIN_BASE + G_ACTIVE_CAMERA);
    if (!checked) { checked = 1; LOG("[quality] game_fov: LookAtCamera %llx -> dCamera_c %llx, active camera pointer %llx (%s)\n", (unsigned long long)obj,
                                     (unsigned long long)dc, (unsigned long long)active, active == dc ? "same" : "DIFFERENT: this camera is left alone"); }
    if (active != dc) return;
    float *fov = (float *)(uintptr_t)(dc + DC_FOV);
    if (!(*fov > 10.0f && *fov < 120.0f)) return;
    float aspect = 16.0f / 9.0f, p00, p11;
    uint64_t age;
    extern bool xr_eye_main_fov(float *, float *, uint64_t *);
    if (xr_eye_main_fov(&p00, &p11, &age) && p00 > 0.1f && p11 > 0.1f) aspect = p11 / p00;
    float want = xr_fov_game_fovy(aspect);
    static float last_game = -1;
    if (want > *fov) {  // (never narrower than the game's own)
        if (fabsf(*fov - last_game) > 0.01f || ENV("LARECOMP_Q_LOG")) LOG("[quality] game fovy %.2f -> %.2f degrees (wanted %.0f x %.0f at aspect %.3f)\n", *fov, want, want_h, want_v, aspect);
        last_game = *fov;
        *fov = want;
        xr_fov_set_applied(want);
    } else xr_fov_set_applied(0);
}

// ------------------------------------------------------------------------------------------------ draw distance
// dAcObjBase_c::preDraw (main+0xb114e0, x0 = the actor) tests the actor's bounding box against the frustum and against
// mCullingDistance (actor +0x23c, 8000 = 80 m by default, the stage's STIF value otherwise) through the cull function main+0xdf9ab4.
// A function-entry hook (fnprof.c: FN_ENTER) multiplies the field before the test, once per value (a table remembers the
// original and what we wrote, so the game's own changes to the field are kept and nothing compounds).
#define PREDRAW (MAIN_BASE + 0xb114e0ull)   // (not an absolute constant: Android places the guest window elsewhere)
#define ACTOR_CULL 0x23c
extern volatile int g_fnprof, g_fnprof_hooks;

// A table remembers, per actor, the game's own value and what we wrote, so the multiplier can change live (A/B cycles: x1 puts every actor back)
// and the game's own later changes to the field are kept (a value that is neither the remembered original nor our write is a new original).
typedef struct { uint64_t actor; uint32_t orig, wrote; } DdEnt;
#define DD_N 16384
static DdEnt g_dd[DD_N];
void quality_fn_hook(uint64_t a, uint64_t x0) {
    if (a != PREDRAW) return;
    float k = quality_draw_distance();
    uint32_t *c = (uint32_t *)(uintptr_t)(x0 + ACTOR_CULL);
    uint32_t bits = *c;
    uint32_t h = (uint32_t)((x0 >> 4) * 2654435761u) & (DD_N - 1);
    DdEnt *e = NULL;
    for (int i = 0; i < 16; i++) {
        DdEnt *t = &g_dd[(h + (uint32_t)i) & (DD_N - 1)];
        if (t->actor == x0) { e = t; break; }
        if (!t->actor && !e) e = t;
    }
    if (!e) return;
    if (e->actor != x0) { e->actor = x0; e->orig = bits; e->wrote = bits; }
    else if (bits != e->wrote && bits != e->orig) e->orig = bits, e->wrote = bits;   // (the game wrote it)
    float v;
    memcpy(&v, &e->orig, 4);
    if (!(v > 0.0f && v < 1e8f)) return;  // (negative = never draw, FLT_MAX = always: not ours)
    uint32_t nb = e->orig;
    if (k != 1.0f) { float n = v * k; memcpy(&nb, &n, 4); }
    if (nb != bits) {
        static int logged;
        if (logged < 12 || ENV("LARECOMP_Q_LOG")) { logged++; LOG("[quality] actor %llx cull distance %.0f -> %.0f\n", (unsigned long long)x0, v, v * k); }
        *c = nb;
    }
    e->wrote = nb;
}

// The entry hook costs a call per guest function entry (about 2.5x slower loading), so it is only on while a world camera is
// ticking (the LookAtCamera hook ran within the last 10 presents): not on the title, menus, movies and load screens.
static uint64_t g_last_tick;
static int g_hooks_wanted = -1;

static void cyc_stats(uint64_t frame) {
    static uint64_t last_total, last_frame;
    static double ema[8];
    int cs = cyc_state();
    if (cs < 0) return;
    uint64_t d = g_draws_total - last_total;
    if (frame == last_frame + 1) {
        long t = (long)frame - g_cyc_from;
        long in = t - (long)cs * g_cyc_per;  // frames into this state
        if (in == g_cyc_per - 1 || (cs == 4 && in % 60 == 59)) LOG("[qcycle] state %d (frame %llu): %llu draws in the last frame, aniso %d, draw distance x%.0f\n", cs,
                                                                   (unsigned long long)frame, (unsigned long long)d, quality_aniso(), quality_draw_distance());
    }
    (void)ema;
    last_total = g_draws_total, last_frame = frame;
}

void quality_frame(uint64_t frame) {
    cyc_stats(frame);
    if (g_hooks_wanted <= 0) return;
    bool in_world = g_last_tick && frame <= g_last_tick + 10;
    if (!in_world && g_fnprof_hooks) {
        g_fnprof_hooks = 0;
        if (!getenv("LARECOMP_FNPROF")) g_fnprof = 0;
    }
}

static void hooks_tick(void) {
    extern uint64_t renderer_present_count(void);
    if (g_hooks_wanted < 0) {
        g_hooks_wanted = quality_draw_distance() != 1.0f || cyc_state() >= 0 || g_cyc_from >= 0;
        if (g_hooks_wanted) LOG("[quality] draw distance x%.2f: actor culling distance scaled in dAcObjBase_c::preDraw (hook on while the world camera runs)\n", quality_draw_distance());
    }
    if (!g_hooks_wanted) return;
    g_last_tick = renderer_present_count();
    if (!g_fnprof_hooks) { g_fnprof_hooks = 1; g_fnprof = 1; }
}

void quality_camera_tick(uint64_t obj) {
    hooks_tick();
    dump(obj);
    fov_tick(obj);
}

// ------------------------------------------------------------------------------------------------ grass draw distance
// Skyloft's / Faron's grass is dTgMassObj_c's GrassModelData::draw(radius, fade distance, camera matrix): every blade of the loaded rooms is a display
// list call, distance-faded from 60 % of the fade distance (s1) to nothing at it, and culled beyond it (decomp d_t_mass_object.cpp). main+0xe7cf28 is that
// function (found by its Faron-woods constants -5200 / -5500 / -5900 / -6100; x0 = the GrassModelData, s0 = radius, s1 = fade distance, saved at sp+0x18).
// The wrapper scales s1. `grass_dist` / LARECOMP_GRASS_DIST: multiplier (1 = the game's; default: the draw distance's).
#define A_GRASS_DRAW (MAIN_BASE + 0xe7cf28ull)
static float quality_grass(void) {
    static float g = -1;
    if (g < 0) {
        const char *e = getenv("LARECOMP_GRASS_DIST");
        g = e && *e ? (float)atof(e) : -2.0f;
        if (g > 0 && g < 0.25f) g = 0.25f;
        if (g > 8.0f) g = 8.0f;
    }
    float k = g > 0 ? g : quality_draw_distance();
    extern bool vfx_ab_baseline(void);
    return g > 0 && vfx_ab_baseline() ? 1.0f : k;
}
static void grass_draw(Cpu *c) {
    float k = quality_grass();
    if (k != 1.0f) {
        float s1;
        memcpy(&s1, &c->v[1], 4);
        if (s1 > 0.0f && s1 < 1e7f) { s1 *= k; memcpy(&c->v[1], &s1, 4); }
        static int said;
        if (!said++) LOG("[quality] grass fade distance x%.2f (GrassModelData::draw)\n", k);
    }
    dispatch_lookup(A_GRASS_DRAW)(c);
}
void quality_boot(void) {
    extern bool g_is_skyward_100;
    static bool hooked;
    if (hooked || !g_is_skyward_100) return;
    hooked = true;
    hle_override(A_GRASS_DRAW, grass_draw, "quality_grass_draw");
}
