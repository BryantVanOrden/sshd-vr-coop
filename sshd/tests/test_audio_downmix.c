// Unit test of runtime/services/audio_downmix.h ( SkywardRecomp 77f2a1b, MIT): the sink's stereo fold.
#include <math.h>
#include <stdio.h>
#include "../../runtime/services/audio_downmix.h"

static int fails;
#define NEAR(a, b) ((fabsf((a) - (b)) < 1e-3f))
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void) {
    float l, r, o[2];
    float mono[1] = {1000};
    audio_downmix(mono, 1, &l, &r);
    CHECK(NEAR(l, 707) && NEAR(r, 707));                        // mono: both ears, not the left only
    float st[2] = {100, -200};
    audio_downmix(st, 2, &l, &r);
    CHECK(NEAR(l, 100) && NEAR(r, -200));
    float c3[3] = {0, 0, 1000};
    audio_downmix(c3, 3, &l, &r);
    CHECK(NEAR(l, 707) && NEAR(r, 707));                        // a centre channel reaches both ears
    float c4[4] = {0, 0, 1000, 0};
    audio_downmix(c4, 4, &l, &r);
    CHECK(NEAR(l, 707) && NEAR(r, 0));                          // quad: BL to the left only
    float c5[5] = {0, 0, 0, 0, 1000};
    audio_downmix(c5, 5, &l, &r);
    CHECK(NEAR(l, 0) && NEAR(r, 707));
    float c6[6] = {1, 2, 1000, 1000, 1000, 0};
    audio_downmix(c6, 6, &l, &r);
    CHECK(NEAR(l, 1 + 707 + 251 + 707) && NEAR(r, 2 + 707 + 251));  // 5.1 as before
    audio_downmix(c6, 0, &l, &r);
    CHECK(l == 0 && r == 0);
    float loud[2] = {1e9f, -1e9f};
    audio_downmix_stereo(loud, 2, o);
    CHECK(o[0] == 1.f && o[1] == -1.f);                         // clamped
    printf(fails ? "test_audio_downmix: %d FAILED\n" : "test_audio_downmix: ok\n", fails);
    return fails != 0;
}
