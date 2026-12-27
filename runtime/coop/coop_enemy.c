// Skyward Sword HD co-op: shared enemies in the running game. Model, identity, ownership, hits, risks: sshd/docs/coop-enemies.md.
//
// ON whenever co-op is on (Settings > Multiplayer > Share enemies, g_settings.coop_enemies); LARECOMP_COOP_ENEMY overrides:
//   LARECOMP_COOP_ENEMY=0      off
//   LARECOMP_COOP_ENEMY=1      sync (wrap the execute of every supported enemy, send / apply snapshots, ownership, hits, kills)
//   LARECOMP_COOP_ENEMY=log    only walk the actor list and log what would be tracked (key, placement id, health): the first thing to run in a new stage
//   LARECOMP_COOP_ENEMY_TYPES=bokoblin,bat,...   only these types (names in TYPES below); default: all of them
//   LARECOMP_COOP_ENEMY_LOG=<n>  at most n lines of per-event log (default 200)
//   LARECOMP_COOP_ENEMY_RANGE=<units>  snapshots go for owned enemies within this of either player (default 4000)
//   LARECOMP_COOP_ENEMY_TEST=<f1>,<f2>,<f3>  (play-test without input, frames since the first enemy was tracked) f1: the host hands every enemy to the guest; f2: the host's
//        puppets each lose 1 health after their update, as a hit would (claim + HIT); f3: the first enemy of whoever owns it then drops to health 0 (DEAD). The paths
//        after the health change are the real ones; only the collision is replaced.
//   LARECOMP_COOP_ENEMY_DEATH=state|fx|remove|cycle  how MY copy of an enemy the partner killed goes (default state): state = its own death state where one is known
//        (Bokoblin: dAcEbc_c::StateID_Fail, so it falls and fades as on the killer's screen), then the game's own death smoke + sound (dAcEnBase_c's kill
//        function, effect only) when the owner's copy is gone; fx = the smoke + sound only; remove (or 0) = the old silent removal; cycle = play-test, state / fx in turn;
//        stateall = state, also for the classes whose death state is only found by a code scan and not run yet (DEATH table)
//   LARECOMP_COOP_ENEMY_DEATHSHOTS=1  (play-test) pictures of each such death: build/frames/death_<host|guest>_<frame>.png, every 4th frame
//   LARECOMP_COOP_ENEMY_GOTO=<frames>,<dist>[,<type>]  (play-test: real hits) that many frames after the first enemy was tracked, put MY Link <dist> units from the first
//        tracked enemy of that type (default dekubaba), facing it; the scripted input then swings the sword (a real collision, the real claim path)
//
// Runs on the GAME thread. coop_enemy_tick (once per frame, from rt_coop_avatar_tick) walks the actor list, tracks the supported enemies and wraps each one's
// execute (vtable slot 6, through a per-class vtable copy, as partner_link.c does for P2): the wrapper is where a puppet is placed and a hit is seen.
//   owner's copy : runs normally, its AI aimed at the nearer of my Link and the partner (the partner's position is put where my Link is for that one update)
//   puppet       : placed where the owner's is (snapshots, 100 ms late, blended), runs its own update (colliders, animation), put back where it was placed after it;
//                  if the local Link hurt it (health went down in that update) the hitter claims it: OWN(hit) + HIT events, and it runs free from there
// Snapshots go as unreliable aux datagrams (coop_net_send_aux), OWN / HIT / DEAD as reliable events. Damage to a player is each device's own: the copy of an enemy
// on a device hits the Link on that device (the owner's AI aims at the replayed partner for the owner's copy; the puppet's copy aims where the owner's AI aims).
//
// Guest layout (main+... 1.0.0): fBase_c profile u16 +0x10, lifecycle +0x12 (1 = running), delete request +0x13; dAcBase_c: params1 +0xc, rotation 3 x s16 +0x13c, position +0x144,
// spawn position copy +0x120, params2 +0x12c, placement id (mObjID, the defeat-flag index) u16 +0x136, room s8 +0x17c; dAcEnBase_c health u16 +0x42e (measured by Trofish's
// mod on this build: a Bokoblin's 12, 4 per sword hit). The Link position copies (SPOTS) and the centre global are from the same source.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "coop_net.h"
#include "coop_sshd.h"
#include "sshd_enemy.h"
#include "sshd_wire.h"
#include "coop_enemy.h"
#include "coop_scenes.h"

extern uint64_t renderer_present_count(void);
// (coop_sshd.c)
bool coop_sshd_send_aux(const void *data, int len);
bool coop_sshd_is_host(void);

#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define PLAYER_CENTRE (MAIN_BASE + 0x1829a30ull)  // 3 f32: Link's middle, a global copy outside him
#define A_PROFILE 0x10
#define A_LIFE 0x12
#define A_DELETE 0x13
#define A_ACTOR_LIST 0x40  // the actor list node (next +0, prev +8, owner +16), Link's is a member of the list of every actor
#define A_SPAWN 0x120
#define A_PARAMS2 0x12c
#define A_OBJID 0x136
#define A_ROT 0x13c
#define A_POS 0x144
#define A_ROOM 0x17c
#define A_HP 0x42e
#define EN_VT_SLOTS 330
#define VT_EXECUTE 6
#define MAXT 160
#define SOFT_DEAD 25.0f   // a puppet closer than this to the owner's place is left to its own AI
#define SOFT_MAX 200.0f   // farther: put on the owner's place at once
#define SOFT_PULL 0.25f   // between: this fraction of the way back each frame

// the enemies we handle: profile id, name, vtable (main+offset, as Trofish measured them: used to be sure of what the actor is). Bosses, the Silent Realm
// guardians, projectiles (Rock 0xbf, Guay's drop 0x189) and parts are not in: they stay each player's own.
static const struct { uint16_t profile; const char *name; uint32_t vt; } TYPES[] = {
    {0x16d, "bat", 0x157de18}, {0x155, "chuchu", 0x1584bf8}, {0x16e, "dekubaba", 0x157a670}, {0x17e, "bokoblin", 0x1573a90}, {0x170, "remlit", 0x1582ae8},
    {0x1a5, "aracha", 0x157d648}, {0x15c, "octorok", 0x1581410}, {0x188, "guay", 0x15791c8}, {0xc1, "moblin", 0x15800b0}, {0x158, "geko", 0x15786c0},
    {0x175, "staldra", 0x157c8d8}, {0x167, "stalfos", 0x1583608}, {0x169, "skulltula", 0x1585d28}, {0x190, "walltula", 0x1587470}, {0x173, "pyrup", 0x157af58},
    {0x174, "pyrup_s", 0x157b490}, {0x163, "magma", 0x157ef58}, {0x171, "lizalfos", 0x157ea78}, {0x164, "maguppo", 0x157f678}, {0xc0, "syakomaito", 0x1586970},
    {0x17f, "bokoblin_e", 0x1574e50}, {0x156, "beamos", 0x1576018}, {0x176, "gunho", 0x1579b30}, {0x14f, "armos", 0x1572850}, {0x178, "bfish", 0x1572de0},
    {0x18e, "hidory", 0x1572220}, {0x184, "cursed_bokoblin", 0x1575878}, {0x168, "stalmaster", 0x1583c38}, {0x185, "skytail", 0x1584590}, {0x162, "spark", 0x15851a0},
    {0x17c, "kgira", 0x157e200}, {0x17a, "bokoblin_hoc", 0x157bc80}, {0x17b, "bokoblin_oc", 0x1580e58}, {0x180, "bokoblin_archer", 0x15743c8},
};
#define NTYPES ((int)(sizeof TYPES / sizeof *TYPES))

typedef struct {
    uint64_t self;
    uint32_t key;                // what it goes by on the wire (sshd_enemy_wire_keys)
    uint32_t exact, soft;        // its own key; profile + room + spawn cell (0 = spawn not known)
    uint16_t profile, hp, last_flag_hp, st_mine;
    uint64_t st_diff_ms;
    int8_t type;
    bool ambiguous, dead_sent, delete_pending, test_hit;
    bool test_kill;              // (play-test, coop_enemy_test_kill) the next update ends with health 0, as the last hit would leave it
    bool death_state;            // killed in the partner's game and put into its own death state here
    uint64_t dead_ms, dead_frame; // when the partner's DEAD came
    SshdEnemyOwn own;
    uint64_t own_ms, hurt_ms, kill_ms, seen_ms;
    bool tgt_self;               // the owner's AI last aimed at the owner's own Link
    SshdEnemySnapEntry r[2];     // the last two snapshots from the owner (r[1] newest)
    uint64_t r_ms[2];
    int nr;
} Track;

static Track g_t[MAXT];
static int g_nt;
static int g_mode = -1;  // 0 off, 1 sync, 2 log only
static bool g_type_on[NTYPES];
static unsigned g_logmax = 200, g_logged;
static int g_my;         // 0 host, 1 guest
static uint16_t g_stage_hash;
static char g_stage[8];
static bool g_in_scope;  // this stage is shared (not a boss / Silent Realm stage) and the partner is in it
static bool g_partner_ok;
static float g_partner[3];
static uint64_t g_ms, g_frame;
static uint16_t g_snap_seq;
static uint64_t g_exec_stub;
static struct { uint64_t vt_orig, vt_copy, exec; } g_cls[64];
static int g_ncls;
static bool g_share = true;
static float g_range = 4000.0f;
static int g_test[3];
static int g_goto_frames, g_goto_dist;
static char g_goto_type[24] = "dekubaba";
static bool g_goto_done, g_nohand;
static uint64_t g_goto_next;
static int g_goto_n;
static uint16_t g_goto_hp0;
static uint64_t g_first_track_frame;
static bool g_test_hit_done;
static uint64_t g_wrapped, g_runs_owner, g_runs_puppet, g_runs_free, g_swaps, g_snaps_tx, g_snaps_rx, g_claims, g_handovers, g_kills_tx, g_kills_rx;

#define LOGE(...) do { if (g_logged < g_logmax) { g_logged++; LOG("f%llu t%llu ", (unsigned long long)g_frame, (unsigned long long)g_ms); LOG(__VA_ARGS__); } } while (0)

static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint16_t rd16(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static void wr16(uint64_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)a = v; }
static void wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }
static float *fp(uint64_t a) { return (float *)(uintptr_t)a; }
static bool guest_ptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }
static uint64_t now_ms(void) { return coop_net_now_ns() / 1000000ull; }

// ---- RX queues (co-op thread -> game thread)
#define RXQ 192
typedef struct { uint16_t type, len; uint8_t d[SSHD_ENEMY_SNAP_HEAD + SSHD_ENEMY_SNAP_MAX * SSHD_ENEMY_SNAP_ENTRY]; uint64_t at; } Rx;
static Rx g_rx[RXQ];
static int g_rx_n;
static pthread_mutex_t g_rx_lock = PTHREAD_MUTEX_INITIALIZER;
static void rx_push(uint16_t type, const uint8_t *d, int len) {
    if (g_mode != 1 || len < 1 || len > (int)sizeof g_rx[0].d) return;
    pthread_mutex_lock(&g_rx_lock);
    if (g_rx_n == RXQ) {  // full (the game is not ticking): the oldest snapshot goes, events stay
        int k = 0;
        while (k < g_rx_n && g_rx[k].type != 0) k++;  // (the first snapshot: those are replaced by newer ones anyway; events are kept)
        if (k == g_rx_n) k = 0;
        memmove(&g_rx[k], &g_rx[k + 1], sizeof g_rx[0] * (size_t)(g_rx_n - k - 1));
        g_rx_n--;
    }
    Rx *r = &g_rx[g_rx_n++];
    r->type = type, r->len = (uint16_t)len, r->at = now_ms();
    memcpy(r->d, d, (size_t)len);
    pthread_mutex_unlock(&g_rx_lock);
}
void coop_enemy_rx_event(uint16_t type, const uint8_t *data, int len) {
    if (type >= SSHD_EV_ENEMY_OWN && type <= SSHD_EV_ENEMY_DROP) rx_push(type, data, len);
}
void coop_enemy_rx_aux(const uint8_t *data, int len) {
    if (len > 0 && data[0] == SSHD_AUX_ENEMY) rx_push(0, data, len);  // (type 0: a snapshot)
}

// ---- tracks
static Track *by_self(uint64_t self) {
    for (int i = 0; i < g_nt; i++) if (g_t[i].self == self) return &g_t[i];
    return NULL;
}
static bool living_track(const Track *t) { return t->hp && !t->delete_pending && !t->kill_ms; }
static Track *by_key(uint32_t key) {
    uint32_t exact[MAXT], wire[MAXT];
    bool living[MAXT], usable[MAXT];
    for (int i = 0; i < g_nt; i++) exact[i] = g_t[i].exact, wire[i] = g_t[i].key, living[i] = living_track(&g_t[i]), usable[i] = !g_t[i].ambiguous;
    int i = sshd_enemy_find(key, exact, wire, living, usable, g_nt);
    return i < 0 ? NULL : &g_t[i];
}
// the partner in my stage on another layer: the object ids there are others
static bool layers_differ(void) {
    CoopSshdView v;
    return coop_sshd_view(&v) && v.have_partner && v.have_self && v.same_stage && v.self_layer != v.partner_layer;
}
static void wire_keys(void) {
    uint32_t exact[MAXT], soft[MAXT], wire[MAXT];
    bool living[MAXT];
    for (int i = 0; i < g_nt; i++) exact[i] = g_t[i].exact, soft[i] = g_t[i].soft, wire[i] = g_t[i].key, living[i] = living_track(&g_t[i]);
    sshd_enemy_wire_keys(exact, soft, living, wire, g_nt, layers_differ());
    for (int i = 0; i < g_nt; i++)
        if (g_t[i].key != wire[i]) {
            LOGE("[coop-enemy] %s key %08x goes by %08x now (%s)\n", TYPES[g_t[i].type].name, g_t[i].exact, wire[i], wire[i] == g_t[i].exact ? "its own" : "profile, room and spawn: the layers differ");
            g_t[i].key = wire[i];
        }
}
static int type_of(uint16_t profile) {
    for (int i = 0; i < NTYPES; i++) if (TYPES[i].profile == profile) return i;
    return -1;
}
bool coop_enemy_is_type(uint16_t profile) { return type_of(profile) >= 0; }
// (play-test, game thread) the enemy at self dies by a written last blow in its next update, through the sharing's own paths. False when it is not tracked and
// shared right now (no partner in the stage, a type that is not in the table): the caller then writes the health itself.
bool coop_enemy_test_kill(uint64_t self) {
    Track *t = g_mode == 1 && g_in_scope ? by_self(self) : NULL;
    if (!t || t->ambiguous || t->delete_pending || t->kill_ms) return false;
    t->test_kill = true;
    return true;
}

// ---- the wrapped execute
static void en_exec(Cpu *c);
static uint64_t orig_exec(uint64_t self) {
    uint64_t vt = rd64(self);
    for (int i = 0; i < g_ncls; i++) if (g_cls[i].vt_copy == vt) return g_cls[i].exec;
    FATAL("[coop-enemy] execute stub on an unknown vtable %#llx\n", (unsigned long long)vt);
}
// The first slot in which a kept copy is no longer the table it was made from (the execute slot holds our stub), -1 = it still is.
static int copy_bad_slot(uint64_t copy, uint64_t vt) {
    for (int i = -2; i < EN_VT_SLOTS; i++)
        if (rd64(copy + 8ll * i) != (i == VT_EXECUTE ? g_exec_stub : rd64(vt + 8ll * i))) return i < 0 ? EN_VT_SLOTS + i + 2 : i;
    return -1;
}
// Test only: LARECOMP_COOP_STALE_VT=1 keeps the copies of the boot before across a reboot and uses them unchecked, without that check (to show the crash).
static bool stale_test(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_COOP_STALE_VT"); on = e && *e == '1'; }
    return on;
}
static uint64_t make_copy(uint64_t vt) {
    uint64_t cp = (uint64_t)(uintptr_t)hle_alloc(8ull * (EN_VT_SLOTS + 4));
    for (int i = -2; i < EN_VT_SLOTS; i++) *(volatile uint64_t *)(uintptr_t)(cp + 16 + 8ll * i) = rd64(vt + 8ll * i);
    *(volatile uint64_t *)(uintptr_t)(cp + 16 + 8 * VT_EXECUTE) = g_exec_stub;
    return cp + 16;
}
static void wrap(uint64_t obj) {
    uint64_t vt = rd64(obj);
    if (!guest_ptr(vt)) return;
    for (int k = 0; k < g_ncls; k++) if (g_cls[k].vt_copy == vt) return;  // already ours
    int k;
    for (k = 0; k < g_ncls; k++) if (g_cls[k].vt_orig == vt) break;
    if (k == g_ncls) {
        if (g_ncls >= 64) return;
        g_cls[k].vt_orig = vt, g_cls[k].exec = rd64(vt + 8 * VT_EXECUTE), g_cls[k].vt_copy = make_copy(vt);
        g_ncls++;
    } else {
        int bad = copy_bad_slot(g_cls[k].vt_copy, vt);
        if (bad >= 0) {
            LOG("[coop-enemy] vtable copy %d is not the class's table any more: slot %d, original %#llx, copy %#llx (actor %#llx, lifecycle %u)%s\n", k, bad,
                (unsigned long long)(bad < EN_VT_SLOTS ? rd64(vt + 8ll * bad) : 0), (unsigned long long)(bad < EN_VT_SLOTS ? rd64(g_cls[k].vt_copy + 8ll * bad) : 0),
                (unsigned long long)obj, rd8(obj + A_LIFE), stale_test() ? ": used all the same (LARECOMP_COOP_STALE_VT)" : ": made again");
            if (!stale_test()) g_cls[k].vt_copy = make_copy(vt);
        }
    }
    *(volatile uint64_t *)(uintptr_t)obj = g_cls[k].vt_copy;
    g_wrapped++;
    LOG("[coop-enemy] wrapped %#llx: class %d, lifecycle %u, table %#llx -> copy %#llx\n", (unsigned long long)obj, k, rd8(obj + A_LIFE), (unsigned long long)vt, (unsigned long long)g_cls[k].vt_copy);
}

// The copies of Link's position enemies aim at (his feet, his last position, head and middle, the ones dAcPy_c keeps of its own), his model's translation and the global
// centre: all moved by the same amount for one enemy's update, then put back (the set comes from Trofish's mod, measured on this build).
static const int SPOTS[] = {A_POS, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
#define NSPOTS ((int)(sizeof SPOTS / sizeof *SPOTS))
static const int MTX_T[3] = {0x200, 0x210, 0x220};
typedef struct { bool on; uint64_t pl; float spots[NSPOTS][3], mt[3], centre[3]; } Swap;
static void swap_begin(Swap *s, const float to[3]) {
    s->on = false;
    uint64_t pl = rd64(PLAYER);
    if (!guest_ptr(pl) || rd64(pl) != PLAYER_VTABLE) return;
    float d[3];
    for (int k = 0; k < 3; k++) d[k] = to[k] - fp(pl + A_POS)[k];
    if (!isfinite(d[0] + d[1] + d[2])) return;
    s->on = true, s->pl = pl;
    for (int i = 0; i < NSPOTS; i++) {
        float *v = fp(pl + SPOTS[i]);
        memcpy(s->spots[i], v, 12);
        for (int k = 0; k < 3; k++) v[k] += d[k];
    }
    for (int k = 0; k < 3; k++) s->mt[k] = *fp(pl + MTX_T[k]), *fp(pl + MTX_T[k]) += d[k];
    float *ce = fp(PLAYER_CENTRE);
    memcpy(s->centre, ce, 12);
    for (int k = 0; k < 3; k++) ce[k] += d[k];
    g_swaps++;
}
static void swap_end(Swap *s) {
    if (!s->on) return;
    for (int i = 0; i < NSPOTS; i++) memcpy(fp(s->pl + SPOTS[i]), s->spots[i], 12);
    for (int k = 0; k < 3; k++) *fp(s->pl + MTX_T[k]) = s->mt[k];
    memcpy(fp(PLAYER_CENTRE), s->centre, 12);
    s->on = false;
}

static float dist2(const float *a, const float *b) { return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]); }

// ---- loot. The killer's device drops what the game drops. The other device removes its copy of the enemy (or the copy dies by itself: see KILL_*), so its player would get
// nothing: the killer's device reports each item that appeared where the enemy died (DROP) and the other makes its own copy of it, for its own player to pick up. One copy
// each, never one item shared: whoever walks to theirs gets theirs. If the other copy died by itself (its own death effect and drop), the report is dropped: nothing doubles.
#define ITEM_PROFILE_DEFAULT 641
#define DROP_WATCH_MS 3500
#define KILL_PENDING 0
#define KILL_NATURAL 1   // the copy died by itself (the game's own death: effect and drop)
#define KILL_REMOVED 2   // the copy was removed by us (with the death smoke: see DEATH_* below)
#define KILL_WAIT_MS 2500  // (LARECOMP_COOP_ENEMY_DEATH=remove: the old silent removal after this)
static struct { uint32_t key; int state; uint64_t at; } g_kill[16];
static int g_kill_i;
typedef struct { bool on; uint32_t key; float pos[3]; uint64_t until; uint64_t seen[96]; int nseen; uint16_t sent; uint32_t sp1[8], sp2[8]; float spos[8][3]; uint64_t sptr[8]; bool first, spawned; } Watch;
#define NWATCH 6   // loot watches at once: kills a few seconds apart each keep their own
static Watch g_watches[NWATCH];
static bool g_testdrop;  // LARECOMP_COOP_ENEMY_TESTDROP=1: a heart is made where an enemy of mine dies, to have a real drop to report (the game's own drops are random)
static struct { bool used; SshdEnemyDrop d; uint64_t at; } g_drop_q[16];
static unsigned g_item_profile = ITEM_PROFILE_DEFAULT;
static uint64_t g_drops_tx, g_drops_rx, g_drops_spawned, g_natural, g_removed;
static int kill_find(uint32_t key) {
    for (int i = 0; i < 16; i++) if (g_kill[i].key == key) return i;
    return -1;
}
// ---- the death of MY copy of an enemy the partner killed (DEAD). Writing health 0 does not kill an enemy: each class runs its death from its own hit handling.
// What the game does when a Bokoblin's death animation is over (dAcEbc_c execute, main+0x2c7510..): spawn effect 0x2cd (the purple death smoke) at its body with a
// scale, play sound 0x4ba on its sound source, set its defeat flag, deleteRequest, count the kill. dAcEnBase_c has the same as one function, main+0x49c668
// (this, const mVec3_c *pos, const mVec3_c *scale, bool effect_only): with effect_only it makes the smoke (0x2c3 instead in stage F403) and the sound and returns
// (no flag, no delete, no kill count). That is what is called on the copy, then the copy is removed as before (so the partner's drop is mirrored: one per item).
// Before that the copy plays its own death where the class's death state is known: for the Bokoblin StateID_Fail ("damage_big", fall, dark fade), entered the
// way its own code does (state manager at +0x1928: [+0x1948] = id, vtable slot 14 (id), byte +0x1943 = 1). If that state runs to its end the game's own code
// makes the smoke, the drop and the delete (then nothing is mirrored: "died by itself").
#define EN_DEATH_FX (MAIN_BASE + 0x49c668ull)
#define A_CENTRE 0x1c8        // dAcObjBase_c position copy 3: for an enemy the point over its head (logged only)
#define DEATH_REMOVE 0
#define DEATH_FX 1
#define DEATH_STATE 2
#define DEATH_GONE_MS 300     // no snapshot of it from the owner for this long: the owner's copy is gone (its smoke is on the killer's screen now)
// The longest my copy stays after the DEAD, in FRAMES of this game (the death animation is frame stepped: the Bokoblin's took 106 frames, which was
// 5.3 s at the 18 fps of that picture series, so a limit in wall time would cut it on a slow device). A copy in its own death state gets all of it to finish by
// itself; one without goes when the owner's copy is gone, or at its limit (the killer's game is paused in an item text, or its snapshots do not come).
#define DEATH_STATE_CAP_FRAMES 360
#define DEATH_FX_CAP_FRAMES 150
static int g_death_mode = DEATH_STATE;
static bool g_death_cycle, g_death_shots;
static unsigned g_death_n;
static uint64_t g_fx_made, g_states_made, g_runs_frozen;
static Cpu *g_cpu;
volatile int g_shot_burst;             // (nvn/vulkan/device.c: frames left of a picture series)
const char *g_shot_burst_tag = "death";
// class, its death state, its state manager (and for the Bokoblin the object asked "is the state X" and the "state changed" byte its own code sets). Only the
// Bokoblin's is read from its code line by line and run; the others are the same pattern found by a scan of each class's code (the state id put at manager + 0x20,
// then the manager's vtable slot 14): they are tried only with LARECOMP_COOP_ENEMY_DEATH=stateall until a run has shown each.
bool coop_enemy_is_enemy(uint16_t profile) {
    for (int i = 0; i < NTYPES; i++) if (TYPES[i].profile == profile) return true;
    return false;
}

static const struct { uint16_t profile; const char *cls, *state; int sm, sm_cur, changed; bool proven; } DEATH[] = {
    {0x17e, "dAcEbc_c", "Fail", 0x1928, 0x1958, 0x1943, true},
    {0x17f, "dAcEbce_c", "Fail", 0x16a0, 0, 0, false},    {0x17a, "dAcEhoc_c", "Fail", 0x1680, 0, 0, false},      {0x17b, "dAcEoc_c", "Fail", 0x14b0, 0, 0, false},
    {0xc1, "dAcEmr_c", "Dead", 0xdb8, 0, 0, false},        {0x155, "dAcEsm_c", "Dead", 0xd28, 0, 0, false},        {0x190, "dAcEws_c", "Dead", 0x910, 0, 0, false},
    {0x169, "dAcEst_c", "Dead", 0x4a0, 0, 0, false},       {0x175, "dAcEhydra_c", "Dead", 0x4a0, 0, 0, false},     {0x164, "dAcEmaguppo_c", "Dead", 0xcd0, 0, 0, false},
    {0x185, "dAcESkytail_c", "Dead", 0x15d8, 0, 0, false}, {0x162, "dAcEspark_c", "Dead", 0x1300, 0, 0, false},    {0xc0, "dAcESyakomaito_c", "Dead", 0x620, 0, 0, false},
    {0x176, "dAcEgunho_c", "Dead", 0x4a0, 0, 0, false},    {0x178, "dAcEbfish_c", "Dead", 0x4a0, 0, 0, false},     {0x174, "dAcEhidokaris_c", "Dead", 0x440, 0, 0, false},
    // (state read only, for the AI state sync: class names from the game's StateID strings, state machine offsets from Trofish's state tables (state pointer - 0x20); confirmed by the state names the first track of each logs)
    {0x16e, "dAcEhb_c", "Dead", 0x1540, 0, 0, false}, {0x15c, "dAcEor_c", "Dead", 0x5f0, 0, 0, false}, {0x188, "dAcEgue_c", "Dead", 0xf98, 0, 0, false},
};
static bool g_death_all;
// the death smoke's scale, per type: the Bokoblin's from its own code (1.87 in a static at main+0x181e3f8); Deku Baba 1.3 and Guay 1.0 from the constants next to
// their vtables (not seen in a run); others 1.5 (the game's values go from 0.8 to 6)
static float fx_scale(uint16_t profile) {
    switch (profile) {
    case 0x17e: case 0x17f: case 0x184: case 0x17a: case 0x17b: case 0x180: return 1.87f;
    case 0x16e: return 1.3f;
    case 0x188: case 0x16d: case 0x190: return 1.0f;
    case 0xc1: case 0x167: case 0x168: case 0x171: return 3.0f;
    default: return 1.5f;
    }
}
// The state machine of every actor of this game is an sStateMgr_c; the part that holds the state is its sStateMethodUsr_FI_c, one class for all actors, vtable
// main+0x1689080 (set by each constructor, e.g. Scaldera's at main+0x228168). Its slots, read from the 1.0.0 code:
//   5  main+0xf2a070  changeStateMethod(id): if (!id.isNull()) { [this+0x20] = id; this->vt[14](id); byte [this+0x1b] = 1; }
//   14 main+0xf2a188  changeStateLocalMethod(id): vt[4] (finalize the old state), then vt[2] (initialize the new one)
// So slot 5 IS the state change: it is the whole sequence that the game's own code has inlined at every change (the three steps kill_by_state does by hand),
// with the null check. Slot 14 alone is only its middle step. Both are right when called on the method object (DEATH[].sm, "+0x1928" for the Bokoblin);
// called on anything else they are a jump into some other function, hence the vtable check before every call.
#define STATE_METHOD_VT (MAIN_BASE + 0x1689080ull)
static uint64_t find_stateid(const char *cls, const char *name) {
    char want[96];
    int n = snprintf(want, sizeof want, "%s::StateID_%s", cls, name);
    const Module *m = &g_modules[0];
    const char *ro = (const char *)(uintptr_t)(m->base + m->ro_off);
    uint64_t str = 0;
    for (uint64_t i = 0; i + (uint64_t)n + 1 < m->ro_size; i++)
        if (ro[i] == want[0] && !memcmp(ro + i, want, (size_t)n + 1)) { str = m->base + m->ro_off + i; break; }
    if (!str) return 0;
    const uint64_t *data = (const uint64_t *)(uintptr_t)(m->base + m->data_off);
    for (uint64_t i = 1; i < m->data_size / 8; i++)
        if (data[i] == str) return m->base + m->data_off + (i - 1) * 8;
    return 0;
}
// (play-test, game thread) put the actor at self into the state <cls>::StateID_<state> through its own state manager, as kill_by_state does for the classes of the
// DEATH table. The manager is found in the actor: the 8-byte field that points at one of this class's StateID objects is its "current state" (manager + 0x20).
// Used for bosses whose end is not reached by a health of 0 (Scaldera, Scervo): the game's own Dead state then runs.
bool coop_enemy_drive_state(Cpu *c, uint64_t self, const char *cls, const char *state) {
    uint64_t st = find_stateid(cls, state);
    if (!c || !st || !guest_ptr(self)) { LOG("[coop-enemy] drive state %s::%s: %s\n", cls, state, st ? "no actor" : "StateID not found"); return false; }
    char pre[64];
    int pn = snprintf(pre, sizeof pre, "%s::StateID_", cls);
    // The object to call is the actor's sStateMethodUsr_FI_c (found by its vtable, STATE_METHOD_VT); its current StateID is at +0x30. An earlier version took
    // "the first field that points at a StateID, minus 0x20": that field is the state factory's own copy (sFState_c::mpStateID, 8 bytes before the method
    // object), so the call went to the ID checker's vtable (its "slot 14" is the next vtable's getStateID: nothing happened) and the new id was written into
    // the factory's state, whose execute then ran without its initialize. Scaldera "vanishing" was that.
    for (int off = 0x200; off < 0x6000; off += 8) {
        uint64_t sm = self + (uint64_t)off;
        if (rd64(sm) != STATE_METHOD_VT) continue;
        uint64_t cur = rd64(sm + 0x30);
        if (!guest_ptr(cur)) continue;
        uint64_t np = rd64(cur + 8);
        if (np < GUEST_LO || np >= GUEST_HI || strncmp((const char *)(uintptr_t)np, pre, (size_t)pn)) continue;
        uint64_t f_change = rd64(STATE_METHOD_VT + 8 * 5);
        if (!dispatch_lookup(f_change)) continue;
        LOG("[coop-enemy] drive state: %s at %#llx, state method object +%#x, was in %s, goes to %s::StateID_%s\n", cls, (unsigned long long)self, off, (const char *)(uintptr_t)np, cls, state);
        Cpu saved = *c;
        c->x[0] = sm, c->x[1] = st;
        guest_call(c, f_change);
        *c = saved;
        return true;
    }
    LOG("[coop-enemy] drive state %s::%s: no state manager found in the actor\n", cls, state);
    return false;
}
static bool kill_by_state(Track *t) {
    Cpu *c = g_cpu;
    if (!c) return false;
    int k = -1;
    for (int i = 0; i < (int)(sizeof DEATH / sizeof *DEATH); i++) if (DEATH[i].profile == t->profile) k = i;
    if (k < 0) return false;
    if (!DEATH[k].proven && !g_death_all) return false;
    static uint64_t st[24];
    static bool looked[24];
    if (!looked[k]) { looked[k] = true, st[k] = find_stateid(DEATH[k].cls, DEATH[k].state); LOG("[coop-enemy] StateID %s::%s at %#llx\n", DEATH[k].cls, DEATH[k].state, (unsigned long long)st[k]); }
    if (!st[k]) return false;
    uint64_t sm = t->self + (uint64_t)DEATH[k].sm, vt = rd64(sm), cur = DEATH[k].sm_cur ? rd64(t->self + (uint64_t)DEATH[k].sm_cur) : 0;
    if (vt != STATE_METHOD_VT || (DEATH[k].sm_cur && (!guest_ptr(cur) || !guest_ptr(rd64(cur))))) return false;  // (not the state method object: the table's offset is wrong for this class)
    uint64_t f_is = cur ? rd64(rd64(cur) + 8 * 4) : 0, f_change = rd64(vt + 8 * 14);
    if ((cur && !dispatch_lookup(f_is)) || !dispatch_lookup(f_change)) return false;
    Cpu saved = *c;
    bool already = false;
    if (cur) {  // (already dying here: both players killed it, or it fell)
        c->x[0] = cur, c->x[1] = st[k];
        guest_call(c, f_is);
        already = (c->x[0] & 0xff) != 0;
        *c = saved;
    }
    if (!already) {
        *(volatile uint64_t *)(uintptr_t)(sm + 0x20) = st[k];
        c->x[0] = sm, c->x[1] = st[k];
        guest_call(c, f_change);
        if (DEATH[k].changed) wr8(t->self + (uint64_t)DEATH[k].changed, 1);
    }
    *c = saved;
    g_states_made++;
    return true;
}
// the game's death smoke and death sound on this copy (nothing else: no flag, no delete, no drop)
static float g_fx_pos[4], g_fx_scale[4];
static bool death_fx(Cpu *c, Track *t) {
    if (!c || !guest_ptr(t->self) || !dispatch_lookup(EN_DEATH_FX)) return false;
    // where: the body, a little above the actor's position (its feet). Not position copy 3 (+0x1c8): that one was seen 210 units above a Bokoblin (the place of
    // the target arrow over its head), and the smoke was made up there.
    const float *p = fp(t->self + A_POS);
    g_fx_scale[0] = g_fx_scale[1] = g_fx_scale[2] = fx_scale(t->profile);
    memcpy(g_fx_pos, p, 12);
    g_fx_pos[1] += 30.0f * g_fx_scale[0];
    Cpu saved = *c;
    c->x[0] = t->self, c->x[1] = (uint64_t)(uintptr_t)g_fx_pos, c->x[2] = (uint64_t)(uintptr_t)g_fx_scale, c->x[3] = 1;
    guest_call(c, EN_DEATH_FX);
    *c = saved;
    g_fx_made++;
    LOGE("[coop-enemy] %s key %08x: death smoke + sound made here at %.0f %.0f %.0f (actor at %.0f %.0f %.0f; its position copies 2 / 3 are %.0f / %.0f higher), scale %.2f\n", TYPES[t->type].name,
         t->key, g_fx_pos[0], g_fx_pos[1], g_fx_pos[2], p[0], p[1], p[2], fp(t->self + 0x1bc)[1] - p[1], fp(t->self + A_CENTRE)[1] - p[1], g_fx_scale[0]);
    return true;
}
// ---- the owner's AI state (animation / action) on the puppet. The enemy's state machine (offset STSM, current state's StateID pointer at +0x20, StateID's name pointer at +8: "dAcEbc_c::StateID_Fight")
// gives a name that means the same on every device (addresses do not: PC and phone place the game's data differently). Snapshots carry a 16-bit hash of the name. The puppet compares it with its own state
// and counts agreement (LARECOMP_COOP_ENEMY_ANIM=log, the default, only measures); with LARECOMP_COOP_ENEMY_ANIM=drive a puppet whose state differs from the owner's for STATE_LAG_MS is put into the owner's
// state with the state machine's changeState (the old state's end and the new one's start run, so the animation starts as it does on the owner's), but only for the states in STATE_DRIVE (attack
// wind-ups and hurt states, where the two screens differ most; the rest the puppet's own AI follows by itself, pulled to the owner's place).
#define STATE_LAG_MS 200
static int g_anim_mode = 2;  // 0 off, 1 measure, 2 drive (default: drive, for the Bokoblin classes only unless LARECOMP_COOP_ENEMY_ANIM=driveall)
static bool g_anim_all;
static const char *const STATE_DRIVE[] = {"Attack", "AAttack", "BigAttack", "StepAttack", "RockAttack", "FightStart", "Damage", "ADamage", "AirDamage", "Stun", "AttackCarry", "Appear", "Hide", "Blow", "AttackReady", "ChaseAttack", "WaitAttack", NULL};  // (the Bokoblin's, then the Deku Baba's / Octorok's / Guay's / Keese's / Maguppo's: their class lists are in the log, "state names found")
static struct { bool built; int n; char name[40][24]; uint16_t hash[40]; uint64_t obj[40]; } g_states[8];
static int death_index(uint16_t profile) {
    for (int i = 0; i < (int)(sizeof DEATH / sizeof *DEATH); i++) if (DEATH[i].profile == profile) return i;
    return -1;
}
static void build_states(int k) {
    if (g_states[k].built) return;
    g_states[k].built = true;
    const Module *m = &g_modules[0];
    const char *ro = (const char *)(uintptr_t)(m->base + m->ro_off);
    char pre[48];
    int pn = snprintf(pre, sizeof pre, "%s::StateID_", DEATH[k].cls);
    for (uint64_t i = 0; i + (uint64_t)pn + 2 < m->ro_size && g_states[k].n < 40; i++) {
        if (ro[i] != pre[0] || memcmp(ro + i, pre, (size_t)pn)) continue;
        const char *nm = ro + i + pn;
        size_t l = strnlen(nm, 23);
        if (l == 0 || l >= 23 || (i > 0 && ro[i - 1] != 0)) continue;  // (the start of a string, and the name ends there)
        int j = g_states[k].n++;
        memcpy(g_states[k].name[j], nm, l), g_states[k].name[j][l] = 0;
        g_states[k].hash[j] = sshd_enemy_state_hash(g_states[k].name[j]);
        g_states[k].obj[j] = find_stateid(DEATH[k].cls, g_states[k].name[j]);
    }
    LOGE("[coop-enemy] %s: %d state names found for the AI state sync\n", DEATH[k].cls, g_states[k].n);
}
// the hash of the name of the state `self` is in (0: not a type we read, or not readable)
static uint16_t state_hash_of(uint64_t self, uint16_t profile) {
    int k = death_index(profile);
    if (k < 0) return 0;
    uint64_t cur = rd64(self + DEATH[k].sm + 0x20);
    if (!guest_ptr(cur)) return 0;
    uint64_t np = rd64(cur + 8);
    if (!guest_ptr(np) && !(np >= GUEST_LO && np < GUEST_HI)) return 0;
    const char *nm = (const char *)(uintptr_t)np;
    const char *id = strstr(nm, "StateID_");
    if (!id || (size_t)(id - nm) > 24) return 0;
    return sshd_enemy_state_hash(id + 8);
}
static bool state_wanted_drive(const char *name) {
    for (int i = 0; STATE_DRIVE[i]; i++) if (!strcmp(name, STATE_DRIVE[i])) return true;
    return false;
}
static uint64_t g_st_samples, g_st_agree, g_st_driven;
static void send_own(const Track *t) {
    SshdEnemyOwnMsg m = {g_stage_hash, t->key, t->own};
    uint8_t b[SSHD_ENEMY_OWN_SIZE];
    sshd_enemy_own_encode(&m, b);
    coop_sshd_send_event(SSHD_EV_ENEMY_OWN, b, sizeof b);
}
static void send_dead(const Track *t) {
    SshdEnemyDead m = {g_stage_hash, t->key, t->own.epoch};
    uint8_t b[SSHD_ENEMY_DEAD_SIZE];
    sshd_enemy_dead_encode(&m, b);
    if (coop_sshd_send_event(SSHD_EV_ENEMY_DEAD, b, sizeof b)) g_kills_tx++;
    if (guest_ptr(t->self)) {
        Watch *W = &g_watches[0];
        for (int i = 0; i < NWATCH; i++) { if (!g_watches[i].on) { W = &g_watches[i]; break; } if (g_watches[i].until < W->until) W = &g_watches[i]; }  // (a free slot, else the oldest)  // the loot of this death is watched for (what appears near here, in the next seconds, is reported)
        W->on = true, W->key = t->key, W->until = g_ms + DROP_WATCH_MS, W->nseen = 0, W->sent = 0, W->first = true, W->spawned = false;
        memcpy(W->pos, fp(t->self + A_POS), 12);
        LOGE("[coop-enemy] watching for loot where key %08x died (%.0f %.0f %.0f)\n", t->key, W->pos[0], W->pos[1], W->pos[2]);
    }
}

static void en_exec(Cpu *c) {
    uint64_t self = c->x[0];
    uint64_t exec = orig_exec(self);
    Track *t = g_mode == 1 && g_in_scope ? by_self(self) : NULL;
    // (the actor of the event that runs here is its own: placed, aimed or stopped from outside, its intro may never end)
    if (!t || t->ambiguous || t->delete_pending || self == coop_scenes_event_actor()) { c->pc = exec; rt_dispatch(c); return; }
    if (t->kill_ms && !t->death_state && (g_death_mode != DEATH_REMOVE || g_death_cycle)) {
        // killed in the partner's game and no death state of its own to play: it stands still until its smoke (not run: with health 0 its AI would walk and
        // attack on, a dead enemy hitting the player; seen for the 150 frames of the limit). fBase_c::execute's "done" is 1.
        c->x[0] = 1, g_runs_frozen++;
        return;
    }
    uint64_t now = g_ms;
    float *pos = fp(self + A_POS);
    int16_t *rot = (int16_t *)(uintptr_t)(self + A_ROT);
    uint16_t hp0 = rd16(self + A_HP);
    bool mine = t->own.owner == g_my;
    Swap sw;
    sw.on = false;
    bool pinned = false;
    float pin_pos[3];
    int16_t pin_rot[3];
    if (mine) {
        // the owner's AI aims at the nearer of my Link and the partner's replayed Link
        uint64_t pl = rd64(PLAYER);
        bool near_partner = false;
        if (g_partner_ok && guest_ptr(pl) && rd64(pl) == PLAYER_VTABLE) near_partner = dist2(pos, g_partner) < dist2(pos, fp(pl + A_POS));
        t->tgt_self = !near_partner;
        if (near_partner) swap_begin(&sw, g_partner);
        g_runs_owner++;
    } else if (t->nr == 2 && now - t->r_ms[1] < SSHD_ENEMY_STALE_MS) {
        // a puppet: where the owner's is (100 ms late), aimed where the owner's AI aims
        float tt = (float)((int64_t)(now - SSHD_ENEMY_DELAY_MS) - (int64_t)t->r_ms[0]) / (float)(t->r_ms[1] > t->r_ms[0] ? t->r_ms[1] - t->r_ms[0] : 1);
        sshd_enemy_lerp(&t->r[0], &t->r[1], tt, pin_pos, pin_rot);
        {
            float n2 = dist2(pos, pin_pos);
            if (n2 > SOFT_MAX * SOFT_MAX) memcpy(pos, pin_pos, 12), memcpy(rot, pin_rot, 6);
        }
        pinned = true;
        if (t->r[1].hp < hp0 && t->r[1].hp > 0) { wr16(self + A_HP, t->r[1].hp), hp0 = t->r[1].hp; }  // (health only goes down)
        if ((t->r[1].flags & SSHD_ES_TARGET_SELF) && g_partner_ok) swap_begin(&sw, g_partner);  // the owner's AI aims at the owner's Link: here, the replayed partner
        g_runs_puppet++;
    } else {
        g_runs_free++;  // no (fresh) snapshot from the owner: it runs on its own
    }
    // (not one the partner killed: it plays its own death; the owner's last states put a dead Bokoblin back into Attack for 6 s)
    if (g_anim_mode && !mine && !t->kill_ms && t->nr == 2 && t->r[1].state && death_index(t->profile) >= 0) {  // (a puppet of a type whose states are read: where the owner's copy is, and where this one is)
        uint16_t mine_h = state_hash_of(self, t->profile);
        g_st_samples++;
        if (mine_h == t->r[1].state) g_st_agree++, t->st_diff_ms = 0;
        else if (!t->st_diff_ms) t->st_diff_ms = now;
        if (g_anim_mode == 2 && t->st_diff_ms && now - t->st_diff_ms >= STATE_LAG_MS && g_cpu && (g_anim_all || t->profile == 0x17e || t->profile == 0x17f)) {
            int k = death_index(t->profile);
            build_states(k);
            for (int j = 0; j < g_states[k].n; j++)
                if (g_states[k].hash[j] == t->r[1].state && g_states[k].obj[j] && state_wanted_drive(g_states[k].name[j])) {
                    uint64_t sm = self + DEATH[k].sm, vt = rd64(sm);
                    GuestFn change = vt == STATE_METHOD_VT ? dispatch_lookup(rd64(vt + 8 * 5)) : NULL;  // (slot 5 = changeStateMethod: see STATE_METHOD_VT)
                    if (change) {
                        Cpu tmp = *c;
                        tmp.x[0] = sm, tmp.x[1] = g_states[k].obj[j];
                        change(&tmp);
                        g_st_driven++, t->st_diff_ms = 0;
                        static int told;
                        if (told++ < 20) LOGE("[coop-enemy] %s key %08x: put into the owner's state %s\n", TYPES[t->type].name, t->key, g_states[k].name[j]);
                    }
                    break;
                }
        }
    }
    uint16_t st_before = !mine && death_index(t->profile) >= 0 ? state_hash_of(self, t->profile) : 0;
    c->pc = exec;
    rt_dispatch(c);
    swap_end(&sw);
    uint16_t hp1 = rd16(self + A_HP);
    if (g_test[1] && g_first_track_frame && g_frame >= g_first_track_frame + (uint64_t)g_test[1] && !mine && g_my == 0 && hp1 > 1 && !t->test_hit) {  // (play-test: the local Link "hits" this puppet)
        t->test_hit = true, hp1--, wr16(self + A_HP, hp1);
        LOGE("[coop-enemy] TEST: %s key %08x loses 1 health (hp %u) as a hit would\n", TYPES[t->type].name, t->key, hp1);
    }
    if (g_test[2] && g_first_track_frame && g_frame >= g_first_track_frame + (uint64_t)g_test[2] && mine && t->test_hit && hp1 > 0 && !g_test_hit_done) {  // (play-test: the claimed one dies)
        g_test_hit_done = true, hp1 = 0, wr16(self + A_HP, 0);
        LOGE("[coop-enemy] TEST: my %s key %08x drops to health 0\n", TYPES[t->type].name, t->key);
    }
    if (t->test_kill && hp1 > 0) {  // (play-test: the last blow, written; the claim / HIT / DEAD paths after it are the real ones)
        LOGE("[coop-enemy] TEST: %s key %08x (%s) drops to health 0 (was %u) as the last hit would\n", TYPES[t->type].name, t->key, mine ? "mine" : "a puppet", hp1);
        hp1 = 0, wr16(self + A_HP, 0);
    }
    t->test_kill = false;
    // A slingshot seed stuns a Bokoblin without taking health (seen: the stars over its head, health unchanged), so a puppet that went into its Stun state in
    // this update was hit by the local Link as well: claimed like a health drop (a puppet's own AI does not stun itself).
    static uint16_t stun_h;
    if (!stun_h) stun_h = sshd_enemy_state_hash("Stun");
    bool stun_hit = !mine && st_before && st_before != stun_h && state_hash_of(self, t->profile) == stun_h;
    if (stun_hit) LOGE("[coop-enemy] %s key %08x: STUNNED here (health %u unchanged): a projectile hit\n", TYPES[t->type].name, t->key, hp1);
    if ((hp1 < hp0 && hp0 <= SSHD_ENEMY_HP_MAX) || stun_hit) {  // health went down in this update (or it was stunned): somebody hit it
        t->hurt_ms = now;
        if (!mine) {  // the local Link hit a puppet: the hitter claims it, the owner's copy follows from the next snapshot
            SshdEnemyOwn n = sshd_enemy_own_next(&t->own, (uint8_t)g_my, SSHD_OWN_HIT);
            sshd_enemy_own_apply(&t->own, &n);
            t->own_ms = now, t->nr = 0, pinned = false;
            g_claims++;
            send_own(t);
            SshdEnemyHit h = {g_stage_hash, t->key, t->own.epoch, hp1, (uint16_t)(hp0 > hp1 ? hp0 - hp1 : 0), 0, hp1 == 0 ? SSHD_HIT_KILLED : 0};
            uint64_t pl = rd64(PLAYER);
            if (guest_ptr(pl) && rd64(pl) == PLAYER_VTABLE) h.yaw = *(int16_t *)(uintptr_t)(pl + A_ROT + 2);
            uint8_t b[SSHD_ENEMY_HIT_SIZE];
            sshd_enemy_hit_encode(&h, b);
            coop_sshd_send_event(SSHD_EV_ENEMY_HIT, b, sizeof b);
            LOGE("[coop-enemy] HIT on a puppet %s key %08x: hp %u -> %u, claimed (epoch %u)\n", TYPES[t->type].name, t->key, hp0, hp1, t->own.epoch);
        } else {
            LOGE("[coop-enemy] my %s key %08x hurt: hp %u -> %u\n", TYPES[t->type].name, t->key, hp0, hp1);
        }
    }
    if (hp1 == 0 && mine && !t->dead_sent) {
        t->dead_sent = true;
        send_dead(t);
        LOGE("[coop-enemy] my %s key %08x died: DEAD sent\n", TYPES[t->type].name, t->key);
    }
    t->hp = hp1;
    if (pinned) {
        // Not nailed to the owner's place: its own AI moved it a step in that update (so it walks and turns like the owner's copy does, no feet sliding on the spot).
        // Pulled back toward the owner's by a fraction each frame, hard past SOFT_MAX (it ran off, was knocked about, or the owner warped it).
        float d[3], n2 = 0;
        for (int k = 0; k < 3; k++) d[k] = pin_pos[k] - pos[k], n2 += d[k] * d[k];
        float f = n2 > SOFT_MAX * SOFT_MAX ? 1.0f : n2 > SOFT_DEAD * SOFT_DEAD ? SOFT_PULL : 0.0f;
        for (int k = 0; k < 3; k++) pos[k] += d[k] * f;
        if (f == 1.0f) memcpy(rot, pin_rot, 6);
    }
}

// ---- the actor list
static bool alive(uint64_t a) { return guest_ptr(a) && rd8(a + A_LIFE) == 1 && rd8(a + A_DELETE) == 0; }
static int scan(uint64_t *out, int cap) {
    uint64_t pl = rd64(PLAYER);
    if (!guest_ptr(pl) || rd64(pl) != PLAYER_VTABLE) return 0;
    uint64_t n = pl + A_ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!guest_ptr(prev)) break;
        n = prev;
    }
    int count = 0;
    for (int i = 0; i < 8192 && guest_ptr(n) && count < cap; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!guest_ptr(a) || rd8(a + A_LIFE) != 1) continue;
        int ty = type_of(rd16(a + A_PROFILE));
        if (ty < 0 || !g_type_on[ty]) continue;
        out[count++] = a;
    }
    return count;
}

static void reset_all(const char *why) {
    if (g_nt) LOGE("[coop-enemy] %d tracks dropped: %s\n", g_nt, why);
    g_nt = 0;
}

static void discover(uint64_t now) {
    uint64_t list[MAXT];
    int n = scan(list, MAXT);
    // drop what is gone
    for (int i = 0; i < g_nt;) {
        bool still = false;
        for (int k = 0; k < n && !still; k++) still = list[k] == g_t[i].self;
        if (still && alive(g_t[i].self)) { g_t[i].seen_ms = now; i++; continue; }
        Track *t = &g_t[i];
        if (t->own.owner == g_my && !t->dead_sent && !t->ambiguous && (t->hp == 0 || rd16(t->self + A_HP) == 0) && guest_ptr(t->self)) send_dead(t), t->dead_sent = true;
        if (t->kill_ms) {  // a copy killed in the partner's game: did it die by itself, or did we remove it?
            int ki = kill_find(t->key);
            if (ki >= 0 && g_kill[ki].state == KILL_PENDING) {
                g_kill[ki].state = t->delete_pending ? KILL_REMOVED : KILL_NATURAL;
                if (t->delete_pending) g_removed++; else g_natural++;
                LOGE("[coop-enemy] %s key %08x: the copy %s\n", TYPES[t->type].name, t->key, t->delete_pending ? "was removed (no effect, no drop of its own: the partner's drop is made here)" : "died by itself (its own effect and drop)");
            }
        }
        g_t[i] = g_t[--g_nt];
    }
    for (int k = 0; k < n; k++) {
        uint64_t a = list[k];
        if (by_self(a) || g_nt >= MAXT) continue;
        int ty = type_of(rd16(a + A_PROFILE));
        uint16_t hp = rd16(a + A_HP);
        float spawn[3];
        memcpy(spawn, fp(a + A_SPAWN), 12);
        bool spawn_ok = isfinite(spawn[0] + spawn[1] + spawn[2]) && dist2(spawn, fp(a + A_POS)) < 4.0e7f;  // (6000 units: a copy of where it was made; else its place now)
        Track t;
        memset(&t, 0, sizeof t);
        t.self = a, t.type = (int8_t)ty, t.profile = TYPES[ty].profile, t.hp = hp, t.own = sshd_enemy_own_initial(), t.own_ms = now, t.seen_ms = now;
        t.key = sshd_enemy_key(t.profile, (int8_t)rd8(a + A_ROOM), rd16(a + A_OBJID), *(volatile uint32_t *)(uintptr_t)(a + A_PARAMS2), spawn_ok ? spawn : fp(a + A_POS));
        t.exact = t.key, t.soft = spawn_ok ? sshd_enemy_soft_key(t.profile, (int8_t)rd8(a + A_ROOM), spawn) : 0;
        uint64_t vt = rd64(a);
        bool vt_ok = vt == MAIN_BASE + TYPES[ty].vt;
        for (int q = 0; q < g_ncls && !vt_ok; q++) vt_ok = g_cls[q].vt_copy == vt && g_cls[q].vt_orig == MAIN_BASE + TYPES[ty].vt;  // (already wrapped by us: still the class we think)
        if (hp == 0 || hp > SSHD_ENEMY_HP_MAX) t.ambiguous = true;  // (not a health: the field is wrong for this type, leave it alone)
        if (!vt_ok) t.ambiguous = true;                              // (not the class we think it is, or one of ours already)
        if (g_mode == 1 && !t.ambiguous) wrap(a);
        g_t[g_nt++] = t;
        {
            static uint16_t seen_p[16];
            static int nseen_p;
            int dk = death_index(t.profile);
            bool dup = false;
            for (int q = 0; q < nseen_p; q++) dup |= seen_p[q] == t.profile;
            if (dk >= 0 && !dup && nseen_p < 16) {
                seen_p[nseen_p++] = t.profile;
                uint64_t cur = rd64(a + DEATH[dk].sm + 0x20), np = guest_ptr(cur) ? rd64(cur + 8) : 0;
                LOGE("[coop-enemy] %s: AI state read at +%#x: %s (class guess %s)\n", TYPES[ty].name, DEATH[dk].sm + 0x20, np >= GUEST_LO && np < GUEST_HI ? (const char *)(uintptr_t)np : "(unreadable)", DEATH[dk].cls);
            }
        }
        if (!g_first_track_frame) g_first_track_frame = g_frame;
        static int told;
        if (told++ < 40)
            LOGE("[coop-enemy] track %s at %#llx key %08x obj %u room %d params2 %08x hp %u spawn %.0f %.0f %.0f (%s) pos %.0f %.0f %.0f vtable %s%s\n", TYPES[ty].name, (unsigned long long)a, t.key,
                 rd16(a + A_OBJID), (int8_t)rd8(a + A_ROOM), *(volatile uint32_t *)(uintptr_t)(a + A_PARAMS2), hp, spawn[0], spawn[1], spawn[2], spawn_ok ? "copy" : "now", fp(a + A_POS)[0], fp(a + A_POS)[1],
                 fp(a + A_POS)[2], vt_ok ? "ok" : "UNEXPECTED", t.ambiguous ? " (not synced)" : "");
    }
    // two live enemies with one key can't be told apart: neither is synced
    for (int i = 0; i < g_nt; i++)
        for (int j = i + 1; j < g_nt; j++)
            if (g_t[i].exact == g_t[j].exact && !(g_t[i].ambiguous && g_t[j].ambiguous)) {
                LOGE("[coop-enemy] two %s with key %08x: not synced\n", TYPES[g_t[i].type].name, g_t[i].key);
                g_t[i].ambiguous = g_t[j].ambiguous = true;
            }
}

// ---- the partner's messages
static void on_snap(const Rx *r, uint64_t now) {
    SshdEnemySnap s;
    if (!sshd_enemy_snap_decode(r->d, r->len, &s) || s.stage != g_stage_hash) return;
    g_snaps_rx++;
    for (int i = 0; i < s.n; i++) {
        Track *t = by_key(s.e[i].key);
        if (!t || t->own.owner == g_my || s.e[i].epoch != t->own.epoch) continue;  // (not ours to follow: not known here, ours, or from an ownership we have not heard of / have left)
        t->r[0] = t->nr ? t->r[1] : s.e[i], t->r_ms[0] = t->nr ? t->r_ms[1] : r->at;
        t->r[1] = s.e[i], t->r_ms[1] = r->at;
        t->nr = 2;
        (void)now;
    }
}
static void on_event(const Rx *r, uint64_t now) {
    if (r->type == SSHD_EV_ENEMY_OWN) {
        SshdEnemyOwnMsg m;
        if (!sshd_enemy_own_decode(r->d, r->len, &m) || m.stage != g_stage_hash) return;
        Track *t = by_key(m.key);
        if (!t) return;
        if (sshd_enemy_own_apply(&t->own, &m.own)) {
            t->own_ms = now, t->nr = 0;
            LOGE("[coop-enemy] %s key %08x is now %s (epoch %u, reason %u)\n", TYPES[t->type].name, t->key, t->own.owner == g_my ? "mine" : "the partner's", t->own.epoch, t->own.reason);
        }
    } else if (r->type == SSHD_EV_ENEMY_HIT) {
        SshdEnemyHit h;
        if (!sshd_enemy_hit_decode(r->d, r->len, &h) || h.stage != g_stage_hash) return;
        Track *t = by_key(h.key);
        if (!t) return;
        if (rd16(t->self + A_HP) > h.hp_after) wr16(t->self + A_HP, h.hp_after), t->hp = h.hp_after;  // (health only goes down: both players' hits add up)
        t->hurt_ms = now;
    } else if (r->type == SSHD_EV_ENEMY_DROP) {
        SshdEnemyDrop d;
        if (!sshd_enemy_drop_decode(r->d, r->len, &d) || d.stage != g_stage_hash) return;
        g_drops_rx++;
        for (int i = 0; i < 16; i++)
            if (!g_drop_q[i].used) { g_drop_q[i].used = true, g_drop_q[i].d = d, g_drop_q[i].at = now; break; }
    } else if (r->type == SSHD_EV_ENEMY_DEAD) {
        SshdEnemyDead d;
        if (!sshd_enemy_dead_decode(r->d, r->len, &d) || d.stage != g_stage_hash) return;
        Track *t = by_key(d.key);
        if (!t || t->dead_sent) return;
        g_kills_rx++;
        wr16(t->self + A_HP, 0), t->hp = 0, t->kill_ms = now + KILL_WAIT_MS, t->dead_ms = now, t->dead_frame = g_frame;
        int mode = g_death_cycle ? (g_death_n % 2 ? DEATH_FX : DEATH_STATE) : g_death_mode;
        g_death_n++;
        t->death_state = mode == DEATH_STATE && kill_by_state(t);
        if (g_death_shots) g_shot_burst = 420;
        g_kill[g_kill_i].key = t->key, g_kill[g_kill_i].state = KILL_PENDING, g_kill[g_kill_i].at = now, g_kill_i = (g_kill_i + 1) % 16;
        LOGE("[coop-enemy] %s key %08x died in the partner's game (frame %llu): health 0%s; %s\n", TYPES[t->type].name, t->key, (unsigned long long)g_frame,
             t->death_state ? ", put into its own death state" : "", g_death_mode == DEATH_REMOVE && !g_death_cycle ? "removed in 2.5 s" : "death smoke when the owner's copy is gone");
    }
}
static bool unresolved(const Rx *r) {  // an event about an enemy that is not here (yet): kept a few seconds
    if (r->type == 0 || r->len < 6) return false;
    uint32_t key = (uint32_t)(r->d[2] | r->d[3] << 8 | r->d[4] << 16 | (uint32_t)r->d[5] << 24);
    return !by_key(key);
}

// a HIT or DEAD for the enemy whose own scene runs here (same head as every enemy event: the key at +2)
static bool in_my_scene(const Rx *r, uint64_t now) {
    if ((r->type != SSHD_EV_ENEMY_HIT && r->type != SSHD_EV_ENEMY_DEAD) || r->len < 6) return false;
    Track *t = by_key((uint32_t)(r->d[2] | r->d[3] << 8 | r->d[4] << 16 | (uint32_t)r->d[5] << 24));
    return t && sshd_enemy_wait_scene(t->self, coop_scenes_event_actor(), now - r->at);
}
static void send_snaps(uint64_t now) {
    static uint64_t last;
    if (now - last < 66) return;
    last = now;
    uint64_t pl = rd64(PLAYER);
    const float *me = guest_ptr(pl) && rd64(pl) == PLAYER_VTABLE ? fp(pl + A_POS) : NULL;
    if (!me) return;
    SshdEnemySnap s;
    s.stage = g_stage_hash, s.n = 0;
    for (int i = 0; i < g_nt; i++) {
        Track *t = &g_t[i];
        if (t->own.owner != g_my || t->ambiguous || t->delete_pending || !alive(t->self)) continue;
        const float *p = fp(t->self + A_POS);
        if (dist2(p, me) > g_range * g_range && !(g_partner_ok && dist2(p, g_partner) < g_range * g_range)) continue;  // (far from both: nothing to show)
        SshdEnemySnapEntry *e = &s.e[s.n++];
        e->state = state_hash_of(t->self, t->profile);
        e->key = t->key, e->epoch = t->own.epoch, e->flags = (uint8_t)((t->tgt_self ? SSHD_ES_TARGET_SELF : 0) | (now - t->hurt_ms < 1500 ? SSHD_ES_HURT : 0)), e->hp = rd16(t->self + A_HP);
        memcpy(e->pos, p, 12), memcpy(e->rot, (const void *)(uintptr_t)(t->self + A_ROT), 6);
        if (s.n == SSHD_ENEMY_SNAP_MAX) {
            s.seq = g_snap_seq++;
            uint8_t b[COOP_STATE_MAX];
            int len = sshd_enemy_snap_encode(&s, b, sizeof b);
            if (len && coop_sshd_send_aux(b, len)) g_snaps_tx++;
            s.n = 0;
        }
    }
    if (s.n) {
        s.seq = g_snap_seq++;
        uint8_t b[COOP_STATE_MAX];
        int len = sshd_enemy_snap_encode(&s, b, sizeof b);
        if (len && coop_sshd_send_aux(b, len)) g_snaps_tx++;
    }
}

static void init(void) {
    const char *e = getenv("LARECOMP_COOP_ENEMY");
    // default: ON whenever co-op is on (settings: Multiplayer > Share enemies); LARECOMP_COOP_ENEMY=0 forces it off, =log only logs
    if (e && *e) g_mode = !strcmp(e, "0") ? 0 : !strcmp(e, "log") ? 2 : 1;
    else g_mode = coop_sshd_enabled() ? 1 : 0;
    if (g_mode && getenv("LARECOMP_P2_ETARGET") && *getenv("LARECOMP_P2_ETARGET") != '0') {
        LOG("[coop-enemy] LARECOMP_P2_ETARGET is on: it wraps the same executes. Off.\n");
        g_mode = 0;
    }
    if (!g_mode) return;
    const char *tl = getenv("LARECOMP_COOP_ENEMY_TYPES");
    for (int i = 0; i < NTYPES; i++) {
        g_type_on[i] = !tl || !*tl;
        if (tl && *tl) {
            size_t n = strlen(TYPES[i].name);
            for (const char *p = tl; (p = strstr(p, TYPES[i].name)) != NULL; p += n)
                if ((p == tl || p[-1] == ',') && (p[n] == ',' || p[n] == 0)) g_type_on[i] = true;
        }
    }
    if ((e = getenv("LARECOMP_COOP_ENEMY_LOG")) && *e) g_logmax = (unsigned)atoi(e);
    if ((e = getenv("LARECOMP_COOP_ENEMY_RANGE")) && *e) g_range = (float)atof(e);
    if ((e = getenv("LARECOMP_COOP_ENEMY_TEST")) && *e) sscanf(e, "%d,%d,%d", &g_test[0], &g_test[1], &g_test[2]);
    g_testdrop = getenv("LARECOMP_COOP_ENEMY_TESTDROP") && *getenv("LARECOMP_COOP_ENEMY_TESTDROP") == '1';
    if ((e = getenv("LARECOMP_COOP_ENEMY_ANIM")) && *e) g_anim_mode = !strcmp(e, "off") ? 0 : (!strcmp(e, "drive") || !strcmp(e, "driveall")) ? 2 : 1, g_anim_all = !strcmp(e, "driveall");
    if ((e = getenv("LARECOMP_COOP_ENEMY_DEATH")) && *e) {
        g_death_mode = !strcmp(e, "remove") || !strcmp(e, "0") ? DEATH_REMOVE : !strcmp(e, "fx") ? DEATH_FX : DEATH_STATE;
        g_death_cycle = !strcmp(e, "cycle");
        g_death_all = !strcmp(e, "stateall");
    }
    g_death_shots = getenv("LARECOMP_COOP_ENEMY_DEATHSHOTS") && *getenv("LARECOMP_COOP_ENEMY_DEATHSHOTS") == '1';
    if ((e = getenv("LARECOMP_COOP_ENEMY_DROPPROF")) && *e) g_item_profile = (unsigned)atoi(e);
    g_nohand = getenv("LARECOMP_COOP_ENEMY_NOHANDOVER") && *getenv("LARECOMP_COOP_ENEMY_NOHANDOVER") == '1';  // (play-test: only hits move ownership)
    if ((e = getenv("LARECOMP_COOP_ENEMY_GOTO")) && *e) {
        char ty[24] = "";
        int n = sscanf(e, "%d,%d,%23s", &g_goto_frames, &g_goto_dist, ty);
        if (n >= 3 && ty[0]) snprintf(g_goto_type, sizeof g_goto_type, "%s", ty);
    }
    g_exec_stub = hle_register("sshd_coop_enemy_exec", en_exec);
    g_my = coop_sshd_is_host() ? 0 : 1;
    g_shot_burst_tag = g_my ? "death_guest" : "death_host";
    LOG("[coop-enemy] on (%s), I am the %s, %d types\n", g_mode == 1 ? "sync" : "log only", g_my ? "guest" : "host", NTYPES);
}

// Back to the title, or Join: the game boots again in this process. Its memory is wiped and the heap our vtable copies were in starts over (runtime/dispatch.c), so every
// address kept from the boot before is dead. A copy reused from g_cls was a table of zeros, and the first virtual call on an enemy wrapped with it jumped to 0: the
// crash after Join on the phone. The role and the settings are read again too (the next session may host where this one joined).
RT_ON_RESET(coop_enemy_reset) {
    if (!stale_test()) g_ncls = 0, memset(g_cls, 0, sizeof g_cls);
    g_nt = 0, g_mode = -1, g_frame = 0, g_stage_hash = 0, g_in_scope = false, g_partner_ok = false;
    memset(g_stage, 0, sizeof g_stage);
    memset(g_states, 0, sizeof g_states);
    memset(g_kill, 0, sizeof g_kill);
    memset(g_watches, 0, sizeof g_watches);
    memset(g_drop_q, 0, sizeof g_drop_q);
    pthread_mutex_lock(&g_rx_lock);
    g_rx_n = 0;
    pthread_mutex_unlock(&g_rx_lock);
}

// every actor of the list (any profile): used for the loot only, while a death is being watched or a drop is waiting
static int scan_all(uint64_t *out, int cap) {
    uint64_t pl = rd64(PLAYER);
    if (!guest_ptr(pl) || rd64(pl) != PLAYER_VTABLE) return 0;
    uint64_t n = pl + A_ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!guest_ptr(prev)) break;
        n = prev;
    }
    int count = 0;
    for (int i = 0; i < 8192 && guest_ptr(n) && count < cap; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (guest_ptr(a) && rd8(a + A_LIFE) == 1) out[count++] = a;
    }
    return count;
}
// dAcBase_c::s_Create_* and fBase_make (the same ones coop_avatar.c fills for its body actor)
#define FBASE_MAKE (MAIN_BASE + 0xf101b0ull)
#define STAGE_MGR (MAIN_BASE + 0x2bf9d90ull)
#define NOW_LOOP_PROC (MAIN_BASE + 0x1688528ull)
#define S_POS (MAIN_BASE + 0x2bfd8c0ull)
#define S_ROT (MAIN_BASE + 0x2bfd8c8ull)
#define S_SCALE (MAIN_BASE + 0x2bfd8d0ull)
#define S_PARENT (MAIN_BASE + 0x2bfd8d8ull)
#define S_SUBTYPE (MAIN_BASE + 0x2bfd8b8ull)
#define S_ACTORINFO (MAIN_BASE + 0x2bfd8b0ull)
#define S_PARAMS2 (MAIN_BASE + 0x16854b8ull)
#define S_ROOMID (MAIN_BASE + 0x16854c4ull)
#define S_UNKFLAGS (MAIN_BASE + 0x16854bcull)
#define S_VIEWCLIP (MAIN_BASE + 0x16854c0ull)
static float g_sp_pos[4];
static int16_t g_sp_rot[4];
static bool spawn_item(Cpu *c, const SshdEnemyDrop *d) {
    uint64_t pl = rd64(PLAYER), list = rd64(MAIN_BASE + 0x2bfe658ull), stage = rd64(STAGE_MGR);
    if (!guest_ptr(pl) || !list || !rd64(list + 8ull * g_item_profile) || !stage || *(volatile uint32_t *)(uintptr_t)NOW_LOOP_PROC == 5) return false;
    int8_t room = (int8_t)rd8(pl + A_ROOM);
    uint64_t parent = room == -1 ? stage : rd64(stage + 0xf0 + 8ull * (int64_t)room);
    if (!parent || rd8(parent + A_DELETE) || rd8(parent + A_LIFE) == 2) return false;
    memcpy(g_sp_pos, d->pos, 12);
    memset(g_sp_rot, 0, sizeof g_sp_rot);
    *(volatile uint64_t *)(uintptr_t)S_POS = (uint64_t)(uintptr_t)g_sp_pos, *(volatile uint64_t *)(uintptr_t)S_ROT = (uint64_t)(uintptr_t)g_sp_rot;
    *(volatile uint64_t *)(uintptr_t)S_SCALE = 0, *(volatile uint64_t *)(uintptr_t)S_PARENT = 0, *(volatile uint64_t *)(uintptr_t)S_ACTORINFO = 0;
    wr8(S_SUBTYPE, 0);
    *(volatile uint32_t *)(uintptr_t)S_PARAMS2 = d->params2;
    *(volatile uint32_t *)(uintptr_t)S_ROOMID = (uint32_t)(int32_t)room;
    wr16(S_UNKFLAGS, 0xffff);
    wr8(S_VIEWCLIP, 0xff);
    Cpu saved = *c;
    c->x[0] = g_item_profile, c->x[1] = parent + 0x18, c->x[2] = d->params1, c->x[3] = 2;
    guest_call(c, FBASE_MAKE);
    uint64_t act = c->x[0];
    *c = saved;
    LOGE("[coop-enemy] DROP spawned here: item actor %#llx params %08x/%08x at %.0f %.0f %.0f\n", (unsigned long long)act, d->params1, d->params2, d->pos[0], d->pos[1], d->pos[2]);
    return act != 0;
}
static void loot_tick(Cpu *c, uint64_t now) {
    for (int wi = 0; wi < NWATCH; wi++) {
        Watch *W = &g_watches[wi];
        if (!W->on) continue;  // the killer's device: what appeared near a death is reported
        uint64_t all[512];
        int n = scan_all(all, 512);
        if (W->nseen == 0 && now + DROP_WATCH_MS - 200 > W->until) {}  // (first pass: everything now is "before")
        bool first = W->first;
        for (int i = 0; i < n; i++) {
            uint64_t a = all[i];
            bool known = false;
            for (int k = 0; k < W->nseen && !known; k++) known = W->seen[k] == a;
            if (known) continue;
            if (W->nseen < 96) W->seen[W->nseen++] = a;
            if (first) continue;
            const float *p = fp(a + A_POS);
            if (dist2(p, W->pos) > 400.0f * 400.0f) continue;
            uint16_t prof = rd16(a + A_PROFILE);
            uint32_t p1 = *(volatile uint32_t *)(uintptr_t)(a + 0xc), p2 = *(volatile uint32_t *)(uintptr_t)(a + A_PARAMS2);
            // one drop is one actor that flies on: it showed up as a new pointer on later frames in the m5 run (48 lines for one death), so a drop with the same parameters
            // within 150 units of one already reported is the same drop
            bool dup = false;
            // (and the same actor is one drop wherever it went: past the 96 of the list an actor looks new every frame, and a heart the killer picks up flies to over
            // his head, 300 units from where it was reported: it was reported twice, the other player got two for one)
            for (int k = 0; k < W->sent && k < 8 && !dup; k++) dup = W->sptr[k] == a || (W->sp1[k] == p1 && W->sp2[k] == p2 && dist2(p, W->spos[k]) < 150.0f * 150.0f);
            for (int w2 = 0; w2 < NWATCH && !dup; w2++)  // (an item two near kills both see is reported once)
                for (int k = 0; k < g_watches[w2].sent && k < 8 && !dup; k++) dup = &g_watches[w2] != W && g_watches[w2].sptr[k] == a;
            if (dup) continue;
            LOGE("[coop-enemy] after the death of key %08x: new actor %#llx profile %u params %08x/%08x at %.0f %.0f %.0f (%.0f away)\n", W->key, (unsigned long long)a, prof, p1, p2, p[0], p[1], p[2], sqrtf(dist2(p, W->pos)));
            if (prof == g_item_profile && W->sent < 4) {
                W->sp1[W->sent] = p1, W->sp2[W->sent] = p2, W->sptr[W->sent] = a, memcpy(W->spos[W->sent], p, 12);
                SshdEnemyDrop d = {g_stage_hash, W->key, p1, p2, {p[0], p[1], p[2]}};
                uint8_t b[SSHD_ENEMY_DROP_SIZE];
                sshd_enemy_drop_encode(&d, b);
                if (coop_sshd_send_event(SSHD_EV_ENEMY_DROP, b, sizeof b)) g_drops_tx++, W->sent++;
            }
        }
        if (W->first) W->first = false;
        else if (g_testdrop && !W->spawned) {
            W->spawned = true;
            SshdEnemyDrop h = {g_stage_hash, W->key, 0x001bfc06u, 0xffffffffu, {W->pos[0], W->pos[1] + 40.0f, W->pos[2]}};
            LOGE("[coop-enemy] TEST: a heart is made where key %08x died: %s\n", W->key, spawn_item(c, &h) ? "ok" : "failed");
        }
        if (now >= W->until) { W->on = false; LOGE("[coop-enemy] loot watch of key %08x over: %d new actors seen, %u drops reported\n", W->key, W->nseen, (unsigned)W->sent); }
    }
    for (int i = 0; i < 16; i++) {  // the other device: a drop waits for the verdict on its copy of the enemy
        if (!g_drop_q[i].used) continue;
        int ki = kill_find(g_drop_q[i].d.key);
        bool stale = now - g_drop_q[i].at > 6000 && !(ki >= 0 && g_kill[ki].state == KILL_PENDING && now - g_kill[ki].at < 30000);  // (my copy is still playing its death: the verdict comes)
        if (ki >= 0 && g_kill[ki].state == KILL_REMOVED) {
            if (spawn_item(c, &g_drop_q[i].d)) g_drops_spawned++;
            g_drop_q[i].used = false;
        } else if (stale || (ki >= 0 && g_kill[ki].state == KILL_NATURAL)) {
            if (ki >= 0 && g_kill[ki].state == KILL_NATURAL) LOGE("[coop-enemy] DROP of key %08x not made: this copy died by itself and dropped its own\n", g_drop_q[i].d.key);
            g_drop_q[i].used = false;
        }
    }
}

void coop_enemy_tick(Cpu *c) {
    g_cpu = c;
    if (g_mode == 0) return;
    if (g_mode < 0) {
        if (!coop_sshd_ready() || !g_is_skyward_100) return;
        init();
        if (g_mode <= 0) return;
    }
    if (!coop_sshd_enabled() && g_mode == 1) return;
    g_share = g_settings.coop_enemies;  // (the settings row: live)
    uint64_t frame = renderer_present_count();
    if (frame == g_frame) return;
    g_frame = frame;
    uint64_t now = g_ms = now_ms();
    if (getenv("LARECOMP_COOP_ENEMY_HEARTBEAT") && frame % 30 == 0) LOG("[coop-enemy] hb f%llu t%llu\n", (unsigned long long)frame, (unsigned long long)now);
    char stage[8];
    int8_t room, layer;
    if (!coop_sshd_live_stage(stage, &room, &layer)) return;
    if (memcmp(stage, g_stage, 8)) {
        reset_all("stage changed");
        memcpy(g_stage, stage, 8);
        g_stage_hash = sshd_enemy_stage_hash(stage);
    }
    // not shared: boss stages (B...) and the Silent Realms (S...): each player's trial is their own
    bool shared_stage = stage[0] != 'B' && stage[0] != 'S';
    CoopSshdView v;
    bool ok = false;
    float pp[3] = {0, 0, 0};
    if (coop_sshd_view(&v) && v.have_partner && v.same_stage && v.partner_age_s < 1.5f) ok = true, memcpy(pp, v.partner_pos, 12);
    static bool was_ok;
    if (ok && !was_ok) {  // the partner came into this stage: everything starts from the host's again, on both devices
        for (int i = 0; i < g_nt; i++) g_t[i].own = sshd_enemy_own_initial(), g_t[i].own_ms = now, g_t[i].nr = 0;
        LOGE("[coop-enemy] the partner is in %.8s: ownership reset (host owns all)\n", stage);
    }
    was_ok = ok;
    g_partner_ok = ok;
    memcpy(g_partner, pp, 12);
    g_in_scope = g_mode == 1 && shared_stage && ok && g_share;
    if (!shared_stage) return;
    static uint64_t last_scan;
    if (now - last_scan >= 100) { last_scan = now; discover(now); wire_keys(); }
    if (g_mode == 2) {  // log only: where Link is and what is loaded around him, every 5 s
        static uint64_t last_l;
        uint64_t pl2 = rd64(PLAYER);
        if (now - last_l >= 5000 && g_nt && guest_ptr(pl2)) {
            last_l = now;
            const float *lp = fp(pl2 + A_POS);
            char b[900];
            int o = snprintf(b, sizeof b, "[coop-enemy] %.8s link %.0f %.0f %.0f:", stage, lp[0], lp[1], lp[2]);
            for (int i = 0; i < g_nt && i < 14 && o < 780; i++)
                o += snprintf(b + o, sizeof b - (size_t)o, " %s#%u hp%u d%.0f", TYPES[g_t[i].type].name, rd16(g_t[i].self + A_OBJID), rd16(g_t[i].self + A_HP), sqrtf(dist2(lp, fp(g_t[i].self + A_POS))));
            LOGE("%s\n", b);
        }
    }
    if (g_mode != 1) return;
    // messages
    Rx q[RXQ];
    int nq;
    pthread_mutex_lock(&g_rx_lock);
    nq = g_rx_n, g_rx_n = 0;
    memcpy(q, g_rx, sizeof g_rx[0] * (size_t)nq);
    pthread_mutex_unlock(&g_rx_lock);
    for (int i = 0; i < nq; i++) {
        if (q[i].type == 0) { on_snap(&q[i], now); continue; }
        // (not spawned here yet, or in the middle of its own scene here: try again next frame)
        if (in_my_scene(&q[i], now) || (q[i].type != SSHD_EV_ENEMY_DROP && unresolved(&q[i]) && now - q[i].at < 5000)) {
            pthread_mutex_lock(&g_rx_lock);
            if (g_rx_n < RXQ) memmove(&g_rx[1], &g_rx[0], sizeof g_rx[0] * (size_t)g_rx_n), g_rx[0] = q[i], g_rx_n++;
            pthread_mutex_unlock(&g_rx_lock);
            continue;
        }
        on_event(&q[i], now);
    }
    loot_tick(c, now);
    if (!ok) return;
    uint64_t pl = rd64(PLAYER);
    const float *me = guest_ptr(pl) && rd64(pl) == PLAYER_VTABLE ? fp(pl + A_POS) : NULL;
    for (int i = 0; i < g_nt; i++) {
        Track *t = &g_t[i];
        if (t->ambiguous || !alive(t->self)) continue;
        if (t->kill_ms && !t->delete_pending) {  // a kill from the partner's game that this copy has not played out (yet)
            // the owner's dying copy is still in its snapshots until the killer's game removes it (its smoke): mine goes then, or when the time is up
            bool fx = g_death_mode != DEATH_REMOVE || g_death_cycle;
            uint64_t last = t->nr == 2 && t->r_ms[1] > t->dead_ms ? t->r_ms[1] : t->dead_ms;  // (none since the DEAD: it was gone at once, as a Keese is)
            bool gone = fx && !t->death_state && now - last >= DEATH_GONE_MS;
            bool up = fx ? g_frame - t->dead_frame >= (uint64_t)(t->death_state ? DEATH_STATE_CAP_FRAMES : DEATH_FX_CAP_FRAMES) : now >= t->kill_ms;
            if (up || gone) {
                bool made = fx && death_fx(c, t);
                wr8(t->self + A_DELETE, 1), t->delete_pending = true;
                if (g_death_shots && g_shot_burst > 150) g_shot_burst = 150;
                LOGE("[coop-enemy] %s key %08x: my copy removed %llu ms / %llu frames after the partner's kill (frame %llu, %s, %s)\n", TYPES[t->type].name, t->key, (unsigned long long)(now - t->dead_ms),
                     (unsigned long long)(g_frame - t->dead_frame), (unsigned long long)g_frame, gone ? "the owner's copy is gone" : "time up", made ? "with the death smoke" : "no effect");
            }
            continue;
        }
        if (t->own.owner == g_my && me && !g_nohand) {  // the owner gives it to the partner when the partner is clearly nearer
            const float *p = fp(t->self + A_POS);
            bool busy = now - t->hurt_ms < 1500 || rd16(t->self + A_HP) == 0;
            if (sshd_enemy_should_handover(dist2(p, me), dist2(p, g_partner), (uint32_t)(now - t->own_ms), busy)) {
                SshdEnemyOwn n = sshd_enemy_own_next(&t->own, (uint8_t)(1 - g_my), SSHD_OWN_NEAR);
                sshd_enemy_own_apply(&t->own, &n);
                t->own_ms = now, t->nr = 0;
                g_handovers++;
                send_own(t);
                LOGE("[coop-enemy] %s key %08x handed to the partner (nearer), epoch %u\n", TYPES[t->type].name, t->key, t->own.epoch);
            }
        }
    }
    if (g_test[0] && g_first_track_frame && g_frame >= g_first_track_frame + (uint64_t)g_test[0] && g_my == 0) {  // (play-test: the host gives everything to the guest, once)
        static bool done;
        if (!done) {
            done = true;
            for (int i = 0; i < g_nt; i++) {
                Track *t = &g_t[i];
                if (t->ambiguous || t->own.owner != g_my) continue;
                SshdEnemyOwn n = sshd_enemy_own_next(&t->own, 1, SSHD_OWN_NEAR);
                sshd_enemy_own_apply(&t->own, &n);
                t->own_ms = now, t->nr = 0, g_handovers++;
                send_own(t);
            }
            LOGE("[coop-enemy] TEST: every enemy handed to the guest\n");
        }
    }
    {  // (play-test info: which items the B wheel holds [bow beetle bombs net sling claw whip gust], once)
        static bool told;
        if (!told && g_first_track_frame && g_frame >= g_first_track_frame + 30 && g_cpu && getenv("LARECOMP_COOP_ENEMY_WHEELLOG")) {
            told = true;
            char b[120];
            int o = 0;
            for (int i = 0; i < 8; i++) { Cpu tmp = *g_cpu; tmp.x[0] = (uint64_t)i; guest_call(&tmp, MAIN_BASE + 0xbbe640ull); o += snprintf(b + o, sizeof b - (size_t)o, "%u ", (unsigned)(tmp.x[0] & 0xff)); }
            LOGE("[coop-enemy] wheel levels [bow beetle bombs net sling claw whip gust] = %s\n", b);
        }
    }
    if (g_goto_frames && g_goto_n < 60 && g_first_track_frame && g_frame >= g_first_track_frame + (uint64_t)g_goto_frames && g_frame >= g_goto_next && me) {
        int m_i = 0;
        for (int i = 0; i < g_nt; i++) {
            Track *t = &g_t[i];
            if (t->ambiguous || !alive(t->self) || (strcmp(g_goto_type, "any") && strcmp(TYPES[t->type].name, g_goto_type))) continue;
            if (m_i++ != g_goto_n / 4) continue;  // (four tries on each enemy of the type, then the next one)
            const float *ep = fp(t->self + A_POS);
            float dx = ep[0] - me[0], dz = ep[2] - me[2], l = sqrtf(dx * dx + dz * dz);
            if (l < 1.0f) continue;
            if (g_goto_done && rd16(t->self + A_HP) != g_goto_hp0) { g_goto_n = 99; break; }  // (hit: stays where it is)
            float to[3] = {ep[0] - dx / l * (float)g_goto_dist, ep[1] + 20.0f, ep[2] - dz / l * (float)g_goto_dist};
            // (the position alone is rewritten from his last position the next frame: every copy moves with it, as the aiming override does)
            float d3[3];
            for (int k = 0; k < 3; k++) d3[k] = to[k] - me[k];
            for (int q = 0; q < NSPOTS; q++) {
                float *v = fp(pl + SPOTS[q]);
                for (int k = 0; k < 3; k++) v[k] += d3[k];
            }
            for (int k = 0; k < 3; k++) *fp(pl + MTX_T[k]) += d3[k], fp(PLAYER_CENTRE)[k] += d3[k];
            *(int16_t *)(uintptr_t)(pl + A_ROT + 2) = (int16_t)(int)(atan2f(dx, dz) * (32768.0f / 3.14159265f));
            if (!g_goto_done || g_goto_n % 4 == 0) g_goto_hp0 = rd16(t->self + A_HP);
            g_goto_done = true, g_goto_n++, g_goto_next = g_frame + 120;

            LOGE("[coop-enemy] TEST: my Link goes %d units from the %s key %08x (enemy at %.0f %.0f %.0f, hp %u, mine: %d)\n", g_goto_dist, g_goto_type, t->key, ep[0], ep[1], ep[2], rd16(t->self + A_HP), t->own.owner == g_my);
            break;
        }
    }
    send_snaps(now);
    static uint64_t last_hp;
    if (now - last_hp >= 5000 && g_nt) {  // (the health field: what each tracked enemy reads, and where Link is)
        last_hp = now;
        char b[400];
        int o = snprintf(b, sizeof b, "[coop-enemy] link at %.0f %.0f %.0f; hp:", me ? me[0] : 0, me ? me[1] : 0, me ? me[2] : 0);
        for (int i = 0; i < g_nt && i < 8; i++) o += snprintf(b + o, sizeof b - (size_t)o, " %s#%u=%u/%s", TYPES[g_t[i].type].name, rd16(g_t[i].self + A_OBJID), rd16(g_t[i].self + A_HP), g_t[i].own.owner == g_my ? "me" : "them");
        LOGE("%s\n", b);
    }
    static uint64_t last_stat;
    if (now - last_stat >= 10000 && g_nt) {
        last_stat = now;
        LOG("[coop-enemy] %d tracked, wrapped %llu, runs owner/puppet/free %llu/%llu/%llu, swaps %llu, snaps tx %llu rx %llu, handovers %llu, claims %llu, kills tx %llu rx %llu, drops tx %llu rx %llu made %llu, copies natural/removed %llu/%llu, death states %llu smokes %llu frozen runs %llu, state agree %llu/%llu driven %llu\n", g_nt,
            (unsigned long long)g_wrapped, (unsigned long long)g_runs_owner, (unsigned long long)g_runs_puppet, (unsigned long long)g_runs_free, (unsigned long long)g_swaps,
            (unsigned long long)g_snaps_tx, (unsigned long long)g_snaps_rx, (unsigned long long)g_handovers, (unsigned long long)g_claims, (unsigned long long)g_kills_tx,
            (unsigned long long)g_kills_rx, (unsigned long long)g_drops_tx, (unsigned long long)g_drops_rx, (unsigned long long)g_drops_spawned, (unsigned long long)g_natural, (unsigned long long)g_removed, (unsigned long long)g_states_made, (unsigned long long)g_fx_made, (unsigned long long)g_runs_frozen, (unsigned long long)g_st_agree, (unsigned long long)g_st_samples, (unsigned long long)g_st_driven);
    }
}
