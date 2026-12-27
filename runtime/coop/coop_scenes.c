// Skyward Sword HD co-op "scenes together" (sshd/docs/coop-scenes.md): the game side of sshd/coop/sshd_scenes.c. On with co-op and Settings > Multiplayer >
// "Scenes together" (LARECOMP_COOP_SCENES=0|1 wins). The probe for test runs: LARECOMP_SCENES_PROBE=1 logs the event manager and the message window; LARECOMP_SCENES_DRIVE="<frame>:<cmd>[;...]" (frames after Link first exists):
//   npcs            log the NPCs around Link
//   ls=<profile>    log the actors of one profile
//   talk            put Link in front of the nearest NPC and press A
//   goto=x,y,z      put Link there
//   press=<mask>    press these buttons for 3 frames (1 = A, 2 = B)
//   (LARECOMP_SCENES_DRIVE_FILE=<file>: the same commands, one a line, appended while the game runs)
//   shot=<tag>      a picture into LARECOMP_SHOT_DIR; noowner=1 / small=1 / busy=<frames> / shift=<profile>,dx,dz: force the test cases
//   walk=x,z        walk there with the stick
//   again           start the last event seen again, from our code (EventManager::setEvent)
#include <math.h>
#include <stdarg.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../paths.h"
#include "../settings.h"
#include "coop_enemy.h"
#include "coop_flags.h"
#include "coop_near.h"
#include "coop_net.h"
#include "coop_pose.h"
#include "coop_scenes.h"
#include "coop_scenes_game.h"
#include "coop_sshd.h"
#include "../xr/xr_firstperson.h"
#include "coop_together_int.h"
#include "sshd_enemy.h"
#include "sshd_flags.h"
#include "sshd_scenes.h"
#include "sshd_wire.h"

extern bool menu_input_captured(void);
extern bool coop_sshd_is_host(void);
extern void coop_avatar_figures(uint64_t out[2]);

extern uint64_t renderer_present_count(void);

// Every line of this file goes to the log; the last 20 are also kept for the stall report (below).
static char g_lines[20][200];
static unsigned g_line_n;
static void log_plain(const char *s) { LOG("%s", s); }
static void __attribute__((format(printf, 1, 2))) scene_log(const char *fmt, ...) {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (!strstr(b, "probe ")) snprintf(g_lines[g_line_n++ % 20], sizeof g_lines[0], "%.198s", b);
    log_plain(b);
}
#undef LOG
#define LOG(...) scene_log(__VA_ARGS__)

static bool g_t_noground;   // (test: the check says yes to everything, so that the way back below is what gets tried)
static int g_probe = -1;
// test cases forced by the drive file (probe runs only): no speaker here / busy until a frame / treat the next scene as small talk
static bool g_t_noowner, g_t_small;
static uint64_t g_t_busy_until;
extern volatile int g_probe_shot;
extern char g_probe_shot_tag[32];
static uint64_t g_press_mask, g_press_until;
static int32_t g_walk_lx, g_walk_ly;   // a test walk's stick, until a present frame
static uint64_t g_walk_until;
static bool g_drive_walking;   // the test drive's own walk (given up when I am brought into a scene)

static uint64_t rd64(uint64_t a) { return tg_rd64(a); }
static uint32_t rd32(uint64_t a) { return tg_rd32(a); }

typedef struct {
    int32_t priority; uint32_t eflags; int32_t room, toolid;
    char name[32];
    uint64_t zev, cb1, cb2, owner;
} SeenEvent;
static SeenEvent g_last;  // the last event that ran
static bool g_have_last;

static int msg_state(void) {  // 0 = invisible, else the k_msg index of xr_view.c; -1 = no window
    static const uint32_t ids[] = {0x1664900, 0x16649b8, 0x1664a00, 0x1664a48, 0x1664a90, 0x1664ad8, 0x1664b20, 0x1664b68, 0x1664bb0, 0x1664bf8,
                                   0x1664c40, 0x1664c88, 0x1664cd0, 0x1664d18, 0x1664d60, 0x1664da8, 0x1664df0, 0x1664e38, 0x1664e80};
    uint64_t o = rd64(SC_MSG);
    if (!tg_guest_ptr(o)) return -1;
    uint64_t m = rd64(o + 0x68);
    for (int pass = 0; pass < 2; pass++) {
        uint64_t base = pass ? m : o;
        if (!tg_guest_ptr(base)) continue;
        for (uint32_t off = 0; off < (pass ? 0x80u : 0x100u); off += 8) {
            uint64_t v = rd64(base + off);
            for (int i = 0; i < (int)(sizeof ids / sizeof ids[0]); i++)
                if (v == MAIN_BASE + ids[i]) return i;
        }
    }
    return -1;
}

static void read_event(uint64_t em, uint32_t at, SeenEvent *e) {
    uint64_t b = em + at;
    memset(e, 0, sizeof *e);
    e->priority = (int32_t)rd32(b + SC_EV_PRIORITY), e->eflags = rd32(b + SC_EV_EFLAGS), e->room = (int32_t)rd32(b + SC_EV_ROOM), e->toolid = (int32_t)rd32(b + SC_EV_TOOLID);
    memcpy(e->name, (const void *)(uintptr_t)(b + SC_EV_NAME), 31);
    e->zev = rd64(b + SC_EV_ZEV), e->cb1 = rd64(b + SC_EV_CB1), e->cb2 = rd64(b + SC_EV_CB2);
}

// ---- the actor list (every actor, running or not)
static int list_actors(uint64_t *out, int max) {
    uint64_t pl = tg_player();
    if (!pl) return 0;
    uint64_t n = pl + TG_A_ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!tg_guest_ptr(prev)) break;
        n = prev;
    }
    int k = 0;
    for (int i = 0; i < 8192 && tg_guest_ptr(n) && k < max; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (tg_guest_ptr(a) && tg_rd8(a + TG_A_LIFE) == 1) out[k++] = a;
    }
    return k;
}
static bool actor_listed(uint64_t who) {
    static uint64_t a[2048];
    if (!tg_guest_ptr(who)) return false;
    int n = list_actors(a, 2048);
    for (int i = 0; i < n; i++) if (a[i] == who) return true;
    return false;
}
uint64_t coop_scenes_event_actor(void) {
    uint64_t em = rd64(SC_EM);
    if (!tg_guest_ptr(em)) return 0;
    uint32_t st = rd32(em + SC_EM_STATE);
    return st != 0 && st != 7 ? rd64(em + SC_EM_OWNER) : 0;
}
static bool is_npc(unsigned prof) { return (prof >= 215 && prof <= 330) || prof == 401; }

static void cmd_npcs(uint64_t *nearest) {
    static uint64_t act[2048];
    int n = list_actors(act, 2048);
    uint64_t pl = tg_player();
    const float *me = tg_fp(pl + TG_A_POS);
    float best = 1e30f;
    if (nearest) *nearest = 0;
    for (int i = 0; i < n; i++) {
        unsigned p = tg_rd16(act[i] + TG_A_PROFILE);
        if (!is_npc(p) || p == 401) continue;
        const float *q = tg_fp(act[i] + TG_A_POS);
        float d = hypotf(q[0] - me[0], q[2] - me[2]);
        LOG("[scenes] probe: npc profile %u at %.0f %.0f %.0f, %.0f away, key %08x\n", p, q[0], q[1], q[2], d, tg_actor_key(act[i]));
        if (d < best && fabsf(q[1] - me[1]) < 2000.0f) { best = d; if (nearest) *nearest = act[i]; }
    }
    LOG("[scenes] probe: %d actors\n", n);
}

// EventManager::setEvent(owner, &event, NULL) from our code.
static uint64_t g_ev_obj;   // the event object handed to it (HLE heap)
static int start_event(Cpu *c, const SeenEvent *e) {
    if (!g_ev_obj) g_ev_obj = (uint64_t)(uintptr_t)hle_alloc(SC_EV_OBJECT);
    uint64_t obj = g_ev_obj;
    uint8_t *p = (uint8_t *)(uintptr_t)obj;
    memset(p, 0, SC_EV_OBJECT);
    uint8_t *b = p + 8;
    memcpy(b + SC_EV_PRIORITY, &e->priority, 4), memcpy(b + SC_EV_EFLAGS, &e->eflags, 4), memcpy(b + SC_EV_ROOM, &e->room, 4), memcpy(b + SC_EV_TOOLID, &e->toolid, 4);
    memcpy(b + SC_EV_NAME, e->name, 32), memcpy(b + SC_EV_ZEV, &e->zev, 8), memcpy(b + SC_EV_CB1, &e->cb1, 8), memcpy(b + SC_EV_CB2, &e->cb2, 8);
    Cpu saved = *c;
    c->x[0] = e->owner, c->x[1] = obj, c->x[2] = 0;
    guest_call(c, SC_SET_EVENT);
    int r = (int)(c->x[0] & 1);
    *c = saved;
    return r;
}

// EventManager::finishEvent(owner, name) from our code: the way out of a followed scene that never ends (it acts only on the running event of that owner).
static void finish_event(Cpu *c, const SeenEvent *e, const char *why) {
    if (!g_ev_obj) g_ev_obj = (uint64_t)(uintptr_t)hle_alloc(SC_EV_OBJECT);
    memset((void *)(uintptr_t)g_ev_obj, 0, SC_EV_OBJECT);
    memcpy((void *)(uintptr_t)g_ev_obj, e->name, 31);
    Cpu saved = *c;
    c->x[0] = e->owner, c->x[1] = g_ev_obj;
    guest_call(c, SC_FINISH_EVENT);
    *c = saved;
    LOG("[scenes] \"%.31s\" %s: told the game to finish it t=%llu\n", e->name, why, (unsigned long long)coop_net_now_ns() / 1000000ull);
}

// walk=x,z: Link walks there with the stick (into an area's trigger as a player does; the heading is corrected by where he actually goes), until within 120 or an event runs.
static void walk_tick(uint64_t frame, const float *to, float near, bool *on, bool in_event) {
    static float off, lx, lz;
    static uint64_t mark;
    uint64_t pl = tg_player();
    if (!*on || !pl) return;
    const float *p = tg_fp(pl + TG_A_POS);
    float x = p[0], z = p[2], dx = to[0] - x, dz = to[1] - z;
    if (in_event || dx * dx + dz * dz < near * near) { *on = false, mark = 0; LOG("[scenes] drive: walk ended at %.0f %.0f %.0f (%s)\n", x, p[1], z, in_event ? "event" : "there"); return; }
    float want = atan2f(-dz, dx);
    if (frame - mark >= 20) {
        float mx = x - lx, mz = z - lz;
        if (mark && mx * mx + mz * mz > 30.0f * 30.0f && mx * mx + mz * mz < 600.0f * 600.0f) off += 0.6f * remainderf(want - atan2f(-mz, mx), 6.2831853f);
        else if (mark) off += 0.7f;
        mark = frame, lx = x, lz = z;
    }
    g_walk_lx = (int32_t)(32000.0f * cosf(want + off)), g_walk_ly = (int32_t)(32000.0f * sinf(want + off));
    g_walk_until = frame + 4;   // (applied in coop_scenes_input: input.c's script hook only runs with a script file)
    static uint64_t said;
    if (frame - said >= 300) said = frame, LOG("[scenes] probe: walking, Link at %.0f %.0f %.0f, to %.0f %.0f\n", x, p[1], z, to[0], to[1]);
}

static void start_begin(Cpu *c, const SshdSceneDesc *d, uint64_t frame);
static void drive(Cpu *c, uint64_t since) {
    static float walk_to[2];
    {
        uint64_t em = rd64(SC_EM);
        uint32_t st = rd32(em + SC_EM_STATE);
        walk_tick(renderer_present_count(), walk_to, 120.0f, &g_drive_walking, st != 0 && st != 7);
    }
    static struct { uint64_t f; char cmd[64]; } q[256];
    static int n = -1, at;
    if (n < 0) {
        n = 0;
        const char *e = getenv("LARECOMP_SCENES_DRIVE");
        while (e && *e && n < 256) {
            unsigned long long f;
            if (sscanf(e, "%llu:%63[^;]", &f, q[n].cmd) == 2) q[n++].f = f;
            e = strchr(e, ';');
            if (e) e++;
        }
    }
    static uint64_t press_at;
    {   // steering a running test: lines appended to LARECOMP_SCENES_DRIVE_FILE are run as they appear
        static int done;
        const char *path = getenv("LARECOMP_SCENES_DRIVE_FILE");
        FILE *f = path && since % 30 == 0 ? fopen(path, "r") : NULL;
        if (f) {
            char line[64];
            for (int i = 0; fgets(line, sizeof line, f); i++) {
                line[strcspn(line, "\r\n")] = 0;
                if (i >= done && n < 256 && line[0]) {   // ("+<frames> command": that much after the line before it)
                    unsigned later = 0;
                    int skip = 0;
                    if (sscanf(line, "+%u %n", &later, &skip) != 1) skip = 0;
                    done = i + 1, q[n].f = (skip && n && q[n - 1].f > since ? q[n - 1].f : since) + later, snprintf(q[n].cmd, sizeof q[n].cmd, "%s", line + skip), n++;
                }
            }
            fclose(f);
        }
    }
    if (press_at && since >= press_at) press_at = 0, g_press_mask = 1, g_press_until = renderer_present_count() + 4;
    while (at < n && since >= q[at].f) {
        const char *s = q[at++].cmd;
        LOG("[scenes] drive f+%llu: %s\n", (unsigned long long)since, s);
        float x, y, z;
        uint64_t a;
        unsigned prof;
        if (sscanf(s, "ls=%u", &prof) == 1) {
            static uint64_t act[2048];
            int k = list_actors(act, 2048);
            const float *me = tg_fp(tg_player() + TG_A_POS);
            for (int i = 0; i < k; i++) if (tg_rd16(act[i] + TG_A_PROFILE) == prof) {
                const float *o = tg_fp(act[i] + TG_A_POS);
                LOG("[scenes] probe: actor %u at %.0f %.0f %.0f, %.0f away, params %#x\n", prof, o[0], o[1], o[2], hypotf(o[0] - me[0], o[2] - me[2]), tg_rd32(act[i] + TG_A_PARAMS1));
            }
        } else if (sscanf(s, "walk=%f,%f", &x, &z) == 2) walk_to[0] = x, walk_to[1] = z, g_drive_walking = true;
        else if (sscanf(s, "fakejoin=%f,%f,%f", &x, &y, &z) == 3) {
            SshdSceneDesc d;
            memset(&d, 0, sizeof d);
            d.pos[0] = x, d.pos[1] = y, d.pos[2] = z;
            memcpy(d.name, "TestJoin", 9);
            start_begin(c, &d, renderer_present_count());
        }
        else if (!strncmp(s, "noground=", 9)) g_t_noground = atoi(s + 9) != 0;
        else if (!strncmp(s, "pdump=", 6) && tg_player()) {
            char p[600];
            snprintf(p, sizeof p, "%s/pdump_%.31s.bin", rt_data_root(), s + 6);
            FILE *f = fopen(p, "wb");
            if (f) fwrite((const void *)(uintptr_t)tg_player(), 1, 0x7000, f), fclose(f);
            const float *me = tg_fp(tg_player() + TG_A_POS);
            LOG("[scenes] pdump %s: Link at %.1f %.1f %.1f, quarter hearts %u, action %u\n", s + 6, me[0], me[1], me[2], *(volatile uint16_t *)(uintptr_t)(MAIN_BASE + 0x5AF005Aull), tg_rd32(tg_player() + 0x468));
        }
        else if (!strncmp(s, "shot=", 5)) snprintf(g_probe_shot_tag, 32, "%.31s", s + 5), g_probe_shot = 1;
        else if (!strncmp(s, "noowner=", 8)) g_t_noowner = atoi(s + 8) != 0;
        else if (!strncmp(s, "small=", 6)) g_t_small = atoi(s + 6) != 0;
        else if (!strncmp(s, "busy=", 5)) g_t_busy_until = renderer_present_count() + strtoull(s + 5, NULL, 0);
        else if (sscanf(s, "shift=%u,%f,%f", &prof, &x, &z) == 3) {
            static uint64_t act[2048];
            int k = list_actors(act, 2048);
            for (int i = 0; i < k; i++) if (tg_rd16(act[i] + TG_A_PROFILE) == prof) {
                float *o = (float *)(uintptr_t)(act[i] + TG_A_POS);
                o[0] += x, o[2] += z;
                LOG("[scenes] probe: actor %u moved to %.0f %.0f %.0f (forced)\n", prof, o[0], o[1], o[2]);
            }
        } else if (sscanf(s, "near=%f", &x) == 1) {
            static uint64_t act[2048];
            int k = list_actors(act, 2048);
            const float *me = tg_fp(tg_player() + TG_A_POS);
            LOG("[scenes] near: Link at %.0f %.0f %.0f\n", me[0], me[1], me[2]);
            for (int i = 0; i < k; i++) {
                const float *o = tg_fp(act[i] + TG_A_POS);
                if (hypotf(o[0] - me[0], o[2] - me[2]) < x && fabsf(o[1] - me[1]) < 600.0f)
                    LOG("[scenes] near: profile %u at %.0f %.0f %.0f params %#x actor %#llx\n", tg_rd16(act[i] + TG_A_PROFILE), o[0], o[1], o[2], tg_rd32(act[i] + TG_A_PARAMS1), (unsigned long long)act[i]);
            }
        } else if (!strcmp(s, "knots") || sscanf(s, "cut=%u", &prof) == 1) {
            // the roped boards before the Loftwing (dAcOTrapBirdWood_c, profile 526; read from its executeState_Wait, f_71009970c8): four knot colliders
            // at +0xab0 + k * 0x1d0 (centre +0x1c), "cut" bytes at +0x347e + k, its scene flags at +0x3478 / +0x3479. cut=<mask> marks knots as cut.
            static uint64_t act[2048];
            int k = list_actors(act, 2048);
            for (int i = 0; i < k; i++) if (tg_rd16(act[i] + TG_A_PROFILE) == 526) {
                uint8_t *o = (uint8_t *)(uintptr_t)act[i];
                if (s[0] == 'c') for (int j = 0; j < 4; j++) if (prof >> j & 1) o[0x347e + j] = 1;
                for (int j = 0; j < 4; j++) {
                    const float *m = tg_fp(act[i] + 0xab0 + j * 0x1d0 + 0x1c);
                    LOG("[scenes] knot %d at %.0f %.0f %.0f cut %u\n", j, m[0], m[1], m[2], o[0x347e + j]);
                }
                LOG("[scenes] knot flags %u %u\n", o[0x3478], o[0x3479]);
            }
        } else if (!strcmp(s, "npcs")) cmd_npcs(NULL);
        else if (!strcmp(s, "talk")) {
            cmd_npcs(&a);
            if (a) { LOG("[scenes] drive: to npc profile %u\n", tg_rd16(a + TG_A_PROFILE)); tg_move_link_near(tg_fp(a + TG_A_POS), 90.0f); press_at = since + 45; }
        } else if (sscanf(s, "goto=%f,%f,%f", &x, &y, &z) == 3) {
            float to[3] = {x, y, z};
            tg_move_link_near(to, 0.0f);
        } else if (sscanf(s, "ekill=%f,%f,%f", &x, &y, &z) == 3) {   // (play-test: the last blow on the shared enemy placed there, coop_enemy_test_kill)
            static uint64_t l[2048];
            int n = list_actors(l, 2048), done = 0;
            for (int i = 0; i < n && !done; i++) {
                const float *q = tg_fp(l[i] + TG_A_SPAWN);
                if (coop_enemy_is_type(tg_rd16(l[i] + TG_A_PROFILE)) && hypotf(q[0] - x, q[2] - z) < 60.0f && fabsf(q[1] - y) < 60.0f) done = coop_enemy_test_kill(l[i]);
            }
            LOG("[scenes] drive: ekill at %.0f %.0f %.0f: %s\n", x, y, z, done ? "blow given" : "no shared enemy there");
        } else if (!strncmp(s, "use=", 4)) {   // (play-test: stand in front of the nearest actor of this profile, a chest or a door, and press A)
            static uint64_t l[2048];
            int n = list_actors(l, 2048), best = -1;
            uint64_t pl = tg_player();
            if (!pl) continue;
            const float *me = tg_fp(pl + TG_A_POS);
            float far = 1e9f;
            for (int i = 0; i < n; i++) {
                if (tg_rd16(l[i] + TG_A_PROFILE) != (uint16_t)atoi(s + 4)) continue;
                const float *q = tg_fp(l[i] + TG_A_POS);
                if (hypotf(q[0] - me[0], q[2] - me[2]) < far) far = hypotf(q[0] - me[0], q[2] - me[2]), best = i;
            }
            if (best < 0) LOG("[scenes] drive: no actor of profile %d here\n", atoi(s + 4));
            else {
                const float *o = tg_fp(l[best] + TG_A_POS);
                int16_t face = *(int16_t *)(uintptr_t)(l[best] + TG_A_ROT + 2);
                float r = (float)face * 3.14159265f / 32768.0f, to[3] = {o[0] + 85.0f * sinf(r), o[1], o[2] + 85.0f * cosf(r)};
                LOG("[scenes] drive: in front of the actor of profile %d at %.0f %.0f %.0f\n", atoi(s + 4), o[0], o[1], o[2]);
                tg_move_link_near(to, 0.0f);
                *(volatile int16_t *)(uintptr_t)(pl + TG_A_ROT + 2) = (int16_t)(face + 0x8000);
                press_at = since + 45;
            }
        } else if (!strncmp(s, "press=", 6)) g_press_mask = strtoull(s + 6, NULL, 0), g_press_until = renderer_present_count() + 4;
        else if (!strcmp(s, "again")) {
            if (!g_have_last) LOG("[scenes] drive: no event seen yet\n");
            else LOG("[scenes] drive: setEvent(\"%s\", toolid %d, owner %#llx) returned %d\n", g_last.name, g_last.toolid, (unsigned long long)g_last.owner, start_event(c, &g_last));
        }
    }
}

// The running film's tracks (one per actor in it; the game's film player main+0x182a7f0, asked by main+0xb6e524 "still running?"): each track stands at a cut until its actor has
// reported all of that cut's commands. A film that never ends = a track whose actor never reports; this names it.
#define SC_FILM (MAIN_BASE + 0x182a7f0ull)
static void film_log(uint64_t frame, const char *why) {
    uint32_t used = rd32(SC_FILM + 0x11f8), over = rd32(SC_FILM + 0x11fc);
    LOG("[scenes] f%llu film \"%.31s\" (%s): tracks %#x, over %#x\n", (unsigned long long)frame, (const char *)(uintptr_t)(SC_FILM + 2), why, used, over);
    for (int i = 0; i < 16; i++) {
        uint64_t t = SC_FILM + 0xf8ull * (uint64_t)i, tr = rd64(t + 0x280), zev = rd64(t + 0x358);
        if (!(used >> i & 1) || !tr) continue;
        int32_t at = (int32_t)rd32(t + 0x2d0);
        uint64_t res = zev ? rd64(zev + 0x268) : 0, cuts = res ? rd64(res + 0x20) : 0;
        const char *cut = cuts && at >= 0 ? (const char *)(uintptr_t)(cuts + 0x1cull * (uint64_t)((int16_t)tg_rd16(tr + 0x24) + at)) : "";
        LOG("[scenes]   track %d \"%.31s\"%s cut %d of %d \"%.15s\": commands %#x, reported %#x, wait %d\n", i, (const char *)(uintptr_t)tr, over >> i & 1 ? " over," : "", at, (int16_t)tg_rd16(tr + 0x26), cut,
            rd32(t + 0x368), rd32(t + 0x36c), (int32_t)rd32(t + 0x27c));
    }
}
// A dungeon shutter (TstShtr, profile 202) reports its cut "move" in the update in which its bars finish moving. In co-op the partner's flag may have put the bars there before the
// film began (or the fight-room rule kept them open, coop_flags.c): then nothing moves, nothing is reported and the film never ends (Skyview's Stalfos room, 4 of 8 runs in which both
// went on together). A shutter whose bars have stood still for SHUTTER_REST frames while the film waits for its "move" reports as the game's own code does
// (main+0x8ca404: the track's clock to the film's length, command bit 0). LARECOMP_COOP_SHUTTER_CUT=0: off.
#define SHUTTER_PROFILE 202
#define SHUTTER_REST 60
static void shutter_tick(uint64_t frame, bool in_ev) {
    static int on = -1;
    static int rest[16];
    if (on < 0) { const char *e = getenv("LARECOMP_COOP_SHUTTER_CUT"); on = !(e && *e && atoi(e) == 0); }
    if (!on || !in_ev) { memset(rest, 0, sizeof rest); return; }
    static uint64_t act[2048];
    int n = -1;
    for (int i = 0; i < 16; i++) {
        uint64_t t = SC_FILM + 0xf8ull * (uint64_t)i, tr = rd64(t + 0x280), zev = rd64(t + 0x358);
        bool waits = (rd32(SC_FILM + 0x11f8) & ~rd32(SC_FILM + 0x11fc)) >> i & 1 && tr && zev && !strncmp((const char *)(uintptr_t)tr, "TstShtr", 8) && rd32(t + 0x368) == 1 && !rd32(t + 0x36c);
        const char *cut = waits && rd64(zev + 0x268) ? (const char *)(uintptr_t)(rd64(rd64(zev + 0x268) + 0x20) + 0x1cull * (uint64_t)((int16_t)tg_rd16(tr + 0x24) + (int32_t)rd32(t + 0x2d0))) : "";
        // every shutter of the stage plays the one track, only the room's own has bars to move. Each face: 0 / 2 = its bars at rest (up / down), 5 = no bars, 1, 3 and 4 = on their way
        int doors = 0, moving = 0;
        if (waits && !strncmp(cut, "move", 5)) {
            if (n < 0) n = list_actors(act, 2048);
            for (int k = 0; k < n; k++) {
                uint64_t d = act[k];
                if (tg_rd16(d + TG_A_PROFILE) != SHUTTER_PROFILE || rd64(d + 0x750) != SC_FILM || (int32_t)rd32(d + 0x7a0) != i) continue;
                doors++;
                for (int f = 0; f < 2; f++) { uint8_t b = tg_rd8(d + 0x800 + (uint64_t)f); moving += b == 1 || b == 3 || b == 4; }
            }
        }
        if (!doors || moving) { rest[i] = 0; continue; }
        if (++rest[i] < SHUTTER_REST) continue;
        rest[i] = 0;
        *(volatile uint32_t *)(uintptr_t)(t + 0x2d4) = rd32(zev + 0x28);
        *(volatile uint32_t *)(uintptr_t)(t + 0x36c) = 1;
        LOG("[scenes] f%llu film \"%.31s\": the bars of its %d shutters are where they belong already: their \"move\" is reported, the film goes on\n", (unsigned long long)frame, (const char *)(uintptr_t)(SC_FILM + 2), doors);
    }
}
// changes whenever a track of the film gets to another cut, or ends
static uint32_t film_cuts(void) {
    uint32_t h = rd32(SC_FILM + 0x11fc) * 31u + 1;
    for (uint64_t i = 0; i < 16; i++) if (rd32(SC_FILM + 0x11f8) >> i & 1) h = h * 31u + rd32(SC_FILM + 0xf8 * i + 0x2d0);
    return h;
}
static void film_tick(uint64_t frame, bool in_ev) {   // (test runs: at every change of a track, and every 600 frames)
    static uint32_t was; static uint64_t at; static int said;
    if (!in_ev || said >= 400) { was = 0, at = frame; return; }
    uint32_t h = film_cuts();
    bool stands = frame - at >= 600;
    if (h == was && !stands) return;
    was = h, at = frame, said++;
    film_log(frame, stands ? "nothing moved for 600 frames" : "moved on");
}

static void probe_tick(uint64_t frame, uint64_t pl, uint64_t em, const SeenEvent *curp, int state, int msg) {
    static int l_state = -100, l_msg = -100;
    static char l_name[32];
    SeenEvent cur = *curp;
    const float *pos = tg_fp(pl + TG_A_POS);
    int16_t yaw = *(int16_t *)(uintptr_t)(pl + TG_A_ROT + 2);
    if (state != l_state || strcmp(cur.name, l_name)) {
        uint64_t o = cur.owner;
        unsigned prof = tg_guest_ptr(o) ? tg_rd16(o + TG_A_PROFILE) : 0;
        LOG("[scenes] probe f%llu: event state %d flags %#x name \"%s\" pri %d eflags %#x room %d toolid %d zev %#llx cb %#llx %#llx owner %#llx (profile %u, key %08x) link %.0f %.0f %.0f yaw %d msg %d action %#x aflags %#x\n",
            (unsigned long long)frame, state, rd32(em + SC_EM_FLAGS), cur.name, cur.priority, cur.eflags, cur.room, cur.toolid, (unsigned long long)cur.zev,
            (unsigned long long)cur.cb1, (unsigned long long)cur.cb2, (unsigned long long)o, prof, prof ? tg_actor_key(o) : 0, pos[0], pos[1], pos[2], yaw, msg, tg_rd32(pl + 0x468), tg_rd32(pl + 0x460));
        if (state != 0 && state != 7) g_last = cur, g_have_last = true;
        l_state = state;
        memcpy(l_name, cur.name, 32);
    }
    film_tick(frame, state != 0 && state != 7);
    if (msg != l_msg) {
        LOG("[scenes] probe f%llu: msg window %d -> %d (event \"%s\" state %d)\n", (unsigned long long)frame, l_msg, msg, cur.name, state);
        l_msg = msg;
    }
    if (tg_rd8(em + SC_EM_REQ_PENDING)) {
        static unsigned said;
        SeenEvent req;
        read_event(em, SC_EM_REQ, &req);
        if (said < 100 && req.name[0]) said++, LOG("[scenes] probe f%llu: request \"%s\" pri %d toolid %d\n", (unsigned long long)frame, req.name, req.priority, req.toolid);
    }
}

// ---- the game side of the protocol
#define BTN_BIT_A (1ull << 0)
#define BTN_BIT_B (1ull << 1)
#define BTN_BIT_PLUS (1ull << 10)
#define BTN_BITS_MOVE (0xffull << 12)   // d-pad 12..15, stick directions 16..19
#define SC_RXQ 64
static struct { uint16_t type, len; uint8_t d[SSHD_SC_BEGIN_SIZE]; } g_rx[SC_RXQ];
static int g_rx_n;
static pthread_mutex_t g_rx_lock = PTHREAD_MUTEX_INITIALIZER;
static SshdScenes g_sc;
static bool g_sc_init;
// between the input path and the tick (both run on the game's thread, the input once per poll)
static volatile bool g_raw_ok, g_raw_skip;       // fresh presses of my player, not yet taken by the tick
static volatile bool g_raw_asked;                // A or D-pad down was freshly pressed in the last polls (a talk I asked for)
static SshdSceneOut g_out;                       // what the input path obeys
static volatile bool g_offer;                    // "skip to your partner" is offered: + is mine, not the game's
static volatile bool g_offer_taken;
static volatile bool g_ask;                      // small talk / a shop near me: "press + to join"
static volatile bool g_ask_taken;
static volatile int g_inject_ok, g_inject_skip;

static bool sc_send(void *u, uint16_t type, const void *d, int len) { (void)u; return coop_sshd_send_event(type, d, len); }
static uint64_t now_ms(void) { return coop_net_now_ns() / 1000000ull; }
static _Atomic uint64_t g_partner_chooses_ms;       // the last tick in which a question in my window was my partner's to answer
static _Atomic bool g_led_by_partner;
bool coop_scenes_led_by_partner(void) { return atomic_load(&g_led_by_partner); }
bool coop_scenes_choice_is_partners(void) {         // (the window closes some frames after the press)
    const uint64_t at = atomic_load(&g_partner_chooses_ms);
    return at && now_ms() - at < 500;
}
static int link_room(uint64_t pl) { return (int8_t)tg_rd8(pl + TG_A_ROOM); }

static bool sc_enabled(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_COOP_SCENES"); env = e && *e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env != 0 : g_settings.coop_scenes;
}

// The roped boards before the caged Loftwing (dAcOTrapBirdWood_c, profile 526): its four "cut" bytes are per game, and only the game in which all four are cut
// gets the scene (event "BirdTrapBroken", with its own data: it cannot be started from outside). So the bytes are one for both: the other world's boards
// break too and start their own event. What the runs on two devices showed
//: without this, a scene started by one player's ropes leaves the other at a closed cage for the whole film; nothing froze - not with the
// ropes cut in both games either, also with the Zelda figure behaving as in the two-headset session that froze (that freeze was not reproduced). LARECOMP_COOP_KNOTS=0: off.
static uint8_t g_knots_theirs;
static char g_knots_stage[8];
static uint64_t g_knots_at;

static void knots_tick(uint64_t frame, const char *stage, bool in_event) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("LARECOMP_COOP_KNOTS"); off = e && *e && atoi(e) == 0; }
    if (off || frame % 6 || !sc_enabled() || !coop_sshd_partner_up() || strncmp(stage, "F000", 8)) return;   // (the one stage that places it)
    static uint64_t a[2048], said_at;
    static uint8_t said;
    int n = list_actors(a, 2048);
    for (int i = 0; i < n; i++) {
        if (tg_rd16(a[i] + TG_A_PROFILE) != 526) continue;
        uint8_t *cut = (uint8_t *)(uintptr_t)a[i] + 0x347e, mine = 0;
        for (int k = 0; k < 4; k++) mine |= (uint8_t)((cut[k] != 0) << k);
        pthread_mutex_lock(&g_rx_lock);
        uint8_t theirs = !strncmp(g_knots_stage, stage, 8) && now_ms() - g_knots_at < 2000 ? g_knots_theirs : 0;   // (heard lately: they stand in this stage)
        pthread_mutex_unlock(&g_rx_lock);
        uint8_t now = sshd_sc_knots(mine, theirs, in_event);
        if (now != mine) {
            for (int k = 0; k < 4; k++) if (now >> k & 1) cut[k] = 1;
            LOG("[scenes] f%llu knots: %x cut here, %x in the partner's world -> %x t=%llu\n", (unsigned long long)frame, mine, theirs, now, (unsigned long long)now_ms());
        }
        if (now && (now != said || now_ms() - said_at >= SSHD_SC_BEAT_MS)) {
            uint8_t b[SSHD_SC_KNOTS_SIZE] = {1, now};
            memcpy(b + 4, stage, 8);
            if (coop_sshd_send_event(SSHD_EV_SC_KNOTS, b, sizeof b)) said = now, said_at = now_ms();
        }
        return;
    }
}

void coop_scenes_rx(uint16_t type, const uint8_t *data, int len) {   // (co-op thread)
    if (type == SSHD_EV_SC_KNOTS) {
        if (len != SSHD_SC_KNOTS_SIZE || data[0] != 1) return;
        pthread_mutex_lock(&g_rx_lock);
        g_knots_theirs = data[1], memcpy(g_knots_stage, data + 4, 8), g_knots_at = coop_net_now_ns() / 1000000ull;
        pthread_mutex_unlock(&g_rx_lock);
        return;
    }
    if (len < 1 || len > SSHD_SC_BEGIN_SIZE) return;
    pthread_mutex_lock(&g_rx_lock);
    if (g_rx_n < SC_RXQ) g_rx[g_rx_n].type = type, g_rx[g_rx_n].len = (uint16_t)len, memcpy(g_rx[g_rx_n].d, data, (size_t)len), g_rx_n++;
    pthread_mutex_unlock(&g_rx_lock);
}


// Events that are a player's own doing (a block, a save): the partner is not pulled into them. Doors, gates, chests and held-up items: sshd_sc_prop.
static bool own_business(const char *n) {
    static const char *const pre[] = {"Push", "Pull", "Save", "Dead", "Restart", "PushOut", "GetBird", "akidasi", "uePlayer",
                                      "hanThrow", "yRoll", "OutTalk", "eFade",
                                      "DefaultStart", "TitleStart",
                                      "Fall", "Rescue"};   // (the walk-in every area entry plays, the title screen)
    for (size_t i = 0; i < sizeof pre / sizeof pre[0]; i++)
        if (!strncmp(n, pre[i], strlen(pre[i]))) return true;
    return false;
}

// A talk with one of these brings the partner from anywhere in the stage (fProfile ids: Groose 215, Zelda 223, the headmaster 255, Fi 259 / 260, Ghirahim 280).
static bool story_owner(unsigned prof) { return prof == 215 || prof == 223 || prof == 255 || prof == 259 || prof == 260 || prof == 280; }

// My Link can be brought: standing, walking or running on the ground (mCurrentAction +0x468: 0-2 idle, 3 walking / running), not in the air (flag 0x2),
// climbing, swimming, hanging, crawling or on a rope (mActionFlags +0x460, runtime/xr/xr_firstperson.c), and no enemy near. A roll, a swing of the sword or
// the Loftwing are other actions and count as busy until they are over.
static bool link_calm(uint64_t pl) {
    uint32_t act = tg_rd32(pl + 0x468), fl = tg_rd32(pl + 0x460);
    if (!sshd_sc_link_free(act, fl, tg_rd64(pl + 0x1b90))) return false;
    static uint64_t a[2048];
    int n = list_actors(a, 2048);
    const float *me = tg_fp(pl + TG_A_POS);
    for (int i = 0; i < n; i++) {
        if (!coop_enemy_is_enemy(tg_rd16(a[i] + TG_A_PROFILE))) continue;
        const float *q = tg_fp(a[i] + TG_A_POS);
        if (hypotf(q[0] - me[0], q[2] - me[2]) < 700.0f && fabsf(q[1] - me[1]) < 300.0f) return false;
    }
    return true;
}
// the owner by profile, room and spawn cell only (tg_actor_key without the object id and the parameters, which differ between stage layers)
static uint32_t soft_key(uint64_t a) {
    float spawn[3];
    memcpy(spawn, tg_fp(a + TG_A_SPAWN), 12);
    const float *pos = tg_fp(a + TG_A_POS);
    float d[3] = {spawn[0] - pos[0], spawn[1] - pos[1], spawn[2] - pos[2]};
    bool spawn_ok = isfinite(spawn[0] + spawn[1] + spawn[2]) && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 4.0e7f;
    return sshd_enemy_key(tg_rd16(a + TG_A_PROFILE), (int8_t)tg_rd8(a + TG_A_ROOM), 0, 0, spawn_ok ? spawn : pos);
}
// the actor that owns the partner's scene in my game (sshd_sc_owner_pick), 0 = none
static uint64_t owner_actor(const SshdSceneDesc *d, int *how) {
    static uint64_t a[2048];
    static uint32_t key[2048], key2[2048];
    static bool alive[2048];
    int n = list_actors(a, 2048);
    for (int i = 0; i < n; i++) key[i] = tg_actor_key(a[i]), key2[i] = soft_key(a[i]), alive[i] = tg_rd8(a[i] + TG_A_LIFE) == 1;
    int k = sshd_sc_owner_pick(d, key, key2, alive, n, how);
    return k < 0 ? 0 : a[k];
}
// is the actor that owns the partner's scene loaded in my game?
// LARECOMP_COOP_SCENES_ROOMS=0: join across rooms as before (tests)
static bool rooms_checked(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("LARECOMP_COOP_SCENES_ROOMS"); off = e && *e && atoi(e) == 0; }
    return !off;
}
static bool owner_far(const SshdSceneDesc *d, uint64_t who) {
    const float *o = tg_fp(who + TG_A_POS);
    return d->nowhere || hypotf(o[0] - d->pos[0], o[2] - d->pos[2]) > 150.0f;
}
static int have_owner(void *u, const SshdSceneDesc *d) {
    (void)u;
    int how = 0;
    uint64_t who = g_t_noowner ? 0 : owner_actor(d, &how);
    if (who && rooms_checked() && !sshd_sc_owner_room_ok(d->asked, owner_far(d, who), d->lroom, (int8_t)tg_rd8(who + TG_A_ROOM))) {
        static uint64_t said;
        if (now_ms() - said >= 5000)
            said = now_ms(), LOG("[scenes] not joining \"%.31s\": its owner stands in room %d here, the partner is in room %d\n", d->name, (int8_t)tg_rd8(who + TG_A_ROOM), d->lroom - 1);
        return 0;
    }
    return how;
}

// The button that answers an offer, as this player knows it: a headset player's + is the left controller's Menu button (xr_controls.c; the VR menu is
// held left X, so Menu is free while the offer takes it).
static bool in_headset(void) { extern bool xr_view_stereo(void); return xr_view_stereo(); }

static const char *notice_text(int n) {
    const bool vr = in_headset();
    switch (n) {
        // SSHD_SCN_JOINING has no line of its own: the dimmed picture says it (coop_radar.mm), and only while the join really runs
        case SSHD_SCN_FAILED: return "Your partner's scene could not be joined";
        case SSHD_SCN_ALONE: return "Two scenes at once: each plays their own";
        case SSHD_SCN_STEP: return "Your partner's scene is from another part of your story";
        case SSHD_SCN_FAR: return "Your partner started a scene elsewhere";
        case SSHD_SCN_PARTNER_GONE: return "Partner gone: the scene is yours";
        case SSHD_SCN_SKIP_ASKED: return vr ? "Your partner wants to skip: press the left Menu button to skip too" : "Your partner wants to skip: press + to skip too";
        case SSHD_SCN_SKIP_WAIT: return "Skip asked: waiting for your partner";
        case SSHD_SCN_NEAR: return "Your partner is talking: walk over to join";
        case SSHD_SCN_OWNER: return "Your partner is talking with someone who is not here in your game";
        case SSHD_SCN_ASK: return vr ? "Your partner is talking: press the left Menu button to join" : "Your partner is talking: press + to join";
        case SSHD_SCN_ASK_WATCH: return vr ? "Your partner is watching something: press the left Menu button to join" : "Your partner is watching something: press + to join";
        case SSHD_SCN_VERSION: return "Your partner has another version of the game: update both";
        case SSHD_SCN_LATER: return "You will join your partner's scene when you can";
        default: return NULL;
    }
}

// The follower's way into the scene: stand where the leader stood and, when the leader asked for it (a talk), press A as they did - the game's own trigger
// then starts it, with its own NPC and its own text flow.
static struct { bool on; uint64_t frame; SshdSceneDesc d; int presses; bool walking, moved; float walk_to[2]; float back[3]; int16_t back_yaw; float ground; } g_start;
// The scenes this player has finished, kept beside the save (coop_scenes_seen.txt), each with the number of the adventure: another game in the same folder starts afresh.
extern const char *g_save_dir;   // runtime/services/fs.c
static uint64_t g_seen_mark = ~0ull;
static void seen_path(char *out, size_t cap) { const char *e = getenv("LARECOMP_SAVE_DIR"); snprintf(out, cap, "%s/coop_scenes_seen.txt", e && *e ? e : g_save_dir); }
static void seen_load(void) {   // (the mark comes a moment after both are connected; what was finished before that stays)
    const uint64_t mark = coop_flags_shared_mark();
    if (!mark || mark == g_seen_mark) return;
    g_seen_mark = mark;
    char p[1200], line[200];
    seen_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    unsigned n = 0;
    while (f && fgets(line, sizeof line, f)) {
        uint64_t m;
        SshdSeen e;
        if (sshd_sc_seen_parse(line, &m, &e) && m == mark && sshd_sc_seen_put(&g_sc, &e)) n++;
    }
    if (f) fclose(f);
    LOG("[scenes] %u scenes finished before in this adventure\n", n);
}
static void seen_add(const SshdSceneDesc *d, uint8_t step) {
    SshdSceneDesc e = *d;
    e.step = step;
    if (!sshd_sc_seen_add(&g_sc, &e)) return;
    const uint64_t mark = coop_flags_shared_mark();
    if (!mark) return;
    char p[1200], line[200];
    seen_path(p, sizeof p);
    FILE *f = fopen(p, "a");
    if (!f) { LOG("[scenes] %s could not be written\n", p); return; }
    sshd_sc_seen_print(line, sizeof line, mark, &g_sc.seen[(g_sc.n_seen - 1) % SSHD_SC_SEEN_MAX]);
    fputs(line, f);
    fclose(f);
}

// Join or back to the title: the game boots again in this process. The heap block is gone (see coop_enemy.c), and nothing of the scene before may go on: a stick or a
// button held off by it would stay off in the new game.
static SshdStall g_stall;
RT_ON_RESET(coop_scenes_reset) {
    extern void coop_scene_dim(bool on);
    g_ev_obj = 0;
    g_knots_theirs = 0, g_knots_at = 0;
    memset(&g_stall, 0, sizeof g_stall);
    g_have_last = false, g_sc_init = false, g_seen_mark = ~0ull;
    g_raw_ok = g_raw_skip = g_raw_asked = false;
    g_offer = g_offer_taken = g_ask = g_ask_taken = false;
    g_inject_ok = g_inject_skip = 0;
    g_walk_until = 0, g_press_until = g_press_mask = 0, g_drive_walking = false;
    coop_scene_dim(false);   // (a scene that dimmed the screen is gone)
    memset(&g_out, 0, sizeof g_out);
    memset(&g_start, 0, sizeof g_start);
    pthread_mutex_lock(&g_rx_lock);
    g_rx_n = 0;
    pthread_mutex_unlock(&g_rx_lock);
}
// the game's own background line check, straight down at p: from 1 m above to 3 m below (coordinates are centimetres)
static int ground_under(void *cpu, const float p[3]) {
    if (g_t_noground) return -1;
    float a[3] = {p[0], p[1] + 100.0f, p[2]}, b[3] = {p[0], p[1] - 300.0f, p[2]}, hit[3];
    return xr_fp_line(cpu, a, b, hit) ? 1 : 0;
}
static void start_begin(Cpu *c, const SshdSceneDesc *d, uint64_t frame) {
    g_start.on = true, g_start.frame = frame, g_start.d = *d, g_start.presses = 0, g_start.walking = false, g_start.moved = false;
    g_drive_walking = false, g_walk_until = 0;
    float to[3] = {d->pos[0], d->pos[1] - 20.0f, d->pos[2]};
    int16_t yaw = d->yaw;
    if (d->asked && d->owner) {   // a talk: the speaker may stand elsewhere in my game. Then I stand in front of MINE, facing them
        int how = 0;
        uint64_t who = owner_actor(d, &how);
        if (who) {
            const float *o = tg_fp(who + TG_A_POS);
            if (how == 2) LOG("[scenes] the speaker is known here by profile, room and spawn only\n");
            if (owner_far(d, who)) {
                int16_t face = *(int16_t *)(uintptr_t)(who + TG_A_ROT + 2);
                float r = (float)face * 3.14159265f / 32768.0f;
                to[0] = o[0] + 85.0f * sinf(r), to[1] = o[1], to[2] = o[2] + 85.0f * cosf(r), yaw = (int16_t)(face + 0x8000);
                g_start.moved = true;   // (a real place: my own game's speaker)
                LOG("[scenes] the speaker stands elsewhere here (%.0f %.0f %.0f): going there\n", o[0], o[1], o[2]);
            }
        }
    }
    // A scene nobody asked for comes from an area. Its trigger wants to see Link walk in (one who is just put there does not set it off): I am put 1.2 m
    // behind the spot, the way the partner came, and take the last step with the stick - the game's own path, with whatever else the trigger does.
    if (!d->asked && !d->nowhere) {
        float r = (float)yaw * 3.14159265f / 32768.0f;
        g_start.walking = true, g_start.walk_to[0] = d->pos[0] + 60.0f * sinf(r), g_start.walk_to[1] = d->pos[2] + 60.0f * cosf(r);
        to[0] -= 120.0f * sinf(r), to[2] -= 120.0f * cosf(r);
    }
    {   // never onto nothing: no ground there = my Link is not moved, and the scene starts where he stands
        const float spot[3] = {g_start.walking ? d->pos[0] : to[0], to[1], g_start.walking ? d->pos[2] : to[2]};
        int put = d->nowhere && !g_start.moved ? SSHD_SC_PUT_BEHIND : sshd_sc_put(ground_under, c, to, spot, g_start.walking);
        if (put == SSHD_SC_PUT_NOT) {
            LOG("[scenes] f%llu joining \"%.31s\" (toolid %d): no ground at the partner's place %.0f %.0f %.0f, my Link stays t=%llu\n", (unsigned long long)frame, d->name, d->toolid,
                spot[0], spot[1], spot[2], (unsigned long long)now_ms());
            g_start.walking = false, g_start.moved = false;
            return;
        }
        if (put == SSHD_SC_PUT_SPOT && g_start.walking) g_start.walking = false, to[0] = spot[0], to[2] = spot[2];
    }
    uint64_t pl = tg_player();
    if (d->nowhere && !g_start.moved) {   // nobody is moved to a place that is not known: my game starts it itself, or I do below
        LOG("[scenes] f%llu joining \"%.31s\" (toolid %d): the partner's place is not known, my Link stays t=%llu\n", (unsigned long long)frame, d->name, d->toolid, (unsigned long long)now_ms());
        return;
    }
    g_start.moved = true;
    if (pl) memcpy(g_start.back, tg_fp(pl + TG_A_POS), 12), g_start.back_yaw = *(int16_t *)(uintptr_t)(pl + TG_A_ROT + 2);
    g_start.ground = to[1];
    tg_move_link_near(to, 0.0f);
    if (pl) *(volatile int16_t *)(uintptr_t)(pl + TG_A_ROT + 2) = yaw;
    LOG("[scenes] f%llu joining \"%.31s\" (toolid %d): my Link goes to %.0f %.0f %.0f yaw %d%s t=%llu\n", (unsigned long long)frame, d->name, d->toolid, to[0], to[1], to[2], yaw,
        d->asked ? ", then A" : "", (unsigned long long)now_ms());
}
static void start_tick(Cpu *c, uint64_t frame, bool in_event) {
    if (!g_start.on) return;
    if (in_event || frame - g_start.frame > 240) { g_start.on = false; return; }
    {   // no ground where the partner stood (their place was not a real one): back to where I was, before the game takes it for a fall
        uint64_t pl = tg_player();
        if (pl && g_start.moved && sshd_sc_fell(g_start.ground, tg_fp(pl + TG_A_POS)[1])) {
            LOG("[scenes] f%llu no ground at the partner's place: my Link goes back to %.0f %.0f %.0f\n", (unsigned long long)frame, g_start.back[0], g_start.back[1], g_start.back[2]);
            g_start.on = g_start.walking = false, g_walk_until = 0;
            tg_move_link_near(g_start.back, 0.0f);
            *(volatile int16_t *)(uintptr_t)(pl + TG_A_ROT + 2) = g_start.back_yaw;
            return;
        }
    }
    if (g_start.d.asked && g_start.moved && g_start.presses < 3 && frame >= g_start.frame + 8 + 45u * (unsigned)g_start.presses) g_start.presses++, g_inject_ok = 3;
    if (g_start.walking && frame >= g_start.frame + 5) walk_tick(renderer_present_count(), g_start.walk_to, 30.0f, &g_start.walking, false);
    // Second choice, when the walked step set nothing off either: my game starts the event itself, with its own owner actor and nothing of the partner's but
    // the event's name and numbers. (What else the trigger would have done is then not done.)
    if (!g_start.d.asked && g_start.d.plain && g_start.d.owner && frame == g_start.frame + 90) {
        g_start.walking = false;
        uint64_t who = owner_actor(&g_start.d, NULL);
        if (who) {
            SeenEvent e;
            memset(&e, 0, sizeof e);
            e.priority = g_start.d.priority, e.eflags = g_start.d.eflags, e.room = g_start.d.room, e.toolid = g_start.d.toolid, e.owner = who;
            memcpy(e.name, g_start.d.name, 31);
            int r = start_event(c, &e);
            LOG("[scenes] f%llu my trigger is silent: setEvent(\"%s\", toolid %d) returned %d t=%llu\n", (unsigned long long)frame, e.name, e.toolid, r, (unsigned long long)now_ms());
        }
    }
}

// The stall report: what the game is doing when it has stopped getting on, for the case that a freeze comes back. A small text file in the app's own folder
// (stall_reports/, five files, the oldest replaced) and the same block in the log. Nothing personal and nothing sent anywhere.
static void stall_report(uint64_t frame, const char *stage, int room, int layer, const SeenEvent *cur, int state, int msg, uint32_t boxes, int step) {
    static char out[8192];
    int n = 0;
#define PUT(...) do { if (n < (int)sizeof out - 1) n += snprintf(out + n, sizeof out - (size_t)n, __VA_ARGS__); } while (0)
    unsigned prof = tg_guest_ptr(cur->owner) ? tg_rd16(cur->owner + TG_A_PROFILE) : 0;
    PUT("STALL 45 s with presses: build compiled " __DATE__ " " __TIME__ ", frame %llu\n", (unsigned long long)frame);
    PUT("stage %.8s room %d layer %d, story step %d\n", stage, room, layer, step);
    PUT("event \"%.31s\" state %d toolid %d, owner profile %u key %08x; text box state %d, boxes so far %u\n", cur->name, state, cur->toolid, prof,
        tg_guest_ptr(cur->owner) ? tg_actor_key(cur->owner) : 0, msg, boxes);
    PUT("my scene state %d serial %08x box %u (together %s)\n", (int)g_sc.state, g_sc.serial, g_sc.box, sshd_scenes_active(&g_sc) ? "on" : "off");
    PUT("partner: %s, scenes %s, heard %s flags %02x box %u, %llu ms ago\n", coop_sshd_partner_up() ? "connected" : "not connected", g_sc.partner_on ? "on" : "off",
        g_sc.p_have ? "yes" : "no", g_sc.p_flags, g_sc.p_box, (unsigned long long)(g_sc.p_have ? now_ms() - g_sc.p_at : 0));
    uint64_t fig[2] = {0, 0};
    coop_avatar_figures(fig);
    PUT("our figures: partner's %s, my own %s\n", fig[0] ? "alive" : "none", fig[1] ? "alive" : "none");
    static uint64_t a[2048];
    static unsigned short profs[2048];
    int na = list_actors(a, 2048);
    for (int i = 0; i < na; i++) profs[i] = tg_rd16(a[i] + TG_A_PROFILE);
    PUT("loaded actors %d, profile x count:", na);
    for (int i = 0; i < na; i++) {
        int count = 0, first = 1;
        for (int k = 0; k < i && first; k++) first = profs[k] != profs[i];
        if (!first) continue;
        for (int k = i; k < na; k++) count += profs[k] == profs[i];
        PUT(" %ux%d", profs[i], count);
    }
    PUT("\nlast scene lines:\n");
    for (unsigned i = g_line_n > 20 ? g_line_n - 20 : 0; i < g_line_n; i++) PUT("  %s%s", g_lines[i % 20], strchr(g_lines[i % 20], '\n') ? "" : "\n");
#undef PUT
    log_plain(out);
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/stall_reports", rt_data_root());
    sshd_sc_stall_save(dir, out);
}

// What the partner said since the last call. Taken out under the lock and handled outside it: an answer goes out through the net, whose thread fills this queue.
static SshdGate g_gate;
static uint64_t g_gate_key;     // the scene gated last: serial and name
static uint32_t g_gate_frames;  // game frames of it since both went on
static void rx_drain(void) {
    static typeof(g_rx[0]) q[SC_RXQ];
    pthread_mutex_lock(&g_rx_lock);
    int n = g_rx_n;
    memcpy(q, g_rx, (size_t)n * sizeof q[0]);
    g_rx_n = 0;
    pthread_mutex_unlock(&g_rx_lock);
    for (int i = 0; i < n; i++) {
        if (q[i].type != SSHD_EV_SC_SYNC) sshd_scenes_on_event(&g_sc, q[i].type, q[i].d, q[i].len, now_ms());
        else sshd_gate_on_event(&g_gate, q[i].d, q[i].len, now_ms());
    }
}
// Start together and stay together (sshd_scenes.h). At the first frame of a shared story scene this thread, the game's, stands still with the sound paused
// until the partner's game is at its first frame too (4 s at most; the headset's own frame thread goes on showing the last picture). After that the game that
// runs ahead sleeps 2 ms a frame at most, 1.5 s a scene, and not at all for a partner under 50 frames a second. LARECOMP_COOP_GATE=0: off.
// the partner is known to be in another stage: nothing to wait for
static bool elsewhere(void) {
    CoopSshdView v;
    return coop_sshd_view(&v) && v.have_partner && v.have_self && !v.same_stage;
}
// ... in mine but on another layer (chosen when a stage loads: one of us has reloaded since): most actors are the same, not all
static bool other_layer(void) {
    CoopSshdView v;
    return coop_sshd_view(&v) && v.have_partner && v.have_self && v.same_stage && v.self_layer != v.partner_layer;
}
static void gate_tick(uint64_t frame, const char *stage, bool in_ev, const SshdSceneDesc *ev) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("LARECOMP_COOP_GATE"); off = e && *e && atoi(e) == 0; }
    bool shared = !off && in_ev && ev->story && coop_sshd_partner_up() && g_sc.partner_on && !elsewhere() && sshd_sc_gate_worth(&g_sc, other_layer()) && (g_sc.state == SSHD_SCS_LEAD || g_sc.state == SSHD_SCS_FOLLOW);
    if (!shared) { g_gate_key = 0; return; }
    uint32_t scene = sshd_scene_hash(ev->name);
    uint64_t key = 1ull << 32 | scene;   // (by the scene: the serial changes when I take over the partner's)
    if (key == g_gate_key) {
        uint32_t ms = sshd_gate_pace(&g_gate, ++g_gate_frames, now_ms());
        if (g_probe > 0 && g_gate_frames % 600 == 0)
            LOG("[scenes] f%llu pace \"%.31s\": %u frames, partner %u at %u fps, slept %u ms t=%llu\n", (unsigned long long)frame, ev->name, g_gate_frames, g_gate.p_frames, g_gate.p_fps, g_gate.paced_ms, (unsigned long long)now_ms());
        if (ms) nanosleep(&(struct timespec){0, (long)ms * 1000000l}, NULL);
        return;
    }
    g_gate_key = key, g_gate_frames = 0;
    uint64_t t0 = now_ms();
    uint32_t together = g_gate.n_together;
    if (g_probe > 0) snprintf(g_probe_shot_tag, 32, "gate"), g_probe_shot = 1;   // (a test's picture of the frame that stands on the screen meanwhile)
    sshd_gate_begin(&g_gate, g_sc.serial, scene, g_sc.desc.step, coop_sshd_is_host(), t0);   // (both may be "leading": the host's game says GO)
    extern void audio_pause_all(void), audio_resume_all(void);
    bool paused = false;
    while (true) {
        bool give_up = !coop_sshd_partner_up() || menu_input_captured() ||
                       (g_sc.p_have && (g_sc.p_flags & (SSHD_SCF_DECLINED | SSHD_SCF_PAUSED | SSHD_SCF_ENDED)));
        if (!sshd_gate_hold(&g_gate, give_up, now_ms())) break;
        if (!paused) audio_pause_all(), paused = true;
        knots_tick(0, stage, true);   // (the cage: the partner's scene starts from these, and the usual call comes every sixth frame only)
        nanosleep(&(struct timespec){0, 5000000}, NULL);
        rx_drain();
    }
    if (paused) audio_resume_all();
    LOG("[scenes] f%llu gate \"%.31s\": stood %llu ms, %s, round trip %u ms t=%llu\n", (unsigned long long)frame, ev->name, (unsigned long long)(now_ms() - t0),
        g_gate.n_together != together ? "both go on" : "gone on alone", g_gate.rtt, (unsigned long long)now_ms());
}

// ---- a question's replies ----
// The message window W = *(main+0x183ca18); W+0x58 its state (0x1664bb0 = a question is up), W+0xc18 the reply taken, tag (*(W+0xa90))+0x926 the number
// of replies. The reply buttons are the object at W+0xc20: +0x12e0 the highlighted one (what A confirms; aiming or the stick sets it), +0x1304 the one
// pressed (-1 before), +0x1308 the one that is then the answer.
#define SC_CHOICE_WIN (MAIN_BASE + 0x183ca18ull)
#define SC_CHOICE_STATE 0x1664bb0ull
static uint64_t choice_window(void) {
    const uint64_t w = rd64(SC_CHOICE_WIN);
    return tg_guest_ptr(w) && rd64(w + 0x58) == MAIN_BASE + SC_CHOICE_STATE ? w : 0;
}
// *n: the replies of the question that is up (0 = none); *answer: reply + 1, in the one tick after the window has left a question with a reply taken.
// LARECOMP_SCENES_DROP_ANSWERS=1 (test): my answers are never told, as if they were lost.
static void choice_look(uint8_t *n, uint8_t *answer) {
    static bool was;
    static int drop = -1;
    if (drop < 0) { const char *e = getenv("LARECOMP_SCENES_DROP_ANSWERS"); drop = e && atoi(e); }
    const uint64_t w = choice_window(), any = rd64(SC_CHOICE_WIN);
    if (w) {
        const uint64_t tag = rd64(w + 0xa90);
        const unsigned r = tg_guest_ptr(tag) ? tg_rd8(tag + 0x926) : 0;
        *n = r <= 4 ? (uint8_t)r : 0;
    } else if (was && tg_guest_ptr(any)) {
        const int32_t r = (int32_t)rd32(any + 0xc18);
        if (r >= 0 && r < 4) {
            LOG("[scenes] reply %d taken%s\n", r, drop ? " (test: not told)" : "");
            if (!drop) *answer = (uint8_t)(r + 1);
        }
    }
    was = w != 0;
}
// The partner's reply in my window: highlighted until it is pressed (the module presses A), and kept as the one pressed until the window has read it.
static void choice_take(uint8_t reply, uint64_t frame) {
    const uint64_t w = choice_window();
    if (!w) return;
    const uint64_t b = w + 0xc20;
    static uint64_t said;
    if (frame > said + 120) LOG("[scenes] f%llu taking the partner's reply %u (highlighted %d, pressed %d)\n", (unsigned long long)frame, reply, (int8_t)tg_rd8(b + 0x12e0), (int32_t)rd32(b + 0x1304));
    said = frame;
    *(volatile uint8_t *)(uintptr_t)(b + 0x12e0) = reply;
    for (uint32_t off = 0x1304; off <= 0x1308; off += 4)
        if (*(volatile int32_t *)(uintptr_t)(b + off) >= 0) *(volatile int32_t *)(uintptr_t)(b + off) = reply;
}

static void scenes_tick(Cpu *c, uint64_t frame, uint64_t pl, uint64_t em, const SeenEvent *cur, int state, int msg) {
    if (!coop_sshd_enabled()) return;
    if (!g_sc_init) sshd_scenes_init(&g_sc, sc_send, NULL, coop_sshd_is_host()), sshd_gate_init(&g_gate, sc_send, NULL), g_gate_key = 0, g_gate.pace = getenv("LARECOMP_COOP_PACE") && atoi(getenv("LARECOMP_COOP_PACE")), g_sc.have = have_owner, g_sc_init = true;
    // where I was just before an event began (the event moves Link itself)
    static struct { float p[3]; int16_t yaw; int room; } past[16];
    static unsigned at;
    static bool asked_ev;
    static int ev_on, ev_off, waits, quiet;
    static bool in_ev, was_wait;
    static uint32_t boxes;
    static SshdSceneDesc ev;
    static uint8_t ev_step;
    seen_load();
    bool running = state != 0 && state != 7;
    if (running) ev_on++, ev_off = 0; else ev_off++, ev_on = 0;
    char stage[8];
    int8_t room = 0, layer = 0;
    if (!coop_sshd_live_stage(stage, &room, &layer)) return;
    // (a place from the stage before is no place: a scene that begins right after a stage change - the film after the cage - says "nowhere")
    static char past_stage[8];
    static int past_layer, stood;
    if (memcmp(stage, past_stage, 8) || layer != past_layer) memcpy(past_stage, stage, 8), past_layer = layer, stood = 0;
    if (!running && !in_ev) {
        const float *p = tg_fp(pl + TG_A_POS);
        at = (at + 1) % 16;
        memcpy(past[at].p, p, 12), past[at].yaw = *(int16_t *)(uintptr_t)(pl + TG_A_ROT + 2), past[at].room = link_room(pl);
        asked_ev = g_raw_asked;
        if (stood < 1000) stood++;
    }
    if (in_ev && running && cur->name[0] && strcmp(cur->name, ev.name)) in_ev = false, waits = 0, seen_add(&ev, ev_step), LOG("[scenes] f%llu scene \"%s\" gave way to \"%.31s\"\n", (unsigned long long)frame, ev.name, cur->name);
    if (!in_ev && ev_on >= 3 && cur->name[0] && !own_business(cur->name) && !sshd_sc_prop(cur->name, tg_guest_ptr(cur->owner) && cur->owner != pl ? tg_rd16(cur->owner + TG_A_PROFILE) : 0) && !sshd_sc_entry(cur->name, tg_guest_ptr(cur->owner) && cur->owner != pl)) {
        in_ev = true;
        memset(&ev, 0, sizeof ev);
        memcpy(ev.stage, stage, 8), memcpy(ev.name, cur->name, 31);
        ev.room = cur->room, ev.toolid = cur->toolid;
        ev.owner = tg_guest_ptr(cur->owner) && cur->owner != pl ? tg_actor_key(cur->owner) : 0;
        ev.owner2 = ev.owner ? soft_key(cur->owner) : 0;
        unsigned k = (at + 16 - 4) % 16;
        memcpy(ev.pos, past[k].p, 12), ev.yaw = past[k].yaw;
        ev.lroom = sshd_sc_room_code(link_room(pl));
        ev.nowhere = stood < 10 || past[k].room != link_room(pl);   // (a chain of events can have walked Link into another room since)
        ev.asked = asked_ev;
        ev.priority = cur->priority, ev.eflags = cur->eflags, ev.plain = !cur->zev && !cur->cb1 && !cur->cb2;
        ev.story = !asked_ev || (tg_guest_ptr(cur->owner) && story_owner(tg_rd16(cur->owner + TG_A_PROFILE)));
        if (g_t_small) ev.story = 0;
        { int st = -1; coop_flags_story_state(NULL, &st, NULL); ev_step = (uint8_t)(st < 0 ? 0 : st + 1); }
        LOG("[scenes] f%llu scene \"%s\" toolid %d owner %08x began (%s) t=%llu\n", (unsigned long long)frame, ev.name, ev.toolid, ev.owner, ev.asked ? "asked" : "by itself", (unsigned long long)now_ms());
    }
    // A story scene my partner is already past: offered once, while it runs. Accepting takes over their story step (coop_flags, save backed up first, done at
    // the next calm moment after this scene; a door shows it). The scene itself plays on.
    static bool offered;
    if (!in_ev) offered = false, g_offer = false;
    else if (!offered && ev.story && g_sc.state != SSHD_SCS_PREP && g_sc.state != SSHD_SCS_STARTING && g_sc.state != SSHD_SCS_FOLLOW && coop_sshd_partner_up() &&
             sc_enabled() && coop_flags_story_state(NULL, NULL, NULL) > 0) {
        offered = g_offer = true, g_offer_taken = false;
        coop_toast_push(in_headset() ? "Your partner is further in the story: press the left Menu button to skip to your partner after this scene"
                                  : "Your partner is further in the story: press + to skip to your partner after this scene");
        LOG("[scenes] f%llu offered: skip to your partner\n", (unsigned long long)frame);
    }
    static bool taking;
    if (g_offer_taken) {
        g_offer_taken = false, g_offer = false, taking = true;
        coop_flags_take_over_request();
        LOG("[scenes] f%llu skip to your partner: asked\n", (unsigned long long)frame);
    }
    if (taking && frame % 30 == 0) {
        int r = coop_flags_take_over_result();
        if (r != COOP_TAKE_PENDING) {
            taking = false;
            coop_toast_push(r > 0 ? "You have your partner's step now: go through a door to see it" : "Could not skip to your partner's step");
            LOG("[scenes] f%llu skip to your partner: result %d\n", (unsigned long long)frame, r);
        }
    }
    if (in_ev && ev_off >= 20) in_ev = false, seen_add(&ev, ev_step), LOG("[scenes] f%llu scene \"%s\" over after %u boxes\n", (unsigned long long)frame, ev.name, waits);
    if (!in_ev) waits = 0;
    bool wait = (msg >= 3 && msg <= 8) || msg == 10;
    if (wait && !was_wait) {
        boxes++;
        if (in_ev) waits++;
        LOG("[scenes] f%llu box %d of \"%s\"%s t=%llu\n", (unsigned long long)frame, waits, ev.name, msg == 8 ? " (question)" : "", (unsigned long long)now_ms());
    }
    was_wait = wait;
    quiet = !running && !in_ev ? quiet + 1 : 0;

    {   // LARECOMP_SCENES_AUTO=1 (films, tests): presses A for the player once a page waits and its voice has been silent for 0.6 s
        extern bool voices_speaking(void);
        static int on = -1, still;
        if (on < 0) { const char *e = getenv("LARECOMP_SCENES_AUTO"); on = e && atoi(e); }
        still = on && wait && msg != 8 && !voices_speaking() ? still + 1 : 0;
        if (still && still % 120 == 36) g_press_until = frame + 4, g_press_mask = BTN_BIT_A;
    }
    rx_drain();
    if (in_ev && ev.lroom == 255) ev.lroom = sshd_sc_room_code(link_room(pl));

    int my_step = -1;
    coop_flags_story_state(NULL, &my_step, NULL);
    SshdSceneIn in;
    memset(&in, 0, sizeof in);
    in.on = sc_enabled() && !sshd_flags_menu_stage(stage), in.partner_up = coop_sshd_partner_up(), in.paused = menu_input_captured();
    in.other_layer = other_layer();
    in.in_event = in_ev, in.ev = ev;
    {   // the running event's actor, looked at again every 10 frames: had one of its own when it began, has it no longer
        static char name[32], of[8];
        static uint64_t own;
        static unsigned own_prof;
        static bool gone;
        if (!running) own = 0, gone = false, name[0] = 0;
        else if (strncmp(cur->name, name, 31) || memcmp(of, stage, 8)) {
            memcpy(name, cur->name, 32), memcpy(of, stage, 8);
            own = cur->owner != pl && actor_listed(cur->owner) ? cur->owner : 0, own_prof = own ? tg_rd16(own + TG_A_PROFILE) : 0, gone = false;
        } else if (own && frame % 10 == 0) gone = !actor_listed(own) || tg_rd16(own + TG_A_PROFILE) != own_prof;
        in.owner_gone = gone, in.event_hash = sshd_scene_hash(name);
    }
    in.box_open = wait && msg != 6 && msg != 7, in.box_choice = msg == 8, in.box_serial = boxes;
    in.film = (rd32(SC_FILM + 0x11f8) & ~rd32(SC_FILM + 0x11fc) & 0xffffu) != 0, in.film_cut = film_cuts();
    in.press_ok = g_raw_ok, in.press_skip = g_raw_skip;
    g_raw_ok = g_raw_skip = false;
    choice_look(&in.choices, &in.answer);
    memcpy(in.stage, stage, 8);
    in.my_room = rooms_checked() ? sshd_sc_room_code(link_room(pl)) : 0;
    in.can_start = quiet >= 30 && msg <= 0;
    in.step = (uint8_t)(my_step < 0 ? 0 : my_step + 1);
    memcpy(in.pos, tg_fp(pl + TG_A_POS), 12);
    knots_tick(frame, stage, in_ev || running);
    // Always known, not only while a join waits: a BEGIN is acted on in the tick it arrives.
    static uint64_t calm_since;
    static bool calm;
    if (in.on && in.partner_up && frame % 5 == 0) calm = link_calm(pl);
    if (!calm) calm_since = 0;
    else if (!calm_since) calm_since = frame;
    in.busy = !(calm_since && frame - calm_since >= 5 && g_t_busy_until < frame);
    {
        uint64_t key = 1469598103934665603ull;
        for (const char *p = cur->name; *p; p++) key = (key ^ (uint8_t)*p) * 1099511628211ull;
        key = (key ^ (uint64_t)(state * 100 + msg + 10)) * 1099511628211ull ^ boxes;
        if (sshd_sc_stall(&g_stall, key, (state != 0 || msg > 0) && !in.paused, in.press_ok, now_ms()))
            stall_report(frame, stage, room, layer, cur, state, msg, boxes, my_step);
    }
    SshdSceneOut out;
    in.join = g_ask_taken, g_ask_taken = false;
    {
        CoopSshdView v;
        in.partner_in_world = coop_sshd_view(&v) && v.have_partner;
    }
    { static int ms = -1; if (ms < 0) { const char *e = getenv("LARECOMP_COOP_SCENES_STUCK_MS"); ms = e && *e ? atoi(e) : 0; } g_sc.stuck_ms = (uint32_t)ms; }   // (tests)
    sshd_scenes_tick(&g_sc, &in, now_ms(), &out);
    g_out = out;
    if (out.hold_moves) atomic_store(&g_partner_chooses_ms, now_ms());
    atomic_store(&g_led_by_partner, g_sc.state == SSHD_SCS_STARTING || g_sc.state == SSHD_SCS_FOLLOW);
    if (out.finish && running && cur->name[0]) finish_event(c, cur, out.finish_orphan ? "stands still and its actor is gone" : "still runs here long after the partner's ended");
    g_ask = out.offer;
    {   // the words stay as long as the button means "join"
        static uint64_t said;
        static int words = SSHD_SCN_ASK;
        if (out.notice == SSHD_SCN_ASK || out.notice == SSHD_SCN_ASK_WATCH) words = out.notice;
        if (g_ask && (out.notice == words || !said)) said = now_ms();
        else if (g_ask && now_ms() - said >= 4500) coop_toast_push(notice_text(words)), said = now_ms();
        if (!g_ask) said = 0;
    }
    if (out.press_ok) g_inject_ok = 3, LOG("[scenes] f%llu box %d: A pressed for both t=%llu\n", (unsigned long long)frame, waits, (unsigned long long)now_ms());
    if (out.press_skip) g_inject_skip = 3;
    if (out.take) choice_take((uint8_t)(out.take - 1), frame);
    if (out.action == SSHD_SCA_START) start_begin(c, &out.start, frame);
    start_tick(c, frame, running);
    const char *t = notice_text(out.notice);
    if (t) coop_toast_push(t), LOG("[scenes] f%llu notice: %s\n", (unsigned long long)frame, t);
    if (out.notice == SSHD_SCN_LAYER) LOG("[scenes] f%llu not joining: another layer here, and the scene cannot be started here\n", (unsigned long long)frame);
    if (out.notice == SSHD_SCN_SEEN) LOG("[scenes] f%llu not joining: I have finished this scene already\n", (unsigned long long)frame);
    if (out.notice == SSHD_SCN_OWN) LOG("[scenes] f%llu not joining: that scene is one actor's own, only its own game can end it\n", (unsigned long long)frame);
    extern void coop_scene_dim(bool on);
    coop_scene_dim(out.dim);
    gate_tick(frame, stage, in_ev, &ev);
    // Both stand on one spot in a shared scene: the partner is drawn a step beside me (Zelda on Link's right, he on her left). With the story's own Zelda in
    // the scene they are not drawn (they covered her), nor right after a scene, until one of us has walked off the spot. LARECOMP_COOP_BESIDE=<units> (0: never drawn)
    {
        extern bool coop_avatar_story_zelda(void);
        static float side;
        static bool was, got;
        if (!got) { got = true; const char *e = getenv("LARECOMP_COOP_BESIDE"); side = e && *e ? (float)atof(e) : 110.0f; }
        const bool shared = g_sc.state == SSHD_SCS_STARTING || g_sc.state == SSHD_SCS_FOLLOW || (g_sc.state == SSHD_SCS_LEAD && g_sc.p_have && (g_sc.p_flags & SSHD_SCF_JOINED));
        const bool beside = shared && side != 0 && !coop_avatar_story_zelda();
        if (beside != was) LOG("[scenes] f%llu partner %s\n", (unsigned long long)frame, beside ? "drawn beside me in this scene" : "no longer beside me");
        coop_near_scene((shared && !beside) || (was && !beside), coop_pose_now_ms());
        CoopSshdView look;
        coop_pose_beside(!beside ? 0 : coop_sshd_view(&look) && look.my_look == SSHD_ROLE_ZELDA ? -side : side);
        was = beside;
    }
    static int l_state = -1;
    if ((int)g_sc.state != l_state) l_state = g_sc.state, LOG("[scenes] f%llu state %d (serial %08x, led %u followed %u declined %u waited out %u)\n", (unsigned long long)frame, l_state, g_sc.serial, g_sc.n_led, g_sc.n_followed, g_sc.n_declined, g_sc.n_waited_out);
    (void)em;
}

void coop_scenes_tick(Cpu *c) {
    if (g_probe < 0) g_probe = getenv("LARECOMP_SCENES_PROBE") && atoi(getenv("LARECOMP_SCENES_PROBE"));
    if (!g_is_skyward_100 || (!g_probe && !coop_sshd_enabled())) return;
    static uint64_t last_frame, first;
    uint64_t frame = renderer_present_count();
    if (frame == last_frame) return;
    last_frame = frame;
    uint64_t pl = tg_player();
    uint64_t em = rd64(SC_EM);
    if (!pl || !tg_guest_ptr(em)) return;
    if (!first) first = frame;
    int state = (int)rd32(em + SC_EM_STATE);
    SeenEvent cur;
    read_event(em, SC_EM_CUR, &cur);
    cur.owner = rd64(em + SC_EM_OWNER);
    int msg = msg_state();
    if (g_probe) probe_tick(frame, pl, em, &cur, state, msg);
    shutter_tick(frame, state != 0 && state != 7);
    scenes_tick(c, frame, pl, em, &cur, state, msg);
    if (g_probe) drive(c, frame - first);
}

void coop_scenes_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    (void)rx, (void)ry;
    static uint64_t last;
    static int asked;
    if (g_press_until && renderer_present_count() < g_press_until) *btn |= g_press_mask;   // (a test's press: the player's own, as far as this goes)
    uint64_t raw = *btn, fresh = raw & ~last;
    last = raw;
    if (fresh & (BTN_BIT_A | BTN_BIT_B)) g_raw_ok = true;
    if (fresh & BTN_BIT_PLUS) g_raw_skip = true;
    asked = (fresh & (BTN_BIT_A | 1ull << 15)) ? 0 : asked < 100 ? asked + 1 : asked;
    g_raw_asked = asked <= 30;

    if (g_start.on) *btn &= ~(BTN_BITS_MOVE | BTN_BIT_A | BTN_BIT_B), *lx = 0, *ly = 0;   // being brought: my own stick is off until the scene runs
    if (g_out.hold_ok) *btn &= ~(BTN_BIT_A | BTN_BIT_B);
    if (renderer_present_count() < g_walk_until) *lx = g_walk_lx, *ly = g_walk_ly;
    static bool eaten;   // a press that answered an offer never reaches the game, however long it is held
    if (!(raw & BTN_BIT_PLUS)) eaten = false;
    if (g_offer && (fresh & BTN_BIT_PLUS)) g_offer_taken = true, eaten = true;
    if (g_offer || eaten) *btn &= ~BTN_BIT_PLUS;
    if (g_ask && (fresh & BTN_BIT_PLUS)) g_ask_taken = true, eaten = true;
    if (g_ask) *btn &= ~BTN_BIT_PLUS;   // (+ answers the offer, it does not pause)
    if (eaten) *btn &= ~BTN_BIT_PLUS;
    if (g_out.hold_skip) *btn &= ~BTN_BIT_PLUS;
    if (g_out.hold_moves) *btn &= ~BTN_BITS_MOVE, *lx = 0, *ly = 0;
    if (g_inject_ok > 0) g_inject_ok--, *btn |= BTN_BIT_A;
    if (g_inject_skip > 0) g_inject_skip--, *btn |= BTN_BIT_PLUS;
}
