// See save_pick.h.
#include "save_pick.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static long long written(const char *base, const char *dir) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s/save_0/wiiking2.sav", base, dir);
    struct stat st;
    return !stat(p, &st) && st.st_size > 0 ? (long long)st.st_mtime : 0;
}

bool save_pick_offer(const char *base, long long *play_time, long long *save_time) {
    long long a = written(base, "save_play"), b = written(base, "save");
    if (play_time) *play_time = a;
    if (save_time) *save_time = b;
    return a > 0;
}

const char *save_pick_dir(const char *setting) { return setting && !strcmp(setting, "save_play") ? "save_play" : "save"; }
