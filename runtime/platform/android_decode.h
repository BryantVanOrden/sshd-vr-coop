// sshd-quest: copied from the sister Breath of the Wild project (runtime/platform/android_decode.h): the stream client's H.265 decoder.
// The H.265 hardware decoder of the stream, through the NDK AMediaCodec, async mode, low-latency keys, output to an Android Surface (the headset: the surface of
// an OpenXR android-surface swapchain, so the compositor reads the decoded picture with no copy by us; the phone's loopback self-test: an AImageReader's).
// Thread notes: sdec_feed is called from one thread; the callbacks run on the codec's own threads and only
// record times (on_output is the one hook, keep it short).
#pragma once
#ifdef __ANDROID__
#include <stddef.h>
#include <stdint.h>
#include <android/native_window.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct StreamDecoder StreamDecoder;
typedef struct {
    // A decoded picture was released to the surface (rendered != 0) or dropped. frame_id: what sdec_feed was given. queued_ns: when it went into the codec,
    // out_ns: now (CLOCK_MONOTONIC). The surface shows the picture from here on.
    void (*on_output)(void *ctx, uint32_t frame_id, uint64_t queued_ns, uint64_t out_ns, int rendered);
    void (*on_error)(void *ctx, const char *what);
    // Buffer output (surface == NULL): a decoded picture as the codec gives it, valid for the call. color_format: 21 NV12 (semi-planar), 19 I420; stride / slice: row bytes and rows per plane.
    void (*on_buffer)(void *ctx, uint32_t frame_id, const uint8_t *data, size_t size, int w, int h, int stride, int slice, int color_format, uint64_t queued_ns);
    void *ctx;
} StreamDecoderCfg;

// surface: the ANativeWindow decoded frames go to (NULL: ByteBuffer output, the pictures are discarded: a pure decode test).
StreamDecoder *sdec_create(const StreamDecoderCfg *cfg, ANativeWindow *surface, int w, int h, int fps, char *err, size_t errcap);
// One access unit (frame_id travels as the presentation time). 1 queued, 0 no free input buffer (the frame is dropped: count it), -1 the codec is failing.
int sdec_feed(StreamDecoder *d, const uint8_t *data, size_t len, uint32_t frame_id);
void sdec_destroy(StreamDecoder *d);
void sdec_stats(StreamDecoder *d, uint64_t *fed, uint64_t *no_input, uint64_t *out, uint64_t *rendered);
const char *sdec_codec_name(StreamDecoder *d);
// Colour keys put on the decoder format of every decoder made after this (MediaCodec values: standard 1 BT.709, range 1 full / 2 limited, transfer 3 SDR); 0 = not set (the VUI decides).
void sdec_set_color(int standard, int range, int transfer);

// A sink for the self-test: an AImageReader (private format, GPU-sampled usage) whose images are acquired and dropped as they arrive, so the decoder
// renders to a real surface as it would for a compositor. The window belongs to the reader.
typedef struct SdecSink SdecSink;
SdecSink *sdec_sink_create(int w, int h, ANativeWindow **window_out);
uint64_t sdec_sink_images(SdecSink *s);
void sdec_sink_destroy(SdecSink *s);

#ifdef __cplusplus
}
#endif
#endif
