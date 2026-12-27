// sshd-quest VR: playable first person (see xr_firstperson.h and sshd/docs/first-person.md).
//
// Switches (all env; first person itself is LARECOMP_SSHD_FIRST_PERSON=1 / _AT in xr_view.c):
//   LARECOMP_SSHD_FP_MOVE=look|body   left stick relative to where the head looks (default) or to the base heading (the body / turn)
//   LARECOMP_SSHD_FP_MOVE_REF=game|ours   which camera heading the game's player logic walks relative to (found by test: see the doc; default set by the run)
//   LARECOMP_SSHD_FP_TURN=smooth|snap|off   right stick x turns the view (default smooth; off = the stick goes to the game, which ignores it here)
//   LARECOMP_SSHD_FP_SMOOTH_DEG_S=120 (alias _TURN_SPEED: degrees per second at full stick)  LARECOMP_SSHD_FP_SNAP_DEG=30
//   LARECOMP_SSHD_FP_TP=<list>        states that switch to third person: climb,hang,swim,crawl,swingrope,tightrope ("rope" = both ropes; default: hang,swim,crawl,swingrope ("hang" = ledges); climb too when the
//                                 setting vr_climb_view is 0; "none" = stay in first person)
//   LARECOMP_SSHD_ROPE_ASSIST=0|1|2   tightrope balance by the hands (xr_rope.h). 1 = in first person (default, setting vr_rope_assist), 0 = the game's own, 2 = also without first person (test)
//   LARECOMP_SSHD_FP_CLIMB_DIST=<units>   climbing in first person: the eye's distance from the wall (default 70 on ladders, 95 on vines, xr_climb.h)
//   LARECOMP_SSHD_FP_CLIMB_ARMS=0     climbing / hanging with the hands at the controllers instead of his own arms on the rungs
//   LARECOMP_SSHD_CLIMB_LOG=<n>       the climbing eye and what the game reads (stick, shake values), every n presents
//   LARECOMP_SSHD_FP_BLEND_S=0.5      seconds of the smooth switch
//   LARECOMP_SSHD_FP_EYE_UP / _EYE_FWD  eye offset from the head bone (game units, defaults 0 / 18)
//   LARECOMP_SSHD_FP_EYE_FIXED=1      no head-bone measurement: 150 above his feet (the first version)
//   LARECOMP_SSHD_FP_FACE=follow|latch|off   Link's body yaw follows the view: while he moves forward, for ~0.5 s after any action button, while ZL is held, during attacks / item use, and a slow catch-up when the
//                                 head is more than 45 deg off his body while he stands (default follow); latch = only the 10-frame turn at a ZL / ZR press (the first version); off = the game's own facing
//   LARECOMP_SSHD_FP_MOVE=look|body   (look by default: the left stick is relative to where the head looks)
//   LARECOMP_SSHD_FP_VIGNETTE=<0..1>  comfort vignette maximum (default 0 = off)
//   LARECOMP_SSHD_FP_NEAR=<units>     near plane in first person (default 4; 0 = the game's)
//   LARECOMP_SSHD_FP_HUD_SCALE / _HUD_DROP   HUD panel in first person (default 0.5 / 0.12 of the eye image)
//   LARECOMP_SSHD_FP_LOG=<n>          (xr_body.c) ; LARECOMP_SSHD_FP2_LOG=1 logs this module's per-present state
#include "xr_firstperson.h"
#include "xr_knockdown.h"
#include "xr_throw.h"
#include "xr_fp_face.h"
#include "xr_body.h"
#include "xr_hand_latch.h"
#include "xr_rope.h"
#include "xr_climb.h"
#include "xr_gamecam.h"
#include "../settings.h"
#include <math.h>
#include <time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../hle.h"
#include "../rt.h"
#include "xr_view.h"
#include "xr_eyeheight.h"
#include "xr_solid.h"
#include "xr_beetle.h"

extern uint64_t renderer_present_count(void);
extern float xr_controls_turn_deg(void);
extern uint64_t plat_now_ns(void);
bool xr_chase_riding(void);   // (the chase module debounces the bird; the action id is also read here)

#define PI_F 3.14159265f
#define OFF_PLAYER 0x1826ad0ull
#define PL_HEAD_AT 0x6774   // his head's place, world (three floats; xr_eyeheight.h)
#define PL_FLAGS 0x460      // dAcPy_c::mActionFlags (Wii 0x364 + the 0xFC the Switch build adds at mCurrentAction 0x36C -> 0x468)
#define PL_ACTION 0x468     // mCurrentAction
#define FLG_ON_FOOT 0x80000000u
#define FLG_CRAWLING 0x1000000u
#define FLG_TIGHT_ROPE 0x800000u
#define FLG_SWING_ROPE 0x400000u
#define FLG_IN_WATER 0x40000u
#define FLG_LADDER 0x20000u
#define FLG_VINES 0x10000u
#define FLG_HANG_LEDGE 0x40u
#define ACT_ON_BIRD 0x8A
#define DC_LOOKAT 0x268
#define DC_NEAR 0x160
#define BTN_ZL 8
#define BTN_ZR 9

enum { TP_CLIMB = 1, TP_HANG = 2, TP_SWIM = 4, TP_CRAWL = 8, TP_ROPE = 16, TP_TIGHTROPE = 32 };

static struct {
    int inited;
    int move_look, move_ref_ours, turn_mode, face_look, eye_fixed, log2, tp_mask, tp_env;
    float snap_deg, smooth_deg_s, blend_s, eye_up, eye_fwd, vig_max, near_u, hud_scale, hud_drop;
    float hold_k, hold_back, hold_up;   // the eye while holding a pushable (LARECOMP_SSHD_FP_HOLD_EYE=<back>,<up>)
    // per present
    uint64_t frame;
    float blend;            // 0..1
    bool blend_init;
    bool fp_seen;           // first person was on at the last hook call
    float base;             // base heading (radians, + = left; atan2(x, z) of the view direction)
    bool base_hold;         // the base is ours now (blend > 0): else it tracks the game's heading
    float lp_prev[3];
    uint64_t lp_prev_frame;
    float speed;            // game units per second (smoothed)
    float turn_rate;        // rad per second of the base (smoothed)
    bool collide; float col_clear; float col_margin, col_fwd; uint64_t col_ns; int col_log;   // eye wall clearance (xr_fp_eye_clear)
    float run_fwd, run_k;   // extra eye forward at a full run; 0..1 how fast he runs (speed 150..450 units/s)
    bool eye_old;
    float eye_tau;          // seconds of the tiny filter
    uint32_t flags;
    bool leap;   // the Fatal Blow's leap (or its 0.5 s ease-out): the eye glides, see xr_fp_camera
    int tp_reason;          // TP_* bit that put us in third person, 0 = none
    bool bird;
    bool hand_aim;          // an aim action with the hand aiming (xr_aim.c): first person stays
    bool game_aim;          // the game's own first-person camera
    float orig_near; bool near_set; uint64_t near_cam;
    int face_frames;
    float last_out_heading;
    float turn_acc_total;   // xr_controls_turn_deg() last seen
    bool turn_acc_init;
    uint64_t last_turn_ns;
    XrEyeHeight eh; uint64_t eh_ns; float eh_lp[3];   // the eye height without head samples (xr_eyeheight.h), game thread
} F;
// Render thread (nvn/render_thread.h). FD: what the camera hook and the per-frame update (game thread) give the draw path (the arm / head hide,
// the hands, the near plane): a shared pair, every queued frame is drawn with the values it was queued with. FU: what the draw path measures
// for the camera hook (the head bone's place over Link's feet): an "up" pair, the game thread gets the newest finished frame's.
#include "../nvn/render_thread.h"
#include "xr_blend_gap.h"
static struct FpDown {
    bool running, bob; float vig; uint32_t action;
    bool his_arms;   // climbing / hanging: the game's own arms, on the rungs, not hands at the controllers
    float claw[3]; bool claw_ok;   // the Clawshots' claw object's place in the world (*(Link+0x370) +0x520; xr_body.c: the far end of the chain)
    float cam_pos[3], cam_at[3];
    _Atomic float out_heading, blend_pub;
    _Atomic int active_pub, aim_pub;
} g_fp_down[2];
static struct FpUp { float eye_dy, head[3]; bool head_have, eye_seen; uint64_t head_ns; } g_fp_up[2];
RTHR_SHARE_CTOR(g_fp_down, false)
RTHR_SHARE_CTOR(g_fp_up, true)
#define FD (g_fp_down[rthr_side()])
#define FU (g_fp_up[rthr_side()])
#define g_out_heading (FD.out_heading)
#define g_blend_pub (FD.blend_pub)
#define g_active_pub (FD.active_pub)
#define g_aim_pub (FD.aim_pub)
static _Atomic int g_beetle_pub;   // the Beetle's flight view is on (written and read on the game thread: xr_fp_camera, xr_aim.c)
// Sneaking (xr_controls.c, the left stick's click): asked for by the input thread, eased by the camera. LARECOMP_SSHD_CROUCH_DROP=<units>: how far the eye goes down (55 = 55 cm).
static _Atomic int g_crouch_want, g_crouch_ok;
static _Atomic uint64_t g_crouch_ok_f;
void xr_fp_crouch(bool on) { atomic_store(&g_crouch_want, on); }
bool xr_fp_can_crouch(void) { return atomic_load(&g_crouch_ok) && renderer_present_count() <= atomic_load(&g_crouch_ok_f) + 30 && xr_view_state() == XV_PLAY; }
bool xr_fp_beetle_view(void) { return atomic_load(&g_beetle_pub) != 0; }
#define g_cam_pos (FD.cam_pos)
#define g_cam_at (FD.cam_at)
static struct { _Atomic uint32_t seq; bool valid[2]; float p[2][3], q[2][4], qa[2][4]; uint64_t ns; } HD;   // grip pose relative to the head, in the reference-yaw frame (hands, below)
bool xr_fp_hands_follow(void);
static _Atomic float g_turn_pending;      // radians, + = left, from the pad thread / the input poll
static _Atomic float g_game_heading, g_head_yaw_pub, g_base_pub;
static _Atomic int g_face_req, g_move_fwd, g_lock_held;
static _Atomic int g_on_object;            // he holds a thing to push / pull (xr_fp_face.h): the stick is relative to it
static _Atomic float g_his_yaw;            // his facing (radians), as the game left it
static _Atomic int g_body;                 // XR_BODY_* (xr_climb.h): on a tightrope, climbing, hanging
static _Atomic int g_rope_lean;            // the roll the balance assist wrote (xr_fp_rope_tick), for the felt cue
void xr_fp_set_face_old(int old);
static int g_face_old = -1;                // LARECOMP_SSHD_FP_FACE=old: turn him in every action, the stick always relative to the view
static _Atomic int g_grab_hold;            // A is held after he was turned to a log: no other turning until it is let go
static _Atomic int g_recenter;
static _Atomic int g_test_base_set;
static _Atomic float g_test_base;
void xr_fp_test_base(float heading) { atomic_store(&g_test_base, heading); atomic_store(&g_test_base_set, 1); }   // (test aid, runtime/hle/vr_hits.c: the view's base heading, radians)

// (reads of the game's memory: the render thread doing one is reported in its check mode, nvn/render_thread.h)
#include "../nvn/render_thread.h"
#define rd32(a) (rthr_live_note(a), rd32_(a))
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
static float wrap(float a) { while (a > PI_F) a -= 2 * PI_F; while (a < -PI_F) a += 2 * PI_F; return a; }

static struct { bool move, turn, snap, speed, eye, vig; } g_envset;   // (which settings an env var fixes)
static void fp_live(void);
static void env_init(void) {
    F.inited = 1;
    const char *e;
    e = getenv("LARECOMP_SSHD_FP_MOVE"); F.move_look = !(e && !strcmp(e, "body"));   // look by default: forward is where the head looks
    e = getenv("LARECOMP_SSHD_FP_MOVE_REF"); F.move_ref_ours = e && !strcmp(e, "ours");
    e = getenv("LARECOMP_SSHD_FP_TURN"); F.turn_mode = e ? (!strcmp(e, "snap") ? 1 : !strcmp(e, "off") ? 0 : 2) : 2;   // smooth by default
    e = getenv("LARECOMP_SSHD_FP_FACE"); F.face_look = e && !strcmp(e, "off") ? 0 : e && !strcmp(e, "latch") ? 1 : 2;   // 2 follow (default), 1 only the trigger latch, 0 off
    F.snap_deg = (e = getenv("LARECOMP_SSHD_FP_SNAP_DEG")) ? (float)atof(e) : 30.0f;
    F.smooth_deg_s = (e = getenv("LARECOMP_SSHD_FP_SMOOTH_DEG_S")) ? (float)atof(e) : (e = getenv("LARECOMP_SSHD_FP_TURN_SPEED")) ? (float)atof(e) : 120.0f;
    F.blend_s = (e = getenv("LARECOMP_SSHD_FP_BLEND_S")) ? (float)atof(e) : 0.5f;
    F.eye_up = (e = getenv("LARECOMP_SSHD_FP_EYE_UP")) ? (float)atof(e) : 0.0f;
    F.eye_fwd = (e = getenv("LARECOMP_SSHD_FP_EYE_FWD")) ? (float)atof(e) : 30.0f;   // 30: from a test in the headset (8 and 18 left Link's head / shoulders in view while walking, 30 is good walking)
    F.hold_back = 90.0f, F.hold_up = 45.0f;   // (35,12 left the log filling the view; compared on the Quest 3)
    if ((e = getenv("LARECOMP_SSHD_FP_HOLD_EYE"))) sscanf(e, "%f,%f", &F.hold_back, &F.hold_up);
    F.collide = !((e = getenv("LARECOMP_SSHD_FP_EYE_COLLIDE")) && atoi(e) == 0);   // 0: no wall check (the old behaviour)
    F.col_margin = (e = getenv("LARECOMP_SSHD_FP_EYE_MARGIN")) ? (float)atof(e) : 28.0f;   // eye stays this far (units) in front of a wall (the near plane is 24)
    F.col_clear = (e = getenv("LARECOMP_SSHD_FP_EYE_CLEAR")) ? (float)atof(e) : 26.0f;
    F.col_fwd = -1.0f;
    F.run_fwd = (e = getenv("LARECOMP_SSHD_FP_RUN_FWD")) ? (float)atof(e) : 15.0f;   // more eye forward at a full run (the lean): 30 + 15 = 45
    F.eye_fixed = (e = getenv("LARECOMP_SSHD_FP_EYE_FIXED")) && atoi(e) != 0;
    F.vig_max = (e = getenv("LARECOMP_SSHD_FP_VIGNETTE")) ? clampf((float)atof(e), 0, 1) : 0.0f;
    F.near_u = (e = getenv("LARECOMP_SSHD_FP_NEAR")) ? (float)atof(e) : 4.0f;   // (24 cut into walls beside him; 10 sliced a raised arm open in the view; the stored depth is the same at any near, see xr_eye_near_patch)
    F.hud_scale = (e = getenv("LARECOMP_SSHD_FP_HUD_SCALE")) ? (float)atof(e) : 0.5f;
    F.hud_drop = (e = getenv("LARECOMP_SSHD_FP_HUD_DROP")) ? (float)atof(e) : 0.12f;
    F.log2 = (e = getenv("LARECOMP_SSHD_FP2_LOG")) ? atoi(e) : 0;
    g_envset.move = getenv("LARECOMP_SSHD_FP_MOVE") != NULL, g_envset.turn = getenv("LARECOMP_SSHD_FP_TURN") != NULL, g_envset.snap = getenv("LARECOMP_SSHD_FP_SNAP_DEG") != NULL;
    g_envset.speed = getenv("LARECOMP_SSHD_FP_SMOOTH_DEG_S") || getenv("LARECOMP_SSHD_FP_TURN_SPEED"), g_envset.eye = getenv("LARECOMP_SSHD_FP_EYE_FWD") != NULL;
    g_envset.vig = getenv("LARECOMP_SSHD_FP_VIGNETTE") != NULL;
    F.tp_mask = TP_SWIM | TP_CRAWL | TP_ROPE | TP_HANG;   // (first person on the tightrope and climbing; ledges stay third person: not verified in the game yet)
    F.tp_env = getenv("LARECOMP_SSHD_FP_TP") != NULL;
    if ((e = getenv("LARECOMP_SSHD_FP_TP"))) {
        F.tp_mask = 0;
        if (strstr(e, "climb")) F.tp_mask |= TP_CLIMB;
        if (strstr(e, "hang")) F.tp_mask |= TP_HANG;
        if (strstr(e, "swim")) F.tp_mask |= TP_SWIM;
        if (strstr(e, "crawl")) F.tp_mask |= TP_CRAWL;
        const int rope = xr_rope_tp_bits(e);
        if (rope & 1) F.tp_mask |= TP_ROPE;
        if (rope & 2) F.tp_mask |= TP_TIGHTROPE;
    }
    g_fp_up[0].eye_dy = g_fp_up[1].eye_dy = 150.0f;
    F.eye_old = (e = getenv("LARECOMP_SSHD_FP_EYE_FILTER")) && !strcmp(e, "old");
    F.eye_tau = (e = getenv("LARECOMP_SSHD_FP_EYE_TAU_MS")) ? (float)atof(e) * 0.001f : 0.035f;
    LOG("[xr_fp] first person: move %s (ref %s), turn %s %.0f deg, face-look %d, blend %.2f s, eye %s up %.0f fwd %.0f, tp mask %#x, vignette max %.2f, near %.0f, HUD %.2f/%.2f\n",
        F.move_look ? "look" : "body", F.move_ref_ours ? "ours" : "game", F.turn_mode == 2 ? "smooth" : F.turn_mode == 1 ? "snap" : "off", F.turn_mode == 2 ? F.smooth_deg_s : F.snap_deg,
        F.face_look, F.blend_s, F.eye_fixed ? "fixed" : "from the head bone", F.eye_up, F.eye_fwd, F.tp_mask, F.vig_max, F.near_u, F.hud_scale, F.hud_drop);
}

// ---------------------------------------------------------------------------------------------------------------- state rules
static float rd_link_yaw(void) {
    uint64_t p = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
    if (p < GUEST_LO || p >= GUEST_HI || (p & 7)) return 0;
    return (float)(int16_t)*(volatile uint16_t *)(uintptr_t)(p + 0x13e) * 180.0f / 32768.0f;
}

static Cpu *g_gcpu;   // (the game thread's CPU of the camera hook; defined further down)
static void read_link_state(void) {
    uint64_t p = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
    if (p < GUEST_LO || p >= GUEST_HI || (p & 7)) return;
    F.flags = rd32(p + PL_FLAGS), FD.action = rd32(p + PL_ACTION);
    {   // the claw object (vtable main+0x163AB28): held it is at the game's right hand, in flight it travels to the aim point (measured by vrskyward)
        uint64_t c = *(volatile uint64_t *)(uintptr_t)(p + 0x370);
        FD.claw_ok = c >= GUEST_LO && c < GUEST_HI && !(c & 7) && *(volatile uint64_t *)(uintptr_t)c == MAIN_BASE + 0x163AB28ull;
        if (FD.claw_ok) memcpy(FD.claw, (const void *)(uintptr_t)(c + 0x520), 12);
    }
    { extern void xr_carry_probe(uint64_t pl, uint32_t action); xr_carry_probe(p, FD.action); }   // (LARECOMP_SSHD_CARRY_PROBE: research log, off by default)
    { extern void xr_carry_tick(void *cpu, uint64_t pl, uint32_t action); xr_carry_tick(g_gcpu, p, FD.action); }   // (LARECOMP_SSHD_VR_THROW: the throw starts at the hand, xr_aim.c)
    xr_solid_snapshot(g_gcpu);   // (the actors the aim ray can stop on, xr_aim.c)
    F.bird = FD.action == ACT_ON_BIRD || xr_chase_riding();
    int r = 0;
    if (F.flags & (FLG_LADDER | FLG_VINES)) r |= TP_CLIMB;
    if ((F.flags & FLG_HANG_LEDGE) && !(F.flags & (FLG_TIGHT_ROPE | FLG_SWING_ROPE))) r |= TP_HANG;
    if (F.flags & FLG_IN_WATER) r |= TP_SWIM;
    if (F.flags & FLG_CRAWLING) r |= TP_CRAWL;
    if (F.flags & FLG_SWING_ROPE) r |= TP_ROPE;
    if (F.flags & FLG_TIGHT_ROPE) r |= TP_TIGHTROPE;
    F.tp_reason = r & (F.tp_mask | (!F.tp_env && !g_settings.vr_climb_view ? TP_CLIMB | TP_HANG : 0));
    // LARECOMP_SSHD_FP_FORCE_TP_AT=<present frame>:<frame>: treat Link as climbing in that window (test: the smooth switch without a ladder in reach)
    static long f0 = -2, f1 = -1;
    if (f0 == -2) { const char *e = getenv("LARECOMP_SSHD_FP_FORCE_TP_AT"); f0 = e ? atol(e) : -1; if (e && strchr(e, ':')) f1 = atol(strchr(e, ':') + 1); }
    if (f0 >= 0 && (long)F.frame >= f0 && (f1 < 0 || (long)F.frame < f1)) F.tp_reason |= TP_CLIMB;
}

static void frame_update(uint64_t now, const float lp[3]) {
    if (F.frame == now) return;
    uint64_t dframes = F.frame && now > F.frame ? now - F.frame : 1;
    if (dframes > 30) dframes = 30;
    float dt = (float)dframes / 60.0f;
    F.frame = now;
    read_link_state();
    FD.bob = (FD.action == 0x3 || FD.action == XR_ROPE_ACTION) && !(F.flags & 0x2u);   // walking / running on the ground (action 3, not in the air): only then the height is low-passed
    bool want_fp = !F.tp_reason && !F.bird;
    float target = want_fp ? 1.0f : 0.0f;
    if (!F.blend_init) { F.blend = F.fp_seen ? target : 0.0f; F.blend_init = true; }
    float step = F.blend_s > 0.01f ? dt / F.blend_s : 1.0f;
    F.blend = F.blend < target ? fminf(target, F.blend + step) : fmaxf(target, F.blend - step);
    // speed of Link (game units / s), smoothed
    if (F.lp_prev_frame && now > F.lp_prev_frame) {
        float dx = lp[0] - F.lp_prev[0], dz = lp[2] - F.lp_prev[2];
        float v = sqrtf(dx * dx + dz * dz) / ((float)(now - F.lp_prev_frame) / 60.0f);
        if (v > 3000.0f) v = 0;   // a warp / stage change
        F.speed += (v - F.speed) * 0.2f;
    }
    F.run_k += (clampf((F.speed - 150.0f) / 300.0f, 0, 1) - F.run_k) * 0.15f;
    FD.running = FD.running ? F.speed > 170.0f : F.speed > 230.0f;   // (hysteresis: a run, not the walk bob)
    {   // where Link actually walks (per-present displacement) against the view: the movement test's measurement (LARECOMP_SSHD_FP2_LOG=<n> on)
        float dx = lp[0] - F.lp_prev[0], dz = lp[2] - F.lp_prev[2];
        static int said;
        if (F.log2 && F.lp_prev_frame && now == F.lp_prev_frame + 1 && dx * dx + dz * dz > 25.0f && said < 400 && now % 6 == 0) {
            said++;
            LOG("[xr_fp] walk f%llu: Link moves toward %.1f deg | base %.1f game %.1f out %.1f head %.1f (stick-forward should go to base%s)\n", (unsigned long long)now, atan2f(dx, dz) * 57.2958f, F.base * 57.2958f,
                atomic_load(&g_game_heading) * 57.2958f, F.last_out_heading * 57.2958f, atomic_load(&g_head_yaw_pub) * 57.2958f, F.move_look ? "+head" : "");
        }
    }
    {   // LARECOMP_SSHD_SPEED_LOG=1 (test): Link's ground speed against the wall clock, every 2 s: the same number at any frame rate means the game keeps its speed
        static int slog = -1;
        static double acc;
        static uint64_t t0, f0;
        if (slog < 0) slog = getenv("LARECOMP_SSHD_SPEED_LOG") != NULL;
        if (slog) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            float dx = lp[0] - F.lp_prev[0], dz = lp[2] - F.lp_prev[2], d = sqrtf(dx * dx + dz * dz);
            if (F.lp_prev_frame && d < 200.0f) acc += d;
            if (!t0) t0 = t, f0 = now;
            if (t - t0 >= 2000000000ull) {
                double secs = (double)(t - t0) / 1e9;
                LOG("[speed] Link moved %.0f units in %.2f s over %llu frames: %.1f units/s, %.2f units/frame, %.1f fps\n", acc, secs, (unsigned long long)(now - f0), acc / secs, now > f0 ? acc / (double)(now - f0) : 0.0, (double)(now - f0) / secs);
                acc = 0, t0 = t, f0 = now;
            }
        }
    }
    memcpy(F.lp_prev, lp, 12);
    F.lp_prev_frame = now;
    // turn rate: decays between turns
    F.turn_rate *= 0.92f;
    float want = clampf(fmaxf(F.speed / 450.0f, F.turn_rate / 2.1f), 0, 1) * F.vig_max;   // 450 u/s ~ a run; 2.1 rad/s = 120 deg/s
    FD.vig += (want - FD.vig) * (want > FD.vig ? 0.25f : 0.08f);
    if (F.log2 && now % F.log2 == 0) {
        extern uint32_t g_fp_hand_seen, g_fp_hand_placed, g_fp_hand_cnt[2], g_fp_hand_fail[6], g_fp_hand_sz, g_fp_hand_vbok, g_fp_hand_viavb;
        extern float g_fp_hand_dmin; extern uint64_t g_fp_vb_lo, g_fp_vb_hi;
        LOG("[xr_fp] hands: poses fresh L %d R %d, follow %d; hand draws seen %u, placed at a controller %u (counts %u / %u); place failures: no view %u, bad buffer %u (size %u), no world pose %u; arms rule off %u, hand not near Link %u, no buffer / player %u; active %d blend %.2f; nearest hand matrix %.0f units from Link; his model memory %llx..%llx, hand draws inside it %u, placed through it %u\n", HD.valid[0] && plat_now_ns() - HD.ns < 500000000ull, HD.valid[1] && plat_now_ns() - HD.ns < 500000000ull, xr_fp_hands_follow(), g_fp_hand_seen, g_fp_hand_placed, g_fp_hand_cnt[0], g_fp_hand_cnt[1], g_fp_hand_fail[0], g_fp_hand_fail[1], g_fp_hand_sz, g_fp_hand_fail[2], g_fp_hand_fail[3], g_fp_hand_fail[4], g_fp_hand_fail[5], atomic_load(&g_active_pub), (double)atomic_load(&g_blend_pub), (double)g_fp_hand_dmin, (unsigned long long)g_fp_vb_lo, (unsigned long long)g_fp_vb_hi, g_fp_hand_vbok, g_fp_hand_viavb);
        g_fp_hand_dmin = 1e9f, g_fp_hand_vbok = g_fp_hand_viavb = 0;
        g_fp_hand_seen = g_fp_hand_placed = 0, memset(g_fp_hand_fail, 0, sizeof g_fp_hand_fail);
    }
    if (F.log2 && now % F.log2 == 0)
        LOG("[xr_fp] f%llu blend %.2f flags %08x action %#x tp %d bird %d | Link %.0f %.0f %.0f yaw %.1f | game cam %.1f base %.1f out %.1f head %.1f | speed %.0f eye_dy %.1f vig %.2f aim %d\n", (unsigned long long)now, F.blend, F.flags, FD.action,
            F.tp_reason, F.bird, lp[0], lp[1], lp[2], (double)rd_link_yaw(), atomic_load(&g_game_heading) * 57.2958f, F.base * 57.2958f, F.last_out_heading * 57.2958f, atomic_load(&g_head_yaw_pub) * 57.2958f,
            F.speed, FU.eye_dy, FD.vig, F.game_aim);
}

// (for the [eye] log: face mesh draws seen, taken as samples, and the last one's offset from Link)
static _Atomic unsigned g_face_seen, g_face_taken;
static float g_face_off[3];
void xr_fp_face_log(unsigned *seen, unsigned *taken, float off[3]) { *seen = atomic_exchange(&g_face_seen, 0), *taken = atomic_exchange(&g_face_taken, 0), memcpy(off, g_face_off, sizeof g_face_off); }
// LARECOMP_SSHD_EYE_RULE=old (test): the older eye rule (samples kept by their distance from the camera, no standing height)
static bool eh_off(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_SSHD_EYE_RULE"); v = e && !strcmp(e, "old"); }
    return v;
}
void xr_fp_head_seen(float dy) {
    if (!F.inited) env_init();
    fp_live();
    // Mole Mitts digging (action 0x71) throws the head about 75 units per dig: the eye keeps its height then (the SkyRecomp-VR fork found the same, MIT)
    if (!F.eye_old) return;   // (the new eye: xr_fp_head_pos)
    if (F.eye_fixed || FD.action == 0x71 || !(dy > 70.0f && dy < 190.0f)) return;
    if (!FU.eye_seen) FU.eye_dy = dy, FU.eye_seen = true;
    else FU.eye_dy += (dy - FU.eye_dy) * 0.04f;   // ~0.4 s at 60 draws a second: the walking bob is filtered, crouching follows
}
float xr_fp_eye_dy(void) { return F.eye_old || !FU.head_have ? FU.eye_dy : FU.head[1]; }
void xr_fp_head_pos(float dx, float dy, float dz) {
    if (!F.inited) env_init();
    if (F.eye_old || F.eye_fixed || FD.action == 0x71) return;   // (Mole Mitts: each dig throws the head ~75 units: the eye keeps its place)
    uint64_t now = plat_now_ns();
    if (!FU.head_have || now - FU.head_ns > 300000000ull) { FU.head[0] = dx, FU.head[1] = dy, FU.head[2] = dz, FU.head_have = true; FU.head_ns = now; return; }
    {   // a sample that jumps more than 90 units from the filtered head is an outlier (another character's face mesh, a bad frame) unless it persists for 40 samples (a real fall)
        static int outl;
        float jx = dx - FU.head[0], jy = dy - FU.head[1], jz = dz - FU.head[2];
        if (jx * jx + jy * jy + jz * jz > 90.0f * 90.0f) { if (++outl < 40) return; FU.head[0] = dx, FU.head[1] = dy, FU.head[2] = dz, FU.head_ns = now, outl = 0; return; }
        outl = 0;
    }
    float dt = (float)(now - FU.head_ns) * 1e-9f;
    FU.head_ns = now;
    if (dt <= 0.0f) return;
    float ty = FD.bob ? 0.30f : F.eye_tau, txz = FD.bob ? 0.08f : F.eye_tau;   // (ground walking: the bob filtered; everything else almost raw)
    FU.head[1] += (dy - FU.head[1]) * (1.0f - expf(-dt / ty));
    float a = 1.0f - expf(-dt / txz);
    FU.head[0] += (dx - FU.head[0]) * a, FU.head[2] += (dz - FU.head[2]) * a;
    FU.eye_dy = FU.head[1];
}

// ---------------------------------------------------------------------------------------------------------------- the camera
// Not in first person (a cutscene / menu / title, or first person off): the next entry starts from the game's camera and eases in.
void xr_fp_idle(void) {
    if (xr_view_state() == XV_LOADING) F.eh.init = false;   // (a new stage: xr_eyeheight.h starts over)
    if (!F.inited) return;
    F.base_hold = false, F.blend = 0.0f, F.blend_init = true, F.fp_seen = false, F.game_aim = false, F.face_frames = 0;
    atomic_store(&g_blend_pub, 0.0f), atomic_store(&g_active_pub, 0), atomic_store(&g_aim_pub, 0);
    atomic_store(&g_body, 0), atomic_store(&g_rope_lean, 0), FD.his_arms = false;
    atomic_store(&g_turn_pending, 0.0f);
}

// LARECOMP_SSHD_FP_SHOT_LIST="<dir>|<present frame>:<name>|<frame>:<name>...": a window screenshot at each present frame (<dir>/<name>.png). Called once per present from xr_view_update.
void xr_fp_tick(uint64_t frame) {
    { extern void xr_controls_script_tick(void); xr_controls_script_tick(); }   // (LARECOMP_SSHD_XRCTL_SCRIPT also starts from here: on the PC nothing reads the six-axis sensors until the script's own controllers exist, so input.c's call never came and the scripted hands never started)
    {   // LARECOMP_SSHD_FP_EXIT_AT=<present frame> (test aid): the run ends itself there, so a queued PC run takes as long as its script and no longer
        static long at = -2;
        if (at == -2) { const char *e = getenv("LARECOMP_SSHD_FP_EXIT_AT"); at = e ? atol(e) : -1; }
        if (at >= 0 && (long)frame >= at) { LOG("[xr_fp] LARECOMP_SSHD_FP_EXIT_AT: present %llu reached, the run ends\n", (unsigned long long)frame); fflush(stderr); _exit(0); }
    }
    {   // LARECOMP_SSHD_TEST_BITEM="<present>:<value>|..." (test aid): from that present on the live save file's B item is that one (FileMgr at main+0x2bf9cc0, live file +0x10, item u8
        // at +0x53AE; the numbers: sshd/tools/saves/set_equip.py), so one boot can try several items. Put the item in hand away before the present comes.
        static const char *list = (const char *)1;
        if (list == (const char *)1) list = getenv("LARECOMP_SSHD_TEST_BITEM");
        for (const char *p = list; p && *p;) {
            unsigned long long at; unsigned v;
            if (sscanf(p, "%llu:%u", &at, &v) == 2 && at == frame) {
                const uint64_t fm = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + 0x2bf9cc0ull);
                if (fm >= GUEST_LO && fm < GUEST_HI) {
                    volatile uint8_t *item = (volatile uint8_t *)(uintptr_t)(fm + 0x10 + 0x53AE);
                    LOG("[xr_fp] test: present %llu: the B item %u becomes %u\n", (unsigned long long)frame, *item, v);
                    *item = (uint8_t)v;
                }
            }
            p = strchr(p, '|'), p = p ? p + 1 : NULL;
        }
    }
    static struct { uint64_t at; char name[64]; bool done; } shots[160];
    static int n = -1;
    static char dir[400];
    if (n < 0) {
        n = 0;
        const char *e = getenv("LARECOMP_SSHD_FP_SHOT_LIST");
        if (e) {
            char buf[2048]; snprintf(buf, sizeof buf, "%s", e);
            char *save = NULL, *tok = strtok_r(buf, "|", &save);
            if (tok) snprintf(dir, sizeof dir, "%s", tok);
            while ((tok = strtok_r(NULL, "|", &save)) && n < 160) {
                char *c = strchr(tok, ':');
                if (!c) continue;
                *c = 0;
                shots[n].at = (uint64_t)atoll(tok), snprintf(shots[n].name, sizeof shots[n].name, "%s", c + 1), n++;
            }
        }
    }
    {   // LARECOMP_SSHD_FP_SHOT_ACTION="<dir>|<action hex>|<every>|<after>" (test aid): shots by his STATE, not by frame numbers (a PC that runs other games beside ours has no
        // steady frame rate): while his action is <action> one shot every <every> presents (<dir>/in_<k>.png), and on each of the <after> presents after it ends (<dir>/after_<i>.png)
        static int cfg = -1, every, after, left, k, times; static uint32_t act; static char adir[300]; static bool was; static uint64_t since;
        extern char g_window_shot_request[256];
        if (cfg < 0) { const char *e = getenv("LARECOMP_SSHD_FP_SHOT_ACTION"); unsigned a = 0; cfg = e && sscanf(e, "%299[^|]|%x|%d|%d", adir, &a, &every, &after) == 4 && every >= 0; act = a; }
        if (cfg) {
            bool is = xr_fp_action() == act;
            if (is && !was) since = frame, k = 0, times++;
            if (!is && was) left = after;
            was = is;
            const uint64_t d = frame - since;
            if (!every) {   // (<every> 0: the 2nd, 6th and 12th present of each time he is in that action, <dir>/a<time>_<present>.png)
                if (is && (d == 2 || d == 6 || d == 12)) { snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/a%d_%02d.png", adir, times, (int)d); LOG("[xr_fp] window shot %s at present %llu (action %#x)\n", g_window_shot_request, (unsigned long long)frame, act); }
            }
            else if (is && d % (uint64_t)every == (uint64_t)every / 2 && k < 40) { snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/in_%02d.png", adir, k++); LOG("[xr_fp] window shot %s at present %llu (action %#x for %llu presents)\n", g_window_shot_request, (unsigned long long)frame, act, (unsigned long long)(frame - since)); }
            else if (!is && left > 0) { snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/after_%02d.png", adir, after - left); left--; LOG("[xr_fp] window shot %s at present %llu (%d presents after action %#x)\n", g_window_shot_request, (unsigned long long)frame, after - left, act); }
        }
    }
    extern char g_window_shot_request[256];
    for (int i = 0; i < n; i++)
        if (!shots[i].done && frame >= shots[i].at) {
            shots[i].done = true;
            snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/%s.png", dir, shots[i].name);
            LOG("[xr_fp] window shot %s at present %llu\n", g_window_shot_request, (unsigned long long)frame);
            break;
        }
}
// The frustum's near plane: EGG::Frustum holds { fovY, tan(fovY / 2), near, far } in a row (eggFrustum.h); runtime/quality.c's note puts it at dCamera +0x160, which read as
// garbage in a test run, so the row is FOUND: the offset in dCamera +0x20..+0x700 where fov (10..120), its half-angle tangent, near (0.5..300) and far (>= 100 x near) fit, once per camera.
static int find_near_off(uint64_t dc) {
    for (int o = 0x20; o <= 0x700; o += 4) {
        const float *f = (const float *)(uintptr_t)(dc + o);
        float fov = f[0], tn = f[1], n = f[2], fr = f[3];
        if (!(fov > 10.0f && fov < 120.0f && n > 0.5f && n < 300.0f && fr > n * 100.0f && fr < 1e7f)) continue;
        if (fabsf(tn - tanf(fov * PI_F / 360.0f)) > 0.03f) continue;
        return o + 8;
    }
    return -1;
}
static void near_plane(uint64_t cam_obj, bool fp) {
    if (F.near_u <= 0) return;
    uint64_t dc = cam_obj - DC_LOOKAT;
    // only the game's active dCamera_c (the pointer at main+0x2bf9958, as runtime/quality.c checks): another LookAtCamera has no frustum there
    uint64_t act = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + 0x2bf9958ull);
    if (act != dc) return;
    static uint64_t cam_seen; static int off = -1;
    if (cam_seen != dc) {
        cam_seen = dc, off = find_near_off(dc);
        LOG("[xr_fp] dCamera %llx near plane: %s", (unsigned long long)dc, off < 0 ? "row not found; floats +0xf0..+0x17c:" : "found at");
        if (off >= 0) LOG(" +0x%x = %g (far %g)\n", off, (double)*(float *)(uintptr_t)(dc + off), (double)*(float *)(uintptr_t)(dc + off + 4));
        else { for (int o = 0xf0; o < 0x180; o += 4) LOG(" %x:%g", o, (double)*(float *)(uintptr_t)(dc + o)); LOG("\n"); }
    }
    if (off < 0) return;
    float *n = (float *)(uintptr_t)(dc + off);
    if (F.near_set && F.near_cam != dc) F.near_set = false;
    if (fp) {
        if (!(*n > 0.001f && *n < 500.0f)) return;
        if (!F.near_set) { F.orig_near = *n; F.near_set = true; F.near_cam = dc; LOG("[xr_fp] camera %llx near plane %.1f -> %.1f\n", (unsigned long long)dc, (double)*n, (double)F.near_u); }
        if (*n < F.near_u) *n = F.near_u;
    } else if (F.near_set && F.near_cam == dc) {
        if (fabsf(*n - F.near_u) < 1e-3f) *n = F.orig_near;
        F.near_set = false;
    }
}


// written on the draw path (where the hands are placed), read by the camera hook (lean) and the draw path (eye): one struct, so that the
// render thread's branch can make it an "up" shared pair (render-thread.md section 3)
// (render thread: an "up" pair, the draw path (xr_fp_hand_world) writes it, the camera hook reads the newest finished frame's)
static struct { float eye[3], lean[3]; uint64_t ns; } g_hand_eye_sh[2];
RTHR_SHARE_CTOR(g_hand_eye_sh, true)
#define g_hand_eye (g_hand_eye_sh[rthr_side()])
// ---- eye wall clearance: the eye (head bone + forward) must not end up inside rock / walls (else the view shows the underside of the world next to a Skyloft wall).
// Uses the game's own background line check cBgS::LineCross (main+0xfa7de8, x0 = the dBgS at main+0x2c23008, x1 = a dBgS_LinChk: the Obj one at main+0x2c23218,
// layout: start +0x70, end +0x7c (becomes the hit point), mHit +0x96). Called from the LookAtCamera hook (game thread) with the Cpu saved by xr_fp_set_cpu.
static Cpu *g_gcpu;
void xr_fp_set_cpu(void *c) { g_gcpu = (Cpu *)c; }
RT_ON_RESET(xr_fp_cpu_reset) { g_gcpu = NULL; }  // (the threads of the boot before are gone; the camera patch can run before the new one is set)
static bool fp_bg_line_cpu(Cpu *cpu, const float a[3], const float b[3], float hit[3]);
static bool fp_bg_line(const float a[3], const float b[3], float hit[3]) { return fp_bg_line_cpu(g_gcpu, a, b, hit); }
bool xr_fp_line(void *cpu, const float a[3], const float b[3], float hit[3]) { return fp_bg_line_cpu((Cpu *)cpu, a, b, hit); }   // (game thread, xr_aim.c: the game's own background line check)
static bool fp_bg_line_cpu(Cpu *g_gcpu, const float a[3], const float b[3], float hit[3]) {
    if (!g_gcpu) return false;
    uint64_t bgs = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + 0x2c23008ull);
    if (bgs < GUEST_LO || bgs >= GUEST_HI) return false;
    uint64_t chk = MAIN_BASE + 0x2c23218ull;
    float *s = (float *)(uintptr_t)(chk + 0x70), *e = (float *)(uintptr_t)(chk + 0x7c), *e2 = (float *)(uintptr_t)(chk + 0x88);
    memcpy(s, a, 12), memcpy(e, b, 12), memcpy(e2, b, 12);
    *(volatile uint32_t *)(uintptr_t)(chk + 0x18) = 0;
    *(volatile uint32_t *)(uintptr_t)(chk + 0x50) = 0;
    *(volatile uint8_t *)(uintptr_t)(chk + 0x96) = 0;
    Cpu saved = *g_gcpu;
    g_gcpu->x[0] = bgs, g_gcpu->x[1] = chk;
    guest_call(g_gcpu, MAIN_BASE + 0xfa7de8ull);
    uint32_t r = (uint32_t)g_gcpu->x[0];
    *g_gcpu = saved;
    if (!(r & 1)) return false;
    memcpy(hit, e, 12);
    return true;
}
// Pulls the eye point back / down: hd = head, ahead = the forward offset (in/out); returns how far down the eye must go (low roof).
static float xr_fp_eye_clear(const float hd[3], float ahead[3], uint64_t now_ns) {
    float down = 0.0f;
    float len = sqrtf(ahead[0] * ahead[0] + ahead[2] * ahead[2]);
    if (!F.collide) return 0.0f;
    float want = len;   // how far forward the eye may go this frame
    float hit[3];
    if (len > 1e-3f) {
        // the line goes on past the eye by the margin: a wall just beyond the eye still counts
        float k = (len + F.col_margin) / len, far[3] = {hd[0] + ahead[0] * k, hd[1], hd[2] + ahead[2] * k};
        if (fp_bg_line(hd, far, hit)) {
            float dx = hit[0] - hd[0], dz = hit[2] - hd[2], d = sqrtf(dx * dx + dz * dz);
            want = fmaxf(0.0f, fminf(len, d - F.col_margin));
            if (F.col_log < 40) { F.col_log++; LOG("[fpcol] wall at %.1f from the head (%.1f %.1f %.1f): eye forward %.1f -> %.1f\n", d, hit[0], hit[1], hit[2], len, want); }
        }
    }
    if (len > 1e-3f) {   // solid actors (statues, chests, pots, doors, people): the background check does not see them
        float dir[3] = {ahead[0] / len, 0.0f, ahead[2] / len};
        want = xr_solid_reach(g_gcpu, hd, dir, want, F.col_margin);
    }
    // smoothing: closer is immediate (no frame inside the wall), farther eases back in
    float dt = F.col_ns ? (float)(now_ns - F.col_ns) * 1e-9f : 0.016f;
    if (dt > 0.1f) dt = 0.1f;
    F.col_ns = now_ns;
    if (want < F.col_fwd || F.col_fwd < 0) F.col_fwd = want;
    else F.col_fwd = fminf(want, F.col_fwd + 250.0f * dt);
    if (len > 1e-3f) { float f = fminf(F.col_fwd, len) / len; ahead[0] *= f, ahead[2] *= f; }
    // ceiling: a low roof over the head pushes the eye down
    {
        float room_need = 12.0f + F.col_margin * 0.5f;
        float base[3] = {hd[0] + ahead[0], hd[1], hd[2] + ahead[2]};
        float up[3] = {base[0], base[1] + room_need, base[2]};
        if (fp_bg_line(base, up, hit)) {
            float room = hit[1] - base[1];
            float need = room_need - room;
            if (need > 0.0f) down = fminf(need, 30.0f);
            if (F.col_log < 40) { F.col_log++; LOG("[fpcol] roof %.1f above the eye: eye down %.1f\n", room, down); }
        }
    }
    return down;
}

// The eye needs room all round, not only ahead: the near plane's corners and each eye's offset from the middle reach out sideways, and a
// wall beside Link was cut open (the underside of Skyloft seen through a cliff). `p` is where the eye would be (with the headset's own
// offset), `safe` a point in the open (the head): p is first kept on this side of any wall between them, then pushed to F.col_clear from
// every background triangle found by 8 level rays (at eye height and lower) and from every solid actor. LARECOMP_SSHD_FP_EYE_CLEAR=<units> (0 off).
static void eye_clear_round(const float safe[3], float p[3]) {
    float R = F.col_clear, hit[3];
    if (!F.collide || R <= 0.0f) return;
    float d[3] = {p[0] - safe[0], p[1] - safe[1], p[2] - safe[2]}, l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (l > 1e-3f) {
        float far[3] = {p[0] + d[0] / l * R, p[1] + d[1] / l * R, p[2] + d[2] / l * R};
        if (fp_bg_line(safe, far, hit)) {
            float dx = hit[0] - safe[0], dy = hit[1] - safe[1], dz = hit[2] - safe[2], k = fmaxf(0.0f, sqrtf(dx * dx + dy * dy + dz * dz) - R) / l;
            if (k < 1.0f) for (int i = 0; i < 3; i++) p[i] = safe[i] + d[i] * k;
        }
    }
    static const float U[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {0.7071f, 0.7071f}, {-0.7071f, -0.7071f}, {0.7071f, -0.7071f}, {-0.7071f, 0.7071f}};
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 8; i++) {
            float a[3] = {p[0], p[1] - (pass ? R * 0.6f : 0.0f), p[2]}, b[3] = {a[0] + U[i][0] * R, a[1], a[2] + U[i][1] * R};
            if (!fp_bg_line(a, b, hit)) continue;
            float dx = hit[0] - a[0], dz = hit[2] - a[2], push = R - sqrtf(dx * dx + dz * dz);
            if (push > 0.0f) p[0] -= U[i][0] * push, p[2] -= U[i][1] * push;
        }
    xr_solid_push(g_gcpu, p, R);
}

// LARECOMP_SSHD_FP_WALL_LOG=<n> (test): every n presents, the background's distance from the head and from the eye in 16 level directions (-1: none within 4 m)
static void wall_log(uint64_t now, const float head[3], const float eye[3]) {
    static int every = -1;
    static uint64_t last;
    if (every < 0) { const char *e = getenv("LARECOMP_SSHD_FP_WALL_LOG"); every = e ? atoi(e) : 0; }
    if (every <= 0 || now < last + (uint64_t)every) return;
    last = now;
    for (int w = 0; w < 2; w++) {
        const float *o = w ? eye : head;
        char s[400];
        int n = 0;
        for (int i = 0; i < 16; i++) {
            float a = (float)i * PI_F / 8.0f, to[3] = {o[0] + sinf(a) * 400.0f, o[1], o[2] + cosf(a) * 400.0f}, hit[3], d = -1.0f;
            if (fp_bg_line(o, to, hit)) d = hypotf(hit[0] - o[0], hit[2] - o[2]);
            n += snprintf(s + n, sizeof s - (size_t)n, " %d:%.0f", i * 45 / 2, (double)d);
        }
        LOG("[fpwall] f%llu %s %.0f %.0f %.0f |%s\n", (unsigned long long)now, w ? "eye " : "head", o[0], o[1], o[2], s);
    }
}

static _Atomic int g_climb_dist_test;   // (test) " dist=" in xrdrive.txt
void xr_fp_test_climb_dist(float d) { atomic_store(&g_climb_dist_test, (int)d); }
static bool climb_line(void *ctx, const float a[3], const float b[3], float hit[3]) { (void)ctx; return fp_bg_line(a, b, hit); }

bool xr_fp_camera(uint64_t cam_obj, const float pos[3], const float at[3], const float lp[3], float ly, float opos[3], float oat[3]) {
    if (!F.inited) env_init();
    fp_live();
    uint64_t now = renderer_present_count();
    F.fp_seen = true;
    frame_update(now, lp);
    { extern void xr_solid_test_tick(void); xr_solid_test_tick(); }
    float d0[3] = {at[0] - pos[0], at[1] - pos[1], at[2] - pos[2]};
    float len = sqrtf(d0[0] * d0[0] + d0[1] * d0[1] + d0[2] * d0[2]), h = sqrtf(d0[0] * d0[0] + d0[2] * d0[2]);
    if (!(len > 1e-3f) || !(h > 1e-3f)) return false;
    float G = atan2f(d0[0], d0[2]);
    atomic_store(&g_game_heading, G);
    // eye point: Link's head (the measured head bone height, a little forward along the view)
    float eye_dy = F.eye_fixed ? 150.0f : FU.eye_dy;
    bool head_fresh = !F.eye_old && !F.eye_fixed && FU.head_have && plat_now_ns() - FU.head_ns < 300000000ull;
    bool eh_low = false, eh_ground = false, eh_item = false;
    static uint64_t knocked_ms;
    if (xr_knock_stale(&knocked_ms, plat_now_ns() / 1000000u, FD.action == 0x36 || FD.action == 0x37)) head_fresh = false;
    float head[3] = {FU.head[0], FU.head[1], FU.head[2]};   // the head, as its offset from his place
    if (!F.eye_old && !F.eye_fixed && !eh_off()) {
        uint64_t t = plat_now_ns();
        float jx = lp[0] - F.eh_lp[0], jy = lp[1] - F.eh_lp[1], jz = lp[2] - F.eh_lp[2];
        if (jx * jx + jy * jy + jz * jz > 1000.0f * 1000.0f) xr_eh_reset(&F.eh);   // (a warp or another stage: what was standing height there is not carried over)
        memcpy(F.eh_lp, lp, 12);
        eh_low = (F.flags & (FLG_IN_WATER | FLG_CRAWLING)) || FD.action == 0x71;
        eh_ground = !eh_low && FD.action <= 0x3 && !(F.flags & (0x2u | FLG_LADDER | FLG_VINES | FLG_HANG_LEDGE | FLG_TIGHT_ROPE | FLG_SWING_ROPE));
        // standing with an item out (Bow, Slingshot, Clawshots, Gust Bellows) the eye is placed as on the ground
        eh_item = FD.action == 0x45u || FD.action == 0x46u || FD.action == 0x59u || FD.action == 0x69u;
        bool claw = FD.action == 0x5du || FD.action == 0x5eu;
        uint64_t pl = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
        if (pl >= GUEST_LO && pl < GUEST_HI && !(pl & 7)) {   // (no sample: his head's place in his object, so that the eye does not depend on the head being drawn)
            static XrEyePlace ep;
            static bool wet;
            static int wet_said;
            float at[3];
            memcpy(at, (const void *)(uintptr_t)(pl + PL_HEAD_AT), 12);
            if ((F.flags & FLG_IN_WATER) && !wet && wet_said < 10)   // (to check the field in water from any log)
                wet_said++, LOG("[xr_fp] in water (action %#x): head sample %s %.0f, head place %.0f %.0f %.0f over his feet\n", FD.action, head_fresh ? "fresh" : "stale", (double)head[1], (double)(at[0] - lp[0]), (double)(at[1] - lp[1]), (double)(at[2] - lp[2]));
            wet = (F.flags & FLG_IN_WATER) != 0;
            head_fresh = xr_eh_from_place(&ep, head_fresh, eh_ground || eh_item, claw, lp, at, ly, FD.action, head);
        }
        eye_dy = xr_eh_step(&F.eh, head_fresh, head[1], eh_ground, eh_low, claw, eh_item ? XR_EH_NO_ACTION : FD.action, (float)(t - F.eh_ns) * 1e-9f);
        F.eh_ns = t;
    }
    {   // LARECOMP_SSHD_EYE_LOG=<n> (test): the eye height and the head sample it comes from, every n presents (under either rule)
        static int every = -1;
        static uint64_t last;
        if (every < 0) { const char *e = getenv("LARECOMP_SSHD_EYE_LOG"); every = e ? atoi(e) : 0; }
        extern void xr_fp_face_log(unsigned *seen, unsigned *taken, float off[3]);
        if (every > 0 && now >= last + (uint64_t)every) {
            unsigned fs, ft;
            float fo[3];
            xr_fp_face_log(&fs, &ft, fo);
            LOG("[eye] f%llu face draws %u taken %u, last offset %.0f %.0f %.0f\n", (unsigned long long)now, fs, ft, fo[0], fo[1], fo[2]);
            last = now;
            LOG("[eye] f%llu action %#x flags %08x blend %.2f | eye %.1f head %.1f %s age %.0f ms | stand %.1f ground %d low %d | Link %.0f %.0f %.0f\n", (unsigned long long)now, FD.action, F.flags, F.blend, eye_dy, FU.head[1],
                head_fresh ? "fresh" : "STALE", FU.head_have ? (double)(plat_now_ns() - FU.head_ns) / 1e6 : -1.0, F.eh.stand, eh_ground, eh_low, lp[0], lp[1], lp[2]);
        }
    }
    float eye_h = eye_dy + F.eye_up;
    float hd[3] = {lp[0], lp[1] + eye_h, lp[2]};
    if (head_fresh) hd[0] = lp[0] + head[0], hd[1] = lp[1] + head[1] + F.eye_up, hd[2] = lp[2] + head[2];   // (his head bone, wherever it is)
    if (!F.eye_old && !F.eye_fixed && !eh_off()) {   // (samples stopped off the ground: the eye stays where the head was, turned with him)
        float ax, az;
        xr_eh_across(&F.eh, head_fresh, head[0], head[2], ly, eh_ground || eh_item, &ax, &az);
        if (!head_fresh) hd[0] = lp[0] + ax, hd[2] = lp[2] + az;
    }
    // The Fatal Blow (actions 0x60 leap, 0x61 stab, 0x62 / 0x63 pull out and step back): he somersaults 200+ units up and comes down on the enemy. The eye does NOT ride his head through it:
    // the horizon is held (as always: the heading is ours, no pitch or roll of his is ever taken) and the eye glides to where he lands along the ground, its height low-passed hard (about
    // 0.5 s per third of the way: the leap's rise is never followed), its place across the ground quickly; for 0.5 s after the last of these actions it eases back onto his head.
    // LARECOMP_SSHD_FP_LEAP=head follows his head as before.
    {
        static int mode = -1;
        static float e[3], w;
        static bool have;
        if (mode < 0) { const char *en = getenv("LARECOMP_SSHD_FP_LEAP"); mode = !(en && !strcmp(en, "head")); }
        bool leap = mode && FD.action >= 0x60 && FD.action <= 0x63;
        static uint64_t lf;
        if (now != lf) {
            lf = now;
            if (leap) { if (!have) memcpy(e, hd, sizeof e), have = true; w = 1.0f; }
            else if (w > 0.0f) w = fmaxf(0.0f, w - 1.0f / 30.0f);
            if (w > 0.0f) e[0] += (hd[0] - e[0]) * 0.20f, e[2] += (hd[2] - e[2]) * 0.20f, e[1] += (hd[1] - e[1]) * (leap ? 0.02f : 0.12f);
            else have = false;
        }
        if (w > 0.0f) for (int i = 0; i < 3; i++) hd[i] += (e[i] - hd[i]) * w;
        F.leap = leap || w > 0.0f;
    }
    {   // Knocked down (actions 0x36 flung back, 0x37 lying and getting up): xr_knockdown.h. LARECOMP_SSHD_FP_KNOCK=head: the eye follows his head as before.
        static int mode = -1;
        static XrKnock k;
        static float eye[3];
        static bool active;
        static uint64_t kf, last_kf;
        if (mode < 0) { const char *en = getenv("LARECOMP_SSHD_FP_KNOCK"); mode = !(en && !strcmp(en, "head")); }
        if (mode && now != kf) {
            kf = now;
            for (int i = 0; i < 3; i++) eye[i] = hd[i] - lp[i];
            bool down = FD.action == 0x36 || FD.action == 0x37;
            float ground = 0.0f;
            if (down || k.on) {   // (the game's line check under the eye: a slope rises under a lying eye that is ahead of his feet)
                const float *at_e = k.on ? k.off : eye;
                float a[3] = {lp[0] + at_e[0], lp[1] + 140.0f, lp[2] + at_e[2]}, b[3] = {a[0], lp[1] - 100.0f, a[2]}, g[3];
                if (fp_bg_line(a, b, g)) ground = g[1] - lp[1];
            }
            if (now > last_kf + 4) k.on = false;   // (a cutscene or a menu in between: nothing of an old fall is carried on)
            last_kf = now;
            active = xr_knock_step(&k, eye, down, ground);
        }
        if (active) for (int i = 0; i < 3; i++) hd[i] = lp[i] + eye[i];
    }
    {   // sneaking: the eye goes down and up again in about 0.3 s
        static float drop, depth = -1;
        static uint64_t cf;
        static int said = 0;
        if (depth < 0) { const char *en = getenv("LARECOMP_SSHD_CROUCH_DROP"); depth = en ? (float)atof(en) : 55.0f; if (!(depth >= 0 && depth <= 90)) depth = 55.0f; }
        const bool ok = !F.bird && !(F.flags & (FLG_IN_WATER | FLG_CRAWLING | FLG_LADDER | FLG_VINES | FLG_HANG_LEDGE | FLG_TIGHT_ROPE | FLG_SWING_ROPE)) && !(FD.action >= 0x60 && FD.action <= 0x63) &&
                        FD.action != 0x36 && FD.action != 0x37;
        const int want = ok && atomic_load(&g_crouch_want);
        atomic_store(&g_crouch_ok, ok), atomic_store(&g_crouch_ok_f, now);
        if (now != cf) {
            if (now > cf + 30) drop = 0;   // (a scene or a menu in between)
            cf = now, drop += ((want ? depth : 0.0f) - drop) * 0.15f;
            if (want != said) said = want, LOG("[xr_fp] f%llu sneaking %s (speed %.0f, eye %.0f over his place)\n", (unsigned long long)now, want ? "on" : "off", (double)F.speed, (double)(hd[1] - lp[1]));
        }
        hd[1] -= drop;
    }
    {   // LARECOMP_SSHD_EYE_PATH=1 (research): every present, where the eye goes (over his place) and his action: the steps and the lowest height of a hit or a knock-down
        static int on = -1;
        static uint64_t at_f;
        if (on < 0) { const char *en = getenv("LARECOMP_SSHD_EYE_PATH"); on = en && atoi(en) != 0; }
        if (on && at_f != now) at_f = now, LOG("[eyep] %llu %#x %#x %.1f %.1f %.1f %.1f %.1f %.1f %.2f\n", (unsigned long long)now, FD.action, F.flags, (double)(hd[0] - lp[0]), (double)(hd[1] - lp[1]), (double)(hd[2] - lp[2]), (double)lp[0], (double)lp[1], (double)lp[2], (double)F.blend);
    }
    const int body = xr_body_state(F.flags, FD.action);
    uint64_t pl_now = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
    const float his = pl_now >= GUEST_LO && pl_now < GUEST_HI && !(pl_now & 7) ? (float)*(volatile int16_t *)(uintptr_t)(pl_now + 0x13e) * PI_F / 32768.0f : F.base;
    if (body == XR_BODY_ROPE_WALK) {   // his lean rolls his head 20 cm and more to the side: the eye takes less than a third of that, it stays near the rope
        const float rx = -cosf(his), rz = sinf(his), side = ((hd[0] - lp[0]) * rx + (hd[2] - lp[2]) * rz) * 0.7f;
        hd[0] -= rx * side, hd[2] -= rz * side;
    }
    // the game's own first-person item camera (Slingshot / Beetle / Bow aim / dowsing): the camera is at his head already - leave it, keep the pitch
    float dpx = pos[0] - hd[0], dpy = pos[1] - hd[1], dpz = pos[2] - hd[2];
    // The Beetle in flight: his action stays 0x5f (aiming it and flying it), and the view is in the Beetle: the eye at its actor (xr_beetle.c), a little above its body, looking the way it
    // flies with a LEVEL horizon (no pitch, no bank: the head looks up and down and round itself and never steers: the game steers by the controller alone). The heading eases from
    // where his view looked to the Beetle's at the launch and follows it smoothed. His base heading is untouched, so the view is back in his head, looking where it looked, the
    // moment the Beetle is in his hand again, and also when his action changes (hit, knocked down, dead). His body is not "the player's body" meanwhile: nothing of him is hidden and
    // his hands stay the game's. LARECOMP_SSHD_BEETLE_VIEW=0: the view stays in his head; =pitch: it also climbs and dives with the Beetle; =cam: the game's camera instead of the actor.
    // LARECOMP_SSHD_BEETLE_FWD / _UP=<units>: the eye's place from the Beetle (defaults 30 / 45), along the Beetle's own nose and back (they tilt with its climb and dive; the view stays level).
    {
        static int mode = -1; static float e_fwd = 30.0f, e_up = 45.0f;
        static bool was; static float hs, lastp[3], speed; static uint64_t lf; static int said;
        if (mode < 0) {
            const char *e = getenv("LARECOMP_SSHD_BEETLE_VIEW");
            mode = e && !strcmp(e, "0") ? 0 : e && !strcmp(e, "pitch") ? 2 : e && !strcmp(e, "cam") ? 3 : 1;
            if ((e = getenv("LARECOMP_SSHD_BEETLE_FWD"))) e_fwd = (float)atof(e);
            if ((e = getenv("LARECOMP_SSHD_BEETLE_UP"))) e_up = (float)atof(e);
        }
        XrBeetle bt;
        bool have = mode && FD.action == 0x5f && xr_beetle_read(&bt, true);
        float far2 = dpx * dpx + dpy * dpy + dpz * dpz;
        // flying: the actor's state is any but "Wait" (in his hand) and "...ReturnWait" (back at him already: MoveCancelWait, the crash or recall where it happened, still counts). Without the
        // actor (never seen): the game's camera is far from his head (the aim camera sits a few metres off while the actor is still being looked for).
        bool fly = have ? strcmp(bt.state, "Wait") != 0 && !strstr(bt.state, "ReturnWait") : mode && FD.action == 0x5f && far2 > (was ? 300.0f * 300.0f : 600.0f * 600.0f);
        atomic_store(&g_beetle_pub, fly);
        if (fly) {
            bool actor = have && mode != 3;
            float want = actor ? (float)bt.rot[1] * PI_F / 32768.0f : G;
            if (!was) {
                hs = F.base_hold ? F.base : G, speed = 0.0f, lf = now;
                if (actor) memcpy(lastp, bt.pos, 12);
                if (said++ < 8) LOG("[xr_fp] f%llu the Beetle flies (%s): the view goes into it (heading %.1f -> %.1f; base heading kept for the return)\n", (unsigned long long)now, have ? bt.state : "by the camera", (double)(hs * 57.2958f), (double)(want * 57.2958f));
                was = true;
            }
            if (now != lf) {   // (once a present: the camera may be asked more than once)
                lf = now;
                float dh = wrap(want - hs) * 0.13f;
                hs = wrap(hs + dh);
                if (actor) {
                    float d = sqrtf((bt.pos[0] - lastp[0]) * (bt.pos[0] - lastp[0]) + (bt.pos[1] - lastp[1]) * (bt.pos[1] - lastp[1]) + (bt.pos[2] - lastp[2]) * (bt.pos[2] - lastp[2]));
                    speed += (fminf(d, 100.0f) * 60.0f - speed) * 0.1f;
                    memcpy(lastp, bt.pos, 12);
                }
                // the comfort vignette: from the turn, and a part of it from the speed
                F.turn_rate = fmaxf(F.turn_rate, fmaxf(fminf(fabsf(dh) * 60.0f, 4.0f), fminf(speed / 2000.0f, 0.7f) * 2.1f));
            }
            F.game_aim = false, F.hand_aim = true;   // (his facing is the game's)
            atomic_store(&g_aim_pub, 0), atomic_store(&g_active_pub, 0), atomic_store(&g_blend_pub, 0.0f);
            float el = mode == 2 ? atan2f(d0[1], h) : 0.0f;
            float dir[3] = {sinf(hs) * cosf(el), sinf(el), cosf(hs) * cosf(el)};
            if (actor) {
                float by = (float)bt.rot[1] * PI_F / 32768.0f, bp = -(float)bt.rot[0] * PI_F / 32768.0f;   // (the Beetle's heading and climb: negative x turn = nose up)
                float ahead = e_fwd * cosf(bp) - e_up * sinf(bp), rise = e_fwd * sinf(bp) + e_up * cosf(bp);
                float eye[3] = {bt.pos[0] + sinf(by) * ahead, bt.pos[1] + rise, bt.pos[2] + cosf(by) * ahead}, hit[3];
                if (fp_bg_line(bt.pos, eye, hit)) for (int i = 0; i < 3; i++) eye[i] = bt.pos[i] + (hit[i] - bt.pos[i]) * 0.6f;   // (flying under a roof or along a wall: the eye stays on this side)
                eye_clear_round(bt.pos, eye);
                memcpy(opos, eye, 12);
                {   // LARECOMP_SSHD_BEETLE_LOG: where the eye is and how far the ground is under it (the game's line check)
                    static int every = -1; static uint64_t last;
                    if (every < 0) { const char *en = getenv("LARECOMP_SSHD_BEETLE_LOG"); every = en ? atoi(en) : 0; }
                    if (every > 0 && now >= last + (uint64_t)every) {
                        float down[3] = {eye[0], eye[1] - 3000.0f, eye[2]}, g[3];
                        last = now;
                        LOG("[xr_fp] f%llu Beetle eye %.0f %.0f %.0f, ground %.0f under it\n", (unsigned long long)now, (double)eye[0], (double)eye[1], (double)eye[2], fp_bg_line(eye, down, g) ? (double)(eye[1] - g[1]) : -1.0);
                    }
                }
            } else memcpy(opos, pos, 12);
            for (int i = 0; i < 3; i++) oat[i] = opos[i] + dir[i] * len;
            float *up = (float *)(uintptr_t)(cam_obj + 0x80);   // (LookAtCamera mUp: no bank)
            up[0] = 0.0f, up[1] = 1.0f, up[2] = 0.0f;
            return true;
        }
        if (was && said < 16) { said++; LOG("[xr_fp] f%llu the Beetle's flight is over (%s, action %#x): the view is back in his head, base heading %.1f\n", (unsigned long long)now, have ? bt.state : "no actor", FD.action, (double)(F.base * 57.2958f)); }
        was = false;
    }
    // (by the action, the distance only as a further condition: xr_gamecam.h. With his back to a wall the third-person camera is just as close.)
    const float near2 = dpx * dpx + dpy * dpy + dpz * dpz;
    bool aim = xr_gamecam_item(FD.action, near2, F.leap);
    if (!aim && !F.leap && near2 < XR_GAMECAM_NEAR * XR_GAMECAM_NEAR) {   // (said once for each action: an item camera missing from the list shows here)
        static uint32_t said[8];
        if (FD.action < 256 && !(said[FD.action >> 5] & (1u << (FD.action & 31))))
            said[FD.action >> 5] |= 1u << (FD.action & 31), LOG("[xr_fp] f%llu the game's camera is %.0f from his head in action %#x: not an item camera, the view stays (heading %.1f, game camera %.1f)\n", (unsigned long long)now, (double)sqrtf(near2), FD.action, (double)(F.base * 57.2958f), (double)(G * 57.2958f));
    }
    { extern bool xr_aim_keeps_view(uint32_t action); F.hand_aim = xr_aim_keeps_view(FD.action); }
    if (F.hand_aim) aim = false;   // (xr_aim.c: the hand aims, the view stays the player's head: no hand-over to the game's aim camera, no snap of the base heading)
    F.game_aim = aim;
    atomic_store(&g_aim_pub, aim);
    if (atomic_exchange(&g_recenter, 0)) F.base_hold = false;
    if (aim || F.blend <= 0.0f) {
        F.base = G, F.base_hold = aim && F.blend > 0.0f;   // (kept when the item camera ends: the view does not jump to where the third-person camera comes back)
        atomic_store(&g_active_pub, 0);
        atomic_store(&g_blend_pub, aim ? 1.0f : 0.0f);
        atomic_store(&g_base_pub, G);
        return false;
    }
    if (!F.base_hold) F.base = G, F.base_hold = true;
    if (atomic_exchange(&g_test_base_set, 0)) F.base = wrap(atomic_load(&g_test_base)), F.base_hold = true;   // (test aid: xr_fp_test_base)
    // comfort turns since the last call (+ = left = + heading)
    float turn = atomic_exchange(&g_turn_pending, 0.0f);
    {   // at the start of a climb or a hang the view turns, once, to where he faces (the wall; under the rope, across it), and back along the rope when he is up again. A turn of the player's own ends it.
        static int was;
        static bool turning;
        static float head0;
        static uint64_t tf;
        if (now != tf) {
            const float dt = now > tf && now - tf < 30 ? (float)(now - tf) / 60.0f : 1.0f / 60.0f;
            tf = now;
            const bool held = body >= XR_BODY_ROPE_HANG, start = (held && was < XR_BODY_ROPE_HANG) || (body == XR_BODY_ROPE_WALK && was == XR_BODY_ROPE_HANG);
            was = body;
            if (start) turning = true, head0 = atomic_load(&g_head_yaw_pub);
            if (turn != 0.0f) turning = false;
            if (turning) {
                bool done;
                const float to = xr_climb_face(F.base, wrap(his - head0), dt, F.turn_mode == 1, &done);
                F.turn_rate = fmaxf(F.turn_rate, fabsf(wrap(to - F.base)) / dt);
                F.base = wrap(to), turning = !done;
            }
        }
    }
    if (turn != 0.0f) {
        F.base = wrap(F.base + turn);
        F.turn_rate = fmaxf(F.turn_rate, fminf(fabsf(turn) * 60.0f, 4.0f));   // a snap counts as a short burst
    }
    float b = F.blend, sb = b * b * (3.0f - 2.0f * b);   // smoothstep: the switch eases in and out
    atomic_store(&g_blend_pub, b);
    atomic_store(&g_active_pub, b >= 0.5f);
    atomic_store(&g_base_pub, F.base);
    // direction: the base heading, level (the game's third-person camera looks down at Link; the headset's pitch comes on top), blended with the game's
    float fpd[3] = {sinf(F.base) * len, 0.0f, cosf(F.base) * len};
    float dir[3] = {d0[0] + (fpd[0] - d0[0]) * sb, d0[1] + (fpd[1] - d0[1]) * sb, d0[2] + (fpd[2] - d0[2]) * sb};
    float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (dl < 1e-3f) return false;
    for (int i = 0; i < 3; i++) dir[i] *= len / dl;
    float efwd = F.eye_fwd + F.run_fwd * F.run_k;
    // holding a thing to push / pull: the eye goes back from it and a little up (his face is against it: it filled the view), with the view's blend time
    { static float k; static uint64_t ns;
      uint64_t t = plat_now_ns();
      float dt = ns ? fminf((float)(t - ns) * 1e-9f, 0.1f) : 0.0f;
      ns = t;
      k = clampf(k + (atomic_load(&g_on_object) ? dt : -dt) / fmaxf(F.blend_s, 0.05f), 0.0f, 1.0f);
      F.hold_k = k * k * (3.0f - 2.0f * k); }
    float ahead[3] = {sinf(F.base) * efwd, 0, cosf(F.base) * efwd};
    float safe[3] = {hd[0], hd[1], hd[2]};
    if (F.hold_k > 0.0f) {   // (back along HIS facing: it is square to the thing, the head may look anywhere)
        float his = atomic_load(&g_his_yaw);
        ahead[0] -= sinf(his) * F.hold_back * F.hold_k, ahead[2] -= cosf(his) * F.hold_back * F.hold_k, ahead[1] += F.hold_up * F.hold_k;
    }
    hd[1] -= xr_fp_eye_clear(hd, ahead, plat_now_ns());
    float eye[3], lean[3] = {0, 0, 0};
    if (plat_now_ns() - g_hand_eye.ns < 300000000ull) memcpy(lean, g_hand_eye.lean, 12);   // (the headset's own offset from the camera: a lean into a wall counts too)
    for (int i = 0; i < 3; i++) eye[i] = hd[i] + ahead[i] + lean[i];
    {   // climbing and ledges: the eye held out from the wall (xr_climb.h), eased over from his head and back (over the top, jumping off, falling)
        static XrClimb climb;
        static uint64_t cf;
        static float ce[3], cs[3], w, dist = -1.0f;
        static float dist_env = -2.0f;
        if (dist_env < -1.0f) { const char *e = getenv("LARECOMP_SSHD_FP_CLIMB_DIST"); dist_env = e && *e ? clampf((float)atof(e), 20.0f, 150.0f) : -1.0f; }
        if (dist < 0 || (F.flags & (FLG_LADDER | FLG_VINES | FLG_HANG_LEDGE))) dist = dist_env > 0 ? dist_env : (F.flags & FLG_VINES) ? XR_CLIMB_DIST_VINES : XR_CLIMB_DIST;   // (kept on the way off)
        if (atomic_load(&g_climb_dist_test) > 0) dist = clampf((float)atomic_load(&g_climb_dist_test), 20.0f, 150.0f);
        if (now != cf) {
            const float dt = now > cf && now - cf < 30 ? (float)(now - cf) / 60.0f : 1.0f / 60.0f;
            if (now > cf + 30) climb.w = 0.0f, climb.have = false;   // (a scene or a menu in between)
            cf = now;
            w = xr_climb_step(&climb, (body == XR_BODY_CLIMB && FD.action != 0x2au /* ladder top-out: with his head over the edge, or his hat passes the eye */) || body == XR_BODY_LEDGE, lp, his, hd[1] - lp[1], dt, dist, climb_line, NULL, ce, cs);
            static int every = -1;
            if (every < 0) { const char *e = getenv("LARECOMP_SSHD_CLIMB_LOG"); every = e ? atoi(e) : 0; }
            if (every > 0 && now % (uint64_t)every == 0 && pl_now >= GUEST_LO && pl_now < GUEST_HI)
                LOG("[climb] f%llu body %d action %#x flags %08x w %.2f | wall %.1f ahead, eye %.0f %.0f %.0f from him, head %.0f up | stick %.2f angle %d world %d his %d | gyro %.2f %.2f acc %.2f\n", (unsigned long long)now, body, FD.action, F.flags, (double)w,
                    (double)climb.d, (double)(ce[0] - lp[0]), (double)(ce[1] - lp[1]), (double)(ce[2] - lp[2]), (double)(hd[1] - lp[1]), (double)*(float *)(uintptr_t)(pl_now + 0x64e4), *(int16_t *)(uintptr_t)(pl_now + 0x645c), *(int16_t *)(uintptr_t)(pl_now + 0x645e),
                    *(int16_t *)(uintptr_t)(pl_now + 0x13e), (double)*(float *)(uintptr_t)(pl_now + 0x6648), (double)*(float *)(uintptr_t)(pl_now + 0x664c), (double)*(float *)(uintptr_t)(pl_now + 0x65f0));
        }
        if (w > 0.0f) for (int i = 0; i < 3; i++) eye[i] += (ce[i] + lean[i] - eye[i]) * w, safe[i] += (cs[i] - safe[i]) * w;
    }
    eye_clear_round(safe, eye);
    wall_log(now, safe, eye);
    for (int i = 0; i < 3; i++) opos[i] = pos[i] + (eye[i] - lean[i] - pos[i]) * sb, oat[i] = opos[i] + dir[i];
    return true;
}

void xr_fp_cam_pos(float pos[3]) { memcpy(pos, g_cam_pos, 12); }   // (runtime/hle/vr_hits.c: the eye of the last camera update)
void xr_fp_after_head(float out_heading, float head_yaw, const float pos[3], const float at[3]) {
    memcpy(g_cam_pos, pos, 12), memcpy(g_cam_at, at, 12);
    atomic_store(&g_out_heading, out_heading);
    atomic_store(&g_head_yaw_pub, head_yaw);
    F.last_out_heading = out_heading;
    { extern void xr_fp_probe_tick(void); xr_fp_probe_tick(); }
    // Link's body yaw follows the view (so that throws, rolls, sword moves and lock-on go where he looks, not where Link faces):
    //   hard (his yaw = the view heading every frame) while the stick pushes forward, ZL is held, ~30 frames after any action button, during attacks (the ATTACK_MOVE action flag 0x8000000; the item-use bits are not trusted: unverified, they may stay set while idle);
    //   idle: a slow catch-up (90 deg/s) once the head is more than 45 degrees off his body; inside the dead zone nothing is written (no constant spinning).
    //   Sideways / backward stick is left to the game (a hard follow would turn every direction into "forward").
    static uint64_t last_f; uint64_t nowf = renderer_present_count();
    int req = atomic_exchange(&g_face_req, 0);
    if (nowf == last_f) req = 0;
    if (req) F.face_frames = F.face_look == 2 ? 30 : 10;
    if (g_face_old < 0) { const char *e = getenv("LARECOMP_SSHD_FP_FACE"); g_face_old = e && !strcmp(e, "old"); }
    if (F.face_look && nowf != last_f && F.blend >= 0.5f && !F.game_aim && !F.hand_aim) {   // (hand aim: his facing is the game's own, from the aim yaw xr_aim.c gives it)
        uint64_t p = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
        if (p >= GUEST_LO && p < GUEST_HI && !(p & 7) && *(volatile uint64_t *)(uintptr_t)p == MAIN_BASE + 0x1637D28ull) {
            volatile int16_t *yp = (volatile int16_t *)(uintptr_t)(p + 0x13e);
            bool fatal = FD.action >= 0x60 && FD.action <= 0x63;   // (the Fatal Blow turns him to the enemy itself: his yaw is the game's through the leap)
            bool may = g_face_old ? !fatal : xr_face_may_turn(FD.action, F.flags) && !xr_view_event_running();   // (nor while an event runs: a door, a chest, a talk turns him itself)   // (not while the game leads him: a grab, a ledge, a ladder ...)
            bool hard = F.face_frames > 0;
            if (F.face_frames > 0) F.face_frames--;
            if (F.face_look == 2) hard = hard || atomic_load(&g_move_fwd) || atomic_load(&g_lock_held) || (F.flags & 0x8000000u);
            if (atomic_load(&g_grab_hold)) may = false;
            if (!may) hard = false, F.face_frames = 0;   // (the game took him over: the window after A ends here)
            if (hard) {
                *yp = (int16_t)lroundf(wrap(out_heading) / PI_F * 32768.0f);
                static int said;
                if (said++ < 6) LOG("[xr_fp] Link turned to face the view: heading %.1f deg\n", (double)(out_heading * 57.2958f));
            } else if (may && F.face_look == 2) {
                // standing: once the view is more than 45 degrees off his body, he turns all the way round to it (not to the edge of 45: his back stayed in sight). Not while he
                // does something (the Fatal Blow's leap, actions 0x60..0x63, too: idle below is action <= 2), hangs, climbs or swims.
                static bool turning;
                static float held, start = 0.7854f, wait_s = 0.0f;
                static uint64_t t_prev;
                static int cfg = -1;
                if (cfg < 0) {   // LARECOMP_SSHD_FP_IDLE_FOLLOW=degrees,seconds (default 45,0)
                    float d, s;
                    const char *e = getenv("LARECOMP_SSHD_FP_IDLE_FOLLOW");
                    cfg = 0;
                    if (e && sscanf(e, "%f,%f", &d, &s) == 2 && d >= 5.0f && d <= 170.0f && s >= 0.0f) start = d * PI_F / 180.0f, wait_s = s;
                }
                uint64_t t_now = plat_now_ns();
                float dt = t_prev ? clampf((float)(t_now - t_prev) * 1e-9f, 0.0f, 0.1f) : 0.0f;
                t_prev = t_now;
                float cur = (float)*yp * PI_F / 32768.0f, err = wrap(out_heading - cur);
                bool idle = FD.action <= 0x2 && F.speed < 30.0f && !(F.flags & (FLG_LADDER | FLG_VINES | FLG_HANG_LEDGE | FLG_IN_WATER | FLG_CRAWLING | FLG_TIGHT_ROPE | FLG_SWING_ROPE));
                static int net_face = -1;   // LARECOMP_SSHD_NET_FACE=0: the Bug Net keeps the 45 degrees
                if (net_face < 0) { const char *e = getenv("LARECOMP_SSHD_NET_FACE"); net_face = !(e && atoi(e) == 0); }
                const float start_now = xr_face_idle_start(start, xr_body_net_in_hand(), net_face);
                // (a follow set tighter than the default never turns a raised shield away from an enemy, or him off a lock-on; carrying is not "idle")
                extern bool sshd_shield_raised(void);
                if (start_now < 0.78f && (sshd_shield_raised() || atomic_load(&g_lock_held))) idle = false;
                {   // ... and never while the game offers an A-button prompt (LARECOMP_SSHD_FP_IDLE_PROMPT=0: turn anyway)
                    static int wait_prompt = -1;
                    if (wait_prompt < 0) { const char *e = getenv("LARECOMP_SSHD_FP_IDLE_PROMPT"); wait_prompt = !(e && atoi(e) == 0); }
                    uint64_t am = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + 0x1827368ull);
                    uint32_t offered = wait_prompt && am >= GUEST_LO && am < GUEST_HI && !(am & 7) ? *(volatile uint32_t *)(uintptr_t)(am + 0x198) : 0;
                    idle = xr_face_idle_may(idle, offered, wait_prompt ? *(volatile uint8_t *)(uintptr_t)(p + 0x638e) : 0);
                }
                if (!idle) turning = false, held = 0;
                else xr_face_idle_follow(err, dt, start_now, wait_s, &held, &turning);
                if (turning) {
                    float step = clampf(err, -0.0524f, 0.0524f);   // 3 degrees a present
                    *yp = (int16_t)lroundf(wrap(cur + step) / PI_F * 32768.0f);
                }
            }
        }
    }
    // (published after his yaw was read: the input thread sees a matching pair)
    { uint64_t p = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
      const bool ok = p >= GUEST_LO && p < GUEST_HI && !(p & 7);
      bool on = !g_face_old && xr_face_stick_on_object(F.flags) && ok;
      const int body = ok && F.blend >= 0.5f ? xr_body_state(F.flags, FD.action) : XR_BODY_FREE;
      if (on || body) atomic_store(&g_his_yaw, (float)*(volatile int16_t *)(uintptr_t)(p + 0x13e) * PI_F / 32768.0f);
      static int arms = -1;
      if (arms < 0) { const char *e = getenv("LARECOMP_SSHD_FP_CLIMB_ARMS"); arms = !(e && atoi(e) == 0); }
      FD.his_arms = arms && body >= XR_BODY_ROPE_HANG;
      atomic_store(&g_body, body);
      atomic_store(&g_on_object, on); }
    last_f = nowf;
}

void xr_fp_set_face_old(int old) { g_face_old = old; }   // (test aid: xr_fp_probe.c compares both rules in one start)

float xr_fp_blend(void) { return atomic_load(&g_blend_pub); }
bool xr_fp_to_view(const float W[12], float MV[12]);
bool xr_fp_claw_view(float v[3]) {   // the claw object's place in the game camera's view space (draw path)
    if (!FD.claw_ok) return false;
    const float W[12] = {1, 0, 0, FD.claw[0], 0, 1, 0, FD.claw[1], 0, 0, 1, FD.claw[2]}; float MV[12];
    if (!xr_fp_to_view(W, MV)) return false;
    v[0] = MV[3], v[1] = MV[7], v[2] = MV[11];
    return true;
}
uint32_t xr_fp_action(void) { return FD.action; }   // (his action number as the camera hook last read it: the draw path's copy)
bool xr_fp_hide_head(void) { return xr_view_first_person() && (atomic_load(&g_blend_pub) >= 0.35f); }
bool xr_fp_hide_arms(void) {
    static int arms = -1;
    if (arms < 0) { const char *e = getenv("LARECOMP_SSHD_FP_ARMS"); arms = !(e && (!strcmp(e, "show") || !strcmp(e, "0"))); }
    // LARECOMP_SSHD_FP_ARMS_SHOW_AT=<present frame>[:<end frame>]: the arms come back from there on (until the end frame) (test: a before / after pair in one run)
    static long show_at = -2, show_end = -1;
    if (show_at == -2) { const char *e = getenv("LARECOMP_SSHD_FP_ARMS_SHOW_AT"); show_at = e ? atol(e) : -1; if (e && strchr(e, ':')) show_end = atol(strchr(e, ':') + 1); }
    if (show_at >= 0 && (long)renderer_present_count() >= show_at && (show_end < 0 || (long)renderer_present_count() < show_end)) return false;
    return arms && !FD.his_arms && xr_view_first_person() && atomic_load(&g_blend_pub) >= 0.9f && !atomic_load(&g_aim_pub);
}
// The gap in a blend into or out of first person: his body is already hidden (blend 0.35 and up, xr_fp_hide_head) but the hands are not at the controllers yet (0.9, xr_fp_hide_arms).
// In it nothing placed what he holds: the item hung in the air alone for about a quarter of a second (xr_body.c hides it with him in that time).
bool xr_fp_blend_gap(void) {
    static int arms = -1;
    if (arms < 0) { const char *e = getenv("LARECOMP_SSHD_FP_ARMS"); arms = !(e && (!strcmp(e, "show") || !strcmp(e, "0"))); }
    // (Only in a RUNNING blend, and never longer than the blend's own time plus a second: xr_blend_gap.h. Render thread only: a plain static.)
    static XrBlendGap g;
    return xr_blend_gap_step(&g, arms && xr_view_first_person() && !atomic_load(&g_aim_pub), atomic_load(&g_blend_pub), renderer_present_count(), F.blend_s);
}
// Running (his speed over ~230 units/s, hysteresis): the lower body goes too (xr_body.c head_back_hide): at a run his legs swing and the lean puts the belt into the view now and then.
bool xr_fp_running(void) { return FD.running && !getenv("LARECOMP_SSHD_FP_RUN_HIDE_OFF"); }
bool xr_fp_game_aim_mode(void) { return atomic_load(&g_aim_pub) != 0; }
float xr_fp_vignette(void) { return xr_view_first_person() ? FD.vig : 0.0f; }
void xr_fp_recenter(void) { atomic_store(&g_recenter, 1); }
void xr_fp_set_view_heading(float h) { F.base = h, F.base_hold = true; }   // (test aid, game thread: xr_solid.c GOTO)
bool xr_fp_hud(float *scale, float *drop) {
    if (!F.inited) env_init();
    fp_live();
    if (!xr_view_first_person() || (atomic_load(&g_blend_pub) < 0.5f && !atomic_load(&g_beetle_pub))) return false;   // (in the Beetle: the same small HUD)
    if (scale) *scale = F.hud_scale;
    if (drop) *drop = F.hud_drop;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- the pad
// A pressed at a rolling log: turn him to it once, before the game reads the press (xr_fp_face.h). true = done.
static bool grab_turn(void) {
    uint64_t p = *(volatile uint64_t *)(uintptr_t)(MAIN_BASE + OFF_PLAYER);
    if (p < GUEST_LO || p >= GUEST_HI || (p & 7) || *(volatile uint64_t *)(uintptr_t)p != MAIN_BASE + 0x1637D28ull) return false;
    if (xr_view_event_running() || FD.action > 0x08 || (F.flags & (FLG_LADDER | FLG_VINES | FLG_HANG_LEDGE | FLG_IN_WATER | FLG_CRAWLING))) return false;
    volatile int16_t *yp = (volatile int16_t *)(uintptr_t)(p + 0x13e);
    float lp[3], his = (float)*yp * PI_F / 32768.0f, view = atomic_load(&g_base_pub) + atomic_load(&g_head_yaw_pub), out;
    for (int i = 0; i < 3; i++) lp[i] = *(volatile float *)(uintptr_t)(p + 0x144 + 4 * i);
    uint64_t node = p + 0x40;   // the actor list Link is in
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = *(volatile uint64_t *)(uintptr_t)(node + 8);
        if (prev < GUEST_LO || prev >= GUEST_HI || (prev & 7)) break;
        node = prev;
    }
    for (int i = 0; i < 8192 && node >= GUEST_LO && node < GUEST_HI && !(node & 7); i++, node = *(volatile uint64_t *)(uintptr_t)node) {
        uint64_t a = *(volatile uint64_t *)(uintptr_t)(node + 16);
        if (a < GUEST_LO || a >= GUEST_HI || (a & 7) || *(volatile uint8_t *)(uintptr_t)(a + 0x12) != 1 || *(volatile uint16_t *)(uintptr_t)(a + 0x10) != 0x15) continue;
        float log[3];
        for (int k = 0; k < 3; k++) log[k] = *(volatile float *)(uintptr_t)(a + 0x144 + 4 * k);
        if (!xr_face_log_grab(lp, his, view, log, (float)*(volatile int16_t *)(uintptr_t)(a + 0x13e) * PI_F / 32768.0f, &out)) continue;
        *yp = (int16_t)lroundf(wrap(out) / PI_F * 32768.0f);
        LOG("[xr_fp] A at a log: Link turned square to it (%.1f deg, was %.1f, view %.1f)\n", (double)(out * 57.2958f), (double)(his * 57.2958f), (double)(view * 57.2958f));
        return true;
    }
    return false;
}

void xr_fp_input(bool in_world, uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (!F.inited) env_init();
    fp_live();
    float t = xr_controls_turn_deg();   // the headset path's comfort turn (its snap / smooth mode already took the right stick)
    if (!F.turn_acc_init) F.turn_acc_total = t, F.turn_acc_init = true;
    if (t != F.turn_acc_total) {
        if (in_world && atomic_load(&g_active_pub)) { float old = atomic_load(&g_turn_pending); atomic_store(&g_turn_pending, old + (t - F.turn_acc_total) * PI_F / 180.0f); }
        F.turn_acc_total = t;
    }
    if (!in_world || !xr_view_first_person() || !atomic_load(&g_active_pub)) { F.last_turn_ns = 0; return; }
    uint64_t nsec = plat_now_ns();
    float dt = F.last_turn_ns ? (float)(nsec - F.last_turn_ns) * 1e-9f : 0.0f;
    F.last_turn_ns = nsec;
    if (dt > 0.1f) dt = 0.1f;
    // comfort turn from the game's right stick x (the pad path: keyboard, a pad, the scripted input); consumed here
    static bool armed = true;
    if (F.turn_mode) {
        float x = (float)*rx / 32767.0f;
        if (F.turn_mode == 1) {
            if (armed && fabsf(x) > 0.7f) {
                armed = false;
                float old = atomic_load(&g_turn_pending);
                atomic_store(&g_turn_pending, old + (x > 0 ? -F.snap_deg : F.snap_deg) * PI_F / 180.0f);   // stick right = turn right = - heading
            } else if (fabsf(x) < 0.3f) armed = true;
        } else if (fabsf(x) > 0.12f) {
            float old = atomic_load(&g_turn_pending);
            atomic_store(&g_turn_pending, old - x * F.smooth_deg_s * PI_F / 180.0f * dt);
            F.turn_rate = fmaxf(F.turn_rate, fabsf(x) * F.smooth_deg_s * PI_F / 180.0f);
        }
        *rx = 0;
    }
    // the left stick: rotated so that "forward" is the view (or the body): alpha = G - V.
    // On the tightrope "forward" is along the rope (xr_rope_stick). Climbing and hanging the game reads the stick as pushed (up is up): not turned at all.
    const int body = atomic_load(&g_body);
    static bool back;
    if (body == XR_BODY_ROPE_WALK) xr_rope_stick(lx, ly, atomic_load(&g_base_pub) + atomic_load(&g_head_yaw_pub) - atomic_load(&g_his_yaw), &back);
    else back = false;
    if ((*lx || *ly) && body < XR_BODY_ROPE_HANG) {
        { float x0 = (float)*lx / 32767.0f, y0 = (float)*ly / 32767.0f; atomic_store(&g_move_fwd, sqrtf(x0 * x0 + y0 * y0) > 0.35f && y0 > 0 && fabsf(x0) < 2.7f * y0); }   // (within ~70 degrees of straight ahead)
        float G = F.move_ref_ours ? atomic_load(&g_out_heading) : atomic_load(&g_game_heading);
        float V = atomic_load(&g_base_pub) + (F.move_look ? atomic_load(&g_head_yaw_pub) : 0.0f);
        if (body == XR_BODY_ROPE_WALK) V = atomic_load(&g_his_yaw);
        if (atomic_load(&g_on_object)) V = atomic_load(&g_his_yaw);   // (push / pull: forward = push whatever the head does, back = pull)
        float a = wrap(G - V);
        if (fabsf(a) > 1e-4f) {
            float x = (float)*lx, y = (float)*ly, m = sqrtf(x * x + y * y), phi = atan2f(x, y) + a;
            *lx = (int32_t)lroundf(m * sinf(phi)), *ly = (int32_t)lroundf(m * cosf(phi));
        }
    }
    // body follows the view: forward push, lock-on held, an action button pressed (A B X Y L R ZL ZR)
    {
        static uint64_t prev;
        const uint64_t act = (1ull << 0) | (1ull << 1) | (1ull << 2) | (1ull << 3) | (1ull << 6) | (1ull << 7) | (1ull << BTN_ZL) | (1ull << BTN_ZR);
        if (!(*buttons & 1ull)) atomic_store(&g_grab_hold, 0);
        else if (!(prev & 1ull) && g_face_old == 0 && grab_turn()) atomic_store(&g_grab_hold, 1);
        if (F.face_look && ((*buttons & act) & ~prev) && !atomic_load(&g_grab_hold)) atomic_store(&g_face_req, 1);
        atomic_store(&g_lock_held, (*buttons & (1ull << BTN_ZL)) != 0);
        // (the stick as the player pushes it, before the rotation above: mostly forward means "he runs where he looks")
        if (!*lx && !*ly) atomic_store(&g_move_fwd, 0);
        prev = *buttons;
    }
}

// ---------------------------------------------------------------------------------------------------------------- tightrope (xr_rope.h)
int xr_fp_body_state(void) { return atomic_load(&g_body); }   // (any thread: xr_controls.c)
int xr_fp_rope_lean(void) { return atomic_load(&g_rope_lean); }
bool xr_fp_climb_hands(void) { return g_settings.vr_climb_hands; }

// Game thread, after Link's own update (runtime/hle/vr_hits.c, 1.0.0 only). Only while he walks a rope that still holds him (+0x64d8).
void xr_fp_rope_tick(uint64_t pl) {
    static XrRope rope;
    static uint64_t last_ns;
    static int env = -2, said, log_n = -1;
    if (env == -2) { const char *e = getenv("LARECOMP_SSHD_ROPE_ASSIST"); env = e && *e ? atoi(e) : -1; }
    if (log_n < 0) { const char *e = getenv("LARECOMP_SSHD_ROPE_LOG"); log_n = e ? atoi(e) : 0; }
    const int mode = env >= 0 ? env : g_settings.vr_rope_assist;
    const uint32_t action = *(volatile uint32_t *)(uintptr_t)(pl + PL_ACTION);
    volatile int16_t *roll = (volatile int16_t *)(uintptr_t)(pl + 0x140);
    if (log_n > 0 && action >= 0x81 && action <= 0x84 && renderer_present_count() % (uint64_t)log_n == 0)
        LOG("[rope] f%llu action %#x roll %d sway %.2f falling %d anim %#x upper %#x | stick %.2f angle %d world %d his %d | gyro %.2f %.2f acc %.2f | prompt %#x %#x shake %.0f\n", (unsigned long long)renderer_present_count(), action, *roll, (double)rope.sway, rope.falling,
            *(volatile uint16_t *)(uintptr_t)(pl + 0x1a44), *(volatile uint32_t *)(uintptr_t)(pl + 0x6034), (double)*(float *)(uintptr_t)(pl + 0x64e4), *(int16_t *)(uintptr_t)(pl + 0x645c), *(int16_t *)(uintptr_t)(pl + 0x645e), *(int16_t *)(uintptr_t)(pl + 0x13e),
            (double)*(float *)(uintptr_t)(pl + 0x6648), (double)*(float *)(uintptr_t)(pl + 0x664c), (double)*(float *)(uintptr_t)(pl + 0x65f0), *(volatile uint8_t *)(uintptr_t)(pl + 0x63a7), *(volatile uint8_t *)(uintptr_t)(pl + 0x63a8), (double)*(float *)(uintptr_t)(pl + 0x6ad0));
    const bool on = mode && action == XR_ROPE_ACTION && *(volatile uint32_t *)(uintptr_t)(pl + 0x64d8) != 0 && (mode == 2 || atomic_load(&g_active_pub));
    if (!on) { rope.have = false, last_ns = 0; atomic_store(&g_rope_lean, 0); return; }
    const uint64_t now = plat_now_ns();
    const float dt = last_ns && now > last_ns ? (float)(now - last_ns) * 1e-9f : 1.0f / 60.0f;
    last_ns = now;
    float p[2][3] = {{0}}; bool hands = false;
    {   // the grips (xr_fp_hands_pose)
        const uint32_t s = atomic_load(&HD.seq);
        if (!(s & 1) && HD.valid[0] && HD.valid[1] && now - HD.ns < 300000000ull) {
            memcpy(p, HD.p, sizeof p);
            hands = atomic_load(&HD.seq) == s;
        }
    }
    const float input = hands ? xr_rope_hands(p[0], p[1]) : 0.0f;
    xr_rope_sway(&rope, *(float *)(uintptr_t)(pl + 0x64e4) > 0.05f, dt < 0.1f ? dt : 0.1f);
    const int16_t r = xr_rope_step(&rope, input, *roll, dt);
    *roll = r;
    atomic_store(&g_rope_lean, r);
    // the game's own drift: still, unless he is tipping over (then it has to push the same way, so that its count to the fall runs)
    *(volatile float *)(uintptr_t)(pl + 0x6ad4) = (float)rope.falling * 95.0f;
    if (rope.falling) {
        *(volatile int16_t *)(uintptr_t)(pl + 0x6a94) = (int16_t)rope.falling;
        // (meant: half of the game's 80 ticks at the limit are skipped, so that the drop comes about 2.5 s after the hands tilt)
        if (*roll >= XR_ROPE_MAX - 8 || *roll <= 8 - XR_ROPE_MAX) { volatile int16_t *n = (volatile int16_t *)(uintptr_t)(pl + 0x6a9c); if (*n < 40) *n = 40; }
    } else *(volatile int16_t *)(uintptr_t)(pl + 0x6a9c) = 0;   // (its count to the fall)
    *(volatile int16_t *)(uintptr_t)(pl + 0x1a8c) = 0;        // (his upper body's lean after the right controller's pointing: it swayed the eye)
    if (rope.falling && said != rope.falling) LOG("[xr_fp] tightrope: hands tilted far for %.1f s, he tips to the %s\n", (double)XR_ROPE_HARD_S, rope.falling > 0 ? "right" : "left");
    said = rope.falling;
}

float xr_fp_near_units(void) {
    if (!F.inited) env_init();
    fp_live();
    if (F.near_u <= 0 || !xr_view_first_person()) return 0.0f;
    // LARECOMP_SSHD_FP_NEAR_OFF_AT=<present frame>: the game's own near plane from there on (test: a before / after pair in one run)
    static long off_at = -2;
    if (off_at == -2) { const char *e = getenv("LARECOMP_SSHD_FP_NEAR_OFF_AT"); off_at = e ? atol(e) : -1; }
    if (off_at >= 0 && (long)renderer_present_count() >= off_at) return 0.0f;
    float b = atomic_load(&g_blend_pub);
    return b >= 0.5f || atomic_load(&g_aim_pub) ? F.near_u : 0.0f;
}


// ---------------------------------------------------------------------------------------------------------------- hands
#include "xr_eye.h"
static void q_mul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void q_rot(const float q[4], const float v[3], float o[3]) {
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}
static void q_mat(const float q[4], float r[9]) {
    float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0] = 1 - 2 * (y * y + z * z), r[1] = 2 * (x * y - z * w), r[2] = 2 * (x * z + y * w);
    r[3] = 2 * (x * y + z * w), r[4] = 1 - 2 * (x * x + z * z), r[5] = 2 * (y * z - x * w);
    r[6] = 2 * (x * z - y * w), r[7] = 2 * (y * z + x * w), r[8] = 1 - 2 * (x * x + y * y);
}
// The VR menu's settings (skyrecomp.ini vr_*) apply live to what the env var did not fix (an env var still overrides, for tests)
static void fp_live(void) {
    if (!g_envset.move) F.move_look = g_settings.vr_move_look;
    if (!g_envset.turn) F.turn_mode = g_settings.vr_turn;
    if (!g_envset.snap) F.snap_deg = g_settings.vr_snap_deg;
    if (!g_envset.speed) F.smooth_deg_s = g_settings.vr_turn_speed;
    if (!g_envset.eye) F.eye_fwd = g_settings.vr_eye_fwd;
    if (!g_envset.vig) F.vig_max = clampf(g_settings.vr_vignette, 0, 1);
}
static void m3_mul(const float a[9], const float b[9], float o[9]) {
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
}
static float g_hand_k[4] = {-90.0f, 0.0f, 0.0f, 5.5f};
static float g_hand_rot[4] = {0, 0, 0, 5.5f};   // mesh mode, debugging only (LARECOMP_SSHD_FP_HAND_ROT): an extra turn about the controller frame's axes (degrees) and the wrist's distance behind the palm point (cm). No roll by default: each hand's K comes from its own measured axes
static int g_hand_swap = 0;   // debugging only (LARECOMP_SSHD_FP_HAND_SWAP=1): each hand mesh follows the OTHER controller
static int g_hand_mirror = 0;   // debugging only (LARECOMP_SSHD_FP_HAND_MIRROR=1): the old reference -> world mapping (a REFLECTION: it put the left controller's hand on the right of the view, see xr_fp_hand_world)
static int g_hand_grip = 0;   // LARECOMP_SSHD_FP_HAND_FRAME=grip: orient the hand by the grip pose instead of the aim pose
static float g_meshK[2][9]; static bool g_mesh_ok[2]; static int g_hand_legacy = -1;
// Each hand's mesh -> controller rotation K, from that mesh's OWN measured axes (xr_body.c hand_mesh_frame; mesh coordinates, wrist at the origin): fingers f, thumb t, palm normal p (out of the palm).
// The controller frame is OpenXR's: -Z forward along the controller, +Y up (toward the face buttons), +X right. The loose fist around the grip:
//   fingers -> forward (0,0,-1);  thumb -> up (0,1,0);  palm -> inward: +X for the left hand, -X for the right.
// The two meshes are mirror images, so (f, t, p) is a right-handed frame for the left hand (det +1: f x t = p) and a left-handed one for the right (det -1: f x t = -p); the target frames
// (-Z, +Y, +X) and (-Z, +Y, -X) have the same two signs, so K = Target * Frame^-1 is a proper rotation for either hand. A mesh whose measured det does not match the side it was
// given (mirrored data, a bad measurement) would need a reflection to meet all three: K then keeps the fingers and the thumb and is still a rotation, and the log says so.
void xr_fp_set_hand_mesh(int side, const float f[3], const float t[3], const float p[3]) {
    if (side < 0 || side > 1) return;
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]); if (fl < 1e-6f) return;
    float F[3] = {f[0] / fl, f[1] / fl, f[2] / fl}, d = t[0] * F[0] + t[1] * F[1] + t[2] * F[2], T[3] = {t[0] - d * F[0], t[1] - d * F[1], t[2] - d * F[2]};
    float tl = sqrtf(T[0] * T[0] + T[1] * T[1] + T[2] * T[2]); if (tl < 1e-6f) return;
    for (int i = 0; i < 3; i++) T[i] /= tl;
    float N[3] = {F[1] * T[2] - F[2] * T[1], F[2] * T[0] - F[0] * T[2], F[0] * T[1] - F[1] * T[0]};   // f x t
    float det = p ? N[0] * p[0] + N[1] * p[1] + N[2] * p[2] : (side ? -1.0f : 1.0f);   // > 0: a left hand's frame, < 0: a right hand's
    float want = side ? -1.0f : 1.0f;
    bool odd = det * want < 0;
    // rows of K: the controller-frame x, y, z of a mesh vector v. x = inward sign * (palm . v) with palm = want * (f x t) for a consistent mesh, so x = (f x t) . v for both hands
    const float Bt[9] = {F[0], F[1], F[2], T[0], T[1], T[2], N[0], N[1], N[2]};   // rows f, t, f x t
    const float Rt[9] = {0, 0, 1, 0, 1, 0, -1, 0, 0};   // columns (0,0,-1), (0,1,0), (1,0,0): f -> forward (-Z), t -> up (+Y), f x t -> +X
    m3_mul(Rt, Bt, g_meshK[side]);
    g_mesh_ok[side] = true;
    LOG("[xr_fp] hand mesh %d (%s): fingers (%.2f %.2f %.2f) thumb (%.2f %.2f %.2f) palm-normal (%.2f %.2f %.2f), det %+.2f%s\n", side, side ? "right" : "left", (double)F[0], (double)F[1], (double)F[2], (double)T[0], (double)T[1], (double)T[2],
        (double)(p ? p[0] : 0), (double)(p ? p[1] : 0), (double)(p ? p[2] : 0), (double)det, odd ? " (NOT this side's handedness: the palm will face outward)" : "");
}
bool xr_fp_hand_mesh_known(int side) { return side >= 0 && side < 2 && g_mesh_ok[side]; }
static int g_hands_mode = -1;
// The heading (radians, + = left, atan2(x, z)) the rendered view looks along; false when first person is not blended in (test aid: the sword probe puts Link in front of an enemy along it).
bool xr_fp_base_heading(float *h) {   // the view's heading without the head's turn, while first person has the view (xr_aim.c)
    if (!atomic_load(&g_active_pub)) return false;
    *h = atomic_load(&g_base_pub);
    return true;
}
bool xr_fp_view_heading(float *h) {
    if (!atomic_load(&g_active_pub)) return false;
    *h = atomic_load(&g_out_heading);
    return true;
}
bool xr_fp_hands_follow(void) {
    static const char *hands_env;
    if (g_hands_mode < 0) {
        const char *e = hands_env = getenv("LARECOMP_SSHD_FP_HANDS");
        g_hands_mode = !(e && !strcmp(e, "hide"));
        if ((e = getenv("LARECOMP_SSHD_FP_HAND_K"))) sscanf(e, "%f,%f,%f,%f", &g_hand_k[0], &g_hand_k[1], &g_hand_k[2], &g_hand_k[3]);
        g_hand_legacy = (e = getenv("LARECOMP_SSHD_FP_HAND_MODE")) && !strcmp(e, "legacy");
        if ((e = getenv("LARECOMP_SSHD_FP_HAND_ROT"))) sscanf(e, "%f,%f,%f,%f", &g_hand_rot[0], &g_hand_rot[1], &g_hand_rot[2], &g_hand_rot[3]);
        if ((e = getenv("LARECOMP_SSHD_FP_HAND_SWAP"))) g_hand_swap = atoi(e) != 0;
        if ((e = getenv("LARECOMP_SSHD_FP_HAND_MIRROR"))) g_hand_mirror = atoi(e) != 0;
        if ((e = getenv("LARECOMP_SSHD_FP_HAND_FRAME"))) g_hand_grip = !strcmp(e, "grip");
    }
    return hands_env ? g_hands_mode != 0 : g_settings.vr_hands;   // (the menu's Hands row is live; the env var wins)
}

void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]) {
    if (!(m->flags & STREAM_POSE_HEAD_VALID)) return;
    // The head's own yaw is the frame (not the reference yaw of the producer: it can differ from the one the rendered view uses, which showed as a constant yaw error: fingers sideways).
    // The world mapping below then uses the rendered view's heading.
    (void)ref_q;
    { extern void xr_bosskey_pose(const StreamPoseMsg *m); xr_bosskey_pose(m); }
    { extern void coop_arms_note_head(const float q[4]); coop_arms_note_head(m->head.q); }   // (co-op: the partner sees this head turn and tilt)
    float rq[4] = {0, 0, 0, 1};
    {   // the head's own yaw
        const float *q = m->head.q;
        float yaw = atan2f(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[1] * q[1] + q[0] * q[0]));
        rq[1] = sinf(yaw * 0.5f), rq[3] = cosf(yaw * 0.5f);
    }
    float inv[4] = {-rq[0], -rq[1], -rq[2], rq[3]};
    atomic_fetch_add(&HD.seq, 1);
    for (int h = 0; h < 2; h++) {
        HD.valid[h] = (m->flags & (h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID)) != 0;
        if (!HD.valid[h]) continue;
        float d[3] = {m->ctl[h].grip.p[0] - m->head.p[0], m->ctl[h].grip.p[1] - m->head.p[1], m->ctl[h].grip.p[2] - m->head.p[2]};
        q_rot(inv, d, HD.p[h]);
        q_mul(inv, m->ctl[h].grip.q, HD.q[h]);
        q_mul(inv, m->ctl[h].aim.q, HD.qa[h]);
    }
    HD.ns = plat_now_ns();
    atomic_fetch_add(&HD.seq, 1);
}

bool xr_fp_eye_world(float e[3]) {   // the rendered eye's world place, as the hands were last placed from it
    memcpy(e, g_hand_eye.eye, 12);
    return g_hand_eye.ns && plat_now_ns() - g_hand_eye.ns < 500000000ull;
}
static _Atomic uint64_t g_lost_ns[2];   // since when a controller's position has not been tracked (0: it is)
#define HAND_LOST_NS 1500000000ull     // (short losses - a wind-up behind the head - keep the inferred pose)
void xr_fp_hand_tracked(int side, bool tracked) {
    if (side < 0 || side > 1) return;
    if (tracked) atomic_store(&g_lost_ns[side], 0);
    else if (!atomic_load(&g_lost_ns[side])) atomic_store(&g_lost_ns[side], plat_now_ns());
}
static bool hand_sample(int side, XrHandSample *s) {   // the newest pose of the controller that drives this hand mesh
    bool ok;
    for (;;) {   // (seqlock read)
        uint32_t a = atomic_load(&HD.seq);
        if (a & 1) continue;
        int cs = g_hand_swap ? 1 - side : side;   // (which controller drives this hand mesh)
        ok = HD.valid[cs] && plat_now_ns() - HD.ns < 500000000ull;
        memcpy(s->p, HD.p[cs], 12), memcpy(s->q, HD.q[cs], 16), memcpy(s->qa, HD.qa[cs], 16);
        if (atomic_load(&HD.seq) == a) break;
    }
    return ok;
}
static bool hand_world_of(int side, const XrHandSample *s, float W[12]) {
    const float *p = s->p, *q = s->q, *qa = s->qa;
    if (!F.inited || !atomic_load(&g_active_pub)) return false;
    uint64_t lost = atomic_load(&g_lost_ns[g_hand_swap ? 1 - side : side]);
    if (lost && plat_now_ns() - lost > HAND_LOST_NS) return false;
    float b = atomic_load(&g_out_heading), sb = sinf(b), cb = cosf(b);   // (the heading of the rendered view: base + the head's turn)
    // reference frame (x right, y up, z back) -> world. The view looks along (sin b, 0, cos b), so z (back) -> (-sin b, 0, -cos b), y -> up, and x (right) = forward x up = (-cos b, 0, sin b):
    // the same right vector as cam_basis() below. (Not (+cos b, 0, -sin b) for x: that is a REFLECTION, det -1. It drew the left controller's hand on the right of the view and
    // every hand as its mirror image, so that the left controller moved the right hand.) Row-major 3x3 whose COLUMN j is the world image of reference axis j.
    float Mm[9] = {-cb, 0, -sb, 0, 1, 0, sb, 0, -cb};
    if (g_hand_mirror) Mm[0] = cb, Mm[6] = -sb;
    float up = 100.0f;   // units per metre
    float rel[3] = {p[0] * up, p[1] * up, p[2] * up};
    float wo[3] = {Mm[0] * rel[0] + Mm[1] * rel[1] + Mm[2] * rel[2], Mm[3] * rel[0] + Mm[4] * rel[1] + Mm[5] * rel[2], Mm[6] * rel[0] + Mm[7] * rel[1] + Mm[8] * rel[2]};
    // the rendered eye = the camera hook's position + the head's own offset (render side: xr_eye's E, averaged over both eyes so the IPD cancels)
    float eye[3] = {g_cam_pos[0], g_cam_pos[1], g_cam_pos[2]};
    {
        float e0[16], e1[16];
        if (xr_eye_current_eye(0, e0) && xr_eye_current_eye(1, e1)) {
            float f[3] = {g_cam_at[0] - g_cam_pos[0], g_cam_at[1] - g_cam_pos[1], g_cam_at[2] - g_cam_pos[2]};
            float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
            if (fl > 1e-3f) {
                for (int i = 0; i < 3; i++) f[i] /= fl;
                float r[3] = {f[1] * 0 - f[2] * 1, f[2] * 0 - f[0] * 0, f[0] * 1 - f[1] * 0};   // f x (0,1,0)
                float rl = sqrtf(r[0] * r[0] + r[2] * r[2]);
                if (rl > 1e-3f) {
                    r[0] /= rl, r[2] /= rl, r[1] = 0;
                    float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};   // r x f
                    float pv[3] = {0, 0, 0};
                    for (int j = 0; j < 3; j++)
                        for (int i = 0; i < 3; i++) pv[j] -= 0.5f * (e0[i * 4 + j] * e0[i * 4 + 3] + e1[i * 4 + j] * e1[i * 4 + 3]);
                    for (int c = 0; c < 3; c++) eye[c] += r[c] * pv[0] + u[c] * pv[1] - f[c] * pv[2];
                }
            }
        }
    }
    memcpy(g_hand_eye.eye, eye, 12), g_hand_eye.ns = plat_now_ns();
    for (int i = 0; i < 3; i++) g_hand_eye.lean[i] = eye[i] - g_cam_pos[i];
    float pw[3] = {eye[0] + wo[0], eye[1] + wo[1], eye[2] + wo[2]};
    // orientation: reference frame rotation -> world, then the mesh frame K
    float Rr[9], T[9], Rw[9];
    q_mat(q, Rr);
    m3_mul(Mm, Rr, Rw);   // the controller frame's axes in the world: reference-frame coordinates (Rr) then the reference -> world mapping (Mm). (Not Mm Rr Mm^T: that conjugation is how a ROTATION is re-expressed, it left a frame with no relation to the view heading: fingers sideways)
    (void)T;
    const float d2r = 0.01745329252f;
    float ax = g_hand_k[0] * d2r, ay = g_hand_k[1] * d2r, az = g_hand_k[2] * d2r;
    float rx[9] = {1, 0, 0, 0, cosf(ax), -sinf(ax), 0, sinf(ax), cosf(ax)}, ry[9] = {cosf(ay), 0, sinf(ay), 0, 1, 0, -sinf(ay), 0, cosf(ay)}, rz[9] = {cosf(az), -sinf(az), 0, sinf(az), cosf(az), 0, 0, 0, 1};
    const float grip[9] = {0, 0, 1, 0, 1, 0, -1, 0, 0};   // mesh x -> grip -z, y -> y, z -> x
    float t1[9], t2[9], t3[9], K[9], R[9];
    m3_mul(rz, ry, t1), m3_mul(t1, rx, t2), m3_mul(t2, grip, K);
    (void)t3;
    m3_mul(Rw, K, R);
    float back = g_hand_k[3] * 0.01f * up;   // the wrist this far behind the grip's palm point (the grip frame's +z)
    if (!g_hand_legacy && g_mesh_ok[side]) {   // mesh mode (default): the hand from its own measured axes, in the AIM frame
        float Ra[9], Ta[9], Rwa[9], ex[9], ey[9], ez[9], t4[9], t5[9], Rex[9];
        q_mat(g_hand_grip ? q : qa, Ra);
        m3_mul(Mm, Ra, Rwa);   // (the aim frame's axes in the world, as above)
        (void)Ta;
        float bx = g_hand_rot[0] * d2r, by = g_hand_rot[1] * d2r, bz = g_hand_rot[2] * d2r;
        const float e1[9] = {1, 0, 0, 0, cosf(bx), -sinf(bx), 0, sinf(bx), cosf(bx)}, e2[9] = {cosf(by), 0, sinf(by), 0, 1, 0, -sinf(by), 0, cosf(by)}, e3[9] = {cosf(bz), -sinf(bz), 0, sinf(bz), cosf(bz), 0, 0, 0, 1};
        memcpy(ex, e1, sizeof ex), memcpy(ey, e2, sizeof ey), memcpy(ez, e3, sizeof ez);
        m3_mul(ez, ey, t4), m3_mul(t4, ex, Rex), m3_mul(Rwa, Rex, t5), m3_mul(t5, g_meshK[side], R);
        memcpy(Rw, Rwa, sizeof Rw);
        back = g_hand_rot[3] * 0.01f * up;
    }
    for (int i = 0; i < 3; i++) {
        W[i * 4 + 0] = R[i * 3], W[i * 4 + 1] = R[i * 3 + 1], W[i * 4 + 2] = R[i * 3 + 2];
        W[i * 4 + 3] = pw[i] + Rw[i * 3 + 2] * back;
    }
    return true;
}

// A controller's aim ray in the world, for the GAME thread (xr_aim.c): the origin is the grip's place as the hand is drawn (the rendered eye the hands were last placed from + the grip's
// offset from the head), the direction the aim pose's forward (-Z), both through the same reference -> world mapping as xr_fp_hand_world. False: no fresh pose, or first person is not in.
void xr_fp_head_dir(const float v[3], float w[3]) { xr_throw_world(v, atomic_load(&g_out_heading), w); }

bool xr_fp_hand_ray(int side, float o[3], float d[3]) {
    if (!xr_fp_hands_follow() || side < 0 || side > 1) return false;
    float p[3], qa[4];
    bool ok;
    for (;;) {
        uint32_t a = atomic_load(&HD.seq);
        if (a & 1) continue;
        ok = HD.valid[side] && plat_now_ns() - HD.ns < 500000000ull;
        memcpy(p, HD.p[side], 12), memcpy(qa, HD.qa[side], 16);
        if (atomic_load(&HD.seq) == a) break;
    }
    // Also in the game's own aim mode (first person not "active" then): xr_aim.c asks for the ray there, and without it a controller that came back after the grace time never
    // got the aim back: the view stayed the game's aim camera and the item hung in the air without a hand until it was put away (Quest 3: pose back,
    // 32 windows "aim 1", no hand placed).
    if (!ok || !F.inited || !(atomic_load(&g_active_pub) || atomic_load(&g_aim_pub))) return false;
    float b = atomic_load(&g_out_heading), sb = sinf(b), cb = cosf(b);
    const float Mm[9] = {-cb, 0, -sb, 0, 1, 0, sb, 0, -cb};
    float eye[3];
    if (!xr_fp_eye_world(eye)) xr_fp_cam_pos(eye);
    const float fwd[3] = {0, 0, -1};
    float fr[3];
    q_rot(qa, fwd, fr);
    for (int i = 0; i < 3; i++) {
        o[i] = eye[i] + (Mm[i * 3] * p[0] + Mm[i * 3 + 1] * p[1] + Mm[i * 3 + 2] * p[2]) * 100.0f;
        d[i] = Mm[i * 3] * fr[0] + Mm[i * 3 + 1] * fr[1] + Mm[i * 3 + 2] * fr[2];
    }
    return true;
}

// the game camera's view basis (from the hook's final pos / at): rows right, up, back
static bool cam_basis(float Cb[9]) {
    float f[3] = {g_cam_at[0] - g_cam_pos[0], g_cam_at[1] - g_cam_pos[1], g_cam_at[2] - g_cam_pos[2]};
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (fl < 1e-3f) return false;
    for (int i = 0; i < 3; i++) f[i] /= fl;
    float r[3] = {-f[2], 0, f[0]};   // f x (0,1,0)
    float rl = sqrtf(r[0] * r[0] + r[2] * r[2]);
    if (rl < 1e-3f) return false;
    r[0] /= rl, r[2] /= rl;
    float u[3] = {r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]};
    Cb[0] = r[0], Cb[1] = r[1], Cb[2] = r[2], Cb[3] = u[0], Cb[4] = u[1], Cb[5] = u[2], Cb[6] = -f[0], Cb[7] = -f[1], Cb[8] = -f[2];
    return true;
}
bool xr_fp_to_view(const float W[12], float MV[12]) {   // a world 3x4 in the game camera's view space
    float Cb[9];
    if (!cam_basis(Cb)) return false;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) MV[r * 4 + c] = Cb[r * 3] * W[c] + Cb[r * 3 + 1] * W[4 + c] + Cb[r * 3 + 2] * W[8 + c];
        MV[r * 4 + 3] = Cb[r * 3] * (W[3] - g_cam_pos[0]) + Cb[r * 3 + 1] * (W[7] - g_cam_pos[1]) + Cb[r * 3 + 2] * (W[11] - g_cam_pos[2]);
    }
    return true;
}
// a direction in that hand's mesh coordinates -> the controller's AIM frame (x right, y up, z back), as the hand is drawn (mesh mode); false while the mesh frame is not measured
bool xr_fp_hand_local(int side, const float m[3], float a[3]) {
    if (side < 0 || side > 1 || g_hand_legacy || g_hand_grip || !g_mesh_ok[side]) return false;
    const float d2r = 0.01745329252f;
    float bx = g_hand_rot[0] * d2r, by = g_hand_rot[1] * d2r, bz = g_hand_rot[2] * d2r;
    const float e1[9] = {1, 0, 0, 0, cosf(bx), -sinf(bx), 0, sinf(bx), cosf(bx)}, e2[9] = {cosf(by), 0, sinf(by), 0, 1, 0, -sinf(by), 0, cosf(by)}, e3[9] = {cosf(bz), -sinf(bz), 0, sinf(bz), cosf(bz), 0, 0, 0, 1};
    float t[9], Rex[9], R[9];
    m3_mul(e3, e2, t), m3_mul(t, e1, Rex), m3_mul(Rex, g_meshK[side], R);
    for (int i = 0; i < 3; i++) a[i] = R[i * 3] * m[0] + R[i * 3 + 1] * m[1] + R[i * 3 + 2] * m[2];
    return true;
}
bool xr_fp_hand_world(int side, float W[12]) {
    XrHandSample s;
    return xr_fp_hands_follow() && side >= 0 && side <= 1 && hand_sample(side, &s) && hand_world_of(side, &s, W);
}
bool xr_fp_hand_view(int side, float MV[12]) {   // (the draw path's: the pose is read once a present, the camera is the draw's own frame's)
    static XrHandLatch latch[2][2];   // [thread side][hand]
    if (!xr_fp_hands_follow() || side < 0 || side > 1) return false;
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    XrHandLatch *l = &latch[rthr_side()][side];
    XrHandSample fresh, s;
    bool have = l->at != now + 1 && hand_sample(side, &fresh);
    float W[12];
    return xr_hand_latch(l, now, have ? &fresh : NULL, &s) && hand_world_of(side, &s, W) && xr_fp_to_view(W, MV);
}
void xr_fp_head_view(const float t[3], const float lp[3]) {
    float Cb[9];
    if (!cam_basis(Cb)) return;
    float w[3];   // world offset from the camera: Cb^T t
    for (int c = 0; c < 3; c++) w[c] = Cb[c] * t[0] + Cb[3 + c] * t[1] + Cb[6 + c] * t[2];
    float o[3] = {g_cam_pos[0] + w[0] - lp[0], g_cam_pos[1] + w[1] - lp[1], g_cam_pos[2] + w[2] - lp[2]};
    // (only with our camera current, i.e. in first person or easing into / out of it: in third person g_cam_pos is where it was left)
    atomic_fetch_add(&g_face_seen, 1), memcpy(g_face_off, o, sizeof o);
    if (eh_off() ? t[0] * t[0] + t[1] * t[1] + t[2] * t[2] < 120.0f * 120.0f : atomic_load(&g_blend_pub) > 0.0f && xr_eh_sample_ok(o[0], o[1], o[2])) atomic_fetch_add(&g_face_taken, 1), xr_fp_head_pos(o[0], o[1], o[2]);
}

// a world direction in the game camera's view space (for xr_body.c's left / right test)
bool xr_fp_dir_to_view(const float w[3], float v[3]) {
    float Cb[9];
    if (!cam_basis(Cb)) return false;
    for (int r = 0; r < 3; r++) v[r] = Cb[r * 3] * w[0] + Cb[r * 3 + 1] * w[1] + Cb[r * 3 + 2] * w[2];
    return true;
}
