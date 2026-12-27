// See kat_link.h.
#include "kat_link.h"

#include <math.h>
#include <stdarg.h>

#include "../stream/net_shim.h"

#define KL_MAGIC 0x4d545353u   // "SSTM"
#define KL_VERSION 1
enum { KL_HELLO = 1, KL_STATE = 2 };
enum { F_CONNECTED = 1, F_STREAMING = 2, F_IDLE = 4, F_HEADING = 8, F_RECENTER = 16 };
#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t version, kind, who, flags /* 1 sure, 2 take */; uint64_t id; char want[16]; } Hello;
typedef struct {
    uint32_t magic; uint8_t version, kind, flags, nd;
    uint64_t id, session;      // the headset it is for / this start of the PC program
    uint32_t seq;
    float speed, heading;
    char serial[16], other[24];
    struct { char serial[16]; uint8_t busy; } dev[KL_DEVS];
} State;
#pragma pack(pop)

static uint64_t rnd(const void *salt) {
    uint64_t x = ns_now_us() ^ (uint64_t)(uintptr_t)salt * 0x9E3779B97F4A7C15ull ^ ns_unix_s() << 32;
    x ^= x >> 33, x *= 0xff51afd7ed558ccdull, x ^= x >> 33, x *= 0xc4ceb9fe1a85ec53ull, x ^= x >> 33;
    return x ? x : 1;
}
static bool lan(const struct sockaddr_in *a) {   // a home network's address (or this machine's): nobody else gets an answer
    const uint32_t ip = ntohl(a->sin_addr.s_addr);
    return ip >> 24 == 127 || ip >> 24 == 10 || ip >> 20 == 0xac1 || ip >> 16 == 0xc0a8 || ip >> 16 == 0xa9fe || ip >> 22 == 0x191;   // (the last: 100.64/10, Tailscale)
}
static void text(char *out, size_t cap, const char *in, size_t n) {   // a fixed field from the wire: ended, printable
    size_t k = 0;
    for (; k < n && k + 1 < cap && in[k]; k++) out[k] = in[k] >= 32 && in[k] < 127 ? in[k] : '?';
    out[k] = 0;
}

// ---------------------------------------------------------------- the headset
struct KlClient {
    ns_sock s;
    struct sockaddr_in to, pc;     // where to look / who answers
    uint64_t id, session, heard, said, opened;
    uint32_t seq;
    bool have, take;
    int who; bool sure; char want[16];
    KatState ks;
    char serial[16], other[24];
    KlDev dev[KL_DEVS]; int nd;
};
KlClient *kl_client_open(const char *host) {
    KlClient *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if ((c->s = ns_udp(0, 0)) == NS_INVALID) { free(c); return NULL; }
    char ip[64];
    snprintf(ip, sizeof ip, "%s", host ? host : "");
    char *colon = strchr(ip, ':');
    int port = colon ? atoi(colon + 1) : KL_PORT;
    if (colon) *colon = 0;
    c->to.sin_family = AF_INET, c->to.sin_port = htons((uint16_t)port);
    if (!ip[0] || inet_pton(AF_INET, ip, &c->to.sin_addr) != 1) c->to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    c->id = rnd(c);
    return c;
}
void kl_client_close(KlClient *c) { if (c) ns_close(c->s), free(c); }

static void client_state(KlClient *c, const State *p, const struct sockaddr_in *from, uint64_t now) {
    if (c->have && now - c->heard < 3000 && p->session != c->session) return;   // (a second PC: the first that answered stays, until it is silent)
    if (c->have && p->session == c->session && (int32_t)(p->seq - c->seq) <= 0) return;   // overtaken by a newer one
    c->have = true, c->session = p->session, c->seq = p->seq, c->heard = now, c->pc = *from;
    memset(&c->ks, 0, sizeof c->ks);
    c->ks.connected = p->flags & F_CONNECTED, c->ks.streaming = p->flags & F_STREAMING, c->ks.idle = p->flags & F_IDLE;
    c->ks.has_heading = p->flags & F_HEADING, c->ks.recenter = p->flags & F_RECENTER;
    c->ks.speed = isfinite(p->speed) ? fmaxf(-20.0f, fminf(20.0f, p->speed)) : 0.0f, c->ks.heading = isfinite(p->heading) ? p->heading : 0.0f;
    snprintf(c->ks.name, sizeof c->ks.name, "KAT treadmill"), snprintf(c->ks.backend, sizeof c->ks.backend, "wifi");
    text(c->serial, sizeof c->serial, p->serial, sizeof p->serial), text(c->other, sizeof c->other, p->other, sizeof p->other);
    c->nd = p->nd < KL_DEVS ? p->nd : KL_DEVS;
    for (int i = 0; i < c->nd; i++) text(c->dev[i].serial, sizeof c->dev[i].serial, p->dev[i].serial, 16), c->dev[i].busy = p->dev[i].busy != 0;
}
bool kl_client_poll(KlClient *c, uint64_t now, int who, bool sure, const char *want, KatState *out) {
    memset(out, 0, sizeof *out);
    if (!c) return false;
    if (!c->opened) c->opened = now;
    uint8_t b[512];
    struct sockaddr_in from;
    int n;
    for (int i = 0; i < 64 && (n = ns_recv(c->s, b, sizeof b, &from)) > 0; i++) {
        State p;
        if (n != (int)sizeof p) continue;
        memcpy(&p, b, sizeof p);
        if (p.magic == KL_MAGIC && p.version == KL_VERSION && p.kind == KL_STATE && p.id == c->id && lan(&from)) client_state(c, &p, &from, now);
    }
    const bool linked = c->have && now - c->heard < 3000;
    char w[16];
    snprintf(w, sizeof w, "%s", want ? want : "");
    const bool changed = who != c->who || sure != c->sure || strcmp(w, c->want) || c->take;
    const uint64_t every = linked || now - c->opened < 30000 ? 1000 : 3000;   // (no PC for a while: ask less often)
    if (!c->said || changed || now - c->said >= every) {
        c->who = who, c->sure = sure, snprintf(c->want, sizeof c->want, "%s", w);
        Hello h = {.magic = KL_MAGIC, .version = KL_VERSION, .kind = KL_HELLO, .who = (uint8_t)who, .flags = (uint8_t)((sure ? 1 : 0) | (c->take ? 2 : 0)), .id = c->id};
        memcpy(h.want, w, sizeof h.want);
        const struct sockaddr_in *to = linked ? &c->pc : &c->to;
        sendto(c->s, (const char *)&h, sizeof h, 0, (const struct sockaddr *)to, sizeof *to);   // (never waits: the input poll calls this)
        c->said = now, c->take = false;
    }
    if (!c->have || now - c->heard >= KL_GONE_MS) { c->serial[0] = c->other[0] = 0; return linked; }
    *out = c->ks;
    if (now - c->heard >= KL_HOLD_MS) out->speed = 0, out->streaming = false;   // (a hole in the Wi-Fi: the player stands rather than run on blindly)
    return true;
}
void kl_client_take(KlClient *c) { if (c) c->take = true; }
const char *kl_client_serial(const KlClient *c) { return c ? c->serial : ""; }
const char *kl_client_other(const KlClient *c) { return c ? c->other : ""; }
int kl_client_devices(const KlClient *c, KlDev *d, int max) {
    int n = c && c->have && ns_now_ms() - c->heard < 3000 ? c->nd : 0;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) d[i] = c->dev[i];
    return n;
}

// ---------------------------------------------------------------- the PC
void kl_assign(int n, const KlAsk *ask, int nd, const char serials[][16], int *out) {
    bool used[64] = {false};
    if (nd > 64) nd = 64;
    for (int i = 0; i < n; i++) out[i] = -1;
#define GIVE(i, d) (out[i] = (d), used[d] = true)
    for (int i = 0; i < n; i++)   // chosen by hand
        for (int d = 0; ask[i].want[0] && d < nd; d++) if (!used[d] && !strcmp(ask[i].want, serials[d])) { GIVE(i, d); break; }
    for (int pass = 0; pass < 2; pass++)   // their own: the certain ones, then the others who already have it or find it free
        for (int i = 0; i < n; i++) {
            if (ask[i].want[0] || out[i] >= 0 || (pass == 0) != ask[i].sure) continue;
            if (pass && ask[i].cur >= 0 && ask[i].cur < nd && !used[ask[i].cur]) { GIVE(i, ask[i].cur); continue; }
            const char *home = kat_home(ask[i].who);
            for (int d = 0; home[0] && d < nd; d++) if (!used[d] && !strcmp(home, serials[d])) { GIVE(i, d); break; }
        }
    for (int i = 0; i < n; i++) {   // their own is unplugged or taken: the one they have, else any free one
        if (ask[i].want[0] || out[i] >= 0) continue;
        if (ask[i].cur >= 0 && ask[i].cur < nd && !used[ask[i].cur]) { GIVE(i, ask[i].cur); continue; }
        for (int d = 0; d < nd; d++) if (!used[d]) { GIVE(i, d); break; }
    }
#undef GIVE
}

typedef struct { bool on, sure, take; uint64_t id, heard; struct sockaddr_in at; int who; char want[16], serial[16]; uint32_t seq; } Peer;
struct KlServer { ns_sock s; uint64_t session; Peer p[KL_CLIENTS]; void (*log)(const char *); };
static void say(KlServer *s, const char *fmt, ...) {
    if (!s->log) return;
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    s->log(b);
}
KlServer *kl_server_open(uint16_t port, void (*log)(const char *)) {
    KlServer *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    if ((s->s = ns_udp(port, 0)) == NS_INVALID) { free(s); return NULL; }
    s->session = rnd(s), s->log = log;
    return s;
}
void kl_server_close(KlServer *s) { if (s) ns_close(s->s), free(s); }
uint16_t kl_server_port(const KlServer *s) { return ns_port(s->s); }

static void server_hello(KlServer *s, const Hello *h, const struct sockaddr_in *from, uint64_t now) {
    Peer *p = NULL;
    for (int i = 0; i < KL_CLIENTS && !p; i++) if (s->p[i].on && s->p[i].id == h->id) p = &s->p[i];
    char ip[32] = "";
    inet_ntop(AF_INET, (void *)&from->sin_addr, ip, sizeof ip);
    if (!p) {
        for (int i = 0; i < KL_CLIENTS && !p; i++) if (!s->p[i].on) p = &s->p[i];
        if (!p) return;   // (four headsets already)
        memset(p, 0, sizeof *p);
        p->on = true, p->id = h->id;
        say(s, "headset %s is here, player %d%s", ip, h->who, h->flags & 1 ? "" : " (not in a co-op room)");
    } else if (p->who != h->who || p->sure != (h->flags & 1)) say(s, "headset %s is player %d now", ip, h->who);
    p->heard = now, p->at = *from, p->who = h->who == 2 ? 2 : 1, p->sure = h->flags & 1, p->take |= (h->flags & 2) != 0;
    text(p->want, sizeof p->want, h->want, sizeof h->want);
}
int kl_server_step(KlServer *s, uint64_t now, int nd, const char serials[][16], KlRead read, void *u) {
    uint8_t b[512];
    struct sockaddr_in from;
    int n;
    for (int i = 0; i < 64 && (n = ns_recv(s->s, b, sizeof b, &from)) > 0; i++) {
        Hello h;
        if (n != (int)sizeof h) continue;
        memcpy(&h, b, sizeof h);
        if (h.magic == KL_MAGIC && h.version == KL_VERSION && h.kind == KL_HELLO && h.id && lan(&from)) server_hello(s, &h, &from, now);
    }
    KlAsk ask[KL_CLIENTS];
    int at[KL_CLIENTS], got[KL_CLIENTS], k = 0;
    char ip[32];
    for (int i = 0; i < KL_CLIENTS; i++) {
        Peer *p = &s->p[i];
        if (!p->on) continue;
        if (now - p->heard >= KL_CLIENT_TIMEOUT_MS) { inet_ntop(AF_INET, (void *)&p->at.sin_addr, ip, sizeof ip); say(s, "headset %s has gone", ip); p->on = false; continue; }
        KlAsk *a = &ask[k];
        memcpy(a->want, p->want, sizeof a->want), a->who = p->who, a->sure = p->sure, a->cur = -1;
        for (int d = 0; d < nd; d++) if (p->serial[0] && !strcmp(p->serial, serials[d])) a->cur = d;
        at[k++] = i;
    }
    kl_assign(k, ask, nd, serials, got);
    for (int j = 0; j < k; j++) {
        Peer *p = &s->p[at[j]];
        const char *sn = got[j] >= 0 ? serials[got[j]] : "";
        if (strcmp(sn, p->serial)) {
            inet_ntop(AF_INET, (void *)&p->at.sin_addr, ip, sizeof ip);
            say(s, "headset %s (player %d): treadmill %s", ip, p->who, sn[0] ? sn : "none, the stick walks");
            snprintf(p->serial, sizeof p->serial, "%s", sn);
        }
        KatState ks;
        char other[48] = "";
        memset(&ks, 0, sizeof ks);
        if (sn[0]) read(u, sn, p->take, &ks, other, sizeof other);
        p->take = false;
        State o;
        memset(&o, 0, sizeof o);
        o.magic = KL_MAGIC, o.version = KL_VERSION, o.kind = KL_STATE, o.id = p->id, o.session = s->session, o.seq = ++p->seq;
        o.flags = (uint8_t)((ks.connected ? F_CONNECTED : 0) | (ks.streaming ? F_STREAMING : 0) | (ks.idle ? F_IDLE : 0) | (ks.has_heading ? F_HEADING : 0) | (ks.recenter ? F_RECENTER : 0));
        o.speed = ks.speed, o.heading = ks.heading;
        memcpy(o.serial, p->serial, sizeof o.serial), snprintf(o.other, sizeof o.other, "%.23s", other);
        o.nd = (uint8_t)(nd < KL_DEVS ? nd : KL_DEVS);
        for (int d = 0; d < o.nd; d++) {
            memcpy(o.dev[d].serial, serials[d], 16);
            for (int q = 0; q < k; q++) if (q != j && got[q] == d) o.dev[d].busy = 1;
        }
        sendto(s->s, (const char *)&o, sizeof o, 0, (const struct sockaddr *)&p->at, sizeof p->at);
    }
    return k;
}
