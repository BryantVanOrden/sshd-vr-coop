// Skyward Sword HD co-op: how the partner looks as Zelda. Shared pieces; sshd/docs/zelda-skin.md.
//   * Zelda body retarget: the palette of Zelda's meshes (body 186 matrices, face 28, hair 26, handL 6, handR 9) computed from the live bone palette of a Link body
//     (a draw with >= 300 matrices, constant buffer 3, view-multiplied 3x4 row-major). Used by zelda_skin.c (P2 actor) and meant for the pose replay (coop_pose.c / exec.c replay of kept draws).
//   * NOT here (not built): the per-player recolour of Link's textures (Trofish's look_texture_swap in exec.c); it belongs to the replay's exec.c hooks, see zelda-skin.md section 3b.
// The table comes from sshd/tools/zelda_skin/make_retarget.py (game-derived, never committed): LARECOMP_P2_SKIN_TABLE or work/zelda_skin/retarget.bin.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define COOP_SKIN_NLINK 19   // Link's palette matrices 0..18 are his bones (backbone2, head, armL1/2, armR1/2, waist, legL1/2, footL, toeL, legR1/2, footR, toeR, fskirtL1, fskirtR1, rskirtL1, rskirtR1)

bool coop_skin_load(const char *path);                 // once; false = no table (nothing is retargeted)
int coop_skin_model_for(uint32_t palette_n);           // Zelda model whose palette has n matrices, or -1
const char *coop_skin_model_name(int model);

// Link's 19 bone matrices in world space from his palette `pal` (view-multiplied, view = the main camera 3x4). link_is_skin: his entries are W*invbind (detected: waist at his feet), else W.
void coop_skin_link_world(const float *pal, const float *view, int link_is_skin, float W[COOP_SKIN_NLINK][12]);

// The retargeted palette of Zelda model `model` (n matrices; entries without a term are copied from `orig`) for Link bones W seen through `view` (use the CURRENT main view:
// W is world space, so a delayed / replayed pose lands correctly). z_local: Zelda's single-node entries are world matrices (see zelda_skin.c detection; default 1).
// The partner's hand piece as it is replayed (world, wrist at the origin, x fingers, y thumb), side 0 left / 1 right: her own hand models turn with it (their table
// entry only knows the forearm). NULL: forearm only. Kept until set again.
void coop_skin_set_hand(int side, const float W[12]);
bool coop_skin_build(int model, const float W[COOP_SKIN_NLINK][12], const float *view, int z_local, const float *orig, uint32_t n, float *out);
void coop_skin_rot_only(float *pal, uint32_t n);       // palette -> the rotation-only blocks 4 / 5

// small 3x4 helpers
void coop_skin_mul34(const float *A, const float *B, float *C);
void coop_skin_inv_rigid(const float *V, float *O);
void coop_skin_world_pos(const float *V, const float *m, float *w);
const float *coop_skin_rest(int link_bone);   // Link's rest world 3x4 of palette bone 0..18
int coop_skin_model_by_name(const char *name);   // "Zelda_body" / "Zelda_face" / "Zelda_hair" / "Zelda_handL" / "Zelda_handR"
// The pieces on the local player's head (coop_head.h). m: a draw's first matrix in the world.
void coop_skin_head_note(const float m[12], uint64_t now);
void coop_skin_head_last(float m[12]);   // the newest noted (world); meaningful after coop_skin_head_has said true
bool coop_skin_head_has(uint64_t vbuf, uint32_t vertices, bool rigid, const float m[12], uint64_t now);
