// sshd-quest VR: Link's body in first person (see xr_body.h).
#include "xr_body.h"
#include <stdatomic.h>
#include "xr_eye.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_view.h"
#include "xr_firstperson.h"
#include "xr_arms.h"
#include "xr_fx.h"
#include "xr_maincopy.h"
#include "xr_item_axis.h"
#include "xr_hand_side.h"
#include "xr_sling.h"

extern uint64_t renderer_present_count(void);
static long g_log_at = -2;

static void palette_dump(const uint64_t *slots, const float *V, const float lp[3]) {
    // every bone of the biggest palette (slot 3: 3x4 per bone, view space) as a world position relative to Link
    uint64_t sz = slots[7], a = slots[6];
    if (!a || sz < 48 * 8) return;
    const float *u = (const float *)(uintptr_t)a;
    LOG("[body]   palette world positions near Link (idx dx dy dz), %llu bones:", (unsigned long long)(sz / 48));
    int shown = 0;
    for (uint64_t i = 0; i < sz / 48; i++) {
        const float *m = u + i * 12;
        float t[3] = {m[3] - V[3], m[7] - V[7], m[11] - V[11]};
        float w[3];
        for (int c = 0; c < 3; c++) w[c] = V[0 * 4 + c] * t[0] + V[1 * 4 + c] * t[1] + V[2 * 4 + c] * t[2];
        float d[3] = {w[0] - lp[0], w[1] - lp[1], w[2] - lp[2]};
        if (fabsf(d[0]) < 260 && fabsf(d[1]) < 260 && fabsf(d[2]) < 260) { LOG(" %llu(%.0f,%.0f,%.0f)", (unsigned long long)i, d[0], d[1], d[2]); shown++; }
    }
    LOG(" [%d shown]\n", shown);
}

static bool plausible_range(uint64_t a, uint64_t n) { return a >= GUEST_LO && n && a + n < GUEST_HI; }

static void attr_dump(const XrBodyDraw *d) {
    LOG("[body]   %s count %u first %u itype %u iaddr %llx basev %d; attrs:", d->indexed ? "indexed" : "arrays", d->count, d->first, d->itype, (unsigned long long)d->iaddr, d->base_vertex);
    for (int i = 0; i < d->n; i++) {
        LOG(" [loc %u fmt %#x off %u stride %u buf %llx+%llu", d->a[i].loc, d->a[i].fmt, d->a[i].off, d->a[i].stride, (unsigned long long)d->a[i].base, (unsigned long long)d->a[i].size);
        if (d->a[i].stride && plausible_range(d->a[i].base, d->a[i].size)) {
            const uint8_t *b = (const uint8_t *)(uintptr_t)d->a[i].base;
            uint64_t nv = d->a[i].size / d->a[i].stride;
            if (nv > 3000) nv = 3000;
            uint8_t mn[16], mx[16];
            memset(mn, 255, 16), memset(mx, 0, 16);
            for (uint64_t v = 0; v < nv; v++)
                for (int c = 0; c < 16 && d->a[i].off + c < d->a[i].stride; c++) {
                    uint8_t x = b[v * d->a[i].stride + d->a[i].off + c];
                    if (x < mn[c]) mn[c] = x;
                    if (x > mx[c]) mx[c] = x;
                }
            LOG(" v0:");
            for (int c = 0; c < 8 && d->a[i].off + c < d->a[i].stride; c++) LOG("%02x", b[d->a[i].off + c]);
            LOG(" bytes min..max:");
            for (int c = 0; c < 8 && d->a[i].off + c < d->a[i].stride; c++) LOG(" %u..%u", mn[c], mx[c]);
        }
        LOG("]");
    }
    LOG("\n");
}

static void research_log(const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h, const XrBodyDraw *d) {
    if (g_log_at == -2) { const char *e = getenv("LARECOMP_SSHD_BODY_LOG"); g_log_at = e ? atol(e) : -1; }
    if (g_log_at < 0) return;
    extern uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    if (f < (uint64_t)g_log_at || f >= (uint64_t)g_log_at + 2) return;
    static uint64_t cur; static int n;
    if (f != cur) {
        cur = f, n = 0;
        float lp[3], ly;
        if (xr_view_player(lp, &ly)) LOG("[body] f%llu Link at %.1f %.1f %.1f yaw %.3f\n", (unsigned long long)f, lp[0], lp[1], lp[2], ly);
        else LOG("[body] f%llu no Link\n", (unsigned long long)f);
    }
    if (n++ >= 700) return;
    char line[2048];
    int o = snprintf(line, sizeof line, "[body] f%llu #%d fs %016llx cnt %u rt %ux%u slots", (unsigned long long)f, n, (unsigned long long)fs_hash, d->count, rt_w, rt_h);
    for (int s = 0; s < nslots && s < 6; s++) {
        uint64_t a = slots[s * 2], sz = slots[s * 2 + 1];
        if (!a) continue;
        o += snprintf(line + o, sizeof line - o, " s%d:%llu", s, (unsigned long long)sz);
    }
    LOG("%s\n", line);
    attr_dump(d);
    {   static uint64_t pal_frame; float lp[3], ly;
        const float *u0 = (const float *)(uintptr_t)slots[0];
        if (pal_frame != f && slots[7] >= 8000 && slots[1] >= 112 && xr_view_player(lp, &ly)) { pal_frame = f; palette_dump(slots, u0 + 16, lp); }
    }
    for (int s = 0; s < nslots && s < 6; s++) {
        uint64_t a = slots[s * 2], sz = slots[s * 2 + 1];
        if (!a || sz < 96) continue;
        const float *u = (const float *)(uintptr_t)a;
        uint64_t nm = sz / 48;
        if (s == 0) {  // (camera block: P and the view)
            LOG("[body]   s0 +0..: P %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f; V %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], u[16], u[17], u[18], u[19], u[20], u[21], u[22], u[23], u[24], u[25], u[26], u[27]);
            continue;
        }
        LOG("[body]   s%d size %llu (%llu x 3x4)", s, (unsigned long long)sz, (unsigned long long)nm);
        for (int b = 0; b < 3 && (uint64_t)b < nm; b++) {
            const float *m = u + b * 12;
            LOG(" b%d[%.2f %.2f %.2f %.2f|%.2f %.2f %.2f %.2f|%.2f %.2f %.2f %.2f]", b, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]);
        }
        LOG("\n");
    }
}

// ---------------------------------------------------------------------------------------------------------------- first person
// SSHD's skinned meshes (Link, NPCs, some props) are drawn with RIGID skinning: vertex attribute 0 is one u32 bone index per vertex (fmt 0xb),
// attribute 1 the position, and the vertex stage's constant buffer slot 3 is that model's bone palette: 3x4 row-major matrices already
// multiplied by the view (translation in column 3: the bone's position in view space). The draw's s0 block holds the same view at +16
// floats. So for each skinned draw into the main target: which bones do its vertices use, where are those bones relative to Link
// (world: R^T (t - tv), then minus his position), and a mesh whose bones sit in the head zone (above his shoulders, near his vertical axis) is
// his head / face / hair / hat. A mesh whose bones are away from the axis at arm height is an arm / hand (LARECOMP_SSHD_FP_ARMS=hide).
#define BONE_MAX 512
typedef struct { uint64_t key; uint32_t sig; uint16_t n; uint16_t ids[240]; bool valid; } BoneSet;
#define SETS 256
static BoneSet g_sets[SETS];
static int g_fp_log = -2, g_arms = -1, g_body_on = -1;
static float g_head_dy = 100.0f, g_head_r = 30.0f;   // head zone: more than this above his feet, within this of his vertical axis (game units, ~cm)

static uint32_t rd_u32(uint64_t a) { return *(const volatile uint32_t *)(uintptr_t)a; }

// The distinct bone ids the draw's vertices use (cached per vertex buffer: models keep their vertex data).
static BoneSet *bones_of(const XrBodyDraw *d, int attr) {
    uint64_t base = d->a[attr].base, off = d->a[attr].off, stride = d->a[attr].stride;
    if (d->indexed || !stride || !plausible_range(base, d->a[attr].size)) return NULL;  // (rigid skinned draws are non-indexed arrays in the game)
    uint64_t first = d->first, count = d->count;
    if ((first + count) * stride > d->a[attr].size) return NULL;
    uint64_t key = base * 0x9E3779B97F4A7C15ull ^ (count << 20) ^ (first << 40) ^ off;
    uint32_t sig = rd_u32(base + first * stride + off) * 31u + rd_u32(base + (first + count - 1) * stride + off) + rd_u32(base + (first + count / 2) * stride + off) * 7u;
    BoneSet *b = &g_sets[(key >> 20) % SETS];
    if (b->valid && b->key == key && b->sig == sig) return b;
    memset(b, 0, sizeof *b);
    b->key = key, b->sig = sig;
    uint8_t seen[BONE_MAX / 8] = {0};
    uint64_t step = count > 4000 ? count / 4000 : 1;
    for (uint64_t v = 0; v < count; v += step) {
        uint32_t id = rd_u32(base + (first + v) * stride + off);
        if (id >= BONE_MAX) return NULL;  // (not bone indices after all)
        if (!(seen[id >> 3] & (1u << (id & 7)))) {
            seen[id >> 3] |= (uint8_t)(1u << (id & 7));
            if (b->n < 240) b->ids[b->n++] = (uint16_t)id;
        }
    }
    b->valid = true;
    return b;
}

static int cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }

// The main camera's view: the 3x4 at +16 floats of the constant buffer of the draws with a perspective projection that most draws of the frame share
// (props and skinned meshes carry their own model-view there instead). The bone palettes of every pass are premultiplied by THIS view.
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
    {   // (never another pass's camera: a mirror floor draws the world a second time, xr_maincopy.h)
        static const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        float cam[12];
        if (xr_fp_to_view(I, cam) && !xr_same_view(u + 16, cam)) return;
    }
    for (int i = 0; i < 6; i++) {
        if (g_vc[i].n && !memcmp(g_vc[i].v, u + 16, 48)) { g_vc[i].n++; return; }
    }
    for (int i = 0; i < 6; i++) if (!g_vc[i].n) { memcpy(g_vc[i].v, u + 16, 48), g_vc[i].n = 1; return; }
}
// the view of this frame so far (3+ draws share it), else the last frame's
static const float *view_main(void) {
    int b = 0;
    for (int i = 1; i < 6; i++) if (g_vc[i].n > g_vc[b].n) b = i;
    if (g_vc[b].n >= 3) return g_vc[b].v;
    return g_vmain_ok ? g_vmain : NULL;
}

// the k-th smallest of a[0..n) (what a sorted a[k] would hold): quickselect, in place
static float kthf(float *a, int n, int k) {
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        float pv = a[(lo + hi) / 2];
        int i = lo, j = hi;
        while (i <= j) {
            while (a[i] < pv) i++;
            while (a[j] > pv) j--;
            if (i <= j) { float t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
        }
        if (k <= j) hi = j;
        else if (k >= i) lo = i;
        else break;
    }
    return a[k];
}

typedef struct { bool ok; int nb; float dy, rad, dyr[2], dx, dz; } BoneStat;
// Median height above Link's feet and median distance from his vertical axis of the draw's bones (absolute world coordinates).
static bool bone_stat(const uint64_t *slots, const BoneSet *bs, const float lp[3], BoneStat *out) {
    uint64_t pa = slots[6], psz = slots[7];
    const float *V = view_main();
    if (!pa || psz < 48 || !V) return false;
    const float *P = (const float *)(uintptr_t)pa;
    uint64_t nbones = psz / 48;
    float dys[240], rads[240], dxs[240], dzs[240];
    int n = 0;
    for (int i = 0; i < bs->n; i++) {
        if (bs->ids[i] >= nbones) continue;
        const float *m = P + bs->ids[i] * 12;
        float t[3] = {m[3] - V[3], m[7] - V[7], m[11] - V[11]}, w[3];
        for (int c = 0; c < 3; c++) w[c] = V[0 * 4 + c] * t[0] + V[1 * 4 + c] * t[1] + V[2 * 4 + c] * t[2];
        float dx = w[0] - lp[0], dy = w[1] - lp[1], dz = w[2] - lp[2];
        dys[n] = dy, rads[n] = sqrtf(dx * dx + dz * dz), dxs[n] = dx, dzs[n] = dz;
        n++;
    }
    if (!n) return false;
    // (was four qsort calls for every skinned draw, ~1 % of the game thread: only the medians and the range of dy are used)
    float dlo = dys[0], dhi = dys[0];
    for (int i = 1; i < n; i++) { if (dys[i] < dlo) dlo = dys[i]; if (dys[i] > dhi) dhi = dys[i]; }
    out->dx = kthf(dxs, n, n / 2), out->dz = kthf(dzs, n, n / 2);
    out->nb = n, out->dy = kthf(dys, n, n / 2), out->rad = kthf(rads, n, n / 2), out->dyr[0] = dlo, out->dyr[1] = dhi;
    out->ok = true;
    return true;
}

// ---- arms: a per-bone mask on Link's bone palette (rigid skinning: one bone per vertex, so a bone whose 3x3 is zeroed collapses every vertex it owns
// to its own origin = degenerate triangles = invisible). The palette is shared by all of his skinned draws (body, sleeves, hands, head), so one patched copy hides
// the arms in all of them, per vertex. The game's own memory is not touched: the draw gets a copy through ubuf slot 3 (exec.c snapshots it right after).
#define PAL_RING 192
#define PAL_MAX 0x4800
static uint8_t g_pal_ring[PAL_RING][PAL_MAX] __attribute__((aligned(16)));
static int g_pal_next;
static struct { uint32_t nb; uint8_t arm[BONE_MAX]; } g_arm_sets[4];     // sticky: a bone seen as an arm stays one (a palette is told by its bone count)
static float g_arm_lat = 17.0f, g_arm_dy_lo = 58.0f, g_arm_dy_hi = 140.0f;
static char g_arm_list[BONE_MAX]; static int g_arm_list_on = -1;
static long g_pal_log = -2;
static int g_arms_hidden_frame_n; static uint64_t g_arms_hidden_frame;

static void arm_env(void) {
    g_arm_list_on = 0;
    const char *e = getenv("LARECOMP_SSHD_FP_ARM_BONES");   // "a-b,c": explicit bone ids (calibrated for the base game's Link)
    if (e && *e) {
        g_arm_list_on = 1;
        for (const char *q = e; *q;) {
            char *end; long a = strtol(q, &end, 10), b = a;
            if (*end == '-') b = strtol(end + 1, &end, 10);
            for (long k = a; k <= b && k < BONE_MAX; k++) if (k >= 0) g_arm_list[k] = 1;
            q = *end == ',' ? end + 1 : end;
            if (end == q && *q && *q != ',') break;
        }
    }
    if (getenv("LARECOMP_SSHD_FP_ARM_LAT")) g_arm_lat = (float)atof(getenv("LARECOMP_SSHD_FP_ARM_LAT"));
    if (getenv("LARECOMP_SSHD_FP_ARM_DY_LO")) g_arm_dy_lo = (float)atof(getenv("LARECOMP_SSHD_FP_ARM_DY_LO"));
    const char *l = getenv("LARECOMP_SSHD_FP_PAL_LOG");
    g_pal_log = l ? atol(l) : -1;
}

// Link's body draw: a rigid skinned draw (fmt 0xb) whose own bones (bs->ids) sit near him (st: median distance from his axis < 45, height -30..190). Only the arm-like bones of THIS
// draw's bone set are collapsed, in a copy of the palette made for this draw: the other draws that share the palette (furniture, the parrot, other characters: the 8928 / 17232 /
// 17664-byte palettes are shared by many models) keep theirs, so nothing near him is ever hidden by mistake. (Run 3: a palette-wide rule on the 44 / 24-bone head palettes never saw
// the body; its palette is 186 bones = 8928 bytes, which the first PAL_MAX of 8 KB also refused.)
static struct { uint64_t *slot; uint64_t orig; } g_restore[4]; static int g_nrestore;
static void remember_slot(uint64_t *slot) { if (g_nrestore < 4) g_restore[g_nrestore].slot = slot, g_restore[g_nrestore].orig = *slot, g_nrestore++; }
// exec.c draw() calls this right after draw_ (before the co-op capture reads the palettes / matrices): the original addresses go back
void xr_body_swap_slot(uint64_t *slot, uint64_t v) { remember_slot(slot); *slot = v; }
void xr_body_after_draw(void) { while (g_nrestore > 0) { g_nrestore--; *g_restore[g_nrestore].slot = g_restore[g_nrestore].orig; } }
static bool patch_arms(uint64_t *slots, const float lp[3], float ly, uint64_t now, const BoneSet *bs, const BoneStat *st, bool force) {
    uint64_t pa = slots[6], psz = slots[7];
    uint32_t nb = (uint32_t)(psz / 48);
    const float *V = view_main();
    if (!pa || nb < 10 || psz > PAL_MAX || !V || nb > BONE_MAX) return false;
    bool win = g_pal_log >= 0 && now >= (uint64_t)g_pal_log && now < (uint64_t)g_pal_log + 2;
    { static uint64_t wf; static int wn; if (win) { if (wf != now) wf = now, wn = 0; if (wn++ < 40) LOG("[arms] f%llu draw: palette %llx %u bones, %d own bones, median rad %.0f dy %.0f -> %s\n", (unsigned long long)now, (unsigned long long)pa, nb, bs->n, (double)st->rad, (double)st->dy, (st->rad < 45.0f && st->dy > -30.0f && st->dy < 190.0f) ? "Link's" : "not"); } }
    if (!force && !(st->rad < 45.0f && st->dy > -30.0f && st->dy < 190.0f)) return false;
    const float *P = (const float *)(uintptr_t)pa;
    float sn = sinf(ly), cs = cosf(ly);
    int set = -1;
    for (int k = 0; k < 4; k++) if (g_arm_sets[k].nb == nb) set = k;
    if (set < 0) { for (int k = 0; k < 4; k++) if (!g_arm_sets[k].nb) { set = k; g_arm_sets[k].nb = nb; break; } }
    if (set < 0) return false;
    uint8_t *arm = g_arm_sets[set].arm;
    bool log = win;
    static uint64_t logged_frame, logged_pal[6]; static int nlogged;
    if (logged_frame != now) logged_frame = now, nlogged = 0;
    for (int k = 0; k < nlogged; k++) if (logged_pal[k] == pa) log = false;
    if (log && nlogged < 6) logged_pal[nlogged++] = pa, LOG("[arms] f%llu body palette %llx, %u bones, draw uses %d; Link yaw %.2f; id:lateral/dy/rad[A=arm] ", (unsigned long long)now, (unsigned long long)pa, nb, bs->n, (double)ly);
    else log = false;
    int n_arm = 0;
    uint16_t mask[240];
    for (int j = 0; j < bs->n; j++) {
        uint32_t i = bs->ids[j];
        if (i >= nb) continue;
        const float *m = P + i * 12;
        float t[3] = {m[3] - V[3], m[7] - V[7], m[11] - V[11]}, w[3];
        for (int c = 0; c < 3; c++) w[c] = V[0 * 4 + c] * t[0] + V[1 * 4 + c] * t[1] + V[2 * 4 + c] * t[2];
        float dx = w[0] - lp[0], dz = w[2] - lp[2], dy = w[1] - lp[1], rad = sqrtf(dx * dx + dz * dz), lat = dx * cs - dz * sn;
        bool a = g_arm_list_on ? g_arm_list[i] != 0 : (fabsf(lat) > g_arm_lat && dy > g_arm_dy_lo && dy < g_arm_dy_hi && rad < 100.0f);
        if (a && !g_arm_list_on) arm[i] = 1;
        bool use = g_arm_list_on ? a : arm[i] != 0;
        if (use) mask[n_arm++] = (uint16_t)i;
        if (log) LOG(" %u:%.0f/%.0f/%.0f%s", i, (double)lat, (double)dy, (double)rad, use ? "A" : "");
    }
    if (log) LOG("\n");
    if (!n_arm) return false;
    uint8_t *dst = g_pal_ring[g_pal_next++ % PAL_RING];
    memcpy(dst, P, psz);
    float *Q = (float *)dst;
    for (int k = 0; k < n_arm; k++) {
        float *m = Q + mask[k] * 12;
        m[0] = m[1] = m[2] = m[4] = m[5] = m[6] = m[8] = m[9] = m[10] = 0.0f;   // (the translation column stays: the vertices collapse onto the bone)
    }
    remember_slot(&slots[6]);
    slots[6] = (uint64_t)(uintptr_t)dst;
    if (g_arms_hidden_frame != now) g_arms_hidden_frame = now, g_arms_hidden_frame_n = 0;
    if (++g_arms_hidden_frame_n == 1) { static int said; if (said++ < 6) LOG("[fp] arms: %d of this draw's %d bones masked (palette %u bones; lateral > %.0f, dy %.0f..%.0f)\n", n_arm, bs->n, nb, (double)g_arm_lat, (double)g_arm_dy_lo, (double)g_arm_dy_hi); }
    return true;
}

// Arms by mesh: Link's arms are separate meshes the co-op pose replay already names by vertex count (runtime/coop/coop_pose.c coop_pose_link_kind): the SLEEVES (1662
// vertices, skinned, palette in vertex constant buffer 3) and his HANDS (744 open / 750 gripping a sword, rigid pieces fixed to one bone, their model-view at float 16 of
// buffer 0). A draw of that size whose bone / matrix lies within 200 units of Link is his: it is not drawn (the whole draw, before it is begun; the co-op capture
// still sees it: exec.c's draw() runs pose_after_draw after draw_ whatever draw_ skipped, and the partner's copy is drawn with pose_drawing set, which this hook never
// touches, so the partner still sees the full body). The SHIRT (3162) is his torso and stays. Found in testing: the per-bone mask never fired because
// the sleeve is none of the bones-near-Link draws (see first-person.md).
// "Near Link" = near the CAMERA, in view space (the camera sits at his head in first person, so a palette bone or a matrix of his own parts is within a few metres of the view-space
// origin whatever the world coordinates are). The earlier test converted back to world with the main view and compared with his actor position: in Skyloft that came out 5000+ units off
// for every part of his (the palette-derived world position and the actor position differ by a constant horizontal offset there; his room is at the origin and hid it), so no part of his was
// ever found. lp stays in the signatures for the callers; it is not used.
static float link_dist(const float *m34, const float lp[3]) {   // distance of a view-space 3x4's translation from the camera (his eye)
    (void)lp;
    return sqrtf(m34[3] * m34[3] + m34[7] * m34[7] + m34[11] * m34[11]);
}
static bool world_near_link(const float *m34, const float lp[3], float maxd) {   // within maxd + 100 of the camera (maxd was the distance from his feet; the eye is ~150 up)
    return link_dist(m34, lp) < maxd + 100.0f;
}
// ---- Link's hands at the controllers: the hand draw (744 open / 750 gripping, rigid pieces) keeps its mesh, lighting and pipeline, its model-view (buffer 0, float 16, a 3x4 in view
// space) is replaced by the view times the controller's world matrix with the mesh frame on it (xr_firstperson.c xr_fp_hand_world). The draw gets a copy of the buffer through
// ubuf slot 0, put back right after the draw (xr_body_after_draw) so the co-op capture reads the game's own.
#define HB_RING 24
#define HB_MAX 65536
static uint8_t g_hb_ring[HB_RING][HB_MAX] __attribute__((aligned(16)));
static int g_hb_next;
static bool g_hand_hide_override;
uint32_t g_fp_hand_seen, g_fp_hand_placed, g_fp_hand_cnt[2], g_fp_hand_fail[6], g_fp_hand_sz, g_fp_hand_vbok, g_fp_hand_viavb;
float g_fp_hand_dmin = 1e9f; uint64_t g_fp_vb_lo, g_fp_vb_hi;   // (xr_firstperson.c prints them: hand draws seen / placed since the last line, the last two counts)
// The hand mesh's own axes, measured from its triangles (attribute 0 = float3 positions, a triangle list, the wrist at the mesh origin; area weighted, so the tessellation does not matter).
// The hand pieces are rigid on the hand bone, so the anatomical axes lie along the mesh's coordinate axes; each is found by a measure and then snapped to its axis:
//   fingers f   the axis the surface centroid lies along (the hand is long that way);
//   palm p      of the other two, the one the centroid is further off along, on the centroid's side: the hand is nearly symmetric across its width, but the curled fingers and the
//               thumb all lie on the palm side;
//   thumb t     the last axis, on the side of the THUMB LOBE: the surface that is well out on the palm side (over half the largest palm-side depth) but not far along the fingers
//               (under 0.7 of the reach) is the thumb, folded over the palm; the fingertips are further out. *score = that lobe's mean offset / the half width (0.6 on Link's open hand).
// (Not the long tail of the vertex scatter across the width: on these meshes that is the LITTLE finger's side, so every hand would be drawn thumb down.)
// *chir = (f x t) . p: +1 a LEFT hand, -1 a RIGHT hand (right hand, palm down, fingers forward: the thumb points left, f x t points up = away from the palm).
// A weak thumb score takes the thumb axis the last confident mesh had (the open and the gripping hand share the bone's frame). False: not readable / not decided.
static bool hand_mesh_frame(const XrBodyDraw *d, float f[3], float t[3], float pn[3], float *chir, float *score) {
    if (!d->n || d->indexed || !d->a[0].stride || d->count < 99 || d->count > 4002) return false;
    uint64_t base = d->a[0].base + (uint64_t)d->first * d->a[0].stride + d->a[0].off;
    if (!plausible_range(d->a[0].base, d->a[0].size) || (uint64_t)(d->first + d->count) * d->a[0].stride > d->a[0].size) return false;
    uint32_t nt = d->count / 3, st = d->a[0].stride;
    double c[3] = {0, 0, 0}, A = 0;
#define HTRI(i, k) ((const float *)(uintptr_t)(base + (uint64_t)((i) * 3 + (k)) * st))
    for (uint32_t i = 0; i < nt; i++) {
        const float *v0 = HTRI(i, 0), *v1 = HTRI(i, 1), *v2 = HTRI(i, 2);
        double e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]}, e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        double x[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]}, ar = 0.5 * sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
        for (int k = 0; k < 3; k++) c[k] += ar * (v0[k] + v1[k] + v2[k]) / 3.0;
        A += ar;
    }
    if (A < 1e-9) return false;
    for (int k = 0; k < 3; k++) c[k] /= A;
    int fa = fabs(c[0]) >= fabs(c[1]) && fabs(c[0]) >= fabs(c[2]) ? 0 : fabs(c[1]) >= fabs(c[2]) ? 1 : 2, o1 = (fa + 1) % 3, o2 = (fa + 2) % 3;
    int pa = fabs(c[o1]) >= fabs(c[o2]) ? o1 : o2, ta = 3 - fa - pa;
    double fs = c[fa] >= 0 ? 1 : -1, ps = c[pa] >= 0 ? 1 : -1;
    if (fabs(c[fa]) < 1e-6 || fabs(c[pa]) < 1e-6) return false;
    double amax = 0, dmax = 0, wmax = 0;   // the reach along the fingers, the largest palm-side depth, the half width
    for (uint32_t i = 0; i < nt * 3; i++) {
        const float *v = (const float *)(uintptr_t)(base + (uint64_t)i * st);
        amax = fmax(amax, fs * v[fa]), dmax = fmax(dmax, ps * v[pa]), wmax = fmax(wmax, fabs(v[ta]));
    }
    double lw = 0, la = 0;
    for (uint32_t i = 0; i < nt; i++) {
        const float *v0 = HTRI(i, 0), *v1 = HTRI(i, 1), *v2 = HTRI(i, 2);
        double e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]}, e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        double x[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]}, ar = 0.5 * sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
        double m[3] = {(v0[0] + v1[0] + v2[0]) / 3.0, (v0[1] + v1[1] + v2[1]) / 3.0, (v0[2] + v1[2] + v2[2]) / 3.0};
        if (ps * m[pa] > 0.5 * dmax && fs * m[fa] < 0.7 * amax) lw += ar * m[ta], la += ar;
    }
#undef HTRI
    double sc = la > 1e-9 && wmax > 1e-9 ? lw / la / wmax : 0;
    // His own hands (fingers +x): the side is read from the thumb (xr_hand_side.h), not from the surface centroid, which lies on the back of the hand on the F shapes.
    int tz = fa == 0 && fs > 0 ? xr_hand_thumb_z((const void *)(uintptr_t)base, st, d->count) : 0;
    if (tz) pa = 2, ta = 1, ps = tz, sc = 1;
    static int known_ta = -1; static double known_ts;
    double ts;
    if (fabs(sc) >= 0.15) { ts = sc > 0 ? 1 : -1; known_ta = ta, known_ts = ts; }
    else if (known_ta == ta) ts = known_ts;
    else return false;
    for (int k = 0; k < 3; k++) f[k] = t[k] = 0;
    f[fa] = (float)fs, t[ta] = (float)ts;
    float p3[3] = {0, 0, 0};
    p3[pa] = (float)ps;
    if (pn) memcpy(pn, p3, sizeof p3);
    if (chir) *chir = (f[1] * t[2] - f[2] * t[1]) * p3[0] + (f[2] * t[0] - f[0] * t[2]) * p3[1] + (f[0] * t[1] - f[1] * t[0]) * p3[2];
    if (score) *score = (float)sc;
    { static int said; if (said++ < 6) LOG("[fp] hand mesh frame (%u vertices): surface centroid (%.2f %.2f %.2f) -> fingers %c%c, palm %c%c, thumb %c%c (lobe score %.2f, lobe %.0f%% of the surface)\n", d->count, c[0], c[1], c[2],
        fs > 0 ? '+' : '-', "xyz"[fa], ps > 0 ? '+' : '-', "xyz"[pa], ts > 0 ? '+' : '-', "xyz"[ta], sc, 100.0 * la / A); }
    return true;
}

// LARECOMP_SSHD_FP_HAND_DUMP=<folder>: each hand mesh's vertex positions (count x 3 floats) to <folder>/hand_<side>_<count>.bin, once (research: the measured axes against the real shape)
static void hand_dump(const XrBodyDraw *d, int side) {
    static const char *dir = (const char *)1; static int done[2];
    if (dir == (const char *)1) dir = getenv("LARECOMP_SSHD_FP_HAND_DUMP");
    if (!dir || done[side] || !d->n || d->indexed || !d->a[0].stride) return;
    done[side] = 1;
    char path[512];
    snprintf(path, sizeof path, "%s/hand_%d_%u.bin", dir, side, d->count);
    FILE *fp = fopen(path, "wb");
    if (!fp) { LOG("[fp] hand dump: cannot write %s\n", path); return; }
    uint64_t base = d->a[0].base + (uint64_t)d->first * d->a[0].stride + d->a[0].off;
    for (uint32_t i = 0; i < d->count; i++) fwrite((const void *)(uintptr_t)(base + (uint64_t)i * d->a[0].stride), 4, 3, fp);
    fclose(fp);
    LOG("[fp] hand dump: side %d, %u vertices -> %s (attributes %d, stride %u, fmt %u)\n", side, d->count, path, d->n, d->a[0].stride, d->a[0].fmt);
}
// LARECOMP_SSHD_FP_HAND_TINT=1 (debug): the LEFT hand mesh is drawn red, the RIGHT blue (a constant-colour multiply of the draw, exec.c), so a lens shot proves which mesh is where
static int g_hand_tint = -1, g_tint_side = -1;
bool xr_body_hand_tint(float rgba[4]) {
    if (g_tint_side < 0) return false;
    static const float c[2][4] = {{1.0f, 0.22f, 0.22f, 1.0f}, {0.22f, 0.35f, 1.0f, 1.0f}};
    memcpy(rgba, c[g_tint_side], sizeof c[0]);
    g_tint_side = -1;
    return true;
}
// ---- what his hands hold: the sword (right hand) and the shield (left) are rigid draws of their own, posed by the game on his hand's bone, so they would stay where the game animates them
// while the hand goes to its controller. Each is drawn through the controller's hand transform times its offset from the game's own hand, H^-1 M (H, M = the two model-view blocks of
// the same pass: the camera cancels), so the grip is the game's own. Idea and numbers: SkyRecomp-VR (MIT, vr_rig.c "held"): the Goddess Sword is 1056 indices, a shield 2352, the Practice
// Sword 630; the sword is in the hand while the game has it drawn (its hilt 10 units from the hand), the shield while the sword is drawn or the shield is raised.
// Parts on the same bone (the blade, a guard) have the same block: their index count is learned from that and they follow too. LARECOMP_SSHD_FP_HELD=0 leaves both to the game.
static float g_hgame[2][12];           // each hand's game block (view space) this present, by side (0 left, 1 right)
static uint64_t g_hgame_frame[2];
static struct {
    float blk[12]; uint64_t blk_frame;   // the item's own block when it was last seen
    float rel[12]; uint64_t rel_frame; bool have;   // H^-1 M, measured when both were drawn in one present
    uint32_t parts[8]; int nparts;       // index counts of pieces that shared the item's block
} g_held[2];                             // 0 the sword (right hand, side 1), 1 the shield (left hand, side 0)
static const uint32_t HELD_COUNTS[2][4] = {{1056, 630, 42, 0}, {2352, 0, 0, 0}};
static int g_held_on = -1, g_held_log;
static uint32_t g_swp_missing, g_swp_hidden;   // the sword's other pieces while it is drawn: hidden although the piece had gone with the blade for over 10 presents (FAULT), hidden as on his body
static uint32_t g_sw_stat[6]; static bool g_sw_new;   // the sword piece per present: seen, in the hand's reach, out of reach (on his back), placed in reach, in reach but NOT placed, placed while out of reach
static float g_held_A[2][12]; static uint64_t g_held_A_frame[2];   // the view-space transform the sword / shield piece was last drawn through (new place x its game block inverted)
static uint64_t g_held_placed_frame[2], g_held_vb[2];   // (the vertex buffer of the item last placed in that hand)
static float g_held_tweak[3];            // LARECOMP_SSHD_FP_HELD_ROT=<rx>,<ry>,<rz> degrees about the hand frame's axes, applied to the sword (aim the blade along the controller)
static void a34_mul(const float a[12], const float b[12], float o[12]) {   // 3x4 affine product a * b (the last row of each is 0 0 0 1)
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c];
        o[r * 4 + 3] = a[r * 4] * b[3] + a[r * 4 + 1] * b[7] + a[r * 4 + 2] * b[11] + a[r * 4 + 3];
    }
}
static bool a34_inv(const float a[12], float o[12]) {
    float det = a[0] * (a[5] * a[10] - a[6] * a[9]) - a[1] * (a[4] * a[10] - a[6] * a[8]) + a[2] * (a[4] * a[9] - a[5] * a[8]);
    if (fabsf(det) < 1e-9f || !isfinite(det)) return false;
    float id = 1.0f / det;
    o[0] = (a[5] * a[10] - a[6] * a[9]) * id, o[1] = (a[2] * a[9] - a[1] * a[10]) * id, o[2] = (a[1] * a[6] - a[2] * a[5]) * id;
    o[4] = (a[6] * a[8] - a[4] * a[10]) * id, o[5] = (a[0] * a[10] - a[2] * a[8]) * id, o[6] = (a[2] * a[4] - a[0] * a[6]) * id;
    o[8] = (a[4] * a[9] - a[5] * a[8]) * id, o[9] = (a[1] * a[8] - a[0] * a[9]) * id, o[10] = (a[0] * a[5] - a[1] * a[4]) * id;
    for (int r = 0; r < 3; r++) o[r * 4 + 3] = -(o[r * 4] * a[3] + o[r * 4 + 1] * a[7] + o[r * 4 + 2] * a[11]);
    return true;
}
static bool held_same_block(const float a[12], const float b[12]) { for (int i = 0; i < 12; i++) if (fabsf(a[i] - b[i]) > ((i & 3) == 3 ? 2.0f : 0.03f)) return false; return true; }   // (the same bone: the pieces' blocks differ by a hair, or by the model's own offset along it)
static float held_len2(const float m[12]) { return m[3] * m[3] + m[7] * m[7] + m[11] * m[11]; }
static void held_measure(int k, uint64_t nowp) {   // the item's block and its hand's block of this present: H^-1 M
    int side = k == 0 ? 1 : 0;
    float hi[12], rel[12];
    if (g_hgame_frame[side] != nowp || g_held[k].blk_frame != nowp || !a34_inv(g_hgame[side], hi)) return;
    a34_mul(hi, g_held[k].blk, rel);
    const float reach = k ? 40.0f : 25.0f;
    if (held_len2(rel) > reach * reach) return;   // not in that hand (on his back, or the game's animation took it away): the last good offset stays
    memcpy(g_held[k].rel, rel, sizeof rel);
    g_held[k].rel_frame = nowp, g_held[k].have = true;
}
extern int sshd_sword_drawn(void);      // runtime/hle/sword_probe.c: 1 drawn, 0 sheathed, -1 not known
extern bool sshd_shield_raised(void);
extern bool sshd_spinning(void);
static int held_kind_of(uint32_t count) {
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 4; i++) if (HELD_COUNTS[k][i] && HELD_COUNTS[k][i] == count) return k;
        for (int i = 0; i < g_held[k].nparts; i++) if (g_held[k].parts[i] == count) return k;
    }
    return -1;
}

static int g_hand_pos_only = -1;   // LARECOMP_SSHD_FP_HAND_SIDE=pos: the old decision (which game hand is further along Link's right), for comparison
static bool hand_place(uint64_t *slots, const float lp[3], float ly, uint64_t vb, bool lat_ok, const XrBodyDraw *dd) {
    (void)lp;
    uint64_t sz = slots[1];
    g_fp_hand_sz = (uint32_t)sz;
    if (!slots[0] || sz < 28 * 4 || sz > HB_MAX) { g_fp_hand_fail[1]++; return false; }
    const float *g = (const float *)(uintptr_t)slots[0];
    // which hand: each hand mesh has its own vertex buffer, and the side is decided ONCE per buffer, from the PAIR: in a frame where both hand buffers are drawn, the one whose game matrix lies further
    // toward Link's own right (his body's right vector turned into view space with the camera's basis, so the camera's heading against his facing does not matter) is the right hand. It is then pinned.
    // Until both are known, hands are not drawn (hidden), not guessed.
    // The table: one entry per hand vertex buffer (the game uses several per hand and changes them on a scene load), with the vertex count and the present it was last drawn at.
    // An entry is measured again when its buffer was not drawn for 30 presents or its count changed (the address may then hold the other hand's mesh), and the least recently
    // drawn entry makes room for a new buffer: a new buffer is never refused because an older one has the same side.
    static struct { uint64_t vb, last; int side; uint32_t count; } vmap[8]; static int nv;
    static struct { uint64_t vb; float dot; } cur[2]; static uint64_t curf; static int ncur;
    static uint64_t mvb[2]; static uint32_t mcnt[2];   // (the buffer and count each side's K was measured from)
    if (g_hand_pos_only < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HAND_SIDE"); g_hand_pos_only = e && !strcmp(e, "pos"); }
    int side = -1, slot = -1;
    uint64_t nowp = renderer_present_count();
    uint32_t cnt = dd ? dd->count : 0;
    for (int i = 0; i < nv; i++) if (vmap[i].vb == vb) slot = i;
    if (slot >= 0 && (g_hand_pos_only || ((vmap[slot].count == cnt || !vmap[slot].count) && nowp - vmap[slot].last <= 30)   /* (count 0: named by the position rule) */)) side = vmap[slot].side, vmap[slot].last = nowp;
    if (side < 0 && dd && !g_hand_pos_only) {   // deterministic: the side from the mesh's own chirality (see hand_mesh_frame), never from where it happens to be on screen
        float mf[3], mt[3], ch = 0;
        if (hand_mesh_frame(dd, mf, mt, NULL, &ch, NULL) && ch != 0) {
            int sd = ch < 0 ? 1 : 0;   // sides: 0 left, 1 right. (fingers x thumb) . palm: +1 = a left hand, -1 = a right hand
            bool fresh = slot < 0;
            if (slot < 0) {
                if (nv < 8) slot = nv++;
                else { slot = 0; for (int i = 1; i < nv; i++) if (vmap[i].last < vmap[slot].last) slot = i; }
            }
            if (fresh || vmap[slot].side != sd || vmap[slot].count != cnt) {
                static int said;
                if (said++ < 40) LOG("[fp] hand mesh %llx (%u vertices): chirality %+.0f = the %s hand (%s; %d buffers known)\n", (unsigned long long)vb, cnt, (double)ch, sd ? "RIGHT" : "LEFT", fresh ? "a new buffer" : "the buffer's mesh changed", nv);
                if (mvb[sd] == vb) mvb[sd] = 0;   // (its K is measured again below)
            }
            vmap[slot].vb = vb, vmap[slot].side = sd, vmap[slot].count = cnt, vmap[slot].last = nowp, side = sd;
        }
    }
    if (side < 0) {
        uint64_t nowh = renderer_present_count();
        if (nowh != curf) curf = nowh, ncur = 0;
        float rw[3] = {-cosf(ly), 0, sinf(ly)}, rv[3];   // Link's right = his forward (sin ly, 0, cos ly) x up (not his LEFT: the fallback would name the hands the wrong way round)
        if (!xr_fp_dir_to_view(rw, rv)) return false;
        float dot = g[16 + 3] * rv[0] + g[16 + 7] * rv[1] + g[16 + 11] * rv[2];
        bool have = false;
        for (int i = 0; i < ncur; i++) have |= cur[i].vb == vb;
        if (!have && ncur < 2) cur[ncur].vb = vb, cur[ncur].dot = dot, ncur++;
        if (ncur == 2) {
            int r = cur[1].dot > cur[0].dot;   // index of the right hand's buffer
            for (int i = 0; i < 2; i++) {
                int k = -1;
                for (int j = 0; j < nv; j++) if (vmap[j].vb == cur[i].vb) k = j;
                if (k < 0) { if (nv < 8) k = nv++; else { k = 0; for (int j = 1; j < nv; j++) if (vmap[j].last < vmap[k].last) k = j; } }
                vmap[k].vb = cur[i].vb, vmap[k].side = i == r, vmap[k].count = 0, vmap[k].last = nowp;
            }
            LOG("[fp] hand vertex buffers: %llx is the RIGHT hand, %llx the LEFT (game hands %.0f and %.0f units along Link's right in view space)\n", (unsigned long long)cur[r].vb, (unsigned long long)cur[r ^ 1].vb, (double)cur[r].dot, (double)cur[r ^ 1].dot);
            for (int i = 0; i < nv; i++) if (vmap[i].vb == vb) side = vmap[i].side;
        }
        if (side < 0) return false;
    }
    if (dd && (mvb[side] != vb || mcnt[side] != cnt)) {   // the hand mesh's own axes, once per side, vertex buffer and count
        float mf[3], mt[3], mp[3];
        if (hand_mesh_frame(dd, mf, mt, mp, NULL, NULL)) { xr_fp_set_hand_mesh(side, mf, mt, mp); mvb[side] = vb, mcnt[side] = cnt; hand_dump(dd, side); }
    }
    // The game's own block, for the held items' offsets: a colour pass's (any camera: third person, the Beetle's view), or a depth pass's seen from his own head (hands within 150 units). His hands are drawn a second
    // time in each present from a camera 200 to 270 units away (measured on the PC: hand blocks at 53 10 -273 and -30 -52 -207 after the main view's at -44 -66 65
    // and 7 -35 -42; it is a depth-only pass, 1 attribute: a shadow view), and that block was the one an item drawn BEFORE the hands in the next present was compared with: the left Clawshot (the first of the two draws) was "360
    // units from its hand", never in reach, and the left fist stayed empty. LARECOMP_SSHD_FP_HAND_BLOCK_ANY=1: every view's block as before.
    static int any_view = -1;
    if (any_view < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HAND_BLOCK_ANY"); any_view = e && atoi(e) != 0; }
    if (any_view || (dd && dd->n >= 3) || held_len2(g + 16) < 150.0f * 150.0f) {   // (a colour draw from any camera, or a camera in his head; otherwise the last good block stays, and the hand itself is drawn as before)
        memcpy(g_hgame[side], g + 16, 48), g_hgame_frame[side] = nowp;
        held_measure(side ? 0 : 1, nowp);
        { extern void xr_body_hi_hand(int, uint64_t); xr_body_hi_hand(side, nowp); }
    } else {
        static int said;
        if (said++ < 4) LOG("[fp] hand block of another view (the %s hand %.0f units from that camera, %d attributes, %u vertices): not used for the held items\n", side ? "right" : "left", (double)sqrtf(held_len2(g + 16)), dd ? dd->n : -1, cnt);
    }
    float MV[12];
    if (!xr_fp_hand_view(side, MV)) { g_fp_hand_fail[2]++; return false; }   // (built in the game camera's own view space: no world position of his is needed)
    uint8_t *dst = g_hb_ring[g_hb_next++ % HB_RING];
    memcpy(dst, g, sz);
    memcpy((float *)dst + 16, MV, sizeof MV);
    remember_slot(&slots[0]);
    slots[0] = (uint64_t)(uintptr_t)dst;
    if (g_hand_tint < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HAND_TINT"); g_hand_tint = e && atoi(e) != 0; }
    if (g_hand_tint) g_tint_side = side;
    static int said;
    if (said++ < 4) LOG("[fp] hand %d drawn at its controller (view space %.0f %.0f %.0f from the eye)\n", side, (double)MV[3], (double)MV[7], (double)MV[11]);
    return true;
}

// (the Skyward Strike log, LARECOMP_SSHD_SKY_LOG, runtime/hle/sword_probe.c): where the sword the player SEES points. The game's blade (its collider line, tip - base) is taken into the game
// hand's own frame (H); the drawn sword is that through the controller's hand (MV H^-1), so: its angle from the world's up, and its direction in the controller's aim frame (a constant)
float g_sky_vis_deg = -1.0f, g_sky_vis_aim[3];
static void sky_vis_measure(const float MV[12]) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_SKY_LOG"); on = e && atoi(e) != 0; }
    float w[3], b[3], up[3], wy[3] = {0, 1, 0};
    extern bool sshd_sword_blade(float d[3]);
    if (!on || g_hgame_frame[1] != renderer_present_count() || !sshd_sword_blade(w) || !xr_fp_dir_to_view(w, b) || !xr_fp_dir_to_view(wy, up)) return;
    const float *H = g_hgame[1];
    float Hi[12], h[3], v[3];
    if (!a34_inv(H, Hi)) return;
    for (int i = 0; i < 3; i++) h[i] = Hi[i * 4] * b[0] + Hi[i * 4 + 1] * b[1] + Hi[i * 4 + 2] * b[2];
    float l = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
    if (l < 1e-6f) return;
    for (int i = 0; i < 3; i++) h[i] /= l;
    for (int i = 0; i < 3; i++) v[i] = MV[i * 4] * h[0] + MV[i * 4 + 1] * h[1] + MV[i * 4 + 2] * h[2];
    l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l < 1e-6f) return;
    float c = (v[0] * up[0] + v[1] * up[1] + v[2] * up[2]) / l;
    g_sky_vis_deg = acosf(fmaxf(-1.0f, fminf(1.0f, c))) * 57.29578f;
    float a[3];
    if (xr_fp_hand_local(1, h, a)) memcpy(g_sky_vis_aim, a, sizeof a);
}

// The sword / shield draw: placed on its controller's hand while the game has it in his hand. Returns true when slots[0] was replaced.
// ---- The sword's (and shield's) other buffers are RIGID to the count-table piece ("the hilt"): each one's place in the hilt's own frame, L = hilt_game^-1 x piece_game, is
// learned once and the piece is then drawn at (the hilt's new place) x L, whatever the game's sword does in that present. Moving a piece by the transform the
// hilt got at ANOTHER moment (the piece is drawn before the hilt in the present): while the game's own sword swings, one present of difference is metres, and the blade lay
// beside the hilt in two frames of a charged slash (seen on a Quest 3) while every counter said "placed".
// L is taken from a pairing of blocks that repeats: A = the piece with the last hilt block drawn BEFORE it, B = with the next one AFTER it. The right pairing (same present,
// same eye) repeats exactly however the sword moves; the wrong one only while nothing moves. Known when one has repeated 3 times and the other has not, or both have and agree.
typedef struct { float base[3], cand[3]; bool have, has_cand; int off; } SwpRef;   // one pairing's place against the hilt, and how often it was not there
typedef struct {
    uint64_t vb, seen, mp_seq, drawn_seq;
    float mp[12], LA[12], LB[12], L[12], drawn[12];
    SwpRef refA, refB;
    int nA, nB; bool known, after_hilt, drawn_ok, body; uint32_t followed;
} SwPiece;
static SwPiece g_swp[2][6];
static uint64_t g_hpre_seq[2]; static float g_hpre[2][12];   // the place a piece drawn BEFORE the hilt assumed for the hilt in this pass: the hilt takes it, so the sword is one piece
static uint64_t g_hseq[2], g_hnew_seq[2];              // every colour draw of the hilt counts (each eye of a stereo pass too)
static float g_hblk[2][12], g_hnew[2][12], g_hrelU[2][12]; static bool g_hrelU_ok[2];   // its game block, its new place, the hand offset it was placed with
static bool swp_close(const float a[12], const float b[12]) { for (int i = 0; i < 12; i++) if (fabsf(a[i] - b[i]) > ((i & 3) == 3 ? 0.3f : 0.01f)) return false; return true; }
// On his body (the scabbard): in BOTH pairings it has been more than 6 units from where it was, SWP_BODY_OFF times more often than back there. A part of the sword keeps
// its place in the right pairing however the sword moves. The verdict hides the piece until the sword is put away, so ONE odd sample must not give it: one
// did (the other pairing moves whenever the sword does), and the drawn blade was gone for the rest of the draw (seen on film: 20 "[fp] FAULT sword" lines).
// The place itself must have been seen twice running before anything is measured against it, so that an odd FIRST sample is not the reference either.
#define SWP_BODY_OFF 8
static bool swp_at(const float a[3], const float b[3]) { float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2]; return x * x + y * y + z * z <= 6.0f * 6.0f; }
static void swp_ref(SwpRef *r, const float t[3]) {
    if (!r->have) {
        if (r->has_cand && swp_at(t, r->cand)) memcpy(r->base, t, 12), r->have = true;
        else memcpy(r->cand, t, 12), r->has_cand = true;
    } else if (!swp_at(t, r->base)) { if (r->off < SWP_BODY_OFF) r->off++; }
    else if (r->off) r->off--;
}
static void swp_moved(SwPiece *p, const float L[12], bool isB) {
    const float t[3] = {L[3], L[7], L[11]};
    swp_ref(isB ? &p->refB : &p->refA, t);
    if (p->refA.off >= SWP_BODY_OFF && p->refB.off >= SWP_BODY_OFF && !p->body) {
        p->body = true, p->known = false, p->nA = p->nB = 0;
        static int said;
        if (said++ < 20) LOG("[fp] held sword: piece %llx is judged to be on his body (it left its place against the hilt in both pairings), present %llu, went with the blade %u times before\n", (unsigned long long)p->vb, (unsigned long long)renderer_present_count(), p->followed);
    }
}
static void swp_decide(SwPiece *p) {
    if (p->known) return;
    const float *L = NULL; bool after = false;
    if (p->nA >= 3 && p->nB >= 3) { if (swp_close(p->LA, p->LB)) L = p->LB; }
    else if (p->nB >= 3) L = p->LB;
    else if (p->nA >= 3) L = p->LA, after = true;
    if (!L || L[3] * L[3] + L[7] * L[7] + L[11] * L[11] > 45.0f * 45.0f) return;   // (further than 45 units from the hilt: not a part of a sword; it goes on as before)
    memcpy(p->L, L, 48), p->known = true, p->after_hilt = after;
    LOG("[fp] held sword: its piece (vertex buffer %llx) sits %.1f %.1f %.1f from the hilt in the hilt's frame; it is drawn there from now on (%s the hilt in the present)\n", (unsigned long long)p->vb, (double)L[3], (double)L[7], (double)L[11], after ? "after" : "before");
}
static bool item_place(uint64_t *slots, const XrBodyDraw *d, int k) {
    if (g_held_on < 0) {
        const char *e = getenv("LARECOMP_SSHD_FP_HELD"), *r = getenv("LARECOMP_SSHD_FP_HELD_ROT");
        g_held_on = !(e && atoi(e) == 0);
        if (r) sscanf(r, "%f,%f,%f", &g_held_tweak[0], &g_held_tweak[1], &g_held_tweak[2]);
    }
    if (!g_held_on || !slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX) return false;
    uint64_t nowp = renderer_present_count();
    const float *g = (const float *)(uintptr_t)slots[0];
    const float *M = g + 16;
    if (held_len2(M) > 160.0f * 160.0f) return false;   // someone else's model (a second 1056-vertex sword draw sits 220 units out in his room, shields and practice swords far further)
    memcpy(g_held[k].blk, M, 48), g_held[k].blk_frame = nowp;
    held_measure(k, nowp);   // (the hand came first this present)
    {   // the pieces drawn since the last hilt draw: pairing B
        float mi[12];
        g_hseq[k]++, memcpy(g_hblk[k], M, 48);
        if (a34_inv(M, mi)) for (int q = 0; q < 6; q++) {
            SwPiece *sp = &g_swp[k][q];
            if (!sp->vb || sp->mp_seq + 1 != g_hseq[k]) continue;
            float Lc[12];
            a34_mul(mi, sp->mp, Lc);
            sp->nB = sp->nB && swp_close(Lc, sp->LB) ? sp->nB + 1 : 1;
            memcpy(sp->LB, Lc, 48);
            swp_moved(sp, Lc, true);
            swp_decide(sp);
        }
    }
    int sd = sshd_sword_drawn();
    bool allowed = sd != 0 || (k == 1 && sshd_shield_raised());
    // The sword is in his hand when it IS in his hand: its block within the hand's reach in this very present (held_measure just said so). The drawn-probe is a guess from his
    // stance and reads 'sheathed' in some (the lock-on stance: seen: hilt and guard at the controller without the blade).
    if (k == 0 && g_held[k].have && g_held[k].rel_frame + 1 >= nowp) allowed = true;   // (+1: when the hand is drawn after the sword, the measurement is the last present's)
    if (sshd_spinning() && k == 0) allowed = false;   // a spin attack: the game swings the sword, whatever the hands do
    if (k == 0) {   // the proof counters (LARECOMP_SSHD_FP_HELD_LOG): presents with the sword's piece drawn, by what happened to it
        bool reach = g_held[k].have && g_held[k].rel_frame + 1 >= nowp;
        static uint64_t lastp;
        if (lastp != nowp) { lastp = nowp; g_sw_stat[0]++; if (reach) g_sw_stat[1]++; else g_sw_stat[2]++; g_sw_new = true; } else g_sw_new = false;
    }
    if (!allowed || !g_held[k].have || nowp > g_held[k].rel_frame + 60) { if (k == 0 && g_sw_new && g_held[k].have && g_held[k].rel_frame + 1 >= nowp) g_sw_stat[4]++; return false; }
    int side = k == 0 ? 1 : 0;
    float MV[12], nw[12];
    if (!xr_fp_hand_view(side, MV)) return false;
    float rel[12];
    memcpy(rel, g_held[k].rel, sizeof rel);
    if (k == 0 && (g_held_tweak[0] || g_held_tweak[1] || g_held_tweak[2])) {   // an extra turn about the hand's axes (degrees)
        float rx = g_held_tweak[0] * 0.0174533f, ry = g_held_tweak[1] * 0.0174533f, rz = g_held_tweak[2] * 0.0174533f;
        float cx = cosf(rx), sx = sinf(rx), cy = cosf(ry), sy = sinf(ry), cz = cosf(rz), sz = sinf(rz);
        float Rx[12] = {1, 0, 0, 0, 0, cx, -sx, 0, 0, sx, cx, 0}, Ry[12] = {cy, 0, sy, 0, 0, 1, 0, 0, -sy, 0, cy, 0}, Rz[12] = {cz, -sz, 0, 0, sz, cz, 0, 0, 0, 0, 1, 0}, t1[12], t2[12], t3[12];
        a34_mul(Rz, Ry, t1), a34_mul(t1, Rx, t2), a34_mul(t2, rel, t3);
        memcpy(rel, t3, sizeof rel);
    }
    a34_mul(MV, rel, nw);
    if (g_hpre_seq[k] + 1 == g_hseq[k]) memcpy(nw, g_hpre[k], 48);   // (a piece of it was drawn before it in this pass, at this place for the hilt: the same one)
    memcpy(g_hnew[k], nw, 48), g_hnew_seq[k] = g_hseq[k], memcpy(g_hrelU[k], rel, 48), g_hrelU_ok[k] = true;
    {   // the proof: a piece drawn before this hilt must sit at L from it AS DRAWN (more than 2 units off = the blade beside the hilt)
        float ni[12];
        if (k == 0 && a34_inv(nw, ni)) for (int q = 0; q < 6; q++) {
            SwPiece *sp = &g_swp[k][q];
            if (!sp->vb || !sp->drawn_ok || sp->drawn_seq + 1 != g_hseq[k]) continue;
            float Ld[12];
            a34_mul(ni, sp->drawn, Ld);
            float ex = Ld[3] - sp->L[3], ey = Ld[7] - sp->L[7], ez = Ld[11] - sp->L[11], off = sqrtf(ex * ex + ey * ey + ez * ez);
            if (off > 2.0f) { g_swp_missing++; static int saidf; if (saidf++ < 20) LOG("[fp] FAULT sword: a piece is drawn %.1f units off its place on the hilt, present %llu\n", (double)off, (unsigned long long)nowp); }
        }
    }
    { float mi[12]; if (a34_inv(M, mi)) { a34_mul(nw, mi, g_held_A[k]); g_held_A_frame[k] = nowp; } }   // (the transform this piece got: the same model's other pieces take it, held_any)
    if (k == 0) sky_vis_measure(MV);
    uint8_t *dst = g_hb_ring[g_hb_next++ % HB_RING];
    memcpy(dst, g, slots[1]);
    memcpy((float *)dst + 16, nw, sizeof nw);
    remember_slot(&slots[0]);
    slots[0] = (uint64_t)(uintptr_t)dst;
    if (k == 0 && g_sw_new) { if (g_held[k].rel_frame + 1 >= nowp) g_sw_stat[3]++; else g_sw_stat[5]++; }
    static int said[2];
    if (said[k]++ < 3) LOG("[fp] held %s (%u indices) drawn on the %s controller's hand (offset from the game's hand %.1f %.1f %.1f)\n", k ? "shield" : "sword", d->count, k ? "left" : "right", (double)rel[3], (double)rel[7], (double)rel[11]);
    return true;
}
// A model nobody told us about (another sword, another shield, an outfit's own meshes): a rigid draw (4 attributes, format 0x22, 100 or more vertices, not a hand) whose offset from a game hand stays the
// same (within 2 units) for 20 presents while it lies within reach of that hand (25 units from the right hand: sword; 40 from the left: shield) is that hand's item from then on. Held things keep their
// grip while the arm animates; his belt, tunic and the like do not come near a hand.
static void held_learn_model(const float M[12], const XrBodyDraw *d, uint64_t nowp) {
    static struct { uint32_t count; int side, stable; float rel[12]; uint64_t last; } T[24];
    if (d->n != 4 || d->a[0].fmt != 0x22 || d->count < 100 || d->count == 744 || d->count == 750 || sshd_sword_drawn() != 1) return;
    int t = -1;
    for (int i = 0; i < 24; i++) if (T[i].count == d->count) t = i;
    for (int side = 1; side >= 0; side--) {
        if (g_hgame_frame[side] != nowp) continue;
        float hi[12], rel[12];
        if (!a34_inv(g_hgame[side], hi)) continue;
        a34_mul(hi, M, rel);
        float reach = side ? 25.0f : 40.0f;
        if (held_len2(rel) > reach * reach) continue;
        if (t < 0) { for (int i = 0; i < 24 && t < 0; i++) if (!T[i].count || T[i].last + 120 < nowp) t = i; if (t < 0) return; memset(&T[t], 0, sizeof T[t]); T[t].count = d->count; }
        bool same = T[t].last && T[t].side == side;
        for (int i = 0; i < 12 && same; i++) same = fabsf(rel[i] - T[t].rel[i]) < ((i & 3) == 3 ? 2.0f : 0.05f);
        T[t].stable = same ? T[t].stable + (T[t].last == nowp ? 0 : 1) : 0;
        memcpy(T[t].rel, rel, sizeof rel), T[t].side = side, T[t].last = nowp;
        int k = side ? 0 : 1;
        if (T[t].stable >= 20 && g_held[k].nparts < 8) {
            g_held[k].parts[g_held[k].nparts++] = d->count;
            LOG("[fp] held %s: a %u-vertex model held steady %.1f units from the %s hand for 20 presents: learned as the %s\n", k ? "shield" : "sword", d->count, (double)sqrtf(held_len2(rel)), side ? "right" : "left", k ? "shield" : "sword");
        }
        return;
    }
}
// A draw with exactly an item's block (a part on the same bone) is that item's: its index count is remembered, so it follows from then on.
static int held_learn_part(const float M[12], uint32_t count, uint64_t nowp) {
    if (count < 24) return -1;
    for (int k = 0; k < 2; k++)
        if (g_held[k].blk_frame == nowp && held_same_block(g_held[k].blk, M) && g_held[k].nparts < 8) {
            g_held[k].parts[g_held[k].nparts++] = count;
            LOG("[fp] held %s: a %u-index piece shares its block and follows it from now on\n", k ? "shield" : "sword", count);
            return k;
        }
    return -1;
}
// Candidate draws near the eye, once each (what the sword and shield are called in this build): the first 150 distinct (count, format) in the main pass within 80 units.
static void held_candidate_log(const XrBodyDraw *d, const float *M) {
    static uint32_t seen[160]; static int ns;
    if (g_held_log >= 150) return;
    if (held_len2(M) > 80.0f * 80.0f || held_len2(M) < 4.0f || !d->n || sshd_sword_drawn() != 1) return;   // (only while the sword is out: the pieces of the held sword and shield, not the HUD's quads)
    {   // how far each candidate's block is from the sword's own (same present): the pieces of one item sit on one bone
        const float *B = g_held[0].blk;
        static int dn;
        if (g_held[0].blk_frame == renderer_present_count() && d->count != 1056 && dn++ < 60)
            LOG("[heldcand] %u: block translation %.1f %.1f %.1f vs the sword's %.1f %.1f %.1f, rotation difference %.3f\n", d->count, (double)M[3], (double)M[7], (double)M[11], (double)B[3], (double)B[7], (double)B[11],
                (double)(fabsf(M[0] - B[0]) + fabsf(M[5] - B[5]) + fabsf(M[10] - B[10]) + fabsf(M[1] - B[1]) + fabsf(M[2] - B[2])));
    }
    uint32_t key = d->count * 31u + d->a[0].fmt + (d->indexed ? 7u : 0u);
    for (int i = 0; i < ns; i++) if (seen[i] == key) return;
    if (ns < 160) seen[ns++] = key;
    g_held_log++;
    LOG("[heldcand] f%llu %u %s attrs %d a0 fmt %#x stride %u, %.0f units from the eye\n", (unsigned long long)renderer_present_count(), d->count, d->indexed ? "indices" : "vertices", d->n, d->a[0].fmt, d->a[0].stride, (double)sqrtf(held_len2(M)));
}

// ---- anything else the game puts in his hand (the Bug Net, Slingshot, Bow, Beetle, Clawshots, Whip, Gust Bellows, a bomb, a bottle, the harp, a carried pot): no table of models.
// The sword and the shield above are known by their index counts; everything else is recognised by what being held MEANS: a rigid model (its own model-view in buffer 0) that is not
// part of his body, whose offset from one of his game hands, H^-1 M, stays the same (0.15 units, 0.004 in the rotation) for 12 presents in a row while that hand travels at least
// 1.5 units through the world. A thing that merely stands near his hand does not keep its offset when the hand moves, and nothing is learned from a hand that does not move.
// From then on it is drawn through A = (the controller's hand) x H^-1: the same transform for the model, for the other rigid pieces of the same model memory near the hand and for
// every bone of its skinned pieces (the net's bag, a string, a cord), so the item moves as one and keeps the game's own grip. It goes back to the game's place in the same present
// when the game lets go: its offset jumps more than 5 units in one present (a throw) or grows past 90 units, or it is not drawn any more. An item fixed to both hands follows the hand
// it was learned on: the one its model origin is nearer to. The partner's replayed Link is never seen here (exec.c: pose_drawing), and an NPC's item is fixed to the NPC's hand, not his.
// LARECOMP_SSHD_FP_HELD_ANY=0 turns this part off (LARECOMP_SSHD_FP_HELD=0 turns off the sword and shield too); LARECOMP_SSHD_FP_HELD_LOG=1 logs candidates and decisions.
#define HI_MAX 12
static float g_chest[3];
static uint64_t g_chest_frame;
#define HI_REACH 80.0f       // the model origin this near a game hand: a candidate
#define HI_LEAVE 90.0f
#define HI_MEM 0x40000ull    // other pieces of the same model lie within this (256 KB) of its vertex buffer: the net frame is 180 KB from its bag; the shield on his back is 405 KB from the whip grip and was dragged along at 512 KB
// The items whose models were measured on the Quest 3: known by vertex count and kind, with the game hand they are fixed to. A known model within 50 units of that
// hand is IN THE HAND from the first present it is measured in (no steady streak, no movement proof: being accepted must not be luck: the Bow took 145 presents in one run and
// never made it in the next), but NEVER INVISIBLE: while it is not in the hand it is left to the other rules, i.e. drawn at the game's own place as before (a rule: an empty hand
// is worse than an item that is a bit off; "not in the hand = not drawn" made the whip and both Clawshots vanish).
static const struct { uint32_t count; uint8_t skin, side; const char *name; } HI_KNOWN[] = {
    {4440, 1, 1, "Bow"}, {1743, 1, 1, "Gust Bellows"},   // (the Whip, 1020 + 240 + 192 rigid, is NOT here: on the Quest its grip was not seen at all; the general rule decides for it)
    {2058, 1, 1, "Bug Net"}, {1284, 1, 1, "Slingshot"},   // (on a Quest 3S: 10.3 and 11.3 units from the right game hand; the net's frame and handle, 2550 + 210, follow as pieces. The Beetle (rigid 768, 9 units, and 408) is NOT here: on the arm it comes out huge in front of the eye; it stays with the general rule until that is solved)
    {768, 0, 1, "Beetle"},   // (rigid, 9.0 units up his right forearm from the hand bone. The general rule never took it on the PC: its offset from the HAND has play, it sits on the forearm
                             //  (50 presents "with play", hand 1.7 units away: waiting for ever), and it stayed at the game's place: the raised arm before the face, huge. Drawn with OUR forearm: hi_on_forearm.)
    {2010, 1, 2, "Clawshot"},   // (side 2: one in EACH hand, the same vertex buffer drawn twice: each draw belongs to the game hand it is nearer to and has its own entry)
};
static int hi_known(uint32_t count, bool skin) { for (int i = 0; i < (int)(sizeof HI_KNOWN / sizeof HI_KNOWN[0]); i++) if (HI_KNOWN[i].count == count && (HI_KNOWN[i].skin != 0) == skin) return i; return -1; }
typedef struct {
    uint64_t vb; uint32_t count; bool skin;
    int side;
    float blk[12]; uint64_t blk_frame;   // its block this present
    float rel[12]; uint64_t rel_frame;   // H^-1 M, measured when the hand and the item were both drawn in one present
    float rel0[12];                      // the offset the streak began with
    float hw[3]; bool hw_ok;             // the hand's world place at the last measurement
    int steady; float moved, chest, away, hw0[3]; bool tight; int known;
    bool held; uint64_t seen, placed, born;
} HeldItem;
static HeldItem g_hi[HI_MAX];
static _Atomic uint64_t g_net_present;   // the last present in which the Bug Net was in his hand
bool xr_body_net_in_hand(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t at = atomic_load(&g_net_present);
    return at && renderer_present_count() <= at + 10;
}
static int g_hi_on = -1, g_hi_log;
static float g_hi_A[2][12]; static uint64_t g_hi_A_frame[2];   // A of each side, the present it was made for
static uint32_t g_hi_stat[4];   // placed with this present's hand, with the last offset, followers, skinned pieces
static void hi_cfg(void) {
    const char *e = getenv("LARECOMP_SSHD_FP_HELD_ANY"), *h = getenv("LARECOMP_SSHD_FP_HELD"), *l = getenv("LARECOMP_SSHD_FP_HELD_LOG");
    g_hi_on = !(e && atoi(e) == 0) && !(h && atoi(h) == 0);
    g_hi_log = l ? atoi(l) : 0;
    LOG("[fp] held items: %s (anything fixed to one of his hands is drawn in that controller's hand; LARECOMP_SSHD_FP_HELD_ANY=0 turns it off)\n", g_hi_on ? "on" : "off");
}
static bool hi_persp(const uint64_t *slots) {   // a model-view of a perspective camera (not a HUD quad)
    const float *u = (const float *)(uintptr_t)slots[0];
    return fabsf(u[12]) < 1e-3f && fabsf(u[13]) < 1e-3f && fabsf(u[14] + 1) < 1e-3f && fabsf(u[15]) < 1e-3f;
}
static HeldItem *hi_find(uint64_t vb, uint32_t count) { for (int i = 0; i < HI_MAX; i++) if (g_hi[i].vb == vb && g_hi[i].count == count) return &g_hi[i]; return NULL; }
static HeldItem *hi_find_side(uint64_t vb, uint32_t count, int side) { for (int i = 0; i < HI_MAX; i++) if (g_hi[i].vb == vb && g_hi[i].count == count && g_hi[i].side == side) return &g_hi[i]; return NULL; }
static void hi_drop(HeldItem *e, const char *why) {
    if (e->held) LOG("[fp] held item (%u vertices) let go: %s; it is drawn at the game's place again\n", e->count, why);
    memset(e, 0, sizeof *e);
}
// The controller-hand transform of a side for this present: A = MVctl x H^-1 (view space on both ends). False: the game's hand was not drawn yet this present, or no controller pose.
// An item whose own axis is not where the hand points is turned onto the aim line about the grip (xr_item_axis.h). LARECOMP_SSHD_FP_ITEM_AXIS=0: the game's angle.
static const XrItemAxis ITEM_AXIS[] = {
    {1743, 1, {0.541f, 0.814f, -0.211f}, {40.4f, 47.3f, -10.9f}, "Gust Bellows"},
    {2010, 1, {0.979f, -0.067f, -0.190f}, {32.1f, -1.4f, -5.8f}, "right Clawshot"},   // (11.6 degrees off the ray)
    {2010, 0, {0.966f, -0.029f, 0.255f}, {32.7f, -0.7f, 5.2f}, "left Clawshot"},      // (15 degrees off; it keeps to its own hand's ray)
};
static int g_ia[2] = {-1, -1}; static uint64_t g_ia_frame[2];   // the item of that table drawn in this hand, and when
static void item_axis_note(int side, uint32_t count, uint64_t nowp) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_ITEM_AXIS"); on = !(e && atoi(e) == 0); }
    if (!on) return;
    for (int i = 0; i < (int)(sizeof ITEM_AXIS / sizeof ITEM_AXIS[0]); i++) if (ITEM_AXIS[i].count == count && ITEM_AXIS[i].side == side) {
        if (g_ia[side] != i || g_ia_frame[side] + 2 < nowp) g_hi_A_frame[side] = 0;
        g_ia[side] = i, g_ia_frame[side] = nowp;
    }
}
// X (hand or item -> view) := C x X while such an item is in that hand
static void item_axis_apply(int side, uint64_t nowp, float X[12]) {
    if (g_ia[side] < 0 || g_ia_frame[side] + 2 < nowp) return;
    float MV[12], o[3], d[3], ray[3], C[12], Y[12], st[3], pt[3], pv[3];
    bool hit, aimed = false;
    if (!xr_fp_hand_view(side, MV) || !xr_fp_hand_ray(side, o, d) || !xr_fp_dir_to_view(d, ray)) return;
    extern bool xr_aim_now(float start[3], float point[3], bool *hit);
    if (side == 1 && xr_aim_now(st, pt, &hit)) {
        const float W[12] = {1, 0, 0, pt[0], 0, 1, 0, pt[1], 0, 0, 1, pt[2]};
        float V[12];
        if (xr_fp_to_view(W, V)) pv[0] = V[3], pv[1] = V[7], pv[2] = V[11], aimed = true;
    }
    xr_item_turn(MV, ITEM_AXIS[g_ia[side]].n, ITEM_AXIS[g_ia[side]].m, ray, aimed ? pv : NULL, C);
    a34_mul(C, X, Y);
    memcpy(X, Y, 48);
    static uint64_t said;
    if (g_hi_log && nowp >= said + 120) {
        said = nowp;
        const float *n = ITEM_AXIS[g_ia[side]].n;
        float nv[3], nn[3];
        for (int r = 0; r < 3; r++) nv[r] = MV[r * 4] * n[0] + MV[r * 4 + 1] * n[1] + MV[r * 4 + 2] * n[2];
        for (int r = 0; r < 3; r++) nn[r] = C[r * 4] * nv[0] + C[r * 4 + 1] * nv[1] + C[r * 4 + 2] * nv[2];
        xr_ia_norm(nv), xr_ia_norm(nn), xr_ia_norm(ray);
        LOG("[fp] item axis: the %s's axis was %.1f degrees off the hand's ray, is now %.1f\n", ITEM_AXIS[g_ia[side]].name, (double)(acosf(fminf(1, nv[0] * ray[0] + nv[1] * ray[1] + nv[2] * ray[2])) * 57.29578f),
            (double)(acosf(fminf(1, nn[0] * ray[0] + nn[1] * ray[1] + nn[2] * ray[2])) * 57.29578f));
    }
}

static bool hi_A(int side, uint64_t nowp, float A[12]) {
    if (g_hi_A_frame[side] == nowp) { memcpy(A, g_hi_A[side], 48); return true; }
    float hi[12], MV[12];
    if (g_hgame_frame[side] != nowp || !a34_inv(g_hgame[side], hi) || !xr_fp_hand_view(side, MV)) return false;
    a34_mul(MV, hi, g_hi_A[side]);
    item_axis_apply(side, nowp, g_hi_A[side]);
    g_hi_A_frame[side] = nowp;
    memcpy(A, g_hi_A[side], 48);
    return true;
}
bool xr_body_item_delta(int side, float D[12]) {
    if (side < 0 || side > 1) return false;
    uint64_t nowp = renderer_present_count();
    if (hi_A(side, nowp, D)) return true;
    if (!g_hi_A_frame[side] || g_hi_A_frame[side] + 2 < nowp) return false;
    memcpy(D, g_hi_A[side], 48);
    return true;
}
// Strapped to his FOREARM, not held in the fist: the Beetle (768 vertices, rigid; its wings 408 and 1128 are its pieces). At the controller hand's transform it stood where the
// game's wrist axis put it, and with a hand that points forward that is between the hand and the face (on a 3S: huge before the eye). It goes with OUR forearm
// instead: (our forearm) x (his forearm)^-1 from xr_arms.c, the very transform the sleeve is drawn with, so it sits on the sleeve as in the game.
// No forearm shown (too near the eye, no controller): the hand's transform as before. LARECOMP_SSHD_FP_BEETLE_ARM=0: always the hand's.
extern bool xr_arms_forearm_delta(int side, uint64_t nowp, float D[12]);
static bool hi_on_forearm(const HeldItem *e, uint64_t nowp, float A[12]) {
    static int on = -1;
    if (on < 0) { const char *v = getenv("LARECOMP_SSHD_FP_BEETLE_ARM"); on = !(v && atoi(v) == 0); }
    if (!on || e->skin || e->count != 768 || !xr_arms_forearm_delta(e->side, nowp, A)) return false;
    static int said;
    if (!said++) LOG("[fp] held item: the Beetle (768 vertices) goes with his %s forearm (the sleeve's transform), not with the fist\n", e->side ? "right" : "left");
    return true;
}
// Both blocks of one present are there: the offset, the streak, held or let go. Called from the item's draw and from the hand's (whichever comes second).
static void hi_measure(HeldItem *e, uint64_t nowp) {
    int side = e->side;
    float hi[12], rel[12];
    if (e->rel_frame == nowp || g_hgame_frame[side] != nowp || e->blk_frame != nowp || !a34_inv(g_hgame[side], hi)) return;
    a34_mul(hi, e->blk, rel);
    float jump = sqrtf((rel[3] - e->rel[3]) * (rel[3] - e->rel[3]) + (rel[7] - e->rel[7]) * (rel[7] - e->rel[7]) + (rel[11] - e->rel[11]) * (rel[11] - e->rel[11]));
    bool was = e->rel_frame && e->rel_frame + 2 >= nowp;
    if (e->known >= 0) {   // a known item: in the hand while it is in that hand's reach, from the first present; out of reach (put away): not held
        bool in = held_len2(rel) < 50.0f * 50.0f;
        if (in && !e->held) LOG("[fp] held item: the %s (%u vertices) is %.1f units from his %s game hand: in the hand at once, drawn in the %s controller's hand\n", HI_KNOWN[e->known].name, e->count, (double)sqrtf(held_len2(rel)), side ? "right" : "left", side ? "right" : "left");
        if (!in && e->held) LOG("[fp] held item: the %s left the hand's reach (%.0f units): put away\n", HI_KNOWN[e->known].name, (double)sqrtf(held_len2(rel)));
        e->held = in;
        if (in && !strcmp(HI_KNOWN[e->known].name, "Bug Net")) atomic_store(&g_net_present, nowp);
        memcpy(e->rel, rel, sizeof rel), e->rel_frame = nowp;
        return;
    }
    if (e->held) {
        if (was && jump > 5.0f) { hi_drop(e, "its offset from the hand jumped (thrown or put down)"); return; }
        if (held_len2(rel) > HI_LEAVE * HI_LEAVE) { hi_drop(e, "it left the hand's reach"); return; }
        memcpy(e->rel, rel, sizeof rel), e->rel_frame = nowp;
        return;
    }
    // the hand's world place (the main view of this frame), for "the hand moved"
    // "The hand moved" is measured against HIS BODY, not the world: where his chest bone lies in the hand's own frame (H^-1 x chest, both of this present, so the view cancels).
    // (Not the hand's place in the world: walking, or the fall after a load, moved hand and back alike, and the sheathed sword's hilt, 72 units off on his
    // back with a constant offset, passed as held.) No chest bone seen in this present (another body is drawn for the player): no movement proof.
    float hw[3] = {0, 0, 0};
    bool hw_ok = g_chest_frame + 1 >= nowp && g_chest_frame;
    if (hw_ok) for (int c = 0; c < 3; c++) hw[c] = hi[c * 4] * g_chest[0] + hi[c * 4 + 1] * g_chest[1] + hi[c * 4 + 2] * g_chest[2] + hi[c * 4 + 3];
    // Two streaks: FIXED to the hand (the offset within 0.15 units / 0.004: a tool on the hand's bone) and CARRIED by it (within 2.5 units / 0.06: a pot, a bomb, a rock follow the
    // hands with a little play). The carried one needs the stronger proof: the hand must have gone 6 units AWAY from where the streak began (not a path length: an idle hand's
    // sway adds up to any length without leaving its place), so a thing that stays put next to an idle hand can never pass.
    bool same = was && e->steady > 0, loose = same;
    if (same) for (int i = 0; i < 12; i++) { float df = fabsf(rel[i] - e->rel0[i]); if (df > ((i & 3) == 3 ? 0.15f : 0.004f)) same = false; if (df > ((i & 3) == 3 ? 2.5f : 0.06f)) { loose = false; break; } }
    if (!loose) memcpy(e->rel0, rel, sizeof rel), e->steady = 1, e->moved = 0, e->tight = true, e->away = 0, memcpy(e->hw0, hw, sizeof hw);
    else {
        if (!same) e->tight = false;
        if (hw_ok) { float ax = hw[0] - e->hw0[0], ay = hw[1] - e->hw0[1], az = hw[2] - e->hw0[2], aw = sqrtf(ax * ax + ay * ay + az * az); if (aw > e->away && aw < 3000.0f) e->away = aw; }
        e->steady++;
        if (hw_ok && e->hw_ok) { float dx = hw[0] - e->hw[0], dy = hw[1] - e->hw[1], dz = hw[2] - e->hw[2], s = sqrtf(dx * dx + dy * dy + dz * dz); if (s < 60.0f) e->moved += s; }
    }
    memcpy(e->hw, hw, sizeof hw), e->hw_ok = hw_ok;
    memcpy(e->rel, rel, sizeof rel), e->rel_frame = nowp;
    // In the hand: the same offset for 12 presents while the hand travelled 1.5 units (proof by movement), or AT ONCE (8 presents) while the game itself has something out in his
    // hand (sshd_sword_drawn: the weapon line is away from his body: the sword or an item) and the model sits in the hand's own reach (60 units) and not on his back or belt
    // (60 units or more from his chest bone): a player standing still moves the game's hand too little for the first rule.
    float chest = -1.0f;
    if (g_chest_frame + 1 >= nowp) { float dx = e->blk[3] - g_chest[0], dy = e->blk[7] - g_chest[1], dz = e->blk[11] - g_chest[2]; chest = sqrtf(dx * dx + dy * dy + dz * dz); }
    e->chest = chest;
    bool at_once = e->tight && e->steady >= 8 && sshd_sword_drawn() == 1 && held_len2(rel) < 60.0f * 60.0f && chest >= 60.0f;
    // In the hand means IN REACH of it: 50 units. (Measured on the Quest 3: Gust Bellows 18, whip grip 10, Clawshot 16, sword pieces 10, a carried pot 46; the sword and the
    // shield on his back are 64 to 72 from the hanging hands and passed the movement test twice: no proof of movement makes a thing on his back a held thing.)
    bool reach_ok = held_len2(rel) < 50.0f * 50.0f;
    bool carried = !e->tight && e->steady >= 12 && e->away >= 6.0f && reach_ok;
    // (fixed: the hand must have gone 1.5 units AWAY from where the streak began. It is not the path length: an idle hand's sway added up to it:
    //  the sheathed sword's hilt, 71 units off on his back, was taken for held and drawn at the controller.)
    if ((e->tight && e->steady >= 12 && e->away >= 1.5f && reach_ok) || (at_once && reach_ok) || carried) {
        if (carried) LOG("[fp] held item: carried (it stayed within 2.5 units of the hand while the hand went %.1f units from where it was)\n", (double)e->away);
        e->held = true;
        if (at_once && e->moved < 1.5f) LOG("[fp] held item: accepted at once (the game has something out in his hand; %.0f units from his chest)\n", (double)chest);
        LOG("[fp] held item: a %u-vertex model (vertex buffer %llx) kept its offset from his %s game hand (%.1f %.1f %.1f, %.1f units) for %d presents while the hand moved %.1f units: it is in that hand, drawn in the %s controller's hand from now on\n",
            e->count, (unsigned long long)e->vb, side ? "right" : "left", (double)rel[3], (double)rel[7], (double)rel[11], (double)sqrtf(held_len2(rel)), e->steady, (double)e->moved, side ? "right" : "left");
    }
}
void xr_body_hi_hand(int side, uint64_t nowp);
static void hi_hand_drawn(int side, uint64_t nowp) { for (int i = 0; i < HI_MAX; i++) if (g_hi[i].vb && g_hi[i].side == side) hi_measure(&g_hi[i], nowp); }
static void inhand_hand(int side, uint64_t now);
void xr_body_hi_hand(int side, uint64_t nowp) { hi_hand_drawn(side, nowp); inhand_hand(side, nowp); }
static void hi_put(uint64_t *slots, const float nw[12]) {   // the draw gets a copy of its constants with the new model-view
    const float *g = (const float *)(uintptr_t)slots[0];
    uint8_t *dst = g_hb_ring[g_hb_next++ % HB_RING];
    memcpy(dst, g, slots[1]);
    memcpy((float *)dst + 16, nw, 48);
    remember_slot(&slots[0]);
    slots[0] = (uint64_t)(uintptr_t)dst;
}
static bool skinned(const XrBodyDraw *d);
static bool own_near(const XrBodyDraw *d);
static bool is_hand_draw(const XrBodyDraw *d);
extern int coop_pose_link_kind(uint32_t vertices, bool rigid);   // (-1: none of his known parts)
// ---- What he carries over his head (action 0x43: a bomb, a pot, a rock, a barrel) is drawn AT THE HANDS: a small one (a bomb: radius 34 with its fuse) sits by the right
// fist, drawn smaller so that he sees past it (down to 60 %, carry_small below); a big thing (radius over 45 units) sits between both hands when both controllers are tracked. The game holds it 73 units above the hand bones, next to the eye in first person: a bomb filled a third
// of the view (PC picture bomb1). Its size comes from its own vertices (centre, radius and box, once per vertex buffer). It does not cover the middle of the view.
// Thrown or put down (the action ends): the game's place again, not drawn while within 60 units of the eye in the first 40 presents. LARECOMP_SSHD_FP_CARRY=0: as before.
#define ACT_CARRY 0x43u
static struct { uint64_t vb, seen, at; uint32_t count; float c[3], r, off[3], bc[3], bh[3], rel[3], s, phi, h; } g_carry;   // (off: where it was drawn minus where the game had it, at the last carried present; bc, bh: its box in its own frame; rel, s: a small one's place from the hand and its size, eased once a present)
static void carry_bounds(const XrBodyDraw *d, float c[3], float *r, float bc[3], float bh[3]) {
    c[0] = c[1] = c[2] = 0, *r = 20.0f;
    for (int k = 0; k < 3; k++) bc[k] = 0, bh[k] = 14.0f;
    int ap = -1;
    for (int i = 0; i < d->n; i++) if (d->a[i].loc == 0 && d->a[i].fmt == 0x22) ap = i;
    if (ap < 0 || d->a[ap].stride < 12) return;
    uint64_t stride = d->a[ap].stride, first = d->indexed ? 0 : d->first, n = d->indexed ? (d->a[ap].size - d->a[ap].off) / stride : d->count;
    if (n > 20000) n = 20000;
    if (n < 3 || d->a[ap].off + (first + n) * stride > d->a[ap].size) return;
    const uint8_t *pb = (const uint8_t *)(uintptr_t)(d->a[ap].base + d->a[ap].off);
    double s[3] = {0, 0, 0};
    for (uint64_t v = 0; v < n; v++) { const float *p = (const float *)(pb + (first + v) * stride); s[0] += p[0], s[1] += p[1], s[2] += p[2]; }
    for (int k = 0; k < 3; k++) c[k] = (float)(s[k] / (double)n);
    float m = 0;
    for (uint64_t v = 0; v < n; v++) { const float *p = (const float *)(pb + (first + v) * stride); float dx = p[0] - c[0], dy = p[1] - c[1], dz = p[2] - c[2], q = dx * dx + dy * dy + dz * dz; if (q > m) m = q; }
    if (m > 1.0f && m < 200.0f * 200.0f) *r = sqrtf(m);
    float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
    for (uint64_t v = 0; v < n; v++) { const float *p = (const float *)(pb + (first + v) * stride); for (int k = 0; k < 3; k++) lo[k] = p[k] < lo[k] ? p[k] : lo[k], hi[k] = p[k] > hi[k] ? p[k] : hi[k]; }
    if (m > 1.0f && m < 200.0f * 200.0f) for (int k = 0; k < 3; k++) bc[k] = (lo[k] + hi[k]) * 0.5f, bh[k] = (hi[k] - lo[k]) * 0.5f;
}
// A small carried thing, the picture only: where its middle goes (from the right fist, view space: +y up, -z ahead, the eye at 0) and how large it is drawn. One rule:
// it sits on the side of the hand that is AWAY FROM THE EYE. A hand well below the eyes: under it. A hand near or above eye height: on top of it (as for an overhead
// throw). In between it swings round by the far side of the hand (never between the hand and the eye), at most 10 degrees a present: *phi, 0 = under, pi = on top.
// Its size keeps it within a 20-degree half angle (60 % at the least). Should it reach into the 15-degree cone ahead it is turned away from the view's axis, out to
// the side first (so it never has to cross the middle). Nearer than 60 units to an eye it is moved off along the eye's line, by at most its own radius (at 50 it still
// took 12 to 14 % of an eye's picture).
// M: the game's model-view of it (its turn in the view stays the game's: upright).
static void carry_small(const float H[3], const float up[3], const float *M, float phi, float rel[3], float *size) {
    float d = sqrtf(H[0] * H[0] + H[1] * H[1] + H[2] * H[2]), r = g_carry.r;
    float s = 0.342f * d / r;   // (sin 20 deg)
    s = s < 0.6f ? 0.6f : s > 1.0f ? 1.0f : s;

    float top = 0;   // how far its box reaches along `up` from its middle
    for (int k = 0; k < 3; k++) top += fabsf(M[k] * up[0] + M[4 + k] * up[1] + M[8 + k] * up[2]) * g_carry.bh[k];
    float hu = H[0] * up[0] + H[1] * up[1] + H[2] * up[2], away[3], C[3];
    for (int k = 0; k < 3; k++) away[k] = H[k] - up[k] * hu;
    away[2] -= 8.0f;   // (a hand straight over the head: "away" is ahead)
    float al = sqrtf(away[0] * away[0] + away[1] * away[1] + away[2] * away[2]);
    al = al > 1e-3f ? al : 1.0f;
    float co = cosf(phi), si = sinf(phi);
    for (int k = 0; k < 3; k++) C[k] = H[k] + (s * top + 3.0f) * (-up[k] * co + away[k] / al * si) + away[k] / al * 6.0f;
    float wide = g_carry.bh[0] > g_carry.bh[1] ? g_carry.bh[0] : g_carry.bh[1];
    wide = wide > g_carry.bh[2] ? wide : g_carry.bh[2];
    float D = sqrtf(C[0] * C[0] + C[1] * C[1] + C[2] * C[2]);
    if (D > 1.0f) {
        float half = asinf(s * wide / D > 0.95f ? 0.95f : s * wide / D), want = half + 0.262f;   // (15 deg)
        float c = -C[2] / D, th = acosf(c < -1.0f ? -1.0f : c > 1.0f ? 1.0f : c);
        if (th < want) {
            float px = C[0] + 8.0f, py = C[1], pl = sqrtf(px * px + py * py);
            px = pl > 1e-3f ? px / pl : 1.0f, py = pl > 1e-3f ? py / pl : 0.0f;
            C[0] = D * sinf(want) * px, C[1] = D * sinf(want) * py, C[2] = -D * cosf(want);
        }
        // at least 60 units from both eyes (half the distance between them: 3.2 units)
        float dl = sqrtf((C[0] + 3.2f) * (C[0] + 3.2f) + C[1] * C[1] + C[2] * C[2]), dr = sqrtf((C[0] - 3.2f) * (C[0] - 3.2f) + C[1] * C[1] + C[2] * C[2]);
        float near = dl < dr ? dl : dr;
        if (near < 60.0f) {
            float add = 60.0f - near;
            add = add > r ? r : add;
            float now = sqrtf(C[0] * C[0] + C[1] * C[1] + C[2] * C[2]);
            for (int k = 0; k < 3; k++) C[k] *= (now + add) / now;
        }
    }
    for (int k = 0; k < 3; k++) rel[k] = C[k] - H[k];
    *size = s;
}
static int carried(uint64_t *slots, const XrBodyDraw *d, uint64_t nowp) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_CARRY"); on = !(e && atoi(e) == 0); }
    extern uint32_t xr_fp_action(void);
    if (!on || !slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX) return 0;
    uint64_t vb = d->a[0].base;
    extern bool xr_carry_held(void);
    bool carrying = xr_fp_action() == ACT_CARRY || (xr_fp_action() == 0x41u && xr_carry_held());   // (0x41 = the throw: he holds it through the 10-frame wind-up)
    if (!carrying) {
        // The carry ends (put down 0x42 / 0x44, or let go in the throw 0x41): the game's place again. The game lowers it from over his head, beside
        // the eye, where it filled a third of the view for ten presents (PC run bomb6), and a
        // blend from the hand only delays that: for up to 40 presents after the action it is NOT DRAWN while it is within 60 units of the eye. (The real cure is to start
        // the thrown actor at the hand, as arrows and seeds do; until then.)
        if (g_carry.vb != vb || g_carry.count != d->count || nowp <= g_carry.seen || nowp > g_carry.seen + 40) return 0;
        const float *G = (const float *)(uintptr_t)slots[0] + 16;
        {   // (the proof of a throw: what the game does with it in the presents after)
            static uint64_t said; static int lines;
            if (nowp != said && nowp <= g_carry.seen + 20 && lines < 60) said = nowp, lines++, LOG("[fp] carried thing %d presents after the carry ended: %.0f units from the eye at %.0f %.0f %.0f, size %.2f\n", (int)(nowp - g_carry.seen), (double)sqrtf(held_len2(G)), (double)G[3], (double)G[7], (double)G[11],
                (double)(nowp >= g_carry.seen + 6 ? 1.0f : g_carry.s + (1.0f - g_carry.s) * (float)(nowp - g_carry.seen) / 6.0f));
        }
        if (held_len2(G) < 60.0f * 60.0f) return 2;
        if (g_carry.s >= 0.999f || nowp >= g_carry.seen + 6) return 0;
        // drawn smaller while held: it grows back over 6 presents, about its own middle, at the game's place
        if (d->n < 3 && slots[1] < 400) return 2;   // (its full-size depth copy would hide the smaller picture)
        float s = g_carry.s + (1.0f - g_carry.s) * (float)(nowp - g_carry.seen) / 6.0f, gw[12];
        memcpy(gw, G, 48);
        for (int k = 0; k < 3; k++) {
            const float *R = G + k * 4;
            gw[k * 4 + 3] += (1.0f - s) * (R[0] * g_carry.bc[0] + R[1] * g_carry.bc[1] + R[2] * g_carry.bc[2]);
            for (int j = 0; j < 3; j++) gw[k * 4 + j] *= s;
        }
        hi_put(slots, gw);
        return 1;
    }
    bool mine = g_carry.vb == vb && g_carry.count == d->count && g_carry.seen + 5 >= nowp;
    if (d->n < 3 && slots[1] < 400) return mine ? 2 : 0;   // (its depth pre-pass copy)
    if (!mine) {
        const float *M0 = (const float *)(uintptr_t)slots[0] + 16;
        if (g_hi_log > 1 && d->count >= 60 && held_len2(M0) < 200.0f * 200.0f) {   // (research: why a model near him is or is not the carried thing, 16 lines)
            static uint64_t seenv[16]; static int nsv; bool have = false;
            for (int i = 0; i < nsv; i++) have |= seenv[i] == (vb ^ d->count);
            if (!have && nsv < 16) { seenv[nsv++] = vb ^ d->count; LOG("[fp] carried? %u vertices (vb %llx, %d attributes) %.0f from the eye: perspective %d, his memory %d, his part %d\n", d->count, (unsigned long long)vb, d->n, (double)sqrtf(held_len2(M0)), hi_persp(slots), own_near(d), coop_pose_link_kind(d->count, true)); }
        }
        if (g_carry.vb && g_carry.seen + 5 >= nowp) return 0;   // (he carries one thing)
        if (d->count < 60 || !hi_persp(slots) || coop_pose_link_kind(d->count, true) >= 0) return 0;   // (not "his memory": the bomb's buffer is in it)
        float q[2];
        for (int sd = 0; sd < 2; sd++) {
            if (!g_hgame_frame[sd] || g_hgame_frame[sd] + 1 < nowp) return 0;
            float dx = M0[3] - g_hgame[sd][3], dy = M0[7] - g_hgame[sd][7], dz = M0[11] - g_hgame[sd][11];
            q[sd] = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        if (q[0] > 110.0f || q[1] > 110.0f || fabsf(q[0] - q[1]) > 40.0f) return 0;   // (at both hands, about as far from each)
        // ... and BEYOND the hands as seen from his chest: his arms hold it up and out, so it lies at least as far along chest -> hands as the hands themselves. His own
        // gear does not: the sheathed sword on his back is 31 / 36 units from the raised hands and was taken for the carried thing (PC run bomb4), the bomb stayed where it was.
        // No chest bone in this present (another body is drawn for him): no proof, the thing stays at the game's place.
        if (!g_chest_frame || g_chest_frame + 1 < nowp) return 0;
        {   float u[3], t[3], uu = 0, tu = 0;
            for (int k = 0; k < 3; k++) u[k] = (g_hgame[0][k * 4 + 3] + g_hgame[1][k * 4 + 3]) * 0.5f - g_chest[k], t[k] = M0[k * 4 + 3] - g_chest[k], uu += u[k] * u[k], tu += t[k] * u[k];
            if (uu < 15.0f * 15.0f || tu < 0.8f * uu) return 0; }
        g_carry.vb = vb, g_carry.count = d->count;
        carry_bounds(d, g_carry.c, &g_carry.r, g_carry.bc, g_carry.bh);
        g_carry.at = 0, g_carry.s = 1.0f;
        LOG("[fp] carried: a %u-vertex model %.0f / %.0f units from his game hands (radius %.0f): drawn %s; box %.0f x %.0f x %.0f about %.0f %.0f %.0f in its own frame\n", d->count, (double)q[0], (double)q[1], (double)g_carry.r, g_carry.r > 45.0f ? "between the hands" : "under the right fist",
            (double)(2 * g_carry.bh[0]), (double)(2 * g_carry.bh[1]), (double)(2 * g_carry.bh[2]), (double)g_carry.bc[0], (double)g_carry.bc[1], (double)g_carry.bc[2]);
    }
    g_carry.seen = nowp;
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    float MV[12], ML[12], nw[12];
    if (!xr_fp_hand_view(1, MV)) return 0;   // (no right controller: at the game's place, never hidden)
    float r = g_carry.r;
    memcpy(nw, M, 48);
    if (r <= 45.0f) {   // a small thing: under the fist, out of the middle of the view (carry_small); its place from the hand and its size are eased, once a present
        const float H[3] = {MV[3], MV[7], MV[11]}, wu[3] = {0, 1, 0};
        float up[3], rel[3], s;
        if (!xr_fp_dir_to_view(wu, up)) up[0] = 0, up[1] = 1, up[2] = 0;
        if (g_carry.at != nowp) {
            bool on = g_carry.at && g_carry.at + 3 >= nowp;
            float hu = H[0] * up[0] + H[1] * up[1] + H[2] * up[2];
            g_carry.h = !on ? hu : hu > g_carry.h + 2.0f ? hu - 2.0f : hu < g_carry.h - 2.0f ? hu + 2.0f : g_carry.h;   // (hysteresis: 4 units)
            float w = (g_carry.h + 15.0f) / 20.0f;   // (under from 15 units below the eyes, on top from 5 above)
            w = w < 0 ? 0 : w > 1 ? 1 : w;
            float want = 3.14159265f * w * w * (3.0f - 2.0f * w);
            g_carry.phi = !on ? want : want > g_carry.phi + 0.1745f ? g_carry.phi + 0.1745f : want < g_carry.phi - 0.1745f ? g_carry.phi - 0.1745f : want;
            carry_small(H, up, M, g_carry.phi, rel, &s);
            // its place from the hand moves at most 5 units a present beyond the hand's own movement
            float m[3], ml = 0;
            for (int k = 0; k < 3; k++) m[k] = rel[k] - g_carry.rel[k], ml += m[k] * m[k];
            ml = sqrtf(ml);
            float a = !on ? 1.0f : ml > 5.0f ? 5.0f / ml : 1.0f;
            for (int k = 0; k < 3; k++) g_carry.rel[k] += m[k] * a;
            g_carry.s = !on ? s : g_carry.s + (s - g_carry.s) * 0.35f, g_carry.at = nowp;
        }
        s = g_carry.s;
        for (int k = 0; k < 3; k++) {
            for (int j = 0; j < 3; j++) nw[k * 4 + j] = M[k * 4 + j] * s;
            nw[k * 4 + 3] = H[k] + g_carry.rel[k] - s * (M[k * 4] * g_carry.bc[0] + M[k * 4 + 1] * g_carry.bc[1] + M[k * 4 + 2] * g_carry.bc[2]);
        }
    } else {
        // a big thing: its centre beside the right palm (8 units along the fingers, its own radius off it), or between both hands; it keeps the game's own turn in the view
        const float *c = g_carry.c, P[3] = {8.0f, 0.0f, -(r + 1.0f)};
        float cv[3];
        for (int k = 0; k < 3; k++) cv[k] = MV[k * 4] * P[0] + MV[k * 4 + 1] * P[1] + MV[k * 4 + 2] * P[2] + MV[k * 4 + 3];
        for (int k = 0; k < 3; k++) nw[k * 4 + 3] = cv[k] - (M[k * 4] * c[0] + M[k * 4 + 1] * c[1] + M[k * 4 + 2] * c[2]);
        bool both = xr_fp_hand_view(0, ML);
        if (both) for (int k = 0; k < 3; k++) { float mid = (MV[k * 4 + 3] + ML[k * 4 + 3]) * 0.5f; nw[k * 4 + 3] += mid - cv[k]; cv[k] = mid; }
        // Never across the middle of the view: only when it stands in front of the eyes is its top edge kept 6 units under the eye's height. (+y up, the eye at 0.)
        if (fabsf(cv[0]) < r && cv[1] + r > -6.0f) { float down = cv[1] + r + 6.0f; nw[7] -= down, cv[1] -= down; }
        if (!both) {   // one hand, raised to eye height or above: it holds it UP (over the eye line); between 25 units under the eyes and 5 over them the two places blend
            float w = (MV[7] + 25.0f) / 30.0f;
            w = w < 0 ? 0 : w > 1 ? 1 : w, w = w * w * (3.0f - 2.0f * w);
            const float up[3] = {MV[3], MV[7] + r + 1.0f, MV[11]};
            for (int k = 0; k < 3; k++) nw[k * 4 + 3] += (up[k] - cv[k]) * w;
        }
    }
    g_carry.off[0] = nw[3] - M[3], g_carry.off[1] = nw[7] - M[7], g_carry.off[2] = nw[11] - M[11];
    hi_put(slots, nw);
    g_hi_stat[2]++;
    return 1;
}
// LARECOMP_SSHD_FP_ITEM_DUMP=<folder> (research): a held item's vertex data, palette, hand block and the aim ray, a file per model and hand, rewritten every 300 presents (sshd/tools/item_axis.py)
static void hi_dump(const HeldItem *e, const uint64_t *slots, const XrBodyDraw *d, uint64_t nowp) {
    static const char *dir; static int on = -1; static uint64_t every = 300;
    if (on < 0) { dir = getenv("LARECOMP_SSHD_FP_ITEM_DUMP"); on = dir && *dir; const char *ev = getenv("LARECOMP_SSHD_FP_ITEM_DUMP_EVERY"); if (ev && atoi(ev) > 2) every = (uint64_t)atoi(ev); }
    if (!on || nowp % every > 2 || !d->n || g_hgame_frame[e->side] + 2 < nowp) return;
    char path[600];
    snprintf(path, sizeof path, "%s/item_%u_%s_%s_%llu.bin", dir, e->count, e->skin ? "skin" : "rigid", e->side ? "R" : "L", (unsigned long long)(nowp / every));
    FILE *o = fopen(path, "wb");
    if (!o) return;
    float MV[12] = {0}, dirv[3] = {0}, st[3], pt[3]; bool hit;
    xr_fp_hand_view(e->side, MV);
    extern bool xr_aim_now(float start[3], float point[3], bool *hit);
    if (xr_aim_now(st, pt, &hit)) { float w[3] = {pt[0] - st[0], pt[1] - st[1], pt[2] - st[2]}; xr_fp_dir_to_view(w, dirv); }
    uint32_t h[6] = {0x4d455449u, (uint32_t)d->n, d->count, (uint32_t)d->indexed, (uint32_t)(e->skin ? slots[7] / 48 : 0), d->first};
    fwrite(h, 4, 6, o);
    fwrite(g_hgame[e->side], 4, 12, o), fwrite(e->blk, 4, 12, o), fwrite(MV, 4, 12, o), fwrite(dirv, 4, 3, o);
    for (int i = 0; i < d->n; i++) {
        uint64_t len = d->a[i].size < (4u << 20) ? d->a[i].size : (4u << 20);
        uint32_t a[4] = {d->a[i].loc, d->a[i].fmt, d->a[i].off, d->a[i].stride};
        fwrite(a, 4, 4, o), fwrite(&len, 8, 1, o), fwrite((const void *)(uintptr_t)d->a[i].base, 1, (size_t)len, o);
    }
    if (e->skin) fwrite((const void *)(uintptr_t)slots[6], 48, (size_t)(slots[7] / 48), o);
    fclose(o);
}
// The slingshot's pouch and bands at our hands (xr_sling.h). Q = its palette already at the controller. LARECOMP_SSHD_FP_SLING=0: the game's sling.
static void sling_apply(float *Q, uint64_t nowp) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_SLING"); on = !(e && atoi(e) == 0); }
    if (!on) return;
    float st[3], pt[3], w[3], aim[3] = {0, 0, -1}, ML[12], other[3], delta[3], o[3]; bool hit;
    extern bool xr_aim_now(float start[3], float point[3], bool *hit);
    if (xr_aim_now(st, pt, &hit)) { for (int r = 0; r < 3; r++) w[r] = pt[r] - st[r]; xr_fp_dir_to_view(w, aim); }
    else if (xr_fp_hand_ray(1, o, w)) xr_fp_dir_to_view(w, aim);
    bool left = xr_fp_hand_view(0, ML);
    if (left) other[0] = ML[3], other[1] = ML[7], other[2] = ML[11];
    const float pouch[3] = {Q[12 + 3], Q[12 + 7], Q[12 + 11]};
    float k = xr_sling_delta(Q, pouch, aim, left ? other : NULL, delta);
    if (g_hi_log) { static uint64_t last; if (nowp >= last + 30) { last = nowp; LOG("[fp] sling: present %llu, pouch %.1f %.1f %.1f moved by %.1f %.1f %.1f (%.2f ours), left hand %.1f %.1f %.1f, aim %.2f %.2f %.2f\n", (unsigned long long)nowp, (double)pouch[0], (double)pouch[1], (double)pouch[2], (double)delta[0], (double)delta[1], (double)delta[2], (double)k, left ? (double)other[0] : 0, left ? (double)other[1] : 0, left ? (double)other[2] : 0, (double)aim[0], (double)aim[1], (double)aim[2]); } }
    for (unsigned b = 1; b < XR_SLING_BONES; b++) for (int r = 0; r < 3; r++) Q[b * 12 + r * 4 + 3] += delta[r];
}
static uint64_t g_beetle_at;   // (the Beetle is on his arm: its wings have the True Master's counts, they are not a blade)
static bool sword_part_count(uint32_t n) { return n == 408 || n == 1128 || n == 1278 || n == 972; }   // (the True Master, Long / White and Master blades' parts)
// 0: not a held thing (the other rules decide); 1: placed at a controller (draw it); 2: do not draw it; 3: a piece of a held item left at the game's place (draw it as it is)
static int held_any(uint64_t *slots, const XrBodyDraw *d, unsigned rt_w) {
    if (g_hi_on < 0) hi_cfg();
    if (!g_hi_on || !d->n || rt_w < 1000) return 0;
    uint64_t nowp = renderer_present_count(), vb = d->a[0].base;
    {   // entries nobody drew for a while are forgotten (a held one: put away)
        static uint64_t swept;
        if (swept != nowp) {
            swept = nowp;
            for (int i = 0; i < HI_MAX; i++) if (g_hi[i].vb && nowp > g_hi[i].seen + (g_hi[i].held ? 3 : 30)) hi_drop(&g_hi[i], "it is not drawn any more (put away)");
            if (g_hi_log && nowp % 300 == 0 && g_sw_stat[0]) {
                LOG("[fp] sword, last 300 presents: its piece drawn in %u; in the game hand's reach in %u (placed at the controller %u, NOT placed %u); out of reach, on his back, in %u (placed anyway %u); its other pieces: %s (%u times), hidden as on his body %u times\n", g_sw_stat[0], g_sw_stat[1], g_sw_stat[3], g_sw_stat[4], g_sw_stat[2], g_sw_stat[5],
                    g_swp_missing ? "FAULT, one that went with the blade was HIDDEN" : "none missing", g_swp_missing, g_swp_hidden);
                memset(g_sw_stat, 0, sizeof g_sw_stat), g_swp_missing = g_swp_hidden = 0;
            }
            if (g_hi_log && nowp % 60 == 0) {   // once a second: what is being considered (at most 6 lines)
                int nl = 0;
                for (int i = 0; i < HI_MAX && nl < 6; i++) {
                    HeldItem *e = &g_hi[i];
                    if (!e->vb) continue;
                    nl++;
                    float off = sqrtf(held_len2(e->rel));
                    LOG("[fp] held? %u %s vb %llx: %s game hand, offset %.1f %.1f %.1f (%.1f units), steady %d presents (%s), hand moved %.2f units and %.1f away, %.0f from his chest, something out %d -> %s\n", e->count, e->skin ? "skinned" : "rigid", (unsigned long long)e->vb,
                        e->side ? "RIGHT" : "LEFT", (double)e->rel[3], (double)e->rel[7], (double)e->rel[11], (double)off, e->steady, e->tight ? "fixed" : "with play", (double)e->moved, (double)e->away, (double)e->chest, sshd_sword_drawn(),
                        e->held ? "IN THE HAND (drawn at the controller)" : e->rel_frame + 2 < nowp ? "no: its hand was not drawn with it in one present" : e->steady < 8 ? "no: the offset is not steady" :
                        off >= 60.0f && e->away < 1.5f ? "no: over 60 units from the hand and the hand has not moved 1.5 units" : e->chest >= 0 && e->chest < 60.0f && e->moved < 1.5f ? "no: on his back / belt (under 60 from the chest) and the hand has not moved" :
                        sshd_sword_drawn() != 1 && e->moved < 1.5f ? "no: the game has nothing out and the hand has not moved" : "waiting");
                }
            }
            if (g_hi_log && nowp % 300 == 0 && (g_hi_stat[0] | g_hi_stat[1] | g_hi_stat[2] | g_hi_stat[3])) {
                LOG("[fp] held items, last 300 presents: placed with this present's hand %u, with the last offset (drawn before the hand) %u, other pieces %u, skinned pieces %u\n", g_hi_stat[0], g_hi_stat[1], g_hi_stat[2], g_hi_stat[3]);
                memset(g_hi_stat, 0, sizeof g_hi_stat);
            }
        }
    }
    // (The carried thing first: the bomb's buffer lies in his own model's memory and has 759 vertices, which the hand rule reads as "a hand of another outfit".)
    if (d->count != 744 && d->count != 750 && held_kind_of(d->count) < 0 && !skinned(d)) { int cr = carried(slots, d, nowp); if (cr) return cr; }
    if (is_hand_draw(d) || held_kind_of(d->count) >= 0) return 0;
    bool sk = skinned(d);
    // ---- a piece of the SWORD's or the SHIELD's own model (the practice sword is three buffers: 630, 102 and the 882-vertex blade, which sits on his back while sheathed): it goes
    // with the piece the count table knows, through the very transform that piece was drawn with, so the whole sword moves as one and no piece is learned on its own at another
    // moment (seen: hilt without blade). Not while the sword is not placed (sheathed: its pieces stay on his back).
    // A piece FOLLOWS the blade unless it is proven to be on his body: the Goddess Sword's scabbard is a buffer of the sword's model too and stays on his back; carried along it
    // hung in the air beside the fist (3S). Proof = its place in the blade's OWN frame (blade^-1 x piece, so a turning sword does not count) has moved by more than
    // 6 units since the sword came into the hand; then it is hidden with his body until the sword is put away. Everything else follows: a rule that needs a fresh hand block or
    // a steady view-space offset lost the blade itself in a fast slash (seen on a Quest 3: hilt in the fist, blade gone for 6 and 3 frames). The failure mode here is
    // "a piece shown at the hand", never "a piece gone" while the sword is drawn. Sheathed: its pieces are on his body and hidden with it.
    if (!sk) for (int k = 0; k < 2; k++) {
        if (!g_held_vb[k] || vb == g_held_vb[k] || !(vb + HI_MEM >= g_held_vb[k] && vb <= g_held_vb[k] + HI_MEM)) continue;
        if (!slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX) return 0;
        bool placed = g_held_placed_frame[k] + 2 >= nowp;
        if (d->n < 3 && slots[1] < 400) return placed ? 2 : 0;   // (its depth pre-pass copy)
        if (!hi_persp(slots) || g_held[k].blk_frame + 2 < nowp) return 0;
        const float *Mp = (const float *)(uintptr_t)slots[0] + 16, *B = g_held[k].blk;
        float dx = Mp[3] - B[3], dy = Mp[7] - B[7], dz = Mp[11] - B[11];
        if (dx * dx + dy * dy + dz * dz > 150.0f * 150.0f) return 0;   // (not on him at all)
        SwPiece (*pr)[6] = g_swp;
        int q = -1;
        for (int i = 0; i < 6; i++) if (pr[k][i].vb == vb) q = i;
        if (q < 0) { q = 0; for (int i = 1; i < 6; i++) if (pr[k][i].seen < pr[k][q].seen) q = i; memset(&pr[k][q], 0, sizeof pr[k][q]); pr[k][q].vb = vb; }
        if (g_hseq[k]) {   // pairing A: with the last hilt block drawn before this piece
            float hi2[12], Lc[12];
            if (a34_inv(g_hblk[k], hi2)) { a34_mul(hi2, Mp, Lc); pr[k][q].nA = pr[k][q].nA && swp_close(Lc, pr[k][q].LA) ? pr[k][q].nA + 1 : 1; memcpy(pr[k][q].LA, Lc, 48); if (placed) swp_moved(&pr[k][q], Lc, false); }
        }
        memcpy(pr[k][q].mp, Mp, 48), pr[k][q].mp_seq = g_hseq[k], pr[k][q].drawn_ok = false;
        if (!placed) memset(&pr[k][q].refA, 0, sizeof(SwpRef)), memset(&pr[k][q].refB, 0, sizeof(SwpRef)), pr[k][q].body = false, pr[k][q].followed = 0;   // (put away: the next draw starts anew)
        pr[k][q].seen = nowp;
        if (!placed || pr[k][q].body || g_held_A_frame[k] + 2 < nowp) {
            if (placed && !pr[k][q].body) return 0;   // (no transform to give it: as the game draws it, never hidden)
            if (!xr_fp_hide_head()) return 0;
            if (k == 0 && placed) {
                g_swp_hidden++;
                if (pr[k][q].followed > 10) {   // (it went with the blade for a while and is hidden now: that is the "blade gone" fault, whatever the reason)
                    g_swp_missing++;
                    static int saidf; if (saidf++ < 20) LOG("[fp] FAULT sword: its %u-vertex piece went with the blade for %u presents and is hidden now, present %llu (a piece of the drawn sword is missing)\n", d->count, pr[k][q].followed, (unsigned long long)nowp);
                }
            }
            { static uint32_t said[8]; static int ns; bool have = false; for (int i = 0; i < ns; i++) have |= said[i] == d->count; if (!have && ns < 8) { said[ns++] = d->count; LOG("[fp] held %s: its %u-vertex piece is on his body (%s): hidden with his body\n", k ? "shield" : "sword", d->count, placed ? "it moved against the blade" : "put away"); } }
            return 2;
        }
        float nw[12];
        bool exact = false;
        if (pr[k][q].known) {   // rigid: (the hilt's new place) x L. After the hilt in the present: the place it just got; before it: the controller's hand now x the hand offset
            float N[12], MVp[12];
            if (pr[k][q].after_hilt && g_hnew_seq[k] == g_hseq[k]) memcpy(N, g_hnew[k], 48), exact = true;
            else if (!pr[k][q].after_hilt && g_hpre_seq[k] == g_hseq[k]) memcpy(N, g_hpre[k], 48), exact = true;   // (another piece of this pass already set it)
            else if (!pr[k][q].after_hilt && g_hrelU_ok[k] && xr_fp_hand_view(k == 0 ? 1 : 0, MVp)) a34_mul(MVp, g_hrelU[k], N), memcpy(g_hpre[k], N, 48), g_hpre_seq[k] = g_hseq[k], exact = true;
            if (exact) a34_mul(N, pr[k][q].L, nw);
        }
        if (!exact) a34_mul(g_held_A[k], Mp, nw);   // (not learned yet: with the transform the hilt last got)
        memcpy(pr[k][q].drawn, nw, 48), pr[k][q].drawn_seq = g_hseq[k], pr[k][q].drawn_ok = exact && !pr[k][q].after_hilt;
        hi_put(slots, nw);
        g_hi_stat[2]++;
        if (pr[k][q].followed < 1000000) pr[k][q].followed++;
        { static uint32_t said[8]; static int ns; bool have = false; for (int i = 0; i < ns; i++) have |= said[i] == d->count; if (!have && ns < 8) { said[ns++] = d->count; LOG("[fp] held %s: its %u-vertex piece goes with it\n", k ? "shield" : "sword", d->count); } }
        return 1;
    }
    // ---- a piece of a held model: the same model memory, near the hand: it gets the root's A
    HeldItem *root = NULL;
    for (int i = 0; i < HI_MAX; i++) {
        HeldItem *e = &g_hi[i];
        if (!e->held || (e->vb == vb && e->count == d->count)) continue;
        if (e->known >= 0 && !(vb + 0x40000ull >= e->vb && vb <= e->vb + 0x40000ull)) continue;   // (a measured item: only what lies within 256 KB of it (the net's frame is 180 KB from its bag). "The same model memory" at 512 KB took the shield on his back, 405 KB from the whip's grip, for a piece of the whip: found by sshd/tests/test_held_items.c. The Bellows' other pieces are next to its body.)
        if (vb + HI_MEM >= e->vb && vb <= e->vb + HI_MEM) { root = e; break; }
    }
    if (root && !own_near(d) && coop_pose_link_kind(d->count, !sk) < 0) {
        float A[12];
        bool haveA = hi_on_forearm(root, nowp, A) || hi_A(root->side, nowp, A);
        if (!haveA && root->blk_frame == nowp) {   // (the root was drawn, the hand not yet: A from the root's own new place, MVctl x rel x M^-1)
            float MV[12], mi[12], t[12];
            if (xr_fp_hand_view(root->side, MV) && a34_inv(root->blk, mi)) { a34_mul(MV, root->rel, t), a34_mul(t, mi, A); haveA = true; }
        }
        if (!haveA && g_hi_A_frame[root->side] + 2 >= nowp && g_hi_A_frame[root->side]) { memcpy(A, g_hi_A[root->side], 48); haveA = true; }   // (the last present's: a frame of head movement off)
        if (!sk) {
            if (!slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX) return 0;
            const float *M = (const float *)(uintptr_t)slots[0] + 16;
            if (d->n < 3 && slots[1] < 400) return root->placed + 3 >= nowp ? 2 : 0;   // (its depth pre-pass copy: position only, small constants, another view space: it would stay at the game's place)
            if (!hi_persp(slots)) return 0;
            float dx = M[3] - g_hgame[root->side][3], dy = M[7] - g_hgame[root->side][7], dz = M[11] - g_hgame[root->side][11];
            if (g_hgame_frame[root->side] + 2 < nowp || dx * dx + dy * dy + dz * dz > 120.0f * 120.0f) return 0;   // (120 units: a blade or a cord is in reach of the hand; the same model's piece on his back is not)
            if (!haveA) { float mv[12]; return xr_fp_hand_view(root->side, mv) ? 3 : 2; }   // (no controller to hold it: it does not float at the game's hand)
            float nw[12];
            a34_mul(A, M, nw);
            hi_put(slots, nw);
            g_hi_stat[2]++;
            return 1;
        }
        // skinned: every bone of its palette through A
        uint64_t pa = slots[6], psz = slots[7];
        if (!pa || psz < 48 || psz > PAL_MAX) return 0;
        const float *P = (const float *)(uintptr_t)pa;
        const BoneSet *bs = bones_of(d, 0);
        if (!bs || !bs->valid || !bs->n || (uint64_t)bs->ids[0] * 48 + 48 > psz) return 0;
        {   const float *B = P + bs->ids[0] * 12;   // (one of the draw's own bones: the palette may be shared with other models)
            float dx = B[3] - g_hgame[root->side][3], dy = B[7] - g_hgame[root->side][7], dz = B[11] - g_hgame[root->side][11];
            if (g_hgame_frame[root->side] + 2 < nowp || dx * dx + dy * dy + dz * dz > 250.0f * 250.0f) return 0; }
        if (!haveA) { float mv[12]; return xr_fp_hand_view(root->side, mv) ? 3 : 2; }
        uint8_t *dst = g_pal_ring[g_pal_next++ % PAL_RING];
        float *Q = (float *)dst;
        for (uint64_t b = 0; b < psz / 48; b++) a34_mul(A, P + b * 12, Q + b * 12);
        remember_slot(&slots[6]);
        slots[6] = (uint64_t)(uintptr_t)dst;
        g_hi_stat[3]++;
        return 1;
    }
    // The sword's own parts are never LEARNED here: in his hand they are inhand_rule's (within 25 units of the right game hand) or item_place's. The sheathed blade on his back
    // keeps its offset from a game hand while he draws the Slingshot's pouch, was taken for a thing in his LEFT hand, and its hilt filled the view (PC).
    // (The Beetle's wings have the True Master's counts: while it is there they are its wings.)
    if (!sk && sword_part_count(d->count) && !(g_beetle_at && nowp <= g_beetle_at + 30)) return 0;
    // ---- a model of its own near one of his game hands: rigid (its model-view), or skinned with a palette of its own (the bone its first vertex hangs on stands for it)
    HeldItem *e = hi_find(vb, d->count);
    const float *M;
    if (sk) {
        const BoneSet *bs = bones_of(d, 0);
        uint64_t psz = slots[7];
        if (!slots[6] || psz < 48 || psz > 64 * 48 || !bs || !bs->valid || !bs->n || (uint64_t)bs->ids[0] * 48 + 48 > psz) return 0;   // (a small palette: an item's own, not a scene palette shared by many models)
        if (d->n < 4) {   // (the depth pre-pass copy of an item that is drawn in the hand)
            if (g_hi_log && e && e->held && e->placed + 3 < nowp) { static int said; if (said++ < 3) LOG("[fp] held item (%u vertices): a draw with %d attributes while the item is held and was not placed in the last 3 presents: taken for a depth copy, left alone\n", d->count, d->n); }
            return (e && e->held && e->placed + 3 >= nowp) ? 2 : 0;
        }
        if (own_near(d) || coop_pose_link_kind(d->count, false) >= 0) return 0;
        M = (const float *)(uintptr_t)slots[6] + bs->ids[0] * 12;
    } else {
        if (!slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX) return 0;
        if (d->n < 3 && slots[1] < 400) return (e && e->held && e->placed + 3 >= nowp) ? 2 : 0;   // (the depth pre-pass copy; a colour draw with small constants, a blade's plain material, is a model like any other)
        M = (const float *)(uintptr_t)slots[0] + 16;
        if (g_hi_log > 1 && held_len2(M) < 150.0f * 150.0f) {   // (LARECOMP_SSHD_FP_HELD_LOG=2: every distinct rigid draw near the eye and why it is or is not a candidate, once)
            static uint64_t seen[96]; static int ns;
            uint64_t key = vb ^ (uint64_t)d->count << 40;
            bool have = false;
            for (int i = 0; i < ns; i++) have |= seen[i] == key;
            if (!have && ns < 96) {
                seen[ns++] = key;
                float q[2] = {-1, -1};
                for (int sd = 0; sd < 2; sd++) if (g_hgame_frame[sd] + 1 >= nowp && g_hgame_frame[sd]) { float dx = M[3] - g_hgame[sd][3], dy = M[7] - g_hgame[sd][7], dz = M[11] - g_hgame[sd][11]; q[sd] = sqrtf(dx * dx + dy * dy + dz * dz); }
                const float *u = (const float *)(uintptr_t)slots[0];
                LOG("[fp] held items: rigid %u (vb %llx, buffer 0 %llu B) %.0f from the eye: his memory %d, his part %d, projection row %.2f %.2f %.2f %.2f, from the game hands L %.0f R %.0f (hand blocks of presents %llu %llu, now %llu)\n", d->count, (unsigned long long)vb, (unsigned long long)slots[1],
                    (double)sqrtf(held_len2(M)), own_near(d), coop_pose_link_kind(d->count, true), (double)u[12], (double)u[13], (double)u[14], (double)u[15], (double)q[0], (double)q[1], (unsigned long long)g_hgame_frame[0], (unsigned long long)g_hgame_frame[1], (unsigned long long)nowp);
            }
        }
        if (own_near(d) || coop_pose_link_kind(d->count, true) >= 0 || !hi_persp(slots)) return 0;
    }
    int kn0 = hi_known(d->count, sk), kside = -1;
    if (kn0 >= 0) {   // a measured item: which game hand (the table's, or for one-in-each-hand the nearer), and is it in that hand's neighbourhood at all (another model of the world may have the same vertex count)
        float q[2] = {1e12f, 1e12f};
        for (int sd = 0; sd < 2; sd++) if (g_hgame_frame[sd] + 1 >= nowp && g_hgame_frame[sd]) { float dx = M[3] - g_hgame[sd][3], dy = M[7] - g_hgame[sd][7], dz = M[11] - g_hgame[sd][11]; q[sd] = dx * dx + dy * dy + dz * dz; }
        kside = HI_KNOWN[kn0].side < 2 ? HI_KNOWN[kn0].side : q[1] <= q[0] ? 1 : 0;
        if (sk && g_hi_log > 1 && HI_KNOWN[kn0].side == 2 && q[0] < 1e11f && q[1] < 1e11f) {   // (LARECOMP_SSHD_FP_HELD_LOG=2, research: the two-hand model's bones against both game hands, three times)
            static int said; static uint64_t lastp;
            if ((said < 3 && nowp > lastp + 120) || (nowp == lastp && said < 40)) {   // (every such draw of that present)
                said += nowp != lastp, lastp = nowp;
                const float *P = (const float *)(uintptr_t)slots[6];
                const BoneSet *bs = bones_of(d, 0);
                LOG("[fp] held items: the %s's palette (present %llu, %d attributes, target %u wide), %llu bones (this draw uses %d of them); bone: distance from the LEFT / RIGHT game hand\n", HI_KNOWN[kn0].name, (unsigned long long)nowp, d->n, rt_w, (unsigned long long)(slots[7] / 48), bs && bs->valid ? bs->n : -1);
                for (uint64_t bn = 0; bn < slots[7] / 48 && bn < 64; bn++) {
                    const float *B = P + bn * 12; float dd[2];
                    for (int sd = 0; sd < 2; sd++) { float dx = B[3] - g_hgame[sd][3], dy = B[7] - g_hgame[sd][7], dz = B[11] - g_hgame[sd][11]; dd[sd] = sqrtf(dx * dx + dy * dy + dz * dz); }
                    bool used = false;
                    if (bs && bs->valid) for (int k = 0; k < bs->n; k++) used |= bs->ids[k] == bn;
                    LOG("[fp]   bone %2llu%s: L %.0f R %.0f | at %.0f %.0f %.0f in the view, scale %.2f | game hands L %.0f %.0f %.0f R %.0f %.0f %.0f\n", (unsigned long long)bn, used ? " (used)" : "", (double)dd[0], (double)dd[1],
                        (double)B[3], (double)B[7], (double)B[11], (double)sqrtf(B[0] * B[0] + B[4] * B[4] + B[8] * B[8]), (double)g_hgame[0][3], (double)g_hgame[0][7], (double)g_hgame[0][11], (double)g_hgame[1][3], (double)g_hgame[1][7], (double)g_hgame[1][11]);
                }
            }
        }
        if (q[kside] > 120.0f * 120.0f) return 0;   // (not at that hand: put away, on its way, or another model with the same vertex count: the other rules decide, never hidden here)
        e = hi_find_side(vb, d->count, kside);
    }
    if (!e) {
        int kn = kn0;
        int side = -1; float best = HI_REACH * HI_REACH;
        for (int s = 0; s < 2; s++) {
            if (g_hgame_frame[s] + 1 < nowp || !g_hgame_frame[s]) continue;   // (this present's hand, or the last one's when the item is drawn first: a candidate only)
            float dx = M[3] - g_hgame[s][3], dy = M[7] - g_hgame[s][7], dz = M[11] - g_hgame[s][11], q = dx * dx + dy * dy + dz * dz;
            if (q < best) best = q, side = s;
        }
        if (kn >= 0) side = kside;
        if (side < 0) return 0;
        int k = -1;
        for (int i = 0; i < HI_MAX; i++) if (!g_hi[i].vb) { k = i; break; }
        if (k < 0) { for (int i = 0; i < HI_MAX; i++) if (!g_hi[i].held && (k < 0 || g_hi[i].seen < g_hi[k].seen)) k = i; }
        if (k < 0) return 0;
        e = &g_hi[k];
        memset(e, 0, sizeof *e);
        e->vb = vb, e->count = d->count, e->side = side, e->born = nowp, e->skin = sk, e->known = kn;
        if (g_hi_log) { static int said; if (said++ < 200) LOG("[fp] held items: candidate %u %s (vertex buffer %llx, buffer 0 %llu bytes) %.0f units from his %s game hand\n", d->count, sk ? "vertices, skinned" : d->indexed ? "indices" : "vertices", (unsigned long long)vb, (unsigned long long)slots[1], (double)sqrtf(best), side ? "right" : "left"); }
    }
    e->seen = nowp;
    if (!e->held && e->known < 0 && nowp > e->born + 90) {   // (never steady to that hand in 90 presents: perhaps it is fixed to the other one)
        int o = 1 - e->side;
        if (g_hgame_frame[o] + 1 >= nowp) { float dx = M[3] - g_hgame[o][3], dy = M[7] - g_hgame[o][7], dz = M[11] - g_hgame[o][11]; if (dx * dx + dy * dy + dz * dz < HI_REACH * HI_REACH) e->side = o, e->steady = 0, e->rel_frame = 0; }
        e->born = nowp;
    }
    memcpy(e->blk, M, 48), e->blk_frame = nowp;
    hi_measure(e, nowp);   // (when the hand was drawn first; else the hand's draw measures)
    if (!e->vb || !e->held) return 0;   // (a candidate, or let go just now: the other rules decide, as before)
    float MV[12], nw[12], A[12];
    if (!xr_fp_hand_view(e->side, MV)) { if (g_hi_log) { static int said; if (said++ < 3) LOG("[fp] held item (%u vertices): no pose of the %s controller: not drawn\n", e->count, e->side ? "right" : "left"); } return 2; }   // (no controller to hold it)
    hi_dump(e, slots, d, nowp);
    item_axis_note(e->side, e->count, nowp);
    if (sk) {   // every bone through A = MVctl x rel x M^-1 (the stand-in bone lands at the controller's hand times its offset, the others keep their place relative to it)
        float mi[12], t[12];
        const float *P = (const float *)(uintptr_t)slots[6];
        uint64_t psz = slots[7];
        if (a34_inv(M, mi)) a34_mul(MV, e->rel, t), item_axis_apply(e->side, nowp, t), a34_mul(t, mi, A);
        else {   // (its stand-in bone has no inverse, a bone scaled flat: then through the hand itself, A = MVctl x H^-1, of this present or the last one)
            bool ok = hi_A(e->side, nowp, A);
            if (!ok && g_hi_A_frame[e->side] && g_hi_A_frame[e->side] + 2 >= nowp) memcpy(A, g_hi_A[e->side], 48), ok = true;
            if (g_hi_log) { static int said; if (said++ < 3) LOG("[fp] held item (%u vertices): its stand-in bone cannot be inverted (rows %.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f): %s\n", e->count, (double)M[0], (double)M[1], (double)M[2], (double)M[4], (double)M[5], (double)M[6], (double)M[8], (double)M[9], (double)M[10], ok ? "placed through the hand's own transform" : "left at the game's place"); }
            if (!ok) return 0;
        }
        uint8_t *dst = g_pal_ring[g_pal_next++ % PAL_RING];
        float *Q = (float *)dst;
        // (Tried: each bone of the Clawshots' model with the game hand it is nearer to. On the 3S both fists were then EMPTY, where the whole-model
        //  step at least showed the right claw: taken out again; the second claw is still open.)
        for (uint64_t b = 0; b < psz / 48; b++) a34_mul(A, P + b * 12, Q + b * 12);
        if (e->count == XR_SLING_VERTS && psz / 48 == XR_SLING_BONES) sling_apply(Q, nowp);
        remember_slot(&slots[6]);
        slots[6] = (uint64_t)(uintptr_t)dst;
        g_hi_stat[3]++;
        e->placed = nowp;
        return 1;
    }
    if (hi_on_forearm(e, nowp, A) || hi_A(e->side, nowp, A)) a34_mul(A, M, nw), g_hi_stat[0]++;
    else a34_mul(MV, e->rel, nw), item_axis_apply(e->side, nowp, nw), g_hi_stat[1]++;
    hi_put(slots, nw);
    e->placed = nowp;
    return 1;
}

// ---- is this draw Link's? A vertex count says which PART it could be, never whose it is: map geometry shares the counts, and a draw that is not skinned still sees the last
// skinned draw's palette bound in slot 3, so a distance test on that palette took a house's front wall off Skyloft. A draw is his only when it is provably so:
//   * skinned (attribute 0 is a u32 bone index, format 0xb: then slot 3 IS its own palette) with its first palette bone within 90 units of the eye (measured standing: 3..63;
//     a Sparring Hall log 110-200 units ahead must be drawn). LARECOMP_SSHD_FP_OWN_R changes the radius. Such a draw's vertex buffer is remembered;
//   * or its vertex buffer lies within 1 MB of one of those (his model memory), for his rigid pieces (hands, eyes, buckle).
static struct { uint64_t vb, last; } g_own[32];
static bool own_near(const XrBodyDraw *d) {
    if (!d->n) return false;
    uint64_t vb = d->a[0].base, now = renderer_present_count();
    for (int i = 0; i < 32; i++)
        if (g_own[i].vb && now <= g_own[i].last + 600 && vb + 0x100000ull >= g_own[i].vb && vb <= g_own[i].vb + 0x100000ull) return true;
    return false;
}
static bool skinned(const XrBodyDraw *d) { return !d->indexed && d->n >= 2 && d->a[0].loc == 0 && d->a[0].fmt == 0x0b; }
static bool own_skinned(const uint64_t *slots, const XrBodyDraw *d) {
    static float own_r = -1.0f;
    if (own_r < 0) { const char *e = getenv("LARECOMP_SSHD_FP_OWN_R"); own_r = e ? (float)atof(e) : 90.0f; }
    uint32_t act = xr_fp_action();   // (knocked down the eye stays up while he lies and tumbles: all of him is his, further off)
    if (!skinned(d) || !slots[6] || slots[7] < 48 || !(link_dist((const float *)(uintptr_t)slots[6], NULL) < (act == 0x36 || act == 0x37 ? fmaxf(own_r, 250.0f) : own_r))) return false;
    uint64_t now = renderer_present_count();
    {   // A skinned model that is NOT his: the things he holds (the Slingshot with its band, the net's bag) are skinned too and are near the eye when he holds them up, but their
        // vertex data lies with the item's archive, tens of MB from his body's. His body = the parts known by their vertex counts (coop_pose_link_kind) and what lies within 4 MB of one.
        static uint64_t core[8]; static int ncore;
        uint64_t vb = d->a[0].base;
        if (coop_pose_link_kind(d->count, false) >= 0) {
            bool have = false;
            for (int i = 0; i < ncore; i++) have |= vb + 0x400000ull >= core[i] && vb <= core[i] + 0x400000ull;
            if (!have && ncore < 8) core[ncore++] = vb;
        } else if (ncore) {
            bool nearc = false;
            for (int i = 0; i < ncore; i++) nearc |= vb + 0x400000ull >= core[i] && vb <= core[i] + 0x400000ull;
            if (!nearc) return false;
        }
    }
    int k = 0;
    for (int i = 0; i < 32; i++) {
        if (g_own[i].vb == d->a[0].base) { k = i; break; }
        if (g_own[i].last < g_own[k].last) k = i;
    }
    g_own[k].vb = d->a[0].base, g_own[k].last = now;
    {   const float *m = (const float *)(uintptr_t)slots[6];   // (his chest bone, view space: what he wears on it)
        g_chest[0] = m[3], g_chest[1] = m[7], g_chest[2] = m[11], g_chest_frame = now; }
    return true;
}
// A skinned draw of Link that nobody here sees: the player who is Zelda (coop/zelda_skin.c) takes her own Link's draws before the rules above run. His model memory and his
// chest bone are learned from them all the same: the hand draws are told by that memory (hide_rules), and without it none was placed, so her sword, hilt and blade, her shield and
// her items stayed at the game's place ("placed at a controller 0 ... inside it 0" in the guest's log, a big hilt floating beside her hand).
void xr_body_note_skipped(const uint64_t *slots, const XrBodyDraw *d, unsigned rt_w) {
    if (rt_w >= 1000 && xr_fp_hide_head()) (void)own_skinned(slots, d);
}
// a rigid piece of his: its own model-view (buffer 0, float 16) near the eye AND its vertex buffer in his model memory
static bool own_rigid(const uint64_t *slots, const XrBodyDraw *d, float maxd) {
    return !d->indexed && !skinned(d) && slots[0] && slots[1] >= 28 * 4 && own_near(d) && link_dist((const float *)(uintptr_t)slots[0] + 16, NULL) < maxd;
}

// Head, hair, hat and the back of the tunic by vertex count (coop_pose_link_kind's table): face 2172 / 240 / 174, hair 1476 / 1050, hat 735, tabard 684, tunic 606 / 1860, and his
// eyes (rigid, 42 vertices, above his shoulders). The zone rule in xr_body_hide_draw still runs; this catches what it misses while he walks (seen in the headset: head and back in view).
static bool head_back_hide(const uint64_t *slots, const XrBodyDraw *d, const float lp[3]) {
    uint32_t n = d->count;
    bool head = n == 2172 || n == 240 || n == 174 || n == 1476 || n == 1050 || n == 735, back = n == 684 || n == 606 || n == 1860;
    if (xr_fp_running()) back = back || n == 2664 || n == 948 || n == 2310 || n == 996 || n == 168 || n == 348;   // (legs, lower tunic, belt pouches while he runs)
    if (head || back) return own_skinned(slots, d);
    if (xr_fp_running() && (n == 216 || n == 12)) return own_rigid(slots, d, 160.0f);   // (the buckle and the rigid shirt piece)
    if (n == 42) return own_rigid(slots, d, 90.0f);   // (his eyes)
    (void)lp;
    return false;
}

static bool arm_part_hide(const uint64_t *slots, const XrBodyDraw *d, const float lp[3]) {
    uint32_t n = d->count;
    // (the sleeves are NOT a rigid fmt-0xb mesh like his face and hair: no 1662-vertex draw came through the fmt gate, so only the vertex count and the palette decide)
    // His starting outfit's SHIRT (3162 vertices) holds the torso AND both sleeves in one mesh whose bone ids are spread over most of the scene's 359-bone palette (runs on
    // the Quest: 240+ distinct ids, most of them other models' bones), so a per-bone arm mask cannot tell the sleeves from the torso. First person therefore does not draw the shirt
    // (LARECOMP_SSHD_FP_TORSO=show keeps it, with its sleeves): looking down shows his belt, tabard, legs and boots, no arms.
    static int torso = -1;
    if (torso < 0) { const char *e = getenv("LARECOMP_SSHD_FP_TORSO"); torso = !(e && !strcmp(e, "show")); }
    (void)lp;
    if (torso && n == 3162) return own_skinned(slots, d);
    if (n == 1662) return own_skinned(slots, d);
    if (n == 744 || n == 750) {
        if (xr_fp_hands_follow() && !g_hand_hide_override) return false;   // (placed at the controller by hand_place instead; hidden when no pose is there)
        return own_rigid(slots, d, 300.0f);
    }
    return false;
}

// His hand draws: 744 open / 750 gripping, or (another outfit) a rigid fmt-0x22 piece of 600..800 vertices whose vertex buffer lies in his model's memory range.
static bool is_hand_draw(const XrBodyDraw *d) {
    if (d->count == 744 || d->count == 750) return true;
    return d->n && d->a[0].fmt == 0x22 && d->count >= 600 && d->count <= 800 && own_near(d);
}

// LARECOMP_SSHD_FP_PIECE_LOG=1 (research; a number above 1 = every that many presents instead of 60): four times in 240 presents, every rigid model within 150 units of a game hand: its place in that hand's frame (which pieces a sword has, which stay on his back)
static void piece_log(const XrBodyDraw *d, const float *M) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_PIECE_LOG"); on = e ? atoi(e) : 0; }
    uint64_t now = renderer_present_count();
    if (!on || now % (on > 1 ? on : 60) || !d->n || d->n < 3 || d->a[0].fmt != 0x22 || d->count < 24 || is_hand_draw(d)) return;
    static uint64_t at, vb[64]; static int n;
    if (at != now) at = now, n = 0;
    for (int i = 0; i < n; i++) if (vb[i] == (d->a[0].base ^ (uint64_t)d->count << 40)) return;
    float rel[2][12], hi[12]; bool ok[2] = {false, false};
    for (int s = 0; s < 2; s++) if (g_hgame_frame[s] + 1 >= now && a34_inv(g_hgame[s], hi)) a34_mul(hi, M, rel[s]), ok[s] = held_len2(rel[s]) < 150.0f * 150.0f;
    if ((!ok[0] && !ok[1]) || n >= 64) return;
    vb[n++] = d->a[0].base ^ (uint64_t)d->count << 40;
    LOG("[piece] p %llu out %d %u vb %llx R %.1f %.1f %.1f L %.1f %.1f %.1f\n", (unsigned long long)now, sshd_sword_drawn(), d->count, (unsigned long long)d->a[0].base,
        ok[1] ? (double)rel[1][3] : 999.0, ok[1] ? (double)rel[1][7] : 999.0, ok[1] ? (double)rel[1][11] : 999.0, ok[0] ? (double)rel[0][3] : 999.0, ok[0] ? (double)rel[0][7] : 999.0, ok[0] ? (double)rel[0][11] : 999.0);
}
// ---- what he wears for the sword and shield is never in the picture while the sword is out. The general held rules below took it along: the True Master Sword (408 + 1128) is in
// no table, so "every rigid piece of the held model's memory within 120 units of the game's hand" gave its scabbard (1932) the hand's transform whenever a swing brought the hand
// to his back, decided anew each present (else the scabbard flies around). Vertex counts measured once per sword (LARECOMP_SSHD_FP_PIECE_LOG=1).
// The numbers are read from the models themselves (ObjectPack > PLCompItem.arc, EquipSword* / EquipShield*: triangles of each part x 3); those of the True Master, Goddess and Long /
// White swords and the Sacred and Wooden shields were also seen in game draws. Swords A practice, B Goddess, C Long, D White (the same meshes as C), E Master, Master = True Master.
// A sword file holds two models: its scabbard, then the blade's parts (only the large one is listed: the small ones share their counts with his belt pouches).
static const uint32_t GEAR_SCABBARD[] = {882, 1140, 1458, 1932};                 // never in a hand
static const uint32_t GEAR_SHIELD[] = {2352, 3702, 2550, 210, 1704, 144};        // Wooden, Iron, Sacred (+ strap), Hylian (+ second part): shown only in his left hand
static const uint32_t GEAR_BLADE[] = {630, 1056, 1278, 972, 408, 1128};          // the drawn sword itself: in his right hand = the sword is out, whatever the stance probe says
static uint64_t g_gear_sword_at;
static uint32_t g_inhand_seen[2], g_inhand_placed[2];   // (the proof, side 0 shield, 1 blade)
static uint32_t g_gear_seen_drawn;   // the proof: draws of worn gear that stayed in the picture while the sword was out (must be 0)
#define GEAR_IN(t, n) gear_in(t, (int)(sizeof t / sizeof t[0]), n)
static bool gear_in(const uint32_t *t, int n, uint32_t count) { for (int i = 0; i < n; i++) if (t[i] == count) return true; return false; }
static float gear_from_hand(int side, const float *M, uint64_t now) {   // how far M's origin lies from that game hand (1e9: no hand block)
    if (!g_hgame_frame[side] || g_hgame_frame[side] + 1 < now) return 1e9f;
    float dx = M[3] - g_hgame[side][3], dy = M[7] - g_hgame[side][7], dz = M[11] - g_hgame[side][11];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
// 0: not worn gear (all rules as before); 1: hide it; 2: worn, sword put away: the held rules must not touch it (his body's rules decide)
// 210 and 144 are only the SECOND parts of the Sacred (2550) and Hylian (1704) shields, and other things have those counts: a link of the Clawshots' chain has 144
// vertices, and every link within 160 units of him was hidden as "gear" (boot c7; with the left claw a link would have been put into his left hand). They count as
// a shield part only when their main part was drawn in this present or the last two with its origin within 25 units of theirs (measured: the Sacred's two parts
// share one origin, 0 units apart). One test for the gear rule, the in-hand rule and the proof counters.
static struct { uint64_t at; float o[3]; } g_shield_main[2];   // 0: the Sacred's main part, 1: the Hylian's
static void shield_main_note(const uint64_t *slots, const XrBodyDraw *d, uint64_t now) {
    int i = d->count == 2550 ? 0 : d->count == 1704 ? 1 : -1;
    if (i < 0 || d->n < 3 || skinned(d) || !slots[0] || slots[1] < 400) return;   // (not its depth pre-pass copy: another view space)
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    g_shield_main[i].at = now, g_shield_main[i].o[0] = M[3], g_shield_main[i].o[1] = M[7], g_shield_main[i].o[2] = M[11];
}
static bool shield_part_ok(uint32_t count, const float *M, uint64_t now) {
    int i = count == 210 ? 0 : count == 144 ? 1 : -1;
    if (i < 0) return true;   // (a main part, or the Wooden / Iron shield: the count is enough)
    if (!g_shield_main[i].at || g_shield_main[i].at + 2 < now) return false;
    float dx = M[3] - g_shield_main[i].o[0], dy = M[7] - g_shield_main[i].o[1], dz = M[11] - g_shield_main[i].o[2];
    return dx * dx + dy * dy + dz * dz <= 25.0f * 25.0f;
}
static bool on_back(uint64_t vb, uint32_t count, const float *M, uint64_t now);
static int gear_rule(const uint64_t *slots, const XrBodyDraw *d) {
    static int on = -1;   // LARECOMP_SSHD_FP_GEAR=0: as before this rule (research)
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_GEAR"); on = !(e && atoi(e) == 0); }
    if (!on) return 0;
    static struct { uint64_t vb, f; uint32_t count; int r; } last[8];   // (the depth pre-pass copy has its matrix in another view space: it goes the way its colour draw went)
    uint64_t now = renderer_present_count();
    shield_main_note(slots, d, now);
    bool shield = GEAR_IN(GEAR_SHIELD, d->count), scab = GEAR_IN(GEAR_SCABBARD, d->count), blade = GEAR_IN(GEAR_BLADE, d->count);
    if ((!shield && !scab && !blade) || !d->n || skinned(d)) return 0;
    if (d->n < 3 && slots[1] < 400) {
        for (int i = 0; i < 8; i++) if (last[i].vb == d->a[0].base && last[i].count == d->count && last[i].f + 3 >= now) return last[i].r;
        return 0;
    }
    if (!slots[0] || slots[1] < 28 * 4) return 0;
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    if (held_len2(M) > 160.0f * 160.0f) return 0;   // (not on him)
    if (shield && !shield_part_ok(d->count, M, now)) { shield = false; if (!scab && !blade) return 0; }   // (a 210 / 144 model without its shield: something else)
    if (blade) { if (gear_from_hand(1, M, now) < 25.0f && !on_back(d->a[0].base, d->count, M, now)) g_gear_sword_at = now; return 0; }
    bool out = sshd_sword_drawn() == 1 || (g_gear_sword_at && now <= g_gear_sword_at + 30);
    int r = shield && gear_from_hand(0, M, now) <= 30.0f ? 0 : out ? 1 : 2;
    int k = 0;
    for (int i = 0; i < 8; i++) { if (last[i].vb == d->a[0].base && last[i].count == d->count) { k = i; break; } if (last[i].f < last[k].f) k = i; }
    last[k].vb = d->a[0].base, last[k].count = d->count, last[k].f = now, last[k].r = r;
    return r;
}

// ---- the sword's and the shield's parts that the count table does not know go straight to the controller, from the first draw in which the game's hand has the grip. The general held
// rule below waits until a thing has been steady in a hand, and loses it again in a swing: the True Master's blade then stood at the game's place beside an empty fist (B400,
// A blade part within 25 units of his right game hand, or a shield part within 25 of the left, is in that hand: drawn at (controller hand) x (its place in the game hand).
// Drawn before the hand in a present, it keeps the place it had in the present before.
static const uint32_t HAND_BLADE[] = {408, 1128, 1278, 336, 972, 348};     // (True Master, Long / White, Master; Goddess and practice are in the count table)
static const uint32_t HAND_SHIELD[] = {2550, 210, 3702, 1704, 144};        // (Sacred, Iron, Hylian; Wooden is in the count table)
// (early, o: the present and origin of a draw made before the hand; m, seen: its last view matrix; home: its place in the sheathed scabbard's frame, of scabbard home_vb)
static struct { uint64_t vb, at, early, seen, home_vb; uint32_t count; int side; float rel[12], o[3], m[12], home[12]; bool has_home; } g_inhand[12];
// ---- On his back or in his hand: the sheathed blade and shield are fixed to the scabbard (the same bone of his back); a hand that only passes them (an item coming out or
// being put away reaches over his shoulder) must not take them. While the game's hand is away from a part (over 40 units: standing, the left hand is about 50 from the
// shield on his back and the right about 70 from the sheathed blade, PC logs), its place in the scabbard's frame is remembered;
// a part still at that place is on his back, whatever hand is near. A part the hand has taken has left that place in the same present: a draw of the sword waits for nothing.
static struct { uint64_t vb, at; float m[12]; } g_scab;
static void back_learn(int k, uint64_t now) {
    float inv[12];
    if (g_inhand[k].seen != now || g_scab.at != now || !g_hgame_frame[g_inhand[k].side] || g_hgame_frame[g_inhand[k].side] + 1 < now) return;
    if (!(gear_from_hand(g_inhand[k].side, g_inhand[k].m, now) > 40.0f) || !a34_inv(g_scab.m, inv)) return;
    float cur[12];
    a34_mul(inv, g_inhand[k].m, cur);
    static int on = -1;   // LARECOMP_SSHD_FP_BACK_LOG=1: how rigid the parts on his back are with the scabbard (the largest drift from present to present and ever)
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_BACK_LOG"); on = e && atoi(e); }
    if (on && g_inhand[k].has_home && g_inhand[k].home_vb == g_scab.vb) {
        static float most_at[12], most_turn[12]; static uint32_t seen[12];
        float at = 0, turn = 0;
        for (int i = 0; i < 12; i++) { float e = cur[i] - g_inhand[k].home[i]; if (i % 4 == 3) at += e * e; else turn += e * e; }
        bool more = sqrtf(at) > most_at[k] + 0.5f || sqrtf(turn) > most_turn[k] + 0.05f;
        if (more) most_at[k] = fmaxf(most_at[k], sqrtf(at)), most_turn[k] = fmaxf(most_turn[k], sqrtf(turn));
        if (more || seen[k]++ % 300 == 0) LOG("[back] p %llu part %u against scabbard %llx: now %.2f units %.3f turn, largest %.2f units %.3f turn\n", (unsigned long long)now, g_inhand[k].count, (unsigned long long)g_scab.vb, (double)sqrtf(at), (double)sqrtf(turn), (double)most_at[k], (double)most_turn[k]);
    }
    memcpy(g_inhand[k].home, cur, 48), g_inhand[k].has_home = true, g_inhand[k].home_vb = g_scab.vb;
}
static bool on_back(uint64_t vb, uint32_t count, const float *M, uint64_t now) {
    for (int k = 0; k < 12; k++) {
        float inv[12], cur[12], at = 0, turn = 0;
        if (g_inhand[k].vb != vb || g_inhand[k].count != count || !g_inhand[k].has_home) continue;
        if (g_inhand[k].home_vb != g_scab.vb || !g_scab.at || g_scab.at + 2 < now || !a34_inv(g_scab.m, inv)) return false;
        a34_mul(inv, M, cur);
        for (int i = 0; i < 12; i++) { float e = cur[i] - g_inhand[k].home[i]; if (i % 4 == 3) at += e * e; else turn += e * e; }
        // (the scabbard of this present: 5 units and 15 degrees; drawn after the part, its matrix is the last present's and the view has moved: 12 units and 25 degrees)
        return g_scab.at == now ? at < 25.0f && turn < 0.14f : at < 144.0f && turn < 0.38f;
    }
    return false;
}
static void back_note(const uint64_t *slots, const XrBodyDraw *d, uint64_t now) {
    if (!GEAR_IN(GEAR_SCABBARD, d->count) || d->n < 3 || skinned(d) || !slots[0] || slots[1] < 400) return;
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    if (held_len2(M) > 160.0f * 160.0f || (g_scab.at + 2 >= now && g_scab.at && g_scab.vb != d->a[0].base)) return;
    g_scab.vb = d->a[0].base, g_scab.at = now, memcpy(g_scab.m, M, 48);
    for (int k = 0; k < 12; k++) if (g_inhand[k].vb) back_learn(k, now);
}
// 0: not in a hand (the other rules decide); 1: placed at the controller; 2: do not draw it (its depth pre-pass copy, or no controller)
static int inhand_rule(uint64_t *slots, const XrBodyDraw *d) {
    uint64_t now = renderer_present_count();
    if (d->count == 768 && slots[0] && slots[1] >= 28 * 4 && gear_from_hand(1, (const float *)(uintptr_t)slots[0] + 16, now) < 25.0f) g_beetle_at = now;
    shield_main_note(slots, d, now);
    static uint64_t claws_at;   // (the Clawshots' model is drawn: one in each hand, also while they are being taken out and are not yet "held")
    if (d->count == 2010 && d->n && skinned(d)) claws_at = now;
    back_note(slots, d, now);
    int side = GEAR_IN(HAND_BLADE, d->count) ? 1 : GEAR_IN(HAND_SHIELD, d->count) ? 0 : -1;
    if (side < 0 || !d->n || skinned(d)) return 0;
    if (claws_at && now <= claws_at + 30) return 0;   // (both hands are the Clawshots': neither the sword nor the shield is in a hand)
    if (side && g_beetle_at && now <= g_beetle_at + 30) return 0;
    // A hand that holds an item (a Clawshot, the Bow ...: an entry of the held-item table drawn at that controller in the last 3 presents) does not hold the sword
    // or the shield as well. Without this the sheathed blade on his back was put into the right controller whenever the game's right hand came within 25 units of
    // it with the Clawshots out, aiming up or in the shot's recoil (Quest 3: a dark two-part body hanging from the fist; the log's "blade part draws
    // ... at the controller 92" with no sword drawn).
    for (int i = 0; i < HI_MAX; i++) if (g_hi[i].vb && g_hi[i].held && g_hi[i].side == side && g_hi[i].seen + 3 >= now && g_hi[i].count != d->count) return 0;
    if ((d->count == 336 || d->count == 348) && !(sshd_sword_drawn() == 1 || (g_gear_sword_at && now <= g_gear_sword_at + 3))) return 0;   // (his belt pouches have these counts)
    int k = -1;
    for (int i = 0; i < 12; i++) if (g_inhand[i].vb == d->a[0].base && g_inhand[i].count == d->count) k = i;
    if (d->n < 3 && slots[1] < 400) return k >= 0 && g_inhand[k].at && g_inhand[k].at + 3 >= now ? 2 : 0;
    if (!slots[0] || slots[1] < 28 * 4 || slots[1] > HB_MAX || !hi_persp(slots)) return 0;
    if (side == 0 && !shield_part_ok(d->count, (const float *)(uintptr_t)slots[0] + 16, now)) return 0;   // (a 210 / 144 model without its shield)
    if (k < 0) { k = 0; for (int i = 1; i < 12; i++) if (g_inhand[i].seen < g_inhand[k].seen) k = i; g_inhand[k].vb = d->a[0].base, g_inhand[k].count = d->count, g_inhand[k].at = 0, g_inhand[k].has_home = false; }
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    g_inhand[k].side = side, g_inhand[k].seen = now, memcpy(g_inhand[k].m, M, 48);
    back_learn(k, now);
    if (on_back(d->a[0].base, d->count, M, now)) { g_inhand[k].at = 0; return 0; }
    float hi[12], MV[12], nw[12];
    bool fresh = g_hgame_frame[side] == now, had = g_inhand[k].at && g_inhand[k].at + 2 >= now;
    if (fresh || (!had && g_hgame_frame[side] && g_hgame_frame[side] + 1 == now)) {
        if (!(gear_from_hand(side, M, now) < 25.0f) || !a34_inv(g_hgame[side], hi)) { g_inhand[k].at = 0; return 0; }
        a34_mul(hi, M, g_inhand[k].rel);
    } else if (!had) return 0;
    else g_inhand[k].early = now, g_inhand[k].side = side, g_inhand[k].o[0] = M[3], g_inhand[k].o[1] = M[7], g_inhand[k].o[2] = M[11];
    g_inhand[k].at = now;
    if (side) g_gear_sword_at = now;
    if (!xr_fp_hand_view(side, MV)) return 2;
    a34_mul(MV, g_inhand[k].rel, nw);
    hi_put(slots, nw);
    return 1;
}

// The hand's block of this present has arrived: a part drawn BEFORE it is checked against it now. Without this a part always drawn first is never checked again and stays in
// the fist after the game has put it away (measured on the PC: the shield 50 units from the left game hand, still drawn at the controller for 17 presents).
static void inhand_hand(int side, uint64_t now) {
    for (int i = 0; i < 12; i++)
        if (g_inhand[i].at && g_inhand[i].early == now && g_inhand[i].side == side) {
            float dx = g_inhand[i].o[0] - g_hgame[side][3], dy = g_inhand[i].o[1] - g_hgame[side][7], dz = g_inhand[i].o[2] - g_hgame[side][11];
            if (dx * dx + dy * dy + dz * dz >= 25.0f * 25.0f) g_inhand[i].at = 0;
        }
}

static bool hide_rules(const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h, const XrBodyDraw *d);
static void near_every(const uint64_t *slots, uint64_t fs_hash, unsigned rt_w, const XrBodyDraw *d);
// LARECOMP_SSHD_FP_HIDE_LOG=1 (research): every distinct draw first person does not draw, once: program, vertex count, format, its vertex buffer and his model memory
// LARECOMP_SSHD_FP_DRAW_SHOTS=<folder, existing> (test): window pictures tied to the sword's state, not to present numbers: 5, 20 and 60 presents after it is drawn, 10 after it is put away
static void draw_shots(void) {
    static const char *dir; static int on = -1, was = -1, draws, sheathes, out_shot;
    static uint64_t last, drawn_at, away_at;
    if (on < 0) { dir = getenv("LARECOMP_SSHD_FP_DRAW_SHOTS"); on = dir && *dir; }
    if (!on) return;
    uint64_t now = renderer_present_count();
    if (now == last) return;
    last = now;
    int st = sshd_sword_drawn();
    if (st == 1 && was == 0) draws++, drawn_at = now, away_at = 0, out_shot = 0, LOG("[fp] sword drawn, number %d, present %llu\n", draws, (unsigned long long)now);
    if (st == 0 && was == 1) sheathes++, away_at = now, drawn_at = 0, LOG("[fp] sword put away, number %d, present %llu\n", sheathes, (unsigned long long)now);
    if (st >= 0) was = st;
    static const int after[3] = {5, 20, 60};
    char tag[32] = "";
    if (drawn_at && out_shot < 3 && now >= drawn_at + (uint64_t)after[out_shot]) snprintf(tag, sizeof tag, "draw%d_p%02d", draws, after[out_shot]), out_shot++;
    if (away_at && now >= away_at + 10) snprintf(tag, sizeof tag, "away%d", sheathes), away_at = 0;
    {   // a carried thing thrown or put down: 2, 5, 10 and 20 presents after its last present in the hand
        static uint64_t of; static int k;
        static const int thr[4] = {2, 5, 10, 20};
        if (g_carry.seen && g_carry.seen + 1 >= now) of = g_carry.seen, k = 0;
        else if (of && k < 4 && now >= of + (uint64_t)thr[k]) snprintf(tag, sizeof tag, "thrown_p%02d", thr[k]), k++;
    }
    if (tag[0]) {
        extern char g_window_shot_request[256];
        snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/%s.png", dir, tag);
        LOG("[fp] picture %s at present %llu\n", tag, (unsigned long long)now);
    }
}

// ---- The Clawshots' CHAIN. The claw model in the fist (2010 vertices) is drawn at the controller's hand by the held-item rule, but the chain to the claw that is
// away (flying, hanging in a target, coming back) is drawn at the game's place: it began at the game's hand, low in the middle of the picture (seen in a picture,
// Picture only, nothing of the game is touched. Measured on the PC (with the boots): the chain is LINKS: rigid draws of one 144-vertex buffer, 11 to
// 223 of them in a present, spread evenly from the game hand to the flying head, all with the common model program. So:
//   * a ROW: per hand, the line from the game hand to the link origin farthest from it; the origins on that line (10 units; 30 within the first 60 units, the chain
//     leaves the claw's mouth, not the hand's origin), at least 4 and a third of the model's draws of the present (other draws of the model may lie elsewhere: the
//     other claw's), the nearest no further out than 2.5 spacings + 45 units. Its farthest origin Eg is the far end = the head. A row is known from the present
//     before (the draws cannot wait for each other) and its end is moved on by its last step.
//   * every draw of that buffer within 30 units of its hand's line goes through one affine map of the view:  x' = D x - t w,  t = u.(x - P0) / L,
//     w = D Eg - Eg,  with D = our held item against the game's, P0 = the game hand, u, L = direction and length of P0 -> Eg. t = 0: with the turned claw in the
//     fist; t = 1: where the game has the head; between: evenly, on one straight line. A link beyond the known end stays where it is.
//   * D is kept with the controller's hand of the present it was worked out in and used as (hand now) x (hand then)^-1 x (item then): the links are drawn before
//     the hand, and while a claw is away nothing else asks for the item's transform (boot c5: after two presents the chain fell back to the game's place).
//   * The rule runs BEFORE the gear rule (a link's 144 vertices is also a shield part's count) and BEFORE the "away from Link" gate (xr_body_main_view_draw: of 223
//     links only the 29 nearest passed it, the rest stayed on the game's line: a bend, boot c6). A mirror floor's copy returns earlier (small_view).
//   * A new shot's links are not drawn for the two presents in which their row is learned, so the chain does not show at the game's place first and jump. Only
//     for MY shot: a row at my hand within the last second, or my claw object (Link+0x370, xr_fp_claw_view) away from both my hands. The partner's chain is never
//     hidden and never moved (its row begins at no hand of mine); with my Clawshots put away (no claw object) the rule does not run at all.
// LARECOMP_SSHD_FP_CHAIN=0: off. LARECOMP_SSHD_FP_CHAIN_LOG=1: one line per new row and per shot (presents drawn / moved / hidden / left, the largest distance of a
// link from the straight line, the rule's time per present).
typedef struct { float Eg[3], pEg[3]; uint64_t frame, pframe; } ChainEnd;
static ChainEnd g_chain[2];
static int g_chain_on = -1, g_chain_log;
static uint64_t g_chain_claw_seen, g_chain_links_seen, g_chain_mine_at, g_chain_rule_ns_max, g_chain_rule_ns_sum, g_chain_log_ns;
static struct { float D[12], MV[12]; uint64_t frame; } g_chain_D[2];   // the held item against the game's, and the controller's hand of that present
static void chain_cfg(void) { const char *e = getenv("LARECOMP_SSHD_FP_CHAIN"); g_chain_on = !e || atoi(e) != 0; e = getenv("LARECOMP_SSHD_FP_CHAIN_LOG"); g_chain_log = e ? atoi(e) : 0; }
static bool chain_claw(const XrBodyDraw *d) { return d->n && d->count == 2010 && skinned(d); }
static void chain_claw_seen(const XrBodyDraw *d) {   // (a claw model is drawn: mine or the partner's)
    if (g_chain_on < 0) chain_cfg();
    if (g_chain_on && chain_claw(d)) g_chain_claw_seen = renderer_present_count();
}
// how far a link may be off its hand's line: 30 units within the first 60 from the hand (the chain leaves the claw's mouth, not the hand's origin), falling to 10 at 180
static float chain_tol(float along) { return along < 60.0f ? 30.0f : along > 180.0f ? 10.0f : 30.0f - (along - 60.0f) / 6.0f; }
// distance of x from the segment a -> a + u L, and its t
static float chain_dist(const float x[3], const float a[3], const float u[3], float L, float *t) {
    float r[3] = {x[0] - a[0], x[1] - a[1], x[2] - a[2]}, s = r[0] * u[0] + r[1] * u[1] + r[2] * u[2];
    *t = s / L;
    float sc = s < 0 ? 0 : s > L ? L : s, q[3] = {r[0] - u[0] * sc, r[1] - u[1] * sc, r[2] - u[2] * sc};
    return sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
}
static void chain_set_end(int side, const float Eg[3], uint64_t datap) {
    ChainEnd *c = &g_chain[side];
    if (c->frame == datap) return;
    bool first = !c->frame || c->frame + 3 < datap;
    memcpy(c->pEg, c->Eg, 12), c->pframe = first ? 0 : c->frame;
    memcpy(c->Eg, Eg, 12), c->frame = datap;
}
// rows of links: per vertex buffer, this present's origins; judged when the present changes
#define CG_MAX 8
#define CG_PTS 512
static struct { uint64_t vb; uint32_t count; int n; float o[CG_PTS][3]; uint64_t side_at[2]; float gap[2], near[2]; uint8_t sideof[CG_PTS]; int sideof_n; uint64_t sideof_at; } g_cg[CG_MAX];   // gap, near: the row's spacing and its first link's distance along the line
static struct { uint64_t at; int side, n; } g_chain_newrow;   // (test shots: a row that has just begun)
static struct { uint64_t vb; uint32_t count; } g_chain_known[4];   // buffers that have been a chain of mine in this run (the link model)
static bool chain_known(const XrBodyDraw *d) { for (int i = 0; i < 4; i++) if (g_chain_known[i].vb == d->a[0].base && g_chain_known[i].count == d->count) return true; return false; }
static bool chain_known_any(void) { return g_chain_known[0].vb != 0; }   // side_at: the present in which a row of them began at that game hand
static uint64_t g_cg_frame;
static void chain_groups_close(uint64_t datap) {   // datap = the present the origins were drawn in
    uint64_t nowp = datap + 1;
    for (int g = 0; g < CG_MAX; g++) {
        if (!g_cg[g].vb) continue;
        int n = g_cg[g].n; g_cg[g].n = 0;
        if (n < 4) { if (g_cg[g].side_at[0] + 30 < nowp && g_cg[g].side_at[1] + 30 < nowp) g_cg[g].vb = 0; continue; }
        if (n >= 10 && g_cg[g].count == 144 && g_chain_claw_seen + 3 >= nowp) g_chain_links_seen = datap;   // (a row of the link model as measured, 144 vertices, while the Clawshots are out: for the test shots only)
        // Per hand: the line from the game hand to the origin farthest from it; the chain is the origins on that line (10 units, within the first 60 units of the
        // hand 30: the chain leaves the claw's mouth, not the hand's origin). Other draws of the same model may lie elsewhere (boot c12: 223 links in a present, 14
        // of them off the flying chain's line), so not all must be on it: at least 4 and at least a third of them, the nearest no further from the hand than 2.5
        // spacings + 45 units. A farthest origin that gives no such line is set aside and the next is tried (4 tries).
        struct { bool ok; int far, in; float L, near; } R[2] = {{0}, {0}};
        static uint8_t tried[CG_PTS], inl[2][CG_PTS];
        for (int side = 0; side < 2; side++) {
            if (g_hgame_frame[side] + 3 < nowp) continue;
            const float P0[3] = {g_hgame[side][3], g_hgame[side][7], g_hgame[side][11]};
            memset(tried, 0, (size_t)n);
            float bestdev = 1e30f; static uint8_t tmp[CG_PTS];   // (of the tries that give a row, the one whose links lie closest to its line: the other hand's chain also 'begins' within 30 units of this hand)
            for (int attempt = 0; attempt < 4; attempt++) {
                int far = -1; float fq = 40.0f * 40.0f;
                for (int i = 0; i < n; i++) { if (tried[i]) continue; float dx = g_cg[g].o[i][0] - P0[0], dy = g_cg[g].o[i][1] - P0[1], dz = g_cg[g].o[i][2] - P0[2], q = dx * dx + dy * dy + dz * dz; if (q > fq) fq = q, far = i; }
                if (far < 0) break;
                tried[far] = 1;
                float L = sqrtf(fq), u[3] = {(g_cg[g].o[far][0] - P0[0]) / L, (g_cg[g].o[far][1] - P0[1]) / L, (g_cg[g].o[far][2] - P0[2]) / L}, tnear = 9;
                int in = 0; float dev = 0;
                for (int i = 0; i < n; i++) { float t, dd = chain_dist(g_cg[g].o[i], P0, u, L, &t); tmp[i] = dd <= chain_tol(t * L) && t > 0 && t <= 1.001f; if (tmp[i]) { in++, dev += dd; if (t < tnear) tnear = t; } }
                if (in < 4 || in * 3 < n || tnear * L > 2.5f * L / (float)(in > 1 ? in - 1 : 1) + 45.0f) continue;
                dev /= (float)in;
                if (dev >= bestdev) continue;
                bestdev = dev, memcpy(inl[side], tmp, (size_t)n);
                R[side].ok = true, R[side].far = far, R[side].in = in, R[side].L = L, R[side].near = tnear * L;
            }
        }
        // One chain is one hand's: when both hands' lines take mostly the same links (the last links of a chain coming back pass near the other hand: boot c14, "5 of
        // 7 from the left game hand" at the end of the right claw's shot), the hand that had the row in the last presents keeps it, else the hand the row begins nearer to.
        if (R[0].ok && R[1].ok) {
            int both = 0;
            for (int i = 0; i < n; i++) both += inl[0][i] && inl[1][i];
            if (both * 2 >= (R[0].in < R[1].in ? R[0].in : R[1].in)) {
                bool had0 = g_cg[g].side_at[0] && g_cg[g].side_at[0] + 3 >= datap, had1 = g_cg[g].side_at[1] && g_cg[g].side_at[1] + 3 >= datap;
                int keep = had0 != had1 ? (had1 ? 1 : 0) : R[1].near <= R[0].near ? 1 : 0;
                R[!keep].ok = false;
            }
        }
        // Which hand each draw of this present belonged to, in the draw order (sideof): the next present's draw at the same place takes it. A link on both lines
        // (near the hands, which are under 40 units apart while he hangs from one claw and fires the other) goes with its neighbours in the draw order: a
        // chain's links are drawn one after the other.
        for (int i = 0; i < n; i++) { bool a0 = R[0].ok && inl[0][i], a1 = R[1].ok && inl[1][i]; g_cg[g].sideof[i] = a0 && !a1 ? 0 : a1 && !a0 ? 1 : a0 && a1 ? 2 : 3; }
        for (int i = 0; i < n; i++) if (g_cg[g].sideof[i] == 2)
            {   // (the nearest sure link before it and after it in the draw order; of the two the one that is nearer in space: the link before the first link of a
                // chain is the far end of the other chain)
                int lo = i - 1, hi = i + 1;
                while (lo >= 0 && g_cg[g].sideof[lo] >= 2) lo--;
                while (hi < n && g_cg[g].sideof[hi] >= 2) hi++;
                float dl = 1e30f, dh = 1e30f;
                if (lo >= 0) { float x = g_cg[g].o[lo][0] - g_cg[g].o[i][0], y = g_cg[g].o[lo][1] - g_cg[g].o[i][1], z = g_cg[g].o[lo][2] - g_cg[g].o[i][2]; dl = x * x + y * y + z * z; }
                if (hi < n) { float x = g_cg[g].o[hi][0] - g_cg[g].o[i][0], y = g_cg[g].o[hi][1] - g_cg[g].o[i][1], z = g_cg[g].o[hi][2] - g_cg[g].o[i][2]; dh = x * x + y * y + z * z; }
                if (lo >= 0 || hi < n) g_cg[g].sideof[i] = (uint8_t)(g_cg[g].sideof[dl <= dh ? lo : hi] | 4);
            }
        for (int i = 0; i < n; i++) if (g_cg[g].sideof[i] & 4) g_cg[g].sideof[i] &= 3;
        g_cg[g].sideof_n = n, g_cg[g].sideof_at = datap;
        for (int side = 0; side < 2; side++) {
            if (!R[side].ok) continue;
            bool was = g_cg[g].side_at[side] && g_cg[g].side_at[side] + 3 >= datap;
            g_cg[g].side_at[side] = datap;
            g_cg[g].near[side] = R[side].near, g_cg[g].gap[side] = R[side].in > 1 ? (R[side].L - R[side].near) / (float)(R[side].in - 1) : R[side].L;
            if (!was) g_chain_newrow.at = datap, g_chain_newrow.side = side, g_chain_newrow.n++;
            chain_set_end(side, g_cg[g].o[R[side].far], datap);
            if (g_chain_log && !was) { uint64_t l0 = plat_now_ns(); LOG("[fp] chain: %d of %d draws of a %u-vertex model (vertex buffer %llx) lie on one line of %.0f units from the %s game hand: links (present %llu, his action %#x)\n", R[side].in, n, g_cg[g].count, (unsigned long long)g_cg[g].vb, (double)R[side].L, side ? "right" : "left", (unsigned long long)datap, xr_fp_action()); g_chain_log_ns += plat_now_ns() - l0; }
        }
    }
}
static void chain_group_add(const XrBodyDraw *d, const float *M, uint64_t nowp) {
    if (d->count > 3000 || (d->n < 3)) return;
    if (chain_known_any() && !chain_known(d)) return;   // (once the link model is known, only its draws are kept)
    uint64_t vb = d->a[0].base; int g, fr = -1;
    for (g = 0; g < CG_MAX; g++) { if (g_cg[g].vb == vb && g_cg[g].count == d->count) break; if (!g_cg[g].vb && fr < 0) fr = g; }
    if (g == CG_MAX) {   // a new buffer takes a free place, or the place of one that is no chain and has one draw only
        if (fr < 0) for (int k = 0; k < CG_MAX; k++) if (g_cg[k].n <= 1 && g_cg[k].side_at[0] + 3 < nowp && g_cg[k].side_at[1] + 3 < nowp) { fr = k; break; }
        if (fr < 0) return;
        g = fr, g_cg[g].vb = vb, g_cg[g].count = d->count, g_cg[g].n = 0, g_cg[g].side_at[0] = g_cg[g].side_at[1] = 0;
    }
    if (g_cg[g].n < CG_PTS) { float *o = g_cg[g].o[g_cg[g].n++]; o[0] = M[3], o[1] = M[7], o[2] = M[11]; }
}
static int chain_group_side(const XrBodyDraw *d, uint64_t nowp, float gap[2], float near[2], int *hint) {   // the hands whose chain this draw's vertex buffer is: bit 0 left, bit 1 right (0: none; -1: unknown buffer); hint: the hand of the draw at this place in the present before (-1: none)
    uint64_t vb = d->a[0].base;
    *hint = -1;
    for (int g = 0; g < CG_MAX; g++) if (g_cg[g].vb == vb && g_cg[g].count == d->count) {
        memcpy(gap, g_cg[g].gap, 8), memcpy(near, g_cg[g].near, 8);
        int idx = g_cg[g].n - 1;   // (this draw's place in the present: it has just been stored)
        if (g_cg[g].sideof_at + 1 == nowp && idx >= 0 && idx < g_cg[g].sideof_n && g_cg[g].sideof[idx] < 2) *hint = g_cg[g].sideof[idx];
        return (g_cg[g].side_at[0] && g_cg[g].side_at[0] + 3 >= nowp ? 1 : 0) | (g_cg[g].side_at[1] && g_cg[g].side_at[1] + 3 >= nowp ? 2 : 0);
    }
    return -1;
}
// The map for one hand's chain (false: none)
static bool chain_map_make(int side, uint64_t nowp, float P0[3], float u[3], float *L, float Af[12]);
static bool chain_map(int side, uint64_t nowp, float P0[3], float u[3], float *L, float Af[12]) {   // (worked out once per present and hand: every link of the row asks)
    static struct { uint64_t at, end; bool ok; float P0[3], u[3], L, Af[12]; } C[2];
    if (C[side].at != nowp || C[side].end != g_chain[side].frame) C[side].at = nowp, C[side].end = g_chain[side].frame, C[side].ok = chain_map_make(side, nowp, C[side].P0, C[side].u, &C[side].L, C[side].Af);
    if (C[side].ok) memcpy(P0, C[side].P0, 12), memcpy(u, C[side].u, 12), *L = C[side].L, memcpy(Af, C[side].Af, 48);
    return C[side].ok;
}
static bool chain_map_make(int side, uint64_t nowp, float P0[3], float u[3], float *L, float Af[12]) {
    ChainEnd *c = &g_chain[side];
    if (!c->frame || c->frame + 3 < nowp || g_hgame_frame[side] + 2 < nowp) return false;
    float Eg[3], D[12], mv[12], inv[12], step[12];
    memcpy(Eg, c->Eg, 12);
    if (c->frame != nowp && c->pframe && c->pframe + 1 == c->frame) for (int k = 0; k < 3; k++) Eg[k] += c->Eg[k] - c->pEg[k];   // (last present's end, moved on by its last step)
    if (!g_chain_D[side].frame || g_chain_D[side].frame + 30 < nowp || !xr_fp_hand_view(side, mv) || !a34_inv(g_chain_D[side].MV, inv)) return false;
    a34_mul(mv, inv, step), a34_mul(step, g_chain_D[side].D, D);
    P0[0] = g_hgame[side][3], P0[1] = g_hgame[side][7], P0[2] = g_hgame[side][11];
    float e[3] = {Eg[0] - P0[0], Eg[1] - P0[1], Eg[2] - P0[2]};
    *L = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    if (*L < 30.0f) return false;
    for (int k = 0; k < 3; k++) u[k] = e[k] / *L;
    float w[3], up = u[0] * P0[0] + u[1] * P0[1] + u[2] * P0[2];
    for (int r = 0; r < 3; r++) w[r] = D[r * 4] * Eg[0] + D[r * 4 + 1] * Eg[1] + D[r * 4 + 2] * Eg[2] + D[r * 4 + 3] - Eg[r];
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) Af[r * 4 + k] = D[r * 4 + k] - w[r] * u[k] / *L;
        Af[r * 4 + 3] = D[r * 4 + 3] + w[r] * up / *L;
    }
    return true;
}
// LARECOMP_SSHD_FP_CHAIN_SHOTS=<dir> (test aid): window shots 3, 8, 14, 24, 40 and 70 presents into each time a row of links is DRAWN while the Clawshots are out,
// moved or not, so that a failure shows too (<dir>/chain_<n>_<k>.png, at most 50). Present numbers shift with the PC's load; the links do not.
static void chain_shots(uint64_t nowp) {
    static int cfg = -1, nth, k, total; static char dir[300]; static uint64_t start, lastp;
    if (cfg < 0) { const char *e = getenv("LARECOMP_SSHD_FP_CHAIN_SHOTS"); cfg = e && *e; if (cfg) snprintf(dir, sizeof dir, "%s", e); }
    if (!cfg || lastp == nowp || g_chain_links_seen + 2 < nowp) return;
    static const int at[6] = {3, 8, 14, 24, 40, 70};
    if (lastp + 20 < nowp) start = nowp, nth++, k = 0;
    lastp = nowp;
    if (k < 5 && total < 50 && nowp - start >= (uint64_t)at[k]) { extern char g_window_shot_request[256]; snprintf(g_window_shot_request, 256, "%s/chain_%d_%d.png", dir, nth, k); LOG("[fp] chain: window shot %s at present %llu\n", g_window_shot_request, (unsigned long long)nowp); k++, total++; }
}
static void chain_row_shots(uint64_t nowp) {   // (<dir>/row_<left|right>_<n>_<k>.png: 3, 6, 10, 16, 30 presents into each row that has just begun)
    static int cfg = -1, k, seen_n, total; static char dir[300]; static uint64_t lastp;
    if (cfg < 0) { const char *e = getenv("LARECOMP_SSHD_FP_CHAIN_SHOTS"); cfg = e && *e; if (cfg) snprintf(dir, sizeof dir, "%s", e); }
    if (!cfg || lastp == nowp || !g_chain_newrow.n) return;
    lastp = nowp;
    static const int at[5] = {3, 6, 10, 16, 30};
    if (seen_n != g_chain_newrow.n) seen_n = g_chain_newrow.n, k = 0;
    if (k < 5 && total < 40 && nowp >= g_chain_newrow.at + (uint64_t)at[k]) { extern char g_window_shot_request[256]; snprintf(g_window_shot_request, 256, "%s/row_%s_%d_%d.png", dir, g_chain_newrow.side ? "right" : "left", seen_n, k); LOG("[fp] chain: window shot %s at present %llu (%d presents into the %s row)\n", g_window_shot_request, (unsigned long long)nowp, at[k], g_chain_newrow.side ? "right" : "left"); k++, total++; }
}
// One line per shot in the log: in how many presents links were drawn, moved, hidden (learning) and left at the game's place, how far a moved link was from the
// straight line held claw -> head at most, and the most the rule took in one present. what: 1 moved, 2 hidden, 0 left, -1 only the present's turn.
static void chain_count(uint64_t nowp, int what, float off) {
    static uint64_t cur, last; static int flag[3], ep[4], shot; static float omax_now, omax;
    if (!g_chain_log) return;
    if (nowp != cur) {
        if (cur && (flag[0] | flag[1] | flag[2])) { ep[0]++; if (flag[1]) ep[1]++; else if (flag[2]) ep[2]++; else ep[3]++; if (omax_now > omax) omax = omax_now; last = cur; }
        if (ep[0] && (nowp > last + 20 || (ep[0] % 300 == 0 && last == cur))) {
            LOG("[fp] chain, shot %d (%s present %llu): links drawn in %d presents: moved in %d, hidden in %d (learning), left at the game's place in %d; a link at most %.1f units off the straight line claw -> head; the rule took %.3f ms a present on average (at most %.2f)\n",
                shot + 1, nowp > last + 20 ? "ended at" : "going on at", (unsigned long long)last, ep[0], ep[1], ep[2], ep[3], (double)omax, (double)g_chain_rule_ns_sum / 1e6 / (double)(ep[0] ? ep[0] : 1), (double)g_chain_rule_ns_max / 1e6);
            if (nowp > last + 20) shot++, memset(ep, 0, sizeof ep), omax = 0, g_chain_rule_ns_max = 0, g_chain_rule_ns_sum = 0;
        }
        if (!ep[0]) g_chain_rule_ns_sum = 0;   // (no shot going on: its time does not count towards the next shot's average)
        cur = nowp, memset(flag, 0, sizeof flag), omax_now = 0;
    }
    if (what < 0) return;
    flag[what == 1 ? 1 : what == 2 ? 2 : 0] = 1;
    if (what == 1 && off > omax_now) omax_now = off;
}
// 1 = the draw is a link of a chain of mine and has been moved; 2 = a link in a present that learns my new shot: not drawn; 0 = not ours
static int chain_rule_i(uint64_t *slots, const XrBodyDraw *d) {
    if (!g_chain_on || !d->n || !slots[0] || slots[1] < 28 * 4 || chain_claw(d) || is_hand_draw(d) || skinned(d)) return 0;
    uint64_t nowp = renderer_present_count();
    static struct { uint64_t at; bool ok; float T[3]; } cv;   // (my claw object in view space: once per present)
    if (g_chain_claw_seen + 3 < nowp) return 0;
    if (cv.at != nowp) cv.at = nowp, cv.ok = xr_fp_claw_view(cv.T);
    if (!cv.ok) return 0;   // (no Clawshots of MINE out: a claw model drawn and my claw object there)
    const float *T = cv.T;
    // the held item's transform of this present, as soon as the hand has been drawn (see the head of this section)
    for (int sd = 0; sd < 2; sd++) if (g_hgame_frame[sd] == nowp && g_chain_D[sd].frame != nowp) {
        float tmp[12], mv[12];
        if (xr_body_item_delta(sd, tmp) && g_hi_A_frame[sd] == nowp && xr_fp_hand_view(sd, mv)) memcpy(g_chain_D[sd].D, tmp, 48), memcpy(g_chain_D[sd].MV, mv, 48), g_chain_D[sd].frame = nowp;
    }
    if (g_cg_frame != nowp) chain_groups_close(g_cg_frame), g_cg_frame = nowp;   // (the present's turn: the rows of the last one are judged, whatever this draw is)
    if (chain_known_any() && !chain_known(d)) return 0;   // (the link model is known: no work for any other draw)
    if (!hi_persp(slots) || (d->n < 3 && slots[1] < 400)) return 0;
    const float *M = (const float *)(uintptr_t)slots[0] + 16;
    chain_group_add(d, M, nowp);
    float rgap[2] = {0, 0}, rnear[2] = {0, 0};
    int hint;
    int gside = chain_group_side(d, nowp, rgap, rnear, &hint);
    static struct { uint64_t vb, last, from; uint32_t count; } known[4];   // (the same buffers, with when they were last drawn)
    if (gside <= 0) {
        for (int i = 0; i < 4; i++) if (known[i].vb == d->a[0].base && known[i].count == d->count) {
            if (known[i].last + 1 < nowp) known[i].from = nowp;
            known[i].last = nowp;
            // hidden for two presents at most, and only when the new row can be MINE: a row at my hand within the last second, or my claw object away from my hands
            bool mine = g_chain_mine_at && g_chain_mine_at + 60 >= nowp;
            if (!mine) {
                bool away = true;
                for (int sd = 0; sd < 2; sd++) if (g_hgame_frame[sd] + 2 >= nowp) { float dx = T[0] - g_hgame[sd][3], dy = T[1] - g_hgame[sd][7], dz = T[2] - g_hgame[sd][11]; if (dx * dx + dy * dy + dz * dz < 45.0f * 45.0f) away = false; }
                mine = away;
            }
            int h = mine && nowp - known[i].from <= 1 ? 2 : 0;
            if (h) chain_count(nowp, 2, 0);
            return h;
        }
        return 0;
    }
    // which hand's line this draw is on (30 units; beyond the known far end in a fast flight: up to 1.5 of the line); a draw of the model on neither line is no
    // link of a chain of mine: left alone
    const float o[3] = {M[3], M[7], M[11]};
    bool nomap = false;
    // Two chains can be out at once (hanging from one claw, the other fired) and their hands are less than 40 units apart, so "the nearer line" is not enough
    // near the hands (boot h3: a link up to 28 units off its line). A link goes to the row it CONTINUES: the row's links follow each other in the draw order at the
    // row's own spacing, so the score of a hand is its distance from that hand's line, plus how far its place along the line is from the next step after the last
    // link given to that hand in this present (or, for the first, from the row's first place), counted up to one spacing.
    static struct { uint64_t at; float t_units; bool any; } last[2];
    int bside = -1; float bestd = 1e30f, bscore = 1e30f, bt = 0, bAf[12], bL = 0, P0[3], u[3];
    for (int side = 0; side < 2; side++) {
        float p0[3], uu[3], L, Af[12], t, dd;
        if (!(gside & (1 << side))) continue;
        if (!chain_map(side, nowp, p0, uu, &L, Af)) { nomap = true; continue; }
        dd = chain_dist(o, p0, uu, L, &t);
        if (t > 1.0f && t <= 1.5f) { const float e[3] = {p0[0] + uu[0] * L, p0[1] + uu[1] * L, p0[2] + uu[2] * L}; float r[3] = {o[0] - e[0], o[1] - e[1], o[2] - e[2]}, s2 = r[0] * uu[0] + r[1] * uu[1] + r[2] * uu[2]; dd = sqrtf(fabsf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] - s2 * s2)); }
        if (!(dd <= 30.0f && t > 0 && t <= 1.5f)) continue;
        float gapu = rgap[side] > 1.0f ? rgap[side] : 1.0f, here = t * L, fit;
        if (last[side].at == nowp && last[side].any) { float a = fabsf(here - (last[side].t_units + gapu)), b2 = fabsf(here - (last[side].t_units - gapu)); fit = a < b2 ? a : b2; }
        else fit = fabsf(here - rnear[side]);
        if (fit > gapu) fit = gapu;
#ifdef CHAIN_TEST_NEAREST_LINE   // (unit test only: the old rule, the nearer line alone, to show that the two-chain case tells them apart)
        fit = 0, hint = -1;
#endif
        float score = dd + fit;
        if (hint == side) score -= 40.0f;   // (the row finder gave the draw at this place of the present before to this hand: it had every link to judge by)
        if (score < bscore) bscore = score, bestd = dd, bside = side, bt = t, bL = L, memcpy(bAf, Af, 48), memcpy(P0, p0, 12), memcpy(u, uu, 12);
    }
    if (bside >= 0) last[bside].at = nowp, last[bside].t_units = bt * bL, last[bside].any = true;
    if (bside < 0) { if (nomap) chain_count(nowp, 0, 0); return 0; }   // (no transform for the hand: left at the game's place, and counted)
    {   int i; for (i = 0; i < 4 && !(known[i].vb == d->a[0].base && known[i].count == d->count); i++) {}
        if (i == 4) { for (i = 0; i < 4 && known[i].vb; i++) {} if (i < 4) known[i].vb = d->a[0].base, known[i].count = d->count; }
        if (i < 4) known[i].last = nowp; }
    if (!chain_known(d)) for (int i = 0; i < 4; i++) if (!g_chain_known[i].vb) { g_chain_known[i].vb = d->a[0].base, g_chain_known[i].count = d->count; break; }
    g_chain_mine_at = nowp;
    float nw[12];
    a34_mul(bAf, M, nw);
    if (bt > 1.0f) nw[3] = o[0], nw[7] = o[1], nw[11] = o[2];   // (beyond the far end known from the last present, in a fast flight: where the game has it)
    hi_put(slots, nw);
    if (g_chain_log) {   // its distance from the straight line: the start of the mapped line (the map's own image of P0) -> the far end
        float c0[3], e[3] = {P0[0] + u[0] * bL, P0[1] + u[1] * bL, P0[2] + u[2] * bL}, tt, off = 0;
        for (int k = 0; k < 3; k++) c0[k] = bAf[k * 4] * P0[0] + bAf[k * 4 + 1] * P0[1] + bAf[k * 4 + 2] * P0[2] + bAf[k * 4 + 3];
        float ln[3] = {e[0] - c0[0], e[1] - c0[1], e[2] - c0[2]}, ll = sqrtf(ln[0] * ln[0] + ln[1] * ln[1] + ln[2] * ln[2]);
        if (ll > 1 && bt <= 1.0f) { const float x[3] = {nw[3], nw[7], nw[11]}, uu[3] = {ln[0] / ll, ln[1] / ll, ln[2] / ll}; off = chain_dist(x, c0, uu, ll, &tt); }
        chain_count(nowp, 1, off);
    }
    return 1;
}
// (with the log on: the rule's time, summed per present; its largest sum of a shot goes into the per-shot line)
static int chain_rule(uint64_t *slots, const XrBodyDraw *d) {
    if (g_chain_on < 0) chain_cfg();
    uint64_t nowp = renderer_present_count();
    // the present's turn of the count line and the test shots: OUTSIDE the timed part (their log lines and picture requests are file writes of milliseconds;
    // boot h4 showed 0.3 to 0.8 ms "for the rule" that were these)
    if (g_chain_on && d->n && slots[0] && slots[1] >= 28 * 4 && !chain_claw(d) && !is_hand_draw(d) && !skinned(d)) chain_count(nowp, -1, 0), chain_shots(nowp), chain_row_shots(nowp);
    if (!g_chain_log) return chain_rule_i(slots, d);
    static uint64_t cur, sum;
    g_chain_log_ns = 0;
    uint64_t t0 = plat_now_ns();
    int r = chain_rule_i(slots, d);
    if (cur != nowp) cur = nowp, sum = 0;
    uint64_t dt = plat_now_ns() - t0;
    dt = dt > g_chain_log_ns ? dt - g_chain_log_ns : 0;   // (less the new-row line, the only log write left inside)
    sum += dt, g_chain_rule_ns_sum += dt;   // (while links are drawn: the sum is cleared with each shot's line)
    if (sum > g_chain_rule_ns_max) g_chain_rule_ns_max = sum;
    return r;
}
bool xr_body_hide_draw(const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h, const XrBodyDraw *d) {
    const uint64_t game_mb = nslots > 0 ? slots[0] : 0;   // (held rules draw a thing elsewhere by giving slot 0 another block)
    // A piece of the co-op Zelda (coop/zelda_skin.c moves it itself): none of Link's rules. They took her sleeves and her right hand for his at some places and dropped them.
    extern bool zskin_patched(void);
    bool hid = zskin_patched() ? false : hide_rules(slots, nslots, fs_hash, rt_w, rt_h, d);
    // The sword's light (xr_fx.c) goes through the very transform a piece of the drawn blade just got, whichever rule put it at the controller (item_place, inhand_rule, held_any): the block
    // it draws with now against the game's own.
    if (!hid && game_mb && slots[0] != game_mb && !d->indexed && GEAR_IN(GEAR_BLADE, d->count)) {
        const uint64_t was[8] = {game_mb, slots[1]};
        float mi[12], A[12];
        if (xr_body_main_view_draw(was, d) && a34_inv((const float *)(uintptr_t)game_mb + 16, mi)) {
            a34_mul((const float *)(uintptr_t)slots[0] + 16, mi, A);
            xr_fx_sword(A);
        }
    }
    draw_shots();
    if (!hid && !d->small_view) near_every(slots, fs_hash, rt_w, d);
    static int hlog = -1;   // LARECOMP_SSHD_FP_HAND_LOG=1 (research): every main-view draw of a hand or a sword / shield part in every present: the game's model-view, the one drawn with, the camera the controllers are put into, the camera the frame is drawn with
    if (hlog < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HAND_LOG"); hlog = e && atoi(e) != 0; }
    int kind = !hlog || rt_w < 1000 || !d->n || d->n < 3 || !slots[0] || !game_mb ? 0 : is_hand_draw(d) ? 'H' : d->indexed || skinned(d) ? 0 : GEAR_IN(GEAR_BLADE, d->count) ? 'B' : GEAR_IN(GEAR_SHIELD, d->count) ? 'S' : 0;
    if (kind && xr_view_first_person() && xr_body_main_view_draw(slots, d)) {
        static const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        float m[4][12] = {{0}};
        memcpy(m[0], (const float *)(uintptr_t)game_mb + 16, 48), memcpy(m[1], (const float *)(uintptr_t)slots[0] + 16, 48);
        (void)xr_fp_to_view(I, m[2]);
        if (view_main()) memcpy(m[3], view_main(), 48);
        char t[900]; int o = 0;
        for (int k = 0; k < 4; k++) for (int i = 0; i < 12; i++) o += snprintf(t + o, sizeof t - o, " %.4g", (double)m[k][i]);
        LOG("[hp] %llu %d %c %u %llx %s%s\n", (unsigned long long)renderer_present_count(), sshd_sword_drawn(), kind, d->count, (unsigned long long)d->a[0].base, hid ? "HIDDEN" : slots[0] != game_mb ? "placed" : "GAME", t);
    }
    // the proof: a scabbard drawn anywhere while the sword is out, or other back gear drawn at the game's own place (not one moved to a controller, as the shield in his hand is)
    if (rt_w >= 1000 && d->n >= 3 && !hid && xr_view_first_person() && xr_fp_hide_arms() && xr_fp_hands_follow() && xr_body_main_view_draw(slots, d)) {   // (not a mirror floor's copy)
        int g = slots[0] == game_mb ? gear_rule(slots, d) : 0;
        if (g == 1 || (GEAR_IN(GEAR_SCABBARD, d->count) && sshd_sword_drawn() == 1)) g_gear_seen_drawn++;
        // "placed = seen": every draw of a blade part while the sword is out, and of a shield part in his left game hand, was moved to the controller
        uint64_t nowh = renderer_present_count();
        const float *Mg = game_mb ? (const float *)(uintptr_t)game_mb + 16 : NULL;
        int sd = !Mg || d->indexed || skinned(d) ? -1 : GEAR_IN(GEAR_BLADE, d->count) && sshd_sword_drawn() == 1 ? 1 : GEAR_IN(GEAR_SHIELD, d->count) && shield_part_ok(d->count, Mg, nowh) && gear_from_hand(0, Mg, nowh) < 25.0f ? 0 : -1;
        if (sd >= 0) {
            g_inhand_seen[sd]++;
            if (slots[0] != game_mb) g_inhand_placed[sd]++;
            else { static int said; if (said++ < 40) LOG("[fp] NOT placed: the %u-vertex %s part, present %llu, %.0f units from his game hand\n", d->count, sd ? "blade" : "shield", (unsigned long long)nowh, (double)gear_from_hand(sd, Mg, nowh)); }
        }
    }
    {   static uint64_t at; static int on = -1;
        if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HELD_LOG"); on = e && atoi(e) != 0; }
        uint64_t nowl = renderer_present_count();
        if (on && nowl % 300 == 0 && at != nowl) {   // (totals since the start, and in brackets what came since the last line)
            static uint32_t was[5];
            const uint32_t is[5] = {g_gear_seen_drawn, g_inhand_seen[1], g_inhand_placed[1], g_inhand_seen[0], g_inhand_placed[0]};
            at = nowl;
            LOG("[fp] worn gear, present %llu: drawn while the sword is out %u (+%u); blade part draws with the sword out %u (+%u), of them at the controller %u (+%u); shield part draws in his hand %u (+%u), of them at the controller %u (+%u)\n",
                (unsigned long long)nowl, is[0], is[0] - was[0], is[1], is[1] - was[1], is[2], is[2] - was[2], is[3], is[3] - was[3], is[4], is[4] - was[4]);
            memcpy(was, is, sizeof was);
        }
    }
    if (!hid && rt_w >= 1000 && getenv("LARECOMP_SSHD_FP_NEAR_LOG") && d->n && !d->indexed && slots[0] && slots[1] >= 28 * 4 && xr_fp_hide_head()) {   // (research: what is still drawn close to the eye)
        const float *M = (const float *)(uintptr_t)slots[0] + 16;
        float dist = link_dist(M, NULL);
        static uint64_t seen[200];
        static int ns;
        uint64_t key = (uint64_t)d->count << 32 ^ d->a[0].base;
        bool have = false;
        for (int i = 0; i < ns; i++) have |= seen[i] == key;
        if (!have && ns < 200 && dist < 200.0f) {
            seen[ns++] = key;
            LOG("[drawn] %u %s fmt %#x attrs %d rt %u vb %llx own %d matrix at %.0f %.0f %.0f (%.0f) sword %d\n", d->count, skinned(d) ? "skinned" : "rigid", d->a[0].fmt, d->n, rt_w, (unsigned long long)d->a[0].base, own_near(d), M[3], M[7], M[11], dist, sshd_sword_drawn());
        }
    }
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_HIDE_LOG"); on = e && atoi(e) != 0; }
    if (hid && on) {
        static uint64_t seen[400];
        static int ns;
        uint64_t key = fs_hash ^ (uint64_t)d->count << 32 ^ (d->n ? d->a[0].base : 0) ^ (uint64_t)rt_w << 16;
        bool have = false;
        for (int i = 0; i < ns; i++) have |= seen[i] == key;
        if (!have && ns < 400) {
            seen[ns++] = key;
            LOG("[hidden] fs %016llx %u %s fmt %#x attrs %d rt %u vb %llx palette %llu B (bone0 %.0f) matrix %.0f | his memory %llx..%llx\n", (unsigned long long)fs_hash, d->count, d->indexed ? "indices" : "vertices", d->n ? d->a[0].fmt : 0, d->n, rt_w,
                (unsigned long long)(d->n ? d->a[0].base : 0), (unsigned long long)slots[7], slots[6] && slots[7] >= 48 ? link_dist((const float *)(uintptr_t)slots[6], NULL) : -1.0f,
                slots[0] && slots[1] >= 28 * 4 ? link_dist((const float *)(uintptr_t)slots[0] + 16, NULL) : -1.0f, (unsigned long long)g_fp_vb_lo, (unsigned long long)g_fp_vb_hi);
        }
    }
    return hid;
}
// THE answer to "is this draw the real Link, or a copy of him drawn for a mirror?" (xr_maincopy.h). Every hand, item, body and head rule
// asks it first; a copy is drawn as the game draws it and changes no state. Draws without a place to go by count as real.
bool xr_body_main_view_draw(const uint64_t *slots, const XrBodyDraw *d) {
    if (d->small_view) return false;
    const float *t = NULL;
    if (skinned(d)) {
        const BoneSet *bs = bones_of(d, 0);
        if (slots[6] && slots[7] >= 48 && bs && bs->valid && bs->n && (uint64_t)bs->ids[0] * 48 + 48 <= slots[7]) t = (const float *)(uintptr_t)slots[6] + bs->ids[0] * 12;
    } else if (slots[0] && slots[1] >= 28 * 4) {
        const float *u = (const float *)(uintptr_t)slots[0];
        if (fabsf(u[14] + 1.0f) < 1e-3f && fabsf(u[15]) < 1e-3f && unit_rows(u + 16)) t = u + 16;   // (a perspective camera's model-view)
    }
    float lp[3], ly, W[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, V[12];
    if (!t || !xr_view_player(lp, &ly)) return true;
    if (!skinned(d) && xr_fp_to_view(W, V) && xr_same_view(t - 3, V)) return true;   // (vertices already in the world: the model-view is the camera itself, no place to judge by)
    W[3] = lp[0], W[7] = lp[1] + 90.0f, W[11] = lp[2];
    if (!xr_fp_to_view(W, V)) return true;
    const float at[3] = {t[3], t[7], t[11]}, mid[3] = {V[3], V[7], V[11]};
    bool ok = xr_at_link(at, mid);
    if (!ok && (d->count == 744 || d->count == 750)) {
        static uint64_t n, last;
        n++;
        if (renderer_present_count() >= last + 600) last = renderer_present_count(), LOG("[fp] copies: %llu hand draws away from Link (a mirror's picture) left to the game so far\n", (unsigned long long)n);
    }
    return ok;
}
// LARECOMP_SSHD_FP_NEAR_EVERY=<n> (research): in every n-th present, every main-view draw that IS drawn and has a bone (skinned: the nearest of all its bones) or its origin (rigid)
// within 120 units of the eye: what stands before his face in that very picture (NEAR_LOG says each model only once in a run)
static void near_every(const uint64_t *slots, uint64_t fs_hash, unsigned rt_w, const XrBodyDraw *d) {
    static int every = -1, n;
    static uint64_t at;
    if (every < 0) { const char *e = getenv("LARECOMP_SSHD_FP_NEAR_EVERY"); every = e ? atoi(e) : 0; }
    uint64_t now = renderer_present_count();
    if (!every || now % (uint64_t)every || rt_w < 1000 || !d->n) return;
    if (at != now) at = now, n = 0;
    float best = 1e9f, first = -1;
    unsigned nb = 0;
    if (skinned(d)) {
        const BoneSet *bs = bones_of(d, 0);
        if (!bs || !bs->valid || !slots[6]) return;
        nb = (unsigned)bs->n;
        for (int i = 0; i < bs->n; i++) {
            if ((uint64_t)bs->ids[i] * 48 + 48 > slots[7]) continue;
            float r = link_dist((const float *)(uintptr_t)slots[6] + bs->ids[i] * 12, NULL);
            if (i == 0) first = r;
            if (r < best) best = r;
        }
    } else if (slots[0] && slots[1] >= 28 * 4) {
        const float *u = (const float *)(uintptr_t)slots[0];
        if (fabsf(u[14] + 1.0f) < 1e-3f && unit_rows(u + 16)) best = first = link_dist(u + 16, NULL);
    }
    if (best < 120.0f && n++ < 60)
        LOG("[near] %llu %s blend %.2f %u %s fs %llx vb %llx own %d bones %u first %.0f nearest %.0f\n", (unsigned long long)now, xr_view_first_person() ? "fp" : "game", (double)xr_fp_blend(), d->count,
            skinned(d) ? "skinned" : d->indexed ? "indexed" : "rigid", (unsigned long long)fs_hash, (unsigned long long)d->a[0].base, own_near(d), nb, (double)first, (double)best);
}
// LARECOMP_SSHD_FP_MIRROR_LOG=1 (research): every distinct draw of the mirror floor's pass with a bone (or origin) mirrored into Link's cylinder, left out or kept, once
static void mirror_log(const uint64_t *slots, const XrBodyDraw *d, const float V[12], const float lp[3], bool out) {
    static int on = -1, ns;
    static uint64_t seen[400];
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_MIRROR_LOG"); on = e && atoi(e) != 0; }
    if (!on || !d->n || ns >= 400) return;
    uint64_t key = (uint64_t)d->count << 32 ^ d->a[0].base ^ out;
    for (int i = 0; i < ns; i++) if (seen[i] == key) return;
    int in = 0, nb = 1;
    float p[3], at[3];
    if (skinned(d)) {
        const BoneSet *bs = bones_of(d, 0);
        if (!bs || !bs->valid || !slots[6]) return;
        nb = bs->n;
        for (int i = 0; i < bs->n; i++) {
            if ((uint64_t)bs->ids[i] * 48 + 48 > slots[7]) continue;
            const float *m = (const float *)(uintptr_t)slots[6] + bs->ids[i] * 12;
            at[0] = m[3], at[1] = m[7], at[2] = m[11];
            in += xr_eye_mirror_point(at, p) && xr_mirrored_link(p, V, lp);
        }
    } else if (slots[0] && slots[1] >= 28 * 4) {
        const float *m = (const float *)(uintptr_t)slots[0] + 16;
        at[0] = m[3], at[1] = m[7], at[2] = m[11];
        in = xr_eye_mirror_point(at, p) && xr_mirrored_link(p, V, lp);
    }
    if (!in) return;
    seen[ns++] = key;
    LOG("[mirrordraw] %llu %s %u %s vb %llx own %d bones %d, %d of them at Link\n", (unsigned long long)renderer_present_count(), out ? "left out" : "KEPT", d->count,
        skinned(d) ? "skinned" : d->indexed ? "indexed" : "rigid", (unsigned long long)d->a[0].base, own_near(d), nb, in);
}
static bool mirrored_link_draw(const uint64_t *slots, const XrBodyDraw *d) {
    const float *t = NULL;
    if (skinned(d)) {
        const BoneSet *bs = bones_of(d, 0);
        if (slots[6] && slots[7] >= 48 && bs && bs->valid && bs->n && (uint64_t)bs->ids[0] * 48 + 48 <= slots[7]) t = (const float *)(uintptr_t)slots[6] + bs->ids[0] * 12;
    } else if (slots[0] && slots[1] >= 28 * 4) {
        const float *u = (const float *)(uintptr_t)slots[0];
        if (fabsf(u[14] + 1.0f) < 1e-3f && fabsf(u[15]) < 1e-3f && unit_rows(u + 16)) t = u + 16;
    }
    float lp[3], ly, p[3], W[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, V[12];
    static XrMirrorHis his;
    bool here = false;
    if (t && xr_view_player(lp, &ly) && xr_fp_to_view(W, V)) {
        const float at[3] = {t[3], t[7], t[11]};
        here = xr_eye_mirror_point(at, p) && xr_mirrored_link(p, V, lp);
    } else return false;
    char stage[9];
    xr_view_stage(stage);
    xr_mirror_his_stage(&his, stage);
    bool out = xr_mirrored_his(&his, d->a[0].base, d->count, here, coop_pose_link_kind(d->count, !skinned(d)) >= 0 && own_near(d));
    mirror_log(slots, d, V, lp, out);
    return out;
}
// the eye's sample of his head from the face mesh (2172 vertices): its median bone, in VIEW space
static void face_sample(const uint64_t *slots, const XrBodyDraw *d, const BoneSet *bs, const float lp[3]) {
    if (d->count != 2172 || d->n < 4) return;
    const float *Pm = (const float *)(uintptr_t)slots[6];
    uint64_t nbm = slots[7] / 48;
    float xs[240], ys[240], zs[240];
    int nn = 0;
    for (int k = 0; k < bs->n && Pm; k++) if (bs->ids[k] < nbm) { const float *m = Pm + bs->ids[k] * 12; xs[nn] = m[3], ys[nn] = m[7], zs[nn] = m[11]; nn++; }
    if (!nn) return;
    qsort(xs, nn, sizeof(float), cmpf), qsort(ys, nn, sizeof(float), cmpf), qsort(zs, nn, sizeof(float), cmpf);
    float tv[3] = {xs[nn / 2], ys[nn / 2], zs[nn / 2]};
    xr_fp_head_view(tv, lp);   // (it keeps only a head over him)
}
static bool hide_rules(const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h, const XrBodyDraw *d) {
    research_log(slots, nslots, fs_hash, rt_w, rt_h, d);
    if (g_body_on < 0) {
        const char *b = getenv("LARECOMP_SSHD_FP_BODY"), *a = getenv("LARECOMP_SSHD_FP_ARMS"), *l = getenv("LARECOMP_SSHD_FP_LOG");
        g_body_on = !(b && atoi(b) == 0);
        g_arms = a && !strcmp(a, "hide");
        g_fp_log = l ? atoi(l) : -1;
        if (getenv("LARECOMP_SSHD_FP_HEAD_DY")) g_head_dy = (float)atof(getenv("LARECOMP_SSHD_FP_HEAD_DY"));
        if (getenv("LARECOMP_SSHD_FP_HEAD_R")) g_head_r = (float)atof(getenv("LARECOMP_SSHD_FP_HEAD_R"));
    }
    if (!g_body_on || !xr_view_first_person()) return false;
    if (g_arm_list_on < 0) arm_env();
    extern uint64_t renderer_present_count(void);
    view_note(slots, renderer_present_count());
    if (d->small_view && d->n) return mirrored_link_draw(slots, d);   // the mirror floor's pass: only his own reflection is left out
    // The Clawshots' chain FIRST: before the test below, which leaves every draw away from Link to the game. The chain's links ARE away from him: of 223 link draws
    // in a present of a long flight only the 29 nearest (up to about 175 units) passed it, so the chain was moved up to there and the rest stayed on the game's line
    // (the bend of boot c6, the gap of c8; found by the program test of boot c12). A mirror's copy never comes here (small_view, above).
    if (rt_w >= 1000 && d->n && xr_fp_hide_arms() && xr_fp_hands_follow()) { int cr = chain_rule((uint64_t *)slots, d); if (cr == 2) return true; if (cr) return false; }   // (1 = moved with the claw in the hand; 2 = a present in which a new shot's links are learned)
    if (rt_w >= 1000 && d->n && !xr_body_main_view_draw(slots, d)) return false;
    {   // BEFORE any hiding, UNCONDITIONAL for the first 600 presents of first person (and again 2 presents out of every 600): every distinct main-pass draw with its distances, near or not,
        // so a space mismatch shows: bone 0 and the matrix against Link, and for rigid skinned draws the median bone (the head rule's own number). [fplink]
        static uint64_t lstart; static int ln, lseen_n; static uint64_t lseen[200];
        uint64_t nowl = renderer_present_count();
        float lpl[3], lyl;
        if (rt_w >= 1000 && d->n && xr_view_player(lpl, &lyl)) {
            if (!view_main()) goto fplink_done;   // (no main view yet: every distance would read 1e9 and the dedupe would keep that line: a first log was all 1e9 for that reason)
            if (!lstart) lstart = nowl;
            bool win = nowl < lstart + 600 || (nowl - lstart) % 600 < 2;
            static uint64_t wf; if (win && wf != (nowl < lstart + 600 ? 0 : (nowl - lstart) / 600)) wf = nowl < lstart + 600 ? 0 : (nowl - lstart) / 600, ln = 0, lseen_n = 0;
            static int quiet = -1; if (quiet < 0) quiet = getenv("LARECOMP_SSHD_FP_LINK_LOG") == NULL;   // (research, off by default: about 150 lines in one present every 600, 36454 in one 54 minute session on the headset)
            if (win && ln < 180 && !quiet) {
                bool pal = slots[6] && slots[7] >= 48, mat = slots[0] && slots[1] >= 28 * 4;
                float dp = pal ? link_dist((const float *)(uintptr_t)slots[6], lpl) : -1.0f, dm = mat ? link_dist((const float *)(uintptr_t)slots[0] + 16, lpl) : -1.0f;
                float med_rad = -1, med_dy = -9999;
                if (d->a[0].fmt == 0x0b && !d->indexed && pal) {
                    BoneSet *bsl = bones_of(d, 0);
                    BoneStat stl;
                    if (bsl && bsl->valid && bone_stat(slots, bsl, lpl, &stl)) med_rad = stl.rad, med_dy = stl.dy;
                }
                uint64_t key = (uint64_t)d->count << 32 ^ slots[7] << 8 ^ slots[1] << 20 ^ (d->a[0].fmt) ^ (uint64_t)d->n << 56;
                bool seen = false;
                for (int i = 0; i < lseen_n; i++) seen |= lseen[i] == key;
                if (!seen && lseen_n < 200) {
                    lseen[lseen_n++] = key, ln++;
                    char al[160]; int ao = 0;
                    for (int ai = 0; ai < d->n && ao < 140; ai++) ao += snprintf(al + ao, sizeof al - ao, " %#x@%u", d->a[ai].fmt, d->a[ai].off);
                    al[ao] = 0;
                    LOG("[fplink] f%llu %u vertices %s attrs %d a0 fmt %#x stride %u [fmt@offset:%s] | buf0 %llu B, palette %llu B | dist: palette bone0 %.0f, matrix %.0f, median own bone rad %.0f dy %.0f | vb %llx | Link %.0f %.0f %.0f\n", (unsigned long long)nowl, d->count,
                        d->indexed ? "indexed" : "arrays", d->n, d->a[0].fmt, d->a[0].stride, al, (unsigned long long)slots[1], (unsigned long long)slots[7], (double)dp, (double)dm, (double)med_rad, (double)med_dy,
                        (unsigned long long)d->a[0].base, (double)lpl[0], (double)lpl[1], (double)lpl[2]);
                }
            }
            // the hand draws' matrices against the view, in full (first 6 of them): is buffer 0 float 16 a model-view at all here?
            if ((d->count == 744 || d->count == 750) && slots[0] && slots[1] >= 28 * 4) {
                static int nh;
                const float *Vh = view_main(), *g = (const float *)(uintptr_t)slots[0];
                if (nh < 6 && Vh) {
                    nh++;
                    LOG("[fphand] f%llu %u vertices buf0 %llu B: float16.. %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f ; main view %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f ; Link %.0f %.0f %.0f\n",
                        (unsigned long long)nowl, d->count, (unsigned long long)slots[1], (double)g[16], (double)g[17], (double)g[18], (double)g[19], (double)g[20], (double)g[21], (double)g[22], (double)g[23], (double)g[24], (double)g[25], (double)g[26], (double)g[27],
                        (double)Vh[0], (double)Vh[1], (double)Vh[2], (double)Vh[3], (double)Vh[4], (double)Vh[5], (double)Vh[6], (double)Vh[7], (double)Vh[8], (double)Vh[9], (double)Vh[10], (double)Vh[11], (double)lpl[0], (double)lpl[1], (double)lpl[2]);
                }
            }
        }
        fplink_done:;
    }
    {   // the model memory range, generic (see above)
        static uint64_t vf2, clo2 = ~0ull, chi2;
        uint64_t nowv = renderer_present_count();
        if (nowv != vf2) { vf2 = nowv; if (chi2) g_fp_vb_lo = clo2, g_fp_vb_hi = chi2; clo2 = ~0ull, chi2 = 0; }
        float lpg[3], lyg;
        if (rt_w >= 1000 && d->n >= 2 && d->n >= 4 && d->a[0].fmt == 0x0b && !d->indexed && slots[6] && slots[7] >= 48 && xr_view_player(lpg, &lyg) && world_near_link((const float *)(uintptr_t)slots[6], lpg, 100.0f)) {
            if (d->a[0].base < clo2) clo2 = d->a[0].base;
            if (d->a[0].base > chi2) chi2 = d->a[0].base;
        }
    }
    {   // LARECOMP_SSHD_FP_DRAW_LOG=<present frame>: every main-pass draw whose palette bone 0 or model-view lies within 150 units of Link (what his parts look like: counts, formats, palette sizes)
        static long dl = -2;
        if (dl == -2) { const char *e = getenv("LARECOMP_SSHD_FP_DRAW_LOG"); dl = e ? atol(e) : -1; }
        float lp1[3], ly1;
        if (dl >= 0 && (long)renderer_present_count() >= dl && (long)renderer_present_count() < dl + 3 && rt_w >= 1000 && xr_view_player(lp1, &ly1)) {
            static int n; static long nf;
            long cf = (long)renderer_present_count();
            if (nf != cf) nf = cf, n = 0;
            bool pal = slots[6] && slots[7] >= 48, m0 = slots[0] && slots[1] >= 28 * 4;
            bool nearp = pal && world_near_link((const float *)(uintptr_t)slots[6], lp1, 150.0f), nearm = m0 && world_near_link((const float *)(uintptr_t)slots[0] + 16, lp1, 150.0f);
            if ((nearp || nearm) && n++ < 60)
                LOG("[fpdraw] f%ld count %u %s attrs %d a0 fmt %#x stride %u | buf0 %llu palette %llu bytes (%llu bones) | near: palette bone0 %d, buf0 model %d\n", cf, d->count, d->indexed ? "indexed" : "arrays", d->n,
                    d->n ? d->a[0].fmt : 0, d->n ? d->a[0].stride : 0, (unsigned long long)slots[1], (unsigned long long)slots[7], (unsigned long long)(slots[7] / 48), nearp, nearm);
        }
    }
    if (rt_w >= 1000 && xr_fp_hide_arms() && xr_fp_hands_follow()) {   // his forearms, from the controller hands (xr_arms.c)
        if (xr_arms_draw((uint64_t *)slots, d)) return false;
    }
    if (rt_w >= 1000 && d->n && slots[0] && slots[1] >= 28 * 4) piece_log(d, (const float *)(uintptr_t)slots[0] + 16);
    if (rt_w >= 1000 && xr_fp_hide_arms() && xr_fp_hands_follow() && d->n) {   // the blade and the shield: at the controller from the first draw
        int r = inhand_rule((uint64_t *)slots, d);
        if (r == 2) return true;
        if (r) return false;
    }
    int gear = rt_w >= 1000 && xr_fp_hide_arms() && xr_fp_hands_follow() ? gear_rule(slots, d) : 0;
    if (gear == 1) return true;
    if (!gear && rt_w >= 1000 && xr_fp_hide_arms() && xr_fp_hands_follow() && d->n) {   // what else his hands hold (held_any): before his own body is hidden
        chain_claw_seen(d);
        int r = held_any((uint64_t *)slots, d, rt_w);
        if (r == 2) return true;
        if (r) return false;
    }
    // The blend gap (xr_fp_blend_gap): his body is hidden, his hands are not at the controllers yet, and nothing above ran. What he holds must go with him, never hang in the
    // air alone: the sword's and the shield's models, and every model that is not his body within 80 units of one of his game hands (their blocks of this present or the
    // last one, in this very view). LARECOMP_SSHD_FP_BLEND_HIDE=0: as before.
    if (rt_w >= 1000 && d->n && xr_fp_hands_follow() && xr_fp_blend_gap()) {
        static int on = -1;
        if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_BLEND_HIDE"); on = !(e && atoi(e) == 0); }
        static float gh[2][3]; static uint64_t ghf[2]; static int ghn;
        uint64_t nowg = renderer_present_count();
        if (on && is_hand_draw(d)) {
            // (Not "own_near": that table is filled only while his skinned body is hidden within 90 units of the eye, and not at all with the Zelda skin patch; on the Quest 3 the
            //  rule never fired. A colour draw of a hand mesh within 350 units of this camera is his: the blending camera is at most about 250 from him.)
            if (slots[0] && slots[1] >= 28 * 4 && slots[1] <= HB_MAX && d->n >= 3 && held_len2((const float *)(uintptr_t)slots[0] + 16) < 350.0f * 350.0f) {
                const float *H = (const float *)(uintptr_t)slots[0] + 16;
                int k = ghn++ & 1;
                gh[k][0] = H[3], gh[k][1] = H[7], gh[k][2] = H[11], ghf[k] = nowg;
            }
        } else if (on) {
            bool gone = held_kind_of(d->count) >= 0;
            if (!gone) {
                const float *M = NULL;
                if (skinned(d)) {   // (never people: a skinned model counts only with a palette of at most 12 bones; the items have 2 to 9, a character has dozens)
                    const BoneSet *bs = bones_of(d, 0);
                    uint64_t psz = slots[7];
                    if (slots[6] && psz >= 48 && psz <= 12 * 48 && bs && bs->valid && bs->n && (uint64_t)bs->ids[0] * 48 + 48 <= psz && coop_pose_link_kind(d->count, false) < 0) M = (const float *)(uintptr_t)slots[6] + bs->ids[0] * 12;
                } else if (slots[0] && slots[1] >= 28 * 4 && slots[1] <= HB_MAX && hi_persp(slots) && coop_pose_link_kind(d->count, true) < 0) M = (const float *)(uintptr_t)slots[0] + 16;
                // In his hand: within 80 units of a game hand. A PIECE of such a model (the same model memory, HI_MEM) within 250 units of a hand goes too: the whip's cord
                // has its own origin further out and stayed in the air when only the grip was hidden (PC and Quest 3). What was in the hand before the gap
                // (held_any's entries) is such a root from the first present on.
                static struct { uint64_t vb, f; } root[8]; static int nroot;
                static uint32_t st[4]; static uint64_t st_f; static float st_near = 1e9f; static uint32_t st_cnt;   // (this gap: hand blocks seen, hidden at the hand, hidden as a piece, left; the nearest one left)
                if (st_f + 30 < nowg && (st[0] | st[1] | st[2] | st[3])) {
                    LOG("[fp] blend gap over: hand blocks %u, models hidden at the hand %u, as pieces %u, left alone %u (the nearest of those: %u vertices, %.0f units from a hand)\n", st[0], st[1], st[2], st[3], st_cnt, (double)st_near);
                    memset(st, 0, sizeof st), st_near = 1e9f, st_cnt = 0;
                }
                st_f = nowg;
                uint64_t vbg = d->a[0].base;
                float best = 1e12f;
                if (M) for (int k = 0; k < 2; k++) {
                    if (!ghf[k] || ghf[k] + 1 < nowg) continue;
                    float dx = M[3] - gh[k][0], dy = M[7] - gh[k][1], dz = M[11] - gh[k][2], q = dx * dx + dy * dy + dz * dz;
                    if (q < best) best = q;
                }
                if (M && best < 1e11f) {
                    st[0]++;
                    if (best < 80.0f * 80.0f) {   // (80 = the held items' own reach, HI_REACH: at 60 the whip's 6-vertex cord ribbon, 63 units out, stayed in the air: PC run gap_after3)
                        gone = true, st[1]++;
                        int r = -1;
                        for (int k = 0; k < nroot; k++) if (root[k].vb == vbg) r = k;
                        if (r < 0) { r = nroot < 8 ? nroot++ : (int)(nowg & 7); root[r].vb = vbg; }
                        root[r].f = nowg;
                    } else if (best < 250.0f * 250.0f) {
                        bool piece = false;
                        for (int k = 0; k < nroot && !piece; k++) piece = root[k].f + 30 >= nowg && vbg + HI_MEM >= root[k].vb && vbg <= root[k].vb + HI_MEM;
                        for (int k = 0; k < HI_MAX && !piece; k++) piece = g_hi[k].vb && g_hi[k].held && vbg + HI_MEM >= g_hi[k].vb && vbg <= g_hi[k].vb + HI_MEM;
                        if (piece) gone = true, st[2]++;
                    }
                    if (!gone) { st[3]++; if (best < st_near * st_near) st_near = sqrtf(best), st_cnt = d->count; }
                }
            }
            if (gone) {
                static int said;
                if (said++ < 6) LOG("[fp] blend gap: a %u-vertex %s model in his hand is not drawn while his body is hidden and his hands are not at the controllers yet\n", d->count, skinned(d) ? "skinned" : "rigid");
                return true;
            }
        }
    }
    // ALL of him that the eye could see: his head, back, belt, straps, chain mail, legs. A turn of the head in the room (his body stays put) put the eye in front of his own back
    // and sheath. What stays: the forearms (above), the hands and whatever they hold at the controllers. His shadow is another pass (his own palette is far from the eye there).
    extern bool zskin_patched(void);
    if (rt_w >= 1000 && xr_fp_hide_head() && !zskin_patched() && own_skinned(slots, d)) {
        // Knocked down his lying head is within that wider radius and is hidden here: the eye's sample of it is taken first, or the eye never learns that he is down.
        float lp4[3], ly4;
        if (d->count == 2172 && (xr_fp_action() == 0x36 || xr_fp_action() == 0x37) && xr_view_player(lp4, &ly4)) {
            const BoneSet *bs4 = bones_of(d, 0);
            if (bs4 && bs4->valid) face_sample(slots, d, bs4, lp4);
        }
        return true;
    }
    if (rt_w >= 1000 && xr_fp_hide_head() && !is_hand_draw(d) && held_kind_of(d->count) < 0 && own_rigid(slots, d, 150.0f)) return true;   // (eyes, buckle, pouches, the rigid shirt piece)
    if (rt_w >= 1000 && xr_fp_hide_head()) {
        float lp2[3], ly2;
        if (xr_view_player(lp2, &ly2) && head_back_hide(slots, d, lp2)) {
            static int said2;
            if (said2++ < 4) LOG("[fp] head / back: a %u-vertex draw within 200 units of Link is not drawn\n", d->count);
            return true;
        }
    }
    if (rt_w >= 1000 && xr_fp_hands_follow() && d->n && sshd_sword_drawn() == 1) {   // research: every distinct main-pass draw while the sword is out (the blade is none of the logged ones)
        static uint64_t seen2[300]; static int n2;
        uint64_t key = (uint64_t)d->count << 24 ^ (uint64_t)slots[1] << 4 ^ d->a[0].fmt ^ (uint64_t)d->n << 56 ^ (uint64_t)d->a[0].stride << 40;
        bool have = false;
        for (int i = 0; i < n2; i++) have |= seen2[i] == key;
        if (!have && n2 < 300) {
            seen2[n2++] = key;
            const float *Mb = slots[0] && slots[1] >= 112 ? (const float *)(uintptr_t)slots[0] + 16 : NULL;
            LOG("[heldall] %u %s attrs %d a0 fmt %#x stride %u rt %u buf0 %llu B dist %.0f vb %llx\n", d->count, d->indexed ? "indices" : "vertices", d->n, d->a[0].fmt, d->a[0].stride, rt_w, (unsigned long long)slots[1], Mb ? (double)sqrtf(held_len2(Mb)) : -1.0, (unsigned long long)d->a[0].base);
        }
    }
    if (!gear && rt_w >= 1000 && xr_fp_hide_arms() && xr_fp_hands_follow() && d->n && slots[0] && slots[1] >= 28 * 4) {   // what his hands hold
        const float *Mb = (const float *)(uintptr_t)slots[0] + 16;
        if (!is_hand_draw(d)) held_candidate_log(d, Mb);
        int hk = held_kind_of(d->count);
        if (hk < 0 && d->count >= 24 && d->count != 744 && d->count != 750 && d->n == 4 && d->a[0].fmt == 0x22) hk = held_learn_part(Mb, d->count, renderer_present_count());
        if (hk < 0 && !is_hand_draw(d) && g_hi_on == 0) held_learn_model(Mb, d, renderer_present_count());   // (only with held_any off: that learner took the Beetle's body for a shield: it asks for no movement of the hand, and held_any covers unknown swords and shields)
        if (hk >= 0 && slots[1] < 400 && g_held_vb[hk] == d->a[0].base && g_held_placed_frame[hk] + 3 >= renderer_present_count()) return true;   // (the item's draw in the other pass (192-byte constants, another view space: a light's) stays where the game animates it: with the item at the controller that copy is the stray blade in the middle of the view, so it is not drawn)
        if (hk >= 0 && g_held_vb[hk] == d->a[0].base) { float mv[12]; if (!xr_fp_hand_view(hk == 0 ? 1 : 0, mv)) return true; }   // (no hand to hold it, its controller out of sight: what was in it goes too, nothing floats by itself)
        if (hk >= 0 && item_place((uint64_t *)slots, d, hk)) { g_held_placed_frame[hk] = renderer_present_count(), g_held_vb[hk] = d->a[0].base; return false; }
    }
    if (rt_w >= 1000 && is_hand_draw(d)) { g_fp_hand_seen++; g_fp_hand_cnt[d->count == 750] = d->count; }
    if (rt_w >= 1000 && is_hand_draw(d) && !xr_fp_hide_arms()) g_fp_hand_fail[3]++;
    if (rt_w >= 1000 && xr_fp_hide_arms() && is_hand_draw(d) && xr_fp_hands_follow()) {   // his hands: at the controllers, or hidden when no pose is there
        float lp3[3], ly3;
        bool okb = slots[0] && slots[1] >= 28 * 4 && xr_view_player(lp3, &ly3);
        float dmv = okb ? link_dist((const float *)(uintptr_t)slots[0] + 16, lp3) : 1e9f;
        if (dmv < g_fp_hand_dmin) g_fp_hand_dmin = dmv;
        // his hand: its matrix within 200 units of him, OR its vertex buffer where his model's big meshes are (1 MB slack, as the pose replay): the second keeps working if the first compares the wrong spaces
        bool near_mv = dmv < 200.0f, near_vb = own_near(d);
        if (near_vb) g_fp_hand_vbok++;
        {   // the fault that leaves every held thing at the game's place: hand draws, and never one in his model memory
            static uint64_t last; static uint32_t seen, inside; static int said;
            seen++, inside += near_vb;
            uint64_t np = renderer_present_count();
            if (np >= last + 600) {
                if (last && seen > 100 && !inside && said++ < 20) LOG("[fp] FAULT hands: %u hand draws, none in his model memory: hands, sword and items are not at the controllers, present %llu\n", seen, (unsigned long long)np);
                last = np, seen = inside = 0;
            }
        }
        if (!okb) g_fp_hand_fail[5]++;
        else if (!near_mv && !near_vb) g_fp_hand_fail[4]++;
        if (okb && near_vb) {
            if (!near_mv) g_fp_hand_viavb++;
            if (hand_place((uint64_t *)slots, lp3, ly3, d->n ? d->a[0].base : 0, near_mv, d)) { g_fp_hand_placed++; return false; }
            g_hand_hide_override = true;
            bool hid = arm_part_hide(slots, d, lp3);
            g_hand_hide_override = false;
            if (hid) return true;
        }
    }
    if (rt_w >= 1000 && xr_fp_hide_arms()) {
        float lp0[3], ly0;
        if (xr_view_player(lp0, &ly0) && arm_part_hide(slots, d, lp0)) {
            static int said[2];
            int k = d->count != 744 && d->count != 750;
            if (said[k]++ < 3) LOG("[fp] arms: a %u-vertex %s draw within 200 units of Link is not drawn (attr0 fmt %#x, %d attrs, palette %llu bytes)\n", d->count, d->count == 3162 ? "shirt (torso + sleeves)" : k ? "sleeve" : "hand", d->n ? d->a[0].fmt : 0, d->n, (unsigned long long)slots[7]);
            return true;
        }
    }
    if (d->count == 3162) { static int sh; if (sh++ < 6) LOG("[fp] shirt draw seen: rt %u, attrs %d, fmt %#x, indexed %d\n", rt_w, d->n, d->n ? d->a[0].fmt : 0, d->indexed); }
    // What he wears on his back (the sheathed sword, its scabbard and strap, the shield): rigid models of their own archives, so not in his model memory. Their place proves them:
    // within 60 units of his chest bone this same frame (in the same view space). Nothing of the world can be there (the chest is 120 above his feet, inside his own collision).
    // The hands, and whatever was placed at a controller, returned above.
    if (rt_w >= 1000 && xr_fp_hide_head() && !d->indexed && d->n == 4 && d->a[0].fmt == 0x22 && !is_hand_draw(d) && slots[0] && slots[1] >= 28 * 4 && renderer_present_count() <= g_chest_frame + 1) {
        const float *M = (const float *)(uintptr_t)slots[0] + 16;
        float dx = M[3] - g_chest[0], dy = M[7] - g_chest[1], dz = M[11] - g_chest[2];
        if (dx * dx + dy * dy + dz * dz < 60.0f * 60.0f) return true;
    }
    if (rt_w < 1000 || d->n < 2 || d->a[0].fmt != 0x0b) return false;
    // (LARECOMP_SSHD_FP_BODY_OFF_AT=<present frame>: the hiding stops there, a before / after pair in one run)
    static long off_at = -2;
    if (off_at == -2) { const char *e = getenv("LARECOMP_SSHD_FP_BODY_OFF_AT"); off_at = e ? atol(e) : -1; }
    uint64_t now = renderer_present_count();
    if (off_at >= 0 && (long)now >= off_at) return false;
    float lp[3], ly;
    if (!xr_view_player(lp, &ly)) return false;
    BoneSet *bs = bones_of(d, 0);
    if (d->count == 3162 && g_pal_log >= 0 && now >= (uint64_t)g_pal_log && now < (uint64_t)g_pal_log + 2) LOG("[fp] f%llu shirt: bones %s, palette %llu bytes\n", (unsigned long long)now, bs && bs->valid ? "ok" : "NOT available", (unsigned long long)slots[7]);
    if (d->count == 3162) { static int sh; if (sh++ < 6) LOG("[fp] shirt: bone set %s (%d ids)\n", bs && bs->valid ? "ok" : "NOT available", bs ? bs->n : -1); }
    if (!bs || !bs->valid) return false;
    BoneStat st;
    if (!bone_stat(slots, bs, lp, &st)) {
        if (d->count == 3162 && g_pal_log >= 0 && now >= (uint64_t)g_pal_log && now < (uint64_t)g_pal_log + 2) LOG("[fp] f%llu shirt: bone_stat failed (palette %llu bytes, %d ids)\n", (unsigned long long)now, (unsigned long long)slots[7], bs->n);
        static int said;
        if (said++ < 6) LOG("[fp] skinned draw fs %016llx: no main view known yet or no palette (palette size %llu): kept\n", (unsigned long long)fs_hash, (unsigned long long)slots[7]);
        return false;
    }
    // the eye follows his head: the face mesh's (2172 vertices) median bone, in VIEW space (a vector from the camera; xr_fp_head_view turns it into an offset from Link): colour pass only,
    // (the 2-attribute depth pre-pass palettes are in another view), and only a head over him (xr_eh_sample_ok: another character's face mesh is not)
    face_sample(slots, d, bs, lp);
    float hdy = fmaxf(g_head_dy, xr_fp_eye_dy() - 30.0f);   // (the head zone follows the measured eye height: crouching lowers it)
    bool head = st.dy > hdy && st.rad < g_head_r;
    bool arm = false;
    if (head) xr_fp_head_seen(st.dy);
    head = head && own_near(d) && xr_fp_hide_head();   // (skinned by the gate above; in his model memory)
    if (g_fp_log >= 0 && now >= (uint64_t)g_fp_log && now < (uint64_t)g_fp_log + 2) {
        static uint64_t cur; static int n;
        if (cur != now) cur = now, n = 0;
        if (n++ < 120)
            LOG("[fp] f%llu fs %016llx verts %u bones %d (ids %u..%u) dy %.0f (%.0f..%.0f) rad %.0f -> %s\n", (unsigned long long)now, (unsigned long long)fs_hash, d->count, st.nb,
                bs->ids[0], bs->ids[bs->n - 1], st.dy, st.dyr[0], st.dyr[1], st.rad, head ? "HIDE head" : arm ? "HIDE arm" : "keep");
    }
    if (d->count == 3162 && g_pal_log >= 0 && now >= (uint64_t)g_pal_log && now < (uint64_t)g_pal_log + 2) LOG("[fp] f%llu shirt: head %d, arms hidden allowed %d, bone0 near %d\n", (unsigned long long)now, head, xr_fp_hide_arms(), slots[6] ? world_near_link((const float *)(uintptr_t)slots[6], lp, 150.0f) : -1);
    if (head) return true;
    static int mask_on = -1;
    if (mask_on < 0) mask_on = getenv("LARECOMP_SSHD_FP_ARM_MASK") && atoi(getenv("LARECOMP_SSHD_FP_ARM_MASK"));
    // his SHIRT (3162 vertices, rigid skinned fmt 0xb, the 359-bone palette shared with props) carries the sleeves: its arm-like bones are collapsed in a copy of the palette
    bool shirt = false && d->count == 3162 && slots[6] && slots[7] >= 48 && world_near_link((const float *)(uintptr_t)slots[6], lp, 150.0f);
    if ((mask_on || shirt) && xr_fp_hide_arms()) patch_arms((uint64_t *)slots, lp, ly, now, bs, &st, shirt);   // (the draw is kept; its bone palette copy has the arm-like bones of this draw collapsed)
    return false;
}
