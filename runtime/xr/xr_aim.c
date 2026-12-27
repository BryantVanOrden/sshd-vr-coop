// sshd-quest VR: items are aimed by the right hand (first person), the view stays the player's head.
//
// How the game aims (found in the 1.0.0 main, offsets from main; Wii names from the zeldaret/ss decomp):
//   * Link's aim actions (the action table at 0x1638bd8, 0x28 bytes an entry, the per-frame function first) all call one routine, 0xa8f360. The actions: 0x26, 0x45 (an item
//     raised), 0x46, 0x56, 0x59, 0x5c, 0x5e, 0x5f, 0x68 / 0x69 (dowsing: DOWSE_LOOK is 0x68 in the decomp), 0x9a, 0xae.
//   * Early in his update (0xab8514) the game makes the AIM POINT, link+0x6714 (3 floats): the screen centre of its own camera unprojected at the depth it read back there.
//     0xa8f360 copies it to +0x6720 and turns his upper body to it from the shoulder: the pose angles +0x1a88 (pitch, s16) and +0x1a8a (yaw off his facing, s16; Wii
//     daPlayerModelBase_c field_0x1268 / 0x126A), eased (1/4 a frame, at most 0x71c) and kept inside the game's limits (pitch -0x32c8..0x2710, yaw +-0x2aab).
//     His facing +0x13e is the aim yaw +0x422 (stick / gyro steps add to +0x420 / +0x422).
//   * What is shot reads the pose: a seed takes (-(+0x1a88), facing + (+0x1a8a)) (dAcArrow_c Move state initialize, 0x25344, the Wii's fn_8025E160), an arrow the weapon hand's
//     matrix, a fully charged one the same two angles.
// So the hand aims by giving the game the aim point: before each aim action's function runs, the point where the right controller's ray meets the world (the game's own
// background line check, cBgS::LineCross; 2200 units out when it meets nothing: the game's own cap) is written to +0x6714, and the ray's heading to +0x422. Charge, ammunition,
// range, what a shot hits, his facing and the pose limits stay the game's. Nothing is fed through the gyro or the stick, so nothing lags or drifts.
// A seed or an arrow is also STARTED at the hand: right after its Move state begins, its place is moved to the hand's start point and its velocity turned along the line from
// there to the aim point (speed kept). The start point is the controller's grip, pulled back toward the head when a wall lies between the head and the hand.
// The camera: first person keeps the view while one of these actions runs (xr_firstperson.c asks xr_aim_keeps_view), so there is no hand-over to the game's aim camera.
//
// The game's own crosshair is not drawn while the hand aims (cursor_draw below; LARECOMP_SSHD_VR_AIM_CURSOR=show keeps it).
// LARECOMP_SSHD_VR_AIM=0 turns all of it off (the game's aim camera and pointer, as before). LARECOMP_SSHD_VR_AIM_ACTIONS=<hex,hex,...> the actions it applies to
// (default 45,46,56,59,5c,5e,5f,69: the Bow is 0x45, the Slingshot 0x46, the Clawshots 0x59, the Beetle 0x5f, the Gust Bellows 0x69). LARECOMP_SSHD_VR_AIM_START=0 leaves the shots' start to the game. LARECOMP_SSHD_VR_AIM_LOG=<n> logs every n frames and every shot.
#include "xr_aim.h"
#include "xr_lookstart.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "../nvn/render_thread.h"
#include "xr_firstperson.h"
#include "xr_view.h"
#include "xr_solid.h"

#define PLAYER (MAIN_BASE + 0x1826ad0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define L_YAW 0x13e
#define L_AIM_YAW 0x422
#define L_ACTION 0x468
#define L_LOCK_A 0x53f8
#define L_LOCK_B 0x6a18
#define L_AIM_POINT 0x6714
#define L_POSE_PITCH 0x1a88
#define L_POSE_YAW 0x1a8a
#define ARROW_MOVE_INIT (MAIN_BASE + 0x25344ull)
#define ARROW_VTABLE (MAIN_BASE + 0x155fb60ull)
#define A_POS 0x144
#define A_ROT 0x13c
#define A_ANGLE 0x1d4
#define A_VEL 0x1e8
#define A_TYPE 0x8b4
#define A_START 0x8fc
#define AIM_FAR 2200.0f
#define PI_F 3.14159265358979f

extern uint64_t renderer_present_count(void);
void xr_fp_cam_pos(float pos[3]);

static const struct { uint32_t fn, action; } ACT[] = {
    {0xa23110, 0x26}, {0xa29fb8, 0x45}, {0xa2a238, 0x46}, {0xa2ddc4, 0x56}, {0xa2e374, 0x59}, {0xa2fec0, 0x5c},
    {0xa3029c, 0x5e}, {0xa30614, 0x5f}, {0xa32d10, 0x68}, {0xa32de0, 0x69}, {0xa44fb4, 0x9a}, {0xa49560, 0xae}};
#define NACT ((int)(sizeof ACT / sizeof ACT[0]))
static bool g_act_on[NACT];
static int g_on = -1, g_start_on = 1, g_log;
static int g_look_view = 1;   // LARECOMP_SSHD_FP_LOOK_VIEW=0: dowsing / looking start at the game camera's heading, the game's way
static bool g_hooked;

// what the last aim frame did (game thread); g_aim_sh carries it to the draw path (the reticle) by the render thread's rule
static struct {
    uint64_t frame;            // the present count it was made in (0: never)
    uint32_t action;
    float o[3], d[3];          // the hand's ray
    float start[3];            // where a shot starts
    float point[3];            // the aim point given to the game
    bool hit;                  // the ray met the world or an actor there (else: the far cap)
    bool actor;
} g_aim;
static struct XrAimShared { uint64_t frame; float start[3], point[3], d[3]; bool hit; } g_aim_sh[2];
RTHR_SHARE_CTOR(g_aim_sh, false)
#define AS (g_aim_sh[rthr_side()])

static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static int16_t rd16s(uint64_t a) { return *(volatile int16_t *)(uintptr_t)a; }
static void wr16(uint64_t a, int16_t v) { *(volatile int16_t *)(uintptr_t)a = v; }
static void wrf3(uint64_t a, const float v[3]) { memcpy((void *)(uintptr_t)a, v, 12); }
static void rdf3(uint64_t a, float v[3]) { memcpy(v, (const void *)(uintptr_t)a, 12); }
static int16_t ang16(float rad) { return (int16_t)lroundf(rad / PI_F * 32768.0f); }

static void cfg(void) {
    const char *e = getenv("LARECOMP_SSHD_VR_AIM");
    g_on = !(e && atoi(e) == 0);
    if ((e = getenv("LARECOMP_SSHD_VR_AIM_START"))) g_start_on = atoi(e) != 0;
    if ((e = getenv("LARECOMP_SSHD_VR_AIM_LOG"))) g_log = atoi(e);
    if ((e = getenv("LARECOMP_SSHD_FP_LOOK_VIEW"))) g_look_view = atoi(e) != 0;
    const char *list = getenv("LARECOMP_SSHD_VR_AIM_ACTIONS");
    if (!list) list = "45,46,56,59,5c,5e,5f,69";   // (0x45 the Bow, 0x46 Slingshot, 0x59 the Clawshots, 0x5f Beetle, 0x69 Gust Bellows)
    for (const char *p = list; p && *p;) {
        uint32_t a = (uint32_t)strtoul(p, NULL, 16);
        for (int i = 0; i < NACT; i++) if (ACT[i].action == a) g_act_on[i] = true;
        p = strchr(p, ',');
        if (p) p++;
    }
}

static int act_index(uint32_t action) { for (int i = 0; i < NACT; i++) if (ACT[i].action == action) return i; return -1; }

// xr_firstperson.c (the camera hook, game thread): first person keeps the view in this action
bool xr_aim_keeps_view(uint32_t action) {
    if (g_on < 0) cfg();
    if (!g_on || !g_hooked) return false;
    int i = act_index(action);
    // Only while the hand really aims: a controller pose within the last 3 presents; and, in the SAME action, for a grace time after the pose was lost (180 presents, about 3 s;
    // LARECOMP_SSHD_VR_AIM_GRACE=<presents>, 0 = none). Without it a controller that drops out for a moment in the middle of aiming handed the view to the game's aim camera
    // at once: a snap of the view, and the arms rule goes off in the game's aim mode, so the item hung in the air at the game's place with no hand (seen on PC:
    // the fake controllers ended while the Bow was out). In the grace time the view stays the head's, the hand and its item are not drawn (no pose), a shot goes the game's way.
    static int grace = -1;
    if (grace < 0) { const char *e = getenv("LARECOMP_SSHD_VR_AIM_GRACE"); grace = e ? atoi(e) : 180; if (grace < 0) grace = 0; }
    // The grace ends with the action: put away, hit, anything else in between (this is asked every frame with his action), and a new aim action without a pose starts the game's way.
    static uint32_t last_action; static bool broken;
    if (action != last_action) last_action = action, broken = true;
    if (i < 0 || !g_act_on[i] || !g_aim.frame) return false;
    uint64_t now = renderer_present_count();
    if (now <= g_aim.frame + 3 && g_aim.action == action) { broken = false; return true; }
    if (now <= g_aim.frame + 3) return true;
    return !broken && g_aim.action == action && now <= g_aim.frame + 3 + (uint64_t)grace;
}

// The hand's ray this frame: start point and aim point. False: no controller pose.
static bool aim_make(Cpu *c, uint64_t pl, uint32_t action) {
    float o[3], d[3];
    if (!xr_fp_hand_ray(1, o, d)) return false;
    float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(dl > 1e-4f)) return false;
    for (int i = 0; i < 3; i++) d[i] /= dl;
    // the start point: the hand, a little ahead of it; not through a wall (the line from his head to the hand)
    float eye[3], start[3], hit[3];
    if (!xr_fp_eye_world(eye)) xr_fp_cam_pos(eye);
    for (int i = 0; i < 3; i++) start[i] = o[i] + d[i] * 8.0f;
    if (xr_fp_line(c, eye, start, hit)) {
        float v[3] = {hit[0] - eye[0], hit[1] - eye[1], hit[2] - eye[2]}, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), k = l > 12.0f ? (l - 12.0f) / l : 0.0f;
        for (int i = 0; i < 3; i++) start[i] = eye[i] + v[i] * k;
    }
    // the aim point: where the ray from the start meets the world, by the game's own line check
    float far[3] = {start[0] + d[0] * AIM_FAR, start[1] + d[1] * AIM_FAR, start[2] + d[2] * AIM_FAR}, point[3];
    bool met = xr_fp_line(c, start, far, point);
    if (!met) memcpy(point, far, sizeof far);
    // an actor before that (enemy, statue, pot): the ring belongs on it, or it sits beside the place the shot hits (hand and eye are apart)
    float len = sqrtf((point[0] - start[0]) * (point[0] - start[0]) + (point[1] - start[1]) * (point[1] - start[1]) + (point[2] - start[2]) * (point[2] - start[2]));
    float actor = xr_solid_ray(start, d, len, action);
    bool on_actor = actor < len - 0.5f;
    if (on_actor) { for (int i = 0; i < 3; i++) point[i] = start[i] + d[i] * actor; met = true; }
    memcpy(g_aim.o, o, 12), memcpy(g_aim.d, d, 12), memcpy(g_aim.start, start, 12), memcpy(g_aim.point, point, 12);
    g_aim.actor = on_actor, g_aim.hit = met, g_aim.action = action, g_aim.frame = renderer_present_count();
    if (!g_aim.frame) g_aim.frame = 1;
    (void)pl;
    return true;
}

// The last shot, followed to where it stops (the log's proof: the hit point against the hand's ray, in degrees)
static struct { uint64_t a; float start[3], dir[3], pos[3], far; int still, n; } g_track;
static void track_tick(void) {
    uint64_t a = g_track.a;
    if (!a) return;
    if (!gp(a) || rd64(a) != ARROW_VTABLE) {   // (the actor went away: it stuck in something that died or broke)
        LOG("[xr_aim] shot %d gone, last seen at %.0f %.0f %.0f, %.0f units from its start\n", g_track.n, (double)g_track.pos[0], (double)g_track.pos[1], (double)g_track.pos[2], (double)g_track.far);
        g_track.a = 0; return; }
    float p[3];
    rdf3(a + A_POS, p);
    float dx = p[0] - g_track.pos[0], dy = p[1] - g_track.pos[1], dz = p[2] - g_track.pos[2], step = sqrtf(dx * dx + dy * dy + dz * dz);
    float v[3] = {p[0] - g_track.start[0], p[1] - g_track.start[1], p[2] - g_track.start[2]}, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > g_track.far) g_track.far = l;
    memcpy(g_track.pos, p, 12);
    if (step > 0.5f && l + 1.0f >= g_track.far) { g_track.still = 0; return; }
    if (++g_track.still < 3 && l + 1.0f >= g_track.far) return;
    float dot = l > 1e-3f ? (v[0] * g_track.dir[0] + v[1] * g_track.dir[1] + v[2] * g_track.dir[2]) / l : 1.0f;
    LOG("[xr_aim] shot %d stopped at %.0f %.0f %.0f, %.0f units from its start: %.2f degrees off the hand's ray\n", g_track.n, (double)p[0], (double)p[1], (double)p[2], (double)l, (double)(acosf(dot > 1 ? 1 : dot < -1 ? -1 : dot) * 57.2958f));
    g_track.a = 0;
}

static void aim_action(Cpu *c, int idx) {
    uint64_t pl = c->x[0];
    bool link = gp(pl) && pl == rd64(PLAYER) && rd64(pl) == PLAYER_VTABLE;
    bool on = g_on > 0 && g_act_on[idx] && link && xr_view_first_person() && !xr_fp_beetle_view();   // (the Beetle in flight is steered by the game's own controls)
    if (on) on = aim_make(c, pl, ACT[idx].action);
    if (on) {
        wrf3(pl + L_AIM_POINT, g_aim.point);
        if (!rd64(pl + L_LOCK_A) && !rd64(pl + L_LOCK_B))   // (no lock-on target: with one the game turns him to it itself)
            wr16(pl + L_AIM_YAW, ang16(atan2f(g_aim.d[0], g_aim.d[2])));
    }
    if (g_look_view && link && xr_look_action(ACT[idx].action)) {   // (dowsing, looking: from where he looks, xr_lookstart.h)
        static XrLookStart ls[2];
        float view;
        const bool may = !on && xr_view_first_person() && !rd64(pl + L_LOCK_A) && !rd64(pl + L_LOCK_B) && xr_fp_base_heading(&view);
        if (xr_look_start(&ls[ACT[idx].action == 0x68], renderer_present_count(), may)) {
            static int said;
            if (said < 24 && rd16s(pl + L_AIM_YAW) != xr_look_yaw16(view))
                said++, LOG("[xr_aim] f%llu action %#x starts where the view is: heading %.1f (the game had %.1f)\n", (unsigned long long)renderer_present_count(), ACT[idx].action, (double)(view * 57.2958f), (double)(rd16s(pl + L_AIM_YAW) * 180.0f / 32768.0f));
            wr16(pl + L_AIM_YAW, xr_look_yaw16(view)), wr16(pl + L_YAW, xr_look_yaw16(view));
        }
    }
    {   static uint32_t seen;   // (which actions really run: once each)
        if (link && !(seen & (1u << idx))) { seen |= 1u << idx; LOG("[xr_aim] aim action %#x runs (hand aim %s for it)\n", ACT[idx].action, g_on > 0 && g_act_on[idx] ? (on ? "on" : "on, no hand pose yet") : "off"); }
    }
    dispatch_lookup(MAIN_BASE + ACT[idx].fn)(c);
    if (link) track_tick();
    if (on && g_log && renderer_present_count() % (uint64_t)g_log == 0) {
        float hyaw = atan2f(g_aim.d[0], g_aim.d[2]) * 57.2958f, hpitch = asinf(g_aim.d[1]) * 57.2958f;
        LOG("[xr_aim] f%llu action %#x hand ray yaw %.1f pitch %.1f from %.0f %.0f %.0f | aim point %.0f %.0f %.0f (%s, %.0f units) | his facing %.1f, pose yaw %.1f pitch %.1f\n",
            (unsigned long long)renderer_present_count(), ACT[idx].action, (double)hyaw, (double)hpitch, (double)g_aim.start[0], (double)g_aim.start[1], (double)g_aim.start[2],
            (double)g_aim.point[0], (double)g_aim.point[1], (double)g_aim.point[2], g_aim.actor ? "an actor" : g_aim.hit ? "the world" : "nothing: the far cap",
            (double)sqrtf((g_aim.point[0] - g_aim.start[0]) * (g_aim.point[0] - g_aim.start[0]) + (g_aim.point[1] - g_aim.start[1]) * (g_aim.point[1] - g_aim.start[1]) + (g_aim.point[2] - g_aim.start[2]) * (g_aim.point[2] - g_aim.start[2])),
            (double)(rd16s(pl + L_YAW) * 180.0f / 32768.0f), (double)(rd16s(pl + L_POSE_YAW) * 180.0f / 32768.0f), (double)(rd16s(pl + L_POSE_PITCH) * 180.0f / 32768.0f));
    }
}
#define AH(n) static void aim_hook_##n(Cpu *c) { aim_action(c, n); }
AH(0) AH(1) AH(2) AH(3) AH(4) AH(5) AH(6) AH(7) AH(8) AH(9) AH(10) AH(11)
static const HostFn AIM_HOOK[NACT] = {aim_hook_0, aim_hook_1, aim_hook_2, aim_hook_3, aim_hook_4, aim_hook_5, aim_hook_6, aim_hook_7, aim_hook_8, aim_hook_9, aim_hook_10, aim_hook_11};

// A seed or an arrow starts to fly (dAcArrow_c Move state initialize): from the hand, along the hand's line to the aim point.
static struct { uint64_t frame; float start[3], dir[3], speed; int n; } g_shot;
// ---- LARECOMP_SSHD_CARRY_PROBE=1 (research, PC only, game thread): which field of Link points at the thing he carries (action 0x43), and what the game does with it when
// the action ends (throw, roll, put down). While he carries: every pointer in Link's first 0x7000 bytes that leads to an actor (a vtable in the game's module) within 150
// units of him is logged once; then the nearest one is followed for 150 frames after the action ends: his action, the actor's place and speed, and whether the field
// still points at it. Reads other memory only where the system says it is readable.
#ifdef _WIN32
#include <windows.h>
#undef near
#undef far
static bool probe_ok(uint64_t a, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (a < GUEST_LO || a + n >= GUEST_HI || (a & 3)) return false;
    if (!VirtualQuery((const void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    return (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize >= a + n;
}
#else
static bool probe_ok(uint64_t a, size_t n) { return a >= GUEST_LO && a + n < GUEST_HI && !(a & 7); }   // (no page query here: only for the pointer the game itself holds)
#endif
static float swing_cross2(int *mode, int *sub);
// LARECOMP_SSHD_CLAW_LOG=1 (research): where the claw flies. The claw object is *(Link+0x370) (vtable main+0x163AB28), its place +0x520 (held: at the
// game's right hand). While it is away from the hand: every 4th present its place, its angle off the hand's ray and its distance from that line.
static void claw_log(uint64_t pl, uint32_t action) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_CLAW_LOG"); on = e && atoi(e) != 0; }
    static uint64_t said;
    static float start[3], point[3];   // (the aim of the last frame in which the claw was held: the shot's own)
    if (!on || !g_aim.frame) return;   // (also while he hangs from it: another action)
    uint64_t o = rd64(pl + 0x370), now = renderer_present_count();
    if (!gp(o) || rd64(o) != MAIN_BASE + 0x163AB28ull) return;
    float c[3], v[3], u[3], l = 0, m = 0, dot = 0;
    rdf3(o + 0x520, c);
    for (int i = 0; i < 3; i++) v[i] = c[i] - g_aim.start[i], l += v[i] * v[i];
    if (l < 110.0f * 110.0f) { memcpy(start, g_aim.start, 12), memcpy(point, g_aim.point, 12); return; }
    if (now < said + 4) return;
    said = now, l = 0;
    for (int i = 0; i < 3; i++) v[i] = c[i] - start[i], u[i] = point[i] - start[i], l += v[i] * v[i], m += u[i] * u[i], dot += v[i] * u[i];
    float along = dot / (sqrtf(m) + 1e-6f), off = sqrtf(fmaxf(l - along * along, 0.0f)), ang = atan2f(off, along) * 57.2958f;
    LOG("[claw] f%llu at %.0f %.0f %.0f, %.0f units out: %.1f deg off the ray, %.0f units beside it (ring at %.0f %.0f %.0f), action %#x\n", (unsigned long long)now,
        (double)c[0], (double)c[1], (double)c[2], (double)sqrtf(l), (double)ang, (double)off, (double)point[0], (double)point[1], (double)point[2], action);
}
void xr_carry_probe(uint64_t pl, uint32_t action) {
    claw_log(pl, action);
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_CARRY_PROBE"); on = e && atoi(e) != 0; }
    if (!on) return;
    static uint32_t last = 0xffffffffu; static uint64_t frames, carry_frames, act_ptr, act_off; static int after, scans;
    frames++;
    if (frames == 1) { uint64_t vt = rd64(pl); if (vt >= MAIN_BASE && vt < MAIN_BASE + 0x3000000ull) LOG("[carry] his vtable main+%#llx: +0x140 -> main+%#llx, +0x148 -> main+%#llx (the two tests that start the throw, main+0xa5b1a4)\n", (unsigned long long)(vt - MAIN_BASE), (unsigned long long)(rd64(vt + 0x140) - MAIN_BASE), (unsigned long long)(rd64(vt + 0x148) - MAIN_BASE)); }
    if (action != last) { float val; memcpy(&val, (const void *)(uintptr_t)(pl + 0x6534), 4); LOG("[carry] game frame %llu: action %#x -> %#x (Link+0x6534 = %.3f)\n", (unsigned long long)frames, last, action, (double)val); if (last == 0x43u && act_ptr) after = 150; last = action; }
    float lp[3]; rdf3(pl + 0x144, lp);
    if (action == 0x43u) {
        carry_frames++;
        {   // every frame: the value the game's throw tests read (Link+0x6534: over 0.7 throw, under 0.3 the low one), against the hand's tilt
            float o[3], d[3], val; memcpy(&val, (const void *)(uintptr_t)(pl + 0x6534), 4);
            bool ok = xr_fp_hand_ray(1, o, d);
            { int m, k; float c2 = swing_cross2(&m, &k); LOG("[carry] frame %llu: Link+0x6534 = %.3f, the hand points %.2f %.2f %.2f (%s), swing vector squared %.3g (mode %d / %d)\n", (unsigned long long)frames, (double)val, (double)d[0], (double)d[1], (double)d[2], ok ? "tracked" : "no hand", (double)c2, m, k); }
        }
#ifndef _WIN32
        if (carry_frames == 20) { uint64_t v = rd64(pl + 0x1b90); if (probe_ok(v, 0x200) && v != pl) { act_ptr = v, act_off = 0x1b90; LOG("[carry] following actor %llx (Link+0x1b90, the field measured on the PC)\n", (unsigned long long)v); } }
        if (0)
#endif
        if (scans < 3 && (carry_frames == 20 || carry_frames == 120 || carry_frames == 300)) {
            scans++;
            float best = 1e9f;
            for (uint64_t off = 0; off < 0x7000; off += 8) {
                uint64_t v = rd64(pl + off);
                if (v == pl || (v & 7) || !probe_ok(v, 0x200)) continue;
                uint64_t vt = rd64(v);
                if (vt < MAIN_BASE || vt >= MAIN_BASE + 0x2000000ull) continue;
                float ap[3]; rdf3(v + 0x144, ap);
                float dx = ap[0] - lp[0], dy = ap[1] - lp[1], dz = ap[2] - lp[2], dd = sqrtf(dx * dx + dy * dy + dz * dz);
                if (!(dd < 150.0f)) continue;
                LOG("[carry] scan %d: Link+%#llx -> actor %llx (vtable main+%#llx), at %.0f %.0f %.0f, %.0f units from him (%.0f above)\n", scans, (unsigned long long)off, (unsigned long long)v, (unsigned long long)(vt - MAIN_BASE), (double)ap[0], (double)ap[1], (double)ap[2], (double)dd, (double)dy);
                if (dy > 60.0f && dd < best) best = dd, act_ptr = v, act_off = off;   // (over his head: the carried thing)
            }
            if (act_ptr) LOG("[carry] following actor %llx (Link+%#llx)\n", (unsigned long long)act_ptr, (unsigned long long)act_off);
        }
    } else carry_frames = 0;
    if (act_ptr && (after > 0 || (action == 0x43u && carry_frames % 60 == 0)) && probe_ok(act_ptr, 0x200)) {
        float ap[3], av[3]; rdf3(act_ptr + 0x144, ap), rdf3(act_ptr + 0x1e8, av);
        LOG("[carry] frame %llu action %#x: actor at %.0f %.0f %.0f (from him %.0f %.0f %.0f), speed %.1f %.1f %.1f (forward %.1f, heading %.1f), Link+%#llx %s, his facing %.1f\n", (unsigned long long)frames, action, (double)ap[0], (double)ap[1], (double)ap[2],
            (double)(ap[0] - lp[0]), (double)(ap[1] - lp[1]), (double)(ap[2] - lp[2]), (double)av[0], (double)av[1], (double)av[2], (double)*(volatile float *)(uintptr_t)(act_ptr + 0x1dc), (double)((float)*(volatile int16_t *)(uintptr_t)(act_ptr + 0x1d6) * 180.0f / 32768.0f), (unsigned long long)act_off, rd64(pl + act_off) == act_ptr ? "still points at it" : "no longer points at it",
            (double)((float)(int16_t)*(volatile uint16_t *)(uintptr_t)(pl + 0x13e) * 180.0f / 32768.0f));
        if (after > 0) after--;
    }
}
// ---- The THROW of what he carried (a bomb; pots and rocks go the same way). Game thread, once a game frame (xr_firstperson.c). Measured on the Quest 3:
// carrying is action 0x43 with the carried actor at Link+0x1b90; an overhand swing of the right hand starts action 0x41, in which the game moves the actor with his
// hands for 10 frames (the field still points at it) and then lets go: the field is cleared, the actor's vertical speed (+0x1e8 y) is 46 and it moves 15 units a
// frame along his facing (its forward speed, turned by its own angle). Putting down is 0x42 / 0x44.
//   * xr_carry_held(): he still holds it (0x43, or 0x41 before the release): the draw side keeps it at the hand through the wind-up.
//   * On by default (LARECOMP_SSHD_VR_THROW=0 = the game's own start; measured on Quest 3: starts 27 units from the hand, flies along the written heading within
//     1 degree, 670 units and more with free ground): in the release frame the actor's place is set to the right hand's place in the world (unless the line
//     from his chest to the hand meets a wall: then the game's start stays) and its heading by xr_throw_yaw (the hand's movement, else its pointing, else his facing); speed and climb stay the game's.
static _Atomic int g_carry_held;
bool xr_carry_held(void) { return atomic_load_explicit(&g_carry_held, memory_order_relaxed) != 0; }
#include "xr_throw.h"   // (xr_throw_yaw: the direction of a throw, pure, with its unit test)
// On by default (LARECOMP_SSHD_VR_THROW_FEED=0 = only the swing throws): a push or a sideways toss of the carrying hand throws too. The game (motion controls) throws only on ITS swing bits (Link+0x6395, low four:
// f_7100a6fe84), which its own gesture recognition makes from the right Joy-Con's motion: so nothing of the game is written; when our side sees a throwing movement (xr_throw.h)
// while action 0x43 runs, xr_controls.c gives the game the overhand gesture that does throw in place of the hand's motion, until he no longer just carries.
static _Atomic int g_carrying, g_throw_new, g_throw_seen;
bool xr_throw_carrying(void) { return atomic_load_explicit(&g_carrying, memory_order_relaxed) != 0; }
bool xr_throw_take(void) { return xr_throw_carrying() && atomic_exchange_explicit(&g_throw_new, 0, memory_order_relaxed) != 0; }
// What the game's "a swing is seen" test reads on its usual path (f_7100a6fe84, main+0xa6be84): two 3-vectors of the right Joy-Con's motion block, crossed; a swing when
// the square of the cross is over 1.19e-7. swing_cross2: that square now (and the two mode values the test branches on); swing_put: a small cross written there.
#define SWING_BASE (MAIN_BASE + 0x192fd70ull)
static float swing_cross2(int *mode, int *sub) {
    int idx = (int)rd32(SWING_BASE + 0x23ac);
    if (mode) *mode = *(volatile uint8_t *)(uintptr_t)(MAIN_BASE + 0x193235cull);
    if (sub) *sub = (int)rd32(MAIN_BASE + 0x1932358ull);
    if (idx < 0 || idx > 15) return -1;
    float A[3], B[3]; rdf3(SWING_BASE + (uint64_t)idx * 0x24 + 0x22ec, A), rdf3(SWING_BASE + (uint64_t)idx * 0x24 + 0x2310, B);
    float cx = A[1] * B[2] - A[2] * B[1], cy = A[2] * B[0] - A[0] * B[2], cz = A[0] * B[1] - A[1] * B[0];
    return cx * cx + cy * cy + cz * cz;
}
static _Atomic int g_throw_vel[3];   // mm/s, head-yaw frame: the movement's peak (xr_throw.h)
// (track_only: the overhand gesture is already being given to the game; the samples of the real hand still count for the movement's peak)
void xr_throw_hand(const float vel[3], float below, const float head_vel[3], uint64_t ns, bool track_only) {
    static XrThrowPeak peak;   // (the input thread's only)
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_VR_THROW_FEED"); on = !e || atoi(e) != 0; }
    if (!on) return;
    xr_throw_peak_add(&peak, head_vel, ns);
    bool hit = !track_only && xr_throw_carrying() && xr_throw_feed(vel, below);
    if (hit) xr_throw_peak_hit(&peak, ns);
    if (ns < peak.until) for (int i = 0; i < 3; i++) atomic_store_explicit(&g_throw_vel[i], (int)(peak.best[i] * 1000.0f), memory_order_relaxed);
    if (hit) atomic_store_explicit(&g_throw_new, 1, memory_order_relaxed), atomic_store_explicit(&g_throw_seen, 1, memory_order_release);
}
void xr_carry_tick(void *cpu, uint64_t pl, uint32_t action) {
    static int on = -1; static float test_yaw;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_VR_THROW"); on = !e || atoi(e) != 0; e = getenv("LARECOMP_SSHD_VR_THROW_TEST_YAW"); test_yaw = e ? (float)atof(e) : 0; }   // (test aid: degrees added to the hand's direction)
    static uint64_t A; static struct { float o[3], d[3]; bool ok; } H[16]; static unsigned hn; static int after; static uint64_t afterA;
    uint64_t f = rd64(pl + 0x1b90);
    if (action == 0x43u) A = f >= GUEST_LO && f < GUEST_HI && !(f & 7) && f != pl ? f : 0;
    else if (action != 0x41u) A = 0;
    bool held = A && f == A;
    atomic_store_explicit(&g_carry_held, held, memory_order_relaxed);
    atomic_store_explicit(&g_carrying, action == 0x43u && held, memory_order_relaxed);
    if (action != 0x43u) atomic_store_explicit(&g_throw_new, 0, memory_order_relaxed);
    static int push_age = 1000;   // game frames since a throwing movement was recognised: by the release the hand has stopped, so the movement's peak counts
    if (push_age < 1000) push_age++;
    float o[3] = {0}, d[3] = {0}; bool hok = false;
    if (on && (A || after > 0)) {
        hok = xr_fp_hand_ray(1, o, d);
        float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (hok && dl > 1e-4f) for (int i = 0; i < 3; i++) d[i] /= dl; else hok = false;
        memcpy(H[hn % 16].o, o, 12), memcpy(H[hn % 16].d, d, 12), H[hn % 16].ok = hok, hn++;
        if (after > 0) {   // the frames after the release, for the log
            float ap[3]; rdf3(afterA + A_POS, ap);
            LOG("[xr_aim] throw +%d: hand %.0f %.0f %.0f points %.2f %.2f %.2f | actor %.0f %.0f %.0f heading %.1f\n", 11 - after, (double)o[0], (double)o[1], (double)o[2], (double)d[0], (double)d[1], (double)d[2],
                (double)ap[0], (double)ap[1], (double)ap[2], (double)((float)*(volatile int16_t *)(uintptr_t)(afterA + A_ANGLE + 2) * 180.0f / 32768.0f));
            after--;
        }
        if (atomic_exchange_explicit(&g_throw_seen, 0, memory_order_acquire)) push_age = 0;
    }
    if (!A || held || action != 0x41u) return;
    uint64_t a = A; A = 0;   // the release frame, once
    if (!on || !hok) return;   // (no controller: the game's throw)
    for (int k = 10; k >= 1; k--) { unsigned i = (hn - 1 - (unsigned)k) % 16; if (hn > (unsigned)k && H[i].ok) LOG("[xr_aim] throw -%d: hand %.0f %.0f %.0f points %.2f %.2f %.2f\n", k, (double)H[i].o[0], (double)H[i].o[1], (double)H[i].o[2], (double)H[i].d[0], (double)H[i].d[1], (double)H[i].d[2]); }
    float vel[3] = {0};
    {   unsigned i = (hn - 1 - 4) % 16; if (hn > 4 && H[i].ok) for (int k = 0; k < 3; k++) vel[k] = (o[k] - H[i].o[k]) / 4.0f * 60.0f; }   // (units a second over the last 4 game frames)
    int moved = push_age < 90;
    if (moved) {   // (a push or toss: by now the hand is still or coming back)
        float hv[3], w[3];
        for (int k = 0; k < 3; k++) hv[k] = (float)atomic_load_explicit(&g_throw_vel[k], memory_order_relaxed) / 1000.0f;
        xr_fp_head_dir(hv, w);
        for (int k = 0; k < 3; k++) vel[k] = w[k] * 100.0f;   // (metres a second -> the game's units a second, 1 cm each)
    }
    float lp[3], ap[3], hit[3], facing = (float)(int16_t)*(volatile uint16_t *)(uintptr_t)(pl + 0x13e) * 180.0f / 32768.0f;
    rdf3(pl + 0x144, lp), rdf3(a + A_POS, ap);
    const float chest[3] = {lp[0], lp[1] + 110.0f, lp[2]};
    bool wall = xr_fp_line(cpu, chest, o, hit);
    if (!wall) memcpy((void *)(uintptr_t)(a + A_POS), o, 12);
    int used; float yaw = xr_throw_yaw(vel, d, facing, moved, &used);
    if (used && test_yaw != 0) yaw += test_yaw;
    int16_t y16 = (int16_t)lrintf(yaw * 32768.0f / 180.0f);
    *(volatile int16_t *)(uintptr_t)(a + A_ANGLE + 2) = y16, *(volatile int16_t *)(uintptr_t)(a + A_ROT + 2) = y16;
    after = 10, afterA = a;
    LOG("[xr_aim] throw: actor %llx let go: start %s (game's %.0f %.0f %.0f, hand %.0f %.0f %.0f), hand points %.2f %.2f %.2f, moves %.0f %.0f %.0f units/s, his facing %.1f -> heading %.1f (%s)\n", (unsigned long long)a,
        wall ? "left at the game's place (a wall between his chest and the hand)" : "at the hand", (double)ap[0], (double)ap[1], (double)ap[2], (double)o[0], (double)o[1], (double)o[2], (double)d[0], (double)d[1], (double)d[2],
        (double)vel[0], (double)vel[1], (double)vel[2], (double)facing, (double)yaw, used == 1 ? (moved ? "the push or toss" : "the hand's movement") : used == 2 ? "where the hand points" : "his facing: the hand was too far off or still");
}

static void arrow_move_init(Cpu *c) {
    uint64_t a = c->x[0];
    dispatch_lookup(ARROW_MOVE_INIT)(c);
    if (g_on <= 0 || !g_start_on || !gp(a) || rd64(a) != ARROW_VTABLE) return;
    uint64_t now = renderer_present_count();
    if (!g_aim.frame || now > g_aim.frame + 3) return;                 // (not aimed by the hand just now: the game's shot)
    if (*(volatile uint8_t *)(uintptr_t)(a + A_TYPE) == 0x11) return;   // (a scatter shot's extra seeds: the game spreads them itself)
    float v[3], d[3], pos0[3];
    rdf3(a + A_VEL, v), rdf3(a + A_POS, pos0);
    float speed = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(speed > 1.0f)) return;
    for (int i = 0; i < 3; i++) d[i] = g_aim.point[i] - g_aim.start[i];
    float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(dl > 1.0f)) memcpy(d, g_aim.d, 12), dl = 1.0f;
    for (int i = 0; i < 3; i++) d[i] /= dl;
    float nv[3] = {d[0] * speed, d[1] * speed, d[2] * speed};
    // the actor's angles (s16): y = the heading atan2(x, z); x = the pitch, positive DOWN (the game's own pair is read first: its sign is kept whatever the convention)
    float h = sqrtf(d[0] * d[0] + d[2] * d[2]);
    int16_t ay = ang16(atan2f(d[0], d[2])), ax_up = ang16(atan2f(d[1], h));
    float vh = sqrtf(v[0] * v[0] + v[2] * v[2]);
    int16_t old_ax = rd16s(a + A_ANGLE), old_up = ang16(atan2f(v[1], vh));
    bool same_sign = (old_ax >= 0) == (old_up >= 0) || abs(old_up) < 64;   // (does angle.x grow upward in this build? decided from the game's own shot when it is not level)
    static int conv = 0;   // +1 angle.x is up, -1 down (the decomp's fromXY), 0 not seen yet
    if (abs(old_up) >= 64 && abs(old_ax) >= 64) conv = same_sign ? 1 : -1;
    int16_t ax = (int16_t)((conv > 0 ? 1 : -1) * ax_up);
    wrf3(a + A_POS, g_aim.start), wrf3(a + A_START, g_aim.start), wrf3(a + A_VEL, nv);
    wr16(a + A_ANGLE, ax), wr16(a + A_ANGLE + 2, ay);
    wr16(a + A_ROT, (int16_t)-ax), wr16(a + A_ROT + 2, ay);
    g_shot.frame = now, memcpy(g_shot.start, g_aim.start, 12), memcpy(g_shot.dir, d, 12), g_shot.speed = speed, g_shot.n++;
    g_track.a = a, memcpy(g_track.start, g_aim.start, 12), memcpy(g_track.dir, d, 12), memcpy(g_track.pos, g_aim.start, 12), g_track.far = 0, g_track.still = 0, g_track.n = g_shot.n;
    LOG("[xr_aim] f%llu shot %d (%s): starts at the hand %.0f %.0f %.0f (the game's place was %.0f %.0f %.0f, %.0f units off), flies %.1f deg yaw %.1f deg pitch at speed %.0f toward the aim point %.0f %.0f %.0f (%s)\n",
        (unsigned long long)now, g_shot.n, (*(volatile uint8_t *)(uintptr_t)(a + A_TYPE) & 0x10) ? "a seed" : "an arrow", (double)g_aim.start[0], (double)g_aim.start[1], (double)g_aim.start[2], (double)pos0[0], (double)pos0[1], (double)pos0[2],
        (double)sqrtf((pos0[0] - g_aim.start[0]) * (pos0[0] - g_aim.start[0]) + (pos0[1] - g_aim.start[1]) * (pos0[1] - g_aim.start[1]) + (pos0[2] - g_aim.start[2]) * (pos0[2] - g_aim.start[2])),
        (double)(atan2f(d[0], d[2]) * 57.2958f), (double)(atan2f(d[1], h) * 57.2958f), (double)speed, (double)g_aim.point[0], (double)g_aim.point[1], (double)g_aim.point[2], g_aim.hit ? "on the world" : "the far cap");
}

// The game's own crosshair: dCsGame_c::draw (main+0xb25d5c, its vtable slot at main+0x1640f70) puts the cursor layout of the current type on the draw list: the item cursor
// (object +0x478: the Bow's, Slingshot's, Clawshots', Gust Bellows' and the dowsing cursor, the look-around rings) or one of the two pointer layouts (+0x398, +0x2b8).
// While the hand aims (a fresh aim of ours), the whole call is skipped: our ring on the aim point replaces it.
// Ammunition counts and button hints are other layouts and stay; an action the hand does not aim (dowsing, the Beetle in flight) keeps the game's own display.
// LARECOMP_SSHD_VR_AIM_CURSOR=show: the game's cursor as well. (The first version wrapped dCsGameLytBase2_c::draw, main+0xb24d1c: the game never calls that one through its table.)
#define CURSOR_DRAW (MAIN_BASE + 0xb25d5cull)
static int g_cursor_hide = -1;
static void cursor_draw(Cpu *c) {
    if (g_cursor_hide < 0) { const char *e = getenv("LARECOMP_SSHD_VR_AIM_CURSOR"); g_cursor_hide = !(e && !strcmp(e, "show")); }
    if (g_on > 0 && g_cursor_hide && g_aim.frame && renderer_present_count() <= g_aim.frame + 3) {
        static int said;
        if (said++ < 2) LOG("[xr_aim] the game's own crosshair is not drawn while the hand aims: our ring shows the aim point (LARECOMP_SSHD_VR_AIM_CURSOR=show: both)\n");
        c->x[0] = 1;
        return;
    }
    dispatch_lookup(CURSOR_DRAW)(c);
}

// the game thread's copy for the draw path (render-thread.md section 3)
static void aim_capture(void) {
    struct XrAimShared *s = &g_aim_sh[0];
    bool fresh = g_aim.frame && renderer_present_count() <= g_aim.frame + 3;
    s->frame = fresh ? g_aim.frame : 0;
    memcpy(s->start, g_aim.start, 12), memcpy(s->point, g_aim.point, 12), memcpy(s->d, g_aim.d, 12), s->hit = g_aim.hit;
}
// (draw path) where the hand aims now: the start point, the aim point (world) and whether the ray met the world there. False: no hand aim in this frame.
bool xr_aim_now(float start[3], float point[3], bool *hit) {
    if (!rthr_render()) aim_capture();   // (one thread: the game's values are this frame's)
    if (!AS.frame) return false;
    if (start) memcpy(start, AS.start, 12);
    if (point) memcpy(point, AS.point, 12);
    if (hit) *hit = AS.hit;
    return true;
}

// (draw path, per eye: device.c lock_overlay) The reticle: a ring on the point the hand aims at, at that point's own depth (each eye gets its own parallax, so the two pictures
// fuse there), a constant 2 degrees across however far it is (LARECOMP_SSHD_VR_AIM_RETICLE_DEG). LARECOMP_SSHD_VR_AIM_RETICLE=0: none. False: no hand aim now, or the point is not in this eye's picture.
bool xr_aim_reticle(const float field[4], float eye_x, float *u, float *v, float *radius, float *alpha) {
    static int on = -1; static float size = 0.0175f;   // (tan of the ring's half angle: 1 degree)
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_VR_AIM_RETICLE"); on = !(e && atoi(e) == 0); if ((e = getenv("LARECOMP_SSHD_VR_AIM_RETICLE_DEG")) && atof(e) > 0.1) size = tanf((float)atof(e) * 0.5f * PI_F / 180.0f); }
    float point[3], z;
    bool hit;
    extern bool xr_lock_project(const float p[3], const float field[4], float eye_x, float *u, float *v, float *z);
    if (!on || !xr_aim_now(NULL, point, &hit) || !xr_lock_project(point, field, eye_x, u, v, &z)) return false;
    if (*u < 0.0f || *u > 1.0f || *v < 0.0f || *v > 1.0f) return false;
    *radius = size / (field[2] + field[3]);
    *alpha = hit ? 1.0f : 0.6f;   // (nothing met within the game's range: fainter)
    return true;
}

// boot (runtime/main.c), before any game code runs
void xr_aim_boot(void) {
    if (g_on < 0) cfg();
    extern bool g_is_skyward_100;
    if (!g_is_skyward_100 || g_hooked) return;
    if (!g_on) {   // (hand aim off: only dowsing and looking are still given the view's heading)
        LOG("[xr_aim] hand aim off (LARECOMP_SSHD_VR_AIM=0)\n");
        for (int i = 0; g_look_view && i < NACT; i++) if (xr_look_action(ACT[i].action)) hle_override(MAIN_BASE + ACT[i].fn, AIM_HOOK[i], "xr_aim_action");
        return;
    }
    g_hooked = true;
    char list[96] = ""; int n = 0;
    for (int i = 0; i < NACT; i++) {
        hle_override(MAIN_BASE + ACT[i].fn, AIM_HOOK[i], "xr_aim_action");
        if (g_act_on[i]) n += snprintf(list + n, sizeof list - (size_t)n, " %#x", ACT[i].action);
    }
    hle_override(ARROW_MOVE_INIT, arrow_move_init, "xr_aim_arrow_move");
    hle_override(CURSOR_DRAW, cursor_draw, "xr_aim_cursor_draw");
    rthr_capture(aim_capture);
    LOG("[xr_aim] hand aim on in first person: the right controller's ray gives the game its aim point in actions%s; seeds and arrows start at the hand %s (LARECOMP_SSHD_VR_AIM=0 turns it off)\n", list, g_start_on ? "too" : "NOT (the game's place)");
}
