/* runtime/xr/xr_sling.h: where the slingshot's pouch goes. Numbers: the model and its palette measured in the running game: in bone 0's frame the prongs' middle is at
 * (25.19, 1.55, 0) and the relaxed pouch at (13.95, 2.63, 0.06). */
#include <stdio.h>
#include "../../runtime/xr/xr_sling.h"
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static int at(const float p[3], const float d[3], float x, float y, float z) { return fabsf(p[0] + d[0] - x) < 0.05f && fabsf(p[1] + d[1] - y) < 0.05f && fabsf(p[2] + d[2] - z) < 0.05f; }
int main(void) {
    /* the fork upright at the right hand: bone x (handle -> prongs) = view up, bone z (prong to prong) = view right, its origin at (10, -40, -80) */
    const float F[12] = {0, -1, 0, 10, 1, 0, 0, -40, 0, 0, 1, -80}, aim[3] = {0, 0, -1};
    const float mid[3] = {10 - 1.55f, -40 + 25.19f, -80}, relaxed[3] = {10 - 2.63f, -40 + 13.95f, -80 + 0.06f};
    float d[3];
    CHECK(xr_sling_delta(F, relaxed, aim, NULL, d) == 0 && d[0] == 0 && d[1] == 0 && d[2] == 0);   /* relaxed: the game's */
    const float side[3] = {mid[0] + 40, mid[1], mid[2] + 10};                                       /* drawn by the game off to the side (items2 f2820) */
    float len = sqrtf(40 * 40 + 10 * 10);
    CHECK(xr_sling_delta(F, side, aim, NULL, d) == 1 && at(side, d, mid[0], mid[1], mid[2] + 30)); /* straight back along the aim, same length, between the prongs */
    const float far_hand[3] = {-30, -20, -80};                                                      /* the left hand hanging: not behind the fork */
    CHECK(xr_sling_delta(F, side, aim, far_hand, d) == 1 && at(side, d, mid[0], mid[1], mid[2] + 30));
    const float at_pouch[3] = {mid[0] - 4, mid[1] - 3, mid[2] + 30};
    CHECK(xr_sling_delta(F, side, aim, at_pouch, d) == 1 && at(side, d, at_pouch[0], at_pouch[1], at_pouch[2]));
    const float ahead[3] = {mid[0], mid[1], mid[2] - 30};                                           /* in front of the fork: never */
    CHECK(xr_sling_delta(F, side, aim, ahead, d) == 1 && at(side, d, mid[0], mid[1], mid[2] + 30));
    const float too_far[3] = {mid[0], mid[1], mid[2] + 90};
    CHECK(xr_sling_delta(F, side, aim, too_far, d) == 1 && at(side, d, mid[0], mid[1], mid[2] + 30));
    const float half[3] = {mid[0] + 16, mid[1], mid[2]};                                            /* just let go: half way between the game's and ours */
    CHECK(fabsf(xr_sling_delta(F, half, aim, NULL, d) - 0.5f) < 1e-4f && at(half, d, mid[0] + 8, mid[1], mid[2] + 8));
    const float huge[3] = {mid[0] + 200, mid[1], mid[2]};
    CHECK(xr_sling_delta(F, huge, aim, NULL, d) == 1 && at(huge, d, mid[0], mid[1], mid[2] + 30));
    float N[12]; for (int i = 0; i < 12; i++) N[i] = F[i];
    N[11] = -48.6f;                                                                                 /* the fork as held in the run (sling2): the pouch stops 25 in front of the eyes */
    const float np[3] = {mid[0] + 60, mid[1], -48.6f};
    CHECK(xr_sling_delta(N, np, aim, NULL, d) == 1 && at(np, d, mid[0], mid[1], -25));
    N[11] = -30;                                                                                    /* the fork near the face: no longer than relaxed */
    const float cp[3] = {mid[0] + 60, mid[1], -30};
    CHECK(xr_sling_delta(N, cp, aim, NULL, d) == 1 && at(cp, d, mid[0], mid[1], -30 + XR_SLING_REST));
    const float away[3] = {0, 0, 1};                                                                /* aiming behind: drawing goes away from the eyes, only the 30 */
    CHECK(xr_sling_delta(N, cp, away, NULL, d) == 1 && at(cp, d, mid[0], mid[1], -60));
    printf("test_sling: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
