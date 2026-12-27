// sshd-quest VR: playable first person (runtime/xr/xr_firstperson.c; the rules and results are sshd/docs/first-person.md).
// First person is opt-in (LARECOMP_SSHD_FIRST_PERSON=1, xr_view.h). This module owns what happens around the camera hook (xr_head.c):
//   * the base heading the player faces (the game's own camera heading is NOT followed: its chase logic would pull the view),
//     turned by the comfort turn (right stick: snap / smooth) and by nothing else; the headset's rotation is added on top by xr_head.c;
//   * the eye point: Link's head (measured from his head bone, smoothed: crouching lowers it, walking bob is filtered);
//   * the rules per Link state (ladder, ledge, swimming ... = smooth switch to third person), the blend between the two views;
//   * the left stick rotated so "forward" is where the player looks (or where the body points: LARECOMP_SSHD_FP_MOVE);
//   * Link turned to face the view when an item / lock-on trigger is pressed (aim by look);
//   * the comfort vignette strength, the near plane, the arms / head hiding decisions xr_body.c asks for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../../sshd/stream/stream_proto.h"

// Called by the LookAtCamera hook with the game's own pos / at (world, y up) and Link's position: writes the first-person camera
// (blended with the game's by the state rules) and returns true; false = leave the game's camera (not first person now, or the game's own
// first-person item camera: Slingshot, Beetle, Bow aim, dowsing).
void xr_fp_set_cpu(void *c);   // the game thread's Cpu (kept for the eye wall check: calls the game's BG line check)
bool xr_fp_camera(uint64_t cam_obj, const float pos[3], const float at[3], const float lp[3], float ly, float opos[3], float oat[3]);
// Called by the hook after the head's rotation was added: the heading (radians, + = left, atan2(x, z)) the camera finally looks along;
// writes Link's facing when a trigger latch asks for it.
void xr_fp_after_head(float out_heading, float head_yaw, const float pos[3], const float at[3]);

// 0..1: how much of the camera is the first-person one (1 = fully, 0 = the game's third-person camera); 0 when first person is off.
float xr_fp_blend(void);
// Head / hair / hat of Link are not drawn from this blend on (0.35), arms: only when fully in first person and not in a game aim mode.
bool xr_fp_hide_head(void);
bool xr_fp_hide_arms(void);
uint32_t xr_fp_action(void);   // his action number (the render side's copy)
bool xr_fp_blend_gap(void);   // body hidden, hands not yet at the controllers (a blend into / out of first person)
// The game's own first-person item camera is on (the camera sits at Link's head by itself): the hands stay visible there.
bool xr_fp_game_aim_mode(void);
bool xr_fp_base_heading(float *h);
// Link's head height above his feet (game units) the body hook measured (hidden head draw): the eye follows it.
void xr_fp_head_seen(float dy);
// Link's current eye height above his feet the hide rule uses (the filtered measurement, default 150).
float xr_fp_eye_dy(void);

// The pad, after the game's own sources are summed (runtime/hle/input.c): comfort turn from the right stick, the left stick rotated into the game
// camera's frame, the trigger latch. lx, ly, rx, ry: -32767..32767, y up. buttons: input.c's BTN_* bits. No-op unless first person is blended in.
void xr_fp_input(bool in_world, uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);

// Comfort vignette strength 0..1 for this present (LARECOMP_SSHD_FP_VIGNETTE = the maximum, 0 = off: default); grows with Link's speed and the view's turn rate.
float xr_fp_vignette(void);
// Recenter: the base heading goes back to the game camera's heading.
void xr_fp_recenter(void);
// HUD panel in first person (xr_hudpanel.c asks): scale and drop of the cropped panel; false = third person (the normal panel).
bool xr_fp_hud(float *scale, float *drop);
// Not in first person this present (cutscene, menu, title, off): resets the blend and the base heading.
void xr_fp_idle(void);
// Once per present (xr_view_update): the scripted window shots of LARECOMP_SSHD_FP_SHOT_LIST.
void xr_fp_tick(uint64_t frame);
// The near plane (game units) the main camera is clipped at in first person (0 = the game's own): applied by xr_eye.c's projection patch.
float xr_fp_near_units(void);

// ---- Link's hands at the controllers (first person). Producers (the Quest's Touch input, the stream host, the scripted test poses) hand every pose sample in; the renderer hook
// (xr_body.c) asks for the world matrix of a hand: grip pose -> world through the view's base heading and the eye, then the hand mesh's frame K on it.
// The mesh frame (fingers +x, thumb +y, the right palm +z / the left -z, wrist at the origin, K = the grip's rotation turned -90 deg about x, wrist 5.5 cm behind the palm point) was measured by
// SkyRecomp-VR (MIT, Copyright (c) 2026 Apolinario-coder, Copyright (c) 2026 marclemieux64 and AL56201), runtime/vr/vr_rig.c hand_k; LARECOMP_SSHD_FP_HAND_K=<rx>,<ry>,<rz>,<back cm> tunes it.
void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]);
// W: row-major 3x4 (R | p), world, game units; false = no fresh pose for that hand (side 0 left, 1 right).
bool xr_fp_hand_world(int side, float W[12]);
// LARECOMP_SSHD_FP_HANDS=follow (default: draw Link's hands at the controllers while poses arrive) | hide.
bool xr_fp_hands_follow(void);
// True while Link runs (speed > ~230 units/s, hysteresis): the remaining body parts (legs, belt, buckle) are hidden too. LARECOMP_SSHD_FP_RUN_HIDE_OFF=1 switches that off.
bool xr_fp_running(void);
// The eye follows Link's head bone in 3D (the face mesh's median bone, an offset from his position in world units; xr_body.c calls it for every face draw): crouching, rolling,
// knockdowns, falls and ragdolls move the view with the head, with only a tiny filter (LARECOMP_SSHD_FP_EYE_TAU_MS, 35 ms); walking / running on the ground keeps a 0.3 s filter on the
// height (the bob). The view's ROTATION is never taken from the head. LARECOMP_SSHD_FP_EYE_FILTER=old: the first version (height only, 0.4 s low-pass).
void xr_fp_head_pos(float dx, float dy, float dz);
// The view-space model-view (3x4 rows, relative to the game camera = his eye) of a hand at its controller, mesh frame included: needs no world position of Link's.
bool xr_fp_hand_view(int side, float MV[12]);
// The face mesh's median bone as a view-space vector from the camera (xr_body.c); with lp = Link's actor position it becomes the offset xr_fp_head_pos wants.
void xr_fp_head_view(const float t[3], const float lp[3]);
// The hand mesh's own axes (xr_body.c measures them): fingers and thumb in mesh coordinates; the default hand orientation (LARECOMP_SSHD_FP_HAND_MODE=legacy: the old fixed K) maps them onto the controller's
// aim frame: fingers forward, thumb up, palm inward. LARECOMP_SSHD_FP_HAND_ROT=<rx>,<ry>,<rz>[,<back cm>] adds a turn about the aim axes (default 0,0,0,5.5).
void xr_fp_set_hand_mesh(int side, const float f[3], const float t[3], const float p[3]);   // fingers, thumb, palm normal (mesh coordinates)
bool xr_fp_hand_mesh_known(int side);
bool xr_fp_dir_to_view(const float w[3], float v[3]);
bool xr_fp_hand_local(int side, const float m[3], float a[3]);   // a hand-mesh direction in the controller's aim frame
void xr_fp_set_face_old(int old);     // (test aid: the old facing rule on / off)
void xr_fp_set_view_heading(float h);   // (test aid: the base heading, game thread)
bool xr_fp_claw_view(float v[3]);   // the Clawshots' claw object in view space (false: none)
bool xr_fp_eye_world(float e[3]);   // the eye the hands are placed from (false: no hand was placed lately)
bool xr_fp_view_heading(float *h);   // the heading of the rendered view (false: first person not blended in)
void xr_fp_hand_tracked(int side, bool tracked);   // whether the runtime still sees that controller (a hand lost for 1.5 s is not drawn)
bool xr_fp_to_view(const float W[12], float MV[12]);
void xr_fp_head_dir(const float v[3], float w[3]);   // a direction of the hands' frame (the head's yaw) in the world (game thread; xr_aim.c)
bool xr_fp_hand_ray(int side, float o[3], float d[3]);   // a controller's aim ray in the world (game thread; xr_aim.c)
bool xr_fp_line(void *cpu, const float a[3], const float b[3], float hit[3]);   // the game's background line check a -> b (game thread, with the calling hook's Cpu)
bool xr_fp_beetle_view(void);   // game thread: the view rides with the Beetle (its flight); the hand does not aim then
