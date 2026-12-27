/* coop_net.h - SSHD co-op transport: UDP peer to peer, two players (Link + Zelda), LAN presence, invite codes, reliable events.
 *
 * Design and several routines (SipHash-2-4 datagram tag keyed by the join code, stateless challenge cookie, session ids, presence flags, UTF-8
 * player names) come from the sister Breath of the Wild project's co-op layer (runtime/coop_net.c), which was ported from Savage Wind Co-op
 * (github.com/Jaumjvrs/SavageWind-Coop, Revivedx/SavageWindRecomp), MIT License, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors.
 * Everything specific to that game (actors, enemies, objects, PC dialect, IPv6 address book, STUN, UPnP, wire compression, 4 players) is gone.
 * Unlike that project's file this one has NO globals: one CoopNet per instance, so a test can run both peers in one process.
 *
 * Wire summary (all integers little endian, see coop_net.c and sshd/coop/README.md):
 *   session datagram (UDP 47800): magic "SSCO" | version(1) | kind | flags(2) | session(8) | echo(8) | seq(4) | payload | tag(8, SipHash-2-4 of all before it)
 *   presence datagram (UDP 47801): 64 bytes, magic "SSCP", game tag "SSHD", never a secret.
 * A peer of that project can never half-join: the magics differ from its ("SWCO" / "SWCP" / "SWCV"...) and from the stream layer's ("SSVT"), the tag is keyed
 * with a different constant, and a HELLO that carries another game tag is answered with REFUSE(COOP_REFUSE_GAME).
 * Threading: coop_net_create starts one worker thread (both sockets). Every API call is thread safe. Callbacks run on the worker thread and must not
 * call back into coop_net_destroy. The runtime polls notices / events from its own thread (see PORTED.md). */
#ifndef COOP_NET_H
#define COOP_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COOP_GAME_TAG "SSHD"
#define COOP_PROTOCOL 1u                 /* SSHD co-op protocol line (the sister project's is 106+): bump on any wire change */
#define COOP_PORT_SESSION 47800
#define COOP_PORT_PRESENCE 47801
#define COOP_MAGIC_SESSION 0x4f435353u   /* bytes 'S' 'S' 'C' 'O' */
#define COOP_MAGIC_PRESENCE 0x50435353u  /* bytes 'S' 'S' 'C' 'P' */
#define COOP_NAME_LEN 24                 /* a player's name in bytes, NUL included (UTF-8, coop_name_ok) */
#define COOP_MODEL_LEN 12                /* the device model ("Quest 3S", "PC"), NUL included, printable ASCII */
#define COOP_CODE_LEN 9                  /* join code text: 8 Crockford base32 chars + NUL (40 bits) */
#define COOP_INVITE_LEN 32               /* "SSHD-ABCD-EFGH-JKMN-PQRS-TVWX" + NUL */
#define COOP_STATE_MAX 256               /* the largest state payload (sshd_wire's player state is 96 bytes) */
#define COOP_EVENT_DATA 96               /* the largest reliable event payload */
#define COOP_HEADER_LEN 28
#define COOP_TAG_LEN 8

enum { COOP_ROLE_LINK = 0, COOP_ROLE_ZELDA = 1, COOP_ROLE_ANY = 2, COOP_ROLE_COUNT = 3 }; /* ANY: a guest takes what the host did not */

/* Reliable event types: 1..63 are the transport's and the session's (coop_session.h), 64.. the game's. */
enum { COOP_EV_WORLD = 1, COOP_EV_GAME_FIRST = 64 };

enum { COOP_REFUSE_GAME = 1, COOP_REFUSE_VERSION, COOP_REFUSE_BUILD, COOP_REFUSE_FULL, COOP_REFUSE_ROLE_TAKEN, COOP_REFUSE_REMOVED };

/* presence flags */
enum {
    COOP_PRES_IN_WORLD = 1,      /* the player's save is loaded and a world is up */
    COOP_PRES_HOSTING = 2,       /* a room is open here (port: where) */
    COOP_PRES_USUALLY_HOST = 4,  /* the player chose "I usually host" */
    COOP_PRES_HAS_GUEST = 8,     /* (hosting) the partner is connected */
    COOP_PRES_GUEST = 16,        /* joined to another player's room */
    COOP_PRES_FULL = 32,         /* (hosting) no place for one more */
    COOP_PRES_ALL = 63
};

typedef struct {
    uint64_t device_id;          /* stable per install, never 0 */
    char name[COOP_NAME_LEN];
    char model[COOP_MODEL_LEN];
    uint8_t role;                /* COOP_ROLE_LINK / ZELDA / ANY */
    bool in_world, usually_host;
} CoopPresenceInfo;

typedef struct {
    uint64_t device_id;
    char name[COOP_NAME_LEN];
    char model[COOP_MODEL_LEN];
    uint8_t role, flags, version;  /* flags: COOP_PRES_*; version: the sender's COOP_PROTOCOL (another one: that device needs the update) */
    uint16_t port;               /* (HOSTING) the room's UDP port */
    uint32_t room_id;            /* (HOSTING) changes with every room the sender opens */
    char addr[64];               /* the sender's IPv4 address as text */
    double age_s;                /* since its last presence datagram */
} CoopPeer;

/* what happened, polled with coop_net_next_notice */
enum {
    COOP_N_NONE,
    COOP_N_HOSTING,        /* host: the room is open */
    COOP_N_GUEST_JOINED,   /* host: the partner connected (name, role) */
    COOP_N_GUEST_LOST,     /* host: the partner went silent (5 s) */
    COOP_N_GUEST_BACK,     /* host: ... and came back */
    COOP_N_CONNECTED,      /* guest: the host welcomed us (name, role = ours) */
    COOP_N_HOST_LOST,      /* guest: the host went silent (5 s) */
    COOP_N_HOST_BACK,
    COOP_N_REFUSED,        /* guest: refused (arg = COOP_REFUSE_*) */
    COOP_N_STOPPED         /* the session ended (leave, or removed) */
};
typedef struct { int kind, arg; char name[COOP_NAME_LEN]; uint8_t role; } CoopNotice;

typedef struct {
    void *user;
    /* worker thread, after the datagram was accepted and is newer than the last: the partner's player state, opaque */
    void (*on_state)(void *user, const uint8_t *data, int len, uint32_t seq);
    /* worker thread: a whole POSE message arrived (all its fragments; newest wins, an older or incomplete one is dropped). The buffer is valid only during the call. */
    void (*on_pose)(void *user, const uint8_t *data, int len);
    void (*log)(void *user, const char *line);
} CoopNetHooks;

typedef struct {
    uint64_t device_id;          /* 0: made at random */
    char name[COOP_NAME_LEN];    /* ours; "" = "Player" */
    char model[COOP_MODEL_LEN];
    uint8_t role;                /* the role we want (host: ours; guest: Link, Zelda or ANY) */
    uint32_t game_build;         /* the runtime puts the generated-code id here; both sides non-zero and different: REFUSE(BUILD) */
    uint32_t bind_ip;            /* host byte order; 0 = any. Tests: 127.0.0.1 */
    uint16_t presence_port;      /* 0 = COOP_PORT_PRESENCE */
    uint16_t guest_port;         /* the UDP port a guest session binds: 0 = any free one (tests pin it) */
    uint32_t state_stale_ms;     /* partner pings but sends no player state for this long: counted as lost (0 = 15000; tests shorten it) */
    bool no_broadcast;           /* tests: presence goes only to presence_to[] */
    char presence_to[4][32];     /* extra unicast presence targets "ip[:port]" */
    CoopNetHooks hooks;
} CoopNetCfg;

typedef struct {
    int port;                    /* 0: COOP_PORT_SESSION; -1: any free port (tests) */
    char code[COOP_CODE_LEN];    /* "" = open room */
    bool lan_only;               /* admit only private / link-local / loopback addresses (a pair room has no code) */
    char room_name[COOP_NAME_LEN];
} CoopHostCfg;

enum { COOP_S_OFF, COOP_S_HOSTING, COOP_S_JOINING, COOP_S_CONNECTED, COOP_S_LOST, COOP_S_REFUSED };
typedef struct {
    int state;                   /* COOP_S_*; HOSTING with partner_up says whether the guest is connected */
    bool host, partner_up;
    int my_role;                 /* the role this device plays (assigned: a guest may have asked for ANY) */
    int partner_role;
    char partner_name[COOP_NAME_LEN];
    uint64_t partner_device;
    int refuse_reason;
    int port;                    /* host: the bound port */
    uint32_t room_id;
    int rtt_ms;                  /* -1 unknown */
    uint64_t tx_state, rx_state, rx_old, rx_lost, rx_bad, rx_wrong_game;
    uint64_t tx_pose, rx_pose, rx_pose_incomplete, tx_pose_bytes;  /* POSE messages (runtime/coop/coop_pose.c): sent, received whole, dropped incomplete, wire bytes sent */
} CoopNetInfo;

typedef struct CoopNet CoopNet;

CoopNet *coop_net_create(const CoopNetCfg *cfg);   /* the worker starts; nothing is sent until presence / host / join */
void coop_net_destroy(CoopNet *n);

/* ---- session */
bool coop_net_host(CoopNet *n, const CoopHostCfg *cfg);
/* peer: "1.2.3.4", "1.2.3.4:47800" or an invite ("SSHD-..."); code: "" (an invite carries its own). Dotted IPv4 only (TODO: names, IPv6). */
bool coop_net_join(CoopNet *n, const char *peer, const char *code);
void coop_net_leave(CoopNet *n);                   /* ends host / guest (BYE to the partner) */
void coop_net_test_drop(CoopNet *n);               /* tests: end the session WITHOUT a BYE, like a killed process */
void coop_net_info(CoopNet *n, CoopNetInfo *out);
const char *coop_net_error(CoopNet *n);            /* last start failure ("" none) */
uint64_t coop_net_device_id(CoopNet *n);           /* ours (made at random when the config had 0) */
bool coop_net_next_notice(CoopNet *n, CoopNotice *out);

/* ---- the player-state channel (unreliable, newest wins). Call from the game thread about 20..30 times a second. */
bool coop_net_send_state(CoopNet *n, const void *data, int len);  /* false: not connected */
bool coop_net_get_state(CoopNet *n, uint8_t *out, int cap, int *len, uint32_t *seq, double *age_s); /* the newest received; false: none yet */

/* ---- the aux channel: a second unreliable channel next to the player state (enemy snapshots, sshd_enemy.h). Each datagram is delivered whole and in order
 * (an older one that arrives late is dropped); up to COOP_AUX_Q are kept until polled, the oldest goes first when the game is slow to poll. */
#define COOP_AUX_Q 16
bool coop_net_send_aux(CoopNet *n, const void *data, int len);          /* len 1..COOP_STATE_MAX; false: not connected */
bool coop_net_next_aux(CoopNet *n, uint8_t *out, int cap, int *len);    /* the oldest queued datagram; false: none */
/* ---- the pose channel (unreliable, newest wins): one message up to COOP_POSE_MAX bytes (the partner's Link bone pose, runtime/coop/coop_pose.c), split into datagrams
 * of COOP_POSE_FRAG bytes and put together again; a message with a lost fragment is dropped whole. Call from any thread, 20..30 times a second. */
#define COOP_POSE_MAX 30000
#define COOP_POSE_FRAG 1000
bool coop_net_send_pose(CoopNet *n, const void *data, int len);  /* false: not connected or too big */

/* ---- reliable, ordered events (resent until acknowledged) */
bool coop_net_send_event(CoopNet *n, uint16_t type, const void *data, int len);  /* false: not connected, queue full, or len too big */
bool coop_net_next_event(CoopNet *n, uint16_t *type, void *data, int *len);       /* data: COOP_EVENT_DATA bytes */

/* ---- presence / LAN discovery (UDP 47801) */
void coop_net_presence_set(CoopNet *n, const CoopPresenceInfo *me);  /* NULL: stop sending and listening */
void coop_net_presence_pause(CoopNet *n, bool paused);               /* the app is in the background */
int coop_net_peers(CoopNet *n, CoopPeer *out, int max);              /* other devices heard within 4 s, newest first */

/* ---- pure helpers (no instance), tested on their own */
uint64_t coop_siphash24(uint64_t k0, uint64_t k1, const uint8_t *in, size_t len);
void coop_net_make_code(char out[COOP_CODE_LEN]);                    /* a random join code */
bool coop_net_invite_make(uint32_t ip_host_order, uint16_t port, const char *code, char out[COOP_INVITE_LEN]);
bool coop_net_invite_parse(const char *text, uint32_t *ip_host_order, uint16_t *port, char code[COOP_CODE_LEN]);
bool coop_net_is_invite(const char *text);
int coop_utf8_char(const char *str, int avail, uint32_t *cp);
bool coop_name_ok(const char *s);
void coop_name_clean(const char *name, char out[COOP_NAME_LEN]);
bool coop_net_lan_address(uint32_t ip_host_order);                   /* 10/8, 172.16/12, 192.168/16, 169.254/16, 127/8 */
uint64_t coop_net_now_ns(void);

/* datagram framing, exposed for the tests (and a future relay) */
enum { COOP_K_HELLO = 1, COOP_K_CHALLENGE, COOP_K_WELCOME, COOP_K_REFUSE, COOP_K_STATE, COOP_K_EVENT, COOP_K_PING, COOP_K_PONG, COOP_K_BYE, COOP_K_AUX,
       COOP_K_POSE /* header seq: message number, header flags: fragment index << 8 | fragment count */ };
typedef struct { uint8_t version, kind; uint16_t flags; uint64_t session, echo; uint32_t seq; } CoopHdr;
void coop_key_from_code(const char *code, uint64_t *k0, uint64_t *k1);
int coop_frame_pack(uint8_t *out, int cap, const CoopHdr *h, const void *payload, int plen, uint64_t k0, uint64_t k1); /* length, or -1 */
int coop_frame_unpack(const uint8_t *in, int n, uint64_t k0, uint64_t k1, CoopHdr *h, const uint8_t **payload); /* payload length, or -1 (not ours / bad tag) */

#ifdef __cplusplus
}
#endif
#endif
