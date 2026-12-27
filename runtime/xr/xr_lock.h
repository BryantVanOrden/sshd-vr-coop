// sshd-quest VR: lock-on (Z-target / focus) feedback (runtime/xr/xr_lock.c). With the HUD's untextured panes skipped in VR the game's letterbox bars are gone, so nothing
// showed that ZL was holding a target. While ZL is held in the 3D world:
//   * a cool-blue edge tint (not the black comfort vignette) fades in over 0.2 s (out again 0.2 s after release), a little stronger for 0.25 s when the lock is acquired (the "snap");
//   * a ring of four corner brackets is drawn around the targeted actor, per eye, at the target's depth (a thin outline: never over the centre unless the target is there).
// The lock state is ZL held (the final pad buttons, runtime/hle/input.c g_pad_last_buttons). The target is found, best effort, in the AttentionManager's object (the Switch
// layout is not decoded: its qwords are scanned for actor pointers, the one nearest the view direction within 45 degrees wins); no target = vignette only.
//   LARECOMP_SSHD_LOCKON=0           off (default on in stereo)
//   LARECOMP_SSHD_LOCKON_VIGNETTE=<k> tint strength 0..1 (default 0.75); without a target a small centre reticle is drawn (the lock is always visible)
//   LARECOMP_SSHD_LOCKON_FORCE=<from>:<to>  test: treat ZL as held between those present frames (target = the actor in front)
//   LARECOMP_SSHD_LOCKON_LOG=1       log the lock state, the manager's bytes and the chosen target
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Once per present (render thread, from xr_view_update): reads ZL and the target; world = the view is a 3D world state.
void xr_lock_tick(uint64_t frame, bool stereo, bool world);
// The game camera as the LookAtCamera hook leaves it (game thread; xr_head.c): world position and look-at point.
void xr_lock_camera(const float pos[3], const float at[3]);
// 0..1 black vignette strength to draw under the HUD panel (0 = none).
float xr_lock_vignette(void);
// The bracket ring for one eye: eye_x = the eye's view-space x offset in game units (left eye positive; E[3]); field = that eye image's tangents l, r, u, d.
// Gives the ring centre as a fraction of the eye image (u right, v down), its radius as a fraction of the image height, and its alpha. False: nothing to draw.
bool xr_lock_marker(const float field[4], float eye_x, float *u, float *v, float *radius, float *alpha);
bool xr_lock_project(const float p[3], const float field[4], float eye_x, float *u, float *v, float *z);   // a world point in one eye's picture (xr_aim.c's reticle)
