/* A partner that dies without a BYE (killed process): the other side must say "lost" within LIVE_NS (5 s), keep trying (guest) or keep the slot
 * (host), and reconnect when the partner is back. Two CoopNets in one process on 127.0.0.1, ports 47810-47813. Usage: test_coop_loss */
#include "../coop/coop_net.h"
#include "../stream/net_shim.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define LOOP 0x7f000001u
#define WAIT(cond, ms) ({ int ok_ = 0; for (int t_ = 0; t_ < (ms) / 20 && !ok_; t_++) { if (cond) ok_ = 1; else ns_sleep_ms(20); } ok_ || (cond); })

static uint32_t g_stale_ms;
static CoopNet *mk(const char *name, int role, int pres, int guest_port, uint64_t id) {
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id, c.role = (uint8_t)role, c.bind_ip = LOOP, c.presence_port = (uint16_t)pres, c.guest_port = (uint16_t)guest_port, c.no_broadcast = true, c.state_stale_ms = g_stale_ms;
    snprintf(c.name, sizeof c.name, "%s", name), snprintf(c.model, sizeof c.model, "TestPC");
    return coop_net_create(&c);
}
static int state(CoopNet *n) { CoopNetInfo i; coop_net_info(n, &i); return i.state; }
static bool up(CoopNet *n) { CoopNetInfo i; coop_net_info(n, &i); return i.partner_up; }
static int count(CoopNet *n, int kind) {
    CoopNotice x;
    int c = 0;
    while (coop_net_next_notice(n, &x)) c += x.kind == kind;
    return c;
}
static bool connect_pair(CoopNet *h, CoopNet *g, int port) {
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = port, hc.lan_only = true;
    if (!coop_net_host(h, &hc)) return false;
    char addr[32];
    snprintf(addr, sizeof addr, "127.0.0.1:%d", port);
    if (!coop_net_join(g, addr, "")) return false;
    return WAIT(up(h) && up(g), 5000);
}

static void test_host_killed(void) {
    CoopNet *H = mk("Host", COOP_ROLE_LINK, 47810, 0, 0xA1), *G = mk("Guest", COOP_ROLE_ZELDA, 47811, 47812, 0xB2);
    CHECK(H && G && connect_pair(H, G, 47813));
    uint8_t w[8] = {1};
    for (int i = 0; i < 20; i++) coop_net_send_state(H, w, 8), coop_net_send_state(G, w, 8), ns_sleep_ms(20);
    count(G, -1);
    coop_net_test_drop(H);                      /* killed: no BYE */
    CHECK(WAIT(state(G) == COOP_S_LOST && !up(G), 7000));
    CHECK(count(G, COOP_N_HOST_LOST) == 1);
    ns_sleep_ms(2500);
    CHECK(state(G) == COOP_S_LOST && !up(G));   /* still lost, still trying; never "connected" again by itself */
    CHECK(!coop_net_send_state(G, w, 8));
    /* a new host (same port, new session) is joined by the lost guest's retries */
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = 47813, hc.lan_only = true;
    CHECK(coop_net_host(H, &hc));
    CHECK(WAIT(up(H) && up(G) && state(G) == COOP_S_CONNECTED, 6000));
    CHECK(count(G, COOP_N_HOST_BACK) == 1);
    coop_net_destroy(H), coop_net_destroy(G);
}

static void test_guest_killed(void) {
    CoopNet *H = mk("Host", COOP_ROLE_LINK, 47810, 0, 0xA1), *G = mk("Guest", COOP_ROLE_ZELDA, 47811, 47812, 0xB2);
    CHECK(H && G && connect_pair(H, G, 47813));
    count(H, -1);
    coop_net_test_drop(G);
    CHECK(WAIT(state(H) == COOP_S_LOST && !up(H), 7000));
    CHECK(count(H, COOP_N_GUEST_LOST) == 1);
    /* the guest comes back: the slot is still the same guest's */
    char addr[32] = "127.0.0.1:47813";
    CHECK(coop_net_join(G, addr, ""));
    CHECK(WAIT(up(H) && up(G), 6000));
    coop_net_destroy(H), coop_net_destroy(G);
}

/* The half-dead partner: its transport thread still pings and acks, but its game sends no player state any more (a phone report: "connected"
 * 80 s after the host was killed, partner body gone after 3 s, no Lost notice). Both roles. */
static void pump_states(CoopNet *a, CoopNet *b, int ms, bool a_sends) {
    uint8_t w[8] = {1};
    for (int t = 0; t < ms / 20; t++) { if (a_sends) coop_net_send_state(a, w, 8); coop_net_send_state(b, w, 8); ns_sleep_ms(20); }
}
static void test_frozen(bool host_frozen) {
    g_stale_ms = 1500;
    CoopNet *H = mk("Host", COOP_ROLE_LINK, 47810, 0, 0xA1), *G = mk("Guest", COOP_ROLE_ZELDA, 47811, 47812, 0xB2);
    CHECK(H && G && connect_pair(H, G, 47813));
    pump_states(H, G, 400, true);
    count(H, -1), count(G, -1);
    CoopNet *frozen = host_frozen ? H : G, *watcher = host_frozen ? G : H;
    int lost_kind = host_frozen ? COOP_N_HOST_LOST : COOP_N_GUEST_LOST, back_kind = host_frozen ? COOP_N_HOST_BACK : COOP_N_GUEST_BACK;
    uint8_t w[8] = {1};
    for (int t = 0; t < 125; t++) { coop_net_send_state(watcher, w, 8); ns_sleep_ms(20); }   /* 2.5 s: the frozen side says nothing but pongs */
    CHECK(state(watcher) == COOP_S_LOST && !up(watcher));
    CHECK(count(watcher, lost_kind) == 1);
    for (int t = 0; t < 100; t++) { coop_net_send_state(watcher, w, 8); ns_sleep_ms(20); }
    CHECK(state(watcher) == COOP_S_LOST && !up(watcher));   /* pings / welcomes alone never bring it back */
    pump_states(frozen, watcher, 600, true);                /* the game wakes up */
    CHECK(WAIT(up(watcher) && up(frozen), 3000));
    CHECK(count(watcher, back_kind) == 1);
    coop_net_destroy(H), coop_net_destroy(G);
    g_stale_ms = 0;
}

int main(void) {
    test_frozen(true);
    test_frozen(false);
    test_host_killed();
    test_guest_killed();
    printf("%s: test_coop_loss (%d checks, %d failed)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
