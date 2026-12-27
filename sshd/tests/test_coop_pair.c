/* "Play together": the election and the state machine with invented states (no network), then two real drivers in one process on 127.0.0.1
 * (presence 47807 / 47808, room 47806, guest 47809): the first one in a world opens a pair room by itself, the other is asked once, joins, and
 * the second time (trusted) joins without a question. Usage: test_coop_pair */
#include "../coop/coop_net.h"
#include "../coop/coop_pair.h"
#include "../coop/coop_pair_core.h"
#include "../stream/net_shim.h"

#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define LOOP 0x7f000001u
#define SEC 1000000000ull

/* ---------------------------------------------------------------- the core */
static void test_election(void) {
    int pairs = 0;
    for (int fa = 0; fa < 64; fa++)
        for (int fb = 0; fb < 64; fb++)
            for (int ida = 1; ida <= 2; ida++) {
                CoopPairWho a = {(uint64_t)ida, (uint8_t)fa}, b = {3 - (uint64_t)ida, (uint8_t)fb};
                bool x = coop_pair_outranks(a, b), y = coop_pair_outranks(b, a);
                CHECK(x != y);   /* a strict total order: exactly one wins */
                pairs++;
            }
    /* transitivity over a sample */
    for (int fa = 0; fa < 64; fa += 5)
        for (int fb = 0; fb < 64; fb += 7)
            for (int fc = 0; fc < 64; fc += 3) {
                CoopPairWho a = {10, (uint8_t)fa}, b = {20, (uint8_t)fb}, c = {30, (uint8_t)fc};
                if (coop_pair_outranks(a, b) && coop_pair_outranks(b, c)) CHECK(coop_pair_outranks(a, c));
            }
    CoopPairWho usual = {9, COOP_PRES_USUALLY_HOST}, world = {1, COOP_PRES_IN_WORLD | COOP_PRES_HOSTING}, guest = {5, COOP_PRES_IN_WORLD | COOP_PRES_HAS_GUEST};
    CHECK(coop_pair_outranks(guest, usual) && coop_pair_outranks(usual, world));   /* rules 1, 2 */
    CHECK(pairs == 64 * 64 * 2);
}

static CoopPeer mkpeer(uint64_t id, uint8_t flags, uint32_t room, uint16_t port) {
    CoopPeer p;
    memset(&p, 0, sizeof p);
    p.device_id = id, p.flags = flags, p.version = COOP_PROTOCOL, p.room_id = room, p.port = port, p.age_s = 0.5;
    snprintf(p.name, sizeof p.name, "Peer%d", (int)id), snprintf(p.addr, sizeof p.addr, "192.168.1.%d", (int)id);
    return p;
}

static void test_core(void) {
    CoopPair st;
    coop_pair_init(&st);
    CoopPairIn in;
    CoopPairOut out;
    memset(&in, 0, sizeof in);
    in.enabled = true, in.can_act = true, in.my_id = 100, in.auto_trusted = true, in.version = COOP_PROTOCOL;
    uint64_t t = 10 * SEC;
    in.now_ns = t;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_NONE && st.view.status == PAIR_S_SEARCHING);
    in.in_world = true;                                /* a world is up: wait 1.5 s, then host */
    in.now_ns = t += SEC / 10;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_NONE);
    in.now_ns = t += 2 * SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_HOST);
    coop_pair_acted(&st, &in, &out, true);
    in.net_on = true, in.net_host = true;
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(st.view.status == PAIR_S_HOSTING);
    in.has_guest = true;
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(st.view.status == PAIR_S_HOSTING_UP && out.notice == PAIR_N_PARTNER_JOINED);

    /* a stranger's hosting room: a question; "Not now" makes it quiet; "Join" joins and trusts */
    coop_pair_init(&st);
    CoopPeer room = mkpeer(7, COOP_PRES_HOSTING | COOP_PRES_IN_WORLD, 55, 47800);
    memset(&in, 0, sizeof in);
    in.enabled = in.can_act = in.auto_trusted = true, in.my_id = 100, in.version = COOP_PROTOCOL, in.peers = &room, in.npeers = 1, in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_NONE && st.view.status == PAIR_S_ASK && st.view.prompt);
    coop_pair_answer(&st, &room, false);
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_NONE && st.view.status == PAIR_S_CAN_JOIN);
    coop_pair_answer(&st, &room, true);
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_JOIN && out.peer == 0 && out.trust);
    /* a room of another protocol is never joined: "update" */
    coop_pair_init(&st);
    room.version = COOP_PROTOCOL + 1;
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_NONE && st.view.status == PAIR_S_UPDATE && out.notice == PAIR_N_UPDATE);
    /* trusted: no question */
    coop_pair_init(&st);
    room.version = COOP_PROTOCOL;
    uint64_t tr[1] = {7};
    in.trusted = tr, in.ntrusted = 1;
    in.now_ns = t += SEC;
    coop_pair_step(&st, &in, &out);
    CHECK(out.act == PAIR_ACT_JOIN && out.notice == PAIR_N_JOINING && !out.trust);
}

/* ---------------------------------------------------------------- two drivers */
typedef struct {
    CoopNet *n;
    CoopPairDriver *d;
    bool in_world;
    int notices[8], trusted_n;
    uint64_t trusted[4];
    int answered;
} Dev;

static bool game_up(void *u) { (void)u; return true; }
static bool in_world(void *u) { return ((Dev *)u)->in_world; }
static void notice(void *u, int k, const char *name) { Dev *d = u; if (k >= 0 && k < 8) d->notices[k]++; }
static void trusted_changed(void *u, const uint64_t *ids, int n) { Dev *d = u; d->trusted_n = n; for (int i = 0; i < n && i < 4; i++) d->trusted[i] = ids[i]; }

static void mkdev(Dev *d, const char *name, int role, int pres, const char *pres_to, int guest_port, uint64_t id, bool world, const uint64_t *trusted, int ntrusted) {
    memset(d, 0, sizeof *d);
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id, c.role = (uint8_t)role, c.bind_ip = LOOP, c.presence_port = (uint16_t)pres, c.guest_port = (uint16_t)guest_port, c.no_broadcast = true;
    snprintf(c.name, sizeof c.name, "%s", name), snprintf(c.model, sizeof c.model, "TestPC");
    snprintf(c.presence_to[0], sizeof c.presence_to[0], "%s", pres_to);
    d->n = coop_net_create(&c);
    d->in_world = world;
    CoopPairCfg p;
    memset(&p, 0, sizeof p);
    p.enabled = true, p.auto_trusted = true, p.session_port = 47806, p.role = (uint8_t)role;
    snprintf(p.name, sizeof p.name, "%s", name), snprintf(p.model, sizeof p.model, "TestPC");
    for (int i = 0; i < ntrusted; i++) p.trusted[i] = trusted[i];
    p.ntrusted = ntrusted;
    p.hooks.user = d, p.hooks.game_up = game_up, p.hooks.in_world = in_world, p.hooks.notice = notice, p.hooks.trusted_changed = trusted_changed;
    d->d = coop_pair_driver_create(d->n, &p);
}
static void tick2(Dev *a, Dev *b, int ms) {
    for (int t = 0; t < ms / 100; t++) {
        coop_pair_driver_tick(a->d), coop_pair_driver_tick(b->d);
        ns_sleep_ms(100);
    }
}
static int status(Dev *d) { CoopPairView v; coop_pair_driver_view(d->d, &v, NULL, NULL); return v.status; }

static void test_live(void) {
    Dev A, B;
    mkdev(&A, "Alex", COOP_ROLE_LINK, 47807, "127.0.0.1:47808", 0, 0xA100, true, NULL, 0);
    mkdev(&B, "Sam", COOP_ROLE_ZELDA, 47808, "127.0.0.1:47807", 47809, 0xB200, false, NULL, 0);
    CHECK(A.n && B.n && A.d && B.d);
    bool asked = false;
    for (int t = 0; t < 120 && !asked; t++) {   /* up to 12 s */
        tick2(&A, &B, 100);
        asked = status(&B) == PAIR_S_ASK;
    }
    CHECK(asked && status(&A) == PAIR_S_HOSTING);
    CoopNetInfo ia, ib;
    coop_net_info(A.n, &ia);
    CHECK(ia.host && ia.state == COOP_S_HOSTING && ia.port == 47806);
    CoopPairView v;
    CoopPeer partner;
    bool valid;
    coop_pair_driver_view(B.d, &v, &partner, &valid);
    CHECK(valid && !strcmp(partner.name, "Alex") && partner.role == COOP_ROLE_LINK && v.prompt);
    coop_pair_driver_answer(B.d, true);            /* "Join" */
    bool joined = false;
    for (int t = 0; t < 60 && !joined; t++) {
        tick2(&A, &B, 100);
        joined = status(&B) == PAIR_S_GUEST && status(&A) == PAIR_S_HOSTING_UP;
    }
    CHECK(joined);
    coop_net_info(B.n, &ib), coop_net_info(A.n, &ia);
    CHECK(ib.state == COOP_S_CONNECTED && ib.my_role == COOP_ROLE_ZELDA && ia.partner_up && ia.partner_role == COOP_ROLE_ZELDA);
    CHECK(B.trusted_n == 1 && B.trusted[0] == 0xA100);   /* "Join" trusted the partner */
    CHECK(A.notices[PAIR_N_PARTNER_JOINED] == 1 && B.notices[PAIR_N_JOINING] == 1);
    uint8_t w[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(coop_net_send_state(A.n, w, sizeof w) && coop_net_send_state(B.n, w, sizeof w));
    /* the partner leaves on purpose: the room stays open, and B is not pulled back by itself */
    coop_net_leave(B.n);
    coop_pair_driver_left(B.d);
    tick2(&A, &B, 3500);
    coop_net_info(A.n, &ia);
    CHECK(!ia.partner_up && status(&A) == PAIR_S_HOSTING && status(&B) != PAIR_S_GUEST && status(&B) != PAIR_S_JOINING);
    coop_pair_driver_destroy(A.d), coop_pair_driver_destroy(B.d);
    coop_net_destroy(A.n), coop_net_destroy(B.n);

    /* second time: B trusts A: it joins by itself, no question */
    uint64_t tr[1] = {0xA100};
    mkdev(&A, "Alex", COOP_ROLE_LINK, 47807, "127.0.0.1:47808", 0, 0xA100, true, NULL, 0);
    mkdev(&B, "Sam", COOP_ROLE_ZELDA, 47808, "127.0.0.1:47807", 47809, 0xB200, false, tr, 1);
    bool asked2 = false;
    joined = false;
    for (int t = 0; t < 140 && !joined; t++) {
        tick2(&A, &B, 100);
        asked2 |= status(&B) == PAIR_S_ASK;
        joined = status(&B) == PAIR_S_GUEST && status(&A) == PAIR_S_HOSTING_UP;
    }
    CHECK(joined && !asked2);
    coop_pair_driver_destroy(A.d), coop_pair_driver_destroy(B.d);
    coop_net_destroy(A.n), coop_net_destroy(B.n);
}

int main(void) {
    test_election();
    test_core();
    test_live();
    printf("%s: test_coop_pair (%d checks, %d failed)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
