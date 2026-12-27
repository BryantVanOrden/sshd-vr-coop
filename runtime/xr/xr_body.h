// sshd-quest VR: Link's own body in first person (runtime/xr/xr_body.c).
// In first person (LARECOMP_SSHD_FIRST_PERSON=1, view state play) the camera sits at Link's head, so his head, hair and hat fill the view.
// The translator hides those draws: skinned draws of the player's model whose bones lie in the head zone (and, with
// LARECOMP_SSHD_FP_ARMS=0, his arms and hands stay; with LARECOMP_SSHD_FP_ARMS=hide they go too).
// Everything is OFF unless first person is on. LARECOMP_SSHD_BODY_LOG=<frame> logs every draw's vertex constant buffers and the world position of
// its first bones for two presents (research: how Link's draws look). LARECOMP_SSHD_FP_BODY=0 keeps the body in first person.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// What the renderer knows of a draw's vertex data (exec.c fills it): the enabled attributes with their stream, and the draw's indices.
typedef struct {
    int n;
    struct { uint8_t loc, fmt; uint32_t off, stride; uint64_t base, size; } a[16];  // fmt = NVN vertex format id; base / size = the stream's buffer (guest memory)
    bool indexed;
    uint32_t first, count;       // non-indexed: first vertex, vertex count; indexed: index count
    uint64_t iaddr;              // indexed: guest address of the indices
    uint32_t itype;              // 0 none, 1 u16, 2 u32 (NVN index type)
    int32_t base_vertex;
    bool small_view;             // the viewport is a part of the target (xr_maincopy.h: a mirror floor's pass)
} XrBodyDraw;

// Called by exec.c draw_ before a draw's pass is begun. slots: the vertex stage's {addr, size} pairs (18 of them: exec.c Range ubuf[0]);
// fs_hash: the draw's fragment-shader hash; rt_w / rt_h: its colour target; d: its vertex data.
// Returns true = do not draw this one (first person: it is part of Link's head / hair / hat).
bool xr_body_hide_draw(const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h, const XrBodyDraw *d);

// A draw of Link's that the co-op Zelda took away (zskin_draw): only remembered (his model memory and chest), never changed. Without it the player who is Zelda has no hands to
// put her sword into.
void xr_body_note_skipped(const uint64_t *slots, const XrBodyDraw *d, unsigned rt_w);
// Called by exec.c right after a draw (before the co-op pose capture): puts back a bone palette address the arm mask replaced for that draw.
void xr_body_after_draw(void);
// What the item in his hand (side 0 left, 1 right) is moved by: OURS x the GAME'S^-1, a view-space 3x4 (row major), including the turn that puts an item's own axis on the hand's
// aim ray. For anything that has to move with the drawn item (its effects). Draw thread. False: no item transform in this or the last two presents.
bool xr_body_item_delta(int side, float D[12]);
bool xr_body_net_in_hand(void);   // first person: the Bug Net was drawn in a controller's hand a moment ago
void xr_body_swap_slot(uint64_t *slot, uint64_t v);   // replace a constant buffer address for this draw only (put back by xr_body_after_draw)
// false: a copy of Link drawn somewhere else (a mirror floor): no hand / item / hiding rule may use or change it (xr_body.c)
bool xr_body_main_view_draw(const uint64_t *slots, const XrBodyDraw *d);
