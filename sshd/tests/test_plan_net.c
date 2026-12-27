/* plan_net between two real UDP sockets on 127.0.0.1: two processes (the plan module has one state per process), "a" on port 47831 and "b" on 47832, each
 * with the other as an explicit peer (no LAN broadcast). a plans a session with b's headset and locks it; b must learn it, hear a in plan_net_devices, take the
 * plan (a is trusted), and then follow the unlock. Also: a plan datagram of the sister Breath of the Wild project ("SWPL1") on b's port is ignored. Usage: test_plan_net a|b <scratch dir> */
#include "../plan/plan.h"
#include "../plan/plan_apply.h"
#include "../stream/net_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static void quiet(const char *l) { (void)l; }
static bool trust_all(void *ctx, uint64_t id) { (void)ctx; (void)id; return true; }

static bool wait_for(bool (*cond)(void), int ms) {
    for (int t = 0; t < ms; t += 50) { if (cond()) return true; ns_sleep_ms(50); }
    return cond();
}
static bool heard_other(void) { PlanDevice d[8]; int n = plan_net_devices(d, 8); for (int i = 0; i < n; i++) if (!d[i].me && d[i].online) return true; return false; }
static bool have_locked(void) { Plan p; plan_get(&p); return p.locked && p.id; }
static bool have_unlocked_v(void) { Plan p; plan_get(&p); return !p.locked && p.version >= 2; }

int main(int argc, char **argv) {
    int is_a = argc > 1 && argv[1][0] == 'a';
    const char *root = argc > 2 ? argv[2] : "plannet_scratch";
    char dir[600];
    snprintf(dir, sizeof dir, "%s/%c", root, is_a ? 'a' : 'b');
    ns_init();
    plan_set_logger(quiet);
    PlanHost h; memset(&h, 0, sizeof h);
    h.device_id = is_a ? 0xA1 : 0xB1; h.device_name = is_a ? "PC" : "Quest"; h.role = is_a ? PLAN_ROLE_COMPUTE : PLAN_ROLE_HEADSET; h.slots = is_a ? 4 : 1; h.data_dir = dir;
    h.is_trusted = trust_all;
    plan_set_host(&h);
    plan_net_set_port(is_a ? 47831 : 47832);
    plan_net_loopback_only(true);
    plan_net_add_peer("127.0.0.1", is_a ? 47832 : 47831);
    plan_start();
    CHECK(wait_for(heard_other, 40000));   /* (long: on a busy PC the other process has started more than 10 s late) */
    PlanDevice d[8];
    int n = plan_net_devices(d, 8);
    CHECK(n >= 2 && d[0].me && !strcmp(d[1].name, is_a ? "Quest" : "PC") && d[1].id == (is_a ? 0xB1u : 0xA1u));
    CHECK(d[1].role == (is_a ? PLAN_ROLE_HEADSET : PLAN_ROLE_COMPUTE));

    if (is_a) {
        Plan p;
        plan_make_default(&p, 2);
        snprintf(p.p[0].name, PLAN_NAME, "Ana"); snprintf(p.p[1].name, PLAN_NAME, "Alex");
        p.p[0].vr = 1; p.p[0].headset_id = 0xB1; snprintf(p.p[0].headset_name, PLAN_NAME, "Quest"); p.p[0].kat = 1;
        plan_fix(&p);
        plan_edit(&p);
        CHECK(plan_lock());
        for (int t = 0; t < 6000; t += 100) ns_sleep_ms(100);   /* stay up while b takes it, and then unlock */
        plan_unlock();
        for (int t = 0; t < 4000; t += 100) ns_sleep_ms(100);
        /* phase 2 (the planner's decisions): Ana flat on this PC hosts, Alex is VR standalone on b's headset and must join us */
        Plan q;
        plan_make_default(&q, 2);
        snprintf(q.p[0].name, PLAN_NAME, "Ana"); q.p[0].character = PLAN_CHAR_ZELDA;
        snprintf(q.p[1].name, PLAN_NAME, "Alex"); q.p[1].character = PLAN_CHAR_LINK;
        q.p[1].vr = 1; q.p[1].render = PLAN_RENDER_HEADSET; q.p[1].input = PLAN_IN_HEADSET; q.p[1].headset_id = 0xB1; snprintf(q.p[1].headset_name, PLAN_NAME, "Quest"); q.p[1].kat = 1;
        q.p[1].compute_id = 0; q.p[1].slot = 1; q.host[0] = 0;
        plan_fix(&q);
        plan_edit(&q);
        CHECK(plan_lock());
        PlanDevice dv[8];
        int nd = plan_net_devices(dv, 8);
        PlanDecision dd;
        plan_get(&q);
        CHECK(plan_decide(&q, dv, nd, 0xA1, &dd) && dd.player == 0 && dd.coop && dd.coop_host && !dd.stream_host && dd.character == PLAN_CHAR_ZELDA);
        printf("a decides: %s\n", dd.note);
        for (int t = 0; t < 5000; t += 100) ns_sleep_ms(100);
    } else {
        /* a plan datagram of the sister project on our port must not be taken */
        ns_sock raw = ns_udp(47835, 0);
        const char *bad = "SWPL1\tP\nswplan 1\nid=00000000000000ff\nname=BotW\nversion=9\nstamp=4000000000\nlocked=1\nsender=00000000000000ee\nsender_name=BotWPC\nplayers=1\n"
                          "p=Link|0|0|h|0|00000000000000b1|Quest|0000000000000000||0|0\nhost=0,-1,-1,-1\n";
        struct sockaddr_in to = ns_addr(0x7f000001u, 47832);
        ns_send(raw, (const uint8_t *)bad, (int)strlen(bad), &to);
        CHECK(wait_for(have_locked, 12000));
        Plan p;
        plan_get(&p);
        CHECK(p.locked && p.nplayers == 2 && !strcmp(p.p[0].name, "Ana") && p.p[0].vr == 1 && p.p[0].kat == 1 && p.p[0].headset_id == 0xB1 && p.id != 0xff);
        CHECK(p.sender_id == 0xA1 && !strcmp(p.sender_name, "PC"));
        char note[240];
        CHECK(plan_notice_get(note, sizeof note) && strstr(note, "you are Ana"));
        int ch, vr, sl, kat;
        CHECK(plan_my_look(&ch, &vr, &sl, &kat) && vr == 1 && kat == 1);
        CHECK(wait_for(have_unlocked_v, 12000));
        /* phase 2: the new locked plan arrives; this headset is Alex, standalone VR with the treadmill, joining a's world at a's address */
        CHECK(wait_for(have_locked, 12000));
        plan_get(&p);
        PlanDevice dv[8];
        int nd = plan_net_devices(dv, 8);
        PlanDecision dd;
        CHECK(plan_decide(&p, dv, nd, 0xB1, &dd));
        CHECK(dd.active && dd.player == 1 && dd.character == PLAN_CHAR_LINK && dd.vr && dd.kat && dd.coop && !dd.coop_host && !dd.stream_host);
        CHECK(!strcmp(dd.coop_join, "127.0.0.1") && !dd.problem);
        printf("b decides: %s; join %s\n", dd.note, dd.coop_join);
        ns_close(raw);
    }
    plan_stop();
    printf("test_plan_net %c: %d checks, %d failed\n", is_a ? 'a' : 'b', checks, fails);
    return fails ? 1 : 0;
}
