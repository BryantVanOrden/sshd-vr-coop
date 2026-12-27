// Multiplayer from the start screen (runtime/ui/launcher.mm draws the page; this file is the logic):
//   * the player's name (required before playing; co-op keeps each player's own items under it),
//   * "Host a game": this run hosts a co-op room, announced on the Wi-Fi (LAN presence, sshd/coop/coop_net.c),
//   * the games on the network: this page listens for presence while it is open and lists the rooms being hosted,
//   * "Join": the host's world is fetched first (runtime/coop/coop_world.h), then the game boots as a guest in its own
//     save folder for that host's world, appearing as the Link or Zelda the player chose.
// Everything here sets environment switches for THIS run only (LARECOMP_COOP / LARECOMP_COOP_ROLE / LARECOMP_SAVE_DIR
// and the world-copy switches); single-player PLAY clears them again. Nothing about a session is written to the ini
// except the player's name and look (settings player_name / player_look).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#include "multiplayer.h"

extern "C" {
#include "../rt.h"
#include "../settings.h"
#include "../coop/coop_world.h"
#include "../../sshd/coop/coop_net.h"
}

namespace {

CoopNet *g_lobby;                       // listening for hosted games while the Multiplayer page is open
std::vector<std::string> g_env_set;     // the switches set for this run (so exactly those are removed again)
char g_join_addr[80], g_join_dir[1024];
int g_join_look;

void set_env(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");   // (an empty value removes it)
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

void set_run_env(const char *k, const char *v) {
    set_env(k, v);
    for (const std::string &s : g_env_set) if (s == k) return;
    g_env_set.push_back(k);
}

// Android: the Wi-Fi hands broadcasts to an app only while it holds the multicast lock (MainActivity.setMulticastLock); without it the list of games stays empty.
void multicast_lock(bool on) {
#if defined(__ANDROID__)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return;
    jclass cl = env->GetObjectClass(act);
    jmethodID mid = env->GetStaticMethodID(cl, "setMulticastLock", "(Z)V");
    if (mid) env->CallStaticVoidMethod(cl, mid, (jboolean)on);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cl);
    env->DeleteLocalRef(act);
#else
    (void)on;
#endif
}

extern "C" void mp_multicast_lock(bool on) { multicast_lock(on); }   // (a joined game that looks for its host: runtime/coop/coop_sshd.c)

const char *device_model() {
#if defined(SKY_XR)
    return "Quest";
#elif defined(__ANDROID__)
    return "Phone";
#else
    return "PC";
#endif
}

}  // namespace

extern "C" {

bool mp_name_ok(const char *name) {
    if (!name) return false;
    size_t n = strlen(name);
    if (n == 0 || n >= sizeof g_settings.player_name) return false;
    bool visible = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || c == '=' || c == '\\' || c == '/') return false;  // (the ini's key = value, and folder names)
        if (c != ' ') visible = true;
    }
    return visible;
}

void mp_name_set(const char *name) {
    char t[sizeof g_settings.player_name];
    snprintf(t, sizeof t, "%s", name ? name : "");
    char *a = t;                                          // trim spaces at both ends
    while (*a == ' ') a++;
    size_t n = strlen(a);
    while (n && a[n - 1] == ' ') a[--n] = 0;
    if (!mp_name_ok(a)) return;
    snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", a);
    settings_save();
}

void mp_lobby_open(void) {
    if (g_lobby) return;
    multicast_lock(true);
    CoopNetCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.name, sizeof cfg.name, "%s", g_settings.player_name[0] ? g_settings.player_name : "Player");
    snprintf(cfg.model, sizeof cfg.model, "%s", device_model());
    cfg.role = g_settings.player_look ? COOP_ROLE_ZELDA : COOP_ROLE_LINK;
    cfg.device_id = coop_world_device_id();  // (stable per install: hosts are told apart by it, and a guest finds its folder for a host's world)
    cfg.no_broadcast = false;
    g_lobby = coop_net_create(&cfg);
    if (!g_lobby) { LOG("[mp] cannot listen for games on the network\n"); return; }
    CoopPresenceInfo me;
    memset(&me, 0, sizeof me);
    snprintf(me.name, sizeof me.name, "%s", cfg.name);
    snprintf(me.model, sizeof me.model, "%s", cfg.model);
    me.role = cfg.role;
    coop_net_presence_set(g_lobby, &me);
    LOG("[mp] looking for games on the network as %s\n", cfg.name);
}

void mp_lobby_close(void) {
    if (!g_lobby) return;
    coop_net_destroy(g_lobby);   // (frees the presence port before the game's own co-op uses it)
    g_lobby = NULL;
    multicast_lock(false);
}

int mp_lobby_games(MpGame *out, int max) {
    if (getenv("LARECOMP_MP_DEMO") && max >= 2) {  // (test / screenshots: two games on the network, one full)
        memset(out, 0, 2 * sizeof *out);
        snprintf(out[0].host_name, sizeof out[0].host_name, "Alex"), snprintf(out[0].model, sizeof out[0].model, "PC");
        snprintf(out[0].addr, sizeof out[0].addr, "192.168.1.112:47800"), out[0].device_id = 0x1234, out[0].host_look = 0;
        snprintf(out[1].host_name, sizeof out[1].host_name, "Phone"), snprintf(out[1].model, sizeof out[1].model, "Phone");
        snprintf(out[1].addr, sizeof out[1].addr, "192.168.1.128:47800"), out[1].device_id = 0x5678, out[1].host_look = 1, out[1].full = true;
        return 2;
    }
    if (!g_lobby) return 0;
    CoopPeer p[16];
    int n = coop_net_peers(g_lobby, p, 16), k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (!(p[i].flags & COOP_PRES_HOSTING)) continue;
        if (p[i].version != COOP_PROTOCOL) continue;       // (another version: can't join it; the list would only confuse)
        MpGame *g = &out[k++];
        memset(g, 0, sizeof *g);
        g->device_id = p[i].device_id;
        snprintf(g->host_name, sizeof g->host_name, "%s", p[i].name);
        snprintf(g->model, sizeof g->model, "%s", p[i].model);
        snprintf(g->addr, sizeof g->addr, "%s:%u", p[i].addr, (unsigned)(p[i].port ? p[i].port : COOP_PORT_SESSION));
        g->host_look = p[i].role == COOP_ROLE_ZELDA ? 1 : 0;
        g->full = (p[i].flags & COOP_PRES_FULL) != 0;
    }
    return k;
}

void mp_clear_run_env(void) {
    for (const std::string &k : g_env_set) set_env(k.c_str(), NULL);
    g_env_set.clear();
}

void mp_run_env(const char *name, const char *value) { set_run_env(name, value); }

void mp_join_own(const char *addr, int look) {
    mp_lobby_close();
    mp_clear_run_env();
    g_settings.player_look = look ? 1 : 0;
    settings_save();
    char join[96];
    snprintf(join, sizeof join, "join:%s", addr);
    set_run_env("LARECOMP_COOP", join);
    set_run_env("LARECOMP_COOP_ROLE", look ? "zelda" : "link");
    LOG("[mp] joining %s on my own save, as %s\n", addr, look ? "Zelda" : "Link");
}

void mp_start_host(int look) {
    mp_lobby_close();
    mp_clear_run_env();
    g_settings.player_look = look ? 1 : 0;
    settings_save();
    set_run_env("LARECOMP_COOP", "host");
    set_run_env("LARECOMP_COOP_ROLE", look ? "zelda" : "link");
    LOG("[mp] hosting as %s, appearing as %s\n", g_settings.player_name, look ? "Zelda" : "Link");
}

bool mp_join_begin(const char *addr, const char *host_name, uint64_t host_id, int look) {
    mp_lobby_close();
    mp_clear_run_env();
    g_settings.player_look = look ? 1 : 0;
    settings_save();
    snprintf(g_join_addr, sizeof g_join_addr, "%s", addr);
    g_join_look = look ? 1 : 0;
    coop_world_guest_dir(host_name && *host_name ? host_name : addr, host_id, g_join_dir, sizeof g_join_dir);
    LOG("[mp] joining %s (%s) as %s, appearing as %s; world folder %s\n", host_name ? host_name : "?", addr, g_settings.player_name,
        look ? "Zelda" : "Link", g_join_dir);
    const char *name = g_settings.player_name[0] ? g_settings.player_name : look ? "Zelda" : "Link";
    return coop_world_fetch_start(addr, name, g_join_look, g_join_dir);
}

int mp_join_poll(float *progress, char *msg, size_t cap) {
    CoopFetchView v;
    memset(&v, 0, sizeof v);
    coop_world_fetch_poll(&v);
    if (progress) *progress = v.progress;
    if (msg) snprintf(msg, cap, "%s", v.msg);
    return v.state;
}

void mp_join_cancel(void) { coop_world_fetch_cancel(); }

void mp_join_finish(void) {
    char join[96];
    snprintf(join, sizeof join, "join:%s", g_join_addr);
    set_run_env("LARECOMP_COOP", join);
    set_run_env("LARECOMP_COOP_ROLE", g_join_look ? "zelda" : "link");
    set_run_env("LARECOMP_SAVE_DIR", g_join_dir);       // the guest plays in its own folder for this host's world
    for (const char *const *e = coop_world_guest_env(); e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq) continue;
        std::string k(*e, (size_t)(eq - *e));
        set_run_env(k.c_str(), eq + 1);
    }
}

}  // extern "C"
