// sshd-quest: copied from the sister Breath of the Wild project (runtime/platform/android_decode.c), compiled only into the Quest flavor (SKY_XR).
// see android_decode.h
#if defined(__ANDROID__) && defined(SKY_XR)
#include "android_decode.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include "android_codec.h"
#include "../rt.h"

#define NFREE 16
#define NREC 128
#define NREL 32

struct StreamDecoder {
    AMediaCodec *codec;
    StreamDecoderCfg cfg;
    ANativeWindow *surface;
    char name[96];
    pthread_mutex_t mu;
    int32_t free_idx[NFREE];
    int n_free;
    // output buffers are released by a thread of ours, never inside the codec's callback: see rel_thread()
    pthread_t rel_th;
    pthread_cond_t rel_cv;
    int32_t rel_idx[NREL];
    uint8_t rel_render[NREL];
    int n_rel, rel_quit, rel_started;
    uint32_t rec_id[NREC];
    uint64_t rec_ns[NREC];
    _Atomic uint64_t fed, no_input, out, rendered;
    _Atomic int dead;
    char fail[96];
    int ow, oh, ostride, oslice, ocf;   // the output format (buffer mode)
};

static void on_input(AMediaCodec *c, void *u, int32_t index) {
    (void)c;
    StreamDecoder *d = (StreamDecoder *)u;
    pthread_mutex_lock(&d->mu);
    if (d->n_free < NFREE) d->free_idx[d->n_free++] = index;
    pthread_mutex_unlock(&d->mu);
}
// The NDK runs these callbacks on the looper thread that also serves the codec's own synchronous calls. AMediaCodec_releaseOutputBuffer from inside
// on_output therefore waits for an answer only its own thread could give (Quest 3S: simpleperf off-CPU stacks showed "NDK MediaCodec_" in
// releaseOutputBuffer under CodecHandler::onMessageReceived for good, the feeding thread behind it in queueInputBuffer, the frame thread behind that).
// So the callback only queues the index, and this thread releases.
static void *rel_thread(void *u) {
    StreamDecoder *d = (StreamDecoder *)u;
    pthread_setname_np(pthread_self(), "sdec-release");
    pthread_mutex_lock(&d->mu);
    for (;;) {
        while (!d->n_rel && !d->rel_quit) pthread_cond_wait(&d->rel_cv, &d->mu);
        if (d->rel_quit) break;
        int32_t idx[NREL]; uint8_t rn[NREL];
        int n = d->n_rel;
        memcpy(idx, d->rel_idx, sizeof idx), memcpy(rn, d->rel_render, sizeof rn);
        d->n_rel = 0;
        pthread_mutex_unlock(&d->mu);
        for (int i = 0; i < n; i++) AMediaCodec_releaseOutputBuffer(d->codec, (size_t)idx[i], rn[i] != 0);
        pthread_mutex_lock(&d->mu);
    }
    pthread_mutex_unlock(&d->mu);
    return NULL;
}
static void on_output(AMediaCodec *c, void *u, int32_t index, AMediaCodecBufferInfo *info) {
    StreamDecoder *d = (StreamDecoder *)u;
    uint64_t now = codec_now_ns();
    uint32_t id = (uint32_t)info->presentationTimeUs;
    int render = d->surface != NULL && info->size > 0 && !(info->flags & 2 /* BUFFER_FLAG_CODEC_CONFIG */);
    uint64_t q = 0;
    pthread_mutex_lock(&d->mu);
    if (d->rec_id[id % NREC] == id) q = d->rec_ns[id % NREC];
    pthread_mutex_unlock(&d->mu);
    if (!d->surface && d->cfg.on_buffer && info->size > 0 && !(info->flags & 2)) {
        size_t cap = 0;
        uint8_t *buf = AMediaCodec_getOutputBuffer(c, (size_t)index, &cap);
        if (buf) d->cfg.on_buffer(d->cfg.ctx, id, buf + info->offset, (size_t)info->size, d->ow, d->oh, d->ostride, d->oslice, d->ocf, q);
        render = 1;
    }
    // (buffer mode: released without render: there is no Surface)
    pthread_mutex_lock(&d->mu);
    if (d->n_rel < NREL) d->rel_idx[d->n_rel] = index, d->rel_render[d->n_rel] = (uint8_t)(d->surface != NULL && render), d->n_rel++;
    else { static int said; if (!said++) LOG("[decode] release queue full: an output buffer stays with us\n"); }
    pthread_cond_signal(&d->rel_cv);
    pthread_mutex_unlock(&d->mu);
    atomic_fetch_add(&d->out, 1);
    if (render) atomic_fetch_add(&d->rendered, 1);
    if (d->cfg.on_output && info->size > 0) d->cfg.on_output(d->cfg.ctx, id, q, now, render);
}
static void on_format(AMediaCodec *c, void *u, AMediaFormat *f) {
    (void)c;
    StreamDecoder *d = (StreamDecoder *)u;
    int32_t w = 0, h = 0, cf = 0;
    AMediaFormat_getInt32(f, "width", &w), AMediaFormat_getInt32(f, "height", &h), AMediaFormat_getInt32(f, "color-format", &cf);
    int32_t st = 0, sl = 0;
    AMediaFormat_getInt32(f, "stride", &st), AMediaFormat_getInt32(f, "slice-height", &sl);
    // the codec's output is padded to its alignment (2760 rows come as 2768, the HEVC decoder crops at the bottom): the picture is the crop rectangle (the depth frames, 4128x2760, were refused as "not the swapchain's size", shown 0 fps)
    int32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (AMediaFormat_getInt32(f, "crop-left", &cl) && AMediaFormat_getInt32(f, "crop-right", &cr) && AMediaFormat_getInt32(f, "crop-top", &ct) && AMediaFormat_getInt32(f, "crop-bottom", &cb) && cr >= cl && cb >= ct) {
        if (cr - cl + 1 > 0 && cr - cl + 1 <= w && cl == 0) w = cr - cl + 1;
        if (cb - ct + 1 > 0 && cb - ct + 1 <= h && ct == 0) h = cb - ct + 1;
    }
    d->ow = w, d->oh = h, d->ostride = st > 0 ? st : w, d->oslice = sl > 0 ? sl : h, d->ocf = cf;
    LOG("[decode] %s output format: %dx%d color-format %d (%s)\n", d->name, w, h, cf, AMediaFormat_toString(f));
}
static void on_error(AMediaCodec *c, void *u, media_status_t err, int32_t action, const char *detail) {
    (void)c;
    StreamDecoder *d = (StreamDecoder *)u;
    char t[160];
    snprintf(t, sizeof t, "decoder error %d (action %d): %s", (int)err, (int)action, detail ? detail : "");
    LOG("[decode] %s\n", t);
    atomic_store(&d->dead, 1);
    snprintf(d->fail, sizeof d->fail, "%s", t);
    if (d->cfg.on_error) d->cfg.on_error(d->cfg.ctx, t);
}

static int g_col_std, g_col_range, g_col_xfer;   // sdec_set_color: 0 = leave to the bitstream's VUI
void sdec_set_color(int standard, int range, int transfer) { g_col_std = standard, g_col_range = range, g_col_xfer = transfer; }

StreamDecoder *sdec_create(const StreamDecoderCfg *cfg, ANativeWindow *surface, int w, int h, int fps, char *err, size_t errcap) {
    StreamDecoder *d = (StreamDecoder *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->cfg = *cfg;
    d->surface = surface;
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->rel_cv, NULL);
    codec_pick("video/hevc", 0, w, h, fps, d->name, sizeof d->name, NULL, 0);
    d->codec = codec_create("video/hevc", 0, d->name);
    if (!d->codec) { snprintf(err, errcap, "no H.265 decoder"); free(d); return NULL; }
    AMediaCodecOnAsyncNotifyCallback cb = {on_input, on_output, on_format, on_error};
    media_status_t st = AMediaCodec_setAsyncNotifyCallback(d->codec, cb, d);
    if (st != AMEDIA_OK) { snprintf(err, errcap, "setAsyncNotifyCallback: %d", (int)st); AMediaCodec_delete(d->codec); free(d); return NULL; }
    // progressively fewer keys: the first set is everything wanted, the last is the bare minimum
    for (int level = 0; level < 3; level++) {
        AMediaFormat *f = AMediaFormat_new();
        AMediaFormat_setString(f, "mime", "video/hevc");
        AMediaFormat_setInt32(f, "width", w);
        AMediaFormat_setInt32(f, "height", h);
        if (level < 2) {
            AMediaFormat_setInt32(f, "low-latency", 1);          // KEY_LOW_LATENCY (API 30): no output buffering
            AMediaFormat_setInt32(f, "priority", 0);             // real time
            AMediaFormat_setInt32(f, "operating-rate", fps > 0 ? fps * 2 : 120);
            AMediaFormat_setInt32(f, "max-input-size", 1 << 21);
        }
        if (level < 1) AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);
        if (level < 2 && g_col_std) AMediaFormat_setInt32(f, "color-standard", g_col_std);   // 1 BT.709
        if (level < 2 && g_col_range) AMediaFormat_setInt32(f, "color-range", g_col_range);  // 1 full, 2 limited
        if (level < 2 && g_col_xfer) AMediaFormat_setInt32(f, "color-transfer", g_col_xfer); // 3 SDR video
        st = AMediaCodec_configure(d->codec, f, surface, NULL, 0);
        LOG("[decode] %s configure level %d (%dx%d, %s): %d\n", d->name[0] ? d->name : "default", level, w, h, surface ? "surface" : "buffers", (int)st);
        AMediaFormat_delete(f);
        if (st == AMEDIA_OK) break;
        // a failed configure leaves the codec in an error state: make a new one for the next try
        AMediaCodec_delete(d->codec);
        d->codec = codec_create("video/hevc", 0, d->name);
        if (!d->codec) break;
        AMediaCodec_setAsyncNotifyCallback(d->codec, cb, d);
    }
    if (!d->codec || st != AMEDIA_OK) { snprintf(err, errcap, "configure failed (%d)", (int)st); if (d->codec) AMediaCodec_delete(d->codec); free(d); return NULL; }
    st = AMediaCodec_start(d->codec);
    if (st != AMEDIA_OK) { snprintf(err, errcap, "start failed (%d)", (int)st); AMediaCodec_delete(d->codec); free(d); return NULL; }
    d->rel_started = pthread_create(&d->rel_th, NULL, rel_thread, d) == 0;
    LOG("[decode] started: %s %dx%d, async, low-latency keys, output %s\n", d->name[0] ? d->name : "(default decoder)", w, h, surface ? "to a surface" : "to buffers (discarded)");
    return d;
}

int sdec_feed(StreamDecoder *d, const uint8_t *data, size_t len, uint32_t frame_id) {
    if (atomic_load(&d->dead)) return -1;
    int32_t idx = -1;
    pthread_mutex_lock(&d->mu);
    if (d->n_free > 0) idx = d->free_idx[--d->n_free];
    pthread_mutex_unlock(&d->mu);
    if (idx < 0) { atomic_fetch_add(&d->no_input, 1); return 0; }
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(d->codec, (size_t)idx, &cap);
    if (!buf || len > cap) {
        LOG("[decode] input buffer %zu bytes for a %zu byte frame: dropped\n", cap, len);
        AMediaCodec_queueInputBuffer(d->codec, (size_t)idx, 0, 0, 0, 0);   // (hand the empty buffer back)
        return 0;
    }
    memcpy(buf, data, len);
    uint64_t now = codec_now_ns();
    pthread_mutex_lock(&d->mu);
    d->rec_id[frame_id % NREC] = frame_id;
    d->rec_ns[frame_id % NREC] = now;
    pthread_mutex_unlock(&d->mu);
    media_status_t st = AMediaCodec_queueInputBuffer(d->codec, (size_t)idx, 0, len, frame_id, 0);
    if (st != AMEDIA_OK) { LOG("[decode] queueInputBuffer: %d\n", (int)st); return -1; }
    atomic_fetch_add(&d->fed, 1);
    return 1;
}

void sdec_destroy(StreamDecoder *d) {
    if (!d) return;
    if (d->rel_started) {   // (first: a release in flight must not meet a stopped codec's teardown)
        pthread_mutex_lock(&d->mu);
        d->rel_quit = 1;
        pthread_cond_signal(&d->rel_cv);
        pthread_mutex_unlock(&d->mu);
        pthread_join(d->rel_th, NULL);
    }
    AMediaCodec_stop(d->codec);
    AMediaCodec_delete(d->codec);
    pthread_mutex_destroy(&d->mu);
    free(d);
}
void sdec_stats(StreamDecoder *d, uint64_t *fed, uint64_t *no_input, uint64_t *out, uint64_t *rendered) {
    if (fed) *fed = atomic_load(&d->fed);
    if (no_input) *no_input = atomic_load(&d->no_input);
    if (out) *out = atomic_load(&d->out);
    if (rendered) *rendered = atomic_load(&d->rendered);
}
const char *sdec_codec_name(StreamDecoder *d) { return d->name; }

// ---- the self-test's sink
struct SdecSink {
    AImageReader *reader;
    _Atomic uint64_t images;
};
static void sink_image(void *ctx, AImageReader *r) {
    SdecSink *s = (SdecSink *)ctx;
    AImage *img = NULL;
    if (AImageReader_acquireLatestImage(r, &img) == AMEDIA_OK && img) {
        atomic_fetch_add(&s->images, 1);
        AImage_delete(img);
    }
}
SdecSink *sdec_sink_create(int w, int h, ANativeWindow **window_out) {
    SdecSink *s = (SdecSink *)calloc(1, sizeof *s);
    if (!s) return NULL;
    if (AImageReader_new(w, h, AIMAGE_FORMAT_YUV_420_888, 4, &s->reader) != AMEDIA_OK || !s->reader) { free(s); return NULL; }
    AImageReader_ImageListener l = {s, sink_image};
    AImageReader_setImageListener(s->reader, &l);
    if (AImageReader_getWindow(s->reader, window_out) != AMEDIA_OK) { AImageReader_delete(s->reader); free(s); return NULL; }
    return s;
}
uint64_t sdec_sink_images(SdecSink *s) { return atomic_load(&s->images); }
void sdec_sink_destroy(SdecSink *s) {
    if (!s) return;
    AImageReader_delete(s->reader);
    free(s);
}
#endif
