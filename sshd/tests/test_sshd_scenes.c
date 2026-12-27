#include <math.h>
/* test_sshd_scenes.c - "scenes together" (sshd/coop/sshd_scenes.c) with two model games and a bad line between them: delay, loss, reorder,
 * late join, disconnect in the middle, two scenes at once, the same scene twice, skip, a paused partner, a question. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../stream/net_shim.h"
#include "../coop/sshd_scenes.h"

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define FRAME 33

typedef struct { uint64_t at; uint16_t type; int len, to; uint8_t d[96]; } Msg;
static Msg g_q[4096];
static int g_nq, g_delay = 60, g_jitter, g_loss;
static uint64_t g_now;

typedef struct {
    int id;
    SshdScenes s;
    /* the model game */
    bool in_event, box_open, choice, paused, on;
    int boxes, box_index, choice_at;   /* the scene has `boxes` boxes; box_index = the one open or next */
    uint64_t next_box_at, ended_at, started_at;
    uint32_t box_serial;
    char scene[32];
    char stage[8];
    uint8_t step;
    int highlight, answered, took;   /* the choice: what A would confirm (reply + 1, 0 = nothing), what was taken, and to be told */
    int drop_answers;          /* my answers are lost */
    int deaf;                  /* a press the module makes does nothing in my game */
    int held;                  /* frames in which my own A was withheld at the box open now */
    int skipped, dimmed, notices[32], starts;
    float pos[3]; int busy, story, lacks_owner;
    int can_start_scene;       /* does this game's start work (0 = never) */
    int want_press, want_skip, want_aim;   /* aim: at reply want_aim - 1 (the hand, or the stick) */
    int want_join, offered;
    int nowhere, got_nowhere;
    int ownerless, other_layer, scripted, wordless;
    uint32_t key, key2;       /* my speaker's keys (0 = the usual 0x1234 / none) */
    int old, noscenes;        /* my build: the 84-byte one; one from before scenes (says and takes nothing) */
    int sent_len, loose, other_event;   /* my speaker is found by key2 only; pressing on it starts another event */
    uint64_t box_opened[64];
    int room;                  /* my Link's room + 1 (0 = not given) */
    int hang, finishes;        /* my scene never ends by itself; times I was told to finish it */
    int film;                  /* a film runs in my scene; its cut changes every `cut_every` ms (0 = one long shot) */
    uint32_t cut_every;
    int orphan;                /* my scene's actor has gone */
} Game;
static Game g[2];

static bool send_cb(void *u, uint16_t type, const void *data, int len) {
    Game *a = u;
    uint8_t cut[SSHD_SC_BEGIN_SIZE];
    if (a->noscenes) return true;
    if (type == SSHD_EV_SC_HELLO && a->old) { memcpy(cut, data, (size_t)len); cut[2] = 0; data = cut; }
    if (type == SSHD_EV_SC_BEGIN) { if (a->old) len = SSHD_SC_BEGIN_OLD; a->sent_len = len; }
    if (g_loss && rand() % 100 < g_loss) return true;   /* (lost on the way) */
    if (g_nq < 4096) {
        Msg *m = &g_q[g_nq++];
        m->at = g_now + g_delay + (g_jitter ? rand() % g_jitter : 0), m->type = type, m->len = len, m->to = 1 - a->id;
        memcpy(m->d, data, (size_t)len);
    }
    return true;
}

static SshdSceneDesc desc_of(const Game *a) {
    SshdSceneDesc d;
    memset(&d, 0, sizeof d);
    strncpy(d.stage, a->stage, 8);
    strncpy(d.name, a->scene, 31);
    d.toolid = 5, d.room = 0, d.owner = a->ownerless ? 0 : a->key ? a->key : 0x1234;
    d.owner2 = a->key2, d.talks = !a->wordless;
    d.plain = !a->scripted;
    d.pos[0] = 1, d.pos[1] = 2, d.pos[2] = 3, d.yaw = 100;
    d.story = (uint8_t)a->story;
    d.nowhere = (uint8_t)a->nowhere;
    d.lroom = (uint8_t)a->room;
    return d;
}

static void begin_scene(Game *a, const char *name, int boxes) {
    snprintf(a->scene, sizeof a->scene, "%s", name);
    a->in_event = true, a->box_open = false, a->boxes = boxes, a->box_index = 0, a->next_box_at = g_now + 500, a->started_at = g_now, a->ended_at = 0, a->skipped = 0;
}

static int have_cb(void *u, const SshdSceneDesc *d) { return ((Game *)u)->lacks_owner ? 0 : ((Game *)u)->loose ? 2 : 1; }

static int g_batch = 1;   /* messages are taken in only every n-th frame, several at once (a game frame reads all that came) */
static bool g_mute;   /* the partner is connected but nothing of it arrives */
static void reset(void) {
    memset(g, 0, sizeof g);
    g_nq = 0, g_delay = 60, g_batch = 1, g_mute = false, g_jitter = 0, g_loss = 0, g_now = 1000;
    for (int i = 0; i < 2; i++) {
        g[i].id = i, g[i].on = true, g[i].can_start_scene = 1, g[i].story = 1, g[i].step = 3, g[i].choice_at = -1;
        strcpy(g[i].stage, "F000");
        sshd_scenes_init(&g[i].s, send_cb, &g[i], i == 0);
        g[i].s.have = have_cb;
    }
}

static bool g_link = true;
static int g_scene_boxes = 6;

static void frame(void) {
    g_now += FRAME;
    static unsigned tick;
    bool take = ++tick % (unsigned)g_batch == 0;
    for (int i = 0; i < g_nq;) {
        if (take && g_q[i].at <= g_now) {
            if (g_link && !g_mute && !(g[g_q[i].to].old && g_q[i].type == SSHD_EV_SC_BEGIN && g_q[i].len != SSHD_SC_BEGIN_OLD) && !g[g_q[i].to].noscenes) sshd_scenes_on_event(&g[g_q[i].to].s, g_q[i].type, g_q[i].d, g_q[i].len, g_now);
            memmove(&g_q[i], &g_q[i + 1], (size_t)(--g_nq - i) * sizeof g_q[0]);   /* (in order) */
        } else i++;
    }
    for (int i = 0; i < 2; i++) {
        Game *a = &g[i];
        if (a->in_event && !a->box_open && g_now >= a->next_box_at) {
            if (a->box_index >= a->boxes && a->hang) {}
            else if (a->box_index >= a->boxes) a->in_event = false, a->ended_at = g_now;
            else {
                a->box_open = true, a->box_serial++;
                a->choice = a->box_index == a->choice_at;
                if (a->box_index < 64) a->box_opened[a->box_index] = g_now;
            }
        }
        SshdSceneIn in;
        memset(&in, 0, sizeof in);
        in.on = a->on, in.partner_up = g_link, in.paused = a->paused, in.in_event = a->in_event;
        if (a->in_event) in.ev = desc_of(a);
        in.box_open = a->box_open, in.box_choice = a->box_open && a->choice, in.box_serial = a->box_serial;
        in.press_ok = a->want_press != 0, in.press_skip = a->want_skip != 0;
        in.choices = a->box_open && a->choice ? 2 : 0;
        in.answer = a->drop_answers ? 0 : (uint8_t)a->took, a->took = 0;
        strncpy(in.stage, a->stage, 8);
        in.can_start = !a->in_event && !a->paused, in.step = a->step;
        memcpy(in.pos, a->pos, sizeof in.pos), in.busy = a->busy != 0, in.join = a->want_join != 0;
        in.other_layer = a->other_layer != 0;
        in.partner_in_world = true;
        in.my_room = (uint8_t)a->room;
        in.film = a->film != 0, in.film_cut = a->cut_every ? (uint32_t)(g_now / a->cut_every) : 0;
        in.owner_gone = a->orphan && a->in_event, in.event_hash = sshd_scene_hash(a->scene);
        if (a->noscenes) continue;
        SshdSceneOut out;
        sshd_scenes_tick(&a->s, &in, g_now, &out);
        if (out.finish) a->finishes++, a->in_event = false, a->hang = 0;
        if (out.notice) a->notices[out.notice]++;
        if (out.dim) a->dimmed++;
        if (out.action == SSHD_SCA_START) {
            a->starts++;
            a->got_nowhere = out.start.nowhere;
            if (a->can_start_scene) begin_scene(a, a->other_event ? "other_words" : out.start.name, g_scene_boxes);
        }
        if (a->want_aim) a->highlight = a->want_aim;   /* (the game follows the hand whatever the module holds) */
        if (out.take) a->highlight = out.take;
        bool ok = (a->want_press && !out.hold_ok) || (out.press_ok && !a->deaf);
        a->held = !a->box_open ? 0 : out.hold_ok ? a->held + 1 : 0;
        if (ok && a->box_open && (!a->choice || a->highlight)) {   /* (A on a question with nothing highlighted does nothing: a trap seen in play) */
            if (a->choice) a->answered = a->took = a->highlight, a->highlight = 0;
            a->box_open = false, a->box_index++, a->next_box_at = g_now + 200;
        }
        bool skip = (a->want_skip && !out.hold_skip) || out.press_skip;
        if (skip && a->in_event) a->skipped = 1, a->in_event = false, a->box_open = false, a->ended_at = g_now;
        a->offered = out.offer;
        a->want_press = 0, a->want_skip = 0, a->want_aim = 0, a->want_join = 0;
    }
}
static void run(int ms) { for (int t = 0; t < ms; t += FRAME) frame(); }
static void settle(void) { run(2000); }   /* HELLOs */

/* one player presses every `every` ms until both scenes are over (or `ms`) */
static int play(int who, int every, int ms) {
    int worst = 0;
    for (int t = 0, k = 0; t < ms; t += FRAME, k += FRAME) {
        if (who >= 0 && k >= every) k = 0, g[who].want_press = 1;
        frame();
        if (g[0].in_event && g[1].in_event) { int d = abs(g[0].box_index - g[1].box_index); if (d > worst) worst = d; }
        if (!g[0].in_event && !g[1].in_event && t > 3000) break;
    }
    return worst;
}
static int box_skew(void) {
    int worst = 0;
    for (int i = 0; i < g_scene_boxes && i < 64; i++) {
        int64_t d = (int64_t)g[0].box_opened[i] - (int64_t)g[1].box_opened[i];
        if (d < 0) d = -d;
        if (g[0].box_opened[i] && g[1].box_opened[i] && d > worst) worst = (int)d;
    }
    return worst;
}

// ground under p, for the joiner: the list of places that have it
static int fake_ground(void *u, const float p[3]) {
    const float *g = (const float *)u;
    return fabsf(p[0] - g[0]) < 1.0f && fabsf(p[1] - g[1]) <= 300.0f ? 1 : 0;
}
static void test_put(void) {
    const float spot[3] = {0, 0, 0}, behind[3] = {120, 0, 0}, high[3] = {0, 3000, 0};
    float none[3] = {999, 0, 0}, at_spot[3] = {0, -20, 0}, at_behind[3] = {120, -20, 0};
    CHECK(sshd_sc_put(fake_ground, none, behind, spot, true) == SSHD_SC_PUT_NOT, "put");
    CHECK(sshd_sc_put(fake_ground, none, spot, spot, false) == SSHD_SC_PUT_NOT, "put");
    CHECK(sshd_sc_put(fake_ground, at_behind, behind, spot, true) == SSHD_SC_PUT_BEHIND, "put");
    CHECK(sshd_sc_put(fake_ground, at_spot, behind, spot, true) == SSHD_SC_PUT_SPOT, "put");
    CHECK(sshd_sc_put(fake_ground, at_spot, spot, spot, false) == SSHD_SC_PUT_SPOT, "put");
    CHECK(sshd_sc_put(fake_ground, at_spot, high, high, false) == SSHD_SC_PUT_NOT, "put");
}

// the report files: seven written, the newest five stay, stall.txt the newest
static void test_stall_files(const char *dir) {
    char path[1100], got[64];
    for (int i = 0; i < 7; i++) {
        char text[32];
        snprintf(text, sizeof text, "report %d", i);
        sshd_sc_stall_save(dir, text);
    }
    for (int k = 0; k <= SSHD_SC_STALL_FILES; k++) {
        if (k) snprintf(path, sizeof path, "%s/stall.txt.%d", dir, k);
        else snprintf(path, sizeof path, "%s/stall.txt", dir);
        FILE *f = fopen(path, "r");
        got[0] = 0;
        if (f) { if (!fgets(got, sizeof got, f)) got[0] = 0; fclose(f); }
        char want[32] = "";
        if (k < SSHD_SC_STALL_FILES) snprintf(want, sizeof want, "report %d", 6 - k);
        CHECK(!strcmp(got, want), "stall file %d: '%s', not '%s'", k, got, want);
    }
}

/* ---- the start gate and the pace: two gates and a link with a delay, in which messages can be lost ---- */
static struct { int to; uint64_t at; uint8_t d[SSHD_SC_SYNC_SIZE]; } w_q[512];
static int w_n, w_delay, w_drop_kind, w_drop_left;
static uint64_t w_now;
static SshdGate w_g[2];
static uint32_t w_step[2];
static bool w_send(void *u, uint16_t type, const void *d, int len) {
    int from = (int)(intptr_t)u;
    if (type != SSHD_EV_SC_SYNC || len != SSHD_SC_SYNC_SIZE) return false;
    if (((const uint8_t *)d)[1] == w_drop_kind && w_drop_left > 0) return w_drop_left--, true;
    if (w_n < 512) w_q[w_n].to = !from, w_q[w_n].at = w_now + (uint64_t)w_delay, memcpy(w_q[w_n].d, d, SSHD_SC_SYNC_SIZE), w_n++;
    return true;
}
static void w_deliver(void) {
    for (int i = 0; i < w_n;) {
        if (w_q[i].at > w_now) { i++; continue; }
        int to = w_q[i].to;
        uint8_t d[SSHD_SC_SYNC_SIZE];
        memcpy(d, w_q[i].d, sizeof d);
        memmove(&w_q[i], &w_q[i + 1], (size_t)(--w_n - i) * sizeof w_q[0]);
        sshd_gate_on_event(&w_g[to], d, sizeof d, w_now);
    }
}
/* the host (leader) is at the first frame at t = 0, the guest `late` ms after; -1 = never. When each goes on; -1 = not by 10 s. */
static void gate_run(int delay, int late, int drop_kind, int drops, int *host_at, int *guest_at) {
    w_n = 0, w_delay = delay, w_drop_kind = drop_kind, w_drop_left = drops, w_now = 1000;
    for (int i = 0; i < 2; i++) sshd_gate_init(&w_g[i], w_send, (void *)(intptr_t)i);
    *host_at = *guest_at = -1;
    sshd_gate_begin(&w_g[0], 7, 99, w_step[0], true, w_now);
    for (int t = 0; t < 10000; t += 5, w_now += 5) {
        if (t == (late / 5) * 5 && late >= 0) sshd_gate_begin(&w_g[1], 0x80000001u, 99, w_step[1], false, w_now);   /* (both games began it by themselves: their own serials) */
        w_deliver();
        if (*host_at < 0 && !sshd_gate_hold(&w_g[0], false, w_now)) *host_at = t;
        if (late >= 0 && t >= late && *guest_at < 0 && !sshd_gate_hold(&w_g[1], false, w_now)) *guest_at = t;
    }
}
static void gate_tests(void) {
    int h, g;
    gate_run(30, 700, 0, 0, &h, &g);
    CHECK(h >= 700 && h < SSHD_SC_GATE_MS && g >= 700 && abs(h - g) <= 20 && w_g[0].n_together == 1 && w_g[1].n_together == 1, "gate, partner 0.7 s later: both go on together (%d %d)", h, g);
    gate_run(30, 2150, 0, 0, &h, &g);
    CHECK(h == SSHD_SC_GATE_MS && g >= 2150 && g < 2350, "gate, partner 2.15 s later: the leader does not wait that long, the late one is let go at once (%d %d)", h, g);
    gate_run(5, 0, 0, 0, &h, &g);
    CHECK(h >= 0 && h < 100 && abs(h - g) <= 10, "gate, both there: a moment only (%d %d)", h, g);
    for (int kind = SSHD_SCG_HERE; kind <= SSHD_SCG_GO; kind++) {
        gate_run(30, 500, kind, 1, &h, &g);
        CHECK(h >= 0 && h < 1400 && g >= 0 && g < 1400 && abs(h - g) <= 250, "gate, one message of kind %d lost: still together (%d %d)", kind, h, g);
    }
    gate_run(30, -1, 0, 0, &h, &g);
    CHECK(h == SSHD_SC_GATE_MS && w_g[0].n_timed_out == 1, "gate, the partner never reports: the leader goes on after %d ms (%d)", SSHD_SC_GATE_MS, h);
    for (int kind = SSHD_SCG_HERE; kind <= SSHD_SCG_GO; kind++) {
        /* both games began it by themselves, both "lead", both arrive at once: the messages cross, one is lost; the host says GO */
        gate_run(80, 0, kind, 1, &h, &g);
        CHECK(h >= 0 && h < 700 && g >= 0 && g < 700 && abs(h - g) <= 250 && w_g[0].n_together == 1 && w_g[1].n_together == 1,
              "gate, both began it, crossed, one of kind %d lost: together (%d %d)", kind, h, g);
    }
    w_step[0] = 3, w_step[1] = 4;
    gate_run(30, 0, 0, 0, &h, &g);
    CHECK(w_g[0].n_together == 0, "gate, another story step: no GO (%d %d)", h, g);
    w_step[0] = w_step[1] = 0;
    gate_run(30, 500, SSHD_SCG_GO, 1000, &h, &g);
    CHECK(h >= 0 && h < 1000 && g == 500 + SSHD_SC_GATE_FOLLOW_MS, "gate, every GO lost: the follower goes on all the same (%d %d)", h, g);
    gate_run(30, 6000, 0, 0, &h, &g);
    CHECK(h == SSHD_SC_GATE_MS && g >= 6000 && g < 6200, "gate, a partner 6 s late: the leader has gone on, the late one is let go at once (%d %d)", h, g);
    w_now = 1000, sshd_gate_init(&w_g[0], w_send, (void *)0), sshd_gate_begin(&w_g[0], 1, 2, 0, true, w_now);
    CHECK(!sshd_gate_hold(&w_g[0], true, w_now) && w_g[0].n_given_up == 1, "gate, partner gone or elsewhere: no wait");
    {   /* a HERE heard long before I am there says nothing about now */
        uint8_t here[SSHD_SC_SYNC_SIZE] = {1, SSHD_SCG_HERE};
        here[8] = 2;
        w_now = 1000, sshd_gate_init(&w_g[0], w_send, (void *)0), sshd_gate_on_event(&w_g[0], here, sizeof here, w_now);
        sshd_gate_begin(&w_g[0], 1, 2, 0, true, w_now + 5000);
        CHECK(!w_g[0].here, "gate, an old HERE does not count");
        sshd_gate_begin(&w_g[0], 1, 2, 0, true, w_now + 200);
        CHECK(w_g[0].here, "gate, a fresh one does");
    }

    /* the pace: the host draws 60 frames a second, the guest 58, 53 or 40 */
    for (int fps = 58; fps >= 40; fps -= fps == 58 ? 5 : 13) {
        gate_run(30, 0, 0, 0, &h, &g);
        CHECK(!w_g[0].pace && !w_g[1].pace, "pace: off after init");
        if (fps == 58) {   /* the default: the one ahead is not braked and says nothing */
            uint32_t ms = 0;
            for (uint32_t fr = 1; fr <= 600; fr++, w_now += 16) w_deliver(), ms += sshd_gate_pace(&w_g[0], fr, w_now);
            CHECK(ms == 0, "pace, default: never sleeps (%u)", ms);
        }
        w_g[0].pace = w_g[1].pace = true;
        double next[2] = {0, 0};
        uint32_t f[2] = {0, 0}, slept = 0, most = 0;
        for (int t = 0; t < 30000; t++, w_now++) {
            w_deliver();
            for (int i = 0; i < 2; i++) if (t >= next[i]) {
                uint32_t ms = sshd_gate_pace(&w_g[i], ++f[i], w_now);
                next[i] += 1000.0 / (i ? fps : 60) + ms;
                if (!i) slept += ms, most = ms > most ? ms : most;
            }
        }
        int apart = (int)f[0] - (int)f[1];
        CHECK(most <= SSHD_SC_PACE_STEP_MS && slept <= SSHD_SC_PACE_TOTAL_MS, "pace, partner %d fps: within the limits (%u ms a frame, %u ms in all)", fps, most, slept);
        if (fps == 40) CHECK(slept == 0 && w_g[0].p_fps >= 38 && w_g[0].p_fps <= 42, "pace, partner %d fps: not braked for (%u ms slept, seen %u)", fps, slept, w_g[0].p_fps);
        else CHECK(slept > 0 && apart < (60 - fps) * 30, "pace, partner %d fps: the gap grows less (%d frames after 30 s, %u ms slept)", fps, apart, slept);
    }
}

/* never into or from another room, and a way out of a followed scene that never ends */
static void room_tests(void) {
    CHECK(sshd_sc_room_code(10) == 11 && sshd_sc_room_code(0) == 1 && sshd_sc_room_code(-1) == 255 && sshd_sc_room_code(63) == 255, "room codes");
    CHECK(sshd_sc_room_ok(11, 10) && !sshd_sc_room_ok(11, 5), "the leader's room only");
    CHECK(sshd_sc_room_ok(0, 5) && !sshd_sc_room_ok(255, 5) && !sshd_sc_room_ok(11, -1), "an older leader: as before; an unknown room on either side: no join");
    CHECK(!sshd_sc_owner_room_ok(true, true, 11, 5) && !sshd_sc_owner_room_ok(true, true, 11, -1), "a speaker elsewhere must be known to stand in the leader's room (the sword spirit)");
    CHECK(sshd_sc_owner_room_ok(true, true, 11, 10) && sshd_sc_owner_room_ok(true, false, 11, -1), "a speaker in the room, or where the leader stood");
    CHECK(!sshd_sc_owner_room_ok(false, true, 11, 5) && sshd_sc_owner_room_ok(false, true, 11, -1) && sshd_sc_owner_room_ok(true, true, 0, 5), "other scenes: only a known other room refuses");

    reset(), settle();   /* the guest is outside the leader's room: not brought, free; walks in while it runs: joins */
    g[0].room = 11, g[1].room = 6;
    g_scene_boxes = 3;
    begin_scene(&g[0], "SF_start", 3);
    run(3000);
    CHECK(!g[1].starts && !g[1].in_event && !g[1].dimmed && g[1].notices[SSHD_SCN_FAR] == 1, "another room: left free (starts %d, dimmed %d, lines %d)", g[1].starts, g[1].dimmed, g[1].notices[SSHD_SCN_FAR]);
    g[1].room = 11;
    run(3000);
    CHECK(g[1].starts == 1, "in the room while it still runs: joins (%d)", g[1].starts);

    reset(), settle();   /* same room: joins as before */
    g[0].room = g[1].room = 11;
    begin_scene(&g[0], "talk", 3);
    run(2000);
    CHECK(g[1].starts == 1, "same room: joins (%d)", g[1].starts);

    reset(), settle();   /* the follower's scene never ends: finished after the limit, not before */
    g_scene_boxes = 0;
    g[1].hang = 1;
    begin_scene(&g[0], "D100_SWHIT", 0);
    run(1000);
    CHECK(g[1].in_event && g[1].s.state == SSHD_SCS_FOLLOW, "the guest follows (state %d)", g[1].s.state);
    run(SSHD_SC_STUCK_MS - 3000);
    CHECK(!g[1].finishes && g[1].in_event, "not before the limit (%d)", g[1].finishes);
    run(6000);
    CHECK(g[1].finishes == 1 && !g[1].in_event && !g[0].finishes, "finished once on the follower only (%d, %d)", g[1].finishes, g[0].finishes);

    reset(), settle();   /* a leader gone in the middle: the way out too */
    g[1].hang = 1;
    begin_scene(&g[0], "film", 0);
    run(1000);
    g_link = false;
    run(SSHD_SC_STUCK_MS + 3000);
    CHECK(g[1].finishes == 1, "partner gone: finished (%d)", g[1].finishes);
    g_link = true;

    reset(), settle();   /* my game goes on from the followed scene into one of its own: that one is never finished */
    g_scene_boxes = 0;
    g[1].hang = 1;
    begin_scene(&g[0], "talk", 0);
    run(1000);
    snprintf(g[1].scene, sizeof g[1].scene, "%s", "my_own_film");
    run(2 * SSHD_SC_STUCK_MS);
    CHECK(!g[1].finishes, "another scene than the one followed: never (%d)", g[1].finishes);

    reset(), settle();   /* a long film both still run: nothing */
    g_scene_boxes = 0;
    g[0].hang = 1;
    begin_scene(&g[0], "film", 0);
    run(1000);
    g[1].hang = 1;
    run(3 * SSHD_SC_STUCK_MS);
    CHECK(!g[0].finishes && !g[1].finishes, "the leader still in it: never (%d, %d)", g[0].finishes, g[1].finishes);
    g_scene_boxes = 6;
}

/* an actor's own scene is not joined, and a followed scene that does not get on is finished within seconds (the wall eye) */
static void eye_tests(void) {
    static const char *own[] = {"dAcEEye_c_chanceDown", "dAcEremly_c_nightRemly", "dAcBvd_c_OpeingDEMO", "dAcBvd_c_DeadDEMO", "ECaptain_c_Opening", "ECaptain_c_OpeningType2",
                                "ECaptain_c_sword1", "ECaptain_c_sword1Type2", "ECaptain_c_sword2", "ECaptain_c_sword2Type2", "ECaptain_c_dead", "ECaptain_c_deadType2",
                                "ELizarufos_c_opening", "EPh_c_surfacing"};
    for (size_t i = 0; i < sizeof own / sizeof *own; i++) CHECK(sshd_sc_prop(own[i], 351), "%s is the actor's own", own[i]);
    static const char *shared[] = {"EyeDown", "D101IronFence", "SynchroFence", "D100_SWHIT", "D100WaterR04_2"};
    for (size_t i = 0; i < sizeof shared / sizeof *shared; i++) CHECK(!sshd_sc_prop(shared[i], 0), "%s is for both", shared[i]);

    reset(), settle();   /* a partner that says it all the same: the guest is not fetched, moved or dimmed, and nothing is said */
    g_scene_boxes = 0;
    g[0].hang = 1;
    begin_scene(&g[0], "dAcEEye_c_chanceDown", 0);
    run(4000);
    CHECK(!g[1].starts && !g[1].in_event && !g[1].dimmed, "the eye's scene is not joined (starts %d, dimmed %d)", g[1].starts, g[1].dimmed);

    reset(), settle();   /* nothing to get on with: finished within 12 s of the leader's end (it ends after 0.5 s) */
    g_scene_boxes = 0;
    g[1].hang = 1;
    begin_scene(&g[0], "stuck", 0);
    run(6000);
    CHECK(g[1].in_event && !g[1].finishes, "not at once (%d)", g[1].finishes);
    run(6500);
    CHECK(g[1].finishes == 1 && !g[1].in_event, "finished within seconds (%d)", g[1].finishes);

    reset(), settle();   /* a menu opened meanwhile stops the clock, it does not start it again */
    g[1].hang = 1;
    begin_scene(&g[0], "stuck", 0);
    run(6500);
    g[1].paused = true;
    run(30000);
    CHECK(!g[1].finishes, "not while the menu is open (%d)", g[1].finishes);
    g[1].paused = false;
    run(4000);
    CHECK(g[1].finishes == 1, "soon after the menu (%d)", g[1].finishes);

    reset(), settle();   /* a slower follower in a long film: a new cut every 15 s for 100 s; then it stands */
    g[1].hang = 1, g[1].film = 1, g[1].cut_every = 15000;
    begin_scene(&g[0], "film", 0);
    run(100000);
    CHECK(!g[1].finishes && g[1].in_event, "a film that gets on is left alone (%d)", g[1].finishes);
    g[1].cut_every = 0;
    run(25000);
    CHECK(g[1].finishes == 1, "a film that stands is finished (%d)", g[1].finishes);

    reset(), settle();   /* a text box left open for its player: never */
    g_scene_boxes = 1;
    begin_scene(&g[0], "talk", 1);
    run(1500);
    g[0].in_event = false, g[0].box_open = false;
    run(60000);
    CHECK(!g[1].finishes, "an open text box is the player's (%d, open %d)", g[1].finishes, g[1].box_open);
    g_scene_boxes = 6;
}

/* a scene of my own game whose actor has gone is finished, whoever leads; one with its actor, a box or cuts is not (SF_start) */
static void orphan_tests(void) {
    g_scene_boxes = 0;
    reset(), settle();   /* I lead: the partner's kill takes my Stalfos in the middle of my intro */
    g[1].hang = 1;
    g[0].other_layer = 0, g[0].stage[1] = '1';   /* (the partner in another stage: it is mine alone) */
    begin_scene(&g[1], "SF_start", 0);
    run(30000);
    CHECK(g[1].s.state == SSHD_SCS_LEAD && !g[1].finishes, "its actor is there: left alone, however long (state %d, %d)", g[1].s.state, g[1].finishes);
    g[1].orphan = 1;
    run(SSHD_SC_STUCK_MS - 1000);
    CHECK(!g[1].finishes, "not at once (%d)", g[1].finishes);
    run(2000);
    CHECK(g[1].finishes == 1 && !g[1].in_event, "actor gone, nothing happens: finished (%d)", g[1].finishes);

    reset(), settle();   /* both in it, the state 'each plays their own': the same */
    g[1].hang = 1, g[1].orphan = 1, g[0].lacks_owner = 1;
    begin_scene(&g[1], "SF_start", 0);
    run(500);
    begin_scene(&g[0], "TboxShow", 0);
    g[0].hang = 1;
    run(1000);
    CHECK(g[1].s.state == SSHD_SCS_ALONE, "each plays their own (state %d)", g[1].s.state);
    run(SSHD_SC_STUCK_MS + 1000);
    CHECK(g[1].finishes == 1 && !g[0].finishes, "alone (state %d): finished (%d), the partner's not (%d)", g[1].s.state, g[1].finishes, g[0].finishes);

    reset(), settle();   /* no actor, but the film goes on or a box waits: a real scene */
    g[1].hang = 1, g[1].orphan = 1, g[1].film = 1, g[1].cut_every = 6000;
    begin_scene(&g[1], "film", 0);
    run(90000);
    CHECK(!g[1].finishes, "cuts: left alone (%d)", g[1].finishes);
    g[1].cut_every = 0;   /* one long shot: longer than for a followed film */
    run(SSHD_SC_STUCK_FILM_MS + 5000);
    CHECK(!g[1].finishes, "a long shot: left alone (%d)", g[1].finishes);
    run(SSHD_SC_ORPHAN_FILM_MS - SSHD_SC_STUCK_FILM_MS);
    CHECK(g[1].finishes == 1, "a film that stands: finished (%d)", g[1].finishes);
    reset(), settle();
    g[1].orphan = 1;
    g_scene_boxes = 1;
    begin_scene(&g[1], "talk", 1);
    run(60000);
    CHECK(!g[1].finishes && g[1].box_open, "an open box: left alone (%d)", g[1].finishes);
    g_scene_boxes = 6;
}

/* scenes a player has finished (finished it, the partner began the same one right after, and the first was put back into it) */
static void test_seen(void) {
    static const char *films[] = {"ZeldaMeet2", "DefaultTalk"};
    for (int f = 0; f < 2; f++)
        for (int first = 0; first < 2; first++) {
            Game *a = &g[first], *b = &g[!first];
            reset(); settle(); g_scene_boxes = 2;
            b->can_start_scene = 0, b->busy = 1;   /* (the other could not come along) */
            begin_scene(a, films[f], 2);
            play(first, 800, 20000);
            CHECK(!a->in_event && !b->in_event, "seen: the first one is through");
            SshdSceneDesc d = desc_of(a);
            d.step = a->step;
            CHECK(sshd_sc_seen_add(&a->s, &d) && !sshd_sc_seen_add(&a->s, &d), "seen: noted once");
            run(12000);
            b->can_start_scene = 1, b->busy = 0;
            const int led = a->starts, later = b->starts;
            begin_scene(b, films[f], 2);
            const uint64_t t0 = g_now;
            for (int t = 0; t < 20000 && b->in_event; t += FRAME) { if (t / 800 != (t - FRAME) / 800) b->want_press = 1; frame(); CHECK(!a->in_event && !a->dimmed, "seen: never brought back"); }
            CHECK(a->starts == led && b->starts == later && !b->in_event, "seen: %s, player %d is left alone, the other gets through", films[f], first + 1);
            CHECK(b->ended_at - t0 < 6000, "seen: and is not held (%d ms)", (int)(b->ended_at - t0));
            if (f == 0) CHECK(!a->notices[SSHD_SCN_JOINING] && !a->notices[SSHD_SCN_ASK] && a->notices[SSHD_SCN_SEEN] == 1, "seen: a film: no line, no offer (%d %d %d)", a->notices[SSHD_SCN_JOINING], a->notices[SSHD_SCN_ASK], a->notices[SSHD_SCN_SEEN]);
            else {   /* a talk heard already is offered; the button still joins */
                CHECK(a->notices[SSHD_SCN_ASK] == 1, "seen: a talk is offered (%d)", a->notices[SSHD_SCN_ASK]);
                run(8000);
                begin_scene(b, films[f], 2);
                run(500);
                a->want_join = 1;
                run(2500);
                CHECK(a->starts == led + 1, "seen: the offer still works (%d)", a->starts - led);
                /* the same person at a later step of the story says something new: brought as ever */
                play(!first, 800, 20000);
                run(8000);
                a->step = b->step = 4;
                begin_scene(b, films[f], 2);
                run(2500);
                CHECK(a->starts == led + 2, "seen: a later talk brings the partner (%d)", a->starts - led);
            }
            g_scene_boxes = 6;
        }
    /* what is the same scene: another owner is another place; the same person on another layer is the same; a film at any step */
    static SshdScenes s;
    sshd_scenes_init(&s, NULL, NULL, true);
    SshdSceneDesc d, e;
    memset(&d, 0, sizeof d);
    memcpy(d.stage, "F100", 5), memcpy(d.name, "JMAP", 5), d.owner = 5, d.owner2 = 9, d.step = 7;
    CHECK(sshd_sc_seen_add(&s, &d) && sshd_sc_seen(&s, &d), "seen: itself");
    e = d, e.owner = 6, e.owner2 = 10;
    CHECK(!sshd_sc_seen(&s, &e), "seen: another place's film is a new one");
    e = d, e.owner = 6;
    CHECK(sshd_sc_seen(&s, &e), "seen: the same on another layer");
    e = d, e.step = 8;
    CHECK(sshd_sc_seen(&s, &e), "seen: a film at a later step");
    e = d, e.stage[1] = '2';
    CHECK(!sshd_sc_seen(&s, &e), "seen: another stage");
    /* the note beside the save */
    char line[200];
    uint64_t mark = 0;
    SshdSeen q;
    CHECK(sshd_sc_seen_print(line, sizeof line, 0xfedcba9876543210ull, &s.seen[0]) < 200 && sshd_sc_seen_parse(line, &mark, &q) && mark == 0xfedcba9876543210ull && !memcmp(&q, &s.seen[0], sizeof q), "seen: the note reads back");
    static const char *bad[] = {"", "\n", "12 F100", "zz F100 0 0 0 0 0 JMAP", "1 F100 0 5 9 2 7 JMAP", "1 F100 0 5 9 0 999 JMAP", "1 F100 0 5 9 0 7"};
    for (int i = 0; i < 7; i++) CHECK(!sshd_sc_seen_parse(bad[i], &mark, &q), "seen: bad line %d", i);
    /* a long game: the list never overflows, the newest stay */
    for (int i = 0; i < 2000; i++) d.toolid = i, sshd_sc_seen_add(&s, &d);
    CHECK(sshd_sc_seen(&s, &d) && (d.toolid = 1999 - SSHD_SC_SEEN_MAX + 1, sshd_sc_seen(&s, &d)) && (d.toolid = 5, !sshd_sc_seen(&s, &d)), "seen: the newest %d stay", SSHD_SC_SEEN_MAX);
    /* a player's own errands bring nobody; the story scenes still do */
    static const char *own[] = {"DefaultGetItem", "BottleSwingGet", "KyuiElderPostGetItem", "SceneChange", "DiveSceneChange2", "RideDemo", "DayTime", "BedStart", "TerryShopEnter", "BuyTerryShopItem",
                                "SalesShopItemEvent", "AfterShopping", "BlendMedicine", "FairyRecover", "ChestFail", "ReturnSkyloft", "fays_allert", "Message"};
    for (size_t i = 0; i < sizeof own / sizeof *own; i++) CHECK(sshd_sc_prop(own[i], 0), "%s is one player's own", own[i]);
    static const char *shared[] = {"JMAP", "KyuiElderTalk", "BC_wakidasi", "Kyui3Help", "Kyui3Fall", "F100Girahimu", "F101Intro", "OracleInSiren", "GoddessCube", "F101_GoddessCube", "F101_SWHIT", "D100Intro", "DefaultTalk", "talk_sword_sprit"};
    for (size_t i = 0; i < sizeof shared / sizeof *shared; i++) CHECK(!sshd_sc_prop(shared[i], 0), "%s is for both", shared[i]);
}

/* both at a question in box 3 of 6, the follower held */
static void at_question(int boxes) {
    reset(); settle(); g_scene_boxes = boxes, g[0].choice_at = g[1].choice_at = 2;
    begin_scene(&g[0], "talk_q", boxes);
    for (int k = 0; k < 2; k++) { run(1200); g[0].want_press = 1; }
    run(1500);
    CHECK(g[0].box_index == 2 && g[1].box_index == 2 && g[0].box_open && g[1].box_open, "both at the question (%d %d)", g[0].box_index, g[1].box_index);
}
static void leader_answers(int reply) {
    g[0].want_aim = reply, g[0].want_press = 1;
    frame();
}
/* the follower is free within `ms`: nothing held, nothing pressed for them, and their own aim and press answer */
static void answers_self(const char *why, int ms) {
    run(ms);
    CHECK(g[1].box_index == 2 && g[1].box_open && !g[1].held, "%s: released, still at the question (box %d, held %d frames)", why, g[1].box_index, g[1].held);
    int dim = g[1].dimmed;
    run(2000);
    CHECK(g[1].box_index == 2 && !g[1].held && g[1].dimmed == dim, "%s: stays released, not dimmed, nothing pressed (%d %d %d)", why, g[1].box_index, g[1].held, g[1].dimmed - dim);
    g[1].want_aim = 1, g[1].want_press = 1;
    frame();
    CHECK(g[1].answered == 1 && g[1].box_index == 3, "%s: the follower answers themself (%d %d)", why, g[1].answered, g[1].box_index);
}
static void question_tests(void) {
    /* the answers are lost: the leader goes on */
    at_question(6);
    g[0].drop_answers = 1;
    leader_answers(2);
    run(1200);
    CHECK(g[1].box_index == 2 && g[1].held, "not before 1.5 s past it");
    answers_self("answers lost", 1000);
    play(1, 1500, 30000);
    CHECK(!g[0].in_event && !g[1].in_event, "answers lost: both finish (%d %d)", g[0].box_index, g[1].box_index);
    /* the leader's scene ends at the question, the answer lost */
    at_question(3);
    g[0].drop_answers = 1;
    leader_answers(2);
    answers_self("leader's scene over", 2500);
    /* the leader is not heard any more */
    at_question(6);
    g_mute = true;
    answers_self("leader silent", 5000);
    /* the leader's scene ends at the question, the answer heard: taken all the same */
    at_question(3);
    leader_answers(2);
    run(3000);
    CHECK(g[1].answered == 2 && g[1].box_index == 3, "last box: the reply is taken (%d %d)", g[1].answered, g[1].box_index);
    /* a follower that hears late, when the leader is boxes further, finds the reply for its box */
    at_question(8);
    g_link = true, g_delay = 1200;
    leader_answers(2);
    for (int k = 0; k < 3; k++) { run(700); g[0].want_press = 1; }
    run(6000);
    CHECK(g[1].answered == 2 && g[1].box_index >= 3, "late: the reply of that box (%d %d, leader %d)", g[1].answered, g[1].box_index, g[0].box_index);
    /* more questions than are kept: the newest are there */
    reset(); settle(); g_scene_boxes = 12;
    begin_scene(&g[0], "talk_q", 12);
    for (int k = 0; k < 11; k++) {
        run(900);
        g[0].choice_at = g[1].choice_at = g[0].box_index;
        g[0].choice = g[0].box_open, g[1].choice = g[1].box_open && g[1].box_index == g[0].box_index;
        g[0].want_aim = 1 + k % 2, g[0].want_press = 1;
        run(1200);
        CHECK(g[1].box_index == g[0].box_index && g[1].answered == g[0].answered, "question %d: same (%d %d, box %d %d)", k, g[0].answered, g[1].answered, g[0].box_index, g[1].box_index);
    }
    /* a press made for the follower does nothing: the buttons come back after 3 s, at a question and at any other box */
    at_question(6);
    g[1].deaf = 1;
    leader_answers(2);
    run(2500);
    CHECK(g[1].box_index == 2 && g[1].held, "held while the press is tried");
    run(1500);
    CHECK(!g[1].held, "question: released after 3 s of pressing (%d)", g[1].held);
    g[1].want_press = 1;
    frame();
    CHECK(g[1].box_index == 3, "and the follower's own press goes through (%d)", g[1].box_index);
    reset(); settle(); g_scene_boxes = 6;
    begin_scene(&g[0], "talk_a", 6);
    g[1].deaf = 1;
    run(1500);
    g[0].want_press = 1;
    run(4500);
    CHECK(g[1].box_index == 0 && g[1].box_open && !g[1].held, "plain box: released (%d %d)", g[1].box_index, g[1].held);
    g[1].want_press = 1;
    frame();
    CHECK(g[1].box_index == 1, "plain box: the follower's own press goes through (%d)", g[1].box_index);
    g_scene_boxes = 6;
}

int main(int argc, char **argv) {
    test_seen();
    eye_tests();
    orphan_tests();
    test_stall_files(argc > 1 ? argv[1] : "stall_scratch");
    test_put();
    srand(7);
    CHECK(sshd_sc_knots(1, 6, false) == 7 && sshd_sc_knots(7, 0, false) == 7, "a knot cut by one falls for the other and never comes back");
    CHECK(sshd_sc_knots(1, 15, true) == 1, "nothing changes while an event runs");
    CHECK(sshd_sc_entry("ShortDiveStart", false) && sshd_sc_entry("DefaultStart", false) && sshd_sc_entry("TitleStart", false), "Link's own entry into an area is no scene to join");
    CHECK(!sshd_sc_entry("FightStart", true) && !sshd_sc_entry("Oracle", false) && !sshd_sc_entry("STB", false) && !sshd_sc_entry("BirdTrapBroken", true) && !sshd_sc_entry("", false), "real scenes stay");
    /* doors, gates, chests and item poses are nobody's scene (the shutter of D100, the partner read "press + to join") */
    CHECK(sshd_sc_prop("Shutter", 202) && sshd_sc_prop("Fence", 202) && sshd_sc_prop("Shutter", 0) && sshd_sc_prop("Fence", 0), "a shutter and its bars");
    CHECK(sshd_sc_prop("DoorPullInGameCamera", 0) && sshd_sc_prop("DoorPushInGameCamera", 205) && sshd_sc_prop("eDoorOpen", 0), "doors by name");
    CHECK(sshd_sc_prop("x", 34) && sshd_sc_prop("x", 35) && sshd_sc_prop("x", 156) && sshd_sc_prop("x", 203) && sshd_sc_prop("x", 204) && sshd_sc_prop("x", 488), "doors and chests by their actor");
    CHECK(!sshd_sc_prop("GetUp", 0) && sshd_sc_prop("Get", 0), "getting up is a scene, holding an item up is not");
    CHECK(sshd_sc_prop("GetGenkiItem", 0) && sshd_sc_prop("ultGetEvent", 0) && sshd_sc_prop("tOpenBox", 0) && sshd_sc_prop("sureBoxOpen", 0), "chests and items held up");
    CHECK(sshd_sc_prop("ItemGetDefaultTBox", 0) && sshd_sc_prop("ItemGetGorgeousTBox", 0) && sshd_sc_prop("ItemGetGorgeous", 0), "the item held up out of a chest (the event after the chest's own)");
    CHECK(!sshd_sc_prop("STB", 0) && !sshd_sc_prop("BirdTrapBroken", 0) && !sshd_sc_prop("ZeldaMeet2", 223) && !sshd_sc_prop("D100_SWHIT", 0) && !sshd_sc_prop("GoddessGateOpen", 0), "scenes stay");
    CHECK(sshd_sc_fell(-20.0f, -400.0f) && !sshd_sc_fell(-20.0f, -20.0f) && !sshd_sc_fell(100.0f, -60.0f), "no ground at the partner's place");
    /* who may be brought: walking yes; hands full, in the air, pushing, rolling no */
    CHECK(sshd_sc_link_free(0, 0x90081185u, 0) && sshd_sc_link_free(3, 0x80000001u, 0), "standing and walking are free");
    CHECK(!sshd_sc_link_free(3, 0x80000001u, 0x2000001000ull), "something in the hands");
    CHECK(!sshd_sc_link_free(3, 0x80000003u, 0), "in the air");
    static const uint32_t busy_acts[] = {0x41, 0x42, 0x43, 0x44, 0x6a, 0x6b, 0x6c, 0x8a, 0x30};
    for (int i = 0; i < 9; i++) CHECK(!sshd_sc_link_free(busy_acts[i], 0x80000001u, 0), "action %#x is busy", busy_acts[i]);
    /* no order of the partner's last words leaves anybody standing: "waiting", "gone on", "scene over", "left", all 24 orders in one frame, both roles; then
     * one press of my own and silence */
    for (int rr = 0; rr < 4; rr++)
        for (int p = 0; p < 256; p++) {
            int role = rr & 1, early = rr >> 1;   /* early: I press while the partner is still coming, then its words arrive */
            int o[4] = {p & 3, p >> 2 & 3, p >> 4 & 3, p >> 6 & 3};
            if ((1 << o[0] | 1 << o[1] | 1 << o[2] | 1 << o[3]) != 15) continue;
            reset(); settle(); g_scene_boxes = 3;
            begin_scene(&g[0], "talk_a", 3);
            run(2000);
            Game *me = &g[role];
            int at = me->box_index;
            g_mute = true;
            if (early) me->s.p_flags = SSHD_SCF_JOINED, me->s.p_waited = 0, me->s.p_press = 0, me->want_press = 1, frame();   /* (the partner not yet at this box) */
            static const uint8_t fl[4] = {SSHD_SCF_JOINED | SSHD_SCF_WAITING, SSHD_SCF_JOINED, SSHD_SCF_ENDED, SSHD_SCF_DECLINED};
            for (int k = 0; k < 4; k++) {
                uint8_t b[SSHD_SC_STATE_SIZE] = {1, fl[o[k]], 0};
                uint16_t box = (uint16_t)(at + 1), press = o[k] == 1 || o[k] == 2 ? box : 0;
                memcpy(b + 4, &me->s.serial, 4), memcpy(b + 8, &box, 2), memcpy(b + 10, &press, 2);
                sshd_scenes_on_event(&me->s, SSHD_EV_SC_STATE, b, sizeof b, g_now);
            }
            if (!early) me->want_press = 1;
            run(SSHD_SC_WAIT_MS + 1500);
            CHECK(me->box_index > at || !me->in_event, "role %d early %d, order %d%d%d%d: one press moves me on (box %d of %d)", role, early, o[0], o[1], o[2], o[3], me->box_index, at);
            g_scene_boxes = 6;
        }
    /* the last box, the other one presses, and its "waiting" and "gone on" arrive in one frame (seen on two devices: the leader stood for 2 minutes) */
    for (int who = 0; who < 2; who++) {
        reset(); settle(); g_scene_boxes = 3;
        begin_scene(&g[0], "talk_a", 3);
        run(2000);
        g_batch = 20;
        for (int k = 0; k < 6; k++) { g[who].want_press = 1; run(2000); }
        CHECK(!g[0].in_event && !g[1].in_event, "batched line, player %d presses alone: both get through the last box (%d %d, boxes %d %d)", who + 1, g[0].in_event, g[1].in_event, g[0].box_index, g[1].box_index);
        g_scene_boxes = 6;
    }
    /* 1. a talk: the follower starts within a second and every box advances together, whoever presses */
    for (int who = 0; who < 2; who++) {
        reset(); settle(); g_jitter = 40;
        begin_scene(&g[0], "talk_a", 6);
        int worst = play(who, 1200, 60000);
        CHECK(g[1].starts == 1, "the follower starts once (%d)", g[1].starts);
        CHECK(g[1].started_at - g[0].started_at <= 1000, "follower within a second (%d ms)", (int)(g[1].started_at - g[0].started_at));
        CHECK(!g[0].in_event && !g[1].in_event && g[0].box_index == 6 && g[1].box_index == 6, "both finished (%d %d)", g[0].box_index, g[1].box_index);
        CHECK(worst <= 1, "never more than a box apart (%d)", worst);
        CHECK(box_skew() <= 700, "boxes open together (%d ms)", box_skew());
        printf("  talk, player %d presses: follower after %d ms, worst skew %d ms\n", who + 1, (int)(g[1].started_at - g[0].started_at), box_skew());
    }
    /* 2. with a third of the messages lost */
    reset(); settle(); g_loss = 33; g_jitter = 100;
    begin_scene(&g[0], "talk_a", 6);
    g_link = true;
    play(0, 1500, 120000);
    CHECK(!g[0].in_event && g[0].box_index == 6, "lossy line: the leader finishes (%d)", g[0].box_index);
    CHECK(!g[1].in_event, "lossy line: nobody is left in a scene");
    /* 3. a follower that cannot start: the leader is free after the join time, and is told nothing that stops them */
    reset(); settle(); g[1].can_start_scene = 0;
    begin_scene(&g[0], "talk_a", 6);
    play(0, 1000, 60000);
    CHECK(!g[0].in_event && g[0].box_index == 6, "leader finishes alone (%d)", g[0].box_index);
    CHECK(g[0].ended_at - g[0].started_at < SSHD_SC_JOIN_MS + 6 * 1500 + 2000, "and not much later (%d ms)", (int)(g[0].ended_at - g[0].started_at));
    CHECK(g[1].notices[SSHD_SCN_FAILED] == 1, "the follower is told");
    /* 4. late join: the follower is 8 boxes behind; it runs dimmed to the leader and both go on together */
    reset(); settle(); g_scene_boxes = 20;
    g[1].paused = true;
    begin_scene(&g[0], "talk_a", 20);
    for (int k = 0; k < 8; k++) { run(1000); g[0].want_press = 1; }
    run(6000);
    CHECK(g[0].box_index >= 8, "a paused partner does not hold the leader (%d)", g[0].box_index);
    g[1].paused = false;
    run(1500);
    int lead_at = g[0].box_index;
    for (int t = 0; t < 8000; t += FRAME) frame();
    CHECK(g[1].dimmed > 0 || g[1].starts == 0, "the late one is dimmed while catching up");
    if (g[1].starts) CHECK(g[1].box_index >= lead_at, "it caught up (%d of %d)", g[1].box_index, lead_at);
    printf("  late join: leader at box %d, follower at %d after 8 s, dimmed %d frames, starts %d\n", lead_at, g[1].box_index, g[1].dimmed, g[1].starts);
    play(0, 1500, 120000);
    CHECK(!g[0].in_event && !g[1].in_event, "late join: both finish");
    g_scene_boxes = 6;
    /* 5. late join while the partner was only slow to start (not paused): catch up, then in step */
    reset(); settle(); g_delay = 1500; g_scene_boxes = 12;
    begin_scene(&g[0], "talk_a", 12);
    for (int k = 0; k < 3; k++) { run(1000); g[0].want_press = 1; }
    g_delay = 60;
    play(0, 1500, 120000);
    CHECK(!g[0].in_event && !g[1].in_event && g[1].box_index == 12, "slow line at the start: both finish (%d)", g[1].box_index);
    g_scene_boxes = 6;
    /* 6. disconnect in the middle: both go on with their own buttons at once */
    reset(); settle();
    begin_scene(&g[0], "talk_a", 6);
    play(0, 1500, 4000);
    g_link = false;
    int at0 = g[0].box_index, at1 = g[1].box_index;
    for (int t = 0, k = 0; t < 6000; t += FRAME, k += FRAME) { if (k >= 600) k = 0, g[0].want_press = 1, g[1].want_press = 1; frame(); }
    CHECK(g[0].box_index > at0 && g[1].box_index > at1 && !g[0].in_event && !g[1].in_event, "disconnected: both finish alone (%d %d)", g[0].box_index, g[1].box_index);
    CHECK(g[0].notices[SSHD_SCN_PARTNER_GONE] == 1, "and are told");
    g_link = true;
    /* 7. two different scenes at once: each plays its own, nobody waits */
    reset(); settle();
    begin_scene(&g[0], "talk_a", 6);
    begin_scene(&g[1], "talk_b", 6);
    for (int t = 0, k = 0; t < 12000; t += FRAME, k += FRAME) { if (k >= 700) k = 0, g[0].want_press = 1, g[1].want_press = 1; frame(); }
    CHECK(!g[0].in_event && !g[1].in_event && g[0].box_index == 6 && g[1].box_index == 6, "two scenes: both finish (%d %d)", g[0].box_index, g[1].box_index);
    CHECK(g[0].ended_at - g[0].started_at < 8000 && g[1].ended_at - g[1].started_at < 8000, "without waiting for each other (%d %d ms)", (int)(g[0].ended_at - g[0].started_at), (int)(g[1].ended_at - g[1].started_at));
    CHECK(!g[0].starts && !g[1].starts, "and neither starts the other's");
    /* 8. both start the same one at the same moment: in step, one leader */
    reset(); settle();
    begin_scene(&g[0], "talk_a", 6);
    begin_scene(&g[1], "talk_a", 6);
    int w = play(1, 1200, 60000);
    CHECK(!g[0].in_event && !g[1].in_event && g[0].box_index == 6 && g[1].box_index == 6, "same scene twice: both finish (%d %d)", g[0].box_index, g[1].box_index);
    CHECK(w <= 1 && box_skew() <= 700, "in step (%d boxes, %d ms)", w, box_skew());
    CHECK((g[0].s.n_led + g[1].s.n_led) == 2 && !g[0].starts && !g[1].starts, "nothing started twice");
    /* 9. skip: one asks - nothing; the other agrees - both skip */
    reset(); settle(); g_scene_boxes = 20;
    begin_scene(&g[0], "cut_a", 20);
    run(3000);
    g[0].want_skip = 1;
    run(3000);
    CHECK(g[0].in_event && g[1].in_event, "one asking does not skip");
    CHECK(g[1].notices[SSHD_SCN_SKIP_ASKED] == 1, "the other is asked (%d)", g[1].notices[SSHD_SCN_SKIP_ASKED]);
    g[1].want_skip = 1;
    run(2000);
    CHECK(!g[0].in_event && !g[1].in_event && g[0].skipped && g[1].skipped, "both agreed: both skip");
    /* 9b. only the leader asks: it goes through for both after 10 s; only the follower asking never does */
    reset(); settle(); g_scene_boxes = 30;
    begin_scene(&g[0], "cut_b", 30);
    run(3000);
    g[0].want_skip = 1;
    run(8000);
    CHECK(g[0].in_event && g[1].in_event, "not before 10 s");
    run(4000);
    CHECK(g[0].skipped && g[1].skipped && !g[0].in_event && !g[1].in_event, "the leader's skip after 10 s takes both (%d %d)", g[0].skipped, g[1].skipped);
    reset(); settle();
    begin_scene(&g[0], "cut_c", 30);
    run(3000);
    g[1].want_skip = 1;
    run(20000);
    CHECK(!g[0].skipped && !g[1].skipped, "the follower alone does not skip");
    g_scene_boxes = 6;
    /* 10. a question: the leader answers, the follower cannot, both get the same reply - whatever the follower aims at */
    reset(); settle(); g[0].choice_at = g[1].choice_at = 2;
    begin_scene(&g[0], "talk_q", 6);
    for (int k = 0; k < 2; k++) { run(1200); g[0].want_press = 1; }
    run(1500);
    g[1].want_press = 1, g[1].want_aim = 1;
    run(1000);
    CHECK(g[1].box_index == 2 && g[1].answered == 0, "the follower cannot answer (%d %d)", g[1].box_index, g[1].answered);
    g[0].want_aim = 2;
    run(200);
    g[0].want_press = 1;
    for (int k = 0; k < 20; k++) { g[1].want_aim = 1; frame(); }
    play(0, 1500, 30000);
    CHECK(g[0].answered == 2 && g[1].answered == 2, "same reply (%d %d)", g[0].answered, g[1].answered);
    CHECK(!g[0].in_event && !g[1].in_event, "question: both finish");
    question_tests();
    /* 11. other stage, other step, switch off, old partner: nothing is started, nobody is held */
    for (int c = 0; c < 4; c++) {
        reset();
        if (c == 0) strcpy(g[1].stage, "F100");
        if (c == 1) g[1].step = 2;
        if (c == 2) g[1].on = false;
        settle();
        if (c == 3) { g[0].s.partner_on = false; g[1].on = false; run(200); }
        begin_scene(&g[0], "talk_a", 6);
        for (int t = 0, k = 0; t < 8000; t += FRAME, k += FRAME) { if (k >= 500) k = 0, g[0].want_press = 1; frame(); }
        CHECK(!g[1].starts, "case %d: nothing is started", c);
        CHECK(!g[0].in_event && g[0].ended_at - g[0].started_at < 6500, "case %d: the leader is not held (%d ms, box %d)", c, (int)(g[0].ended_at - g[0].started_at), g[0].box_index);
    }
    /* 12. the partner stops dead (headset off, crash without a disconnect) at a box: the other goes on */
    reset(); settle();
    begin_scene(&g[0], "talk_a", 6);
    play(0, 1500, 4000);
    g_loss = 100;
    for (int t = 0, k = 0; t < 20000; t += FRAME, k += FRAME) { if (k >= 700) k = 0, g[0].want_press = 1; frame(); }
    CHECK(!g[0].in_event && g[0].box_index == 6, "silent partner: the leader finishes (%d)", g[0].box_index);
    /* 13. small talk: not from across the village; walking up to it joins */
    reset(); settle(); g[0].story = 0; g[1].pos[0] = 5000; g_scene_boxes = 10;
    begin_scene(&g[0], "talk_s", 10);
    for (int k = 0; k < 3; k++) { run(1000); g[0].want_press = 1; }
    run(1000);
    CHECK(!g[1].starts && g[1].notices[SSHD_SCN_NEAR] == 1, "far from small talk: not pulled in, told once (%d %d)", g[1].starts, g[1].notices[SSHD_SCN_NEAR]);
    g[1].pos[0] = 300;
    run(3000);
    CHECK(!g[1].starts && g[1].notices[SSHD_SCN_ASK] == 1 && g[1].offered, "walked up: joining is offered, nobody is pulled in (%d %d %d)", g[1].starts, g[1].notices[SSHD_SCN_ASK], g[1].offered);
    for (int k = 0; k < 10; k++) { run(900); CHECK(g[1].offered, "the offer stands while the talk runs (%d)", k); }
    g[1].want_join = 1;
    run(3000);
    CHECK(g[1].starts == 1 && !g[1].offered, "said yes: joins (%d)", g[1].starts);
    play(0, 1500, 120000);
    CHECK(!g[0].in_event && !g[1].in_event && g[0].box_index == 10, "both finish (%d %d)", g[0].box_index, g[1].box_index);
    /* 13b. the offer is gone as soon as the talk is */
    reset(); settle(); g[0].story = 0; g[1].pos[0] = 300; g_scene_boxes = 10;
    begin_scene(&g[0], "talk_s", 1);
    run(3000);
    CHECK(g[1].offered, "offered");
    g[0].want_press = 1;
    run(500);
    CHECK(!g[0].in_event && !g[1].offered && !g[1].starts, "talk over: offer gone within half a second (%d %d)", g[1].offered, g[1].starts);
    /* 14. flying / swimming / fighting: the leader is not held, the follower joins when calm */
    reset(); settle(); g[1].busy = 1;
    begin_scene(&g[0], "talk_a", 10);
    for (int k = 0; k < 6; k++) { run(2000); g[0].want_press = 1; }
    run(500);
    CHECK(!g[1].starts && g[0].box_index >= 5, "a busy partner neither starts nor holds (%d %d)", g[1].starts, g[0].box_index);
    CHECK(g[1].notices[SSHD_SCN_LATER] == 1, "told once that it will join");
    g[1].busy = 0;
    run(4000);
    CHECK(g[1].starts == 1 && g[1].box_index >= g[0].box_index - 1, "calm: joins and catches up (%d %d)", g[1].starts, g[1].box_index);
    play(0, 1500, 120000);
    CHECK(!g[0].in_event && !g[1].in_event, "both finish");
    /* 15. the actor that owns the scene is not loaded in the other game: nothing is started */
    reset(); settle(); g[1].lacks_owner = 1; g_scene_boxes = 6;
    begin_scene(&g[0], "talk_a", 6);
    play(0, 1000, 60000);
    CHECK(!g[1].starts && g[1].notices[SSHD_SCN_OWNER] == 1 && g[0].box_index == 6, "no owner: not started (%d %d %d)", g[1].starts, g[1].notices[SSHD_SCN_OWNER], g[0].box_index);
    /* 16. one scene gives way to the next in BOTH games by itself (the cage breaks, then the movie): either game may be first; still one scene, in step */
    for (int first = 0; first < 2; first++)
        for (int lag = 0; lag <= 12; lag++)
            for (int delay = 5; delay <= 125; delay += 60) {
                reset(); settle(); g_delay = delay; g_scene_boxes = 10;
                begin_scene(&g[0], "cage", 0); g[0].next_box_at = g_now + 3000;
                run(1600);
                for (int f = 0; f <= lag + 1; f++) {
                    if (f == 0) g[first].in_event = false;
                    if (f == 1) begin_scene(&g[first], "movie", 8);
                    if (f == lag) g[1 - first].in_event = false;
                    if (f == lag + 1) begin_scene(&g[1 - first], "movie", 8);
                    frame();
                }
                int worst = 0;
                for (int ms = 0; ms < 40000; ms += FRAME) {
                    if (ms % 1500 < FRAME) g[0].want_press = 1;
                    frame();
                    if (ms > 6000 && g[0].in_event && g[1].in_event && abs(g[0].box_index - g[1].box_index) > worst) worst = abs(g[0].box_index - g[1].box_index);
                }
                CHECK(!g[0].in_event && !g[1].in_event && worst <= 1, "cage then movie, %s first by %d frames, delay %d: in step to the end (boxes %d %d, worst %d)",
                      first ? "guest" : "host", lag, delay, g[0].box_index, g[1].box_index, worst);
            }
    /* 18. a scene that began right after a stage change says its place is unknown, and that arrives */
    reset(); settle(); g[0].nowhere = 1;
    begin_scene(&g[0], "movie", 4);
    run(2000);
    CHECK(g[1].starts == 1 && g[1].got_nowhere == 1, "unknown place passed on (%d %d)", g[1].starts, g[1].got_nowhere);
    /* 24. the owner actor: the exact key whenever it exists; else profile + room + spawn cell, only if exactly one living actor matches */
    {
        SshdSceneDesc d; memset(&d, 0, sizeof d); d.owner = 10, d.owner2 = 77;
        uint32_t key[3] = {1, 10, 3}, key2[3] = {77, 77, 77};
        bool alive[3] = {true, true, true};
        int how;
        CHECK(sshd_sc_owner_pick(&d, key, key2, alive, 3, &how) == 1 && how == 1, "the exact key wins, however many share the cell (%d)", how);
        key[1] = 2;
        CHECK(sshd_sc_owner_pick(&d, key, key2, alive, 3, &how) == -1 && how == 0, "two of one kind in one cell: no match");
        key2[0] = key2[2] = 5;
        CHECK(sshd_sc_owner_pick(&d, key, key2, alive, 3, &how) == 1 && how == 2, "exactly one: that one");
        alive[1] = false;
        CHECK(sshd_sc_owner_pick(&d, key, key2, alive, 3, &how) == -1, "a dead one does not count");
        alive[1] = true, d.owner2 = 0, key2[1] = 0;
        CHECK(sshd_sc_owner_pick(&d, key, key2, alive, 3, &how) == -1, "no second key: nothing");
    }
    /* 25. joined by the second key, another layer: the same event = one scene; my speaker has another one = no line, the leader is not held */
    for (int c = 0; c < 2; c++) {
        reset(); settle(); g[0].other_layer = g[1].other_layer = 1;
        g[0].key = 0x1111, g[0].key2 = g[1].key2 = 0x99, g[1].key = 0x2222, g[1].loose = 1, g[1].other_event = c;
        begin_scene(&g[0], "talk_z", 6);
        play(0, 1000, 60000);
        int lines = 0;
        for (int i = 1; i < 32; i++) if (i != SSHD_SCN_JOINING) lines += g[1].notices[i];
        CHECK(g[1].starts == 1 && lines == 0 && g[0].box_index == 6, "case %d: joined, nothing said, the leader finishes (%d %d %d)", c, g[1].starts, lines, g[0].box_index);
        CHECK(!g[1].notices[SSHD_SCN_ALONE], "case %d: no 'two scenes' line", c);
    }
    /* 26. "your partner is talking" only when a text window has opened; a moment without one says nothing, a real offer says "watching" */
    {
        reset(); settle(); g[0].wordless = 1, g[0].story = 0, g[1].pos[0] = 5000;
        begin_scene(&g[0], "D100_SWHIT", 0); g[0].next_box_at = g_now + 30000;
        run(6000);
        CHECK(!g[1].notices[SSHD_SCN_NEAR] && !g[1].notices[SSHD_SCN_ASK] && !g[1].offered, "a camera moment far away: nothing said (%d %d)", g[1].notices[SSHD_SCN_NEAR], g[1].notices[SSHD_SCN_ASK]);
        g[1].pos[0] = 100;
        run(3000);
        CHECK(g[1].offered && g[1].notices[SSHD_SCN_ASK_WATCH] == 1 && !g[1].notices[SSHD_SCN_ASK], "near it: offered as watching (%d %d)", g[1].notices[SSHD_SCN_ASK_WATCH], g[1].notices[SSHD_SCN_ASK]);
        reset(); settle(); g[0].wordless = 1, g[0].story = 0, g[1].pos[0] = 100;
        begin_scene(&g[0], "talk_s", 4);   /* the window opens after half a second */
        run(3000);
        CHECK(g[1].offered && g[1].notices[SSHD_SCN_ASK] == 1 && !g[1].notices[SSHD_SCN_ASK_WATCH], "a talk: said as talking once its window opens (%d %d)", g[1].notices[SSHD_SCN_ASK], g[1].notices[SSHD_SCN_ASK_WATCH]);
    }
    /* 27. mixed builds, both ways: the old form is sent and taken, the scene is shared as before, and the new side says once that the versions differ */
    for (int c = 0; c < 2; c++) {
        reset(); g[c].old = 1; settle();
        const int nu = 1 - c;
        begin_scene(&g[0], "talk_o", 6);
        play(0, 1000, 60000);
        CHECK(g[1].starts == 1 && g[0].box_index == 6 && g[0].sent_len == SSHD_SC_BEGIN_OLD, "%s: joined with the short form (%d %d %d)", c ? "new host, old guest" : "old host, new guest", g[1].starts, g[0].box_index, g[0].sent_len);
        run(30000);
        CHECK(g[nu].notices[SSHD_SCN_VERSION] == 1, "... the new side says it once (%d)", g[nu].notices[SSHD_SCN_VERSION]);
    }
    reset(); settle();
    begin_scene(&g[0], "talk_o", 2);
    play(0, 1000, 60000);
    run(30000);
    CHECK(g[0].sent_len == SSHD_SC_BEGIN_SIZE && !g[0].notices[SSHD_SCN_VERSION] && !g[1].notices[SSHD_SCN_VERSION], "same build: the long form, no line");
    for (int c = 0; c < 2; c++) {   /* a build from before scenes: never a HELLO */
        reset(); g[c].noscenes = 1;
        run(SSHD_SC_NO_HELLO_MS - 2000);
        CHECK(!g[1 - c].notices[SSHD_SCN_VERSION], "not said before the wait is over");
        run(10000);
        CHECK(g[1 - c].notices[SSHD_SCN_VERSION] == 1, "a partner without scenes: said once (%d)", g[1 - c].notices[SSHD_SCN_VERSION]);
    }
    /* 19. the partner is in my stage on another layer. (a) unknown place and no owner, (b) no owner actor here, (c) a film without an owner: declined at once, nothing shown */
    for (int c = 0; c < 3; c++) {
        reset(); settle(); g[0].other_layer = g[1].other_layer = 1;
        g[0].nowhere = c == 0, g[1].lacks_owner = c == 1, g[0].ownerless = c != 1;
        begin_scene(&g[0], "movie", 4);
        run(500);
        CHECK(!g[1].starts && !g[1].dimmed && !g[1].notices[SSHD_SCN_JOINING] && !g[1].notices[SSHD_SCN_FAR] && !g[1].notices[SSHD_SCN_OWNER] && g[1].notices[SSHD_SCN_LAYER] == 1,
              "another layer, case %d: not joined, nothing said (%d %d %d)", c, g[1].starts, g[1].dimmed, g[1].notices[SSHD_SCN_LAYER]);
        CHECK((g[0].s.p_flags & SSHD_SCF_DECLINED) != 0, "... case %d: the leader hears it, so its gate does not wait", c);
        CHECK(sshd_sc_gate_worth(&g[0].s, true) == (c == 1), "... case %d: the leader does not even start to wait for what it knows cannot come", c);
    }
    /* another layer, unknown place, but the owner actor stands here: a plain event is joined; one that only its own script can start is not */
    for (int c = 0; c < 2; c++) {
        reset(); settle(); g[0].other_layer = g[1].other_layer = 1, g[0].nowhere = 1, g[0].scripted = c;
        begin_scene(&g[0], "talk", 4);
        frame();
        CHECK(g[0].s.state == SSHD_SCS_LEAD && sshd_sc_gate_worth(&g[0].s, true) == !c, "unknown place, owner here, case %d: the gate waits only for what can come", c);
        run(2000);
        CHECK(g[1].starts == !c && g[1].notices[SSHD_SCN_LAYER] == c, "unknown place, owner here, case %d (%d %d)", c, g[1].starts, g[1].notices[SSHD_SCN_LAYER]);
    }
    /* another layer, but the owner actor stands here at a known place: as before */
    reset(); settle(); g[0].other_layer = g[1].other_layer = 1;
    begin_scene(&g[0], "talk", 4);
    CHECK(sshd_sc_gate_worth(&g[0].s, true), "the owner may well be there too: the gate waits");
    run(2000);
    CHECK(g[1].starts == 1 && !g[1].notices[SSHD_SCN_LAYER], "another layer, the owner is here: joined (%d)", g[1].starts);
    /* a partner who began it by itself on another layer stays with it */
    reset(); settle(); g[0].other_layer = g[1].other_layer = 1, g[0].nowhere = g[1].nowhere = 1, g[0].ownerless = g[1].ownerless = 1;
    begin_scene(&g[0], "movie", 4); begin_scene(&g[1], "movie", 4);
    run(500);
    CHECK(g[1].s.state == SSHD_SCS_FOLLOW && g[0].s.state == SSHD_SCS_LEAD && !g[1].notices[SSHD_SCN_LAYER], "both began it: one scene, whatever the layers (%d %d)", (int)g[0].s.state, (int)g[1].s.state);
    CHECK(sshd_sc_gate_worth(&g[0].s, true), "... and a partner already in it is waited for");
    /* 22. the partner is elsewhere: at most one line a scene, though the reason changes (the phone in the PC's opening) */
    {
        reset(); settle(); g[0].nowhere = 1, g[0].story = 0;
        g[1].other_layer = g[0].other_layer = 1;
        begin_scene(&g[0], "talk", 4);
        run(1000);
        g[1].other_layer = g[0].other_layer = 0, g[1].pos[0] = 5000;   /* "walk over to join" */
        run(3000);
        strcpy(g[1].stage, "F001");                                    /* "started a scene elsewhere" */
        run(3000);
        int lines = 0;
        for (int i = 1; i < 32; i++) if (i != SSHD_SCN_LAYER) lines += g[1].notices[i];
        CHECK(lines == 1, "one line for one scene (%d: near %d far %d)", lines, g[1].notices[SSHD_SCN_NEAR], g[1].notices[SSHD_SCN_FAR]);
    }
    /* 23. skipping never waits for a partner who is not in the film: declined, not answered yet, or not arrived */
    for (int c = 0; c < 3; c++) {
        reset(); settle();
        if (c == 0) strcpy(g[1].stage, "F001");
        if (c == 2) g[1].busy = 1;
        begin_scene(&g[0], "movie", 8);
        if (c == 1) frame(); else run(1500);
        g[0].want_skip = 1;
        frame();
        CHECK(g[0].skipped && !g[0].notices[SSHD_SCN_SKIP_WAIT], "case %d: the skip goes through at once (%d %d)", c, g[0].skipped, g[0].notices[SSHD_SCN_SKIP_WAIT]);
    }
    /* 20. unknown place and no owner to start it with: no start, no dimmed picture; my own game's start is followed */
    reset(); settle(); g[0].nowhere = 1, g[0].ownerless = g[1].ownerless = 1;
    begin_scene(&g[0], "movie", 4);
    run(2000);
    CHECK(!g[1].starts && !g[1].dimmed, "nothing to start it with: nothing shown (%d %d)", g[1].starts, g[1].dimmed);
    begin_scene(&g[1], "movie", 4);
    run(500);
    CHECK(g[1].s.state == SSHD_SCS_FOLLOW, "my game began it: followed (%d)", (int)g[1].s.state);
    /* 21. the microsecond clock does not overflow after weeks of uptime */
    {
        const uint64_t f = 10000000u, day = 86400u;
        CHECK(ns_ticks_us(11 * day * f + 5, f) == 11 * day * 1000000u && ns_ticks_us(400 * day * f + 25, f) == 400 * day * 1000000u + 2 &&
                  ns_ticks_us(3579545u * 3u + 1, 3579545u) == 3000000u,
              "ticks to microseconds at 11 and 400 days");
    }
    gate_tests();
    room_tests();
    /* 17. the stall recorder's rule */
    {
        SshdStall st;
        int n;
#define STALL_RUN(ms, key, active, press_every) do { for (uint64_t t_ = 0; t_ < (ms); t_ += 33, clk += 33) \
            n += sshd_sc_stall(&st, (key), (active), (press_every) && t_ % (press_every) < 33, clk); } while (0)
        uint64_t clk = 1000;
        memset(&st, 0, sizeof st), n = 0; STALL_RUN(600000, 7, true, 0);
        CHECK(!n, "a long film without presses: nothing (%d)", n);
        memset(&st, 0, sizeof st), n = 0; for (int box = 0; box < 10; box++) STALL_RUN(90000, 100 + box, true, 30000);
        CHECK(!n, "a slow reader, three presses at each box: nothing (%d)", n);
        memset(&st, 0, sizeof st), n = 0; for (int box = 0; box < 40; box++) STALL_RUN(3000, 200 + box, true, 500);
        CHECK(!n, "pressing while it gets on: nothing (%d)", n);
        memset(&st, 0, sizeof st), n = 0; STALL_RUN(600000, 8, true, 0); STALL_RUN(60000, 0, false, 1000);
        CHECK(!n, "a question box left open, then free play with presses: nothing (%d)", n);
        memset(&st, 0, sizeof st), n = 0; STALL_RUN(44000, 9, true, 2000);
        CHECK(!n, "not before 45 s (%d)", n);
        STALL_RUN(600000, 9, true, 2000);
        CHECK(n == 1, "stuck with presses: one report, not more (%d)", n);
        STALL_RUN(50000, 10, true, 2000);
        CHECK(n == 2, "the next stall is a new report (%d)", n);
    }
    printf("test_sshd_scenes: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
