/* runtime/xr/xr_controls.c (built with -DXRCTL_PURE): the Touch controllers -> SSHD's Joy-Con pad + dual motion. Drives the script generator's synthetic poses (the same
 * ones LARECOMP_SSHD_XRCTL_SCRIPT plays in the game) through xr_controls_update and checks what the game would read: swing directions, stab, shield bash, spin, the button map,
 * grip zones, tap / hold, recenter, comfort turn, dead zone, tracking loss. No game, no device. */
#include <stdio.h>
#include <string.h>

#include "../../runtime/xr/xr_controls.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct { float wmax[3], wmin[3], amax[3], amin[3], yaw_end, pitch_end; uint64_t buttons_or; int menu, recenter; int32_t lx, ly, rx, ry; float turn; int zone[2]; } Seen;

static XrCtlScript *parse(const char *txt) {
    char err[200] = "";
    XrCtlScript *sc = xr_controls_script_parse(txt, err, sizeof err);
    if (!sc) printf("parse error: %s\n", err);
    return sc;
}
/* plays t0..t1 ms at 250 Hz, collecting the extremes of one hand's feed; the controller state persists in s (so tap / hold timing works) */
static void play(XrCtl *s, const XrCtlScript *sc, double t0, double t1, int hand, Seen *o) {
    memset(o, 0, sizeof *o);
    for (int i = 0; i < 3; i++) o->wmin[i] = o->amin[i] = 1e9f, o->wmax[i] = o->amax[i] = -1e9f;
    for (double t = t0; t <= t1; t += 4.0) {
        StreamPoseMsg p;
        XrCtlOut out;
        xr_controls_script_pose(sc, t, &p);
        xr_controls_update(s, &p, NULL, (uint64_t)(t * 1e6) + 1000000000ull, &out);
        const XrCtlHand *h = &out.hand[hand];
        for (int i = 0; i < 3; i++) {
            if (h->w[i] > o->wmax[i]) o->wmax[i] = h->w[i];
            if (h->w[i] < o->wmin[i]) o->wmin[i] = h->w[i];
            if (h->has_acc && h->a_g[i] > o->amax[i]) o->amax[i] = h->a_g[i];
            if (h->has_acc && h->a_g[i] < o->amin[i]) o->amin[i] = h->a_g[i];
        }
        o->yaw_end = 2.0f * atan2f(h->q[2], h->q[3]) * 57.29578f;      /* about z (up), + = left turn */
        o->pitch_end = 2.0f * atan2f(h->q[0], h->q[3]) * 57.29578f;    /* about x (right): + = tip up */
        o->buttons_or |= out.pad.buttons;
        o->menu |= out.menu_request, o->recenter |= out.recenter;
        o->lx = out.pad.lx, o->ly = out.pad.ly, o->rx = out.pad.rx, o->ry = out.pad.ry, o->turn += out.turn_deg;
        o->zone[0] = out.zone[0], o->zone[1] = out.zone[1];
    }
}
static XrCtl fresh(int turn_mode) {
    XrCtl s;
    XrCtlConfig c;
    xr_controls_config_default(&c);
    c.turn_mode = turn_mode;
    xr_controls_init(&s, &c);
    return s;
}
static float absmax(const float *mn, const float *mx, int i) { return fabsf(mn[i]) > fabsf(mx[i]) ? fabsf(mn[i]) : fabsf(mx[i]); }

/* a right hand with the aim ray `pitch` degrees above level (0: the seen sword upright), at height y (the eyes at 1.65), moving and turning */
static void sky_pose(StreamPoseMsg *m, float pitch, float y, float speed, float rate, int press) {
    memset(m, 0, sizeof *m);
    m->flags = STREAM_POSE_HEAD_VALID | STREAM_POSE_L_VALID | STREAM_POSE_R_VALID;
    m->head.p[1] = 1.65f, m->head.q[3] = 1;
    for (int h = 0; h < 2; h++) m->ctl[h].aim.q[3] = m->ctl[h].grip.q[3] = 1, m->ctl[h].grip.p[0] = h ? 0.25f : -0.25f, m->ctl[h].grip.p[1] = 1.0f, m->ctl[h].grip.p[2] = -0.3f;
    StreamController *r = &m->ctl[1];
    float a = (pitch + 45.0f) * 0.01745329f * 0.5f;   /* `pitch`: of the SEEN blade, 0 = upright (it stands 45 degrees back from the aim ray) */
    r->aim.q[0] = sinf(a), r->aim.q[3] = cosf(a);
    r->grip.p[1] = y, r->lin_vel[1] = speed, r->ang_vel[0] = rate;
    if (press == 1) r->trigger = 1;
    if (press == 2) r->squeeze = 1;
    if (press == 3) m->ctl[0].buttons = STREAM_BTN_MENU;
}
static bool sky_run(XrCtl *s, float pitch, float y, int press) {   /* half a second still in that pose: raised at the end? (the clock runs on across calls) */
    static uint64_t t = 1000000000ull;
    StreamPoseMsg m;
    XrCtlOut o;
    for (int i = 0; i < 36; i++, t += 14000000ull) { sky_pose(&m, pitch, y, 0, 0, press); xr_controls_update(s, &m, NULL, t, &o); }
    return o.raised;
}
static float quat_deg(const float a[4], const float b[4]) {
    float d = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    return 2.0f * acosf(d > 1 ? 1 : d) * 57.29578f;
}
int main(void) {
    XrCtl s;
    Seen o;
    XrCtlScript *sc;

    {   /* sneaking: the left stick's click, on and off; the stick is held under a slow walk; both clicks (recenter) do not toggle it; a dash ends it; off the ground it is the game's click */
        StreamPoseMsg p; XrCtlOut out; uint64_t t = 1000000000ull;
        memset(&p, 0, sizeof p);
        xr_controls_init(&s, NULL);
#define STEP(L, R, Y) (p.ctl[0].buttons = (L), p.ctl[1].buttons = (R), p.ctl[0].stick_y = (Y), t += 20000000ull, xr_controls_update(&s, &p, NULL, t, &out))
        s.test_crouch_ok = true;
        STEP(STREAM_BTN_STICK, 0, 0); CHECK(!out.crouch); CHECK(!(out.pad.buttons & (1ull << XB_LSTICK)));
        STEP(0, 0, 1.0f); CHECK(out.crouch); CHECK(out.pad.ly > 9000 && out.pad.ly < 16000);
        STEP(0, 0, 0.2f); CHECK(out.pad.ly > 0 && out.pad.ly < 9000);
        STEP(STREAM_BTN_STICK, 0, 1.0f); STEP(0, 0, 1.0f); CHECK(!out.crouch); CHECK(out.pad.ly > 32000);
        STEP(STREAM_BTN_STICK, 0, 0); STEP(STREAM_BTN_STICK, STREAM_BTN_STICK, 0); STEP(STREAM_BTN_STICK, 0, 0); STEP(0, 0, 0); CHECK(!out.crouch);
        STEP(STREAM_BTN_STICK, 0, 0); STEP(0, 0, 0); CHECK(out.crouch);
        STEP(0, STREAM_BTN_B_Y, 0); CHECK(out.crouch);
        STEP(0, STREAM_BTN_A_X, 1.0f); CHECK(out.crouch);   /* (A does not dash) */
        STEP(0, STREAM_BTN_B_Y, 1.0f); CHECK(!out.crouch); CHECK(out.pad.ly > 32000);
        STEP(STREAM_BTN_STICK, 0, 0); STEP(0, 0, 0); CHECK(out.crouch);
        s.test_crouch_ok = false;
        STEP(0, 0, 1.0f); CHECK(!out.crouch); CHECK(out.pad.ly > 32000);
        STEP(STREAM_BTN_STICK, 0, 0); CHECK(out.pad.buttons & (1ull << XB_LSTICK)); STEP(0, 0, 0); CHECK(!out.crouch);
#undef STEP
    }

    /* a horizontal swing from the right to the left: the stroke (0.25 .. 0.5 s) turns the right Joy-Con LEFT about up: w.z > 0 clearly dominant, ends yawed left */
    sc = parse("swing right left 0\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.wmax[2] > 0.5f);                                  /* > 0.5 rotations/s */
    CHECK(o.wmin[2] > -0.05f);                                /* never the other way during the stroke */
    CHECK(absmax(o.wmin, o.wmax, 0) < 0.25f * o.wmax[2] && absmax(o.wmin, o.wmax, 1) < 0.25f * o.wmax[2]);
    CHECK(o.yaw_end > 40.0f && o.yaw_end < 60.0f);            /* +50 deg */
    /* the stroke's sideways acceleration is on the controller's x (the arc's tangent), not a stab along y */
    CHECK(o.amax[0] > 0.3f || o.amin[0] < -0.3f);
    xr_controls_script_free(sc);

    /* the opposite swing, left to right: w.z < 0 */
    sc = parse("swing right right 0\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.wmin[2] < -0.5f && o.wmax[2] < 0.05f);
    CHECK(o.yaw_end < -40.0f);
    xr_controls_script_free(sc);

    /* a vertical slash from above: the tip goes DOWN: rotation about the controller's x is negative, pitch ends 45 degrees below level */
    sc = parse("swing right down 0\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.wmin[0] < -0.4f && o.wmax[0] < 0.05f);
    CHECK(absmax(o.wmin, o.wmax, 2) < 0.25f * -o.wmin[0] && absmax(o.wmin, o.wmax, 1) < 0.25f * -o.wmin[0]);
    CHECK(o.pitch_end < -30.0f && o.pitch_end > -60.0f);
    xr_controls_script_free(sc);
    sc = parse("swing right up 0\n");   /* and the rising slash is the opposite */
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.wmax[0] > 0.4f && o.wmin[0] > -0.05f);
    xr_controls_script_free(sc);

    /* the four diagonals turn about both axes: up-left = left (+z) and up (+x), down-right = right (-z) and down (-x), and "fast" is a shorter, faster stroke */
    static const struct { const char *g; int sz, sx; } dg[4] = {{"upleft", 1, 1}, {"upright", -1, 1}, {"downleft", 1, -1}, {"downright", -1, -1}};
    for (int i = 0; i < 4; i++) {
        char line[64];
        snprintf(line, sizeof line, "swing right %s 0\n", dg[i].g);
        sc = parse(line);
        s = fresh(XTURN_PASS);
        play(&s, sc, 600, 800, 1, &o);
        CHECK(dg[i].sz > 0 ? o.wmax[2] > 0.3f : o.wmin[2] < -0.3f);
        CHECK(dg[i].sx > 0 ? o.wmax[0] > 0.3f : o.wmin[0] < -0.3f);
        xr_controls_script_free(sc);
    }
    sc = parse("swing right left 0 fast\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 750, 1, &o);
    CHECK(o.wmax[2] > 1.0f);                                  /* the 0.15 s stroke is more than twice the 1 s gesture's speed */
    xr_controls_script_free(sc);

    /* the shield by posture: the left hand held up in front of the chest (y 1.45 against the head's 1.65, 40 cm ahead) is L after 100 ms; at the rest height (1.15) it is not; off with the setting */
    sc = parse("pose left 0 -0.2 1.45 -0.4 0 0 0 1\npose left 1000 -0.2 1.45 -0.4 0 0 0 1\n");
    s = fresh(XTURN_PASS), s.cfg.guard_raise = true;
    play(&s, sc, 0, 1000, 1, &o);
    CHECK(o.buttons_or & XBM(XB_L));
    s = fresh(XTURN_PASS);   /* (default: off, a raised hand is not a deliberate gesture) */
    play(&s, sc, 0, 1000, 1, &o);
    CHECK(!(o.buttons_or & XBM(XB_L)) && o.wmax[0] < 0.01f);
    xr_controls_script_free(sc);
    sc = parse("pose left 0 -0.2 1.15 -0.4 0 0 0 1\npose left 1000 -0.2 1.15 -0.4 0 0 0 1\n");
    s = fresh(XTURN_PASS), s.cfg.guard_raise = true;
    play(&s, sc, 0, 1000, 1, &o);
    CHECK(!(o.buttons_or & XBM(XB_L)));
    xr_controls_script_free(sc);

    /* a thrust: no turn, a strong push away from the player (+y, Switch axes) in the controller's frame, then the pull back is negative */
    sc = parse("swing right thrust 0\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.amax[1] > 3.0f);
    CHECK(absmax(o.wmin, o.wmax, 0) < 0.02f && absmax(o.wmin, o.wmax, 1) < 0.02f && absmax(o.wmin, o.wmax, 2) < 0.02f);
    CHECK(o.amax[1] > 2.0f * fabsf(o.amin[1]) || o.amax[1] > 3.0f);
    xr_controls_script_free(sc);

    /* the left hand's thrust is the shield bash / Nunchuk shake: it reaches hand 0, and hand 1 stays still */
    sc = parse("swing left thrust 0\n");
    s = fresh(XTURN_PASS);
    s.cfg.hold_still = false;   /* (raw feed; the default gate is tested below) */
    play(&s, sc, 600, 800, 0, &o);
    CHECK(o.amax[1] > 3.0f);
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.amax[1] < 0.05f && o.amin[1] > -0.05f);

    /* the default: a forward PUSH of the left hand is the shield bash (the synthetic flick: 3 rev/s about x, 3 g forward), its slow wind-up and return are held still (no accidental shield);
       with LARECOMP_SSHD_BASH_PUSH=0 the push alone does nothing (tested by the first-round suite before the push existed) */
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 550, 0, &o);
    CHECK(o.amax[1] < 0.05f && absmax(o.wmin, o.wmax, 0) < 0.01f);
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 800, 0, &o);
    CHECK(o.amax[1] > 2.9f && absmax(o.wmin, o.wmax, 0) > 2.9f);
    s = fresh(XTURN_PASS), s.test_shield_up = true;
    play(&s, sc, 600, 800, 0, &o);
    CHECK(o.amax[1] > 2.9f);
    xr_controls_script_free(sc);
    /* the Fatal Blow: a downward slash of the RIGHT hand alone reaches the left Joy-Con too (the game wants both) only while the game offers the blow */
    sc = parse("swing right down 0 fast\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 1400, 0, &o);
    CHECK(absmax(o.wmin, o.wmax, 0) < 0.01f && absmax(o.wmin, o.wmax, 1) < 0.01f && absmax(o.wmin, o.wmax, 2) < 0.01f);
    s = fresh(XTURN_PASS), s.test_fatal_offer = true;
    play(&s, sc, 0, 1400, 0, &o);
    CHECK(absmax(o.wmin, o.wmax, 0) > 0.5f || absmax(o.wmin, o.wmax, 1) > 0.5f || absmax(o.wmin, o.wmax, 2) > 0.5f);
    sc = parse("swing left thrust 0\n");
    play(&s, sc, 600, 800, 1, &o);
    CHECK(o.amax[1] < 0.05f && o.amin[1] > -0.05f);
    xr_controls_script_free(sc);
    /* the left grip squeezed (free zone) sends one flick: 3 rev/s about x and 3 g forward for 120 ms */
    sc = parse("press L 100 1000\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 90, 300, 0, &o);
    CHECK(o.wmax[0] > 2.9f && o.amax[1] > 2.9f);
    play(&s, sc, 400, 900, 0, &o);
    CHECK(o.wmax[0] < 0.01f);   /* once per squeeze */
    xr_controls_script_free(sc);

    /* the right grip squeezed at the shoulder draws the sword: motion controls take a 3 rev/s, 3 g flick of the right Joy-Con for it (no Y press) */
    sc = parse("grip right shoulder 100 600\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 90, 400, 1, &o);
    CHECK(o.wmax[0] > 2.9f && o.amax[1] > 2.9f && !(o.buttons_or & XBM(XB_Y)));
    xr_controls_script_free(sc);

    /* both hands swung together = the spin attack: both Joy-Cons turn left */
    sc = parse("swing both left 0\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 600, 800, 0, &o);
    float lw = o.wmax[2];
    play(&s, sc, 600, 800, 1, &o);
    CHECK(lw > 0.5f && o.wmax[2] > 0.5f);
    xr_controls_script_free(sc);

    /* pointing (Beetle / bow / dowsing, Loftwing tilt): a still hand turned 30 degrees left reads +30 about up, and 20 degrees tip-up reads +20 about x; rolled = tilt */
    {
        float yq = 0.25881905f, yw = 0.96592583f;   /* yaw +30: (0, sin15, 0, cos15) */
        XrCtlScript *e = parse("pose right 0 0.25 1.15 -0.3 0 0.25881905 0 0.96592583\npose right 1000 0.25 1.15 -0.3 0 0.25881905 0 0.96592583\n");
        s = fresh(XTURN_PASS);
        play(&s, e, 100, 600, 1, &o);
        CHECK(fabsf(o.yaw_end - 30.0f) < 0.2f);
        CHECK(absmax(o.wmin, o.wmax, 0) < 0.01f && absmax(o.wmin, o.wmax, 2) < 0.01f);
        CHECK(o.amax[1] < 0.05f);                   /* a still hand has no acceleration */
        (void)yq, (void)yw;
        xr_controls_script_free(e);
        e = parse("pose right 0 0.25 1.15 -0.3 0.17364818 0 0 0.98480775\n");   /* +20 about x: tip up */
        s = fresh(XTURN_PASS);
        play(&s, e, 100, 300, 1, &o);
        CHECK(fabsf(o.pitch_end - 20.0f) < 0.2f);
        xr_controls_script_free(e);
        e = parse("pose right 0 0.25 1.15 -0.3 0 0 0.25881905 0.96592583\n");    /* roll 30 about the pointing axis: Loftwing bank */
        s = fresh(XTURN_PASS);
        play(&s, e, 100, 300, 1, &o);
        XrCtlOut ro;
        StreamPoseMsg pm;
        xr_controls_script_pose(e, 100, &pm);
        xr_controls_update(&s, &pm, NULL, 5000000000ull, &ro);
        /* XR roll about z (the controller's -Z is its pointing axis) = Switch rotation about y (away): q.y of the Switch quaternion = -sin(15 deg) */
        CHECK(fabsf(ro.hand[1].q[1]) > 0.2f && fabsf(ro.hand[1].q[0]) < 0.01f && fabsf(ro.hand[1].q[2]) < 0.01f);
        xr_controls_script_free(e);
    }

    /* tracking loss: a hand that is not valid reports "not on" (the game sees a controller at rest, no jump) */
    {
        StreamPoseMsg pm;
        XrCtlOut out;
        sc = parse("swing right left 0\n");
        s = fresh(XTURN_PASS);
        xr_controls_script_pose(sc, 300, &pm);
        pm.flags &= ~STREAM_POSE_R_VALID;
        xr_controls_update(&s, &pm, NULL, 1000000000ull, &out);
        CHECK(!out.hand[1].on && out.hand[0].on);
        xr_controls_script_free(sc);
    }

    /* the button map: every Touch button / trigger / grip, one at a time */
    {
        static const struct { const char *name; int bit; } m[] = {{"A", XB_A}, {"B", XB_B}, {"RS", XB_MINUS} /* right stick click = Minus (map) */, {"ZR", XB_ZR}, {"R", XB_R}, {"LS", XB_LSTICK}, {"ZL", XB_ZL}, {"L", XB_L},
                                                                  {"MENU", XB_PLUS}, {"Y", XB_Y}};
        for (unsigned i = 0; i < sizeof m / sizeof *m; i++) {
            char txt[64];
            snprintf(txt, sizeof txt, "press %s 0 400\n", m[i].name);
            sc = parse(txt);
            s = fresh(XTURN_PASS);
            play(&s, sc, 100, 300, 0, &o);
            CHECK(o.buttons_or == XBM(m[i].bit));
            xr_controls_script_free(sc);
        }
        sc = parse("press MENU 0 400\npress Y 0 400\n");   /* Menu + Y: no longer Minus, just Plus and Y */
        s = fresh(XTURN_PASS);
        play(&s, sc, 100, 300, 0, &o);
        CHECK(o.buttons_or == (XBM(XB_PLUS) | XBM(XB_Y)));
        xr_controls_script_free(sc);
    }

    /* left X: a tap is D-pad down (Fi) on release; held 1 s it is the VR menu request (once) and not a button */
    sc = parse("press X 100 300\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 600, 0, &o);
    CHECK(o.buttons_or == XBM(XB_DOWN) && !o.menu);
    xr_controls_script_free(sc);
    sc = parse("press X 100 1800\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 2500, 0, &o);
    CHECK(o.menu && !(o.buttons_or & XBM(XB_X)));
    xr_controls_script_free(sc);
    /* on the Loftwing left X is the game's X while it is down (the charge), never Fi; held 1 s it still opens the menu; a press begun on foot stays Fi */
    sc = parse("press X 100 300\n");
    s = fresh(XTURN_PASS), s.riding = true;
    play(&s, sc, 0, 200, 0, &o);
    CHECK(o.buttons_or == XBM(XB_X));
    play(&s, sc, 204, 600, 0, &o);
    CHECK(!(o.buttons_or & XBM(XB_DOWN)) && !o.menu);
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 200, 0, &o);
    s.riding = true;
    play(&s, sc, 204, 600, 0, &o);
    CHECK(o.buttons_or == XBM(XB_DOWN));
    xr_controls_script_free(sc);
    sc = parse("press X 100 1800\n");
    s = fresh(XTURN_PASS), s.riding = true;
    play(&s, sc, 0, 2500, 0, &o);
    CHECK(o.menu && (o.buttons_or & XBM(XB_X)) && !(o.buttons_or & XBM(XB_DOWN)));
    xr_controls_script_free(sc);

    /* both thumbstick clicks held 1 s: recenter, and the clicks are not sent to the game */
    sc = parse("press LS 100 1500\npress RS 100 1500\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 2000, 0, &o);
    CHECK(o.recenter && !(o.buttons_or & (XBM(XB_LSTICK) | XBM(XB_RSTICK))));
    xr_controls_script_free(sc);

    /* grips by zone: free = L / R; right at the shoulder = a tap of Y (draw), right at the hip = X held (harp), left at the hip = D-pad up held (look, dowse) */
    sc = parse("grip right none 100 800\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 1000, 1, &o);
    CHECK(o.buttons_or == XBM(XB_R));
    xr_controls_script_free(sc);
    sc = parse("grip right shoulder 100 800\n");
    s = fresh(XTURN_PASS);
    s.cfg.hold_still = false;   /* (button play: the Y tap; with motion controls it is the draw flick, below) */
    play(&s, sc, 0, 1000, 1, &o);
    CHECK(o.buttons_or == XBM(XB_Y) && o.zone[1] == XZ_NONE);   /* (zone resets after the release) */
    xr_controls_script_free(sc);
    sc = parse("grip right hip 100 800\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 600, 1, &o);
    CHECK(o.buttons_or == XBM(XB_X) && o.zone[1] == XZ_HIP);
    xr_controls_script_free(sc);
    sc = parse("grip left hip 100 800\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 1000, 0, &o);
    CHECK(o.buttons_or == XBM(XB_UP));
    xr_controls_script_free(sc);
    sc = parse("grip left hip 100 2000\n");   /* held: D-pad up stays down as long as the grip */
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 500, 1, &o);
    play(&s, sc, 1500, 1990, 1, &o);
    CHECK(o.buttons_or == XBM(XB_UP));
    play(&s, sc, 2200, 2500, 1, &o);
    CHECK(o.buttons_or == 0);
    xr_controls_script_free(sc);
    sc = parse("grip left hip 100 130\n");   /* a short squeeze is still a whole tap */
    s = fresh(XTURN_PASS);
    play(&s, sc, 0, 140, 1, &o);
    play(&s, sc, 180, 210, 1, &o);
    CHECK(o.buttons_or == XBM(XB_UP));
    play(&s, sc, 300, 600, 1, &o);
    CHECK(o.buttons_or == 0);
    xr_controls_script_free(sc);
    {   /* the zone geometry itself, head at 1.65 m looking along -z, and turned: the zones follow the head's heading */
        float hp[3] = {0, 1.65f, 0}, hq[4] = {0, 0, 0, 1}, a[3] = {0.2f, 1.7f, 0.2f}, b[3] = {0.2f, 1.1f, 0.1f}, c[3] = {0.25f, 1.15f, -0.3f}, d[3] = {0.2f, 1.7f, -0.2f};
        CHECK(xr_controls_zone(hp, hq, a) == XZ_SHOULDER && xr_controls_zone(hp, hq, b) == XZ_HIP && xr_controls_zone(hp, hq, c) == XZ_NONE && xr_controls_zone(hp, hq, d) == XZ_NONE);
        float tq[4] = {0, 0.70710678f, 0, 0.70710678f};   /* head turned 90 deg left: its "behind" is +x */
        float a2[3] = {0.2f, 1.7f, 0.0f}, a3[3] = {-0.2f, 1.7f, 0.0f};
        CHECK(xr_controls_zone(hp, tq, a2) == XZ_SHOULDER && xr_controls_zone(hp, tq, a3) == XZ_NONE);
    }

    /* triggers: the pull past 0.6 presses, under 0.4 releases, in between holds the state */
    {
        StreamPoseMsg pm;
        XrCtlOut out;
        sc = parse("swing right thrust 5000\n");
        xr_controls_script_pose(sc, 0, &pm);
        s = fresh(XTURN_PASS);
        pm.ctl[1].trigger = 0.5f;
        xr_controls_update(&s, &pm, NULL, 1000000000ull, &out);
        CHECK(!(out.pad.buttons & XBM(XB_ZR)));
        pm.ctl[1].trigger = 0.7f;
        xr_controls_update(&s, &pm, NULL, 1010000000ull, &out);
        CHECK(out.pad.buttons & XBM(XB_ZR));
        pm.ctl[1].trigger = 0.5f;
        xr_controls_update(&s, &pm, NULL, 1020000000ull, &out);
        CHECK(out.pad.buttons & XBM(XB_ZR));
        pm.ctl[1].trigger = 0.3f;
        xr_controls_update(&s, &pm, NULL, 1030000000ull, &out);
        CHECK(!(out.pad.buttons & XBM(XB_ZR)));
        xr_controls_script_free(sc);
    }

    /* sticks: left stick forward = ly 32767; inside the dead zone = 0; the right stick passes in the default mode */
    sc = parse("stick left 0 1 100 400\nstick right 0.05 0.05 100 400\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 150, 300, 0, &o);
    CHECK(o.ly == 32767 && o.lx == 0 && o.rx == 0 && o.ry == 0);
    xr_controls_script_free(sc);
    sc = parse("stick right 1 0 100 400\n");
    s = fresh(XTURN_PASS);
    play(&s, sc, 150, 300, 0, &o);
    CHECK(o.rx == 32767 && o.turn == 0);
    xr_controls_script_free(sc);

    /* comfort turn: snap = one 30 degree step per flick (right stick right = turn right = negative), re-armed on release; the stick is not the game's */
    sc = parse("stick right 1 0 100 500\nstick right -1 0 800 1200\n");
    s = fresh(XTURN_SNAP);
    play(&s, sc, 0, 1500, 0, &o);
    CHECK(fabsf(o.turn - 0.0f) < 0.01f);   /* -30 then +30 */
    CHECK(o.rx == 0);
    play(&s, sc, 0, 600, 0, &o);
    CHECK(fabsf(o.turn - (-30.0f)) < 0.01f);
    xr_controls_script_free(sc);
    /* smooth: 120 deg/s while held: 0.6 s = 72 degrees to the right */
    sc = parse("stick right 1 0 100 700\n");
    s = fresh(XTURN_SMOOTH);
    play(&s, sc, 0, 1000, 0, &o);
    CHECK(fabsf(o.turn - (-72.0f)) < 2.0f);
    xr_controls_script_free(sc);

    /* untrack: the hand reads "not on" only inside the window */
    sc = parse("untrack right 100 300\n");
    s = fresh(XTURN_PASS);
    {
        StreamPoseMsg pm;
        XrCtlOut out;
        xr_controls_script_pose(sc, 200, &pm);
        xr_controls_update(&s, &pm, NULL, 1000000000ull, &out);
        CHECK(!out.hand[1].on && out.hand[0].on);
        xr_controls_script_pose(sc, 400, &pm);
        xr_controls_update(&s, &pm, NULL, 1010000000ull, &out);
        CHECK(out.hand[1].on && out.hand[0].on);
    }
    xr_controls_script_free(sc);

    /* the raised sword (Skyward Strike). A real upright grip: the aim ray about LEVEL (the sword the player sees stands along the aim frame's up), hand at shoulder height, with a hand's tremor */
    {
        StreamPoseMsg pm;
        XrCtlOut out, up, level;
        /* what an upright sword is to the game: the aim ray itself straight up (fed as it is: its seen blade is level, no raised state) */
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        sky_pose(&pm, 45, 1.55f, 0, 0, 0);
        xr_controls_update(&s, &pm, NULL, 1000000000ull, &up);
        CHECK(!up.raised);
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        uint64_t t = 1000000000ull, on_at = 0;
        float prev[4] = {0, 0, 0, 1}, worst = 0;
        for (int i = 0; i < 100; i++, t += 14000000ull) {   /* 1.4 s at 72 Hz: +-1.5 degrees, 0.05 m/s, 15 deg/s of jitter */
            float n = ((i * 37) % 11 - 5) / 5.0f;
            sky_pose(&pm, 5 + 1.5f * n, 1.55f + 0.004f * n, 0.05f * n, 0.26f * n, 0);
            xr_controls_update(&s, &pm, NULL, t, &out);
            if (out.raised && !on_at) on_at = t;
            if (i > 40) { float d = quat_deg(prev, out.hand[1].q); if (d > worst) worst = d; }
            memcpy(prev, out.hand[1].q, sizeof prev);
        }
        CHECK(out.raised && on_at - 1000000000ull >= 150000000ull && on_at - 1000000000ull <= 200000000ull);
        CHECK(worst < 0.1f);                                   /* still: the game allows 1 degree per update */
        CHECK(quat_deg(out.hand[1].q, up.hand[1].q) < 6.0f);   /* upright: the game allows 25 degrees */
        CHECK(out.hand[1].w[0] == 0 && out.hand[1].w[1] == 0 && out.hand[1].w[2] == 0 && out.hand[1].a_g[0] == 0 && out.hand[1].a_g[1] == 0 && out.hand[1].a_g[2] == 0);
        /* a slash out of it: from its first sample the true orientation and turn rate are fed, as if the state had never been */
        sky_pose(&pm, -10, 1.45f, 1.2f, -7.0f, 0);
        xr_controls_update(&s, &pm, NULL, t, &out);
        XrCtl s2 = fresh(XTURN_PASS);
        xr_controls_update(&s2, &pm, NULL, t, &level);
        CHECK(!out.raised && quat_deg(out.hand[1].q, level.hand[1].q) < 0.1f /* acos noise */ && fabsf(out.hand[1].w[0] - level.hand[1].w[0]) < 1e-5f && fabsf(out.hand[1].w[0]) > 0.5f);
        /* hysteresis: in at 30 degrees, held at 42, out at 50 */
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        CHECK(sky_run(&s, 40, 1.55f, 0) == false);   /* 40 degrees does not enter */
        CHECK(sky_run(&s, 30, 1.55f, 0) == true);
        CHECK(sky_run(&s, 42, 1.55f, 0) == true);
        CHECK(sky_run(&s, 50, 1.55f, 0) == false);
        /* never by accident */
        struct { float pitch, y, speed, rate; const char *what; } no[] = {
            {0, 0.95f, 0, 0, "arms hanging"}, {0, 1.20f, 0, 0, "the sword at the hip or chest"}, {-70, 1.55f, 0, 0, "the sword pointing forward"},
            {0, 1.55f, 1.4f, 0, "running, arms pumping"}, {0, 1.55f, 0, 4.0f, "swinging"},
        };
        for (unsigned k = 0; k < sizeof no / sizeof *no; k++) {
            s = fresh(XTURN_PASS), s.test_sky_ok = true;
            bool any = false;
            for (int i = 0; i < 60; i++) { sky_pose(&pm, no[k].pitch, no[k].y, no[k].speed, no[k].rate, 0); xr_controls_update(&s, &pm, NULL, 1000000000ull + i * 14000000ull, &out); any |= out.raised; }
            CHECK(!any);
            if (any) printf("  raised during: %s\n", no[k].what);
        }
        s = fresh(XTURN_PASS);   /* sword on his back, climbing, swimming, a menu: the game says no */
        CHECK(sky_run(&s, 0, 1.55f, 0) == false);
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        CHECK(sky_run(&s, 0, 1.55f, 1) == false);   /* ZR: an item */
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        CHECK(sky_run(&s, 0, 1.55f, 2) == false);   /* the right grip */
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        CHECK(sky_run(&s, 0, 1.55f, 3) == false);   /* the menu button */
        s = fresh(XTURN_PASS), s.test_sky_ok = true, s.cfg.sky_raise = false;
        CHECK(sky_run(&s, 0, 1.55f, 0) == false);
        /* the rumble follows the game's charge: ticks while it fills, one firm pulse when full, none otherwise */
        s = fresh(XTURN_PASS), s.test_sky_ok = true;
        int ticks = 0, full = 0;
        for (int i = 0; i < 300; i++) {
            s.test_sky_charge = i < 20 ? 0 : i < 120 ? 1 : i < 200 ? 2 : 0;
            sky_pose(&pm, 0, 1.55f, 0, 0, 0);
            xr_controls_update(&s, &pm, NULL, 1000000000ull + i * 14000000ull, &out);
            if (out.buzz > 0.5f) full++; else if (out.buzz > 0) ticks++;
        }
        CHECK(full == 1 && ticks >= 10 && ticks <= 13);
    }

    /* a carried thing and a throwing movement: the game gets the overhand gesture (the hand itself still), only while he carries, and then the real hand again */
    {
        XrCtl s = fresh(XTURN_PASS);
        StreamPoseMsg p;
        XrCtlOut out;
        sky_pose(&p, 0, 1.15f, 0, 0, 0);
        float most = 0, after = 0;
        uint64_t t = 1000000000ull;
        for (int i = 0; i < 40; i++, t += 14000000ull) xr_controls_update(&s, &p, NULL, t, &out), most = fmaxf(most, fabsf(out.hand[1].w[0]));
        CHECK(most < 0.05f);
        s.test_throw = true;   /* (not carrying: nothing) */
        for (int i = 0; i < 40; i++, t += 14000000ull) xr_controls_update(&s, &p, NULL, t, &out), most = fmaxf(most, fabsf(out.hand[1].w[0]));
        CHECK(most < 0.05f && s.throw_ns == 0);
        s.test_carry = true, s.test_throw = true;
        for (int i = 0; i < 40; i++, t += 14000000ull) xr_controls_update(&s, &p, NULL, t, &out), most = fmaxf(most, fabsf(out.hand[1].w[0]));
        CHECK(most > 0.2f && s.throw_ns != 0);   /* 0.56 s in: tipping up, over the 0.2 rot/s of a real overhand wind-up */
        s.test_carry = false;   /* he let go */
        for (int i = 0; i < 3; i++, t += 14000000ull) xr_controls_update(&s, &p, NULL, t, &out);
        after = fabsf(out.hand[1].w[0]);
        CHECK(after < 0.05f && s.throw_ns == 0);
    }

    /* the script's clock: wall time while the game presents, standing with the game */
    {
        XrCtlClock k = {0}, w = {0};
        uint64_t n = 5000000000ull, f = 100;
        double t = 0, tw = 0;
        for (int i = 0; i < 1000; i++, n += 4000000ull) { if (i % 4 == 0) f++; t = xr_controls_script_clock(&k, n, f, false), tw = xr_controls_script_clock(&w, n, f, true); }
        CHECK(fabs(t - 3996.0) < 0.01 && fabs(tw - 3996.0) < 0.01 && k.stood < 0.01);
        for (int i = 0; i < 4500; i++, n += 4000000ull) t = xr_controls_script_clock(&k, n, f, false), tw = xr_controls_script_clock(&w, n, f, true);   /* 18 s in one present */
        CHECK(t > 3996.0 && t < 3996.0 + 160.0 && tw > 21990.0);
        CHECK(fabs(t + k.stood - tw) < 0.01);
        double at = t;
        for (int i = 0; i < 250; i++, n += 4000000ull) { if (i % 4 == 0) f++; t = xr_controls_script_clock(&k, n, f, false); }   /* it goes on */
        CHECK(t - at > 990.0 && t - at < 1010.0);
        at = t, n += 18000000000ull, f++;   /* the script's own thread did not run for 18 s */
        t = xr_controls_script_clock(&k, n, f, false);
        CHECK(t - at <= XRCTL_CLOCK_GAP_MS + 0.01);
        at = t;   /* a slow but moving game (8 presents a second): the full wall time */
        for (int i = 0; i < 1000; i++, n += 4000000ull) { if (i % 31 == 0) f++; t = xr_controls_script_clock(&k, n, f, false); }
        CHECK(t - at > 3980.0);
    }

    /* bad scripts are refused with a line number */
    {
        char err[200] = "";
        CHECK(xr_controls_script_parse("swing right sideways 10\n", err, sizeof err) == NULL && strstr(err, "line 1"));
        CHECK(xr_controls_script_parse("# ok\nwave\n", err, sizeof err) == NULL && strstr(err, "line 2"));
    }
    printf("test_xr_controls: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
