// The first-person eye's height when Link's head is not being measured (xr_firstperson.c; sshd/tests/test_eyeheight.c).
// The measured head bone is the eye. When the samples stop, the eye must not keep whatever height the last one had: after a swim that
// was the water's, and he looked out from under the street for the rest of the stage.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define XR_EH_DEFAULT 150.0f   // Link's head over his feet, standing (game units)

// Hanging from a claw (actions 0x5d, 0x5e) his place is the HOLD, not his feet: his head is under it (measured -52 units, F300_1). The
// standing height there put the eye 2 m above him, and from up there his head is out of the picture, so no sample brought it back.
#define XR_EH_HANG (-50.0f)

#define XR_EH_SETTLE 0.3f   // a sample counts for an action only this long after it began (a sample is "fresh" for 0.3 s, so an earlier one may be the last action's)
#define XR_EH_NO_ACTION 0xFFFFFFFFu   // (nothing is kept per action)

typedef struct { float stand, y; bool init; uint32_t act; float act_s, kept, side, ahead; bool have; } XrEyeHeight;

static inline void xr_eh_reset(XrEyeHeight *e) { e->stand = e->y = XR_EH_DEFAULT, e->init = true, e->act = XR_EH_NO_ACTION, e->act_s = 0.0f, e->have = false; }

// One update. fresh: a head sample under 300 ms old, its height head_y. ground: he stands / walks / runs (only then is the standing height
// learned). low: swimming, diving, crawling, digging: without samples the last height stays. hang: without samples the height goes to the hang's. action: his action number: off the ground, what the
// head was at last in THIS action is kept when the samples stop (a ledge, a rope, a pole, the Loftwing, a seat: none of them is 150 over his place);
// the fixed heights are for an action that has had no sample yet. dt: seconds since the last call. Returns the height.
static inline float xr_eh_step(XrEyeHeight *e, bool fresh, float head_y, bool ground, bool low, bool hang, uint32_t action, float dt) {
    if (!e->init) xr_eh_reset(e);
    if (!(dt > 0.0f)) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    if (action != e->act) e->act = action, e->act_s = 0.0f, e->have = false;
    else e->act_s += dt;
    if (fresh) {
        if (ground && head_y > 110.0f && head_y < 190.0f) e->stand += (head_y - e->stand) * (1.0f - expf(-dt / 0.5f));
        e->y = head_y;
        if (action != XR_EH_NO_ACTION && e->act_s >= XR_EH_SETTLE) e->kept = head_y, e->have = true;
    } else if (!ground && e->have) e->y += (e->kept - e->y) * (1.0f - expf(-dt / 0.12f));   // this action's last measured height
    else if (hang || !low) e->y += ((hang ? XR_EH_HANG : e->stand) - e->y) * (1.0f - expf(-dt / 0.12f));   // there within 0.5 s
    return e->y;
}

// Link's object also keeps his head's place (world, +0x6774; found by comparing with the samples: within 10 units, median), which goes on
// while nothing draws the head. It stands in for a missing sample off the ground: place + what the samples of this action were away from it (kept in his
// own frame, so it turns with him). It is trusted only where it has proved itself: it must lie plausibly over his feet, must not have stood still
// while he moved, and outside the claw hang (where it was measured) a sample of the same action must have agreed with it.
#define XR_EH_PLACE_Y (-8.0f)    // the sample under the place, hanging from a claw
#define XR_EH_PLACE_NEAR 40.0f   // a sample this near the place agrees with it
typedef struct { float d[3], last[3], last_his[3]; uint32_t act; bool have; } XrEyePlace;

// his: his place; at: the head's place (both world). head: the sample as its offset from his place (in), the head to use (out). claw: hanging from a claw.
// Returns whether head is good.
static inline bool xr_eh_from_place(XrEyePlace *p, bool fresh, bool ground, bool claw, const float his[3], const float at[3], float yaw, uint32_t action, float head[3]) {
    float off[3] = {at[0] - his[0], at[1] - his[1], at[2] - his[2]}, moved = 0.0f;
    bool same = at[0] == p->last[0] && at[1] == p->last[1] && at[2] == p->last[2];
    for (int i = 0; i < 3; i++) moved += (his[i] - p->last_his[i]) * (his[i] - p->last_his[i]);
    if (!same) for (int i = 0; i < 3; i++) p->last[i] = at[i], p->last_his[i] = his[i];
    if (same && moved > 30.0f * 30.0f) return fresh;   // (the field is not being kept up)
    if (!(off[0] * off[0] + off[2] * off[2] < 180.0f * 180.0f && off[1] > -120.0f && off[1] < 320.0f) || (at[0] == 0.0f && at[1] == 0.0f && at[2] == 0.0f)) return fresh;
    float s = sinf(yaw), c = cosf(yaw);
    if (fresh) {
        float x = head[0] - off[0], y = head[1] - off[1], z = head[2] - off[2];
        if (x * x + y * y + z * z < XR_EH_PLACE_NEAR * XR_EH_PLACE_NEAR) {
            float now[3] = {x * c - z * s, y, x * s + z * c}, k = p->have && p->act == action ? 0.25f : 1.0f;
            for (int i = 0; i < 3; i++) p->d[i] += (now[i] - p->d[i]) * k;
            p->act = action, p->have = true;
        }
        return true;
    }
    bool mine = p->have && p->act == action;
    if (ground || (!mine && !claw)) return false;
    float x = mine ? p->d[0] : 0.0f, z = mine ? p->d[2] : 0.0f;
    head[0] = off[0] + x * c + z * s, head[1] = off[1] + (mine ? p->d[1] : XR_EH_PLACE_Y), head[2] = off[2] - x * s + z * c;
    return true;
}

// The head's offset across the ground from his place (call after xr_eh_step). Fresh: the sample. No sample, off the ground: the last one of this
// action, turned with him (yaw: his heading, radians, atan2(x, z)); else none. Without this the eye went back to his place the moment the head
// left the picture, the head came back into it, and the view jumped to and fro: hanging from a claw, 1.4 m every few pictures.
static inline void xr_eh_across(XrEyeHeight *e, bool fresh, float head_x, float head_z, float yaw, bool ground, float *x, float *z) {
    float s = sinf(yaw), c = cosf(yaw);
    if (fresh) {
        *x = head_x, *z = head_z;
        if (e->have) e->side = head_x * c - head_z * s, e->ahead = head_x * s + head_z * c;   // (in his own frame; e->have: this action's sample)
    } else if (!ground && e->have) *x = e->side * c + e->ahead * s, *z = -e->side * s + e->ahead * c;
    else *x = *z = 0.0f;
}

// A head sample, as its offset from Link's feet: his own head is over him (the Fatal Blow's leap goes high). The test is against HIM, not
// against the camera: a camera that sank below the head would else refuse the very samples that bring it back.
static inline bool xr_eh_sample_ok(float dx, float dy, float dz) { return dx * dx + dz * dz < 100.0f * 100.0f && dy > -60.0f && dy < 320.0f; }
