// Skyward Sword HD co-op: shared enemies in the running game (the model is in sshd/docs/coop-enemies.md, the pure logic and the wire in sshd/coop/sshd_enemy.[ch]).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../rt.h"

#ifdef __cplusplus
extern "C" {
#endif
// Game thread, once per frame (called from rt_coop_avatar_tick). Does nothing unless co-op is on AND LARECOMP_COOP_ENEMY is set (see coop_enemy.c).
void coop_enemy_tick(Cpu *c);
// Co-op thread: a reliable event (types SSHD_EV_ENEMY_*) / an aux datagram from the partner; queued, applied on the game thread.
void coop_enemy_rx_event(uint16_t type, const uint8_t *data, int len);
void coop_enemy_rx_aux(const uint8_t *data, int len);
// the profile is one of the shared enemy types (the TYPES table)
bool coop_enemy_is_type(uint16_t profile);
// (play-test) the actor at self goes into <cls>::StateID_<state> through its own state manager (found by a scan of the actor)
bool coop_enemy_drive_state(Cpu *c, uint64_t self, const char *cls, const char *state);
// (play-test) the tracked, shared enemy at self gets its last blow written in its next update; false when it is not shared right now
bool coop_enemy_test_kill(uint64_t self);
// is this actor profile one of the enemies the sharing knows?
bool coop_enemy_is_enemy(uint16_t profile);

#ifdef __cplusplus
}
#endif
