// The tightrope balance assist (runtime/xr/xr_rope.h).
#include <math.h>
#include <stdio.h>
#include "../../runtime/xr/xr_rope.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

// `seconds` of 30 game updates a second; the game's roll is what we wrote last
static int16_t run(XrRope *s, float input, int16_t roll, float seconds) {
    for (int i = 0; i < (int)(seconds * 30.0f + 0.5f); i++) roll = xr_rope_step(s, input, roll, 1.0f / 30.0f);
    return roll;
}

int main(void) {
    {   // the pole
        const float l[3] = {-0.4f, -0.5f, 0}, level[3] = {0.4f, -0.5f, 0}, low[3] = {0.4f, -0.8f, 0}, high[3] = {0.4f, -0.2f, 0}, near[3] = {-0.3f, -0.9f, 0};
        const float bit[3] = {0.4f, -0.56f, 0};   // 4 deg
        CHECK(xr_rope_hands(l, level) == 0.0f && xr_rope_hands(l, bit) == 0.0f && xr_rope_hands(l, near) == 0.0f);
        CHECK(xr_rope_hands(l, low) > 0.4f && xr_rope_hands(l, high) < -0.4f);
        CHECK(fabsf(xr_rope_hands(l, low) + xr_rope_hands(l, high)) < 1e-5f);
        const float ahead_l[3] = {0, -0.5f, -0.4f}, ahead_r[3] = {0, -0.8f, 0.4f};   // turned a quarter round: the same
        CHECK(fabsf(xr_rope_hands(ahead_l, ahead_r) - xr_rope_hands(l, low)) < 1e-5f);
    }
    {   // no input: from a lean back to the middle, by itself
        XrRope s = {0};
        int16_t r = run(&s, 0.0f, 0x700, 2.0f);
        CHECK(r == 0 && !s.falling);
    }
    {   // an ordinary lean stays under the wobble, both ways, and never falls however long
        XrRope s = {0};
        int16_t r = run(&s, 0.8f, 0, 60.0f);
        CHECK(r > 0x400 && r <= XR_ROPE_LEAN && r < 0x71c && !s.falling);
        r = run(&s, -0.8f, r, 60.0f);
        CHECK(r < -0x400 && r >= -XR_ROPE_LEAN && !s.falling);
    }
    {   // far but short: no fall; far and long: the game's limit; letting go saves him
        XrRope s = {0};
        int16_t r = run(&s, 1.0f, 0, 0.5f);
        CHECK(!s.falling && r <= XR_ROPE_LEAN);
        r = run(&s, 0.0f, r, 0.5f);
        r = run(&s, 1.0f, r, 0.5f);
        CHECK(!s.falling);   // (two short ones do not add up)
        r = run(&s, -1.0f, r, 0.5f);
        CHECK(!s.falling);   // (nor one side and then the other)
        r = run(&s, -1.0f, r, 1.5f);
        CHECK(s.falling == -1 && r == -XR_ROPE_MAX);
        r = run(&s, 0.0f, r, 2.0f);
        CHECK(!s.falling && r == 0);
    }
    {   // a hit: the game's sudden roll is taken over and eased away, the small drift is not
        XrRope s = {0};
        int16_t r = run(&s, 0.0f, 0, 0.5f);
        CHECK(xr_rope_step(&s, 0.0f, (int16_t)(r + 100), 1.0f / 30.0f) == 0);
        const int16_t hit = xr_rope_step(&s, 0.0f, 0xe00, 1.0f / 30.0f);
        CHECK(hit > 0xa00 && hit < 0xe00);
        CHECK(run(&s, 0.0f, hit, 2.0f) == 0);
    }
    {   // the sway: none standing; walking it comes, stays under an ordinary lean, goes to both sides, and alone never drops him; the hands cancel it
        XrRope s = {0};
        int16_t r = 0, lo = 0, hi = 0;
        for (int i = 0; i < 30 * 60; i++) {
            xr_rope_sway(&s, true, 1.0f / 30.0f);
            r = xr_rope_step(&s, 0.0f, r, 1.0f / 30.0f);
            if (r < lo) lo = r;
            if (r > hi) hi = r;
        }
        CHECK(!s.falling && hi > 0x300 && lo < -0x300 && hi <= XR_ROPE_LEAN && lo >= -XR_ROPE_LEAN);
        XrRope t = {0};
        for (int i = 0; i < 300; i++) { xr_rope_sway(&t, false, 1.0f / 30.0f); CHECK(xr_rope_step(&t, 0.0f, 0, 1.0f / 30.0f) == 0); }
        XrRope u = {0};
        int16_t v = 0, worst = 0;
        for (int i = 0; i < 30 * 20; i++) {   // (hands that answer the sway)
            const float sw = xr_rope_sway(&u, true, 1.0f / 30.0f);
            v = xr_rope_step(&u, -sw, v, 1.0f / 30.0f);
            if (abs(v) > worst) worst = (int16_t)abs(v);
        }
        CHECK(worst < 0x60);
    }
    {   // the stick: roughly forward walks on, back goes back, sideways nothing; looking back along the rope turns it round
        bool back = false;
        int32_t x = 0, y = 32767;
        xr_rope_stick(&x, &y, 0.0f, &back);
        CHECK(x == 0 && y > 32000);
        x = 25000, y = 14000; xr_rope_stick(&x, &y, 0.3f, &back); CHECK(x == 0 && y > 28000);
        x = 32767, y = 0; xr_rope_stick(&x, &y, 0.0f, &back); CHECK(x == 0 && y == 0);
        x = 0, y = -32767; xr_rope_stick(&x, &y, 0.0f, &back); CHECK(y < -32000);
        x = 3000, y = 3000; xr_rope_stick(&x, &y, 0.0f, &back); CHECK(x == 0 && y == 0);
        x = 0, y = 32767; xr_rope_stick(&x, &y, 3.1f, &back); CHECK(back && y < -32000);
        x = 0, y = 32767; xr_rope_stick(&x, &y, 1.5f, &back); CHECK(back && y < 0);   // (stays until clearly forward again)
        x = 0, y = 32767; xr_rope_stick(&x, &y, -6.0f, &back); CHECK(!back && y > 0);
    }
    {   // a shake: three strokes back and forth; one push, or slow waving, is none
        XrShake s = {0};
        const float f[3] = {1.5f, 0, 0}, b[3] = {-1.5f, 0, 0}, slow[3] = {0.5f, 0, 0};
        CHECK(!xr_shake_step(&s, f, 1000000000ull) && !xr_shake_step(&s, f, 1050000000ull) && !xr_shake_step(&s, b, 1150000000ull) && xr_shake_step(&s, f, 1280000000ull));
        CHECK(!xr_shake_step(&s, b, 2000000000ull) && !xr_shake_step(&s, f, 2600000000ull) && !xr_shake_step(&s, b, 3200000000ull));
        CHECK(!xr_shake_step(&s, slow, 4000000000ull));
    }
    {   // the felt cue: nothing near the middle, on the side he tips to, stronger further out
        int hand = -1;
        CHECK(xr_rope_cue_amp(0, &hand) == 0.0f && xr_rope_cue_amp(0x100, &hand) == 0.0f);
        const float a = xr_rope_cue_amp(0x300, &hand); CHECK(a > 0 && hand == 1);
        CHECK(xr_rope_cue_amp(-0x600, &hand) > a && hand == 0);
    }
    CHECK(xr_rope_tp_bits("climb,hang,swim,crawl,rope") == 3 && xr_rope_tp_bits("tightrope") == 2 && xr_rope_tp_bits("swingrope,climb") == 1 && xr_rope_tp_bits("none") == 0);
    printf("test_xr_rope: %s\n", fails ? "FAILED" : "OK");
    return fails != 0;
}
