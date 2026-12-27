// The treadmills over Wi-Fi: the PC the KAT receivers are plugged into reads them (sshd/tools/treadmill_link) and sends each headset its own player's walking; the game runs on the
// headset. The headset looks for the PC by a broadcast (HELLO), the PC answers with STATE, 60 a second, to whoever said HELLO in the last 4 s. Nothing to set up on either side.
//   UDP 47840 on the PC. HELLO: who I am (a random id), which player (1 / 2, and whether that is certain: a co-op room says it), the treadmill wanted ("" automatic, or a serial).
//   STATE: the treadmill this headset has, its KatState, and the list of all treadmills for the settings page.
// Lost packets: the last speed holds for 0.3 s, then the player stands; after 1 s the treadmill is gone and the stick walks. No dependency on SDL, no game code.
#ifndef KAT_LINK_H
#define KAT_LINK_H
#include <stdbool.h>
#include <stdint.h>

#include "kat.h"
#ifdef __cplusplus
extern "C" {
#endif

#define KL_PORT 47840
#define KL_CLIENTS 4
#define KL_DEVS 4
#define KL_HOLD_MS 300
#define KL_GONE_MS 1000
#define KL_CLIENT_TIMEOUT_MS 4000

typedef struct { char serial[16]; bool busy; } KlDev;   // busy: walks somebody else

// ---- the headset's side. Not thread safe: one caller at a time.
typedef struct KlClient KlClient;
KlClient *kl_client_open(const char *host /* "" look for it on the LAN, or an IPv4 address[:port] */);   // NULL: no socket
void kl_client_close(KlClient *c);
// Once per input poll: takes what has arrived and says HELLO when it is due. true: a PC answers (whatever its treadmill does); *out as from a reader (connected false: none for me).
bool kl_client_poll(KlClient *c, uint64_t now_ms, int who, bool sure, const char *want, KatState *out);
void kl_client_take(KlClient *c);                            // "take the treadmill" from a game on the PC
const char *kl_client_serial(const KlClient *c);             // the treadmill that walks me, "" none
const char *kl_client_other(const KlClient *c);              // who has the one I want, "" nobody
int kl_client_devices(const KlClient *c, KlDev *d, int max);

// ---- the PC's side
// (pure, tested) which treadmill each headset gets. A chosen serial first, then a player known for certain gets their own one, then the others: the one they have, their own, any free one.
// Nobody shares one; a player known for certain never loses their own to a guess. out[i]: index into serials, -1 none.
typedef struct { char want[16]; int who; bool sure; int cur; } KlAsk;
void kl_assign(int n, const KlAsk *ask, int nd, const char serials[][16], int *out);

// reads one treadmill: fills ks; other: the game holding it. take: get it from that game
typedef void (*KlRead)(void *u, const char *serial, bool take, KatState *ks, char *other, int on);
typedef struct KlServer KlServer;
KlServer *kl_server_open(uint16_t port, void (*log)(const char *line));
void kl_server_close(KlServer *s);
uint16_t kl_server_port(const KlServer *s);
int kl_server_step(KlServer *s, uint64_t now_ms, int nd, const char serials[][16], KlRead read, void *u);   // 60 times a second; returns the number of headsets
#ifdef __cplusplus
}
#endif
#endif
