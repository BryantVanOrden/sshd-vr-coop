// Game audio over the stream (ported from the sister Breath of the Wild project's xr_stream_audio.c). One file for both ends.
//
// The compute (Windows, xr_stream_win.c): the audio renderer (runtime/services/audio.c renderer_tick) hands every block of its FINAL mix (float, stereo, 48 kHz, after the
// sink downmix, before the output gain) to g_audio_tap. It is cut into 10 ms frames, encoded as Opus (restricted low delay, 128 kbit/s constrained VBR, complexity 5) and sent as
// STREAM_T_AUDIO on the session socket. Only while a headset session is active; otherwise the tap returns at once. StreamAudio.sample_pos is the frame's first sample on the
// COMPUTE'S CLOCK: (host monotonic ns at the first tapped sample of the session) * 48000 / 1e9, then +480 per frame, so sample_pos * 1e9 / 48000 is comparable with the VIDEO meta's
// render_ts_ns (same clock, the headset sees both and prints the A/V offset) and the receiver's gap = loss logic still works (the numbers are contiguous). While a headset is
// connected the compute's own speaker is muted (the queue still drains, so the game's pacing is unchanged); LARECOMP_SSHD_STREAM_MUTE_LOCAL=0 keeps it on.
// Switches: LARECOMP_SSHD_STREAM_AUDIO=0 (no audio), LARECOMP_SSHD_STREAM_AUDIO_KBPS (128), LARECOMP_SSHD_STREAM_MUTE_LOCAL (1).
//
// The headset (Quest client, xr_client.c rx tap): decode, a small jitter buffer in front of an SDL audio stream (target 60 ms: the stream starts playing once that much is queued;
// more than 120 ms queued drops the arriving frame, so the delay stays bounded; a missing frame is concealed by Opus PLC; an empty stream pauses and refills), plays through SDL.
// Compiled only on Windows (compute) and in the SKY_XR Android build (headset), and only with SSHD_HAVE_OPUS (the Makefile / CMake find libopus).
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../rt.h"
#include "xr_stream_audio.h"

#if (defined(_WIN32) || defined(SKY_XR) || defined(SSHD_STREAM_HOST)) && defined(SSHD_HAVE_OPUS)
#include <opus/opus.h>

#if defined(_WIN32) || defined(SSHD_STREAM_HOST)   // (SSHD_STREAM_HOST: the Android flat flavor, a phone as the compute)
// ================================================================== the compute: tap, encode, send
#include "../../sshd/stream/net_shim.h"
extern void (*g_audio_tap)(const float *stereo, uint32_t frames, uint32_t rate);   // services/audio.c
extern bool (*g_audio_mute_local)(void);

#define FRAME 480   // 10 ms at 48 kHz
static struct {
    XrAudioSend send;
    OpusEncoder *enc;
    _Atomic uint32_t token;
    bool local_audio;
    float acc[FRAME * 2];
    uint32_t nacc;
    uint64_t pos;
    bool pos_set;
    uint32_t seq;
    int kbps;
    _Atomic uint64_t frames, bytes, send_fail;
    uint64_t last_frames, last_bytes;
    bool bad_rate_logged, inited;
} A;

static bool mute_local(void) { return atomic_load(&A.token) != 0 && !A.local_audio; }

static void feed(const float *st, uint32_t frames, uint32_t tok);
// Skyward Sword's mixer runs at 32 kHz (Opus has no 32 kHz mode): a 4-point cubic (Catmull-Rom) resampler to 48 kHz, state carried across blocks.
static struct { float hist[3 * 2]; double p; bool fresh; float buf[(3 + 4096) * 2]; float out[(4096 * 6 + 8) * 2]; } RS;
static void tap(const float *st, uint32_t frames, uint32_t rate) {   // (the audio renderer's thread)
    uint32_t tok = atomic_load(&A.token);
    if (!tok || !A.send) return;
    if (rate == 48000) { feed(st, frames, tok); return; }
    if (rate < 8000 || rate > 96000 || frames > 4096) { if (!A.bad_rate_logged) A.bad_rate_logged = true, LOG("[sshd_stream] audio: unsupported mixer rate %u Hz / block %u: no audio is streamed\n", rate, frames); return; }
    if (!A.bad_rate_logged) A.bad_rate_logged = true, LOG("[sshd_stream] audio: the mixer runs at %u Hz: resampled to 48000 for Opus\n", rate);
    if (RS.fresh) memset(RS.hist, 0, sizeof RS.hist), RS.p = 0, RS.fresh = false;
    memcpy(RS.buf, RS.hist, sizeof RS.hist);
    memcpy(RS.buf + 6, st, (size_t)frames * 2 * sizeof(float));   // x[i] = RS.buf[(i + 3) * 2]
    double step = (double)rate / 48000.0, p = RS.p;
    uint32_t n = 0;
    while ((int64_t)floor(p) <= (int64_t)frames - 3) {
        int i = (int)floor(p);
        float t = (float)(p - i);
        for (int c = 0; c < 2; c++) {
            float y0 = RS.buf[(i + 2) * 2 + c], y1 = RS.buf[(i + 3) * 2 + c], y2 = RS.buf[(i + 4) * 2 + c], y3 = RS.buf[(i + 5) * 2 + c];
            RS.out[n * 2 + c] = y1 + 0.5f * t * (y2 - y0 + t * (2 * y0 - 5 * y1 + 4 * y2 - y3 + t * (3 * (y1 - y2) + y3 - y0)));
        }
        n++, p += step;
    }
    RS.p = p - frames;
    memcpy(RS.hist, RS.buf + (size_t)frames * 2, sizeof RS.hist);   // (the last three input samples)
    feed(RS.out, n, tok);
}
static void feed(const float *st, uint32_t frames, uint32_t tok) {
    if (!A.enc) {
        int err = 0;
        A.enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        if (!A.enc) { LOG("[sshd_stream] audio: opus_encoder_create failed (%d)\n", err); atomic_store(&A.token, 0); return; }
        opus_encoder_ctl(A.enc, OPUS_SET_BITRATE(A.kbps * 1000));
        opus_encoder_ctl(A.enc, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(A.enc, OPUS_SET_VBR_CONSTRAINT(1));
        LOG("[sshd_stream] audio: Opus encoder, 48 kHz stereo, 10 ms frames, %d kbit/s, restricted low delay\n", A.kbps);
    }
    if (!A.pos_set) A.pos_set = true, A.pos = ns_now_us() * 48ull / 1000ull - frames;   // (the host clock at the first sample of this block)
    while (frames) {
        uint32_t take = FRAME - A.nacc < frames ? FRAME - A.nacc : frames;
        memcpy(A.acc + (size_t)A.nacc * 2, st, (size_t)take * 2 * sizeof(float));
        A.nacc += take, st += (size_t)take * 2, frames -= take;
        if (A.nacc < FRAME) break;
        A.nacc = 0;
        uint8_t pkt[1200], buf[STREAM_MAX_PACKET];
        int n = opus_encode_float(A.enc, A.acc, FRAME, pkt, (opus_int32)sizeof pkt);
        if (n <= 0) continue;
        StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_AUDIO, .session = tok, .seq = A.seq++};
        StreamAudio a = {.sample_pos = A.pos, .codec = 1, .channels = 2, .frame_samples = FRAME, .data = pkt, .len = (uint16_t)n};
        A.pos += FRAME;
        int m = stream_pack_audio(buf, sizeof buf, &h, &a);
        if (m > 0 && A.send(buf, m) == 0) atomic_fetch_add(&A.frames, 1), atomic_fetch_add(&A.bytes, (uint64_t)n);
        else atomic_fetch_add(&A.send_fail, 1);
    }
}

void xr_stream_audio_init(XrAudioSend send) {
    A.send = send;
    if (A.inited) return;
    A.inited = true;
    const char *e = getenv("LARECOMP_SSHD_STREAM_AUDIO");
    if (e && !strcmp(e, "0")) { LOG("[sshd_stream] audio: off (LARECOMP_SSHD_STREAM_AUDIO=0)\n"); return; }
    e = getenv("LARECOMP_SSHD_STREAM_AUDIO_KBPS");
    A.kbps = e && atoi(e) > 0 ? atoi(e) : 128;
    if (A.kbps < 16) A.kbps = 16;
    if (A.kbps > 510) A.kbps = 510;
    e = getenv("LARECOMP_SSHD_STREAM_MUTE_LOCAL");
    A.local_audio = e && atoi(e) == 0 && *e;
    g_audio_tap = tap;
    g_audio_mute_local = mute_local;
}
void xr_stream_audio_session(uint32_t token, bool on) {
    if (on) {
        if (!g_audio_tap) return;
        if (A.enc) opus_encoder_ctl(A.enc, OPUS_RESET_STATE);
        A.nacc = 0, A.pos_set = false, RS.fresh = true;
        atomic_store(&A.token, token);
        LOG("[sshd_stream] audio: streaming to the headset%s\n", A.local_audio ? " (the PC's own speaker stays on)" : " (the PC's own speaker is muted while the headset is connected; LARECOMP_SSHD_STREAM_MUTE_LOCAL=0 keeps it)");
    } else if (atomic_exchange(&A.token, 0)) LOG("[sshd_stream] audio: stopped (%llu frames sent)\n", (unsigned long long)atomic_load(&A.frames));
}
void xr_stream_audio_log(double secs) {
    if (!atomic_load(&A.token)) return;
    uint64_t f = atomic_load(&A.frames), b = atomic_load(&A.bytes);
    if (secs < 0.001) secs = 1;
    LOG("[sshd_stream] audio: tx %.0f frames/s, %.0f kbit/s, send failures %llu\n", (double)(f - A.last_frames) / secs, (double)(b - A.last_bytes) * 8.0 / secs / 1000.0, (unsigned long long)atomic_load(&A.send_fail));
    A.last_frames = f, A.last_bytes = b;
}
void xr_stream_audio_rx(const StreamHdr *hd, const uint8_t *pl, size_t n) { (void)hd, (void)pl, (void)n; }
void xr_stream_audio_client_log(double secs) { (void)secs; }
void xr_stream_audio_client_reset(void) {}
#endif   // _WIN32 / SSHD_STREAM_HOST

#if defined(SKY_XR)
// ================================================================== the headset: receive, decode, jitter buffer, play
#include <pthread.h>
#include <SDL3/SDL.h>

#define TARGET_MS 60
#define MAX_MS 120
static struct {
    pthread_mutex_t mu;
    OpusDecoder *dec;
    SDL_AudioStream *st;
    bool have_pos, playing, failed;
    uint64_t next_pos;
    uint64_t rx, lost, late, trimmed, underruns, last_rx;
    float out[5760 * 2];
} R = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int queued_ms(void) { return R.st ? SDL_GetAudioStreamQueued(R.st) / (2 * (int)sizeof(float) * 48) : 0; }
static void push(const float *pcm, int frames) { SDL_PutAudioStreamData(R.st, pcm, frames * 2 * (int)sizeof(float)); }

void xr_stream_audio_rx(const StreamHdr *hd, const uint8_t *pl, size_t n) {   // (the compute client's worker thread)
    (void)hd;
    StreamAudio a;
    if (R.failed || stream_unpack_audio(pl, n, &a) != STREAM_OK || a.codec != 1 || a.channels != 2 || a.frame_samples > 960) return;
    pthread_mutex_lock(&R.mu);
    if (!R.dec) {
        int err = 0;
        R.dec = opus_decoder_create(48000, 2, &err);
        SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, 48000};
        R.st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (!R.dec || !R.st) { LOG("[client] audio: could not start playback (opus %d, SDL: %s)\n", err, SDL_GetError()); R.failed = true; pthread_mutex_unlock(&R.mu); return; }
        LOG("[client] audio: playback opened (SDL default device, F32 stereo 48 kHz), jitter buffer target %d ms\n", TARGET_MS);
    }
    R.rx++;
    int fs = a.frame_samples;
    if (!R.have_pos) R.have_pos = true, R.next_pos = a.sample_pos;
    int64_t gap = (int64_t)(a.sample_pos - R.next_pos);
    if (gap < 0) { R.late++; pthread_mutex_unlock(&R.mu); return; }   // (late or a duplicate)
    if (gap > 0) {
        int miss = (int)(gap / fs);
        R.lost += (uint64_t)miss;
        if (miss > 8) { SDL_ClearAudioStream(R.st); opus_decoder_ctl(R.dec, OPUS_RESET_STATE); R.playing = false; SDL_PauseAudioStreamDevice(R.st); }
        else for (int i = 0; i < miss; i++) { int k = opus_decode_float(R.dec, NULL, 0, R.out, fs, 0); if (k > 0) push(R.out, k); }   // (packet loss concealment)
    }
    if (R.playing && queued_ms() > MAX_MS) {   // (ahead of the target by more than the headroom: drop this frame, the delay stays bounded)
        R.trimmed++;
        R.next_pos = a.sample_pos + (uint64_t)fs;
        (void)!opus_decode_float(R.dec, a.data, a.len, R.out, fs, 0);   // (keep the decoder's state in step)
        pthread_mutex_unlock(&R.mu);
        return;
    }
    int k = opus_decode_float(R.dec, a.data, a.len, R.out, fs, 0);
    if (k > 0) push(R.out, k);
    R.next_pos = a.sample_pos + (uint64_t)fs;
    if (!R.playing && queued_ms() >= TARGET_MS) { R.playing = true; SDL_ResumeAudioStreamDevice(R.st); }
    pthread_mutex_unlock(&R.mu);
}

void xr_stream_audio_client_reset(void) {   // a new session: the sample positions start again
    pthread_mutex_lock(&R.mu);
    R.have_pos = R.playing = false;
    if (R.st) SDL_ClearAudioStream(R.st), SDL_PauseAudioStreamDevice(R.st);
    if (R.dec) opus_decoder_ctl(R.dec, OPUS_RESET_STATE);
    pthread_mutex_unlock(&R.mu);
}
void xr_stream_audio_client_log(double secs) {
    pthread_mutex_lock(&R.mu);
    if (R.playing && R.st && SDL_GetAudioStreamQueued(R.st) == 0) { R.underruns++; R.playing = false; SDL_PauseAudioStreamDevice(R.st); }   // (ran dry: refill to the target before playing again)
    if (R.rx || R.failed) {
        if (secs < 0.001) secs = 1;
        LOG("[client] audio: rx %.0f frames/s, lost %llu, buffer %d ms, underruns %llu (late %llu, trimmed %llu)\n", (double)(R.rx - R.last_rx) / secs, (unsigned long long)R.lost, queued_ms(),
            (unsigned long long)R.underruns, (unsigned long long)R.late, (unsigned long long)R.trimmed);
        R.last_rx = R.rx;
    }
    pthread_mutex_unlock(&R.mu);
}
#if !defined(_WIN32) && !defined(SSHD_STREAM_HOST)
void xr_stream_audio_init(XrAudioSend send) { (void)send; }
void xr_stream_audio_session(uint32_t token, bool on) { (void)token, (void)on; }
void xr_stream_audio_log(double secs) { (void)secs; }
#endif
#endif   // SKY_XR

#else   // no Opus (or another platform): the audio path is off
void xr_stream_audio_init(XrAudioSend send) { (void)send; }
void xr_stream_audio_session(uint32_t token, bool on) { (void)token, (void)on; }
void xr_stream_audio_log(double secs) { (void)secs; }
void xr_stream_audio_rx(const StreamHdr *hd, const uint8_t *pl, size_t n) { (void)hd, (void)pl, (void)n; }
void xr_stream_audio_client_log(double secs) { (void)secs; }
void xr_stream_audio_client_reset(void) {}
#endif
