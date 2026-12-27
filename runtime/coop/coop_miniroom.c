// Skyward Sword HD co-op: mini-boss rooms together (the model: sshd/docs/coop-together.md, "Mini-boss rooms").
//
// A mini-boss room is ordinary stage data, the same pieces in every dungeon (read from the stage files with sshd/tools/stage/list_actors.py):
//   the enemy (E_SF Stalfos, E_SF4 Stalmaster, E_LIZARUFOS, E_CAPTAIN ...), placed in the room;
//   an ALLDIE_TAG ("DieTag", profile 630): while an enemy of its room stands inside its box it CLEARS its scene flag every frame, when none is left it SETS it;
//   SW_TAGs that turn that flag into the lasting "room cleared" flag;  the door (SHUTTER, profile 202), barred until its flag;
//   the chest (TBOX, profile 488): appears on its spawn flag, and sets a scene flag of its own when it is opened (often what finally unbars the door).
// So nothing here is a state machine to mirror: the room is flags. What crosses and what does not:
//   the enemy      shared by coop_enemy.c (owner / puppet, a kill is a kill for both) or, for the profiles it does not take, by the boss damage sharing (coop_boss.c);
//   the tag's flag PER PLAYER (coop_flags.c asks coop_together_flag_is_enemy_tag): it says "MY copy of the enemies is dead". Shared, two games whose copies differ
//                  set and clear it for each other for ever (the tag clears as long as one lives) and the doors behind it flap;
//   room cleared   shared (coop_flags, a scene flag as any other): the bars go and the chest appears for both as soon as either game's room is cleared;
//   the chest      per player (the treasure-box flag, and the chest's own scene mark which coop_flags learns): each player opens their own and gets the item;
//                  the first opening unbars the door for both (the switch tag's flag is shared).
// This file: the question coop_flags asks, the probe (what a room holds, the flag words) and the play-test drivers.
//   LARECOMP_COOP_TOG_ROOMKILL=<frames>[,<frames2>...]  test driver: that many frames after the stage was entered, every enemy in MY Link's room gets its last blow
//                                          "@<file>" instead: once, when that file appears (a test script writes it when a log line says the room is ready)
//        written (health 0, through coop_enemy's own paths when it shares that enemy), and 60 frames later what is still there is removed as the end of its death
//        would. Everything after it (the tag, the flags, the door, the chest, the partner's copy) is the real path.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coop_enemy.h"
#include "coop_sshd.h"
#include "coop_together_int.h"

#define PROF_ALLDIE_TAG 630
#define PROF_TBOX 488
#define PROF_SHUTTER 202
#define W_SCENE (MAIN_BASE + 0x182df00ull)  // (coop_flags.c) sSceneFlags[8], then sTempFlags[4] at +0x10
#define W_TBOX (MAIN_BASE + 0x182e118ull)

bool tg_boss_is_boss_or_mini(uint16_t profile);  // (coop_boss.c)

static bool is_enemy(uint16_t prof) { return coop_enemy_is_type(prof) || tg_boss_is_boss_or_mini(prof); }

// the actor list, walked now (coop_flags asks at the moment a flag changes; the core's cached list is up to 250 ms old)
static int walk(bool (*fn)(uint64_t a, void *u), void *u) {
    uint64_t pl = tg_player();
    if (!pl) return 0;
    uint64_t n = pl + TG_A_ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = tg_rd64(n + 8);
        if (!tg_guest_ptr(prev)) break;
        n = prev;
    }
    int hits = 0;
    for (int i = 0; i < 8192 && tg_guest_ptr(n); i++, n = tg_rd64(n)) {
        uint64_t a = tg_rd64(n + 16);
        if (tg_guest_ptr(a) && tg_rd8(a + TG_A_LIFE) == 1 && fn(a, u)) hits++;
    }
    return hits;
}
static bool tag_has_flag(uint64_t a, void *u) { return tg_rd16(a + TG_A_PROFILE) == PROF_ALLDIE_TAG && ((tg_rd32(a + TG_A_PARAMS1) >> 4) & 0xff) == *(uint16_t *)u; }
bool tg_room_flag_is_enemy_tag(uint16_t id) { return id < 0xff && walk(tag_has_flag, &id) > 0; }

// ---- probe + test drivers
#define MAXSEEN 96
static uint64_t g_seen[MAXSEEN];
static int g_nseen;
static uint64_t g_entered;
static int g_kill_at[4], g_nkill, g_kill_i;
static uint64_t g_victim[24], g_victim_frame;
static int g_nvictim;
static bool g_env;
static const char *g_kill_file;
static unsigned g_logged;

static void read_env(void) {
    g_env = true;
    const char *e = getenv("LARECOMP_COOP_TOG_ROOMKILL");
    if (e && *e == '@') g_kill_file = e + 1, e = NULL;
    while (e && *e && g_nkill < 4) {
        char *end;
        long v = strtol(e, &end, 10);
        if (end == e) break;
        if (v > 0) g_kill_at[g_nkill++] = (int)v;
        e = *end == ',' ? end + 1 : end;
    }
}

void tg_room_stage_changed(const char *from, const char *to) {
    (void)from, (void)to;
    if (!g_env) read_env();
    g_nseen = 0, g_entered = 0, g_kill_i = 0, g_nvictim = 0;
}

static int8_t my_room(void) {
    uint64_t pl = tg_player();
    return pl ? (int8_t)tg_rd8(pl + TG_A_ROOM) : -1;
}

static void probe(void) {
    int n;
    const uint64_t *l = tg_list(&n);
    for (int i = 0; i < n; i++) {
        uint64_t a = l[i];
        uint16_t prof = tg_rd16(a + TG_A_PROFILE);
        bool en = is_enemy(prof);
        if (prof != PROF_ALLDIE_TAG && prof != PROF_TBOX && prof != PROF_SHUTTER && !en) continue;
        bool seen = false;
        for (int k = 0; k < g_nseen; k++) seen |= g_seen[k] == (a ^ prof);
        if (seen || g_nseen >= MAXSEEN || !tg_logbudget(&g_logged, 600)) continue;
        g_seen[g_nseen++] = a ^ prof;
        uint32_t p1 = tg_rd32(a + TG_A_PARAMS1);
        const float *p = tg_fp(a + TG_A_POS);
        int room = (int8_t)tg_rd8(a + TG_A_ROOM);
        if (prof == PROF_ALLDIE_TAG) LOG("[coop-room] f%llu room %d: \"all enemies dead\" tag at %.0f %.0f %.0f, its scene flag #%u (%s)\n", (unsigned long long)g_tg.frame, room, p[0], p[1], p[2], (p1 >> 4) & 0xff,
                                         ((p1 >> 4) & 0xff) >= 0xc0 ? "a room flag: never shared" : "per player");
        else if (prof == PROF_TBOX) LOG("[coop-room] f%llu room %d: chest at %.0f %.0f %.0f params1 %08x (appears on scene flag #%u) placement id %u\n", (unsigned long long)g_tg.frame, room, p[0], p[1], p[2], p1, (p1 >> 20) & 0xff, tg_rd16(a + TG_A_OBJID));
        else if (prof == PROF_SHUTTER) LOG("[coop-room] f%llu room %d: door (shutter) at %.0f %.0f %.0f params1 %08x params2 %08x\n", (unsigned long long)g_tg.frame, room, p[0], p[1], p[2], p1, tg_rd32(a + TG_A_PARAMS2));
        else LOG("[coop-room] f%llu room %d: enemy profile %u at %.0f %.0f %.0f health %u params1 %08x params2 %08x placement id %u (%s)\n", (unsigned long long)g_tg.frame, room, prof, p[0], p[1], p[2], tg_rd16(a + TG_A_HP), p1,
                 tg_rd32(a + TG_A_PARAMS2), tg_rd16(a + TG_A_OBJID), coop_enemy_is_type(prof) ? "shared by the enemy sharing" : "boss damage sharing");
    }
    static uint64_t last;
    static uint16_t lw[14];
    uint16_t w[14];
    for (int i = 0; i < 12; i++) w[i] = tg_rd16(W_SCENE + 2 * (uint64_t)i);
    for (int i = 0; i < 2; i++) w[12 + i] = tg_rd16(W_TBOX + 2 * (uint64_t)i);
    bool changed = memcmp(w, lw, sizeof w) != 0;
    if ((changed || g_tg.ms - last >= 10000) && tg_player() && tg_logbudget(&g_logged, 600)) {
        last = g_tg.ms;
        memcpy(lw, w, sizeof w);
        int room = my_room(), en = 0;
        for (int i = 0; i < n; i++) en += is_enemy(tg_rd16(l[i] + TG_A_PROFILE)) && (int8_t)tg_rd8(l[i] + TG_A_ROOM) == room && tg_alive(l[i]);
        const float *lp = tg_fp(tg_player() + TG_A_POS);
        LOG("[coop-room] f%llu %.8s room %d link %.0f %.0f %.0f, %d enemies here; scene %04x %04x %04x %04x %04x %04x %04x %04x temp %04x %04x %04x %04x chests %04x %04x%s\n", (unsigned long long)g_tg.frame, g_tg.stage, room,
            lp[0], lp[1], lp[2], en, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], changed ? " (changed)" : "");
    }
}

static bool kill_one(uint64_t a, void *u) {
    int room = *(int *)u;
    uint16_t prof = tg_rd16(a + TG_A_PROFILE);
    if (!is_enemy(prof) || (int8_t)tg_rd8(a + TG_A_ROOM) != room || !tg_alive(a)) return false;
    uint16_t hp = tg_rd16(a + TG_A_HP);
    bool shared = coop_enemy_test_kill(a);
    if (!shared) tg_wr16(a + TG_A_HP, 0);
    if (g_nvictim < 24) g_victim[g_nvictim++] = a;
    LOG("[coop-room] TEST: the last blow, written: enemy profile %u in room %d, health %u -> 0 (%s)\n", prof, room, hp, shared ? "through the enemy sharing" : "written here");
    return true;
}

void tg_room_tick(void) {
    if (!g_env) read_env();
    if (!tg_player()) return;
    if (!g_entered) g_entered = g_tg.frame;
    if (g_tg.log_mode && tg_list_fresh()) probe();
    if (g_tg.test_only) return;
    bool now = false;
    if (g_kill_file && g_tg.frame % 15 == 0) {
        FILE *f = fopen(g_kill_file, "rb");
        if (f) fclose(f), now = true, g_kill_file = NULL;
    }
    if (now || (g_kill_i < g_nkill && g_tg.frame >= g_entered + (uint64_t)g_kill_at[g_kill_i])) {
        if (!now) g_kill_i++;
        int room = my_room();
        g_nvictim = 0;
        int k = walk(kill_one, &room);
        g_victim_frame = g_tg.frame;
        LOG("[coop-room] TEST: f%llu %d enemies of room %d got their last blow\n", (unsigned long long)g_tg.frame, k, room);
    }
    if (g_nvictim && g_tg.frame >= g_victim_frame + 60) {
        for (int i = 0; i < g_nvictim; i++)
            if (tg_alive(g_victim[i])) {  // (whatever its health reads: a Stalmaster writes its own back to 120 a frame after a written 0)
                tg_wr8(g_victim[i] + TG_A_DELETE, 1);
                LOG("[coop-room] TEST: my copy of profile %u is removed (as the end of its death would)\n", tg_rd16(g_victim[i] + TG_A_PROFILE));
            }
        g_nvictim = 0;
    }
}
