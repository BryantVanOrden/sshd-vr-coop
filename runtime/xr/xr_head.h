// sshd-quest VR: the head's rotation applied to the GAME camera (runtime/xr/xr_head.c), through the LookAtCamera hook
// (tools/patches.py SKY_LOOKAT_SITE) - so culling, aiming and the picture all follow the head. The eye offset (IPD)
// stays render-side (xr_eye.c: P * E).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Head yaw / pitch relative to the game camera's own direction, radians (+yaw = look left, +pitch = look up).
// on = false: the game camera as the game made it.
void xr_head_set(bool on, float yaw, float pitch);
void xr_head_hold(float yaw, float pitch);   // test aid: this pose stands whatever xr_head_set says afterwards
// True when the game camera took a head turn at or after present count `frame` (the stream falls back to turning the
// picture render-side - xr_eye's E - when the camera did not, e.g. a scene whose camera skips the hook).
bool xr_head_applied_since(uint64_t frame);
