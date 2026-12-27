// KAT VR treadmill reader. One reader for Windows (HID), Linux (hidraw) and Android (USB host through SDL's HIDDeviceManager): SDL3's SDL_hid_* API, on its own thread so the game
// never waits for it. Auto-detects VID 0xC4F4 and any HID device whose product / manufacturer string contains "KAT", scans for hot-plug every 2 s, and runs the decoder of the
// device's profile. The decoders are table-driven (kat_profiles[]): the C2 family is implemented from the community reverse-engineering; the C3 Core's
// decoder is kat_c3.h. Another device: add a profile row (and, if the packets differ, a decode function).
// The receivers are read directly (Gateway sat idle with both treadmills "disconnected", and two games calling its SDK got lock timeouts). Windows only, optional:
// SSHD_KAT_SDK=1 asks KAT Gateway's native SDK DLL (kat_sdk_probe below) instead.
//
// SSHD_KAT_SIM=<file or spec>: fake samples through the same path ("t:speed:heading[,...]", t seconds after the world first played; speed m/s or "m0.6" = a stick magnitude;
// heading degrees, left positive). A file holds the same, one entry per line, '#' comments. SSHD_KAT_LOG=1: the first packets in hex and a line a second.
#include <SDL3/SDL.h>
#include <SDL3/SDL_hidapi.h>
#include <ctype.h>
#include <stdarg.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "kat.h"
#include "kat_c3.h"

// ---- SSHD glue (replaces the sister project's settings.h / xr.h): a logger and the settings the DEFAULT reader needs (the old one-reader API); several players use kat_reader_open() instead
static void (*g_kat_logger)(const char *line);
static char g_kat_device[32];       // "" auto, "off", or a serial 
static char g_kat_player[48];       // the player's name, shown to the other game that holds the treadmill 
static float g_kat_unit = 1.0f;     // multiplies the decoder's speed 
static bool g_kat_stamina_sim;      // written by the simulation ; SSHD has no stamina rule hooked yet, kept so the sim scripts still parse
void kat_set_logger(void (*fn)(const char *line)) { g_kat_logger = fn; }
static KatReader *g_default;   // (the reader of the old one-per-process calls)
static void xr_log(const char *fmt, ...) {
    char t[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (g_kat_logger) g_kat_logger(t);
    else fprintf(stderr, "[kat] %s\n", t);
}

#ifndef _WIN32
#define __cdecl
#endif
#define PI_F 3.14159265f
#define MAXD 4

static double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static bool ci_has(const char *h, const char *n) {
    size_t m = strlen(n);
    for (; *h; h++) {
        size_t i = 0;
        while (i < m && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i])) i++;
        if (i == m) return true;
    }
    return m == 0;
}
static void narrow(const wchar_t *w, char *o, size_t n) {
    size_t i = 0;
    if (w)
        for (; w[i] && i + 1 < n; i++) o[i] = (w[i] < 128 && w[i] >= 32) ? (char)w[i] : '?';
    o[i] = 0;
}

// ---------------------------------------------------------------- decoding
typedef enum { KS_NONE, KS_FOOT_L, KS_FOOT_R, KS_BODY } KatSensor;
typedef struct {
    KatSensor kind;
    float vx, vy;      // foot: horizontal speed, device units
    bool ground;       // foot: touching the plate
    float q[4];        // body: quaternion as sent (order per profile)
    bool recenter;
    bool c3;           // a C3 Core packet (kat_c3.h): a foot's slide (dy, signed) instead of a speed; the waist's heading already in radians
    float dy, heading;
} KatPacket;

typedef struct {
    const char *name;
    uint16_t vid;
    uint16_t pids[6];                 // 0-terminated; empty list: any pid of the vid (or of a KAT-named device)
    uint8_t start[8]; int start_len;  // sent after opening (padded to 32 bytes, with and without a report id 0: see send_cmd)
    uint8_t stop[8]; int stop_len;
    bool (*decode)(const uint8_t *p, int n, KatPacket *out);
} KatProfile;

// C2 family (community reverse-engineering, habr.com/en/articles/799197; offsets as the open Kotlin driver reads them, which is one more than the article's table: checked against its
// sample packets: a direction sample 1f 55 aa 00 00 30 00 e8 00 0b d3 8a 2d 7e ... gives the unit quaternion (0.014, -0.70, 0.71, 0.008) at [7],[9],[11],[13]).
//   [0..4] 1F 55 AA 00 00, [5] 0x30 sensor data / 0x32 sensor state, [6] sensor id (2 left foot, 3 right foot, other: the direction sensor),
//   foot: [9]==0 on the ground, [21..22] speed X, [23..24] speed Y (int16 LE, / 59055.117);  body: int16 LE at [7],[9],[11],[13] * 2^-14; [25] bit 7 recenter.
#define C2_SPEED_DIV 59055.117f
static int16_t le16(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }
static bool decode_c2(const uint8_t *p, int n, KatPacket *o) {
    if (n < 27 || p[0] != 0x1F || p[1] != 0x55 || p[2] != 0xAA || p[5] != 0x30) return false;
    memset(o, 0, sizeof *o);
    int id = p[6];
    if (id == 2 || id == 3) {
        o->kind = id == 2 ? KS_FOOT_L : KS_FOOT_R;
        o->ground = p[9] == 0;
        o->vx = le16(p + 21) / C2_SPEED_DIV, o->vy = le16(p + 23) / C2_SPEED_DIV;
        return true;
    }
    float q[4], s = 0;
    for (int i = 0; i < 4; i++) q[i] = le16(p + 7 + 2 * i) * (1.0f / 16384.0f), s += q[i] * q[i];
    if (s < 0.8f || s > 1.25f) return false;   // (not a quaternion: another kind of packet)
    o->kind = KS_BODY;
    memcpy(o->q, q, sizeof q);
    o->recenter = (p[25] & 0x80) != 0;
    return true;
}

// C3 Core (receiver C4F4:3F58): runtime/xr/kat_c3.h (layout from KAT's own driver, checked against Gateway)
static bool decode_c3(const uint8_t *p, int n, KatPacket *o) {
    KatC3Packet c;
    if (!kat_c3_decode(p, n, &c)) return false;
    memset(o, 0, sizeof *o);
    o->c3 = true;
    if (c.sensor == KAT_C3_WAIST) o->kind = KS_BODY, o->heading = kat_c3_heading(c.q), memcpy(o->q, c.q, sizeof c.q);
    else o->kind = c.sensor == KAT_C3_FOOT_L ? KS_FOOT_L : KS_FOOT_R, o->dy = c.dy, o->vx = c.dx, o->vy = c.dy, o->ground = c.surface > 100;
    return true;
}

static const KatProfile kat_profiles[] = {
    {"KAT C2 family", 0xC4F4, {0x2F37, 0x3F37, 0x8F37, 0}, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x30}, 6, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x31}, 6, decode_c2},
    {"KAT Walk C3 Core", KAT_C3_VID, {KAT_C3_PID, 0}, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x30}, 6, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x31}, 6, decode_c3},
    {"KAT (unknown profile: C2 packets assumed)", 0, {0}, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x30}, 6, {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x31}, 6, decode_c2},
};
#define NPROF ((int)(sizeof kat_profiles / sizeof *kat_profiles))

static const KatProfile *profile_for(uint16_t vid, uint16_t pid) {
    for (int i = 0; i < NPROF; i++) {
        const KatProfile *k = &kat_profiles[i];
        if (k->vid && k->vid != vid) continue;
        if (!k->pids[0]) return k;
        for (int j = 0; k->pids[j]; j++)
            if (k->pids[j] == pid) return k;
    }
    return NULL;
}

// ---------------------------------------------------------------- shared state
// One KatReader = one player's treadmill: its own thread, its own filtered state, its own treadmill choice (serial / auto / off) and claim. Readers of one process never
// open the same HID path and never take the same treadmill (the registry below).
struct KatReader {
    pthread_mutex_t lock;
    pthread_t th;
    bool started, thread_on;
    volatile bool stop;
    int index;                      // creation order: SSHD_KAT_SIM_P<index> feeds this reader's simulation (SSHD_KAT_SIM only reader 0)
    char device[32];                // "" auto, "off", or a serial: this player's treadmill
    char player[48];                // this player's name, shown to another game that wants the same treadmill
    float unit;                     // multiplies the decoder's speed
    int who;                        // player 1 / 2 (kat_home: whose treadmill "auto" means), 0 nobody
    char using_[16], other[48];     // the treadmill in use now / the game that holds the wanted one ("" none)
    bool take;                      // "take the treadmill" was asked
    char failed_path[400]; double failed_t;   // a failed open of this path waits 15 s
    double take_at, t0;             // test: SSHD_KAT_TAKE
    // hid
    bool connected;
    char name[64], backend[24];
    double rx_t;            // last packet
    double foot_t[2];       // last foot packet (left, right)
    float foot_v[2];        // grounded foot speed
    float speed;            // filtered
    bool c3;                // the open device speaks the C3 Core's packets: the speed is the feet's slide (kat_c3.h), not their speed
    KatC3Slide slide;
    KatC3Cadence cad;       // the step rate (kat_c3.h): counts on a treadmill whose calibration says so
    double cad_log;
    double speed_t;
    bool has_heading;
    float heading;
    bool recenter;
    long packets;
    // sim
    int nsim;
    struct { double t; float v, hdg; bool raw, spr, jump; int stam, scene; } sim[160];   // (stam: -1 nothing, 0 / 1 = the "legs are the stamina" setting switched, a test's control run)
    int nscenes, scene;      // a spec 'a|b|c' is one part a scene (the benchmark reboots between scenes: the clock restarts when the world comes back)
    double sim_t0, world_off;
    bool sim_init, sim_log, world_prev;
    int sim_last;
    // Gateway SDK (Windows)
    bool sdk_found, sdk_conn, sdk_has_heading;
    bool rx_seen, rx_there;  // the KAT USB receiver was seen once in this run / is plugged in now (an unplugged receiver = no treadmill, whatever Gateway still reports)
    double sdk_move_t;       // the last time Gateway's numbers changed (frozen = idle)
    char sdk_name[32];
    double sdk_t;
    float sdk_speed, sdk_heading;
    int log;
};
static pthread_mutex_t g_reg = PTHREAD_MUTEX_INITIALIZER;   // the registry of readers and of the HID paths they own
static KatReader *g_readers[8];
static struct { char path[400]; KatReader *by; } g_owned[16];


static void publish(KatReader *R, const KatPacket *pk, double now) {
    pthread_mutex_lock(&R->lock);
    R->rx_t = now, R->packets++;
    if (pk->c3) {
        R->c3 = true;
        if (pk->kind == KS_BODY) R->heading = pk->heading, R->has_heading = true;
        else kat_c3_slide_add(&R->slide, now, pk->dy), kat_c3_cad_add(&R->cad, pk->kind == KS_FOOT_R, now, pk->ground), R->foot_t[pk->kind == KS_FOOT_R] = now;
    } else if (pk->kind == KS_FOOT_L || pk->kind == KS_FOOT_R) {
        int f = pk->kind == KS_FOOT_R;
        float v = sqrtf(pk->vx * pk->vx + pk->vy * pk->vy);
        R->foot_v[f] = pk->ground ? v : 0.0f;
        R->foot_t[f] = now;
    } else if (pk->kind == KS_BODY) {
        const float w = pk->q[0], x = pk->q[1], y = pk->q[2], z = pk->q[3];
        R->heading = atan2f(2 * (w * z + x * y), 1 - 2 * (y * y + z * z));   // (w x y z, z up: UNVERIFIED for the real sensor frame, see the doc)
        R->has_heading = true;
        R->recenter = pk->recenter;
    }
    pthread_mutex_unlock(&R->lock);
}

// ---------------------------------------------------------------- the hid thread
typedef struct { KatReader *R; SDL_hid_device *h; char path[400]; const KatProfile *prof; uint16_t vid, pid; char prod[64]; double opened, last_rx, started; } Open;

static void send_cmd(Open *o, const uint8_t *cmd, int len) {
    KatReader *R = o->R;
    uint8_t b[33] = {0};
#ifdef __ANDROID__
    // (Android: SDL's HIDDeviceUSB writes an output report to the interrupt OUT endpoint byte for byte - a leading report id 0 would reach the receiver as
    // the frame's first byte. The KAT receivers use no report ids: the 32-byte frame as is.)
    memcpy(b, cmd, len);
    int r = SDL_hid_write(o->h, b, 32);
#else
    memcpy(b + 1, cmd, len);
    int r = SDL_hid_write(o->h, b, 33);                      // report id 0 + 32 bytes (the usual hidapi framing for a device without numbered reports; Windows and Linux hidraw drop the 0)
    if (r < 0) { memset(b, 0, sizeof b); memcpy(b, cmd, len); r = SDL_hid_write(o->h, b, 32); }   // as is
#endif
    if (R->log) xr_log("kat: command %02X on %04x:%04x: %d%s%s", cmd[len - 1], o->vid, o->pid, r, r < 0 ? " " : "", r < 0 ? SDL_GetError() : "");
}

static bool is_kat(const SDL_hid_device_info *c, char *prod, size_t pn) {
    char man[96];
    narrow(c->product_string, prod, pn), narrow(c->manufacturer_string, man, sizeof man);
    if (ci_has(prod, "armband")) return false;   // (KAT's VR Armband, C4F4:BF13 "walk c2 plusE armband": a heart-rate band, not the treadmill)
    return c->vendor_id == 0xC4F4 || ci_has(prod, "KAT") || ci_has(man, "KAT VR") || ci_has(man, "KATVR");
}

static void release_path(KatReader *R, const char *path) {
    pthread_mutex_lock(&g_reg);
    for (int i = 0; i < 16; i++) if (g_owned[i].by == R && !strcmp(g_owned[i].path, path)) g_owned[i].by = NULL, g_owned[i].path[0] = 0;
    pthread_mutex_unlock(&g_reg);
}
// true: the path is now this reader's; false: another reader of this process has it
static bool take_path(KatReader *R, const char *path) {
    bool ok = true;
    pthread_mutex_lock(&g_reg);
    for (int i = 0; i < 16; i++) if (g_owned[i].by && !strcmp(g_owned[i].path, path)) ok = g_owned[i].by == R;
    if (ok)
        for (int i = 0; i < 16; i++)
            if (g_owned[i].by == R && !strcmp(g_owned[i].path, path)) goto done;
    if (ok) {
        ok = false;
        for (int i = 0; i < 16; i++)
            if (!g_owned[i].by) { g_owned[i].by = R, snprintf(g_owned[i].path, sizeof g_owned[i].path, "%s", path); ok = true; break; }
    }
done:
    pthread_mutex_unlock(&g_reg);
    return ok;
}
static void close_all(Open *o, int *n) {
    for (int i = 0; i < *n; i++) {
        // (no stop command: another game may be reading the same receiver, and a stop would cut its player off for a second. Gateway keeps the stream on all day as well)
        if (o[i].h) SDL_hid_close(o[i].h);
        release_path(o[i].R, o[i].path);
    }
    *n = 0;
}

typedef void *(__cdecl *KatGetWalkStatus)(void *out, const char *name);
static KatGetWalkStatus kat_sdk_probe(void);


// KAT Gateway's walk status (kat_sdk_probe): the buffer is a packed struct, layout read from an idle dump of a C3 Core (the walking dump is still to come, so
// moveSpeed's unit and axes are UNVERIFIED): +0x00 device name (char[24]), +0x18 connected (byte), +0x49 bodyRotationRaw (4 floats x y z w, Unity order, y up: confirmed unit length),
// +0x59 moveSpeed (3 floats: zero at idle). Heading = the yaw of the body's forward axis, left positive (Unity yaw is clockwise).
#define SDK_OFF_NAME 0x00
#define SDK_OFF_CONNECTED 0x18
#define SDK_OFF_QUAT 0x49
#define SDK_OFF_SPEED 0x59
// Is a KAT receiver plugged in? (enumerating only: nothing is opened, Gateway keeps the device). A treadmill may be moved between PCs,
// so unplugging it must hand the stick back at once and plugging it in must take it again.
static bool receiver_there(void) {
    SDL_hid_device_info *list = SDL_hid_enumerate(0, 0), *c;
    bool there = false;
    for (c = list; c && !there; c = c->next) {
        char prod[96];
        there = is_kat(c, prod, sizeof prod);
    }
    SDL_hid_free_enumeration(list);
    return there;
}

// ---- which treadmill this player walks on (two players, one PC, two treadmills - or one they take turns on). g_kat_device:
// "" auto (the first treadmill no other game on this computer is using), "off" none, else a serial number. A treadmill is used by one game at a time: the game using it
// rewrites a claim file every second (<temp>/botwrecomp-kat/<serial>.claim: "<pid> <name>"); a claim not rewritten for 3 s is free. "Take the treadmill" (kat_take, the
// menu) claims it whoever has it: the other game sees the claim is not its own any more and lets go (its sticks walk again).
typedef struct { char name[64], serial[16]; } KatDev;
static struct { KatDev dev[8]; int n; } KD;   // the treadmills Gateway lists (g_kd_lock)
static pthread_mutex_t g_kd_lock = PTHREAD_MUTEX_INITIALIZER;
typedef int(__cdecl *KatDeviceCount)(void);
typedef void *(__cdecl *KatGetDevicesDesc)(void *out, unsigned index);
static KatDeviceCount kat_dc;
static KatGetDevicesDesc kat_dd;
#if defined(__ANDROID__) && !defined(_WIN32)   // (the Windows build defines __ANDROID__ too)
static bool claim_mine(const char *serial, const char *player, bool force, char *other, size_t on) { (void)serial, (void)player, (void)force, (void)other, (void)on; return true; }   // (one game per phone)
#else
#include <sys/stat.h>
#ifdef _WIN32
#include <process.h>
#define kat_getpid() ((long)GetCurrentProcessId())
#else
#include <unistd.h>
#define kat_getpid() ((long)getpid())
#endif
static void claim_file(const char *serial, char *out, size_t n) {
    const char *t = getenv("TEMP");
    if (!t || !*t) t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp";
    char dir[400];
    snprintf(dir, sizeof dir, "%s/botwrecomp-kat", t);   /* (deliberately the sister project's folder name: both games arbitrate one treadmill through the same claim files) */
#ifdef _WIN32
    CreateDirectoryA(dir, NULL);
#else
    mkdir(dir, 0777);
#endif
    char safe[16];
    int k = 0;
    for (const char *c = serial; *c && k < 15; c++) if (isalnum((unsigned char)*c)) safe[k++] = *c;
    safe[k] = 0;
    snprintf(out, n, "%s/%s.claim", dir, safe[0] ? safe : "kat");
}
// true: this game may use the treadmill now (its claim is (re)written); false: another game holds it (other: its name)
static bool claim_mine(const char *serial, const char *player, bool force, char *other, size_t on) {
    char path[460];
    claim_file(serial, path, sizeof path);
    long me = kat_getpid(), pid = 0;
    char who[48] = "";
    struct stat st;
    bool fresh = stat(path, &st) == 0 && (double)(time(NULL) - st.st_mtime) < 3.0;
    if (fresh) {
        FILE *f = fopen(path, "r");
        if (f) { if (fscanf(f, "%ld %47[^\n]", &pid, who) < 1) pid = 0; fclose(f); }
    }
    if (fresh && pid && pid != me && !force) { snprintf(other, on, "%s", who[0] ? who : "another game"); return false; }
    FILE *f = fopen(path, "w");
    if (f) {
        char nm[64];
        snprintf(nm, sizeof nm, "%s", player && player[0] ? player : "a player");
        fprintf(f, "%ld %s\n", me, nm);
        fclose(f);
    }
    return true;
}
#endif
// Gateway's device list (KATSDKWarpper.dll: DeviceCount, GetDevicesDesc - a description returned by value: the device's name at +0, its serial number at +0x40, checked with a C3 Core)
static void kat_list_devices(void) {
    if (!kat_dc || !kat_dd) return;
    int n = kat_dc();
    KatDev d[8];
    memset(d, 0, sizeof d);   // (compared whole below: what is behind the strings' ends counts)
    int m = 0;
    for (int i = 0; i < n && m < 8; i++) {
        unsigned char b[512];
        memset(b, 0, sizeof b);
        kat_dd(b, (unsigned)i);
        b[63] = 0, b[0x40 + 15] = 0;
        if (!b[0x40]) continue;
        snprintf(d[m].name, sizeof d[m].name, "%s", (const char *)b), snprintf(d[m].serial, sizeof d[m].serial, "%s", (const char *)b + 0x40);
        m++;
    }
    pthread_mutex_lock(&g_kd_lock);
    if (m != KD.n || memcmp(d, KD.dev, sizeof(KatDev) * (size_t)m)) {
        for (int i = 0; i < m; i++) xr_log("kat: Gateway's treadmill %d: \"%s\", serial %s", i + 1, d[i].name, d[i].serial);
        if (!m) xr_log("kat: Gateway lists no treadmill");
    }
    memcpy(KD.dev, d, sizeof(KatDev) * (size_t)m), KD.n = m;
    pthread_mutex_unlock(&g_kd_lock);
}
// the serial this reader takes now ("" none: the sticks walk), from its setting, Gateway's list, the claims and the other readers of this process; once a second
// Two receivers on one PC: Gateway lists a treadmill whose sensors sleep just the same, so auto must look which one somebody stands on.
typedef struct { char serial[16]; double t; } KatAwake;   // the last time this treadmill gave a live status
#define KAT_AWAKE_S 3.5   // (asked once a second; now and then one answer is empty)
static void kat_choose(KatReader *R, char *serial, size_t sn, const KatAwake *aw, double now) {
    char want[32], other[48] = "", player[48];
    KatDev d[8];
    int n;
    bool take;
    int who;
    pthread_mutex_lock(&R->lock);
    who = R->who;
    snprintf(want, sizeof want, "%s", R->device), snprintf(player, sizeof player, "%s", R->player);
    take = R->take, R->take = false;
    pthread_mutex_unlock(&R->lock);
    pthread_mutex_lock(&g_kd_lock);
    memcpy(d, KD.dev, sizeof d), n = KD.n;
    pthread_mutex_unlock(&g_kd_lock);
    serial[0] = 0;
    pthread_mutex_lock(&g_reg);   // (the whole pick under one lock: two readers asking at once never get the same treadmill)
    if (strcmp(want, "off")) {
        bool awake[8] = {false};
        int order[8], cur = -1;
        for (int i = 0; i < n; i++) {
            for (int k = 0; k < 8; k++) if (aw[k].serial[0] && !strcmp(aw[k].serial, d[i].serial)) awake[i] = now - aw[k].t < KAT_AWAKE_S;
            if (R->using_[0] && !strcmp(R->using_, d[i].serial)) cur = i;
        }
        char sl[8][16];
        for (int i = 0; i < n; i++) snprintf(sl[i], sizeof sl[i], "%s", d[i].serial);
        int m = n;
        if (want[0]) kat_auto_order(n, awake, cur, order);
        else m = kat_auto_pick(n, (const char (*)[16])sl, awake, cur, kat_home(who), order);
        for (int j = 0; j < m; j++) {
            const int i = order[j];
            if (want[0] && strcmp(want, d[i].serial) && strcmp(d[i].serial, "usb")) continue;   // ("usb": a phone or headset that does not tell the serial yet has one treadmill)
            bool mine_elsewhere = false;   // another reader of this process uses it
            for (int k = 0; k < 8; k++)
                if (g_readers[k] && g_readers[k] != R) {
                    pthread_mutex_lock(&g_readers[k]->lock);
                    if (!strcmp(g_readers[k]->using_, d[i].serial)) mine_elsewhere = true;
                    pthread_mutex_unlock(&g_readers[k]->lock);
                }
            if (mine_elsewhere) { if (!other[0]) snprintf(other, sizeof other, "%s", "another player here"); continue; }
            char o[48] = "";
            if (claim_mine(d[i].serial, player, take, o, sizeof o)) { snprintf(serial, sn, "%s", d[i].serial); other[0] = 0; break; }
            if (!other[0]) snprintf(other, sizeof other, "%s", o);
        }
    }
    pthread_mutex_lock(&R->lock);
    if (strcmp(R->using_, serial) || strcmp(R->other, other))
        xr_log("kat: player \"%s\": treadmill %s%s%s%s (setting \"%s\")", player, serial[0] ? serial : "none", other[0] ? ", the one wanted is in use by \"" : "", other, other[0] ? "\"" : "",
               want[0] ? want : "auto");
    snprintf(R->using_, sizeof R->using_, "%s", serial), snprintf(R->other, sizeof R->other, "%s", other);
    pthread_mutex_unlock(&R->lock);
    pthread_mutex_unlock(&g_reg);
}
int kat_devices(char names[][64], char serials[][16], int max) {
    pthread_mutex_lock(&g_kd_lock);
    int n = KD.n < max ? KD.n : max;
    for (int i = 0; i < n; i++) snprintf(names[i], 64, "%s", KD.dev[i].name), snprintf(serials[i], 16, "%s", KD.dev[i].serial);
    pthread_mutex_unlock(&g_kd_lock);
    return n;
}
void kat_reader_set_player(KatReader *R, int player) { if (R) { pthread_mutex_lock(&R->lock); R->who = player; pthread_mutex_unlock(&R->lock); } }
void kat_reader_take(KatReader *R) { pthread_mutex_lock(&R->lock); R->take = true; pthread_mutex_unlock(&R->lock); }
void kat_reader_using(KatReader *R, char *serial, int sn, char *other, int on) {
    pthread_mutex_lock(&R->lock);
    snprintf(serial, (size_t)sn, "%s", R->using_), snprintf(other, (size_t)on, "%s", R->other);
    pthread_mutex_unlock(&R->lock);
}

// ---- the direct reader's treadmills: every 2 s the receivers plugged in (hid_list), every second which one this player takes (kat_choose: the claims must be rewritten that
// often), and only that one is opened (hid_apply).
typedef struct { char path[400], prod[64], serial[16]; uint16_t vid, pid; } HidDev;
static int hid_list(HidDev *d, int max) {
    SDL_hid_device_info *list = SDL_hid_enumerate(0, 0), *c;
    int n = 0;
    for (c = list; c && n < max; c = c->next) {
        char prod[96];
        if (!c->path || !is_kat(c, prod, sizeof prod)) continue;
        if (c->usage_page == 1 && (c->usage == 6 || c->usage == 2)) continue;   // (a keyboard / mouse collection of the same device)
        const KatProfile *pf = profile_for(c->vendor_id, c->product_id);
        if (!pf) continue;
        memset(&d[n], 0, sizeof d[n]);
        snprintf(d[n].path, sizeof d[n].path, "%s", c->path), snprintf(d[n].prod, sizeof d[n].prod, "%.63s", prod[0] ? prod : pf->name);
        narrow(c->serial_number, d[n].serial, sizeof d[n].serial);
        if (!d[n].serial[0]) snprintf(d[n].serial, sizeof d[n].serial, "%s", "usb");   // (Android does not tell the serial before the player has allowed the device)
        d[n].vid = c->vendor_id, d[n].pid = c->product_id;
        n++;
    }
    SDL_hid_free_enumeration(list);
    KatDev k[8];
    memset(k, 0, sizeof k);   // (compared whole)
    int m = 0;
    for (int i = 0; i < n && m < 8; i++) {
        bool dup = false;   // (one receiver, several collections)
        for (int j = 0; j < m; j++) dup |= !strcmp(k[j].serial, d[i].serial);
        if (!dup) snprintf(k[m].name, sizeof k[m].name, "%s", d[i].prod), snprintf(k[m].serial, sizeof k[m].serial, "%s", d[i].serial), m++;
    }
    pthread_mutex_lock(&g_kd_lock);
    if (m != KD.n || memcmp(k, KD.dev, sizeof(KatDev) * (size_t)m)) {
        for (int i = 0; i < m; i++) xr_log("kat: receiver %d: \"%s\", serial %s", i + 1, k[i].name, k[i].serial);
        if (!m) xr_log("kat: no receiver plugged in: the left stick walks Link");
    }
    memcpy(KD.dev, k, sizeof(KatDev) * (size_t)m), KD.n = m;
    pthread_mutex_unlock(&g_kd_lock);
    return n;
}
static void drop_open(KatReader *R, Open *o, int *n, int i) {
    SDL_hid_close(o[i].h);
    release_path(R, o[i].path);
    memmove(&o[i], &o[i + 1], (size_t)(*n - i - 1) * sizeof *o);
    (*n)--;
}
static void hid_apply(KatReader *R, const char *serial, const HidDev *d, int nd, Open *o, int *n) {
    for (int i = 0; i < *n;) {   // let go of what left, and of a treadmill that is not this player's any more
        int at = -1;
        for (int k = 0; k < nd; k++) if (!strcmp(d[k].path, o[i].path)) at = k;
        if (at >= 0 && !strcmp(d[at].serial, serial)) { i++; continue; }
        xr_log("kat: %04x:%04x %s", o[i].vid, o[i].pid, at < 0 ? "went away" : "let go of");
        drop_open(R, o, n, i);
    }
    for (int k = 0; serial[0] && k < nd && *n < MAXD; k++) {
        if (strcmp(d[k].serial, serial)) continue;
        bool have = false;
        for (int i = 0; i < *n; i++) have |= !strcmp(o[i].path, d[k].path);
        if (have) continue;
        // (a failed open waits 15 s before the next try of the same device: on Android every try of a device without USB permission asks the player again)
        if (!strcmp(R->failed_path, d[k].path) && mono_s() - R->failed_t < 15.0) continue;
        if (!take_path(R, d[k].path)) continue;   // (another player's reader has this receiver)
        SDL_hid_device *h = SDL_hid_open_path(d[k].path);
        if (!h) {
            release_path(R, d[k].path);
            snprintf(R->failed_path, sizeof R->failed_path, "%s", d[k].path), R->failed_t = mono_s();
            xr_log("kat: cannot open %04x:%04x \"%s\" yet (%s)%s", d[k].vid, d[k].pid, d[k].prod, SDL_GetError(),
#ifdef __ANDROID__
                   ": allow the app to use the USB device when Android asks (or tick \"always\" when it offers to open the app for it); next try in 15 s"
#else
                   "; next try in 15 s"
#endif
            );
            continue;
        }
        R->failed_path[0] = 0;
        const KatProfile *pf = profile_for(d[k].vid, d[k].pid);
        Open *p = &o[(*n)++];
        memset(p, 0, sizeof *p);
        p->R = R, p->h = h, p->prof = pf, p->vid = d[k].vid, p->pid = d[k].pid, p->opened = mono_s();
        snprintf(p->path, sizeof p->path, "%s", d[k].path), snprintf(p->prod, sizeof p->prod, "%s", d[k].prod);
        xr_log("kat: opened %04x:%04x \"%s\" serial %s, profile \"%s\"", p->vid, p->pid, p->prod, serial, pf->name);
        if (pf->start_len) send_cmd(p, pf->start, pf->start_len), p->started = mono_s();
    }
}

static void *kat_sdk_loop(KatReader *R, KatGetWalkStatus gw) {
    float hc = 0, hs = 0;   // (the heading's low-pass state)
    double ht = 0;
    unsigned char buf[512], prev[28] = {0};   // (prev: the quaternion and moveSpeed, +0x49 .. +0x65)
    double log_t = 0, scan_t = 0, live_t = 0;
    char chosen[16] = "";
    KatAwake aw[8] = {{{0}, 0}};
    bool have = !kat_dc;   // (no device list: Gateway's default treadmill, as before)
    while (!R->stop) {
        double now = mono_s();
        if (now - scan_t >= 1.0) {   // (the treadmill this player uses, the receiver: once a second)
            kat_list_devices();
            {   // (test: SSHD_KAT_TAKE=<s>: "Take the treadmill" that many seconds after the start)
                if (R->take_at < 0) { const char *e = getenv("SSHD_KAT_TAKE"); R->take_at = e ? atof(e) : 0; R->t0 = now; }
                if (R->take_at > 0 && now - R->t0 >= R->take_at) { R->take_at = 0; kat_reader_take(R); xr_log("kat: SSHD_KAT_TAKE: taking the treadmill"); }
            }
            char names[8][64], serials[8][16];
            const int nd = kat_dc ? kat_devices(names, serials, 8) : 0;
            for (int i = 0; nd > 1 && i < nd; i++) {   // (one treadmill: nothing to choose)
                unsigned char b[512];
                memset(b, 0, sizeof b);
                gw(b, serials[i]);
                float w[4];
                memcpy(w, b + SDK_OFF_QUAT, sizeof w);
                const float m2 = w[0] * w[0] + w[1] * w[1] + w[2] * w[2] + w[3] * w[3];
                if (!b[SDK_OFF_NAME] || !(m2 > 0.9f && m2 < 1.1f)) continue;
                int at = -1;
                for (int k = 0; k < 8 && at < 0; k++) if (!strcmp(aw[k].serial, serials[i])) at = k;
                for (int k = 0; k < 8 && at < 0; k++) if (!aw[k].serial[0] || now - aw[k].t > KAT_AWAKE_S) at = k;
                if (at >= 0) snprintf(aw[at].serial, sizeof aw[at].serial, "%s", serials[i]), aw[at].t = now;
            }
            if (kat_dc) { kat_choose(R, chosen, sizeof chosen, aw, now); have = chosen[0] != 0; }
            else have = strcmp(R->device, "off") != 0;
        }
        memset(buf, 0, sizeof buf);
        if (have) gw(buf, chosen[0] ? chosen : NULL);
        if (now - scan_t >= 1.0) {
            scan_t = now;
            bool th = receiver_there();
            pthread_mutex_lock(&R->lock);
            if (th != R->rx_there || (th && !R->rx_seen)) xr_log("kat: receiver %s", th ? "plugged in" : (R->rx_seen ? "UNPLUGGED: the left stick walks Link" : "not seen (Gateway alone decides)"));
            R->rx_there = th, R->rx_seen |= th;
            pthread_mutex_unlock(&R->lock);
        }
        float q[4], v[3];
        memcpy(q, buf + SDK_OFF_QUAT, sizeof q), memcpy(v, buf + SDK_OFF_SPEED, sizeof v);
        float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        bool qok = n2 > 0.9f && n2 < 1.1f;
        // (walking dump: +0x18 is not a "connected" byte - it read 0xB0 with the C3 Core live, so the old `== 1` test never let the treadmill in. A device
        // name and a unit body quaternion are what a live treadmill gives; Gateway zeroes both without one.)
        const bool rx = R->rx_there || !R->rx_seen;   // (once the receiver was seen, its absence wins, at once)
        const bool live = have && qok && buf[SDK_OFF_NAME] != 0 && rx;
        if (live) live_t = now;
        // Gateway now and then answers one call with nothing (seen on the C3 Core): that is no unplugged treadmill, the last numbers hold for 0.4 s
        const bool blink = !live && have && rx && live_t > 0 && now - live_t < 0.4;
        if (blink) { SDL_Delay(16); continue; }
        const bool conn = live, moved = memcmp(prev, buf + SDK_OFF_QUAT, sizeof prev) != 0;
        if (moved) memcpy(prev, buf + SDK_OFF_QUAT, sizeof prev);
        pthread_mutex_lock(&R->lock);
        if (moved) R->sdk_move_t = now;
        R->sdk_conn = conn;
        buf[SDK_OFF_NAME + 23] = 0;
        snprintf(R->sdk_name, sizeof R->sdk_name, "%s", (const char *)buf + SDK_OFF_NAME);
        if (conn) {
            R->sdk_t = now;
            // moveSpeed is in the BODY's frame (walking dump): z = forward, NEGATIVE walking backward, x = sideways (small); Gateway units, about
            // 1 - 2.5 walking, 3 - 4 jogging, 6 - 10 running (10 is its cap). Signed: backward walks Link backward.
            float sp = isfinite(v[2]) ? v[2] : 0.0f;
            R->sdk_speed = sp;
            if (qok) {
                float fx = 2 * (q[0] * q[2] + q[3] * q[1]), fz = 1 - 2 * (q[0] * q[0] + q[1] * q[1]);
                float h = -atan2f(fx, fz);
                // the hips swing +-10-15 degrees each stride: low-pass the heading (on its unit vector, about 0.35 s) so Link does not zigzag
                float a = ht > 0 ? 1.0f - expf(-(float)(now - ht) / 0.35f) : 1.0f;
                if (!R->sdk_has_heading) a = 1.0f;
                hc += a * (cosf(h) - hc), hs += a * (sinf(h) - hs), ht = now;
                R->sdk_heading = atan2f(hs, hc), R->sdk_has_heading = true;
            }
        } else R->sdk_has_heading = false, R->sdk_speed = 0;
        if (R->log && now - log_t >= 1.0) {
            log_t = now;
            xr_log("kat: sdk \"%s\" connected %d, quat %.3f %.3f %.3f %.3f, moveSpeed %.3f %.3f %.3f", R->sdk_name, conn, q[0], q[1], q[2], q[3], v[0], v[1], v[2]);
        }
        pthread_mutex_unlock(&R->lock);
        SDL_Delay(16);
    }
    return NULL;
}

static void *kat_thread(void *arg) {
    KatReader *R = (KatReader *)arg;
    SDL_SetHint("SDL_HIDAPI_ENUMERATE_ONLY_CONTROLLERS", "0");   // (SDL lists game controllers only by default)
    Open o[MAXD];
    int n = 0;
    double next_scan = 0, log_t = 0;
    long logged = 0;
    KatGetWalkStatus gw = getenv("SSHD_KAT_SDK") ? kat_sdk_probe() : NULL;
    if (gw) {
        R->sdk_found = true;
        xr_log("kat: using KAT Gateway's SDK (SSHD_KAT_SDK)");
        return kat_sdk_loop(R, gw);
    }
    xr_log("kat: reading the receivers directly (USB HID through SDL: looked for every 2 s, hot-plug included; SSHD_KAT_LOG=1 for the packets)");
    HidDev hd[8];
    static const KatAwake no_aw[8];   // (a receiver this reader has not opened does not tell whether its sensors are awake)
    int nhd = 0;
    double choose_t = 0;
    while (!R->stop) {
        double now = mono_s();
        if (now >= next_scan) {
            next_scan = now + 2.0, choose_t = 0;
            nhd = hid_list(hd, 8);
        }
        if (now >= choose_t) {
            choose_t = now + 1.0;
            char chosen[16], was[400];
            snprintf(was, sizeof was, "%s", n ? o[0].path : "");
            kat_choose(R, chosen, sizeof chosen, no_aw, now);
            hid_apply(R, chosen, hd, nhd, o, &n);
            const bool other = strcmp(was, n ? o[0].path : "") != 0;
            if (other || (n && !R->connected) || (!n && R->connected)) {
                pthread_mutex_lock(&R->lock);
                R->connected = n > 0;
                snprintf(R->name, sizeof R->name, "%s", n ? o[0].prod : "");
                snprintf(R->backend, sizeof R->backend, "%s", n ? "hid" : "");
                if (!n || other) {   // (nothing of the last treadmill counts on the next one)
                    R->has_heading = false, R->speed = 0, R->packets = 0, R->c3 = false, R->rx_t = 0, R->foot_t[0] = R->foot_t[1] = 0;
                    memset(&R->slide, 0, sizeof R->slide), memset(&R->cad, 0, sizeof R->cad);
                }
                pthread_mutex_unlock(&R->lock);
            }
        }
        if (!n) { SDL_Delay(200); continue; }
        bool any = false;
        for (int i = 0; i < n; i++) {
            uint8_t b[96];
            int r = SDL_hid_read_timeout(o[i].h, b, sizeof b, n > 1 ? 4 : 15);
            if (r < 0) {
                xr_log("kat: read error on %04x:%04x: %s", o[i].vid, o[i].pid, SDL_GetError());
                drop_open(R, o, &n, i);
                i--, next_scan = 0;
                continue;
            }
            if (r == 0) {
                if (o[i].prof->start_len && now - (o[i].last_rx ? o[i].last_rx : o[i].started) > 1.0) send_cmd(&o[i], o[i].prof->start, o[i].prof->start_len), o[i].last_rx = now, o[i].started = now;   // (silent for 1 s: ask again; Gateway asks the C3 Core's receiver again after 100 ms)
                continue;
            }
            any = true;
            o[i].last_rx = now;
            if (R->log && logged < 60) {
                char hex[3 * 40 + 1];
                int m = r < 40 ? r : 40;
                for (int k = 0; k < m; k++) snprintf(hex + 3 * k, 4, "%02X ", b[k]);
                xr_log("kat: rx %04x:%04x %d bytes: %s", o[i].vid, o[i].pid, r, hex);
                logged++;
            }
            KatPacket pk;
            if (o[i].prof->decode && o[i].prof->decode(b, r, &pk)) publish(R, &pk, now);
        }
        if (!any && n) SDL_Delay(2);
        if (R->log && now - log_t >= 1.0) {
            log_t = now;
            pthread_mutex_lock(&R->lock);
            xr_log("kat: %ld packets, feet %.3f / %.3f, heading %s%.0f deg", R->packets, R->foot_v[0], R->foot_v[1], R->has_heading ? "" : "(none) ", R->heading * 57.29578f);
            pthread_mutex_unlock(&R->lock);
        }
    }
    close_all(o, &n);
    return NULL;
}

// ---------------------------------------------------------------- Windows: KAT Gateway's native SDK (optional)
// Looked for in Gateway's own install folder (never copied or shipped). Gateway 3.0.2 was not installed when this was written, so the DLL's API was not seen: the DLL is only
// found and loaded, and its exports are logged ("kat: sdk export ..."), so the next step (a decoder over its walk-status call) can be written from the real list.
static KatGetWalkStatus kat_sdk_probe(void) {
#ifdef _WIN32
    static const char *const roots[] = {"C:\\Program Files\\KAT*", "C:\\Program Files (x86)\\KAT*"};
    char found[MAX_PATH] = "";
    for (int r = 0; r < 2 && !found[0]; r++) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(roots[r], &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            char dir[MAX_PATH];
            snprintf(dir, sizeof dir, "%.*s%s", (int)(strrchr(roots[r], '\\') - roots[r] + 1), roots[r], fd.cFileName);
            static const char *const cand[] = {"\\KATNativeSDK.dll", "\\KATNativeSDK_x64.dll", "\\Gateway\\KATNativeSDK.dll", "\\KAT_Gateway\\KATNativeSDK.dll", "\\Plugins\\x86_64\\KATNativeSDK.dll"};
            for (int k = 0; k < 5 && !found[0]; k++) {
                char p[MAX_PATH];
                snprintf(p, sizeof p, "%s%s", dir, cand[k]);
                if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) snprintf(found, sizeof found, "%s", p);
            }
        } while (!found[0] && FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!found[0]) { xr_log("kat: no KAT Gateway SDK DLL under Program Files (KATNativeSDK.dll): the HID reader is used"); return NULL; }
    HMODULE m = LoadLibraryA(found);
    xr_log("kat: sdk: %s %s", found, m ? "loaded" : "NOT loadable");
    if (!m) return NULL;
    const uint8_t *base = (const uint8_t *)m;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dd->VirtualAddress) {
        const IMAGE_EXPORT_DIRECTORY *ex = (const IMAGE_EXPORT_DIRECTORY *)(base + dd->VirtualAddress);
        const uint32_t *names = (const uint32_t *)(base + ex->AddressOfNames);
        for (uint32_t i = 0; i < ex->NumberOfNames && i < 80; i++) xr_log("kat: sdk export %s", (const char *)(base + names[i]));
    }
    {   // (the wrapper next to it lists the treadmills and reads one by its serial: two players, two treadmills)
        char wp[MAX_PATH];
        snprintf(wp, sizeof wp, "%s", found);
        char *sl = strrchr(wp, '\\');
        if (sl) {
            snprintf(sl + 1, sizeof wp - (size_t)(sl + 1 - wp), "%s", "KATSDKWarpper.dll");
            HMODULE w = LoadLibraryExA(wp, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
            KatGetWalkStatus wg = w ? (KatGetWalkStatus)(void *)GetProcAddress(w, "GetWalkStatus") : NULL;
            kat_dc = w ? (KatDeviceCount)(void *)GetProcAddress(w, "DeviceCount") : NULL;
            kat_dd = w ? (KatGetDevicesDesc)(void *)GetProcAddress(w, "GetDevicesDesc") : NULL;
            if (wg && kat_dc && kat_dd) { xr_log("kat: sdk: %s: the treadmills are listed, each player picks one", wp); return wg; }
            kat_dc = NULL, kat_dd = NULL;
        }
    }
    return (KatGetWalkStatus)(void *)GetProcAddress(m, "GetWalkStatus");
#else
    return NULL;
#endif
}

// ---------------------------------------------------------------- simulation
static void sim_load(KatReader *R) {
    char var[40];
    snprintf(var, sizeof var, "SSHD_KAT_SIM_P%d", R->index);
    const char *e = getenv(var);
    if (!e || !*e) e = R->index == 0 ? getenv("SSHD_KAT_SIM") : NULL;   // (the plain variable feeds the first player only: two sims would move both players)
    if (!e || !*e) return;
    char *buf = NULL;
    FILE *f = fopen(e, "rb");
    if (f) {
        buf = calloc(1, 8192);
        size_t n = fread(buf, 1, 8191, f);
        buf[n] = 0;
        fclose(f);
    } else buf = strdup(e);
    char *sp = NULL;
    int scene = 0;
    for (char *tok = strtok_r(buf, ",;\r\n", &sp); tok && R->nsim < 160; tok = strtok_r(NULL, ",;\r\n", &sp)) {
        while (*tok == ' ') tok++;
        if (*tok == '#' || !*tok) continue;
        if (*tok == '|') { scene++; tok++; if (!*tok) continue; }
        double t = 0, hd = 0;
        char sv[24] = "0";
        int got = sscanf(tok, "%lf:%23[^:]:%lf", &t, sv, &hd);
        if (got < 2) continue;
        bool raw = sv[0] == 'm' || sv[0] == 'b', jump = sv[0] == 'j';
        int stam = sv[0] == 'k' ? atoi(sv + 1) : -1;
        R->sim[R->nsim].t = t, R->sim[R->nsim].v = (float)atof(raw || jump || stam >= 0 ? sv + 1 : sv), R->sim[R->nsim].hdg = (float)hd, R->sim[R->nsim].raw = raw, R->sim[R->nsim].spr = sv[0] == 'b', R->sim[R->nsim].jump = jump, R->sim[R->nsim].stam = stam, R->sim[R->nsim].scene = scene;
        R->nsim++;
    }
    free(buf);
    R->sim_log = getenv("SSHD_KAT_LOG") != NULL;
    R->nscenes = scene + 1;
    xr_log("kat: SSHD_KAT_SIM: %d steps in %d scene(s)", R->nsim, R->nscenes);
}

void kat_reader_poll(KatReader *R, KatState *out, bool world) {
    memset(out, 0, sizeof *out);
    if (!R) return;
    if (!R->started) {
        R->started = true;
        sim_load(R);
        if (!R->nsim && !getenv("SSHD_KAT_NO_HID") && strcmp(R->device, "off") && pthread_create(&R->th, NULL, kat_thread, R) == 0) R->thread_on = true;
    }
    double now = mono_s();
    pthread_mutex_lock(&R->lock);
    if (R->nsim) {   // the simulation replaces the device
        out->connected = out->sim = out->has_heading = true;
        snprintf(out->name, sizeof out->name, "KAT (simulated)"), snprintf(out->backend, sizeof out->backend, "sim");
        if (world && (!R->sim_init || (!R->world_prev && now - R->world_off > 2.0))) {   // the first world, or the world is back after a reboot (the next scene)
            if (R->sim_init && R->scene + 1 < R->nscenes) R->scene++;
            R->sim_init = true, R->sim_t0 = now, R->sim_last = -2;
            xr_log("kat: sim scene %d starts", R->scene);
        }
        if (!world && R->world_prev) R->world_off = now;
        R->world_prev = world;
        if (R->sim_init) {
            double t = now - R->sim_t0;
            int k = -1;
            for (int i = 0; i < R->nsim; i++)
                if (R->sim[i].scene == R->scene && R->sim[i].t <= t && !R->sim[i].jump && R->sim[i].stam < 0) k = i;
            for (int i = 0; i < R->nsim; i++)   // (a stamina switch is applied once its time has come, whatever step is the current one)
                if (R->sim[i].scene == R->scene && R->sim[i].stam >= 0 && R->sim[i].t <= t) g_kat_stamina_sim = R->sim[i].stam != 0;
            for (int i = 0; i < R->nsim; i++)   // (a jump entry presses X for a quarter second, over whatever the walk is doing)
                if (R->sim[i].scene == R->scene && R->sim[i].jump && R->sim[i].t <= t && t < R->sim[i].t + 0.25) out->sim_x = true;
            if (k != R->sim_last) {
                R->sim_last = k;
                if (k >= 0) xr_log("kat: sim step t=%.0f %s%.2f heading %.0f", R->sim[k].t, R->sim[k].raw ? (R->sim[k].spr ? "stick+B " : "stick ") : "m/s ", R->sim[k].v, R->sim[k].hdg);
            }
            if (k >= 0) {
                out->speed = R->sim[k].v, out->heading = R->sim[k].hdg * (PI_F / 180.0f), out->raw_stick = R->sim[k].raw, out->raw_sprint = R->sim[k].spr;
                out->streaming = true;
            }
        }
        pthread_mutex_unlock(&R->lock);
        return;
    }
    if (R->sdk_found) {   // Gateway's SDK, when it is installed: its calibrated walk status
        out->connected = R->sdk_conn && now - R->sdk_t < 1.0;
        out->streaming = out->connected;
        out->idle = out->connected && now - R->sdk_move_t > 3.0;
        snprintf(out->name, sizeof out->name, "%s", R->sdk_name[0] ? R->sdk_name : "KAT treadmill"), snprintf(out->backend, sizeof out->backend, "sdk");
        out->speed = R->sdk_speed * R->unit, out->has_heading = R->sdk_has_heading, out->heading = R->sdk_heading;
        pthread_mutex_unlock(&R->lock);
        return;
    }
    if (!strcmp(R->device, "off")) { pthread_mutex_unlock(&R->lock); return; }   // (this player has no treadmill)
    out->connected = R->connected;
    snprintf(out->name, sizeof out->name, "%s", R->name), snprintf(out->backend, sizeof out->backend, "%s", R->backend);
    if (R->connected) {
        out->streaming = now - R->rx_t < 0.5;
        out->idle = now - R->rx_t > 3.0;   // (nothing decoded for 3 s: asleep, or a receiver whose packets this reader cannot read yet - the stick stays the player's)
        // the filtered walking speed: the faster grounded foot, quick up (0.1 s), slow down (0.4 s); no foot packet for 0.5 s: standing
        double dt = R->speed_t ? now - R->speed_t : 0.0;
        R->speed_t = now;
        float target = 0;
        if (R->c3) {
            target = kat_c3_slide_speed(&R->slide, now);   // (C3 Core: Gateway's units from the feet's forward slide, signed: backward is negative)
            // a run with short, quick steps slides less than the walk (kat_c3.h): the step rate's speed when it is the larger, and only while the feet slide forward
            // (standing, turning on the spot and walking backward stay the slide's). LARECOMP_KAT_CADENCE=0 / 1 overrides the treadmill's calibration.
            const KatCalib *kc = kat_calib_for(R->using_, R->who);
            const char *ce = getenv("LARECOMP_KAT_CADENCE");
            if (ce && *ce ? atoi(ce) != 0 : kc && kc->cadence) {
                const float cs = target > 0.15f ? kat_c3_cad_speed(&R->cad, now) : 0.0f;
                if (R->log && now - R->cad_log >= 1.0) R->cad_log = now, xr_log("kat: slide speed %.2f, %.2f steps a second -> step speed %.2f", target, kat_c3_cad_steps(&R->cad, now), cs);
                if (cs > target) target = cs;
            }
        } else
            for (int f = 0; f < 2; f++)
                if (now - R->foot_t[f] < 0.5 && R->foot_v[f] > target) target = R->foot_v[f];
        float tau = target > R->speed ? 0.1f : 0.4f, a = 1.0f - expf(-(float)dt / tau);
        R->speed += (target - R->speed) * (dt > 0 ? a : 0);
        out->speed = R->speed * R->unit;
        out->has_heading = R->has_heading && out->streaming;
        out->heading = R->heading;
        out->recenter = R->recenter;
    }
    pthread_mutex_unlock(&R->lock);
}

static KatReader *default_reader(void) {
    if (!g_default) g_default = kat_reader_open(g_kat_device, g_kat_player, g_kat_unit);
    return g_default;
}
void kat_poll(KatState *out, bool world) { kat_reader_poll(default_reader(), out, world); }
void kat_take(void) { kat_reader_take(default_reader()); }
void kat_using(char *serial, int sn, char *other, int on) { kat_reader_using(default_reader(), serial, sn, other, on); }
void kat_set_device(const char *d) {
    snprintf(g_kat_device, sizeof g_kat_device, "%s", d ? d : "");
    if (g_default) { pthread_mutex_lock(&g_default->lock); snprintf(g_default->device, sizeof g_default->device, "%s", g_kat_device); pthread_mutex_unlock(&g_default->lock); }
}
void kat_set_player_name(const char *n) {
    snprintf(g_kat_player, sizeof g_kat_player, "%s", n ? n : "");
    if (g_default) { pthread_mutex_lock(&g_default->lock); snprintf(g_default->player, sizeof g_default->player, "%s", g_kat_player); pthread_mutex_unlock(&g_default->lock); }
}
void kat_set_unit(float u) { g_kat_unit = u > 0 ? u : 1.0f; if (g_default) g_default->unit = g_kat_unit; }

KatReader *kat_reader_open(const char *device, const char *player_name, float unit) {
    KatReader *R = (KatReader *)calloc(1, sizeof *R);
    if (!R) return NULL;
    pthread_mutex_init(&R->lock, NULL);
    snprintf(R->device, sizeof R->device, "%s", device ? device : "");
    snprintf(R->player, sizeof R->player, "%s", player_name ? player_name : "");
    R->unit = unit > 0 ? unit : 1.0f;
    R->take_at = -1;
    R->log = getenv("SSHD_KAT_LOG") != NULL;
    pthread_mutex_lock(&g_reg);
    int slot = -1;
    for (int i = 0; i < 8; i++) if (!g_readers[i]) { slot = i; break; }
    if (slot >= 0) g_readers[slot] = R, R->index = slot;
    pthread_mutex_unlock(&g_reg);
    if (slot < 0) { free(R); return NULL; }   // (8 readers at most: more than any plan)
    return R;
}
void kat_reader_close(KatReader *R) {
    if (!R) return;
    R->stop = true;
    if (R->thread_on) pthread_join(R->th, NULL);
    pthread_mutex_lock(&g_reg);
    for (int i = 0; i < 8; i++) if (g_readers[i] == R) g_readers[i] = NULL;
    for (int i = 0; i < 16; i++) if (g_owned[i].by == R) g_owned[i].by = NULL, g_owned[i].path[0] = 0;
    pthread_mutex_unlock(&g_reg);
    if (g_default == R) g_default = NULL;
    pthread_mutex_destroy(&R->lock);
    free(R);
}

void kat_status_text(char *out, int n) {
    KatState s;
    kat_poll(&s, false);
    if (s.connected) snprintf(out, (size_t)n, "%s connected (%s%s)", s.name[0] ? s.name : "KAT treadmill", s.backend, s.streaming ? ", streaming" : ", no data yet");
    else snprintf(out, (size_t)n, "KAT treadmill not connected");
}
