// Skyward Sword HD co-op: "my real arms". The SENDER's captured Link pose is changed before it goes on the wire so that the partner sees the upper arms, forearms and
// hands follow the sender's controllers and the head follow the headset. Nothing on the wire or in the receiver changes: an older build just shows it.
//
// This file is pure math and state (no game, no renderer, no XR): sshd/tests/test_coop_arms.c builds it on its own. The glue is coop_arms_glue.c.
// Everything is in the pose replay's own space: relative to Link's feet and facing (+x = his left, +y up, +z forward), 3x4 row-major bone matrices,
// game units (about 1 cm).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COOP_ARMS_FORE_LEN 26.5f   // elbow -> wrist in Link's rig (rest pose: 46.7 -> 73.2)
#define COOP_ARMS_MAX_IDS 512
// A palette this big is one of his body model's. A draw's palette is its mesh's highest matrix id + 1: in the green tunic the mesh with his arms and bracers (1662
// vertices) has 135, the other body meshes 186 and up; the head models stay at 44 or less. (150 left that mesh, the forearms, in the game's animation.)
#define COOP_ARMS_BODY_NBONES 100
#define COOP_ARMS_BLEND_MS 200     // game's animation <-> real arms

// ---- the solve
typedef struct {
    float U[12], F[12];   // the upper arm and forearm bones: origin at the shoulder / elbow, x along the bone, y toward the thumb side
    float wrist[3];       // the wrist actually reached (the target, or the arm's full reach toward it)
    float twist;          // the hand's roll against the forearm's natural one (radians): keep it and pass it back in, so it never jumps by a turn
} CoopArmSolve;
// side 0 left, 1 right. shoulder: the model's; upper: its upper arm's length; target: the wrist wanted; thumb: the hand's thumb direction. prev_twist: the last solve's (0 first).
bool coop_arms_solve(int side, const float shoulder[3], float upper, const float target[3], const float thumb[3], float prev_twist, CoopArmSolve *out);
// The headset's pitch and roll (radians) from its forward and up vectors in the room (y up). The roll is how far the right ear sinks, so it stays the same however far the head is pitched
// (measured against the head's own up it grew with the pitch: a 5 degree tilt while looking at one's feet read as 27).
void coop_arms_head_angles(const float fwd[3], const float up[3], float *pitch, float *roll);
// The head's turn (radians): yaw + = to his left, pitch + = up, roll + = toward his right shoulder. Clamped to what a neck does.
void coop_arms_head_rot(float yaw, float pitch, float roll, float R[9]);

// ---- which vertices of his body move with what (from the mesh's bind pose: T pose, arms along +-x, shoulder |x| 17.7, elbow 46.7, height 138.8)
typedef struct { uint8_t known, side; float arm, fore, head; } CoopArmWeight;  // arm: how much the arm (not the torso) owns it; fore: how much of that the forearm; head
CoopArmWeight coop_arms_weight_of(uint32_t id, float x, float y);              // id = matrix id (0..18 are bones: by id), x, y = mean bind position of its vertices

// ---- per frame
typedef struct {
    uint32_t now_ms;
    bool on[2];           // side follows its controller now
    float hand[2][12];    // where the sender's own view has that hand (the hand mesh's matrix: wrist at the origin, x fingers, y thumb)
    bool head_on;
    float head_yaw, head_pitch, head_roll;
} CoopArmsIn;
void coop_arms_begin_frame(const CoopArmsIn *in);
bool coop_arms_active(void);   // something is (still) blended in

// ---- the draws of the frame, edited in place
typedef struct {
    uint32_t vertices;
    uint16_t tag;
    bool rigid;
    int kind;                 // coop_pose_link_kind
    const float *moved;       // NULL, or where the sender's own view put this piece instead (an item in a hand), same space
} CoopArmsDraw;
void coop_arms_weights_set(uint32_t id, CoopArmWeight w);
bool coop_arms_weights_known(uint32_t id);
void coop_arms_edit(const CoopArmsDraw *d, float (*bones)[12], uint32_t count);
void coop_arms_reset(void);

#ifdef __cplusplus
}
#endif
