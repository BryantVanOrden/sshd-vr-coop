// sshd-quest VR: Touch controllers on the standalone Quest path. An OpenXR action set (oculus/touch_controller: sticks, A/B/X/Y, triggers, grips, stick clicks,
// menu, aim + grip poses) is synced once per display frame by xr.c's frame thread; the result is packed as the same StreamPoseMsg the stream host receives and
// goes through xr_controls_update / xr_controls_apply (runtime/xr/xr_controls.c: the BetterVR-style table in sshd/docs/vr-views-controls.md) into the game's
// pad (touch_set_buttons / sticks) and, with LARECOMP_SSHD_JOYDUAL=1, the dual Joy-Con motion feed.
//   LARECOMP_SSHD_XR_TOUCH=0           off (default on in stereo mode)
//   LARECOMP_SSHD_XR_TOUCH_FAKE=1      test without hands: every 6 s the right A button is held 0.5 s and the left stick pushed up 1 s, as if a controller were active
//                                      (proves the whole path sync -> xr_controls -> pad on a headset nobody wears)
//   LARECOMP_SSHD_XR_PAD_OVERLAY=1     keep the phone's on-screen pad overlay (default: hidden once the controllers are live)
// Nothing is written to the game's pad while no controller is active (controllers off / asleep) or a synthetic script (LARECOMP_SSHD_XRCTL_SCRIPT)
// is running: that script and this code would overwrite each other. The first change of every kind logs one line; xr.c logs a one-line state every 10 s.
#ifdef SKY_XR
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <openxr/openxr.h>
#include "xr_place.h"
#include "xr.h"
#include "xr_client.h"
#include "xr_controls.h"
#include "xr_quest_input.h"
#include "xr_firstperson.h"
#include "../settings.h"
#include "xr_vrcfg.h"
static void qmul(const float a[4], const float b[4], float o[4]) {   // a * b (x y z w)
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void qrot(const float q[4], const float v[3], float o[3]) {   // q * v * q^-1 (x y z w)
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}

extern void touch_overlay_set_enabled(bool enabled);   // runtime/ui/touch_overlay.cpp
extern void touch_set_buttons(uint64_t buttons);       // runtime/hle/input.c
extern void touch_set_sticks(int32_t lx, int32_t ly, int32_t rx, int32_t ry);

enum { A_A, A_B, A_X, A_Y, A_L3, A_R3, A_MENU, A_BOOL_N };
enum { A_TRIG_L, A_TRIG_R, A_SQZ_L, A_SQZ_R, A_FLOAT_N };
enum { A_STICK_L, A_STICK_R, A_VEC_N };

static struct {
    bool tried, ready, off, observe_only, pad_hidden, joydual, ref_set, pad_held;
    XrActionSet set;
    XrAction bools[A_BOOL_N], floats[A_FLOAT_N], vecs[A_VEC_N], aim[2], grip[2];
    XrSpace aim_space[2], grip_space[2];
    XrCtl ctl;
    float ref_q[4];
    uint32_t last_recenter;
    uint64_t syncs, active_syncs, applied, last_log_ns;
    uint64_t last_buttons;
    int32_t last_stick[4];
    int logged;
    bool active_prev;
    XrQinState st;
    XrAction haptic_l;       // the left one (the tightrope's lean)
    XrAction haptic;         // the right hand's rumble (the Skyward Strike's charge)
} Q;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static XrPath xpath(XrInstance inst, const char *s) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(inst, s, &p);
    return p;
}
static XrAction make_action(const char *name, const char *loc, XrActionType t) {
    XrActionCreateInfo ci = {XR_TYPE_ACTION_CREATE_INFO};
    snprintf(ci.actionName, sizeof ci.actionName, "%s", name);
    snprintf(ci.localizedActionName, sizeof ci.localizedActionName, "%s", loc);
    ci.actionType = t;
    XrAction a = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateAction(Q.set, &ci, &a))) xr_log("[qin] xrCreateAction(%s) failed", name);
    return a;
}

static void setup(const XrClientCtx *c) {
    Q.tried = true;
    const char *e = getenv("LARECOMP_SSHD_XR_TOUCH");
    if (e && atoi(e) == 0) { Q.off = true; xr_log("[qin] Touch controllers off (LARECOMP_SSHD_XR_TOUCH=0)"); return; }
    const char *sc = getenv("LARECOMP_SSHD_XRCTL_SCRIPT");
    Q.observe_only = sc && *sc;
    const char *jd = getenv("LARECOMP_SSHD_JOYDUAL");
    Q.joydual = jd ? atoi(jd) != 0 : g_settings.vr_joydual;
    XrActionSetCreateInfo si = {XR_TYPE_ACTION_SET_CREATE_INFO};
    snprintf(si.actionSetName, sizeof si.actionSetName, "sshdplay");
    snprintf(si.localizedActionSetName, sizeof si.localizedActionSetName, "SSHD play");
    if (XR_FAILED(xrCreateActionSet(c->inst, &si, &Q.set))) { xr_log("[qin] xrCreateActionSet failed"); return; }
    static const char *const bn[A_BOOL_N] = {"a", "b", "x", "y", "l3", "r3", "menu"};
    for (int i = 0; i < A_BOOL_N; i++) Q.bools[i] = make_action(bn[i], bn[i], XR_ACTION_TYPE_BOOLEAN_INPUT);
    static const char *const fn[A_FLOAT_N] = {"trigger_l", "trigger_r", "squeeze_l", "squeeze_r"};
    for (int i = 0; i < A_FLOAT_N; i++) Q.floats[i] = make_action(fn[i], fn[i], XR_ACTION_TYPE_FLOAT_INPUT);
    Q.vecs[A_STICK_L] = make_action("stick_l", "Left stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    Q.vecs[A_STICK_R] = make_action("stick_r", "Right stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    Q.aim[0] = make_action("aim_l", "Left aim", XR_ACTION_TYPE_POSE_INPUT);
    Q.aim[1] = make_action("aim_r", "Right aim", XR_ACTION_TYPE_POSE_INPUT);
    Q.grip[0] = make_action("grip_l", "Left grip", XR_ACTION_TYPE_POSE_INPUT);
    Q.grip[1] = make_action("grip_r", "Right grip", XR_ACTION_TYPE_POSE_INPUT);
    Q.haptic = make_action("haptic_r", "Right rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    Q.haptic_l = make_action("haptic_l", "Left rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    const struct { XrAction a; const char *p; } b[] = {
        {Q.haptic,   "/user/hand/right/output/haptic"},
        {Q.haptic_l, "/user/hand/left/output/haptic"},
        {Q.bools[A_A], "/user/hand/right/input/a/click"},          {Q.bools[A_B], "/user/hand/right/input/b/click"},
        {Q.bools[A_X], "/user/hand/left/input/x/click"},           {Q.bools[A_Y], "/user/hand/left/input/y/click"},
        {Q.bools[A_L3], "/user/hand/left/input/thumbstick/click"}, {Q.bools[A_R3], "/user/hand/right/input/thumbstick/click"},
        {Q.bools[A_MENU], "/user/hand/left/input/menu/click"},
        {Q.floats[A_TRIG_L], "/user/hand/left/input/trigger/value"}, {Q.floats[A_TRIG_R], "/user/hand/right/input/trigger/value"},
        {Q.floats[A_SQZ_L], "/user/hand/left/input/squeeze/value"},  {Q.floats[A_SQZ_R], "/user/hand/right/input/squeeze/value"},
        {Q.vecs[A_STICK_L], "/user/hand/left/input/thumbstick"},     {Q.vecs[A_STICK_R], "/user/hand/right/input/thumbstick"},
        {Q.aim[0], "/user/hand/left/input/aim/pose"},   {Q.aim[1], "/user/hand/right/input/aim/pose"},
        {Q.grip[0], "/user/hand/left/input/grip/pose"}, {Q.grip[1], "/user/hand/right/input/grip/pose"},
    };
    XrActionSuggestedBinding sb[sizeof b / sizeof *b];
    for (size_t i = 0; i < sizeof b / sizeof *b; i++) sb[i] = (XrActionSuggestedBinding){b[i].a, xpath(c->inst, b[i].p)};
    XrInteractionProfileSuggestedBinding ib = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    ib.interactionProfile = xpath(c->inst, "/interaction_profiles/oculus/touch_controller");
    ib.suggestedBindings = sb;
    ib.countSuggestedBindings = (uint32_t)(sizeof sb / sizeof *sb);
    XrResult r = xrSuggestInteractionProfileBindings(c->inst, &ib);
    if (XR_FAILED(r)) { xr_log("[qin] xrSuggestInteractionProfileBindings failed (%d)", (int)r); return; }
    XrSessionActionSetsAttachInfo ai = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &Q.set;
    r = xrAttachSessionActionSets(c->session, &ai);
    if (XR_FAILED(r)) { xr_log("[qin] xrAttachSessionActionSets failed (%d)", (int)r); return; }
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo asi = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
        asi.poseInActionSpace.orientation.w = 1;
        asi.action = Q.aim[h];
        if (XR_FAILED(xrCreateActionSpace(c->session, &asi, &Q.aim_space[h]))) Q.aim_space[h] = XR_NULL_HANDLE;
        asi.action = Q.grip[h];
        if (XR_FAILED(xrCreateActionSpace(c->session, &asi, &Q.grip_space[h]))) Q.grip_space[h] = XR_NULL_HANDLE;
    }
    XrCtlConfig cfg;
    xr_controls_config_default(&cfg);
    xr_controls_config_env(&cfg);
    xr_controls_init(&Q.ctl, &cfg);
    Q.ready = true;
    if (!Q.observe_only) xr_vrcfg_set_card_capable(true);
    xr_log("[qin] Touch action set live (oculus/touch_controller: sticks, A/B/X/Y, triggers, grips, stick clicks, menu, aim + grip poses); %s; joydual motion %s",
           Q.observe_only ? "OBSERVE ONLY (LARECOMP_SSHD_XRCTL_SCRIPT is running: the pad is not written)" : "feeding xr_controls -> the game's pad", Q.joydual ? "on" : "off (LARECOMP_SSHD_JOYDUAL=1 for the sword / shield motion)");
}

static bool get_bool(XrSession s, XrAction a, bool *active) {
    XrActionStateBoolean st = {XR_TYPE_ACTION_STATE_BOOLEAN};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    if (XR_FAILED(xrGetActionStateBoolean(s, &gi, &st))) return false;
    if (st.isActive) *active = true;
    return st.isActive && st.currentState;
}
static float get_float(XrSession s, XrAction a, bool *active) {
    XrActionStateFloat st = {XR_TYPE_ACTION_STATE_FLOAT};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    if (XR_FAILED(xrGetActionStateFloat(s, &gi, &st))) return 0;
    if (st.isActive) *active = true;
    return st.isActive ? st.currentState : 0.0f;
}
static void get_vec(XrSession s, XrAction a, float *x, float *y, bool *active) {
    XrActionStateVector2f st = {XR_TYPE_ACTION_STATE_VECTOR2F};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    *x = *y = 0;
    if (XR_SUCCEEDED(xrGetActionStateVector2f(s, &gi, &st)) && st.isActive) *x = st.currentState.x, *y = st.currentState.y, *active = true;
}
static bool locate_pose(XrSpace sp, const XrClientCtx *c, StreamPose *p, float lin[3], float ang[3], bool *tracked) {
    if (sp == XR_NULL_HANDLE) return false;
    XrSpaceVelocity vel = {XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION, &vel};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_FAILED(xrLocateSpace(sp, c->base, c->display, &loc)) || (loc.locationFlags & need) != need) return false;
    if (tracked) *tracked = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) != 0;
    *p = (StreamPose){{loc.pose.position.x, loc.pose.position.y, loc.pose.position.z},
                      {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w}};
    if (lin && (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) lin[0] = vel.linearVelocity.x, lin[1] = vel.linearVelocity.y, lin[2] = vel.linearVelocity.z;
    if (ang && (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT)) ang[0] = vel.angularVelocity.x, ang[1] = vel.angularVelocity.y, ang[2] = vel.angularVelocity.z;
    return true;
}

// ---- the VR menu card (ported from the sister Breath of the Wild project's runtime/xr/xr_remote.c hand_panel_place: PNL_HAND_W_M / PNL_HAND_UP_M): a card 0.34 m wide
// 0.17 m above the LEFT hand, turned to face the head, moving with the hand; the RIGHT controller's ray is the pointer (trigger / A click). Set once per frame
// from the grip pose; xr.c draws the screen image on it while the menu has the controls, the laser below meets it. No left hand: the screen quad as before.
#define CARD_W_M 0.50f   // (0.34 was too small in a play test)
#define CARD_UP_M 0.24f
extern bool menu_input_captured(void);   // runtime/ui/menu.mm
extern bool xr_view_menu_card(void);   // runtime/xr/xr_view.c: the VR menu is open and is shown on the card
static struct { bool on; XrPosef pose; float w, h; } Card;
bool xr_qin_menu_card(XrPosef *pose, float *w, float *h) {
    if (!Card.on) return false;
    *pose = Card.pose, *w = Card.w, *h = Card.h;
    return true;
}
static void card_place(const StreamPoseMsg *m) {
    Card.on = false;
    if (!xr_view_menu_card() || !(m->flags & STREAM_POSE_HEAD_VALID)) return;
    const float *eye = m->head.p;
    float c[3];
    if (m->flags & STREAM_POSE_L_VALID) {
        const float *hp = m->ctl[0].grip.p;
        c[0] = hp[0], c[1] = hp[1] + CARD_UP_M, c[2] = hp[2];
    } else {   // no left hand: straight ahead of the head, a little low
        const float *q = m->head.q;
        float fx = -2.0f * (q[0] * q[2] + q[3] * q[1]), fz = -(1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1])), fl = sqrtf(fx * fx + fz * fz);
        if (fl < 1e-3f) return;
        c[0] = eye[0] + fx / fl * 0.55f, c[1] = eye[1] - 0.12f, c[2] = eye[2] + fz / fl * 0.55f;
    }
    float n[3] = {eye[0] - c[0], eye[1] - c[1], eye[2] - c[2]};   // +Z of the quad: toward the head
    float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (l < 0.05f) return;
    n[0] /= l, n[1] /= l, n[2] /= l;
    float x[3] = {n[2], 0, -n[0]};   // up x n (up = 0,1,0): the card's right
    float xl = sqrtf(x[0] * x[0] + x[2] * x[2]);
    if (xl < 1e-4f) return;   // (looking straight down at the hand)
    x[0] /= xl, x[2] /= xl;
    float y[3] = {n[1] * x[2] - n[2] * x[1], n[2] * x[0] - n[0] * x[2], n[0] * x[1] - n[1] * x[0]};   // n x x
    // rotation matrix columns x, y, n -> quaternion
    float m00 = x[0], m11 = y[1], m22 = n[2], q[4];
    float tr = m00 + m11 + m22;
    if (tr > 0) { float s = sqrtf(tr + 1) * 2; q[3] = 0.25f * s; q[0] = (y[2] - n[1]) / s; q[1] = (n[0] - x[2]) / s; q[2] = (x[1] - y[0]) / s; }
    else if (m00 > m11 && m00 > m22) { float s = sqrtf(1 + m00 - m11 - m22) * 2; q[3] = (y[2] - n[1]) / s; q[0] = 0.25f * s; q[1] = (y[0] + x[1]) / s; q[2] = (n[0] + x[2]) / s; }
    else if (m11 > m22) { float s = sqrtf(1 + m11 - m00 - m22) * 2; q[3] = (n[0] - x[2]) / s; q[0] = (y[0] + x[1]) / s; q[1] = 0.25f * s; q[2] = (n[1] + y[2]) / s; }
    else { float s = sqrtf(1 + m22 - m00 - m11) * 2; q[3] = (x[1] - y[0]) / s; q[0] = (n[0] + x[2]) / s; q[1] = (n[1] + y[2]) / s; q[2] = 0.25f * s; }
    Card.pose = (XrPosef){{q[0], q[1], q[2], q[3]}, {c[0], c[1], c[2]}};
    Card.w = CARD_W_M, Card.h = CARD_W_M * 9.0f / 16.0f;
    Card.on = true;
}

static void pad_release(const char *why) {
    if (!Q.pad_held) return;
    Q.pad_held = false;
    touch_set_buttons(0);
    touch_set_sticks(0, 0, 0, 0);
    xr_log("[qin] pad released (%s)", why);
}

// Test driver with no sshd.env (a normal launch must be testable): while <data root>/xrdrive.txt exists the controllers are synthetic. One line, "<id> <hold ms> <u> <v> <words>":
// the right controller's aim ray is made to meet the screen quad at u, v (0..1; the real laser code then finds it); the words (a b x y menu lt rt lg rg l3 r3, lx= ly= rx= ry=)
// are held for <hold ms> each time <id> changes; rrot= and push= (right hand turned / moved) stay until the next line. No file: nothing here does anything. Written by adb only (the app's own data folder).
static struct { int tick, id, have; float u, v, st[4]; char words[96]; uint64_t until; } Drv;
static void drive_apply(StreamPoseMsg *m, bool *active) {
    if (Drv.tick++ % 6 == 0) {
        FILE *f = fopen("xrdrive.txt", "r");
        Drv.have = f != NULL;
        if (f) {
            int id = 0, ms = 0, used = 0;
            float u = 0, v = 0;
            char line[160] = "";
            if (fgets(line, sizeof line, f) && sscanf(line, "%d %d %f %f %n", &id, &ms, &u, &v, &used) >= 4) {
                Drv.u = u, Drv.v = v;
                if (id != Drv.id) {
                    Drv.id = id, Drv.until = m->t_ns + (uint64_t)ms * 1000000ull;
                    snprintf(Drv.words, sizeof Drv.words, " %s ", line + used);
                    for (char *p = Drv.words; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
                    static const char *const k[4] = {" lx=", " ly=", " rx=", " ry="};
                    for (int i = 0; i < 4; i++) { const char *q = strstr(Drv.words, k[i]); Drv.st[i] = q ? (float)atof(q + 4) : 0.0f; }
                    {   // (" look=<yaw>,<pitch> ": the level head turned; " dist=<units> ": the climbing eye from the wall)
                        extern void xr_stereo_test_look(float, float); extern void xr_fp_test_climb_dist(float);
                        const char *q = strstr(Drv.words, " look="); float a = 0, b = 0;
                        if (q && sscanf(q + 6, "%f,%f", &a, &b) == 2) xr_stereo_test_look(a, b);
                        if ((q = strstr(Drv.words, " dist="))) xr_fp_test_climb_dist((float)atof(q + 6));
                    }
                    xr_log("[qin] xrdrive %d: %d ms, aim %.3f %.3f,%s", id, ms, (double)u, (double)v, Drv.words);
                }
            }
            fclose(f);
        }
    }
    if (!Drv.have || !(m->flags & STREAM_POSE_HEAD_VALID)) return;
    *active = true;
    for (int h = 0; h < 2; h++) m->ctl[h].buttons = 0, m->ctl[h].trigger = m->ctl[h].squeeze = m->ctl[h].stick_x = m->ctl[h].stick_y = 0;
    const float *hq = m->head.q;
    float yaw = atan2f(2.0f * (hq[3] * hq[1] + hq[0] * hq[2]), 1.0f - 2.0f * (hq[1] * hq[1] + hq[0] * hq[0])), cy = cosf(yaw), sy = sinf(yaw);
    for (int h = 0; h < 2; h++) {   // both held in front of the waist
        const char *tq = strstr(Drv.words, " tilt=");   // (tilt=<m>: the right hand this much lower and the left as much higher: the balancing pole on a tightrope)
        const float tilt = tq && m->t_ns < Drv.until ? (float)atof(tq + 6) : 0.0f;
        float ox = h ? 0.20f : -0.20f, oy = -0.35f + (h ? -tilt : tilt), oz = -0.30f;
        if (!h && strstr(Drv.words, " lhip ")) ox = -0.22f, oy = -0.70f, oz = 0.0f;   // (" lhip ": the left hand at the hip; with " lg " that is D-pad up: looking around, dowsing)
        StreamController *k = &m->ctl[h];
        // " pull ": both hands reach up, squeeze and pull down, once a second (climbing by hand); " shake ": the right hand goes to and fro (the rope)
        const float ph = (float)((m->t_ns / 1000000ull) % 1000u) * 0.001f;
        const bool pull = strstr(Drv.words, " pull ") && m->t_ns < Drv.until;
        if (pull) oy = ph < 0.6f ? -0.05f - 0.6f * ph : -0.41f + 0.9f * (ph - 0.6f);
        k->lin_vel[0] = k->lin_vel[1] = k->lin_vel[2] = 0;
        k->ang_vel[0] = k->ang_vel[1] = k->ang_vel[2] = 0;   // (" flick ": the right hand turns 3 times a second about its x for a moment: a flick the game takes, e.g. the leap on vines)
        if (h && strstr(Drv.words, " flick ") && m->t_ns < Drv.until) k->ang_vel[0] = 19.0f * cosf(yaw), k->ang_vel[2] = -19.0f * sinf(yaw), k->lin_vel[2] = (m->t_ns / 100000000ull) & 1 ? 1.5f : -1.5f;
        if (h && strstr(Drv.words, " shake ") && m->t_ns < Drv.until) k->lin_vel[0] = (m->t_ns / 150000000ull) & 1 ? 1.6f : -1.6f;
        k->grip.p[0] = m->head.p[0] + cy * ox + sy * oz, k->grip.p[1] = m->head.p[1] + oy, k->grip.p[2] = m->head.p[2] - sy * ox + cy * oz;
        k->grip.q[0] = 0, k->grip.q[1] = sinf(yaw * 0.5f), k->grip.q[2] = 0, k->grip.q[3] = cosf(yaw * 0.5f);
        if (h) {   // (test) rrot=<x>,<y>,<z>,<degrees>: the right hand turned about that axis of the player's (head's yaw); push=<m>: moved that far forward
            const char *w = strstr(Drv.words, " rrot="), *u = strstr(Drv.words, " push=");
            float a[3], deg;
            if (u) k->grip.p[0] -= sy * (float)atof(u + 6), k->grip.p[2] -= cy * (float)atof(u + 6);
            if (w && sscanf(w + 6, "%f,%f,%f,%f", &a[0], &a[1], &a[2], &deg) == 4) {
                const float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), s = n > 1e-4f ? sinf(deg * 0.00872665f) / n : 0, c = cosf(deg * 0.00872665f);
                const float x = a[0] * s, y = a[1] * s, z = a[2] * s, b = k->grip.q[1], d = k->grip.q[3];   // yaw (0, b, 0, d) x the turn
                k->grip.q[0] = d * x + b * z, k->grip.q[1] = d * y + b * c, k->grip.q[2] = d * z - b * x, k->grip.q[3] = d * c - b * y;
            }
        }
        k->aim = k->grip;
        m->flags |= h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID;
        Q.st.hand_tracked[h] = true;
        xr_fp_hand_tracked(h, true);
    }
    extern bool xr_screen_quad(XrPosef *pose, float *w, float *h);
    XrPosef qp;
    float qw, qh;
    const int dh = strstr(Drv.words, " left ") ? 0 : 1;   // (which hand aims; "left": the right one points at the floor)
    if (dh == 0) m->ctl[1].aim.q[0] = -0.7071f, m->ctl[1].aim.q[1] = 0, m->ctl[1].aim.q[2] = 0, m->ctl[1].aim.q[3] = 0.7071f;
    if (Drv.u >= 0 && xr_screen_quad(&qp, &qw, &qh)) {   // aim at that point of the screen
        const float nq[4] = {qp.orientation.x, qp.orientation.y, qp.orientation.z, qp.orientation.w}, ex[3] = {1, 0, 0}, ey[3] = {0, 1, 0};
        float rx[3], ry[3], d[3], len;
        qrot(nq, ex, rx), qrot(nq, ey, ry);
        const float t[3] = {qp.position.x, qp.position.y, qp.position.z};
        for (int i = 0; i < 3; i++) d[i] = t[i] + rx[i] * (Drv.u - 0.5f) * qw + ry[i] * (0.5f - Drv.v) * qh - m->ctl[dh].aim.p[i];
        len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len > 0.05f) {   // the shortest rotation from -Z onto d
            float q[4] = {d[1] / len, -d[0] / len, 0, 1.0f - d[2] / len}, n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[3] * q[3]);
            if (n > 1e-4f) m->ctl[dh].aim.q[0] = q[0] / n, m->ctl[dh].aim.q[1] = q[1] / n, m->ctl[dh].aim.q[2] = 0, m->ctl[dh].aim.q[3] = q[3] / n;
        }
    }
    if (m->t_ns >= Drv.until) return;
    const char *w = Drv.words;
    m->ctl[1].buttons = (strstr(w, " a ") ? STREAM_BTN_A_X : 0u) | (strstr(w, " b ") ? STREAM_BTN_B_Y : 0u) | (strstr(w, " r3 ") ? STREAM_BTN_STICK : 0u);
    m->ctl[0].buttons = (strstr(w, " x ") ? STREAM_BTN_A_X : 0u) | (strstr(w, " y ") ? STREAM_BTN_B_Y : 0u) | (strstr(w, " l3 ") ? STREAM_BTN_STICK : 0u) |
                        (strstr(w, " menu ") ? STREAM_BTN_MENU : 0u);
    m->ctl[0].trigger = strstr(w, " lt ") ? 1.0f : 0.0f, m->ctl[1].trigger = strstr(w, " rt ") ? 1.0f : 0.0f;
    m->ctl[0].squeeze = strstr(w, " lg ") ? 1.0f : 0.0f, m->ctl[1].squeeze = strstr(w, " rg ") ? 1.0f : 0.0f;
    m->ctl[0].stick_x = Drv.st[0], m->ctl[0].stick_y = Drv.st[1], m->ctl[1].stick_x = Drv.st[2], m->ctl[1].stick_y = Drv.st[3];
    {   // " untilhold ": the sticks go free as soon as he has hold of something (a walk off an edge that must end in the hang)
        extern int xr_fp_body_state(void);
        static int held_id = -1;
        if (strstr(Drv.words, " untilhold ")) {
            if (xr_fp_body_state() >= 2) held_id = Drv.id;
            if (held_id == Drv.id) m->ctl[0].stick_x = m->ctl[0].stick_y = 0;
        }
    }
    if (strstr(Drv.words, " pull ") && (m->t_ns / 1000000ull) % 1000u < 600u) m->ctl[0].squeeze = m->ctl[1].squeeze = 1.0f;
}

void xr_qin_frame(const XrClientCtx *c, bool focused) {
    if (!Q.tried) setup(c);
    if (!Q.ready) return;
    XrActiveActionSet as = {Q.set, XR_NULL_PATH};
    XrActionsSyncInfo sy = {XR_TYPE_ACTIONS_SYNC_INFO};
    sy.countActiveActionSets = 1;
    sy.activeActionSets = &as;
    XrResult sr = xrSyncActions(c->session, &sy);
    Q.syncs++;
    Q.st.syncs = Q.syncs;
    if (sr != XR_SUCCESS || !focused) {   // (XR_SESSION_NOT_FOCUSED is a success code: nothing is pressed then)
        if (Q.active_prev) Q.active_prev = false, pad_release("session not focused");
        Q.st.active = false;
        return;
    }
    StreamPoseMsg m;
    memset(&m, 0, sizeof m);
    m.t_ns = now_ns();
    bool active = false;
    m.ctl[0].buttons = (get_bool(c->session, Q.bools[A_X], &active) ? STREAM_BTN_A_X : 0u) | (get_bool(c->session, Q.bools[A_Y], &active) ? STREAM_BTN_B_Y : 0u) |
                       (get_bool(c->session, Q.bools[A_L3], &active) ? STREAM_BTN_STICK : 0u) | (get_bool(c->session, Q.bools[A_MENU], &active) ? STREAM_BTN_MENU : 0u);
    m.ctl[1].buttons = (get_bool(c->session, Q.bools[A_A], &active) ? STREAM_BTN_A_X : 0u) | (get_bool(c->session, Q.bools[A_B], &active) ? STREAM_BTN_B_Y : 0u) |
                       (get_bool(c->session, Q.bools[A_R3], &active) ? STREAM_BTN_STICK : 0u);
    for (int h = 0; h < 2; h++) {
        m.ctl[h].trigger = get_float(c->session, Q.floats[h ? A_TRIG_R : A_TRIG_L], &active);
        m.ctl[h].squeeze = get_float(c->session, Q.floats[h ? A_SQZ_R : A_SQZ_L], &active);
        get_vec(c->session, Q.vecs[h ? A_STICK_R : A_STICK_L], &m.ctl[h].stick_x, &m.ctl[h].stick_y, &active);
    }
    static int fake = -1;
    if (fake < 0) { const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE"); fake = e ? atoi(e) : 0; }
    if (fake) {   // (a synthetic hand: see the header)
        double ph = fmod((double)m.t_ns * 1e-9, 6.0);
        if (fake != 2 && ph < 0.5) m.ctl[1].buttons |= STREAM_BTN_A_X;   // (LARECOMP_SSHD_XR_TOUCH_FAKE=2: active, no buttons)
        if (fake != 2 && ph >= 2.0 && ph < 3.0) m.ctl[0].stick_y = 1.0f;
        active = true;
        {   // LARECOMP_SSHD_XR_TOUCH_FAKE_KEYS="<what>:<from s>:<seconds>[:<value>],..." (test aid): the fake controllers' buttons, triggers and sticks, seconds from the first sync.
            // what: RT LT (triggers), RG LG (grips), RA RB LX LY (face buttons), RS LS (stick clicks), RSX RSY LSX LSY (stick axes, value -1..1, default 1)
            static struct { char w[4]; float t0, t1, v; } fk[48]; static int nfk = -1; static uint64_t fk0;
            if (nfk < 0) {
                nfk = 0, fk0 = m.t_ns;
                const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_KEYS");
                while (e && *e && nfk < 48) {
                    float a0 = 0, d0 = 0, v0 = 1; char w[8] = "";
                    if (sscanf(e, "%3[A-Z]:%f:%f:%f", w, &a0, &d0, &v0) >= 3) { memcpy(fk[nfk].w, w, 4), fk[nfk].t0 = a0, fk[nfk].t1 = a0 + d0, fk[nfk].v = v0; nfk++; }
                    e = strchr(e, ','); if (e) e++;
                }
            }
            float ts = (float)((double)(m.t_ns - fk0) * 1e-9);
            for (int i = 0; i < nfk; i++) {
                if (ts < fk[i].t0 || ts >= fk[i].t1) continue;
                const char *w = fk[i].w; int h = w[0] == 'R';
                if (!strcmp(w + 1, "T")) m.ctl[h].trigger = 1.0f;
                else if (!strcmp(w + 1, "G")) m.ctl[h].squeeze = 1.0f;
                else if (!strcmp(w + 1, "A") || !strcmp(w + 1, "X")) m.ctl[h].buttons |= STREAM_BTN_A_X;
                else if (!strcmp(w + 1, "B") || !strcmp(w + 1, "Y")) m.ctl[h].buttons |= STREAM_BTN_B_Y;
                else if (!strcmp(w + 1, "S")) m.ctl[h].buttons |= STREAM_BTN_STICK;
                else if (!strcmp(w + 1, "SX")) m.ctl[h].stick_x = fk[i].v;
                else if (!strcmp(w + 1, "SY")) m.ctl[h].stick_y = fk[i].v;
            }
        }
    }
    static float fh[3] = {0.15f, -0.50f, -0.20f}; static int fhand = -1;   // LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS=<x,y,z m>: with the fake, both grips held at that offset from the head (left mirrored in x), in the head's yaw frame: a hand test without anyone holding the controllers
    if (fhand < 0) { const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS"); fhand = e && *e; if (fhand) sscanf(e, "%f,%f,%f", &fh[0], &fh[1], &fh[2]); }
    Q.st.active = active;
    if (active) Q.active_syncs++;
    Q.st.active_syncs = Q.active_syncs;
    // the head (the reference yaw and the grip zones need it)
    XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_SUCCEEDED(xrLocateSpace(c->view, c->base, c->display, &hl)) && (hl.locationFlags & need) == need) {
        m.flags |= STREAM_POSE_HEAD_VALID;
        m.head = (StreamPose){{hl.pose.position.x, hl.pose.position.y, hl.pose.position.z}, {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w}};
    }
    for (int h = 0; h < 2; h++) {
        StreamController *k = &m.ctl[h];
        bool seen = false;
        bool g = locate_pose(Q.grip_space[h], c, &k->grip, k->lin_vel, k->ang_vel, &seen);
        bool a = locate_pose(Q.aim_space[h], c, &k->aim, NULL, NULL, NULL);
        xr_fp_hand_tracked(h, Q.observe_only || (g && seen));   // (first person: a controller out of sight for a while hides its hand; the pad still gets the inferred pose)
        if (!a && g) k->aim = k->grip;
        if (g || a) m.flags |= h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID;
        Q.st.hand_tracked[h] = g || a;
    }
    if (fake && fhand && (m.flags & STREAM_POSE_HEAD_VALID)) {   // (synthetic grips: yaw-aligned offsets from the head, identity orientation in the head's yaw frame)
        const float *q = m.head.q;
        float yaw = atan2f(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[1] * q[1] + q[0] * q[0])), cy = cosf(yaw), sy = sinf(yaw);
        static float cyc_rot[2]; static bool cyc_on;   // (the cycle's pitch / yaw of the right hand, degrees)
        {   // LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS_CYCLE="<x,y,z[,pitch,yaw]>;<x,y,z[,pitch,yaw]>;...[:<seconds>]" (test aid): the fake grips step through these places, <seconds> (4) at
            // each; pitch (+ up) and yaw (+ left) in degrees turn the RIGHT hand there (its aim ray)
            static float cy3[8][5]; static int ncy = -1; static float per = 4.0f; static uint64_t t0;
            if (ncy < 0) {
                ncy = 0;
                const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS_CYCLE");
                while (e && *e && ncy < 8 && sscanf(e, "%f,%f,%f,%f,%f", &cy3[ncy][0], &cy3[ncy][1], &cy3[ncy][2], &cy3[ncy][3], &cy3[ncy][4]) >= 3) { ncy++; e = strchr(e, ';'); if (e) e++; }
                const char *c = (e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS_CYCLE")) ? strrchr(e, ':') : NULL;
                if (c && atof(c + 1) > 0.2) per = (float)atof(c + 1);
                t0 = now_ns();
            }
            if (ncy) { const float *k = cy3[(int)((double)(now_ns() - t0) * 1e-9 / per) % ncy]; memcpy(fh, k, sizeof fh); cyc_rot[0] = k[3], cyc_rot[1] = k[4], cyc_on = true; }
        }
        // LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS_OFF="<from s>:<seconds>[,<from s>:<seconds>...]" (test aid): the fake RIGHT controller is gone in those windows (tracking dropouts), seconds from the first fake pose
        static float offw[6][2]; static int noff = -1; static uint64_t offt;
        if (noff < 0) {
            noff = 0, offt = now_ns();
            const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_HANDS_OFF");
            while (e && *e && noff < 6) { float a0 = 0, d0 = 0; if (sscanf(e, "%f:%f", &a0, &d0) == 2) offw[noff][0] = a0, offw[noff][1] = a0 + d0, noff++; e = strchr(e, ','); if (e) e++; }
        }
        float offs = (float)((double)(now_ns() - offt) * 1e-9);
        bool roff = false;
        for (int i = 0; i < noff; i++) roff |= offs >= offw[i][0] && offs < offw[i][1];
        for (int h = 0; h < 2; h++) {
            if (h == 1 && roff) { m.flags &= ~STREAM_POSE_R_VALID; Q.st.hand_tracked[1] = false; xr_fp_hand_tracked(1, false); continue; }
            float ox = h ? fh[0] : -fh[0], oy = fh[1], oz = fh[2];
            StreamController *k = &m.ctl[h];
            k->grip.p[0] = m.head.p[0] + cy * ox + sy * oz, k->grip.p[1] = m.head.p[1] + oy, k->grip.p[2] = m.head.p[2] - sy * ox + cy * oz;
            k->grip.q[0] = 0, k->grip.q[1] = sinf(yaw * 0.5f), k->grip.q[2] = 0, k->grip.q[3] = cosf(yaw * 0.5f);
            {   // LARECOMP_SSHD_XR_TOUCH_FAKE_ROT=<left roll>,<right roll>[,<pitch>,<yaw>] degrees, in the controller's own frame (roll about its forward axis -Z: + = clockwise seen from behind)
                static float fr[4]; static int frs = -1;
                if (frs < 0) { const char *e = getenv("LARECOMP_SSHD_XR_TOUCH_FAKE_ROT"); frs = e && *e; if (frs) sscanf(e, "%f,%f,%f,%f", &fr[0], &fr[1], &fr[2], &fr[3]); }
                if (frs) {
                    const float D = 0.00872664626f;   // half a degree in radians
                    float qz[4] = {0, 0, -sinf(fr[h] * D), cosf(fr[h] * D)}, qx[4] = {sinf(fr[2] * D), 0, 0, cosf(fr[2] * D)}, qy[4] = {0, sinf(fr[3] * D), 0, cosf(fr[3] * D)}, a[4], b[4], c[4];
                    qmul(k->grip.q, qy, a), qmul(a, qx, b), qmul(b, qz, c);
                    memcpy(k->grip.q, c, sizeof c);
                }
            }
            if (cyc_on && h == 1 && (cyc_rot[0] != 0 || cyc_rot[1] != 0)) {
                const float D = 0.00872664626f;
                float qx[4] = {sinf(cyc_rot[0] * D), 0, 0, cosf(cyc_rot[0] * D)}, qy[4] = {0, sinf(cyc_rot[1] * D), 0, cosf(cyc_rot[1] * D)}, a2[4], b2[4];
                qmul(k->grip.q, qy, a2), qmul(a2, qx, b2);
                memcpy(k->grip.q, b2, sizeof b2);
            }
            k->aim = k->grip;
            m.flags |= h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID;
            Q.st.hand_tracked[h] = true;
            xr_fp_hand_tracked(h, true);
        }
    }
    if (fake && (m.flags & STREAM_POSE_HEAD_VALID)) {   // LARECOMP_COOP_ARMS_FAKE_XR=1 (test aid): scripted arm poses for the co-op partner's view (coop_arms_glue.c)
        extern bool coop_arms_fake_quest(StreamPoseMsg *m);
        if (coop_arms_fake_quest(&m))
            for (int h = 0; h < 2; h++) Q.st.hand_tracked[h] = true, xr_fp_hand_tracked(h, true);
    }
    {   // (test) a LARECOMP_SSHD_XRCTL_SCRIPT owns the pad only while it runs: before its start (start menu, Continue) and after its end (hold X, Quit) the
        // controllers, or the xrdrive.txt test driver, work as for a player
        extern bool xr_controls_script_running(void);
        const char *sc = getenv("LARECOMP_SSHD_XRCTL_SCRIPT");
        if (sc && *sc) Q.observe_only = xr_controls_script_running();
    }
    drive_apply(&m, &active);
    Q.st.active = active;
    card_place(&m);
    {   // the laser: the right controller's aim ray against the flat screen quad -> a pointer on it (the name dialog / on-screen keyboard / menus take it as a mouse)
        extern bool xr_screen_quad(XrPosef *pose, float *w, float *h);
        extern void input_xr_pointer_set(bool on, float u, float v);
        XrPosef qp;
        float qw, qh, u = 0, v = 0;
        bool hit = false;
        static int lhand = 1;   // the hand whose trigger was pulled last points; the other one when that one misses the screen
        for (int h = 0; h < 2; h++) if (m.ctl[h].trigger > 0.5f) lhand = h;
        bool card = xr_qin_menu_card(&qp, &qw, &qh);   // (the card sits in the left hand: the right one points at it)
        for (int tries = 0; tries < 2 && !hit; tries++) {
        const int h = card ? 1 : tries ? !lhand : lhand;
        if ((m.flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) && xr_screen_quad(&qp, &qw, &qh)) {
            const float *aq = m.ctl[h].aim.q, *ap = m.ctl[h].aim.p, f0[3] = {0, 0, -1};
            float d[3], n[3], nq[4] = {qp.orientation.x, qp.orientation.y, qp.orientation.z, qp.orientation.w};
            qrot(aq, f0, d);
            const float z0[3] = {0, 0, 1};
            qrot(nq, z0, n);
            float den = d[0] * n[0] + d[1] * n[1] + d[2] * n[2], num = (qp.position.x - ap[0]) * n[0] + (qp.position.y - ap[1]) * n[1] + (qp.position.z - ap[2]) * n[2];
            if (fabsf(den) > 1e-4f && num / den > 0.05f) {
                float t = num / den, hp[3] = {ap[0] + d[0] * t - qp.position.x, ap[1] + d[1] * t - qp.position.y, ap[2] + d[2] * t - qp.position.z}, ex[3] = {1, 0, 0}, ey[3] = {0, 1, 0}, rx[3], ry[3];
                qrot(nq, ex, rx), qrot(nq, ey, ry);
                u = (hp[0] * rx[0] + hp[1] * rx[1] + hp[2] * rx[2]) / qw + 0.5f;
                v = 0.5f - (hp[0] * ry[0] + hp[1] * ry[1] + hp[2] * ry[2]) / qh;
                hit = u >= 0 && u <= 1 && v >= 0 && v <= 1;
            }
        }
        }
        input_xr_pointer_set(hit, u, v);
    }
    // the reference yaw: the head's heading the first time, and after each recenter (what "forward" means for the hands)
    if (c->recenter != Q.last_recenter) Q.last_recenter = c->recenter, Q.ref_set = false;
    if (!Q.ref_set && (m.flags & STREAM_POSE_HEAD_VALID)) {
        const float *q = m.head.q;
        const float yaw = xr_place_heading(q);   // (the same heading as the stereo picture's reference, also from a head past the vertical)
        Q.ref_q[0] = 0, Q.ref_q[1] = sinf(yaw * 0.5f), Q.ref_q[2] = 0, Q.ref_q[3] = cosf(yaw * 0.5f);
        Q.ref_set = true;
        xr_log("[qin] reference yaw %.1f deg (head heading at %s)", (double)(yaw * 57.29578f), Q.syncs < 5 ? "start" : "recenter / resume");
    }
    if (!active) {   // controllers off / asleep: leave the pad to the touch overlay and the scripts
        if (Q.active_prev) Q.active_prev = false, pad_release("controllers inactive");
        return;
    }
    if (!Q.active_prev) {
        Q.active_prev = true;
        xr_log("[qin] controllers active (left %s, right %s)", Q.st.hand_tracked[0] ? "tracked" : "no pose", Q.st.hand_tracked[1] ? "tracked" : "no pose");
        if (!Q.observe_only && !Q.pad_hidden && !(getenv("LARECOMP_SSHD_XR_PAD_OVERLAY") && atoi(getenv("LARECOMP_SSHD_XR_PAD_OVERLAY")))) {
            Q.pad_hidden = true;
            touch_overlay_set_enabled(false);   // (its on-screen pad is drawn into the eye image and would overwrite the buttons)
            xr_log("[qin] phone on-screen pad hidden");
        }
    }
    if (!Q.observe_only) { extern void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]); xr_fp_hands_pose(&m, Q.ref_set ? Q.ref_q : NULL); }   // (first person: Link's hands at the controllers)
    XrCtlOut o;
    { extern bool xr_chase_riding_seen(void); Q.ctl.riding = xr_chase_riding_seen(); }
    { extern int xr_fp_body_state(void); extern int xr_fp_rope_lean(void); extern bool xr_fp_climb_hands(void); Q.ctl.body = xr_fp_body_state(), Q.ctl.rope_lean = xr_fp_rope_lean(), Q.ctl.no_pull = !xr_fp_climb_hands(); }
    xr_controls_update(&Q.ctl, &m, Q.ref_set ? Q.ref_q : NULL, m.t_ns, &o);
    Q.st.buttons = o.pad.buttons;
    if (o.menu_request) xr_log("[qin] VR menu requested (left X held 1 s)"), xr_vrcfg_menu_toggle_request();
    if (o.recenter) xr_log("[qin] recenter (both sticks held 1 s)"), xr_vrcfg_recenter();
    if (xr_vrcfg_recenter_take()) {   // (that, or the VR menu's Recenter now: the hands' reference yaw again, the stereo reference with it)
        extern void xr_request_recenter(void);
        Q.ref_set = false;
        xr_request_recenter();
    }
    if (menu_input_captured()) o.turn_deg = 0;   // (the stick moves the menu then, it does not turn the view)
    if (!Q.joydual) o.hand[0].on = o.hand[1].on = false;
    if (o.buzz > 0 && Q.haptic) {
        XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
        vib.amplitude = o.buzz, vib.duration = (XrDuration)o.buzz_ms * 1000000, vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = Q.haptic;
        xrApplyHapticFeedback(c->session, &hi, (const XrHapticBaseHeader *)&vib);
    }
    if (o.cue > 0 && (o.cue_hand ? Q.haptic : Q.haptic_l)) {
        XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
        vib.amplitude = o.cue, vib.duration = 50000000, vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = o.cue_hand ? Q.haptic : Q.haptic_l;
        xrApplyHapticFeedback(c->session, &hi, (const XrHapticBaseHeader *)&vib);
    }
    if (Q.observe_only) return;
    xr_controls_apply(&o);
    Q.pad_held = true;
    Q.applied++;
    Q.st.applied = Q.applied;
    int32_t st4[4] = {o.pad.lx, o.pad.ly, o.pad.rx, o.pad.ry};
    if ((o.pad.buttons != Q.last_buttons || memcmp(st4, Q.last_stick, sizeof st4)) && Q.logged < 200) {
        Q.logged++;
        xr_log("[qin] pad: buttons 0x%04llx sticks L %d,%d R %d,%d (raw: L %.2f,%.2f R %.2f,%.2f trig %.2f/%.2f grip %.2f/%.2f)", (unsigned long long)o.pad.buttons, (int)st4[0], (int)st4[1], (int)st4[2],
               (int)st4[3], (double)m.ctl[0].stick_x, (double)m.ctl[0].stick_y, (double)m.ctl[1].stick_x, (double)m.ctl[1].stick_y, (double)m.ctl[0].trigger,
               (double)m.ctl[1].trigger, (double)m.ctl[0].squeeze, (double)m.ctl[1].squeeze);
    }
    Q.last_buttons = o.pad.buttons;
    memcpy(Q.last_stick, st4, sizeof st4);
}

bool xr_qin_state(XrQinState *out) {
    if (!Q.ready || !out) return false;
    *out = Q.st;
    return true;
}
#else
typedef int xr_quest_input_translation_unit_is_empty_without_SKY_XR;
#endif
