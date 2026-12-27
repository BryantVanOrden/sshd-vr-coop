// Skyward Sword HD co-op: the "Zelda skin" of the second Link (P2), done in the renderer. See sshd/docs/zelda-skin.md.
// Off unless LARECOMP_COOP_AVATAR=link2 and LARECOMP_P2_SKIN=zelda. P2 (a real second player actor) is still drawn by the game, with Link's model; the Zelda NPC
// (profile 223) stands at P2's position (runtime/coop/partner_link.c, LARECOMP_P2_SKIN=zelda spawns her and keeps P2's draw on). Here, on the skinned draws:
//   * P2's Link body palette (359 matrices, view-multiplied) is captured, P2's Link draws are not drawn;
//   * the draws of Zelda's meshes (body, face, hair, hands) get a bone palette computed from P2's live bones through a table made offline from the player's
//     dump (sshd/tools/zelda_skin/make_retarget.py): her mesh moves with Link's animation.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../xr/xr_body.h"
#include "coop_pose.h"

// exec.c, every draw before its pass is begun (slots = st.ubuf[0], 18 {addr, size} pairs). Returns true = skip this draw. Also notes the draw for zskin_patch_cbuf.
bool zskin_draw(const uint64_t *slots, const XrBodyDraw *d, uint64_t fs_hash, unsigned rt_w, unsigned rt_h);

// exec.c cbuf_info, a vertex-stage constant buffer idx (the draw's ubuf slot) with the guest range addr / size: true = out[0..size) holds the replacement
// (the retargeted bone palette of a Zelda draw), cap = room in out.
bool zskin_patch_cbuf(int stage, int idx, uint64_t addr, uint64_t size, void *out, uint64_t cap);

// exec.c, after its own tint logic: true = tint[8] now holds the recolour of this draw (LARECOMP_P2_SKIN=recolor: P2's Link draws).
bool zskin_tint(float tint[8]);

// The pose-replay path (coop_skin.c's skin hook calls zskin_replay_piece; coop_avatar.c asks zskin_partner_world to place Zelda's NPC, whose draws then get the partner's bones):
bool zskin_replay_piece(const CoopPoseDraw *d, CoopPoseSkin *res);
bool zskin_partner_world(float pos[3]);
// Game thread: the world matrix (3x4) of our Zelda actor `which` (0 the partner's, 1 the local player's), NULL when it is gone. Draws are hers only with their model on it (zskin_own.h).
void zskin_puppet_publish(int which, const float *mtx);
uint64_t zskin_puppet_seen(int which);
bool zskin_mesh_coming(void);   // the partner is drawn with Zelda's own mesh (table loaded, not the recolour-only paths)
void zskin_puppet_away(bool away);   // game thread: the figures are taken away on purpose (a scene with the real Zelda): the partner is not drawn meanwhile
bool zskin_puppet_lost(int which, uint64_t made);   // true: she should be on screen and is not drawn; make her again
bool coop_skin_zelda_wanted(void);   // coop_skin.c: the partner appears as Zelda (his own choice) or LARECOMP_COOP_SKIN=zelda

// Game thread (coop_avatar.c): does the LOCAL player appear as Zelda (a second Zelda NPC is then kept `*up` units above her own Link, and zelda_skin.c gives it her Link's bones)?
bool zskin_self_wanted(float *up);
// exec.c, after xr_body_hide_draw: true = do not draw (Link's own hand mesh in first person while the local Zelda's hands are drawn at the controllers).
bool zskin_hide_late(const XrBodyDraw *d);
