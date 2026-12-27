/* start_record.c - see start_record.h */
#include "start_record.h"
#include "sshd_save.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *const MODE[] = {"", "solo", "host", "join"};

bool start_record_load(const char *path, StartRecord *r) {
    memset(r, 0, sizeof *r);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[400];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "mode")) { for (int i = 1; i < 4; i++) if (!strcmp(v, MODE[i])) r->mode = i; }
        else if (!strcmp(line, "role")) r->role = !strcmp(v, "zelda");
        else if (!strcmp(line, "save")) snprintf(r->save, sizeof r->save, "%s", v);
        else if (!strcmp(line, "partner")) snprintf(r->partner, sizeof r->partner, "%s", v);
        else if (!strcmp(line, "addr")) snprintf(r->addr, sizeof r->addr, "%s", v);
        else if (!strcmp(line, "taken")) r->taken = atoi(v) != 0;
    }
    fclose(f);
    if (!r->save[0]) r->mode = START_NONE;
    return true;
}

bool start_record_save(const char *path, const StartRecord *r) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fprintf(f, "mode=%s\nrole=%s\nsave=%s\npartner=%s\naddr=%s\ntaken=%d\n", MODE[r->mode & 3], r->role ? "zelda" : "link", r->save, r->partner, r->addr, r->taken) > 0;
    ok = !fclose(f) && ok;
    if (!ok) return false;
    remove(path);   /* (Windows: rename does not replace) */
    return !rename(tmp, path);
}

int start_host_match(const StartRecord *r, const char *host_name, const char *addr) {
    if (r->partner[0] && !strcmp(host_name, r->partner)) return 2;
    size_t n = strcspn(addr, ":");
    return r->addr[0] && strlen(r->addr) == n && !strncmp(addr, r->addr, n);
}

int start_host_pick(const StartRecord *r, const char *const *host_names, const char *const *addrs, int n) {
    int pick = -1;
    for (int i = 0, best = 0; i < n; i++) {
        int m = start_host_match(r, host_names[i], addrs[i]);
        if (m > best) best = m, pick = i;
    }
    return pick < 0 && n == 1 && !r->partner[0] ? 0 : pick;
}

const char *const START_PLAYER_VARS[] = {
    "LARECOMP_NO_LAUNCHER", "LARECOMP_SAVE_DIR", "LARECOMP_COOP", "LARECOMP_COOP_ROLE", "LARECOMP_SSHD_FIRST_PERSON", "LARECOMP_SSHD_FP_TURN", "LARECOMP_SSHD_FP_VIGNETTE",
    "LARECOMP_SSHD_JOYDUAL", "LARECOMP_SSHD_FP_EYE_FWD", "LARECOMP_SSHD_FP_MOVE", "LARECOMP_SSHD_HUD_DEPTH_M", "LARECOMP_SSHD_HUD_EYE_SCALE", "LARECOMP_SSHD_HUD_EYE_SCALE_Y",
    "LARECOMP_SSHD_HUD_EYE_UP",
    "LARECOMP_COOP_SKIN_MESH",   /* (0 was once a workaround: left in a player's file it keeps the Zelda figure off for good) */
    NULL};

static void line_add(char *out, size_t cap, const char *key, const char *val) {
    size_t n = strlen(out);
    if (n < cap) snprintf(out + n, cap - n, "%s = %s\n", key, val);
}

bool start_env_take(StartEnvGet get, StartEnvTake *t) {
    memset(t, 0, sizeof *t);
    const char *save = get("LARECOMP_SAVE_DIR"), *mark = get("LARECOMP_PLAYER_ENV"), *skip = get("LARECOMP_NO_LAUNCHER");
    if (!save || !*save) return false;
    const char *base = save + strlen(save);
    while (base > save && base[-1] != '/' && base[-1] != '\\') base--;
    bool theirs = !strncmp(base, "save_ours", 9) || (mark && atoi(mark));
    if (!theirs && skip) return false;   /* a test's file: untouched, it boots straight in */
    t->player = true;
    StartRecord *r = &t->rec;
    snprintf(r->save, sizeof r->save, "%s", save);
    r->mode = START_SOLO;
    const char *role = get("LARECOMP_COOP_ROLE"), *coop = get("LARECOMP_COOP");
    r->role = role && !strcmp(role, "zelda");
    if (coop && !strcmp(coop, "host")) r->mode = START_HOST;
    else if (coop && !strncmp(coop, "join:", 5) && coop[5]) r->mode = START_JOIN, snprintf(r->addr, sizeof r->addr, "%s", coop + 5);
    if (r->mode != START_SOLO) snprintf(r->partner, sizeof r->partner, "%s", r->role ? "Link" : "Zelda");   /* (a nameless player is known by the character: coop_sshd.c) */

    char *o = t->settings;
    size_t cap = sizeof t->settings;
    const char *v;
    static const struct { const char *env, *key; } copy[] = {
        {"LARECOMP_SSHD_FIRST_PERSON", "vr_first_person"}, {"LARECOMP_SSHD_FP_VIGNETTE", "vr_vignette"}, {"LARECOMP_SSHD_JOYDUAL", "vr_joydual"},
        {"LARECOMP_SSHD_FP_EYE_FWD", "vr_eye_fwd"}, {"LARECOMP_SSHD_HUD_DEPTH_M", "vr_hud_depth"}, {"LARECOMP_SSHD_HUD_EYE_SCALE", "vr_hud_scale"},
        {"LARECOMP_SSHD_HUD_EYE_UP", "vr_hud_up"}};
    for (size_t i = 0; i < sizeof copy / sizeof *copy; i++)
        if ((v = get(copy[i].env)) && *v) line_add(o, cap, copy[i].key, v);
    if ((v = get("LARECOMP_SSHD_FP_TURN")) && *v) line_add(o, cap, "vr_turn", !strcmp(v, "off") ? "0" : !strcmp(v, "snap") ? "1" : "2");
    if ((v = get("LARECOMP_SSHD_FP_MOVE")) && *v) line_add(o, cap, "vr_move_look", !strcmp(v, "body") ? "0" : "1");
    {   /* the HUD's height is remembered as a share of its width (vr_hud_tall), so the size slider moves both */
        const char *sx = get("LARECOMP_SSHD_HUD_EYE_SCALE"), *sy = get("LARECOMP_SSHD_HUD_EYE_SCALE_Y");
        double x = sx ? atof(sx) : 0, y = sy ? atof(sy) : 0;
        if (x > 0.2 && y > 0.2) {
            char b[24];
            snprintf(b, sizeof b, "%.3f", y / x);
            line_add(o, cap, "vr_hud_tall", b);
        }
    }
    if (r->mode != START_SOLO) line_add(o, cap, "player_look", r->role ? "zelda" : "link");
    return true;
}

/* ---- saves */
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool start_save_read(const char *folder, StartSave *out) {
    memset(out, 0, sizeof *out);
    char path[1100];
    snprintf(path, sizeof path, "%s/save_0/wiiking2.sav", folder);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *b = (uint8_t *)malloc(SSHD_SAVE_SIZE);
    size_t n = b ? fread(b, 1, SSHD_SAVE_SIZE, f) : 0;
    fclose(f);
    SshdSave s;
    if (b && n == SSHD_SAVE_SIZE && !sshd_save_parse(b, n, &s))
        for (int i = 0; i < SSHD_SAVE_SLOTS; i++) {
            if (!s.slot[i].used || !s.slot[i].checksum_ok || (out->found && (long long)s.slot[i].saved_unix <= out->when)) continue;
            const uint8_t *d = b + SSHD_SAVE_HDR + i * SSHD_SAVE_SLOT_STRIDE;
            out->found = true;
            out->when = (long long)s.slot[i].saved_unix;
            out->hearts = le16(d + 0x5302) / 4;                   /* health_capacity, quarter hearts (decomp save_file.h) */
            snprintf(out->stage, sizeof out->stage, "%.32s", (const char *)d + 0x531c);   /* area_t1 */
        }
    free(b);
    return out->found;
}

const char *start_place_name(const char *st) {
    static const struct { const char *code, *name; } k[] = {
        {"F000", "Skyloft"}, {"F001", "Knight Academy"}, {"F002", "Skyloft"}, {"F004", "Bazaar"}, {"F01", "Skyloft"}, {"F020", "The Sky"}, {"F021", "The Sky"},
        {"F023", "Inside the Thunderhead"}, {"F100", "Faron Woods"}, {"F101", "Deep Woods"}, {"F102", "Lake Floria"}, {"F103", "Flooded Faron Woods"},
        {"F200", "Eldin Volcano"}, {"F201", "Volcano Summit"}, {"F202", "Eldin Volcano"}, {"F210", "Eldin Volcano"}, {"F300", "Lanayru Desert"}, {"F301", "Lanayru Sand Sea"},
        {"F302", "Lanayru Gorge"}, {"F303", "Lanayru Caves"}, {"F400", "Behind the Temple"}, {"F401", "Sealed Grounds"}, {"F402", "Sealed Temple"}, {"F403", "Hylia's Temple"},
        {"F40", "Sealed Grounds"}, {"D100", "Skyview Temple"}, {"B100", "Skyview Temple"}, {"D101", "Ancient Cistern"}, {"B101", "Ancient Cistern"}, {"D200", "Earth Temple"},
        {"B200", "Earth Temple"}, {"D201", "Fire Sanctuary"}, {"B201", "Fire Sanctuary"}, {"D300", "Lanayru Mining Facility"}, {"B300", "Lanayru Mining Facility"},
        {"D301", "Sandship"}, {"B301", "Sandship"}, {"D003", "Sky Keep"}, {"S", "Silent Realm"}, {"B400", "Sealed Grounds"}};
    if (st && *st)
        for (size_t i = 0; i < sizeof k / sizeof *k; i++)
            if (!strncmp(st, k[i].code, strlen(k[i].code))) return k[i].name;
    return "";
}

static void list_add(const char *root, const char *rel, StartSaveEntry *out, int max, int *n) {
    char p[1100];
    StartSave s;
    snprintf(p, sizeof p, "%s/%s", root, rel);
    if (strlen(rel) >= sizeof out->dir || !start_save_read(p, &s)) return;
    int at = 0;
    while (at < *n && out[at].s.when >= s.when) at++;
    if (at >= max) return;
    if (*n < max) (*n)++;
    memmove(out + at + 1, out + at, (size_t)(*n - 1 - at) * sizeof *out);
    snprintf(out[at].dir, sizeof out[at].dir, "%s", rel);
    out[at].s = s;
}

int start_save_list(const char *root, StartSaveEntry *out, int max) {
    int n = 0;
    DIR *d = opendir(root);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (!strcmp(e->d_name, "save") || !strncmp(e->d_name, "save_", 5)) list_add(root, e->d_name, out, max, &n);
        closedir(d);
    }
    char coop[1100];
    snprintf(coop, sizeof coop, "%s/coop", root);
    if ((d = opendir(coop))) {
        struct dirent *e;
        while ((e = readdir(d))) {
            char rel[300];
            if (e->d_name[0] != '.' && snprintf(rel, sizeof rel, "coop/%s", e->d_name) < (int)sizeof rel) list_add(root, rel, out, max, &n);
        }
        closedir(d);
    }
    return n;
}

bool start_save_is_players(const char *d) {
    return !strcmp(d, "save") || !strcmp(d, "save_play") || !strcmp(d, "save_100") || !strncmp(d, "save_ours", 9) || !strncmp(d, "save_new", 8) || !strncmp(d, "coop/", 5);
}

bool start_new_save_dir(const char *root, char *out, size_t cap) {
    for (int i = 0; i < 100; i++) {
        char name[32], p[1100];
        if (i == 0) snprintf(name, sizeof name, "save");
        else snprintf(name, sizeof name, "save_new%d", i);
        snprintf(p, sizeof p, "%s/%s/save_0/wiiking2.sav", root, name);
        FILE *f = fopen(p, "rb");
        if (f) { fclose(f); continue; }
        snprintf(out, cap, "%s", name);
        return true;
    }
    return false;
}

void start_save_text(const StartSave *s, char *place, size_t pcap, char *when, size_t wcap) {
    if (pcap) place[0] = 0;
    if (wcap) when[0] = 0;
    if (!s->found) { snprintf(place, pcap, "New game"); return; }
    const char *p = start_place_name(s->stage);
    snprintf(place, pcap, "%s%s%d heart%s", p, *p ? ", " : "", s->hearts, s->hearts == 1 ? "" : "s");
    time_t t = (time_t)s->when;
    struct tm tm, *got = localtime(&t);
    if (!got) return;
    tm = *got;
    strftime(when, wcap, "%a %d %b, %H:%M", &tm);
}

void start_who_text(const StartRecord *r, char *out, size_t cap) {
    const char *me = r->role ? "Zelda" : "Link";
    if (r->mode == START_SOLO || r->mode == START_NONE) snprintf(out, cap, "Playing alone");
    else snprintf(out, cap, "%s, %s %s", me, r->mode == START_HOST ? "hosting for" : "joining", r->partner[0] ? r->partner : (r->role ? "Link" : "Zelda"));
}
