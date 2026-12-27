// sshd-quest VR: head rotation into the game camera (see xr_head.h).
// Called from EGG::LookAtCamera::doUpdateMatrix (patched load, tools/patches.py SKY_LOOKAT_SITE) with the camera object:
// mPos +0x68, mAt +0x74, mUp +0x80 (floats, world: y up). The look direction (mAt - mPos) is turned by the head's yaw
// about the world up and its pitch about the camera's right axis; mAt is written back before the view is built.
// Guard: when the game did not rewrite mAt since our last write (a camera it does not move), the turn starts again
// from the game's own value, so it never accumulates.
// Test: LARECOMP_SSHD_HEAD_CYCLE=<frame>: from that present frame, 60 frames each: off, yaw +25, yaw -25, pitch +15, off.
#include "xr_head.h"
#include "xr_eye.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_view.h"
#include "xr_chase.h"
#include "xr_firstperson.h"
#include "xr_lock.h"
#ifdef SKY_XR
#include "xr.h"
#endif

// yaw and pitch packed into one atomic (any thread sets them; the game thread reads them in rt_sshd_lookat)
static _Atomic uint64_t g_head;
static atomic_int g_on;
static _Atomic uint64_t g_applied_frame;  // present count when a turn was last applied to a camera

static _Atomic uint64_t g_hold;           // test aid (xr_fp_probe.c): a head pose that stands against the headset's own
static atomic_int g_held;
void xr_head_hold(float yaw, float pitch) {
    uint32_t a, b;
    memcpy(&a, &yaw, 4), memcpy(&b, &pitch, 4);
    atomic_store(&g_hold, (uint64_t)a | (uint64_t)b << 32);
    atomic_store(&g_held, 1);
    xr_head_set(true, yaw, pitch);
}
void xr_head_set(bool on, float yaw, float pitch) {
    uint32_t a, b;
    memcpy(&a, &yaw, 4), memcpy(&b, &pitch, 4);
    if (atomic_load(&g_held)) { atomic_store(&g_head, atomic_load(&g_hold)); atomic_store(&g_on, 1); return; }
    atomic_store(&g_head, (uint64_t)a | (uint64_t)b << 32);
    atomic_store(&g_on, on ? 1 : 0);
}
bool xr_head_applied_since(uint64_t frame) { uint64_t a = atomic_load(&g_applied_frame); return a && a >= frame; }

// LARECOMP_SSHD_HEAD_SET=<from>:<to>:<yaw deg>:<pitch deg>: a constant head turn in that present-frame window (test: look down at the arms)
static void set_tick(void) {
    static long a = -2, b, ya, pa;
    if (a == -2) { const char *e = getenv("LARECOMP_SSHD_HEAD_SET"); a = -1; if (e) { long v[4] = {0}; if (sscanf(e, "%ld:%ld:%ld:%ld", &v[0], &v[1], &v[2], &v[3]) == 4) a = v[0], b = v[1], ya = v[2], pa = v[3]; } }
    if (a < 0) return;
    extern uint64_t renderer_present_count(void);
    long t = (long)renderer_present_count();
    static int was;
    bool on = t >= a && t < b;
    if (on) xr_head_set(true, (float)ya * 3.14159265f / 180, (float)pa * 3.14159265f / 180);
    else if (was) xr_head_set(false, 0, 0);
    was = on;
}
// LARECOMP_SSHD_HEAD_SEQ=<frame>:<yaw deg>:<pitch deg>:<roll deg>,...: a scripted head (test). Each entry holds from its frame on;
// frames count from the autoload's T0 when LARECOMP_AUTOLOAD_T0=1. On the headset it replaces the tracked head in xr_stereo.c (level,
// still, turned as asked: the same split into game camera yaw / pitch and eye-transform roll as a real head); in the PC
// side-by-side preview yaw / pitch go into the game camera here and the roll into the eyes (device.c sbs_set_eye).
static _Atomic float g_test_roll;
float xr_head_test_roll(void) { return atomic_load(&g_test_roll); }
bool xr_head_test_pose(float *yaw, float *pitch, float *roll) {   // radians
    static const char *e = (const char *)1;
    static float sweep_step, sweep_amp;   // LARECOMP_SSHD_HEAD_SWEEP=step:amp (research): the head turns left and right by `step` degrees every present, between -amp and +amp
    if (e == (const char *)1) { const char *w = getenv("LARECOMP_SSHD_HEAD_SWEEP"); if (w) (void)sscanf(w, "%f:%f", &sweep_step, &sweep_amp); e = getenv("LARECOMP_SSHD_HEAD_SEQ"); }
    extern uint64_t renderer_present_count(void);
    if (sweep_step > 0 && sweep_amp > 0) {
        extern bool autoload_script_frame(uint64_t *frame);
        uint64_t n = renderer_present_count();
        if (!autoload_script_frame(&n)) return false;
        float u = fmodf((float)n * sweep_step, 4 * sweep_amp);
        *yaw = (u < 2 * sweep_amp ? u - sweep_amp : 3 * sweep_amp - u) * 3.14159265f / 180, *pitch = 0, *roll = 0;
        return true;
    }
    if (!e) return false;
    extern bool autoload_script_frame(uint64_t *frame);
    uint64_t t = renderer_present_count();
    if (!autoload_script_frame(&t)) return false;
    long f, best = -1;
    float y, p, r, by = 0, bp = 0, br = 0;
    for (const char *q = e; q && sscanf(q, "%ld:%f:%f:%f", &f, &y, &p, &r) == 4; q = strchr(q, ','), q = q ? q + 1 : q)
        if ((long)t >= f && f > best) best = f, by = y, bp = p, br = r;
    if (best < 0) return false;
    static long last = -1;
    if (best != last) { LOG("[xr_head] test head from %ld (present %llu): yaw %.0f pitch %.0f roll %.0f\n", best, (unsigned long long)renderer_present_count(), (double)by, (double)bp, (double)br); last = best; }
    *yaw = by * 3.14159265f / 180, *pitch = bp * 3.14159265f / 180, *roll = br * 3.14159265f / 180;
    return true;
}
static void seq_tick(void) {
    float y, p, r;
#ifdef SKY_XR
    if (xr_stereo_wanted()) return;   // (the headset path: xr_stereo.c)
#endif
    if (!xr_head_test_pose(&y, &p, &r)) return;
    xr_head_set(true, y, p);
    atomic_store(&g_test_roll, r);
}
static long g_cycle = -2;
static void cycle_tick(void) {
    set_tick();
    seq_tick();
    if (g_cycle == -2) { const char *e = getenv("LARECOMP_SSHD_HEAD_CYCLE"); g_cycle = e ? atol(e) : -1; }
    if (g_cycle < 0) return;
    extern uint64_t renderer_present_count(void);
    long t = (long)renderer_present_count() - g_cycle;
    static int last = -1;
    int m = t < 0 || t >= 300 ? 0 : (int)(t / 60);
    static const float k[5][2] = {{0, 0}, {25, 0}, {-25, 0}, {0, 15}, {0, 0}};
    if (m != last) { LOG("[xr_head] cycle step %d: yaw %.0f pitch %.0f\n", m, k[m][0], k[m][1]); last = m; }
    xr_head_set(m >= 1 && m <= 3, k[m][0] * 3.14159265f / 180, k[m][1] * 3.14159265f / 180);
}

// Cameras seen, keyed by object address (one camera object can be freed and made again elsewhere between scenes:
// entries not seen for 120 presents are dropped, so the table never fills up).
#define MAX_CAMS 8
static struct { uint64_t obj, seen; float game_at[3], our_at[3], game_pos[3], our_pos[3]; bool wrote, wrote_pos; } g_cam[MAX_CAMS];
// the camera shown beside the game's own, for the mirror floor's picture (xr_mirror.h): only cameras that look at Link's world
static void mirror_note(const float gpos[3], const float gat[3], const float pos[3], const float at[3], bool fp) {
    float lp[3], ly;
    if (!fp && !(xr_view_player(lp, &ly) && fabsf(at[0] - lp[0]) < 1500 && fabsf(at[1] - lp[1]) < 1500 && fabsf(at[2] - lp[2]) < 1500)) return;
    xr_eye_mirror_cameras(gpos, gat, pos, at);
}

// The view camera's elevation (radians, up = +) after first person and the head turn: what "world up" is in view space (the camera never rolls). The first-person
// camera wins over any other one updated in the same present.
static _Atomic float g_cam_el;
float xr_head_cam_elevation(void) { return atomic_load(&g_cam_el); }
static void note_elevation(const float *pos, const float *at, bool fp) {
    extern uint64_t renderer_present_count(void);
    static uint64_t fp_frame;
    uint64_t now = renderer_present_count();
    if (fp) fp_frame = now;
    else if (fp_frame && now <= fp_frame + 2) return;
    float x = at[0] - pos[0], y = at[1] - pos[1], z = at[2] - pos[2];
    atomic_store(&g_cam_el, atan2f(y, sqrtf(x * x + z * z)));
}

void rt_sshd_lookat(uint64_t obj) {
    { extern void quality_camera_tick(uint64_t); quality_camera_tick(obj); }  // (closeup: runtime/quality.c)
    cycle_tick();
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    static int logged;
    int i, free_i = -1;
    for (i = 0; i < MAX_CAMS; i++) {
        if (g_cam[i].obj == obj) break;
        if (g_cam[i].obj && now > g_cam[i].seen + 120) g_cam[i].obj = 0;  // (stale: gone)
        if (!g_cam[i].obj && free_i < 0) free_i = i;
    }
    if (i == MAX_CAMS) {
        if (free_i < 0) return;
        i = free_i;
        memset(&g_cam[i], 0, sizeof g_cam[i]);
        g_cam[i].obj = obj;
        if (logged++ < 32) LOG("[xr_head] LookAtCamera %llx (main +%llx) updates its view\n", (unsigned long long)obj,
                               (unsigned long long)(obj - MAIN_BASE));
    }
    g_cam[i].seen = now;
    float *pos = (float *)(uintptr_t)(obj + 0x68), *at = (float *)(uintptr_t)(obj + 0x74);
    // the game's own target this frame: what it wrote, or (unchanged since our write) the one we turned last time
    if (g_cam[i].wrote && !memcmp(at, g_cam[i].our_at, sizeof g_cam[i].our_at)) memcpy(at, g_cam[i].game_at, 12);
    g_cam[i].wrote = false;
    // first person (LARECOMP_SSHD_FIRST_PERSON=1, view state play): the camera sits at Link's head, looking the way the game's camera looked.
    // Same guard as the target: a position the game did not rewrite since our write is put back before we place it again.
    if (g_cam[i].wrote_pos && !memcmp(pos, g_cam[i].our_pos, sizeof g_cam[i].our_pos)) memcpy(pos, g_cam[i].game_pos, 12);
    g_cam[i].wrote_pos = false;
    const float gp[3] = {pos[0], pos[1], pos[2]}, ga[3] = {at[0], at[1], at[2]};   // the game's own camera of this frame
    xr_view_note_camera(obj, pos, at);   // (the game's own camera this frame: a jump in a cutscene / conversation = a cut, xr_view.c fades it in)
    bool fp = false;
    {   // Loftwing chase view (xr_chase.c, VR only): a steady third-person camera behind the bird instead of the game's (the head turn below adds to it)
        float cp[3], ca[3], cu[3];
        if (xr_chase_camera(pos, at, cp, ca, cu)) {
            xr_fp_idle();   // (first person lets go: no stick rotation, comfort turn, hidden body or hands at the controllers from the bird's back)
            memcpy(g_cam[i].game_pos, pos, 12);
            memcpy(g_cam[i].game_at, at, 12);
            memcpy(pos, cp, 12), memcpy(at, ca, 12);
            float *up = (float *)(uintptr_t)(obj + 0x80);
            memcpy(up, cu, 12);
            memcpy(g_cam[i].our_pos, pos, 12), memcpy(g_cam[i].our_at, at, 12);
            g_cam[i].wrote_pos = g_cam[i].wrote = true, fp = true;
            static int logged_ch;
            if (logged_ch++ < 3) LOG("[xr_head] Loftwing chase camera %llx: at %.0f %.0f %.0f looking to %.0f %.0f %.0f\n", (unsigned long long)obj, cp[0], cp[1], cp[2], ca[0], ca[1], ca[2]);
        }
    }
    if (!fp && !xr_view_first_person()) xr_fp_idle();
    if (!fp && xr_view_first_person()) {
        float lp[3], ly;
        // only the cameras that look at Link's world (within 30 m of him: not a map / menu-model camera). In the Beetle's flight the camera that was at his head goes wherever the
        // Beetle goes: without this it was left alone beyond 30 m, the game's own picture showed then (bf22f12: "the view joins the Beetle only after it has picked something up").
        static uint64_t fp_cam;   // the camera object first person last placed near him
        bool have = xr_view_player(lp, &ly);
        bool near_him = have && fabsf(pos[0] - lp[0]) < 3000 && fabsf(pos[1] - lp[1]) < 3000 && fabsf(pos[2] - lp[2]) < 3000;
        static uint64_t beetle_at;   // the last present in the Beetle: a moment more, so that a crash far away hands the view straight back to his head
        if (near_him) fp_cam = obj;
        if (xr_fp_beetle_view()) beetle_at = now;
        if (near_him || (have && obj == fp_cam && beetle_at && now < beetle_at + 180)) {
            // the first-person camera (xr_firstperson.c): the base heading is ours (the game's camera logic does not pull it), the eye is Link's head,
            // blended with the game's third-person camera by the state rules; false = the game's own first-person item camera (Slingshot / Beetle / Bow aim)
            float np[3], na[3];
            memcpy(g_cam[i].game_pos, pos, 12);
            memcpy(g_cam[i].game_at, at, 12);   // (the target the game wanted; kept for the restore above)
            if (xr_fp_camera(obj, pos, at, lp, ly, np, na)) {
                memcpy(pos, np, 12), memcpy(at, na, 12);
                memcpy(g_cam[i].our_pos, pos, 12), memcpy(g_cam[i].our_at, at, 12);
                g_cam[i].wrote_pos = g_cam[i].wrote = true, fp = true;
                static int logged_fp;
                if (logged_fp++ < 3) LOG("[xr_head] first person: camera %llx at Link's head (%.0f %.0f %.0f), yaw %.2f\n", (unsigned long long)obj, pos[0], pos[1], pos[2], ly);
            }
        }
    }
    xr_lock_camera(pos, at);   // (the lock-on marker projects the target through the camera as it is now)
    if (!fp) { extern void xr_fp_probe_tick(void); xr_fp_probe_tick(); }   // (test aid, off without LARECOMP_SSHD_PUSH_CMD: the flat game too; in first person xr_fp_after_head ticks it)
    if (!atomic_load(&g_on) || xr_view_screen_mode()) {
        if (fp && xr_view_first_person()) xr_fp_after_head(atan2f(at[0] - pos[0], at[2] - pos[2]), 0.0f, pos, at);
        mirror_note(gp, ga, pos, at, fp);
        note_elevation(pos, at, fp);
        return;
    }
    uint64_t hp = atomic_load(&g_head);
    uint32_t ya = (uint32_t)hp, pa = (uint32_t)(hp >> 32);
    float g_yaw, g_pitch;
    memcpy(&g_yaw, &ya, 4), memcpy(&g_pitch, &pa, 4);
    if (!fp) memcpy(g_cam[i].game_at, at, 12);
    float d[3] = {at[0] - pos[0], at[1] - pos[1], at[2] - pos[2]};
    float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(len > 1e-3f)) return;
    // yaw about world y (+ = to the left when looking down -z: x' = x cos + z sin, z' = -x sin + z cos)
    float cy = cosf(g_yaw), sy = sinf(g_yaw);
    float x = d[0] * cy + d[2] * sy, z = -d[0] * sy + d[2] * cy, y = d[1];
    // pitch: raise the direction toward world up by the angle, keeping its horizontal heading
    float h = sqrtf(x * x + z * z), el = atan2f(y, h) + g_pitch;
    if (el > 1.5f) el = 1.5f;
    if (el < -1.5f) el = -1.5f;
    float nh = cosf(el) * len, ny = sinf(el) * len;
    if (h > 1e-6f) { x *= nh / h; z *= nh / h; }
    at[0] = pos[0] + x, at[1] = pos[1] + ny, at[2] = pos[2] + z;
    note_elevation(pos, at, fp);
    memcpy(g_cam[i].our_at, at, 12);
    g_cam[i].wrote = true;
    xr_lock_camera(pos, at);   // (after the head turn)
    atomic_store(&g_applied_frame, now ? now : 1);
    if (fp && xr_view_first_person()) xr_fp_after_head(atan2f(at[0] - pos[0], at[2] - pos[2]), g_yaw, pos, at);
    mirror_note(gp, ga, pos, at, fp);
}
