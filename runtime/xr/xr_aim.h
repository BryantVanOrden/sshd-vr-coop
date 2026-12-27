// sshd-quest VR: items aimed by the right hand in first person (runtime/xr/xr_aim.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

void xr_aim_boot(void);                       // runtime/main.c, before any game code: wraps Link's aim actions and the arrow's launch
bool xr_aim_keeps_view(uint32_t action);      // game thread: first person keeps the view in this action (the hand aims; no hand-over to the game's aim camera)
bool xr_aim_now(float start[3], float point[3], bool *hit);   // draw path: the hand's start and aim point of this frame (world); false: no hand aim
bool xr_aim_reticle(const float field[4], float eye_x, float *u, float *v, float *radius, float *alpha);   // draw path, per eye: the ring on the aim point
