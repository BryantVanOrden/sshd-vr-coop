// Co-op world transfer and per-player records (implemented in runtime/coop/coop_world.c).
// The start screen (runtime/ui/multiplayer.mm) uses the guest-side calls before the game boots.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Player identity: settings player_name (char[24], required) and player_look (0 Link, 1 Zelda).
// --- Guest, BEFORE the game boots (called by the start screen; runs its own short-lived CoopNet, thread-safe polling) ---
enum { COOP_FETCH_IDLE, COOP_FETCH_CONNECTING, COOP_FETCH_RECEIVING, COOP_FETCH_DONE, COOP_FETCH_FAILED };
typedef struct { int state; float progress; /* 0..1 */ char msg[160]; /* a sentence for the player */ } CoopFetchView;
// Fetch the host's world (its current save file) and this player's own record from the host, write them into save_dir, prepared so that
// booting with LARECOMP_SAVE_DIR=save_dir (+ the env from coop_world_guest_env) shows the host's world with THIS player's own items / chests /
// personal flags (from the host's stored record for player_name, else from this device's previous copy, else fresh).
bool coop_world_fetch_start(const char *host_addr /* "ip[:port]" */, const char *player_name, int role /* 0 Link 1 Zelda */, const char *save_dir);
void coop_world_fetch_poll(CoopFetchView *out);
void coop_world_fetch_cancel(void);
// The guest's save folder for one host's world: <data root>/coop/<host name>-<host device id hex>/ (created).
void coop_world_guest_dir(const char *host_name, uint64_t host_device_id, char *out, size_t cap);
// The env switches the start screen must set for the guest's run after a DONE fetch ("NAME=value" strings, NULL-terminated array).
const char *const *coop_world_guest_env(void);

// ---- later additions (everything above is the base interface) ----
// This device's stable co-op id (made once, kept in <data root>/coop_device_id). Put it in EVERY CoopNetCfg.device_id (the start screen's presence listener too)
// so a host's presence id is the same one the guest's folder name <host name>-<id> was built from, run after run.
uint64_t coop_world_device_id(void);
// The player's name: env LARECOMP_COOP_NAME (set by coop_world_guest_env), else settings player_name; "" when neither is set.
const char *coop_world_player_name(void);
// Without the start screen: a guest launched with LARECOMP_COOP=join:<addr> and LARECOMP_COOP_FETCH=1 (+ LARECOMP_COOP_NAME, LARECOMP_COOP_ROLE, LARECOMP_SAVE_DIR) runs the fetch
// on the game thread at the first mount of the save data (runtime/services/fs.c), waits up to 60 s, then boots on the prepared save. True: the world was fetched.
bool coop_world_fetch_if_requested(const char *save_dir);
// ---- in game (runtime/coop/coop_sshd.c; the co-op thread calls these, except coop_world_save_written) ----
struct CoopNet;
void coop_world_game_start(bool host, const char *my_name, int look);
void coop_world_game_event(uint16_t type, const uint8_t *data, int len);   // reliable event 96..111 from the partner
void coop_world_game_tick(struct CoopNet *n);                                // ~20 Hz
void coop_world_game_stop(void);
// ---- "Join <partner> here": the catch-up of a player who is behind in the story. Either side, in game, over the running session:
// the partner's current save file is fetched, my own items / chests / pouch / hearts are laid over it (sshd_world_compose_save), and the game boots again
// in place on that file, at the place the partner last saved. Nothing happens by itself: the player asks (menu), and the reload waits for a calm moment.
enum { COOP_JOIN_IDLE, COOP_JOIN_ASKING, COOP_JOIN_RECEIVING, COOP_JOIN_READY, COOP_JOIN_FAILED, COOP_JOIN_REBOOTING };
void coop_world_forget_join(void);                    // leaving for the start screen: the switches Join set for its own reboot go
bool coop_world_live_wanted(void);                        // a partner is joining: hand over the state being played at a calm moment
void coop_world_offer_live(const uint8_t *data, int slot);   // the live save file's data (SSHD_SAVE_SLOT_DATA bytes) and its number
void coop_world_live_opening(bool opening);               // my live file is still the opening's: a partner who joins waits for the first save
bool coop_world_take_note(char *msg, size_t cap);         // a line to show, once: joined on the last save only / waiting for the opening / a partner waits for mine
bool coop_world_join_request(void);                  // any thread; false: no session / one is already running
int coop_world_join_state(char *msg, size_t cap);    // any thread; msg (may be NULL) = a sentence for the player
void coop_world_join_cancel(void);                   // any thread: give up before the reload
// Game thread, when the state is READY and the game is calm (no scene): writes the save file, sets the next boot to load it, asks for the reboot. True: asked.
bool coop_world_join_commit(int my_step);
// Any thread (runtime/services/fs.c): the game wrote wiiking2.sav. Once the file has been quiet for 2 s the partner is told, and a guest uploads its record.
void coop_world_save_written(void);
#ifdef __cplusplus
}
#endif
