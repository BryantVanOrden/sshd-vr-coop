/* sshd_together.h - the pure part of "together" co-op for Silent Realms, mini-bosses and bosses (no game memory, no sockets).
 * Model and decisions: sshd/docs/coop-together.md. The game side is runtime/coop/coop_together.c (+ coop_realm.c, coop_boss.c).
 *
 * Three switches (Settings > Multiplayer), each on by default once proven; "together" is in force for a kind only when BOTH players have it on
 * (each side announces its switches in HELLO), otherwise that kind stays per player exactly as before.
 *   Silent Realms: each device runs its own realm (own timer, own guardians); the tears are shared: a tear either player takes is gone for both and counts for both.
 *                  A caught / timed out player is sent back on their own (the other keeps going): see the doc for why this is the softlock-free choice.
 *   Bosses / mini-bosses outside the enemy table: each device runs its own boss; the DAMAGE is shared (a hit by either player lowers both bosses' health), nothing
 *                  else crosses. A shared hit never takes a boss below 1 health: the finishing blow is always struck on the player's own copy, so each player
 *                  plays their own real defeat (cutscene, heart container, exit) and nobody can be left with an undying boss.
 * Wire (little endian). Events (reliable) 112..115:
 *   HELLO (112): ver u8 = 1 | modes u8 (bit0 bosses, bit1 mini-bosses, bit2 realms) | rsvd u16                             4 bytes
 *   REALM (113): ver u8 = 1 | op u8 | stage u16 | key u32 | n u8 | rsvd u8                                                   10 bytes
 *       op TEAR: key = the tear's key, n = how many tears I hold now;  op SYNC: "send me every tear you hold" (key 0);  op LEFT: I left the realm, n = SSHD_LEFT_*
 *   BOSS  (114): ver u8 = 1 | op u8 | stage u16 | key u32 | hp u16 | epoch u8 | rsvd u8                                       12 bytes
 *       op HP: my boss's health after a change;  op DEAD: my boss died (hp 0);  op SYNC: "send me your boss healths"
 */
#ifndef SSHD_TOGETHER_H
#define SSHD_TOGETHER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_EV_TOG_HELLO 112
#define SSHD_EV_TOG_REALM 113
#define SSHD_EV_TOG_BOSS 114
#define SSHD_TOG_HELLO_SIZE 4
#define SSHD_TOG_REALM_SIZE 10
#define SSHD_TOG_BOSS_SIZE 12

enum { SSHD_TOG_BOSSES = 1, SSHD_TOG_MINIBOSSES = 2, SSHD_TOG_REALMS = 4 };
enum { SSHD_STAGE_OTHER = 0, SSHD_STAGE_REALM = 1, SSHD_STAGE_BOSS = 2 };
enum { SSHD_REALM_TEAR = 1, SSHD_REALM_SYNC = 2, SSHD_REALM_LEFT = 3 };
enum { SSHD_LEFT_FAILED = 0, SSHD_LEFT_DONE = 1 };
enum { SSHD_BOSS_HP = 1, SSHD_BOSS_DEAD = 2, SSHD_BOSS_SYNC = 3 };

/* "S100" (a Silent Realm) / "B100" (a boss room) / anything else. Dungeon rooms and the overworld are SSHD_STAGE_OTHER. */
int sshd_tog_stage_kind(const char *stage);
/* the modes in force: both sides must have a kind on. mine / theirs are bit sets of SSHD_TOG_*. */
uint8_t sshd_tog_effective(uint8_t mine, uint8_t theirs);

typedef struct { uint8_t modes; } SshdTogHello;
typedef struct { uint8_t op; uint16_t stage; uint32_t key; uint8_t n; } SshdTogRealm;
typedef struct { uint8_t op; uint16_t stage; uint32_t key; uint16_t hp; uint8_t epoch; } SshdTogBoss;
void sshd_tog_hello_encode(const SshdTogHello *m, uint8_t out[SSHD_TOG_HELLO_SIZE]);
bool sshd_tog_hello_decode(const uint8_t *in, int len, SshdTogHello *m);
void sshd_tog_realm_encode(const SshdTogRealm *m, uint8_t out[SSHD_TOG_REALM_SIZE]);
bool sshd_tog_realm_decode(const uint8_t *in, int len, SshdTogRealm *m);
void sshd_tog_boss_encode(const SshdTogBoss *m, uint8_t out[SSHD_TOG_BOSS_SIZE]);
bool sshd_tog_boss_decode(const uint8_t *in, int len, SshdTogBoss *m);

/* ---- Silent Realm tears --------------------------------------------------------------------------------------------------------------------------------
 * The set of tears taken in this realm visit, by key. Mine (taken here) and theirs (taken there) both go in; a key is counted once, so two players taking
 * the same tear in the same moment give one tear, and a resend (SYNC, a reconnect) changes nothing. */
#define SSHD_TEARS_MAX 32
typedef struct { uint32_t key[SSHD_TEARS_MAX]; bool mine[SSHD_TEARS_MAX]; int n; } SshdTearSet;
void sshd_tears_clear(SshdTearSet *s);
/* returns 1 when the key is new (counted), 0 when it was known, -1 when the set is full */
int sshd_tears_add(SshdTearSet *s, uint32_t key, bool mine);
bool sshd_tears_has(const SshdTearSet *s, uint32_t key);
/* what my own counter should read: my game's own count of tears it has not been told about stays, plus every tear the partner took that I had not */
int sshd_tears_total(const SshdTearSet *s);

/* ---- boss health -------------------------------------------------------------------------------------------------------------------------------------- */
#define SSHD_BOSS_FLOOR 1          /* a shared hit never takes a boss below this: the finishing blow is struck on the player's own copy */
/* My health rose: a NEW PHASE only when it is a refill, i.e. it rose by SSHD_BOSS_HEAL_JUMP or more, from half of the most I saw it have (or less), to three
 * quarters of that or more (Ghirahim 1: 40 or less of 120 -> 200; Koloktos: 36 of 100 -> 100). Any other rise is a heal or a reset inside the phase (Koloktos writes
 * 100 again when its opening ends): the epoch stays, so the partner's boss is not floored for it. */
#define SSHD_BOSS_HEAL_JUMP 2
typedef struct { uint16_t last_hp, max_hp; uint8_t epoch; bool have; } SshdBossLocal;
/* My boss's health read this frame. Returns true when a HP message should go out (health fell, or a new phase began); *epoch_out is the epoch for it. */
bool sshd_boss_local_update(SshdBossLocal *b, uint16_t hp, uint8_t *epoch_out);
/* The partner's health for the same boss and epoch arrived while mine reads my_hp. Returns the health to write into my boss, or my_hp when nothing should change
 * (partner's is not lower, or the epoch is not mine, or my boss is dead / not started). Never returns less than SSHD_BOSS_FLOOR for a live boss. */
uint16_t sshd_boss_apply_remote(const SshdBossLocal *b, uint16_t my_hp, uint16_t remote_hp, uint8_t remote_epoch);
/* the boss's health field is plausible (a boss has a real health; anything else means a wrong field) */
bool sshd_boss_hp_plausible(uint16_t hp);

#ifdef __cplusplus
}
#endif
#endif
