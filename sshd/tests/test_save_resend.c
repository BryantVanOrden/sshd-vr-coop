/* The save exchange when packets get lost, with two save engines wired to each other in memory: no sockets, no waiting (the millisecond clock is moved
 * ahead; build with -DNS_CLOCK_SKEW). Usage: test_save_resend <scratch dir> */
#include "save_fixture.h"
#include "../stream/net_shim.h"
#include "../stream/save_sync.h"
#include "../stream/stream_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile uint64_t ns_skew_ms;
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define QN 4096
typedef struct { uint8_t b[2048]; int n; } Pkt;
typedef struct Side { Pkt *q; int head, count; uint32_t session; int done, received, status; } Side;
static int drop_done, silent;       /* lose the next N "stored"; lose everything */
static int send_to_peer(void *ctx, const uint8_t *buf, int n) {
    Side *to = (Side *)ctx;          /* (the other side's queue) */
    StreamHdr h;
    const uint8_t *pl;
    size_t pn;
    if (silent || stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK) return n;
    if (h.type == STREAM_T_SAVE_DONE && drop_done > 0) { drop_done--; return n; }
    if (to->count < QN) { Pkt *p = &to->q[(to->head + to->count++) % QN]; p->n = n; memcpy(p->b, buf, (size_t)n); }
    return n;
}
typedef struct { Side *peer, *me; } Wire;
static int wire_send(void *ctx, const uint8_t *buf, int n) { return send_to_peer(((Wire *)ctx)->peer, buf, n); }
static void on_event(void *ctx, const SaveEvent *e) {
    Side *me = ((Wire *)ctx)->me;
    if (e->ev == SAVE_EV_OFFER_DONE) me->done++, me->status = e->status;
    if (e->ev == SAVE_EV_RECEIVED) me->received++, me->status = e->status;
}
static void pump(SaveSync *s, Side *me) {
    while (me->count) {
        Pkt *p = &me->q[me->head];
        StreamHdr h;
        const uint8_t *pl;
        size_t pn;
        if (stream_hdr_unpack(p->b, (size_t)p->n, &h, &pl, &pn) == STREAM_OK) savesync_packet(s, h.type, pl, pn);
        me->head = (me->head + 1) % QN, me->count--;
    }
    savesync_tick(s);
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] : "resend_scratch";
    struct { const char *what; int drop_done, silent_ms; } cases[] = {
        {"nothing lost", 0, 0},
        {"the \"stored\" is lost once, after the files were fetched", 1, 0},
        {"lost many times over", 20, 0},
        {"the other side is frozen for 30 s before it hears the offer", 0, 30000},
    };
    for (int k = 0; k < 4; k++) {
        printf("%d. %s\n", k + 1, cases[k].what);
        char src[600], dst[600], p[900];
        snprintf(src, sizeof src, "%s/%d/src", root, k);
        snprintf(dst, sizeof dst, "%s/%d/dst", root, k);
        snprintf(p, sizeof p, "%s/save_0", src);
        savefs_mkdirs(p);
        savefs_mkdirs(dst);
        FxSlot sl[4] = {{0}, {0}, {0}, {1, 100 + (uint64_t)k, 1800000000, 4, 0x11}};
        uint8_t *f = fx_make(43, sl, 0);
        snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", src);
        fx_write(p, f, SSHD_SAVE_SIZE);
        free(f);
        Side a = {0}, b = {0};
        a.q = (Pkt *)malloc(sizeof(Pkt) * QN), b.q = (Pkt *)malloc(sizeof(Pkt) * QN);
        a.session = b.session = 7;
        Wire wa = {&b, &a}, wb = {&a, &b};
        SaveSyncCfg c;
        memset(&c, 0, sizeof c);
        c.send = wire_send, c.on_event = on_event, c.timeout_ms = 40000;
        c.ctx = &wa, c.session = &a.session;
        SaveSync *sa = savesync_new(&c);
        c.ctx = &wb, c.session = &b.session;
        snprintf(c.sink_root, sizeof c.sink_root, "%s", dst);
        SaveSync *sb = savesync_new(&c);
        drop_done = cases[k].drop_done;
        silent = cases[k].silent_ms > 0;
        CHECK(savesync_offer(sa, src, STREAM_SAVE_BASE, 0, 1) > 0);
        for (int t = 0; t < 90000 && !(a.done && b.received && !drop_done); t += 100) {
            ns_skew_ms += 100;
            if (silent && t >= cases[k].silent_ms) silent = 0;
            pump(sb, &b);
            pump(sa, &a);
        }
        CHECK(b.received == 1);                          /* stored once, however often it was offered */
        CHECK(a.done == 1 && a.status == STREAM_SAVE_OK);
        CHECK(!savesync_offering(sa));
        CHECK(drop_done == 0);
        savesync_free(sa), savesync_free(sb);
        free(a.q), free(b.q);
    }
    printf("test_save_resend: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
