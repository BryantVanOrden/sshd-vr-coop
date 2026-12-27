// Skyward Sword HD co-op: the glue of the pose replay (runtime/coop/coop_pose.c) to the co-op session (coop_sshd.c) and to the environment.
//
//   LARECOMP_COOP_AVATAR   unset or "replay": the partner is drawn by pose replay (the default when co-op is on); "zelda", "fairy" / "1", "link2" / "zelda-link":
//                          that old partner body instead (and no replay); "none": no partner body at all.
//   LARECOMP_COOP_POSE_HZ=<n>      messages per second (default 25, 5..60)
//   LARECOMP_COOP_POSE_LOOP=<right>,<forward>  TEST, one instance, no network: this player's own pose is played back to itself as the partner, shifted by that many game units
//                                  to the camera's right / forward (default 130,60), through the whole encode -> decode -> ring path. LARECOMP_COOP_POSE_LOOP_LOSS=<percent> drops that share of messages.
//   LARECOMP_COOP_POSE_TINT=r,g,b,s   recolour the partner (s = strength 0..1) when no skin hook is set (to tell the two Links apart in a screenshot)
//   LARECOMP_COOP_POSE_LOG=<seconds>  log the pose statistics this often (default 5, 0 = off)
//
// Threads: coop_pose_net_frame runs on the render thread (from coop_sshd_frame, once per presented frame); coop_pose_net_rx on the transport's worker thread.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "coop_net.h"
#include "coop_pose.h"
#include "coop_sshd.h"

bool coop_sshd_send_pose(const void *data, int len);  // coop_sshd.c
bool coop_sshd_net_info(CoopNetInfo *out);            // coop_sshd.c: false without a session

static int g_mode = -1;  // 1 replay
static float g_loop[2];
static int g_loop_on, g_loop_loss;

// the avatar choice, from the environment (the rule above)
static void read_env(void) {
    const char *e = getenv("LARECOMP_COOP_AVATAR");
    g_mode = !e || !*e || !strcmp(e, "replay");
    const char *l = getenv("LARECOMP_COOP_POSE_LOOP");
    if (l && *l) {
        g_loop_on = 1, g_loop[0] = 130, g_loop[1] = 60;
        sscanf(l, "%f,%f", &g_loop[0], &g_loop[1]);
        const char *ls = getenv("LARECOMP_COOP_POSE_LOOP_LOSS");
        g_loop_loss = ls ? atoi(ls) : 0;
        g_mode = !e || !*e || !strcmp(e, "replay");
    }
}

// Whether the partner is drawn by pose replay: co-op is on (or the loopback test) and no other avatar was asked for.
bool coop_pose_replay_on(void) {
    if (g_mode < 0) read_env();
    if (!g_mode) return false;
    return g_loop_on || coop_sshd_enabled();
}

// The 32-bit identity of the world: the stage's name and room (poses of another place are never drawn).
static uint32_t world_hash(void) {
    char st[8];
    int8_t room, layer;
    if (!coop_sshd_live_stage(st, &room, &layer)) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < 8 && st[i]; i++) h = (h ^ (uint8_t)st[i]) * 16777619u;
    h = (h ^ (uint8_t)room) * 16777619u;
    return h ? h : 1;
}

// transport worker thread: a whole POSE message arrived
void coop_pose_net_rx(const uint8_t *data, int len) {
    if (coop_pose_replay_on()) coop_pose_receive(data, (size_t)len);
}

// The recolour of the partner when no hook is set: LARECOMP_COOP_POSE_TINT=r,g,b,s
bool coop_pose_default_tint(float tint[8]) {
    static int state = -1;
    static float t[8];
    if (state < 0) {
        const char *e = getenv("LARECOMP_COOP_POSE_TINT");
        float r, g, b, s;
        state = e && sscanf(e, "%f,%f,%f,%f", &r, &g, &b, &s) == 4;
        if (state) t[0] = r, t[1] = g, t[2] = b, t[3] = s, t[7] = 1;
    }
    if (state > 0) memcpy(tint, t, sizeof t);
    return state > 0;
}

static uint32_t g_rng = 2463534242u;
static uint32_t rnd(void) { g_rng ^= g_rng << 13, g_rng ^= g_rng >> 17, g_rng ^= g_rng << 5; return g_rng; }

void coop_pose_net_frame(uint64_t frame) {
    (void)frame;
    if (!coop_pose_replay_on()) return;
    static uint64_t frames_total;
    frames_total++;
    static uint64_t next_send, next_log, last_world_ms;
    static uint32_t last_world;
    static CoopNetInfo prev_info;
    static CoopPoseStats prev_stats;
    static int hz = 0, log_s = -1;
    if (!hz) {
        const char *e = getenv("LARECOMP_COOP_POSE_HZ");
        hz = e ? atoi(e) : 25;
        if (hz < 5 || hz > 60) hz = 25;
        const char *l = getenv("LARECOMP_COOP_POSE_LOG");
        log_s = l ? atoi(l) : 5;
        LOG("[pose] replay on: %d messages/s%s\n", hz, g_loop_on ? " (loopback test, no network)" : "");
    }
    const uint64_t now = coop_pose_now_ms();
    if (now - last_world_ms >= 200) {  // (reading the stage out of the game: 5 times a second is plenty)
        last_world_ms = now;
        uint32_t w = world_hash();
        if (w != last_world) {
            if (last_world) LOG("[pose] world changed (%08x -> %08x)\n", last_world, w);
            last_world = w;
            coop_pose_set_world(w);
            coop_pose_request_key();
        }
    }
    static bool was_up;
    {   // the partner came (back): it needs a keyframe with the layout at once
        const bool up = coop_sshd_partner_up();
        if (up && !was_up) coop_pose_request_key();
        was_up = up;
    }
    if (now >= next_send && (g_loop_on || was_up)) {  // (nobody to send to: nothing is encoded)
        static uint8_t msg[COOP_POSE_MAX_BYTES];
        size_t n = coop_pose_take(msg, sizeof msg);
        if (n) {
            const uint64_t gov = coop_pose_min_interval_ms(), base = 1000 / (uint64_t)hz - 2;  // (the budget: see coop_pose.c)
            next_send = now + (gov > base ? gov : base);
            if (g_loop_on) {
                if ((int)(rnd() % 100) >= g_loop_loss) {
                    float feet[3];
                    memcpy(feet, msg + 11, 12);  // (see the layout in coop_pose.c: byte 11 is feet)
                    // the offset is in the camera's frame: right, forward (the view matrix's rows are the camera's right, up and back axes in the world)
                    const float *V = (const float *)(uintptr_t)(MAIN_BASE + 0x5b30e78ull);
                    feet[0] += V[0] * g_loop[0] - V[8] * g_loop[1], feet[2] += V[2] * g_loop[0] - V[10] * g_loop[1];
                    memcpy(msg + 11, feet, 12);
                    coop_pose_receive(msg, n);
                }
            } else if (!coop_sshd_send_pose(msg, (int)n)) {
                // (not connected: the next pose is a keyframe with the layout, whenever the partner is there)
                coop_pose_request_key();
            }
        }
    }
    if (log_s > 0 && now >= next_log) {
        const double dt = next_log ? (double)(now - (next_log - (uint64_t)log_s * 1000)) / 1000.0 : (double)log_s;
        next_log = now + (uint64_t)log_s * 1000;
        CoopPoseStats s;
        coop_pose_stats(&s);
        CoopNetInfo ni;
        const bool have_net = coop_sshd_net_info(&ni);
        if (s.tx_msgs != prev_stats.tx_msgs || s.rx_msgs != prev_stats.rx_msgs) {
            fprintf(stderr,
                    "[pose] tx %.1f msg/s %.1f kbit/s (payload; %d keys, last %.0f B; %.1f kbit/s on the wire incl. headers) | rx %.1f msg/s %.1f kbit/s, dropped deltas %llu, bad %llu | "
                    "%u bones %u parts %u slots | replayed %.1f draws/frame | partner delay %.0f ms%s rtt %d ms | incomplete %llu\n",
                    (double)(s.tx_msgs - prev_stats.tx_msgs) / dt, (double)(s.tx_bytes - prev_stats.tx_bytes) * 8.0 / 1000.0 / dt, (int)(s.tx_keys - prev_stats.tx_keys),
                    (double)s.last_msg_bytes, have_net ? (double)(ni.tx_pose_bytes - prev_info.tx_pose_bytes) * 8.0 / 1000.0 / dt : 0.0,
                    (double)(s.rx_msgs - prev_stats.rx_msgs) / dt, (double)(s.rx_bytes - prev_stats.rx_bytes) * 8.0 / 1000.0 / dt, (unsigned long long)s.rx_dropped_delta,
                    (unsigned long long)s.rx_bad, s.nbones, s.nparts, s.nslots,
                    s.replayed_frames != prev_stats.replayed_frames ? (double)(s.replayed_draws - prev_stats.replayed_draws) / (double)(s.replayed_frames - prev_stats.replayed_frames) : 0.0,
                    (double)s.rx_delay_ms, have_net ? " +" : "", have_net ? ni.rtt_ms / 2 : 0, have_net ? (unsigned long long)ni.rx_pose_incomplete : 0ull);
            {   // how much of the time the partner was on screen (a lost link or a left world: not)
                static uint64_t prev_frames;
                LOG("[pose] partner drawn in %.0f%% of the last %llu frames\n", frames_total != prev_frames ? 100.0 * (double)(s.replayed_frames - prev_stats.replayed_frames) / (double)(frames_total - prev_frames) : 0.0,
                    (unsigned long long)(frames_total - prev_frames));
                prev_frames = frames_total;
            }
        }
        if (s.tx_msgs != prev_stats.tx_msgs)
            LOG("[pose] bones per message: %.0f unchanged, %.0f delta (mean step %.1f), %.0f absolute\n", (double)(s.bones_same - prev_stats.bones_same) / (double)(s.tx_msgs - prev_stats.tx_msgs),
                (double)(s.bones_delta - prev_stats.bones_delta) / (double)(s.tx_msgs - prev_stats.tx_msgs),
                s.bones_delta != prev_stats.bones_delta ? (double)(s.delta_mag - prev_stats.delta_mag) / (6.0 * (double)(s.bones_delta - prev_stats.bones_delta)) : 0.0,
                (double)(s.bones_abs - prev_stats.bones_abs) / (double)(s.tx_msgs - prev_stats.tx_msgs));
        if (s.diag[0] != prev_stats.diag[0])
            LOG("[pose] Link-shaped draws %llu: captured %llu, partner unmatched %llu | not his %llu, not near %llu, bad buffer %llu, no view %llu, no player %llu (per %.0f s)\n",
                (unsigned long long)(s.diag[COOP_POSE_DIAG_MASKED] - prev_stats.diag[COOP_POSE_DIAG_MASKED]), (unsigned long long)(s.diag[COOP_POSE_DIAG_CAPTURED] - prev_stats.diag[COOP_POSE_DIAG_CAPTURED]),
                (unsigned long long)(s.diag[COOP_POSE_DIAG_UNMATCHED] - prev_stats.diag[COOP_POSE_DIAG_UNMATCHED]), (unsigned long long)(s.diag[COOP_POSE_DIAG_NOT_HIS] - prev_stats.diag[COOP_POSE_DIAG_NOT_HIS]),
                (unsigned long long)(s.diag[COOP_POSE_DIAG_NOT_NEAR] - prev_stats.diag[COOP_POSE_DIAG_NOT_NEAR]), (unsigned long long)(s.diag[COOP_POSE_DIAG_BAD_BUFFER] - prev_stats.diag[COOP_POSE_DIAG_BAD_BUFFER]),
                (unsigned long long)(s.diag[COOP_POSE_DIAG_NO_VIEW] - prev_stats.diag[COOP_POSE_DIAG_NO_VIEW]), (unsigned long long)(s.diag[COOP_POSE_DIAG_NO_PLAYER] - prev_stats.diag[COOP_POSE_DIAG_NO_PLAYER]), dt);
        prev_stats = s;
        if (have_net) prev_info = ni;
    }
}
