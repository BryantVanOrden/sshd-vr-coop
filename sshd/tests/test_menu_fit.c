/* test_menu_fit <menu.mm> <font.ttf>: every fixed row label of the menu fits its cell at the headset's size, the tab names fit the headset's bar, the hint fits its panel.
 * The layout is the headset's start menu (the narrower of the two): rows 600 units wide, text 36 units (runtime/ui/start_menu.mm, page SETTINGS), in 1/1080 of the screen. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"
#include "opt_fit.h"

#define ROW_W 600.0f
#define FONT 36.0f
#define TABS_W 1240.0f
#define PANEL_TEXT_W 540.0f

static stbtt_fontinfo F;
static float width(const char *s, float px, int upper) {   /* as ImGui: the font scaled to the pixel height, advances summed */
    const float k = stbtt_ScaleForPixelHeight(&F, px);
    float w = 0;
    for (; *s; s++) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&F, upper ? toupper((unsigned char)*s) : (unsigned char)*s, &adv, &lsb);
        w += adv * k;
    }
    return w;
}
static char *slurp(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) { printf("cannot read %s\n", p); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *b = (char *)calloc((size_t)n + 1, 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) exit(2);
    fclose(f);
    return b;
}
/* the widest entry of the string array called name (the last definition before at) */
static float choices_width(const char *src, const char *at, const char *name, size_t len) {
    char pat[80];
    snprintf(pat, sizeof pat, "%.*s[] = {", (int)len, name);
    const char *d = NULL, *s = src;
    while ((s = strstr(s, pat)) && s < at) d = s, s++;
    float best = 0;
    if (!d) return width("120 deg/s", FONT, 0);
    for (const char *q = strchr(d, '{'); *q && *q != '}'; q++)
        if (*q == '"') {
            const char *e = strchr(q + 1, '"');
            char b[96];
            snprintf(b, sizeof b, "%.*s", (int)(e - q - 1), q + 1);
            if (width(b, FONT, 0) > best) best = width(b, FONT, 0);
            q = e;
        }
    return best;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    char *src = slurp(argv[1]);
    static unsigned char *ttf;
    ttf = (unsigned char *)slurp(argv[2]);
    if (!stbtt_InitFont(&F, ttf, 0)) return 2;
    const float g = FONT / 34.0f;
    int checks = 0, fails = 0;
    static const char *const kinds[] = {"opt_toggle(\"", "opt_choice(\"", "opt_slider(\"", "opt_float(\"", "opt_int(\"", "opt_action(\"", "opt_button(\"", "opt_stepper(\"", "opt_value(\""};
    for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++)
        for (const char *s = src; (s = strstr(s, kinds[k])); s++) {
            const char *a = s + strlen(kinds[k]), *e = strchr(a, '"');
            char label[120];
            snprintf(label, sizeof label, "%.*s", (int)(e - a), a);
            int toggle = k == 0, arrows = k >= 1 && k <= 4;
            float vw = 0;
            if (toggle) vw = width("Off", FONT, 0);
            else if (k == 1) {   /* "label", &v, names, ... */
                const char *c = strchr(strchr(e, ',') + 1, ',');
                if (c) {
                    c++;
                    while (*c == ' ' || *c == '\n' || *c == '\r') c++;
                    size_t n = 0;
                    while (isalnum((unsigned char)c[n]) || c[n] == '_') n++;
                    vw = choices_width(src, s, c, n);
                }
            } else if (arrows) vw = width("120 deg/s", FONT, 0);
            const float need = width(label, FONT, 1), room = opt_label_room(ROW_W, g, FONT, vw, toggle, arrows);
            checks++;
            if (need > room) fails++, printf("  CUT: \"%s\" needs %.0f, has %.0f\n", label, need, room);
        }
    static const char *const tabs[] = {"VR", "VR controls", "Multiplayer", "Controls", "Video", "Audio", "Gameplay", "Cheats", "Quit"};
    float texts = 0, fs = 1;
    for (int i = 0; i < 9; i++) texts += width(tabs[i], FONT, 0);
    const float pad = opt_tab_pad(texts, 9, 4.8f, TABS_W, 16.8f, &fs);
    checks++;
    if (fs < 0.9f || texts * fs + 9 * (2 * pad + 4.8f) > TABS_W + 0.5f) fails++, printf("  tabs: %.0f of text, padding %.1f, font scale %.2f\n", texts, pad, fs);
    const float hint = width("A: choose   Stick left / right: change   B: back", FONT * 0.92f, 0);
    checks++;
    if (PANEL_TEXT_W / hint < 0.6f) fails++, printf("  hint: %.0f in %.0f\n", hint, PANEL_TEXT_W);
    printf("test_menu_fit: %d checks, %d failed (tab font scale %.2f, hint scale %.2f)\n", checks, fails, fs, hint > PANEL_TEXT_W ? PANEL_TEXT_W / hint : 1.0f);
    return fails || checks < 20 ? 1 : 0;
}
