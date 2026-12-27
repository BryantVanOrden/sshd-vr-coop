// sshd-quest VR: the OpenXR shell for the Meta Quest build (CMake SKY_XR, Gradle flavor `quest`). Screen mode: the game's
// finished window image is copied into a quad-layer swapchain every game frame; an own thread runs the XR frame loop at the
// display rate and shows the newest picture on a virtual screen. See runtime/xr/README.md.
// Only device.c (guarded by SKY_XR) calls this. Every function is safe to call when OpenXR failed: they report false.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../nvn/vulkan/vk.h"

void xr_log(const char *fmt, ...);

// False when the environment forces the flat window path (LARECOMP_XR=0) - the quest flavor then behaves like `flat`.
bool xr_wanted(void);
// Loader, instance, system, Vulkan requirements (xrGetVulkanGraphicsRequirements2KHR must precede the Vulkan instance).
// False: one log line says why, nothing is left half-made; the caller takes the flat path.
bool xr_init(void);
// Undo xr_init (the Vulkan instance could not be made through the runtime): the flat path goes on.
void xr_abort(void);
// XR_KHR_vulkan_enable2: the Vulkan instance / device are made by the runtime from the renderer's own create infos.
uint32_t xr_vk_api_version(uint32_t wanted);
VkResult xr_vk_create_instance(const VkInstanceCreateInfo *ci, VkInstance *out);
VkPhysicalDevice xr_vk_physical_device(VkInstance inst);
VkResult xr_vk_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out);
// The runtime uses the session's queue inside some calls: vkQueueSubmit2 (exec.c, not edited) is wrapped by this lock.
void xr_queue_lock(void);
void xr_queue_unlock(void);
void xr_hook_queue_submit(void);   // call after volkLoadDevice: wraps vkQueueSubmit2 with xr_queue_lock

// The session, reference spaces, the quad swapchain and the frame thread. False: nothing stays running (flat path).
bool xr_session_create(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, uint32_t qfam, uint32_t qindex);
// The virtual screen's picture size (what the renderer's window images are).
VkExtent2D xr_screen_extent(void);   // the window images' size (the largest channel: the flat screen)
VkExtent2D xr_eye_extent(void);      // what a stereo eye frame is drawn at (a viewport inside the window image); the screen frame uses all of it
float xr_display_hz(void);

// ---- the game's present (render / game thread only)
typedef struct { VkImage image; uint32_t w, h; bool srgb; } XrCopyTarget;
// A frame may be drawn: the session runs and shows us. False: draw nothing (no picture is made for the headset).
bool xr_frame_begin(void);
// The swapchain image this frame's picture is copied into (acquired and waited for). The caller moves it
// UNDEFINED -> TRANSFER_DST, copies, then -> COLOR_ATTACHMENT_OPTIMAL, and submits. False: no target (skip the copy).
bool xr_frame_target(XrCopyTarget *t);
// After the submission that holds the copy: releases the image (the frame thread shows it from its next frame on).
void xr_frame_end(void);

// ---- stereo mode (LARECOMP_SSHD_XR_MODE=stereo; runtime/xr/xr_stereo.c): an OpenXR projection layer with two eye swapchains.
// The game draws one eye per present (alternate frames, as the SBS preview); the frame thread submits the newest image of each eye
// with the pose and field of view it was drawn for, so the compositor reprojects both to the head pose at display time.
// Positions are metres in the LOCAL reference space (x right, y up, -z ahead), quaternions x y z w, fov = tangents of the half angles
// (left, right, up, down; left / down negative as OpenXR's angles are, here stored as positive magnitudes).
typedef struct { float p[3]; float q[4]; } XrPoseF;
typedef struct {
    bool valid;                    // a head and both eyes were located (the pose is tracked)
    XrPoseF head;                  // the VIEW space in LOCAL
    float eye_pos[2][3];           // each eye's position in head space
    float eye_q[2][4];             // each eye's orientation in head space (identity unless the displays are canted)
    float fov[2][4];               // the runtime's own field of view per eye: tan of left, right, up, down (positive)
    uint32_t recenter;             // counts recenters (reference space change events)
    uint64_t seq;                  // grows with every new sample
    int64_t for_time;              // the display time (XrTime) the head was located for
} XrHeadSample;
// latch_ns: when the game latched the head for this image (CLOCK_MONOTONIC); for_time: the display time that head was predicted for (the pose age log)
typedef struct { XrPoseF pose; float fov[4]; bool valid; uint64_t latch_ns; int64_t for_time; } XrEyeMeta;   // what an eye image was drawn for (pose in LOCAL, fov as above)

bool xr_stereo_wanted(void);                 // LARECOMP_SSHD_XR_MODE=stereo (sshd.env) and OpenXR is up
bool xr_head_sample(XrHeadSample *s);        // newest located head / eyes, false until the first one
// Which channel the game's next xr_frame_target / xr_frame_end uses: -1 the virtual screen, 0 / 1 the left / right eye.
void xr_frame_select(int eye);
void xr_frame_end_eye(const XrEyeMeta *m);   // like xr_frame_end, publishing the eye image's pose and fov first (m may be NULL on the screen)
void xr_stereo_set_flat(bool flat);          // true: the frame thread shows the virtual screen (menus, cutscenes); false: the eye layer
// xr_stereo.c (game thread, from device.c): the eye of the next frame (0 / 1; -1 = flat view), with E / the game camera set.
int xr_stereo_next(uint64_t next_frame);
int xr_stereo_next_pair(uint64_t next_frame);   // multiview: one game frame draws both eyes (E for both eyes from one head sample); 0 = stereo, -1 = flat
bool xr_stereo_meta_eye(int eye, XrEyeMeta *m);  // multiview: what eye 0 / 1's image is submitted with
// Depth layer (XR_KHR_composition_layer_depth, stereo mode): two depth swapchains in the game's depth format (VkFormat as int64). False: not available (logged).
bool xr_depth_prepare(int64_t game_vk_format);   // (the swapchain may use the matching depth-only format: xr_depth_format)
int64_t xr_depth_format(void);
bool xr_depth_target(int eye, XrCopyTarget *t);          // the eye's depth image (acquired, waited for): copy the scene depth into it
void xr_depth_release(int eye, float nearz, float farz);  // after the submission; nearZ / farZ: the planes of depth 0 / 1 in metres (reverse Z: nearz > farz)
bool xr_stereo_meta(XrEyeMeta *m);           // what the frame just drawn is submitted with (false: nothing to publish)
// The HUD panel's quad layer (stereo mode; xr_hudpanel.h): the HUD image of this frame is copied into this swapchain image (same raw copy as the eyes), then released
// after the submission. xr_hud_none(): this frame had no HUD (the quad goes away). False from xr_hud_target: no quad (off / not stereo / size changed).
bool xr_hud_target(uint32_t w, uint32_t h, XrCopyTarget *t);
void xr_hud_release(void);
void xr_hud_none(void);
// The VR menu's card (runtime/ui/menu.mm drawn alone on a transparent image, xr_quest_input.c places it at the left hand): its own quad layer, the live stereo world stays everywhere else.
// Same protocol as the HUD panel's: xr_card_target (acquired, waited for) -> copy -> xr_card_release after the submission; xr_card_none: no menu this frame.
bool xr_card_target(uint32_t w, uint32_t h, XrCopyTarget *t);
void xr_card_release(void);
void xr_card_none(void);
// The view-state hook (runtime/xr/xr_view.c overrides this weak default in xr_stereo.c): true = show the virtual screen.
bool xr_view_wants_flat(void);

// Application SpaceWarp (XR_FB_space_warp, LARECOMP_SSHD_XR_SPACEWARP=1; runtime/nvn/vulkan/appsw.c draws the images): see xr.c.
bool xr_sw_wanted(void);                     // the switch
bool xr_sw_capable(void);                    // the runtime offers it and the session is stereo
bool xr_sw_active(void);                     // ... and it is switched on (the setting can change while playing)
bool xr_sw_allowed(void);                    // the governor: the game is fast enough for half rate right now (else no motion vectors are made or sent)
bool xr_sw_running(void);                    // frames with motion vectors are going out (the game is shown at half the display rate)
bool xr_sw_size(uint32_t *w, uint32_t *h, int64_t *depth_format);   // one eye's motion vector / depth image size, the depth swapchain's VkFormat (makes the swapchains)
bool xr_sw_target(VkImage *mv, VkImage *depth);   // this frame's 2-layer images (layer = eye): RGBA16F motion vectors (current NDC - previous NDC), depth
void xr_sw_release(float nearz, float farz, bool skip);   // after the submission, inside the bracket below
void xr_pub_begin(void);                     // a game frame's releases (eyes, depth, motion vectors) are one unit for the frame thread
void xr_pub_end(bool stereo_pair);

// Depth reprojection of the eye images to the display-time head pose (LARECOMP_SSHD_XR_WARP=1, runtime/nvn/vulkan/xrwarp.c).
bool xrwarp_wanted(void);
bool xrwarp_ready(void);
void xrwarp_capture_color(VkCommandBuffer cb, int eye, VkImage window, uint32_t w, uint32_t h, uint32_t depth_w, uint32_t depth_h);
void xrwarp_capture_depth(VkCommandBuffer cb, int eye, VkImage depth, uint32_t w, uint32_t h, uint32_t layer);
void xrwarp_commit(const XrEyeMeta *m0, const XrEyeMeta *m1);
bool xrwarp_frame(const XrEyeMeta cur[2], const XrCopyTarget tgt[2]);
