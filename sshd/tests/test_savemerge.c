/* The SSHD save merge rule (stream/save_sync.c savemerge) on the REAL layout: one wiiking2.sav per save folder holds 3 game files + the autosave (slot 3), each with
 * its own CRC-32; merged per game file, checksums recomputed, nothing deleted, replaced files backed up. Synthetic saves only (tests/save_fixture.h).
 * Usage: test_savemerge <scratch dir> */
#include "../stream/save_sync.h"
#include "save_fixture.h"

#include <sys/stat.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static void quiet(const char *l) { (void)l; }
static char R[600];

static void put_sav(const char *side, const char *dir, const uint8_t *b) {
    char d[900], p[900];
    snprintf(d, sizeof d, "%s/%s/%s", R, side, dir);
    savefs_mkdirs(d);
    snprintf(p, sizeof p, "%s/wiiking2.sav", d);
    fx_write(p, b, SSHD_SAVE_SIZE);
}
static void put_txt(const char *side, const char *rel, const char *txt) {
    char p[900], d[900];
    snprintf(p, sizeof p, "%s/%s/%s", R, side, rel);
    snprintf(d, sizeof d, "%s", p);
    char *sl = strrchr(d, '/');
    if (sl) { *sl = 0; savefs_mkdirs(d); }
    fx_write(p, (const uint8_t *)txt, strlen(txt));
}
static int has_txt(const char *side, const char *rel, const char *want) {
    char p[900], b[128] = "";
    snprintf(p, sizeof p, "%s/%s/%s", R, side, rel);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    return !strcmp(b, want);
}
static uint8_t *get_sav(const char *side, const char *dir) {
    char p[900];
    snprintf(p, sizeof p, "%s/%s/%s/wiiking2.sav", R, side, dir);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE + 1);
    size_t n = fread(b, 1, SSHD_SAVE_SIZE + 1, f);
    fclose(f);
    if (n != SSHD_SAVE_SIZE) { free(b); return NULL; }
    return b;
}
static void fresh(const char *name, char *out, size_t cap) { snprintf(out, cap, "%s/%s", R, name); }

int main(int argc, char **argv) {
    snprintf(R, sizeof R, "%s", argc > 1 ? argv[1] : "merge_scratch");
    savesync_set_logger(quiet);
    char bk[800];
    fresh("backup", bk, sizeof bk);
    SaveMergeReport rep;
    SshdSave v;

    /* 1. the main case: every slot decided on its own */
    {
        FxSlot in[4] = {{1, 100, 1800000100, 1, 0x10}, {1, 900, 1800000900, 2, 0x20}, {1, 50, 1800000050, 3, 0x30}, {0}};
        FxSlot lo[4] = {{0}, {1, 400, 1800000400, 2, 0x21}, {1, 500, 1800000500, 3, 0x31}, {1, 700, 1800000700, 4, 0x41}};
        uint8_t *a = fx_make(43, in, 0xAA), *b = fx_make(43, lo, 0xBB);
        put_sav("from", "save_0", a); put_sav("to", "save_0", b);
        put_txt("from", "save_0/0.screenshot", "in-shot0"); put_txt("from", "save_0/1.screenshot", "in-shot1"); put_txt("from", "save_0/2.screenshot", "in-shot2");
        put_txt("to", "save_0/1.screenshot", "lo-shot1"); put_txt("to", "save_0/2.screenshot", "lo-shot2"); put_txt("to", "save_0/3.screenshot", "lo-shot3");
        put_txt("from", "save_0/skip.dat", "in-skip"); put_txt("to", "save_0/skip.dat", "lo-skip");
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from", R); snprintf(t, sizeof t, "%s/to", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0);
        CHECK(rep.taken == 2 && rep.kept == 2 && rep.same == 0 && rep.errors == 0 && rep.skipped == 0);   /* files 0 and 1 taken; file 2 and the local-only autosave kept */
        uint8_t *m = get_sav("to", "save_0");
        CHECK(m && sshd_save_parse(m, SSHD_SAVE_SIZE, &v) == 0);
        if (m) {
            CHECK(v.slot[0].used && v.slot[0].play_ticks / SSHD_TICKS_PER_SEC == 100);
            CHECK(v.slot[1].play_ticks / SSHD_TICKS_PER_SEC == 900);
            CHECK(v.slot[2].play_ticks / SSHD_TICKS_PER_SEC == 500);
            CHECK(v.slot[3].used && v.slot[3].play_ticks / SSHD_TICKS_PER_SEC == 700);      /* the slot only the local side has is never lost */
            for (int i = 0; i < 4; i++) CHECK(v.slot[i].checksum_ok);                        /* recomputed */
            CHECK(!memcmp(m + 0x14F20, b + 0x14F20, 0x8A90));                                /* the other data stays the local one */
            CHECK(!memcmp(m + 0x20 + 2 * SSHD_SAVE_SLOT_STRIDE, b + 0x20 + 2 * SSHD_SAVE_SLOT_STRIDE, SSHD_SAVE_SLOT_STRIDE));   /* a kept slot is byte for byte untouched */
            free(m);
        }
        CHECK(has_txt("to", "save_0/0.screenshot", "in-shot0") && has_txt("to", "save_0/1.screenshot", "in-shot1"));
        CHECK(has_txt("to", "save_0/2.screenshot", "lo-shot2") && has_txt("to", "save_0/3.screenshot", "lo-shot3"));
        CHECK(has_txt("to", "save_0/skip.dat", "lo-skip"));   /* mixed result: skip.dat stays local */
        SaveManifest bm;
        savefs_scan(bk, &bm);
        int bsav = 0, bshot = 0;
        for (int i = 0; i < bm.n; i++) { if (strstr(bm.e[i].path, "wiiking2.sav")) bsav++; if (strstr(bm.e[i].path, "1.screenshot")) bshot++; }
        CHECK(bsav == 1 && bshot == 1);   /* the replaced local files are in the backup tree */
        savefs_manifest_free(&bm);
        /* running it again changes nothing */
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.taken == 0 && rep.errors == 0);
        /* and the other direction brings the local-only autosave and file 2 back: both sides now hold the union */
        char ff[800], tt[800];
        snprintf(ff, sizeof ff, "%s/to", R); snprintf(tt, sizeof tt, "%s/from", R);
        CHECK(savemerge(ff, tt, bk, "back", &rep) == 0);
        uint8_t *m2 = get_sav("from", "save_0");
        CHECK(m2 && sshd_save_parse(m2, SSHD_SAVE_SIZE, &v) == 0);
        if (m2) {
            CHECK(v.slot[3].used && v.slot[3].play_ticks / SSHD_TICKS_PER_SEC == 700 && v.slot[2].play_ticks / SSHD_TICKS_PER_SEC == 500 && v.slot[1].play_ticks / SSHD_TICKS_PER_SEC == 900);
            for (int i = 0; i < 4; i++) CHECK(v.slot[i].checksum_ok);
            free(m2);
        }
        free(a); free(b);
    }
    /* 2. the local side has no wiiking2.sav: the whole incoming one arrives (all files, skip.dat, screenshots) */
    {
        FxSlot in[4] = {{0}, {0}, {0}, {1, 60, 1800000060, 7, 0x70}};
        uint8_t *a = fx_make(43, in, 0xCC);
        put_sav("from2", "save_0", a);
        put_txt("from2", "save_0/3.screenshot", "pic"); put_txt("from2", "save_0/skip.dat", "skip");
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from2", R); snprintf(t, sizeof t, "%s/to2", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.taken == 1);
        uint8_t *m = get_sav("to2", "save_0");
        CHECK(m && !memcmp(m, a, SSHD_SAVE_SIZE));
        CHECK(has_txt("to2", "save_0/3.screenshot", "pic") && has_txt("to2", "save_0/skip.dat", "skip"));
        free(m); free(a);
    }
    /* 3. header versions differ: nothing is mixed */
    {
        FxSlot in[4] = {{1, 999, 1800000999, 1, 0x10}, {0}, {0}, {0}};
        FxSlot lo[4] = {{0}, {0}, {0}, {1, 5, 1800000005, 2, 0x20}};
        uint8_t *a = fx_make(44, in, 1), *b = fx_make(43, lo, 2);
        put_sav("from3", "save_0", a); put_sav("to3", "save_0", b);
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from3", R); snprintf(t, sizeof t, "%s/to3", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.skipped == 1 && rep.taken == 0);
        uint8_t *m = get_sav("to3", "save_0");
        CHECK(m && !memcmp(m, b, SSHD_SAVE_SIZE));
        free(m); free(a); free(b);
    }
    /* 4. a corrupt incoming file never wins, even with more play time; an equal play time falls back to the later save time; identical is the same */
    {
        FxSlot in[4] = {{1, 900, 1800000900, 1, 0x10}, {1, 300, 1800000300, 2, 0x20}, {1, 300, 1800000300, 3, 0x30}, {0}};
        FxSlot lo[4] = {{1, 100, 1800000100, 1, 0x11}, {1, 300, 1800000200, 2, 0x21}, {1, 300, 1800000300, 3, 0x30}, {0}};
        uint8_t *a = fx_make(43, in, 1), *b = fx_make(43, lo, 1);
        a[0x20 + 0x300] ^= 0xFF;   /* file 0 of the incoming copy: bad checksum */
        put_sav("from4", "save_0", a); put_sav("to4", "save_0", b);
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from4", R); snprintf(t, sizeof t, "%s/to4", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.taken == 1 && rep.kept == 1 && rep.same == 1);
        uint8_t *m = get_sav("to4", "save_0");
        CHECK(m && sshd_save_parse(m, SSHD_SAVE_SIZE, &v) == 0);
        if (m) { CHECK(v.slot[0].play_ticks / SSHD_TICKS_PER_SEC == 100 && v.slot[0].checksum_ok); CHECK(v.slot[1].saved_unix == 1800000300ull); free(m); }
        free(a); free(b);
    }
    /* 5. two different games in the same slot: the longer one wins, the other is backed up, and it is reported as a conflict */
    {
        FxSlot in[4] = {{1, 2000, 1800002000, 5, 0x50}, {0}, {0}, {0}};
        FxSlot lo[4] = {{1, 1000, 1800001000, 6, 0x60}, {0}, {0}, {0}};
        uint8_t *a = fx_make(43, in, 1), *b = fx_make(43, lo, 1);
        put_sav("from5", "save_0", a); put_sav("to5", "save_0", b);
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from5", R); snprintf(t, sizeof t, "%s/to5", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.taken == 1 && rep.conflicts == 1);
        free(a); free(b);
    }
    /* 6. skip.dat follows a clean win; an all-zero incoming skip.dat never replaces real flags; option-like top files go by mtime and are never deleted */
    {
        FxSlot in[4] = {{1, 900, 1800000900, 1, 0x10}, {0}, {0}, {0}};
        FxSlot lo[4] = {{1, 100, 1800000100, 1, 0x10}, {0}, {0}, {0}};
        uint8_t *a = fx_make(43, in, 1), *b = fx_make(43, lo, 1);
        put_sav("from6", "save_0", a); put_sav("to6", "save_0", b);
        put_txt("from6", "save_0/skip.dat", "in-skip"); put_txt("to6", "save_0/skip.dat", "lo-skip");
        put_txt("to6", "option.sav", "local-only");
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/from6", R); snprintf(t, sizeof t, "%s/to6", R);
        CHECK(savemerge(f, t, bk, "test", &rep) == 0 && rep.taken == 1 && rep.kept == 0);
        CHECK(has_txt("to6", "save_0/skip.dat", "in-skip"));
        CHECK(has_txt("to6", "option.sav", "local-only"));
        free(a); free(b);
    }
    /* 7. savemerge_read_playtime / savemerge_score use the reader */
    {
        FxSlot s[4] = {{1, 30, 1800000030, 1, 1}, {1, 7200, 1800007200, 2, 2}, {0}, {1, 90, 1800000090, 3, 3}};
        uint8_t *a = fx_make(43, s, 0);
        uint32_t secs = 0;
        CHECK(savemerge_read_playtime(a, SSHD_SAVE_SIZE, &secs) == 0 && secs == 7200);
        CHECK(savemerge_read_playtime(a, 100, &secs) != 0);
        FxSlot none[4] = {{0}};
        uint8_t *e = fx_make(43, none, 0);
        CHECK(savemerge_read_playtime(e, SSHD_SAVE_SIZE, &secs) != 0);   /* nothing played */
        put_sav("sc", "save_0", a);
        char d[800];
        snprintf(d, sizeof d, "%s/sc/save_0", R);
        SaveScore sc;
        CHECK(savemerge_score(d, &sc) == 0 && sc.present && sc.have_playtime && sc.playtime == 7200 && sc.size == SSHD_SAVE_SIZE);
        snprintf(d, sizeof d, "%s/sc/none", R);
        CHECK(savemerge_score(d, &sc) != 0 && !sc.present);
        free(a); free(e);
    }
    /* the compute stores a headset's save while its game has a file of the working copy open (Windows refused to replace an open file: the upload was lost) */
    {
        put_txt("open-src", "save_0/skip.dat", "same-skip"); put_txt("open-dst", "save_0/skip.dat", "same-skip");
        put_txt("open-src", "save_0/wiiking2.sav", "new-save"); put_txt("open-dst", "save_0/wiiking2.sav", "old-save");
        char f[800], t[800], sk[900], buf[64] = "";
        snprintf(f, sizeof f, "%s/open-src", R); snprintf(t, sizeof t, "%s/open-dst", R);
        snprintf(sk, sizeof sk, "%s/save_0/skip.dat", t);
        FILE *rd = fopen(sk, "rb");
        CHECK(rd != NULL);
        int changed = 0;
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && changed);   /* an unchanged file that is open is left alone */
        CHECK(has_txt("open-dst", "save_0/wiiking2.sav", "new-save"));
        if (rd) { CHECK(fread(buf, 1, sizeof buf - 1, rd) == 9 && !strcmp(buf, "same-skip")); }   /* the reader is untouched */
        /* a file that did change and is still open: on Windows it cannot be replaced; the store must say so and leave the file whole, and work once it is closed */
        put_txt("open-src", "save_0/skip.dat", "next-skip");
        int rc = savefs_mirror(f, t, "", &changed);
#ifdef _WIN32
        CHECK(rc != 0 && has_txt("open-dst", "save_0/skip.dat", "same-skip"));
#else
        CHECK(rc == 0 && has_txt("open-dst", "save_0/skip.dat", "next-skip"));
#endif
        if (rd) fclose(rd);
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && has_txt("open-dst", "save_0/skip.dat", "next-skip"));
    }
    /* what may make a compute start its game again after a headset reconnects (Quest 3: the empty thumbnails the game makes at boot, which the
     * headset never gets, restarted it after every dropped link) */
    {
        char f[800], t[800];
        snprintf(f, sizeof f, "%s/m-src", R); snprintf(t, sizeof t, "%s/m-dst", R);
        put_txt("m-src", "save_0/wiiking2.sav", "the-save"); put_txt("m-dst", "save_0/wiiking2.sav", "the-save");
        put_txt("m-src", "save_0/0.screenshot", "thumb-headset"); put_txt("m-dst", "save_0/0.screenshot", "thumb-compute");
        put_txt("m-dst", "save_0/1.screenshot", ""); put_txt("m-dst", "save_0/2.screenshot", "");
        put_txt("m-src", "settings.ini", "a = 1"); put_txt("m-dst", "settings.ini", "a = 2");
        int changed = 1;
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && !changed);      /* same save, other thumbnail and settings: no restart */
        CHECK(has_txt("m-dst", "save_0/0.screenshot", "thumb-headset") && has_txt("m-dst", "settings.ini", "a = 1"));
        CHECK(has_txt("m-dst", "save_0/1.screenshot", ""));             /* (the game's empty thumbnail stays) */
        put_txt("m-src", "save_0/wiiking2.sav", "a-newer-save");
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && changed);       /* a newer save on the headset: restart */
        CHECK(has_txt("m-dst", "save_0/wiiking2.sav", "a-newer-save"));
        put_txt("m-src", "save_0/skip.dat", "skipped");
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && changed);       /* skip.dat with something in it: the game reads it */
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && !changed);
        char p[900];
        snprintf(p, sizeof p, "%s/m-dst/save_0/skip.dat", R);
        static const char zeros[160];
        FILE *z = fopen(p, "wb"); if (z) { fwrite(zeros, 1, sizeof zeros, z); fclose(z); }
        snprintf(p, sizeof p, "%s/m-src/save_0/skip.dat", R);
        remove(p);
        CHECK(savefs_mirror(f, t, "", &changed) == 0 && !changed);      /* a skip.dat of zeros against none: the same to the game */
    }
    printf("test_savemerge: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
