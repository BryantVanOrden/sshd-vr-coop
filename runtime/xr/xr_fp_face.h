// First person: when may we turn Link to the view, and what is the left stick relative to? (xr_firstperson.c; sshd/tests/test_fp_face.c.)
// The game turns him itself to whatever needs a facing (it snaps his yaw to the wall when he grabs a pushable thing, walks him to a place ...).
// A BLOCK list: only the actions in which the game leads him lose our write; every other action, known or not, behaves as it did before.
// Action = mCurrentAction (player +0x468), flags = mActionFlags (+0x460).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define XR_FACE_FLG_PUSHPULL 0x200000u   // (decomp FLG0_PUSHPULL: actions 0x6a holding, 0x6b, 0x6c moving)
#define XR_FACE_FLG_PLACED 0x100000u     // (the game moves him to a place: 0x16, 0x3f-0x42, 0x77, 0xb1)

static inline bool xr_face_led(uint32_t action, uint32_t flags) {
    if (flags & (XR_FACE_FLG_PUSHPULL | XR_FACE_FLG_PLACED)) return true;
    return action == 0x16 || (action >= 0x17 && action <= 0x2f)        // walked to a place; ledge, climbing up, ladder, vines
        || action == 0x36 || action == 0x37                             // hit and knocked back by his own bomb
        || action == 0x42 || action == 0x44                             // putting down, and just after (0x43 = carrying: he goes where he is looked)
        || (action >= 0x5a && action <= 0x5e)                          // the Clawshots' flight and hang: B while hanging turned him to the
                                                                        // view (into the target), and the drop then put him on top of it
        || (action >= 0x60 && action <= 0x63)                          // the Fatal Blow turns him to the enemy itself
        || (action >= 0x6a && action <= 0x6c)                          // push / pull
        || (action >= 0x81 && action <= 0x84);                         // the tightrope: his yaw is the rope's direction
}
// His yaw may be written to the view's heading (hard or slow catch-up).
static inline bool xr_face_may_turn(uint32_t action, uint32_t flags) { return !xr_face_led(action, flags); }
// The slow turn while he stands waits while the game offers something for A (AttentionManager +0x198 is not 0; measured: 1 at every prompt spot, 0 at
// every spot without one): turning him would take the prompt away. `held` and `turning` then start over (xr_face_idle_follow is not called).
// Not every prompt is the AttentionManager's: "Move" at a rolling log (label byte Link+0x638e = 0x22) leaves +0x198 at 0 (measured in Faron).
static inline bool xr_face_idle_may(bool standing, uint32_t offered, uint32_t label) { return standing && offered == 0 && label != 0x22; }
// He holds a thing to push / pull: the stick is read relative to the thing (his yaw, which the game set square to it), not to the head.
static inline bool xr_face_stick_on_object(uint32_t flags) { return (flags & XR_FACE_FLG_PUSHPULL) != 0; }
// The heading "stick forward" means (radians, atan2(x, z)): his own while he holds a thing, else the view (base, plus the head in look movement).
static inline float xr_face_forward(uint32_t flags, float his_yaw, float base, float head_yaw, bool move_look) {
    return xr_face_stick_on_object(flags) ? his_yaw : base + (move_look ? head_yaw : 0.0f);
}
// Standing still, his body follows the view once the head has been more than `start` off it (radians) for `wait` seconds, and then turns all the way
// round (err = view - his yaw). true = turn a step now. *held = how long it has been over, *turning = a turn is under way.
static inline bool xr_face_idle_follow(float err, float dt, float start, float wait, float *held, bool *turning) {
    if (fabsf(err) < 0.05f) *turning = false, *held = 0;
    else if (fabsf(err) > start) { *held += dt; if (*held >= wait) *turning = true; }
    else *held = 0;
    return *turning;
}
// The Bug Net in his hand: the net catches along his body's heading (a 60 unit sphere about 175 units out: some 20 degrees either way), not the view's,
// so the standing follow starts at 5 degrees instead. `on` = LARECOMP_SSHD_NET_FACE (0 turns this off).
static inline float xr_face_idle_start(float normal, bool net_in_hand, bool on) {
    return net_in_hand && on && normal > 0.0873f ? 0.0873f : normal;
}
// The grab of a rolling log (actor 0x15): A pressed at its long side, the log within 60 degrees of his facing OR of the view -> he is turned
// square to it once. Positions in game units, headings in radians (atan2(x, z)); log_yaw = the way it rolls. Returns false: leave him.
static inline bool xr_face_log_grab(const float lp[3], float his_yaw, float view, const float log[3], float log_yaw, float *out) {
    float rx = lp[0] - log[0], rz = lp[2] - log[2];
    float along = rx * sinf(log_yaw) + rz * cosf(log_yaw), side = rx * cosf(log_yaw) - rz * sinf(log_yaw);
    if (fabsf(lp[1] - log[1]) > 120.0f || fabsf(along) < 40.0f || fabsf(along) > 210.0f || fabsf(side) > 250.0f) return false;
    float want = along > 0 ? log_yaw + 3.14159265f : log_yaw;
    want = remainderf(want, 6.28318531f);
    if (fabsf(remainderf(his_yaw - want, 6.28318531f)) > 1.1f && fabsf(remainderf(view - want, 6.28318531f)) > 1.1f) return false;
    *out = want;
    return true;
}
