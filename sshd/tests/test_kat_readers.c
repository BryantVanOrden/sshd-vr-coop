/* One KAT reader per player (kat.c): two readers in one process each follow their OWN treadmill (here the simulation, SSHD_KAT_SIM_P<n>); no hardware is opened (SSHD_KAT_NO_HID). */
#include "../kat/kat.h"
#include "../kat/kat_c3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static void quiet(const char *l) { (void)l; }

int main(void) {
    putenv("SSHD_KAT_NO_HID=1");
    putenv("SSHD_KAT_PEOPLE=C3RA00000001:1:3.5:4.5:0,C3RA00000002:2:1.3:2.5:1");
    putenv("SSHD_KAT_SIM=0:6:0");        /* reader 0 only */
    putenv("SSHD_KAT_SIM_P1=0:-3:0");    /* reader 1: walking backward */
    kat_set_logger(quiet);
    {   /* auto with two treadmills: the one somebody stands on, and no jumping between two that are awake */
        int o[8];
        kat_auto_order(2, (bool[]){false, true}, -1, o);  CHECK(o[0] == 1 && o[1] == 0);   /* the first of the list sleeps */
        kat_auto_order(2, (bool[]){false, true}, 0, o);   CHECK(o[0] == 1);                 /* the one in use fell asleep, the other is awake */
        kat_auto_order(2, (bool[]){true, true}, 1, o);    CHECK(o[0] == 1 && o[1] == 0);   /* both awake: stays */
        kat_auto_order(2, (bool[]){false, false}, 1, o);  CHECK(o[0] == 1 && o[1] == 0);   /* both asleep: stays */
        kat_auto_order(2, (bool[]){false, false}, -1, o); CHECK(o[0] == 0 && o[1] == 1);   /* as before: the list's order */
    }
    {   /* whose treadmill: their own while it is plugged in, asleep or not, whatever the order; another only while theirs is unplugged */
        const char two[2][16] = {"C3RA00000002", "C3RA00000001"}, second[1][16] = {"C3RA00000002"};
        int o[8];
        CHECK(kat_auto_pick(2, two, (bool[]){true, false}, -1, kat_home(1), o) == 1 && o[0] == 1);
        CHECK(kat_auto_pick(2, two, (bool[]){false, true}, 1, kat_home(2), o) == 1 && o[0] == 0);
        CHECK(kat_auto_pick(1, second, (bool[]){false}, -1, kat_home(1), o) == 1 && o[0] == 0);
        CHECK(kat_auto_pick(2, two, (bool[]){false, true}, -1, kat_home(0), o) == 2 && o[0] == 1);
        CHECK(kat_auto_pick(0, two, (bool[]){false}, -1, kat_home(1), o) == 0);
        const KatCalib *k1 = kat_calib(kat_home(1)), *k2 = kat_calib(kat_home(2));
        CHECK(k1 && k1->player == 1 && !k1->cadence && k2 && k2->player == 2 && k2->cadence && !kat_calib("") && !kat_calib(NULL) && !kat_calib("usb"));
        CHECK(kat_calib_for("usb", 2) == k2 && kat_calib_for("", 1) == k1 && kat_calib_for(kat_home(2), 1) == k2 && !kat_calib_for("SOMEONE", 1));   /* it follows the treadmill */
    }
    {   /* the step rate: a light run (each foot down every 0.74 s) reads as a run, a shuffle without lifting as nothing, and it ends when the feet stop */
        KatC3Cadence c, s;
        memset(&c, 0, sizeof c), memset(&s, 0, sizeof s);
        double t = 100;
        for (int i = 0; i < 400; i++, t += 0.0125) {
            const double a = fmod(t, 0.74), b = fmod(t + 0.37, 0.74);
            kat_c3_cad_add(&c, 0, t, a > 0.35), kat_c3_cad_add(&c, 1, t, b > 0.35);
            kat_c3_cad_add(&s, 0, t, true), kat_c3_cad_add(&s, 1, t, true);
        }
        CHECK(kat_c3_cad_steps(&c, t) > 2.5f && kat_c3_cad_steps(&c, t) < 2.9f);
        CHECK(kat_c3_cad_speed(&c, t) > 2.5f && kat_c3_cad_speed(&c, t) < 3.3f);    /* past the dash speed of 2.5 */
        CHECK(kat_c3_cad_speed(&s, t) == 0 && kat_c3_cad_speed(&c, t + 2.0) == 0);
    }
    KatReader *a = kat_reader_open("C3RA00000001", "One", 1.0f);   /* player 1 */
    KatReader *b = kat_reader_open("", "Two", 2.0f);
    KatReader *off = kat_reader_open("off", "Nobody", 1.0f);
    CHECK(a && b && off && a != b);
    KatState sa, sb, so;
    kat_reader_poll(a, &sa, true);
    kat_reader_poll(b, &sb, true);
    kat_reader_poll(off, &so, true);
    CHECK(sa.connected && sa.sim && sa.speed > 5.9f && sa.speed < 6.1f);      /* neither reader sees the other's speed */
    CHECK(sb.connected && sb.sim && sb.speed < -2.9f && sb.speed > -3.1f);
    CHECK(!so.connected && so.speed == 0);                                     /* "off": no treadmill for that player */
    kat_reader_poll(a, &sa, true);
    CHECK(sa.speed > 5.9f && sa.speed < 6.1f);
    char ser[16], other[48];
    kat_reader_using(a, ser, sizeof ser, other, sizeof other);
    CHECK(ser[0] == 0);                                                        /* (no Gateway here: nothing chosen) */
    kat_reader_close(off);
    kat_reader_close(a);
    kat_reader_poll(b, &sb, true);
    CHECK(sb.speed < -2.9f);                                                   /* closing one reader leaves the other running */
    kat_reader_close(b);
    KatReader *c = kat_reader_open("", "Again", 1.0f);                          /* the freed slot is reused: a reader is a cheap object */
    CHECK(c != NULL);
    kat_reader_close(c);
    kat_reader_close(NULL);
    printf("test_kat_readers: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
