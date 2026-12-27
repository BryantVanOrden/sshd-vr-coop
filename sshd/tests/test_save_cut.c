/* A kill DURING a save store: the process is ended at every step of every store (a temporary file partly written, before the rename, after it, between two
 * files of one generation), and what is left is read back. Every file must be the whole previous one or the whole new one, the save must load (each game file
 * passes its CRC), and running the store again must finish it. Synthetic saves only (save_fixture.h). Usage: test_save_cut <scratch dir>
 * (the test starts itself: test_save_cut <dir> <operation> <step>). Not covered: power loss (needs the fsyncs, which a killed process cannot show). */
#include "../stream/save_sync.h"
#include "save_fixture.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void quiet(const char *l) { (void)l; }

static const char *const FILES[] = {"save_0/wiiking2.sav", "save_0/3.screenshot", "save_0/skip.dat", "player_settings.ini"};
#define NF 4

static void put(const char *root, const char *rel, const void *b, size_t n) {
    char p[900], d[900];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    snprintf(d, sizeof d, "%s", p);
    char *sl = strrchr(d, '/');
    *sl = 0;
    savefs_mkdirs(d);
    fx_write(p, (const uint8_t *)b, n);
}
static uint8_t *get(const char *root, const char *rel, size_t *n) {
    char p[900];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE + 1);
    *n = fread(b, 1, SSHD_SAVE_SIZE + 1, f);
    fclose(f);
    return b;
}
static void make_side(const char *root, int newer) {
    FxSlot s[SSHD_SAVE_SLOTS] = {{1, 1000, 5000, 1, 0x11}, {0}, {0}, {1, 1000, 5000, 1, 0x11}};
    if (newer) s[3].secs = 1600, s[3].saved = 9000, s[3].fill = 0x22;
    uint8_t *f = fx_make(43, s, 0xAA), *shot = (uint8_t *)malloc(70000);
    put(root, FILES[0], f, SSHD_SAVE_SIZE);
    memset(shot, newer ? 0x42 : 0x41, 70000);
    put(root, FILES[1], shot, 70000);
    put(root, FILES[2], newer ? "new-skip" : "old-skip", 8);
    put(root, FILES[3], newer ? "name=new\n" : "name=old\n", 9);
    free(f);
    free(shot);
}
/* <dir>/in: what arrives (newer); <dir>/out: the save it goes into (older) */
static void setup(const char *dir) {
    char in[700], out[700], base[700];
    snprintf(in, sizeof in, "%s/in", dir);
    snprintf(out, sizeof out, "%s/out", dir);
    snprintf(base, sizeof base, "%s/base.txt", dir);
    savefs_clear_files(dir);
    make_side(in, 1);
    make_side(out, 0);
    savesync_base_write(base, out);   /* what both sides last agreed on: the older one */
}
static int run_op(const char *dir, const char *op) {
    char in[700], out[700], base[700], bk[700];
    snprintf(in, sizeof in, "%s/in", dir);
    snprintf(out, sizeof out, "%s/out", dir);
    snprintf(base, sizeof base, "%s/base.txt", dir);
    snprintf(bk, sizeof bk, "%s/backup", dir);
    SaveApplyReport a;
    SaveMergeReport m;
    int changed;
    if (!strcmp(op, "apply")) return savesync_headset_apply(in, out, bk, base, SAVE_ASK, &a);   /* the headset's real save */
    if (!strcmp(op, "mirror")) return savefs_mirror(in, out, bk, &changed);                      /* the compute's working copy */
    return savemerge(in, out, bk, "test", &m);
}
/* every file of <dir>/out is the whole old or the whole new one; returns how many are new */
static int look(const char *dir, const char *old, const char *ref, const char *op, int step) {
    char out[700];
    snprintf(out, sizeof out, "%s/out", dir);
    int newer = 0;
    for (int i = 0; i < NF; i++) {
        size_t n = 0, no = 0, nr = 0;
        uint8_t *b = get(out, FILES[i], &n), *o = get(old, FILES[i], &no), *r = get(ref, FILES[i], &nr);
        int is_old = b && o && n == no && !memcmp(b, o, n), is_new = b && r && n == nr && !memcmp(b, r, n);
        CHECK(is_old || is_new, "%s step %d: %s is neither the previous nor the new file (%zu bytes)", op, step, FILES[i], n);
        if (is_new && !is_old) newer++;
        if (i == 0 && b) {
            SshdSave s;
            int ok = sshd_save_parse(b, n, &s) == 0;
            CHECK(ok && s.slot[0].used && s.slot[0].checksum_ok && s.slot[3].used && s.slot[3].checksum_ok, "%s step %d: the save does not load", op, step);
        }
        free(b), free(o), free(r);
    }
    return newer;
}

int main(int argc, char **argv) {
    savesync_set_logger(quiet);
    if (argc == 4) {   /* the child that gets cut */
        savefs_test_cut(atoi(argv[3]));
        return run_op(argv[1], argv[2]) ? 1 : 0;
    }
    if (argc != 2) return 2;
    const char *ops[] = {"apply", "mirror", "merge"};
    for (int k = 0; k < 3; k++) {
        char dir[600], ref[600], old[700], refout[700], cmd[1500];
        snprintf(dir, sizeof dir, "%s/%s", argv[1], ops[k]);
        snprintf(ref, sizeof ref, "%s/%s-ref", argv[1], ops[k]);
        setup(ref);
        snprintf(old, sizeof old, "%s/old", ref);
        make_side(old, 0);
        CHECK(run_op(ref, ops[k]) == 0, "%s: the uncut store fails", ops[k]);
        snprintf(refout, sizeof refout, "%s/out", ref);
        int step = 1, partial = 0, mixed = 0;
        for (; step < 200; step++) {
            setup(dir);
#ifdef _WIN32
            snprintf(cmd, sizeof cmd, "\"\"%s\" \"%s\" %s %d\"", argv[0], dir, ops[k], step);
#else
            snprintf(cmd, sizeof cmd, "\"%s\" \"%s\" %s %d", argv[0], dir, ops[k], step);
#endif
            int rc = system(cmd);
            if (rc == 0) break;   /* past the last step */
            int newer = look(dir, old, refout, ops[k], step);
            if (newer > 0) mixed++; else partial++;
            CHECK(run_op(dir, ops[k]) == 0, "%s step %d: the store does not finish when run again", ops[k], step);
            char out[700];
            snprintf(out, sizeof out, "%s/out", dir);
            for (int i = 0; i < NF; i++) {
                size_t n = 0, nr = 0;
                uint8_t *b = get(out, FILES[i], &n), *r = get(refout, FILES[i], &nr);
                CHECK(b && r && n == nr && !memcmp(b, r, n), "%s step %d: %s is not the new one after running again", ops[k], step, FILES[i]);
                free(b), free(r);
            }
        }
        printf("%s: cut at %d steps (%d with nothing replaced yet, %d with some files already new)\n", ops[k], step - 1, partial, mixed);
        CHECK(step > 5 && step < 200, "%s: %d steps", ops[k], step);
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
