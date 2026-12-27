// sshd-quest VR: the Loftwing chase camera (runtime/xr/xr_chase.c).
// Riding the Loftwing the game's own camera follows the bird's pitch and turns hard (dives, banked turns), which in a headset makes people
// sick. In VR (stereo on) the camera then becomes a steady third-person chase view behind the bird: it sits behind Link along the
// bird's smoothed heading, a fixed height above him, always looking along that heading with the horizon level (no roll, no pitch swing).
// The head's rotation (xr_head.c) is added on top as everywhere else.
//   LARECOMP_SSHD_LOFTWING=chase|screen|game   chase (default in stereo): this camera; screen: the flat virtual screen while riding
//                                              (xr_view.c screen mode); game: the game's own camera (head turn only)
//   LARECOMP_SSHD_FORCE_LOFTWING=1             test: treat Link as riding (also on foot), to see the camera mechanics without the bird
//   LARECOMP_SSHD_CHASE_DIST / _HEIGHT / _AHEAD  game units behind (default 650), above (220) and the look-at distance ahead (1000)
//   LARECOMP_SSHD_CHASE_LOG=1                  log the riding signal and the filtered heading
// Riding signal: dAcPy_c::mCurrentAction (Switch +0x468; the Wii's 0x36C, found by the decomp's own `checkCurrentAction(0x86) || (0x8A)` in
// daPlayerModelBase_c) equal to ON_BIRD, 0x8A. Not run on the real bird (no save reaches the Sky): see sshd/docs/vr-polish.md.
#pragma once
#include <stdbool.h>

typedef enum { CHASE_GAME, CHASE_CHASE, CHASE_SCREEN } XrChaseMode;

// Riding the Loftwing (debounced), or forced by the env.
bool xr_chase_riding(void);
bool xr_chase_riding_seen(void);   // the last answer of xr_chase_riding, for other threads (the controllers): reads no game memory
XrChaseMode xr_chase_mode(void);
// True when Link rides and the mode is "screen" and stereo is on (xr_view_screen_mode adds this to its states).
bool xr_chase_wants_screen(void);
// Called by the LookAtCamera hook (xr_head.c) with the game's pos / at (world, y up): when the chase view applies, writes the chase camera's
// position, target and up vector and returns true.
bool xr_chase_camera(const float pos[3], const float at[3], float opos[3], float oat[3], float oup[3]);
