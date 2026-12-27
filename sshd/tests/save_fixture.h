/* Synthetic wiiking2.sav builder for tests (the real layout of sshd/docs/save-format.md, made-up contents; no real save bytes). */
#ifndef SAVE_FIXTURE_H
#define SAVE_FIXTURE_H
#include "../stream/sshd_save.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int used; uint64_t secs, saved; uint8_t uuid_seed, fill; } FxSlot;
static void fx_put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint8_t *fx_make(uint32_t version, const FxSlot s[SSHD_SAVE_SLOTS], uint8_t other_fill) {
    uint8_t *f = (uint8_t *)calloc(1, SSHD_SAVE_SIZE);
    memcpy(f, "PROJ", 4);
    f[0x1C] = (uint8_t)version;
    memset(f + 0x14F20, other_fill, 0x8A90);
    for (int i = 0; i < SSHD_SAVE_SLOTS; i++) {
        uint8_t *d = f + SSHD_SAVE_HDR + (size_t)i * SSHD_SAVE_SLOT_STRIDE, *r = f + SSHD_SAVE_REC_OFF + (size_t)i * SSHD_SAVE_REC_SIZE;
        d[0x53AD] = s[i].used ? 0 : 1;
        if (s[i].used) {
            fx_put64(d, s[i].secs * SSHD_TICKS_PER_SEC);
            fx_put64(d + 8, s[i].saved);
            memset(d + 0x100, s[i].fill, 0x200);
            for (int k = 0; k < 16; k++) { r[k] = (uint8_t)(s[i].uuid_seed * 7 + k + 1); r[0x54 + k] = r[k]; }
        }
        sshd_save_fix_crc(f, i);
    }
    return f;
}
static inline int fx_write(const char *path, const uint8_t *b, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(b, 1, n, f);
    fclose(f);
    return w == n ? 0 : -1;
}
#endif
