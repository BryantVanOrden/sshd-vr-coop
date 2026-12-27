// sshd-quest VR: Touch controllers on the standalone Quest path (xr_quest_input.c). Called by xr.c's frame thread once per display frame.
#pragma once
#ifdef SKY_XR
#include <stdbool.h>
#include <stdint.h>
#include "xr_client.h"   // XrClientCtx

typedef struct { uint64_t syncs, active_syncs, applied, buttons; bool active, hand_tracked[2]; } XrQinState;
// After xrWaitFrame / xrBeginFrame: sync the actions, read both controllers, feed xr_controls -> the game's pad. focused: the session state is FOCUSED.
void xr_qin_frame(const XrClientCtx *c, bool focused);
bool xr_qin_state(XrQinState *out);   // false until the action set exists
#endif
