// sshd-quest VR: the VR math subset the Quest screen mode needs (vectors, quaternions, poses, heading). Trimmed copy of
// The sister Breath of the Wild project's runtime/xr/xr_vrmath.h (itself from BOTW-VR-RECOMP runtime/vr/vr_math.h, MIT; guideahon /
// Revivedx). Names kept (vr_*) so that project's code reads the same. Its header also has the tracking-space -> game-world
// anchor, game yaw/pitch conversions, projections and picture rays: the stereo phase copies what it needs from there.
// Conventions: OpenXR right handed, +Y up, a view looks along -Z, metres; quaternions w-last (XrQuaternionf's order).
#pragma once
#include <math.h>
#include <stdbool.h>

#ifndef VR_PI
#define VR_PI 3.14159265358979323846f
#endif

typedef struct { float x, y, z; } vr_vec3;
typedef struct { float x, y, z, w; } vr_quat;
typedef struct { vr_quat q; vr_vec3 p; } vr_pose;  // rotate by q, then move by p (XrPosef)

// ---- vectors ----
static inline vr_vec3 vr_v3(float x, float y, float z) { vr_vec3 v = {x, y, z}; return v; }
static inline vr_vec3 vr_v3_add(vr_vec3 a, vr_vec3 b) { return vr_v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline vr_vec3 vr_v3_sub(vr_vec3 a, vr_vec3 b) { return vr_v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline vr_vec3 vr_v3_scale(vr_vec3 a, float s) { return vr_v3(a.x * s, a.y * s, a.z * s); }
static inline float vr_v3_dot(vr_vec3 a, vr_vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline vr_vec3 vr_v3_cross(vr_vec3 a, vr_vec3 b) {
    return vr_v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline float vr_v3_len(vr_vec3 a) { return sqrtf(vr_v3_dot(a, a)); }
static inline vr_vec3 vr_v3_normalize(vr_vec3 a) {
    float l = vr_v3_len(a);
    return l > 0 ? vr_v3_scale(a, 1.0f / l) : a;
}

// ---- quaternions ----
static inline vr_quat vr_quat_identity(void) { vr_quat q = {0, 0, 0, 1}; return q; }
static inline vr_quat vr_quat_mul(vr_quat a, vr_quat b) {  // a after b
    vr_quat r = {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                 a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                 a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                 a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    return r;
}
static inline vr_quat vr_quat_conj(vr_quat q) { vr_quat r = {-q.x, -q.y, -q.z, q.w}; return r; }
static inline vr_quat vr_quat_normalize(vr_quat q) {
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(l > 0)) return vr_quat_identity();
    vr_quat r = {q.x / l, q.y / l, q.z / l, q.w / l};
    return r;
}
static inline vr_quat vr_quat_axis_angle(vr_vec3 axis, float angle) {
    axis = vr_v3_normalize(axis);
    float s = sinf(angle * 0.5f);
    vr_quat q = {axis.x * s, axis.y * s, axis.z * s, cosf(angle * 0.5f)};
    return q;
}
static inline vr_quat vr_quat_yaw(float angle) { return vr_quat_axis_angle(vr_v3(0, 1, 0), angle); }
static inline vr_vec3 vr_quat_rotate(vr_quat q, vr_vec3 v) {  // q v q*
    vr_vec3 u = vr_v3(q.x, q.y, q.z);
    vr_vec3 t = vr_v3_scale(vr_v3_cross(u, v), 2.0f);
    return vr_v3_add(vr_v3_add(v, vr_v3_scale(t, q.w)), vr_v3_cross(u, t));
}
// The shortest turn taking the unit vector a to the unit vector b (opposite ones: half a turn about any perpendicular)
static inline vr_quat vr_quat_between(vr_vec3 a, vr_vec3 b) {
    vr_vec3 ax = vr_v3_cross(a, b);
    float s = vr_v3_len(ax), c = vr_v3_dot(a, b);
    if (s < 1e-6f) {
        if (c > 0) return vr_quat_identity();
        ax = fabsf(a.x) < 0.9f ? vr_v3_cross(a, vr_v3(1, 0, 0)) : vr_v3_cross(a, vr_v3(0, 1, 0));
    }
    return vr_quat_axis_angle(ax, atan2f(s, c));
}
// The rotation's heading about +Y in XR terms: 0 when its forward (-Z) stays -Z, +a after vr_quat_yaw(a). Its pitch and
// roll are left out (the forward projected on the floor); straight up or down it is 0.
static inline float vr_quat_heading(vr_quat q) {
    vr_vec3 f = vr_quat_rotate(q, vr_v3(0, 0, -1));
    if (fabsf(f.x) < 1e-6f && fabsf(f.z) < 1e-6f) return 0;
    return atan2f(-f.x, -f.z);
}

// ---- poses ----
static inline vr_pose vr_pose_identity(void) { vr_pose p = {{0, 0, 0, 1}, {0, 0, 0}}; return p; }
static inline vr_vec3 vr_pose_point(vr_pose a, vr_vec3 v) { return vr_v3_add(vr_quat_rotate(a.q, v), a.p); }
static inline vr_pose vr_pose_mul(vr_pose a, vr_pose b) {  // b in a's space -> b in a's parent space
    vr_pose r = {vr_quat_normalize(vr_quat_mul(a.q, b.q)), vr_pose_point(a, b.p)};
    return r;
}
static inline vr_pose vr_pose_inverse(vr_pose a) {
    vr_quat qi = vr_quat_conj(a.q);
    vr_pose r = {qi, vr_v3_scale(vr_quat_rotate(qi, a.p), -1.0f)};
    return r;
}
