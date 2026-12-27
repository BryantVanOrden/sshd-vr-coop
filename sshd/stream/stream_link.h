/* The thread that keeps a session alive. It only reads the socket, answers and sends pings, hands video / input straight on, and queues everything else
 * for the writer (compute_client.c / compute_host.c's worker), which does the save's file work. So a disk or SD card that holds a write for a minute
 * never looks like a lost partner, and never holds up the game's threads that send through here. Nothing in this file may touch a file, and the link
 * thread may never take the owner's lock. Header only. */
#ifndef SSHD_STREAM_LINK_H
#define SSHD_STREAM_LINK_H
#include "net_shim.h"
#include "stream_proto.h"
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#endif

#define LINK_QUEUE 512
#define LINK_PKT 2048
#define LINK_HELD_MS 700          /* the writer has not come round for this long: it is busy with a file */
#define LINK_WAIT_EVERY_MS 900
typedef struct { struct sockaddr_in from; int n; uint64_t at_ms; uint8_t buf[LINK_PKT]; } LinkPkt;
typedef struct {
    ns_mutex mu;                  /* everything below */
    ns_mutex direct_mu;           /* held around direct(): whoever takes its receiver away waits for the call that is running */
    ns_thread th; ns_sock sock;
    volatile int stop; int started;
    uint32_t token, seq;          /* token 0: no session */
    struct sockaddr_in peer;
    uint64_t last_rx_ms, last_ping_ms;
    int latency_us;
    uint64_t waited_ms;           /* the longest a queued message sat before the writer took it, since the writer last looked */
    int send_pings;               /* the headset pings; the compute answers (and answers anyone's ping: the list's latency) */
    int answer_strangers;
    uint64_t beat_ms;             /* the writer's last round */
    uint64_t wait_ms; struct sockaddr_in wait_to;   /* the last "please wait": to whom, when */
    int timeout_ms, grace_ms;     /* the session's link timeout; after this process stood still: this long to hear the peer again */
    LinkPkt *q; int head, count;
    /* a packet of the current session: 1 = dealt with here (no files, no owner lock), 0 = for the writer */
    int (*direct)(void *ctx, const StreamHdr *h, const uint8_t *pl, size_t pn);
    void *ctx;
#ifdef _WIN32
    HANDLE bell;
#else
    pthread_cond_t bell;
#endif
} Link;

static inline void link_send_control(Link *k, const struct sockaddr_in *to, uint32_t session, int op, uint32_t a, uint32_t b, uint64_t t_ns) {
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr x;
    memset(&x, 0, sizeof x);
    x.version = STREAM_VERSION; x.type = STREAM_T_CONTROL; x.session = session; x.seq = k->seq++;
    StreamControl c = { (uint8_t)op, a, b, t_ns };
    int n = stream_pack_control(buf, sizeof buf, &x, &c);
    if (n > 0) ns_send(k->sock, buf, n, to);
}
static void link_push(Link *k, const uint8_t *buf, int n, const struct sockaddr_in *from) {
    ns_mutex_lock(&k->mu);
    if (k->count < LINK_QUEUE) {   /* (full: dropped, like any datagram; what matters is asked for again) */
        LinkPkt *p = &k->q[(k->head + k->count) % LINK_QUEUE];
        p->from = *from; p->n = n; p->at_ms = ns_now_ms(); memcpy(p->buf, buf, (size_t)n);
        k->count++;
    }
#ifdef _WIN32
    SetEvent(k->bell);
#else
    pthread_cond_signal(&k->bell);
#endif
    ns_mutex_unlock(&k->mu);
}
/* the writer: the next queued datagram, or 0 */
static inline int link_pop(Link *k, uint8_t *buf, int cap, struct sockaddr_in *from) {
    int n = 0;
    ns_mutex_lock(&k->mu);
    if (k->count) {
        LinkPkt *p = &k->q[k->head];
        n = p->n <= cap ? p->n : cap;
        memcpy(buf, p->buf, (size_t)n); *from = p->from;
        uint64_t w = ns_now_ms() - p->at_ms;
        if (w > k->waited_ms) k->waited_ms = w;
        k->head = (k->head + 1) % LINK_QUEUE; k->count--;
    }
    ns_mutex_unlock(&k->mu);
    return n;
}
/* for the log: a writer held up by the disk shows here (ms, 0 after reading) */
static inline uint64_t link_take_waited(Link *k) {
    ns_mutex_lock(&k->mu);
    uint64_t w = k->waited_ms;
    k->waited_ms = 0;
    ns_mutex_unlock(&k->mu);
    return w;
}
/* the writer, every round */
static inline void link_beat(Link *k) {
    ns_mutex_lock(&k->mu);
    k->beat_ms = ns_now_ms();
    ns_mutex_unlock(&k->mu);
}
/* "please wait" to a peer while the writer cannot answer it: whoever connects (or is connected) hears from us however slow the disk is */
static inline void link_say_wait(Link *k, const struct sockaddr_in *to, uint32_t session, uint32_t nonce) {
    ns_mutex_lock(&k->mu);
    uint64_t now = ns_now_ms();
    int due = now > k->beat_ms + LINK_HELD_MS && (now - k->wait_ms >= LINK_WAIT_EVERY_MS || to->sin_addr.s_addr != k->wait_to.sin_addr.s_addr || to->sin_port != k->wait_to.sin_port);
    if (due) k->wait_ms = now, k->wait_to = *to;
    ns_mutex_unlock(&k->mu);
    if (due) link_send_control(k, to, session, STREAM_OP_WAIT, nonce, 0, 0);
}
/* the writer: sleep until something is queued, `ms` at most */
static inline void link_wait(Link *k, int ms) {
#ifdef _WIN32
    ns_mutex_lock(&k->mu);
    int have = k->count;
    ns_mutex_unlock(&k->mu);
    if (!have) WaitForSingleObject(k->bell, (DWORD)ms);
#else
    ns_mutex_lock(&k->mu);
    if (!k->count) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += (long)ms * 1000000L;
        if (t.tv_nsec >= 1000000000L) t.tv_sec++, t.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&k->bell, &k->mu, &t);
    }
    ns_mutex_unlock(&k->mu);
#endif
}
/* this process stood still (frozen, asleep): the silence meanwhile is not the peer's */
static inline void link_grace(Link *k) {
    ns_mutex_lock(&k->mu);
    uint64_t floor = ns_now_ms() - (uint64_t)(k->timeout_ms - k->grace_ms);
    if (k->token && k->last_rx_ms < floor) k->last_rx_ms = floor;
    ns_mutex_unlock(&k->mu);
}
static inline uint64_t link_quiet_ms(Link *k) {
    ns_mutex_lock(&k->mu);
    uint64_t now = ns_now_ms(), q = k->token && now > k->last_rx_ms ? now - k->last_rx_ms : 0;
    ns_mutex_unlock(&k->mu);
    return q;
}
/* a session starts (token, address) or ends (token 0) */
static inline void link_peer(Link *k, uint32_t token, const struct sockaddr_in *peer) {
    ns_mutex_lock(&k->mu);
    k->token = token;
    if (peer) k->peer = *peer;
    k->last_rx_ms = ns_now_ms(); k->last_ping_ms = 0; k->latency_us = -1;
    ns_mutex_unlock(&k->mu);
}
/* the session's token and the peer's address, for sending from any thread: 0 = no session */
static inline uint32_t link_session(Link *k, struct sockaddr_in *peer) {
    ns_mutex_lock(&k->mu);
    uint32_t t = k->token;
    if (peer) *peer = k->peer;
    ns_mutex_unlock(&k->mu);
    return t;
}
static void *link_worker(void *p) {
    Link *k = (Link *)p;
    uint8_t buf[LINK_PKT];
    uint64_t prev = ns_now_ms();
    while (!k->stop) {
        ns_wait(k->sock, 10);
        uint64_t now = ns_now_ms();
        if (now - prev > 1000) link_grace(k);
        prev = now;
        struct sockaddr_in from;
        int n, guard = 0;
        while (guard++ < 300 && (n = ns_recv(k->sock, buf, sizeof buf, &from)) > 0) {
            StreamHdr h;
            const uint8_t *pl;
            size_t pn;
            if (stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK) continue;
            ns_mutex_lock(&k->mu);
            int mine = k->token && h.session == k->token && from.sin_addr.s_addr == k->peer.sin_addr.s_addr && from.sin_port == k->peer.sin_port;
            if (mine) k->last_rx_ms = ns_now_ms();
            uint32_t tok = k->token;
            ns_mutex_unlock(&k->mu);
            if (h.type == STREAM_T_CONTROL) {
                StreamControl c;
                if (stream_unpack_control(pl, pn, &c) != STREAM_OK) continue;
                if (c.op == STREAM_OP_PING && (mine || k->answer_strangers)) {
                    link_send_control(k, &from, mine ? tok : 0, STREAM_OP_PONG, c.a, c.b, c.t_ns);
                    if (mine && k->answer_strangers) link_say_wait(k, &from, tok, 0);
                    continue;
                }
                if (c.op == STREAM_OP_PONG && mine) {
                    ns_mutex_lock(&k->mu);
                    k->latency_us = (int)(ns_now_us() - c.t_ns);
                    ns_mutex_unlock(&k->mu);
                    continue;
                }
            }
            if (h.type == STREAM_T_HELLO && k->answer_strangers) {
                StreamHello m;
                if (stream_unpack_hello(pl, pn, &m) == STREAM_OK) link_say_wait(k, &from, 0, m.nonce);
            }
            if (mine && k->direct) {
                ns_mutex_lock(&k->direct_mu);
                int done = k->direct(k->ctx, &h, pl, pn);
                ns_mutex_unlock(&k->direct_mu);
                if (done) continue;
            }
            link_push(k, buf, n, &from);
        }
        if (k->send_pings) {
            struct sockaddr_in to;
            ns_mutex_lock(&k->mu);
            uint32_t tok = k->token;
            to = k->peer;
            int due = tok && ns_now_ms() - k->last_ping_ms >= 1000;
            if (due) k->last_ping_ms = ns_now_ms();
            ns_mutex_unlock(&k->mu);
            if (due) link_send_control(k, &to, tok, STREAM_OP_PING, 0, 0, ns_now_us());
        }
    }
    return NULL;
}
/* set send_pings / answer_strangers / timeout_ms / grace_ms / direct / ctx before; 0 = started */
static inline int link_start(Link *k, ns_sock sock) {
    ns_mutex_init(&k->mu); ns_mutex_init(&k->direct_mu);
    k->sock = sock; k->latency_us = -1; k->last_rx_ms = k->beat_ms = ns_now_ms();
    k->q = (LinkPkt *)malloc(sizeof *k->q * LINK_QUEUE);
#ifdef _WIN32
    k->bell = CreateEventA(NULL, FALSE, FALSE, NULL);
#else
    pthread_cond_init(&k->bell, NULL);
#endif
    k->started = k->q && ns_thread_create(&k->th, link_worker, k) == 0;
    return k->started ? 0 : -1;
}
static inline void link_stop(Link *k) {
    k->stop = 1;
    if (k->started) ns_thread_join(&k->th);
    free(k->q); k->q = NULL;
#ifdef _WIN32
    CloseHandle(k->bell);
#else
    pthread_cond_destroy(&k->bell);
#endif
    ns_mutex_destroy(&k->mu); ns_mutex_destroy(&k->direct_mu);
}
#endif
