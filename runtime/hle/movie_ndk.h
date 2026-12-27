#pragma once
// Android: the part of FFmpeg's API that movie.c uses, on the NDK's own AMediaExtractor / AMediaCodec, so movie.c's
// logic (the game's extractor / decoder objects, queues, events, the skip button) is the same code as on the PC.
// Hardware decoder first, Android's software decoder when that will not start. Every wait is bounded; a decoder that
// stops answering ends the movie (the extractor reports end of stream), and a movie no decoder can open reports no
// tracks, which is what the game saw before there was a player.
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaDataSource.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#include "movie_yuv.h"

#ifndef MNDK_LOG
#define MNDK_LOG(...) LOG(__VA_ARGS__)
#endif

enum AVMediaType { AVMEDIA_TYPE_UNKNOWN = -1, AVMEDIA_TYPE_VIDEO, AVMEDIA_TYPE_AUDIO };
enum AVCodecID { AV_CODEC_ID_NONE, AV_CODEC_ID_VP8, AV_CODEC_ID_VP9, AV_CODEC_ID_H264, AV_CODEC_ID_VORBIS, AV_CODEC_ID_OPUS, AV_CODEC_ID_AAC };
enum AVSampleFormat { AV_SAMPLE_FMT_U8, AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_DBL };
static inline int av_sample_fmt_is_planar(int f) { (void)f; return 0; }
static inline enum AVSampleFormat av_get_packed_sample_fmt(int f) { return (enum AVSampleFormat)f; }
#define AV_PIX_FMT_NV12 0
#define AV_PIX_FMT_RGBA 1
#define SWS_BILINEAR 0
#define AV_NOPTS_VALUE INT64_MIN
#define AVERROR_EOF (-1)
#define AVSEEK_SIZE 0x10000
#define AVSEEK_FORCE 0x20000
#define AVSEEK_FLAG_BACKWARD 1

typedef struct { int num, den; } AVRational;
static inline double av_q2d(AVRational q) { return q.den ? (double)q.num / q.den : 0.0; }
static inline int64_t av_rescale_q(int64_t v, AVRational a, AVRational b) { return (int64_t)((double)v * a.num / a.den * b.den / b.num); }
static inline int64_t av_gettime_relative(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
static inline void *av_malloc(size_t n) { return malloc(n); }
static inline void av_freep(void *p) { void **pp = p; free(*pp); *pp = NULL; }

typedef struct {
    enum AVMediaType codec_type;
    enum AVCodecID codec_id;
    int width, height, sample_rate;
    struct { int nb_channels; } ch_layout;
    AMediaFormat *fmt;  // the extractor's track format (carries the codec set-up data)
} AVCodecParameters;
typedef struct { AVCodecParameters *codecpar; AVRational avg_frame_rate, time_base; } AVStream;

typedef struct AVIOContext {
    uint8_t *buffer;
    void *opaque;
    int (*rdfn)(void *, uint8_t *, int);  // (not "read" / "seek": linux_compat.h has macros of those names)
    int64_t (*skfn)(void *, int64_t, int);
} AVIOContext;
static inline AVIOContext *avio_alloc_context(uint8_t *buf, int n, int write, void *opaque, int (*rd)(void *, uint8_t *, int),
                                              void *wr, int64_t (*sk)(void *, int64_t, int)) {
    (void)n; (void)write; (void)wr;
    AVIOContext *a = calloc(1, sizeof *a);
    a->buffer = buf, a->opaque = opaque, a->rdfn = rd, a->skfn = sk;
    return a;
}
static inline void avio_context_free(AVIOContext **a) { free(*a); *a = NULL; }

#define MNDK_STREAMS 8
typedef struct {
    AVIOContext *pb;
    unsigned nb_streams;
    AVStream *streams[MNDK_STREAMS];
    int64_t duration;  // microseconds
    AMediaExtractor *ex;
    AMediaDataSource *src;
    int fd;
    AVStream st[MNDK_STREAMS];
    AVCodecParameters par[MNDK_STREAMS];
} AVFormatContext;

typedef struct { uint8_t *data; int size; int64_t pts, dts; int stream_index; uint8_t *own; } AVPacket;

typedef struct {
    uint8_t *data[3];
    int linesize[3];
    int width, height, format, nb_samples;
    struct { int nb_channels; } ch_layout;
    uint8_t **extended_data;
    int64_t pts;
    uint8_t *mem;
    size_t cap;
} AVFrame;

static _Atomic int mndk_dead;  // a decoder stopped answering: the extractor ends the movie (cleared at the next open)

static AVFormatContext *avformat_alloc_context(void) {
    AVFormatContext *f = calloc(1, sizeof *f);
    f->fd = -1;
    return f;
}
static void avformat_close_input(AVFormatContext **pf) {
    AVFormatContext *f = *pf;
    if (!f) return;
    if (f->ex) AMediaExtractor_delete(f->ex);
    if (f->src) AMediaDataSource_delete(f->src);
    for (unsigned i = 0; i < MNDK_STREAMS; i++) if (f->par[i].fmt) AMediaFormat_delete(f->par[i].fmt);
    if (f->fd >= 0) close(f->fd);
    free(f);
    *pf = NULL;
}

// (the romfs.bin case: the extractor pulls the movie through movie.c's read / seek callbacks)
static ssize_t mndk_read_at(void *u, off64_t off, void *buf, size_t size) {
    AVIOContext *a = u;
    if (a->skfn(a->opaque, off, SEEK_SET) != off) return -1;
    size_t got = 0;
    while (got < size) {
        int n = a->rdfn(a->opaque, (uint8_t *)buf + got, size - got > (1 << 20) ? (1 << 20) : (int)(size - got));
        if (n <= 0) break;
        got += n;
    }
    return got ? (ssize_t)got : -1;
}
static ssize_t mndk_size(void *u) { AVIOContext *a = u; return (ssize_t)a->skfn(a->opaque, 0, AVSEEK_SIZE); }
static void mndk_src_close(void *u) { (void)u; }

static int avformat_open_input(AVFormatContext **pf, const char *path, void *fmt, void *opts) {
    (void)fmt; (void)opts;
    AVFormatContext *f = *pf ? *pf : avformat_alloc_context();
    media_status_t st = AMEDIA_ERROR_UNKNOWN;
    f->ex = AMediaExtractor_new();
    if (path) {
        struct stat sb;
        f->fd = open(path, O_RDONLY);
        if (f->fd >= 0 && !fstat(f->fd, &sb)) st = AMediaExtractor_setDataSourceFd(f->ex, f->fd, 0, sb.st_size);
    } else if (f->pb) {
        f->src = AMediaDataSource_new();
        AMediaDataSource_setUserdata(f->src, f->pb);
        AMediaDataSource_setReadAt(f->src, mndk_read_at);
        AMediaDataSource_setGetSize(f->src, mndk_size);
        AMediaDataSource_setClose(f->src, mndk_src_close);
        st = AMediaExtractor_setDataSourceCustom(f->ex, f->src);
    }
    if (st != AMEDIA_OK) {
        avformat_close_input(&f);
        *pf = NULL;
        return -1;
    }
    *pf = f;
    return 0;
}

// ------------------------------------------------------------------ decoder
typedef struct { const char *name; enum AVCodecID id; const char *mime, *sw; } AVCodec;
static const AVCodec mndk_codecs[] = {
    {"vp8", AV_CODEC_ID_VP8, "video/x-vnd.on2.vp8", "c2.android.vp8.decoder"},
    {"vp9", AV_CODEC_ID_VP9, "video/x-vnd.on2.vp9", "c2.android.vp9.decoder"},
    {"h264", AV_CODEC_ID_H264, "video/avc", "c2.android.avc.decoder"},
    {"vorbis", AV_CODEC_ID_VORBIS, "audio/vorbis", "c2.android.vorbis.decoder"},
    {"opus", AV_CODEC_ID_OPUS, "audio/opus", "c2.android.opus.decoder"},
    {"aac", AV_CODEC_ID_AAC, "audio/mp4a-latm", "c2.android.aac.decoder"},
};
static const AVCodec *avcodec_find_decoder(enum AVCodecID id) {
    for (unsigned i = 0; i < sizeof mndk_codecs / sizeof *mndk_codecs; i++) if (mndk_codecs[i].id == id) return &mndk_codecs[i];
    return NULL;
}

#define MNDK_QUEUE 24
typedef struct {
    const AVCodec *codec;
    AMediaCodec *mc;
    AVCodecParameters par;
    int thread_count;
    enum AVCodecID codec_id;
    bool video, flushing, done;
    int w, h, stride, slice, color, left, top, channels;  // the output format
    AVFrame *q[MNDK_QUEUE];  // decoded, not yet received
    int nq;
    int64_t sent_since_output, last_output_us;
    int n_pic;
} AVCodecContext;

static AMediaCodec *mndk_start(const AVCodec *c, AMediaFormat *fmt, bool sw) {
    AMediaCodec *mc = sw ? AMediaCodec_createCodecByName(c->sw) : AMediaCodec_createDecoderByType(c->mime);
    if (!mc) return NULL;
    if (AMediaCodec_configure(mc, fmt, NULL, NULL, 0) == AMEDIA_OK && AMediaCodec_start(mc) == AMEDIA_OK) return mc;
    AMediaCodec_delete(mc);
    return NULL;
}
// LARECOMP_MOVIE_FAIL (tests): 1 = no decoder starts, 2 = the picture decoder gives up after 100 pictures, 3 = it starts for the probe but not for the film
static int mndk_fail_test(void) { const char *e = getenv("LARECOMP_MOVIE_FAIL"); return e ? atoi(e) : 0; }
static AMediaCodec *mndk_open(const AVCodec *c, AMediaFormat *fmt) {
    AMediaCodec *mc = getenv("LARECOMP_MOVIE_SW") || mndk_fail_test() == 1 ? NULL : mndk_start(c, fmt, false);
    if (!mc && mndk_fail_test() != 1) mc = mndk_start(c, fmt, true);
    if (mc) {
        char *name = NULL;
        if (AMediaCodec_getName(mc, &name) == AMEDIA_OK && name) {
            MNDK_LOG("[movie] %s: decoder %s\n", c->name, name);
            AMediaCodec_releaseName(mc, name);
        }
    } else MNDK_LOG("[movie] %s: no decoder starts\n", c->name);
    return mc;
}

// Reads the tracks. A track no decoder starts for leaves the movie with none (the game then goes on without it).
static int avformat_find_stream_info(AVFormatContext *f, void *opts) {
    (void)opts;
    atomic_store(&mndk_dead, 0);
    int n = (int)AMediaExtractor_getTrackCount(f->ex);
    if (n > MNDK_STREAMS) n = MNDK_STREAMS;
    bool usable = n > 0;
    for (int i = 0; i < n; i++) {
        AVCodecParameters *p = &f->par[i];
        AVStream *s = &f->st[i];
        p->fmt = AMediaExtractor_getTrackFormat(f->ex, i);
        const char *mime = "";
        AMediaFormat_getString(p->fmt, AMEDIAFORMAT_KEY_MIME, &mime);
        p->codec_type = !strncmp(mime, "video/", 6) ? AVMEDIA_TYPE_VIDEO : !strncmp(mime, "audio/", 6) ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_UNKNOWN;
        const AVCodec *codec = NULL;
        for (unsigned k = 0; k < sizeof mndk_codecs / sizeof *mndk_codecs; k++) if (!strcmp(mndk_codecs[k].mime, mime)) codec = &mndk_codecs[k];
        p->codec_id = codec ? codec->id : AV_CODEC_ID_NONE;
        AMediaFormat_getInt32(p->fmt, AMEDIAFORMAT_KEY_WIDTH, &p->width);
        AMediaFormat_getInt32(p->fmt, AMEDIAFORMAT_KEY_HEIGHT, &p->height);
        AMediaFormat_getInt32(p->fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE, &p->sample_rate);
        AMediaFormat_getInt32(p->fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &p->ch_layout.nb_channels);
        int64_t dur = 0;
        if (AMediaFormat_getInt64(p->fmt, AMEDIAFORMAT_KEY_DURATION, &dur) && dur > f->duration) f->duration = dur;
        int32_t fps = 0;
        AMediaFormat_getInt32(p->fmt, AMEDIAFORMAT_KEY_FRAME_RATE, &fps);
        s->codecpar = p, s->time_base = (AVRational){1, 1000000}, s->avg_frame_rate = (AVRational){fps, 1};
        f->streams[i] = s;
        if (p->codec_type != AVMEDIA_TYPE_UNKNOWN) {
            AMediaCodec *mc = codec ? mndk_open(codec, p->fmt) : NULL;
            if (mc) AMediaCodec_stop(mc), AMediaCodec_delete(mc);
            else usable = false;
            AMediaExtractor_selectTrack(f->ex, i);
        }
    }
    // the container may not say the picture rate: the first video samples' times do
    for (int i = 0; i < n; i++) {
        if (f->st[i].codecpar->codec_type != AVMEDIA_TYPE_VIDEO || f->st[i].avg_frame_rate.num > 0) continue;
        int64_t first = -1, last = 0;
        int got = 0;
        for (int k = 0; k < 400 && got < 61; k++) {
            if (AMediaExtractor_getSampleTrackIndex(f->ex) == i) {
                last = AMediaExtractor_getSampleTime(f->ex);
                if (first < 0) first = last;
                got++;
            }
            if (!AMediaExtractor_advance(f->ex)) break;
        }
        if (got > 1 && last > first) f->st[i].avg_frame_rate = (AVRational){(int)((got - 1) * 1000000000LL / (last - first)), 1000};
        AMediaExtractor_seekTo(f->ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
    }
    f->nb_streams = usable ? n : 0;
    return 0;
}

static AVPacket *av_packet_alloc(void) { return calloc(1, sizeof(AVPacket)); }
static void av_packet_unref(AVPacket *p) { free(p->own); p->own = NULL; p->data = NULL; p->size = 0; }
static void av_packet_free(AVPacket **p) { if (*p) av_packet_unref(*p), free(*p); *p = NULL; }

static int av_read_frame(AVFormatContext *f, AVPacket *p) {
    if (atomic_load(&mndk_dead)) return AVERROR_EOF;
    int track = AMediaExtractor_getSampleTrackIndex(f->ex);
    ssize_t size = AMediaExtractor_getSampleSize(f->ex);
    if (track < 0 || size < 0) return AVERROR_EOF;
    av_packet_unref(p);
    p->own = p->data = malloc(size ? size : 1);
    ssize_t n = AMediaExtractor_readSampleData(f->ex, p->data, size);
    if (n < 0) return AVERROR_EOF;
    p->size = (int)n;
    p->pts = p->dts = AMediaExtractor_getSampleTime(f->ex);
    p->stream_index = track;
    AMediaExtractor_advance(f->ex);
    return 0;
}
static int av_seek_frame(AVFormatContext *f, int stream, int64_t us, int flags) {
    (void)stream; (void)flags;
    return AMediaExtractor_seekTo(f->ex, us, AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC) == AMEDIA_OK ? 0 : -1;
}

static AVFrame *av_frame_alloc(void) { AVFrame *f = calloc(1, sizeof *f); f->extended_data = f->data; return f; }
static void av_frame_free(AVFrame **f) { if (*f) free((*f)->mem), free(*f); *f = NULL; }
static uint8_t *mndk_room(AVFrame *f, size_t n) {
    if (f->cap < n) free(f->mem), f->mem = malloc(n), f->cap = n;
    return f->mem;
}
static void mndk_move(AVFrame *to, AVFrame *from) {  // swaps the buffers, takes the picture
    uint8_t *mem = to->mem;
    size_t cap = to->cap;
    *to = *from;
    to->extended_data = to->data;
    from->mem = mem, from->cap = cap;
}
static AVFrame *av_frame_clone(const AVFrame *f) {
    AVFrame *c = av_frame_alloc();
    size_t n = f->width ? (size_t)f->width * f->height * 3 / 2 : (size_t)f->nb_samples * f->ch_layout.nb_channels * 2;
    *c = *f;
    c->extended_data = c->data;
    c->mem = malloc(n ? n : 1), c->cap = n;
    memcpy(c->mem, f->mem, n);
    for (int i = 0; i < 3; i++) if (f->data[i]) c->data[i] = c->mem + (f->data[i] - f->mem);
    return c;
}

static AVCodecContext *avcodec_alloc_context3(const AVCodec *c) {
    AVCodecContext *x = calloc(1, sizeof *x);
    x->codec = c;
    if (c) x->codec_id = c->id;
    return x;
}
static int avcodec_parameters_to_context(AVCodecContext *x, const AVCodecParameters *p) { x->par = *p; return 0; }
static int avcodec_open2(AVCodecContext *x, const AVCodec *c, void *opts) {
    (void)opts;
    x->video = x->par.codec_type == AVMEDIA_TYPE_VIDEO;
    x->w = x->stride = x->par.width, x->h = x->slice = x->par.height;
    x->channels = x->par.ch_layout.nb_channels;
    x->color = 21;
    x->mc = c && !(mndk_fail_test() == 3 && x->video) ? mndk_open(c, x->par.fmt) : NULL;
    // (never an error here: movie.c would leave its decoder half set up. Without a decoder the movie just ends.)
    if (!x->mc) atomic_store(&mndk_dead, 1);
    return 0;
}
static void avcodec_free_context(AVCodecContext **px) {
    AVCodecContext *x = *px;
    if (!x) return;
    if (x->mc) AMediaCodec_stop(x->mc), AMediaCodec_delete(x->mc);
    for (int i = 0; i < x->nq; i++) av_frame_free(&x->q[i]);
    free(x);
    *px = NULL;
}

static void mndk_fail(AVCodecContext *x, const char *why) {
    MNDK_LOG("[movie] %s: %s; the movie ends here\n", x->codec->name, why);
    atomic_store(&mndk_dead, 1);
}

// Takes one output from the decoder into the queue, waiting at most wait_us. false: nothing more for now.
static bool mndk_drain(AVCodecContext *x, int64_t wait_us) {
    if (!x->mc || x->done || x->nq == MNDK_QUEUE) return false;
    AMediaCodecBufferInfo info;
    ssize_t i = AMediaCodec_dequeueOutputBuffer(x->mc, &info, wait_us);
    if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        AMediaFormat *f = AMediaCodec_getOutputFormat(x->mc);
        int32_t v, l, t, r, b;
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &x->channels);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &x->color);
        if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &v) && v > 0) x->stride = v;
        if (AMediaFormat_getInt32(f, "slice-height", &v) && v > 0) x->slice = v;
        if (AMediaFormat_getRect(f, "crop", &l, &t, &r, &b)) x->left = l & ~1, x->top = t & ~1;
        MNDK_LOG("[movie] %s output: color %d, stride %d, slice %d, crop %d,%d\n", x->codec->name, x->color, x->stride, x->slice, x->left, x->top);
        AMediaFormat_delete(f);
        return true;
    }
    if (i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) return true;
    if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return false;
    if (i < 0) { mndk_fail(x, "output error"); return false; }
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getOutputBuffer(x->mc, i, &cap);
    if (buf && info.size > 0) {
        AVFrame *f = av_frame_alloc();
        f->pts = info.presentationTimeUs;
        if (x->video) {
            int w = x->w, h = x->h;
            uint8_t *m = mndk_room(f, (size_t)w * h * 3 / 2);
            size_t need = (size_t)x->stride * x->slice + (size_t)x->stride * (x->top + h) / 2;
            if ((size_t)info.offset + need <= cap) {
                f->data[0] = m, f->data[1] = m + (size_t)w * h, f->data[2] = f->data[1] + (size_t)w / 2 * (h / 2);
                f->linesize[0] = w, f->linesize[1] = f->linesize[2] = w / 2;
                f->width = w, f->height = h;
                movie_to_i420(buf + info.offset, x->color != 19, x->stride, x->slice, x->left, x->top, w, h, f->data[0], f->data[1], f->data[2]);
            } else mndk_fail(x, "output buffer smaller than its format says");
        } else {
            f->data[0] = mndk_room(f, info.size);
            memcpy(f->data[0], buf + info.offset, info.size);
            f->format = AV_SAMPLE_FMT_S16;
            f->ch_layout.nb_channels = x->channels;
            f->nb_samples = x->channels > 0 ? info.size / (2 * x->channels) : 0;
        }
        if (f->width && mndk_fail_test() == 2 && ++x->n_pic == 100) mndk_fail(x, "test failure");
        if (f->width || f->nb_samples) x->q[x->nq++] = f;
        else av_frame_free(&f);
        x->sent_since_output = 0;
        x->last_output_us = av_gettime_relative();
    }
    AMediaCodec_releaseOutputBuffer(x->mc, i, false);
    if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) x->done = true;
    return true;
}

static int avcodec_send_packet(AVCodecContext *x, const AVPacket *p) {
    if (!x || !x->mc || atomic_load(&mndk_dead)) return -1;
    int64_t until = av_gettime_relative() + 500000;
    ssize_t i;
    while ((i = AMediaCodec_dequeueInputBuffer(x->mc, 2000)) < 0) {
        mndk_drain(x, 0);
        if (av_gettime_relative() > until) { mndk_fail(x, "takes no input for half a second"); return -1; }
    }
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(x->mc, i, &cap);
    size_t n = p && buf ? (size_t)p->size : 0;
    if (n > cap) n = cap;
    if (n) memcpy(buf, p->data, n);
    AMediaCodec_queueInputBuffer(x->mc, i, 0, n, p ? p->pts : 0, p ? 0 : AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    if (!p) x->flushing = true;
    else if (!x->last_output_us) x->last_output_us = av_gettime_relative();
    if (p && ++x->sent_since_output > 90 && av_gettime_relative() - x->last_output_us > 4000000) mndk_fail(x, "no output for four seconds");
    return 0;
}
static int avcodec_receive_frame(AVCodecContext *x, AVFrame *out) {
    if (!x || !x->mc) return -1;
    if (x->flushing) {  // the end: everything the decoder still holds, for at most a second
        int64_t until = av_gettime_relative() + 1000000;
        while (!x->nq && !x->done && av_gettime_relative() < until && !atomic_load(&mndk_dead)) mndk_drain(x, 10000);
    } else {
        while (mndk_drain(x, x->nq || !x->video ? 0 : 3000) && !x->nq) {}
    }
    if (!x->nq) return -1;
    mndk_move(out, x->q[0]);
    av_frame_free(&x->q[0]);
    memmove(x->q, x->q + 1, --x->nq * sizeof *x->q);
    return 0;
}

struct SwsContext { int w, h; };
static struct SwsContext *sws_getContext(int w, int h, int a, int b, int c, int d, int e, void *f, void *g, void *k) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)k;
    struct SwsContext *s = malloc(sizeof *s);
    s->w = w, s->h = h;
    return s;
}
static void sws_freeContext(struct SwsContext *s) { free(s); }
static int sws_scale(struct SwsContext *s, const uint8_t *const *src, const int *ss, int y, int h, uint8_t *const *dst, const int *ds) {
    (void)y; (void)h;
    movie_nv12_to_rgba(src[0], ss[0], src[1], ss[1], s->w, s->h, dst[0], ds[0]);
    return s->h;
}
