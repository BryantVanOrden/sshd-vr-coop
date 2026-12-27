#include "sktx.h"
#include <string.h>

size_t sktx_level_bytes(const SktxInfo *i, uint32_t level) {
    uint32_t w = i->width >> level, h = i->height >> level;
    if (!w) w = 1;
    if (!h) h = 1;
    return (size_t)((w + i->bw - 1) / i->bw) * ((h + i->bh - 1) / i->bh) * 16;
}

static uint32_t u32le(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

bool sktx_parse(const uint8_t *d, size_t n, SktxInfo *o) {
    if (!d || n < SKTX_HEADER || memcmp(d, "SSTC", 4) || d[4] != 1 || d[5]) return false;
    SktxInfo i = {.codec = d[6], .srgb = d[7] & 1, .bw = d[8], .bh = d[9], .levels = d[10] | (uint32_t)d[11] << 8,
                  .width = u32le(d + 12), .height = u32le(d + 16), .bytes = u32le(d + 20)};
    bool square = i.bw == i.bh && (i.bw == 4 || i.bw == 5 || i.bw == 6 || i.bw == 8);
    if (i.codec == SKTX_ASTC ? !square : i.codec != SKTX_BC7 || i.bw != 4 || i.bh != 4) return false;
    if (!i.width || !i.height || i.width > 16384 || i.height > 16384 || !i.levels) return false;
    uint32_t full = 1;
    for (uint32_t m = i.width > i.height ? i.width : i.height; m > 1; m >>= 1) full++;
    if (i.levels > full) return false;
    uint64_t total = 0;
    for (uint32_t l = 0; l < i.levels; l++) total += sktx_level_bytes(&i, l);
    if (total != i.bytes || n - SKTX_HEADER != total) return false;
    *o = i;
    return true;
}
