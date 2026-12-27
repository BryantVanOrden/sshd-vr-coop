// treadmill_link: runs on the PC the KAT receivers are plugged into and sends each headset its own player's walking (sshd/kat/kat_link.h). The game runs on the headsets; nothing is
// streamed. Start it, leave the window open. A treadmill is only held while a headset uses it, so a game on this PC can have it otherwise.
//   treadmill_link [--port <n>] [--seconds <n>] [--verbose]
// Tests without hardware: KAT_LINK_SERIALS=<serial>,<serial> with SSHD_KAT_SIM_P1 / _P2 (reader 0 only lists).
#include <SDL3/SDL.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../kat/kat_link.h"
#include "../../stream/net_shim.h"
#ifdef _WIN32
#include <mmsystem.h>   // timeBeginPeriod
#endif

static volatile sig_atomic_t g_stop;
static void on_stop(int s) { (void)s; g_stop = 1; }
static bool g_verbose;
static void say(const char *l) {
    time_t t = time(NULL);
    char b[16];
    strftime(b, sizeof b, "%H:%M:%S", localtime(&t));
    printf("%s  %s\n", b, l), fflush(stdout);
}
static void kat_say(const char *l) { if (g_verbose) say(l); }

typedef struct { KatReader *r; char serial[16]; KatState ks; uint64_t tick; float peak; } Mill;
static Mill g_m[KL_DEVS];
static uint64_t g_tick;
static void read_mill(void *u, const char *serial, bool take, KatState *ks, char *other, int on) {
    (void)u;
    Mill *m = NULL;
    for (int i = 0; i < KL_DEVS && !m; i++) if (g_m[i].r && !strcmp(g_m[i].serial, serial)) m = &g_m[i];
    for (int i = 0; i < KL_DEVS && !m; i++) if (!g_m[i].r) {
        m = &g_m[i];
        snprintf(m->serial, sizeof m->serial, "%s", serial);
        m->r = kat_reader_open(serial, "a headset", 1.0f);
        if (!m->r) return;
        const KatCalib *k = kat_calib(serial);
        if (k) kat_reader_set_player(m->r, k->player);
    }
    if (!m) return;
    if (take) kat_reader_take(m->r);
    if (m->tick != g_tick) m->tick = g_tick, kat_reader_poll(m->r, &m->ks, true);
    *ks = m->ks;
    char sn[16];
    kat_reader_using(m->r, sn, sizeof sn, other, on);
}

int main(int argc, char **argv) {
    int port = KL_PORT, seconds = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verbose")) g_verbose = true;
        else { printf("treadmill_link [--port <n>] [--seconds <n>] [--verbose]\n"); return 2; }
    }
    signal(SIGINT, on_stop), signal(SIGTERM, on_stop);
    kat_set_logger(kat_say);
    KlServer *s = kl_server_open((uint16_t)port, say);
    if (!s) { printf("UDP port %d is in use: treadmill_link is running already.\n", port); return 1; }
    say("Treadmills for the headsets. Leave this window open while you play.");
    KatReader *lister = kat_reader_open("list", "treadmill_link", 1.0f);   // (a serial nothing has: it lists the treadmills and takes none)
    const char *fake = getenv("KAT_LINK_SERIALS");
    char sn[8][16], nm[8][64], was[8][16];
    int nd = 0, nwas = -1;
    uint64_t t0 = ns_now_ms(), idle_since = t0, stat = t0;
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    for (uint64_t next = t0; !g_stop && (!seconds || ns_now_ms() - t0 < (uint64_t)seconds * 1000); next += 16) {
        uint64_t now = ns_now_ms();
        if (next + 200 < now) next = now;   // (the PC stood still: no burst to catch up)
        if (next > now) ns_sleep_ms((int)(next - now)), now = ns_now_ms();
        g_tick++;
        KatState l;
        kat_reader_poll(lister, &l, false);
        if (fake) {
            nd = 0;
            for (const char *p = fake; *p && nd < KL_DEVS; nd++) { size_t k = strcspn(p, ","); snprintf(sn[nd], 16, "%.*s", (int)(k < 15 ? k : 15), p); p += k + (p[k] == ','); }
        } else nd = kat_devices(nm, sn, KL_DEVS);
        if (!nd && nwas < 0 && now - t0 < 4000) ;   // (the first look at the USB ports takes a moment)
        else if (nd != nwas || memcmp(sn, was, (size_t)nd * 16)) {
            if (!nd) say("no treadmill receiver is plugged in");
            for (int i = 0; i < nd; i++) { char b[80]; const KatCalib *k = kat_calib(sn[i]); snprintf(b, sizeof b, "treadmill %s%s", sn[i], !k ? "" : k->player == 1 ? " (player 1's)" : " (player 2's)"); say(b); }
            nwas = nd, memcpy(was, sn, sizeof was);
        }
        const int n = kl_server_step(s, now, nd, (const char (*)[16])sn, read_mill, NULL);
        if (n) idle_since = now;
        else if (now - idle_since > 5000)   // nobody plays: let go of them
            for (int i = 0; i < KL_DEVS; i++) if (g_m[i].r) kat_reader_close(g_m[i].r), memset(&g_m[i], 0, sizeof g_m[i]);
        for (int i = 0; i < KL_DEVS; i++) if (g_m[i].r && SDL_fabsf(g_m[i].ks.speed) > SDL_fabsf(g_m[i].peak)) g_m[i].peak = g_m[i].ks.speed;
        if (now - stat >= 10000) {
            stat = now;
            for (int i = 0; i < KL_DEVS; i++) if (g_m[i].r) {
                char b[120];
                snprintf(b, sizeof b, "%s: %s, fastest %.1f in the last 10 s", g_m[i].serial, !g_m[i].ks.connected ? "not connected" : g_m[i].ks.idle ? "nobody on it" : "awake", g_m[i].peak);
                say(b), g_m[i].peak = 0;
            }
        }
    }
    for (int i = 0; i < KL_DEVS; i++) if (g_m[i].r) kat_reader_close(g_m[i].r);
    kat_reader_close(lister);
    kl_server_close(s);
    say("stopped");
    return 0;
}
