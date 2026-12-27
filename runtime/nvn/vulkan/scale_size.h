// The sizes of a render target at a render scale, and a copy region held inside its image. No Vulkan here: sshd/tests/test_render_scale.c.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// A guest size at render scale s: what the image is allocated at, and what a pass over it draws into.
static inline uint32_t vk_scaled_size(uint32_t v, float s) {
    uint32_t r = (uint32_t)lroundf((float)v * s);
    return r ? r : 1;
}

// The region x, y, *w x *h held inside an image of iw x ih (x, y not negative). False: nothing of it is inside.
static inline bool vk_fit_region(uint32_t iw, uint32_t ih, uint32_t x, uint32_t y, uint32_t *w, uint32_t *h) {
    if (x >= iw || y >= ih) return false;
    if (*w > iw - x) *w = iw - x;
    if (*h > ih - y) *h = ih - y;
    return true;
}

// The same for a buffer <-> image copy: row_length / image_height 0 mean "tightly packed by the region's own size", so they are set from the region BEFORE it is
// narrowed. Otherwise the rows of a narrowed copy would be read with the wrong stride (a skewed picture).
static inline bool vk_fit_copy(uint32_t iw, uint32_t ih, uint32_t x, uint32_t y, uint32_t *w, uint32_t *h, uint32_t *row_length, uint32_t *image_height) {
    if (!*row_length) *row_length = *w;
    if (!*image_height) *image_height = *h;
    return vk_fit_region(iw, ih, x, y, w, h);
}
