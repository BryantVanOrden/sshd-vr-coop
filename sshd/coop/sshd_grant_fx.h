/* sshd_grant_fx.h - what a mirrored key item needs BESIDES its item flag, so the partner ends up in the state a real solo get leaves.
 * Pure C, no game memory (the runtime, runtime/coop/coop_flags.c, applies it). Source: the decomp (zeldaret/ss) and the 1.0.0 code, see
 * sshd/docs/coop-story-design.md "B-wheel and sword" for the evidence of every row.
 *
 *   B-wheel item (bow family, bomb bag, beetle family, bug net family, slingshot family, clawshots, whip, gust bellows):
 *       the wheel's contents are read live from the committed item flags (SSHD main+0xbbe640, a checkFlag chain per slot), but the whole wheel
 *       (HUD ring and the pause screen's ring tab) is hidden until story flag #58 STORYFLAG_B_WHEEL_UNLOCKED is set -> set it (per player).
 *   Sword (items 9..14): the sword the HUD / pause / Link's model use is a cached byte (SSHD main+0x1671c6c = dAcPy_c::sCurrentSword), recomputed from the
 *       item flags by main+0xddd3dc (updateCurrentSword) -> call it after the commit.
 *   Adventure Pouch (item 112): the pouch tab and the minus button test story flag #30 STORYFLAG_POUCH_UNLOCKED -> set it.
 * Only the partner's own game is touched; single player never gets here. */
#ifndef SSHD_GRANT_FX_H
#define SSHD_GRANT_FX_H

#include <stdbool.h>
#include <stdint.h>

#define SSHD_STORY_B_WHEEL_UNLOCKED 58
#define SSHD_STORY_POUCH_UNLOCKED 30

typedef struct {
    bool wheel_item;     /* an item of the B-wheel (the HUD wheel and the pause ring read its flag live) */
    bool sword;          /* a sword: sCurrentSword must be recomputed */
    uint16_t story;      /* a story flag to set when it is 0 (0 = none) */
} SshdGrantFx;

SshdGrantFx sshd_grant_fx(uint16_t item);
/* the slot of the B-wheel (0 bow, 1 beetle, 2 bomb bag, 3 bug net, 4 slingshot, 5 clawshots, 6 whip, 7 gust bellows; order of main+0xbbe640) an item belongs to, -1 none */
int sshd_wheel_slot(uint16_t item);

#endif
