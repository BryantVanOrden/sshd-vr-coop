/* stream_proto.c - see stream_proto.h. Byte-by-byte little-endian packing, no struct casts, no I/O. */
#include "stream_proto.h"
#include <stdlib.h>
#include <string.h>

/* ---- writer / reader ---------------------------------------------------------------------------------------------------- */
typedef struct { uint8_t *b; size_t cap, pos; int err; } W;
typedef struct { const uint8_t *b; size_t n, pos; int err; } R;

static void w_need(W *w, size_t k) { if (w->err == 0 && w->pos + k > w->cap) w->err = STREAM_E_SHORT; }
static void w8(W *w, uint32_t v) { w_need(w, 1); if (!w->err) w->b[w->pos++] = (uint8_t)v; }
static void w16(W *w, uint32_t v) { w8(w, v & 255); w8(w, (v >> 8) & 255); }
static void w32(W *w, uint32_t v) { w16(w, v & 0xffff); w16(w, v >> 16); }
static void w64(W *w, uint64_t v) { w32(w, (uint32_t)v); w32(w, (uint32_t)(v >> 32)); }
static void wf(W *w, float f) { uint32_t u; memcpy(&u, &f, 4); w32(w, u); }
static void wbytes(W *w, const void *p, size_t n) {
    w_need(w, n); if (w->err) return; if (n) memcpy(w->b + w->pos, p, n); w->pos += n;
}
static void wstr(W *w, const char *s, size_t n) {   /* fixed field, NUL padded, always NUL terminated inside n */
    size_t i = 0;
    for (; i + 1 < n && s[i]; i++) w8(w, (uint8_t)s[i]);
    for (; i < n; i++) w8(w, 0);
}
static void wpose(W *w, const StreamPose *p) { for (int i = 0; i < 3; i++) wf(w, p->p[i]); for (int i = 0; i < 4; i++) wf(w, p->q[i]); }
static void wfov(W *w, const StreamFov *f) { wf(w, f->left); wf(w, f->right); wf(w, f->up); wf(w, f->down); }

static int r_need(R *r, size_t k) { if (r->err == 0 && r->pos + k > r->n) r->err = STREAM_E_SHORT; return r->err == 0; }
static uint32_t r8(R *r) { return r_need(r, 1) ? r->b[r->pos++] : 0; }
static uint32_t r16(R *r) { uint32_t a = r8(r); uint32_t b = r8(r); return a | (b << 8); }
static uint32_t r32(R *r) { uint32_t a = r16(r); uint32_t b = r16(r); return a | (b << 16); }
static uint64_t r64(R *r) { uint64_t a = r32(r); uint64_t b = r32(r); return a | (b << 32); }
static float rf(R *r) { uint32_t u = r32(r); float f; memcpy(&f, &u, 4); return f; }
static void rstr(R *r, char *d, size_t n) {
    if (!r_need(r, n)) { memset(d, 0, n); return; }
    memcpy(d, r->b + r->pos, n); r->pos += n; d[n - 1] = 0;
}
static void rpose(R *r, StreamPose *p) { for (int i = 0; i < 3; i++) p->p[i] = rf(r); for (int i = 0; i < 4; i++) p->q[i] = rf(r); }
static void rfov(R *r, StreamFov *f) { f->left = rf(r); f->right = rf(r); f->up = rf(r); f->down = rf(r); }
/* a payload must be consumed exactly */
static int r_done(R *r) { if (r->err) return r->err; return r->pos == r->n ? STREAM_OK : STREAM_E_LEN; }

/* ---- header ------------------------------------------------------------------------------------------------------------- */
static void whdr(W *w, const StreamHdr *h) {
    w32(w, STREAM_MAGIC); w8(w, STREAM_VERSION); w8(w, h->type); w16(w, h->flags); w32(w, h->session); w32(w, h->seq);
}
int stream_hdr_pack(uint8_t *buf, size_t cap, const StreamHdr *h) {
    if (h->type < STREAM_T_HELLO || h->type > STREAM_T_SAVE_DONE) return STREAM_E_TYPE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    return w.err ? w.err : (int)w.pos;
}
int stream_hdr_unpack(const uint8_t *buf, size_t len, StreamHdr *h, const uint8_t **payload, size_t *payload_len) {
    R r = { buf, len, 0, 0 };
    uint32_t magic = r32(&r);
    if (r.err) return STREAM_E_SHORT;
    if (magic != STREAM_MAGIC) return STREAM_E_MAGIC;
    h->version = (uint8_t)r8(&r); h->type = (uint8_t)r8(&r); h->flags = (uint16_t)r16(&r); h->session = r32(&r); h->seq = r32(&r);
    if (r.err) return STREAM_E_SHORT;
    if (h->version != STREAM_VERSION) return STREAM_E_VERSION;
    if (h->type < STREAM_T_HELLO || h->type > STREAM_T_SAVE_DONE) return STREAM_E_TYPE;
    if (len > STREAM_MAX_PACKET) return STREAM_E_LEN;
    *payload = buf + STREAM_HDR_SIZE; *payload_len = len - STREAM_HDR_SIZE;
    return STREAM_OK;
}

/* ---- HELLO -------------------------------------------------------------------------------------------------------------- */
int stream_pack_hello(uint8_t *buf, size_t cap, StreamHdr *h, const StreamHello *m) {
    h->type = STREAM_T_HELLO;
    if (m->role < STREAM_ROLE_HEADSET || m->role > STREAM_ROLE_VIEWER || m->device_id == 0) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w8(&w, m->role); w8(&w, m->codecs); w32(&w, m->caps); w64(&w, m->device_id); wstr(&w, m->model, STREAM_MODEL_LEN);
    w16(&w, m->display_hz); w16(&w, m->eye_w); w16(&w, m->eye_h); w16(&w, m->ipd_um); w32(&w, m->max_bitrate_kbps);
    wfov(&w, &m->fov[0]); wfov(&w, &m->fov[1]);
    wstr(&w, m->name, sizeof m->name); w32(&w, m->nonce); w16(&w, m->proto); w16(&w, m->game_version); w64(&w, m->game_id);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_hello(const uint8_t *p, size_t n, StreamHello *m) {
    R r = { p, n, 0, 0 };
    m->role = (uint8_t)r8(&r); m->codecs = (uint8_t)r8(&r); m->caps = r32(&r); m->device_id = r64(&r); rstr(&r, m->model, STREAM_MODEL_LEN);
    m->display_hz = (uint16_t)r16(&r); m->eye_w = (uint16_t)r16(&r); m->eye_h = (uint16_t)r16(&r); m->ipd_um = (uint16_t)r16(&r);
    m->max_bitrate_kbps = r32(&r); rfov(&r, &m->fov[0]); rfov(&r, &m->fov[1]);
    rstr(&r, m->name, sizeof m->name); m->nonce = r32(&r); m->proto = (uint16_t)r16(&r); m->game_version = (uint16_t)r16(&r); m->game_id = r64(&r);
    int e = r_done(&r);
    if (e) return e;
    if (m->role < STREAM_ROLE_HEADSET || m->role > STREAM_ROLE_VIEWER || m->device_id == 0) return STREAM_E_RANGE;
    return STREAM_OK;
}

/* ---- ACK ---------------------------------------------------------------------------------------------------------------- */
int stream_pack_ack(uint8_t *buf, size_t cap, StreamHdr *h, const StreamAck *m) {
    h->type = STREAM_T_ACK;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w8(&w, m->accepted); w8(&w, m->reason); w8(&w, m->codec); w8(&w, m->fps); w16(&w, m->eye_w); w16(&w, m->eye_h);
    w32(&w, m->bitrate_kbps); w8(&w, m->layout); w8(&w, m->audio_codec); w16(&w, m->flags); w64(&w, m->server_time_ns);
    w32(&w, m->nonce); w32(&w, m->pending_gen); w64(&w, m->pending_mtime); wstr(&w, m->msg, sizeof m->msg);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_ack(const uint8_t *p, size_t n, StreamAck *m) {
    R r = { p, n, 0, 0 };
    m->accepted = (uint8_t)r8(&r); m->reason = (uint8_t)r8(&r); m->codec = (uint8_t)r8(&r); m->fps = (uint8_t)r8(&r);
    m->eye_w = (uint16_t)r16(&r); m->eye_h = (uint16_t)r16(&r); m->bitrate_kbps = r32(&r); m->layout = (uint8_t)r8(&r);
    m->audio_codec = (uint8_t)r8(&r); m->flags = (uint16_t)r16(&r); m->server_time_ns = r64(&r);
    m->nonce = r32(&r); m->pending_gen = r32(&r); m->pending_mtime = r64(&r); rstr(&r, m->msg, sizeof m->msg);
    int e = r_done(&r);
    if (e) return e;
    if (m->accepted > 1 || m->layout > STREAM_LAYOUT_FOVEATED) return STREAM_E_RANGE;
    return STREAM_OK;
}

/* ---- POSE --------------------------------------------------------------------------------------------------------------- */
static void wctl(W *w, const StreamController *c) {
    wpose(w, &c->aim); wpose(w, &c->grip); w32(w, c->buttons); wf(w, c->trigger); wf(w, c->squeeze); wf(w, c->stick_x); wf(w, c->stick_y);
    for (int i = 0; i < 3; i++) wf(w, c->lin_vel[i]);
    for (int i = 0; i < 3; i++) wf(w, c->ang_vel[i]);
}
static void rctl(R *r, StreamController *c) {
    rpose(r, &c->aim); rpose(r, &c->grip); c->buttons = r32(r); c->trigger = rf(r); c->squeeze = rf(r); c->stick_x = rf(r); c->stick_y = rf(r);
    for (int i = 0; i < 3; i++) c->lin_vel[i] = rf(r);
    for (int i = 0; i < 3; i++) c->ang_vel[i] = rf(r);
}
int stream_pack_pose(uint8_t *buf, size_t cap, StreamHdr *h, const StreamPoseMsg *m) {
    h->type = STREAM_T_POSE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w64(&w, m->t_ns); w32(&w, m->last_frame_id); w16(&w, m->flags); w16(&w, m->decode_us);
    wpose(&w, &m->head);
    for (int i = 0; i < 3; i++) wf(&w, m->lin_vel[i]);
    for (int i = 0; i < 3; i++) wf(&w, m->ang_vel[i]);
    wctl(&w, &m->ctl[0]); wctl(&w, &m->ctl[1]);
    if (m->flags & STREAM_POSE_EYES) { wpose(&w, &m->eye[0]); wpose(&w, &m->eye[1]); }
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_pose(const uint8_t *p, size_t n, StreamPoseMsg *m) {
    R r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    m->t_ns = r64(&r); m->last_frame_id = r32(&r); m->flags = (uint16_t)r16(&r); m->decode_us = (uint16_t)r16(&r);
    rpose(&r, &m->head);
    for (int i = 0; i < 3; i++) m->lin_vel[i] = rf(&r);
    for (int i = 0; i < 3; i++) m->ang_vel[i] = rf(&r);
    rctl(&r, &m->ctl[0]); rctl(&r, &m->ctl[1]);
    if (m->flags & STREAM_POSE_EYES) { rpose(&r, &m->eye[0]); rpose(&r, &m->eye[1]); }
    return r_done(&r);
}

/* ---- VIDEO -------------------------------------------------------------------------------------------------------------- */
#define VIDEO_FIXED   16   /* frame_id 4, idx 2, cnt 2, vflags 2, codec 1, eye 1, plane 1, fec 1, len 2 */
#define VIDEO_META    84   /* 8 + 8 + 4 + 28 + 32 + 4 */
size_t stream_video_max_payload(int with_meta) {
    return STREAM_MAX_PACKET - STREAM_HDR_SIZE - VIDEO_FIXED - (with_meta ? VIDEO_META : 0);
}
int stream_pack_video(uint8_t *buf, size_t cap, StreamHdr *h, const StreamVideoChunk *m) {
    h->type = STREAM_T_VIDEO;
    if (m->chunk_cnt < 1 || m->chunk_cnt > STREAM_MAX_CHUNKS || m->chunk_idx >= m->chunk_cnt || m->plane > STREAM_PLANE_MOTION) return STREAM_E_RANGE;
    int has_meta = (m->vflags & STREAM_VF_META) != 0;
    if (has_meta != (m->chunk_idx == 0)) return STREAM_E_RANGE;
    if (m->len > stream_video_max_payload(has_meta) - (has_meta ? STREAM_VF_EXTRA(m->vflags) : 0)) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w32(&w, m->frame_id); w16(&w, m->chunk_idx); w16(&w, m->chunk_cnt); w16(&w, m->vflags);
    w8(&w, m->codec); w8(&w, m->eye_mask); w8(&w, m->plane); w8(&w, m->fec_group); w16(&w, m->len);
    if (has_meta) {
        w64(&w, m->meta.pose_ts_ns); w64(&w, m->meta.render_ts_ns); w32(&w, m->meta.encode_us); wpose(&w, &m->meta.pose);
        wfov(&w, &m->meta.fov[0]); wfov(&w, &m->meta.fov[1]); w16(&w, m->meta.width); w16(&w, m->meta.height);
        if (m->vflags & STREAM_VF_DEPTH) { wf(&w, m->meta.near_m); w16(&w, m->meta.depth_w); w16(&w, m->meta.depth_h); }
        if (m->vflags & STREAM_VF_MOTION) wf(&w, m->meta.motion_scale);
    }
    wbytes(&w, m->data, m->len);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_video(const uint8_t *p, size_t n, StreamVideoChunk *m) {
    R r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    m->frame_id = r32(&r); m->chunk_idx = (uint16_t)r16(&r); m->chunk_cnt = (uint16_t)r16(&r); m->vflags = (uint16_t)r16(&r);
    m->codec = (uint8_t)r8(&r); m->eye_mask = (uint8_t)r8(&r); m->plane = (uint8_t)r8(&r); m->fec_group = (uint8_t)r8(&r); m->len = (uint16_t)r16(&r);
    if (r.err) return r.err;
    if (m->chunk_cnt < 1 || m->chunk_cnt > STREAM_MAX_CHUNKS || m->chunk_idx >= m->chunk_cnt || m->plane > STREAM_PLANE_MOTION) return STREAM_E_RANGE;
    int has_meta = (m->vflags & STREAM_VF_META) != 0;
    if (has_meta != (m->chunk_idx == 0)) return STREAM_E_RANGE;
    if (has_meta) {
        m->meta.pose_ts_ns = r64(&r); m->meta.render_ts_ns = r64(&r); m->meta.encode_us = r32(&r); rpose(&r, &m->meta.pose);
        rfov(&r, &m->meta.fov[0]); rfov(&r, &m->meta.fov[1]); m->meta.width = (uint16_t)r16(&r); m->meta.height = (uint16_t)r16(&r);
        if (m->vflags & STREAM_VF_DEPTH) { uint32_t nb = r32(&r); memcpy(&m->meta.near_m, &nb, 4); m->meta.depth_w = (uint16_t)r16(&r); m->meta.depth_h = (uint16_t)r16(&r); }
        if (m->vflags & STREAM_VF_MOTION) m->meta.motion_scale = rf(&r);
        m->meta.flat = m->eye_mask == 1;
    }
    if (r.err) return r.err;
    if (m->len > stream_video_max_payload(has_meta) - (has_meta ? STREAM_VF_EXTRA(m->vflags) : 0)) return STREAM_E_RANGE;
    if (r.n - r.pos != m->len) return r.n - r.pos < m->len ? STREAM_E_SHORT : STREAM_E_LEN;
    m->data = p + r.pos;
    return STREAM_OK;
}

/* ---- AUDIO -------------------------------------------------------------------------------------------------------------- */
int stream_pack_audio(uint8_t *buf, size_t cap, StreamHdr *h, const StreamAudio *m) {
    h->type = STREAM_T_AUDIO;
    if (m->channels < 1 || m->channels > 2 || m->frame_samples == 0 || m->frame_samples > 5760) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w64(&w, m->sample_pos); w8(&w, m->codec); w8(&w, m->channels); w16(&w, m->frame_samples); w16(&w, m->len);
    wbytes(&w, m->data, m->len);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_audio(const uint8_t *p, size_t n, StreamAudio *m) {
    R r = { p, n, 0, 0 };
    m->sample_pos = r64(&r); m->codec = (uint8_t)r8(&r); m->channels = (uint8_t)r8(&r); m->frame_samples = (uint16_t)r16(&r); m->len = (uint16_t)r16(&r);
    if (r.err) return r.err;
    if (m->channels < 1 || m->channels > 2 || m->frame_samples == 0 || m->frame_samples > 5760) return STREAM_E_RANGE;
    if (r.n - r.pos != m->len) return r.n - r.pos < m->len ? STREAM_E_SHORT : STREAM_E_LEN;
    m->data = p + r.pos;
    return STREAM_OK;
}

/* ---- HAPTIC ------------------------------------------------------------------------------------------------------------- */
int stream_pack_haptic(uint8_t *buf, size_t cap, StreamHdr *h, const StreamHaptic *m) {
    h->type = STREAM_T_HAPTIC;
    if (m->hand > 1) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w8(&w, m->hand); w8(&w, m->reserved); wf(&w, m->amplitude); wf(&w, m->freq_hz); w16(&w, m->duration_ms);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_haptic(const uint8_t *p, size_t n, StreamHaptic *m) {
    R r = { p, n, 0, 0 };
    m->hand = (uint8_t)r8(&r); m->reserved = (uint8_t)r8(&r); m->amplitude = rf(&r); m->freq_hz = rf(&r); m->duration_ms = (uint16_t)r16(&r);
    int e = r_done(&r);
    if (e) return e;
    if (m->hand > 1) return STREAM_E_RANGE;
    return STREAM_OK;
}

/* ---- CONTROL ------------------------------------------------------------------------------------------------------------ */
int stream_pack_control(uint8_t *buf, size_t cap, StreamHdr *h, const StreamControl *m) {
    h->type = STREAM_T_CONTROL;
    if (m->op < STREAM_OP_PING || m->op > STREAM_OP_LAST) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w8(&w, m->op); w8(&w, 0); w16(&w, 0); w32(&w, m->a); w32(&w, m->b); w64(&w, m->t_ns);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_control(const uint8_t *p, size_t n, StreamControl *m) {
    R r = { p, n, 0, 0 };
    m->op = (uint8_t)r8(&r); (void)r8(&r); (void)r16(&r); m->a = r32(&r); m->b = r32(&r); m->t_ns = r64(&r);
    int e = r_done(&r);
    if (e) return e;
    if (m->op < STREAM_OP_PING || m->op > STREAM_OP_LAST) return STREAM_E_RANGE;
    return STREAM_OK;
}

/* ---- OFFER -------------------------------------------------------------------------------------------------------------- */
int stream_pack_offer(uint8_t *buf, size_t cap, StreamHdr *h, const StreamOffer *m) {
    h->type = STREAM_T_OFFER;
    if (m->device_id == 0 || m->port == 0 || m->state > STREAM_CSTATE_ERROR) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w64(&w, m->device_id); wstr(&w, m->name, sizeof m->name); wstr(&w, m->model, STREAM_MODEL_LEN);
    w8(&w, m->kind); w8(&w, m->state); w8(&w, m->hw_encode); w8(&w, 0);
    w16(&w, m->proto); wstr(&w, m->app_version, sizeof m->app_version); w16(&w, m->game_version); w64(&w, m->game_id);
    w16(&w, m->port); w16(&w, m->oflags); w32(&w, m->caps); w8(&w, m->codecs); w8(&w, m->max_fps); w16(&w, m->max_eye_w); w16(&w, m->max_eye_h);
    wstr(&w, m->using_name, sizeof m->using_name); wstr(&w, m->state_text, sizeof m->state_text);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_offer(const uint8_t *p, size_t n, StreamOffer *m) {
    R r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    m->device_id = r64(&r); rstr(&r, m->name, sizeof m->name); rstr(&r, m->model, STREAM_MODEL_LEN);
    m->kind = (uint8_t)r8(&r); m->state = (uint8_t)r8(&r); m->hw_encode = (uint8_t)r8(&r); (void)r8(&r);
    m->proto = (uint16_t)r16(&r); rstr(&r, m->app_version, sizeof m->app_version); m->game_version = (uint16_t)r16(&r); m->game_id = r64(&r);
    m->port = (uint16_t)r16(&r); m->oflags = (uint16_t)r16(&r); m->caps = r32(&r); m->codecs = (uint8_t)r8(&r); m->max_fps = (uint8_t)r8(&r);
    m->max_eye_w = (uint16_t)r16(&r); m->max_eye_h = (uint16_t)r16(&r);
    rstr(&r, m->using_name, sizeof m->using_name); rstr(&r, m->state_text, sizeof m->state_text);
    int e = r_done(&r);
    if (e) return e;
    if (m->device_id == 0 || m->port == 0 || m->state > STREAM_CSTATE_ERROR) return STREAM_E_RANGE;
    return STREAM_OK;
}

/* ---- SAVE channel ------------------------------------------------------------------------------------------------------- */
int stream_save_path_ok(const char *path) {
    size_t n = 0;
    while (n < STREAM_SAVE_PATH && path[n]) n++;
    if (n == 0 || n >= STREAM_SAVE_PATH) return 0;
    if (path[0] == '/') return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c < 32 || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || c == 127) return 0;
    }
    /* no empty, "." or ".." component, no component that starts one of our own hidden folders (".sync"), no trailing dot or space (Windows drops them) */
    size_t s0 = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || path[i] == '/') {
            size_t len = i - s0;
            if (len == 0) return 0;
            if (len == 1 && path[s0] == '.') return 0;
            if (len == 2 && path[s0] == '.' && path[s0 + 1] == '.') return 0;
            if (len >= 5 && memcmp(path + s0, ".sync", 5) == 0) return 0;
            if (path[i - 1] == '.' || path[i - 1] == ' ') return 0;
            s0 = i + 1;
        }
    }
    return 1;
}
int stream_pack_save_manifest(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveManifest *m) {
    h->type = STREAM_T_SAVE_MANIFEST;
    if (m->parts < 1 || m->part >= m->parts || m->n > STREAM_SAVE_PER_PART || m->role < STREAM_SAVE_BASE || m->role > STREAM_SAVE_PENDING) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w32(&w, m->manifest_id); w16(&w, m->part); w16(&w, m->parts); w8(&w, m->role); w8(&w, m->reason); w32(&w, m->gen); w16(&w, m->total_files); w8(&w, m->n);
    for (int i = 0; i < m->n; i++) {
        if (!stream_save_path_ok(m->e[i].path)) return STREAM_E_PATH;
        wstr(&w, m->e[i].path, STREAM_SAVE_PATH); w64(&w, m->e[i].size); w64(&w, m->e[i].mtime); wbytes(&w, m->e[i].sha256, 32);
    }
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_save_manifest(const uint8_t *p, size_t n, StreamSaveManifest *m) {
    R r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    m->manifest_id = r32(&r); m->part = (uint16_t)r16(&r); m->parts = (uint16_t)r16(&r); m->role = (uint8_t)r8(&r); m->reason = (uint8_t)r8(&r);
    m->gen = r32(&r); m->total_files = (uint16_t)r16(&r); m->n = (uint8_t)r8(&r);
    if (r.err) return r.err;
    if (m->parts < 1 || m->part >= m->parts || m->n > STREAM_SAVE_PER_PART || m->role < STREAM_SAVE_BASE || m->role > STREAM_SAVE_PENDING) return STREAM_E_RANGE;
    for (int i = 0; i < m->n; i++) {
        rstr(&r, m->e[i].path, STREAM_SAVE_PATH); m->e[i].size = r64(&r); m->e[i].mtime = r64(&r);
        if (r_need(&r, 32)) { memcpy(m->e[i].sha256, r.b + r.pos, 32); r.pos += 32; }
        if (!r.err && !stream_save_path_ok(m->e[i].path)) return STREAM_E_PATH;
    }
    return r_done(&r);
}
int stream_pack_save_get(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveGet *m) {
    h->type = STREAM_T_SAVE_GET;
    if (m->len == 0 || m->len > STREAM_SAVE_CHUNK) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w32(&w, m->manifest_id); w16(&w, m->file_idx); w16(&w, 0); w64(&w, m->offset); w16(&w, m->len);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_save_get(const uint8_t *p, size_t n, StreamSaveGet *m) {
    R r = { p, n, 0, 0 };
    m->manifest_id = r32(&r); m->file_idx = (uint16_t)r16(&r); (void)r16(&r); m->offset = r64(&r); m->len = (uint16_t)r16(&r);
    int e = r_done(&r);
    if (e) return e;
    return m->len == 0 || m->len > STREAM_SAVE_CHUNK ? STREAM_E_RANGE : STREAM_OK;
}
int stream_pack_save_data(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveData *m) {
    h->type = STREAM_T_SAVE_DATA;
    if (m->len > STREAM_SAVE_CHUNK) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w32(&w, m->manifest_id); w16(&w, m->file_idx); w16(&w, m->flags); w64(&w, m->offset); w16(&w, m->len);
    wbytes(&w, m->data, m->len);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_save_data(const uint8_t *p, size_t n, StreamSaveData *m) {
    R r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    m->manifest_id = r32(&r); m->file_idx = (uint16_t)r16(&r); m->flags = (uint16_t)r16(&r); m->offset = r64(&r); m->len = (uint16_t)r16(&r);
    if (r.err) return r.err;
    if (m->len > STREAM_SAVE_CHUNK) return STREAM_E_RANGE;
    if (r.n - r.pos != m->len) return r.n - r.pos < m->len ? STREAM_E_SHORT : STREAM_E_LEN;
    m->data = p + r.pos;
    return STREAM_OK;
}
int stream_pack_save_done(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveDone *m) {
    h->type = STREAM_T_SAVE_DONE;
    if (m->status > STREAM_SAVE_STALE) return STREAM_E_RANGE;
    W w = { buf, cap, 0, 0 };
    whdr(&w, h);
    w32(&w, m->manifest_id); w32(&w, m->gen); w8(&w, m->status); w8(&w, 0); w16(&w, m->stored); w16(&w, m->same);
    return w.err ? w.err : (int)w.pos;
}
int stream_unpack_save_done(const uint8_t *p, size_t n, StreamSaveDone *m) {
    R r = { p, n, 0, 0 };
    m->manifest_id = r32(&r); m->gen = r32(&r); m->status = (uint8_t)r8(&r); (void)r8(&r); m->stored = (uint16_t)r16(&r); m->same = (uint16_t)r16(&r);
    int e = r_done(&r);
    if (e) return e;
    return m->status > STREAM_SAVE_STALE ? STREAM_E_RANGE : STREAM_OK;
}

/* ---- chunker ------------------------------------------------------------------------------------------------------------ */
int stream_frame_chunk_count(size_t frame_len) { return stream_frame_chunk_count_ex(frame_len, 0); }
int stream_frame_chunk_count_ex(size_t frame_len, int depth) { return stream_frame_chunk_count_x(frame_len, depth ? STREAM_VF_DEPTH : 0); }
int stream_frame_chunk_count_x(size_t frame_len, unsigned vflags) {
    size_t p0 = stream_video_max_payload(1) - STREAM_VF_EXTRA(vflags), p = stream_video_max_payload(0);
    if (frame_len <= p0) return 1;
    size_t rest = frame_len - p0;
    size_t n = 1 + (rest + p - 1) / p;
    return n > STREAM_MAX_CHUNKS ? STREAM_E_RANGE : (int)n;
}
int stream_frame_chunk(uint8_t *buf, size_t cap, StreamHdr *h, uint32_t frame_id, uint8_t codec, uint8_t eye_mask, uint8_t plane,
                       int key, const StreamVideoMeta *meta, const uint8_t *frame, size_t frame_len, int chunk_idx) {
    int depth = meta && meta->depth_w > 0 && meta->near_m > 0.f, motion = meta && meta->motion_scale > 0.f;
    unsigned xf = (depth ? STREAM_VF_DEPTH : 0) | (motion ? STREAM_VF_MOTION : 0);
    int cnt = stream_frame_chunk_count_x(frame_len, xf);
    if (cnt < 0) return cnt;
    if (chunk_idx < 0 || chunk_idx >= cnt) return STREAM_E_RANGE;
    size_t p0 = stream_video_max_payload(1) - STREAM_VF_EXTRA(xf), p = stream_video_max_payload(0);
    size_t off = chunk_idx == 0 ? 0 : p0 + (size_t)(chunk_idx - 1) * p;
    size_t room = chunk_idx == 0 ? p0 : p;
    size_t len = frame_len - off < room ? frame_len - off : room;
    StreamVideoChunk c;
    memset(&c, 0, sizeof c);
    c.frame_id = frame_id; c.chunk_idx = (uint16_t)chunk_idx; c.chunk_cnt = (uint16_t)cnt;
    c.vflags = (uint16_t)((key ? STREAM_VF_KEY : 0) | (chunk_idx == 0 ? STREAM_VF_META : 0) | (chunk_idx == cnt - 1 ? STREAM_VF_LAST : 0) |
                          (plane != STREAM_PLANE_COLOR ? STREAM_VF_SIDE : 0) | xf);
    if (depth || motion) c.fec_group = STREAM_DEPTH_REV;
    c.codec = codec; c.eye_mask = eye_mask; c.plane = plane;
    if (chunk_idx == 0) { if (!meta) return STREAM_E_RANGE; c.meta = *meta; }
    c.data = frame + off; c.len = (uint16_t)len;
    return stream_pack_video(buf, cap, h, &c);
}

/* ---- reassembler -------------------------------------------------------------------------------------------------------- */
void stream_reasm_init(StreamReasm *r, size_t max_frame_bytes) {
    memset(r, 0, sizeof *r);
    r->cap = max_frame_bytes;
    r->buf = (uint8_t *)malloc(max_frame_bytes ? max_frame_bytes : 1);
    r->seen = (uint8_t *)calloc(STREAM_MAX_CHUNKS, 1);
}
void stream_reasm_free(StreamReasm *r) { free(r->buf); free(r->seen); memset(r, 0, sizeof *r); }
int stream_reasm_dropped(StreamReasm *r) { int d = r->dropped; r->dropped = 0; return d; }

int stream_reasm_feed(StreamReasm *r, const StreamVideoChunk *c) {
    if (!r->buf || !r->seen) return STREAM_E_RANGE;
    size_t p0 = stream_video_max_payload(1) - STREAM_VF_EXTRA(c->vflags), p = stream_video_max_payload(0);
    int newer = (int32_t)(c->frame_id - r->frame_id) > 0;   /* wrap-safe */
    if (r->active && c->frame_id != r->frame_id) {
        if (!newer) return 0;                               /* a stale chunk of an older frame */
        r->active = 0; r->dropped = 1;                      /* the unfinished older frame is lost */
    } else if (!r->active && r->frame_id == c->frame_id && r->len) {
        return 0;                                           /* a late duplicate of the frame just delivered */
    }
    if (!r->active) {
        if (r->frame_id != 0 && !newer && c->frame_id != r->frame_id) return 0;
        r->active = 1; r->frame_id = c->frame_id; r->chunk_cnt = c->chunk_cnt; r->got = 0; r->len = 0; r->have_meta = 0;
        r->codec = c->codec; r->eye_mask = c->eye_mask; r->plane = c->plane; r->key = (c->vflags & STREAM_VF_KEY) ? 1 : 0;
        memset(r->seen, 0, c->chunk_cnt);
    }
    if (c->chunk_cnt != r->chunk_cnt) return STREAM_E_RANGE;
    if (r->seen[c->chunk_idx]) return 0;                    /* duplicate */
    size_t expect = c->chunk_idx == 0 ? p0 : p;
    int last = c->chunk_idx == c->chunk_cnt - 1;
    if (c->len > expect || (!last && c->len != expect) || c->len == 0) return STREAM_E_RANGE;
    size_t off = c->chunk_idx == 0 ? 0 : p0 + (size_t)(c->chunk_idx - 1) * p;
    if (off + c->len > r->cap) return STREAM_E_RANGE;
    memcpy(r->buf + off, c->data, c->len);
    r->seen[c->chunk_idx] = 1; r->got++;
    if (c->chunk_idx == 0) { r->meta = c->meta; r->have_meta = 1; }
    if (last) r->len = off + c->len;
    if (r->got == r->chunk_cnt) { r->active = 0; return 1; }
    return 0;
}
