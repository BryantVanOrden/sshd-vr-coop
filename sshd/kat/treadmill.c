// Treadmill -> left stick for SSHD: see treadmill.h. Ported from the sister Breath of the Wild project's runtime/xr/treadmill.c; rewritten for per-player config / state / reader.
#include "treadmill.h"

#include <math.h>
#include <string.h>

#define PI_F 3.14159265f
// stick magnitude (the game's) against the walking speed as a fraction of run_mps. Measured on a C3 Core.
// TODO(sshd): re-measure for SSHD, see the SSHD_TM_* tunables in treadmill.h.
#define KAT_CURVE {0.0f, 0.0f}, {0.07f, 0.30f}, {0.43f, 0.50f}, {0.57f, 0.70f}, {0.71f, 0.80f}, {0.86f, 0.90f}, {1.0f, 1.0f}

typedef struct { SshdTreadmillCfg cfg; bool dash, yaw0_set; float yaw0, cam0, last_heading, last_cam; } Player;
static Player P[SSHD_TM_MAX_PLAYERS];
static bool g_init;

void sshd_treadmill_default_cfg(SshdTreadmillCfg *c) { *c = (SshdTreadmillCfg){SSHD_TM_RUN_MPS, SSHD_TM_DASH_MPS, SSHD_TM_DEADZONE, 1.0f, SSHD_TM_DIR_CAMERA}; }
static void init_once(void) {
    if (g_init) return;
    g_init = true;
    for (int i = 0; i < SSHD_TM_MAX_PLAYERS; i++) sshd_treadmill_default_cfg(&P[i].cfg);
}
static bool ok_player(int p) { return p >= 0 && p < SSHD_TM_MAX_PLAYERS; }
static float finite_or(float v, float d) { return isfinite(v) ? v : d; }
bool sshd_treadmill_set_player_cfg(int player, const SshdTreadmillCfg *in) {
    if (!ok_player(player) || !in) return false;
    init_once();
    SshdTreadmillCfg c = *in, d;
    sshd_treadmill_default_cfg(&d);
    c.run_mps = finite_or(c.run_mps, 0) > 0 ? c.run_mps : d.run_mps;
    float dd = finite_or(c.dash_mps, 0);
    c.dash_mps = dd >= c.run_mps ? dd : (d.dash_mps > c.run_mps ? d.dash_mps : c.run_mps);   // (the dash starts at or above the run speed)
    c.deadzone = finite_or(c.deadzone, d.deadzone) < 0 ? 0 : c.deadzone > 0.9f ? 0.9f : finite_or(c.deadzone, d.deadzone);
    c.scale = finite_or(c.scale, 1.0f) < 0 ? 0 : c.scale > 4.0f ? 4.0f : finite_or(c.scale, 1.0f);
    if (c.dir != SSHD_TM_DIR_CAMERA && c.dir != SSHD_TM_DIR_BODY) c.dir = SSHD_TM_DIR_CAMERA;
    P[player].cfg = c;
    return true;
}
bool sshd_treadmill_get_player_cfg(int player, SshdTreadmillCfg *c) {
    if (!ok_player(player) || !c) return false;
    init_once();
    *c = P[player].cfg;
    return true;
}
void sshd_treadmill_set_cfg(const SshdTreadmillCfg *c) { for (int i = 0; i < SSHD_TM_MAX_PLAYERS; i++) sshd_treadmill_set_player_cfg(i, c); }

float sshd_treadmill_curve(float x) {
    static const struct { float x, m; } k[] = {KAT_CURVE};
    const int n = (int)(sizeof k / sizeof *k);
    if (x <= k[0].x) return k[0].m;
    for (int i = 1; i < n; i++)
        if (x <= k[i].x) return k[i - 1].m + (k[i].m - k[i - 1].m) * (x - k[i - 1].x) / (k[i].x - k[i - 1].x);
    return 1.0f;
}

int sshd_treadmill_gait(float m) { return m <= 0.0f ? SSHD_GAIT_STAND : m <= SSHD_TM_WALK_MAX_MAG ? SSHD_GAIT_WALK : m >= SSHD_TM_RUN_MIN_MAG ? SSHD_GAIT_RUN : SSHD_GAIT_WALK; }

static void rotate(float *x, float *y, float a) {   // a: radians, left positive (forward turns toward -x)
    float c = cosf(a), s = sinf(a), nx = *x * c - *y * s, ny = *x * s + *y * c;
    *x = nx, *y = ny;
}

bool sshd_treadmill_map(int player, const SshdTreadmillCfg *c, const KatState *ks, float cam_yaw, float *lx, float *ly, bool *dash) {
    if (dash) *dash = false;
    if (!ok_player(player) || !c) return false;   // (no player, no treadmill: never another player's)
    init_once();
    Player *pl = &P[player];
    // no treadmill, or one that does not move (idle: asleep / nobody on it / receiver gone): the gamepad's stick stays the player's
    if (!ks || !ks->connected || ks->idle) { pl->dash = false; return false; }
    float speed = finite_or(ks->speed, 0.0f), heading = finite_or(ks->heading, 0.0f);
    cam_yaw = finite_or(cam_yaw, 0.0f);
    float mag;    // stick magnitude 0..1, always >= 0; the direction (forward / backward) is applied below
    bool dsh = false;
    if (ks->raw_stick) mag = fabsf(speed) > 1.0f ? 1.0f : fabsf(speed), dsh = ks->raw_sprint && speed > 0;   // (the simulation's calibration steps: a stick magnitude, signed)
    else {
        float x = fabsf(speed) / c->run_mps;
        mag = x < c->deadzone ? 0.0f : sshd_treadmill_curve(x) * c->scale;
        // dash only forward, with a little hysteresis (on at the threshold, off 10% below it)
        dsh = speed >= c->dash_mps || (pl->dash && speed >= 0.9f * c->dash_mps);
    }
    pl->dash = dsh;
    if (mag > 1.0f) mag = 1.0f;
    float ox = 0, oy = speed < 0 ? -mag : mag;   // (backward on the treadmill: Link walks back, whatever the unit)
    if (ks->has_heading) {
        pl->last_heading = heading, pl->last_cam = cam_yaw;
        if (c->dir == SSHD_TM_DIR_BODY) {
            if (!pl->yaw0_set) pl->yaw0_set = true, pl->yaw0 = heading, pl->cam0 = cam_yaw;   // plug and play: the body's current direction is where the camera looks now
            if (ks->recenter) pl->yaw0 = heading, pl->cam0 = cam_yaw;
            rotate(&ox, &oy, remainderf((heading - pl->yaw0) + (pl->cam0 - cam_yaw), 2 * PI_F));
        }
    }
    float mu = sqrtf(ox * ox + oy * oy);
    if (mu > 1.0f) ox /= mu, oy /= mu;
    *lx = ox, *ly = oy;
    if (dash) *dash = dsh;
    return true;
}

void sshd_treadmill_recenter(int player) {
    if (!ok_player(player)) return;
    P[player].yaw0 = P[player].last_heading, P[player].cam0 = P[player].last_cam, P[player].yaw0_set = true;
}
void sshd_treadmill_reset(int player) {
    if (!ok_player(player)) return;
    init_once();
    SshdTreadmillCfg c = P[player].cfg;
    memset(&P[player], 0, sizeof P[player]);
    P[player].cfg = c;
}

bool sshd_treadmill_step(int player, bool in_world, const KatState *ks, float cam_yaw, float *lx, float *ly, bool *dash) {
    if (dash) *dash = false;
    if (!ok_player(player) || !in_world) return false;   // out of the world (menus, the map, cutscenes) the gamepad's stick is the cursor: the treadmill keeps out
    init_once();
    float x = 0, y = 0;
    bool d = false;
    if (!sshd_treadmill_map(player, &P[player].cfg, ks, cam_yaw, &x, &y, &d)) return false;
    *lx = x, *ly = y;
    if (dash) *dash = d;
    return true;
}

#ifndef SSHD_TREADMILL_PURE
static KatReader *R[SSHD_TM_MAX_PLAYERS];   // one reader per player
bool sshd_treadmill_attach(int player, const char *device, const char *player_name) {
    if (!ok_player(player)) return false;
    sshd_treadmill_detach(player);
    R[player] = kat_reader_open(device, player_name, 1.0f);
    sshd_treadmill_reset(player);
    return R[player] != NULL;
}
void sshd_treadmill_detach(int player) {
    if (!ok_player(player) || !R[player]) return;
    kat_reader_close(R[player]);
    R[player] = NULL;
}
bool sshd_treadmill_stick_ex(int player, bool in_world, float cam_yaw, float *lx, float *ly, bool *dash) {
    if (dash) *dash = false;
    if (!ok_player(player) || !R[player]) return false;   // no treadmill attached to this player
    KatState ks;
    kat_reader_poll(R[player], &ks, in_world);
    return sshd_treadmill_step(player, in_world, &ks, cam_yaw, lx, ly, dash);
}
void sshd_treadmill_set_who(int player, int who) { if (ok_player(player) && R[player]) kat_reader_set_player(R[player], who); }
void sshd_treadmill_using(int player, char *serial, int sn) {
    char other[48];
    if (sn > 0) serial[0] = 0;
    if (ok_player(player) && R[player]) kat_reader_using(R[player], serial, sn, other, sizeof other);
}
void sshd_treadmill_take(int player) { if (ok_player(player) && R[player]) kat_reader_take(R[player]); }
bool sshd_treadmill_info(int player, KatState *ks, char *serial, int sn, char *other, int on) {
    memset(ks, 0, sizeof *ks), serial[0] = 0, other[0] = 0;
    if (!ok_player(player) || !R[player]) return false;
    kat_reader_poll(R[player], ks, false);
    kat_reader_using(R[player], serial, sn, other, on);
    return true;
}
// The function the runtime calls (TODO(sshd): hook from the input poll in runtime/, per VR player whose plan entry has kat on; the dash result goes to the A-dash button).
void sshd_treadmill_stick(int player, float cam_yaw, float *lx, float *ly) { sshd_treadmill_stick_ex(player, true, cam_yaw, lx, ly, NULL); }
#endif
