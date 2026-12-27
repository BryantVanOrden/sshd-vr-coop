/* coop_net.c - SSHD co-op transport. See coop_net.h for the design and the credit (Savage Wind Co-op, MIT, Revivedx and contributors, via the
 * sister Breath of the Wild project's co-op layer). Plain C11; POSIX and Winsock through ../stream/net_shim.h. */
#ifdef _WIN32
#define _CRT_RAND_S
#endif
#include "coop_net.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../stream/net_shim.h"

#define LIVE_NS 5000000000ull           /* a partner heard within this is connected */
#define STATE_STALE_NS 15000000000ull   /* transport alive but no player state for this long (frozen / half-dead partner process) */
#define PEER_LIVE_NS 4000000000ull      /* a presence datagram this old is still "here" */
#define HELLO_EVERY_NS 250000000ull
#define PING_EVERY_NS 500000000ull
#define EVENT_RESEND_NS 40000000ull
#define PRES_EVERY_NS 1000000000ull
#define BUCKET_NS 2000000000ull
#define EV_Q 64
#define EV_PER_PACKET 8
#define NOTICES 32
#define PEERS 8
#define PRES_LEN 64
#define MAX_DGRAM 1200
#define POSE_MAX_FRAGS ((COOP_POSE_MAX + COOP_POSE_FRAG - 1) / COOP_POSE_FRAG)  /* 30 */

typedef struct { uint32_t id; uint16_t type, len; uint8_t data[COOP_EVENT_DATA]; } Ev;
typedef struct { bool used; CoopPeer p; uint64_t at_ns; } PeerSlot;

struct CoopNet {
    ns_mutex lock;
    ns_thread th;
    volatile int stop;
    CoopNetCfg cfg;
    char err[160];

    /* presence */
    ns_sock psock;
    uint16_t pport;
    bool pres_on, pres_paused;
    CoopPresenceInfo me;
    uint64_t pres_next;
    PeerSlot peers[PEERS];

    /* session */
    ns_sock ssock;
    int state;
    bool host;
    uint64_t k0, k1, ck0, ck1;      /* datagram key (join code), challenge key (random) */
    uint64_t session, peer_session; /* ours; the partner's (host: the guest's; guest: the host's) */
    struct sockaddr_in peer_addr;
    bool have_peer;
    bool lan_only;
    uint32_t room_id;
    int port;
    int my_role, partner_role, refuse_reason;
    char partner_name[COOP_NAME_LEN];
    uint64_t partner_device;
    uint64_t last_heard, hello_next, ping_next;
    uint64_t cookie;                /* guest: the host's challenge answer */
    bool stale;                     /* the partner answers pings but sends no player states: counted as lost until a state arrives */
    bool up;                        /* the partner is connected (host: the guest; guest: welcomed) */
    int rtt_ms;
    uint32_t seq_out, seq_in;
    bool have_in;
    uint8_t last_state[COOP_STATE_MAX];
    int last_len;
    uint32_t last_seq;
    uint64_t last_state_ns;
    uint64_t tx_state, rx_state, rx_old, rx_lost, rx_bad, rx_wrong_game;

    /* the aux channel: a second unreliable channel (enemy snapshots), every datagram queued in order, newest kept when the queue is full */
    uint8_t aux_q[COOP_AUX_Q][COOP_STATE_MAX];
    int aux_len[COOP_AUX_Q], aux_head, aux_n;
    uint32_t aux_seq_out, aux_seq_in;
    bool aux_have_in;
    /* pose messages */
    uint32_t pose_out;                          /* our message counter */
    uint32_t pose_in_id;                        /* the message being put together */
    bool pose_in_have;
    uint32_t pose_in_mask;                      /* fragments received */
    int pose_in_n, pose_in_last;                /* fragment count, length of the last one */
    uint8_t pose_buf[POSE_MAX_FRAGS * COOP_POSE_FRAG];
    uint64_t tx_pose, rx_pose, rx_pose_incomplete, tx_pose_bytes;

    /* reliable events */
    Ev outq[EV_Q];
    int out_n;
    uint32_t out_next, in_last;
    Ev inq[EV_Q];
    int in_head, in_n;
    bool ack_due;
    uint64_t ev_sent_ns;

    CoopNotice notes[NOTICES];
    int note_head, note_n;
};

/* ---------------------------------------------------------------------------------------------- little endian */
static void p16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void p64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t g64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

uint64_t coop_net_now_ns(void) { return ns_now_us() * 1000ull; }

/* ---------------------------------------------------------------------------------------------- SipHash-2-4 (as in the sister project's coop_net.c) */
static inline uint64_t rotl64(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }
#define SIPROUND do { v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32); v2 += v3; v3 = rotl64(v3, 16); \
    v3 ^= v2; v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0; v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32); } while (0)
uint64_t coop_siphash24(uint64_t k0, uint64_t k1, const uint8_t *in, size_t len) {
    uint64_t v0 = 0x736f6d6570736575ull ^ k0, v1 = 0x646f72616e646f6dull ^ k1;
    uint64_t v2 = 0x6c7967656e657261ull ^ k0, v3 = 0x7465646279746573ull ^ k1;
    size_t end = len & ~(size_t)7;
    for (size_t i = 0; i < end; i += 8) {
        uint64_t m = g64(in + i);
        v3 ^= m; SIPROUND; SIPROUND; v0 ^= m;
    }
    uint64_t b = (uint64_t)len << 56;
    for (size_t j = 0; j < (len & 7); j++) b |= (uint64_t)in[end + j] << (8 * j);
    v3 ^= b; SIPROUND; SIPROUND; v0 ^= b;
    v2 ^= 0xff; SIPROUND; SIPROUND; SIPROUND; SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

/* The datagram key from the join code: case and surrounding spaces do not matter; "" is a valid (open room) code. Stretched (about 2^20 hashes, tens of
 * ms, once per start) when there is a code, so the 40-bit generated code cannot be brute forced offline from one captured datagram. The fixed keys
 * differ from the sister project's, so the same code typed there never validates here. */
void coop_key_from_code(const char *code, uint64_t *out0, uint64_t *out1) {
    uint8_t c[64];
    size_t n = 0;
    while (code && (*code == ' ' || *code == '\t')) code++;
    for (; code && *code && n < sizeof c; code++) c[n++] = (uint8_t)(*code >= 'A' && *code <= 'Z' ? *code + 32 : *code);
    while (n && (c[n - 1] == ' ' || c[n - 1] == '\t' || c[n - 1] == '\r' || c[n - 1] == '\n')) n--;
    uint64_t k0 = coop_siphash24(0x5353484443506b30ull, 0x436f6f70536b3030ull, c, n);
    uint64_t k1 = coop_siphash24(0x5353484443506b31ull, 0x436f6f70536b3031ull, c, n);
    if (n)
        for (uint32_t i = 0; i < (1u << 20); i++) {
            uint64_t next = coop_siphash24(k0, k1, c, n);
            k1 = coop_siphash24(k1, k0, c, n) ^ i;
            k0 = next;
        }
    *out0 = k0, *out1 = k1;
}

int coop_frame_pack(uint8_t *out, int cap, const CoopHdr *h, const void *payload, int plen, uint64_t k0, uint64_t k1) {
    int n = COOP_HEADER_LEN + plen;
    if (plen < 0 || n + COOP_TAG_LEN > cap) return -1;
    p32(out, COOP_MAGIC_SESSION);
    out[4] = h->version, out[5] = h->kind;
    p16(out + 6, h->flags);
    p64(out + 8, h->session), p64(out + 16, h->echo), p32(out + 24, h->seq);
    if (plen) memcpy(out + COOP_HEADER_LEN, payload, (size_t)plen);
    p64(out + n, coop_siphash24(k0, k1, out, (size_t)n));
    return n + COOP_TAG_LEN;
}
int coop_frame_unpack(const uint8_t *in, int n, uint64_t k0, uint64_t k1, CoopHdr *h, const uint8_t **payload) {
    if (n < COOP_HEADER_LEN + COOP_TAG_LEN || n > MAX_DGRAM || g32(in) != COOP_MAGIC_SESSION) return -1;
    if (g64(in + n - COOP_TAG_LEN) != coop_siphash24(k0, k1, in, (size_t)(n - COOP_TAG_LEN))) return -1;
    h->version = in[4], h->kind = in[5], h->flags = g16(in + 6);
    h->session = g64(in + 8), h->echo = g64(in + 16), h->seq = g32(in + 24);
    *payload = in + COOP_HEADER_LEN;
    return n - COOP_HEADER_LEN - COOP_TAG_LEN;
}

/* ---------------------------------------------------------------------------------------------- names (from the sister project's coop_net.c) */
int coop_utf8_char(const char *str, int avail, uint32_t *cp) {
    const unsigned char *s = (const unsigned char *)str;
    if (avail < 1) return 0;
    uint32_t c = s[0];
    int n;
    if (c < 0x80) n = 1;
    else if (c >= 0xc2 && c <= 0xdf) n = 2, c &= 0x1f;
    else if (c >= 0xe0 && c <= 0xef) n = 3, c &= 0x0f;
    else if (c >= 0xf0 && c <= 0xf4) n = 4, c &= 0x07;
    else return 0;
    if (n > avail) return 0;
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xc0) != 0x80) return 0;
        c = c << 6 | (s[i] & 0x3fu);
    }
    if ((n == 3 && c < 0x800) || (n == 4 && (c < 0x10000 || c > 0x10ffff)) || (c >= 0xd800 && c <= 0xdfff)) return 0;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0)) return 0;
    if (cp) *cp = c;
    return n;
}
bool coop_name_ok(const char *s) {
    int i = 0;
    while (i < COOP_NAME_LEN && s[i]) {
        int n = coop_utf8_char(s + i, COOP_NAME_LEN - 1 - i, NULL);
        if (!n) return false;
        i += n;
    }
    return i < COOP_NAME_LEN;
}
void coop_name_clean(const char *name, char out[COOP_NAME_LEN]) {
    memset(out, 0, COOP_NAME_LEN);
    int k = 0;
    while (name && (*name == ' ' || *name == '\t')) name++;
    while (name && *name) {
        int avail = 0;
        while (avail < 4 && name[avail]) avail++;
        int n = coop_utf8_char(name, avail, NULL);
        const char *ch = name;
        if (n) name += n;
        else {
            ch = "?", n = 1, name++;
            while ((*name & 0xc0) == 0x80) name++;
        }
        if (k + n > COOP_NAME_LEN - 1) break;
        memcpy(out + k, ch, (size_t)n), k += n;
    }
    while (k && out[k - 1] == ' ') out[--k] = 0;
}
static bool text_ok(const char *s, size_t cap) {
    size_t n = 0;
    while (n < cap && s[n]) {
        if ((unsigned char)s[n] < 0x20 || (unsigned char)s[n] > 0x7e) return false;
        n++;
    }
    return n < cap;
}

bool coop_net_lan_address(uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 16) == 0xA9FE || (ip >> 24) == 127;
}

/* ---------------------------------------------------------------------------------------------- randomness, codes, invites */
static bool random_bytes(void *out, size_t n) {
#ifdef _WIN32
    unsigned char *p = (unsigned char *)out;
    while (n) {
        unsigned int value;
        if (rand_s(&value)) return false;
        size_t take = n < sizeof value ? n : sizeof value;
        memcpy(p, &value, take);
        p += take, n -= take;
    }
    return true;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    bool ok = fread(out, 1, n, f) == n;
    fclose(f);
    return ok;
#endif
}
static uint64_t random_u64(void) {
    uint64_t v = 0;
    if (!random_bytes(&v, sizeof v)) v = ns_now_us() * 6364136223846793005ull ^ (uint64_t)(uintptr_t)&v;
    return v ? v : 1;
}

static const char B32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";  /* Crockford: no I L O U */
static int b32_val(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c == 'I' || c == 'L') c = '1';
    if (c == 'O') c = '0';
    const char *p = c ? strchr(B32, c) : NULL;
    return p ? (int)(p - B32) : -1;
}
void coop_net_make_code(char out[COOP_CODE_LEN]) {
    uint64_t v = random_u64();
    for (int i = 0; i < 8; i++) out[i] = B32[(v >> (5 * i)) & 31];
    out[8] = 0;
}
static uint8_t crc8(const uint8_t *p, int n) {
    uint8_t c = 0x5a;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (uint8_t)((c & 0x80) ? (c << 1) ^ 0x07 : c << 1);
    }
    return c;
}
/* invite = ip(4) port(2) code(5 bytes = the 8 chars' 40 bits) crc8(1): 96 bits = 20 base32 symbols, written "SSHD-XXXX-XXXX-XXXX-XXXX-XXXX" */
bool coop_net_invite_make(uint32_t ip, uint16_t port, const char *code, char out[COOP_INVITE_LEN]) {
    uint64_t bits = 0;
    if (strlen(code) != 8) return false;
    for (int i = 0; i < 8; i++) {
        int v = b32_val(code[i]);
        if (v < 0) return false;
        bits |= (uint64_t)v << (5 * i);
    }
    uint8_t b[12];
    p32(b, ip);
    p16(b + 4, port);
    for (int i = 0; i < 5; i++) b[6 + i] = (uint8_t)(bits >> (8 * i));
    b[11] = crc8(b, 11);
    char *w = out;
    memcpy(w, "SSHD", 4), w += 4;
    for (int s = 0; s < 20; s++) {
        int bit = s * 5, v = 0;
        for (int k = 0; k < 5; k++, bit++) if (bit < 96 && (b[bit / 8] >> (bit % 8) & 1)) v |= 1 << k;
        if (s % 4 == 0) *w++ = '-';
        *w++ = B32[v];
    }
    *w = 0;
    return true;
}
bool coop_net_is_invite(const char *t) {
    while (t && (*t == ' ' || *t == '\t')) t++;
    return t && (t[0] == 'S' || t[0] == 's') && (t[1] == 'S' || t[1] == 's') && (t[2] == 'H' || t[2] == 'h') && (t[3] == 'D' || t[3] == 'd') && t[4] == '-';
}
bool coop_net_invite_parse(const char *text, uint32_t *ip, uint16_t *port, char code[COOP_CODE_LEN]) {
    if (!coop_net_is_invite(text)) return false;
    while (*text == ' ' || *text == '\t') text++;
    text += 5;
    uint8_t b[13] = {0};
    int s = 0;
    for (; *text && *text != ' ' && *text != '\r' && *text != '\n'; text++) {
        if (*text == '-') continue;
        int v = b32_val(*text);
        if (v < 0 || s >= 20) return false;
        for (int k = 0; k < 5; k++) {
            int bit = s * 5 + k;
            if ((v >> k & 1) && bit < 96) b[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
        s++;
    }
    if (s != 20 || b[11] != crc8(b, 11)) return false;
    *ip = g32(b), *port = g16(b + 4);
    uint64_t bits = 0;
    for (int i = 0; i < 5; i++) bits |= (uint64_t)b[6 + i] << (8 * i);
    for (int i = 0; i < 8; i++) code[i] = B32[(bits >> (5 * i)) & 31];
    code[8] = 0;
    return *port >= 1024;
}

/* ---------------------------------------------------------------------------------------------- sockets */
static ns_sock udp_open(uint32_t bind_ip, int port, bool reuse) {
    ns_init();
    ns_sock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == NS_INVALID) return NS_INVALID;
    int one = 1, big = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&big, sizeof big);
    if (reuse) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#ifdef SO_REUSEPORT
        setsockopt(s, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof one);
#endif
    }
    struct sockaddr_in a = ns_addr(bind_ip, (uint16_t)port);
    if (!bind_ip) a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { ns_close(s); return NS_INVALID; }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    DWORD bytes = 0; BOOL no = FALSE;   /* an ICMP "port unreachable" must not show up as a recv error */
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, NULL, 0, &bytes, NULL, NULL);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    return s;
}

static void say(CoopNet *n, const char *fmt, ...) {
    if (!n->cfg.hooks.log) return;
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    n->cfg.hooks.log(n->cfg.hooks.user, b);
}

static void note(CoopNet *n, int kind, int arg, const char *name, int role) {
    if (n->note_n == NOTICES) n->note_head = (n->note_head + 1) % NOTICES, n->note_n--;
    CoopNotice *c = &n->notes[(n->note_head + n->note_n++) % NOTICES];
    memset(c, 0, sizeof *c);
    c->kind = kind, c->arg = arg, c->role = (uint8_t)role;
    if (name) snprintf(c->name, sizeof c->name, "%s", name);
}

static int send_frame_flags(CoopNet *n, const struct sockaddr_in *to, int kind, uint64_t echo, uint32_t seq, uint16_t flags, const void *pl, int plen) {
    uint8_t w[MAX_DGRAM];
    CoopHdr h = {.version = COOP_PROTOCOL, .kind = (uint8_t)kind, .flags = flags, .session = n->session, .echo = echo, .seq = seq};
    int len = coop_frame_pack(w, sizeof w, &h, pl, plen, n->k0, n->k1);
    return len > 0 && ns_send(n->ssock, w, len, to) == 0 ? 0 : -1;
}
static int send_frame(CoopNet *n, const struct sockaddr_in *to, int kind, uint64_t echo, uint32_t seq, const void *pl, int plen) {
    return send_frame_flags(n, to, kind, echo, seq, 0, pl, plen);
}

/* ---------------------------------------------------------------------------------------------- session */
static void conn_reset_channels(CoopNet *n) {
    n->out_n = 0, n->out_next = 1, n->in_last = 0, n->in_head = n->in_n = 0, n->ack_due = false;
    n->stale = false, n->seq_out = 0, n->have_in = false, n->last_len = 0, n->last_state_ns = 0, n->rtt_ms = -1;
    n->aux_seq_out = 0, n->aux_have_in = false, n->aux_head = n->aux_n = 0;
    n->pose_out = 0, n->pose_in_have = false, n->pose_in_mask = 0;
}

static void session_close(CoopNet *n, bool bye) {
    if (n->ssock != NS_INVALID) {
        if (bye && n->have_peer && n->up) send_frame(n, &n->peer_addr, COOP_K_BYE, n->peer_session, 0, NULL, 0);
        ns_close(n->ssock);
    }
    n->ssock = NS_INVALID;
    n->state = COOP_S_OFF, n->host = false, n->up = false, n->have_peer = false, n->room_id = 0, n->port = 0;
    n->peer_session = 0, n->cookie = 0;
    conn_reset_channels(n);
}

static bool session_open(CoopNet *n, bool host, const char *code, int port, bool lan_only) {
    session_close(n, true);
    n->ssock = udp_open(n->cfg.bind_ip, host ? (port == 0 ? COOP_PORT_SESSION : port < 0 ? 0 : port) : n->cfg.guest_port, false);
    if (n->ssock == NS_INVALID) {
        snprintf(n->err, sizeof n->err, "cannot open UDP port %d", port);
        return false;
    }
    coop_key_from_code(code, &n->k0, &n->k1);
    n->ck0 = random_u64(), n->ck1 = random_u64();
    n->session = random_u64();
    n->host = host, n->lan_only = lan_only, n->port = ns_port(n->ssock);
    n->my_role = n->cfg.role < COOP_ROLE_COUNT ? n->cfg.role : COOP_ROLE_ANY;
    n->partner_role = COOP_ROLE_ANY, n->partner_name[0] = 0, n->partner_device = 0, n->refuse_reason = 0;
    n->last_heard = coop_net_now_ns();
    conn_reset_channels(n);
    n->err[0] = 0;
    return true;
}

static uint64_t cookie_for(const CoopNet *n, const struct sockaddr_in *from, uint64_t session, uint64_t bucket) {
    uint64_t d[4] = {session, bucket, (uint64_t)from->sin_addr.s_addr << 16 | from->sin_port, 0x5353};
    uint8_t b[32];
    for (int i = 0; i < 4; i++) p64(b + 8 * i, d[i]);
    return coop_siphash24(n->ck0, n->ck1, b, sizeof b);
}

static bool same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void send_refuse(CoopNet *n, const struct sockaddr_in *to, uint64_t guest_session, int reason) {
    uint8_t r = (uint8_t)reason;
    send_frame(n, to, COOP_K_REFUSE, guest_session, 0, &r, 1);
}

static void send_welcome(CoopNet *n, const struct sockaddr_in *to) {
    uint8_t w[44] = {0};
    memcpy(w, COOP_GAME_TAG, 4);
    w[4] = (uint8_t)n->partner_role, w[5] = (uint8_t)n->my_role;   /* the guest's assigned role, the host's role */
    p64(w + 8, n->cfg.device_id);
    memcpy(w + 16, n->cfg.name, COOP_NAME_LEN);
    p32(w + 40, n->room_id);
    send_frame(n, to, COOP_K_WELCOME, n->peer_session, 0, w, sizeof w);
}

/* host: HELLO from a guest. payload: game[4] build(4) role(1) pad(3) device(8) name(24) cookie(8) = 52 */
static void host_hello(CoopNet *n, const struct sockaddr_in *from, const CoopHdr *h, const uint8_t *p, int plen, uint64_t now) {
    if (plen != 52) { n->rx_bad++; return; }
    if (n->lan_only && !coop_net_lan_address(ntohl(from->sin_addr.s_addr))) return;
    uint64_t gs = h->session;
    if (!gs) return;
    if (memcmp(p, COOP_GAME_TAG, 4)) { n->rx_wrong_game++; send_refuse(n, from, gs, COOP_REFUSE_GAME); return; }
    if (h->version != COOP_PROTOCOL) { send_refuse(n, from, gs, COOP_REFUSE_VERSION); return; }
    uint32_t build = g32(p + 4);
    if (build && n->cfg.game_build && build != n->cfg.game_build) { send_refuse(n, from, gs, COOP_REFUSE_BUILD); return; }
    int want = p[8];
    if (want >= COOP_ROLE_COUNT) { n->rx_bad++; return; }
    char name[COOP_NAME_LEN];
    memcpy(name, p + 20, COOP_NAME_LEN);
    name[COOP_NAME_LEN - 1] = 0;
    if (!coop_name_ok(name) || !name[0]) snprintf(name, sizeof name, "%s", "Player");
    uint64_t device = g64(p + 12), cookie = g64(p + 44);
    bool known = n->up && n->peer_session == gs && same_addr(&n->peer_addr, from);
    if (known) { send_welcome(n, from); return; }   /* a repeated HELLO: our WELCOME was lost */

    uint64_t bucket = now / BUCKET_NS;
    uint64_t want_cookie = cookie_for(n, from, gs, bucket);
    if (!cookie || (cookie != want_cookie && (!bucket || cookie != cookie_for(n, from, gs, bucket - 1)))) {
        /* not confirmed: answer only with a CHALLENGE (smaller than the HELLO: no amplification) */
        uint8_t c[8];
        p64(c, want_cookie);
        send_frame(n, from, COOP_K_CHALLENGE, gs, 0, c, sizeof c);
        return;
    }
    /* a place: free, or the guest is silent, or it is the same address restarted */
    if (n->up && now - n->last_heard <= LIVE_NS && !same_addr(&n->peer_addr, from)) { send_refuse(n, from, gs, COOP_REFUSE_FULL); return; }
    int role = want == COOP_ROLE_ANY ? (n->my_role == COOP_ROLE_LINK ? COOP_ROLE_ZELDA : COOP_ROLE_LINK) : want;
    if (role == n->my_role) { send_refuse(n, from, gs, COOP_REFUSE_ROLE_TAKEN); return; }
    if (n->up) note(n, COOP_N_GUEST_LOST, 2, n->partner_name, n->partner_role);   /* replaced */
    conn_reset_channels(n);
    n->peer_addr = *from, n->have_peer = true, n->peer_session = gs, n->up = true;
    n->partner_role = role, n->partner_device = device, n->last_heard = now;
    memcpy(n->partner_name, name, COOP_NAME_LEN);
    n->state = COOP_S_HOSTING;
    say(n, "[coop] %s joined as %s", name, role == COOP_ROLE_LINK ? "Link" : "Zelda");
    note(n, COOP_N_GUEST_JOINED, 0, name, role);
    send_welcome(n, from);
}

static void guest_hello_send(CoopNet *n, uint64_t now) {
    uint8_t w[52] = {0};
    memcpy(w, COOP_GAME_TAG, 4);
    p32(w + 4, n->cfg.game_build);
    w[8] = (uint8_t)n->my_role;
    p64(w + 12, n->cfg.device_id);
    memcpy(w + 20, n->cfg.name, COOP_NAME_LEN);
    p64(w + 44, n->cookie);
    send_frame(n, &n->peer_addr, COOP_K_HELLO, n->peer_session, 0, w, sizeof w);
    n->hello_next = now + HELLO_EVERY_NS;
}

typedef struct { bool state; uint8_t data[COOP_STATE_MAX]; int len; uint32_t seq; int pose_len; } Deferred;  /* pose_len > 0: n->pose_buf holds a whole POSE message */

static void take_events(CoopNet *n, const uint8_t *p, int plen) {
    if (plen < 5) { n->rx_bad++; return; }
    uint32_t ack = g32(p);
    int count = p[4], off = 5;
    while (n->out_n && n->outq[0].id <= ack) memmove(&n->outq[0], &n->outq[1], (size_t)(--n->out_n) * sizeof n->outq[0]);
    for (int i = 0; i < count && i < EV_PER_PACKET; i++) {
        if (off + 8 > plen) { n->rx_bad++; return; }
        uint32_t id = g32(p + off);
        uint16_t type = g16(p + off + 4), len = g16(p + off + 6);
        off += 8;
        if (len > COOP_EVENT_DATA || off + len > plen) { n->rx_bad++; return; }
        if (id == n->in_last + 1 && n->in_n < EV_Q) {
            Ev *e = &n->inq[(n->in_head + n->in_n++) % EV_Q];
            e->id = id, e->type = type, e->len = len;
            memcpy(e->data, p + off, len);
            n->in_last = id;
        }
        off += len;
    }
    if (count) n->ack_due = true;
}

static void gone(CoopNet *n) {   /* the partner said BYE */
    if (n->host) {
        note(n, COOP_N_GUEST_LOST, 0, n->partner_name, n->partner_role);
        n->up = false, n->have_peer = false, n->peer_session = 0;
        n->state = COOP_S_HOSTING;
        conn_reset_channels(n);
    } else {
        note(n, COOP_N_HOST_LOST, 0, n->partner_name, n->partner_role);
        n->up = false, n->state = COOP_S_LOST;
        n->hello_next = 0;
    }
}

static void handle_session(CoopNet *n, const uint8_t *w, int len, const struct sockaddr_in *from, Deferred *d) {
    CoopHdr h;
    const uint8_t *p;
    int plen = coop_frame_unpack(w, len, n->k0, n->k1, &h, &p);
    if (plen < 0) { n->rx_bad++; return; }
    uint64_t now = coop_net_now_ns();
    if (n->host) {
        if (h.kind == COOP_K_HELLO) { host_hello(n, from, &h, p, plen, now); return; }
        if (!n->have_peer || !same_addr(&n->peer_addr, from) || h.session != n->peer_session || h.echo != n->session) return;
        if (!n->up) return;
        if (n->stale && h.kind != COOP_K_STATE && h.kind != COOP_K_BYE) return;
    } else {
        if (!n->have_peer || !same_addr(&n->peer_addr, from)) return;
        if (h.kind == COOP_K_CHALLENGE && plen == 8 && h.echo == n->session) { n->cookie = g64(p); guest_hello_send(n, now); return; }
        if (h.kind == COOP_K_REFUSE && plen == 1 && h.echo == n->session) {
            n->refuse_reason = p[0], n->state = COOP_S_REFUSED, n->up = false;
            note(n, COOP_N_REFUSED, p[0], NULL, 0);
            say(n, "[coop] refused: %d", p[0]);
            return;
        }
        if (h.kind == COOP_K_WELCOME && plen == 44 && h.echo == n->session) {
            if (memcmp(p, COOP_GAME_TAG, 4)) { n->rx_wrong_game++; return; }
            if (n->stale && h.session == n->peer_session) return;   /* the same half-dead host answering: not back until it sends states */
            bool fresh = !n->up || n->peer_session != h.session;
            bool was_lost = n->state == COOP_S_LOST;
            n->peer_session = h.session;
            n->my_role = p[4] < COOP_ROLE_COUNT ? p[4] : n->my_role, n->partner_role = p[5] < COOP_ROLE_COUNT ? p[5] : COOP_ROLE_ANY;
            n->partner_device = g64(p + 8);
            memcpy(n->partner_name, p + 16, COOP_NAME_LEN);
            n->partner_name[COOP_NAME_LEN - 1] = 0;
            n->room_id = g32(p + 40);
            n->last_heard = now;
            if (fresh) {
                conn_reset_channels(n);
                note(n, was_lost ? COOP_N_HOST_BACK : COOP_N_CONNECTED, 0, n->partner_name, n->my_role);
            }
            n->up = true, n->state = COOP_S_CONNECTED;
            return;
        }
        if (h.session != n->peer_session || h.echo != n->session || !n->peer_session) return;
        if (n->stale && h.kind != COOP_K_STATE && h.kind != COOP_K_BYE) return;
        if (!n->up) {
            if (n->state != COOP_S_LOST) return;
            n->up = true, n->state = COOP_S_CONNECTED;
            note(n, COOP_N_HOST_BACK, 0, n->partner_name, n->partner_role);
        }
    }
    bool was_silent = now - n->last_heard > LIVE_NS;
    n->last_heard = now;
    if (n->stale && h.kind == COOP_K_STATE) {   /* a state at last: the partner's game is alive again */
        n->stale = false;
        if (n->host) n->state = COOP_S_HOSTING, was_silent = false, note(n, COOP_N_GUEST_BACK, 0, n->partner_name, n->partner_role);
        else n->state = COOP_S_CONNECTED, note(n, COOP_N_HOST_BACK, 0, n->partner_name, n->partner_role);
    }
    if (n->host && was_silent) note(n, COOP_N_GUEST_BACK, 0, n->partner_name, n->partner_role);
    switch (h.kind) {
    case COOP_K_STATE:
        if (plen < 1 || plen > COOP_STATE_MAX) { n->rx_bad++; break; }
        if (n->have_in && (int32_t)(h.seq - n->seq_in) <= 0) { n->rx_old++; break; }
        if (n->have_in) n->rx_lost += h.seq - n->seq_in - 1;
        n->have_in = true, n->seq_in = h.seq, n->rx_state++;
        memcpy(n->last_state, p, (size_t)plen);
        n->last_len = plen, n->last_seq = h.seq, n->last_state_ns = now;
        d->state = true, d->len = plen, d->seq = h.seq;
        memcpy(d->data, p, (size_t)plen);
        break;
    case COOP_K_AUX:
        if (plen < 1 || plen > COOP_STATE_MAX) { n->rx_bad++; break; }
        if (n->aux_have_in && (int32_t)(h.seq - n->aux_seq_in) <= 0) break;
        n->aux_have_in = true, n->aux_seq_in = h.seq;
        if (n->aux_n == COOP_AUX_Q) n->aux_head = (n->aux_head + 1) % COOP_AUX_Q, n->aux_n--;  /* full: the oldest goes */
        {
            int i = (n->aux_head + n->aux_n++) % COOP_AUX_Q;
            memcpy(n->aux_q[i], p, (size_t)plen);
            n->aux_len[i] = plen;
        }
        break;
    case COOP_K_POSE: {
        const int idx = h.flags >> 8, cnt = h.flags & 0xff;
        if (cnt < 1 || cnt > POSE_MAX_FRAGS || idx >= cnt || plen < 1 || plen > COOP_POSE_FRAG || (idx + 1 < cnt && plen != COOP_POSE_FRAG)) { n->rx_bad++; break; }
        if (n->pose_in_have && (int32_t)(h.seq - n->pose_in_id) < 0) { n->rx_old++; break; }  /* a fragment of an older message */
        if (!n->pose_in_have || h.seq != n->pose_in_id) {  /* a newer message starts: the one being put together (if any) is dropped */
            if (n->pose_in_have && n->pose_in_mask) n->rx_pose_incomplete++;
            n->pose_in_id = h.seq, n->pose_in_have = true, n->pose_in_mask = 0, n->pose_in_n = cnt;
        }
        if (cnt != n->pose_in_n) { n->rx_bad++; break; }
        memcpy(n->pose_buf + (size_t)idx * COOP_POSE_FRAG, p, (size_t)plen);
        n->pose_in_mask |= 1u << idx;
        if (idx == cnt - 1) n->pose_in_last = plen;
        if (n->pose_in_mask == (1u << cnt) - 1) {
            n->rx_pose++;
            d->pose_len = (cnt - 1) * COOP_POSE_FRAG + n->pose_in_last;
            n->pose_in_mask = 0;
        }
        break;
    }
    case COOP_K_EVENT: take_events(n, p, plen); break;
    case COOP_K_PING: if (plen == 8) send_frame(n, &n->peer_addr, COOP_K_PONG, n->peer_session, 0, p, 8); break;
    case COOP_K_PONG:
        if (plen == 8) {
            uint64_t t = g64(p), us = ns_now_us();
            if (t <= us) n->rtt_ms = (int)((us - t) / 1000);
        }
        break;
    case COOP_K_BYE: gone(n); break;
    default: break;
    }
}

static void send_events(CoopNet *n, uint64_t now) {
    if (!n->up || (!n->out_n && !n->ack_due)) return;
    if (n->out_n && now - n->ev_sent_ns < EVENT_RESEND_NS && !n->ack_due) return;
    uint8_t b[5 + EV_PER_PACKET * (8 + COOP_EVENT_DATA)];
    int off = 5, cnt = 0;
    p32(b, n->in_last);
    for (int i = 0; i < n->out_n && cnt < EV_PER_PACKET; i++, cnt++) {
        Ev *e = &n->outq[i];
        p32(b + off, e->id), p16(b + off + 4, e->type), p16(b + off + 6, e->len);
        memcpy(b + off + 8, e->data, e->len);
        off += 8 + e->len;
    }
    b[4] = (uint8_t)cnt;
    send_frame(n, &n->peer_addr, COOP_K_EVENT, n->peer_session, 0, b, off);
    n->ev_sent_ns = now, n->ack_due = false;
}

static uint64_t stale_ns(const CoopNet *n) { return n->cfg.state_stale_ms ? (uint64_t)n->cfg.state_stale_ms * 1000000ull : STATE_STALE_NS; }

static void session_timers(CoopNet *n, uint64_t now) {
    if (n->ssock == NS_INVALID) return;
    if (n->host) {
        if (n->up && now - n->last_heard > LIVE_NS && n->state == COOP_S_HOSTING) {
            note(n, COOP_N_GUEST_LOST, 1, n->partner_name, n->partner_role);
            n->state = COOP_S_LOST;   /* the slot is kept until the guest is back or another one is let in */
        }
        if (n->state == COOP_S_LOST && n->up && !n->stale && now - n->last_heard <= LIVE_NS) n->state = COOP_S_HOSTING;
        if (n->up && !n->stale && n->state == COOP_S_HOSTING && n->have_in && now - n->last_state_ns > stale_ns(n)) {
            n->stale = true, n->state = COOP_S_LOST;
            note(n, COOP_N_GUEST_LOST, 3, n->partner_name, n->partner_role);
        }
    } else {
        if (n->state == COOP_S_JOINING && now >= n->hello_next) guest_hello_send(n, now);
        if (n->state == COOP_S_CONNECTED && now - n->last_heard > LIVE_NS) {
            n->state = COOP_S_LOST, n->up = false;
            note(n, COOP_N_HOST_LOST, 1, n->partner_name, n->partner_role);
            n->hello_next = now;
        }
        if (n->up && !n->stale && n->state == COOP_S_CONNECTED && n->have_in && now - n->last_state_ns > stale_ns(n)) {
            n->stale = true, n->state = COOP_S_LOST;   /* (up stays true: our states still go out, so the partner can come back) */
            note(n, COOP_N_HOST_LOST, 3, n->partner_name, n->partner_role);
            n->hello_next = now;
        }
        if (n->state == COOP_S_LOST && now >= n->hello_next) { guest_hello_send(n, now); n->hello_next = now + 1000000000ull; }
    }
    if (n->up && n->have_peer && now >= n->ping_next) {
        uint8_t t[8];
        p64(t, ns_now_us());
        send_frame(n, &n->peer_addr, COOP_K_PING, n->peer_session, 0, t, 8);
        n->ping_next = now + PING_EVERY_NS;
    }
    send_events(n, now);
}

/* ---------------------------------------------------------------------------------------------- presence */
static void presence_flags(CoopNet *n, uint8_t *flags, uint16_t *port, uint32_t *room) {
    *flags = 0, *port = 0, *room = 0;
    if (n->ssock == NS_INVALID) return;
    if (n->host) {
        *flags |= COOP_PRES_HOSTING | COOP_PRES_IN_WORLD;
        if (n->up) *flags |= COOP_PRES_HAS_GUEST | COOP_PRES_FULL;
        *port = (uint16_t)n->port, *room = n->room_id;
    } else *flags |= COOP_PRES_GUEST;
}

static int presence_targets(CoopNet *n, struct sockaddr_in *out, int max) {
    int c = 0;
    uint16_t port = n->pport;
    if (!n->cfg.no_broadcast) {
        out[c++] = ns_addr(0xffffffffu, port);
        uint32_t b[16];
        int k = ns_broadcast_addrs(b, 16);
        for (int i = 0; i < k && c < max; i++) {
            bool dup = false;
            for (int j = 0; j < c; j++) dup |= ntohl(out[j].sin_addr.s_addr) == b[i];
            if (!dup && b[i]) out[c++] = ns_addr(b[i], port);
        }
    }
    for (int i = 0; i < 4 && c < max; i++) {
        char one[32];
        snprintf(one, sizeof one, "%s", n->cfg.presence_to[i]);
        if (!one[0]) continue;
        int pt = port;
        char *colon = strchr(one, ':');
        if (colon) *colon = 0, pt = atoi(colon + 1);
        uint32_t ip;
        if (pt >= 1024 && pt <= 65535 && ns_parse_ip(one, &ip) == 0) out[c++] = ns_addr(ip, (uint16_t)pt);
    }
    return c;
}

static void presence_send(CoopNet *n, uint64_t now) {
    if (!n->pres_on || n->pres_paused || !n->me.device_id || now < n->pres_next || n->psock == NS_INVALID) return;
    n->pres_next = now + PRES_EVERY_NS;
    uint8_t p[PRES_LEN] = {0};
    uint8_t flags;
    uint16_t port;
    uint32_t room;
    presence_flags(n, &flags, &port, &room);
    if (n->me.in_world) flags |= COOP_PRES_IN_WORLD;
    if (n->me.usually_host) flags |= COOP_PRES_USUALLY_HOST;
    p32(p, COOP_MAGIC_PRESENCE);
    p[4] = (uint8_t)COOP_PROTOCOL, p[5] = flags, p[6] = n->me.role < COOP_ROLE_COUNT ? n->me.role : COOP_ROLE_ANY, p[7] = 1;
    p64(p + 8, n->me.device_id);
    p16(p + 16, port);
    p32(p + 20, room);
    memcpy(p + 24, COOP_GAME_TAG, 4);
    memcpy(p + 28, n->me.name, COOP_NAME_LEN);
    memcpy(p + 52, n->me.model, COOP_MODEL_LEN);
    p[28 + COOP_NAME_LEN - 1] = 0, p[52 + COOP_MODEL_LEN - 1] = 0;
    if (!coop_name_ok((char *)p + 28) || !p[28]) return;
    struct sockaddr_in to[24];
    int c = presence_targets(n, to, 24);
    for (int i = 0; i < c; i++) sendto(n->psock, (const char *)p, PRES_LEN, 0, (struct sockaddr *)&to[i], sizeof to[i]);
}

static void presence_take(CoopNet *n, const uint8_t *w, int len, const struct sockaddr_in *from) {
    if (len != PRES_LEN || g32(w) != COOP_MAGIC_PRESENCE) return;
    if (memcmp(w + 24, COOP_GAME_TAG, 4)) { n->rx_wrong_game++; return; }
    CoopPeer pe;
    memset(&pe, 0, sizeof pe);
    pe.version = w[4], pe.flags = w[5], pe.role = w[6];
    pe.device_id = g64(w + 8), pe.port = g16(w + 16), pe.room_id = g32(w + 20);
    memcpy(pe.name, w + 28, COOP_NAME_LEN), memcpy(pe.model, w + 52, COOP_MODEL_LEN);
    if (w[7] != 1 || !pe.version || !pe.device_id || (pe.flags & ~COOP_PRES_ALL) || pe.role >= COOP_ROLE_COUNT ||
        !memchr(pe.name, 0, COOP_NAME_LEN) || !pe.name[0] || !coop_name_ok(pe.name) ||
        !memchr(pe.model, 0, COOP_MODEL_LEN) || !text_ok(pe.model, COOP_MODEL_LEN) ||
        ((pe.flags & COOP_PRES_HOSTING) && pe.port < 1024) || (!(pe.flags & COOP_PRES_HOSTING) && (pe.port || pe.room_id)))
        return;
    if (pe.device_id == n->me.device_id) return;   /* our own broadcast heard back */
    ns_ip_text(from, pe.addr, sizeof pe.addr);
    uint64_t now = coop_net_now_ns();
    int slot = -1, oldest = 0;
    for (int i = 0; i < PEERS; i++) {
        if (n->peers[i].used && n->peers[i].p.device_id == pe.device_id) { slot = i; break; }
        if (!n->peers[i].used) { if (slot < 0 || n->peers[slot].used) slot = i; }
        else if (n->peers[i].at_ns < n->peers[oldest].at_ns) oldest = i;
    }
    if (slot < 0) slot = oldest;
    n->peers[slot].used = true, n->peers[slot].p = pe, n->peers[slot].at_ns = now;
}

/* ---------------------------------------------------------------------------------------------- the worker */
/* Sleeps until a datagram arrives on either socket or 4 ms passed (the timers above are all 40 ms or slower). A plain Sleep(1) is 15 ms on Windows. */
static void idle_wait(CoopNet *n) {
    ns_mutex_lock(&n->lock);
    ns_sock s = n->ssock, ps = n->pres_on ? n->psock : NS_INVALID;
    ns_mutex_unlock(&n->lock);
    if (s == NS_INVALID && ps == NS_INVALID) { ns_sleep_ms(2); return; }
    fd_set r;
    FD_ZERO(&r);
    int mx = 0;
    if (s != NS_INVALID) { FD_SET(s, &r); mx = (int)s; }
    if (ps != NS_INVALID) { FD_SET(ps, &r); if ((int)ps > mx) mx = (int)ps; }
    struct timeval tv = {0, 4000};
    if (select(mx + 1, &r, NULL, NULL, &tv) < 0) ns_sleep_ms(1);
}

static void *worker(void *arg) {
    CoopNet *n = (CoopNet *)arg;
    uint8_t w[2048];
    while (!n->stop) {
        bool busy = false;
        for (int round = 0; round < 64; round++) {
            struct sockaddr_in from;
            memset(&from, 0, sizeof from);
            ns_mutex_lock(&n->lock);
            ns_sock s = n->ssock, ps = n->pres_on ? n->psock : NS_INVALID;
            ns_mutex_unlock(&n->lock);
            int got = 0, pg = 0;
            if (s != NS_INVALID) {
                got = ns_recv(s, w, sizeof w, &from);
                if (got > 0) {
                    Deferred d;
                    d.state = false, d.pose_len = 0;
                    ns_mutex_lock(&n->lock);
                    if (n->ssock == s) handle_session(n, w, got, &from, &d);
                    ns_mutex_unlock(&n->lock);
                    if (d.state && n->cfg.hooks.on_state) n->cfg.hooks.on_state(n->cfg.hooks.user, d.data, d.len, d.seq);
                    if (d.pose_len > 0 && n->cfg.hooks.on_pose) n->cfg.hooks.on_pose(n->cfg.hooks.user, n->pose_buf, d.pose_len);
                    busy = true;
                }
            }
            if (ps != NS_INVALID) {
                pg = ns_recv(ps, w, sizeof w, &from);
                if (pg > 0) {
                    ns_mutex_lock(&n->lock);
                    if (n->psock == ps) presence_take(n, w, pg, &from);
                    ns_mutex_unlock(&n->lock);
                    busy = true;
                }
            }
            if (got <= 0 && pg <= 0) break;
        }
        uint64_t now = coop_net_now_ns();
        ns_mutex_lock(&n->lock);
        session_timers(n, now);
        presence_send(n, now);
        ns_mutex_unlock(&n->lock);
        if (!busy) idle_wait(n);
    }
    return NULL;
}

/* ---------------------------------------------------------------------------------------------- API */
CoopNet *coop_net_create(const CoopNetCfg *cfg) {
    ns_init();
    CoopNet *n = (CoopNet *)calloc(1, sizeof *n);
    if (!n) return NULL;
    n->cfg = *cfg;
    if (!n->cfg.device_id) n->cfg.device_id = random_u64();
    char nm[COOP_NAME_LEN];
    coop_name_clean(n->cfg.name, nm);
    memcpy(n->cfg.name, nm, COOP_NAME_LEN);
    if (!n->cfg.name[0]) snprintf(n->cfg.name, sizeof n->cfg.name, "%s", "Player");
    n->cfg.model[COOP_MODEL_LEN - 1] = 0;
    if (!n->cfg.model[0]) snprintf(n->cfg.model, sizeof n->cfg.model, "%s", "PC");
    n->pport = n->cfg.presence_port ? n->cfg.presence_port : COOP_PORT_PRESENCE;
    n->psock = n->ssock = NS_INVALID;
    n->state = COOP_S_OFF, n->rtt_ms = -1;
    ns_mutex_init(&n->lock);
    if (ns_thread_create(&n->th, worker, n) != 0) { ns_mutex_destroy(&n->lock); free(n); return NULL; }
    return n;
}

void coop_net_destroy(CoopNet *n) {
    if (!n) return;
    n->stop = 1;
    ns_thread_join(&n->th);
    session_close(n, true);
    if (n->psock != NS_INVALID) ns_close(n->psock);
    ns_mutex_destroy(&n->lock);
    free(n);
}

bool coop_net_host(CoopNet *n, const CoopHostCfg *c) {
    ns_mutex_lock(&n->lock);
    bool ok = session_open(n, true, c->code, c->port, c->lan_only);
    if (ok) {
        n->room_id = (uint32_t)(random_u64() >> 17) | 1u;
        n->state = COOP_S_HOSTING;
        note(n, COOP_N_HOSTING, n->port, NULL, n->my_role);
        say(n, "[coop] hosting on UDP %d", n->port);
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

/* Test hook: the process "dies" without a BYE (the socket is closed, nothing is said). The instance stays usable afterwards (host / join again). */
void coop_net_test_drop(CoopNet *n) {
    ns_mutex_lock(&n->lock);
    session_close(n, false);
    ns_mutex_unlock(&n->lock);
}

bool coop_net_join(CoopNet *n, const char *peer, const char *code) {
    uint32_t ip = 0;
    uint16_t port = COOP_PORT_SESSION;
    char icode[COOP_CODE_LEN] = "";
    char err[160] = "";
    if (!peer || !*peer) snprintf(err, sizeof err, "no address");
    else if (coop_net_is_invite(peer)) {
        if (!coop_net_invite_parse(peer, &ip, &port, icode)) snprintf(err, sizeof err, "that invite code is not valid");
        else if (!code || !*code) code = icode;
    } else {
        char t[64];
        snprintf(t, sizeof t, "%s", peer);
        char *c = strchr(t, ':');
        int pt = COOP_PORT_SESSION;
        if (c) *c = 0, pt = atoi(c + 1);
        if (ns_parse_ip(t, &ip) != 0 || pt < 1024 || pt > 65535) snprintf(err, sizeof err, "bad address \"%s\"", peer);
        port = (uint16_t)pt;
    }
    ns_mutex_lock(&n->lock);
    bool ok = !err[0] && session_open(n, false, code ? code : "", 0, false);
    if (!ok && err[0]) snprintf(n->err, sizeof n->err, "%s", err);
    if (ok) {
        n->peer_addr = ns_addr(ip, port), n->have_peer = true;
        n->state = COOP_S_JOINING, n->hello_next = 0;
        say(n, "[coop] joining %s", peer);
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

void coop_net_leave(CoopNet *n) {
    ns_mutex_lock(&n->lock);
    if (n->ssock != NS_INVALID) {
        session_close(n, true);
        note(n, COOP_N_STOPPED, 0, NULL, 0);
    }
    ns_mutex_unlock(&n->lock);
}

void coop_net_info(CoopNet *n, CoopNetInfo *o) {
    memset(o, 0, sizeof *o);
    ns_mutex_lock(&n->lock);
    o->state = n->state;
    o->host = n->host, o->partner_up = n->up && (n->host ? n->state == COOP_S_HOSTING : n->state == COOP_S_CONNECTED);
    o->my_role = n->my_role, o->partner_role = n->partner_role;
    memcpy(o->partner_name, n->partner_name, COOP_NAME_LEN);
    o->partner_device = n->partner_device, o->refuse_reason = n->refuse_reason, o->port = n->port, o->room_id = n->room_id;
    o->rtt_ms = n->rtt_ms;
    o->tx_state = n->tx_state, o->rx_state = n->rx_state, o->rx_old = n->rx_old, o->rx_lost = n->rx_lost, o->rx_bad = n->rx_bad;
    o->rx_wrong_game = n->rx_wrong_game;
    o->tx_pose = n->tx_pose, o->rx_pose = n->rx_pose, o->rx_pose_incomplete = n->rx_pose_incomplete, o->tx_pose_bytes = n->tx_pose_bytes;
    ns_mutex_unlock(&n->lock);
}

const char *coop_net_error(CoopNet *n) { return n->err; }

bool coop_net_next_notice(CoopNet *n, CoopNotice *out) {
    bool ok = false;
    ns_mutex_lock(&n->lock);
    if (n->note_n) {
        *out = n->notes[n->note_head];
        n->note_head = (n->note_head + 1) % NOTICES, n->note_n--;
        ok = true;
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_send_state(CoopNet *n, const void *data, int len) {
    if (len < 1 || len > COOP_STATE_MAX) return false;
    ns_mutex_lock(&n->lock);
    bool ok = n->up && n->have_peer && n->ssock != NS_INVALID && (n->stale || (n->host ? n->state == COOP_S_HOSTING : n->state == COOP_S_CONNECTED));
    if (ok) {
        ok = send_frame(n, &n->peer_addr, COOP_K_STATE, n->peer_session, ++n->seq_out, data, len) == 0;
        if (ok) n->tx_state++;
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_send_aux(CoopNet *n, const void *data, int len) {
    if (len < 1 || len > COOP_STATE_MAX) return false;
    ns_mutex_lock(&n->lock);
    bool ok = n->up && n->have_peer && n->ssock != NS_INVALID && (n->host ? n->state == COOP_S_HOSTING : n->state == COOP_S_CONNECTED);
    if (ok) ok = send_frame(n, &n->peer_addr, COOP_K_AUX, n->peer_session, ++n->aux_seq_out, data, len) == 0;
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_next_aux(CoopNet *n, uint8_t *out, int cap, int *len) {
    ns_mutex_lock(&n->lock);
    bool ok = n->aux_n > 0 && n->aux_len[n->aux_head] <= cap;
    if (ok) {
        memcpy(out, n->aux_q[n->aux_head], (size_t)n->aux_len[n->aux_head]);
        if (len) *len = n->aux_len[n->aux_head];
        n->aux_head = (n->aux_head + 1) % COOP_AUX_Q, n->aux_n--;
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_send_pose(CoopNet *n, const void *data, int len) {
    if (len < 1 || len > COOP_POSE_MAX) return false;
    const int cnt = (len + COOP_POSE_FRAG - 1) / COOP_POSE_FRAG;
    ns_mutex_lock(&n->lock);
    bool ok = n->up && n->have_peer && n->ssock != NS_INVALID && (n->host ? n->state == COOP_S_HOSTING : n->state == COOP_S_CONNECTED);
    if (ok) {
        const uint32_t id = ++n->pose_out;
        for (int i = 0; i < cnt && ok; i++) {
            const int off = i * COOP_POSE_FRAG, part = len - off < COOP_POSE_FRAG ? len - off : COOP_POSE_FRAG;
            ok = send_frame_flags(n, &n->peer_addr, COOP_K_POSE, n->peer_session, id, (uint16_t)(i << 8 | cnt), (const uint8_t *)data + off, part) == 0;
        }
        if (ok) n->tx_pose++, n->tx_pose_bytes += (uint64_t)len + (uint64_t)cnt * (COOP_HEADER_LEN + COOP_TAG_LEN);
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_get_state(CoopNet *n, uint8_t *out, int cap, int *len, uint32_t *seq, double *age_s) {
    ns_mutex_lock(&n->lock);
    bool ok = n->last_len > 0 && n->last_len <= cap;
    if (ok) {
        memcpy(out, n->last_state, (size_t)n->last_len);
        if (len) *len = n->last_len;
        if (seq) *seq = n->last_seq;
        if (age_s) *age_s = (double)(coop_net_now_ns() - n->last_state_ns) / 1e9;
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_send_event(CoopNet *n, uint16_t type, const void *data, int len) {
    if (len < 0 || len > COOP_EVENT_DATA) return false;
    ns_mutex_lock(&n->lock);
    bool ok = n->up && n->out_n < EV_Q;
    if (ok) {
        Ev *e = &n->outq[n->out_n++];
        e->id = n->out_next++, e->type = type, e->len = (uint16_t)len;
        if (len) memcpy(e->data, data, (size_t)len);
        n->ev_sent_ns = 0;   /* sent on the worker's next turn */
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

bool coop_net_next_event(CoopNet *n, uint16_t *type, void *data, int *len) {
    bool ok = false;
    ns_mutex_lock(&n->lock);
    if (n->in_n) {
        Ev *e = &n->inq[n->in_head];
        *type = e->type, *len = e->len;
        if (e->len) memcpy(data, e->data, e->len);
        n->in_head = (n->in_head + 1) % EV_Q, n->in_n--;
        ok = true;
    }
    ns_mutex_unlock(&n->lock);
    return ok;
}

void coop_net_presence_set(CoopNet *n, const CoopPresenceInfo *me) {
    ns_mutex_lock(&n->lock);
    if (!me) {
        n->pres_on = false;
        if (n->psock != NS_INVALID) ns_close(n->psock), n->psock = NS_INVALID;
    } else {
        n->me = *me;
        if (!n->me.device_id) n->me.device_id = n->cfg.device_id;
        n->me.name[COOP_NAME_LEN - 1] = 0, n->me.model[COOP_MODEL_LEN - 1] = 0;
        if (n->psock == NS_INVALID) {
            n->psock = udp_open(n->cfg.bind_ip, n->pport, true);
            if (n->psock == NS_INVALID) snprintf(n->err, sizeof n->err, "cannot open presence port %d", n->pport);
        }
        n->pres_on = n->psock != NS_INVALID;
    }
    ns_mutex_unlock(&n->lock);
}

void coop_net_presence_pause(CoopNet *n, bool paused) {
    ns_mutex_lock(&n->lock);
    n->pres_paused = paused;
    ns_mutex_unlock(&n->lock);
}

int coop_net_peers(CoopNet *n, CoopPeer *out, int max) {
    int c = 0;
    uint64_t now = coop_net_now_ns();
    ns_mutex_lock(&n->lock);
    uint64_t last = ~0ull;
    for (;;) {   /* newest first */
        int best = -1;
        for (int i = 0; i < PEERS; i++)
            if (n->peers[i].used && now - n->peers[i].at_ns <= PEER_LIVE_NS && n->peers[i].at_ns < last &&
                (best < 0 || n->peers[i].at_ns > n->peers[best].at_ns))
                best = i;
        if (best < 0 || c >= max) break;
        out[c] = n->peers[best].p;
        out[c].age_s = (double)(now - n->peers[best].at_ns) / 1e9;
        last = n->peers[best].at_ns, c++;
    }
    ns_mutex_unlock(&n->lock);
    return c;
}

uint64_t coop_net_device_id(CoopNet *n) { return n->cfg.device_id; }
