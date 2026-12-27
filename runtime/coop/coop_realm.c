// Skyward Sword HD co-op: Silent Realms together (the model: sshd/docs/coop-together.md, "Silent Realms").
//
// Each device runs its own realm (its own timer, its own guardians). The TEARS are shared: a tear either player takes is gone on both screens and counts for both.
//   * a tear is an item actor (profile ITEM 641, item id 43..46 in params1's low byte); it is keyed like an enemy is (profile, room, placement id, params2, spawn cell),
//     the same on both devices because both load the same stage layout;
//   * a local pick-up is seen two ways: the tear counter (item counter 500, TearCounter) went up, or a tracked tear actor vanished with my Link near it; both name the tear
//     (the nearest tracked one to my Link) and send TEAR; the partner deletes its copy of that actor and adds one to its own counter (setFlagOrCounterToValue through the
//     game's own item-flag manager, so the HUD and the "all tears" tests read it as a pick-up);
//   * THE COUNTER IS NEVER WRITTEN TO 15. The partner's tears take my counter to 14 at most; for the one that would complete it, a tear item is made right on my
//     Link (the same item actor a placed tear is, created through the game's own actor creation) and the game's own pick-up takes it. So the 15th is always a real
//     pick-up by my Link: the trial's gate only starts its finish once the tear item's pick-up code has told it so (gate +0x126d, set at main+0x4db5e4), and the
//     exit event later waits for the HUD, which only answers after a pick-up it saw. A counter that merely reads 15 leaves the gate waiting in SirenFinish for ever;
//     telling the gate by hand leaves the exit event waiting for the HUD for ever (both seen in runs: coop-together.md, round 5);
//   * a player who joins the realm later (or reconnects) sends SYNC and gets every tear the other holds;
//   * leaving the realm sends LEFT (done or failed); nothing waits on it: a caught or timed-out player is sent back on their own by the game, the other goes on.
// Guardians, the timer and the Light Fruit (sacred water) stay per device on purpose (see the doc).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coop_sshd.h"
#include "coop_together_int.h"
#include "coop_flags.h"

#define MAXTR 40
#define COUNTER_MAX 15
#define W_DUNGEON (MAIN_BASE + 0x182e128ull)  // 8 words (see coop_flags.c)

typedef struct { uint64_t self; uint32_t key, p1; uint8_t id; float pos[3]; bool gone; uint64_t theirs_ms; } Tear;  // theirs_ms: when the partner's TEAR for it arrived; p1: params1
// The partner's tear that would complete my count (g_need_last): a tear is made on my Link for the game's own pick-up instead of a write.
#define LAST_AGAIN_MS 2500      // a made tear that was not picked up for this long AND this many frames (time inside events not counted): removed and made again.
#define LAST_AGAIN_FRAMES 90    //   From the make to the count it takes about 20 FRAMES (the actor's creation, then the pick-up), which is 3 s at the test rig's 7 fps
#define LAST_MAKING_MS 1500     // a tear that was just made is given this long and this many frames to appear before it is judged
#define LAST_MAKING_FRAMES 30
static bool g_need_last;
static uint32_t g_last_their_key;                       // the partner's tear that arrived last (its params are used for the tear that is made)
static uint64_t g_last_self, g_last_ms, g_last_tick_ms, g_last_made_ms, g_last_frame, g_last_made_frame;
static unsigned g_last_free_frames;
static uint64_t g_made[8];      // the tears made on my Link that may still be around (taken, or replaced): never tracked as one of the realm's fifteen
static int g_nmade;
static unsigned g_last_makes;
static int g_test_carry = -1;   // (test) LARECOMP_COOP_TOG_CARRY=0: the completing tear is counted by a write like the others (the behaviour before round 5)
static int g_carry_mode = 0;    // (test, for the "carry" driver) LARECOMP_COOP_TOG_CARRY_MODE bits: 1 = the tear's other position copies (+0x1b0, +0x1bc) too, 2 = its room = my Link's
static uint64_t g_solo_carry, g_solo_carry_frame, g_solo_skip[16];
static int g_solo_nskip, g_solo_making;
static float g_solo_home[3];  // (test) LARECOMP_COOP_TOG_GOTO=<frames>,carry,1,<every>: bring each tear to my Link in turn (one instance)
static int g_test_quit_at = -1; // (test) LARECOMP_COOP_TOG_QUIT_AT=<n>: this instance ends abruptly when its counter reads n (a partner who drops out)
static int g_test_stop_at = -1; // (test) LARECOMP_COOP_TOG_STOP_AT=<n>: the tear driver takes no more tears once the counter reads n
static Tear g_tr[MAXTR];
static int g_ntr;
static SshdTearSet g_set;
static int g_last_counter = -1, g_pending_add, g_max_counter;
static unsigned g_logged, g_logmax = 400;
static uint64_t g_first_actor_frame;
static bool g_goto_done;
static int g_goto_frames, g_goto_dist = 60;
static char g_goto_kind[9] = "tear";
static int g_end_dist[4], g_end_frames[4], g_end_n = -1, g_end_i;  // (test) LARECOMP_COOP_TOG_END: what my Link does once no tear is left
static uint64_t g_end_at;
static int g_goto_every;            // (test) again every this many frames: one tear after the other; when none is left, back to where Link started
static uint64_t g_goto_last;
static float g_start_pos[3];
static bool g_have_start;
static uint64_t g_fell_ms;          // the counter fell back (caught: the trial starts over): when, to ask the partner for its tears again
static bool g_env_done;
static bool g_resend;
static int g_resend_i;
static uint16_t g_dw[8];
static struct { uint64_t addr; uint64_t first_ms; int done; const char *tag; size_t n; } g_dumps[6];
static int g_ndumps;
static uint64_t g_seen_profiles[16];
static int g_nseen;
static uint64_t g_realm_start_ms;
static bool g_left_sent;
static int g_reward_item = -1;  // (probe) the item the trial's gate handed out

#define RLOG(...) do { if (g_logged < g_logmax) { g_logged++; LOG(__VA_ARGS__); } } while (0)

static void read_env(void) {
    g_env_done = true;
    const char *e = getenv("LARECOMP_COOP_TOG_GOTO");
    if (e && *e) {
        char k[9] = "";
        int d = 0, f = 0;
        int n = sscanf(e, "%d,%8[a-z],%d,%d", &f, k, &d, &g_goto_every);
        if (n >= 2) g_goto_frames = f, snprintf(g_goto_kind, sizeof g_goto_kind, "%s", k);
        if (n >= 3 && d > 0) g_goto_dist = d;
    }
    e = getenv("LARECOMP_COOP_TOG_LOG");
    if (e && *e) g_logmax = (unsigned)atoi(e);
    e = getenv("LARECOMP_COOP_TOG_CARRY");
    g_test_carry = e && *e ? atoi(e) : -1;
    e = getenv("LARECOMP_COOP_TOG_CARRY_MODE");
    if (e && *e) g_carry_mode = atoi(e);
    e = getenv("LARECOMP_COOP_TOG_QUIT_AT");
    g_test_quit_at = e && *e ? atoi(e) : -1;
    e = getenv("LARECOMP_COOP_TOG_STOP_AT");
    g_test_stop_at = e && *e ? atoi(e) : -1;
    // LARECOMP_COOP_TOG_END=<dist>[,<frames>,<dist>...]: once no tear is left my Link is put <dist> units from the trial's gate, facing it, and left there;
    // <frames> later at the next distance (up to 4). Unset: the old driver (off the gate and onto it again, every <every> frames).
    // With LARECOMP_COOP_TOG_GOTO=<frames>,end,1,<every> my Link takes no tear himself (the partner does) and only does this once the counter reads 15.
    e = getenv("LARECOMP_COOP_TOG_END");
    g_end_n = 0;
    while (e && *e && g_end_n < 4) {
        g_end_dist[g_end_n] = atoi(e), g_end_frames[g_end_n] = 0;
        const char *c = strchr(e, ',');
        if (c) g_end_frames[g_end_n] = atoi(c + 1), c = strchr(c + 1, ',');
        g_end_n++;
        e = c ? c + 1 : NULL;
    }
}

static bool on(void) { return g_tg.kind == SSHD_STAGE_REALM && (g_tg.eff & SSHD_TOG_REALMS) && !g_tg.test_only; }

void tg_realm_stage_changed(const char *from, const char *to) {
    if (sshd_tog_stage_kind(from) == SSHD_STAGE_REALM && !g_left_sent) {  // left a realm: tell the partner how it went (done = all tears)
        SshdTogRealm m = {SSHD_REALM_LEFT, g_tg.stage_hash, 0, (uint8_t)(g_max_counter >= COUNTER_MAX ? SSHD_LEFT_DONE : SSHD_LEFT_FAILED)};
        uint8_t b[SSHD_TOG_REALM_SIZE];
        sshd_tog_realm_encode(&m, b);
        if (g_tg.eff & SSHD_TOG_REALMS) tg_send(SSHD_EV_TOG_REALM, b, sizeof b);
        RLOG("[coop-realm] left %s: %s (tears %d, set %d)\n", from, g_max_counter >= COUNTER_MAX ? "done" : "not finished", g_max_counter, sshd_tears_total(&g_set));
    }
    if (!g_env_done) read_env();
    g_ntr = 0, g_pending_add = 0, g_last_counter = -1, g_max_counter = 0, g_ndumps = 0, g_nseen = 0, g_first_actor_frame = 0, g_goto_done = false, g_resend = false;
    g_left_sent = false, g_realm_start_ms = 0, g_goto_last = 0, g_have_start = false, g_fell_ms = 0, g_end_i = 0;
    g_need_last = false, g_last_self = 0, g_last_their_key = 0, g_nmade = 0;
    memset(g_dw, 0, sizeof g_dw);
    sshd_tears_clear(&g_set);
    (void)to;
}

void tg_realm_partner_arrived(void) {
    if (g_tg.kind != SSHD_STAGE_REALM || !(g_tg.eff & SSHD_TOG_REALMS)) return;
    SshdTogRealm m = {SSHD_REALM_SYNC, g_tg.stage_hash, 0, 0};
    uint8_t b[SSHD_TOG_REALM_SIZE];
    sshd_tog_realm_encode(&m, b);
    tg_send(SSHD_EV_TOG_REALM, b, sizeof b);
    RLOG("[coop-realm] the partner is in %.8s with me: asked for its tears (I hold %d)\n", g_tg.stage, sshd_tears_total(&g_set));
}

static void send_tear(uint32_t key) {
    SshdTogRealm m = {SSHD_REALM_TEAR, g_tg.stage_hash, key, (uint8_t)sshd_tears_total(&g_set)};
    uint8_t b[SSHD_TOG_REALM_SIZE];
    sshd_tog_realm_encode(&m, b);
    tg_send(SSHD_EV_TOG_REALM, b, sizeof b);
}

// the tear item of this realm (43 Farore S100, 44 Din S200, 45 Nayru S300, 46 the Goddess's S000): what a tracked tear says, else by the stage's name
static uint8_t tear_item_here(void) {
    if (g_ntr > 0) return g_tr[0].id;
    return g_tg.stage[1] == '1' ? 43 : g_tg.stage[1] == '2' ? 44 : g_tg.stage[1] == '3' ? 45 : 46;
}
static Tear *by_key(uint32_t key) {
    for (int i = 0; i < g_ntr; i++)
        if (g_tr[i].key == key) return &g_tr[i];
    return NULL;
}

// a tear of mine was taken: the nearest tracked one to my Link that is not already in the set
static void local_pickup(const char *how) {
    uint64_t pl = tg_player();
    if (g_need_last && g_last_self) {  // the tear made on my Link for the partner's completing tear was collected: the partner knows that tear already
        RLOG("[coop-realm] f%llu the tear made on my Link for the partner's last tear was taken by my own pick-up (%s) %llu frames after it was needed (made %u times): the game counts it and runs its own finish\n",
             (unsigned long long)g_tg.frame, how, (unsigned long long)(g_tg.frame - g_last_frame), g_last_makes);
        g_need_last = false, g_last_self = 0;
        return;
    }
    // Both of us took the same tear: the partner's TEAR removed (or counted) it a moment ago and now my own get of it raised my counter too. Without this the one
    // tear counts twice and a number no actor matches goes to the partner, who counts it as well (seen in a 15-tear run).
    for (int i = 0; pl && i < g_ntr; i++) {
        Tear *t = &g_tr[i];
        const float *me = tg_fp(pl + TG_A_POS);
        float d = (t->pos[0] - me[0]) * (t->pos[0] - me[0]) + (t->pos[1] - me[1]) * (t->pos[1] - me[1]) + (t->pos[2] - me[2]) * (t->pos[2] - me[2]);
        if (!t->theirs_ms || g_tg.ms - t->theirs_ms > 15000 || d > 400.0f * 400.0f) continue;
        t->theirs_ms = 0;
        if (g_pending_add > 0) g_pending_add--;  // (their +1 not applied yet: my get was it)
        else {
            uint16_t cnt = tg_item_value(TG_COUNTER_TEARS);  // (never taken back from 15: the gate has seen it, and what made it 15 was a real pick-up)
            if (cnt && cnt != 0xffff && cnt < COUNTER_MAX && tg_item_set(TG_COUNTER_TEARS, (uint16_t)(cnt - 1))) g_last_counter = cnt - 1;
        }
        RLOG("[coop-realm] we both took tear %08x: counted once\n", t->key);
        return;
    }
    Tear *best = NULL;
    float bd = 1e30f;
    for (int i = 0; i < g_ntr; i++) {
        Tear *t = &g_tr[i];
        if (sshd_tears_has(&g_set, t->key)) continue;
        float *p = pl && !t->gone && tg_alive(t->self) ? tg_fp(t->self + TG_A_POS) : t->pos;
        const float *me = pl ? tg_fp(pl + TG_A_POS) : t->pos;
        float d = (p[0] - me[0]) * (p[0] - me[0]) + (p[1] - me[1]) * (p[1] - me[1]) + (p[2] - me[2]) * (p[2] - me[2]);
        if (d < bd) bd = d, best = t;
    }
    uint32_t key = best ? best->key : 0xFFFF0000u | (uint32_t)(sshd_tears_total(&g_set) + 1);  // (unknown tear: a number the partner will not match to an actor)
    if (best && bd > 900.0f * 900.0f) key = 0xFFFF0000u | (uint32_t)(sshd_tears_total(&g_set) + 1);
    if (sshd_tears_add(&g_set, key, true) == 1) {
        send_tear(key);
        RLOG("[coop-realm] my tear (%s): key %08x%s, %d now; sent\n", how, key, best && (key & 0xFFFF0000u) != 0xFFFF0000u ? "" : " (no actor matched)", sshd_tears_total(&g_set));
    }
}

void tg_realm_rx(const uint8_t *d, int len, uint64_t at) {
    (void)at;
    SshdTogRealm m;
    if (!sshd_tog_realm_decode(d, len, &m)) return;
    if (m.op == SSHD_REALM_LEFT) {
        RLOG("[coop-realm] the partner left its realm: %s\n", m.n == SSHD_LEFT_DONE ? "finished" : "not finished (sent back)");
        if (g_tg.kind == SSHD_STAGE_REALM) tg_toast(m.n == SSHD_LEFT_DONE ? "Partner finished the trial" : "Partner left the trial");
        return;
    }
    if (g_tg.kind != SSHD_STAGE_REALM || m.stage != g_tg.stage_hash || !on()) return;
    if (m.op == SSHD_REALM_SYNC) { g_resend = true, g_resend_i = 0; return; }
    if (m.op != SSHD_REALM_TEAR) return;
    if (sshd_tears_add(&g_set, m.key, false) != 1) return;  // known already (a resend, or we both took it)
    Tear *t = by_key(m.key);
    bool removed = false;
    g_last_their_key = m.key;
    if (t) t->theirs_ms = g_tg.ms;
    if (t && tg_alive(t->self)) tg_wr8(t->self + TG_A_DELETE, 1), t->gone = true, removed = true;
    g_pending_add++;
    RLOG("[coop-realm] the partner took tear %08x (it holds %d): actor %s, my counter +1 pending, set %d\n", m.key, m.n, removed ? "removed" : t ? "already gone" : "not here (yet)", sshd_tears_total(&g_set));
}

static const char *kind_name(uint16_t p) {
    switch (p) {
    case TG_PROF_E_SIREN: return "E_SIREN";
    case TG_PROF_SIREN_TAG: return "SIREN_TAG";
    case TG_PROF_ITEM: return "ITEM";
    case TG_PROF_OBJ_WARP: return "OBJ_WARP";
    case TG_PROF_TAG_DEFEAT_BOSS: return "TAG_DEFEAT_BOSS";
    default: return "?";
    }
}

static void probe_actor(uint64_t a, uint16_t prof, uint64_t now) {
    uint8_t id = (uint8_t)(tg_rd32(a + TG_A_PARAMS1) & 0xff);
    float *p = tg_fp(a + TG_A_POS);
    RLOG("[coop-realm] probe: %s #%u at %#llx vtable +%#llx params1 %08x params2 %08x objid %u room %d hp@42e %u pos %.0f %.0f %.0f%s\n", kind_name(prof), prof, (unsigned long long)a,
         (unsigned long long)(tg_rd64(a) - MAIN_BASE), tg_rd32(a + TG_A_PARAMS1), tg_rd32(a + TG_A_PARAMS2), tg_rd16(a + TG_A_OBJID), (int8_t)tg_rd8(a + TG_A_ROOM), tg_rd16(a + TG_A_HP), p[0],
         p[1], p[2], prof == TG_PROF_ITEM ? (id >= TG_ITEM_TEAR_FIRST && id <= TG_ITEM_TEAR_LAST ? " (a tear)" : id == TG_ITEM_LIGHT_FRUIT ? " (light fruit)" : "") : "");
    if ((prof == TG_PROF_SIREN_TAG || prof == TG_PROF_E_SIREN) && g_ndumps < 6) {
        g_dumps[g_ndumps].addr = a, g_dumps[g_ndumps].first_ms = now, g_dumps[g_ndumps].done = 0;
        g_dumps[g_ndumps].tag = prof == TG_PROF_SIREN_TAG ? "sirentag" : "esiren", g_dumps[g_ndumps].n = prof == TG_PROF_SIREN_TAG ? 0x800 : 0x600;
        g_ndumps++;
    }
}

static void scan_actors(uint64_t now) {
    int n;
    const uint64_t *l = tg_list(&n);
    // mark every tracked tear: still there?
    bool seen[MAXTR] = {0};
    for (int i = 0; i < n; i++) {
        uint64_t a = l[i];
        uint16_t prof = tg_rd16(a + TG_A_PROFILE);
        bool known_kind = prof == TG_PROF_E_SIREN || prof == TG_PROF_SIREN_TAG || prof == TG_PROF_ITEM || prof == TG_PROF_OBJ_WARP || prof == TG_PROF_TAG_DEFEAT_BOSS;
        if (!known_kind) continue;
        if (!g_first_actor_frame) g_first_actor_frame = g_tg.frame;
        uint8_t id = (uint8_t)(tg_rd32(a + TG_A_PARAMS1) & 0xff);
        bool tear = prof == TG_PROF_ITEM && id >= TG_ITEM_TEAR_FIRST && id <= TG_ITEM_TEAR_LAST;
        bool made = a == g_solo_carry;
        for (int k = 0; k < g_nmade; k++) made |= g_made[k] == a;
        if (tear && made) continue;  // (a tear made on my Link: not one of the realm's fifteen)
        if (tear) {
            uint32_t key = tg_actor_key(a);
            Tear *t = NULL;
            for (int k = 0; k < g_ntr; k++)
                if (g_tr[k].self == a) t = &g_tr[k], seen[k] = true;
            if (!t && g_ntr < MAXTR) {
                t = &g_tr[g_ntr];
                memset(t, 0, sizeof *t);
                t->self = a, t->key = key, t->id = id, t->p1 = tg_rd32(a + TG_A_PARAMS1);
                seen[g_ntr] = true;
                g_ntr++;
                if (g_tg.log_mode) probe_actor(a, prof, now);
                RLOG("[coop-realm] tear %08x (item %u) at %.0f %.0f %.0f%s\n", key, id, tg_fp(a + TG_A_POS)[0], tg_fp(a + TG_A_POS)[1], tg_fp(a + TG_A_POS)[2], sshd_tears_has(&g_set, key) ? " (the partner has it)" : "");
                if (sshd_tears_has(&g_set, key)) tg_wr8(a + TG_A_DELETE, 1), t->gone = true;  // (it appeared after the partner took it: out at once)
            }
            if (t) memcpy(t->pos, tg_fp(a + TG_A_POS), 12);
        } else if (g_tg.log_mode) {  // (probe) the first of each kind of actor, once
            bool already = false;
            for (int k = 0; k < g_nseen; k++) already |= g_seen_profiles[k] == (((uint64_t)prof << 32) | (prof == TG_PROF_ITEM ? id : 0));
            if (!already && g_nseen < 16) g_seen_profiles[g_nseen++] = (uint64_t)prof << 32 | (prof == TG_PROF_ITEM ? id : 0), probe_actor(a, prof, now);
        }
    }
    // a tracked tear that is gone and was not removed by us: taken (a pick-up deletes its actor after the get-demo)
    uint64_t pl = tg_player();
    for (int k = 0; k < g_ntr; k++) {
        Tear *t = &g_tr[k];
        if (t->gone) continue;
        if (seen[k] && tg_alive(t->self)) continue;
        t->gone = true;
        const float *me = pl ? tg_fp(pl + TG_A_POS) : NULL;
        float d2 = me ? (t->pos[0] - me[0]) * (t->pos[0] - me[0]) + (t->pos[1] - me[1]) * (t->pos[1] - me[1]) + (t->pos[2] - me[2]) * (t->pos[2] - me[2]) : 1e30f;
        if (!sshd_tears_has(&g_set, t->key) && d2 < 800.0f * 800.0f) {
            if (sshd_tears_add(&g_set, t->key, true) == 1) {
                send_tear(t->key);
                RLOG("[coop-realm] my tear (actor gone): key %08x, %d now; sent\n", t->key, sshd_tears_total(&g_set));
            }
        } else RLOG("[coop-realm] tear %08x actor gone (%s)\n", t->key, sshd_tears_has(&g_set, t->key) ? "known" : "far from me: not a pick-up of mine");
    }
}

static uint64_t find_gate(void) {
    int na;
    const uint64_t *l = tg_list(&na);
    for (int i = 0; i < na; i++)
        if (tg_alive(l[i]) && tg_rd16(l[i] + TG_A_PROFILE) == TG_PROF_OBJ_WARP && (tg_rd8(l[i] + 0x1246) & 4)) return l[i];  // (bit 2: a trial's gate)
    return 0;
}
static bool event_running(void) {
    uint64_t ev = tg_rd64(MAIN_BASE + 0x182ded8ull);
    return tg_guest_ptr(ev) && tg_rd32(ev + 0x248) != 0;
}
// Put a tear item on my Link: where the test driver's pick-ups happen (my Link 1 unit beside it and 20 above its origin).
static void place_on_link(uint64_t tear, uint64_t pl) {
    const float *me = tg_fp(pl + TG_A_POS);
    float to[3] = {me[0], me[1] - 20.0f, me[2] - 1.0f};
    memcpy(tg_fp(tear + TG_A_POS), to, 12);
    if (g_carry_mode & 1) memcpy(tg_fp(tear + 0x1b0), to, 12), memcpy(tg_fp(tear + 0x1bc), to, 12);
    if (g_carry_mode & 2) tg_wr8(tear + TG_A_ROOM, tg_rd8(pl + TG_A_ROOM));
}
// The partner's tears would take my counter to 15: it is held at 14 (tg_realm_tick) and a tear is made on my Link for the game's own pick-up. The tear is the same
// item actor a placed tear is (profile ITEM, the params1 of my copy of the partner's last tear), created at my Link's position by the game's own actor creation
// (coop_flags_make_item_at); it is kept on him until the counter rises (local_pickup), and removed and made again if that takes too long. Nothing here ever writes
// the 15th: until a pick-up happens the counter stays at 14 and the gate idle.
static void need_last(void) {
    if (g_need_last) return;
    g_need_last = true, g_last_self = 0, g_last_ms = 0, g_last_tick_ms = g_tg.ms, g_last_made_ms = 0, g_last_makes = 0, g_last_frame = g_tg.frame;
    RLOG("[coop-realm] f%llu the partner's tears complete the count: my counter stays at %d and a tear is made on my Link for the game's own pick-up\n", (unsigned long long)g_tg.frame, COUNTER_MAX - 1);
}
static void last_tick(uint16_t cnt) {
    if (!g_need_last) return;
    uint64_t pl = tg_player(), now = g_tg.ms, dt = now - g_last_tick_ms;
    g_last_tick_ms = now;
    if (cnt != 0xffff && cnt >= COUNTER_MAX) { g_need_last = false; return; }  // (counted)
    if (!on() || !pl || g_pending_add > 0 || cnt != COUNTER_MAX - 1) return;
    bool there = g_last_self && tg_alive(g_last_self) && tg_rd16(g_last_self + TG_A_PROFILE) == TG_PROF_ITEM;
    if (there) {
        place_on_link(g_last_self, pl);
        if (!event_running() && dt < 1000) g_last_ms += dt, g_last_free_frames++;
        if (g_last_ms <= LAST_AGAIN_MS || g_last_free_frames <= LAST_AGAIN_FRAMES) return;
    } else if (g_last_made_ms && (now - g_last_made_ms < LAST_MAKING_MS || g_tg.frame - g_last_made_frame < LAST_MAKING_FRAMES)) return;  // (being created)
    if (event_running()) return;
    if (there) tg_wr8(g_last_self + TG_A_DELETE, 1);
    Tear *t = by_key(g_last_their_key);
    uint32_t p1 = t && t->p1 ? t->p1 : (0x0007fe00u | tear_item_here());
    uint64_t a = coop_flags_make_item_at(g_tg.cpu, p1, pl + TG_A_POS, (int8_t)tg_rd8(pl + TG_A_ROOM));
    g_last_makes++;
    RLOG("[coop-realm] f%llu a tear (params1 %08x) on my Link for the partner's last tear, time %u%s: %s\n", (unsigned long long)g_tg.frame, p1, g_last_makes,
         there ? " (the one before was not picked up)" : "", a ? "made" : "not made (my Link is not ready)");
    g_last_self = a, g_last_ms = 0, g_last_free_frames = 0;
    if (a) {
        int k = 0;
        for (int i = 0; i < g_nmade; i++)  // (drop the ones that are gone)
            if (tg_guest_ptr(g_made[i]) && tg_rd8(g_made[i] + TG_A_LIFE) == 1 && tg_rd16(g_made[i] + TG_A_PROFILE) == TG_PROF_ITEM) g_made[k++] = g_made[i];
        g_nmade = k;
        if (g_nmade == 8) memmove(g_made, g_made + 1, 7 * sizeof g_made[0]), g_nmade = 7;
        g_made[g_nmade++] = a;
    }
    g_last_made_ms = now, g_last_made_frame = a ? g_tg.frame : g_tg.frame - LAST_MAKING_FRAMES;
    if (!a) g_last_made_ms = now - LAST_MAKING_MS + 500;  // (not made: again in half a second)
}

// (probe) the trial's gate (OBJ_WARP, dAcOWarp_c): its state, its private bytes and what its Wait state tests, logged whenever one changes. Offsets from the
// disassembly of its state functions (main+0x9d3adc Wait, 0x9d4010 SirenFinish ...): see coop-together.md, "How a trial ends".
#define GATE_STATE 0xf38     // the state manager's current StateID (name pointer at +8)
#define GATE_PRIV 0x1244     // first of the private bytes
#define GATE_PRIV_N 0x34
#define GATE_REF 0x11f0      // the actor Link has to come near once the gate is "finished"
#define G_LINK2 (MAIN_BASE + 0x2bf9940ull)     // the player pointer the gate measures against
#define G_SIREN (MAIN_BASE + 0x2bf9a70ull)     // set while a trial runs
#define G_EVMGR (MAIN_BASE + 0x182ded8ull)     // +0x248: an event is running
#define G_MODE (MAIN_BASE + 0x166cc10ull)      // a global mode the gate's Wait state tests for 8
#define G_HUD (MAIN_BASE + 0x183c9c8ull)       // three bytes the gate sets for the HUD (+1 at main+0x9d3d3c)
static void gate_probe(void) {
    static uint64_t gate, last_scan_frame;
    static uint8_t last[GATE_PRIV_N];
    static char last_state[40];
    static uint64_t last_ref, last_siren;
    static uint32_t last_mode = ~0u, last_hud = ~0u;
    static int last_band = -1;
    static unsigned n;
    if (!tg_alive(gate) || tg_rd16(gate + TG_A_PROFILE) != TG_PROF_OBJ_WARP) {
        gate = 0;
        if (g_tg.frame == last_scan_frame) return;
        last_scan_frame = g_tg.frame;
        int na;
        const uint64_t *l = tg_list(&na);
        for (int i = 0; i < na; i++)
            if (tg_alive(l[i]) && tg_rd16(l[i] + TG_A_PROFILE) == TG_PROF_OBJ_WARP) gate = l[i];
        if (!gate) return;
        memset(last, 0xee, sizeof last), last_state[0] = 0, last_band = -1;
    }
    uint8_t b[GATE_PRIV_N];
    memcpy(b, (const void *)(uintptr_t)(gate + GATE_PRIV), sizeof b);
    char st[40] = "?";
    uint64_t sp = tg_rd64(gate + GATE_STATE), np = tg_guest_ptr(sp) ? tg_rd64(sp + 8) : 0;
    if (np > MAIN_BASE && np < MAIN_BASE + 0x3000000ull) {
        const char *nm = (const char *)(uintptr_t)np, *c = strstr(nm, "StateID_");
        snprintf(st, sizeof st, "%.39s", c ? c + 8 : nm);
    }
    uint64_t ref = tg_rd64(gate + GATE_REF), siren = tg_rd64(G_SIREN), ev = tg_rd64(G_EVMGR), l2 = tg_rd64(G_LINK2);
    uint32_t evbusy = tg_guest_ptr(ev) ? tg_rd32(ev + 0x248) : 0;
    float dg = -1, dr = -1;
    if (tg_guest_ptr(l2)) {
        const float *me = tg_fp(l2 + TG_A_POS), *g = tg_fp(gate + TG_A_POS);
        dg = sqrtf((me[0] - g[0]) * (me[0] - g[0]) + (me[2] - g[2]) * (me[2] - g[2]));
        if (tg_guest_ptr(ref)) {
            const float *r = tg_fp(ref + TG_A_POS);
            dr = sqrtf((me[0] - r[0]) * (me[0] - r[0]) + (me[2] - r[2]) * (me[2] - r[2]));
        }
    }
    int band = dg < 0 ? -1 : dg < 150 ? 0 : dg < 500 ? 1 : dg < 600 ? 2 : 3;
    uint32_t mode = tg_rd32(G_MODE), hud = tg_rd32(G_HUD) & 0xffffff;
    if (!memcmp(b, last, sizeof b) && !strcmp(st, last_state) && ref == last_ref && siren == last_siren && band == last_band && mode == last_mode && hud == last_hud) return;
    memcpy(last, b, sizeof b), snprintf(last_state, sizeof last_state, "%s", st), last_ref = ref, last_siren = siren, last_band = band, last_mode = mode, last_hud = hud;
    if (!strcmp(st, "GetItem") && b[0x125d - GATE_PRIV]) g_reward_item = b[0x125d - GATE_PRIV];  // (the item the gate's GetItem state hands out, main+0x9d4240)
    if (n++ >= 600) return;
    char hex[GATE_PRIV_N * 3 + 1];
    for (int i = 0; i < GATE_PRIV_N; i++) snprintf(hex + i * 3, 4, "%02x%s", b[i], (i & 3) == 3 ? "|" : " ");
    LOG("[coop-realm] gate f%llu %s tears %u ev %u siren %d mode %d hud %06x dLink gate %.0f ref %.0f%s +1258: %s\n", (unsigned long long)g_tg.frame, st, tg_item_value(TG_COUNTER_TEARS), evbusy,
        siren != 0, (int)mode, hud, dg, dr, l2 == tg_player() ? "" : " (link2 != player)", hex + 0x14 * 3);
}

// (probe) what a finished trial leaves behind, read through the game's own flag managers in whatever stage my Link is: the four "trial complete" story flags
// (206..209: Faron, Eldin, Lanayru, Skyloft; the gate itself tests them at main+0x9d5434) and the item flag of the reward the gate handed out.
static void finish_watch(void) {
    static uint16_t last_story[4] = {0xffff, 0xffff, 0xffff, 0xffff};
    static const char *const NAME[4] = {"Faron", "Eldin", "Lanayru", "Skyloft"};
    for (int i = 0; i < 4; i++) {
        uint16_t v = coop_flags_story_value(206u + (unsigned)i);
        if (v == 0xffff || v == last_story[i]) continue;
        LOG("[coop-realm] f%llu story flag #%d (%s trial complete) %s%u in %.8s\n", (unsigned long long)g_tg.frame, 206 + i, NAME[i], last_story[i] == 0xffff ? "reads " : "-> ", v, g_tg.stage);
        last_story[i] = v;
    }
    // the four trials' rewards (the gate's GetItem state, main+0x9d4134: Water Dragon's Scale 68, Clawshots 20, Fireshield Earrings 138, Stone of Trials 180)
    static const int REWARD[4] = {68, 20, 138, 180};
    static uint16_t last_item[4] = {0xffff, 0xffff, 0xffff, 0xffff};
    for (int i = 0; i < 4; i++) {
        uint16_t v = tg_item_value((unsigned)REWARD[i]);
        if (v == 0xffff || v == last_item[i]) continue;
        LOG("[coop-realm] f%llu reward item #%d: item flag %s%u in %.8s%s\n", (unsigned long long)g_tg.frame, REWARD[i], last_item[i] == 0xffff ? "reads " : "-> ", v, g_tg.stage,
            REWARD[i] == g_reward_item ? " (what this trial's gate handed out)" : "");
        last_item[i] = v;
    }
}

void tg_realm_tick(void) {
    if (g_tg.log_mode) finish_watch();
    if (g_tg.kind != SSHD_STAGE_REALM) return;
    if (!g_env_done) read_env();
    if (!g_tg.eff && !g_tg.log_mode) return;
    uint64_t now = g_tg.ms;
    if (!g_realm_start_ms) g_realm_start_ms = now;
    if (tg_list_fresh()) scan_actors(now);
    // the tear counter: a local rise is a pick-up; what I add for the partner is applied here and not mistaken for one
    uint16_t cnt = tg_item_value(TG_COUNTER_TEARS);
    if (cnt != 0xffff) {
        if (g_last_counter < 0) {
            g_last_counter = cnt;
            if (g_tg.log_mode) RLOG("[coop-realm] tear counter (item %d) reads %u at the start\n", TG_COUNTER_TEARS, cnt);
        } else if ((int)cnt > g_last_counter) {
            RLOG("[coop-realm] tear counter %d -> %u\n", g_last_counter, cnt);
            int was = g_last_counter;
            g_last_counter = cnt;
            for (int i = was; i < (int)cnt && on(); i++) local_pickup("counter");
        } else if ((int)cnt < g_last_counter) {
            uint64_t pl = tg_player();
            const float *me = pl ? tg_fp(pl + TG_A_POS) : g_start_pos;
            float nearest = -1.0f;  // (the Guardians: were they on me?)
            int na;
            const uint64_t *al = tg_list(&na);
            for (int i = 0; i < na && pl; i++) {
                if (!tg_alive(al[i]) || tg_rd16(al[i] + TG_A_PROFILE) != TG_PROF_E_SIREN) continue;
                const float *p = tg_fp(al[i] + TG_A_POS);
                float d = sqrtf((p[0] - me[0]) * (p[0] - me[0]) + (p[1] - me[1]) * (p[1] - me[1]) + (p[2] - me[2]) * (p[2] - me[2]));
                if (nearest < 0 || d < nearest) nearest = d;
            }
            RLOG("[coop-realm] tear counter %d -> %u (fell) f%llu, %llu s in, my Link %.0f %.0f %.0f, nearest Guardian %.0f\n", g_last_counter, cnt, (unsigned long long)g_tg.frame,
                 (unsigned long long)((now - g_realm_start_ms) / 1000), me[0], me[1], me[2], nearest);
            g_last_counter = cnt;
            if (cnt == 0) {  // the trial starts over for me: my tears are back in my world; forget them and ask the partner for what it holds
                sshd_tears_clear(&g_set);
                g_ntr = 0, g_pending_add = 0, g_max_counter = 0;
                g_fell_ms = now, g_need_last = false, g_last_self = 0, g_nmade = 0;
            }
        }
        if ((int)cnt > g_max_counter) g_max_counter = cnt;
        if (g_test_quit_at > 0 && (int)cnt >= g_test_quit_at && !g_tg.test_only) {
            LOG("[coop-realm] TEST: f%llu my counter reads %u: this instance ends now (LARECOMP_COOP_TOG_QUIT_AT)\n", (unsigned long long)g_tg.frame, cnt);
            fflush(NULL);
            _Exit(0);
        }
        cnt = tg_item_value(TG_COUNTER_TEARS);  // (local_pickup may have taken a double one back)
        if (g_pending_add > 0 && on() && g_tg.cpu && cnt != 0xffff) {
            int nv = (int)cnt + g_pending_add;
            bool hold = g_test_carry != 0 && nv >= COUNTER_MAX && cnt < COUNTER_MAX;  // the 15th is never written: a tear made on my Link, picked up by the game
            if (hold) nv = COUNTER_MAX - 1;
            if (nv > COUNTER_MAX) nv = COUNTER_MAX;
            if (nv != (int)cnt && tg_item_set(TG_COUNTER_TEARS, (uint16_t)nv)) {
                RLOG("[coop-realm] my counter %u -> %u (the partner's tears), reads %u\n", cnt, nv, tg_item_value(TG_COUNTER_TEARS));
                g_last_counter = nv;
                if (nv > g_max_counter) g_max_counter = nv;
            }
            g_pending_add = 0;
            if (hold) need_last();
        }
    }
    if (on() && g_tg.cpu) last_tick(tg_item_value(TG_COUNTER_TEARS));
    if (g_fell_ms && now - g_fell_ms >= 4000) {  // (the game's own restart is over by then)
        g_fell_ms = 0;
        if (g_tg.partner_here) tg_realm_partner_arrived();
    }
    // the dungeon flag words (the game keeps which tears are taken there): logged when they change
    if (g_tg.log_mode) {
        gate_probe();
        uint16_t w[8];
        for (int i = 0; i < 8; i++) w[i] = tg_rd16(W_DUNGEON + 2ull * (uint64_t)i);
        if (memcmp(w, g_dw, sizeof w)) {
            memcpy(g_dw, w, sizeof w);
            RLOG("[coop-realm] dungeon flag words: %04x %04x %04x %04x %04x %04x %04x %04x\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        static uint64_t last_t;
        if (now - last_t >= 5000) {
            last_t = now;
            RLOG("[coop-realm] %.8s %llu s in: tear counter %u (max %d), set %d, tracked tears %d%s\n", g_tg.stage, (unsigned long long)((now - g_realm_start_ms) / 1000), cnt, g_max_counter,
                 sshd_tears_total(&g_set), g_ntr, g_tg.partner_here ? ", partner here" : "");
        }
        static uint64_t last_tag;
        static unsigned tagn;
        if (now - last_tag >= 10000) {  // (the timer tag every 10 s: what counts down)
            last_tag = now;
            for (int i = 0; i < g_ndumps; i++)
                if (!strcmp(g_dumps[i].tag, "sirentag") && tg_alive(g_dumps[i].addr)) {
                    char tag[48];
                    snprintf(tag, sizeof tag, "tagt%02u", tagn++);
                    tg_dump(tag, g_dumps[i].addr, g_dumps[i].n);
                    break;
                }
        }
        for (int i = 0; i < g_ndumps; i++) {  // raw memory at +1 s, +5 s, +15 s after first sight
            static const uint64_t at[3] = {1000, 5000, 15000};
            if (g_dumps[i].done < 3 && now - g_dumps[i].first_ms >= at[g_dumps[i].done]) {
                char tag[48];
                snprintf(tag, sizeof tag, "%s_%d_%d", g_dumps[i].tag, i, g_dumps[i].done);
                tg_dump(tag, g_dumps[i].addr, g_dumps[i].n);
                g_dumps[i].done++;
            }
        }
    }
    // the partner asked for my tears: a few a frame
    if (g_resend && on()) {
        int sent = 0;
        while (g_resend_i < g_set.n && sent < 4) {
            send_tear(g_set.key[g_resend_i]), sent++;  // (all of them, the asker's own too: a player who was caught and came back gets the full count)
            g_resend_i++;
        }
        if (g_resend_i >= g_set.n) g_resend = false;
    }
    if (g_solo_carry && !g_tg.test_only) {  // (test) a tear being brought to my Link
        bool there = tg_alive(g_solo_carry) && tg_rd16(g_solo_carry + TG_A_PROFILE) == TG_PROF_ITEM && tg_player();
        if (there) g_solo_making = 0;
        if (!there && g_solo_making && g_tg.frame - g_solo_carry_frame < 20) return;  // (a tear just made: not created yet)
        if (there && g_tg.frame - g_solo_carry_frame > 120) {  // not taken: back where it was, and not tried again
            RLOG("[coop-realm] TEST: the tear brought to my Link was NOT picked up in 120 frames: put back\n");
            memcpy(tg_fp(g_solo_carry + TG_A_POS), g_solo_home, 12);
            if (g_solo_nskip < 16) g_solo_skip[g_solo_nskip++] = g_solo_carry;
            g_solo_carry = 0;
        } else if (there) place_on_link(g_solo_carry, tg_player());
        else {
            RLOG("[coop-realm] TEST: the tear brought to my Link is gone after %llu frames (counter %u)\n", (unsigned long long)(g_tg.frame - g_solo_carry_frame), tg_item_value(TG_COUNTER_TEARS));
            g_solo_carry = 0;
        }
    }
    // test driver: put my Link next to a tear (first / last in the actor list) / the guardian / a light fruit
    if (!g_have_start && g_first_actor_frame && tg_player()) memcpy(g_start_pos, tg_fp(tg_player() + TG_A_POS), 12), g_have_start = true;
    if (g_goto_done && g_goto_every && g_tg.frame >= g_goto_last + (uint64_t)g_goto_every) g_goto_done = false;
    if (g_goto_frames && !g_goto_done && g_first_actor_frame && g_tg.frame >= g_first_actor_frame + (uint64_t)g_goto_frames && !g_tg.test_only) {
        int n;
        const uint64_t *l = tg_list(&n);
        uint64_t pick = 0;
        bool last = !strcmp(g_goto_kind, "tearlast");
        for (int i = 0; i < n; i++) {
            uint64_t a = l[i];
            uint16_t prof = tg_rd16(a + TG_A_PROFILE);
            uint8_t id = (uint8_t)(tg_rd32(a + TG_A_PARAMS1) & 0xff);
            if (g_test_stop_at >= 0 && (int)tg_item_value(TG_COUNTER_TEARS) >= g_test_stop_at && (!strcmp(g_goto_kind, "tear") || last)) break;
            bool carry = !strcmp(g_goto_kind, "carry") || !strcmp(g_goto_kind, "remake");
            if (carry && g_solo_carry) break;
            bool skipped = false;
            for (int k = 0; carry && k < g_solo_nskip; k++) skipped |= g_solo_skip[k] == a;
            if (skipped) continue;
            bool hit = (!strcmp(g_goto_kind, "tear") || last || carry) ? (prof == TG_PROF_ITEM && id >= TG_ITEM_TEAR_FIRST && id <= TG_ITEM_TEAR_LAST && !sshd_tears_has(&g_set, tg_actor_key(a)))
                       : !strcmp(g_goto_kind, "siren") ? prof == TG_PROF_E_SIREN
                       : !strcmp(g_goto_kind, "gate")  ? prof == TG_PROF_OBJ_WARP
                       : !strcmp(g_goto_kind, "fruit") ? (prof == TG_PROF_ITEM && id == TG_ITEM_LIGHT_FRUIT)
                                                         : false;
            if (!hit || !tg_alive(a)) continue;
            pick = a;
            if (!last) break;
        }
        if (!pick && g_end_n > 0 && g_goto_every && (!strcmp(g_goto_kind, "tear") || last || !strcmp(g_goto_kind, "end") || !strcmp(g_goto_kind, "carry") || !strcmp(g_goto_kind, "remake")) && tg_item_value(TG_COUNTER_TEARS) >= COUNTER_MAX) {
            uint64_t gate = find_gate();
            g_goto_done = true, g_goto_last = g_tg.frame;
            if (gate && g_end_i < g_end_n && (g_end_i == 0 || g_tg.frame >= g_end_at)) {
                tg_move_link_near(tg_fp(gate + TG_A_POS), (float)g_end_dist[g_end_i]);
                RLOG("[coop-realm] TEST: no tear left: f%llu my Link goes %d units from the gate (step %d, counter %u)\n", (unsigned long long)g_tg.frame, g_end_dist[g_end_i], g_end_i, tg_item_value(TG_COUNTER_TEARS));
                g_end_at = g_tg.frame + (uint64_t)g_end_frames[g_end_i];
                g_end_i++;
            }
        } else if (!pick && g_end_n <= 0 && g_test_stop_at < 0 && g_goto_every && g_have_start && (!strcmp(g_goto_kind, "tear") || last)) {
            static unsigned back;  // (off the circle and onto it again: what a walk back would do)
            float off[3] = {g_start_pos[0] + 500.0f, g_start_pos[1], g_start_pos[2]};
            const float *to = g_start_pos;
            for (int i = 0; i < n; i++)
                if (tg_alive(l[i]) && tg_rd16(l[i] + TG_A_PROFILE) == TG_PROF_OBJ_WARP) to = tg_fp(l[i] + TG_A_POS);  // (the trial's gate itself)
            tg_move_link_near(back++ & 1 ? to : off, 1.0f);
            g_goto_done = true, g_goto_last = g_tg.frame;
            RLOG("[coop-realm] TEST: no tear left: my Link goes back to the start %.0f %.0f %.0f (counter %u)\n", g_start_pos[0], g_start_pos[1], g_start_pos[2], tg_item_value(TG_COUNTER_TEARS));
        }
        if (pick && !strcmp(g_goto_kind, "remake")) {  // (test, one instance) remove this tear and make it again on my Link, then keep that one on him
            uint32_t p1 = tg_rd32(pick + TG_A_PARAMS1);
            uint64_t pl = tg_player();
            tg_wr8(pick + TG_A_DELETE, 1);
            uint64_t a = coop_flags_make_item_at(g_tg.cpu, p1, pl + TG_A_POS, (int8_t)tg_rd8(pl + TG_A_ROOM));
            g_goto_last = g_tg.frame, g_goto_done = true;
            g_solo_carry = a, g_solo_carry_frame = g_tg.frame, g_solo_making = 1;
            memcpy(g_solo_home, tg_fp(pl + TG_A_POS), 12);
            RLOG("[coop-realm] TEST: f%llu a tear removed and made again on my Link (params1 %08x): %s (counter %u)\n", (unsigned long long)g_tg.frame, p1, a ? "made" : "not made", tg_item_value(TG_COUNTER_TEARS));
        } else if (pick && !strcmp(g_goto_kind, "carry")) {
            const float *tp = tg_fp(pick + TG_A_POS), *me = tg_fp(tg_player() + TG_A_POS);
            g_solo_carry = pick, g_solo_carry_frame = g_goto_last = g_tg.frame, g_goto_done = true;
            memcpy(g_solo_home, tp, 12);
            RLOG("[coop-realm] TEST: f%llu the tear at %.0f %.0f %.0f (%.0f units away) is brought to my Link (mode %d)\n", (unsigned long long)g_tg.frame, tp[0], tp[1], tp[2],
                 sqrtf((tp[0] - me[0]) * (tp[0] - me[0]) + (tp[1] - me[1]) * (tp[1] - me[1]) + (tp[2] - me[2]) * (tp[2] - me[2])), g_carry_mode);
        } else if (pick) {
            g_goto_last = g_tg.frame;
            tg_move_link_near(tg_fp(pick + TG_A_POS), (float)g_goto_dist);
            g_goto_done = true;
            RLOG("[coop-realm] TEST: my Link goes %d units from a %s at %.0f %.0f %.0f\n", g_goto_dist, g_goto_kind, tg_fp(pick + TG_A_POS)[0], tg_fp(pick + TG_A_POS)[1], tg_fp(pick + TG_A_POS)[2]);
        }
    }
}
