// The notes about the last starts (runtime/startnote.h) and the rotation they share with other recorders (runtime/rtnote.h). usage: test_start_note <scratch dir>
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#define chd(d) _chdir(d)
#else
#include <unistd.h>
#define chd(d) chdir(d)
#endif
#include "../../runtime/startnote.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) failed++, printf("FAILED line %d: %s\n", __LINE__, #c); } while (0)

static const char *read_file(const char *p) {
    static char buf[4096];
    FILE *f = fopen(p, "rb");
    if (!f) return "";
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    fclose(f);
    return buf;
}
static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}
static void put(const char *p, const char *text, size_t n) {
    FILE *f = fopen(p, "wb");
    fwrite(text, 1, n, f);
    fclose(f);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "startnote_scratch";
    char probe[1024];
    snprintf(probe, sizeof probe, "%s/x", dir);
    rtnote_mkparent(probe);
    if (chd(dir)) { printf("cannot enter %s\n", dir); return 1; }
    remove("start_notes.txt"), remove("start_notes.txt.1"), remove("start_notes.txt.2"), remove("start_notes.txt.3");
    StartNote s;
    char said[160] = "";
    CHECK(!startnote_begin(&s, "A", said, sizeof said));  // the first start ever
    startnote_step(&s, "sdl");
    startnote_step(&s, "window");
    startnote_step(&s, "window");
    CHECK(strstr(read_file("start_notes.txt"), "start, build A") && strstr(read_file("start_notes.txt"), "step launch at ") && strstr(read_file("start_notes.txt"), "step window at "));
    const char *w = strstr(read_file("start_notes.txt"), "step window");
    CHECK(w && !strstr(w + 1, "step window"));  // one line per step
    CHECK(startnote_begin(&s, "A", said, sizeof said));  // that start stopped at "window"
    CHECK(!strcmp(said, "the last start ended at step window"));
    CHECK(strstr(read_file("start_notes.txt"), said) && strstr(read_file("start_notes.txt.1"), "step window"));
    startnote_step(&s, "world");
    startnote_step(&s, "sdl");  // after the world nothing more is written
    CHECK(!strstr(read_file("start_notes.txt"), "step sdl"));
    CHECK(!startnote_begin(&s, "B", said, sizeof said));
    CHECK(!strstr(read_file("start_notes.txt"), "the last start"));
    startnote_step(&s, "stream");  // a headset on a host's game counts as arrived
    CHECK(!startnote_begin(&s, "C", said, sizeof said));
    // rotation: this start and the two before, never more
    CHECK(startnote_begin(&s, "D", NULL, 0));
    CHECK(exists("start_notes.txt") && exists("start_notes.txt.1") && exists("start_notes.txt.2") && !exists("start_notes.txt.3"));
    CHECK(strstr(read_file("start_notes.txt"), "build D") && strstr(read_file("start_notes.txt.1"), "build C") && strstr(read_file("start_notes.txt.2"), "build B"));
    // broken files: binary junk, an empty file, a huge line, a step line cut off
    static char junk[3000];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = (char)(i * 37 + 1);
    put("start_notes.txt", junk, sizeof junk);
    CHECK(!startnote_begin(&s, "E", said, sizeof said) && strstr(read_file("start_notes.txt"), "build E"));
    put("start_notes.txt", "", 0);
    CHECK(!startnote_begin(&s, "F", NULL, 0));
    memset(junk, 'x', sizeof junk);
    put("start_notes.txt", junk, sizeof junk);
    CHECK(!startnote_begin(&s, "G", NULL, 0));
    put("start_notes.txt", "t step window at 5 ms\nt step gp", 31);
    CHECK(startnote_begin(&s, "H", said, sizeof said) && !strcmp(said, "the last start ended at step window"));
    // the rotation alone, with a longer path whose folders do not exist yet
    rtnote_rotate("deep/er/report.txt", 2);
    put("deep/er/report.txt", "one", 3);
    rtnote_rotate("deep/er/report.txt", 2);
    put("deep/er/report.txt", "two", 3);
    rtnote_rotate("deep/er/report.txt", 2);
    CHECK(!exists("deep/er/report.txt") && !strcmp(read_file("deep/er/report.txt.1"), "two") && !exists("deep/er/report.txt.2"));
    printf("test_start_note: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
