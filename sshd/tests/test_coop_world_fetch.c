/* test_coop_world_fetch.c - the RUNTIME's guest fetch (runtime/coop/coop_world.c: thread, own CoopNet, compose, env) against an in-process host on 127.0.0.1
 * (UDP 47814): a fresh folder gets the host's world; with a record stored under the name the items come back; a wrong address fails with a sentence; cancel works. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../runtime/coop/coop_world.h"
#include "../../runtime/settings.h"
#include "../coop/coop_net.h"
#include "../coop/coop_session.h"
#include "../coop/sshd_flags.h"
#include "../coop/sshd_world_net.h"
#include "../stream/net_shim.h"
#include "../stream/sshd_save.h"
#include "save_fixture.h"

/* stand-ins for the runtime pieces coop_world.c uses */
Settings g_settings;
const char *g_save_dir = "save";
static char g_root[600];
const char *rt_data_root(void) { return g_root; }
uint64_t plat_now_ns(void) { return coop_net_now_ns(); }
void plat_sleep_until_ns(uint64_t t) { while (coop_net_now_ns() < t) ns_sleep_ms(1); }
bool coop_sshd_send_event(uint16_t type, const void *data, int len) { (void)type, (void)data, (void)len; return false; }
uint64_t coop_flags_shared_mark(void) { return 0; }
void coop_flags_adv_carry(const char *save_root) { (void)save_root; }   /* (coop_flags.c is not linked here) */
bool coop_sshd_partner_up(void) { return false; }                 /* (the in-game "Join" of coop_world.c is not driven by this test) */
void rt_request_reboot(int kind) { (void)kind; }

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct { CoopNet *n; CoopSession *ses; SshdWorld *w; } Host;
static Host H;
static uint32_t ms(void) { return (uint32_t)(coop_net_now_ns() / 1000000ull); }
static bool h_send(void *u, uint16_t type, const void *d, int len) { return coop_net_send_event(((Host *)u)->n, type, d, len); }
static void h_event(void *u, uint16_t type, const uint8_t *d, int len) { sshd_world_on_event(((Host *)u)->w, type, d, len, ms()); }
static void h_log(void *u, const char *line) { (void)u; printf("  [host] %s\n", line); }
static void pump(void) {
    coop_session_tick(H.ses);
    CoopNetInfo i;
    coop_net_info(H.n, &i);
    if (i.partner_up) sshd_world_set_peer(H.w, i.partner_name);
    sshd_world_tick(H.w, ms(), i.partner_up);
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
/* max_ms is only a backstop: the fetch gives its own verdict, from progress (20 s with no answer, 25 s with nothing new); 15 s was less than that, so a loaded PC failed here */
static int fetch(const char *addr, const char *name, const char *dir, CoopFetchView *v, int max_ms) {
    CHECK(coop_world_fetch_start(addr, name, 1, dir));
    for (int t = 0; t < max_ms; t += 10) {
        pump();
        coop_world_fetch_poll(v);
        if (v->state == COOP_FETCH_DONE || v->state == COOP_FETCH_FAILED) return v->state;
        ns_sleep_ms(10);
    }
    return -1;
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char Hd[600], G1[600], G2[600], G3[600], p[700];
    snprintf(g_root, sizeof g_root, "%s/data", dir);
    snprintf(Hd, sizeof Hd, "%s/host", dir), snprintf(G1, sizeof G1, "%s/g1", dir), snprintf(G2, sizeof G2, "%s/g2", dir), snprintf(G3, sizeof G3, "%s/g3", dir);
    putenv("LARECOMP_COOP_BIND=127.0.0.1");
    sshd_make_dirs(g_root);
    uint64_t id = coop_world_device_id();
    CHECK(id && id == coop_world_device_id());   /* stable, and written once */
    char gd[600];
    coop_world_guest_dir("Host Link!", 0x1234abcdull, gd, sizeof gd);
    CHECK(strstr(gd, "/coop/Host_Link_-000000001234abcd") != NULL);
    CHECK(coop_world_guest_env()[0] == NULL);   /* nothing fetched yet */

    uint8_t *host = mk_save(0x66, 0x22, 5000);
    snprintf(p, sizeof p, "%s/save_0", Hd);
    sshd_make_dirs(p);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", Hd);
    CHECK(sshd_file_write(p, host, SSHD_SAVE_SIZE) == 0);
    /* the host: a real CoopNet room + the world endpoint */
    CoopNetCfg c;
    memset(&c, 0, sizeof c);
    c.device_id = 0xA1, c.role = COOP_ROLE_LINK, c.bind_ip = 0x7f000001u, c.no_broadcast = true;
    snprintf(c.name, sizeof c.name, "HostLink"), snprintf(c.model, sizeof c.model, "TestPC");
    H.n = coop_net_create(&c);
    CoopSessionHooks hk;
    memset(&hk, 0, sizeof hk);
    hk.user = &H, hk.on_event = h_event;
    H.ses = coop_session_create(H.n, &hk);
    SshdWorldCfg wc = {.host = true, .role = 0, .send = h_send, .user = &H, .log = h_log};
    snprintf(wc.name, sizeof wc.name, "HostLink"), snprintf(wc.save_root, sizeof wc.save_root, "%s", Hd);
    H.w = sshd_world_create(&wc);
    CoopHostCfg hc;
    memset(&hc, 0, sizeof hc);
    hc.port = 47814, hc.lan_only = true;
    CHECK(coop_net_host(H.n, &hc));

    /* 1. a fresh folder, a name the host does not know: the host's world, nothing personal */
    CoopFetchView v;
    CHECK(fetch("127.0.0.1:47814", "Maya", G1, &v, 120000) == COOP_FETCH_DONE);
    printf("fetch 1: %s\n", v.msg);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", G1);
    int n = 0;
    uint8_t *b = sshd_file_read(p, &n, 1 << 20);
    CHECK(b && n == (int)SSHD_SAVE_SIZE && !memcmp(b, host, SSHD_SAVE_SIZE));
    free(b);
    const char *const *env = coop_world_guest_env();
    int ne = 0;
    bool has_join = false, has_dir = false, has_name = false, has_fetched = false;
    for (; env[ne]; ne++) {
        has_join |= !strcmp(env[ne], "LARECOMP_COOP=join:127.0.0.1:47814");
        has_dir |= !strncmp(env[ne], "LARECOMP_SAVE_DIR=", 18) && strstr(env[ne], "/g1");
        has_name |= !strcmp(env[ne], "LARECOMP_COOP_NAME=Maya");
        has_fetched |= !strcmp(env[ne], "LARECOMP_COOP_FETCHED=1");
    }
    CHECK(ne == 5 && has_join && has_dir && has_name && has_fetched);
    for (int i = 0; i < 100; i++) pump(), ns_sleep_ms(5);   /* (the fetch said BYE: the seat is free) */
    CoopNetInfo hi;
    coop_net_info(H.n, &hi);
    CHECK(!hi.partner_up);
    /* 2. the host holds Maya's record (uploaded in an earlier game): a FRESH folder gets her items back, the world stays the host's */
    uint8_t *mine = mk_save(0x55, 0xB8, 6000);
    uint8_t rec[SSHD_REC_MAX];
    int rn = sshd_record_build(mine, NULL, 0, "Maya", 1, 0, rec, sizeof rec);
    CHECK(rn > 0 && sshd_store_put(Hd, "Maya", rec, rn) == 0);
    CHECK(fetch("127.0.0.1:47814", "Maya", G2, &v, 120000) == COOP_FETCH_DONE);
    printf("fetch 2: %s\n", v.msg);
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", G2);
    b = sshd_file_read(p, &n, 1 << 20);
    CHECK(b && n == (int)SSHD_SAVE_SIZE);
    if (b) {
        const uint8_t *d = b + SSHD_SAVE_HDR + 3 * (size_t)SSHD_SAVE_SLOT_STRIDE;
        CHECK(d[sshd_personal_ranges[2].off] == 0xB8 && d[sshd_save_regions[0].off] == 0x66);
        SshdSave ps;
        CHECK(sshd_save_parse(b, n, &ps) == 0 && ps.slot[3].checksum_ok);
    }
    free(b);
    /* 3. nobody there: a sentence, not a hang */
    CHECK(fetch("127.0.0.1:47890", "Maya", G3, &v, 120000) == COOP_FETCH_FAILED);
    printf("fetch 3: %s\n", v.msg);
    CHECK(strlen(v.msg) > 10 && coop_world_guest_env()[0] == NULL);
    /* 4. cancel while connecting */
    CHECK(coop_world_fetch_start("127.0.0.1:47891", "Maya", 0, G3));
    coop_world_fetch_cancel();
    coop_world_fetch_poll(&v);
    CHECK(v.state == COOP_FETCH_IDLE);
    CHECK(!coop_world_fetch_start("127.0.0.1", "", 0, G3));   /* a name is required */

    sshd_world_destroy(H.w), coop_session_destroy(H.ses), coop_net_destroy(H.n);
    free(host), free(mine);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
