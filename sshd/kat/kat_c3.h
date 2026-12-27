// KAT Walk C3 Core receiver (USB HID C4F4:3F58, "walk c3 core receiver" / "KATVR"): its packets, the heading and a walking speed in KAT Gateway's own units.
// Header only (no SDL, no game): sshd/kat/kat.c (Linux / Android / Windows without Gateway) uses it.
//
// Where it comes from: the layout is read from KAT's own driver (KAT Gateway\KATDriverC3.dll, its receive loop in StartListen: nothing of it is copied here),
// then checked against Gateway's GetWalkStatus on one clock while somebody walked, jogged, turned a full circle and walked backward on a C3 Core
//.
//
// A report is 32 bytes (no report id). r[0..4] = 1F 55 AA 00 00, r[5] = command: 0x30 sensor data (also the receiver's echo of a start command, with r[6] = 0),
// 0x31 stop echo, 0x32 a sensor's status (battery r[9] & 0x7F percent, bit 7 charging), 0x21 / 0x05 replies to Gateway's queries.
// Sensor data: r[6] & 0x0F = which sensor: 1 the waist (direction), 2 the left foot, 3 the right foot. (r[6] >> 4: a sequence / slot number.)
//   waist: a unit quaternion, int16 little-endian at r[7], r[9], r[11], r[13], / 16384, in the order x y z w (w last). The heading is its yaw about z.
//   foot:  r[7..8] big-endian: the optical sensor's surface reading (900 - it, / 4: about 190-210 on the plate, 0 lifted); r[9..10] / r[11..12] int16 little-endian:
//          the sideways / FORWARD slide since the last packet, / 59055.117 (positive forward, negative walking backward); r[14..25] six big-endian int16 (an IMU).
// Each sensor sends about 88 packets a second. The receiver streams only after a start command (1F 55 AA 00 00 30, see KAT_C3_START) and while the sensors are awake;
// Gateway sends it again whenever 100 ms pass without data, stop is ...31.
//
// Speed: Gateway's moveSpeed z (its units: ~1-2.5 walking, 3-4 jogging, 6-10 running) = about 4.25 x the two feet's forward slide per second, over ~1 s
// (correlation 0.72 against Gateway on one walk; Gateway weighs the step rate too, so a jog reads ~15% lower here). Backward walking is negative here (Gateway
// itself mostly reported 0 for it).
#ifndef KAT_C3_H
#define KAT_C3_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define KAT_C3_VID 0xC4F4
#define KAT_C3_PID 0x3F58
#define KAT_C3_SLIDE_DIV 59055.117f
#define KAT_C3_SPEED_K 4.25f     // Gateway units per (forward slide per second, both feet)
#define KAT_C3_WINDOW 0.6        // seconds of slide summed for the speed
static const uint8_t KAT_C3_START[6] = {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x30};
static const uint8_t KAT_C3_STOP[6] = {0x1F, 0x55, 0xAA, 0x00, 0x00, 0x31};

enum { KAT_C3_NONE = 0, KAT_C3_WAIST = 1, KAT_C3_FOOT_L = 2, KAT_C3_FOOT_R = 3 };
typedef struct {
    int sensor;        // KAT_C3_*
    float q[4];        // waist: x y z w
    float dx, dy;      // foot: sideways / forward slide since the last packet (dy < 0 walking backward)
    int surface;       // foot: (900 - r[7..8]) / 4
} KatC3Packet;

static inline int16_t kat_c3_le16(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }

static inline bool kat_c3_decode(const uint8_t *r, int n, KatC3Packet *o) {
    if (n < 26 || r[0] != 0x1F || r[1] != 0x55 || r[2] != 0xAA || r[5] != 0x30) return false;
    memset(o, 0, sizeof *o);
    int s = r[6] & 0x0F;
    if (s == KAT_C3_WAIST) {
        float n2 = 0;
        for (int i = 0; i < 4; i++) o->q[i] = kat_c3_le16(r + 7 + 2 * i) * (1.0f / 16384.0f), n2 += o->q[i] * o->q[i];
        if (n2 < 0.8f || n2 > 1.25f) return false;
        o->sensor = s;
        return true;
    }
    if (s == KAT_C3_FOOT_L || s == KAT_C3_FOOT_R) {
        o->sensor = s;
        o->surface = (900 - (r[7] << 8 | r[8])) / 4;
        o->dx = kat_c3_le16(r + 9) / KAT_C3_SLIDE_DIV, o->dy = kat_c3_le16(r + 11) / KAT_C3_SLIDE_DIV;
        return true;
    }
    return false;   // (r[6] == 0: the receiver's echo of a start command)
}

// The waist's heading, radians, LEFT positive: the same sense as kat.c's Gateway path (-yaw of Gateway's body quaternion); zero is wherever the sensor's frame
// says (the caller zeroes it with its own recenter). Checked: 0.2 deg rms against Gateway over a full turn.
static inline float kat_c3_heading(const float q[4]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    return atan2f(2 * (w * z + x * y), 1 - 2 * (y * y + z * z));
}

// The feet's forward slide over the last KAT_C3_WINDOW seconds -> a signed speed in Gateway's units
typedef struct { double t[512]; float dy[512]; int head, n; } KatC3Slide;
static inline void kat_c3_slide_add(KatC3Slide *s, double t, float dy) {
    s->t[s->head] = t, s->dy[s->head] = dy;
    s->head = (s->head + 1) % 512;
    if (s->n < 512) s->n++;
}
static inline float kat_c3_slide_speed(const KatC3Slide *s, double now) {
    float sum = 0;
    for (int i = 0; i < s->n; i++) {
        int k = (s->head - 1 - i + 512) % 512;
        if (now - s->t[k] > KAT_C3_WINDOW) break;
        sum += s->dy[k];
    }
    return KAT_C3_SPEED_K * sum / (float)KAT_C3_WINDOW;
}

// Step rate (measured on a C3 Core). The slide alone reads a RUN as slower than a walk for a runner with short, quick steps: the feet were
// on the plate 61-63% of the time walking and 43-49% running, and slid half as far in all (two 10 s recordings: slide speed 1.28
// walking, 0.71 running). What told the two apart was how often a foot comes DOWN: about 1 landing-step a second walking (a shuffle: the feet rarely lift),
// 2.7 running. So a second estimate from the step rate, and the caller takes the larger while the feet slide forward at all.
// A landing: the foot's surface reading comes back after at least 60 ms off the plate, not sooner than 0.33 s after that foot's last landing (flicker at the
// plate's rim). Steps a second = 2 / the median of that foot's last three stride times, the faster foot's (a sensor may lose many packets), capped
// at 4.5; nothing when the foot has not landed for 1.6 strides. Speed = KAT_C3_CAD_K * (steps / KAT_C3_CAD_REF) ^ KAT_C3_CAD_EXP, capped at 6: 0.28 at that
// walk (so the slide's 1.28 stands), 2.85 at the run.
#define KAT_C3_CAD_K 1.4f
#define KAT_C3_CAD_REF 2.0f
#define KAT_C3_CAD_EXP 2.5f
typedef struct { double land[2][4]; int n[2]; int on[2]; double off_t[2]; } KatC3Cadence;   // (on: -1 unknown yet, 0 lifted, 1 on the plate; memset 0 then set on = -1, or leave 0)
static inline void kat_c3_cad_add(KatC3Cadence *c, int foot, double t, bool grounded) {   // foot: 0 left, 1 right
    if (c->on[foot] == 1 && !grounded) c->off_t[foot] = t;
    if (c->on[foot] == 0 && grounded && c->off_t[foot] > 0 && t - c->off_t[foot] >= 0.06 && (!c->n[foot] || t - c->land[foot][c->n[foot] - 1] >= 0.33)) {
        if (c->n[foot] == 4) memmove(&c->land[foot][0], &c->land[foot][1], 3 * sizeof(double)), c->n[foot] = 3;
        c->land[foot][c->n[foot]++] = t;
    }
    c->on[foot] = grounded ? 1 : 0;
}
static inline float kat_c3_cad_steps(const KatC3Cadence *c, double now) {   // steps a second, 0 = not stepping
    float best = 0;
    for (int f = 0; f < 2; f++) {
        int n = c->n[f];
        if (n < 3) continue;
        double iv[3];
        int m = 0;
        for (int i = 1; i < n; i++) iv[m++] = c->land[f][i] - c->land[f][i - 1];
        for (int i = 0; i < m; i++) for (int j = i + 1; j < m; j++) if (iv[j] < iv[i]) { double x = iv[i]; iv[i] = iv[j], iv[j] = x; }
        double med = iv[m / 2];
        if (med <= 0 || now - c->land[f][n - 1] >= 1.6 * med) continue;
        float s = (float)(2.0 / med);
        if (s > 4.5f) s = 4.5f;
        if (s > best) best = s;
    }
    return best;
}
static inline float kat_c3_cad_speed(const KatC3Cadence *c, double now) {
    float s = kat_c3_cad_steps(c, now);
    if (s <= 0) return 0;
    float v = KAT_C3_CAD_K * powf(s / KAT_C3_CAD_REF, KAT_C3_CAD_EXP);
    return v > 6.0f ? 6.0f : v;
}
#endif
