// sshd-quest VR controls: the Touch controllers (as the stream's POSE packet carries them) -> SSHD's input. BetterVR-style, ported in structure from the
// sister Breath of the Wild project's runtime/xr/xr_controls.c (tap / hold buttons, body zones for the grips, comfort turn); the table is sshd/docs/vr-views-controls.md.
// Platform neutral: no OpenXR, no game calls here (those are xr_controls_apply / the script driver, in the .c under !XRCTL_PURE), so the unit test
// (sshd/tests/test_xr_controls.c) runs the same code.
//   Joy-Con pad:     buttons + sticks (XrCtlPad, bit numbers are runtime/hle/input.c's BTN_*)
//   Joy-Con motion:  per hand (0 left = shield / Nunchuk, 1 right = sword, pointer): orientation relative to the reference yaw, angular velocity, linear acceleration
#pragma once
#include "xr_climb.h"
#include "xr_rope.h"
#include <stdbool.h>
#include <stdint.h>

#include "../../sshd/stream/stream_proto.h"
#include "../hle/motion_hands.h"

enum {   // input.c's BTN_* bits
    XB_A = 0, XB_B, XB_X, XB_Y, XB_LSTICK, XB_RSTICK, XB_L, XB_R, XB_ZL, XB_ZR, XB_PLUS, XB_MINUS, XB_LEFT, XB_UP, XB_RIGHT, XB_DOWN
};
#define XBM(b) (1ull << (b))

typedef struct { uint64_t buttons; int32_t lx, ly, rx, ry; } XrCtlPad;
typedef struct { bool on; float q[4], w[3]; bool has_acc; float a_g[3]; } XrCtlHand;   // q: Switch axes (x right, y away, z up), w: rotations/s about the controller's own axes, a_g: g without gravity
enum { XZ_NONE = 0, XZ_SHOULDER, XZ_HIP };                                              // where a grip was squeezed (relative to the head)
enum { XTURN_PASS = 0, XTURN_SNAP, XTURN_SMOOTH };                                      // right stick: the game's own, or comfort turning (snap / smooth)
typedef struct {
    XrCtlPad pad;
    XrCtlHand hand[2];
    float turn_deg;          // yaw to turn the view by this update (+ = left); only in snap / smooth mode, where the right stick's x is consumed
    bool recenter;           // both thumbsticks held 1 s
    bool menu_request;       // left X held 1 s: the VR menu (settings, recenter, warp to partner)
    bool bash;               // this call started a shield bash from a forward push of the left hand
    bool fatal;              // the right hand's stab is being mirrored onto the left Joy-Con (the Fatal Blow)
    int zone[2];             // XZ_* the grip of each hand is held in (0 none)
    bool crouch;             // he sneaks (left stick click): the eye sits lower (xr_firstperson.c), the stick is held under a slow walk
    bool raised;             // the raised sword (Skyward Strike): the game is being fed an upright, still sword hand
    float buzz; int buzz_ms; // a rumble pulse for the right hand to start now (amplitude 0..1, 0 = none): the charge of the Skyward Strike
    float cue; int cue_hand; // the tightrope's felt lean: a 50 ms tick to start now on that hand (0 left, 1 right); 0 = none
} XrCtlOut;

typedef struct {
    int turn_mode;           // XTURN_*
    float snap_deg;          // 30
    float smooth_deg_s;      // 120
    float dead;              // stick dead zone, 0.12
    bool swap_hands;         // not used by the mapping yet (left-handed play: a later setting)
    bool guard_raise;        // the left hand raised in front of the chest holds the shield up (L), as the grip does: LARECOMP_SSHD_SHIELD_RAISE=1 turns it on (default off)
    bool hold_still;         // the left Joy-Con's turn / acceleration reach the game only as a shield flick, a bash (thrust with the shield up) or with the right hand swinging too (spin): LARECOMP_SSHD_LEFT_STILL=0 turns it off
    bool sky_raise;          // the raised-sword state below (default on): LARECOMP_SSHD_SKY_RAISE=0 turns it off
    float guard_up_m;        // the left grip this far under the head or higher (m, 0.40) and ahead of it: shield up; it drops again under guard_up_m + 0.10
} XrCtlConfig;

typedef struct {
    XrCtlConfig cfg;
    bool held[8];            // hysteresis: ZL ZR L R
    uint64_t pulse_until[16]; // per pad bit: synthesized tap end (ns)
    uint64_t press_ns[4];    // left X, both-sticks, ...
    bool x_down, x_menu_fired, rc_fired, snap_armed;
    bool riding;             // set by the caller before each update: he rides the Loftwing (left X is the game's X then: the charge)
    bool x_ride;             // this press of left X began on the Loftwing
    int body;                // set by the caller: XR_BODY_* (xr_climb.h): a tightrope, a climb, a hang
    int rope_lean;           // set by the caller: his roll on the rope (+ right), felt as ticks in that hand
    bool no_pull;            // set by the caller: no climbing by pulling with the hands (setting vr_climb_hands off)
    XrShake shake[2];        // (a shake of either hand on the rope)
    uint64_t shake_until, cue_next;
    XrPull pull;
    int zone[2];             // zone chosen when each grip went down
    uint64_t last_ns;
    MotionAccelFilter acc_f[2];
    uint64_t logged;
    bool guard;              // the raised-hand shield is up
    bool grip_prev;          // the left grip (free zone) was down last update
    uint64_t draw_until;     // the synthetic draw flick of the right Joy-Con (right grip squeezed at the shoulder) runs until then (ns)
    uint64_t flick_until;    // the synthetic shield flick (3 rev/s about x, 3 g forward) runs until then (ns)
    uint64_t push_ns;        // when the last forward push of the left hand sent a shield bash (refractory)
    uint64_t fatal_until;    // the right hand's downward stab is mirrored onto the left Joy-Con until then (the Fatal Blow, only while the game offers it)
    bool test_fatal_offer;   // (XRCTL_PURE tests) the game offers the Fatal Blow
    uint64_t window_until;   // the left hand's own motion goes through until then (a bash, a spin)
    bool test_shield_up;     // (the unit test's stand-in for the game's shield state)
    uint64_t guard_ns;       // when the left hand came into the guard zone (it must stay 100 ms)
    bool sky_on;             // the raised-sword state
    uint64_t sky_since, buzz_next;
    float sky_mix, sky_q[4]; // eased from the true aim (0) to sky_q, the upright orientation chosen on entry (1)
    int sky_charge_was;
    uint64_t throw_ns;       // a carried thing: the overhand gesture given to the game since then (0 = none; xr_controls.c)
    bool test_carry, test_throw;   // (XRCTL_PURE tests) he carries something; a throwing movement was seen
    bool crouch, lc_down, lc_chord;   // sneaking; the left stick's click now, and whether the right one joined it (recenter)
    float crouch_tilt;       // the stick's largest tilt while he sneaks (0..1; 0 = the default)
    bool test_crouch_ok;     // (XRCTL_PURE tests) he is on foot in the player's hands
    bool test_sky_ok;        // (XRCTL_PURE tests) the game allows the raised state: sword out, on foot, playing
    int test_sky_charge;     // (XRCTL_PURE tests) 0 nothing, 1 charging, 2 charged
} XrCtl;

void xr_controls_config_default(XrCtlConfig *c);
void xr_controls_config_env(XrCtlConfig *c);        // LARECOMP_SSHD_XR_TURN=pass|snap|smooth, _XR_SNAP_DEG, _XR_SMOOTH_DEG_S
void xr_controls_init(XrCtl *s, const XrCtlConfig *c);
// One POSE sample -> the game's input. ref_yaw_q: the session's reference yaw (x y z w, a rotation about up) the picture's forward is built on, NULL = the head's own yaw.
void xr_controls_update(XrCtl *s, const StreamPoseMsg *p, const float ref_yaw_q[4], uint64_t now_ns, XrCtlOut *out);
// Which body zone is a hand (grip position) in, relative to the head (heading only): XZ_*
int xr_controls_zone(const float head_p[3], const float head_q[4], const float hand_p[3]);

#ifndef XRCTL_PURE
void xr_controls_apply(const XrCtlOut *o);         // touch_set_buttons / sticks, input_motion_hand / _accel
float xr_controls_turn_deg(void);                  // total comfort turn since start (+ = left) for the head hook; 0 in pass mode
// LARECOMP_SSHD_XRCTL_SCRIPT=<file> [LARECOMP_SSHD_XRCTL_START=<present frame>]: a thread plays the script's synthetic poses (xr_controls_script.c grammar in the .c) into the same
// update / apply code at 250 Hz. Call once from anywhere on the game side (cheap after the first call).
void xr_controls_script_tick(void);
#endif

// the script generator (pure): the poses at script time t (ms) of a script text; returns false when the text is bad (err gets a line)
typedef struct XrCtlScript XrCtlScript;
XrCtlScript *xr_controls_script_parse(const char *text, char *err, int errn);
void xr_controls_script_free(XrCtlScript *sc);
void xr_controls_script_pose(const XrCtlScript *sc, double t_ms, StreamPoseMsg *out);
double xr_controls_script_end_ms(const XrCtlScript *sc);
// The test script's clock (ms): it runs with the wall clock only while the game presents. A game that stands still (busy PC: 18 s in one present) stops it
// instead of letting the presses fall into the standstill. At most XRCTL_CLOCK_GAP_MS of wall time count per present and per call.
#define XRCTL_CLOCK_GAP_MS 150.0
typedef struct { double t; uint64_t last_ns, present, present_ns; double stood; } XrCtlClock;   // stood: the wall time left out so far (ms)
double xr_controls_script_clock(XrCtlClock *k, uint64_t now_ns, uint64_t present, bool wall);
