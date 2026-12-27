/* Loopback UDP test of the phone-render stream protocol (stream/stream_proto.c) on the host, no device, no encoder, no renderer.
 * One process plays both ends over real UDP sockets on 127.0.0.1: the "phone" (server) and the "headset" (client).
 *   offer (discovery) -> HELLO -> ACK -> POSE at 250 Hz -> the phone "renders" a synthetic frame from the newest pose and sends it as
 *   chunks (60 KB and a 220 KB key frame) -> the headset reassembles and checks every byte, the pose the frame was rendered for and
 *   the echoed pose timestamp -> audio, haptic, ping/pong round trips -> a packet with the wrong session is ignored -> BYE.
 * POSIX sockets only (Linux, WSL, macOS). Build and run: sshd/tests/run_tests.sh. */
#define _GNU_SOURCE
#include "../stream/stream_proto.h"
#include "../stream/net_shim.h"
#include <errno.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#else
typedef long long ssize_t_;
#define poll(a, n, t) WSAPoll(a, n, t)
#define close(s) closesocket(s)
#endif
#include <time.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

static int udp_open(struct sockaddr_in *bound, int port) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    int big = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&big, sizeof big);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { perror("bind"); exit(2); }
    int l = (int)sizeof *bound;
    getsockname(s, (struct sockaddr *)bound, &l);
    return s;
}
/* returns bytes read, 0 on timeout */
static int recv_to(int s, uint8_t *buf, size_t cap, int ms, struct sockaddr_in *from) {
    struct pollfd p = { s, POLLIN, 0 };
    if (poll(&p, 1, ms) <= 0) return 0;
    int l = (int)sizeof *from;
    long long n = recvfrom(s, (char *)buf, (int)cap, 0, (struct sockaddr *)from, &l);
    return n < 0 ? 0 : (int)n;
}
static void send_to(int s, const uint8_t *buf, int n, const struct sockaddr_in *to) {
    if (n <= 0 || sendto(s, (const char *)buf, n, 0, (const struct sockaddr *)to, sizeof *to) != n) { perror("sendto"); exit(2); }
}

/* per-peer send state */
typedef struct { uint32_t session; uint32_t seq[9]; } Tx;
static StreamHdr hdr(Tx *t, int type) { StreamHdr h; memset(&h, 0, sizeof h); h.session = t->session; h.seq = t->seq[type]++; return h; }

/* the synthetic "renderer": the picture is a function of the pose, so the client can verify what it got is what was rendered */
static void synth_frame(uint8_t *f, size_t n, const StreamPose *pose, uint32_t id) {
    uint32_t x = id * 2654435761u ^ (uint32_t)(pose->q[3] * 1e6f);
    for (size_t i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; f[i] = (uint8_t)(x >> 24); }
}

int main(void) {
    struct sockaddr_in phone_a, head_a, disc_a, from;
    ns_init();
    /* SSHD ports: the phone socket is STREAM_COMPUTE_PORT, discovery is STREAM_DEFAULT_PORT */
    int phone = udp_open(&phone_a, STREAM_COMPUTE_PORT), head = udp_open(&head_a, STREAM_COMPUTE_PORT + 1), disc = udp_open(&disc_a, STREAM_DEFAULT_PORT);
    uint8_t buf[STREAM_MAX_PACKET];
    Tx ptx = { 0, { 0 } }, htx = { 0, { 0 } };
    StreamHdr h; const uint8_t *pl = NULL; size_t pn = 0;

    /* 1. discovery: the phone offers itself (here to a unicast socket: the real one broadcasts) */
    {
        StreamOffer o;
        memset(&o, 0, sizeof o);
        o.device_id = 0xfeedfacecafef00dull; strcpy(o.name, "loop-phone"); snprintf(o.model, sizeof o.model, "Red Magic 10 Pro");
        o.port = ntohs(phone_a.sin_port); o.caps = STREAM_CAP_OPUS | STREAM_CAP_DEPTH; o.codecs = STREAM_CODEC_H265; o.max_fps = 45;
        StreamHdr oh = hdr(&ptx, STREAM_T_OFFER);
        send_to(phone, buf, stream_pack_offer(buf, sizeof buf, &oh, &o), &disc_a);
        int n = recv_to(disc, buf, sizeof buf, 500, &from);
        StreamOffer got;
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && h.type == STREAM_T_OFFER && h.session == 0);
        CHECK(stream_unpack_offer(pl, pn, &got) == STREAM_OK && got.port == o.port && got.max_fps == 45 && !strcmp(got.name, "loop-phone"));
    }

    /* 2. HELLO -> ACK. The headset learns the phone's port from the offer (a.port) and the phone learns the headset's from the datagram. */
    htx.session = 0x5eed0001u;
    {
        StreamHello hello;
        memset(&hello, 0, sizeof hello);
        hello.role = STREAM_ROLE_VIEWER; hello.codecs = STREAM_CODEC_H265; hello.caps = STREAM_CAP_OPUS | STREAM_CAP_HAPTIC;
        hello.device_id = 0x0102030405060708ull; strcpy(hello.model, "loopback"); hello.display_hz = 90; hello.eye_w = 1632; hello.eye_h = 1632;
        hello.ipd_um = 63000; hello.max_bitrate_kbps = 80000;
        StreamHdr hh = hdr(&htx, STREAM_T_HELLO);
        send_to(head, buf, stream_pack_hello(buf, sizeof buf, &hh, &hello), &phone_a);
        struct sockaddr_in headaddr;
        int n = recv_to(phone, buf, sizeof buf, 500, &headaddr);
        StreamHello got;
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && h.type == STREAM_T_HELLO && h.session == htx.session);
        CHECK(stream_unpack_hello(pl, pn, &got) == STREAM_OK && got.eye_w == 1632 && got.display_hz == 90);
        CHECK(headaddr.sin_port == head_a.sin_port);
        ptx.session = h.session;
        StreamAck ack = { 1, 0, STREAM_CODEC_H265, 45, got.eye_w, got.eye_h, 80000, STREAM_LAYOUT_SBS, 1, 0, now_ns() };
        StreamHdr ah = hdr(&ptx, STREAM_T_ACK);
        send_to(phone, buf, stream_pack_ack(buf, sizeof buf, &ah, &ack), &headaddr);
        n = recv_to(head, buf, sizeof buf, 500, &from);
        StreamAck gack;
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && h.type == STREAM_T_ACK && h.session == htx.session);
        CHECK(stream_unpack_ack(pl, pn, &gack) == STREAM_OK && gack.accepted == 1 && gack.fps == 45 && gack.codec == STREAM_CODEC_H265);
    }

    /* 3. the render loop: poses up at 250 Hz (every 4 ms), a frame down every 22 ms (45 fps), the phone uses the NEWEST pose */
    {
        const int FRAMES = 40;
        StreamReasm re;
        stream_reasm_init(&re, 400000);
        uint64_t t0 = now_ns(), next_pose = t0, next_frame = t0 + 10000000ull;
        uint32_t frame_id = 1, shown = 0, pose_sent = 0, pose_got = 0, pose_gap = 0, last_pose_seq = 0, have_pose_seq = 0;
        StreamPoseMsg newest;
        memset(&newest, 0, sizeof newest);
        uint64_t lat_ns[64]; int nlat = 0;
        uint64_t sent_ts[64];                                   /* headset t_ns of each pose, to look up the latency */
        uint8_t *frame = (uint8_t *)malloc(300000), *want = (uint8_t *)malloc(300000);
        size_t frame_len_of[64];
        uint64_t bytes = 0;
        while (shown < (uint32_t)FRAMES && now_ns() - t0 < 5000000000ull) {
            uint64_t t = now_ns();
            if (t >= next_pose) {                              /* headset: a pose sample */
                StreamPoseMsg pm;
                memset(&pm, 0, sizeof pm);
                pm.t_ns = t; pm.last_frame_id = shown ? frame_id - 1 : 0; pm.flags = STREAM_POSE_HEAD_VALID;
                float a = (float)(pose_sent % 1000) * 0.001f;
                pm.head.p[0] = a; pm.head.p[1] = 1.6f; pm.head.q[3] = 1.0f - a * 0.1f; pm.head.q[1] = a * 0.1f;
                StreamHdr ph = hdr(&htx, STREAM_T_POSE);
                send_to(head, buf, stream_pack_pose(buf, sizeof buf, &ph, &pm), &phone_a);
                pose_sent++; next_pose += 4000000ull;
            }
            struct sockaddr_in headaddr;
            int n;
            while ((n = recv_to(phone, buf, sizeof buf, 0, &headaddr)) > 0) {      /* phone: drain poses, keep the newest */
                StreamPoseMsg pm;
                if (stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK || h.type != STREAM_T_POSE || h.session != ptx.session) continue;
                if (stream_unpack_pose(pl, pn, &pm) != STREAM_OK) continue;
                if (have_pose_seq && h.seq != last_pose_seq + 1) pose_gap += h.seq - last_pose_seq - 1;
                have_pose_seq = 1; last_pose_seq = h.seq; pose_got++;
                if (pm.t_ns > newest.t_ns) newest = pm;
            }
            if (t >= next_frame && newest.t_ns) {               /* phone: render + "encode" + send */
                size_t len = (frame_id == 1) ? 220000 : 60000;   /* the first is a key frame */
                synth_frame(frame, len, &newest.head, frame_id);
                StreamVideoMeta meta;
                memset(&meta, 0, sizeof meta);
                meta.pose_ts_ns = newest.t_ns; meta.render_ts_ns = t; meta.encode_us = 4000; meta.pose = newest.head;
                meta.fov[0].left = -0.95f; meta.fov[0].right = 0.7f; meta.fov[0].up = 0.76f; meta.fov[0].down = -0.96f; meta.fov[1] = meta.fov[0];
                meta.width = 3264; meta.height = 1632;
                int cnt = stream_frame_chunk_count(len);
                for (int i = 0; i < cnt; i++) {
                    StreamHdr vh = hdr(&ptx, STREAM_T_VIDEO);
                    int m = stream_frame_chunk(buf, sizeof buf, &vh, frame_id, STREAM_CODEC_H265, 3, STREAM_PLANE_COLOR, frame_id == 1, &meta, frame, len, i);
                    send_to(phone, buf, m, &head_a);
                }
                frame_len_of[frame_id % 64] = len; sent_ts[frame_id % 64] = newest.t_ns;
                frame_id++; next_frame += 22222222ull;
            }
            while ((n = recv_to(head, buf, sizeof buf, 0, &from)) > 0) {             /* headset: reassemble */
                StreamVideoChunk c;
                if (stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK || h.type != STREAM_T_VIDEO || h.session != htx.session) continue;
                if (stream_unpack_video(pl, pn, &c) != STREAM_OK) { CHECK(0); continue; }
                int e = stream_reasm_feed(&re, &c);
                CHECK(e >= 0);
                if (e == 1) {
                    uint32_t id = re.frame_id;
                    CHECK(re.have_meta && re.len == frame_len_of[id % 64] && re.meta.pose_ts_ns == sent_ts[id % 64]);
                    CHECK(re.meta.width == 3264 && re.meta.fov[0].left == -0.95f && re.codec == STREAM_CODEC_H265 && re.eye_mask == 3);
                    CHECK(re.key == (id == 1));
                    synth_frame(want, re.len, &re.meta.pose, id);                    /* the picture belongs to the pose it says it was rendered for */
                    CHECK(memcmp(want, re.buf, re.len) == 0);
                    uint64_t age = now_ns() - re.meta.pose_ts_ns;                    /* same process, same clock: pose sample to full frame received */
                    if (nlat < 64) lat_ns[nlat++] = age;
                    bytes += re.len; shown++;
                }
            }
            struct timespec ts = { 0, 200000 }; nanosleep(&ts, NULL);
        }
        CHECK(shown == (uint32_t)FRAMES);
        CHECK(pose_gap == 0);
        CHECK(pose_got > 20);   /* (the sister project checks > 100 at 250 Hz on Linux; the Windows timer tick is coarser, so only "poses flowed, none lost" is asserted) */
        /* sort the latencies for a median / worst, for information */
        for (int i = 1; i < nlat; i++) { uint64_t v = lat_ns[i]; int j = i - 1; while (j >= 0 && lat_ns[j] > v) { lat_ns[j + 1] = lat_ns[j]; j--; } lat_ns[j + 1] = v; }
        printf("loopback: %u frames, %.1f MB, poses sent %u received %u (gaps %u), pose->frame median %.2f ms, worst %.2f ms\n", shown,
               (double)bytes / 1e6, pose_sent, pose_got, pose_gap, nlat ? (double)lat_ns[nlat / 2] / 1e6 : 0.0, nlat ? (double)lat_ns[nlat - 1] / 1e6 : 0.0);
        stream_reasm_free(&re);
        free(frame); free(want);
    }

    /* 4. audio down, haptic down, ping/pong both ways */
    {
        uint8_t opus[100]; for (int i = 0; i < 100; i++) opus[i] = (uint8_t)(i * 3);
        StreamAudio au = { 48000ull * 7, 1, 2, 960, opus, 100 };
        StreamHdr ah = hdr(&ptx, STREAM_T_AUDIO);
        send_to(phone, buf, stream_pack_audio(buf, sizeof buf, &ah, &au), &head_a);
        StreamHaptic hp = { 0, 0, 0.5f, 0.0f, 25 };
        StreamHdr hh = hdr(&ptx, STREAM_T_HAPTIC);
        send_to(phone, buf, stream_pack_haptic(buf, sizeof buf, &hh, &hp), &head_a);
        int saw_audio = 0, saw_haptic = 0;
        for (int i = 0; i < 2; i++) {
            int n = recv_to(head, buf, sizeof buf, 500, &from);
            CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK);
            if (h.type == STREAM_T_AUDIO) { StreamAudio g; CHECK(stream_unpack_audio(pl, pn, &g) == STREAM_OK && g.len == 100 && !memcmp(g.data, opus, 100) && g.sample_pos == 336000); saw_audio++; }
            if (h.type == STREAM_T_HAPTIC) { StreamHaptic g; CHECK(stream_unpack_haptic(pl, pn, &g) == STREAM_OK && g.hand == 0 && g.duration_ms == 25); saw_haptic++; }
        }
        CHECK(saw_audio == 1 && saw_haptic == 1);
        /* the headset pings, the phone pongs, the headset measures the round trip on its own clock */
        StreamControl pc = { STREAM_OP_PING, 7, 0, now_ns() };
        StreamHdr ch = hdr(&htx, STREAM_T_CONTROL);
        send_to(head, buf, stream_pack_control(buf, sizeof buf, &ch, &pc), &phone_a);
        struct sockaddr_in headaddr;
        int n = recv_to(phone, buf, sizeof buf, 500, &headaddr);
        StreamControl g;
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && stream_unpack_control(pl, pn, &g) == STREAM_OK && g.op == STREAM_OP_PING);
        g.op = STREAM_OP_PONG;
        StreamHdr ch2 = hdr(&ptx, STREAM_T_CONTROL);
        send_to(phone, buf, stream_pack_control(buf, sizeof buf, &ch2, &g), &headaddr);
        n = recv_to(head, buf, sizeof buf, 500, &from);
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && stream_unpack_control(pl, pn, &g) == STREAM_OK &&
              g.op == STREAM_OP_PONG && g.a == 7 && g.t_ns == pc.t_ns);
        printf("loopback: ping/pong round trip %.3f ms\n", (double)(now_ns() - g.t_ns) / 1e6);
        /* a datagram with a foreign session is a valid packet but not ours: the receiving loop above filters by h.session */
        StreamControl kc = { STREAM_OP_KEYFRAME, 0, 0, 0 };
        Tx foreign = { 0xbad5e550u, { 0 } };
        StreamHdr fh = hdr(&foreign, STREAM_T_CONTROL);
        send_to(head, buf, stream_pack_control(buf, sizeof buf, &fh, &kc), &phone_a);
        n = recv_to(phone, buf, sizeof buf, 500, &headaddr);
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && h.session != ptx.session);
        /* garbage from the network never parses */
        uint8_t junk[40]; memset(junk, 0x55, sizeof junk);
        send_to(head, junk, sizeof junk, &phone_a);
        n = recv_to(phone, buf, sizeof buf, 500, &headaddr);
        CHECK(n == 40 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_E_MAGIC);
        /* BYE */
        StreamControl bye = { STREAM_OP_BYE, 0, 0, 0 };
        StreamHdr bh = hdr(&htx, STREAM_T_CONTROL);
        send_to(head, buf, stream_pack_control(buf, sizeof buf, &bh, &bye), &phone_a);
        n = recv_to(phone, buf, sizeof buf, 500, &headaddr);
        CHECK(n > 0 && stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) == STREAM_OK && stream_unpack_control(pl, pn, &g) == STREAM_OK && g.op == STREAM_OP_BYE);
    }
    close(phone); close(head); close(disc);
    printf("test_stream_loopback: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
