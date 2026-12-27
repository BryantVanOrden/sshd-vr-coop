// "My real arms" (coop_arms.h): the glue to the game's view, the controllers, the pose capture and the renderer. See coop_arms_glue.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Any thread: the headset's orientation (x y z w), from the pose that feeds first person's hands.
void coop_arms_note_head(const float q[4]);
// Render thread, before coop_pose_capture: a skinned draw's matrix ids (attribute 0, u32) and bind positions (attribute 1, float3).
void coop_arms_note_mesh(const uint8_t *ids, uint32_t id_stride, const uint8_t *pos, uint32_t pos_stride, uint32_t count);
// Render thread, before coop_pose_capture: where the sender's own view moved this draw's matrix (view space; NULL: it did not).
void coop_arms_note_moved(const float *view_matrix);
void coop_arms_glue_init(void);   // registers the pose capture's edit hook (a constructor does it too)
