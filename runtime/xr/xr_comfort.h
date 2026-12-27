// sshd-quest VR: the "comfortable view" (runtime/xr/xr_comfort.c). A headset eye image covers the whole lens field, but the outer part of it
// (edges, corners) is hard to see or not seen at all (2D menus drawn edge to edge get cut off). Everything 2D that is not part
// of the 3D world is therefore sized by ANGLE inside a box derived from the headset's real per-eye field of view, never as a fraction of the
// eye image. One helper, xr_comfort_rect(), turns a kind + the field of the image it lands in into a rectangle of that image:
//   XC_SCREEN   the flat virtual screen (menus, map, title, cutscenes, loading): 60 deg wide, centred, aspect kept
//   XC_OVERLAY  our own ImGui overlays in VR (in-game menu, on-screen keyboard, co-op radar, partner hearts): the same box as the screen
//   XC_HUD      the HUD panel in third person: inside +-25 deg horizontally and +-18 deg vertically, hung low; first person (xr_fp_hud) stays smaller
// Why these numbers (choices from the sister Breath of the Wild project): the Quest 3's lens field is 54 out / 40 in / 44 up / 55 down
// degrees per eye; that project's HUD panel (0.85 at 1.85 m) reaches the corners at +-23 / +-18 degrees and its streamed HUD block is 61 x 34 degrees with the
// half width capped at 37 ("the lenses' inner edge is at 40"). So: the inner (nose) side is the limit, 40 deg; a centred 60 deg screen uses 30 of it;
// the HUD keeps its +-18 vertical and +-25 horizontal (a 16:9 panel in it is 50 x 28 deg). Everything is tunable (env, below).
// Env: LARECOMP_SSHD_COMFORT=0 (old fractions of the eye image, for comparison), _COMFORT_SCREEN_DEG (60), _COMFORT_OVERLAY_DEG (60),
// _COMFORT_HUD_H_DEG (25, half angle), _COMFORT_HUD_V_DEG (18, half angle), _COMFORT_HUD_LOW (1: the HUD panel's bottom edge sits on the box's bottom;
// 0: centred), LARECOMP_SSHD_LENS_FOV="l,r,u,d" (degrees of the left eye, when no headset reported one; default Quest 3: 54,40,44,55; the right eye is mirrored).
#pragma once
#include <stdbool.h>

typedef enum { XC_SCREEN, XC_OVERLAY, XC_HUD, XC_KINDS } XrComfortKind;

bool xr_comfort_enabled(void);
// The headset's real per-eye field from the runtime (tangents of the half angles: left, right, up, down, all positive). NULL = forget it (defaults again).
void xr_comfort_set_headset_fov(const float fov[2][4]);
// The eye's field: the headset's real one, else the Quest 3 default (LARECOMP_SSHD_LENS_FOV). Tangents l, r, u, d.
void xr_comfort_headset_field(int eye, float f[4]);
// Say that the eye images are drawn to the headset's own field (the game camera widened + the off-axis fit); then xr_comfort_image_field gives that field.
void xr_comfort_set_wide(bool on);
bool xr_comfort_wide(void);
// The field the eye image being shown covers (tangents l, r, u, d): the headset's field when drawn wide, else the game camera's own symmetric one.
void xr_comfort_image_field(int eye, float f[4]);
// The angular size of a flat panel of this kind and aspect (width / height): its width in degrees, and the vertical angle of its centre (negative = below the view axis).
void xr_comfort_extent_deg(XrComfortKind k, float aspect, float *width_deg, float *cy_deg);
// The rectangle a flat panel of this kind occupies in an image whose field is `field`: x, y, w, h as fractions of the image (y down). False: comfort is off
// (the caller keeps its old sizing).
bool xr_comfort_rect(XrComfortKind k, float aspect, const float field[4], float rect[4]);
// The PC preview / stream: widen the game camera to the headset's field and fit each eye image to it (as xr_stereo.c does on the Quest). pair = both eyes' E.
// flat: a menu / screen frame: no widening, no fit. Returns true when the fit is on.
bool xr_comfort_preview_pair(const float el[16], const float er[16], bool flat);
// The lens-view outline of the PC preview (LARECOMP_SSHD_LENS_MASK=1): the exponent of the superellipse outside which the picture is darkened (0 = off).
float xr_comfort_lens_mask(void);
