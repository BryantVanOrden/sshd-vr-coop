/* plan_decide: what a locked plan means for one device (co-op host / join address, stream host, treadmill). No network, no files beyond plan_fix's. */
#include "../plan/plan_apply.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static void quiet(const char *l) { (void)l; }

static PlanDevice dev(uint64_t id, const char *name, int role, const char *addr) {
    PlanDevice d; memset(&d, 0, sizeof d);
    d.id = id; snprintf(d.name, sizeof d.name, "%s", name); d.role = role; d.online = true; snprintf(d.addr, sizeof d.addr, "%s", addr);
    return d;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    plan_set_logger(quiet);
    PlanHost h; memset(&h, 0, sizeof h);
    h.device_id = 0xA1; h.device_name = "PC"; h.role = PLAN_ROLE_COMPUTE; h.slots = 4; h.data_dir = "plan_apply_scratch";
    plan_set_host(&h);
    PlanDecision d;

    /* Alex (Link, PC, VR on his own Quest B1, KAT) hosts; Ana (Zelda, her phone C1, flat) joins */
    Plan p; plan_make_default(&p, 2);
    snprintf(p.p[0].name, PLAN_NAME, "Alex"); snprintf(p.p[1].name, PLAN_NAME, "Ana");
    p.p[0].vr = 1; p.p[0].headset_id = 0xB1; snprintf(p.p[0].headset_name, PLAN_NAME, "Quest B"); p.p[0].kat = 1; p.p[0].save_slot = 2;
    p.p[1].compute_id = 0xC1; snprintf(p.p[1].compute_name, PLAN_NAME, "Phone"); p.p[1].render = PLAN_RENDER_PHONE;
    plan_fix(&p);
    p.locked = true; p.id = 7;
    PlanDevice devs[3] = { dev(0xA1, "PC", PLAN_ROLE_COMPUTE, "this device"), dev(0xC1, "Phone", PLAN_ROLE_COMPUTE, "192.168.1.40"), dev(0xB1, "Quest B", PLAN_ROLE_HEADSET, "192.168.1.41") };

    CHECK(plan_decide(&p, devs, 3, 0xA1, &d));
    CHECK(d.active && d.player == 0 && d.character == PLAN_CHAR_LINK && d.vr && d.kat && d.save_slot == 2);
    CHECK(d.coop && d.coop_host && !d.coop_join[0] && d.stream_host && !strcmp(d.headset, "Quest B") && !d.problem);

    CHECK(plan_decide(&p, devs, 3, 0xC1, &d));
    CHECK(d.player == 1 && d.character == PLAN_CHAR_ZELDA && !d.vr && !d.kat && !d.stream_host && d.coop && !d.coop_host);
    /* the phone must reach the PC: the phone sees the PC by its LAN address */
    PlanDevice seen_by_phone[2] = { dev(0xC1, "Phone", PLAN_ROLE_COMPUTE, "this device"), dev(0xA1, "PC", PLAN_ROLE_COMPUTE, "192.168.1.20") };
    CHECK(plan_decide(&p, seen_by_phone, 2, 0xC1, &d) && d.coop && !d.coop_host && !strcmp(d.coop_join, "192.168.1.20") && !d.problem);
    CHECK(plan_decide(&p, seen_by_phone, 2, 0xC1, &d) && !strcmp(d.coop_host_name, p.p[0].name));   /* (the joiner's folder for that host's world) */
    CHECK(plan_device_id_for("Quest 3S") == plan_device_id_for("Quest 3S") && plan_device_id_for("Quest 3S") != plan_device_id_for("Quest 3") && plan_device_id_for("x"));
    CHECK(plan_decide(&p, NULL, 0, 0xC1, &d) && d.coop && !d.coop_join[0] && d.problem && strstr(d.note, "waiting to hear PC"));

    /* Alex's Quest B1 (rendered by the PC A1): a stream client of the PC, motion controls when its input is the headset */
    PlanDevice seen_by_quest[2] = { dev(0xB1, "Quest B", PLAN_ROLE_HEADSET, "this device"), dev(0xA1, "PC", PLAN_ROLE_COMPUTE, "192.168.1.20") };
    Plan pq = p; pq.p[0].input = PLAN_IN_HEADSET;
    CHECK(plan_decide(&pq, seen_by_quest, 2, 0xB1, &d) && d.active && d.stream_client && d.player == 0 && !strcmp(d.stream_addr, "192.168.1.20"));
    CHECK(d.motion && !d.stream_host && !d.coop);   /* (the PC runs Alex's game and its co-op; the headset only shows it) */
    CHECK(plan_decide(&pq, devs, 3, 0xA1, &d) && d.stream_host && d.motion);
    CHECK(plan_decide(&pq, NULL, 0, 0xB1, &d) && d.stream_client && !d.stream_addr[0]);   /* (presence finds the PC) */

    /* a device with no player, an unlocked plan */
    CHECK(!plan_decide(&p, devs, 3, 0xEE, &d) && !d.active);
    Plan u = p; u.locked = false;
    CHECK(!plan_decide(&u, devs, 3, 0xA1, &d) && !d.active);

    /* standalone headset: the Quest runs its own game (compute_id 0); its player joins the PC's world */
    Plan s = p; s.p[1].compute_id = 0; s.p[1].render = PLAN_RENDER_HEADSET; s.p[1].vr = 1; s.p[1].input = PLAN_IN_HEADSET; s.p[1].headset_id = 0xB2; snprintf(s.p[1].headset_name, PLAN_NAME, "Quest Z");
    s.locked = true; s.id = 8;
    PlanDevice seen_by_q[2] = { dev(0xB2, "Quest Z", PLAN_ROLE_HEADSET, "this device"), dev(0xA1, "PC", PLAN_ROLE_COMPUTE, "10.0.0.5") };
    CHECK(plan_decide(&s, seen_by_q, 2, 0xB2, &d) && d.player == 1 && d.coop && !d.coop_host && !strcmp(d.coop_join, "10.0.0.5") && !d.stream_host);

    /* solo plan: no co-op, flat */
    Plan solo; plan_make_default(&solo, 1); solo.locked = true; solo.id = 9;
    CHECK(plan_decide(&solo, NULL, 0, 0xA1, &d) && !d.coop && !d.stream_host && !d.kat && strstr(d.note, "solo"));

    /* two players on one device: reported */
    Plan two; plan_make_default(&two, 2); two.locked = true; two.id = 10;
    CHECK(plan_decide(&two, NULL, 0, 0xA1, &d) && d.problem && strstr(d.note, "2 players"));

    printf("test_plan_apply: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
