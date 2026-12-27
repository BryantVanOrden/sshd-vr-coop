// KAT VR treadmill reader. Ported from the sister Breath of the Wild project (runtime/xr/kat.c): one reader for Windows, Linux and Android, through SDL3's SDL_hid_* (hidapi).
#ifndef KAT_H
#define KAT_H
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool connected;        // a KAT device is open (or the simulation runs)
    bool streaming;        // packets came in during the last 0.5 s
    bool idle;             // connected, but its data has not moved for 3 s (no one on it, the sensors asleep, or the receiver gone without Gateway noticing): the treadmill lets the left stick walk
    bool has_heading;      // the device reports a body heading
    bool sim;              // SSHD_KAT_SIM feeds this
    bool raw_stick, raw_sprint, sim_x;        // sim only: speed is a stick magnitude 0..1 (the calibration runs), not m/s
    bool recenter;         // the device's recenter flag / button is down
    float speed;           // walking speed estimate, m/s (the unit is the decoder's guess times vr_treadmill_kat_unit)
    float heading;         // body heading in radians, left positive, raw (the caller zeroes it with its own recenter)
    char name[64];         // product string, e.g. "KAT Walk C3 Core"
    char backend[24];      // "hid", "sdk", "sim"
} KatState;

// ---- one reader PER PLAYER (two treadmills on one PC, one for each player)
// A reader has its own thread, state, treadmill choice and name. Readers of one process never open the same HID receiver and never take the same Gateway treadmill:
// a named serial is only ever used by its reader, "" (auto) takes a treadmill nobody else (another reader here, or another game) uses, one with awake sensors first, "off" means no treadmill.
typedef struct KatReader KatReader;
KatReader *kat_reader_open(const char *device /* "" auto, "off", or a serial */, const char *player_name, float unit);   // NULL if 8 readers exist; starts nothing until the first poll
void kat_reader_close(KatReader *r);                                  // stops its thread, frees it
void kat_reader_poll(KatReader *r, KatState *out, bool world);        // as kat_poll, for this player's treadmill. SSHD_KAT_SIM_P<n> simulates reader n (SSHD_KAT_SIM: reader 0 only)
// (pure, tested) the order in which "auto" tries the n listed treadmills: the one in use while it is awake, then the awake ones, then the one in use, then the rest
static inline void kat_auto_order(int n, const bool *awake, int current /* -1 none */, int *out) {
    int k = 0;
    for (int rank = 0; rank < 4; rank++)
        for (int i = 0; i < n; i++)
            if ((i == current ? (awake[i] ? 0 : 2) : (awake[i] ? 1 : 3)) == rank) out[k++] = i;
}

// ---- whose treadmill is whose, and how each person walks: the calibration belongs to the treadmill, so it follows the serial wherever it is plugged in.
//   SSHD_KAT_PEOPLE="<serial>:<player 1|2>:<run>:<dash>:<step rate 0|1>,..."      e.g. C3RA00000001:1:3.5:4.5:0,C3RA00000002:2:1.3:2.5:1
// Speeds are KAT Gateway's units (kat_c3.h); 0 = the default. Step rate 1: for short, quick steps: feet that slide LESS in a run than in a walk. Read once.
typedef struct { const char *serial; int player; float run, dash; bool cadence; } KatCalib;
static inline const KatCalib *kat_people(int *n) {
    static KatCalib t[4];
    static char sn[4][16];
    static int count = -1;
    if (count < 0) {
        int k = 0;
        for (const char *e = getenv("SSHD_KAT_PEOPLE"); e && *e && k < 4; e = strchr(e, ',') ? strchr(e, ',') + 1 : NULL) {
            int player = 0, cad = 0;
            float run = 0, dash = 0;
            if (sscanf(e, "%15[^:,]:%d:%f:%f:%d", sn[k], &player, &run, &dash, &cad) < 2 || player < 1 || player > 2) continue;
            t[k] = (KatCalib){sn[k], player, run > 0 ? run : 3.5f, dash > 0 ? dash : 4.5f, cad != 0};
            k++;
        }
        count = k;
    }
    *n = count;
    return t;
}
static inline const KatCalib *kat_calib(const char *serial) {   // NULL: a treadmill nobody has calibrated
    int n;
    const KatCalib *t = kat_people(&n);
    for (int i = 0; serial && i < n; i++) if (!strcmp(t[i].serial, serial)) return &t[i];
    return NULL;
}
static inline const char *kat_home(int player) {   // the serial of player 1's / 2's own treadmill, "" none
    int n;
    const KatCalib *t = kat_people(&n);
    for (int i = 0; i < n; i++) if (t[i].player == player) return t[i].serial;
    return "";
}
// the calibration to walk with: the treadmill's own; while its serial is not known ("" or "usb": Android before the player allowed the device) that of the player's own one
static inline const KatCalib *kat_calib_for(const char *serial, int player) {
    return !serial || !serial[0] || !strcmp(serial, "usb") ? kat_calib(kat_home(player)) : kat_calib(serial);
}
// (pure, tested) which of the n listed treadmills "auto" may take, in order; returns how many. A player whose own treadmill is plugged in only ever gets that one, asleep or
// not (never the other person's); unplugged, or no known player: kat_auto_order over all of them.
static inline int kat_auto_pick(int n, const char serials[][16], const bool *awake, int current, const char *home, int *out) {
    for (int i = 0; home && home[0] && i < n; i++) if (!strcmp(serials[i], home)) { out[0] = i; return 1; }
    kat_auto_order(n, awake, current, out);
    return n;
}
void kat_reader_set_player(KatReader *r, int player);                 // 1 or 2: "auto" prefers that player's own treadmill (0: nobody's)
void kat_reader_take(KatReader *r);                                   // "take the treadmill" from another game
void kat_reader_using(KatReader *r, char *serial, int sn, char *other, int on);

// ---- the old one-reader-per-process calls (they use one default reader; new code uses the per-player API above)
// Snapshot of the reader. The first call starts the reader thread (a scan every ~2 s, hot-plug included). `world`: the player is in the world
// (the simulation's clock starts at the first such call).
void kat_poll(KatState *out, bool world);
// "KAT Walk C3 Core connected" / "not connected" for the settings page
void kat_status_text(char *out, int n);
// which treadmill this player uses (g_settings.vr_kat_device: "" auto, "off", or a serial): the treadmills KAT Gateway lists (Windows), taking the one
// this player wants from another game on this computer, and what is in use now ("" none; other: the game holding the wanted one)
int kat_devices(char names[][64], char serials[][16], int max);
void kat_take(void);
void kat_using(char *serial, int sn, char *other, int on);
// ---- SSHD glue : call before the first kat_poll
void kat_set_logger(void (*fn)(const char *line));   // default: stderr "[kat] ..."
void kat_set_device(const char *serial_or_auto_or_off);   // "" = auto, "off", or a serial (e.g. C3RA00000001)
void kat_set_player_name(const char *name);
void kat_set_unit(float unit);                       // speed multiplier on the decoder's guess (default 1)
#endif
