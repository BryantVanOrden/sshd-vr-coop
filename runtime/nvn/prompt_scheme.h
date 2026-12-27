// Which controls the button prompts name, and which Touch picture stands for a Switch input. Pure decisions: sshd/tests/test_prompts.c.
// The table and why: sshd/docs/button-prompts.md.
#pragma once
#include <stdbool.h>
#include <stdlib.h>

#include "../settings.h"
#include "prompt_icons.h"

enum { PAD_NINTENDO, PAD_XBOX, PAD_PLAYSTATION, PAD_STEAM };  // (input_pad_family; Nintendo also: a pad SDL does not name)

// Which the player used last: a controller (a button, a clear stick or trigger movement) or the keyboard and mouse (a key, a mouse button, a clear mouse
// movement). A short hold: the other one takes over only after the one in use has been quiet for PROMPT_HOLD_MS, so touching both does not flicker.
enum { USE_NONE, USE_PAD, USE_KEYS };
#define PROMPT_HOLD_MS 700
typedef struct { int device; unsigned long long last_ms; } PromptUse;
static inline int prompt_use(PromptUse *u, int device, unsigned long long now_ms) {
    if (device != USE_NONE && (u->device == device || u->device == USE_NONE || now_ms - u->last_ms >= PROMPT_HOLD_MS)) u->device = device, u->last_ms = now_ms;
    return u->device;
}
// The controller's pictures (not the keys'): one is there, and the keyboard and mouse were not the last thing used
static inline bool prompt_pad_in_use(bool connected, int device) { return connected && device != USE_KEYS; }

// Valve's older controller (2015: two trackpads, one stick, A B X Y, two grips; wired 0x1102, its dongle 0x1142) shows the newer layout's pictures
// today. It would be one more row in the table of sshd/docs/button-prompts.md; this is how it is told apart.
static inline bool prompt_steam_old(unsigned vendor, unsigned product) { return vendor == 0x28de && (product == 0x1102 || product == 0x1142); }

// With mouse controls on (runtime/hle/input.c mouse_input), where the mouse does what a key would: the icon's key code (512 + SDL mouse button, or
// PROMPT_MOUSE_MOVE), 0 = show the bound key. ls / rs: the glyph of that stick pressed; look: the right stick.
#define PROMPT_MOUSE_MOVE 528
static inline int prompt_mouse_key(int role, bool ls_press, bool rs_press) {
    if (role == R_ZL || ls_press) return 512 + 3;   // right button: target, shield bash
    if (rs_press) return 512 + 2;                   // middle button: thrust
    if (role == L_RS) return PROMPT_MOUSE_MOVE;
    return 0;
}

// SDL's controller type does not know Valve's controllers. 0x11ff is Steam Input's stand-in pad: whatever it is made of, it reports and labels as an Xbox pad.
static inline int prompt_family(int sdl_family, unsigned vendor, unsigned product) {
    return vendor == 0x28de && product != 0x11ff ? PAD_STEAM : sdl_family;
}

// setting: PROMPTS_*; test: LARECOMP_PROMPTS is in force (it wins even in VR); vr: a stereo session, where the Touch controllers are what is held;
// pad: a controller SDL sees is connected (none: the keyboard's keys)
static inline int prompt_scheme(int setting, bool test, bool vr, bool pad, int family) {
    if (vr && !test) return STYLE_TOUCH;
    switch (setting) {
    case PROMPTS_NINTENDO: return STYLE_NINTENDO;
    case PROMPTS_XBOX: return STYLE_XBOX;
    case PROMPTS_PLAYSTATION: return STYLE_PS;
    case PROMPTS_KEYBOARD: return STYLE_KEYBOARD;
    case PROMPTS_TOUCH: return STYLE_TOUCH;
    case PROMPTS_STEAM: return STYLE_STEAM;
    }
    if (!pad) return STYLE_KEYBOARD;
    return family == PAD_XBOX ? STYLE_XBOX : family == PAD_PLAYSTATION ? STYLE_PS : family == PAD_STEAM ? STYLE_STEAM : STYLE_NINTENDO;
}

// The Touch picture (prompt_icons.h label) for a glyph of `role` (R_* / L_*: a Switch input); 0: no Touch control does it, the game's own picture stays.
// riding: on the Loftwing the left X is the game's X (runtime/xr/xr_controls.c), on foot X is the right grip at the hip.
static inline int prompt_touch_label(int role, bool riding) {
    if (role == R_X) return riding ? L_TOUCH_X : R_X;
    if (role >= R_A && role <= R_MINUS) return role;
    if (role == L_LS || role == L_RS) return role;
    if (role == L_DUP) return L_ARM_UP;
    if (role == L_DDOWN) return L_ARM_DOWN;
    return 0;
}
