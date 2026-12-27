// The ownership rule of the Zelda skin (runtime/coop/zskin_own.h): only the puppet's own draws are ever changed.
#include <stdio.h>
#include "../../runtime/coop/zskin_own.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static void mtx(float m[12], float x, float y, float z, float yaw) {
    float c = cosf(yaw), s = sinf(yaw);
    float o[12] = {c, 0, s, x, 0, 1, 0, y, -s, 0, c, z};
    memcpy(m, o, sizeof o);
}

static float rnd(unsigned *r, float a) { *r = *r * 1103515245u + 12345u; return (float)((*r >> 16) % 2001) / 1000.0f * a - a; }

int main(void) {
    static ZownPuppet p[ZOWN_PUPPETS];
    float a[12], b[12], head[12], nodes[2][12];
    mtx(a, 830.8f, 1.5f, 142.4f, 0);
    mtx(b, 830.8f, 98.5f, 142.4f, 0);
    CHECK(zown_body(p, b) < 0);   // no puppet: nothing is ours
    zown_publish(&p[0], a);       // our actor's transform (at her feet)
    CHECK(zown_body(p, b) == 0);
    mtx(b, 834.0f, 92.0f, 139.0f, 2.0f);   // her Hip in her idle animation
    CHECK(zown_body(p, b) == 0);
    mtx(b, 870.8f, 98.5f, 142.4f, 0);   // Pipit, right beside her
    CHECK(zown_body(p, b) < 0);
    mtx(b, 860.8f, 98.5f, 142.4f, 0);   // the story's Zelda, shoulder to shoulder
    CHECK(zown_body(p, b) < 0);
    mtx(b, 830.8f, 1.5f, 142.4f, 0);    // something lying at her feet
    CHECK(zown_body(p, b) < 0);
    mtx(b, 830.8f, 260.0f, 142.4f, 0);  // something over her head
    CHECK(zown_body(p, b) < 0);
    b[3] = NAN;
    CHECK(zown_body(p, b) < 0);
    // the renderer is behind the game: the last transforms count; standing still keeps them
    for (int i = 1; i <= 5; i++) { mtx(b, 830.8f + 20.0f * i, 1.5f, 142.4f, 0); zown_publish(&p[0], b); zown_publish(&p[0], b); }
    mtx(head, 830.8f, 98.5f, 142.4f, 0);
    CHECK(zown_body(p, head) == 0);
    for (int i = 6; i <= 20; i++) { mtx(b, 830.8f + 20.0f * i, 1.5f, 142.4f, 0); zown_publish(&p[0], b); }
    CHECK(zown_body(p, head) < 0);
    // the second puppet (the local player's)
    mtx(b, 0, 261.5f, 0, 0);
    zown_publish(&p[1], b);
    mtx(b, 0, 358.5f, 0, 0);
    CHECK(zown_body(p, b) == 1);
    // face / hair / hands: on a node of an identified body, and only while that body is drawn
    mtx(nodes[0], 100, 90, 0, 0.3f), mtx(nodes[1], 100, 150, 0, 0.7f);
    memcpy(head, nodes[1], sizeof head);
    CHECK(zown_attached(p, head, 100) < 0);   // no body identified yet
    zown_nodes(&p[0], nodes[0], 2, 100);
    CHECK(zown_attached(p, head, 100) == 0);
    CHECK(zown_attached(p, head, 102) == 0);
    CHECK(zown_attached(p, head, 103) < 0);
    mtx(b, 100, 150, 30, 0.7f);   // another character's head, 30 units away
    CHECK(zown_attached(p, b, 100) < 0);
    mtx(b, 100, 150, 0, 2.0f);
    CHECK(zown_attached(p, b, 100) < 0);
    // the story's Zelda, the same model, 70 units away: her hair's palette is on no node of ours (whatever her buffer 0 holds); a piece claimed by a node gives none
    bool body;
    mtx(b, 30, 150, 0, 0.7f);
    CHECK(zown_skinned(p, b, 26, 100, &body) < 0 && !body);
    CHECK(zown_skinned(p, nodes[1], 26, 100, &body) == 0 && !body);
    mtx(b, 830.8f + 400.0f, 98.5f, 142.4f, 0);
    CHECK(zown_skinned(p, b, 176, 100, &body) == 0 && body);
    {   // the shadow pass: ours only in our puppet's own pose
        float mine[2][12], other[2][12];
        mtx(mine[0], 0, 0, 0, 0), mtx(mine[1], 0, 55, 0, 0.2f);
        memcpy(other, mine, sizeof mine);
        CHECK(zown_same_pose(mine[0], other[0], 2));
        other[1][7] += 2.0f;   // she breathes
        CHECK(!zown_same_pose(mine[0], other[0], 2));
        mtx(other[1], 0, 55, 0, 0.3f);
        CHECK(!zown_same_pose(mine[0], other[0], 2));
        other[1][3] = NAN;
        CHECK(!zown_same_pose(mine[0], other[0], 2));
        CHECK(!zown_same_pose(mine[0], mine[0], 0));
    }
    zown_gone(&p[0]);
    CHECK(zown_attached(p, head, 100) < 0);
    mtx(b, 830.8f + 400.0f, 98.5f, 142.4f, 0);
    CHECK(zown_body(p, b) < 0);
    {   // she walks: her actor is 9 units on every frame, her head is drawn before her body and is held against the last frame's node
        ZownPuppet q[ZOWN_PUPPETS] = {0};
        float r[12], n[1][12], m[12];
        mtx(r, 0, 0, 0, 0); zown_publish(&q[1], r);
        mtx(n[0], 2, 150, 1, 0.3f); zown_nodes(&q[1], n[0], 1, 200);
        mtx(r, 9, 0, 0, 0); zown_publish(&q[1], r);
        mtx(m, 11, 150, 1, 0.3f);
        CHECK(zown_skinned(q, m, 26, 201, &body) == 1 && !body);
        mtx(m, 11, -110, 1, 0.3f);   // the story's Zelda standing under it, 260 lower
        CHECK(zown_skinned(q, m, 26, 201, &body) < 0);
        mtx(m, 41, 150, 1, 0.3f);    // further than our actor ever moved
        CHECK(zown_skinned(q, m, 26, 201, &body) < 0);
        mtx(m, 12, 150.5f, 1, 0.44f);   // her head turned 8 degrees since the body was drawn (as measured)
        CHECK(zown_skinned(q, m, 26, 201, &body) == 1);
        mtx(m, 11, 150, 1, 2.0f);    // turned right round: not hers
        CHECK(zown_skinned(q, m, 26, 201, &body) < 0);
    }
    {   // the player's Link body palette: upright, level (swimming) and lying down all fit; a skin-matrix reading or another model does not
        float rb[12], rh[12], rw_[12], bb[12], hd[12], ws[12], lp[3] = {100, 10, 100};
        mtx(rb, 0, 124, 0, 0), mtx(rh, 0, 151.3f, 1.6f, 0), mtx(rw_, 0, 103, 0, 0);
        mtx(bb, 100, 134, 100, 0), mtx(hd, 100, 161, 102, 0), mtx(ws, 100, 113, 100, 0);
        CHECK(zown_link_fit(bb, hd, ws, rb, rh, rw_, lp));
        mtx(bb, 100, 38, 121, 1.5f), mtx(hd, 100, 40, 148, 1.5f), mtx(ws, 100, 38, 100, 1.5f);   // level in the water
        CHECK(zown_link_fit(bb, hd, ws, rb, rh, rw_, lp));
        mtx(bb, 100, 10, 100, 0), mtx(hd, 100, 10, 100, 0), mtx(ws, 100, 10, 100, 0);   // skin matrices read as world
        CHECK(!zown_link_fit(bb, hd, ws, rb, rh, rw_, lp));
        mtx(bb, 400, 134, 100, 0), mtx(hd, 400, 161, 102, 0), mtx(ws, 400, 113, 100, 0);   // another Link, 300 away
        CHECK(!zown_link_fit(bb, hd, ws, rb, rh, rw_, lp));
        ws[3] = NAN;
        CHECK(!zown_link_fit(bb, hd, ws, rb, rh, rw_, lp));
    }
    {   // the player's own Link pieces: by matrix 0, standing, diving; not her puppet 260 up, not another 300 away
        float m[12], lp[3] = {100, 10, 100};
        mtx(m, 102, 131, 98, 0);    CHECK(zown_self_piece(m, lp, 260));
        mtx(m, 140, -20, 100, 1.5f); CHECK(zown_self_piece(m, lp, 260));
        mtx(m, 100, 367, 100, 0);   CHECK(!zown_self_piece(m, lp, 260));
        mtx(m, 400, 131, 100, 0);   CHECK(!zown_self_piece(m, lp, 260));
        m[7] = NAN;                 CHECK(!zown_self_piece(m, lp, 260));
    }
    {   // his rigid hands: a forearm from an elbow, however far the arms are spread; not somebody's hand an arm's length further
        float el[12], er[12];
        mtx(el, -47, 40, 0, 0), mtx(er, 47, 40, 0, 0);
        float wr[3] = {73.5f, 40, 0}, wl[3] = {-73.5f, 40, 0}, other[3] = {110, 40, 0}, nan_[3] = {NAN, 40, 0};
        CHECK(zown_self_hand(wr, el, er) && zown_self_hand(wl, el, er));
        CHECK(!zown_self_hand(other, el, er));
        CHECK(!zown_self_hand(nan_, el, er));
    }
    {   // zown_moved tries the place first: it must say what trying every displacement in full said
        ZownPuppet p;
        memset(&p, 0, sizeof p);
        unsigned r = 12345;
#define RND(a) rnd(&r, (a))
        int differ = 0, yes = 0;
        for (int t = 0; t < 20000; t++) {
            float m[12], node[12];
            if (t % 50 == 0) { zown_gone(&p); for (int i = 0; i < 1 + t / 50 % 10; i++) { mtx(m, RND(20), RND(3), RND(20), 0); zown_publish(&p, m); } }
            const int a = (int)(fabsf(RND(1)) * 100) % (p.nroot), b = (int)(fabsf(RND(1)) * 100) % (p.nroot);
            mtx(node, RND(50), RND(50), RND(50), 0);
            mtx(m, node[3] + p.root[a][3] - p.root[b][3] + RND(2.5f), node[7] + p.root[a][7] - p.root[b][7] + RND(2.5f), node[11] + p.root[a][11] - p.root[b][11] + RND(2.5f), RND(0.1f));
            bool full = zown_near(node, m, 1.5f, ZOWN_ROT);
            for (int i = 0; i < p.nroot && !full; i++)
                for (int j = 0; j < p.nroot && !full; j++) {
                    float n[12];
                    memcpy(n, node, sizeof n);
                    for (int k = 3; k < 12; k += 4) n[k] += p.root[i][k] - p.root[j][k];
                    full = zown_near(n, m, 1.5f, ZOWN_ROT);
                }
            const bool got = zown_moved(&p, node, m, 1.5f, ZOWN_ROT);
            differ += got != full, yes += got;
        }
#undef RND
        CHECK(differ == 0);
        if (!(yes > 1000 && yes < 19000)) printf("yes %d\n", yes);
        CHECK(yes > 1000 && yes < 19000);   // (both answers were really asked for)
    }
    {   // the reach asked before anything else refuses nothing that a node could claim
        ZownPuppet p;
        float m[12], n[12];
        memset(&p, 0, sizeof p);
        mtx(m, 0, 0, 0, 0);
        CHECK(!zown_reach(&p, m));   // (no puppet)
        mtx(m, 1000, 260, -500, 0), zown_publish(&p, m);
        mtx(m, 1040, 260, -500, 0), zown_publish(&p, m);
        mtx(n, 1000, 430, -500, 0);
        CHECK(zown_reach(&p, n));   // (over her head)
        mtx(n, 880, 300, -420, 0);
        CHECK(zown_reach(&p, n));   // (an arm's length aside)
        mtx(n, 1600, 260, -500, 0);
        CHECK(!zown_reach(&p, n));
        mtx(n, 1000, 260 - 300, -500, 0);
        CHECK(!zown_reach(&p, n));
        mtx(n, NAN, 260, -500, 0);
        CHECK(!zown_reach(&p, n));
    }
    {   // his pouches, buckle and eyes: on a bone of his, wherever that bone is (swimming it is far under his place)
        float W[3][12];
        mtx(W[0], 0, -40, 0, 0), mtx(W[1], 0, 20, 0, 0), mtx(W[2], 30, 0, 0, 0);
        float on[3] = {3, -40, 2}, off[3] = {0, -75, 0}, nan_[3] = {NAN, -40, 0};
        CHECK(zown_self_worn(on, (const float (*)[12])W, 3));
        CHECK(!zown_self_worn(off, (const float (*)[12])W, 3));
        CHECK(!zown_self_worn(nan_, (const float (*)[12])W, 3));
    }
    // not made while the partner falls; made once they stand, and at the latest after ten seconds
    {
        ZownSettle s = {0};
        float y = 3270;
        unsigned long long t = 1000;
        for (; t < 3000; t += 16, y -= 20) CHECK(!zown_settled(&s, t, y));   // the dive, 1250 a second
        unsigned long long landed = t;
        while (!zown_settled(&s, t, 371) && t < landed + 2000) t += 16;
        CHECK(t >= landed + 600 && t <= landed + 1200);
        ZownSettle w = {0};
        for (t = 1000, y = 0; t < 2000; t += 16, y += 3) zown_settled(&w, t, y);
        CHECK(zown_settled(&w, t, y));   // up a slope: not falling
        // a long fall: the wait before it and the fall together pass ten seconds, and she is still not made
        ZownSettle f = {0};
        for (t = 1000, y = 0; t < 7000; t += 16) f.y = y, zown_settled(&f, t, y += t % 512 < 256 ? 12 : -12);   // standing about before the dive
        for (y = 30000; t < 22000; t += 16, y -= 20) if (t > 7600) CHECK(!zown_settled(&f, t, y)); else zown_settled(&f, t, y);
        for (landed = t; !zown_settled(&f, t, y) && t < landed + 2000;) t += 16;
        CHECK(t >= landed + 600 && t <= landed + 1200);
        // a fall without end: the hard limit
        ZownSettle e = {0};
        for (t = 1000, y = 90000; t < 25900; t += 16, y -= 20) if (t > 2000) CHECK(!zown_settled(&e, t, y)); else zown_settled(&e, t, y);
        for (; t < 26100; t += 16, y -= 20) zown_settled(&e, t, y);
        CHECK(zown_settled(&e, t, y - 20));
        // the Loftwing, up and down for good: made after ten seconds of not falling, before the hard limit
        ZownSettle l = {0};
        for (t = 1000, y = 9000; t < 40000 && !zown_settled(&l, t, y); t += 16) y += (t / 2000) % 2 ? -15 : 15;
        CHECK(t > 11000 && t <= 26000);
        // a partner who never sends a height: not taken for resting, made at ten seconds
        ZownSettle n = {0};
        for (t = 1000; t < 40000 && !zown_settled(&n, t, NAN); t += 16) {}
        CHECK(t >= 11000 && t <= 11100);
    }
    // made anew: also when she was never seen, but only with the partner on screen with bones, and not before 2 s
    CHECK(zown_lost(1200, 1000, 0, 1199, 1199));     // never seen: the Quest host's case
    CHECK(!zown_lost(1100, 1000, 0, 1099, 1099));    // not yet 2 s
    CHECK(!zown_lost(1200, 1000, 1150, 1199, 1199)); // her draws are taken
    CHECK(zown_lost(1400, 1000, 1150, 1399, 1399));  // they stopped
    CHECK(!zown_lost(1200, 1000, 0, 0, 1199));       // partner not on screen
    CHECK(!zown_lost(1200, 1000, 0, 1100, 1199));    // no longer on screen
    CHECK(!zown_lost(1200, 1000, 0, 1199, 0));       // no bones
    // never culled, never paused; every other property stays
    CHECK(zown_always(0xffffffffu) == 0xeffffffcu && zown_always(0x10000003u) == 0 && zown_always(0x104u) == 0x104u);
    {   // what the partner is drawn as: Zelda, or nobody for a moment; Link in pink only when she does not come
        ZownGap g = {0};
        unsigned long long f = 1000, k;
        CHECK(zown_figure(&g, f, 0, 0) == ZOWN_FIG_NOBODY);                        // just met: not Link for a second
        for (k = f; k < f + 290; k++) CHECK(zown_figure(&g, k, 0, 0) == ZOWN_FIG_NOBODY);
        for (; k < f + 299; k++) zown_figure(&g, k, 0, 0);
        CHECK(zown_figure(&g, f + 300, 0, 0) == ZOWN_FIG_LINK);                    // she does not come: somebody must be seen
        CHECK(zown_figure(&g, f + 301, f + 301, 0) == ZOWN_FIG_HER);
        for (k = f + 302; k <= f + 331; k++) CHECK(zown_figure(&g, k, f + 301, 0) == ZOWN_FIG_HER);
        CHECK(zown_figure(&g, f + 332, f + 301, 0) == ZOWN_FIG_NOBODY);            // a gap: a new count from here
        for (k = f + 333; k < f + 631; k++) CHECK(zown_figure(&g, k, f + 301, 0) == ZOWN_FIG_NOBODY);
        for (; k < f + 9000; k++) CHECK(zown_figure(&g, k, f + 301, 1) == ZOWN_FIG_NOBODY);   // a long scene with the real Zelda
        CHECK(zown_figure(&g, k, f + 301, 0) == ZOWN_FIG_NOBODY);                  // and the count begins after it
        CHECK(zown_figure(&g, k + 5000, f + 301, 0) == ZOWN_FIG_NOBODY);           // the partner was elsewhere for a while
    }
    printf(fails ? "%d checks FAILED\n" : "zskin ownership: all checks passed\n", fails);
    return fails != 0;
}
