// VR menu glue (runtime/ui/menu.mm "VR" tab, runtime/xr/xr_quest_input.c): requests that cross threads. Platform neutral.
//   menu toggle : the Touch controllers (xr frame thread) ask, the overlay menu (render thread) opens / closes itself
//   recenter    : the VR tab's "Recenter now" and both sticks held 1 s: first person's base heading, and (Quest) the hands' reference yaw + the stereo reference
#include <stdatomic.h>
#include <stdbool.h>
#include "xr_vrcfg.h"

extern void xr_fp_recenter(void);   // xr_firstperson.c

static _Atomic int g_menu_toggle, g_recenter, g_card_capable;
void xr_vrcfg_set_card_capable(bool on) { atomic_store(&g_card_capable, on ? 1 : 0); }
bool xr_vrcfg_card_capable(void) { return atomic_load(&g_card_capable) != 0; }

void xr_vrcfg_menu_toggle_request(void) { atomic_store(&g_menu_toggle, 1); }
bool xr_vrcfg_menu_toggle_take(void) { return atomic_exchange(&g_menu_toggle, 0) != 0; }
void xr_vrcfg_recenter(void) {
    xr_fp_recenter();
    atomic_store(&g_recenter, 1);
}
bool xr_vrcfg_recenter_take(void) { return atomic_exchange(&g_recenter, 0) != 0; }
