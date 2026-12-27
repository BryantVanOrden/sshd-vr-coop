/* The headset's save between TWO PROCESSES, as between a headset and a computer: "host" is the computer (it saves when told through a file), "head" the
 * headset with its own game saving while apart, and a relay in it that cuts the link in the middle of a save transfer, each way. All the while both save
 * files are read over and over: at no moment is one of them half written. Dummy saves only (save_fixture.h).
 * Usage: test_savesync_2proc host <scratch dir>   and, at the same time,   test_savesync_2proc head <scratch dir>   (UDP 47826-47829 on 127.0.0.1) */
#include "save_fixture.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../stream/compute_client.h"
#include "../stream/compute_host.h"
#include "../stream/net_shim.h"
#include "../stream/save_sync.h"
#include "../stream/stream_proto.h"

#define RELAY_PORT 47826
#define HOST_PORT 47827
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fflush(stdout); } } while (0)
static const char *ROOT;
static char path_buf[8][900];
static const char *at(const char *name) { static int k; char *p = path_buf[k = (k + 1) % 8]; snprintf(p, 900, "%s/%s", ROOT, name); return p; }
static void put(const char *name, const char *text) {   /* whole or not at all, for the other process */
    char tmp[920], dst[900];
    snprintf(dst, sizeof dst, "%s", at(name));
    snprintf(tmp, sizeof tmp, "%s.new", dst);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    remove(dst);
    rename(tmp, dst);
}
static int get(const char *name, char *out, size_t cap) {
    FILE *f = fopen(at(name), "rb");
    if (!f) return 0;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    return n > 0;
}

typedef struct { uint64_t secs, saved; unsigned fill; } Game;
static void write_save(const char *dir, Game g) {
    char p[900];
    snprintf(p, sizeof p, "%s/save_0", dir);
    savefs_mkdirs(p);
    FxSlot s[4] = {{0}, {0}, {0}, {1, g.secs, g.saved, 4, (uint8_t)g.fill}};
    uint8_t *f = fx_make(43, s, 0);
    /* the game's own commit is whole or not at all (runtime/services/fs.c): written beside the folder first, then put in place in one step.
     * (Written straight onto the file, the reader below caught this test's own half file under load: 1 of 3582 reads.) */
    char tmp[920];
    snprintf(tmp, sizeof tmp, "%s.writing", dir);
    CHECK(fx_write(tmp, f, SSHD_SAVE_SIZE) == 0);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", dir);
    CHECK(savefs_copy_file(tmp, p) == 0);
    free(f);
}
/* the autosave in dir: 0 read whole and its CRC holds, 1 the file could not be opened, -1 it is there and broken (half written) */
static int read_save(const char *dir, Game *g) {
    char p[900];
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", dir);
    FILE *f = fopen(p, "rb");
    if (!f) return 1;
    uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE);
    size_t n = fread(b, 1, SSHD_SAVE_SIZE, f);
    fclose(f);
    SshdSave s;
    int rc = n != SSHD_SAVE_SIZE || sshd_save_parse(b, n, &s) || !s.slot[3].checksum_ok ? -1 : 0;
    if (!rc && g) g->secs = s.slot[3].play_ticks / SSHD_TICKS_PER_SEC, g->saved = s.slot[3].saved_unix, g->fill = b[SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE + 0x100];
    free(b);
    return rc;
}
static int is_game(const char *dir, Game g) { Game h; return read_save(dir, &h) == 0 && h.secs == g.secs && h.saved == g.saved && h.fill == g.fill; }
static int wait_game(const char *dir, Game g, int ms) {
    for (int t = 0; t < ms; t += 50) { if (is_game(dir, g)) return 1; ns_sleep_ms(50); }
    return 0;
}

/* ================================================================ the computer ================================================= */
static char work[600];
static volatile int merged_changed_n, merged_same_n;
static void host_event(void *ctx, int ev, const char *text) {
    (void)ctx;
    if (ev == CH_EV_READY) { snprintf(work, sizeof work, "%s", text); put("work", text); }
    if (ev == CH_EV_MERGED) { if (!strcmp(text, "changed")) merged_changed_n++; else merged_same_n++; }
}
static int run_host(void) {
    ComputeHostCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "TestPC");
    c.kind = STREAM_KIND_WINDOWS; c.compute_id = 4242; c.game_version = 190; c.codecs = STREAM_CODEC_H265; c.max_fps = 60;
    snprintf(c.base_dir, sizeof c.base_dir, "%s", at("pc"));
    c.presence_port = 47828; c.port = HOST_PORT; c.targets = "127.0.0.1"; c.merge = 1; c.on_event = host_event; c.reserve_ms = 4000;
    ComputeHost *h = compute_host_start(&c);
    if (!h) { printf("host: could not start\n"); return 1; }
    put("host.up", "1");
    for (uint64_t end = ns_now_ms() + 240000; ns_now_ms() < end; ns_sleep_ms(10)) {
        char cmd[200];
        if (!get("cmd", cmd, sizeof cmd)) continue;
        remove(at("cmd"));
        unsigned long long secs, saved;
        unsigned fill;
        if (sscanf(cmd, "save %llu %llu %u", &secs, &saved, &fill) == 3 && work[0]) {   /* the computer's game saves and commits */
            write_save(work, (Game){secs, saved, fill});
            compute_host_save_changed_for(h, strtoull(work + strlen(work) - 16, NULL, 16));
        }
        put("done", cmd);
        if (!strncmp(cmd, "quit", 4)) break;
    }
    compute_host_stop(h);
    return 0;
}

/* ================================================================ the headset ================================================== */
static struct { ns_sock down, up; ns_thread th; volatile int stop, cut, data_left_up, data_left_down, data_up, data_down; struct sockaddr_in client; int have; } R;
/* the link dies after the n-th piece of file data in one direction */
static int cut_here(const uint8_t *b, int n, int from_compute) {
    StreamHdr h;
    const uint8_t *pl;
    size_t pn;
    if (stream_hdr_unpack(b, (size_t)n, &h, &pl, &pn) != STREAM_OK || h.type != STREAM_T_SAVE_DATA) return 0;
    volatile int *left = from_compute ? &R.data_left_down : &R.data_left_up;
    if (from_compute) R.data_down++; else R.data_up++;
    if (*left > 0 && --*left == 0) R.cut = 1;
    return 0;
}
static void *relay(void *p) {
    (void)p;
    uint8_t b[2048];
    struct sockaddr_in from, host = ns_addr(0x7f000001u, HOST_PORT);
    while (!R.stop) {
        int n, busy = 0;
        while ((n = ns_recv(R.down, b, sizeof b, &from)) > 0) { R.client = from; R.have = 1; busy = 1; if (!R.cut && !cut_here(b, n, 0) && !R.cut) ns_send(R.up, b, n, &host); }
        while ((n = ns_recv(R.up, b, sizeof b, &from)) > 0) { busy = 1; if (!R.cut && R.have && !cut_here(b, n, 1) && !R.cut) ns_send(R.down, b, n, &R.client); }
        if (!busy) ns_sleep_ms(1);
    }
    return NULL;
}
static char hs[600], pcwork[600];
static volatile int watch_stop, broken_head, broken_pc, reads;
static void *watch(void *p) {   /* both save files, over and over: never half a file */
    (void)p;
    while (!watch_stop) {
        if (read_save(hs, NULL) < 0) broken_head++;
        if (pcwork[0] && read_save(pcwork, NULL) < 0) broken_pc++;
        reads++;
        ns_sleep_ms(3);
    }
    return NULL;
}
static ComputeClient *start(void) {
    ComputeClientCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "head");
    c.id = 100; c.game_version = 190;
    snprintf(c.save_dir, sizeof c.save_dir, "%s", hs);
    snprintf(c.backup_dir, sizeof c.backup_dir, "%s", at("head/backups"));
    snprintf(c.stage_dir, sizeof c.stage_dir, "%s", at("head/incoming"));
    snprintf(c.state_dir, sizeof c.state_dir, "%s", at("head/state"));
    c.merge = 1; c.presence_port = 47829;
    return compute_client_start(&c);
}
static int status_of(ComputeClient *c) { ComputeStatus st; compute_client_status(c, &st); return st.status; }
static int connect_to(ComputeClient *c) {   /* CC_CONNECTED or CC_NEED_DECISION, 0 neither */
    if (compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) != 0) return 0;
    for (int t = 0; t < 30000; t += 20) {
        int s = status_of(c);
        if (s == CC_CONNECTED || s == CC_NEED_DECISION) return s;
        ns_sleep_ms(20);
    }
    return 0;
}
static int leave(ComputeClient *c) {
    compute_client_disconnect(c);
    for (int t = 0; t < 20000; t += 20) { if (status_of(c) == CC_IDLE) return 1; ns_sleep_ms(20); }
    return 0;
}
static void pc_saves(Game g) {
    char cmd[200], done[200];
    remove(at("done"));
    snprintf(cmd, sizeof cmd, "save %llu %llu %u", (unsigned long long)g.secs, (unsigned long long)g.saved, g.fill);
    put("cmd", cmd);
    for (int t = 0; t < 20000; t += 20) { if (get("done", done, sizeof done)) return; ns_sleep_ms(20); }
    CHECK(!"the computer did not save");
}
static int kept(const char *dir, Game g) {   /* a copy of g is among the backups below dir */
    SaveManifest m;
    savefs_scan(dir, &m);
    int hit = 0;
    for (int i = 0; i < m.n && !hit; i++) {
        char *s = strstr(m.e[i].path, "save_0/wiiking2.sav");
        if (!s) continue;
        char d[1400];
        snprintf(d, sizeof d, "%s/%.*s", dir, (int)(s - m.e[i].path), m.e[i].path);
        hit = is_game(d, g);
    }
    savefs_manifest_free(&m);
    return hit;
}

static int run_head(void) {
    char up[16];
    for (int t = 0; t < 30000 && !get("host.up", up, sizeof up); t += 50) ns_sleep_ms(50);
    R.down = ns_udp(RELAY_PORT, 0); R.up = ns_udp(0, 0);
    CHECK(R.down != NS_INVALID && R.up != NS_INVALID);
    ns_thread_create(&R.th, relay, NULL);
    snprintf(hs, sizeof hs, "%s", at("head/save"));
    char bk[900], arch[900];
    snprintf(bk, sizeof bk, "%s", at("head/backups"));
    snprintf(arch, sizeof arch, "%s", at("pc/archive"));
    Game g1 = {1000, 1800000000, 1}, g2 = {1100, 1800000100, 2};
    write_save(hs, g1);
    ns_thread w;
    ns_thread_create(&w, watch, NULL);
    ComputeClient *c = start();
    CHECK(c != NULL);
    CHECK(connect_to(c) == CC_CONNECTED);
    char wk[600] = "";
    for (int t = 0; t < 20000 && !get("work", wk, sizeof wk); t += 20) ns_sleep_ms(20);
    snprintf(pcwork, sizeof pcwork, "%s", wk);
    CHECK(wait_game(pcwork, g1, 10000));
    CHECK(leave(c));

    printf("A. the headset's own game saved; the computer holds an older one\n");
    write_save(hs, g2);
    CHECK(connect_to(c) == CC_CONNECTED);
    CHECK(wait_game(pcwork, g2, 10000));
    CHECK(is_game(hs, g2));
    CHECK(kept(arch, g1));

    printf("B. the headset's own game saved; the computer holds a newer, further one\n");
    R.cut = 1;
    compute_client_stop(c);
    Game pc3 = {1900, 1800000900, 3}, mine3 = {1200, 1800000950, 4};
    pc_saves(pc3);
    write_save(hs, mine3);
    R.cut = 0;
    c = start();
    int s = connect_to(c);
    CHECK(s == CC_NEED_DECISION);                       /* both played on: asked, */
    ns_sleep_ms(2000);
    CHECK(is_game(hs, mine3) && is_game(pcwork, pc3));  /* and nothing is written before the answer */
    compute_client_resolve(c, 1);
    CHECK(wait_game(hs, pc3, 15000));
    CHECK(kept(bk, mine3));
    CHECK(wait_game(pcwork, pc3, 10000));

    printf("C. the link is cut while the headset's save is on its way to the computer\n");
    CHECK(leave(c));
    Game g5 = {2100, 1800001100, 5};
    write_save(hs, g5);
    R.data_up = 0, R.data_left_up = 30;
    CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
    for (int t = 0; t < 20000 && !R.cut; t += 10) ns_sleep_ms(10);
    CHECK(R.cut && R.data_up >= 30);
    ns_sleep_ms(1500);
    CHECK(is_game(pcwork, pc3));                        /* the computer's copy is the old one, whole */
    CHECK(is_game(hs, g5));
    compute_client_stop(c);
    R.cut = 0;
    c = start();
    CHECK(connect_to(c) == CC_CONNECTED);
    CHECK(wait_game(pcwork, g5, 15000));
    CHECK(is_game(hs, g5));

    printf("D. the link is cut while the computer's save is on its way to the headset\n");
    Game g6 = {2300, 1800001300, 6};
    R.data_down = 0, R.data_left_down = 30;
    pc_saves(g6);
    for (int t = 0; t < 20000 && !R.cut; t += 10) ns_sleep_ms(10);
    CHECK(R.cut && R.data_down >= 30);
    ns_sleep_ms(1500);
    CHECK(is_game(hs, g5));                             /* the headset's save is the old one, whole */
    CHECK(is_game(pcwork, g6));
    compute_client_stop(c);                             /* (the headset is put away with the transfer half done) */
    CHECK(is_game(hs, g5));
    R.cut = 0;
    c = start();
    CHECK(connect_to(c) == CC_CONNECTED);
    CHECK(wait_game(hs, g6, 15000));
    CHECK(kept(bk, g5));
    CHECK(is_game(pcwork, g6));
    printf("E. the headset plays on without the computer (its session there is still open) and comes back: the older save never wins\n");
    Game old = {2400, 1800001400, 7}, newer = {2600, 1800001600, 8};
    pc_saves(old);                                      /* the computer's copy, on both sides */
    CHECK(wait_game(hs, old, 15000));
    R.cut = 1;
    compute_client_stop(c);                             /* (no goodbye reaches the computer: its session stays open) */
    write_save(hs, newer);
    R.cut = 0;
    c = start();
    CHECK(connect_to(c) == CC_CONNECTED);
    CHECK(wait_game(pcwork, newer, 15000));             /* a new session compares the files again, whatever was agreed before */
    CHECK(is_game(hs, newer));
    CHECK(kept(arch, old));

    printf("F. the same, and the computer saved after the link was gone: older than what the headset played since\n");
    Game behind = {2700, 1800001700, 9}, further = {2900, 1800001900, 10};
    R.cut = 1;
    compute_client_stop(c);
    pc_saves(behind);                                   /* (not confirmed: the computer holds it as progress the headset has not stored) */
    write_save(hs, further);
    R.cut = 0;
    c = start();
    int sf = connect_to(c);
    CHECK(sf == CC_CONNECTED || sf == CC_NEED_DECISION);
    ns_sleep_ms(3000);
    CHECK(is_game(hs, further));                        /* never replaced by the older one without a word */
    if (sf == CC_NEED_DECISION) { CHECK(is_game(pcwork, behind)); compute_client_resolve(c, 0); }
    CHECK(wait_game(pcwork, further, 15000));
    CHECK(is_game(hs, further));
    CHECK(kept(arch, behind) || kept(bk, behind));      /* and the other one is kept */
    CHECK(leave(c));
    compute_client_stop(c);

    watch_stop = 1;
    ns_thread_join(&w);
    CHECK(reads > 100 && !broken_head && !broken_pc);
    put("cmd", "quit");
    R.stop = 1;
    ns_thread_join(&R.th);
    printf("test_savesync_2proc: %d checks, %d failed (%d reads of both saves, %d + %d found broken)\n", checks, fails, reads, broken_head, broken_pc);
    return fails ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: test_savesync_2proc host|head <scratch dir>\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    ROOT = argv[2];
    savefs_mkdirs(ROOT);
    ns_init();
    return strcmp(argv[1], "host") ? run_head() : run_host();
}
