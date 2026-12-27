// Sword probe (test aid, off unless LARECOMP_SSHD_SWORD_PROBE=1): what the game itself makes of the VR sword motion.
// Game thread, once per camera update (called from rt_coop_avatar_tick). Logs, as they change:
//   Link (dAcPy_c, main+0x1826ad0): the slash direction bits u16 +0x41e (the VR fork's finding: 0x1 down, then counter-clockwise: 0x2 down-right, 0x4 right, 0x8 up-right,
//   0x10 up, 0x20 up-left, 0x40 left, 0x80 down-left), the action +0x468 (0x30 = spin attack, 0x49 = shield raised), the action flags +0x460, and the sword line +0x66e4
//   (four world points: tip, base, last frame's) with its distance from Link's centre (sheathed ~20 units, drawn 47+);
//   the start of every swing (main+0xa6d158, called directly by Link's code, so seen by the function-entry hook below with its caller);
//   every enemy of the TYPES table: health u16 +0x42e changes, so a hit is a line with the distance and Link's slash bits at that moment.
// LARECOMP_SSHD_PROBE_GOTO=<frames>,<dist>[,<every>]: that many presents after the first enemy was seen, put Link <dist> units from the nearest live enemy,
//   facing it (a test aid, like coop_enemy's GOTO), again every <every> presents (default 150) when he is far from every enemy.
// LARECOMP_SSHD_PROBE_GOTO_MS=<ms>,<dist>[,<every ms>]: the same by real time (a headset runs slower than 60 fps and the synthetic script runs by the clock).
// LARECOMP_SSHD_PROBE_DIFF=<n>: also log (at most n lines) which u32 words of Link +0x3f0..+0x4c0 changed on every tick (finds the swing / sword-drawn state).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "kat_dash.h"

extern uint64_t renderer_present_count(void);
extern uint64_t plat_now_ns(void);

#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define PLAYER_CENTRE (MAIN_BASE + 0x1829a30ull)
#define SWING_START (MAIN_BASE + 0xa6d158ull)
#define A_PROFILE 0x10
#define A_LIFE 0x12
#define A_DELETE 0x13
#define A_ROT 0x13c
#define A_POS 0x144
#define A_HP 0x42e
#define A_LIST 0x40
#define L_SLASH 0x41e
#define L_FLAGS 0x460
#define L_ACTION 0x468
#define L_LINE 0x66e4

static const struct { uint16_t profile; const char *name; } ET[] = {
    {0x16d, "bat"}, {0x155, "chuchu"}, {0x16e, "dekubaba"}, {0x17e, "bokoblin"}, {0x170, "remlit"}, {0x1a5, "aracha"}, {0x15c, "octorok"}, {0xc1, "moblin"},
    {0x158, "geko"}, {0x175, "staldra"}, {0x167, "stalfos"}, {0x169, "skulltula"}, {0x190, "walltula"}, {0x171, "lizalfos"}, {0x17f, "bokoblin_e"},
    {0x184, "cursed_bokoblin"}, {0x168, "stalmaster"}, {0x17a, "bokoblin_hoc"}, {0x17b, "bokoblin_oc"}, {0x180, "bokoblin_archer"},
};
#define NET ((int)(sizeof ET / sizeof *ET))

static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }
// (reads of the game's memory: the render thread doing one is reported in its check mode, nvn/render_thread.h)
#include "../nvn/render_thread.h"
#define rd64(a) (rthr_live_note(a), rd64_(a))
#define rd32(a) (rthr_live_note(a), rd32_(a))
#define rd16(a) (rthr_live_note(a), rd16_(a))
#define rd8(a) (rthr_live_note(a), rd8_(a))
static uint64_t rd64_(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint16_t rd16_(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint8_t rd8_(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static float *fp(uint64_t a) { return (float *)(uintptr_t)a; }

static int g_on = -1;
static volatile uint64_t g_swing_frames[64];   // present frame + caller of every swing start seen by the entry hook (filled on the game thread, read there)
static volatile uint64_t g_swing_lr[64];
static volatile int g_swing_n, g_swing_read;

// LARECOMP_SSHD_PROBE_FN=<hex addr guest>[,...]: log (frame, caller, x0) of the first 40 entries of each of these functions (find which game function runs when an input does something)
static uint64_t g_fn_list[16];
static int g_fn_n = -1, g_fn_seen[16];
void sword_fn_hook(uint64_t a, uint64_t lr, uint64_t x0) {
    if (g_fn_n < 0) {
        g_fn_n = 0;
        const char *e = getenv("LARECOMP_SSHD_PROBE_FN");
        for (const char *p = e; p && *p && g_fn_n < 16;) { g_fn_list[g_fn_n++] = strtoull(p, (char **)&p, 16); while (*p == ',' || *p == ' ') p++; }
    }
    for (int i = 0; i < g_fn_n; i++)
        if (g_fn_list[i] == a && g_fn_seen[i] < 40) { g_fn_seen[i]++; fprintf(stderr, "[probe] f%llu FN %llx entered from main+%#llx x0 %llx\n", (unsigned long long)renderer_present_count(), (unsigned long long)a, (unsigned long long)(lr - MAIN_BASE), (unsigned long long)x0); }
    if (a != SWING_START) return;
    int n = g_swing_n;
    if (n - g_swing_read < 64) {
        g_swing_frames[n & 63] = renderer_present_count();
        g_swing_lr[n & 63] = lr - MAIN_BASE;
        (void)x0;
        g_swing_n = n + 1;
    }
}

typedef struct { uint64_t a; int hp; bool seen_dead; } En;
static En g_en[64];
static int g_nen;

static int et_of(uint16_t prof) {
    for (int i = 0; i < NET; i++) if (ET[i].profile == prof) return i;
    return -1;
}

// The game's own "controls" option lives at main+0x1932358 (u32): 0 = motion controls, 1 = button controls (measured: the milestone saves read 0, the real 100 % save, played with buttons, reads 1; with 1 the game
// ignores the six-axis feed - no swing, no draw - and with 0 forced the same save swings, stabs, spins and raises the shield from the synthetic controllers). While the dual Joy-Con feed (VR controllers) is on,
// motion controls are what the player holds, so the option is held at 0. LARECOMP_SSHD_KEEP_CONTROL_OPTION=1 leaves it alone.
bool input_joydual_on(void);
bool input_joydual_buttons(void);
static void motion_option_tick(void) {
    static int keep = -1;
    if (keep < 0) { const char *e = getenv("LARECOMP_SSHD_KEEP_CONTROL_OPTION"); keep = e && atoi(e) != 0; }
    if (keep) return;
    extern void input_card_tick(void), input_card_switched(bool on);
    input_card_tick();   // (stands still while the game shows its controller card: input.c presses Y then)
    const int want = input_joydual_on() ? 0 : input_joydual_buttons() ? 1 : -1;
    if (want < 0) return;
    volatile uint32_t *o = (volatile uint32_t *)(uintptr_t)(MAIN_BASE + 0x1932358ull);
    if (*o == (uint32_t)want || rd64(PLAYER) == 0) return;
    input_card_switched(want == 0);
    static int said = -1;
    if (said != want) said = want, LOG("[input] the game's controls option read %u: held at %d (%s)\n", (unsigned)*o, want, want ? "button controls: no hands" : "motion controls: the VR controllers feed the six-axis sensors");
    *o = (uint32_t)want;
}

int sshd_sword_drawn(void);
bool sshd_sword_blade(float d[3]);
static void sky_log_tick(void);
// LARECOMP_SSHD_DASH_LOG=1: one line a game update with Link's place, stamina (+0x64d8) and held buttons (+0x63f8), to measure his speed per button. =2: the game's controls option is also held at
// button controls (a pad run on a save set to motion controls). Off unless set; a test aid.
static void dash_log_tick(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_DASH_LOG"); on = e ? atoi(e) : 0; }
    const uint64_t pl = on ? rd64(PLAYER) : 0;
    if (!pl) return;
    volatile uint32_t *opt = (volatile uint32_t *)(uintptr_t)(MAIN_BASE + 0x1932358ull);
    if (on == 2) *opt = 1;
    const float *pos = fp(pl + A_POS);
    LOG("[dash] f%llu ns %llu pos %.2f %.2f %.2f stamina %u held %#x action %#x option %u\n", (unsigned long long)renderer_present_count(), (unsigned long long)plat_now_ns(), (double)pos[0], (double)pos[1], (double)pos[2],
        (unsigned)rd32(pl + 0x64d8), (unsigned)rd32(pl + 0x63f8), (unsigned)rd32(pl + L_ACTION), (unsigned)*opt);
}
bool sshd_sky_allowed(void);
void sword_probe_tick(void *cpu) {
    (void)cpu;
    motion_option_tick();
    dash_log_tick();
    sky_log_tick();
    if (g_on < 0) {
        const char *e = getenv("LARECOMP_SSHD_SWORD_PROBE");
        g_on = e && atoi(e) != 0;
        if (g_on) { extern volatile int g_fnprof, g_fnprof_hooks; g_fnprof_hooks = 1; g_fnprof = 1; LOG("[probe] sword probe on\n"); }
    }
    if (!g_on) return;
    static uint64_t last_frame;
    uint64_t frame = renderer_present_count();
    if (frame == last_frame) return;
    last_frame = frame;
    { extern volatile int g_fnprof, g_fnprof_hooks; g_fnprof_hooks = 1; g_fnprof = 1; }   // (quality.c clears them outside the world)
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return;
    float *lp = fp(pl + A_POS);
    static uint16_t slash = 0xffff;
    static uint32_t action = 0xffffffffu, flags = 0xffffffffu;
    uint16_t s = rd16(pl + L_SLASH);
    uint32_t act = rd32(pl + L_ACTION), fl = rd32(pl + L_FLAGS);
    const float *centre = fp(PLAYER_CENTRE);
    const float *line = fp(pl + L_LINE);   // tip, base, last tip, last base
    float tipd = sqrtf((line[0] - centre[0]) * (line[0] - centre[0]) + (line[1] - centre[1]) * (line[1] - centre[1]) + (line[2] - centre[2]) * (line[2] - centre[2]));
    float based = sqrtf((line[3] - centre[0]) * (line[3] - centre[0]) + (line[4] - centre[1]) * (line[4] - centre[1]) + (line[5] - centre[2]) * (line[5] - centre[2]));
    while (g_swing_read < g_swing_n) {
        int i = g_swing_read++ & 63;
        LOG("[probe] f%llu SWING START (main+0xa6d158) called from main+%#llx; slash bits %#x action %#x tip %.0f base %.0f from centre\n", (unsigned long long)g_swing_frames[i],
            (unsigned long long)g_swing_lr[i], (unsigned)s, (unsigned)act, (double)tipd, (double)based);
    }
    if (s != slash) { LOG("[probe] f%llu slash bits %#x -> %#x (action %#x, line tip %.0f base %.0f from centre)\n", (unsigned long long)frame, slash == 0xffff ? 0 : (unsigned)slash, (unsigned)s, (unsigned)act, (double)tipd, (double)based); slash = s; }
    if (act != action) { LOG("[probe] f%llu action %#x -> %#x (slash %#x)\n", (unsigned long long)frame, action == 0xffffffffu ? 0 : (unsigned)action, (unsigned)act, (unsigned)s); action = act; }
    if (fl != flags) { LOG("[probe] f%llu flags %#x -> %#x\n", (unsigned long long)frame, flags == 0xffffffffu ? 0 : (unsigned)flags, (unsigned)fl); flags = fl; }
    {   // sword drawn: the line's base point is near him sheathed (~20) and far when drawn (47+); log the changes of that verdict
        static int drawn = -1, cnt;
        int d = based > 30.0f ? 1 : 0;
        if (d != drawn && ++cnt > 2) { cnt = 0; drawn = d; LOG("[probe] f%llu sword %s (line base %.0f from his centre)\n", (unsigned long long)frame, d ? "DRAWN" : "sheathed", (double)based); }
        else if (d == drawn) cnt = 0;
    }
    {   // LARECOMP_SSHD_PROBE_DIFF
        static int diff = -2, lines;
        static uint32_t prev[(0x4c0 - 0x3f0) / 4];
        static bool have;
        if (diff == -2) { const char *e = getenv("LARECOMP_SSHD_PROBE_DIFF"); diff = e ? atoi(e) : 0; }
        if (diff > 0 && lines < diff) {
            char b[400];
            int o = 0, n = 0;
            for (int i = 0; i < (0x4c0 - 0x3f0) / 4; i++) {
                uint32_t v = rd32(pl + 0x3f0 + 4 * (uint64_t)i);
                if (have && v != prev[i] && o < 360) o += snprintf(b + o, sizeof b - (size_t)o, " +%#x %08x>%08x", 0x3f0 + 4 * i, prev[i], v), n++;
                prev[i] = v;
            }
            if (n && n < 14) { lines++; LOG("[probe] f%llu diff:%s\n", (unsigned long long)frame, b); }
            have = true;
        }
    }
    {   // the control scheme globals the shield branch tests (main+0x193235c u8 == 6 and main+0x1932358 u32 == 1: motion controls; else the button branch reads Link +0x6394 bit 4)
        static int g35c = -1, g358 = -1, lines4;
        { static int set = -2; if (set == -2) { const char *e = getenv("LARECOMP_SSHD_PROBE_SET358"); set = e ? atoi(e) : -1; } if (set >= 0) *(volatile uint32_t *)(uintptr_t)(MAIN_BASE + 0x1932358ull) = (uint32_t)set; }   // (experiment: the flag the shield branch tests)
        int a = rd8(MAIN_BASE + 0x193235cull);
        int b = (int)rd32(MAIN_BASE + 0x1932358ull);
        if ((a != g35c || b != g358) && lines4++ < 60) { LOG("[probe] f%llu control scheme globals: main+0x193235c = %d, main+0x1932358 = %d (was %d, %d)\n", (unsigned long long)frame, a, b, g35c, g358); g35c = a, g358 = b; }
        static uint32_t p94 = 0xffffffffu;
        uint32_t w94 = rd32(pl + 0x6394);
        if (w94 != p94 && lines4++ < 60) { LOG("[probe] f%llu Link +0x6394 %08x > %08x\n", (unsigned long long)frame, p94, w94); p94 = w94; }
    }
    {   // Link +0x63e8..+0x6400: the control block's byte the shield branch tests (+0x63f1 bit 6); logged on every change (at most 300 lines)
        static uint32_t prev3[6];
        static bool have3;
        static int lines3;
        char b[200];
        int o = 0;
        for (int i = 0; i < 6; i++) {
            uint32_t v = rd32(pl + 0x63e8 + 4 * (uint64_t)i);
            if (have3 && v != prev3[i] && o < 180) o += snprintf(b + o, sizeof b - (size_t)o, " +%#x %08x>%08x", 0x63e8 + 4 * i, prev3[i], v);
            prev3[i] = v;
        }
        if (o && lines3 < 300) { lines3++; LOG("[probe] f%llu shieldblk:%s\n", (unsigned long long)frame, b); }
        have3 = true;
    }
    {   // LARECOMP_SSHD_PROBE_DIFF2=<n>: the same for Link +0x6378..+0x6460, the player's own copy of the controls (the shield's trigger bit is at +0x63f1 bit 6)
        static int diff2 = -2, lines2;
        static uint32_t prev2[(0x6460 - 0x6378) / 4];
        static bool have2;
        if (diff2 == -2) { const char *e = getenv("LARECOMP_SSHD_PROBE_DIFF2"); diff2 = e ? atoi(e) : 0; }
        if (diff2 > 0 && lines2 < diff2) {
            char b[400];
            int o = 0, n = 0;
            for (int i = 0; i < (0x6460 - 0x6378) / 4; i++) {
                uint32_t v = rd32(pl + 0x6378 + 4 * (uint64_t)i);
                if (have2 && v != prev2[i] && o < 360) o += snprintf(b + o, sizeof b - (size_t)o, " +%#x %08x>%08x", 0x6378 + 4 * i, prev2[i], v), n++;
                prev2[i] = v;
            }
            if (n && n < 12) { lines2++; LOG("[probe] f%llu ctl:%s\n", (unsigned long long)frame, b); }
            have2 = true;
        }
    }
    {   // LARECOMP_SSHD_PROBE_WARP=<x>,<y>,<z>[,<frames>]: once, that many presents (default 120) after Link first exists, put him there (the view heading is left alone: first person turns him to it)
        static int armed = -2, done;
        static float wp[3];
        static long wf = 120;
        static uint64_t first;
        if (armed == -2) { const char *e = getenv("LARECOMP_SSHD_PROBE_WARP"); armed = e && sscanf(e, "%f,%f,%f,%ld", &wp[0], &wp[1], &wp[2], &wf) >= 3; }
        if (armed > 0 && !done) {
            extern uint64_t autoload_t0(void);
            uint64_t t0 = autoload_t0();   // (the title screen's Link exists long before the world: count from the autoload's in-the-world frame)
            if (t0 && !first) first = t0;
            if (first && frame >= first + (uint64_t)wf) {
                static const int SPOTS[] = {A_POS, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
                static const int MT[3] = {0x200, 0x210, 0x220};
                float d3[3];
                for (int k = 0; k < 3; k++) d3[k] = wp[k] - lp[k];
                for (unsigned q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) { float *v = fp(pl + (uint64_t)SPOTS[q]); for (int k = 0; k < 3; k++) v[k] += d3[k]; }
                for (int k = 0; k < 3; k++) *fp(pl + (uint64_t)MT[k]) += d3[k], fp(PLAYER_CENTRE)[k] += d3[k];
                done = 1;
                LOG("[probe] f%llu WARP: Link put at %.0f %.0f %.0f\n", (unsigned long long)frame, (double)wp[0], (double)wp[1], (double)wp[2]);
            }
        }
    }
    {   // enemies: walk the actor list
        uint64_t n = pl + A_LIST;
        for (int i = 0; i < 8192; i++) { uint64_t prev = rd64(n + 8); if (!gp(prev)) break; n = prev; }
        static uint64_t first_seen;
        float best = 1e9f;
        uint64_t best_a = 0;
        for (int i = 0; i < 8192 && gp(n); i++, n = rd64(n)) {
            uint64_t a = rd64(n + 16);
            if (!gp(a) || rd8(a + A_LIFE) != 1 || rd8(a + A_DELETE) != 0) continue;
            int t = et_of(rd16(a + A_PROFILE));
            if (t < 0) continue;
            float *ep = fp(a + A_POS);
            float d = sqrtf((ep[0] - lp[0]) * (ep[0] - lp[0]) + (ep[2] - lp[2]) * (ep[2] - lp[2]));
            int hp = rd16(a + A_HP), k = -1;
            for (int j = 0; j < g_nen; j++) if (g_en[j].a == a) k = j;
            if (k < 0 && g_nen < 64) {
                k = g_nen++, g_en[k].a = a, g_en[k].hp = hp;
                if (!first_seen) first_seen = frame;
                LOG("[probe] f%llu enemy %s #%u at %.0f %.0f %.0f hp %d, %.0f from Link\n", (unsigned long long)frame, ET[t].name, rd16(a + 0x136), (double)ep[0], (double)ep[1], (double)ep[2], hp, (double)d);
            } else if (k >= 0 && hp != g_en[k].hp) {
                LOG("[probe] f%llu HIT %s #%u hp %d -> %d, %.0f from Link, his slash bits %#x action %#x\n", (unsigned long long)frame, ET[t].name, rd16(a + 0x136), g_en[k].hp, hp, (double)d, (unsigned)s, (unsigned)act);
                g_en[k].hp = hp;
            }
            if (hp > 0 && d < best && ET[t].name[0] == 'b' && ET[t].name[1] == 'o') best = d, best_a = a;   // (the GOTO / FETCH aid goes for Bokoblins: they are the ones that stand and fight)
        }
        {   // the nearest live Bokoblin every 30 presents while it is within 600 units: where, how far, health, its first state words (what it is doing)
            static int nn;
            if (best_a && best < 600.0f && frame % 30 == 0 && nn++ < 300) {
                float *ep2 = fp(best_a + A_POS);
                LOG("[probe] f%llu near bokoblin at %.0f %.0f %.0f, %.0f from Link (Link %.0f %.0f %.0f yaw %d) hp %u\n", (unsigned long long)frame, (double)ep2[0], (double)ep2[1], (double)ep2[2], (double)best, (double)lp[0], (double)lp[1], (double)lp[2], (int)(int16_t)rd16(pl + A_ROT + 2), (unsigned)rd16(best_a + A_HP));
            }
        }
        static long gf = -2, gd = 150, ge = 150;
        static uint64_t gnext;
        if (gf == -2) {
            const char *e = getenv("LARECOMP_SSHD_PROBE_GOTO");
            gf = e ? atol(e) : -1;
            if (e && strchr(e, ',')) { gd = atol(strchr(e, ',') + 1); if (strchr(strchr(e, ',') + 1, ',')) ge = atol(strchr(strchr(e, ',') + 1, ',') + 1); }
        }
        static long gms = -2, gmd = 140, gme = 2500;
        static uint64_t first_ns, gnext_ns;
        if (gms == -2) {
            const char *e = getenv("LARECOMP_SSHD_PROBE_GOTO_MS");
            gms = e ? atol(e) : -1;
            if (e && strchr(e, ',')) { gmd = atol(strchr(e, ',') + 1); if (strchr(strchr(e, ',') + 1, ',')) gme = atol(strchr(strchr(e, ',') + 1, ',') + 1); }
        }
        if (first_seen && !first_ns) first_ns = plat_now_ns();
        bool by_ms = gms >= 0 && first_ns && plat_now_ns() >= first_ns + (uint64_t)gms * 1000000ull && plat_now_ns() >= gnext_ns;
        if (by_ms) gd = gmd;
        if (((gf >= 0 && first_seen && frame >= first_seen + (uint64_t)gf && frame >= gnext) || by_ms) && best_a && best > (float)gd + 120.0f) {
            float *ep = fp(best_a + A_POS);
            float dx = ep[0] - lp[0], dz = ep[2] - lp[2], l = sqrtf(dx * dx + dz * dz);
            if (l > 1.0f) {
                static const int SPOTS[] = {A_POS, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
                static const int MT[3] = {0x200, 0x210, 0x220};
                // first person: Link follows the view, so the enemy is put in front of the VIEW (Link stands gd units behind it along the view heading) and Link turns to that heading
                float vh = 0, ux = dx / l, uz = dz / l;
                extern bool xr_fp_view_heading(float *h);
                bool fpv = xr_fp_view_heading(&vh);
                if (fpv) ux = sinf(vh), uz = cosf(vh);
                float to[3] = {ep[0] - ux * (float)gd, ep[1] + 20.0f, ep[2] - uz * (float)gd}, d3[3];
                if (fpv) { dx = ux, dz = uz; }
                for (int k = 0; k < 3; k++) d3[k] = to[k] - lp[k];
                static int fetch = -1;
                if (fetch < 0) { const char *e = getenv("LARECOMP_SSHD_PROBE_FETCH"); fetch = e && atoi(e) != 0; }
                if (fetch) {   // put the ENEMY in front of Link instead (lock-on and the follow-the-view rule keep moving Link): gd units ahead along the heading
                    float hx = fpv ? ux : sinf((float)(int16_t)rd16(pl + A_ROT + 2) * 3.14159265f / 32768.0f), hz = fpv ? uz : cosf((float)(int16_t)rd16(pl + A_ROT + 2) * 3.14159265f / 32768.0f);
                    float np[3] = {lp[0] + hx * (float)gd, lp[1], lp[2] + hz * (float)gd};
                    for (int k = 0; k < 3; k++) { ep[k] = np[k]; fp(best_a + 0x120)[k] = np[k]; }
                    LOG("[probe] f%llu FETCH: the nearest enemy put %ld units ahead of Link (was %.0f away)\n", (unsigned long long)frame, gd, (double)best);
                    gnext = frame + (uint64_t)ge;
                    if (by_ms) gnext_ns = plat_now_ns() + (uint64_t)gme * 1000000ull;
                    goto fetched;
                }
                for (unsigned q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) { float *v = fp(pl + (uint64_t)SPOTS[q]); for (int k = 0; k < 3; k++) v[k] += d3[k]; }
                for (int k = 0; k < 3; k++) *fp(pl + (uint64_t)MT[k]) += d3[k], fp(PLAYER_CENTRE)[k] += d3[k];
                *(int16_t *)(uintptr_t)(pl + A_ROT + 2) = (int16_t)(int)(atan2f(dx, dz) * (32768.0f / 3.14159265f));
                LOG("[probe] f%llu GOTO: Link put %ld units from the nearest enemy (was %.0f)\n", (unsigned long long)frame, gd, (double)best);
            }
            fetched:;
            gnext = frame + (uint64_t)ge;
            if (by_ms) gnext_ns = plat_now_ns() + (uint64_t)gme * 1000000ull;
        }
    }
}

// ---- game state for the first-person held items (xr_body.c): read straight from Link, cheap, whatever LARECOMP_SSHD_SWORD_PROBE says
// Sword drawn: the swept line's base point is ~20 units from his centre sheathed (on his back) and 47-125 drawn (VR fork measurement in Faron Woods); more than 30 for 3 reads counts as
// drawn, under 25 for 6 reads as sheathed. Read from the render thread (guest memory, no lock: a torn float only costs one read).
// (render thread, nvn/render_thread.h: the render thread gets these as they were when the frame it draws was queued: captured on the game thread)
#include "../nvn/render_thread.h"
#include "../xr/xr_view.h"
static struct { int drawn; bool shield, spin, sky_ok; int charge; } g_sword_sh[2] = {{-1, false, false, false, 0}, {-1, false, false, false, 0}};
RTHR_SHARE_CTOR(g_sword_sh, false)
static int sword_drawn_live(void);
static bool shield_raised_live(void), spinning_live(void), sky_allowed_live(void);
static int sky_charge_live(void);
static void sword_capture(void) { g_sword_sh[0].drawn = sword_drawn_live(), g_sword_sh[0].shield = shield_raised_live(), g_sword_sh[0].spin = spinning_live(), g_sword_sh[0].sky_ok = sky_allowed_live(), g_sword_sh[0].charge = sky_charge_live(); }
__attribute__((constructor)) static void sword_capture_ctor(void) { rthr_capture(sword_capture); }
int sshd_sword_drawn(void) { return rthr_render() ? g_sword_sh[1].drawn : sword_drawn_live(); }
bool sshd_shield_raised(void) { return rthr_render() ? g_sword_sh[1].shield : shield_raised_live(); }
bool sshd_spinning(void) { return rthr_render() ? g_sword_sh[1].spin : spinning_live(); }
bool sshd_sky_allowed(void) { return rthr_render() ? g_sword_sh[1].sky_ok : sky_allowed_live(); }   // (xr_controls.c: the raised sword)
int sshd_sky_charge(void) { return rthr_render() ? g_sword_sh[1].charge : sky_charge_live(); }        // 0 nothing, 1 charging, 2 charged (xr_controls.c: the rumble)
// Only a sword that has the Skyward Strike: the byte main+0x1671c6c is the sword in use, set from the item flags (main+0xddd3d0..0xddd460): 0 the Practice Sword, 1 Goddess, 2 Goddess Longsword,
// 3 Goddess White, 4 Master, 5 True Master, 6 none. With the Practice Sword nothing here touches the player's sword at all.
static bool sword_can_strike(void) { uint8_t t = rd8(MAIN_BASE + 0x1671c6cull); return t >= 1 && t <= 5; }
// The raised-sword state is for a player on his feet in the 3D world with the sword out: not climbing, hanging, swimming, crawling or on a rope (dAcPy_c::mActionFlags, +0x460), not spinning or
// raising the shield, no menu, map, conversation or cutscene. (An item in hand, riding the Loftwing: the sword is on his back then, so "drawn" says no.)
static bool sky_allowed_live(void) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE || !sword_can_strike() || sword_drawn_live() != 1) return false;
    if (rd32(pl + L_FLAGS) & (0x1000000u | 0x800000u | 0x400000u | 0x40000u | 0x20000u | 0x10000u | 0x40u)) return false;
    uint32_t a = rd32(pl + L_ACTION);
    return a != 0x30 && a != 0x49 && xr_view_state() == XV_PLAY && !xr_view_screen_mode() && !xr_view_menu_card();
}
static int sky_charge_live(void) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE || !sword_can_strike()) return 0;
    return (rd32(pl + 0x444) & 0x100000u) ? 2 : rd8(pl + 0x63b7) ? 1 : 0;
}
static int sword_drawn_live(void) {
    static int state = -1, up, down;
    static uint64_t frame;
    uint64_t f = renderer_present_count();
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return state;
    if (f == frame) return state;
    frame = f;
    const float *c = fp(PLAYER_CENTRE), *line = fp(pl + L_LINE);
    float d = sqrtf((line[3] - c[0]) * (line[3] - c[0]) + (line[4] - c[1]) * (line[4] - c[1]) + (line[5] - c[2]) * (line[5] - c[2]));
    if (!isfinite(d)) return state;
    if (d > 30.0f) { down = 0; if (++up >= 3) state = 1; }
    else if (d < 25.0f) { up = 0; if (++down >= 6) state = 0; }
    return state;
}
// what the treadmill's dash needs to know about him (kat_dash.h); false: no Link
bool sshd_dash_link(KatDashLink *out) {
    const uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return false;
    *out = (KatDashLink){rd32(pl + L_ACTION), rd32(pl + L_FLAGS), rd32(pl + 0x63f8), rd32(pl + 0x64d8), sshd_sword_drawn() == 1};
    return true;
}
// the sword's blade as the game has it: tip - base of its collider line, world. (Its Skyward Strike test, main+0xabfcb0..0xabfee0, takes this very vector.)
bool sshd_sword_blade(float d[3]) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return false;
    const float *line = fp(pl + L_LINE);
    for (int i = 0; i < 3; i++) d[i] = line[i] - line[3 + i];
    float l = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    return isfinite(l) && l > 1.0f;
}
// LARECOMP_SSHD_SKY_LOG=1 (off by default): a few lines a second about the Skyward Strike - both controllers' aim and grip (xr_controls.c), what the game makes of the sword, its charge
// counter (Link +0x63b7, up to +0x1a38) and the charged bit (+0x444 bit 0x100000)
static float ang_from_up(const float v[3]) { float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); return l > 1e-6f ? acosf(fmaxf(-1.0f, fminf(1.0f, v[1] / l))) * 57.29578f : -1.0f; }
static void sky_log_tick(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_SKY_LOG"); on = e && atoi(e) != 0; }
    if (!on) return;
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return;
    float bl[3] = {0, 0, 0};
    float blade = sshd_sword_blade(bl) ? ang_from_up(bl) : -1.0f;
    const float *z = fp(pl + 0x660c), *zp = fp(pl + 0x6630);
    float dz = acosf(fmaxf(-1.0f, fminf(1.0f, z[0] * zp[0] + z[1] * zp[1] + z[2] * zp[2]))) * 57.29578f;
    static float dz_max;
    static uint64_t last;
    static uint8_t cnt0, cnt_max;
    static uint32_t fl0;
    static unsigned resets;
    uint8_t cnt = rd8(pl + 0x63b7);
    uint32_t fl = rd32(pl + 0x444) & 0x100000u;
    if (dz > dz_max) dz_max = dz;
    if (cnt > cnt_max) cnt_max = cnt;
    if (cnt == 0 && cnt0 != 0 && !fl) resets++;
    cnt0 = cnt;
    uint64_t now = plat_now_ns();
    if (now - last < 250000000ull && fl == fl0) return;
    last = now, fl0 = fl;
    extern void xr_controls_dbg_line(char *b, int n);
    extern float g_sky_vis_deg, g_sky_vis_aim[3];
    char c[260];
    xr_controls_dbg_line(c, sizeof c);
    LOG("[sky] f%llu game: blade %.0f deg from up, zaxis (%.2f %.2f %.2f) step max %.1f deg, count %u (max %u) of %u resets %u%s timer %u action %#x anim %#x f464 %#x hold %d drawn %d sword %u allowed %d view %d flags460 %#x | seen: %.0f deg from up (aim frame %.2f %.2f %.2f) | %s\n",
        (unsigned long long)renderer_present_count(), (double)blade, (double)z[0], (double)z[1], (double)z[2], (double)dz_max, cnt, cnt_max, rd8(pl + 0x1a38), resets, fl ? " CHARGED" : "", rd16(pl + 0x641e),
        (unsigned)rd32(pl + 0x468), (unsigned)rd16(pl + 0x1a3c), (unsigned)rd32(pl + 0x464), rd64(pl + 0x2530) != 0, sshd_sword_drawn(), (unsigned)rd8(MAIN_BASE + 0x1671c6cull), sshd_sky_allowed(), (int)xr_view_state(), (unsigned)rd32(pl + L_FLAGS), (double)g_sky_vis_deg, (double)g_sky_vis_aim[0], (double)g_sky_vis_aim[1], (double)g_sky_vis_aim[2], c);
    dz_max = 0, cnt_max = 0;
}
static bool shield_raised_live(void) {
    uint64_t pl = rd64(PLAYER);
    return gp(pl) && rd64(pl) == PLAYER_VTABLE && rd32(pl + L_ACTION) == 0x49;
}
static bool spinning_live(void) {
    uint64_t pl = rd64(PLAYER);
    return gp(pl) && rd64(pl) == PLAYER_VTABLE && rd32(pl + L_ACTION) == 0x30;
}
// The game offers the Fatal Blow (its target can be finished: the decision code at main+0xa59898 sets Link +0x454 bit 0x80000 and the prompt). Read by xr_controls.c on the pose thread.
bool sshd_fatal_offered(void) {
    uint64_t pl = rd64(PLAYER);
    return gp(pl) && rd64(pl) == PLAYER_VTABLE && (rd32(pl + 0x454) & 0x80000u) != 0;
}
