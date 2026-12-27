// sshd-quest: plain C API of the NVIDIA DLSS bridge (dlss_shim.dll).
//
// Why a DLL: Streamline / NGX ship MSVC import libraries and C++ headers, which the llvm-mingw game exe cannot link. dlss_shim.dll is built with
// MSVC (tools/dlss_shim/dlss_shim.cpp, sshd/tools/build_dlss_shim.bat), links Streamline's sl.interposer.lib with delay loading, and exports ONE
// function, dlss_shim_get_api(), returning the table below. The exe LoadLibrary()s it at run time; any failure (DLL missing, NVIDIA DLLs missing,
// unsigned, no NVIDIA GPU) is a clean fallback with a log line.
//
// Integration model: Streamline MANUAL HOOKING for Vulkan. init() calls slInit (before any Vulkan call), the exe creates its instance and device
// through the interposer's vkCreateInstance / vkCreateDevice proxies (Streamline adds the extensions, features and queues each feature needs), and
// routes vkCreateSwapchainKHR / vkDestroySwapchainKHR / vkGetSwapchainImagesKHR / vkAcquireNextImageKHR / vkQueuePresentKHR / vkDeviceWaitIdle
// through the proxies too (the exe-side wrappers are runtime/nvn/vulkan/dlss.c). Everything else stays native vulkan-1.dll.
//
// All images are expected in VK_IMAGE_LAYOUT_GENERAL when the call is made (the tags say so) and are left in GENERAL. The command buffer must be
// recording and outside a render pass; the caller re-binds its pipeline state afterwards (Streamline does not restore it in manual hooking mode).
#ifndef DLSS_SHIM_H
#define DLSS_SHIM_H
#include <stdint.h>
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif

#define DLSS_SHIM_ABI 3

typedef enum DlssQuality {       // maps to sl::DLSSMode
    DLSS_Q_OFF = 0, DLSS_Q_DLAA, DLSS_Q_QUALITY, DLSS_Q_BALANCED, DLSS_Q_PERFORMANCE, DLSS_Q_ULTRA_PERFORMANCE, DLSS_Q_ULTRA_QUALITY
} DlssQuality;

typedef enum DlssMarker {        // maps to sl::PCLMarker (Reflex / PC latency markers, mandatory for frame generation)
    DLSS_M_SIM_START = 0, DLSS_M_SIM_END = 1, DLSS_M_RENDER_START = 2, DLSS_M_RENDER_END = 3, DLSS_M_PRESENT_START = 4, DLSS_M_PRESENT_END = 5
} DlssMarker;

typedef void (*DlssLogFn)(int level /*0 info, 1 warn, 2 error*/, const char *msg);

typedef struct DlssShimInit {
    uint32_t abi;                // DLSS_SHIM_ABI
    const char *plugin_dir;      // folder with sl.interposer.dll, sl.*.dll, nvngx_dlss*.dll (UTF-8, NULL: the folder of dlss_shim.dll)
    const char *log_dir;         // Streamline writes sl.log there (NULL: none)
    DlssLogFn log;               // receives Streamline's and the shim's messages (NULL: stderr)
    int want_sr, want_fg;        // features to load; frame generation also loads Reflex + PC latency
    int dev_binaries;            // 1: do not insist on NVIDIA's signature (the SDK's bin/x64/development folder); default 0 = verified
    int verbose;
    uint32_t app_id;             // NVIDIA application id (0: use project_id instead; production binaries refuse to run NGX features with neither)
    const char *project_id;      // GUID string 'xxxxxxxx-xxxx-...' identifying the project (NULL: the built-in sshd-quest development GUID; UPPERCASE: NGX rejected the lowercase form in tests)
    const char *engine_version;  // version string "major.minor.patch" (NULL: "1.0.0")
} DlssShimInit;

typedef struct DlssFeatureReq {  // what slGetFeatureRequirements said (space separated names)
    int supported;               // slIsFeatureSupported == eOk
    int result;                  // sl::Result code
    char result_str[40];
    int vulkan_ok, hw_sched_required, vsync_off_required;
    uint32_t driver_detected[3], driver_required[3], os_detected[3], os_required[3];
    uint32_t vk_graphics_queues, vk_compute_queues, vk_opticalflow_queues, max_viewports;
    char vk_inst_ext[512], vk_dev_ext[1024], vk_feat12[512], vk_feat13[512];
} DlssFeatureReq;

typedef struct DlssShimCaps {
    int sl_ready;                // slInit succeeded
    char sl_version[24], dlss_ngx_version[24], dlssg_ngx_version[24];
    DlssFeatureReq sr, fg, reflex;
    uint32_t fg_max_frames_to_generate;  // from slDLSSGGetState (after the device exists)
    uint32_t fg_min_width_or_height;
} DlssShimCaps;

typedef struct DlssImage {
    VkImage image; VkImageView view; VkFormat format;
    uint32_t width, height;
    VkImageUsageFlags usage;     // the usage the image was CREATED with
    VkImageLayout layout;        // layout at the time the shim uses it (GENERAL)
    VkImageAspectFlags aspect;   // view aspect: COLOR, or DEPTH only for a depth(-stencil) image
} DlssImage;

typedef struct DlssCamera {      // once per frame, BEFORE sr_evaluate / fg_tag. Matrices are optional (NULL: synthesised from fov / near)
    float jitter[2];             // render pixels: the SAMPLE offset, i.e. the scene is sampled at pixel centre + jitter (+x right, +y down in image rows). The shim negates it for Streamline (measured, see dlss_test)
    float mv_scale[2];           // multiplier that maps the motion vector texture to [-1,1]: 1/render_w, 1/render_h for pixel vectors
    float near_plane, far_plane, fov_y, aspect;
    const float *view_to_clip;   // 16 floats, ROW-MAJOR, row-vector convention (v * M), NO jitter (NULL: reverse infinite Z from fov / aspect / near)
    const float *clip_to_prev_clip;  // 16 floats same convention (NULL: identity = static camera)
    const float *cam_pos, *cam_up, *cam_right, *cam_fwd;     // 3 floats each, world space (NULL: origin, +y, +x, +z)
    int reset;                   // camera cut / scene change
    int depth_inverted;          // 1: reverse Z (nearer = larger)
    int mv_includes_camera;      // 1: the vectors already contain camera motion (they do in this renderer)
    uint32_t render_w, render_h;
    uint32_t viewport;           // 0, or 1 for the second eye of a stereo frame (appended; 0 = as before)
} DlssCamera;

typedef struct DlssSrFrame {
    VkCommandBuffer cb;
    DlssQuality mode;
    DlssImage color, depth, mv;  // render size
    DlssImage reactive;          // optional (view == NULL: none): 0 trust history .. 1 reactive; bound as sl::kBufferTypeBiasCurrentColorHint
    DlssImage exposure;          // optional 1x1 (view == NULL: pre_exposure is used, no auto exposure)
    DlssImage output;            // display size, STORAGE usage
    uint32_t render_w, render_h, out_w, out_h;
    float pre_exposure;          // 1
    int hdr;                     // 1: colour is linear HDR; 0: display-referred (gamma encoded) bytes
    uint32_t viewport;           // 0, or 1 for the second eye (appended; the same value as DlssCamera.viewport)
} DlssSrFrame;

typedef struct DlssFgConfig {
    int on;                      // slDLSSGSetOptions mode on / off
    uint32_t frames_to_generate; // 1 = 2x
    uint32_t back_buffers;       // the swapchain image count you asked for
    uint32_t color_w, color_h, mvdepth_w, mvdepth_h;
    VkFormat color_fmt, mv_fmt, depth_fmt, hudless_fmt;
    int reflex_low_latency;      // also turn Reflex low latency on (required while FG is on)
} DlssFgConfig;

typedef struct DlssFgFrame {     // tag the inputs for the frame about to be presented (lifecycle: valid until present)
    VkCommandBuffer cb;
    DlssImage hudless, depth, mv;  // hudless: display size; depth, mv: render size, as for sr (mv scale is in DlssCamera)
} DlssFgFrame;

typedef struct DlssFgState {
    int status;                  // sl::DLSSGStatus bits (0 = ok): 1 resolution too low, 2 Reflex not detected, 4 HDR format, 8 constants invalid
    uint32_t frames_presented_since_last, frames_to_generate_max, min_width_or_height;
    int result;                  // sl::Result of the call
} DlssFgState;

typedef struct DlssVkProxies {   // Streamline's proxies of the hooked entry points (valid after init(); device ones after device_ready())
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
    PFN_vkCreateInstance create_instance;
    PFN_vkCreateDevice create_device;
    PFN_vkEnumeratePhysicalDevices enum_physical_devices;   // MUST be used instead of the native one when create_device is: the interposer maps
                                                            // physical device -> instance there (a native enumeration crashes sl.common)
    PFN_vkVoidFunction create_win32_surface;                // PFN_vkCreateWin32SurfaceKHR: the interposer must see the HWND (DLSS-G looks the window up from it); after instance_ready()
    PFN_vkDestroySurfaceKHR destroy_surface;
    PFN_vkCreateSwapchainKHR create_swapchain;
    PFN_vkDestroySwapchainKHR destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images;
    PFN_vkAcquireNextImageKHR acquire_next_image;
    PFN_vkQueuePresentKHR queue_present;
    PFN_vkDeviceWaitIdle device_wait_idle;
} DlssVkProxies;

typedef struct DlssShimApi {
    uint32_t abi;
    int (*init)(const DlssShimInit *in);                         // 0 = ok. Call before ANY Vulkan call of the process that matters
    void (*shutdown)(void);                                      // before vkDestroyDevice / vkDestroyInstance
    const char *(*last_error)(void);
    void (*get_proxies)(DlssVkProxies *out);                     // create_instance / create_device after init(); enum_physical_devices after instance_ready(); the rest after device_ready()
    int (*instance_ready)(VkInstance inst);                      // right after vkCreateInstance (through the proxy): fills enum_physical_devices
    int (*query)(VkPhysicalDevice phys, DlssShimCaps *caps);     // after vkCreateInstance (through the proxy): support + requirements of each feature
    int (*device_ready)(VkInstance inst, VkPhysicalDevice phys, VkDevice dev);  // after vkCreateDevice (through the proxy)
    // super resolution
    int (*sr_optimal)(DlssQuality mode, uint32_t out_w, uint32_t out_h, uint32_t *render_w, uint32_t *render_h, uint32_t *min_w, uint32_t *min_h, uint32_t *max_w, uint32_t *max_h);
    int (*frame_begin)(uint32_t frame_index);                    // gets Streamline's frame token; once per presented game frame, first
    int (*set_constants)(const DlssCamera *cam);                 // once per frame
    int (*sr_evaluate)(const DlssSrFrame *f);                    // records DLSS into f->cb
    void (*sr_release)(void);                                    // slFreeResources (before the size changes or the images are destroyed)
    // frame generation
    int (*fg_configure)(const DlssFgConfig *c);
    int (*fg_tag)(const DlssFgFrame *f);
    int (*fg_state)(DlssFgState *s);
    // latency
    int (*marker)(DlssMarker m);
    int (*reflex_sleep)(void);
    uint64_t (*vram_estimate)(void);                             // bytes DLSS SR reports for its viewport (0 if unknown)
} DlssShimApi;

#ifdef _WIN32
#define DLSS_SHIM_EXPORT __declspec(dllexport)
#else
#define DLSS_SHIM_EXPORT __attribute__((visibility("default")))
#endif
DLSS_SHIM_EXPORT const DlssShimApi *dlss_shim_get_api(uint32_t abi);   // NULL on ABI mismatch
typedef const DlssShimApi *(*PFN_dlss_shim_get_api)(uint32_t abi);

#ifdef __cplusplus
}
#endif
#endif
