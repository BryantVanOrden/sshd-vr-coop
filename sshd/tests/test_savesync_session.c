/* The headset's save through whole streaming sessions, on 127.0.0.1, with a relay between the two that can be cut (a dead link / a sleeping headset):
 * normal end, the link dropping mid-game, the compute crashing, both sides changed (asked, never guessed), and a stale copy on the compute that must never
 * reach the headset. Dummy saves only (save_fixture.h). Usage: test_savesync_session <scratch dir> */
#include "save_fixture.h"
#include <stdint.h>
volatile uint64_t ns_skew_ms;   /* built with -DNS_CLOCK_SKEW: net_shim.h adds it to the millisecond clock */
volatile uint32_t ns_host_writers, ns_host_rounds, ns_client_writers, ns_client_rounds;
#include "../stream/compute_client.h"
#include "../stream/compute_host.h"
#include "../stream/net_shim.h"
#include "../stream/save_sync.h"
#include "../stream/stream_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
static uint64_t t_begin;
static volatile int judged_n;                       /* the headset has compared an arrived copy with its own save */
static void stamped(const char *line) { if (strstr(line, "headset: result:")) judged_n++; printf("%7.1f (clock %8.1f) %s\n", (double)(ns_now_ms() - ns_skew_ms - t_begin) / 1000.0, (double)(ns_now_ms() - t_begin) / 1000.0, line); }
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fflush(stdout); } } while (0)

/* ---- the relay: client <-> RELAY_PORT <-> host ----------------------------------------------------------------------------- */
#define RELAY_PORT 47836
#define HOST_PORT 47837
static struct { ns_sock down, up; ns_thread th; volatile int stop, cut, cut_at_manifest, drop_take, drop_done, dropped; struct sockaddr_in client; int have; volatile int waits; } R;
/* what the relay loses on purpose: one "send me your progress", one "stored" from the compute, or everything from the first file list on */
static int lose(const uint8_t *b, int n, int from_compute) {
    StreamHdr h;
    const uint8_t *pl;
    size_t pn;
    StreamControl m;
    if (stream_hdr_unpack(b, (size_t)n, &h, &pl, &pn) != STREAM_OK) return 0;
    if (from_compute && h.type == STREAM_T_CONTROL && stream_unpack_control(pl, pn, &m) == STREAM_OK && m.op == STREAM_OP_WAIT) R.waits++;
    if (R.cut_at_manifest && h.type == STREAM_T_SAVE_MANIFEST) { R.cut_at_manifest = 0; R.cut = 1; return 1; }
    if (R.drop_done && from_compute && h.type == STREAM_T_SAVE_DONE) { R.drop_done = 0; R.dropped++; return 1; }
    if (!R.drop_take || h.type != STREAM_T_CONTROL || stream_unpack_control(pl, pn, &m) != STREAM_OK || m.op != STREAM_OP_SAVE_TAKE) return 0;
    R.drop_take = 0;
    R.dropped++;
    return 1;
}
static void *relay(void *p) {
    (void)p;
    uint8_t b[2048];
    struct sockaddr_in from, host = ns_addr(0x7f000001u, HOST_PORT);
    while (!R.stop) {
        int n, busy = 0;
        while ((n = ns_recv(R.down, b, sizeof b, &from)) > 0) { R.client = from; R.have = 1; busy = 1; if (!R.cut && !lose(b, n, 0)) ns_send(R.up, b, n, &host); }
        while ((n = ns_recv(R.up, b, sizeof b, &from)) > 0) { busy = 1; if (!R.cut && R.have && !lose(b, n, 1)) ns_send(R.down, b, n, &R.client); }
        if (!busy) ns_sleep_ms(1);
    }
    return NULL;
}

/* ---- the two sides ------------------------------------------------------------------------------------------------------------ */
static const char *ROOT;
static char last_work[600];
static volatile int away_n;
static char answered[8];
static char merged[16];        /* what the last MERGED said: "changed" makes the compute start its game again */
static volatile int ready_n, ended_n, started_n, lost_n;   /* the compute plays a headset's save / gave a session up / started one; the headset lost one */
/* a side's network thread held up once: while the compute answers a HELLO or stores the save, or the headset is told it is connected */
static volatile int stall_hello_ms, stall_store_ms, stall_client_ms, stall_end_ms;
/* Every wait and every step of the clock goes by what the two writers do, not by the wall clock: a writer that a slow disk holds in a file has not had
 * "its turn", so neither the clock under test nor a wait's patience runs on meanwhile (real seconds on a flooded disk, multiplied by the fast clock,
 * read as minutes and fire every timeout in the exchange). One turn is `ms` and then until both writers have come round, 10 minutes at most. */
static volatile int stalling;
static int turn(int ms) {
    const uint32_t h = ns_host_rounds, c = ns_client_rounds;
    ns_sleep_ms(ms);
    for (int held = 0; held < 600000 && !stalling; held += 5) {   /* (a writer the test itself holds, stall(), is not waited for) */
        if ((!ns_host_writers || ns_host_rounds != h) && (!ns_client_writers || ns_client_rounds != c)) break;
        if (held && held % 60000 == 0) printf("  (a writer has not come round for %d min)\n", held / 60000);
        ns_sleep_ms(5);
    }
    return ms;
}
/* time passes: in steps small enough that nobody takes it for a stall of its own */
static void pass_time(int ms) {   /* by the clock the code reads: real time that goes by on a busy machine counts too, or a 28 s freeze turns into 35 */
    for (uint64_t end = ns_now_ms() + (uint64_t)ms, now; (now = ns_now_ms()) < end;)
        if (turn(15)) {
            now = ns_now_ms();
            if (end > now) ns_skew_ms += end - now < 250 ? end - now : 250;
        }
}
static void stall(volatile int *ms) { int m = *ms; *ms = 0; if (m) { stalling++; pass_time(m); stalling--; } }
static int host_admit(void *ctx, uint64_t id, const char *name, char *msg, size_t cap) { (void)ctx; (void)id; (void)name; (void)msg; (void)cap; stall(&stall_hello_ms); return 0; }
static void host_event(void *ctx, int ev, const char *text) {
    (void)ctx;
    if (ev == CH_EV_READY) { snprintf(last_work, sizeof last_work, "%s", text); ready_n++; }
    if (ev == CH_EV_SESSION_END) { ended_n++; stall(&stall_end_ms); }
    if (ev == CH_EV_AWAY) away_n++;
    if (ev == CH_EV_SESSION_START) started_n++;
    if (ev == CH_EV_SWITCH) snprintf(answered, sizeof answered, "%s", text);
    if (ev == CH_EV_MERGED) { snprintf(merged, sizeof merged, "%s", text); stall(&stall_store_ms); }
}
static void client_event(void *ctx, int ev, const char *text) {
    (void)ctx; (void)text;
    if (ev == CC_EV_LOST) lost_n++;
    if (ev == CC_EV_CONNECTED) stall(&stall_client_ms);
}
static ComputeHost *mk_host(const char *dir) {
    ComputeHostCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "TestPC");
    c.kind = STREAM_KIND_WINDOWS; c.compute_id = 4242; c.game_version = 190; c.codecs = STREAM_CODEC_H265; c.max_fps = 60;
    snprintf(c.base_dir, sizeof c.base_dir, "%s/%s", ROOT, dir);
    c.presence_port = 47838; c.port = HOST_PORT; c.targets = "127.0.0.1"; c.merge = 1; c.on_event = host_event; c.admit = host_admit; c.reserve_ms = 4000;
    return compute_host_start(&c);
}
static ComputeClient *mk_client(const char *who, uint64_t id) {
    ComputeClientCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "%s", who);
    c.id = id; c.game_version = 190;
    snprintf(c.save_dir, sizeof c.save_dir, "%s/%s/save", ROOT, who);
    snprintf(c.backup_dir, sizeof c.backup_dir, "%s/%s/backups", ROOT, who);
    snprintf(c.stage_dir, sizeof c.stage_dir, "%s/%s/incoming", ROOT, who);
    snprintf(c.state_dir, sizeof c.state_dir, "%s/%s/state", ROOT, who);
    c.merge = 1; c.presence_port = 47839; c.on_event = client_event;
    return compute_client_start(&c);
}
static int status_of(ComputeClient *c) { ComputeStatus st; compute_client_status(c, &st); return st.status; }
/* every wait returns as soon as the thing happened; the limit is only for a failure, so it is generous (a loaded machine) */
#define SLOW 10
static int wait_count(volatile int *n, int more_than, int ms) {
    for (int t = 0; t < ms * SLOW && *n <= more_than; t += turn(20)) {}
    return *n > more_than;
}
static int wait_status(ComputeClient *c, int want, int ms) {
    for (int t = 0, got; t < ms * SLOW; t += got) {
        if (status_of(c) == want) return 1;
        got = turn(20);
        if (got && want == CC_LOST && t < 90000) ns_skew_ms += 500;   /* (a dead link: the timeout does not have to be sat through) */
    }
    ComputeStatus st; compute_client_status(c, &st);
    char why[256]; snprintf(why, sizeof why, "  (status is %s, wanted %s: %s)", compute_client_status_name(st.status), compute_client_status_name(want), st.message);
    stamped(why);
    return 0;
}
static int join(ComputeClient *c, int want) {
    int before = ready_n;
    if (compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) != 0) return 0;
    int ok = wait_status(c, want, 15000);
    /* the headset is "connected" the moment its save arrived; the compute mirrors it after that, then says READY */
    if (ok && want == CC_CONNECTED) ok = wait_count(&ready_n, before, 15000);
    return ok;
}

/* the compute has given the session up (after a cut it does that on its own clock, not the headset's) */
static int wait_gone(ComputeHost *h) {
    ComputeHostInfo hi;
    for (int t = 0, got; t < 10000 * SLOW; t += got) {
        compute_host_info(h, &hi);
        if (!hi.session_active) return 1;
        got = turn(20);
        if (got && R.cut && t < 90000) ns_skew_ms += 500;
    }
    return 0;
}

/* ---- saves -------------------------------------------------------------------------------------------------------------------- */
typedef struct { uint64_t secs, saved; uint8_t fill; } Game;   /* the autosave of a dummy save; secs 0: an empty save */
static void write_save(const char *dir, Game g) {
    char p[900];
    snprintf(p, sizeof p, "%s/save_0", dir);
    savefs_mkdirs(p);
    FxSlot s[4] = {{0}, {0}, {0}, {g.secs != 0, g.secs, g.saved, 4, g.fill}};
    uint8_t *f = fx_make(43, s, 0);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", dir);
    fx_write(p, f, SSHD_SAVE_SIZE);
    free(f);
}
static int autosave_of(const char *dir, Game *g) {
    char p[900];
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", dir);
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE);
    size_t n = fread(b, 1, SSHD_SAVE_SIZE, f);
    fclose(f);
    SshdSave s;
    int rc = sshd_save_parse(b, n, &s) || !s.slot[3].checksum_ok ? -1 : 0;
    if (!rc) g->secs = s.slot[3].play_ticks / SSHD_TICKS_PER_SEC, g->saved = s.slot[3].saved_unix, g->fill = b[SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE + 0x100];
    free(b);
    return rc;
}
static int is_game(const char *dir, Game g) {
    Game h;
    return autosave_of(dir, &h) == 0 && h.secs == g.secs && h.saved == g.saved && h.fill == g.fill;
}
static int wait_game(const char *dir, Game g, int ms) {
    for (int t = 0; t < ms * SLOW; t += turn(50)) if (is_game(dir, g)) return 1;
    return 0;
}
static int count_files(const char *dir, const char *needle) {
    SaveManifest m;
    savefs_scan(dir, &m);
    int n = 0;
    for (int i = 0; i < m.n; i++) if (strstr(m.e[i].path, needle)) n++;
    savefs_manifest_free(&m);
    return n;
}
/* the game on the compute saves into the working copy and commits */
static uint64_t hid_of(const char *work) { return strtoull(work + strlen(work) - 16, NULL, 16); }
static void host_game_saves(ComputeHost *h, const char *work, Game g) { write_save(work, g); compute_host_save_changed_for(h, hid_of(work)); }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    ROOT = argc > 1 ? argv[1] : "ss_scratch";
    ns_init();
    t_begin = ns_now_ms();
    savesync_set_logger(stamped);
    R.down = ns_udp(RELAY_PORT, 0); R.up = ns_udp(0, 0);
    CHECK(R.down != NS_INVALID && R.up != NS_INVALID);
    ns_thread_create(&R.th, relay, NULL);

    char hs[600], bk[600];
    snprintf(hs, sizeof hs, "%s/head/save", ROOT);
    snprintf(bk, sizeof bk, "%s/head/backups", ROOT);
    Game g1 = {1000, 1800000000, 0x11}, g2 = {1100, 1800000100, 0x22}, g3 = {1200, 1800000200, 0x33}, g4 = {1300, 1800000300, 0x44};
    write_save(hs, g1);
    ComputeHost *h = mk_host("pc");
    CHECK(h != NULL);
    ComputeClient *c = mk_client("head", 100);
    CHECK(c != NULL);

    if (argc > 2 && !strcmp(argv[2], "13")) { CHECK(join(c, CC_CONNECTED)); CHECK(wait_game(last_work, g1, 3000)); compute_client_stop(c); CHECK(wait_gone(h)); goto s13; }
    int only5 = argc > 2 && !strcmp(argv[2], "5");      /* (one scenario alone: minutes of the shared network lock belong to others too) */
    if (argc > 2 && !strcmp(argv[2], "21")) { compute_client_stop(c); goto s21; }
    if (argc > 2 && !strcmp(argv[2], "20")) { compute_client_stop(c); goto s20; }
    if (argc > 2 && !strcmp(argv[2], "18")) { compute_client_stop(c); goto s18; }
    if (argc > 2 && !strcmp(argv[2], "19")) { CHECK(join(c, CC_CONNECTED)); compute_client_stop(c); CHECK(wait_gone(h)); goto s19; }
    if (only5) {
        CHECK(join(c, CC_CONNECTED));
        CHECK(wait_game(last_work, g1, 3000));
        goto s5;
    }
    printf("1. normal end\n");
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(last_work, g1, 3000));              /* the compute plays the headset's save */
    {   /* what the compute has to say before it acts reaches the headset's status, and goes when it is no longer said */
        ComputeStatus st;
        int seen = 0;
        for (int t = 0; t < 3000 * SLOW && !seen; t += turn(100)) { compute_host_notice(h, STREAM_NOTICE_ASKING); compute_client_status(c, &st); seen = st.notice == STREAM_NOTICE_ASKING; }
        CHECK(seen);
        pass_time(5000);
        compute_client_status(c, &st);
        CHECK(!st.notice && st.status == CC_CONNECTED);
    }
    host_game_saves(h, last_work, g2);
    CHECK(wait_game(hs, g2, 5000));                     /* back on the headset while still playing */
    CHECK(count_files(bk, "wiiking2.sav") >= 1);        /* and what it replaced is kept */
    compute_client_disconnect(c);
    CHECK(wait_status(c, CC_IDLE, 10000));
    ComputeHostInfo hi;
    CHECK(wait_gone(h));
    compute_host_info(h, &hi);
    CHECK(!hi.session_active && !hi.dirty);

    printf("2. the link drops mid-game (also a sleeping headset); the game goes on and saves\n");
    CHECK(join(c, CC_CONNECTED));
    R.cut = 1;
    host_game_saves(h, last_work, g3);
    CHECK(wait_status(c, CC_LOST, 9000));
    CHECK(wait_gone(h));
    CHECK(is_game(hs, g2));                             /* nothing half written */
    host_game_saves(h, last_work, g4);                  /* after the host gave the session up, too */
    R.cut = 0;
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(hs, g4, 5000));                     /* the last save the game made is on the headset */

    printf("3. the compute crashes before the headset has the last save\n");
    R.cut = 1;
    Game g5 = {1400, 1800000400, 0x55};
    host_game_saves(h, last_work, g5);
    CHECK(wait_status(c, CC_LOST, 9000));
    compute_host_stop(h);                               /* (its goodbye does not get through) */
    h = mk_host("pc");
    CHECK(h != NULL);
    R.cut = 0;
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(hs, g5, 5000));

    printf("4. both sides changed: the player is asked, nothing is written before the answer\n");
    for (int take = 0; take <= 1; take++) {
        Game pc = {2000 + (uint64_t)take * 1000, 1800001000 + (uint64_t)take * 1000, 0x66}, mine = {1500 + (uint64_t)take * 1000, 1800001500 + (uint64_t)take * 1000, 0x77};
        CHECK(status_of(c) == CC_CONNECTED);
        R.cut = 1;
        host_game_saves(h, last_work, pc);
        CHECK(wait_status(c, CC_LOST, 9000));
        write_save(hs, mine);                           /* the player went on playing on the headset alone */
        R.cut = 0;
        CHECK(join(c, CC_NEED_DECISION));
        ComputeStatus st;
        compute_client_status(c, &st);
        CHECK(st.held == 1 && st.held_slot == 3 && st.mine_play_s == mine.secs && st.their_play_s == pc.secs);
        pass_time(15000);                               /* (nothing may happen without an answer) */
        CHECK(is_game(hs, mine) && status_of(c) == CC_NEED_DECISION);
        int ready0 = ready_n;
        compute_client_resolve(c, take);
        CHECK(wait_status(c, CC_CONNECTED, 10000));
        CHECK(wait_count(&ready_n, ready0, 30000));     /* (the compute has mirrored the headset's save: only now does its game play it, and save over it) */
        CHECK(!strcmp(merged, take ? "same" : "changed"));   /* both changed: its game starts again only if the headset's save was kept */
        CHECK(is_game(hs, take ? pc : mine));
        CHECK(wait_game(last_work, take ? pc : mine, 3000));
        char pcdir[600];
        snprintf(pcdir, sizeof pcdir, "%s/pc/archive", ROOT);
        CHECK(count_files(pcdir, "wiiking2.sav") >= 1); /* the side that lost is kept on the compute, */
        CHECK(count_files(bk, "wiiking2.sav") >= 1);    /* and on the headset */
    }

s5:
    printf("5. an older, less far copy from the compute is not written without asking\n");
    Game old = {100, 1700000000, 0x0f};
    Game have;
    CHECK(autosave_of(hs, &have) == 0);
    int judged0 = judged_n;
    host_game_saves(h, last_work, old);
    CHECK(wait_count(&judged_n, judged0, 30000));       /* the copy arrived and was compared */
    for (int t = 0; t < 30000; t += turn(20)) { compute_host_info(h, &hi); if (hi.dirty) break; }
    CHECK(is_game(hs, have) && status_of(c) == CC_CONNECTED);
    compute_host_info(h, &hi);
    CHECK(hi.dirty);                                    /* the compute knows the headset did not take it */
    compute_client_disconnect(c);
    CHECK(wait_status(c, CC_IDLE, 12000));
    CHECK(join(c, CC_NEED_DECISION));
    compute_client_resolve(c, 0);
    CHECK(wait_status(c, CC_CONNECTED, 10000));
    CHECK(is_game(hs, have));
    compute_client_disconnect(c);
    CHECK(wait_status(c, CC_IDLE, 10000));

    if (only5) { compute_client_stop(c); goto done; }
    printf("6. a stale further copy on the compute never reaches a headset that started over\n");
    Game fresh = {10, 1800009000, 0x99};
    write_save(hs, fresh);                              /* a new game on the headset, played alone */
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(last_work, fresh, 3000));
    pass_time(15000);                                   /* (and nothing comes back over it) */
    CHECK(is_game(hs, fresh));

    printf("7. the headset's app dies with a save on the way: the compute keeps it unsynced\n");
    R.cut = 1;
    Game g7 = {20, 1800009100, 0x9a};
    host_game_saves(h, last_work, g7);
    compute_client_stop(c);                             /* (nothing gets through: as if killed) */
    CHECK(wait_gone(h));
    pass_time(4500);                                    /* (and past the time it is held for that headset) */
    R.cut = 0;
    c = mk_client("head", 100);
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(hs, g7, 5000));
    compute_client_stop(c);

    printf("8. a new player: no save at all; the compute's game makes its empty file first, then saves\n");
    c = mk_client("newbie", 300);
    CHECK(join(c, CC_CONNECTED));
    char ns[600];
    snprintf(ns, sizeof ns, "%s/newbie/save", ROOT);
    Game none = {0, 0, 0}, first = {60, 1800010000, 0x12};
    host_game_saves(h, last_work, none);
    char p[900];
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", ns);
    for (int t = 0; t < 4000 * SLOW && !savefs_exists(p); t += turn(50)) {}
    CHECK(savefs_exists(p));
    for (int t = 0; t < 30000; t += turn(20)) { ComputeHostInfo hn; compute_host_info(h, &hn); if (!hn.dirty) break; }   /* the headset has said "stored" */
    host_game_saves(h, last_work, first);
    CHECK(wait_game(ns, first, 5000));
    compute_client_stop(c);
    CHECK(wait_gone(h));
    pass_time(4500);

    printf("9. a second headset while the first is reconnecting, then after: each keeps its own\n");
    c = mk_client("head", 100);
    CHECK(join(c, CC_CONNECTED));
    char a_work[600], a_hs[600], b_hs[600];
    snprintf(a_work, sizeof a_work, "%s", last_work);
    snprintf(a_hs, sizeof a_hs, "%s", hs);
    snprintf(b_hs, sizeof b_hs, "%s/sam/save", ROOT);
    Game a_now;
    CHECK(autosave_of(a_hs, &a_now) == 0);
    Game a9 = {a_now.secs + 500, 1800020000, 0xa9}, b0 = {40, 1800020100, 0xb0}, b1 = {90, 1800020200, 0xb1};
    write_save(b_hs, b0);
    R.cut = 1;
    host_game_saves(h, a_work, a9);                      /* A's link is gone with progress not sent */
    CHECK(wait_status(c, CC_LOST, 9000));
    compute_client_stop(c);
    CHECK(wait_gone(h));
    R.cut = 0;
    ComputeClient *b = mk_client("sam", 200);
    CHECK(join(b, CC_REFUSED));                          /* A is expected back: a clear message */
    ComputeStatus bs;
    compute_client_status(b, &bs);
    CHECK(strstr(bs.message, "Waiting for") != NULL);
    CHECK(is_game(b_hs, b0));
    pass_time(4500);
    compute_client_clear_message(b);
    CHECK(join(b, CC_CONNECTED));
    CHECK(strcmp(last_work, a_work) != 0);
    CHECK(wait_game(last_work, b0, 3000));               /* B's copy is B's */
    CHECK(is_game(a_work, a9) && is_game(b_hs, b0));
    host_game_saves(h, last_work, b1);
    CHECK(wait_game(b_hs, b1, 5000));
    CHECK(is_game(a_work, a9) && is_game(a_hs, a_now));
    compute_client_stop(b);
    c = mk_client("head", 100);
    CHECK(join(c, CC_CONNECTED));
    CHECK(wait_game(a_hs, a9, 5000));                    /* A gets its own progress back */
    CHECK(is_game(b_hs, b1));

    printf("10. a copy that is not this headset's (or nobody's) is refused\n");
    for (int k = 0; k < 2; k++) {
        compute_client_stop(c);
        char p9[900], m9[900];
        Game other = {99999, 1800030000, 0xee};
        write_save(a_work, other);                       /* something else sits in A's working copy, further than anything A has */
        snprintf(p9, sizeof p9, "%s/" SAVE_OWNER_FILE, a_work);
        savefs_write_text(p9, k ? "0000000000000064 0123456789abcdef\n" : "00000000000000c8 0123456789abcdef\n");
        snprintf(m9, sizeof m9, "%s/pc/work/%016llx.meta", ROOT, 100ull);
        savefs_write_text(m9, "gen=900\ndirty=1\nname=head\n");
        Game mine;
        CHECK(autosave_of(a_hs, &mine) == 0);
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        CHECK(wait_game(a_work, mine, 3000));            /* the session goes on with the headset's own */
        pass_time(15000);
        CHECK(is_game(a_hs, mine));                      /* and the other copy never reaches it */
    }
    compute_client_stop(c);

    printf("11. the compute cannot store the headset's save (its game holds a file open): nothing is dropped, the next try stores it\n");
    {
        char sh[900], sw[900], txt[64] = "";
        snprintf(sh, sizeof sh, "%s/save_0/skip.dat", a_hs);
        snprintf(sw, sizeof sw, "%s/save_0/skip.dat", a_work);
        savefs_write_text(sh, "headset-skip\n");
        savefs_write_text(sw, "compute-old-skip\n");
        Game mine, newer = {50000, 1800040000, 0x77};
        write_save(a_hs, newer);
        CHECK(autosave_of(a_hs, &mine) == 0);
        FILE *held = fopen(sw, "rb");
        CHECK(held != NULL);
        c = mk_client("head", 100);
#ifdef _WIN32
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        int ended = 0;
        for (int t = 0; t < 15000 * SLOW && !ended; t += turn(50)) { ComputeStatus st; compute_client_status(c, &st); ended = st.status == CC_IDLE && strstr(st.message, "could not store") != NULL; }
        CHECK(ended);                                        /* the headset is told why */
        CHECK(is_game(a_hs, mine));                          /* and still has its save */
        CHECK(savefs_read_text(sw, txt, sizeof txt) >= 0 && !strncmp(txt, "compute-old-skip", 16));   /* the file the compute could not replace is whole */
        compute_client_clear_message(c);
#endif
        if (held) fclose(held);
        CHECK(join(c, CC_CONNECTED));                        /* (the headset app tries again by itself: xr_client.c) */
        CHECK(wait_game(a_work, mine, 5000));
        CHECK(savefs_read_text(sw, txt, sizeof txt) >= 0 && !strncmp(txt, "headset-skip", 12));
        compute_client_stop(c);
        CHECK(wait_gone(h));                                 /* (its end must not be counted in part 12: seen on a slow disk) */
    }

    printf("12. a write that takes a minute, on either side: one session throughout, a repeated HELLO included\n");
    {
        volatile int *stalls[3] = {&stall_hello_ms, &stall_store_ms, &stall_client_ms};
        for (int k = 0; k < 3; k++) {
            int lost0 = lost_n, ended0 = ended_n, started0 = started_n;
            *stalls[k] = k ? 60000 : 8000;                   /* (the headset gives a HELLO up after 12 s, then asks anew) */
            c = mk_client("head", 100);
            CHECK(join(c, CC_CONNECTED));
            pass_time(6000);
            CHECK(status_of(c) == CC_CONNECTED);
            CHECK(lost_n == lost0 && ended_n == ended0 && started_n == started0 + 1);
            if (lost_n != lost0 || ended_n != ended0 || started_n != started0 + 1) printf("  (stall %d: lost %+d, ended %+d, started %+d)\n", k, lost_n - lost0, ended_n - ended0, started_n - started0);
            compute_client_stop(c);
            CHECK(wait_gone(h));
        }
    }

s13:
    if (argc > 2 && !strcmp(argv[2], "13")) snprintf(a_hs, sizeof a_hs, "%s", hs);
    printf("13. a message of the save exchange is lost: the headset does not wait for ever, a new session does it\n");
    {
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        Game held;
        CHECK(autosave_of(a_hs, &held) == 0);
        Game next = {held.secs + 700, 1800050000, 0xd3};
        R.cut = 1;
        host_game_saves(h, last_work, next);                 /* progress that waits on the compute */
        CHECK(wait_status(c, CC_LOST, 9000));
        CHECK(wait_gone(h));
        R.cut = 0;
        R.drop_take = 1;
        int lost0 = lost_n, dropped0 = R.dropped;
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        for (int t = 0; t < 10000 && R.dropped == dropped0; t += turn(20)) {}
        CHECK(R.dropped == dropped0 + 1);
        int waits0 = R.waits, steps = 0;
        for (int t = 0; t < 120000 && lost_n == lost0; t += 250) pass_time(250), steps++;   /* (the pings go on: only the exchange is stuck) */
        printf("  (%d steps of 250 ms, %d \"please wait\"s reached the headset)\n", steps, R.waits - waits0);
        CHECK(lost_n == lost0 + 1);
        CHECK(join(c, CC_CONNECTED));
        CHECK(wait_game(a_hs, next, 5000));
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }

    printf("14. the compute's \"stored\" is lost after it fetched the headset's save: the offer is made again, nothing is given up\n");
    {
        Game on_headset;
        CHECK(autosave_of(a_hs, &on_headset) == 0);
        Game mine = {on_headset.secs + 900, 1800060000, 0xd4};
        write_save(a_hs, mine);                              /* played alone: the compute has to fetch it */
        int lost0 = lost_n, dropped0 = R.dropped;
        R.drop_done = 1;
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        CHECK(R.dropped == dropped0 + 1 && lost_n == lost0);
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }

    printf("15. a frozen peer that is back within 30 s carries on, idle or in the middle of the exchange; a longer silence is a lost link\n");
    {
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        int lost0 = lost_n, ended0 = ended_n, started0 = started_n;
        ComputeStatus st;
        R.cut = 1;
        pass_time(28000);
        compute_client_status(c, &st);
        CHECK(st.status == CC_CONNECTED && st.quiet_ms > 5000);   /* (the panel says "lost" from here on) */
        R.cut = 0;
        for (int t = 0; t < 30000; t += turn(20)) { compute_client_status(c, &st); if (st.quiet_ms < 2000) break; }   /* (real time: the clock is not pushed on while a busy machine gets round to it) */
        CHECK(st.status == CC_CONNECTED && st.quiet_ms < 2000);
        CHECK(lost_n == lost0 && ended_n == ended0 && started_n == started0);
        Game on_headset;
        CHECK(autosave_of(a_hs, &on_headset) == 0);
        Game after = {on_headset.secs + 100, 1800070000, 0xd5};
        host_game_saves(h, last_work, after);
        CHECK(wait_game(a_hs, after, 5000));
        compute_client_stop(c);
        CHECK(wait_gone(h));

        write_save(a_hs, (Game){after.secs + 100, 1800070100, 0xd6});
        lost0 = lost_n; ended0 = ended_n;
        R.cut_at_manifest = 1;                               /* the freeze starts as the files are offered */
        c = mk_client("head", 100);
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        for (int t = 0; t < 10000 && !R.cut; t += turn(20)) {}
        CHECK(R.cut);
        pass_time(25000);
        R.cut = 0;
        CHECK(wait_status(c, CC_CONNECTED, 30000));
        CHECK(lost_n == lost0 && ended_n == ended0);
        CHECK(wait_game(last_work, (Game){after.secs + 100, 1800070100, 0xd6}, 5000));
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }

    printf("16. a headset that goes without a word (app closed, taken off): away after 5 s, its place kept, and its own return is let in at once\n");
    {
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        ComputeHostInfo hi16;
        int ended0 = ended_n, started0 = started_n, away0 = away_n;
        R.cut = 1;
        compute_client_stop(c);                              /* (nothing gets through: as if killed) */
        pass_time(8000);
        compute_host_info(h, &hi16);
        CHECK(hi16.session_active && hi16.away && away_n == away0 + 1 && ended_n == ended0);
        R.cut = 0;
        ComputeClient *other = mk_client("sam", 200);
        CHECK(join(other, CC_REFUSED));                      /* the place is not given away yet */
        compute_client_stop(other);
        uint64_t t0 = ns_now_ms();
        c = mk_client("head", 100);                          /* the app starts again: the same headset */
        CHECK(join(c, CC_CONNECTED));
        CHECK(ns_now_ms() - t0 < 10000);                     /* (no waiting for the old session to run out) */
        CHECK(started_n == started0 + 1);
        compute_host_info(h, &hi16);
        CHECK(hi16.session_active && !hi16.away);
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }

    printf("17. while a side is writing for a minute, the game's own calls do not wait for it\n");
    {
        c = mk_client("head", 100);
        stall_client_ms = 60000;
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        for (int t = 0; t < 20000 && !stalling; t += turn(2)) {}
        CHECK(stalling);
        int lost0 = lost_n;
        ComputeStatus st;
        uint8_t pkt[32] = {0};
        uint64_t real0 = ns_now_us();
        for (int i = 0; i < 100; i++) { compute_client_status(c, &st); compute_client_send(c, pkt, sizeof pkt); }
        CHECK(ns_now_us() - real0 < 500000);                 /* (the headset's frame thread: it must not stand still with the writer) */
        CHECK(stalling);
        for (int t = 0; t < 60000 && stalling; t += turn(20)) {}
        CHECK(wait_status(c, CC_CONNECTED, 5000) && lost_n == lost0);
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }

s18:
    printf("18. the compute's writer is held for a minute as a headset connects: it is told to wait, and then let in\n");
    for (int where = 0; where < 2; where++) {             /* 0: still writing for the session before; 1: busy with this HELLO itself */
        c = mk_client("head", 100);
        int lost0 = lost_n, failed = 0, told = 0;
        if (where == 0) {
            CHECK(join(c, CC_CONNECTED));
            stall_end_ms = 60000;
            compute_client_disconnect(c);
            for (int t = 0; t < 60000 && !stalling; t += turn(20)) {}
            CHECK(stalling);
            CHECK(wait_status(c, CC_IDLE, 10000));
        } else stall_hello_ms = 60000;
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        for (int t = 0; t < 120000; t += turn(20)) {
            ComputeStatus st;
            compute_client_status(c, &st);
            if (st.status == CC_FAILED) failed = 1;
            if (st.status == CC_CONNECTING && strstr(st.message, "still saving")) told = 1;
            if (st.status == CC_CONNECTED || failed) break;
        }
        CHECK(told && !failed && lost_n == lost0);
        CHECK(wait_status(c, CC_CONNECTED, 10000));
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }
s19:
    printf("19. the compute's game saves while a headset is still sending its save: that save is kept and reaches the headset\n");
    {
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        compute_client_disconnect(c);
        CHECK(wait_status(c, CC_IDLE, 10000));
        CHECK(wait_gone(h));
        Game have19;
        CHECK(autosave_of(hs, &have19) == 0);
        Game during = {have19.secs + 500, have19.saved + 500, 0xf7};
        R.cut_at_manifest = 1;                               /* the headset's offer of its save is held up ... */
        CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
        for (int t = 0; t < 30000 && !R.cut; t += turn(20)) {}
        CHECK(R.cut);
        host_game_saves(h, last_work, during);               /* ... and the game, still running from before, saves meanwhile */
        R.cut = 0;
        CHECK(wait_status(c, CC_CONNECTED, 30000));
        CHECK(wait_game(hs, during, 3000));                  /* it reached the headset */
        CHECK(is_game(last_work, during));                   /* and the compute's game still has it */
        compute_client_stop(c);
        CHECK(wait_gone(h));
        c = mk_client("head", 100);                          /* a headset that stood still and connects the moment it wakes is not "No answer" */
        for (int k = 0; k < 5; k++) {
            ns_sleep_ms(50);
            ns_skew_ms += 20000;
            CHECK(compute_client_connect_addr(c, "127.0.0.1", RELAY_PORT) == 0);
            CHECK(wait_status(c, CC_CONNECTED, 3000));
            compute_client_disconnect(c);
            CHECK(wait_status(c, CC_IDLE, 3000));
        }
        CHECK(join(c, CC_CONNECTED));                        /* the player answers "take it", and the game saved again while the question was open */
        CHECK(autosave_of(hs, &have19) == 0);
        Game waiting = {have19.secs + 1000, have19.saved + 1000, 0xa1}, alone = {have19.secs + 300, have19.saved + 1500, 0xa2};
        Game again = {waiting.secs + 500, have19.saved + 2000, 0xa3};
        R.cut = 1;
        host_game_saves(h, last_work, waiting);
        CHECK(wait_status(c, CC_LOST, 9000));
        CHECK(wait_gone(h));
        write_save(hs, alone);                               /* both sides moved on */
        R.cut = 0;
        CHECK(join(c, CC_NEED_DECISION));
        host_game_saves(h, last_work, again);
        compute_client_resolve(c, 1);
        CHECK(wait_status(c, CC_CONNECTED, 30000));
        CHECK(wait_game(hs, again, 3000));                   /* the newest save of the compute's game reaches the headset */
        CHECK(is_game(last_work, again));
        compute_client_stop(c);
        CHECK(wait_gone(h));
        /* case 5 with the upload still on the way (as the main suite met it): the game saves an older copy while the headset's save has not landed */
        c = mk_client("head", 100);
        CHECK(join(c, CC_CONNECTED));
        CHECK(autosave_of(hs, &have19) == 0);
        Game pc = {have19.secs + 800, have19.saved + 800, 0xb1}, mine = {have19.secs + 200, have19.saved + 1200, 0xb2}, old = {100, 1700000000, 0x0f};
        R.cut = 1;
        host_game_saves(h, last_work, pc);
        CHECK(wait_status(c, CC_LOST, 9000));
        CHECK(wait_gone(h));
        write_save(hs, mine);
        R.cut = 0;
        CHECK(join(c, CC_NEED_DECISION));
        R.cut_at_manifest = 1;
        compute_client_resolve(c, 1);                        /* "take it": the headset takes pc and offers its save back, and that offer is held up */
        for (int t = 0; t < 30000 && !R.cut; t += turn(20)) {}
        CHECK(R.cut);
        host_game_saves(h, last_work, old);
        R.cut = 0;
        CHECK(wait_status(c, CC_CONNECTED, 30000));
        ComputeHostInfo hi19;
        for (int t = 0; t < 30000; t += turn(20)) { compute_host_info(h, &hi19); if (hi19.dirty && hi19.ready) break; }
        CHECK(hi19.dirty);                                   /* the compute knows the headset did not take it */
        CHECK(is_game(last_work, old));                      /* and the game's save was not lost under the upload */
        CHECK(is_game(hs, pc));                              /* nor written to the headset without asking */
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }
s20:
    printf("20. a reconnect with the same save starts nothing again, a newer save on the headset does\n");
    {
        char hs20[600], p[900];
        snprintf(hs20, sizeof hs20, "%s/quiet/save", ROOT);
        Game first = {700, 1800100000, 0x21}, newer = {900, 1800100500, 0x22};
        write_save(hs20, first);
        c = mk_client("quiet", 300);
        CHECK(join(c, CC_CONNECTED));
        CHECK(wait_game(last_work, first, 3000));
        snprintf(p, sizeof p, "%s/save_0/1.screenshot", last_work);
        FILE *f = fopen(p, "wb");                            /* the game's empty thumbnail: the headset never gets it */
        CHECK(f != NULL);
        if (f) fclose(f);
        for (int round = 0; round <= 1; round++) {
            R.cut = 1;
            CHECK(wait_status(c, CC_LOST, 9000));
            CHECK(wait_gone(h));
            if (round) write_save(hs20, newer);
            R.cut = 0;
            merged[0] = 0;
            CHECK(join(c, CC_CONNECTED));
            CHECK(!strcmp(merged, round ? "changed" : "same"));
            CHECK(wait_game(last_work, round ? newer : first, 3000));
        }
        compute_client_stop(c);
        CHECK(wait_gone(h));
    }
s21:
    printf("21. the headset answers the computer's question; keeping the computer's game undoes the mirror, loading puts the headset's save back\n");
    {
        char hs21[600];
        snprintf(hs21, sizeof hs21, "%s/asked/save", ROOT);
        Game pcg = {500, 1800200000, 0x31}, mine = {800, 1800200500, 0x32}, autosaved = {600, 1800200600, 0x33};
        write_save(hs21, pcg);
        c = mk_client("asked", 400);
        CHECK(join(c, CC_CONNECTED));
        compute_client_disconnect(c);
        CHECK(wait_status(c, CC_IDLE, 10000));
        CHECK(wait_gone(h));
        for (int take = 0; take <= 1; take++) {
            write_save(hs21, mine);
            CHECK(join(c, CC_CONNECTED));
            CHECK(!strcmp(merged, "changed") && wait_game(last_work, mine, 3000));
            ComputeStatus st;
            answered[0] = 0;
            for (int t = 0; t < 3000 * SLOW; t += turn(100)) { compute_host_notice(h, STREAM_NOTICE_ASKING); compute_client_status(c, &st); if (st.notice == STREAM_NOTICE_ASKING) break; }
            CHECK(st.notice == STREAM_NOTICE_ASKING);
            compute_client_answer_switch(c, take);
            for (int t = 0; t < 3000 * SLOW && !answered[0]; t += turn(20)) {}
            CHECK(!strcmp(answered, take ? "yes" : "no"));
            compute_client_status(c, &st);
            CHECK(!st.notice);                              /* answered: the question is gone from the headset */
            if (take) write_save(last_work, autosaved);     /* the game saved by itself while the question was open */
            compute_host_switch_answer(h, take);
            CHECK(is_game(last_work, take ? mine : pcg));
            CHECK(is_game(hs21, mine));                     /* the headset's save is as it was, either way */
            compute_client_disconnect(c);
            CHECK(wait_status(c, CC_IDLE, 10000));
            CHECK(wait_gone(h));
            if (!take) { write_save(hs21, pcg); CHECK(join(c, CC_CONNECTED)); compute_client_disconnect(c); CHECK(wait_status(c, CC_IDLE, 10000)); CHECK(wait_gone(h)); }
        }
        compute_client_stop(c);
    }
done:
    compute_host_stop(h);
    R.stop = 1;
    ns_thread_join(&R.th);
    printf("test_savesync_session: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
