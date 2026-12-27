// sshd-quest VR: per-eye camera for SSHD's renderer (runtime/xr/xr_eye.c).
// SSHD's main 3D pass carries its camera in vertex constant buffer 0: a row-major perspective projection at +0
// (reverse Z, rows 0 0 0 1 / 0 0 -1 0) and the 3x4 view at +16 floats; skinned meshes get bone matrices already
// multiplied by that view (found in a log). So one change covers every main-pass draw:
// P' = P * E, E = the eye's transform in view space (eye offset, head rotation relative to the game camera).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Sets the eye transform (4x4 row-major, view space -> eye space). NULL = identity (off). Both eyes get it (see xr_eye_set_pair).
void xr_eye_set(const float e[16]);
// Multiview (one game frame, both eyes): the left and the right eye's transform. The single-eye calls (xr_eye_patch_cbuf0, xr_eye_main_state,
// xr_eye_current) keep using the left one; the *_eye variants take eye 0 / 1.
void xr_eye_set_pair(const float el[16], const float er[16]);
// Per-eye off-axis fit (Quest stereo): the eye image covers exactly the headset eye's own field instead of a symmetric one. fit[eye] = tan of the half
// angles {left, right, up, down} (all positive, the runtime's XrFovf). NULL = off. The game's P is replaced by P * S (S: a shear + scale of view x / y, see xr_eye.c)
// everywhere P * E is used: the patch below, vfx.c, motion.c (xr_eye_fit_proj).
bool xr_eye_is_pair(void);   // the two eyes have transforms of their own (a multiview pair)
// The fitted field of one eye as last set (tangents); false: the pair is not fitted.
bool xr_eye_get_fit(int eye, float f[4]);
void xr_eye_set_pair_fit(const float el[16], const float er[16], const float fit[2][4]);
void xr_eye_fit_proj(int eye, double p[16]);   // p (row-major) = p * S when a fit is active for that eye
bool xr_eye_patch_cbuf0_eye(const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h, int eye);
// The mirror floor (xr_mirror.h): whether the next draws are its picture; and the game's camera beside the one shown.
bool xr_eye_mirror_point(const float t[3], float p[3]);   // a mirrored draw's point in the shown view
void xr_eye_mirror_draw(bool on);
void xr_eye_mirror_cameras(const float gpos[3], const float gat[3], const float pos[3], const float at[3]);
int xr_eye_main_state_eye(int eye, float *p00, unsigned *rt_w, unsigned *rt_h, float *eye_x);
// True when an eye transform is active.
bool xr_eye_active(void);
// If src (a vertex-stage constant buffer 0 of size bytes) is the main camera's, writes a copy with P' = P * E into dst
// (cap bytes) and returns true; otherwise false (use src as it is).
// rt_w, rt_h: the draw's render target (only the main camera's target is patched).
bool xr_eye_patch_cbuf0(const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h);
// Recognition only, no patch: true when src is the main camera's vertex cbuf 0 for a draw into an rt_w x rt_h target (same latch
// as the patch; used by the multiview pass inventory / scene-target promotion even when no eye transform is active).
bool xr_eye_recognize(const void *src, uint64_t size, unsigned rt_w, unsigned rt_h);
// For the HUD depth (xr_hud.c): 0 = no stereo / no main camera yet / in between; 1 = the main camera was already
// recognised during this present (the 3D pass is done, what follows is HUD); 2 = no main camera for 3+ presents (a
// menu). Gives the last main camera's P[0][0], its render target size and the eye's view-space x offset (E[0][3]).
int xr_eye_main_state(float *p00, unsigned *rt_w, unsigned *rt_h, float *eye_x);
// The eye transform E now in effect (row-major 4x4; the main camera's projection P is replaced by P * E), false when none is active
// (flat view: P as the game wrote it). Used by the visual stack (runtime/nvn/vulkan/vfx.c) to rebuild the same eye camera.
bool xr_eye_current(float e[16]);
// The same for eye 0 / 1 of a multiview pair (xr_eye_set_pair); outside multiview both are the one transform.
bool xr_eye_current_eye(int eye, float e[16]);
// The last recognised main camera's P[0][0] and P[1][1], and the presents since it was last confirmed (0 = this present); false if never seen.
bool xr_eye_main_fov(float *p00, float *p11, uint64_t *age);

// First person near plane (xr_eye.c): rewrite a main-camera projection's z row in place / the viewport depth range maximum that keeps the stored depth unchanged.
bool xr_eye_near_patch(float p[16]);
float xr_eye_near_depth_scale(void);
bool xr_eye_main_zrow(float *a, float *b);   // the main camera's projection row 2 = {0, 0, a, b}: stored depth = b / dist - a
