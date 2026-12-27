/* The wiiking2.sav reader (stream/sshd_save.c): synthetic files of the real layout; and, if SSHD_TEST_SAVE names a real save, it is READ (never copied) as an extra check. */
#include "save_fixture.h"
#include <stdio.h>
#include <stdlib.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    CHECK(sshd_crc32("123456789", 9, 0) == 0xCBF43926u);   /* the standard CRC-32 check value */
    CHECK(sshd_crc32("6789", 4, sshd_crc32("12345", 5, 0)) == 0xCBF43926u);
    FxSlot s[4] = {{0}, {1, 3600, 1800000000, 3, 0x11}, {0}, {1, 120, 1800000500, 9, 0x22}};
    uint8_t *f = fx_make(43, s, 0x5A);
    SshdSave v;
    CHECK(sshd_save_parse(f, SSHD_SAVE_SIZE, &v) == 0 && v.version == 43);
    CHECK(!v.slot[0].used && v.slot[1].used && !v.slot[2].used && v.slot[3].used);
    CHECK(v.slot[1].play_ticks == 3600ull * SSHD_TICKS_PER_SEC && v.slot[1].saved_unix == 1800000000ull);
    CHECK(v.slot[3].play_ticks / SSHD_TICKS_PER_SEC == 120);
    for (int i = 0; i < 4; i++) CHECK(v.slot[i].checksum_ok && v.slot[i].uuid_copy_ok);
    CHECK(memcmp(v.slot[1].uuid, v.slot[3].uuid, 16) != 0);
    /* behaviour: a flipped byte inside a slot breaks exactly that slot's checksum; a flipped byte in the record too; the other data region is not covered */
    f[0x20 + 0x5000 + SSHD_SAVE_SLOT_STRIDE] ^= 1;
    sshd_save_parse(f, SSHD_SAVE_SIZE, &v);
    CHECK(v.slot[0].checksum_ok && !v.slot[1].checksum_ok && v.slot[2].checksum_ok && v.slot[3].checksum_ok);
    sshd_save_fix_crc(f, 1);
    f[0x1D9B0 + 3 * 0x118 + 5] ^= 1;
    sshd_save_parse(f, SSHD_SAVE_SIZE, &v);
    CHECK(v.slot[1].checksum_ok && !v.slot[3].checksum_ok && !v.slot[3].uuid_copy_ok);
    f[0x1D9B0 + 3 * 0x118 + 5] ^= 1;
    f[0x14F20 + 100] ^= 0xFF;   /* "other data": not covered */
    sshd_save_parse(f, SSHD_SAVE_SIZE, &v);
    CHECK(v.slot[0].checksum_ok && v.slot[1].checksum_ok && v.slot[2].checksum_ok && v.slot[3].checksum_ok);
    /* copy_slot: data + record + a fresh checksum, other slots untouched */
    uint8_t *g = fx_make(43, (FxSlot[4]){{1, 10, 1700000000, 5, 0x33}, {0}, {0}, {0}}, 0);
    CHECK(sshd_save_copy_slot(g, f, 3) == 0);
    SshdSave w;
    sshd_save_parse(g, SSHD_SAVE_SIZE, &w);
    CHECK(w.slot[3].used && w.slot[3].checksum_ok && w.slot[3].play_ticks == v.slot[3].play_ticks && !memcmp(w.slot[3].uuid, v.slot[3].uuid, 16));
    CHECK(w.slot[0].used && w.slot[0].checksum_ok && w.slot[0].play_ticks == 10ull * SSHD_TICKS_PER_SEC);
    CHECK(sshd_save_copy_slot(g, f, 4) != 0 && sshd_save_copy_slot(g, f, -1) != 0);
    /* rejects */
    CHECK(sshd_save_parse(f, SSHD_SAVE_SIZE - 1, &v) != 0);
    f[0] = 'X';
    CHECK(sshd_save_parse(f, SSHD_SAVE_SIZE, &v) != 0);
    free(f); free(g);
    /* a real save, read only: its path in SSHD_TEST_SAVE (skipped when unset) */
    const char *real = getenv("SSHD_TEST_SAVE");
    int seen = 0;
    FILE *fp = real && *real ? fopen(real, "rb") : NULL;
    if (fp) {
        uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE + 1);
        size_t n = fread(b, 1, SSHD_SAVE_SIZE + 1, fp);
        fclose(fp);
        SshdSave r;
        CHECK(sshd_save_parse(b, n, &r) == 0);
        if (n == SSHD_SAVE_SIZE) {
            seen++;
            for (int k = 0; k < 4; k++) CHECK(!r.slot[k].used || (r.slot[k].checksum_ok && r.slot[k].uuid_copy_ok));
        }
        free(b);
    }
    printf("test_sshd_save: %d checks, %d failed (%d real save(s) read)\n", checks, fails, seen);
    return fails ? 1 : 0;
}
