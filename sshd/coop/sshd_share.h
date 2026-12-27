/* sshd_share.h - what one player buys or permanently gains reaches the other (docs/coop-story-design.md, "Bought or gained by either").
 * Pure C, no game memory; runtime/coop/coop_share.inc reads the game and does the actions. LARECOMP_COOP_SHARE_ITEMS=0 turns all of it off.
 *
 * Three parts:
 *  1. LEVELLING (state, not events): each side says what it HOLDS (a count per kind). What the partner has more of is given to me, one thing at a time. Never lowers.
 *     Repeated, late and lost messages, a rejoin or an older save reloaded need nothing special: only my own save and the partner's last word count.
 *  2. BOUGHT consumables (and a shield bought again): an event with a serial number, kept in the co-op folder until the partner has answered.
 *  3. MARKS: the scene flag of the chest / pick-up a permanent thing came from, with the count it brought me to. A partner who holds that count already gets the
 *     flag set (the chest is open, the heart piece gone), so it cannot be counted twice. */
#ifndef SSHD_SHARE_H
#define SSHD_SHARE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_EV_HOLD 74      /* ver=1 | rsvd(3) | mark u64 | SSHD_SH_KEYS counts                                                                size 12 + keys */
#define SSHD_EV_MARKS 75     /* ver=1 | n | rsvd(2) | mark u64 | n * { stage[8] | flag | key | level | rsvd }                                  size 12 + 12n, n <= 7 */
#define SSHD_EV_BUY 76       /* ver=1 | kind | key | level | mark u64 | serial u32 | entry u32 | item u16 | amount u16 | price u16 | rsvd u16   size 28 */
#define SSHD_EV_BUYACK 77    /* ver=1 | rsvd(3) | serial u32                                                                                    size 8 */
#define SSHD_BUY_SIZE 28
#define SSHD_BUYACK_SIZE 8

/* the kinds; a count each */
enum {
    SSHD_SH_PIECES = 0,      /* heart pieces in all (item counter 509) */
    SSHD_SH_CONTAINERS,      /* heart containers (health capacity beyond 6 hearts and the pieces) */
    SSHD_SH_POUCH,           /* pouch expansions (counter 490) */
    SSHD_SH_WALLETS,         /* extra wallets (counter 508) */
    SSHD_SH_BOTTLES,         /* bottles, whatever is in them */
    SSHD_SH_MEDAL,           /* 6: heart, rupee, treasure, potion, cursed, life */
    SSHD_SH_BAG = SSHD_SH_MEDAL + 6,   /* 9: seed satchel, quiver, bomb bag, each small / medium / large */
    SSHD_SH_NET = SSHD_SH_BAG + 9,     /* 2: bug net, big bug net (0 / 1) */
    SSHD_SH_SHIELD = SSHD_SH_NET + 2,  /* 10: item 116..125, 1 = ever owned (a broken shield stays "owned": not given again) */
    SSHD_SH_KEYS = SSHD_SH_SHIELD + 10
};
#define SSHD_HOLD_SIZE (12 + SSHD_SH_KEYS)
typedef struct { uint8_t n[SSHD_SH_KEYS]; } SshdHold;

#define SSHD_POUCH_SLOTS 8
#define SSHD_CHECK_SLOTS 60
/* my own things as they lie in the save: pouch / item check entries (item id in the low 16 bits, durability / content in the high) */
typedef struct {
    uint32_t pouch[SSHD_POUCH_SLOTS], check[SSHD_CHECK_SLOTS];
    uint16_t capacity;               /* health capacity in quarter hearts (file + 0x5302) */
    uint16_t pieces, pouch_exp, wallets, ammo[3];   /* counters 509, 490, 508; 493 seeds, 498 arrows, 499 bombs */
    bool have_pouch, have_weapon[3]; /* slingshot, bow, bomb bag */
    uint8_t flag[32];                /* item flags of ids 0..255, one bit each */
} SshdOwn;
static inline void sshd_own_flag_set(SshdOwn *o, unsigned id) { if (id < 256) o->flag[id / 8] |= (uint8_t)(1u << id % 8); }
static inline bool sshd_own_flag(const SshdOwn *o, unsigned id) { return id < 256 && (o->flag[id / 8] >> id % 8 & 1); }

void sshd_share_hold(const SshdOwn *o, SshdHold *h);
const char *sshd_share_name(int key);
/* reward / repair grants of this item are left to the levelling */
bool sshd_share_covers(uint16_t item);
/* shop "sold out" story flags that are shared once what was bought reaches both */
static inline bool sshd_share_shop_mark(uint16_t f) { return f == 849 || f == 813 || f == 814; }

/* ---- what to do next */
typedef enum {
    SSHD_ACT_NONE = 0,
    SSHD_ACT_ITEM,       /* make the game's item actor of `item` (a pouch thing: needs a free slot, checked) */
    SSHD_ACT_FLAG,       /* set item flag `item` and commit (nets; "I have had this shield") */
    SSHD_ACT_UPGRADE,    /* write `entry` into pouch (area 0) / item check (area 1) slot `slot`: the same thing, one size up */
    SSHD_ACT_ENTRY,      /* write `entry` into pouch slot `slot` (a potion into my empty bottle) */
    SSHD_ACT_PIECE,      /* one heart piece: counters 489 / 509, and capacity +4 when it completes a heart */
    SSHD_ACT_CONTAINER,  /* capacity +4 */
    SSHD_ACT_POUCH,      /* counter 490 +1 */
    SSHD_ACT_WALLET,     /* counter 508 +1 */
    SSHD_ACT_AMMO,       /* `count` items `item` */
    SSHD_ACT_WAIT,       /* something waits: no free pouch slot (why 1) or no Adventure Pouch yet (why 2) */
    SSHD_ACT_REFUSE      /* a bought thing I cannot take (why: 3 no empty bottle, 4 I lack the weapon, 5 I hold it already) */
} SshdActKind;
typedef struct { SshdActKind kind; uint16_t item, count; int area, slot, key, why; uint32_t entry; } SshdAct;
/* levelling: the first thing the partner has that I lack; SSHD_ACT_NONE when nothing. skip: bit per key to leave alone for now (a give that failed). */
SshdAct sshd_share_next(const SshdOwn *mine, const SshdHold *theirs, uint64_t skip);

/* ---- bought things */
enum { SSHD_BUY_SHIELD = 1, SSHD_BUY_POTION, SSHD_BUY_AMMO, SSHD_BUY_ONCE };
typedef struct { uint8_t kind, key, level; uint16_t item, amount, price; uint32_t entry, serial; } SshdBuy;
SshdAct sshd_share_buy_act(const SshdOwn *mine, const SshdBuy *b);

/* the purchase watcher: rupees that went down in my game and a thing that arrived within SSHD_BUY_WINDOW frames */
#define SSHD_BUY_WINDOW 300
#define SSHD_BUY_OPEN 8
typedef struct {
    bool armed;
    SshdOwn last;
    uint32_t rupees;
    uint32_t spent; uint64_t spent_at;                     /* rupees gone and not yet matched */
    struct { SshdBuy b; uint64_t at; bool used; } open[SSHD_BUY_OPEN];   /* arrivals that no money went for yet */
} SshdBuyWatch;
/* each frame in play. Returns the purchases seen (at most max). */
int sshd_share_watch(SshdBuyWatch *w, const SshdOwn *now, uint32_t rupees, uint64_t frame, SshdBuy *out, int max);
/* after something the co-op layer itself changed (a give, the partner's rupees): the new state is the baseline, money already spent stays */
void sshd_share_watch_rebase(SshdBuyWatch *w, const SshdOwn *now, uint32_t rupees);

/* the ledger of purchases and marks, kept in <co-op folder>/coop_share.txt per adventure */
#define SSHD_SHARE_OUT 48
#define SSHD_SHARE_DONE 128
#define SSHD_SHARE_MARKS 256
#define SSHD_MARKS_PER_EVENT 7
typedef struct { char stage[8]; uint8_t flag, key, level, chest; } SshdMark;
typedef struct {
    SshdBuy out[SSHD_SHARE_OUT]; int n_out;                 /* my purchases the partner has not answered */
    uint32_t done[SSHD_SHARE_DONE]; int n_done, done_next;  /* the partner's serials I have dealt with */
    SshdBuy in[SSHD_SHARE_OUT]; int n_in;                   /* the partner's, waiting here (not yet answered) */
    SshdMark mark[SSHD_SHARE_MARKS]; int n_mark;
    struct { uint8_t key, level; uint16_t price; uint8_t peer, refunded; } once[16]; int once_next;   /* one-time things bought lately, mine (peer 0) and the partner's */
} SshdShare;
void sshd_share_out_add(SshdShare *s, SshdBuy b);      /* b.serial must be set and unlike earlier ones */
void sshd_share_ack(SshdShare *s, uint32_t serial);
/* a BUY from the partner: 1 = queued (or already queued), 0 = dealt with before (answer it again) */
int sshd_share_in_add(SshdShare *s, const SshdBuy *b);
void sshd_share_in_done(SshdShare *s, uint32_t serial);
/* both bought the same one-time thing (two games, the same key and level): the price to give back, once. peer: whose purchase this note is. */
uint16_t sshd_share_once(SshdShare *s, const SshdBuy *b, bool peer);
bool sshd_share_mark_add(SshdShare *s, const char *stage, uint8_t flag, uint8_t key, uint8_t level, bool chest);
/* which scene flag went with which gain: told what was set and what rose, in either order, in the same stage */
enum { SSHD_SPOT_CHEST = 1, SSHD_SPOT_PICKUP, SSHD_SPOT_HEART };   /* a chest's mark (its item comes later), a pick-up's own flag, a Heart Container's "collected" */
typedef struct {
    struct { char stage[8]; uint8_t flag, type; uint64_t at; } spot[4]; int spot_next;
    struct { uint8_t key, level; uint64_t at; } rise[6]; int rise_next;
} SshdSpots;
void sshd_share_spot(SshdSpots *p, SshdShare *s, const char *stage, uint8_t flag, int type, uint64_t frame);
void sshd_share_rise(SshdSpots *p, SshdShare *s, const char *stage, uint8_t key, uint8_t level, uint64_t frame);
/* In the stage I am in, with its scene flags (ids 0..127):
 * a mark I may set now (I hold what it gave and the flag is not set yet), from *from on; false = none left */
bool sshd_share_mark_due(const SshdShare *s, const SshdHold *mine, const char *stage, const uint16_t scene[8], int *from, SshdMark *out);
/* kinds (bit per key) not to level here: the thing is in a chest of this stage that I have not opened (opening it gives it: levelled as well, it would count twice) */
uint64_t sshd_share_chest_wait(const SshdShare *s, const SshdHold *mine, const char *stage, const uint16_t scene[8]);
/* one line of the file ("o ...", "d ...", "i ...", "m ..."); write: all lines, returns bytes */
void sshd_share_line(SshdShare *s, const char *line);
int sshd_share_write(const SshdShare *s, unsigned long long adv, char *out, size_t cap);

/* wire */
void sshd_share_encode_hold(const SshdHold *h, uint64_t mark, uint8_t out[SSHD_HOLD_SIZE]);
bool sshd_share_decode_hold(const uint8_t *in, int len, uint64_t *mark, SshdHold *h);
void sshd_share_encode_buy(const SshdBuy *b, uint64_t mark, uint8_t out[SSHD_BUY_SIZE]);
bool sshd_share_decode_buy(const uint8_t *in, int len, uint64_t *mark, SshdBuy *b);
void sshd_share_encode_ack(uint32_t serial, uint8_t out[SSHD_BUYACK_SIZE]);
bool sshd_share_decode_ack(const uint8_t *in, int len, uint32_t *serial);
int sshd_share_encode_marks(const SshdShare *s, uint64_t mark, int from, uint8_t out[96]);   /* bytes, 0 = none left */
int sshd_share_decode_marks(SshdShare *s, const uint8_t *in, int len, uint64_t mark);      /* new marks taken, -1 bad / another adventure */

#ifdef __cplusplus
}
#endif
#endif
