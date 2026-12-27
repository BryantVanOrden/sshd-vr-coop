// The boss key puzzle's VR math (runtime/xr/xr_bosskey_math.h).
#include <assert.h>
#include <stdio.h>
#include "../../runtime/xr/xr_bosskey_math.h"
#define D2R (BK_PI / 180.0f)
static void quat(float ax, float ay, float az, float deg, float q[4]) { float n = sqrtf(ax * ax + ay * ay + az * az), s = sinf(deg * D2R / 2) / n; q[0] = ax * s, q[1] = ay * s, q[2] = az * s, q[3] = cosf(deg * D2R / 2); }
int main(void) {
    const float I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    float h0[4] = {0, 0, 0, 1}, h[4], m[9], r[9], y180[9];
    bk_key_rot(I, h0, h0, 0.7f, 30 * D2R, m);
    assert(bk_angle(m, I) < 1e-3f);                                   // no turn of the hand, no turn of the key
    // one to one: what the player sees of the key is (lean) Y180 M, and it turns by the hand's own turn, whatever way the player looks and the lock leans
    for (int k = 0; k < 40; k++) {
        float q0[4], d[4], m0[9], yaw = 0.3f * k, tilt = (k % 3) * 15 * D2R, a[9], b[9], D[9], T[9], Y[9], F[9], yt[9], seen0[9], seen[9], want[9];
        quat(1, k % 5 + 0.3f, 2, 17.0f * k, q0);
        quat(k % 3 - 1.0f, 1, k % 7 - 3.0f, 9.0f * k + 5, d);
        h[0] = d[3] * q0[0] + d[0] * q0[3] + d[1] * q0[2] - d[2] * q0[1], h[1] = d[3] * q0[1] - d[0] * q0[2] + d[1] * q0[3] + d[2] * q0[0];
        h[2] = d[3] * q0[2] + d[0] * q0[1] - d[1] * q0[0] + d[2] * q0[3], h[3] = d[3] * q0[3] - d[0] * q0[0] - d[1] * q0[1] - d[2] * q0[2];
        quat(0, 1, 1, 33.0f * k, d), (void)0;
        float dq[4]; quat(1, 1, 0, 25.0f * k, dq), bk_qmat(dq, m0);
        bk_key_rot(m0, q0, h, yaw, tilt, m);
        bk_qmat(q0, a), bk_qmat(h, b), bk_tr(a, a), bk_mul(b, a, D);   // the hand's turn in the room
        bk_ry(yaw, Y), bk_tr(Y, yt), bk_rx(-tilt, T), bk_ry(BK_PI, y180);
        bk_mul(Y, T, F), bk_mul(F, y180, F);                           // the key's frame as it hangs in the room before the player
        bk_mul(F, m0, seen0), bk_mul(F, m, seen), bk_mul(D, seen0, want);
        assert(bk_angle(seen, want) < 2e-3f);
    }
    // the target fits the game's rule exactly, for any start turn
    float A[3] = {0, 0, 1}, B[3] = {0, -1, 0}, S[9], q[4], tgt[9], x[9];
    quat(2, -1, 0.5f, 123, q), bk_qmat(q, S);
    assert(bk_target(A, B, S, tgt));
    bk_mul(tgt, S, x);
    assert(fabsf(x[2 * 3 + 0] - 1) < 1e-4f && fabsf(x[1 * 3 + 1] + 1) < 1e-4f);
    float bad[3] = {0, 0, 3};
    assert(!bk_target(bad, B, S, tgt) || !"a bad table must be refused");
    // toward: ends and the middle
    bk_target(A, B, S, tgt);
    bk_toward(I, tgt, 0, r), assert(bk_angle(r, I) < 1e-3f);
    bk_toward(I, tgt, 1, r), assert(bk_angle(r, tgt) < 2e-3f);
    bk_toward(I, tgt, 0.5f, r), assert(fabsf(bk_angle(r, I) - 0.5f * bk_angle(tgt, I)) < 2e-3f);
    // pull: nothing far away, at most half at the fit, rising on the way there
    assert(bk_pull(40 * D2R) == 0 && fabsf(bk_pull(10 * D2R) - BK_PULL_MAX) < 1e-6f && bk_pull(25 * D2R) > 0 && bk_pull(25 * D2R) < bk_pull(20 * D2R));
    // push: forward counts, sideways and slow do not
    BkPush s = {0};
    const float fwd[3] = {0, 0, -1};
    float p[3] = {0, 0, 0};
    int hit = 0;
    for (int i = 0; i < 30; i++) p[2] = -0.006f * i, hit |= bk_push(&s, p, i / 72.0, fwd);
    assert(hit);
    memset(&s, 0, sizeof s), hit = 0;
    for (int i = 0; i < 200; i++) p[0] = 0.006f * i, p[2] = -0.001f * i, hit |= bk_push(&s, p, i / 72.0, fwd);
    assert(!hit);
    // the small copy: the hole goes to the hand, a thing 32 units before it stays before it, s times as far
    float M[12] = {1, 0, 0, 10, 0, 1, 0, 50, 0, 0, 1, -200}, out[12], from[3] = {10, 50, -232}, to[3] = {-12, -15, -45};
    bk_mini(M, I, 0.2f, from, to, out);
    assert(fabsf(out[3] + 12) < 1e-3f && fabsf(out[7] + 15) < 1e-3f && fabsf(out[11] - (-45 + 6.4f)) < 1e-3f && fabsf(out[0] - 0.2f) < 1e-6f);
    puts("test_bosskey: ok");
    return 0;
}
