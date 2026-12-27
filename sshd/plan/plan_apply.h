// What a LOCKED plan means for THIS device's game: pure decision, no UI, no settings, no game. The start screen's "Play together" tab (runtime/ui/plan_tab.mm) calls plan_decide()
// when the plan locks and at PLAY, and turns the result into co-op / stream-host / treadmill switches for the run. Tested by sshd/tests/test_plan_apply.c.
//
// Rules (one game process = one player; players on the same compute are not supported yet and are reported in `note`):
//  - this device's player = the first player whose compute-slot or headset is this device (plan_players_here, else plan_player_of_device);
//  - co-op: the player's group has more than one member -> co-op on. The group's host player hosts; every other member joins the address of the device
//    that runs the host player (its compute, or its own headset when standalone), taken from the devices heard on the LAN. Role = the player's character;
//  - stream host: this device is the compute of a VR player whose input is a headset that is another device (render PC / phone) -> the PC streams to it;
//  - KAT: the player's `kat` flag (the serial is a local setting: the treadmill is plugged into this device).
#ifndef SSHD_PLAN_APPLY_H
#define SSHD_PLAN_APPLY_H
#include "plan.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool active;              // the plan is locked and has a player for this device
    int player;               // index into the plan (-1)
    char name[PLAN_NAME];
    int character;            // PLAN_CHAR_*
    int vr;
    int save_slot;            // 1..3 (the game's file; the player picks it on the file-select screen: not selectable from outside yet)
    int kat;
    bool coop;                // exchange player state with the group's other players
    bool coop_host;           // this device opens the room
    char coop_join[48];       // the host's address when joining ("" when hosting or when it has not been heard)
    char coop_host_name[PLAN_NAME];   // the host player's name (a joiner keeps that host's world in its own save folder)
    bool stream_host;         // this device streams its view to the player's headset
    char headset[PLAN_NAME];  // (stream_host) the headset it is for
    bool stream_client;       // this device is the player's headset and another device renders for it
    char stream_addr[48];     // (stream_client) that device's address ("" until it has been heard: presence finds it)
    bool motion;              // VR with tracked controllers: the game gets a dual Joy-Con pair (motion controls)
    char note[200];           // one line: what was decided, or what is missing ("waiting to hear Ana's PC")
    bool problem;             // note says something is wrong (the co-op target is unknown, two players on one device)
} PlanDecision;

// devs: the devices heard (plan_net_devices), may be NULL / 0 (then a joiner has no address yet: problem + empty coop_join)
bool plan_decide(const Plan *p, const PlanDevice *devs, int ndevs, uint64_t my_id, PlanDecision *out);

#ifdef __cplusplus
}
#endif
#endif
