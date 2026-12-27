// A stand-in partner for the pose replay, without a second game: hosts a co-op room, plays a pose dump (LARECOMP_COOP_POSE_DUMP of a real run) into it through the real
// encoder as if it were that player's Link, and decodes what the other game sends back, with the same statistics the games log. Over real Wi-Fi to a phone it shows the
// phone drawing a partner it received over the network, and the phone's pose stream decoded here on x86 (it was encoded on arm64).
//   pose_peer <dump> [seconds] [port] [pause_at s pause_len s ...]   (the guest: LARECOMP_COOP=join:<this PC's address> in the game's environment; the pauses stop the poses, a lossy link in miniature)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/coop/coop_pose.c"  // (its statics: the encoder and decoder run in this process)
#include "../coop/coop_net.h"

uint64_t coop_pose_test_now_ms;
static uint64_t now_ms(void) { return coop_net_now_ns() / 1000000ull; }

static void on_pose(void *u, const uint8_t *d, int len) {
    (void)u;
    coop_pose_test_now_ms = now_ms();
    static int n;
    const bool ok = coop_pose_receive(d, (size_t)len);
    if (!ok && n++ < 5) printf("[peer] a message from the game was not accepted (%d bytes)\n", len);
}
static void on_log(void *u, const char *line) { (void)u; printf("[net] %s\n", line); }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: pose_peer <dump> [seconds] [port]\n"); return 2; }
    const int seconds = argc > 2 ? atoi(argv[2]) : 120, port = argc > 3 ? atoi(argv[3]) : 0;
    int pauses[8][2], npause = 0;  // (from, length) in seconds since the start
    for (int i = 4; i + 1 < argc && npause < 8; i += 2) pauses[npause][0] = atoi(argv[i]), pauses[npause][1] = atoi(argv[i + 1]), npause++;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("dump"); return 2; }
    // read the whole dump
    static Pose poses[2000];
    int np = 0;
    uint32_t head[7];
    while (np < 2000 && fread(head, sizeof head, 1, f) == 1 && head[0] == 0x31445043u) {
        Pose *p = &poses[np];
        memset(p, 0, offsetof(Pose, bones));
        memcpy(&p->yaw, &head[6], 4), p->time_ms = head[1], p->world = head[2], p->nparts = (uint16_t)head[3], p->nslots = head[4], p->nbones = (uint16_t)head[5];
        if (fread(p->feet, 12, 1, f) != 1 || fread(p->parts, sizeof(Part), p->nparts, f) != p->nparts || fread(p->slots, 2, p->nslots, f) != p->nslots ||
            fread(p->bones, 48, p->nbones, f) != p->nbones) break;
        np++;
    }
    fclose(f);
    printf("[peer] %d poses from the dump, %.1f s long\n", np, np > 1 ? (poses[np - 1].time_ms - poses[0].time_ms) / 1000.0 : 0.0);
    if (np < 2) return 2;
    coop_pose_set_world(poses[0].world);
    CoopNetCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.name, sizeof cfg.name, "PosePeer");
    snprintf(cfg.model, sizeof cfg.model, "PC");
    cfg.role = COOP_ROLE_LINK;
    cfg.no_broadcast = true;
    cfg.hooks.on_pose = on_pose, cfg.hooks.log = on_log;
    CoopNet *n = coop_net_create(&cfg);
    if (!n) { fprintf(stderr, "no transport\n"); return 1; }
    CoopHostCfg h;
    memset(&h, 0, sizeof h);
    h.port = port ? port : 0;
    snprintf(h.room_name, sizeof h.room_name, "PosePeer");
    if (!coop_net_host(n, &h)) { fprintf(stderr, "cannot host: %s\n", coop_net_error(n)); return 1; }
    printf("[peer] hosting on UDP %d; waiting for the game to join\n", port ? port : COOP_PORT_SESSION);
    const uint64_t t_start = now_ms();
    uint64_t next_log = t_start + 5000, joined_ms = 0, next_send = 0;
    CoopPoseStats prev;
    memset(&prev, 0, sizeof prev);
    int idx = 0;
    uint32_t base_time = 0;
    uint64_t wall0 = 0;
    static uint8_t msg[COOP_POSE_MAX_BYTES];
    uint64_t tx_bytes = 0, tx_msgs = 0;
    while ((now_ms() - t_start) / 1000 < (uint64_t)seconds) {
        const uint64_t now = now_ms();
        coop_pose_test_now_ms = now;
        CoopNetInfo info;
        coop_net_info(n, &info);
        if (info.partner_up && !joined_ms) {
            joined_ms = now, wall0 = now, idx = 0, base_time = poses[0].time_ms;
            printf("[peer] the game joined (rtt %d ms)\n", info.rtt_ms);
            coop_pose_request_key();
        }
        bool paused = false;
        for (int k = 0; k < npause; k++) { const uint64_t el = (now - t_start) / 1000; if (el >= (uint64_t)pauses[k][0] && el < (uint64_t)(pauses[k][0] + pauses[k][1])) paused = true; }
        { static bool was_paused; if (paused != was_paused) printf("[peer] t=%.0fs: poses %s\n", (double)(now - t_start) / 1000.0, paused ? "PAUSED (nothing is sent)" : "resume"); was_paused = paused; }
        if (joined_ms && now >= next_send && !paused) {
            // the dump's pose for this moment (looping), stamped with this machine's clock
            uint64_t t = now - wall0;
            const uint32_t span = poses[np - 1].time_ms - poses[0].time_ms + 50;
            t %= span;
            while (idx + 1 < np && poses[idx + 1].time_ms - base_time <= t) idx++;
            if (idx + 1 >= np || t < poses[idx].time_ms - base_time) idx = 0;
            Pose p = poses[idx];
            p.time_ms = (uint32_t)now;
            pthread_mutex_lock(&g_lock);
            bool key = false;
            size_t len = encode(&p, msg, sizeof msg, false, &key);
            pthread_mutex_unlock(&g_lock);
            if (len) {
                if (coop_net_send_pose(n, msg, (int)len)) tx_bytes += len, tx_msgs++;
                g_stats.tx_msgs++, g_stats.tx_bytes += len;
                next_send = now + coop_pose_min_interval_ms();
            } else next_send = now + 25;
            if (next_send < now + 40) next_send = now + 40;
        }
        if (now >= next_log) {
            next_log = now + 5000;
            CoopPoseStats s;
            coop_pose_stats(&s);
            printf("[peer] t=%.0fs sent %llu msgs %.1f kbit/s (payload) | received %llu msgs %.1f kbit/s, dropped deltas %llu bad %llu, delay %.0f ms, rtt %d ms, incomplete %llu, usable %d\n",
                   (double)(now - t_start) / 1000.0, (unsigned long long)(s.tx_msgs - prev.tx_msgs), (double)(s.tx_bytes - prev.tx_bytes) * 8.0 / 5000.0,
                   (unsigned long long)(s.rx_msgs - prev.rx_msgs), (double)(s.rx_bytes - prev.rx_bytes) * 8.0 / 5000.0, (unsigned long long)s.rx_dropped_delta, (unsigned long long)s.rx_bad,
                   (double)s.rx_delay_ms, info.rtt_ms, (unsigned long long)info.rx_pose_incomplete, coop_pose_have());
            prev = s;
        }
        {
#ifdef _WIN32
            extern void Sleep(unsigned long);
            Sleep(5);
#else
            struct timespec ts = {0, 5000000};
            nanosleep(&ts, NULL);
#endif
        }
    }
    coop_net_leave(n);
    coop_net_destroy(n);
    printf("[peer] done: %llu pose messages sent (%llu bytes)\n", (unsigned long long)tx_msgs, (unsigned long long)tx_bytes);
    return 0;
}
