/* Small keys for two players who each run a game of their own (docs/coop-objects.md, "Small keys").
 * THE TOP RULE: nobody may ever be locked out. The count's bits are never shared. Each game keeps a ledger of what BOTH did and works out its own count.
 * A dungeon whose key SOURCES and key doors are all known from the game's own data (the table in sshd_keys.c: today every place with small keys):
 *     count = sources known (chests either player opened, one-off scene flags that are set) - key doors that are open in MY game
 *   in both directions. Both inputs are state (flags and the ledger), so reload, rejoin, repeats and late messages cannot count twice, and a save that
 *   holds too many or too few heals. Lowering cannot lock out: a source the ledger does not know is still there to take in my world.
 * Every other place (not in the table): the count is only raised, to  held + picked + forgiven - spent  (never lowered for a partner's doing):
 *   - HELD: keys a game had that the ledger did not explain, when it first looked at a dungeon's count (the larger of the two counts)
 *   - PICKED: a key picked up (named by the chest's flag where the chest is known, else a random number)
 *   - SPENT: a door unlocked, named by the door's flag, so both players at one door are one spend
 *   - FORGIVEN: both spent one key at two doors: the ledger is brought back to zero, so the next key reaches both */
#ifndef SSHD_KEYS_H
#define SSHD_KEYS_H
#include <stdbool.h>
#include <stdint.h>

#define SSHD_EV_KEYS 72               /* ver(1)=1 | n(1) | rsvd(2) | n * {block u16 | kind u8 | rsvd u8 | id u32}; an older build drops the type */
#define SSHD_KEYS_MAX 96
#define SSHD_KEYS_PER_EVENT 11        /* 4 + 11 * 8 = 92 <= SSHD_INBOX_DATA */
#define SSHD_KEY_COUNTER 15           /* the dungeon flag definition that is the small-key count (decomp counters.cpp, SmallKeyCounter) */
enum { SSHD_KEY_PICKED = 0, SSHD_KEY_SPENT = 1, SSHD_KEY_HELD = 2, SSHD_KEY_FORGIVEN = 3 };   /* HELD: id = a random tag << 8 | the count */
#define SSHD_KEY_DOOR 0x80000000u     /* a spend named by its door's scene flag: both players at one door are one spend */
#define SSHD_KEY_CHEST 0x7ec00000u    /* a pick-up named by its chest: | the chest flag 0..31 */
#define SSHD_KEY_FLAG 0x7ec00100u     /* a pick-up named by its source's scene flag: | the flag 0..127 */
#define SSHD_KEYS_SETTLE 60           /* looks (frames) without a change and without a scene before the count of a complete dungeon is written */
#define SSHD_KEYS_CHEST_WAIT 1800     /* looks the game has to add a source's key after the source's flag, or the reverse (chest seen: about 300) */
#define SSHD_KEYS_OWED_GRACE 600      /* looks outside scenes before a key is put down to a flag that was not mine (the partner's) */
#define SSHD_KEY_MAX_DOORS 3
#define SSHD_KEY_MAX_SRC 2
typedef struct {
    uint8_t block;                    /* the flag block; these chests, flags and doors are all there is */
    uint32_t chests;                  /* the chest flags (bit n) that hold a small key */
    uint8_t n_src, src[SSHD_KEY_MAX_SRC];           /* keys that are no chest: the scene flag each one leaves set for good */
    uint8_t n_doors, door[SSHD_KEY_MAX_DOORS][2];   /* one physical door: its scene flag in either version of the room (the same twice: one) */
    const char *stages;               /* the stages (first four letters) where the game's flags are read as this block's */
} SshdKeyDungeon;
bool sshd_keys_stage_fits(const SshdKeyDungeon *d, const char stage[8], int layer);
const SshdKeyDungeon *sshd_keys_dungeon(uint16_t block);   /* NULL: nothing known of it */

typedef struct { uint16_t block; uint8_t kind; uint32_t id; } SshdKeyEv;
typedef struct {
    SshdKeyEv e[SSHD_KEYS_MAX];
    int n;
    uint32_t seen;                 /* dungeon blocks whose count I have looked at once (never sent) */
    uint32_t backed;               /* blocks the ledger knows of from the file or the partner, not only from this game since it started */
    uint32_t unsure;               /* listed blocks where my game gave a key that no listed source explains: never lowered there (kept in the file) */
} SshdKeys;
/* what my game showed at the last look (armed = false after a load: the next look only takes the state) */
typedef struct {
    bool armed; uint16_t block; int count; uint16_t scene[8];
    uint32_t tbox;                 /* chest flags at the last look */
    int chest_wait, src_wait;      /* looks left for the key of my chest / of a source flag my game just set */
    int owed, owed_wait;           /* keys my game gave before any source explained them, and looks left for that source's flag */
    uint8_t claimed, mine;         /* sources (bit n) whose flag has accounted for a key of my game already; whose flag MY game set */
    int quiet, target;             /* looks without a change; the count last worked out */
} SshdKeyWatch;

bool sshd_keys_add(SshdKeys *k, SshdKeyEv ev);                       /* false: known already, or full */
int sshd_keys_floor(const SshdKeys *k, uint16_t block, const uint16_t scene[8]);   /* held + picked + forgiven - doors spent on that are open in MY game, 0..15 */
int sshd_keys_encode(const SshdKeys *k, int from, uint8_t *out);     /* one event from entry `from`; returns its length, 0 = nothing left */
/* one line of the ledger's file back into memory: an entry, or kind SSHD_KEY_LINE_SEEN = this block has been looked at */
#define SSHD_KEY_LINE_SEEN 9
#define SSHD_KEY_LINE_UNSURE 10
void sshd_keys_line(SshdKeys *k, unsigned block, unsigned kind, uint32_t id);
int sshd_keys_receive(SshdKeys *k, const uint8_t *data, int len);    /* entries new to me; -1 = not an event of this kind */
/* One look at my game. Records what MY OWN play did since the last look (nonce: any source of different numbers). Returns how many entries were added. */
int sshd_keys_watch(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count, const uint16_t scene[8], uint32_t (*nonce)(void *), void *u);
/* The count my game should have now: never less than `count`. Also tells the watch, so that the raise is not taken for a pick-up.
 * May add FORGIVEN entries (k->n grows): store and send those too. */
int sshd_keys_raise(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count);
/* count = sources in the ledger - doors open in my game, 0..15 (a listed block only) */
int sshd_keys_exact(const SshdKeys *k, const SshdKeyDungeon *d, const uint16_t scene[8]);
/* THE CALL, once a frame: records what the game shows and returns the count it should have now (`count` = leave it). tbox = the 32 chest flags of the block,
 * event = a scene or door animation is running. Ledger entries may be added (k->n grows): store and send those. */
int sshd_keys_look(SshdKeys *k, SshdKeyWatch *w, uint16_t block, int count, const uint16_t scene[8], uint32_t tbox, bool event, uint32_t (*nonce)(void *), void *u);
/* the count inside the 8 dungeon flag words, at the place the game's own definition gives: {word, shift << 4 | bits - 1} */
int sshd_keys_read(const uint16_t words[8], uint8_t word, uint8_t shift_bits);
void sshd_keys_write(uint16_t words[8], uint8_t word, uint8_t shift_bits, int value);
#endif
