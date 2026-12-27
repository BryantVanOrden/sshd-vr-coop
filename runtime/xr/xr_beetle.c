// sshd-quest VR: the Beetle's actor (see xr_beetle.h). The actor is known by its state ids: every actor of this game keeps its state as a pointer to a StateID object whose name is
// "<class>::StateID_<state>" (runtime/coop/coop_enemy.c), and the Beetle's class is dAcBoomerang_c. It is looked for in the list of all actors (Link's list node, coop_enemy.c's offsets)
// while Link is in the Beetle's action; the word in the actor that holds the current state is remembered with it. LARECOMP_SSHD_BEETLE_LOG=<n>: what was found, and every n frames its state and place.
#include "xr_beetle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"

#define PLAYER (MAIN_BASE + 0x1826AD0ull)
#define PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define A_PROFILE 0x10
#define A_LIFE 0x12
#define A_ACTOR_LIST 0x40
#define A_ROT 0x13c
#define A_POS 0x144
#define SCAN_BYTES 0x2000
#define PREFIX "dAcBoomerang_c::StateID_"

extern uint64_t renderer_present_count(void);

static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }

// the state's name when `id` is one of the Beetle's StateID objects
static const char *beetle_state(uint64_t id) {
    if (!gp(id) || id < MAIN_BASE) return NULL;
    uint64_t np = rd64(id + 8);
    if (np < MAIN_BASE || np >= MAIN_BASE + 0x2000000ull) return NULL;   // (the name is a string of the game's own image)
    const char *s = (const char *)(uintptr_t)np;
    return strncmp(s, PREFIX, sizeof PREFIX - 1) ? NULL : s + sizeof PREFIX - 1;
}

static struct { uint64_t actor, vt; unsigned off; uint16_t profile; uint64_t looked; } B;

static bool known(void) {
    return B.actor && gp(B.actor) && rd64(B.actor) == B.vt && *(volatile uint8_t *)(uintptr_t)(B.actor + A_LIFE) == 1 && *(volatile uint16_t *)(uintptr_t)(B.actor + A_PROFILE) == B.profile && beetle_state(rd64(B.actor + B.off));
}

static void find(void) {
    uint64_t pl = rd64(PLAYER);
    if (!gp(pl) || rd64(pl) != PLAYER_VTABLE) return;
    uint64_t n = pl + A_ACTOR_LIST;
    for (int i = 0; i < 8192 && gp(rd64(n + 8)); i++) n = rd64(n + 8);
    for (int i = 0; i < 8192 && gp(n); i++, n = rd64(n)) {
        uint64_t a = rd64(n + 16);
        if (!gp(a) || a == pl || *(volatile uint8_t *)(uintptr_t)(a + A_LIFE) != 1) continue;
        uint16_t profile = *(volatile uint16_t *)(uintptr_t)(a + A_PROFILE);
        if (B.profile && profile != B.profile) continue;   // (once known, only its kind)
        for (unsigned off = 0x300; off < SCAN_BYTES; off += 8) {
            if (!beetle_state(rd64(a + off))) continue;
            B.actor = a, B.vt = rd64(a), B.off = off, B.profile = profile;
            LOG("[xr_beetle] the Beetle: actor %llx, profile %u, vtable main+%llx, state at +%#x (\"%s\")\n", (unsigned long long)a, profile, (unsigned long long)(B.vt - MAIN_BASE), off, beetle_state(rd64(a + off)));
            return;
        }
    }
}

bool xr_beetle_read(XrBeetle *b, bool look) {
    uint64_t now = renderer_present_count();
    if (!known()) {
        B.actor = 0;
        if (!look || (B.looked && now < B.looked + 10)) return false;
        B.looked = now;
        find();
        if (!known()) return false;
    }
    b->actor = B.actor;
    memcpy(b->pos, (const void *)(uintptr_t)(B.actor + A_POS), 12);
    memcpy(b->rot, (const void *)(uintptr_t)(B.actor + A_ROT), 6);
    const char *s = beetle_state(rd64(B.actor + B.off));
    size_t l = strnlen(s, sizeof b->state - 1);
    memcpy(b->state, s, l), b->state[l] = 0;

    static int every = -1;
    static uint64_t last;
    if (every < 0) { const char *e = getenv("LARECOMP_SSHD_BEETLE_LOG"); every = e ? atoi(e) : 0; }
    if (every > 0 && now >= last + (uint64_t)every) {
        last = now;
        char ids[200]; int n = 0; ids[0] = 0;   // (every word of the actor that holds one of its states: which of them is the current one)
        for (unsigned off = 0x300; off < SCAN_BYTES && n < 160; off += 8) { const char *t = beetle_state(rd64(B.actor + off)); if (t) n += snprintf(ids + n, sizeof ids - (size_t)n, " +%x=%s", off, t); }
        LOG("[xr_beetle] f%llu pos %.0f %.0f %.0f rot %d %d %d |%s\n", (unsigned long long)now, (double)b->pos[0], (double)b->pos[1], (double)b->pos[2], b->rot[0], b->rot[1], b->rot[2], ids);
    }
    return true;
}
