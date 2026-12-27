// The player's settings travel with the save: see player_settings.h.
#include "player_settings.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const PLAYER_KEYS[] = {
    // who the player is, and how they appear to the partner
    "player_name", "player_look", "coop_hud_partner",
    // language, colours, prompts, hand (mirror mode = left-handed), accessibility
    "language", "tunic", "hearts", "colorblind", "prompts", "prompt_look", "mirror_mode", "tracker", "chaos_letters",
    // how the player controls the game (the key / pad bindings belong to the device, not listed)
    "move_360", "dpad_move", "mouse_sens", "gyro_sens", "free_cam_sens", "inv_keys",
    // the look and the sound mix the player chose (the compute renders and mixes for them)
    "painterly", "bloom", "music_volume", "sfx_volume", "battle_music_normal",
    // the VR settings by name as they are added: hand, HUD, comfort (turning, vignette, height)
    "vr_*", "hud_*", "comfort_*",
};
const int PLAYER_NKEYS = (int)(sizeof PLAYER_KEYS / sizeof *PLAYER_KEYS);

static PlayerSettingsIO io;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;   // (its own lock: the settings hook runs from inside whatever saves)
static char own[8192];            // (compute) this compute's own values of the player keys while a headset's are in use
static bool active;               // (compute) a headset's keys are in use
static char sdir[1100];           // (compute) the working copy they came from; (headset) the folder whose file is kept current
static bool headset;              // sdir is a headset's

void player_settings_set_io(const PlayerSettingsIO *p) { io = *p; }

bool player_settings_key(const char *key) {
    for (int i = 0; i < PLAYER_NKEYS; i++) {
        size_t n = strlen(PLAYER_KEYS[i]);
        if (n && PLAYER_KEYS[i][n - 1] == '*' ? !strncmp(key, PLAYER_KEYS[i], n - 1) : !strcmp(key, PLAYER_KEYS[i])) return true;
    }
    return false;
}

int player_settings_filter(const char *ini, char *out, size_t cap) {
    size_t n = 0;
    if (!cap) return 0;
    out[0] = 0;
    for (const char *p = ini; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) + 1 : strlen(p);
        char key[64];
        const char *q = p;
        while (q < p + len && (*q == ' ' || *q == '\t')) q++;
        size_t k = 0;
        while (q < p + len && *q != '=' && *q != ' ' && *q != '\t' && *q != '\n' && k < sizeof key - 1) key[k++] = *q++;
        key[k] = 0;
        if (k && key[0] != '#' && memchr(p, '=', len) && player_settings_key(key) && n + len + 2 < cap) {
            memcpy(out + n, p, len), n += len;
            if (out[n - 1] != '\n') out[n++] = '\n';
            out[n] = 0;
        }
        p += len;
    }
    return (int)n;
}

static void file_path(const char *dir, char *out, size_t cap) { snprintf(out, cap, "%s/" PLAYER_SETTINGS_FILE, dir); }
static int read_file(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return (int)n;
}

bool player_settings_write(const char *dir) {
    static char cur[8192], old[8192];
    char body[8192];
    if (!io.dump || !dir || !*dir) return false;
    if (io.dump(PLAYER_KEYS, PLAYER_NKEYS, body, sizeof body) <= 0) return false;
    snprintf(cur, sizeof cur, "# The player's settings: they go with this save to a compute (sshd/stream/player_settings.c)\n%s", body);
    char path[1200];
    file_path(dir, path, sizeof path);
    if (read_file(path, old, sizeof old) >= 0 && !strcmp(old, cur)) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(cur, 1, strlen(cur), f) == strlen(cur);
    fclose(f);
    return ok;
}

bool player_settings_apply(const char *dir, const char *who) {
    static char txt[8192], keep[8192];
    char path[1200];
    if (!io.apply || !dir || !*dir) return false;
    file_path(dir, path, sizeof path);
    if (read_file(path, txt, sizeof txt) <= 0) return false;
    player_settings_filter(txt, keep, sizeof keep);   // (only player keys are ever applied, whatever the file says: a file from another device can't set the stream or the rom path)
    int n = keep[0] ? io.apply(keep) : 0;
    fprintf(stderr, "[player] settings from %s: %d applied (%s)\n", who ? who : "?", n, path);
    return n > 0;
}

void player_settings_headset_dir(const char *dir) {
    pthread_mutex_lock(&m);
    snprintf(sdir, sizeof sdir, "%s", dir ? dir : "");
    headset = dir && *dir;
    char d[1100];
    snprintf(d, sizeof d, "%s", sdir);
    pthread_mutex_unlock(&m);
    if (d[0]) player_settings_write(d);
}

bool player_settings_session_start(const char *dir) {
    char path[1200], probe[16];
    file_path(dir, path, sizeof path);
    if (read_file(path, probe, sizeof probe) < 0) {
        fprintf(stderr, "[player] the headset sent no player settings (%s): this compute's own are used\n", path);
        return false;
    }
    pthread_mutex_lock(&m);
    bool had = active;
    pthread_mutex_unlock(&m);
    if (!had && io.dump) io.dump(PLAYER_KEYS, PLAYER_NKEYS, own, sizeof own);   // (a second headset's session keeps the first's saved original)
    player_settings_apply(dir, "the headset");
    pthread_mutex_lock(&m);
    active = true, headset = false;
    snprintf(sdir, sizeof sdir, "%s", dir);
    pthread_mutex_unlock(&m);
    if (io.save) io.save();
    return true;
}

void player_settings_session_end(void) {
    pthread_mutex_lock(&m);
    bool had = active;
    active = false;
    pthread_mutex_unlock(&m);
    if (!had) return;
    int n = io.apply ? io.apply(own) : 0;
    fprintf(stderr, "[player] the headset left: this compute's own %d player settings are back\n", n);
    if (io.save) io.save();
}

bool player_settings_session_active(void) {
    pthread_mutex_lock(&m);
    bool a = active;
    pthread_mutex_unlock(&m);
    return a;
}

void player_settings_on_saved(void) {
    pthread_mutex_lock(&m);
    bool on = active || headset;
    char d[1100];
    snprintf(d, sizeof d, "%s", sdir);
    pthread_mutex_unlock(&m);
    if (on) player_settings_write(d);
}
