/* Unit test of the phone-render stream wire protocol (stream/stream_proto.c): every packet type packs and unpacks to the same
 * values, every truncation and corruption is refused without a crash, and a frame split into chunks reassembles from any
 * order and detects loss. Build and run: sshd/tests/run_tests.sh (gcc/clang, ASan + UBSan). */
#include "../stream/stream_proto.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t rng_s = 12345;
static uint32_t rnd(void) { rng_s = rng_s * 1664525u + 1013904223u; return rng_s >> 8; }
static float rndf(void) { return (float)(rnd() % 20001) / 10000.0f - 1.0f; }
static void rpose(StreamPose *p) { for (int i = 0; i < 3; i++) p->p[i] = rndf() * 2; for (int i = 0; i < 4; i++) p->q[i] = rndf(); }
static void rfov(StreamFov *f) { f->left = -0.9f - rndf() * 0.1f; f->right = 0.7f; f->up = 0.76f; f->down = -0.96f; }
static int pose_eq(const StreamPose *a, const StreamPose *b) { return memcmp(a, b, sizeof *a) == 0; }
static int fov_eq(const StreamFov *a, const StreamFov *b) { return memcmp(a, b, sizeof *a) == 0; }

/* every proper prefix of a datagram must fail somewhere (header or payload parse), and one extra byte must fail as STREAM_E_LEN */
static void truncation(const uint8_t *buf, int n, int (*payload_parse)(const uint8_t *, size_t)) {
    for (int k = 0; k < n; k++) {
        StreamHdr h; const uint8_t *p; size_t pn;
        int e = stream_hdr_unpack(buf, (size_t)k, &h, &p, &pn);
        if (e == STREAM_OK) e = payload_parse(p, pn);
        CHECK(e != STREAM_OK);
    }
    uint8_t big[STREAM_MAX_PACKET];
    if (n < STREAM_MAX_PACKET) {
        memcpy(big, buf, (size_t)n); big[n] = 0;
        StreamHdr h; const uint8_t *p; size_t pn;
        int e = stream_hdr_unpack(big, (size_t)n + 1, &h, &p, &pn);
        if (e == STREAM_OK) e = payload_parse(p, pn);
        CHECK(e == STREAM_E_LEN || e == STREAM_E_SHORT);
    }
}
static int pp_hello(const uint8_t *p, size_t n) { StreamHello m; return stream_unpack_hello(p, n, &m); }
static int pp_ack(const uint8_t *p, size_t n) { StreamAck m; return stream_unpack_ack(p, n, &m); }
static int pp_pose(const uint8_t *p, size_t n) { StreamPoseMsg m; return stream_unpack_pose(p, n, &m); }
static int pp_video(const uint8_t *p, size_t n) { StreamVideoChunk m; return stream_unpack_video(p, n, &m); }
static int pp_audio(const uint8_t *p, size_t n) { StreamAudio m; return stream_unpack_audio(p, n, &m); }
static int pp_haptic(const uint8_t *p, size_t n) { StreamHaptic m; return stream_unpack_haptic(p, n, &m); }
static int pp_ctl(const uint8_t *p, size_t n) { StreamControl m; return stream_unpack_control(p, n, &m); }
static int pp_manifest(const uint8_t *p, size_t n) { StreamSaveManifest m; return stream_unpack_save_manifest(p, n, &m); }
static int pp_get(const uint8_t *p, size_t n) { StreamSaveGet m; return stream_unpack_save_get(p, n, &m); }
static int pp_data(const uint8_t *p, size_t n) { StreamSaveData m; return stream_unpack_save_data(p, n, &m); }
static int pp_done(const uint8_t *p, size_t n) { StreamSaveDone m; return stream_unpack_save_done(p, n, &m); }
static int pp_offer(const uint8_t *p, size_t n) { StreamOffer m; return stream_unpack_offer(p, n, &m); }

static const uint8_t *open_pkt(const uint8_t *buf, int n, int type, uint32_t session, uint32_t seq, size_t *pn) {
    StreamHdr h; const uint8_t *p = NULL;
    int e = stream_hdr_unpack(buf, (size_t)n, &h, &p, pn);
    CHECK(e == STREAM_OK);
    CHECK(h.type == type && h.session == session && h.seq == seq && h.version == STREAM_VERSION);
    return e == STREAM_OK ? p : NULL;
}

int main(void) {
    uint8_t buf[STREAM_MAX_PACKET];
    size_t pn;
    const uint8_t *p;
    StreamHdr h = { 0 };
    h.session = 0xdeadbeef; h.seq = 77;

    /* header: layout is fixed, byte for byte */
    {
        StreamHdr hh = { STREAM_VERSION, STREAM_T_CONTROL, 0x0201, 0x04030201, 0x08070605 };
        int n = stream_hdr_pack(buf, sizeof buf, &hh);
        static const uint8_t want[16] = { 'S', 'S', 'V', 'T', 1, 7, 1, 2, 1, 2, 3, 4, 5, 6, 7, 8 };
        CHECK(n == 16 && memcmp(buf, want, 16) == 0);
        CHECK(stream_hdr_pack(buf, 15, &hh) == STREAM_E_SHORT);
        hh.type = 0; CHECK(stream_hdr_pack(buf, sizeof buf, &hh) == STREAM_E_TYPE);
        hh.type = 13; CHECK(stream_hdr_pack(buf, sizeof buf, &hh) == STREAM_E_TYPE);
    }

    /* HELLO */
    {
        StreamHello a, b;
        memset(&a, 0, sizeof a);
        a.role = STREAM_ROLE_HEADSET; a.codecs = STREAM_CODEC_H265 | STREAM_CODEC_AV1; a.caps = STREAM_CAP_DEPTH | STREAM_CAP_OPUS | STREAM_CAP_HAPTIC;
        a.device_id = 0x1122334455667788ull; strcpy(a.model, "Quest 3"); a.display_hz = 90; a.eye_w = 1632; a.eye_h = 1632; a.ipd_um = 63500;
        a.max_bitrate_kbps = 100000; rfov(&a.fov[0]); rfov(&a.fov[1]);
        strcpy(a.name, "Alex's Quest 3"); a.nonce = 0xcafe0001u; a.proto = STREAM_COMPUTE_PROTO; a.game_version = 190; a.game_id = 0x082aa4fceeba6010ull;
        int n = stream_pack_hello(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 138);
        p = open_pkt(buf, n, STREAM_T_HELLO, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_hello(p, pn, &b) == STREAM_OK);
        CHECK(b.role == a.role && b.codecs == a.codecs && b.caps == a.caps && b.device_id == a.device_id && !strcmp(b.model, "Quest 3"));
        CHECK(b.display_hz == 90 && b.eye_w == 1632 && b.eye_h == 1632 && b.ipd_um == 63500 && b.max_bitrate_kbps == 100000);
        CHECK(fov_eq(&a.fov[0], &b.fov[0]) && fov_eq(&a.fov[1], &b.fov[1]));
        CHECK(!strcmp(b.name, "Alex's Quest 3") && b.nonce == 0xcafe0001u && b.proto == STREAM_COMPUTE_PROTO && b.game_version == 190 && b.game_id == a.game_id);
        truncation(buf, n, pp_hello);
        StreamHello bad = a; bad.device_id = 0; CHECK(stream_pack_hello(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
        bad = a; bad.role = 9; CHECK(stream_pack_hello(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
        /* a long model name is cut, not overflowed, and stays NUL terminated */
        bad = a; memset(bad.model, 'x', STREAM_MODEL_LEN); n = stream_pack_hello(buf, sizeof buf, &h, &bad);
        p = open_pkt(buf, n, STREAM_T_HELLO, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_hello(p, pn, &b) == STREAM_OK && strlen(b.model) == STREAM_MODEL_LEN - 1);
    }
    /* ACK */
    {
        StreamAck a = { 1, 0, STREAM_CODEC_H265, 45, 1632, 1632, 80000, STREAM_LAYOUT_SBS, 1, 0, 123456789012345ull, 0, 0, 0, { 0 } }, b;
        a.nonce = 0x11223344u; a.pending_gen = 7; a.pending_mtime = 1700000000ull; a.flags = STREAM_ACKF_PENDING_SAVE;
        strcpy(a.msg, "This compute runs game 1.6.0, yours is 1.9.0");
        int n = stream_pack_ack(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 136);
        p = open_pkt(buf, n, STREAM_T_ACK, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_ack(p, pn, &b) == STREAM_OK && b.accepted == 1 && b.fps == 45 && b.eye_w == 1632 && b.bitrate_kbps == 80000 &&
              b.server_time_ns == a.server_time_ns && b.nonce == a.nonce && b.pending_gen == 7 && b.pending_mtime == a.pending_mtime &&
              b.flags == STREAM_ACKF_PENDING_SAVE && !strcmp(b.msg, a.msg));
        truncation(buf, n, pp_ack);
        buf[16] = 2; CHECK(stream_unpack_ack(buf + 16, 136, &b) == STREAM_E_RANGE);   /* accepted must be 0 or 1 */
    }
    /* POSE with and without per-eye poses */
    for (int eyes = 0; eyes < 2; eyes++) {
        StreamPoseMsg a, b;
        memset(&a, 0, sizeof a);
        a.t_ns = 9000000000123ull; a.last_frame_id = 4242; a.flags = (uint16_t)(STREAM_POSE_HEAD_VALID | STREAM_POSE_L_VALID | STREAM_POSE_R_VALID | (eyes ? STREAM_POSE_EYES : 0));
        a.decode_us = 3100; rpose(&a.head);
        for (int i = 0; i < 3; i++) { a.lin_vel[i] = rndf(); a.ang_vel[i] = rndf(); }
        for (int c = 0; c < 2; c++) {
            rpose(&a.ctl[c].aim); rpose(&a.ctl[c].grip); a.ctl[c].buttons = STREAM_BTN_A_X | STREAM_BTN_TRIGGER_TOUCH | (c ? STREAM_BTN_STICK : 0);
            a.ctl[c].trigger = 0.5f; a.ctl[c].squeeze = 1.0f; a.ctl[c].stick_x = rndf(); a.ctl[c].stick_y = rndf();
            for (int i = 0; i < 3; i++) { a.ctl[c].lin_vel[i] = rndf(); a.ctl[c].ang_vel[i] = rndf(); }
        }
        if (eyes) { rpose(&a.eye[0]); rpose(&a.eye[1]); }
        int n = stream_pack_pose(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 8 + 4 + 2 + 2 + 28 + 24 + 2 * 100 + (eyes ? 56 : 0));
        p = open_pkt(buf, n, STREAM_T_POSE, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_pose(p, pn, &b) == STREAM_OK);
        CHECK(b.t_ns == a.t_ns && b.last_frame_id == 4242 && b.flags == a.flags && b.decode_us == 3100 && pose_eq(&a.head, &b.head));
        CHECK(!memcmp(a.lin_vel, b.lin_vel, 12) && !memcmp(a.ang_vel, b.ang_vel, 12));
        for (int c = 0; c < 2; c++) CHECK(pose_eq(&a.ctl[c].aim, &b.ctl[c].aim) && pose_eq(&a.ctl[c].grip, &b.ctl[c].grip) &&
                                          a.ctl[c].buttons == b.ctl[c].buttons && a.ctl[c].trigger == b.ctl[c].trigger &&
                                          a.ctl[c].squeeze == b.ctl[c].squeeze && a.ctl[c].stick_x == b.ctl[c].stick_x && a.ctl[c].stick_y == b.ctl[c].stick_y &&
                                          !memcmp(a.ctl[c].lin_vel, b.ctl[c].lin_vel, 12) && !memcmp(a.ctl[c].ang_vel, b.ctl[c].ang_vel, 12));
        if (eyes) CHECK(pose_eq(&a.eye[0], &b.eye[0]) && pose_eq(&a.eye[1], &b.eye[1]));
        truncation(buf, n, pp_pose);
    }
    /* VIDEO: a single-chunk frame, with meta */
    {
        StreamVideoMeta meta;
        memset(&meta, 0, sizeof meta);
        meta.pose_ts_ns = 5555; meta.render_ts_ns = 6666; meta.encode_us = 7777; rpose(&meta.pose); rfov(&meta.fov[0]); rfov(&meta.fov[1]);
        meta.width = 3264; meta.height = 1632;
        uint8_t frame[500];
        for (size_t i = 0; i < sizeof frame; i++) frame[i] = (uint8_t)(i * 7 + 1);
        int n = stream_frame_chunk(buf, sizeof buf, &h, 99, STREAM_CODEC_H265, 3, STREAM_PLANE_COLOR, 1, &meta, frame, sizeof frame, 0);
        CHECK(stream_frame_chunk_count(sizeof frame) == 1);
        CHECK(n == 16 + 16 + 84 + 500);
        p = open_pkt(buf, n, STREAM_T_VIDEO, h.session, h.seq, &pn);
        StreamVideoChunk c;
        CHECK(p && stream_unpack_video(p, pn, &c) == STREAM_OK);
        CHECK(c.frame_id == 99 && c.chunk_idx == 0 && c.chunk_cnt == 1 && c.codec == STREAM_CODEC_H265 && c.eye_mask == 3 && c.plane == 0);
        CHECK((c.vflags & (STREAM_VF_KEY | STREAM_VF_META | STREAM_VF_LAST)) == (STREAM_VF_KEY | STREAM_VF_META | STREAM_VF_LAST));
        CHECK(c.len == 500 && !memcmp(c.data, frame, 500));
        CHECK(c.meta.pose_ts_ns == 5555 && c.meta.render_ts_ns == 6666 && c.meta.encode_us == 7777 && pose_eq(&c.meta.pose, &meta.pose));
        CHECK(fov_eq(&c.meta.fov[0], &meta.fov[0]) && fov_eq(&c.meta.fov[1], &meta.fov[1]) && c.meta.width == 3264 && c.meta.height == 1632);
        truncation(buf, n, pp_video);
        /* chunk 0 must carry meta and others must not */
        StreamVideoChunk bad = c; bad.vflags &= (uint16_t)~STREAM_VF_META;
        CHECK(stream_pack_video(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
        bad = c; bad.chunk_cnt = 2; bad.chunk_idx = 1;
        CHECK(stream_pack_video(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);   /* META on chunk 1 */
        CHECK(stream_frame_chunk(buf, sizeof buf, &h, 1, 1, 3, 0, 0, NULL, frame, 10, 0) == STREAM_E_RANGE);   /* chunk 0 without meta */
    }
    /* VIDEO with HAS_DEPTH: chunk 0 carries 8 more meta bytes and 8 fewer data bytes; shuffled reassembly still exact; depth fields round-trip */
    {
        StreamVideoMeta meta;
        memset(&meta, 0, sizeof meta);
        meta.width = 4128; meta.height = 2208; meta.near_m = STREAM_DEPTH_NEAR_M; meta.depth_w = 1032; meta.depth_h = 552; meta.pose_ts_ns = 4242;
        StreamReasm r;
        stream_reasm_init(&r, 300000);
        size_t dsizes[] = { 1, 1276, 1277, 1276 + 1368, 1276 + 1368 + 1, 90000 };
        for (size_t si = 0; si < sizeof dsizes / sizeof *dsizes; si++) {
            size_t len = dsizes[si];
            uint8_t *frame = (uint8_t *)malloc(len);
            for (size_t i = 0; i < len; i++) frame[i] = (uint8_t)(rnd());
            int cnt = stream_frame_chunk_count_ex(len, 1);
            CHECK(cnt >= 1);
            int done = 0;
            for (int k = cnt - 1; k >= 0; k--) {
                int n = stream_frame_chunk(buf, sizeof buf, &h, 700 + (uint32_t)si, STREAM_CODEC_H265, 3, 0, 0, &meta, frame, len, k);
                CHECK(n > 0 && n <= STREAM_MAX_PACKET);
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                CHECK(stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn) == STREAM_OK && stream_unpack_video(pp, ppn, &c) == STREAM_OK);
                CHECK((c.vflags & STREAM_VF_DEPTH) && c.fec_group == STREAM_DEPTH_REV);
                if (k == 0) CHECK(c.meta.near_m == STREAM_DEPTH_NEAR_M && c.meta.depth_w == 1032 && c.meta.depth_h == 552 && c.meta.height == 2208);
                done += stream_reasm_feed(&r, &c) == 1;
            }
            CHECK(done == 1 && r.len == len && !memcmp(r.buf, frame, len) && r.meta.depth_w == 1032);
            free(frame);
        }
        stream_reasm_free(&r);
    }
    /* VIDEO: a multi-chunk frame (all sizes around the chunk boundaries) reassembles from shuffled order; loss is detected */
    {
        size_t p0 = stream_video_max_payload(1), p1 = stream_video_max_payload(0);
        CHECK(p0 == 1284 && p1 == 1368);
        size_t sizes[] = { 1, p0, p0 + 1, p0 + p1, p0 + p1 + 1, 100000, 250000, 1 };
        StreamVideoMeta meta;
        memset(&meta, 0, sizeof meta);
        meta.width = 1632; meta.height = 1632; meta.pose_ts_ns = 31337;
        StreamReasm r;
        stream_reasm_init(&r, 300000);
        uint32_t fid = 0xfffffffeu;   /* crosses the 32-bit wrap */
        for (size_t si = 0; si < sizeof sizes / sizeof *sizes; si++, fid++) {
            size_t len = sizes[si];
            uint8_t *frame = (uint8_t *)malloc(len);
            for (size_t i = 0; i < len; i++) frame[i] = (uint8_t)(rnd());
            int cnt = stream_frame_chunk_count(len);
            CHECK(cnt >= 1);
            int *order = (int *)malloc(sizeof(int) * (size_t)cnt);
            for (int i = 0; i < cnt; i++) order[i] = i;
            for (int i = cnt - 1; i > 0; i--) { int j = (int)(rnd() % (uint32_t)(i + 1)); int t = order[i]; order[i] = order[j]; order[j] = t; }
            int done = 0;
            for (int k = 0; k < cnt; k++) {
                int n = stream_frame_chunk(buf, sizeof buf, &h, fid, STREAM_CODEC_H265, 3, 0, si == 0, &meta, frame, len, order[k]);
                CHECK(n > 0 && n <= STREAM_MAX_PACKET);
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                CHECK(stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn) == STREAM_OK && stream_unpack_video(pp, ppn, &c) == STREAM_OK);
                int e = stream_reasm_feed(&r, &c);
                if (k == cnt / 2) CHECK(stream_reasm_feed(&r, &c) == 0);   /* a duplicate changes nothing */
                done += e == 1;
                if (k < cnt - 1) CHECK(e == 0);
            }
            CHECK(done == 1 && r.len == len && !memcmp(r.buf, frame, len) && r.have_meta && r.meta.pose_ts_ns == 31337 && r.meta.width == 1632);
            free(frame); free(order);
        }
        /* loss: drop one chunk of frame F, then chunks of F+1 arrive: F is reported dropped, F+1 completes */
        {
            size_t len = 20000; uint8_t *f1 = (uint8_t *)malloc(len), *f2 = (uint8_t *)malloc(len);
            for (size_t i = 0; i < len; i++) { f1[i] = (uint8_t)rnd(); f2[i] = (uint8_t)rnd(); }
            int cnt = stream_frame_chunk_count(len);
            int lost = cnt / 2, got2 = 0;
            for (int i = 0; i < cnt; i++) {
                if (i == lost) continue;
                int n = stream_frame_chunk(buf, sizeof buf, &h, fid, 1, 3, 0, 0, &meta, f1, len, i);
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn); stream_unpack_video(pp, ppn, &c);
                CHECK(stream_reasm_feed(&r, &c) == 0);
            }
            CHECK(stream_reasm_dropped(&r) == 0);
            for (int i = 0; i < cnt; i++) {
                int n = stream_frame_chunk(buf, sizeof buf, &h, fid + 1, 1, 3, 0, 0, &meta, f2, len, i);
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn); stream_unpack_video(pp, ppn, &c);
                got2 += stream_reasm_feed(&r, &c) == 1;
                if (i == 0) CHECK(stream_reasm_dropped(&r) == 1);
            }
            CHECK(got2 == 1 && r.len == len && !memcmp(r.buf, f2, len));
            /* the lost frame's missing chunk arriving late is ignored */
            int n = stream_frame_chunk(buf, sizeof buf, &h, fid, 1, 3, 0, 0, &meta, f1, len, lost);
            if (lost == 0) n = -1;
            if (n > 0) {
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn); stream_unpack_video(pp, ppn, &c);
                CHECK(stream_reasm_feed(&r, &c) == 0);
            }
            free(f1); free(f2);
        }
        /* a frame that does not fit the buffer is refused */
        {
            StreamReasm small; stream_reasm_init(&small, 2000);
            uint8_t *f = (uint8_t *)calloc(10000, 1); int rc = 0;
            for (int i = 0; i < stream_frame_chunk_count(10000); i++) {
                int n = stream_frame_chunk(buf, sizeof buf, &h, 1, 1, 3, 0, 0, &meta, f, 10000, i);
                StreamHdr hh; const uint8_t *pp; size_t ppn; StreamVideoChunk c;
                stream_hdr_unpack(buf, (size_t)n, &hh, &pp, &ppn); stream_unpack_video(pp, ppn, &c);
                if (stream_reasm_feed(&small, &c) < 0) rc = 1;
            }
            CHECK(rc == 1);
            free(f); stream_reasm_free(&small);
        }
        CHECK(stream_frame_chunk_count((size_t)STREAM_MAX_CHUNKS * 2000) == STREAM_E_RANGE);
        stream_reasm_free(&r);
    }
    /* AUDIO */
    {
        uint8_t opus[120]; for (int i = 0; i < 120; i++) opus[i] = (uint8_t)(255 - i);
        StreamAudio a = { 960000ull * 3, 1, 2, 960, opus, 120 }, b;
        int n = stream_pack_audio(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 14 + 120);
        p = open_pkt(buf, n, STREAM_T_AUDIO, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_audio(p, pn, &b) == STREAM_OK && b.sample_pos == a.sample_pos && b.codec == 1 && b.channels == 2 &&
              b.frame_samples == 960 && b.len == 120 && !memcmp(b.data, opus, 120));
        truncation(buf, n, pp_audio);
        a.channels = 3; CHECK(stream_pack_audio(buf, sizeof buf, &h, &a) == STREAM_E_RANGE);
    }
    /* HAPTIC */
    {
        StreamHaptic a = { 1, 0, 0.75f, 160.0f, 40 }, b;
        int n = stream_pack_haptic(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 12);
        p = open_pkt(buf, n, STREAM_T_HAPTIC, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_haptic(p, pn, &b) == STREAM_OK && b.hand == 1 && b.amplitude == 0.75f && b.freq_hz == 160.0f && b.duration_ms == 40);
        truncation(buf, n, pp_haptic);
        a.hand = 2; CHECK(stream_pack_haptic(buf, sizeof buf, &h, &a) == STREAM_E_RANGE);
    }
    /* CONTROL: every op */
    for (int op = STREAM_OP_PING; op <= STREAM_OP_LAST; op++) {
        StreamControl a = { (uint8_t)op, 0xa0a0a0a0u + (uint32_t)op, 12345u, 0x0102030405060708ull }, b;
        int n = stream_pack_control(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 20);
        p = open_pkt(buf, n, STREAM_T_CONTROL, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_control(p, pn, &b) == STREAM_OK && b.op == a.op && b.a == a.a && b.b == a.b && b.t_ns == a.t_ns);
        if (op == STREAM_OP_PING) truncation(buf, n, pp_ctl);
    }
    { StreamControl a = { 0, 0, 0, 0 }; CHECK(stream_pack_control(buf, sizeof buf, &h, &a) == STREAM_E_RANGE); a.op = STREAM_OP_LAST + 1; CHECK(stream_pack_control(buf, sizeof buf, &h, &a) == STREAM_E_RANGE); }
    /* the eye field in a CONTROL (STREAM_OP_FOV_L / _R): int16 in 1e-4 rad, left / down negative */
    for (float f = -1.5f; f <= 1.5f; f += 0.0731f) { uint32_t v = STREAM_FOV_PACK(f) | STREAM_FOV_PACK(-f) << 16; CHECK(fabsf(STREAM_FOV_UNPACK(v) - f) < 1.1e-4f && fabsf(STREAM_FOV_UNPACK(v >> 16) + f) < 1.1e-4f); }
    /* OFFER */
    {
        StreamOffer a, b;
        memset(&a, 0, sizeof a);
        a.device_id = 0xabcdef0123456789ull; strcpy(a.name, "Alex"); snprintf(a.model, sizeof a.model, "Red Magic 10 Pro"); a.port = STREAM_DEFAULT_PORT;
        a.oflags = STREAM_OFFER_BUSY; a.caps = STREAM_CAP_OPUS | STREAM_CAP_DEPTH; a.codecs = STREAM_CODEC_H265 | STREAM_CODEC_AV1; a.max_fps = 45;
        a.kind = STREAM_KIND_ANDROID; a.state = STREAM_CSTATE_IN_USE; a.hw_encode = 1; a.proto = STREAM_COMPUTE_PROTO; strcpy(a.app_version, "0.7.3-quest");
        a.game_version = 190; a.game_id = 0x082aa4fceeba6010ull; a.max_eye_w = 1632; a.max_eye_h = 1632; strcpy(a.using_name, "Alex's Quest 3");
        int n = stream_pack_offer(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 214);
        p = open_pkt(buf, n, STREAM_T_OFFER, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_offer(p, pn, &b) == STREAM_OK && b.device_id == a.device_id && !strcmp(b.name, "Alex") &&
              b.port == STREAM_DEFAULT_PORT && b.oflags == STREAM_OFFER_BUSY && b.caps == a.caps && b.codecs == a.codecs && b.max_fps == 45);
        CHECK(b.kind == STREAM_KIND_ANDROID && b.state == STREAM_CSTATE_IN_USE && b.hw_encode == 1 && b.proto == STREAM_COMPUTE_PROTO && !strcmp(b.app_version, "0.7.3-quest") &&
              b.game_version == 190 && b.game_id == a.game_id && b.max_eye_w == 1632 && !strcmp(b.using_name, "Alex's Quest 3"));
        { StreamOffer bad = a; bad.state = 9; CHECK(stream_pack_offer(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE); }
        CHECK(!strncmp(b.model, "Red Magic 10 Pro", 15) && b.model[15] == 0);   /* 16 chars do not fit with the NUL: cut to 15 */
        truncation(buf, n, pp_offer);
    }

    /* SAVE: path rules, manifest, get, data, done */
    {
        static const char *const good[] = { "save/game_data.sav", "a", "slot0/caption.sav", "x.y/z", "dir/sub dir/file-1_2.bin" };
        static const char *const bad[] = { "", "/abs", "../x", "a/../b", "a/./b", "a//b", "a\\b", "C:/x", "a:b", ".sync/x", "dir/.sync-1", "trail.", "sp ", "a/.", "a/..", "ctl\x01x", "a*b" };
        for (size_t i = 0; i < sizeof good / sizeof *good; i++) CHECK(stream_save_path_ok(good[i]));
        for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!stream_save_path_ok(bad[i]));
        char longp[STREAM_SAVE_PATH + 5]; memset(longp, 'a', sizeof longp); longp[sizeof longp - 1] = 0; CHECK(!stream_save_path_ok(longp));
        longp[STREAM_SAVE_PATH] = 0; CHECK(!stream_save_path_ok(longp));
        longp[STREAM_SAVE_PATH - 1] = 0; CHECK(stream_save_path_ok(longp));
    }
    {
        StreamSaveManifest a, b;
        memset(&a, 0, sizeof a);
        a.manifest_id = 77; a.part = 1; a.parts = 3; a.role = STREAM_SAVE_CHANGES; a.reason = STREAM_SAVE_R_AUTOSAVE; a.gen = 12; a.total_files = 20; a.n = STREAM_SAVE_PER_PART;
        for (int i = 0; i < a.n; i++) {
            snprintf(a.e[i].path, sizeof a.e[i].path, "slot0/file%d.sav", i); a.e[i].size = 1000u * (uint32_t)(i + 1); a.e[i].mtime = 1700000000u + (uint32_t)i;
            for (int k = 0; k < 32; k++) a.e[i].sha256[k] = (uint8_t)(i * 32 + k);
        }
        int n = stream_pack_save_manifest(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 17 + 8 * 160 && n <= STREAM_MAX_PACKET);
        p = open_pkt(buf, n, STREAM_T_SAVE_MANIFEST, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_save_manifest(p, pn, &b) == STREAM_OK);
        CHECK(b.manifest_id == 77 && b.part == 1 && b.parts == 3 && b.role == STREAM_SAVE_CHANGES && b.reason == STREAM_SAVE_R_AUTOSAVE && b.gen == 12 && b.total_files == 20 && b.n == 8);
        for (int i = 0; i < b.n; i++) CHECK(!strcmp(a.e[i].path, b.e[i].path) && a.e[i].size == b.e[i].size && a.e[i].mtime == b.e[i].mtime && !memcmp(a.e[i].sha256, b.e[i].sha256, 32));
        truncation(buf, n, pp_manifest);
        StreamSaveManifest bad = a; strcpy(bad.e[3].path, "../evil"); CHECK(stream_pack_save_manifest(buf, sizeof buf, &h, &bad) == STREAM_E_PATH);
        /* a hostile datagram carrying a bad path is refused at unpack too */
        n = stream_pack_save_manifest(buf, sizeof buf, &h, &a);
        memcpy(buf + 16 + 17 + 2 * 160, "../..\0", 6);
        CHECK(stream_unpack_save_manifest(buf + 16, (size_t)n - 16, &b) == STREAM_E_PATH);
        bad = a; bad.role = 9; CHECK(stream_pack_save_manifest(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
        bad = a; bad.n = 9; CHECK(stream_pack_save_manifest(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
        bad = a; bad.part = 3; CHECK(stream_pack_save_manifest(buf, sizeof buf, &h, &bad) == STREAM_E_RANGE);
    }
    {
        StreamSaveGet a = { 5, 3, 0x123456789aull, 1200 }, b;
        int n = stream_pack_save_get(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 18);
        p = open_pkt(buf, n, STREAM_T_SAVE_GET, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_save_get(p, pn, &b) == STREAM_OK && b.manifest_id == 5 && b.file_idx == 3 && b.offset == a.offset && b.len == 1200);
        truncation(buf, n, pp_get);
        a.len = 0; CHECK(stream_pack_save_get(buf, sizeof buf, &h, &a) == STREAM_E_RANGE);
        a.len = 1201; CHECK(stream_pack_save_get(buf, sizeof buf, &h, &a) == STREAM_E_RANGE);
    }
    {
        uint8_t d[STREAM_SAVE_CHUNK]; for (int i = 0; i < STREAM_SAVE_CHUNK; i++) d[i] = (uint8_t)(i * 5);
        StreamSaveData a = { 5, 3, STREAM_SAVE_DF_EOF, 2400, d, STREAM_SAVE_CHUNK }, b;
        int n = stream_pack_save_data(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 18 + STREAM_SAVE_CHUNK);
        p = open_pkt(buf, n, STREAM_T_SAVE_DATA, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_save_data(p, pn, &b) == STREAM_OK && b.manifest_id == 5 && b.file_idx == 3 && b.flags == STREAM_SAVE_DF_EOF && b.offset == 2400 &&
              b.len == STREAM_SAVE_CHUNK && !memcmp(b.data, d, STREAM_SAVE_CHUNK));
        truncation(buf, n, pp_data);
        a.len = 0; n = stream_pack_save_data(buf, sizeof buf, &h, &a);   /* an empty chunk is legal: a zero-length file's EOF */
        CHECK(n == 16 + 18);
    }
    {
        StreamSaveDone a = { 5, 12, STREAM_SAVE_HASH_FAIL, 3, 4 }, b;
        int n = stream_pack_save_done(buf, sizeof buf, &h, &a);
        CHECK(n == 16 + 14);
        p = open_pkt(buf, n, STREAM_T_SAVE_DONE, h.session, h.seq, &pn);
        CHECK(p && stream_unpack_save_done(p, pn, &b) == STREAM_OK && b.manifest_id == 5 && b.gen == 12 && b.status == STREAM_SAVE_HASH_FAIL && b.stored == 3 && b.same == 4);
        truncation(buf, n, pp_done);
        a.status = 9; CHECK(stream_pack_save_done(buf, sizeof buf, &h, &a) == STREAM_E_RANGE);
    }
    /* header rejection */
    {
        StreamControl a = { STREAM_OP_PING, 1, 0, 0 };
        int n = stream_pack_control(buf, sizeof buf, &h, &a);
        uint8_t t[64];
        StreamHdr hh; const uint8_t *pp; size_t ppn;
        memcpy(t, buf, (size_t)n); t[0] ^= 1;  CHECK(stream_hdr_unpack(t, (size_t)n, &hh, &pp, &ppn) == STREAM_E_MAGIC);
        memcpy(t, buf, (size_t)n); t[4] = 2;   CHECK(stream_hdr_unpack(t, (size_t)n, &hh, &pp, &ppn) == STREAM_E_VERSION);
        memcpy(t, buf, (size_t)n); t[5] = 0;   CHECK(stream_hdr_unpack(t, (size_t)n, &hh, &pp, &ppn) == STREAM_E_TYPE);
        memcpy(t, buf, (size_t)n); t[5] = 99;  CHECK(stream_hdr_unpack(t, (size_t)n, &hh, &pp, &ppn) == STREAM_E_TYPE);
        CHECK(stream_hdr_unpack(buf, 0, &hh, &pp, &ppn) == STREAM_E_SHORT);
        uint8_t huge[STREAM_MAX_PACKET + 1]; memset(huge, 0, sizeof huge); memcpy(huge, buf, 16);
        CHECK(stream_hdr_unpack(huge, sizeof huge, &hh, &pp, &ppn) == STREAM_E_LEN);
    }
    /* fuzz: random bytes behind a valid header never crash the unpackers (ASan/UBSan watch) and never report OK with leftover bytes */
    for (int it = 0; it < 20000; it++) {
        uint8_t t[STREAM_MAX_PACKET];
        size_t n = rnd() % 300;
        for (size_t i = 0; i < n; i++) t[i] = (uint8_t)rnd();
        StreamHdr hh = { STREAM_VERSION, (uint8_t)(1 + rnd() % 12), 0, 1, 1 };
        uint8_t hb[16]; stream_hdr_pack(hb, 16, &hh);
        uint8_t pk[16 + 300]; memcpy(pk, hb, 16); memcpy(pk + 16, t, n);
        StreamHdr h2; const uint8_t *pp; size_t ppn;
        if (stream_hdr_unpack(pk, 16 + n, &h2, &pp, &ppn) != STREAM_OK) continue;
        switch (h2.type) {
        case STREAM_T_HELLO: pp_hello(pp, ppn); break; case STREAM_T_ACK: pp_ack(pp, ppn); break; case STREAM_T_POSE: pp_pose(pp, ppn); break;
        case STREAM_T_VIDEO: pp_video(pp, ppn); break; case STREAM_T_AUDIO: pp_audio(pp, ppn); break; case STREAM_T_HAPTIC: pp_haptic(pp, ppn); break;
        case STREAM_T_CONTROL: pp_ctl(pp, ppn); break; case STREAM_T_OFFER: pp_offer(pp, ppn); break;
        case STREAM_T_SAVE_MANIFEST: pp_manifest(pp, ppn); break; case STREAM_T_SAVE_GET: pp_get(pp, ppn); break;
        case STREAM_T_SAVE_DATA: pp_data(pp, ppn); break; case STREAM_T_SAVE_DONE: pp_done(pp, ppn); break;
        }
    }
    printf("test_stream_proto: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
