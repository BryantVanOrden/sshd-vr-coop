// See xr_vrcfg.c.
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
// The Quest path (controllers + the card swapchain) is live: the VR menu may be a hand card (otherwise it stays on the flat screen / preview as before)
void xr_vrcfg_set_card_capable(bool on);
bool xr_vrcfg_card_capable(void);
void xr_vrcfg_menu_toggle_request(void);   // any thread: left X held 1 s
bool xr_vrcfg_menu_toggle_take(void);      // the menu (render thread): was it asked
void xr_vrcfg_recenter(void);              // any thread: recenter now (first person base heading; the Quest path re-references the hands and the stereo view)
bool xr_vrcfg_recenter_take(void);         // the Quest input: do it now
#ifdef __cplusplus
}
#endif
