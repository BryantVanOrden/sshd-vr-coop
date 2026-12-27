// Co-op world transfer and per-player records, runtime side (sshd/coop/sshd_world_net.[ch] is the protocol, sshd/coop/sshd_world_xfer.[ch] the formats; design:
// sshd/docs/coop-world-save.md).
//   * GUEST before the game: coop_world_fetch_start() runs its own short-lived CoopNet on a thread, joins the host, receives the host's wiiking2.sav and this
//     player's record (stored by the host under the player's NAME), writes <save_dir>/save_0/wiiking2.sav = the host's world with this player's items / chests /
//     pouch / hearts laid back over it (host record, or this folder's previous save when that is newer, else fresh = the host's file), then leaves the room.
//   * IN GAME: coop_sshd.c's co-op thread feeds the events 96..111 and a tick to the endpoint made here. The HOST answers world / record requests and stores
//     each guest's record by name in <save dir>/coop_players/. The GUEST uploads its record (built from its own save file on disk) after connecting, whenever
//     its game saves, when the host says it saved, and every 30 s if it changed. fs.c reports every write of wiiking2.sav (coop_world_save_written).
#include "coop_world.h"
#include "coop_sshd.h"
#include "coop_flags.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define MKD(p) _mkdir(p)
#else
#include <unistd.h>
#define MKD(p) mkdir((p), 0755)
#endif

#include "../paths.h"
#include "../platform.h"
#include "../rt.h"
#include "../settings.h"
#include "../../sshd/coop/coop_net.h"
#include "../../sshd/coop/sshd_world_net.h"
#include "../../sshd/stream/sshd_save.h"

extern const char *g_save_dir;   // runtime/services/fs.c

static uint32_t ms32(void) { return (uint32_t)(coop_net_now_ns() / 1000000ull); }
static void mkdirs(const char *path) {
    char t[1024];
    snprintf(t, sizeof t, "%s", path);
    for (char *q = t + 1; *q; q++)
        if (*q == '/' || *q == '\\') { char c = *q; *q = 0; MKD(t); *q = c; }
    MKD(t);
}

// ------------------------------------------------------------------ identity
static uint64_t mix64(uint64_t z) {
    z += 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
uint64_t coop_world_device_id(void) {
    static uint64_t id;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!id) {
        char p[1100];
        snprintf(p, sizeof p, "%s/coop_device_id", rt_data_root());
        FILE *f = fopen(p, "rb");
        unsigned long long v = 0;
        if (f) { if (fscanf(f, "%llx", &v) != 1) v = 0; fclose(f); }
        if (!v) {
            v = mix64(coop_net_now_ns() ^ mix64((uint64_t)time(NULL)) ^ mix64((uint64_t)(uintptr_t)&v)) | 1ull;
            if ((f = fopen(p, "wb"))) { fprintf(f, "%016llx\n", v); fclose(f); }
        }
        id = v;
    }
    pthread_mutex_unlock(&lock);
    return id;
}
const char *coop_world_player_name(void) {
    const char *e = getenv("LARECOMP_COOP_NAME");
    if (e && *e) return e;
    return g_settings.player_name;
}

// ------------------------------------------------------------------ paths and env for the guest's run
void coop_world_guest_dir(const char *host_name, uint64_t id, char *out, size_t cap) {
    char base[1024];
    snprintf(base, sizeof base, "%s/coop", rt_data_root());
    mkdirs(base);
    char safe[32] = {0};
    for (int i = 0; host_name && host_name[i] && i < 23; i++) {
        unsigned char c = (unsigned char)host_name[i];
        safe[i] = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ? (char)c : '_';
    }
    snprintf(out, cap, "%s/%s-%016llx", base, safe[0] ? safe : "host", (unsigned long long)id);
    mkdirs(out);
}

// ------------------------------------------------------------------ the fetch (guest, before the game)
static struct {
    pthread_t th;
    bool running, joinable;
    atomic_bool cancel;
    CoopFetchView v;             // under lock
    char addr[96], name[COOP_NAME_LEN], dir[700];
    int role;
    char env[5][800];            // the env strings after DONE
    const char *envp[6];
    bool env_ready;
} F;
static pthread_mutex_t F_lock = PTHREAD_MUTEX_INITIALIZER;

static void fv(int state, float progress, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void fv(int state, float progress, const char *fmt, ...) {
    va_list ap;
    pthread_mutex_lock(&F_lock);
    F.v.state = state;
    F.v.progress = progress;
    va_start(ap, fmt);
    vsnprintf(F.v.msg, sizeof F.v.msg, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&F_lock);
}
static bool f_send(void *u, uint16_t type, const void *d, int len) { return coop_net_send_event((CoopNet *)u, type, d, len); }
static void f_log(void *u, const char *line) { (void)u; LOG("[coop-world] %s\n", line); }
static void n_log(void *u, const char *line) { (void)u; LOG("[coop-world-net] %s\n", line); }

static const char *refuse_text(int r) {
    switch (r) {
    case COOP_REFUSE_GAME: return "That is not a Skyward Sword co-op game.";
    case COOP_REFUSE_VERSION: return "The host runs another co-op version: update one of the two games.";
    case COOP_REFUSE_BUILD: return "The host runs another build of the game.";
    case COOP_REFUSE_FULL: return "The host already has a partner.";
    case COOP_REFUSE_ROLE_TAKEN: return "That character is already taken in this game.";
    default: return "The host did not let you in.";
    }
}

static void *fetch_thread(void *arg) {
    (void)arg;
    CoopNetCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.name, sizeof cfg.name, "%s", F.name);
    snprintf(cfg.model, sizeof cfg.model, "PC");
    cfg.device_id = coop_world_device_id();
    cfg.role = COOP_ROLE_ANY;   // (only here to read the world: any seat the host has free; the game's own join asks for the real one)
    cfg.no_broadcast = true;
    if (getenv("LARECOMP_COOP_BIND")) {
        unsigned a, b, c, d;
        if (sscanf(getenv("LARECOMP_COOP_BIND"), "%u.%u.%u.%u", &a, &b, &c, &d) == 4) cfg.bind_ip = (a << 24) | (b << 16) | (c << 8) | d;
    }
    cfg.hooks.log = n_log;
    CoopNet *n = coop_net_create(&cfg);
    if (!n) { fv(COOP_FETCH_FAILED, 0, "Could not open the network."); goto out; }
    fv(COOP_FETCH_CONNECTING, 0, "Connecting to %s...", F.addr);
    if (!coop_net_join(n, F.addr, g_settings.coop_code)) { fv(COOP_FETCH_FAILED, 0, "Could not reach %s: %s", F.addr, coop_net_error(n)); coop_net_destroy(n); goto out; }
    SshdWorldCfg wc;
    memset(&wc, 0, sizeof wc);
    wc.host = false, wc.role = F.role, wc.send = f_send, wc.user = n, wc.log = f_log;
    snprintf(wc.name, sizeof wc.name, "%s", F.name), snprintf(wc.save_root, sizeof wc.save_root, "%s", F.dir);
    SshdWorld *w = sshd_world_create(&wc);
    uint32_t t0 = ms32(), last_progress_ms = t0;
    float last_prog = -1;
    bool begun = false;
    int result = 0;   // 1 done, -1 failed
    while (!atomic_load(&F.cancel) && !result) {
        CoopNotice nt;
        while (coop_net_next_notice(n, &nt)) {
            if (nt.kind == COOP_N_REFUSED) { fv(COOP_FETCH_FAILED, 0, "%s", refuse_text(nt.arg)); result = -1; }
            else if (nt.kind == COOP_N_HOST_LOST) fv(COOP_FETCH_CONNECTING, last_prog > 0 ? last_prog : 0, "Lost the host for a moment, waiting for it...");
            else if (nt.kind == COOP_N_STOPPED) { fv(COOP_FETCH_FAILED, 0, "The host closed the game."); result = -1; }
        }
        if (result) break;
        CoopNetInfo info;
        coop_net_info(n, &info);
        bool up = info.state == COOP_S_CONNECTED;
        if (up && !begun) { begun = true; sshd_world_fetch_begin(w, ms32()); fv(COOP_FETCH_RECEIVING, 0, "Asking %s for the world...", info.partner_name[0] ? info.partner_name : "the host"); }
        uint16_t type;
        uint8_t data[COOP_EVENT_DATA];
        int len;
        while (coop_net_next_event(n, &type, data, &len)) sshd_world_on_event(w, type, data, len, ms32());
        sshd_world_tick(w, ms32(), up);
        if (begun) {
            float prog = 0;
            int st = sshd_world_fetch_state(w, &prog);
            uint32_t now = ms32();
            if (prog != last_prog) last_prog = prog, last_progress_ms = now;
            if (st == SSHD_FETCH_RECEIVING) fv(COOP_FETCH_RECEIVING, prog, "Receiving the world from %s... %d%%", info.partner_name, (int)(prog * 100));
            if (st == SSHD_FETCH_DONE) result = 1;
            else if (now - last_progress_ms > 25000) { fv(COOP_FETCH_FAILED, prog, "The host stopped answering. Is its game running?"); result = -1; }
        } else if (ms32() - t0 > 20000) { fv(COOP_FETCH_FAILED, 0, "Could not reach %s (no answer in 20 s). Same Wi-Fi? Is the host's game running?", F.addr); result = -1; }
        plat_sleep_until_ns(plat_now_ns() + 10000000ull);
    }
    if (result == 1) {
        uint8_t *world = NULL, *rec = NULL;
        int wn = 0, rn = 0;
        sshd_world_fetch_result(w, &world, &wn, &rec, &rn);
        char why[200];
        int src = 0;
        if (!world) fv(COOP_FETCH_DONE, 1, "The host has not saved a game yet: you start in your own save for this game.");
        else if (sshd_world_compose_save(F.dir, F.name, F.role, world, wn, rec, rn, &src, why, sizeof why)) fv(COOP_FETCH_FAILED, 1, "Could not prepare your save: %s", why);
        else {
            snprintf(F.env[0], sizeof F.env[0], "LARECOMP_COOP=join:%s", F.addr);
            snprintf(F.env[1], sizeof F.env[1], "LARECOMP_COOP_ROLE=%s", F.role ? "zelda" : "link");
            snprintf(F.env[2], sizeof F.env[2], "LARECOMP_SAVE_DIR=%s", F.dir);
            snprintf(F.env[3], sizeof F.env[3], "LARECOMP_COOP_NAME=%s", F.name);
            snprintf(F.env[4], sizeof F.env[4], "LARECOMP_COOP_FETCHED=1");
            for (int i = 0; i < 5; i++) F.envp[i] = F.env[i];
            F.envp[5] = NULL;
            F.env_ready = true;
            LOG("[coop-world] fetch: wrote %s/save_0/wiiking2.sav (%d bytes; host record %s): %s\n", F.dir, wn, rn > 0 ? "yes" : "no", why);
            fv(COOP_FETCH_DONE, 1, "Got the host's world: %s.", why);
        }
        free(world), free(rec);
    }
    sshd_world_destroy(w);
    coop_net_leave(n);   // (BYE: the host frees the seat for the game's own join)
    plat_sleep_until_ns(plat_now_ns() + 150000000ull);
    coop_net_destroy(n);
out:
    if (atomic_load(&F.cancel)) fv(COOP_FETCH_IDLE, 0, "");
    return NULL;
}

void coop_world_fetch_cancel(void) {
    pthread_mutex_lock(&F_lock);
    bool j = F.joinable;
    F.joinable = false;
    pthread_mutex_unlock(&F_lock);
    if (j) { atomic_store(&F.cancel, true); pthread_join(F.th, NULL); }
    pthread_mutex_lock(&F_lock);
    memset(&F.v, 0, sizeof F.v);
    F.env_ready = false;
    pthread_mutex_unlock(&F_lock);
}

bool coop_world_fetch_start(const char *host_addr, const char *player_name, int role, const char *save_dir) {
    coop_world_fetch_cancel();
    if (!host_addr || !*host_addr || !player_name || !*player_name || !save_dir || !*save_dir) return false;
    atomic_store(&F.cancel, false);
    snprintf(F.addr, sizeof F.addr, "%s", host_addr);
    coop_name_clean(player_name, F.name);
    snprintf(F.dir, sizeof F.dir, "%s", save_dir);
    F.role = role ? 1 : 0;
    mkdirs(F.dir);
    fv(COOP_FETCH_CONNECTING, 0, "Connecting to %s...", F.addr);
    if (pthread_create(&F.th, NULL, fetch_thread, NULL)) { fv(COOP_FETCH_FAILED, 0, "Could not start the transfer."); return false; }
    pthread_mutex_lock(&F_lock);
    F.joinable = true;
    pthread_mutex_unlock(&F_lock);
    return true;
}
void coop_world_fetch_poll(CoopFetchView *out) {
    pthread_mutex_lock(&F_lock);
    *out = F.v;
    pthread_mutex_unlock(&F_lock);
}
const char *const *coop_world_guest_env(void) {
    static const char *const none[] = {NULL};
    pthread_mutex_lock(&F_lock);
    bool ok = F.env_ready && F.v.state == COOP_FETCH_DONE;
    pthread_mutex_unlock(&F_lock);
    return ok ? F.envp : none;
}

bool coop_world_fetch_if_requested(const char *save_dir) {
    const char *f = getenv("LARECOMP_COOP_FETCH"), *c = getenv("LARECOMP_COOP");
    if (!f || *f != '1' || !c || strncmp(c, "join:", 5) || getenv("LARECOMP_COOP_FETCHED")) return false;
    const char *role = getenv("LARECOMP_COOP_ROLE");
    int r = role && !strcmp(role, "zelda");
    const char *name = coop_world_player_name();
    if (!name || !*name) name = r ? "Zelda" : "Link";
    LOG("[coop-world] fetching the host's world from %s as \"%s\" into %s\n", c + 5, name, save_dir);
    if (!coop_world_fetch_start(c + 5, name, r, save_dir)) { LOG("[coop-world] fetch could not start\n"); return false; }
    CoopFetchView v;
    char last[160] = "";
    for (int i = 0; i < 1200; i++) {
        plat_sleep_until_ns(plat_now_ns() + 50000000ull);
        coop_world_fetch_poll(&v);
        if (strcmp(v.msg, last)) { snprintf(last, sizeof last, "%s", v.msg); LOG("[coop-world] fetch: %s\n", v.msg); }
        if (v.state == COOP_FETCH_DONE || v.state == COOP_FETCH_FAILED) break;
    }
    bool ok = v.state == COOP_FETCH_DONE && coop_world_guest_env()[0];
    if (!ok) LOG("[coop-world] fetch did not complete: booting on this folder's own save\n");
    coop_world_fetch_cancel();
    if (ok) putenv("LARECOMP_COOP_FETCHED=1");
    return ok;
}

// ------------------------------------------------------------------ in game
static SshdWorld *g_w;
static bool g_host;
static _Atomic uint64_t g_save_write_ns;   // the last write of wiiking2.sav (0 = none pending)
static char g_peer[COOP_NAME_LEN];

static void save_root(char *out, size_t cap) {
    const char *e = getenv("LARECOMP_SAVE_DIR");
    snprintf(out, cap, "%s", e && *e ? e : g_save_dir);
}
static bool g_send(void *u, uint16_t type, const void *d, int len) { (void)u; return coop_sshd_send_event(type, d, len); }

// ---- "Join <partner> here"
static struct {
    pthread_mutex_t lock;
    int state;
    bool want_begin, want_end;
    uint64_t t0_ms, last_progress_ms;
    float prog;
    uint8_t *world, *rec;
    int wn, rn;
    char msg[160], name[SSHD_REC_NAME];
    int role;
} J = {.lock = PTHREAD_MUTEX_INITIALIZER};
// The opening of a new game: said once to the one who waits and once to the one they wait for.
#define TXT_HELD "You join by yourself when your partner's opening is over."
static bool g_held, g_holding, g_note_held, g_note_holding;
static void j_set(int state, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void j_set(int state, const char *fmt, ...) {   // (J.lock held)
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(J.msg, sizeof J.msg, fmt, ap);
    va_end(ap);
    if (J.state != state) LOG("[coop-join] %s\n", J.msg);
    J.state = state;
}
static void j_drop(void) { free(J.world), free(J.rec); J.world = J.rec = NULL, J.wn = J.rn = 0; }
bool coop_world_join_request(void) {
    bool ok = false;
    pthread_mutex_lock(&J.lock);
    if (g_w && (J.state == COOP_JOIN_IDLE || J.state == COOP_JOIN_FAILED) && coop_sshd_partner_up()) {
        j_drop();
        J.want_begin = true, J.want_end = false, J.prog = 0;
        j_set(COOP_JOIN_ASKING, "Asking your partner for their world...");
        ok = true;
    }
    pthread_mutex_unlock(&J.lock);
    return ok;
}
int coop_world_join_state(char *msg, size_t cap) {
    pthread_mutex_lock(&J.lock);
    int s = J.state;
    if (msg && cap) snprintf(msg, cap, "%s", J.msg);
    pthread_mutex_unlock(&J.lock);
    return s;
}
void coop_world_join_cancel(void) {
    pthread_mutex_lock(&J.lock);
    if (J.state != COOP_JOIN_IDLE && J.state != COOP_JOIN_REBOOTING) { j_drop(); J.want_begin = false, J.want_end = true, g_note_held = false; j_set(COOP_JOIN_IDLE, "Cancelled."); }
    pthread_mutex_unlock(&J.lock);
}
// Join sets two switches for the boot it asks for; they must not outlive the session (the next start would load that file by itself and skip fetching the host's world).
static bool g_join_env;
void coop_world_forget_join(void) {
    if (!g_join_env) return;
    g_join_env = false;
    unsetenv("LARECOMP_AUTOLOAD");
    unsetenv("LARECOMP_COOP_FETCHED");
}

// The state being played, for a partner who joins: the game thread fills it (coop_flags.c, at a calm moment), the co-op thread sends it.
static struct { atomic_bool wanted, opening; bool have; int slot; uint8_t data[SSHD_SAVE_SLOT_DATA]; } L;
bool coop_world_live_wanted(void) { return atomic_load(&L.wanted); }
void coop_world_live_opening(bool opening) { atomic_store(&L.opening, opening); }
void coop_world_offer_live(const uint8_t *data, int slot) {
    pthread_mutex_lock(&J.lock);
    if (atomic_load(&L.wanted)) memcpy(L.data, data, sizeof L.data), L.slot = slot, L.have = true, atomic_store(&L.wanted, false);
    pthread_mutex_unlock(&J.lock);
}
static void live_tick(void) {   // the co-op thread
    pthread_mutex_lock(&J.lock);
    sshd_world_set_opening(g_w, atomic_load(&L.opening));
    if (L.have) L.have = false, sshd_world_offer_live(g_w, L.data, L.slot, (uint64_t)time(NULL), ms32());
    atomic_store(&L.wanted, sshd_world_live_wanted(g_w));
    bool h = sshd_world_holding(g_w);
    if (h && !g_holding) g_note_holding = true, LOG("[coop-world] my partner is waiting for my opening to end\n");
    g_holding = h;
    pthread_mutex_unlock(&J.lock);
}
// "You got their last save, not where they are now": said once, after the reload that brought it.
static bool g_was_save;
bool coop_world_take_note(char *msg, size_t cap) {
    pthread_mutex_lock(&J.lock);
    if (g_note_held || g_note_holding) {
        snprintf(msg, cap, "%s", g_note_held ? TXT_HELD : "Your partner is waiting and joins after the opening.");
        if (g_note_held) g_note_held = false; else g_note_holding = false;
        pthread_mutex_unlock(&J.lock);
        return true;
    }
    bool r = g_was_save && J.state == COOP_JOIN_IDLE;
    if (r) g_was_save = false, snprintf(msg, cap, "This is your partner's LAST SAVE: their game could not give where they are now.");
    pthread_mutex_unlock(&J.lock);
    return r;
}

static void join_tick(bool up) {   // the co-op thread (it owns g_w)
    pthread_mutex_lock(&J.lock);
    uint64_t now = coop_net_now_ns() / 1000000ull;
    if (J.want_end) { J.want_end = false; sshd_world_fetch_end(g_w); }
    if (J.want_begin) { J.want_begin = false; sshd_world_fetch_begin(g_w, ms32()); J.t0_ms = J.last_progress_ms = now; g_held = false; }
    if (J.state == COOP_JOIN_ASKING || J.state == COOP_JOIN_RECEIVING) {
        float prog = 0;
        int st = sshd_world_fetch_state(g_w, &prog);
        if (prog != J.prog) J.prog = prog, J.last_progress_ms = now;
        bool held = sshd_world_fetch_held(g_w, ms32());   // no time limit while the partner is in the opening
        if (held) {
            J.last_progress_ms = now;
            if (!g_held) g_held = g_note_held = true, LOG("[coop-join] %s\n", TXT_HELD);
            j_set(COOP_JOIN_ASKING, "%s", TXT_HELD);
        }
        if (st == SSHD_FETCH_RECEIVING && !held) j_set(COOP_JOIN_RECEIVING, "Receiving your partner's world...");
        if (st == SSHD_FETCH_DONE) {
            sshd_world_fetch_result(g_w, &J.world, &J.wn, &J.rec, &J.rn);
            sshd_world_fetch_end(g_w);
            if (!J.world) { j_drop(); j_set(COOP_JOIN_FAILED, "Your partner has to save once first. Your game is unchanged."); }
            else {
                g_was_save = sshd_world_fetch_was_save(g_w);
                j_set(COOP_JOIN_READY, g_was_save ? "Got your partner's LAST SAVE (their game is busy): joining in a moment..." : "Got your partner's world: joining in a moment (30 s at most)...");
            }
        } else if (!up || now - J.last_progress_ms > 25000 + SSHD_LIVE_WAIT_MS) {
            sshd_world_fetch_end(g_w);
            j_drop();
            j_set(COOP_JOIN_FAILED, up ? "Your partner's game did not answer." : "Your partner is not connected.");
        }
    }
    pthread_mutex_unlock(&J.lock);
}
bool coop_world_join_commit(int my_step) {
    bool asked = false;
    pthread_mutex_lock(&J.lock);
    if (J.state == COOP_JOIN_READY && J.world) {
        int slot = -1, their = -1, src = 0;
        char why[200], root[512];
        save_root(root, sizeof root);
        if (sshd_world_join_plan(J.world, J.wn, my_step, &slot, &their, why, sizeof why)) j_set(COOP_JOIN_FAILED, "Not joined: %.120s.", why);
        else if (sshd_world_compose_save(root, J.name, J.role, J.world, J.wn, J.rec, J.rn, &src, why, sizeof why)) j_set(COOP_JOIN_FAILED, "Could not prepare your save: %.100s", why);
        else {
            char v[4];
            snprintf(v, sizeof v, "%d", slot);
            setenv("LARECOMP_AUTOLOAD", v, 1);         // (runtime/hle/autoload.c reads it at every boot: the title and the file select answer themselves)
            setenv("LARECOMP_COOP_FETCHED", "1", 1);   // (the world is in the file: no boot-time fetch, no old overlay)
            coop_flags_adv_carry(root);
            {   // what is in the file that gets booted (hearts in quarters, rupees): a tester sees whose things these are
                const uint8_t *f = J.world + SSHD_SAVE_HDR + (size_t)slot * SSHD_SAVE_SLOT_STRIDE;
                LOG("[coop-join] booted file %d holds %u heart quarters and %u rupees\n", slot, f[0x5302] | f[0x5303] << 8, f[0xa5e] | f[0xa5f] << 8);
            }
            g_join_env = true;
            LOG("[coop-join] wrote %s/save_0/wiiking2.sav: the partner's world (story step %d: %s) with my own part (%s); the old file is wiiking2.sav.before-fetch; booting file %d\n", root, their,
                sshd_story_step_name(their), why, slot);
            j_set(COOP_JOIN_REBOOTING, "Joining your partner...");
            rt_request_reboot(RT_REBOOT_GAME);
            asked = true;
        }
        j_drop();
    }
    pthread_mutex_unlock(&J.lock);
    return asked;
}

void coop_world_game_start(bool host, const char *my_name, int look) {
    pthread_mutex_lock(&J.lock);
    snprintf(J.name, sizeof J.name, "%s", my_name), J.role = look ? 1 : 0;
    if (J.state == COOP_JOIN_REBOOTING) J.state = COOP_JOIN_IDLE, J.msg[0] = 0;   // (the boot after a join)
    pthread_mutex_unlock(&J.lock);
    if (g_w) return;
    SshdWorldCfg c;
    memset(&c, 0, sizeof c);
    c.host = host, c.role = look ? 1 : 0, c.send = g_send, c.log = f_log, c.live_state = true;
    snprintf(c.name, sizeof c.name, "%s", my_name);
    save_root(c.save_root, sizeof c.save_root);
    g_host = host;
    g_w = sshd_world_create(&c);
    LOG("[coop-world] %s endpoint ready, save folder %s, player \"%s\"\n", host ? "host" : "guest", c.save_root, my_name);
}
void coop_world_game_event(uint16_t type, const uint8_t *data, int len) {
    if (g_w && type >= SSHD_EV_WORLD_REQ && type < SSHD_EV_WORLD_REQ + 16) sshd_world_on_event(g_w, type, data, len, ms32());
}
void coop_world_game_tick(struct CoopNet *n) {
    if (!g_w) return;
    CoopNetInfo info;
    coop_net_info(n, &info);
    bool up = g_host ? info.partner_up : info.state == COOP_S_CONNECTED;
    if (up && strncmp(g_peer, info.partner_name, sizeof g_peer)) { snprintf(g_peer, sizeof g_peer, "%s", info.partner_name); sshd_world_set_peer(g_w, g_peer); }
    live_tick();
    join_tick(up);
    sshd_world_set_keep(g_w, up ? coop_flags_shared_mark() : 0);   // (their last save is kept here too: playing alone goes on from it)
    sshd_world_tick(g_w, ms32(), up);
    uint64_t w = atomic_load(&g_save_write_ns);
    if (w && coop_net_now_ns() - w > 2000000000ull && atomic_compare_exchange_strong(&g_save_write_ns, &w, 0)) {
        LOG("[coop-world] my game saved: telling the partner%s\n", g_host ? "" : ", uploading my record");
        sshd_world_local_saved(g_w, ms32());
    }
}
void coop_world_game_stop(void) {
    sshd_world_destroy(g_w);
    g_w = NULL;
}
void coop_world_save_written(void) { atomic_store(&g_save_write_ns, coop_net_now_ns() | 1); }
