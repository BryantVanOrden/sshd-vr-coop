/* stream_rx.h - the receiving half of the video stream: video datagrams -> frames, with the loss and lateness the headset's log reports.
 * Portable C, no I/O: the caller feeds the datagrams (the compute client's rx tap on the headset, a UDP socket in the phone's loopback self-test) and gets
 * complete access units through a callback. Loss policy (from the sister Breath of the Wild project's streaming design): never wait for a missing chunk; a frame that cannot
 * complete is dropped and the decoder is not fed again until the next keyframe (a keyframe request goes out through on_need_key, at most one per 400 ms),
 * so a lost packet is a short freeze, not a smear. Feed from one thread. */
#ifndef STREAM_RX_H
#define STREAM_RX_H

#include "stream_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* a complete access unit; data is valid for the call. skipped_for_key: 0 normal. Not called for a delta frame while the decoder waits for a keyframe. */
    void (*on_frame)(void *ctx, uint32_t frame_id, int key, const StreamVideoMeta *meta, const uint8_t *data, size_t len, uint64_t done_ns);
    void (*on_need_key)(void *ctx, const char *why);
    void *ctx;
    size_t max_frame;          /* bytes; 0 = 4 MB */
    int fps_hint;              /* the stream's frame rate, to judge "late" (0 = 36) */
} StreamRxCfg;

typedef struct {
    uint64_t packets, bytes;       /* video datagrams accepted, their size */
    uint64_t frames;               /* complete frames (delivered or skipped) */
    uint64_t delivered;            /* handed to on_frame */
    uint64_t keys;                 /* keyframes complete */
    uint64_t lost;                 /* frames that never completed (a gap in the frame ids, or a frame displaced by a newer one) */
    uint64_t late;                 /* complete frames that arrived more than 1.5 frame intervals after the one before */
    uint64_t skipped;              /* complete delta frames not delivered because the decoder waits for a keyframe */
    uint64_t bad;                  /* malformed datagrams */
    uint64_t key_requests;
    uint32_t last_frame_id;
} StreamRxStats;

typedef struct StreamRx StreamRx;
StreamRx *stream_rx_new(const StreamRxCfg *cfg);
void stream_rx_free(StreamRx *r);
/* One VIDEO datagram: hd and the payload from stream_hdr_unpack. now_ns: the caller's monotonic clock. */
void stream_rx_packet(StreamRx *r, const StreamHdr *hd, const uint8_t *payload, size_t n, uint64_t now_ns);
void stream_rx_stats(const StreamRx *r, StreamRxStats *out);
/* The decoder lost sync (an error, a reset): the next keyframe is awaited and one is requested. */
void stream_rx_need_key(StreamRx *r, const char *why, uint64_t now_ns);
/* The same from ANOTHER thread than the one feeding packets (a decoder was made again): the feeding thread picks it up with the next datagram. */
void stream_rx_resync(StreamRx *r);

#ifdef __cplusplus
}
#endif
#endif
