// press_gate.h: a page takes only new presses, and one press of A stays what it began as.
#include <stdio.h>
#include "../../runtime/ui/press_gate.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) failed++, printf("FAIL line %d: %s\n", __LINE__, #x); } while (0)

static PressGate g;
static uint64_t b;
static int32_t x, y;
static void look(uint64_t buttons, int32_t lx, int32_t ly) { b = buttons, x = lx, y = ly; press_gate_filter(&g, &b, &x, &y); }

int main(void) {
    const uint64_t A = 1, BACK = 2, ZR = 1u << 9, DOWN = 1u << 15;
    look(A, 0, 0);
    CHECK(b == A);
    const uint64_t each[] = {A, BACK, ZR, DOWN};
    for (int i = 0; i < 4; i++) {   // held across a page change: nothing until it has been let go
        press_gate_close(&g);
        for (int f = 0; f < 100; f++) { look(each[i], 0, 0); CHECK(b == 0); }
        look(0, 0, 0);
        CHECK(b == 0);
        look(each[i], 0, 0);
        CHECK(b == each[i]);
    }
    press_gate_close(&g);
    look(ZR, 0, 0);
    look(ZR | A, 0, 0);
    CHECK(b == A);                       // another button, pressed on the new page, counts at once
    look(0, 0, 0);
    press_gate_close(&g);
    look(0, 0, 0);
    look(A, 0, 0);
    CHECK(b == A);                       // nothing was held: the first press counts
    press_gate_close(&g);
    look(0, 30000, -30000);
    CHECK(x == 0 && y == 0);
    look(0, 8000, -30000);               // (shaking below the push mark is not a release)
    look(0, 30000, -30000);
    CHECK(x == 0 && y == 0);
    look(0, -30000, -30000);             // the other way is a new push
    CHECK(x == -30000 && y == 0);
    look(0, 0, 0);
    look(0, 30000, -30000);
    CHECK(x == 30000 && y == -30000);
    // A
    g = (PressGate){0};
    CHECK(press_gate_a(&g, true, true));
    CHECK(press_gate_a(&g, true, false));    // the ray left the card: still the click
    CHECK(g.a_click);
    CHECK(!press_gate_a(&g, false, false));
    CHECK(!press_gate_a(&g, true, false));   // began beside the cards: the navigation's ...
    CHECK(!press_gate_a(&g, true, true));    // ... also when the ray then crosses one
    CHECK(!g.a_click);
    printf("test_press_gate: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
