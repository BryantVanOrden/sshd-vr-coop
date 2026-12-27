/* fake_peer.c - a stand-in for the second player while only ONE game may run on the PC: joins a running game's co-op session (127.0.0.1:47800 by default)
 * as Zelda, sends a moving fake state at 30 Hz (a circle in stage F000) and prints what it receives from the game (Link's real position, stage, facing).
 *   fake_peer [host=127.0.0.1] [seconds=300] [role=zelda|link] [orbit=500] [other_stage_after_s=0]     (the game: LARECOMP_COOP=host LARECOMP_COOP_BIND=127.0.0.1)
 * Once the game's first state arrives, the fake partner walks a circle of `orbit` units around the game's Link IN HIS STAGE (so the radar in the game shows
 * her moving around him); before that it circles a fixed point in F000. With other_stage_after_s > 0 she switches to stage "D100" after that many seconds
 * (the radar then shows a "in D100" text instead of a dot).
 * Retries the join every 3 s until the game's session is up. Exit: 0 = states came back and decode, 2 = connected but none came, 3 = never connected.
 * Not part of the unit tests' pass / fail (it needs a running game); run_tests.sh only checks that it compiles. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../coop/coop_net.h"
#include "../coop/sshd_wire.h"
#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

int main(int argc, char **argv) {
    const char *host = argc > 1 ? argv[1] : "127.0.0.1";
    int seconds = argc > 2 ? atoi(argv[2]) : 300;
    int zelda = !(argc > 3 && !strcmp(argv[3], "link"));
    float orbit = argc > 4 ? (float)atof(argv[4]) : 500.0f;
    int other_after = argc > 5 ? atoi(argv[5]) : 0;
    float link_pos[3] = {1000.0f, 50.0f, 2000.0f};
    char link_stage[SSHD_STAGE_LEN] = "F000";
    int have_link = 0;
    CoopNetCfg cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.name, sizeof cfg.name, "%s", zelda ? "FakeZelda" : "FakeLink");
    snprintf(cfg.model, sizeof cfg.model, "test");
    cfg.role = zelda ? COOP_ROLE_ZELDA : COOP_ROLE_LINK;
    cfg.no_broadcast = true;
    cfg.bind_ip = 0x7F000001u;
    CoopNet *n = coop_net_create(&cfg);
    if (!n) { printf("cannot create the transport\n"); return 3; }
    uint64_t t0 = coop_net_now_ns(), last_join = 0, last_print = 0;
    long received = 0, decoded = 0, moved = 0;
    float first[3] = {0, 0, 0}, lastp[3] = {0, 0, 0};
    int have_first = 0, connected_once = 0;
    uint32_t last_seq = 0, frame = 0;
    while ((coop_net_now_ns() - t0) / 1000000000ull < (uint64_t)seconds) {
        uint64_t now = coop_net_now_ns();
        CoopNetInfo info;
        coop_net_info(n, &info);
        if (info.state == COOP_S_CONNECTED) connected_once = 1;
        if ((info.state == COOP_S_OFF || info.state == COOP_S_REFUSED || info.state == COOP_S_JOINING || info.state == COOP_S_LOST) && now - last_join > 3000000000ull) {
            last_join = now;
            printf("[%3.0fs] joining %s ... (state %d)\n", (now - t0) / 1e9, host, info.state);
            fflush(stdout);
            coop_net_join(n, host, "");
        }
        if (info.state == COOP_S_CONNECTED) {
            float a = (float)((now - t0) / 1e9) * 0.8f;
            SshdPlayerState s;
            memset(&s, 0, sizeof s);
            s.role = (uint8_t)info.my_role;
            s.frame = frame++;
            memcpy(s.stage, link_stage, SSHD_STAGE_LEN);
            if (other_after > 0 && (now - t0) / 1000000000ull >= (uint64_t)other_after) memset(s.stage, 0, sizeof s.stage), memcpy(s.stage, "D100", 4);
            s.room = 0, s.layer = 0;
            s.pos[0] = link_pos[0] + orbit * cosf(a), s.pos[1] = link_pos[1], s.pos[2] = link_pos[2] + orbit * sinf(a);
            float yw = atan2f(-sinf(a), cosf(a));  /* facing along her velocity (forward = (sin yaw, cos yaw)); -pi..pi */
            s.yaw = yw, s.angle_y = sshd_rad_to_angle(yw);
            s.vel[0] = -0.8f * orbit * sinf(a), s.vel[2] = 0.8f * orbit * cosf(a);
            s.health = 12, s.max_health = 12;
            uint8_t buf[SSHD_WIRE_SIZE];
            sshd_wire_encode(&s, buf);
            coop_net_send_state(n, buf, sizeof buf);
            uint8_t rx[COOP_STATE_MAX];
            int len = 0;
            uint32_t seq = 0;
            double age = 0;
            if (coop_net_get_state(n, rx, sizeof rx, &len, &seq, &age) && seq != last_seq) {
                last_seq = seq;
                received++;
                SshdPlayerState r;
                if (sshd_wire_decode(rx, len, &r)) {
                    decoded++;
                    if (!(r.sanitized & SSHD_SAN_POS)) memcpy(link_pos, r.pos, sizeof link_pos), have_link = 1;
                    if (r.stage[0]) memcpy(link_stage, r.stage, SSHD_STAGE_LEN);
                    if (!have_first) memcpy(first, r.pos, sizeof first), have_first = 1;
                    if (fabsf(r.pos[0] - lastp[0]) + fabsf(r.pos[1] - lastp[1]) + fabsf(r.pos[2] - lastp[2]) > 0.01f) moved++;
                    memcpy(lastp, r.pos, sizeof lastp);
                    if (now - last_print > 1000000000ull) {
                        last_print = now;
                        printf("[%3.0fs] from the game: %s at %.2f %.2f %.2f in %s room %d, facing %.2f rad, vel %.1f %.1f %.1f, hp %u/%u, frame %u, rtt %d ms (rx %ld)\n",
                               (now - t0) / 1e9, r.role == SSHD_ROLE_ZELDA ? "Zelda" : "Link", r.pos[0], r.pos[1], r.pos[2], r.stage[0] ? r.stage : "?", r.room, r.yaw,
                               r.vel[0], r.vel[1], r.vel[2], r.health, r.max_health, r.frame, info.rtt_ms, received);
                        fflush(stdout);
                    }
                } else { printf("[%3.0fs] undecodable state, %d bytes\n", (now - t0) / 1e9, len); }
            }
        }
        SLEEP_MS(33);
    }
    printf("done: connected %s, received %ld, decoded %ld, position changed in %ld of them; first %.2f %.2f %.2f last %.2f %.2f %.2f\n", connected_once ? "yes" : "no",
           received, decoded, moved, first[0], first[1], first[2], lastp[0], lastp[1], lastp[2]);
    coop_net_leave(n);
    coop_net_destroy(n);
    (void)have_link;
    return !connected_once ? 3 : decoded > 0 ? 0 : 2;
}
