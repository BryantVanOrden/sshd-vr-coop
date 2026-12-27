// The scripted right hand of LARECOMP_SSHD_MOTION_TEST (runtime/hle/input.c): a stand-in for the VR controller. Pure, so tools/test_motion.c checks it.
#pragma once
#include <math.h>

// Cosine ease of a value from a to b between t0 and t1: position, velocity, acceleration (per second)
static inline void motion_test_seg(double t, double t0, double t1, double a, double b, double *p, double *v, double *ac) {
    double T = t1 - t0, s = (t - t0) / T, pi = 3.14159265358979;
    *p = a + (b - a) * (1 - cos(pi * s)) / 2;
    *v = (b - a) * (pi / 2) * sin(pi * s) / T;
    *ac = (b - a) * pi * pi / (2 * T * T) * cos(pi * s);
}

// t: seconds since the test started. The first 4 s are the pointer sweep (yaw +-20 deg over 4 s, pitch +-10 deg over 3 s: the pointer calibration and
// the pointer). With gestures, from 4 s on a 4 s cycle repeats with the hand pointing straight ahead: a sword SWING (wind-up 0.8-1.0 s to -60 deg,
// the fast sweep 1.0-1.3 s to +60 deg (peak ~630 deg/s, ~6 g centripetal at 0.5 m), return 1.3-1.7 s) and a STAB (2.4-2.6 s 0.5 m forward, ~6 g
// forward, back 2.6-3.0 s). q: the controller in the world, w: rotations / s about its axes, acc_g: its own acceleration in g (Switch axes, no gravity).
static inline void motion_test_pose(double t, int gestures, float q[4], float w[3], float acc_g[3]) {
    double pi = 3.14159265358979, yaw = 0, pitch = 0, dyaw = 0, dpitch = 0, ayaw = 0, ay = 0;
    acc_g[0] = acc_g[1] = acc_g[2] = 0;
    if (!gestures || t < 4.0) {
        yaw = 20 * pi / 180 * sin(2 * pi * t / 4), pitch = 10 * pi / 180 * sin(2 * pi * t / 3);
        dyaw = 20 * pi / 180 * cos(2 * pi * t / 4) * 2 * pi / 4, dpitch = 10 * pi / 180 * cos(2 * pi * t / 3) * 2 * pi / 3;
    } else {
        double c = fmod(t - 4.0, 4.0), d60 = 60 * pi / 180, p, v, a;
        if (c >= 0.8 && c < 1.0) motion_test_seg(c, 0.8, 1.0, 0, -d60, &p, &v, &a), yaw = p, dyaw = v, ayaw = a;
        else if (c >= 1.0 && c < 1.3) motion_test_seg(c, 1.0, 1.3, -d60, d60, &p, &v, &a), yaw = p, dyaw = v, ayaw = a;
        else if (c >= 1.3 && c < 1.7) motion_test_seg(c, 1.3, 1.7, d60, 0, &p, &v, &a), yaw = p, dyaw = v, ayaw = a;
        if (c >= 2.4 && c < 2.6) motion_test_seg(c, 2.4, 2.6, 0, 0.5, &p, &v, &a), ay = a;
        else if (c >= 2.6 && c < 3.0) motion_test_seg(c, 2.6, 3.0, 0.5, 0, &p, &v, &a), ay = a;
        // the hand 0.5 m from the body axis: tangential (a left turn moves it to -x) and centripetal (toward the body, -y) plus the stab's forward push
        acc_g[0] = (float)(-0.5 * ayaw / 9.80665);
        acc_g[1] = (float)((-0.5 * dyaw * dyaw + ay) / 9.80665);
    }
    // world from controller: yaw about z (up), then pitch about the controller's x
    float qz[4] = {0, 0, (float)sin(yaw / 2), (float)cos(yaw / 2)}, qx[4] = {(float)sin(pitch / 2), 0, 0, (float)cos(pitch / 2)};
    q[0] = qz[3] * qx[0] + qz[0] * qx[3] + qz[1] * qx[2] - qz[2] * qx[1], q[1] = qz[3] * qx[1] - qz[0] * qx[2] + qz[1] * qx[3] + qz[2] * qx[0];
    q[2] = qz[3] * qx[2] + qz[0] * qx[1] - qz[1] * qx[0] + qz[2] * qx[3], q[3] = qz[3] * qx[3] - qz[0] * qx[0] - qz[1] * qx[1] - qz[2] * qx[2];
    // body rates (rev/s): pitch rate about x; yaw rate about world z seen in the pitched controller frame
    w[0] = (float)(dpitch / (2 * pi)), w[1] = (float)(sin(pitch) * dyaw / (2 * pi)), w[2] = (float)(cos(pitch) * dyaw / (2 * pi));
}
