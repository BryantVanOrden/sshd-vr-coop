// Which pieces sit on Link's head? The game changes his face for close-ups in story scenes: other meshes (their vertex counts are in no table, coop_pose_link_kind), in
// another place of memory than his model. Untaken, they were drawn over the local Zelda's face and were missing on the partner. Like his usual face and
// hair, they hang on his head joint: their first matrix is at the same place as his hair's (a model with under COOP_HEAD_BONES matrices; the bigger palettes are
// rooted at his waist).
// The partner's copy of such a face is not on the wire (150 more bones that move: 5 poses a second in close-ups). Both players are in the same scene, so this
// player's own face is drawn for them, carried from this Link's head to the partner's (their hair, which is on the wire, says where that is).
// No game knowledge here (sshd/tests/test_coop_head.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>

#define COOP_HEAD_BONES 100     // his hair has 24 matrices, his usual face 44
#define COOP_HEAD_ROOTS 8       // the hair and face roots of the last presents (a piece may be drawn before the hair of its own present)
#define COOP_HEAD_PIECES 64     // pieces found on his head
#define COOP_HEAD_AGE 6         // presents a root stays good
#define COOP_HEAD_ON 3.0f       // units: a piece this close to a root is on his head
#define COOP_HEAD_STAY 40.0f    // a piece known to be on it may be this far (his head moved since the hair was last drawn)
#define COOP_HEAD_FORGET 90     // presents unseen: its memory may hold another mesh by then
#define COOP_HEAD_QUAD 8        // this many vertices or fewer: a flat effect at his head, not a piece of his face

typedef struct {
    float root[COOP_HEAD_ROOTS][3];
    float last[12];             // the newest root, whole (world)
    uint64_t root_at[COOP_HEAD_ROOTS];
    unsigned next;
    struct { uint64_t key, seen; } piece[COOP_HEAD_PIECES];
} CoopHead;

// A piece of his hair or face was drawn: the world matrix (3x4 rows) its first bone has.
static inline void coop_head_note(CoopHead *h, const float m[12], uint64_t now) {
    const unsigned i = h->next++ % COOP_HEAD_ROOTS;
    memcpy(h->last, m, sizeof h->last);
    h->root[i][0] = m[3], h->root[i][1] = m[7], h->root[i][2] = m[11], h->root_at[i] = now + 1;   // (0 = empty)
}
// Is the piece named `key` (where its mesh is and its size; 0: do not remember it) with this first matrix in the world on his head?
static inline bool coop_head_has(CoopHead *h, uint64_t key, uint32_t vertices, const float m[12], uint64_t now) {
    if (vertices <= COOP_HEAD_QUAD) return false;
    float best = 1e30f;
    for (int i = 0; i < COOP_HEAD_ROOTS; i++) {
        if (!h->root_at[i] || now + 1 > h->root_at[i] + COOP_HEAD_AGE) continue;
        const float x = m[3] - h->root[i][0], y = m[7] - h->root[i][1], z = m[11] - h->root[i][2], d = x * x + y * y + z * z;
        if (d < best) best = d;   // (never for NaN)
    }
    if (best > COOP_HEAD_STAY * COOP_HEAD_STAY) return false;
    int at = -1, old = 0;
    for (int i = 0; i < COOP_HEAD_PIECES; i++) {
        if (key && h->piece[i].key == key && now <= h->piece[i].seen + COOP_HEAD_FORGET) at = i;
        if (h->piece[i].seen < h->piece[old].seen) old = i;
    }
    if (at < 0) {
        if (best > COOP_HEAD_ON * COOP_HEAD_ON) return false;
        if (!key) return true;
        at = old, h->piece[at].key = key;
    }
    h->piece[at].seen = now;
    return true;
}
static inline uint64_t coop_head_key(uint64_t vbuf, uint32_t vertices) { return vbuf ^ (uint64_t)vertices << 44; }

// ---- carrying a piece from one head to another (3x4 rows)
static inline void coop_head_mul(const float a[12], const float b[12], float out[12]) {
    float r[12];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + (j == 3 ? a[i * 4 + 3] : 0);
    memcpy(out, r, sizeof r);
}
// The inverse of a bone's matrix (it may carry a scale). False: it has none.
static inline bool coop_head_inv(const float m[12], float out[12]) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], k = m[10];
    const float det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
    if (!(fabsf(det) > 1e-9f)) return false;
    const float i = 1 / det;
    float r[12] = {(e * k - f * h) * i, (c * h - b * k) * i, (b * f - c * e) * i, 0, (f * g - d * k) * i, (a * k - c * g) * i, (c * d - a * f) * i, 0,
                   (d * h - e * g) * i, (b * g - a * h) * i, (a * e - b * d) * i, 0};
    for (int q = 0; q < 3; q++) r[q * 4 + 3] = -(r[q * 4] * m[3] + r[q * 4 + 1] * m[7] + r[q * 4 + 2] * m[11]);
    memcpy(out, r, sizeof r);
    return true;
}
// What takes this player's head piece to the partner's head (all in one space, the draw's view space). theirs: their hair's first matrix; mine: this Link's hair's,
// which may be a present old (the face is drawn before the hair), so its place is taken from the piece's own first matrix `piece`, which sits on the same joint now.
static inline bool coop_head_carry(const float theirs[12], const float mine[12], const float piece[12], float out[12]) {
    float m[12], inv[12];
    memcpy(m, mine, sizeof m);
    m[3] = piece[3], m[7] = piece[7], m[11] = piece[11];
    if (!coop_head_inv(m, inv)) return false;
    coop_head_mul(theirs, inv, out);
    return true;
}
