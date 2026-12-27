/* coop/sshd_doors.h on made-up actor memory: which flag each door class reads, and the one change made to a standing Ancient Cistern boss door, and the two sides of an
 * ordinary door seen swinging by the partner. */
#include <stdio.h>
#include "../coop/sshd_doors.h"

static int g_checks, g_fails;
#define CHECK(x) do { g_checks++; if (!(x)) { if (g_fails++ < 20) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)
static uint8_t A[0x1000];
static void actor(uint16_t profile, uint32_t p1) { memset(A, 0, sizeof A); memcpy(A + 0x10, &profile, 2); memcpy(A + 0xc, &p1, 4); }
static float at(unsigned off) { float f; memcpy(&f, A + off, 4); return f; }

/* a whole swing through both halves: the opener's number runs 0..40 at 30 per second, the watcher ticks at 60 per second and gets each message `delay` ms late */
typedef struct { float max, last; int shown, backwards, sends, done_ms; } Swing;
static Swing swing(unsigned delay, int lose_after_ms) {
    SshdDoorWatch w = {0}; SshdDoorShow s = {0}; SshdDoorMsg q[256]; uint64_t at_ms[256]; int nq = 0, rd = 0;
    Swing r = {0};
    for (uint64_t t = 1000; t < 9000; t += 16) {
        float f = t < 1100 ? 40.0f : t < 2433 ? (float)(t - 1100) * 0.03f : 39.99f;   /* rest, swing, still */
        SshdDoorMsg m = {0};
        if (sshd_door_watch(&w, f, t >= 1100 && t < 2600, false, SSHD_DOOR_PUSH, t, &m) && nq < 256 && (lose_after_ms < 0 || t < 1100 + (uint64_t)lose_after_ms)) q[nq] = m, at_ms[nq++] = t + delay;
        while (rd < nq && at_ms[rd] <= t) sshd_door_show_msg(&s, &q[rd++], t);
        bool was = s.on; float shown = 0;
        if (sshd_door_show_step(&s, t, &shown)) {
            if (shown < r.last) r.backwards++;
            r.last = shown, r.shown++;
            if (shown > r.max) r.max = shown;
        } else if (was) r.done_ms = (int)t;
    }
    r.sends = nq;
    return r;
}
static void swing_checks(void) {
    Swing a = swing(30, -1);
    CHECK(a.shown > 60 && !a.backwards && a.max > 38.0f && a.max <= 45.0f && a.done_ms > 2400 && a.done_ms < 3300 && a.sends > 10 && a.sends < 30);
    a = swing(300, -1);    /* a slow link: the same picture, later */
    CHECK(a.shown > 50 && !a.backwards && a.max > 38.0f && a.done_ms > 2600 && a.done_ms < 3700);
    a = swing(30, 500);    /* the opener is gone half way: held, then put back */
    CHECK(a.shown > 30 && !a.backwards && a.max < 25.0f && a.done_ms > 2900 && a.done_ms < 3400);
}
static void watch_checks(void) {
    SshdDoorWatch w = {0}; SshdDoorMsg m;
    CHECK(!sshd_door_watch(&w, 5.0f, true, false, SSHD_DOOR_PULL, 100, &m));    /* first sight: the number as it is */
    CHECK(!sshd_door_watch(&w, 9.0f, false, false, SSHD_DOOR_PULL, 116, &m));   /* moved outside an event (a load): not an opening */
    CHECK(sshd_door_watch(&w, 1.0f, true, false, SSHD_DOOR_PULL, 132, &m) && m.on && m.anim == SSHD_DOOR_PULL && m.frame == 1.0f);
    /* a DoorF: open, pause, close */
    memset(&w, 0, sizeof w);
    uint64_t t = 1000;
    sshd_door_watch(&w, 0, false, true, 0, t, &m);
    CHECK(sshd_door_watch(&w, 1, true, true, 0, t += 16, &m) && m.anim == SSHD_DOOR_F_OPEN && m.on);
    for (int i = 0; i < 80; i++) sshd_door_watch(&w, 1, true, true, 0, t += 16, &m);   /* still: the open is over */
    CHECK(!w.on && sshd_door_watch(&w, 0.5f, true, true, 0, t += 16, &m) && m.anim == SSHD_DOOR_F_CLOSE);
    /* the watcher holds a DoorF open until its close */
    SshdDoorShow s = {0}; float f = 0;
    SshdDoorMsg o = {.anim = SSHD_DOOR_F_OPEN, .on = 1, .frame = 10};
    sshd_door_show_msg(&s, &o, 100); o.on = 0, o.frame = 20; sshd_door_show_msg(&s, &o, 400);
    for (int ms = 400; ms < 3000; ms += 16) sshd_door_show_step(&s, ms, &f);
    CHECK(s.on && f == 20.0f);
    SshdDoorMsg c = {.anim = SSHD_DOOR_F_CLOSE, .on = 1, .frame = 1};
    sshd_door_show_msg(&s, &c, 3000);
    CHECK(sshd_door_show_step(&s, 3000, &f) && s.anim == SSHD_DOOR_F_CLOSE && f == 1.0f);
    CHECK(!sshd_door_show_step(&s, 9000, &f) && !s.on);
    /* the end of a swing never seen begin */
    memset(&s, 0, sizeof s); o.on = 0; sshd_door_show_msg(&s, &o, 100); CHECK(!s.on);
}
/* a dungeon shutter: one animation, its frame follows Link's and snaps back to the closed frame when the bars fall */
static void shutter_checks(void) {
    SshdDoorWatch w = {0}; SshdDoorMsg m; SshdDoorShow s = {0};
    uint64_t t = 1000; float f = 0;
    sshd_door_watch(&w, 0, false, false, SSHD_DOOR_SHUTTER, t, &m);
    CHECK(sshd_door_watch(&w, 2, true, false, SSHD_DOOR_SHUTTER, t += 100, &m) && m.on && m.anim == SSHD_DOOR_SHUTTER);
    sshd_door_show_msg(&s, &m, t);
    CHECK(sshd_door_watch(&w, 40, true, false, SSHD_DOOR_SHUTTER, t += 100, &m));
    sshd_door_show_msg(&s, &m, t);
    CHECK(sshd_door_show_step(&s, t, &f) && f == 40.0f);
    CHECK(sshd_door_watch(&w, 0, true, false, SSHD_DOOR_SHUTTER, t += 100, &m) && m.on);   /* closed again */
    sshd_door_show_msg(&s, &m, t);
    bool done = false;
    for (int i = 0; i < 80 && !done; i++) done = sshd_door_watch(&w, 0, false, false, SSHD_DOOR_SHUTTER, t += 16, &m) && !m.on;
    CHECK(done);
    sshd_door_show_msg(&s, &m, t);
    CHECK(!sshd_door_show_step(&s, t + 16, &f) && !s.on);   /* put back */
    uint8_t b[SSHD_DOORMSG_SIZE]; SshdDoorMsg g;
    SshdDoorMsg o = {.stage = "D100", .anim = SSHD_DOOR_SHUTTER, .on = 1, .frame = 3};
    sshd_door_msg_put(b, &o);
    CHECK(sshd_door_msg_get(b, sizeof b, &g) && g.anim == SSHD_DOOR_SHUTTER);
}
/* The Skyview Stalfos door: front room 5 (outside), back room 10 (the fight), front flag 9, back flag 13. */
static void bars_checks(void) {
    const uint64_t r5 = 1ull << 5, r10 = 1ull << 10, both = r5 | r10;
    actor(202, 0x285f7c00);
    A[0x7fa] = 9, A[0x7fb] = 13, A[0x7fc] = 5, A[0x7fd] = 10, A[0x80c] = A[0x80d] = 1;
    CHECK(sshd_door_bars_shut_out(A, 9, 5, both, both) == 10);    /* the partner fights in 10, I am outside: stays open */
    CHECK(sshd_door_bars_shut_out(A, 9, 1, both, both) == 10);    /* and from anywhere else */
    CHECK(sshd_door_bars_shut_out(A, 9, -1, r10, both) == 10);
    CHECK(sshd_door_bars_shut_out(A, 9, 10, both, both) == -1);   /* I am inside: applied */
    CHECK(sshd_door_bars_shut_out(A, 59, 5, both, both) == -1);   /* a flag no face uses */
    CHECK(sshd_door_bars_shut_out(A, 9, 5, r5, both) == -1);      /* no tag in 10 (a switch puzzle): both games agree */
    CHECK(sshd_door_bars_shut_out(A, 9, 1, 0, r5) == 10);         /* 10 is not loaded here: cannot tell, stays open */
    CHECK(sshd_door_bars_shut_out(A, 13, 10, both, both) == 5);   /* the back face: the room behind it is 5 */
    CHECK(sshd_door_bars_shut_out(A, 13, 5, both, both) == -1);
    A[0x80c] = 0;
    CHECK(sshd_door_bars_shut_out(A, 9, 5, both, both) == -1);    /* a face without bars */
    A[0x80c] = 1, A[0x803] = 1;
    CHECK(sshd_door_bars_shut_out(A, 9, 5, both, both) == -1);    /* barred while SET: a clear opens it */
    A[0x803] = 2;
    CHECK(sshd_door_bars_shut_out(A, 9, 5, both, both) == 10);
    A[0x803] = 0, A[0x7fd] = 63;
    CHECK(sshd_door_bars_shut_out(A, 9, 5, both, both) == -1);    /* no room on the other side */
    A[0x7fa] = 0xff, A[0x7fd] = 10;
    CHECK(sshd_door_bars_shut_out(A, 0xff, 5, both, both) == -1);
    A[0x7fa] = 9;
    /* my room not known (between rooms): held, as from outside; a room without the tag is applied all the same */
    CHECK(sshd_door_bars_shut_out(A, 9, -1, both, both) == 10);
    CHECK(sshd_door_bars_shut_out(A, 9, -1, 0, both) == -1);
    /* what stays out of a state I send: only with real bars AND the partner known to be in that room */
    CHECK(sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 9, 5, both, both), 10));
    CHECK(!sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 9, 5, both, both), 5));     /* partner outside */
    CHECK(!sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 9, 5, both, both), -1));    /* partner between rooms */
    CHECK(!sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 59, 5, both, both), -1));   /* no bars on this flag and no partner room: -1 is not -1 */
    CHECK(!sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 9, 10, both, both), -1));
    CHECK(!sshd_door_bars_keep_back(-1, -1));
    CHECK(sshd_door_bars_keep_back(sshd_door_bars_shut_out(A, 9, -1, both, both), 10));    /* my room unknown, the partner fighting */
    actor(205, 0);
    CHECK(sshd_door_bars_shut_out(A, 0, 5, both, both) == -1);    /* another class */
}
static void wire_checks(void) {
    uint8_t b[SSHD_DOORMSG_SIZE];
    SshdDoorMsg m = {.stage = "F001r", .pos = {1490, 600, -2720}, .frame = 12.5f, .roty = 0x9000, .anim = SSHD_DOOR_PUSH, .on = 1}, g;
    sshd_door_msg_put(b, &m);
    CHECK(sshd_door_msg_get(b, sizeof b, &g) && !memcmp(g.stage, m.stage, 8) && g.pos[2] == -2720 && g.frame == 12.5f && g.roty == 0x9000 && g.anim == SSHD_DOOR_PUSH && g.on);
    CHECK(!sshd_door_msg_get(b, sizeof b - 1, &g));
    b[1] = SSHD_DOOR_ANIMS; CHECK(!sshd_door_msg_get(b, sizeof b, &g));
    b[1] = 0, b[0] = 2; CHECK(!sshd_door_msg_get(b, sizeof b, &g));
    /* Link in front of a door that faces +z (angle 0): pull; behind it: push */
    CHECK(sshd_door_side_anim(0, 0) == SSHD_DOOR_PULL && sshd_door_side_anim(0, 0x8000) == SSHD_DOOR_PUSH);
    CHECK(sshd_door_side_anim(0x9000, 0x9100) == SSHD_DOOR_PULL && sshd_door_side_anim(0x9000, 0x1000) == SSHD_DOOR_PUSH && sshd_door_side_anim(0xf000, 0x1000) == SSHD_DOOR_PULL);
}

int main(void) {
    /* params1 = 0x00332211: low byte 0x11, second 0x22, third 0x33 */
    actor(34, 0x332211); CHECK(sshd_door_reads(A, 0x11) && !sshd_door_reads(A, 0x22));
    actor(156, 0x332211); CHECK(sshd_door_reads(A, 0x11) && !sshd_door_reads(A, 0x22));
    actor(35, 0x332211); CHECK(sshd_door_reads(A, 0x22) && sshd_door_reads(A, 0x33) && !sshd_door_reads(A, 0x11));
    actor(204, 41u << 6 | 3); CHECK(sshd_door_reads(A, 41) && !sshd_door_reads(A, 3));
    actor(203, 41u << 10 | 3); CHECK(sshd_door_reads(A, 41) && !sshd_door_reads(A, 3));
    actor(205, 0), A[0x7ba] = 119; CHECK(sshd_door_reads(A, 119) && !sshd_door_reads(A, 121));
    actor(202, 0), A[0x7fa] = 19, A[0x7fb] = 20; CHECK(sshd_door_reads(A, 19) && sshd_door_reads(A, 20) && !sshd_door_reads(A, 21));
    actor(7, 0x11); CHECK(!sshd_door_reads(A, 0x11));
    /* the standing boss door */
    actor(156, 0x2250); CHECK(!sshd_door156_open(A, 0x22) && at(0xc80) == 0);   /* (bits 8..15 are its event, not its flag) */
    CHECK(sshd_door156_open(A, 0x50) && at(0xc80) == SSHD_DOOR156_OPEN && at(0xc84) > 1e8f);
    float built = 100.0f;
    memcpy(A + 0xc84, &built, 4);
    CHECK(!sshd_door156_open(A, 0x50) && at(0xc84) == built);                   /* open already: not touched again */
    actor(34, 0x50); CHECK(!sshd_door156_open(A, 0x50) && at(0xc80) == 0);      /* another class: not touched */
    actor(156, 0xff); CHECK(!sshd_door156_open(A, 0xff));                        /* 0xff = no flag */
    swing_checks(), watch_checks(), shutter_checks(), wire_checks();
    bars_checks();
    printf("test_sshd_doors: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
