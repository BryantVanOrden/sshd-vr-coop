// Skyward Sword HD co-op flag rules in the running game (see coop_flags.c for the switches and the addresses).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../rt.h"

#ifdef __cplusplus
extern "C" {
#endif
// Game thread, once per frame (called from rt_coop_avatar_tick). Cheap and silent unless co-op (or LARECOMP_COOP_FLAGS) is on.
void coop_flags_tick(Cpu *c);
// Co-op thread: a reliable event from the partner (types SSHD_EV_FLAGS / GRANT / WALLET); queued, applied on the game thread.
void coop_flags_rx(uint16_t type, const uint8_t *data, int len);
// Any thread: apply (true) or discard (false) the incoming flag clears the mass-clear brake is holding (done on the next game-thread tick).
void coop_flags_confirm_held(bool apply);
// Any thread: the story steps (sshd/coop/sshd_story.h). Returns +1 when the partner is ahead of me in the main story, -1 behind, 0 level or not known;
// *held = how many of its story flags wait here, *my_step / *partner_step = the steps (-1 = not known). Any pointer may be NULL.
int coop_flags_story_state(int *held, int *my_step, int *partner_step);
// "Take over the partner's finished step" (sshd_flags_take_over, sshd/coop/sshd_flags.h): for coop_scenes / a menu. Any thread. _request asks; the game thread does it at
// the next calm moment (no event, Link in play), copying the save to wiiking2.sav.before-takeover first. _result: COOP_TAKE_PENDING while it waits, then the
// number of flags taken (0 = nothing to take) or SSHD_TAKE_* (< 0); COOP_TAKE_TIMEOUT when no calm moment came in 30 s. COOP_TAKE_IDLE before any request.
// The loaded stage keeps its layer until the next stage load (a door); "Join <partner> here" is the way that also reloads.
#define COOP_TAKE_IDLE (-100)
#define COOP_TAKE_PENDING (-101)
#define COOP_TAKE_TIMEOUT (-102)
void coop_flags_take_over_request(void);
int coop_flags_take_over_result(void);
// One adventure or two (sshd_flags.h). Any thread: 0 = one (or not known), 1 = two different ones: nothing is shared, 2 = and I have said it is ours, the partner not yet.
int coop_flags_adventure(void);
void coop_flags_adv_confirm(void);              // any thread: "This is our shared adventure" (needs both; the save is backed up first)
uint64_t coop_flags_shared_mark(void);   // any thread: the number of the adventure the two play together now, 0 = not known to be one
void coop_flags_adv_carry_mark(const char *save_root, uint64_t mark);   // the start screen: the game about to be loaded is that adventure
void coop_flags_adv_carry(const char *save_root);   // game thread: "Join" is about to load the partner's world
// Any thread: one short line for the co-op menu page: "on", or why sharing waits / is off.
const char *coop_flags_sharing_status(void);
// Play-test driver (LARECOMP_COOP_WHEEL_TEST=1), called from input_frame every presented frame: ORs buttons / sets the stick for the scripted partner-item test.
void coop_wheel_test_input(uint64_t frame, uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
#ifdef __cplusplus
}
#endif
// the working value of a story flag as the game's own manager holds it (0xffff = not readable); game thread
uint16_t coop_flags_story_value(unsigned id);
// an item actor like a placed one (params1 as in the stage data) at the position pos_ptr points to (guest memory), as a child of Link; 0 = not made
uint64_t coop_flags_make_item_at(Cpu *c, uint32_t params1, uint64_t pos_ptr, int room);
