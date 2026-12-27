// sshd-quest VR: where a sleeve's open edge toward the shoulder lies. Pure: sshd/tests/test_arm_pose.c.
// Link's upper sleeve is a tube of its own on the upper arm's bone, open at both ends and shorter than the bone. An open edge = an edge of one triangle only
// (corners compared by place). Those edges make rims; the rim whose middle is nearest to the shoulder (smallest x) is the one that must stay out of the view.
#pragma once
#include <math.h>
#include <stdbool.h>
#define XR_SLEEVE_TRI 400
#define XR_SLEEVE_EDGE 256
static inline bool xr_sleeve_same(const float *a, const float *b) { return fabsf(a[0] - b[0]) < 0.01f && fabsf(a[1] - b[1]) < 0.01f && fabsf(a[2] - b[2]) < 0.01f; }
// tri: n triangles of 3 places (9 floats each). lo / hi: the smallest and largest x of that rim.
static inline bool xr_sleeve_rim(const float *tri, int n, float *lo, float *hi) {
    const float *e[XR_SLEEVE_EDGE][2];
    int rim[XR_SLEEVE_EDGE], ne = 0;
    for (int t = 0; t < n; t++) for (int c = 0; c < 3; c++) {
        const float *a = tri + t * 9 + c * 3, *b = tri + t * 9 + (c + 1) % 3 * 3;
        if (xr_sleeve_same(a, b)) continue;
        bool shared = false;
        for (int u = 0; u < n && !shared; u++) for (int k = 0; k < 3 && !shared; k++) {
            if (u == t) continue;
            const float *p = tri + u * 9 + k * 3, *q = tri + u * 9 + (k + 1) % 3 * 3;
            shared = (xr_sleeve_same(a, p) && xr_sleeve_same(b, q)) || (xr_sleeve_same(a, q) && xr_sleeve_same(b, p));
        }
        if (!shared && ne < XR_SLEEVE_EDGE) e[ne][0] = a, e[ne][1] = b, rim[ne] = ne, ne++;
    }
    for (bool more = true; more;) {   // edges that touch belong to one rim
        more = false;
        for (int i = 0; i < ne; i++) for (int j = 0; j < i; j++)
            if (rim[i] != rim[j] && (xr_sleeve_same(e[i][0], e[j][0]) || xr_sleeve_same(e[i][0], e[j][1]) || xr_sleeve_same(e[i][1], e[j][0]) || xr_sleeve_same(e[i][1], e[j][1])))
                rim[i] = rim[j] = rim[i] < rim[j] ? rim[i] : rim[j], more = true;
    }
    float best = 1e9f;
    for (int r = 0; r < ne; r++) {
        float sum = 0, l = 1e9f, h = -1e9f;
        int k = 0;
        for (int i = 0; i < ne; i++) if (rim[i] == r) for (int c = 0; c < 2; c++) sum += e[i][c][0], k++, l = fminf(l, e[i][c][0]), h = fmaxf(h, e[i][c][0]);
        if (k >= 6 && sum / (float)k < best) best = sum / (float)k, *lo = l, *hi = h;
    }
    return best < 1e9f;
}
