// On-screen texts for the controls in use: the game's message files get our words as they are read from the RomFS, and again in memory when the
// controls change. The words come from voices/prompts_en.dat (sshd/tools/prompts/make_text.py; LARECOMP_SSHD_PROMPT_TEXT=<file> or 0: off).
// Format and logic: prompt_text_core.h. Without the file nothing changes.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../nvn/prompt_icons.h"
#include "../platform.h"
#include "../rt.h"
#include "prompt_text.h"
#include "prompt_text_core.h"

extern bool romfs_find_file(const char *rel, int *out_fd, uint64_t *out_off, uint64_t *out_size);   // runtime/services/fs.c
extern int prompts_style_now(void);                                                                 // runtime/nvn/texpatch.c

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static PtRecord s_rec[PT_MAX_RECORDS];
static int s_records = -1;   // -1: not loaded yet
static int s_which = -1;     // what was put in last

static void load(void) {
    s_records = 0;
    const char *env = getenv("LARECOMP_SSHD_PROMPT_TEXT"), *dir = getenv("LARECOMP_SSHD_VOICES_DIR");
    if (env && !strcmp(env, "0")) return;
    char path[1024];
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else snprintf(path, sizeof path, "%s/prompts_en.dat", dir ? dir : "voices");
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t *data = NULL;
    long n = 0;
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && n < 8 << 20 && !fseek(f, 0, SEEK_SET) && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, f) != (size_t)n) n = 0;
    fclose(f);
    const int count = data && n > 0 ? pt_parse(data, (size_t)n, s_rec, PT_MAX_RECORDS) : -1;
    if (count < 0) {
        LOG("[prompts] %s: not a text pack\n", path);
        free(data);
        return;
    }
    s_records = count;   // (the records point into data: kept)
    for (int i = 0; i < count; i++) {
        uint64_t off = 0, size = 0;
        if (romfs_find_file(s_rec[i].path, NULL, &off, &size) && (uint64_t)s_rec[i].off + s_rec[i].len <= size) s_rec[i].abs = off + s_rec[i].off;
        else LOG("[prompts] %s: not in this game's files\n", s_rec[i].path);
    }
    LOG("[prompts] texts for the controls in use: %s (%d sections)\n", path, count);
}

static int wanted(void) { return prompts_style_now() == STYLE_TOUCH ? PT_TOUCH : PT_PAD; }

void prompt_text_read(uint64_t off, uint8_t *buf, uint64_t n) {
    pthread_mutex_lock(&s_lock);
    if (s_records < 0) load();
    if (s_records > 0) {
        if (s_which < 0) s_which = wanted();
        pt_read(s_rec, s_records, s_which, off, buf, n);
    }
    pthread_mutex_unlock(&s_lock);
}

void prompt_text_frame(void) {
    pthread_mutex_lock(&s_lock);
    if (s_records > 0) {
        const int which = wanted();
        if (which != s_which) {
            int again = 0, there = 0;
            s_which = which;
            for (int i = 0; i < s_records; i++)
                if (s_rec[i].placed) {
                    uint8_t *at = s_rec[i].placed;
                    there++;
                    plat_guest_write_begin((uint64_t)(uintptr_t)at, s_rec[i].len);
                    again += pt_rewrite(&s_rec[i], which);
                    plat_guest_write_end((uint64_t)(uintptr_t)at, s_rec[i].len);
                }
            LOG("[prompts] controls changed: %d of %d message sections rewritten in memory, the rest at their next load\n", again, there);
        }
    }
    pthread_mutex_unlock(&s_lock);
}
