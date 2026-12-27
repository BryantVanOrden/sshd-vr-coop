// Test hook for combat work (off unless LARECOMP_CPROBE=1): watches actors and takes commands while the game runs, so projectile and boss
// behaviour can be measured on a device without a player. Game thread, once per camera update (rt_coop_avatar_tick); the buttons go in through input_frame.
//   LARECOMP_CPROBE_CMD=<file>  read every few frames; "seq <n>" first: a new number runs the lines below once (';' or newline between them)
//       goto <profile> <dist> [<nth>] [<side deg>]   put Link <dist> units from the nth living actor of that profile (hex), facing it
//       warp <x> <y> <z> [<yaw deg>]                 put Link there
//       face <profile> [<nth>]                       turn Link toward it
//       bring <profile> <nth> <dist>                 SCRIPTED help: move that actor once to <dist> ahead of Link
//       btn <NAME> <after> <frames>                  hold a button / stick (names of LARECOMP_INPUT) from <after> frames on, for <frames>
//       on <profile> <StateName> <NAME> <after> <frames>   every time that actor ENTERS that state, hold as above ("off" clears the rules)
//       put <profile> <profile2> <dx> <dy> <dz> <after> <frames> [params1]   SCRIPTED help: hold every actor of <profile> at <profile2>'s position + d (world
//                                                    axes). after < 0: only remembered; a rule with NAME "put" arms it
//       sweep <x>                                     the put's x offset moves to <x> over its frames (a bomb drawn into a mouth); -99999 off
//       list                                          log every actor near Link (profile, position)
//   LARECOMP_CPROBE_WATCH=<hex profiles, ','>  actors whose state name and health are logged on every change (default 17e,16e,a9)
// Logs: "[cprobe] f<frame> ..." .
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"

extern uint64_t renderer_present_count(void);

#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define PLAYER_CENTRE (MAIN_BASE + 0x1829a30ull)

static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint16_t rd16(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static float *fp(uint64_t a) { return (float *)(uintptr_t)a; }
static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }

static int g_on = -1;
static uint64_t g_frame;

typedef struct { int bit; int32_t lx, ly, rx, ry; uint64_t from, to; } Hold;
static Hold g_hold[64];
static int g_nhold;
typedef struct { uint16_t prof; char state[24]; char name[16]; int after, frames; } Rule;
static Rule g_rule[48];
static int g_nrule;
// Scaldera's inhale, read from his FireAttack state (main+0x22bfb0): sub-phase byte +0x53df (2 = inhaling), mouth centre vec3 +0x534c; a bomb found
// within 300 x scale of it during anim frames 11..69 is swallowed (state Eat).
static bool g_mouth;
static float g_mouth_d[3];
static int g_mouth_after = 12, g_mouth_frames = 1;
static struct { bool on; uint16_t prof, at; float d[3]; uint64_t from, to; int after, frames; long params; float to_x; bool sweep; } g_put = {.params = -1};

typedef struct { uint64_t a; uint16_t prof, hp; const char *state; int smoff; float pos[3]; bool live; } Watch;
static Watch g_w[96];
static int g_nw;
static uint16_t g_wp[8];
static int g_nwp;

static int list(uint64_t *out, int cap) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return 0;
    uint64_t n = pl + 0x40;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!gp(prev)) break;
        n = prev;
    }
    int c = 0;
    for (int i = 0; i < 8192 && gp(n) && c < cap; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (gp(a) && rd8(a + 0x12) == 1 && !rd8(a + 0x13)) out[c++] = a;
    }
    return c;
}

// the name of the state object at p ("dAcXxx_c::StateID_Name"), NULL if p is not one
static const char *state_name(uint64_t p) {
    if (!gp(p)) return NULL;
    uint64_t np = rd64(p + 8);
    if (np < GUEST_LO || np >= GUEST_HI) return NULL;
    const char *s = (const char *)(uintptr_t)np;
    const Module *m = &g_modules[0];
    if ((uint64_t)(uintptr_t)s < m->base + m->ro_off || (uint64_t)(uintptr_t)s >= m->base + m->ro_off + m->ro_size) return NULL;
    return strstr(s, "::StateID_") ? s : NULL;
}

// the actor's "current state" field: an 8-byte field that points at a StateID object (searched once per actor, then read)
static int find_state_off(uint64_t a) {
    for (int off = 0x200; off < 0x3000; off += 8) {
        uint64_t p = rd64(a + (uint64_t)off);
        if (!gp(p) || p < MAIN_BASE || p >= MAIN_BASE + 0x3000000ull) continue;
        const char *s = state_name(p);
        if (s && strncmp(s, "dAcEn", 5) && strncmp(s, "sFStateID", 9)) return off;
    }
    return 0;
}

static uint64_t nth_actor(uint16_t prof, int nth) {
    uint64_t l[1024];
    int n = list(l, 1024);
    for (int i = 0; i < n; i++)
        if (rd16(l[i] + 0x10) == prof && nth-- == 0) return l[i];
    return 0;
}

static void move_link(const float to[3], bool have_yaw, float yaw_rad) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl)) return;
    static const int spots[] = {0x144, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
    static const int mtx[3] = {0x200, 0x210, 0x220};
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = to[k] - fp(pl + 0x144)[k];
    for (size_t q = 0; q < sizeof spots / sizeof *spots; q++)
        for (int k = 0; k < 3; k++) fp(pl + (uint64_t)spots[q])[k] += d[k];
    for (int k = 0; k < 3; k++) *fp(pl + (uint64_t)mtx[k]) += d[k], fp(PLAYER_CENTRE)[k] += d[k];
    if (have_yaw) *(int16_t *)(uintptr_t)(pl + 0x13e) = (int16_t)(int)(yaw_rad * (32768.0f / 3.14159265f));
}

// (rule "goto <after> <dist>": <after> frames later Link goes <dist> uphill (+x) of that actor, facing it: Scaldera's slope rises 0.45 per unit of x)
static struct { uint64_t at; uint16_t prof; int dist; } g_jump;
static void move_link(const float to[3], bool have_yaw, float yaw_rad);
static void jump_tick(void) {
    if (!g_jump.at || g_frame < g_jump.at) return;
    g_jump.at = 0;
    uint64_t t = nth_actor(g_jump.prof, 0);
    if (!t) return;
    const float *e = fp(t + 0x144);
    float x = e[0] + (float)g_jump.dist, ground = 6817.0f + 0.39f * (x + 1077.0f);  // (Scaldera's slope; flat at 6580 below)
    float to[3] = {x, (ground > 6580.0f ? ground : 6580.0f) + 40.0f, e[2]};
    move_link(to, true, -3.14159265f / 2);
    LOG("[cprobe] f%llu jump to %.0f %.0f %.0f (actor at %.0f %.0f %.0f)\n", (unsigned long long)g_frame, to[0], to[1], to[2], e[0], e[1], e[2]);
}

static void hold(const char *name, int after, int frames) {
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    if (g_nhold >= 64) return;
    Hold h = {-1, 0, 0, 0, 0, g_frame + (uint64_t)after, g_frame + (uint64_t)after + (uint64_t)frames};
    for (int i = 0; i < 16; i++)
        if (!strcmp(name, names[i])) h.bit = i;
    int32_t *x = !strncmp(name, "RSTICK_", 7) ? &h.rx : &h.lx, *y = !strncmp(name, "RSTICK_", 7) ? &h.ry : &h.ly;
    const char *dir = !strncmp(name, "RSTICK_", 7) ? name + 7 : !strncmp(name, "STICK_", 6) ? name + 6 : NULL;
    if (dir) {
        if (!strcmp(dir, "UP")) *y = 32767;
        else if (!strcmp(dir, "DOWN")) *y = -32767;
        else if (!strcmp(dir, "LEFT")) *x = -32767;
        else if (!strcmp(dir, "RIGHT")) *x = 32767;
        else {
            double r = atoi(dir) * 3.14159265358979 / 180;
            *x = (int32_t)lround(cos(r) * 32767), *y = (int32_t)lround(sin(r) * 32767);
        }
    } else if (h.bit < 0) return;
    g_hold[g_nhold++] = h;
}

// ---- Scaldera autopilot ("auto 1"; LARECOMP_CPROBE_AUTO=1 starts it with the game). It plays his fight by his own rules and declares every aid in the log:
//   SCRIPTED: Link is teleported (to a parking place up the slope, and in front of the eye), the bomb bag is refilled, Link's own lit bomb is set on his shell
//   (the knock-down a thrown bomb gives) and in front of his mouth while he inhales, the pad is scripted. Health cheat: LARECOMP_CHEATS=hearts.
//   REAL (the game's code): the suction and the swallow (Eat), the eye coming out (Damage), every sword hit and its damage, the health floor of 12 and the
//   "last stand" flag, the change to Dead, the death cutscene and what follows. His health and his state are never written.
// What his code wants (read from main+0x22d4b0 and main+0x238154): sword hits on the eye collider (actor + 0x2928) while he is in Damage take 4 each; his
// health cannot go under 12 until the Damage state has seen it at 12 or less (byte +0x53ee); after that a hit that leaves 0 changes the state to Dead.
static float g_auto_dist = 440.0f, g_auto_rise = 0.36f, g_auto_knock = 2700.0f;  // ("autod <dist> <rise per unit> [<x from which he is knocked down>]")
static struct { int on; uint64_t t0, st_at, ph2_at, warp_at, zr_at, eat_n, prev, dead_at, gone_at, a_at, ev_at, throw_from, throws; const char *st; bool was_dead, slash_set; float slash[3]; } g_auto;
static const float AUTO_PARK[3] = {4400.0f, 9060.0f, -21150.0f};
// the bomb counter is item counter 499 of ItemflagManager (main+0x182e168; setFlagOrCounterToValue is its vtable +0x48), then the game's commit of all flag
// managers (main+0xb81440, as coop_flags.c uses it): the HUD and "can Link pull a bomb" read the committed copy. (The first version wrote the save file's copy,
// which the game overwrites: Link ran out after ten bombs.)
extern uint16_t tg_item_value(unsigned id);
static Cpu *g_cpu;
#define A_COMMIT_ALL (MAIN_BASE + 0xb81440ull)
static void bombs_set(int n) {
    uint64_t mgr = rd64(MAIN_BASE + 0x182e168ull);
    if (!g_cpu || !mgr || tg_item_value(499) == 0xffff) return;  // (the managers are not 8-aligned heap objects: no gp() here)
    Cpu saved = *g_cpu;
    uint16_t v0 = tg_item_value(499);
    g_cpu->x[0] = mgr, g_cpu->x[1] = 499, g_cpu->x[2] = (uint64_t)n;
    guest_call(g_cpu, rd64(rd64(mgr) + 0x48));
    *g_cpu = saved;
    uint16_t v1 = tg_item_value(499);
    g_cpu->x[0] = g_cpu->x[1] = g_cpu->x[2] = 0;
    guest_call(g_cpu, A_COMMIT_ALL);
    *g_cpu = saved;
    static int said;
    if (said++ < 12) LOG("[cprobe] bomb counter 499: %u, after the manager's set %u, after the commit %u (manager %#llx, set at main+%#llx)\n", v0, v1, tg_item_value(499), (unsigned long long)mgr, (unsigned long long)(rd64(rd64(mgr) + 0x48) - MAIN_BASE));
}
// a flag or counter of one of the game's packed flag managers (story main+0x182e1f0, item main+0x182e168): the working copy, as coop_flags.c decodes it
static uint16_t packed(uint64_t mgr_at, unsigned id) {
    uint64_t mgr = rd64(mgr_at);
    if (!mgr) return 0xffff;
    uint64_t fi = rd64(mgr + 0x18), fl = rd64(mgr + 0x30);
    if (!fi || !fl) return 0xffff;
    uint64_t defs = rd64(fi + 8);
    unsigned nd = rd16(fi), nw = rd16(mgr + 8);
    if (!defs || id >= nd || nw == 0 || nw > 0x200) return 0xffff;
    unsigned idx = rd8(defs + 2 * id), sm = rd8(defs + 2 * id + 1);
    if (idx == 0xff || idx >= nw) return 0xffff;
    return (uint16_t)(((2u << (sm & 15)) - 1) & (rd16(fl + 2 * idx) >> (sm >> 4)));
}
// the working flag words of the scene in play (coop_flags.c: sSceneFlags[8] main+0x182df00, sTempFlags[4] +0x182df10, dungeon flags[8] +0x182e128), logged
// whole so that a run shows which bits a boss's death sets (his Dead state sets one dungeon flag through main+0x182e120 just before he is deleted)
static void flag_words(const char *why) {
    char b[200];
    int o = 0;
    for (int i = 0; i < 8; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%04x ", rd16(MAIN_BASE + 0x182df00ull + 2 * (uint64_t)i));
    o += snprintf(b + o, sizeof b - (size_t)o, "| temp ");
    for (int i = 0; i < 4; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%04x ", rd16(MAIN_BASE + 0x182df10ull + 2 * (uint64_t)i));
    o += snprintf(b + o, sizeof b - (size_t)o, "| dungeon ");
    for (int i = 0; i < 8; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%04x ", rd16(MAIN_BASE + 0x182e128ull + 2 * (uint64_t)i));
    LOG("[cprobe] f%llu %s: scene %s| story #5 %u #7 %u | Link's health %u\n", (unsigned long long)g_frame, why, b, packed(MAIN_BASE + 0x182e1f0ull, 5), packed(MAIN_BASE + 0x182e1f0ull, 7), rd16(MAIN_BASE + 0x5AF0056ull));
}
// one picture of the game image, asked from the renderer (nvn/vulkan/device.c): <LARECOMP_SHOT_DIR or build/frames>/<tag>_<frame>.png. PC runs; on a phone
// the pictures are adb screen captures.
volatile int g_probe_shot;
char g_probe_shot_tag[32];
static void probe_shot(const char *tag) {
    snprintf(g_probe_shot_tag, sizeof g_probe_shot_tag, "%s", tag);
    g_probe_shot = 1;
    LOG("[cprobe] f%llu picture asked: %s\n", (unsigned long long)g_frame, tag);
}
static bool in_event(void) {  // (EventManager main+0x182ded8, current-event word +0x248: a talk or a cutscene runs)
    uint64_t m = rd64(MAIN_BASE + 0x182ded8ull);
    return m && rd32(m + 0x248) != 0;
}
static uint64_t auto_bomb(void) {  // Link's own bomb (params 3), if one is out
    uint64_t l[1024];
    int n = list(l, 1024);
    for (int i = 0; i < n; i++)
        if (rd16(l[i] + 0x10) == 0x1aa && rd32(l[i] + 0xc) == 3) return l[i];
    return 0;
}
static void auto_warp(const float to[3], const char *why) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || g_frame < g_auto.warp_at + 45) return;
    const float *me = fp(pl + 0x144);
    if (fabsf(me[0] - to[0]) < 120.0f && fabsf(me[2] - to[2]) < 120.0f && fabsf(me[1] - to[1]) < 400.0f) return;
    g_auto.warp_at = g_frame;
    move_link(to, true, -3.14159265f / 2);
    LOG("[cprobe] f%llu SCRIPTED Link to %.0f %.0f %.0f (%s)\n", (unsigned long long)g_frame, to[0], to[1], to[2], why);
}
static void auto_pull_bomb(void) {  // ZR pulls a bomb out when none is out (not more often than every 100 frames)
    if (auto_bomb() || g_frame < g_auto.zr_at + 100) return;
    g_auto.zr_at = g_frame;
    hold("ZR", 1, 5);
}
static void auto_tick(void) {
    if (!g_auto.on) return;
    uint64_t f = g_frame, t = nth_actor(0xa9, 0), pl = rd64(PLAYER);
    if (!gp(pl)) return;
    // (frames can be skipped: "the moment k" is the frame the count passes k)
    int64_t dt0 = (int64_t)(f - g_auto.t0), p0 = g_auto.prev ? (int64_t)(g_auto.prev - g_auto.t0) : -1;
#define PASSED(prev, now, k) ((prev) < (int64_t)(k) && (now) >= (int64_t)(k))
    g_auto.prev = f;
    if (!t) {
        if (g_auto.was_dead) {  // (after his death the script is silent: what follows is driven from the command file; pictures and the flags go on)
            if (!g_auto.gone_at) g_auto.gone_at = f, flag_words("he is gone (deleted by his Dead state)");
            uint64_t g = f - g_auto.gone_at;
            if (g % 240 == 1 && g < 240 * 8) probe_shot("after");
            if (g_auto.on < 2) return;
            // "auto 2" / LARECOMP_CPROBE_AUTO=2 also plays what follows (SCRIPTED: Link is put on the heart container and in front of the way out at the top;
            // REAL: the pick-up, its text, the door that his death unlocked, the change to the Earth Spring B210 and its scene)
            uint64_t heart = nth_actor(0x282, 0), door = nth_actor(0x4c, 0);
            static uint64_t step_at, heart_gone_at, left_at;
            static int phase;
            if (in_event()) {
                if (f > g_auto.ev_at + 40) g_auto.ev_at = f, hold("A", 1, 5);
                if (phase == 3 && f > left_at + 600 && (f - left_at) % 300 == 0) hold("MINUS", 1, 5);  // (the spring's long scene: the skip key, as a player may)
                return;
            }
            if (phase == 0 && g > 150 && heart && f > step_at + 150) {
                const float *h = fp(heart + 0x144);
                float to[3] = {h[0] + 10.0f, h[1] + 20.0f, h[2]};
                g_auto.warp_at = 0, step_at = f;
                auto_warp(to, "onto the heart container");
                probe_shot("heart");
            }
            if (phase == 0 && g > 150 && !heart) phase = 1, heart_gone_at = f, flag_words("the heart container is taken"), probe_shot("heartgot");
            if (phase == 1 && f > heart_gone_at + 240) {
                if (!door) { phase = 3, left_at = f; flag_words("the boss room is left"); probe_shot("left"); return; }
                if (f > step_at + 420) {
                    const float to[3] = {8130.0f, 9620.0f, -21185.0f};
                    g_auto.warp_at = 0, step_at = f;
                    uint64_t pl2 = rd64(PLAYER);
                    move_link(to, true, 3.14159265f / 2);
                    LOG("[cprobe] f%llu SCRIPTED Link to %.0f %.0f %.0f (in front of the way out, %s)\n", (unsigned long long)f, to[0], to[1], to[2], gp(pl2) ? "facing it" : "");
                    hold("ZL", 30, 10), hold("A", 90, 5), hold("STICK_UP", 130, 200);
                    probe_shot("exit");
                }
            }
            if (phase == 3 && (f - left_at) % 600 == 300 && f - left_at < 600 * 12) probe_shot("spring"), flag_words("in the next stage");
            return;
        }
        // the way in: bombs on the B wheel (up-right), into the tag that starts the fight, through Ghirahim's talk
        if (PASSED(p0, dt0, 30)) hold("ZR", 1, 120), hold("RSTICK_45", 60, 90);
        if (PASSED(p0, dt0, 240)) { const float to[3] = {700.0f, 7560.0f, -21100.0f}; g_auto.warp_at = 0; auto_warp(to, "the tag that starts the fight"); }
        if (dt0 > 300 && dt0 / 40 != p0 / 40) hold("A", 1, 5);
        if (dt0 > 300 && dt0 / 320 != p0 / 320) hold("MINUS", 20, 5);
        return;
    }
    const char *full = state_name(rd64(t + 0x8d0)), *st = full ? strstr(full, "StateID_") + 8 : "";
    if (!g_auto.st) flag_words("he is there");
    if (!g_auto.st || strcmp(st, g_auto.st)) {
        if (!strcmp(st, "Eat")) g_auto.eat_n++;
        g_auto.st = st, g_auto.st_at = f, g_auto.slash_set = false;
    }
    int64_t dt = (int64_t)(f - g_auto.st_at), pdt = dt0 - p0 > dt ? -1 : dt - (dt0 - p0);
    const float *e = fp(t + 0x144);
    {  // (test aid) the bomb bag never runs out: the game's own bomb counter (item counter 499) is set back to 10 through its item manager
        static uint64_t at;
        uint16_t v = tg_item_value(499);
        if (v < 4 && f > at + 30) at = f, bombs_set(10), LOG("[cprobe] f%llu SCRIPTED bomb bag %u -> 10 (reads %u)\n", (unsigned long long)f, v, tg_item_value(499));
    }
    int ph = rd8(t + 0x53df);
    static int ph_was;
    if (ph != ph_was && ph == 2) g_auto.ph2_at = f;
    ph_was = ph;
    if (!strcmp(st, "Dead")) {
        if (!g_auto.was_dead) LOG("[cprobe] f%llu autopilot: he is in his Dead state, the script stops\n", (unsigned long long)f), flag_words("Dead begins"), g_auto.dead_at = f;
        g_auto.was_dead = true;
        if ((f - g_auto.dead_at) % 90 == 1) probe_shot("dead");
        return;
    }
    if (!strcmp(st, "Opening")) return;
    if (in_event()) {  // a talk in the middle of the fight (Fi, when Link is put at the bottom of the slope): A through it, nothing else
        if (f > g_auto.ev_at + 20) g_auto.ev_at = f, hold("A", 1, 5);
        return;
    }
    if (!strcmp(st, "Run") || !strcmp(st, "WaitPlayer") || !strcmp(st, "Wait") || !strcmp(st, "InitMove")) {
        if (strcmp(st, "Wait") || dt > 20) auto_warp(AUTO_PARK, "parked up the slope");
        if (!strcmp(st, "Wait") || !strcmp(st, "InitMove")) return;
        auto_pull_bomb();
        uint64_t b = auto_bomb();
        const char *bs = b ? state_name(rd64(b + 0xe10)) : NULL;
        bool carried = bs && strstr(bs, "Carry");
        // out of his hands by a real overhand throw (right stick held up, then ZR): a carried bomb stays in Link's hands whatever is written to it
        if (carried && f > g_auto.zr_at + 40 && f > g_auto.a_at + 90) g_auto.a_at = f, g_auto.throw_from = b, hold("RSTICK_UP", 1, 50), hold("ZR", 25, 5);
        if (b && b == g_auto.throw_from && !carried) {
            uint64_t pl3 = rd64(PLAYER);
            float up = fp(b + 0x144)[1] - fp(pl3 + 0x144)[1];
            g_auto.throw_from = 0, g_auto.throws++;
            LOG("[cprobe] f%llu Link's bomb left his hands %.0f above his feet: %s (throw %llu of this run)\n", (unsigned long long)f, up, up > 60.0f ? "THROWN (overhand)" : "put down", (unsigned long long)g_auto.throws);
        }
        // a bomb on his shell knocks him down the slope (BombDamage), as a thrown one does: high enough that he stops on the slope, not on the flat bottom
        if (b && !carried && e[0] > g_auto_knock) {
            fp(b + 0x144)[0] = e[0] + 230.0f, fp(b + 0x144)[1] = e[1] + 180.0f, fp(b + 0x144)[2] = e[2];
            static uint64_t said;
            if (f - said > 60) said = f, LOG("[cprobe] f%llu SCRIPTED bomb onto his shell at %.0f %.0f %.0f\n", (unsigned long long)f, e[0] + 230.0f, e[1] + 180.0f, e[2]);
        }
    } else if (!strcmp(st, "BombDamage")) {
        auto_warp(AUTO_PARK, "parked up the slope");
    } else if (!strcmp(st, "BodyReverse")) {
        if (dt >= 5) auto_pull_bomb();
    } else if (!strcmp(st, "FireAttack")) {
        uint64_t b = auto_bomb();
        // put it down: a carried bomb is held in his hands by Link's own code
        const char *bs = b ? state_name(rd64(b + 0xe10)) : NULL;
        if (bs && strstr(bs, "Carry") && f > g_auto.a_at + 40 && dt >= 2 && ph < 3) g_auto.a_at = f, hold("A", 1, 5);
        if (!b && ph < 2) auto_pull_bomb();
        if (ph == 2 && b && f >= g_auto.ph2_at + 14 && f < g_auto.ph2_at + 17) {
            for (int k = 0; k < 3; k++) fp(b + 0x144)[k] = fp(t + 0x534c)[k] + (k == 0 ? 440.0f : 0.0f);
            LOG("[cprobe] f%llu SCRIPTED bomb in front of his mouth at %.0f %.0f %.0f (he is inhaling)\n", (unsigned long long)f, fp(b + 0x144)[0], fp(b + 0x144)[1], fp(b + 0x144)[2]);
        }
    } else if (!strcmp(st, "Eat") || !strcmp(st, "Damage")) {
        // in front of the eye, a little above it on the slope (Link is dropped from 60 over the ground he will stand on)
        if (!g_auto.slash_set && (strcmp(st, "Eat") || dt >= 40)) {
            float d = g_auto_dist, rise = e[0] + d > -1600.0f ? g_auto_rise * d : 0.0f;
            g_auto.slash[0] = e[0] + d, g_auto.slash[1] = e[1] + rise + 60.0f, g_auto.slash[2] = e[2], g_auto.slash_set = true;
            g_auto.warp_at = 0;
        }
        if (g_auto.slash_set) auto_warp(g_auto.slash, "in front of the eye");
        if (!strcmp(st, "Damage") && dt >= 2 && (pdt < 2 || (dt - 2) / 15 != (pdt - 2) / 15)) hold(((dt - 2) / 15) % 2 ? "RSTICK_RIGHT" : "RSTICK_LEFT", 1, 4);
    }
}

// (static analysis help) every StateID object of a class: where it is and its function words, as main+offsets
static void dump_states(const char *cls) {
    char want[64];
    int n = snprintf(want, sizeof want, "%s::StateID_", cls);
    const Module *m = &g_modules[0];
    const uint64_t *data = (const uint64_t *)(uintptr_t)(m->base + m->data_off);
    uint64_t end = m->data_size / 8, ro = m->base + m->ro_off;
    for (uint64_t i = 1; i + 12 < end; i++) {
        if (data[i] < ro || data[i] >= ro + m->ro_size || strncmp((const char *)(uintptr_t)data[i], want, (size_t)n)) continue;
        char b[600];
        int o = 0;
        for (int k = 1; k < 12; k++) o += snprintf(b + o, sizeof b - (size_t)o, " %llx", (unsigned long long)(data[i + k] >= m->base && data[i + k] < m->base + 0x4000000ull ? data[i + k] - m->base : data[i + k]));
        LOG("[cprobe] stateid %s at main+%llx:%s\n", (const char *)(uintptr_t)data[i], (unsigned long long)(m->base + m->data_off + (i - 1) * 8 - m->base), b);
    }
}

static void run_line(char *s) {
    char cmd[12] = "", a[24] = "", b[24] = "", c[24] = "";
    unsigned prof = 0, prof2 = 0;
    float x, y, z, yaw = 0;
    int nth = 0, after = 0, frames = 0, n;
    float dist, side = 0;
    if (sscanf(s, " %11s", cmd) != 1) return;
    if (!strcmp(cmd, "goto") && sscanf(s, " goto %x %f %d %f", &prof, &dist, &nth, &side) >= 2) {
        uint64_t t = nth_actor((uint16_t)prof, nth), pl = rd64(PLAYER);
        if (!t || !gp(pl)) { LOG("[cprobe] goto: no actor %x #%d\n", prof, nth); return; }
        const float *e = fp(t + 0x144), *me = fp(pl + 0x144);
        float an = atan2f(me[0] - e[0], me[2] - e[2]) + side * 3.14159265f / 180;
        float to[3] = {e[0] + sinf(an) * dist, e[1] + 20.0f, e[2] + cosf(an) * dist};
        move_link(to, true, an + 3.14159265f);
        LOG("[cprobe] f%llu goto %x #%d: enemy %.0f %.0f %.0f, Link to %.0f %.0f %.0f\n", (unsigned long long)g_frame, prof, nth, e[0], e[1], e[2], to[0], to[1], to[2]);
    } else if (!strcmp(cmd, "warp") && (n = sscanf(s, " warp %f %f %f %f", &x, &y, &z, &yaw)) >= 3) {
        float to[3] = {x, y, z};
        move_link(to, n == 4, yaw * 3.14159265f / 180);
        LOG("[cprobe] f%llu warp %.0f %.0f %.0f\n", (unsigned long long)g_frame, x, y, z);
    } else if (!strcmp(cmd, "face") && sscanf(s, " face %x %d", &prof, &nth) >= 1) {
        uint64_t t = nth_actor((uint16_t)prof, nth), pl = rd64(PLAYER);
        if (!t || !gp(pl)) { LOG("[cprobe] face: no actor %x\n", prof); return; }
        float an = atan2f(fp(t + 0x144)[0] - fp(pl + 0x144)[0], fp(t + 0x144)[2] - fp(pl + 0x144)[2]);
        move_link(fp(pl + 0x144), true, an);
    } else if (!strcmp(cmd, "bring") && sscanf(s, " bring %x %d %f", &prof, &nth, &dist) == 3) {
        // SCRIPTED help: the actor is moved once to <dist> units ahead of Link (its own AI goes on from there)
        uint64_t t = nth_actor((uint16_t)prof, nth), pl = rd64(PLAYER);
        if (!t || !gp(pl)) { LOG("[cprobe] bring: no actor %x #%d\n", prof, nth); return; }
        float an = *(int16_t *)(uintptr_t)(pl + 0x13e) * (3.14159265f / 32768.0f);
        fp(t + 0x144)[0] = fp(pl + 0x144)[0] + sinf(an) * dist, fp(t + 0x144)[1] = fp(pl + 0x144)[1] + 10.0f, fp(t + 0x144)[2] = fp(pl + 0x144)[2] + cosf(an) * dist;
        LOG("[cprobe] f%llu SCRIPTED bring %x #%d to %.0f %.0f %.0f\n", (unsigned long long)g_frame, prof, nth, fp(t + 0x144)[0], fp(t + 0x144)[1], fp(t + 0x144)[2]);
    } else if (!strcmp(cmd, "btn") && sscanf(s, " btn %23s %d %d", a, &after, &frames) == 3) {
        hold(a, after, frames);
    } else if (!strcmp(cmd, "off")) {
        g_nrule = 0;
    } else if (!strcmp(cmd, "on") && g_nrule < 48 && sscanf(s, " on %x %23s %23s %d %d", &prof, b, c, &after, &frames) == 5) {
        Rule *r = &g_rule[g_nrule++];
        r->prof = (uint16_t)prof, r->after = after, r->frames = frames;
        snprintf(r->state, sizeof r->state, "%s", b);
        snprintf(r->name, sizeof r->name, "%.15s", c);
    } else if (!strcmp(cmd, "put") && (n = sscanf(s, " put %x %x %f %f %f %d %d %d", &prof, &prof2, &x, &y, &z, &after, &frames, &nth)) >= 7) {
        g_put.prof = (uint16_t)prof, g_put.at = (uint16_t)prof2, g_put.d[0] = x, g_put.d[1] = y, g_put.d[2] = z;
        g_put.after = after, g_put.frames = frames, g_put.params = n == 8 ? nth : -1;  // (8th: only actors with these params1)
        g_put.on = frames > 0 && after >= 0;  // (after < 0: only remembered, a rule "on ... put 0 0" arms it)
        g_put.from = g_frame + (uint64_t)(after < 0 ? 0 : after), g_put.to = g_put.from + (uint64_t)frames;
    } else if (!strcmp(cmd, "sweep") && sscanf(s, " sweep %f", &x) == 1) {
        g_put.sweep = x > -10000.0f, g_put.to_x = x;  // (the next put moves its x offset from <dx> to this over its frames)
    } else if (!strcmp(cmd, "states") && sscanf(s, " states %23s", a) == 1) {
        dump_states(a);
    } else if (!strcmp(cmd, "mouth") && (n = sscanf(s, " mouth %d %f %f %f %d %d", &nth, &x, &y, &z, &after, &frames)) >= 1) {
        // SCRIPTED help: <after> frames into his inhale Link's own lit bomb is set at the mouth + (x,y,z) for <frames> frames; the game's own suction takes it from there
        g_mouth = nth != 0;
        if (n >= 4) g_mouth_d[0] = x, g_mouth_d[1] = y, g_mouth_d[2] = z;
        if (n >= 6) g_mouth_after = after, g_mouth_frames = frames;
    } else if (!strcmp(cmd, "bombs") && sscanf(s, " bombs %d", &nth) == 1) {
        // test aid: the bomb bag's count (item counter 499, through the game's item manager)
        LOG("[cprobe] bombs %u -> %d\n", tg_item_value(499), nth);
        bombs_set(nth);
    } else if (!strcmp(cmd, "flags")) {
        // story flags 5 (the fight is on) and 7 (set later, by the Earth Spring), the bomb counter, Link's health; then the scene / dungeon flag words
        LOG("[cprobe] f%llu flags: story #5 = %u, #7 = %u; bombs %u; health %u (quarter hearts)\n", (unsigned long long)g_frame, packed(MAIN_BASE + 0x182e1f0ull, 5), packed(MAIN_BASE + 0x182e1f0ull, 7),
            tg_item_value(499), rd16(MAIN_BASE + 0x5AF0056ull));
        flag_words("flags");
    } else if (!strcmp(cmd, "story") && sscanf(s, " story %d %d", &nth, &after) == 2) {
        for (int i = nth; i <= after && i < nth + 64; i++) LOG("[cprobe] story #%d = %u\n", i, packed(MAIN_BASE + 0x182e1f0ull, (unsigned)i));
    } else if (!strcmp(cmd, "shot") && sscanf(s, " shot %23s", a) == 1) {
        probe_shot(a);
    } else if (!strcmp(cmd, "peek") && sscanf(s, " peek %x %x %d", &prof, &prof2, &nth) == 3) {
        // (offset hunting) <nth> 32-bit words of the first actor of <profile> from <offset>, as hex and as floats
        uint64_t t = nth_actor((uint16_t)prof, 0);
        for (int i = 0; t && i < nth && i < 256; i += 4)
            LOG("[cprobe] peek %x +%#x: %08x %08x %08x %08x | %g %g %g %g\n", prof, prof2 + i * 4, rd32(t + prof2 + i * 4), rd32(t + prof2 + i * 4 + 4), rd32(t + prof2 + i * 4 + 8), rd32(t + prof2 + i * 4 + 12),
                fp(t + prof2 + i * 4)[0], fp(t + prof2 + i * 4)[1], fp(t + prof2 + i * 4)[2], fp(t + prof2 + i * 4)[3]);
    } else if (!strcmp(cmd, "auto") && sscanf(s, " auto %d", &nth) == 1) {
        g_auto.on = nth, g_auto.t0 = g_frame;
        LOG("[cprobe] f%llu Scaldera autopilot %s\n", (unsigned long long)g_frame, nth ? "on" : "off");
    } else if (!strcmp(cmd, "autod") && (n = sscanf(s, " autod %f %f %f", &x, &y, &z)) >= 2) {
        g_auto_dist = x, g_auto_rise = y;
        if (n == 3) g_auto_knock = z;
    } else if (!strcmp(cmd, "list")) {
        unsigned only = 0;  // ("list <profile>": every actor of it, however far)
        sscanf(s, " list %x", &only);
        uint64_t l[1024];
        int cnt = list(l, 1024);
        uint64_t pl = rd64(PLAYER);
        if (!gp(pl)) return;
        const float *me = fp(pl + 0x144);
        LOG("[cprobe] list: Link %.0f %.0f %.0f yaw %d, %d actors\n", me[0], me[1], me[2], *(int16_t *)(uintptr_t)(pl + 0x13e), cnt);
        int shown = 0;
        for (int i = 0; i < cnt && shown < 60; i++) {
            const float *p = fp(l[i] + 0x144);
            float d = sqrtf((p[0] - me[0]) * (p[0] - me[0]) + (p[1] - me[1]) * (p[1] - me[1]) + (p[2] - me[2]) * (p[2] - me[2]));
            if (l[i] != pl && (only ? rd16(l[i] + 0x10) == only : d < 4000.0f)) shown++, LOG("[cprobe]   profile %x at %.0f %.0f %.0f (%.0f) params %08x hp %u\n", rd16(l[i] + 0x10), p[0], p[1], p[2], d, rd32(l[i] + 0xc), rd16(l[i] + 0x42e));
        }
    }
}

static void read_cmd(void) {
    static const char *path;
    static long seq;
    if (!path) path = getenv("LARECOMP_CPROBE_CMD");
    if (!path) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static char buf[2048];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    long s = 0;
    if (sscanf(buf, "seq %ld", &s) != 1 || s == seq) return;
    seq = s;
    char *line = strpbrk(buf, ";\n");
    LOG("[cprobe] f%llu command %ld\n", (unsigned long long)g_frame, s);
    while (line && *line) {
        char *next = strpbrk(++line, ";\n");
        char one[160];
        snprintf(one, sizeof one, "%.*s", (int)(next ? next - line : (long)strlen(line)), line);
        run_line(one);
        line = next;
    }
}

// (every new actor near Link, so a thrown bomb or seed shows its profile: LARECOMP_CPROBE_NEW=1)
static void watch_new(void) {
    static uint64_t seen[4096];
    static uint16_t sp[4096];
    static int n;
    static unsigned logged;
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_CPROBE_NEW") != NULL;
    if (!on) return;
    uint64_t l[1024];
    int c = list(l, 1024);
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl)) return;
    bool first = !n;
    for (int i = 0; i < c; i++) {
        uint16_t prof = rd16(l[i] + 0x10);
        int k = 0;
        while (k < n && seen[k] != l[i]) k++;
        if (k < n && sp[k] == prof) continue;
        if (k == n) { if (n >= 4096) continue; n++; }
        seen[k] = l[i], sp[k] = prof;
        const float *p = fp(l[i] + 0x144), *me = fp(pl + 0x144);
        if (!first && logged < 300 && fabsf(p[0] - me[0]) < 800 && fabsf(p[2] - me[2]) < 800) logged++, LOG("[cprobe] f%llu new actor %x %#llx at %.0f %.0f %.0f params %08x\n", (unsigned long long)g_frame, prof, (unsigned long long)l[i], p[0], p[1], p[2], rd32(l[i] + 0xc));
    }
}

// A boss can run more than one state machine (body, mouth, eye): every field of Scaldera (profile 0xa9) that points at a StateID is logged on change.
static void watch_states(void) {
    static uint64_t a, last[24];
    static int off[24], n;
    static unsigned logged;
    uint64_t t = nth_actor(0xa9, 0);
    if (!t) return;
    if (t != a || (n < 24 && g_frame % 120 == 0)) {
        if (t != a) a = t, n = 0;
        for (int o = 0x200; o < 0x8000 && n < 24; o += 8) {
            bool have = false;
            for (int k = 0; k < n; k++) have |= off[k] == o;
            uint64_t p = rd64(t + (uint64_t)o);
            if (have || p < MAIN_BASE || p >= MAIN_BASE + 0x3000000ull || !state_name(p)) continue;
            off[n] = o, last[n] = 0, n++;
        }
    }
    for (int k = 0; k < n; k++) {
        uint64_t p = rd64(t + (uint64_t)off[k]);
        if (p == last[k]) continue;
        last[k] = p;
        const char *s = state_name(p);
        if (s && logged < 3000) logged++, LOG("[cprobe] f%llu a9state +%#x %s\n", (unsigned long long)g_frame, off[k], s);
    }
}

static void watch(void) {
    uint64_t l[1024];
    int n = list(l, 1024);
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl)) return;
    for (int i = 0; i < g_nw; i++) g_w[i].live = false;
    for (int i = 0; i < n; i++) {
        uint16_t prof = rd16(l[i] + 0x10);
        bool want = false;
        for (int k = 0; k < g_nwp; k++) want |= g_wp[k] == prof;
        if (!want) continue;
        Watch *w = NULL;
        for (int k = 0; k < g_nw; k++)
            if (g_w[k].a == l[i] && g_w[k].prof == prof) w = &g_w[k];
        bool fresh = !w;
        if (!w) {
            if (g_nw >= 96) continue;
            w = &g_w[g_nw++];
            memset(w, 0, sizeof *w);
            w->a = l[i], w->prof = prof;
        }
        w->live = true;
        // the classes whose state machine is known (coop_enemy.c's DEATH table: manager + 0x20); the others by search
        if (!w->smoff) w->smoff = prof == 0x17e ? 0x1948 : prof == 0x16e ? 0x1560 : prof == 0xa9 ? 0x8d0 : g_frame % 10 == 0 ? find_state_off(l[i]) : 0;
        const char *st = w->smoff ? state_name(rd64(l[i] + (uint64_t)w->smoff)) : NULL;
        uint16_t hp = rd16(l[i] + 0x42e);
        const float *p = fp(l[i] + 0x144), *me = fp(pl + 0x144);
        float d = sqrtf((p[0] - me[0]) * (p[0] - me[0]) + (p[2] - me[2]) * (p[2] - me[2]));
        if (fresh || hp != w->hp || st != w->state) {
            static unsigned logged;
            if (logged < 4000 && (fresh || hp != w->hp || d < 2000.0f)) {
                logged++;
                LOG("[cprobe] f%llu %x %#llx %s hp %u -> %u state %s -> %s (+%#x) at %.0f %.0f %.0f dist %.0f\n", (unsigned long long)g_frame, prof, (unsigned long long)l[i], fresh ? "new" : "chg", w->hp, hp,
                    w->state ? strstr(w->state, "StateID_") + 8 : "-", st ? strstr(st, "StateID_") + 8 : "-", w->smoff, p[0], p[1], p[2], d);
            }
            if (!fresh && st != w->state && st) {
                const char *nm = strstr(st, "StateID_") + 8;
                for (int k = 0; k < g_nrule; k++)
                    if (g_rule[k].prof == prof && !strcmp(g_rule[k].state, nm)) {
                        LOG("[cprobe] f%llu rule: %x entered %s -> hold %s after %d for %d\n", (unsigned long long)g_frame, prof, nm, g_rule[k].name, g_rule[k].after, g_rule[k].frames);
                        if (!strcmp(g_rule[k].name, "put")) g_put.on = true, g_put.from = g_frame + (uint64_t)g_rule[k].after, g_put.to = g_put.from + (uint64_t)g_rule[k].frames;
                        else if (!strcmp(g_rule[k].name, "goto")) g_jump.at = g_frame + (uint64_t)g_rule[k].after, g_jump.prof = prof, g_jump.dist = g_rule[k].frames;
                        else hold(g_rule[k].name, g_rule[k].after, g_rule[k].frames);
                    }
            }
            w->state = st, w->hp = hp;
        }
    }
    for (int i = 0; i < g_nw;) {
        if (g_w[i].live) { i++; continue; }
        LOG("[cprobe] f%llu %x %#llx gone (hp %u, state %s)\n", (unsigned long long)g_frame, g_w[i].prof, (unsigned long long)g_w[i].a, g_w[i].hp, g_w[i].state ? strstr(g_w[i].state, "StateID_") + 8 : "-");
        g_w[i] = g_w[--g_nw];
    }
}

void combat_probe_tick(Cpu *c) {
    g_cpu = c;
    if (g_on < 0) {
        const char *e = getenv("LARECOMP_CPROBE");
        g_on = e && *e == '1';
        const char *w = getenv("LARECOMP_CPROBE_WATCH");
        if (!w || !*w) w = "17e,16e,a9";
        while (g_on && g_nwp < 8) {
            unsigned p;
            if (sscanf(w, "%x", &p) != 1) break;
            g_wp[g_nwp++] = (uint16_t)p;
            w = strchr(w, ',');
            if (!w) break;
            w++;
        }
    }
    if (!g_on) return;
    uint64_t f = renderer_present_count();
    if (f == g_frame) return;
    g_frame = f;
    {
        static int first = 1;
        const char *e = getenv("LARECOMP_CPROBE_AUTO");  // (it starts when his room is loaded: its bomb flowers are there)
        if (first && e && (*e == '1' || *e == '2') && nth_actor(0x1aa, 0)) first = 0, g_auto.on = *e - '0', g_auto.t0 = f, LOG("[cprobe] f%llu Scaldera autopilot on (LARECOMP_CPROBE_AUTO)\n", (unsigned long long)f);
    }
    if (f % 6 == 0) read_cmd();
    watch();
    watch_states();
    {
        uint64_t t = nth_actor(0xa9, 0), l[1024];
        static int ph = -1;
        static uint64_t ph_at;
        int p = t ? rd8(t + 0x53df) : -1;
        if (p != ph) {
            ph = p, ph_at = f;
            if (t) LOG("[cprobe] f%llu a9 phase %d, scale %.2f, mouth rel %.0f %.0f %.0f, yaw %d\n", (unsigned long long)f, p, fp(t + 0x150)[0], fp(t + 0x534c)[0] - fp(t + 0x144)[0], fp(t + 0x534c)[1] - fp(t + 0x144)[1], fp(t + 0x534c)[2] - fp(t + 0x144)[2], *(int16_t *)(uintptr_t)(t + 0x13e));
        }
        {
            // his Damage state (execute main+0x22d4b0): +0x53c4 = sword hits on the eye in this window, +0x53e1 = shell stage (hits wanted = min(stage, 4) + 2),
            // +0x53ee = "last stand": set there once his health is 12 or less. The eye-hit code (main+0x238154) keeps his health at 12 or more until it is set,
            // and only with it set does a hit that leaves 0 change the state to Dead.
            static int hits = -1, stage = -1, last = -1;
            int h = t ? (int)rd32(t + 0x53c4) : -1, sg = t ? rd8(t + 0x53e1) : -1, ls = t ? rd8(t + 0x53ee) : -1;
            if (t && (h != hits || sg != stage || ls != last))
                LOG("[cprobe] f%llu a9 eye hits %d, shell stage %d, last stand %d, health %u\n", (unsigned long long)f, h, sg, ls, rd16(t + 0x42e));
            if (t && ls == 1 && h != hits) probe_shot("laststand");
            hits = h, stage = sg, last = ls;
        }
        const char *st = t ? state_name(rd64(t + 0x8d0)) : NULL;
        if (g_mouth && p == 2 && f >= ph_at + (uint64_t)g_mouth_after && f < ph_at + (uint64_t)(g_mouth_after + g_mouth_frames) && st && strstr(st, "FireAttack")) {
            int n = list(l, 1024);
            uint32_t want = 1;  // Link's own bomb (params 3); with an empty bag a bomb flower (params 1) is taken instead
            for (int i = 0; i < n; i++)
                if (rd16(l[i] + 0x10) == 0x1aa && rd32(l[i] + 0xc) == 3) want = 3;
            bool done = false;
            for (int i = 0; i < n && !done; i++)
                if (rd16(l[i] + 0x10) == 0x1aa && rd32(l[i] + 0xc) == want) {
                    done = true;
                    for (int k = 0; k < 3; k++) fp(l[i] + 0x144)[k] = fp(t + 0x534c)[k] + g_mouth_d[k];
                    static uint64_t said;
                    if (f - said > 15) said = f, LOG("[cprobe] f%llu SCRIPTED bomb into the mouth at %.0f %.0f %.0f\n", (unsigned long long)f, fp(t + 0x534c)[0], fp(t + 0x534c)[1], fp(t + 0x534c)[2]);
                }
        }
    }
    if (f % 10 == 0) {  // (Link's own bomb, params 3, against Scaldera: is it being sucked in?)
        uint64_t t = nth_actor(0xa9, 0), l[1024];
        int n = t ? list(l, 1024) : 0;
        static unsigned said;
        for (int i = 0; i < n && said < 600; i++)
            if (rd16(l[i] + 0x10) == 0x1aa && rd32(l[i] + 0xc) == 3 && (f % 10 == 0 || (g_mouth && t && rd8(t + 0x53df) == 2)) && fabsf(fp(l[i] + 0x144)[0] - fp(t + 0x144)[0]) < 900.0f)
                said++, LOG("[cprobe] f%llu bomb rel a9 %.0f %.0f %.0f\n", (unsigned long long)f, fp(l[i] + 0x144)[0] - fp(t + 0x144)[0], fp(l[i] + 0x144)[1] - fp(t + 0x144)[1], fp(l[i] + 0x144)[2] - fp(t + 0x144)[2]);
    }
    jump_tick();
    auto_tick();
    watch_new();
    if (g_put.on && f >= g_put.from) {
        if (f >= g_put.to) g_put.on = false;
        else {
            uint64_t t = nth_actor(g_put.at, 0);
            uint64_t l[1024];
            int n = list(l, 1024);
            for (int i = 0; t && i < n; i++) {
                if (rd16(l[i] + 0x10) != g_put.prof || (g_put.params >= 0 && rd32(l[i] + 0xc) != (uint32_t)g_put.params)) continue;
                for (int k = 0; k < 3; k++) fp(l[i] + 0x144)[k] = fp(t + 0x144)[k] + g_put.d[k];
                if (g_put.sweep && g_put.to > g_put.from) fp(l[i] + 0x144)[0] += (g_put.to_x - g_put.d[0]) * (float)(f - g_put.from) / (float)(g_put.to - g_put.from);
                static uint64_t said;
                if (f - said > 30) said = f, LOG("[cprobe] f%llu SCRIPTED put %x at %.0f %.0f %.0f\n", (unsigned long long)f, g_put.prof, fp(l[i] + 0x144)[0], fp(l[i] + 0x144)[1], fp(l[i] + 0x144)[2]);
            }
        }
    }
}

// (input_frame, every presented frame)
void combat_probe_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (g_on != 1) return;
    uint64_t f = renderer_present_count();
    int keep = 0;
    for (int i = 0; i < g_nhold; i++) {
        Hold h = g_hold[i];
        if (f >= h.to) continue;
        g_hold[keep++] = h;
        if (f < h.from) continue;
        if (h.bit >= 0) *btn |= 1ull << h.bit;
        if (h.lx) *lx = h.lx;
        if (h.ly) *ly = h.ly;
        if (h.rx) *rx = h.rx;
        if (h.ry) *ry = h.ry;
    }
    g_nhold = keep;
}
