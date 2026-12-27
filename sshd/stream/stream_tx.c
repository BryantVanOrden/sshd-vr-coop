/* stream_tx.c - see stream_tx.h */
#include "stream_tx.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

struct StreamTx {
    StreamTxSend send;
    void *ctx;
    uint32_t session;
    uint32_t seq;
    uint64_t packets, bytes, fail;
};

StreamTx *stream_tx_new(StreamTxSend send, void *ctx) {
    StreamTx *t = (StreamTx *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->send = send;
    t->ctx = ctx;
    return t;
}
void stream_tx_free(StreamTx *t) { free(t); }
void stream_tx_set_session(StreamTx *t, uint32_t token) { t->session = token; }

static void sleep_ns(long ns) {
#ifdef _WIN32
    /* (Windows has no sub-millisecond sleep: yield until the time has passed. Without pacing a 100-packet frame left the PC as one burst.) */
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    long long want = (long long)ns * f.QuadPart / 1000000000ll;
    do { SwitchToThread(); QueryPerformanceCounter(&b); } while (b.QuadPart - a.QuadPart < want);
#else
    struct timespec ts = {0, ns};
    nanosleep(&ts, NULL);
#endif
}

int stream_tx_frame(StreamTx *t, uint32_t frame_id, int key, const StreamVideoMeta *meta, const uint8_t *data, size_t len, int spread_us) {
    int cnt = stream_frame_chunk_count_x(len, (meta && meta->depth_w > 0 && meta->near_m > 0.f ? STREAM_VF_DEPTH : 0) | (meta && meta->motion_scale > 0.f ? STREAM_VF_MOTION : 0));
    if (cnt < 0) return cnt;
    uint8_t buf[STREAM_MAX_PACKET];
    int sent = 0;
    long gap_ns = spread_us > 0 && cnt > 1 ? (long)((long long)spread_us * 1000 / cnt) : 0;
    int burst = gap_ns > 0 && gap_ns < 100000 ? 4 : 1;   /* (below ~100 us a gap is not worth a syscall: sleep once for a few packets) */
    for (int i = 0; i < cnt; i++) {
        StreamHdr h;
        memset(&h, 0, sizeof h);
        h.version = STREAM_VERSION; h.session = t->session; h.seq = t->seq++;
        int n = stream_frame_chunk(buf, sizeof buf, &h, frame_id, STREAM_CODEC_H265, meta && meta->flat ? 1 : 3, STREAM_PLANE_COLOR, key, meta, data, len, i);
        if (n < 0) return n;
        if (t->send(t->ctx, buf, n) == 0) { t->packets++; t->bytes += (uint64_t)n; sent++; }
        else { t->fail++; if (i == 0) return -1; }
        if (gap_ns > 0 && (i + 1) % burst == 0 && i + 1 < cnt) sleep_ns(gap_ns * burst);
    }
    return sent;
}
void stream_tx_stats(const StreamTx *t, uint64_t *packets, uint64_t *bytes, uint64_t *send_fail) {
    if (packets) *packets = t->packets;
    if (bytes) *bytes = t->bytes;
    if (send_fail) *send_fail = t->fail;
}
