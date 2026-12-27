// KAT Walk treadmill -> Link's left stick (the call site of sshd/kat: kat.c reads the device, treadmill.c maps speed to a stick).
// Called once per input poll from runtime/hle/input.c (kat_sshd_stick). Off unless a treadmill is asked for:
//   - setting kat_enable (+ kat_serial: "" = the first free treadmill, or a serial such as C3RA00000001), the "Play together" tab / larecomp.ini; or
//   - a locked session plan that has the treadmill on for this device's player (runtime/ui/plan_tab.mm sets LARECOMP_KAT_PLAN=1 for the run; the serial is still kat_serial).
// LARECOMP_KAT=0 forces it off, LARECOMP_KAT=1 forces it on (serial from LARECOMP_KAT_SERIAL, else kat_serial). SSHD_KAT_SIM=<spec> feeds the reader without a treadmill (sshd/kat/kat.c).
// One game process = one player, so this always uses treadmill player 0.
// Whose treadmill: each of the two people has their own (kat.h kat_home, by serial) and with "Automatic" this game takes its player's own one, never the
// first found. The player who joins a co-op room is player 2, everybody else player 1; LARECOMP_KAT_PLAYER=1 / 2 says it outright. Run and dash speed are the calibration of the
// treadmill in use (kat.h kat_calib) unless the sliders were moved.
// Over Wi-Fi (sshd/kat/kat_link.h): a headset or phone looks for the PC that has the treadmills (sshd/tools/treadmill_link) and walks with what it sends, without being told to:
// only "Off" picked here, or LARECOMP_KAT=0, keeps it from looking. A treadmill plugged into the device itself is read when the setting is on and no PC sends one.
// LARECOMP_KAT_LINK=0 / 1 / <ip[:port]>: never / also on a PC / at that address.
// Heading. Default SSHD_TM_DIR_CAMERA: forward = where the game camera looks, cam_yaw 0. This stays right when the head drives the game camera
// (runtime/xr/xr_head.h, LARECOMP_SSHD_HEAD_GAME): the game's own stick handling is relative to its camera, and that camera already carries the head's yaw, so
// "stick forward" = "where the player looks" with no turn from us. LARECOMP_KAT_DIR=body selects SSHD_TM_DIR_BODY (walk where the body points while the head looks
// elsewhere); then the treadmill needs the camera's yaw, which this file takes from kat_sshd_set_cam_yaw(yaw) (radians, left positive: xr_head_set's yaw, the head
// relative to the game camera's own direction). TODO(sshd): nobody calls it yet - the caller of xr_head_set (runtime/xr, owned elsewhere) must also call
// kat_sshd_set_cam_yaw(yaw) with the same value; until then body mode sees a camera that never turns.
// Dash. SSHD's sprint is B held while running (measured on PC: B drains Link's stamina and runs about 1.3x, A does neither; the Loftwing's dash gauge,
// runtime/hle/dash_gauge.c, is the bird's own thing). kat_sshd_stick_ex reports the treadmill's dash flag (a fast run, 8.5 m/s with hysteresis: a placeholder,
// TODO(sshd) measure) and input.c holds B for it as long as kat_dash.h allows: B also lets go, drops and sheathes. LARECOMP_KAT_DASH=0 turns it off.
// in_world: input.c passes "no overlay menu, SSHD, not the start screen". The game's own menus and cutscenes have no cheap signal in this tree (game_in_play() is
// Link's Awakening only, SSHD always returns 1); the stick goes to the game's menu cursor there like any other stick. TODO(sshd): find the SSHD "player can act" flag.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "../../sshd/kat/kat_link.h"
#include "../../sshd/kat/treadmill.h"
#include "../../sshd/stream/net_shim.h"
#include "../rt.h"
#include "../settings.h"
#include "stick.h"

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;   // the input poll and the menu may be two threads, and a detach frees the reader
static time_t s_menu_t;           // the menu asked for the list last (its own reader, player 1 set to "off", lists the treadmills and takes none)
static bool s_menu_on;
static bool s_on;                 // a reader is attached
static char s_serial[16];         // what it was attached with (a change re-attaches)
static uint32_t s_polls;
static float s_run, s_dsh;        // the calibration of the treadmill in use
static bool s_dash = true;        // the dash flag may hold A
static volatile float s_cam_yaw;  // radians, left positive (body mode)
void kat_sshd_set_cam_yaw(float yaw) { s_cam_yaw = yaw; }
static KlClient *s_link;          // the PC's treadmills over Wi-Fi
static char s_link_want[16];
static bool s_linked;             // the PC answers

#ifdef __ANDROID__
#define LINK_DEFAULT true
#else
#define LINK_DEFAULT false        // (a PC reads its own receivers)
#endif
static bool link_want(char *want, size_t cap, const char **host) {
    const char *off = getenv("LARECOMP_KAT"), *l = getenv("LARECOMP_KAT_LINK"), *sn = getenv("LARECOMP_KAT_SERIAL");
    *host = l && strchr(l, '.') ? l : "";
    if ((off && off[0] == '0') || (l && !strcmp(l, "0")) || !(LINK_DEFAULT || (l && *l))) return false;
    snprintf(want, cap, "%s", sn && *sn ? sn : g_settings.kat_serial);
    if (!strcmp(want, "usb")) want[0] = 0;   // (what a device calls its own receiver: not one of the PC's)
    return strcmp(want, "off") != 0;
}

static int who(void) {
    const char *e = getenv("LARECOMP_KAT_PLAYER");
    if (e && (e[0] == '1' || e[0] == '2')) return e[0] - '0';
    const char *c = getenv("LARECOMP_COOP");
    return (c && *c ? !strncmp(c, "join:", 5) : g_settings.coop_enable && !g_settings.coop_host) ? 2 : 1;   // (as coop_sshd.c tells a guest)
}
static bool who_sure(void) {   // a co-op room or the environment says which player this is; alone it is a guess, and the PC gives way for one who knows
    const char *e = getenv("LARECOMP_KAT_PLAYER"), *c = getenv("LARECOMP_COOP");
    return (e && (e[0] == '1' || e[0] == '2')) || (c && *c ? strcmp(c, "0") != 0 : g_settings.coop_enable);
}
static void link_switch(void) {   // on or off, by the settings
    const char *host;
    const bool lw = link_want(s_link_want, sizeof s_link_want, &host);
    if (lw && !s_link) {
        s_link = kl_client_open(host);
        LOG("[kat] looking for the PC with the treadmills%s%s\n", host[0] ? " at " : " on the Wi-Fi", host);
    } else if (!lw && s_link) kl_client_close(s_link), s_link = NULL, s_linked = false;
}
static bool link_poll(KatState *ks) {   // true: the PC gives this player a treadmill
    memset(ks, 0, sizeof *ks);
    s_linked = s_link && kl_client_poll(s_link, ns_now_ms(), who(), who_sure(), s_link_want, ks);
    return s_linked && kl_client_serial(s_link)[0];
}
// the speeds of a full run / a dash on this player's treadmill: the one in use, else the one chosen, else their own
static void calib(float *run, float *dash) {
    char use[16] = "";
    if (s_link) snprintf(use, sizeof use, "%s", kl_client_serial(s_link));
    if (!use[0]) sshd_treadmill_using(0, use, sizeof use);
    const KatCalib *k = kat_calib_for(use[0] ? use : s_on ? s_serial : g_settings.kat_serial, who());
    SshdTreadmillCfg d;
    sshd_treadmill_default_cfg(&d);
    *run = k ? k->run : d.run_mps, *dash = k ? k->dash : d.dash_mps;
}

static bool want(char *serial, size_t cap) {
    const char *off = getenv("LARECOMP_KAT");
    if (off && off[0] == '0') return false;
    const char *plan = getenv("LARECOMP_KAT_PLAN");
    bool on = g_settings.kat_enable || (off && off[0] == '1') || (plan && plan[0] == '1');
    if (!on) return false;
    const char *e = getenv("LARECOMP_KAT_SERIAL");
    snprintf(serial, cap, "%s", e && *e ? e : g_settings.kat_serial);
    return strcmp(serial, "off") != 0;   // ("Off" picked on this device wins over a plan)
}

// in_world: Link is playing (no menu, game loaded). lx / ly: the stick as the player holds it, -32767..32767, y up; the treadmill's stick is added to it and the sum is
// clamped to the stick circle (a diagonal of two full axes would be 1.41). dash (may be NULL): the treadmill's fast-run flag. Returns true when the treadmill moved the stick.
static bool stick_locked(bool in_world, int32_t *lx, int32_t *ly, bool *dash) {
    if (dash) *dash = false;
    // the switches are checked every 64th poll (getenv is cheap, but this is the input hot path); the first call checks at once
    if ((s_polls++ & 63) == 0) {
        if (s_menu_on && time(NULL) - s_menu_t > 5) sshd_treadmill_detach(1), s_menu_on = false;
        link_switch();
        char serial[16];
        bool w = want(serial, sizeof serial);
        if (w && (!s_on || strcmp(serial, s_serial))) {
            if (s_on) sshd_treadmill_detach(0);
            const char *name = g_settings.plan_name[0] ? g_settings.plan_name : "player";
            if (s_menu_on) sshd_treadmill_detach(1), s_menu_on = false;   // (the player's own reader lists them from now on)
            s_on = sshd_treadmill_attach(0, serial, name);
            if (s_on) sshd_treadmill_set_who(0, who());
            snprintf(s_serial, sizeof s_serial, "%s", serial);
            LOG("[kat] treadmill %s for %s, player %d (serial %s)\n", s_on ? "on" : "could not start", name, who(), serial[0] ? serial : "auto");
        } else if (!w && s_on) {
            sshd_treadmill_detach(0);
            s_on = false;
            LOG("[kat] treadmill off\n");
        } else if (s_on) sshd_treadmill_set_who(0, who());   // (a co-op room joined since)
        if (s_on || s_link) calib(&s_run, &s_dsh);
        const char *dir = getenv("LARECOMP_KAT_DIR"), *d = getenv("LARECOMP_KAT_DASH");
        SshdTreadmillCfg cfg;
        sshd_treadmill_get_player_cfg(0, &cfg);
        const int want_dir = dir && !strcmp(dir, "body") ? SSHD_TM_DIR_BODY : SSHD_TM_DIR_CAMERA;
        if (cfg.dir != want_dir) cfg.dir = want_dir, sshd_treadmill_set_player_cfg(0, &cfg);
        s_dash = !(d && d[0] == '0');
    }
    KatState lk;
    const bool linked = link_poll(&lk) && (lk.connected || !s_on);   // (polled every time: it also keeps the PC informed)
    static char said[16];
    const char *now_sn = linked ? kl_client_serial(s_link) : "";
    if (strcmp(said, now_sn)) {
        snprintf(said, sizeof said, "%s", now_sn);
        LOG("[kat] treadmill over Wi-Fi: %s, player %d\n", said[0] ? said : "none", who());
        calib(&s_run, &s_dsh);
        sshd_treadmill_reset(0);
    }
    if (!s_on && !linked) return false;
    static float run_set, dash_set;   // (the sliders work while you walk; 0 = the treadmill's own calibration)
    const float rn = g_settings.kat_run > 0 ? g_settings.kat_run : s_run, da = g_settings.kat_dash > 0 ? g_settings.kat_dash : s_dsh;
    if (rn != run_set || da != dash_set) {
        run_set = rn, dash_set = da;
        LOG("[kat] full run at %.1f, dash at %.1f\n", rn, da);
        SshdTreadmillCfg cfg;
        sshd_treadmill_get_player_cfg(0, &cfg);
        cfg.run_mps = rn, cfg.dash_mps = da;
        sshd_treadmill_set_player_cfg(0, &cfg);
    }
    float tx = 0, ty = 0;
    bool dsh = false;
    if (!(linked ? sshd_treadmill_step(0, in_world, &lk, s_cam_yaw, &tx, &ty, &dsh) : sshd_treadmill_stick_ex(0, in_world, s_cam_yaw, &tx, &ty, &dsh))) return false;
    int64_t x = (int64_t)*lx + (int64_t)(tx * 32767.0f), y = (int64_t)*ly + (int64_t)(ty * 32767.0f);
    x = x > 32767 ? 32767 : x < -32767 ? -32767 : x;
    y = y > 32767 ? 32767 : y < -32767 ? -32767 : y;
    int32_t cx = (int32_t)x, cy = (int32_t)y;
    input_stick_circle(&cx, &cy);   // after the add: the sum of a held stick and the treadmill can be a corner of the square
    *lx = cx, *ly = cy;
    if (dash) *dash = dsh && s_dash;
    return true;
}
bool kat_sshd_stick_ex(bool in_world, int32_t *lx, int32_t *ly, bool *dash) {
    pthread_mutex_lock(&s_lock);
    bool r = stick_locked(in_world, lx, ly, dash);
    pthread_mutex_unlock(&s_lock);
    return r;
}
// For the settings page (runtime/ui/plan_tab.mm treadmill_rows), every frame it is shown: the treadmills on this device (the count is returned), the state in words, and who
// else has the one this player wants ("" nobody).
int kat_sshd_menu(char names[][64], char serials[][16], int max, char *status, int sn, char *other, int on) {
    pthread_mutex_lock(&s_lock);
    KatState ks;
    char use[16], o[48];
    s_menu_t = time(NULL);
    link_switch();   // (the start screen shows this page before the game polls its input)
    const bool got = link_poll(&ks);
    if (s_linked) {   // the PC's treadmills
        KlDev d[KL_DEVS];
        int n = kl_client_devices(s_link, d, KL_DEVS < max ? KL_DEVS : max);
        for (int i = 0; i < n; i++) snprintf(names[i], 64, "%s", d[i].busy ? "On the PC, in use:" : "On the PC:"), snprintf(serials[i], 16, "%s", d[i].serial);
        const float still = 0.1f * (g_settings.kat_run > 0 ? g_settings.kat_run : s_run);
        snprintf(other, (size_t)on, "%s", kl_client_other(s_link));
        if (!got) snprintf(status, (size_t)sn, "%s", n ? "The PC has no free one: the stick walks" : "None plugged into the PC: the stick walks");
        else if (!ks.connected) snprintf(status, (size_t)sn, "%s, not awake: the stick walks", kl_client_serial(s_link));
        else snprintf(status, (size_t)sn, "%s over Wi-Fi%s", kl_client_serial(s_link), ks.idle || (ks.speed < still && ks.speed > -still) ? ", waiting for you to walk" : ", walking");
        pthread_mutex_unlock(&s_lock);
        return n;
    }
    if (s_on) sshd_treadmill_info(0, &ks, use, sizeof use, o, sizeof o);
    else {
        if (!s_menu_on) s_menu_on = sshd_treadmill_attach(1, "off", "menu");
        sshd_treadmill_info(1, &ks, use, sizeof use, o, sizeof o);
        o[0] = 0;
    }
    int n = kat_devices(names, serials, max);
    if (!s_on && s_link && !n) snprintf(status, (size_t)sn, "Looking for the PC that has the treadmills");
    else if (!s_on) snprintf(status, (size_t)sn, "%s", n ? "Not used by you" : "None found");
    else if (o[0]) snprintf(status, (size_t)sn, "%s has it", o);
    else if (!ks.connected) snprintf(status, (size_t)sn, "Not connected: the stick walks");
    else {
        float run, dash;
        calib(&run, &dash);
        const float still = 0.1f * run;   // (the dead zone)
        snprintf(status, (size_t)sn, "%s%s", "Yours", ks.idle || (ks.speed < still && ks.speed > -still) ? ", waiting for you to walk" : ", walking");
    }
    snprintf(other, (size_t)on, "%s", o);
    pthread_mutex_unlock(&s_lock);
    return n;
}
void kat_sshd_speeds(float *run, float *dash) {   // what the sliders show while they are not set
    pthread_mutex_lock(&s_lock);
    calib(run, dash);
    pthread_mutex_unlock(&s_lock);
}
bool kat_sshd_on(void) { return s_on || s_link; }   // (the setting, or a plan / the environment turned it on)
void kat_sshd_take(void) {
    pthread_mutex_lock(&s_lock);
    if (s_linked) kl_client_take(s_link);
    else sshd_treadmill_take(0);
    pthread_mutex_unlock(&s_lock);
}
bool kat_sshd_stick(bool in_world, int32_t *lx, int32_t *ly) { return kat_sshd_stick_ex(in_world, lx, ly, NULL); }
