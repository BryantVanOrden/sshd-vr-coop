// sshd-quest Quest flavor: the stream CLIENT. With LARECOMP_SSHD_STREAM=client (or the setting `stream_client = 1`) the app does not start the game: it connects to a
// compute host (a PC running LARECOMP_SSHD_STREAM=host, runtime/xr/xr_stream_win.c), decodes its side-by-side H.265 with the NDK MediaCodec into an Android Surface that
// is an OpenXR swapchain (XR_KHR_android_surface_swapchain) and submits it as a projection layer carrying the pose and field each picture was rendered for, so the
// compositor reprojects it to the newest head pose. POSEs (head, eyes, both controllers, buttons) go back at the display rate. xr_client.c; ported from the sister Breath of the Wild project's xr_client.c.
// Compiled only with SKY_XR.
#pragma once
#ifdef SKY_XR
#include <stdbool.h>
#include <stdint.h>
#include <openxr/openxr.h>

#ifdef __cplusplus
extern "C" {
#endif

// What xr.c's frame thread hands the client each display frame (after xrWaitFrame and xrBeginFrame).
typedef struct {
    XrInstance inst;
    XrSession session;
    XrSpace base, view;       // the reference spaces: LOCAL, VIEW
    XrTime display;           // the predicted display time of this frame
    XrDuration period;        // the display period
    bool should_render;
    uint32_t recenter;        // counts reference-space-change events (the Oculus button's recenter)
} XrClientCtx;
// The client fills `layers` (at most `max`; the pointers stay valid until the next call) and returns how many. The frame thread then ends the frame.
typedef uint32_t (*XrClientFrameFn)(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers, uint32_t max);

// (xr.c)
void xr_client_prepare(void);                  // before xr_init: the instance also enables XR_KHR_android_surface_swapchain; no game swapchain is made
void xr_client_install(XrClientFrameFn fn);    // after xr_session_create: the frame thread calls fn instead of showing the game's screen
bool xr_client_has_surface_swapchain(void);
void xr_client_abort(void);                    // the client could not start: drop the instance and the client mode so the normal start works
void xr_client_request_exit(const char *why);  // the app leaves (SDL_EVENT_QUIT)

// (xr_client.c, called from main.c)
bool stream_client_wanted(void);               // LARECOMP_SSHD_STREAM=client, or the setting stream_client
// Runs the client until the user leaves. 0: it ran and ended (the caller ends the process). Non-zero: it could not start (one log line says why): the caller goes on
// with the normal quest flavor (screen mode / standalone).
int stream_client_run(void);
bool stream_client_needs_start_screen(void);  // the start screen still has to ask which save folder is the player's

#ifdef __cplusplus
}
#endif
#endif
