// sshd-quest VR controls (see xr_controls.h). Ported in structure from the sister Breath of the Wild project's runtime/xr/xr_controls.c (BetterVR 1.0.2 scheme: tap / hold buttons synthesized
// from the raw state, grip actions by body zone, comfort turn, hold-for-menu); the Switch button meaning and the sword / pointer motion are SSHD's.
//
//   Right hand = the sword, 1:1: its aim pose becomes the right Joy-Con's orientation (relative to the reference yaw), the angular velocity and the linear acceleration
//   of the swing / thrust (motion_hands.h), so the game's own motion detector sees the real direction. Left hand = the Nunchuk / shield: raise or shake it for the shield / bash.
//   Both swung together = the spin attack (the game reads both hands). Pointing at things (Beetle, Slingshot, Bow, dowsing) = the right Joy-Con's pointer: the aim pose.
//   Loftwing flight = the right Joy-Con's tilt (its orientation).
//
//   Touch                         Joy-Con pad (input.c BTN_*)            Touch                         Joy-Con pad
//   right A / B                   A / B (hold B = dash)                  left X tap / hold 1 s         X / VR menu request
//   right trigger                 ZR (use the held item)                 left Y                        Y (center the aim)         
//   left trigger                  ZL (Z-target)                          left Menu                     Plus (pause / Gear)
//   left stick                    move (click: sneak)                    right stick                   the game's right stick (click: Fi), or comfort turn (snap / smooth)
//   left grip, free               L (shield)                             right grip, free              R
//   right grip at the shoulder    tap: Y (draw / sheathe the sword)      right grip at the hip         hold X (harp, charge)  
//   left grip at the hip          hold D-pad up (look, dowse)            both stick clicks held 1 s    recenter
//   on the Loftwing: left X       X at once (the charge)                 (on foot a tap is D-pad down: Fi)
//   The grip zones are BetterVR's: shoulder = behind the head and within 0.35 m of it; hip = 0.45 m or more under the head and behind it (heading frame).
//   The SSHD button for each action is a guess from the HD button layout until it is checked on a pad: the XA_* macros below are the only place to change.
#include "xr_controls.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XA_USE_ITEM XB_ZR
#define XA_TARGET XB_ZL
#define XA_SHIELD XB_L
#define XA_RGRIP XB_R
#define XA_DRAW XB_Y
#define XA_ITEMWHEEL XB_X
#define XA_POUCH XB_UP
#define PULSE_NS 120000000ull    // a synthesized tap (the game polls once a frame: 4 frames at 36 fps)
#define MENU_HOLD_NS 1000000000ull
#define SHIELD_FLICK_NS 120000000ull   // (the VR fork's measurement: 3 rev/s about x with 3 g forward for 120 ms is what the game takes as the shield flick)
#define DRAW_FLICK_NS 150000000ull      // (a 3 rev/s, 3 g flick of the right Joy-Con draws the sword: the VR fork's measurement)
#define BASH_WINDOW_NS 150000000ull
#define BASH_SPEED 1.5f                 // m/s forward of the left hand with the shield up
#define SPIN_SPEED 1.5f                 // m/s of each hand together
#define BASH_PUSH 1.5f                  // m/s forward of the left hand: a shield bash
#define BASH_REFRACT_NS 500000000ull
#define FATAL_STAB 0.4f                 // m/s downward of the right hand while the Fatal Blow is offered: its motion is the left Joy-Con's too from there on
#define FATAL_WINDOW_NS 250000000ull
// The raised sword (Skyward Strike). The game charges only while ITS blade is within 25 degrees of the world's up and its sword sensor turns 1 degree per update or less (main+0xabfe2c..0xac087c).
// We feed it the AIM pose as the Joy-Con, whose long axis is the game's blade; the sword the player SEES is drawn in the fist, along the aim frame's up: about a right angle apart. So a player who
// holds the visible sword upright points the game's one forward, and a real hand also never stays within 1 degree. While the SEEN blade is held upright (below), the game is given an upright, still
// sword instead. Only then: everything else is fed as before. Directions in the aim frame (x right, y up, z back), measured in the running game (LARECOMP_SSHD_SKY_LOG):
static const float SKY_SEEN[3] = {0, 0.7071f, -0.7071f};   // the blade the player sees: halfway between the aim frame's up and forward (measured on the Quest 3)
static const float SKY_GAME[3] = {0, 0, -1.0f};    // the blade the game makes of the Joy-Con
#define SKY_IN_DEG 35.0f        // the seen blade this near to straight up: in ...
#define SKY_OUT_DEG 45.0f       // ... and out beyond this
#define SKY_IN_BELOW 0.35f      // the grip at most this far under the eyes (shoulder height), in; SKY_OUT_BELOW: out
#define SKY_OUT_BELOW 0.45f
#define SKY_IN_SPEED 0.35f      // m/s and rad/s of a hand held up: tremor and settling are far under these (physiological tremor: about a degree of amplitude, a few cm/s), a slash far over
#define SKY_IN_RATE 1.05f       // 60 deg/s
#define SKY_OUT_SPEED 0.7f
#define SKY_OUT_RATE 2.6f       // 150 deg/s
#define SKY_HOLD_NS 150000000ull
#define SKY_EASE_S 0.25f

// ---- small quaternion / vector helpers (x y z w)
static void qmul(const float a[4], const float b[4], float o[4]) {
    float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
          z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    o[0] = x, o[1] = y, o[2] = z, o[3] = w;
}
static void qrot(const float q[4], const float v[3], float o[3]) {   // q v q*
    float ux = q[0], uy = q[1], uz = q[2], w = q[3];
    float cx = uy * v[2] - uz * v[1] + w * v[0], cy = uz * v[0] - ux * v[2] + w * v[1], cz = ux * v[1] - uy * v[0] + w * v[2];
    o[0] = v[0] + 2 * (uy * cz - uz * cy), o[1] = v[1] + 2 * (uz * cx - ux * cz), o[2] = v[2] + 2 * (ux * cy - uy * cx);
}
static float yaw_of(const float q[4]) { return atan2f(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[1] * q[1] + q[0] * q[0])); }

void xr_controls_config_default(XrCtlConfig *c) {
    memset(c, 0, sizeof *c);
    c->turn_mode = XTURN_PASS, c->snap_deg = 30.0f, c->smooth_deg_s = 120.0f, c->dead = 0.12f, c->guard_raise = false, c->guard_up_m = 0.40f, c->hold_still = true, c->sky_raise = true;
}
void xr_controls_config_env(XrCtlConfig *c) {
    const char *e = getenv("LARECOMP_SSHD_XR_TURN");
    if (e) c->turn_mode = !strcmp(e, "snap") ? XTURN_SNAP : !strcmp(e, "smooth") ? XTURN_SMOOTH : XTURN_PASS;
    if ((e = getenv("LARECOMP_SSHD_XR_SNAP_DEG")) && atof(e) > 0) c->snap_deg = (float)atof(e);
    if ((e = getenv("LARECOMP_SSHD_SHIELD_RAISE"))) c->guard_raise = atoi(e) != 0;   // (off by default: raising the hand is too easy to do by accident; the left grip is the deliberate shield gesture)
    if ((e = getenv("LARECOMP_SSHD_LEFT_STILL"))) c->hold_still = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_SKY_RAISE"))) c->sky_raise = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_SHIELD_RAISE_M")) && atof(e) > 0) c->guard_up_m = (float)atof(e);
    if ((e = getenv("LARECOMP_SSHD_XR_SMOOTH_DEG_S")) && atof(e) > 0) c->smooth_deg_s = (float)atof(e);
}
void xr_controls_init(XrCtl *s, const XrCtlConfig *c) {
    memset(s, 0, sizeof *s);
    if (c) s->cfg = *c; else xr_controls_config_default(&s->cfg);
    s->snap_armed = true;
    for (int h = 0; h < 2; h++) motion_accel_reset(&s->acc_f[h]);
}

int xr_controls_zone(const float head_p[3], const float head_q[4], const float hand_p[3]) {
    float d[3] = {hand_p[0] - head_p[0], hand_p[1] - head_p[1], hand_p[2] - head_p[2]}, a = -yaw_of(head_q);
    float c = cosf(a), sn = sinf(a);
    float x = c * d[0] + sn * d[2], z = -sn * d[0] + c * d[2], y = d[1];   // heading frame: -z ahead, +z behind
    if (y <= -0.45f && z >= -0.10f) return XZ_HIP;
    if (z >= 0.0f && sqrtf(x * x + y * y + z * z) <= 0.35f) return XZ_SHOULDER;
    return XZ_NONE;
}

static bool hys(bool *held, float v) {
    if (*held) { if (v < 0.4f) *held = false; }
    else if (v > 0.6f) *held = true;
    return *held;
}
static int32_t stick_axis(float v, float other, float dead) {   // radial dead zone, the travel past it stretched back to full
    float m = sqrtf(v * v + other * other);
    if (m <= dead) return 0;
    float k = fminf((m - dead) / (1.0f - dead), 1.0f) / m;
    return (int32_t)lroundf(v * k * 32767.0f);
}
static void pulse(XrCtl *s, int bit, uint64_t now) { s->pulse_until[bit] = now + PULSE_NS; }

// ---- the last poses as angles, for the Skyward Strike log (runtime/hle/sword_probe.c, LARECOMP_SSHD_SKY_LOG): degrees FROM straight up of the aim ray, of the aim's own up and of the grip's
// -Z (along the handle, toward the thumb), the hand's height under the head (m), its speed (m/s) and turn rate (deg/s). Written by every update, read without a lock (a log).
static struct { float aim[2], aim_up[2], grip[2], below[2], speed[2], rate[2]; bool raised; } g_dbg;
static float from_up(const float q[4], float x, float y, float z) {
    float v[3] = {x, y, z}, o[3];
    qrot(q, v, o);
    float l = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
    return l > 1e-6f ? acosf(fmaxf(-1.0f, fminf(1.0f, o[1] / l))) * 57.29578f : -1.0f;
}
static void dbg_note(const StreamPoseMsg *p) {
    for (int h = 0; h < 2; h++) {
        const StreamController *c = &p->ctl[h];
        g_dbg.aim[h] = from_up(c->aim.q, 0, 0, -1), g_dbg.aim_up[h] = from_up(c->aim.q, 0, 1, 0), g_dbg.grip[h] = from_up(c->grip.q, 0, 0, -1);
        g_dbg.below[h] = p->head.p[1] - c->grip.p[1];
        g_dbg.speed[h] = sqrtf(c->lin_vel[0] * c->lin_vel[0] + c->lin_vel[1] * c->lin_vel[1] + c->lin_vel[2] * c->lin_vel[2]);
        g_dbg.rate[h] = sqrtf(c->ang_vel[0] * c->ang_vel[0] + c->ang_vel[1] * c->ang_vel[1] + c->ang_vel[2] * c->ang_vel[2]) * 57.29578f;
    }
}
void xr_controls_dbg_line(char *b, int n) {
    snprintf(b, (size_t)n, "R aim %.0f aimup %.0f grip %.0f below %.2f m/s %.2f deg/s %.0f raised %d | L aim %.0f grip %.0f below %.2f", (double)g_dbg.aim[1], (double)g_dbg.aim_up[1], (double)g_dbg.grip[1],
             (double)g_dbg.below[1], (double)g_dbg.speed[1], (double)g_dbg.rate[1], (int)g_dbg.raised, (double)g_dbg.aim[0], (double)g_dbg.grip[0], (double)g_dbg.below[0]);
}

#define THROW_GESTURE_NS 900000000ull
static void throw_pose(double t_ms, const float real_q[4], StreamController *out);
static bool throw_take(XrCtl *s) {
#ifndef XRCTL_PURE
    (void)s; extern bool xr_throw_take(void); return xr_throw_take();
#else
    bool k = s->test_throw && s->test_carry; s->test_throw = false; return k;
#endif
}
static bool throw_carrying(const XrCtl *s) {
#ifndef XRCTL_PURE
    (void)s; extern bool xr_throw_carrying(void); return xr_throw_carrying();
#else
    return s->test_carry;
#endif
}

// the raised-sword state of the right hand for this sample: true and the orientation to feed in place of the aim pose (in) / false (out, at once: a slash keeps its true direction from its first frame)
static bool sky_update(XrCtl *s, const StreamPoseMsg *p, uint64_t pad, uint64_t now, float dt, float q[4]) {
    const StreamController *c = &p->ctl[1];
#ifndef XRCTL_PURE
    extern bool sshd_sky_allowed(void);
    bool ok = sshd_sky_allowed();
#else
    bool ok = s->test_sky_ok;
#endif
    // not with an item, a menu / map / Fi / dowsing button, the right grip, or during a flick / bash / spin / Fatal Blow window
    ok = ok && s->cfg.sky_raise && (p->flags & STREAM_POSE_HEAD_VALID) && (p->flags & STREAM_POSE_R_VALID) && !s->held[3] &&
         !(pad & (XBM(XB_ZR) | XBM(XB_A) | XBM(XB_B) | XBM(XB_X) | XBM(XB_Y) | XBM(XB_R) | XBM(XB_PLUS) | XBM(XB_MINUS) | XBM(XB_UP) | XBM(XB_DOWN))) &&
         now >= s->window_until && now >= s->flick_until && now >= s->draw_until && now >= s->fatal_until;
    float seen[3];
    qrot(c->aim.q, SKY_SEEN, seen);
    float tilt = acosf(fmaxf(-1.0f, fminf(1.0f, seen[1]))) * 57.29578f, below = p->head.p[1] - c->grip.p[1];
    float speed = sqrtf(c->lin_vel[0] * c->lin_vel[0] + c->lin_vel[1] * c->lin_vel[1] + c->lin_vel[2] * c->lin_vel[2]);
    float rate = sqrtf(c->ang_vel[0] * c->ang_vel[0] + c->ang_vel[1] * c->ang_vel[1] + c->ang_vel[2] * c->ang_vel[2]);
    bool keep = ok && tilt <= SKY_OUT_DEG && below <= SKY_OUT_BELOW && speed <= SKY_OUT_SPEED && rate <= SKY_OUT_RATE;
    bool enter = ok && tilt <= SKY_IN_DEG && below <= SKY_IN_BELOW && speed <= SKY_IN_SPEED && rate <= SKY_IN_RATE;
    if (s->sky_on && !keep) s->sky_on = false, s->sky_since = 0;
    if (!s->sky_on) {
        s->sky_mix = 0;
        if (!enter) { s->sky_since = 0; return false; }
        if (!s->sky_since) s->sky_since = now;
        if (now - s->sky_since < SKY_HOLD_NS) return false;
        // the upright orientation: the true aim turned the shortest way that puts the GAME's blade straight up; kept as it is from here on (the game's stillness test)
        float g[3];
        qrot(c->aim.q, SKY_GAME, g);
        float ax[3] = {-g[2], 0, g[0]}, al = sqrtf(ax[0] * ax[0] + ax[2] * ax[2]), an = acosf(fmaxf(-1.0f, fminf(1.0f, g[1])));   // g x (0,1,0)
        if (al < 1e-4f) ax[0] = 1, ax[2] = 0, al = 1;
        float half = 0.5f * an, sn = sinf(half) / al, turn[4] = {ax[0] * sn, 0, ax[2] * sn, cosf(half)};
        qmul(turn, c->aim.q, s->sky_q);
        s->sky_on = true;
    }
    s->sky_mix = fminf(1.0f, s->sky_mix + dt / SKY_EASE_S);
    float dot = c->aim.q[0] * s->sky_q[0] + c->aim.q[1] * s->sky_q[1] + c->aim.q[2] * s->sky_q[2] + c->aim.q[3] * s->sky_q[3], sg = dot < 0 ? -1.0f : 1.0f, m = 0;
    for (int i = 0; i < 4; i++) q[i] = s->sky_mix >= 1.0f ? s->sky_q[i] : c->aim.q[i] * sg * (1.0f - s->sky_mix) + s->sky_q[i] * s->sky_mix, m += q[i] * q[i];
    m = sqrtf(m);
    for (int i = 0; i < 4; i++) q[i] /= m;
    return true;
}

void xr_controls_update(XrCtl *s, const StreamPoseMsg *p, const float ref_yaw_q[4], uint64_t now, XrCtlOut *out) {
    memset(out, 0, sizeof *out);
    dbg_note(p);
    const StreamController *l = &p->ctl[0], *r = &p->ctl[1];
    const bool head_ok = (p->flags & STREAM_POSE_HEAD_VALID) != 0;
    uint64_t b = 0;
    bool menu = (l->buttons & STREAM_BTN_MENU) != 0, ly_btn = (l->buttons & STREAM_BTN_B_Y) != 0;
    // ---- direct buttons
    if (r->buttons & STREAM_BTN_A_X) b |= XBM(XB_A);
    if (r->buttons & STREAM_BTN_B_Y) b |= XBM(XB_B);
    // (Menu + Y = Minus is gone: the right stick click is the map now)
    if (ly_btn) b |= XBM(XB_Y);
    if (menu) b |= XBM(XB_PLUS);
    bool zl = hys(&s->held[0], l->trigger), zr = hys(&s->held[1], r->trigger);
    if (zl) b |= XBM(XA_TARGET);
    if (zr) b |= XBM(XA_USE_ITEM);
    // ---- left X: tap = X (on release), held 1 s = the VR menu (once)
    bool xd = (l->buttons & STREAM_BTN_A_X) != 0;
    if (xd && !s->x_down) s->press_ns[0] = now, s->x_menu_fired = false, s->x_ride = s->riding;
    if (xd && !s->x_menu_fired && now - s->press_ns[0] >= MENU_HOLD_NS) s->x_menu_fired = true, out->menu_request = true;
    // left X tap = D-pad down: Fi (talk to Fi, the dowsing target, hints); LARECOMP_SSHD_XTAP=x for the old X
    static int x_fi = -1;
    if (x_fi < 0) { const char *e = getenv("LARECOMP_SSHD_XTAP"); x_fi = !(e && !strcmp(e, "x")); }
    // On the Loftwing X is the game's own X at once, not on release: the charge (with X = Fi the charge has no button). Held 1 s it still opens the VR menu.
    if (s->x_ride) { if (xd && !s->x_menu_fired) b |= XBM(XB_X); }
    else if (!xd && s->x_down && !s->x_menu_fired) pulse(s, x_fi ? XB_DOWN : XB_X, now);
    s->x_down = xd;
    // ---- stick clicks; both held 1 s = recenter (both clicks are then withheld from the game)
    bool lc = (l->buttons & STREAM_BTN_STICK) != 0, rc = (r->buttons & STREAM_BTN_STICK) != 0;
    if (lc && rc) {
        if (!s->press_ns[1]) s->press_ns[1] = now;
        if (!s->rc_fired && now - s->press_ns[1] >= MENU_HOLD_NS) s->rc_fired = true, out->recenter = true;
    } else {
        s->press_ns[1] = 0;
        if (!lc && !rc) s->rc_fired = false;
        // right stick click = Minus (the map); LARECOMP_SSHD_RSTICK=stick keeps the game's own stick click (Fi)
        static int rs_minus = -1;
        if (rs_minus < 0) { const char *e = getenv("LARECOMP_SSHD_RSTICK"); rs_minus = !(e && !strcmp(e, "stick")); }
        if (rc) b |= rs_minus ? XBM(XB_MINUS) : XBM(XB_RSTICK);
    }
    // The left click = sneak, on / off (crouching is needed for catching bugs). Skyward Sword has no
    // crouch and ignores this click with motion controls (measured: no reaction, no bit); its own advice for insects is "slowly approach the insect without being noticed". So: the eye goes
    // down and the stick stays under a slow walk. On release, so that both clicks (recenter) never toggle it. It ends when he dashes (B while walking) or is no longer on foot in the player's hands.
    // Where it cannot be used the click is the game's own as before. LARECOMP_SSHD_CROUCH=0: always the game's.
    {
#ifndef XRCTL_PURE
        extern bool xr_fp_can_crouch(void);
        static int on = -1;
        if (on < 0) { const char *e = getenv("LARECOMP_SSHD_CROUCH"); on = !(e && !strcmp(e, "0")); }
        const bool ok = on && xr_fp_can_crouch();
#else
        const bool ok = s->test_crouch_ok;
#endif
        if (lc && !s->lc_down) s->lc_chord = false;
        if (lc && rc) s->lc_chord = true;
        if (!ok) { if (lc && !rc) b |= XBM(XB_LSTICK); s->crouch = false; }
        else if (!lc && s->lc_down && !s->lc_chord) s->crouch = !s->crouch;
        if (s->crouch && (r->buttons & STREAM_BTN_B_Y) && l->stick_x * l->stick_x + l->stick_y * l->stick_y > 0.25f) s->crouch = false;
        s->lc_down = lc;
        out->crouch = s->crouch;
    }
    // ---- grips: by the body zone they were squeezed in
    for (int h = 0; h < 2; h++) {
        const StreamController *c = h ? r : l;
        bool was = s->held[2 + h], down = hys(&s->held[2 + h], c->squeeze);
        bool vh = (p->flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) != 0;
        if (down && !was) {
            s->zone[h] = (vh && head_ok) ? xr_controls_zone(p->head.p, p->head.q, c->grip.p) : XZ_NONE;
            if (h == 1 && s->zone[h] == XZ_SHOULDER) { if (s->cfg.hold_still) s->draw_until = now + DRAW_FLICK_NS; else pulse(s, XA_DRAW, now); }   // (motion controls: the game draws the sword when the right Joy-Con is swung; Y is not the draw button)
            if (h == 0 && s->zone[h] == XZ_HIP) pulse(s, XA_POUCH, now);   // (a short squeeze is still a whole tap)
        }
        if (!down) { s->zone[h] = XZ_NONE; continue; }
        out->zone[h] = s->zone[h];
        if (h == 1 && s->zone[h] == XZ_HIP) b |= XBM(XA_ITEMWHEEL);
        else if (h == 1 && s->zone[h] == XZ_NONE) b |= XBM(XA_RGRIP);
        else if (h == 0 && s->zone[h] == XZ_HIP) b |= XBM(XA_POUCH);   // (held as long as the grip: looking around and dowsing need D-pad up down)
        else if (h == 0) b |= XBM(XA_SHIELD);
        if (h == 0 && !was && s->zone[h] != XZ_HIP) s->flick_until = now + SHIELD_FLICK_NS;   // (motion controls: the game raises the shield on a flick of the left Joy-Con, not on L)
    }
    // climbing / hanging: a squeeze is a hand on a rung (it pulls, below), not the shield or R
    const bool holding = s->body >= XR_BODY_ROPE_HANG && !s->no_pull;
    if (holding) b &= ~(XBM(XA_SHIELD) | XBM(XA_RGRIP) | XBM(XA_POUCH) | XBM(XA_ITEMWHEEL)), s->flick_until = 0;
    // ---- the shield by posture: the left hand held up in front of the chest (grip within guard_up_m under the head or higher, 12 cm or more ahead of it, in the heading frame) for 100 ms is L,
    // as the left grip squeezed anywhere but the hip is; it drops when the hand goes 10 cm lower. (SSHD's motion controls: L is the shield, a push of the left Joy-Con is the bash.)
    if (s->cfg.guard_raise && head_ok && (p->flags & STREAM_POSE_L_VALID)) {
        float a = -yaw_of(p->head.q), cs = cosf(a), sn = sinf(a);
        float d[3] = {l->grip.p[0] - p->head.p[0], l->grip.p[1] - p->head.p[1], l->grip.p[2] - p->head.p[2]};
        float hx = cs * d[0] + sn * d[2], hz = -sn * d[0] + cs * d[2], hy = d[1];
        bool in = hy > -(s->cfg.guard_up_m + (s->guard ? 0.10f : 0.0f)) && hz < -0.12f && fabsf(hx) < 0.55f;
        if (!in) s->guard = false, s->guard_ns = 0;
        else if (!s->guard) { if (!s->guard_ns) s->guard_ns = now; if (now - s->guard_ns >= 100000000ull) s->guard = true, s->flick_until = now + SHIELD_FLICK_NS; }
        if (s->guard) b |= XBM(XA_SHIELD);
    } else s->guard = false, s->guard_ns = 0;
    for (int i = 0; i < 16; i++) if (s->pulse_until[i] > now) b |= 1ull << i;
    // ---- sticks; the right stick's x turns the view in the comfort modes (and then is not the game's)
    int32_t lx = stick_axis(l->stick_x, l->stick_y, s->cfg.dead), ly = stick_axis(l->stick_y, l->stick_x, s->cfg.dead);
    if (s->crouch) {
        const float cap = (s->crouch_tilt > 0 ? s->crouch_tilt : 0.45f) * 32767.0f, m = sqrtf((float)lx * lx + (float)ly * ly);
        if (m > cap) lx = (int32_t)(lx * cap / m), ly = (int32_t)(ly * cap / m);
    }
    int32_t rx = stick_axis(r->stick_x, r->stick_y, s->cfg.dead), ry = stick_axis(r->stick_y, r->stick_x, s->cfg.dead);
    if (s->cfg.turn_mode == XTURN_SNAP) {
        if (s->snap_armed && fabsf(r->stick_x) > 0.7f) s->snap_armed = false, out->turn_deg = r->stick_x > 0 ? -s->cfg.snap_deg : s->cfg.snap_deg;
        else if (fabsf(r->stick_x) < 0.3f) s->snap_armed = true;
        rx = 0;
    } else if (s->cfg.turn_mode == XTURN_SMOOTH) {
        float dt = s->last_ns && now > s->last_ns ? (float)((now - s->last_ns) * 1e-9) : 0.0f;
        if (dt > 0.2f) dt = 0.0f;
        out->turn_deg = -(float)rx / 32767.0f * s->cfg.smooth_deg_s * dt;
        rx = 0;
    }
    float sky_dt = s->last_ns && now > s->last_ns ? fminf((float)((now - s->last_ns) * 1e-9), 0.05f) : 0.0f;
    s->last_ns = now;
    {   // climbing by pulling (xr_climb.h); a pushed stick wins
        const bool squeeze[2] = {s->held[2] && (p->flags & STREAM_POSE_L_VALID) != 0, s->held[3] && (p->flags & STREAM_POSE_R_VALID) != 0};
        float at[2][3];
        memcpy(at[0], l->grip.p, 12), memcpy(at[1], r->grip.p, 12);
        xr_pull_step(&s->pull, holding && head_ok, squeeze, at, head_ok ? yaw_of(p->head.q) : 0.0f, sky_dt, &lx, &ly);
    }
    out->pad = (XrCtlPad){b, lx, ly, rx, ry};
    float sky_q[4];
    out->raised = sky_update(s, p, b, now, sky_dt, sky_q);
    g_dbg.raised = out->raised;
    {   // the charge of the Skyward Strike felt in the sword hand: a soft tick while it fills, one firm pulse when it is full
#ifndef XRCTL_PURE
        extern int sshd_sky_charge(void);
        int ch = sshd_sky_charge();
#else
        int ch = s->test_sky_charge;
#endif
        if (s->cfg.sky_raise && (p->flags & STREAM_POSE_R_VALID)) {
            if (ch == 2 && s->sky_charge_was != 2) out->buzz = 0.8f, out->buzz_ms = 180;
            else if (ch == 1 && now >= s->buzz_next) out->buzz = 0.15f, out->buzz_ms = 40, s->buzz_next = now + 120000000ull;
        }
        s->sky_charge_was = ch;
    }
#ifndef XRCTL_PURE
    {   // the boss key puzzle (xr_bosskey.c): it fits / it went in
        extern bool xr_bosskey_take_buzz(float *amp, int *ms);
        float a; int ms;
        if (xr_bosskey_take_buzz(&a, &ms)) out->buzz = a, out->buzz_ms = ms;
    }
#endif

    // ---- motion: the controllers' AIM pose (-Z along the pointing ray, +Y up) in tracking space -> Switch axes (x right, y away, z up) = XR (x, -z, y), relative to the reference yaw
    static const float Cq[4] = {-0.70710678f, 0, 0, 0.70710678f}, Ci[4] = {0.70710678f, 0, 0, 0.70710678f};
    float ref[4];
    if (ref_yaw_q) memcpy(ref, ref_yaw_q, sizeof ref);
    else { float yw = head_ok ? yaw_of(p->head.q) : 0.0f; ref[0] = 0, ref[1] = sinf(yw * 0.5f), ref[2] = 0, ref[3] = cosf(yw * 0.5f); }
    float rcj[4] = {-ref[0], -ref[1], -ref[2], ref[3]};
    for (int h = 0; h < 2; h++) {
        bool on = (p->flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) != 0;
        const StreamController *c = h ? r : l;
        // A carried thing and a throwing movement (xr_aim.c): the game is given the overhand gesture instead of the hand's motion
        StreamController made;
        bool throwing = false;
        if (h == 1 && on) {
            if (!s->throw_ns && throw_take(s)) s->throw_ns = now, motion_accel_reset(&s->acc_f[h]);
            if (s->throw_ns) {
                if (now - s->throw_ns > THROW_GESTURE_NS || !throw_carrying(s)) s->throw_ns = 0, motion_accel_reset(&s->acc_f[h]);
                else throw_pose((double)(now - s->throw_ns) * 1e-6, c->aim.q, &made), c = &made, throwing = true;
            }
        }
        const float *aq = c->aim.q;
        XrCtlHand *o = &out->hand[h];
        if (!on || (aq[0] == 0 && aq[1] == 0 && aq[2] == 0 && aq[3] == 0)) {
            o->on = false, o->q[3] = 1;
            motion_accel_reset(&s->acc_f[h]);
            continue;
        }
        float qrel[4], t[4], wrel[3], wb[3], qrcj[4];
        if (h == 1 && out->raised) aq = sky_q;
        qmul(rcj, aq, qrel);
        qmul(Ci, qrel, t);
        qmul(t, Cq, o->q);
        qrcj[0] = -qrel[0], qrcj[1] = -qrel[1], qrcj[2] = -qrel[2], qrcj[3] = qrel[3];
        qrot(rcj, c->ang_vel, wrel);
        qrot(qrcj, wrel, wb);                          // about the controller's own XR axes
        const float k = 1.0f / 6.2831853f;             // rad/s -> rotations/s
        o->w[0] = wb[0] * k, o->w[1] = -wb[2] * k, o->w[2] = wb[1] * k;   // XR (a, b, c) -> Switch (a, -c, b)
        o->on = true;
        float vrel[3];
        qrot(rcj, c->lin_vel, vrel);
        o->has_acc = motion_accel_update(&s->acc_f[h], vrel, now, qrel, o->a_g);
#ifndef XRCTL_PURE
        if (h == 1) {   // (a throwing movement of the carrying hand, xr_aim.c; does nothing with LARECOMP_SSHD_VR_THROW_FEED=0. Always the REAL hand, also under the gesture)
            extern void xr_throw_hand(const float vel[3], float below, const float head_vel[3], uint64_t ns, bool track_only);
            float hy = head_ok ? yaw_of(p->head.q) : 0.0f, hinv[4] = {0, -sinf(hy * 0.5f), 0, cosf(hy * 0.5f)}, hvel[3], real[3];
            qrot(hinv, r->lin_vel, hvel);   // (by the head's own yaw: the frame the hands are placed in)
            qrot(rcj, r->lin_vel, real);
            xr_throw_hand(real, head_ok ? p->head.p[1] - r->grip.p[1] : 0.3f, hvel, now, throwing);
        }
#endif
        if (h == 1 && out->raised) o->w[0] = o->w[1] = o->w[2] = 0, o->a_g[0] = o->a_g[1] = o->a_g[2] = 0;   // (nothing that reads as a swing)
    }
    if (s->body == XR_BODY_ROPE_WALK || s->body == XR_BODY_ROPE_HANG) {
        // a shake of either hand shakes the rope: the game wants a hard flick of the right Joy-Con (a gyro over 2 turns a second), which it is given
        for (int h = 0; h < 2; h++)
            if ((p->flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) && xr_shake_step(&s->shake[h], (h ? r : l)->lin_vel, now)) {
                s->shake_until = now + SHIELD_FLICK_NS, out->buzz = 0.5f, out->buzz_ms = 90;
                if (getenv("LARECOMP_SSHD_ROPE_LOG")) fprintf(stderr, "[rope] shake by hand %d (flick to the game: %d)\n", h, (int)out->hand[1].on), fflush(stderr);
            }
        if (out->hand[1].on && now < s->shake_until) {
            out->hand[1].w[0] = 3.0f, out->hand[1].w[1] = out->hand[1].w[2] = 0;
            out->hand[1].a_g[0] = 0, out->hand[1].a_g[1] = 3.0f, out->hand[1].a_g[2] = 0, out->hand[1].has_acc = true;
        }
        if (s->body == XR_BODY_ROPE_WALK && now >= s->cue_next) {
            const float amp = xr_rope_cue_amp(s->rope_lean, &out->cue_hand);
            if (amp > 0.0f) out->cue = amp, s->cue_next = now + 160000000ull;
        }
    } else s->shake_until = 0;
    if (s->cfg.hold_still && out->hand[1].on && now < s->draw_until) {
        out->hand[1].w[0] = 3.0f, out->hand[1].w[1] = out->hand[1].w[2] = 0;
        out->hand[1].a_g[0] = 0, out->hand[1].a_g[1] = 3.0f, out->hand[1].a_g[2] = 0, out->hand[1].has_acc = true;
    }
    // ---- the left Joy-Con (shield / Nunchuk): its own motion would raise the shield by accident (the VR fork's measurement), so it reaches the game only as (a) the synthetic flick that raises the
    // shield (the left grip or the raised hand), (b) a bash: a thrust forward over BASH_SPEED while the shield is up, or (c) a spin: both hands fast at once. Otherwise gyro and acceleration are 0
    // (the orientation still goes through).
    if (s->cfg.hold_still && out->hand[0].on) {
        XrCtlHand *lh = &out->hand[0];
        float lv[3] = {l->lin_vel[0], l->lin_vel[1], l->lin_vel[2]}, rv[3] = {r->lin_vel[0], r->lin_vel[1], r->lin_vel[2]};
        float ls = sqrtf(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]), rs = sqrtf(rv[0] * rv[0] + rv[1] * rv[1] + rv[2] * rv[2]);
        float fw[3] = {0, 0, -1}, f[3];
        qrot(l->aim.q, fw, f);
        float fwd = lv[0] * f[0] + lv[1] * f[1] + lv[2] * f[2];
#ifndef XRCTL_PURE
        extern bool sshd_shield_raised(void);
        bool up = sshd_shield_raised();
#else
        bool up = s->test_shield_up;
#endif
        if ((up && fwd > BASH_SPEED) || (ls > SPIN_SPEED && rs > SPIN_SPEED)) s->window_until = now + BASH_WINDOW_NS;
        // The shield bash by a PUSH: the left hand thrust forward (along the controller or along where the head faces, BASH_PUSH m/s or more) while the right hand is not swinging (both fast = a spin)
        // sends the same synthetic flick the grip does. In the game the flick IS the bash: its trigger bit (Link +0x63f1 bit 6) starts action 0x49 with the shield-impact animation
        // (main+0xa535a8: animation 225, MPGUARDSHIELD_IMPACT), whether the shield was up or not. At most one every BASH_REFRACT_NS. LARECOMP_SSHD_BASH_PUSH=0 turns it off.
        {
            static int push_on = -1;
            if (push_on < 0) { const char *e = getenv("LARECOMP_SSHD_BASH_PUSH"); push_on = !(e && atoi(e) == 0); }
            float fwd2 = 0.0f;
            if (head_ok) { float yw = yaw_of(p->head.q); fwd2 = -(lv[0] * sinf(yw) + lv[2] * cosf(yw)); }
            if (push_on && (fwd > BASH_PUSH || fwd2 > BASH_PUSH) && rs < SPIN_SPEED && now >= s->flick_until && now - s->push_ns >= BASH_REFRACT_NS) s->push_ns = now, s->flick_until = now + SHIELD_FLICK_NS, out->bash = true;
        }
        // The Fatal Blow. The game's motion-control input is BOTH Joy-Cons swung together (its spin-attack start, main+0xa6e080, becomes the blow while the target can be finished). Both
        // controllers swung is already let through (above). The natural move in VR is a stab DOWN with the sword hand alone: while the game offers the blow (Link +0x454 bit 0x80000), a
        // right hand moving down (FATAL_STAB m/s or more) has its motion copied onto the left Joy-Con for FATAL_WINDOW_NS, so the game reads "both, downward". Never otherwise.
        {
#ifndef XRCTL_PURE
            extern bool sshd_fatal_offered(void);
            bool offer = sshd_fatal_offered();
#else
            bool offer = s->test_fatal_offer;
#endif
            // (from the first of the downward move on, not from its peak: the game starts a plain slash the frame the right Joy-Con's swing is seen, and only takes "both" when the left one
            // swings in the same frames - a blow was lost to that race with a 1.5 m/s threshold. The window is kept when the offer bit drops: the game clears it as the move starts.)
            if (offer && out->hand[1].on && rv[1] < -FATAL_STAB) s->fatal_until = now + FATAL_WINDOW_NS;
        }
        if (now < s->fatal_until && out->hand[1].on) {
            memcpy(lh->w, out->hand[1].w, sizeof lh->w), memcpy(lh->a_g, out->hand[1].a_g, sizeof lh->a_g), lh->has_acc = out->hand[1].has_acc;
            out->fatal = true;
        } else
        if (now < s->flick_until) {
            lh->w[0] = 3.0f, lh->w[1] = lh->w[2] = 0;
            lh->a_g[0] = 0, lh->a_g[1] = 3.0f, lh->a_g[2] = 0, lh->has_acc = true;
        } else if (now >= s->window_until) {
            lh->w[0] = lh->w[1] = lh->w[2] = 0;
            lh->a_g[0] = lh->a_g[1] = lh->a_g[2] = 0;
        }
    }
}

// ================================================================== the synthetic script (LARECOMP_SSHD_XRCTL_SCRIPT)
// Grammar, one per line, # comments, times in ms from the script start:
//   swing <left|right|both> <left|right|down|up|upleft|upright|downleft|downright|thrust> <t> [fast|slow]   a 1.5 s gesture of that hand (wind up 0.6 s, the stroke 0.2 s (fast 0.15, slow 0.4), back 0.7 s): "left" = a horizontal swing from
//                                                             the right to the left, "down" a vertical slash from above, "thrust" a stab forward (50 cm in 0.15 s)
//   press <A B RS ZR R | X Y LS ZL L MENU> <t0> <t1>          hold that Touch button / trigger / grip
//   stick <left|right> <x> <y> <t0> <t1>                       hold the thumbstick (-1..1)
//   grip <left|right> <none|shoulder|hip> <t0> <t1>            squeeze the grip with the hand moved into that body zone
//   pose <left|right> <t> <px py pz> <qx qy qz qw>             a recorded keyframe of the hand's aim pose (tracking space); poses between keys are interpolated, velocities derived
//   motion <left|right> <wx wy wz rev/s> <ax ay az g> <t0> <t1>  (test aid) the hand's gyro / acceleration (Switch axes, g without gravity) are replaced by these in that window: a flick the game must recognise
//   untrack <left|right|both> <t0> <t1>                      the hand(s) lose tracking in that window (the game then sees controllers at rest: menus work with the stick again)
typedef struct { int kind, hand, arg; double t0, t1, v[2], m[6]; } XsItem;
typedef struct { double t, p[3], q[4]; } XsKey;
struct XrCtlScript { XsItem it[512]; int n; XsKey key[2][2048]; int nkey[2]; double end_ms; };
enum { XS_SWING, XS_PRESS, XS_STICK, XS_GRIP, XS_UNTRACK, XS_MOTION };
enum { G_LEFT, G_RIGHT, G_DOWN, G_UP, G_THRUST, G_UPLEFT, G_UPRIGHT, G_DOWNLEFT, G_DOWNRIGHT, G_SHAKE, G_NG };

static const float HEAD_P[3] = {0, 1.65f, 0};
static const float REST_P[2][3] = {{-0.25f, 1.15f, -0.30f}, {0.25f, 1.15f, -0.30f}};
static const float ZONE_P[3][3] = {{0, 0, 0}, {0.2f, 1.7f, 0.2f}, {0.2f, 1.1f, 0.1f}};   // none (unused), shoulder, hip

static double quint(double s) { s = s < 0 ? 0 : s > 1 ? 1 : s; return s * s * s * (10 + s * (-15 + 6 * s)); }
static double g_f1 = 0.25, g_f2 = 0.5;   // fractions of a gesture where the wind-up ends and the stroke ends (set per call by hand_pose)
static double seg3(double tau, double a, double b, double c) {   // 0 -> a over [0,f1], a -> b over [f1,f2] (the fast stroke), b -> c over [f2,1]
    if (tau < g_f1) return a * quint(tau / g_f1);
    if (tau < g_f2) return a + (b - a) * quint((tau - g_f1) / (g_f2 - g_f1));
    return b + (c - b) * quint((tau - g_f2) / (1.0 - g_f2));
}
static void gesture_pose(int g, double tau, const float rest[3], float p[3], float q[4]) {
    const double D = 3.14159265358979 / 180.0;
    double yaw = 0, pitch = 0, back = 0;
    // yaw + = the aim turns to the LEFT, pitch + = it tilts UP. A stroke runs from one end of the arc to the other: "left" moves the blade from the right to the left.
    switch (g) {
    case G_LEFT: yaw = seg3(tau, -50 * D, 50 * D, 0); break;
    case G_RIGHT: yaw = seg3(tau, 50 * D, -50 * D, 0); break;
    case G_DOWN: pitch = seg3(tau, 50 * D, -45 * D, 0); break;
    case G_UP: pitch = seg3(tau, -45 * D, 50 * D, 0); break;
    case G_THRUST: back = seg3(tau, -0.15, -0.95, 0); break;   // from an arm already 15 cm out, 0.8 m in 0.12 s (12 m/s peak): a stroke from 12 cm behind rest with 0.2 s or 0.12 s was recognised about one time in three, this one every time in the Quest test
    case G_UPLEFT: yaw = seg3(tau, -45 * D, 45 * D, 0), pitch = seg3(tau, -40 * D, 45 * D, 0); break;     // from the lower right to the upper left
    case G_UPRIGHT: yaw = seg3(tau, 45 * D, -45 * D, 0), pitch = seg3(tau, -40 * D, 45 * D, 0); break;
    case G_DOWNLEFT: yaw = seg3(tau, -45 * D, 45 * D, 0), pitch = seg3(tau, 45 * D, -40 * D, 0); break;   // from the upper right to the lower left
    case G_DOWNRIGHT: yaw = seg3(tau, 45 * D, -45 * D, 0), pitch = seg3(tau, 45 * D, -40 * D, 0); break;
    case G_SHAKE: if (tau > g_f1 && tau < g_f2) pitch = 30 * D * sin(2 * 3.14159265358979 * 3.0 * (tau - g_f1) / (g_f2 - g_f1)); break;   // three quick nods in the stroke window (a shake of the controller)
    }
    const double L = 0.45;
    double dx = -sin(yaw) * cos(pitch), dy = sin(pitch), dz = -cos(yaw) * cos(pitch);
    p[0] = rest[0] + (float)(L * (dx - 0)), p[1] = rest[1] + (float)(L * dy), p[2] = rest[2] + (float)(L * (dz + 1.0) + back);
    float qy[4] = {0, (float)sin(yaw / 2), 0, (float)cos(yaw / 2)}, qp[4] = {(float)sin(pitch / 2), 0, 0, (float)cos(pitch / 2)};
    qmul(qy, qp, q);
}

static void hand_pose(const XrCtlScript *sc, int h, double t, float p[3], float q[4]) {
    memcpy(p, REST_P[h], 12);
    q[0] = q[1] = q[2] = 0, q[3] = 1;
    for (int i = 0; i < sc->n; i++) {
        const XsItem *it = &sc->it[i];
        if (t < it->t0 || t >= it->t1) continue;
        if (it->kind == XS_SWING && (it->hand == h || it->hand == 2)) {
            double tot = it->t1 - it->t0;
            g_f1 = it->v[0] / tot, g_f2 = (it->v[0] + it->v[1]) / tot;   // wind-up and stroke durations (ms) of this gesture
            gesture_pose(it->arg, (t - it->t0) / tot, REST_P[h], p, q);
            if (it->m[0] != 0) {   // ("swing ... <fast|slow|-> <degrees>": the whole gesture turned that far to the right about the vertical through the head, as a person throwing to the side)
                float hy = (float)(-it->m[0] * 0.5 / 57.29578), qy[4] = {0, sinf(hy), 0, cosf(hy)}, pr[3], qr[4];
                qrot(qy, p, pr), qmul(qy, q, qr), memcpy(p, pr, 12), memcpy(q, qr, 16);
            }
        }
        if (it->kind == XS_GRIP && it->hand == h && it->arg != XZ_NONE) memcpy(p, ZONE_P[it->arg], 12), p[0] *= h ? 1.0f : -1.0f;
    }
    int n = sc->nkey[h];
    for (int i = 0; i < sc->n; i++)   // (a gesture that is running is not overwritten by the keys: a script can hold a hand up with keys and swing from there)
        if (sc->it[i].kind == XS_SWING && (sc->it[i].hand == h || sc->it[i].hand == 2) && t >= sc->it[i].t0 && t < sc->it[i].t1) n = 0;
    if (n && (n == 1 || (t >= sc->key[h][0].t && t <= sc->key[h][n - 1].t))) {   // (recorded keys take over inside their time span; one key holds forever)
        const XsKey *k = sc->key[h];
        int i = 0;
        while (i + 1 < n && k[i + 1].t <= t) i++;
        if (t <= k[0].t) for (int j = 0; j < 4; j++) { if (j < 3) p[j] = (float)k[0].p[j]; q[j] = (float)k[0].q[j]; }
        else if (i + 1 >= n) for (int j = 0; j < 4; j++) { if (j < 3) p[j] = (float)k[n - 1].p[j]; q[j] = (float)k[n - 1].q[j]; }
        else {
            double f = (t - k[i].t) / (k[i + 1].t - k[i].t);
            double dotq = k[i].q[0] * k[i + 1].q[0] + k[i].q[1] * k[i + 1].q[1] + k[i].q[2] * k[i + 1].q[2] + k[i].q[3] * k[i + 1].q[3], sg = dotq < 0 ? -1.0 : 1.0, m = 0;
            for (int j = 0; j < 3; j++) p[j] = (float)(k[i].p[j] + (k[i + 1].p[j] - k[i].p[j]) * f);
            for (int j = 0; j < 4; j++) q[j] = (float)(k[i].q[j] * (1 - f) + sg * k[i + 1].q[j] * f), m += (double)q[j] * q[j];
            m = sqrt(m);
            for (int j = 0; j < 4; j++) q[j] = (float)(q[j] / m);
        }
    }
}

void xr_controls_script_pose(const XrCtlScript *sc, double t, StreamPoseMsg *o);
// The right controller t_ms into the script's "swing right down" (wind up 0.6 s, stroke 0.2 s), turned to where the real controller points: the gesture the game throws on.
static void throw_pose(double t_ms, const float real_q[4], StreamController *out) {
    static XrCtlScript g; static StreamPoseMsg m;
    if (!g.n) g.n = 1, g.it[0].kind = XS_SWING, g.it[0].hand = 1, g.it[0].arg = G_DOWN, g.it[0].t0 = 0, g.it[0].t1 = 1500, g.it[0].v[0] = 600, g.it[0].v[1] = 200;
    xr_controls_script_pose(&g, t_ms, &m);
    const float ahead[3] = {0, 0, -1};
    float f[3], v[3];
    qrot(real_q, ahead, f);
    float yaw = f[0] * f[0] + f[2] * f[2] > 1e-6f ? atan2f(-f[0], -f[2]) : 0.0f, h[4] = {0, sinf(yaw / 2), 0, cosf(yaw / 2)};
    *out = m.ctl[1];
    qmul(h, m.ctl[1].aim.q, out->aim.q);
    qrot(h, m.ctl[1].lin_vel, v), memcpy(out->lin_vel, v, 12);
    qrot(h, m.ctl[1].ang_vel, v), memcpy(out->ang_vel, v, 12);
}

void xr_controls_script_pose(const XrCtlScript *sc, double t, StreamPoseMsg *o) {
    memset(o, 0, sizeof *o);
    o->t_ns = (uint64_t)(t * 1e6);
    o->flags = STREAM_POSE_HEAD_VALID | STREAM_POSE_L_VALID | STREAM_POSE_R_VALID;
    memcpy(o->head.p, HEAD_P, 12), o->head.q[3] = 1;
    const double d = 2.0;   // ms: central difference for the velocities
    for (int h = 0; h < 2; h++) {
        StreamController *c = &o->ctl[h];
        float p0[3], q0[4], p1[3], q1[4], p2[3], q2[4];
        hand_pose(sc, h, t, p0, q0), hand_pose(sc, h, t - d, p1, q1), hand_pose(sc, h, t + d, p2, q2);
        memcpy(c->aim.p, p0, 12), memcpy(c->aim.q, q0, 16), memcpy(c->grip.p, p0, 12), memcpy(c->grip.q, q0, 16);
        for (int j = 0; j < 3; j++) c->lin_vel[j] = (float)((p2[j] - p1[j]) / (2 * d * 1e-3));
        float c1[4] = {-q1[0], -q1[1], -q1[2], q1[3]}, dq[4];
        qmul(q2, c1, dq);
        if (dq[3] < 0) for (int j = 0; j < 4; j++) dq[j] = -dq[j];
        for (int j = 0; j < 3; j++) c->ang_vel[j] = (float)(2.0 * dq[j] / (2 * d * 1e-3));
    }
    for (int i = 0; i < sc->n; i++) {
        const XsItem *it = &sc->it[i];
        if (t < it->t0 || t >= it->t1) continue;
        if (it->kind == XS_UNTRACK) {
            if (it->hand != 1) o->flags &= (uint16_t)~STREAM_POSE_L_VALID;
            if (it->hand != 0) o->flags &= (uint16_t)~STREAM_POSE_R_VALID;
            continue;
        }
        StreamController *c = &o->ctl[it->hand & 1];
        if (it->kind == XS_PRESS) {
            switch (it->arg) {
            case 0: c->buttons |= STREAM_BTN_A_X; break;        // A / X
            case 1: c->buttons |= STREAM_BTN_B_Y; break;        // B / Y
            case 2: c->buttons |= STREAM_BTN_STICK; break;      // RS / LS
            case 3: c->trigger = 1; break;                      // ZR / ZL
            case 4: c->squeeze = 1; break;                      // R / L
            case 5: c->buttons |= STREAM_BTN_MENU; break;       // MENU
            }
        } else if (it->kind == XS_STICK) c->stick_x = (float)it->v[0], c->stick_y = (float)it->v[1];
        else if (it->kind == XS_GRIP) c->squeeze = 1;
    }
}

double xr_controls_script_end_ms(const XrCtlScript *sc) { return sc->end_ms; }
double xr_controls_script_clock(XrCtlClock *k, uint64_t now, uint64_t present, bool wall) {
    if (!k->last_ns) k->last_ns = k->present_ns = now, k->present = present;
    double from = (double)(k->last_ns - k->present_ns) * 1e-6;   // how long the shown picture had stood at the last call
    double d = (double)(now - k->last_ns) * 1e-6, add = d;
    if (present != k->present) k->present = present, k->present_ns = now;
    else if (!wall && from + add > XRCTL_CLOCK_GAP_MS) add = from < XRCTL_CLOCK_GAP_MS ? XRCTL_CLOCK_GAP_MS - from : 0.0;
    if (!wall && add > XRCTL_CLOCK_GAP_MS) add = XRCTL_CLOCK_GAP_MS;
    k->last_ns = now, k->t += add, k->stood += d - add;
    return k->t;
}
// the replaced gyro / acceleration of a `motion` line active at t for that hand (test aid)
bool xr_controls_script_motion(const XrCtlScript *sc, double t, int hand, float w[3], float a[3]) {
    for (int i = 0; i < sc->n; i++) {
        const XsItem *it = &sc->it[i];
        if (it->kind != XS_MOTION || it->hand != hand || t < it->t0 || t >= it->t1) continue;
        for (int j = 0; j < 3; j++) w[j] = (float)it->m[j], a[j] = (float)it->m[3 + j];
        return true;
    }
    return false;
}
void xr_controls_script_free(XrCtlScript *sc) { free(sc); }

XrCtlScript *xr_controls_script_parse(const char *text, char *err, int errn) {
    XrCtlScript *sc = calloc(1, sizeof *sc);
    int ln = 0;
    const char *s = text;
    while (*s) {
        char line[256];
        int n = 0;
        while (*s && *s != '\n' && n < 255) line[n++] = *s++;
        while (*s && *s != '\n') s++;
        if (*s) s++;
        line[n] = 0, ln++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char w[8][32];
        int k = sscanf(line, "%31s %31s %31s %31s %31s %31s %31s %31s", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        if (k <= 0) continue;
        XsItem *it = &sc->it[sc->n];
        memset(it, 0, sizeof *it);
        bool ok = false;
        if (!strcmp(w[0], "swing") && k >= 4) {
            static const char *gn[] = {"left", "right", "down", "up", "thrust", "upleft", "upright", "downleft", "downright", "shake"};
            it->kind = XS_SWING, it->hand = !strcmp(w[1], "left") ? 0 : !strcmp(w[1], "right") ? 1 : !strcmp(w[1], "both") ? 2 : -1, it->arg = -1;
            for (int g = 0; g < G_NG; g++) if (!strcmp(w[2], gn[g])) it->arg = g;
            // wind-up 0.6 s (slow: under the game's threshold, so the stroke is the only swing it sees), stroke 0.2 s ("fast" 0.15 s, "slow" 0.4 s), return 0.7 s
            it->v[0] = 600.0, it->v[1] = it->arg == G_SHAKE ? 500.0 : it->arg == G_THRUST ? (k >= 5 && !strcmp(w[4], "slow") ? 200.0 : 120.0) : k >= 5 && !strcmp(w[4], "fast") ? 150.0 : k >= 5 && !strcmp(w[4], "slow") ? 400.0 : 200.0;
            it->t0 = atof(w[3]), it->t1 = it->t0 + it->v[0] + it->v[1] + 700.0;
            it->m[0] = k >= 6 ? atof(w[5]) : 0;
            ok = it->hand >= 0 && it->arg >= 0;
        } else if (!strcmp(w[0], "press") && k >= 4) {
            static const struct { const char *n; int hand, arg; } bn[] = {{"A", 1, 0}, {"B", 1, 1}, {"RS", 1, 2}, {"ZR", 1, 3}, {"R", 1, 4},
                                                                          {"X", 0, 0}, {"Y", 0, 1}, {"LS", 0, 2}, {"ZL", 0, 3}, {"L", 0, 4}, {"MENU", 0, 5}};
            it->kind = XS_PRESS, it->arg = -1;
            for (unsigned i = 0; i < sizeof bn / sizeof *bn; i++) if (!strcmp(w[1], bn[i].n)) it->hand = bn[i].hand, it->arg = bn[i].arg;
            it->t0 = atof(w[2]), it->t1 = atof(w[3]);
            ok = it->arg >= 0 && it->t1 > it->t0;
        } else if (!strcmp(w[0], "stick") && k >= 6) {
            it->kind = XS_STICK, it->hand = !strcmp(w[1], "right"), it->v[0] = atof(w[2]), it->v[1] = atof(w[3]), it->t0 = atof(w[4]), it->t1 = atof(w[5]);
            ok = (!strcmp(w[1], "left") || !strcmp(w[1], "right")) && it->t1 > it->t0;
        } else if (!strcmp(w[0], "grip") && k >= 5) {
            it->kind = XS_GRIP, it->hand = !strcmp(w[1], "right"), it->arg = !strcmp(w[2], "shoulder") ? XZ_SHOULDER : !strcmp(w[2], "hip") ? XZ_HIP : !strcmp(w[2], "none") ? XZ_NONE : -1;
            it->t0 = atof(w[3]), it->t1 = atof(w[4]);
            ok = it->arg >= 0 && it->t1 > it->t0;
        } else if (!strcmp(w[0], "motion")) {
            double v[8];
            if (sscanf(line, "%*s %*s %lf %lf %lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
                it->kind = XS_MOTION, it->hand = !strcmp(w[1], "right");
                for (int j = 0; j < 6; j++) it->m[j] = v[j];
                it->t0 = v[6], it->t1 = v[7];
                ok = it->t1 > it->t0;
            }
        } else if (!strcmp(w[0], "untrack") && k >= 4) {
            it->kind = XS_UNTRACK, it->hand = !strcmp(w[1], "left") ? 0 : !strcmp(w[1], "right") ? 1 : !strcmp(w[1], "both") ? 2 : -1, it->t0 = atof(w[2]), it->t1 = atof(w[3]);
            ok = it->hand >= 0 && it->t1 > it->t0;
        } else if (!strcmp(w[0], "pose")) {
            double v[9];
            if (k >= 3 && sscanf(line, "%*s %*s %lf %lf %lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
                int h = !strcmp(w[1], "right");
                if (sc->nkey[h] < 2048) {
                    XsKey *kk = &sc->key[h][sc->nkey[h]++];
                    kk->t = v[0];
                    for (int j = 0; j < 3; j++) kk->p[j] = v[1 + j];
                    for (int j = 0; j < 4; j++) kk->q[j] = v[4 + j];
                    if (v[0] > sc->end_ms) sc->end_ms = v[0];
                    ok = true;
                    continue;
                }
            }
        }
        if (!ok || sc->n >= 511) {
            if (err && errn) snprintf(err, errn, "line %d: cannot read \"%s\"", ln, line);
            free(sc);
            return NULL;
        }
        if (it->t1 > sc->end_ms) sc->end_ms = it->t1;
        sc->n++;
    }
    return sc;
}

#ifndef XRCTL_PURE
// ================================================================== the game side: apply, and the script thread
#include <pthread.h>

#include "../platform.h"
extern void touch_set_buttons(uint64_t buttons);                      // runtime/hle/input.c
extern void touch_set_sticks(int32_t lx, int32_t ly, int32_t rx, int32_t ry);
extern uint64_t renderer_present_count(void);

static float g_turn_total;
float xr_controls_turn_deg(void) { return g_turn_total; }

extern void input_xr_pad_note(void);   // (runtime/hle/input.c)
void xr_controls_apply(const XrCtlOut *o) {
    input_xr_pad_note();
    touch_set_buttons(o->pad.buttons);
    touch_set_sticks(o->pad.lx, o->pad.ly, o->pad.rx, o->pad.ry);
    for (int h = 0; h < 2; h++) {
        const XrCtlHand *c = &o->hand[h];
        float z4[4] = {0, 0, 0, 1}, z3[3] = {0, 0, 0};
        input_motion_hand(h, c->on, c->on ? c->q : z4, c->on ? c->w : z3);
        if (c->on && c->has_acc) input_motion_hand_accel(h, c->a_g);
    }
    g_turn_total += o->turn_deg;
    { extern void xr_fp_crouch(bool on); xr_fp_crouch(o->crouch); }
}

#ifdef __ANDROID__
#include <android/log.h>
#include <stdarg.h>
static void xrctl_log(const char *fmt, ...) {   // (logcat: stderr is not captured on Android)
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    __android_log_vprint(ANDROID_LOG_INFO, "SkyRecomp", fmt, ap);
    vfprintf(stderr, fmt, ap2);   // (the app's own log file too: probe lines and script lines then sit in one file, in time order)
    va_end(ap2);
    va_end(ap);
}
#else
#define xrctl_log(...) fprintf(stderr, __VA_ARGS__)
#endif
static volatile int g_script_running;   // from the script's start line to "script done": only then is the pad the script's
bool xr_controls_script_running(void) { return g_script_running != 0; }
static void *script_thread(void *arg) {
    XrCtlScript *sc = arg;
    const char *st = getenv("LARECOMP_SSHD_XRCTL_START");
    long start = st ? atol(st) : 0;
    XrCtl ctl;
    XrCtlConfig cfg;
    xr_controls_config_default(&cfg), xr_controls_config_env(&cfg);
    xr_controls_init(&ctl, &cfg);
    {   // LARECOMP_AUTOLOAD_T0=1: the start frame counts from the frame Link is in the loaded stage (as LARECOMP_INPUT does), so one script fits every save
        extern uint64_t autoload_t0(void);
        const char *t0e = getenv("LARECOMP_AUTOLOAD_T0");
        if (t0e && atoi(t0e)) { uint64_t t; while (!(t = autoload_t0())) plat_sleep_until_ns(plat_now_ns() + 20000000ull); start += (long)t; }
    }
    while (renderer_present_count() < (uint64_t)start) plat_sleep_until_ns(plat_now_ns() + 20000000ull);
    uint64_t next = plat_now_ns(), lastlog = 0;
    XrCtlClock clk = {0};   // LARECOMP_SSHD_XRCTL_CLOCK=wall: the plain wall clock, without the game clock
    const char *ce = getenv("LARECOMP_SSHD_XRCTL_CLOCK");
    bool wall = ce && !strcmp(ce, "wall");
    double said = 0;
    g_script_running = 1;
    xrctl_log("[xrctl] script starts (frame %llu), %.1f s long\n", (unsigned long long)renderer_present_count(), xr_controls_script_end_ms(sc) / 1000.0), fflush(stderr);
    for (;;) {
        uint64_t now = plat_now_ns();
        double t = xr_controls_script_clock(&clk, now, renderer_present_count(), wall);
        if (clk.stood > said + 1000.0) said = clk.stood, xrctl_log("[xrctl] t=%.0f f%llu: the game stood still, the script waited (%.1f s so far)\n", t, (unsigned long long)renderer_present_count(), said / 1000.0);
        StreamPoseMsg p;
        XrCtlOut o;
        xr_controls_script_pose(sc, t, &p);
        { extern void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]); xr_fp_hands_pose(&p, NULL); }   // (first person: Link's hands follow the scripted controllers too)
        { extern int xr_fp_body_state(void); ctl.body = xr_fp_body_state(); }
        xr_controls_update(&ctl, &p, NULL, now, &o);
        for (int hh = 0; hh < 2; hh++) {
            float mw[3], ma[3];
            extern bool xr_controls_script_motion(const XrCtlScript *, double, int, float *, float *);
            if (xr_controls_script_motion(sc, t, hh, mw, ma) && o.hand[hh].on) { memcpy(o.hand[hh].w, mw, 12), memcpy(o.hand[hh].a_g, ma, 12), o.hand[hh].has_acc = true; }
        }
        xr_controls_apply(&o);
        {   // the start of every scripted gesture / press, with the present frame, so the game's own log lines can be matched to it
            static double last_t = -1.0;
            for (int i = 0; i < sc->n; i++) {
                const XsItem *it = &sc->it[i];
                if (it->t0 > last_t && it->t0 <= t && it->kind != XS_UNTRACK) {
                    static const char *gn[] = {"left", "right", "down", "up", "thrust", "upleft", "upright", "downleft", "downright", "shake"};
                    static const char *hn[] = {"left", "right", "both"};
                    if (it->kind == XS_SWING) xrctl_log("[xrctl] t=%.0f f%llu: swing %s %s (%.0f ms)\n", it->t0, (unsigned long long)renderer_present_count(), hn[it->hand], gn[it->arg], it->t1 - it->t0);
                    else xrctl_log("[xrctl] t=%.0f f%llu: %s %d (hand %d) until %.0f\n", it->t0, (unsigned long long)renderer_present_count(), it->kind == XS_PRESS ? "press" : it->kind == XS_GRIP ? "grip" : "stick", it->arg, it->hand, it->t1);
                }
            }
            last_t = t;
        }
        if (o.menu_request || o.recenter) xrctl_log("[xrctl] t=%.0f ms: %s\n", t, o.menu_request ? "VR menu requested" : "recenter"), fflush(stderr);
        if (now - lastlog >= 100000000ull && ((o.hand[1].on && (fabsf(o.hand[1].w[0]) + fabsf(o.hand[1].w[1]) + fabsf(o.hand[1].w[2]) > 0.05f || (o.hand[1].has_acc && fabsf(o.hand[1].a_g[1]) > 0.5f))) || o.pad.buttons)) {
            lastlog = now;
            xrctl_log("[xrctl] t=%.0f ms: pad 0x%04llx stick %d,%d  R-hand w %.2f %.2f %.2f rot/s a %.2f %.2f %.2f g\n", t, (unsigned long long)o.pad.buttons, (int)o.pad.lx, (int)o.pad.ly,
                    (double)o.hand[1].w[0], (double)o.hand[1].w[1], (double)o.hand[1].w[2], (double)o.hand[1].a_g[0], (double)o.hand[1].a_g[1], (double)o.hand[1].a_g[2]), fflush(stderr);
        }
        if (t > xr_controls_script_end_ms(sc) + 500.0) break;
        next += 4000000ull;
        plat_sleep_until_ns(next);
    }
    XrCtlOut off;
    memset(&off, 0, sizeof off);
    off.hand[0].q[3] = off.hand[1].q[3] = 1;
    xr_controls_apply(&off);
    g_script_running = 0;
    xrctl_log("[xrctl] script done\n"), fflush(stderr);
    return NULL;
}

void xr_controls_script_tick(void) {
    static int state;   // 0 not looked, 1 running, -1 none
    if (state) return;
    state = -1;
    const char *path = getenv("LARECOMP_SSHD_XRCTL_SCRIPT");
    if (!path || !*path) return;
    FILE *f = fopen(path, "rb");
    if (!f) { xrctl_log("[xrctl] cannot open %s\n", path); return; }
    char *buf = malloc(1 << 20);
    size_t n = fread(buf, 1, (1 << 20) - 1, f);
    fclose(f);
    buf[n] = 0;
    char err[200] = "";
    XrCtlScript *sc = xr_controls_script_parse(buf, err, sizeof err);
    free(buf);
    if (!sc) { xrctl_log("[xrctl] %s: %s\n", path, err), fflush(stderr); return; }
    pthread_t th;
    if (pthread_create(&th, NULL, script_thread, sc) == 0) pthread_detach(th), state = 1;
}
#endif
