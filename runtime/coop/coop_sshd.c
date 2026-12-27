// Skyward Sword HD co-op, step 1: both games exchange live player state (see coop_sshd.h).
//
// Threads: the render thread calls coop_sshd_frame() once per presented frame (from save_editor_frame): it reads Link out of guest memory and sends a
// 96-byte sshd_wire state at ~30 Hz (coop_net_send_state only queues a datagram). One co-op thread owns the session (create, host / join, coop_session_tick
// at 20 Hz, the once-a-second partner log) and is the ONLY reader of the partner's datagrams: it decodes each new one into g_view (guarded by g_view_lock)
// and the render thread (the radar, runtime/ui/coop_radar.mm) takes copies with coop_sshd_view(). The CoopNet pointer is shared under g_net_lock: the
// render thread holds the lock for the few calls it makes on it, the co-op thread takes it only to unpublish the pointer before it destroys the net, so the
// net is never freed under a user. coop_sshd_shutdown() sets g_stop, joins the thread (which then unpublishes and frees), and turns the frame hook off.
// sshd/coop's CoopNet has its own socket worker besides.
//
// Where Link lives (Switch 1.0.0 build, dAcPy_c, 64-bit): PLAYER (cheats.mm) = main+0x1826AD0 holds the dAcPy_c *, vtable main+0x1637D28. The decomp
// (zeldaret/ss, the Wii build) has dAcBase_c::mRotation (mAng3_c, 3 x s16) at +0xB8 and mPosition (mVec3_c) at +0xC0; the Switch build is 64-bit, so
// pointers are 8 bytes and those offsets moved: the real ones are found with LARECOMP_COOP_PROBE=1 (probe() below), see POS_OFF.
// The stage name is SpawnInfo::stageName (SizedString<32>) of dScGame_c::currentSpawnInfo, followed by room (+0x22) and layer (+0x23); it is a static in
// the module's data, found by scanning for a "F000" / "D100" shaped string (find_stage) until STAGE_OFF is known.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle/voices.h"
#include "../hle.h"
#include "../settings.h"
#include "coop_net.h"
#include "coop_session.h"
#include "sshd_wire.h"
#include "coop_sshd.h"
#include "coop_flags.h"
#include "coop_enemy.h"
#include "coop_together.h"
#include "coop_scenes.h"
#include "sshd_scenes.h"
#include "sshd_enemy.h"
#include "sshd_together.h"
#include "coop_world.h"
#include "../../sshd/stream/start_record.h"
#include "coop_pose.h"

// coop_pose_net.c (the pose replay glue)
extern void coop_pose_net_frame(uint64_t frame);
extern void coop_pose_net_rx(const uint8_t *data, int len);

// ---- guest memory (all offsets from MAIN_BASE, cheats.mm)
#define PLAYER (MAIN_BASE + 0x1826AD0ull)         // dAcPy_c * (Link), null without him
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define SAVE_HEALTH (MAIN_BASE + 0x5AF0056ull)    // u16 capacity, u16, u16 current: quarter hearts
// Link's fields inside the dAcPy_c (0 = not known yet: LARECOMP_COOP_POS_OFF, from the probe)
// Found with the probe: mPosition (3 floats) at +0x144, a self pointer at +0x118 points to it (dAcBase_c::mpPosition), the
// rotation mAng3_c is right in front of it (+0x13c: x, +0x13e: y = yaw, +0x140: z), and the stage name is SpawnInfo::stageName at main+0x1823c2c.
#ifndef COOP_POS_OFF
#define COOP_POS_OFF 0x144
#endif
// The LIVE stage is dScGame_c::currentSpawnInfo = main+0x2bf98d8 (SpawnInfo: stageName[32], +0x22 room, +0x23 layer; nextSpawnInfo follows at +0x2c).
// Found with LARECOMP_COOP_STAGE_WATCH=1 on a new game: nextSpawnInfo (0x2bf9904) changes when a load is requested and currentSpawnInfo
// 27-56 frames later when it is copied (F405 title -> F000 layer 20 at frame 4241 -> F001r room 1 layer 15 at frame 12484). The old 0x1823c2c
// ("F402") is a stale static that never changes.
#ifndef COOP_STAGE_OFF
#define COOP_STAGE_OFF 0x2bf98d8
#endif
#define PROBE_BYTES 0x600

static uint32_t g_pos_off = COOP_POS_OFF, g_yaw_off, g_stage_off = COOP_STAGE_OFF;
static _Atomic bool g_enabled;
static bool g_probe, g_host, g_inited, g_thread_up;
static int g_role;
static _Atomic int g_look;  // SSHD_ROLE_*: what the partner sees (settings player_look, or the role; coop_sshd_set_look)
static char g_join[64], g_code[16], g_bind[32];

static CoopNet *g_net;  // guarded by g_net_lock
static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_view_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_partner_look = -1;  // the partner's chosen look (SSHD_ROLE_*), -1 before the first state; read per draw by coop_skin.c
int coop_sshd_partner_look(void) { return atomic_load(&g_partner_look); }
static bool name_is(const char *a, const char *b) { for (; *a && *b; a++, b++) if ((*a | 0x20) != (*b | 0x20)) return false; return !*a && !*b; }
const char *coop_sshd_partner_label(const CoopSshdView *v, char *out, unsigned cap) {
    const char *n = v->partner_name;
    int look = atomic_load(&g_partner_look);   // (-1 before their first state: then the seat's role)
    if (look < 0) look = v->partner_role;
    if (!n[0] || name_is(n, "Link") || name_is(n, "Zelda")) n = look == SSHD_ROLE_ZELDA ? "Zelda" : "Link";
    snprintf(out, cap, "%s", n);
    return out;
}
static CoopSshdView g_view;  // guarded by g_view_lock (partner_age_s is filled by coop_sshd_view)
static uint64_t g_partner_rx_ms;
static pthread_t g_thread;
static _Atomic bool g_stop, g_down;
static pthread_mutex_t g_world_lock = PTHREAD_MUTEX_INITIALIZER;
static SshdWorldId g_world;
static _Atomic bool g_world_dirty;

static uint64_t now_ms(void) { return coop_net_now_ns() / 1000000ull; }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static float rdf(uint64_t a) { return *(volatile float *)(uintptr_t)a; }

static bool player_ptr(uint64_t *p) {
    uint64_t v = rd64(PLAYER);
    if (!v || rd64(v) != PLAYER_VTABLE) return false;
    *p = v;
    return true;
}

// ---- the stage name
static bool stage_text_ok(const uint8_t *s) {  // "F000", "D100", "F001r", "F000_1": a letter, three digits, up to 4 more name characters, NUL, zeros after
    if (s[0] < 'A' || s[0] > 'Z') return false;
    for (int i = 1; i < 4; i++) if (s[i] < '0' || s[i] > '9') return false;
    int n = 4;
    while (n < 8 && ((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '_')) n++;
    if (n >= 8 || s[n]) return false;
    for (int i = n; i < 32; i++) if (s[i]) return false;
    return true;
}
// scan the main module's data (.data + .bss) for SpawnInfo-shaped objects; returns the count, offsets (from MAIN_BASE) in out
static int find_stage(uint32_t *out, int cap) {
    const Module *m = &g_modules[0];
    int n = 0;
    uint64_t lo = m->base + m->data_off, hi = lo + m->data_size;
    for (uint64_t a = lo; a + 0x30 <= hi && n < cap; a += 4) {
        uint8_t c = *(volatile uint8_t *)(uintptr_t)a;
        if (c < 'A' || c > 'Z') continue;
        const uint8_t *s = (const uint8_t *)(uintptr_t)a;
        if (!stage_text_ok(s)) continue;
        if (s[0x22] >= 64 || s[0x23] >= 16) continue;  // room, layer
        out[n++] = (uint32_t)(a - MAIN_BASE);
    }
    return n;
}
static bool read_stage(char stage[SSHD_STAGE_LEN], int8_t *room, int8_t *layer) {
    if (!g_stage_off) return false;
    const uint8_t *s = (const uint8_t *)(uintptr_t)(MAIN_BASE + g_stage_off);
    if (!stage_text_ok(s)) return false;
    memset(stage, 0, SSHD_STAGE_LEN);
    memcpy(stage, s, strnlen((const char *)s, SSHD_STAGE_LEN - 1));
    *room = (int8_t)s[0x22];
    *layer = (int8_t)s[0x23];
    return true;
}

// Any thread: the live stage name (8 bytes, NUL padded), room and layer, read straight from the game. False until a game is running.
bool coop_sshd_live_stage(char stage[8], int8_t *room, int8_t *layer) {
    char st[SSHD_STAGE_LEN];
    if (!g_is_skyward_100 || !read_stage(st, room, layer)) return false;
    memcpy(stage, st, 8);
    return true;
}

// ---- LARECOMP_COOP_STAGE_WATCH=1: which stage-shaped string in the module data changes when a stage loads? (finding: main+0x1823c2c stayed "F402" through
// the whole new game incl. the intro and Link leaving his room, so it is probably NOT the current stage; this watches every candidate so the real one can be
// named from a log). The candidate list is rebuilt every 10 s (a full scan of .data / .bss); the strings of the known ones are compared every 500 ms.
#define WATCH_MAX 96
static void stage_watch(uint64_t frame) {
    static uint32_t off[WATCH_MAX];
    static uint8_t prev[WATCH_MAX][0x24];
    static int n;
    static uint64_t scan_ms, cmp_ms;
    uint64_t t = now_ms();
    if (t - scan_ms > 10000) {
        scan_ms = t;
        uint32_t c[WATCH_MAX];
        int m = find_stage(c, WATCH_MAX);
        for (int i = 0; i < m; i++) {
            int k = 0;
            while (k < n && off[k] != c[i]) k++;
            if (k < n) continue;
            if (n >= WATCH_MAX) break;
            off[n] = c[i];
            memcpy(prev[n], (const void *)(uintptr_t)(MAIN_BASE + c[i]), 0x24);
            LOG("[coop-stage-watch] f%llu candidate main+%#x \"%s\" room %u layer %u\n", (unsigned long long)frame, c[i], (const char *)prev[n], prev[n][0x22], prev[n][0x23]);
            n++;
        }
    }
    if (t - cmp_ms < 500) return;
    cmp_ms = t;
    for (int i = 0; i < n; i++) {
        uint8_t cur[0x24];
        memcpy(cur, (const void *)(uintptr_t)(MAIN_BASE + off[i]), sizeof cur);
        if (memcmp(cur, prev[i], 0x24)) {
            cur[0x1f] = 0;
            LOG("[coop-stage-watch] f%llu main+%#x CHANGED \"%.31s\" room %u layer %u  ->  \"%.31s\" room %u layer %u\n", (unsigned long long)frame, off[i],
                (const char *)prev[i], prev[i][0x22], prev[i][0x23], (const char *)cur, cur[0x22], cur[0x23]);
            memcpy(prev[i], cur, sizeof cur);
        }
    }
}

// ---- the probe: LARECOMP_COOP_PROBE=1 logs, once a second, which float triples of the dAcPy_c object changed (Link walking changes his position triple
// and nothing else is a metre-sized triple that moves like it) plus the s16 triple in front of each (the rotation, if the Wii order holds) and the
// pointers that point back into the object (dAcBase_c::mpPosition does in the Wii build)
static void probe(uint64_t frame, uint64_t p) {
    static uint64_t last_ms, last_p;
    static uint8_t prev[PROBE_BYTES];
    static bool have_prev;
    uint64_t t = now_ms();
    if (t - last_ms < 1000) return;
    last_ms = t;
    uint8_t cur[PROBE_BYTES];
    memcpy(cur, (const void *)(uintptr_t)p, PROBE_BYTES);
    if (p != last_p) {
        last_p = p;
        have_prev = false;
        LOG("[coop-probe] f%llu dAcPy_c at %#llx (main+%#llx), vtable ok\n", (unsigned long long)frame, (unsigned long long)p, (unsigned long long)(p - MAIN_BASE));
        for (int o = 0; o + 8 <= PROBE_BYTES; o += 8) {
            uint64_t v;
            memcpy(&v, cur + o, 8);
            if (v > p && v < p + PROBE_BYTES)
                LOG("[coop-probe]   self pointer at +%#x -> +%#llx (floats there: %.2f %.2f %.2f)\n", o, (unsigned long long)(v - p), rdf(v), rdf(v + 4), rdf(v + 8));
        }
        int shown = 0;
        for (int o = 0; o + 12 <= PROBE_BYTES && shown < 40; o += 4) {
            float f[3];
            memcpy(f, cur + o, 12);
            bool ok = true, big = false;
            for (int i = 0; i < 3; i++) {
                if (!isfinite(f[i]) || fabsf(f[i]) > 100000.0f) ok = false;
                if (fabsf(f[i]) >= 1.0f) big = true;
            }
            if (ok && big) LOG("[coop-probe]   triple +%#x  %.3f %.3f %.3f\n", o, f[0], f[1], f[2]), shown++;
        }
    }
    if (have_prev) {
        int shown = 0;
        for (int o = 0; o + 12 <= PROBE_BYTES && shown < 24; o += 4) {
            float f[3], g[3];
            memcpy(f, cur + o, 12);
            memcpy(g, prev + o, 12);
            int changed = 0;
            bool ok = true;
            for (int i = 0; i < 3; i++) {
                if (!isfinite(f[i]) || !isfinite(g[i]) || fabsf(f[i]) > 100000.0f) ok = false;
                else if (fabsf(f[i] - g[i]) > 0.01f) changed++;
            }
            if (!ok || changed < 2) continue;
            int16_t r[3] = {0, 0, 0};
            if (o >= 8) memcpy(r, cur + o - 8, 6);
            LOG("[coop-probe] f%llu MOVED +%#x  %.3f %.3f %.3f  (d %.3f %.3f %.3f)  s16 at -8: %d %d %d\n", (unsigned long long)frame, o, f[0], f[1], f[2],
                f[0] - g[0], f[1] - g[1], f[2] - g[2], r[0], r[1], r[2]);
            shown++;
        }
        if (!shown) LOG("[coop-probe] f%llu nothing moved\n", (unsigned long long)frame);
    }
    memcpy(prev, cur, PROBE_BYTES);
    have_prev = true;
    static uint64_t stage_ms;
    if (t - stage_ms > 10000) {
        stage_ms = t;
        uint32_t c[24];
        int n = find_stage(c, 24);
        for (int i = 0; i < n; i++) {
            const uint8_t *s = (const uint8_t *)(uintptr_t)(MAIN_BASE + c[i]);
            LOG("[coop-probe] stage string at main+%#x \"%s\" room %u layer %u entrance %u night %u\n", c[i], (const char *)s, s[0x22], s[0x23], s[0x24], s[0x25]);
        }
        if (!n) LOG("[coop-probe] no stage-shaped string in the module data\n");
    }
}

// ---- the session thread
static void on_notice(void *u, int kind, const char *name, int arg) {
    (void)u;
    char msg[160];
    snprintf(msg, sizeof msg, coop_session_notice_text(kind), name ? name : "");  // (the text may hold one %s: the partner's name)
    LOG("[coop] %s (kind %d, arg %d)\n", msg, kind, arg);
}
static void on_partner_world(void *u, const uint8_t *id, int len) {
    (void)u;
    SshdWorldId w;
    if (sshd_world_decode(id, len, &w)) LOG("[coop] partner is in %.8s room %d layer %d\n", w.stage, w.room, w.layer);
}
static void on_event(void *u, uint16_t type, const uint8_t *data, int len) {  // (co-op thread; flags are queued for the game thread)
    (void)u;
    if (type >= SSHD_EV_ENEMY_OWN && type <= SSHD_EV_ENEMY_DROP) coop_enemy_rx_event(type, data, len);  // (enemies 80-83)
    else if (type >= SSHD_EV_TOG_HELLO && type <= SSHD_EV_TOG_BOSS) coop_together_rx_event(type, data, len);  // (together: 112-114)
    else if (type >= 96 && type < 112) coop_world_game_event(type, data, len);  // world / record transfer (sshd/coop/sshd_world_net.h, runtime/coop/coop_world.c)
    else if (type >= SSHD_EV_SC_HELLO && type <= SSHD_EV_SC_SYNC) coop_scenes_rx(type, data, len);  // (scenes together: 128-132)
    else if (type == 150) voices_rx_reply(data, len);  // (voice acting: the partner's chosen reply)
    else coop_flags_rx(type, data, len);
}
static void on_connected(void *u, bool host, int my_role, int partner_role) {
    (void)u;
    LOG("[coop] connected (%s), I am %s, partner %s\n", host ? "host" : "guest", my_role == COOP_ROLE_ZELDA ? "Zelda" : "Link",
        partner_role == COOP_ROLE_ZELDA ? "Zelda" : "Link");
}
static void netlog(void *u, const char *line) { (void)u; LOG("[coop-net] %s\n", line); }
static void on_pose(void *u, const uint8_t *data, int len) { (void)u; coop_pose_net_rx(data, len); }  // (transport worker thread)

static void log_partner(CoopNet *n) {
    CoopNetInfo info;
    coop_net_info(n, &info);
    uint8_t buf[COOP_STATE_MAX];
    int len = 0;
    uint32_t seq = 0;
    double age = 0;
    if (!coop_net_get_state(n, buf, sizeof buf, &len, &seq, &age)) {
        if (info.state == COOP_S_CONNECTED || info.partner_up) LOG("[coop] connected, no partner state yet (tx %llu)\n", (unsigned long long)info.tx_state);
        return;
    }
    SshdPlayerState s;
    if (!sshd_wire_decode(buf, len, &s)) { LOG("[coop] partner state undecodable (%d bytes)\n", len); return; }
    LOG("[coop] partner %s at %.2f %.2f %.2f in %s (room %d), facing %.2f rad, state age %.0f ms, rtt %d ms, rx %llu lost %llu\n",
        s.role == SSHD_ROLE_ZELDA ? "Zelda" : "Link", s.pos[0], s.pos[1], s.pos[2], s.stage[0] ? s.stage : "?", s.room, s.yaw, age * 1000.0, info.rtt_ms,
        (unsigned long long)info.rx_state, (unsigned long long)info.rx_lost);
}

// co-op thread: take the newest partner datagram (if new) and publish it
static void poll_partner(CoopNet *n) {
    static uint32_t last_seq;
    static bool have_seq;
    uint8_t buf[COOP_STATE_MAX];
    int len = 0;
    uint32_t seq = 0;
    double age = 0;
    if (!coop_net_get_state(n, buf, sizeof buf, &len, &seq, &age)) return;
    if (have_seq && seq == last_seq) return;
    have_seq = true, last_seq = seq;
    SshdPlayerState s;
    if (!sshd_wire_decode(buf, len, &s)) return;
    CoopNetInfo info;
    coop_net_info(n, &info);
    pthread_mutex_lock(&g_view_lock);
    g_view.have_partner = !(s.sanitized & SSHD_SAN_POS);  // (a position that was not finite is not drawn)
    g_view.partner_role = s.role;
    atomic_store(&g_partner_look, s.role == SSHD_ROLE_ZELDA ? SSHD_ROLE_ZELDA : SSHD_ROLE_LINK);
    memcpy(g_view.partner_stage, s.stage, sizeof g_view.partner_stage);
    g_view.partner_room = s.room, g_view.partner_layer = s.layer;
    memcpy(g_view.partner_pos, s.pos, sizeof g_view.partner_pos);
    g_view.partner_yaw = s.yaw;
    g_view.partner_health = s.health, g_view.partner_max_health = s.max_health;
    g_view.rtt_ms = info.rtt_ms;
    g_partner_rx_ms = now_ms() - (uint64_t)(age * 1000.0);
    pthread_mutex_unlock(&g_view_lock);
}

bool coop_sshd_view(CoopSshdView *v) {
    memset(v, 0, sizeof *v);
    if (!atomic_load(&g_enabled)) return false;
    pthread_mutex_lock(&g_view_lock);
    *v = g_view;
    uint64_t rx = g_partner_rx_ms;
    pthread_mutex_unlock(&g_view_lock);
    v->active = true;
    v->host = g_host;
    v->my_look = (uint8_t)atomic_load(&g_look);
    pthread_mutex_lock(&g_net_lock);
    if (g_net) {
        CoopNetInfo info;
        coop_net_info(g_net, &info);
        v->partner_up = info.state == COOP_S_CONNECTED || info.partner_up;
        snprintf(v->partner_name, sizeof v->partner_name, "%s", info.partner_name);
    }
    pthread_mutex_unlock(&g_net_lock);
    if (v->have_partner) v->partner_age_s = (float)((double)(now_ms() - rx) / 1000.0);
    v->same_stage = v->have_self && v->have_partner && !strncmp(v->self_stage, v->partner_stage, SSHD_STAGE_LEN);
    return true;
}

// A guest whose host does not answer looks for the game on the network, so that another Wi-Fi (travelling, a phone's hotspot) or a new address needs nothing typed: the host's
// presence (UDP 47801) says where it is now. Listening only, and only while not connected. LARECOMP_COOP_PRESENCE=0: off (two instances on one PC).
static bool find_host(CoopNet *n, bool on) {
    static bool listening;
    if (on != listening) {
        listening = on;
#if defined(__ANDROID__)
        extern void mp_multicast_lock(bool on);
        mp_multicast_lock(on);
#endif
        CoopPresenceInfo me;
        memset(&me, 0, sizeof me);
        coop_net_presence_set(n, on ? &me : NULL);
        if (on) LOG("[coop] %s does not answer: looking for the game on this network\n", g_join);
        return false;
    }
    if (!on) return false;
    CoopPeer p[16];
    const char *names[16], *addrs[16];
    char at[16][80];
    int c = coop_net_peers(n, p, 16), k = 0;
    for (int i = 0; i < c; i++) {
        if (!(p[i].flags & COOP_PRES_HOSTING) || p[i].version != COOP_PROTOCOL) continue;
        snprintf(at[k], sizeof at[k], "%s:%u", p[i].addr, (unsigned)(p[i].port ? p[i].port : COOP_PORT_SESSION));
        names[k] = p[i].name, addrs[k] = at[k], k++;
    }
    StartRecord r;
    if (!start_record_load(START_RECORD_FILE, &r)) memset(&r, 0, sizeof r);
    if (r.mode != START_JOIN) r.partner[0] = 0;
    snprintf(r.addr, sizeof r.addr, "%.*s", (int)strcspn(g_join, ":"), g_join);
    int w = start_host_pick(&r, names, addrs, k);
    if (w < 0) return false;
    char now[80];
    snprintf(now, sizeof now, strchr(g_join, ':') ? "%s" : "%s:%d", g_join, COOP_PORT_SESSION);
    if (!strcmp(now, addrs[w])) return false;   // (it is where we ask already)
    snprintf(g_join, sizeof g_join, "%s", addrs[w]);
    LOG("[coop] found %s's game at %s\n", names[w], g_join);
    return true;
}

static void *coop_thread(void *arg) {
    (void)arg;
    CoopNetCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    {   // the player's own name (start screen: required); the partner and the host's per-player records know this player by it
        const char *pn = coop_world_player_name();
        coop_name_clean(pn && *pn ? pn : (g_role == SSHD_ROLE_ZELDA ? "Zelda" : "Link"), cfg.name);
    }
    cfg.device_id = coop_world_device_id();  // (stable per install: the host's presence id, and so the guests' folder names, stay the same from run to run)
#if defined(SKY_XR)
    snprintf(cfg.model, sizeof cfg.model, "Quest");
#elif defined(__ANDROID__)
    snprintf(cfg.model, sizeof cfg.model, "Phone");
#else
    snprintf(cfg.model, sizeof cfg.model, "PC");
#endif
    cfg.role = g_role == SSHD_ROLE_ZELDA ? COOP_ROLE_ZELDA : COOP_ROLE_LINK;
    cfg.game_build = 0;  // (the generated-code ids differ between Windows and Android builds; the wire is the same)
    // A host shows up in the join list of other devices (LAN presence, sshd/coop/coop_net.h; flags HOSTING / FULL come from the transport). LARECOMP_COOP_PRESENCE=0 keeps
    // it off (two instances on one PC). A guest never announces itself: it joins by address.
    bool presence = g_host && !(getenv("LARECOMP_COOP_PRESENCE") && *getenv("LARECOMP_COOP_PRESENCE") == '0');
    cfg.no_broadcast = !presence;
    if (g_bind[0]) {
        unsigned a, b, c, d;
        if (sscanf(g_bind, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) cfg.bind_ip = (a << 24) | (b << 16) | (c << 8) | d;
    }
    cfg.hooks.log = netlog;
    cfg.hooks.on_pose = on_pose;
    CoopNet *n = coop_net_create(&cfg);
    if (!n) { LOG("[coop] cannot start the transport\n"); atomic_store(&g_enabled, false); return NULL; }
    CoopSessionHooks hk;
    memset(&hk, 0, sizeof hk);
    hk.on_notice = on_notice;
    hk.on_partner_world = on_partner_world;
    hk.on_connected = on_connected;
    hk.on_event = on_event;
    CoopSession *ses = coop_session_create(n, &hk);
    coop_world_game_start(g_host, cfg.name, g_role == SSHD_ROLE_ZELDA);
    bool ok;
    if (g_host) {
        CoopHostCfg h;
        memset(&h, 0, sizeof h);
        snprintf(h.code, sizeof h.code, "%s", g_code);
        snprintf(h.room_name, sizeof h.room_name, "%s", cfg.name);
        // (tests: LARECOMP_COOP_PORT = another session port, so that a two-instance run and the network tests, which use 47800, can run side by side; the guest
        // joins "address:port")
        const char *port = getenv("LARECOMP_COOP_PORT");
        if (port && atoi(port) >= 1024 && atoi(port) < 65536) h.port = atoi(port);
        ok = coop_net_host(n, &h);
        LOG("[coop] hosting as %s on UDP %d%s\n", cfg.name, h.port ? h.port : COOP_PORT_SESSION, ok ? "" : " FAILED");
        if (ok && presence) {
            CoopPresenceInfo me;
            memset(&me, 0, sizeof me);
            me.device_id = cfg.device_id, me.role = cfg.role, me.in_world = true, me.usually_host = true;
            snprintf(me.name, sizeof me.name, "%s", cfg.name), snprintf(me.model, sizeof me.model, "%s", cfg.model);
            coop_net_presence_set(n, &me);
            LOG("[coop] LAN presence on (UDP %d): %s is listed as a game to join\n", COOP_PORT_PRESENCE, cfg.name);
        }
    } else {
        ok = coop_net_join(n, g_join, g_code);
        LOG("[coop] joining %s as %s%s\n", g_join, cfg.name, ok ? "" : " FAILED");
    }
    if (!ok) LOG("[coop] %s\n", coop_net_error(n));
    pthread_mutex_lock(&g_net_lock);
    g_net = n;
    pthread_mutex_unlock(&g_net_lock);
    uint64_t next_log = 0, next_join = 0, next_tick = 0, lonely = now_ms();
    const bool may_find = !g_host && !(getenv("LARECOMP_COOP_PRESENCE") && *getenv("LARECOMP_COOP_PRESENCE") == '0');
    char partner_noted[COOP_NAME_LEN] = "";
    while (!atomic_load(&g_stop)) {
        poll_partner(n);
        {
            uint8_t ab[COOP_STATE_MAX];
            int al = 0;
            while (coop_net_next_aux(n, ab, sizeof ab, &al)) coop_enemy_rx_aux(ab, al);  // (the aux channel: enemy snapshots)
        }
        if (now_ms() >= next_tick) { next_tick = now_ms() + 50; coop_session_tick(ses); coop_world_game_tick(n); }
        if (atomic_exchange(&g_world_dirty, false)) {
            SshdWorldId w;
            pthread_mutex_lock(&g_world_lock);
            w = g_world;
            pthread_mutex_unlock(&g_world_lock);
            uint8_t b[SSHD_WORLD_SIZE];
            sshd_world_encode(&w, b);
            coop_session_set_world(ses, b, sizeof b);
            LOG("[coop] I am in %.8s room %d layer %d\n", w.stage, w.room, w.layer);
        }
        uint64_t t = now_ms();
        if (!g_host && t >= next_join) {  // a guest that has not been welcomed yet asks again every 3 s
            next_join = t + 3000;
            CoopNetInfo info;
            coop_net_info(n, &info);
            if (info.state == COOP_S_CONNECTED) lonely = t;
            bool moved = may_find && find_host(n, t - lonely > 4000);
            if (moved || info.state == COOP_S_OFF || info.state == COOP_S_REFUSED) coop_net_join(n, g_join, g_code);
        }
        if (t >= next_log) {
            next_log = t + 1000;
            log_partner(n);
            CoopNetInfo info;   // the start menu's "Continue" says with whom (sshd/stream/start_record.h)
            coop_net_info(n, &info);
            if (info.partner_name[0] && strncmp(partner_noted, info.partner_name, sizeof partner_noted)) {
                snprintf(partner_noted, sizeof partner_noted, "%s", info.partner_name);
                StartRecord r;
                if (start_record_load(START_RECORD_FILE, &r) && r.mode >= START_HOST) {
                    snprintf(r.partner, sizeof r.partner, "%s", partner_noted);
                    start_record_save(START_RECORD_FILE, &r);
                }
            }
        }
        plat_sleep_until_ns(plat_now_ns() + 10000000ull);
    }
    pthread_mutex_lock(&g_net_lock);  // (waits for a frame that is inside its send; after this nobody can reach the net any more)
    g_net = NULL;
    pthread_mutex_unlock(&g_net_lock);
    coop_world_game_stop();
    coop_session_destroy(ses);
    coop_net_destroy(n);
    { extern bool saves_backup_make(const char *reason, bool lock); saves_backup_make("session-leave", true); }  // (the saves as they are when the session ends; sshd/stream/saves_backup.h)
    return NULL;
}

static unsigned hexenv(const char *name, unsigned def) {
    const char *e = getenv(name);
    return e && *e ? (unsigned)strtoul(e, NULL, 16) : def;
}

static void init(void) {
    g_inited = true;
    g_probe = getenv("LARECOMP_COOP_PROBE") != NULL && *getenv("LARECOMP_COOP_PROBE") == '1';
    g_enabled = g_settings.coop_enable;
    g_host = g_settings.coop_host;
    g_role = g_settings.coop_role ? SSHD_ROLE_ZELDA : SSHD_ROLE_LINK;
    snprintf(g_join, sizeof g_join, "%s", g_settings.coop_join);
    snprintf(g_code, sizeof g_code, "%s", g_settings.coop_code);
    const char *e = getenv("LARECOMP_COOP");
    if (e && *e) {
        g_enabled = true;
        if (!strcmp(e, "host")) g_host = true;
        else if (!strncmp(e, "join:", 5)) g_host = false, snprintf(g_join, sizeof g_join, "%s", e + 5);
        else g_enabled = false, LOG("[coop] LARECOMP_COOP=%s: expected host or join:<ip>\n", e);
    }
    if ((e = getenv("LARECOMP_COOP_ROLE")) && *e) g_role = !strcmp(e, "zelda") ? SSHD_ROLE_ZELDA : SSHD_ROLE_LINK;
    {   // (tests: LARECOMP_COOP_LOOK=zelda|link appears as the other character than the seat)
        const char *lk = getenv("LARECOMP_COOP_LOOK");
        atomic_store(&g_look, lk && *lk ? (!strcmp(lk, "zelda") ? SSHD_ROLE_ZELDA : SSHD_ROLE_LINK) : g_role);  // (the start screen sets LARECOMP_COOP_ROLE from the player's choice; the in-game menu changes it live)
    }
    if ((e = getenv("LARECOMP_COOP_CODE"))) snprintf(g_code, sizeof g_code, "%s", e);
    if ((e = getenv("LARECOMP_COOP_BIND"))) snprintf(g_bind, sizeof g_bind, "%s", e);
    if (g_enabled && !g_host && !g_join[0]) { LOG("[coop] enabled as a guest but no address (coop_join / LARECOMP_COOP=join:<ip>)\n"); g_enabled = false; }
    g_pos_off = hexenv("LARECOMP_COOP_POS_OFF", g_pos_off);
    g_yaw_off = hexenv("LARECOMP_COOP_YAW_OFF", g_pos_off ? g_pos_off - 6 : 0);
    g_stage_off = hexenv("LARECOMP_COOP_STAGE_OFF", g_stage_off);
    if (g_enabled) {
        LOG("[coop] on: %s as %s%s%s (position +%#x, facing +%#x, stage main+%#x)\n", g_host ? "host" : "guest", g_role == SSHD_ROLE_ZELDA ? "Zelda" : "Link",
            g_host ? "" : ", partner ", g_host ? "" : g_join, g_pos_off, g_yaw_off, g_stage_off);
        if (pthread_create(&g_thread, NULL, coop_thread, NULL)) LOG("[coop] cannot start the co-op thread\n"), g_enabled = false;
        else g_thread_up = true, atexit(coop_sshd_shutdown);
    }
    if (g_probe) LOG("[coop-probe] on\n");
}

// Stops the co-op thread and frees the session. Safe to call from any thread, more than once; the frame hook is a no-op afterwards (it cannot restart).
void coop_sshd_shutdown(void) {
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once);
    atomic_store(&g_enabled, false);
    atomic_store(&g_down, true);
    if (g_thread_up) {
        atomic_store(&g_stop, true);
        pthread_join(g_thread, NULL);  // the thread unpublishes g_net under g_net_lock, then destroys the session and the net
        g_thread_up = false;
        LOG("[coop] stopped\n");
    }
    pthread_mutex_unlock(&once);
}

bool coop_sshd_enabled(void) { return atomic_load(&g_enabled); }
bool coop_sshd_partner_up(void) {
    bool up = false;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) { CoopNetInfo info; coop_net_info(g_net, &info); up = info.state == COOP_S_CONNECTED || info.partner_up; }
    pthread_mutex_unlock(&g_net_lock);
    return up;
}
// The guest's join-time save copy: this process is a co-op guest (settings or LARECOMP_COOP=join:...) and LARECOMP_COOP_WORLD names the host's wiiking2.sav.
// Called by the save mount (runtime/services/fs.c) before the game reads its saves, so the check does not depend on the session thread having started.
bool coop_sshd_world_copy_source(char *path, size_t cap) {
    const char *w = getenv("LARECOMP_COOP_WORLD"), *c = getenv("LARECOMP_COOP");
    if (!w || !*w) return false;
    if (getenv("LARECOMP_COOP_FETCHED")) return false;  // the start screen's fetch (coop_world.c) already laid the host's world and my record into my save folder
    bool guest = c && *c ? !strncmp(c, "join:", 5) : (g_settings.coop_enable && !g_settings.coop_host);
    if (!guest) return false;
    snprintf(path, cap, "%s", w);
    return true;
}
bool coop_sshd_ready(void) { return *(volatile bool *)&g_inited; }
// The pose replay (coop_pose_net.c): one POSE message to the partner (render thread); false when not connected.
bool coop_sshd_send_pose(const void *data, int len) {
    bool ok = false;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) ok = coop_net_send_pose(g_net, data, len);
    pthread_mutex_unlock(&g_net_lock);
    return ok;
}
bool coop_sshd_net_info(CoopNetInfo *out) {
    bool ok = false;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) coop_net_info(g_net, out), ok = true;
    pthread_mutex_unlock(&g_net_lock);
    return ok;
}
bool coop_sshd_send_event(uint16_t type, const void *data, int len) {
    bool ok = false;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) ok = coop_net_send_event(g_net, type, data, len);
    pthread_mutex_unlock(&g_net_lock);
    return ok;
}

// Any thread: an unreliable aux datagram (enemy snapshots) to the partner; false when not connected.
bool coop_sshd_send_aux(const void *data, int len) {
    bool ok = false;
    pthread_mutex_lock(&g_net_lock);
    if (g_net) ok = coop_net_send_aux(g_net, data, len);
    pthread_mutex_unlock(&g_net_lock);
    return ok;
}
bool coop_sshd_is_host(void) { return g_host; }

static void log_stage_change(uint64_t frame, const char *st, int rm, int ly) {
    static char prev[SSHD_STAGE_LEN];
    static int prev_room = -99;
    if (prev[0] || prev_room != -99)
        LOG("[coop] STAGE CHANGE at frame %llu: %.8s room %d  ->  %.8s room %d layer %d\n", (unsigned long long)frame, prev[0] ? prev : "?", prev_room, st, rm, ly);
    else
        LOG("[coop] stage first seen at frame %llu: %.8s room %d layer %d\n", (unsigned long long)frame, st, rm, ly);
    memcpy(prev, st, SSHD_STAGE_LEN);
    prev_room = rm;
}

void coop_sshd_frame(uint64_t frame) {
    if (atomic_load(&g_down)) return;
    if (!g_inited) init();
    if (g_is_skyward_100) coop_pose_net_frame(frame);  // (the pose replay: world, send, statistics; its own rate; also for its loopback test without co-op)
    static int want_watch = -1;
    if (want_watch < 0) want_watch = getenv("LARECOMP_COOP_STAGE_WATCH") != NULL && *getenv("LARECOMP_COOP_STAGE_WATCH") == '1';
    if (!atomic_load(&g_enabled) && !g_probe && !want_watch) return;
    if (!g_is_skyward_100) return;
    uint64_t p;
    if (!player_ptr(&p)) return;
    if (g_probe) probe(frame, p);
    static int watch = -1;
    if (watch < 0) watch = getenv("LARECOMP_COOP_STAGE_WATCH") != NULL && *getenv("LARECOMP_COOP_STAGE_WATCH") == '1';
    if (watch) stage_watch(frame);
    if (!atomic_load(&g_enabled)) return;

    static uint64_t last_send_ms, last_pos_ms, stage_try_ms, last_head_ms;
    static float last_pos[3];
    static float vel[3];
    static char stage[SSHD_STAGE_LEN];
    static int8_t room = -1, layer = -1;
    uint64_t t = now_ms();
    if (t - last_send_ms < 33) return;  // ~30 Hz
    if (!g_stage_off && t - stage_try_ms > 5000) {  // (until STAGE_OFF is known: the first stage-shaped string)
        stage_try_ms = t;
        uint32_t c[2];
        if (find_stage(c, 2) > 0) { g_stage_off = c[0]; LOG("[coop] stage name found at main+%#x\n", g_stage_off); }
    }
    char st[SSHD_STAGE_LEN];
    int8_t rm, ly;
    if (read_stage(st, &rm, &ly) && (memcmp(st, stage, sizeof st) || rm != room || ly != layer)) {
        log_stage_change(frame, st, rm, ly);
        memcpy(stage, st, sizeof stage);
        room = rm, layer = ly;
        pthread_mutex_lock(&g_world_lock);
        memcpy(g_world.stage, stage, sizeof stage);
        g_world.room = room, g_world.layer = layer;
        pthread_mutex_unlock(&g_world_lock);
        atomic_store(&g_world_dirty, true);
    }
    SshdPlayerState s;
    memset(&s, 0, sizeof s);
    s.frame = (uint32_t)frame;
    memcpy(s.stage, stage, sizeof stage);
    s.room = (int8_t)*(volatile uint8_t *)(uintptr_t)(p + 0x17c);   // (Link's own room: SpawnInfo's only changes with a stage load, coop_avatar.c)
    s.layer = layer;
    bool have_pos = false;
    if (g_pos_off) {
        for (int i = 0; i < 3; i++) s.pos[i] = rdf(p + g_pos_off + 4 * i);
        for (int i = 0; i < 3; i++) if (!isfinite(s.pos[i]) || fabsf(s.pos[i]) > 1e7f) return;  // (not a position: LARECOMP_COOP_POS_OFF is wrong)
        have_pos = true;
        int16_t a = *(volatile int16_t *)(uintptr_t)(p + g_yaw_off);
        s.angle_y = a;
        s.yaw = sshd_angle_to_rad(a);
        float dt = last_pos_ms ? (float)(t - last_pos_ms) / 1000.0f : 0;
        if (dt > 0 && dt < 0.5f) {
            float d2 = 0;
            for (int i = 0; i < 3; i++) d2 += (s.pos[i] - last_pos[i]) * (s.pos[i] - last_pos[i]);
            // (a jump of 500+ units in one send interval is a warp, not speed; Loftwing dives are ~15,000 units/s = 500 per 33 ms: the bound is the same
            // number, and what gets through is clamped to the wire's SSHD_VEL_MAX so the decoder always agrees)
            for (int i = 0; i < 3; i++) vel[i] = d2 < 250000.0f ? sshd_vel_clamp((s.pos[i] - last_pos[i]) / dt) : 0;
        }
        memcpy(last_pos, s.pos, sizeof last_pos);
        last_pos_ms = t;
        memcpy(s.vel, vel, sizeof vel);
        if (t - last_head_ms >= 1000 && hypotf(vel[0], vel[2]) > 100.0f) {  // (calibrates the radar: forward must be (sin yaw, cos yaw))
            last_head_ms = t;
            LOG("[coop] heading check f%llu: moving along atan2(vx,vz)=%.2f rad, facing yaw %.2f rad (%d), speed %.0f, pos %.0f %.0f %.0f\n", (unsigned long long)frame, atan2f(vel[0], vel[2]),
                s.yaw, a, hypotf(vel[0], vel[2]), s.pos[0], s.pos[1], s.pos[2]);
        }
    }
    uint16_t cap = *(volatile uint16_t *)(uintptr_t)SAVE_HEALTH, hp = *(volatile uint16_t *)(uintptr_t)(SAVE_HEALTH + 4);
    if (cap >= 12 && cap <= 80 && cap % 4 == 0 && hp <= cap) s.health = hp, s.max_health = cap;
    pthread_mutex_lock(&g_view_lock);  // my own pose for the radar
    g_view.have_self = have_pos;
    memcpy(g_view.self_pos, s.pos, sizeof s.pos);
    g_view.self_yaw = s.yaw;
    memcpy(g_view.self_stage, s.stage, sizeof g_view.self_stage);
    g_view.self_room = s.room, g_view.self_layer = s.layer;
    pthread_mutex_unlock(&g_view_lock);
    pthread_mutex_lock(&g_net_lock);
    CoopNet *n = g_net;
    if (n) {
        CoopNetInfo info;
        coop_net_info(n, &info);
        (void)info;
        s.role = (uint8_t)atomic_load(&g_look);  // how this player appears (the in-game menu can change it; the session's handshake role is only the seat)
        uint8_t buf[SSHD_WIRE_SIZE];
        sshd_wire_encode(&s, buf);
        last_send_ms = t;
        coop_net_send_state(n, buf, sizeof buf);
    }
    pthread_mutex_unlock(&g_net_lock);
}

void coop_sshd_set_look(int look) {
    look = look == SSHD_ROLE_ZELDA ? SSHD_ROLE_ZELDA : SSHD_ROLE_LINK;
    if (atomic_exchange(&g_look, look) != look) LOG("[coop] now appearing as %s\n", look == SSHD_ROLE_ZELDA ? "Zelda" : "Link");
}

// Back to the title (runtime/main.c reboots the game in-process): end this session, so the next PLAY / MULTIPLAYER
// choice (its LARECOMP_COOP* switches) starts a fresh one. (Before: init ran once per process, so a second multiplayer
// choice after "Title screen" was ignored.)
RT_ON_RESET(coop_sshd_reset) {
    coop_sshd_shutdown();
    atomic_store(&g_stop, false);
    atomic_store(&g_down, false);
    g_inited = false;
    memset(&g_view, 0, sizeof g_view);
    atomic_store(&g_partner_look, -1);   // (the next session's partner may look different)
}
