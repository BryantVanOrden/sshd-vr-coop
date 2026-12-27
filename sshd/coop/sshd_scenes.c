/* sshd_scenes.c - see sshd_scenes.h */
#include "sshd_scenes.h"
#include "../../runtime/rtnote.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, (uint16_t)v), w16(p + 2, (uint16_t)(v >> 16)); }
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t r32(const uint8_t *p) { return r16(p) | ((uint32_t)r16(p + 2) << 16); }

static float dist2(const float *a, const float *b) { float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2]; return x * x + y * y + z * z; }

bool sshd_scene_same(const SshdSceneDesc *a, const SshdSceneDesc *b) {
    if (strncmp(a->stage, b->stage, 8) || strncmp(a->name, b->name, 32) || a->toolid != b->toolid) return false;
    return !a->owner || !b->owner || a->owner == b->owner || (a->owner2 && a->owner2 == b->owner2);
}

bool sshd_sc_common_talk(const SshdSceneDesc *d) {
    return d->asked || !strcmp(d->name, "DefaultTalk") || strstr(d->name, "sword_sprit") || !strncmp(d->name, "fay", 3) || !strcmp(d->name, "HiTalk");
}
static bool seen_is(const SshdSeen *e, const SshdSceneDesc *d) {
    if (strncmp(e->stage, d->stage, 8) || strncmp(e->name, d->name, 32) || e->toolid != d->toolid) return false;
    if (e->owner && d->owner && e->owner != d->owner && !(e->owner2 && e->owner2 == d->owner2)) return false;
    return !(e->asked || sshd_sc_common_talk(d)) || e->step == d->step;
}
bool sshd_sc_seen(const SshdScenes *s, const SshdSceneDesc *d) {
    for (uint32_t i = 0; i < s->n_seen && i < SSHD_SC_SEEN_MAX; i++) if (seen_is(&s->seen[i], d)) return true;
    return false;
}
bool sshd_sc_seen_put(SshdScenes *s, const SshdSeen *e) {
    for (uint32_t i = 0; i < s->n_seen && i < SSHD_SC_SEEN_MAX; i++) if (!memcmp(&s->seen[i], e, sizeof *e)) return false;
    s->seen[s->n_seen++ % SSHD_SC_SEEN_MAX] = *e;
    if (s->n_seen >= 2 * SSHD_SC_SEEN_MAX) s->n_seen -= SSHD_SC_SEEN_MAX;
    return true;
}
bool sshd_sc_seen_add(SshdScenes *s, const SshdSceneDesc *d) {
    SshdSeen e;
    if (!d->name[0]) return false;
    memset(&e, 0, sizeof e);
    memcpy(e.stage, d->stage, 8);
    for (int i = 0; i < 31 && d->name[i]; i++) e.name[i] = d->name[i];
    e.toolid = d->toolid, e.owner = d->owner, e.owner2 = d->owner2, e.asked = d->asked != 0, e.step = d->step;
    return sshd_sc_seen_put(s, &e);
}
int sshd_sc_seen_print(char *out, int cap, uint64_t mark, const SshdSeen *e) {
    return snprintf(out, (size_t)cap, "%016llx %.8s %d %08x %08x %u %u %.31s\n", (unsigned long long)mark, e->stage[0] ? e->stage : "-", e->toolid, e->owner, e->owner2, e->asked, e->step, e->name);
}
bool sshd_sc_seen_parse(const char *line, uint64_t *mark, SshdSeen *e) {
    unsigned long long m;
    char stage[16], name[40];
    int tool;
    unsigned o, o2, asked, step;
    if (sscanf(line, "%16llx %8s %d %8x %8x %u %u %31s", &m, stage, &tool, &o, &o2, &asked, &step, name) != 8 || asked > 1 || step > 255) return false;
    memset(e, 0, sizeof *e);
    *mark = m;
    for (int i = 0; i < 8 && stage[i]; i++) e->stage[i] = stage[i];
    for (int i = 0; i < 31 && name[i]; i++) e->name[i] = name[i];
    e->toolid = tool, e->owner = o, e->owner2 = o2, e->asked = (uint8_t)asked, e->step = (uint8_t)step;
    return true;
}

int sshd_sc_owner_pick(const SshdSceneDesc *d, const uint32_t *key, const uint32_t *key2, const bool *alive, int n, int *how) {
    int found = -1, matches = 0;
    if (how) *how = 0;
    for (int i = 0; i < n; i++) if (d->owner && key[i] == d->owner) { if (how) *how = 1; return i; }
    for (int i = 0; i < n; i++) if (d->owner2 && alive[i] && key2[i] == d->owner2) found = i, matches++;
    if (matches != 1) return -1;
    if (how) *how = 2;
    return found;
}

void sshd_scenes_init(SshdScenes *s, SshdSceneSend send, void *user, bool host) {
    memset(s, 0, sizeof *s);
    s->send = send, s->user = user, s->host = host;
}

bool sshd_sc_layer_ok(const SshdSceneDesc *d, bool owner_here) {
    return d->owner && owner_here && (!d->nowhere || d->asked || d->plain);   /* (unknown place: my own speaker, or a plain event started from my owner) */
}

bool sshd_sc_gate_worth(const SshdScenes *s, bool other_layer) {
    if (!other_layer || s->state != SSHD_SCS_LEAD || (s->p_have && (s->p_flags & SSHD_SCF_JOINED))) return true;
    return sshd_sc_layer_ok(&s->desc, true);   /* (whether their game has the owner I cannot know: their decline ends the wait) */
}

bool sshd_scenes_active(const SshdScenes *s) { return s->hello_sent_on && s->partner_on; }

bool sshd_sc_link_free(uint32_t action, uint32_t flags, uint64_t carried) {
    return action <= 3 && !carried && !(flags & (0x2u | 0x40u | 0x10000u | 0x20000u | 0x40000u | 0x400000u | 0x800000u | 0x1000000u));
}

bool sshd_sc_entry(const char *name, bool other_owner) {
    size_t n = strlen(name);
    return !other_owner && n >= 5 && !strcmp(name + n - 5, "Start");
}

bool sshd_sc_actor_state(const char *name) { return strstr(name, "_c_") != NULL; }

bool sshd_sc_prop(const char *name, unsigned owner) {
    if (sshd_sc_actor_state(name)) return true;
    /* doors: 34 35 156 204 205 (dungeon, entrance, boss, ordinary), 202 203 (bars, shutters); 488: a chest */
    static const unsigned prof[] = {34, 35, 156, 202, 203, 204, 205, 488};
    if (!strcmp(name, "GetUp")) return false;   /* (a story scene in F001r; the other Get* in the stages' event files are items held up) */
    static const char *const pre[] = {"Door", "eDoor", "Shutter", "Fence", "tOpen", "tFail", "sureBox", "Get", "ultGet", "ItemGet"};
    for (size_t i = 0; i < sizeof prof / sizeof prof[0]; i++) if (owner == prof[i]) return true;
    for (size_t i = 0; i < sizeof pre / sizeof pre[0]; i++) if (!strncmp(name, pre[i], strlen(pre[i]))) return true;
    /* a player's own errand (seen in play: one bought, slept, boarded the bird or picked something up, and the other was put beside them):
     * things given and held up, shops, a potion mixed, the bed and the time of day, boarding and diving off, leaving for another stage, a fairy, Fi's warnings */
    if (strstr(name, "GetItem") || strstr(name, "SwingGet")) return true;
    static const char *const own[] = {"SceneChange", "DiveSceneChange", "RideDemo", "DayTime", "BedStart", "TerryShop", "TerryGreeting", "BuyTerry", "SalesShop", "AfterShopping", "BlendMedicine",
                                      "FairyRecover", "ChestFail", "ReturnSkyloft", "fays_allert", "fay_talk_cancel", "Message"};
    for (size_t i = 0; i < sizeof own / sizeof own[0]; i++) if (!strncmp(name, own[i], strlen(own[i]))) return true;
    return false;
}

uint8_t sshd_sc_knots(uint8_t mine, uint8_t theirs, bool in_event) { return in_event ? mine : (uint8_t)(mine | (theirs & 15)); }

bool sshd_sc_stall(SshdStall *s, uint64_t key, bool active, bool pressed, uint64_t now_ms) {
    if (!active || key != s->key || !s->since) {
        s->key = key, s->since = active ? now_ms : 0, s->presses = 0, s->done = false;
        return false;
    }
    if (pressed) s->presses++;
    if (s->done || s->presses < SSHD_SC_STALL_PRESSES || now_ms - s->since < SSHD_SC_STALL_MS) return false;
    return s->done = true;
}

void sshd_sc_stall_save(const char *dir, const char *text) {
    char path[1024];
    snprintf(path, sizeof path, "%s/stall.txt", dir);
    rtnote_rotate(path, SSHD_SC_STALL_FILES);
    FILE *f = fopen(path, "w");
    if (f) fputs(text, f), fclose(f);
}

static void send_begin(SshdScenes *s) {
    uint8_t b[SSHD_SC_BEGIN_SIZE] = {0};
    const SshdSceneDesc *d = &s->desc;
    b[0] = 1, b[1] = d->asked, b[2] = d->step, b[3] = d->story;
    w32(b + 4, s->serial);
    memcpy(b + 8, d->stage, 8);
    w32(b + 16, (uint32_t)d->room), w32(b + 20, (uint32_t)d->toolid);
    memcpy(b + 24, d->name, 32);
    w32(b + 56, d->owner);
    for (int i = 0; i < 3; i++) { uint32_t v; memcpy(&v, &d->pos[i], 4); w32(b + 60 + 4 * i, v); }
    w16(b + 72, (uint16_t)d->yaw);
    b[74] = d->plain, b[75] = d->nowhere;
    w32(b + 76, (uint32_t)d->priority), w32(b + 80, d->eflags);
    w32(b + 84, d->owner2), b[88] = d->talks, b[89] = d->lroom;
    s->send(s->user, SSHD_EV_SC_BEGIN, b, s->partner_rev >= SSHD_SC_REV ? SSHD_SC_BEGIN_SIZE : SSHD_SC_BEGIN_OLD);
}

bool sshd_scenes_on_event(SshdScenes *s, uint16_t type, const void *data, int len, uint64_t now_ms) {
    const uint8_t *b = data;
    if (type == SSHD_EV_SC_HELLO) {
        if (len != SSHD_SC_HELLO_SIZE || b[0] != 1) return false;
        s->partner_on = b[1] != 0;
        s->heard_hello = true, s->partner_rev = b[2];
        return true;
    }
    if (type == SSHD_EV_SC_BEGIN) {
        if ((len != SSHD_SC_BEGIN_SIZE && len != SSHD_SC_BEGIN_OLD) || b[0] != 1) return false;
        SshdSceneDesc d;
        memset(&d, 0, sizeof d);
        d.asked = b[1], d.step = b[2], d.story = b[3];
        memcpy(d.stage, b + 8, 8);
        d.room = (int32_t)r32(b + 16), d.toolid = (int32_t)r32(b + 20);
        memcpy(d.name, b + 24, 31);
        d.owner = r32(b + 56);
        for (int i = 0; i < 3; i++) { uint32_t v = r32(b + 60 + 4 * i); memcpy(&d.pos[i], &v, 4); }
        d.yaw = (int16_t)r16(b + 72);
        d.plain = b[74], d.nowhere = b[75], d.priority = (int32_t)r32(b + 76), d.eflags = r32(b + 80);
        d.talks = 1;   /* (the old form does not say: as before) */
        if (len == SSHD_SC_BEGIN_SIZE) d.owner2 = r32(b + 84), d.talks = b[88], d.lroom = b[89];
        s->begin = d, s->begin_serial = r32(b + 4), s->begin_have = true;
        return true;
    }
    if (type == SSHD_EV_SC_STATE) {
        if (len != SSHD_SC_STATE_SIZE || b[0] != 1 || b[2] > SSHD_SC_ANSWERS) return false;
        uint32_t serial = r32(b + 4);
        if ((b[1] & SSHD_SCF_ENDED) && serial == s->told_serial) s->offer_until = 0, s->join_until = 0;   /* the offered talk is over */
        /* (only for the scene I am in: a STATE of the partner's own BEGIN, taken as mine, made me believe it had joined and I
         *  never told it about my scene again - a cage and movie were seen playing apart. It is said again anyway.) */
        if (serial != s->serial) return true;
        uint16_t box = r16(b + 8);
        if (!s->p_have || box != s->p_box) s->p_box_moved_at = now_ms;
        s->p_have = true, s->p_flags = b[1], s->p_nanswers = b[2], s->p_box = box, s->p_press = r16(b + 10);
        for (int i = 0; i < SSHD_SC_ANSWERS; i++) s->p_answers[i] = (SshdAnswer){r16(b + 12 + 4 * i), b[14 + 4 * i], b[15 + 4 * i]};
        s->p_at = now_ms;
        if ((b[1] & SSHD_SCF_WAITING) && box > s->p_waited) s->p_waited = box;
        return true;
    }
    return false;
}

static void send_state(SshdScenes *s, uint32_t serial, uint8_t flags, uint64_t now_ms) {
    uint8_t b[SSHD_SC_STATE_SIZE] = {0};
    b[0] = 1, b[1] = flags, b[2] = s->nanswers;
    w32(b + 4, serial), w16(b + 8, s->box), w16(b + 10, s->press_box);
    for (int i = 0; i < SSHD_SC_ANSWERS; i++) w16(b + 12 + 4 * i, s->answers[i].box), b[14 + 4 * i] = s->answers[i].reply, b[15 + 4 * i] = s->answers[i].n;
    if (memcmp(b, s->sent, sizeof b) || now_ms - s->sent_at >= SSHD_SC_BEAT_MS) {
        if (s->send(s->user, SSHD_EV_SC_STATE, b, sizeof b)) memcpy(s->sent, b, sizeof b), s->sent_at = now_ms;
    }
}

static void reset_scene(SshdScenes *s, uint32_t serial, const SshdSceneDesc *d, SshdSceneState st, const SshdSceneIn *in, uint64_t now_ms) {
    s->state = st, s->serial = serial, s->desc = *d, s->since = now_ms;
    s->box = 0, s->box_base = in->box_serial, s->pressed_at = 0, s->press_box = 0, s->made_at = 0;
    s->want_skip = s->skip_done = s->skip_told = s->late = false;
    s->p_have = false, s->p_flags = 0, s->p_box = 0, s->p_press = 0, s->p_waited = 0, s->p_nanswers = 0, s->p_at = 0, s->p_box_moved_at = now_ms, s->asked_at = now_ms;
    s->nanswers = 0, s->choice_box = 0, s->choice_n = 0, s->freed_box = 0, s->gone_at = 0, s->pressing_at = 0, s->loose = false;
    memset(s->answers, 0, sizeof s->answers);
    memset(s->p_answers, 0, sizeof s->p_answers);
    memset(s->sent, 0, sizeof s->sent);
    s->sent_at = 0;
}

/* Every press the module makes for a box goes through here: one that has not moved the box on in SSHD_SC_PRESSED_MS frees it (pressing() below). */
static void press(SshdScenes *s, uint64_t now_ms, SshdSceneOut *out) {
    out->press_ok = true, s->made_at = now_ms;
    if (!s->pressing_at) s->pressing_at = now_ms;
}

static const SshdAnswer *partner_answer(const SshdScenes *s, uint16_t box, uint8_t n) {
    for (int i = 0; i < s->p_nanswers; i++) {
        const SshdAnswer *a = &s->p_answers[i];
        if (a->box == box && (!n || !a->n || a->n == n) && (!n || a->reply < n)) return a;
    }
    return NULL;
}

/* A question box. The leader answers it; the follower's game takes the same reply. Never a trap: whatever is missing, the follower ends up answering it
 * himself. Nothing here holds or presses for the leader. */
static void question(SshdScenes *s, const SshdSceneIn *in, bool heard, uint64_t now_ms, SshdSceneOut *out) {
    if (s->state != SSHD_SCS_FOLLOW) return;
    if (s->p_have && (s->p_flags & (SSHD_SCF_DECLINED | SSHD_SCF_PAUSED)) && !(s->p_flags & SSHD_SCF_ENDED)) return;   /* (the partner is not in it now) */
    const SshdAnswer *a = partner_answer(s, s->box, in->choices);
    if (a) {
        out->hold_ok = out->hold_moves = true;
        out->take = (uint8_t)(a->reply + 1);
        if (!s->pressing_at) s->pressing_at = now_ms, s->made_at = now_ms;   /* (the reply is set now, confirmed a moment later) */
        else if (now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS) press(s, now_ms, out);
        return;
    }
    const bool gone = !heard || (s->p_flags & SSHD_SCF_ENDED) || s->p_box > s->box;
    if (!gone) s->gone_at = 0;
    else if (!s->gone_at) s->gone_at = now_ms;
    else if (now_ms - s->gone_at >= SSHD_SC_FREE_MS) {
        s->freed_box = s->box;
        return;
    }
    out->hold_ok = out->hold_moves = true;
}

/* The scene both are in: boxes in step. */
static void in_step(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out) {
    bool follower = s->state == SSHD_SCS_FOLLOW;
    uint16_t box = (uint16_t)(in->box_serial - s->box_base);
    if (box != s->box) s->box = box, s->pressed_at = 0, s->pressing_at = 0, s->gone_at = 0, s->freed_box = 0;
    if (in->box_open && in->box_choice) s->choice_box = box, s->choice_n = in->choices;
    if (in->answer && s->choice_box) {   /* (my game has just taken a reply: said to the partner until the scene ends) */
        if (s->nanswers == SSHD_SC_ANSWERS) memmove(s->answers, s->answers + 1, (--s->nanswers) * sizeof s->answers[0]);
        s->answers[s->nanswers++] = (SshdAnswer){s->choice_box, (uint8_t)(in->answer - 1), s->choice_n};
        s->choice_box = 0;
    }

    bool heard = s->p_have && now_ms - s->p_at < SSHD_SC_STALE_MS;
    bool declined = s->p_have && (s->p_flags & SSHD_SCF_DECLINED);
    /* a leader waits for the follower to arrive at all: up to SSHD_SC_JOIN_MS from the start */
    bool coming = !s->p_have && !follower && now_ms - s->since < SSHD_SC_JOIN_MS;
    bool together = !declined && (coming || (heard && !(s->p_flags & (SSHD_SCF_PAUSED | SSHD_SCF_ENDED))));
    bool p_past = heard && s->p_box > s->box;
    if (s->p_have && (s->p_flags & SSHD_SCF_ENDED) && follower) p_past = true;   /* the leader is done: I catch up to the end */

    /* skip: both or nobody - of those who are IN the film. A partner who declined, is elsewhere or has not arrived yet is never waited for */
    bool in_film = together && heard && (s->p_flags & SSHD_SCF_JOINED);
    if (in->press_skip && in_film && !s->want_skip) {
        s->want_skip = true, s->skip_at = now_ms;
        out->notice = (s->p_flags & SSHD_SCF_SKIP) ? SSHD_SCN_NONE : SSHD_SCN_SKIP_WAIT;
    }
    /* (the leader's skip went through: its scene ended saying so, and mine follows) */
    if (follower && s->p_have && (s->p_flags & (SSHD_SCF_SKIP | SSHD_SCF_ENDED)) == (SSHD_SCF_SKIP | SSHD_SCF_ENDED) && !s->skip_done) out->press_skip = true, s->skip_done = true;
    if (in_film) {
        out->hold_skip = true;
        bool alone_say = !follower && s->want_skip && now_ms - s->skip_at >= SSHD_SC_SKIP_MS;
        if (((heard && s->want_skip && (s->p_flags & SSHD_SCF_SKIP)) || alone_say) && !s->skip_done) out->press_skip = true, s->skip_done = true;
        else if (heard && (s->p_flags & SSHD_SCF_SKIP) && !s->want_skip && !s->skip_told) out->notice = SSHD_SCN_SKIP_ASKED, s->skip_told = true;
    }

    /* the one behind a scene that is well on its way presses by itself */
    if (follower && p_past && now_ms - s->since < SSHD_SC_GIVEUP_MS && (s->p_box > s->box + 1 || (s->p_flags & SSHD_SCF_ENDED))) s->late = true;
    if (s->late && !p_past) s->late = false;
    out->dim = s->late;

    if (!in->box_open) return;
    /* a press made for this box that did nothing: hands off it */
    if (s->pressing_at && now_ms - s->pressing_at >= SSHD_SC_PRESSED_MS) s->freed_box = s->box, s->pressed_at = 0;
    if (s->freed_box && s->freed_box == s->box) {
        out->dim = false, s->late = false;
        return;
    }
    if (in->box_choice) {
        question(s, in, heard, now_ms, out);
        if (s->freed_box == s->box) out->dim = false, s->late = false;
        return;
    }
    if (p_past) {   /* behind: catch up */
        out->hold_ok = true;
        if (now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS) press(s, now_ms, out);   /* (the partner went past this box: its press was for both) */
        return;
    }
    /* The partner pressed at this very box and its scene is over (the last box): that press was for both. */
    if (s->p_have && (s->p_flags & SSHD_SCF_ENDED) && !declined && s->box && s->p_waited >= s->box && s->p_press >= s->box) {
        out->hold_ok = true;
        if (now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS) press(s, now_ms, out);
        return;
    }
    if (!together) {   /* alone: the game gets my own buttons - and a press I made while I was still held is not lost */
        if (s->pressed_at && now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS) press(s, now_ms, out), s->pressed_at = 0, s->n_waited_out++;
        return;
    }
    out->hold_ok = true;
    if (in->press_ok && !s->pressed_at) s->pressed_at = now_ms;
    if (in->press_ok && s->press_box < s->box) s->press_box = s->box;
    bool p_here = heard && s->box && s->p_waited >= s->box;   /* (it has this box open, or had it: latched) */
    bool asked = (s->press_box >= s->box && s->box) || (heard && s->p_press >= s->box && s->box);
    if (p_here && asked && now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS) press(s, now_ms, out);
    else if (!p_here && s->pressed_at && now_ms - s->pressed_at >= SSHD_SC_WAIT_MS && now_ms - s->made_at >= SSHD_SC_PRESS_GAP_MS)
        press(s, now_ms, out), s->n_waited_out++;
}

bool sshd_sc_still(SshdStill *s, bool box_open, uint32_t box_serial, uint32_t film_cut, bool paused, int64_t limit, uint64_t now_ms) {
    if (!s->at || box_open || box_serial != s->box || film_cut != s->cut) {
        s->at = now_ms, s->run = 0, s->box = box_serial, s->cut = film_cut;
        return false;
    }
    if (!paused) s->run += (int64_t)(now_ms - s->at);
    s->at = now_ms;
    if (s->run < limit) return false;
    s->run = limit - SSHD_SC_STUCK_AGAIN_MS;
    return true;
}
static int64_t still_limit(const SshdScenes *s, const SshdSceneIn *in, int64_t film_ms) { return s->stuck_ms ? s->stuck_ms : in->film ? film_ms : SSHD_SC_STUCK_MS; }

/* The scene I followed, after the module's own turn: is it still running here long after the leader's ended? */
static void stuck_tick(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out) {
    if (s->state == SSHD_SCS_FOLLOW && (!s->followed || s->serial != s->followed_serial))
        s->followed = true, s->followed_serial = s->serial, s->followed_desc = s->desc, s->leader_over = false, s->stuck.at = 0;
    if (!s->followed) return;
    if (in->in_event && !sshd_scene_same(&s->followed_desc, &in->ev)) { s->followed = s->state == SSHD_SCS_FOLLOW; s->stuck.at = 0; return; }
    if (!in->in_event) {   /* over (a chain's next scene begins within a moment: only a pause forgets it) */
        if (!s->quiet_since) s->quiet_since = now_ms;
        if (now_ms - s->quiet_since >= 2000) s->followed = false;
        s->stuck.at = 0;
        return;
    }
    s->quiet_since = 0;
    if (!in->partner_up || (s->p_have && (s->p_flags & SSHD_SCF_ENDED))) s->leader_over = true;
    if (s->state == SSHD_SCS_FOLLOW && s->p_have && !(s->p_flags & SSHD_SCF_ENDED)) s->leader_over = false;
    if (!s->leader_over) { s->stuck.at = 0; return; }
    if (sshd_sc_still(&s->stuck, in->box_open, in->box_serial, in->film_cut, in->paused, still_limit(s, in, SSHD_SC_STUCK_FILM_MS), now_ms)) out->finish = true;
}

/* Any event of my own game whose actor has gone. */
static void orphan_tick(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out) {
    if (!in->owner_gone) { s->orphan.at = 0; return; }
    if (s->orphan.key != in->event_hash) s->orphan.key = in->event_hash, s->orphan.at = 0;
    if (sshd_sc_still(&s->orphan, in->box_open, in->box_serial, in->film_cut, in->paused, still_limit(s, in, SSHD_SC_ORPHAN_FILM_MS), now_ms)) out->finish = out->finish_orphan = true;
}

static void scenes_step(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out);
void sshd_scenes_tick(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out) {
    scenes_step(s, in, now_ms, out);
    stuck_tick(s, in, now_ms, out);
    orphan_tick(s, in, now_ms, out);
}

static void scenes_step(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out) {
    if (in->join && s->offer_until > now_ms) s->join_until = now_ms + SSHD_SC_BEGIN_MS + 500, s->offer_until = 0;
    memset(out, 0, sizeof *out);
    out->offer = s->offer_until > now_ms;
    if (!in->partner_up) {
        if (s->was_up && (s->state == SSHD_SCS_FOLLOW || s->state == SSHD_SCS_LEAD)) out->notice = SSHD_SCN_PARTNER_GONE;
        s->was_up = false, s->partner_on = false, s->hello_said = false, s->begin_have = false;
        s->heard_hello = s->version_said = false, s->partner_rev = 0, s->no_hello_since = 0;
        s->state = in->in_event ? SSHD_SCS_ALONE : SSHD_SCS_IDLE;
        s->was_in_event = in->in_event;
        return;
    }
    s->was_up = true;
    if (!s->hello_said || s->hello_sent_on != in->on || now_ms - s->hello_at >= 10000) {
        uint8_t h[SSHD_SC_HELLO_SIZE] = {1, in->on ? 1 : 0, SSHD_SC_REV, 0};
        if (s->send(s->user, SSHD_EV_SC_HELLO, h, sizeof h)) s->hello_said = true, s->hello_sent_on = in->on, s->hello_at = now_ms;
    }
    if (s->heard_hello || !in->partner_in_world) s->no_hello_since = 0;
    else if (!s->no_hello_since) s->no_hello_since = now_ms;
    if (!s->version_said && (s->heard_hello ? s->partner_rev < SSHD_SC_REV : s->no_hello_since && now_ms - s->no_hello_since >= SSHD_SC_NO_HELLO_MS))
        s->version_said = true, out->notice = SSHD_SCN_VERSION;
    bool started = in->in_event && !s->was_in_event;
    s->was_in_event = in->in_event;
    if (!sshd_scenes_active(s)) {   /* off on one side: nothing at all, as before */
        s->state = in->in_event ? SSHD_SCS_ALONE : SSHD_SCS_IDLE;
        s->begin_have = false;
        return;
    }

    /* the partner began a scene (said again until I have arrived) */
    if (s->begin_have) {
        s->begin_have = false;
        uint32_t serial = s->begin_serial;
        SshdSceneDesc d = s->begin;
        bool known = serial == s->serial && (s->state == SSHD_SCS_PREP || s->state == SSHD_SCS_STARTING || s->state == SSHD_SCS_FOLLOW);
        bool refused = serial == s->refused_serial;
        bool same = sshd_scene_same(&d, &s->desc);
        /* a scene both are in gives way to the next one (the cage breaks, then the movie) a few frames apart: the other's
         * next scene, heard while mine is still the old one, is not refused - it is said again, and by then I am there too */
        bool shared = s->state == SSHD_SCS_FOLLOW || (s->state == SSHD_SCS_LEAD && s->p_have && (s->p_flags & SSHD_SCF_JOINED));
        if (known || (in->in_event && shared && !sshd_scene_same(&d, &in->ev))) {
            /* nothing new, or not yet */
        } else if (refused && !(in->in_event && s->state == SSHD_SCS_LEAD && same)) {
            send_state(s, serial, SSHD_SCF_DECLINED, now_ms);
        } else if (in->in_event && s->state == SSHD_SCS_IDLE && started && sshd_scene_same(&d, &in->ev)) {
            /* my game began it in the very frame its BEGIN is read: the host leads (below), the other follows */
            if (!s->host) reset_scene(s, serial, &d, SSHD_SCS_FOLLOW, in, now_ms), s->n_followed++;
        } else if (in->in_event) {
            if (s->state == SSHD_SCS_LEAD && same) {
                /* both started the same one: the host leads */
                if (!s->host) {
                    uint16_t box = s->box; uint32_t base = s->box_base;
                    reset_scene(s, serial, &d, SSHD_SCS_FOLLOW, in, now_ms);
                    s->box = box, s->box_base = base;
                    s->n_followed++;
                }
            } else {
                /* another scene (or one my game started alone): each plays its own */
                s->refused_serial = serial, s->n_declined++;
                send_state(s, serial, SSHD_SCF_DECLINED, now_ms);
                if (s->state == SSHD_SCS_LEAD) s->state = SSHD_SCS_ALONE;
                out->notice = SSHD_SCN_ALONE;
                return;
            }
        } else if (s->state == SSHD_SCS_IDLE || s->state == SSHD_SCS_ALONE || s->state == SSHD_SCS_PREP || s->state == SSHD_SCS_STARTING) {
            int why = SSHD_SCN_NONE;
            if (sshd_sc_actor_state(d.name)) why = SSHD_SCN_OWN;   /* (a partner of an older build still says it) */
            else if (strncmp(d.stage, in->stage, 8)) why = SSHD_SCN_FAR;
            else if (in->my_room && !sshd_sc_room_ok(d.lroom, in->my_room == 255 ? -1 : in->my_room - 1)) why = SSHD_SCN_FAR;
            else if (in->other_layer && !sshd_sc_layer_ok(&d, d.owner && (!s->have || s->have(s->user, &d)))) why = SSHD_SCN_LAYER;
            else if (d.step && in->step && d.step != in->step) why = SSHD_SCN_STEP;
            else if (!d.story && (d.nowhere || !(dist2(d.pos, in->pos) <= SSHD_SC_NEAR * SSHD_SC_NEAR))) why = SSHD_SCN_NEAR;
            int owner_is = d.owner && s->have ? s->have(s->user, &d) : 1;
            const bool seen = !why && s->join_until <= now_ms && sshd_sc_seen(s, &d);
            if (why) {}
            else if (seen && !sshd_sc_common_talk(&d)) why = SSHD_SCN_SEEN;   /* (I have finished this one: my game goes on, the partner's too) */
            else if (!owner_is) why = SSHD_SCN_OWNER;
            else if (seen) why = SSHD_SCN_ASK;   /* a talk I have heard: only offered */
            else if (!d.story && s->join_until <= now_ms) why = SSHD_SCN_ASK;   /* small talk / a shop: only offered */
            if (s->heard_serial != serial) s->heard_serial = serial, s->heard_at = now_ms;
            /* no text window yet: nothing is said or offered about it for a moment (the leader says BEGIN again when one opens) */
            const bool early = !d.talks && now_ms - s->heard_at < SSHD_SC_WORDS_MS && (why == SSHD_SCN_NEAR || why == SSHD_SCN_OWNER || why == SSHD_SCN_ASK);
            if (why == SSHD_SCN_ASK && !early) s->offer_until = now_ms + SSHD_SC_BEGIN_MS + 500;
            if (early) send_state(s, serial, SSHD_SCF_DECLINED, now_ms);
            else if (why) {   /* not now: the next BEGIN asks again (I may have arrived by then) */
                send_state(s, serial, SSHD_SCF_DECLINED, now_ms);
                if (s->told_serial != serial || s->told_why != why || (d.talks && !s->told_talks)) {
                    s->told_serial = serial, s->told_why = why, s->told_talks = d.talks, s->n_declined++;
                    /* one line a scene, whatever the reason becomes meanwhile; the offer to join is the one thing that may follow it */
                    if (why == SSHD_SCN_LAYER || why == SSHD_SCN_SEEN || why == SSHD_SCN_OWN) out->notice = why;   /* (no words for it: only the log) */
                    else if (!d.talks && (why == SSHD_SCN_NEAR || why == SSHD_SCN_OWNER)) {}   /* (nobody talks there: nothing to say) */
                    else if (s->line_serial != serial || why == SSHD_SCN_ASK) s->line_serial = serial, out->notice = why == SSHD_SCN_ASK && !d.talks ? SSHD_SCN_ASK_WATCH : why;
                }
                if (s->state == SSHD_SCS_PREP || s->state == SSHD_SCS_STARTING) s->state = SSHD_SCS_IDLE;
            } else {
                reset_scene(s, serial, &d, SSHD_SCS_PREP, in, now_ms);
                s->loose = owner_is == 2;
                if (s->told_serial != serial || s->told_why) s->told_serial = serial, s->told_why = 0, out->notice = SSHD_SCN_JOINING;
                s->offer_until = 0;
            }
        }
    }
    if (s->ended_until > now_ms && s->state == SSHD_SCS_IDLE) send_state(s, s->ended_serial, s->ended_flags, now_ms);

    switch (s->state) {
        case SSHD_SCS_IDLE:
            if (started) {
                uint32_t serial = (++s->next_serial & 0x7fffffffu) | (s->host ? 0 : 0x80000000u);
                SshdSceneDesc d = in->ev;
                d.step = in->step;
                reset_scene(s, serial, &d, SSHD_SCS_LEAD, in, now_ms);
                send_begin(s);
                s->begin_at = now_ms, s->n_led++;
            }
            break;
        case SSHD_SCS_PREP:
            if (in->paused || in->busy) {   /* (my menu / headset / a state the game starts no event in: the leader goes on, I join when I can) */
                s->since = now_ms;
                if (in->busy && now_ms - s->asked_at >= SSHD_SC_JOIN_MS && s->later_serial != s->serial) s->later_serial = s->serial, out->notice = SSHD_SCN_LATER;
            }
            if (in->in_event) {   /* my game started it (or another) by itself */
                if (sshd_scene_same(&s->desc, &in->ev)) s->state = SSHD_SCS_FOLLOW, s->n_followed++;
                else s->refused_serial = s->serial, send_state(s, s->serial, SSHD_SCF_DECLINED, now_ms), s->state = SSHD_SCS_ALONE, out->notice = s->loose ? SSHD_SCN_NONE : SSHD_SCN_ALONE, s->n_declined++;
            } else if (now_ms - s->since >= SSHD_SC_JOIN_MS ||
                       (s->p_have && (s->p_flags & SSHD_SCF_ENDED) && now_ms - s->since >= SSHD_SC_LATE_END_MS)) {
                s->refused_serial = s->serial;
                send_state(s, s->serial, SSHD_SCF_DECLINED, now_ms);
                s->state = SSHD_SCS_IDLE, out->notice = SSHD_SCN_FAILED, s->n_declined++;
            } else if (s->p_have && (s->p_flags & SSHD_SCF_ENDED) && (in->paused || in->busy)) {   /* (over before I could) */
                s->refused_serial = s->serial;
                send_state(s, s->serial, SSHD_SCF_DECLINED, now_ms);
                s->state = SSHD_SCS_IDLE, out->notice = SSHD_SCN_FAILED, s->n_declined++;
            } else if (in->can_start && !in->paused && !in->busy && (!in->my_room || sshd_sc_room_ok(s->desc.lroom, in->my_room == 255 ? -1 : in->my_room - 1)) &&
                       (!s->desc.nowhere || (s->desc.owner && (s->desc.asked || s->desc.plain)))) {
                /* (an unknown place and nothing of my own to start it with: only my game can begin it, and nothing says "joining") */
                s->state = SSHD_SCS_STARTING;
                out->action = SSHD_SCA_START, out->start = s->desc;
            }
            break;
        case SSHD_SCS_STARTING:
            if (in->in_event) {
                if (sshd_scene_same(&s->desc, &in->ev)) s->state = SSHD_SCS_FOLLOW, s->box_base = in->box_serial, s->n_followed++;
                else s->refused_serial = s->serial, send_state(s, s->serial, SSHD_SCF_DECLINED, now_ms), s->state = SSHD_SCS_ALONE, out->notice = s->loose ? SSHD_SCN_NONE : SSHD_SCN_ALONE, s->n_declined++;
            } else if (now_ms - s->since >= SSHD_SC_JOIN_MS) {
                s->refused_serial = s->serial;
                send_state(s, s->serial, SSHD_SCF_DECLINED, now_ms);
                s->state = SSHD_SCS_IDLE, out->notice = SSHD_SCN_FAILED, s->n_declined++;
            } else out->dim = true;
            break;
        case SSHD_SCS_LEAD:
        case SSHD_SCS_FOLLOW:
            if (!in->in_event) {
                s->ended_serial = s->serial, s->ended_until = now_ms + SSHD_SC_END_SAY_MS;
                s->ended_flags = (uint8_t)(SSHD_SCF_ENDED | (s->skip_done ? SSHD_SCF_SKIP : 0));
                send_state(s, s->serial, s->ended_flags, now_ms);
                s->state = SSHD_SCS_IDLE;
                return;
            }
            if (s->state == SSHD_SCS_LEAD && s->desc.lroom == 255 && in->ev.lroom) s->desc.lroom = in->ev.lroom;   /* (known by now) */
            if (s->state == SSHD_SCS_LEAD && in->box_open && !s->desc.talks) {   /* the first text window: the partner may now say so */
                s->desc.talks = 1;
                if (!s->p_have || !(s->p_flags & SSHD_SCF_JOINED)) send_begin(s), s->begin_at = now_ms;
            }
            if (s->state == SSHD_SCS_LEAD && (!s->p_have || (s->p_flags & SSHD_SCF_DECLINED)) && now_ms - s->begin_at >= SSHD_SC_BEGIN_MS) send_begin(s), s->begin_at = now_ms;
            in_step(s, in, now_ms, out);
            break;
        case SSHD_SCS_ALONE:
            if (!in->in_event) s->state = SSHD_SCS_IDLE;
            break;
    }
    if (s->state == SSHD_SCS_LEAD || s->state == SSHD_SCS_FOLLOW || s->state == SSHD_SCS_STARTING || s->state == SSHD_SCS_PREP) {
        uint8_t f = 0;
        if (s->state == SSHD_SCS_FOLLOW || s->state == SSHD_SCS_LEAD) f |= SSHD_SCF_JOINED;
        if (in->box_open && s->state != SSHD_SCS_PREP) f |= SSHD_SCF_WAITING;
        if (in->box_open && in->box_choice) f |= SSHD_SCF_CHOICE;
        if (in->paused || (in->busy && (s->state == SSHD_SCS_PREP))) f |= SSHD_SCF_PAUSED;
        if (s->want_skip) f |= SSHD_SCF_SKIP;
        send_state(s, s->serial, f, now_ms);
    }
}

/* ---- starting together and staying together ---- */
uint32_t sshd_scene_hash(const char *name) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 31 && name[i]; i++) h = (h ^ (uint8_t)name[i]) * 16777619u;
    return h;
}

static void gate_say(SshdGate *g, uint8_t kind, uint32_t serial, uint32_t scene, uint32_t value) {
    uint8_t b[SSHD_SC_SYNC_SIZE] = {1, kind};
    w32(b + 4, serial), w32(b + 8, scene), w32(b + 12, value);
    g->send(g->user, SSHD_EV_SC_SYNC, b, sizeof b);
}

void sshd_gate_init(SshdGate *g, SshdSceneSend send, void *user) {
    memset(g, 0, sizeof *g);
    g->send = send, g->user = user;
}

static bool same_step(uint32_t a, uint32_t b) { return !a || !b || a == b; }

bool sshd_gate_on_event(SshdGate *g, const void *data, int len, uint64_t now_ms) {
    const uint8_t *b = data;
    if (len != SSHD_SC_SYNC_SIZE || b[0] != 1) return false;
    uint32_t serial = r32(b + 4), scene = r32(b + 8), value = r32(b + 12);
    /* by the scene alone: two games that each began it by themselves carry their own serials */
    bool mine = scene == g->scene;
    switch (b[1]) {
        case SSHD_SCG_HERE:
            g->p_serial = serial, g->p_scene = scene, g->p_step = value, g->p_at = now_ms;
            mine = mine && same_step(g->step, value);
            if (mine && g->leader) {
                g->here = true;
                if (!g->holding) gate_say(g, SSHD_SCG_GO, serial, scene, 0);   /* (my GO was lost, or I gave up waiting: said again) */
            }
            break;
        case SSHD_SCG_PING:
            gate_say(g, SSHD_SCG_PONG, serial, scene, value);
            break;
        case SSHD_SCG_PONG:
            if (mine && g->leader && !g->pong) g->pong = true, g->rtt = (uint32_t)now_ms - value;
            break;
        case SSHD_SCG_GO:
            if (mine && !g->leader) g->go = true;
            break;
        case SSHD_SCG_FRAMES:
            if (!mine) break;
            g->p_frames = value, g->p_frames_at = now_ms;
            if (!g->rate_at) g->rate_at = now_ms, g->rate_frames = value;
            else if (now_ms - g->rate_at >= SSHD_SC_PACE_RATE_MS) {
                g->p_fps = value > g->rate_frames ? (uint32_t)((uint64_t)(value - g->rate_frames) * 1000 / (now_ms - g->rate_at)) : 0;
                g->rate_at = now_ms, g->rate_frames = value;
            }
            break;
        default: return false;
    }
    return true;
}

void sshd_gate_begin(SshdGate *g, uint32_t serial, uint32_t scene, uint32_t step, bool leader, uint64_t now_ms) {
    g->step = step;
    g->serial = serial, g->scene = scene, g->leader = leader, g->holding = true;
    g->since = now_ms, g->said_at = g->ping_at = g->go_at = g->release_at = 0;
    g->here = leader && g->p_at && g->p_scene == scene && same_step(step, g->p_step) && now_ms - g->p_at < 1000;   /* (still standing there: it says HERE every SSHD_SC_GATE_SAY_MS) */
    g->go = g->pong = false;
    g->rtt = 0, g->p_frames = 0, g->p_frames_at = g->frames_said_at = 0, g->paced_ms = 0;
    g->rate_frames = g->p_fps = 0, g->rate_at = 0;
}

bool sshd_gate_hold(SshdGate *g, bool give_up, uint64_t now_ms) {
    if (!g->holding) return false;
    if (give_up) return g->holding = false, g->n_given_up++, false;
    if (now_ms - g->since >= (g->leader ? SSHD_SC_GATE_MS : SSHD_SC_GATE_FOLLOW_MS)) return g->holding = false, g->n_timed_out++, false;
    if (!g->leader) {
        if (g->go) return g->holding = false, g->n_together++, false;
        if (!g->said_at || now_ms - g->said_at >= SSHD_SC_GATE_SAY_MS) gate_say(g, SSHD_SCG_HERE, g->serial, g->scene, g->step), g->said_at = now_ms;
        return true;
    }
    if (!g->here) return true;
    if (!g->go_at) {   /* the partner is there: measure, then GO (without a PONG in 300 ms: GO all the same) */
        if (!g->ping_at) g->ping_at = now_ms, g->said_at = 0;
        if (!g->pong && now_ms - g->ping_at < 300) {
            if (!g->said_at || now_ms - g->said_at >= SSHD_SC_GATE_SAY_MS) gate_say(g, SSHD_SCG_PING, g->serial, g->scene, (uint32_t)now_ms), g->said_at = now_ms;
            return true;
        }
        gate_say(g, SSHD_SCG_GO, g->serial, g->scene, 0);
        g->go_at = now_ms, g->release_at = now_ms + (g->rtt > 1000 ? 500 : g->rtt / 2);
    }
    if (now_ms < g->release_at) return true;
    return g->holding = false, g->n_together++, false;
}

uint32_t sshd_gate_pace(SshdGate *g, uint32_t frames, uint64_t now_ms) {
    if (!g->pace || g->holding || !g->serial) return 0;
    if (!g->frames_said_at || now_ms - g->frames_said_at >= SSHD_SC_PACE_SAY_MS) gate_say(g, SSHD_SCG_FRAMES, g->serial, g->scene, frames), g->frames_said_at = now_ms;
    if (!g->p_frames_at || now_ms - g->p_frames_at >= 600 || g->paced_ms >= SSHD_SC_PACE_TOTAL_MS || g->p_fps < SSHD_SC_PACE_MIN_FPS) return 0;
    int64_t ahead = (int64_t)frames - (int64_t)(g->p_frames + (now_ms - g->p_frames_at) * 6 / 100);   /* (it has run on since: 60 a second at most) */
    if (ahead <= SSHD_SC_PACE_SLACK || ahead > SSHD_SC_PACE_FAR) return 0;
    uint32_t ms = (uint32_t)(ahead - SSHD_SC_PACE_SLACK);
    if (ms > SSHD_SC_PACE_STEP_MS) ms = SSHD_SC_PACE_STEP_MS;
    if (ms > SSHD_SC_PACE_TOTAL_MS - g->paced_ms) ms = SSHD_SC_PACE_TOTAL_MS - g->paced_ms;
    g->paced_ms += ms;
    return ms;
}
