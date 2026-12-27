/* test_coop_join_save.c - the join-time save overlay on whole wiiking2.sav files (in memory and on disk): world from the host, personal kept, CRCs valid. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../coop/coop_join_save.h"
#include "../coop/sshd_flags.h"
#include "../stream/sshd_save.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t *slot(uint8_t *f, int s) { return f + SSHD_SAVE_HDR + (unsigned)s * SSHD_SAVE_SLOT_STRIDE; }
static void make(uint8_t *f, uint8_t fill, int used0, int used1) {
    memset(f, 0, SSHD_SAVE_SIZE);
    memcpy(f, "PROJ", 4);
    f[0x1C] = 43;
    for (int s = 0; s < 2; s++) {
        memset(slot(f, s), fill, SSHD_SAVE_SLOT_STRIDE);
        slot(f, s)[0x53AD] = (uint8_t)((s ? used1 : used0) ? 0 : 1);   /* new_file flag clear = used */
    }
    for (int s = 2; s < 4; s++) slot(f, s)[0x53AD] = 1;
    for (int s = 0; s < 4; s++) sshd_save_fix_crc(f, s);
}
int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    static uint8_t host[SSHD_SAVE_SIZE], guest[SSHD_SAVE_SIZE];
    make(host, 0xAA, 1, 1);
    make(guest, 0x55, 1, 0);
    int ch[4];
    CHECK(sshd_coop_join_world(guest, host, ch) == 2);
    CHECK(ch[0] == 1 && ch[1] == 2 && ch[2] == 0 && ch[3] == 0);
    SshdSave p;
    CHECK(sshd_save_parse(guest, SSHD_SAVE_SIZE, &p) == 0 && p.slot[0].checksum_ok && p.slot[1].checksum_ok);
    for (int i = 0; i < sshd_save_region_count; i++) {
        const SshdSaveRegion *r = &sshd_save_regions[i];
        CHECK(slot(guest, 0)[r->off] == (r->world ? 0xAA : 0x55));   /* game file 1: world from the host, items / chests mine */
    }
    CHECK(slot(guest, 0)[0x10] == 0x55);                             /* outside every region: mine (name / pouch / position live there) */
    CHECK(slot(guest, 1)[0x9e4] == 0xAA);                            /* game file 2: I had none: whole file from the host */
    CHECK(sshd_coop_join_world(guest, host, ch) == 2);              /* doing it again changes nothing more */
    static uint8_t junk[SSHD_SAVE_SIZE];
    CHECK(sshd_coop_join_world(junk, host, ch) == -1);
    /* on disk */
    char hp[600], gp[600], msg[300];
    snprintf(hp, sizeof hp, "%s/host.sav", dir), snprintf(gp, sizeof gp, "%s/guest.sav", dir);
    make(host, 0xAA, 1, 0), make(guest, 0x55, 1, 0);
    FILE *f = fopen(hp, "wb"); fwrite(host, 1, SSHD_SAVE_SIZE, f); fclose(f);
    f = fopen(gp, "wb"); fwrite(guest, 1, SSHD_SAVE_SIZE, f); fclose(f);
    CHECK(sshd_coop_join_save(hp, gp, msg, sizeof msg) == 0);
    printf("%s\n", msg);
    static uint8_t back[SSHD_SAVE_SIZE];
    f = fopen(gp, "rb"); CHECK(f && fread(back, 1, SSHD_SAVE_SIZE, f) == SSHD_SAVE_SIZE); if (f) fclose(f);
    CHECK(sshd_save_parse(back, SSHD_SAVE_SIZE, &p) == 0 && p.slot[0].checksum_ok);
    CHECK(slot(back, 0)[0x8e4] == 0xAA && slot(back, 0)[0x9e4] == 0x55);
    char bp[700];
    snprintf(bp, sizeof bp, "%s.before-join", gp);
    f = fopen(bp, "rb"); CHECK(f != NULL); if (f) { CHECK(fread(back, 1, SSHD_SAVE_SIZE, f) == SSHD_SAVE_SIZE && slot(back, 0)[0x8e4] == 0x55); fclose(f); }
    CHECK(sshd_coop_join_save("nonexistent.sav", gp, msg, sizeof msg) == -1);
    remove(hp), remove(gp), remove(bp);
    printf("test_coop_join_save: %d checks, %d failed\n", g_checks, g_fail);
    if (!g_fail) printf("test_coop_join_save: ok\n");
    return g_fail ? 1 : 0;
}
