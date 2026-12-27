// Session plan: see plan.h. The model, the files, and the decisions a device takes from a locked plan.
// Ported from the sister Breath of the Wild project's runtime/plan.c: the model, text format, files, reservation and "plan from another device" logic are
// kept; the parts only that game needs (host-first over co-op peers, the split-screen host, Link/Zelda tint, settings and compute_app coupling) are left out or replaced by
// plan_set_host() (see PORTED.md).
#include "plan.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#else
#include <direct.h>
#endif
#include <sys/stat.h>
#include <time.h>

#include "../stream/net_shim.h"

void plan_net_start(void);
void plan_net_stop(void);
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static Plan cur;                 // (m) the current plan
static bool loaded, started;
static PlanOffer offer;          // (m) a plan that waits for a yes
static Plan offer_plan;
static char notice_text[240];    // (m) "Session plan from X: you are Y on Z"
static PlanHost host;            // set once by plan_set_host
static char host_name[PLAN_NAME];
static void (*logger)(const char *line);

void plan_set_logger(void (*fn)(const char *line)) { logger = fn; }
void plan_log(const char *fmt, ...) {
    char t[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    size_t l = strlen(t);
    while (l && (t[l - 1] == '\n' || t[l - 1] == '\r')) t[--l] = 0;
    if (logger) logger(t);
    else fprintf(stderr, "%s\n", t);
}
#define LOG plan_log

void plan_set_host(const PlanHost *h) {
    pthread_mutex_lock(&m);
    host = *h;
    snprintf(host_name, sizeof host_name, "%s", h->device_name ? h->device_name : "");
    host.device_name = host_name;
    pthread_mutex_unlock(&m);
}
const PlanHost *plan_host(void) { return &host; }

bool plan_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SSHD_PLAN");
        on = e && *e ? atoi(e) != 0 : 1;
        if (!on) LOG("[plan] off: SSHD_PLAN=0 (no session plan, no planner decisions)\n");
    }
    return on != 0;
}

uint64_t plan_my_id(void) { return host.device_id; }
void plan_my_name(char out[PLAN_NAME]) { snprintf(out, PLAN_NAME, "%s", host_name[0] ? host_name : "this device"); }
int plan_my_role(void) { return host.role ? host.role : PLAN_ROLE_COMPUTE; }
int plan_my_slots(void) { return host.slots > 0 ? host.slots : (plan_my_role() == PLAN_ROLE_HEADSET ? 1 : 4); }
static const char *data_dir(void) { return host.data_dir && host.data_dir[0] ? host.data_dir : "."; }

// ------------------------------------------------------------------ small helpers
static uint64_t mix64(uint64_t x) {
    x ^= x >> 33, x *= 0xff51afd7ed558ccdull, x ^= x >> 33, x *= 0xc4ceb9fe1a85ec53ull, x ^= x >> 33;
    return x;
}
static uint64_t new_id(void) {
    uint64_t id = mix64((uint64_t)time(NULL) * 0x9E3779B97F4A7C15ull ^ ns_now_us() ^ mix64(plan_my_id()));
    return id ? id : 1;
}
static void clean_name(char *dst, size_t cap, const char *src) {   // printable, no separators the text format uses
    size_t j = 0;
    for (const char *s = src; *s && j + 1 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f || c == '|' || c == '=' || c == '\\') continue;
        if (c >= 0x80) {   // (UTF-8: whole characters only)
            int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
            if (j + (size_t)n >= cap) break;
            for (int i = 0; i < n && s[i]; i++) dst[j++] = s[i];
            s += n - 1;
            continue;
        }
        dst[j++] = (char)c;
    }
    while (j && dst[j - 1] == ' ') j--;
    dst[j] = 0;
    char *b = dst;
    while (*b == ' ') b++;
    if (b != dst) memmove(dst, b, strlen(b) + 1);
}
static bool name_eq(const char *a, const char *b) {
#ifdef _WIN32
    return a[0] && !_stricmp(a, b);
#else
    return a[0] && !strcasecmp(a, b);
#endif
}

// ------------------------------------------------------------------ the model
// The device a player's GAME runs on: the compute (PC / phone), or for a standalone headset the headset itself; 0 = not chosen yet.
static uint64_t plan_dev(const PlanPlayer *q) { return q->render == PLAN_RENDER_HEADSET ? q->headset_id : q->compute_id; }
void plan_fix(Plan *p) {
    if (p->nplayers < 1) p->nplayers = 1;
    if (p->nplayers > PLAN_MAX) p->nplayers = PLAN_MAX;
    clean_name(p->name, sizeof p->name, p->name);
    for (int i = PLAN_MAX; i-- > p->nplayers;) memset(&p->p[i], 0, sizeof p->p[i]);
    for (int i = 0; i < p->nplayers; i++) {
        PlanPlayer *q = &p->p[i];
        char t[PLAN_NAME];
        clean_name(t, sizeof t, q->name);
        if (!t[0]) snprintf(t, sizeof t, "Player %d", i + 1);
        snprintf(q->name, sizeof q->name, "%s", t);
        clean_name(q->headset_name, sizeof q->headset_name, q->headset_name);
        clean_name(q->compute_name, sizeof q->compute_name, q->compute_name);
        if (q->character < 0 || q->character >= PLAN_CHAR_COUNT) q->character = PLAN_CHAR_LINK;
        q->vr = q->vr ? 1 : 0;
        if (q->render < PLAN_RENDER_PC || q->render > PLAN_RENDER_HEADSET) q->render = PLAN_RENDER_PC;
        if (q->save_slot < 1 || q->save_slot > PLAN_SAVE_SLOTS) q->save_slot = 1;   // game file 1..3 of wiiking2.sav (0 = an older plan text: file 1)
        if (q->input < PLAN_IN_HEADSET || q->input > PLAN_IN_KEYBOARD) q->input = q->vr ? PLAN_IN_HEADSET : PLAN_IN_GAMEPAD;
        if (q->vr) q->input = PLAN_IN_HEADSET;                        // VR: the headset's controllers
        else if (q->input == PLAN_IN_HEADSET) q->input = PLAN_IN_GAMEPAD;   // flat: gamepad or keyboard
        q->kat = q->vr && q->kat ? 1 : 0;                              // the treadmill steers a VR player only
        if (q->input != PLAN_IN_GAMEPAD) q->pad = 0;
        else if (q->pad < 0 || q->pad > 4) q->pad = 0;
        if (!q->vr) q->headset_id = 0, q->headset_name[0] = 0;
        if (q->render == PLAN_RENDER_HEADSET) q->compute_id = 0;       // standalone: no compute
        if (!q->headset_id) q->headset_name[0] = 0;
        if (!q->compute_id) q->compute_name[0] = 0;
        if (q->group < 0 || q->group >= PLAN_MAX) q->group = 0;
    }
    // one world on one device is ONE game and ONE save: its players all use the save file of the first of them
    for (int i = 0; i < p->nplayers; i++) {
        uint64_t di = plan_dev(&p->p[i]);
        if (!di) continue;
        for (int j = 0; j < i; j++)
            if (p->p[j].group == p->p[i].group && plan_dev(&p->p[j]) == di) { p->p[i].save_slot = p->p[j].save_slot; break; }
    }
    // slots: 1.. among the players on the same compute
    for (int i = 0; i < p->nplayers; i++) {
        PlanPlayer *q = &p->p[i];
        q->slot = 0;
        if (!q->compute_id) continue;
        int n = 1;
        for (int j = 0; j < i; j++) n += p->p[j].compute_id == q->compute_id;
        q->slot = n;
    }
    // hosts: a valid player of the group, else the first of it; -1 for a group nobody is in
    for (int g = 0; g < PLAN_MAX; g++) {
        int h = p->host[g];
        if (h < 0 || h >= p->nplayers || p->p[h].group != g) {
            h = -1;
            for (int i = 0; i < p->nplayers; i++) if (p->p[i].group == g) { h = i; break; }
        }
        p->host[g] = h;
    }
}

void plan_make_default(Plan *p, int players) {
    memset(p, 0, sizeof *p);
    if (players < 1) players = 1;
    if (players > PLAN_MAX) players = PLAN_MAX;
    p->nplayers = players;
    uint64_t me = plan_my_id();
    char mn[PLAN_NAME];
    plan_my_name(mn);
    bool headset = plan_my_role() == PLAN_ROLE_HEADSET;
    for (int i = 0; i < players; i++) {
        PlanPlayer *q = &p->p[i];
        snprintf(q->name, sizeof q->name, "Player %d", i + 1);
        q->character = i % 2 ? PLAN_CHAR_ZELDA : PLAN_CHAR_LINK;
        q->group = i / 2;                 // (a world holds one Link and one Zelda: players 3 and 4 start a second world)
        q->save_slot = 1 + i / 2;         // game file 1.. in wiiking2.sav; one per world
        if (headset) {   // (on a headset: the first player is this headset, VR and standalone; the others are chosen)
            q->vr = 1, q->input = PLAN_IN_HEADSET, q->render = PLAN_RENDER_HEADSET;
            if (i == 0) q->headset_id = me, snprintf(q->headset_name, sizeof q->headset_name, "%s", mn);
        } else {         // (on a PC / phone: everyone plays here flat, the first with the keyboard, the others on gamepads)
            q->vr = 0, q->render = PLAN_RENDER_PC;
            q->input = i == 0 ? PLAN_IN_KEYBOARD : PLAN_IN_GAMEPAD;
            q->pad = i == 0 ? 0 : i;
            q->compute_id = me, snprintf(q->compute_name, sizeof q->compute_name, "%s", mn);
        }
    }
    for (int g = 0; g < PLAN_MAX; g++) p->host[g] = -1;
    p->host[0] = 0;
    plan_fix(p);
}

bool plan_validate(const Plan *p, char *why, size_t cap) {
    char w[160] = "";
    // Rules (also in sshd/docs/save-format.md / PORTED.md): 1..PLAN_MAX players; a world (group) holds one Link and at most one Zelda, so at most 2 players, and
    // never Zelda alone (she is the guest of Link's game: a solo Zelda is NOT allowed); save_slot is the game file 1..PLAN_SAVE_SLOTS of wiiking2.sav; the players of one
    // world on one device are one game and must use the same file; different worlds on one device must use different files; on different devices anything goes.
    if (p->nplayers < 1 || p->nplayers > PLAN_MAX) snprintf(w, sizeof w, "A plan has 1 to %d players (this one has %d).", PLAN_MAX, p->nplayers);
    for (int i = 0; i < p->nplayers && i < PLAN_MAX && !w[0]; i++) {
        if (p->p[i].save_slot < 1 || p->p[i].save_slot > PLAN_SAVE_SLOTS) snprintf(w, sizeof w, "%s: the save file must be 1 to %d.", p->p[i].name, PLAN_SAVE_SLOTS);
        if (p->p[i].group < 0 || p->p[i].group >= PLAN_MAX) snprintf(w, sizeof w, "%s: the world number must be 0 to %d.", p->p[i].name, PLAN_MAX - 1);
    }
    for (int g = 0; g < PLAN_MAX && !w[0]; g++) {
        int n = 0, links = 0, zeldas = 0;
        for (int i = 0; i < p->nplayers && i < PLAN_MAX; i++) if (p->p[i].group == g) n++, links += p->p[i].character == PLAN_CHAR_LINK, zeldas += p->p[i].character == PLAN_CHAR_ZELDA;
        if (n > 2) snprintf(w, sizeof w, "A world holds two players at most (Link and Zelda); %d are in world %d: move some to another world.", n, g + 1);
        else if (n > 0 && zeldas > 0 && links == 0) snprintf(w, sizeof w, "Zelda cannot play alone: world %d needs a Link.", g + 1);
    }
    for (int i = 0; i < p->nplayers && i < PLAN_MAX && !w[0]; i++) {
        const PlanPlayer *q = &p->p[i];
        if (q->vr && !q->headset_id) snprintf(w, sizeof w, "%s plays in VR but has no headset yet: pick one.", q->name);
        else if (q->render == PLAN_RENDER_HEADSET && !q->vr) snprintf(w, sizeof w, "%s is flat: pick the PC or phone that renders for them.", q->name);
        else if (q->render != PLAN_RENDER_HEADSET && !q->compute_id) snprintf(w, sizeof w, "%s: pick the PC or phone that renders (or choose their own headset).", q->name);
        else if (q->kat && !q->vr) snprintf(w, sizeof w, "%s: the treadmill needs VR.", q->name);
        for (int j = 0; j < i && !w[0]; j++) {
            const PlanPlayer *o = &p->p[j];
            if (name_eq(q->name, o->name)) snprintf(w, sizeof w, "Two players are called %s: names must differ.", q->name);
            else if (q->vr && o->vr && q->headset_id && q->headset_id == o->headset_id)
                snprintf(w, sizeof w, "%s and %s have the same headset.", o->name, q->name);
            else if (q->input == PLAN_IN_GAMEPAD && o->input == PLAN_IN_GAMEPAD && q->pad && q->pad == o->pad && q->compute_id == o->compute_id)
                snprintf(w, sizeof w, "%s and %s use the same gamepad.", o->name, q->name);
            else if (q->input == PLAN_IN_KEYBOARD && o->input == PLAN_IN_KEYBOARD && q->compute_id == o->compute_id)
                snprintf(w, sizeof w, "%s and %s both use the keyboard of %s.", o->name, q->name, q->compute_name[0] ? q->compute_name : "one device");
            else if (q->group == o->group && q->character == o->character)
                snprintf(w, sizeof w, "%s and %s are in one world: one must be Link and the other Zelda.", o->name, q->name);
            else if (q->group != o->group && q->save_slot == o->save_slot && plan_dev(q) && plan_dev(q) == plan_dev(o))
                snprintf(w, sizeof w, "%s and %s are in different worlds on %s but use the same save file (%d).", o->name, q->name, q->compute_name[0] ? q->compute_name : q->headset_name[0] ? q->headset_name : "one device", q->save_slot);
            else if (q->group == o->group && q->save_slot != o->save_slot && plan_dev(q) && plan_dev(q) == plan_dev(o))
                snprintf(w, sizeof w, "%s and %s are in one world on %s: one game, so they must use the same save file.", o->name, q->name, q->compute_name[0] ? q->compute_name : q->headset_name[0] ? q->headset_name : "one device");
        }
    }
    if (why) snprintf(why, cap, "%s", w);
    return !w[0];
}

void plan_summary(const Plan *p, char *out, size_t cap) {
    char names[160] = "";
    for (int i = 0; i < p->nplayers; i++) snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", i ? ", " : "", p->p[i].name);
    int groups = 0, seen[PLAN_MAX] = {0};
    for (int i = 0; i < p->nplayers; i++) if (!seen[p->p[i].group]++) groups++;
    snprintf(out, cap, "%s: %d %s, %s", names, p->nplayers, p->nplayers == 1 ? "player" : "players",
             p->nplayers == 1 ? "one world" : groups == 1 ? "one world" : groups == p->nplayers ? "separate worlds" : "worlds shared in groups");
}

// ------------------------------------------------------------------ the text
int plan_to_text(const Plan *p, char *out, size_t cap) {
    int n = snprintf(out, cap, "sshdplan 1\nid=%016llx\nname=%s\nversion=%u\nstamp=%llu\nlocked=%d\nsender=%016llx\nsender_name=%s\nplayers=%d\n", (unsigned long long)p->id,
                     p->name, (unsigned)p->version, (unsigned long long)p->stamp, p->locked ? 1 : 0, (unsigned long long)p->sender_id, p->sender_name, p->nplayers);
    for (int i = 0; i < p->nplayers && n > 0 && (size_t)n < cap; i++) {
        const PlanPlayer *q = &p->p[i];
        n += snprintf(out + n, cap - (size_t)n, "p=%s|%d|%d|%c|%d|%016llx|%s|%016llx|%s|%d|%d|%d|%d|%d\n", q->name, q->character, q->vr,
                      q->input == PLAN_IN_GAMEPAD ? 'g' : q->input == PLAN_IN_KEYBOARD ? 'k' : 'h', q->pad, (unsigned long long)q->headset_id, q->headset_name,
                      (unsigned long long)q->compute_id, q->compute_name, q->slot, q->group, q->render, q->save_slot, q->kat);
    }
    if (n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, "host=%d,%d,%d,%d\n", p->host[0], p->host[1], p->host[2], p->host[3]);
    return n > 0 && (size_t)n < cap ? n : 0;
}

bool plan_from_text(const char *text, Plan *out) {
    if (strncmp(text, "sshdplan 1", 10)) return false;
    Plan p;
    memset(&p, 0, sizeof p);
    for (int g = 0; g < PLAN_MAX; g++) p.host[g] = -1;
    int np = 0;
    const char *s = text;
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        char line[400];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, s, len), line[len] = 0;
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
        s = e ? e + 1 : s + strlen(s);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "id")) p.id = strtoull(v, NULL, 16);
        else if (!strcmp(k, "name")) snprintf(p.name, sizeof p.name, "%s", v);
        else if (!strcmp(k, "version")) p.version = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(k, "stamp")) p.stamp = strtoull(v, NULL, 10);
        else if (!strcmp(k, "locked")) p.locked = atoi(v) != 0;
        else if (!strcmp(k, "sender")) p.sender_id = strtoull(v, NULL, 16);
        else if (!strcmp(k, "sender_name")) snprintf(p.sender_name, sizeof p.sender_name, "%s", v);
        else if (!strcmp(k, "players")) p.nplayers = atoi(v);
        else if (!strcmp(k, "host")) sscanf(v, "%d,%d,%d,%d", &p.host[0], &p.host[1], &p.host[2], &p.host[3]);
        else if (!strcmp(k, "p") && np >= PLAN_MAX) return false;   // too many players: refused, never cut off silently
        else if (!strcmp(k, "p")) {
            PlanPlayer *q = &p.p[np];
            char buf[400], *f[14];
            snprintf(buf, sizeof buf, "%s", v);
            int nf = 0;
            f[nf++] = buf;
            for (char *c = buf; *c && nf < 14; c++) if (*c == '|') *c = 0, f[nf++] = c + 1;
            if (nf < 14) continue;
            snprintf(q->name, sizeof q->name, "%s", f[0]);
            q->character = atoi(f[1]), q->vr = atoi(f[2]);
            q->input = f[3][0] == 'g' ? PLAN_IN_GAMEPAD : f[3][0] == 'k' ? PLAN_IN_KEYBOARD : PLAN_IN_HEADSET;
            q->pad = atoi(f[4]);
            q->headset_id = strtoull(f[5], NULL, 16);
            snprintf(q->headset_name, sizeof q->headset_name, "%s", f[6]);
            q->compute_id = strtoull(f[7], NULL, 16);
            snprintf(q->compute_name, sizeof q->compute_name, "%s", f[8]);
            q->slot = atoi(f[9]), q->group = atoi(f[10]), q->render = atoi(f[11]), q->save_slot = atoi(f[12]), q->kat = atoi(f[13]);
            np++;
        }
    }
    if (np < 1) return false;
    p.nplayers = np;
    plan_fix(&p);
    *out = p;
    return true;
}

// ------------------------------------------------------------------ files
static void mkdirs_p(const char *path) {
    char t[900];
    snprintf(t, sizeof t, "%s", path);
    for (char *c = t + 1; *c; c++)
        if (*c == '/' || *c == '\\') {
            char k = *c;
            *c = 0;
#ifdef _WIN32
            _mkdir(t);
#else
            mkdir(t, 0777);
#endif
            *c = k;
        }
#ifdef _WIN32
    _mkdir(t);
#else
    mkdir(t, 0777);
#endif
}
static void file_path(const char *rel, char *out, size_t cap) { snprintf(out, cap, "%s/%s", data_dir(), rel); }
static bool write_text(const char *rel, const Plan *p) {
    static char txt[2048];
    if (!plan_to_text(p, txt, sizeof txt)) return false;
    char path[900];
    file_path(rel, path, sizeof path);
    char dir[900];
    snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0, mkdirs_p(dir);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs("# Session plan (sshd/plan/plan.h): the same text on every platform, and what the devices send each other\n", f);
    fputs(txt, f);
    fclose(f);
    return true;
}
static bool read_text(const char *rel, Plan *p) {
    static char txt[4096];
    char path[900];
    file_path(rel, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(txt, 1, sizeof txt - 1, f);
    fclose(f);
    txt[n] = 0;
    const char *b = strstr(txt, "sshdplan 1");
    return b && plan_from_text(b, p);
}
static void save_current(void) {   // (m held)
    if (!write_text("plan.ini", &cur)) LOG("[plan] could not write plan.ini\n");
}

static void load_once(void) {
    if (loaded) return;
    loaded = true;
    if (read_text("plan.ini", &cur)) {
        LOG("[plan] plan.ini: \"%s\" v%u %s, %d players\n", cur.name, (unsigned)cur.version, cur.locked ? "locked" : "draft", cur.nplayers);
    } else {
        memset(&cur, 0, sizeof cur);
        for (int g = 0; g < PLAN_MAX; g++) cur.host[g] = -1;
    }
    const char *e = getenv("SSHD_PLAN_FILE");
    if (e) {   // (a test run / a split-screen worker: the plan of the main app, read as it is)
        Plan t;
        FILE *f = fopen(e, "rb");
        if (f) {
            static char txt[4096];
            size_t n = fread(txt, 1, sizeof txt - 1, f);
            fclose(f);
            txt[n] = 0;
            const char *b = strstr(txt, "sshdplan 1");
            if (b && plan_from_text(b, &t)) { cur = t; LOG("[plan] SSHD_PLAN_FILE %s: \"%s\" v%u %s\n", e, cur.name, (unsigned)cur.version, cur.locked ? "locked" : "draft"); }
        }
    }
}

void plan_stop(void) { plan_net_stop(); pthread_mutex_lock(&m); started = false; pthread_mutex_unlock(&m); }

void plan_start(void) {
    if (!plan_enabled()) return;
    pthread_mutex_lock(&m);
    load_once();
    bool first = !started;
    started = true;
    pthread_mutex_unlock(&m);
    if (!first) return;
    plan_net_start();
}

void plan_get(Plan *out) {
    pthread_mutex_lock(&m);
    load_once();
    *out = cur;
    pthread_mutex_unlock(&m);
}
bool plan_active(void) {
    if (!plan_enabled()) return false;
    pthread_mutex_lock(&m);
    load_once();
    bool a = cur.locked && cur.id;
    pthread_mutex_unlock(&m);
    return a;
}

void plan_edit(const Plan *p) {
    pthread_mutex_lock(&m);
    load_once();
    if (cur.locked) { pthread_mutex_unlock(&m); return; }
    Plan t = *p;
    t.locked = false;
    t.id = cur.id, t.version = cur.version, t.stamp = cur.stamp;
    plan_fix(&t);
    cur = t;
    save_current();
    pthread_mutex_unlock(&m);
}

bool plan_lock(void) {
    char why[160];
    pthread_mutex_lock(&m);
    load_once();
    plan_fix(&cur);
    if (!plan_validate(&cur, why, sizeof why)) {
        pthread_mutex_unlock(&m);
        LOG("[plan] cannot lock in: %s\n", why);
        return false;
    }
    if (!cur.id) cur.id = new_id();
    cur.locked = true;
    cur.version++;
    cur.stamp = (uint64_t)time(NULL);
    cur.sender_id = plan_my_id();
    plan_my_name(cur.sender_name);
    if (!cur.name[0]) {
        char s[160];
        plan_summary(&cur, s, sizeof s);
        char nm[PLAN_TITLE] = "";
        for (int i = 0; i < cur.nplayers && strlen(nm) + strlen(cur.p[i].name) + 3 < sizeof nm; i++) snprintf(nm + strlen(nm), sizeof nm - strlen(nm), "%s%s", i ? " + " : "", cur.p[i].name);
        snprintf(cur.name, sizeof cur.name, "%s", nm);
    }
    save_current();
    write_text("plans/_last.ini", &cur);
    Plan t = cur;
    pthread_mutex_unlock(&m);
    LOG("[plan] locked in \"%s\" v%u: %d players (id %016llx), sent to the devices of it\n", t.name, (unsigned)t.version, t.nplayers, (unsigned long long)t.id);
    plan_net_send_plan();
    return true;
}

void plan_unlock(void) {
    pthread_mutex_lock(&m);
    load_once();
    if (!cur.locked) { pthread_mutex_unlock(&m); return; }
    cur.locked = false;
    cur.version++;
    cur.stamp = (uint64_t)time(NULL);
    cur.sender_id = plan_my_id();
    plan_my_name(cur.sender_name);
    save_current();
    Plan t = cur;
    pthread_mutex_unlock(&m);
    LOG("[plan] unlocked \"%s\" v%u: ended here and on every device of it\n", t.name, (unsigned)t.version);
    plan_net_send_plan();
}

// ---- presets
static void preset_file(const char *name, char *out, size_t cap) {
    char n[PLAN_TITLE];
    size_t j = 0;
    for (const char *s = name; *s && j + 1 < sizeof n; s++) n[j++] = isalnum((unsigned char)*s) || *s == ' ' || *s == '-' || *s == '_' || (unsigned char)*s >= 0x80 ? *s : '_';
    n[j] = 0;
    snprintf(out, cap, "plans/%s.ini", n);
}
bool plan_preset_save(const Plan *p, const char *name) {
    if (!name || !*name) return false;
    Plan t = *p;
    t.locked = false;
    snprintf(t.name, sizeof t.name, "%s", name);
    plan_fix(&t);
    char rel[200];
    preset_file(name, rel, sizeof rel);
    bool ok = write_text(rel, &t);
    LOG("[plan] saved as \"%s\": %s\n", name, ok ? "ok" : "failed");
    return ok;
}
bool plan_preset_load(const char *name, Plan *out) {
    char rel[200];
    preset_file(name, rel, sizeof rel);
    Plan t;
    if (!read_text(rel, &t)) return false;
    t.locked = false, t.id = 0, t.version = 0, t.stamp = 0;
    snprintf(t.name, sizeof t.name, "%s", name);
    plan_fix(&t);
    *out = t;
    return true;
}
bool plan_preset_delete(const char *name) {
    char rel[200], path[900];
    preset_file(name, rel, sizeof rel);
    file_path(rel, path, sizeof path);
    bool ok = remove(path) == 0;
    LOG("[plan] deleted preset \"%s\": %s\n", name, ok ? "ok" : "no");
    return ok;
}
int plan_presets(char names[][PLAN_TITLE], int max) {
    char dir[900];
    file_path("plans", dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct { char n[PLAN_TITLE]; time_t t; } e[32];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t l = strlen(de->d_name);
        if (l < 5 || strcmp(de->d_name + l - 4, ".ini") || de->d_name[0] == '_' || n >= 32) continue;
        char path[1000];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st)) continue;
        snprintf(e[n].n, sizeof e[n].n, "%.*s", (int)(l - 4 < PLAN_TITLE - 1 ? l - 4 : PLAN_TITLE - 1), de->d_name);
        e[n++].t = st.st_mtime;
    }
    closedir(d);
    for (int i = 1; i < n; i++)   // (newest first)
        for (int j = i; j > 0 && e[j].t > e[j - 1].t; j--) { __typeof__(e[0]) t = e[j]; e[j] = e[j - 1]; e[j - 1] = t; }
    if (n > max) n = max;
    for (int i = 0; i < n; i++) snprintf(names[i], PLAN_TITLE, "%s", e[i].n);
    return n;
}
bool plan_last(Plan *out, char *line, size_t cap) {
    Plan t;
    if (!read_text("plans/_last.ini", &t)) return false;
    t.locked = false, t.id = 0, t.version = 0, t.stamp = 0;
    if (line) plan_summary(&t, line, cap);
    *out = t;
    return true;
}

// ------------------------------------------------------------------ who is who
int plan_player_of_device(const Plan *p, uint64_t id, int skip) {
    if (!id) return -1;
    for (int i = 0; i < p->nplayers; i++) {
        const PlanPlayer *q = &p->p[i];
        if (q->compute_id == id || (q->vr && q->headset_id == id)) {
            if (skip-- <= 0) return i;
        }
    }
    return -1;
}
bool plan_player_on_me(const Plan *p, int idx) {
    if (idx < 0 || idx >= p->nplayers) return false;
    uint64_t me = plan_my_id();
    const PlanPlayer *q = &p->p[idx];
    if (q->compute_id) return q->compute_id == me;
    return q->vr && q->headset_id == me;   // (standalone: the player's own headset)
}
int plan_players_here(const Plan *p, int out[PLAN_MAX]) {
    int n = 0;
    for (int i = 0; i < p->nplayers; i++) if (plan_player_on_me(p, i)) out[n++] = i;
    return n;
}
int plan_my_player(const Plan *p) {
    uint64_t me = plan_my_id();
    int idx = plan_player_of_device(p, me, 0);
    return idx;
}
int plan_group_size(const Plan *p, int g) {
    int n = 0;
    for (int i = 0; i < p->nplayers; i++) n += p->p[i].group == g;
    return n;
}

// The player this device plays in the current plan; -1 none
static int my_index(const Plan *p) {
    int here[PLAN_MAX];
    if (plan_players_here(p, here) > 0) return here[0];
    return plan_my_player(p);
}
// How the player on this device is set in a LOCKED plan: Link / Zelda, VR or flat, save slot, treadmill. false: no plan decides (the settings do).
bool plan_my_look(int *character, int *vr, int *save_slot, int *kat) {
    if (!plan_enabled()) return false;
    Plan p;
    plan_get(&p);
    if (!p.locked || !p.id) return false;
    int i = my_index(&p);
    if (i < 0) return false;
    if (character) *character = p.p[i].character;
    if (vr) *vr = p.p[i].vr;
    if (save_slot) *save_slot = p.p[i].save_slot;
    if (kat) *kat = p.p[i].kat;
    return true;
}
bool plan_my_player_name(char *out, size_t cap) {
    if (!plan_enabled()) return false;
    Plan p;
    plan_get(&p);
    if (!p.locked || !p.id) return false;
    int i = my_index(&p);
    if (i < 0) return false;
    snprintf(out, cap, "%s", p.p[i].name);
    return true;
}

// ------------------------------------------------------------------ reservation and the planned compute
bool plan_admit(uint64_t hid, const char *hname, char *msg, size_t cap) {
    if (!plan_enabled()) return true;
    Plan p;
    plan_get(&p);
    if (!p.locked || !p.id) return true;
    uint64_t me = plan_my_id();
    int here[PLAN_MAX], nh = 0;
    for (int i = 0; i < p.nplayers; i++) if (p.p[i].compute_id == me) here[nh++] = i;
    if (nh == 0) return true;   // (not in the plan: open as always)
    for (int k = 0; k < nh; k++) {
        const PlanPlayer *q = &p.p[here[k]];
        if (q->vr && (!q->headset_id || q->headset_id == hid)) {
            LOG("[plan] %s may connect: it is planned for %s\n", hname && *hname ? hname : "a headset", q->name);
            return true;
        }
    }
    // refused: who is it reserved for, and where should this headset go?
    const PlanPlayer *res = &p.p[here[0]];
    int mine = -1;
    for (int i = 0; i < p.nplayers; i++) if (p.p[i].vr && p.p[i].headset_id == hid) mine = i;
    if (mine >= 0 && p.p[mine].compute_id && p.p[mine].compute_id != me)
        snprintf(msg, cap, "Reserved for %s - use %s.", res->name, p.p[mine].compute_name[0] ? p.p[mine].compute_name : "your planned compute");
    else if (mine >= 0 && !p.p[mine].compute_id)
        snprintf(msg, cap, "Reserved for %s - %s plays on its own headset.", res->name, p.p[mine].name);
    else snprintf(msg, cap, "Reserved for %s (session plan \"%s\").", res->name, p.name);
    LOG("[plan] %s refused: %s\n", hname && *hname ? hname : "a headset", msg);
    return false;
}

bool plan_reserved_for(char *who, size_t wcap, char *headset, size_t hcap) {
    if (!plan_enabled()) return false;
    Plan p;
    plan_get(&p);
    if (!p.locked || !p.id) return false;
    uint64_t me = plan_my_id();
    for (int i = 0; i < p.nplayers; i++)
        if (p.p[i].compute_id == me && p.p[i].vr) {
            snprintf(who, wcap, "%s", p.p[i].name), snprintf(headset, hcap, "%s", p.p[i].headset_name);
            return true;
        }
    return false;
}

bool plan_my_compute(uint64_t *id, char *name, size_t cap) {
    if (!plan_enabled()) return false;
    Plan p;
    plan_get(&p);
    if (!p.locked || !p.id) return false;
    uint64_t me = plan_my_id();
    for (int i = 0; i < p.nplayers; i++) {
        const PlanPlayer *q = &p.p[i];
        if (q->vr && q->headset_id == me && q->compute_id && q->compute_id != me) {
            *id = q->compute_id;
            snprintf(name, cap, "%s", q->compute_name);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ plans from other devices (plan_net.c)
static bool sender_known(uint64_t id) {
    if (!id) return false;
    if (host.is_trusted && host.is_trusted(host.ctx, id)) return true;
    char path[900];
    file_path("plan-trust.txt", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char l[64];
    bool ok = false;
    while (fgets(l, sizeof l, f)) ok |= strtoull(l, NULL, 16) == id;
    fclose(f);
    return ok;
}
static void remember_sender(uint64_t id) {
    if (sender_known(id)) return;
    char path[900];
    file_path("plan-trust.txt", path, sizeof path);
    FILE *f = fopen(path, "ab");
    if (!f) return;
    fprintf(f, "%016llx\n", (unsigned long long)id);
    fclose(f);
}
static bool plan_has_device(const Plan *p, uint64_t id) {
    for (int i = 0; i < p->nplayers; i++) if (p->p[i].compute_id == id || p->p[i].headset_id == id) return true;
    return false;
}
// "you are <player> on <compute>" for the card
static void you_text(const Plan *p, char *you, size_t ycap, char *on, size_t ocap) {
    you[0] = on[0] = 0;
    int idx = plan_player_of_device(p, plan_my_id(), 0);
    if (idx < 0) return;
    snprintf(you, ycap, "%s", p->p[idx].name);
    if (p->p[idx].compute_id == plan_my_id() || !p->p[idx].compute_id) snprintf(on, ocap, "this device");
    else snprintf(on, ocap, "%s", p->p[idx].compute_name);
}
static void adopt(const Plan *np, const char *from_name) {   // (m held)
    cur = *np;
    save_current();
    if (np->locked) write_text("plans/_last.ini", &cur);
    char you[PLAN_NAME], on[PLAN_NAME];
    you_text(np, you, sizeof you, on, sizeof on);
    if (!np->locked) snprintf(notice_text, sizeof notice_text, "%s ended the session plan.", from_name);
    else if (you[0]) snprintf(notice_text, sizeof notice_text, "Session plan from %s: you are %s on %s.", from_name, you, on);
    else snprintf(notice_text, sizeof notice_text, "Session plan from %s: this device is not in it.", from_name);
    LOG("[plan] took the plan \"%s\" v%u (%s) from %s%s%s\n", np->name, (unsigned)np->version, np->locked ? "locked" : "unlocked", from_name, you[0] ? ": you are " : "", you);
}

// Called by the LAN thread for a plan datagram. Latest version wins; a plan that does not include this device is dropped (unless it ends the one it holds).
void plan_receive(const Plan *np, uint64_t from_id, const char *from_name) {
    if (!plan_enabled() || np->sender_id == plan_my_id()) return;
    pthread_mutex_lock(&m);
    load_once();
    bool newer = np->id == cur.id ? np->version > cur.version : (np->stamp > cur.stamp || !cur.id);
    bool mine = plan_has_device(np, plan_my_id());
    if (!np->locked && offer.pending && offer_plan.id == np->id && np->version > offer_plan.version) {   // (the sender ended the plan I was asked about)
        LOG("[plan] %s ended the plan it asked about: the question is gone\n", from_name);
        memset(&offer, 0, sizeof offer);
    }
    if (!newer || (!mine && np->id != cur.id) || (!np->locked && np->id != cur.id)) { pthread_mutex_unlock(&m); return; }
    if (np->id == cur.id && cur.id) {   // (an update of the plan I hold: the sender is the one I took it from or a device of it)
        adopt(np, from_name);
        pthread_mutex_unlock(&m);
        return;
    }
    if (sender_known(from_id)) {
        adopt(np, from_name);
        pthread_mutex_unlock(&m);
        return;
    }
    if (offer.pending && offer_plan.id == np->id && offer_plan.version >= np->version) { pthread_mutex_unlock(&m); return; }
    offer_plan = *np;
    memset(&offer, 0, sizeof offer);
    offer.pending = true;
    snprintf(offer.from, sizeof offer.from, "%s", from_name);
    plan_summary(np, offer.line, sizeof offer.line);
    you_text(np, offer.you, sizeof offer.you, offer.on, sizeof offer.on);
    offer.you_are = offer.you[0] != 0;
    offer.plan_id = np->id, offer.plan_version = np->version;
    LOG("[plan] a plan from %s (not a device this one knows): asking \"%s\"\n", from_name, offer.line);
    pthread_mutex_unlock(&m);
}
void plan_offer_get(PlanOffer *out) {
    pthread_mutex_lock(&m);
    *out = offer;
    pthread_mutex_unlock(&m);
}
void plan_offer_answer(bool accept) {
    pthread_mutex_lock(&m);
    if (offer.pending) {
        if (accept) {
            remember_sender(offer_plan.sender_id);
            adopt(&offer_plan, offer.from);
        } else LOG("[plan] the plan from %s was not accepted (Not now)\n", offer.from);
        memset(&offer, 0, sizeof offer);
    }
    pthread_mutex_unlock(&m);
}
bool plan_notice_get(char *out, size_t cap) {
    pthread_mutex_lock(&m);
    bool has = notice_text[0] != 0;
    if (has) snprintf(out, cap, "%s", notice_text);
    pthread_mutex_unlock(&m);
    return has;
}
void plan_notice_clear(void) {
    pthread_mutex_lock(&m);
    notice_text[0] = 0;
    pthread_mutex_unlock(&m);
}

uint64_t plan_device_id_for(const char *name) {   // FNV-1a of the device's name, never 0
    uint64_t h = 1469598103934665603ull;
    for (const char *c = "sshd:"; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ull;
    for (const char *c = name; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ull;
    return h ? h : 1;
}
