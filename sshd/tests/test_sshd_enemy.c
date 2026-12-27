/* test_sshd_enemy.c - the pure enemy-sharing logic (sshd/coop/sshd_enemy.[ch]): keys, the ownership rules (races included), the wire messages with hostile input,
 * playback blending; and the aux channel over real UDP on 127.0.0.1 (ports 47814-47817). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../coop/coop_net.h"
#include "../coop/sshd_enemy.h"
#include "../stream/net_shim.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void test_keys(void) {
    float p[3] = {100.0f, 20.0f, -300.0f}, q[3] = {100.0f, 20.0f, -300.0f};
    uint32_t a = sshd_enemy_key(0x17e, 1, 0x35, 0xff5ffff1u, p);
    CHECK(a && a == sshd_enemy_key(0x17e, 1, 0x35, 0xff5ffff1u, q));      /* the same placement on both devices: the same key */
    CHECK(a != sshd_enemy_key(0x17f, 1, 0x35, 0xff5ffff1u, p));           /* profile */
    CHECK(a != sshd_enemy_key(0x17e, 2, 0x35, 0xff5ffff1u, p));           /* room */
    CHECK(a != sshd_enemy_key(0x17e, 1, 0x36, 0xff5ffff1u, p));           /* placement id */
    CHECK(a != sshd_enemy_key(0x17e, 1, 0x35, 0xff5ffff0u, p));           /* params2 */
    q[0] = 100.0f + 200.0f;
    CHECK(a != sshd_enemy_key(0x17e, 1, 0x35, 0xff5ffff1u, q));           /* another spawn cell */
    q[0] = 100.0f + 1.0f;                                                 /* a metre-ish of drift stays in the cell */
    CHECK(a == sshd_enemy_key(0x17e, 1, 0x35, 0xff5ffff1u, q));
    float bad[3] = {NAN, INFINITY, 1e30f};
    CHECK(sshd_enemy_key(1, 0, 0xffff, 0, bad) != 0);                     /* never 0 (= no key), never a crash */
    CHECK(sshd_enemy_stage_hash("F000") != sshd_enemy_stage_hash("F001r"));
    CHECK(sshd_enemy_stage_hash("F000") == sshd_enemy_stage_hash("F000"));
}

static void test_ownership(void) {
    SshdEnemyOwn host_view = sshd_enemy_own_initial(), guest_view = sshd_enemy_own_initial();
    CHECK(host_view.owner == 0 && host_view.epoch == 0);
    /* the host hands the enemy over because the guest is nearer */
    SshdEnemyOwn m = sshd_enemy_own_next(&host_view, 1, SSHD_OWN_NEAR);
    CHECK(sshd_enemy_own_apply(&host_view, &m) && sshd_enemy_own_apply(&guest_view, &m));
    CHECK(host_view.owner == 1 && guest_view.owner == 1 && host_view.epoch == 1);
    CHECK(!sshd_enemy_own_apply(&guest_view, &m));                         /* the same message again: nothing */
    SshdEnemyOwn old = sshd_enemy_own_initial();
    CHECK(!sshd_enemy_own_apply(&guest_view, &old));                       /* a stale one never undoes it */
    /* the race: the guest owns it; the guest hands it back (near) while the host hits it and claims (hit): same epoch, the hit wins on both devices */
    SshdEnemyOwn back = sshd_enemy_own_next(&guest_view, 0, SSHD_OWN_NEAR), claim = sshd_enemy_own_next(&host_view, 0, SSHD_OWN_HIT);
    SshdEnemyOwn a = host_view, b = guest_view;
    sshd_enemy_own_apply(&a, &back), sshd_enemy_own_apply(&a, &claim);
    sshd_enemy_own_apply(&b, &claim), sshd_enemy_own_apply(&b, &back);
    CHECK(a.owner == b.owner && a.epoch == b.epoch && a.reason == b.reason && a.reason == SSHD_OWN_HIT);
    /* both hit it in the same frame: same epoch, same reason, the host wins on both */
    SshdEnemyOwn base = sshd_enemy_own_initial();
    SshdEnemyOwn h0 = sshd_enemy_own_next(&base, 0, SSHD_OWN_HIT), g1 = sshd_enemy_own_next(&base, 1, SSHD_OWN_HIT);
    SshdEnemyOwn x = base, y = base;
    sshd_enemy_own_apply(&x, &h0), sshd_enemy_own_apply(&x, &g1);
    sshd_enemy_own_apply(&y, &g1), sshd_enemy_own_apply(&y, &h0);
    CHECK(x.owner == 0 && y.owner == 0 && x.epoch == y.epoch);
    /* the epoch wraps */
    SshdEnemyOwn w = {0, 255, SSHD_OWN_NEAR}, wn = sshd_enemy_own_next(&w, 1, SSHD_OWN_NEAR);
    CHECK(wn.epoch == 0 && sshd_enemy_own_apply(&w, &wn) && w.owner == 1);
    /* garbage is refused */
    SshdEnemyOwn junk = {7, 1, 0}, junk2 = {0, 1, 9}, cur = sshd_enemy_own_initial();
    CHECK(!sshd_enemy_own_apply(&cur, &junk) && !sshd_enemy_own_apply(&cur, &junk2));
    /* the handover rule */
    CHECK(sshd_enemy_should_handover(1000.0f * 1000.0f, 400.0f * 400.0f, 5000, false));
    CHECK(!sshd_enemy_should_handover(1000.0f * 1000.0f, 400.0f * 400.0f, 500, false));   /* changed lately */
    CHECK(!sshd_enemy_should_handover(1000.0f * 1000.0f, 400.0f * 400.0f, 5000, true));   /* mid-hit */
    CHECK(!sshd_enemy_should_handover(500.0f * 500.0f, 400.0f * 400.0f, 5000, false));    /* not clearly nearer */
    CHECK(!sshd_enemy_should_handover(9000.0f * 9000.0f, 5000.0f * 5000.0f, 5000, false)); /* out of range of both */
    CHECK(!sshd_enemy_should_handover(NAN, 1.0f, 5000, false));
}

static void test_wire(void) {
    SshdEnemyOwnMsg om = {0x1234, 0xdeadbeefu, {1, 200, SSHD_OWN_HIT}}, od;
    uint8_t b[SSHD_ENEMY_OWN_SIZE];
    sshd_enemy_own_encode(&om, b);
    CHECK(sshd_enemy_own_decode(b, sizeof b, &od) && od.stage == 0x1234 && od.key == 0xdeadbeefu && od.own.owner == 1 && od.own.epoch == 200 && od.own.reason == SSHD_OWN_HIT);
    CHECK(b[2] == 0xef && b[5] == 0xde && b[6] == 200);                    /* little endian, documented offsets */
    CHECK(!sshd_enemy_own_decode(b, 8, &od) && !sshd_enemy_own_decode(b, 10, &od));
    b[7] = 2;
    CHECK(!sshd_enemy_own_decode(b, sizeof b, &od));
    SshdEnemyHit hm = {7, 99, 3, 8, 4, -1234, SSHD_HIT_KILLED}, hd;
    uint8_t hb[SSHD_ENEMY_HIT_SIZE];
    sshd_enemy_hit_encode(&hm, hb);
    CHECK(sshd_enemy_hit_decode(hb, sizeof hb, &hd) && hd.stage == 7 && hd.key == 99 && hd.epoch == 3 && hd.hp_after == 8 && hd.damage == 4 && hd.yaw == -1234 && hd.flags == SSHD_HIT_KILLED);
    hm.hp_after = 0xffff;
    sshd_enemy_hit_encode(&hm, hb);
    CHECK(!sshd_enemy_hit_decode(hb, sizeof hb, &hd));                    /* an impossible health */
    SshdEnemyDead dm = {9, 77, 250}, dd;
    uint8_t db[SSHD_ENEMY_DEAD_SIZE];
    sshd_enemy_dead_encode(&dm, db);
    CHECK(sshd_enemy_dead_decode(db, sizeof db, &dd) && dd.stage == 9 && dd.key == 77 && dd.epoch == 250);
    dm.key = 0;
    sshd_enemy_dead_encode(&dm, db);
    CHECK(!sshd_enemy_dead_decode(db, sizeof db, &dd));                   /* key 0 is no key */

    SshdEnemyDrop dr = {5, 0xabcdu, 0x11223344u, 0xffffffffu, {1.5f, -2.0f, 300.0f}}, dd2;
    uint8_t drb[SSHD_ENEMY_DROP_SIZE];
    sshd_enemy_drop_encode(&dr, drb);
    CHECK(sshd_enemy_drop_decode(drb, sizeof drb, &dd2) && dd2.stage == 5 && dd2.key == 0xabcdu && dd2.params1 == 0x11223344u && dd2.params2 == 0xffffffffu && dd2.pos[2] == 300.0f);
    CHECK(!sshd_enemy_drop_decode(drb, sizeof drb - 1, &dd2));
    float nanf_ = NAN;
    memcpy(drb + 14, &nanf_, 4);
    CHECK(!sshd_enemy_drop_decode(drb, sizeof drb, &dd2));
    CHECK(sshd_enemy_state_hash("Fight") != 0 && sshd_enemy_state_hash("Fight") != sshd_enemy_state_hash("Damage") && sshd_enemy_state_hash("") != 0);
    SshdEnemySnap s, t;
    memset(&s, 0, sizeof s);
    s.stage = 0xabcd, s.seq = 65535, s.n = SSHD_ENEMY_SNAP_MAX;
    for (int i = 0; i < s.n; i++) {
        SshdEnemySnapEntry *e = &s.e[i];
        e->key = 1000u + (uint32_t)i, e->epoch = (uint8_t)(250 + i), e->flags = SSHD_ES_TARGET_SELF, e->hp = (uint16_t)(12 - i);
        e->pos[0] = 100.5f * (float)i, e->pos[1] = -3.25f, e->pos[2] = 1e5f - (float)i;
        e->rot[0] = (int16_t)(-i), e->rot[1] = (int16_t)(i * 4000), e->rot[2] = -32768;
        e->state = (uint16_t)(1000 + i);
    }
    uint8_t w[256];
    int n = sshd_enemy_snap_encode(&s, w, sizeof w);
    CHECK(n == SSHD_ENEMY_SNAP_HEAD + SSHD_ENEMY_SNAP_MAX * SSHD_ENEMY_SNAP_ENTRY && n <= COOP_STATE_MAX && w[0] == SSHD_AUX_ENEMY);
    CHECK(sshd_enemy_snap_decode(w, n, &t) && t.n == s.n && t.stage == s.stage && t.seq == s.seq && !memcmp(t.e, s.e, sizeof t.e[0] * (size_t)s.n));
    CHECK(!sshd_enemy_snap_decode(w, n - 1, &t) && !sshd_enemy_snap_decode(w, n + 1, &t) && !sshd_enemy_snap_decode(w, 3, &t));
    CHECK(sshd_enemy_snap_encode(&s, w, n - 1) == 0);
    uint8_t c = w[0];
    w[0] = 0x55;
    CHECK(!sshd_enemy_snap_decode(w, n, &t));
    w[0] = c;
    /* a hostile entry (NaN position) is dropped, the rest survive */
    float nan = NAN;
    memcpy(w + SSHD_ENEMY_SNAP_HEAD + 8, &nan, 4);
    CHECK(sshd_enemy_snap_decode(w, n, &t) && t.n == s.n - 1 && t.e[0].key == 1001u);
    s.n = 0;
    CHECK(sshd_enemy_snap_encode(&s, w, sizeof w) == 0);
    s.n = SSHD_ENEMY_SNAP_MAX + 1;
    CHECK(sshd_enemy_snap_encode(&s, w, sizeof w) == 0);
    /* random bytes never crash the decoder and never yield a bad entry */
    uint32_t r = 99;
    for (int i = 0; i < 2000; i++) {
        uint8_t g[SSHD_ENEMY_SNAP_HEAD + SSHD_ENEMY_SNAP_MAX * SSHD_ENEMY_SNAP_ENTRY];
        for (size_t k = 0; k < sizeof g; k++) r = r * 1664525u + 1013904223u, g[k] = (uint8_t)(r >> 24);
        g[0] = SSHD_AUX_ENEMY, g[5] = (uint8_t)(1 + (r >> 8) % SSHD_ENEMY_SNAP_MAX);
        int len = SSHD_ENEMY_SNAP_HEAD + g[5] * SSHD_ENEMY_SNAP_ENTRY;
        if (sshd_enemy_snap_decode(g, len, &t))
            for (int k = 0; k < t.n; k++) CHECK(t.e[k].key && t.e[k].hp <= SSHD_ENEMY_HP_MAX && isfinite(t.e[k].pos[0]) && isfinite(t.e[k].pos[1]) && isfinite(t.e[k].pos[2]));
    }
}

static void test_lerp(void) {
    SshdEnemySnapEntry a, b;
    memset(&a, 0, sizeof a), memset(&b, 0, sizeof b);
    b.pos[0] = 100.0f, b.pos[2] = -40.0f;
    a.rot[1] = 32000, b.rot[1] = (int16_t)(32000 + 1000);                  /* crosses the wrap: 33000 is -32536 */
    float p[3];
    int16_t r[3];
    sshd_enemy_lerp(&a, &b, 0.5f, p, r);
    CHECK(fabsf(p[0] - 50.0f) < 1e-3f && fabsf(p[2] + 20.0f) < 1e-3f);
    CHECK(r[1] == (int16_t)(32000 + 500));
    sshd_enemy_lerp(&a, &b, -1.0f, p, r);
    CHECK(p[0] == 0.0f);
    sshd_enemy_lerp(&a, &b, 7.0f, p, r);
    CHECK(p[0] == 100.0f);
    b.pos[0] = 5000.0f;                                                     /* a warp: the later one whole */
    sshd_enemy_lerp(&a, &b, 0.1f, p, r);
    CHECK(p[0] == 5000.0f);
}

/* the aux channel: a datagram each way, in order, nothing doubled, the queue keeps the newest 16 */
static CoopNet *mkpeer(const char *name, int role, int pres, const char *pres_to, int guest_port, uint64_t id) {
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id;
    snprintf(c.name, sizeof c.name, "%s", name), snprintf(c.model, sizeof c.model, "TestPC");
    c.role = (uint8_t)role, c.bind_ip = 0x7f000001u, c.presence_port = (uint16_t)pres, c.guest_port = (uint16_t)guest_port, c.no_broadcast = true;
    snprintf(c.presence_to[0], sizeof c.presence_to[0], "%s", pres_to);
    return coop_net_create(&c);
}
static uint8_t g_last;
static bool drain(CoopNet *n, int want, int ms, uint8_t first[8], int *count) {
    int got = 0;
    for (int t = 0; t < ms / 5 && got < want; t++) {
        uint8_t b[COOP_STATE_MAX];
        int len;
        while (coop_net_next_aux(n, b, sizeof b, &len)) {
            if (got == 0) memcpy(first, b, 8);
            g_last = b[0];
            got++;
        }
        if (got < want) ns_sleep_ms(5);
    }
    *count = got;
    return got >= want;
}
static void test_aux(void) {
    char code[COOP_CODE_LEN];
    coop_net_make_code(code);
    CoopNet *A = mkpeer("Link", COOP_ROLE_LINK, 47815, "127.0.0.1:47816", 0, 0xA1ull), *B = mkpeer("Zelda", COOP_ROLE_ANY, 47816, "127.0.0.1:47815", 47817, 0xB2ull);
    CHECK(A && B);
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = 47814, hc.lan_only = true;
    snprintf(hc.code, sizeof hc.code, "%s", code);
    CHECK(coop_net_host(A, &hc));
    CHECK(coop_net_join(B, "127.0.0.1:47814", code));
    CoopNetInfo ia, ib;
    int ok = 0;
    for (int t = 0; t < 800 && !ok; t++) { coop_net_info(B, &ib), coop_net_info(A, &ia); ok = ib.state == COOP_S_CONNECTED && ia.partner_up; if (!ok) ns_sleep_ms(5); }
    CHECK(ok);
    uint8_t d[64], first[8];
    int cnt;
    CHECK(!coop_net_send_aux(A, d, 0) && !coop_net_send_aux(A, d, COOP_STATE_MAX + 1));
    for (int i = 0; i < 5; i++) { memset(d, i + 1, sizeof d); CHECK(coop_net_send_aux(A, d, (int)sizeof d)); }
    CHECK(drain(B, 5, 2000, first, &cnt) && cnt == 5 && first[0] == 1);   /* in order: the first sent is the first out */
    for (int i = 0; i < 3; i++) { memset(d, 0x40 + i, sizeof d); CHECK(coop_net_send_aux(B, d, (int)sizeof d)); }
    CHECK(drain(A, 3, 2000, first, &cnt) && cnt == 3 && first[0] == 0x40);
    uint8_t b2[COOP_STATE_MAX];
    int l2;
    CHECK(!coop_net_next_aux(A, b2, sizeof b2, &l2));                      /* drained */
    /* more than the queue holds while nobody polls: the newest COOP_AUX_Q stay */
    for (int i = 0; i < COOP_AUX_Q + 6; i++) { memset(d, 0x80 + i, sizeof d); coop_net_send_aux(A, d, (int)sizeof d); ns_sleep_ms(2); }
    ns_sleep_ms(300);
    CHECK(drain(B, 1, 500, first, &cnt));
    int total = cnt;
    uint8_t lastb = g_last;
    { uint8_t b[COOP_STATE_MAX]; int len; while (coop_net_next_aux(B, b, sizeof b, &len)) total++, lastb = b[0]; }
    CHECK(total <= COOP_AUX_Q && lastb == (uint8_t)(0x80 + COOP_AUX_Q + 5));
    coop_net_destroy(A), coop_net_destroy(B);
}

static void test_layers(void) {
    const float p[3] = {100, 0, 200}, q[3] = {900, 0, 200};
    uint32_t soft = sshd_enemy_soft_key(0x17e, 1, p), other = sshd_enemy_soft_key(0x17e, 1, q);
    CHECK(soft && soft != other && soft != sshd_enemy_soft_key(0x17f, 1, p) && soft != sshd_enemy_soft_key(0x17e, 2, p));
    CHECK(soft != sshd_enemy_key(0x17e, 1, 0, 0, p));
    /* host: one bokoblin in the cell (object id 5 there); guest: the same one with object id 9 */
    uint32_t he[2] = {50, 70}, hs[2] = {soft, other}, hw[2] = {50, 70}, ge[2] = {90, 70}, gs[2] = {soft, other}, gw[2] = {90, 70};
    bool live[2] = {true, true}, ok[2] = {true, true};
    sshd_enemy_wire_keys(he, hs, live, hw, 2, false);
    CHECK(hw[0] == 50 && hw[1] == 70);                                     /* same layer: exact keys only */
    CHECK(sshd_enemy_find(soft, he, hw, live, ok, 2) == -1);
    sshd_enemy_wire_keys(he, hs, live, hw, 2, true), sshd_enemy_wire_keys(ge, gs, live, gw, 2, true);
    CHECK(sshd_enemy_find(hw[0], ge, gw, live, ok, 2) == 0);               /* other layer: matched by the second key */
    CHECK(sshd_enemy_find(gw[0], he, hw, live, ok, 2) == 0);
    CHECK(sshd_enemy_find(70, ge, gw, live, ok, 2) == 1);                  /* the exact key still means itself */
    /* two of one kind in one cell on one side: no match, whichever side sends */
    uint32_t te[2] = {90, 91}, ts[2] = {soft, soft}, tw[2] = {90, 91};
    sshd_enemy_wire_keys(te, ts, live, tw, 2, true);
    CHECK(tw[0] == 90 && tw[1] == 91);
    CHECK(sshd_enemy_find(hw[0], te, tw, live, ok, 2) == -1);
    CHECK(sshd_enemy_find(tw[0], he, hw, live, ok, 2) == -1 && sshd_enemy_find(tw[1], he, hw, live, ok, 2) == -1);
    /* a dead one keeps what it went by; then the other of the two is the only living one */
    bool one[2] = {false, true};
    sshd_enemy_wire_keys(te, ts, one, tw, 2, true);
    CHECK(tw[0] == 90 && tw[1] == soft);
    CHECK(sshd_enemy_find(soft, te, tw, one, ok, 2) == 1);
    sshd_enemy_wire_keys(he, hs, one, hw, 2, true);
    CHECK(hw[0] == soft);
    uint32_t none[2] = {0, 0}, nw[2] = {50, 70};                           /* no second key (a tear, a spawn not known) */
    sshd_enemy_wire_keys(he, none, live, nw, 2, true);
    CHECK(nw[0] == 50 && nw[1] == 70);
}

int main(void) {
    test_layers();
    test_keys();
    test_ownership();
    test_wire();
    test_lerp();
    test_aux();
    // a partner's kill waits while the enemy is the actor of my running scene, and not for ever
    CHECK(sshd_enemy_wait_scene(0x1000, 0x1000, 0) && sshd_enemy_wait_scene(0x1000, 0x1000, SSHD_ENEMY_SCENE_WAIT_MS - 1));
    CHECK(!sshd_enemy_wait_scene(0x1000, 0x1000, SSHD_ENEMY_SCENE_WAIT_MS) && !sshd_enemy_wait_scene(0x1000, 0x2000, 0) && !sshd_enemy_wait_scene(0x1000, 0, 0));
    printf("test_sshd_enemy: %d checks, %d failed\n", checks, fails);
    if (!fails) printf("test_sshd_enemy: ok\n");
    return fails != 0;
}
