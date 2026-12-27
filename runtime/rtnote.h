// Small notes the app keeps about itself (start notes: runtime/startnote.h; the stuck-scene recorder): write a line, keep the last few files. Plain C, no dependencies.
// Paths may be full or relative to the data root (the working directory). Missing parent folders are made (all levels). Nothing is ever sent anywhere.
#pragma once
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define rtnote__mkdir(d) _mkdir(d)
#else
#include <sys/stat.h>
#define rtnote__mkdir(d) mkdir(d, 0755)
#endif

static inline void rtnote_mkparent(const char *path) {
    char d[1024];
    snprintf(d, sizeof d, "%s", path);
    for (char *c = d + 1; *c; c++) {
        if (*c != '/' && *c != '\\') continue;
        char was = *c;
        *c = 0;
        rtnote__mkdir(d);
        *c = was;
    }
}

// Make room for a new file at `path`, keeping `keep` files in all: path -> path.1 -> ... -> path.<keep-1>; the oldest goes. Then fopen(path, "w") as usual.
static inline void rtnote_rotate(const char *path, int keep) {
    char from[1040], to[1040];
    rtnote_mkparent(path);
    for (int i = keep - 1; i >= 1; i--) {
        snprintf(to, sizeof to, "%s.%d", path, i);
        if (i > 1) snprintf(from, sizeof from, "%s.%d", path, i - 1);
        else snprintf(from, sizeof from, "%s", path);
        FILE *f = fopen(from, "rb");
        if (!f) continue;
        fclose(f);
        remove(to);  // (Windows' rename does not replace)
        rename(from, to);
    }
    if (keep <= 1) remove(path);
}

static inline void rtnote_append(const char *path, const char *line) {
    FILE *f = fopen(path, "ab");
    if (!f) return;
    fprintf(f, "%s\n", line);
    fclose(f);
}
