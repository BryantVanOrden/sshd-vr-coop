/* stream_tx.h - the sending half of the video stream: one encoded access unit -> stream_proto video chunks -> a datagram sender, paced.
 * Portable C (the sender is a callback: the compute host's session socket, or a loopback UDP socket in the phone's self-test). Thread safe for one
 * caller at a time (the encoder's output thread). The receiving half is stream_rx.h. */
#ifndef STREAM_TX_H
#define STREAM_TX_H

#include "stream_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*StreamTxSend)(void *ctx, const uint8_t *buf, int n);   /* 0 sent, negative: not sent */
typedef struct StreamTx StreamTx;

StreamTx *stream_tx_new(StreamTxSend send, void *ctx);
void stream_tx_free(StreamTx *t);
void stream_tx_set_session(StreamTx *t, uint32_t token);            /* the header's session field of every datagram */
/* Sends one frame (frame_id is the caller's counter, +1 per frame). The datagrams are spread over spread_us microseconds (0: back to back) so a
 * 250 KB IDR does not arrive at the access point as one burst. Returns the number of datagrams sent, or a negative StreamErr / -1 when the sender failed
 * on the first one. A failure in the middle is counted (stream_tx_stats) and the rest of the frame is still tried: the receiver drops what it cannot complete. */
int stream_tx_frame(StreamTx *t, uint32_t frame_id, int key, const StreamVideoMeta *meta, const uint8_t *data, size_t len, int spread_us);
void stream_tx_stats(const StreamTx *t, uint64_t *packets, uint64_t *bytes, uint64_t *send_fail);

#ifdef __cplusplus
}
#endif
#endif
