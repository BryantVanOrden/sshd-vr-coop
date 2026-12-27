/* Host <-> client over real UDP on 127.0.0.1 with SSHD's ports (presence 47820, session 47821), no game, no video: discovery, HELLO/ACK, the save
 * upload (SSHD layout: save_N/wiiking2.sav, skip.dat), a game-code mismatch refused, and the "a peer of the sister Breath of the Wild project is refused" checks (a datagram with its magic,
 * an OFFER and a HELLO, is dropped: no list entry, no session, no answer). Needs only ports 47820-47839. Usage: test_compute <scratch dir> */
#include "save_fixture.h"
#include "../stream/compute_client.h"
#include "../stream/compute_host.h"
#include "../stream/net_shim.h"
#include "../stream/save_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int ev_start, ev_ready, ev_refused;
static void host_event(void *ctx, int ev, const char *text) {
    (void)ctx; (void)text;
    if (ev == CH_EV_SESSION_START) ev_start++;
    else if (ev == CH_EV_READY) ev_ready++;
    else if (ev == CH_EV_REFUSED) ev_refused++;
}
static void client_event(void *ctx, int ev, const char *text) { (void)ctx; (void)ev; (void)text; }

static void put(const char *path, const char *text) {
    char d[600];
    snprintf(d, sizeof d, "%s", path);
    char *s = strrchr(d, '/');
    if (s) { *s = 0; savefs_mkdirs(d); }
    FILE *f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static int slurp(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    return (int)n;
}

static ComputeClient *mk_client(const char *root, const char *name, uint64_t id, uint64_t game_id) {
    ComputeClientCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "%s", name);
    c.id = id;
    c.game_version = 100;
    c.game_id = game_id;
    c.display_hz = 72; c.eye_w = 1632; c.eye_h = 1632;
    snprintf(c.model, sizeof c.model, "Quest 3");
    snprintf(c.save_dir, sizeof c.save_dir, "%s/%s/save", root, name);
    snprintf(c.backup_dir, sizeof c.backup_dir, "%s/%s/backup", root, name);
    snprintf(c.stage_dir, sizeof c.stage_dir, "%s/%s/stage", root, name);
    c.merge = 1;
    c.on_event = client_event;
    return compute_client_start(&c);
}
static int wait_list(ComputeClient *c, const char *name, ComputeInfo *out, int ms) {
    for (int t = 0; t < ms; t += 50) {
        ComputeInfo l[8];
        int n = compute_client_list(c, l, 8);
        for (int i = 0; i < n; i++) if (!strcmp(l[i].name, name)) { *out = l[i]; return n; }
        ns_sleep_ms(50);
    }
    return 0;
}
static int wait_status(ComputeClient *c, int want, int ms) {
    ComputeStatus st;
    for (int t = 0; t < ms; t += 50) {
        compute_client_status(c, &st);
        if (st.status == want) return 1;
        ns_sleep_ms(50);
    }
    return 0;
}
/* a packet of the sister project: built with SSHD's packer, then the magic bytes are made its 'BVST' */
static int botw_pkt(uint8_t *buf, size_t cap, int hello) {
    StreamHdr h; memset(&h, 0, sizeof h);
    int n;
    if (hello) { StreamHello m; memset(&m, 0, sizeof m); m.role = STREAM_ROLE_HEADSET; m.codecs = STREAM_CODEC_H265; m.device_id = 777; snprintf(m.name, sizeof m.name, "BotW headset"); m.display_hz = 72; m.eye_w = m.eye_h = 1632; m.nonce = 5; m.proto = STREAM_COMPUTE_PROTO; n = stream_pack_hello(buf, cap, &h, &m); }
    else { StreamOffer o; memset(&o, 0, sizeof o); o.device_id = 888; snprintf(o.name, sizeof o.name, "BotW PC"); o.kind = STREAM_KIND_WINDOWS; o.proto = STREAM_COMPUTE_PROTO; o.port = 47601; o.codecs = STREAM_CODEC_H265; n = stream_pack_offer(buf, cap, &h, &o); }
    if (n > 4) memcpy(buf, "BVST", 4);
    return n;
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] : "compute_scratch";
    ns_init();
    CHECK(STREAM_DEFAULT_PORT == 47820 && STREAM_COMPUTE_PORT == 47821);

    ComputeHostCfg hc;
    memset(&hc, 0, sizeof hc);
    snprintf(hc.name, sizeof hc.name, "TestPC");
    snprintf(hc.model, sizeof hc.model, "PC");
    hc.kind = STREAM_KIND_WINDOWS; hc.compute_id = 4242; snprintf(hc.app_version, sizeof hc.app_version, "test");
    hc.game_version = 100; hc.game_id = 0x1111222233334444ull;
    hc.codecs = STREAM_CODEC_H265; hc.hw_encode = 1; hc.max_eye_w = hc.max_eye_h = 1632; hc.max_fps = 72;
    snprintf(hc.base_dir, sizeof hc.base_dir, "%s/host", root);
    hc.presence_port = STREAM_DEFAULT_PORT; hc.port = STREAM_COMPUTE_PORT; hc.targets = "127.0.0.1"; hc.merge = 1;
    hc.on_event = host_event;
    ComputeHost *host = compute_host_start(&hc);
    CHECK(host != NULL);
    if (!host) { printf("host did not start (ports 47820/47821 busy?)\n"); return 2; }
    ComputeHostInfo hi;
    compute_host_info(host, &hi);
    CHECK(hi.port == STREAM_COMPUTE_PORT);

    /* 1. a client whose game code differs is shown as incompatible and cannot connect */
    ComputeClient *b = mk_client(root, "WrongGame", 301, 0x9999000000000001ull);
    CHECK(b != NULL);
    ComputeInfo ci;
    CHECK(wait_list(b, "TestPC", &ci, 6000) > 0);
    CHECK(ci.compat == COMPUTE_COMPAT_GAME_CODE);
    CHECK(ci.compat_msg[0] != 0);
    compute_client_connect(b, 4242);
    ns_sleep_ms(800);
    ComputeStatus st;
    compute_client_status(b, &st);
    CHECK(st.status != CC_CONNECTED && st.status != CC_SYNCING);
    compute_client_stop(b);
    CHECK(ev_start == 0 && ev_refused >= 1);   /* the host refused it with a message */

    /* 2. the right client: the sister project's packets first (must change nothing), then the real thing */
    put("compute_scratch_dummy", "");   /* (harmless; keeps put() linked on every compiler) */
    remove("compute_scratch_dummy");
    char p[900];
    snprintf(p, sizeof p, "%s/Head/save/save_1/wiiking2.sav", root);
    FxSlot fxs[4] = {{0}, {0}, {0}, {1, 77, 1800000077, 4, 0x44}};
    uint8_t *want_sav = fx_make(43, fxs, 0);   /* a wiiking2.sav of the real layout (the merge refuses anything else) */
    put(p, "");   /* creates the folders */
    fx_write(p, want_sav, SSHD_SAVE_SIZE);
    snprintf(p, sizeof p, "%s/Head/save/save_1/skip.dat", root);
    put(p, "skip");
    ComputeClient *a = mk_client(root, "Head", 100, 0x1111222233334444ull);
    CHECK(a != NULL);
    CHECK(wait_list(a, "TestPC", &ci, 6000) > 0);
    CHECK(ci.compat == COMPUTE_COMPAT_OK);

    ns_sock raw = ns_udp(47835, 0);
    CHECK(raw != NS_INVALID);
    uint8_t pk[400];
    int n = botw_pkt(pk, sizeof pk, 0);
    CHECK(n > 0);
    StreamHdr uh; const uint8_t *pl; size_t pn;
    CHECK(stream_hdr_unpack(pk, (size_t)n, &uh, &pl, &pn) == STREAM_E_MAGIC);   /* the parser itself refuses its magic */
    struct sockaddr_in to = ns_addr(0x7f000001u, STREAM_DEFAULT_PORT);
    ns_send(raw, pk, n, &to);                                                    /* a sister-project OFFER on SSHD's presence port */
    n = botw_pkt(pk, sizeof pk, 1);
    to = ns_addr(0x7f000001u, STREAM_COMPUTE_PORT);
    ns_send(raw, pk, n, &to);                                                    /* a sister-project HELLO on SSHD's compute port */
    uint8_t rb[1500]; struct sockaddr_in from;
    CHECK(ns_wait(raw, 700) == 0 || ns_recv(raw, rb, sizeof rb, &from) <= 0);    /* no answer of any kind */
    ComputeInfo l[8];
    int nl = compute_client_list(a, l, 8);
    /* "BotW PC" (the sister project's) never shows up; TestPC does. (Not nl == 1: a real SSHD host streaming on the LAN at the same time - a
       second test run - is listed too, and that is correct.) */
    { int test_pc = 0, botw = 0;
      for (int i = 0; i < nl; i++) { if (!strcmp(l[i].name, "TestPC")) test_pc = 1; if (strstr(l[i].name, "BotW")) botw = 1; }
      CHECK(test_pc && !botw); }
    compute_host_info(host, &hi);
    CHECK(!hi.session_active && hi.state == STREAM_CSTATE_FREE);
    CHECK(ev_start == 0 && ev_ready == 0);

    CHECK(compute_client_connect(a, 4242) == 0);
    CHECK(wait_status(a, CC_CONNECTED, 15000));
    compute_host_info(host, &hi);
    CHECK(hi.session_active);
    CHECK(ev_start == 1);
    /* the save arrived in the compute's working copy, in SSHD's layout */
    for (int t = 0; t < 5000 && !ev_ready; t += 50) ns_sleep_ms(50);
    CHECK(ev_ready >= 1);
    char got[64];
    compute_host_info(host, &hi);
    snprintf(p, sizeof p, "%s/save_1/wiiking2.sav", hi.workdir);
    {
        uint8_t *gb = (uint8_t *)malloc(SSHD_SAVE_SIZE + 1);
        FILE *gf = fopen(p, "rb");
        size_t gn = gf ? fread(gb, 1, SSHD_SAVE_SIZE + 1, gf) : 0;
        if (gf) fclose(gf);
        CHECK(gn == SSHD_SAVE_SIZE && !memcmp(gb, want_sav, SSHD_SAVE_SIZE));
        free(gb);
    }
    snprintf(p, sizeof p, "%s/save_1/skip.dat", hi.workdir);
    CHECK(slurp(p, got, sizeof got) > 0 && !strcmp(got, "skip"));

    /* 3. while it is in use, the compute says busy and the sister project's HELLO still changes nothing */
    int refused0 = ev_refused;
    n = botw_pkt(pk, sizeof pk, 1);
    ns_send(raw, pk, n, &to);
    ns_sleep_ms(400);
    CHECK(ev_start == 1 && ev_refused == refused0);   /* dropped before it is even a HELLO: not a refusal, not a busy answer */

    compute_client_disconnect(a);
    CHECK(wait_status(a, CC_IDLE, 10000));
    compute_client_stop(a);
    ns_close(raw);
    compute_host_stop(host);
    printf("test_compute: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
