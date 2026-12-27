// The Android movie player's picture helpers (runtime/hle/movie_yuv.h) on made-up pictures.
#include <stdio.h>
#include <stdlib.h>
#include "../../runtime/hle/movie_yuv.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void) {
    // a 12x8 picture in a decoder buffer with stride 32, slice height 12, cropped at (2, 2)
    enum { W = 12, H = 8, S = 32, SL = 12 };
    for (int semi = 0; semi < 2; semi++) {
        uint8_t src[S * SL * 3 / 2], y[W * H], u[W * H / 4], v[W * H / 4];
        memset(src, 0xEE, sizeof src);
        for (int r = 0; r < H; r++) for (int x = 0; x < W; x++) src[(r + 2) * S + x + 2] = (uint8_t)(r * 16 + x);
        for (int r = 0; r < H / 2; r++)
            for (int x = 0; x < W / 2; x++) {
                if (semi) src[S * SL + (r + 1) * S + 2 * x + 2] = (uint8_t)(100 + r * 8 + x), src[S * SL + (r + 1) * S + 2 * x + 3] = (uint8_t)(200 + r * 8 + x);
                else src[S * SL + (r + 1) * (S / 2) + x + 1] = (uint8_t)(100 + r * 8 + x), src[S * SL + (S / 2) * (SL / 2) + (r + 1) * (S / 2) + x + 1] = (uint8_t)(200 + r * 8 + x);
            }
        movie_to_i420(src, semi, S, SL, 2, 2, W, H, y, u, v);
        for (int r = 0; r < H; r++) for (int x = 0; x < W; x++) CHECK(y[r * W + x] == r * 16 + x);
        for (int r = 0; r < H / 2; r++)
            for (int x = 0; x < W / 2; x++) CHECK(u[r * W / 2 + x] == 100 + r * 8 + x && v[r * W / 2 + x] == 200 + r * 8 + x);
    }
    // limited-range BT.601: black, white, the three primaries (width 20: the vector loop and the tail on arm64)
    static const struct { uint8_t y, u, v; int r, g, b; } c[] = {
        {16, 128, 128, 0, 0, 0}, {235, 128, 128, 255, 255, 255}, {81, 90, 240, 255, 0, 0}, {145, 54, 34, 0, 255, 0}, {41, 240, 110, 0, 0, 255}};
    for (int i = 0; i < 5; i++) {
        uint8_t y[20 * 2], uv[20], out[20 * 4 * 2];
        memset(y, c[i].y, sizeof y);
        for (int x = 0; x < 10; x++) uv[2 * x] = c[i].u, uv[2 * x + 1] = c[i].v;
        movie_nv12_to_rgba(y, 20, uv, 20, 20, 2, out, 80);
        for (int p = 0; p < 40; p++)
            CHECK(abs(out[4 * p] - c[i].r) <= 3 && abs(out[4 * p + 1] - c[i].g) <= 3 && abs(out[4 * p + 2] - c[i].b) <= 3 && out[4 * p + 3] == 255);
    }
    printf(fails ? "test_movie_yuv: %d FAILED\n" : "test_movie_yuv: ok\n", fails);
    return fails != 0;
}
