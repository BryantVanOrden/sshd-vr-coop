/* The treadmills over Wi-Fi (sshd/kat/kat_link.c): who gets which, both ends over real sockets on this machine, holes in the Wi-Fi, an unplugged treadmill, broken packets. */
#include <math.h>

#include "../kat/kat_link.h"
#include "../stream/net_shim.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define A "C3RA00000001"
#define B "C3RA00000002"

static float g_speed[2] = {2.0f, 1.0f};
static int g_reads[2], g_takes;
static void rd(void *u, const char *sn, bool take, KatState *ks, char *other, int on) {
    (void)u;
    int i = strcmp(sn, A) != 0;
    g_reads[i]++, g_takes += take;
    ks->connected = ks->streaming = true, ks->speed = g_speed[i];
    snprintf(other, (size_t)on, "%s", i ? "" : "BotW");
}
static uint64_t T = 100000;   /* the clock of both ends */
static KlServer *S;
static KlClient *C[2];
static KatState K[2];
static bool L[2];
static int WHO[2] = {1, 1};
static bool SURE[2];
static const char *WANT[2] = {"", ""};
static void run(int ms, int nd, const char sn[][16], bool server) {
    for (int t = 0; t < ms; t += 16) {
        T += 16;
        for (int i = 0; i < 2; i++) if (C[i]) L[i] = kl_client_poll(C[i], T, WHO[i], SURE[i], WANT[i], &K[i]);
        if (server) kl_server_step(S, T, nd, sn, rd, NULL);
        ns_sleep_ms(1);
    }
}
#define IS(i, s) (!strcmp(kl_client_serial(C[i]), s))

int main(void) {
    putenv("SSHD_KAT_PEOPLE=C3RA00000001:1:3.5:4.5:0,C3RA00000002:2:1.3:2.5:1");
    const char two[2][16] = {A, B}, onlyb[1][16] = {B};
    int o[3];
    {   /* the choice alone */
        KlAsk a[2] = {{"", 1, false, -1}, {"", 1, false, -1}};
        kl_assign(2, a, 2, two, o); CHECK(o[0] == 0 && o[1] == 1);                    /* two who both think they are player 1 */
        a[0] = (KlAsk){"", 2, true, 0}, a[1] = (KlAsk){"", 1, true, 1};
        kl_assign(2, a, 2, two, o); CHECK(o[0] == 1 && o[1] == 0);                    /* the co-op room is there: each their own, even swapped */
        a[0] = (KlAsk){"", 1, false, 0}, a[1] = (KlAsk){"", 1, true, -1};
        kl_assign(2, a, 2, two, o); CHECK(o[1] == 0 && o[0] == 1);                    /* a guess gives way */
        a[0] = (KlAsk){"", 1, true, 0}, a[1] = (KlAsk){A, 2, true, -1};
        kl_assign(2, a, 2, two, o); CHECK(o[1] == 0 && o[0] == 1);                    /* chosen by hand wins */
        a[0] = (KlAsk){"", 1, true, 0}, a[1] = (KlAsk){"", 2, true, 1};
        kl_assign(2, a, 1, onlyb, o); CHECK(o[0] == -1 && o[1] == 0);                 /* A unplugged: B stays with its owner */
        kl_assign(1, a, 1, onlyb, o); CHECK(o[0] == 0);                               /* alone: the other one */
        a[0] = (KlAsk){A, 1, true, -1};
        kl_assign(1, a, 1, onlyb, o); CHECK(o[0] == -1);                              /* a chosen one is never swapped for another */
        kl_assign(2, a, 0, two, o); CHECK(o[0] == -1 && o[1] == -1);
    }
    S = kl_server_open(0, NULL);
    CHECK(S != NULL);
    if (!S) return 1;
    char host[32];
    snprintf(host, sizeof host, "127.0.0.1:%d", kl_server_port(S));
    C[0] = kl_client_open(host);
    run(200, 2, two, true);
    CHECK(L[0] && K[0].connected && fabsf(K[0].speed - 2.0f) < 1e-6f && IS(0, A) && !strcmp(kl_client_other(C[0]), "BotW"));
    CHECK(g_reads[1] == 0);                                                          /* a treadmill nobody uses is left alone */
    kl_client_take(C[0]);
    run(100, 2, two, true);
    CHECK(g_takes == 1);
    C[1] = kl_client_open(host);
    run(200, 2, two, true);
    CHECK(IS(0, A) && IS(1, B) && K[1].speed == 1.0f);
    WHO[0] = 2, SURE[0] = SURE[1] = true;                                            /* they join a room the other way round */
    run(200, 2, two, true);
    CHECK(IS(0, B) && IS(1, A) && K[0].speed == 1.0f && K[1].speed == 2.0f);
    { KlDev d[4]; T = ns_now_ms(); run(100, 2, two, true); (void)d; }
    run(200, 1, onlyb, true);                                                        /* player 1's is unplugged: the stick; the partner walks on */
    CHECK(IS(1, "") && L[1] && !K[1].connected && IS(0, B) && K[0].connected);
    run(200, 2, two, true);
    CHECK(IS(1, A) && K[1].connected);                                               /* and back by itself */
    run(150, 2, two, false);
    CHECK(K[1].speed == 2.0f);                                                       /* a short hole */
    run(250, 2, two, false);
    CHECK(K[1].connected && K[1].speed == 0.0f);                                     /* a long one: the player stands */
    run(800, 2, two, false);
    CHECK(!K[1].connected && IS(1, ""));                                             /* gone: the stick */
    run(1500, 2, two, true);
    CHECK(K[1].connected && K[1].speed == 2.0f);                                     /* and back */
    {   /* the PC program restarts: a new session is taken once the old one is silent, on the same port */
        uint16_t port = kl_server_port(S);
        kl_server_close(S);
        S = kl_server_open(port, NULL);
        CHECK(S != NULL);
        run(5000, 2, two, true);
        CHECK(K[0].connected && K[1].connected && IS(0, B) && IS(1, A));
    }
    {   /* rubbish and strange numbers */
        ns_sock x = ns_udp(0, 0);
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(kl_server_port(S))};
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        uint8_t b[300];
        for (int i = 0; i < 200; i++) { for (size_t k = 0; k < sizeof b; k++) b[k] = (uint8_t)(i * 31 + k * 7); memcpy(b, "SSTM", 4); ns_send(x, b, i, &to); }
        ns_close(x);
        g_speed[0] = NAN;
        run(200, 2, two, true);
        CHECK(K[1].connected && K[1].speed == 0.0f && K[0].speed == 1.0f);
        g_speed[0] = 1e9f;
        run(200, 2, two, true);
        CHECK(K[1].speed == 20.0f);
        g_speed[0] = 2.0f;
    }
    kl_client_close(C[0]), C[0] = NULL;                                              /* a headset leaves: its treadmill is let go */
    run(4500, 2, two, true);
    g_reads[1] = 0;
    run(200, 2, two, true);
    CHECK(g_reads[1] == 0 && K[1].connected);
    kl_client_close(C[1]), kl_server_close(S);
    printf("test_kat_link: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
