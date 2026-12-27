// sshd-quest VR: the first-person eye against solid actors (see xr_solid.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>
// How far (game units) the eye may go from the head `hd` along the level unit direction `dir`, at most `want`, staying `margin` short of
// any solid actor. `cpu` is the game thread's Cpu (the LookAtCamera hook's).
void xr_solid_push(void *cpu, float eye[3], float margin);   // move an eye point out of the shapes around it
float xr_solid_reach(void *cpu, const float hd[3], const float dir[3], float want, float margin);
// The aim ray against the shapes actors are hit on (xr_aim.c; the game's line check sees only the world): the snapshot is taken where the game's list is
// full (the camera hook), the ray asks it (game thread both).
void xr_solid_snapshot(void *cpu);
float xr_solid_ray(const float o[3], const float d[3], float max, uint32_t action);
void xr_solid_goto(uint64_t link, const float p[3], float view_deg, float body_deg);   // (test aids: put Link there)
