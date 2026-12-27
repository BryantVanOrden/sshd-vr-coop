// The render thread (render_thread.c, sshd/docs/render-thread.md): command list execution and the Vulkan half of present run one
// frame behind the game thread. LARECOMP_RENDER_THREAD=1 turns it on; off, nothing here does anything and every "shared" pair below
// is only ever used through its game copy.
//
// THE RULE for code called from the draw path (exec.c and everything it calls) or from the Vulkan half of present: it runs on the
// render thread while the game thread is already a frame ahead. It may not read what the game thread writes (statics set by game
// hooks or by the game half of present, or the game's own memory: Link, the camera, flags) except through
//  * a shared pair (RTHR_SHARED / rthr_share): two copies of a block of statics, the game's and the render thread's. The game copy
//    is copied into every queued command list and present when it is queued, and into the render copy when the render thread starts
//    that item: the draw path sees what it saw when lists were executed at submit. "up" pairs go the other way at the end of each
//    rendered frame (what the draw path learns for the game: the main camera seen, the first-person head).
//  * rthr_live(): the render thread reading the game's memory directly is reported in check mode (LARECOMP_RENDER_THREAD_CHECK=1).
//    Read it on the game thread (a hook, or a capture function registered with rthr_capture) into a shared pair instead.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern _Thread_local int g_rthr_side;                          // 0: the game's copies (every thread but the render thread), 1: the render thread's
static inline int rthr_side(void) { return g_rthr_side; }
bool rthr_on(void);                                           // the render thread is in use
static inline bool rthr_render(void) { return g_rthr_side != 0; }  // this code runs on the render thread (or for it, inside rthr_pause)

// A block of statics in two copies. up = false: game -> render with each queued item; true: render -> game after each rendered frame.
void rthr_share(void *game, void *render, size_t size, bool up, const char *name);
#define RTHR_SHARE_CTOR(pair, up) \
    __attribute__((constructor)) static void rthr_ctor_##pair(void) { rthr_share(&pair[0], &pair[1], sizeof pair[0], up, #pair); }
// Called on the game thread just before the game copies are copied for a queued item: read the game's memory into a shared pair here.
void rthr_capture(void (*fn)(void));
// Called on the render thread each time a queued item's copies were made current, before the item runs.
void rthr_applied(void (*fn)(void));

// The queue (game thread and others -> render thread), in order. data is copied (at most 96 bytes). snapshot: the item runs with the
// shared pairs as they are now. Returns the item's ticket.
uint64_t rthr_post(void (*fn)(void *), const void *data, size_t size, bool snapshot);
void rthr_wait(uint64_t ticket);       // until that item is done
uint64_t rthr_last_ticket(void);       // of the newest queued item
uint64_t rthr_done_ticket(void);
bool rthr_idle(void);                  // nothing queued or running
// Everything queued is done and the render thread stays idle until rthr_resume: the caller may call the renderer itself
// (rare, stateful paths: re-present under the software keyboard, reboot, screenshots). Nests.
void rthr_pause(void);
void rthr_resume(void);
// Game thread, once per frame (after its present is queued): the "up" pairs of the newest rendered frame.
void rthr_feedback(void);
// How many frames the game thread is ahead of the feedback it holds (0 without the render thread): present counts stamped by the
// draw path look that much older on the game thread than they did when lists were executed at submit.
uint64_t rthr_feedback_lag(void);
// A change on the render thread's side that waiters test (a fence executed): wakes rthr_wait_until.
void rthr_notify(void);
// Wait until pred(arg) or the queue is empty and idle.
void rthr_wait_until(bool (*pred)(void *), void *arg);

// Frame pacing of the pipeline (game thread): at most one frame queued behind the one being rendered, and the next game frame
// starts late enough that it is done when the render thread is free (the head pose is latched after this wait, not before).
void rthr_frame_queued(uint64_t present_ticket);   // the frame's present was queued
void rthr_frame_start_wait(void);                  // before the next frame's head latch
void rthr_frame_rendered(void);                    // render thread: a frame is done (timing for the wait above)

// Check mode: the render thread reads the game's own memory (what, where).
void rthr_live_(const char *file, int line, uint64_t addr);
extern int g_rthr_check;
#define rthr_live(addr) do { if (g_rthr_check && g_rthr_side) rthr_live_(__FILE__, __LINE__, (uint64_t)(addr)); } while (0)
#define rthr_live_note(addr) ((void)(g_rthr_check && g_rthr_side ? (rthr_live_(__FILE__, __LINE__, (uint64_t)(addr)), 0) : 0))
const char *rthr_stats(void);
// Recovery: the render thread found itself in a state it cannot leave (the swapchain image waits of xr.c all timing out). The next thread that
// queues an item waits for the queue to run empty and turns the render thread OFF for the rest of the session: everything runs inside the
// submit / present calls again, as without it. LARECOMP_RENDER_THREAD_RECOVER=0: never (to show the stall in a test).
void rthr_request_fallback(const char *why);
uint64_t rthr_frames_rendered(void);
// The waits are healthy again (xr.c, counted while the thread is off after a recovery): the thread may come back. rthr_try_resume is called by the
// game thread at its present, before the present is queued: true = the render thread is on again from this present on (at most 3 times a session).
void rthr_request_resume(void);
bool rthr_try_resume(void);
bool rthr_recovered_off(void);   // off because of a recovery (not by the switch)
