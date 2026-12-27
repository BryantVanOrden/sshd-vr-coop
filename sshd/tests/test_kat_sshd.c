/* The runtime's treadmill call site (runtime/hle/kat_sshd.c, called from runtime/hle/input.c): kat_sshd_stick() adds the treadmill to the left stick. Uses KAT's simulation
 * (SSHD_KAT_SIM, no hardware: SSHD_KAT_NO_HID) through the real kat.c + treadmill.c. Off by default; LARECOMP_KAT=0 wins over everything; the plan's switch (LARECOMP_KAT_PLAN) works. */
#include "../../runtime/hle/kat_dash.h"
#include <SDL3/SDL.h>
#include "../../runtime/hle/kat_sshd.c"

#include <math.h>

Settings g_settings;
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void cycle(void) { int32_t x = 0, y = 0; for (int i = 0; i < 64; i++) kat_sshd_stick(true, &x, &y); }   /* the switches are re-read every 64th poll */
static bool at(int32_t sx, int32_t sy, int32_t *x, int32_t *y, bool in_world) { *x = sx, *y = sy; return kat_sshd_stick(in_world, x, y); }
static bool walk(bool in_world, int32_t *x, int32_t *y, int ms) {   /* poll for up to ms until the treadmill moves the stick */
    for (int t = 0; t < ms; t += 20) {
        *x = 0, *y = 0;
        if (kat_sshd_stick(in_world, x, y)) return true;
        SDL_Delay(20);
    }
    return false;
}

int main(void) {
    putenv("SSHD_KAT_PEOPLE=C3RA00000001:1:3.5:4.5:0,C3RA00000002:2:1.3:2.5:1");
    putenv("SSHD_KAT_NO_HID=1");
    putenv("SSHD_KAT_SIM=0:m0.8:0");   /* from the first moment in the world: a stick magnitude of 0.8, straight ahead */
    int32_t x, y;

    /* default: nothing asked for, nothing happens (and nothing is opened) */
    cycle();
    CHECK(!at(5, 7, &x, &y, true) && x == 5 && y == 7);

    /* the setting turns it on; the gamepad's own stick is kept and the treadmill's added */
    g_settings.kat_enable = true;
    snprintf(g_settings.kat_serial, sizeof g_settings.kat_serial, "C3RA00000001");
    snprintf(g_settings.plan_name, sizeof g_settings.plan_name, "Alex");
    cycle();
    CHECK(walk(true, &x, &y, 3000));
    CHECK(y > 15000 && y <= 32767 && abs(x) < 500);                        /* forward, not sideways */
    x = 9000, y = 0;
    CHECK(kat_sshd_stick(true, &x, &y) && x >= 8500 && x <= 9500 && y > 15000);   /* added to a stick held to the right */
    x = 32767, y = 0;
    CHECK(kat_sshd_stick(true, &x, &y) && (int64_t)x * x + (int64_t)y * y <= 32767ll * 32767 + 70000 && y > 10000);   /* the sum stays inside the stick circle (no 1.41 diagonal) */
    {   /* the fast run holds B (input.c BTN_B = bit 1) only in his ordinary run, after a moment of it: B also lets go, dives, drops and sheathes */
        const uint64_t ms = 1000000ull, B = 2;
        const KatDashLink run = {3, 0x80000000u, 0, 1000000, false};
        KatDash d = {0};
        uint64_t t = 1000 * ms;
        CHECK(!kat_dash_step(&d, true, &run, t));                  /* not at once (a landing, a door) */
        CHECK(!kat_dash_step(&d, true, &run, t + 190 * ms));
        CHECK(kat_dash_step(&d, true, &run, t + 200 * ms) == B);   /* running, and the dash itself (the same action, B now in his held buttons) keeps it */
        KatDashLink l = run; l.held = 1;
        CHECK(kat_dash_step(&d, true, &l, t + 900 * ms) == B);
        CHECK(!kat_dash_step(&d, false, &run, t + 920 * ms));      /* the treadmill slows */
        const struct { const char *what; uint32_t action, flags, held; bool sword; } no[] = {
            {"climbing", 0x20, 0x10000, 0, false}, {"a ladder", 3, 0x20000, 0, false}, {"hanging", 0x18, 0x40, 0, false}, {"swimming", 3, 0x40000, 0, false},
            {"in the air", 3, 0x2, 0, false}, {"sword out", 3, 0, 0, true}, {"carrying", 0x43, 0, 0, false}, {"aiming", 0x45, 0, 0, false},
            {"targeting", 3, 0, 0x8, false}, {"the bird", 0x8a, 0, 0, false}, {"a tightrope", 0x81, 0x800000, 0, false}, {"standing", 0, 0, 0, false}, {"first steps", 7, 0, 0, false},
        };
        for (unsigned i = 0; i < sizeof no / sizeof *no; i++) {
            KatDash k = {0};
            kat_dash_step(&k, true, &run, t);
            CHECK(kat_dash_step(&k, true, &run, t + 300 * ms) == B);
            const KatDashLink x1 = {no[i].action, no[i].flags, no[i].held, 1000000, no[i].sword};
            if (kat_dash_step(&k, true, &x1, t + 316 * ms)) { printf("B held while %s\n", no[i].what); CHECK(!"released"); }   /* released at once */
            CHECK(!kat_dash_step(&k, true, &x1, t + 900 * ms));
            CHECK(!kat_dash_step(&k, true, &run, t + 916 * ms));   /* and not again before he has run for a moment */
            CHECK(kat_dash_step(&k, true, &run, t + 1200 * ms) == B);
        }
        KatDash k = {0};
        kat_dash_step(&k, true, &run, t);
        KatDashLink g = run;
        g.stamina = 149999; CHECK(!kat_dash_step(&k, true, &g, t + 300 * ms));    /* let go before the gauge is empty */
        g.stamina = 400000; CHECK(!kat_dash_step(&k, true, &g, t + 2000 * ms));   /* not until half is back */
        g.stamina = 500000; CHECK(kat_dash_step(&k, true, &g, t + 2500 * ms) == B);
        CHECK(!kat_dash_step(&k, true, NULL, t + 2600 * ms));
    }
    { bool dash = true; x = y = 0; CHECK(kat_sshd_stick_ex(true, &x, &y, &dash) && !dash); }   /* an ordinary walk does not dash */
    x = 0, y = -30000;
    CHECK(kat_sshd_stick(true, &x, &y) && y > -30000);                      /* held back + walking forward: they cancel, never more than the stick range */
    x = y = 0;
    CHECK(!kat_sshd_stick(false, &x, &y) && x == 0 && y == 0);             /* out of the world (menus, cutscenes) the treadmill keeps out */

    /* the settings page: the player's own reader answers, and "Off" picked here wins over a plan */
    { char nm[8][64], sn[8][16], st[96], ot[48]; CHECK(kat_sshd_menu(nm, sn, 8, st, sizeof st, ot, sizeof ot) == 0 && !strncmp(st, "Yours", 5) && !ot[0] && kat_sshd_on()); }
    /* the speed sliders reach the mapping, 0 is the default again */
    { SshdTreadmillCfg c; g_settings.kat_run = 5.0f, g_settings.kat_dash = 7.0f; at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 5.0f && c.dash_mps == 7.0f);
      g_settings.kat_run = g_settings.kat_dash = 0; at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 3.5f && c.dash_mps == 4.5f); }   /* 0: the calibration of player 1's treadmill */
    /* player 2 (the one who joins) on Automatic: their own treadmill's calibration, by the setting and by the environment */
    { SshdTreadmillCfg c; g_settings.kat_serial[0] = 0; cycle(); at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 3.5f && c.dash_mps == 4.5f);
      g_settings.coop_enable = true, g_settings.coop_host = false; cycle(); at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 1.3f && c.dash_mps == 2.5f);
      putenv("LARECOMP_COOP=host"); cycle(); at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 3.5f);
      putenv("LARECOMP_KAT_PLAYER=2"); cycle(); at(0, 0, &x, &y, true); CHECK(sshd_treadmill_get_player_cfg(0, &c) && c.run_mps == 1.3f);
      putenv("LARECOMP_KAT_PLAYER="); putenv("LARECOMP_COOP="); g_settings.coop_enable = false; }
    putenv("LARECOMP_KAT_PLAN=1");
    snprintf(g_settings.kat_serial, sizeof g_settings.kat_serial, "off");
    cycle();
    CHECK(!at(0, 0, &x, &y, true) && y == 0);
    { char nm[8][64], sn[8][16], st[96], ot[48]; CHECK(kat_sshd_menu(nm, sn, 8, st, sizeof st, ot, sizeof ot) == 0 && !strcmp(st, "None found") && !ot[0]); }
    CHECK(!at(0, 0, &x, &y, true) && y == 0);                              /* (the menu's own reader never walks Link) */
    snprintf(g_settings.kat_serial, sizeof g_settings.kat_serial, "C3RA00000001");
    putenv("LARECOMP_KAT_PLAN=");

    /* the env off switch wins over the setting */
    putenv("LARECOMP_KAT=0");
    cycle();
    CHECK(!at(0, 0, &x, &y, true) && y == 0);

    /* a plan that has the treadmill on for this player turns it on without the setting */
    putenv("LARECOMP_KAT=");
    g_settings.kat_enable = false;
    putenv("LARECOMP_KAT_PLAN=1");
    cycle();
    CHECK(walk(true, &x, &y, 3000) && y > 15000);
    putenv("LARECOMP_KAT_PLAN=");
    cycle();
    CHECK(!at(0, 0, &x, &y, true) && y == 0);

    printf("test_kat_sshd: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
