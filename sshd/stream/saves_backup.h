// Automatic save backups (ported from the sister Breath of the Wild project's saves_backup.c, now testable on its own): the player's whole save folder ("save/", every
// slot, and "coop/": the co-op session folder) is copied to <base>/save-backups/YYYYMMDD-HHMMSS-<reason>/. <base> is the data root (the working
// directory, runtime/paths.c) unless a test sets another. A failed backup never blocks play: it logs and returns false.
//
// Rotation: keep the newest 10 (KEEP). An older one is deleted only if it is over 24 h old, or if the backups left still cover 3 different days. So a
// burst of backups in one day (several co-op sessions) never pushes out the days before it. Reasons: "session-enter" / "session-leave" (co-op),
// "auto" (the first start of a day), "before-restore" (a restore backs up what it replaces).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    char name[80];    // the folder's name
    char reason[48];  // "session-enter", "session-leave", "auto", "before-restore"
    long when;        // seconds since the epoch (the name's local time)
} SavesBackup;

// The data root the backups live under (default "."); the save lock: lock() true = the game is not writing a save and the caller holds it, unlock() lets it go.
// Both optional (NULL: no lock: tests, the start screen).
void saves_backup_config(const char *base, bool (*lock)(void), void (*unlock)(void));
// The clock the rotation and the names use (default time(NULL)); a test sets its own.
void saves_backup_set_clock(long (*now)(void));
// Which folders of <base> a backup holds (default: every folder a player's game can be in: save, save_play, save_100, save_ours*, save_new*, coop); the folders that exist are copied.
void saves_backup_set_folders(const char *const *names, int n);

// Copies the saves now. lock: take the save lock for the copy (false: the caller holds it). Then rotates.
bool saves_backup_make(const char *reason, bool lock);
// Once at app start (a thread): a backup with the reason "auto" if the newest is over 24 h old (or none) and saves exist.
void saves_backup_startup(void);
// The same, in the calling thread (tests).
bool saves_backup_daily(void);
// Rotation alone (after a make).
void saves_backup_rotate(void);
// Newest first. Returns how many (at most max).
int saves_backup_list(SavesBackup *out, int max);
// Restores that backup (first backing up the current saves as "before-restore"). Call it while no game runs (the start screen).
bool saves_backup_restore(const char *name);
#ifdef __cplusplus
}
#endif
