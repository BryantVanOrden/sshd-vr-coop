/* Save safety (B9) and the player's settings that travel (B11), on their own, in a scratch folder:
 *   1. rolling backups: newest 10 kept, at least 3 distinct days kept, a burst in one day never pushes the other days out, restore (with a before-restore backup)
 *   2. the write journal: a save killed half way (a child process that dies without Commit) is rolled back by the next mount; a Commit with the manifest
 *      open (the rename-while-open bug found in the sister project, errno 13 on Windows) drops the journal and leaves nothing behind
 *   3. player settings: only player keys travel, the file is rewritten only when it changed, the compute plays with the headset's and puts its own back,
 *      and the save sync carries player_settings.ini both ways (the later one wins)
 * Usage: test_save_safety <scratch dir> */
#include "../stream/player_settings.h"
#include "../stream/save_journal.h"
#include "../stream/save_sync.h"
#include "../stream/saves_backup.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static char R[600];
static char SELF[900];

/* ---- helpers */
static void rmrf(const char *p) {
    DIR *d = opendir(p);
    if (!d) { unlink(p); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[1500];
        snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        rmrf(c);
    }
    closedir(d);
    rmdir(p);
}
static void put(const char *path, const char *txt) {
    char d[1200];
    snprintf(d, sizeof d, "%s", path);
    char *s = strrchr(d, '/');
    if (s) { *s = 0; savefs_mkdirs(d); }
    FILE *f = fopen(path, "wb");
    if (f) { fputs(txt, f); fclose(f); }
}
static int is(const char *path, const char *want) {
    char b[512] = "";
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    return !strcmp(b, want);
}
static int exists(const char *p) { struct stat sb; return !stat(p, &sb); }
static void quiet(const char *l) { (void)l; }

/* ---- 1. backups */
static long g_now;
static long fake_now(void) { return g_now; }
static long at(int y, int mo, int d, int h) {
    struct tm tm = {0};
    tm.tm_year = y - 1900, tm.tm_mon = mo - 1, tm.tm_mday = d, tm.tm_hour = h, tm.tm_isdst = -1;
    return (long)mktime(&tm);
}
static void test_all_folders(const char *base);
static int count_backups(void) { static SavesBackup l[200]; return saves_backup_list(l, 200); }
static int count_days(void) {
    static SavesBackup l[200];
    int n = saves_backup_list(l, 200), k = 0;
    long days[200];
    for (int i = 0; i < n; i++) {
        struct tm tm;
        time_t t = (time_t)l[i].when;
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        long key = tm.tm_year * 400L + tm.tm_yday;
        int seen = 0;
        for (int j = 0; j < k; j++) seen |= days[j] == key;
        if (!seen) days[k++] = key;
    }
    return k;
}
static void test_backups(void) {
    char base[700], p[900];
    snprintf(base, sizeof base, "%s/bk", R);
    rmrf(base);
    savefs_mkdirs(base);
    saves_backup_config(base, NULL, NULL);
    saves_backup_set_clock(fake_now);
    snprintf(p, sizeof p, "%s/save/save_0/wiiking2.sav", base);
    put(p, "game-v1");
    snprintf(p, sizeof p, "%s/coop/session.ini", base);
    put(p, "coop-v1");

    /* nothing to back up: no folders */
    char empty[700];
    snprintf(empty, sizeof empty, "%s/bk-empty", R);
    rmrf(empty);
    savefs_mkdirs(empty);
    saves_backup_config(empty, NULL, NULL);
    CHECK(!saves_backup_make("auto", false));
    CHECK(count_backups() == 0);
    saves_backup_config(base, NULL, NULL);

    /* a day 1 and a day 2 backup, then a burst of 14 on day 3: the 10 newest + the two older days that keep 3 days covered */
    g_now = at(2026, 12, 1, 9);  CHECK(saves_backup_make("auto", false));
    g_now = at(2026, 12, 2, 9);  CHECK(saves_backup_make("auto", false));
    for (int i = 0; i < 14; i++) {
        g_now = at(2026, 12, 3, 8) + i * 60;
        CHECK(saves_backup_make(i % 2 ? "session-leave" : "session-enter", false));
    }
    CHECK(count_backups() == 12);   /* 10 newest (day 3) + day 2 + day 1 */
    CHECK(count_days() == 3);

    /* the next day: a new day pushes the oldest day out only when 3 days are still covered */
    g_now = at(2026, 12, 4, 9);  CHECK(saves_backup_make("auto", false));
    CHECK(count_days() == 3);
    CHECK(count_backups() <= 12);
    {   SavesBackup l[200]; int n = saves_backup_list(l, 200);
        CHECK(n >= 10);
        CHECK(l[0].when == g_now);   /* the newest is first */
        CHECK(!strcmp(l[0].reason, "auto")); }

    /* one day only: never more than 10 */
    char one[700];
    snprintf(one, sizeof one, "%s/bk-one", R);
    rmrf(one);
    snprintf(p, sizeof p, "%s/save/x.sav", one);
    put(p, "x");
    saves_backup_config(one, NULL, NULL);
    for (int i = 0; i < 25; i++) { g_now = at(2026, 12, 5, 7) + i * 90; saves_backup_make("session-enter", false); }
    CHECK(count_backups() == 10);

    /* the daily one: made when the newest is over 24 h old, not before */
    g_now = at(2026, 12, 5, 12);  CHECK(!saves_backup_daily());
    g_now = at(2026, 12, 6, 12);  CHECK(saves_backup_daily());
    g_now = at(2026, 12, 6, 13);  CHECK(!saves_backup_daily());

    /* restore: the saves go back, the ones replaced are backed up first ("before-restore") */
    saves_backup_config(base, NULL, NULL);
    g_now = at(2026, 12, 10, 9);
    snprintf(p, sizeof p, "%s/save/save_0/wiiking2.sav", base);
    put(p, "game-v1");
    CHECK(saves_backup_make("session-enter", false));
    SavesBackup l[200];
    int n = saves_backup_list(l, 200);
    char name[80] = "";
    for (int i = 0; i < n; i++) if (!strcmp(l[i].reason, "session-enter") && l[i].when == g_now) snprintf(name, sizeof name, "%s", l[i].name);
    CHECK(name[0]);
    put(p, "game-v2-played-on");
    snprintf(p, sizeof p, "%s/save/save_0/new_after.sav", base);
    put(p, "new");
    g_now = at(2026, 12, 10, 10);
    CHECK(saves_backup_restore(name));
    snprintf(p, sizeof p, "%s/save/save_0/wiiking2.sav", base);
    CHECK(is(p, "game-v1"));
    snprintf(p, sizeof p, "%s/save/save_0/new_after.sav", base);
    CHECK(!exists(p));   /* the saves are the backup's, whole */
    n = saves_backup_list(l, 200);
    int before = 0;
    for (int i = 0; i < n; i++) before += !strcmp(l[i].reason, "before-restore");
    CHECK(before == 1);
    CHECK(!saves_backup_restore("20990101-000000-nope"));
    test_all_folders(base);
    /* undo it: restore the before-restore one */
    for (int i = 0; i < n; i++) if (!strcmp(l[i].reason, "before-restore")) snprintf(name, sizeof name, "%s", l[i].name);
    g_now = at(2026, 12, 10, 11);
    CHECK(saves_backup_restore(name));
    snprintf(p, sizeof p, "%s/save/save_0/wiiking2.sav", base);
    CHECK(is(p, "game-v2-played-on"));
    /* a folder the backup doesn't hold is left alone */
    snprintf(p, sizeof p, "%s/coop/session.ini", base);
    CHECK(is(p, "coop-v1"));
    saves_backup_set_clock(NULL);
}

/* ---- 2. the journal */
static int run_self(const char *mode, const char *root) {   /* this program again, as a child: the game that dies / the next start */
    char cmd[2400], me[900];
    snprintf(me, sizeof me, "%s", SELF);
#ifdef _WIN32
    for (char *c = me; *c; c++) if (*c == '/') *c = '\\';
    snprintf(cmd, sizeof cmd, "\"\"%s\" %s \"%s\"\"", me, mode, root);   /* (cmd.exe strips the outer pair) */
#else
    snprintf(cmd, sizeof cmd, "\"%s\" %s \"%s\"", me, mode, root);
#endif
    return system(cmd);
}
static void child_half_save(const char *root) {   /* the game: starts a save and is killed before its Commit */
    SaveJournal *j = sj_open(root);
    char p[900];
    snprintf(p, sizeof p, "%s/wiiking2.sav", root);
    sj_before_write(j, p);
    put(p, "HALF-WRITTEN-GARBAGE");
    snprintf(p, sizeof p, "%s/2.screenshot", root);
    sj_before_create(j, p);
    put(p, "new-screenshot");
    snprintf(p, sizeof p, "%s/skip.dat", root);
    sj_before_remove(j, p);
    unlink(p);
    fflush(NULL);
    _exit(0);   /* power lost: no Commit, nothing cleaned up */
}
static void test_journal(void) {
    char root[700], p[900];
    snprintf(root, sizeof root, "%s/jr/save_0", R);
    rmrf(root);
    savefs_mkdirs(root);
    snprintf(p, sizeof p, "%s/wiiking2.sav", root);
    put(p, "GOOD-SAVE");
    snprintf(p, sizeof p, "%s/skip.dat", root);
    put(p, "skip-v1");

    /* a window that commits: the journal is gone afterwards (the manifest was open while it was dropped) */
    SaveJournal *j = sj_open(root);
    snprintf(p, sizeof p, "%s/wiiking2.sav", root);
    CHECK(sj_before_write(j, p));
    CHECK(sj_active(j));
    put(p, "GOOD-SAVE-2");
    CHECK(sj_commit(j));
    CHECK(!sj_active(j));
    char jd[900];
    snprintf(jd, sizeof jd, "%s.journal", root);
    CHECK(!exists(jd));
    snprintf(jd, sizeof jd, "%s.journal.done", root);
    CHECK(!exists(jd));
    CHECK(is(p, "GOOD-SAVE-2"));
    CHECK(sj_recover(j) == 0);   /* nothing left to recover */

    /* a window with several commits in a row (each one opens and drops its own) */
    for (int i = 0; i < 3; i++) {
        char t[32];
        snprintf(t, sizeof t, "round-%d", i);
        CHECK(sj_before_write(j, p));
        put(p, t);
        CHECK(sj_commit(j));
    }
    CHECK(is(p, "round-2"));
    snprintf(jd, sizeof jd, "%s.journal", root);
    CHECK(!exists(jd));
    put(p, "GOOD-SAVE-2");

    /* the game is killed in the middle of a save: the next mount (a new process) puts the last committed save back */
    CHECK(run_self("--half", root) == 0);
    snprintf(jd, sizeof jd, "%s.journal", root);
    CHECK(exists(jd));                     /* the journal was left behind by the dead process */
    snprintf(p, sizeof p, "%s/wiiking2.sav", root);
    CHECK(is(p, "HALF-WRITTEN-GARBAGE"));  /* ...and the save really is half written now */
    CHECK(run_self("--recover", root) == 0);               /* the next start: sj_open + sj_recover, in a fresh process; exit 0 = it rolled back */
    CHECK(is(p, "GOOD-SAVE-2"));
    snprintf(p, sizeof p, "%s/2.screenshot", root);
    CHECK(!exists(p));                     /* what the window made is removed */
    snprintf(p, sizeof p, "%s/skip.dat", root);
    CHECK(is(p, "skip-v1"));               /* what it deleted is back */
    CHECK(!exists(jd));                    /* and the journal is dropped */
}
static int child_recover(const char *root) {
    SaveJournal *j = sj_open(root);
    int r = sj_recover(j);
    return r == 1 ? 0 : 10 + (r < 0 ? 9 : r);
}

/* ---- 3. player settings */
static char store[8192];   /* the fake settings: "key = value\n" lines, an ini */
static int fake_dump(const char *const *keys, int n, char *out, size_t cap) {
    (void)keys; (void)n;
    return player_settings_filter(store, out, cap);
}
static int fake_apply(const char *text) {
    int cnt = 0;
    for (const char *p = text; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char key[64], val[256];
        if (sscanf(p, " %63[^= ] = %255[^\n]", key, val) == 2 && len) {
            /* replace or append the key in the store */
            char *at_ = strstr(store, key);
            char line[400];
            snprintf(line, sizeof line, "%s = %s\n", key, val);
            if (at_ && (at_ == store || at_[-1] == '\n')) {
                char *e = strchr(at_, '\n');
                memmove(at_ + strlen(line), e + 1, strlen(e + 1) + 1);
                memcpy(at_, line, strlen(line));
            } else strcat(store, line);
            cnt++;
        }
        p = eol ? eol + 1 : p + strlen(p);
    }
    return cnt;
}
static int saves;
static void fake_save(void) { saves++; player_settings_on_saved(); }
static const char *get(const char *key, char *out) {
    out[0] = 0;
    for (const char *p = store; *p;) {
        const char *eol = strchr(p, '\n');
        char k[64], v[256];
        if (sscanf(p, " %63[^= ] = %255[^\n]", k, v) == 2 && !strcmp(k, key)) { strcpy(out, v); return out; }
        p = eol ? eol + 1 : p + strlen(p);
    }
    return out;
}
static void set_store(const char *txt) { snprintf(store, sizeof store, "%s", txt); }

static void test_player_settings(void) {
    static const PlayerSettingsIO io = {fake_dump, fake_apply, fake_save};
    player_settings_set_io(&io);
    char out[2048], v[256];

    /* which keys travel */
    CHECK(player_settings_key("player_name") && player_settings_key("player_look") && player_settings_key("mirror_mode"));
    CHECK(player_settings_key("vr_hand") && player_settings_key("hud_scale") && player_settings_key("comfort_vignette"));
    CHECK(!player_settings_key("rom_path") && !player_settings_key("keys_path") && !player_settings_key("stream_host") && !player_settings_key("resolution"));
    CHECK(!player_settings_key("upscaler") && !player_settings_key("kat_serial") && !player_settings_key("coop_join") && !player_settings_key("bind_pad_a"));
    player_settings_filter("aspect = original\nplayer_name = Ana\nrom_path = C:/x\n# player_look = zelda\nvr_hand = left\n", out, sizeof out);
    CHECK(!strcmp(out, "player_name = Ana\nvr_hand = left\n"));

    char hs[900], work[900], stage[900];
    snprintf(hs, sizeof hs, "%s/ps/headset", R);
    snprintf(work, sizeof work, "%s/ps/work", R);
    snprintf(stage, sizeof stage, "%s/ps/stage", R);
    rmrf(hs); rmrf(work); rmrf(stage);
    savefs_mkdirs(hs); savefs_mkdirs(work); savefs_mkdirs(stage);

    /* the headset: its file is written, and only rewritten when it changed (the sync goes by the file's time) */
    set_store("aspect = original\nplayer_name = Ana\nplayer_look = zelda\nvr_hand = left\nhud_scale = 1.5\nrom_path = C:/ana/rom.nsp\nresolution = 4x\n");
    char hsf[1000];
    snprintf(hsf, sizeof hsf, "%s/" PLAYER_SETTINGS_FILE, hs);
    player_settings_headset_dir(hs);
    CHECK(exists(hsf));
    {   char t[2048] = ""; FILE *f = fopen(hsf, "rb"); size_t n = f ? fread(t, 1, sizeof t - 1, f) : 0; if (f) fclose(f); t[n] = 0;
        CHECK(strstr(t, "player_name = Ana") && strstr(t, "player_look = zelda") && strstr(t, "vr_hand = left") && strstr(t, "hud_scale = 1.5"));
        CHECK(!strstr(t, "rom_path") && !strstr(t, "resolution") && !strstr(t, "aspect")); }
    CHECK(!player_settings_write(hs));   /* unchanged: not rewritten */
    set_store("aspect = original\nplayer_name = Ana\nplayer_look = link\nvr_hand = left\nhud_scale = 1.5\n");
    player_settings_on_saved();          /* a changed look is written */
    {   char t[2048] = ""; FILE *f = fopen(hsf, "rb"); size_t n = f ? fread(t, 1, sizeof t - 1, f) : 0; if (f) fclose(f); t[n] = 0;
        CHECK(strstr(t, "player_look = link")); }
    set_store("aspect = original\nplayer_name = Ana\nplayer_look = zelda\nvr_hand = left\nhud_scale = 1.5\nrom_path = C:/ana/rom.nsp\n");
    player_settings_on_saved();

    /* the save sync carries it to the compute: headset -> staging (a mirror) -> merged into the working copy */
    savesync_set_logger(quiet);
    SaveMergeReport rep;
    char bk[900];
    snprintf(bk, sizeof bk, "%s/ps/backup", R);
    CHECK(savemerge(hs, work, bk, "host", &rep) == 0);
    char wf[1000];
    snprintf(wf, sizeof wf, "%s/" PLAYER_SETTINGS_FILE, work);
    CHECK(exists(wf));

    /* the compute: its own values, then the headset's, then its own again */
    set_store("aspect = unlocked\nplayer_name = PC-owner\nplayer_look = link\nvr_hand = right\nrom_path = D:/pc/rom.nsp\nresolution = 8x\n");
    int saves0 = saves;
    CHECK(player_settings_session_start(work));
    CHECK(player_settings_session_active());
    CHECK(saves > saves0);
    CHECK(!strcmp(get("player_name", v), "Ana"));
    CHECK(!strcmp(get("player_look", v), "zelda"));
    CHECK(!strcmp(get("vr_hand", v), "left"));
    CHECK(!strcmp(get("hud_scale", v), "1.5"));
    CHECK(!strcmp(get("rom_path", v), "D:/pc/rom.nsp"));   /* device keys are never taken from a headset */
    CHECK(!strcmp(get("resolution", v), "8x"));
    CHECK(!strcmp(get("aspect", v), "unlocked"));
    /* a hostile file: device keys inside are ignored */
    {   char hf[1000]; snprintf(hf, sizeof hf, "%s/" PLAYER_SETTINGS_FILE, work);
        FILE *f = fopen(hf, "ab"); fputs("rom_path = C:/evil\nstream_host = 6.6.6.6\n", f); fclose(f);
        CHECK(player_settings_apply(work, "test")); }
    CHECK(!strcmp(get("rom_path", v), "D:/pc/rom.nsp"));
    CHECK(!strcmp(get("stream_host", v), ""));
    /* a change made in the streamed menu goes into the working copy (and comes back to the headset with the next sync) */
    set_store("aspect = unlocked\nplayer_name = Ana\nplayer_look = link\nvr_hand = left\nhud_scale = 2.0\nrom_path = D:/pc/rom.nsp\nresolution = 8x\n");
    player_settings_on_saved();
    {   char t[2048] = ""; FILE *f = fopen(wf, "rb"); size_t n = f ? fread(t, 1, sizeof t - 1, f) : 0; if (f) fclose(f); t[n] = 0;
        CHECK(strstr(t, "hud_scale = 2.0")); CHECK(strstr(t, "player_look = link")); }
    /* the headset leaves: the compute's own are back */
    player_settings_session_end();
    CHECK(!player_settings_session_active());
    CHECK(!strcmp(get("player_name", v), "PC-owner"));
    CHECK(!strcmp(get("player_look", v), "link"));
    CHECK(!strcmp(get("vr_hand", v), "right"));
    CHECK(!strcmp(get("rom_path", v), "D:/pc/rom.nsp"));
    CHECK(!strcmp(get("resolution", v), "8x"));
    player_settings_session_end();   /* twice: harmless */
    CHECK(!strcmp(get("player_name", v), "PC-owner"));

    /* a headset that sent no file: the compute's own stay, no session */
    char nofile[900];
    snprintf(nofile, sizeof nofile, "%s/ps/none", R);
    savefs_mkdirs(nofile);
    CHECK(!player_settings_session_start(nofile));
    CHECK(!player_settings_session_active());
    CHECK(!strcmp(get("player_name", v), "PC-owner"));

    /* the way back: the compute's working copy (newer file) reaches the headset by the same merge; an older one does not overwrite a newer one */
    {   char sf[1000]; snprintf(sf, sizeof sf, "%s/" PLAYER_SETTINGS_FILE, stage);
        put(sf, "# from the compute\nplayer_look = link\nhud_scale = 2.0\n");
        struct utimbuf { time_t a, m; } ut = {time(NULL) + 60, time(NULL) + 60};
        extern int utime(const char *, const struct utimbuf *);
        utime(sf, (void *)&ut);
        CHECK(savemerge(stage, hs, bk, "headset", &rep) == 0);
        CHECK(is(hsf, "# from the compute\nplayer_look = link\nhud_scale = 2.0\n"));
        put(sf, "# an older copy\nplayer_look = zelda\n");
        struct utimbuf old = {time(NULL) - 3600, time(NULL) - 3600};
        utime(sf, (void *)&old);
        CHECK(savemerge(stage, hs, bk, "headset", &rep) == 0);
        CHECK(is(hsf, "# from the compute\nplayer_look = link\nhud_scale = 2.0\n")); }
}

/* every folder a player's game can be in is backed up and restored, test folders are not (save_ours* included) */
#ifdef _WIN32
#include <direct.h>
#define MKDIR_(p) _mkdir(p)
#else
#define MKDIR_(p) mkdir((p), 0755)
#endif
static void test_all_folders(const char *base) {
    char b2[700], p[900];
    snprintf(b2, sizeof b2, "%s_all", base);
    static const char *const D[] = {"save_ours", "save_ours_z2", "save_100", "save_new1", "save_pair"};
    MKDIR_(b2);
    for (int i = 0; i < 5; i++) {
        snprintf(p, sizeof p, "%s/%s", b2, D[i]), MKDIR_(p);
        snprintf(p, sizeof p, "%s/%s/f.txt", b2, D[i]);
        FILE *f = fopen(p, "wb"); CHECK(f != NULL); if (f) fprintf(f, "v1 %s", D[i]), fclose(f);
    }
    saves_backup_config(b2, NULL, NULL);
    g_now += 86400 * 3;
    CHECK(saves_backup_make("session-enter", false));
    static SavesBackup l[200];
    CHECK(saves_backup_list(l, 200) >= 1);
    char name[80];
    snprintf(name, sizeof name, "%s", l[0].name);
    for (int i = 0; i < 5; i++) {
        snprintf(p, sizeof p, "%s/save-backups/%s/%s/f.txt", b2, name, D[i]);
        FILE *f = fopen(p, "rb"); CHECK((f != NULL) == (i < 4)); if (f) fclose(f);
        snprintf(p, sizeof p, "%s/%s/f.txt", b2, D[i]);
        f = fopen(p, "wb"); if (f) fprintf(f, "v2"), fclose(f);
    }
    g_now += 5;
    CHECK(saves_backup_restore(name));
    for (int i = 0; i < 5; i++) {
        char t[40] = "";
        snprintf(p, sizeof p, "%s/%s/f.txt", b2, D[i]);
        FILE *f = fopen(p, "rb"); if (f) { size_t n = fread(t, 1, 39, f); t[n] = 0; fclose(f); }
        CHECK(!strncmp(t, i < 4 ? "v1" : "v2", 2));
    }
    saves_backup_config(base, NULL, NULL);
}
int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "--half")) child_half_save(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "--recover")) return child_recover(argv[2]);
    snprintf(R, sizeof R, "%s", argc > 1 ? argv[1] : "save_safety_scratch");
    snprintf(SELF, sizeof SELF, "%s", argv[0]);
    rmrf(R);
    savefs_mkdirs(R);
    test_backups();
    test_journal();
    test_player_settings();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
