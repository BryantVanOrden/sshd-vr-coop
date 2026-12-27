/* Two co-op peers in one process over real UDP on 127.0.0.1 (ports 47802-47818 only): LAN presence / discovery, pairing by join code, the
 * session layer, 100 player-state packets each way with zero loss, reliable events, and everything that must be refused: a peer of the sister Breath of the Wild project (wrong game tag,
 * its magics, its presence), another protocol version, another game build, a taken role, a full room, a wrong join code.
 * Usage: test_coop_session   (no arguments) */
#include "../coop/coop_net.h"
#include "../coop/coop_session.h"
#include "../coop/sshd_wire.h"
#include "../stream/net_shim.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static CoopSession *SSA, *SSB;
static void pump(void) { if (SSA) coop_session_tick(SSA); if (SSB) coop_session_tick(SSB); }
#define WAIT(cond, ms) ({ int ok_ = 0; for (int t_ = 0; t_ < (ms) / 5 && !ok_; t_++) { pump(); if (cond) ok_ = 1; else ns_sleep_ms(5); } ok_ || (cond); })

#define PORT_HOST 47802
#define PRES_A 47804
#define PRES_B 47805
#define RAW_PORT 47818
#define LOOP 0x7f000001u

typedef struct {
    CoopNet *n;
    volatile int rx;            /* states received through the callback */
    volatile uint32_t last_seq, last_frame;
    volatile int bad_decode, seq_gap;
    volatile int logged;
    volatile int pose_n, pose_len, pose_ok;   /* POSE messages received whole; the last one's length; whether its bytes were the pattern */
} Peer;

static void on_state(void *user, const uint8_t *d, int len, uint32_t seq) {
    Peer *p = (Peer *)user;
    SshdPlayerState s;
    if (!sshd_wire_decode(d, len, &s)) p->bad_decode++;
    if (p->rx && seq != p->last_seq + 1) p->seq_gap++;
    p->last_seq = seq, p->last_frame = s.frame, p->rx++;
}
static void on_pose(void *user, const uint8_t *d, int len) {
    Peer *p = (Peer *)user;
    int ok = 1;
    for (int i = 0; i < len; i++) if (d[i] != (uint8_t)(i * 31 + len)) ok = 0;
    p->pose_len = len, p->pose_ok = ok, p->pose_n++;
}
static void on_log(void *user, const char *line) { (void)line; ((Peer *)user)->logged++; }

static void mk(Peer *p, const char *name, int role, int pres_port, const char *pres_to, int guest_port, uint32_t build, uint64_t id) {
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id;
    snprintf(c.name, sizeof c.name, "%s", name);
    snprintf(c.model, sizeof c.model, "%s", "TestPC");
    c.role = (uint8_t)role, c.game_build = build, c.bind_ip = LOOP, c.presence_port = (uint16_t)pres_port, c.guest_port = (uint16_t)guest_port;
    c.no_broadcast = true;
    if (pres_to) snprintf(c.presence_to[0], sizeof c.presence_to[0], "%s", pres_to);
    c.hooks.user = p, c.hooks.on_state = on_state, c.hooks.on_pose = on_pose, c.hooks.log = on_log;
    memset(p, 0, sizeof *p);
    p->n = coop_net_create(&c);
}

static bool find_notice(CoopNet *n, int kind, CoopNotice *out) {
    CoopNotice x;
    bool found = false;
    while (coop_net_next_notice(n, &x))
        if (x.kind == kind) { *out = x; found = true; }
    return found;
}

typedef struct { int kinds[16]; int notices, joined, events, connected_cb, host_cb, my_role; int last_kind; char last_name[COOP_NAME_LEN]; uint16_t last_ev; } SesLog;
static SesLog SA, SB;
static void ses_notice(void *u, int kind, const char *name, int arg) { SesLog *s = u; s->notices++; s->kinds[kind & 15]++; s->last_kind = kind; snprintf(s->last_name, sizeof s->last_name, "%s", name); if (kind == COOP_SES_N_PARTNER_JOINED || kind == COOP_SES_N_JOINED) s->joined++; }
static void ses_event(void *u, uint16_t type, const uint8_t *d, int len) { SesLog *s = u; s->events++; s->last_ev = type; }
static void ses_conn(void *u, bool host, int my_role, int partner_role) { SesLog *s = u; s->connected_cb++; s->host_cb = host; s->my_role = my_role; }

static int raw_open(void) {
    ns_init();
    ns_sock s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = ns_addr(LOOP, RAW_PORT);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) return -1;
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    return (int)s;
}
static void raw_send(int s, const uint8_t *b, int n, uint16_t port) {
    struct sockaddr_in to = ns_addr(LOOP, port);
    sendto((ns_sock)s, (const char *)b, n, 0, (struct sockaddr *)&to, sizeof to);
}
/* waits up to ms for a datagram; returns its length or 0 */
static int raw_recv(int s, uint8_t *b, int cap, int ms) {
    for (int i = 0; i < ms / 5; i++) {
        struct sockaddr_in f;
        int n = ns_recv((ns_sock)s, b, (size_t)cap, &f);
        if (n > 0) return n;
        ns_sleep_ms(5);
    }
    return 0;
}
static int hello(int raw, uint16_t port, uint64_t k0, uint64_t k1, const char *game, uint8_t version, uint8_t role, uint64_t session, uint64_t cookie, uint8_t *reply, int cap) {
    uint8_t pl[52] = {0}, w[200];
    memcpy(pl, game, 4);
    pl[8] = role;
    pl[12] = 9;
    memcpy(pl + 20, "RawPeer", 8);
    for (int i = 0; i < 8; i++) pl[44 + i] = (uint8_t)(cookie >> (8 * i));
    CoopHdr h = {.version = version, .kind = COOP_K_HELLO, .session = session};
    int n = coop_frame_pack(w, sizeof w, &h, pl, 52, k0, k1);
    raw_send(raw, w, n, port);
    return raw_recv(raw, reply, cap, 400);
}

int main(void) {
    char code[COOP_CODE_LEN];
    coop_net_make_code(code);
    uint64_t k0, k1;
    coop_key_from_code(code, &k0, &k1);
    Peer A, B;
    mk(&A, "Alex", COOP_ROLE_LINK, PRES_A, "127.0.0.1:47805", 0, 100, 0xA1A1A1A1A1A1A1A1ull);
    mk(&B, "Sam", COOP_ROLE_ANY, PRES_B, "127.0.0.1:47804", 47806, 100, 0xB2B2B2B2B2B2B2B2ull);
    CHECK(A.n && B.n);
    CoopSessionHooks ha, hb;
    memset(&ha, 0, sizeof ha), memset(&hb, 0, sizeof hb);
    ha.user = &SA, hb.user = &SB;
    ha.on_notice = hb.on_notice = ses_notice;
    ha.on_event = hb.on_event = ses_event;
    ha.on_connected = hb.on_connected = ses_conn;
    SSA = coop_session_create(A.n, &ha), SSB = coop_session_create(B.n, &hb);

    /* ---- discovery over presence */
    CoopPresenceInfo ma, mb;
    memset(&ma, 0, sizeof ma), memset(&mb, 0, sizeof mb);
    snprintf(ma.name, sizeof ma.name, "Alex"), snprintf(ma.model, sizeof ma.model, "TestPC"), ma.role = COOP_ROLE_LINK, ma.in_world = true;
    snprintf(mb.name, sizeof mb.name, "Sam"), snprintf(mb.model, sizeof mb.model, "Quest 3S"), mb.role = COOP_ROLE_ZELDA;
    coop_net_presence_set(A.n, &ma);
    coop_net_presence_set(B.n, &mb);
    CoopPeer pe[4];
    CHECK(WAIT(coop_net_peers(A.n, pe, 4) == 1 && coop_net_peers(B.n, pe, 4) == 1, 4000));
    CHECK(coop_net_peers(B.n, pe, 4) == 1 && !strcmp(pe[0].name, "Alex") && pe[0].role == COOP_ROLE_LINK && pe[0].version == COOP_PROTOCOL &&
          (pe[0].flags & COOP_PRES_IN_WORLD) && !(pe[0].flags & COOP_PRES_HOSTING) && pe[0].device_id == 0xA1A1A1A1A1A1A1A1ull && !strcmp(pe[0].addr, "127.0.0.1"));
    CHECK(coop_net_peers(A.n, pe, 4) == 1 && !strcmp(pe[0].name, "Sam") && pe[0].role == COOP_ROLE_ZELDA && !strcmp(pe[0].model, "Quest 3S") && !(pe[0].flags & COOP_PRES_IN_WORLD));

    /* ---- host, and presence shows the room */
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = PORT_HOST, hc.lan_only = true;
    snprintf(hc.code, sizeof hc.code, "%s", code);
    CHECK(coop_net_host(A.n, &hc));
    CoopNotice nt;
    CHECK(WAIT(SA.kinds[COOP_SES_N_HOSTING] == 1, 500));
    uint32_t room = 0;
    CHECK(WAIT((coop_net_peers(B.n, pe, 4) == 1 && (pe[0].flags & COOP_PRES_HOSTING) && pe[0].port == PORT_HOST && (room = pe[0].room_id) != 0), 3500));
    CHECK(room != 0 && !(pe[0].flags & COOP_PRES_HAS_GUEST));

    /* ---- B joins by address + code (role ANY: it gets Zelda) */
    CHECK(coop_net_join(B.n, "127.0.0.1:47802", code));
    CoopNetInfo ia, ib;
    CHECK(WAIT((coop_net_info(B.n, &ib), ib.state == COOP_S_CONNECTED), 3000));
    CHECK(WAIT((coop_net_info(A.n, &ia), ia.partner_up), 1000));
    CHECK(ia.host && ia.my_role == COOP_ROLE_LINK && ia.partner_role == COOP_ROLE_ZELDA && !strcmp(ia.partner_name, "Sam") && ia.partner_device == 0xB2B2B2B2B2B2B2B2ull);
    CHECK(!ib.host && ib.my_role == COOP_ROLE_ZELDA && ib.partner_role == COOP_ROLE_LINK && !strcmp(ib.partner_name, "Alex") && ib.room_id == room);
    CHECK(SA.kinds[COOP_SES_N_PARTNER_JOINED] == 1 && !strcmp(SA.last_name, "Sam") && SB.kinds[COOP_SES_N_JOINED] == 1 && !strcmp(SB.last_name, "Alex"));
    CHECK(WAIT((coop_net_peers(B.n, pe, 4) == 1 && (pe[0].flags & COOP_PRES_HAS_GUEST) && (pe[0].flags & COOP_PRES_FULL)), 3500));

    /* ---- 100 player states each way: no loss on loopback */
    for (int i = 0; i < 100; i++) {
        SshdPlayerState s;
        memset(&s, 0, sizeof s);
        s.max_health = 12, s.health = 12;
        s.frame = (uint32_t)i, s.pos[0] = (float)i, s.pos[2] = -(float)i;
        strcpy(s.stage, "F000");
        uint8_t w[SSHD_WIRE_SIZE];
        s.role = SSHD_ROLE_LINK, sshd_wire_encode(&s, w);
        CHECK(coop_net_send_state(A.n, w, sizeof w));
        s.role = SSHD_ROLE_ZELDA, s.flags = SSHD_PF_RIDING, s.bird_pos[1] = 500.0f + (float)i, sshd_wire_encode(&s, w);
        CHECK(coop_net_send_state(B.n, w, sizeof w));
        ns_sleep_ms(3);   /* ~300 Hz: far above the game's 20..30 */
    }
    CHECK(WAIT(A.rx == 100 && B.rx == 100, 2000));
    coop_net_info(A.n, &ia), coop_net_info(B.n, &ib);
    printf("  states: A tx %d rx %d lost %d old %d | B tx %d rx %d lost %d old %d | rtt A %d B %d ms\n", (int)ia.tx_state, A.rx, (int)ia.rx_lost, (int)ia.rx_old,
           (int)ib.tx_state, B.rx, (int)ib.rx_lost, (int)ib.rx_old, ia.rtt_ms, ib.rtt_ms);
    CHECK(A.rx == 100 && B.rx == 100 && A.bad_decode == 0 && B.bad_decode == 0 && A.seq_gap == 0 && B.seq_gap == 0);
    CHECK(ia.rx_lost == 0 && ib.rx_lost == 0 && ia.rx_old == 0 && ib.rx_old == 0 && ia.tx_state == 100 && ib.tx_state == 100 && ia.rx_state == 100 && ib.rx_state == 100);
    CHECK(A.last_frame == 99 && B.last_frame == 99);
    {
        uint8_t w[COOP_STATE_MAX];
        int len = 0;
        uint32_t seq = 0;
        double age = 9;
        SshdPlayerState s;
        CHECK(coop_net_get_state(B.n, w, sizeof w, &len, &seq, &age) && len == SSHD_WIRE_SIZE && seq == 100 && age >= 0 && age < 2.0);
        CHECK(sshd_wire_decode(w, len, &s) && s.role == SSHD_ROLE_LINK && s.frame == 99 && s.pos[0] == 99.0f);
        CHECK(coop_net_get_state(A.n, w, sizeof w, &len, &seq, &age) && sshd_wire_decode(w, len, &s) && s.role == SSHD_ROLE_ZELDA && (s.flags & SSHD_PF_RIDING) && s.bird_pos[1] == 599.0f);
        CHECK(!coop_net_send_state(A.n, w, 0) && !coop_net_send_state(A.n, w, COOP_STATE_MAX + 1));
    }
    CHECK(WAIT((coop_net_info(A.n, &ia), coop_net_info(B.n, &ib), ia.rtt_ms >= 0 && ib.rtt_ms >= 0), 2500));

    /* ---- pose messages: split into datagrams of COOP_POSE_FRAG and put together again, both ways, every size around the fragment borders */
    {
        static uint8_t pm[COOP_POSE_MAX];
        const int sizes[] = {1, 29, 999, 1000, 1001, 2000, 2500, 5000, 11999, COOP_POSE_MAX};
        for (int k = 0; k < (int)(sizeof sizes / sizeof *sizes); k++) {
            const int len = sizes[k];
            for (int i = 0; i < len; i++) pm[i] = (uint8_t)(i * 31 + len);
            int na = A.pose_n, nb = B.pose_n;
            CHECK(coop_net_send_pose(A.n, pm, len) && coop_net_send_pose(B.n, pm, len));
            CHECK(WAIT(B.pose_n == na + 1 && A.pose_n == nb + 1, 1500));
            CHECK(B.pose_len == len && B.pose_ok && A.pose_len == len && A.pose_ok);
        }
        CHECK(!coop_net_send_pose(A.n, pm, 0) && !coop_net_send_pose(A.n, pm, COOP_POSE_MAX + 1));
        coop_net_info(A.n, &ia), coop_net_info(B.n, &ib);
        CHECK(ia.tx_pose == 10 && ib.rx_pose == 10 && ib.rx_pose_incomplete == 0 && ia.tx_pose_bytes > 36000);
        printf("  pose: 10 messages each way (1 B .. %d B), %d fragments' worth of wire bytes, none incomplete\n", COOP_POSE_MAX, (int)(ia.tx_pose_bytes / 1000));
    }

    /* ---- reliable events, both ways, in order (30 at once is more than one packet carries) */
    for (int i = 0; i < 30; i++) {
        uint8_t d[4] = {(uint8_t)i, (uint8_t)(i * 3), 0xAA, 0x55};
        CHECK(coop_net_send_event(A.n, (uint16_t)(COOP_EV_GAME_FIRST + 1), d, 4));
        d[2] = 0xBB;
        CHECK(coop_net_send_event(B.n, (uint16_t)(COOP_EV_GAME_FIRST + 2), d, 4));
    }
    CHECK(!coop_net_send_event(A.n, 64, "x", COOP_EVENT_DATA + 1));
    int ga = 0, gb = 0, order_bad = 0;
    for (int t = 0; t < 600 && (ga < 30 || gb < 30); t++) {
        uint16_t type;
        uint8_t d[COOP_EVENT_DATA];
        int len;
        while (coop_net_next_event(A.n, &type, d, &len)) {
            if (type != COOP_EV_GAME_FIRST + 2 || len != 4 || d[0] != ga || d[2] != 0xBB) order_bad++;
            ga++;
        }
        while (coop_net_next_event(B.n, &type, d, &len)) {
            if (type != COOP_EV_GAME_FIRST + 1 || len != 4 || d[0] != gb || d[1] != gb * 3 || d[2] != 0xAA) order_bad++;
            gb++;
        }
        ns_sleep_ms(5);
    }
    CHECK(ga == 30 && gb == 30 && order_bad == 0);

    /* ---- refusals while A and B are connected */
    int raw = raw_open();
    CHECK(raw >= 0);
    uint8_t rep[300];
    CoopHdr rh;
    const uint8_t *rp;
    int rn;
    coop_net_info(A.n, &ia);
    uint64_t bad0 = ia.rx_bad, wrong0 = ia.rx_wrong_game;
    /* a sister-project peer that reached our port with its datagram format: dropped, no answer */
    {
        uint8_t botw[96];
        memset(botw, 0x11, sizeof botw);
        memcpy(botw, "SWCO", 4);
        raw_send(raw, botw, sizeof botw, PORT_HOST);
        CHECK(raw_recv(raw, rep, sizeof rep, 300) == 0);
        memcpy(botw, "SSCO", 4);   /* our magic but not a valid tag */
        raw_send(raw, botw, sizeof botw, PORT_HOST);
        CHECK(raw_recv(raw, rep, sizeof rep, 300) == 0);
    }
    /* a HELLO that carries the game tag "BOTW" (the sister project's build speaking our transport) is refused cleanly with COOP_REFUSE_GAME, before anything else */
    rn = hello(raw, PORT_HOST, k0, k1, "BOTW", COOP_PROTOCOL, COOP_ROLE_ZELDA, 0x7777, 0, rep, sizeof rep);
    CHECK(rn > 0 && coop_frame_unpack(rep, rn, k0, k1, &rh, &rp) == 1 && rh.kind == COOP_K_REFUSE && rp[0] == COOP_REFUSE_GAME && rh.echo == 0x7777);
    /* another protocol line */
    rn = hello(raw, PORT_HOST, k0, k1, "SSHD", 2, COOP_ROLE_ZELDA, 0x7778, 0, rep, sizeof rep);
    CHECK(rn > 0 && coop_frame_unpack(rep, rn, k0, k1, &rh, &rp) == 1 && rh.kind == COOP_K_REFUSE && rp[0] == COOP_REFUSE_VERSION);
    /* a right HELLO from a stranger while the room is in use: first a challenge, then FULL */
    rn = hello(raw, PORT_HOST, k0, k1, "SSHD", COOP_PROTOCOL, COOP_ROLE_ANY, 0x7779, 0, rep, sizeof rep);
    CHECK(rn > 0 && coop_frame_unpack(rep, rn, k0, k1, &rh, &rp) == 8 && rh.kind == COOP_K_CHALLENGE && rn < 28 + 52 + 8);   /* smaller than the request */
    uint64_t cookie = 0;
    for (int i = 7; i >= 0; i--) cookie = cookie << 8 | rp[i];
    rn = hello(raw, PORT_HOST, k0, k1, "SSHD", COOP_PROTOCOL, COOP_ROLE_ANY, 0x7779, cookie, rep, sizeof rep);
    CHECK(rn > 0 && coop_frame_unpack(rep, rn, k0, k1, &rh, &rp) == 1 && rh.kind == COOP_K_REFUSE && rp[0] == COOP_REFUSE_FULL);
    /* a made-up cookie gets only another challenge */
    rn = hello(raw, PORT_HOST, k0, k1, "SSHD", COOP_PROTOCOL, COOP_ROLE_ANY, 0x777a, 0x1234567, rep, sizeof rep);
    CHECK(rn > 0 && coop_frame_unpack(rep, rn, k0, k1, &rh, &rp) == 8 && rh.kind == COOP_K_CHALLENGE);
    /* a HELLO under the wrong code: silence */
    {
        uint64_t w0, w1;
        coop_key_from_code("WRONGCODE", &w0, &w1);
        CHECK(hello(raw, PORT_HOST, w0, w1, "SSHD", COOP_PROTOCOL, COOP_ROLE_ANY, 0x777b, 0, rep, sizeof rep) == 0);
    }
    coop_net_info(A.n, &ia);
    CHECK(ia.rx_bad >= bad0 + 2 && ia.rx_wrong_game >= wrong0 + 1 && ia.partner_up);   /* the real partner is unaffected */

    /* The sister project's presence: its magic is dropped; an SSHD-format presence with another game tag is dropped */
    {
        uint8_t pr[64] = {0};
        memcpy(pr, "SWCP", 4);
        pr[4] = 106, pr[8] = 1;
        raw_send(raw, pr, sizeof pr, PRES_A);
        memcpy(pr, "SSCP", 4);
        pr[4] = 1, pr[5] = 0, pr[6] = 0, pr[7] = 1, pr[8] = 0x42;
        memcpy(pr + 24, "BOTW", 4);
        memcpy(pr + 28, "BotwPlayer", 11);
        memcpy(pr + 52, "Quest", 6);
        raw_send(raw, pr, sizeof pr, PRES_A);
        ns_sleep_ms(300);
        CHECK(coop_net_peers(A.n, pe, 4) == 1 && !strcmp(pe[0].name, "Sam"));   /* still only our partner */
        memcpy(pr + 24, "SSHD", 4);
        raw_send(raw, pr, sizeof pr, PRES_A);   /* the same datagram with our tag IS accepted: proves the test datagram was well formed */
        CHECK(WAIT(coop_net_peers(A.n, pe, 4) == 2, 1500));
        int np = pe[0].device_id == 0x42 ? 0 : 1;   /* newest first: the partner announces every second and may be the newer one */
        CHECK(pe[np].device_id == 0x42 && !strcmp(pe[np].name, "BotwPlayer"));
    }
    /* presence with a different protocol version stays listed (the pairing says "update") */
    {
        uint8_t pr[64] = {0};
        memcpy(pr, "SSCP", 4);
        pr[4] = 2, pr[7] = 1, pr[8] = 0x43;
        memcpy(pr + 24, "SSHD", 4);
        memcpy(pr + 28, "NewerBuild", 11);
        memcpy(pr + 52, "PC", 3);
        raw_send(raw, pr, sizeof pr, PRES_A);
        CHECK(WAIT(coop_net_peers(A.n, pe, 4) == 3, 1500));
        bool found = false;
        for (int i = 0; i < 3; i++) found |= pe[i].device_id == 0x43 && pe[i].version == 2;
        CHECK(found);
    }
    /* a second real guest: refused FULL (the notice and state) */
    {
        Peer C;
        mk(&C, "Third", COOP_ROLE_ANY, 0, NULL, 47810, 100, 0xC3);
        CHECK(coop_net_join(C.n, "127.0.0.1:47802", code));
        CHECK(WAIT((coop_net_info(C.n, &ib), ib.state == COOP_S_REFUSED), 3000));
        CHECK(ib.refuse_reason == COOP_REFUSE_FULL && find_notice(C.n, COOP_N_REFUSED, &nt) && nt.arg == COOP_REFUSE_FULL);
        coop_net_destroy(C.n);
    }

    /* ---- the session layer on top: toasts, the world id, game events */
    {
        CoopSession *sa = SSA, *sb = SSB;
        SshdWorldId wa, wb;
        memset(&wa, 0, sizeof wa), memset(&wb, 0, sizeof wb);
        strcpy(wa.stage, "F000"), wa.room = 0, strcpy(wb.stage, "F000"), wb.room = 0;
        uint8_t b1[SSHD_WORLD_SIZE], b2[SSHD_WORLD_SIZE];
        sshd_world_encode(&wa, b1), sshd_world_encode(&wb, b2);
        coop_session_set_world(sa, b1, sizeof b1), coop_session_set_world(sb, b2, sizeof b2);
        for (int i = 0; i < 100 && !(coop_session_same_world(sa) && coop_session_same_world(sb)); i++) {
            coop_session_tick(sa), coop_session_tick(sb);
            ns_sleep_ms(5);
        }
        CHECK(coop_session_same_world(sa) && coop_session_same_world(sb) && coop_session_connected(sa));
        strcpy(wb.stage, "D100"), wb.room = 4;   /* B walks into a dungeon */
        sshd_world_encode(&wb, b2);
        coop_session_set_world(sb, b2, sizeof b2);
        for (int i = 0; i < 100 && coop_session_same_world(sa); i++) {
            coop_session_tick(sa), coop_session_tick(sb);
            ns_sleep_ms(5);
        }
        uint8_t got[COOP_WORLD_MAX];
        int gl = 0;
        SshdWorldId seen;
        CHECK(!coop_session_same_world(sa) && coop_session_partner_world(sa, got, sizeof got, &gl) && sshd_world_decode(got, gl, &seen) && !strcmp(seen.stage, "D100") && seen.room == 4);
        CHECK(!coop_session_send_event(sa, COOP_EV_WORLD, "x", 1));   /* transport events are not the game's to send */
        CHECK(coop_session_send_event(sa, COOP_EV_GAME_FIRST + 5, "hi", 2));
        for (int i = 0; i < 100 && !SB.events; i++) { coop_session_tick(sa), coop_session_tick(sb); ns_sleep_ms(5); }
        CHECK(SB.events == 1 && SB.last_ev == COOP_EV_GAME_FIRST + 5);
        CHECK(SA.connected_cb == 1 && SA.host_cb == 1 && SA.my_role == COOP_ROLE_LINK && SB.connected_cb == 1 && SB.host_cb == 0 && SB.my_role == COOP_ROLE_ZELDA);
        CHECK(SA.joined == 1);
        CHECK(SB.joined == 1 && SA.notices >= 3 && SB.notices >= 2);
    }

    /* ---- B leaves (BYE), a guest that wants Link is refused: role taken; another build is refused; a wrong code never connects */
    coop_net_leave(B.n);
    CHECK(WAIT((coop_net_info(A.n, &ia), !ia.partner_up), 1500));
    CHECK(SA.kinds[COOP_SES_N_PARTNER_LOST] >= 1);
    {
        Peer D;
        mk(&D, "Dup", COOP_ROLE_LINK, 0, NULL, 47811, 100, 0xD4);
        CHECK(coop_net_join(D.n, "127.0.0.1:47802", code));
        CHECK(WAIT((coop_net_info(D.n, &ib), ib.state == COOP_S_REFUSED), 3000) && ib.refuse_reason == COOP_REFUSE_ROLE_TAKEN);
        coop_net_destroy(D.n);
        Peer E;
        mk(&E, "OtherBuild", COOP_ROLE_ANY, 0, NULL, 47812, 101, 0xE5);
        CHECK(coop_net_join(E.n, "127.0.0.1:47802", code));
        CHECK(WAIT((coop_net_info(E.n, &ib), ib.state == COOP_S_REFUSED), 3000) && ib.refuse_reason == COOP_REFUSE_BUILD);
        coop_net_destroy(E.n);
        Peer F;
        mk(&F, "WrongCode", COOP_ROLE_ANY, 0, NULL, 47813, 100, 0xF6);
        CHECK(coop_net_join(F.n, "127.0.0.1:47802", "WRONG123"));
        ns_sleep_ms(1500);
        coop_net_info(F.n, &ib), coop_net_info(A.n, &ia);
        CHECK(ib.state == COOP_S_JOINING && !ia.partner_up && ia.rx_bad > 0);
        coop_net_destroy(F.n);
        /* a guest from another invite code path: the invite carries the code */
        char inv[COOP_INVITE_LEN];
        CHECK(coop_net_invite_make(LOOP, PORT_HOST, code, inv));
        Peer G;
        mk(&G, "ByInvite", COOP_ROLE_ANY, 0, NULL, 47814, 100, 0x77);
        CHECK(coop_net_join(G.n, inv, ""));
        CHECK(WAIT((coop_net_info(G.n, &ib), ib.state == COOP_S_CONNECTED), 3000) && ib.my_role == COOP_ROLE_ZELDA);
        coop_net_destroy(G.n);
        CHECK(!coop_net_join(B.n, "not an address", "") && coop_net_error(B.n)[0]);
        CHECK(!coop_net_join(B.n, "SSHD-AAAA-BBBB-CCCC-DDDD-EEEE", "") && coop_net_error(B.n)[0]);
    }

    /* ---- B restarts (a new session from another port) and the host takes it back; the new session starts its counters again */
    CHECK(coop_net_join(B.n, "127.0.0.1:47802", code));
    CHECK(WAIT((coop_net_info(B.n, &ib), ib.state == COOP_S_CONNECTED), 3000));
    CHECK(WAIT((coop_net_info(A.n, &ia), ia.partner_up), 1000));
    {
        uint8_t w[SSHD_WIRE_SIZE];
        SshdPlayerState s;
        memset(&s, 0, sizeof s);
        s.max_health = 4;
        sshd_wire_encode(&s, w);
        int before = A.rx;
        CHECK(coop_net_send_state(B.n, w, sizeof w) && WAIT(A.rx == before + 1, 1000));
    }
    coop_session_destroy(SSA), coop_session_destroy(SSB), SSA = SSB = NULL;
    coop_net_destroy(B.n);   /* sends BYE */
    CHECK(WAIT((coop_net_info(A.n, &ia), !ia.partner_up), 1500));
    CHECK(!coop_net_send_state(A.n, "x", 1));   /* nobody to send to */
    coop_net_leave(A.n);
    CHECK((coop_net_info(A.n, &ia), ia.state == COOP_S_OFF));
    coop_net_destroy(A.n);
    ns_close((ns_sock)raw);

    printf("%s: test_coop_session (%d checks, %d failed)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
