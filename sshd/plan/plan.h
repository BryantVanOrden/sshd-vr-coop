// Session plan ("Plan a session") for SSHD. Ported from the sister Breath of the Wild project's runtime/plan.h, game-independent parts only.
//
// One plan = 1-4 people. Per person: name, role (Link or Zelda), VR or flat, the input (headset / gamepad / keyboard), WHICH DEVICE RENDERS for them
// (this PC, a phone, or their own standalone headset), the save slot, whether the KAT Walk treadmill is on, and the world group they share (players of
// one group share a world; each group has a host). A locked plan is the same text on every device of the plan; each device decides from it locally.
//
//   sshd/plan/plan.c      the model, plan.ini / plans/<name>.ini, the decisions a device takes from a locked plan
//   sshd/plan/plan_net.c  the LAN: a small datagram "SSPL" on its own port (47830): who is here (presence) and the plan itself (sync)
//
// UI-free on purpose: the ImGui planner comes later and only calls this API. No game, runtime or co-op dependency: the host app describes itself once with
// plan_set_host() (device id, name, role, data directory, trust, compute list) before plan_start().
// Off switch: SSHD_PLAN=0 (nothing here does anything, the log says so once). Every decision logs one line "[plan] ...".
#ifndef SSHD_PLAN_H
#define SSHD_PLAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLAN_PORT 47830   // UDP (the sister project: 47610). Both games can run on one LAN.
#define PLAN_MAX 4
#define PLAN_NAME 24      // a player's / device's name in bytes, NUL included
#define PLAN_TITLE 32
#define PLAN_SAVE_SLOTS 3 // the game's player files 1..3 inside ONE wiiking2.sav (the 4th record there is the autosave; see sshd/docs/save-format.md)
enum { PLAN_IN_HEADSET = 0, PLAN_IN_GAMEPAD = 1, PLAN_IN_KEYBOARD = 2 };
enum { PLAN_ROLE_NONE = 0, PLAN_ROLE_HEADSET = 1, PLAN_ROLE_COMPUTE = 2 };   // a device in the plan: a headset, or a PC / phone that runs the game
enum { PLAN_CHAR_LINK = 0, PLAN_CHAR_ZELDA = 1, PLAN_CHAR_COUNT = 2 };
enum { PLAN_RENDER_PC = 0, PLAN_RENDER_PHONE = 1, PLAN_RENDER_HEADSET = 2 };  // which device renders this player's view; HEADSET = standalone on their own headset

typedef struct {
    char name[PLAN_NAME];        // the player's name
    int character;               // PLAN_CHAR_LINK / PLAN_CHAR_ZELDA
    int vr;                      // 1: plays in VR (needs a headset), 0: flat screen
    int input;                   // PLAN_IN_* (a VR player uses the headset's controllers)
    int pad;                     // PLAN_IN_GAMEPAD: gamepad number 1..4 on the device it runs on (0: any)
    int render;                  // PLAN_RENDER_*
    int save_slot;               // 1..PLAN_SAVE_SLOTS: the game's file slot in wiiking2.sav (NOT a save_N folder: those are save-data types). One world on one device = one file
    int kat;                     // 1: the KAT Walk treadmill drives this player's walking (needs vr)
    uint64_t headset_id;         // vr: the headset (its device id; 0: not chosen yet)
    char headset_name[PLAN_NAME];
    uint64_t compute_id;         // the PC / phone the game runs on; 0: the player's own headset (standalone)
    char compute_name[PLAN_NAME];
    int slot;                    // 1.. among the players on the same compute
    int group;                   // 0..3: players with the same group share a world
} PlanPlayer;

typedef struct {
    uint64_t id;                 // random, the plan's identity (0: an empty draft)
    char name[PLAN_TITLE];
    uint32_t version;            // +1 at every change of a locked plan, lock and unlock
    uint64_t stamp;              // unix seconds of the last lock / unlock (which of two different plans is newer)
    bool locked;
    uint64_t sender_id;          // the device that locked it
    char sender_name[PLAN_NAME];
    int nplayers;                // 1..PLAN_MAX
    PlanPlayer p[PLAN_MAX];
    int host[PLAN_MAX];          // per group: the index of the player that hosts it (-1: none / nobody in it)
} Plan;

typedef struct PlanDevice PlanDevice;
// ---- what the host app tells the plan about itself (call once, before plan_start; NULL fields have sane defaults)
typedef struct {
    uint64_t device_id;                               // this device's stable id (non-zero)
    const char *device_name;                          // "GAMING-PC", the headset's name
    int role;                                         // PLAN_ROLE_*
    int slots;                                        // how many players this device can run (a PC: 4, a phone / headset: 1)
    const char *data_dir;                             // where plan.ini, plans/ and plan-trust.txt live ("." default)
    bool (*is_trusted)(void *ctx, uint64_t id);       // optional: a device the user already trusts (a plan from it is taken without asking)
    int  (*list_computes)(void *ctx, PlanDevice *out, int max);   // optional: computes known from the stream presence (merged into plan_net_devices)
    void *ctx;
} PlanHost;
void plan_set_host(const PlanHost *h);
uint64_t plan_device_id_for(const char *device_name);   // the stable id of a device of that name (planner and stream client agree on it)
void plan_set_logger(void (*fn)(const char *line));   // default: stderr
void plan_log(const char *fmt, ...);
const PlanHost *plan_host(void);

// ---- the switch, the start
bool plan_enabled(void);                 // SSHD_PLAN != 0
void plan_start(void);                   // once: loads plan.ini and starts the LAN thread
void plan_stop(void);                    // stops the LAN thread (tests; the app just exits)
uint64_t plan_my_id(void);
void plan_my_name(char out[PLAN_NAME]);
int  plan_my_role(void);
int  plan_my_slots(void);

// ---- the plan
void plan_make_default(Plan *p, int players);        // a fresh draft: n players, one world, Link first then Zelda, flat, each on this device when it is a compute
void plan_get(Plan *out);                            // the current plan (draft or locked)
bool plan_active(void);                              // enabled and the current plan is locked
void plan_edit(const Plan *p);                       // the planner's draft replaces the current plan (refused while locked); saved to plan.ini
void plan_fix(Plan *p);                              // names made valid, slots counted, hosts chosen, ids of unchosen things 0: what every edit runs through
bool plan_lock(void);                                // lock in: version + 1, saved, sent to every device of the plan. false: not valid
void plan_unlock(void);                              // ends it here and everywhere
bool plan_validate(const Plan *p, char *why, size_t cap);   // false: something is missing, the sentence says what
void plan_summary(const Plan *p, char *out, size_t cap);    // "Alex, Ana: 2 players, one world"

// ---- the text: one format for plan.ini, the presets and the LAN datagram
int  plan_to_text(const Plan *p, char *out, size_t cap);    // bytes written (0: does not fit)
bool plan_from_text(const char *text, Plan *out);
// named plans (plans/<name>.ini)
int  plan_presets(char names[][PLAN_TITLE], int max);       // newest first
bool plan_preset_save(const Plan *p, const char *name);
bool plan_preset_load(const char *name, Plan *out);         // as a draft (unlocked, a new id)
bool plan_preset_delete(const char *name);
bool plan_last(Plan *out, char *line, size_t cap);          // "Same as last time": the last locked plan (plans/_last.ini) as a draft, with its one line

// ---- who is who in the plan
int  plan_player_of_device(const Plan *p, uint64_t id, int skip);
int  plan_my_player(const Plan *p);                  // the player whose headset or compute-slot this device is (several: the first); -1 none
bool plan_player_on_me(const Plan *p, int idx);
int  plan_players_here(const Plan *p, int out[PLAN_MAX]);
int  plan_group_size(const Plan *p, int group);
bool plan_my_look(int *character, int *vr, int *save_slot, int *kat);   // the planned player on this device: role, VR or flat, save slot, KAT (false: no plan decides)
bool plan_my_player_name(char *out, size_t cap);

// ---- decisions of a device that holds a locked plan
bool plan_admit(uint64_t headset_id, const char *headset_name, char *msg, size_t cap);   // a compute: may this headset connect? false: msg says "Reserved for Ana - use GAMING-PC"
bool plan_reserved_for(char *who, size_t wcap, char *headset, size_t hcap);              // the first headset player this compute is reserved for
bool plan_my_compute(uint64_t *id, char *name, size_t cap);                              // the headset: the compute planned for this device's player

// ---- the LAN (plan_net.c)
struct PlanDevice {
    uint64_t id;
    char name[PLAN_NAME];
    int role;                    // PLAN_ROLE_*
    int slots;                   // how many players it can run
    int free_slots;              // (a compute) not reserved by the plan it holds
    uint64_t plan_id;            // the plan it holds (0 none) and its version / locked state
    uint32_t plan_version;
    bool plan_locked;
    char addr[32];
    double age_s;
    bool online;                 // heard within the last 5 s
    bool me;
};
int  plan_net_devices(PlanDevice *out, int max);     // the devices heard of on this Wi-Fi merged with host->list_computes; this device first
void plan_net_send_plan(void);                       // the current plan to every device of it (and the broadcast); repeated by itself until they have it
void plan_net_set_port(uint16_t port);               // before plan_start (SSHD_PLAN_PORT overrides). Tests use 47831..47839.
void plan_net_add_peer(const char *ip, uint16_t port);   // an extra unicast target (a typed IP, or a test on 127.0.0.1); before or after plan_start
void plan_net_loopback_only(bool on);                // tests: do not broadcast on the LAN, only the added peers
// A plan that arrived from another device and is waiting for a yes (not a trusted device)
typedef struct { bool pending; char from[PLAN_NAME]; char line[160]; bool you_are; char you[PLAN_NAME]; char on[PLAN_NAME]; bool unlock; uint64_t plan_id; uint32_t plan_version; } PlanOffer;
void plan_offer_get(PlanOffer *out);
void plan_offer_answer(bool accept);                 // Accept / Not now
bool plan_notice_get(char *out, size_t cap);         // "Session plan from <device>: you are <player> on <compute>" after a trusted plan arrived
void plan_notice_clear(void);
void plan_receive(const Plan *p, uint64_t from_id, const char *from_name);   // (plan_net.c -> plan.c) latest version wins, trusted senders at once, others asked once

#ifdef __cplusplus
}
#endif
#endif
