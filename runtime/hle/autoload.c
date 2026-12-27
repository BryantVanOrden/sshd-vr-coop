// LARECOMP_AUTOLOAD=<slot>: test hook for Skyward Sword HD 1.0.0. After boot the game loads one quest log and starts it,
// with no menu input. <slot> is the game file's index inside wiiking2.sav (sshd/docs/save-format.md): 0, 1, 2 = File 1,
// 2, 3; 3 or "auto" = the autosave (the row the Quest Logs screen draws on top). Unset: nothing here runs (no override
// is registered). Use and proof: sshd/docs/autoload.md.
//
// How: the game's own title / file-select code does all the work; the hook only answers its questions. Three state
// functions of the title scene poll "was A pressed" through the pad object's virtual trigger test and read the row
// under the cursor from the file-select layout. They are called through pointers, so the dispatcher lets us wrap them
// (hle_override); while one of them runs, the pad's trigger test says yes for A and the layout's cursor field holds
// the wanted row / the Start button. Everything else (copying the slot into the live file, flags, the entrance) is the
// game's code, the same as a player's A press.
//
// Offsets (main, 1.0.0), found by disassembly from the state-id tables (names in .rodata):
//   dTitleMgr_c::executeState_Title            0xecc918   A (0x800) with the title layout ready -> CheckSave -> FileSelect
//   dTitleMgr_c::executeState_OpeningDemo      0xecc5ac   A leaves the attract demo
//   dLytFileSelectMgr_c::executeState_FileSelect 0xc14b30 step (+0x29e8) 0: slot = main layout (+0x638) +0x5dd8 (0..3),
//                                                         A -> FileMgr selected file = slot, slot copied to the live file
//   dLytFileSelectMgr_c::executeState_ContentSelect 0xc15198 step 0: choice = +0x5dd8 (7 = Start, -1 = none), A ->
//                                                         +0x29f0 = (choice == 7), step 1 -> 2 = start the game
//   pad class vtable 0x1686138, slot 6 (0xed5378): bool trigger(mask) = (+0x2c & mask) != 0; A = 0x800 (Wii bit)
//   FileMgr * at 0x2bf9cc0: live file at +0x10, selected file u8 at +0xccf0
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../hle.h"

#define A_TITLE_EXEC (MAIN_BASE + 0xecc918ull)
#define A_DEMO_EXEC (MAIN_BASE + 0xecc5acull)
#define A_FSEL_EXEC (MAIN_BASE + 0xc14b30ull)
#define A_CSEL_EXEC (MAIN_BASE + 0xc15198ull)
#define A_PAD_TRIG (MAIN_BASE + 0xed5378ull)
#define FILE_MGR_PTR (MAIN_BASE + 0x2bf9cc0ull)
#define TITLE_MGR_PTR (MAIN_BASE + 0x2bf9a60ull)  // dTitleMgr_c *, null outside the title scene
#define CUR_SPAWN (MAIN_BASE + 0x2bf98d8ull)      // dScGame_c::currentSpawnInfo: stage name[32], +0x22 room, +0x23 layer
#define NEXT_SPAWN (CUR_SPAWN + 0x2c)              // dScGame_c::nextSpawnInfo (+0x24 entrance, +0x25 night, +0x26 trial)
#define PLAYER_PTR (MAIN_BASE + 0x1826AD0ull)
#define MGR_STEP 0x29e8
#define MGR_START 0x29f0
#define MGR_NEXT_STATE 0x110  // the state id the manager was last asked to change to
#define MGR_MAIN 0x638
#define MAIN_CURSOR 0x5dd8
#define FM_SELECTED 0xccf0
#define SETTLE 20      // calls of a state function before the hook answers (the layout has finished its animation by then: the game waits for it itself)
#define CHOICE_START 7

static int g_row = -1;                  // -1: off
static volatile int g_force_a;          // (game thread) the pad's trigger test answers yes for A
static int g_phase;                     // 0 title, 1 file picked, 2 started, 3 in the world, -1 failed
static int g_calls_fsel, g_calls_csel;
static _Atomic uint64_t g_t0;           // presented frame at which the loaded stage was up (0: not yet)

static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }

static void pad_trig(Cpu *c) {
    if (g_force_a && (c->x[1] & 0x800)) { c->x[0] = 1; return; }
    dispatch_lookup(A_PAD_TRIG)(c);
}

static void title_exec(Cpu *c) {
    static int said;
    if (g_phase == 0) {
        if (!said) { said = 1; LOG("[autoload] title screen: pressing A (slot %d)\n", g_row); }
        g_force_a = 1;
    }
    dispatch_lookup(A_TITLE_EXEC)(c);
    g_force_a = 0;
}
static void demo_exec(Cpu *c) {
    if (g_phase == 0) g_force_a = 1;
    dispatch_lookup(A_DEMO_EXEC)(c);
    g_force_a = 0;
}

static void fsel_exec(Cpu *c) {
    uint64_t self = c->x[0], lyt = rd64(self + MGR_MAIN), fm = rd64(FILE_MGR_PTR);
    bool pick = false;
    if (g_phase == 0 && lyt && fm && rd32(self + MGR_STEP) == 0 && ++g_calls_fsel >= SETTLE) {
        if (g_calls_fsel == SETTLE) LOG("[autoload] file select: cursor %d, picking slot %d\n", (int)rd32(lyt + MAIN_CURSOR), g_row);
        wr32(lyt + MAIN_CURSOR, (uint32_t)g_row);
        g_force_a = 1;
        pick = true;
    }
    uint64_t next0 = rd64(self + MGR_NEXT_STATE);
    dispatch_lookup(A_FSEL_EXEC)(c);
    g_force_a = 0;
    // taken: the step moved on (a message / the mode choice of an empty log) or the next state was requested (ContentIn: the step stays 0)
    if (pick && (rd32(self + MGR_STEP) != 0 || rd64(self + MGR_NEXT_STATE) != next0)) {
        // the game took the slot and copied it into the live file. A used slot goes on to its content screen (next state asked, step still 0); an
        // empty one has just been set up as a new game (its new_file flag is already cleared) and the step moved on to the mode choice / a message.
        if (rd32(self + MGR_STEP) != 0) {
            g_phase = -1;
            LOG("[autoload] FAILED: slot %d is empty (New Adventure) or unusable; nothing loaded, the menu is left as it is\n", g_row);
        } else {
            g_phase = 1;
            LOG("[autoload] slot %d picked (FileMgr selected file %d, stage %.8s)\n", g_row, rd8(fm + FM_SELECTED), (const char *)(uintptr_t)(fm + 0x10 + 0x531c));
        }
    } else if (pick && g_calls_fsel == SETTLE + 600) {
        LOG("[autoload] file select has not taken slot %d after 600 calls (step %u)\n", g_row, rd32(self + MGR_STEP));
    }
}

static void csel_exec(Cpu *c) {
    uint64_t self = c->x[0], lyt = rd64(self + MGR_MAIN);
    bool press = false;
    if (g_phase == 1 && lyt && rd32(self + MGR_STEP) == 0 && ++g_calls_csel >= SETTLE) {
        wr32(lyt + MAIN_CURSOR, CHOICE_START);
        g_force_a = 1;
        press = true;
    }
    dispatch_lookup(A_CSEL_EXEC)(c);
    g_force_a = 0;
    if (press && rd32(self + MGR_STEP) != 0) {
        if (rd32(self + MGR_START) == 1) { g_phase = 2; LOG("[autoload] Start accepted: the game is loading the quest log\n"); }
        else { g_phase = -1; LOG("[autoload] FAILED: the quest log screen did not take Start (start flag %u)\n", rd32(self + MGR_START)); }
    }
}

// boot (runtime/main.c), after the modules are loaded and before any game code runs: overrides must be in place before
// the dispatcher caches the functions' addresses
void autoload_boot(void) {
    const char *e = getenv("LARECOMP_AUTOLOAD");
    g_row = -1; g_phase = 0; g_calls_fsel = g_calls_csel = 0; g_force_a = 0; g_t0 = 0;
    if (!e || !*e || !g_is_skyward_100) return;
    int row = !strcmp(e, "auto") ? 3 : (e[0] >= '0' && e[0] <= '3' && !e[1]) ? e[0] - '0' : -1;
    if (row < 0) { LOG("[autoload] LARECOMP_AUTOLOAD=%s: use 0, 1, 2 (File 1, 2, 3) or 3 / auto (the autosave); off\n", e); return; }
    static bool hooked;
    if (!hooked) {
        hooked = true;
        hle_override(A_PAD_TRIG, pad_trig, "autoload_pad_trig");
        hle_override(A_TITLE_EXEC, title_exec, "autoload_title");
        hle_override(A_DEMO_EXEC, demo_exec, "autoload_demo");
        hle_override(A_FSEL_EXEC, fsel_exec, "autoload_fsel");
        hle_override(A_CSEL_EXEC, csel_exec, "autoload_csel");
    }
    g_row = row;
    LOG("[autoload] on: save slot %d (%s) will be loaded from the title screen\n", row, row == 3 ? "autosave" : "file");
}

// the present frame at which Link first existed in the loaded stage (0 = not yet / no autoload): lets scripts count from there (xr_controls.c: LARECOMP_SSHD_XRCTL_START with LARECOMP_AUTOLOAD_T0)
uint64_t autoload_t0(void) { return g_t0; }
bool sshd_game_in_play(void) { return g_is_skyward_100 && !rd64(TITLE_MGR_PTR) && rd64(PLAYER_PTR); }

// once per presented frame (render thread, runtime/ui/save_editor.mm): reports the loaded stage, then the next few stage changes
void autoload_frame(uint64_t frame) {
    static char last[36];
    static int changes;
    if (g_row < 0 || g_phase < 2) return;
    if (g_phase == 2 && rd64(TITLE_MGR_PTR) && rd64(FILE_MGR_PTR) && rd8(NEXT_SPAWN) &&
        !strncmp((const char *)(uintptr_t)NEXT_SPAWN, (const char *)(uintptr_t)(rd64(FILE_MGR_PTR) + 0x10 + 0x531c), 31)) {  // (the request for the file's stage, not the title's old one)
        // LARECOMP_AUTOLOAD_TRIAL=1 / LARECOMP_AUTOLOAD_LAYER=<n>: the file-select code has asked for the file's stage (nextSpawnInfo; the game copies
        // it to currentSpawnInfo 27-56 frames later); a save cannot say "Silent Realm trial" or pick a layer, so the request is completed here.
        // The trial gate asks for stage S100 / S200 / S300 / S000 with trial 1 and layer 2.
        static int said;
        const char *t = ENV("LARECOMP_AUTOLOAD_TRIAL"), *l = ENV("LARECOMP_AUTOLOAD_LAYER");
        if (t && atoi(t)) *(volatile uint8_t *)(uintptr_t)(NEXT_SPAWN + 0x26) = 1;
        if (l && *l) *(volatile uint8_t *)(uintptr_t)(NEXT_SPAWN + 0x23) = (uint8_t)atoi(l);
        if (!said && ((t && atoi(t)) || (l && *l))) { said = 1; LOG("[autoload] spawn request %s: trial %d layer %d\n", (const char *)(uintptr_t)NEXT_SPAWN, rd8(NEXT_SPAWN + 0x26), rd8(NEXT_SPAWN + 0x23)); }
    }
    if (rd64(TITLE_MGR_PTR) || !rd64(PLAYER_PTR)) return;  // still the title scene / Link not made yet (also between two stages)
    char cur[36];
    memcpy(cur, (const void *)(uintptr_t)CUR_SPAWN, 36);  // name[32], +0x22 room, +0x23 layer
    cur[31] = 0;
    if (g_phase == 2) {
        g_phase = 3;
        g_t0 = frame ? frame : 1;
        changes = 0;
        memcpy(last, cur, sizeof last);
        LOG("[autoload] in the world: stage %s room %d layer %d%s at frame %llu\n", cur, (uint8_t)cur[0x22], (uint8_t)cur[0x23], rd8(CUR_SPAWN + 0x26) ? " trial" : "", (unsigned long long)frame);
    } else if (changes < 8 && (strcmp(cur, last) || cur[0x22] != last[0x22] || cur[0x23] != last[0x23])) {
        changes++;
        memcpy(last, cur, sizeof last);
        LOG("[autoload] stage change: %s room %d layer %d at frame %llu (+%llu)\n", cur, (uint8_t)cur[0x22], (uint8_t)cur[0x23], (unsigned long long)frame, (unsigned long long)(frame - g_t0));
    }
}

// LARECOMP_AUTOLOAD_T0=1: scripted input (LARECOMP_INPUT / LARECOMP_INPUT_FILE, runtime/hle/input.c) counts its frames
// from the frame Link is in the loaded stage, so one script fits every save and machine. Returns false while the
// script must wait; else *frame is rewritten.
bool autoload_script_frame(uint64_t *frame) {
    if (g_row < 0 || !ENV("LARECOMP_AUTOLOAD_T0") || !atoi(ENV("LARECOMP_AUTOLOAD_T0"))) return true;
    uint64_t t0 = g_t0;
    if (!t0 || *frame < t0) return false;
    *frame -= t0;
    return true;
}
