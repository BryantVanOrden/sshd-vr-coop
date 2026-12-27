/* save_sync.c - see save_sync.h */
#define _GNU_SOURCE
#include "save_sync.h"
#include "net_shim.h"
#include "sha256.h"
#include "sshd_save.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <sys/utime.h>
#define FSEEK64 _fseeki64
#define PATHSEP '\\'
#define utimbuf_t struct _utimbuf
#define do_utime _utime
#else
#include <dirent.h>
#include <unistd.h>
#include <utime.h>
#define FSEEK64 fseeko
#define PATHSEP '/'
#define utimbuf_t struct utimbuf
#define do_utime utime
#endif

/* ============================================================ file system ============================================================ */
static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}
int savefs_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}
static int mk1(const char *p) {
#ifdef _WIN32
    return _mkdir(p);
#else
    return mkdir(p, 0775);
#endif
}
int savefs_mkdirs(const char *path) {
    char t[600];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof t) return -1;
    memcpy(t, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (t[i] == '/' || t[i] == '\\') {
            char c = t[i];
            t[i] = 0;
            if (!(i == 2 && t[1] == ':') && !is_dir(t) && mk1(t) != 0 && !is_dir(t)) return -1;
            t[i] = c;
        }
    }
    return is_dir(t) || mk1(t) == 0 || is_dir(t) ? 0 : -1;
}
static int mkdirs_of_file(const char *file) {
    char t[600];
    size_t n = strlen(file);
    if (n >= sizeof t) return -1;
    memcpy(t, file, n + 1);
    char *s = strrchr(t, '/');
    char *b = strrchr(t, '\\');
    if (b > s) s = b;
    if (!s) return 0;
    *s = 0;
    return savefs_mkdirs(t);
}
void savefs_stamp(char out[32]) {
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(out, 32, "%Y%m%d-%H%M%S", &tmv);
}
/* Test only (tests/test_save_cut.c): the process dies at the n-th step of a store, as a kill would, so that the test can look at what is left. 0: never. */
static int g_cut_at, g_cut_n;
void savefs_test_cut(int n) { g_cut_at = n; g_cut_n = 0; }
static void cut_point(void) {
    if (g_cut_at && ++g_cut_n == g_cut_at) { fflush(NULL); _exit(99); }
}
static int write_steps(FILE *f, const uint8_t *d, size_t n) {   /* in pieces, so that a cut can leave a partly written file */
    for (size_t at = 0; at < n; at += 16384) {
        size_t k = n - at < 16384 ? n - at : 16384;
        if (fwrite(d + at, 1, k, f) != k) return 0;
        cut_point();
    }
    return 1;
}
static int flush_disk(FILE *f) {   /* the bytes are on the storage before the file takes the old one's place */
    if (fflush(f) != 0) return -1;
#ifdef _WIN32
    return _commit(_fileno(f)) == 0 ? 0 : -1;
#else
    return fsync(fileno(f)) == 0 ? 0 : -1;
#endif
}
static int replace_file(const char *from, const char *to) {
#ifdef _WIN32
    /* ("headset save could not be stored (status 2)" twice on the PC duo: a file just written is often held a moment by another program
     * (the virus scanner, the search indexer) and MoveFileEx fails with a sharing violation. Retry for up to ~3 s, and log the Windows error if it still fails.) */
    for (int i = 0;; i++) {
        if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
        unsigned long err = GetLastError();
        if (i >= 30) { savesync_log("replace %s -> %s failed: Windows error %lu", from, to, err); return -1; }
        Sleep(100);
    }
#else
    return rename(from, to);
#endif
}
int savefs_rename_dir(const char *from, const char *to) {
    if (mkdirs_of_file(to) != 0) return -1;
#ifdef _WIN32
    return MoveFileExA(from, to, 0) ? 0 : -1;
#else
    return rename(from, to);
#endif
}
static int copy_file(const char *from, const char *to) {
    if (mkdirs_of_file(to) != 0) return -1;
    FILE *a = fopen(from, "rb"), *b = a ? fopen(to, "wb") : NULL;
    if (!a || !b) { if (a) fclose(a); if (b) fclose(b); return -1; }
    uint8_t buf[16384];
    size_t n;
    int rc = 0;
    cut_point();
    while ((n = fread(buf, 1, sizeof buf, a)) > 0) { if (fwrite(buf, 1, n, b) != n) { rc = -1; break; } cut_point(); }
    fclose(a);
    if (flush_disk(b) != 0) rc = -1;
    if (fclose(b) != 0) rc = -1;
    return rc;
}
/* Can THIS process read, write and replace everything under root? (A save the sync stored must stay usable by the game.) Changes no file: each one is
 * opened for update and closed; in each folder that holds one, a probe file is made, renamed over a second probe and removed. */
int savefs_check_access(const char *root, char *result, size_t cap) {
    SaveManifest m;
    savefs_scan(root, &m);
    int files = 0, bad = 0, dirs = 0;
    char last[800] = "?";
    for (int i = 0; i < m.n; i++) {
        char p[1500], d[800], a[1600], b[1600];
        snprintf(p, sizeof p, "%s/%s", root, m.e[i].path);
        FILE *f = fopen(p, "r+b");
        if (f) fclose(f), files++;
        else bad++, savesync_log("access: cannot open %s for reading and writing", p);
        snprintf(d, sizeof d, "%s", p);
        char *sl = strrchr(d, '/');
        if (sl) *sl = 0;
        if (!strcmp(d, last)) continue;
        snprintf(last, sizeof last, "%s", d);
        snprintf(a, sizeof a, "%s/.access-a.sync-tmp", d);
        snprintf(b, sizeof b, "%s/.access-b.sync-tmp", d);
        FILE *fa = fopen(a, "wb"), *fb = fopen(b, "wb");
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        if (fa && fb && replace_file(a, b) == 0) dirs++;
        else bad++, savesync_log("access: cannot replace a file in %s", d);
        remove(a), remove(b);
    }
    snprintf(result, cap, "access check of %s: %d file(s) readable and writable, files replaceable in %d folder(s), %d failure(s)", root, files, dirs, bad);
    savefs_manifest_free(&m);
    return bad;
}
int savefs_hash_file(const char *path, uint8_t sha[32], uint64_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    Sha256 s;
    sha256_init(&s);
    uint8_t buf[65536];
    size_t n;
    uint64_t total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) { sha256_update(&s, buf, n); total += n; }
    int bad = ferror(f);
    fclose(f);
    if (bad) return -1;
    sha256_final(&s, sha);
    if (size) *size = total;
    return 0;
}
int savefs_read_text(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    return 0;
}
int savefs_write_text(const char *path, const char *text) {
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (mkdirs_of_file(path) != 0) return -1;
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    size_t n = strlen(text);
    int rc = fwrite(text, 1, n, f) == n ? 0 : -1;
    if (fclose(f) != 0) rc = -1;
    return rc == 0 ? replace_file(tmp, path) : rc;
}

static int cmp_entry(const void *a, const void *b) { return strcmp(((const StreamSaveEntry *)a)->path, ((const StreamSaveEntry *)b)->path); }
static int scan_dir(const char *root, const char *rel, SaveManifest *m) {
    char dir[700];
    if (rel[0]) snprintf(dir, sizeof dir, "%s/%s", root, rel);
    else snprintf(dir, sizeof dir, "%s", root);
#ifdef _WIN32
    char pat[720];
    snprintf(pat, sizeof pat, "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        const char *name = fd.cFileName;
        int isd = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0; (void)isd;
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
#endif
        if (!strcmp(name, ".") || !strcmp(name, "..") || !strncmp(name, ".sync", 5)) goto next;
        {   /* the recovery journal of a save folder (save_journal.h) is this device's own business, never a save file */
            size_t ln = strlen(name);
            if ((ln > 8 && !strcmp(name + ln - 8, ".journal")) || (ln > 13 && !strcmp(name + ln - 13, ".journal.done")) || (ln > 9 && !strcmp(name + ln - 9, ".sync-tmp")) || (ln > 10 && !strcmp(name + ln - 10, ".merge-tmp"))) goto next;
        }
        {
            char r2[700], full[1500];
            if (rel[0]) snprintf(r2, sizeof r2, "%s/%s", rel, name);
            else snprintf(r2, sizeof r2, "%s", name);
            snprintf(full, sizeof full, "%s/%s", root, r2);
            struct stat st;
            if (stat(full, &st) != 0) goto next;
            if ((st.st_mode & S_IFMT) == S_IFDIR) {
                scan_dir(root, r2, m);
            } else if ((st.st_mode & S_IFMT) == S_IFREG && stream_save_path_ok(r2) && (uint64_t)st.st_size <= SAVE_MAX_FILE_BYTES && m->n < SAVE_MAX_FILES) {
                if (m->n == m->cap) {
                    m->cap = m->cap ? m->cap * 2 : 32;
                    m->e = (StreamSaveEntry *)realloc(m->e, sizeof(StreamSaveEntry) * (size_t)m->cap);
                }
                StreamSaveEntry *e = &m->e[m->n];
                memset(e, 0, sizeof *e);
                snprintf(e->path, sizeof e->path, "%s", r2);
                uint64_t sz = 0;
                if (savefs_hash_file(full, e->sha256, &sz) == 0) { e->size = sz; e->mtime = (uint64_t)st.st_mtime; m->n++; }
            }
        }
    next:;
#ifdef _WIN32
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    }
    closedir(d);
#endif
    return 0;
}
int savefs_scan(const char *root, SaveManifest *out) {
    memset(out, 0, sizeof *out);
    scan_dir(root, "", out);
    if (out->n > 1) qsort(out->e, (size_t)out->n, sizeof(StreamSaveEntry), cmp_entry);
    return 0;
}
void savefs_manifest_free(SaveManifest *m) { free(m->e); memset(m, 0, sizeof *m); }
int savefs_newest_mtime(const SaveManifest *m, uint64_t *mtime) {
    uint64_t best = 0;
    for (int i = 0; i < m->n; i++) if (m->e[i].mtime > best) best = m->e[i].mtime;
    *mtime = best;
    return m->n ? 0 : -1;
}
int savefs_copy_tree(const char *src, const char *dst) {
    SaveManifest m;
    savefs_scan(src, &m);
    int rc = 0;
    for (int i = 0; i < m.n; i++) {
        char a[1500], b[1500];
        snprintf(a, sizeof a, "%s/%s", src, m.e[i].path);
        snprintf(b, sizeof b, "%s/%s", dst, m.e[i].path);
        if (copy_file(a, b) != 0) rc = -1;
    }
    savefs_manifest_free(&m);
    return rc;
}

/* ============================================================ the newer rule (who wins) ============================================================ */
/* SSHD layout (real model, see sshd/docs/save-format.md): the sync root holds the game's save folders (save_N, N = the save-data TYPE, normally save_0).
 * ONE wiiking2.sav in such a folder holds all game files (3 files + the autosave) with a CRC-32 each. It is merged PER GAME FILE: a file only one side has is
 * taken, identical is the same, otherwise the higher play time wins, then the later save time, then the save counter; a tie keeps the local copy. The merged
 * wiiking2.sav is built from the local one with the winning files (data + record) copied in and their CRCs recomputed. Companions follow: N.screenshot goes with
 * file N; skip.dat goes with the overall winner (never merged byte-wise: its internal layout is not known). Other files: the later mtime wins. Nothing is deleted;
 * every replaced file goes to the backup folder first; wiiking2.sav is written last. */
static void (*g_logger)(const char *line);
void savesync_set_logger(void (*fn)(const char *line)) { g_logger = fn; }
#include <stdarg.h>
#include <stdio.h>
void savesync_log(const char *fmt, ...) {
    char t[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (g_logger) g_logger(t);
    else fprintf(stderr, "[savesync] %s\n", t);
}

int savemerge_read_playtime(const uint8_t *d, size_t n, uint32_t *out) {
    SshdSave s;
    if (sshd_save_parse(d, n, &s) != 0) return -1;
    uint64_t best = 0;
    int any = 0;
    for (int i = 0; i < SSHD_SAVE_SLOTS; i++)
        if (s.slot[i].used && s.slot[i].checksum_ok) { any = 1; if (s.slot[i].play_ticks > best) best = s.slot[i].play_ticks; }
    if (!any) return -1;
    best /= SSHD_TICKS_PER_SEC;
    *out = best > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)best;
    return 0;
}
static uint8_t *slurp(const char *p, size_t *n) {
    struct stat st;
    *n = 0;
    if (stat(p, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG || st.st_size < 1 || st.st_size > (off_t)(64u << 20)) return NULL;
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    size_t got = buf ? fread(buf, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    if (!buf || got != (size_t)st.st_size) { free(buf); return NULL; }
    *n = got;
    return buf;
}
int savemerge_score(const char *dir, SaveScore *o) {
    char p[1500];
    struct stat st;
    memset(o, 0, sizeof *o);
    snprintf(p, sizeof p, "%s/wiiking2.sav", dir);
    size_t got;
    uint8_t *buf = slurp(p, &got);
    if (!buf || stat(p, &st) != 0) { free(buf); return -1; }
    o->present = 1; o->size = (uint64_t)got; o->mtime = (uint64_t)st.st_mtime;
    Sha256 h;
    sha256_init(&h);
    sha256_update(&h, buf, got);
    sha256_final(&h, o->sha);
    o->have_playtime = savemerge_read_playtime(buf, got, &o->playtime) == 0;
    free(buf);
    return 0;
}
#define MTIME_TOLERANCE_S 2
int savemerge_compare_slot(const SshdSaveSlot *a, const SshdSaveSlot *b, char *why, size_t cap) {
    if (!a->used && !b->used) { snprintf(why, cap, "both empty"); return 0; }
    if (a->used && !b->used) {
        if (!a->checksum_ok) { snprintf(why, cap, "incoming file has a bad checksum, local is empty"); return 0; }
        snprintf(why, cap, "only the incoming side has this file"); return 1;
    }
    if (!a->used) { snprintf(why, cap, "only the local side has this file"); return -1; }
    if (a->checksum_ok != b->checksum_ok) {
        snprintf(why, cap, a->checksum_ok ? "local checksum is bad" : "incoming checksum is bad");
        return a->checksum_ok ? 1 : -1;
    }
    if (!a->checksum_ok) { snprintf(why, cap, "both checksums are bad"); return 0; }
    if (a->stored_crc == b->stored_crc && !memcmp(a->uuid, b->uuid, 16)) { snprintf(why, cap, "identical"); return 0; }
    if (a->play_ticks != b->play_ticks) {
        snprintf(why, cap, "play time %llu s vs %llu s", (unsigned long long)(a->play_ticks / SSHD_TICKS_PER_SEC), (unsigned long long)(b->play_ticks / SSHD_TICKS_PER_SEC));
        return a->play_ticks > b->play_ticks ? 1 : -1;
    }
    if (a->saved_unix != b->saved_unix) { snprintf(why, cap, "saved later (%llu vs %llu)", (unsigned long long)a->saved_unix, (unsigned long long)b->saved_unix); return a->saved_unix > b->saved_unix ? 1 : -1; }
    if (a->counter != b->counter) { snprintf(why, cap, "save counter %u vs %u", a->counter, b->counter); return a->counter > b->counter ? 1 : -1; }
    snprintf(why, cap, "different data but the same play time and save time: undecided");
    return 0;
}

/* Per-player folders on a compute: every headset (= every player: player 1's Quest 3, player 2's Quest 3S) has its OWN working copy, staging and backup folders,
 * named by the headset's device id, so one player's save can never be read, merged or sent back as the other's (kind: "work" | "stage" | "backup"). */
void savesync_player_dir(const char *base, const char *kind, uint64_t headset_id, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s/%016llx", base, kind, (unsigned long long)headset_id);
}

/* A copy that keeps the source's mtime, written beside the target and moved over it (a cut copy leaves the old file whole) */
int savefs_copy_file(const char *from, const char *to) {
    char tmp[1520];
    struct stat st;
    if (stat(from, &st) != 0) return -1;
    snprintf(tmp, sizeof tmp, "%s.sync-tmp", to);
    if (copy_file(from, tmp) != 0) { remove(tmp); return -1; }
    utimbuf_t ut;
    ut.actime = ut.modtime = st.st_mtime;
    do_utime(tmp, &ut);
    cut_point();
    if (replace_file(tmp, to) != 0) { remove(tmp); return -1; }
    cut_point();
    return 0;
}
/* the old file goes to <backup_root>/<stamp>/<rel>, or a numbered name when that one is taken (a second merge in the same second never overwrites a backup) */
static int backup_old(const char *old, const char *backup_root, const char *stamp, const char *rel) {
    if (!backup_root || !backup_root[0] || !savefs_exists(old)) return 0;
    char bk[1600];
    snprintf(bk, sizeof bk, "%s/%s/%s", backup_root, stamp, rel);
    for (int n = 1; savefs_exists(bk) && n < 1000; n++) snprintf(bk, sizeof bk, "%s/%s/%s.%d", backup_root, stamp, rel, n);
    return savefs_copy_file(old, bk);
}
static int is_game_data(const char *path) { size_t n = strlen(path); return n >= 12 && !strcmp(path + n - 12, "wiiking2.sav") && (n == 12 || path[n - 13] == '/'); }
static int dir_of(const char *path, char *dir, size_t cap) {   /* "save_0/wiiking2.sav" -> "save_0" ("" for a file at the top); 0 if too long */
    const char *sl = strrchr(path, '/');
    size_t n = sl ? (size_t)(sl - path) : 0;
    if (n >= cap) return 0;
    memcpy(dir, path, n);
    dir[n] = 0;
    return 1;
}
static int find_entry(const SaveManifest *m, const char *dir, const char *name) {
    char p[800];
    if (dir[0]) snprintf(p, sizeof p, "%s/%s", dir, name); else snprintf(p, sizeof p, "%s", name);
    for (int i = 0; i < m->n; i++) if (!strcmp(m->e[i].path, p)) return i;
    return -1;
}
static int all_zero(const char *path) {
    size_t n;
    uint8_t *b = slurp(path, &n);
    if (!b) return 1;
    int z = 1;
    for (size_t i = 0; i < n; i++) if (b[i]) { z = 0; break; }
    free(b);
    return z;
}
/* store one incoming file (backing up the one it replaces); 0 ok */
static int take_file(const char *fs0, const char *ts0, const char *rel, const char *backup_root, const char *stamp) {
    char src[1500], dst[1500];
    snprintf(src, sizeof src, "%s/%s", fs0, rel);
    snprintf(dst, sizeof dst, "%s/%s", ts0, rel);
    if (backup_old(dst, backup_root, stamp, rel) != 0 || mkdirs_of_file(dst) != 0 || savefs_copy_file(src, dst) != 0) return -1;
    return 0;
}

/* ---- the base: what both sides last agreed on ---------------------------------------------------------------------------------------- */
#define BASE_DIRS 4
typedef struct { int used; uint32_t crc; uint8_t uuid[16]; } BaseSlot;
typedef struct { char dir[64]; BaseSlot slot[SSHD_SAVE_SLOTS]; } BaseDir;
typedef struct { BaseDir d[BASE_DIRS]; int n; } Base;
typedef struct { Base base; int answer; SaveApplyReport *rep; } Rule;
static void base_load(const char *path, Base *b) {
    memset(b, 0, sizeof *b);
    FILE *f = path && path[0] ? fopen(path, "rb") : NULL;
    if (!f) return;
    char line[200], dir[64], hex[40];
    int slot, used;
    unsigned long crc;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%63s %d %d %lx %39s", dir, &slot, &used, &crc, hex) != 5 || slot < 0 || slot >= SSHD_SAVE_SLOTS || strlen(hex) != 32) continue;
        int i = 0;
        while (i < b->n && strcmp(b->d[i].dir, dir)) i++;
        if (i == b->n) { if (b->n == BASE_DIRS) continue; snprintf(b->d[b->n++].dir, sizeof b->d[0].dir, "%s", dir); }
        BaseSlot *s = &b->d[i].slot[slot];
        s->used = used; s->crc = (uint32_t)crc;
        for (int k = 0; k < 16; k++) { unsigned v = 0; sscanf(hex + 2 * k, "%2x", &v); s->uuid[k] = (uint8_t)v; }
    }
    fclose(f);
}
static void base_store(const char *path, const Base *b) {
    if (!path || !path[0]) return;
    char text[BASE_DIRS * SSHD_SAVE_SLOTS * 140 + 1];
    size_t n = 0;
    text[0] = 0;
    for (int i = 0; i < b->n; i++)
        for (int s = 0; s < SSHD_SAVE_SLOTS; s++) {
            const BaseSlot *x = &b->d[i].slot[s];
            n += (size_t)snprintf(text + n, sizeof text - n, "%s %d %d %08lx ", b->d[i].dir, s, x->used, (unsigned long)x->crc);
            for (int k = 0; k < 16; k++) n += (size_t)snprintf(text + n, sizeof text - n, "%02x", x->uuid[k]);
            n += (size_t)snprintf(text + n, sizeof text - n, "\n");
        }
    mkdirs_of_file(path);
    savefs_write_text(path, text);
}
static BaseDir *base_dir(Base *b, const char *dir, int make) {
    for (int i = 0; i < b->n; i++) if (!strcmp(b->d[i].dir, dir)) return &b->d[i];
    if (!make || b->n == BASE_DIRS) return NULL;
    BaseDir *d = &b->d[b->n++];
    memset(d, 0, sizeof *d);
    snprintf(d->dir, sizeof d->dir, "%s", dir);
    return d;
}
static void base_set(BaseSlot *b, const SshdSaveSlot *s) {
    memset(b, 0, sizeof *b);
    b->used = s->used;
    if (s->used) b->crc = s->stored_crc, memcpy(b->uuid, s->uuid, 16);
}
static int base_is(const BaseSlot *b, const SshdSaveSlot *s) { return b->used == s->used && (!s->used || (b->crc == s->stored_crc && !memcmp(b->uuid, s->uuid, 16))); }
/* the headset's decision for one game file: 1 take theirs, -1 keep mine, 0 the same on both, 2 held (ask) */
static int apply_decide(const BaseSlot *base, const SshdSaveSlot *in, const SshdSaveSlot *me, char *why, size_t cap) {
    if (!in->used && !me->used) { snprintf(why, cap, "both empty"); return 0; }
    if (in->used && me->used && in->stored_crc == me->stored_crc && !memcmp(in->uuid, me->uuid, 16) && me->checksum_ok) { snprintf(why, cap, "identical"); return 0; }
    if (!in->used) { snprintf(why, cap, "the compute has no such file (deletions do not travel)"); return -1; }
    if (!in->checksum_ok) { snprintf(why, cap, "the incoming checksum is bad"); return -1; }
    if (me->used && !me->checksum_ok) { snprintf(why, cap, "this headset's checksum is bad"); return 1; }
    if (base && base_is(base, in)) { snprintf(why, cap, "only this headset changed it"); return -1; }
    if (!me->used) {
        if (base && base->used) { snprintf(why, cap, "erased here and changed on the compute"); return 2; }
        snprintf(why, cap, "only the compute has this file"); return 1;
    }
    if (!base) { snprintf(why, cap, "they differ and there is no record of a last sync"); return 2; }
    if (!base_is(base, me)) { snprintf(why, cap, "both sides changed since the last sync"); return 2; }
    if (in->play_ticks < me->play_ticks || in->saved_unix < me->saved_unix) { snprintf(why, cap, "the incoming copy is %s", in->saved_unix < me->saved_unix ? "older" : "less far"); return 2; }
    snprintf(why, cap, "the compute's progress");
    return 1;
}
/* the file just written, read back: the same bytes, and every game file that came in carries a good checksum */
static int verify_written(const char *path, const uint8_t *want, size_t n, const int *take, const SshdSave *from) {
    size_t got;
    uint8_t *r = slurp(path, &got);
    SshdSave s;
    int ok = r && got == n && !memcmp(r, want, n) && sshd_save_parse(r, got, &s) == 0;
    for (int k = 0; ok && k < SSHD_SAVE_SLOTS; k++)
        if (take[k] && !(s.slot[k].used && s.slot[k].checksum_ok && s.slot[k].stored_crc == from->slot[k].stored_crc)) ok = 0;
    free(r);
    return ok;
}

/* One wiiking2.sav (folder `dir`, e.g. "save_0"): merged slot by slot. rule NULL: the newer rule; else the headset's apply rule. */
static void merge_one_sav(const SaveManifest *m, const char *fs0, const char *ts0, const char *dir, const char *backup_root, const char *stamp, const char *tag, SaveMergeReport *rep, Rule *rule) {
    char fp[1500], tp[1500], rel[800], why[200];
    const char *dn = dir[0] ? dir : ".";
    snprintf(rel, sizeof rel, "%s%swiiking2.sav", dir, dir[0] ? "/" : "");
    snprintf(fp, sizeof fp, "%s/%s", fs0, rel);
    snprintf(tp, sizeof tp, "%s/%s", ts0, rel);
    size_t na, nb;
    uint8_t *A = slurp(fp, &na), *B = slurp(tp, &nb), *M = NULL;
    SshdSave sa, sb;
    int taken_here = 0, kept_here = 0, decided = 0, store = 0;
    int take[SSHD_SAVE_SLOTS] = {0};
    if (!A || sshd_save_parse(A, na, &sa) != 0) { savesync_log("%s: %s: the incoming wiiking2.sav is not readable (size %zu): left alone", tag, dn, na); rep->skipped++; if (rule) rule->rep->errors++; goto done; }
    int have_local = B && sshd_save_parse(B, nb, &sb) == 0;
    if (!have_local) {
        if (B) savesync_log("%s: %s: the local wiiking2.sav is unreadable: replaced by the incoming one (old file backed up)", tag, dn);
        M = (uint8_t *)malloc(na); memcpy(M, A, na);
        int bad = 0;
        for (int s = 0; s < SSHD_SAVE_SLOTS; s++) if (sa.slot[s].used) { if (sa.slot[s].checksum_ok) { take[s] = 1; rep->taken++; taken_here++; } else bad++; }
        if (!taken_here && bad) { savesync_log("%s: %s: no game file of the incoming wiiking2.sav passes its checksum: nothing stored", tag, dn); rep->skipped++; if (rule) rule->rep->errors++; goto done; }
        store = 1; decided = 1;   /* (no game file in use at all: the file the game makes before its first save) */
        if (rule) {
            BaseDir *bd = base_dir(&rule->base, dn, 1);
            rule->rep->taken += taken_here;
            for (int s = 0; bd && s < SSHD_SAVE_SLOTS; s++) base_set(&bd->slot[s], &sa.slot[s]);
        }
    } else if (sa.version != sb.version) {
        savesync_log("%s: %s: save versions differ (incoming %u, local %u): not merged, local kept (mixing record layouts would corrupt it)", tag, dn, sa.version, sb.version);
        rep->skipped++;
        if (rule) rule->rep->errors++;
        goto done;
    } else {
        M = (uint8_t *)malloc(nb); memcpy(M, B, nb);
        BaseDir *bd = rule ? base_dir(&rule->base, dn, 0) : NULL;
        for (int s = 0; s < SSHD_SAVE_SLOTS && rule; s++) {
            int c = apply_decide(bd ? &bd->slot[s] : NULL, &sa.slot[s], &sb.slot[s], why, sizeof why);
            if (!sa.slot[s].used && !sb.slot[s].used) continue;
            decided = 1;
            if (c == 2 && rule->answer == SAVE_TAKE_THEIRS) c = 1;
            else if (c == 2 && rule->answer == SAVE_KEEP_MINE) c = -1;
            SaveApplyReport *a = rule->rep;
            if (c == 1) { sshd_save_copy_slot(M, A, s); take[s] = 1; rep->taken++; a->taken++; taken_here++; store = 1; savesync_log("%s: %s: file %d: TOOK the compute's copy (%s)", tag, dn, s, why); }
            else if (c == -1) { rep->kept++; a->kept++; kept_here++; savesync_log("%s: %s: file %d: KEPT this headset's copy (%s)", tag, dn, s, why); }
            else if (c == 2) {
                if (!a->held++) {
                    a->first_held = s;
                    a->mine_play_s = sb.slot[s].used ? sb.slot[s].play_ticks / SSHD_TICKS_PER_SEC : 0;
                    a->their_play_s = sa.slot[s].play_ticks / SSHD_TICKS_PER_SEC;
                    a->mine_unix = sb.slot[s].used ? sb.slot[s].saved_unix : 0;
                    a->their_unix = sa.slot[s].saved_unix;
                }
                kept_here++; savesync_log("%s: %s: file %d: HELD (%s): the player is asked", tag, dn, s, why);
            } else { rep->same++; a->same++; }
        }
        for (int s = 0; s < SSHD_SAVE_SLOTS && !rule; s++) {
            int c = savemerge_compare_slot(&sa.slot[s], &sb.slot[s], why, sizeof why);
            if (!sa.slot[s].used && !sb.slot[s].used) continue;
            decided = 1;
            if (c > 0) {
                if (sa.slot[s].used && sb.slot[s].used && memcmp(sa.slot[s].uuid, sb.slot[s].uuid, 16)) { rep->conflicts++; savesync_log("%s: %s: file %d: different save lineage on the two sides (conflict); loser is backed up", tag, dn, s); }
                sshd_save_copy_slot(M, A, s); take[s] = 1; rep->taken++; taken_here++; store = 1;
                savesync_log("%s: %s: file %d: TOOK the incoming copy (%s)", tag, dn, s, why);
            } else if (c < 0) { rep->kept++; kept_here++; savesync_log("%s: %s: file %d: KEPT the local copy (%s)", tag, dn, s, why); }
            else if (sa.slot[s].used && sb.slot[s].used && strcmp(why, "identical")) { rep->tied++; savesync_log("%s: %s: file %d: KEPT the local copy (%s)", tag, dn, s, why); }
            else { rep->same++; savesync_log("%s: %s: file %d: same on both sides", tag, dn, s); }
        }
    }
    if (!decided) goto done;
    /* companions first, wiiking2.sav last (a cut merge leaves the old save whole) */
    int ok = 1;
    for (int s = 0; s < SSHD_SAVE_SLOTS && ok; s++) {
        char nm[32];
        snprintf(nm, sizeof nm, "%d.screenshot", s);
        int i = find_entry(m, dir, nm);
        if (take[s] && i >= 0) { if (take_file(fs0, ts0, m->e[i].path, backup_root, stamp) != 0) ok = 0; else rep->files++; }
    }
    int si = find_entry(m, dir, "skip.dat");
    if (ok && si >= 0) {
        char sp[1500];
        snprintf(sp, sizeof sp, "%s/%s", ts0, m->e[si].path);
        int tk = 0;
        if (!savefs_exists(sp)) tk = 1;
        else {
            char ip[1500];
            snprintf(ip, sizeof ip, "%s/%s", fs0, m->e[si].path);
            if (all_zero(ip)) tk = 0;
            else if (all_zero(sp)) tk = 1;
            else { uint8_t h[32]; uint64_t sz; tk = !(savefs_hash_file(sp, h, &sz) == 0 && !memcmp(h, m->e[si].sha256, 32)) && taken_here > 0 && kept_here == 0; }
        }
        if (tk) { if (take_file(fs0, ts0, m->e[si].path, backup_root, stamp) != 0) ok = 0; else { rep->files++; savesync_log("%s: %s/skip.dat: TOOK the incoming file (it follows the winning side)", tag, dn); } }
    }
    if (ok && store) {
        char tmp[1520];
        snprintf(tmp, sizeof tmp, "%s.merge-tmp", tp);
        size_t outn = have_local ? nb : na;
        FILE *f = (backup_old(tp, backup_root, stamp, rel) == 0 && mkdirs_of_file(tp) == 0) ? fopen(tmp, "wb") : NULL;
        if (!f) ok = 0;
        else {
            ok = write_steps(f, M, outn) && flush_disk(f) == 0;
            ok = fclose(f) == 0 && ok;
            if (ok && !(ok = verify_written(tmp, M, outn, take, &sa))) savesync_log("%s: %s: the written file does not read back correctly: not used", tag, dn);
            cut_point();
            if (ok) ok = replace_file(tmp, tp) == 0;
            cut_point();
            if (!ok) remove(tmp);
        }
        if (ok) { rep->files++; savesync_log("%s: %s: wiiking2.sav stored (%d file(s) taken, checksums recomputed); the old one is in the backup folder", tag, dn, taken_here); }
    }
    if (!ok) { rep->errors++; if (rule) rule->rep->errors++; savesync_log("%s: %s: FAILED to store the merged save: the local copy is untouched or whole", tag, dn); }
    else if (rule && have_local) {   /* the base moves for the game files both sides now agree on */
        BaseDir *bd = base_dir(&rule->base, dn, 1);
        SshdSave sm;
        if (bd && sshd_save_parse(M, nb, &sm) == 0)
            for (int s = 0; s < SSHD_SAVE_SLOTS; s++)
                if (take[s] || (sa.slot[s].used == sm.slot[s].used && (!sm.slot[s].used || (sa.slot[s].stored_crc == sm.slot[s].stored_crc && !memcmp(sa.slot[s].uuid, sm.slot[s].uuid, 16))))) base_set(&bd->slot[s], &sm.slot[s]);
    }
done:
    free(A); free(B); free(M);
}

static int merge_tree(const char *from_root, const char *to_root, const char *backup_root, const char *tag, SaveMergeReport *rep, Rule *rule);
int savemerge(const char *from_root, const char *to_root, const char *backup_root, const char *tag, SaveMergeReport *rep) { return merge_tree(from_root, to_root, backup_root, tag, rep, NULL); }
int savesync_headset_apply(const char *from_root, const char *save_root, const char *backup_root, const char *base_file, int answer, SaveApplyReport *out) {
    Rule r;
    SaveApplyReport z;
    memset(&r, 0, sizeof r);
    r.rep = out ? out : &z;
    memset(r.rep, 0, sizeof *r.rep);
    r.answer = answer;
    base_load(base_file, &r.base);
    int rc = merge_tree(from_root, save_root, backup_root, "headset", NULL, &r);
    base_store(base_file, &r.base);
    return rc || r.rep->errors ? -1 : 0;
}
void savesync_base_write(const char *base_file, const char *save_root) {
    Base b;
    memset(&b, 0, sizeof b);
    SaveManifest m;
    savefs_scan(save_root, &m);
    for (int i = 0; i < m.n; i++) {
        char dir[800], p[1500];
        if (!is_game_data(m.e[i].path) || !dir_of(m.e[i].path, dir, sizeof dir)) continue;
        snprintf(p, sizeof p, "%s/%s", save_root, m.e[i].path);
        size_t n;
        uint8_t *d = slurp(p, &n);
        SshdSave s;
        BaseDir *bd = d && sshd_save_parse(d, n, &s) == 0 ? base_dir(&b, dir[0] ? dir : ".", 1) : NULL;
        for (int k = 0; bd && k < SSHD_SAVE_SLOTS; k++) base_set(&bd->slot[k], &s.slot[k]);
        free(d);
    }
    savefs_manifest_free(&m);
    base_store(base_file, &b);
}
static void walk_clear(const char *root) {
    SaveManifest m;
    savefs_scan(root, &m);
    for (int i = 0; i < m.n; i++) {
        char p[1500];
        snprintf(p, sizeof p, "%s/%s", root, m.e[i].path);
        remove(p);
    }
    savefs_manifest_free(&m);
}
void savefs_clear_files(const char *root) { walk_clear(root); }
/* A file the game reads back: only a difference in one of these may make a compute start its game again. Thumbnails (N.screenshot, also the empty ones the
 * game makes at boot, which a headset never gets), settings and marks are copied quietly. */
static int game_reads(const char *path) {
    const char *sl = strrchr(path, '/');
    return sl && (!strcmp(sl + 1, "wiiking2.sav") || !strcmp(sl + 1, "skip.dat"));
}
/* does `a` (below ra) say something to the game that `b`'s side (NULL: the file is not there) does not? a skip.dat of zeros says what no skip.dat says */
static int game_differs(const char *ra, const StreamSaveEntry *a, const StreamSaveEntry *b) {
    if (b) return memcmp(a->sha256, b->sha256, 32) != 0;
    if (strcmp(strrchr(a->path, '/') + 1, "skip.dat")) return 1;
    char p[1500];
    snprintf(p, sizeof p, "%s/%s", ra, a->path);
    return !all_zero(p);
}
int savefs_mirror(const char *src, const char *dst, const char *archive_dir, int *changed) {
    SaveManifest s, d;
    savefs_scan(src, &s);
    savefs_scan(dst, &d);
    int diff = 0, rc = 0, game = 0;
    for (int i = 0; i < s.n && !diff; i++) {
        int k = 0;
        while (k < d.n && strcmp(d.e[k].path, s.e[i].path)) k++;
        diff = k == d.n || memcmp(d.e[k].sha256, s.e[i].sha256, 32) != 0;
    }
    if (d.n > s.n) diff = 1;
    for (int k = 0; k < d.n && !diff; k++) {
        int i = 0;
        while (i < s.n && strcmp(d.e[k].path, s.e[i].path)) i++;
        diff = i == s.n;
    }
    for (int i = 0; i < s.n && !game; i++) {
        if (!game_reads(s.e[i].path)) continue;
        int k = 0;
        while (k < d.n && strcmp(d.e[k].path, s.e[i].path)) k++;
        game = game_differs(src, &s.e[i], k < d.n ? &d.e[k] : NULL);
    }
    for (int k = 0; k < d.n && !game; k++) {
        if (!game_reads(d.e[k].path)) continue;
        int i = 0;
        while (i < s.n && strcmp(d.e[k].path, s.e[i].path)) i++;
        if (i == s.n) game = game_differs(dst, &d.e[k], NULL);
    }
    if (changed) *changed = game;
    if (game && d.n && archive_dir && archive_dir[0]) rc = savefs_copy_tree(dst, archive_dir);
    for (int i = 0; diff && !rc && i < s.n; i++) {
        char a[1500], b[1500];
        snprintf(a, sizeof a, "%s/%s", src, s.e[i].path);
        snprintf(b, sizeof b, "%s/%s", dst, s.e[i].path);
        int k = 0;
        while (k < d.n && strcmp(d.e[k].path, s.e[i].path)) k++;
        if (k < d.n && !memcmp(d.e[k].sha256, s.e[i].sha256, 32)) continue;   /* (already there: a game may have it open, and Windows does not replace an open file) */
        if (mkdirs_of_file(b) != 0 || savefs_copy_file(a, b) != 0) rc = -1;
    }
    for (int k = 0; diff && !rc && archive_dir && archive_dir[0] && k < d.n; k++) {
        int i = 0;
        while (i < s.n && strcmp(d.e[k].path, s.e[i].path)) i++;
        if (i < s.n) continue;
        size_t ln = strlen(d.e[k].path);
        if (!d.e[k].size && ln > 11 && !strcmp(d.e[k].path + ln - 11, ".screenshot")) continue;   /* (the game made it and may count on it) */
        char b[1500];
        snprintf(b, sizeof b, "%s/%s", dst, d.e[k].path);
        remove(b);
    }
    savefs_manifest_free(&s);
    savefs_manifest_free(&d);
    return rc;
}
static int merge_tree(const char *from_root, const char *to_root, const char *backup_root, const char *tag, SaveMergeReport *rep, Rule *rule) {
    SaveMergeReport z;
    if (!rep) rep = &z;
    memset(rep, 0, sizeof *rep);
    char fs0[1000], ts0[1000], stamp[32];
    snprintf(fs0, sizeof fs0, "%s", from_root);
    snprintf(ts0, sizeof ts0, "%s", to_root);
    savefs_stamp(stamp);
    SaveManifest m;
    savefs_scan(fs0, &m);
    if (m.n == 0) { savesync_log("%s: nothing to merge from %s", tag, from_root); savefs_manifest_free(&m); return 0; }
    /* every folder that holds a wiiking2.sav: merged per game file (slot). `handled` marks the files that belong to such a folder (screenshots, skip.dat). */
    uint8_t *handled = (uint8_t *)calloc((size_t)m.n, 1);
    for (int i = 0; i < m.n; i++) {
        char dir[800];
        if (!is_game_data(m.e[i].path) || !dir_of(m.e[i].path, dir, sizeof dir)) continue;
        handled[i] = 1;
        merge_one_sav(&m, fs0, ts0, dir, backup_root, stamp, tag, rep, rule);
        for (int k = 0; k < SSHD_SAVE_SLOTS; k++) { char nm[32]; snprintf(nm, sizeof nm, "%d.screenshot", k); int j = find_entry(&m, dir, nm); if (j >= 0) handled[j] = 1; }
        int j = find_entry(&m, dir, "skip.dat");
        if (j >= 0) handled[j] = 1;
    }
    /* everything else (option files, files in folders without a wiiking2.sav): the later one wins, a missing one is taken */
    for (int i = 0; i < m.n; i++) {
        if (handled[i] || !strcmp(m.e[i].path, SAVE_OWNER_FILE)) continue;   /* (the owner mark is checked, never merged) */
        char src[1500], dst[1500];
        snprintf(src, sizeof src, "%s/%s", fs0, m.e[i].path);
        snprintf(dst, sizeof dst, "%s/%s", ts0, m.e[i].path);
        struct stat st;
        int take = 0;
        if (stat(dst, &st) != 0) take = 1;
        else {
            uint8_t h[32];
            uint64_t sz;
            if (savefs_hash_file(dst, h, &sz) == 0 && !memcmp(h, m.e[i].sha256, 32)) continue;
            take = m.e[i].mtime > (uint64_t)st.st_mtime + MTIME_TOLERANCE_S;
        }
        if (!take) { savesync_log("%s: %s: KEPT the local copy (not older)", tag, m.e[i].path); continue; }
        if (take_file(fs0, ts0, m.e[i].path, backup_root, stamp) != 0) { rep->errors++; savesync_log("%s: %s: FAILED to store", tag, m.e[i].path); }
        else { rep->files++; rep->top_taken++; savesync_log("%s: %s: TOOK the incoming file", tag, m.e[i].path); }
    }
    free(handled);
    savefs_manifest_free(&m);
    return rep->errors ? -1 : 0;
}

/* ============================================================ the engine ============================================================= */
#define TX_SLOTS 4
#define WINDOW 8
typedef struct {
    int used, done, gets, resends;
    uint32_t id, gen;
    uint8_t role, reason;
    char root[480];
    SaveManifest m;
    uint64_t last_ms;
} Tx;

typedef struct {
    int active, planned, failed_status;
    uint32_t id, gen;
    uint8_t role, reason;
    int parts, got_parts, total;
    uint8_t *part_seen;
    StreamSaveEntry *e;
    int *filled;                     /* entry slot written */
    int *need, nneed, cur;           /* indexes of entries to transfer; the one in progress */
    int stored, same;
    char stamp[32];
    /* the file in progress */
    FILE *f;
    char partpath[600], havepath[600];
    uint64_t size;
    uint32_t nchunks, ncomplete, contig;
    uint8_t *cseen;
    uint64_t *reqt;
    int retried;
    uint64_t last_progress_ms;
    uint64_t bytes_total, bytes_done_files;
    int files_done;
} Rx;

struct SaveSync {
    SaveSyncCfg cfg;
    uint32_t seq[16];
    uint32_t next_id;
    Tx tx[TX_SLOTS];
    int tx_rr;
    Rx rx;
    int have_last;                   /* the last completed receive, kept to answer a re-sent manifest with the same DONE */
    StreamSaveDone last;
    uint32_t last_id_seen;
    uint64_t gets, gets_zero;
};

static int send_pkt(SaveSync *s, uint8_t *buf, int n) { return n > 0 ? s->cfg.send(s->cfg.ctx, buf, n) : n; }
static StreamHdr mkhdr(SaveSync *s, int type) {
    StreamHdr h;
    memset(&h, 0, sizeof h);
    h.version = STREAM_VERSION; h.type = (uint8_t)type; h.session = s->cfg.session ? *s->cfg.session : 0; h.seq = s->seq[type & 15]++;
    return h;
}
static void emit(SaveSync *s, const SaveEvent *e) { if (s->cfg.on_event) s->cfg.on_event(s->cfg.ctx, e); }

SaveSync *savesync_new(const SaveSyncCfg *cfg) {
    SaveSync *s = (SaveSync *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cfg = *cfg;
    if (s->cfg.timeout_ms <= 0) s->cfg.timeout_ms = 15000;
    if (s->cfg.retry_ms <= 0) s->cfg.retry_ms = 500;
    s->next_id = 1;
    return s;
}
void savesync_set_sink(SaveSync *s, const char *sink, const char *backup) {
    snprintf(s->cfg.sink_root, sizeof s->cfg.sink_root, "%s", sink ? sink : "");
    snprintf(s->cfg.backup_root, sizeof s->cfg.backup_root, "%s", backup ? backup : "");
}

/* ---- receiving: the file in progress ---------------------------------------------------------------------------------------- */
static void write_have(Rx *r, uint64_t bytes) {
    char t[32];
    snprintf(t, sizeof t, "%llu", (unsigned long long)bytes);
    if (r->havepath[0]) savefs_write_text(r->havepath, t);
}
static void file_close(Rx *r, int keep_marks) {
    if (r->f) {
        fflush(r->f);
        fclose(r->f);
        r->f = NULL;
        if (keep_marks) write_have(r, (uint64_t)r->contig * STREAM_SAVE_CHUNK < r->size ? (uint64_t)r->contig * STREAM_SAVE_CHUNK : r->size);
    }
    free(r->cseen); r->cseen = NULL;
    free(r->reqt); r->reqt = NULL;
}
static void rx_reset(Rx *r) {
    file_close(r, 0);
    free(r->part_seen); free(r->e); free(r->filled); free(r->need);
    memset(r, 0, sizeof *r);
}
static void rx_finish(SaveSync *s, int status) {
    Rx *r = &s->rx;
    StreamSaveDone d = { r->id, r->gen, (uint8_t)status, (uint16_t)r->stored, (uint16_t)r->same };
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr h = mkhdr(s, STREAM_T_SAVE_DONE);
    send_pkt(s, buf, stream_pack_save_done(buf, sizeof buf, &h, &d));
    s->have_last = 1; s->last = d; s->last_id_seen = r->id;
    SaveEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.ev = SAVE_EV_RECEIVED; ev.id = r->id; ev.gen = r->gen; ev.role = r->role; ev.reason = r->reason; ev.status = status; ev.stored = r->stored; ev.same = r->same;
    ev.files_done = r->files_done; ev.files_total = r->total;
    rx_reset(r);
    emit(s, &ev);
}
/* back up what is there, then replace it with the verified part file: the only place a received byte reaches the sink's real files */
static int commit_part(SaveSync *s, const StreamSaveEntry *e, const char *partpath) {
    Rx *r = &s->rx;
    char dst[1500];
    snprintf(dst, sizeof dst, "%s/%s", s->cfg.sink_root, e->path);
    if (mkdirs_of_file(dst) != 0) return -1;
    if (savefs_exists(dst) && s->cfg.backup_root[0]) {
        char bk[1500];
        snprintf(bk, sizeof bk, "%s/%s/%s", s->cfg.backup_root, r->stamp, e->path);
        if (copy_file(dst, bk) != 0) return -1;   /* no backup, no replace */
    }
    cut_point();
    if (replace_file(partpath, dst) != 0) return -1;
    cut_point();
    utimbuf_t ut;
    ut.actime = ut.modtime = (time_t)e->mtime;
    if (e->mtime) do_utime(dst, &ut);
    return 0;
}
static void rx_next_file(SaveSync *s);
static void rx_file_done(SaveSync *s, int ok_status) {
    Rx *r = &s->rx;
    file_close(r, 0);
    if (ok_status != STREAM_SAVE_OK) { rx_finish(s, ok_status); return; }
    r->stored++; r->files_done++; r->bytes_done_files += r->size;
    SaveEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.ev = SAVE_EV_PROGRESS; ev.id = r->id; ev.files_done = r->files_done; ev.files_total = r->nneed + r->same; ev.bytes_done = r->bytes_done_files; ev.bytes_total = r->bytes_total;
    emit(s, &ev);
    r->cur++;
    rx_next_file(s);
}
static void rx_start_file(SaveSync *s) {
    Rx *r = &s->rx;
    const StreamSaveEntry *e = &r->e[r->need[r->cur]];
    char hex[65];
    sha256_hex(e->sha256, hex);
    char dir[600];
    snprintf(dir, sizeof dir, "%s/.sync", s->cfg.sink_root);
    savefs_mkdirs(dir);
    snprintf(r->partpath, sizeof r->partpath, "%s/%s.part", dir, hex);
    snprintf(r->havepath, sizeof r->havepath, "%s/%s.have", dir, hex);
    r->size = e->size;
    r->nchunks = (uint32_t)((e->size + STREAM_SAVE_CHUNK - 1) / STREAM_SAVE_CHUNK);
    r->ncomplete = 0; r->contig = 0;
    r->cseen = (uint8_t *)calloc(r->nchunks ? r->nchunks : 1, 1);
    r->reqt = (uint64_t *)calloc(r->nchunks ? r->nchunks : 1, sizeof(uint64_t));
    /* resume: trust the bytes the .have mark vouches for, and only if the part file really holds them */
    uint64_t have = 0;
    char t[32];
    if (!r->retried && savefs_read_text(r->havepath, t, sizeof t) == 0) have = strtoull(t, NULL, 10);
    uint64_t psize = 0;
    if (have && savefs_hash_file(r->partpath, (uint8_t[32]){ 0 }, &psize) == 0 && psize >= have) {
        uint32_t c = (uint32_t)(have / STREAM_SAVE_CHUNK);
        if (c > r->nchunks) c = r->nchunks;
        for (uint32_t i = 0; i < c; i++) r->cseen[i] = 1;
        r->contig = c; r->ncomplete = c;
        r->f = fopen(r->partpath, "r+b");
    } else {
        r->f = fopen(r->partpath, "w+b");
    }
    if (!r->f) { rx_file_done(s, STREAM_SAVE_STORE_FAIL); return; }
    r->last_progress_ms = ns_now_ms();
}
static void rx_next_file(SaveSync *s) {
    Rx *r = &s->rx;
    while (r->cur < r->nneed) {
        const StreamSaveEntry *e = &r->e[r->need[r->cur]];
        if (e->size == 0) {   /* nothing to pull: an empty file */
            Sha256 h; uint8_t d[32];
            sha256_init(&h); sha256_final(&h, d);
            char dir[600], part[700];
            snprintf(dir, sizeof dir, "%s/.sync", s->cfg.sink_root);
            savefs_mkdirs(dir);
            snprintf(part, sizeof part, "%s/empty.part", dir);
            FILE *f = fopen(part, "wb");
            if (f) fclose(f);
            if (memcmp(d, e->sha256, 32) != 0) { rx_finish(s, STREAM_SAVE_HASH_FAIL); return; }
            if (!f || commit_part(s, e, part) != 0) { rx_finish(s, STREAM_SAVE_STORE_FAIL); return; }
            r->stored++; r->files_done++; r->cur++;
            continue;
        }
        r->retried = 0;
        rx_start_file(s);
        return;
    }
    rx_finish(s, r->failed_status);
}
static void rx_plan(SaveSync *s) {
    Rx *r = &s->rx;
    r->planned = 1;
    savefs_stamp(r->stamp);
    r->need = (int *)calloc((size_t)r->total + 1, sizeof(int));
    for (int i = 0; i < r->total; i++) {
        char p[1500];
        uint8_t sha[32];
        uint64_t size = 0;
        snprintf(p, sizeof p, "%s/%s", s->cfg.sink_root, r->e[i].path);
        if (savefs_hash_file(p, sha, &size) == 0 && size == r->e[i].size && !memcmp(sha, r->e[i].sha256, 32)) r->same++;
        else if (r->e[i].size > SAVE_MAX_FILE_BYTES) r->failed_status = STREAM_SAVE_REJECTED;
        else r->need[r->nneed++] = i, r->bytes_total += r->e[i].size;
    }
    r->cur = 0;
    r->last_progress_ms = ns_now_ms();
    rx_next_file(s);
}

static void rx_pump(SaveSync *s) {
    Rx *r = &s->rx;
    uint64_t retry = (uint64_t)s->cfg.retry_ms;
    if (!r->active || !r->planned || !r->f) return;
    uint64_t now = ns_now_ms();
    int inflight = 0;
    uint32_t lim = r->contig + 32 < r->nchunks ? r->contig + 32 : r->nchunks;
    for (uint32_t c = r->contig; c < lim; c++) if (!r->cseen[c] && r->reqt[c] && now - r->reqt[c] <= retry) inflight++;
    for (uint32_t c = r->contig; c < lim; c++) {
        if (r->cseen[c]) continue;
        int fresh = r->reqt[c] == 0;
        if (!fresh && now - r->reqt[c] <= retry) continue;
        if (inflight >= WINDOW) break;
        uint64_t off = (uint64_t)c * STREAM_SAVE_CHUNK;
        uint64_t left = r->size - off;
        StreamSaveGet g = { r->id, (uint16_t)r->need[r->cur], off, (uint16_t)(left < STREAM_SAVE_CHUNK ? left : STREAM_SAVE_CHUNK) };
        uint8_t buf[STREAM_MAX_PACKET];
        StreamHdr h = mkhdr(s, STREAM_T_SAVE_GET);
        send_pkt(s, buf, stream_pack_save_get(buf, sizeof buf, &h, &g));
        r->reqt[c] = now ? now : 1;
        s->gets++;
        if (off == 0) s->gets_zero++;
        inflight++;
    }
}

static void rx_data(SaveSync *s, const StreamSaveData *d) {
    Rx *r = &s->rx;
    if (!r->active || !r->planned || !r->f || d->manifest_id != r->id || d->file_idx != (uint16_t)r->need[r->cur]) return;
    if (d->flags & STREAM_SAVE_DF_ERROR) { rx_file_done(s, STREAM_SAVE_STORE_FAIL); return; }   /* the offerer no longer has it */
    if (d->offset % STREAM_SAVE_CHUNK) return;
    uint32_t c = (uint32_t)(d->offset / STREAM_SAVE_CHUNK);
    if (c >= r->nchunks || r->cseen[c]) return;
    uint64_t left = r->size - d->offset;
    if (d->len != (left < STREAM_SAVE_CHUNK ? left : STREAM_SAVE_CHUNK)) return;
    if (FSEEK64(r->f, (long long)d->offset, SEEK_SET) != 0 || fwrite(d->data, 1, d->len, r->f) != d->len) { rx_file_done(s, STREAM_SAVE_STORE_FAIL); return; }
    r->cseen[c] = 1; r->ncomplete++;
    r->last_progress_ms = ns_now_ms();
    uint32_t before = r->contig;
    while (r->contig < r->nchunks && r->cseen[r->contig]) r->contig++;
    if (r->contig != before && (r->contig / 32) != (before / 32)) { fflush(r->f); write_have(r, (uint64_t)r->contig * STREAM_SAVE_CHUNK); }
    if (r->ncomplete < r->nchunks) return;
    /* all chunks: verify the whole file against the manifest before it can touch the sink */
    fflush(r->f);
    fclose(r->f);
    r->f = NULL;
    const StreamSaveEntry *e = &r->e[r->need[r->cur]];
    uint8_t sha[32];
    uint64_t sz = 0;
    if (savefs_hash_file(r->partpath, sha, &sz) != 0 || sz != e->size || memcmp(sha, e->sha256, 32) != 0) {
        char hp[600], pp[600];
        snprintf(hp, sizeof hp, "%s", r->havepath); snprintf(pp, sizeof pp, "%s", r->partpath);
        free(r->cseen); r->cseen = NULL; free(r->reqt); r->reqt = NULL;
        remove(pp); remove(hp);   /* our own temp files */
        if (!r->retried) { r->retried = 1; r->havepath[0] = 0; rx_start_file(s); return; }
        rx_file_done(s, STREAM_SAVE_HASH_FAIL);
        return;
    }
    char hp[600];
    snprintf(hp, sizeof hp, "%s", r->havepath);
    int rc = commit_part(s, e, r->partpath);
    remove(hp);
    rx_file_done(s, rc == 0 ? STREAM_SAVE_OK : STREAM_SAVE_STORE_FAIL);
}

static void rx_manifest(SaveSync *s, const StreamSaveManifest *m) {
    Rx *r = &s->rx;
    if (s->cfg.sink_root[0] == 0) {
        StreamSaveDone d = { m->manifest_id, m->gen, STREAM_SAVE_REJECTED, 0, 0 };
        uint8_t buf[STREAM_MAX_PACKET];
        StreamHdr h = mkhdr(s, STREAM_T_SAVE_DONE);
        send_pkt(s, buf, stream_pack_save_done(buf, sizeof buf, &h, &d));
        return;
    }
    if (s->have_last && m->manifest_id == s->last_id_seen && !r->active) {   /* our DONE was lost: say it again */
        uint8_t buf[STREAM_MAX_PACKET];
        StreamHdr h = mkhdr(s, STREAM_T_SAVE_DONE);
        send_pkt(s, buf, stream_pack_save_done(buf, sizeof buf, &h, &s->last));
        return;
    }
    if (r->active && r->id != m->manifest_id) {
        if ((int32_t)(m->manifest_id - r->id) <= 0) return;   /* an older offer */
        SaveEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.ev = SAVE_EV_ABORTED; ev.id = r->id;
        rx_reset(r);
        emit(s, &ev);
    }
    if (!r->active) {
        if (s->have_last && (int32_t)(m->manifest_id - s->last_id_seen) < 0) return;
        memset(r, 0, sizeof *r);
        r->active = 1; r->id = m->manifest_id; r->gen = m->gen; r->role = m->role; r->reason = m->reason; r->parts = m->parts; r->total = m->total_files;
        if (r->total > SAVE_MAX_FILES || r->parts > (SAVE_MAX_FILES + STREAM_SAVE_PER_PART - 1) / STREAM_SAVE_PER_PART + 1) { rx_reset(r); return; }
        r->part_seen = (uint8_t *)calloc((size_t)r->parts, 1);
        r->e = (StreamSaveEntry *)calloc((size_t)r->total + 1, sizeof(StreamSaveEntry));
        r->filled = (int *)calloc((size_t)r->total + 1, sizeof(int));
        r->last_progress_ms = ns_now_ms();
    }
    if (r->planned || m->parts != r->parts || m->part >= r->parts || r->part_seen[m->part]) return;
    int base = m->part * STREAM_SAVE_PER_PART;
    for (int i = 0; i < m->n; i++) {
        if (base + i >= r->total) { rx_reset(r); return; }
        r->e[base + i] = m->e[i];
        r->filled[base + i] = 1;
    }
    r->part_seen[m->part] = 1;
    r->got_parts++;
    if (r->got_parts == r->parts) {
        for (int i = 0; i < r->total; i++) if (!r->filled[i]) { rx_reset(r); return; }   /* a malformed manifest */
        rx_plan(s);
    }
}

/* ---- offering --------------------------------------------------------------------------------------------------------------- */
static void tx_free(Tx *t) { savefs_manifest_free(&t->m); memset(t, 0, sizeof *t); }
static void tx_send_parts(SaveSync *s, Tx *t) {
    int parts = (t->m.n + STREAM_SAVE_PER_PART - 1) / STREAM_SAVE_PER_PART;
    if (parts == 0) parts = 1;
    for (int p = 0; p < parts; p++) {
        StreamSaveManifest m;
        memset(&m, 0, sizeof m);
        m.manifest_id = t->id; m.part = (uint16_t)p; m.parts = (uint16_t)parts; m.role = t->role; m.reason = t->reason; m.gen = t->gen; m.total_files = (uint16_t)t->m.n;
        for (int i = 0; i < STREAM_SAVE_PER_PART && p * STREAM_SAVE_PER_PART + i < t->m.n; i++) m.e[m.n++] = t->m.e[p * STREAM_SAVE_PER_PART + i];
        uint8_t buf[STREAM_MAX_PACKET];
        StreamHdr h = mkhdr(s, STREAM_T_SAVE_MANIFEST);
        send_pkt(s, buf, stream_pack_save_manifest(buf, sizeof buf, &h, &m));
    }
    t->last_ms = ns_now_ms();
}
int savesync_offer(SaveSync *s, const char *src_root, int role, int reason, uint32_t gen) {
    Tx *t = &s->tx[s->tx_rr++ % TX_SLOTS];
    tx_free(t);
    t->used = 1; t->id = s->next_id++; t->role = (uint8_t)role; t->reason = (uint8_t)reason; t->gen = gen;
    snprintf(t->root, sizeof t->root, "%s", src_root);
    savefs_scan(src_root, &t->m);
    tx_send_parts(s, t);
    return (int)t->id;
}
static void tx_get(SaveSync *s, const StreamSaveGet *g) {
    for (int i = 0; i < TX_SLOTS; i++) {
        Tx *t = &s->tx[i];
        if (!t->used || t->id != g->manifest_id) continue;
        t->gets++;
        t->last_ms = ns_now_ms(); t->resends = 0;   /* (the other side is at it: no need to say it again yet) */
        StreamSaveData d;
        memset(&d, 0, sizeof d);
        d.manifest_id = g->manifest_id; d.file_idx = g->file_idx; d.offset = g->offset;
        uint8_t chunk[STREAM_SAVE_CHUNK];
        if (g->file_idx >= t->m.n) d.flags = STREAM_SAVE_DF_ERROR;
        else {
            char p[1500];
            snprintf(p, sizeof p, "%s/%s", t->root, t->m.e[g->file_idx].path);
            FILE *f = fopen(p, "rb");
            if (!f || FSEEK64(f, (long long)g->offset, SEEK_SET) != 0) d.flags = STREAM_SAVE_DF_ERROR;
            else {
                size_t n = fread(chunk, 1, g->len, f);
                d.data = chunk; d.len = (uint16_t)n;
                if (n < g->len) d.flags = STREAM_SAVE_DF_EOF;
            }
            if (f) fclose(f);
        }
        uint8_t buf[STREAM_MAX_PACKET];
        StreamHdr h = mkhdr(s, STREAM_T_SAVE_DATA);
        send_pkt(s, buf, stream_pack_save_data(buf, sizeof buf, &h, &d));
        return;
    }
}
static void tx_done(SaveSync *s, const StreamSaveDone *d) {
    for (int i = 0; i < TX_SLOTS; i++) {
        Tx *t = &s->tx[i];
        if (!t->used || t->id != d->manifest_id || t->done) continue;
        t->done = 1;
        SaveEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.ev = SAVE_EV_OFFER_DONE; ev.id = t->id; ev.gen = t->gen; ev.role = t->role; ev.reason = t->reason; ev.status = d->status; ev.stored = d->stored; ev.same = d->same;
        emit(s, &ev);
        return;
    }
}

int savesync_packet(SaveSync *s, int type, const uint8_t *p, size_t n) {
    int e;
    if (type == STREAM_T_SAVE_MANIFEST) { StreamSaveManifest m; if ((e = stream_unpack_save_manifest(p, n, &m)) != 0) return e; rx_manifest(s, &m); }
    else if (type == STREAM_T_SAVE_GET) { StreamSaveGet g; if ((e = stream_unpack_save_get(p, n, &g)) != 0) return e; tx_get(s, &g); }
    else if (type == STREAM_T_SAVE_DATA) { StreamSaveData d; if ((e = stream_unpack_save_data(p, n, &d)) != 0) return e; rx_data(s, &d); }
    else if (type == STREAM_T_SAVE_DONE) { StreamSaveDone d; if ((e = stream_unpack_save_done(p, n, &d)) != 0) return e; tx_done(s, &d); }
    else return STREAM_E_TYPE;
    return 0;
}
void savesync_tick(SaveSync *s) {
    uint64_t now = ns_now_ms();
    for (int i = 0; i < TX_SLOTS; i++) {
        Tx *t = &s->tx[i];
        if (!t->used) continue;
        if (!t->done && now - t->last_ms > (uint64_t)s->cfg.retry_ms + 200 && t->resends < 64) { t->resends++; tx_send_parts(s, t); }
    }
    Rx *r = &s->rx;
    if (r->active) {
        if (r->planned) rx_pump(s);
        if ((int)(now - r->last_progress_ms) > s->cfg.timeout_ms) {
            SaveEvent ev;
            memset(&ev, 0, sizeof ev);
            ev.ev = SAVE_EV_ABORTED; ev.id = r->id;
            file_close(r, 1);   /* keeps the .have mark: the resume starts there */
            rx_reset(r);
            emit(s, &ev);
        }
    }
}
int savesync_receiving(const SaveSync *s) { return s->rx.active; }
int savesync_offering(const SaveSync *s) {
    for (int i = 0; i < TX_SLOTS; i++) if (s->tx[i].used && !s->tx[i].done) return 1;
    return 0;
}
uint64_t savesync_get_count(const SaveSync *s) { return s->gets; }
uint64_t savesync_get_offset_zero_count(const SaveSync *s) { return s->gets_zero; }
void savesync_free(SaveSync *s) {
    if (!s) return;
    file_close(&s->rx, 1);
    rx_reset(&s->rx);
    for (int i = 0; i < TX_SLOTS; i++) tx_free(&s->tx[i]);
    free(s);
}
