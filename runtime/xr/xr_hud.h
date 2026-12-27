// sshd-quest VR: HUD depth for the stereo renderer (runtime/xr/xr_hud.c).
// SSHD draws its 2D HUD (hearts, item buttons, text, menus) after the 3D pass with a centred orthographic projection
// in vertex constant buffer 0 (rows 0.0033 0 0 0 / 0 0.0044 0 0 / 0 0 0.002 1 / 0 0 0 1 at 1920x1080 in the 16:9
// layout; the translation column is 0). Left as is, both eyes see it identical = zero disparity = infinitely far.
// The recognised draws get a horizontal clip-space shift per eye so the HUD floats at LARECOMP_SSHD_HUD_DEPTH_M metres
// (default 2). LARECOMP_SSHD_HUD_DEPTH=0 switches it off; nothing changes while stereo is off.
//
// Rule (all must hold; anything else is left alone):
//  - stereo is on and either the main 3D camera was already recognised during this present (the HUD is drawn after
//    it: the ortho draws before the 3D pass - 2/256 and 2/500 setups - are not touched), or no main camera was
//    drawn for 3+ presents (pause menu / Gear screen: nothing but UI; the first 2 frames of a menu are unshifted);
//  - buffer 0 is >= 64 bytes, row 3 is exactly 0 0 0 1 (orthographic), the matrix is diagonal in x / y (no rotation:
//    the Wii-style 90 degree mini-map / pointer passes keep theirs) and the x / y translation is ~0 (centred layout);
//  - the draw renders into the main camera's render target. Full-screen passes (post, bloom composite, fades done as
//    a one-off screen quad) use a corner-origin ortho (translation -1 / +1, covering the whole target) and other
//    targets (64x64, 480x270 ...): both are NOT shifted, so no edge shows. A fade that the game draws as a layout
//    pane with the centred HUD ortho would shift with the HUD (a thin edge): not seen in Link's room / pause menu.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// idx: the constant buffer slot (the diagnostic LARECOMP_SSHD_HUD_LOG=<frame> logs idx 0..3 of every draw; only 0 is patched).
// If src (a vertex-stage constant buffer of size bytes) is a HUD draw's ortho setup, writes a copy shifted for the
// current eye into dst (cap bytes) and returns true; otherwise false (use src as it is).
bool xr_hud_patch_cbuf0_eye(int eye, int idx, const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h);  // (multiview: eye 0 / 1)
bool xr_hud_patch_cbuf0(int idx, const void *src, uint64_t size, void *dst, uint64_t cap, unsigned rt_w, unsigned rt_h);
// The rule above as a function (no patch): returns 0 (not a HUD draw), 1 (after the 3D pass), 2 (menu); gives the main camera's P[0][0] and the
// eye's view-space x offset. u = a vertex constant buffer 0 of size bytes; rt_w / rt_h = the draw's render target.
int xr_hud_match(const float *u, uint64_t size, unsigned rt_w, unsigned rt_h, float *p00, float *eye_x);
int xr_hud_match_eye(int eye, const float *u, uint64_t size, unsigned rt_w, unsigned rt_h, float *p00, float *eye_x);
// the in-eye HUD place: this device's own (env / VR menu), and a stream host's override with the headset's (kx 0: none)
void xr_hud_own(float *kx, float *ky, float *up, float *depth_m);
void xr_hud_remote(float kx, float ky, float up, float depth_m);
