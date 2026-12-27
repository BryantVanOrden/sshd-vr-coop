/* test_sshd_world_net.c - the world / record protocol between a host and a guest endpoint (sshd/coop/sshd_world_net.[ch]) over a lossy fake pipe, with real
 * files: the guest fetches the host's world + its own record into a FRESH folder and gets its items back by name; in game it uploads its record; the host
 * stores it by name; either side's save notifies the other. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../coop/sshd_flags.h"
#include "../coop/sshd_world_net.h"
#include "../stream/sshd_save.h"
#include "save_fixture.h"
#ifdef _WIN32
#include <direct.h>
#define MKD(p) _mkdir(p)
#else
#define MKD(p) mkdir((p), 0755)
#endif

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct { uint16_t type; uint8_t d[96]; int len; uint32_t due; bool used; } Pkt;
typedef struct { Pkt q[512]; int loss, jitter, cap; uint32_t now; unsigned rng; } Pipe;
static unsigned rnd(Pipe *p) { p->rng = p->rng * 1664525u + 1013904223u; return p->rng >> 8; }
static bool pipe_send(void *u, uint16_t type, const void *d, int len) {
    Pipe *p = u;
    int n = 0;
    for (int i = 0; i < 512; i++) n += p->q[i].used;
    if (n >= p->cap) return false;
    if ((type == SSHD_EV_XFER_HEAD || type == SSHD_EV_XFER_DATA || type == SSHD_EV_XFER_ACK) && rnd(p) % 100 < (unsigned)p->loss) return true;   /* (REQ / SAVED are plain events: the real link resends those itself; the blob protocol must survive loss on its own) */
    for (int i = 0; i < 512; i++)
        if (!p->q[i].used) { Pkt *k = &p->q[i]; k->used = true, k->type = type, k->len = len, memcpy(k->d, d, (size_t)len), k->due = p->now + 5 + (p->jitter ? rnd(p) % (unsigned)p->jitter : 0); break; }
    return true;
}
static void deliver(Pipe *p, SshdWorld *to) {
    for (int i = 0; i < 512; i++)
        if (p->q[i].used && p->q[i].due <= p->now) { Pkt k = p->q[i]; p->q[i].used = false; sshd_world_on_event(to, k.type, k.d, k.len, p->now); }
}
static void lg(void *u, const char *line) { printf("  [%s] %s\n", (const char *)u, line); }

static bool g_live;
typedef struct { Pipe h2g, g2h; SshdWorld *host, *guest; uint32_t clock; bool guest_up; } Rig;
static void rig_init(Rig *r, const char *hroot, const char *groot, const char *gname, int loss, int jitter) {
    memset(r, 0, sizeof *r);
    r->h2g.loss = r->g2h.loss = loss, r->h2g.jitter = r->g2h.jitter = jitter, r->h2g.cap = r->g2h.cap = 8, r->h2g.rng = 5, r->g2h.rng = 99;
    SshdWorldCfg h = {.host = true, .role = 0, .send = pipe_send, .user = &r->h2g, .log = lg};
    snprintf(h.name, sizeof h.name, "HostLink"), snprintf(h.save_root, sizeof h.save_root, "%s", hroot);
    SshdWorldCfg g = {.host = false, .role = 1, .send = pipe_send, .user = &r->g2h, .log = lg};
    snprintf(g.name, sizeof g.name, "%s", gname), snprintf(g.save_root, sizeof g.save_root, "%s", groot);
    /* the log tag lives in `user` of the log callback: use the pipe's owner */
    h.log = lg, g.log = lg;
    h.live_state = g.live_state = g_live;
    r->host = sshd_world_create(&h), r->guest = sshd_world_create(&g);
    sshd_world_set_peer(r->host, gname);
    r->guest_up = true;
}
static void rig_run(Rig *r, int ms) {
    for (int t = 0; t < ms; t += 10) {
        r->clock += 10, r->h2g.now = r->g2h.now = r->clock;
        sshd_world_tick(r->host, r->clock, true);
        sshd_world_tick(r->guest, r->clock, r->guest_up);
        deliver(&r->h2g, r->guest);
        deliver(&r->g2h, r->host);
    }
}
static void rig_free(Rig *r) { sshd_world_destroy(r->host), sshd_world_destroy(r->guest); }

static void mkdirs(const char *root) {
    char p[700];
    MKD(root);
    snprintf(p, sizeof p, "%s/save_0", root);
    MKD(p);
}
static uint8_t *mk_save(uint8_t world_fill, uint8_t personal_fill, int used_mask, uint64_t saved) {
    FxSlot s[4];
    for (int i = 0; i < 4; i++) s[i] = (FxSlot){(used_mask >> i) & 1, 100 + (uint64_t)i, saved, (uint8_t)(i + 1), 0};
    uint8_t *f = fx_make(43, s, 0x11);
    for (int i = 0; i < 4; i++) {
        if (!s[i].used) continue;
        uint8_t *d = f + SSHD_SAVE_HDR + (size_t)i * SSHD_SAVE_SLOT_STRIDE;
        for (int r = 0; r < sshd_save_region_count; r++) memset(d + sshd_save_regions[r].off, sshd_save_regions[r].world ? world_fill : personal_fill, sshd_save_regions[r].size);
        for (int r = 0; r < sshd_personal_range_count; r++) memset(d + sshd_personal_ranges[r].off, personal_fill, sshd_personal_ranges[r].size);
        sshd_save_fix_crc(f, i);
    }
    return f;
}
static void write_save(const char *root, const uint8_t *f) {
    char p[700];
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", root);
    CHECK(sshd_file_write(p, f, SSHD_SAVE_SIZE) == 0);
}
static uint8_t at(const uint8_t *f, int slot, unsigned off) { return f[SSHD_SAVE_HDR + (size_t)slot * SSHD_SAVE_SLOT_STRIDE + off]; }
/* one file of a save: the player's own things filled with `fill`, saved at `saved` */
static void one_file(uint8_t *f, int slot, uint8_t fill, uint64_t saved) {
    uint8_t *d = f + SSHD_SAVE_HDR + (size_t)slot * SSHD_SAVE_SLOT_STRIDE;
    for (int r = 0; r < sshd_personal_range_count; r++) memset(d + sshd_personal_ranges[r].off, fill, sshd_personal_ranges[r].size);
    fx_put64(d + 8, saved);
    sshd_save_fix_crc(f, slot);
}
/* "Join here": whose things are in the file that gets booted (the one the host saved last)? */
static void test_whose_things(const char *dir) {
    char G[700], how[160];
    int src = -1;
    unsigned it = sshd_personal_ranges[2].off;
    uint8_t *host = mk_save(0x66, 0x22, 0x3, 1700000000ull);
    one_file(host, 1, 0x23, 1700000900ull);   /* the host's file 2 is the newer one: it is booted */
    snprintf(G, sizeof G, "%s/whose", dir);
    mkdirs(G);
    struct { int files; int newest; uint8_t want; const char *what; } c[] = {
        {0x3, 1, 0x51, "the same file number on both: that file's things"},
        {0x1, 0, 0x50, "my game is in file 1, the host boots file 2: mine all the same"},
        {0x3, 0, 0x50, "I play file 1 and keep an old other game in file 2: not the old one's"},
        {0x2, 1, 0x51, "the host boots file 2 and mine is file 2"},
    };
    for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
        uint8_t *mine = mk_save(0x33, 0x50, c[k].files, 1690000000ull), *w = (uint8_t *)malloc(SSHD_SAVE_SIZE);
        for (int i = 0; i < 2; i++) if (c[k].files >> i & 1) one_file(mine, i, (uint8_t)(0x50 + i), i == c[k].newest ? 1690000900ull : 1690000100ull);
        memcpy(w, host, SSHD_SAVE_SIZE);
        write_save(G, mine);
        CHECK(sshd_world_compose_save(G, "Maya", 1, w, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0 && src == 2);
        if (at(w, 1, it) != c[k].want) printf("  case: %s: 0x%02x\n", c[k].what, at(w, 1, it));
        CHECK(at(w, 1, it) == c[k].want);
        /* the host changed file number for the next session (file 1 is now the newer one): still my things */
        uint8_t *h2 = (uint8_t *)malloc(SSHD_SAVE_SIZE);
        memcpy(h2, host, SSHD_SAVE_SIZE);
        one_file(h2, 0, 0x22, 1700001900ull);
        write_save(G, mine);
        CHECK(sshd_world_compose_save(G, "Maya", 1, h2, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0);
        CHECK(at(h2, 0, it) == (c[k].files == 0x3 && c[k].newest == 1 ? 0x51 : c[k].want));
        free(mine), free(w), free(h2);
    }
    /* never saved anything on this device and unknown to the host: the host's file, and it says so */
    {
        char N[700], p[800];
        snprintf(N, sizeof N, "%s/never", dir);
        mkdirs(N);
        snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", N);
        remove(p);
        uint8_t *w = (uint8_t *)malloc(SSHD_SAVE_SIZE);
        memcpy(w, host, SSHD_SAVE_SIZE);
        CHECK(sshd_world_compose_save(N, "Maya", 1, w, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0 && src == 0);
        CHECK(at(w, 1, it) == 0x23 && strstr(how, "new here"));
        free(w);
    }
    free(host);
}

/* "Join" takes the state the partner is PLAYING: host behind its file, ahead of it, never saved; no calm moment: the last save after 20 s, and said so */
/* A new game before its first save ("the opening"): nothing is handed over; a "Join" waits and goes on by itself after the save, and can be cancelled. */
static void test_opening(const char *dir) {
    char H[700], G[700], P[800];
    snprintf(H, sizeof H, "%s/open_h", dir), snprintf(G, sizeof G, "%s/open_g", dir);
    mkdirs(H), mkdirs(G);
    uint8_t *disk = mk_save(0x66, 0x22, 0, 0), *live = (uint8_t *)calloc(1, SSHD_SAVE_SLOT_DATA);   /* the title's file: nothing saved in it */
    CHECK(sshd_world_in_opening(live));
    strcpy((char *)live + 0x531C, "F405");
    CHECK(sshd_world_in_opening(live));
    strcpy((char *)live + 0x531C, "F001r");
    CHECK(!sshd_world_in_opening(live));
    write_save(H, disk);
    for (int cancel = 0; cancel < 2; cancel++) {
        g_live = true;
        Rig g;
        rig_init(&g, H, G, "Maya", 0, 0);
        strcpy((char *)live + 0x531C, "F405");
        sshd_world_set_opening(g.host, true);
        sshd_world_fetch_begin(g.guest, g.clock);
        rig_run(&g, 60000);   /* a minute: far past the wait for a calm moment */
        float prog = 0;
        CHECK(sshd_world_holding(g.host) && sshd_world_fetch_held(g.guest, g.clock) && sshd_world_fetch_state(g.guest, &prog) != SSHD_FETCH_DONE);
        CHECK(!sshd_world_offer_live(g.host, live, 0, 1800000000ull, g.clock));   /* never handed over */
        SshdWorldStats st;
        sshd_world_stats(g.host, &st);
        CHECK(st.worlds_sent == 0);
        CHECK(st.record_sends == 1);   /* a minute of asking again: the record went once */
        if (cancel) {
            sshd_world_fetch_end(g.guest);
            rig_run(&g, 8000);
            CHECK(!sshd_world_holding(g.host) && !sshd_world_live_wanted(g.host) && !sshd_world_fetch_held(g.guest, g.clock));
            sshd_world_stats(g.host, &st);
            CHECK(st.worlds_sent == 0);
        } else {
            /* the first autosave: the live file names its room; nothing else has to be pressed */
            sshd_world_set_opening(g.host, false);
            strcpy((char *)live + 0x531C, "F001r");
            rig_run(&g, 500);
            CHECK(!sshd_world_holding(g.host) && sshd_world_live_wanted(g.host));   /* still pending: the calm-moment wait starts now */
            CHECK(sshd_world_offer_live(g.host, live, 0, 1800000000ull, g.clock));
            int fs = SSHD_FETCH_IDLE;
            for (int i = 0; i < 4000 && fs != SSHD_FETCH_DONE; i++) rig_run(&g, 10), fs = sshd_world_fetch_state(g.guest, &prog);
            uint8_t *w = NULL, *rec = NULL;
            int wn = 0, rn = 0, slot = -1, their = -1;
            char why[160];
            sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
            CHECK(fs == SSHD_FETCH_DONE && w && !sshd_world_fetch_was_save(g.guest) && !sshd_world_join_plan(w, wn, -1, &slot, &their, why, sizeof why) && slot == 0);
            free(w), free(rec);
        }
        rig_free(&g);
    }
    /* two who each start a new game: nobody asks, so nothing is sent or held; and a fetch from the start screen is answered at once, never held */
    for (int ask = 0; ask < 2; ask++) {
        g_live = false;   /* (the start screen's fetch: an endpoint that is not in a game) */
        Rig g;
        rig_init(&g, H, G, "Maya", 0, 0);
        SshdWorld *host = g.host;
        SshdWorldCfg h = {.host = true, .role = 0, .send = pipe_send, .user = &g.h2g, .log = lg, .live_state = true};
        snprintf(h.name, sizeof h.name, "HostLink"), snprintf(h.save_root, sizeof h.save_root, "%s", H);
        sshd_world_destroy(host), g.host = sshd_world_create(&h);
        sshd_world_set_peer(g.host, "Maya");
        sshd_world_set_opening(g.host, true);
        if (ask) sshd_world_fetch_begin(g.guest, g.clock);
        rig_run(&g, 5000);
        SshdWorldStats st;
        sshd_world_stats(g.host, &st);
        CHECK(!sshd_world_holding(g.host) && !sshd_world_live_wanted(g.host));
        float prog = 0;
        if (ask) CHECK(st.worlds_sent == 1 && sshd_world_fetch_state(g.guest, &prog) == SSHD_FETCH_DONE);
        else CHECK(st.worlds_sent == 0 && !sshd_world_fetch_held(g.guest, g.clock));
        rig_free(&g);
    }
    snprintf(P, sizeof P, "%s/save_0/wiiking2.sav", H);
    remove(P);
    free(disk), free(live);
    g_live = false;
}

static void test_live_state(const char *dir) {
    char H[700], G[700], P[800];
    snprintf(H, sizeof H, "%s/live_h", dir), snprintf(G, sizeof G, "%s/live_g", dir);
    mkdirs(H), mkdirs(G);
    g_live = true;
    unsigned world = sshd_save_regions[0].off;
    uint8_t *disk = mk_save(0x66, 0x22, 0x3, 1700000500ull), *live = (uint8_t *)malloc(SSHD_SAVE_SLOT_DATA);
    struct { uint8_t played; int slot, used; const char *what; } c[] = {
        {0x41, 0, 3, "host behind its file (the file is at 43, it plays 41)"},
        {0x77, 1, 3, "host ahead of its file"},
        {0x55, 2, 0, "host never saved this file"},
        {0, 0, 3, "no calm moment"},
    };
    for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
        if (!c[k].used) { free(disk); disk = mk_save(0x66, 0x22, 0, 0); }
        write_save(H, disk);
        memcpy(live, disk + SSHD_SAVE_HDR + (size_t)c[k].slot * SSHD_SAVE_SLOT_STRIDE, SSHD_SAVE_SLOT_DATA);
        for (int r = 0; r < sshd_save_region_count; r++) memset(live + sshd_save_regions[r].off, c[k].played, sshd_save_regions[r].size);
        strcpy((char *)live + 0x531C, "F000");
        Rig g;
        rig_init(&g, H, G, "Maya", 0, 0);
        sshd_world_fetch_begin(g.guest, g.clock);
        float prog = 0;
        int st = SSHD_FETCH_IDLE, i;
        for (i = 0; i < 4000 && st != SSHD_FETCH_DONE; i++) {
            rig_run(&g, 10);
            if (c[k].played && i == 500) CHECK(sshd_world_live_wanted(g.host) && sshd_world_offer_live(g.host, live, c[k].slot, 1800000000ull, g.clock));
            st = sshd_world_fetch_state(g.guest, &prog);
        }
        uint8_t *w = NULL, *rec = NULL;
        int wn = 0, rn = 0, slot = -1, their = -1;
        sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
        if (st != SSHD_FETCH_DONE || !w) printf("  case: %s: state %d\n", c[k].what, st);
        CHECK(st == SSHD_FETCH_DONE && w && wn == (int)SSHD_SAVE_SIZE);
        if (w && c[k].played) {
            char why[160];
            CHECK(!sshd_world_fetch_was_save(g.guest));
            CHECK(!sshd_world_join_plan(w, wn, -1, &slot, &their, why, sizeof why) && slot == c[k].slot);   /* the file being played is the one booted */
            CHECK(at(w, c[k].slot, world) == c[k].played);
            SshdSave sv;
            CHECK(!sshd_save_parse(w, (size_t)wn, &sv) && sv.slot[c[k].slot].used && sv.slot[c[k].slot].checksum_ok);
        } else if (w) {
            CHECK(sshd_world_fetch_was_save(g.guest) && g.clock >= SSHD_LIVE_WAIT_MS && !memcmp(w, disk, SSHD_SAVE_SIZE));
        }
        /* the host's own file is never written */
        snprintf(P, sizeof P, "%s/save_0/wiiking2.sav", H);
        uint8_t *after = (uint8_t *)malloc(SSHD_SAVE_SIZE + 1);
        FILE *af = fopen(P, "rb");
        size_t n = af ? fread(after, 1, SSHD_SAVE_SIZE + 1, af) : 0;
        if (af) fclose(af);
        CHECK(n == SSHD_SAVE_SIZE && !memcmp(after, disk, SSHD_SAVE_SIZE));
        free(after), free(w), free(rec);
        rig_free(&g);
    }
    /* the host has NO save file at all (a new game, never saved): the joiner still gets the game being played */
    {
        snprintf(P, sizeof P, "%s/save_0/wiiking2.sav", H);
        remove(P);
        memset(live, 0x39, SSHD_SAVE_SLOT_DATA);
        strcpy((char *)live + 0x531C, "F001r");
        Rig g;
        rig_init(&g, H, G, "Maya", 0, 0);
        sshd_world_fetch_begin(g.guest, g.clock);
        float prog = 0;
        int st = SSHD_FETCH_IDLE;
        for (int i = 0; i < 4000 && st != SSHD_FETCH_DONE; i++) {
            rig_run(&g, 10);
            if (i == 500) CHECK(sshd_world_offer_live(g.host, live, 1, 1800000000ull, g.clock));
            st = sshd_world_fetch_state(g.guest, &prog);
        }
        uint8_t *w = NULL, *rec = NULL;
        int wn = 0, rn = 0, slot = -1, their = -1;
        sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
        SshdSave sv;
        CHECK(st == SSHD_FETCH_DONE && w && wn == (int)SSHD_SAVE_SIZE && !sshd_save_parse(w, (size_t)wn, &sv));
        if (w) {
            char why[160];
            CHECK(sv.version == 43 && sv.slot[1].used && sv.slot[1].checksum_ok && sv.slot[1].uuid_copy_ok && !sv.slot[0].used && !sv.slot[2].used && !sv.slot[3].used);
            CHECK(!sshd_world_join_plan(w, wn, -1, &slot, &their, why, sizeof why) && slot == 1);
            uint8_t *c = (uint8_t *)malloc(SSHD_SAVE_SIZE);
            memcpy(c, w, SSHD_SAVE_SIZE);
            int src = -1;
            CHECK(!sshd_world_compose_save(G, "Maya", 1, c, SSHD_SAVE_SIZE, NULL, 0, &src, why, sizeof why));
            free(c);
        }
        FILE *f = fopen(P, "rb");
        CHECK(!f);   /* nothing was written for the host */
        if (f) fclose(f);
        free(w), free(rec);
        rig_free(&g);
    }
    /* before the first save the live file may name no place: never boot that */
    {
        const char *good[] = {"F000", "F405", "D003_1", "F004r", "S200", "B101", "F100_1"};
        const char *bad[] = {"", "F", "F0", "F00", "000F", "X000", "F000x1", "F000_", "f000", "abcd", "F000 "};
        for (unsigned k = 0; k < sizeof good / sizeof good[0]; k++) { strcpy((char *)live + 0x531C, good[k]); CHECK(sshd_world_place_ok(live)); }
        for (unsigned k = 0; k < sizeof bad / sizeof bad[0]; k++) { strcpy((char *)live + 0x531C, bad[k]); CHECK(!sshd_world_place_ok(live)); }
        memset(live + 0x531C, 0xA7, 32);
        CHECK(!sshd_world_place_ok(live));
        memcpy(live + 0x531C, "F000", 4);   /* a name with no end */
        CHECK(!sshd_world_place_ok(live));
        /* over the wire: no file and no place = nothing arrives ("save once first"); a file and no place = that last save, and said so */
        for (int has_file = 0; has_file < 2; has_file++) {
            snprintf(P, sizeof P, "%s/save_0/wiiking2.sav", H);
            remove(P);
            uint8_t *d2 = mk_save(0x66, 0x22, 0x3, 1700000500ull);
            if (has_file) write_save(H, d2);
            memset(live + 0x531C, 0, 32);
            strcpy((char *)live + 0x531C, "junk");
            Rig g;
            rig_init(&g, H, G, "Maya", 0, 0);
            sshd_world_fetch_begin(g.guest, g.clock);
            float prog = 0;
            int st = SSHD_FETCH_IDLE;
            for (int i = 0; i < 4000 && st != SSHD_FETCH_DONE; i++) {
                rig_run(&g, 10);
                if (i == 500) CHECK(sshd_world_offer_live(g.host, live, 0, 1800000000ull, g.clock));
                st = sshd_world_fetch_state(g.guest, &prog);
            }
            uint8_t *w = NULL, *rec = NULL;
            int wn = 0, rn = 0;
            sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
            CHECK(st == SSHD_FETCH_DONE);
            if (has_file) CHECK(w && wn == (int)SSHD_SAVE_SIZE && !memcmp(w, d2, SSHD_SAVE_SIZE) && sshd_world_fetch_was_save(g.guest));
            else CHECK(!w);
            free(w), free(rec), free(d2);
            rig_free(&g);
        }
    }
    free(disk), free(live);
    g_live = false;
}

/* the shared adventure kept on both devices: each side gets the other's save, only while they are one adventure; then the guest goes on alone from it */
static void set_step(uint8_t *f, int slot, int upto) {   /* story steps 0..upto-1 done (a real file's bits are where sshd_story_step_flags says) */
    uint8_t *d = f + SSHD_SAVE_HDR + (size_t)slot * SSHD_SAVE_SLOT_STRIDE;
    memset(d + 0x8E4, 0, 0x100);
    for (int s = 0; s < upto; s++) {
        uint16_t ids[3]; uint8_t w[3], sh[3];
        int n = sshd_story_step_flags(s, ids, w, sh);
        for (int k = 0; k < n; k++) d[0x8E4 + 2 * w[k] + (sh[k] >> 3)] |= (uint8_t)(1u << (sh[k] & 7));
    }
    sshd_save_fix_crc(f, slot);
}
static void test_keep(const char *dir) {
    char H[700], G[700], p[800], how[160];
    snprintf(H, sizeof H, "%s/keep_h", dir), snprintf(G, sizeof G, "%s/keep_g", dir);
    mkdirs(H), mkdirs(G);
    for (int i = 0; i < 2; i++) { snprintf(p, sizeof p, "%s/coop_shared/info.txt", i ? G : H), remove(p); snprintf(p, sizeof p, "%s/coop_shared/world.sav", i ? G : H), remove(p); }
    uint8_t *h = mk_save(0x66, 0x22, 0x1, 1700000000ull), *g = mk_save(0x33, 0x50, 0x1, 1690000000ull);
    set_step(h, 0, 3), set_step(g, 0, 3);
    write_save(H, h), write_save(G, g);
    Rig r;
    SshdWorldStats sh, sg;
    SshdKeepInfo k;
    rig_init(&r, H, G, "Maya", 15, 40);
    sshd_world_set_peer(r.guest, "HostLink");
    rig_run(&r, 5000);
    CHECK(!sshd_keep_info(G, &k) && !sshd_keep_info(H, &k));   /* not known to be one adventure: nothing is kept */
    sshd_world_set_keep(r.host, 0xabcull), sshd_world_set_keep(r.guest, 0xabcull);
    rig_run(&r, 30000);
    CHECK(sshd_keep_info(G, &k) && k.mark == 0xabcull && !strcmp(k.partner, "HostLink") && k.slot == 0 && k.their_step == k.my_step && !sshd_keep_is_further(&k));
    CHECK(sshd_keep_info(H, &k) && !strcmp(k.partner, "Maya"));
    /* the host plays on and saves: the guest has it without asking for anything; two saves in a row are one transfer more at most */
    set_step(h, 0, 6), write_save(H, h);
    sshd_world_local_saved(r.host, r.clock), rig_run(&r, 1000), sshd_world_local_saved(r.host, r.clock);
    rig_run(&r, 70000);
    CHECK(sshd_keep_info(G, &k) && k.their_step > k.my_step && sshd_keep_is_further(&k));
    sshd_world_stats(r.host, &sh), sshd_world_stats(r.guest, &sg);
    CHECK(sh.keeps_sent == 2 && sg.keeps_stored == 2);   /* (the same file is not sent again) */
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", G);
    int n = 0, slot = -1;
    uint8_t *now = sshd_file_read(p, &n, SSHD_SAVE_SIZE + 10);
    CHECK(now && n == (int)SSHD_SAVE_SIZE && !memcmp(now, g, SSHD_SAVE_SIZE));   /* her own game: untouched */
    free(now);
    rig_free(&r);
    /* alone: the host's world, her own things, the old file kept */
    CHECK(sshd_keep_use(G, "Maya", 1, &slot, how, sizeof how) == 0 && slot == 0);
    now = sshd_file_read(p, &n, SSHD_SAVE_SIZE + 10);
    unsigned it = sshd_personal_ranges[2].off;
    CHECK(now && at(now, 0, it) == 0x50 && sshd_story_step_of_slot(now + SSHD_SAVE_HDR) == k.their_step);
    free(now);
    CHECK(sshd_keep_info(G, &k) && !sshd_keep_is_further(&k));   /* not offered again */
    strcat(p, ".before-fetch");
    now = sshd_file_read(p, &n, SSHD_SAVE_SIZE + 10);
    CHECK(now && !memcmp(now, g, SSHD_SAVE_SIZE));
    free(now);
    /* the item note */
    int16_t a[SSHD_KEEP_ITEMS], b[SSHD_KEEP_ITEMS];
    uint64_t m = 0;
    for (int i = 0; i < SSHD_KEEP_ITEMS; i++) a[i] = -1;
    a[112] = 2, a[116] = 0, a[511] = 7;
    CHECK(sshd_keep_items_write(G, 0xfedcba9876543210ull, a) && sshd_keep_items_read(G, &m, b) && m == 0xfedcba9876543210ull && !memcmp(a, b, sizeof a));
    CHECK(!sshd_keep_items_read(H, &m, b) && b[112] == -1);
    free(h), free(g);
}
int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    test_whose_things(dir);
    test_keep(dir);
    test_opening(dir);
    test_live_state(dir);
    char H[600], G1[600], G2[600], G3[600];
    snprintf(H, sizeof H, "%s/host", dir), snprintf(G1, sizeof G1, "%s/guest1", dir), snprintf(G2, sizeof G2, "%s/guest2", dir), snprintf(G3, sizeof G3, "%s/guest3", dir);
    mkdirs(H), mkdirs(G1), mkdirs(G2), mkdirs(G3);
    uint8_t *host = mk_save(0x66, 0x22, 0xb, 1700000500ull);   /* the host's world: files 1, 2, autosave */
    write_save(H, host);
    uint8_t *mine = mk_save(0x55, 0xA7, 0x8, 1700000200ull);   /* Maya's own save from earlier play: autosave */
    write_save(G1, mine);

    for (int loss = 0; loss <= 30; loss += 30) {
        printf("--- loss %d%%\n", loss);
        write_save(G1, mine);
        char hroot[600];
        snprintf(hroot, sizeof hroot, "%s/host_l%d", dir, loss);
        mkdirs(hroot);
        write_save(hroot, host);
        /* 1. in game: Maya connects and her record reaches the host's store, under her name */
        Rig r;
        rig_init(&r, hroot, G1, "Maya", loss, loss ? 60 : 0);
        rig_run(&r, 8000);
        SshdWorldStats hs, gs;
        sshd_world_stats(r.host, &hs), sshd_world_stats(r.guest, &gs);
        CHECK(hs.records_stored == 1 && gs.uploads == 1);
        int n = 0;
        uint64_t stamp = 0;
        uint8_t *stored = sshd_store_get(hroot, "maya", &n, &stamp);
        CHECK(stored && stamp == 1700000200ull);
        free(stored);
        rig_run(&r, 31000);   /* nothing changed in 30 s: no second upload */
        sshd_world_stats(r.guest, &gs);
        CHECK(gs.uploads == 1);
        /* 2. Maya's game saves (her items changed): the host is told, the new record is uploaded at once */
        uint8_t *mine2 = mk_save(0x55, 0xB8, 0x8, 1700000900ull);
        write_save(G1, mine2);
        sshd_world_local_saved(r.guest, r.clock);
        rig_run(&r, 8000);
        sshd_world_stats(r.host, &hs), sshd_world_stats(r.guest, &gs);
        CHECK(hs.saved_rx == 1 && gs.uploads == 2 && hs.records_stored == 2 && hs.last_stored_stamp == 1700000900ull);
        /* 3. the host saves: the guest is told (its record is already current: nothing new to send, but it knows) */
        sshd_world_local_saved(r.host, r.clock);
        rig_run(&r, 4000);
        sshd_world_stats(r.guest, &gs);
        CHECK(gs.saved_rx == 1 && gs.uploads == 2);
        rig_free(&r);

        /* 4. Maya reinstalls / uses a FRESH folder: fetch the world and her record by name */
        Rig f;
        char gf[600];
        snprintf(gf, sizeof gf, "%s/fresh_l%d", dir, loss);
        mkdirs(gf);
        rig_init(&f, hroot, gf, "Maya", loss, loss ? 60 : 0);
        sshd_world_fetch_begin(f.guest, f.clock);
        float prog = 0;
        int st = SSHD_FETCH_IDLE;
        for (int i = 0; i < 3000 && st != SSHD_FETCH_DONE; i++) { rig_run(&f, 10); st = sshd_world_fetch_state(f.guest, &prog); }
        CHECK(st == SSHD_FETCH_DONE && prog >= 0.99f);
        uint8_t *w = NULL, *rec = NULL;
        int wn = 0, rn = 0;
        sshd_world_fetch_result(f.guest, &w, &wn, &rec, &rn);
        CHECK(w && wn == (int)SSHD_SAVE_SIZE && !memcmp(w, host, SSHD_SAVE_SIZE));
        CHECK(rec && rn > 0);
        if (w && rec) {
            CHECK(sshd_record_apply(w, rec, rn, NULL, NULL) == 1);   /* the host has files 1, 2, autosave; Maya's record has the autosave */
            CHECK(at(w, 3, sshd_personal_ranges[2].off) == 0xB8);   /* her item flags are back (the NEWER record), by name */
            CHECK(at(w, 3, sshd_save_regions[0].off) == 0x66);      /* the world is the host's */
            CHECK(at(w, 0, sshd_personal_ranges[2].off) == 0x22);   /* a file she never had keeps the host's */
        }
        free(w), free(rec);
        rig_free(&f);

        /* 5. a name the host does not know: world yes, no record */
        Rig g;
        rig_init(&g, hroot, G3, "Newbie", loss, 0);
        sshd_world_fetch_begin(g.guest, g.clock);
        st = SSHD_FETCH_IDLE;
        for (int i = 0; i < 3000 && st != SSHD_FETCH_DONE; i++) { rig_run(&g, 10); st = sshd_world_fetch_state(g.guest, &prog); }
        sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
        CHECK(st == SSHD_FETCH_DONE && w && !memcmp(w, host, SSHD_SAVE_SIZE) && !rec);
        free(w);
        rig_free(&g);
        free(mine2);
    }

    /* 6. a host with no save yet: the guest still finishes, with no world */
    {
        char e[600];
        snprintf(e, sizeof e, "%s/empty_host", dir);
        mkdirs(e);
        Rig g;
        rig_init(&g, e, G3, "Maya", 10, 0);
        sshd_world_fetch_begin(g.guest, g.clock);
        int st = 0;
        float prog;
        for (int i = 0; i < 3000 && st != SSHD_FETCH_DONE; i++) { rig_run(&g, 10); st = sshd_world_fetch_state(g.guest, &prog); }
        uint8_t *w = NULL, *rec = NULL;
        int wn, rn;
        sshd_world_fetch_result(g.guest, &w, &wn, &rec, &rn);
        CHECK(st == SSHD_FETCH_DONE && !w && !rec);
        rig_free(&g);
    }
    /* 7. a guest cannot speak for another name, nor push a bad record, nor write the world */
    {
        char e[600];
        snprintf(e, sizeof e, "%s/host_evil", dir);
        mkdirs(e);
        write_save(e, host);
        Rig r;
        rig_init(&r, e, G1, "Maya", 0, 0);
        uint8_t bad[300] = {1, SSHD_XK_RECORD_UP, 5, 0, 20, 0, 0, 0, 0, 0, 0, 0};   /* announces 20 bytes: garbage, valid CRC claims aside */
        uint8_t junk[6 + 20] = {1, SSHD_XK_RECORD_UP, 5, 0, 0, 0};
        uint32_t c = sshd_crc32(junk + 6, 20, 0);
        for (int i = 0; i < 4; i++) bad[8 + i] = (uint8_t)(c >> (8 * i));
        sshd_world_on_event(r.host, SSHD_EV_XFER_HEAD, bad, 12, 1);
        sshd_world_on_event(r.host, SSHD_EV_XFER_DATA, junk, sizeof junk, 2);
        SshdWorldStats hs;
        sshd_world_stats(r.host, &hs);
        CHECK(hs.records_stored == 0 && hs.records_rejected == 1);
        CHECK(!sshd_world_on_event(r.host, 77, bad, 12, 3));
        /* a guest endpoint that never asked ignores a world blob */
        CHECK(sshd_world_on_event(r.guest, SSHD_EV_XFER_HEAD, bad, 12, 1));
        float pr;
        CHECK(sshd_world_fetch_state(r.guest, &pr) == SSHD_FETCH_IDLE);
        rig_free(&r);
    }
    /* 8. composing the guest's folder (what the start screen's fetch writes) */
    {
        char C[600], sp[700];
        snprintf(C, sizeof C, "%s/compose", dir);
        MKD(C);
        uint8_t *w1 = mk_save(0x66, 0x22, 0xb, 1700000500ull);
        uint8_t *recsrc = mk_save(0x55, 0xB8, 0x8, 1700000900ull);
        uint8_t skip[SSHD_SKIP_SIZE], rec[SSHD_REC_MAX];
        memset(skip, 0x5a, sizeof skip);
        int rn = sshd_record_build(recsrc, skip, sizeof skip, "Maya", 1, 0, rec, sizeof rec);
        char how[300];
        int src = -1;
        /* fresh folder + the host's record */
        CHECK(sshd_world_compose_save(C, "Maya", 1, w1, SSHD_SAVE_SIZE, rec, rn, &src, how, sizeof how) == 0 && src == 1);
        printf("compose: %s\n", how);
        snprintf(sp, sizeof sp, "%s/save_0/wiiking2.sav.before-fetch", C);
        int n = 0;
        uint8_t *b = sshd_file_read(sp, &n, 1 << 20);
        CHECK(!b);
        snprintf(sp, sizeof sp, "%s/save_0/wiiking2.sav", C);
        b = sshd_file_read(sp, &n, 1 << 20);
        SshdSave ps;
        CHECK(b && n == (int)SSHD_SAVE_SIZE && sshd_save_parse(b, n, &ps) == 0 && ps.slot[3].checksum_ok && ps.slot[0].checksum_ok);
        CHECK(b && at(b, 3, sshd_personal_ranges[2].off) == 0xB8 && at(b, 3, sshd_save_regions[0].off) == 0x66 && at(b, 0, sshd_personal_ranges[2].off) == 0x22);
        snprintf(sp, sizeof sp, "%s/save_0/skip.dat", C);
        int kn = 0;
        uint8_t *kb = sshd_file_read(sp, &kn, 4096);
        CHECK(kb && kn == SSHD_SKIP_SIZE && kb[0] == 0x5a);
        free(kb);
        /* a previous save in the folder that is NEWER than the host's record wins; the host's file stays the world */
        uint8_t *newer = mk_save(0x44, 0xC9, 0x8, 1700000950ull);
        write_save(C, newer);
        uint8_t *w2 = mk_save(0x66, 0x22, 0xb, 1700000500ull);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w2, SSHD_SAVE_SIZE, rec, rn, &src, how, sizeof how) == 0 && src == 2);
        free(b);
        b = sshd_file_read(sp, &n, 1 << 20);
        snprintf(sp, sizeof sp, "%s/save_0/wiiking2.sav", C);
        free(b);
        b = sshd_file_read(sp, &n, 1 << 20);
        CHECK(b && at(b, 3, sshd_personal_ranges[2].off) == 0xC9 && at(b, 3, sshd_save_regions[0].off) == 0x66);   /* items from the folder's own save, world from the host */
        snprintf(sp, sizeof sp, "%s/save_0/wiiking2.sav.before-fetch", C);
        free(b);
        b = sshd_file_read(sp, &n, 1 << 20);
        CHECK(b && at(b, 3, sshd_save_regions[0].off) == 0x44);   /* the old file is kept */
        free(b);
        /* an OLDER previous save loses to the host's record; no record and no previous file: fresh */
        uint8_t *older = mk_save(0x44, 0xD1, 0x8, 1700000100ull);
        write_save(C, older);
        uint8_t *w3 = mk_save(0x66, 0x22, 0xb, 1700000500ull);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w3, SSHD_SAVE_SIZE, rec, rn, &src, how, sizeof how) == 0 && src == 1);
        snprintf(C, sizeof C, "%s/compose_fresh", dir);
        uint8_t *w4 = mk_save(0x66, 0x22, 0xb, 1700000500ull);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w4, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0 && src == 0);
        snprintf(sp, sizeof sp, "%s/save_0/wiiking2.sav", C);
        b = sshd_file_read(sp, &n, 1 << 20);
        CHECK(b && !memcmp(b, w4, SSHD_SAVE_SIZE));
        free(b);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w4, 100, NULL, 0, &src, how, sizeof how) == -1);
        /* a second join keeps the save from before the first; a backup that cannot be written stops the join with the save as it was */
        uint8_t *w5 = mk_save(0x77, 0x33, 0xb, 1700000600ull), *w6 = mk_save(0x78, 0x34, 0xb, 1700000700ull);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w5, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w6, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == 0);
        char bp[800];
        snprintf(bp, sizeof bp, "%s/save_0/wiiking2.sav.before-fetch.2", C);
        b = sshd_file_read(bp, &n, 1 << 20);
        CHECK(b && !memcmp(b, w4, SSHD_SAVE_SIZE));
        free(b);
        snprintf(bp, sizeof bp, "%s/save_0/wiiking2.sav.before-fetch.tmp", C);
        sshd_make_dirs(bp);                      /* (the backup's temporary file cannot be opened now) */
        uint8_t *w7 = mk_save(0x79, 0x35, 0xb, 1700000800ull);
        CHECK(sshd_world_compose_save(C, "Maya", 1, w7, SSHD_SAVE_SIZE, NULL, 0, &src, how, sizeof how) == -1);
        b = sshd_file_read(sp, &n, 1 << 20);
        CHECK(b && !memcmp(b, w6, SSHD_SAVE_SIZE));
        free(b), free(w5), free(w6), free(w7);
        free(w1), free(w2), free(w3), free(w4), free(recsrc), free(newer), free(older);
    }
    /* 8. in game, the catch-up ("Join <partner> here"), both ways over the running session: the one behind asks, the partner answers with its save file; the
     * asker's own items stay (compose); afterwards both endpoints do their in-game work again and an unasked world is still refused */
    {
        char hr[600], gr[600];
        snprintf(hr, sizeof hr, "%s/join_host", dir), snprintf(gr, sizeof gr, "%s/join_guest", dir);
        mkdirs(hr), mkdirs(gr);
        uint8_t *hs = mk_save(0x31, 0x11, 0x8, 1700001000ull), *gs = mk_save(0x47, 0x99, 0x8, 1700002000ull);
        write_save(hr, hs), write_save(gr, gs);
        for (int way = 0; way < 2; way++) {   /* 0: the guest takes the host's world, 1: the host takes the guest's */
            Rig r;
            rig_init(&r, hr, gr, "Maya", 20, 30);
            rig_run(&r, 3000);                 /* in game for a while: the guest's record is in the host's store */
            SshdWorld *asker = way ? r.host : r.guest;
            const uint8_t *theirs = way ? gs : hs, *mine_before = way ? hs : gs;
            sshd_world_fetch_begin(asker, r.clock);
            int st = 0;
            float prog;
            for (int i = 0; i < 3000 && st != SSHD_FETCH_DONE; i++) { rig_run(&r, 10); st = sshd_world_fetch_state(asker, &prog); }
            uint8_t *w = NULL, *rec = NULL;
            int wn = 0, rn = 0;
            sshd_world_fetch_result(asker, &w, &wn, &rec, &rn);
            sshd_world_fetch_end(asker);
            CHECK(st == SSHD_FETCH_DONE && w && wn == (int)SSHD_SAVE_SIZE && !memcmp(w, theirs, SSHD_SAVE_SIZE));
            CHECK(way ? !rec : rec != NULL);   /* the host keeps a record of the guest; a guest keeps none of the host */
            char how[200];
            int src = -1;
            char croot[600];
            snprintf(croot, sizeof croot, "%s/join_out%d", dir, way);
            mkdirs(croot);
            write_save(croot, mine_before);
            CHECK(w && sshd_world_compose_save(croot, way ? "HostLink" : "Maya", way ? 0 : 1, w, wn, rec, rn, &src, how, sizeof how) == 0 && (src == 1 || src == 2));
            /* the composed file: the partner's world (story flags) with my own personal part (item flags), in the autosave */
            char p[700];
            snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", croot);
            int n = 0;
            uint8_t *out = sshd_file_read(p, &n, SSHD_SAVE_SIZE + 16);
            CHECK(out && n == (int)SSHD_SAVE_SIZE);
            if (out) {
                size_t slot = SSHD_SAVE_HDR + 3u * SSHD_SAVE_SLOT_STRIDE;
                CHECK(!memcmp(out + slot + 0x8e4, theirs + slot + 0x8e4, 0x100));        /* story flags: the partner's */
                CHECK(!memcmp(out + slot + 0x9e4, mine_before + slot + 0x9e4, 0x80));    /* item flags: mine */
                CHECK(memcmp(theirs + slot + 0x8e4, mine_before + slot + 0x8e4, 0x100) != 0);
            }
            /* the plan: the file saved last is the one to load; a save from before my own step is refused (never taken back) */
            if (w) {
                int slot = -1, their = -1;
                char why[200];
                CHECK(sshd_world_join_plan(w, wn, 0, &slot, &their, why, sizeof why) == 0 && slot == 3);
                CHECK(sshd_world_join_plan(w, 100, 0, &slot, &their, why, sizeof why) == -1);
                uint8_t *e2 = mk_save(0, 0, 0x9, 1700000000ull);   /* files 1 and autosave; story flags all clear = step 0 */
                uint8_t *d0 = e2 + SSHD_SAVE_HDR;
                d0[8] = 0x77, sshd_save_fix_crc(e2, 0);            /* file 1 saved later than the autosave */
                CHECK(sshd_world_join_plan(e2, (int)SSHD_SAVE_SIZE, 0, &slot, &their, why, sizeof why) == 0 && slot == 0 && their == 0);
                CHECK(sshd_world_join_plan(e2, (int)SSHD_SAVE_SIZE, 2, &slot, &their, why, sizeof why) == -2);
                d0[0x8e4 + 3] |= 0x08, d0[0x8e4 + 12] |= 0x20, sshd_save_fix_crc(e2, 0);   /* #27 and #39: step 2 */
                CHECK(sshd_world_join_plan(e2, (int)SSHD_SAVE_SIZE, 2, &slot, &their, why, sizeof why) == 0 && their == 2);
                CHECK(sshd_world_join_plan(e2, (int)SSHD_SAVE_SIZE, 3, &slot, &their, why, sizeof why) == -2);
                uint8_t *none = mk_save(0, 0, 0, 0);
                CHECK(sshd_world_join_plan(none, (int)SSHD_SAVE_SIZE, 0, &slot, &their, why, sizeof why) == -1);
                free(e2), free(none);
            }
            free(out), free(w), free(rec);
            /* afterwards: an unasked world is not taken */
            SshdWorldStats before, after;
            sshd_world_stats(r.host, &before);
            rig_run(&r, 1000);
            CHECK(sshd_world_fetch_state(asker, &prog) == SSHD_FETCH_IDLE);
            sshd_world_stats(r.host, &after);
            CHECK(after.records_rejected == before.records_rejected);
            rig_free(&r);
        }
        free(hs), free(gs);
    }
    free(host), free(mine);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
