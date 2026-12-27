// Skyward Sword HD co-op: the partner's Link by POSE REPLAY.
//
// Each player's own Link is authoritative on their own device. The renderer (runtime/nvn/vulkan/exec_pose.inc, a few hooks in exec.c)
// recognises every draw of Link's pieces (skinned meshes with their bone palette, rigid pieces with their one matrix), captures the bone matrices
// feet-relative and independent of the camera (this file), and the co-op link sends them (sshd/coop/coop_net.c COOP_K_POSE, runtime/coop/coop_sshd.c).
// The receiving renderer draws Link's pieces AGAIN with the partner's matrices, about COOP_POSE_DELAY_MS behind, blended from a ring of poses.
// So the partner has Link's exact animation, sword, shield and held items, with no second actor, no input and no heap.
//
// Ported from TrofishDotRPM/SkyRecomp (MIT, Copyright (c) Apolinario-coder and contributors, see LICENSE-LASRecomp): coop_pose.c / .h (capture, the
// feet-relative conversion, the ring and its blending, same_in / the stand-in rule). Changed here: a compact delta wire format (quaternions, per-bone
// "same" flags, keyframes) instead of 24 bytes per bone, a layout (part list) that is sent only when it changes, our own clock, a world check (stage + room),
// loss / reconnect handling, statistics, and the skin hook below.
//
// No game knowledge and no renderer in here: tools/test_coop_pose.c builds it on its own.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COOP_POSE_MAX_BYTES 30000  // one encoded message (coop_net fragments it for the wire; a keyframe with the layout is about 12 KB)
#define COOP_POSE_DELAY_MS 100     // how far behind the partner is played: a late pose rarely means a jump
#define COOP_POSE_STALE_MS 1500    // no pose for this long: the partner is not drawn (lost, left, or in first person with nothing to copy)

// The one clock of this file (ms, monotonic). Used by the renderer and the network side alike.
uint64_t coop_pose_now_ms(void);

// ---- sender side
// Render thread, once per draw of one of Link's pieces: its bones (`count` 3x4 row-major matrices in view space). `frame` changes each presented frame;
// what a frame gathered is ready to send once the next one begins. A piece is named by its vertex count, kind and `tag` (where its mesh sits in memory
// relative to his model: the same on every machine). hidden: drawn with every face culled (the game hiding it, as his blade in its sheath).
// view: the 3x4 view matrix of the draw (rows, orthonormal rotation); feet: Link's world position (the game's); yaw: the way he faces (radians, game's; any angle that
// follows him will do: bones are kept relative to it so that turning does not change every bone on the wire).
void coop_pose_capture(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, bool hidden, const float *bones, uint32_t count, const float view[12],
                       const float feet[3], float yaw);
// The sender may change the bones before they are kept (coop_arms.c: the partner sees the real arms): after they are made relative to his feet and facing.
typedef void (*CoopPoseEditFn)(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, float (*bones)[12], uint32_t count, const float view[12], const float feet[3], float yaw);
void coop_pose_set_edit_hook(CoopPoseEditFn fn);
// Each rigid piece of the partner as it is about to be drawn, in their body's frame (3x4 rows); for the turn log.
void coop_pose_set_seen_hook(void (*fn)(uint64_t frame, uint32_t vertices, const float *rel));
void coop_pose_to_relative(float out[12], const float view_matrix[12], const float view[12], const float feet[3], float yaw);
// Any thread: the least time (ms) before the next message may be taken: 50 normally, more while the budget (LARECOMP_COOP_POSE_KBIT, default 100) is exceeded.
uint32_t coop_pose_min_interval_ms(void);
// Any thread: the identity of the world this player is in (hash of stage name + room). Poses of another world are never drawn.
void coop_pose_set_world(uint32_t world_hash);
// Any thread: encode the newest finished pose (at most one per call; the caller sets the rate). Returns the byte count, 0 = nothing new.
size_t coop_pose_take(uint8_t *out, size_t cap);
// Any thread (the sender asks after a reconnect): the next message is a keyframe with the layout.
void coop_pose_request_key(void);

// ---- receiver side
// Any thread: one message from the network. Untrusted; false if malformed (nothing kept). A delta whose base was lost is dropped (counted) until the
// next keyframe, which is never later than COOP_POSE_KEY_EVERY messages.
bool coop_pose_receive(const uint8_t *data, size_t size);
// Render thread: whether a recent pose of the partner's, in this world, is there to replay.
bool coop_pose_have(void);
// Render thread: where the partner stands (world, their newest pose); false as coop_pose_have.
bool coop_pose_partner_feet(float feet[3]);
void coop_pose_beside(float side);   // game thread: draw the partner this far to their right (coop_beside), 0 = where they are
// Render thread: this draw's bones as they should be for the partner, under this camera (`view`). rot (may be NULL): the same without the translations.
// false: nothing received fits (no pose, stale, another world, or this part is not in theirs). The last pose is held while nothing newer comes (up to
// COOP_POSE_STALE_MS). alt (0: none): the vertex count of a piece that may stand in for this one when theirs is drawing that instead (an open hand for
// a gripping one). hidden (may be NULL): whether theirs was hidden.
bool coop_pose_apply(uint64_t frame, uint32_t vertices, uint16_t tag, uint32_t alt, bool rigid, float *bones, float *rot, uint32_t count, const float view[12],
                     bool *hidden);

// Render thread: the partner's head joint under this camera, at the moment being played (the first matrix of their hair), and whether their hair is hidden.
// false as coop_pose_apply, or their pose has no hair. For the pieces that are not on the wire and are carried with the head (coop_head.h).
bool coop_pose_partner_head(const float view[12], float head[12], bool *hidden);

// ---- the game's table of Link's pieces by vertex count (what texture / look a piece is), shared with the skin hook
enum { COOP_KIND_NONE = -1, COOP_KIND_SHIRT, COOP_KIND_TABARD, COOP_KIND_LOWER, COOP_KIND_BUCKLE, COOP_KIND_HAIR, COOP_KIND_FACE, COOP_KIND_EYES,
       COOP_KIND_HANDS, COOP_KIND_TUNIC, COOP_KIND_HAT, COOP_KIND_SLEEVES, COOP_KIND_LEGS, COOP_KIND_BELT };
int coop_pose_link_kind(uint32_t vertices, bool rigid);
// 168 and 348 are the sizes of the classic tunic's belt pouches AND of the thin blade parts of the Goddess swords. Only where the piece's vertices lie tells them apart: a pouch
// is loaded with his body, a sword tens of MB away. Taken for a pouch, the drawn blade was left out of the player-who-is-Zelda's own picture, and on the partner's screen it
// stayed where the game had it while the hilt went to the hand. `tag` as in coop_pose_capture: the distance from his body in 4 KB steps.
#define COOP_POSE_APART_TAG 1024   // 4 MB
int coop_pose_piece_kind(uint32_t vertices, bool rigid, uint16_t tag);
// Where his body's big meshes lay in the last frame (exec_pose.inc), and whether a buffer lies far from them (false while that is not known).
void coop_pose_note_model(uint64_t lo, uint64_t hi);
bool coop_pose_apart_from_model(uint64_t vb);

// ---- the skin hook: another module (runtime/coop/coop_skin.c, the Zelda look) registers it; the default is none (the partner is drawn as Link, plain).
// The replay calls begin() before it re-issues each of the partner's draws and end() after it. All on the render thread, while the renderer's own state
// for the draw is set; keep it cheap (it runs about 30 times per frame). Everything in `res` starts zeroed.
typedef struct {
    uint32_t vertices;     // the part's vertex count and kind (COOP_KIND_*, -1 = not in the table), rigid or skinned
    uint16_t tag;          // where its mesh sits in Link's model (distinguishes pieces of equal size, his two hands)
    bool rigid, hidden;    // hidden: the partner's is drawn culled (sheathed blade); a hook usually leaves hidden parts alone
    int kind;
    uint32_t nbones;
    const float *bones;    // the bone matrices this draw will use (view space, 3x4 row-major, nbones of them), read only
    int ntex;
    void *tex[8];          // the fragment textures of this draw (opaque renderer textures, NvnTexture *); for matching "his hair texture"
} CoopPoseDraw;
typedef struct {
    bool skip;             // do not draw this part for the partner at all
    bool use_tint;         // recolour: tint[0..2] colour, [3] strength 0..1 (mixed over the part's luminance), [4..6] glow, [7] power (1 = plain)
    float tint[8];
    void *tex_from, *tex_to;  // while this draw runs, every sample of renderer texture `tex_from` reads `tex_to` instead (both NvnTexture *); NULL = none
    // Another mesh for this part (the skinned Zelda mesh, sharing Link's bone palette): guest-visible vertex data in stream 0 and its vertex count.
    // 0 = keep Link's. (Untested in the renderer; the matrices are Link's, so the replacement must be skinned to the same palette.)
    uint64_t vbuf_addr, vbuf_size;
    uint32_t vertices;
} CoopPoseSkin;
typedef struct {
    void (*begin)(const CoopPoseDraw *d, CoopPoseSkin *res);
    void (*end)(const CoopPoseDraw *d);  // may be NULL
} CoopPoseSkinHook;
void coop_pose_set_skin_hook(const CoopPoseSkinHook *h);  // NULL: remove
const CoopPoseSkinHook *coop_pose_skin_hook(void);

// ---- statistics (any thread)
typedef struct {
    uint64_t tx_msgs, tx_bytes, tx_keys, rx_msgs, rx_bytes, rx_dropped_delta, rx_bad, rx_stale_world;
    float rx_delay_ms;      // how far behind the partner's newest pose the played moment is (COOP_POSE_DELAY_MS plus the network)
    float last_msg_bytes;
    uint32_t nbones, nparts, nslots;  // of the last pose gathered
    uint64_t replayed_draws, replayed_frames;  // counted by the renderer
    uint64_t bones_same, bones_delta, bones_abs, delta_mag;  // what the encoder made of the bones: unchanged, delta coded (with the sum of the integer steps), absolute
    uint64_t tx_overflow;   // messages that did not fit COOP_POSE_MAX_BYTES (dropped)
    uint64_t diag[8];       // why Link-shaped draws were or were not taken (see COOP_POSE_DIAG_*)
} CoopPoseStats;
void coop_pose_stats(CoopPoseStats *out);
void coop_pose_stat_replayed(uint64_t frame);  // one partner draw was issued this frame
enum { COOP_POSE_DIAG_MASKED, COOP_POSE_DIAG_BAD_BUFFER, COOP_POSE_DIAG_NO_VIEW, COOP_POSE_DIAG_NO_PLAYER, COOP_POSE_DIAG_NOT_NEAR, COOP_POSE_DIAG_NOT_HIS,
       COOP_POSE_DIAG_CAPTURED, COOP_POSE_DIAG_UNMATCHED };
void coop_pose_diag(int what);

// Test hooks (tools/test_coop_pose.c): the gather buffer's current pose as encoded, and a decode that does not touch the ring.
#ifdef COOP_POSE_TEST
size_t coop_pose_test_encode(uint8_t *out, size_t cap, bool force_key);
#endif

#ifdef __cplusplus
}
#endif
