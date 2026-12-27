// sshd-quest VR: the first-person eye stays outside SOLID ACTORS too (statues, chests, pots, doors, NPCs, signs). The background line check
// (xr_firstperson.c, cBgS::LineCross) only knows the map's and the moving background's triangles. Solid actors are the game's push colliders:
// every actor with a body registers a "Co" shape (cylinder, sphere, capsule, box) each frame in dCcS (read from cCcS::Set, main+0xfd5f7c):
//   dCcS *  at main+0x2c24548;  +0x2808 cCcD_Obj *co[0x200], +0x5a0c u16 count
//   obj: vtable slot +0x10 = GetShapeAttr(), +0x170 stts, stts +0x38 actor;   shape attr +0x08 = its bounding box (min xyz, max xyz)
// The list is still full when the LookAtCamera hook runs. Only the bounding box is used: a square footprint is taken as an upright cylinder
// (statue, person, pot), any other as a box. Called on the game thread. Off with LARECOMP_SSHD_FP_EYE_SOLID=0;
// LARECOMP_SSHD_FP_SOLID_LOG=<n> lists the shapes around the head every n presents.
#include "xr_solid.h"
#include "xr_firstperson.h"
#include "xr_solid_ray.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"

extern uint64_t renderer_present_count(void);

#define CCS_PTR (MAIN_BASE + 0x2c24548ull)
#define CCS_CO 0x2808
#define CCS_CO_N 0x5a0c
#define OFF_PLAYER 0x1826ad0ull

static int g_on = -1;
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }

static uint64_t shape_of(Cpu *c, uint64_t obj) {
    uint64_t vt = rd64(obj);
    if (vt < MAIN_BASE || vt > MAIN_BASE + 0x4000000ull) return 0;
    Cpu saved = *c;
    c->x[0] = obj;
    guest_call(c, rd64(vt + 0x10));
    uint64_t r = c->x[0];
    *c = saved;
    return gp(r) ? r : 0;
}

// how far from (hx, hz) along the unit (dx, dz) the eye may go (at most want) before it is within `margin` of the box's footprint
static float clear_of(const float *b, float hx, float hz, float dx, float dz, float want, float margin) {
    float ex = 0.5f * (b[3] - b[0]), ez = 0.5f * (b[5] - b[2]), cx = b[0] + ex, cz = b[2] + ez;
    if (fabsf(ex - ez) <= 0.05f * (ex + ez)) {   // round
        float r = ex + margin, mx = hx - cx, mz = hz - cz, along = mx * dx + mz * dz, out = mx * mx + mz * mz - r * r;
        if (along >= 0.0f) return want;          // going away from it
        if (out <= 0.0f) return 0.0f;            // the head is already that close
        float disc = along * along - out;
        return disc <= 0.0f ? want : fminf(want, -along - sqrtf(disc));
    }
    float lo[2] = {b[0] - margin, b[2] - margin}, hi[2] = {b[3] + margin, b[5] + margin}, o[2] = {hx, hz}, d[2] = {dx, dz}, t0 = -1e9f, t1 = 1e9f;
    for (int k = 0; k < 2; k++) {
        if (fabsf(d[k]) < 1e-5f) { if (o[k] < lo[k] || o[k] > hi[k]) return want; continue; }
        float a = (lo[k] - o[k]) / d[k], c = (hi[k] - o[k]) / d[k];
        t0 = fmaxf(t0, fminf(a, c)), t1 = fminf(t1, fmaxf(a, c));
    }
    if (t1 < t0 || t1 <= 0.0f) return want;
    if (t0 <= 0.0f)   // the head is within the margin: forward is only fine when it leads out by the nearer side
        return dx * (hx - cx) + dz * (hz - cz) >= 0.0f ? want : 0.0f;
    return fminf(want, t0);
}

// Puts Link at a place (test aids only: FP_GOTO and the push probe, xr_fp_probe.c): every copy of his position moves with him.
void xr_solid_goto(uint64_t link, const float p[3], float view_deg, float body_deg) {
    static const int SPOTS[] = {0x144, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4, 0x200};   // (every copy of his position: sword_probe's list)
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = p[k] - ((float *)(uintptr_t)(link + 0x144))[k];
    for (unsigned q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) for (int k = 0; k < 3; k++) ((float *)(uintptr_t)(link + (uint64_t)SPOTS[q]))[k] += d[k];
    for (int k = 0; k < 3; k++) ((float *)(uintptr_t)(link + 0x210))[k] += d[k], ((float *)(uintptr_t)(link + 0x220))[k] += d[k], ((float *)(uintptr_t)(MAIN_BASE + 0x1829a30ull))[k] += d[k];
    *(volatile int16_t *)(uintptr_t)(link + 0x13e) = (int16_t)lroundf(remainderf(body_deg, 360.0f) * 32768.0f / 180.0f);
    xr_fp_set_view_heading(view_deg * 3.14159265f / 180.0f);
}

// Test aids for the eye's surroundings (off unless set):
//   LARECOMP_SSHD_FP_ACTORS=<presents>  that long after the world loads, list the statues, chests, doors, pots, signs and people with their place
//   LARECOMP_SSHD_FP_GOTO=<presents>:<x>:<y>:<z>:<view deg>[:<his yaw deg>][/...]  that long after the world loads, put Link there, looking that way (and facing it, or his own yaw)
static void test_aids(uint64_t now) {
    static int on = -1;
    static long list_at;
    static struct { long at; float p[3], h, body; bool done; } go[12];
    static int ngo;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SSHD_FP_ACTORS"), *g = getenv("LARECOMP_SSHD_FP_GOTO");
        list_at = e ? atol(e) : 0;
        while (g && *g && ngo < 12) {
            int k = sscanf(g, "%ld:%f:%f:%f:%f:%f", &go[ngo].at, &go[ngo].p[0], &go[ngo].p[1], &go[ngo].p[2], &go[ngo].h, &go[ngo].body);
            if (k < 5) break;
            if (k < 6) go[ngo].body = go[ngo].h;
            ngo++; g = strchr(g, '/'); if (g) g++;
        }
        on = list_at > 0 || ngo;
    }
    if (!on) return;
    extern uint64_t autoload_t0(void);
    uint64_t t0 = autoload_t0(), link = rd64(MAIN_BASE + OFF_PLAYER);
    if (!t0 || now < t0 || !gp(link)) return;
    long t = (long)(now - t0);
    for (int i = 0; i < ngo; i++) {
        if (go[i].done || t < go[i].at) continue;
        go[i].done = true;
        xr_solid_goto(link, go[i].p, go[i].h, go[i].body);
        LOG("[solid] GOTO %d: Link at %.0f %.0f %.0f heading %.0f\n", i, go[i].p[0], go[i].p[1], go[i].p[2], go[i].h);
    }
    if (list_at > 0 && t >= list_at) {
        list_at = 0;
        uint64_t node = link + 0x40;
        for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(node + 8); if (!gp(prev)) break; node = prev; }
        for (int i = 0; i < 8192 && gp(node); i++, node = rd64(node)) {
            uint64_t a = rd64(node + 16);
            if (!gp(a) || *(volatile uint8_t *)(uintptr_t)(a + 0x12) != 1) continue;
            unsigned pr = *(volatile uint16_t *)(uintptr_t)(a + 0x10);
            bool npc = pr >= 0xd0 && pr < 0x150, thing = pr == 0x216 || pr == 0x1e8 || pr == 0xcd || pr == 0xcc || pr == 0x23 || pr == 0x22 || pr == 0x9c || pr == 0x1f0 || pr == 0x1ae;
            if (!npc && !thing) continue;
            const float *ap = (const float *)(uintptr_t)(a + 0x144);
            LOG("[solid] actor profile %04x at %.0f %.0f %.0f yaw %.0f deg (%.0f from Link)\n", pr, ap[0], ap[1], ap[2], *(volatile int16_t *)(uintptr_t)(a + 0x13e) * 180.0f / 32768.0f,
                hypotf(ap[0] - ((float *)(uintptr_t)(link + 0x144))[0], ap[2] - ((float *)(uintptr_t)(link + 0x144))[2]));
        }
    }
}

// Moves the eye point p out to `margin` from every solid shape around it (round footprints radially, boxes by the nearest side).
void xr_solid_test_tick(void) { test_aids(renderer_present_count()); }   // (FP_GOTO also while the view is third person: in the water the push below is not called)
void xr_solid_push(void *cpu, float p[3], float margin) {
    Cpu *c = cpu;
    uint64_t ccs = rd64(CCS_PTR);
    if (!g_on || !c || !gp(ccs)) return;
    uint64_t n = *(volatile uint16_t *)(uintptr_t)(ccs + CCS_CO_N);
    if (n > 0x200) return;
    uint64_t link = rd64(MAIN_BASE + OFF_PLAYER);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t o = rd64(ccs + CCS_CO + i * 8);
        if (!gp(o)) continue;
        uint64_t stts = rd64(o + 0x170), actor = gp(stts) ? rd64(stts + 0x38) : 0;
        if (actor && actor == link) continue;
        uint64_t attr = shape_of(c, o);
        if (!attr) continue;
        const float *b = (const float *)(uintptr_t)(attr + 8);
        if (!(b[3] > b[0] && b[5] > b[2] && b[3] - b[0] < 3000.0f && b[5] - b[2] < 3000.0f)) continue;
        if (p[0] < b[0] - margin || p[0] > b[3] + margin || p[2] < b[2] - margin || p[2] > b[5] + margin || b[1] > p[1] + 15.0f || b[4] < p[1] - 20.0f) continue;
        float ex = 0.5f * (b[3] - b[0]), ez = 0.5f * (b[5] - b[2]), mx = p[0] - (b[0] + ex), mz = p[2] - (b[2] + ez);
        if (fabsf(ex - ez) <= 0.05f * (ex + ez)) {
            float l = sqrtf(mx * mx + mz * mz), r = ex + margin;
            if (l < r && l > 1e-3f) p[0] += mx / l * (r - l), p[2] += mz / l * (r - l);
        } else {
            float ox = ex + margin - fabsf(mx), oz = ez + margin - fabsf(mz);
            if (ox > 0 && oz > 0) { if (ox < oz) p[0] += mx < 0 ? -ox : ox; else p[2] += mz < 0 ? -oz : oz; }
        }
    }
}

// The aim ring's actors. A shot does not meet the push shapes above: the game tests its attack collider against the TARGET shapes
// (cCcS::Set, main+0xfd5f7c: dCcS +0x1008 obj *tg[0x300], +0x5a0a u16 count; obj +0xb4 the attack types it takes, +0xb8 bit 0 = on, bits
// 1..5 = groups; the test at main+0xfd425c). Those shapes are the ray's: which of them, by what the aiming action shoots (xr_shot_of,
// xr_shot_meets: the arrow, pellet, Beetle and claw each have their own type). Their geometry is in the shape attribute; which kind it is:
// its "make the bounding box" method (vtable +0x80).
#define CCS_AT 0x8
#define CCS_AT_N 0x5a08
#define CCS_TG 0x1008
#define CCS_TG_N 0x5a0a
#define TG_TYPES 0xb4
#define TG_PRM 0xb8
#define KIND_CYL 0xfc8be0ull
#define KIND_SPH 0xfc9424ull
#define KIND_CPS 0xfc7f84ull
static struct { XrHitShape s; uint16_t profile; uint32_t types, prm; } g_tg[0x300];
static int g_ntg;
static uint64_t g_tg_frame, g_tg_asked;
static bool hit_shape(uint64_t attr, XrHitShape *s) {
    uint64_t vt = rd64(attr);
    if (vt < MAIN_BASE || vt > MAIN_BASE + 0x4000000ull) return false;
    uint64_t kind = rd64(vt + 0x80) - MAIN_BASE;
    const float *g = (const float *)(uintptr_t)(attr + 0x38);
    int nf;
    if (kind == KIND_SPH) s->kind = XR_HIT_SPHERE, memcpy(s->a, g, 12), s->r = g[3], s->h = fmaxf(g[4], 1.0f), nf = 5;
    else if (kind == KIND_CYL) s->kind = XR_HIT_CYLINDER, memcpy(s->a, g, 12), s->r = g[3], s->h = g[4], nf = 5;
    else if (kind == KIND_CPS) s->kind = XR_HIT_CAPSULE, memcpy(s->a, g, 12), memcpy(s->b, g + 3, 12), s->r = g[6], s->h = 0, nf = 7;
    else return false;   // (triangles: left out, the ring then goes on to what is behind)
    for (int k = 0; k < nf; k++) if (!(fabsf(g[k]) < 1e7f)) return false;
    return s->r > 0.0f && s->r < 2000.0f;
}
// (LARECOMP_SSHD_CLAW_LOG=1: each kind of attack collider the game holds, once: whose, its type and "against whom" bits; to check xr_shot_of)
static void log_attacks(uint64_t ccs) {
    static int on = -1, said;
    static uint64_t seen[64];
    if (on < 0) on = getenv("LARECOMP_SSHD_CLAW_LOG") != 0;
    if (!on) return;
    uint64_t n = *(volatile uint16_t *)(uintptr_t)(ccs + CCS_AT_N);
    if (n > 0x200) return;
    for (uint64_t i = 0; i < n && said < 64; i++) {
        uint64_t o = rd64(ccs + CCS_AT + i * 8);
        if (!gp(o)) continue;
        uint64_t stts = rd64(o + 0x170), actor = gp(stts) ? rd64(stts + 0x38) : 0;
        unsigned profile = gp(actor) ? *(volatile uint16_t *)(uintptr_t)(actor + 0x10) : 0;
        uint32_t types = *(volatile uint32_t *)(uintptr_t)(o + 0x3c), prm = *(volatile uint32_t *)(uintptr_t)(o + 0x40);
        uint64_t key = (uint64_t)profile << 48 | (uint64_t)types << 8 | (prm & 0x3f);
        int k = 0;
        while (k < said && seen[k] != key) k++;
        if (k < said) continue;
        seen[said++] = key;
        LOG("[xr_aim] attack collider of profile %04x: type %#x, parameters %#x (%d target shapes)\n", profile, types, prm, g_ntg);
    }
}
// (LARECOMP_SSHD_CLAW_LOG=1: every 600 presents the target shapes a shot can meet, nearest first 24, with their places: what to aim a test at)
static void log_targets(uint64_t now, uint64_t link) {
    static int on = -1;
    static uint64_t next;
    if (on < 0) on = getenv("LARECOMP_SSHD_CLAW_LOG") != 0;
    if (!on || now < next || !gp(link)) return;
    next = now + 600;
    const float *lp = (const float *)(uintptr_t)(link + 0x144);
    static uint8_t done[0x300];
    memset(done, 0, sizeof done);
    for (int n = 0; n < 24; n++) {
        int best = -1; float bd = 1e30f;
        for (int i = 0; i < g_ntg; i++) { float dx = g_tg[i].s.a[0] - lp[0], dz = g_tg[i].s.a[2] - lp[2], d = dx * dx + dz * dz; if (!done[i] && d < bd) bd = d, best = i; }
        if (best < 0) break;
        done[best] = 1;
        const XrHitShape *s = &g_tg[best].s;
        LOG("[xr_aim] target f%llu profile %04x kind %d at %.0f %.0f %.0f radius %.0f height %.0f, %.0f from Link (at %.0f %.0f %.0f)\n", (unsigned long long)now,
            g_tg[best].profile, s->kind, (double)s->a[0], (double)s->a[1], (double)s->a[2], (double)s->r, (double)s->h, (double)sqrtf(bd), (double)lp[0], (double)lp[1], (double)lp[2]);
    }
}
// (LARECOMP_SSHD_CLAW_LOG=1: each target collider of a kind of actor once, taken or not: why the ring stops on it or goes through it)
static void log_tg_raw(Cpu *c, uint64_t o, uint32_t prm, uint32_t types, uint64_t now) {
    static int on = -1, said;
    static uint64_t seen[128];
    if (on < 0) on = getenv("LARECOMP_SSHD_CLAW_LOG") != 0;
    if (!on || said >= 128) return;
    uint64_t stts = rd64(o + 0x170), actor = gp(stts) ? rd64(stts + 0x38) : 0;
    unsigned profile = gp(actor) ? *(volatile uint16_t *)(uintptr_t)(actor + 0x10) : 0;
    uint64_t key = (uint64_t)profile << 48 | (uint64_t)types << 16 | (prm & 0xffff);
    for (int k = 0; k < said; k++) if (seen[k] == key) return;
    seen[said++] = key;
    uint64_t attr = shape_of(c, o), vt = attr ? rd64(attr) : 0;
    uint64_t kind = vt >= MAIN_BASE && vt < MAIN_BASE + 0x4000000ull ? rd64(vt + 0x80) - MAIN_BASE : 0;
    const float *g = attr ? (const float *)(uintptr_t)(attr + 0x38) : NULL;
    XrShot sh;
    int meets = 0;
    for (unsigned a = 0x45; a <= 0x5f; a++) if (xr_shot_of(a, &sh) && xr_shot_meets(sh.type, sh.prm, types, prm)) meets |= a == 0x45 ? 1 : a == 0x46 ? 2 : a == 0x5f ? 4 : 8;
    LOG("[xr_aim] tg f%llu profile %04x types %#x parameters %#x (met by: arrow %d pellet %d Beetle %d claw %d) shape method main+%#llx at %.0f %.0f %.0f r %.0f\n", (unsigned long long)now, profile, types, prm,
        meets & 1, meets >> 1 & 1, meets >> 2 & 1, meets >> 3 & 1, (unsigned long long)kind, g ? (double)g[0] : 0, g ? (double)g[1] : 0, g ? (double)g[2] : 0, g ? (double)g[3] : 0);
}
void xr_solid_snapshot(void *cpu) {
    Cpu *c = cpu;
    uint64_t now = renderer_present_count(), ccs = rd64(CCS_PTR);
    if (!c || !g_tg_asked || now > g_tg_asked + 30 || !gp(ccs)) return;   // (only while a hand aims)
    uint64_t n = *(volatile uint16_t *)(uintptr_t)(ccs + CCS_TG_N), link = rd64(MAIN_BASE + OFF_PLAYER);
    if (n > 0x300) return;
    int k = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t o = rd64(ccs + CCS_TG + i * 8);
        if (!gp(o)) continue;
        uint32_t prm = *(volatile uint32_t *)(uintptr_t)(o + TG_PRM), types = *(volatile uint32_t *)(uintptr_t)(o + TG_TYPES);
        log_tg_raw(c, o, prm, types, now);
        if (!(prm & 1u) || !(prm & 0x3eu) || !types) continue;
        uint64_t stts = rd64(o + 0x170), actor = gp(stts) ? rd64(stts + 0x38) : 0;
        if (!actor || actor == link) continue;
        uint64_t attr = shape_of(c, o);
        if (!attr || !hit_shape(attr, &g_tg[k].s)) continue;
        g_tg[k].types = types, g_tg[k].prm = prm;
        g_tg[k++].profile = gp(actor) ? *(volatile uint16_t *)(uintptr_t)(actor + 0x10) : 0;
    }
    g_ntg = k, g_tg_frame = now;
    log_attacks(ccs);
    log_targets(now, link);
}
float xr_solid_ray(const float o[3], const float d[3], float max, uint32_t action) {
    static int on = -1, said;
    static uint16_t last;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_VR_AIM_ACTORS"); on = !(e && atoi(e) == 0); }
    if (!on) return max;
    uint64_t now = renderer_present_count();
    g_tg_asked = now ? now : 1;
    if (now > g_tg_frame + 5) return max;
    int which = -1;
    XrShot shot;
    if (!xr_shot_of(action, &shot)) return max;
    for (int i = 0; i < g_ntg; i++) {
        if (!xr_shot_meets(shot.type, shot.prm, g_tg[i].types, g_tg[i].prm)) continue;
        float t = xr_ray_shape(&g_tg[i].s, o, d, max);
        if (t < max) max = t, which = i;
    }
    if (which >= 0 && g_tg[which].profile != last && said < 30) {
        const XrHitShape *s = &g_tg[which].s;
        said++, last = g_tg[which].profile;
        LOG("[xr_aim] ring on the hit shape of profile %04x: kind %d at %.0f %.0f %.0f, radius %.0f, height %.0f, %.0f from the hand\n", last, s->kind,
            (double)s->a[0], (double)s->a[1], (double)s->a[2], (double)s->r, (double)s->h, (double)max);
    }
    return max;
}

float xr_solid_reach(void *cpu, const float hd[3], const float dir[3], float want, float margin) {
    static int slog;
    if (g_on < 0) {
        const char *e = getenv("LARECOMP_SSHD_FP_EYE_SOLID");
        g_on = !(e && atoi(e) == 0);
        e = getenv("LARECOMP_SSHD_FP_SOLID_LOG");
        slog = e ? atoi(e) : 0;
    }
    test_aids(renderer_present_count());
    Cpu *c = cpu;
    if (!g_on || !c || want <= 0.0f) return want;
    uint64_t ccs = rd64(CCS_PTR);
    if (!gp(ccs)) return want;
    uint64_t n = *(volatile uint16_t *)(uintptr_t)(ccs + CCS_CO_N);
    if (n > 0x200) return want;
    static uint64_t last_log;
    uint64_t now = renderer_present_count();
    int log = slog && now >= last_log + (uint64_t)slog;
    if (log) last_log = now;
    uint64_t link = rd64(MAIN_BASE + OFF_PLAYER);
    float reach = want + margin + 8.0f, got = want;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t o = rd64(ccs + CCS_CO + i * 8);
        if (!gp(o)) continue;
        uint64_t stts = rd64(o + 0x170), actor = gp(stts) ? rd64(stts + 0x38) : 0;
        if (actor && actor == link) continue;
        uint64_t attr = shape_of(c, o);
        if (!attr) continue;
        const float *b = (const float *)(uintptr_t)(attr + 8);
        if (!(b[3] > b[0] && b[5] > b[2] && b[3] - b[0] < 3000.0f && b[5] - b[2] < 3000.0f)) continue;
        if (b[0] > hd[0] + reach || b[3] < hd[0] - reach || b[2] > hd[2] + reach || b[5] < hd[2] - reach) continue;
        if (b[1] > hd[1] + 15.0f || b[4] < hd[1] - 30.0f) continue;   // wholly above the eye or well under it
        float d = clear_of(b, hd[0], hd[2], dir[0], dir[2], got, margin);
        if (log)
            LOG("[solid] f%llu near: profile %04x box %.0f %.0f %.0f .. %.0f %.0f %.0f, head %.0f %.0f %.0f: eye forward %.1f -> %.1f\n", (unsigned long long)now,
                gp(actor) ? *(volatile uint16_t *)(uintptr_t)(actor + 0x10) : 0, b[0], b[1], b[2], b[3], b[4], b[5], hd[0], hd[1], hd[2], got, d);
        got = d;
    }
    if (got < want) { static int said; if (said++ < 40) LOG("[solid] f%llu solid actor ahead of the eye: forward %.1f -> %.1f\n", (unsigned long long)now, want, got); }
    return got;
}
