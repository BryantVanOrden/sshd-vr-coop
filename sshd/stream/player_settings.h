// The player's own settings follow the player (ported from the sister Breath of the Wild project's compute_app.c PLAYER_KEYS). The game runs on the compute (the PC or
// the phone), so the settings it plays with are the compute's: the player's own (name, look, left-handed, HUD and comfort, language, colours...) would stay behind on the
// headset. They travel as one small file next to the save, <save dir>/player_settings.ini. The save sync (save_sync.c savemerge: "other files: the later one wins") carries
// it both ways, so whichever side changed it last wins: the headset's go to the compute at connect, a change made in the streamed menu comes back with the next sync.
//   headset: keeps the file current (player_settings_headset_dir + player_settings_on_saved) and applies the compute's copy when it arrives (player_settings_apply)
//   compute: when the headset's working copy is ready it plays with the headset's player keys (its own are kept aside), and when the headset leaves they are put back
// The key list is PLAYER_KEYS: device, picture and network keys (resolution, upscaler, stream, rom paths, bindings, KAT serial) are NOT in it: they belong to the device.
// "prefix*" entries cover the VR keys by name (vr_hand, hud_*, comfort_*) as they are added to the settings. Pure C (no runtime): the settings come in through
// PlayerSettingsIO, so sshd/tests/test_save_safety.c runs all of it on its own.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PLAYER_SETTINGS_FILE "player_settings.ini"

typedef struct {
    int (*dump)(const char *const *keys, int nkeys, char *out, size_t cap);   // the ini lines of those keys ("prefix*" allowed); bytes written
    int (*apply)(const char *text);                                           // "key = value" lines applied now; lines
    void (*save)(void);                                                       // settings_save (after an apply); may be NULL
} PlayerSettingsIO;

extern const char *const PLAYER_KEYS[];
extern const int PLAYER_NKEYS;

// A key that is a player's (exact name or a "prefix*" match)
bool player_settings_key(const char *key);
// Of an ini's lines, those that name a player key; the bytes written (pure text filter)
int player_settings_filter(const char *ini, char *out, size_t cap);

void player_settings_set_io(const PlayerSettingsIO *io);
// The current player keys to <dir>/player_settings.ini, only when they differ from the file (an unchanged file keeps its time: the merge goes by it). true: written.
bool player_settings_write(const char *dir);
// <dir>/player_settings.ini applied to the settings; true: at least one line applied. who: for the log.
bool player_settings_apply(const char *dir, const char *who);

// Headset: this folder's file is kept current: written now, and again by every player_settings_on_saved.
void player_settings_headset_dir(const char *dir);
// Compute: the headset's working copy is ready: its player keys are used (this compute's own are kept aside). false: the headset sent none (the compute's own stay).
bool player_settings_session_start(const char *dir);
// Compute: the headset left: this compute's own values are back. Safe to call without a session.
void player_settings_session_end(void);
// Compute: a headset's keys are in use
bool player_settings_session_active(void);
// After the settings were saved (settings_save): the headset's file is rewritten; on a compute with a session the changes made in the streamed menu go into the working copy.
void player_settings_on_saved(void);
#ifdef __cplusplus
}
#endif
