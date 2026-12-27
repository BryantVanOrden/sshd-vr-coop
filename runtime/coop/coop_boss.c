// Skyward Sword HD co-op: bosses and mini-bosses together (the model: sshd/docs/coop-together.md, "Bosses").
//
// Each device runs its own boss, exactly as before (its own AI, its own cutscenes, its own camera, its own defeat and heart container). What is shared is the DAMAGE:
// when the health of my boss goes down (my sword, or anything else on my screen) the new health goes to the partner, whose copy of the same boss is lowered to it;
// the other way round too. Two players' hits add up on both bosses. A shared hit never takes a boss below SSHD_BOSS_FLOOR (1): the finishing blow is always struck on
// the player's own copy, so each player plays their own real defeat (the game's own death, flags, heart container, exit), and nobody can be left with a boss that has
// no health and does not die. Health only goes down within a phase; a refill (a new phase) moves the epoch on and the two sides follow each other's epoch.
// Nothing about the boss's position or state crosses: the partner is seen as the pose-replay ghost in the arena (as everywhere), and each player's cutscene stays on
// their own screen.
//
// Which actors: boss profiles (B_*, the decomp's fProfile ids) in a boss room (stage B...), and in the other stages the candidate mini-boss profiles that the enemy
// sharing does NOT handle (it owns owner/puppet for the ones in its table: Stalmaster, Beamos, Magmanos, ...), with a first-seen health of 8 or more. The health field is
// dAcEnBase_c::mHealth at +0x42e; an actor whose health there is not plausible is left alone (the probe logs it).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coop_enemy.h"
#include "coop_sshd.h"
#include "coop_together_int.h"
#include "sshd_enemy.h"

#define MAXB 24

// Not 332 (Moldarach) and 333 (Demise): their +0x42e is not their health (measured and read in the code: Demise's execute writes 400 there every
// frame; Moldarach reads 0 until a hit check writes 8, the hits are counted per claw), so there is nothing to share that way.
static const uint16_t BOSS_PROFILES[] = {166, 167, 168, 169, 184, 195, 196, 197, 403, 404, 406, 407, 408, 413};
// enemy profiles the enemy sharing (coop_enemy.c TYPES) does not take: candidates for a mini-boss (E_CAPTAIN, E_PH, E_PO, E_EYE, E_BS, E_GUNHOB, E_CACTUS, E_HP, E_CHB, E_GE, E_GEROCK, E_TN2, E_MR_SHIELD)
static const uint16_t MINI_PROFILES[] = {171, 194, 346, 351, 358, 375, 377, 390, 391, 394, 396, 397, 420};
#define MINI_MIN_HP 8

typedef struct {
    uint64_t self, first_ms;
    uint32_t key;
    uint32_t exact, soft;   // its own key, and profile + room + spawn cell; `key` is what it goes by
    uint16_t profile;
    SshdBossLocal loc;
    bool dead_sent, mini, floor_told;
    bool ahead;               // the partner's copy is a phase ahead of mine: its last health there waits until mine gets there
    uint16_t ahead_hp;
    uint8_t ahead_epoch;
    int dumps;
} Boss;
static Boss g_b[MAXB];
static int g_nb;
static uint64_t g_wait[MAXB];  // boss actors seen whose health is not (yet) plausible: logged once, looked at again each time
static int g_nwait;
static unsigned g_logged, g_logmax = 400;
static uint64_t g_first_frame;
static bool g_env_done;
static int g_goto_frames, g_goto_dist = 60;
static int g_hit_frame, g_hit_n = 1, g_hit_every, g_kill_frame;
static bool g_kill_done;
static uint64_t g_last_hit_frame;
static bool g_goto_done;
static char g_goto_kind[9] = "";
static int g_goto_every;             // (test) put Link next to the boss again every this many frames (it moves away, teleports)
static uint64_t g_goto_last;
static uint64_t g_gone_frame;        // the frame my boss's actor was gone after its health reached 0 / 1 (its real death)
static char g_kill_cls[40], g_kill_state[24];  // (test) LARECOMP_COOP_TOG_KILLSTATE=<Class>,<State>: the written last blow also puts the boss into that state of its own
static int g_after_n, g_after_i, g_after_f[4];
static float g_after_p[4][3];

#define BLOG(...) do { if (g_logged < g_logmax) { g_logged++; LOG(__VA_ARGS__); } } while (0)

typedef struct { SshdTogBoss m; uint64_t at; } Pend;
static Pend g_pend[16];
static int g_npend;

static void read_env(void) {
    g_env_done = true;
    const char *e = getenv("LARECOMP_COOP_TOG_GOTO");
    if (e && *e) {
        char k[9] = "";
        int d = 0, f = 0;
        int n = sscanf(e, "%d,%8[a-z],%d,%d", &f, k, &d, &g_goto_every);
        if (n >= 2 && !strcmp(k, "boss")) g_goto_frames = f, snprintf(g_goto_kind, sizeof g_goto_kind, "%s", k);
        if (n >= 3 && d > 0) g_goto_dist = d;
    }
    if ((e = getenv("LARECOMP_COOP_TOG_HIT")) && *e) {
        int f = 0, n = 1, ev = 0;
        if (sscanf(e, "%d,%d,%d", &f, &n, &ev) >= 1) g_hit_frame = f, g_hit_n = n > 0 ? n : 1, g_hit_every = ev;
    }
    if ((e = getenv("LARECOMP_COOP_TOG_KILL")) && *e) g_kill_frame = atoi(e);  // frames after the boss was tracked: its health goes to 0 once it is at 60 or less (the last blow, written)
    if ((e = getenv("LARECOMP_COOP_TOG_LOG")) && *e) g_logmax = (unsigned)atoi(e);
    // LARECOMP_COOP_TOG_AFTERBOSS=<frames>,<x>,<y>,<z>[/...]: that many frames after my boss's actor is gone (its real death), put my Link there (up to 4 places,
    // ascending): onto the heart container, in front of the exit. LARECOMP_COOP_TOG_GOTO's 4th number repeats the "next to the boss" placement every that many frames.
    if ((e = getenv("LARECOMP_COOP_TOG_KILLSTATE")) && *e) sscanf(e, "%39[A-Za-z0-9_],%23[A-Za-z0-9_]", g_kill_cls, g_kill_state);
    for (e = getenv("LARECOMP_COOP_TOG_AFTERBOSS"); e && *e && g_after_n < 4;) {
        if (sscanf(e, "%d,%f,%f,%f", &g_after_f[g_after_n], &g_after_p[g_after_n][0], &g_after_p[g_after_n][1], &g_after_p[g_after_n][2]) != 4) break;
        g_after_n++;
        e = strchr(e, '/');
        if (e) e++;
    }
}

static bool in_list(const uint16_t *l, size_t n, uint16_t p) {
    for (size_t i = 0; i < n; i++)
        if (l[i] == p) return true;
    return false;
}

bool tg_boss_is_boss_or_mini(uint16_t p) { return in_list(BOSS_PROFILES, sizeof BOSS_PROFILES / sizeof *BOSS_PROFILES, p) || in_list(MINI_PROFILES, sizeof MINI_PROFILES / sizeof *MINI_PROFILES, p); }

// The switch goes by the ACTOR, not by the stage's name: Ghirahim 3 (F403), the Imprisoned (F401) and Levias' parasite (F023) fight outside the B... stages
// (without this they are not tracked at all).
static bool on(const Boss *b) {
    if (g_tg.test_only) return false;
    return g_tg.eff & (b->mini ? SSHD_TOG_MINIBOSSES : SSHD_TOG_BOSSES);
}

void tg_boss_stage_changed(const char *from, const char *to) {
    if (!g_env_done) read_env();
    if (g_nb) BLOG("[coop-boss] %d tracked actors dropped (stage %s -> %s)\n", g_nb, from, to);
    g_nb = 0, g_nwait = 0, g_npend = 0, g_first_frame = 0, g_goto_done = false, g_last_hit_frame = 0, g_kill_done = false;
    g_gone_frame = 0, g_after_i = 0, g_goto_last = 0;
}

static void send_boss(uint8_t op, const Boss *b, uint16_t hp) {
    SshdTogBoss m = {op, g_tg.stage_hash, b->key, hp, b->loc.epoch};
    uint8_t buf[SSHD_TOG_BOSS_SIZE];
    sshd_tog_boss_encode(&m, buf);
    tg_send(SSHD_EV_TOG_BOSS, buf, sizeof buf);
}

void tg_boss_partner_arrived(void) {
    if (!(g_tg.eff & (SSHD_TOG_BOSSES | SSHD_TOG_MINIBOSSES))) return;
    // tell the partner where each of my bosses stands (they send theirs the same way: the lower health wins on both sides)
    for (int i = 0; i < g_nb; i++)
        if (on(&g_b[i]) && g_b[i].loc.have && tg_alive(g_b[i].self)) send_boss(SSHD_BOSS_HP, &g_b[i], tg_rd16(g_b[i].self + TG_A_HP));
    SshdTogBoss m = {SSHD_BOSS_SYNC, g_tg.stage_hash, 0, 0, 0};
    uint8_t buf[SSHD_TOG_BOSS_SIZE];
    sshd_tog_boss_encode(&m, buf);
    tg_send(SSHD_EV_TOG_BOSS, buf, sizeof buf);
}

void tg_boss_rx(const uint8_t *d, int len, uint64_t at) {
    SshdTogBoss m;
    if (!sshd_tog_boss_decode(d, len, &m) || m.stage != g_tg.stage_hash) return;
    if (m.op == SSHD_BOSS_SYNC) {
        for (int i = 0; i < g_nb; i++)
            if (g_b[i].loc.have && tg_alive(g_b[i].self)) send_boss(SSHD_BOSS_HP, &g_b[i], tg_rd16(g_b[i].self + TG_A_HP));
        return;
    }
    if (g_npend < 16) g_pend[g_npend].m = m, g_pend[g_npend].at = at, g_npend++;
}

static bool living_boss(const Boss *b) { return b->key && tg_alive(b->self) && tg_rd16(b->self + TG_A_HP); }
static Boss *by_key(uint32_t key) {
    uint32_t exact[MAXB], wire[MAXB];
    bool living[MAXB], usable[MAXB];
    for (int i = 0; i < g_nb; i++) exact[i] = g_b[i].exact, wire[i] = g_b[i].key, living[i] = living_boss(&g_b[i]), usable[i] = g_b[i].key != 0;
    int i = sshd_enemy_find(key, exact, wire, living, usable, g_nb);
    return i < 0 ? NULL : &g_b[i];
}
// the key each boss goes by (sshd_enemy_wire_keys): the second one while the partner is in my stage on another layer
static void wire_keys(void) {
    CoopSshdView v;
    bool differ = coop_sshd_view(&v) && v.have_partner && v.have_self && v.same_stage && v.self_layer != v.partner_layer;
    uint32_t exact[MAXB], soft[MAXB], wire[MAXB];
    bool living[MAXB];
    for (int i = 0; i < g_nb; i++) exact[i] = g_b[i].exact, soft[i] = g_b[i].soft, wire[i] = g_b[i].key, living[i] = living_boss(&g_b[i]);
    sshd_enemy_wire_keys(exact, soft, living, wire, g_nb, differ);
    for (int i = 0; i < g_nb; i++) g_b[i].key = wire[i];
}

static void apply_pending(uint64_t now) {
    int keep = 0;
    for (int i = 0; i < g_npend; i++) {
        Pend p = g_pend[i];
        Boss *b = by_key(p.m.key);
        if (!b || !b->loc.have) {  // not here yet (the boss has not spawned on this side): try again for 5 s
            if (now - p.at < 5000) g_pend[keep++] = p;
            continue;
        }
        if (!on(b) || !tg_alive(b->self)) continue;
        uint16_t mine = tg_rd16(b->self + TG_A_HP);
        uint16_t rh = p.m.op == SSHD_BOSS_DEAD ? 0 : p.m.hp;
        uint16_t nh = sshd_boss_apply_remote(&b->loc, mine, rh, p.m.epoch);
        if (p.m.epoch != b->loc.epoch && (uint8_t)(p.m.epoch - b->loc.epoch) < 128) {  // (a hit or the death, in a later phase than mine)
            // The partner's boss is a phase ahead (its health refilled: Ghirahim 1 goes 120 -> 200 when a hit lands at 40 or less). A phase starts in each game on
            // its own, so until mine starts too the two healths mean different things and nothing could cross (else the two never share again). Kept in step
            // like a death: the phase is over in the partner's game, so mine goes to the floor (one hit of mine ends it here), and the partner's health in the new
            // phase is remembered and applied the moment mine gets there.
            b->ahead = true, b->ahead_hp = rh, b->ahead_epoch = p.m.epoch;
            if (mine > SSHD_BOSS_FLOOR) {
                tg_wr16(b->self + TG_A_HP, SSHD_BOSS_FLOOR);
                b->loc.last_hp = SSHD_BOSS_FLOOR;
                BLOG("[coop-boss] %s key %08x: the partner's is a phase ahead (epoch %u, health %u; mine epoch %u): mine %u -> %u, one hit of mine ends this phase\n", b->mini ? "mini-boss" : "boss", b->key, p.m.epoch,
                     p.m.hp, b->loc.epoch, mine, SSHD_BOSS_FLOOR);
                if (!b->floor_told) b->floor_told = true, tg_toast("Partner's boss is in its next phase: one hit on yours");
            }
            continue;
        }
        if (nh < mine) {
            tg_wr16(b->self + TG_A_HP, nh);
            b->loc.last_hp = nh;  // (applied from the partner: not a hit of mine, nothing to send back)
            BLOG("[coop-boss] %s key %08x: the partner's %s took it %u -> %u (mine, epoch %u)%s\n", b->mini ? "mini-boss" : "boss", b->key, p.m.op == SSHD_BOSS_DEAD ? "kill" : "hit", mine, nh, b->loc.epoch,
                 nh == SSHD_BOSS_FLOOR && rh < SSHD_BOSS_FLOOR ? " (floor: the finishing blow is mine)" : "");
            if (nh == SSHD_BOSS_FLOOR && rh < SSHD_BOSS_FLOOR && !b->floor_told) {
                b->floor_told = true;
                tg_toast("Partner's boss is down: finish yours");
            }
        } else BLOG("[coop-boss] %s key %08x: partner's health %u (epoch %u) vs mine %u: nothing to do\n", b->mini ? "mini-boss" : "boss", b->key, rh, p.m.epoch, mine);
    }
    g_npend = keep;
}

static void discover(uint64_t now) {
    int n;
    const uint64_t *l = tg_list(&n);
    static uint16_t inv[96];
    static int ninv;
    if (!g_nb && g_tg.frame < 3) ninv = 0;
    for (int i = 0; i < n; i++) {  // (probe) every kind of actor in a boss room, once: what is there, with its health candidate
        uint64_t a = l[i];
        uint16_t prof = tg_rd16(a + TG_A_PROFILE);
        if (!g_tg.log_mode || g_tg.kind == SSHD_STAGE_OTHER) break;
        bool seen = false;
        for (int k = 0; k < ninv; k++) seen |= inv[k] == prof;
        if (!seen && ninv < 96) {
            inv[ninv++] = prof;
            BLOG("[coop-boss] inventory: profile %u at %#llx vtable +%#llx hp@42e %u pos %.0f %.0f %.0f\n", prof, (unsigned long long)a, (unsigned long long)(tg_rd64(a) - MAIN_BASE), tg_rd16(a + TG_A_HP),
                 tg_fp(a + TG_A_POS)[0], tg_fp(a + TG_A_POS)[1], tg_fp(a + TG_A_POS)[2]);
        }
    }
    for (int i = 0; i < n; i++) {
        uint64_t a = l[i];
        uint16_t prof = tg_rd16(a + TG_A_PROFILE);
        bool boss = g_tg.kind != SSHD_STAGE_REALM && in_list(BOSS_PROFILES, sizeof BOSS_PROFILES / sizeof *BOSS_PROFILES, prof);
        bool mini = g_tg.kind == SSHD_STAGE_OTHER && in_list(MINI_PROFILES, sizeof MINI_PROFILES / sizeof *MINI_PROFILES, prof);
        if (!boss && !mini) continue;
        bool known = false;
        for (int k = 0; k < g_nb; k++) known |= g_b[k].self == a;
        if (known || g_nb >= MAXB) continue;
        uint16_t hp = tg_rd16(a + TG_A_HP);
        bool ok = sshd_boss_hp_plausible(hp) && (!mini || hp >= MINI_MIN_HP);
        if (!ok) {  // not looked at once and for all: Koloktos lies in pieces with health 0 until its fight starts (measured)
            bool said = false;
            for (int k = 0; k < g_nwait; k++) said |= g_wait[k] == a;
            if (said || g_nwait >= MAXB) continue;
            g_wait[g_nwait++] = a;
        }
        if (g_tg.log_mode || ok)
            BLOG("[coop-boss] %s profile %u at %#llx vtable +%#llx hp@42e %u params1 %08x params2 %08x objid %u room %d pos %.0f %.0f %.0f %s\n", boss ? "boss" : "mini-boss candidate", prof, (unsigned long long)a,
                 (unsigned long long)(tg_rd64(a) - MAIN_BASE), hp, tg_rd32(a + TG_A_PARAMS1), tg_rd32(a + TG_A_PARAMS2), tg_rd16(a + TG_A_OBJID), (int8_t)tg_rd8(a + TG_A_ROOM), tg_fp(a + TG_A_POS)[0],
                 tg_fp(a + TG_A_POS)[1], tg_fp(a + TG_A_POS)[2], ok ? "(tracked)" : "(health not plausible yet: waiting)");
        if (!ok) continue;
        if (!g_first_frame) g_first_frame = g_tg.frame;
        Boss *b = &g_b[g_nb++];
        memset(b, 0, sizeof *b);
        b->self = a, b->profile = prof, b->mini = mini, b->first_ms = now;
        b->key = b->exact = tg_actor_key(a);
        {
            float spawn[3];
            memcpy(spawn, tg_fp(a + TG_A_SPAWN), 12);
            const float *pos = tg_fp(a + TG_A_POS);
            float d[3] = {spawn[0] - pos[0], spawn[1] - pos[1], spawn[2] - pos[2]};
            if (isfinite(spawn[0] + spawn[1] + spawn[2]) && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 4.0e7f) b->soft = sshd_enemy_soft_key(prof, (int8_t)tg_rd8(a + TG_A_ROOM), spawn);
        }
        {
            for (int k = 0; k < g_nb - 1; k++)
                if (g_b[k].exact == b->exact) b->key = 0;  // two with one key: neither is shared
            if (!b->key) BLOG("[coop-boss] key clash for profile %u: not shared\n", prof);
        }
        if (!b->key) b->dead_sent = true;  // (key clash: stays in the list so it is not looked at again, never sends)
    }
}

void tg_boss_tick(void) {
    if (!g_env_done) read_env();
    bool probing = g_tg.log_mode != 0;  // (a probe run also looks at mini-boss candidates, with or without a partner)
    if (g_tg.kind == SSHD_STAGE_REALM || (!(g_tg.eff & (SSHD_TOG_BOSSES | SSHD_TOG_MINIBOSSES)) && !probing)) return;
    uint64_t now = g_tg.ms;
    if (tg_list_fresh()) discover(now);
    wire_keys();
    apply_pending(now);
    for (int i = 0; i < g_nb; i++) {
        Boss *b = &g_b[i];
        if (!b->key) continue;
        if (!tg_alive(b->self)) {  // gone: if its health was 0 it died, and the partner is told
            if (b->loc.have && b->loc.last_hp <= 1 && !g_gone_frame) {
                g_gone_frame = g_tg.frame;
                LOG("[coop-boss] f%llu my %s key %08x: its actor is gone after health %u (the game's own death ran)\n", (unsigned long long)g_tg.frame, b->mini ? "mini-boss" : "boss", b->key, b->loc.last_hp);
            }
            if (!b->dead_sent && b->loc.have && b->loc.last_hp <= 1 && on(b)) {
                send_boss(SSHD_BOSS_DEAD, b, 0), b->dead_sent = true;
                BLOG("[coop-boss] my %s key %08x is gone (died): DEAD sent\n", b->mini ? "mini-boss" : "boss", b->key);
            }
            b->key = 0;
            continue;
        }
        uint16_t hp = tg_rd16(b->self + TG_A_HP);
        if (hp == 0 && !b->dead_sent && b->loc.have) {
            b->dead_sent = true;
            b->loc.last_hp = 0;
            if (on(b)) send_boss(SSHD_BOSS_DEAD, b, 0);
            BLOG("[coop-boss] my %s key %08x died (health 0): DEAD sent\n", b->mini ? "mini-boss" : "boss", b->key);
            continue;
        }
        if (hp == 0) continue;
        if (b->dead_sent) b->dead_sent = false, b->floor_told = false;  // health again after 0: the next phase (Ghirahim 1 refills 120 -> 200); its end is told again
        uint8_t ep;
        uint16_t was = b->loc.have ? b->loc.last_hp : hp;
        uint8_t epwas = b->loc.epoch;
        bool news = sshd_boss_local_update(&b->loc, hp, &ep);
        if (hp > was) LOG("[coop-boss] f%llu %s profile %u key %08x: health went UP %u -> %u (%s)\n", (unsigned long long)g_tg.frame, b->mini ? "mini-boss" : "boss", b->profile, b->key, was, hp,
                          b->loc.epoch != epwas ? "a new phase" : "a heal inside the phase");
        if (news && on(b)) {
            send_boss(SSHD_BOSS_HP, b, hp);
            BLOG("[coop-boss] my %s key %08x: health %u (epoch %u), sent\n", b->mini ? "mini-boss" : "boss", b->key, hp, ep);
        }
        if (b->ahead && on(b) && (uint8_t)(b->ahead_epoch - b->loc.epoch) >= 128) b->ahead = false;  // (mine is past it)
        if (b->ahead && on(b) && b->loc.epoch == b->ahead_epoch) {  // mine reached the phase the partner was in: take the health the partner had reached there
            b->ahead = false, b->floor_told = false;
            uint16_t nh = sshd_boss_apply_remote(&b->loc, hp, b->ahead_hp, b->ahead_epoch);
            if (nh < hp) tg_wr16(b->self + TG_A_HP, nh), b->loc.last_hp = nh;
            BLOG("[coop-boss] %s key %08x: mine is in the partner's phase now (epoch %u): health %u -> %u (the partner's was %u)\n", b->mini ? "mini-boss" : "boss", b->key, b->loc.epoch, hp, nh, b->ahead_hp);
        }
        if (g_tg.log_mode && b->dumps < 4) {  // raw memory for offset hunting: at 1, 5, 12 and 25 s
            static const uint64_t at[4] = {1000, 5000, 12000, 25000};
            if (now - b->first_ms >= at[b->dumps]) {
                char tag[48];
                snprintf(tag, sizeof tag, "boss%u_%d_%d", b->profile, i, b->dumps);
                tg_dump(tag, b->self, 0x900);
                b->dumps++;
            }
        }
    }
    // test drivers
    if (g_after_i < g_after_n && g_gone_frame && g_tg.frame >= g_gone_frame + (uint64_t)g_after_f[g_after_i] && tg_player() && !g_tg.test_only) {
        tg_move_link_near(g_after_p[g_after_i], 0.0f);
        LOG("[coop-boss] TEST: f%llu (%d frames after my boss was gone) my Link goes to %.0f %.0f %.0f\n", (unsigned long long)g_tg.frame, g_after_f[g_after_i], g_after_p[g_after_i][0], g_after_p[g_after_i][1], g_after_p[g_after_i][2]);
        g_after_i++;
    }
    if (g_goto_done && g_goto_every && g_tg.frame >= g_goto_last + (uint64_t)g_goto_every) g_goto_done = false;
    if (g_goto_frames && !g_goto_done && g_first_frame && g_tg.frame >= g_first_frame + (uint64_t)g_goto_frames && !g_tg.test_only) {
        for (int i = 0; i < g_nb; i++)
            if (g_b[i].key && tg_alive(g_b[i].self)) {
                tg_move_link_near(tg_fp(g_b[i].self + TG_A_POS), (float)g_goto_dist);
                g_goto_done = true, g_goto_last = g_tg.frame;
                BLOG("[coop-boss] TEST: my Link goes %d units from the boss (profile %u)\n", g_goto_dist, g_b[i].profile);
                break;
            }
    }
    if (g_hit_frame && g_first_frame && !g_tg.test_only && g_tg.frame >= g_first_frame + (uint64_t)g_hit_frame && (!g_last_hit_frame || (g_hit_every && g_tg.frame >= g_last_hit_frame + (uint64_t)g_hit_every))) {
        for (int i = 0; i < g_nb; i++) {
            Boss *b = &g_b[i];
            if (!b->key || !tg_alive(b->self)) continue;
            uint16_t hp = tg_rd16(b->self + TG_A_HP);
            if (g_hit_n >= 999) {  // test: the boss's health goes to 0 (as its own defeat would leave it): the DEAD path and the partner's floor
                tg_wr16(b->self + TG_A_HP, 0);
                g_last_hit_frame = g_tg.frame;
                g_hit_every = 0;
                BLOG("[coop-boss] TEST: my boss (profile %u) health -> 0 (was %u)\n", b->profile, hp);
                break;
            }
            if (hp <= (uint16_t)g_hit_n) continue;
            tg_wr16(b->self + TG_A_HP, (uint16_t)(hp - g_hit_n));  // (as a hit would: the detection and everything after it is the real path)
            g_last_hit_frame = g_tg.frame;
            BLOG("[coop-boss] TEST: my boss (profile %u) loses %d health: %u -> %u\n", b->profile, g_hit_n, hp, hp - g_hit_n);
            break;
        }
        if (!g_last_hit_frame) g_last_hit_frame = g_tg.frame;
    }
    if (g_kill_frame && !g_kill_done && g_first_frame && !g_tg.test_only && g_tg.frame >= g_first_frame + (uint64_t)g_kill_frame) {
        for (int i = 0; i < g_nb; i++) {
            Boss *b = &g_b[i];
            if (!b->key || !tg_alive(b->self)) continue;
            uint16_t hp = tg_rd16(b->self + TG_A_HP);
            if (hp == 0 || hp > 60) continue;
            tg_wr16(b->self + TG_A_HP, 0);
            g_kill_done = true;
            if (g_kill_state[0]) coop_enemy_drive_state(g_tg.cpu, b->self, g_kill_cls, g_kill_state);  // (a boss that does not read its health: its own Dead state, driven)
            BLOG("[coop-boss] TEST: the last blow, written: my boss (profile %u) health %u -> 0\n", b->profile, hp);
            break;
        }
    }
    static uint64_t last_stat;
    if (g_tg.log_mode && g_nb && now - last_stat >= 5000) {
        last_stat = now;
        char buf[400];
        int o = snprintf(buf, sizeof buf, "[coop-boss] %.8s hp:", g_tg.stage);
        for (int i = 0; i < g_nb && i < 8 && o < 360; i++) o += snprintf(buf + o, sizeof buf - (size_t)o, " p%u=%u%s", g_b[i].profile, tg_rd16(g_b[i].self + TG_A_HP), g_b[i].key ? "" : "(x)");
        BLOG("%s%s\n", buf, g_tg.partner_here ? " partner here" : "");
    }
}
