// Co-op: the partner is not drawn while standing inside my own head (story scenes put both players on one spot; in first person their head, hair and arms
// then fill my view). Rule only: no game memory, no renderer. The draw decision is in nvn/vulkan/exec_pose.inc, the radar label asks coop_near_hidden().
// Game units (cm), y up.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define COOP_NEAR_HIDE 60.0f   // their body axis closer than this to my eye, horizontally: hidden
#define COOP_NEAR_SHOW 80.0f   // shown again from here (hysteresis)

typedef struct {
    bool first_person;          // my camera is at Link's head; otherwise they are always drawn
    bool in_event;              // a story scene / event is running
    float eye[3], me[3], them[3];   // my camera, my feet, their feet (world)
} CoopNearIn;

#ifdef __cplusplus
extern "C" {
#endif
bool coop_near_rule(bool hidden, const CoopNearIn *in);        // the next state from the last one (pure)
bool coop_near_update(const CoopNearIn *in, uint64_t now_ms);  // render thread, once per present
void coop_near_scene(bool on, uint64_t now_ms);                 // game thread, once per frame: a shared story scene, the partner stays hidden
// Where the partner is drawn in a shared scene that has room for both: a step to the side of the mark both stand on. `side`: how far to the right of
// where they face (negative: left), 0 = where they are. The direction is kept through the scene, and taken anew when the scene moves them elsewhere.
typedef struct { bool have; float dir[2], feet[2]; } CoopBeside;
void coop_beside(CoopBeside *b, float side, const float feet[3], float yaw, float out[2]);   // -> x and z to add (pure)
bool coop_near_hidden(uint64_t now_ms);                        // any thread: hidden now (false once no update came for half a second)
#ifdef __cplusplus
}
#endif
