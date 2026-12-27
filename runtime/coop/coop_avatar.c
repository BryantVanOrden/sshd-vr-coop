// Skyward Sword HD co-op: the partner as an actor in the world (off by default).
// See sshd/docs/partner-avatar.md for how every address and field below was found.
//
// LARECOMP_COOP_AVATAR=zelda : the game's own Zelda NPC (profile NPC_ZLD 223) with the params / params2 of a real Skyloft placement.
// LARECOMP_COOP_AVATAR=1 or =fairy : the placeholder body (OBJ_FAIRY 506, expires by itself, re-created every 0.5 s).
//
// rt_coop_avatar_tick(c) runs on the GAME thread once per camera update (patch SKY_AVATAR_SITE in tools/patches.py, inside
// LookAtCamera::doUpdateMatrix), with the lifted code's Cpu. It is deduplicated to once per presented frame. It
//   - creates the actor with the game's own fBase_make(profile, parent->connect_node, params, group type 2 = ACTOR) after filling the
//     dAcBase_c::s_Create_* statics exactly as the game's creators do (dAcBase_c::setTempCreateParams inlined), parent = Link's room object;
//   - writes the partner's position (+0x144, 3 floats) and yaw (s16 at +0x13e) into it every frame;
//   - asks it to delete (fBase_c::mDeleteRequest, +0x13) when the partner leaves / the co-op session ends, and forgets it (never touches
//     it again) when the stage, the room or the layer changes (the stage unload deletes it) and spawns a new one in the new room.
// The whole Cpu is saved and restored around the guest call, so the patched game function does not notice.
//
// Environment (all optional): LARECOMP_COOP_AVATAR=zelda|fairy|1 (on), LARECOMP_COOP_AVATAR_PROFILE=<decimal or 0x..> (profile id),
// LARECOMP_COOP_AVATAR_PARAMS=<hex> (params1), LARECOMP_COOP_AVATAR_PARAMS2=<hex> (params2: for NpcZld the low nibble is the variant, see the doc),
// LARECOMP_COOP_AVATAR_YOFF=<float> (height offset), LARECOMP_COOP_AVATAR_FROM=<present frame> (no spawn earlier),
// LARECOMP_COOP_AVATAR_RETRY_MS=<ms> (between spawns), LARECOMP_COOP_AVATAR_TEST=1 (the actor orbits Link at 300 units while no partner is heard) or 2
// (stands 220 units ahead of Link, for a screenshot), LARECOMP_COOP_AVATAR_DIAG=1 (logs the object-arc table and the actor's fields).
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "coop_sshd.h"
#include "coop_flags.h"
#include "coop_enemy.h"
#include "coop_together.h"
#include "partner_link.h"
#include "zelda_skin.h"
#include "zskin_own.h"
#include "sshd_wire.h"

extern uint64_t renderer_present_count(void);

// ---- guest addresses (main+offset, Switch 1.0.0)
#define FBASE_MAKE (MAIN_BASE + 0xf101b0ull)       // fBase_c::fBase_make(w0 profile, x1 parent connect node, w2 params1, w3 group type)
#define PROFILE_LIST (MAIN_BASE + 0x2bfe658ull)    // fProfile::sProfileList: pointer to the array of profile pointers (index = profile id)
#define NOW_LOOP_PROC (MAIN_BASE + 0x1688528ull)   // fManager_c::m_nowLoopProc (5 = DRAW: fBase_make refuses to create there)
#define STAGE_MGR (MAIN_BASE + 0x2bf9d90ull)       // dStage_c::sInstance; room objects at +0xf0 + room * 8
// dAcBase_c::s_Create_* (set by setTempCreateParams, read by dAcBase_c's constructor)
#define S_POS (MAIN_BASE + 0x2bfd8c0ull)           // const mVec3_c *
#define S_ROT (MAIN_BASE + 0x2bfd8c8ull)           // const mAng3_c *
#define S_SCALE (MAIN_BASE + 0x2bfd8d0ull)         // const mVec3_c * (null: default)
#define S_PARENT (MAIN_BASE + 0x2bfd8d8ull)        // dAcBase_c *
#define S_SUBTYPE (MAIN_BASE + 0x2bfd8b8ull)       // u8
#define S_ACTORINFO (MAIN_BASE + 0x2bfd8b0ull)     // const ActorInfo * (null: looked up from the profile)
#define S_PARAMS2 (MAIN_BASE + 0x16854b8ull)       // u32, -1 = none
#define S_ROOMID (MAIN_BASE + 0x16854c4ull)        // s32 (u32 in the Wii build)
#define S_UNKFLAGS (MAIN_BASE + 0x16854bcull)      // u16, 0xffff
#define S_VIEWCLIP (MAIN_BASE + 0x16854c0ull)      // u8, 0xff
#define PLAYER (MAIN_BASE + 0x1826AD0ull)          // dAcPy_c * (Link)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
// object fields (Switch layout: dAcBase_c fields are the Wii offsets + 0x84; fBase_c's first 0x20 bytes are unchanged)
#define F_ID 0x00           // u32 unique id
#define F_LIFE 0x12         // u8 lifecycle (2 = to be deleted)
#define F_DELETE 0x13       // u8 mDeleteRequest
#define A_ROTATION 0x13c    // mAng3_c (x, y = yaw, z), s16
#define A_POSITION 0x144    // mVec3_c
#define A_ROOMID 0x17c      // s8
#define F_PROFILE 0x10      // u16 mProfName (223 in the actor header at +0x10): what a search for "the NPC of profile 223" compares
#define PUPPET_PROFILE_ALIAS 0x7ff0  // no profile has this id
#define EVENT_MGR (MAIN_BASE + 0x182ded8ull)   // as runtime/xr/xr_view.c OFF_EVENT; state at +0x248 (0 = none, 7 = over)
#define A_WORLD_MTX 0x1f4   // 3x4 rows: the matrix the actor's model is drawn with

static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static void wr64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }
static void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static void wr16(uint64_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)a = v; }
static void wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }

static float g_spawn_pos[4];  // read by the actor's constructor during fBase_make
static int16_t g_spawn_rot[4];

static struct {
    uint64_t actor, vtable;
    uint32_t id;
    char stage[8];
    int8_t room;
    uint64_t player;
} g_avs[2];   // [0] the partner's body, [1] the LOCAL player's Zelda NPC (she appears as Zelda: zelda_skin.c zskin_self_wanted)
static int g_ai;
#define g_av g_avs[g_ai]
// Does another actor of her profile live here, the story's own Zelda? (Our puppets carry another number: puppet_hide.) Then ours are taken away for the length of the scene.
static bool real_zelda(uint64_t pl) {
    for (int dir = 0; dir < 2; dir++) {   // (the list of every actor through Link's node +0x40: next +0, prev +8, owner +16)
        uint64_t n = pl + 0x40;
        for (int i = 0; i < 8192 && n >= GUEST_LO && n < GUEST_HI && n % 8 == 0; i++, n = rd64(n + 8 * dir)) {
            const uint64_t a = rd64(n + 16);
            if (a < GUEST_LO || a >= GUEST_HI || a % 8 || *(volatile uint8_t *)(uintptr_t)(a + 0x12) != 1 || *(volatile uint8_t *)(uintptr_t)(a + F_DELETE)) continue;
            if (*(volatile uint16_t *)(uintptr_t)(a + F_PROFILE) == 223 && a != g_avs[0].actor && a != g_avs[1].actor) return true;
        }
    }
    return false;
}
extern uint64_t tg_player(void);   // coop_together_int.h: Link's actor or 0
bool coop_avatar_story_zelda(void) {   // game thread, looked up every 10th call
    static bool here;
    static unsigned n;
    const uint64_t pl = tg_player();
    if (n++ % 10 == 0) here = pl && real_zelda(pl);
    return here;
}
static int g_always = -1;   // LARECOMP_COOP_PUPPET_ALWAYS=0: her actor is culled and paused as any other (the earlier behaviour)
static uint64_t g_last_frame = ~0ull, g_next_try_ms2[2];
static int g_fail2[2];
static uint64_t g_spawn_frame2[2];
#define g_next_try_ms g_next_try_ms2[g_ai]
#define g_fail g_fail2[g_ai]
#define g_spawn_frame g_spawn_frame2[g_ai]
static uint32_t g_params2 = 0xffffffffu;  // dAcBase_c::s_Create_Params2 (-1 = none)


// ---- diagnostics: the object-arc table (OarcManager::sInstance + 8, entries of 0x58 bytes: name at +0, use count u16 at +0x20)
#define OARC_MGR_PTR (MAIN_BASE + 0x192fd50ull)
#define OARC_GETDATA (MAIN_BASE + 0xde7b30ull)  // (table, oarc name, file name) -> data or null (getDataFromOarc)
static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    Cpu saved = *c;
    c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; c->x[3] = a3;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}
static void dump_arcs(Cpu *c) {
    uint64_t mgr = rd64(OARC_MGR_PTR);
    if (!mgr) { LOG("[avatar] arcs: no OarcManager\n"); return; }
    uint64_t table = mgr + 8, ents = rd64(table);
    unsigned n = *(volatile uint16_t *)(uintptr_t)(table + 8), used = 0;
    char line[2000];
    int len = 0;
    for (unsigned i = 0; i < n && len < 1900; i++) {
        uint64_t e = ents + 0x58ull * i;
        if (!*(volatile uint16_t *)(uintptr_t)(e + 0x20)) continue;
        used++;
        len += snprintf(line + len, sizeof line - len, " %s(%u)", (const char *)(uintptr_t)e, *(volatile uint16_t *)(uintptr_t)(e + 0x20));
    }
    LOG("[avatar] arcs: %u of %u in use:%s\n", used, n, line);
    static const char *names[] = {"Zelda", "Zelda_face", "Zelda_hair", "Zelda_handL", "Zelda_handR", "Alink", "ObjectPack"};
    static char file[] = "g3d/model.brres";
    static char nm[64];
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        snprintf(nm, sizeof nm, "%s", names[i]);
        LOG("[avatar] arc %s: getData -> %#llx\n", names[i], (unsigned long long)gcall(c, MAIN_BASE + 0xde7b30ull, table, (uint64_t)(uintptr_t)nm, (uint64_t)(uintptr_t)file, 0));
    }
}


static void dump_actor(uint64_t a, uint64_t frame) {
    static uint64_t last;
    if (frame - last < 120 && last) return;
    last = frame;
    float *f = (float *)(uintptr_t)(a + A_POSITION);
    LOG("[avatar] f%llu actor %#llx: +10 %02x %02x %02x %02x %02x %02x | pos %.0f %.0f %.0f yaw %d | +12c %#x +15ad %u +1190 %u +1dc %#x state? +12c/+130 %#x %#x | +15c %#x | +3d0 %#x +ce4 %#x link+3d0 %#x | mtx %.0f %.0f %.0f body %#llx\n", (unsigned long long)frame, (unsigned long long)a,
        *(volatile uint8_t *)(uintptr_t)(a + 0x10), *(volatile uint8_t *)(uintptr_t)(a + 0x11), *(volatile uint8_t *)(uintptr_t)(a + 0x12), *(volatile uint8_t *)(uintptr_t)(a + 0x13),
        *(volatile uint8_t *)(uintptr_t)(a + 0x14), *(volatile uint8_t *)(uintptr_t)(a + 0x15), f[0], f[1], f[2], (int16_t)*(volatile uint16_t *)(uintptr_t)(a + 0x13e),
        rd32(a + 0x12c), *(volatile uint8_t *)(uintptr_t)(a + 0x15ad), *(volatile uint8_t *)(uintptr_t)(a + 0x1190), rd32(a + 0x1dc), rd32(a + 0x12c), rd32(a + 0x130), rd32(a + 0x15c), rd32(a + 0x3d0), rd32(a + 0xce4), rd32(rd64(PLAYER) + 0x3d0), *(volatile float *)(uintptr_t)(a + 0x200), *(volatile float *)(uintptr_t)(a + 0x210), *(volatile float *)(uintptr_t)(a + 0x220), (unsigned long long)rd64(a + 0xb60));
}

static uint64_t now_ms(void) { return plat_now_ns() / 1000000ull; }

static char g_dead_why[96];
static bool actor_alive(void) {
    if (!g_av.actor) return false;
    uint64_t a = g_av.actor;
    uint8_t del = *(volatile uint8_t *)(uintptr_t)(a + F_DELETE), life = *(volatile uint8_t *)(uintptr_t)(a + F_LIFE);
    if (rd64(a) != g_av.vtable || rd32(a + F_ID) != g_av.id || del || life == 2) {
        snprintf(g_dead_why, sizeof g_dead_why, "vtable %s, id %s, deleteRequest %u, lifecycle %u", rd64(a) == g_av.vtable ? "same" : "CHANGED",
                 rd32(a + F_ID) == g_av.id ? "same" : "CHANGED", del, life);
        return false;
    }
    return true;
}

// (puppet_hide below rewrites the profile id; whoever deletes her puts it back first)
static void puppet_unhide(uint64_t a) {
    if (*(volatile uint16_t *)(uintptr_t)(a + F_PROFILE) == PUPPET_PROFILE_ALIAS) wr16(a + F_PROFILE, 223);
}
static void forget(const char *why) {
    if (g_av.actor) LOG("[avatar] actor %#llx forgotten: %s\n", (unsigned long long)g_av.actor, why);
    memset(&g_av, 0, sizeof g_av);
}

static void remove_actor(const char *why) {
    if (actor_alive()) {
        puppet_unhide(g_av.actor);
        wr8(g_av.actor + F_DELETE, 1);
        LOG("[avatar] actor %#llx: delete requested (%s)\n", (unsigned long long)g_av.actor, why);
    }
    memset(&g_av, 0, sizeof g_av);
}

static void place(uint64_t a, const float pos[3], int16_t yaw) {
    for (int i = 0; i < 3; i++) *(volatile float *)(uintptr_t)(a + A_POSITION + 4 * i) = pos[i];
    wr16(a + A_ROTATION + 2, (uint16_t)yaw);
}


// The pose-replay Zelda puppet is only a source of draws: her AI must not walk her around, and Link must not be able to talk to her (the "Talk" prompt and the dialogue event come from her own execute / doInteraction).
// LARECOMP_COOP_PUPPET_QUIET: 0 = untouched, 1 = her execute (vtable slot 6) does nothing (this also stops her draws and leaves stretched pieces, but removes the Talk prompt), 2 (default) = only doInteraction (slot 27: dAcBase_c::doInteraction is main+0xec6a24, found through the "DefaultTalk" string; the Wii slot 26 is 27 on the Switch) does nothing (A never starts her dialogue; the prompt stays), 4 = her talk-target registration does nothing, so no "Talk" prompt and no arrow over her: virtual slot 57 (main+0x50e24c in dAcNpc's part of her table) is the only place her class
// calls AttentionManager::addTarget (main+0xb15e08, manager pointer at main+0x1827368; her execute reaches it as vtable+0x1c8 with w1 = 2 from main+0x6d2f44 / 0xa0c2c8.. / 0x50cd3c). 8 = she is never "gone by the story" (slot 125, see below). The bits add up; the default is 14 (2 + 4 + 8). See sshd/docs/zelda-skin.md section 10.
static int g_mesh_mode, g_quiet = -1;
static uint64_t g_q_copy, g_q_exec_stub, g_q_noop_stub;
static void q_exec(Cpu *c) { c->x[0] = 1; }
static void q_noop(Cpu *c) { c->x[0] = 0; }
// Her preCreate (vtable slot 1, main+0xa05998, dAcNpc's) takes two story-flag ids out of params1 (bits 10-20 -> +0xef8, bits 21-31 -> +0xefa; 0x053ffdff has flag 41 in the second) and asks
// virtual slot 125 (vtable+0x3e8) "is this NPC gone at this point of the story?"; true -> deleteRequest (main+0xf0f9cc) and she is deleted one frame after fBase_make. In a save where the
// Wing Ceremony is done (Skyloft F000, milestone m01_wing_plaza) that is the case: the puppet was re-made every 50-120 frames and died each time, and the partner stayed the recoloured Link
// (measured in a two-headset test and on PC: 67 deaths in 150 s). The puppet is not a story NPC: slot 125 answers "no" (LARECOMP_COOP_PUPPET_QUIET bit 8, on by default), in its vtable copy
// AND, because fBase_make itself runs the first preCreate with the class's own table, in that table for the length of the fBase_make call (see spawn(): this was the part that mattered).
// Her actorCreate (vtable slot 18, main+0x6d01ec; fBase create = slot 0 calls it through vtable+0x90) makes her two frame heaps (initAllocator "dAcNpcZld_c::m_allocator" main+0xec6a98,
// and main+0x516898) out of dHeap::work1Heap (pointer at main+0x1830558) and returns 2 = failed when that heap has no room. For the puppet's create the pointer is swapped to
// dHeap::workExHeap (main+0x1830568, 9 MB) when that has more room, and put back; the log line says how much room each had and what her create returned.
// Heap virtuals: +0x48 getAllocatableSize(align), +0x20 alloc, +0x30 destroy. LARECOMP_COOP_PUPPET_HEAP: 0 (default) = the game's heap, only the log line; 1 = the roomier; 2 = always workExHeap. (No heap failure was ever seen: the Skyloft deaths were the story check.)
#define WORK1_HEAP (MAIN_BASE + 0x1830558ull)
#define WORKEX_HEAP (MAIN_BASE + 0x1830568ull)
static uint64_t g_q_create_stub, g_q_create_orig;
static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
static uint64_t heap_room(Cpu *c, uint64_t heap) {
    if (!heap || heap < GUEST_LO || heap >= GUEST_HI) return 0;
    uint64_t vt = rd64(heap);
    if (vt < MAIN_BASE || vt > MAIN_BASE + 0x2000000ull) return 0;
    return (uint32_t)gcall(c, rd64(vt + 0x48), heap, 4, 0, 0);
}
static void q_create(Cpu *c) {
    static int mode = -1, said;
    if (mode < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_HEAP"); mode = e && *e ? atoi(e) : 0; }
    uint64_t w1 = rd64(WORK1_HEAP), wx = rd64(WORKEX_HEAP);
    uint64_t r1 = heap_room(c, w1), rx = heap_room(c, wx);
    bool swap = mode && wx && wx != w1 && rx && (mode == 2 || rx > r1);
    if (swap) wr64(WORK1_HEAP, wx);
    c->pc = g_q_create_orig;
    rt_dispatch(c);
    if (swap) wr64(WORK1_HEAP, w1);
    if (said < 16) { said++; LOG("[avatar] puppet actorCreate: work1Heap has %llu KB free, workExHeap %llu KB: made in %s -> %llu (%s)\n", (unsigned long long)(r1 >> 10), (unsigned long long)(rx >> 10), swap ? "workExHeap" : "work1Heap",
                         (unsigned long long)c->x[0], c->x[0] == 1 ? "ok" : c->x[0] == 2 ? "FAILED: she is deleted" : "not done yet"); }
}
// Research: LARECOMP_COOP_PUPPET_TRACE=1 logs every call of the puppet's life-cycle virtuals (create / preCreate / postCreate / doDelete / ... / dtor / actorCreate / actorPostCreate) with what
// they return, for the first 200 calls: which step deletes her?
static const int g_tr_slots[] = {0, 1, 2, 3, 4, 5, 12, 16, 17, 19, 125, 124};
#define TR_N (int)(sizeof g_tr_slots / sizeof *g_tr_slots)
static uint64_t g_tr_stub[TR_N], g_tr_orig[TR_N];
static void q_trace(Cpu *c) {
    static int n;
    int k = -1;
    for (int i = 0; i < TR_N; i++) if (c->pc == g_tr_stub[i]) k = i;
    if (k < 0) FATAL("[avatar] trace stub without a slot (pc %llx)\n", (unsigned long long)c->pc);
    uint64_t self = c->x[0], a1 = c->x[1];
    uint8_t l0 = *(volatile uint8_t *)(uintptr_t)(self + F_LIFE), d0 = *(volatile uint8_t *)(uintptr_t)(self + F_DELETE);
    c->pc = g_tr_orig[k];
    rt_dispatch(c);
    if (n++ < 200) LOG("[avatar] trace f%llu: slot %d(%#llx, %lld) -> %lld | lifecycle %u->%u delete %u->%u props %#x\n", (unsigned long long)renderer_present_count(), g_tr_slots[k], (unsigned long long)self, (long long)(int32_t)a1,
                       (long long)(int32_t)c->x[0], l0, g_tr_slots[k] == 16 ? 0 : *(volatile uint8_t *)(uintptr_t)(self + F_LIFE), d0, g_tr_slots[k] == 16 ? 0 : *(volatile uint8_t *)(uintptr_t)(self + F_DELETE), g_tr_slots[k] == 16 ? 0 : rd32(self + 0x15c));
}
// A puppet is hidden from profile searches (F_PROFILE rewritten, puppet_hide): whatever deletes her (we, or a stage unload) sees her real id again, in doDelete / preDelete (slots 3 / 4).
static uint64_t g_q_del_stub[2], g_q_del_orig[2];
static void q_delete(Cpu *c) {
    int k = c->pc == g_q_del_stub[1];
    puppet_unhide(c->x[0]);
    c->pc = g_q_del_orig[k];
    rt_dispatch(c);
}
static void puppet_hide(uint64_t a) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_HIDE"); off = e && !atoi(e); }
    if (off || *(volatile uint16_t *)(uintptr_t)(a + F_PROFILE) != 223) return;
    wr16(a + F_PROFILE, PUPPET_PROFILE_ALIAS);
    LOG("[avatar] puppet %#llx hidden from profile searches (223 -> %#x)\n", (unsigned long long)a, PUPPET_PROFILE_ALIAS);
}
// LARECOMP_COOP_PUPPET_LIFE=1: does her execute / draw run at all, and where are her position and her world matrix? One line a second (the matrix that stayed at the
// place she was made: the pink Link on the Quest host).
static const int g_life_slots[] = {6, 7, 9, 10};   // execute, preExecute, draw, preDraw
static uint64_t g_life_stub[4], g_life_orig[4];
static unsigned g_life_calls[4];
static int g_life_on = -1;
static void q_life(Cpu *c) {
    int k = 0;
    while (k < 3 && c->pc != g_life_stub[k]) k++;
    g_life_calls[k]++;
    c->pc = g_life_orig[k];
    rt_dispatch(c);
}
static void life_log(uint64_t a, const float want[3]) {
    static uint64_t at;
    if (g_life_on <= 0 || plat_now_ns() < at) return;
    at = plat_now_ns() + 1000000000ull;
    float m[12], p[3];
    memcpy(m, (const void *)(uintptr_t)(a + A_WORLD_MTX), sizeof m);
    memcpy(p, (const void *)(uintptr_t)(a + A_POSITION), sizeof p);
    LOG("[avatar] life f%llu: execute %u preExecute %u draw %u preDraw %u | position %.0f %.0f %.0f, matrix %.0f %.0f %.0f, wanted %.0f %.0f %.0f, her draws last taken f%llu (made f%llu)\n",
        (unsigned long long)renderer_present_count(), g_life_calls[0], g_life_calls[1], g_life_calls[2], g_life_calls[3], p[0], p[1], p[2], m[3], m[7], m[11], want[0], want[1], want[2],
        (unsigned long long)zskin_puppet_seen(g_ai), (unsigned long long)g_spawn_frame);
}
#define Q_SLOTS 320
RT_ON_RESET(coop_avatar_tables_reset) {
    g_q_copy = 0;  // (in the HLE heap, which a reboot starts over: the address would be someone else's)
    memset(g_fail2, 0, sizeof g_fail2), memset(g_next_try_ms2, 0, sizeof g_next_try_ms2);  // (five failed spawns are counted per boot, not for the life of the app)
}
static void quiet_puppet(uint64_t a) {
    if (g_quiet < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_QUIET"); g_quiet = e && *e ? atoi(e) : 14; }
    if (!g_quiet) return;
    if (!g_q_exec_stub) { g_q_exec_stub = hle_register("sshd_puppet_exec", q_exec); g_q_noop_stub = hle_register("sshd_puppet_noop", q_noop); g_q_create_stub = hle_register("sshd_puppet_create", q_create); }
    if (!g_q_copy) g_q_copy = (uint64_t)(uintptr_t)hle_alloc(8ull * (Q_SLOTS + 4));
    uint64_t vt = rd64(a);
    for (int i = -2; i < Q_SLOTS; i++) wr64(g_q_copy + 16 + 8ll * i, rd64(vt + 8ll * i));
    if (g_quiet & 1) wr64(g_q_copy + 16 + 8ull * 6, g_q_exec_stub);
    if (g_quiet & 2) wr64(g_q_copy + 16 + 8ull * 27, g_q_noop_stub);
    if (g_quiet & 4) wr64(g_q_copy + 16 + 8ull * 57, g_q_noop_stub);
    if (g_quiet & 8) wr64(g_q_copy + 16 + 8ull * 125, g_q_noop_stub);
    for (int k = 0; k < 2; k++) {
        if (!g_q_del_stub[k]) g_q_del_stub[k] = hle_register(k ? "sshd_puppet_predelete" : "sshd_puppet_dodelete", q_delete);
        g_q_del_orig[k] = rd64(vt + 8ull * (3 + k));
        wr64(g_q_copy + 16 + 8ull * (3 + k), g_q_del_stub[k]);
    }
    g_q_create_orig = rd64(vt + 8ull * 18);
    wr64(g_q_copy + 16 + 8ull * 18, g_q_create_stub);
    if (getenv("LARECOMP_COOP_PUPPET_TRACE")) {
        for (int i = 0; i < TR_N; i++) {
            if (!g_tr_stub[i]) { char nm[40]; snprintf(nm, sizeof nm, "sshd_puppet_trace_%d", g_tr_slots[i]); g_tr_stub[i] = hle_register(strdup(nm), q_trace); }
            if (g_tr_slots[i] == 125 && (g_quiet & 8)) continue;   // (stubbed above)
            g_tr_orig[i] = rd64(vt + 8ull * g_tr_slots[i]);
            wr64(g_q_copy + 16 + 8ull * g_tr_slots[i], g_tr_stub[i]);
        }
    }
    if (g_life_on < 0) g_life_on = getenv("LARECOMP_COOP_PUPPET_LIFE") != NULL;
    for (int i = 0; g_life_on && i < 4; i++) {
        if (!g_life_stub[i]) { static const char *nm[4] = {"sshd_puppet_life_execute", "sshd_puppet_life_preexecute", "sshd_puppet_life_draw", "sshd_puppet_life_predraw"}; g_life_stub[i] = hle_register(nm[i], q_life); }
        g_life_orig[i] = rd64(g_q_copy + 16 + 8ull * g_life_slots[i]);
        wr64(g_q_copy + 16 + 8ull * g_life_slots[i], g_life_stub[i]);
    }
    wr64(a, g_q_copy + 16);
    LOG("[avatar] puppet %#llx quieted (mode %d): vtable %#llx -> %#llx\n", (unsigned long long)a, g_quiet, (unsigned long long)vt, (unsigned long long)(g_q_copy + 16));
}
static bool spawn(Cpu *c, uint64_t player, const float pos[3], int16_t yaw, unsigned profile, uint32_t params) {
    uint64_t list = rd64(PROFILE_LIST);
    if (!list || !rd64(list + 8ull * profile)) { LOG("[avatar] no profile %u in the game's list\n", profile); return false; }
    uint64_t stage = rd64(STAGE_MGR);
    if (!stage) return false;
    int8_t room = *(volatile int8_t *)(uintptr_t)(player + A_ROOMID);
    uint64_t parent = room == -1 ? stage : rd64(stage + 0xf0 + 8ull * (int64_t)room);  // dStage_c::getParentForRoom
    if (!parent || *(volatile uint8_t *)(uintptr_t)(parent + F_DELETE) || *(volatile uint8_t *)(uintptr_t)(parent + F_LIFE) == 2) return false;
    uint32_t loop = rd32(NOW_LOOP_PROC);
    if (loop == 5) return false;  // (DRAW: fBase_make would return null; try again next frame)
    memcpy(g_spawn_pos, pos, 12);
    memset(g_spawn_rot, 0, sizeof g_spawn_rot);
    g_spawn_rot[1] = yaw;
    wr64(S_POS, (uint64_t)(uintptr_t)g_spawn_pos);
    wr64(S_ROT, (uint64_t)(uintptr_t)g_spawn_rot);
    wr64(S_SCALE, 0);
    wr64(S_PARENT, 0);
    wr8(S_SUBTYPE, 0);
    wr64(S_ACTORINFO, 0);
    wr32(S_PARAMS2, g_params2);
    wr32(S_ROOMID, (uint32_t)(int32_t)room);
    wr16(S_UNKFLAGS, 0xffff);
    wr8(S_VIEWCLIP, 0xff);
    LOG("[avatar] frame %llu: fBase_make(profile %u, params %#x, parent %#llx, room %d, loop %u)...\n", (unsigned long long)renderer_present_count(), profile, params,
        (unsigned long long)parent, room, loop);
    // fBase_make (main+0xf101b0) itself runs the first preCreate / create / postCreate of the new object, through her class's OWN vtable (ours is put in only after it returns): her preCreate's
    // story check (slot 125, see quiet_puppet) therefore has to answer "no" in the class table for the length of this one call. Game thread; the slot is put back right after.
    uint64_t zvt = MAIN_BASE + 0x15f0d48ull, zslot = zvt + 8ull * 125, zorig = 0;
    if (g_quiet < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_QUIET"); g_quiet = e && *e ? atoi(e) : 14; }
    if (g_mesh_mode && profile == 223 && (g_quiet & 8)) {
        if (!g_q_noop_stub) { g_q_exec_stub = hle_register("sshd_puppet_exec", q_exec); g_q_noop_stub = hle_register("sshd_puppet_noop", q_noop); g_q_create_stub = hle_register("sshd_puppet_create", q_create); }
        uint64_t cur = rd64(zslot);
        if (cur >= MAIN_BASE && cur < MAIN_BASE + 0x1400000ull) { zorig = cur; wr64(zslot, g_q_noop_stub); }
        else LOG("[avatar] her class table's slot 125 is not a code address (%#llx): story check left alone\n", (unsigned long long)cur);
    }
    Cpu saved = *c;
    c->x[0] = profile;
    c->x[1] = parent + 0x18;
    c->x[2] = params;
    c->x[3] = 2;
    guest_call(c, FBASE_MAKE);
    uint64_t act = c->x[0];
    *c = saved;
    if (zorig) wr64(zslot, zorig);
    if (act) LOG("[avatar] new actor: lifecycle %u, delete request %u, create request %u\n", *(volatile uint8_t *)(uintptr_t)(act + F_LIFE), *(volatile uint8_t *)(uintptr_t)(act + F_DELETE), *(volatile uint8_t *)(uintptr_t)(act + 0x14));
    LOG("[avatar] fBase_make -> %#llx\n", (unsigned long long)act);
    if (!act) return false;
    g_spawn_frame = renderer_present_count();
    g_av.actor = act;
    { const uint8_t *h = (const uint8_t *)(uintptr_t)act; char line[100]; int n = 0; for (int i = 0; i < 32; i++) n += snprintf(line + n, sizeof line - n, "%02x", h[i]); LOG("[avatar] actor header %s\n", line); }
    if (g_mesh_mode) quiet_puppet(act);
    g_av.vtable = rd64(act);
    g_av.id = rd32(act + F_ID);
    g_av.player = player;
    return true;
}

static void drive(Cpu *c, bool want, const float pos[3], int16_t a, uint64_t frame, uint64_t player, const char stage[8], int8_t room, unsigned profile, uint32_t params, uint64_t retry_ms, const char *gone) {
    if (!want) { if (g_av.actor) remove_actor(gone); zskin_puppet_publish(g_ai, NULL); return; }
    static uint64_t remade_at[2];   // (at most every 5 s)
    static int remake = -1;      // (LARECOMP_COOP_PUPPET_REMAKE=0: a test of the landing rule without the net)
    if (remake < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_REMAKE"); remake = !e || atoi(e); }
    if (remake && g_av.actor && g_mesh_mode && now_ms() >= remade_at[g_ai] + 5000 && zskin_puppet_lost(g_ai, g_spawn_frame)) {
        float m[12], p[3];
        memcpy(m, (const void *)(uintptr_t)(g_av.actor + A_WORLD_MTX), sizeof m);
        memcpy(p, (const void *)(uintptr_t)(g_av.actor + A_POSITION), sizeof p);
        LOG("[avatar] no draw of hers: matrix at %.0f %.0f %.0f, position %.0f %.0f %.0f, the partner at %.0f %.0f %.0f: made anew\n", m[3], m[7], m[11], p[0], p[1], p[2], pos[0], pos[1], pos[2]);
        remade_at[g_ai] = now_ms();
        remove_actor("her draws stopped");
        g_next_try_ms = 0;
    }
    if (!g_av.actor) zskin_puppet_publish(g_ai, NULL);
    else { float m[12]; memcpy(m, (const void *)(uintptr_t)(g_av.actor + A_WORLD_MTX), sizeof m); zskin_puppet_publish(g_ai, m); }
    if (g_av.actor && g_mesh_mode && frame > g_spawn_frame + 2) puppet_hide(g_av.actor);   // (after her create ran)
    if (g_always < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_ALWAYS"); g_always = !e || atoi(e); }
    if (g_av.actor && g_mesh_mode && g_always) {
        const uint32_t props = rd32(g_av.actor + 0x15c), want_props = zown_always(props);
        if (props != want_props) wr32(g_av.actor + 0x15c, want_props);   // (her own execute sets bit 28 again every time)
        if (props != want_props && frame <= g_spawn_frame + 6) LOG("[avatar] puppet %#llx runs and draws in view or not (properties %#x -> %#x)\n", (unsigned long long)g_av.actor, props, want_props);
    }
    if (g_av.actor) { life_log(g_av.actor, pos); if (getenv("LARECOMP_COOP_AVATAR_DIAG") && frame - g_spawn_frame < 100000) dump_actor(g_av.actor, frame); place(g_av.actor, pos, a); return; }
    uint64_t t = now_ms();
    static ZownSettle settle;   // (the partner's figure only: not while they fall, zskin_own.h)
    if (g_mesh_mode && g_ai == 0 && !g_always) {   // (an actor that always runs may be made anywhere)
        if (!zown_settled(&settle, t, pos[1])) return;
        static uint64_t said;
        if (t >= said + 5000) said = t, LOG("[avatar] her figure is made for the partner at height %.0f after %.1f s: %s\n", pos[1], (double)(t - settle.first) / 1000.0, t >= settle.fast + ZOWN_CALM_MS ? "at rest" : "the wait's limit");
    }
    if (t < g_next_try_ms || g_fail >= 5) return;
    g_next_try_ms = t + retry_ms;
    memcpy(g_av.stage, stage, 8);  // (spawn() fills the rest on success)
    char keep[8];
    memcpy(keep, stage, 8);
    if (!spawn(c, player, pos, a, profile, params)) { g_fail++; memset(&g_av, 0, sizeof g_av); return; }
    memcpy(g_av.stage, keep, 8);
    g_av.room = room;  // (SpawnInfo's room: it only changes with a stage load; Link's own room id changes when he walks through a door)
}

static float lp0(uint64_t player, int i) { return *(volatile float *)(uintptr_t)(player + A_POSITION + 4 * i); }
// Says when a game event starts and ends, with its name (the first identifier in the event manager, as runtime/xr/xr_view.c reads it): the proof in a test log that a story scene ran through.
static void log_events(void) {
    uint64_t em = rd64(EVENT_MGR), frame = renderer_present_count();
    int st = em >= GUEST_LO && em < GUEST_HI ? (int)rd32(em + 0x248) : 0;
    // (say when an event starts and ends, with its name: the first identifier in the manager, as xr_view.c reads it)
    static uint64_t since;
    static char cur[32];
    static bool on;
    char nm[32] = "";
    bool now_on = st != 0 && st != 7;
    for (int off = 0x40; now_on && off < 0x240 && !nm[0] && em >= GUEST_LO && em < GUEST_HI; off += 4) {
        const char *q = (const char *)(uintptr_t)(em + off);
        int n = 0;
        while (n < 31 && (isalnum((unsigned char)q[n]) || q[n] == '_')) n++;
        if (n >= 3 && !q[n] && !(isalnum((unsigned char)q[-1]) || q[-1] == '_')) memcpy(nm, q, (size_t)n + 1);
    }
    if (now_on && (!on || strcmp(nm, cur))) {
        since = frame;
        memcpy(cur, nm, sizeof cur);
        LOG("[avatar] event starts: \"%s\" state %d (frame %llu, puppet %s)\n", nm, st, (unsigned long long)frame, g_av.actor ? "there" : "none");
        if (g_av.actor) LOG("[avatar] puppet present: actor id %u (%#llx)\n", rd32(g_av.actor + 8), (unsigned long long)g_av.actor);
    } else if (!now_on && on) LOG("[avatar] event over: \"%s\" state %d after %llu frames (frame %llu)\n", cur, st, (unsigned long long)(frame - since), (unsigned long long)frame);
    static uint64_t shown, shown_at;
    if (g_av.actor && (g_av.actor != shown || frame - shown_at > 600)) { shown = g_av.actor, shown_at = frame; LOG("[avatar] puppet present: actor id %u (%#llx)\n", rd32(g_av.actor + 8), (unsigned long long)g_av.actor); }
    on = now_on;
}
void rt_coop_avatar_tick(Cpu *c) {
    extern void coop_scenes_tick(Cpu *);
    { extern void xr_fp_set_cpu(void *); xr_fp_set_cpu(c); }  // (first person eye wall check calls the game's BG line check, xr_firstperson.c)
    { extern void sword_probe_tick(void *); sword_probe_tick(c); }  // (runtime/hle/sword_probe.c: LARECOMP_SSHD_SWORD_PROBE, off unless set)
    { extern void combat_probe_tick(Cpu *); combat_probe_tick(c); }  // (runtime/hle/combat_probe.c: LARECOMP_CPROBE, off unless set)
    coop_flags_tick(c);  // (the co-op flag rules share this once-per-frame game-thread site)
    coop_enemy_tick(c);  // (shared enemies: runtime/coop/coop_enemy.c, off unless LARECOMP_COOP_ENEMY is set)
    coop_scenes_tick(c);  // (scenes together: runtime/coop/coop_scenes.c)
    coop_together_tick(c);  // (bosses, mini-bosses and Silent Realms together: runtime/coop/coop_together.c)
    if (rt_partner_link_tick(c)) return;  // LARECOMP_COOP_AVATAR=link2|zelda-link: a second Link actor instead (partner_link.c)
    static int on = -1, mesh_mode;
    static unsigned profile = 223;
    static uint32_t params;
    static float yoff;
    static int test;
    static uint64_t from_frame;
    static uint64_t retry_ms = 2000;
    if (on < 0) {
        const char *e = getenv("LARECOMP_COOP_AVATAR");
        on = e && (*e == '1' || !strcmp(e, "fairy") || !strcmp(e, "zelda"));
        if (on && (*e == '1' || !strcmp(e, "fairy"))) profile = 506, params = 0x32, retry_ms = 500;  // the placeholder body (the fairy expires by itself: re-create it)
        if (on && !strcmp(e, "zelda")) profile = 223, params = 0x053ffdff, g_params2 = 0xff5ffff1u;  // a real Skyloft placement (variant 1, standing Zelda), see partner-avatar.md
        if ((e = getenv("LARECOMP_COOP_AVATAR_PROFILE")) && *e) profile = (unsigned)strtoul(e, NULL, 0);
        if ((e = getenv("LARECOMP_COOP_AVATAR_PARAMS")) && *e) params = (uint32_t)strtoul(e, NULL, 16);
        if ((e = getenv("LARECOMP_COOP_AVATAR_PARAMS2")) && *e) g_params2 = (uint32_t)strtoul(e, NULL, 16);
        if ((e = getenv("LARECOMP_COOP_AVATAR_YOFF")) && *e) yoff = (float)atof(e);
        if ((e = getenv("LARECOMP_COOP_AVATAR_TEST")) && *e >= '1' && *e <= '2') test = *e - '0';
        if ((e = getenv("LARECOMP_COOP_AVATAR_RETRY_MS")) && *e) retry_ms = strtoull(e, NULL, 0);
        if ((e = getenv("LARECOMP_COOP_AVATAR_FROM")) && *e) from_frame = strtoull(e, NULL, 0);  // (no spawn before this presented frame)
        {   // the pose replay's Zelda: her NPC stands at the replayed partner so that her own draws exist (zelda_skin.c retargets them to his bones)
            const char *av = getenv("LARECOMP_COOP_AVATAR"), *mm = getenv("LARECOMP_COOP_SKIN_MESH");
            if (!on && (!av || !*av || !strcmp(av, "replay")) && !(mm && !strcmp(mm, "0"))) { on = mesh_mode = g_mesh_mode = 1; profile = 223, params = 0x053ffdff, g_params2 = 0xff5ffff1u; }
        }
        if (on) LOG("[avatar] on: profile %u params %#x%s%s\n", profile, params, test ? " (test orbit)" : "", mesh_mode ? " (pose-replay Zelda puppet)" : "");
    }
    {   // test hook: LARECOMP_COOP_TEST_WALK="<ticks>:<x>,<z>;<x>,<z>;..." walks Link through the points with the stick (into an event's trigger as a player would), <ticks> presented frames after he
        // first stands within 2000 units of the first point. The camera's turn is not read: the stick's angle is corrected by the heading Link actually takes.
        extern int32_t g_test_lx, g_test_ly;
        extern uint64_t g_test_stick_until;
        static int n = -1, at, i, ticks;
        static float wp[16][2], off, last[2];
        static uint64_t seen, mark;
        if (n < 0) {
            const char *e = getenv("LARECOMP_COOP_TEST_WALK");
            n = 0;
            if (e && (e = strchr(e, ':'))) for (at = atoi(getenv("LARECOMP_COOP_TEST_WALK")), e++; e && n < 16 && sscanf(e, "%f,%f", &wp[n][0], &wp[n][1]) == 2; n++) { e = strchr(e, ';'); if (e) e++; }
        }
        uint64_t pl = n > 0 ? rd64(PLAYER) : 0, now = pl ? renderer_present_count() : 0;
        if (pl && rd64(pl) == PLAYER_VTABLE && now != seen && i < n) {
            seen = now;
            float x = lp0(pl, 0), z = lp0(pl, 2), dx = wp[i][0] - x, dz = wp[i][1] - z;
            if ((ticks || dx * dx + dz * dz < 2000.0f * 2000.0f) && ++ticks >= at) {
                if (dx * dx + dz * dz < 150.0f * 150.0f) { LOG("[avatar] test: walked to point %d (%.0f %.0f), frame %llu\n", i, x, z, (unsigned long long)now); i++; }
                else {
                    float want_a = atan2f(-dz, dx);
                    if (now - mark >= 20) {
                        float mx = x - last[0], mz = z - last[1];
                        if (mark && mx * mx + mz * mz > 30.0f * 30.0f && mx * mx + mz * mz < 600.0f * 600.0f) off += 0.6f * remainderf(want_a - atan2f(-mz, mx), 6.2831853f);
                        else if (mark) off += 0.7f;   // (not moving: against a wall, or the stick is not taken)
                        mark = now, last[0] = x, last[1] = z;
                        if (ticks % 120 < 20) LOG("[avatar] test: walking to point %d, Link at %.0f %.0f %.0f\n", i, x, lp0(pl, 1), z);
                    }
                    g_test_lx = (int32_t)(32000.0f * cosf(want_a + off)), g_test_ly = (int32_t)(32000.0f * sinf(want_a + off));
                    g_test_stick_until = now + 4;
                }
            }
        }
    }
    {   // test hook: LARECOMP_COOP_TEST_POS="<ticks>:<x>,<y>,<z>" puts Link there once, <ticks> presented frames after he first exists (walking into an event's trigger)
        static int at = -1, ticks, puts, arrived;
        static uint64_t seen;
        uint64_t player = rd64(PLAYER);
        if (player && rd64(player) != PLAYER_VTABLE) player = 0;
        static float tp[3];
        if (at < 0) { const char *e = getenv("LARECOMP_COOP_TEST_POS"); at = 0; if (e) sscanf(e, "%d:%f,%f,%f", &at, &tp[0], &tp[1], &tp[2]); }
        // (again every 300 frames while he is still far off, at most 3 frames each: a put during the load is overwritten)
        float dx = player ? lp0(player, 0) - tp[0] : 0, dz = player ? lp0(player, 2) - tp[2] : 0;
        if (puts && player && dx * dx + dz * dz <= 800.0f * 800.0f) arrived = 1;   // (once: the scene may walk him away)
        if (at > 0 && !arrived && player && renderer_present_count() != seen && (seen = renderer_present_count()) && ++ticks >= at && (ticks - at) % 300 < 3 && puts < 30 && dx * dx + dz * dz > 800.0f * 800.0f) { puts++; for (int i = 0; i < 3; i++) *(volatile float *)(uintptr_t)(player + A_POSITION + 4 * i) = tp[i]; LOG("[avatar] test: Link put at %.0f %.0f %.0f (tick %d)\n", tp[0], tp[1], tp[2], ticks); }
        if (at > 0 && player && ticks && ticks % 120 == 0) LOG("[avatar] test: tick %d, Link at %.0f %.0f %.0f, puppet %#llx\n", ticks, *(volatile float *)(uintptr_t)(player + A_POSITION), *(volatile float *)(uintptr_t)(player + A_POSITION + 4), *(volatile float *)(uintptr_t)(player + A_POSITION + 8), (unsigned long long)g_avs[0].actor);
    }
    if (g_is_skyward_100) log_events();
    if (!on || !g_is_skyward_100) return;
    uint64_t frame = renderer_present_count();
    if (frame == g_last_frame) return;
    g_last_frame = frame;
    if (frame < from_frame) return;
    { static int diag = -1; static uint64_t last; if (diag < 0) { const char *d = getenv("LARECOMP_COOP_AVATAR_DIAG"); diag = d && *d == '1'; }
      if (diag && rd64(PLAYER) && frame - last >= 600) { last = frame; dump_arcs(c); } }

    uint64_t player = rd64(PLAYER);
    if (!player || rd64(player) != PLAYER_VTABLE) { for (g_ai = 0; g_ai < 2; g_ai++) forget("no Link"); g_ai = 0; return; }
    char stage[8];
    int8_t room = 0, layer = 0;
    if (!coop_sshd_live_stage(stage, &room, &layer)) return;
    for (g_ai = 0; g_ai < 2; g_ai++) {
    if (g_av.actor && (player != g_av.player || memcmp(stage, g_av.stage, 8) || room != g_av.room)) { forget("stage / room / Link changed"); }
    if (g_av.actor && !actor_alive()) {
        LOG("[avatar] frame %llu: actor %#llx died after %llu frames: %s\n", (unsigned long long)frame, (unsigned long long)g_av.actor,
            (unsigned long long)(frame - g_spawn_frame), g_dead_why);
        forget("no longer alive");
    }
    }
    g_ai = 0;

    CoopSshdView v;
    bool want = false;
    float pos[3] = {0, 0, 0};
    float yaw = 0;
    float lp[3];
    for (int i = 0; i < 3; i++) lp[i] = *(volatile float *)(uintptr_t)(player + A_POSITION + 4 * i);
    if (mesh_mode) {
        want = coop_skin_zelda_wanted() && zskin_partner_world(pos);
        yaw = 0;
        { static float ty = -100; if (ty < -99) { const char *e2 = getenv("LARECOMP_COOP_PUPPET_YAW"); ty = e2 ? (float)atof(e2) : 0; } yaw = ty; }   // (research: turn her NPC, e.g. to see her own face)
    } else if (test == 2 && coop_sshd_view(&v) && v.have_self) {  // (proof mode: stand 220 units ahead of Link and 60 to his left, whatever the partner does)
        float fx = sinf(v.self_yaw), fz = cosf(v.self_yaw);
        pos[0] = lp[0] + 220.0f * fx + 60.0f * fz;
        pos[1] = lp[1];
        pos[2] = lp[2] + 220.0f * fz - 60.0f * fx;
        yaw = v.self_yaw + 3.14159f;
        want = true;
    } else if (coop_sshd_view(&v) && v.have_partner && v.same_stage && v.partner_age_s < 3.0f) {
        memcpy(pos, v.partner_pos, sizeof pos);
        yaw = v.partner_yaw;
        want = true;
        static uint64_t last_src_log;
        if (frame - last_src_log > 600) {
            last_src_log = frame;
            LOG("[avatar] frame %llu: following the partner (%s) at %.0f %.0f %.0f, Link at %.0f %.0f %.0f\n", (unsigned long long)frame, v.partner_stage, pos[0], pos[1], pos[2], lp[0], lp[1], lp[2]);
        }
    } else if (test) {
        float t = (float)frame / 60.0f;
        pos[0] = lp[0] + 300.0f * sinf(t * 0.6f);
        pos[1] = lp[1];
        pos[2] = lp[2] + 300.0f * cosf(t * 0.6f);
        yaw = t * 0.6f + 3.14159f;
        want = true;
    }
    bool event = false;
    uint64_t em = rd64(EVENT_MGR);
    int st = em >= GUEST_LO && em < GUEST_HI ? (int)rd32(em + 0x248) : 0;
    if (mesh_mode) {   // Events: the figures stay, except where the story's own Zelda is about: a scene looks for her, and ours never acts.
        // LARECOMP_COOP_PUPPET_EVENTS: 0 = none in any event and for 30 frames after (the partner is then Link in pink in every talk), 1 = always there, 2 = this rule (default)
        static uint64_t last_event, looked;
        static int keep = -1;
        static bool real;
        if (keep < 0) { const char *e = getenv("LARECOMP_COOP_PUPPET_EVENTS"); keep = e && *e ? atoi(e) : 2; }
        const bool on_now = st != 0 && st != 7;
        if (on_now) {
            if (keep == 2 && (!last_event || frame > last_event + 1 || frame >= looked + 10)) {
                const bool r = real_zelda(player);
                if (r != real) LOG("[avatar] frame %llu: %s\n", (unsigned long long)frame, r ? "the story's Zelda is in this scene: ours step aside" : "the story's Zelda is not in this scene");
                real = r, looked = frame;
            }
            last_event = frame;
        }
        event = last_event && frame < last_event + 30 && (keep == 0 || (keep == 2 && real));
        if (!event && !on_now) real = false;
        if (event) want = false;
        zskin_puppet_away(event);
    }
    pos[1] += yoff;
    g_ai = 0;
    drive(c, want, pos, sshd_rad_to_angle(yaw), frame, player, stage, room, profile, params, retry_ms, "partner gone or in another stage");
    if (mesh_mode) {   // the local player appears as Zelda: her own Zelda NPC, above her Link (its pieces get her Link's bones in the renderer)
        float up = 0, sp[3] = {lp[0], lp[1], lp[2]};
        bool sw = zskin_self_wanted(&up) && !event;
        sp[1] += up;
        g_ai = 1;
        drive(c, sw, sp, sshd_rad_to_angle(0), frame, player, stage, room, 223, 0x053ffdff, 2000, "the player no longer appears as Zelda");
        g_ai = 0;
    }
}

// (for the stall report: are the figures this co-op makes alive just now?)
void coop_avatar_figures(uint64_t out[2]) { out[0] = g_avs[0].actor, out[1] = g_avs[1].actor; }
