// Offline bench of the pose codec on poses dumped from a real run (LARECOMP_COOP_POSE_DUMP=<file>:<after s>:<for s>). Includes coop_pose.c to reach its encoder:
//   clang -O2 -DCOOP_POSE_TEST -o pose_bench pose_bench.c -lpthread -lm ;  pose_bench <dump> [hz] [loss%]
// Replays the dump through encode + (loss) + decode at the given message rate (default: as dumped), prints bytes per message (key / delta), kbit/s, bones same / delta.
#include "../../runtime/coop/coop_pose.c"

uint64_t coop_pose_test_now_ms;

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    const int every = argc > 2 ? atoi(argv[2]) : 1;  // use every n-th dumped pose
    const int loss = argc > 3 ? atoi(argv[3]) : 0;
    const int skip = argc > 4 ? atoi(argv[4]) : 0, count = argc > 5 ? atoi(argv[5]) : 1 << 30;  // (poses to skip, poses to use)
    static Pose p;
    static uint8_t msg[COOP_POSE_MAX_BYTES];
    uint32_t head[7];
    int n = 0, sent = 0, dec = 0, nkeys = 0;
    size_t total = 0, keyb = 0;
    uint32_t t0 = 0, t1 = 0;
    uint32_t rng = 7;
    memset(&p, 0, sizeof p);
    while (fread(head, sizeof head, 1, f) == 1 && head[0] == 0x31445043u) {
        memcpy(&p.yaw, &head[6], 4), p.time_ms = head[1], p.world = head[2], p.nparts = (uint16_t)head[3], p.nslots = head[4], p.nbones = (uint16_t)head[5];
        if (fread(p.feet, 12, 1, f) != 1 || fread(p.parts, sizeof(Part), p.nparts, f) != p.nparts || fread(p.slots, 2, p.nslots, f) != p.nslots || fread(p.bones, 48, p.nbones, f) != p.nbones) break;
        n++;
        if (n <= skip || n > skip + count || (n - skip - 1) % every) continue;
        if (!t0) t0 = p.time_ms;
        t1 = p.time_ms;
        coop_pose_test_now_ms = 5000000 + p.time_ms;
        {   // (the governor's interval)
            static uint64_t next_ms;
            if (coop_pose_test_now_ms < next_ms) continue;
            next_ms = coop_pose_test_now_ms + (getenv("BENCH_GOV") ? coop_pose_min_interval_ms() : 0);
        }
        pthread_mutex_lock(&g_lock);
        bool key = false;
        size_t len = encode(&p, msg, sizeof msg, false, &key);
        pthread_mutex_unlock(&g_lock);
        if (getenv("BENCH_V") && n < 60) printf("pose %d: len %zu key %d (acked %u seq %u) same %llu delta %llu abs %llu\n", n, len, key, g_txs.acked, g_txs.seq, (unsigned long long)g_stats.bones_same, (unsigned long long)g_stats.bones_delta, (unsigned long long)g_stats.bones_abs);
        if (!len) continue;
        sent++;
        total += len;
        {   // a line per 5 s: what the codec spends while Link does what
            static uint32_t wstart; static size_t wbytes; static int wmsgs;
            if (!wstart) wstart = p.time_ms;
            wbytes += len, wmsgs++;
            if (p.time_ms - wstart >= 5000) { printf("  t=%5.1f s: %.1f msg/s, %.1f kbit/s\n", (double)(p.time_ms - t0) / 1000.0, wmsgs * 1000.0 / (p.time_ms - wstart), wbytes * 8.0 / (p.time_ms - wstart)); wstart = p.time_ms, wbytes = 0, wmsgs = 0; }
        }
        if (key) nkeys++, keyb += len;
        rng = rng * 1664525u + 1013904223u;
        if (loss && (int)((rng >> 8) % 100) < loss) continue;
        dec += coop_pose_receive(msg, len);
    }
    const double secs = (double)(t1 - t0) / 1000.0;
    CoopPoseStats s;
    coop_pose_stats(&s);
    printf("%d poses dumped, %d used, %d messages sent (%d keys avg %zu B), %d decoded, %.1f s: %.1f msg/s, %.1f kbit/s payload, delta avg %zu B\n", n, n / every, sent, nkeys,
           nkeys ? keyb / nkeys : 0, dec, secs, secs > 0 ? sent / secs : 0, secs > 0 ? total * 8.0 / 1000.0 / secs : 0, sent > nkeys ? (total - keyb) / (size_t)(sent - nkeys) : 0);
    printf("bones per message: %.0f same, %.0f delta (mean step %.1f), %.0f abs; rx dropped %llu bad %llu\n", (double)s.bones_same / sent, (double)s.bones_delta / sent,
           s.bones_delta ? (double)s.delta_mag / (6.0 * (double)s.bones_delta) : 0.0, (double)s.bones_abs / sent, (unsigned long long)s.rx_dropped_delta, (unsigned long long)s.rx_bad);
    extern uint64_t g_why_abs[4];
    printf("abs because: translation range %llu, singular base %llu, not a rotation %llu, too big %llu\n", (unsigned long long)g_why_abs[0], (unsigned long long)g_why_abs[1], (unsigned long long)g_why_abs[2], (unsigned long long)g_why_abs[3]);
    return 0;
}
