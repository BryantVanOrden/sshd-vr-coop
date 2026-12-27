// The real hand or the mirror floor's copy (runtime/xr/xr_maincopy.h). Numbers recorded on the PC in the Demise arena (B400).
#include "../../runtime/xr/xr_maincopy.h"
#include <math.h>
#include <stdio.h>
static int bad, n;
#define CHECK(x) do { n++; if (!(x)) bad++, printf("FAIL %d: %s\n", __LINE__, #x); } while (0)
int main(void) {
    // camera level (frame 700): Link's body bone, then the real and the copied hand / sword / shield
    const float mid0[3] = {0.5f, -16.7f, 20.1f};
    const float real0[][3] = {{-29.2f, -67.8f, 23.5f}, {32.0f, -67.8f, 27.6f}, {19.8f, 2.2f, 41.6f}, {-11.6f, -21.5f, 34.1f}, {8.1f, -16.9f, 39.4f}};
    const float copy0[][3] = {{-29.2f, 206.4f, -408.2f}, {32.0f, 206.8f, -404.1f}, {19.8f, 277.9f, -397.5f}, {-11.6f, 253.6f, -402.6f}, {8.1f, 258.6f, -397.7f}};
    // the head turned down 40 degrees (frame 1000)
    const float mid1[3] = {0.5f, -37.8f, 2.7f};
    const float real1[][3] = {{-30.8f, -67.5f, -22.8f}, {32.2f, -67.5f, -23.0f}, {21.0f, -25.6f, 32.5f}, {-11.8f, -39.2f, 13.9f}};
    const float copy1[][3] = {{-30.8f, 208.0f, -406.0f}, {32.2f, 207.9f, -406.1f}, {21.0f, 276.9f, -397.7f}, {-11.8f, 254.1f, -400.8f}};
    for (int i = 0; i < 5; i++) { CHECK(xr_at_link(real0[i], mid0)); CHECK(!xr_at_link(copy0[i], mid0)); }
    for (int i = 0; i < 4; i++) { CHECK(xr_at_link(real1[i], mid1)); CHECK(!xr_at_link(copy1[i], mid1)); }
    CHECK(xr_mirror_viewport(0, 360, 1279, 1920, 1080));   // measured (B400)
    CHECK(xr_mirror_viewport(0, 240, 853, 1280, 720));
    // the same pass at other sizes, rounded as scaled sizes are: render scales and uneven per-eye shapes
    const float sc[][2] = {{0.5f, 0.5f}, {0.667f, 0.667f}, {0.75f, 0.75f}, {1.2f, 1.2f}, {1.4f, 1.4f}, {0.958f, 1.778f}, {1.1f, 2.03f}};
    for (int i = 0; i < 7; i++) {
        float sx = sc[i][0], sy = sc[i][1];
        CHECK(xr_mirror_viewport(0, roundf(360 * sy), roundf(1279 * sx), (unsigned)roundf(1920 * sx), (unsigned)roundf(1080 * sy)));
        CHECK(!xr_mirror_viewport(0, 0, roundf(1920 * sx), (unsigned)roundf(1920 * sx), (unsigned)roundf(1080 * sy)));
    }
    // other passes: full picture, half size, a centred panel, the lower half, a square picture
    CHECK(!xr_mirror_viewport(0, 0, 1920, 1920, 1080)); CHECK(!xr_mirror_viewport(0, 0, 1280, 1920, 1080)); CHECK(!xr_mirror_viewport(0, 360, 960, 1920, 1080));
    CHECK(!xr_mirror_viewport(320, 180, 1280, 1920, 1080)); CHECK(!xr_mirror_viewport(0, 540, 1280, 1920, 1080)); CHECK(!xr_mirror_viewport(0, 360, 640, 640, 640));
    const float v[12] = {1, 0, 0, 10, 0, 1, 0, -150, 0, 0, 1, -30};
    const float shaken[12] = {0.999f, 0, 0.035f, 14, 0, 1, 0, -153, -0.035f, 0, 0.999f, -27};
    const float under[12] = {1, 0, 0, 10, 0, 0.17f, -0.98f, 300, 0, 0.98f, 0.17f, -30};
    CHECK(xr_same_view(v, shaken));
    CHECK(!xr_same_view(v, under));
    // his own reflection in the mirror floor (y = 0): a camera turned 90 degrees at (100, 160, 200), Link's feet at (-331, -2, 2240)
    const float cam[12] = {0, 0, -1, 200, 0, 1, 0, -160, 1, 0, 0, -100}, feet[3] = {-331, -2, 2240};
    #define VIEW(x, y, z) {-(z) + 200, (y) - 160, (x) - 100}
    const float waist[3] = VIEW(-331, -88, 2240), head[3] = VIEW(-325, -165, 2250), demise[3] = VIEW(-331, -150, 2440), real[3] = VIEW(-331, 88, 2240);
    CHECK(xr_mirrored_link(waist, cam, feet)); CHECK(xr_mirrored_link(head, cam, feet));
    CHECK(!xr_mirrored_link(demise, cam, feet)); CHECK(!xr_mirrored_link(real, cam, feet));
    XrMirrorHis h = {0};   // lying: legs seen at him once stay his; a thing that is no part of his is judged by place every time
    CHECK(!xr_mirrored_his(&h, 7, 2310, false, true)); CHECK(xr_mirrored_his(&h, 7, 2310, true, true)); CHECK(xr_mirrored_his(&h, 7, 2310, false, true));
    CHECK(!xr_mirrored_his(&h, 8, 2310, false, true)); CHECK(xr_mirrored_his(&h, 9, 500, true, false)); CHECK(!xr_mirrored_his(&h, 9, 500, false, false));
    xr_mirror_his_stage(&h, "B400"); h.n = 0;   // forgotten at a stage change, kept while the stage stays
    CHECK(xr_mirrored_his(&h, 7, 2310, true, true)); xr_mirror_his_stage(&h, "B400"); CHECK(xr_mirrored_his(&h, 7, 2310, false, true));
    xr_mirror_his_stage(&h, "F000"); CHECK(!xr_mirrored_his(&h, 7, 2310, false, true));
    printf("test_xr_maincopy: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
