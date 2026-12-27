#include "sshd_save.h"
#include <string.h>

static uint32_t g_tab[256];
static int g_tab_ok;
static void tab_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_tab[i] = c;
    }
    g_tab_ok = 1;
}
uint32_t sshd_crc32(const void *data, size_t n, uint32_t prev) {
    if (!g_tab_ok) tab_init();
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = ~prev;
    while (n--) c = g_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static size_t slot_off(int s) { return SSHD_SAVE_HDR + (size_t)s * SSHD_SAVE_SLOT_STRIDE; }
static size_t rec_off(int s) { return SSHD_SAVE_REC_OFF + (size_t)s * SSHD_SAVE_REC_SIZE; }

uint32_t sshd_save_slot_crc(const uint8_t *f, int s) {
    static const uint8_t zeros[SSHD_SAVE_CRC_GAP];
    uint32_t c = sshd_crc32(f + slot_off(s), SSHD_SAVE_SLOT_DATA, 0);
    c = sshd_crc32(zeros, sizeof zeros, c);
    return sshd_crc32(f + rec_off(s), SSHD_SAVE_REC_SIZE, c);
}
void sshd_save_fix_crc(uint8_t *f, int s) { wr32(f + slot_off(s) + SSHD_SAVE_SLOT_DATA, sshd_save_slot_crc(f, s)); }

int sshd_save_parse(const uint8_t *f, size_t n, SshdSave *o) {
    memset(o, 0, sizeof *o);
    if (!f || n != SSHD_SAVE_SIZE || memcmp(f, "PROJ", 4) != 0) return -1;
    o->version = rd32(f + 0x1C);
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++) {
        SshdSaveSlot *t = &o->slot[s];
        const uint8_t *d = f + slot_off(s), *r = f + rec_off(s);
        t->play_ticks = rd64(d);
        t->saved_unix = rd64(d + 8);
        t->used = d[0x53AD] == 0;          /* SaveFile::new_file (decomp save_file.h): set on a new file, cleared by saving */
        t->stored_crc = rd32(d + SSHD_SAVE_SLOT_DATA);
        t->calc_crc = sshd_save_slot_crc(f, s);
        t->checksum_ok = t->stored_crc == t->calc_crc;
        memcpy(t->uuid, r, 16);
        t->counter = (uint16_t)(r[0x10] | r[0x11] << 8);
        t->uuid_copy_ok = memcmp(r, r + 0x54, 16) == 0;
    }
    return 0;
}
int sshd_save_copy_slot(uint8_t *dst, const uint8_t *src, int s) {
    if (!dst || !src || s < 0 || s >= SSHD_SAVE_SLOTS) return -1;
    memcpy(dst + slot_off(s), src + slot_off(s), SSHD_SAVE_SLOT_STRIDE);
    memcpy(dst + rec_off(s), src + rec_off(s), SSHD_SAVE_REC_SIZE);
    sshd_save_fix_crc(dst, s);
    return 0;
}
