// Skyward Sword HD co-op: the partner as a SECOND Link actor (profile PLAYER 200), step 1 of the "Zelda skin on a second Link" plan.
// Off unless LARECOMP_COOP_AVATAR=link2 or zelda-link. See sshd/docs/partner-avatar.md section 8.
#pragma once
#include <stdbool.h>
#include "../rt.h"

// Called first thing from rt_coop_avatar_tick (game thread, once per camera update, with the lifted code's Cpu). Returns true when the
// second-Link mode is on (the caller then skips its NPC / fairy avatar).
bool rt_partner_link_tick(Cpu *c);

// Live input for the second Link: sticks -1..1 (ly up = +1), buttons in the game's pad-word layout (Left 1, Right 2, Down 4, Up 8, Plus 0x10, Y 0x100, X 0x200, B 0x400, A 0x800, Minus 0x1000, ZL 0x2000,
// L 0x4000, LClick 0x10000, RClick 0x20000, R 0x40000, ZR 0x80000). Any thread; call at least every 20 presented frames, else P2 falls back to its script / neutral. Needs LARECOMP_COOP_AVATAR=link2
// and the pad window turned on: set LARECOMP_P2_SCRIPT (any value, e.g. "0/0/0/0/0/0/-") or LARECOMP_P2_LIVE=1.
void rt_partner_link_feed(float lx, float ly, float rx, float ry, uint32_t buttons);

// P2's world position while its actor exists (zelda_skin.c identifies P2's draws with it).
bool rt_partner_link_pos(float pos[3]);
// Link 1's scripted input from LARECOMP_P1_SCRIPT (relative to P2's appearance); called from runtime/hle/input.c with the frame's scripted values (button bits as input.c numbers them, sticks +-32767).
void rt_partner_link_p1_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
