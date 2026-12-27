// Ownership of a draw by one of the Zelda puppets (the NPC actors that coop_avatar.c spawns): zelda_skin.c may change (retarget or
// hide) a draw only when this says it is the puppet's. Nothing is told by nearness to the PARTNER: an NPC standing beside them
// (Pipit, or the real Zelda of the story, who uses the very same model) was taken for the partner's body and torn apart
//. The test is against OUR OWN actor: a body draw's Hip node (palette matrix 0, a world matrix once the view is
// removed) must stand on our actor's own transform (her world matrix, read on the game thread), about 97 above it; her face, hair
// and hands hang on a node of a body identified that way (their own root / first matrix IS that node's matrix).
// No game knowledge here (sshd/tests/test_zskin_own.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>

#define ZOWN_PUPPETS 2   // [0] the partner's Zelda, [1] the local player's
#define ZOWN_KEEP 8      // the actor's last matrices: the renderer may be some frames behind the game thread
#define ZOWN_NODES 32

#define ZOWN_HIP_FLAT 8.0f    // units (she is 153 high): how far her Hip may be from over her actor's origin (she stands and breathes); a neighbour is 30 and more away
#define ZOWN_HIP_LOW 70.0f    // and how high above it (about 97)
#define ZOWN_HIP_HIGH 125.0f
#define ZOWN_POS_NODE 1.5f    // a node as of this frame's or the last body draw
#define ZOWN_ROT 2.995f       // trace of R_a^T R_b; 3 = the same rotation
// Her face, hair and hands on a node (skinned pieces): her head turns to look at whoever stands below her, about 8 degrees past the body of the frame before
// (measured 0.7-1.1 units, trace 2.98), and she stood headless while standing still. The place tells it is hers (another character's head cannot be there); the turn is loose.
#define ZOWN_ATT_POS 3.0f
#define ZOWN_ATT_ROT 2.0f     // 60 degrees

typedef struct {
    float root[ZOWN_KEEP][12];   // 3x4 row-major, world
    int nroot, at;
    float lo[3], hi[3];          // the box of the kept roots' places: no displacement between two of them is wider (zown_moved's cheap reject)
    float node[ZOWN_NODES][12];
    int nnode;
    unsigned long long node_frame;
} ZownPuppet;

static inline bool zown_near(const float *a, const float *b, float pos_tol, float rot_min) {
    float dx = a[3] - b[3], dy = a[7] - b[7], dz = a[11] - b[11];
    if (!(dx * dx + dy * dy + dz * dz <= pos_tol * pos_tol)) return false;   // (also false for NaN)
    float tr = 0, na = 0, nb = 0;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) tr += a[r * 4 + c] * b[r * 4 + c], na += a[r * 4 + c] * a[r * 4 + c], nb += b[r * 4 + c] * b[r * 4 + c];
    return na > 0 && nb > 0 && tr * 3.0f / sqrtf(na * nb) >= rot_min;
}
static inline bool zown_same(const float *a, const float *b, float pos_tol) { return zown_near(a, b, pos_tol, ZOWN_ROT); }
// The game thread gave the actor's world matrix (the same one again is not stored twice, so a puppet at rest keeps its history).
static inline void zown_publish(ZownPuppet *p, const float m[12]) {
    if (p->nroot && !memcmp(p->root[(p->at + ZOWN_KEEP - 1) % ZOWN_KEEP], m, 48)) return;
    memcpy(p->root[p->at], m, 48);
    p->at = (p->at + 1) % ZOWN_KEEP;
    if (p->nroot < ZOWN_KEEP) p->nroot++;
    for (int k = 0; k < 3; k++) {
        p->lo[k] = p->hi[k] = p->root[0][k * 4 + 3];
        for (int i = 1; i < p->nroot; i++) {
            const float v = p->root[i][k * 4 + 3];
            if (v < p->lo[k]) p->lo[k] = v;
            if (v > p->hi[k]) p->hi[k] = v;
        }
    }
}
static inline void zown_gone(ZownPuppet *p) { memset(p, 0, sizeof *p); }
// Must she be made anew? The partner has bones (bones: the present they were last taken), stands where she should be on screen (wanted), and no body draw of hers has
// been taken for hers (seen; 0 = never) since she was made (made) for ZOWN_LOST_AFTER presents. NEVER seen counts too: on the Quest host she was made while the partner
// was still diving in high over Skyloft, her matrix stayed up there, and the partner was a Link in pink for good.
#define ZOWN_LOST_AFTER 120   // presents, about 2 s
static inline bool zown_lost(unsigned long long now, unsigned long long made, unsigned long long seen, unsigned long long wanted, unsigned long long bones) {
    if (seen < made) seen = made;
    return wanted && bones && now <= wanted + 5 && now <= bones + 5 && now > seen + ZOWN_LOST_AFTER;
}
// May she be made now, at the partner's height y (NaN: no height)? Not while they fall: made high over Skyloft in their first dive, the game never ran her execute, so
// her matrix stayed up there and she was never drawn (seen on a Quest host; made with the partner on the ground she works at once). At once when the height has
// rested for ZOWN_CALM_MS. Not for ever: on the Loftwing it never rests, so after ZOWN_SETTLE_MAX_MS of waiting she is made anyway; time spent falling is not counted
// (a 10 s limit ran out in the middle of the dive), and ZOWN_SETTLE_HARD_MS ends the wait whatever happens (zown_lost makes her anew if need be).
#define ZOWN_FALL_SPEED 500.0f   // units a second (the dive is 1000 and more; stairs and slopes are under 300)
#define ZOWN_CALM_MS 700
#define ZOWN_SETTLE_MAX_MS 10000
#define ZOWN_SETTLE_HARD_MS 25000
typedef struct {
    unsigned long long first, last, at, fast, waited;   // ms: waiting since / last asked / last height taken / last not at rest / waited while not falling
    float y;
    int falling;
} ZownSettle;
static inline bool zown_settled(ZownSettle *s, unsigned long long ms, float y) {
    if (!s->last || ms > s->last + 1000) { s->first = s->at = s->fast = s->last = ms; s->waited = 0; s->y = y; s->falling = 0; }   // (a new wait)
    if (!s->falling) s->waited += ms - s->last;
    s->last = ms;
    if (!isfinite(y)) s->fast = ms, s->falling = 0;
    if (ms >= s->at + 250) {
        const float limit = ZOWN_FALL_SPEED * (float)(ms - s->at) / 1000.0f, d = y - s->y;
        if (isfinite(d)) {
            s->falling = d < -limit;
            if (fabsf(d) > limit) s->fast = ms;
        }
        s->at = ms, s->y = y;
    }
    return ms >= s->fast + ZOWN_CALM_MS || s->waited >= ZOWN_SETTLE_MAX_MS || ms >= s->first + ZOWN_SETTLE_HARD_MS;
}
// Does an actor run and draw every frame, wherever the camera looks? The game leaves out an actor that is out of view (dAcObjBase preDraw main+0xb114e0, preExecute
// main+0xb11124 / 0xec620c) only when its properties (+0x15c) ask for it: bit 1 = not drawn when culled, bits 0 + 1 = not when far, bits 0 + 28 = not run when culled or
// while an event holds the world still. She is a source of draws for a body that stands somewhere else, so her own place says nothing: without these bits she is always there.
// Without this her draws stop whenever HER place is out of view, and the partner is a Link in pink.
#define ZOWN_PROP_CULL 0x10000003u
static inline unsigned zown_always(unsigned props) { return props & ~ZOWN_PROP_CULL; }
// What the partner is drawn as while her figure is missing. She is to be seen as Zelda or, for a moment, not at all: never as Link for a second here and there.
// Only a figure that does not come for ZOWN_GAP_MAX presents gives way to the recoloured Link, so that nobody stays invisible.
#define ZOWN_GAP_MAX 300ull       // about 5 s
#define ZOWN_DRAWN_FOR 30ull      // drawn this lately: she is there
typedef struct { unsigned long long since, last; } ZownGap;   // since: the gap began; last: the partner was last asked about
enum { ZOWN_FIG_HER, ZOWN_FIG_NOBODY, ZOWN_FIG_LINK };
static inline int zown_figure(ZownGap *g, unsigned long long now, unsigned long long drawn, int away) {   // drawn: her last present (0 = never); away: taken away on purpose (a scene with the real Zelda)
    const int fresh = !g->last || now > g->last + 120;   // (the partner was gone: a new count)
    g->last = now;
    if (drawn && now <= drawn + ZOWN_DRAWN_FOR) { g->since = 0; return ZOWN_FIG_HER; }
    if (away) { g->since = 0; return ZOWN_FIG_NOBODY; }
    if (!g->since || fresh) g->since = now;
    return now < g->since + ZOWN_GAP_MAX ? ZOWN_FIG_NOBODY : ZOWN_FIG_LINK;
}
// Which puppet's body has its Hip at this world matrix? -1: none of ours.
static inline int zown_body(const ZownPuppet *p, const float hip[12]) {
    for (int w = 0; w < ZOWN_PUPPETS; w++)
        for (int i = 0; i < p[w].nroot; i++) {
            float dx = hip[3] - p[w].root[i][3], dy = hip[7] - p[w].root[i][7], dz = hip[11] - p[w].root[i][11];
            if (dx * dx + dz * dz <= ZOWN_HIP_FLAT * ZOWN_HIP_FLAT && dy >= ZOWN_HIP_LOW && dy <= ZOWN_HIP_HIGH) return w;   // (false for NaN)
        }
    return -1;
}
// The nodes (world matrices) of a puppet's body, taken from a draw that zown_body() proved to be its own.
static inline void zown_nodes(ZownPuppet *p, const float *m, int n, unsigned long long frame) {
    p->nnode = n > ZOWN_NODES ? ZOWN_NODES : n;
    memcpy(p->node, m, (size_t)p->nnode * 48);
    p->node_frame = frame;
}
// Can a piece at this place (the translation of its world matrix) hang on this puppet at all? Every node is within a body's size of one of her kept places, so a piece
// further than that from the box of them is not hers. Asked first, once for a rigid draw: nearly every rigid draw of a scene is somewhere else entirely.
#define ZOWN_REACH 250.0f   // (she is 153 high and stands on her place)
static inline bool zown_reach(const ZownPuppet *p, const float m[12]) {
    if (!p->nroot) return false;
    for (int k = 0; k < 3; k++) {
        const float v = m[k * 4 + 3];
        if (!(v >= p->lo[k] - ZOWN_REACH && v <= p->hi[k] + ZOWN_REACH)) return false;   // (false for NaN)
    }
    return true;
}
// The same node, allowing for our actor having moved since it was taken: her face, hair and hands are drawn BEFORE her body, so they are held against the body of the
// frame before, and her actor follows the player or partner (one step is more than ZOWN_POS_NODE: she walked without a head). Allowed: exactly a displacement
// our own actor made between two of its kept matrices, nothing wider.
// Asked for every rigid draw of the scene against every node, so the PLACE is tried first and the turn only for a place that fits: trying the turn under each of the 64
// displacements cost 43 ms a frame by the lake (14 fps).
static inline bool zown_moved(const ZownPuppet *p, const float node[12], const float m[12], float pos_tol, float rot_min) {
    const float d[3] = {m[3] - node[3], m[7] - node[7], m[11] - node[11]}, tol2 = pos_tol * pos_tol;
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= tol2) return zown_near(node, m, pos_tol, rot_min);
    for (int k = 0; k < 3; k++)
        if (!(fabsf(d[k]) <= p->hi[k] - p->lo[k] + pos_tol)) return false;   // (she has not moved that far: nearly every draw of the scene ends here; NaN too)
    for (int i = 0; i < p->nroot; i++)
        for (int j = 0; j < p->nroot; j++) {
            const float x = d[0] - (p->root[i][3] - p->root[j][3]), y = d[1] - (p->root[i][7] - p->root[j][7]), z = d[2] - (p->root[i][11] - p->root[j][11]);
            if (!(x * x + y * y + z * z <= tol2)) continue;
            float n[12];
            memcpy(n, node, sizeof n);
            n[3] = m[3], n[7] = m[7], n[11] = m[11];
            return zown_near(n, m, pos_tol, rot_min);   // (the turn is the same under every displacement)
        }
    return false;
}
// Is this palette the player's Link body, read as world matrices? Told by the distances between three of its bones (backbone2, head, waist), which no pose changes,
// and the waist near the player. NOT by how high they are: swimming, diving or lying down he is level, and she was then drawn as Link.
// b: the three bone matrices in the world; rest: the same three at rest; lp: the player's position.
static inline float zown_dist(const float *a, const float *b) {
    float dx = a[3] - b[3], dy = a[7] - b[7], dz = a[11] - b[11];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
static inline bool zown_link_fit(const float bb[12], const float head[12], const float waist[12], const float *rbb, const float *rhead, const float *rwaist, const float lp[3]) {
    const float a = zown_dist(bb, waist), ra = zown_dist(rbb, rwaist), b = zown_dist(head, bb), rb = zown_dist(rhead, rbb), c = zown_dist(head, waist);
    const float dx = waist[3] - lp[0], dy = waist[7] - lp[1], dz = waist[11] - lp[2];
    return fabsf(a - ra) <= 0.4f * ra && fabsf(b - rb) <= 0.4f * rb && c >= 0.5f * (ra + rb) && c <= 1.3f * (ra + rb)   // (all false for NaN)
        && dx * dx + dz * dz < 90.0f * 90.0f && fabsf(dy) < 200.0f;
}
// Is a skinned piece the player's own Link's, by the place of its palette's matrix 0 (a bone's world matrix)? NOT by the median of the matrices its vertices use: those are
// blends (skin matrices), their translations are no places and swing with the pose, so his sleeves stayed drawn over her arms (stretching, diving).
// up: how high over him her puppet stands.
static inline bool zown_self_piece(const float pal0[12], const float lp[3], float up) {
    const float dx = pal0[3] - lp[0], dy = pal0[7] - lp[1], dz = pal0[11] - lp[2];
    return dx * dx + dz * dz < 90.0f * 90.0f && dy > -100.0f && dy < up - 50.0f;   // (false for NaN)
}
// A rigid hand (its matrix sits at the wrist) is the player's own Link's when it is a forearm from one of his elbows (forearm 26.5; the slack is for the bones being a
// frame old). NOT by the distance from where he stands: with the arms spread the wrist is 73 from his middle (shoulder 17.7 + arm 55.5), more when he lies level in the
// water, so his glove stayed over her hand.
static inline bool zown_self_hand(const float wp[3], const float elbow_l[12], const float elbow_r[12]) {
    for (int s = 0; s < 2; s++) {
        const float *e = s ? elbow_r : elbow_l;
        const float dx = wp[0] - e[3], dy = wp[1] - e[7], dz = wp[2] - e[11];
        if (dx * dx + dy * dy + dz * dz < 40.0f * 40.0f) return true;   // (false for NaN)
    }
    return false;
}
// His other rigid pieces (pouches, buckle, eyes) sit on a bone of his (measured 0-7 units). NOT by where he stands either: swimming, his waist is 40 under his place, and
// his pouch stayed drawn under her as a dark box. W: his n bones in the world.
static inline bool zown_self_worn(const float wp[3], const float (*W)[12], int n) {
    for (int i = 0; i < n; i++) {
        const float dx = wp[0] - W[i][3], dy = wp[1] - W[i][7], dz = wp[2] - W[i][11];
        if (dx * dx + dy * dy + dz * dz < 16.0f * 16.0f) return true;   // (false for NaN)
    }
    return false;
}
// Which puppet's node does a piece hang on (its root or model matrix in world space)? -1: none.
static inline int zown_attached(const ZownPuppet *p, const float m[12], unsigned long long frame) {
    for (int w = 0; w < ZOWN_PUPPETS; w++) {
        if (!p[w].nnode || frame > p[w].node_frame + 2) continue;
        for (int i = 0; i < p[w].nnode; i++)
            if (zown_moved(&p[w], p[w].node[i], m, ZOWN_ATT_POS, ZOWN_ATT_ROT)) return w;
    }
    return -1;
}
// A SKINNED draw's owner: by its palette's matrix 0 alone, NEVER by its buffer 0 matrix. Buffer 0 of a skinned draw may still hold the previous model's matrix: the story's
// Zelda's hair was claimed that way right after a draw of the puppet, and she stood there without hair and eyes. *body: a body piece standing on our own actor;
// only such a piece may give zown_nodes() (one claimed by a node must not: a wrong claim would then feed itself).
static inline int zown_skinned(const ZownPuppet *p, const float pal0[12], int nbones, unsigned long long frame, bool *body) {
    int who = nbones >= 8 && nbones != 9 ? zown_body(p, pal0) : -1;
    *body = who >= 0;
    return who >= 0 ? who : zown_attached(p, pal0, frame);
}
// The shadow pass has no world (and no camera) to place a palette in. Its draw is ours only if its pose (every matrix relative to matrix 0) is the one our puppet had in
// the main pass: she stands still in her own idle pose (quieted), the story's Zelda, the same model, does not stand exactly like that. Before, the story's Zelda's shadow
// was bent by the partner's pose. a, b: n relative 3x4 matrices.
static inline bool zown_same_pose(const float *a, const float *b, int n) {
    for (int i = 0; i < n * 12; i++)
        if (!(fabsf(a[i] - b[i]) <= (i % 4 == 3 ? 0.5f : 0.01f))) return false;   // (false for NaN)
    return n > 0;
}
