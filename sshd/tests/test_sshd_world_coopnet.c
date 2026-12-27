/* test_sshd_world_coopnet.c - the world / record protocol over the REAL co-op transport (two CoopNet peers on 127.0.0.1, UDP 47814-47817): a guest fetches the
 * host's world + its stored record, then plays "in game": uploads its record, both saves notify the partner. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../coop/coop_net.h"
#include "../coop/coop_session.h"
#include "../coop/sshd_flags.h"
#include "../coop/sshd_world_net.h"
#include "../stream/net_shim.h"
#include "../stream/sshd_save.h"
#include "save_fixture.h"
#ifdef _WIN32
#include <direct.h>
#define MKD(p) _mkdir(p)
#else
#define MKD(p) mkdir((p), 0755)
#endif

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct { CoopNet *n; CoopSession *ses; SshdWorld *w; const char *tag; } P;
static P A, B;
static uint32_t ms(void) { return (uint32_t)(coop_net_now_ns() / 1000000ull); }
static bool p_send(void *u, uint16_t type, const void *d, int len) { P *p = u; return coop_net_send_event(p->n, type, d, len); }
static void p_event(void *u, uint16_t type, const uint8_t *d, int len) { P *p = u; sshd_world_on_event(p->w, type, d, len, ms()); }
static void p_log(void *u, const char *line) { printf("  [%s] %s\n", ((P *)u)->tag, line); }
static void pump(void) {
    coop_session_tick(A.ses), coop_session_tick(B.ses);
    CoopNetInfo ia, ib;
    coop_net_info(A.n, &ia), coop_net_info(B.n, &ib);
    sshd_world_tick(A.w, ms(), ia.partner_up);
    sshd_world_tick(B.w, ms(), ib.state == COOP_S_CONNECTED);
}
#define WAIT(cond, msec) ({ int ok_ = 0; for (int t_ = 0; t_ < (msec) / 5 && !ok_; t_++) { pump(); if (cond) ok_ = 1; else ns_sleep_ms(5); } ok_ || (cond); })

static void mk(P *p, const char *tag, const char *name, bool host, int role, int pres, const char *pres_to, int guest_port, uint64_t id, const char *root) {
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = id;
    snprintf(c.name, sizeof c.name, "%s", name), snprintf(c.model, sizeof c.model, "TestPC");
    c.role = (uint8_t)role, c.bind_ip = 0x7f000001u, c.presence_port = (uint16_t)pres, c.guest_port = (uint16_t)guest_port, c.no_broadcast = true;
    snprintf(c.presence_to[0], sizeof c.presence_to[0], "%s", pres_to);
    p->tag = tag;
    p->n = coop_net_create(&c);
    CoopSessionHooks h;
    memset(&h, 0, sizeof h);
    h.user = p, h.on_event = p_event;
    p->ses = coop_session_create(p->n, &h);
    SshdWorldCfg wc = {.host = host, .role = role == COOP_ROLE_ZELDA, .send = p_send, .user = p, .log = p_log};
    snprintf(wc.name, sizeof wc.name, "%s", name), snprintf(wc.save_root, sizeof wc.save_root, "%s", root);
    p->w = sshd_world_create(&wc);
}
static uint8_t *mk_save(uint8_t world_fill, uint8_t personal_fill, uint64_t saved) {
    FxSlot s[4] = {{0}, {0}, {0}, {1, 500, saved, 4, 0}};
    uint8_t *f = fx_make(43, s, 0x11);
    uint8_t *d = f + SSHD_SAVE_HDR + 3 * (size_t)SSHD_SAVE_SLOT_STRIDE;
    for (int r = 0; r < sshd_save_region_count; r++) memset(d + sshd_save_regions[r].off, sshd_save_regions[r].world ? world_fill : personal_fill, sshd_save_regions[r].size);
    for (int r = 0; r < sshd_personal_range_count; r++) memset(d + sshd_personal_ranges[r].off, personal_fill, sshd_personal_ranges[r].size);
    sshd_save_fix_crc(f, 3);
    return f;
}
static void put(const char *root, const uint8_t *f) {
    char p[700];
    MKD(root);
    snprintf(p, sizeof p, "%s/save_0", root);
    MKD(p);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", root);
    CHECK(sshd_file_write(p, f, SSHD_SAVE_SIZE) == 0);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char H[600], G[600], G2[600];
    snprintf(H, sizeof H, "%s/h", dir), snprintf(G, sizeof G, "%s/g", dir), snprintf(G2, sizeof G2, "%s/g2", dir);
    uint8_t *host = mk_save(0x66, 0x22, 5000), *mine = mk_save(0x55, 0xA7, 4000);
    put(H, host), put(G, mine), put(G2, mine);   /* G2: the guest's second device */
    char code[COOP_CODE_LEN];
    coop_net_make_code(code);
    mk(&A, "host", "HostLink", true, COOP_ROLE_LINK, 47815, "127.0.0.1:47816", 0, 0xA1ull, H);
    mk(&B, "guest", "Maya", false, COOP_ROLE_ZELDA, 47816, "127.0.0.1:47815", 47817, 0xB2ull, G);
    CHECK(A.n && B.n);
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = 47814, hc.lan_only = true;
    snprintf(hc.code, sizeof hc.code, "%s", code);
    CHECK(coop_net_host(A.n, &hc));
    CHECK(coop_net_join(B.n, "127.0.0.1:47814", code));
    CoopNetInfo ia, ib;
    CHECK(WAIT((coop_net_info(B.n, &ib), ib.state == COOP_S_CONNECTED), 4000));
    CHECK(WAIT((coop_net_info(A.n, &ia), ia.partner_up), 1500));
    sshd_world_set_peer(A.w, ia.partner_name);
    CHECK(!strcmp(ia.partner_name, "Maya"));
    /* the guest's record reaches the host's store (guest in game) */
    SshdWorldStats hs;
    CHECK(WAIT((sshd_world_stats(A.w, &hs), hs.records_stored == 1), 5000));
    /* a second device of the same player fetches the host's world and the record by name (this is a SECOND endpoint on the same link: the first one pauses) */
    sshd_world_destroy(B.w);
    SshdWorldCfg wc = {.host = false, .role = 1, .send = p_send, .user = &B, .log = p_log};
    snprintf(wc.name, sizeof wc.name, "Maya"), snprintf(wc.save_root, sizeof wc.save_root, "%s", G2);
    B.w = sshd_world_create(&wc);
    sshd_world_fetch_begin(B.w, ms());
    float prog = 0;
    CHECK(WAIT(sshd_world_fetch_state(B.w, &prog) == SSHD_FETCH_DONE, 10000));
    uint8_t *w = NULL, *rec = NULL;
    int wn = 0, rn = 0;
    sshd_world_fetch_result(B.w, &w, &wn, &rec, &rn);
    CHECK(w && wn == (int)SSHD_SAVE_SIZE && !memcmp(w, host, SSHD_SAVE_SIZE) && rec && rn > 0);
    if (w && rec) {
        CHECK(sshd_record_apply(w, rec, rn, NULL, NULL) == 1);
        const uint8_t *d = w + SSHD_SAVE_HDR + 3 * (size_t)SSHD_SAVE_SLOT_STRIDE;
        CHECK(d[sshd_personal_ranges[2].off] == 0xA7 && d[sshd_save_regions[0].off] == 0x66);
    }
    free(w), free(rec);
    /* host saves: the guest hears it */
    sshd_world_local_saved(A.w, ms());
    SshdWorldStats gs;
    CHECK(WAIT((sshd_world_stats(B.w, &gs), gs.saved_rx == 1), 3000));
    free(host), free(mine);
    coop_session_destroy(A.ses), coop_session_destroy(B.ses);
    sshd_world_destroy(A.w), sshd_world_destroy(B.w);
    coop_net_destroy(A.n), coop_net_destroy(B.n);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
