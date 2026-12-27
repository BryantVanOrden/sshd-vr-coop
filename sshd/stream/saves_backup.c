// Automatic save backups: see saves_backup.h. Ported from the sister Breath of the Wild project's runtime/saves_backup.c; the base folder, lock, clock and folder list are
// settable so sshd/tests/test_save_safety.c can run it in a scratch folder.
#include "saves_backup.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define SB_MKDIR(p) _mkdir(p)
#define SB_FSYNC(fd) _commit(fd)
#define SB_LSTAT(p, sb) stat(p, sb)
#define SB_BIN O_BINARY
#else
#define SB_MKDIR(p) mkdir((p), 0755)
#define SB_FSYNC(fd) fsync(fd)
#define SB_LSTAT(p, sb) lstat(p, sb)
#define SB_BIN 0
#endif

#define DIR_BACKUPS "save-backups"
#define KEEP 10
#define MIN_DAYS 3
#define MAX_LIST 200

static char g_base[1024] = ".";
static bool (*g_lock)(void);
static void (*g_unlock)(void);
static long (*g_now)(void);
static const char *g_folders[8];   // (a test's own list; none: every folder a player's game can be in, found by name)
static int g_nfolders = 0;
#define MAX_FOLDERS 32

void saves_backup_config(const char *base, bool (*lock)(void), void (*unlock)(void)) {
    snprintf(g_base, sizeof g_base, "%s", base && *base ? base : ".");
    g_lock = lock, g_unlock = unlock;
}
void saves_backup_set_clock(long (*now)(void)) { g_now = now; }
void saves_backup_set_folders(const char *const *names, int n) {
    static char store[8][64];
    g_nfolders = 0;
    for (int i = 0; i < n && i < 8; i++) {
        snprintf(store[i], sizeof store[i], "%s", names[i]);
        g_folders[g_nfolders++] = store[i];
    }
}
// The players' folders under root (the names sshd/stream/start_record.c shows, start_save_is_players): save, save_play, save_100, save_ours*, save_new*, and coop.
// All of them count: real games can live in save_ours*, not only in save, save_play and coop.
static bool is_dir(const char *p);
static void path_in(char *out, size_t n, const char *a, const char *b);
static bool players_name(const char *d) {
    return !strcmp(d, "save") || !strcmp(d, "coop") || !strcmp(d, "save_play") || !strcmp(d, "save_100") || !strncmp(d, "save_ours", 9) || !strncmp(d, "save_new", 8);
}
static int folders_in(const char *root, char out[MAX_FOLDERS][64]) {
    int n = 0;
    char p[1300];
    if (g_nfolders) {
        for (int i = 0; i < g_nfolders; i++) { path_in(p, sizeof p, root, g_folders[i]); if (is_dir(p)) snprintf(out[n++], 64, "%s", g_folders[i]); }
        return n;
    }
    DIR *d = opendir(root);
    struct dirent *e;
    while (d && (e = readdir(d)) && n < MAX_FOLDERS) {
        if (strlen(e->d_name) > 63 || !players_name(e->d_name)) continue;
        path_in(p, sizeof p, root, e->d_name);
        if (is_dir(p)) snprintf(out[n++], 64, "%.63s", e->d_name);
    }
    if (d) closedir(d);
    return n;
}
static long now_s(void) { return g_now ? g_now() : (long)time(NULL); }

static void log_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void log_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[saves] ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

static void path_in(char *out, size_t n, const char *a, const char *b) { snprintf(out, n, "%s/%s", a, b); }
static bool is_dir(const char *p) {
    struct stat sb;
    return !stat(p, &sb) && S_ISDIR(sb.st_mode);
}
static void rm_tree(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char p[2048];
            snprintf(p, sizeof p, "%s/%s", path, e->d_name);
            struct stat sb;
            if (SB_LSTAT(p, &sb)) continue;
            if (S_ISDIR(sb.st_mode)) rm_tree(p);
            else unlink(p);
        }
        closedir(d);
    }
    rmdir(path);
}
static bool copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY | SB_BIN);
    if (in < 0) return false;
    int out = open(dst, O_CREAT | O_TRUNC | O_WRONLY | SB_BIN, 0644);
    bool ok = out >= 0;
    static __thread char buf[65536];
    long n = 0;
    while (ok && (n = (long)read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) ok = false;
    if (n < 0) ok = false;
    close(in);
    if (out >= 0) {
        if (ok && SB_FSYNC(out)) ok = false;
        close(out);
    }
    return ok;
}
// A copy of folder src at dst (made by this process: on Android a file adb put there belongs to the shell user). false: something could not be copied.
static bool copy_tree(const char *src, const char *dst) {
    DIR *d = opendir(src);
    if (!d) return false;
    SB_MKDIR(dst);
    bool ok = true;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char a[2048], b[2048];
        snprintf(a, sizeof a, "%s/%s", src, e->d_name);
        snprintf(b, sizeof b, "%s/%s", dst, e->d_name);
        struct stat sb;
        if (stat(a, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) ok &= copy_tree(a, b);
        else ok &= copy_file(a, b);
    }
    closedir(d);
    return ok;
}

static int newest_first(const void *a, const void *b) {
    const SavesBackup *x = a, *y = b;
    return x->when < y->when ? 1 : x->when > y->when ? -1 : strcmp(y->name, x->name);
}
int saves_backup_list(SavesBackup *out, int max) {
    char dir[1100];
    path_in(dir, sizeof dir, g_base, DIR_BACKUPS);
    DIR *d = opendir(dir);
    int n = 0;
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        int ymd, hms;
        char reason[48] = "";
        if (e->d_name[0] == '.' || sscanf(e->d_name, "%8d-%6d-%47s", &ymd, &hms, reason) < 2 || ymd < 20200101) continue;
        struct tm tm = {0};
        tm.tm_year = ymd / 10000 - 1900, tm.tm_mon = ymd / 100 % 100 - 1, tm.tm_mday = ymd % 100;
        tm.tm_hour = hms / 10000, tm.tm_min = hms / 100 % 100, tm.tm_sec = hms % 100, tm.tm_isdst = -1;
        snprintf(out[n].name, sizeof out[n].name, "%s", e->d_name);
        snprintf(out[n].reason, sizeof out[n].reason, "%s", reason);
        out[n++].when = (long)mktime(&tm);
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof *out, newest_first);
    return n;
}

static int local_day(long t) {   // (the calendar day, in the same local time as the names)
    time_t tt = (time_t)t;
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return (tm.tm_year + 1900) * 1000 + tm.tm_yday;
}
static int days_covered(const SavesBackup *l, int n, int skip) {  // (different calendar days among the backups but `skip`)
    int days[MAX_LIST];
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (i == skip) continue;
        int dkey = local_day(l[i].when);
        bool seen = false;
        for (int j = 0; j < k; j++) seen |= days[j] == dkey;
        if (!seen) days[k++] = dkey;
    }
    return k;
}
void saves_backup_rotate(void) {
    static SavesBackup l[MAX_LIST];
    int n = saves_backup_list(l, MAX_LIST);
    for (int i = n - 1; i >= KEEP; i--) {  // (the oldest first)
        // beyond the newest KEEP, one goes unless it is needed so that the backups left still cover MIN_DAYS different days
        // (or all the days there are, when fewer): a burst of backups in one day never pushes out the days before it
        int all = days_covered(l, n, -1), need = all < MIN_DAYS ? all : MIN_DAYS;
        if (days_covered(l, n, i) < need) continue;
        char p[1300], dir[1100];
        path_in(dir, sizeof dir, g_base, DIR_BACKUPS);
        path_in(p, sizeof p, dir, l[i].name);
        rm_tree(p);
        log_("backup %s deleted (rotation)\n", l[i].name);
        memmove(&l[i], &l[i + 1], sizeof l[0] * (size_t)(n - i - 1));
        n--;
    }
}

static bool take_lock(void) {
    if (!g_lock) return true;
    for (int k = 0; k < 30; k++) {  // (the game is writing a save: a moment)
        if (g_lock()) return true;
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
    }
    return false;
}

static bool any_saves(void) {
    char f[MAX_FOLDERS][64];
    return folders_in(g_base, f) > 0;
}

bool saves_backup_make(const char *reason, bool lock) {
    if (!any_saves()) return false;  // (nothing to keep yet)
    bool locked = false;
    if (lock && g_lock) {
        if (!(locked = take_lock())) {
            log_("backup (%s) skipped: the save is being written\n", reason);
            return false;
        }
    }
    char clean[40], name[160], root[1100], tmp[1300], dst[1300];
    int c = 0;
    for (const char *r = reason; *r && c < 30; r++) clean[c++] = (*r >= 'a' && *r <= 'z') || (*r >= '0' && *r <= '9') || *r == '-' ? *r : '-';
    clean[c] = 0;
    time_t t = (time_t)now_s();
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    snprintf(name, sizeof name, "%04d%02d%02d-%02d%02d%02d-%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, clean);
    path_in(root, sizeof root, g_base, DIR_BACKUPS);
    path_in(dst, sizeof dst, root, name);
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s", root, name);
    bool ok = false;
    SB_MKDIR(root);
    if (!is_dir(dst)) {  // (two in one second: the first stands)
        rm_tree(tmp);
        SB_MKDIR(tmp);
        int copied = 0;
        char f[MAX_FOLDERS][64];
        int nf = folders_in(g_base, f);
        for (int i = 0; i < nf; i++) {
            char a[1300], b[1500];
            path_in(a, sizeof a, g_base, f[i]);
            path_in(b, sizeof b, tmp, f[i]);
            if (copy_tree(a, b)) copied++;
            else rm_tree(b), log_("backup: %s could not be read completely and is left out\n", f[i]);   // (one bad folder must not cost the others their backup)
        }
        ok = copied > 0 && rename(tmp, dst) == 0;  // (a half copied folder is never kept as a backup)
        if (!ok) rm_tree(tmp);
    }
    if (locked && g_unlock) g_unlock();
    if (ok) log_("backup %s made\n", name), saves_backup_rotate();
    else log_("backup (%s) failed or already made: playing on\n", reason);
    return ok;
}

bool saves_backup_daily(void) {
    static SavesBackup l[MAX_LIST];
    int n = saves_backup_list(l, MAX_LIST);
    if (n == 0 || now_s() - l[0].when > 86400) return saves_backup_make("auto", true);
    return false;
}
static void *startup_thread(void *arg) {
    (void)arg;
    saves_backup_daily();
    return NULL;
}
void saves_backup_startup(void) {
    pthread_t th;
    if (!pthread_create(&th, NULL, startup_thread, NULL)) pthread_detach(th);
}

bool saves_backup_restore(const char *name) {
    static SavesBackup l[MAX_LIST];
    int n = saves_backup_list(l, MAX_LIST);
    bool found = false;
    for (int i = 0; i < n; i++) found |= !strcmp(l[i].name, name);
    if (!found) return false;
    char root[1100], src[1300];
    path_in(root, sizeof root, g_base, DIR_BACKUPS);
    path_in(src, sizeof src, root, name);
    saves_backup_make("before-restore", true);  // (a failed one does not stop a restore the player asked for)
    bool locked = take_lock() && g_lock;
    char f[MAX_FOLDERS][64];
    int nf = folders_in(src, f);
    for (int i = 0; i < nf; i++) {   // (only a folder the backup holds is replaced: a backup without "coop" leaves coop alone)
        char a[1300], live[1300];
        path_in(a, sizeof a, src, f[i]);
        path_in(live, sizeof live, g_base, f[i]);
        rm_tree(live);
        copy_tree(a, live);
    }
    if (locked && g_unlock) g_unlock();
    log_("restored %s\n", name);
    return true;
}
