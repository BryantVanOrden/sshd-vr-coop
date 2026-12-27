// Render-scale sizes (runtime/nvn/vulkan/scale_size.h): every step of the menu's "Internal resolution" (25 / 50 / 75 %, Match, Dynamic, 1x-4x) on the window sizes we
// run on, for every render-target size of the game. An image and the pass over it get the same size, mip levels stay in the image, and a copy region never leaves it.
#include <stdio.h>

#include "../../runtime/nvn/vulkan/scale_size.h"

static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { if (fails++ < 10) printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)

int main(void) {
    static const int win[][2] = {{320, 180}, {640, 360}, {1280, 720}, {1920, 1080}, {2340, 1080}, {2560, 1440}, {3840, 2160}};
    static const int tex[][2] = {{1920, 1080}, {1600, 900}, {1280, 720}, {960, 540}, {640, 360}, {480, 270}, {256, 144}, {33, 18}};
    float steps[64];
    for (unsigned w = 0; w < sizeof win / sizeof win[0]; w++) {
        float fit = fminf(win[w][0] / 1920.0f, win[w][1] / 1080.0f);
        int n = 0;
        steps[n++] = fit * 0.25f, steps[n++] = fit * 0.5f, steps[n++] = fit * 0.75f, steps[n++] = fit;
        for (int d = 10; d <= 20; d++) steps[n++] = fit * d / 20.0f;  // Dynamic: 0.5 .. 1 in 0.05 steps
        for (int x = 1; x <= 4; x++) steps[n++] = (float)x;
        for (int s = 0; s < n; s++)
            for (unsigned t = 0; t < sizeof tex / sizeof tex[0]; t++) {
                uint32_t gw = tex[t][0], gh = tex[t][1];
                uint32_t iw = vk_scaled_size(gw, steps[s]), ih = vk_scaled_size(gh, steps[s]);
                CHECK(iw >= 1 && ih >= 1);
                CHECK(fabsf((float)iw - gw * steps[s]) <= 1.0f && fabsf((float)ih - gh * steps[s]) <= 1.0f);
                // a region given in guest texels, not scaled: held inside every level
                for (int lv = 0; lv < 4; lv++) {
                    uint32_t lw = iw >> lv ? iw >> lv : 1, lh = ih >> lv ? ih >> lv : 1;
                    uint32_t cw = gw >> lv ? gw >> lv : 1, ch = gh >> lv ? gh >> lv : 1;
                    CHECK(vk_fit_region(lw, lh, 0, 0, &cw, &ch));
                    CHECK(cw <= lw && ch <= lh);
                }
                uint32_t cw = 8, ch = 8;
                CHECK(!vk_fit_region(iw, ih, iw, 0, &cw, &ch));
                // a tightly packed buffer copy (row length / image height 0): narrowed, it keeps the source's stride
                uint32_t bw = gw, bh = gh, rl = 0, bi = 0;
                CHECK(vk_fit_copy(iw, ih, 0, 0, &bw, &bh, &rl, &bi));
                CHECK(rl == gw && bi == gh && bw <= iw && bh <= ih);
                bw = gw, bh = gh, rl = gw + 16, bi = gh + 4;  // a stride that is given stays
                CHECK(vk_fit_copy(iw, ih, 0, 0, &bw, &bh, &rl, &bi) && rl == gw + 16 && bi == gh + 4);
            }
    }
    printf("render scale: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
