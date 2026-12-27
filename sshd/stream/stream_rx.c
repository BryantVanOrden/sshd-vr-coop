/* stream_rx.c - see stream_rx.h */
#include "stream_rx.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct StreamRx {
    StreamRxCfg cfg;
    StreamReasm re;
    StreamRxStats st;
    int need_key;                  /* the decoder must see a keyframe before any delta frame */
    uint64_t last_done_ns, last_req_ns;
    uint32_t last_id;
    int have_last;
    _Atomic int resync;
};

StreamRx *stream_rx_new(const StreamRxCfg *cfg) {
    StreamRx *r = (StreamRx *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->cfg = *cfg;
    if (!r->cfg.max_frame) r->cfg.max_frame = 4u << 20;
    if (r->cfg.fps_hint <= 0) r->cfg.fps_hint = 36;
    stream_reasm_init(&r->re, r->cfg.max_frame);
    r->need_key = 1;   /* (the first frame a decoder sees is a keyframe) */
    return r;
}
void stream_rx_free(StreamRx *r) {
    if (!r) return;
    stream_reasm_free(&r->re);
    free(r);
}

static void request_key(StreamRx *r, const char *why, uint64_t now_ns) {
    if (now_ns - r->last_req_ns < 400000000ull && r->last_req_ns) return;
    r->last_req_ns = now_ns;
    r->st.key_requests++;
    if (r->cfg.on_need_key) r->cfg.on_need_key(r->cfg.ctx, why);
}
void stream_rx_need_key(StreamRx *r, const char *why, uint64_t now_ns) {
    r->need_key = 1;
    request_key(r, why, now_ns);
}

void stream_rx_resync(StreamRx *r) { atomic_store(&r->resync, 1); }

void stream_rx_packet(StreamRx *r, const StreamHdr *hd, const uint8_t *payload, size_t n, uint64_t now_ns) {
    (void)hd;
    if (atomic_exchange(&r->resync, 0)) { r->need_key = 1; request_key(r, "decoder made again", now_ns); }
    StreamVideoChunk c;
    if (stream_unpack_video(payload, n, &c) != STREAM_OK || c.plane != STREAM_PLANE_COLOR) { r->st.bad++; return; }
    r->st.packets++;
    r->st.bytes += n;
    int rc = stream_reasm_feed(&r->re, &c);
    if (stream_reasm_dropped(&r->re)) {   /* a newer frame started while the older one was incomplete: that one is lost, and so is the decoder's reference chain */
        r->need_key = 1;
        request_key(r, "frame incomplete", now_ns);
    }
    if (rc < 0) { r->st.bad++; return; }
    if (rc != 1) return;
    /* a complete frame. Lost = the ids between the last complete frame and this one (the ids are +1 per frame sent: every missing id is a frame that did not complete) */
    uint32_t id = r->re.frame_id;
    r->st.frames++;
    if (r->have_last) {
        uint32_t gap = id - r->last_id - 1u;
        if (gap > 0 && gap < 1000000u) {
            r->st.lost += gap;
            r->need_key = 1;
            request_key(r, "frame id gap", now_ns);
        }
        uint64_t interval = 1000000000ull / (uint64_t)r->cfg.fps_hint;
        if (now_ns - r->last_done_ns > interval + interval / 2) r->st.late++;
    }
    r->last_id = id;
    r->have_last = 1;
    r->last_done_ns = now_ns;
    r->st.last_frame_id = id;
    if (r->re.key) {
        r->st.keys++;
        r->need_key = 0;   /* (after the gap handling above: a keyframe ends the wait even when it came with a gap) */
    }
    if (r->need_key) { r->st.skipped++; return; }
    r->st.delivered++;
    if (r->cfg.on_frame && r->re.have_meta) r->cfg.on_frame(r->cfg.ctx, id, r->re.key, &r->re.meta, r->re.buf, r->re.len, now_ns);
}

void stream_rx_stats(const StreamRx *r, StreamRxStats *out) { *out = r->st; }
