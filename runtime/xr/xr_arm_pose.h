// sshd-quest VR first person: where the two arm bones go for a hand at a controller. Pure: sshd/tests/test_arm_pose.c. World units (cm), y up.
// A bone frame is 3x4 row-major with columns x (along the bone, toward the next joint), y (thumb side), z, and the bone's start as translation: the forearm starts at the elbow,
// the upper arm at the shoulder. Used by Link's arms (xr/xr_arms.c) and by the local Zelda's (coop/zelda_skin.c).
#pragma once
#include <math.h>
#include <stdbool.h>
#define XR_FORE_LEN 26.5f
#define XR_UPPER_LEN 29.0f
#define XR_UPPER_STRETCH 2.2f   // a reach beyond the arm: the upper arm is drawn this much longer at most, so its open end stays back at the shoulder, behind the eye (at 1.35 a hand 75 cm out showed the open sleeve in the view)
#define XR_SLEEVE_CAP 6.0f

static inline float xr_ap_dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline bool xr_ap_norm(float a[3]) { float l = sqrtf(xr_ap_dot(a, a)); if (l < 1e-4f) return false; a[0] /= l, a[1] /= l, a[2] /= l; return true; }
// the shoulder under the head, in the view's heading frame (side 0 left, 1 right)
static inline void xr_arm_shoulder(int side, const float eye[3], float heading, float S[3]) {
    const float f[3] = {sinf(heading), 0, cosf(heading)}, r[3] = {-cosf(heading), 0, sinf(heading)}, sgn = side ? 1.0f : -1.0f;
    for (int k = 0; k < 3; k++) S[k] = eye[k] + r[k] * sgn * 17.0f - f[k] * 10.0f - (k == 1 ? 24.0f : 0.0f);
}
// how near the segment a..b comes to the eye; *ahead = how far in front of the eye (along the heading) that nearest point is
static inline float xr_arm_near(const float a[3], const float b[3], const float eye[3], float heading, float *ahead) {
    float ab[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, ae[3] = {eye[0] - a[0], eye[1] - a[1], eye[2] - a[2]};
    float l2 = xr_ap_dot(ab, ab), t = l2 > 1e-6f ? xr_ap_dot(ae, ab) / l2 : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    float n[3] = {a[0] + ab[0] * t - eye[0], a[1] + ab[1] * t - eye[1], a[2] + ab[2] * t - eye[2]};
    if (ahead) *ahead = n[0] * sinf(heading) + n[2] * cosf(heading);
    return sqrtf(xr_ap_dot(n, n));
}
// The forearm frame F for a controller hand W (world 3x4: wrist at its translation, thumb = its y column). False: show nothing of this arm (it would be in the face).
static inline bool xr_arm_forearm(int side, const float W[12], const float eye[3], float heading, float F[12]) {
    float wr[3] = {W[3], W[7], W[11]};
    const float f[3] = {sinf(heading), 0, cosf(heading)}, r[3] = {-cosf(heading), 0, sinf(heading)}, sgn = side ? 1.0f : -1.0f;
    float S[3], to[3], pole[3];
    xr_arm_shoulder(side, eye, heading, S);
    for (int k = 0; k < 3; k++) to[k] = wr[k] - S[k];
    float dist = sqrtf(xr_ap_dot(to, to));
    if (!xr_ap_norm(to)) return false;
    // the elbow hangs down, out to its side and a little back; where that brings the forearm into the face (a reach across, high), a second try with the elbow down and forward
    for (int try = 0; try < 2; try++) {
    for (int k = 0; k < 3; k++) pole[k] = try ? f[k] * 0.8f - (k == 1 ? 1.0f : 0.0f) : r[k] * sgn * 0.6f - f[k] * 0.3f - (k == 1 ? 1.0f : 0.0f);
    float pd = xr_ap_dot(pole, to);
    for (int k = 0; k < 3; k++) pole[k] -= to[k] * pd;
    if (!xr_ap_norm(pole)) return false;
    float d = fminf(fmaxf(dist, XR_UPPER_LEN - XR_FORE_LEN + 1.0f), XR_UPPER_LEN + XR_FORE_LEN - 0.5f);
    float a = (XR_UPPER_LEN * XR_UPPER_LEN - XR_FORE_LEN * XR_FORE_LEN + d * d) / (2.0f * d), h = sqrtf(fmaxf(0.0f, XR_UPPER_LEN * XR_UPPER_LEN - a * a));
    float x[3];
    for (int k = 0; k < 3; k++) x[k] = wr[k] - (S[k] + to[k] * a + pole[k] * h);   // elbow -> wrist
    if (!xr_ap_norm(x)) return false;
    float y[3] = {W[1], W[5], W[9]};   // the hand mesh's thumb axis = the forearm bone's +y
    float yd = xr_ap_dot(y, x);
    for (int k = 0; k < 3; k++) y[k] -= x[k] * yd;
    if (!xr_ap_norm(y)) return false;
    float z[3] = {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
    float e[3] = {wr[0] - x[0] * XR_FORE_LEN, wr[1] - x[1] * XR_FORE_LEN, wr[2] - x[2] * XR_FORE_LEN};
    // never across the eye: the nearest point of the forearm to it stays 20 units off, and the elbow is not in front of the face
    float cap[3] = {e[0] - x[0] * XR_SLEEVE_CAP, e[1] - x[1] * XR_SLEEVE_CAP, e[2] - x[2] * XR_SLEEVE_CAP};
    if (xr_arm_near(cap, wr, eye, heading, NULL) < 20.0f) continue;
    for (int i = 0; i < 3; i++) F[i * 4] = x[i], F[i * 4 + 1] = y[i], F[i * 4 + 2] = z[i], F[i * 4 + 3] = e[i];
    return true;
    }
    return false;
}
// The upper arm for a shown forearm F: from the elbow back to (or toward) the shoulder, so the sleeve ends at the body and not in the air. Its column x has the length of the
// stretch (1 unless the hand is beyond reach). False: it would pass through the face: the sleeve ends at the elbow as before.
// `cover`: how much of the bone's length, from the elbow, the shown sleeve covers all round (its last ring is a slanted seam short of the shoulder): that part
// is what reaches back to the shoulder. XR_UPPER_LEN = all of it.
static inline bool xr_arm_upper_cover(int side, const float F[12], const float eye[3], float heading, float cover, float U[12]) {
    const float E[3] = {F[3], F[7], F[11]}, r[3] = {-cosf(heading), 0, sinf(heading)}, sgn = side ? 1.0f : -1.0f;
    float S0[3], x[3], st[3], len = 0;
    xr_arm_shoulder(side, eye, heading, S0);
    // Where it would pass close before the face (a raised hand), its shoulder end goes out to the side and down, 2 units at a time, until it is clear. (Dropping
    // the upper arm there left a cut-off sleeve in the view in 15 % of the hand's places; now about 1 %.)
    bool clear = false;
    for (int t = 0; t <= 12 && !clear; t++) {
        for (int k = 0; k < 3; k++) x[k] = E[k] - (S0[k] + r[k] * sgn * 2.0f * (float)t - (k == 1 ? 1.4f * (float)t : 0.0f));
        len = sqrtf(xr_ap_dot(x, x));
        if (!xr_ap_norm(x)) return false;
        len = fminf(fmaxf(len, XR_UPPER_LEN), XR_UPPER_LEN * XR_UPPER_STRETCH);
        for (int k = 0; k < 3; k++) st[k] = E[k] - x[k] * len;
        float ahead, near = xr_arm_near(st, E, eye, heading, &ahead);
        clear = !(near < 14.0f || (ahead > 6.0f && near < 16.0f));   // (beside or behind the head is out of sight)
    }
    if (!clear) return false;
    float y[3] = {F[1], F[5], F[9]};
    float yd = xr_ap_dot(y, x);
    for (int k = 0; k < 3; k++) y[k] -= x[k] * yd;
    if (!xr_ap_norm(y)) {   // (the forearm's thumb along the upper arm: any side will do)
        y[0] = 0, y[1] = 1, y[2] = 0;
        yd = xr_ap_dot(y, x);
        for (int k = 0; k < 3; k++) y[k] -= x[k] * yd;
        if (!xr_ap_norm(y)) return false;
    }
    float z[3] = {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
    for (int i = 0; i < 3; i++) U[i * 4] = x[i] * (len / cover), U[i * 4 + 1] = y[i], U[i * 4 + 2] = z[i], U[i * 4 + 3] = E[i] - x[i] * len * (XR_UPPER_LEN / cover);
    return true;
}
static inline bool xr_arm_upper(int side, const float F[12], const float eye[3], float heading, float U[12]) {
    return xr_arm_upper_cover(side, F, eye, heading, XR_UPPER_LEN, U);
}
