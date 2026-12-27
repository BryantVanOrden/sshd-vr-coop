// Which rigid pieces loaded apart from Link's body are HIS (runtime/nvn/vulkan/exec_pose.inc). Only his are sent to the partner, and only the draws of his can be drawn again
// as the partner's: a sword of mine that is not taken for mine is missing twice (the partner never sees it on me, and I never see theirs, which is drawn with my draw).
// The sword is known by the sizes of its models. Anything else fixed to one bone near him is his if it goes where he goes: once he has walked LINK_CARRY_WALK with it, it must
// have kept about the same place relative to him (scenery he passes falls behind by as far as he went). The rest of what is loaded beside a piece that is his is his too.
// No game types: unit tested in sshd/tests/test_coop_carried.c. Render thread only.
#ifndef COOP_CARRIED_H
#define COOP_CARRIED_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define LINK_CARRY_WALK 200.0f
#define LINK_CARRY_SLIP 0.5f  // of how far he walked: the most it may have moved relative to him
#define LINK_CARRY_GROUP 0x40000ull
#define LINK_SWORD_SIDE 150.0f  // a sword of his, in the hand or on the back, is no further than this beside his feet, and no higher above them than
#define LINK_SWORD_UP 300.0f

// A hilt, sheath or large blade part of one of his swords (the counts of runtime/xr/xr_body.c's tables; 168 = the Goddess Sword's thin blade part is told by lying beside them).
static inline bool coop_sword_model(uint32_t vertices) {
    static const uint32_t n[] = {102, 630, 882, 1056, 1140, 1278, 972, 408, 1128, 1458, 1932};
    for (unsigned i = 0; i < sizeof n / sizeof *n; i++) if (n[i] == vertices) return true;
    return false;
}

enum { COOP_CARRIED_N = 64 };
// Kept however long it is out of sight (menus hide him): named by its vertices' place and count. The least recently seen goes when it is full.
typedef struct {
    struct { uint64_t vb, seen; uint32_t vertices; float start_me[3], start_off[3]; int8_t state; } tab[COOP_CARRIED_N];  // state: 0 deciding, 1 his, -1 not
} CoopCarried;
typedef struct { const char *why; float walked, slipped; } CoopCarriedSaid;   // for the trace: set only when a verdict was reached in this call

// off: the piece's place in the world from his feet; me: his feet.
static inline bool coop_carried(CoopCarried *c, uint64_t frame, uint32_t vertices, uint64_t vb, const float off[3], const float me[3], CoopCarriedSaid *said) {
    int at = -1, oldest = 0;
    for (int i = 0; i < COOP_CARRIED_N; i++) {
        if (c->tab[i].vb == vb && c->tab[i].vertices == vertices) at = i;
        if (c->tab[i].seen < c->tab[oldest].seen) oldest = i;
    }
    if (at < 0) {
        at = oldest;
        c->tab[at].vb = vb, c->tab[at].vertices = vertices, c->tab[at].state = 0;
        memcpy(c->tab[at].start_me, me, sizeof c->tab[at].start_me), memcpy(c->tab[at].start_off, off, sizeof c->tab[at].start_off);
    }
    c->tab[at].seen = frame;
    if (c->tab[at].state > 0) return true;
    // His sword: at once, walked or not. When every sword but the practice sword had to be walked 200 units first, a player who had not (or whose verdict fell
    // while a stage load or a warp moved him, and stayed "not his" for good) sent no sword and drew none of the partner's.
    if (coop_sword_model(vertices) && off[0] * off[0] + off[2] * off[2] < LINK_SWORD_SIDE * LINK_SWORD_SIDE && off[1] > -LINK_SWORD_SIDE && off[1] < LINK_SWORD_UP) {
        c->tab[at].state = 1;
        if (said) said->why = "a sword's model";
        return true;
    }
    // beside something he carries (a sword's thin blade beside its hilt): this overrules an earlier "not his"
    for (int i = 0; i < COOP_CARRIED_N; i++)
        if (c->tab[i].vb && c->tab[i].state == 1 && (vb > c->tab[i].vb ? vb - c->tab[i].vb : c->tab[i].vb - vb) < LINK_CARRY_GROUP) {
            c->tab[at].state = 1;
            if (said) said->why = "beside something he carries";
            return true;
        }
    if (c->tab[at].state) return false;
    float walked = 0, slipped = 0;
    for (int k = 0; k < 3; k++) {
        walked += (me[k] - c->tab[at].start_me[k]) * (me[k] - c->tab[at].start_me[k]);
        slipped += (off[k] - c->tab[at].start_off[k]) * (off[k] - c->tab[at].start_off[k]);
    }
    walked = sqrtf(walked), slipped = sqrtf(slipped);
    if (walked < LINK_CARRY_WALK) return false;
    c->tab[at].state = slipped < walked * LINK_CARRY_SLIP ? 1 : -1;
    if (said) said->why = c->tab[at].state > 0 ? "his" : "not his", said->walked = walked, said->slipped = slipped;
    return c->tab[at].state > 0;
}
#endif
