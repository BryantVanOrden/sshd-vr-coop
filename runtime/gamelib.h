// The recompiled game code: a library built from the player's own game files (`make gen` + `make` in a source
// checkout, the start screen's setup otherwise; runtime/gamebuild.c) and loaded at startup (runtime/gamelib.c).
// Nothing from the game ships with the app.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"

#if defined(_WIN32)
#define GAMELIB_NAME "skygame.dll"
#define GAMELIB_EXPORT __declspec(dllexport)
#elif defined(__APPLE__)
#define GAMELIB_NAME "skygame.dylib"
#define GAMELIB_EXPORT __attribute__((visibility("default")))
#elif defined(__ANDROID__)
#define GAMELIB_NAME "libskygame.so"
#define GAMELIB_EXPORT __attribute__((visibility("default")))
#else
#define GAMELIB_NAME "skygame.so"
#define GAMELIB_EXPORT __attribute__((visibility("default")))
#endif

// GAMELIB_ID (-D, from the Makefile): a hash of the generator and the headers the game code is compiled against. A
// library built with another one is rebuilt, not loaded.
// Android is the one place the guest window moves (rt.h RT_DYN_BASE): its runtime only loads game code generated with
// gen.py --dyn-base (ABI 5, an id ending in "-dyn", skygame_set_guest_base), and every other runtime only code
// generated without it (ABI 4): neither can load the other's by mistake.
#define GAMELIB_ABI_FIXED 4
#define GAMELIB_ABI_DYN 5
#if defined(__ANDROID__) && !defined(_WIN32)
#define GAMELIB_ABI GAMELIB_ABI_DYN
#define GAMELIB_DEFAULT_ID "22a4b9fe650c1801-dyn"
#else
#define GAMELIB_ABI GAMELIB_ABI_FIXED
#define GAMELIB_DEFAULT_ID "22a4b9fe650c1801"
#endif
#ifndef GAMELIB_ID
#define GAMELIB_ID GAMELIB_DEFAULT_ID
#endif

typedef struct {
    uint32_t abi;    // GAMELIB_ABI
    const char *id;  // GAMELIB_ID
    const uint64_t *main_addrs, *sdk_addrs, *subsdk0_addrs, *subsdk1_addrs, *subsdk8_addrs;
    const GuestFn *main_fns, *sdk_fns, *subsdk0_fns, *subsdk1_fns, *subsdk8_fns;
    const uint64_t *main_count, *sdk_count, *subsdk0_count, *subsdk1_count, *subsdk8_count;
    const uint32_t *subsdk8_interior;  // subsdk8's functions can be entered at any instruction (gen.py --interior)
} GameLibTables;

// The library's one exported function (tools/gamelib_entry.c).
typedef const GameLibTables *(*GameLibEntry)(void);
#define GAMELIB_ENTRY "lasgame_tables"

#ifdef __cplusplus
extern "C" {
#endif

// Loads the game code for the game files in game_dir (once; later calls return the first result). Looks at
// LARECOMP_GAME_LIB, next to the executable (a source checkout's build/), then game_dir. false: why says what's wrong.
bool gamelib_load(const char *game_dir, char *why, size_t why_size);
// The tables of the loaded library (NULL before gamelib_load succeeds).
const GameLibTables *gamelib_tables(void);
// True when a library usable with this build is in one of those places (without loading it).
bool gamelib_present(const char *game_dir);

#ifdef __cplusplus
}
#endif
