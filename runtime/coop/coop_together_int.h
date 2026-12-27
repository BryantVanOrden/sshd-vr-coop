// Internal to runtime/coop/coop_together*.c: what the core (coop_together.c) gives the realm (coop_realm.c) and boss (coop_boss.c) parts.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../hle.h"
#include "../../sshd/coop/sshd_together.h"

// ---- guest layout, Switch 1.0.0 (see coop_enemy.c / coop_flags.c for where each was measured)
#define TG_PLAYER (MAIN_BASE + 0x1826AD0ull)
#define TG_PLAYER_VTABLE (MAIN_BASE + 0x1637D28ull)
#define TG_PLAYER_CENTRE (MAIN_BASE + 0x1829a30ull)
#define TG_M_ITEM (MAIN_BASE + 0x182e168ull)  // ItemflagManager::sInstance
#define TG_VT_SETVAL 0x48                     // vtable slot: setFlagOrCounterToValue(id, value)
#define TG_A_PROFILE 0x10
#define TG_A_LIFE 0x12
#define TG_A_DELETE 0x13
#define TG_A_PARAMS1 0xc
#define TG_A_ACTOR_LIST 0x40
#define TG_A_SPAWN 0x120
#define TG_A_PARAMS2 0x12c
#define TG_A_OBJID 0x136
#define TG_A_ROT 0x13c
#define TG_A_POS 0x144
#define TG_A_ROOM 0x17c
#define TG_A_HP 0x42e  // dAcEnBase_c::mHealth (the Wii decomp's 0x342 plus the Switch's wider base classes; the enemy sharing measured it on enemies, the probe checks it on bosses)

// the profile ids are the decomp's fProfile::PROFILE_NAME_e (f_profile_name.h), the same numbers the Switch build uses
#define TG_PROF_E_SIREN 345      // Silent Realm guardian
#define TG_PROF_SIREN_TAG 634    // dTgSiren_c: the realm's timer and tear bookkeeping
#define TG_PROF_ITEM 641         // dAcItem_c: tears, light fruit, everything lying on the ground
#define TG_PROF_OBJ_WARP 522     // trial gate and other warps
#define TG_PROF_TAG_DEFEAT_BOSS 637
#define TG_ITEM_TEAR_FIRST 43    // ITEM_FARORE_TEAR, DIN, NAYRU, SACRED
#define TG_ITEM_TEAR_LAST 46
#define TG_ITEM_LIGHT_FRUIT 47
#define TG_COUNTER_TEARS 500     // TearCounter (item counter 0x1f4, max 15)

typedef struct {
    uint64_t ms, frame;
    char stage[8];
    uint16_t stage_hash;
    int kind;               // SSHD_STAGE_*
    bool partner_here;      // the partner is connected and in this very stage (fresh state)
    float partner[3];
    uint8_t mine, theirs, eff;  // modes (SSHD_TOG_*): mine, announced by the partner, both
    bool host;
    Cpu *cpu;               // valid inside a tick
    int log_mode;           // 0 quiet (normal play), 1 probe (LARECOMP_COOP_TOG_PROBE)
    bool test_only;         // LARECOMP_COOP_TOGETHER=log: probes only, nothing is written into the game
} TgCtx;
extern TgCtx g_tg;

// memory
uint64_t tg_rd64(uint64_t a);
uint32_t tg_rd32(uint64_t a);
uint16_t tg_rd16(uint64_t a);
uint8_t tg_rd8(uint64_t a);
void tg_wr16(uint64_t a, uint16_t v);
void tg_wr8(uint64_t a, uint8_t v);
float *tg_fp(uint64_t a);
bool tg_guest_ptr(uint64_t p);
// the live actor list (every running actor, lifecycle 1), refreshed by the core every 250 ms while it matters: tg_list_fresh is true on the tick that refreshed it
#define TG_MAXACT 2048
const uint64_t *tg_list(int *n);
bool tg_list_fresh(void);
bool tg_alive(uint64_t a);
uint64_t tg_player(void);                     // Link's actor or 0
uint32_t tg_actor_key(uint64_t a);            // sshd_enemy_key of the actor (profile, room, placement id, params2, spawn cell)
// item flags / counters (the shared ItemflagManager)
uint16_t tg_item_value(unsigned id);          // 0xffff = not readable
bool tg_item_set(unsigned id, uint16_t v);    // a guest call (setFlagOrCounterToValue); only inside a tick
// putting my Link next to a place (test driver): the position copies move together, as coop_enemy's GOTO test does
void tg_move_link_near(const float to[3], float dist);
// a raw dump of guest memory for offline offset hunting (LARECOMP_COOP_TOG_DUMP=<dir>): <dir>/<tag>.bin
void tg_dump(const char *tag, uint64_t addr, size_t n);
bool tg_send(uint16_t type, const void *d, int len);
void tg_toast(const char *text);
unsigned tg_logbudget(unsigned *counter, unsigned max);

// the parts
void tg_realm_stage_changed(const char *from, const char *to);
void tg_realm_tick(void);
void tg_realm_rx(const uint8_t *d, int len, uint64_t at);
void tg_realm_partner_arrived(void);
void tg_boss_stage_changed(const char *from, const char *to);
void tg_boss_tick(void);
void tg_boss_rx(const uint8_t *d, int len, uint64_t at);
void tg_boss_partner_arrived(void);
// mini-boss rooms (coop_miniroom.c)
void tg_room_stage_changed(const char *from, const char *to);
void tg_room_tick(void);
bool tg_room_flag_is_enemy_tag(uint16_t id);  // a live "all enemies dead" tag writes this scene flag (walks the actor list now)
