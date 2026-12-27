/* coop_session.h - the game-independent half of a co-op session: turns the transport's notices into toasts / hooks, keeps the partner's world id
 * (which stage / room the other player is in) and resends ours after every (re)connect, and routes the game's reliable events.
 * The sister Breath of the Wild project's coop_session.c also downloaded the host's save and rebooted the game into it: that is game and save specific, so here it is only a hook
 * (`on_connected`, see the TODO in README.md). Not thread-bound: call coop_session_tick() from the runtime's co-op thread (about 20 Hz is plenty);
 * the getters are thread safe. */
#ifndef COOP_SESSION_H
#define COOP_SESSION_H

#include "coop_net.h"

#ifdef __cplusplus
extern "C" {
#endif

#define COOP_WORLD_MAX 16

/* toast kinds (what to tell the player once) */
enum { COOP_SES_N_NONE, COOP_SES_N_HOSTING, COOP_SES_N_PARTNER_JOINED, COOP_SES_N_PARTNER_LOST, COOP_SES_N_PARTNER_BACK, COOP_SES_N_JOINED,
       COOP_SES_N_REFUSED, COOP_SES_N_ENDED, COOP_SES_N_PARTNER_WORLD /* the partner changed stage / room */ };

typedef struct {
    void *user;
    /* the runtime thread that calls coop_session_tick */
    void (*on_notice)(void *user, int kind, const char *name, int arg);  /* arg: COOP_REFUSE_* for REFUSED, the role for JOINED / PARTNER_JOINED */
    void (*on_partner_world)(void *user, const uint8_t *id, int len);    /* the partner's world id changed (opaque: sshd_wire's SshdWorldId) */
    void (*on_event)(void *user, uint16_t type, const uint8_t *data, int len);  /* the game's reliable events (type >= COOP_EV_GAME_FIRST) */
    void (*on_connected)(void *user, bool host, int my_role, int partner_role);  /* TODO(sshd): start the save / stage sync from here */
} CoopSessionHooks;

typedef struct CoopSession CoopSession;
CoopSession *coop_session_create(CoopNet *net, const CoopSessionHooks *hooks);
void coop_session_destroy(CoopSession *s);
void coop_session_tick(CoopSession *s);
/* what we are in: sent to the partner now and again after every reconnect (a reliable COOP_EV_WORLD event) */
void coop_session_set_world(CoopSession *s, const uint8_t *id, int len);
bool coop_session_partner_world(CoopSession *s, uint8_t *out, int cap, int *len);
bool coop_session_same_world(CoopSession *s);   /* both worlds known and byte-equal */
bool coop_session_send_event(CoopSession *s, uint16_t type, const void *data, int len);  /* game events: type >= COOP_EV_GAME_FIRST */
bool coop_session_connected(CoopSession *s);
const char *coop_session_notice_text(int kind);

#ifdef __cplusplus
}
#endif
#endif
