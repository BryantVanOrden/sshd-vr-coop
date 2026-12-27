// What the last starts did, for the crashes nothing else records (the log is begun anew by the next start, a phone may have logcat switched off, the crash handler is
// installed only when the game threads start). start_notes.txt is this start, .1 and .2 the two before; one line per start step with the time:
//   YYYY-MM-DD 19:30:00 start, build YYYY-MM-DD 19:07:49
//   YYYY-MM-DD 19:30:00 step launch at 0 ms
//   ... sdl, window, gpu, pictures (a second of them), world (Link stands in a stage) or stream (a headset showing a host's game)
// and, when the start before did not get to the world, "the last start ended at step X". No names, no paths, nothing is sent.
#pragma once
#include <stdbool.h>
#include <time.h>
#include "rtnote.h"

#define STARTNOTE_FILE "start_notes.txt"
#define STARTNOTE_KEEP 3

typedef struct { double t0; bool done; char last[32]; } StartNote;

static inline double startnote_now(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static inline void startnote__when(char *buf, size_t n) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    if (!tm || !strftime(buf, n, "%Y-%m-%d %H:%M:%S", tm)) snprintf(buf, n, "?");
}

static inline void startnote_step(StartNote *s, const char *step) {
    if (s->done || !strcmp(s->last, step)) return;  // (after the world nothing more: the steps of an in-place reboot are not a start)
    char line[160], when[32];
    startnote__when(when, sizeof when);
    snprintf(line, sizeof line, "%s step %s at %lld ms", when, step, (long long)((startnote_now() - s->t0) * 1000));
    rtnote_append(STARTNOTE_FILE, line);
    snprintf(s->last, sizeof s->last, "%s", step);
    s->done = !strcmp(step, "world") || !strcmp(step, "stream");
}

// The last step the file's start reached; false: no file, or no step line in it (broken).
static inline bool startnote__last_step(const char *path, char step[32]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[256], s[32];
    bool found = false;
    for (int i = 0; i < 200 && fgets(line, sizeof line, f); i++) {
        const char *p = strstr(line, " step ");
        int end = 0;
        if (p && sscanf(p, " step %31[a-z] at %*d ms%n", s, &end) == 1 && end) snprintf(step, 32, "%s", s), found = true;
    }
    fclose(f);
    return found;
}

// true: the start before this one did not get to the world; `said` (may be NULL) gets the line.
static inline bool startnote_begin(StartNote *s, const char *build, char *said, size_t nsaid) {
    char step[32] = "", line[160], when[32];
    bool early = startnote__last_step(STARTNOTE_FILE, step) && strcmp(step, "world") && strcmp(step, "stream");
    rtnote_rotate(STARTNOTE_FILE, STARTNOTE_KEEP);
    s->t0 = startnote_now(), s->done = false, s->last[0] = 0;
    startnote__when(when, sizeof when);
    snprintf(line, sizeof line, "%s start, build %.60s", when, build);
    rtnote_append(STARTNOTE_FILE, line);
    if (early) {
        snprintf(line, sizeof line, "the last start ended at step %s", step);
        rtnote_append(STARTNOTE_FILE, line);
        if (said) snprintf(said, nsaid, "%s", line);
    }
    startnote_step(s, "launch");
    return early;
}
