// VR sword hits (first person): what Link's slash colliders do during a swing, and the fixes that make a swing in the VR view connect. See sshd/docs/vr-sword.md "Hits".
// Link's update (dAcPy_c execute, main+0xab7cf4, called through his vtable) is wrapped; everything here runs on the game thread right after it.
//   LARECOMP_SSHD_HITS_LOG=<n>: log (at most n lines) per update of a swing: his position / yaw, the view heading and eye, the three attack capsules (Link +0x12c8, 0x1f0 apart:
//   word 0 bit 0 = attack on, +0x0c direction bit, +0x0e angle, ends +0x178 / +0x184), whether the collision manager (main+0x2c24548) holds them this update, and which words of
//   collider 0 changed; at the start of every swing, the actors within 400 units (profile, place relative to the view).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"

extern uint64_t renderer_present_count(void);
extern bool xr_fp_view_heading(float *h);
extern void xr_fp_cam_pos(float pos[3]);

#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define PLAYER_UPDATE (MAIN_BASE + 0xab7cf4ull)
#define CC_MANAGER_REF (MAIN_BASE + 0x2c24548ull)
#define CC_AT_COUNT 0x5a08
#define COL 0x12c8
#define COL_OBJ 0x1288
#define COL_STRIDE 0x1f0
#define L_ACTION 0x468
#define L_SLASH 0x41e

static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint16_t rd16(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static float *fp(uint64_t a) { return (float *)(uintptr_t)a; }

static int g_log, g_lines;

static int registered(uint64_t pl, int *total) {
    uint64_t m = rd64(CC_MANAGER_REF);
    int mask = 0;
    *total = 0;
    if (!gp(m)) return 0;
    unsigned n = rd16(m + CC_AT_COUNT);
    *total = (int)n;
    for (unsigned i = 0; i < n && i < 0x200; i++) {
        uint64_t p = rd64(m + 8 + 8 * (uint64_t)i);
        for (int k = 0; k < 3; k++) if (p == pl + COL_OBJ + COL_STRIDE * (uint64_t)k) mask |= 1 << k;
    }
    return mask;
}

static void census(uint64_t pl, float range, const char *why) {
    float *lp = fp(pl + 0x144), vh = 0;
    bool fpv = xr_fp_view_heading(&vh);
    if (!fpv) vh = (float)(int16_t)rd16(pl + 0x13e) * 3.14159265f / 32768.0f;
    uint64_t n = pl + 0x40;
    for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(n + 8); if (!gp(prev)) break; n = prev; }
    int shown = 0;
    for (int i = 0; i < 8192 && gp(n) && shown < 40; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!gp(a) || a == pl) continue;
        float *ep = fp(a + 0x144);
        float dx = ep[0] - lp[0], dz = ep[2] - lp[2], d = sqrtf(dx * dx + dz * dz);
        if (!(d < range)) continue;
        float fwd = dx * sinf(vh) + dz * cosf(vh), right = -dx * cosf(vh) + dz * sinf(vh);
        shown++;
        LOG("[hits] f%llu %s: actor profile %#x id %u at %.0f %.0f %.0f: %.0f away, %.0f ahead / %.0f right of the view, dy %.0f, hp %u, yaw %d\n", (unsigned long long)renderer_present_count(), why,
            rd16(a + 0x10), rd16(a + 0x136), (double)ep[0], (double)ep[1], (double)ep[2], (double)d, (double)fwd, (double)right, (double)(ep[1] - lp[1]), rd16(a + 0x42e), (int)(int16_t)rd16(a + 0x13e));
        if (rd16(a + 0x10) == 0x243)   // a training log (dAcOsliceLog_c): its collider is at +0x4b8; +0xc2 of it = the slash directions it BLOCKS (cCcS main+0xfd4a58: attack direction & mask -> "guarded", no cut)
            LOG("[hits]   log id %u: blocked directions %#x, hit flags %#x, type %u, flags %u %u\n", rd16(a + 0x136), rd16(a + 0x57a), rd32(a + 0x568), rd8(a + 0x878), rd8(a + 0x87a), rd8(a + 0x87c));
    }
}

// LARECOMP_SSHD_HITS_GOTO=<frames after the world load>,<profile hex>,<actor id or -1 = the nearest>,<dist>[,<side deg>][/...]: a test aid. At that frame Link is put <dist> units in FRONT of that actor
// (along the actor's own yaw, turned by <side>) and the first-person view is turned to face it. (The older probe aids put him along the view heading, which is the SIDE of a training log:
// a log only cuts from where its painted line faces.) Up to 6 entries.
extern void xr_fp_test_base(float heading);
static const char *state_name(uint64_t v);
static bool enemy_hidden(uint64_t a) {   // an enemy waiting to spring out (state WakidasiWait: not drawn, not there yet) is no target
    for (uint64_t o = 0x430; o < 0x2400; o += 8) { const char *n = state_name(rd64(a + o)); if (n) return !strncmp(n, "Wakidasi", 8); }
    return false;
}
static void goto_aid(uint64_t pl) {
    static struct { long frame, id; unsigned prof; float dist, side; bool done; } G[6];
    static int ng = -1;
    static uint64_t first;
    extern uint64_t autoload_t0(void);
    if (ng < 0) {
        ng = 0;
        const char *e = getenv("LARECOMP_SSHD_HITS_GOTO");
        while (e && *e && ng < 6) {
            G[ng].side = 0;
            if (sscanf(e, "%ld,%x,%ld,%f,%f", &G[ng].frame, &G[ng].prof, &G[ng].id, &G[ng].dist, &G[ng].side) >= 4) ng++;
            e = strchr(e, '/');
            if (e) e++;
        }
    }
    if (!ng) return;
    uint64_t f = renderer_present_count();
    if (autoload_t0() && !first) first = f;
    if (!first) return;
    for (int g = 0; g < ng; g++) {
        if (G[g].done || f < first + (uint64_t)G[g].frame) continue;
        G[g].done = true;
        float *lp = fp(pl + 0x144), best = 1e18f;
        uint64_t ba = 0, n = pl + 0x40;
        for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(n + 8); if (!gp(prev)) break; n = prev; }
        for (int i = 0; i < 8192 && gp(n); i++, n = rd64(n)) {
            uint64_t a = rd64(n + 16);
            if (!gp(a) || rd16(a + 0x10) != G[g].prof || (G[g].id >= 0 && rd16(a + 0x136) != (uint16_t)G[g].id)) continue;
            if (G[g].prof != 0x243 && (rd16(a + 0x42e) == 0 || rd8(a + 0x12) != 1 || rd8(a + 0x13) != 0 || enemy_hidden(a))) continue;   // (enemies: a live one)
            float *ep = fp(a + 0x144), d = (ep[0] - lp[0]) * (ep[0] - lp[0]) + (ep[2] - lp[2]) * (ep[2] - lp[2]);
            if (d < best) best = d, ba = a;
        }
        if (!ba) { LOG("[hits] f%llu GOTO: no actor of profile %#x id %ld\n", (unsigned long long)f, G[g].prof, G[g].id); continue; }
        float *ep = fp(ba + 0x144), ya = (float)(int16_t)rd16(ba + 0x13e) * 3.14159265f / 32768.0f + G[g].side * 3.14159265f / 180.0f;
        float to[3] = {ep[0] + sinf(ya) * G[g].dist, ep[1] + 5.0f, ep[2] + cosf(ya) * G[g].dist}, d3[3];
        static const int SPOTS[] = {0x144, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};   // (his position and its copies: the sword probe's list)
        static const int MT[3] = {0x200, 0x210, 0x220};
        for (int k = 0; k < 3; k++) d3[k] = to[k] - lp[k];
        for (unsigned q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) { float *v = fp(pl + (uint64_t)SPOTS[q]); for (int k = 0; k < 3; k++) v[k] += d3[k]; }
        for (int k = 0; k < 3; k++) *fp(pl + (uint64_t)MT[k]) += d3[k], fp(MAIN_BASE + 0x1829a30ull)[k] += d3[k];
        float h = atan2f(-sinf(ya), -cosf(ya));
        *(volatile int16_t *)(uintptr_t)(pl + 0x13e) = (int16_t)lroundf(h / 3.14159265f * 32768.0f);
        xr_fp_test_base(h);
        LOG("[hits] f%llu GOTO: Link put at %.0f %.0f %.0f, %.0f units in front of actor profile %#x id %u (at %.0f %.0f %.0f, yaw %.1f), view turned to %.1f deg\n", (unsigned long long)f, (double)to[0], (double)to[1], (double)to[2],
            (double)G[g].dist, G[g].prof, rd16(ba + 0x136), (double)ep[0], (double)ep[1], (double)ep[2], (double)(ya * 57.29578f), (double)(h * 57.29578f));
    }
}

// LARECOMP_SSHD_HITS_FINISH_AT=<frames after the world load>: a test aid for the Fatal Blow's INPUT. From that frame on, the actor Link's attention is on (+0x6a18) has its "can be finished"
// bit (+0x428 bit 0) held on, as a knocked-down enemy sets it itself. The game then offers the Fatal Blow (prompt code at Link +0x63a8, +0x454 bit 0x80000) and its spin-attack start
// (main+0xa6e080) goes to the Fatal Blow (main+0xa6e884, actions 0x60 / 0x61) instead of the spin (0x30). The enemy's own knock-down is NOT tested by this.
static void finish_aid(uint64_t pl) {
    static long at = -2;
    static uint64_t first;
    extern uint64_t autoload_t0(void);
    if (at == -2) { const char *e = getenv("LARECOMP_SSHD_HITS_FINISH_AT"); at = e ? atol(e) : -1; }
    if (at < 0) return;
    uint64_t f = renderer_present_count(), tg = rd64(pl + 0x6a18);
    if (autoload_t0() && !first) first = f;
    if (!first || f < first + (uint64_t)at || !gp(tg) || rd8(tg + 0x1aa) != 1) return;
    if (!(rd8(tg + 0x428) & 1)) { static int said; if (said++ < 8) LOG("[hits] f%llu FINISH aid: the target (profile %#x)'s can-be-finished bit set by the test\n", (unsigned long long)f, rd16(tg + 0x10)); }
    *(volatile uint8_t *)(uintptr_t)(tg + 0x428) |= 1;
}

// The state of the enemy his attention is on (or the nearest Bokoblin-family enemy within 500 units), by name: the actor's state manager holds a pointer to a StateID object
// {vtable, name, ...} whose name reads "<class>::StateID_<state>". The offset is found by scanning the actor once; every change is a line (with its health and can-be-finished bit).
static const char *state_name(uint64_t v) {
    if (!gp(v) || v < MAIN_BASE || v >= MAIN_BASE + 0x6000000ull) return NULL;
    uint64_t nm = rd64(v + 8);
    if (nm < MAIN_BASE + 0x1300000ull || nm >= MAIN_BASE + 0x1400000ull) return NULL;
    const char *c = (const char *)(uintptr_t)nm, *q = strstr(c, "::StateID_");
    return q && q - c < 40 ? q + 10 : NULL;
}
static void enemy_state(uint64_t pl) {
    static uint64_t cur, off;
    static char last[48];
    static uint32_t lhp = 0xffffffffu, lfl;
    static int lines;
    uint64_t tg = rd64(pl + 0x6a18);
    if (cur && off && rd8(cur + 0x12) == 1 && rd16(cur + 0x42e) == 0 && state_name(rd64(cur + off)) && !strncmp(last, "Fail", 4)) tg = cur;   // (a dying enemy is followed to its end)
    if (!gp(tg)) {
        float *lp = fp(pl + 0x144), best = 900.0f * 900.0f;
        uint64_t n = pl + 0x40;
        for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(n + 8); if (!gp(prev)) break; n = prev; }
        for (int i = 0; i < 8192 && gp(n); i++, n = rd64(n)) {
            uint64_t a = rd64(n + 16);
            unsigned pr = gp(a) ? rd16(a + 0x10) : 0;
            if (!(pr == 0x17e || pr == 0x17f || pr == 0x184 || pr == 0x171 || pr == 0x167 || pr == 0xc1 || pr == 0x169) || rd8(a + 0x12) != 1) continue;
            float *ep = fp(a + 0x144), d = (ep[0] - lp[0]) * (ep[0] - lp[0]) + (ep[2] - lp[2]) * (ep[2] - lp[2]);
            if (d < best) best = d, tg = a;
        }
    }
    if (!gp(tg) || lines > 400) return;
    if (tg != cur) {
        cur = tg, off = 0, last[0] = 0;
        for (uint64_t o = 0x430; o < 0x2400; o += 8) if (state_name(rd64(tg + o))) { off = o; break; }
    }
    if (!off) return;
    const char *nm = state_name(rd64(tg + off));
    uint32_t hp = rd16(tg + 0x42e), fl = rd32(tg + 0x428);
    if (nm && (strncmp(nm, last, sizeof last - 1) || hp != lhp || fl != lfl)) {
        float *lp = fp(pl + 0x144), *ep = fp(tg + 0x144);
        lines++;
        LOG("[hits] f%llu enemy %#x #%u state %s hp %u flags %#x (can be finished %u), %.0f from Link, his action %#x offer %#x\n", (unsigned long long)renderer_present_count(), rd16(tg + 0x10), rd16(tg + 0x136), nm, hp, fl, fl & 1,
            (double)sqrtf((ep[0] - lp[0]) * (ep[0] - lp[0]) + (ep[2] - lp[2]) * (ep[2] - lp[2])), rd32(pl + L_ACTION), rd32(pl + 0x454) & 0x80000u);
        snprintf(last, sizeof last, "%s", nm), lhp = hp, lfl = fl;
    }
}

static void after_update(uint64_t pl) {
    static uint32_t prev_act = 0xffffffffu;
    static int tail;
    static uint32_t prev_w[COL_STRIDE / 4];
    static bool have;
    uint32_t act = rd32(pl + L_ACTION);
    bool swing = act == 0x6d || act == 0x30 || act == 0x33 || act == 0x31 || act == 0x32;
    if (swing) tail = 3; else if (tail > 0) tail--;
    {   // a census once after the world loads, then at each swing start
        static uint64_t first; static int did;
        extern uint64_t autoload_t0(void);
        uint64_t t0 = autoload_t0(), f = renderer_present_count();
        if (t0 && !first) first = f;
        if (first && !did && f >= first + 200) { did = 1; census(pl, 3000.0f, "world"); }
    }
    if (swing && act != prev_act && (act == 0x6d || act == 0x30) && g_lines < g_log) census(pl, 450.0f, "swing start");
    {   // new actors near him (a Skyward Strike's beam, a cut log's halves), his target and the game's "finish it" offer: lines as they change
        static uint64_t seen[4096], first2;
        static int nl, tl;
        uint64_t f = renderer_present_count();
        static uint64_t fly[8], flyf[8];   // (research: where the newest actors near him go, e.g. the Skyward Strike's beam)
        static int nfl;
        for (int i = 0; i < nfl; i++)
            if (f > flyf[i] && f <= flyf[i] + 40 && (f - flyf[i]) % 4 == 0 && gp(fly[i])) { const float *ep = fp(fly[i] + 0x144), *lp2 = fp(pl + 0x144), *ln = fp(pl + 0x66e4);
                LOG("[hits] f%llu flying profile %#x from Link %.0f %.0f %.0f, the game's blade tip %.0f %.0f %.0f base %.0f %.0f %.0f (from Link)\n", (unsigned long long)f, rd16(fly[i] + 0x10), ep[0] - lp2[0], ep[1] - lp2[1], ep[2] - lp2[2],
                    ln[0] - lp2[0], ln[1] - lp2[1], ln[2] - lp2[2], ln[3] - lp2[0], ln[4] - lp2[1], ln[5] - lp2[2]); }
        extern uint64_t autoload_t0(void);
        if (autoload_t0() && !first2) first2 = f;
        bool report = first2 && f > first2 + 300;
        float *lp = fp(pl + 0x144);
        uint64_t n = pl + 0x40;
        for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(n + 8); if (!gp(prev)) break; n = prev; }
        for (int i = 0; i < 8192 && gp(n); i++, n = rd64(n)) {
            uint64_t a = rd64(n + 16);
            if (!gp(a)) continue;
            uint64_t key = a ^ ((uint64_t)rd32(a + 4) << 40);   // (the address and its unique id word: a reused address is a new actor)
            unsigned h = (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 52);
            bool known = false;
            for (int k = 0; k < 8; k++) { unsigned q = (h + (unsigned)k) & 4095; if (seen[q] == key) { known = true; break; } if (!seen[q]) { seen[q] = key; break; } }
            if (known || !report || nl >= 120) continue;
            float *ep = fp(a + 0x144);
            float d = sqrtf((ep[0] - lp[0]) * (ep[0] - lp[0]) + (ep[2] - lp[2]) * (ep[2] - lp[2]));
            if (d < 900.0f) { nl++; LOG("[hits] f%llu NEW actor profile %#x at %.0f %.0f %.0f, %.0f from Link (his action %#x)\n", (unsigned long long)f, rd16(a + 0x10), (double)ep[0], (double)ep[1], (double)ep[2], (double)d, act);
                if (getenv("LARECOMP_SSHD_FX_LOG") && nfl < 8) fly[nfl] = a, flyf[nfl++] = f; }
        }
        static uint64_t ptg = 1;
        static uint32_t pfin = 0xffffffffu, ptf = 0xffffffffu;
        uint64_t tg = rd64(pl + 0x6a18);
        uint32_t fin = (rd32(pl + 0x450) & 0x100u) | (rd32(pl + 0x454) & 0x80000u), tf = gp(tg) ? (uint32_t)rd8(tg + 0x428) | ((uint32_t)rd8(tg + 0x1aa) << 8) | ((uint32_t)rd8(tg + 0x429) << 16) : 0;
        if ((tg != ptg || fin != pfin || tf != ptf) && tl++ < 150)
            LOG("[hits] f%llu target %llx (profile %#x) flags +0x428 %#x +0x429 %#x kind %u hp %u | finish offer %#x | action %#x\n", (unsigned long long)f, (unsigned long long)tg, gp(tg) ? rd16(tg + 0x10) : 0, tf & 0xff, (tf >> 16) & 0xff, (tf >> 8) & 0xff,
                gp(tg) ? rd16(tg + 0x42e) : 0, fin, act);
        ptg = tg, pfin = fin, ptf = tf;
    }
    if ((swing || tail > 0) && g_lines < g_log) {
        float *lp = fp(pl + 0x144), vh = 0, eye[3] = {0, 0, 0};
        bool fpv = xr_fp_view_heading(&vh);
        xr_fp_cam_pos(eye);
        int total, mask = registered(pl, &total);
        char b[700];
        int o = 0;
        for (int k = 0; k < 3; k++) {
            uint64_t c = pl + COL + COL_STRIDE * (uint64_t)k;
            float *s = fp(c + 0x178), *e = fp(c + 0x184);
            o += snprintf(b + o, sizeof b - (size_t)o, " | c%d w0 %08x dir %#x ang %#06x (%.0f %.0f %.0f)-(%.0f %.0f %.0f) r %.0f", k, rd32(c), rd16(c + 0x0c), rd16(c + 0x0e), (double)s[0], (double)s[1], (double)s[2],
                          (double)e[0], (double)e[1], (double)e[2], (double)*fp(c + 0x190));
        }
        g_lines++;
        LOG("[hits] f%llu act %#x slash %#x Link %.0f %.0f %.0f yaw %.1f view %s%.1f eye %.0f %.0f %.0f | cc at-list %d, sword set mask %d%s\n", (unsigned long long)renderer_present_count(), act, rd16(pl + L_SLASH),
            (double)lp[0], (double)lp[1], (double)lp[2], (double)((float)(int16_t)rd16(pl + 0x13e) * 180.0f / 32768.0f), fpv ? "" : "(none) ", (double)(vh * 57.29578f), (double)eye[0], (double)eye[1], (double)eye[2], total, mask, b);
        o = 0;
        int nchg = 0;
        for (int i = 0; i < COL_STRIDE / 4; i++) {
            uint32_t v = rd32(pl + COL_OBJ + 4 * (uint64_t)i);
            if (have && v != prev_w[i]) { nchg++; if (o < 600) o += snprintf(b + o, sizeof b - (size_t)o, " +%#x %08x>%08x", 4 * i, prev_w[i], v); }
            prev_w[i] = v;
        }
        have = true;
        if (nchg) LOG("[hits]   obj0 changed (%d):%s\n", nchg, b);
    } else if (!swing) have = false;
    prev_act = act;
}

// ---- the fix: a swing goes where the player looks.
// First person turns Link's body to the view only while he walks forward, holds ZL or is more than 45 degrees off (xr_firstperson.c); standing still, his body can face up to 45 degrees
// away from where the player looks, and the game swings along his BODY: the slash arc, the thrust line and the cut direction a target sees are all his yaw's. So while the slash action
// (0x6d: the eight slashes and the stab) runs, his yaw (+0x13e) and the yaw the action itself steers back to (+0x6aa4, read by the action's code at main+0xa33bc4) are the view heading.
// The colliders are handed to the collision manager from the third update of the action on (measured), so writing it right after the update that started the action is in time.
// Not while the game's own lock-on turns him (ZL held: first person already follows the view there). LARECOMP_SSHD_SWING_FACE=0 turns it off.
#define L_SWING_YAW 0x6aa4
static int g_face = 1;
extern bool input_joydual_on(void);
static void swing_face(uint64_t pl) {
    static uint32_t prev;
    uint32_t act = rd32(pl + L_ACTION);
    float vh;
    if (g_face && act == 0x6d && xr_fp_view_heading(&vh) && input_joydual_on()) {
        int16_t want = (int16_t)lroundf(atan2f(sinf(vh), cosf(vh)) / 3.14159265f * 32768.0f), was = (int16_t)rd16(pl + 0x13e);
        *(volatile int16_t *)(uintptr_t)(pl + 0x13e) = want;
        *(volatile int16_t *)(uintptr_t)(pl + L_SWING_YAW) = want;
        static int said;
        if (prev != 0x6d && (int16_t)(want - was) != 0 && said++ < 40) LOG("[vrhits] f%llu swing %#x: Link turned from %.1f to the view heading %.1f deg\n", (unsigned long long)renderer_present_count(), rd16(pl + L_SLASH), (double)was * 180.0 / 32768.0, (double)want * 180.0 / 32768.0);
    }
    prev = act;
}

// The Fatal Blow from the sword hand alone. The game's motion input for it is BOTH Joy-Cons swung together; xr_controls.c copies a downward right-hand move onto the left Joy-Con while the
// blow is offered, but the game often sees the right one a frame earlier and starts a plain slash (seen: the blow came on the first stab once in four). So, right after an update
// in which the slash action started with a downward slash (0x1) or a stab (0x100) while the game offered the blow on the actor his attention is on, the game's own spin-attack start
// (main+0xa6e080: with a target that can be finished it IS the Fatal Blow's start, main+0xa6e884) is called: the same path its two-handed input takes one frame later (h21: 0x6d -> 0x60).
// Only in first person with the VR controllers; LARECOMP_SSHD_FATAL_STAB=0 turns it off.
#define SPIN_START (MAIN_BASE + 0xa6e080ull)
static int g_fatal_stab = 1;
static void fatal_stab(Cpu *c, uint64_t pl) {
    static uint32_t prev_act;
    static bool prev_offer;
    uint32_t act = rd32(pl + L_ACTION);
    bool offer = (rd32(pl + 0x454) & 0x80000u) != 0;
    uint64_t tg = rd64(pl + 0x6a18);
    float vh;
    if (g_fatal_stab && act == 0x6d && prev_act != 0x6d && (rd16(pl + L_SLASH) & 0x101) && (offer || prev_offer) && gp(tg) && rd8(tg + 0x1aa) == 1 && (rd8(tg + 0x428) & 1) && xr_fp_view_heading(&vh) && input_joydual_on()) {
        Cpu saved = *c;
        c->x[0] = pl, c->x[1] = 2;
        guest_call(c, SPIN_START);
        *c = saved;
        LOG("[vrhits] f%llu Fatal Blow from the sword hand's %s: action %#x -> %#x\n", (unsigned long long)renderer_present_count(), (rd16(pl + L_SLASH) & 0x100) ? "stab" : "down slash", act, rd32(pl + L_ACTION));
    }
    prev_act = rd32(pl + L_ACTION), prev_offer = offer;
}

// The net's first take-out after a load. The net keeps the way it points in a vector of its own (Link+0x68b8) and turns that towards his item hand's direction
// (+0x660c) every frame. The net's start (main+0xa98514) copies the hand's vector into it, and that one is still all zeros until the hand has been worked out once (a save made
// with the net on B lets the net come out before that). A zero vector cannot be turned: the net stayed dead until it was put away and taken out again.
// So: the net in hand (+0x6404 == 8) with no direction -> forward, before his update; the game turns it from there. LARECOMP_SSHD_NET_FIRST=0 turns this off.
#define L_ITEM_HELD 0x6404
#define ITEM_NET 8
#define L_NET_DIR 0x68b8   // (and the previous frame's behind it, +0x68c4)
static int g_net_first = 1;
static void net_first(uint64_t pl) {
    if (!g_net_first || rd16(pl + L_ITEM_HELD) != ITEM_NET) return;
    float *d = fp(pl + L_NET_DIR);
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 1e-6f) return;
    d[0] = d[3] = 0, d[1] = d[4] = 0, d[2] = d[5] = 1.0f;
    static int said;
    if (said++ < 5) LOG("[vrhits] f%llu the net in his hand had no direction: forward (its first take-out)\n", (unsigned long long)renderer_present_count());
}

extern void xr_fp_rope_tick(uint64_t pl);   // runtime/xr/xr_firstperson.c: the tightrope balance assist
static void player_update_hook(Cpu *c) {
    uint64_t pl = c->x[0];
    bool link = gp(pl) && pl == rd64(PLAYER) && rd64(pl) == PLAYER_VTABLE;
    if (link) { net_first(pl); swing_face(pl); if (g_log) finish_aid(pl); }
    dispatch_lookup(PLAYER_UPDATE)(c);
    if (link) { xr_fp_rope_tick(pl); fatal_stab(c, pl); swing_face(pl); if (g_log) { goto_aid(pl); after_update(pl); enemy_state(pl); } }
}

// boot (runtime/main.c), before any game code runs
void vr_hits_boot(void) {
    const char *e = getenv("LARECOMP_SSHD_HITS_LOG");
    g_log = e ? atoi(e) : 0;
    if ((e = getenv("LARECOMP_SSHD_SWING_FACE"))) g_face = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_FATAL_STAB"))) g_fatal_stab = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_NET_FIRST"))) g_net_first = atoi(e) != 0;
    if (!g_is_skyward_100) return;
    static bool hooked;
    if (!hooked) { hooked = true; hle_override(PLAYER_UPDATE, player_update_hook, "vr_hits_player_update"); LOG("[vrhits] Link's update wrapped (swing faces the view %d, log %d lines)\n", g_face, g_log); }
}
