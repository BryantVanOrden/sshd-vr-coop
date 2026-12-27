// Skyward Sword HD co-op: the flag rules in the running game (the logic is sshd/coop/sshd_flags.c; the rules are in sshd/docs/coop-story-design.md).
//
// Runs on the GAME thread once per frame, from rt_coop_avatar_tick (the patch SKY_AVATAR_SITE already in the generated code, so no regeneration):
//   - watches the working copies of the game's flag managers (they are static arrays, addresses below) and turns every change into a local_change
//     for the router, which sends the shared ones (story, scene, dungeon, enemy) to the partner and keeps the per-player ones (item, chest, skip) here;
//   - applies what the partner sent: story flags through the game's own StoryflagManager::setFlagOrCounterToValue (a guest call, so the commit /
//     dirty logic runs), scene / dungeon / enemy flags into the working arrays;
//   - mirror grants (a quest reward the partner earned): the game's item-give function when LARECOMP_COOP_GIVEITEM is set, else the item flag;
//   - the shared wallet: the live save's rupee count, by deltas.
// Off unless co-op is on (or the test modes below): single player never gets here.
//
// Environment: LARECOMP_COOP_FLAGS = 0 (off even with co-op) | log (router on without a partner: events are only logged) | 1 (default with co-op)
//   LARECOMP_COOP_FLAGS_LOOP=1   events the router sends are fed back to it as if the partner had sent them (flags apply, grants / wallet are logged only)
//   LARECOMP_COOP_FLAGS_TEST=<story id>[:<value>]   once Link is in play, inject "the partner set story flag <id>" and log the flag before / after
//   LARECOMP_COOP_FLAGS_SELF="story:387,item:53,tbox:3,scene:12,rupees:+20,..."   (play-test) do these to MY OWN game, one every 150 frames once Link is in play, through the
//                                      game's own managers (story / item: setFlagOrCounterToValue; tbox / scene: the working bit; rupees: the item counter), so the
//                                      watcher sees them like play and the router sends / keeps them by its rules
//   LARECOMP_COOP_FLAGS_SELF_AFTER=<frame> / _SELF_DELAY=<frames>: start the SELF list only after that presented frame / that many frames later
//   LARECOMP_COOP_FLAGS_TEST_GRANT=<item>[:<count>]  /  LARECOMP_COOP_FLAGS_TEST_WALLET=<delta>   inject "the partner earned this" once Link is in play (single instance)
//   LARECOMP_COOP_REWARDS="<story flag>:<item>[:<count>];..."   quest-reward rules (story flag set => the partner gets the item)
//   LARECOMP_COOP_PICKUPS="<stage>:<scene flag>,..."            scene flags that are single pickups (per player)
//   LARECOMP_COOP_GIVEITEM=<hex main offset>                    (optional override) a guest function (w0 item, w1 count): replaces the built-in give below
//   LARECOMP_COOP_DATA=<dir>                                    the rule tables (default: sshd/coop/data of SSHD_REPO / the current folder): reward_rules.txt,
//                                                               mirror_items.txt, personal_story.txt, scene_pickups.txt
//   LARECOMP_COOP_LEARN=0                                       do not learn scene pickups (a scene flag set in the same frame as an item / rupee change)
//   LARECOMP_COOP_FLAGS_LOG=<n>  at most n change lines (default 600)
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "../hle.h"
#include "sshd_flags.h"
#include "sshd_grant_fx.h"
#include "sshd_keys.h"
#include "sshd_share.h"
#include "sshd_doors.h"
#include "coop_sshd.h"
#include "coop_flags.h"
#include "coop_world.h"
#include "../../sshd/stream/sshd_save.h"
#include "../../sshd/coop/sshd_world_net.h"
#include "../settings.h"

extern uint64_t renderer_present_count(void);

// ---- guest addresses (main+offset, Switch 1.0.0; found from setupFlagManagers at main+0xe32e00, see sshd/docs/coop-story-design.md)
// The managers' sInstance statics (8-byte pointers in .bss):
#define M_SCENE (MAIN_BASE + 0x182def8ull)
#define M_TBOX (MAIN_BASE + 0x182e110ull)
#define M_DUNGEON (MAIN_BASE + 0x182e120ull)
#define M_SKIP (MAIN_BASE + 0x182e138ull)
#define M_ENEMY (MAIN_BASE + 0x182e160ull)
#define M_ITEM (MAIN_BASE + 0x182e168ull)
#define M_STORY (MAIN_BASE + 0x182e1f0ull)
// The working copies (the managers' static u16 arrays; commit copies them into the save, copyFromSave fills them):
#define W_SCENE (MAIN_BASE + 0x182df00ull)    // sSceneFlags[8]   (128 bits, ids 0..127)
#define W_TEMP (MAIN_BASE + 0x182df10ull)     // sTempFlags[4]    (64 bits, ids 128..191)
#define W_TBOX (MAIN_BASE + 0x182e118ull)     // sTBoxFlags[2]    (the 32 chests of the scene in play)
#define W_DUNGEON (MAIN_BASE + 0x182e128ull)  // 8 words
#define W_SKIP (MAIN_BASE + 0x182e140ull)     // 16 words (cutscenes seen)
#define W_ENEMY (MAIN_BASE + 0x182e2f8ull)    // 0x1000 words
// Story / item manager layout (Switch, 64-bit): +8 u16 flag count (words), +0x10 FlagSpace*, +0x18 FlagIndex*, +0x28 embedded FlagSpace {vptr, u16 *flags (+0x30), u16 count (+0x38)}.
// FlagIndex: +0 u16 definition count, +8 FlagDefinition * {u8 word index (0xff = none), u8 shift << 4 | (bits - 1)}.
// Vtable slots of both (decomp order, no RTTI): +0x38 setFlag, +0x40 unsetFlag, +0x48 setFlagOrCounterToValue, +0x58 getUncommittedValue.
#define VT_SET 0x38
#define VT_SETVAL 0x48
// (coop_share.inc, further down: what one player buys or gains reaches the other)
static bool g_share_items = true, g_peer_have, g_quiet_money;
static void share_heart_seen(unsigned id);
static uint64_t g_ev_since;   // the frame (with Link) since which an event has kept grants waiting, 0 = none
#define SAVE_RUPEES (MAIN_BASE + 0x5AEB7B2ull)  // u16, the live save's wallet
// The game's give-item path (dAcItem_c::giveItem, inlined at ~50 places in the 1.0.0 code, confirmed, see coop-story-design.md "give-item"):
#define A_LINKPTR (MAIN_BASE + 0x2bf9d90ull)     // *(u64 *): the Link actor (what the inlined giveItem tests and uses as the parent / position)
#define A_FBASE_MAKE (MAIN_BASE + 0xf101b0ull)   // fBase_c create: (profile, parent, params, group)
#define A_ITEM_RESOLVE (MAIN_BASE + 0x4e6050ull) // item id -> the item actually given (drop-table groups pick a random member, others return the id)
#define S_GIVE_A (MAIN_BASE + 0x158c4e8ull)      // u32 statics the inline code saves / restores around the make: defaults -1 and 0 (arrow / key piece / fairy sites)
#define S_GIVE_B (MAIN_BASE + 0x18225fcull)
#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)

#define MAXIDS 2048
#define SCENE_BITS 192
#define ENEMY_WORDS 0x1000

static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint16_t rd16(uint64_t a) { return *(volatile uint16_t *)(uintptr_t)a; }
static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static void wr16(uint64_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)a = v; }
static void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static void wr64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }
static void wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }

typedef struct { uint16_t story[MAXIDS], item[MAXIDS]; uint16_t scene[(SCENE_BITS + 15) / 16], tbox[2], dungeon[8], skip[16], enemy[ENEMY_WORDS]; } Snap;

static SshdFlagSync g_sync;
static Snap g_snap;
static bool g_init, g_on, g_loop, g_log_only, g_have_snap;
static char g_stage[8];
static uint64_t g_last_frame = ~0ull, g_frames_in_play, g_player;
static int g_giveitem_set;
static uint64_t g_giveitem;
static unsigned g_logmax = 600, g_logged;
static Cpu *g_cpu;  // the tick's Cpu (valid only inside coop_flags_tick)
static uint64_t g_test_id = ~0ull, g_test_val = 1;
static bool g_test_done;
#define MAX_SELF 16
static struct { char kind[8]; int id; int done; } g_self[MAX_SELF];
static int g_n_self, g_self_i;
static int g_test_grants[8], g_n_test_grants, g_test_grant_i, g_test_wallet_set, g_test_wallet;
static uint64_t g_test_frame0;
static uint64_t g_self_frame0;
static uint64_t g_partner_wallet_frame = ~0ull;  // the frame the partner's rupees were last applied (that item-flag change is not a pick-up)
static int g_learn = 1;
static char g_item_name[256][32];  // display names of the mirrored key items (mirror_items.txt comments)
static int g_noarc = 1;  // the archive pre-load only runs with LARECOMP_COOP_GIVE=actor (it never found its entry in play, see coop-story-design.md)
static int g_actor_mode;  // LARECOMP_COOP_GIVE=actor: key items through the item actor (old path) instead of the direct flag + commit
static bool g_was_up;
static bool g_title;      // the baseline was taken on the title screen (its own Link, an empty file): what changes there is a file being loaded, not play
static bool g_recreated;  // Link was re-created at least once (a file was loaded / a game started): the title screen's own Link does not count

// ---- partner events: the co-op thread pushes, the game thread drains
static SshdFlagInbox g_rx;   // (the co-op thread fills it also while the tick does not run - a load, the title, a game over)
static pthread_mutex_t g_rx_lock = PTHREAD_MUTEX_INITIALIZER;
void coop_flags_rx(uint16_t type, const uint8_t *data, int len) {
    if (len < 0 || len > SSHD_INBOX_DATA || type < SSHD_EV_FLAGS || type > SSHD_EV_BUYACK) return;  // (RESYNC is inside the range: cut off here, no resync request is ever answered)
    pthread_mutex_lock(&g_rx_lock);
    if (!sshd_flags_inbox_put(&g_rx, type, data, len)) LOG("[coopflags] inbox full: the partner's event %u is LOST (%u so far)\n", type, g_rx.lost);
    pthread_mutex_unlock(&g_rx_lock);
}

#define CLOG(...) do { if (g_logged < g_logmax) { g_logged++; LOG(__VA_ARGS__); } } while (0)

static uint64_t gcall4(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    Cpu saved = *g_cpu;
    g_cpu->x[0] = a0, g_cpu->x[1] = a1, g_cpu->x[2] = a2, g_cpu->x[3] = a3;
    guest_call(g_cpu, fn);
    uint64_t r = g_cpu->x[0];
    *g_cpu = saved;
    return r;
}
static uint64_t gcall(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2) { return gcall4(fn, a0, a1, a2, 0); }

// ---- story / item flag values straight from memory (FlagIndex decode)
static bool packed_ok(uint64_t mgr, uint64_t *data, uint64_t *defs, unsigned *ndefs, unsigned *nwords) {
    if (!mgr) return false;
    uint64_t fi = rd64(mgr + 0x18), fl = rd64(mgr + 0x30);
    if (!fi || !fl) return false;
    uint64_t d = rd64(fi + 8);
    if (!d) return false;
    *data = fl, *defs = d, *ndefs = rd16(fi), *nwords = rd16(mgr + 8);
    return *ndefs > 0 && *ndefs <= MAXIDS && *nwords > 0 && *nwords <= 0x200;
}
static bool packed_value(uint64_t data, uint64_t defs, unsigned nwords, unsigned id, uint16_t *v) {
    unsigned idx = rd8(defs + 2 * id), sm = rd8(defs + 2 * id + 1);
    if (idx == 0xff || idx >= nwords) return false;
    *v = (uint16_t)(((2u << (sm & 15)) - 1) & (rd16(data + 2 * idx) >> (sm >> 4)));
    return true;
}
static uint16_t story_value(unsigned id) {  // the working (uncommitted) value of a story flag, 0xffff = not readable
    uint64_t data, defs; unsigned nd, nw; uint16_t v;
    if (!packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw) || id >= nd || !packed_value(data, defs, nw, id, &v)) return 0xffff;
    return v;
}

uint16_t coop_flags_story_value(unsigned id) { return story_value(id); }

static uint16_t item_value(unsigned id) {
    uint64_t data, defs; unsigned nd, nw; uint16_t v;
    if (!packed_ok(rd64(M_ITEM), &data, &defs, &nd, &nw) || id >= nd || !packed_value(data, defs, nw, id, &v)) return 0xffff;
    return v;
}

// ---- router hooks
static bool h_send(void *u, uint16_t type, const void *d, int len) {
    (void)u;
    const uint8_t *b = d;
    if (type == SSHD_EV_FLAGS) CLOG("[coopflags] -> partner: FLAGS %s n=%d first #%u=%u\n", sshd_flag_set_name(b[1]), b[2], b[12] | (b[13] << 8), b[14] | (b[15] << 8));
    else if (type == SSHD_EV_GRANT) CLOG("[coopflags] -> partner: GRANT item %u x%u (quest flag %u) serial %u\n", b[8] | (b[9] << 8), b[10] | (b[11] << 8), b[12] | (b[13] << 8), b[4] | (b[5] << 8));
    else if (type == SSHD_EV_STEP) { if (g_title || (!g_loop && !g_log_only && !coop_sshd_partner_up())) return false; LOG("[coopflags] -> partner: my story step is %d (next: %s)\n", b[1] - 1, sshd_story_step_name(b[1] - 1)); }   // (said again when the partner is there; never from the title screen)
    else if (type == SSHD_EV_OWNED) LOG("[coopflags] -> partner: the %d key items I own (it gives itself the ones it lacks, unless I am ahead of it)\n", b[1]);
    else if (type == SSHD_EV_HOLD || type == SSHD_EV_MARKS || type == SSHD_EV_BUY || type == SSHD_EV_BUYACK) ;   // (coop_share.inc says what matters)
    else if (type == SSHD_EV_KEYS) CLOG("[coopflags] -> partner: KEYS n=%d\n", b[1]);
    else if (type == SSHD_EV_RESYNC) CLOG("[coopflags] -> partner: RESYNC request (reason %u)\n", b[1]);
    else if (type == SSHD_EV_ADV) LOG("[coopflags] -> partner: my adventure (mark %s, step %d%s)\n", (b[4] | b[5] | b[6] | b[7] | b[8] | b[9] | b[10] | b[11]) ? "known" : "none yet", b[2] - 1, b[1] & 2 ? ", confirmed as ours" : "");
    else if (type == SSHD_EV_PURSE) LOG("[coopflags] -> partner: my rupees, for levelling: %u\n", b[4] | (b[5] << 8) | ((unsigned)b[6] << 16) | ((unsigned)b[7] << 24));
    else CLOG("[coopflags] -> partner: WALLET delta %d total %u\n", (int32_t)(b[8] | (b[9] << 8) | (b[10] << 16) | ((unsigned)b[11] << 24)), b[12] | (b[13] << 8));
    if (g_loop) { coop_flags_rx(type, d, len); return true; }
    if (g_log_only) return true;
    if (!coop_sshd_partner_up()) { CLOG("[coopflags]   (no partner connected: not sent; the story flags are sent in full when one connects)\n"); return false; }
    return coop_sshd_send_event(type, d, len);
}
static uint64_t h_now_ms(void *u) { (void)u; struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull; }
static void h_log(void *u, const char *line) { (void)u; LOG("%s\n", line); }
static uint16_t story_value(unsigned id);
static int h_my_story(void *u, uint16_t id) { (void)u; uint16_t v = story_value(id); return v == 0xffff ? -1 : v; }
static uint16_t item_value(unsigned id);
static int h_my_item(void *u, uint16_t id) { (void)u; uint16_t v = item_value(id); return v == 0xffff ? -1 : v; }
// Quest rewards handled in this save (earned here, granted by the partner, or repaired): one story flag id per line in <save folder>/coop_rewards_given.txt, so a
// reward is never repaired twice (a shield that burned, a letter that was handed on).
extern const char *g_save_dir;   // runtime/services/fs.c
static void rewards_file(char *out, size_t cap) { const char *e = getenv("LARECOMP_SAVE_DIR"); snprintf(out, cap, "%s/coop_rewards_given.txt", e && *e ? e : g_save_dir); }
static bool h_backup(void *u);
static void h_reward_note(void *u, uint16_t story_flag) {
    (void)u;
    char p[700];
    rewards_file(p, sizeof p);
    FILE *f = fopen(p, "a");
    if (f) { fprintf(f, "%u\n", story_flag); fclose(f); }
    LOG("[coopflags] the reward of story #%u is handled in this save now (%s)\n", story_flag, f ? "noted" : "COULD NOT WRITE the note");
}
static void rewards_load(void) {
    char p[700];
    rewards_file(p, sizeof p);
    FILE *f = fopen(p, "r");
    unsigned v, n = 0;
    if (f) { while (fscanf(f, "%u", &v) == 1) sshd_flags_reward_mark(&g_sync, (uint16_t)v), n++; fclose(f); }
    LOG("[coopflags] rewards handled in this save: %u (%s)\n", n, p);
}
static void or_bits(uint64_t base, unsigned id, unsigned value) {
    uint64_t a = base + 2ull * (id / 16);
    uint16_t m = (uint16_t)(1u << (id % 16));
    wr16(a, value ? (uint16_t)(rd16(a) | m) : (uint16_t)(rd16(a) & ~m));
}
static bool enemy_tag_flag(uint16_t id, const char *what, uint16_t value);
// Does a door or bars actor that is loaded now read this scene flag (of the current scene)? For the flags of a partner who is further in the story
// (sshd_flags_ahead_release): a door the partner opened must not stay shut in front of me. The flag fields, read from the 1.0.0 code of each class
// (sshd/docs/coop-objects.md, "Doors"); 0xff and ids past 191 = none.
static bool in_event(void);
// the list of every actor (Link's node is a member): next +0, prev +8, owner +16
static uint64_t actor_list_head(uint64_t pl) {
    uint64_t n = pl + 0x40;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (prev < GUEST_LO || prev >= GUEST_HI || prev % 8) break;
        n = prev;
    }
    return n;
}
// A locked door (205, params1 bit 6) makes its chains as an actor of their own when the room loads and never looks at the flag again: the partner's unlock left
// them on my screen, with the key already spent. The door counts as locked while it holds that actor (+0x760). Its own unlock ends by calling
// fBase_c::deleteRequest on it (the reference is cleared when the actor goes); the same call here leaves the door as a load with the flag set would. Only for a
// flag the PARTNER set (my own unlock is the game's business), only outside a scene (my own opening animation is one), kept until then.
#define DELETE_REQUEST (MAIN_BASE + 0xf0f9ccull)
static uint16_t g_unlock[16];
static int g_n_unlock;
static void door_unlock_later(uint16_t id) {
    static int live = -1;   // (off by default: sshd_flags_door_live in sshd/coop/sshd_flags.h says why)
    if (live < 0) live = sshd_flags_door_live(getenv("LARECOMP_COOP_DOOR_LIVE"));
    if (!live) return;
    for (int i = 0; i < g_n_unlock; i++) if (g_unlock[i] == id) return;
    if (g_n_unlock < 16) g_unlock[g_n_unlock++] = id;
}
static void door_unlock_tick(uint64_t frame) {
    uint64_t pl = rd64(PLAYER);
    if (!g_n_unlock || !pl || frame % 8 || in_event() || g_frames_in_play < 30) return;
    uint64_t n = actor_list_head(pl);
    for (int i = 0; i < 8192 && n >= GUEST_LO && n < GUEST_HI && !(n % 8); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (a < GUEST_LO || a >= GUEST_HI || a % 8 || rd8(a + 0x12) != 1) continue;
        for (int k = 0; k < g_n_unlock; k++) if (sshd_door156_open((uint8_t *)(uintptr_t)a, g_unlock[k])) LOG("[coopflags] the partner opened the Ancient Cistern boss door here (scene #%u): it stands open\n", g_unlock[k]);
        if (rd16(a + 0x10) != 205 || !(rd8(a + 0xc) & 0x40)) continue;
        uint64_t lock = rd64(a + 0x760);
        if (lock < GUEST_LO || lock >= GUEST_HI || lock % 8 || rd8(lock + 0x13)) continue;
        for (int k = 0; k < g_n_unlock; k++) if (rd8(a + 0x7ba) == g_unlock[k]) {
            gcall4(DELETE_REQUEST, lock, 0, 0, 0);
            LOG("[coopflags] the partner unlocked a door here (scene #%u): its chains are removed (profile %u)\n", g_unlock[k], rd16(lock + 0x10));
            break;
        }
    }
    g_n_unlock = 0;  // (a door that loads from now on is made without chains)
}
// Small keys (sshd/coop/sshd_keys.h): nobody may ever be locked out. The count's bits are not shared; both games keep a ledger of keys picked up and spent and
// each works out its own count: exactly "key sources known - doors open here" in the blocks the table lists (every place with small keys), else only raised.
// LARECOMP_COOP_KEYS=0: the old bit-by-bit sharing.
static SshdKeys g_keys;
static SshdKeyWatch g_key_watch;
static uint64_t g_keys_mark;            // the adventure the ledger in memory belongs to (0 = not known yet)
static bool g_keys_send, g_keys_store;
static void keys_path(char *out, size_t cap, const char *tail) { const char *e = getenv("LARECOMP_SAVE_DIR"); snprintf(out, cap, "%s/coop_keys.txt%s", e && *e ? e : g_save_dir, tail); }
static uint32_t keys_nonce(void *u) {
    (void)u;
    static uint32_t n;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return ((uint32_t)t.tv_nsec ^ (uint32_t)t.tv_sec * 2654435761u ^ (uint32_t)g_sync.adv_nonce) + ++n * 0x9e3779b9u;
}
// The ledger of this adventure from the file, then the file again with what is in memory added. Other adventures' lines are kept.
static void keys_file(uint64_t mark, bool load) {
    uint32_t backed = g_keys.backed;
    char path[600], tmp[600];
    keys_path(path, sizeof path, ""), keys_path(tmp, sizeof tmp, ".tmp");
    FILE *in = fopen(path, "rb");
    if (!in && rename(tmp, path) == 0) in = fopen(path, "rb");   // (cut between the two steps below, on Windows: the new file is whole)
    FILE *out = fopen(tmp, "wb");
    unsigned long long m;
    unsigned block, kind, id;
    if (in) {
        while (fscanf(in, "%llx %u %u %u", &m, &block, &kind, &id) == 4) {
            if (m == mark) sshd_keys_line(&g_keys, block, kind, id);
            else if (out) fprintf(out, "%llx %u %u %u\n", m, block, kind, id);
        }
        fclose(in);
    }
    if (!load) g_keys.backed = backed;   // (reading back what I wrote myself says nothing new)
    if (!out) { LOG("[coopkeys] the key ledger could not be written to %s\n", tmp); return; }
    for (int i = 0; i < g_keys.n; i++) fprintf(out, "%llx %u %u %u\n", (unsigned long long)mark, g_keys.e[i].block, g_keys.e[i].kind, g_keys.e[i].id);
    for (unsigned b = 0; b < 32; b++) if (g_keys.seen >> b & 1) fprintf(out, "%llx %u %u 0\n", (unsigned long long)mark, b, SSHD_KEY_LINE_SEEN);
    for (unsigned b = 0; b < 32; b++) if (g_keys.unsure >> b & 1) fprintf(out, "%llx %u %u 0\n", (unsigned long long)mark, b, SSHD_KEY_LINE_UNSURE);
    if (fclose(out)) return;
    if (rename(tmp, path) != 0) remove(path), rename(tmp, path);   // (Android / Linux replace in one step; Windows does not)
}
static void keys_receive(const uint8_t *d, int len) {
    if (g_sync.adv == SSHD_ADV_OTHER) return;
    int n = sshd_keys_receive(&g_keys, d, len);
    if (n > 0) g_keys_store = true, LOG("[coopkeys] the partner's ledger: %d new (%d in all)\n", n, g_keys.n);
}
// (test) LARECOMP_COOP_KEYTEST=<file>: the file holds "<unix ms> pick" or "<unix ms> use <flag>". At that time this game's key
// counter goes up by one (a pick-up), or the scene flag is set and the counter goes down by one (a door unlocked), as the game does
// in one call. A script writes the same time to both devices, so the two happen inside the network delay.
static void keys_test(uint64_t frame, uint16_t words[8], uint16_t scene[8], uint8_t word, uint8_t sb, uint64_t mgr) {
    const char *path = getenv("LARECOMP_COOP_KEYTEST");
    FILE *f = path && frame % 3 == 0 ? fopen(path, "r") : NULL;
    if (!f) return;
    long long at = 0;
    char what[8] = "";
    unsigned flag = 0;
    int n = fscanf(f, "%lld %7s %u", &at, what, &flag);
    fclose(f);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long long now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    bool use = !strcmp(what, "use");
    if (n < 2 || now < at || (use ? n < 3 || flag >= 128 : strcmp(what, "pick") != 0)) return;
    remove(path);
    int count = sshd_keys_read(words, word, sb);
    if (use ? count < 1 : count > 14) return;
    if (use) scene[flag / 16] |= (uint16_t)(1u << flag % 16), wr16(W_SCENE + 2 * (flag / 16), scene[flag / 16]);
    sshd_keys_write(words, word, sb, use ? count - 1 : count + 1);
    wr16(W_DUNGEON + 2 * word, words[word]);
    wr8(mgr, 1);
    LOG("[coopkeys] f%llu test: %s at %lld ms (%lld late), count %d -> %d\n", (unsigned long long)frame, what, now, now - at, count, use ? count - 1 : count + 1);
}
static void keys_tick(uint64_t frame) {
    const char *e = getenv("LARECOMP_COOP_KEYS");
    if (e && !strcmp(e, "0")) return;
    // the counter's place, from the game's own table: the dungeon manager's FlagIndex (+8) holds the definitions (+8), 2 bytes each {word, shift << 4 | bits - 1}
    uint64_t mgr = rd64(M_DUNGEON), index = mgr ? rd64(mgr + 8) : 0, defs = index ? rd64(index + 8) : 0;
    if (!defs) return;
    uint8_t word = rd8(defs + 2 * SSHD_KEY_COUNTER), sb = rd8(defs + 2 * SSHD_KEY_COUNTER + 1);
    static int told;
    if (word >= 8 || (sb & 15) != 3 || (sb >> 4) > 12) {
        if (!told++) LOG("[coopkeys] the key counter is not where expected (word %u, byte %#x): keys are shared bit by bit as before\n", word, sb);
        return;
    }
    if (!told++) LOG("[coopkeys] the key counter is dungeon word %u, bits %u..%u\n", word, sb >> 4, (sb >> 4) + 3);
    g_sync.dun_private[word] = (uint16_t)(0xfu << (sb >> 4));
    if (g_sync.adv_mark != g_keys_mark) {
        if (g_keys_mark) memset(&g_keys, 0, sizeof g_keys);   // (another adventure's file was loaded)
        g_keys_mark = g_sync.adv_mark;
        // the file is read BEFORE the count is looked at: what it says decides whether my count is explained already
        if (g_keys_mark) keys_file(g_keys_mark, true), g_keys_send = true;
    }
    // (a ledger file is there but the adventure is not known yet: wait for it, half a minute at most)
    bool wait_mark = false;
    if (!g_keys_mark && g_frames_in_play < 1800) {
        char path[600];
        keys_path(path, sizeof path, "");
        FILE *lf = fopen(path, "rb");
        if (lf) fclose(lf), wait_mark = true;
    }
    // (a dungeon whose count is worked out from flags: only in its own stages, where those flags are its own)
    const SshdKeyDungeon *dg = sshd_keys_dungeon(rd16(mgr + 2));
    char live[8];
    int8_t live_room = 0, live_layer = -1;
    if (!coop_sshd_live_stage(live, &live_room, &live_layer)) live_layer = -1;
    if (g_title || g_frames_in_play < 30 || wait_mark || (dg && !sshd_keys_stage_fits(dg, g_stage, live_layer))) g_key_watch.armed = false;
    else {
        uint16_t words[8], scene[8], block = rd16(mgr + 2);
        for (int i = 0; i < 8; i++) words[i] = rd16(W_DUNGEON + 2 * i), scene[i] = rd16(W_SCENE + 2 * i);
        if (g_key_watch.armed) keys_test(frame, words, scene, word, sb, mgr);
        int count = sshd_keys_read(words, word, sb), had = g_keys.n;
        uint32_t tbox = rd16(W_TBOX) | (uint32_t)rd16(W_TBOX + 2) << 16;
        int now = sshd_keys_look(&g_keys, &g_key_watch, block, count, scene, tbox, in_event(), keys_nonce, NULL);
        if (g_keys.n != had) {
            g_keys_send = g_keys_store = true;
            LOG("[coopkeys] f%llu my keys in block %u: count %d (ledger %d)\n", (unsigned long long)frame, block, count, g_keys.n);
        }
        if (now != count) {
            g_keys_store = true;
            sshd_keys_write(words, word, sb, now);
            wr16(W_DUNGEON + 2 * word, words[word]);
            g_snap.dungeon[word] = words[word];
            wr8(mgr, 1);   // DungeonflagManager::mShouldCommit
            LOG("[coopkeys] f%llu block %u: %s, my count %d -> %d\n", (unsigned long long)frame, block, now > count ? "a key of the partner's" : "a key used up between us", count, now);
        }
    }
    // count and ledger of this block, at every change and every 10 s: two games' logs compare
    static int said_count = -1, said_n = -1, said_block = -1;
    int count_now = sshd_keys_read((uint16_t[8]){rd16(W_DUNGEON), rd16(W_DUNGEON + 2), rd16(W_DUNGEON + 4), rd16(W_DUNGEON + 6), rd16(W_DUNGEON + 8), rd16(W_DUNGEON + 10),
                                                 rd16(W_DUNGEON + 12), rd16(W_DUNGEON + 14)}, word, sb);
    if (g_key_watch.armed && (count_now != said_count || g_keys.n != said_n || g_key_watch.block != said_block || frame % 600 == 0) && (g_keys.n || count_now)) {
        int held = 0, picked = 0, spent = 0;
        for (int i = 0; i < g_keys.n; i++) {
            const SshdKeyEv *k = &g_keys.e[i];
            if (k->block != g_key_watch.block) continue;
            if (k->kind == SSHD_KEY_PICKED) picked++;
            else if (k->kind == SSHD_KEY_SPENT) spent++;
            else if ((int)(k->id & 15) > held) held = (int)(k->id & 15);
        }
        LOG("[coopkeys] f%llu state: block %u count %d, ledger held %d picked %d spent %d\n", (unsigned long long)frame, g_key_watch.block, count_now, held, picked, spent);
        said_count = count_now, said_n = g_keys.n, said_block = g_key_watch.block;
    }
    if (g_keys_store && g_keys_mark) keys_file(g_keys_mark, false), g_keys_store = false, g_keys_send = true;
    if (frame % 600 == 0) g_keys_send = true;   // (again every 10 s: whatever was lost or came before a load)
    if (g_keys_send && g_keys.n && !g_log_only && !g_loop && coop_sshd_partner_up()) {
        uint8_t b[4 + 8 * SSHD_KEYS_PER_EVENT];
        for (int from = 0, len; (len = sshd_keys_encode(&g_keys, from, b)) > 0; from += SSHD_KEYS_PER_EVENT) h_send(NULL, SSHD_EV_KEYS, b, len);
        g_keys_send = false;
    }
}
static bool door_reads_actor(uint64_t a, unsigned id) { return sshd_door_reads((const uint8_t *)(uintptr_t)a, id); }
static int h_door_reads(void *u, uint16_t id) {
    (void)u;
    uint64_t pl = rd64(PLAYER);
    static long from = -2;  // (test) LARECOMP_COOP_DOOR_AT=<frames in play>: the door rule only from then on: one run shows the door shut without it, open with it
    if (from == -2) { const char *e = getenv("LARECOMP_COOP_DOOR_AT"); from = e && *e ? atol(e) : -1; }
    if (id >= SCENE_BITS || !pl || (from > 0 && (long)g_frames_in_play < from)) return SSHD_DOOR_NONE;
    uint64_t n = actor_list_head(pl);
    int kind = SSHD_DOOR_NONE;  // (a door that leads on wins over bars reading the same flag)
    for (int i = 0; i < 8192 && n >= GUEST_LO && n < GUEST_HI && !(n % 8); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (a >= GUEST_LO && a < GUEST_HI && !(a % 8) && rd8(a + 0x12) == 1 && door_reads_actor(a, id)) {
            unsigned prof = rd16(a + 0x10);
            if (prof != 202 && prof != 205) return SSHD_DOOR_STORY;
            kind = SSHD_DOOR_OPENS;
        }
    }
    return kind;
}
static int g_dt_applied;
static void dt_applied(uint16_t id) {
    const char *e = getenv("LARECOMP_COOP_DOORTEST"), *c = e ? strchr(e, ',') : NULL;
    if (c && atoi(c + 1) == id) g_dt_applied = 1;
}
// A fight room's bars (sshd_door_bars_shut_out): the room behind the bars that flag `id` would close on someone outside, -1 = none. LARECOMP_COOP_BARS=0: off.
static int bars_shut_out(unsigned id) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_COOP_BARS") && !strcmp(getenv("LARECOMP_COOP_BARS"), "0");
    uint64_t pl = rd64(PLAYER);
    if (off || !pl) return -1;
    uint64_t shutter[64], fight = 0, loaded = 0, n = actor_list_head(pl);
    int ns = 0;
    for (int i = 0; i < 8192 && n >= GUEST_LO && n < GUEST_HI && !(n % 8); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (a < GUEST_LO || a >= GUEST_HI || a % 8 || rd8(a + 0x12) != 1) continue;
        unsigned prof = rd16(a + 0x10), room = rd8(a + 0x17c);
        if (prof == 202) { if (ns < 64) shutter[ns++] = a; continue; }   // (a shutter is the stage's own: no sign that a room is loaded)
        if (room < 63) loaded |= 1ull << room, fight |= (uint64_t)(prof == 630) << room;   // (630: ALLDIE_TAG)
    }
    int mine = (int8_t)rd8(pl + 0x17c);
    for (int i = 0; i < ns; i++) {
        int r = sshd_door_bars_shut_out((const uint8_t *)(uintptr_t)shutter[i], id, mine, fight, loaded);
        if (r >= 0) return r;
    }
    return -1;
}
static void h_apply(void *u, int set, const char st[8], uint16_t id, uint16_t value) {
    (void)u;
    switch (set) {
    case SSHD_FS_STORY: {
        uint64_t m = rd64(M_STORY);
        uint16_t before = story_value(id);
        if (m && before != 0xffff) {
            uint64_t vt = rd64(m);
            gcall(rd64(vt + VT_SETVAL), m, id, value);
            if (id < sizeof g_snap.story / sizeof g_snap.story[0]) sshd_flags_applied_story(&g_sync, id, value, story_value(id), &g_snap.story[id]);
            CLOG("[coopflags] applied story #%u = %u (was %u, now %u) by StoryflagManager::setFlagOrCounterToValue\n", id, value, before, story_value(id));
        } else CLOG("[coopflags] story #%u = %u: flag not readable, not applied\n", id, value);
        break;
    }
    case SSHD_FS_SCENE:
        if (!strncmp(st, g_stage, 8) && enemy_tag_flag(id, "the partner's", value)) break;  // (an "all enemies dead" flag of the partner's room: mine is decided by my own enemies)
        if (!value) {
            int r = bars_shut_out(id);
            if (r >= 0) {   // (my own entry clears it: nothing to remember)
                sshd_flags_not_applied(&g_sync, set, st, id, value);
                LOG("[coopflags] the partner's bars of room %d (scene #%u) stay open for me: I am not in that room\n", r, id);
                break;
            }
        }
        if (id < 128) or_bits(W_SCENE, id, value); else if (id < SCENE_BITS) or_bits(W_TEMP, id - 128, value);
        if (rd64(M_SCENE)) wr8(rd64(M_SCENE) + 0x4c, 1);  // SceneflagManager::mShouldCommit
        CLOG("[coopflags] applied scene %.8s #%u = %u\n", st, id, value);
        if (value) door_unlock_later(id);
        if (value && id < 128) g_key_watch.scene[id / 16] |= (uint16_t)(1u << (id % 16));   // (the partner's flag is not one my own unlock set)
        if (value) dt_applied(id);
        break;
    case SSHD_FS_DUNGEON:
        if (id < 128) or_bits(W_DUNGEON, id, value);
        if (rd64(M_DUNGEON)) wr8(rd64(M_DUNGEON), 1);  // needs-commit (unverified)
        CLOG("[coopflags] applied dungeon %.8s #%u = %u\n", st, id, value);
        break;
    case SSHD_FS_ENEMY:
        or_bits(W_ENEMY, id, value);
        if (rd64(M_ENEMY)) wr8(rd64(M_ENEMY) + 8, 1);  // needs-commit (unverified)
        CLOG("[coopflags] applied enemy #%u = %u\n", id, value);
        break;
    default: break;
    }
}
// The game's own give: dAcItem_c::giveItem(item, 0, -1), which the compiler inlined everywhere (arrow pick-up, fairy, key pieces, the bug-catching rewards...).
// Its body, read from the 1.0.0 code at the three sites whose item ids are known from the decomp (ITEM_SINGLE_ARROW 7 at main+0x27188, ITEM_FAIRY 0x48 at
// main+0x7b3ba8, ITEM_KEY_PIECE 0x1c at main+0x8e9394; the standalone spawnItem at main+0x4e7a70 has the same tail):
//   id = resolve(item)                      main+0x4e6050 (drop-group ids -> a member, all others unchanged)
//   the spawn statics are put to their defaults (a dozen words at main+0x2bfd8b0.., +0x16854b8..)
//   link = *(main+0x2bf9d90); if link && !link[0x13] && link[0x12] != 2:
//       fBase_make(0x281 /* profile ITEM, decomp f_profile_name.h */, link + 0x18, 0x5bfc00 | (id & 0x1ff), 2)   [bits 20..23 of the params = the item actor's subtype:
//       5 (all inlined give sites) = WaitForcedGetDemo: the get-item cutscene; 4 = Get: collected at once, no cutscene (decomp d_a_item.cpp create(), the switch on getSubtypeFromParam).
//       The mirror grant uses 4 (quiet, the partner is not pulled into a cutscene) and falls back to 5]
// The new item actor sits on Link and is collected at once (get-item sound / counter / item flag), like any pick-up. Returns true when the make was issued.
static bool give_item_real(uint16_t item, int subtype) {
    uint64_t link = rd64(A_LINKPTR);
    if (!link || rd8(link + 0x13) || rd8(link + 0x12) == 2) return false;
    uint32_t id = (uint32_t)gcall(A_ITEM_RESOLVE, item, 0, 0) & 0xffff;
    wr32(S_GIVE_A, 0xffffffffu), wr32(S_GIVE_B, 0);
    wr64(MAIN_BASE + 0x2bfd8c0ull, 0), wr64(MAIN_BASE + 0x2bfd8c8ull, 0), wr64(MAIN_BASE + 0x2bfd8d0ull, 0), wr64(MAIN_BASE + 0x2bfd8d8ull, 0);
    wr32(MAIN_BASE + 0x16854c4ull, 0xffffffffu), wr32(MAIN_BASE + 0x16854b8ull, 0xffffffffu);
    wr8(MAIN_BASE + 0x2bfd8b8ull, 0), wr16(MAIN_BASE + 0x16854bcull, 0xffff), wr8(MAIN_BASE + 0x16854c0ull, 0xff), wr64(MAIN_BASE + 0x2bfd8b0ull, 0);
    uint64_t actor = gcall4(A_FBASE_MAKE, 0x281, link + 0x18, (0x0b0000u | ((unsigned)subtype << 20)) | 0xfc00u | (id & 0x1ff), 2);
    wr32(S_GIVE_A, 0xffffffffu), wr32(S_GIVE_B, 0);
    CLOG("[coopflags] give-item: item %u (resolved %u, subtype %d) -> fBase_make(0x281) = %#llx\n", item, id, subtype, (unsigned long long)actor);
    return actor != 0;
}
// (coop_realm.c, game thread, inside its tick) make an item actor like a placed one: profile ITEM (0x281) with the given params1, at the position pos_ptr points
// to (guest memory, three floats), in that room, as a child of Link. The statics are the game's "temporary create parameters" that every actor's constructor
// reads (the same ones give_item_real puts to their defaults): position pointer main+0x2bfd8c0, room main+0x16854c4. Returns the new actor (not yet created:
// its create runs on the next frames) or 0.
uint64_t coop_flags_make_item_at(Cpu *c, uint32_t params1, uint64_t pos_ptr, int room) {
    Cpu *was = g_cpu;
    g_cpu = c;
    uint64_t link = rd64(A_LINKPTR), actor = 0;
    if (c && link && !rd8(link + 0x13) && rd8(link + 0x12) != 2) {
        wr32(S_GIVE_A, 0xffffffffu), wr32(S_GIVE_B, 0);
        wr64(MAIN_BASE + 0x2bfd8c0ull, pos_ptr), wr64(MAIN_BASE + 0x2bfd8c8ull, 0), wr64(MAIN_BASE + 0x2bfd8d0ull, 0), wr64(MAIN_BASE + 0x2bfd8d8ull, 0);
        wr32(MAIN_BASE + 0x16854c4ull, (uint32_t)room), wr32(MAIN_BASE + 0x16854b8ull, 0xffffffffu);
        wr8(MAIN_BASE + 0x2bfd8b8ull, 0), wr16(MAIN_BASE + 0x16854bcull, 0xffff), wr8(MAIN_BASE + 0x16854c0ull, 0xff), wr64(MAIN_BASE + 0x2bfd8b0ull, 0);
        actor = gcall4(A_FBASE_MAKE, 0x281, link + 0x18, params1, 2);
        wr64(MAIN_BASE + 0x2bfd8c0ull, 0), wr32(MAIN_BASE + 0x16854c4ull, 0xffffffffu);
        wr32(S_GIVE_A, 0xffffffffu), wr32(S_GIVE_B, 0);
    }
    g_cpu = was;
    return actor;
}
// ---- the item's model archive (OarcManager). The item actor of a key item needs its "GetXxx" archive resident; a chest loads it first
// (dAcTbox_c::initializeState_LoadArchive / executeState_LoadArchive / DeleteArchive, decomp d_a_obj_tbox.cpp). Found in the 1.0.0 code at the tbox's states (main+0xb06ec4 delete,
// main+0xb0715c load, main+0xb07224 wait), all from reading those instructions:
//   sItemToArchiveName[]  main+0x163e478  (u64 name pointers indexed by the item model index = the item id; 0 = the model is always resident)
//   OarcManager *         [main+0x192fd50]; +8 entry array (0x58 each: name chars at +0, u16 reference count at +0x20), +0x10 u16 entry count, +0x18 a context pointer
//   load                  main+0xde7440(mgr+8, name, folder, heap)  folder = "Object" when memcmp(name, [main+0x192e038], strlen) == 0 else "Object/NX"; heap = [main+0x1830560]
//   ready                 main+0xde71ec(entry, mgr->+0x18) == 0     (D_ARC_RESULT_OK)
//   release               refcount--, at 0: [main+0x4cbd3b0] = 3 (store-release), main+0xde6e44(entry, mgr->+0x18)
#define A_ARC_NAMES (MAIN_BASE + 0x163e478ull)
#define A_ARC_MGR (MAIN_BASE + 0x192fd50ull)
#define A_ARC_LOAD (MAIN_BASE + 0xde7440ull)
#define A_ARC_READY (MAIN_BASE + 0xde71ecull)
#define A_ARC_FREE (MAIN_BASE + 0xde6e44ull)
#define A_ARC_FREEFLAG (MAIN_BASE + 0x4cbd3b0ull)
#define A_ARC_HEAP (MAIN_BASE + 0x1830560ull)
#define A_ARC_DEFAULT (MAIN_BASE + 0x192e038ull)
#define A_STR_OBJECT (MAIN_BASE + 0x133c26eull)
#define A_STR_OBJECT_NX (MAIN_BASE + 0x131c0eeull)
#define ARC_MAX_ITEM 200
static uint64_t arc_name(unsigned item) { return item < ARC_MAX_ITEM ? rd64(A_ARC_NAMES + 8ull * item) : 0; }
static uint64_t arc_find(uint64_t name) {  // the manager's entry with this name (and a non-zero count), or 0
    uint64_t m = rd64(A_ARC_MGR);
    if (!m || !name) return 0;
    uint64_t e = rd64(m + 8);
    unsigned n = rd16(m + 0x10), len = (unsigned)strlen((const char *)(uintptr_t)name);
    for (unsigned i = 0; e && i < n; i++, e += 0x58)
        if (rd16(e + 0x20) && !strncmp((const char *)(uintptr_t)e, (const char *)(uintptr_t)name, len + 1)) return e;
    return 0;
}
static void arc_request(uint64_t name) {
    uint64_t m = rd64(A_ARC_MGR);
    if (!m || !name) return;
    const char *def = (const char *)(uintptr_t)A_ARC_DEFAULT;
    bool same = !memcmp((const void *)(uintptr_t)name, def, strlen(def));
    gcall4(A_ARC_LOAD, m + 8, name, same ? A_STR_OBJECT : A_STR_OBJECT_NX, rd64(A_ARC_HEAP));
}
static bool arc_ready(uint64_t name) {
    uint64_t m = rd64(A_ARC_MGR), e = arc_find(name);
    return m && e && (uint32_t)gcall(A_ARC_READY, e, rd64(m + 0x18), 0) == 0;
}
static void arc_release(uint64_t name) {
    uint64_t m = rd64(A_ARC_MGR), e = arc_find(name);
    if (!m || !e) return;
    uint16_t c = (uint16_t)(rd16(e + 0x20) - 1);
    wr16(e + 0x20, c);
    if (!c) { wr32(A_ARC_FREEFLAG, 3); gcall(A_ARC_FREE, e, rd64(m + 0x18), 0); }
}
// A mirror grant is queued and given when Link can take it: the item actor despawns after ~300 frames and sits unclaimed while Link is in a cutscene or a load, so
// a key item (its item flag is the proof) is given again every 240 frames until the flag is set (2 quiet tries, 1 with the get-demo; then the item flag is set directly: the game cannot make that item's actor, see coop-story-design.md); other items are given once.
typedef struct { uint16_t item, count; int tries; uint64_t next_frame; bool flag_item; uint64_t arc; int arc_state; uint64_t arc_t0; } PendGrant;  // arc_state: 0 not asked, 1 loading, 2 resident
#define PENDG 24
static PendGrant g_pg[PENDG];
static int g_n_pg;
// commitAllFlagManagers (decomp flag_managers.cpp): each manager with its dirty byte (+0x20) set runs its vtable +0x30 and clears it. Found at main+0xb81440 (story main+0x182e1f0,
// item +0x182e168, dungeon +0x182e120 ... in the decomp's order). Everything that READS a flag for the HUD / item wheel (dAcItem_c::checkFlag main+0x4ddcc0 ->
// ItemStoryManagerBase::getCounterOrFlag) sees only the committed copy, so a flag set with setFlagOrCounterToValue is invisible to the wheel until this runs.
#define A_COMMIT_ALL (MAIN_BASE + 0xb81440ull)
static void commit_flags(void) { gcall(A_COMMIT_ALL, 0, 0, 0); }
// the direct give: the item flag through the manager's own setter, then the commit
// What the game reads besides the item flag (sshd/coop/sshd_grant_fx.c has the rules, sshd/docs/coop-story-design.md "B-wheel and sword" the evidence):
//   - dAcItem_c::checkFlag main+0x4ddcc0 (what the wheel / pause screen / sword code call) reads the COMMITTED item flag: commit_flags() first;
//   - the B-wheel (HUD ring and pause ring tab) stays hidden until story flag #58 is set; the Adventure Pouch tab until #30;
//   - sCurrentSword (byte main+0x1671c6c) is recomputed by updateCurrentSword main+0xddd3dc (the pause screen and Link's creation call it; a get must too).
#define A_UPDATE_SWORD (MAIN_BASE + 0xddd3dcull)
#define A_BWHEEL_LEVEL (MAIN_BASE + 0xbbe640ull)  // (slot 0..7) -> item level of that wheel slot, 0 = none (reads checkFlag chains; 0 too while a restriction holds)
#define A_CHECKFLAG (MAIN_BASE + 0x4ddcc0ull)     // dAcItem_c::checkFlag(item): the committed value
#define SWORD_LEVEL (MAIN_BASE + 0x1671c6cull)    // u8, dAcPy_c::sCurrentSword
// "Not mid-event": EventManager::sInstance (main+0x182ded8) has its current-event word at +0x248 (non-zero while any event / cutscene runs; the HUD's own wheel test,
// main+0xce6500, reads the same word and the event name at +0xf0). A mirror grant waits for the event to end, at most 1800 frames (30 s); the play-test grants
// (LARECOMP_COOP_FLAGS_TEST_GRANT) never wait, so a script's timeline holds.
#define M_EVENTMGR (MAIN_BASE + 0x182ded8ull)
static bool in_event(void) {
    uint64_t m = rd64(M_EVENTMGR);
    return m && *(volatile uint32_t *)(uintptr_t)(m + 0x248) != 0;
}
// ---- an ordinary door the partner goes through, on my screen (sshd/coop/sshd_doors.h; docs/coop-objects.md, "A door the partner goes through")
#define DOOR_NAME_PULL (MAIN_BASE + 0x1365565ull)     // "DoorAnimPull"
#define DOOR_NAME_PUSH (MAIN_BASE + 0x1338a43ull)     // "DoorAnimPush"
#define DOOR_NAME_F_OPEN (MAIN_BASE + 0x132031aull)   // "DoorF_Open"
#define DOOR_NAME_F_CLOSE (MAIN_BASE + 0x133625full)  // "DoorF_Close"
#define MAX_DOORS 96
#define MAX_SHOWS 8
static struct { uint64_t a; uint32_t seen; SshdDoorWatch w; float pos[3]; } g_door_w[MAX_DOORS];
static struct { uint64_t a; SshdDoorShow s; float anim_set; } g_door_s[MAX_SHOWS];
static uint32_t g_door_pass;
static int g_door_after;
static float g_door_after_x;
// (test) LARECOMP_COOP_DOORSHOT=<folder>: a picture each time a swing passes another 8 animation frames, named after who and which, so that both sides show the same moment
static void door_shot(const char *who, unsigned anim, float f, float x) {
    static const char *dir;
    static int asked, last[2][SSHD_DOOR_ANIMS], nth[2];
    if (!asked) asked = 1, dir = getenv("LARECOMP_COOP_DOORSHOT");
    if (!dir) return;
    int k = who[0] == 's', step = (int)(f / 8.0f);
    if (step == last[k][anim] - 1) return;
    if (step + 1 < last[k][anim]) nth[k]++;   // (the next swing)
    last[k][anim] = step + 1;
    extern char g_window_shot_request[256];
    snprintf(g_window_shot_request, 256, "%s/%s%d_x%.0f_a%u_f%02d.png", dir, who, nth[k], x, anim, step * 8);
    LOG("[coopdoor] picture %s\n", g_window_shot_request);
}
static int g_door_swing = -1, g_door_log;
static bool door_swing_on(void) {
    if (g_door_swing < 0) {
        const char *e = getenv("LARECOMP_COOP_DOORSWING");
        g_door_swing = !e || *e != '0';
        g_door_log = getenv("LARECOMP_COOP_DOORLOG") != NULL;
    }
    return g_door_swing;
}
static bool ds_ptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p % 8); }
static float ds_float(uint64_t p) { float f; memcpy(&f, (const void *)(uintptr_t)p, 4); return f; }
static bool is_door(uint64_t a) { return ds_ptr(a) && rd8(a + 0x12) == 1 && (rd16(a + 0x10) == 205 || rd16(a + 0x10) == 202); }
// an ordinary door (205) or a dungeon shutter (202, sshd_doors.h): where each keeps its opening frame and its direction
static bool is_shutter(uint64_t a) { return rd16(a + 0x10) == 202; }
static float door_frame(uint64_t a) { return ds_float(a + (is_shutter(a) ? 0x5c8 : 0x530)); }
static uint16_t door_roty(uint64_t a) { return rd16(a + (is_shutter(a) ? 0x7f8 : 0x13e)); }
static void door_set_frame(uint64_t obj, float frame) {   // a frame controller's own setFrame (vtable +0x30)
    uint64_t ovt = ds_ptr(obj) ? rd64(obj) : 0;
    if (!ds_ptr(ovt)) return;
    Cpu saved = *g_cpu;
    uint32_t bits;
    memcpy(&bits, &frame, 4);
    g_cpu->x[0] = obj;
    g_cpu->v[0] = bits;
    guest_call(g_cpu, rd64(ovt + 0x30));
    *g_cpu = saved;
}
static uint32_t ds_u32(uint64_t p) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)p, 4); return v; }
// The two leaves are models of their own (+0x448, +0x478 when there are two): they follow joint 0 of the animated model (+0x4c0) only where the door copies it over,
// and it does that in a scene (executeInEvent) or when it is linked to a carrier (+0x778), not for a plain door in free play (two-instance run: the
// watcher's door stood still unless the watcher was in a scene). The same copy here: calc the model as the door does (main+0x788ce4), joint matrix times the
// door's constant offset (+0x1823bfc), into each leaf (main+0x788e64).
static void door_leaves(uint64_t a) {
    if ((rd8(a + 0xc) & 0x3f) == 7 || rd64(a + 0x778)) return;   // (a DoorF draws the animated model itself; a carried door copies by itself)
    uint64_t mdl = rd64(a + 0x4c0), vt = ds_ptr(mdl) ? rd64(mdl) : 0;
    if (!ds_ptr(vt)) return;
    Cpu saved = *g_cpu;
    for (int i = 0; i < 3; i++) {
        g_cpu->x[0] = mdl, g_cpu->x[1] = i == 1 ? 1 : 2, g_cpu->x[2] = i == 2, g_cpu->x[3] = 0;
        guest_call(g_cpu, rd64(vt + (i == 1 ? 8 : 0x38)));
        *g_cpu = saved;
    }
    uint64_t res = rd64(mdl + 0xf8), mats = rd64(mdl + 0x100), e = res;
    if (!ds_ptr(res) || !ds_ptr(mats)) return;
    int32_t off;
    off = (int32_t)ds_u32(e + 0x14);
    if (!off) return;
    e += off, off = (int32_t)ds_u32(e + 0x34);
    if (!off) return;
    e += off;
    uint32_t joint = ds_u32(e + 0x10);
    if (joint > 64) return;
    float m[12], t[3] = {ds_float(MAIN_BASE + 0x1823bfcull), ds_float(MAIN_BASE + 0x1823c00ull), ds_float(MAIN_BASE + 0x1823c04ull)};
    memcpy(m, (const void *)(uintptr_t)(mats + 0x30ull * joint), sizeof m);
    for (int r = 0; r < 3; r++) m[4 * r + 3] += m[4 * r] * t[0] + m[4 * r + 1] * t[1] + m[4 * r + 2] * t[2];
    for (int k = 0; k < ((rd8(a + 0x7b0) & 2) ? 2 : 1); k++) {
        uint64_t leaf = rd64(a + (k ? 0x478 : 0x448));
        if (!ds_ptr(leaf)) continue;
        uint32_t flags = ds_u32(leaf + 0xd8) & 0x7fffffffu;
        memcpy((void *)(uintptr_t)(leaf + 0xd8), &flags, 4);
        memcpy((void *)(uintptr_t)(leaf + 0x18), m, sizeof m);
    }
}
// the door's animation set to `anim` at `frame`, by the two calls the door itself makes (main+0x789dc8, +0x789e10)
static void door_pose(uint64_t a, unsigned anim, float frame, bool set_anim) {
    const uint64_t name[SSHD_DOOR_SHUTTER] = {DOOR_NAME_PULL, DOOR_NAME_PUSH, DOOR_NAME_F_OPEN, DOOR_NAME_F_CLOSE};
    if (is_shutter(a) != (anim == SSHD_DOOR_SHUTTER)) return;
    if (anim == SSHD_DOOR_SHUTTER) { door_set_frame(rd64(a + 0x580), frame); return; }   // (its execute poses the models from the controller every frame)
    uint64_t set = a + 0x488, vt = rd64(set);
    if (!ds_ptr(vt)) return;
    Cpu saved = *g_cpu;
    if (set_anim) {
        g_cpu->x[0] = set, g_cpu->x[1] = name[anim], g_cpu->x[2] = 4;
        g_cpu->v[0] = 0;
        guest_call(g_cpu, rd64(vt + 0x20));
        *g_cpu = saved;
    }
    door_set_frame(rd64(a + 0x4e8), frame);
    door_leaves(a);
}
// as the door was made (main+0x786fa0): its first animation at the frame it keeps in +0x52c
static void door_rest(uint64_t a) {
    if (is_shutter(a)) door_pose(a, SSHD_DOOR_SHUTTER, ds_float(a + 0x5c4), false);
    else door_pose(a, (rd8(a + 0xc) & 0x3f) == 7 ? SSHD_DOOR_F_OPEN : SSHD_DOOR_PULL, ds_float(a + 0x52c), true);
}
static int door_show_of(uint64_t a) {
    for (int i = 0; i < MAX_SHOWS; i++) if (g_door_s[i].s.on && g_door_s[i].a == a) return i;
    return -1;
}
static void door_swing_reset(void) { memset(g_door_w, 0, sizeof g_door_w), memset(g_door_s, 0, sizeof g_door_s); }  // (the actors are gone with the stage)
// every tick: tell the partner about a door I am going through, and show the ones it is going through
static void door_swing_tick(uint64_t frame, uint64_t pl) {
    if (!door_swing_on() || g_frames_in_play < 20) return;
    uint64_t now = h_now_ms(NULL);
    bool ev = in_event();
    g_door_pass++;
    uint64_t n = actor_list_head(pl);
    for (int i = 0; i < 8192 && ds_ptr(n); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!is_door(a)) continue;
        int k = -1, free_k = -1;
        for (int j = 0; j < MAX_DOORS && k < 0; j++) {
            if (g_door_w[j].a == a) k = j;
            else if (free_k < 0 && (!g_door_w[j].a || g_door_w[j].seen + 1 < g_door_pass)) free_k = j;
        }
        if (k < 0) {
            if (free_k < 0) continue;
            k = free_k, memset(&g_door_w[k], 0, sizeof g_door_w[k]), g_door_w[k].a = a;
        }
        g_door_w[k].seen = g_door_pass;
        float f = door_frame(a);
        bool moved = g_door_w[k].w.seen && f != g_door_w[k].w.last;
        if (moved && g_door_log) LOG("[coopdoor] f%llu door %llx number %.2f (profile %u, params %08x, event %d)\n", (unsigned long long)frame, (unsigned long long)a, f, rd16(a + 0x10), ds_u32(a + 0xc), ev);
        int sh = door_show_of(a);
        if (moved && sh >= 0) g_door_s[sh].s.on = false, LOG("[coopflags] my own Link is at the door the partner was going through: its swing is dropped\n");
        float dx = ds_float(pl + 0x144) - ds_float(a + 0x144), dz = ds_float(pl + 0x14c) - ds_float(a + 0x14c);
        unsigned side = is_shutter(a) ? SSHD_DOOR_SHUTTER : sshd_door_side_anim(rd16(a + 0x13e), (uint16_t)(int)lrintf(atan2f(dx, dz) * (32768.0f / 3.14159265f)));
        bool was = g_door_w[k].w.on;
        if (!was) for (int c = 0; c < 3; c++) g_door_w[k].pos[c] = ds_float(a + 0x144 + 4 * c);   // (where the swing began: a shutter's height reads 553 for 95 by its end, and the partner could not match that)
        SshdDoorMsg m = {{0}, {0}, 0, door_roty(a), 0, 0};
        bool say = sshd_door_watch(&g_door_w[k].w, f, ev, !is_shutter(a) && (rd8(a + 0xc) & 0x3f) == 7, side, now, &m);
        if (g_door_w[k].w.on && moved) door_shot("mine", g_door_w[k].w.anim, f, ds_float(a + 0x144));
        if (!say) continue;
        memcpy(m.pos, g_door_w[k].pos, sizeof m.pos);
        memcpy(m.stage, g_stage, 8);
        uint8_t b[SSHD_DOORMSG_SIZE];
        sshd_door_msg_put(b, &m);
        bool sent = coop_sshd_partner_up() && coop_sshd_send_event(SSHD_EV_DOORSWING, b, sizeof b);
        if (!was || !m.on || g_door_log) LOG("[coopflags] -> partner: door at %.0f %.0f %.0f in %.8s, animation %u frame %.1f, %s%s\n", m.pos[0], m.pos[1], m.pos[2], g_stage, m.anim, m.frame, m.on ? "swinging" : "done", sent ? "" : " (not sent)");
    }
    if (g_door_after && !--g_door_after && getenv("LARECOMP_COOP_DOORSHOT")) {   // (test) the door a moment after it was put back
        extern char g_window_shot_request[256];
        snprintf(g_window_shot_request, 256, "%s/after_x%.0f_%llu.png", getenv("LARECOMP_COOP_DOORSHOT"), g_door_after_x, (unsigned long long)frame);
    }
    for (int i = 0; i < MAX_SHOWS; i++) {
        if (!g_door_s[i].s.on) continue;
        uint64_t a = g_door_s[i].a;
        bool there = false;
        for (int j = 0; j < MAX_DOORS && !there; j++) there = g_door_w[j].a == a && g_door_w[j].seen == g_door_pass;
        if (!there || !is_door(a)) { g_door_s[i].s.on = false; continue; }   // (its room is gone: nothing to put back)
        float f = 0;
        uint8_t anim = g_door_s[i].s.anim;
        if (sshd_door_show_step(&g_door_s[i].s, now, &f)) {
            door_pose(a, anim, f, g_door_s[i].anim_set != (float)anim);
            g_door_s[i].anim_set = (float)anim;
            door_shot("shown", anim, f, ds_float(a + 0x144));
            if (g_door_log) LOG("[coopdoor] f%llu showing door %llx animation %u frame %.2f\n", (unsigned long long)frame, (unsigned long long)a, anim, f);
        } else {
            door_rest(a);
            g_door_after = 40, g_door_after_x = ds_float(a + 0x144);
            LOG("[coopflags] the partner is through: the door at %.0f %.0f %.0f is as before\n", ds_float(a + 0x144), ds_float(a + 0x148), ds_float(a + 0x14c));
        }
    }
}
static void door_swing_receive(const uint8_t *d, int len) {
    SshdDoorMsg m;
    if (!door_swing_on() || !sshd_door_msg_get(d, len, &m) || memcmp(m.stage, g_stage, 8) || g_frames_in_play < 20) return;
    uint64_t pl = rd64(PLAYER), n = pl ? actor_list_head(pl) : 0, best = 0;
    float best_d = 20.0f * 20.0f;
    for (int i = 0; i < 8192 && ds_ptr(n); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!is_door(a) || is_shutter(a) != (m.anim == SSHD_DOOR_SHUTTER) || door_roty(a) != m.roty) continue;
        float dx = ds_float(a + 0x144) - m.pos[0], dy = ds_float(a + 0x148) - m.pos[1], dz = ds_float(a + 0x14c) - m.pos[2], q = dx * dx + dy * dy + dz * dz;
        if (q < best_d) best_d = q, best = a;
    }
    if (!best) return;   // (its room is not loaded here)
    if (!is_shutter(best) && (rd8(best + 0xc) & 0x40)) return;   // (a door placed locked, params1 bit 6, keeps its present way: it may still wear its chains here)
    for (int j = 0; j < MAX_DOORS; j++) if (g_door_w[j].a == best && g_door_w[j].w.on) return;   // (I am opening it myself)
    int k = door_show_of(best);
    if (k < 0) {
        for (k = 0; k < MAX_SHOWS && g_door_s[k].s.on; k++) {}
        if (k == MAX_SHOWS || !m.on) return;
        memset(&g_door_s[k], 0, sizeof g_door_s[k]), g_door_s[k].a = best, g_door_s[k].anim_set = -1.0f;
        LOG("[coopflags] the partner goes through the door at %.0f %.0f %.0f: showing it (animation %u)\n", m.pos[0], m.pos[1], m.pos[2], m.anim);
    }
    sshd_door_show_msg(&g_door_s[k].s, &m, h_now_ms(NULL));
}
static void log_wheel_state(const char *why, uint16_t item) {
    char lv[48] = "";
    for (int i = 0; i < 8; i++) { char t[8]; snprintf(t, sizeof t, "%u ", (unsigned)(gcall(A_BWHEEL_LEVEL, (uint64_t)i, 0, 0) & 0xff)); strcat(lv, t); }
    CLOG("[coopflags] wheel state (%s, item %u): checkFlag(item)=%u | wheel levels [bow beetle bombs net sling claw whip gust] = %s| sCurrentSword=%u | story #58=%u #30=%u #3=%u | in event %d\n", why, item,
         (unsigned)(gcall(A_CHECKFLAG, item, 0, 0) & 0xffff), lv, rd8(SWORD_LEVEL), story_value(SSHD_STORY_B_WHEEL_UNLOCKED), story_value(SSHD_STORY_POUCH_UNLOCKED), story_value(3), (int)in_event());
}
static void post_grant(uint16_t item) {
    SshdGrantFx fx = sshd_grant_fx(item);
    uint64_t sm = rd64(M_STORY);
    if (fx.story && sm && story_value(fx.story) == 0) {
        gcall(rd64(rd64(sm) + VT_SETVAL), sm, fx.story, 1);
        commit_flags();
        CLOG("[coopflags] mirror grant: item %u: story flag #%u set (now %u) so the game shows it\n", item, fx.story, story_value(fx.story));
    }
    if (fx.sword) {
        uint8_t before = rd8(SWORD_LEVEL);
        gcall(A_UPDATE_SWORD, 0, 0, 0);
        CLOG("[coopflags] mirror grant: item %u: sword level recomputed (%u -> %u)\n", item, before, rd8(SWORD_LEVEL));
    }
    log_wheel_state("after grant", item);
}
static void give_direct(uint16_t item) {
    uint64_t m = rd64(M_ITEM);
    if (!m) return;
    gcall(rd64(rd64(m) + VT_SETVAL), m, item, 1);
    commit_flags();
    post_grant(item);
    // dAcItem_c::performCollectionPart2 also fills the ammo of a FIRST bow / slingshot / bomb bag (increaseArrowCounter(capacity - count) etc.). The counters are item flags
    // (the game's own event table: 0x1F2 = arrows, 0x1F3 = bombs, 0x1ED = Deku seeds; the bomb pick-up in a test run moved #499 = 0x1F3 from 0 to 10), so the same fill is
    // written through the manager when the counter is empty (base capacities 20 / 20 / 10). (The earlier "ordinary pick-up" trick worked for bombs but never collected the seeds.)
    int counter = 0, fill = 0;
    switch (item) {
    case 19: case 90: case 91: counter = 498, fill = 20; break;  // Bow, Iron Bow, Sacred Bow
    case 52: case 105: counter = 493, fill = 20; break;          // Slingshot, Scattershot
    case 92: counter = 499, fill = 10; break;                    // Bomb Bag
    default: break;
    }
    if (counter && item_value((unsigned)counter) == 0) {
        gcall(rd64(rd64(m) + VT_SETVAL), m, (uint64_t)counter, (uint64_t)fill);
        commit_flags();
        CLOG("[coopflags] mirror grant: item %u: ammo counter #%d filled to %d (now %u)\n", item, counter, fill, item_value((unsigned)counter));
    }
}
static void h_grant(void *u, uint16_t item, uint16_t count) {
    (void)u;
    if (g_loop || g_log_only) { CLOG("[coopflags] mirror grant: item %u x%u (log only)\n", item, count); return; }
    // (the levelling gives it, once: a grant or a repair beside it gave the guest two bottles. Also before the partner's holdings have arrived.)
    if (g_share_items && g_sync.adv != SSHD_ADV_OTHER && (g_peer_have || coop_sshd_partner_up()) && sshd_share_covers(item)) {
        LOG("[coopflags] grant of item %u left to the levelling of what we hold\n", item);
        return;
    }
    if (g_giveitem_set && g_giveitem) {
        gcall(g_giveitem, item, count, 0);
        CLOG("[coopflags] mirror grant: item %u x%u by the override function\n", item, count);
        return;
    }
    if (g_n_pg >= PENDG) { CLOG("[coopflags] mirror grant: item %u dropped (queue full)\n", item); return; }
    PendGrant *g = &g_pg[g_n_pg++];
    *g = (PendGrant){item, count < 1 ? 1 : count > 30 ? 30 : count, 0, 0, false, 0, 0, 0};
    for (int i = 0; i < g_sync.n_mirror; i++) if (g_sync.mirror_items[i] == item) g->flag_item = true;
    if (g->flag_item && !g_noarc) g->arc = arc_name(item);
    CLOG("[coopflags] mirror grant queued: item %u x%u (given once Link has been in play for 2 s)\n", item, g->count);
}
#define RELQ 24
static struct { uint64_t arc, at; } g_rel[RELQ];
static int g_n_rel;
static void grants_tick(uint64_t frame) {
    for (int i = 0; i < g_n_rel;) {
        if (frame >= g_rel[i].at) { arc_release(g_rel[i].arc); g_rel[i] = g_rel[--g_n_rel]; } else i++;
    }
    if (g_frames_in_play < 120) return;
    if (in_event() && !g_n_test_grants) {
        if (!g_ev_since) g_ev_since = g_frames_in_play;
        if (g_frames_in_play - g_ev_since < 1800) return;  // an event is running: wait (the pending grants stay queued)
    } else g_ev_since = 0;
    for (int i = 0; i < g_n_pg;) {
        PendGrant *g = &g_pg[i];
        bool done = false;
        if (g->tries && g->flag_item && item_value(g->item) != 0 && item_value(g->item) != 0xffff) {
            CLOG("[coopflags] mirror grant: item %u collected (item flag now %u) after %d give(s)\n", g->item, item_value(g->item), g->tries);
            done = true;
        } else if (g->flag_item && !g_actor_mode) {
            give_direct(g->item);
            CLOG("[coopflags] mirror grant: item %u: item flag set through the manager and committed (flag now %u)\n", g->item, item_value(g->item));
            done = true;
        } else if (g->arc && g->arc_state < 2 && !g->tries) {
            // the key item's model archive first (a chest does the same): ask once, then wait for the manager to report it resident (at most 600 frames)
            if (!g->arc_state) { arc_request(g->arc); g->arc_state = 1, g->arc_t0 = frame; CLOG("[coopflags] mirror grant: item %u: archive \"%s\" requested\n", g->item, (const char *)(uintptr_t)g->arc); }
            else if (arc_ready(g->arc)) { g->arc_state = 2; CLOG("[coopflags] mirror grant: item %u: archive resident after %llu frames\n", g->item, (unsigned long long)(frame - g->arc_t0)); }
            else if (frame - g->arc_t0 > 600) { g->arc_state = 2; CLOG("[coopflags] mirror grant: item %u: archive still not ready after 600 frames, giving anyway\n", g->item); }
        } else if (g->next_frame <= frame) {
            if (g->tries >= (g->flag_item ? 3 : 5)) {
                uint64_t m = rd64(M_ITEM);
                if (m) gcall(rd64(rd64(m) + VT_SET), m, g->item, 0);
                CLOG("[coopflags] mirror grant: item %u not collected after %d tries: item flag set directly\n", g->item, g->tries);
                done = true;
            } else {
                int made = 0;
                for (uint16_t k = 0; k < g->count; k++) made += give_item_real(g->item, g->tries < 2 ? 4 : 5);
                g->tries++, g->next_frame = frame + 240;
                CLOG("[coopflags] mirror grant: item %u x%u given by the game's give-item path (%d actors, try %d)\n", g->item, g->count, made, g->tries);
                if (!g->flag_item) done = true;
            }
        }
        if (done && g->flag_item) {
            char msg[96];
            snprintf(msg, sizeof msg, "Partner found: %s", g->item < 256 && g_item_name[g->item][0] ? g_item_name[g->item] : "a key item");
            coop_toast_push(msg);
        }
        if (done && g->arc_state && g_n_rel < RELQ) g_rel[g_n_rel].arc = g->arc, g_rel[g_n_rel++].at = frame + 900;  // (the collected item's actor may still draw from it: let go later)
        if (done) memmove(g, g + 1, sizeof *g * (size_t)(g_n_pg - i - 1)), g_n_pg--; else i++;
    }
}
// Rupees: item-flag counter 0x1F5 (501) of the ItemflagManager (decomp: d_message.cpp counter 0x1F5 == dAcItem_c::getRupeeCounter(); EVENT_ADD_ITEM adds to an
// item counter with getItemCounterOrFlag / setItemFlagOrCounterToValue). Written through the manager's own setFlagOrCounterToValue (vtable +0x48), the call the
// game's message events use, so the dirty / commit logic and the HUD counter follow. SAVE_RUPEES (the save copy of the same word) is the cross-check.
#define RUPEE_FLAG 0x1F5
static int wallet_now(void) {  // working value of the rupee counter, -1 unreadable
    uint64_t data, defs; unsigned nd, nw; uint16_t v;
    if (packed_ok(rd64(M_ITEM), &data, &defs, &nd, &nw) && RUPEE_FLAG < nd && packed_value(data, defs, nw, RUPEE_FLAG, &v)) return v;
    return -1;
}
static void h_wallet(void *u, int32_t delta) {
    (void)u;
    g_partner_wallet_frame = g_last_frame;
    g_quiet_money = true;
    if (g_loop || g_log_only) { CLOG("[coopflags] shared wallet: %+d (log only)\n", delta); return; }
    uint64_t m = rd64(M_ITEM);
    int cur = wallet_now();
    if (m && cur >= 0) {
        int v = cur + delta;
        v = v < 0 ? 0 : v > 9999 ? 9999 : v;
        gcall(rd64(rd64(m) + VT_SETVAL), m, RUPEE_FLAG, (uint64_t)v);
        CLOG("[coopflags] shared wallet: %+d -> %d (game's setFlagOrCounterToValue, save copy %u)\n", delta, wallet_now(), rd16(SAVE_RUPEES));
        return;
    }
    int v = (int)rd16(SAVE_RUPEES) + delta;
    wr16(SAVE_RUPEES, (uint16_t)(v < 0 ? 0 : v > 9999 ? 9999 : v));
    CLOG("[coopflags] shared wallet: %+d -> %d (raw save word: manager not readable)\n", delta, rd16(SAVE_RUPEES));
}
// my wallet's size, as the game's rupee counter works it out: the largest wallet owned (items 108..111) and 300 per extra wallet (counter at item flag 508)
static int h_wallet_max(void *u) {
    (void)u;
    static const struct { uint16_t item, holds; } W[] = {{111, 9000}, {110, 5000}, {109, 1000}, {108, 500}};
    int size = 300;
    for (int i = 0; i < 4; i++) { uint16_t v = item_value(W[i].item); if (v != 0xffff && v) { size = W[i].holds; break; } }
    uint16_t extra = item_value(508);
    return size + 300 * (extra == 0xffff ? 0 : extra > 3 ? 3 : extra);
}
// the flags are kept per block, not per stage name: what a partner sets in a Skyloft house is in my Skyloft flags too
static bool h_in_stage(void *u, const char st[8]) { (void)u; return sshd_stage_same_block(g_stage, st); }

// ---- the rule tables (sshd/coop/data/*.txt)
static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > (1 << 20)) { fclose(f); return NULL; }
    char *b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = 0;
    fclose(f);
    return b;
}
// item id -> display name for the on-screen notice, taken from the comments of mirror_items.txt ("49    # Gust Bellows (ITEM_GUST_BELLOWS = 0x31)" -> "Gust Bellows")
static void load_item_names(const char *txt) {
    for (const char *p = txt; *p;) {
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        char line[200];
        size_t n = (size_t)(eol - p);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n), line[n] = 0;
        p = *eol ? eol + 1 : eol;
        char *end;
        unsigned long id = strtoul(line, &end, 10);
        char *hash = strchr(end, '#');
        if (end == line || !hash || id >= 256) continue;
        hash++;
        while (*hash == ' ') hash++;
        char *paren = strstr(hash, " (");
        if (paren) *paren = 0;
        snprintf(g_item_name[id], sizeof g_item_name[0], "%s", hash);
        for (char *c = g_item_name[id]; *c; c++) if (*c == '\r') *c = 0;
    }
}
// A boss's Heart Container (dAcOHeartContainer, profile 642, placed as "HeartCo") marks "collected" with a scene flag of its own: (params1 >> 8) & 0xff; its
// low byte is the flag it appears on. The mark is set some frames AFTER the pick-up (no item flag changes with it: the learning rule below does not see it),
// so it used to be shared, and the partner's own container was deleted before they reached it: in the first Scaldera co-op run (cs1) the guest
// left the boss room with 18 hearts, the host with 19. Every heart container in the stage in play makes its "collected" flag per player the moment the actor
// is seen, on every device, without a data file. (The "appears" flag stays shared, like the boss's death.)
#define PROFILE_HEART_CONTAINER 642
static bool gptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && p % 8 == 0; }
static void heart_container_marks(uint64_t pl, const char st[8]) {
    uint64_t n = pl + 0x40;  // (the actor list: node next +0, prev +8, owner +16, as coop_enemy.c walks it)
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!gptr(prev)) break;
        n = prev;
    }
    for (int i = 0; i < 8192 && gptr(n); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!gptr(a) || *(volatile uint16_t *)(uintptr_t)(a + 0x10) != PROFILE_HEART_CONTAINER) continue;
        unsigned id = (*(volatile uint32_t *)(uintptr_t)(a + 0xc) >> 8) & 0xff;
        if (id < 128) share_heart_seen(id);
        if (id >= 128 || sshd_flag_route(&g_sync, SSHD_FS_SCENE, st, (uint16_t)id) != SSHD_ROUTE_SHARED) continue;
        sshd_flags_add_pickup(&g_sync, st, (uint16_t)id);
        LOG("[coopflags] heart container in %.8s: its \"collected\" scene flag #%u is per player from now on (each player takes their own)\n", st, id);
    }
}
// The bosses whose health is shared (coop_boss.c): Scaldera, Tentalus' body, Ghirahim 1 and 2, Ghirahim 3's second and third phase, Koloktos, and Scervo / Dreadfuse (171). While my own copy of
// one is in the stage, the partner's flags wait (sshd_flags_fight): a written or shared hit never kills it, so it goes only by my own blow. Released when the actor
// has been gone for a second in play (10 s after a reload: the arena brings it back a few seconds after Link), or at once when I am in another stage.
static void fight_watch(uint64_t pl, const char st[8], uint64_t frame) {
    static uint64_t link, gone_at;
    static char fought[8];
    static int need;
    bool there = false;
    uint64_t n = pl + 0x40;
    for (int i = 0; i < 8192; i++) {
        uint64_t prev = rd64(n + 8);
        if (!gptr(prev)) break;
        n = prev;
    }
    for (int i = 0; i < 8192 && gptr(n) && !there; i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!gptr(a)) continue;
        uint16_t p = *(volatile uint16_t *)(uintptr_t)(a + 0x10);
        there = p == 169 || p == 171 || p == 195 || p == 403 || p == 404 || p == 407 || p == 408 || p == 413;
    }
    if (there) {
        memcpy(fought, st, 8), link = pl, gone_at = 0;
        sshd_flags_fight(&g_sync, st);
        return;
    }
    if (!g_sync.fight) return;
    if (memcmp(st, fought, 8)) { sshd_flags_fight(&g_sync, NULL); return; }
    if (!gone_at || pl != link) need = pl != link ? 600 : 60, link = pl, gone_at = frame;
    if (frame >= gone_at + (uint64_t)need) sshd_flags_fight(&g_sync, NULL);
}
static void load_tables(void) {
    static const struct { const char *kind, *file; } T[] = {{"rewards", "reward_rules.txt"}, {"mirror", "mirror_items.txt"}, {"personal", "personal_story.txt"}, {"pickups", "scene_pickups.txt"}};
    char dirs[5][600];
    int nd = 0;
    const char *e;
    if ((e = getenv("LARECOMP_COOP_DATA")) && *e) snprintf(dirs[nd++], sizeof dirs[0], "%s", e);
    if ((e = getenv("SSHD_REPO")) && *e) snprintf(dirs[nd++], sizeof dirs[0], "%s/sshd/coop/data", e);
    snprintf(dirs[nd++], sizeof dirs[0], "coopdata");   // (in the app's data folder on a device)
    snprintf(dirs[nd++], sizeof dirs[0], "sshd/coop/data");
    snprintf(dirs[nd++], sizeof dirs[0], "../sshd/coop/data");
    for (int t = 0; t < 4; t++) {
        char *txt = NULL;
        for (int d = 0; d < nd && !txt; d++) {
            char path[700];
            snprintf(path, sizeof path, "%s/%s", dirs[d], T[t].file);
            if ((txt = read_file(path))) {
                if (!strcmp(T[t].kind, "mirror")) load_item_names(txt);
                int bad = 0, n = sshd_flags_load_table(&g_sync, T[t].kind, txt, &bad);
                LOG("[coopflags] table %s: %d rules from the data file %s%s\n", T[t].kind, n, path, bad ? " (some lines skipped)" : "");
            }
        }
        if (!txt) {   // no file on this device: the copy compiled into the program (the same text as sshd/coop/data at build time)
            const char *b = sshd_flags_builtin_table(T[t].kind);
            if (b) {
                if (!strcmp(T[t].kind, "mirror")) load_item_names(b);
                int bad = 0, n = sshd_flags_load_table(&g_sync, T[t].kind, b, &bad);
                LOG("[coopflags] table %s: %d rules from the built-in copy (no %s in LARECOMP_COOP_DATA / coopdata / sshd/coop/data)%s\n", T[t].kind, n, T[t].file, bad ? " (some lines skipped)" : "");
            } else LOG("[coopflags] table %s: %s not found and no built-in copy: no rules of that kind\n", T[t].kind, T[t].file);
        }
        free(txt);
    }
}

static void parse_env(void) {
    load_tables();
    const char *e = getenv("LARECOMP_COOP_REWARDS");
    if (e) for (const char *p = e; *p;) {
        unsigned f = 0, i = 0, c = 1;
        int n = 0;
        if (sscanf(p, "%u:%u:%u%n", &f, &i, &c, &n) < 2 && sscanf(p, "%u:%u%n", &f, &i, &n) < 2) break;
        sshd_flags_add_reward(&g_sync, (uint16_t)f, (uint16_t)i, (uint16_t)c);
        p += n;
        while (*p == ';' || *p == ',' || *p == ' ') p++;
    }
    e = getenv("LARECOMP_COOP_PICKUPS");
    if (e) for (const char *p = e; *p;) {
        char st[8] = {0};
        unsigned id = 0;
        int n = 0;
        if (sscanf(p, "%7[^:]:%u%n", st, &id, &n) < 2) break;
        sshd_flags_add_pickup(&g_sync, st, (uint16_t)id);
        p += n;
        while (*p == ';' || *p == ',' || *p == ' ') p++;
    }
    if ((e = getenv("LARECOMP_COOP_GIVEITEM")) && *e) g_giveitem_set = 1, g_giveitem = MAIN_BASE + strtoull(e, NULL, 16);
    if ((e = getenv("LARECOMP_COOP_FLAGS_SELF")) && *e) for (const char *p = e; *p && g_n_self < MAX_SELF;) {
        char k[8] = {0};
        int id = 0, n = 0;
        if (sscanf(p, "%7[a-z]:%d%n", k, &id, &n) < 2) break;
        strcpy(g_self[g_n_self].kind, k), g_self[g_n_self].id = id, g_n_self++;
        p += n;
        while (*p == ',' || *p == ' ') p++;
    }
    if ((e = getenv("LARECOMP_COOP_FLAGS_TEST_GRANT")) && *e) for (const char *p = e; *p && g_n_test_grants < 8;) { g_test_grants[g_n_test_grants++] = atoi(p); while (*p && *p != ',') p++; if (*p) p++; }
    if ((e = getenv("LARECOMP_COOP_FLAGS_TEST_WALLET")) && *e) g_test_wallet_set = 1, g_test_wallet = atoi(e);
    if ((e = getenv("LARECOMP_COOP_LEARN")) && *e == '0') g_learn = 0;
    if ((e = getenv("LARECOMP_COOP_SHARE_ITEMS")) && *e == '0') g_share_items = false;
    if ((e = getenv("LARECOMP_COOP_GIVE")) && !strcmp(e, "actor")) g_actor_mode = 1, g_noarc = 0;
    if ((e = getenv("LARECOMP_COOP_FLAGS_LOG")) && *e) g_logmax = (unsigned)atoi(e);
    if ((e = getenv("LARECOMP_COOP_FLAGS_TEST")) && *e) {
        char *end;
        g_test_id = strtoull(e, &end, 0);
        if (*end == ':') g_test_val = strtoull(end + 1, NULL, 0);
    }
}

static void solo_init(void);
static void init(void) {
    g_init = true;
    const char *e = getenv("LARECOMP_COOP_FLAGS");
    bool coop = coop_sshd_enabled();
    if (e && !strcmp(e, "0")) g_on = false;
    else if (e && !strcmp(e, "log")) g_on = true, g_log_only = true;
    else g_on = coop || (e && *e == '1');
    g_loop = getenv("LARECOMP_COOP_FLAGS_LOOP") && *getenv("LARECOMP_COOP_FLAGS_LOOP") == '1';
    if (g_loop) g_on = true, g_log_only = false;
    if (!g_on) { if (!coop && !(e && *e)) solo_init(); return; }
    SshdFlagHooks h = {h_apply, h_grant, h_wallet, h_in_stage, h_send, NULL, h_now_ms, h_log, h_my_story, h_my_item, h_reward_note, h_backup, h_door_reads, h_wallet_max};
    sshd_flags_init(&g_sync, &h, true);
    g_sync.tx_serial = (uint32_t)time(NULL);   // (a restarted program must count on from above its old grants: the partner drops lower serials as resends)
    rewards_load();
    if ((e = getenv("LARECOMP_COOP_STORY_HOLD")) && *e == '0') sshd_flags_story_gate(&g_sync, false);  // (the old rules: every shared story flag applied at once)
    parse_env();
    g_sync.share_items = g_share_items;
    LOG("[coopshare] what one player buys or gains reaches the other: %s\n", g_share_items ? "on" : "OFF (LARECOMP_COOP_SHARE_ITEMS=0)");
    LOG("[coopflags] on (%s): shared = story / scene / dungeon / enemy flags + wallet, per player = item / chest / skip flags; %d reward rules, %d key items mirrored, %d personal story flags, %d pickup ids\n",
        g_loop ? "loopback" : g_log_only ? "log only" : "co-op", g_sync.n_rewards, g_sync.n_mirror, g_sync.n_personal, g_sync.n_pickups);
}

static uint64_t g_item_change_frame = ~0ull;
static uint64_t g_tbox_change_frame = ~0ull;  // a chest was opened in this frame (a treasure-box flag went up)
static bool in_event(void);
#include "coop_share.inc"

// ---- watching the working copies
static void take_snapshot(void) {
    uint64_t data, defs; unsigned nd, nw; uint16_t v;
    memset(&g_snap, 0, sizeof g_snap);
    if (packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw))
        for (unsigned i = 0; i < nd; i++) if (packed_value(data, defs, nw, i, &v)) g_snap.story[i] = v;
    if (packed_ok(rd64(M_ITEM), &data, &defs, &nd, &nw))
        for (unsigned i = 0; i < nd; i++) if (packed_value(data, defs, nw, i, &v)) g_snap.item[i] = v;
    for (int i = 0; i < 8; i++) g_snap.scene[i] = rd16(W_SCENE + 2 * i);
    for (int i = 0; i < 4; i++) g_snap.scene[8 + i] = rd16(W_TEMP + 2 * i);
    for (int i = 0; i < 2; i++) g_snap.tbox[i] = rd16(W_TBOX + 2 * i);
    for (int i = 0; i < 8; i++) g_snap.dungeon[i] = rd16(W_DUNGEON + 2 * i);
    for (int i = 0; i < 16; i++) g_snap.skip[i] = rd16(W_SKIP + 2 * i);
    for (int i = 0; i < ENEMY_WORDS; i++) g_snap.enemy[i] = rd16(W_ENEMY + 2 * i);
}
static void snapshot_stage_sets(void) {  // the sets that are swapped by a stage load
    for (int i = 0; i < 8; i++) g_snap.scene[i] = rd16(W_SCENE + 2 * i);
    for (int i = 0; i < 4; i++) g_snap.scene[8 + i] = rd16(W_TEMP + 2 * i);
    for (int i = 0; i < 2; i++) g_snap.tbox[i] = rd16(W_TBOX + 2 * i);
    for (int i = 0; i < 8; i++) g_snap.dungeon[i] = rd16(W_DUNGEON + 2 * i);
}

// A scene flag that one of my room's "all enemies dead" tags (ALLDIE_TAG) writes says something about MY copy of that room's enemies: the tag sets it when none of
// them is left and CLEARS it again every frame while one lives (d_t_alldie.cpp). Shared, two players whose copies differ (one killed theirs, the other did not, or came
// in later) would set and clear it for each other for ever, and every door / chest behind it would open and shut. So it stays here; what the room's switch tags make of
// it (the lasting "room cleared" flag: chest appears, bars go) is shared as before. Asked from the together module (it reads the live actor list).
bool coop_together_flag_is_enemy_tag(uint16_t id);
static bool enemy_tag_flag(uint16_t id, const char *what, uint16_t value) {
    if (sshd_flag_route(&g_sync, SSHD_FS_SCENE, g_stage, id) != SSHD_ROUTE_SHARED || !coop_together_flag_is_enemy_tag(id)) return false;
    sshd_flags_add_pickup(&g_sync, g_stage, id);
    LOG("[coopflags] scene flag #%u in %.8s (%s = %u) belongs to an \"all enemies dead\" tag of this room: per player from now on (each game's own enemies decide it)\n", id, g_stage, what, value);
    return true;
}
static uint64_t g_load_frame = ~0ull;  // the last frame that was taken for a load (dozens of flags at once)
static void report(uint64_t frame, int set, uint16_t id, uint16_t before, uint16_t now) {
    // The sets of a loaded file do not all land in one frame: in a test run a guest that had taken the host's "this enemy is defeated" flag on the title
    // screen then loaded its own file, the enemy flags were swapped a few frames after the story flags, and that one clear went to the host as if it were play
    // (the host's defeated Stalfos was un-defeated). A clear within 2 s of a load is the load: it stays here.
    if (now == 0 && before != 0 && set != SSHD_FS_ITEM && set != SSHD_FS_TBOX && set != SSHD_FS_SKIP && g_load_frame != ~0ull && frame - g_load_frame < 120) {
        CLOG("[coopflags] f%llu %s #%u %u -> 0 in %.8s: %llu frames after a load, part of it: not sent\n", (unsigned long long)frame, sshd_flag_set_name(set), id, before, g_stage, (unsigned long long)(frame - g_load_frame));
        return;
    }
    if (set == SSHD_FS_ITEM && now > before && !(id == RUPEE_FLAG && frame - g_partner_wallet_frame < 4)) g_item_change_frame = frame;
    if (set == SSHD_FS_SCENE) enemy_tag_flag(id, "my change", now);
    if (set == SSHD_FS_SCENE && now && id < 128) share_scene_up(frame, id);
    // A scene flag that goes up in the same frame as a treasure-box flag is that chest's own "opened" mark (dAcTbox_c sets its scene flag and its chest flag
    // together, and a chest whose scene flag is set is BORN OPENED: d_a_obj_tbox.cpp, mHasBeenOpened). Chests are per player, so this mark is too: shared, the
    // partner's copy of the chest would be found open and empty the next time its room loads. What the room does with it (a switch tag that unbars the door) is
    // a flag of its own and stays shared.
    if (set == SSHD_FS_SCENE && g_learn && now && id < 128 && g_tbox_change_frame == frame && sshd_flag_route(&g_sync, set, g_stage, id) == SSHD_ROUTE_SHARED) {
        sshd_flags_add_pickup(&g_sync, g_stage, id);
        LOG("[coopflags] f%llu learned chest mark: scene flag #%u in %.8s was set together with a chest flag: per player from now on (each player opens their own chest)\n",
            (unsigned long long)frame, id, g_stage);
    }
    // A scene flag that goes up in the same frame as something was picked up is that pick-up's own mark (dAcItem_c::setFlagV + setSceneFlag run together in
    // performCollection): per player, so the partner finds the heart piece / rupee spot still there. Learned once, kept for the session.
    if (set == SSHD_FS_SCENE && g_learn && now && id < 128 && g_item_change_frame == frame && sshd_flag_route(&g_sync, set, g_stage, id) == SSHD_ROUTE_SHARED) {
        sshd_flags_add_pickup(&g_sync, g_stage, id);
        LOG("[coopflags] f%llu learned pickup: scene flag #%u in %.8s was set together with an item pick-up: per player from now on (add \"%.8s %u\" to scene_pickups.txt)\n",
            (unsigned long long)frame, id, g_stage, g_stage, id);
    }
    SshdFlagRoute r = sshd_flag_route(&g_sync, set, g_stage, id);
    bool sent = sshd_flags_local_change(&g_sync, set, g_stage, id, now);
    bool mirrored = set == SSHD_FS_ITEM && sshd_flags_local_item(&g_sync, id, before, now);
    static unsigned said[SSHD_FS_COUNT];   // (a budget per set: the item counters do not use up the line a purchase needs)
    if (said[set]++ < g_logmax) LOG("[coopflags] f%llu %s #%u %u -> %u in %.8s: %s%s%s\n", (unsigned long long)frame, sshd_flag_set_name(set), id, before, now, g_stage,
         r == SSHD_ROUTE_SHARED ? "shared" : "per player (stays here)", sent ? ", queued for the partner" : r == SSHD_ROUTE_SHARED ? " (echo of the partner's flag, not sent back)" : "",
         mirrored ? ", key item: GRANT sent to the partner" : "");
}
// ---- play-test driver (LARECOMP_COOP_WHEEL_TEST=1): one script for "the partner got the items, now use them", independent of how long the scene in front of it lasts.
// Runs from input_frame (runtime/hle/input.c), i.e. every presented frame, also while the pause menu is up (the flag tick does not run then). While an event / cutscene runs it
// presses A every 45 frames (dialogue); once Link has been free for 150 frames, all test grants are done and the queue is empty, it plays: pause menu (pouch ring, Items ring),
// the HUD item wheel (hold ZR + stick: east = Beetle, south = Slingshot), release (equips), then hold ZR to use the equipped item. Every step logs "[coopflags] WT f<frame> <what>"
// (take the picture from LARECOMP_SCREENSHOT_EVERY frames).
#define WT_A (1ull << 0)
#define WT_ZR (1ull << 9)
#define WT_PLUS (1ull << 10)
void coop_wheel_test_input(uint64_t frame, uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    static int on = -1, step, done;
    static uint64_t t0, free_since, last_a, a_until;
    if (on < 0) on = getenv("LARECOMP_COOP_WHEEL_TEST") != NULL;
    if (!on || done || !g_on || !g_have_snap || !g_recreated) return;
    if (step == 0) {
        bool ev = in_event();
        if (ev) {
            free_since = 0;
            // a 45-frame cycle: a stick tap first (the game's menus and answer choices have no focus until the stick moves), then A
            if (frame - last_a >= 45) last_a = frame, a_until = frame + 16;
            if (frame < a_until) {
                uint64_t c = frame - last_a;
                if (c < 3) *lx = 32767;
                else if (c >= 10) *btn |= WT_A;
            }
        } else if (!free_since) free_since = frame;
        bool grants_done = g_test_grant_i >= g_n_test_grants && g_n_pg == 0;
        if (!ev && grants_done && free_since && frame - free_since >= 150 && g_frames_in_play > 300) {
            step = 1, t0 = frame;
            LOG("[coopflags] WT f%llu start: Link is free, grants done\n", (unsigned long long)frame);
        }
        return;
    }
    uint64_t t = frame - t0;
    static uint8_t logged[160];
#define WT_LOG(at, what) do { if (t >= (at) && !logged[(at) / 10]) { logged[(at) / 10] = 1; LOG("[coopflags] WT f%llu t=%d %s\n", (unsigned long long)frame, (int)(at), what); } } while (0)
    if (t < 5) *btn |= WT_PLUS;                                       // pause menu opens
    WT_LOG(120, "pause: pouch ring (last tab)");
    if (t >= 130 && t < 135) *btn |= WT_ZR;                           // tab "3": the Items ring
    WT_LOG(250, "pause: Items ring");
    if (t >= 280 && t < 285) *btn |= WT_PLUS;                         // closed
    if (t >= 400 && t < 560) *btn |= WT_ZR;                           // HUD wheel: hold ZR ...
    if (t >= 420 && t < 570) *rx = 32767;                             // ... right stick east = Beetle, kept past the release: "release to select"
    WT_LOG(490, "HUD wheel open, pointer on the Beetle");
    WT_LOG(620, "released: Beetle on the B button");
    if (t >= 700 && t < 706) *btn |= WT_ZR;                           // tap ZR: use the equipped item
    WT_LOG(730, "using the Beetle (1)");
    WT_LOG(770, "using the Beetle (2)");
    WT_LOG(810, "using the Beetle (3)");
    if (t >= 950 && t < 1110) *btn |= WT_ZR;                          // wheel again
    if (t >= 970 && t < 1120) *ry = -32767;                           // right stick south = Slingshot
    WT_LOG(1040, "HUD wheel open, pointer on the Slingshot");
    WT_LOG(1170, "released: Slingshot on the B button");
    if (t >= 1230 && t < 1330) *btn |= WT_ZR;                         // hold ZR: take out and aim
    WT_LOG(1260, "aiming the Slingshot (1)");
    WT_LOG(1300, "aiming the Slingshot (2)");
    if (t > 1400) done = 1, LOG("[coopflags] WT f%llu done\n", (unsigned long long)frame);
#undef WT_LOG
}

// The whole shared story state (set flags with their values) as plain FLAGS events; returns how many flags went out.
static uint64_t g_full_retry;   // the transport's queue was full: the rest of the state again at this frame (0 = nothing owed)
static unsigned g_full_cursor;
static int full_value(void *u, uint16_t id) {
    (void)u;
    uint64_t d2, df; unsigned n2, nw2; uint16_t vv;
    return packed_ok(rd64(M_STORY), &d2, &df, &n2, &nw2) && packed_value(d2, df, nw2, id, &vv) ? vv : -1;
}
static int send_story_rest(void) {
    uint64_t d2, df; unsigned n2, nw2;
    g_full_retry = 0;
    if (!packed_ok(rd64(M_STORY), &d2, &df, &n2, &nw2)) return 0;
    int sent = 0;
    if (!sshd_flags_send_story(&g_sync, full_value, NULL, n2, &g_full_cursor, &sent)) g_full_retry = g_last_frame + 90;
    return sent;
}
static int send_story_full(void) { g_full_cursor = 0; return send_story_rest(); }
// The registered key items I own, for a partner that missed a grant (sshd_flags_send_owned).
static void send_owned_items(void) {
    uint16_t own[SSHD_MAX_MIRROR];
    int n = 0;
    for (int i = 0; i < g_sync.n_mirror; i++) { uint16_t v = item_value(g_sync.mirror_items[i]); if (v != 0xffff && v) own[n++] = g_sync.mirror_items[i]; }
    for (int i = 0; i < g_sync.n_rewards && n < SSHD_MAX_MIRROR; i++) {   // (quest rewards that are things I hold: a shield, a bottle)
        uint16_t it = g_sync.rewards[i].item, v = item_value(it);
        bool dup = false;
        for (int k = 0; k < n && !dup; k++) dup = own[k] == it;
        if (!dup && v != 0xffff && v) own[n++] = it;
    }
    if (n) sshd_flags_send_owned(&g_sync, own, n);
}
// Snapshot jobs (sets only, SNAPSHOT bit: the receiver ignores them unless it is in the same stage): the scene flags of the stage I am in (ids 0..127; the
// temporary ones 128..191 are per visit and never sent) and the defeated-enemy flags. At most 2 events per set per frame, so the reliable queue is never flooded.
// Not the dungeon set: it holds the small-key COUNT as bits, and OR-ing two players' counts is wrong (the live per-bit changes, which carry the clears, keep it right).
static struct { bool scene, enemy; int cs, ce; } g_snapjob;
static volatile int g_confirm_req;
static uint64_t g_last_resync_ms;
static void snap_start(bool scene, bool enemy) {
    if (scene) g_snapjob.scene = true, g_snapjob.cs = 0;
    if (enemy) g_snapjob.enemy = true, g_snapjob.ce = 0;
}
static void snap_pump(void) {
    if (g_snapjob.scene) {
        uint16_t w[8];
        for (int i = 0; i < 8; i++) w[i] = rd16(W_SCENE + 2 * i);
        // the bars my flags still hold open must not open for a partner who is fighting behind them (they cleared them there)
        CoopSshdView v;
        if (coop_sshd_view(&v) && v.have_partner && v.same_stage)
            for (unsigned id = 0; id < 128; id++)
                if ((w[id / 16] >> (id % 16) & 1) && sshd_door_bars_keep_back(bars_shut_out(id), v.partner_room)) {
                    w[id / 16] &= (uint16_t)~(1u << (id % 16));
                    LOG("[coopflags] scene #%u left out of my state: the partner is behind those bars in room %d\n", id, v.partner_room);
                }
        if (sshd_flags_send_snapshot(&g_sync, SSHD_FS_SCENE, g_stage, w, 8, 0, 128, &g_snapjob.cs, 2)) g_snapjob.scene = false;
    }
    if (g_snapjob.enemy) {
        static uint16_t w[ENEMY_WORDS];
        for (int i = 0; i < ENEMY_WORDS; i++) w[i] = rd16(W_ENEMY + 2 * i);
        if (sshd_flags_send_snapshot(&g_sync, SSHD_FS_ENEMY, "", w, ENEMY_WORDS, 0, 0, &g_snapjob.ce, 2)) g_snapjob.enemy = false;
    }
}
// ---- story steps (sshd/coop/sshd_story.h): my step after this frame's changes, the held flags I have passed (only outside a scene), the notices.
// "take over the partner's finished step": the request of another thread / module, served by the tick
static volatile int g_take_req, g_take_result = COOP_TAKE_IDLE;
void coop_flags_take_over_request(void) { g_take_result = COOP_TAKE_PENDING, g_take_req = 1; }
int coop_flags_take_over_result(void) { return g_take_result; }
static uint32_t file_sum(const char *path, long *bytes) {   // FNV-1a, for the log: is the copy the save?
    uint32_t h = 2166136261u;
    FILE *f = fopen(path, "rb");
    *bytes = 0;
    if (!f) return 0;
    for (int c; (c = getc(f)) != EOF; ++*bytes) h = (h ^ (uint32_t)c) * 16777619u;
    fclose(f);
    return h;
}
static bool h_backup(void *u) {   // my save as it is on the disk, copied aside (a game with no save file yet has nothing to lose)
    (void)u;
    const char *e = getenv("LARECOMP_SAVE_DIR");
    char sav[700], bak[730];
    snprintf(sav, sizeof sav, "%s/save_0/wiiking2.sav", e && *e ? e : g_save_dir);
    snprintf(bak, sizeof bak, "%s.before-takeover", sav);
    FILE *in = fopen(sav, "rb");
    if (!in) return true;
    FILE *out = fopen(bak, "wb");
    bool ok = out != NULL;
    static char buf[65536];
    for (size_t n; ok && (n = fread(buf, 1, sizeof buf, in)) > 0;) ok = fwrite(buf, 1, n, out) == n;
    ok = ok && !ferror(in);
    fclose(in);
    if (out && fclose(out)) ok = false;
    long n0 = 0, n1 = 0;
    uint32_t a = file_sum(sav, &n0), b = file_sum(bak, &n1);
    ok = ok && a == b && n0 == n1;
    LOG("[coopflags] take-over: my save copied to %s%s (save %ld bytes %08x, copy %ld bytes %08x)\n", bak, ok ? "" : " FAILED: nothing is taken", n0, a, n1, b);
    return ok;
}
static void take_over_tick(uint64_t frame) {
    static uint64_t since;
    if (!g_take_req) { since = 0; return; }
    if (!since) since = frame;
    if (in_event() || g_frames_in_play < 60 || !coop_sshd_partner_up()) {
        if (frame - since < 1800) return;
        g_take_result = COOP_TAKE_TIMEOUT, g_take_req = 0;
        coop_toast_push("Could not take over your partner's progress: try again when the scene is over");
        return;
    }
    int n = sshd_flags_take_over(&g_sync);
    g_take_result = n, g_take_req = 0;
    LOG("[coopflags] f%llu take-over: %d\n", (unsigned long long)frame, n);
    if (n > 0) coop_toast_push("Your story is now where your partner's is. Go through a door to see it");
    else if (n == SSHD_TAKE_NO_BACKUP) coop_toast_push("Nothing taken over: your save could not be backed up");
}
static void story_self_check(void) {  // once: the compiled-in milestone table against the game's own flag index (word, shift, 1 bit)
    uint64_t data, defs; unsigned nd, nw;
    if (!packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw)) return;
    int bad = 0, n = 0;
    for (int s = 0; s < SSHD_STORY_MAX_STEP; s++) {
        uint16_t ids[3]; uint8_t w[3], sh[3];
        int k = sshd_story_step_flags(s, ids, w, sh);
        for (int i = 0; i < k; i++, n++) {
            unsigned idx = ids[i] < nd ? rd8(defs + 2 * ids[i]) : 0xff, sm = ids[i] < nd ? rd8(defs + 2 * ids[i] + 1) : 0;
            if (idx != w[i] || (sm >> 4) != sh[i] || (sm & 15) != 0) { bad++; LOG("[coopflags] story steps: milestone #%u is word %u shift %u bits %u in the game, the table says word %u bit %u\n", ids[i], idx, sm >> 4, (sm & 15) + 1, w[i], sh[i]); }
        }
    }
    LOG("[coopflags] story steps: %d milestone flags checked against the game's flag index, %d differ%s\n", n, bad, bad ? " (steps read from a SAVE FILE would be wrong; the live step is not affected)" : "");
}
// ---- (test) a door with two players, every step started by what happened and not by a count, so a slow PC changes nothing but the duration:
// LARECOMP_COOP_DOORTEST=guest,<flag>,<signal file>,<picture folder>,<x>,<z>   picture (shut), write the signal, wait for the partner's flag, picture (open), then walk
// to x,z (A every second: an unlocked door is opened with it). =host,<flag>,<signal file>: sets the flag once the signal is there.
static int g_dt_state;
static uint32_t g_dt_buttons;
static int32_t g_dt_lx, g_dt_ly;
static float rdf(uint64_t a) { float f; uint32_t v = *(volatile uint32_t *)(uintptr_t)a; memcpy(&f, &v, 4); return f; }
void coop_door_test_input(uint64_t *btn, int32_t *lx, int32_t *ly) {
    if (g_dt_state != 3) return;
    *btn |= g_dt_buttons;
    *lx = g_dt_lx, *ly = g_dt_ly;
}
static void dt_shot(const char *dir, const char *tag) {
    LOG("[doortest] %s: dungeon words %04x %04x %04x %04x %04x %04x %04x %04x\n", tag, rd16(W_DUNGEON), rd16(W_DUNGEON + 2), rd16(W_DUNGEON + 4), rd16(W_DUNGEON + 6),
        rd16(W_DUNGEON + 8), rd16(W_DUNGEON + 10), rd16(W_DUNGEON + 12), rd16(W_DUNGEON + 14));  // (the small-key count lives in one of these)
    extern char g_window_shot_request[256];
    snprintf(g_window_shot_request, 256, "%s/%s.png", dir, tag);
}
// (test) LARECOMP_COOP_DOORWALK="<signal file>,x,z|<signal file>,x,z|...": leg by leg, once the signal file is there Link walks to x,z pressing A (a door on the way is opened);
// a leg also ends when the stage changes. A leg "@x,y,z" puts Link there once. A leg "?<signal file>" asks the partner for
// its state (as after a load). A leg "a<signal file>" presses A where Link stands (a chest in front of him, then its item message) until a scene has run and he is free again.
static void door_walk_tick(void) {
    static const char *spec;
    static int asked, walking;
    static uint64_t f, since;
    static float px, pz, heading;
    static char from[8];
    if (!asked) asked = 1, spec = getenv("LARECOMP_COOP_DOORWALK");
    uint64_t pl = rd64(PLAYER);
    if (!spec || !*spec || !pl) return;
    if (walking && memcmp(from, g_stage, 8)) { g_dt_state = 0, g_dt_buttons = 0, g_dt_lx = g_dt_ly = 0; }  // (the new stage: stand until the leg is closed below)
    if (g_frames_in_play < 60) return;
    char sig[300];
    float wx, wz;
    int used = 0;
    float to[3];
    if (*spec == '@' && sscanf(spec, "@%f,%f,%f%n", &to[0], &to[1], &to[2], &used) == 3) {
        if (g_frames_in_play < 150 || in_event()) return;
        extern void tg_move_link_near(const float to[3], float dist);
        tg_move_link_near(to, 0.0f);
        LOG("[doorwalk] put at %.0f %.0f %.0f\n", to[0], to[1], to[2]);
        spec = spec[used] == '|' ? spec + used + 1 : NULL;
        return;
    }
    if (*spec == '?' && sscanf(spec, "?%299[^|]%n", sig, &used) == 1) {   // (test) "?<signal file>": ask the partner for its state
        FILE *m = fopen(sig, "rb");
        if (!m) return;
        fclose(m);
        sshd_flags_request_resync(&g_sync, 2);
        LOG("[doorwalk] asked the partner for its state\n");
        spec = spec[used] == '|' ? spec + used + 1 : NULL;
        return;
    }
    if (*spec == 'a' && sscanf(spec, "a%299[^|]%n", sig, &used) == 1) {   // (test) "a<signal file>": press A until a scene is over
        static uint64_t n, quiet;
        static bool seen;
        if (!n) {
            FILE *m = fopen(sig, "rb");
            if (!m) return;
            fclose(m);
        }
        n++, quiet = in_event() ? 0 : quiet + 1, seen |= in_event();
        g_dt_state = 3, g_dt_lx = g_dt_ly = 0, g_dt_buttons = n % 45 < 4 ? 1u : 0u;
        if ((seen && quiet > 150) || n > 1800) {
            LOG("[doorwalk] leg over: pressing A done (%s)\n", !seen ? "no scene came" : quiet > 150 ? "Link is free" : "still in a scene");
            n = quiet = 0, seen = false, g_dt_state = 0, g_dt_buttons = 0;
            spec = spec[used] == '|' ? spec + used + 1 : NULL;
        }
        return;
    }
    int flag = 0;
    if (*spec == '!' && sscanf(spec, "!%d%n", &flag, &used) == 1) {   // (test) "!<n>": scene flag n set (a barred shutter on the way)
        or_bits(W_SCENE, (unsigned)flag, 1);
        if (rd64(M_SCENE)) wr8(rd64(M_SCENE) + 0x4c, 1);
        LOG("[doorwalk] scene flag %d set\n", flag);
        spec = spec[used] == '|' ? spec + used + 1 : NULL;
        return;
    }
    if (sscanf(spec, "%299[^,],%f,%f%n", sig, &wx, &wz, &used) < 3) { spec = NULL; return; }
    float x = rdf(pl + 0x144), z = rdf(pl + 0x14c);
    f++;
    if (!walking) {
        FILE *m = f % 15 ? NULL : fopen(sig, "rb");
        if (!m) return;
        fclose(m);
        walking = 1, since = f, px = x, pz = z, heading = 1.5707963f;
        memcpy(from, g_stage, 8);
        LOG("[doorwalk] at %.0f %.0f %.0f: walking to %.0f %.0f\n", x, rdf(pl + 0x148), z, wx, wz);
        if (getenv("LARECOMP_COOP_DOORSHOT")) {
            extern char g_window_shot_request[256];
            snprintf(g_window_shot_request, 256, "%s/walk_%llu.png", getenv("LARECOMP_COOP_DOORSHOT"), (unsigned long long)f);
        }
        return;
    }
    uint64_t t = f - since;
    float dx = x - px, dz = z - pz;
    if (t % 12 == 0) {
        if (dx * dx + dz * dz > 100.0f && !in_event()) heading += atan2f(-(wz - z), wx - x) - atan2f(-dz, dx);
        else if (!in_event() && t % 48 == 0) heading += 0.5f;
        px = x, pz = z;
    }
    g_dt_state = 3;
    g_dt_lx = in_event() ? 0 : (int32_t)(cosf(heading) * 32000), g_dt_ly = in_event() ? 0 : (int32_t)(sinf(heading) * 32000);
    static uint32_t held; held = in_event() ? held + 1 : 0;   // (A inside a scene only once it has lasted long: an item message that waits)
    g_dt_buttons = t % 45 < 4 && (!held || held > 450) ? 1u : 0u;
    if (t % 60 == 0) LOG("[doorwalk] Link at %.0f %.0f %.0f%s\n", x, rdf(pl + 0x148), z, in_event() ? " (in a scene)" : "");
    if (t > 900 || memcmp(from, g_stage, 8) || (!in_event() && (x - wx) * (x - wx) + (z - wz) * (z - wz) < 60.0f * 60.0f)) {
        LOG("[doorwalk] leg over: Link at %.0f %.0f %.0f (target %.0f %.0f)\n", x, rdf(pl + 0x148), z, wx, wz);
        walking = 0, g_dt_state = 0, g_dt_buttons = 0, g_dt_lx = g_dt_ly = 0;
        spec = spec[used] == '|' ? spec + used + 1 : NULL;
    }
}
static void door_test_tick(void) {
    static int on = -1, host, solo, flag, n;
    static char sig[300], dir[300];
    static float wx, wz, px, pz, heading;
    static uint64_t since, f;
    static time_t waiting, done_at;  // (every awaited signal has a limit in seconds; then the run ends with a line saying what never came)
    if (on < 0) {
        const char *e = getenv("LARECOMP_COOP_DOORTEST");
        char role[8] = "";
        on = e && sscanf(e, "%7[^,],%d,%299[^,],%299[^,],%f,%f", role, &flag, sig, dir, &wx, &wz) >= 3;
        host = on && !strcmp(role, "host");
        solo = on && !strcmp(role, "solo");  // one player, no partner: picture, then walk (the control run)
    }
    uint64_t pl = rd64(PLAYER);
    if (!on || !pl) return;
    if (host) {
        FILE *m;
        char gone[320];
        snprintf(gone, sizeof gone, "%s.done", sig);
        if (!waiting && g_frames_in_play >= 60) waiting = time(NULL);
        if (waiting && g_frames_in_play % 30 == 0) {
            if ((m = fopen(gone, "rb"))) { fclose(m); LOG("[doortest] the partner's test is over: ending\n"); exit(0); }
            if (!g_dt_state && time(NULL) - waiting > 60) { LOG("[doortest] TIMEOUT: no signal from the partner in 60 s: ending\n"); exit(3); }
            if (g_dt_state && time(NULL) - waiting > 180) { LOG("[doortest] TIMEOUT: the partner's test did not end in time: ending\n"); exit(3); }
        }
        if (!g_dt_state && g_frames_in_play >= 60 && !in_event() && g_frames_in_play % 30 == 0 && (m = fopen(sig, "rb"))) {
            fclose(m);
            or_bits(W_SCENE, (unsigned)flag, 1);
            if (rd64(M_SCENE)) wr8(rd64(M_SCENE) + 0x4c, 1);
            g_dt_state = 1;
            LOG("[doortest] the partner is waiting: scene flag #%d set in my game\n", flag);
        }
        return;
    }
    float x = rdf(pl + 0x144), y = rdf(pl + 0x148), z = rdf(pl + 0x14c);
    f++;
    if (g_dt_state == 1 && !solo && time(NULL) - waiting > 60) { LOG("[doortest] TIMEOUT: scene flag #%d never arrived from the partner in 60 s: ending\n", flag); exit(3); }
    if (g_dt_state == 4 && time(NULL) - done_at > 3) {
        char gone[320];
        snprintf(gone, sizeof gone, "%s.done", sig);
        FILE *m = fopen(gone, "wb");
        if (m) fclose(m);
        LOG("[doortest] over: ending\n");
        exit(0);
    }
    if (g_dt_state == 0 && g_frames_in_play >= 400 && !in_event()) {
        waiting = time(NULL);
        dt_shot(dir, "1_shut");
        FILE *m = fopen(sig, "wb");
        if (m) fclose(m);
        g_dt_state = 1;
        LOG("[doortest] in the stage at %.0f %.0f %.0f, scene flag #%d is %d: first picture\n", x, y, z, flag, (rd16(W_SCENE + 2 * (flag / 16)) >> (flag % 16)) & 1);
        uint64_t node = actor_list_head(pl);
        for (int i = 0; node && i < 4000; i++, node = rd64(node)) {
            uint64_t a = rd64(node + 16);
            if (!a) continue;
            float ax = rdf(a + 0x144), ay = rdf(a + 0x148), az = rdf(a + 0x14c);
            if ((ax - wx) * (ax - wx) + (az - wz) * (az - wz) < 400.0f * 400.0f) LOG("[doortest] near: profile %u at %.0f %.0f %.0f\n", rd16(a + 0x10), ax, ay, az);
        }
        if (solo) g_dt_state = 2, since = f;
    } else if (g_dt_state == 1 && g_dt_applied) {
        g_dt_state = 2, since = f;
        LOG("[doortest] the flag is here\n");
    } else if (g_dt_state == 2 && f - since >= 90) {
        dt_shot(dir, "2_after_flag");
        g_dt_state = 3, since = f, px = x, pz = z, heading = 1.5707963f;
        LOG("[doortest] picture after the flag; walking from %.0f %.0f to %.0f %.0f\n", x, z, wx, wz);
    } else if (g_dt_state == 3) {
        uint64_t t = f - since;
        float dx = x - px, dz = z - pz;
        if (t % 12 == 0) {  // steer by what the last stretch did (the stick is camera relative): turn the stick by the error
            if (dx * dx + dz * dz > 100.0f && !in_event()) heading += atan2f(-(wz - z), wx - x) - atan2f(-dz, dx);
            else if (!in_event() && t % 48 == 0) heading += 0.5f;
            px = x, pz = z;
        }
        g_dt_lx = in_event() ? 0 : (int32_t)(cosf(heading) * 32000), g_dt_ly = in_event() ? 0 : (int32_t)(sinf(heading) * 32000);
        g_dt_buttons = t % 45 < 4 ? 1u : 0u;  // A
        if (t % 45 == 30) { char tag[32]; snprintf(tag, sizeof tag, "3_walk_%02d", ++n); dt_shot(dir, tag); LOG("[doortest] %s: Link at %.0f %.0f %.0f%s\n", tag, x, y, z, in_event() ? " (in a scene)" : ""); }
        if (t > 900 || (x - wx) * (x - wx) + (z - wz) * (z - wz) < 40.0f * 40.0f) {
            g_dt_state = 4, done_at = time(NULL);
            dt_shot(dir, "4_end");
            LOG("[doortest] done: Link at %.0f %.0f %.0f (target %.0f %.0f)\n", x, y, z, wx, wz);
        }
    }
}

// "Join <partner> here": the partner's world has arrived; reload on it once nothing is going on. A scene that never ends (the two Zeldas at the Loftwing's cage)
// or a stage that never settles must not hold the way out shut: the player asked for it, so after 30 s it reloads anyway (the reload throws the whole game away).
#define A_FILEMGR (MAIN_BASE + 0x2bf9cc0ull)   // FileMgr *: the live save file at +0x10, the selected file (u8) at +0xccf0 (runtime/hle/autoload.c)
// A partner is joining: give them what a save would write now. Taken after 30 calm frames (no event, Link in play); the game's own save file is not touched.
static void live_state_tick(uint64_t frame) {
    static uint64_t busy_at;
    static uint8_t data[SSHD_SAVE_SLOT_DATA];
    {   // a new game until its first save: a partner's "Join" is held, calm or not (sshd_world_net.h)
        static uint8_t place[0x531C + 8];
        uint64_t f = rd64(A_FILEMGR);
        if (f) {   // (every frame, so that a request never meets a stale answer)
            for (int i = 0; i < 8; i++) place[0x531C + i] = rd8(f + 0x10 + 0x531c + i);
            coop_world_live_opening(sshd_world_in_opening(place));
        }
    }
    if (!busy_at || in_event() || g_frames_in_play < 60) busy_at = frame;
    if (!coop_world_live_wanted() || frame - busy_at < 30) return;
    uint64_t fm = rd64(A_FILEMGR);
    int slot = fm ? rd8(fm + 0xccf0) : -1;
    if (slot < 0 || slot > 2) return;
    commit_flags();
    for (unsigned i = 0; i < sizeof data; i++) data[i] = rd8(fm + 0x10 + i);
    coop_world_offer_live(data, slot);
    // Whether the file's place follows a stage change that no save saw is not known yet: both are said, so a run shows it.
    LOG("[coopflags] live file: place %.31s room %u entrance %u | I am in %.31s room %u entrance %u\n", (const char *)(data + 0x531c), data[0x5308], data[0x53a8],
        (const char *)(uintptr_t)(MAIN_BASE + 0x2bf98d8ull), rd8(MAIN_BASE + 0x2bf98d8ull + 0x22), rd8(MAIN_BASE + 0x2bf98d8ull + 0x24));
    CLOG("[coopflags] f%llu the partner is joining: handed over the state being played (file %d, step %d)\n", (unsigned long long)frame, slot + 1, sshd_flags_story_update(&g_sync));
}
// (test / rescue) LARECOMP_COOP_DUMP_LIVE=<frames in play>:<file>: once, at a calm moment after so many frames with Link, write what a save would write now (the
// SSHD_SAVE_SLOT_DATA bytes of the live file) to that file. The game's own save is not touched. It can be put into a copy of a wiiking2.sav.
static void dump_live_tick(uint64_t frame) {
    static long at = -2;
    static char path[600];
    if (at == -2) { const char *e = getenv("LARECOMP_COOP_DUMP_LIVE"); at = -1; if (e && sscanf(e, "%ld:%599[^\n]", &at, path) != 2) at = -1; }
    if (at < 0 || (long)g_frames_in_play < at || in_event() || g_n_pg || g_sync.n_repq) return;
    uint64_t fm = rd64(A_FILEMGR);
    static uint8_t data[SSHD_SAVE_SLOT_DATA];
    at = -1;
    if (!fm) return;
    commit_flags();
    for (unsigned i = 0; i < sizeof data; i++) data[i] = rd8(fm + 0x10 + i);
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(data, 1, sizeof data, f) == sizeof data;
    if (f) fclose(f);
    LOG("[coopflags] f%llu live file %u %s %s\n", (unsigned long long)frame, rd8(fm + 0xccf0), ok ? "written to" : "could NOT be written to", path);
}
static void join_game_tick(uint64_t frame) {
    static uint64_t join_at = ~0ull, ready_since, busy_at;
    static bool join_env;
    static int last_state;
    if (!join_env) { join_env = true; const char *e = getenv("LARECOMP_COOP_JOIN_AT"); if (e && *e) join_at = (uint64_t)atoll(e); }   // (test: ask at this presented frame, once)
    if (frame >= join_at && coop_sshd_partner_up()) { join_at = ~0ull; LOG("[coopflags] f%llu TEST: asking to join the partner (my step %d, partner %d, %d held)\n", (unsigned long long)frame, g_sync.step, g_sync.partner_step, sshd_flags_story_held(&g_sync)); coop_world_join_request(); }
    {   // (test) LARECOMP_COOP_REBOOT_TEST=<frames in play>:<times>: reboot the game in this process as Join does, that many times, each after so many frames with Link (no partner needed)
        static long after = -1, left;
        static bool asked;
        if (after < 0) { const char *e = getenv("LARECOMP_COOP_REBOOT_TEST"); after = 0; if (e && sscanf(e, "%ld:%ld", &after, &left) != 2) after = 0; }
        if ((long)g_frames_in_play < after) asked = false;
        else if (after > 0 && left > 0 && !asked && !in_event()) { asked = true, left--; LOG("[coopflags] f%llu TEST: reboot as Join does (%ld more after this one)\n", (unsigned long long)frame, left); rt_request_reboot(RT_REBOOT_GAME); }
    }
    char why[160];
    int state = coop_world_join_state(why, sizeof why);
    if (state == COOP_JOIN_FAILED && last_state != COOP_JOIN_FAILED) coop_toast_push(why);
    last_state = state;
    if (state != COOP_JOIN_READY) { ready_since = 0; return; }
    if (!ready_since) ready_since = busy_at = frame;
    if (in_event() || g_frames_in_play < 60) busy_at = frame;
    if (frame - busy_at < 30 && frame - ready_since < 1800) return;
    LOG("[coopflags] f%llu joining the partner: %s: the reload starts now\n", (unsigned long long)frame, frame - busy_at >= 30 ? "calm (no event, Link in play)" : "no calm moment in 30 s");
    if (coop_world_join_commit(sshd_flags_story_gated(&g_sync) ? sshd_flags_story_update(&g_sync) : -1)) sshd_flags_story_forget(&g_sync);
}
static void repair_tick(uint64_t frame, bool calm) {   // (the rules: in story_steps_tick, where it is called; also from solo_tick)
    if (g_sync.n_repq && !in_event() && g_frames_in_play >= 120 && calm && g_n_pg == 0 && frame % 30 == 0) {
        uint64_t pouch = SAVE_RUPEES - 0xa5e + 0x7c0;
        int free_places = 0;
        for (int i = 0; i < 4; i++) free_places += *(volatile uint32_t *)(uintptr_t)(pouch + 4ull * i) == 0;
        bool have_pouch = item_value(112) != 0xffff && item_value(112) > 0 && story_value(SSHD_STORY_POUCH_UNLOCKED) > 0 && (gcall(A_CHECKFLAG, 112, 0, 0) & 0xffff);
        SshdReward r = {0};
        int rc = sshd_flags_repair_next(&g_sync, have_pouch, free_places, &r);
        static int said;
        const char *nm = r.item == 116 ? "the Wooden Shield" : r.item == 153 ? "a Bottle" : r.item == 125 ? "the Hylian Shield" : r.item == 100 ? "the Heart Medal" : "a quest reward";
        char msg[96];
        if (rc == 1) {
            LOG("[coopflags] f%llu repair: story #%u is set here and item %u never came: giving %s now (pouch: %d of the first 4 places free)\n", (unsigned long long)frame, r.story_flag, r.item, nm, free_places);
            h_grant(NULL, r.item, r.count);
            snprintf(msg, sizeof msg, "You get %s: your partner earned it for both of you", nm);
            coop_toast_push(msg);
            said = 0;
        } else if (rc != said && rc < 0) {
            said = rc;
            if (rc == -2) { snprintf(msg, sizeof msg, "Your pouch is full: free a place to get %s", nm); coop_toast_push(msg); }
            LOG("[coopflags] f%llu repair waits: %s for item %u (story #%u)\n", (unsigned long long)frame, rc == -1 ? "no Adventure Pouch yet" : "no free place in the pouch", r.item, r.story_flag);
        }
    }
}
static void story_steps_tick(uint64_t frame) {
    if (!sshd_flags_story_gated(&g_sync)) return;
    static bool checked;
    if (!checked) { checked = true; story_self_check(); LOG("[coopflags] story steps on: the partner's main-story flags wait until my own game has passed them; no story value goes backwards (LARECOMP_COOP_STORY_HOLD=0 = the old rules)\n"); }
    static int last_step = -2, last_rel = 0;
    static uint64_t last_line, rel_since;
    int step = sshd_flags_story_update(&g_sync);
    // the held flags I have passed: only when no scene runs and Link has been in play for a moment (never in the middle of a scene)
    if (in_event() || g_frames_in_play < 60) rel_since = frame;
    else if (frame - rel_since >= 30) sshd_flags_story_release(&g_sync);
    // ... and the stage flags of a partner who is ahead that a door here reads (a room that loaded after they arrived), or that my step has reached
    if (!in_event() && g_frames_in_play >= 30 && frame % 15 == 0) sshd_flags_ahead_release(&g_sync);
    static uint32_t told;  // a door here that the partner opened and my story keeps shut: said on screen, not left silent
    if (told != g_sync.door_gated) {
        told = g_sync.door_gated;
        coop_toast_push("Your partner is further in the story: that door stays shut for you");
    }
    int rel = g_sync.adv == SSHD_ADV_OTHER ? 0 : sshd_flags_story_partner_ahead(&g_sync), held = sshd_flags_story_held(&g_sync);
    if (step != last_step || frame - last_line >= 3600) {
        if (step != last_step || held || rel)
            LOG("[coopflags] f%llu story step %d (next: %s), partner %d, %d of its story flags held, %u held in all, %u released, %u lowerings refused, %u stage flags of a partner ahead dropped\n", (unsigned long long)frame, step,
                sshd_story_step_name(step), g_sync.partner_step, held, g_sync.story_held, g_sync.story_released, g_sync.back_refused, g_sync.ahead_dropped);
        last_step = step, last_line = frame;
    }
    // Quest rewards whose "given" flag is set here but whose item never came (sshd_flags_repair_next): one at a time, at a calm moment, the pouch first.
    // The pouch: the live file's 8 slots at +0x7c0 (u32 each: item id in the low 16 bits, 0 = empty; seen in the players' saves: 0x00100074 = Wooden Shield); the first
    // 4 are there from the start, so a free place = an empty one among those (a player with more pockets and only those free waits: said in the notice).
    repair_tick(frame, frame - rel_since >= 30);
    {   // (test) LARECOMP_COOP_STORY_EXIT_AT=<frame>: this instance ends at that presented frame (a run stopped by frame)
        static long exit_at = -2;
        if (exit_at == -2) { const char *e = getenv("LARECOMP_COOP_STORY_EXIT_AT"); exit_at = e && *e ? atol(e) : -1; }
        if (exit_at > 0 && (long)frame >= exit_at) {
            LOG("[coopflags] f%llu TEST end: story step %d, partner %d, %d held, %u held in all, %u released, %u lowerings refused, %u stage flags dropped; #217=%u #39=%u #40=%u #32=%u #27=%u\n", (unsigned long long)frame, step,
                g_sync.partner_step, sshd_flags_story_held(&g_sync), g_sync.story_held, g_sync.story_released, g_sync.back_refused, g_sync.ahead_dropped, story_value(217), story_value(39), story_value(40), story_value(32), story_value(27));
            fflush(stderr);
            _exit(0);
        }
    }
    // The notice, to both, when one falls behind (and again every 5 minutes while it lasts, outside scenes). A toast is one line for 5 s, so it comes as two:
    // what is the matter, then in plain words how to catch up and where the menu entry is. A player never has to play a step to get out of "behind":
    // the Join entry brings the partner's milestones by a reload.
    static uint64_t last_note, second_at;
    static char second[96];
    if (second_at && frame >= second_at) { second_at = 0; coop_toast_push(second); LOG("[coopflags] f%llu notice: %s\n", (unsigned long long)frame, second); }
    if (rel != last_rel || (rel && frame - last_note >= 18000 && !in_event())) {
        if (rel) {
            CoopSshdView v;
            char who[24] = "Partner", msg[96];
            if (coop_sshd_view(&v)) { char lb[32]; coop_sshd_partner_label(&v, lb, sizeof lb); snprintf(who, sizeof who, "%.20s", lb); }
            if (rel > 0) {
                snprintf(msg, sizeof msg, "%s is further in the story than you", who);
                snprintf(second, sizeof second, "To catch up: menu (VR: hold left X), Multiplayer, Join %s here. Or play on", who);
            } else {
                snprintf(msg, sizeof msg, "%s is behind you in the story", who);
                snprintf(second, sizeof second, "%s can catch up in their menu: Multiplayer, Join ... here", who);
            }
            coop_toast_push(msg);
            second_at = frame + 330;
            LOG("[coopflags] f%llu notice: %s\n", (unsigned long long)frame, msg);
        }
        last_rel = rel, last_note = frame;
    }
}
// Any thread: +1 the partner is ahead of me in the story, -1 behind, 0 level / not known; *held = how many of its story flags wait here (may be NULL).
int coop_flags_story_state(int *held, int *my_step, int *partner_step) {
    if (held) *held = g_on ? sshd_flags_story_held(&g_sync) : 0;
    if (my_step) *my_step = g_on ? g_sync.step : -1;
    if (partner_step) *partner_step = g_on ? g_sync.partner_step : -1;
    return g_on ? sshd_flags_story_partner_ahead(&g_sync) : 0;
}

// Any thread (a menu / a console command): apply (true) or throw away (false) the clears the brake is holding. Done on the game thread's next tick.
void coop_flags_confirm_held(bool apply) { g_confirm_req = apply ? 1 : 2; }

// ---- one adventure or two (sshd/coop/sshd_flags.h): the marks live in the save FOLDER, beside the game's save, never in it
#define ADV_TEXT 4096
static volatile int g_adv_req;
static void adv_path(char *out, size_t cap, const char *root) { const char *e = getenv("LARECOMP_SAVE_DIR"); snprintf(out, cap, "%s/coop_adventure.txt", root ? root : e && *e ? e : g_save_dir); }
static void adv_read(char *text, const char *root) {
    char path[1200];
    adv_path(path, sizeof path, root);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(text, 1, ADV_TEXT - 1, f) : 0;
    text[n] = 0;
    if (f) fclose(f);
}
static void adv_write(const char *text, const char *root) {
    char path[1200];
    adv_path(path, sizeof path, root);
    FILE *f = fopen(path, "wb");
    if (!f || fputs(text, f) < 0) LOG("[coopflags] the adventure mark could not be written to %s\n", path);
    if (f) fclose(f);
}
static uint64_t g_adv_kept_mark, g_adv_kept_second;   // what of adv_tick belongs to one boot (cleared by coop_flags_reset)
static int g_adv_kept_step = -2, g_adv_last;
static bool g_adv_said;
static bool adv_file_id(SshdFileId *id, bool *fresh) {
    uint64_t fm = rd64(A_FILEMGR);
    // Said aloud either way: a range check here once refused the pointer without a word, so the mark never ran in the game (two-instance run).
    static uint64_t said = 1;
    if (fm != said) {
        said = fm;
        LOG("[coopflags] FileMgr %#llx (guest range %#llx..%#llx, low bits %u)%s\n", (unsigned long long)fm, (unsigned long long)GUEST_LO, (unsigned long long)GUEST_HI, (unsigned)(fm & 7),
            fm ? "" : ": REFUSED, which adventure this is cannot be said");
    }
    if (!fm) return false;
    uint64_t save = fm + 0x10;
    memset(id, 0, sizeof *id);
    id->slot = rd8(fm + 0xccf0);
    id->playtime = (int64_t)rd64(save);
    for (int i = 0; i < 16; i++) id->name[i] = rd8(save + 0x8d4 + i);
    id->step = sshd_flags_story_update(&g_sync);
    *fresh = rd8(save + 0x53ad) != 0;
    return true;
}
// my game file is in play (or was just loaded): tell the partner which adventure it is
static void adv_identify(void) {
    SshdFileId id;
    bool fresh;
    if (!adv_file_id(&id, &fresh)) return;
    char text[ADV_TEXT];
    adv_read(text, NULL);
    if (fresh && id.step <= 0 && !strstr(text, "carry ")) sshd_adv_forget(text, id.slot), adv_write(text, NULL);   // a new game was started in this file: it is not the old one
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    uint64_t nonce = ((uint64_t)t.tv_sec << 20 ^ (uint64_t)t.tv_nsec) * 0x9E3779B97F4A7C15ull ^ coop_world_device_id();
    uint64_t mark = sshd_adv_lookup(text, &id);
    LOG("[coopflags] my file: slot %d, step %d, adventure mark %s\n", id.slot, id.step, mark ? "known" : "none yet");
    sshd_flags_adv_identity(&g_sync, mark, nonce);
}
static void adv_tick(uint64_t frame) {
    {   // (test) LARECOMP_COOP_ADV_CONFIRM_AT=<presented frame>: choose "This is our shared adventure" once, from that frame on, when the two are different ones
        static long at = -2;
        if (at == -2) { const char *e = getenv("LARECOMP_COOP_ADV_CONFIRM_AT"); at = e && *e ? atol(e) : -1; }
        if (at > 0 && (long)frame >= at && g_sync.adv == SSHD_ADV_OTHER && !g_sync.adv_my_ok) at = -1, g_adv_req = 1;
    }
    if (g_adv_req) {
        g_adv_req = 0;
        bool ok = sshd_flags_adv_confirm(&g_sync);
        LOG("[coopflags] f%llu \"our shared adventure\": %s\n", (unsigned long long)frame, !ok ? "not done (the backup failed, or nothing to confirm)" : g_sync.adv == SSHD_ADV_SAME ? "agreed by both" : "waiting for the partner");
        if (!ok) coop_toast_push("Not marked as shared: your save could not be backed up");
    }
    if (g_sync.adv == SSHD_ADV_SAME && g_sync.adv_mark && (g_sync.adv_mark != g_adv_kept_mark || g_sync.step != g_adv_kept_step || g_adv_last != SSHD_ADV_SAME)) {
        SshdFileId id;
        bool fresh;
        if (adv_file_id(&id, &fresh)) {
            char text[ADV_TEXT];
            adv_read(text, NULL);
            if (sshd_adv_store(text, sizeof text, &id, g_sync.adv_mark)) adv_write(text, NULL);
            g_adv_kept_mark = g_sync.adv_mark, g_adv_kept_step = g_sync.step;
        }
    }
    g_adv_last = g_sync.adv;
    if (g_sync.adv == SSHD_ADV_OTHER && !g_adv_said && !in_event() && g_frames_in_play >= 60) {   // said once, in two lines of 5 s (the menu keeps saying it)
        g_adv_said = true, g_adv_kept_second = frame + 330;
        coop_toast_push("You are in different adventures: progress is not shared");
    }
    if (g_adv_kept_second && frame >= g_adv_kept_second) g_adv_kept_second = 0, coop_toast_push("Menu > Multiplayer > Join to play together");
}
int coop_flags_adventure(void) { return !g_on || g_sync.adv != SSHD_ADV_OTHER ? 0 : g_sync.adv_my_ok ? 2 : 1; }
void coop_flags_adv_confirm(void) { g_adv_req = 1; }
// game thread, from "Join" just before the reload: the file that comes is the partner's adventure
void coop_flags_adv_carry(const char *save_root) {
    if (!g_on || !g_sync.adv_peer_mark) return;
    char text[ADV_TEXT];
    adv_read(text, save_root);
    if (sshd_adv_carry(text, sizeof text, g_sync.adv_peer_mark)) adv_write(text, save_root);
}

// ---- what the menu's "Sharing" line says: why nothing is shared or applied right now
static const char *volatile g_share = "off";
static volatile uint64_t g_share_ms;
static void share(const char *why) { g_share = why, g_share_ms = h_now_ms(NULL); }
const char *coop_flags_sharing_status(void) {
    if (g_on && h_now_ms(NULL) - g_share_ms > 2000) return "waiting: the game is loading or paused";
    return g_share;
}
// a reboot in the same process (Join, back to the title): the game's memory is new, so is what was seen in it. Without this the game after a Join still thought the
// partner had been told everything (g_was_up) and sent neither its state nor its key items on the new connection.
// ---- the shared adventure, kept for playing alone (sshd/docs/coop-world-save.md, "Playing alone for a while"). Together: what the partner owns is noted in
// <save folder>/coop_shared/items.txt with the story step it had then. Alone (co-op off, or on but the partner is away): what the story here counts as given and this
// save never got is handed out from that note, by the same rules as on a connection. It must not run only while connected: the guest's own save, played
// alone, then had no Adventure Pouch and no shield although her story was past both.
static int16_t g_keep_step[SSHD_KEEP_ITEMS];
static uint64_t g_keep_mark;      // the adventure of the note in memory (0 = none)
static bool g_solo;               // co-op is off, and there is a note
static uint64_t g_solo_frame;
static int g_solo_step = -2;
static const char *keep_root(void) { const char *e = getenv("LARECOMP_SAVE_DIR"); return e && *e ? e : g_save_dir; }
uint64_t coop_flags_shared_mark(void) { return g_on && g_sync.adv == SSHD_ADV_SAME ? g_sync.adv_mark : 0; }
static void keep_items_tick(uint64_t frame) {
    if (frame % 60 || g_title || g_sync.adv != SSHD_ADV_SAME || !g_sync.adv_mark || g_sync.partner_step < 0) return;
    bool changed = false;
    if (g_keep_mark != g_sync.adv_mark) {
        uint64_t m = 0;
        if (!sshd_keep_items_read(keep_root(), &m, g_keep_step) || m != g_sync.adv_mark) for (int i = 0; i < SSHD_KEEP_ITEMS; i++) g_keep_step[i] = -1;
        g_keep_mark = g_sync.adv_mark;
    }
    int n = 0;
    for (int i = 0; i < SSHD_KEEP_ITEMS; i++) {
        if ((g_sync.partner_items[i >> 3] >> (i & 7) & 1) && (g_keep_step[i] < 0 || g_keep_step[i] > g_sync.partner_step)) g_keep_step[i] = (int16_t)g_sync.partner_step, changed = true;
        n += g_keep_step[i] >= 0;
    }
    if (changed) LOG("[coopflags] shared items noted for playing alone: %d (%s)\n", n, sshd_keep_items_write(keep_root(), g_keep_mark, g_keep_step) ? "saved" : "COULD NOT be written");
}
// The game file in play belongs to the noted adventure: give what is missing. Asked again at each new story step and after each load.
static void solo_items(uint64_t frame) {
    int step = sshd_flags_story_update(&g_sync);
    if (step < 0 || step == g_solo_step || g_n_pg || g_sync.n_repq) return;
    g_solo_step = step;
    SshdFileId id;
    bool fresh;
    char text[ADV_TEXT];
    if (!adv_file_id(&id, &fresh)) return;
    adv_read(text, NULL);
    bool ours = sshd_adv_lookup(text, &id) == g_keep_mark;
    if (ours && sshd_adv_store(text, sizeof text, &id, g_keep_mark)) adv_write(text, NULL);   // (still our adventure when I have played on alone: the next Join knows it)
    int n = ours ? sshd_flags_solo_items(&g_sync, g_keep_step, SSHD_KEEP_ITEMS) : 0;
    LOG("[coopflags] f%llu playing alone, story step %d: %s, %d missing shared items to give\n", (unsigned long long)frame, step, ours ? "the shared adventure" : "another game than the shared one", n);
}
static void solo_init(void) {   // (co-op is off)
    if (!sshd_keep_items_read(keep_root(), &g_keep_mark, g_keep_step)) { g_keep_mark = 0; return; }
    SshdFlagHooks h = {h_apply, h_grant, h_wallet, h_in_stage, NULL, NULL, h_now_ms, h_log, h_my_story, h_my_item, h_reward_note, h_backup, h_door_reads, h_wallet_max};
    sshd_flags_init(&g_sync, &h, true);
    rewards_load();
    load_tables();
    g_solo = true;
    LOG("[coopflags] playing alone in a save with a shared adventure: missing shared items are given from the note\n");
}
static void solo_tick(uint64_t frame) {
    uint64_t pl = rd64(PLAYER);
    char st[8];
    int8_t room, layer;
    if (!pl || rd64(pl) != PLAYER_VTABLE || !rd64(M_STORY) || !rd64(M_ITEM) || !rd64(M_SCENE) || !coop_sshd_live_stage(st, &room, &layer) || sshd_flags_menu_stage(st)) { g_frames_in_play = 0; return; }
    if (pl != g_player) g_player = pl, g_frames_in_play = 0, g_solo_step = -2, sshd_flags_story_loaded(&g_sync);   // (a file was loaded)
    if (memcmp(st, g_stage, 8)) memcpy(g_stage, st, 8), g_frames_in_play = 0;
    if (++g_frames_in_play < 120) return;
    if (in_event()) g_solo_frame = frame;
    if (frame - g_solo_frame < 30) return;
    if (frame % 30 == 0) solo_items(frame);
    repair_tick(frame, true);
    grants_tick(frame);
    dump_live_tick(frame);
}
void coop_flags_adv_carry_mark(const char *save_root, uint64_t mark) {
    char text[ADV_TEXT];
    adv_read(text, save_root);
    if (sshd_adv_carry(text, sizeof text, mark)) adv_write(text, save_root);
}

RT_ON_RESET(coop_flags_reset) {
    g_solo_step = -2, g_solo_frame = 0;
    share_reset(), g_shr_mark = 0;
    g_have_snap = g_title = g_recreated = g_was_up = false;
    g_player = 0, g_frames_in_play = 0, g_last_frame = ~0ull, g_load_frame = ~0ull;
    g_item_change_frame = g_tbox_change_frame = g_partner_wallet_frame = ~0ull;
    g_n_pg = g_n_rel = 0, g_full_retry = 0;
    g_adv_kept_mark = g_adv_kept_second = 0, g_adv_kept_step = -2, g_adv_last = 0, g_adv_said = false;   // ("different adventures" is said again in the new boot)
    g_ev_since = 0;                                                                                     // (counted in frames with Link, which start again)
    g_snapjob.scene = g_snapjob.enemy = false;
    g_take_req = 0, g_take_result = COOP_TAKE_IDLE;
    pthread_mutex_lock(&g_rx_lock);
    g_rx.head = g_rx.n = 0;
    pthread_mutex_unlock(&g_rx_lock);
    if (g_on || g_solo) {
        sshd_flags_reset_session(&g_sync);
    }
}
void coop_flags_tick(Cpu *c) {
    if (!g_init) {
        if (!coop_sshd_ready() && !getenv("LARECOMP_COOP_FLAGS")) return;  // (wait until the co-op settings are read)
        init();
    }
    if ((!g_on && !g_solo) || !g_is_skyward_100) return;
    uint64_t frame = renderer_present_count();
    if (frame == g_last_frame) return;
    g_last_frame = frame;
    g_cpu = c;
    if (!g_on) { solo_tick(frame); return; }
    uint64_t pl = rd64(PLAYER);
    if (!pl || rd64(pl) != PLAYER_VTABLE || !rd64(M_STORY) || !rd64(M_ITEM) || !rd64(M_SCENE)) {  // no Link / no managers: a title screen, a load
        if (g_have_snap) CLOG("[coopflags] f%llu Link or the flag managers are gone: watching restarts when he is back\n", (unsigned long long)frame);
        g_have_snap = false, g_frames_in_play = 0;
        share("waiting: no game in play (loading or game over)");
        return;
    }
    char st[8];
    int8_t room, layer;
    if (!coop_sshd_live_stage(st, &room, &layer)) { share("OFF: the stage name cannot be read"); return; }
    if (sshd_flags_menu_stage(st)) {  // F405: the title screen and the file select (what the game does there is loading, not play). The other F4 stages are the Sealed Grounds: play
        if (g_have_snap) CLOG("[coopflags] f%llu in the menus (%.8s): not watching\n", (unsigned long long)frame, st);
        g_have_snap = false, g_frames_in_play = 0;
        sshd_flags_adv_none(&g_sync);
        share("waiting: the title screen / file select");
        return;
    }
    if (frame % 20 == 0) heart_container_marks(pl, st);
    if (g_frames_in_play >= 20 || g_sync.fight) fight_watch(pl, st, frame);
    if (pl != g_player) {  // another Link object: a file was loaded or the game restarted: watch again from a fresh baseline
        if (g_have_snap) CLOG("[coopflags] f%llu Link was re-created: new baseline\n", (unsigned long long)frame);
        sshd_flags_story_loaded(&g_sync);
        g_solo_step = -2;
        share_reset();
        if (g_have_snap) g_recreated = true;
        g_title = false;
        g_player = pl;
        g_have_snap = false;
        door_swing_reset();
    }
    if (!g_have_snap) {  // first frame with Link: take the baseline, nothing is reported for what already is
        memcpy(g_stage, st, 8);
        take_snapshot();
        g_have_snap = true, g_frames_in_play = 0;
        uint64_t data, defs; unsigned nd = 0, nw = 0, ni = 0;
        packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw);
        packed_ok(rd64(M_ITEM), &data, &defs, &ni, &nw);
        int sc = 0; for (unsigned i = 0; i < nd; i++) sc += g_snap.story[i] != 0;
        if (!g_recreated && sc == 0) g_title = true;
        LOG("[coopflags] f%llu baseline in %.8s: story %u flags (%d set), item %u flags, rupees %u (item flag 501 reads %d)\n", (unsigned long long)frame, g_stage, nd, sc, ni, rd16(SAVE_RUPEES), wallet_now());
        sshd_flags_stage_changed(&g_sync, g_stage);
        // A new Link = a loaded file or the title screen (0 rupees): a starting point, never money earned or spent. Polled here, every load would send the
        // whole wallet to the partner (196 + 196 = 392 in the two-device run), and going back to the title would have taken it away.
        sshd_flags_wallet_reset(&g_sync, (uint32_t)(wallet_now() >= 0 ? wallet_now() : rd16(SAVE_RUPEES)));
        return;
    }
    if (memcmp(st, g_stage, 8)) {  // a stage load swapped the scene / chest / dungeon working sets: new baseline for them, then the queued flags for this stage
        CLOG("[coopflags] f%llu stage %.8s -> %.8s\n", (unsigned long long)frame, g_stage, st);
        memcpy(g_stage, st, 8);
        g_frames_in_play = 0;
        door_swing_reset();
        g_n_heart = 0;
        g_title = false;
        g_snapjob.scene = false;  // (its words belong to the old stage)
        return;  // (the sets are re-read a few frames later, when the load has settled)
    }
    // What I do while the stage is still settling (the first 20 frames) was absorbed by the baseline and never reached the partner. The sets as they are 2 frames in are
    // the entry state; what is set on top of it by frame 20 is play.
    static uint16_t entry_sc[12], entry_tb[2], entry_dg[8];
    ++g_frames_in_play;
    if (g_frames_in_play == 2) {
        snapshot_stage_sets();
        memcpy(entry_sc, g_snap.scene, sizeof entry_sc), memcpy(entry_tb, g_snap.tbox, sizeof entry_tb), memcpy(entry_dg, g_snap.dungeon, sizeof entry_dg);
    }
    if (g_frames_in_play == 20) {
        snapshot_stage_sets();
        {
            uint16_t id[SSHD_ENTRY_MAX];
            if (sshd_flags_entry_diff(entry_tb, g_snap.tbox, 2, id)) g_tbox_change_frame = frame;   // (so that a chest's own scene mark is learned, not shared)
            int k = sshd_flags_entry_diff(entry_sc, g_snap.scene, 12, id);
            for (int i = 0; i < k; i++) report(frame, SSHD_FS_SCENE, id[i], 0, 1);
            k = sshd_flags_entry_diff(entry_dg, g_snap.dungeon, 8, id);
            for (int i = 0; i < k; i++) report(frame, SSHD_FS_DUNGEON, id[i], 0, 1);
            sshd_flags_flush(&g_sync);
        }
        int n = sshd_flags_stage_changed(&g_sync, g_stage);
        g_snapjob.scene = false;
        if (g_was_up) snap_start(true, false);  // (a resync of my new stage: the partner takes it only when it is in the same stage)
        // ... and the partner's state of this stage for me. A scene snapshot is only taken by a receiver that is in that stage, so what the partner sent while I was
        // on the title screen or in another stage (the answer to the resync asked at the load) was dropped: a player who came in after the partner had cleared a
        // mini-boss room never got "room cleared". Asked again here, now that I am in the stage.
        static uint64_t last_arrival_resync;
        if (g_was_up && h_now_ms(NULL) - last_arrival_resync > 5000) {
            last_arrival_resync = h_now_ms(NULL);
            LOG("[coopflags] f%llu in %.8s: asking the partner for its state of this stage\n", (unsigned long long)frame, g_stage);
            sshd_flags_request_resync(&g_sync, 2);
        }
        if (n) CLOG("[coopflags] f%llu applied %d queued flags for %.8s\n", (unsigned long long)frame, n, g_stage);
    }

    if (!g_title && g_frames_in_play >= 2 && !g_sync.adv_have && !g_log_only && !g_loop) adv_identify();
    keys_tick(frame);
    // the bosses that stay per player: the partner's win waits for mine unless the player chose to go on (Settings > Multiplayer; LARECOMP_COOP_BOSS_WAIT=0)
    {
        const char *w = getenv("LARECOMP_COOP_BOSS_WAIT");
        sshd_flags_boss_wait(&g_sync, w ? *w != '0' : g_settings.coop_boss_wait);
        static uint32_t told;
        if (g_sync.boss_held && !told) coop_toast_push("Partner beat a boss you still have to fight: yours waits for you");
        told = g_sync.boss_held;
    }
    // 1. the partner's events
    for (;;) {
        uint16_t type = 0, len = 0;
        uint8_t d[SSHD_INBOX_DATA];
        pthread_mutex_lock(&g_rx_lock);
        bool have = sshd_flags_inbox_take(&g_rx, &type, d, &len);
        pthread_mutex_unlock(&g_rx_lock);
        if (!have) break;
        if (type == SSHD_EV_OWNED && g_title) continue;   // (the title screen's Link owns nothing: the list comes again with the resync my loaded file asks for)
        if (type == SSHD_EV_PURSE && !g_title) sshd_flags_wallet_poll(&g_sync, (uint32_t)(wallet_now() >= 0 ? wallet_now() : rd16(SAVE_RUPEES)));  // (what I just picked up goes out first)
        if (type >= SSHD_EV_HOLD && type <= SSHD_EV_BUYACK) { if (!g_title) share_receive(type, d, len); continue; }
        if (type == SSHD_EV_KEYS) { keys_receive(d, len); continue; }
        if (type == SSHD_EV_DOORSWING) { door_swing_receive(d, len); continue; }
        if (type == SSHD_EV_RESYNC) g_keys_send = true;
        if (!sshd_flags_on_event(&g_sync, type, d, len)) CLOG("[coopflags] event %u (%u bytes) rejected\n", type, len);
        if (type == SSHD_EV_WALLET || type == SSHD_EV_PURSE) sshd_flags_wallet_reset(&g_sync, (uint32_t)(wallet_now() >= 0 ? wallet_now() : rd16(SAVE_RUPEES)));  // (a clamp / a late commit must not echo back)
    }
    // test: pretend the partner set a story flag
    if (g_test_id != ~0ull && !g_test_done && g_frames_in_play > 60) {
        g_test_done = true;
        SshdFlagChange ch = {(uint16_t)g_test_id, (uint16_t)g_test_val};
        uint8_t b[SSHD_FLAGS_HDR + 4];
        int n = sshd_flags_encode(SSHD_FS_STORY, "", &ch, 1, b);
        LOG("[coopflags] TEST f%llu: story flag #%u reads %u; the partner now says %u\n", (unsigned long long)frame, (unsigned)g_test_id, story_value((unsigned)g_test_id), (unsigned)g_test_val);
        sshd_flags_on_event(&g_sync, SSHD_EV_FLAGS, b, n);
    }

    adv_tick(frame);
    dump_live_tick(frame);
    keep_items_tick(frame);
    if (!coop_sshd_partner_up() && !g_title && g_frames_in_play >= 120 && !in_event() && frame % 30 == 0) {   // hosting or joining, but the partner is away
        if (!g_keep_mark) { static bool tried; if (!tried) { tried = true; if (!sshd_keep_items_read(keep_root(), &g_keep_mark, g_keep_step)) g_keep_mark = 0; } }
        if (g_keep_mark) solo_items(frame);
    }
    share(!coop_sshd_partner_up() ? "waiting: your partner is not connected" : g_title ? "waiting: your game file is not loaded yet"
          : g_sync.adv == SSHD_ADV_OTHER ? (g_sync.adv_my_ok ? "off: waiting for your partner to agree it is one adventure" : "off: you are in different adventures. Join to play together")
          : g_frames_in_play < 60 ? "starting: the stage has just loaded"
          : g_sync.fight ? "on; the partner's story waits until your boss is beaten" : in_event() ? "on; the partner's story waits for the scene to end" : "on");
    grants_tick(frame);
    // the partner connected (or reconnected): it has missed what happened before, so send the whole story state once (a plain FLAGS stream, no reward rules), then the
    // scene flags of my stage and the defeated-enemy flags (snapshots: sets only, over a few frames). The partner does the same for me when it connects.
    {
        bool up = g_loop || g_log_only ? false : coop_sshd_partner_up();
        if (up != g_was_up) sshd_flags_connection_changed(&g_sync, up);
        if (up && !g_was_up) {
            g_keys_send = true;
            int sent = send_story_full();
            LOG("[coopflags] f%llu the partner is connected: sent my %d story flags that are set; scene / enemy snapshots follow\n", (unsigned long long)frame, sent);
            if (!g_title) { sshd_flags_story_update(&g_sync); send_owned_items(); }   // (not from the title screen: its empty file reads "step 0, owns nothing")
            snap_start(true, true);
        }
        g_was_up = up;
        if (up && sshd_flags_take_resync(&g_sync)) {  // the partner loaded a file (or reconnected): it asks for my whole shared state
            int sent = send_story_full();
            LOG("[coopflags] f%llu the partner asked for a resync: sent my %d story flags, scene / enemy snapshots follow\n", (unsigned long long)frame, sent);
            if (!g_title) send_owned_items();
            snap_start(true, true);
        }
        if (up && g_full_retry && frame >= g_full_retry) LOG("[coopflags] f%llu my story state did not fit before: %d more flags sent\n", (unsigned long long)frame, send_story_rest());
        if (up) snap_pump();
        int req = g_confirm_req;
        if (req) {
            g_confirm_req = 0;
            if (req == 1) LOG("[coopflags] clear brake: %d held clears applied on request\n", sshd_flags_held_confirm(&g_sync));
            else sshd_flags_held_discard(&g_sync);
        }
    }
    // play-test actions on my own game / injected partner events
    bool tests_on = frame >= (getenv("LARECOMP_COOP_FLAGS_SELF_AFTER") ? (uint64_t)atoll(getenv("LARECOMP_COOP_FLAGS_SELF_AFTER")) : 0);
    if (tests_on && !g_test_frame0) g_test_frame0 = g_frames_in_play + 90;
    if (tests_on && getenv("LARECOMP_COOP_WHEEL_PROBE") && g_frames_in_play % 300 == 0) log_wheel_state("probe", 0);  // (play test: the wheel levels as the game reads them, every 300 frames)
    if (tests_on && g_test_grant_i < g_n_test_grants && g_frames_in_play >= g_test_frame0 + 300ull * (unsigned)g_test_grant_i) {
        int item = g_test_grants[g_test_grant_i];
        uint8_t b[SSHD_GRANT_SIZE] = {1, 0, 0, 0, (uint8_t)(200 + g_test_grant_i), 0, 0, 0, (uint8_t)item, (uint8_t)(item >> 8), 1};
        LOG("[coopflags] TEST f%llu: the partner grants item %d (rupees now %d, item flag %d reads %u)\n", (unsigned long long)frame, item, wallet_now(), item, item_value((unsigned)item));
        g_test_grant_i++;
        sshd_flags_on_event(&g_sync, SSHD_EV_GRANT, b, sizeof b);
    }
    if (g_test_wallet_set && tests_on && g_frames_in_play == 150 + g_test_frame0) {
        uint8_t b[SSHD_WALLET_SIZE] = {1, 0, 0, 0, 201, 0, 0, 0};
        for (int i = 0; i < 4; i++) b[8 + i] = (uint8_t)((uint32_t)g_test_wallet >> (8 * i));
        LOG("[coopflags] TEST f%llu: the partner's wallet changes by %d (mine reads %d)\n", (unsigned long long)frame, g_test_wallet, wallet_now());
        sshd_flags_on_event(&g_sync, SSHD_EV_WALLET, b, sizeof b);
    }
    if (g_self_i < g_n_self && !g_title && frame >= (getenv("LARECOMP_COOP_FLAGS_SELF_AFTER") ? (uint64_t)atoll(getenv("LARECOMP_COOP_FLAGS_SELF_AFTER")) : 0)) {
        if (!g_self_frame0) g_self_frame0 = g_frames_in_play + 300 + (getenv("LARECOMP_COOP_FLAGS_SELF_DELAY") ? (uint64_t)atoi(getenv("LARECOMP_COOP_FLAGS_SELF_DELAY")) : 0);
        if (g_frames_in_play >= g_self_frame0 + 150ull * (unsigned)g_self_i) {
            const char *k = g_self[g_self_i].kind;
            int id = g_self[g_self_i++].id;
            uint64_t m;
            if (!strcmp(k, "story") && (m = rd64(M_STORY))) { LOG("[coopflags] SELF f%llu: story #%d := 1 in my game\n", (unsigned long long)frame, id); gcall(rd64(rd64(m) + VT_SETVAL), m, (uint64_t)id, 1); }
            else if (!strcmp(k, "item") && (m = rd64(M_ITEM))) { LOG("[coopflags] SELF f%llu: item flag #%d := 1 in my game\n", (unsigned long long)frame, id); gcall(rd64(rd64(m) + VT_SETVAL), m, (uint64_t)id, 1); }
            else if (!strcmp(k, "itemc") && (m = rd64(M_ITEM))) { LOG("[coopflags] SELF f%llu: item flag #%d := 1 in my game, then committed\n", (unsigned long long)frame, id); gcall(rd64(rd64(m) + VT_SETVAL), m, (uint64_t)id, 1); commit_flags(); }
            else if (!strcmp(k, "tbox")) { LOG("[coopflags] SELF f%llu: chest #%d opened in my game (working bit)\n", (unsigned long long)frame, id); or_bits(W_TBOX, (unsigned)id, 1); }
            else if (!strcmp(k, "scene")) { LOG("[coopflags] SELF f%llu: scene flag #%d set in my game (no item change with it: a shared switch)\n", (unsigned long long)frame, id); or_bits(W_SCENE, (unsigned)id, 1); }
            else if (!strcmp(k, "peek")) {
                LOG("[coopflags] PEEK f%llu in %.8s: chest word0 %#06x | story 1100=%u 387=%u | item 20=%u 53=%u | scene word0 %#06x | rupees %d (save copy %u)\n", (unsigned long long)frame, g_stage,
                    rd16(W_TBOX), story_value(1100), story_value(387), item_value(20), item_value(53), rd16(W_SCENE), wallet_now(), rd16(SAVE_RUPEES));
            }
            else if (!strcmp(k, "rupees") && (m = rd64(M_ITEM))) {
                int v = wallet_now() + id;
                LOG("[coopflags] SELF f%llu: rupees %+d in my game (%d -> %d)\n", (unsigned long long)frame, id, wallet_now(), v);
                gcall(rd64(rd64(m) + VT_SETVAL), m, RUPEE_FLAG, (uint64_t)(v < 0 ? 0 : v));
            }
        }
    }

    // 2. what changed in my game since last frame
    if (g_title) {  // on the title screen the "changes" are a file being loaded into the managers piece by piece (seen: scene flags learned as pickups, items granted to
        take_snapshot();  // the partner, an enemy flag cleared in the partner's game): nothing of it is play. Watching starts with the loaded file's own Link.
        return;
    }
    uint64_t data, defs; unsigned nd, nw; uint16_t v;
    {   // a load (a file, a stage swap that rewrites the world sets, a new game) changes dozens of flags in one frame, or clears several at once: that is not play, take a new baseline
        unsigned changed = 0, downs = 0;
        if (packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw))
            for (unsigned i = 0; i < nd; i++) if (packed_value(data, defs, nw, i, &v) && v != g_snap.story[i]) changed++, downs += g_snap.story[i] && !v;
        if (packed_ok(rd64(M_ITEM), &data, &defs, &nd, &nw))
            for (unsigned i = 0; i < nd; i++) if (packed_value(data, defs, nw, i, &v) && v != g_snap.item[i]) downs += g_snap.item[i] && !v;
        if (g_frames_in_play > 20) {
            for (int w = 0; w < 12; w++) { uint16_t cur = w < 8 ? rd16(W_SCENE + 2 * w) : rd16(W_TEMP + 2 * (w - 8)); downs += (unsigned)__builtin_popcount(g_snap.scene[w] & ~cur); }
            for (int w = 0; w < 2; w++) downs += (unsigned)__builtin_popcount(g_snap.tbox[w] & ~rd16(W_TBOX + 2 * w));
        }
        if (sshd_flags_watch_is_load(changed, downs)) {
            int before = g_sync.step;
            sshd_flags_story_loaded(&g_sync);
            sshd_flags_story_update(&g_sync);
            if (!g_log_only && !g_loop) adv_identify();   // (before anything is sent: it may be another file now)
            // A scene's last frame can clear two flags too (an event script unsets one flag after the other): its SETS then go to the partner as play, the clears never.
            // Another file never does (sshd_flags_load_may_send): nothing of it is sent here.
            bool play = sshd_flags_load_may_send(before, g_sync.step, changed);
            LOG("[coopflags] f%llu %u story flags changed, %u flags cleared in one frame (step %d -> %d): %s\n", (unsigned long long)frame, changed, downs, before, g_sync.step,
                play ? "new baseline; what was set is sent" : "a load, not play; new baseline (nothing sent)");
            if (play) {
                if (packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw))
                    for (unsigned i = 0; i < nd; i++) if (packed_value(data, defs, nw, i, &v) && v > g_snap.story[i]) report(frame, SSHD_FS_STORY, (uint16_t)i, g_snap.story[i], v);
                if (g_frames_in_play > 20)
                    for (int w = 0; w < 12; w++) { uint16_t cur = w < 8 ? rd16(W_SCENE + 2 * w) : rd16(W_TEMP + 2 * (w - 8)); for (int b = 0; b < 16; b++) if (((cur & ~g_snap.scene[w]) >> b) & 1) report(frame, SSHD_FS_SCENE, (uint16_t)(w * 16 + b), 0, 1); }
                sshd_flags_flush(&g_sync);
            }
            g_load_frame = frame;
            take_snapshot();
            g_watch.armed = false, g_quiet_until = frame + 120;   // (another file, or the game's own rewrite: nothing was bought)
            sshd_flags_wallet_reset(&g_sync, (uint32_t)(wallet_now() >= 0 ? wallet_now() : rd16(SAVE_RUPEES)));
            // progress is only ever added across a load: if my game came back older than the world, the partner's full state brings it back (at most every 10 s)
            if (g_was_up && h_now_ms(NULL) - g_last_resync_ms > 10000) {
                g_last_resync_ms = h_now_ms(NULL);
                LOG("[coopflags] f%llu asking the partner for a resync after the load\n", (unsigned long long)frame);
                sshd_flags_request_resync(&g_sync, 1);
            }
            return;
        }
    }
    if (packed_ok(rd64(M_STORY), &data, &defs, &nd, &nw))
        for (unsigned i = 0; i < nd; i++)
            if (packed_value(data, defs, nw, i, &v) && v != g_snap.story[i]) { uint16_t old = g_snap.story[i]; g_snap.story[i] = v; report(frame, SSHD_FS_STORY, (uint16_t)i, old, v); }
    if (packed_ok(rd64(M_ITEM), &data, &defs, &nd, &nw))
        for (unsigned i = 0; i < nd; i++)
            if (packed_value(data, defs, nw, i, &v) && v != g_snap.item[i]) { uint16_t old = g_snap.item[i]; g_snap.item[i] = v; report(frame, SSHD_FS_ITEM, (uint16_t)i, old, v); }
    if (g_frames_in_play > 20) {
        uint16_t sc[12], tb[2], dg[8];
        for (int i = 0; i < 8; i++) sc[i] = rd16(W_SCENE + 2 * i);
        for (int i = 0; i < 4; i++) sc[8 + i] = rd16(W_TEMP + 2 * i);
        for (int i = 0; i < 2; i++) tb[i] = rd16(W_TBOX + 2 * i);
        for (int i = 0; i < 8; i++) dg[i] = rd16(W_DUNGEON + 2 * i);
        for (int w = 0; w < 2; w++) if (tb[w] & ~g_snap.tbox[w]) g_tbox_change_frame = frame;
        for (int w = 0; w < 12; w++) if (sc[w] != g_snap.scene[w]) { uint16_t old = g_snap.scene[w]; g_snap.scene[w] = sc[w]; for (int b = 0; b < 16; b++) if (((sc[w] ^ old) >> b) & 1) report(frame, SSHD_FS_SCENE, (uint16_t)(w * 16 + b), (old >> b) & 1, (sc[w] >> b) & 1); }
        for (int w = 0; w < 2; w++) if (tb[w] != g_snap.tbox[w]) { uint16_t old = g_snap.tbox[w]; g_snap.tbox[w] = tb[w]; for (int b = 0; b < 16; b++) if (((tb[w] ^ old) >> b) & 1) report(frame, SSHD_FS_TBOX, (uint16_t)(w * 16 + b), (old >> b) & 1, (tb[w] >> b) & 1); }
        for (int w = 0; w < 8; w++) if (dg[w] != g_snap.dungeon[w]) { uint16_t old = g_snap.dungeon[w]; g_snap.dungeon[w] = dg[w]; for (int b = 0; b < 16; b++) if (((dg[w] ^ old) >> b) & 1) report(frame, SSHD_FS_DUNGEON, (uint16_t)(w * 16 + b), (old >> b) & 1, (dg[w] >> b) & 1); }
    }
    for (int w = 0; w < 16; w++) { uint16_t cur = rd16(W_SKIP + 2 * w); if (cur != g_snap.skip[w]) { uint16_t old = g_snap.skip[w]; g_snap.skip[w] = cur; for (int b = 0; b < 16; b++) if (((cur ^ old) >> b) & 1) report(frame, SSHD_FS_SKIP, (uint16_t)(w * 16 + b), (old >> b) & 1, (cur >> b) & 1); } }
    for (int w = 0; w < ENEMY_WORDS; w++) { uint16_t cur = rd16(W_ENEMY + 2 * w); if (cur != g_snap.enemy[w]) { uint16_t old = g_snap.enemy[w]; g_snap.enemy[w] = cur; for (int b = 0; b < 16; b++) if (((cur ^ old) >> b) & 1) report(frame, SSHD_FS_ENEMY, (uint16_t)(w * 16 + b), (old >> b) & 1, (cur >> b) & 1); } }

    sshd_flags_flush(&g_sync);
    live_state_tick(frame);
    {
        char note[160];
        if (g_frames_in_play >= 60 && coop_world_take_note(note, sizeof note)) coop_toast_push(note);
    }
    join_game_tick(frame);
    take_over_tick(frame);
    share_tick(frame);
    story_steps_tick(frame);
    if (g_frames_in_play == 100 && getenv("LARECOMP_COOP_DUNGDEF")) {  // (test) where each dungeon flag sits: word, shift, width (the key count is one of the wide ones)
        // (the dungeon manager is not the packed-manager layout: +2 = the current flag block, +8 = the definitions, 2 bytes each {word, shift << 4 | bits - 1};
        //  read by the game's item check at main+0x4ddcc0. Flag 1 is what item 1, the small key, maps to)
        uint64_t mgr = rd64(M_DUNGEON), index = mgr ? rd64(mgr + 8) : 0, defs = index ? rd64(index + 8) : 0;  // (+8 is the FlagIndex {count, definitions}: decomp dungeonflag_manager.h, main+0x4ddebc)
        if (defs) for (unsigned i = 0; i < 17; i++) LOG("[coopflags] dungeon flag %u: word %u shift %u bits %u (block %u)\n", i, rd8(defs + 2 * i), rd8(defs + 2 * i + 1) >> 4, (rd8(defs + 2 * i + 1) & 15) + 1, rd16(mgr + 2));
        else LOG("[coopflags] dungeon flag table not readable\n");
    }
    door_unlock_tick(frame);
    door_swing_tick(frame, pl);
    door_test_tick();
    door_walk_tick();
    sshd_flags_wallet_poll(&g_sync, (uint32_t)(wallet_now() >= 0 ? wallet_now() : rd16(SAVE_RUPEES)));
}
