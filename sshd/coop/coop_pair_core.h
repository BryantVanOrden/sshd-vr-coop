// Ported from the sister Breath of the Wild project (runtime/coop_pair_core.h) for SSHD: logic unchanged; the protocol number is COOP_PROTOCOL.
// Play together, the decisions (from that project's coop-pairing notes): who hosts, whom to join, when to ask, when to reconnect.
//
// No network, no settings, no clock of its own: coop_pair_step() is given what is known now (our state, the presence of the
// other devices, the trusted list, the time) and answers with at most one action and the picture for the screens. sshd/coop/coop_pair.c
// does what it says; sshd/tests/test_coop_pair_core.c runs it with invented states and times.
#ifndef COOP_PAIR_CORE_H
#define COOP_PAIR_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "coop_net.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- the election: who hosts when two devices meet
typedef struct {
    uint64_t id;    // the device id
    uint8_t flags;  // COOP_PRES_*: IN_WORLD, HOSTING, USUALLY_HOST, HAS_GUEST, GUEST
} CoopPairWho;
// true: a is the one that should host rather than b. A strict total order (never true both ways), so two devices that both ask
// "who hosts?" with the same facts get the same answer, and two devices can not each decide to be the guest of the other:
//   1. one with a guest already in its room keeps its room;
//   2. "I usually host" (one of them has it);
//   3. one that is hosting (and the other is not);
//   4. one that is in a world (and the other is not);
//   5. the lower device id.
bool coop_pair_outranks(CoopPairWho a, CoopPairWho b);

// ---- the state machine
enum { PAIR_ACT_NONE, PAIR_ACT_HOST, PAIR_ACT_JOIN, PAIR_ACT_YIELD, PAIR_ACT_JOIN_ADDR, PAIR_ACT_STOP };
// HOST: open a room (a pair room: open on the LAN, two players). JOIN: join peer `peer`'s room. YIELD: stop our own room (nobody
// is in it) and join peer `peer`'s. JOIN_ADDR: join the saved address (no presence is heard). STOP: end our guest network.
enum { PAIR_N_NONE, PAIR_N_JOINING, PAIR_N_LOST, PAIR_N_BACK, PAIR_N_UPDATE, PAIR_N_PARTNER_JOINED, PAIR_N_GAVE_UP };

enum { PAIR_S_OFF, PAIR_S_SEARCHING, PAIR_S_SEEN, PAIR_S_WAIT_HOST, PAIR_S_HOSTING, PAIR_S_HOSTING_UP, PAIR_S_ASK, PAIR_S_CAN_JOIN,
       PAIR_S_JOINING, PAIR_S_GUEST, PAIR_S_LOST, PAIR_S_UPDATE, PAIR_S_MANUAL, PAIR_S_COUNT };
enum { PAIR_OFF_SETTING, PAIR_OFF_NO_COOP, PAIR_OFF_VERSION, PAIR_OFF_PC };

#define PAIR_PEERS 8
#define PAIR_QUIET 4
#define PAIR_HOST_DELAY_NS 1500000000ull     // a world is up: wait this long (a presence datagram may be on its way) before opening a room
#define PAIR_WAIT_HOST_NS 6000000000ull      // the other is about to host (it was elected): wait this long for its room, then host
#define PAIR_USUAL_WAIT_NS 120000000000ull   // "I usually host" and a room of one that does not is open: wait this long (from the start) for our own world before joining it
#define PAIR_JOIN_TIMEOUT_NS 20000000000ull  // a join that does not connect is given up
#define PAIR_GRACE_NS 60000000000ull         // a lost partner is tried for this long
#define PAIR_RETRY_NS 5000000000ull          // between two tries to get a lost partner back
#define PAIR_NO_BEACON_NS 10000000000ull     // nothing heard of a partner we know: the saved address is tried, the hint shows
#define PAIR_ADDR_EVERY_NS 60000000000ull    // between two tries of the saved address
#define PAIR_ACT_GAP_NS 3000000000ull        // a network is not started again within this (a start that fails is not retried in a loop)

typedef struct {
    // what is wanted of us
    bool enabled;         // "Find my partner automatically" is on and co-op is possible here (else: status OFF, nothing is done)
    int off_reason;       // (not enabled) PAIR_OFF_*
    bool can_act;         // the game is up with co-op: a network may start (else only the picture is made)
    // us
    uint64_t my_id;
    bool in_world, usually_host, auto_trusted;  // auto_trusted: "Join trusted partners automatically"
    bool net_on, net_host, has_guest, guest_up;
    bool session_active;  // this boot plays in another player's world (coop_session)
    bool have_saved_addr;  // coop_addr is set
    // the others
    const CoopPeer *peers;
    int npeers;
    const uint64_t *trusted;
    int ntrusted;
    int version;          // our co-op protocol (COOP_PROTOCOL): a device with another one has to be updated
    uint64_t now_ns;
} CoopPairIn;

typedef struct {
    int act;       // PAIR_ACT_*
    int peer;      // (JOIN, YIELD) the index in in->peers
    int notice;    // PAIR_N_*
    bool trust;    // (JOIN, YIELD after "Join") add that peer to the trusted partners
} CoopPairOut;

typedef struct {
    int status;           // PAIR_S_*
    int off_reason;
    int peer;             // the peer the status is about (index in the step's peers), -1 none
    int update_peer;      // another peer runs another co-op protocol: "Update the game on <name>'s headset" (-1 none)
    uint64_t peer_id;
    bool prompt;          // ASK: the question is up ("<name> is playing as <character>. Join their world?")
    bool hint_isolation;  // a partner is known and nothing has been heard of it: some routers keep devices from seeing each other
    bool expect_host_me;  // (nobody hosts yet) the election says it is us
} CoopPairView;

typedef struct {
    int phase;                 // 0 idle, 1 hosting (ours), 2 joining (ours), 3 guest (ours), 4 lost
    bool owns_net;             // the running network was started by the pairing (a room made by hand is left alone)
    uint64_t partner_id;       // the room we joined
    uint32_t partner_room;
    uint64_t join_ns, lost_ns, try_ns, addr_ns, world_ns, start_ns, trusted_seen_ns, last_act_ns;
    bool was_up, had_guest, in_world_was;
    uint64_t want_id;          // the player pressed "Join" for this device
    uint64_t prompt_id;        // asked about this device (the prompt stays until answered)
    uint64_t told_update_id;
    struct { uint64_t id; uint32_t room; } quiet[PAIR_QUIET];  // answered "Not now", or left: no prompt and no automatic join for that room
    int nquiet, quiet_next;
    CoopPairView view;
} CoopPair;

void coop_pair_init(CoopPair *p);
// One turn (about ten a second). Fills `out` and p->view.
void coop_pair_step(CoopPair *p, const CoopPairIn *in, CoopPairOut *out);
// What happened to the action (the network call's result), and what the player did
void coop_pair_acted(CoopPair *p, const CoopPairIn *in, const CoopPairOut *out, bool ok);
void coop_pair_answer(CoopPair *p, const CoopPeer *peer, bool join);  // "Join" / "Not now" on the question, or the button
void coop_pair_left(CoopPair *p, const CoopPeer *peer);               // the player left the partner's world on purpose: no automatic return to that room
void coop_pair_net_ended(CoopPair *p);                                // the network ended (by hand, or refused): forget what we owned

bool coop_pair_is_quiet(const CoopPair *p, uint64_t id, uint32_t room);
bool coop_pair_is_trusted(const CoopPairIn *in, uint64_t id);
// The peer that hosts and that we could join: fresh, hosting, room not full, no better host among the others. -1: none.
int coop_pair_best_host(const CoopPairIn *in);

#ifdef __cplusplus
}
#endif
#endif
