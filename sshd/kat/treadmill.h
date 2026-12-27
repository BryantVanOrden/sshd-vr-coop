// Treadmill -> left stick, game independent. Ported from the sister Breath of the Wild project's runtime/xr/treadmill.c : the KAT speed curve, the dead zone, the
// sprint hysteresis, the heading rotation and the recenter are kept; everything that needed that game (settings, XrPad, the stereo head turn, backflip, game state) is gone.
// The runtime calls sshd_treadmill_stick() once per input poll for each VR player whose plan entry has "kat" on (sshd/plan: PlanPlayer.kat), before the game reads the pad.
#ifndef SSHD_TREADMILL_H
#define SSHD_TREADMILL_H
#include <stdbool.h>

#include "kat.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_TM_MAX_PLAYERS 4

// ---- TODO(sshd) tunables: SSHD's walk / run / dash response has NOT been measured yet. The values below come from another game so the
// treadmill works from day one; replace them after a measuring session in SSHD (stick magnitude -> Link's speed, the walk-to-run switch, the dash button).
#define SSHD_TM_RUN_MPS        6.0f   // TODO(sshd): treadmill speed (m/s, in the decoder's unit) that maps to a full stick
#define SSHD_TM_DASH_MPS       8.5f   // TODO(sshd): speed that also holds the dash button (SSHD: the stamina-gauge sprint), with 10% hysteresis
#define SSHD_TM_DEADZONE       0.10f  // fraction of run speed below which the stick stays 0
#define SSHD_TM_WALK_MAX_MAG   0.50f  // TODO(sshd): stick magnitude up to which SSHD's Link walks instead of running (check in game; the curve is flat below it)
#define SSHD_TM_RUN_MIN_MAG    0.60f  // TODO(sshd): stick magnitude from which SSHD's Link runs

enum { SSHD_GAIT_STAND = 0, SSHD_GAIT_WALK = 1, SSHD_GAIT_RUN = 2 };
int sshd_treadmill_gait(float stick_mag);   // what SSHD's Link does at this stick magnitude (uses the TODO walk / run thresholds)

enum { SSHD_TM_DIR_CAMERA = 0, SSHD_TM_DIR_BODY = 1 };   // forward = the game camera (the headset's turn is already in it, so no extra turn) / the KAT's body heading

typedef struct {
    float run_mps, dash_mps, deadzone, scale;   // scale: multiplies the final stick magnitude (clamped to 1)
    int dir;                                    // SSHD_TM_DIR_*
} SshdTreadmillCfg;

// ---- per player: every player has their OWN config, state (dash hysteresis, recenter) and, in the runtime build, their OWN treadmill (a KatReader). Two players on one PC
// (two people, one treadmill each) never share any of it. A player index outside 0..SSHD_TM_MAX_PLAYERS-1 has no treadmill.
void sshd_treadmill_default_cfg(SshdTreadmillCfg *c);
bool sshd_treadmill_set_player_cfg(int player, const SshdTreadmillCfg *c);   // sanitised (non-positive speeds -> defaults, dash >= run, deadzone 0..0.9, scale 0..4); false: bad player
bool sshd_treadmill_get_player_cfg(int player, SshdTreadmillCfg *c);
void sshd_treadmill_set_cfg(const SshdTreadmillCfg *c);   // the same config for every player (convenience)
float sshd_treadmill_curve(float x);          // fraction of run speed (0..1+) -> stick magnitude 0..1: the measured shape, TODO(sshd) re-measure

// The pure mapping (what the tests drive): the reader's state in, a left stick out. lx: right positive, ly: forward positive, both -1..1. Backward speed (negative) gives a NEGATIVE ly
// (Link walks back), never forward. cam_yaw: where the game camera / the head looks now, radians, left positive (the same convention as KatState.heading); only DIR_BODY uses it:
// the stick is turned by (body heading - heading at the last recenter) + (camera yaw at the last recenter) - (camera yaw now), so the body's direction holds while the camera turns;
// the first sample of a player counts as a recenter ("plug and play": where the body points now is where the camera looks now).
// Returns true when the treadmill owns the stick (walking or moving; false = idle / unplugged / not connected / bad player: the caller keeps the gamepad's stick).
bool sshd_treadmill_map(int player, const SshdTreadmillCfg *c, const KatState *ks, float cam_yaw, float *lx, float *ly, bool *dash);
// The same with the player's stored config, and "in_world" (out of the world, menus and cutscenes, the treadmill keeps out). No SDL, no device: the part the tests cover.
bool sshd_treadmill_step(int player, bool in_world, const KatState *ks, float cam_yaw, float *lx, float *ly, bool *dash);
void sshd_treadmill_recenter(int player);     // the player's current heading and camera yaw become "straight ahead" (dir == BODY)
void sshd_treadmill_reset(int player);        // forget the player's state (recenter, dash); config stays

// The runtime hook (Windows / Linux / Android). Not compiled when SSHD_TREADMILL_PURE is defined (tests that do not link kat.c / SDL).
// attach: this player's treadmill ("" auto, "off", or a serial such as C3RA00000001) and name; a player without attach has NO treadmill. detach stops it.
bool sshd_treadmill_attach(int player, const char *device, const char *player_name);
void sshd_treadmill_set_who(int player, int who);   // after attach: player 1 or 2: "" (auto) means that person's own treadmill while it is plugged in (kat.h kat_home)
void sshd_treadmill_using(int player, char *serial, int sn);   // the serial in use now, "" none (cheap: does not poll)
void sshd_treadmill_detach(int player);
bool sshd_treadmill_stick_ex(int player, bool in_world, float cam_yaw, float *lx, float *ly, bool *dash);   // polls THIS player's reader, then sshd_treadmill_step
void sshd_treadmill_stick(int player, float cam_yaw, float *lx, float *ly);
void sshd_treadmill_take(int player);         // "take the treadmill": from the other game on this computer that holds the one this player wants
// What a menu shows: the reader's state, the serial in use ("" none) and who holds the wanted one ("" nobody). false: no reader for this player.
bool sshd_treadmill_info(int player, KatState *ks, char *serial, int sn, char *other, int on);

#ifdef __cplusplus
}
#endif
#endif
