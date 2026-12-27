/* fake_headset.c - a headset without a headset, for the PC compute host (runtime/xr/xr_stream_win.c): what the Quest client does on the wire, as a command-line
 * program. Ported from the sister Breath of the Wild project's tools/fake_headset.c. Discovery, HELLO / ACK, keep-alive and the stream tap are the compute layer's
 * own sshd/stream/compute_client.c (the code the Quest app will run). It decodes with the system's ffmpeg after the run (work/deps' FFmpeg has no H.265 decoder).
 *
 *   fake_headset [--addr 127.0.0.1[:47821]] [--secs 60] [--out DIR] [--hz 72] [--sweep-deg 20] [--sweep-hz 0.25] [--png-every 30] [--png-max 12]
 *                [--ipd-um 63000] [--eye-w 1696 --eye-h 1296] [--presence-port N] [--target NAME] [--yaw-only] [--pad-test 1] [--pad-at 8] [--swing 1] [--depth 1]
 *
 * Sends POSE packets (head at 1.6 m, yaw sweeping +-sweep-deg), STATS once a second and KEYFRAME on a reassembly stall; receives VIDEO through stream_rx.c, keeps
 * every access unit, writes DIR/stream.h265 and DIR/frames.csv (frame id, key, bytes, the yaw the host rendered the frame with, pose stamp, host encode us, the age of
 * the pose when the frame was complete here = loopback end-to-end latency up to the decoder), then decodes the stream and writes every --png-every picture
 * as DIR/frame_NNNN_yawY.png (half size, both eyes side by side; the yaw the host rendered it with in the name). One summary line a second and a final VERDICT. Exit 0 = PASS.
 * --pad-test 1: from --pad-at seconds on (default 8) the controllers press every Touch control once, in a fixed order, 0.5 s each (right A, B, left X, Y, Menu, Y+Menu, triggers,
 * grips, stick clicks, then both sticks), and the right hand's aim pose sweeps +-30 deg of yaw: the host log (runtime/xr/xr_stream_win.c, "headset pad:" lines and, with
 * LARECOMP_SSHD_JOYDUAL=1, "hand R:" lines) shows they arrived. The expected "headset pad" sequence is printed to the host log as buttons 0x0001, 0x0002, 0x0004, 0x0008, 0x0400,
 * 0x0800, 0x0200 (ZR), 0x0100 (ZL), 0x0040 (L), 0x0080 (R), 0x0010, 0x0020, then the stick lines.
 * --loss P --loss-from A --loss-to B: from A to B seconds after the first packet P percent of the video packets are thrown away, as on a bad link.
 *
 * AUDIO (STREAM_T_AUDIO, Opus 48 kHz stereo, runtime/xr/xr_stream_audio.c): decoded as it arrives (lost frames concealed) into <out>.wav (16-bit stereo; the wav of --out DIR is DIR.wav);
 * the run prints the audio level per second, the number of frames lost, and the A/V offset once a second: the host clock time of the newest audio sample received minus the
 * render_ts of the newest video frame (both on the compute's clock; positive = the audio is ahead of the picture), and the summary gives mean / p50 / min / max.
 * Build: bash sshd/tools/build_fake_headset.sh (no FFmpeg libraries needed; --ffmpeg PATH names the ffmpeg.exe used to decode). */
#define _GNU_SOURCE
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../runtime/xr/xr_controls.h"
#include "../stream/compute_client.h"
#include "../stream/net_shim.h"
#include "../stream/stream_proto.h"
#include "../stream/stream_rx.h"
#include <opus/opus.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

static const char *arg(int argc, char **argv, const char *key, const char *def) {
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], key)) return argv[i + 1];
    return def;
}
static uint64_t now_ns(void) { return ns_now_us() * 1000ull; }

typedef struct { uint8_t *d; size_t n; int key; float yaw; uint32_t id; } AU;
#define MAXSEC 4096
static struct {
    OpusDecoder *dec;
    FILE *wav;
    int have_pos;
    uint64_t next_pos, rx, lost, late, samples, last_audio_ns, last_video_ns;
    double sec_sq[MAXSEC]; uint64_t sec_n[MAXSEC]; uint64_t first_pos;
    float av_ms[MAXSEC]; unsigned n_av;
    double peak;
} AUD;
#define NSAMP 8192
static struct {
    ComputeClient *cl;
    StreamRx *rx;
    ns_mutex mu;
    FILE *es, *csv;
    char out[512];
    int swing, flat_pad;
    int hz, png_every, png_max, pad_test;
    double pad_at;
    double sweep_deg, sweep_hz; double loss, loss_from, loss_to;
    uint64_t t0;
    volatile int stop;
    uint64_t frames, keys, bytes, poses, key_reqs, last_frames, last_bytes, last_poses;
    uint32_t last_shown_id;
    float age_ms[NSAMP], enc_us[NSAMP];
    unsigned n_age, n_age_all;
    float yaw_min, yaw_max;
    uint32_t seq, ctl_seq, w, h;
    AU *au;
    size_t nau, capau;
    double age_sum, age_max;
    uint64_t age_cnt;
} G;

static int cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void pct(const float *v, unsigned n, float *p50, float *p95) {
    if (n > NSAMP) n = NSAMP;
    if (!n) { *p50 = *p95 = 0; return; }
    float *t = malloc(n * sizeof *t);
    memcpy(t, v, n * sizeof *t);
    qsort(t, n, sizeof *t, cmpf);
    *p50 = t[n / 2], *p95 = t[(n * 95) / 100 >= n ? n - 1 : (n * 95) / 100];
    free(t);
}
static void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

/* ---- sending ---------------------------------------------------------------------------------------------------------------------- */
static float yaw_of(const float q[4]) { return 2.0f * atan2f(q[1], q[3]); }   /* (a pure yaw: the sweep only turns about y) */
static void send_pose(uint32_t token, uint64_t t, float ipd) {
    StreamPoseMsg m;
    memset(&m, 0, sizeof m);
    m.t_ns = t;
    m.last_frame_id = G.last_shown_id;
    m.flags = STREAM_POSE_HEAD_VALID | STREAM_POSE_L_VALID | STREAM_POSE_R_VALID | STREAM_POSE_EYES;
    double secs = (double)(t - G.t0) / 1e9, w = 2.0 * 3.14159265358979 * G.sweep_hz;
    float yaw = (float)(G.sweep_deg * 3.14159265358979 / 180.0 * sin(w * secs));
    float q[4] = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)};
    m.head = (StreamPose){{0.0f, 1.6f, 0.0f}, {q[0], q[1], q[2], q[3]}};
    m.ang_vel[1] = (float)(G.sweep_deg * 3.14159265358979 / 180.0 * w * cos(w * secs));
    for (int e = 0; e < 2; e++) {
        float ox = (e ? 0.5f : -0.5f) * ipd, c = cosf(yaw), s = sinf(yaw);
        m.eye[e] = (StreamPose){{m.head.p[0] + c * ox, m.head.p[1], m.head.p[2] - s * ox}, {q[0], q[1], q[2], q[3]}};
    }
    for (int h = 0; h < 2; h++) {
        m.ctl[h].grip = (StreamPose){{h ? 0.25f : -0.25f, 1.15f, -0.3f}, {0, 0, 0, 1}};
        m.ctl[h].aim = m.ctl[h].grip;
    }
    if (G.swing && secs >= G.pad_at) {   /* the XRCTL script's downward slash of the right hand (wind up 0.6 s, stroke 0.2 s, back 0.7 s), every 2 s */
        static XrCtlScript *sc;
        static StreamPoseMsg g;
        char err[128];
        if (!sc) sc = xr_controls_script_parse("swing right down 0\n", err, sizeof err);
        if (sc) xr_controls_script_pose(sc, fmod(secs - G.pad_at, 2.0) * 1000.0, &g), m.ctl[1] = g.ctl[1];
    }
    if (G.flat_pad) {   /* a flat client: no hands, a right-stick flick every 2 s (the sword by stick) */
        m.flags = STREAM_POSE_HEAD_VALID | STREAM_POSE_EYES;
        if (secs >= G.pad_at && fmod(secs - G.pad_at, 2.0) < 0.15) m.ctl[1].stick_x = 1.0f;
    }
    if (G.pad_test) {
        double ps = secs - G.pad_at;
        if (ps >= 0) {   /* the right hand's aim sweeps +-30 deg of yaw (about the vertical): the hand's own rate goes with it */
            float hy = (float)(30.0 * 3.14159265358979 / 180.0 * sin(2.0 * 3.14159265358979 * 0.5 * ps));
            float hr = (float)(30.0 * 3.14159265358979 / 180.0 * 2.0 * 3.14159265358979 * 0.5 * cos(2.0 * 3.14159265358979 * 0.5 * ps));
            float hq[4] = {0, sinf(hy * 0.5f), 0, cosf(hy * 0.5f)};
            memcpy(m.ctl[1].aim.q, hq, sizeof hq), memcpy(m.ctl[1].grip.q, hq, sizeof hq);
            m.ctl[1].ang_vel[1] = hr;
        }
        int step = ps < 0 ? -1 : (int)(ps / 0.5);
        StreamController *l = &m.ctl[0], *r = &m.ctl[1];
        switch (step) {
        case 0: r->buttons = STREAM_BTN_A_X; break;                                    /* A      -> 0x0001 */
        case 1: r->buttons = STREAM_BTN_B_Y; break;                                    /* B      -> 0x0002 */
        case 2: l->buttons = STREAM_BTN_A_X; break;                                    /* X      -> 0x0004 */
        case 3: l->buttons = STREAM_BTN_B_Y; break;                                    /* Y      -> 0x0008 */
        case 4: l->buttons = STREAM_BTN_MENU; break;                                   /* Plus   -> 0x0400 */
        case 5: l->buttons = STREAM_BTN_MENU | STREAM_BTN_B_Y; break;                  /* Minus  -> 0x0800 */
        case 6: r->trigger = 1.0f; break;                                              /* ZR     -> 0x0200 */
        case 7: l->trigger = 1.0f; break;                                              /* ZL     -> 0x0100 */
        case 8: l->squeeze = 1.0f; break;                                              /* L      -> 0x0040 */
        case 9: r->squeeze = 1.0f; break;                                              /* R      -> 0x0080 */
        case 10: l->buttons = STREAM_BTN_STICK; break;                                 /* LSTICK -> 0x0010 */
        case 11: r->buttons = STREAM_BTN_STICK; break;                                 /* RSTICK -> 0x0020 */
        case 12: l->stick_x = 0.8f, l->stick_y = 0.6f; break;                          /* left stick 26214,19660 (about) */
        case 13: r->stick_x = -1.0f, r->stick_y = 0.0f; break;                         /* right stick -32767,0 */
        case 14: l->stick_x = 0.05f, l->stick_y = 0.05f; break;                        /* inside the dead zone: nothing */
        default: break;
        }
    }
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_POSE, .session = token, .seq = G.seq++};
    int n = stream_pack_pose(buf, sizeof buf, &h, &m);
    if (n > 0 && compute_client_send(G.cl, buf, n) == 0) G.poses++;
}
static void send_control(uint32_t token, int op, uint32_t a, uint32_t b) {
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_CONTROL, .session = token, .seq = G.ctl_seq++};
    StreamControl cm = {(uint8_t)op, a, b, now_ns() / 1000};
    int n = stream_pack_control(buf, sizeof buf, &h, &cm);
    if (n > 0) compute_client_send(G.cl, buf, n);
}

/* ---- receiving -------------------------------------------------------------------------------------------------------------------- */
static void wav_header(FILE *f, uint32_t bytes) {
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004, 0x61746164, bytes};
    fseek(f, 0, SEEK_SET), fwrite(h, 4, 11, f), fseek(f, 0, SEEK_END);
}
static void audio_pcm(const float *pcm, int frames) {   /* (G.mu held) into the wav and the per-second level */
    int16_t o[960 * 2 * 2];
    for (int i = 0; i < frames; i++) {
        double e = 0;
        for (int c = 0; c < 2; c++) {
            float v = pcm[i * 2 + c];
            if (v > 1) v = 1; else if (v < -1) v = -1;
            o[i * 2 + c] = (int16_t)lrintf(v * 32767.0f);
            e += (double)v * v;
            if (fabs(v) > AUD.peak) AUD.peak = fabs(v);
        }
        uint64_t sec = AUD.samples / 48000;
        if (sec < MAXSEC) AUD.sec_sq[sec] += e / 2, AUD.sec_n[sec]++;
        AUD.samples++;
    }
    if (AUD.wav) fwrite(o, 4, (size_t)frames, AUD.wav);
}
static void on_audio(const uint8_t *payload, size_t n) {
    StreamAudio a;
    float out[5760 * 2];
    if (stream_unpack_audio(payload, n, &a) != STREAM_OK || a.codec != 1 || a.channels != 2 || a.frame_samples > 960) return;
    ns_mutex_lock(&G.mu);
    if (!AUD.dec) { int err = 0; AUD.dec = opus_decoder_create(48000, 2, &err); if (!AUD.dec) { ns_mutex_unlock(&G.mu); return; } }
    AUD.rx++;
    if (!AUD.have_pos) AUD.have_pos = 1, AUD.next_pos = a.sample_pos, AUD.first_pos = a.sample_pos;
    int64_t gap = (int64_t)(a.sample_pos - AUD.next_pos);
    if (gap < 0) { AUD.late++; ns_mutex_unlock(&G.mu); return; }
    for (int64_t m = gap / a.frame_samples; m > 0; m--) {
        AUD.lost++;
        int k = opus_decode_float(AUD.dec, NULL, 0, out, a.frame_samples, 0);
        if (k > 0) audio_pcm(out, k);
    }
    int k = opus_decode_float(AUD.dec, a.data, a.len, out, a.frame_samples, 0);
    if (k > 0) audio_pcm(out, k);
    AUD.next_pos = a.sample_pos + a.frame_samples;
    AUD.last_audio_ns = a.sample_pos * 1000000ull / 48ull;   /* the compute's clock */
    ns_mutex_unlock(&G.mu);
}
static void on_video_packet(void *ctx, const StreamHdr *hd, const uint8_t *payload, size_t n) {
    (void)ctx;
    static double t0;
    if (!t0) t0 = (double)now_ns() * 1e-9;
    double t = (double)now_ns() * 1e-9 - t0;
    static uint32_t rnd = 12345;
    if (hd->type == STREAM_T_VIDEO && G.loss > 0 && t >= G.loss_from && t < G.loss_to && (rnd = rnd * 1664525u + 1013904223u) / 4294967296.0 * 100.0 < G.loss) return;   /* (a bad link) */
    if (hd->type == STREAM_T_VIDEO) stream_rx_packet(G.rx, hd, payload, n, now_ns());
    else if (hd->type == STREAM_T_AUDIO) on_audio(payload, n);
}
static void on_frame(void *ctx, uint32_t id, int key, const StreamVideoMeta *m, const uint8_t *d, size_t n, uint64_t done_ns) {
    (void)ctx;
    ns_mutex_lock(&G.mu);
    if (G.es) fwrite(d, 1, n, G.es);
    float yaw = yaw_of(m->pose.q) * 180.0f / 3.14159265f;
    float age = -1;
    if (m->pose_ts_ns && done_ns > m->pose_ts_ns && done_ns - m->pose_ts_ns < 5000000000ull) age = (float)(done_ns - m->pose_ts_ns) / 1e6f;
    if (G.csv) fprintf(G.csv, "%llu,%u,%d,%zu,%.3f,%llu,%u,%.2f\n", (unsigned long long)G.frames, id, key, n, yaw, (unsigned long long)m->pose_ts_ns, m->encode_us, age);
    if (G.nau == G.capau) { G.capau = G.capau ? G.capau * 2 : 1024; G.au = realloc(G.au, G.capau * sizeof *G.au); }
    G.au[G.nau++] = (AU){memcpy(malloc(n), d, n), n, key, yaw, id};
    G.frames++, G.bytes += n;
    if (m->render_ts_ns) AUD.last_video_ns = m->render_ts_ns;
    if (key) G.keys++;
    G.last_shown_id = id;
    G.w = m->width, G.h = m->height;
    {   /* the field each eye's picture was drawn with, said when it changes by more than half a degree (the first 20 times) */
        static float last[8];
        static int said;
        const float f[8] = {m->fov[0].left, m->fov[0].right, m->fov[0].up, m->fov[0].down, m->fov[1].left, m->fov[1].right, m->fov[1].up, m->fov[1].down};
        int moved = 0;
        for (int i = 0; i < 8; i++) moved |= fabsf(f[i] - last[i]) > 0.0087f;
        if (moved && said < 20) {
            said++, memcpy(last, f, sizeof last);
            say("picture %llu field (tan left/right/up/down): L %.4f %.4f %.4f %.4f R %.4f %.4f %.4f %.4f", (unsigned long long)G.frames, tanf(-f[0]), tanf(f[1]), tanf(f[2]), tanf(-f[3]), tanf(-f[4]), tanf(f[5]), tanf(f[6]), tanf(-f[7]));
        }
    }
    if (yaw < G.yaw_min) G.yaw_min = yaw;
    if (yaw > G.yaw_max) G.yaw_max = yaw;
    if (age >= 0) {
        G.age_ms[G.n_age % NSAMP] = age, G.enc_us[G.n_age % NSAMP] = (float)m->encode_us, G.n_age++;
        G.age_sum += age, G.age_cnt++;
        if (age > G.age_max) G.age_max = age;
    }
    ns_mutex_unlock(&G.mu);
}
static void on_need_key(void *ctx, const char *why) {
    (void)ctx, (void)why;
    uint32_t tk = compute_client_token(G.cl);
    if (tk) send_control(tk, STREAM_OP_KEYFRAME, 0, 0), G.key_reqs++;
}
static void events(void *ctx, int ev, const char *text) {
    (void)ctx;
    static const char *n[] = {"?", "CONNECTED", "REFUSED", "LOST", "SAVE_STORED", "PENDING", "DISCONNECTED", "FAILED"};
    say("EVENT %s %s", ev >= 1 && ev <= 7 ? n[ev] : "?", text);
}

/* ---- decode: the system's ffmpeg (the FFmpeg in work/deps is built without an H.265 decoder), a PNG of every Nth picture ------------------------------------------ */
static int run_cmd(const char *fmt, ...) {
    char c[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c, sizeof c, fmt, ap);
    va_end(ap);
#ifdef _WIN32
    char w[2100];
    snprintf(w, sizeof w, "\"%s\"", c);   /* (cmd /c strips the outer quotes of a command that starts with a quote) */
    return system(w);
#else
    return system(c);
#endif
}
static int decode_all(const char *ffmpeg) {
    char es[600], cmd[1400];
    snprintf(es, sizeof es, "%s/stream.h265", G.out);
    int every = G.png_every > 0 ? G.png_every : 1000000;
    /* the whole stream is decoded (timed: software HEVC, whole process incl. start-up); every Nth picture goes to PNG at half size */
    uint64_t t0 = now_ns();
    int rc = run_cmd("\"%s\" -v error -y -i \"%s\" -vf \"select='not(mod(n\\,%d))',scale=iw/2:-1\" -vsync 0 -frames:v %d \"%s/dec_%%04d.png\"", ffmpeg, es, every, G.png_max, G.out);
    double ms = (double)(now_ns() - t0) / 1e6;
    (void)cmd;
    int pngs = 0;
    for (int k = 1; k <= G.png_max; k++) {   /* name each picture after the yaw the host says it rendered it with */
        char from[640], to[700];
        snprintf(from, sizeof from, "%s/dec_%04d.png", G.out, k);
        size_t idx = (size_t)(k - 1) * (size_t)every;
        if (idx >= G.nau) { remove(from); continue; }
        FILE *f = fopen(from, "rb");
        if (!f) break;
        fclose(f);
        snprintf(to, sizeof to, "%s/frame_%04d_yaw%+05.1f.png", G.out, (int)idx, G.au[idx].yaw);
        remove(to);
        if (rename(from, to) == 0) pngs++;
    }
    say("decode: ffmpeg exit %d, whole stream (%llu pictures) decoded in %.0f ms wall (includes process start), %d PNG (half size, both eyes side by side)", rc, (unsigned long long)G.nau, ms, pngs);
    return rc == 0 ? (int)G.nau : -1;
}

int main(int argc, char **argv) {
    ns_init();
    memset(&G, 0, sizeof G);
    ns_mutex_init(&G.mu);
    const char *name = arg(argc, argv, "--name", "FakeQuest3"), *target = arg(argc, argv, "--target", "");
    const char *addr = arg(argc, argv, "--addr", ""), *ffmpeg = arg(argc, argv, "--ffmpeg", "C:\\FFmpeg\\bin\\ffmpeg.exe");
    int secs = atoi(arg(argc, argv, "--secs", "60"));
    G.hz = atoi(arg(argc, argv, "--hz", "72"));
    int send_fov = atoi(arg(argc, argv, "--fov", "1"));
    G.sweep_deg = atof(arg(argc, argv, "--sweep-deg", "20"));
    G.sweep_hz = atof(arg(argc, argv, "--sweep-hz", "0.25"));
    G.png_every = atoi(arg(argc, argv, "--png-every", "30"));
    G.swing = atoi(arg(argc, argv, "--swing", "0"));
    G.flat_pad = atoi(arg(argc, argv, "--flat-pad", "0"));
    G.pad_test = atoi(arg(argc, argv, "--pad-test", "0"));
    G.pad_at = atof(arg(argc, argv, "--pad-at", "8"));
    G.loss = atof(arg(argc, argv, "--loss", "0"));
    G.loss_from = atof(arg(argc, argv, "--loss-from", "10")), G.loss_to = atof(arg(argc, argv, "--loss-to", "25"));
    G.png_max = atoi(arg(argc, argv, "--png-max", "12"));
    snprintf(G.out, sizeof G.out, "%s", arg(argc, argv, "--out", "fake_headset_out"));
    MKDIR(G.out);
    char path[600], savedir[600], backup[600];
    snprintf(savedir, sizeof savedir, "%s/save", G.out), MKDIR(savedir);
    snprintf(backup, sizeof backup, "%s/backup", G.out), MKDIR(backup);

    ComputeClientCfg c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "%s", name);
    c.id = 0xFA4E0000ull + (uint64_t)(ns_now_ms() & 0xffff);
    if (*arg(argc, argv, "--id", "")) c.id = strtoull(arg(argc, argv, "--id", ""), NULL, 0);   /* (the same headset across runs, as a real one is) */
    c.game_version = 190;
    c.codecs = STREAM_CODEC_H265;
    c.display_hz = (uint16_t)G.hz;
    c.eye_w = (uint16_t)atoi(arg(argc, argv, "--eye-w", "1696")), c.eye_h = (uint16_t)atoi(arg(argc, argv, "--eye-h", "1296"));
    snprintf(c.model, sizeof c.model, "Quest 3");
    c.ipd_um = (uint16_t)atoi(arg(argc, argv, "--ipd-um", "63000"));
    c.caps = STREAM_CAP_EYE_POSES;
    if (atoi(arg(argc, argv, "--depth", "0"))) c.caps |= STREAM_CAP_DEPTH;   /* the host then appends the depth strip under the colour: the PNGs show the whole decoded frame, strip included */
    snprintf(c.save_dir, sizeof c.save_dir, "%s", savedir);
    snprintf(c.backup_dir, sizeof c.backup_dir, "%s", backup);
    c.presence_port = (uint16_t)atoi(arg(argc, argv, "--presence-port", "0"));
    c.on_event = events;
    G.cl = compute_client_start(&c);
    if (!G.cl) { say("VERDICT FAIL: the client could not start (socket)"); return 2; }
    StreamRxCfg rc = {.on_frame = on_frame, .on_need_key = on_need_key, .fps_hint = 60};
    G.rx = stream_rx_new(&rc);
    compute_client_set_stream_rx(G.cl, on_video_packet, NULL);
    say("fake headset \"%s\" (%s, %ux%u per eye, %d Hz) -> %s", name, c.model, c.eye_w, c.eye_h, G.hz, addr[0] ? addr : target[0] ? target : "(any compute that announces)");

    char ip[64] = "";
    int port = 0;
    if (addr[0]) {
        snprintf(ip, sizeof ip, "%s", addr);
        char *colon = strchr(ip, ':');
        if (colon) *colon = 0, port = atoi(colon + 1);
        if (compute_client_connect_addr(G.cl, ip, (uint16_t)port) != 0) { say("VERDICT FAIL: connect_addr refused to start"); return 2; }
    } else {
        uint64_t t_end = ns_now_ms() + 20000, id = 0;
        while (ns_now_ms() < t_end && !id) {
            ComputeInfo ci[16];
            int n = compute_client_list(G.cl, ci, 16);
            for (int i = 0; i < n; i++) {
                say("DISCOVERED \"%s\" %s:%u state \"%s\" hw_encode %d codecs 0x%x max eye %ux%u", ci[i].name, ci[i].addr, ci[i].port, ci[i].state_text, ci[i].hw_encode, ci[i].codecs, ci[i].max_eye_w, ci[i].max_eye_h);
                if (!target[0] || !strcmp(ci[i].name, target)) id = ci[i].id;
            }
            if (!id) ns_sleep_ms(500);
        }
        if (!id || compute_client_connect(G.cl, id) != 0) { say("VERDICT FAIL: no compute found"); return 1; }
    }
    int st = CC_CONNECTING;
    uint64_t t_end = ns_now_ms() + 30000;
    ComputeStatus cs;
    while (ns_now_ms() < t_end) {
        compute_client_status(G.cl, &cs);
        st = cs.status;
        if (st == CC_CONNECTED || st == CC_REFUSED || st == CC_FAILED || st == CC_LOST) break;
        if (st == CC_NEED_DECISION) compute_client_resolve(G.cl, 1);
        ns_sleep_ms(100);
    }
    say("connect answer: %s \"%s\"", compute_client_status_name(st), cs.message);
    if (st != CC_CONNECTED) { say("VERDICT FAIL: not connected"); compute_client_stop(G.cl); return 1; }
    uint32_t token = compute_client_token(G.cl);
    StreamAck ack;
    if (compute_client_ack(G.cl, &ack) == 0) say("ACK: eye %ux%u, %u fps, codec %u, bitrate %u kbit/s", ack.eye_w, ack.eye_h, ack.fps, ack.codec, ack.bitrate_kbps);
    snprintf(path, sizeof path, "%s/stream.h265", G.out);
    G.es = fopen(path, "wb");
    snprintf(path, sizeof path, "%s/frames.csv", G.out);
    G.csv = fopen(path, "w");
    if (G.csv) fprintf(G.csv, "index,frame_id,key,bytes,yaw_deg,pose_ts_ns,encode_us,age_ms\n");
    snprintf(path, sizeof path, "%s.wav", G.out);
    AUD.wav = fopen(path, "wb");
    if (AUD.wav) wav_header(AUD.wav, 0);
    G.t0 = now_ns();
    G.yaw_min = 1e9f, G.yaw_max = -1e9f;
    uint64_t next_pose = G.t0, next_sec = G.t0 + 1000000000ull, t_start = G.t0, period = 1000000000ull / (uint64_t)G.hz;
    float ipd = (float)c.ipd_um / 1e6f;
    while (!G.stop) {
        uint64_t t = now_ns();
        if (t - t_start > (uint64_t)secs * 1000000000ull) break;
        if (t >= next_pose) { send_pose(token, t, ipd); next_pose += period; if (next_pose < t) next_pose = t + period; }
        if (t >= next_sec) {
            next_sec += 1000000000ull;
            if (addr[0]) {   /* as the real client: a host that ended the session or is gone (it starts itself again) is asked for again */
                compute_client_status(G.cl, &cs);
                if (cs.status == CC_IDLE || cs.status == CC_LOST || cs.status == CC_FAILED || cs.status == CC_REFUSED) {
                    say("not connected (%s): connecting again", compute_client_status_name(cs.status));
                    compute_client_set_stream_rx(G.cl, NULL, NULL);
                    stream_rx_free(G.rx);
                    G.rx = stream_rx_new(&rc);
                    compute_client_set_stream_rx(G.cl, on_video_packet, NULL);
                    compute_client_connect_addr(G.cl, ip, (uint16_t)port);
                } else if (cs.status == CC_NEED_DECISION) compute_client_resolve(G.cl, 1);
                uint32_t now_token = compute_client_token(G.cl);
                if (now_token && now_token != token) token = now_token, say("connected again");
            }
            StreamRxStats rs;
            stream_rx_stats(G.rx, &rs);
            ns_mutex_lock(&G.mu);
            float a50, a95, e50, e95;
            pct(G.age_ms, G.n_age, &a50, &a95);
            pct(G.enc_us, G.n_age, &e50, &e95);
            G.n_age = 0;
            if (AUD.last_audio_ns && AUD.last_video_ns) AUD.av_ms[AUD.n_av++ % MAXSEC] = (float)((double)((int64_t)(AUD.last_audio_ns - AUD.last_video_ns)) / 1e6);
            uint64_t sec = AUD.samples / 48000;
            say("audio: %llu frames (+lost %llu late %llu), %.1f s decoded, last full second RMS %.4f, A/V offset (audio - video render time) %.1f ms", (unsigned long long)AUD.rx, (unsigned long long)AUD.lost,
                (unsigned long long)AUD.late, (double)AUD.samples / 48000.0, sec > 0 && AUD.sec_n[sec - 1] ? sqrt(AUD.sec_sq[sec - 1] / (double)AUD.sec_n[sec - 1]) : 0.0, AUD.n_av ? (double)AUD.av_ms[(AUD.n_av - 1) % MAXSEC] : 0.0);
            uint64_t fr = G.frames, by = G.bytes;
            ns_mutex_unlock(&G.mu);
            send_control(token, STREAM_OP_STATS, (uint32_t)rs.delivered, (uint32_t)(rs.lost + rs.skipped));   /* (as xr_client.c: a slow game's late frames are no loss) */
            if (send_fov) {   // the Quest client's eye field (3S: about 94 x 99 degrees, asymmetric), as STREAM_OP_FOV_L / _R
                static const float F[2][4] = {{-54.0f, 40.0f, 49.5f, -49.5f}, {-40.0f, 54.0f, 49.5f, -49.5f}};
                for (int e = 0; e < 2; e++) {
                    float r[4];
                    for (int k = 0; k < 4; k++) r[k] = F[e][k] * 0.0174533f;
                    send_control(token, e ? STREAM_OP_FOV_R : STREAM_OP_FOV_L, STREAM_FOV_PACK(r[0]) | STREAM_FOV_PACK(r[1]) << 16, STREAM_FOV_PACK(r[2]) | STREAM_FOV_PACK(r[3]) << 16);
                }
            }
            say("t=%3d s: %llu frames (+%llu/s), %.1f Mbit/s, lost %llu late %llu keys %llu (requested %llu), pose->frame-complete %.1f/%.1f ms p50/p95 (host encode %.1f ms), poses +%llu/s, yaw seen %.0f..%.0f deg, %ux%u",
                (int)((t - t_start) / 1000000000ull), (unsigned long long)fr, (unsigned long long)(fr - G.last_frames), (double)(by - G.last_bytes) * 8.0 / 1e6, (unsigned long long)rs.lost,
                (unsigned long long)rs.late, (unsigned long long)G.keys, (unsigned long long)G.key_reqs, a50, a95, e50 / 1000.0f, (unsigned long long)(G.poses - G.last_poses),
                G.yaw_min > 1e8f ? 0 : G.yaw_min, G.yaw_max < -1e8f ? 0 : G.yaw_max, G.w, G.h);
            G.last_frames = fr, G.last_bytes = by, G.last_poses = G.poses;
        }
        uint64_t wake = next_pose < next_sec ? next_pose : next_sec, t2 = now_ns();
        if (wake > t2) { uint64_t us = (wake - t2) / 1000; if (us > 2000) ns_sleep_ms((int)(us / 1000) - 1); }
    }
    double run_s = (double)(now_ns() - t_start) / 1e9;
    compute_client_disconnect(G.cl);
    uint64_t t_d = ns_now_ms() + 12000;
    while (ns_now_ms() < t_d) { compute_client_status(G.cl, &cs); if (cs.status == CC_IDLE) break; ns_sleep_ms(100); }
    int disc_ok = cs.status == CC_IDLE;
    say("disconnect: status %s", compute_client_status_name(cs.status));
    compute_client_stop(G.cl);
    ns_mutex_lock(&G.mu);
    if (G.es) fclose(G.es), G.es = NULL;
    if (G.csv) fclose(G.csv), G.csv = NULL;
    ns_mutex_unlock(&G.mu);
    StreamRxStats rs;
    stream_rx_stats(G.rx, &rs);
    int dec = G.frames ? decode_all(ffmpeg) : 0;
    float p50, p95;
    pct(G.age_ms, G.n_age < NSAMP ? G.n_age : NSAMP, &p50, &p95);   // (the last NSAMP frames)
    say("SUMMARY: %llu frames in %.1f s = %.1f fps, %.2f Mbit/s mean, %llu keyframes, lost %llu late %llu, pose->frame-complete mean %.1f ms max %.1f ms, yaw rendered %.0f..%.0f deg (sent +-%.0f), %d decoded",
        (unsigned long long)G.frames, run_s, (double)G.frames / run_s, (double)G.bytes * 8.0 / run_s / 1e6, (unsigned long long)G.keys, (unsigned long long)rs.lost, (unsigned long long)rs.late,
        G.age_cnt ? G.age_sum / (double)G.age_cnt : 0.0, G.age_max, G.yaw_min > 1e8f ? 0 : G.yaw_min, G.yaw_max < -1e8f ? 0 : G.yaw_max, G.sweep_deg, dec);
    // gates (streaming: < 60 ms motion-to-photon): late frames at most 5 %, pose->frame-complete p50 at most
    // 60 ms (SSHD_HS_MAX_P50_MS overrides; the PC-side loopback has no network or decode, so this is the easy part)
    const char *mp = getenv("SSHD_HS_MAX_P50_MS");
    float max_p50 = mp ? (float)atof(mp) : 60.0f;
    int late_ok = rs.late * 20 <= G.frames + 1, lat_ok = p50 <= max_p50;
    if (!late_ok) say("gate: late frames %llu of %llu (> 5 %%)", (unsigned long long)rs.late, (unsigned long long)G.frames);
    if (!lat_ok) say("gate: pose->frame-complete p50 %.1f ms > %.0f ms", p50, max_p50);
    int pass = G.frames > 50 && dec > 0 && disc_ok && rs.lost * 50 <= G.frames + 1 && G.keys > 0 && late_ok && lat_ok;
    say("VERDICT %s (p50 %.1f ms, p95 %.1f ms)", pass ? "PASS" : "FAIL", p50, p95);
    if (AUD.wav) { wav_header(AUD.wav, (uint32_t)(AUD.samples * 4)); fclose(AUD.wav); AUD.wav = NULL; }
    {
        double dur = (double)AUD.samples / 48000.0;
        say("AUDIO: %llu Opus frames, %.2f s decoded, lost %llu late %llu, peak %.3f -> %s.wav", (unsigned long long)AUD.rx, dur, (unsigned long long)AUD.lost, (unsigned long long)AUD.late, AUD.peak, G.out);
        char line[4096]; int o = snprintf(line, sizeof line, "AUDIO RMS per second:");
        uint64_t nsec = (AUD.samples + 47999) / 48000;
        for (uint64_t i = 0; i < nsec && i < MAXSEC && o < (int)sizeof line - 16; i++) o += snprintf(line + o, sizeof line - (size_t)o, " %.4f", AUD.sec_n[i] ? sqrt(AUD.sec_sq[i] / (double)AUD.sec_n[i]) : 0.0);
        say("%s", line);
        if (AUD.n_av) {
            unsigned cnt = AUD.n_av < MAXSEC ? AUD.n_av : MAXSEC; float p50, p95, mn = 1e9f, mx = -1e9f; double sum = 0;
            for (unsigned i = 0; i < cnt; i++) { sum += AUD.av_ms[i]; if (AUD.av_ms[i] < mn) mn = AUD.av_ms[i]; if (AUD.av_ms[i] > mx) mx = AUD.av_ms[i]; }
            pct(AUD.av_ms, cnt, &p50, &p95);
            say("AUDIO A/V offset (audio sample time - video render time, host clock, once a second, %u samples): mean %.1f ms, p50 %.1f, min %.1f, max %.1f", cnt, sum / cnt, p50, mn, mx);
        } else say("AUDIO A/V offset: no sample (no audio or no video)");
    }
    stream_rx_free(G.rx);
    return pass ? 0 : 1;
}
