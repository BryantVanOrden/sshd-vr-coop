/* test_sshd_world_xfer.c - RLE, the per-player record (build / parse / apply), the host's store, and the chunked blob transfer over a lossy, duplicating, reordering pipe. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../coop/sshd_flags.h"
#include "../coop/sshd_world_xfer.h"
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

/* ---------------- the pipe */
typedef struct { uint16_t type; uint8_t d[96]; int len; uint32_t due; bool used; } Pkt;
typedef struct { Pkt q[512]; int loss, dup, jitter, cap; uint32_t now; unsigned rng; unsigned sent, dropped; int corrupt_data_once; } Pipe;
static unsigned rnd(Pipe *p) { p->rng = p->rng * 1664525u + 1013904223u; return p->rng >> 8; }
static int inflight(Pipe *p) { int n = 0; for (int i = 0; i < 512; i++) n += p->q[i].used; return n; }
static bool pipe_send(void *u, uint16_t type, const void *d, int len) {
    Pipe *p = u;
    if (inflight(p) >= p->cap) return false;   /* the co-op link's queue is small: the sender has to wait */
    p->sent++;
    for (int copies = 1 + (int)(rnd(p) % 100 < (unsigned)p->dup); copies > 0; copies--) {
        if (rnd(p) % 100 < (unsigned)p->loss) { p->dropped++; continue; }
        for (int i = 0; i < 512; i++)
            if (!p->q[i].used) {
                Pkt *k = &p->q[i];
                k->used = true, k->type = type, k->len = len, memcpy(k->d, d, (size_t)len);
                k->due = p->now + 5 + (p->jitter ? rnd(p) % (unsigned)p->jitter : 0);
                if (p->corrupt_data_once && type == SSHD_EV_XFER_DATA && len > 20) { k->d[10] ^= 0x40; p->corrupt_data_once = 0; }
                break;
            }
    }
    return true;
}
typedef void (*Deliver)(void *u, const Pkt *k);
static void pipe_deliver(Pipe *p, Deliver f, void *u) {
    for (int i = 0; i < 512; i++)
        if (p->q[i].used && p->q[i].due <= p->now) { Pkt k = p->q[i]; p->q[i].used = false; f(u, &k); }
}

/* ---------------- one blob, tx -> rx */
typedef struct { SshdXferTx *tx; SshdXferRx *rx; Pipe fwd, back; } Link;
static void to_rx(void *u, const Pkt *k) {
    Link *l = u;
    if (k->type == SSHD_EV_XFER_HEAD) sshd_xfer_rx_on_head(l->rx, k->d, k->len, l->back.now, pipe_send, &l->back);
    else if (k->type == SSHD_EV_XFER_DATA) sshd_xfer_rx_on_data(l->rx, k->d, k->len, l->back.now, pipe_send, &l->back);
}
static void to_tx(void *u, const Pkt *k) { Link *l = u; if (k->type == SSHD_EV_XFER_ACK) sshd_xfer_tx_on_ack(l->tx, k->d, k->len); }
static void link_init(Link *l, SshdXferTx *tx, SshdXferRx *rx, int loss, int dup, int jitter, unsigned seed) {
    memset(l, 0, sizeof *l);
    l->tx = tx, l->rx = rx;
    l->fwd.loss = l->back.loss = loss, l->fwd.dup = l->back.dup = dup, l->fwd.jitter = l->back.jitter = jitter, l->fwd.cap = l->back.cap = 8;
    l->fwd.rng = seed, l->back.rng = seed * 7 + 1;
}
/* runs up to max_ms of 10 ms steps; returns the ms it took until both sides were done, or -1 */
static int link_run(Link *l, uint32_t *clock, int max_ms) {
    for (int t = 0; t < max_ms; t += 10) {
        *clock += 10, l->fwd.now = l->back.now = *clock;
        sshd_xfer_tx_tick(l->tx, *clock, pipe_send, &l->fwd);
        pipe_deliver(&l->fwd, to_rx, l);
        sshd_xfer_rx_tick(l->rx, *clock, pipe_send, &l->back);
        pipe_deliver(&l->back, to_tx, l);
        if (l->tx->done && l->rx->done) return t;
    }
    return -1;
}

static void test_rle(void) {
    uint8_t in[70000], pk[80000], out[70000];
    unsigned s = 5;
    for (int round = 0; round < 40; round++) {
        int n = round == 0 ? 0 : round == 1 ? 1 : 1 + (int)(s % 60000);
        for (int i = 0; i < n; i++) {
            s = s * 1103515245u + 12345u;
            int mode = round % 4;
            in[i] = mode == 0 ? (uint8_t)(s >> 16) : mode == 1 ? 0 : mode == 2 ? (uint8_t)((s >> 16) % 3) : (uint8_t)((i / 200) & 0xff);
        }
        int pn = sshd_rle_pack(in, n, pk, sizeof pk);
        CHECK(pn >= 0);
        int un = sshd_rle_unpack(pk, pn, out, sizeof out);
        CHECK(un == n && !memcmp(in, out, (size_t)n));
        if (round % 4 == 1 && n > 1000) CHECK(pn < n / 20);
    }
    uint8_t bad[] = {0x05, 1, 2};   /* a literal block that claims 6 bytes but holds 2 */
    CHECK(sshd_rle_unpack(bad, 3, out, sizeof out) == -1);
    uint8_t bad2[] = {0x90};
    CHECK(sshd_rle_unpack(bad2, 1, out, sizeof out) == -1);
    uint8_t big[] = {0xff, 7};   /* 131 bytes into 10 */
    CHECK(sshd_rle_unpack(big, 2, out, 10) == -1);
    CHECK(sshd_rle_pack(in, 1000, pk, 3) == -1);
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

static void test_record(void) {
    /* personal ranges never overlap the world regions and stay inside the slot */
    for (int i = 0; i < sshd_personal_range_count; i++) {
        const SshdPersonalRange *p = &sshd_personal_ranges[i];
        CHECK(p->off + p->size <= SSHD_SAVE_SLOT_DATA);
        for (int r = 0; r < sshd_save_region_count; r++) if (sshd_save_regions[r].world) CHECK(!(p->off < sshd_save_regions[r].off + sshd_save_regions[r].size && sshd_save_regions[r].off < p->off + p->size));
    }
    uint8_t *mine = mk_save(0x55, 0xA7, 0x9, 1700000000ull), *host = mk_save(0x66, 0x22, 0xb, 1700000500ull);   /* mine: files 1 and autosave; host: files 1, 2, autosave */
    uint8_t skip[SSHD_SKIP_SIZE];
    for (int i = 0; i < SSHD_SKIP_SIZE; i++) skip[i] = (uint8_t)(i * 3);
    uint8_t rec[SSHD_REC_MAX];
    int rn = sshd_record_build(mine, skip, sizeof skip, "Maya", 1, 0, rec, sizeof rec);
    CHECK(rn > 0 && rn < 4000);
    printf("record: %d bytes for 2 game files\n", rn);
    SshdRecInfo ri;
    CHECK(sshd_record_parse(rec, rn, &ri) && !strcmp(ri.name, "Maya") && ri.role == 1 && ri.slot_mask == 0x9 && ri.stamp == 1700000000ull && ri.skip_len == SSHD_SKIP_SIZE);
    /* tampering */
    uint8_t t[SSHD_REC_MAX];
    memcpy(t, rec, (size_t)rn); t[rn / 2] ^= 1;
    CHECK(!sshd_record_parse(t, rn, &ri));
    CHECK(!sshd_record_parse(rec, rn - 1, &ri));
    memcpy(t, rec, (size_t)rn); t[4] = 2;   /* another version, CRC fixed up: still refused */
    { uint32_t c = sshd_crc32(t, (size_t)rn - 4, 0); for (int i = 0; i < 4; i++) t[rn - 4 + i] = (uint8_t)(c >> (8 * i)); }
    CHECK(!sshd_record_parse(t, rn, &ri));
    memcpy(t, rec, (size_t)rn); t[44] = 0xe4, t[45] = 0x08;   /* first range moved onto the story flags (0x8e4): a record can never write the world */
    { uint32_t c = sshd_crc32(t, (size_t)rn - 4, 0); for (int i = 0; i < 4; i++) t[rn - 4 + i] = (uint8_t)(c >> (8 * i)); }
    CHECK(!sshd_record_parse(t, rn, &ri));
    CHECK(!sshd_record_parse(NULL, 0, &ri) && !sshd_record_parse(rec, 10, &ri));
    /* a save with a broken CRC / unused file contributes nothing */
    mine[SSHD_SAVE_HDR + 0 * SSHD_SAVE_SLOT_STRIDE + 0x100] ^= 1;   /* file 1 now fails its CRC */
    int rn2 = sshd_record_build(mine, NULL, 0, "Maya", 1, 0, t, sizeof t);
    CHECK(rn2 > 0 && sshd_record_parse(t, rn2, &ri) && ri.slot_mask == 0x8 && ri.skip_len == 0);
    mine[SSHD_SAVE_HDR + 0x100] ^= 1;
    uint8_t *junk = calloc(1, SSHD_SAVE_SIZE);
    CHECK(sshd_record_build(junk, NULL, 0, "x", 0, 0, t, sizeof t) == -1);
    free(junk);
    /* apply to the host's world */
    uint8_t sk2[SSHD_SKIP_SIZE];
    int skn = -1;
    int n = sshd_record_apply(host, rec, rn, sk2, &skn);
    CHECK(n == 2);   /* files 1 and autosave are in the record and used on the host; file 2 is not in the record */
    CHECK(skn == SSHD_SKIP_SIZE && !memcmp(sk2, skip, sizeof skip));
    SshdSave p;
    CHECK(sshd_save_parse(host, SSHD_SAVE_SIZE, &p) == 0 && p.slot[0].checksum_ok && p.slot[1].checksum_ok && p.slot[3].checksum_ok);
    for (int s = 0; s < 4; s++) {
        if (!((0xb >> s) & 1)) continue;
        const uint8_t *d = host + SSHD_SAVE_HDR + (size_t)s * SSHD_SAVE_SLOT_STRIDE;
        bool in_rec = (0x9 >> s) & 1;
        for (int r = 0; r < sshd_save_region_count; r++) if (sshd_save_regions[r].world) CHECK(d[sshd_save_regions[r].off] == 0x66);   /* the world stays the host's */
        for (int r = 0; r < sshd_personal_range_count; r++) CHECK(d[sshd_personal_ranges[r].off] == (in_rec ? 0xA7 : 0x22) && d[sshd_personal_ranges[r].off + sshd_personal_ranges[r].size - 1] == (in_rec ? 0xA7 : 0x22));
    }
    {   /* the file to be booted is one the record has no entry for (file 2): the player's own things go there, not the host's; a file the record has is left alone */
        uint8_t *d1 = host + SSHD_SAVE_HDR + (size_t)1 * SSHD_SAVE_SLOT_STRIDE;
        CHECK(sshd_record_fill_slot(host, rec, rn, 0) == 0);
        CHECK(sshd_record_fill_slot(host, rec, rn, 1) == 1);
        for (int r = 0; r < sshd_personal_range_count; r++) CHECK(d1[sshd_personal_ranges[r].off] == 0xA7);
        for (int r = 0; r < sshd_save_region_count; r++) if (sshd_save_regions[r].world) CHECK(d1[sshd_save_regions[r].off] == 0x66);
        CHECK(sshd_save_parse(host, SSHD_SAVE_SIZE, &p) == 0 && p.slot[1].checksum_ok);
    }
    CHECK(sshd_record_apply(host, rec, rn - 3, NULL, NULL) == -1);
    CHECK(sshd_record_apply(host, t, rn2, NULL, NULL) == 1);   /* the autosave-only record */
    free(mine), free(host);
}

static void test_store(const char *dir) {
    char p[600];
    snprintf(p, sizeof p, "%s/store", dir);
    MKD(p);
    uint8_t *a = mk_save(1, 2, 0x8, 1000), rec1[SSHD_REC_MAX], rec2[SSHD_REC_MAX], rec3[SSHD_REC_MAX];
    int n1 = sshd_record_build(a, NULL, 0, "Bob", 0, 1000, rec1, sizeof rec1), n2 = sshd_record_build(a, NULL, 0, "Bob", 0, 2000, rec2, sizeof rec2), n3 = sshd_record_build(a, NULL, 0, "Bob", 0, 1500, rec3, sizeof rec3);
    free(a);
    CHECK(n1 > 0 && n2 > 0 && n3 > 0);
    int len = 0;
    uint64_t st = 0;
    CHECK(sshd_store_get(p, "Bob", &len, &st) == NULL);
    CHECK(sshd_store_put(p, "Bob", rec1, n1) == 0);
    uint8_t *g = sshd_store_get(p, "bOB", &len, &st);   /* names are case-insensitive */
    CHECK(g && len == n1 && st == 1000 && !memcmp(g, rec1, (size_t)n1));
    free(g);
    CHECK(sshd_store_put(p, "Bob", rec2, n2) == 0);
    CHECK(sshd_store_put(p, "Bob", rec3, n3) == 1);   /* older: refused, stored one kept */
    g = sshd_store_get(p, "Bob", &len, &st);
    CHECK(g && st == 2000);
    free(g);
    CHECK(sshd_store_put(p, "Bob", rec2, n2 - 1) == -1);
    CHECK(sshd_store_put(p, "../../evil", rec2, n2) == 0);   /* a hostile name stays inside coop_players */
    char safe[200];
    sshd_store_safe_name("../../evil", safe, sizeof safe);
    CHECK(!strchr(safe, '/') && !strchr(safe, '.') && !strchr(safe, '\\'));
    sshd_store_safe_name("Bob", safe, sizeof safe);
    CHECK(!strcmp(safe, "bob"));
    sshd_store_safe_name("", safe, sizeof safe);
    CHECK(!strcmp(safe, "_"));
    snprintf(p, sizeof p, "%s/store/coop_players/bob.ts", dir);
    FILE *f = fopen(p, "rb");
    char ts[40] = {0};
    CHECK(f && fgets(ts, sizeof ts, f) && atoi(ts) == 2000);
    if (f) fclose(f);
}

static void test_transfer(void) {
    uint8_t *world = mk_save(0x66, 0x22, 0xf, 1700000000ull);
    for (int i = 0; i < 4000; i++) world[0x14F20 + (unsigned)i * 7 % 0x8A90] = (uint8_t)(i * 31);   /* some noise */
    struct { int loss, dup, jitter; const char *what; } cases[] = {{0, 0, 0, "clean"}, {20, 0, 0, "20% loss"}, {35, 20, 120, "35% loss, 20% duplicates, up to 120 ms reordering"}, {0, 0, 400, "reordering only (400 ms)"}};
    for (int c = 0; c < 4; c++) {
        SshdXferTx tx = {0};
        SshdXferRx rx = {0};
        CHECK(sshd_xfer_tx_start(&tx, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE));
        Link l;
        link_init(&l, &tx, &rx, cases[c].loss, cases[c].dup, cases[c].jitter, 42u + (unsigned)c);
        uint32_t clock = 1000;
        int ms = link_run(&l, &clock, 120000);
        int n = 0;
        bool empty;
        uint8_t *got = sshd_xfer_rx_take(&rx, &n, &empty);
        CHECK(ms >= 0 && got && n == (int)SSHD_SAVE_SIZE && !memcmp(got, world, SSHD_SAVE_SIZE));
        printf("transfer %-52s: %d chunks (%u packed bytes of %u), done in %d ms, %u sent, %u dropped, %u resent\n", cases[c].what, tx.nchunks, tx.total, (unsigned)SSHD_SAVE_SIZE, ms, l.fwd.sent, l.fwd.dropped, tx.resent);
        free(got);
        sshd_xfer_tx_free(&tx), sshd_xfer_rx_free(&rx);
    }
    /* resume: the link dies halfway, a NEW sender (the host answers the repeated request) sends the same bytes: the receiver keeps what it had */
    {
        SshdXferTx tx = {0};
        SshdXferRx rx = {0};
        sshd_xfer_tx_start(&tx, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE);
        Link l;
        link_init(&l, &tx, &rx, 10, 0, 50, 7);
        uint32_t clock = 0;
        for (int t = 0; t < 3000 && sshd_xfer_rx_progress(&rx) < 0.5f; t += 10) link_run(&l, &clock, 10);
        int have_before = rx.have;
        CHECK(have_before > 0 && !rx.done && tx.nchunks > have_before);
        sshd_xfer_tx_free(&tx);   /* the sender is gone (reconnect) */
        SshdXferTx tx2 = {0};
        sshd_xfer_tx_start(&tx2, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE);
        CHECK(tx2.id == rx.id && tx2.crc == rx.crc);
        l.tx = &tx2;
        memset(&l.fwd.q, 0, sizeof l.fwd.q), memset(&l.back.q, 0, sizeof l.back.q);
        unsigned sent0 = l.fwd.sent;
        int ms = link_run(&l, &clock, 60000);
        CHECK(ms >= 0 && rx.have == rx.nchunks);
        /* chunks the receiver already had were not sent again: the new sender started from its ACK */
        CHECK(tx2.resent < (uint32_t)tx2.nchunks);
        int n; bool e;
        uint8_t *got = sshd_xfer_rx_take(&rx, &n, &e);
        CHECK(got && n == (int)SSHD_SAVE_SIZE && !memcmp(got, world, SSHD_SAVE_SIZE));
        printf("resume: receiver had %d of %d chunks, the second sender needed %u sends (a fresh transfer needs about %d)\n", have_before, rx.nchunks, l.fwd.sent - sent0, rx.nchunks);
        free(got);
        sshd_xfer_tx_free(&tx2), sshd_xfer_rx_free(&rx);
    }
    /* a changed blob (the host saved meanwhile): the receiver drops its partial one and takes the new one */
    {
        SshdXferTx tx = {0};
        SshdXferRx rx = {0};
        sshd_xfer_tx_start(&tx, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE);
        Link l;
        link_init(&l, &tx, &rx, 0, 0, 0, 3);
        uint32_t clock = 0;
        for (int t = 0; t < 3000 && sshd_xfer_rx_progress(&rx) < 0.3f; t += 10) link_run(&l, &clock, 10);
        sshd_xfer_tx_free(&tx);
        world[0x14F20] ^= 0xff, world[0x14F21] ^= 0x7f;
        SshdXferTx tx2 = {0};
        sshd_xfer_tx_start(&tx2, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE);
        l.tx = &tx2;
        CHECK(link_run(&l, &clock, 60000) >= 0);
        int n; bool e;
        uint8_t *got = sshd_xfer_rx_take(&rx, &n, &e);
        CHECK(got && n == (int)SSHD_SAVE_SIZE && !memcmp(got, world, SSHD_SAVE_SIZE));
        free(got);
        sshd_xfer_tx_free(&tx2), sshd_xfer_rx_free(&rx);
    }
    /* a flipped bit inside one chunk (the link's own tag should prevent it; this is the end-to-end CRC): detected, restarted, still correct */
    {
        SshdXferTx tx = {0};
        SshdXferRx rx = {0};
        sshd_xfer_tx_start(&tx, SSHD_XK_WORLD, world, SSHD_SAVE_SIZE);
        Link l;
        link_init(&l, &tx, &rx, 0, 0, 0, 9);
        l.fwd.corrupt_data_once = 1;
        uint32_t clock = 0;
        int ms = link_run(&l, &clock, 60000);
        int n; bool e;
        uint8_t *got = sshd_xfer_rx_take(&rx, &n, &e);
        CHECK(ms >= 0 && got && !memcmp(got, world, SSHD_SAVE_SIZE));
        free(got);
        sshd_xfer_tx_free(&tx), sshd_xfer_rx_free(&rx);
    }
    /* an empty blob ("the host has nothing for you") and a tiny one */
    {
        SshdXferTx tx = {0};
        SshdXferRx rx = {0};
        sshd_xfer_tx_start(&tx, SSHD_XK_RECORD, NULL, 0);
        Link l;
        link_init(&l, &tx, &rx, 25, 0, 30, 11);
        uint32_t clock = 0;
        CHECK(link_run(&l, &clock, 20000) >= 0);
        int n = 5; bool e = false;
        CHECK(sshd_xfer_rx_take(&rx, &n, &e) == NULL && n == 0 && e);
        sshd_xfer_tx_free(&tx), sshd_xfer_rx_free(&rx);
        uint8_t small[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        sshd_xfer_tx_start(&tx, SSHD_XK_RECORD, small, sizeof small);
        link_init(&l, &tx, &rx, 25, 0, 30, 12);
        CHECK(link_run(&l, &clock, 20000) >= 0);
        uint8_t *g = sshd_xfer_rx_take(&rx, &n, &e);
        CHECK(g && n == 10 && !memcmp(g, small, 10));
        free(g);
        sshd_xfer_tx_free(&tx), sshd_xfer_rx_free(&rx);
    }
    /* hostile input to the receiver */
    {
        SshdXferRx rx = {0};
        Pipe pp = {0};
        pp.cap = 100;
        uint8_t head[12] = {1, SSHD_XK_WORLD, 1, 0, 0xff, 0xff, 0xff, 0x7f, 0, 0, 0, 0};   /* 2 GB claimed */
        CHECK(!sshd_xfer_rx_on_head(&rx, head, sizeof head, 0, pipe_send, &pp) && !rx.active);
        uint8_t h2[12] = {1, SSHD_XK_WORLD, 1, 0, 200, 0, 0, 0, 0, 0, 0, 0};
        CHECK(sshd_xfer_rx_on_head(&rx, h2, sizeof h2, 0, pipe_send, &pp) && rx.nchunks == 3);
        uint8_t d[6 + 88] = {1, SSHD_XK_WORLD, 1, 0, 9, 0};   /* chunk 9 of 3 */
        CHECK(!sshd_xfer_rx_on_data(&rx, d, sizeof d, 0, pipe_send, &pp));
        d[4] = 2;   /* the last chunk must be 24 bytes, not 88 */
        CHECK(!sshd_xfer_rx_on_data(&rx, d, sizeof d, 0, pipe_send, &pp));
        d[2] = 77;  /* another blob id */
        CHECK(!sshd_xfer_rx_on_data(&rx, d, 6 + 24, 0, pipe_send, &pp));
        sshd_xfer_rx_free(&rx);
    }
    free(world);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    test_rle();
    test_record();
    test_store(dir);
    test_transfer();
    if (argc > 2) {   /* optional: a real save file */
        int n = 0;
        uint8_t *f = sshd_file_read(argv[2], &n, 1 << 20);
        if (f && n == (int)SSHD_SAVE_SIZE) {
            uint8_t pk[SSHD_SAVE_SIZE * 2], rec[SSHD_REC_MAX];
            int pn = sshd_rle_pack(f, n, pk, sizeof pk);
            int rn = sshd_record_build(f, NULL, 0, "Real", 0, 0, rec, sizeof rec);
            printf("real save %s: %d bytes -> %d packed (%d chunks), record %d bytes\n", argv[2], n, pn, (pn + 87) / 88, rn);
            CHECK(pn > 0 && rn > 0);
        }
        free(f);
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
