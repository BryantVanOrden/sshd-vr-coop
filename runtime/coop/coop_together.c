// Skyward Sword HD co-op "together" core: settings, the HELLO that tells each side what the other has on, the event queue, the actor list, test drivers and
// the raw-memory probes used to find offsets. The model and the rules are in sshd/docs/coop-together.md; the parts are coop_realm.c and coop_boss.c.
//
// Environment (all optional):
//   LARECOMP_COOP_TOGETHER=0|log|1   0 off; log = probes only, nothing is written into the game; default: on whenever co-op is on (the three settings decide what)
//   LARECOMP_COOP_TOG_MODES=<n>      override the three settings with a bit set (1 bosses, 2 mini-bosses, 4 realms) for tests
//   LARECOMP_COOP_TOG_PROBE=1        log what is loaded in Silent Realm / boss stages (profiles, vtables, health candidates, tear counter) and dump raw memory
//   LARECOMP_COOP_TOG_DUMP=<dir>     where tg_dump writes (default work/proof/tog)
//   LARECOMP_COOP_TOG_GOTO=<frames>,<tear|boss|siren|fruit>[,<dist>]   test driver: that many frames after the first Silent Realm / boss actor was seen, put MY Link
//                                    <dist> units (default 60) from the first actor of that kind (a real pick-up / a real sword reach follows from scripted input)
//   LARECOMP_COOP_TOG_HIT=<frames>,<n>[,<every>]   test driver: that many frames after my first boss was tracked, lower its health by n (as a hit would), again every
//                                    <every> frames; everything after the health change is the real path (detect, send, the partner's copy follows)
//   LARECOMP_COOP_TOG_TELE=<frames>,<x>,<y>,<z>[/<frames>,<x>,<y>,<z>...]   test driver: that many frames after the stage was entered, put MY Link at that place (up to 4 places,
//                                    ascending frames, any stage): into a boss's event trigger, in front of a chest. He faces the way he was moved.
//   LARECOMP_COOP_TOG_ROOMKILL=<frames>   test driver (coop_miniroom.c): the last blow, written, for every enemy of my Link's room
//   LARECOMP_COOP_TOG_LOG=<n>        at most n lines of per-event log (default 400)
//   Silent Realm test switches (coop_realm.c, read_env): LARECOMP_COOP_TOG_GOTO kinds end / carry / remake, LARECOMP_COOP_TOG_END, _CARRY, _QUIT_AT, _STOP_AT
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define TG_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define TG_MKDIR(p) mkdir((p), 0755)
#endif

#include "../settings.h"
#include "coop_net.h"
#include "coop_sshd.h"
#include "sshd_enemy.h"
#include "coop_together.h"
#include "coop_together_int.h"

extern uint64_t renderer_present_count(void);
bool coop_sshd_is_host(void);

TgCtx g_tg;

uint64_t tg_rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
uint32_t tg_rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
uint16_t tg_rd16(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
uint8_t tg_rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
void tg_wr16(uint64_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)a = v; }
void tg_wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }
float *tg_fp(uint64_t a) { return (float *)(uintptr_t)a; }
bool tg_guest_ptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }
static uint64_t now_ms(void) { return coop_net_now_ns() / 1000000ull; }

static int g_mode = -1;  // 0 off, 1 on, 2 log only
static bool g_probe;
static unsigned g_logmax = 400, g_logged;
static uint8_t g_env_modes;
static bool g_env_modes_set;
static char g_tele_stage[8];
static char g_dump_dir[512] = "work/proof/tog";

unsigned tg_logbudget(unsigned *counter, unsigned max) { return *counter < max ? ++*counter : 0; }

// ---- RX queue (co-op thread -> game thread)
#define RXQ 64
typedef struct { uint16_t type, len; uint8_t d[SSHD_TOG_BOSS_SIZE + 4]; uint64_t at; } Rx;
static Rx g_rx[RXQ];
static int g_rx_n;
static pthread_mutex_t g_rx_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint8_t g_theirs;  // the partner's announced modes (HELLO), 0 until heard
static volatile bool g_hello_seen;
void coop_together_rx_event(uint16_t type, const uint8_t *data, int len) {
    if (g_mode <= 0 || len < 1 || len > (int)sizeof g_rx[0].d) return;
    if (type == SSHD_EV_TOG_HELLO) {
        SshdTogHello h;
        if (sshd_tog_hello_decode(data, len, &h)) g_theirs = h.modes, g_hello_seen = true;
        return;
    }
    if (type != SSHD_EV_TOG_REALM && type != SSHD_EV_TOG_BOSS) return;
    pthread_mutex_lock(&g_rx_lock);
    if (g_rx_n < RXQ) {
        Rx *r = &g_rx[g_rx_n++];
        r->type = type, r->len = (uint16_t)len, r->at = now_ms();
        memcpy(r->d, data, (size_t)len);
    }
    pthread_mutex_unlock(&g_rx_lock);
}

bool tg_send(uint16_t type, const void *d, int len) { return coop_sshd_partner_up() && coop_sshd_send_event(type, d, len); }
void tg_toast(const char *text) { coop_toast_push(text); }

// ---- the actor list
bool tg_alive(uint64_t a) { return tg_guest_ptr(a) && tg_rd8(a + TG_A_LIFE) == 1 && tg_rd8(a + TG_A_DELETE) == 0; }
uint64_t tg_player(void) {
    uint64_t pl = tg_rd64(TG_PLAYER);
    return tg_guest_ptr(pl) && tg_rd64(pl) == TG_PLAYER_VTABLE ? pl : 0;
}
static uint64_t g_act[TG_MAXACT];
static int g_nact;
static bool g_fresh;
static uint64_t g_last_list_ms;
const uint64_t *tg_list(int *n) { *n = g_nact; return g_act; }
bool tg_list_fresh(void) { return g_fresh; }
static void refresh_list(void) {
    g_nact = 0;
    uint64_t pl = tg_player();
    if (!pl) return;
    uint64_t n = pl + TG_A_ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {  // (back to the first node)
        uint64_t prev = tg_rd64(n + 8);
        if (!tg_guest_ptr(prev)) break;
        n = prev;
    }
    for (int i = 0; i < 8192 && tg_guest_ptr(n) && g_nact < TG_MAXACT; i++, n = tg_rd64(n)) {
        uint64_t a = tg_rd64(n + 16);
        if (tg_guest_ptr(a) && tg_rd8(a + TG_A_LIFE) == 1) g_act[g_nact++] = a;
    }
}
uint32_t tg_actor_key(uint64_t a) {
    float spawn[3];
    memcpy(spawn, tg_fp(a + TG_A_SPAWN), 12);
    const float *pos = tg_fp(a + TG_A_POS);
    float d[3] = {spawn[0] - pos[0], spawn[1] - pos[1], spawn[2] - pos[2]};
    bool spawn_ok = isfinite(spawn[0] + spawn[1] + spawn[2]) && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 4.0e7f;
    return sshd_enemy_key(tg_rd16(a + TG_A_PROFILE), (int8_t)tg_rd8(a + TG_A_ROOM), tg_rd16(a + TG_A_OBJID), tg_rd32(a + TG_A_PARAMS2), spawn_ok ? spawn : pos);
}

// ---- item flags / counters (the packed FlagIndex decode of coop_flags.c)
#define TG_MAXIDS 2048
static uint16_t item_packed(unsigned id) {
    uint64_t mgr = tg_rd64(TG_M_ITEM);
    if (!mgr) return 0xffff;
    uint64_t fi = tg_rd64(mgr + 0x18), fl = tg_rd64(mgr + 0x30);
    if (!fi || !fl) return 0xffff;
    uint64_t defs = tg_rd64(fi + 8);
    unsigned nd = tg_rd16(fi), nw = tg_rd16(mgr + 8);
    if (!defs || nd == 0 || nd > TG_MAXIDS || nw == 0 || nw > 0x200 || id >= nd) return 0xffff;
    unsigned idx = tg_rd8(defs + 2 * id), sm = tg_rd8(defs + 2 * id + 1);
    if (idx == 0xff || idx >= nw) return 0xffff;
    return (uint16_t)(((2u << (sm & 15)) - 1) & (tg_rd16(fl + 2 * idx) >> (sm >> 4)));
}
uint16_t tg_item_value(unsigned id) { return item_packed(id); }
bool tg_item_set(unsigned id, uint16_t v) {
    uint64_t mgr = tg_rd64(TG_M_ITEM);
    if (!mgr || !g_tg.cpu || g_tg.test_only || item_packed(id) == 0xffff) return false;
    Cpu saved = *g_tg.cpu;
    g_tg.cpu->x[0] = mgr, g_tg.cpu->x[1] = id, g_tg.cpu->x[2] = v;
    guest_call(g_tg.cpu, tg_rd64(tg_rd64(mgr) + TG_VT_SETVAL));
    *g_tg.cpu = saved;
    return true;
}

// ---- moving my Link next to a place (test driver)
static const int SPOTS[] = {TG_A_POS, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
static const int MTX_T[3] = {0x200, 0x210, 0x220};
// Where Link's fall began: the highest he has been since he left the ground (at his feet while on it). The landing is judged from it, so after a move it
// must say "here", or the way back from a fall (or a long move down) is taken for a long fall and costs hearts. And his speed up or down.
// (1.0.0, found in dumps of the player on the ground, rising and falling: sshd/docs/coop-scenes.md)
static const int FALL_Y[] = {0x6520, 0x6670}, SPEED_Y[] = {0x1ec, 0x3d24, 0x6688};
void tg_move_link_near(const float to[3], float dist) {
    uint64_t pl = tg_player();
    if (!pl || g_tg.test_only) return;
    const float *me = tg_fp(pl + TG_A_POS);
    float dx = to[0] - me[0], dz = to[2] - me[2], l = sqrtf(dx * dx + dz * dz);
    if (l < 1.0f) dx = 0, dz = 1, l = 1;
    float dst[3] = {to[0] - dx / l * dist, to[1] + 20.0f, to[2] - dz / l * dist};
    float d3[3] = {dst[0] - me[0], dst[1] - me[1], dst[2] - me[2]};
    for (size_t q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) {
        float *v = tg_fp(pl + (uint64_t)SPOTS[q]);
        for (int k = 0; k < 3; k++) v[k] += d3[k];
    }
    for (int k = 0; k < 3; k++) *tg_fp(pl + (uint64_t)MTX_T[k]) += d3[k], tg_fp(TG_PLAYER_CENTRE)[k] += d3[k];
    for (size_t q = 0; q < sizeof FALL_Y / sizeof *FALL_Y; q++) *tg_fp(pl + (uint64_t)FALL_Y[q]) = dst[1];
    for (size_t q = 0; q < sizeof SPEED_Y / sizeof *SPEED_Y; q++) *tg_fp(pl + (uint64_t)SPEED_Y[q]) = 0.0f;
    *(int16_t *)(uintptr_t)(pl + TG_A_ROT + 2) = (int16_t)(int)(atan2f(dx, dz) * (32768.0f / 3.14159265f));
}

// ---- raw dumps for offline offset hunting
void tg_dump(const char *tag, uint64_t addr, size_t n) {
    if (!g_probe || !tg_guest_ptr(addr & ~7ull)) return;
    TG_MKDIR("work");
    TG_MKDIR("work/proof");
    TG_MKDIR(g_dump_dir);
    char p[640];
    snprintf(p, sizeof p, "%s/%s.bin", g_dump_dir, tag);
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fwrite((const void *)(uintptr_t)addr, 1, n, f);
    fclose(f);
}

// ---- init, hello, the tick
static void init(void) {
    const char *e = getenv("LARECOMP_COOP_TOGETHER");
    g_mode = 1;
    if (e && *e) g_mode = !strcmp(e, "0") ? 0 : !strcmp(e, "log") ? 2 : 1;
    g_tg.test_only = g_mode == 2;
    if ((e = getenv("LARECOMP_COOP_TOG_PROBE")) && *e == '1') g_probe = true, g_tg.log_mode = 1;
    if ((e = getenv("LARECOMP_COOP_TOG_MODES")) && *e) g_env_modes = (uint8_t)(atoi(e) & 7), g_env_modes_set = true;
    if ((e = getenv("LARECOMP_COOP_TOG_DUMP")) && *e) snprintf(g_dump_dir, sizeof g_dump_dir, "%s", e);
    if ((e = getenv("LARECOMP_COOP_TOG_LOG")) && *e) g_logmax = (unsigned)atoi(e);
    g_tg.host = coop_sshd_is_host();
    if (g_mode) LOG("[coop-together] on (%s)%s\n", g_mode == 2 ? "log only" : "sync", g_probe ? ", probing" : "");
}


static uint8_t my_modes(void) {
    if (g_env_modes_set) return g_env_modes;
    return (uint8_t)((g_settings.coop_bosses ? SSHD_TOG_BOSSES : 0) | (g_settings.coop_minibosses ? SSHD_TOG_MINIBOSSES : 0) | (g_settings.coop_realms ? SSHD_TOG_REALMS : 0));
}

static void drain(uint64_t now) {
    Rx q[RXQ];
    int nq;
    pthread_mutex_lock(&g_rx_lock);
    nq = g_rx_n, g_rx_n = 0;
    memcpy(q, g_rx, sizeof g_rx[0] * (size_t)nq);
    pthread_mutex_unlock(&g_rx_lock);
    (void)now;
    for (int i = 0; i < nq; i++) {
        if (q[i].type == SSHD_EV_TOG_REALM) tg_realm_rx(q[i].d, q[i].len, q[i].at);
        else if (q[i].type == SSHD_EV_TOG_BOSS) tg_boss_rx(q[i].d, q[i].len, q[i].at);
    }
}

// A reboot in this process (Join, title): the actors the boss and realm sharing held are gone, and their memory is something else's now. An empty stage name makes the
// next tick a stage change, which clears them; the role is read again (the next session may host where this one joined).
RT_ON_RESET(coop_together_reset) {
    memset(g_tg.stage, 0, sizeof g_tg.stage);
    g_tg.partner_here = false, g_tg.frame = 0, g_nact = 0, g_mode = -1;
    pthread_mutex_lock(&g_rx_lock);
    g_rx_n = 0;
    pthread_mutex_unlock(&g_rx_lock);
}

void coop_together_tick(Cpu *c) {
    if (g_mode == 0) return;
    if (g_mode < 0) {
        if (!coop_sshd_ready() || !g_is_skyward_100) return;
        init();
        if (g_mode <= 0) return;
    }
    if (!coop_sshd_enabled()) return;
    uint64_t frame = renderer_present_count();
    if (frame == g_tg.frame) return;
    g_tg.frame = frame;
    uint64_t now = g_tg.ms = now_ms();
    g_tg.cpu = c;
    g_fresh = false;
    char stage[8];
    int8_t room, layer;
    if (!coop_sshd_live_stage(stage, &room, &layer)) return;
    if (memcmp(stage, g_tg.stage, 8)) {
        char old[9] = {0}, nw[9] = {0};
        memcpy(old, g_tg.stage, 8), memcpy(nw, stage, 8);
        memcpy(g_tg.stage, stage, 8);
        g_tg.stage_hash = sshd_enemy_stage_hash(nw);
        g_tg.kind = sshd_tog_stage_kind(nw);
        g_nact = 0;
        tg_realm_stage_changed(old, nw);
        tg_boss_stage_changed(old, nw);
        tg_room_stage_changed(old, nw);
        if (g_tg.log_mode || g_tg.kind) LOG("[coop-together] stage %s -> %s (%s)\n", old, nw, g_tg.kind == SSHD_STAGE_REALM ? "Silent Realm" : g_tg.kind == SSHD_STAGE_BOSS ? "boss room" : "other");
    }
    // the partner: connected and in this stage
    CoopSshdView v;
    bool here = coop_sshd_view(&v) && v.have_partner && v.same_stage && v.partner_age_s < 1.5f;
    if (here) memcpy(g_tg.partner, v.partner_pos, 12);
    if (here && !g_tg.partner_here) {
        tg_realm_partner_arrived();
        tg_boss_partner_arrived();
    }
    g_tg.partner_here = here;
    // the partner went into a Silent Realm / a boss room and I am elsewhere: say so once (no one is pulled in; the gate / the door is theirs to take)
    {
        static int last_pk;
        int pk = sshd_tog_stage_kind(v.partner_stage);
        if (pk != last_pk && v.have_partner && v.partner_up && !here && pk != SSHD_STAGE_OTHER && g_tg.kind == SSHD_STAGE_OTHER && (g_tg.mine & (pk == SSHD_STAGE_REALM ? SSHD_TOG_REALMS : SSHD_TOG_BOSSES)))
            tg_toast(pk == SSHD_STAGE_REALM ? "Partner entered a Silent Realm: go in through the gate to join" : "Partner is in a boss room: enter it to fight together");
        last_pk = v.have_partner && v.partner_up ? pk : 0;
    }
    // modes: mine and (once heard) theirs; the HELLO goes out on connect, on a change and every 10 s
    g_tg.mine = my_modes();
    static uint8_t last_sent = 0xff;
    static uint64_t last_hello;
    static bool was_up;
    bool up = coop_sshd_partner_up();
    if (up && (!was_up || g_tg.mine != last_sent || now - last_hello > 10000)) {
        SshdTogHello h = {g_tg.mine};
        uint8_t b[SSHD_TOG_HELLO_SIZE];
        sshd_tog_hello_encode(&h, b);
        if (coop_sshd_send_event(SSHD_EV_TOG_HELLO, b, sizeof b)) last_sent = g_tg.mine, last_hello = now;
    }
    if (!up && was_up) g_hello_seen = false, g_theirs = 0;
    was_up = up;
    g_tg.theirs = g_hello_seen ? g_theirs : 0;
    uint8_t eff = sshd_tog_effective(g_tg.mine, g_tg.theirs);
    if (eff != g_tg.eff && g_logged < g_logmax) g_logged++, LOG("[coop-together] modes in force: bosses %d, mini-bosses %d, realms %d (mine %d, partner's %d)\n", !!(eff & 1), !!(eff & 2), !!(eff & 4), g_tg.mine, g_tg.theirs);
    g_tg.eff = eff;
    drain(now);
    {  // test driver: LARECOMP_COOP_TOG_TELE
        static int nt = -1, ti; static int tf[4]; static float tp[4][3]; static uint64_t entered;
        if (nt < 0) {
            nt = 0;
            for (const char *e = getenv("LARECOMP_COOP_TOG_TELE"); e && *e && nt < 4;) {
                if (sscanf(e, "%d,%f,%f,%f", &tf[nt], &tp[nt][0], &tp[nt][1], &tp[nt][2]) != 4 || tf[nt] < 0) break;
                nt++;
                e = strchr(e, '/');
                if (e) e++;
            }
        }
        if (memcmp(stage, g_tele_stage, 8)) { memcpy(g_tele_stage, stage, 8); entered = tg_player() ? frame : 0; ti = 0; }
        if (!entered && tg_player()) entered = frame;
        if (ti < nt && entered && frame >= entered + (uint64_t)tf[ti] && tg_player()) {
            tg_move_link_near(tp[ti], 0.0f);
            LOG("[coop-together] TEST: f%llu my Link goes to %.0f %.0f %.0f\n", (unsigned long long)frame, tp[ti][0], tp[ti][1], tp[ti][2]);
            ti++;
        }
    }
    // the actor list: only where it matters, every 250 ms
    bool want = g_probe ? true : (g_tg.kind == SSHD_STAGE_REALM ? (eff & SSHD_TOG_REALMS) : (eff & (SSHD_TOG_BOSSES | SSHD_TOG_MINIBOSSES)));
    if (want && now - g_last_list_ms >= 250) {
        g_last_list_ms = now;
        refresh_list();
        g_fresh = true;
    } else if (!want) g_nact = 0;
    tg_realm_tick();
    tg_boss_tick();
    tg_room_tick();
}

// (coop_flags.c, game thread) is this scene flag written by an "all enemies dead" tag that is loaded right now? Such a flag is per player while mini-bosses
// together is on here (each game's own enemies decide it: coop_miniroom.c); with the switch off the flags behave as before.
bool coop_together_flag_is_enemy_tag(uint16_t id) {
    if (g_mode != 1 || !(my_modes() & SSHD_TOG_MINIBOSSES)) return false;
    return tg_room_flag_is_enemy_tag(id);
}
