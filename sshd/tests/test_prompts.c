// Button prompts (runtime/nvn/prompt_scheme.h, prompt_icons.c): which scheme is chosen, which Touch picture stands for a Switch input, and that every Touch and
// Steam picture draws inside its texture and differs from what it must not be mistaken for. With an argument: writes the pictures there as a PPM sheet.
#include <stdio.h>
#include <string.h>

#include "../../runtime/nvn/prompt_scheme.h"
#include "../../runtime/nvn/prompt_icons.c"

static int fails;
#define CHECK(x) do { if (!(x)) printf("FAIL line %d: %s\n", __LINE__, #x), fails++; } while (0)

enum { N = 64 };
static float img[64][N * N * 4];
static int n_img;

static float *draw(int style, int label, int size) {
    static float small[N * N * 4];
    float *px = size == N ? img[n_img++ % 64] : small;
    memset(px, 0, sizeof small);
    prompt_icon(px, size, size, 0, 0, (float)size, (float)size, style, label, (int[4]){0}, false, false);
    float most = 0, edge = 0;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float a = px[(y * size + x) * 4 + 3];
            most = fmaxf(most, a);
            if (!x || !y || x == size - 1 || y == size - 1) edge = fmaxf(edge, a);
        }
    if (most < 0.9f || edge > 0.3f) printf("FAIL style %d label %d size %d: coverage %.2f, at the edge %.2f\n", style, label, size, most, edge), fails++;
    return px;
}

static float differ(const float *a, const float *b) {
    float d = 0;
    for (int i = 0; i < N * N * 4; i++) d += fabsf(a[i] - b[i]);
    return d;
}

int main(int argc, char **argv) {
    // the scheme
    CHECK(prompt_scheme(PROMPTS_AUTO, false, true, false, PAD_NINTENDO) == STYLE_TOUCH);
    CHECK(prompt_scheme(PROMPTS_XBOX, false, true, true, PAD_XBOX) == STYLE_TOUCH);       // in VR always
    CHECK(prompt_scheme(PROMPTS_XBOX, true, true, false, PAD_NINTENDO) == STYLE_XBOX);    // but a test override
    CHECK(prompt_scheme(PROMPTS_AUTO, false, false, false, PAD_NINTENDO) == STYLE_KEYBOARD);
    CHECK(prompt_scheme(PROMPTS_AUTO, false, false, true, PAD_NINTENDO) == STYLE_NINTENDO);
    CHECK(prompt_scheme(PROMPTS_AUTO, false, false, true, PAD_XBOX) == STYLE_XBOX);
    CHECK(prompt_scheme(PROMPTS_AUTO, false, false, true, PAD_PLAYSTATION) == STYLE_PS);
    CHECK(prompt_scheme(PROMPTS_AUTO, false, false, true, PAD_STEAM) == STYLE_STEAM);
    CHECK(prompt_scheme(PROMPTS_TOUCH, false, false, true, PAD_XBOX) == STYLE_TOUCH);
    CHECK(prompt_scheme(PROMPTS_STEAM, false, false, false, PAD_NINTENDO) == STYLE_STEAM);
    CHECK(prompt_family(PAD_NINTENDO, 0x28de, 0x1102) == PAD_STEAM);
    CHECK(prompt_family(PAD_XBOX, 0x28de, 0x11ff) == PAD_XBOX);
    CHECK(prompt_family(PAD_PLAYSTATION, 0x054c, 0x0ce6) == PAD_PLAYSTATION);
    // which Touch picture (runtime/xr/xr_controls.c)
    CHECK(prompt_touch_label(R_A, false) == R_A && prompt_touch_label(R_ZR, false) == R_ZR);
    CHECK(prompt_touch_label(R_X, false) == R_X && prompt_touch_label(R_X, true) == L_TOUCH_X);
    CHECK(prompt_touch_label(L_DUP, false) == L_ARM_UP && prompt_touch_label(L_DDOWN, false) == L_ARM_DOWN);
    CHECK(!prompt_touch_label(L_DLEFT, false) && !prompt_touch_label(L_DRIGHT, false) && !prompt_touch_label(L_DPAD, false));
    // the pictures
    static const int touch_labels[] = {R_A, R_B, R_Y, L_TOUCH_X, R_L, R_R, R_X, L_ARM_UP, R_ZL, R_ZR, R_PLUS, R_MINUS, L_LS, L_RS};
    const int nt = (int)(sizeof touch_labels / sizeof *touch_labels);
    float *t[16], *s[16];
    for (int i = 0; i < nt; i++) t[i] = draw(STYLE_TOUCH, touch_labels[i], N), draw(STYLE_TOUCH, touch_labels[i], 40);
    for (int i = 0; i < nt; i++)
        for (int j = i + 1; j < nt; j++)
            if (differ(t[i], t[j]) < 20) printf("FAIL Touch %d and %d look alike\n", touch_labels[i], touch_labels[j]), fails++;
    static const int steam_labels[] = {R_A, R_B, R_X, R_Y, R_L, R_R, R_ZL, R_ZR, R_PLUS, R_MINUS, L_LS, L_RS, L_ARM_UP, L_DPAD};
    for (int i = 0; i < 14; i++) s[i] = draw(STYLE_STEAM, steam_labels[i], N), draw(STYLE_STEAM, steam_labels[i], 40);
    CHECK(differ(s[4], draw(STYLE_XBOX, R_L, N)) > 20);   // L1, not LB
    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        const int cols = 8, rows = (n_img + cols - 1) / cols;
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", cols * N, rows * N);
            for (int y = 0; y < rows * N; y++)
                for (int x = 0; x < cols * N; x++) {
                    const int k = y / N * cols + x / N;
                    const float *p = k < n_img ? img[k] + ((y % N) * N + x % N) * 4 : NULL;
                    static const float bg[3] = {0.16f, 0.17f, 0.22f};
                    for (int c = 0; c < 3; c++) fputc((int)(sat(p ? p[c] + bg[c] * (1 - p[3]) : bg[c]) * 255), f);
                }
            fclose(f);
        }
    }
    // the last used device: a short hold, and a fixed setting or VR wins over it
    PromptUse use = {0};
    CHECK(prompt_use(&use, USE_NONE, 0) == USE_NONE);
    CHECK(prompt_use(&use, USE_PAD, 1000) == USE_PAD);
    CHECK(prompt_use(&use, USE_KEYS, 1200) == USE_PAD);      // too soon
    CHECK(prompt_use(&use, USE_PAD, 1600) == USE_PAD);
    CHECK(prompt_use(&use, USE_KEYS, 2200) == USE_PAD);      // the pad was just used
    CHECK(prompt_use(&use, USE_KEYS, 2400) == USE_KEYS);     // quiet for the hold: the keys take over
    CHECK(prompt_use(&use, USE_NONE, 9000) == USE_KEYS);
    CHECK(prompt_pad_in_use(true, USE_NONE) && prompt_pad_in_use(true, USE_PAD) && !prompt_pad_in_use(true, USE_KEYS) && !prompt_pad_in_use(false, USE_PAD));
    CHECK(prompt_steam_old(0x28de, 0x1142) && !prompt_steam_old(0x28de, 0x1205) && !prompt_steam_old(0x045e, 0x1102));
    CHECK(prompt_mouse_key(R_ZL, false, false) == 515 && prompt_mouse_key(R_A, false, false) == 0);
    CHECK(prompt_mouse_key(R_A, true, false) == 515 && prompt_mouse_key(R_A, false, true) == 514 && prompt_mouse_key(L_RS, false, false) == PROMPT_MOUSE_MOVE);
    printf(fails ? "test_prompts: %d FAILED\n" : "test_prompts: all passed\n", fails);
    return fails != 0;
}
