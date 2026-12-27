// sshd-quest VR: OpenXR shell for the Meta Quest build, screen mode (see xr.h and runtime/xr/README.md).
// Ported (rewritten smaller) from the sister Breath of the Wild project's runtime/xr/xr.c: the Android loader start-up, the
// XR_KHR_vulkan_enable2 instance / device creation, session states, the quad-layer swapchain, the own frame thread and the
// world-locked screen placement are from there; its stereo eye layers, VR menu panel, HUD panel, panorama, reticle, stream client,
// foveation and space warp are left out (the stereo phase adds the eye layers, README.md).
// Compiled only with SKY_XR (Android quest flavor); other builds get an empty translation unit.
#ifdef SKY_XR
#include <unistd.h>
#include <SDL3/SDL.h>
#include <android/log.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../settings.h"
#include "xr.h"
#include "xr_client.h"
#include "xr_comfort.h"
#include "xr_hudpanel.h"
#include "xr_fov.h"
#include "xr_gpugov.h"
#include "xr_quest_input.h"
#include "xr_poselog.h"
#include "xr_place.h"
float xr_view_cut_fade(void);   // (xr_view.h: not included, its XrViewState clashes with OpenXR's)
float xr_view_backdrop(void);
uint64_t vk_completed_seq(void);   // (nvn/vulkan/exec.c: the GPU's timeline: the last finished and the next submission)
uint64_t vk_pending_seq(void);
#define XR_USE_TIMESPEC   // (xrConvertTimespecTimeToTimeKHR: the frame log's "time left")
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "xr_vrmath.h"

#define XR_TAG "skyxr"
#define SCREEN_W_PX 1920
#define SCREEN_H_PX 1080
#define SCREEN_DIST_M 2.5f
#define SCREEN_WIDTH_M 1.8f   // (the old size: 16:9, ~1.8 m wide, 2.5 m away, about 40 degrees; LARECOMP_SSHD_COMFORT=0)
// The virtual screen's width in metres at SCREEN_DIST_M: the comfortable view's angle (xr_comfort.h: 60 degrees wide by default), not a fixed size.
static float screen_width_m(float aspect) {
    float wd, cy;
    if (!xr_comfort_enabled()) return SCREEN_WIDTH_M;
    xr_comfort_extent_deg(XC_SCREEN, aspect, &wd, &cy);
    return 2.0f * SCREEN_DIST_M * tanf(wd * 0.5f * 0.01745329f);
}
#define REFRESH_HZ 72.0f
#define MAX_IMAGES 8

void xr_log(const char *fmt, ...) {
    char s[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, XR_TAG, "%s", s);
    fprintf(stderr, "[xr] %s\n", s);
}

static struct {
    XrInstance inst;
    XrSystemId system;
    XrSession session;
    XrSpace base, view;            // base: LOCAL (world-locked screen), view: head (head-locked screen)
    // swapchain channels: 0 = the virtual screen, 1 / 2 = left / right eye (stereo mode, xr_stereo.c)
    struct Chan { XrSwapchain sc; VkImage images[MAX_IMAGES]; uint32_t n_images; int held; uint32_t held_idx; int fails; bool dead; } ch[5];   // (3 / 4: the depth warp's left / right eye, xrwarp.c; the frame thread's own)
    int cur_ch;                    // the channel the game's present copies into (xr_frame_select)
    uint32_t w, h;                 // the eye images' size (stereo) / the window image's size
    uint32_t sw, sh;               // the screen channel's size: bigger than the eyes in stereo (the flat screen is drawn at it, the eyes keep the cheap size)
    int64_t format;
    bool srgb;
    // runtime entry points (XR_KHR_vulkan_enable2, XR_FB_display_refresh_rate, XR_EXT_performance_settings)
    PFN_xrGetVulkanGraphicsRequirements2KHR GetRequirements;
    PFN_xrCreateVulkanInstanceKHR CreateVkInstance;
    PFN_xrGetVulkanGraphicsDevice2KHR GetVkDevice;
    PFN_xrCreateVulkanDeviceKHR CreateVkDevice;
    PFN_xrEnumerateDisplayRefreshRatesFB EnumRates;
    PFN_xrRequestDisplayRefreshRateFB RequestRate;
    PFN_xrPerfSettingsSetPerformanceLevelEXT PerfLevel;
    bool ext_refresh, ext_perf, have_reqs;
    uint32_t vk_min, vk_max;       // XR_MAKE_VERSION values: the Vulkan range the runtime accepts
    XrSessionState state;
    _Atomic bool running, exiting, should_render, published, replace, stop;
    _Atomic uint32_t display_hz_x10;
    _Atomic uint32_t refresh_hz_x10;   // the display's own refresh rate (the rate asked for / the runtime's change events): under SpaceWarp the frame period above is two of its periods
    _Atomic uint64_t disp_frames;  // display frames submitted (xrEndFrame), the grid the game can pace itself to (LARECOMP_XR_PACE)
    _Atomic uint64_t game_published;
    bool placed, head_locked;
    XrPosef quad;                  // in `base`, written by the frame thread
    // stereo mode (xr_stereo.c): two eye swapchains, a projection layer, the head sample the game thread latches
    bool stereo;
    _Atomic bool flat_now;         // the game asks for the screen (menus, cutscenes, no 3D camera)
    pthread_mutex_t pose_mu;
    XrHeadSample sample;           // newest located head + eyes (frame thread writes, game thread reads), under pose_mu
    XrEyeMeta pub[2];              // what each eye's newest released image was drawn for, under pose_mu
    _Atomic uint64_t eye_published[2];
    uint64_t stereo_layers, quad_layers, stereo_missing;
    // the stream client (xr_client.c): no game runs, the frame thread asks the client for the layers
    bool client;                   // xr_client_prepare() was called before xr_init
    bool ext_depth;                // XR_KHR_composition_layer_depth is enabled (stereo: each eye's depth rides on its projection view)
    bool ext_csb;                  // XR_KHR_composition_layer_color_scale_bias is enabled (the dimmed world behind a flat menu, the fade after a cutscene cut: xr_view.h)
    bool ext_ssc;                  // XR_KHR_android_surface_swapchain is enabled (the decoder's Surface is a swapchain)
    bool ext_sw;                   // XR_FB_space_warp is enabled (Application SpaceWarp: the game at half the display rate, the compositor makes the frames between; LARECOMP_SSHD_XR_SPACEWARP)
    bool ext_cls;                  // XR_FB_composition_layer_settings is enabled (the compositor's supersampling / sharpening filters on the eye layer)
    uint32_t sw_w, sw_h;           // the runtime's recommended motion vector image size per eye
    pthread_mutex_t pub_mu;        // a game frame's releases (both eyes, depth, motion vectors) against the frame thread's layer building + xrEndFrame: a display frame never mixes two game frames
    _Atomic uint64_t frame_seq;    // complete stereo game frames released
    _Atomic uint64_t go_frames;    // SpaceWarp pacing: the game starts one frame per count (the frame thread counts at its frame's begin while it waits for the game, else at xrEndFrame)
    _Atomic bool sw_sync;          // the frame thread is waiting for the game's frame inside its own frame (the runtime then sees an app that takes two display periods a frame)
    XrClientFrameFn client_fn;
    _Atomic uint32_t client_recenter;   // reference-space change events seen
    pthread_t thread;
    bool thread_up;
} g;
// LARECOMP_SSHD_XR_FRAMELOG=1: one [xrf] line a second about the frame loop. LARECOMP_SSHD_XR_GPU_BOOST=1: the GPU's boost level while its load is high (xr_gpugov.h).
static struct {
    bool log, boost, pace, metrics_ext, timespec_ext;
    _Atomic uint64_t pub_seq;   // the GPU submission that holds the last released eye image
    PFN_xrConvertTimespecTimeToTimeKHR to_time;
    PFN_xrSetPerformanceMetricsStateMETA set_metrics;
    PFN_xrQueryPerformanceMetricsCounterMETA query_metrics;
    XrPath gpu_path;
    XrGpuGov gov;
    XrGpuPace hold;   // LARECOMP_SSHD_XR_GPU_PACE=0: off (on by default where the runtime tells the GPU's load)
    bool heat;   // the runtime's thermal warning for the GPU: no boost
} FL;
static bool env_on(const char *name) { const char *e = getenv(name); return e && *e == '1'; }

static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
void xr_queue_lock(void) { pthread_mutex_lock(&q_lock); }
void xr_queue_unlock(void) { pthread_mutex_unlock(&q_lock); }
// The calls the runtime may run on the session's queue (and so race the renderer's vkQueueSubmit2): under the queue lock
#define XRQ(call) ({ xr_queue_lock(); XrResult r_ = (call); xr_queue_unlock(); r_; })

// vkQueueSubmit2 is volk's global function pointer (SKY_USE_VOLK): a locked wrapper stands in for it, so exec.c is unchanged.
static PFN_vkQueueSubmit2 real_submit2;
static VkResult VKAPI_CALL locked_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f) {
    xr_queue_lock();
    VkResult r = real_submit2(q, n, si, f);
    xr_queue_unlock();
    return r;
}
void xr_hook_queue_submit(void) {
    if (!real_submit2 && vkQueueSubmit2) { real_submit2 = vkQueueSubmit2; vkQueueSubmit2 = locked_submit2; }
}

bool xr_wanted(void) {
    const char *e = getenv("LARECOMP_XR");
    return !(e && *e && atoi(e) == 0);
}

static const char *res_name(XrResult r) {
    static __thread char buf[XR_MAX_RESULT_STRING_SIZE];
    if (g.inst != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(g.inst, r, buf))) return buf;
    snprintf(buf, sizeof buf, "XrResult %d", (int)r);
    return buf;
}
// A failed step: the one log line that says why the flat window path is taken.
static bool bail(const char *what, XrResult r) {
    if (r != XR_SUCCESS) xr_log("OpenXR unavailable: %s failed (%s): flat window path", what, res_name(r));
    else xr_log("OpenXR unavailable: %s: flat window path", what);
    return false;
}
static bool ext_present(const XrExtensionProperties *p, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, name)) return true;
    return false;
}

void xr_abort(void) {
    if (g.inst != XR_NULL_HANDLE) xrDestroyInstance(g.inst);
    g.inst = XR_NULL_HANDLE;
    g.have_reqs = false;
}

bool xr_init(void) {
    if (g.inst != XR_NULL_HANDLE) return true;
    // the Android loader needs the VM and the activity before anything else (loader docs, "Android")
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    JavaVM *vm = NULL;
    if (!env || !activity || (*env)->GetJavaVM(env, &vm) != JNI_OK || !vm) return bail("no JNI environment or activity from SDL", XR_SUCCESS);
    activity = (*env)->NewGlobalRef(env, activity);
    PFN_xrInitializeLoaderKHR init_loader = NULL;
    if (XR_FAILED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction *)&init_loader)) || !init_loader)
        return bail("the loader has no xrInitializeLoaderKHR", XR_SUCCESS);
    XrLoaderInitInfoAndroidKHR li = {XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    li.applicationVM = vm;
    li.applicationContext = activity;
    XrResult r = init_loader((const XrLoaderInitInfoBaseHeaderKHR *)&li);
    if (XR_FAILED(r)) return bail("xrInitializeLoaderKHR", r);

    uint32_t n = 0;
    r = xrEnumerateInstanceExtensionProperties(NULL, 0, &n, NULL);
    if (XR_FAILED(r)) return bail("xrEnumerateInstanceExtensionProperties", r);
    XrExtensionProperties *ep = calloc(n ? n : 1, sizeof *ep);
    for (uint32_t i = 0; i < n; i++) ep[i].type = XR_TYPE_EXTENSION_PROPERTIES;
    if (n) r = xrEnumerateInstanceExtensionProperties(NULL, n, &n, ep);
    if (XR_FAILED(r) || !ext_present(ep, n, XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME) ||
        !ext_present(ep, n, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) {
        free(ep);
        return bail("the runtime lacks XR_KHR_android_create_instance or XR_KHR_vulkan_enable2", r);
    }
    const char *enable[16];
    uint32_t ne = 0;
    enable[ne++] = XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME;
    enable[ne++] = XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME;
    g.ext_refresh = ext_present(ep, n, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    g.ext_perf = ext_present(ep, n, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    g.ext_depth = ext_present(ep, n, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
    xr_log("XR_KHR_composition_layer_depth: %s", g.ext_depth ? "offered by the runtime (stereo mode submits each eye's depth)" : "NOT offered: no depth is submitted (no positional timewarp from depth)");
    g.ext_csb = ext_present(ep, n, XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME);
    xr_log("XR_KHR_composition_layer_color_scale_bias: %s", g.ext_csb ? "offered (dimmed 3D backdrop behind menus, fade after cutscene cuts)" : "NOT offered: menus and cuts show without the dim / fade");
    g.ext_ssc = g.client && ext_present(ep, n, XR_KHR_ANDROID_SURFACE_SWAPCHAIN_EXTENSION_NAME);
    if (g.client && !g.ext_ssc) xr_log("stream client: the runtime does not offer %s: the decoder cannot render into an OpenXR swapchain", XR_KHR_ANDROID_SURFACE_SWAPCHAIN_EXTENSION_NAME);
    g.ext_sw = !g.client && ext_present(ep, n, XR_FB_SPACE_WARP_EXTENSION_NAME);   // (enabled whenever offered, so the VR menu's row can turn SpaceWarp on while playing; nothing is made or sent while it is off)
    if (!g.client) xr_log("XR_FB_space_warp: %s; SpaceWarp is %s now (VR menu: Smooth motion; ini xr_spacewarp; LARECOMP_SSHD_XR_SPACEWARP)", g.ext_sw ? "offered" : "NOT offered by the runtime: no SpaceWarp", xr_sw_wanted() ? "ON" : "off");
    g.ext_cls = !g.client && ext_present(ep, n, XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    FL.log = !g.client && env_on("LARECOMP_SSHD_XR_FRAMELOG"), FL.boost = !g.client && env_on("LARECOMP_SSHD_XR_GPU_BOOST");
    { const char *e = getenv("LARECOMP_SSHD_XR_GPU_PACE"); FL.pace = !g.client && !(e && *e == '0'); }
    FL.timespec_ext = FL.log && ext_present(ep, n, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    FL.metrics_ext = (FL.log || FL.boost || FL.pace) && ext_present(ep, n, XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
    free(ep);
    if (FL.timespec_ext) enable[ne++] = XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME;
    if (FL.metrics_ext) enable[ne++] = XR_META_PERFORMANCE_METRICS_EXTENSION_NAME;
    if (g.ext_sw) enable[ne++] = XR_FB_SPACE_WARP_EXTENSION_NAME;
    if (g.ext_cls) enable[ne++] = XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME;
    if (g.ext_ssc) enable[ne++] = XR_KHR_ANDROID_SURFACE_SWAPCHAIN_EXTENSION_NAME;
    if (g.ext_refresh) enable[ne++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
    if (g.ext_perf) enable[ne++] = XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME;
    if (g.ext_depth) enable[ne++] = XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME;
    if (g.ext_csb) enable[ne++] = XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME;

    XrInstanceCreateInfoAndroidKHR ai = {XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    ai.applicationVM = vm;
    ai.applicationActivity = activity;
    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &ai;
    snprintf(ci.applicationInfo.applicationName, sizeof ci.applicationInfo.applicationName, "Skyward Sword Quest VR");
    snprintf(ci.applicationInfo.engineName, sizeof ci.applicationInfo.engineName, "SkyRecomp");
    ci.applicationInfo.applicationVersion = 1;
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = ne;
    ci.enabledExtensionNames = enable;
    r = xrCreateInstance(&ci, &g.inst);
    if (XR_FAILED(r)) { g.inst = XR_NULL_HANDLE; return bail("xrCreateInstance (no active OpenXR runtime?)", r); }
    XrInstanceProperties ip = {XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(g.inst, &ip);
    xr_log("runtime %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
           XR_VERSION_PATCH(ip.runtimeVersion));

    XrSystemGetInfo si = {XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = xrGetSystem(g.inst, &si, &g.system);
    if (XR_FAILED(r)) { xr_abort(); return bail("xrGetSystem (no head-mounted display)", r); }
    if (g.ext_sw) {   // the motion vector image size the runtime wants (smaller than the eye image: the compositor works on blocks)
        XrSystemSpaceWarpPropertiesFB swp = {XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB};
        XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
        sp.next = &swp;
        if (XR_SUCCEEDED(xrGetSystemProperties(g.inst, g.system, &sp)) && swp.recommendedMotionVectorImageRectWidth && swp.recommendedMotionVectorImageRectHeight) {
            g.sw_w = swp.recommendedMotionVectorImageRectWidth, g.sw_h = swp.recommendedMotionVectorImageRectHeight;
            xr_log("space warp: recommended motion vector image %ux%u per eye (system %s)", g.sw_w, g.sw_h, sp.systemName);
        } else { g.ext_sw = false; xr_log("space warp: no recommended motion vector size from the runtime: off"); }
    }
#define LOAD(var, name) \
    if (XR_FAILED(xrGetInstanceProcAddr(g.inst, name, (PFN_xrVoidFunction *)&g.var)) || !g.var) { xr_abort(); return bail("the runtime has no " name, XR_SUCCESS); }
    LOAD(GetRequirements, "xrGetVulkanGraphicsRequirements2KHR");
    LOAD(CreateVkInstance, "xrCreateVulkanInstanceKHR");
    LOAD(GetVkDevice, "xrGetVulkanGraphicsDevice2KHR");
    LOAD(CreateVkDevice, "xrCreateVulkanDeviceKHR");
    if (g.ext_refresh) {
        LOAD(EnumRates, "xrEnumerateDisplayRefreshRatesFB");
        LOAD(RequestRate, "xrRequestDisplayRefreshRateFB");
    }
    if (g.ext_perf) LOAD(PerfLevel, "xrPerfSettingsSetPerformanceLevelEXT");
    // (diagnostics / the boost governor: missing entry points only switch that part off)
    if (FL.timespec_ext) xrGetInstanceProcAddr(g.inst, "xrConvertTimespecTimeToTimeKHR", (PFN_xrVoidFunction *)&FL.to_time);
    if (FL.metrics_ext) {
        xrGetInstanceProcAddr(g.inst, "xrSetPerformanceMetricsStateMETA", (PFN_xrVoidFunction *)&FL.set_metrics);
        xrGetInstanceProcAddr(g.inst, "xrQueryPerformanceMetricsCounterMETA", (PFN_xrVoidFunction *)&FL.query_metrics);
        xrStringToPath(g.inst, "/perfmetrics_meta/device/gpu_utilization", &FL.gpu_path);
    }
    if (FL.boost && !(g.ext_perf && FL.set_metrics && FL.query_metrics)) xr_log("GPU boost: the runtime lacks performance settings or metrics: off"), FL.boost = false;
#undef LOAD
    XrGraphicsRequirementsVulkan2KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    r = g.GetRequirements(g.inst, g.system, &req);
    if (XR_FAILED(r)) { xr_abort(); return bail("xrGetVulkanGraphicsRequirements2KHR", r); }
    g.vk_min = (uint32_t)XR_VERSION_MAJOR(req.minApiVersionSupported) << 22 | (uint32_t)XR_VERSION_MINOR(req.minApiVersionSupported) << 12;
    g.vk_max = (uint32_t)XR_VERSION_MAJOR(req.maxApiVersionSupported) << 22 | (uint32_t)XR_VERSION_MINOR(req.maxApiVersionSupported) << 12;
    g.have_reqs = true;
    xr_log("system ready; the runtime wants Vulkan %u.%u to %u.%u", (unsigned)XR_VERSION_MAJOR(req.minApiVersionSupported),
           (unsigned)XR_VERSION_MINOR(req.minApiVersionSupported), (unsigned)XR_VERSION_MAJOR(req.maxApiVersionSupported),
           (unsigned)XR_VERSION_MINOR(req.maxApiVersionSupported));
    return true;
}

// ================================================================== Vulkan through the runtime (XR_KHR_vulkan_enable2)
// Required order: xr_init (incl. the graphics requirements call) -> Vulkan instance by xrCreateVulkanInstanceKHR ->
// the physical device the runtime names -> Vulkan device by xrCreateVulkanDeviceKHR -> xrCreateSession with that device.
uint32_t xr_vk_api_version(uint32_t wanted) {
    if (!g.have_reqs) return wanted;
    uint32_t wmaj = VK_API_VERSION_MAJOR(wanted), wmin = VK_API_VERSION_MINOR(wanted);
    uint32_t maj = g.vk_max >> 22, min = (g.vk_max >> 12) & 0x3ff;
    if (wmaj > maj || (wmaj == maj && wmin > min)) {
        xr_log("Vulkan %u.%u asked for, the runtime allows up to %u.%u: asking for that", wmaj, wmin, maj, min);
        return VK_MAKE_API_VERSION(0, maj, min, 0);
    }
    return wanted;
}

VkResult xr_vk_create_instance(const VkInstanceCreateInfo *ci, VkInstance *out) {
    XrVulkanInstanceCreateInfoKHR xci = {XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xci.systemId = g.system;
    xci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;   // (volk's: the driver the renderer already loaded)
    xci.vulkanCreateInfo = ci;
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    XrResult r = g.CreateVkInstance(g.inst, &xci, out, &vr);
    if (XR_FAILED(r)) { xr_log("xrCreateVulkanInstanceKHR failed (%s)", res_name(r)); return VK_ERROR_INITIALIZATION_FAILED; }
    return vr;
}

VkPhysicalDevice xr_vk_physical_device(VkInstance inst) {
    XrVulkanGraphicsDeviceGetInfoKHR gi = {XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    gi.systemId = g.system;
    gi.vulkanInstance = inst;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (XR_FAILED(g.GetVkDevice(g.inst, &gi, &pd))) return VK_NULL_HANDLE;
    return pd;
}

VkResult xr_vk_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out) {
    XrVulkanDeviceCreateInfoKHR xdi = {XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xdi.systemId = g.system;
    xdi.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xdi.vulkanPhysicalDevice = pd;
    xdi.vulkanCreateInfo = ci;
    VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
    XrResult r = g.CreateVkDevice(g.inst, &xdi, out, &vr);
    if (XR_FAILED(r)) { xr_log("xrCreateVulkanDeviceKHR failed (%s)", res_name(r)); return VK_ERROR_INITIALIZATION_FAILED; }
    return vr;
}

// ================================================================== session, spaces, swapchain
static void size_init(void) {
    if (g.w) return;
    g.w = SCREEN_W_PX, g.h = SCREEN_H_PX;
    const char *e = getenv("LARECOMP_XR_RES");   // WxH: the window image (and the screen's picture) size
    unsigned w, h;
    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 640 && h >= 360 && w <= 4096 && h <= 4096) g.w = w, g.h = h;
    else if (xr_stereo_wanted()) g.w = 1280, g.h = 720;   // stereo: the GPU draws every frame once per eye (LARECOMP_XR_RES overrides)
    g.sw = g.w, g.sh = g.h;
    if (xr_stereo_wanted()) {   // the flat screen (menus, map, cutscenes, title) is drawn once per frame, not per eye: give it its own, larger image (LARECOMP_XR_SCREEN_RES=WxH, 0x0 = same as the eyes).
        unsigned sw = 1920, sh = 1080;   // 1920 px over the 60 deg screen = 32 px per degree at its middle (the panel has 20-25): a little supersampled
        const char *se = getenv("LARECOMP_XR_SCREEN_RES");
        if (se && sscanf(se, "%ux%u", &sw, &sh) == 2 && (sw == 0 || (sw >= 640 && sh >= 360 && sw <= 4096 && sh <= 4096))) { if (!sw) sw = g.w, sh = g.h; }
        if (sw >= g.w && sh >= g.h) g.sw = sw, g.sh = sh;
    }
}
// The window images' size: the largest channel. xr_eye_extent: what an eye frame is drawn at (the viewport inside the window image); the screen frame uses all of it.
VkExtent2D xr_screen_extent(void) { size_init(); return (VkExtent2D){g.sw, g.sh}; }
VkExtent2D xr_eye_extent(void) { size_init(); return (VkExtent2D){g.w, g.h}; }
// Where the flat screen quad hangs (world-locked, in the base space) and its size, for the laser pointer (xr_quest_input.c). False: head-locked or not placed yet.
static float screen_width_m(float aspect);
extern bool xr_qin_menu_card(XrPosef *pose, float *w, float *h);   // xr_quest_input.c: the VR menu held at the left hand
bool xr_screen_quad(XrPosef *pose, float *w, float *h) {
    if (xr_qin_menu_card(pose, w, h)) return true;   // (the laser meets the card in the hand)
    if (g.head_locked || !g.placed || !g.sw) return false;
    float sw = screen_width_m((float)g.sw / (float)g.sh);
    *pose = g.quad, *w = sw, *h = sw * (float)g.sh / (float)g.sw;
    return true;
}
// The VR menu's / both sticks' recenter on the Quest: counts like the Oculus button's (the stereo reference and the hands' reference yaw follow it)
void xr_request_recenter(void) { atomic_fetch_add(&g.client_recenter, 1); }
float xr_display_hz(void) { return (float)atomic_load(&g.display_hz_x10) / 10.0f; }

static XrSpace make_space(XrReferenceSpaceType t) {
    XrReferenceSpaceCreateInfo rci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rci.referenceSpaceType = t;
    rci.poseInReferenceSpace.orientation.w = 1;
    XrSpace s = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateReferenceSpace(g.session, &rci, &s))) return XR_NULL_HANDLE;
    return s;
}

// The swapchain: sRGB when offered. The renderer's window image is UNORM, its bytes already gamma-encoded, copied raw
// (vkCmdCopyImage between the size-compatible UNORM / SRGB twins), so the compositor decodes them as sRGB.
static int64_t pick_format(void) {
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateSwapchainFormats(g.session, 0, &n, NULL)) || !n) return 0;
    int64_t *f = calloc(n, sizeof *f);
    if (!f) return 0;
    int64_t pick = 0;
    if (XR_SUCCEEDED(xrEnumerateSwapchainFormats(g.session, n, &n, f))) {
        for (uint32_t i = 0; i < n; i++) if (f[i] == VK_FORMAT_R8G8B8A8_SRGB) pick = f[i];
        if (!pick) for (uint32_t i = 0; i < n; i++) if (f[i] == VK_FORMAT_R8G8B8A8_UNORM) pick = f[i];
    }
    free(f);
    return pick;
}

static bool make_chan(struct Chan *c, const char *name, uint32_t w, uint32_t h) {
    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = g.format, ci.sampleCount = 1, ci.width = w, ci.height = h, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
    XrResult r = XRQ(xrCreateSwapchain(g.session, &ci, &c->sc));
    if (XR_FAILED(r)) { c->sc = XR_NULL_HANDLE; return bail("xrCreateSwapchain", r); }
    uint32_t count = 0;
    r = xrEnumerateSwapchainImages(c->sc, 0, &count, NULL);
    if (XR_FAILED(r) || !count || count > MAX_IMAGES) return bail("xrEnumerateSwapchainImages (count)", r);
    XrSwapchainImageVulkan2KHR si[MAX_IMAGES];
    for (int i = 0; i < MAX_IMAGES; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
    r = xrEnumerateSwapchainImages(c->sc, MAX_IMAGES, &c->n_images, (XrSwapchainImageBaseHeader *)si);
    if (XR_FAILED(r) || !c->n_images) return bail("xrEnumerateSwapchainImages", r);
    for (uint32_t i = 0; i < c->n_images; i++) c->images[i] = si[i].image;
    xr_log("%s swapchain %ux%u, format %d (%s), %u images%s", name, w, h, (int)g.format, g.srgb ? "sRGB" : "UNORM", c->n_images,
           g.srgb ? "" : "; WARNING: no sRGB format, the picture will look washed out (gamma applied twice)");
    return true;
}
static bool make_swapchain(void) {
    int64_t fmt = pick_format();
    if (!fmt) return bail("no RGBA8 swapchain format offered", XR_SUCCESS);
    g.format = fmt, g.srgb = fmt == VK_FORMAT_R8G8B8A8_SRGB;
    if (!make_chan(&g.ch[0], "screen", g.sw, g.sh)) return false;
    if (g.stereo && (!make_chan(&g.ch[1], "left eye", g.w, g.h) || !make_chan(&g.ch[2], "right eye", g.w, g.h))) return false;
    return true;
}

static void *frame_thread(void *arg);

// ---- the stream client's hooks (xr_client.h)
void xr_client_prepare(void) { g.client = true; }
void xr_client_install(XrClientFrameFn fn) { g.client_fn = fn; }
bool xr_client_has_surface_swapchain(void) { return g.ext_ssc; }
// The client could not start after xr_init: forget everything so the normal (screen mode) start makes its own instance.
void xr_client_abort(void) {
    g.client = false, g.ext_ssc = false, g.client_fn = NULL;
    xr_abort();
}

bool xr_session_create(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, uint32_t qfam, uint32_t qindex) {
    g.stereo = xr_stereo_wanted();
    size_init();
    pthread_mutex_init(&g.pose_mu, NULL);
    pthread_mutex_init(&g.pub_mu, NULL);
    XrGraphicsBindingVulkan2KHR bind = {XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    bind.instance = inst, bind.physicalDevice = pd, bind.device = dev, bind.queueFamilyIndex = qfam, bind.queueIndex = qindex;
    XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &bind;
    sci.systemId = g.system;
    XrResult r = XRQ(xrCreateSession(g.inst, &sci, &g.session));
    if (XR_FAILED(r)) { g.session = XR_NULL_HANDLE; return bail("xrCreateSession", r); }
    g.base = make_space(XR_REFERENCE_SPACE_TYPE_LOCAL);
    g.view = make_space(XR_REFERENCE_SPACE_TYPE_VIEW);
    const char *e = getenv("LARECOMP_XR_SCREEN");   // head | world (default world, or the setting xr_head_locked)
    g.head_locked = e && *e ? !strcmp(e, "head") : g_settings.xr_head_locked;
    bool spaces = g.base != XR_NULL_HANDLE && g.view != XR_NULL_HANDLE;
    if (g.client) xr_log("stream client: no game swapchain (the decoder's Surface is the picture)");
    if (!spaces || (!g.client && !make_swapchain())) {
        if (!spaces) bail("xrCreateReferenceSpace", XR_SUCCESS);   // (make_swapchain says its own reason)
        for (int i = 0; i < 3; i++) if (g.ch[i].sc != XR_NULL_HANDLE) xrDestroySwapchain(g.ch[i].sc), g.ch[i].sc = XR_NULL_HANDLE;
        if (g.base != XR_NULL_HANDLE) xrDestroySpace(g.base);
        if (g.view != XR_NULL_HANDLE) xrDestroySpace(g.view);
        xrDestroySession(g.session);
        g.base = XR_NULL_HANDLE, g.view = XR_NULL_HANDLE, g.session = XR_NULL_HANDLE;
        return false;
    }
    if (pthread_create(&g.thread, NULL, frame_thread, NULL) != 0) {
        for (int i = 0; i < 3; i++) if (g.ch[i].sc != XR_NULL_HANDLE) xrDestroySwapchain(g.ch[i].sc), g.ch[i].sc = XR_NULL_HANDLE;
        xrDestroySpace(g.base), xrDestroySpace(g.view), xrDestroySession(g.session);
        g.base = XR_NULL_HANDLE, g.view = XR_NULL_HANDLE, g.session = XR_NULL_HANDLE;
        return bail("the frame thread could not be started", XR_SUCCESS);
    }
    pthread_detach(g.thread);
    g.thread_up = true;
    if (g.client) xr_log("session created on queue family %u index %u (stream client)", qfam, qindex);
    else xr_log("session created on queue family %u index %u; %s; screen %s, %.1f m wide at %.1f m", qfam, qindex,
                g.stereo ? "STEREO mode (projection layer, one eye per game frame)" : "screen mode", g.head_locked ? "head-locked" : "world-locked",
                screen_width_m(16.0f / 9.0f), SCREEN_DIST_M);
    return true;
}

// ================================================================== session states
static void session_began(void) {
    if (g.ext_refresh) {   // 72 Hz: the game's 36 fps is even on it (chosen for that); LARECOMP_XR_HZ overrides
        uint32_t n = 0;
        float rates[32];
        float want = getenv("LARECOMP_XR_HZ") && atof(getenv("LARECOMP_XR_HZ")) > 0 ? (float)atof(getenv("LARECOMP_XR_HZ")) : REFRESH_HZ;
        bool offered = false;
        if (XR_SUCCEEDED(g.EnumRates(g.session, 0, &n, NULL)) && n && n <= 32 && XR_SUCCEEDED(g.EnumRates(g.session, n, &n, rates)))
            for (uint32_t i = 0; i < n; i++) offered |= fabsf(rates[i] - want) < 0.5f;
        if (offered) { bool ok = XR_SUCCEEDED(g.RequestRate(g.session, want)); if (ok) atomic_store(&g.refresh_hz_x10, (uint32_t)(want * 10.0f + 0.5f)); xr_log("display refresh %.0f Hz requested: %s", want, ok ? "ok" : "failed"); }
        else xr_log("display refresh %.0f Hz is not offered: the runtime's default stays", want);
    }
    if (g.ext_perf) {
        g.PerfLevel(g.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
        g.PerfLevel(g.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
    }
    FL.gov = (XrGpuGov){0};
    if (FL.set_metrics) {
        XrPerformanceMetricsStateMETA ms = {XR_TYPE_PERFORMANCE_METRICS_STATE_META};
        ms.enabled = XR_TRUE;
        XrResult r = FL.set_metrics(g.session, &ms);
        xr_log("performance metrics (GPU load): %s%s%s", XR_SUCCEEDED(r) ? "on" : "failed", FL.boost ? "; boost while the load is high" : "", FL.log ? "; frame log" : "");
    }
}

static const char *state_name(XrSessionState s) {
    switch (s) {
    case XR_SESSION_STATE_IDLE: return "IDLE";
    case XR_SESSION_STATE_READY: return "READY";
    case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
    case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
    case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
    case XR_SESSION_STATE_STOPPING: return "STOPPING";
    case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
    case XR_SESSION_STATE_EXITING: return "EXITING";
    default: return "?";
    }
}

// The game holds at its next present while the session is stopped (Home over it, the headset off the head) and goes on from that frame at READY: the pause the flat app has in the
// background (nvn/objects.c nvn_background, which also lets a save being written finish and never holds a streaming host).
#ifdef __ANDROID__
void nvn_background(bool on);
#define GAME_HOLD(on) nvn_background(on)
#else
#define GAME_HOLD(on) ((void)0)
#endif
static void quit_app(const char *why) {
    GAME_HOLD(false);
    xr_log("quitting: %s", why);
    atomic_store(&g.running, false);
    atomic_store(&g.exiting, true);
    SDL_Event e = {.type = SDL_EVENT_QUIT};   // the game's own clean exit (ui_run)
    SDL_PushEvent(&e);
}

static void poll_events(void) {
    XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(g.inst, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            XrSessionState st = ((XrEventDataSessionStateChanged *)&ev)->state;
            xr_log("session state %s -> %s", state_name(g.state), state_name(st));
            g.state = st;
            if (st == XR_SESSION_STATE_READY && !atomic_load(&g.running) && !atomic_load(&g.exiting)) {
                XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult r = XRQ(xrBeginSession(g.session, &bi));
                if (XR_SUCCEEDED(r)) { atomic_store(&g.running, true); session_began(); GAME_HOLD(false); }
                else xr_log("xrBeginSession failed (%s)", res_name(r));
            } else if (st == XR_SESSION_STATE_STOPPING && atomic_load(&g.running)) {
                atomic_store(&g.running, false);
                XRQ(xrEndSession(g.session));
                GAME_HOLD(true);
            } else if (st == XR_SESSION_STATE_EXITING || st == XR_SESSION_STATE_LOSS_PENDING) {
                quit_app(st == XR_SESSION_STATE_EXITING ? "the runtime ended the session" : "the session was lost");
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING: quit_app("the runtime is going away (instance loss)"); break;
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:   // the Oculus button's recenter: the screen comes up ahead again
            xr_log("reference space change (recenter): the screen is placed again");
            atomic_store(&g.replace, true);
            atomic_fetch_add(&g.client_recenter, 1);
            break;
        case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
            const XrEventDataDisplayRefreshRateChangedFB *e = (const XrEventDataDisplayRefreshRateChangedFB *)&ev;
            xr_log("refresh rate %.0f -> %.0f Hz", e->fromDisplayRefreshRate, e->toDisplayRefreshRate);
            atomic_store(&g.refresh_hz_x10, (uint32_t)(e->toDisplayRefreshRate * 10.0f + 0.5f));
            break;
        }
        case XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT: {
            const XrEventDataPerfSettingsEXT *e = (const XrEventDataPerfSettingsEXT *)&ev;
            xr_log("performance notice: %s, sub domain %d, level %d -> %d", e->domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT ? "GPU" : "CPU", (int)e->subDomain, (int)e->fromLevel, (int)e->toLevel);
            if (e->domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT && e->subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT)
                FL.heat = e->toLevel != XR_PERF_SETTINGS_NOTIF_LEVEL_NORMAL_EXT;
            break;
        }
        default: break;
        }
        ev = (XrEventDataBuffer){XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// ================================================================== the game's side: present into the swapchain
static uint64_t mono_ns(void);
static bool xr_sw_allowed_now(void);
static _Atomic uint64_t gov_wait_ns;    // how long the game thread waited for its start signal this frame (the SpaceWarp governor, below)
// The render / game thread that presents is the only caller of these three. They never wait for the display (no xrWaitFrame).
bool xr_frame_begin(void) {
    if (g.session == XR_NULL_HANDLE || atomic_load(&g.exiting) || g.ch[0].dead) return false;
    if (!atomic_load(&g.running) || !atomic_load(&g.should_render)) {   // not READY yet, stopped, or not shown: no picture;
        SDL_Delay(8);                                                    // the game goes on at a pace that does not burn a core
        return false;
    }
    // LARECOMP_XR_PACE=N: one game frame per N display frames, started right after a display frame went out (e.g. 120 Hz with N = 2: an exact 60 fps with a fixed
    // latency, every image shown twice). Unpaced, the game (66 fps) beats against the display (72 Hz): the age of the shown image, and so the translation error the
    // runtime cannot correct (rotation-only timewarp), changes from frame to frame, and a strafe shows a doubled / smeared object.
    static int pace = -1;
    static bool pace_env;
    static uint64_t last;
    if (pace < 0) {
        const char *e = getenv("LARECOMP_XR_PACE");
        pace = e && atoi(e) >= 0 && atoi(e) <= 4 ? atoi(e) : 0;
        pace_env = e != NULL;
        if (pace) xr_log("game paced to every %d display frame(s) (LARECOMP_XR_PACE)", pace);
    }
    atomic_store(&gov_wait_ns, 0);
    if ((pace || !pace_env) && g.stereo && xr_sw_active() && xr_sw_allowed_now()) {   // SpaceWarp: one game frame per frame of the frame thread, started when it has the head pose of that frame
        static uint64_t last_go;
        uint64_t t0 = mono_ns();
        while (atomic_load(&g.go_frames) == last_go && mono_ns() - t0 < 60000000ull && !atomic_load(&g.exiting)) {
            struct timespec ts = {0, 250 * 1000};
            nanosleep(&ts, NULL);
        }
        last_go = atomic_load(&g.go_frames);
        atomic_store(&gov_wait_ns, mono_ns() - t0);
    } else if (pace && g.stereo) {
        uint64_t t0 = mono_ns();
        while (atomic_load(&g.disp_frames) < last + (uint64_t)pace && mono_ns() - t0 < 60000000ull && !atomic_load(&g.exiting)) {
            struct timespec ts = {0, 500 * 1000};
            nanosleep(&ts, NULL);
        }
        last = atomic_load(&g.disp_frames);
    }
    return true;
}

void xr_frame_select(int eye) { g.cur_ch = g.stereo && eye >= 0 && eye <= 1 ? eye + 1 : 0; }

static void swapwait_note(const char *what, int tries, bool ok);
// Acquire / wait / release of every swapchain image the game side takes, counted: an image acquired and never released (or released twice) would
// starve the compositor. Logged at the first imbalance (more than one acquired image outstanding, or a failed call) and when a stall is found.
enum { SC_SCREEN, SC_LEFT, SC_RIGHT, SC_OTHER, SC_N };
static struct { _Atomic uint64_t acq, acq_fail, waited, wait_fail, rel, rel_fail; } SC[SC_N];
static void swapcount_log(const char *when) {
    static const char *nm[SC_N] = {"screen", "left eye", "right eye", "other (depth, HUD, card, SpaceWarp)"};
    for (int i = 0; i < SC_N; i++)
        xr_log("swapchain counts %s: %s: acquired %llu (failed %llu), waited for %llu (gave up %llu), released %llu (failed %llu)", when, nm[i], (unsigned long long)atomic_load(&SC[i].acq),
               (unsigned long long)atomic_load(&SC[i].acq_fail), (unsigned long long)atomic_load(&SC[i].waited), (unsigned long long)atomic_load(&SC[i].wait_fail),
               (unsigned long long)atomic_load(&SC[i].rel), (unsigned long long)atomic_load(&SC[i].rel_fail));
}
static void swapcount_check(int i) {
    static _Atomic int said;
    uint64_t a = atomic_load(&SC[i].acq), r = atomic_load(&SC[i].rel);
    if ((a > r + 1 || r > a) && atomic_fetch_add(&said, 1) < 3) swapcount_log("IMBALANCE (an image acquired twice, or released without an acquire)");
}
// Wait for an acquired swapchain image: up to `units` x 100 ms. Without the render thread: 100 ms tries, as always. With it (nvn/render_thread.h): 4 ms tries
// with a short sleep between them. Seen once with the render thread on: from a stage load on EVERY wait ran into its 100 ms
// timeout, the display loop fell to 36 a second and the game to 7 fps with black eyes, and it never recovered; whatever starts it, a wait that gives
// up after 4 ms and comes back cannot hold anything of the runtime's for 100 ms at a time.
#include "../nvn/render_thread.h"
static XrResult swap_wait(XrSwapchain sc, int units, const char *what, bool need_running) {
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    XrResult r = XR_TIMEOUT_EXPIRED;
    uint64_t t_in = mono_ns();   // (the injected loss counts as part of the wait)
    {   // (test) LARECOMP_RENDER_THREAD_TEST_STALL=<from>[:<to>]: every wait of the presents from..to first loses 100 ms, as in the stall of run j_hand1, with the
        // render thread on or off (the cause of that stall is the headset runtime's, see docs/render-thread.md: this stands in for its effect, to show the recovery)
        static long at = -2, to = -1;
        if (at == -2) { const char *e = getenv("LARECOMP_RENDER_THREAD_TEST_STALL"); at = e ? atol(e) : -1; if (e && strchr(e, ':')) to = atol(strchr(e, ':') + 1); }
        extern uint64_t renderer_present_count(void);
        long f = (long)renderer_present_count();
        if (at >= 0 && f >= at && (to < 0 || f < to)) { struct timespec ts = {0, 100 * 1000 * 1000}; nanosleep(&ts, NULL); }
    }
    if (!rthr_on()) {
        int tries = 0;
        uint64_t t0 = t_in;
        wi.timeout = 100 * 1000 * 1000;
        for (; r == XR_TIMEOUT_EXPIRED && tries < units && (!need_running || atomic_load(&g.running)); tries++) r = xrWaitSwapchainImage(sc, &wi);
        swapwait_note(what, tries, r == XR_SUCCESS);
        if (rthr_recovered_off()) {   // (the render thread was turned off by a recovery: 200 quick waits in a row bring it back)
            static int quick;
            quick = r == XR_SUCCESS && mono_ns() - t0 < 20000000ull ? quick + 1 : 0;
            if (quick >= 200) { quick = 0; rthr_request_resume(); }
        }
        return r;
    }
    uint64_t t0 = t_in, budget = (uint64_t)units * 100000000ull + (mono_ns() - t_in);
    wi.timeout = 4 * 1000 * 1000;
    for (;;) {
        r = xrWaitSwapchainImage(sc, &wi);
        if (r != XR_TIMEOUT_EXPIRED || mono_ns() - t0 >= budget || (need_running && !atomic_load(&g.running))) break;
        struct timespec ts = {0, 500 * 1000};
        nanosleep(&ts, NULL);
    }
    uint64_t dt = mono_ns() - t0;
    swapwait_note(what, 1 + (int)(dt / 100000000ull), r == XR_SUCCESS);
    {   // Recovery: waits that take 90 ms or more one after the other for half a second in all: the render thread is turned off (rthr_request_fallback).
        static uint64_t streak_ns;
        static int streak_n;
        if (dt >= 90000000ull) streak_ns += dt, streak_n++; else streak_ns = 0, streak_n = 0;
        if (streak_ns >= 500000000ull && streak_n >= 3) {
            static bool said;
            if (!said) { said = true; xr_log("swapchain image waits: %d in a row took 90 ms or more (%.0f ms in all), the last one for the %s image", streak_n, streak_ns / 1e6, what); swapcount_log("at the stall"); }
            rthr_request_fallback("the swapchain image waits time out");
        }
    }
    return r;
}
static bool chan_acquire(struct Chan *c);
static bool acquire_wait(void) { return chan_acquire(&g.ch[g.cur_ch]); }
static bool chan_acquire(struct Chan *c) {
    if (c->dead) return false;
    if (c->held == 2) return true;
    if (c->held == 0) {
        uint32_t idx = 0;
        XrResult r = XRQ(xrAcquireSwapchainImage(c->sc, NULL, &idx));
        int ci = (int)(c - g.ch) < 3 ? (int)(c - g.ch) : SC_OTHER;
        if (XR_FAILED(r) || idx >= c->n_images) {
            if (atomic_fetch_add(&SC[ci].acq_fail, 1) < 3) xr_log("xrAcquireSwapchainImage failed for channel %d (%s)", ci, res_name(r)), swapcount_log("at a failed acquire");
            if (++c->fails >= 30) c->dead = true;   // (a few failures are the session stopping under us)
            return false;
        }
        atomic_fetch_add(&SC[ci].acq, 1);
        swapcount_check(ci);
        c->held = 1, c->held_idx = idx;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    (void)wi;
    XrResult r = swap_wait(c->sc, 50, c == &g.ch[0] ? "screen" : c == &g.ch[1] ? "left eye" : c == &g.ch[2] ? "right eye" : "channel", true);
    { int ci = (int)(c - g.ch) < 3 ? (int)(c - g.ch) : SC_OTHER; atomic_fetch_add(r == XR_SUCCESS ? &SC[ci].waited : &SC[ci].wait_fail, 1); }
    if (r != XR_SUCCESS) {
        if (r != XR_TIMEOUT_EXPIRED && ++c->fails >= 30) c->dead = true;
        return false;
    }
    c->fails = 0;
    c->held = 2;
    return true;
}

bool xr_frame_target(XrCopyTarget *t) {
    if (!acquire_wait()) return false;
    struct Chan *c = &g.ch[g.cur_ch];
    *t = (XrCopyTarget){c->images[c->held_idx], g.cur_ch ? g.w : g.sw, g.cur_ch ? g.h : g.sh, g.srgb};
    return true;
}

void xr_frame_end_eye(const XrEyeMeta *m) {
    struct Chan *c = &g.ch[g.cur_ch];
    if (c->held != 2) return;
    c->held = 0;
    int eye = g.cur_ch - 1;
    if (eye >= 0 && m) {   // the pose / field this image was drawn for, before the compositor can pick the image up
        pthread_mutex_lock(&g.pose_mu);
        g.pub[eye] = *m;
        pthread_mutex_unlock(&g.pose_mu);
    }
    {   // (test) LARECOMP_XR_TEST_DROP_RELEASE=<n>: the n-th release of the left eye's image is not made (what does a lost release look like?)
        static long drop = -2;
        if (drop == -2) { const char *e = getenv("LARECOMP_XR_TEST_DROP_RELEASE"); drop = e ? atol(e) : -1; }
        if (drop > 0 && eye == 0 && (long)atomic_load(&SC[SC_LEFT].rel) + 1 == drop) { drop = -1; xr_log("TEST: release %llu of the left eye's image dropped", (unsigned long long)atomic_load(&SC[SC_LEFT].rel) + 1); return; }
    }
    // (the copy was submitted on the session's queue before this: the runtime orders its use of the image after it)
    XrResult rr = XRQ(xrReleaseSwapchainImage(c->sc, NULL));
    { int ci = g.cur_ch < 3 ? g.cur_ch : SC_OTHER; atomic_fetch_add(XR_SUCCEEDED(rr) ? &SC[ci].rel : &SC[ci].rel_fail, 1); if (XR_FAILED(rr) && atomic_load(&SC[ci].rel_fail) <= 3) xr_log("xrReleaseSwapchainImage failed for channel %d (%s)", ci, res_name(rr)), swapcount_log("at a failed release"); }
    if (XR_SUCCEEDED(rr)) {
        if (eye >= 0) atomic_store(&FL.pub_seq, vk_pending_seq() - 1), atomic_fetch_add(&g.eye_published[eye], 1);
        else atomic_store(&g.published, true);
        atomic_fetch_add(&g.game_published, 1);
    }
}
void xr_frame_end(void) { xr_frame_end_eye(NULL); }

void xr_stereo_set_flat(bool flat) {
    if (atomic_exchange(&g.flat_now, flat) != flat) xr_log("view: %s", flat ? "flat (virtual screen)" : "stereo (eye layer)");
}
bool xr_head_sample(XrHeadSample *s) {
    pthread_mutex_lock(&g.pose_mu);
    *s = g.sample;
    pthread_mutex_unlock(&g.pose_mu);
    return s->valid;
}
bool xr_stereo_wanted(void) {
    const char *e = getenv("LARECOMP_SSHD_XR_MODE");
    return xr_wanted() && e && !strcmp(e, "stereo");
}

// ================================================================== the frame thread
static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// World-locked: the screen goes SCREEN_DIST_M ahead of the head along its heading (pitch left out), at head height, facing it.
static void place_screen(XrTime display) {
    XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(g.view, g.base, display, &hl)) && (hl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        vr_quat q = {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w};
        const float hq[4] = {q.x, q.y, q.z, q.w}, hp[3] = {hl.pose.position.x, hl.pose.position.y, hl.pose.position.z};
        const float yaw = xr_place_heading(hq);
        float sq[4], sp[3];
        xr_place_screen(hq, hp, SCREEN_DIST_M, sq, sp);        // (a head that lies back or looks down gets it where it looks, upright for it: xr_place.h)
        g.quad.orientation = (XrQuaternionf){sq[0], sq[1], sq[2], sq[3]};   // its +Z toward the head
        g.quad.position = (XrVector3f){sp[0], sp[1], sp[2]};
        g.placed = true;
        atomic_store(&g.replace, false);
        if (access("xrdrive.txt", F_OK) == 0) {   // the test driver (xr_quest_input.c): an unworn headset lies looking down or up, so the screen goes where it looks (for lens captures)
            const vr_vec3 g3 = vr_quat_rotate(q, vr_v3(0, 0, -1));
            g.quad.orientation = hl.pose.orientation;
            g.quad.position = (XrVector3f){hl.pose.position.x + g3.x * SCREEN_DIST_M, hl.pose.position.y + g3.y * SCREEN_DIST_M, hl.pose.position.z + g3.z * SCREEN_DIST_M};
        }
        xr_log("virtual screen placed at (%.2f, %.2f, %.2f), heading %.0f deg", g.quad.position.x, g.quad.position.y, g.quad.position.z,
               yaw * 57.29578f);
    } else if (!g.placed) {   // no head pose yet: straight ahead of the origin
        g.quad = (XrPosef){{0, 0, 0, 1}, {0, 0, -SCREEN_DIST_M}};
    }
}

// ---- stereo: the head and eyes at the predicted display time, and the projection layer from the newest eye images
static void locate_head(XrTime t) {
    XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
    XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = t;
    li.space = g.view;   // the eyes in head space: their offsets (the real IPD) and fields
    XrViewState vs = {XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t nv = 0;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    bool ok = XR_SUCCEEDED(xrLocateSpace(g.view, g.base, t, &hl)) && (hl.locationFlags & need) == need &&
              XR_SUCCEEDED(xrLocateViews(g.session, &li, &vs, 2, &nv, v)) && nv == 2 &&
              (vs.viewStateFlags & (XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT)) ==
                  (XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT);
    if (ok) xr_pose_log(hl.pose.position.x, hl.pose.position.y, hl.pose.position.z, hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w);
    pthread_mutex_lock(&g.pose_mu);
    XrHeadSample *s = &g.sample;
    s->valid = ok;
    if (ok) {
        s->head = (XrPoseF){{hl.pose.position.x, hl.pose.position.y, hl.pose.position.z},
                            {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w}};
        for (int i = 0; i < 2; i++) {
            s->eye_pos[i][0] = v[i].pose.position.x, s->eye_pos[i][1] = v[i].pose.position.y, s->eye_pos[i][2] = v[i].pose.position.z;
            s->eye_q[i][0] = v[i].pose.orientation.x, s->eye_q[i][1] = v[i].pose.orientation.y;
            s->eye_q[i][2] = v[i].pose.orientation.z, s->eye_q[i][3] = v[i].pose.orientation.w;
            s->fov[i][0] = tanf(-v[i].fov.angleLeft), s->fov[i][1] = tanf(v[i].fov.angleRight);
            s->fov[i][2] = tanf(v[i].fov.angleUp), s->fov[i][3] = tanf(-v[i].fov.angleDown);
        }
        s->recenter = atomic_load(&g.client_recenter);
        s->seq++;
        s->for_time = (int64_t)t;
        static bool logged;
        if (!logged) {
            logged = true;
            xr_log("stereo: eyes at x %.1f / %.1f mm (ipd %.1f mm), fov L %.0f/%.0f/%.0f/%.0f deg R %.0f/%.0f/%.0f/%.0f deg, eye canting q.y %.3f / %.3f",
                   (double)s->eye_pos[0][0] * 1000, (double)s->eye_pos[1][0] * 1000, (double)(s->eye_pos[1][0] - s->eye_pos[0][0]) * 1000,
                   (double)v[0].fov.angleLeft * 57.3, (double)v[0].fov.angleRight * 57.3, (double)v[0].fov.angleUp * 57.3, (double)v[0].fov.angleDown * 57.3,
                   (double)v[1].fov.angleLeft * 57.3, (double)v[1].fov.angleRight * 57.3, (double)v[1].fov.angleUp * 57.3, (double)v[1].fov.angleDown * 57.3,
                   (double)s->eye_q[0][1], (double)s->eye_q[1][1]);
        }
    }
    pthread_mutex_unlock(&g.pose_mu);
}

static void qrot_f(const float q[4], const float v[3], float o[3]) {   // q * v * q^-1
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}

// Both eyes have an image and a pose: the projection layer, each view at the pose and field its image was drawn for.
// ---- depth swapchains (one per eye) for XR_KHR_composition_layer_depth; the game copies its scene depth into them (device.c)
static struct {
    bool tried;
    int64_t fmt;
    XrSwapchain sc[2];
    VkImage images[2][MAX_IMAGES];
    uint32_t n[2];
    int held[2];
    uint32_t idx[2];
    float nearz, farz;   // (under g.pose_mu)
    _Atomic bool ready;
    _Atomic uint64_t pub[2];
} D;
int64_t xr_depth_format(void) { return D.fmt; }
bool xr_depth_prepare(int64_t game_format) {
    if (D.tried) return atomic_load(&D.ready);
    D.tried = true;
    const char *off = getenv("LARECOMP_SSHD_XR_DEPTH");
    if (off && !atoi(off)) { xr_log("depth layer: off (LARECOMP_SSHD_XR_DEPTH=0)"); return false; }
    if (!g.ext_depth || !g.stereo) return false;
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateSwapchainFormats(g.session, 0, &n, NULL)) || !n) return false;
    int64_t *f = calloc(n, sizeof *f);
    // the game's depth format, or the format whose depth aspect a vkCmdCopyImage of the depth aspect may target (D32S8 -> D32, D24S8 -> X8D24, D16S8 -> D16)
    int64_t want[2] = {game_format, game_format == 130 ? 126 : game_format == 129 ? 125 : game_format == 128 ? 124 : 0}, vk_format = 0;
    char list[400] = "";
    if (f && XR_SUCCEEDED(xrEnumerateSwapchainFormats(g.session, n, &n, f)))
        for (uint32_t i = 0; i < n; i++) {
            if (f[i] >= 124 && f[i] <= 130) snprintf(list + strlen(list), sizeof list - strlen(list), " %d", (int)f[i]);
            if (want[1] && f[i] == want[1] && vk_format != want[0]) vk_format = want[1];
            if (f[i] == want[0]) vk_format = want[0];
        }
    free(f);
    if (!vk_format) { xr_log("depth layer: the runtime offers no depth swapchain format that matches the game's depth format %d (offered:%s): no depth is submitted", (int)game_format, list); return false; }
    D.fmt = vk_format;
    for (int e = 0; e < 2; e++) {
        XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        ci.format = vk_format, ci.sampleCount = 1, ci.width = g.w, ci.height = g.h, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
        XrResult r = XRQ(xrCreateSwapchain(g.session, &ci, &D.sc[e]));
        if (XR_FAILED(r)) { D.sc[e] = XR_NULL_HANDLE; xr_log("depth layer: xrCreateSwapchain failed (%s)", res_name(r)); return false; }
        XrSwapchainImageVulkan2KHR si[MAX_IMAGES];
        for (int i = 0; i < MAX_IMAGES; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
        r = xrEnumerateSwapchainImages(D.sc[e], MAX_IMAGES, &D.n[e], (XrSwapchainImageBaseHeader *)si);
        if (XR_FAILED(r) || !D.n[e]) { xr_log("depth layer: xrEnumerateSwapchainImages failed"); return false; }
        for (uint32_t i = 0; i < D.n[e]; i++) D.images[e][i] = si[i].image;
    }
    xr_log("depth layer: two %ux%u depth swapchains, format %d, %u images each", g.w, g.h, (int)vk_format, D.n[0]);
    atomic_store(&D.ready, true);
    return true;
}
bool xr_depth_target(int eye, XrCopyTarget *t) {
    if (!atomic_load(&D.ready) || eye < 0 || eye > 1) return false;
    if (D.held[eye] == 0) {
        uint32_t idx = 0;
        if (XR_FAILED(XRQ(xrAcquireSwapchainImage(D.sc[eye], NULL, &idx))) || idx >= D.n[eye]) return false;
        D.held[eye] = 1, D.idx[eye] = idx;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100 * 1000 * 1000;
    XrResult r = XR_TIMEOUT_EXPIRED;
    r = swap_wait(D.sc[eye], 20, "depth", false);
    if (r != XR_SUCCESS) return false;
    D.held[eye] = 2;
    *t = (XrCopyTarget){D.images[eye][D.idx[eye]], g.w, g.h, false};
    return true;
}
void xr_depth_release(int eye, float nearz, float farz) {
    if (eye < 0 || eye > 1 || D.held[eye] != 2) return;
    D.held[eye] = 0;
    pthread_mutex_lock(&g.pose_mu);
    D.nearz = nearz, D.farz = farz;
    pthread_mutex_unlock(&g.pose_mu);
    if (XR_SUCCEEDED(XRQ(xrReleaseSwapchainImage(D.sc[eye], NULL)))) atomic_fetch_add(&D.pub[eye], 1);
}


// ---- Application SpaceWarp (XR_FB_space_warp; LARECOMP_SSHD_XR_SPACEWARP=1; sshd/docs/quest-spacewarp.md): a motion vector swapchain (RGBA16F) and a depth swapchain, both
// 2-layer arrays of the runtime's recommended size (layer = eye). The game thread draws into them once per stereo game frame (runtime/nvn/vulkan/appsw.c) and releases them with
// the eye images inside one xr_pub_begin / xr_pub_end bracket; the frame thread chains them to the projection views of the first display frame that shows that game frame.
// The runtime then runs the app at half the display rate and makes every other display frame itself. A game frame shown again (the game was late) goes without the chain.
static struct {
    _Atomic bool tried;
    _Atomic bool ready;
    XrSwapchain mv, dp;
    VkImage mvi[MAX_IMAGES], dpi[MAX_IMAGES];
    uint32_t nm, nd;
    int64_t dfmt;
    int held;
    uint32_t im, id;
    bool pending, pending_skip;     // released inside the open bracket (game thread)
    // under g.pub_mu
    uint64_t seq;                   // the game frame (g.frame_seq) the newest released motion vector / depth images belong to
    bool skip;                      // that frame asks for no extrapolation (camera cut, a late frame)
    float nearz, farz;
    // frame thread
    uint64_t submitted;             // the last game frame submitted with the chain
    bool sync_ok;                   // the game's frames come in time: the frame thread waits for them inside its frame
    uint64_t n_sw, n_plain, n_skip, n_late;
} SWP;
bool xr_sw_wanted(void) {   // the env line wins; else the setting, which the VR menu changes while playing
    static int env = -2;
    if (env == -2) { const char *e = getenv("LARECOMP_SSHD_XR_SPACEWARP"); settings_load(); env = e && *e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env != 0 : g_settings.xr_spacewarp;
}
bool xr_sw_capable(void) { return g.ext_sw && g.stereo; }
bool xr_sw_active(void) { return g.ext_sw && g.stereo && xr_sw_wanted(); }
static bool sw_chain_make(int64_t fmt, XrSwapchainUsageFlags usage, XrSwapchain *out, VkImage *imgs, uint32_t *n) {
    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = usage, ci.format = fmt, ci.sampleCount = 1, ci.width = g.sw_w, ci.height = g.sw_h, ci.faceCount = 1, ci.arraySize = 2, ci.mipCount = 1;
    XrResult r = XRQ(xrCreateSwapchain(g.session, &ci, out));
    if (XR_FAILED(r)) { *out = XR_NULL_HANDLE; return false; }
    XrSwapchainImageVulkan2KHR si[MAX_IMAGES];
    for (int i = 0; i < MAX_IMAGES; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
    r = xrEnumerateSwapchainImages(*out, MAX_IMAGES, n, (XrSwapchainImageBaseHeader *)si);
    if (XR_FAILED(r) || !*n) return false;
    for (uint32_t i = 0; i < *n; i++) imgs[i] = si[i].image;
    return true;
}
// The size of one eye's motion vector / depth image and the depth swapchain's VkFormat. Makes the swapchains at the first call (game thread). False: no SpaceWarp.
bool xr_sw_size(uint32_t *w, uint32_t *h, int64_t *depth_format) {
    if (!atomic_load(&SWP.tried)) {
        if (!xr_sw_active()) return false;
        atomic_store(&SWP.tried, true);
        uint32_t n = 0;
        int64_t f[256];
        bool have_mv = false;
        int64_t dfmt = 0;
        if (XR_SUCCEEDED(xrEnumerateSwapchainFormats(g.session, 0, &n, NULL)) && n && n <= 256 && XR_SUCCEEDED(xrEnumerateSwapchainFormats(g.session, n, &n, f)))
            for (uint32_t i = 0; i < n; i++) {
                if (f[i] == 97) have_mv = true;                                   // VK_FORMAT_R16G16B16A16_SFLOAT
                if (f[i] == 126 || (f[i] == 124 && dfmt != 126)) dfmt = f[i];     // D32_SFLOAT, else D16_UNORM
            }
        if (!have_mv || !dfmt) { xr_log("space warp: the runtime offers no RGBA16F / D32 / D16 swapchain format (%d, %d): off", (int)have_mv, (int)dfmt); return false; }
        if (!sw_chain_make(97, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT, &SWP.mv, SWP.mvi, &SWP.nm) ||
            !sw_chain_make(dfmt, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT, &SWP.dp, SWP.dpi, &SWP.nd)) {
            xr_log("space warp: the motion vector / depth swapchains could not be made: off");
            return false;
        }
        SWP.dfmt = dfmt;
        xr_log("space warp: motion vector swapchain RGBA16F + depth swapchain format %d, %ux%u, 2 layers (eyes), %u + %u images", (int)dfmt, g.sw_w, g.sw_h, SWP.nm, SWP.nd);
        atomic_store(&SWP.ready, true);
    }
    if (!atomic_load(&SWP.ready)) return false;
    *w = g.sw_w, *h = g.sw_h, *depth_format = SWP.dfmt;
    return true;
}
static bool sw_wait(XrSwapchain sc) {
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100 * 1000 * 1000;
    XrResult r = XR_TIMEOUT_EXPIRED;
    r = swap_wait(sc, 20, "motion vectors / depth (SpaceWarp)", false);
    return r == XR_SUCCESS;
}
// This game frame's motion vector and depth images (acquired, waited for): the caller draws into both layers of each.
bool xr_sw_target(VkImage *mv, VkImage *depth) {
    if (!atomic_load(&SWP.ready)) return false;
    if (SWP.held == 0) {
        uint32_t a = 0, b = 0;
        if (XR_FAILED(XRQ(xrAcquireSwapchainImage(SWP.mv, NULL, &a))) || a >= SWP.nm) return false;
        if (!sw_wait(SWP.mv)) { XRQ(xrReleaseSwapchainImage(SWP.mv, NULL)); return false; }
        if (XR_FAILED(XRQ(xrAcquireSwapchainImage(SWP.dp, NULL, &b))) || b >= SWP.nd || !sw_wait(SWP.dp)) { XRQ(xrReleaseSwapchainImage(SWP.mv, NULL)); if (b < SWP.nd) XRQ(xrReleaseSwapchainImage(SWP.dp, NULL)); return false; }
        SWP.held = 2, SWP.im = a, SWP.id = b;
    }
    *mv = SWP.mvi[SWP.im], *depth = SWP.dpi[SWP.id];
    return true;
}
// After the submission that drew them, inside the frame's xr_pub_begin / xr_pub_end bracket. nearz / farz: the distances (metres) of depth 0 / 1. skip: no extrapolation from this frame.
void xr_sw_release(float nearz, float farz, bool skip) {
    if (SWP.held != 2) return;
    SWP.held = 0;
    bool ok = XR_SUCCEEDED(XRQ(xrReleaseSwapchainImage(SWP.mv, NULL)));
    ok = XR_SUCCEEDED(XRQ(xrReleaseSwapchainImage(SWP.dp, NULL))) && ok;
    if (ok) SWP.pending = true, SWP.pending_skip = skip, SWP.nearz = nearz, SWP.farz = farz;
}
static void gov_frame(void);
// A game frame's releases are one unit for the frame thread.
void xr_pub_begin(void) { pthread_mutex_lock(&g.pub_mu); SWP.pending = false; }
void xr_pub_end(bool stereo_pair) {
    if (stereo_pair && atomic_load(&SWP.tried)) gov_frame();
    if (stereo_pair) {
        uint64_t s = atomic_fetch_add(&g.frame_seq, 1) + 1;
        if (SWP.pending) SWP.seq = s, SWP.skip = SWP.pending_skip;
    }
    SWP.pending = false;
    pthread_mutex_unlock(&g.pub_mu);
}
// The governor: SpaceWarp only pays when the game finishes every frame inside two display periods (36 fps at 72 Hz). The game thread's busy time per stereo frame (from its start
// in xr_frame_begin to its releases) is averaged; over 94 % of the two periods for a while = SpaceWarp off (no chain, no motion vector pass: exactly the picture without it, the
// game unpaced below the display rate), under 80 % for two seconds = on again. Busy = the time from one frame's releases to the next one's, less the wait for the start signal. LARECOMP_SSHD_XR_SW_GOV=0: always on.
static struct { double ema; _Atomic bool off; int over, calm; int use; uint64_t switches; } GOV = {.use = -1};
bool xr_sw_allowed(void) { return !atomic_load(&GOV.off); }
static bool xr_sw_allowed_now(void) { return true; }   // (paced also while the governor holds SpaceWarp off: at most one game frame per display frame, as LARECOMP_XR_PACE=1)
static void gov_frame(void) {
    if (GOV.use < 0) { const char *e = getenv("LARECOMP_SSHD_XR_SW_GOV"); GOV.use = !(e && atoi(e) == 0); }
    static uint64_t last_end;
    uint64_t now_ns = mono_ns(), period = last_end ? now_ns - last_end : 0, waited = atomic_load(&gov_wait_ns);
    last_end = now_ns;
    if (!GOV.use || !period) return;
    double busy = (double)(period > waited ? period - waited : 0) / 1e6, hz = (double)(atomic_load(&g.refresh_hz_x10) ? atomic_load(&g.refresh_hz_x10) : atomic_load(&g.display_hz_x10)) / 10.0;
    if (hz < 30) return;
    double two = 2000.0 / hz;
    if (busy > 200.0) return;   // (a load, a hitch: not the pace)
    GOV.ema = GOV.ema > 0 ? GOV.ema + (busy - GOV.ema) * 0.08 : busy;
    if (!atomic_load(&GOV.off)) {
        GOV.over = GOV.ema > 0.94 * two ? GOV.over + 1 : 0;
        if (GOV.over >= 24) { atomic_store(&GOV.off, true); GOV.over = GOV.calm = 0; GOV.switches++; xr_log("[spacewarp] off: the game's frames take %.1f ms on average, more than %.1f ms (two display periods)", GOV.ema, two); }
    } else {
        GOV.calm = GOV.ema < 0.80 * two ? GOV.calm + 1 : 0;
        if (GOV.calm >= 100) { atomic_store(&GOV.off, false); GOV.over = GOV.calm = 0; GOV.switches++; xr_log("[spacewarp] on again: the game's frames take %.1f ms on average (two display periods are %.1f ms)", GOV.ema, two); }
    }
}
// The time between two display frames the game is shown at (ns): twice the display period while SpaceWarp frames go out.
static _Atomic uint64_t g_sw_recent;   // display frames since the last one submitted with the chain (0 = the last one was)
bool xr_sw_running(void) { return atomic_load(&SWP.ready) && atomic_load(&g_sw_recent) < 8; }

// ---- the HUD panel as an OpenXR quad layer (xr_hudpanel.h; LARECOMP_SSHD_XR_HUDQUAD=0 off, LARECOMP_SSHD_XR_HUDLOCK=head|world): one swapchain the size of the HUD image,
// the game copies the frame's HUD image into it (device.c xr_present_hud), the frame thread shows it as a quad in front of the eyes while the frame had a HUD.
static struct {
    bool tried;
    XrSwapchain sc;
    VkImage images[MAX_IMAGES];
    uint32_t n, w, h;
    int held;
    uint32_t idx;
    _Atomic bool ready, show;       // show: the newest released image belongs to a frame that had a HUD (the game clears it when a frame has none)
    _Atomic uint64_t pub;
    uint64_t layers;
    int lock;                       // 0 head, 1 world
    bool placed;
    XrPosef world_pose;
} H;
bool xr_hud_target(uint32_t w, uint32_t h, XrCopyTarget *t) {
    if (!g.stereo) return false;
    if (!H.tried && (w != g.w || h != g.h)) return false;   // (the quad's swapchain is made for an EYE-sized HUD image, never for a flat frame's larger one)
    if (!H.tried) {
        H.tried = true;
        const char *e = getenv("LARECOMP_SSHD_XR_HUDQUAD");
        const char *lk = getenv("LARECOMP_SSHD_XR_HUDLOCK");
        H.lock = lk && !strcmp(lk, "world");
        if (e && !atoi(e) && !xr_hudpanel_text_on()) { xr_log("HUD quad: off (LARECOMP_SSHD_XR_HUDQUAD=0)"); xr_hudpanel_set_consumer(false); return false; }
        XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        ci.format = g.format, ci.sampleCount = 1, ci.width = w, ci.height = h, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
        XrResult r = XRQ(xrCreateSwapchain(g.session, &ci, &H.sc));
        XrSwapchainImageVulkan2KHR si[MAX_IMAGES];
        for (int i = 0; i < MAX_IMAGES; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
        if (XR_SUCCEEDED(r)) r = xrEnumerateSwapchainImages(H.sc, MAX_IMAGES, &H.n, (XrSwapchainImageBaseHeader *)si);
        if (XR_FAILED(r) || !H.n) { xr_log("HUD quad: swapchain failed (%s): the HUD stays in the eye images", res_name(r)); xr_hudpanel_set_consumer(false); xr_hudpanel_set_text(false); return false; }
        for (uint32_t i = 0; i < H.n; i++) H.images[i] = si[i].image;
        H.w = w, H.h = h;
        atomic_store(&H.ready, true);
        xr_log("HUD quad: swapchain %ux%u, %u images, %s-locked", w, h, H.n, H.lock ? "world" : "head");
    }
    if (!atomic_load(&H.ready) || w != H.w || h != H.h) { static int said; if (said++ < 3) xr_log("HUD quad: target refused (ready %d, size %ux%u vs %ux%u)", (int)atomic_load(&H.ready), w, h, H.w, H.h); return false; }
    if (H.held == 0) {
        uint32_t idx = 0;
        XrResult ar = XRQ(xrAcquireSwapchainImage(H.sc, NULL, &idx));
        if (XR_FAILED(ar) || idx >= H.n) { static int said; if (said++ < 3) xr_log("HUD quad: acquire failed (%s, idx %u)", res_name(ar), idx); return false; }
        H.held = 1, H.idx = idx;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100 * 1000 * 1000;
    XrResult r = XR_TIMEOUT_EXPIRED;
    r = swap_wait(H.sc, 20, "HUD quad", false);
    if (r != XR_SUCCESS) { static int said; if (said++ < 3) xr_log("HUD quad: wait failed (%s)", res_name(r)); return false; }
    H.held = 2;
    *t = (XrCopyTarget){H.images[H.idx], w, h, g.srgb};
    return true;
}
void xr_hud_release(void) {   // after the submission that holds the copy
    if (H.held != 2) return;
    H.held = 0;
    if (XR_SUCCEEDED(XRQ(xrReleaseSwapchainImage(H.sc, NULL)))) { atomic_fetch_add(&H.pub, 1); atomic_store(&H.show, true); }
}
void xr_hud_none(void) { atomic_store(&H.show, false); }   // this frame had no HUD (menu, cutscene, flat view)
// ---- the VR menu card: a quad layer with its own swapchain, fed by device.c xr_present_card (the menu's ImGui draw data on a cleared transparent image, premultiplied alpha)
static struct { bool tried; XrSwapchain sc; VkImage images[MAX_IMAGES]; uint32_t n, w, h; int held; uint32_t idx; _Atomic bool ready, show; _Atomic uint64_t pub; } MC;
bool xr_card_target(uint32_t w, uint32_t h, XrCopyTarget *t) {
    if (!g.stereo) return false;
    if (!MC.tried) {
        MC.tried = true;
        XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        ci.format = g.format, ci.sampleCount = 1, ci.width = w, ci.height = h, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
        XrResult r = XRQ(xrCreateSwapchain(g.session, &ci, &MC.sc));
        XrSwapchainImageVulkan2KHR si[MAX_IMAGES];
        for (int i = 0; i < MAX_IMAGES; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
        if (XR_SUCCEEDED(r)) r = xrEnumerateSwapchainImages(MC.sc, MAX_IMAGES, &MC.n, (XrSwapchainImageBaseHeader *)si);
        if (XR_FAILED(r) || !MC.n) { xr_log("menu card: swapchain failed (%s)", res_name(r)); return false; }
        for (uint32_t i = 0; i < MC.n; i++) MC.images[i] = si[i].image;
        MC.w = w, MC.h = h;
        atomic_store(&MC.ready, true);
        xr_log("menu card: swapchain %ux%u, %u images", w, h, MC.n);
    }
    if (!atomic_load(&MC.ready) || w != MC.w || h != MC.h) return false;
    if (MC.held == 0) {
        uint32_t idx = 0;
        XrResult ar = XRQ(xrAcquireSwapchainImage(MC.sc, NULL, &idx));
        if (XR_FAILED(ar) || idx >= MC.n) return false;
        MC.held = 1, MC.idx = idx;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100 * 1000 * 1000;
    XrResult r = XR_TIMEOUT_EXPIRED;
    r = swap_wait(MC.sc, 20, "menu card", false);
    if (r != XR_SUCCESS) return false;
    MC.held = 2;
    *t = (XrCopyTarget){MC.images[MC.idx], w, h, g.srgb};
    return true;
}
void xr_card_release(void) {
    if (MC.held != 2) return;
    MC.held = 0;
    if (XR_SUCCEEDED(XRQ(xrReleaseSwapchainImage(MC.sc, NULL)))) { atomic_fetch_add(&MC.pub, 1); atomic_store(&MC.show, true); }
}
void xr_card_none(void) { atomic_store(&MC.show, false); }
static bool card_layer(XrCompositionLayerQuad *q) {
    XrPosef pose;
    float w, h;
    if (!atomic_load(&MC.ready) || !atomic_load(&MC.show) || !atomic_load(&MC.pub) || !xr_qin_menu_card(&pose, &w, &h)) return false;
    *q = (XrCompositionLayerQuad){XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // (ImGui blended onto a transparent image: the colour is premultiplied)
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = MC.sc;
    q->subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)MC.w, (int32_t)MC.h}};
    q->space = g.base, q->pose = pose, q->size = (XrExtent2Df){w, h};
    return true;
}

static bool hud_layer(XrCompositionLayerQuad *q, XrTime display) {
    if (!atomic_load(&H.ready) || !atomic_load(&H.show) || !atomic_load(&H.pub)) return false;
    float dist = 2, w = 2.5f, h = 1.4f;
    xr_hud_panel_layout(&dist, &w, &h);
    {   // The panel is the whole game frame (the HUD's hearts sit at its edges). Its size comes from the comfortable view (xr_comfort.h, via xr_hud_panel_layout:
        // +-25 degrees wide in third person, smaller in first person). LARECOMP_SSHD_XR_HUD_DEG (panel width in degrees) overrides it; with LARECOMP_SSHD_COMFORT=0 the
        // old 70 degrees (widened game FOV) or the layout's own size apply.
        static float deg = -1;
        if (deg < 0) {
            const char *e = getenv("LARECOMP_SSHD_XR_HUD_DEG");
            float fh, fv;
            deg = e && atof(e) > 5 ? (float)atof(e) : xr_comfort_enabled() ? 0.0f : xr_fov_wanted(&fh, &fv) ? 70.0f : 0.0f;
            xr_log("HUD quad: panel %s", deg > 0 ? "angle set" : xr_comfort_enabled() ? "size from the comfortable view" : "size from the game's own field");
        }
        if (deg > 0 && !xr_hudpanel_frame_text()) { w = 2.0f * dist * tanf(deg * 0.5f * 0.0174533f); h = w * 9.0f / 16.0f; }
    }
    *q = (XrCompositionLayerQuad){XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // the HUD's colour is premultiplied by its alpha (no UNPREMULTIPLIED bit)
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = H.sc;
    q->subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)H.w, (int32_t)H.h}};
    q->size = (XrExtent2Df){w, h};
    if (H.lock == 1) {   // world-locked: where the head's heading pointed when the HUD first showed (and after a recenter)
        if (!H.placed || atomic_load(&g.replace)) {
            XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(g.view, g.base, display, &hl)) && (hl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                vr_quat hq = {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w};
                float yaw = vr_quat_heading(hq);
                H.world_pose.orientation = (XrQuaternionf){0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)};
                H.world_pose.position = (XrVector3f){hl.pose.position.x - sinf(yaw) * dist, hl.pose.position.y - xr_hudpanel_drop() * h, hl.pose.position.z - cosf(yaw) * dist};
                H.placed = true;
            } else if (!H.placed) return false;
        }
        q->space = g.base, q->pose = H.world_pose;
    } else {
        q->space = g.view;
        q->pose = (XrPosef){{0, 0, 0, 1}, {0, xr_hudpanel_frame_text() ? xr_hudpanel_text_raise() : -xr_hudpanel_drop() * h, -dist}};   // (hung a little below the view centre: xr_hudpanel_drop of the panel's height)
    }
    H.layers++;
    return true;
}

static bool stereo_layer(const XrFrameState *fs, XrCompositionLayerProjection *proj, XrCompositionLayerProjectionView pv[2]) {
    XrEyeMeta m[2];
    pthread_mutex_lock(&g.pose_mu);
    m[0] = g.pub[0], m[1] = g.pub[1];
    pthread_mutex_unlock(&g.pose_mu);
    if (!m[0].valid || !m[1].valid || !atomic_load(&g.eye_published[0]) || !atomic_load(&g.eye_published[1])) { g.stereo_missing++; return false; }
    {   // Pose age at display: from the game's head latch to the display time of the FIRST display frame that shows the image drawn with it, and how far
        // that display time is from the time the head was predicted for (what timewarp has to make up). One line every 10 s.
        static uint64_t last_latch, n, shown, t_log;
        static double sum, mx, miss_sum, miss_max;
        shown++;
        if (m[0].latch_ns && m[0].latch_ns != last_latch && fs) {
            last_latch = m[0].latch_ns;
            double age = (double)((int64_t)fs->predictedDisplayTime - (int64_t)m[0].latch_ns) / 1e6, miss = (double)((int64_t)fs->predictedDisplayTime - m[0].for_time) / 1e6;
            if (age > -5 && age < 500) { n++, sum += age, mx = age > mx ? age : mx, miss_sum += miss, miss_max = fabs(miss) > fabs(miss_max) ? miss : miss_max; }
        }
        uint64_t now = mono_ns();
        if (!t_log) t_log = now;
        if (now - t_log > 10000000000ull && n) {
            xr_log("pose age at display: mean %.1f ms, max %.1f ms over %llu game frames (%.2f display frames each); display time - predicted-for time: mean %+.1f ms, worst %+.1f ms",
                   sum / (double)n, mx, (unsigned long long)n, (double)shown / (double)n, miss_sum / (double)n, miss_max);
            t_log = now, n = shown = 0, sum = mx = miss_sum = miss_max = 0;
        }
    }
    for (int i = 0; i < 2; i++) {
        pv[i] = (XrCompositionLayerProjectionView){XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[i].pose.orientation = (XrQuaternionf){m[i].pose.q[0], m[i].pose.q[1], m[i].pose.q[2], m[i].pose.q[3]};
        pv[i].pose.position = (XrVector3f){m[i].pose.p[0], m[i].pose.p[1], m[i].pose.p[2]};
        pv[i].fov = (XrFovf){-atanf(m[i].fov[0]), atanf(m[i].fov[1]), atanf(m[i].fov[2]), -atanf(m[i].fov[3])};
        pv[i].subImage.swapchain = g.ch[1 + i].sc;
        pv[i].subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.w, (int32_t)g.h}};
        pv[i].subImage.imageArrayIndex = 0;
    }
    static XrCompositionLayerDepthInfoKHR di[2];
    if (g.ext_depth && atomic_load(&D.ready) && atomic_load(&D.pub[0]) && atomic_load(&D.pub[1])) {   // each eye's depth, as the game's reverse-Z projection wrote it
        pthread_mutex_lock(&g.pose_mu);
        float nz = D.nearz, fz = D.farz;
        pthread_mutex_unlock(&g.pose_mu);
        for (int i = 0; i < 2; i++) {
            di[i] = (XrCompositionLayerDepthInfoKHR){XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
            di[i].subImage.swapchain = D.sc[i];
            di[i].subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.w, (int32_t)g.h}};
            di[i].subImage.imageArrayIndex = 0;
            di[i].minDepth = 0.0f, di[i].maxDepth = 1.0f;   // the stored values: 1 at the near end, 0 at infinity (depth = 1 / distance in game units)
            di[i].nearZ = nz, di[i].farZ = fz;               // so nearZ (the plane at minDepth) is the far one: reverse Z
            pv[i].next = &di[i];
        }
        static bool logged;
        if (!logged) { logged = true; xr_log("depth layer on: minDepth 0 maxDepth 1 nearZ %.2f farZ %.4f (reverse Z)", (double)nz, (double)fz); }
    }
    *proj = (XrCompositionLayerProjection){XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    proj->layerFlags = 0;
    proj->space = g.base;
    proj->viewCount = 2;
    proj->views = pv;
    return true;
}

// SpaceWarp: the motion vectors and depth of the game frame the layer shows, chained to its views, when that frame is new (never twice: a frame shown again is a plain layer,
// which the compositor only reprojects). Called under g.pub_mu. Returns the frame's number, 0 = no chain.
static uint64_t sw_chain_views(XrCompositionLayerProjectionView pv[2]) {
    static XrCompositionLayerSpaceWarpInfoFB swi[2];
    if (!atomic_load(&SWP.ready)) return 0;
    uint64_t now = atomic_load(&g.frame_seq);
    if (!SWP.seq || SWP.seq != now || SWP.seq == SWP.submitted) return 0;
    for (int i = 0; i < 2; i++) {
        swi[i] = (XrCompositionLayerSpaceWarpInfoFB){XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB};
        swi[i].layerFlags = SWP.skip ? XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB : 0;
        swi[i].motionVectorSubImage.swapchain = SWP.mv;
        swi[i].motionVectorSubImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.sw_w, (int32_t)g.sw_h}};
        swi[i].motionVectorSubImage.imageArrayIndex = (uint32_t)i;
        swi[i].appSpaceDeltaPose = (XrPosef){{0, 0, 0, 1}, {0, 0, 0}};   // (the layer's space never moves: the game camera's own travel is in the vectors)
        swi[i].depthSubImage.swapchain = SWP.dp;
        swi[i].depthSubImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.sw_w, (int32_t)g.sw_h}};
        swi[i].depthSubImage.imageArrayIndex = (uint32_t)i;
        swi[i].minDepth = 0.0f, swi[i].maxDepth = 1.0f;
        swi[i].nearZ = SWP.nearz, swi[i].farZ = SWP.farz;   // (reverse Z: depth 0 is far)
        swi[i].next = pv[i].next;
        pv[i].next = &swi[i];
    }
    if (SWP.skip) SWP.n_skip++;
    return SWP.seq;
}

// LARECOMP_SSHD_XR_WARP=1 (runtime/nvn/vulkan/xrwarp.c): the eye images redrawn from the current head pose with their depth; the layer then carries the CURRENT poses.
static bool warp_layer(XrCompositionLayerProjectionView pv[2]) {
    if (!xrwarp_ready()) return false;
    for (int i = 0; i < 2; i++)
        if (!g.ch[3 + i].sc && !make_chan(&g.ch[3 + i], i ? "warp right eye" : "warp left eye", g.w, g.h)) return false;
    XrHeadSample s;
    pthread_mutex_lock(&g.pose_mu);
    s = g.sample;
    pthread_mutex_unlock(&g.pose_mu);
    if (!s.valid) return false;
    XrEyeMeta cur[2];
    XrCopyTarget tgt[2];
    for (int i = 0; i < 2; i++) {
        float ro[3];
        qrot_f(s.head.q, s.eye_pos[i], ro);
        cur[i].valid = true;
        for (int k = 0; k < 3; k++) cur[i].pose.p[k] = s.head.p[k] + ro[k];
        for (int k = 0; k < 4; k++) cur[i].pose.q[k] = s.head.q[k];   // (as the game's own submission: the head's orientation)
        for (int k = 0; k < 4; k++) cur[i].fov[k] = s.fov[i][k];
    }
    {   // LARECOMP_SSHD_XR_WARP_TEST_YAW=<degrees>: the current head is turned this much about the vertical axis (a test without a head: the warp's output must be the picture shifted by it)
        static float tyaw = -999;
        if (tyaw == -999) { const char *q = getenv("LARECOMP_SSHD_XR_WARP_TEST_YAW"); tyaw = q ? (float)atof(q) : 0.0f; }
        if (tyaw != 0.0f) {
            float a = tyaw * 0.0174533f * 0.5f, r[4] = {0, sinf(a), 0, cosf(a)};
            for (int i = 0; i < 2; i++) {
                const float *h = cur[i].pose.q;   // q' = r * q (a turn about the LOCAL up axis)
                float o[4] = {r[3] * h[0] + r[0] * h[3] + r[1] * h[2] - r[2] * h[1], r[3] * h[1] - r[0] * h[2] + r[1] * h[3] + r[2] * h[0],
                              r[3] * h[2] + r[0] * h[1] - r[1] * h[0] + r[2] * h[3], r[3] * h[3] - r[0] * h[0] - r[1] * h[1] - r[2] * h[2]};
                memcpy(cur[i].pose.q, o, sizeof o);
            }
        }
    }
    {   // LARECOMP_SSHD_XR_WARP_TEST_X=<metres>: the current head moved this far along LOCAL +x (right): near things must shift left in the picture more than far ones
        static float tx = -999;
        if (tx == -999) { const char *q = getenv("LARECOMP_SSHD_XR_WARP_TEST_X"); tx = q ? (float)atof(q) : 0.0f; }
        if (tx != 0.0f) for (int i = 0; i < 2; i++) cur[i].pose.p[0] += tx;
    }
    bool got[2] = {false, false};
    for (int i = 0; i < 2; i++) {
        struct Chan *c = &g.ch[3 + i];
        if (chan_acquire(c)) { got[i] = true; tgt[i] = (XrCopyTarget){c->images[c->held_idx], g.w, g.h, g.srgb}; }
    }
    bool ok = got[0] && got[1] && xrwarp_frame(cur, tgt);
    for (int i = 0; i < 2; i++) {
        struct Chan *c = &g.ch[3 + i];
        if (!got[i] || c->held != 2) continue;
        c->held = 0;
        XRQ(xrReleaseSwapchainImage(c->sc, NULL));
    }
    if (!ok) return false;
    { static int srcm = -1; if (srcm < 0) { const char *q = getenv("LARECOMP_SSHD_XR_WARP_SRC"); srcm = q && atoi(q); } if (srcm) return false; }   // (test: the layer stays the plain eye images)
    for (int i = 0; i < 2; i++) {
        pv[i].pose.orientation = (XrQuaternionf){cur[i].pose.q[0], cur[i].pose.q[1], cur[i].pose.q[2], cur[i].pose.q[3]};
        pv[i].pose.position = (XrVector3f){cur[i].pose.p[0], cur[i].pose.p[1], cur[i].pose.p[2]};
        pv[i].fov = (XrFovf){-atanf(cur[i].fov[0]), atanf(cur[i].fov[1]), atanf(cur[i].fov[2]), -atanf(cur[i].fov[3])};
        pv[i].subImage.swapchain = g.ch[3 + i].sc;
        pv[i].subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.w, (int32_t)g.h}};
        pv[i].next = NULL;
    }
    static bool said;
    if (!said) said = true, xr_log("depth warp on: the layer carries the display-time head pose (LARECOMP_SSHD_XR_WARP=1)");
    return true;
}

// The frame thread's own time per loop: xrWaitFrame, xrBeginFrame (queue lock), head + controllers (+ the SpaceWarp wait), the wait for the publish lock,
// xrEndFrame. One line every 10 s while the loop runs under 60 a second without SpaceWarp asking for it (a stalled display loop is otherwise invisible).
static void ft_report(uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4, uint64_t t5) {
    static uint64_t n, sum[5], mx[5], since;
    uint64_t d[5] = {t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4};
    for (int i = 0; i < 5; i++) { sum[i] += d[i]; if (d[i] > mx[i]) mx[i] = d[i]; }
    n++;
    if (!since) since = t5;
    if (t5 - since < 10000000000ull) return;
    double hz = (double)n * 1e9 / (double)(t5 - since);
    if (hz < 60.0 && !atomic_load(&g.sw_sync))
        xr_log("frame thread slow: %.1f loops/s; mean / max ms: xrWaitFrame %.1f / %.1f, xrBeginFrame %.1f / %.1f, head + controllers %.1f / %.1f, publish lock %.1f / %.1f, xrEndFrame %.1f / %.1f", hz,
               sum[0] / 1e6 / n, mx[0] / 1e6, sum[1] / 1e6 / n, mx[1] / 1e6, sum[2] / 1e6 / n, mx[2] / 1e6, sum[3] / 1e6 / n, mx[3] / 1e6, sum[4] / 1e6 / n, mx[4] / 1e6);
    n = 0, since = t5;
    memset(sum, 0, sizeof sum), memset(mx, 0, sizeof mx);
}
// A swapchain image the compositor did not hand over within one 100 ms try: which one, how long (20 lines at most, then every 200th).
static void swapwait_note(const char *what, int tries, bool ok) {
    static _Atomic uint64_t n;
    if (tries <= 1) return;
    uint64_t k = atomic_fetch_add(&n, 1);
    if (k < 20 || k % 200 == 0) xr_log("swapchain image wait: %s took %d x 100 ms%s (#%llu)", what, tries, ok ? "" : " and FAILED", (unsigned long long)k + 1);
}
// Once per display frame, right after xrEndFrame: wait_ns xrWaitFrame took; the frame log and the boost governor, both once a second.
static void frame_stats(uint64_t wait_ns, XrTime display) {
    if (!FL.log && !FL.boost && !FL.pace) return;
    static uint64_t since, last_end, n, waitmax, gapmax, pl, pnone, pone, pmore, done, undone;
    static double leftsum, leftmin = 1e9;
    uint64_t now = mono_ns(), pairs = atomic_load(&g.eye_published[1]), d = pairs - pl;
    pl = pairs;
    if (!since) { since = last_end = now; return; }
    n++;
    if (wait_ns > waitmax) waitmax = wait_ns;
    if (now - last_end > gapmax) gapmax = now - last_end;
    last_end = now;
    if (!d) pnone++; else if (d == 1) pone++; else pmore++;
    if (vk_completed_seq() >= atomic_load(&FL.pub_seq)) done++; else undone++;
    if (FL.to_time) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        XrTime t;
        if (XR_SUCCEEDED(FL.to_time(g.inst, &ts, &t))) {
            double left = (double)(display - t) / 1e6;
            leftsum += left;
            if (left < leftmin) leftmin = left;
        }
    }
    if (now - since < 1000000000ull) return;
    float load = -1.0f;
    if (FL.query_metrics) {
        XrPerformanceMetricsCounterMETA c = {XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
        if (XR_SUCCEEDED(FL.query_metrics(g.session, FL.gpu_path, &c))) {
            if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) load = c.floatValue;
            else if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) load = (float)c.uintValue;
        }
    }
    if (FL.boost && (xr_gpugov_step(&FL.gov, FL.heat ? 0.0f : load, (float)((now - since) / 1e9)) || (FL.heat && FL.gov.boost))) {
        if (FL.heat) FL.gov.boost = false;
        XrResult r = g.PerfLevel(g.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, FL.gov.boost ? XR_PERF_SETTINGS_LEVEL_BOOST_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
        xr_log("GPU level: %s (load %.0f %%%s): %s", FL.gov.boost ? "boost" : "sustained high", (double)load, FL.heat ? ", thermal warning" : "", res_name(r));
    }
    if (FL.pace) {
        extern _Atomic uint32_t g_present_extra_ns;   // (hle/framepace.c)
        double secs = (double)(now - since) / 1e9;
        static float told;
        // (SpaceWarp paces the game itself; the display's rate is what the runtime says a frame lasts)
        if (atomic_load(&g.sw_sync)) FL.hold = (XrGpuPace){0};
        else xr_gpupace_step(&FL.hold, load, (float)((double)n / secs), (float)atomic_load(&g.display_hz_x10) / 10.0f, pone + pmore > 0, (float)secs);
        atomic_store(&g_present_extra_ns, (uint32_t)(FL.hold.extra_ms * 1e6f));
        if ((told == 0.0f) != (FL.hold.extra_ms == 0.0f) || fabsf(told - FL.hold.extra_ms) >= 1.0f) {
            told = FL.hold.extra_ms;
            xr_log("GPU load %.0f %%, display %.0f frames/s: the game's frames are held to %.1f a second at most", (double)load, (double)n / secs, 1000.0 / (1000.0 / 60.0 + (double)told));
        }
    }
    if (FL.log)
        xr_log("[xrf] loops %llu, wait max %.1f ms, end gap max %.1f ms, eye pairs per loop none %llu one %llu more %llu, GPU done at end %llu not %llu, time left mean %.1f min %.1f ms, GPU load %.0f %%%s, held %.2f ms",
               (unsigned long long)n, waitmax / 1e6, gapmax / 1e6, (unsigned long long)pnone, (unsigned long long)pone, (unsigned long long)pmore, (unsigned long long)done,
               (unsigned long long)undone, FL.to_time ? leftsum / (double)n : 0.0, FL.to_time ? leftmin : 0.0, (double)load, FL.gov.boost ? ", boost" : "", (double)FL.hold.extra_ms);
    since = now, n = waitmax = gapmax = pnone = pone = pmore = done = undone = 0, leftsum = 0, leftmin = 1e9;
}
static bool frame_once(void) {
    XrFrameState fs = {XR_TYPE_FRAME_STATE};
    // (diagnostics: where this thread's time goes, logged when the loop falls under 60 a second; see ft_report)
    uint64_t ft0 = mono_ns();
    if (XR_FAILED(xrWaitFrame(g.session, NULL, &fs))) return false;
    uint64_t ft1 = mono_ns();
    atomic_store(&g.should_render, fs.shouldRender != XR_FALSE);
    if (fs.predictedDisplayPeriod > 0) atomic_store(&g.display_hz_x10, (uint32_t)(1e10 / (double)fs.predictedDisplayPeriod + 0.5));
    static bool first = true;
    if (first) first = false, xr_log("first frame: period %.2f ms (%.1f Hz), shouldRender %d", (double)fs.predictedDisplayPeriod / 1e6,
                                    1e9 / (double)fs.predictedDisplayPeriod, (int)fs.shouldRender);
    if (XR_FAILED(XRQ(xrBeginFrame(g.session, NULL)))) return false;
    uint64_t ft2 = mono_ns();
    XrCompositionLayerQuad quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjection proj;
    XrCompositionLayerProjectionView pv[2];
    if (g.stereo && fs.shouldRender) {
        // LARECOMP_XR_LEAD=<display periods>: the head is predicted this much further ahead than this display frame, because the game's image is shown about 2-3 periods after
        // the sample (render + the wait for the next submit): without it every image is that old, and the translation of a strafe (which timewarp cannot correct) shows as a
        // doubled / smeared object. 0 (default) = the old behaviour.
        static float lead = -1;
        if (lead < 0) {
            const char *e = getenv("LARECOMP_XR_LEAD");
            lead = e && atof(e) >= 0 && atof(e) < 8 ? (float)atof(e) : -2.0f;   // (-2: not set: 2 periods while SpaceWarp is on and frames go out as they come, else 0)
            if (lead > 0) xr_log("head prediction %.1f display periods ahead (LARECOMP_XR_LEAD)", (double)lead);
            if (lead == -1.0f) lead = 0;
        }
        float lead_now = lead > -1.5f ? lead : xr_sw_active() ? 2.0f : 0.0f;
        bool sync0 = atomic_load(&SWP.ready) && SWP.sync_ok && !atomic_load(&g.flat_now);   // (SpaceWarp, waiting for the game below: this frame's own display time is the right one)
        // LARECOMP_XR_SW_LEAD=<display periods> (default 0, as before): the prediction lead while the frame thread waits for the game's frame (SpaceWarp).
        // Measured ("pose age at display" log): the frame that carries this head sample is shown one game frame later, 2 display periods after the time
        // it was predicted for. Measured on the Quest 3: 2 gives -27.8 ms, 1 gives +27.8 ms again with an older pose: no value zeroes it. Not tried with a worn headset.
        static float sw_lead = -1;
        if (sw_lead < 0) { const char *e = getenv("LARECOMP_XR_SW_LEAD"); sw_lead = e && atof(e) >= 0 && atof(e) < 8 ? (float)atof(e) : 0.0f; }
        locate_head(fs.predictedDisplayTime + (XrTime)((double)fs.predictedDisplayPeriod * (double)(xrwarp_wanted() ? 0.0f : sync0 ? sw_lead : lead_now)));   // (with the depth warp the image is made for the display time itself)
    }
    if (g.stereo && !g.client_fn) {   // the Touch controllers (xr_quest_input.c): sync every frame, also when nothing is shown (so a released button is seen)
        XrClientCtx qc = {.inst = g.inst, .session = g.session, .base = g.base, .view = g.view, .display = fs.predictedDisplayTime,
                          .period = fs.predictedDisplayPeriod, .should_render = fs.shouldRender != XR_FALSE, .recenter = atomic_load(&g.client_recenter)};
        xr_qin_frame(&qc, g.state == XR_SESSION_STATE_FOCUSED);
    }
    XrCompositionLayerQuad hudq, cardq;
    const XrCompositionLayerBaseHeader *layers[4];
    uint32_t nl = 0;
    uint64_t sw_seq = 0;
    // SpaceWarp: this frame is the game's next frame. The game thread starts it now (xr_frame_begin) with the head pose just located; the frame thread waits for its release
    // and only then ends the frame, like an app that renders between xrBeginFrame and xrEndFrame: the runtime paces xrWaitFrame to every second display frame and the
    // frame it gets is always new. A game that does not deliver (a loading stall, a slow frame) ends the waiting: frames go out as they come until one is in time again.
    bool sync = g.stereo && !g.client_fn && fs.shouldRender && atomic_load(&SWP.ready) && SWP.sync_ok && !atomic_load(&g.flat_now);
    atomic_store(&g.sw_sync, sync);
    if (sync) {
        uint32_t rhz = atomic_load(&g.refresh_hz_x10);
        uint64_t t0 = mono_ns(), limit = rhz ? 30000000000ull / rhz : (uint64_t)fs.predictedDisplayPeriod * 3;   // (three display periods: 41.7 ms at 72 Hz)
        atomic_fetch_add(&g.go_frames, 1);
        while (atomic_load(&g.frame_seq) == SWP.submitted && mono_ns() - t0 < limit && !atomic_load(&g.exiting) && !atomic_load(&g.flat_now)) {
            struct timespec ts = {0, 200 * 1000};
            nanosleep(&ts, NULL);
        }
        if (atomic_load(&g.frame_seq) == SWP.submitted) SWP.sync_ok = false, SWP.n_late++;
    }
    uint64_t ft3 = mono_ns();
    pthread_mutex_lock(&g.pub_mu);   // (the game's releases of one frame are a unit: held until xrEndFrame has taken the images)
    if (g.client_fn) {   // the stream client: its layers (the decoded projection layer, or the waiting panel); the screen below does not apply
        XrClientCtx cc = {.inst = g.inst, .session = g.session, .base = g.base, .view = g.view, .display = fs.predictedDisplayTime,
                          .period = fs.predictedDisplayPeriod, .should_render = fs.shouldRender != XR_FALSE, .recenter = atomic_load(&g.client_recenter)};
        nl = fs.shouldRender ? g.client_fn(&cc, layers, 4) : 0;
    } else if (fs.shouldRender && g.stereo && !atomic_load(&g.flat_now) && stereo_layer(&fs, &proj, pv)) {
        // the fade from black after a camera cut of a cutscene / conversation (xr_view.h): the eye layer is dimmed, the HUD panel is not
        static XrCompositionLayerColorScaleBiasKHR csb;
        float cf = g.ext_csb ? xr_view_cut_fade() : 0.0f;
        if (cf > 0.001f) {
            csb = (XrCompositionLayerColorScaleBiasKHR){XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
            csb.colorScale = (XrColor4f){1.0f - cf, 1.0f - cf, 1.0f - cf, 1.0f};
            proj.next = &csb;
        }
        if (xrwarp_wanted()) warp_layer(pv);
        else sw_seq = sw_chain_views(pv);
        {   // the compositor's own filters for the eye layer (XR_FB_composition_layer_settings): LARECOMP_SSHD_XR_LAYER_FILTER = sum of 1 supersampling, 2 quality supersampling,
            // 4 sharpening, 8 quality sharpening; 0 / unset = none (the runtime's plain bilinear resample)
            static XrCompositionLayerSettingsFB cls;
            static int fenv = -2, said = -1;
            if (fenv == -2) { const char *e = getenv("LARECOMP_SSHD_XR_LAYER_FILTER"); fenv = e ? atoi(e) & 15 : -1; }
            int flt = g.ext_cls ? (fenv >= 0 ? fenv : g_settings.xr_layer_filter & 15) : 0;   // (the setting can change while playing: VR menu, Sharpen)
            if (flt != said) said = flt, xr_log("layer filter: flags 0x%x on the eye layer (1 supersampling, 2 quality supersampling, 4 sharpening, 8 quality sharpening)%s", flt, g.ext_cls ? "" : "; XR_FB_composition_layer_settings is not offered");
            if (flt) {
                cls = (XrCompositionLayerSettingsFB){XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                cls.layerFlags = (XrCompositionLayerSettingsFlagsFB)flt;
                cls.next = proj.next;
                proj.next = &cls;
            }
        }
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj;
        g.stereo_layers++;
        if (hud_layer(&hudq, fs.predictedDisplayTime)) layers[nl++] = (const XrCompositionLayerBaseHeader *)&hudq;   // (the HUD panel over the eye images)
        if (card_layer(&cardq)) layers[nl++] = (const XrCompositionLayerBaseHeader *)&cardq;   // (the VR menu, in the left hand)
    } else if (fs.shouldRender && atomic_load(&g.published) && (!g.stereo || atomic_load(&g.flat_now))) {   // (before the first released image there is nothing to show)
        // behind a flat menu / map: the frozen last world frame (the eye swapchains still hold it), dimmed (xr_view.h); the flat screen is the quad layer over it
        static XrCompositionLayerColorScaleBiasKHR csb_back;
        float bd = g.stereo && g.ext_csb ? xr_view_backdrop() : 0.0f;
        if (bd > 0.001f && stereo_layer(&fs, &proj, pv)) {
            csb_back = (XrCompositionLayerColorScaleBiasKHR){XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
            csb_back.colorScale = (XrColor4f){1.0f - bd, 1.0f - bd, 1.0f - bd, 1.0f};
            proj.next = &csb_back;
            layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj;
            static bool said;
            if (!said) said = true, xr_log("backdrop: the frozen world is kept behind the flat menu (dim %.2f)", (double)bd);
        }
        g.quad_layers++;
        quad.layerFlags = 0;   // opaque: the game's alpha is not meant for blending
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g.ch[0].sc;   // its most recently released image
        quad.subImage.imageRect = (XrRect2Di){{0, 0}, {(int32_t)g.sw, (int32_t)g.sh}};
        quad.subImage.imageArrayIndex = 0;
        if (g.head_locked) {
            quad.space = g.view;
            quad.pose = (XrPosef){{0, 0, 0, 1}, {0, 0, -SCREEN_DIST_M}};
        } else {
            static uint64_t shown_ns;   // (not shown for half a second: this is an opening)
            const uint64_t now_q = mono_ns();
            const int opening = now_q - shown_ns > 500000000ull;
            shown_ns = now_q;
            XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
            const float sq[4] = {g.quad.orientation.x, g.quad.orientation.y, g.quad.orientation.z, g.quad.orientation.w};
            bool again = false;
            if (g.placed && XR_SUCCEEDED(xrLocateSpace(g.view, g.base, fs.predictedDisplayTime, &hl)) && (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                const float hq[4] = {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w};
                again = xr_place_again(sq, hq, opening);
            }
            if (!g.placed || again || atomic_load(&g.replace)) place_screen(fs.predictedDisplayTime);
            quad.space = g.base;
            quad.pose = g.quad;
        }
        { float sw = screen_width_m((float)g.sw / (float)g.sh); quad.size = (XrExtent2Df){sw, sw * (float)g.sh / (float)g.sw}; }
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&quad;
    }
    XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = nl;
    ei.layers = layers;
    uint64_t ft4 = mono_ns();
    XrResult r = XRQ(xrEndFrame(g.session, &ei));
    ft_report(ft0, ft1, ft2, ft3, ft4, mono_ns());
    frame_stats(ft1 - ft0, fs.predictedDisplayTime);
    if (XR_SUCCEEDED(r) && sw_seq) { SWP.submitted = sw_seq, SWP.n_sw++, atomic_store(&g_sw_recent, 0); if (!sync) SWP.sync_ok = true; }
    else if (atomic_load(&SWP.ready)) SWP.n_plain++, atomic_fetch_add(&g_sw_recent, 1);
    pthread_mutex_unlock(&g.pub_mu);
    if (sync && !sw_seq) SWP.sync_ok = false;   // (the frame that came carried no motion vectors: the governor turned SpaceWarp off, or the pass failed)
    if (!sync) atomic_fetch_add(&g.go_frames, 1);
    if (XR_FAILED(r)) xr_log("xrEndFrame failed (%s)", res_name(r));
    else atomic_fetch_add(&g.disp_frames, 1);
    return true;
}

static void *frame_thread(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "xr-frame");
    uint64_t t0 = mono_ns(), n_display = 0, last_pub = 0;
    while (!atomic_load(&g.stop) && !atomic_load(&g.exiting)) {
        poll_events();   // (this thread is the only caller of xrPollEvent; it also begins and ends the session)
        {   // TEST: LARECOMP_SSHD_XR_TEST_HOLD=<after s>,<for s>: the hold of a stopped session without a headset being taken off (only a wearer can do that)
            static int at = -1, len, step;
            static uint64_t t0;
            if (at < 0) { const char *e = getenv("LARECOMP_SSHD_XR_TEST_HOLD"); if (!e || sscanf(e, "%d,%d", &at, &len) != 2) at = 0; t0 = SDL_GetTicks(); }
            uint64_t ms = SDL_GetTicks() - t0;
            if (at > 0 && step == 0 && ms >= (uint64_t)at * 1000) step = 1, xr_log("test hold: on for %d s", len), GAME_HOLD(true);
            if (at > 0 && step == 1 && ms >= (uint64_t)(at + len) * 1000) step = 2, xr_log("test hold: off"), GAME_HOLD(false);
        }
        if (atomic_load(&g.exiting)) break;
        if (!atomic_load(&g.running)) {   // READY not seen yet, or stopped: wait for the next state change
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
            t0 = mono_ns(), n_display = 0, last_pub = atomic_load(&g.game_published);
            continue;
        }
        if (frame_once()) n_display++;
        else {
            struct timespec ts = {0, 5 * 1000 * 1000};   // a failed wait or begin: do not spin
            nanosleep(&ts, NULL);
        }
        uint64_t now = mono_ns();
        if (now - t0 >= 10000000000ull) {
            double secs = (double)(now - t0) / 1e9;
            uint64_t gp = atomic_load(&g.game_published);
            xr_log("display %.1f Hz, game %.1f fps shown, shouldRender %d, state %s", (double)n_display / secs, (double)(gp - last_pub) / secs,
                   atomic_load(&g.should_render) ? 1 : 0, state_name(g.state));
            if (g.stereo) {
                uint64_t el = atomic_load(&g.eye_published[0]), er = atomic_load(&g.eye_published[1]);
                static uint64_t pl, pr, sl, ql;
                xr_log("stereo: eye images L %.1f R %.1f /s, layers: %.1f stereo %.1f screen /s, %llu frames without both eyes, view %s", (double)(el - pl) / secs,
                       (double)(er - pr) / secs, (double)(g.stereo_layers - sl) / secs, (double)(g.quad_layers - ql) / secs,
                       (unsigned long long)g.stereo_missing, atomic_load(&g.flat_now) ? "flat" : "stereo");
                pl = el, pr = er, sl = g.stereo_layers, ql = g.quad_layers;
                XrQinState qs;
                if (xr_qin_state(&qs)) xr_log("[qin] syncs %llu, with an active controller %llu, pad writes %llu, controllers %s (hands tracked L %d R %d), last pad 0x%04llx", (unsigned long long)qs.syncs,
                                              (unsigned long long)qs.active_syncs, (unsigned long long)qs.applied, qs.active ? "ACTIVE" : "inactive", qs.hand_tracked[0], qs.hand_tracked[1], (unsigned long long)qs.buttons);
                if (atomic_load(&SWP.ready)) {
                    static uint64_t a, b, c, d;
                    xr_log("[spacewarp] submitted frames /s: %.1f with motion vectors (%.1f of them marked skip), %.1f plain (a game frame shown again); wait-frame rate %.1f Hz; %llu game frames came late in this window", (double)(SWP.n_sw - a) / secs,
                           (double)(SWP.n_skip - c) / secs, (double)(SWP.n_plain - b) / secs, (double)n_display / secs, (unsigned long long)(SWP.n_late - d));
                    a = SWP.n_sw, b = SWP.n_plain, c = SWP.n_skip, d = SWP.n_late;
                    xr_log("[spacewarp] governor: %s, the game's frame takes %.1f ms on average, %llu switches so far", atomic_load(&GOV.off) ? "OFF (too slow for half rate)" : "on", GOV.ema, (unsigned long long)GOV.switches);
                }
                static uint64_t hp, hl;
                xr_log("[hudquad] %s: HUD images %llu, quad layers %llu in the last window", atomic_load(&H.ready) ? "live" : "not created (no HUD panel frame yet)", (unsigned long long)(atomic_load(&H.pub) - hp), (unsigned long long)(H.layers - hl));
                hp = atomic_load(&H.pub), hl = H.layers;
            }
            t0 = now, n_display = 0, last_pub = gp;
        }
    }
    xr_log("frame thread ends");
    return NULL;
}
void xr_client_request_exit(const char *why) { quit_app(why); }
#else
typedef int xr_translation_unit_is_empty_without_SKY_XR;
#endif  // SKY_XR
