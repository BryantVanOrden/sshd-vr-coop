// The aim ray against the shapes actors are hit on (runtime/xr/xr_solid_ray.h).
#include <stdio.h>
#include "../../runtime/xr/xr_solid_ray.h"

static int n, bad;
static void near_(const char *what, float got, float want) {
    n++;
    if (fabsf(got - want) > 0.01f) bad++, printf("FAIL %s: %.3f, not %.3f\n", what, (double)got, (double)want);
}

int main(void) {
    const XrHitShape ball = {XR_HIT_SPHERE, {500, 100, 0}, {0}, 50, 1}, egg = {XR_HIT_SPHERE, {500, 100, 0}, {0}, 50, 2};
    const XrHitShape post = {XR_HIT_CYLINDER, {500, 0, 0}, {0}, 25, 200}, limb = {XR_HIT_CAPSULE, {500, 100, -100}, {500, 100, 100}, 20, 0};
    const float o[3] = {0, 100, 0}, x[3] = {1, 0, 0}, back[3] = {-1, 0, 0};
    near_("sphere, straight on", xr_ray_shape(&ball, o, x, 2200), 450);
    near_("farther than the max", xr_ray_shape(&ball, o, x, 400), 400);
    near_("behind", xr_ray_shape(&ball, o, back, 2200), 2200);
    const float high[3] = {0, 140, 0}, over[3] = {0, 180, 0};
    near_("sphere, high on it", xr_ray_shape(&ball, high, x, 2200), 500 - 30);
    near_("over a round one", xr_ray_shape(&ball, over, x, 2200), 2200);
    near_("a stretched one is taller", xr_ray_shape(&egg, over, x, 2200), 500 - 30);
    const float beside[3] = {0, 100, 30}, corner[3] = {0, 100, 24};
    near_("cylinder, straight on", xr_ray_shape(&post, o, x, 2200), 475);
    near_("passes beside the cylinder", xr_ray_shape(&post, beside, x, 2200), 2200);
    near_("grazes the side", xr_ray_shape(&post, corner, x, 2200), 500 - 7);
    const float above[3] = {0, 250, 0};
    near_("over its head", xr_ray_shape(&post, above, x, 2200), 2200);
    const float slope = 0.70710678f, from_above[3] = {200, 500, 0}, down[3] = {slope, -slope, 0};
    near_("from above onto the cap", xr_ray_shape(&post, from_above, down, 2200), 300 / slope);
    const float mid[3] = {0, 100, 60}, past[3] = {0, 100, 112}, wide[3] = {0, 100, 125};
    near_("capsule, its side", xr_ray_shape(&limb, mid, x, 2200), 480);
    near_("capsule, the round end", xr_ray_shape(&limb, past, x, 2200), 500 - 16);
    near_("past the capsule's end", xr_ray_shape(&limb, wide, x, 2200), 2200);
    const float z[3] = {0, 0, 1}, along[3] = {500, 100, -300};
    near_("along the capsule's axis", xr_ray_shape(&limb, along, z, 2200), 180);
    const float inside[3] = {500, 100, 0};
    near_("inside a sphere", xr_ray_shape(&ball, inside, x, 2200), 2200);
    near_("inside a cylinder", xr_ray_shape(&post, inside, x, 2200), 2200);
    near_("inside a capsule", xr_ray_shape(&limb, inside, x, 2200), 2200);
    // the game's own test, with the colliders read in F402 / F300_1: the bird statue's save point and Link
    XrShot sh;
    const uint32_t statue_types = 0xfeb77dffu, statue_prm = 0x1010111u;   // (the statue the arrow and the pellets stopped on)
    for (uint32_t a = 0x45; a <= 0x5f; a++)
        if (xr_shot_of(a, &sh)) near_("the statue takes this shot", xr_shot_meets(sh.type, sh.prm, statue_types, statue_prm), 1);
    near_("the Bow shoots", xr_shot_of(0x45, &sh), 1), near_("an arrow", (float)sh.type, 0x2000);
    near_("the Slingshot shoots", xr_shot_of(0x46, &sh), 1), near_("a pellet", (float)sh.type, 0x80);
    near_("the Gust Bellows shoots nothing that stops", xr_shot_of(0x69, &sh), 0);
    near_("a target that is off", xr_shot_meets(0x2000, 0x20038bb, statue_types, statue_prm & ~1u), 0);
    near_("no group in common", xr_shot_meets(0x2000, 0x20038bb, statue_types, 0x41u), 0);
    near_("does not take arrows", xr_shot_meets(0x2000, 0x20038bb, 0x10048u, 0x111u), 0);
    printf("solid_ray: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
