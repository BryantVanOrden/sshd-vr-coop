// runtime/xr/xr_hand_side.h: left or right from the thumb, with synthetic meshes and no game data. The F-like mesh is the one the surface-centroid rule got wrong: most of
// its surface lies on the BACK of the hand (fingers bent back), the thumb on the palm side. Positions in a stride-36 buffer, as the hand draws have them.
#include <stdio.h>
#include "xr/xr_hand_side.h"

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static float g_v[64][9];
static uint32_t g_n;
static void tri(float x0, float y0, float x1, float y1, float x2, float y2, float z) {
    const float p[3][3] = {{x0, y0, z}, {x1, y1, z}, {x2, y2, z}};
    for (int i = 0; i < 3; i++) memcpy(g_v[g_n++], p[i], sizeof p[i]);
}
// palm = +1: a left hand (palm +z), -1: a right one. finger_z: where the fingers' surface is, towards the palm side (positive) or the back of the hand (negative).
static float centroid_z(void) { float s = 0; for (uint32_t i = 0; i < g_n; i++) s += g_v[i][2]; return s / (float)g_n; }   // (all triangles here have like areas, near enough)
static void hand(float palm, float finger_z, float thumb_z) {
    g_n = 0;
    tri(0, -4, 10, -4, 0, 3, 0);                          // the palm's slab
    tri(10, -4, 18, -4, 10, 3, palm * finger_z);          // the fingers, two layers
    tri(18, -4, 18, 3, 10, 3, palm * finger_z);
    tri(2, 4, 9, 5, 4, 7.5f, palm * thumb_z);             // the thumb: out in +y
}

int main(void) {
    for (int s = -1; s <= 1; s += 2) {
        const char *side = s > 0 ? "left" : "right";
        hand((float)s, 2.0f, 3.0f);
        CHECK(xr_hand_thumb_z(g_v, sizeof g_v[0], g_n) == s, "%s hand, fingers curled to the palm: %d", side, xr_hand_thumb_z(g_v, sizeof g_v[0], g_n));
        hand((float)s, -6.0f, 3.0f);
        CHECK(centroid_z() * (float)s < -1.0f, "the F-like mesh must have its centroid on the back side (%.2f)", (double)centroid_z());
        CHECK(xr_hand_thumb_z(g_v, sizeof g_v[0], g_n) == s, "%s hand, fingers bent back (the F shape): %d", side, xr_hand_thumb_z(g_v, sizeof g_v[0], g_n));
        hand((float)s, -6.0f, 0.2f);
        CHECK(xr_hand_thumb_z(g_v, sizeof g_v[0], g_n) == 0, "%s hand, the thumb in the middle plane: an answer was given", side);
    }
    CHECK(xr_hand_thumb_z(g_v, sizeof g_v[0], 0) == 0, "no vertices: an answer was given");
    printf("test_hand_side: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
