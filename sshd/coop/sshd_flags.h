/* sshd_flags.h - co-op flag rules for Skyward Sword HD: which flag sets are shared, which are per player, quest-reward mirror grants, the shared wallet.
 * Pure C, no game memory: the runtime (runtime/coop/coop_flags.c) feeds it the changes it sees in the game's flag managers and applies what it
 * returns. Spec: sshd/docs/coop-story-design.md ("One-time things"). Everything is OFF until sshd_flags_init(..., enabled = true): a disabled
 * router reports nothing, sends nothing and applies nothing, so single player is untouched.
 *
 * Rules (set -> route):
 *   STORY    shared    (the world: quest progress, bosses; includes the NPCs' "reward already given" flags)
 *   SCENE    shared    (doors, switches, blocks) EXCEPT the registered pickup ids (heart pieces, one-time rupee spots): per player
 *   DUNGEON  shared    (one key count, one boss door)
 *   ENEMY    shared    (defeated one-time enemies)
 *   ITEM     per player (what you own)       TBOX  per player (each chest opens once for EACH player)       SKIP  per player (cutscenes seen)
 * Per-player sets never cross the wire: each game keeps its own, saved with its own save (see sshd_save_overlay_world for the join copy).
 * Quest rewards: a STORY flag with a registered reward rule (flag -> item, count) that is set locally also sends a GRANT event; the partner gives the
 * item once (serial numbers dedupe a resend). The grant is only ever sent by the player who earned it, so a flag that arrives FROM the partner
 * never sends a second grant. Rupees: one shared wallet, kept by delta events (each carries the sender's resulting total for the log).
 *
 * Wire (events of coop_net, little endian). Types SSHD_EV_*:
 *   FLAGS (64): ver(1)=1 | set(1) | n(1) | rsvd(1) | stage[8] | n * { id u16, value u16 }          size 12 + 4n, n <= 21
 *   GRANT (65): ver(1)=1 | kind(1)=0 | rsvd(2) | serial u32 | item u16 | count u16 | story_flag u16 | rsvd(2)   size 16
 *   WALLET(66): ver(1)=1 | rsvd(3) | serial u32 | delta s32 | total u32                                          size 16
 *   RESYNC(67): ver(1)=1 | reason(1) | rsvd(2)                                                                  size 4   "send me your whole shared state again"
 * FLAGS byte 3 (was reserved) = flags: bit0 SNAPSHOT: the sender's full current state of that set, SETS ONLY (value != 0), for the stage named in the
 * header. A receiver that is not in that stage drops it (never queues it: the partner's whole scene table must not flood the pending queue). Old receivers ignore the bit.
 *
 * FLAGS byte 3 bits 1..7 = the sender's story step + 1 when it queued these changes (0 = not said). STORY STEPS (sshd_story.h, on whenever the my_story hook is
 * there; sshd_flags_story_gate(false) turns them off):
 *   - a story flag of the partner is applied only when it is SIDE, or when my own step is PAST the step it carries; else it is HELD (newest value per flag) and
 *     applied by sshd_flags_story_release() once my step has passed it. A milestone flag is never applied: a game reaches a step by playing it or by a reload.
 *   - never backwards: a story value lower than mine is refused unless my value came from the partner in the first place and my game has not changed it since
 *     (the game that raised a flag is the one that may lower it), or the flag is one the story itself clears (sshd_story_cleared_by_story).
 *   - my own change of a story flag drops what was held for it: my game has played that part itself.
 *   - scene / dungeon / enemy flags from a partner who is AHEAD of me in the story are not taken (the stage is in another state there), except the scene flags a
 *     door of mine reads (sshd_flags_ahead_release); scene flags are kept for when I catch up, and I then also ask for its state again. At the same step, or from a partner behind me, they are shared as before.
 *
 * Safeguards (ideas from ss-coop's flag_sync.py, CC0, rewritten): every FLAGS entry already names ONE flag with its new value, so a receiver replays exactly what
 * changed and never overwrites a whole word (two players setting different bits of one word both keep theirs). Mass-clear brake: more than SSHD_BRAKE_CLEARS clears
 * (value 0) inside SSHD_BRAKE_WINDOW_MS is a reset or a load, not play: outgoing clears are dropped (the partner keeps its progress), incoming clears are HELD
 * (logged, counted) and only applied after sshd_flags_held_confirm(). Sets always pass: progress is only ever added across a load. */
#ifndef SSHD_FLAGS_H
#define SSHD_FLAGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sshd_story.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_EV_FLAGS 64
#define SSHD_EV_GRANT 65
#define SSHD_EV_WALLET 66
#define SSHD_EV_RESYNC 67
#define SSHD_EV_STEP 68             /* ver(1)=1 | step + 1 (1) | rsvd(2)      size 4   "my story step is now this" (sent when it changes and at connect) */
#define SSHD_EV_OWNED 69            /* ver(1)=1 | n(1) | step + 1 (1) | rsvd(1) | n * item u16     size 4 + 2n, n <= 46   "the key items I own" (at connect / resync) */
#define SSHD_OWNED_MAX 46
#define SSHD_RESYNC_SIZE 4
#define SSHD_STEP_SIZE 4
/* ---- one adventure or two
 * Two games that are within SSHD_STORY_FAR story steps when they meet are one adventure: both keep the same random number for it in their co-op folder (never in the
 * game's save), and later any distance is fine. Without the same number AND further apart = two adventures (another save slot, a 100% file beside a new game):
 * NOTHING passes on its own (no story, no switches, no items, no rupees) until both say "this is our shared adventure" or one joins the other.
 * A partner whose number is not known (an older build): its story, doors and grants beyond SSHD_STORY_FAR stay out. */
#define SSHD_STORY_FAR 4
#define SSHD_EV_ADV 70              /* ver(1)=1 | bit0 answer wanted, bit1 "ours" confirmed | step + 1 (1) | rsvd(1) | mark u64 | nonce u64      size 20 */
#define SSHD_ADV_SIZE 20
/* One adventure, met again (reconnect, a restarted or reloaded game): both send their rupees once and both take the LARGER number, never a sum, up to their own
 * wallet's size. Deltas alone cannot heal a restart: the game that came back older stayed older for ever (two-device run: 4334 beside 4354). */
/* Removing a locked door's chains in a loaded room when the partner unlocks it: on; LARECOMP_COOP_DOOR_LIVE=0 keeps the chains until the next room load.
 * Two devices, D301 room 0: on, the player opens the door and walks through; off, she is told it is locked (the reported case). */
static inline bool sshd_flags_door_live(const char *env) { return !(env && env[0] == '0' && !env[1]); }
#define SSHD_EV_PURSE 71            /* ver(1)=1 | rsvd(3) | total u32     size 8 */
#define SSHD_PURSE_SIZE 8
#define SSHD_ADV_UNKNOWN 0
#define SSHD_ADV_SAME 1
#define SSHD_ADV_OTHER 2
/* What tells one game file from another: the slot, the hero's name, the play time; step = where it stands in the story */
typedef struct { uint8_t slot; uint8_t name[16]; int64_t playtime; int step; } SshdFileId;
#define SSHD_STEP_UNKNOWN 0xff       /* a tag: the sender did not say (an older build): story flags of it wait for a world reload */
#define SSHD_FLAGS_F_SNAPSHOT 1
#define SSHD_BRAKE_CLEARS 4          /* this many clears inside the window trip the brake (a deliberate play action clears 1-2 flags) */
#define SSHD_BRAKE_WINDOW_MS 1500
#define SSHD_HELDQ 64
#define SSHD_FLAGS_PER_EVENT 21
#define SSHD_FLAGS_HDR 12
#define SSHD_GRANT_SIZE 16
#define SSHD_WALLET_SIZE 16
#define SSHD_STAGE8 8

typedef enum {
    SSHD_FS_STORY = 0, SSHD_FS_ITEM, SSHD_FS_TBOX, SSHD_FS_SCENE, SSHD_FS_DUNGEON, SSHD_FS_SKIP, SSHD_FS_ENEMY, SSHD_FS_COUNT
} SshdFlagSet;
typedef enum { SSHD_ROUTE_SHARED = 0, SSHD_ROUTE_PER_PLAYER = 1 } SshdFlagRoute;

typedef struct {
    /* the game side; every pointer may be NULL (that action is skipped) */
    void (*apply_flag)(void *u, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value);  /* a shared flag from the partner, for the stage I am in */
    void (*grant)(void *u, uint16_t item, uint16_t count);                                            /* give an item once (mirror grant) */
    void (*wallet_add)(void *u, int32_t delta);                                                       /* the partner's rupees came in / went out */
    bool (*in_stage)(void *u, const char stage[SSHD_STAGE8]);                                         /* am I in that stage now */
    bool (*send)(void *u, uint16_t type, const void *data, int len);                                  /* a reliable event to the partner */
    void *user;
    /* (after user: older positional initialisers keep working) */
    uint64_t (*now_ms)(void *u);                                                                      /* a clock for the clear brake (NULL: the brake counts one batch at a time) */
    void (*log)(void *u, const char *line);                                                           /* a line for the log (NULL: silent) */
    int (*my_story)(void *u, uint16_t id);                                                            /* my own value of a story flag, < 0 = not readable (NULL: no boss rule) */
    int (*my_item)(void *u, uint16_t id);                                                             /* my own value of an item flag, < 0 = not readable (NULL: no repair of missed key items) */
    void (*reward_note)(void *u, uint16_t story_flag);                                                /* the reward of this story flag has been handled in my game: keep that with the save (NULL: not kept) */
    bool (*backup)(void *u);                                                                          /* copy my save aside before a take-over; false = it failed, nothing is taken (NULL: no backup) */
    int (*door_reads)(void *u, uint16_t scene_flag);                                                 /* SSHD_DOOR_*: what a door / bars actor loaded in my game that reads this flag is (NULL: none) */
    int (*wallet_max)(void *u);                                                                       /* how many rupees my wallet holds (NULL or <= 0: not known) */
} SshdFlagHooks;

typedef struct { uint16_t id, value; } SshdFlagChange;
typedef struct { uint8_t set; char stage[SSHD_STAGE8]; SshdFlagChange c; } SshdFlagOut;
typedef struct { char stage[SSHD_STAGE8]; uint16_t id; } SshdPickup;
typedef struct { uint16_t story_flag, item, count; } SshdReward;
typedef struct { uint8_t set; char stage[SSHD_STAGE8]; uint16_t id, value; } SshdFlagPending;

#define SSHD_OUTQ 96
#define SSHD_PENDQ 128
#define SSHD_SUPPRESS 64
#define SSHD_MAX_PICKUPS 256
#define SSHD_MAX_REWARDS 128
#define SSHD_MAX_MIRROR 256
#define SSHD_MAX_PERSONAL 128
#define SSHD_REPAIRQ 16
#define SSHD_MARKQ 64
/* The answers of door_reads. A door inside a stage (bars, a locked door) may be opened by a partner who is further on. A door that leads on - a dungeon's entrance
 * (35), the Earth Temple's (34), a boss door (204, 156), the bars before a stage exit (203) - stays as my own story has it: I am told, not let through. */
#define SSHD_DOOR_NONE  0
#define SSHD_DOOR_OPENS 1
#define SSHD_DOOR_STORY 2
#define SSHD_AHEADQ 256             /* scene flags of a partner further in the story, waiting for a door of mine or for my step */
#define SSHD_KEEPQ 1024             /* (a whole story state fits: it arrives at every connect and resync) */

typedef struct {
    bool enabled;
    SshdFlagHooks h;
    char stage[SSHD_STAGE8];          /* the stage I am in (sshd_flags_stage_changed) */
    SshdFlagOut outq[SSHD_OUTQ]; int n_out;
    SshdFlagPending pend[SSHD_PENDQ]; int n_pend;        /* shared scene flags of stages I am not in, applied when I get there */
    struct { uint8_t set; char stage[SSHD_STAGE8]; uint16_t id, value; } sup[SSHD_SUPPRESS]; int sup_next;  /* values just applied from the partner (echo guard) */
    SshdPickup pickups[SSHD_MAX_PICKUPS]; int n_pickups;
    SshdReward rewards[SSHD_MAX_REWARDS]; int n_rewards;
    uint16_t mirror_items[SSHD_MAX_MIRROR]; int n_mirror;        /* item-flag ids (= ITEM ids) of key items: owning one gives the partner the same item once */
    uint16_t personal_story[SSHD_MAX_PERSONAL]; int n_personal;  /* story flags kept per player (shop sold-out marks): never sent, never accepted */
    uint64_t clr_tx[16], clr_rx[16]; int clr_tx_n, clr_rx_n;      /* times of the latest clears seen (brake window), ring */
    SshdFlagPending held[SSHD_HELDQ]; int n_held;                 /* incoming clears the brake kept back */
    bool resync_wanted;                                           /* the partner asked for my whole shared state */
    bool boss_go_on;                                              /* the player chose not to wait for their own boss fights (sshd_flags_boss_wait) */
    uint32_t boss_held;                                           /* the partner's flags kept back by the boss rule */
    bool fight; char fight_stage[SSHD_STAGE8];                     /* my own copy of a shared-health boss is standing (sshd_flags_fight) */
    SshdFlagPending keep[SSHD_KEEPQ]; int n_keep;                  /* what arrived meanwhile: applied when the fight is over */
    /* story steps (sshd_story.h) */
    bool story_off;                                               /* sshd_flags_story_gate(false) */
    int step, partner_step, step_sent;                            /* mine as of the last sshd_flags_story_update (-1 = not known), the partner's last word, what I last announced */
    uint16_t hold_val[SSHD_STORY_IDS]; uint8_t hold_tag[SSHD_STORY_IDS];   /* the partner's story flags I have not taken: value, the step it carries (hold_has bit set) */
    uint8_t hold_has[SSHD_STORY_IDS / 8], from_partner[SSHD_STORY_IDS / 8]; /* from_partner: my value of that flag was applied for the partner and my game has not changed it since */
    int n_story_held;
    uint8_t reward_done[SSHD_STORY_IDS / 8];                                /* reward rules already handled in this save (earned here, granted, or repaired) */
    SshdReward repq[SSHD_REPAIRQ]; int n_repq;                              /* rewards whose flag is set here but whose item never came: given by sshd_flags_repair_next */
    struct { char stage[SSHD_STAGE8]; uint16_t id, value; uint8_t tag; } mark[SSHD_MARKQ]; int n_mark;   /* held cutscene-trigger flags (sshd_story_event_mark) */
    uint8_t partner_items[64];                                              /* bit per item id (< 512): what the partner last said it owns (SSHD_EV_OWNED) */
    SshdFlagPending ahead[SSHD_AHEADQ]; uint8_t ahead_tag[SSHD_AHEADQ], ahead_told[SSHD_AHEADQ]; int n_ahead;   /* scene flags of a partner ahead (sshd_flags_ahead_release) */
    uint32_t door_gated;                                                    /* doors here that stay shut for my story (the runtime says so on screen) */
    uint32_t door_opened;                                                   /* of those, applied because a door of mine reads them */
    uint32_t repair_grants;                                                 /* key items the partner owned and I lacked, given at connect (SSHD_EV_OWNED) */
    uint32_t story_held, story_released, back_refused, ahead_dropped;       /* counters: flags held (events), released later, lowerings refused, stage flags of a partner ahead dropped */
    uint32_t tx_serial, rx_serial;     /* grants / wallet events: mine out, the newest of the partner's seen */
    uint32_t rx_wallet_serial;
    uint32_t wallet_last; bool have_wallet;
    /* counters for the log / tests */
    uint32_t brake_tx, brake_rx, held_dropped, resync_rx, resync_tx, snap_rx_dropped;
    uint32_t tx_flags, rx_flags, tx_grants, rx_grants, dup_grants, rejected, tx_wallet, rx_wallet, deferred, applied;
    bool share_items;                                                       /* what is bought or gained reaches both (sshd_share.h): the shop marks are shared */
    /* one adventure or two */
    uint16_t dun_private[8];                                                /* dungeon flag bits that are per player: the runtime marks the small-key count */
    int adv;                                                                /* SSHD_ADV_* */
    bool adv_have, adv_peer_have, adv_my_ok, adv_peer_ok;                   /* my file is known; the partner has said; "this is ours" pressed here / there */
    uint64_t adv_mark, adv_nonce, adv_peer_mark, adv_peer_nonce;            /* adv_mark: what the runtime keeps for this file (0 = none) */
    int adv_peer_step;
    bool purse_due;                                                         /* my total is to be told once (at the next wallet poll) */
    uint32_t adv_dropped;                                                   /* events of another adventure not taken */
} SshdFlagSync;

void sshd_flags_init(SshdFlagSync *s, const SshdFlagHooks *h, bool enabled);
/* rules */
/* The bosses that stay per player (their health is not shared: Moldarach, Demise, the Imprisoned, Levias' parasite, Ghirahim 3's first phase). While MY story
 * flag of that win is not set, what the partner's win sets is kept back: the win's story flags, and every scene / dungeon flag of the arena (for a stage that is
 * also used outside the fight, only while my fight has started). Nothing is stored: my own flags say whether I still have the fight, so the rule holds through a
 * death, a reload, leaving and a disconnect, and keeps nothing back from a player who had won before. My own win sets these flags in my own game; the partner is
 * then asked for its whole state again, which also brings whatever else was kept back. */
bool sshd_flags_boss_held(const SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value);
/* The bosses whose health IS shared: when the partner's copy goes, their win's flags would open my exit and bring out my Heart Container while mine still stands
 * (Scaldera: dungeon flag #2, story #1102, scene #36). While my copy is standing (stage != NULL: its stage) the partner's story flags and that stage's scene and
 * dungeon flags are kept, not applied. NULL (my own blow took it, or I left the room) applies all of them: nothing is lost and nobody is locked in. */
void sshd_flags_fight(SshdFlagSync *s, const char *stage);
void sshd_flags_boss_wait(SshdFlagSync *s, bool wait);   /* false: "go on without my own fight" (asks the partner for its state again) */
SshdFlagRoute sshd_flag_route(const SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id);
bool sshd_flags_add_pickup(SshdFlagSync *s, const char *stage, uint16_t id);                 /* a scene flag that is a single pickup: per player */
bool sshd_flags_add_reward(SshdFlagSync *s, uint16_t story_flag, uint16_t item, uint16_t count);  /* story flag set => the partner gets item x count too */
bool sshd_flags_add_mirror_item(SshdFlagSync *s, uint16_t item);                              /* key item: my item flag 0 -> 1 also gives it to the partner (once) */
bool sshd_flags_add_personal_story(SshdFlagSync *s, uint16_t story_flag);                     /* story flag that is per player (a shop's "bought" mark) */
/* A flag of the ITEM set changed in my game (before -> now). When it is a registered key item that just became owned, the partner gets a GRANT. */
bool sshd_flags_local_item(SshdFlagSync *s, uint16_t item_flag, uint16_t before, uint16_t now);
/* Rule tables as text (the files in sshd/coop/data/): one rule per line, '#' starts a comment.
 *   kind "rewards":  <story flag> <item> [<count>]      kind "pickups":  <stage> <scene flag>
 *   kind "personal": <story flag>                        kind "mirror":   <item id>
 * Numbers are decimal or 0x hex. Returns the number of rules added, -1 on an unknown kind; a malformed line is skipped and counted in *bad (may be NULL). */
int sshd_flags_load_table(SshdFlagSync *s, const char *kind, const char *text, int *bad);
/* The same tables compiled in (sshd_tables_builtin.c, generated from the txt files of sshd/coop/data): the text for one kind, NULL for an unknown kind. */
const char *sshd_flags_builtin_table(const char *kind);
const char *sshd_flag_set_name(int set);
/* the stage I am in changed: queued scene flags for it are applied now. Returns how many were applied. */
int sshd_flags_stage_changed(SshdFlagSync *s, const char stage[SSHD_STAGE8]);
/* A flag changed in MY game (not by a remote apply). Queues it for the partner when its route is shared; returns true when queued. A story flag with a
 * reward rule also sends the GRANT right away. */
bool sshd_flags_local_change(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value);
/* sends the queued changes as FLAGS events (grouped by set and stage); returns the number of events sent */
int sshd_flags_flush(SshdFlagSync *s);
/* an explicit grant (an item given for a quest by a path that is not a story flag); once per call */
bool sshd_flags_local_grant(SshdFlagSync *s, uint16_t item, uint16_t count, uint16_t story_flag);
/* the rupee total in my game (poll it any time); a change not caused by the partner sends a WALLET delta */
bool sshd_flags_wallet_poll(SshdFlagSync *s, uint32_t total);
/* my game's rupee total changed for a reason that is not play (a load, a clamp after the partner's delta): adopt it without sending anything */
void sshd_flags_wallet_reset(SshdFlagSync *s, uint32_t total);
/* an event from the partner (type SSHD_EV_*); false when it is not ours / malformed / a per-player set */
bool sshd_flags_on_event(SshdFlagSync *s, uint16_t type, const void *data, int len);

/* ---- story steps */
void sshd_flags_story_gate(SshdFlagSync *s, bool on);     /* off: the old rules (every shared story flag applied at once) */
bool sshd_flags_story_gated(const SshdFlagSync *s);
/* Reads my step again (call once a frame after the flush, and after a load). When it changed the partner is told (STEP event); when it ROSE and the partner was
 * ahead of or level with the old one, the partner is asked for its state again. Returns my step (-1 = not known). */
int sshd_flags_story_update(SshdFlagSync *s);
/* Applies the held flags my step has passed. Call it at a calm moment (not inside a scene). Returns how many were applied. */
int sshd_flags_story_release(SshdFlagSync *s);
/* Scene flags of a partner who is further in the story are not taken (below), with one exception: a door or bars in front of me must not stay shut while the partner
 * walks through. Those the door_reads hook names are applied at once; the rest is kept and applied when a door that reads it is loaded, or when my step reaches the
 * step it was sent with. Call about twice a second outside scenes (on_event does it itself). Returns how many were applied. */
int sshd_flags_ahead_release(SshdFlagSync *s);
/* Do two stages use the same block of scene / dungeon / enemy flags? (Skyloft outdoors, its houses and interiors are one block;
 * a dungeon and its boss room are one.) The block is the stage file's STIF byte 13. Equal names always do; an unknown name only with itself. */
bool sshd_stage_same_block(const char a[SSHD_STAGE8], const char b[SSHD_STAGE8]);
/* The watcher's "what changed since last frame": dozens of story values at once, or several clears, is a load, not play. */
static inline bool sshd_flags_watch_is_load(unsigned changed, unsigned downs) { return changed > 24 || downs >= 2; }
/* The router's own write of a story flag (apply_flag: released or live) took effect (now == value): the watcher's last-seen value *seen follows it, so it is
 * neither a change of my own nor counted towards a load (50 released at once were). A change of my own in the same frame is still seen. */
void sshd_flags_applied_story(SshdFlagSync *s, uint16_t id, uint16_t value, uint16_t now, uint16_t *seen);
/* My game loaded a file: every value is the file's own now (none "came from the partner"). What is held stays: it is what the partner has. */
void sshd_flags_story_loaded(SshdFlagSync *s);
/* I am about to take the partner's whole world ("Join <partner> here"): nothing is held any more (the reload brings it), nothing "came from the partner". */
void sshd_flags_story_forget(SshdFlagSync *s);
int sshd_flags_story_held(const SshdFlagSync *s);         /* how many of the partner's story flags wait */
/* The title screen / file select stage (F405), where nothing is watched. NOT the other F4 stages: F400 behind the temple, F401 the Sealed Grounds, F402 the Sealed
 * Temple, F403 Hylia's Temple, F404, F406, F407 are played (not every "F4.." is the title: counting them so would share no door and no story step there). */
bool sshd_flags_menu_stage(const char *stage);
/* +1 the partner is ahead of me in the story, -1 behind, 0 level or not known. */
int sshd_flags_story_partner_ahead(const SshdFlagSync *s);
/* Writes my step into a FLAGS event built with sshd_flags_encode (the router does it for what it sends itself). */
void sshd_flags_stamp_step(const SshdFlagSync *s, uint8_t *event);

/* ---- take over the partner's finished step ("she walked up after I had done it"): my story becomes the partner's, live, without a reload.
 * Applies every held story flag of the partner (milestones included) and the cutscene-trigger scene flags of the steps reached by that, gives the key items the partner said it owns and
 * I lack, then asks for the partner's stage state again. The save is copied aside first (backup hook). Call on the game thread at a calm moment (no event, Link
 * in play); the partner should be calm too (its flags then are a state its own game can go on from). Never backwards: refused when the partner is behind me.
 * Limits: the loaded stage keeps its layer and actors until the next stage load (a door, or a reload); switches the partner flipped in OTHER stages while it was
 * ahead were not kept (a world reload, "Join", has those). Returns the number of flags applied (0 = nothing to take), or: */
#define SSHD_TAKE_OFF (-1)        /* story steps off, not connected, or my step is not readable */
#define SSHD_TAKE_BEHIND (-2)     /* the partner is behind me in the story, or its step is not known (an older build) */
#define SSHD_TAKE_NO_BACKUP (-3)  /* the save could not be copied aside: nothing was changed */
#define SSHD_TAKE_FIGHT (-4)      /* my own boss is standing */
#define SSHD_TAKE_FAR (-5)        /* the partner is more than SSHD_STORY_FAR steps on: only "Join" (it asks first) */
int sshd_flags_take_over(SshdFlagSync *s);

/* ---- key items missed earlier (a session without the rule tables, a grant lost with a crash): each side says which registered key items it owns (pass the
 * ids whose item flag is set; the router keeps the registered ones and sends them, 46 an event). The receiver gives itself every one it lacks, unless the sender
 * is AHEAD of it in the story (those come when it gets there). Call at connect and with every resync answer. Returns the number of events sent. */
int sshd_flags_send_owned(SshdFlagSync *s, const uint16_t *owned, int n);
/* playing alone in the shared adventure: step[id] = the partner's story step when it owned item id (-1 = not known; sshd_keep_items_read). What it owned up to my own
 * step and I never got is handed out by the same rules as on a connection (key items now, quest rewards through sshd_flags_repair_next). Returns how many. */
int sshd_flags_solo_items(SshdFlagSync *s, const int16_t *step, int n);
/* Quest rewards the same way (the items of reward_rules.txt that have an item flag: a shield, a bottle ...). The sender's list may hold those too. When the partner
 * owns one, its "given" story flag is set in MY game, I do not own the item and its reward was never handled in this save (sshd_flags_reward_mark: the runtime
 * keeps the handled ones with the save and tells the router at start, so a shield that burned or a letter that was handed on never comes back), it is queued.
 * sshd_flags_repair_next gives one at a time, at a calm moment chosen by the caller: 1 = *out is to be given now (it is marked handled), 0 = nothing waits,
 * -1 = it needs the Adventure Pouch first, -2 = the pouch has no free place (*out says which item waits, for the notice). */
void sshd_flags_reward_mark(SshdFlagSync *s, uint16_t story_flag);
bool sshd_flags_reward_marked(const SshdFlagSync *s, uint16_t story_flag);
int sshd_flags_repair_next(SshdFlagSync *s, bool have_pouch, int free_places, SshdReward *out);
bool sshd_item_needs_pouch(uint16_t item);

/* ---- safeguards */
/* Clears the brake is holding (incoming, not applied yet). Confirm applies them all (returns how many), discard throws them away. */
int sshd_flags_held_count(const SshdFlagSync *s);
int sshd_flags_held_confirm(SshdFlagSync *s);
int sshd_flags_held_discard(SshdFlagSync *s);
/* The partner connected / disconnected: held clears of the old connection are discarded and the brake windows restart. */
void sshd_flags_connection_changed(SshdFlagSync *s, bool up);
/* The game behind the router was thrown away and started again in the same program (Join, back to the title): nothing queued, held or heard of the old one stays. */
void sshd_flags_reset_session(SshdFlagSync *s);
/* My game file is in play (or another one now is): mark = what my co-op folder keeps for it (0 = nothing), nonce = any random number. Tells the partner; the answer
 * settles s->adv. Call again after every load. */
void sshd_flags_adv_identity(SshdFlagSync *s, uint64_t mark, uint64_t nonce);
/* No game file in play (title screen). */
void sshd_flags_adv_none(SshdFlagSync *s);
/* "This is our shared adventure": counts once both have pressed it. My save is copied aside first (the backup hook); false = that failed, or nothing to confirm. */
bool sshd_flags_adv_confirm(SshdFlagSync *s);
/* The marks kept in the co-op folder, one text line per game file (at most cap bytes, NUL terminated).
 * The game keeps no creation date in a save, so "the same file" is: the slot (the autosave counts for every file) and hero name, a play time and story step not
 * before the first marking, and a step at most SSHD_STORY_FAR past the last one. A restored backup from after the first marking matches; a new game or a
 * finished file put into the slot does not.
 * lookup: the mark of this file, or 0. A "carry" line (after "Join") wins.
 * store:  replaces the line of this slot + name. forget: drops the slot's lines (a new game was started in it). carry: the next file takes this mark. */
uint64_t sshd_adv_lookup(const char *text, const SshdFileId *f);
bool sshd_adv_store(char *text, size_t cap, const SshdFileId *f, uint64_t mark);
void sshd_adv_forget(char *text, int slot);
bool sshd_adv_carry(char *text, size_t cap, uint64_t mark);
/* My whole shared story state (set flags with their values), for a partner that connected or asked. value: my value of story flag i (< 0 = none). From *cursor
 * (start at 0); false = the transport took no more: call again later with the same cursor. */
bool sshd_flags_send_story(SshdFlagSync *s, int (*value)(void *user, uint16_t id), void *user, unsigned count, unsigned *cursor, int *sent);
/* A frame that the watcher takes for a load (sshd_flags_watch_is_load): may what it SET still go to the partner as play? Only when my story step stayed or went
 * one on (the end of a scene that cleared two flags), never for dozens of flags or another point of the story (another file). Clears never go. */
static inline bool sshd_flags_load_may_send(int old_step, int new_step, unsigned changed) { return changed <= 24 && old_step >= 0 && new_step >= old_step && new_step - old_step <= 1; }
/* The bits set in now that were not in entry (what the player did while a stage was still settling). id = word * 16 + bit. 0 when more than SSHD_ENTRY_MAX
 * differ: that is the stage's own flags arriving, not a player. */
#define SSHD_ENTRY_MAX 4
int sshd_flags_entry_diff(const uint16_t *entry, const uint16_t *now, int nwords, uint16_t ids[SSHD_ENTRY_MAX]);
/* The partner's events between the network thread and the game thread (the caller locks). The game takes none during a load, on the title screen or after a
 * game over, and a connect alone brings dozens: 64 places lost some. */
#define SSHD_INBOX 1024
#define SSHD_INBOX_DATA 96
typedef struct { struct { uint16_t type, len; uint8_t data[SSHD_INBOX_DATA]; } e[SSHD_INBOX]; int head, n; uint32_t lost; } SshdFlagInbox;
bool sshd_flags_inbox_put(SshdFlagInbox *q, uint16_t type, const uint8_t *data, int len);
bool sshd_flags_inbox_take(SshdFlagInbox *q, uint16_t *type, uint8_t data[SSHD_INBOX_DATA], uint16_t *len);
/* Asks the partner for its whole shared state (call after a load or a reconnect). */
bool sshd_flags_request_resync(SshdFlagSync *s, uint8_t reason);
/* True once (and cleared) when the partner asked for a resync: the runtime then sends its snapshots. */
bool sshd_flags_take_resync(SshdFlagSync *s);
/* apply_flag did not write a flag it was given (a fight room's bars, sshd_doors.h): forget that its echo is expected */
void sshd_flags_not_applied(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], uint16_t id, uint16_t value);
/* Sends the set bits of one flag set as SNAPSHOT events (sets only, grouped, personal ids skipped). words[] are the game's u16 words, bit b of word w is id
 * first_id + 16 w + b. *cursor (start at 0) remembers the bit position so a long set is sent over several calls (max_events per call, 0 = no limit); returns true
 * when everything was sent. Ids >= id_limit are not sent (id_limit 0 = all). Returns false with *cursor kept when the send hook refused. */
bool sshd_flags_send_snapshot(SshdFlagSync *s, int set, const char stage[SSHD_STAGE8], const uint16_t *words, int nwords, int first_id, int id_limit, int *cursor, int max_events);

/* wire codecs (also used by the tests) */
int sshd_flags_encode(int set, const char stage[SSHD_STAGE8], const SshdFlagChange *c, int n, uint8_t out[SSHD_FLAGS_HDR + 4 * SSHD_FLAGS_PER_EVENT]);   /* bytes, 0 = bad args */
bool sshd_flags_decode(const uint8_t *in, int len, int *set, char stage[SSHD_STAGE8], SshdFlagChange *c, int *n);
int sshd_flags_event_flags(const uint8_t *in, int len);   /* the FLAGS byte 3 of an event (SSHD_FLAGS_F_*), 0 when malformed */

/* ---- the save: which byte ranges of one game file (0x53C0 bytes, decomp save_file.h layout, verified for the dungeon flags at 0xa64 in the Switch
 * code) belong to the world and which to the player */
typedef struct { uint32_t off, size; int set; bool world; const char *name; } SshdSaveRegion;
extern const SshdSaveRegion sshd_save_regions[];
extern const int sshd_save_region_count;
/* Copies the WORLD regions (story, dungeon, scene, enemy flags) of one game file from src into dst and leaves everything else of dst (item flags,
 * chest flags, pouch, name, ...) as it was. Both are slot buffers (SSHD_SAVE_SLOT_DATA bytes at least). The caller fixes the CRC. */
void sshd_save_overlay_world(uint8_t *dst_slot, const uint8_t *src_slot);

#ifdef __cplusplus
}
#endif
#endif
