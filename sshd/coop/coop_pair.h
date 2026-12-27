/* coop_pair.h - "Play together" for SSHD: the driver that does what coop_pair_core decides (host a pair room, join the partner's, give a room up,
 * try again after a loss). Ported from the sister Breath of the Wild project's runtime/coop_pair.c with the settings / plan / session coupling replaced by this struct and hooks.
 * Thread: the runtime's co-op thread calls coop_pair_driver_tick() about 10 times a second (it owns the presence settings and starts / stops the
 * CoopNet session). The answer / join / left calls come from the UI thread; everything is mutex-free because the driver is single threaded: call them
 * from the same thread, or wrap them. */
#ifndef COOP_PAIR_H
#define COOP_PAIR_H

#include "coop_net.h"
#include "coop_pair_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *user;
    bool (*game_up)(void *user);   /* a network may be started: the game runs with co-op on */
    bool (*in_world)(void *user);  /* the player's save is loaded and a stage is up */
    /* PAIR_N_* notices once each: joining, lost, back, update needed, partner joined, gave up */
    void (*notice)(void *user, int pair_notice, const char *name);
    /* "Join" made this device a trusted partner: the runtime stores the list (ids[], at most 4) */
    void (*trusted_changed)(void *user, const uint64_t *ids, int n);
    void (*log)(void *user, const char *line);
} CoopPairHooks;

typedef struct {
    bool enabled;              /* "Find my partner automatically" */
    bool usually_host, auto_trusted;
    uint64_t trusted[4];
    int ntrusted;
    char saved_addr[64];       /* the last partner address ("ip:port"), tried when no presence is heard */
    int session_port;          /* the pair room's port: 0 = COOP_PORT_SESSION; -1 any (tests) */
    char name[COOP_NAME_LEN];
    char model[COOP_MODEL_LEN];
    uint8_t role;
    CoopPairHooks hooks;
} CoopPairCfg;

typedef struct CoopPairDriver CoopPairDriver;
CoopPairDriver *coop_pair_driver_create(CoopNet *net, const CoopPairCfg *cfg);
void coop_pair_driver_destroy(CoopPairDriver *d);
void coop_pair_driver_tick(CoopPairDriver *d);                 /* ~10 Hz */
void coop_pair_driver_set_cfg(CoopPairDriver *d, const CoopPairCfg *cfg);  /* the settings changed (name, role, trusted...) */
void coop_pair_driver_answer(CoopPairDriver *d, bool join);    /* the question "<name> is playing as Zelda. Join their world?" */
void coop_pair_driver_join(CoopPairDriver *d, uint64_t device_id);  /* the big Join button */
void coop_pair_driver_left(CoopPairDriver *d);                 /* the player left the partner's world on purpose */
void coop_pair_driver_view(CoopPairDriver *d, CoopPairView *out, CoopPeer *partner, bool *partner_valid);
const char *coop_pair_status_name(int status);

#ifdef __cplusplus
}
#endif
#endif
