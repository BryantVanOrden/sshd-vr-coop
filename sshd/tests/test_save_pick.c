// sshd/stream/save_pick.c on dummy folders: when the start screen asks about save_play, and what the stored answer means.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../stream/save_pick.h"
#ifdef _WIN32
#include <direct.h>
#define MK(p) _mkdir(p)
#else
#define MK(p) mkdir((p), 0755)
#endif
static int n, bad;
#define CHECK(c) do { n++; if (!(c)) bad++, printf("FAILED line %d: %s\n", __LINE__, #c); } while (0)
static void put(const char *base, const char *dir, const char *text) {
    char p[600];
    MK(base);
    snprintf(p, sizeof p, "%s/%s", base, dir), MK(p);
    snprintf(p, sizeof p, "%s/%s/save_0", base, dir), MK(p);
    snprintf(p, sizeof p, "%s/%s/save_0/wiiking2.sav", base, dir);
    remove(p);
    FILE *f = fopen(p, "wb");
    if (f) fputs(text, f), fclose(f);
}
int main(int argc, char **argv) {
    const char *base = argc > 1 ? argv[1] : "out/pick";
    long long a = -1, b = -1;
    MK(base);
    char p[600];
    snprintf(p, sizeof p, "%s/save_play/save_0/wiiking2.sav", base), remove(p);
    snprintf(p, sizeof p, "%s/save/save_0/wiiking2.sav", base), remove(p);
    CHECK(!save_pick_offer(base, &a, &b) && a == 0 && b == 0);      // a clean install: no question
    put(base, "save", "x");
    CHECK(!save_pick_offer(base, &a, &b) && b > 0);                 // only the normal folder: no question
    put(base, "save_play", "");
    CHECK(!save_pick_offer(base, &a, &b));                          // an empty file is not a save
    put(base, "save_play", "progress");
    CHECK(save_pick_offer(base, &a, &b) && a > 0 && b > 0);         // both: ask (whichever is newer: the dates are shown)
    CHECK(!strcmp(save_pick_dir("save_play"), "save_play"));
    CHECK(!strcmp(save_pick_dir(""), "save"));
    CHECK(!strcmp(save_pick_dir("save"), "save"));
    CHECK(!strcmp(save_pick_dir("../x"), "save"));                  // only the two known folders are ever followed
    printf("test_save_pick: %d checks, %d failed\n", n, bad);
    return bad ? 1 : 0;
}
