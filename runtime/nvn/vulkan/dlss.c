// sshd-quest: NVIDIA DLSS backend (see dlss.h and sshd/docs/dlss.md). Maps temporal.h's inputs to the dlss_shim.dll C API (tools/dlss_shim/dlss_shim.h).
// Off by default; with it off nothing here runs and every wrapper is a plain forward to the native Vulkan call.
#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR   // (vkCreateWin32SurfaceKHR through Streamline's proxy)
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include "../../rt.h"
#include "../../settings.h"
#include "dlss.h"
#include "../../../tools/dlss_shim/dlss_shim.h"

static struct {
    bool tried, active, sr_ok, fg_ok, fg_swapchain, device_ok;
    bool want_sr, want_fg;
    const DlssShimApi *api;
    DlssVkProxies px;
    DlssShimCaps caps;
    DlssQuality quality;
    uint32_t render_w, render_h, out_w, out_h;
    uint32_t frame;             // game frame counter (dlss_frame_begin)
    bool frame_open;
    uint64_t fg_frames;
    bool fg_on;                 // frame generation wanted ON (the user's switch; default on when available)
    uint32_t sc_w, sc_h, sc_count; VkFormat sc_fmt;   // last swapchain asked for
    bool configured;
    // image view cache (temporal.h hands over VkImages, Streamline wants views)
    struct { VkImage img; VkFormat fmt; VkImageAspectFlags aspect; VkImageView view; } views[48];
    int nviews;
} g;

// ---------------------------------------------------------------- settings
static char *ini_get(const char *key, char *out, size_t n) {
    out[0] = 0;
    FILE *f = fopen("larecomp.ini", "r");
    if (!f) return out;
    char line[256];
    size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, key, kl)) continue;
        p += kl;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        size_t l = strcspn(p, "\r\n");
        while (l && (p[l - 1] == ' ' || p[l - 1] == '\t')) l--;
        if (l >= n) l = n - 1;
        memcpy(out, p, l); out[l] = 0;
        break;
    }
    fclose(f);
    return out;
}
static bool killed(void) { const char *e = getenv("LARECOMP_DLSS"); return e && !strcmp(e, "0"); }
// upscaler = dlss / frame_generation = dlss (settings.c; env LARECOMP_SSHD_UPSCALER / LARECOMP_SSHD_FRAMEGEN win, as in motion.c)
bool dlss_wanted_sr(void) {
    if (killed()) return false;
    const char *e = getenv("LARECOMP_SSHD_UPSCALER");
    if (e && *e) return !strcmp(e, "dlss");
    settings_load();
    return g_settings.upscaler == UPSCALE_DLSS;
}
bool dlss_wanted_fg(void) {
    if (killed()) return false;
    const char *e = getenv("LARECOMP_SSHD_FRAMEGEN");
    if (e && *e) return !strcmp(e, "dlss");
    settings_load();
    return g_settings.frame_generation == FRAMEGEN_DLSS;
}
// is the NVIDIA bridge next to the exe? (the PC remaster default turns DLAA on only then: settings.c)
bool dlss_shim_present(void) {
#ifdef _WIN32
    char path[1100];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
    char *s = n ? strrchr(path, '\\') : NULL;
    if (!s) return false;
    snprintf(s, sizeof path - (size_t)(s - path), "\\dlss_shim.dll");
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES && !killed();
#else
    return false;
#endif
}
static DlssQuality quality_setting(void) {
    char buf[32];
    const char *e = getenv("LARECOMP_DLSS_QUALITY");
    if (!e || !*e) { ini_get("dlss_quality", buf, sizeof buf); e = buf; }
    if (!*e) e = "dlaa";   // (PC remaster default: native resolution, DLSS only anti-aliases; "quality" etc. upscale from the `resolution` setting)
    if (!strcmp(e, "dlaa")) return DLSS_Q_DLAA;
    if (!strcmp(e, "balanced")) return DLSS_Q_BALANCED;
    if (!strcmp(e, "performance") || !strcmp(e, "perf")) return DLSS_Q_PERFORMANCE;
    if (!strcmp(e, "ultra")) return DLSS_Q_ULTRA_PERFORMANCE;
    return DLSS_Q_QUALITY;
}

// ---------------------------------------------------------------- loading
static void shim_log(int level, const char *msg) { LOG("[dlss]%s %s\n", level == 2 ? " ERROR" : level == 1 ? " warn" : "", msg); }

static bool load_shim(void) {
    char dir[1024] = ".";
#ifdef _WIN32
    char path[1100];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
    if (n) { char *s = strrchr(path, '\\'); if (s) { *s = 0; snprintf(dir, sizeof dir, "%s", path); } }
    snprintf(path, sizeof path, "%s\\dlss_shim.dll", dir);
    HMODULE m = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) { LOG("[dlss] dlss_shim.dll not usable (%lu): DLSS off (run sshd\\tools\\build_dlss_shim.bat and copy NVIDIA's DLLs next to the exe)\n", GetLastError()); return false; }
    PFN_dlss_shim_get_api get = (PFN_dlss_shim_get_api)(void *)GetProcAddress(m, "dlss_shim_get_api");
#else
    void *m = dlopen("libsshd_dlss.so", RTLD_NOW | RTLD_LOCAL);
    if (!m) { LOG("[dlss] libsshd_dlss.so not usable (%s): DLSS off\n", dlerror()); return false; }
    PFN_dlss_shim_get_api get = (PFN_dlss_shim_get_api)dlsym(m, "dlss_shim_get_api");
#endif
    g.api = get ? get(DLSS_SHIM_ABI) : NULL;
    if (!g.api) { LOG("[dlss] the shim has no matching API (ABI %d): DLSS off\n", DLSS_SHIM_ABI); return false; }
    DlssShimInit in = {.abi = DLSS_SHIM_ABI, .plugin_dir = dir, .log = shim_log, .want_sr = g.want_sr, .want_fg = g.want_fg,
                       .dev_binaries = getenv("LARECOMP_DLSS_DEV") != NULL, .verbose = getenv("LARECOMP_DLSS_VERBOSE") != NULL};
    if (g.api->init(&in) != 0) { LOG("[dlss] init failed: %s: DLSS off\n", g.api->last_error()); g.api = NULL; return false; }
    g.api->get_proxies(&g.px);
    return true;
}

bool dlss_early_init(void) {
    if (g.tried) return g.active;
    g.tried = true;
    g.want_sr = dlss_wanted_sr();
    g.want_fg = dlss_wanted_fg();
    if (!g.want_sr && !g.want_fg) return false;
    if (getenv("LARECOMP_XR") && strcmp(getenv("LARECOMP_XR"), "0")) { LOG("[dlss] OpenXR mode: DLSS not used\n"); return false; }
    g.quality = quality_setting();
    LOG("[dlss] requested: super resolution %d (quality mode %d), frame generation %d\n", g.want_sr, (int)g.quality, g.want_fg);
    g.active = load_shim();
    return g.active;
}
bool dlss_active(void) { return g.active; }
bool dlss_sr_available(void) { return g.active && g.sr_ok; }
bool dlss_fg_available(void) { return g.active && g.fg_ok; }
bool dlss_fg_swapchain(void) { return g.fg_swapchain; }

static void log_req(const char *name, const DlssFeatureReq *r) {
    LOG("[dlss] %s: %s (%s); driver %u.%u (needs %u.%u), HW GPU scheduling required %d, vsync off required %d, extra queues gfx %u compute %u optical-flow %u\n", name,
        r->supported ? "supported" : "NOT supported", r->result_str, r->driver_detected[0], r->driver_detected[1], r->driver_required[0], r->driver_required[1],
        r->hw_sched_required, r->vsync_off_required, r->vk_graphics_queues, r->vk_compute_queues, r->vk_opticalflow_queues);
}

// ---------------------------------------------------------------- Vulkan wrappers
VkResult dlss_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {
    if (!g.tried) dlss_early_init();
    if (!g.active) return vkCreateInstance(ci, a, out);
    VkResult r = g.px.create_instance(ci, a, out);
    if (r == VK_SUCCESS && g.api->instance_ready(*out) != 0) { LOG("[dlss] instance_ready: %s\n", g.api->last_error()); r = VK_ERROR_INITIALIZATION_FAILED; }
    if (r == VK_SUCCESS) g.api->get_proxies(&g.px);
    return r;
}
VkResult dlss_vkEnumeratePhysicalDevices(VkInstance inst, uint32_t *n, VkPhysicalDevice *pd) {
    return g.active && g.px.enum_physical_devices ? g.px.enum_physical_devices(inst, n, pd) : vkEnumeratePhysicalDevices(inst, n, pd);
}
VkResult dlss_vkCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out) {
    if (!g.active) return vkCreateDevice(phys, ci, a, out);
    // (Streamline adds its extensions, features and queues to a copy of ci)
    g.api->query(phys, &g.caps);
    if (g.want_sr) log_req("DLSS super resolution", &g.caps.sr);
    if (g.want_fg) log_req("DLSS frame generation", &g.caps.fg);
    return g.px.create_device(phys, ci, a, out);
}
void dlss_device_created(VkPhysicalDevice phys, VkDevice dev) {
    if (!g.active) return;
    if (g.api->device_ready(g_vk.inst, phys, dev) != 0) {
        LOG("[dlss] device_ready: %s: DLSS off\n", g.api->last_error());
        g.active = false;
        return;
    }
    g.api->get_proxies(&g.px);
    g.device_ok = true;
    atexit(dlss_shutdown);   // (Streamline wants slShutdown before the device goes; the process exits through quick_exit paths too, which skip it harmlessly)
    g.sr_ok = g.want_sr && g.caps.sr.supported;
    g.fg_ok = g.want_fg && g.caps.fg.supported;
    g.fg_on = g.fg_ok;
    if (g.want_sr && !g.sr_ok) LOG("[dlss] super resolution is not available here: the normal upscaler is used\n");
    if (g.want_fg && !g.fg_ok) LOG("[dlss] frame generation is not available here: off\n");
}
void dlss_shutdown(void) {
    if (!g.active) return;
    for (int i = 0; i < g.nviews; i++) vkDestroyImageView(g_vk.dev, g.views[i].view, NULL);
    g.nviews = 0;
    if (g.api) { g.api->sr_release(); g.api->shutdown(); }
    g.active = g.device_ok = g.sr_ok = g.fg_ok = g.fg_swapchain = false;
}

static void fg_apply(bool on) {
    DlssFgConfig c = {.on = on, .frames_to_generate = 1, .back_buffers = g.sc_count, .color_w = g.sc_w, .color_h = g.sc_h,
                      .mvdepth_w = g.render_w ? g.render_w : g.sc_w, .mvdepth_h = g.render_h ? g.render_h : g.sc_h, .color_fmt = g.sc_fmt,
                      .mv_fmt = VK_FORMAT_R16G16_SFLOAT, .depth_fmt = VK_FORMAT_R32_SFLOAT, .hudless_fmt = VK_FORMAT_R8G8B8A8_UNORM, .reflex_low_latency = 1};
    if (g.api->fg_configure(&c) != 0) LOG("[dlss] fg_configure: %s\n", g.api->last_error());
}
VkResult dlss_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    if (!g.active || !g.px.create_swapchain) return vkCreateSwapchainKHR(d, ci, a, out);
    VkSwapchainCreateInfoKHR c = *ci;
    g.sc_w = c.imageExtent.width; g.sc_h = c.imageExtent.height; g.sc_count = c.minImageCount; g.sc_fmt = c.imageFormat;
    if (g.fg_ok) {
        // DLSS-G: VSync off is required (Vulkan: no VSync with frame generation at all); the images are Streamline's off-screen ones, handed out
        // through vkGetSwapchainImagesKHR. Options go in BEFORE the swapchain exists; OFF means a swapchain without the frame generation overhead.
        if (g.fg_on && c.presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR) {
            static bool once;
            if (!once) { once = true; LOG("[dlss] frame generation: present mode -> IMMEDIATE (DLSS-G requires VSync off on Vulkan)\n"); }
            c.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        fg_apply(g.fg_on);
    }
    VkResult r = g.px.create_swapchain(d, &c, a, out);
    g.fg_swapchain = r == VK_SUCCESS && g.fg_ok && g.fg_on;
    if (r == VK_SUCCESS) LOG("[dlss] swapchain %ux%u created through Streamline (frame generation %s)\n", g.sc_w, g.sc_h, g.fg_swapchain ? "on" : "off");
    return r;
}
void dlss_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    if (g.active && g.px.destroy_swapchain) g.px.destroy_swapchain(d, sc, a); else vkDestroySwapchainKHR(d, sc, a);
}
VkResult dlss_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *img) {
    if (!g.active || !g.px.get_swapchain_images) return vkGetSwapchainImagesKHR(d, sc, n, img);
    // device.c passes a capacity of 8 with no prior count query: with frame generation Streamline's proxy then hands back entries it does not have
    // (vkCreateImageView on them crashed in the driver). Ask for the real count first.
    uint32_t real = 0;
    if (img && g.px.get_swapchain_images(d, sc, &real, NULL) == VK_SUCCESS && *n > real) *n = real;
    return g.px.get_swapchain_images(d, sc, n, img);
}
VkResult dlss_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, uint32_t *idx) {
    return g.active && g.px.acquire_next_image ? g.px.acquire_next_image(d, sc, t, s, f, idx) : vkAcquireNextImageKHR(d, sc, t, s, f, idx);
}
VkResult dlss_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi) {
    if (!g.active || !g.px.queue_present) return vkQueuePresentKHR(q, pi);
    if (g.fg_swapchain) { g.api->marker(DLSS_M_RENDER_END); g.api->marker(DLSS_M_PRESENT_START); }
    VkResult r = g.px.queue_present(q, pi);
    if (g.fg_swapchain) {
        g.api->marker(DLSS_M_PRESENT_END);
        // presented images per game frame, from Streamline's own count of images shown since the last query
        static uint64_t shown, frames, t_first; static int bad;
        DlssFgState st;
        if (!t_first) t_first = SDL_GetTicksNS();
        frames++;
        if (g.api->fg_state(&st) == 0) { shown += st.frames_presented_since_last; if (st.status) bad++; }
        if ((frames % 600) == 0)
            LOG("[dlss] frame generation: %llu game frames, %llu images shown (%.2f per game frame, %.1f / s), %d frames with a non-ok status (last bits %d), max %u generated per frame\n",
                (unsigned long long)frames, (unsigned long long)shown, (double)shown / (double)frames, (double)shown / ((double)(SDL_GetTicksNS() - t_first) * 1e-9), bad, st.status, st.frames_to_generate_max);
    }
    return r;
}
VkResult dlss_vkDeviceWaitIdle(VkDevice d) {
    return g.active && g.px.device_wait_idle ? g.px.device_wait_idle(d) : vkDeviceWaitIdle(d);
}

static SDL_Window *g_win;
bool dlss_create_surface(SDL_Window *w, VkInstance inst, VkSurfaceKHR *out) {
    g_win = w;
#ifdef _WIN32
    if (g.active && g.want_fg && g.px.create_win32_surface) {   // the interposer must see the HWND (DLSS-G resolves its window from the surface)
        HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        if (hwnd) {
            VkWin32SurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleA(NULL), .hwnd = hwnd};
            return ((PFN_vkCreateWin32SurfaceKHR)(void *)g.px.create_win32_surface)(inst, &ci, NULL, out) == VK_SUCCESS;
        }
    }
#endif
    return SDL_Vulkan_CreateSurface(w, inst, NULL, out);
}

// ---------------------------------------------------------------- views
static VkImageView view_of(VkImage img, VkFormat fmt) {
    if (!img) return VK_NULL_HANDLE;
    for (int i = 0; i < g.nviews; i++) if (g.views[i].img == img && g.views[i].fmt == fmt) return g.views[i].view;
    if (g.nviews >= (int)(sizeof g.views / sizeof *g.views)) return VK_NULL_HANDLE;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    g.views[g.nviews].img = img; g.views[g.nviews].fmt = fmt; g.views[g.nviews].aspect = VK_IMAGE_ASPECT_COLOR_BIT; g.views[g.nviews].view = v;
    return g.views[g.nviews++].view;
}
static void forget_views(void) {
    for (int i = 0; i < g.nviews; i++) vkDestroyImageView(g_vk.dev, g.views[i].view, NULL);
    g.nviews = 0;
}
// usage flags are informational to Streamline (temporal.h does not carry them): what the renderer creates these images with
static DlssImage dimg(VkImage img, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    DlssImage d = {0};
    d.image = img; d.format = fmt; d.width = w; d.height = h; d.usage = usage; d.layout = VK_IMAGE_LAYOUT_GENERAL; d.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    d.view = view_of(img, fmt);
    return d;
}
// motion.c img_alloc: SAMPLED | COLOR_ATTACHMENT | TRANSFER_SRC | TRANSFER_DST, + STORAGE for the upscale output
#define U_RW (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
#define U_OUT (U_RW | VK_IMAGE_USAGE_STORAGE_BIT)

// ---------------------------------------------------------------- temporal backend
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= (float)b; r += f * (float)(i % b); i /= b; } return r; }

static bool be_init(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int eye) {
    (void)eye;   // (stereo: the viewport of the eye is chosen per upscale; the options / resources are per viewport inside the shim)
    if (!g.active || !g.sr_ok) return false;
    if (g.render_w != rw || g.render_h != rh || g.out_w != ow || g.out_h != oh) {
        vkDeviceWaitIdle(g_vk.dev);   // (stereo: the other eye's evaluate of the previous frame may still be running on resources about to be freed: device fault otherwise)
        g.api->sr_release();
        forget_views();
    }
    g.render_w = rw; g.render_h = rh; g.out_w = ow; g.out_h = oh;
    uint32_t orw = 0, orh = 0, a, b, c, d;
    if (g.api->sr_optimal(g.quality, ow, oh, &orw, &orh, &a, &b, &c, &d) == 0)
    {
        LOG("[dlss] output %ux%u, render %ux%u; mode %d wants %ux%u (supported range %ux%u .. %ux%u)\n", ow, oh, rw, rh, (int)g.quality, orw, orh, a, b, c, d);
        if ((rw < a || rh < b || rw > c || rh > d)) {   // outside DLSS's range for this output: the old upscaler for this size
            LOG("[dlss] render size is outside DLSS's range for this output: not using DLSS at this size\n");
            return false;
        }
    }
    return true;
}
bool dlss_sr_optimal_size(uint32_t ow, uint32_t oh, uint32_t *rw, uint32_t *rh) {
    if (!g.active || !g.sr_ok) return false;
    uint32_t a, b, c, d;
    if (g.quality == DLSS_Q_DLAA) { *rw = ow; *rh = oh; return true; }
    return g.api->sr_optimal(g.quality, ow, oh, rw, rh, &a, &b, &c, &d) == 0;
}
static int be_phases(uint32_t rw, uint32_t ow) {
    float r = (float)ow / (float)(rw ? rw : 1);
    int n = (int)(8.0f * r * r + 0.5f);   // NVIDIA's recommendation: 8 * (display / render)^2
    return n < 8 ? 8 : n > 128 ? 128 : n;
}
static bool be_jitter(int i, int count, float *x, float *y) {   // the offset the PROJECTION carries, render pixels, [-0.5, 0.5]
    int k = (i % count) + 1;
    *x = halton(k, 2) - 0.5f; *y = halton(k, 3) - 0.5f;
    return true;
}

static bool be_upscale(const TemporalInputs *in) {
    if (!g.active || !g.sr_ok || !g.device_ok) return false;
    if (!g.frame_open) return false;
    DlssCamera cam = {0};
    // temporal.h: jitter_px is the offset the projection carried; DlssCamera.jitter is the SAMPLE offset (scene sampled at centre + jitter): the opposite
    cam.jitter[0] = -in->jitter_px[0]; cam.jitter[1] = -in->jitter_px[1];
    cam.mv_scale[0] = 1.0f / (float)in->render_w; cam.mv_scale[1] = 1.0f / (float)in->render_h;   // vectors are in render pixels
    cam.near_plane = in->near_plane; cam.far_plane = in->far_plane; cam.fov_y = in->fov_y;
    cam.aspect = (float)in->render_w / (float)in->render_h;
    cam.reset = in->reset; cam.depth_inverted = 1; cam.mv_includes_camera = 1;
    cam.render_w = in->render_w; cam.render_h = in->render_h;
    cam.viewport = (uint32_t)(in->eye ? 1 : 0);   // stereo: viewport 1 = the second eye (own history inside Streamline)
    // temporal.h: row-major, column-vector convention (clip = M v); Streamline wants row vectors (v M): transpose
    float vtc[16], c2p[16];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { vtc[c * 4 + r] = in->view_to_clip[r * 4 + c]; c2p[c * 4 + r] = in->clip_to_prev_clip[r * 4 + c]; }
    cam.view_to_clip = vtc;
    if (!in->reset) cam.clip_to_prev_clip = c2p;   // (not valid after a cut: identity)
    cam.cam_pos = in->cam_pos; cam.cam_up = in->cam_up; cam.cam_right = in->cam_right; cam.cam_fwd = in->cam_fwd;
    if (g.api->set_constants(&cam) != 0) { LOG("[dlss] set_constants: %s\n", g.api->last_error()); return false; }
    DlssSrFrame f = {0};
    f.cb = in->cb; f.mode = g.quality;
    f.color = dimg(in->color, in->color_fmt, in->render_w, in->render_h, U_RW);
    f.depth = dimg(in->depth, in->depth_fmt, in->render_w, in->render_h, U_RW);
    f.mv = dimg(in->mv, in->mv_fmt, in->render_w, in->render_h, U_RW);
    if (in->reactive) f.reactive = dimg(in->reactive, in->reactive_fmt, in->render_w, in->render_h, U_RW);
    f.output = dimg(in->output, in->output_fmt, in->out_w, in->out_h, U_OUT);
    f.render_w = in->render_w; f.render_h = in->render_h; f.out_w = in->out_w; f.out_h = in->out_h;
    f.pre_exposure = in->pre_exposure > 0 ? in->pre_exposure : 1.0f;
    f.hdr = 0;   // the game's colour is gamma-encoded bytes
    f.viewport = cam.viewport;
    if (!f.color.view || !f.depth.view || !f.mv.view || !f.output.view) { LOG("[dlss] could not make image views\n"); return false; }
    if (g.api->sr_evaluate(&f) != 0) {
        static int n;
        if (n++ < 5) LOG("[dlss] evaluate failed: %s\n", g.api->last_error());
        return false;
    }
    return true;
}
static void be_shutdown(void) { if (g.active && g.api) g.api->sr_release(); }

static const TemporalBackend g_backend = {"dlss", be_init, be_phases, be_jitter, be_upscale, NULL, NULL, be_shutdown};
const TemporalBackend *dlss_backend(void) { return g.active && g.sr_ok ? &g_backend : NULL; }

// ---------------------------------------------------------------- frame loop
// device.c vk_frame_begin, once per game frame after the window image was acquired: Streamline's frame token, Reflex sleep and the markers the frame
// generator needs. Everything else of the frame (constants, tags, the SR evaluate, the present) belongs to this token.
void dlss_frame_begin(void) {
    g.frame_open = false;
    if (!g.active || !g.device_ok || !(g.sr_ok || g.fg_ok)) return;
    if (g.api->frame_begin(g.frame++) != 0) { static int n; if (n++ < 3) LOG("[dlss] frame_begin: %s\n", g.api->last_error()); return; }
    g.frame_open = true;
    if (g.fg_swapchain) { g.api->reflex_sleep(); g.api->marker(DLSS_M_SIM_START); g.api->marker(DLSS_M_SIM_END); g.api->marker(DLSS_M_RENDER_START); }
}

// ---------------------------------------------------------------- frame generation
bool dlss_fg_set(bool on, uint32_t frames) {   // true: the swapchain must be recreated now (Streamline wants that on every on / off change)
    (void)frames;
    if (!g.active || !g.fg_ok || !g.device_ok || g.fg_on == on) return false;
    g.fg_on = on;
    fg_apply(on);
    return g.sc_w != 0;
}

bool dlss_fg_frame(const TemporalFgInputs *in, bool sr_ran) {
    if (!g.active || !g.fg_ok || !g.device_ok || !g.fg_on || !g.fg_swapchain) return false;
    // DLSS-G switches itself off while the window is not focused ("DLSS-G disabled: window not focused" in Streamline's log). A queued test run starts in
    // the background: LARECOMP_DLSS_RAISE=1 asks for the focus (every 2 s until it has it). Off by default: stealing the focus is for tests only.
    if (g_win && getenv("LARECOMP_DLSS_RAISE") && !(SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS) && (g.fg_frames++ % 120) == 0) SDL_RaiseWindow(g_win);
    if (!g.frame_open) return false;
    if (g.render_w != in->render_w || g.render_h != in->render_h) { g.render_w = in->render_w; g.render_h = in->render_h; fg_apply(true); }   // (motion vector / depth size)
    if (!sr_ran) {   // constants are set once per frame: by the SR evaluate when it ran, else here
        DlssCamera cam = {0};
        cam.mv_scale[0] = 1.0f / (float)in->render_w; cam.mv_scale[1] = 1.0f / (float)in->render_h;
        cam.near_plane = in->near_plane; cam.far_plane = in->far_plane; cam.fov_y = in->fov_y;
        cam.aspect = (float)in->render_w / (float)in->render_h;
        cam.reset = in->reset; cam.depth_inverted = 1; cam.mv_includes_camera = 1; cam.render_w = in->render_w; cam.render_h = in->render_h;
        cam.cam_pos = in->cam_pos; cam.cam_up = in->cam_up; cam.cam_right = in->cam_right; cam.cam_fwd = in->cam_fwd;
        if (g.api->set_constants(&cam) != 0) { LOG("[dlss] set_constants: %s\n", g.api->last_error()); return false; }
    }
    DlssFgFrame f = {0};
    f.cb = in->cb;
    f.hudless = dimg(in->hudless ? in->hudless : in->current, in->hudless ? in->hudless_fmt : in->current_fmt, in->out_w, in->out_h, U_RW);
    f.depth = dimg(in->depth, VK_FORMAT_R32_SFLOAT, in->render_w, in->render_h, U_RW);
    f.mv = dimg(in->mv, VK_FORMAT_R16G16_SFLOAT, in->render_w, in->render_h, U_RW);
    if (!f.hudless.view || !f.depth.view || !f.mv.view) return false;
    if (g.api->fg_tag(&f) != 0) { LOG("[dlss] fg_tag: %s\n", g.api->last_error()); return false; }
    return true;
}
