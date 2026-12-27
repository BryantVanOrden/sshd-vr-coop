// "Scenes together" in the running game (coop_scenes.c; the protocol is sshd/coop/sshd_scenes.c).
#pragma once
#include <stdint.h>
#include "../rt.h"

// Game thread, once per frame (rt_coop_avatar_tick).
void coop_scenes_tick(Cpu *c);
// The reply just chosen in my window was my partner's choice, made again here because we are in the same talk (voice acting: only the chooser says it). Any thread.
bool coop_scenes_choice_is_partners(void);
// What is on in my window was started by my partner, I joined it (voice acting: a sign is read out by the one who went to read it). Any thread.
bool coop_scenes_led_by_partner(void);
// Input path (runtime/hle/input.c), the last word on what the game reads this frame.
void coop_scenes_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
// The actor the event running in my game belongs to (0 = no event): the shared enemies leave it to its own code meanwhile. Game thread.
uint64_t coop_scenes_event_actor(void);
// Co-op thread: a reliable event from the partner (types SSHD_EV_SC_*).
void coop_scenes_rx(uint16_t type, const uint8_t *data, int len);
