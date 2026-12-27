// The headset controllers' buttons on a menu (menu.mm xr_pad_nav): every page takes only a press that began while it was shown, and one press of A is one thing from
// its start to its release. Plain C, tested by sshd/tests/test_press_gate.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PRESS_GATE_PUSH 9830      // the stick past this is a direction (0.3, as the menu reads it)
#define PRESS_GATE_REST 6500      // ... and it is let go again only below this (0.2): a held stick that shakes does not count as a new push

typedef struct {
    uint64_t blocked;      // buttons held since before the page was shown
    unsigned stick;        // the same for the stick's four directions
    bool close;            // a new page: whatever is held at the next look is old
    bool a_was, a_click;   // this press of A is the pointer's click (not the navigation's "activate")
} PressGate;

static inline void press_gate_close(PressGate *g) { g->close = true; }

static inline unsigned press_gate_dirs(int32_t lx, int32_t ly, int32_t t) { return (lx > t) | (lx < -t) << 1 | (ly > t) << 2 | (ly < -t) << 3; }

// Once a frame, before anything reads the pad: takes the old presses out.
static inline void press_gate_filter(PressGate *g, uint64_t *b, int32_t *lx, int32_t *ly) {
    if (g->close) g->blocked = *b, g->stick = press_gate_dirs(*lx, *ly, PRESS_GATE_PUSH), g->close = false;
    else g->blocked &= *b, g->stick &= press_gate_dirs(*lx, *ly, PRESS_GATE_REST);
    *b &= ~g->blocked;
    if (g->stick & 3) *lx = 0;
    if (g->stick & 12) *ly = 0;
}

// A is the click if the pointer was on something when it went down, else the navigation's; decided once per press (on_card: that, now). true: the click is held.
static inline bool press_gate_a(PressGate *g, bool a, bool on_card) {
    if (a && !g->a_was) g->a_click = on_card;
    g->a_was = a;
    return a && g->a_click;
}
