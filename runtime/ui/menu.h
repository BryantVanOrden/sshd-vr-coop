// In-game overlay menu (Dear ImGui). Open with F1 / Esc, or Minus+Plus (Back+Start) on a controller.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

// Main (UI) thread: returns true if the event was consumed by the menu (the game must not see it).
bool menu_handle_event(const SDL_Event *e);
bool menu_is_open(void);
// Main thread: apply window requests (fullscreen) made from the menu.
void menu_apply_window_requests(void *sdl_window);

#if defined(__APPLE__) && defined(__OBJC__)
// Render thread: draw the overlay into the drawable after the game image (no-op while closed).
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target);
#elif !defined(__APPLE__)
// Render thread, inside the window image's rendering (Vulkan command buffer cmd).
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h);
#endif

// VR (runtime/xr/xr_comfort.h): where the overlay goes inside the window image for the next menu_render. rects = n x {x, y, w, h} in window pixels (one per eye in the
// side-by-side preview, one for a single eye image); aspect = the shape the overlay is LAID OUT in (16:9). The overlay is laid out in a virtual display of the first rect's
// width, then stretched into each rect (the eye image may be drawn to a field of another shape). n = 0 / NULL: the whole window as before. Render thread, per frame.
void menu_set_vr_rects(const float *rects, int n, float aspect);

#ifdef __cplusplus
}
#endif
