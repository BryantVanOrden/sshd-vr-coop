// sshd-quest: backend-neutral interface of the temporal upscaler / frame generator (runtime/nvn/vulkan/motion.c feeds it, fsr3.cpp is
// the AMD FSR 3 backend; NVIDIA DLSS / Streamline, Qualcomm SGSR 2 and Quest AppSW slot in behind the same structs).
//
// What the game's renderer provides, once per game frame, at the point the HUD would start (scene colour + depth final, HUD not drawn):
//   colour    RGBA8_UNORM holding gamma-encoded (perceptual) bytes, render resolution, NO HUD
//   depth     R32_SFLOAT copy of the scene depth: REVERSE, INFINITE far, d = near / view_distance (near 1 game unit), sky = exactly 0
//   mv        R16G16_SFLOAT, render resolution, in PIXELS, CURRENT -> PREVIOUS: mv = prev_pos - cur_pos, +x right, +y towards higher image rows
//             (the image's own rows: row 0 is the screen's bottom in this renderer, which is irrelevant as long as the image is read as stored).
//             Camera motion is exact for the static world (depth + current / previous view-projection, jitter removed); moving objects
//             carry the camera-only vector (no per-draw vectors yet) and are flagged in `reactive` where the motion pass can tell.
//   reactive  R8_UNORM, optional (VK_NULL_HANDLE): 0 = trust history, 1 = reactive (history is dropped), render resolution
//   exposure  none: the game has fixed exposure; pre_exposure = 1
//   jitter    the projection offset applied this frame, in render pixels, range [-0.5, 0.5], +x right, +y towards higher image ROWS (not necessarily down
//             on screen: row 0 is the screen's bottom here). NDC shift = (2 jx / W, +2 jy / H) with row 0 = bottom. FSR takes it as is; DLSS negates it.
//   camera    near (game units), far = INFINITY, fov_y radians, units_to_meters (0.01: 1 unit ~ 1 cm)
// All images are in VK_IMAGE_LAYOUT_GENERAL on entry and MUST be in GENERAL on return (the backend transitions internally and restores).
// The command buffer is outside any render pass.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#include <vulkan/vulkan.h>

typedef struct TemporalInputs {
    VkCommandBuffer cb;
    VkImage color;    VkFormat color_fmt;    // render size
    VkImage depth;    VkFormat depth_fmt;
    VkImage mv;       VkFormat mv_fmt;
    VkImage reactive; VkFormat reactive_fmt; // may be VK_NULL_HANDLE
    VkImage output;   VkFormat output_fmt;   // display size, STORAGE usage (RGBA16F), same encoding as `color`
    uint32_t render_w, render_h, out_w, out_h;
    float jitter_px[2];
    float near_plane, far_plane, fov_y, units_to_meters;
    float frame_time_ms;
    float pre_exposure;
    bool reset;       // discontinuity: camera cut, scene change
    uint64_t frame_index;
    int eye;          // stereo: 0 / 1, each eye is its own history (separate context / viewport); 0 outside stereo
    // Matrices, ROW-major 4x4, column-vector convention (clip = M * v), unjittered, depth reverse-infinite (z_ndc = near / w), NDC y UP (image row 0 =
    // screen bottom: row_index grows with ndc y). view_to_clip = the camera projection P. clip_to_prev_clip = prevP*prevV * inv(P*V): this frame's
    // clip position -> last frame's clip position of the same world point (identity-ish when the camera is still; valid only when !reset).
    float view_to_clip[16];
    float clip_to_prev_clip[16];
    float cam_pos[3], cam_up[3], cam_right[3], cam_fwd[3];  // world space (game units); DLSS-G wants the camera basis with the constants
} TemporalInputs;

// Frame generation: given the current presented image (the backend keeps the previous one; call it for EVERY real frame, ids increment by one)
// and its HUD-less twin, write the in-between one (previous -> current). HUD pixels are taken from the real frames, not interpolated.
typedef struct TemporalFgInputs {
    VkCommandBuffer cb;
    VkImage current;  VkFormat current_fmt;   // the finished game frame at display size (what is about to be presented)
    VkImage hudless;  VkFormat hudless_fmt;   // the same frame without the HUD (VK_NULL_HANDLE: not available)
    VkImage depth;    VkImage mv;             // as above, used by the backend's own prepare step; render size
    VkImage output;   VkFormat output_fmt;    // the interpolated frame, display size, STORAGE usage
    float cam_pos[3], cam_up[3], cam_right[3], cam_fwd[3];  // world space (game units)
    uint32_t render_w, render_h, out_w, out_h;
    float jitter_px[2];
    float near_plane, far_plane, fov_y, units_to_meters, frame_time_ms;
    bool reset;
    uint64_t frame_index;
} TemporalFgInputs;

typedef struct TemporalBackend {
    const char *name;                                    // "fsr3"
    bool (*init)(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h, int eye);  // (re)creates the context of `eye` (0, or 1 in stereo) for these sizes
    int (*jitter_phase_count)(uint32_t render_w, uint32_t out_w);
    bool (*jitter_offset)(int index, int phase_count, float *x, float *y);  // pixels, [-0.5, 0.5]
    bool (*upscale)(const TemporalInputs *in);
    bool (*fg_init)(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h, VkFormat backbuffer_fmt, VkFormat hudless_fmt);
    bool (*interpolate)(const TemporalFgInputs *in);     // NULL when the backend cannot generate frames
    void (*shutdown)(void);
} TemporalBackend;

const TemporalBackend *fsr3_backend(void);               // fsr3.cpp; NULL when the DLLs are missing

#ifdef __cplusplus
}
#endif
