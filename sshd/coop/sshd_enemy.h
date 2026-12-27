/* sshd_enemy.h - the pure part of co-op enemy sharing (no game memory, no sockets): enemy identity, ownership rules, and the wire messages.
 * The model is in sshd/docs/coop-enemies.md. The game side is runtime/coop/coop_enemy.c.
 *
 * Each device runs every enemy the stage loads. ONE player owns an enemy: the owner's copy runs its AI normally and its state goes to the other device,
 * where the copy is a puppet (placed where the owner's is, still running its own update so its colliders exist and the local Link's sword can hit it).
 * Ownership moves by two rules, both ending in a reliable OWN event: the owner hands an enemy over when the partner is clearly nearer (reason
 * SSHD_OWN_NEAR), and a puppet hit by the local Link is claimed by the hitter at once (SSHD_OWN_HIT: the hit reaction already happened on the
 * hitter's device, so the enemy simply continues from there).
 *
 * Wire (little endian). Events (reliable, COOP_EVENT_DATA = 96 bytes max) use SSHD_EV_ENEMY_*; snapshots are an unreliable datagram
 * (coop_net_send_aux, tag SSHD_AUX_ENEMY first byte).
 *   OWN  (type 80, 9 bytes):  stage u16 | key u32 | epoch u8 | owner u8 (0 host, 1 guest) | reason u8
 *   HIT  (type 81, 14 bytes): stage u16 | key u32 | epoch u8 | hp_after u16 | damage u16 | yaw s16 | flags u8
 *   DEAD (type 82, 7 bytes):  stage u16 | key u32 | epoch u8
 *   SNAP (aux, 6 + 28 n bytes): tag u8 (0xE1) | stage u16 | seq u16 | n u8, then n x
 *        key u32 | epoch u8 | flags u8 | hp u16 | pos 3 x f32 | rot 3 x s16 | state u16 (hash of the name of the AI state the owner's copy is in, 0 = unknown)
 */
#ifndef SSHD_ENEMY_H
#define SSHD_ENEMY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* May the partner's hit or death wait because the enemy is the actor of an event running in MY game (its own intro)? Removed or killed then, nothing ends the
 * event (SF_start). Not for ever: a scene that hangs with its actor alive must not keep the enemy alive too. */
#define SSHD_ENEMY_SCENE_WAIT_MS 30000
static inline bool sshd_enemy_wait_scene(uint64_t actor, uint64_t scene_actor, uint64_t waited_ms) {
    return scene_actor && actor == scene_actor && waited_ms < SSHD_ENEMY_SCENE_WAIT_MS;
}
#define SSHD_EV_ENEMY_OWN 80
#define SSHD_EV_ENEMY_HIT 81
#define SSHD_EV_ENEMY_DEAD 82
#define SSHD_EV_ENEMY_DROP 83   /* the killer's device: an item that dropped where the enemy died (the other device makes its own copy) */
#define SSHD_ENEMY_DROP_SIZE 26
#define SSHD_AUX_ENEMY 0xE1
#define SSHD_ENEMY_OWN_SIZE 9
#define SSHD_ENEMY_HIT_SIZE 14
#define SSHD_ENEMY_DEAD_SIZE 7
#define SSHD_ENEMY_SNAP_HEAD 6
#define SSHD_ENEMY_SNAP_ENTRY 28
#define SSHD_ENEMY_SNAP_MAX 8   /* entries in one datagram (6 + 8 * 28 = 230 <= COOP_STATE_MAX) */
#define SSHD_ENEMY_HP_MAX 0x400 /* a health above this is not a health (the field is wrong): the entry is refused */

/* ---- identity ---------------------------------------------------------------------------------------------------------------------------------------
 * Both devices load the same stage layout, so an enemy placed in the stage has the same profile, room, placement id (dAcBase_c::mObjID), params2 and spawn
 * position on both. The key is a hash of those. Enemies made by code (a spawner, a split chuchu) have placement id 0xFFFF and are keyed by spawn position
 * only: matched when the positions agree, else left alone. Two live enemies with one key are ambiguous: the caller refuses to sync both. */
uint32_t sshd_enemy_key(uint16_t profile, int8_t room, uint16_t objid, uint32_t params2, const float spawn[3]);
/* The same enemy on another stage layer has another object id (and so another key). The second key: profile + room + spawn cell only, 0 never. Its own key
 * space (never the key above of an enemy with object id 0). */
uint32_t sshd_enemy_soft_key(uint16_t profile, int8_t room, const float spawn[3]);
/* The key each of my n enemies goes by on the wire (`wire`, updated in place): its own, except while the partner is on another layer, when a living enemy that
 * is the only living one here with its second key goes by that (the partner's does the same, so it matches only with exactly one living on each side). A dead
 * one keeps what it went by. soft 0 = it has no second key (tears, a spawn that is not known). */
void sshd_enemy_wire_keys(const uint32_t *exact, const uint32_t *soft, const bool *living, uint32_t *wire, int n, bool layers_differ);
/* Which of mine a key from the partner means: its own key first, then what it goes by; living ones first. `usable` false = never. -1 = none. */
int sshd_enemy_find(uint32_t key, const uint32_t *exact, const uint32_t *wire, const bool *living, const bool *usable, int n);
/* a stage name (up to 8 chars) -> 16 bits for the messages */
uint16_t sshd_enemy_stage_hash(const char *stage);

/* ---- ownership --------------------------------------------------------------------------------------------------------------------------------------- */
enum { SSHD_OWN_INIT = 0, SSHD_OWN_NEAR = 1, SSHD_OWN_HIT = 2 };
typedef struct { uint8_t owner; /* 0 host, 1 guest */ uint8_t epoch; uint8_t reason; } SshdEnemyOwn;
typedef struct { uint16_t stage; uint32_t key; SshdEnemyOwn own; } SshdEnemyOwnMsg;

/* the owner a fresh enemy starts with: the host, epoch 0 (both devices agree without talking) */
SshdEnemyOwn sshd_enemy_own_initial(void);
/* applies an OWN message to the local record: true when it changed it. A newer epoch (wrap safe) wins; at the same epoch the higher reason wins (a hit claim over a
 * handover); at the same reason the host wins. Both devices run the same rule, so they end up with the same owner whatever the order the messages cross in. */
bool sshd_enemy_own_apply(SshdEnemyOwn *cur, const SshdEnemyOwn *msg);
/* the message a device sends to take or give away an enemy now */
SshdEnemyOwn sshd_enemy_own_next(const SshdEnemyOwn *cur, uint8_t new_owner, uint8_t reason);
/* The owner's test each frame (squared distances in game units, from the enemy to my Link and to the partner's): hand it over only when the partner is
 * clearly nearer, has been for the dwell time, nothing was handed over lately, and the enemy is not in the middle of a hit or death. */
#define SSHD_HANDOVER_MARGIN 300.0f      /* the partner must be this much nearer (units) */
#define SSHD_HANDOVER_DWELL_MS 2000      /* since the last ownership change */
#define SSHD_HANDOVER_RANGE 3000.0f      /* beyond this from both players nobody takes it: the owner keeps it */
bool sshd_enemy_should_handover(float d2_mine, float d2_partner, uint32_t ms_since_change, bool busy);

/* ---- messages ---------------------------------------------------------------------------------------------------------------------------------------- */
typedef struct { uint16_t stage; uint32_t key; uint8_t epoch; uint16_t hp_after, damage; int16_t yaw; uint8_t flags; } SshdEnemyHit;
typedef struct { uint16_t stage; uint32_t key; uint8_t epoch; } SshdEnemyDead;
enum { SSHD_HIT_KILLED = 1 };
typedef struct { uint16_t stage; uint32_t key, params1, params2; float pos[3]; } SshdEnemyDrop;
void sshd_enemy_drop_encode(const SshdEnemyDrop *m, uint8_t out[SSHD_ENEMY_DROP_SIZE]);
bool sshd_enemy_drop_decode(const uint8_t *in, int len, SshdEnemyDrop *m);
void sshd_enemy_own_encode(const SshdEnemyOwnMsg *m, uint8_t out[SSHD_ENEMY_OWN_SIZE]);
bool sshd_enemy_own_decode(const uint8_t *in, int len, SshdEnemyOwnMsg *m);
void sshd_enemy_hit_encode(const SshdEnemyHit *m, uint8_t out[SSHD_ENEMY_HIT_SIZE]);
bool sshd_enemy_hit_decode(const uint8_t *in, int len, SshdEnemyHit *m);
void sshd_enemy_dead_encode(const SshdEnemyDead *m, uint8_t out[SSHD_ENEMY_DEAD_SIZE]);
bool sshd_enemy_dead_decode(const uint8_t *in, int len, SshdEnemyDead *m);

enum { SSHD_ES_TARGET_SELF = 1, /* the owner's AI is aiming at the owner's own Link (the puppet side then aims its copy at the replayed partner) */
       SSHD_ES_HURT = 2 };
typedef struct {
    uint32_t key;
    uint8_t epoch, flags;
    uint16_t hp;
    float pos[3];
    int16_t rot[3];
    uint16_t state;  /* hash of the owner's AI state name (sshd_enemy_state_hash), 0 unknown */
} SshdEnemySnapEntry;
/* FNV-1a of a state's name ("Fight", "Damage"...) folded to 16 bits, never 0: the same on every device, unlike the StateID's address */
uint16_t sshd_enemy_state_hash(const char *name);
typedef struct { uint16_t stage, seq; int n; SshdEnemySnapEntry e[SSHD_ENEMY_SNAP_MAX]; } SshdEnemySnap;
/* bytes written, 0 when it does not fit / n is out of range */
int sshd_enemy_snap_encode(const SshdEnemySnap *s, uint8_t *out, int cap);
/* false: not ours / truncated. Entries with a non-finite or absurd position, or an impossible health, are dropped (s->n is what is left) */
bool sshd_enemy_snap_decode(const uint8_t *in, int len, SshdEnemySnap *s);

/* ---- playback ----------------------------------------------------------------------------------------------------------------------------------------
 * The puppet shows the owner's state a little late (DELAY ms) and blends the two snapshots around that time. t in [0, 1] between a and b; an angle goes the short way.
 * A jump of more than SSHD_ENEMY_TELEPORT units between the two is a warp (a spawn, a respawn): the later one is taken whole. */
#define SSHD_ENEMY_DELAY_MS 100
#define SSHD_ENEMY_STALE_MS 600   /* no snapshot for this long: the puppet runs on its own again */
#define SSHD_ENEMY_TELEPORT 800.0f
void sshd_enemy_lerp(const SshdEnemySnapEntry *a, const SshdEnemySnapEntry *b, float t, float pos[3], int16_t rot[3]);

#ifdef __cplusplus
}
#endif
#endif
