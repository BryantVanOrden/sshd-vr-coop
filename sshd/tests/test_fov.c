// xr_fov.c: the vertical FOV the game camera needs to cover a requested h x v field at its own aspect.
#include <math.h>
#include <stdio.h>
#include "../../runtime/xr/xr_fov.h"
bool quality_game_fov(float *h, float *v) { *h = 0; *v = 0; return false; }  // (stub: no ini / env value)
void xr_fov_set_applied(float);
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main(void) {
    CHECK(xr_fov_game_fovy(16.0f / 9) == 0, "nothing requested -> 0");
    xr_fov_request(94, 99);  // the Quest 3 eye
    float f = xr_fov_game_fovy(16.0f / 9);
    CHECK(fabsf(f - 99.0f) < 0.05f, "94x99 at 16:9: vertical dominates, got %.3f", f);
    f = xr_fov_game_fovy(1.0f);  // a square-ish view: the horizontal 94 needs more than 99? tan(47)=1.072 < tan(49.5)=1.171 -> still 99
    CHECK(fabsf(f - 99.0f) < 0.05f, "94x99 at 1:1, got %.3f", f);
    xr_fov_request(120, 60);
    f = xr_fov_game_fovy(16.0f / 9);  // tan(60)/1.778 = 0.974 > tan(30) = 0.577 -> fovy = 2 atan(0.974) = 88.5
    CHECK(fabsf(f - 88.5f) < 0.1f, "120x60 at 16:9, got %.3f", f);
    xr_fov_request(0, 100);  // h unused
    f = xr_fov_game_fovy(16.0f / 9);
    CHECK(fabsf(f - 100.0f) < 0.05f, "0x100, got %.3f", f);
    xr_fov_request(5, 5);  // out of range: released
    CHECK(xr_fov_game_fovy(16.0f / 9) == 0, "bad request releases");
    xr_fov_request(94, 99);
    xr_fov_release();
    CHECK(xr_fov_game_fovy(16.0f / 9) == 0, "released");
    printf(fails ? "test_fov: %d FAILED\n" : "test_fov: all passed\n", fails);
    return fails != 0;
}
