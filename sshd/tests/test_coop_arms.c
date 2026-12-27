// The arm solve, the vertex weights, the pose edit and its trip over the wire (runtime/coop/coop_arms.c, coop_pose.c). Pure: no game.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/coop/coop_arms.h"
#include "../../runtime/coop/coop_pose.h"

uint64_t coop_pose_test_now_ms;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static float dist3(const float a[3], const float b[3]) { return sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])); }
static void origin(const float m[12], float p[3]) { p[0] = m[3], p[1] = m[7], p[2] = m[11]; }
static bool rigid_ok(const float m[12]) {
    for (int i = 0; i < 12; i++) if (!isfinite(m[i])) return false;
    for (int r = 0; r < 3; r++) if (fabsf(m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2] - 1) > 0.02f) return false;
    const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
    return det > 0.9f;
}

static void test_solve(void) {
    for (int side = 0; side < 2; side++) {
        const float sg = side ? -1.0f : 1.0f, S[3] = {sg * 17.7f, 138.8f, 0};
        // reachable, out of reach, at the shoulder itself, NaN
        CoopArmSolve so;
        float T[3] = {sg * 30, 140, 25}, thumb[3] = {0, 1, 0}, p[3];
        CHECK(coop_arms_solve(side, S, 29, T, thumb, 0, &so), "solve");
        CHECK(dist3(so.wrist, T) < 0.01f, "wrist reached: %f", dist3(so.wrist, T));
        origin(so.F, p);
        CHECK(fabsf(dist3(p, S) - 29) < 0.01f, "upper length %f", dist3(p, S));
        CHECK(fabsf(dist3(p, so.wrist) - 26.5f) < 0.01f, "fore length %f", dist3(p, so.wrist));
        CHECK(rigid_ok(so.U) && rigid_ok(so.F), "frames rigid");
        float far[3] = {sg * 300, 140, 0};
        CHECK(coop_arms_solve(side, S, 29, far, thumb, 0, &so), "far");
        CHECK(dist3(so.wrist, S) <= 55.5f + 0.01f, "never longer than the arm: %f", dist3(so.wrist, S));
        CHECK(coop_arms_solve(side, S, 29, S, thumb, 0, &so) && rigid_ok(so.U) && rigid_ok(so.F), "hand in the shoulder");
        float bad[3] = {NAN, 0, 0};
        CHECK(!coop_arms_solve(side, S, 29, bad, thumb, 0, &so), "NaN target refused");
        // the elbow never flips: a wrist walked all round the reachable front moves the elbow by little at each step
        float prev[3] = {0}, tw = 0, maxstep = 0;
        bool have = false;
        const float paths[5][2][3] = {
            {{sg * 20, 85, 5}, {sg * 40, 165, 15}},     // hip -> up beside the head
            {{sg * 40, 165, 15}, {sg * -15, 150, 30}},  // -> across in front
            {{sg * -15, 150, 30}, {sg * 70, 138, 0}},   // -> straight out
            {{sg * 70, 138, 0}, {sg * 18, 200, 0}},     // -> straight up
            {{sg * 18, 80, -10}, {sg * 18, 139, 55}},   // -> from behind the hip to straight ahead
        };
        for (int k = 0; k < 5; k++) {
            have = false;
            for (int i = 0; i <= 200; i++) {
                const float t = i / 200.0f;
                float w[3];
                for (int c = 0; c < 3; c++) w[c] = paths[k][0][c] * (1 - t) + paths[k][1][c] * t;
                CHECK(coop_arms_solve(side, S, 29, w, thumb, tw, &so), "path solve");
                tw = so.twist;
                origin(so.F, p);
                if (have && dist3(p, prev) > maxstep) maxstep = dist3(p, prev);
                memcpy(prev, p, 12), have = true;
            }
        }
        CHECK(maxstep < 4.0f, "elbow jumps %f", maxstep);
        // the hand rolled round and round: the forearm follows without a jump
        have = false, tw = 0, maxstep = 0;
        float prevy[3] = {0};
        for (int i = 0; i <= 160; i++) {
            const float a = i / 160.0f * 6.0f - 3.0f;   // within a wrist's range
            float w[3] = {sg * 25, 120, 45}, th[3] = {sg * sinf(a), cosf(a), 0};
            CHECK(coop_arms_solve(side, S, 29, w, th, tw, &so), "roll solve");
            tw = so.twist;
            float y[3] = {so.F[1], so.F[5], so.F[9]};
            if (have && dist3(y, prevy) > maxstep) maxstep = dist3(y, prevy);
            memcpy(prevy, y, 12), have = true;
        }
        CHECK(maxstep < 0.2f, "forearm roll jumps %f", maxstep);
    }
    float R[9];
    coop_arms_head_rot(0, 0.5f, 0, R);
    CHECK(R[5] > 0.4f, "look up: forward goes up (%f)", R[5]);
    coop_arms_head_rot(0.5f, 0, 0, R);
    CHECK(R[2] > 0.4f, "turn left: forward goes to +x (%f)", R[2]);
    coop_arms_head_rot(0, 0, 0.5f, R);
    CHECK(R[1] < -0.4f, "tilt right: up goes to -x (%f)", R[1]);
    coop_arms_head_rot(9, 9, 9, R);
    CHECK(fabsf(R[6] * R[6] + R[7] * R[7] + R[8] * R[8] - 1) < 1e-3f, "clamped head rotation");
}

static void ident(float m[12], float x, float y, float z) { memset(m, 0, 48); m[0] = m[5] = m[10] = 1; m[3] = x, m[7] = y, m[11] = z; }
// a body palette in the T pose: bones by their frames, every other matrix the skin matrix of the rest pose (identity)
static void tpose(float (*b)[12], int n) {
    for (int i = 0; i < n; i++) ident(b[i], 0, 0, 0);
    ident(b[1], 0, 151, 0);
    for (int s = 0; s < 2; s++) {
        const float sg = s ? -1.0f : 1.0f;
        for (int k = 0; k < 2; k++) {
            float *m = b[2 + 2 * s + k];
            memset(m, 0, 48);
            m[0] = sg, m[6] = -sg, m[9] = 1;   // x sideways, y forward
            m[3] = sg * (k ? 46.7f : 17.7f), m[7] = 138.8f;
        }
    }
}
static CoopArmsDraw body_draw(void) { return (CoopArmsDraw){3162, 1, false, COOP_KIND_SHIRT, NULL}; }

static void test_edit(void) {
    CoopArmWeight w = coop_arms_weight_of(100, 0, 110);
    CHECK(w.arm == 0 && w.head == 0, "torso");
    w = coop_arms_weight_of(100, 34, 138);
    CHECK(w.arm > 0.99f && w.fore < 0.01f && w.side == 0, "upper arm");
    w = coop_arms_weight_of(100, -62, 138);
    CHECK(w.arm > 0.99f && w.fore > 0.99f && w.side == 1, "right forearm");
    w = coop_arms_weight_of(100, 12, 85);
    CHECK(w.arm == 0, "a leg");
    w = coop_arms_weight_of(100, 0, 156);
    CHECK(w.head > 0.99f, "head");
    coop_arms_reset();
    for (uint32_t id = 1; id <= 5; id++) coop_arms_weights_set(id, coop_arms_weight_of(id, 0, 0));
    coop_arms_weights_set(20, coop_arms_weight_of(20, 46.7f, 138.8f));   // at the left elbow
    coop_arms_weights_set(21, coop_arms_weight_of(21, 0, 110));          // torso
    static float b[200][12];
    CoopArmsIn in;
    memset(&in, 0, sizeof in);
    CoopArmsDraw d = body_draw();
    // off: untouched
    tpose(b, 200);
    in.now_ms = 1000;
    coop_arms_begin_frame(&in);
    static float ref[200][12];
    tpose(ref, 200);
    coop_arms_edit(&d, b, 200);
    CHECK(!memcmp(b, ref, sizeof b), "nothing changes while off");
    // on: the left wrist goes to the target after the blend, no sooner
    in.on[0] = true;
    ident(in.hand[0], 40, 160, 20);
    float prevx = 46.7f, maxstep = 0;
    for (int i = 1; i <= 40; i++) {
        tpose(b, 200);
        in.now_ms = 1000 + i * 16;
        coop_arms_begin_frame(&in);
        coop_arms_edit(&d, b, 200);
        float p[3];
        origin(b[3], p);
        if (fabsf(p[0] - prevx) > maxstep) maxstep = fabsf(p[0] - prevx);
        prevx = p[0];
    }
    CHECK(maxstep < 8.0f, "blend in without a pop: %f", maxstep);
    float E[3], S[3], W[3];
    origin(b[3], E), origin(b[2], S);
    for (int i = 0; i < 3; i++) W[i] = E[i] + b[3][i * 4] * 26.5f;
    const float T[3] = {40, 160, 20};
    CHECK(dist3(W, T) < 0.1f, "wrist at the hand: %f", dist3(W, T));
    CHECK(fabsf(dist3(S, E) - 29) < 0.1f, "upper arm keeps its length: %f", dist3(S, E));
    CHECK(rigid_ok(b[2]) && rigid_ok(b[3]) && rigid_ok(b[20]), "rigid");
    CHECK(!memcmp(b[4], ref[4], 48) && !memcmp(b[21], ref[21], 48), "the other arm and the torso stay");
    // the elbow's blend matrix keeps the elbow where both bones put it (T pose: the matrix maps rest positions)
    const float e0[3] = {46.7f, 138.8f, 0};
    float e1[3];
    for (int i = 0; i < 3; i++) e1[i] = b[20][i * 4] * e0[0] + b[20][i * 4 + 1] * e0[1] + b[20][i * 4 + 2] * e0[2] + b[20][i * 4 + 3];
    CHECK(dist3(e1, E) < 0.1f, "no tear at the elbow: %f", dist3(e1, E));
    // a hand piece at the game's wrist is put at the real one
    CoopArmsDraw h = {744, 2, true, COOP_KIND_HANDS, NULL};
    float hm[1][12];
    ident(hm[0], 73.2f, 138.8f, 0);
    coop_arms_edit(&h, hm, 1);
    float hp[3];
    origin(hm[0], hp);
    CHECK(dist3(hp, T) < 0.5f, "hand piece at the hand: %f", dist3(hp, T));
    // a rigid thing first person re-placed: it follows the controller only if the game has it in the hand, not on his back (the sheath)
    float mv[12], tm[1][12], was[12];
    ident(mv, T[0] + 5, T[1], T[2]);
    const CoopArmsDraw thing = {1932, 3, true, -1, mv};
    ident(tm[0], 10, 150, -15);   // on his back: 60 and more from the game's hand at (73, 139, 0)
    memcpy(was, tm[0], 48);
    coop_arms_edit(&thing, tm, 1);
    CHECK(!memcmp(tm[0], was, 48), "the sheath stays on his back");
    ident(tm[0], 80, 138, 0);
    coop_arms_edit(&thing, tm, 1);
    origin(tm[0], hp);
    CHECK(dist3(hp, T) < 12.0f, "a thing in the hand follows: %f", dist3(hp, T));
    // controller lost: back to the game's, smoothly
    in.on[0] = false;
    for (int i = 41; i <= 70; i++) {
        tpose(b, 200);
        in.now_ms = 1000 + i * 16;
        coop_arms_begin_frame(&in);
        coop_arms_edit(&d, b, 200);
    }
    CHECK(!memcmp(b, ref, sizeof b) && !coop_arms_active(), "the game's animation again");
}

// The green tunic: a draw's palette is its mesh's highest matrix id + 1, so the mesh with his arms and bracers has only 135 matrices. It must be edited like the others.
static void test_small_body_palette(void) {
    static const int sizes[2] = {135, 219};
    for (int k = 0; k < 2; k++) {
        coop_arms_reset();
        for (uint32_t id = 1; id <= 5; id++) coop_arms_weights_set(id, coop_arms_weight_of(id, 0, 0));
        coop_arms_weights_set(30, coop_arms_weight_of(30, -55.0f, 138.8f));   // a forearm blend
        static float b[219][12], ref[219][12];
        CoopArmsIn in;
        memset(&in, 0, sizeof in);
        in.on[1] = true;
        ident(in.hand[1], -30, 175, 15);   // the right hand up beside the head
        CoopArmsDraw d = {k ? 1860u : 1662u, 1, false, k ? COOP_KIND_TUNIC : COOP_KIND_SLEEVES, NULL};
        for (int i = 0; i < 40; i++) {
            tpose(b, sizes[k]);
            in.now_ms = 1000 + i * 16;
            coop_arms_begin_frame(&in);
            coop_arms_edit(&d, b, (uint32_t)sizes[k]);
        }
        tpose(ref, sizes[k]);
        float S[3], E[3], W[3], S0[3], E0[3];
        origin(b[4], S), origin(b[5], E), origin(ref[4], S0), origin(ref[5], E0);
        for (int i = 0; i < 3; i++) W[i] = E[i] + b[5][i * 4] * COOP_ARMS_FORE_LEN;
        CHECK(memcmp(b[4], ref[4], 48) && memcmp(b[5], ref[5], 48) && memcmp(b[30], ref[30], 48), "palette %d: upper arm, forearm and its blend all move", sizes[k]);
        CHECK(fabsf(dist3(S, E) - dist3(S0, E0)) < 0.1f && fabsf(dist3(E, W) - COOP_ARMS_FORE_LEN) < 0.1f, "palette %d: lengths kept", sizes[k]);
        const float T[3] = {-30, 175, 15};
        CHECK(dist3(W, T) < 0.1f, "palette %d: the forearm ends at the hand: %f", sizes[k], dist3(W, T));
    }
}

// COOP_ARMS_DUMP=<pose dump of a real run, LARECOMP_COOP_POSE_DUMP> (game-derived, never committed; skipped without): the right arm of captured poses, hand raised.
static void test_real_pose(void) {
    const char *path = getenv("COOP_ARMS_DUMP");
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return;
    static struct { uint32_t vertices; uint16_t count, tag; uint8_t rigid, hidden, pad[2]; uint32_t first; } parts[256];
    static uint16_t slots[65536];
    static float bones[65536][12], b[512][12], ref[512][12];
    uint32_t h[7];
    float feet[3];
    int n = 0, used = 0;
    while (fread(h, sizeof h, 1, f) == 1 && h[0] == 0x31445043u && h[3] <= 256 && h[4] <= 65536 && h[5] <= 65535 && fread(feet, 12, 1, f) == 1 && fread(parts, 16, h[3], f) == h[3] &&
           fread(slots, 2, h[4], f) == h[4] && fread(bones, 48, h[5], f) == h[5]) {
        if (n++ % 50) continue;
        for (uint32_t p = 0; p < h[3]; p++) {
            const uint32_t count = parts[p].count;
            if (parts[p].rigid || count < 135 || count > 512 || (parts[p].vertices != 3162 && parts[p].vertices != 1662)) continue;
            coop_arms_reset();
            for (uint32_t id = 1; id <= 5; id++) coop_arms_weights_set(id, coop_arms_weight_of(id, 0, 0));
            for (uint32_t i = 0; i < count; i++) memcpy(ref[i], bones[slots[parts[p].first + i]], 48);
            float S0[3], E0[3], S[3], E[3], W[3];
            origin(ref[4], S0), origin(ref[5], E0);
            CoopArmsIn in;
            memset(&in, 0, sizeof in);
            in.on[1] = true;
            const float T[3] = {S0[0] - 18, S0[1] + 30, S0[2] + 15};
            ident(in.hand[1], T[0], T[1], T[2]);
            CoopArmsDraw d = {parts[p].vertices, 1, false, parts[p].vertices == 1662 ? COOP_KIND_SLEEVES : COOP_KIND_SHIRT, NULL};
            for (int i = 0; i < 40; i++) {
                memcpy(b, ref, count * 48);
                in.now_ms = 1000 + i * 16;
                coop_arms_begin_frame(&in);
                coop_arms_edit(&d, b, count);
            }
            origin(b[4], S), origin(b[5], E);
            for (int i = 0; i < 3; i++) W[i] = E[i] + b[5][i * 4] * COOP_ARMS_FORE_LEN;
            CHECK(memcmp(b[4], ref[4], 48) && memcmp(b[5], ref[5], 48), "pose %d: both bones of the arm move", n);
            CHECK(dist3(S, S0) < 0.1f && fabsf(dist3(S, E) - dist3(S0, E0)) < 0.2f && fabsf(dist3(E, W) - COOP_ARMS_FORE_LEN) < 0.2f, "pose %d: lengths kept", n);
            used++;
            break;
        }
    }
    fclose(f);
    CHECK(used > 0, "no body palette in the dump");
    printf("test_coop_arms: %d captured poses\n", used);
}

// The pose as the capture sends it, through the codec and back: what the partner draws is the EDITED pose, bone for bone (not the game's animation, not an earlier copy).
static float g_sent[2][200][12];
static int sent_part(uint32_t count) { return count == 200 ? 0 : 1; }
static void to_wire_hook(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, float (*bones)[12], uint32_t count, const float view[12], const float feet[3], float yaw) {
    (void)frame, (void)view, (void)feet, (void)yaw;
    CoopArmsDraw d = {vertices, tag, rigid, COOP_KIND_SHIRT, NULL};
    coop_arms_edit(&d, bones, count);
    memcpy(g_sent[sent_part(count)], bones, count * 48);
}
static void test_wire(void) {
    coop_arms_reset();
    for (uint32_t id = 1; id <= 5; id++) coop_arms_weights_set(id, coop_arms_weight_of(id, 0, 0));
    coop_pose_set_edit_hook(to_wire_hook);
    coop_pose_set_world(7);
    static float b[200][12];
    const float view[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, feet[3] = {0, 0, 0};
    CoopArmsIn in;
    memset(&in, 0, sizeof in);
    in.on[1] = true;
    ident(in.hand[1], -35, 165, 25);
    static uint8_t msg[COOP_POSE_MAX_BYTES];
    size_t total = 0, n;
    int got = 0;
    for (int f = 1; f < 60; f++) {
        coop_pose_test_now_ms = 5000 + f * 40;
        tpose(b, 200);
        in.now_ms = (uint32_t)coop_pose_test_now_ms;
        coop_arms_begin_frame(&in);
        coop_pose_capture(f, 3162, 1, false, false, &b[0][0], 200, view, feet, 0);
        coop_pose_capture(f, 1662, 2, false, false, &b[0][0], 135, view, feet, 0);   // (the arm mesh of the green tunic: its palette stops at 135)
        n = coop_pose_take(msg, sizeof msg);
        if (n) total += n, got += coop_pose_receive(msg, n);
    }
    CHECK(got > 20, "messages decoded: %d", got);
    coop_pose_test_now_ms += COOP_POSE_DELAY_MS;
    static float out[200][12];
    bool hidden;
    tpose(out, 200);
    CHECK(coop_pose_apply(1000, 3162, 1, 0, false, &out[0][0], NULL, 200, view, &hidden), "applied");
    float E[3], W[3];
    origin(out[5], E);
    for (int i = 0; i < 3; i++) W[i] = E[i] + out[5][i * 4] * 26.5f;
    const float T[3] = {-35, 165, 25};
    CHECK(dist3(W, T) < 1.5f, "the partner sees the wrist there: %f (%.1f %.1f %.1f)", dist3(W, T), W[0], W[1], W[2]);
    for (int part = 0; part < 2; part++) {
        const uint32_t count = part ? 135 : 200;
        static float got_b[200][12], plain[200][12];
        tpose(got_b, 200), tpose(plain, 200);
        CHECK(coop_pose_apply(1000, part ? 1662 : 3162, part ? 2 : 1, 0, false, &got_b[0][0], NULL, count, view, &hidden), "applied %u", count);
        float worst = 0, moved = 0;
        for (uint32_t i = 0; i < count; i++) {
            float a[3], c[3], o[3];
            origin(got_b[i], a), origin(g_sent[part][i], c), origin(plain[i], o);
            if (dist3(a, c) > worst) worst = dist3(a, c);
            if (dist3(c, o) > moved) moved = dist3(c, o);
        }
        CHECK(moved > 10, "the edit changed the pose of the %u-bone part: %f", count, moved);
        CHECK(worst < 1.5f, "%u bones: what arrives is what was edited (worst %f)", count, worst);
    }
    printf("wire: %zu bytes over %d messages\n", total, got);
    coop_pose_set_edit_hook(NULL);
}

static void test_head_angles(void) {
    for (int p = -85; p <= 85; p += 17) for (int r = -30; r <= 30; r += 15) for (int y = -150; y <= 150; y += 75) {
        const float a = p * 0.0174533f, b = r * 0.0174533f, c = y * 0.0174533f;
        // Ry(yaw) Rx(pitch) Rz(-roll) on (0,0,-1) and (0,1,0): pitch + up, roll + = the right ear down
        const float f0[3] = {0, sinf(a), -cosf(a)}, u0[3] = {sinf(b), cosf(b) * cosf(a), cosf(b) * sinf(a)};
        const float f[3] = {cosf(c) * f0[0] + sinf(c) * f0[2], f0[1], -sinf(c) * f0[0] + cosf(c) * f0[2]};
        const float u[3] = {cosf(c) * u0[0] + sinf(c) * u0[2], u0[1], -sinf(c) * u0[0] + cosf(c) * u0[2]};
        float gp, gr;
        coop_arms_head_angles(f, u, &gp, &gr);
        CHECK(fabsf(gp - a) < 0.002f && fabsf(gr - b) < 0.002f, "head pitch %d roll %d yaw %d read as %f %f", p, r, y, gp * 57.2958f, gr * 57.2958f);
    }
}

int main(void) {
    test_solve();
    test_edit();
    test_wire();
    test_small_body_palette(); test_head_angles();
    test_real_pose();
    printf(fails ? "test_coop_arms: %d FAILED\n" : "test_coop_arms: ok\n", fails);
    return fails != 0;
}
