/* test_sshd_flags_net.c - the flag router (sshd/coop/sshd_flags.[ch]) over the real co-op transport: two CoopNet peers on 127.0.0.1 (UDP 47810-47813),
 * events through coop_session_send_event / the session's on_event hook, exactly the path runtime/coop/coop_sshd.c uses. */
#include <stdio.h>
#include <string.h>

#include "../coop/coop_net.h"
#include "../coop/coop_session.h"
#include "../coop/sshd_flags.h"
#include "../stream/net_shim.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct { CoopNet *n; CoopSession *ses; SshdFlagSync sync; uint16_t story[64], tbox[64]; int items[256]; uint32_t rupees; const char *name; } P;
static P A, B;
static void pump(void) { coop_session_tick(A.ses); coop_session_tick(B.ses); }
#define WAIT(cond, ms) ({ int ok_ = 0; for (int t_ = 0; t_ < (ms) / 5 && !ok_; t_++) { pump(); if (cond) ok_ = 1; else ns_sleep_ms(5); } ok_ || (cond); })

static bool p_send(void *u, uint16_t type, const void *d, int len) { P *p = u; return coop_session_send_event(p->ses, type, d, len); }
static void p_apply(void *u, int set, const char st[8], uint16_t id, uint16_t v) { P *p = u; if (set == SSHD_FS_STORY) p->story[id] = v; else if (set == SSHD_FS_TBOX) p->tbox[id] = v; }
static void p_grant(void *u, uint16_t item, uint16_t n) { P *p = u; p->items[item & 255] += n; }
static void p_wallet(void *u, int32_t d) { P *p = u; p->rupees = (uint32_t)((int32_t)p->rupees + d); }
static bool p_in(void *u, const char st[8]) { (void)u; (void)st; return true; }
static void p_event(void *u, uint16_t type, const uint8_t *d, int len) { P *p = u; sshd_flags_on_event(&p->sync, type, d, len); }

static void mk(P *p, const char *name, int role, int pres, const char *pres_to, int guest_port, uint64_t id) {
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id;
    snprintf(c.name, sizeof c.name, "%s", name), snprintf(c.model, sizeof c.model, "TestPC");
    c.role = (uint8_t)role, c.bind_ip = 0x7f000001u, c.presence_port = (uint16_t)pres, c.guest_port = (uint16_t)guest_port, c.no_broadcast = true;
    snprintf(c.presence_to[0], sizeof c.presence_to[0], "%s", pres_to);
    p->name = name;
    p->n = coop_net_create(&c);
    CoopSessionHooks h;
    memset(&h, 0, sizeof h);
    h.user = p, h.on_event = p_event;
    p->ses = coop_session_create(p->n, &h);
    SshdFlagHooks fh = {p_apply, p_grant, p_wallet, p_in, p_send, p};
    sshd_flags_init(&p->sync, &fh, true);
    sshd_flags_add_reward(&p->sync, 9, 77, 1);
}

int main(void) {
    char code[COOP_CODE_LEN];
    coop_net_make_code(code);
    mk(&A, "Link", COOP_ROLE_LINK, 47811, "127.0.0.1:47812", 0, 0xA1ull);
    mk(&B, "Zelda", COOP_ROLE_ANY, 47812, "127.0.0.1:47811", 47813, 0xB2ull);
    CHECK(A.n && B.n);
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = 47810, hc.lan_only = true;
    snprintf(hc.code, sizeof hc.code, "%s", code);
    CHECK(coop_net_host(A.n, &hc));
    CHECK(coop_net_join(B.n, "127.0.0.1:47810", code));
    CoopNetInfo ia, ib;
    CHECK(WAIT((coop_net_info(B.n, &ib), ib.state == COOP_S_CONNECTED), 4000));
    CHECK(WAIT((coop_net_info(A.n, &ia), ia.partner_up), 1500));

    /* A opens a chest (per player: nothing is sent) and finishes a quest (story flag + reward) */
    CHECK(!sshd_flags_local_change(&A.sync, SSHD_FS_TBOX, "F000", 3, 1));
    CHECK(sshd_flags_flush(&A.sync) == 0);
    CHECK(sshd_flags_local_change(&A.sync, SSHD_FS_STORY, "", 9, 1));
    CHECK(sshd_flags_flush(&A.sync) == 1);
    CHECK(WAIT(B.story[9] == 1 && B.items[77] == 1, 2000));
    CHECK(B.tbox[3] == 0);
    /* B sets a flag, A gets it, and the reverse-direction echo guard holds */
    CHECK(sshd_flags_local_change(&B.sync, SSHD_FS_STORY, "", 20, 5));
    sshd_flags_flush(&B.sync);
    CHECK(WAIT(A.story[20] == 5, 2000));
    CHECK(B.sync.tx_grants == 0 && A.sync.rx_grants == 0);
    /* wallet */
    A.rupees = B.rupees = 100;
    sshd_flags_wallet_poll(&A.sync, 100), sshd_flags_wallet_poll(&B.sync, 100);
    A.rupees += 50;
    CHECK(sshd_flags_wallet_poll(&A.sync, A.rupees));
    CHECK(WAIT(B.rupees == 150, 2000));
    /* 40 flags in a burst: split into events, all in order, nothing lost */
    for (int i = 0; i < 40; i++) sshd_flags_local_change(&A.sync, SSHD_FS_STORY, "", (uint16_t)(30 + i % 30), (uint16_t)(1 + i));
    sshd_flags_flush(&A.sync);
    CHECK(WAIT(B.story[35] == 36 && B.story[45] == 16, 2000));   /* (the last value of each id wins: id 35 was set by i=5 and i=35) */
    CHECK(B.sync.rejected == 0 && A.sync.rejected == 0);
    coop_session_destroy(A.ses), coop_session_destroy(B.ses);
    coop_net_destroy(A.n), coop_net_destroy(B.n);
    printf("test_sshd_flags_net: %d checks, %d failed\n", checks, fails);
    if (!fails) printf("test_sshd_flags_net: ok\n");
    return fails != 0;
}
