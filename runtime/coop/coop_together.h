// Skyward Sword HD co-op "together": Silent Realms, mini-bosses and bosses played by both players at once. Model and rules: sshd/docs/coop-together.md.
// The pure logic and the wire are sshd/coop/sshd_together.[ch]; the game side is coop_together.c (core, probes, hello), coop_realm.c and coop_boss.c.
#pragma once
#include <stdint.h>
#include "../rt.h"

#ifdef __cplusplus
extern "C" {
#endif
// Game thread, once per frame (called from rt_coop_avatar_tick). Does nothing unless co-op is on and the game is Skyward Sword 1.0.0.
void coop_together_tick(Cpu *c);
// Co-op thread: a reliable event of types SSHD_EV_TOG_* (112..115) from the partner; queued, applied on the game thread.
void coop_together_rx_event(uint16_t type, const uint8_t *data, int len);
#ifdef __cplusplus
}
#endif
