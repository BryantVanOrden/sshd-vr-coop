// The Zelda skin of the second Link (P2), in the renderer. See zelda_skin.h and sshd/docs/zelda-skin.md.
//
// SSHD draws skinned meshes with a bone palette in the vertex stage's constant buffers 3 / 4 / 5 (3x4 row-major matrices, one per matrix id, already
// multiplied by the main camera's view; 4 and 5 are the rotation parts) and one u32 matrix id per vertex (runtime/xr/xr_body.c). Link's and Zelda's rigs are both
// T-posed, +Y up, facing +Z, 153 high, so a retarget is a fixed matrix per Zelda matrix id (sshd/tools/zelda_skin/make_retarget.py):
//     P'_j = sum_i w_i * P_link[m_i] * N_ij        (P_link = the live palette entry of one of Link's 19 bones with a palette matrix)
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "coop_sshd.h"
#include "sshd_wire.h"
#include "../xr/xr_view.h"
#include "coop_skin.h"
#include "zskin_own.h"
#include "coop_head.h"
#include <stdatomic.h>
#include "partner_link.h"
#include "zelda_skin.h"
#include "../xr/xr_arm_pose.h"
bool xr_fp_eye_world(float eye[3]);
bool xr_fp_view_heading(float *heading);

extern uint64_t renderer_present_count(void);

#define NLINK COOP_SKIN_NLINK   // Link's palette matrices 0..18 are his bones (backbone2, head, armL1, armL2, armR1, armR2, waist, legL1, ...)
#define LINK_WAIST 6
#define MAXN 512

static int g_on = -1;
static int g_log_at = -1, g_hide = 1, g_recolor;   // g_recolor: LARECOMP_P2_SKIN=recolor, the fallback: P2 stays Link, tinted warm pink (per-draw fragment tint, no Zelda meshes)
static float g_near = 100.0f;   // horizontal radius around P2's waist in which a skinned draw belongs to P2 / her skin

// ---------------------------------------------------------------------------------------------------------------- the main view (as xr_body.c: the 3x4 at +16 floats shared by most perspective draws)
static struct { float v[12]; int n; } g_vc[6];
static uint64_t g_vc_frame;
static float g_vmain[12];
static bool g_vmain_ok;
static bool unit_rows(const float *V) {
    for (int r = 0; r < 3; r++) if (fabsf(V[r * 4] * V[r * 4] + V[r * 4 + 1] * V[r * 4 + 1] + V[r * 4 + 2] * V[r * 4 + 2] - 1) > 2e-3f) return false;
    return true;
}
static void view_note(const uint64_t *slots, uint64_t frame) {
    if (frame != g_vc_frame) {
        int b = 0;
        for (int i = 1; i < 6; i++) if (g_vc[i].n > g_vc[b].n) b = i;
        if (g_vc[b].n >= 3) memcpy(g_vmain, g_vc[b].v, sizeof g_vmain), g_vmain_ok = true;
        memset(g_vc, 0, sizeof g_vc);
        g_vc_frame = frame;
    }
    if (!slots[0] || slots[1] < 112) return;
    const float *u = (const float *)(uintptr_t)slots[0];
    if (!(fabsf(u[12]) < 1e-3f && fabsf(u[13]) < 1e-3f && fabsf(u[14] + 1) < 1e-3f && fabsf(u[15]) < 1e-3f && fabsf(u[0]) > 0.1f) || !unit_rows(u + 16)) return;
    for (int i = 0; i < 6; i++) if (g_vc[i].n && !memcmp(g_vc[i].v, u + 16, 48)) { g_vc[i].n++; return; }
    for (int i = 0; i < 6; i++) if (!g_vc[i].n) { memcpy(g_vc[i].v, u + 16, 48), g_vc[i].n = 1; return; }
}
// The game's own camera (3x4 rows at main+0x5b30e78, the matrix the bone palettes are multiplied by: what the pose replay uses, exec_pose.inc pose_view), copied once per presented frame.
// The vote below (the scene-block view most draws of the frame share) is only the fallback: in Skyloft (F000) the most common one is another view (same rotation, another origin: the far
// scenery), which put every position thousands of units off, so the partner's bones were never taken and her NPC was never even made (two-instance run).
static const float *view_main_vote(void);
static const float *view_main(void) {
    static uint64_t frame = ~0ull, good;
    static float v[12];
    static bool ok;
    const uint64_t now = renderer_present_count();
    if (now != frame) {
        float t[12];
        frame = now;
        { extern const float *xr_view_game_cam(void); memcpy(t, xr_view_game_cam(), sizeof t); }   // (one copy: the game thread may be writing it)
        if (unit_rows(t)) {
            memcpy(v, t, sizeof v), good = now, ok = true;
            static int told;
            const float *o = view_main_vote();
            if (o && told < 4 && (fabsf(o[3] - v[3]) > 5 || fabsf(o[7] - v[7]) > 5 || fabsf(o[11] - v[11]) > 5)) { told++; LOG("[zskin] f%llu: the frame's most common view is not the camera (translation %.0f %.0f %.0f vs the camera's %.0f %.0f %.0f): the camera is used\n", (unsigned long long)now, o[3], o[7], o[11], v[3], v[7], v[11]); }
        }
    }
    if (ok && now - good < 90) return v;
    return view_main_vote();
}
static const float *view_main_vote(void) {
    int b = 0;
    for (int i = 1; i < 6; i++) if (g_vc[i].n > g_vc[b].n) b = i;
    if (g_vc[b].n >= 3) return g_vc[b].v;
    return g_vmain_ok ? g_vmain : NULL;
}

// ---------------------------------------------------------------------------------------------------------------- per draw
static struct {   // P2's Link, last captured body palette: world matrices of his 19 bones
    float W[NLINK][12];
    float waist[3], pos[3];
    uint64_t frame;
    bool ok;
} g_tg[2];
// Two targets: [0] the partner (pose replay / P2), [1] the LOCAL player when she appears as Zelda (her own Link's bones; see zskin_self_on). g_ti = the one the current draw belongs to.
static int g_ti;
#define g_p2 g_tg[g_ti]
static struct {   // what the current draw is (set by zskin_draw, used by zskin_patch_cbuf)
    int mode;          // 0 nothing, 1 retarget as model `model`
    int model;
    uint64_t addr, size;
    uint64_t frame;
    float V[12];
    float out[MAXN * 12];
    bool ready;
    uint32_t n;
    float med_before[3];
} g_cur;
static bool g_cur_tint;
// Her RIGID pieces (a polygon bound to one node is drawn without a palette: its model-view is in constant buffer 0 at float 16, its rotation again in buffer 1 at float 24, as exec_pose.inc
// found for Link's): the bracelet on a wrist, a piece on her head. They hang on her NPC's own node, so they are told by their matrix being that node's (taken from her body palette, where a
// node's id holds its world matrix) and get the node's retargeted matrix. An earlier version only hid them while the puppet stood within 60 units of the partner, and left them floating otherwise.
enum { ZN_MAX = 28 };   // her body's node matrix ids 0..27 (Hip .. StoleC); the bracelet polygon is bound to ElbowL (19)
static struct { float W[ZN_MAX + 1][12]; uint32_t n; uint64_t frame, face_frame; } g_own2[2];
#define g_own g_own2[g_ti]   // her own node world matrices, from her last big body draw; [ZN_MAX] = her face model's node 0 (the eyeballs, 144 vertices, are rigid on it)
static struct { float mv[12], orig[12]; uint64_t addr; bool keep1; } g_rig;
static unsigned g_stat_rigid, g_ask, g_done;
// Why she is not drawn: counted on every refusing path, told while the partner should look like Zelda and no piece of hers has been retargeted for a while (replay_piece).
static struct { unsigned skinned, noview, otherpass, not_hers, no_bones, shown; float miss[3], miss_d; unsigned miss_n, miss_verts; } g_why;
static struct { float mv[12]; uint64_t addr; bool on; } g_b0;   // the current skinned piece's buffer-0 matrix, moved with it
static struct { float own[12], rel[12]; uint64_t frame, rel_frame; } g_eye3[2][2];
#define g_eye g_eye3[g_ti][g_pass]   // her eyeballs: own world matrix, and their place on her head   // her hair's root this frame: her own world matrix, and its retargeted matrix (view space)
static uint64_t g_main_rt;   // width << 32 | height of the render target the main pass draws to
static uint64_t g_zdraw2[2];
#define g_zdraw_frame g_zdraw2[g_ti]   // last present frame a Zelda piece got a retargeted palette (the replay then skips the partner's Link body pieces)
static unsigned g_stat_p2cap, g_stat_hidden, g_stat_zdraw, g_stat_other, g_stat_otherpass;
// matrix conventions, detected from the data: Link's palette entry of a bone is its world matrix W (waist about 103 above his feet) or the skin matrix W * invbind (waist at his feet);
// Zelda's single-node entries likewise (her Hip about 97 above her feet = node-local vertices, W; at her feet = model-space vertices, skin matrix)
static int g_link_k = -1, g_z_local = -1;

static bool plausible_range(uint64_t a, uint64_t n) { return a >= GUEST_LO && n && a + n < GUEST_HI; }
static uint32_t rd_u32(uint64_t a) { return *(const volatile uint32_t *)(uintptr_t)a; }
static int cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }

// matrix ids the draw's vertices use (sampled); returns the count (0 = unreadable)
static int used_ids(const XrBodyDraw *d, uint16_t *ids, int cap, uint32_t nmat) {
    uint64_t base = d->a[0].base, off = d->a[0].off, stride = d->a[0].stride;
    if (!stride || !plausible_range(base, d->a[0].size)) return 0;
    uint64_t first = d->first, count = d->count;
    if (d->indexed) {   // Zelda's big meshes are indexed draws: the matrix id of vertex idx + base_vertex
        if (!d->iaddr || (d->itype != 1 && d->itype != 2) || !plausible_range(d->iaddr, count * d->itype * 2)) return 0;
        first = 0;
    } else if ((first + count) * stride > d->a[0].size) return 0;
    static uint8_t seen[MAXN];
    memset(seen, 0, sizeof seen);
    int n = 0;
    uint64_t step = count > 3000 ? count / 3000 : 1;
    for (uint64_t v = 0; v < count; v += step) {
        uint64_t vi = first + v;
        if (d->indexed) {
            int64_t ix = d->itype == 1 ? *(const volatile uint16_t *)(uintptr_t)(d->iaddr + v * 2) : *(const volatile uint32_t *)(uintptr_t)(d->iaddr + v * 4);
            ix += d->base_vertex;
            if (ix < 0 || (uint64_t)(ix + 1) * stride > d->a[0].size) return 0;
            vi = (uint64_t)ix;
        }
        uint32_t id = rd_u32(base + vi * stride + off);
        if (id >= nmat || id >= MAXN) return 0;
        if (!seen[id]) { seen[id] = 1; if (n < cap) ids[n++] = (uint16_t)id; }
    }
    return n;
}

// fingerprints of Link's skinned draws (palette size, vertex count, distinct ids, first id), learned from Link 1 while P2 does not exist: anything else near P2 is Zelda's
static uint64_t g_fp[256];
static uint64_t fp_key(uint32_t n, uint32_t count, int ni, int first) { (void)ni; (void)first; return ((uint64_t)n << 40) ^ ((uint64_t)count << 8) ^ 0x8000000000000000ull; }   // (palette size, vertex count: what the replay hook knows too)
static void fp_add(uint64_t k) { for (int i = 0; i < 256; i++) { uint32_t h = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 56); uint32_t j = (h + i) & 255; if (g_fp[j] == k) return; if (!g_fp[j]) { g_fp[j] = k; return; } } }
static bool fp_has(uint64_t k) { for (int i = 0; i < 256; i++) { uint32_t h = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 56); uint32_t j = (h + i) & 255; if (g_fp[j] == k) return true; if (!g_fp[j]) return false; } return false; }
// Zelda's pieces by (palette size, vertex count), measured on the puppet (present frame 16801 of a test run); other pieces with 100+ matrices are her body
static const struct { uint32_t n, verts; const char *model; } g_zpieces[] = {
    {6, 795, "Zelda_handL"}, {9, 795, "Zelda_handR"}, {26, 1620, "Zelda_hair"}, {26, 12, "Zelda_body"}, {27, 1710, "Zelda_face"},   // (26, 12): the body's right wrist (ElbowR 24 / HandR 25), not hair
    {176, 4848, "Zelda_body"}, {24, 132, "Zelda_face"}, {25, 132, "Zelda_face"},   // her EYES (face polygons 1 / 2: 44 triangles each, matrix ids up to 23 / 24). Given the BODY table: ids 0, 1, 7-12, 23, 24 = Hip, LegL,
                                                         // skirt, ArmR, ElbowR, so each eye was pulled into flat skin-coloured triangles between her hip and her right arm: the last of the "rod"
    {8, 114, "Zelda_body"}, {21, 15, "Zelda_body"}, {178, 840, "Zelda_body"},
};

// median world position of the used bones: x, y, z
static bool median_pos(const float *V, const float *pal, const uint16_t *ids, int n, float *out) {
    float xs[MAXN], ys[MAXN], zs[MAXN];
    int k = 0;
    for (int i = 0; i < n; i++) {
        float w[3];
        coop_skin_world_pos(V, pal + ids[i] * 12, w);
        if (!isfinite(w[0] + w[1] + w[2])) continue;
        xs[k] = w[0], ys[k] = w[1], zs[k] = w[2]; k++;
    }
    if (!k) return false;
    qsort(xs, k, 4, cmpf), qsort(ys, k, 4, cmpf), qsort(zs, k, 4, cmpf);
    out[0] = xs[k / 2], out[1] = ys[k / 2], out[2] = zs[k / 2];
    return true;
}

// Whose draws are hers (zskin_own.h): the game thread publishes our own actors' world matrices; a draw is touched only with its model's root on one of them.
static ZownPuppet g_pup[ZOWN_PUPPETS];
static _Atomic uint64_t g_pup_seen[ZOWN_PUPPETS], g_pup_wanted[ZOWN_PUPPETS], g_pup_bones;   // last frame her body was drawn / she ought to be on screen / the partner's bones were taken
void zskin_puppet_publish(int which, const float *mtx) {
    if (which < 0 || which >= ZOWN_PUPPETS) return;
    if (mtx) zown_publish(&g_pup[which], mtx); else zown_gone(&g_pup[which]);
}
uint64_t zskin_puppet_seen(int which) { return atomic_load(&g_pup_seen[which]); }
bool zskin_puppet_lost(int which, uint64_t made) {   // she is made, the partner is on screen, and her body has not been drawn for a while (zskin_own.h)
    const uint64_t wanted = atomic_load(&g_pup_wanted[which]);
    return zown_lost(renderer_present_count(), made, atomic_load(&g_pup_seen[which]), wanted, which ? wanted : atomic_load(&g_pup_bones));
}
static _Atomic bool g_pup_away;
void zskin_puppet_away(bool away) { atomic_store(&g_pup_away, away); }

static int g_p2mode;      // LARECOMP_COOP_AVATAR=link2 + LARECOMP_P2_SKIN=zelda|recolor: the second Link actor path
static bool g_mesh_env;   // the pose-replay path: Zelda's NPC draws get the partner's bones (LARECOMP_COOP_SKIN_MESH=0 turns it off)
static float g_part_pos[3]; static _Atomic uint64_t g_part_frame;   // the partner's feet in the world as of the last replayed body piece (zskin_partner_world)
static void init(void) {
    const char *e = getenv("LARECOMP_P2_SKIN"), *c = getenv("LARECOMP_COOP_AVATAR"), *m = getenv("LARECOMP_COOP_SKIN_MESH");
    g_recolor = e && !strcmp(e, "recolor");
    g_p2mode = e && (!strcmp(e, "zelda") || g_recolor) && c && (!strcmp(c, "link2") || !strcmp(c, "zelda-link"));
    g_mesh_env = !(m && !strcmp(m, "0")) && !g_p2mode;
    g_on = 0;
    if (!g_p2mode && !g_mesh_env) return;
    const char *t = getenv("LARECOMP_ZELDA_SKIN_TABLE");
    if (!t) t = getenv("LARECOMP_P2_SKIN_TABLE");
    // The table is made by sshd/tools/zelda_skin/make_retarget.py from the player's own romfs (never in git) and lives in the data folder: <data root>/zelda_skin/retarget.bin
    // (Android: the app's files folder, adb push it there), or work/zelda_skin/ in a source checkout.
    char cand[1024];
    bool loaded = false;
    if (g_recolor) g_hide = 0;
    else {
        if (t) loaded = coop_skin_load(t);
        if (!loaded) { snprintf(cand, sizeof cand, "%s/zelda_skin/retarget.bin", rt_data_root()); loaded = access(cand, 0) == 0 && coop_skin_load(cand); }
        if (!loaded) loaded = access("zelda_skin/retarget.bin", 0) == 0 && coop_skin_load("zelda_skin/retarget.bin");
        if (!loaded) loaded = access("work/zelda_skin/retarget.bin", 0) == 0 && coop_skin_load("work/zelda_skin/retarget.bin");
        if (!loaded) {
            // Say why: on Android a folder pushed by adb belongs to the shell user, and the app cannot enter it until it is chmod 777 (the file 666): that looked like "no table" on both headsets.
            snprintf(cand, sizeof cand, "%s/zelda_skin/retarget.bin", rt_data_root());
            FILE *tf = fopen(cand, "rb");
            int err = errno;
            if (tf) fclose(tf);
            LOG("[zskin] no retarget table: %s: %s%s. Zelda stays a recolour. (The table is made by sshd/tools/zelda_skin/make_retarget.py; LARECOMP_ZELDA_SKIN_TABLE names another path.)\n", cand, tf ? "unreadable content" : strerror(err),
                err == EACCES ? " - the app may not read it: chmod 777 the zelda_skin folder and 666 the file (adb shell), a folder made by adb push is the shell user's" : "");
            g_p2mode = 0; g_mesh_env = false; return;
        }
    }
    g_on = 1;
    if ((e = getenv("LARECOMP_P2_SKIN_LOG"))) g_log_at = atoi(e);
    if ((e = getenv("LARECOMP_P2_SKIN_HIDE"))) g_hide = atoi(e);
    if ((e = getenv("LARECOMP_P2_SKIN_NEAR"))) g_near = (float)atof(e);
    LOG("[zskin] on (%s): Zelda draws near the partner are retargeted (log frame %d)\n", g_p2mode ? "P2 actor" : "pose replay", g_log_at);
}
// Research: LARECOMP_ZELDA_SKIN_TEST="<frame>:<mode>,..." (ascending frames) switches from that present frame on: 0 normal, 1 her eyeballs hidden, 2 her eyeballs left on her own head,
// 3 nothing of hers retargeted (her NPC as the game draws it, for comparison), 4 eyeballs retargeted but buffer 1 left alone, 5 her eye pieces left in her own pose, 6 buffer 0's root matrix moved too, 7 the shadow pass left alone (her NPC's own shadow).
static int test_mode(uint64_t now) {
    static struct { uint64_t f; int m; } t[16];
    static int n = -1;
    if (n < 0) {
        n = 0;
        const char *e = getenv("LARECOMP_ZELDA_SKIN_TEST");
        while (e && *e && n < 16) { unsigned long long f; int m, used = 0; if (sscanf(e, "%llu:%d%n", &f, &m, &used) < 2) break; t[n].f = f, t[n].m = m, n++; e += used; if (*e == ',') e++; }
    }
    int m = 0;
    for (int i = 0; i < n && now >= t[i].f; i++) m = t[i].m;
    return m;
}

static int g_pass;   // 1 = the current draw has a perspective projection (the main pass), 0 = the other pass (orthographic: the shadow map). Her hair / eyeballs are paired within a pass.
static struct { float own[12], mv[12]; uint64_t frame; } g_hair3[2][2];
#define g_hair g_hair3[g_ti][g_pass]   // her hair's root: her own world matrix (and its retargeted matrix, view space)
static void eye_rel(void) {
    float Hi[12];
    coop_skin_inv_rigid(g_hair.own, Hi);
    coop_skin_mul34(Hi, g_eye.own, g_eye.rel);
    g_eye.rel_frame = g_hair.frame;
}
// The shadow pass (orthographic, one small map per character, centred on her NPC): its view is in no buffer, so her pieces are carried over inside that pass's own space. In the main pass every
// retargeted matrix is kept relative to her own matrix 0 of the same model (X_j = own_0^-1 * new_j: a relation in the world, the view cancels); in the shadow pass new_j = own_0 (as that pass has it) * X_j.
// The relation is the last main pass's, one frame old at most times: her shadow follows the partner's pose a frame late. Rigid pieces likewise (Y = own^-1 * new, by vertex count).
// Earlier the shadow pass got main-view matrices: her shadow was her NPC's idle pose or nothing.
#define ZREL_MODELS 8
static struct { float X[MAXN][12], Q[MAXN][12]; uint32_t n; uint64_t frame; } g_rel2[2][ZREL_MODELS];   // Q: her own pose, relative to matrix 0
static struct { uint32_t count; float Y[12]; uint64_t frame; } g_rrel2[2][4];
static struct { float t[3]; uint64_t frame; } g_shadow_ref2[2];
#define g_rel g_rel2[g_ti]
#define g_rrel g_rrel2[g_ti]
#define g_shadow_ref g_shadow_ref2[g_ti]
static unsigned g_stat_shadow, g_stat_shadow_rigid;
static void rrel_store(uint32_t count, const float *own, const float *neu, uint64_t now) {
    int k = -1;
    for (int i = 0; i < 4; i++) if (g_rrel[i].count == count) k = i;
    for (int i = 0; i < 4 && k < 0; i++) if (!g_rrel[i].count) k = i;
    if (k < 0) return;
    float Oi[12];
    coop_skin_inv_rigid(own, Oi);
    coop_skin_mul34(Oi, neu, g_rrel[k].Y);
    g_rrel[k].count = count, g_rrel[k].frame = now;
}
static void dump_bufs(const uint64_t *slots, const char *what, uint64_t now, const float *head, const float *V) {
    LOG("[zskin] f%llu DUMP %s: sizes", (unsigned long long)now, what);
    for (int k = 0; k < 9; k++) LOG(" %d:%llu", k, (unsigned long long)(slots[2 * k] ? slots[2 * k + 1] : 0));
    LOG("\n");
    if (head) { LOG("[zskin]   head (view space):"); for (int i = 0; i < 12; i++) LOG(" %.4f", head[i]); LOG("\n"); }
    if (V) { LOG("[zskin]   view:"); for (int i = 0; i < 12; i++) LOG(" %.4f", V[i]); LOG("\n"); }
    for (int k = 0; k < 3; k++) {
        if (!slots[2 * k] || !plausible_range(slots[2 * k], slots[2 * k + 1])) continue;
        const float *f = (const float *)(uintptr_t)slots[2 * k];
        int nf = (int)(slots[2 * k + 1] / 4); if (nf > 128) nf = 128;
        LOG("[zskin]   buffer %d:", k);
        for (int i = 0; i < nf; i++) LOG("%s%.4g", i % 4 ? " " : " | ", f[i]);
        LOG("\n");
    }
}

// Research (the log frame only): which triangles of a retargeted piece are stretched? Every triangle is skinned with her own palette and with the new one; an edge that became much
// longer is reported by the pair of matrix ids at its ends (count, longest new length, its own length). This is what names a "rod": two neighbouring vertices whose matrices disagree.
static void stretch_report(const XrBodyDraw *d, const float *pal, const float *np, uint32_t n, uint64_t now, const char *name) {
    int pa = -1;
    for (int i = 1; i < d->n; i++) if (d->a[i].fmt == 0x22) { pa = i; break; }
    if (pa < 0 || d->indexed || d->count % 3 || !d->a[0].stride || !d->a[pa].stride) { LOG("[zskin] f%llu stretch %s n=%u verts %u: no position attribute / not a triangle list (attrs %d)\n", (unsigned long long)now, name, n, d->count, d->n); return; }
    if ((uint64_t)(d->first + d->count) * d->a[0].stride > d->a[0].size || (uint64_t)(d->first + d->count) * d->a[pa].stride > d->a[pa].size || !plausible_range(d->a[pa].base, d->a[pa].size)) return;
    static struct { uint16_t a, b; uint32_t cnt; float worst, own; } pr[64];
    int np_ = 0;
    memset(pr, 0, sizeof pr);
    for (uint32_t t = 0; t + 2 < d->count; t += 3) {
        uint32_t id[3]; float o[3][3], w[3][3];
        bool ok = true;
        for (int k = 0; k < 3; k++) {
            uint64_t vi = d->first + t + k;
            id[k] = rd_u32(d->a[0].base + vi * d->a[0].stride + d->a[0].off);
            if (id[k] >= n) { ok = false; break; }
            const float *v = (const float *)(uintptr_t)(d->a[pa].base + vi * d->a[pa].stride + d->a[pa].off);
            const float *A = pal + id[k] * 12, *B = np + id[k] * 12;
            for (int r = 0; r < 3; r++) o[k][r] = A[r * 4] * v[0] + A[r * 4 + 1] * v[1] + A[r * 4 + 2] * v[2] + A[r * 4 + 3], w[k][r] = B[r * 4] * v[0] + B[r * 4 + 1] * v[1] + B[r * 4 + 2] * v[2] + B[r * 4 + 3];
        }
        if (!ok) continue;
        for (int k = 0; k < 3; k++) {
            int j = (k + 1) % 3;
            float lo = sqrtf((o[k][0] - o[j][0]) * (o[k][0] - o[j][0]) + (o[k][1] - o[j][1]) * (o[k][1] - o[j][1]) + (o[k][2] - o[j][2]) * (o[k][2] - o[j][2]));
            float ln = sqrtf((w[k][0] - w[j][0]) * (w[k][0] - w[j][0]) + (w[k][1] - w[j][1]) * (w[k][1] - w[j][1]) + (w[k][2] - w[j][2]) * (w[k][2] - w[j][2]));
            if (ln < lo * 2.0f + 4.0f) continue;
            uint16_t a = (uint16_t)(id[k] < id[j] ? id[k] : id[j]), b = (uint16_t)(id[k] < id[j] ? id[j] : id[k]);
            int q = 0;
            while (q < np_ && (pr[q].a != a || pr[q].b != b)) q++;
            if (q == np_) { if (np_ == 64) continue; pr[np_].a = a, pr[np_].b = b, np_++; }
            pr[q].cnt++;
            if (ln > pr[q].worst) pr[q].worst = ln, pr[q].own = lo;
        }
    }
    LOG("[zskin] f%llu stretch %s n=%u verts %u: %d id pairs with stretched edges:", (unsigned long long)now, name, n, d->count, np_);
    for (int q = 0; q < np_; q++) LOG(" %u-%u x%u (%.0f, own %.0f)", pr[q].a, pr[q].b, pr[q].cnt, pr[q].worst, pr[q].own);
    LOG("\n");
}

// The LOCAL player as Zelda: when she chose to appear as Zelda (the co-op look, or settings player_look without a session; LARECOMP_SELF_ZELDA=1 / 0 forces it), a second Zelda NPC is kept
// above her own Link (coop_avatar.c, LARECOMP_SELF_ZELDA_UP units: above his head, so that her NPC's collision does not push him), its pieces get HER OWN Link's bones (taken from his body
// palette in the main pass) and his own pieces are not drawn in the main pass (his shadow stays his). First person: her head (hair, face, eyes) is not drawn; Link's hands stay Link's there.
#define SELF_ZELDA_BY_LOOK 1   // 1 = on whenever the player appears as Zelda (LARECOMP_SELF_ZELDA=0 turns it off); 0 = only with LARECOMP_SELF_ZELDA=1
static float g_self_up = 260.0f;
static uint64_t g_fp_hands_frame;   // last frame one of her hands was drawn at a controller (first person): Link's own hand meshes are then not drawn (zskin_hide_late)
extern bool xr_fp_hand_view(int side, float MV[12]);
extern bool xr_fp_hands_follow(void);
static bool self_on(void) {
    static uint64_t frame = ~0ull;
    static bool on;
    static int env = -2;
    if (g_on <= 0 || g_p2mode) return false;
    if (env == -2) { const char *e = getenv("LARECOMP_SELF_ZELDA"); env = e && *e ? atoi(e) != 0 : -1; if ((e = getenv("LARECOMP_SELF_ZELDA_UP")) && *e) g_self_up = (float)atof(e); }
    if (env >= 0) return env;
    if (!SELF_ZELDA_BY_LOOK) return false;
    uint64_t now = renderer_present_count();
    if (now != frame) {
        CoopSshdView v;
        frame = now;
        on = coop_sshd_view(&v) ? v.my_look == SSHD_ROLE_ZELDA : g_settings.player_look == 1;
    }
    return on;
}
// exec.c: a piece of hers was left out because its pipeline is not built yet (after an install, or in a new place)
void zskin_note_unbuilt(void) {
    static uint64_t from, last; static uint32_t n;
    const uint64_t now = renderer_present_count();
    if (!n || now > last + 60) from = now, n = 0;
    last = now;
    if (n++ == 0 || (n % 600) == 0) LOG("[zskin] f%llu: a piece of hers waits for its shader (%u draws left out since f%llu)\n", (unsigned long long)now, n, (unsigned long long)from);
}
bool zskin_patched(void) { return g_cur.mode != 0; }   // this draw goes out with her palette (xr_body.c must not take it for Link's own body)
bool zskin_mesh_coming(void) { if (g_on < 0) init(); return g_on > 0 && g_mesh_env && !g_recolor; }
bool zskin_self_wanted(float *up) {
    if (g_on < 0) init();
    if (up) *up = g_self_up;
    return self_on();
}
extern bool xr_fp_hide_head(void);

// exec.c, after xr_body_hide_draw let a draw through: in first person Link's hand meshes (rigid, 744 / 750 vertices) are placed at the controllers by xr_body.c, which also measures them;
// when the local player is Zelda and her own hands are drawn there, his are not drawn. (Asked after xr_body so that its measurement still happens.)
bool zskin_hide_late(const XrBodyDraw *d) {
    if (g_on <= 0 || !g_fp_hands_frame || !self_on()) return false;
    if (d->n >= 2 && d->a[0].fmt == 0x0b) return false;
    return (d->count == 744 || d->count == 750) && xr_fp_hide_head() && renderer_present_count() <= g_fp_hands_frame + 10;
}
// Research: LARECOMP_SELF_ZELDA_FAKEHANDS=1 feeds first person two fixed controller poses (in front of the chest, 18 cm to each side) so that the hands can be seen on a PC without a headset.
#include "stream_proto.h"
extern void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]);
static void fake_hands(void) {
    static int on = -1;
    static uint64_t last;
    if (on < 0) { const char *e = getenv("LARECOMP_SELF_ZELDA_FAKEHANDS"); on = e && atoi(e); }
    uint64_t now = renderer_present_count();
    if (!on || now == last) return;
    last = now;
    StreamPoseMsg m;
    float rq[4] = {0, 0, 0, 1};
    memset(&m, 0, sizeof m);
    m.flags = STREAM_POSE_HEAD_VALID | STREAM_POSE_L_VALID | STREAM_POSE_R_VALID;
    m.head.p[1] = 1.6f, m.head.q[3] = 1;
    for (int h = 0; h < 2; h++) {
        m.ctl[h].grip.p[0] = h ? 0.18f : -0.18f, m.ctl[h].grip.p[1] = 1.6f - 0.22f, m.ctl[h].grip.p[2] = -0.38f;
        m.ctl[h].grip.q[3] = 1, m.ctl[h].aim.q[3] = 1;
    }
    xr_fp_hands_pose(&m, rq);
}

static bool link_fits(const float *pal, const float *Vi, int is_skin, const float *lp) {
    static const int chk[3] = {0, 1, LINK_WAIST};
    float B[3][12];
    for (int q = 0; q < 3; q++) {
        coop_skin_mul34(Vi, pal + chk[q] * 12, B[q]);
        if (is_skin) coop_skin_mul34(B[q], coop_skin_rest(chk[q]), B[q]);
    }
    return zown_link_fit(B[0], B[1], B[2], coop_skin_rest(0), coop_skin_rest(1), coop_skin_rest(LINK_WAIST), lp);
}

bool zskin_draw(const uint64_t *slots, const XrBodyDraw *d, uint64_t fs_hash, unsigned rt_w, unsigned rt_h) {
    if (g_on < 0) init();
    if (!g_on) return false;
    fake_hands();
    g_ti = 0;
    const bool selfz = self_on();
    if (!g_p2mode && !coop_skin_zelda_wanted() && !selfz) { g_cur.mode = 0; return false; }
    const uint64_t rt_key = (uint64_t)rt_w << 32 | rt_h;
    g_pass = slots[0] && slots[1] >= 64 && ((const float *)(uintptr_t)slots[0])[14] == -1.0f;
    uint64_t now = renderer_present_count();
    view_note(slots, now);
    if (g_log_at >= 0 && g_cur.mode && g_cur.frame >= (uint64_t)g_log_at && g_cur.frame < (uint64_t)g_log_at + 2)
        LOG("[zskin] f%llu delivery of the last piece (mode %d, n=%u): buffers asked %s%s%s%s%s, patched mask %#x\n", (unsigned long long)g_cur.frame, g_cur.mode, g_cur.n, g_ask & 1 ? "0 " : "", g_ask & 2 ? "1 " : "", g_ask & 8 ? "3 " : "", g_ask & 16 ? "4 " : "", g_ask & 32 ? "5" : "", g_done);
    g_ask = g_done = 0;
    g_cur.mode = 0;
    g_cur_tint = false;
    uint64_t pa = slots[6], psz = slots[7];
    static long log2 = -2;
    if (log2 == -2) { const char *e2 = getenv("LARECOMP_P2_SKIN_LOG2"); log2 = e2 ? atol(e2) : -1; }
    bool logging0 = (g_log_at >= 0 && now >= (uint64_t)g_log_at && now < (uint64_t)g_log_at + 2) || (log2 >= 0 && now == (uint64_t)log2);
    if (logging0 && g_part_frame && (d->n < 2 || d->a[0].fmt != 0x0b) && slots[0] && slots[1] >= 112) {   // research: rigid (non-skinned) draws at the partner (Zelda's loose pieces)
        const float *mv = (const float *)(uintptr_t)slots[0] + 16;
        const float *V0 = view_main();
        float wp[3];
        if (V0 && unit_rows(mv)) {
            coop_skin_world_pos(V0, mv, wp);
            float dx = wp[0] - g_part_pos[0], dz = wp[2] - g_part_pos[2];
            if (sqrtf(dx * dx + dz * dz) < 150.0f && wp[1] - g_part_pos[1] > -50 && wp[1] - g_part_pos[1] < 250)
                LOG("[zskin] f%llu rigid draw verts %u fmt0 %#x n %d fs %016llx at (%.0f %.0f %.0f) rel partner (%.0f %.0f %.0f)\n", (unsigned long long)now, d->count, d->n ? d->a[0].fmt : 0, d->n, (unsigned long long)fs_hash, wp[0], wp[1], wp[2],
                    wp[0] - g_part_pos[0], wp[1] - g_part_pos[1], wp[2] - g_part_pos[2]);
        }
    }
    if (!g_p2mode && !g_pass && (d->n < 2 || d->a[0].fmt != 0x0b)) {   // the shadow pass: her rigid pieces (bracelet, eyeballs) by vertex count, next to her last shadow piece
        if (test_mode(now) == 3 || test_mode(now) == 7 || !slots[0] || slots[1] < 112) return false;
        const float *mv = (const float *)(uintptr_t)slots[0] + 16;
        for (g_ti = 0; g_ti < 2; g_ti++) for (int i = 0; i < 4; i++) {
            if (g_shadow_ref.frame != now) break;
            if (!g_rrel[i].count || g_rrel[i].count != d->count || now > g_rrel[i].frame + 3 || !unit_rows(mv)) continue;
            float dx = mv[3] - g_shadow_ref.t[0], dy = mv[7] - g_shadow_ref.t[1], dz = mv[11] - g_shadow_ref.t[2];
            if (dx * dx + dy * dy + dz * dz > 150.0f * 150.0f) continue;
            coop_skin_mul34(mv, g_rrel[i].Y, g_rig.mv);
            memcpy(g_rig.orig, mv, sizeof g_rig.orig);
            g_rig.addr = slots[0], g_rig.keep1 = false;
            g_cur.mode = 2, g_cur.frame = now;
            g_stat_shadow_rigid++;
            return false;
        }
        g_ti = 0;
        return false;
    }
    if (!g_p2mode && test_mode(now) != 3 && (d->n < 2 || d->a[0].fmt != 0x0b) && slots[0] && slots[1] >= 112) {
        const float *mv = (const float *)(uintptr_t)slots[0] + 16, *V1 = view_main();
        if (selfz && g_pass && V1 && unit_rows(mv) && g_zdraw2[1] && now <= g_zdraw2[1] + 30) {   // the local Zelda: her own Link's rigid pieces (hands, eyes, buckle, pouches) are not drawn
            int kind = coop_pose_link_kind(d->count, true);
            float wp[3], lq[3], lqy;
            if (kind == COOP_KIND_BELT && coop_pose_apart_from_model(d->a[0].base)) kind = COOP_KIND_NONE;   // (a Goddess sword's thin blade, not a pouch: it is drawn, coop_pose.h)
            if (kind != COOP_KIND_NONE && !(kind == COOP_KIND_HANDS && xr_fp_hide_head()) && xr_view_player(lq, &lqy)) {
                coop_skin_world_pos(V1, mv, wp);
                float dx = wp[0] - lq[0], dz = wp[2] - lq[2];
                const bool hand = g_tg[1].ok && now <= g_tg[1].frame + 2 && (kind == COOP_KIND_HANDS ? zown_self_hand(wp, g_tg[1].W[3], g_tg[1].W[5])   // (3, 5: armL2, armR2)
                                                                                                    : zown_self_worn(wp, (const float (*)[12])g_tg[1].W, NLINK));
                if (kind == COOP_KIND_HANDS && getenv("LARECOMP_ZSKIN_OWN_LOG")) {
                    static int left = 400;
                    if (left > 0 && (now % 30) == 0) left--, LOG("[own] f%llu hand verts %u: %.0f level from him, %.0f %.0f from his elbows -> %s\n", (unsigned long long)now, d->count, sqrtf(dx * dx + dz * dz),
                        sqrtf((wp[0] - g_tg[1].W[3][3]) * (wp[0] - g_tg[1].W[3][3]) + (wp[1] - g_tg[1].W[3][7]) * (wp[1] - g_tg[1].W[3][7]) + (wp[2] - g_tg[1].W[3][11]) * (wp[2] - g_tg[1].W[3][11])),
                        sqrtf((wp[0] - g_tg[1].W[5][3]) * (wp[0] - g_tg[1].W[5][3]) + (wp[1] - g_tg[1].W[5][7]) * (wp[1] - g_tg[1].W[5][7]) + (wp[2] - g_tg[1].W[5][11]) * (wp[2] - g_tg[1].W[5][11])), hand ? "his" : "by place");
                }
                if (hand || (dx * dx + dz * dz < 70.0f * 70.0f && wp[1] - lq[1] > -30 && wp[1] - lq[1] < g_self_up - 20.0f)) { g_stat_hidden++; return true; }
            }
        }
        if (selfz && g_pass && V1 && unit_rows(mv) && d->count == 180 && xr_fp_hide_head()) {   // first person: the bracelet of the local Zelda's NPC (its arm is folded away)
            float wp[3], lq[3], lqy;
            if (xr_view_player(lq, &lqy)) {
                coop_skin_world_pos(V1, mv, wp);
                float dx = wp[0] - lq[0], dz = wp[2] - lq[2], dy = wp[1] - lq[1];
                if (dx * dx + dz * dz < 70.0f * 70.0f && dy > g_self_up - 40.0f && dy < g_self_up + 200.0f) { g_stat_hidden++; return true; }
            }
        }
        float Vi1[12], Wr[12];   // this draw's world matrix, worked out once
        const bool world = V1 && unit_rows(mv);
        if (world) coop_skin_inv_rigid(V1, Vi1), coop_skin_mul34(Vi1, mv, Wr);
        if (world && selfz && g_pass && g_zdraw2[1] && now <= g_zdraw2[1] + 30 && coop_pose_link_kind(d->count, true) == COOP_KIND_NONE && coop_skin_head_has(0, d->count, true, Wr, now)) { g_stat_hidden++; return true; }   // (a rigid piece of his close-up face)
        for (g_ti = 0; g_ti < 2; g_ti++) {
        if (!(world && zown_reach(&g_pup[g_ti], Wr))) continue;   // (nearly every rigid draw of the scene ends here)
        if (!(g_zdraw_frame && now <= g_zdraw_frame + 30 && g_p2.ok && now <= g_p2.frame + 30)) continue;
        // Her eyeballs (face polygon 3: 144 vertices, rigid on her head with a matrix of their own, so no node is theirs): carried over relative to her hair's root, which sits on her head.
        // The two are drawn in either order, so the eyeballs' place on her head (rel) is taken whenever both were seen in one frame and used with this frame's retargeted head.
        if (g_hair.frame && now <= g_hair.frame + 2) {
            float dx = Wr[3] - g_hair.own[3], dy = Wr[7] - g_hair.own[7], dz = Wr[11] - g_hair.own[11];
            if (dx * dx + dy * dy + dz * dz < 30.0f * 30.0f && fabsf(dy) < 12.0f) {
                int tm = test_mode(now);
                if (logging0) dump_bufs(slots, "eyeball", now, NULL, V1);
                if (tm == 1 || (g_ti == 1 && xr_fp_hide_head())) return true;   // (first person: the local Zelda's eyeballs are not drawn, like the rest of her head)
                if (tm == 2 || tm == 3) return false;
                memcpy(g_eye.own, Wr, sizeof Wr), g_eye.frame = now;
                if (g_hair.frame == now) eye_rel();
                int hm = coop_skin_model_by_name("Zelda_hair");
                static float dummy[12], hout[12];
                if (!g_eye.rel_frame || now > g_eye.rel_frame + 120 || hm < 0 || !coop_skin_build(hm, (const float (*)[12])g_p2.W, V1, 1, dummy, 1, hout)) { g_stat_hidden++; return true; }   // (not known yet: better no eyeballs for a frame than ones in the wrong place)
                g_rig.keep1 = tm == 4;
                coop_skin_mul34(hout, g_eye.rel, g_rig.mv);
                memcpy(g_rig.orig, mv, sizeof g_rig.orig);
                g_rig.addr = slots[0];
                rrel_store(d->count, mv, g_rig.mv, now);
                g_cur.mode = 2, g_cur.frame = now;
                g_stat_rigid++;
                if (logging0) LOG("[zskin] f%llu rigid draw verts %u rides on her head (%.1f from her hair's root, place taken %llu frames ago): retargeted\n", (unsigned long long)now, d->count, sqrtf(dx * dx + dy * dy + dz * dz), (unsigned long long)(now - g_eye.rel_frame));
                return false;
            }
        }
        if ((g_own.frame && now <= g_own.frame + 2) || (g_own.face_frame && now <= g_own.face_frame + 2)) {
            for (uint32_t q = 0; q <= ZN_MAX; q++) {
                if (q < ZN_MAX ? (q >= g_own.n || now > g_own.frame + 2) : !(g_own.face_frame && now <= g_own.face_frame + 2)) continue;
                const float *O = g_own.W[q];
                float dx = Wr[3] - O[3], dy = Wr[7] - O[7], dz = Wr[11] - O[11];
                float rot = Wr[0] * O[0] + Wr[1] * O[1] + Wr[2] * O[2] + Wr[4] * O[4] + Wr[5] * O[5] + Wr[6] * O[6] + Wr[8] * O[8] + Wr[9] * O[9] + Wr[10] * O[10];   // 3 = the same rotation
                if ((dx * dx + dy * dy + dz * dz > 1.5f * 1.5f || rot < 2.995f) && (d->count == 144 || !zown_moved(&g_pup[g_ti], O, Wr, ZOWN_POS_NODE, ZOWN_ROT))) continue;   // (never the eyeballs, 144, by movement)   // (the very node: a piece near a node but not on it, as the eyeballs near her Head, must not snap to it: that sank them into her head, z22-z26)   // (her node as of her last body draw: this frame's or the one before, a step away at most)
                static float dummy[ZN_MAX * 12], out[ZN_MAX * 12];
                int body = coop_skin_model_by_name(q < ZN_MAX ? "Zelda_body" : "Zelda_face");
                if (body < 0 || !coop_skin_build(body, (const float (*)[12])g_p2.W, V1, 1, dummy, ZN_MAX, out)) break;
                memcpy(g_rig.mv, out + (q < ZN_MAX ? q : 0) * 12, sizeof g_rig.mv);
                g_rig.keep1 = false;
                memcpy(g_rig.orig, mv, sizeof g_rig.orig);
                g_rig.addr = slots[0];
                rrel_store(d->count, mv, g_rig.mv, now);
                g_cur.mode = 2, g_cur.frame = now;
                g_stat_rigid++;
                if (logging0) LOG("[zskin] f%llu rigid draw verts %u sits on her node %u (%.1f off): retargeted\n", (unsigned long long)now, d->count, q, sqrtf(dx * dx + dy * dy + dz * dz));
                return false;
            }
        }
        }
        g_ti = 0;
    }
    if (d->n < 2 || d->a[0].fmt != 0x0b || !pa || psz < 48 || (psz % 48) != 0 || !plausible_range(pa, psz)) return false;
    const float *V = view_main();
    float lp[3], ly;
    g_why.skinned++;
    if (!V || !xr_view_player(lp, &ly)) { g_why.noview++; return false; }
    uint32_t n = (uint32_t)(psz / 48);
    const float *pal = (const float *)(uintptr_t)pa;
    bool logging = logging0;

    if (n >= 300) {   // a Link body palette: Link 1's, or P2's
        float w[3];
        coop_skin_world_pos(V, pal + LINK_WAIST * 12, w);
        float dx = w[0] - lp[0], dz = w[2] - lp[2];
        float dl = sqrtf(dx * dx + dz * dz), pp[3] = {0, 0, 0};
        bool p2 = false;
        if (rt_partner_link_pos(pp)) {   // P2 exists: its palette is the one whose waist is at its position (and nearer to it than to Link 1)
            float px = w[0] - pp[0], pz = w[2] - pp[2];
            float dp = sqrtf(px * px + pz * pz);
            p2 = dp < 40.0f && dp < dl;
        }
        if (logging) LOG("[zskin] f%llu Link palette n=%u fs %016llx verts %u: waist (%.1f %.1f %.1f) Link1 (%.1f %.1f %.1f) P2 %s (%.1f %.1f %.1f) -> %s\n", (unsigned long long)now, n, (unsigned long long)fs_hash, d->count, w[0], w[1], w[2], lp[0], lp[1], lp[2], rt_partner_link_pos(pp) ? "at" : "none", pp[0], pp[1], pp[2], p2 ? "P2" : "Link 1");
        if (!p2 && selfz && g_pass && dl < 90.0f && g_link_k >= 0) {   // (90: his waist leaves his position in a lunge or a roll; at 30 his chain mail showed through then)   // the local Zelda: her own Link's bones (as for P2: only a palette whose backbone / head / waist stand right is the body's)
            float Vi[12];
            coop_skin_inv_rigid(V, Vi);
            if (g_tg[1].frame != now && link_fits(pal, Vi, g_link_k, lp)) {
                coop_skin_link_world(pal, V, g_link_k, g_tg[1].W);
                const float *ww = g_tg[1].W[LINK_WAIST];
                g_tg[1].waist[0] = ww[3], g_tg[1].waist[1] = ww[7], g_tg[1].waist[2] = ww[11];
                memcpy(g_tg[1].pos, lp, sizeof lp);
                g_tg[1].frame = now, g_tg[1].ok = true;
                atomic_store(&g_pup_wanted[1], now);
            }
            if (g_zdraw2[1] && now <= g_zdraw2[1] + 30 && test_mode(now) != 3) { g_stat_hidden++; return true; }   // (her mesh stands in for his body; until it is drawn he stays)
        }
        if (!p2) {
            float dy = w[1] - lp[1];
            if (dl < 25.0f && ((dy > 85.0f && dy < 120.0f) || (g_link_k == 1 && fabsf(dy) < 12.0f)) && rt_key && rt_key != g_main_rt) {
                g_main_rt = rt_key;
                LOG("[zskin] f%llu: the main pass draws to target %llx (Link 1's body at his own place)\n", (unsigned long long)now, (unsigned long long)rt_key);
            }
            int k = g_link_k;   // (only Link 1's own palette decides, and only when exactly one reading of it is a skeleton)
            {
                float Vi[12];
                coop_skin_inv_rigid(V, Vi);
                const bool fw = link_fits(pal, Vi, 0, lp), fs = link_fits(pal, Vi, 1, lp);
                if (fw != fs) k = fs;
            }
            if (k >= 0 && k != g_link_k) { g_link_k = k; LOG("[zskin] f%llu: Link's palette entries are %s (waist %.0f above his feet)\n", (unsigned long long)now, k ? "skin matrices W * invbind" : "world matrices W", w[1] - lp[1]); }
            return false;
        }
        g_cur_tint = g_recolor;
        if (g_link_k < 0) return false;
        {   // P2 draws several Link palettes (359 / 360 / 368 matrices: different models); only one holds the body bones at matrix ids 0..18 in the order assumed here. Sanity: backbone2 / head / waist heights.
            float Vi[12], B[3][12];
            coop_skin_inv_rigid(V, Vi);
            static const int chk[3] = {0, 1, LINK_WAIST};
            float h[3];
            for (int q = 0; q < 3; q++) {
                coop_skin_mul34(Vi, pal + chk[q] * 12, B[q]);
                if (g_link_k) coop_skin_mul34(B[q], coop_skin_rest(chk[q]), B[q]);
                h[q] = B[q][7] - pp[1];
            }
            bool sane = h[0] > 105 && h[0] < 145 && h[1] > 125 && h[1] < 175 && h[2] > 85 && h[2] < 120 && fabsf(B[1][3] - pp[0]) < 45 && fabsf(B[1][11] - pp[2]) < 45;
            if (logging) LOG("[zskin] f%llu P2 palette n=%u: backbone2 %.0f head %.0f waist %.0f above P2's feet -> %s\n", (unsigned long long)now, n, h[0], h[1], h[2], sane ? "body palette" : "not the body");
            if (!sane) return g_p2mode && g_hide != 0;
        }
        if (g_p2.frame != now || !g_p2.ok) {
            float Vi[12];
            coop_skin_inv_rigid(V, Vi);
            coop_skin_link_world(pal, V, g_link_k, g_p2.W);
            memcpy(g_p2.waist, w, sizeof w), memcpy(g_p2.pos, pp, sizeof pp);
            if (logging) {
                LOG("[zskin] f%llu P2 Link bones (world, relative to P2's feet):", (unsigned long long)now);
                for (int i = 0; i < NLINK; i++) LOG(" %d(%.0f,%.0f,%.0f)", i, g_p2.W[i][3] - pp[0], g_p2.W[i][7] - pp[1], g_p2.W[i][11] - pp[2]);
                LOG("\n");
            }
            g_p2.frame = now, g_p2.ok = true;
            g_stat_p2cap++;
        }
        g_stat_hidden++;
        return g_p2mode && g_hide != 0;
    }
    if (!g_p2mode && !g_pass) {   // the shadow pass: her pieces by fingerprint, moved inside the pass's own space (see g_rel)
        int sm = -1;
        for (unsigned q = 0; q < sizeof g_zpieces / sizeof *g_zpieces; q++)
            if (g_zpieces[q].n == n && g_zpieces[q].verts == d->count) { sm = coop_skin_model_by_name(g_zpieces[q].model); break; }
        if (sm < 0 || sm >= ZREL_MODELS || test_mode(now) == 3 || test_mode(now) == 7) return false;
        if (n > MAXN || !unit_rows(pal)) return false;
        static float q[MAXN * 12];
        float Si[12];
        coop_skin_inv_rigid(pal, Si);
        for (uint32_t j = 0; j < n; j++) coop_skin_mul34(Si, pal + j * 12, q + j * 12);
        for (g_ti = 0; g_ti < 2; g_ti++) if (g_rel[sm].frame && now <= g_rel[sm].frame + 3 && g_rel[sm].n >= n && zown_same_pose(q, g_rel[sm].Q[0], (int)n)) break;   // (only our puppet's pose: not the story's Zelda's shadow)
        if (g_ti == 2) { g_ti = 0; return false; }
        for (uint32_t j = 0; j < n; j++) coop_skin_mul34(pal, g_rel[sm].X[j], g_cur.out + j * 12);
        g_cur.mode = 1, g_cur.model = sm, g_cur.addr = pa, g_cur.size = psz, g_cur.frame = now, g_cur.n = n, g_cur.ready = true;
        memcpy(g_cur.V, V, sizeof g_cur.V);
        g_b0.on = false;
        g_shadow_ref.t[0] = pal[3], g_shadow_ref.t[1] = pal[7], g_shadow_ref.t[2] = pal[11], g_shadow_ref.frame = now;
        g_stat_shadow++;
        if (logging) LOG("[zskin] f%llu shadow pass: %s n=%u verts %u carried over (relation %llu frames old)\n", (unsigned long long)now, coop_skin_model_name(sm), n, d->count, (unsigned long long)(now - g_rel[sm].frame));
        return false;
    }
    // The place of a draw by the median of the bones its vertices use costs the reading of up to 3000 vertices: only for the draws that are asked about by it.
    uint16_t ids[MAXN];
    int ni = 0;
    float med[3], pp2[3];
    if (g_p2mode && (!(ni = used_ids(d, ids, MAXN, n)) || !median_pos(V, pal, ids, ni, med))) return false;
    // Her pieces are drawn in a second pass with another view (seen in a log: every piece twice, the first set 170-330 units off under the main view; its scene block does not hold that view:
    // (tested). Retargeting those with the main view put them in the wrong place of that pass. The pass is told by its render target: not the one Link 1's body is drawn to at his own place.
    if (!g_p2mode && g_main_rt && rt_key != g_main_rt) {
        g_stat_otherpass++, g_why.otherpass++;
        if (logging) LOG("[zskin] f%llu skinned draw n=%u verts %u in another pass (target %llx, main %llx): left alone\n", (unsigned long long)now, n, d->count, (unsigned long long)rt_key, (unsigned long long)g_main_rt);
        return false;
    }
    if (selfz && g_pass && !g_p2mode && g_zdraw2[1] && now <= g_zdraw2[1] + 30 && test_mode(now) != 3) {   // the local Zelda: his hair says where his head is, and what else sits on it is his close-up face (coop_head.h)
        const int kind = coop_pose_link_kind(d->count, false);
        const bool root = (kind == COOP_KIND_HAIR || kind == COOP_KIND_FACE) && n < COOP_HEAD_BONES;
        if (root || (kind == COOP_KIND_NONE && n >= 8)) {
            float Vi[12], P0[12];
            coop_skin_inv_rigid(V, Vi);
            coop_skin_mul34(Vi, pal, P0);
            if (root) coop_skin_head_note(P0, now);
            else if (coop_skin_head_has(d->n ? d->a[0].base : 0, d->count, false, P0, now)) { g_stat_hidden++; return true; }
        }
    }
    if (selfz && g_pass && !g_p2mode && coop_pose_link_kind(d->count, false) != COOP_KIND_NONE && g_zdraw2[1] && now <= g_zdraw2[1] + 30 && test_mode(now) != 3) {   // (a piece of the local Zelda's own Link)
        {   // his skinned pieces, whatever the pose (zown_self_piece)
            float Vi[12], P0[12];
            coop_skin_inv_rigid(V, Vi);
            coop_skin_mul34(Vi, pal, P0);
            if (zown_self_piece(P0, lp, g_self_up)) { g_stat_hidden++; return true; }
        }
        if (!(ni = used_ids(d, ids, MAXN, n)) || !median_pos(V, pal, ids, ni, med)) return false;
        float sx = med[0] - lp[0], sz = med[2] - lp[2], sy = med[1] - lp[1];
        bool near_self = sx * sx + sz * sz < 70.0f * 70.0f;
        if (near_self && sy > -30.0f && sy < g_self_up - 20.0f) {   // (above that: her own puppet, told by its root below)
            g_stat_hidden++;   // her own Link's other skinned pieces (head, hair, face, hat, lower body) are not drawn
            return true;
        }
    }
    int model = -1;
    float h2 = 0;
    bool own_body = false;   // this draw is a body piece standing on our own actor (not one claimed by a node)
    if (!g_p2mode) {
        float Vi[12], R[12], P0[12];
        if (!slots[0] || slots[1] < 112 || !plausible_range(slots[0], slots[1])) return false;
        const float *b0 = (const float *)(uintptr_t)slots[0] + 16;
        coop_skin_inv_rigid(V, Vi);
        coop_skin_mul34(Vi, b0, R);    // the draw's buffer-0 node in the world
        coop_skin_mul34(Vi, pal, P0);  // and its palette's matrix 0 (a body's Hip)
        bool body;
        const int who = zown_skinned(g_pup, P0, (int)n, now, &body);
        {   // LARECOMP_ZSKIN_OWN_LOG=1: now and then, whose model each skinned draw's root is (and our actors' matrices)
            static int on = -1, left;
            static uint64_t at;
            if (on < 0) on = getenv("LARECOMP_ZSKIN_OWN_LOG") != NULL;
            if (on && now >= at + 200) at = now, left = 60;
            if (on && left > 0 && now == at) {
                left--;
                for (int w = 0; w < ZOWN_PUPPETS; w++) {   // (how near is the nearest node of this puppet?)
                    int bi = -1; float bd = 1e18f, btr = 0;
                    for (int i = 0; i < g_pup[w].nnode; i++) {
                        const float *o = g_pup[w].node[i];
                        float dx = o[3] - P0[3], dy = o[7] - P0[7], dz = o[11] - P0[11], d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < bd) bd = d2, bi = i, btr = o[0] * P0[0] + o[1] * P0[1] + o[2] * P0[2] + o[4] * P0[4] + o[5] * P0[5] + o[6] * P0[6] + o[8] * P0[8] + o[9] * P0[9] + o[10] * P0[10];
                    }
                    if (bi >= 0 && bd < 400.0f) LOG("[own]   n=%u puppet %d: nearest node %d at %.2f, trace %.4f, age %llu, roots %d\n", n, w, bi, sqrtf(bd), btr, (unsigned long long)(now - g_pup[w].node_frame), g_pup[w].nroot);
                }
                const float *m = g_pup[0].root[(g_pup[0].at + ZOWN_KEEP - 1) % ZOWN_KEEP];
                LOG("[own] f%llu n=%u verts %u pal0 (%.1f %.1f %.1f) b0 (%.1f %.1f %.1f) -> %s | actor %d: (%.1f %.1f %.1f) | partner (%.0f %.0f %.0f)\n", (unsigned long long)now, n, d->count, P0[3], P0[7], P0[11], R[3], R[7], R[11],
                    body ? "BODY" : who >= 0 ? "hers" : "-", g_pup[0].nroot, m[3], m[7], m[11], g_part_pos[0], g_part_pos[1], g_part_pos[2]);
            }
        }
        if (body) {
            static uint64_t before;
            if (who == 0 && (before == 0 || now > before + ZOWN_LOST_AFTER)) LOG("[zskin] f%llu t=%.1f: her body is drawn and retargeted again\n", (unsigned long long)now, plat_now_ns() / 1e9);
            if (who == 0) before = now;
            atomic_store(&g_pup_seen[who], now);
        }
        if (who < 0 && n >= 100 && g_pup[0].nroot) {   // (the nearest thing with a body's palette that is not on our actor: how far off is it?)
            const float *root = g_pup[0].root[(g_pup[0].at + ZOWN_KEEP - 1) % ZOWN_KEEP];
            const float dx = P0[3] - root[3], dy = P0[7] - root[7], dz = P0[11] - root[11], d2 = dx * dx + dz * dz;
            if (!g_why.miss_n || d2 < g_why.miss_d) g_why.miss_d = d2, g_why.miss[0] = dx, g_why.miss[1] = dy, g_why.miss[2] = dz, g_why.miss_n = n, g_why.miss_verts = d->count;
        }
        if (who < 0) { g_stat_other++, g_why.not_hers++; return false; }   // somebody else: never touched, however close to the partner
        g_ti = who, own_body = body;
        if (!g_p2.ok || now > g_p2.frame + 30) { g_why.no_bones++; return false; }
        for (unsigned q = 0; q < sizeof g_zpieces / sizeof *g_zpieces; q++)
            if (g_zpieces[q].n == n && g_zpieces[q].verts == d->count) { model = coop_skin_model_by_name(g_zpieces[q].model); break; }
        if (model < 0 && n >= 100) model = coop_skin_model_by_name("Zelda_body");
        if (model < 0) { g_stat_hidden++; return true; }   // (a piece of hers we have no table for: better gone than floating)
    } else {
    uint64_t fp = fp_key(n, d->count, ni, ids[0]);
    float l1x = med[0] - lp[0], l1z = med[2] - lp[2];
    float dl1 = sqrtf(l1x * l1x + l1z * l1z);
    bool partner_here = rt_partner_link_pos(pp2);
    if (!partner_here && g_p2.ok && now <= g_p2.frame + 30) { memcpy(pp2, g_p2.pos, sizeof pp2); partner_here = true; }   // (the pose replay's partner)
    if (!partner_here) { if (g_p2mode && dl1 < 80.0f) fp_add(fp); return false; }   // (pose replay: Link's fingerprints come from his replayed pieces only; learning from draws near Link 1 also learned her puppet's pieces, which then were left alone and stood in her idle pose: the rod)   // learning: P2 does not exist, so every skinned draw near Link 1 is a part of Link's
    if (!g_p2.ok || now > g_p2.frame + 30) return false;
    float hx = med[0] - g_p2.waist[0], hz = med[2] - g_p2.waist[2];
    h2 = sqrtf(hx * hx + hz * hz);
    bool linkpart = fp_has(fp);
    bool near_p2 = linkpart ? (h2 < g_near && h2 < dl1) : h2 < 400.0f;   // (Zelda's puppet can lag P2 by a few steps; Link's parts are told by distance, hers by not being Link's)
    if (!linkpart) {
        for (unsigned q = 0; q < sizeof g_zpieces / sizeof *g_zpieces; q++)
            if (g_zpieces[q].n == n && g_zpieces[q].verts == d->count) { model = coop_skin_model_by_name(g_zpieces[q].model); break; }
        if (model < 0 && n >= 100) model = coop_skin_model_by_name("Zelda_body");
    }
    if (logging) LOG("[zskin] f%llu skinned draw n=%u %s verts %u ids %d (%u..) median (%.0f %.0f %.0f) %.0f from P2's waist -> %s%s%s\n", (unsigned long long)now, n, d->indexed ? "indexed" : "arrays", d->count, ni, ids[0],
                     med[0], med[1], med[2], h2, !near_p2 ? "other" : linkpart ? "P2 Link part" : model >= 0 ? "ZELDA " : "unknown near P2 (left alone)", model >= 0 && near_p2 && !linkpart ? coop_skin_model_name(model) : "", "");
    if (!near_p2) { g_stat_other++; return false; }
    if (linkpart) { g_stat_hidden++; g_cur_tint = g_recolor; return g_p2mode && g_hide != 0; }   // P2's own head / hair / hands / sword (Link's other models)
    {   // research / fix: LARECOMP_COOP_SKIN_HIDE_PIECES="n:verts@frame,..." hides her piece of that palette size and vertex count from that present frame on (which one is the rod?)
        static struct { uint32_t n, v; long from; } hp[16];
        static int nhp = -1;
        if (nhp < 0) {
            nhp = 0;   // (nothing by default: the rod was her wrists, node matrices without a table entry; see make_retarget.py)
            const char *e = getenv("LARECOMP_COOP_SKIN_HIDE_PIECES");
            while (e && *e && nhp < 16) { unsigned a, b; long f; int used = 0; if (sscanf(e, "%u:%u@%ld%n", &a, &b, &f, &used) < 3) break; hp[nhp].n = a, hp[nhp].v = b, hp[nhp].from = f, nhp++; e += used; if (*e == ',') e++; }
        }
        for (int q = 0; q < nhp; q++) if (hp[q].n == n && hp[q].v == d->count && (long)now >= hp[q].from) { g_stat_hidden++; return true; }
    }
    if (model < 0) return false;
    }
    // A node's own matrix id holds its WORLD matrix (its rigid vertices are node-local: NW4R), a blend id the weighted skin matrix. This used to be guessed per draw from the height of her
    // matrix 0 above the partner's feet, which flipped whenever the two stood on different ground (seen over about 1000 frames) and then bent her for a frame.
    if (g_z_local < 0) { const char *zl = getenv("LARECOMP_ZELDA_SKIN_LOCAL"); g_z_local = zl && *zl ? atoi(zl) != 0 : 1; }
    if (!g_p2mode && !strcmp(coop_skin_model_name(model), "Zelda_hair")) {
        static float hout[MAXN * 12];
        float Vi[12];
        coop_skin_inv_rigid(V, Vi);
        if (coop_skin_build(model, (const float (*)[12])g_p2.W, V, g_z_local, pal, n, hout)) {
            coop_skin_mul34(Vi, pal, g_hair.own);
            memcpy(g_hair.mv, hout, sizeof g_hair.mv);
            g_hair.frame = now;
            if (g_eye.frame == now) eye_rel();
        }
    }
    if (!g_p2mode && !strcmp(coop_skin_model_name(model), "Zelda_face")) {
        float Vi[12];
        coop_skin_inv_rigid(V, Vi);
        coop_skin_mul34(Vi, pal, g_own.W[ZN_MAX]);
        g_own.face_frame = now;
    }
    if (!g_p2mode && n >= ZN_MAX && !strcmp(coop_skin_model_name(model), "Zelda_body")) {
        float Vi[12];
        coop_skin_inv_rigid(V, Vi);
        for (int q = 0; q < ZN_MAX; q++) coop_skin_mul34(Vi, pal + q * 12, g_own.W[q]);
        g_own.n = ZN_MAX, g_own.frame = now;
        if (own_body) zown_nodes(&g_pup[g_ti], g_own.W[0], ZN_MAX, now);
    }
    if (logging) {
        static float tmp[MAXN * 12];
        LOG("[zskin] f%llu piece %s n=%u verts %u fs %016llx\n", (unsigned long long)now, coop_skin_model_name(model), n, d->count, (unsigned long long)fs_hash);
        if (coop_skin_build(model, (const float (*)[12])g_p2.W, V, g_z_local, pal, n, tmp)) stretch_report(d, pal, tmp, n, now, coop_skin_model_name(model));
    }
    if (g_ti == 1 && xr_fp_hide_head() && (!strcmp(coop_skin_model_name(model), "Zelda_face") || !strcmp(coop_skin_model_name(model), "Zelda_hair"))) {
        if (!strcmp(coop_skin_model_name(model), "Zelda_hair") && coop_skin_build(model, (const float (*)[12])g_p2.W, V, g_z_local, pal, n, g_cur.out)) {   // (her eyeballs are told by her hair's root)
            float Vi[12];
            coop_skin_inv_rigid(V, Vi);
            coop_skin_mul34(Vi, pal, g_hair.own);
            g_hair.frame = now;
        }
        g_zdraw_frame = now;
        g_stat_hidden++;
        return true;
    }
    if (g_ti == 1 && g_pass && xr_fp_hide_head()) {   // first person, the local Zelda: no arms on her body (Link's are not drawn there either), her hands at the controllers
        const char *mn = coop_skin_model_name(model);
        int side = !strcmp(mn, "Zelda_handL") ? 0 : !strcmp(mn, "Zelda_handR") ? 1 : -1;
        if (!strcmp(mn, "Zelda_body")) {
            // her body: nothing of it but the forearm sleeves. Her forearm entries sit on Link's forearm bones, which the runtime replaces by ones fixed to the controllers' hands (K from
            // the Zelda_handLfp / Rfp tables: his forearm in his hand node's frame), her upper arms run from each elbow back to the shoulder, and every other Link bone is NaN, so each triangle
            // with a vertex on the torso, head or legs is thrown away by the GPU. A hand without a controller pose takes its sleeve with it. Her shadow is the other pass: whole.
            int fm = coop_skin_model_by_name("Zelda_bodyns");   // (without the stole, whose panels hang in front of her forearms)
            if (fm < 0) fm = coop_skin_model_by_name("Zelda_body");   // (an older table)
            static float Wb[NLINK][12];
            if (fm >= 0 && n <= MAXN) {
                float Vi[12];
                static const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                static float If[NLINK][12], kd[16 * 12], ko[16 * 12];
                coop_skin_inv_rigid(V, Vi);
                for (int i = 0; i < NLINK * 12; i++) Wb[0][i] = NAN;
                for (int i = 0; i < NLINK; i++) memcpy(If[i], I, sizeof I);
                for (int sd = 0; sd < 2; sd++) {
                    float MV[12], Wh[12];
                    int hm = coop_skin_model_by_name(sd ? "Zelda_handRfp" : "Zelda_handLfp");
                    if (hm < 0 || !xr_fp_hand_view(sd, MV) || !coop_skin_build(hm, (const float (*)[12])If, I, 1, kd, 16, ko)) continue;
                    coop_skin_mul34(Vi, MV, Wh);
                    coop_skin_mul34(Wh, ko + 15 * 12, Wb[sd ? 5 : 3]);   // (palette bones 3 / 5 = armL2 / armR2)
                    float *u = Wb[sd ? 4 : 2], *f = Wb[sd ? 5 : 3];   // the upper arm: from the elbow back to the shoulder (xr_arm_pose.h, as Link's); through the face: one point behind the elbow
                    float eye[3], heading;
                    if (!xr_fp_eye_world(eye) || !xr_fp_view_heading(&heading) || !xr_arm_upper(sd, f, eye, heading, u)) {
                        memset(u, 0, 48);
                        for (int k = 0; k < 3; k++) u[k * 4 + 3] = f[k * 4 + 3] - f[k * 4] * 6.0f;
                    }
                }
                if (coop_skin_build(fm, (const float (*)[12])Wb, V, g_z_local, pal, n, g_cur.out)) {
                    g_cur.mode = 1, g_cur.model = fm, g_cur.addr = pa, g_cur.size = psz, g_cur.frame = now, g_cur.n = n, g_cur.ready = true;
                    memcpy(g_cur.V, V, sizeof g_cur.V);
                    g_b0.on = false;
                    g_zdraw_frame = now;
                    g_stat_zdraw++;
                    return false;
                }
            }
        } else if (side >= 0) {
            float MV[12], Vi[12], Wh[12];
            static float Wf[NLINK][12];
            int fm = coop_skin_model_by_name(side ? "Zelda_handRfp" : "Zelda_handLfp");
            g_zdraw_frame = now;
            if (fm < 0 || !xr_fp_hand_view(side, MV) || n > MAXN) { g_stat_hidden++; return true; }   // (no controller pose: no hand, as with Link's)
            coop_skin_inv_rigid(V, Vi);
            coop_skin_mul34(Vi, MV, Wh);
            for (int i = 0; i < NLINK; i++) memcpy(Wf[i], Wh, sizeof Wh);
            if (!coop_skin_build(fm, (const float (*)[12])Wf, V, g_z_local, pal, n, g_cur.out)) { g_stat_hidden++; return true; }
            g_cur.mode = 1, g_cur.model = fm, g_cur.addr = pa, g_cur.size = psz, g_cur.frame = now, g_cur.n = n, g_cur.ready = true;
            memcpy(g_cur.V, V, sizeof g_cur.V);
            g_b0.on = false;
            g_fp_hands_frame = now;
            g_stat_zdraw++;
            return false;
        }
    }
    if (logging && d->count == 132 && !strcmp(coop_skin_model_name(model), "Zelda_face")) dump_bufs(slots, n == 24 ? "eye (palette 24)" : "eye (palette 25)", now, pal, V);
    if (test_mode(now) == 3 || (test_mode(now) == 5 && d->count == 132 && !strcmp(coop_skin_model_name(model), "Zelda_face"))) { g_zdraw_frame = now; return false; }
    // Buffer 0 of a skinned draw holds one more matrix at float 16: the model's root in view space (her face / eye draws have her own head there, per a buffer dump). Moving it with the piece
    // (test mode 6 only) changed nothing visible, so it is left as the game set it.
    g_b0.on = false;
    if (!g_p2mode && test_mode(now) == 6 && strcmp(coop_skin_model_name(model), "Zelda_body") && slots[0] && slots[1] >= 112 && plausible_range(slots[0], slots[1])) {
        static float o2[MAXN * 12];
        const float *b0 = (const float *)(uintptr_t)slots[0] + 16;
        if (unit_rows(b0) && unit_rows(pal) && coop_skin_build(model, (const float (*)[12])g_p2.W, V, g_z_local, pal, n, o2)) {
            float Pi[12], rel[12];
            coop_skin_inv_rigid(pal, Pi);
            coop_skin_mul34(Pi, b0, rel);
            coop_skin_mul34(o2, rel, g_b0.mv);
            g_b0.addr = slots[0], g_b0.on = true;
        }
    }
    g_cur.mode = 1, g_cur.model = model, g_cur.addr = pa, g_cur.size = psz, g_cur.frame = now, g_cur.n = n, g_cur.ready = false;
    memcpy(g_cur.V, V, sizeof g_cur.V);
    if (!g_p2mode && g_pass && model < ZREL_MODELS && n <= MAXN && unit_rows(pal) && coop_skin_build(model, (const float (*)[12])g_p2.W, V, g_z_local, pal, n, g_cur.out)) {
        float Pi[12];
        g_cur.ready = true;
        coop_skin_inv_rigid(pal, Pi);
        for (uint32_t j = 0; j < n; j++) coop_skin_mul34(Pi, g_cur.out + j * 12, g_rel[model].X[j]), coop_skin_mul34(Pi, pal + j * 12, g_rel[model].Q[j]);
        if (g_rel[model].frame != now || n > g_rel[model].n) g_rel[model].n = n;
        g_rel[model].frame = now;
    }
    memcpy(g_cur.med_before, med, sizeof med);
    g_stat_zdraw++;
    g_zdraw_frame = now;
    static uint64_t said;
    if (now >= said + 1200) { said = now; LOG("[zskin] f%llu: P2 palette captures %u, P2 draws hidden %u, Zelda draws retargeted %u, others left %u; skinned draws of another pass left alone %u; her rigid pieces retargeted %u; shadow pass: %u skinned, %u rigid carried over\n", (unsigned long long)now, g_stat_p2cap, g_stat_hidden, g_stat_zdraw, g_stat_other, g_stat_otherpass, g_stat_rigid, g_stat_shadow, g_stat_shadow_rigid); }
    return false;
}

static bool patch_cbuf(int stage, int idx, uint64_t addr, uint64_t size, void *out, uint64_t cap);
bool zskin_patch_cbuf(int stage, int idx, uint64_t addr, uint64_t size, void *out, uint64_t cap) {
    if (stage == 0 && idx >= 0 && idx < 8) g_ask |= 1u << idx;
    bool r = patch_cbuf(stage, idx, addr, size, out, cap);
    if (r && idx >= 0 && idx < 8) g_done |= 1u << idx;
    return r;
}
static bool patch_cbuf(int stage, int idx, uint64_t addr, uint64_t size, void *out, uint64_t cap) {
    if (g_cur.mode == 2) {   // a rigid piece of hers: model-view in buffer 0 at float 16, its rotation in buffer 1 at float 24
        if (stage != 0 || idx > 1 || !addr || size > cap) return false;
        const float *src = (const float *)(uintptr_t)addr;
        if (idx == 0) {
            if (addr != g_rig.addr || size < 112) return false;
            memcpy(out, src, size);
            memcpy((float *)out + 16, g_rig.mv, sizeof g_rig.mv);
            return true;
        }
        if (size < (24 + 12) * 4 || g_rig.keep1) return false;
        for (int i = 0; i < 12; i++) if (fabsf(src[24 + i] - (i % 4 == 3 ? 0 : g_rig.orig[i])) > 1e-3f) return false;   // (not every rigid shader keeps the rotation there)
        memcpy(out, src, size);
        for (int i = 0; i < 12; i++) ((float *)out)[24 + i] = i % 4 == 3 ? 0 : g_rig.mv[i];
        return true;
    }
    if (g_cur.mode == 1 && stage == 0 && idx == 0) {
        if (!g_b0.on || addr != g_b0.addr || size < 112 || size > cap) return false;
        memcpy(out, (const void *)(uintptr_t)addr, size);
        memcpy((float *)out + 16, g_b0.mv, sizeof g_b0.mv);
        return true;
    }
    if (g_cur.mode != 1 || stage != 0 || idx < 3 || idx > 5 || !g_p2.ok) return false;
    if (idx == 3 && (addr != g_cur.addr || size != g_cur.size)) return false;
    if (idx != 3) {   // 4 / 5: the rotation parts; same matrix count as 3 (as seen on Link and Zelda draws)
        if (size != g_cur.size) return false;
    }
    if (!g_cur.ready) {
        coop_skin_build(g_cur.model, (const float (*)[12])g_p2.W, g_cur.V, g_z_local, (const float *)(uintptr_t)g_cur.addr, g_cur.n, g_cur.out);
        g_cur.ready = true;
    }
    uint64_t sz = size < (uint64_t)g_cur.n * 48 ? size : (uint64_t)g_cur.n * 48;
    if (g_cur.n > MAXN || sz > cap) return false;
    memcpy(out, g_cur.out, sz);
    if (idx != 3) {
        float *o = (float *)out;
        coop_skin_rot_only(o, (uint32_t)(sz / 48));
    } else if (g_log_at >= 0 && g_cur.frame >= (uint64_t)g_log_at && g_cur.frame < (uint64_t)g_log_at + 2) {
        // where the retargeted bones went (median of the original entries vs the new ones, world space)
        float Vi[12], w[3];
        const float *pal = (const float *)out;
        coop_skin_inv_rigid(g_cur.V, Vi);
        float xs[MAXN], ys[MAXN], zs[MAXN];
        int k = 0;
        for (uint32_t i = 0; i < g_cur.n && k < MAXN; i++) { coop_skin_world_pos(g_cur.V, pal + i * 12, w); xs[k] = w[0], ys[k] = w[1], zs[k] = w[2]; k++; }
        qsort(xs, k, 4, cmpf), qsort(ys, k, 4, cmpf), qsort(zs, k, 4, cmpf);
        LOG("[zskin] f%llu retargeted %s palette (%u): median bone before (%.0f %.0f %.0f) -> after (%.0f %.0f %.0f); entry0 -> (%.1f %.1f %.1f)\n", (unsigned long long)g_cur.frame, coop_skin_model_name(g_cur.model), g_cur.n,
            g_cur.med_before[0], g_cur.med_before[1], g_cur.med_before[2], xs[k / 2], ys[k / 2], zs[k / 2], pal[3], pal[7], pal[11]);
        static const int show[] = {0, 1, 2, 3, 4, 5, 6, 7, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
        const float *op = (const float *)(uintptr_t)g_cur.addr;
        LOG("[zskin]   %s entries, world relative to P2's feet: id orig -> new:", coop_skin_model_name(g_cur.model));
        for (unsigned q = 0; q < sizeof show / sizeof *show; q++) {
            int i = show[q];
            if ((uint32_t)i >= g_cur.n) break;
            float a[3], b[3];
            coop_skin_world_pos(g_cur.V, op + i * 12, a);
            coop_skin_world_pos(g_cur.V, pal + i * 12, b);
            LOG(" %d (%.0f,%.0f,%.0f)->(%.0f,%.0f,%.0f)", i, a[0] - g_p2.pos[0], a[1] - g_p2.pos[1], a[2] - g_p2.pos[2], b[0] - g_p2.pos[0], b[1] - g_p2.pos[1], b[2] - g_p2.pos[2]);
        }
        LOG("\n");
        (void)Vi;
    }
    return true;
}

// exec.c: the per-draw tint (fragment shaders write c0.rgb = mix(c, tint.rgb * lum^gamma + glow * lum, strength)): P2's Link, recoloured warm pink-rose in recolor mode.
// Strength stays moderate so skin keeps a warm tone (pale skin looks like a corpse).
bool zskin_tint(float tint[8]) {
    if (!g_on || !g_cur_tint) return false;
    static float t[8] = {1.60f, 0.86f, 1.02f, 0.78f, 0.14f, 0.04f, 0.07f, 1.0f};   // rgb multiplier on luminance + strength .5 ; glow rgb (warm lift) ; gamma 1
    memcpy(tint, t, sizeof t);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- the pose replay path
// Any thread: where the partner's feet are in the world (from his last replayed body palette). Game thread: coop_avatar.c puts Zelda's NPC there so that her draws exist.
bool zskin_partner_world(float pos[3]) {
    uint64_t f = atomic_load(&g_part_frame);
    if (!f || renderer_present_count() > f + 30) return false;
    memcpy(pos, g_part_pos, sizeof g_part_pos);
    return true;
}

// Render thread, from coop_skin.c's skin hook, before each of the partner's replayed pieces: learns Link's draw fingerprints, captures his body palette (the 359 matrices: the partner's bones as the replay
// has set them, view space) as world bones, and, once Zelda's own pieces are being drawn, skips his body pieces: her mesh stands in for them. Returns true if it set `res`.
static bool replay_piece(const CoopPoseDraw *d, CoopPoseSkin *res);
bool zskin_replay_piece(const CoopPoseDraw *d, CoopPoseSkin *res) {
    int keep = g_ti;
    g_ti = 0;   // (the replayed partner)
    bool r = replay_piece(d, res);
    g_ti = keep;
    return r;
}
static bool replay_piece(const CoopPoseDraw *d, CoopPoseSkin *res) {
    if (g_on < 0) init();
    if (!g_on || g_p2mode || !coop_skin_zelda_wanted()) return false;
    uint64_t now = renderer_present_count();
    {
        static uint64_t next;
        if (now >= next && g_why.shown < 20 && (!g_zdraw_frame || now > g_zdraw_frame + 60)) {
            if (next) {
                const float *root = g_pup[0].nroot ? g_pup[0].root[(g_pup[0].at + ZOWN_KEEP - 1) % ZOWN_KEEP] : NULL;
                LOG("[zskin] f%llu: she is not drawn: skinned draws %u (no view %u, other target %u, not on her actor %u, no partner bones %u), bones %s from f%llu (link_k %d), actor %s at (%.0f %.0f %.0f), nearest other body n=%u verts %u at (%.0f %.0f %.0f) from it\n",
                    (unsigned long long)now, g_why.skinned, g_why.noview, g_why.otherpass, g_why.not_hers, g_why.no_bones, g_p2.ok ? "seen" : "never", (unsigned long long)g_p2.frame, g_link_k,
                    root ? "there" : "none", root ? root[3] : 0, root ? root[7] : 0, root ? root[11] : 0, g_why.miss_n, g_why.miss_verts, g_why.miss[0], g_why.miss[1], g_why.miss[2]);
                g_why.shown++;
            }
            g_why.skinned = g_why.noview = g_why.otherpass = g_why.not_hers = g_why.no_bones = g_why.miss_n = 0;
            next = now + 300;
        }
    }
    if (!d->rigid && d->nbones > 0) fp_add(fp_key(d->nbones, d->vertices, 0, 0));
    const float *V = view_main();
    if (!d->rigid && d->nbones >= 300 && !d->hidden && d->bones && V && g_link_k >= 0) {
        coop_skin_link_world(d->bones, V, g_link_k, g_p2.W);
        const float *w = g_p2.W[LINK_WAIST];
        g_p2.waist[0] = w[3], g_p2.waist[1] = w[7], g_p2.waist[2] = w[11];
        g_p2.pos[0] = w[3], g_p2.pos[1] = w[7] - 103.0f, g_p2.pos[2] = w[11];
        g_p2.frame = now, g_p2.ok = true;
        memcpy(g_part_pos, g_p2.pos, sizeof g_part_pos);
        atomic_store(&g_part_frame, now);
        float wx = V[0] * w[3] + V[1] * w[7] + V[2] * w[11] + V[3], wy = V[4] * w[3] + V[5] * w[7] + V[6] * w[11] + V[7], wz = V[8] * w[3] + V[9] * w[7] + V[10] * w[11] + V[11];
        if (wz < -100.0f && wz > -2500.0f && fabsf(wx) < -0.6f * wz && fabsf(wy) < -0.4f * wz) {
            atomic_store(&g_pup_wanted[0], now);
            static uint64_t shown;   // (how long the partner is on screen before her figure is there)
            if (!g_zdraw_frame || now > g_zdraw_frame + 120) {
                if (!shown || now > shown + 120) LOG("[zskin] f%llu t=%.1f: the partner is on screen, her figure not yet\n", (unsigned long long)now, plat_now_ns() / 1e9);
                shown = now;
            }
        }
        atomic_store(&g_pup_bones, g_p2.ok ? g_p2.frame : 0);
    }
    static uint64_t hand_frame[2];
    for (int s = 0; s < 2; s++) if (hand_frame[s] && now > hand_frame[s] + 10) coop_skin_set_hand(s, NULL), hand_frame[s] = 0;
    if (d->rigid && d->kind == COOP_KIND_HANDS && !d->hidden && d->bones && V && g_p2.ok) {   // which way his hand is turned: her hands follow it
        float Vi[12], H[12], dist[2];
        coop_skin_inv_rigid(V, Vi), coop_skin_mul34(Vi, d->bones, H);
        for (int s = 0; s < 2; s++) {
            const float *F = g_p2.W[s ? 5 : 3];
            dist[s] = 0;
            for (int i = 0; i < 3; i++) { const float e = H[i * 4 + 3] - (F[i * 4 + 3] + F[i * 4] * 26.5f); dist[s] += e * e; }
        }
        const int s = dist[1] < dist[0];
        if (dist[s] < 20.0f * 20.0f) coop_skin_set_hand(s, H), hand_frame[s] = now;
    }
    if (g_log_at >= 0 && now >= (uint64_t)g_log_at && now < (uint64_t)g_log_at + 2)
        LOG("[zskin] f%llu replayed piece kind %d verts %u tag %u %s%s nbones %u\n", (unsigned long long)now, d->kind, d->vertices, d->tag, d->rigid ? "rigid" : "skinned", d->hidden ? " hidden" : "", d->nbones);
    static long k1_from = -2;   // LARECOMP_COOP_SKIN_KIND1_FROM=<present frame>: from there the partner's pieces that are not in Link's body table (sword, sheath, shield, held things) are not drawn (is the rod one of them?)
    if (k1_from == -2) { const char *e = getenv("LARECOMP_COOP_SKIN_KIND1_FROM"); k1_from = e ? atol(e) : -1; }
    if (k1_from >= 0 && (long)now >= k1_from && d->kind < 0 && g_zdraw_frame && now <= g_zdraw_frame + 30) { res->skip = true; return true; }
    bool body = false;
    switch (d->kind) {
        case COOP_KIND_SHIRT: case COOP_KIND_TABARD: case COOP_KIND_LOWER: case COOP_KIND_BUCKLE: case COOP_KIND_HAIR: case COOP_KIND_FACE: case COOP_KIND_EYES:
        case COOP_KIND_HANDS: case COOP_KIND_TUNIC: case COOP_KIND_HAT: case COOP_KIND_SLEEVES: case COOP_KIND_LEGS: case COOP_KIND_BELT: body = true; break;
        default: break;
    }
    // A SKINNED piece of his that the table does not know is clothing too (the knight uniform's chain mail hung at her waist in Skyloft); rigid unknown pieces are things he carries
    // (sword, sheath, shield, items) and stay.
    if (!body && d->kind < 0 && !d->rigid) body = true;   // (the chain mail is one of his big-palette pieces: 1284 vertices, 300 matrices)
    static ZownGap gap;
    static uint64_t asked;
    static int fig, said = ZOWN_FIG_HER;
    if (now != asked) {
        asked = now, fig = g_recolor ? ZOWN_FIG_LINK : zown_figure(&gap, now, g_zdraw_frame, atomic_load(&g_pup_away));
        if (fig != said) said = fig, LOG("[zskin] f%llu t=%.1f: the partner is drawn as %s\n", (unsigned long long)now, plat_now_ns() / 1e9, fig == ZOWN_FIG_HER ? "Zelda" : fig == ZOWN_FIG_NOBODY ? "nobody (her figure is on its way)" : "LINK IN PINK: her figure does not come");
    }
    if (fig == ZOWN_FIG_NOBODY || (body && fig == ZOWN_FIG_HER)) { res->skip = true; return true; }
    return false;
}
