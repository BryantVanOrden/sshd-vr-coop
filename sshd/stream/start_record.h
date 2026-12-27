/* start_record.h - what the headset's start menu remembers and reads (runtime/ui/start_menu.mm): the last game ("Continue"), the one-time take-over of the players' choices
 * from an older sshd.env, and the save folders with where / when / how many hearts. Pure C + stdio (sshd/tests/test_start_record.c). Save folders are only ever READ here. */
#ifndef SSHD_START_RECORD_H
#define SSHD_START_RECORD_H
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define START_RECORD_FILE "start_menu.ini"
enum { START_NONE, START_SOLO, START_HOST, START_JOIN };
typedef struct {
    int mode;           /* START_* (NONE: nothing played yet) */
    int role;           /* 0 Link, 1 Zelda */
    char save[256];     /* the save folder (relative to the data folder, or absolute) */
    char partner[24];   /* the partner's name ("" unknown) */
    char addr[80];      /* join: the host's address ("" = find by name) */
    bool taken;         /* the old sshd.env's choices have been taken over into the settings (done once) */
} StartRecord;
bool start_record_load(const char *path, StartRecord *r);   /* false: no file (r zeroed) */
bool start_record_save(const char *path, const StartRecord *r);

/* A game found on the network: is it the remembered partner's? 2 = by the partner's name, 1 = only by the address, 0 = no. The name counts first: an address
 * changes when the router hands out another one (the menu then joins the found one and remembers it). addr may carry ":port". */
int start_host_match(const StartRecord *r, const char *host_name, const char *addr);
/* Which of the n games on the network to join by itself: the best match; with no partner's name known yet (an older setup, or a typed address) also the only game there is.
 * -1: none. (When travelling the router is another one: the remembered address is nobody's.) */
int start_host_pick(const StartRecord *r, const char *const *host_names, const char *const *addrs, int n);

/* ---- the take-over. get(name) = the environment (sshd.env lines). A file is the PLAYERS' when it names a save folder and either the folder is one of theirs (save_ours*),
 * or LARECOMP_PLAYER_ENV=1, or it does not ask to skip the start screen. Then the menu shows (LARECOMP_NO_LAUNCHER from that file is dropped) and the player choices are
 * removed from the environment, so the settings (changed in the menus) rule; every other line of the file keeps working. */
typedef const char *(*StartEnvGet)(const char *name);
typedef struct {
    bool player;          /* the players' file */
    StartRecord rec;      /* the game it described */
    char settings[640];   /* "key = value" lines for skyrecomp.ini (applied once) */
} StartEnvTake;
extern const char *const START_PLAYER_VARS[];   /* NULL-terminated: to unset when take.player */
bool start_env_take(StartEnvGet get, StartEnvTake *out);   /* out->player */

/* ---- save folders */
typedef struct {
    bool found;           /* a usable game file is there */
    char stage[33];       /* the game's stage code ("F100") */
    int hearts;           /* heart containers */
    long long when;       /* last save, unix seconds */
} StartSave;
bool start_save_read(const char *folder, StartSave *out);   /* the newest used game file of <folder>/save_0/wiiking2.sav */
const char *start_place_name(const char *stage);            /* "Faron Woods"; "" unknown */
typedef struct { char dir[256]; StartSave s; } StartSaveEntry;
/* <root>/save, <root>/save_* and <root>/coop/<host>/ that hold a game, newest first. dir: relative to root. */
int start_save_list(const char *root, StartSaveEntry *out, int max);
/* A folder a player is shown: save, save_play, save_100, save_ours*, the menu's new games (save_new*) and hosts' worlds (coop/...). Others are test folders. */
bool start_save_is_players(const char *dir);
bool start_new_save_dir(const char *root, char *out, size_t cap);   /* a folder name with no game in it yet */
/* "Faron Woods, 6 hearts" + "Mon 21 Dec, 22:41"; place "New game" when nothing is there */
void start_save_text(const StartSave *s, char *place, size_t pcap, char *when, size_t wcap);
/* "Zelda, with Link" / "Link, playing alone" */
void start_who_text(const StartRecord *r, char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
