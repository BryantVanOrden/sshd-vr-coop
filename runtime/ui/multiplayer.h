// Multiplayer logic for the start screen (runtime/ui/multiplayer.mm); the page is drawn by runtime/ui/launcher.mm.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint64_t device_id;
    char host_name[24];
    char model[24];
    char addr[80];      // "ip:port"
    int host_look;      // 0 Link, 1 Zelda
    bool full;          // already has a partner
} MpGame;
bool mp_name_ok(const char *name);          // 1-23 bytes, something visible, no control characters
void mp_name_set(const char *name);         // trimmed and saved (settings player_name)
void mp_lobby_open(void);                   // listen for hosted games (the Multiplayer page is open)
void mp_lobby_close(void);                  // stop (frees the presence port)
int mp_lobby_games(MpGame *out, int max);   // the games being hosted on the network now
void mp_clear_run_env(void);                // single player: no co-op switches for this run
void mp_run_env(const char *name, const char *value);   // a switch for this run only (mp_clear_run_env takes it back)
void mp_join_own(const char *addr, int look);              // join on my own save (no world fetch)
void mp_start_host(int look);               // this run hosts (then PLAY)
bool mp_join_begin(const char *addr, const char *host_name, uint64_t host_id, int look);  // fetch the host's world
int mp_join_poll(float *progress, char *msg, size_t cap);  // COOP_FETCH_* (runtime/coop/coop_world.h)
void mp_join_cancel(void);
void mp_join_finish(void);                  // after DONE: this run joins (then PLAY)
#ifdef __cplusplus
}
#endif
