// When may the treadmill's fast run hold B? (input.c; sshd/tests/test_kat_sshd.c.) B is also: let go (vines, ledges, ropes, ladders), dive, put down or drop a carried
// thing, end an item's aim, sheathe the sword. So it is held only while Link is in his ordinary run, on the ground, with nothing out, and has been for a moment.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Link as the game has him (runtime/hle/sword_probe.c sshd_dash_link)
typedef struct {
    uint32_t action;     // mCurrentAction, +0x468
    uint32_t flags;      // mActionFlags, +0x460
    uint32_t held;       // his own copy of the held buttons, +0x63f8 (bit 3 = ZL)
    uint32_t stamina;    // +0x64d8, full = 1000000
    bool sword_out;
} KatDashLink;

// Action 3 is walking and running on the ground, and the dash itself: it has no action of its own (PC logs: every update with B held and the stamina
// falling reads 3, with motion and with button controls; 0 / 2 standing, 7 the first steps). Carrying (0x43), aiming (0x45..), climbing, hanging, the bird (0x8a)
// and the ropes (0x81..) are all other actions. xr_firstperson.c reads the same ids.
#define KAT_DASH_ACTION 0x3u
#define KAT_DASH_NOT_FLAGS (0x2u /* in the air */ | 0x40u | 0x10000u | 0x20000u | 0x40000u | 0x400000u | 0x800000u | 0x1000000u /* ledge, vines, ladder, water, ropes, crawling */ | 0x200000u /* push / pull */)
#define KAT_DASH_SETTLE_NS 200000000ull   // running this long before B goes down: a landing or a door gets none
#define KAT_DASH_STAMINA_STOP 150000u     // let go before the gauge is empty (empty leaves him exhausted; a dash takes about 180000 a second) ...
#define KAT_DASH_STAMINA_AGAIN 500000u    // ... and dash again only once half of it is back

typedef struct { uint64_t since; bool tired; } KatDash;

// One pad read. want: the treadmill says "fast run". link: NULL when there is no Link to read. Returns the buttons to hold (input.c BTN_B = bit 1), else 0.
static inline uint64_t kat_dash_step(KatDash *s, bool want, const KatDashLink *link, uint64_t now_ns) {
    const bool running = link && link->action == KAT_DASH_ACTION && !(link->flags & KAT_DASH_NOT_FLAGS) && !(link->held & 0x8u) && !link->sword_out;
    if (link) {
        if (link->stamina < KAT_DASH_STAMINA_STOP) s->tired = true;
        else if (link->stamina >= KAT_DASH_STAMINA_AGAIN) s->tired = false;
    }
    if (!running) { s->since = 0; return 0; }
    if (!s->since) s->since = now_ns;
    return want && !s->tired && now_ns - s->since >= KAT_DASH_SETTLE_NS ? 1ull << 1 : 0;
}
