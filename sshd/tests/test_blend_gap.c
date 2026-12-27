// The blend gap's time rule (runtime/xr/xr_blend_gap.h): only in a running blend, never longer than the blend's own time plus a second.
#include <stdio.h>
#include "xr/xr_blend_gap.h"
static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main(void) {
    // a normal blend out of first person, 0.5 s = 30 presents: the gap is exactly the presents with 0.35 <= b < 0.9
    {   XrBlendGap g = {0}; uint64_t now = 1000; int in = 0;
        for (int i = 0; i <= 30; i++, now++) { float b = 1.0f - (float)i / 30.0f; bool r = xr_blend_gap_step(&g, true, b, now, 0.5f); in += r; CHECK(r == (b >= 0.35f && b < 0.9f), "running blend, b %.2f: gap %d", (double)b, r); }
        CHECK(in >= 15 && in <= 18, "running blend: the gap lasted %d presents (about 16 wanted)", in);
        for (int i = 0; i < 200; i++, now++) CHECK(!xr_blend_gap_step(&g, true, 0.0f, now, 0.5f), "third person: gap");
    }
    // a blend that stops at 0.6 (pause, loading, a cut): the gap lets go within 30 presents and stays off for as long as it is stuck
    {   XrBlendGap g = {0}; uint64_t now = 5000; int last = -1;
        for (int i = 0; i <= 12; i++, now++) xr_blend_gap_step(&g, true, 1.0f - (float)i / 30.0f, now, 0.5f);
        for (int i = 0; i < 2000; i++, now++) { if (xr_blend_gap_step(&g, true, 0.6f, now, 0.5f)) last = i; }
        CHECK(last >= 0 && last <= 30, "stuck blend: the gap went on for %d presents after the value stopped (at most 30)", last);
        // ... and when the blend runs again it counts again
        CHECK(xr_blend_gap_step(&g, true, 0.55f, now, 0.5f), "stuck blend that moves again: no gap");
    }
    // a value that keeps wobbling inside the window: the cap (the blend's time + 1 s = 90 presents for 0.5 s) ends it
    {   XrBlendGap g = {0}; uint64_t now = 9000; int last = -1;
        for (int i = 0; i < 2000; i++, now++) { if (xr_blend_gap_step(&g, true, 0.5f + ((i & 1) ? 0.01f : 0.0f), now, 0.5f)) last = i; }
        CHECK(last >= 60 && last <= 90, "wobbling blend: the gap went on for %d presents (cap 90)", last);
    }
    // the slow test blend (12 s): the gap may last its 6.6 s
    {   XrBlendGap g = {0}; uint64_t now = 20000; int in = 0;
        for (int i = 0; i <= 720; i++, now++) in += xr_blend_gap_step(&g, true, 1.0f - (float)i / 720.0f, now, 12.0f);
        CHECK(in >= 380 && in <= 400, "12 s blend: the gap lasted %d presents (about 396 wanted)", in);
    }
    // not in first person / the game's aim mode / arms shown: never
    {   XrBlendGap g = {0}; uint64_t now = 30000;
        for (int i = 0; i <= 30; i++, now++) CHECK(!xr_blend_gap_step(&g, false, 1.0f - (float)i / 30.0f, now, 0.5f), "outside the window: gap");
    }
    printf("test_blend_gap: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
