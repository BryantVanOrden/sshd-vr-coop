// The pieces on Link's head (runtime/coop/coop_head.h).
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../../runtime/coop/coop_head.h"

static int fails;
#define CHECK(c) do { if (!(c)) printf("%s:%d: %s\n", __FILE__, __LINE__, #c), fails++; } while (0)

static void at(float m[12], float x, float y, float z) {
    for (int i = 0; i < 12; i++) m[i] = 0;
    m[0] = m[5] = m[10] = 1, m[3] = x, m[7] = y, m[11] = z;
}

int main(void) {
    static CoopHead h;
    float head[12], face[12], other[12];
    at(head, 100, 51, -6);
    at(face, 100, 51, -6);
    CHECK(!coop_head_has(&h, 1, 654, face, 10));                 // no hair seen yet
    coop_head_note(&h, head, 10);
    CHECK(coop_head_has(&h, 1, 654, face, 11));                  // drawn before this present's hair: the last one counts
    at(other, 100, 66, -6);
    CHECK(!coop_head_has(&h, 2, 654, other, 11));                // near, but not on it: somebody else's head, a thing held close
    CHECK(coop_head_has(&h, 1, 654, other, 11));                 // a piece known to be on it, the head having moved
    at(other, 100, 320, -6);
    CHECK(!coop_head_has(&h, 1, 654, other, 11));                // the same mesh far from him
    CHECK(!coop_head_has(&h, 1, 654, face, 10 + COOP_HEAD_AGE + 1));   // the hair is no longer drawn
    coop_head_note(&h, head, 500);
    at(other, 100, 66, -6);
    CHECK(!coop_head_has(&h, 1, 654, other, 500));               // forgotten after a long absence
    CHECK(coop_head_has(&h, 0, 654, face, 500));                 // unremembered pieces: only when on it
    CHECK(!coop_head_has(&h, 0, 654, other, 500));
    at(other, NAN, 51, -6);
    CHECK(!coop_head_has(&h, 3, 654, other, 500));
    for (int i = 0; i < COOP_HEAD_PIECES * 2; i++) coop_head_has(&h, 100 + i, 654, face, 500);   // a full table takes new ones
    CHECK(coop_head_has(&h, 100 + COOP_HEAD_PIECES * 2 - 1, 654, face, 500));
    CHECK(!coop_head_has(&h, 9, 4, face, 500));             // a quad at his head is an effect
    CHECK(coop_head_has(&h, 9, 12, face, 500));
    {   // a piece carried to the partner's head keeps its place on it
        float mine[12], theirs[12], off[12], piece[12], want[12], T[12], got[12];
        at(mine, 100, 150, -6);
        mine[0] = 0, mine[2] = 1, mine[8] = -1, mine[10] = 0;       // this head turned a quarter
        at(off, 3, 5, 1);
        coop_head_mul(mine, off, piece);                            // a bone of the face, somewhere on the head
        at(theirs, -40, 90, 12);
        theirs[5] = theirs[10] = 0, theirs[6] = -1, theirs[9] = 1;  // theirs tipped
        float root[12], stale[12];
        memcpy(root, mine, sizeof root);                            // the face's own first matrix: on the joint
        memcpy(stale, mine, sizeof stale);
        stale[3] -= 7, stale[11] += 4;                              // the hair drawn a present ago
        CHECK(coop_head_carry(theirs, stale, root, T));
        coop_head_mul(T, piece, got);
        coop_head_mul(theirs, off, want);
        for (int i = 0; i < 12; i++) CHECK(fabsf(got[i] - want[i]) < 1e-3f);
        memset(stale, 0, sizeof stale);
        CHECK(!coop_head_carry(theirs, stale, root, T));
    }
    printf(fails ? "%d checks FAILED\n" : "coop head: all checks passed\n", fails);
    return fails != 0;
}
