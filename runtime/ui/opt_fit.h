// opt_fit.h - does a row's label / the tab bar / the hint line fit its cell? The arithmetic only (no ImGui), shared by the menu (option_rows.mm, menu.mm)
// and the unit test sshd/tests/test_menu_fit.c, which measures every label with the menu's font at the headset's size. Lengths in pixels of the layout.
#ifndef UI_OPT_FIT_H
#define UI_OPT_FIT_H
// The width left for a row's label. g = the menu's scale (font size / 34), value_w = the value's text width (0: none), toggle / arrows: what is drawn beside it.
static inline float opt_label_room(float row_w, float g, float font_px, float value_w, int toggle, int arrows) {
    float right = row_w - 18 * g;                                        // (the row's padding)
    if (toggle) right -= 36 * g + 10 * g;                                // the switch
    else if (arrows) right -= 2 * (font_px * 0.42f) + 2 * (font_px * 0.55f);   // the two arrows and their gaps
    right -= value_w;
    return right - (18 * g + 8 * g) - 10 * g;                            // (left padding, the selection's diamond, a gap before the value)
}
// The tab bar: the side padding each tab gets so that n labels of texts_w together fit avail (at most pad, at least 4); *font_scale < 1 when even that is too wide.
static inline float opt_tab_pad(float texts_w, int n, float spacing, float avail, float pad, float *font_scale) {
    float p = (avail - texts_w - n * spacing) / (2.0f * n) - 1.0f;
    if (p > pad) p = pad;
    *font_scale = 1.0f;
    if (p < 4.0f) p = 4.0f, *font_scale = (avail - n * (spacing + 2 * p + 2.0f)) / texts_w;
    if (*font_scale > 1.0f) *font_scale = 1.0f;
    return p;
}
#endif
