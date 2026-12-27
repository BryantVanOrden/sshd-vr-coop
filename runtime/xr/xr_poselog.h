// LARECOMP_SSHD_XR_POSE_LOG=1 (test runs on a shared headset): the head pose once a second in logcat, so a run can stop when somebody picks the headset up.
#pragma once
#include <android/log.h>
#include <stdlib.h>
#include <time.h>

static inline void xr_pose_log(float x, float y, float z, float qx, float qy, float qz, float qw) {
    static int on = -1;
    static time_t last;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_XR_POSE_LOG"); on = e && atoi(e) != 0; }
    if (!on || time(NULL) == last) return;
    last = time(NULL);
    __android_log_print(ANDROID_LOG_INFO, "headpose", "%.3f %.3f %.3f %.4f %.4f %.4f %.4f", x, y, z, qx, qy, qz, qw);
}
