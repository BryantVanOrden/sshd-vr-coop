// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#include "../../paths.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "vk.h"
#include "../rt_probe.h"
#include "../render_thread.h"
#include "shader_prep.h"
#include "../output_scale.h"
#include "../renderer.h"
#define DLSS_REDIRECT_VK   // sshd-quest: NVIDIA DLSS (dlss.c, off unless upscaler / frame_generation = dlss): the Vulkan calls Streamline must see go through wrappers
#include "dlss.h"
#ifdef SKY_XR
#include "../../xr/xr.h"  // sshd-quest Quest build: OpenXR screen mode (runtime/xr/README.md). Nothing below changes without SKY_XR.
#endif

VkG g_vk;
bool g_vk_rt_hw;  // vfx.c: VK_KHR_ray_query + acceleration structures + bufferDeviceAddress are enabled on the device
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;

#ifdef SKY_XR
// Quest screen mode: the Vulkan instance / device come from the OpenXR runtime, there is no window surface or swapchain; the
// "window" images are our own ring (create_xr_window_images) and vk_frame_end copies the finished one into the XR swapchain.
// Any failed OpenXR step clears g_xr_on and the normal window path goes on (xr_to_flat). LARECOMP_XR=0: never on.
static bool g_xr_on;
#define XR_MODE() g_xr_on
#define CREATE_VK_INSTANCE(ci, out) (g_xr_on ? xr_vk_create_instance((ci), (out)) : dlss_vkCreateInstance((ci), NULL, (out)))
#else
#define XR_MODE() false
#define CREATE_VK_INSTANCE(ci, out) dlss_vkCreateInstance((ci), NULL, (out))
#endif
static void create_window_surface(void);
#ifdef SKY_XR
static void xr_to_flat(const char *why) {
    LOG("[xr] %s: flat window path\n", why);
    xr_abort();
    g_xr_on = false;
    create_window_surface();
    if (g_vk.phys) {  // (the queue family was picked without a surface: it must present after all)
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, g_vk.surface, &present);
        if (!present) FATAL("OpenXR failed (%s) and the headset's queue family cannot present to a window\n", why);
    }
}
#endif

// vkAllocateMemory calls (VMA's blocks and dedicated allocations through its callbacks, plus exec.c's host imports)
static atomic_uint g_mem_live, g_mem_peak, g_mem_calls;
static void mem_event(int dir, uint64_t size) {
    static atomic_uint lines;
    if (dir > 0) {
        unsigned live = atomic_fetch_add(&g_mem_live, 1) + 1, peak = atomic_load(&g_mem_peak);
        while (live > peak && !atomic_compare_exchange_weak(&g_mem_peak, &peak, live)) {}
        atomic_fetch_add(&g_mem_calls, 1);
    } else atomic_fetch_sub(&g_mem_live, 1);
    extern uint64_t renderer_present_count(void);
    if (size >= 8u << 20 && atomic_fetch_add(&lines, 1) < 400)  // (to set against the frame log: does a new block hitch?)
        LOG("[mem] %c %llu MB at present %llu\n", dir > 0 ? '+' : '-', (unsigned long long)(size >> 20), (unsigned long long)renderer_present_count());
}
void vk_memory_allocated(uint64_t size) { mem_event(1, size); }
static VKAPI_ATTR void VKAPI_CALL mem_alloc_cb(VmaAllocator a, uint32_t type, VkDeviceMemory mem, VkDeviceSize size, void *user) {
    (void)a, (void)type, (void)mem, (void)user;
    mem_event(1, size);
}
static VKAPI_ATTR void VKAPI_CALL mem_free_cb(VmaAllocator a, uint32_t type, VkDeviceMemory mem, VkDeviceSize size, void *user) {
    (void)a, (void)type, (void)mem, (void)user;
    mem_event(-1, size);
}
// The [mem] line beside every [frames] line: PSS alone cannot tell two texture sets apart (VMA takes memory in blocks).
void vk_memory_line(void) {
    static int on = -1;   // (for measurements only: vmaCalculateStatistics walks every block and allocation under VMA's locks)
    if (on < 0) on = getenv("LARECOMP_MEM_LOG") != NULL || getenv("LARECOMP_FRAME_LOG") != NULL;
    if (!on || !g_vk.vma) return;
    VmaTotalStatistics st;
    vmaCalculateStatistics(g_vk.vma, &st);
    extern void vk_hd_alive(uint64_t *n, uint64_t *bytes);
    extern void vk_ring_stats(int *n, uint64_t *bytes, int *busy);
    uint64_t hd_n, hd_b, ring_b;
    int ring_n, ring_busy;
    vk_hd_alive(&hd_n, &hd_b);
    vk_ring_stats(&ring_n, &ring_b, &ring_busy);
    LOG("[mem] vma used %llu MB in %u allocations, reserved %llu MB in %u blocks; vkAllocateMemory live %u (peak %u, calls %u, device limit %u); "
        "HD replacements alive %llu, %.1f MB; upload ring %d chunks, %llu MB (%d still in flight)\n",
        (unsigned long long)(st.total.statistics.allocationBytes >> 20), st.total.statistics.allocationCount,
        (unsigned long long)(st.total.statistics.blockBytes >> 20), st.total.statistics.blockCount,
        atomic_load(&g_mem_live), atomic_load(&g_mem_peak), atomic_load(&g_mem_calls), g_vk.props.limits.maxMemoryAllocationCount,
        (unsigned long long)hd_n, (double)hd_b / 1048576.0, ring_n, (unsigned long long)(ring_b >> 20), ring_busy);
    vk_memory_report();
}

void vk_memory_report(void) {
#ifdef _WIN32
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    if (GlobalMemoryStatusEx(&m)) LOG("[vk] memory: Windows commit available %llu MB, physical available %llu MB\n",
        (unsigned long long)(m.ullAvailPageFile >> 20), (unsigned long long)(m.ullAvailPhys >> 20));
#endif
    if (!g_vk.vma) return;
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &props);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(g_vk.vma, budgets);
    for (uint32_t i = 0; i < props.memoryHeapCount; i++) LOG("[vk] heap %u: app allocated %llu MB, usage %llu MB, budget %llu MB\n", i,
        (unsigned long long)(budgets[i].statistics.allocationBytes >> 20),
        (unsigned long long)(budgets[i].usage >> 20), (unsigned long long)(budgets[i].budget >> 20));
}

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static void create_instance(void) {
#if defined(__ANDROID__)
    const char *custom_drv = getenv("SKYRECOMP_VK_DRIVER");
    char drv_buf[1024];
    extern const char *rt_data_root(void);
    snprintf(drv_buf, sizeof(drv_buf), "%s/libvulkan_custom.so", rt_data_root());
    if (!custom_drv && access(drv_buf, R_OK) == 0) {
        custom_drv = drv_buf;
    } else if (!custom_drv && access("/sdcard/Android/data/com.apolinario.skyrecomp/files/libvulkan_custom.so", R_OK) == 0) {
        custom_drv = "/sdcard/Android/data/com.apolinario.skyrecomp/files/libvulkan_custom.so";
    }
    if (custom_drv) {
        void *h = dlopen(custom_drv, RTLD_NOW | RTLD_LOCAL);
        if (h) {
            LOG("[vk] Custom Vulkan driver loaded from: %s\n", custom_drv);
        } else {
            LOG("[vk] Could not load custom Vulkan driver %s: %s\n", custom_drv, dlerror());
        }
    }
#endif
#ifdef SKY_XR
    // (the OpenXR graphics requirements must be asked for before the Vulkan instance exists)
    g_xr_on = xr_wanted() && xr_init();
    LOG("[xr] mode: %s\n", g_xr_on ? "Quest screen mode (OpenXR quad layer, virtual screen)"
                                  : xr_wanted() ? "flat window (OpenXR unavailable)" : "flat window (LARECOMP_XR=0)");
#endif
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[16];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "SkyRecomp",
                             .pEngineName = "SkyRecomp", .apiVersion = VK_API_VERSION_1_3};
#ifdef SKY_XR
    if (g_xr_on) app.apiVersion = xr_vk_api_version(app.apiVersion);
#endif
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
#ifdef SKY_USE_VOLK
    if (volkInitialize() != VK_SUCCESS) FATAL("[vk] no Vulkan loader (volkInitialize)\n");
#endif
    VkResult r = CREATE_VK_INSTANCE(&ci, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = CREATE_VK_INSTANCE(&ci, &g_vk.inst);
    }
#if defined(__ANDROID__)
    if (r != VK_SUCCESS) {
        LOG("[vk] Vulkan 1.3 instance request failed (%d); falling back to Vulkan 1.2\n", r);
        app.apiVersion = VK_API_VERSION_1_2;
        r = CREATE_VK_INSTANCE(&ci, &g_vk.inst);
    }
    if (r != VK_SUCCESS) {
        LOG("[vk] Vulkan 1.2 instance request failed (%d); falling back to Vulkan 1.1\n", r);
        app.apiVersion = VK_API_VERSION_1_1;
        r = CREATE_VK_INSTANCE(&ci, &g_vk.inst);
    }
#endif
#ifdef SKY_XR
    if (r != VK_SUCCESS && g_xr_on) {   // the runtime could not make the instance: the plain one
        static const uint32_t vers[] = {VK_API_VERSION_1_3, VK_API_VERSION_1_2, VK_API_VERSION_1_1};
        LOG("[xr] Vulkan instance through OpenXR failed (%d): flat window path\n", r);
        xr_abort();
        g_xr_on = false;
        for (int i = 0; i < 3 && r != VK_SUCCESS; i++) {
            app.apiVersion = vers[i];
            r = vkCreateInstance(&ci, NULL, &g_vk.inst);
        }
    }
#endif
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (is a Vulkan driver installed?)\n", r);
#ifdef SKY_USE_VOLK
    volkLoadInstance(g_vk.inst);
#endif
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), needs Vulkan 1.3 and a queue that can present.
static void pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) FATAL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
#ifdef SKY_XR
    VkPhysicalDevice xr_pd = VK_NULL_HANDLE;  // the headset's GPU: the only one the OpenXR session can use
    if (g_xr_on) {
        xr_pd = xr_vk_physical_device(g_vk.inst);
        if (xr_pd == VK_NULL_HANDLE) xr_to_flat("the runtime named no Vulkan GPU");
    }
#endif
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
#ifdef SKY_XR
        if (g_xr_on && pd[i] != xr_pd) continue;
#endif
#if defined(__ANDROID__)
        if (p.apiVersion < VK_API_VERSION_1_1) continue;
#else
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
#endif
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
#if defined(__ANDROID__)
    if (best < 0) FATAL("no compatible Vulkan device found on Android\n");
#else
    if (best < 0) FATAL("no Vulkan 1.3 device\n");
#endif
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        if (XR_MODE()) present = VK_TRUE;  // (no surface: the headset is the display)
        else vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    extern void perfmon_set_gpu_hint(const char *n);
    perfmon_set_gpu_hint(g_vk.props.deviceName);  // (runtime/perfmon.c: the overlay's GPU, NVML's pick)
}

int g_mv;
static bool g_mv_can;  // the GPU has multiview (the device always enables it then; vk_mv_decide says whether it is used)
static bool g_mv_asked_device; // g_mv_can is known
static bool g_mv_fixed; // the stereo mode has been chosen (first present): it stays for this process
int g_mv_stereo;       // multiview stereo drives the frame: LARECOMP_SSHD_MV=1 with the SBS preview / the stream / Quest stereo (one game frame = both eyes)
int g_mv_right_layer = 1;  // the layer of the right eye in this present's image (1; 0 when the frame was not clean: the left eye twice)
// Multiview wanted? LARECOMP_SSHD_MV when it is set; unset, a stream host wants it (both eyes from one game frame: in the two-frame mode each eye moves only
// every second frame). Asked again at every game boot (main.c): the start screen's plan can choose "host" after the device was made.
void vk_mv_decide(void) {
    const char *e = getenv("LARECOMP_SSHD_MV"), *st = getenv("LARECOMP_SSHD_STREAM");
    const bool set = e && *e, host = st && !SDL_strcasecmp(st, "host");
    const int want = set ? atoi(e) != 0 : host;
    const bool on = want && g_mv_can;
    if (!g_mv_asked_device || g_mv_fixed || (want == g_mv && on == g_vk.multiview)) return;
    g_mv = want, g_vk.multiview = on;
    LOG("[mv] %s -> %s\n", set ? (want ? "LARECOMP_SSHD_MV=1" : "LARECOMP_SSHD_MV=0") : host ? "stream host (LARECOMP_SSHD_MV unset)" : "LARECOMP_SSHD_MV unset",
        on ? "multiview ON" : want ? "OFF: this GPU lacks multiview, each eye gets its own game frame" : "off");
}
static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS && 0) return;
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

void vk_pipeline_cache_save(void);
static void vk_pipeline_cache_save_(void);

// The pipeline cache, one file per driver: cache/vk_pipelines-<driverVersion>-<cache UUID>.bin (android-recomp a667465 /
// LASRecompAndroid 94a33fe8, MIT). One file for all threw the whole cache away each time the player switched between
// drivers (a driver of their own and the system's, or a GPU swap): the other driver's file was read, refused, then
// overwritten. Android: "-fp0" too (compiled with the host's FPCR: fp_host.c); the old single file may hold pipelines
// compiled with the game's flush-to-zero, so it is not read there. Elsewhere it is read once when this driver has no file
// yet (the driver checks its header itself), and left alone.
#define PCACHE_LEGACY "cache/vk_pipelines.bin"
static char pcache_path[160], pcache_tmp[170];
static const char *pcache_file(void) {
    if (!pcache_path[0]) {
        const uint8_t *u = g_vk.props.pipelineCacheUUID;
        snprintf(pcache_path, sizeof pcache_path,
#ifdef __ANDROID__
                 "cache/vk_pipelines-%08x-%02x%02x%02x%02x%02x%02x%02x%02x-fp0.bin",
#else
                 "cache/vk_pipelines-%08x-%02x%02x%02x%02x%02x%02x%02x%02x.bin",
#endif
                 g_vk.props.driverVersion, u[0], u[1], u[2], u[3], u[12], u[13], u[14], u[15]);
        snprintf(pcache_tmp, sizeof pcache_tmp, "%s.tmp", pcache_path);
    }
    return pcache_path;
}

// Saves the pipeline cache every minute while it grows, not only at exit, so a crash or a killed process keeps the
// session's pipelines (arg: the size loaded at startup)
static int pcache_saver(void *arg) {
    size_t last = *(size_t *)arg;
    for (;;) {
        SDL_Delay(60000);
        size_t sz = 0;
        if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) == VK_SUCCESS && sz > last) {
            vk_pipeline_cache_save();
            last = sz;
        }
    }
    return 0;
}

static void create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[16];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    g_fault_ext = fault;
    bool rt_ext_ok = has_ext(ep, ne, "VK_KHR_acceleration_structure") && has_ext(ep, ne, "VK_KHR_ray_query") && has_ext(ep, ne, "VK_KHR_deferred_host_operations");
#ifdef VK_EXT_primitive_topology_list_restart
    // primitive restart on triangle / line / point LISTS (Lanayru's sand floor; ported from SkywardRecomp fa6f816, MIT)
    bool list_restart_ext = has_ext(ep, ne, VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
#endif
#ifdef VK_EXT_graphics_pipeline_library
    bool gpl_ext = has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                   has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
#endif
    free(ep);

    // What the device has of the features below. Asking for one it lacks fails vkCreateDevice with
    // VK_ERROR_FEATURE_NOT_PRESENT (-8: Intel Iris Xe / UHD, Adreno X1-85; #46, #59, #60), so the optional ones are
    // asked for only where present; dynamicRendering, synchronization2 and timelineSemaphore are needed.
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT hdiv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT hcbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .pNext = g_vk.divisor ? &hdiv : NULL};
    VkPhysicalDeviceVulkan13Features h13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .pNext = g_vk.custom_border ? (void *)&hcbc : g_vk.divisor ? (void *)&hdiv : NULL};
    VkPhysicalDeviceVulkan12Features h12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &h13};
    VkPhysicalDeviceVulkan11Features h11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &h12};
    VkPhysicalDeviceFaultFeaturesEXT hff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .pNext = &h11};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&hff : (void *)&h11};
#ifdef VK_EXT_primitive_topology_list_restart
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT have_lr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT};
    if (list_restart_ext) have_lr.pNext = have.pNext, have.pNext = &have_lr;
#endif
#ifdef VK_EXT_graphics_pipeline_library
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT have_gpl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (gpl_ext) have_gpl.pNext = have.pNext, have.pNext = &have_gpl;
#endif
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
#ifdef VK_EXT_graphics_pipeline_library
    // graphicsPipelineLibrary is turned on whenever the device has it, though no pipeline library is built: Mesa RADV
    // 26.3.x leaves an internal table NULL without it and segfaults in radv_CmdDrawIndexed (discard + gl_FragDepth +
    // partial write mask). SkywardRecomp 56b378a (MIT). LARECOMP_VK_GPL=0 keeps it off.
    bool enable_gpl = gpl_ext && have_gpl.graphicsPipelineLibrary && !(getenv("LARECOMP_VK_GPL") && !atoi(getenv("LARECOMP_VK_GPL")));
    if (enable_gpl) {
        ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
#endif
#ifdef VK_EXT_primitive_topology_list_restart
    g_vk.list_restart = list_restart_ext && have_lr.primitiveTopologyListRestart;
    if (g_vk.list_restart) ext[n_ext++] = VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME;
#endif
    g_vk.divisor = g_vk.divisor && hdiv.vertexAttributeInstanceRateDivisor;
    g_vk.custom_border = g_vk.custom_border && hcbc.customBorderColors && hcbc.customBorderColorWithoutFormat;
    g_vk.mirror_clamp = h12.samplerMirrorClampToEdge;  // (else mirrored repeat: textures.c)
    {   // multiview (single-frame stereo, LARECOMP_SSHD_MV=1; runtime/nvn/vulkan/exec.c, textures.c): log what the GPU has
        VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.mv_max_views = p11.maxMultiviewViewCount;
        g_mv_can = h11.multiview && p11.maxMultiviewViewCount >= 2, g_mv_asked_device = true;
        LOG("[mv] multiview feature %d, maxMultiviewViewCount %u, maxMultiviewInstanceIndex %u\n", (int)h11.multiview, p11.maxMultiviewViewCount, p11.maxMultiviewInstanceIndex);
        vk_mv_decide();
    }
    if (!h13.dynamicRendering || !h13.synchronization2 || !h12.timelineSemaphore)
        LOG("[vk] warning: no dynamicRendering / synchronization2 / timelineSemaphore (Vulkan 1.3): this GPU can't run it\n");
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    bool has_vk13 = (g_vk.props.apiVersion >= VK_API_VERSION_1_3);
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = h13.dynamicRendering,
                                            .synchronization2 = h13.synchronization2,
                                            .shaderDemoteToHelperInvocation = h13.shaderDemoteToHelperInvocation,
                                            .shaderTerminateInvocation = h13.shaderTerminateInvocation,
                                            .maintenance4 = h13.maintenance4,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = h12.shaderInt8,
                                            .samplerMirrorClampToEdge = h12.samplerMirrorClampToEdge,
                                            .uniformAndStorageBuffer8BitAccess = h12.uniformAndStorageBuffer8BitAccess,
                                            .storageBuffer8BitAccess = h12.storageBuffer8BitAccess,
                                            .scalarBlockLayout = h12.scalarBlockLayout,
                                            .pNext = has_vk13 ? (void *)&f13 : (g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL)};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = h11.storageBuffer16BitAccess, .pNext = &f12};
    f11.multiview = g_mv_can ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT,
                                           .deviceFault = hff.deviceFault, .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
#ifdef VK_EXT_graphics_pipeline_library
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT en_gpl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .graphicsPipelineLibrary = VK_TRUE};
    if (enable_gpl) en_gpl.pNext = f.pNext, f.pNext = &en_gpl;
#endif
#ifdef VK_EXT_primitive_topology_list_restart
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT en_lr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT,
        .primitiveTopologyListRestart = VK_TRUE};
    if (g_vk.list_restart) en_lr.pNext = f.pNext, f.pNext = &en_lr;
#endif
    // sshd-quest visual stack (runtime/nvn/vulkan/vfx.c; ported from the sister Breath of the Wild project's device.c): ray query + acceleration structures for the
    // ray-traced sun shadows (vfx_shadows = 2 / LARECOMP_VFX_RT_HW=1), only when asked for and present. g_vk_rt_hw says it is on.
    VkPhysicalDeviceAccelerationStructureFeaturesKHR rt_as = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .accelerationStructure = VK_TRUE};
    VkPhysicalDeviceRayQueryFeaturesKHR rt_rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .rayQuery = VK_TRUE, .pNext = &rt_as};
    g_vk_rt_hw = false;
    {
        extern bool vfx_wants_rt(void);
        if (vfx_wants_rt() && g_vk.props.apiVersion >= VK_API_VERSION_1_2 && n_ext + 3 <= 16) {
            VkPhysicalDeviceAccelerationStructureFeaturesKHR q_as = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            VkPhysicalDeviceRayQueryFeaturesKHR q_rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .pNext = &q_as};
            VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q_rq};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
            if (rt_ext_ok && q_as.accelerationStructure && q_rq.rayQuery && h12.bufferDeviceAddress) {
                ext[n_ext++] = "VK_KHR_acceleration_structure";
                ext[n_ext++] = "VK_KHR_ray_query";
                ext[n_ext++] = "VK_KHR_deferred_host_operations";
                f12.bufferDeviceAddress = VK_TRUE;
                rt_as.pNext = f.pNext;
                f.pNext = &rt_rq;
                g_vk_rt_hw = true;
            } else LOG("[vfx] hardware ray tracing wanted, but the device lacks ray_query / acceleration structures / bufferDeviceAddress: contact shadows\n");
        }
    }
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    {   // FSR 3 (runtime/nvn/vulkan/fsr3.cpp, off by default): the FidelityFX Vulkan backend's shaders want these when present
        extern bool motion_wants_device_features(void);
        if (motion_wants_device_features()) {
            b->shaderStorageImageExtendedFormats = h->shaderStorageImageExtendedFormats;
            b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;
            b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;
            b->shaderImageGatherExtended = h->shaderImageGatherExtended;
            b->shaderInt16 = h->shaderInt16;
            b->shaderFloat64 = h->shaderFloat64;
            f12.shaderFloat16 = h12.shaderFloat16;
            f12.descriptorIndexing = h12.descriptorIndexing;
            f12.shaderStorageImageArrayNonUniformIndexing = h12.shaderStorageImageArrayNonUniformIndexing;
            f12.shaderSampledImageArrayNonUniformIndexing = h12.shaderSampledImageArrayNonUniformIndexing;
            f12.runtimeDescriptorArray = h12.runtimeDescriptorArray;
            f11.storageBuffer16BitAccess = h11.storageBuffer16BitAccess;
            f11.uniformAndStorageBuffer16BitAccess = h11.uniformAndStorageBuffer16BitAccess;
            f11.storagePushConstant16 = h11.storagePushConstant16;
        }
    }
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    g_vk.logic_op = b->logicOp = h->logicOp;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    b->textureCompressionBC = h->textureCompressionBC;
    b->textureCompressionASTC_LDR = h->textureCompressionASTC_LDR;   // (compressed replacement textures)
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    g_vk.has_depth_clamp = h->depthClamp;
    g_vk.has_dual_src_blend = h->dualSrcBlend;
    g_vk.has_fill_mode_non_solid = h->fillModeNonSolid;
    g_vk.has_sampler_anisotropy = h->samplerAnisotropy;
    g_vk.has_shader_clip_distance = h->shaderClipDistance;
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    uint64_t fpcr = vk_fp_host("vkCreateDevice");  // (the driver's threads made here inherit the FPCR: Android, fp_host.c)
#ifdef SKY_XR
    if (g_xr_on && xr_vk_create_device(g_vk.phys, &di, &g_vk.dev) != VK_SUCCESS) {
        g_vk.dev = VK_NULL_HANDLE;
        xr_to_flat("OpenXR could not create the Vulkan device");
    }
    if (!g_vk.dev)
#endif
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    vk_fp_put(fpcr);
    dlss_device_created(g_vk.phys, g_vk.dev);
#ifdef SKY_USE_VOLK
    volkLoadDevice(g_vk.dev);
    vk_fp_wrap_compiles();
#endif
#ifdef SKY_XR
    if (g_xr_on) xr_hook_queue_submit();  // (the runtime uses the session's queue inside some calls: exec.c's submits take its lock)
#endif
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);

    uint32_t vma_api = VK_API_VERSION_1_3;
#if defined(__ANDROID__)
    if (g_vk.props.apiVersion < VK_API_VERSION_1_3) {
        vma_api = (g_vk.props.apiVersion >= VK_API_VERSION_1_2) ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1;
    }
#endif
    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = vma_api};
#ifdef SKY_USE_VOLK
    VmaVulkanFunctions vf = {.vkGetInstanceProcAddr = vkGetInstanceProcAddr, .vkGetDeviceProcAddr = vkGetDeviceProcAddr};
    ai.pVulkanFunctions = &vf;  // (VMA_DYNAMIC_VULKAN_FUNCTIONS: the rest through these, from the driver volk loaded)
#endif
    static const VmaDeviceMemoryCallbacks mem_cb = {.pfnAllocate = mem_alloc_cb, .pfnFree = mem_free_cb};
    ai.pDeviceMemoryCallbacks = &mem_cb;
    // VMA takes a large heap's memory in 256 MB blocks by default, and the unused rest of the last block of each memory type stays reserved: 64 MB on Quest and
    // phone (Quest 3, Skyloft plaza, 479 MB used: 888 MB reserved in 9 blocks at 256 MB, 712 in 15 at 64 MB, 611 in 21 at 32 MB; fps and load hitch the same).
    // LARECOMP_VMA_BLOCK_MB=<MB> overrides.
#if defined(__ANDROID__)
    ai.preferredLargeHeapBlockSize = 64ull << 20;
#endif
    const char *bs = getenv("LARECOMP_VMA_BLOCK_MB");
    if (bs && atoi(bs) > 0) ai.preferredLargeHeapBlockSize = (VkDeviceSize)atoi(bs) << 20;
    LOG("[mem] VMA block size %llu MB\n", ai.preferredLargeHeapBlockSize ? (unsigned long long)(ai.preferredLargeHeapBlockSize >> 20) : 256ull);
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: one file per driver (pcache_file; written by vk_pipeline_cache_save)
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = fopen(pcache_file(), "rb");
#ifndef __ANDROID__
    if (!fp) fp = fopen(PCACHE_LEGACY, "rb");
#endif
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
    LOG("[vk-cache] %s: %zu KB\n", pcache_file(), sz / 1024);
    static size_t loaded;
    loaded = sz;
    SDL_DetachThread(SDL_CreateThread(pcache_saver, "pcache", &loaded));
}

void vk_pipeline_cache_save(void) {
    static SDL_SpinLock lock;  // the exit handler and pcache_saver
    SDL_LockSpinlock(&lock);
    vk_pipeline_cache_save_();
    SDL_UnlockSpinlock(&lock);
}

static void vk_pipeline_cache_save_(void) {
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) != VK_SUCCESS || !sz) return;
    void *data = malloc(sz);
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
        mkdir("cache", 0755);
        FILE *f = fopen((pcache_file(), pcache_tmp), "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            fclose(f);
            if (ok) {
                remove(pcache_path);
                rename(pcache_tmp, pcache_path);
#ifdef __ANDROID__
                remove(PCACHE_LEGACY);  // (not read here: see above)
#endif
            }
        }
    }
    free(data);
}

// ================================================================== swapchain
// An Adreno 7xx ("Adreno (TM) 730"): present_mode's Automatic
bool vk_adreno_7xx(const char *name) {
    const char *a = name ? strstr(name, "Adreno") : NULL;
    if (!a) return false;
    while (*a && (*a < '0' || *a > '9')) a++;
    int n = atoi(a);
    return n >= 700 && n < 800;
}
const char *vk_gpu_name(void) { return g_vk.props.deviceName; }
static VkPresentModeKHR present_mode(void) {
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    const char *e = getenv("LARECOMP_VK_PRESENT");
    extern bool motion_framegen_on(void);
    if (!e && motion_framegen_on()) e = "fifo";  // frame generation presents two images per game frame: the display's vsync paces them
    // Android phones: Settings > Display > "Wait for the screen (FIFO)"; its Automatic is FIFO on Adreno 7xx, where the
    // picture froze for seconds at a time with MAILBOX while the game ran on (seen on an Adreno 730).
    // The Quest's own window path (XR) never gets here.
    bool fifo = false;
#ifdef __ANDROID__
    if (!e) fifo = g_settings.present_fifo < 0 ? vk_adreno_7xx(g_vk.props.deviceName) : g_settings.present_fifo != 0;
    if (fifo) LOG("[vk] present mode FIFO (%s)\n", g_settings.present_fifo < 0 ? "automatic on Adreno 7xx" : "setting");
#endif
    VkPresentModeKHR want = fifo ? VK_PRESENT_MODE_FIFO_KHR
                          : !e || !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

#ifdef SKY_XR
// The window images of the Quest screen mode: a ring of RGBA8 UNORM images the size of the virtual screen, one per frame in
// flight, in the swapchain's place (same g_vk fields). vk_frame_end copies the finished one into the OpenXR swapchain image.
#define XR_WINDOW_IMAGES 3
static VmaAllocation xr_window_mem[XR_WINDOW_IMAGES];
static void create_xr_window_images(void) {
    VkExtent2D ext = xr_screen_extent();
    // LARECOMP_XR_WINDOW_FMT=unorm: the old plain UNORM image. Default: the image is the SRGB twin of the XR swapchain format (same VkFormat, so the
    // copy into the swapchain image is a same-format copy: a UNORM -> SRGB vkCmdCopyImage made the Adreno driver allocate memory per copy, 15 % of the game thread) and
    // is rendered through a UNORM view (mutable format, the format list keeps it UBWC-compatible).
    const char *wf = getenv("LARECOMP_XR_WINDOW_FMT");
    bool twin = !(wf && !strcmp(wf, "unorm"));
    VkFormat fl[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    VkImageFormatListCreateInfo fli = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 2, .pViewFormats = fl};
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = twin ? &fli : NULL, .flags = twin ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, .imageType = VK_IMAGE_TYPE_2D, .format = twin ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                             .extent = {ext.width, ext.height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    for (uint32_t i = 0; i < XR_WINDOW_IMAGES; i++) {
        VK_CHECK(vmaCreateImage(g_vk.vma, &ici, &aci, &g_vk.sc_images[i], &xr_window_mem[i], NULL));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
    g_vk.sc_count = XR_WINDOW_IMAGES;
    g_vk.sc_format = VK_FORMAT_R8G8B8A8_UNORM;
    g_vk.sc_extent = ext;
    LOG("[xr] window images: %u x %ux%u RGBA8 (the virtual screen)\n", XR_WINDOW_IMAGES, ext.width, ext.height);
}
#endif

#ifdef __ANDROID__
// Home and back: Android takes the app's window away (SDL clears its ANativeWindow) and gives a NEW one on return. The
// VkSurfaceKHR made for the old window is dead (every acquire / present: SURFACE_LOST, a black screen), so the surface and
// swapchain are made again when the window changes or a call reports the surface lost (ported from the sister project).
// Frames with no window are skipped. The Quest XR path has no surface and never gets here.
static void *surface_aw;   // the ANativeWindow g_vk.surface was made for
static bool surface_lost;  // a call reported the surface lost: make it again at the next frame
static void *android_window(void) {
    return SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
}
static bool surface_lost_now(VkResult r) { return r == VK_ERROR_SURFACE_LOST_KHR || r == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR; }
// The surface went away under a swapchain being made: no swapchain now, the next frame makes the surface again.
static void swapchain_surface_lost(void) {
    LOG("[vk] window surface lost while making the swapchain: made again at the next frame\n");
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    g_vk.sc_count = 0;
    if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, NULL);
    g_vk.swapchain = VK_NULL_HANDLE;
    surface_lost = true;
}
#else
static bool surface_lost_now(VkResult r) { (void)r; return false; }
#endif

bool g_sc_compositor_rotates;  // the swapchain is IDENTITY while the panel is turned (set below)
static void create_swapchain(void) {
#ifdef SKY_XR
    if (g_xr_on) { create_xr_window_images(); return; }
#endif
#if defined(__ANDROID__)
    // On Android, wait briefly for window dimensions to be reported if not yet ready
    for (int tries = 0; tries < 50; tries++) {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window, &pw, &ph);
        if (pw > 0 && ph > 0) break;
        SDL_PumpEvents();
        SDL_Delay(16);
    }
#endif
    VkSurfaceCapabilitiesKHR caps;
#ifdef __ANDROID__
    VkResult cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
    if (cr == VK_ERROR_SURFACE_LOST_KHR) { swapchain_surface_lost(); return; }
    VK_CHECK(cr);
#else
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
#endif
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    uint32_t count = caps.minImageCount + 1;
    { extern bool motion_framegen_on(void); if (motion_framegen_on()) count++; }  // (frame generation holds two window images per game frame)
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;

    VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkCompositeAlphaFlagBitsKHR compositeAlphaFlags[4] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    for (int i = 0; i < 4; i++) {
        if (caps.supportedCompositeAlpha & compositeAlphaFlags[i]) {
            compositeAlpha = compositeAlphaFlags[i];
            break;
        }
    }

    // preTransform: currentTransform would promise images already turned for the panel (ROTATE_90 on a phone whose
    // natural orientation is portrait, held in landscape) - we draw upright, so the picture came out sideways (Red Magic,
    // IDENTITY: the compositor turns it. (Desktop surfaces report IDENTITY anyway.)
    VkSurfaceTransformFlagBitsKHR pre = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                                            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    g_sc_compositor_rotates = pre != caps.currentTransform;
    if (g_sc_compositor_rotates) LOG("[vk] surface transform %#x: presenting upright (IDENTITY), the compositor rotates\n", (unsigned)caps.currentTransform);
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = pre,
        .compositeAlpha = compositeAlpha, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VkSwapchainKHR next = VK_NULL_HANDLE;
    VkResult result = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &next);
    // A fullscreen transition can invalidate the surface between querying it and creating the swapchain.
    // Passing oldSwapchain retires it even when creation fails, so retry with a fresh chain next frame.
#ifdef __ANDROID__
    if (surface_lost_now(result)) surface_lost = true;  // (made again at the next frame)
#endif
    if (result != VK_SUCCESS && result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_ERROR_INITIALIZATION_FAILED && !surface_lost_now(result))
        VK_CHECK(result);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    g_vk.swapchain = result == VK_SUCCESS ? next : VK_NULL_HANDLE;
    g_vk.sc_count = 0;
    if (result != VK_SUCCESS) {
        LOG("[vk] surface changing (%d); retrying swapchain next frame\n", result);
        return;
    }
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
}

static void recreate_swapchain(void) {
    vkDeviceWaitIdle(g_vk.dev);
    create_swapchain();
}

#ifdef __ANDROID__
static bool android_surface_ready(void) {  // false: no window to draw into now
    void *aw = android_window();
    if (!aw) { surface_lost = true; return false; }
    if (aw == surface_aw && !surface_lost) return true;
    vkDeviceWaitIdle(g_vk.dev);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    g_vk.sc_count = 0;
    if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, NULL);
    g_vk.swapchain = VK_NULL_HANDLE;
    if (g_vk.surface) vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);
    g_vk.surface = VK_NULL_HANDLE;
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) {
        LOG("[vk] window surface not made again yet: %s\n", SDL_GetError());
        return false;  // (surface_lost stays set: tried again next frame)
    }
    surface_aw = aw;
    surface_lost = false;
    LOG("[vk] window surface made again (the app came back from the background)\n");
    create_swapchain();
    return g_vk.swapchain != VK_NULL_HANDLE;
}
#endif

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 3
static VkSemaphore acquire_sem[FRAMES], done_sem[8];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok; } Frame;
static Frame cur_frame;
void rt_start_step(const char *step);  // (main.c: runtime/startnote.h)
static VkCommandBuffer window_cb;  // the command buffer with the window image's rendering open (NULL: none)
bool vk_window_rendering(VkCommandBuffer cb) { return window_cb && cb == window_cb; }

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
    window_cb = VK_NULL_HANDLE;
#ifdef SKY_XR
    if (g_xr_on) {  // a window image from our ring: no surface, nothing to acquire; the headset's frame loop paces itself
        if (!xr_frame_begin()) return false;
        slot = (slot + 1) % FRAMES;
        vk_wait_seq(slot_seq[slot]);
        cur_frame.image = (uint32_t)slot;
        cur_frame.acquired = VK_NULL_HANDLE;
        slot_seq[slot] = vk_pending_seq();
        goto begin_rendering;
    }
#endif
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
#ifdef __ANDROID__
    if (!android_surface_ready()) return false;
#endif
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !g_sc_compositor_rotates)) {
        recreate_swapchain();
        if (!g_vk.swapchain) return false;
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
#ifdef __ANDROID__
    if (r == VK_ERROR_SURFACE_LOST_KHR) { surface_lost = true; return false; }  // (made again at the next frame)
#endif
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[vk] acquire failed: %d\n", r); return false; }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    dlss_frame_begin();  // (DLSS: Streamline's frame token + Reflex markers; nothing unless dlss is on)
#ifdef SKY_XR
begin_rendering:;
#endif
    VkCommandBuffer cb = vk_cmd();
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "device.c:914");
    window_cb = cb;
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    return true;
}

// The window image's rendering is open from vk_frame_begin to vk_frame_end. Anything that is not a draw into it (a pass of its own, a copy, a blit, a clear, a
// resolve, their barriers) is recorded between these two: `bool open = vk_frame_suspend(); ...; if (open) vk_frame_resume();`. The first ends the rendering if one
// is open, the second begins it again keeping what was drawn.
bool vk_frame_suspend(void) {
    if (!window_cb) return false;  // (no window image's rendering open: nothing to end, and nothing to begin again)
    vkCmdEndRendering(window_cb);
    window_cb = VK_NULL_HANDLE;
    return true;
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "device.c:936");
    window_cb = cb;
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image_at(VkCommandBuffer cb, VkSpan *out, uint64_t skip) {   // skip: bytes into the (single, shared) readback buffer
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4 + skip);
    out->off += skip, out->ptr = (uint8_t *)out->ptr + skip;
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}
static void save_window_image(VkCommandBuffer cb, VkSpan *out) { save_window_image_at(cb, out, 0); }

#ifdef SKY_XR
_Static_assert(XR_WINDOW_IMAGES >= FRAMES, "a window image per frame in flight");
// The window image (rendering ended, COLOR_ATTACHMENT_OPTIMAL) into this frame's OpenXR swapchain image: a raw copy between the
// UNORM image and the sRGB swapchain's twin (the bytes are already gamma-encoded). No image to copy into: the frame is dropped.
static bool g_mv_eye0_copied;
static bool g_mv_eye0_pending;  // multiview: eye 0's image was copied; its release waits for the frame's one submission
extern bool vk_hudpanel_kept(uint64_t frame);
uint64_t renderer_present_count(void);
static bool sbs_xr_hud(void);   // (stereo mode: the HUD may go to the quad layer)
static VkExtent2D g_xr_used;   // the part of the window image this present uses (Quest stereo: an eye frame is drawn at the eye size, a flat frame at the whole, larger screen image)
static bool g_xr_copy_skip;  // stereo: a re-presented old image (backend_represent) is not an eye image: nothing is copied
static int g_xr_eye = -1;    // the channel of this present: -1 the virtual screen, 0 / 1 the eye the frame was drawn for
// The start screen (runtime/ui/launcher.mm) on the headset, called before vk_frame_begin: its frame is the whole window image, shown on the flat virtual screen. Without
// this the launcher's copy had a 0 x 0 extent (only the game's present set g_xr_used) and, in stereo, the screen quad was not submitted at all (flat_now starts false).
bool vk_xr_screen_frame(uint32_t *w, uint32_t *h) {
    if (!g_xr_on) return false;
    extern void xr_stereo_set_flat(bool flat);
    g_xr_eye = -1, g_xr_copy_skip = false, g_xr_used = g_vk.sc_extent;
    g_mv_eye0_pending = false;
    xr_frame_select(-1);
    xr_stereo_set_flat(true);
    *w = g_vk.sc_extent.width, *h = g_vk.sc_extent.height;
    return true;
}
static bool xr_present_copy(VkCommandBuffer cb) {
    XrCopyTarget t;
    if (g_xr_copy_skip) return false;
    xr_frame_select(g_xr_eye);
    if (!xr_frame_target(&t)) return false;
    VkImage src = g_vk.sc_images[cur_frame.image];
    image_barrier(cb, src, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {t.w < g_xr_used.width ? t.w : g_xr_used.width, t.h < g_xr_used.height ? t.h : g_xr_used.height, 1}};
    vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    if (xrwarp_wanted() && g_mv_stereo && g_xr_eye >= 0) {   // the depth reprojection's capture set (xrwarp.c)
        extern TexBackend *vk_mv_scene_depth(void);
        TexBackend *wd = vk_mv_scene_depth();
        xrwarp_capture_color(cb, g_xr_eye, src, rg.extent.width, rg.extent.height, wd ? wd->width : 0, wd ? wd->height : 0);   // (the eye image is the top-left t.w x t.h of the window image: the window is the bigger screen size)
    }
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);  // (what the compositor expects)
    if (g_mv_eye0_pending) image_barrier(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);  // (the window image is drawn again for eye 1)
    return true;
}
static bool xr_present_hud(VkCommandBuffer cb);   // (defined below the stereo state)
static bool xr_present_card(VkCommandBuffer cb);
// multiview + Quest: the window image holds eye 0 now; copy it into eye 0's swapchain image, then draw it again for eye 1 (vk_frame_end copies that one)
// Depth layer (XR_KHR_composition_layer_depth): the scene depth's layer for this eye into the eye's depth swapchain image (xr.c xr_depth_*)
static bool g_mv_depth_pending[2];
static void depth_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkImageAspectFlags asp) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img, .subresourceRange = {asp, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}
static void xr_mv_depth_copy(VkCommandBuffer cb, int eye) {
    extern TexBackend *vk_mv_scene_depth(void);
    extern void vk_full_barrier(VkCommandBuffer cb);
    TexBackend *d = vk_mv_scene_depth();
    if (!d || !d->image || !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || d->samples != 1) return;
    if (!xr_depth_prepare((int64_t)d->format)) return;
    XrCopyTarget t;
    if (!xr_depth_target(eye, &t)) return;
    vk_full_barrier(cb);
    int64_t xf = xr_depth_format();
    VkImageAspectFlags dasp = xf == 130 || xf == 129 || xf == 128 ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_DEPTH_BIT;
    depth_barrier(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dasp);
    uint32_t layer = d->stereo && eye ? (uint32_t)g_mv_right_layer : 0;
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1}, .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                      .extent = {t.w < d->width ? t.w : d->width, t.h < d->height ? t.h : d->height, 1}};
    vkCmdCopyImage(cb, d->image, VK_IMAGE_LAYOUT_GENERAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    depth_barrier(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, dasp);
    g_mv_depth_pending[eye] = true;
}
static void xr_warp_depth(VkCommandBuffer cb, int eye) {   // (xrwarp.c) the scene depth's layer of this eye into the capture set
    extern TexBackend *vk_mv_scene_depth(void);
    TexBackend *d = vk_mv_scene_depth();
    if (!xrwarp_wanted() || !d || !d->image || !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || d->samples != 1) return;
    xrwarp_capture_depth(cb, eye, d->image, d->width, d->height, d->stereo && eye ? (uint32_t)g_mv_right_layer : 0);
}
static void xr_mv_depth_release(void) {   // after the frame's submission
    for (int e = 0; e < 2; e++)
        if (g_mv_depth_pending[e]) { g_mv_depth_pending[e] = false; xr_depth_release(e, 10000.0f, 0.01f); }   // (depth = 1 / distance in game units, 100 units a metre: 1 -> 0.01 m, 0 -> infinity)
}
// Eye check (LARECOMP_SSHD_XR_EYEDUMP=<dir>[:<present>[,<present>...]]): both eye images of one multiview frame per listed present (the window image before it is copied into each eye's
// swapchain image, i.e. exactly what the compositor gets), <dir>/eye0_<present>.png / eye1_<present>.png (BMP data on Android, .bmp names), plus a log line with
// each eye's submitted pose / field and E.
#if defined(__ANDROID__)
#define EYEDUMP_EXT "bmp"
#else
#define EYEDUMP_EXT "png"
#endif
static VkSpan g_eyedump_e0;
static char g_eyedump_dir[240];
static bool g_eyedump_have;
static long g_eyedump_at;   // the listed present this dump is for (part of the file names)
static bool eyedump_due(uint64_t frame, char *dir, size_t n) {
    static const char *e, *list;   // list: the next present still to dump (after the folder's last ':'), comma separated
    static bool init, done;
    if (!init) {
        init = true;
        e = getenv("LARECOMP_SSHD_XR_EYEDUMP");
        if (e && *e) { const char *c = strrchr(e, ':'); list = c && c > e + 2 ? c + 1 : NULL; }
    }
    if (!e || !*e || done) return false;
    long at = list ? atol(list) : 0;
    if ((long)frame < at) return false;
    const char *c = strrchr(e, ':');
    size_t len = c && c > e + 2 ? (size_t)(c - e) : strlen(e);
    if (len >= n) return false;
    memcpy(dir, e, len), dir[len] = 0;
    g_eyedump_at = at;
    const char *next = list ? strchr(list, ',') : NULL;
    if (next) list = next + 1;
    else done = true;
    return true;
}
static void eyedump_save(const char *path, const uint8_t *px0, uint32_t w, uint32_t h) {
    bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    memcpy(px, px0, (size_t)w * h * 4);
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) { if (bgr) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; } px[i * 4 + 3] = 255; }
    vk_save_png(path, px, w, h);
    free(px);
}
static void xr_mv_eye0_done(bool dump) {
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    window_cb = VK_NULL_HANDLE;
    if (dump) { save_window_image_at(cb, &g_eyedump_e0, 8u << 20); g_eyedump_have = true; }   // (the shared readback buffer: eye 1's shot lands at 0)
    g_xr_eye = 0;
    g_mv_eye0_pending = true;
    g_mv_eye0_copied = xr_present_copy(cb);
    g_mv_eye0_pending = false;
    if (g_mv_eye0_copied) { xr_mv_depth_copy(cb, 0); xr_warp_depth(cb, 0); }
    vk_frame_resume();
}
#endif

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    window_cb = VK_NULL_HANDLE;
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    uint64_t seq;
#ifdef SKY_XR
    if (g_xr_on) {  // the finished window image into the headset's swapchain image, one submission, then the image is released
        bool eye0 = g_mv_eye0_copied;
        g_mv_eye0_copied = false;
        g_mv_eye0_pending = false;
        bool copied = xr_present_copy(cb);
        if (copied && g_mv_stereo && g_xr_eye == 1) { xr_mv_depth_copy(cb, 1); xr_warp_depth(cb, 1); }
        bool hud_copied = copied && sbs_xr_hud() && xr_present_hud(cb);   // (the HUD panel's quad layer)
        bool card_copied = copied && g_xr_eye >= 0 && xr_present_card(cb);   // (the VR menu's card: the window image is free again, it was just copied out)
        // Application SpaceWarp (exec_motion.inc): the frame's motion vector and depth images, drawn before the submission and released with the eye images
        extern bool vk_appsw_frame(VkCommandBuffer cb, bool pair, bool *skip);
        bool sw_pair = eye0 && copied && g_mv_stereo && g_xr_eye == 1, sw_skip = false;
        bool sw_drawn = vk_appsw_frame(cb, sw_pair, &sw_skip);
        seq = vk_pending_seq();
        vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        xr_pub_begin();   // (the frame thread sees all of this frame's images or none)
        if (sw_drawn) xr_sw_release(10000.0f, 0.01f, sw_skip);   // (depth = 1 / distance in game units, 100 units a metre: 1 -> 0.01 m, 0 -> far away)
        xr_mv_depth_release();
        if (copied && g_mv_stereo && g_xr_eye == 1 && xrwarp_ready()) { XrEyeMeta a, b; if (xr_stereo_meta_eye(0, &a) && xr_stereo_meta_eye(1, &b)) xrwarp_commit(&a, &b); }
        if (hud_copied) xr_hud_release();
        else if (copied && !(sbs_xr_hud() && vk_hudpanel_kept(renderer_present_count()))) xr_hud_none();
        if (card_copied) xr_card_release();
        else xr_card_none();
        if (eye0) {  // multiview: eye 0's image (copied before the second draw) is released after the same submission
            XrEyeMeta m0;
            xr_frame_select(0);
            xr_frame_end_eye(xr_stereo_meta_eye(0, &m0) ? &m0 : NULL);
            xr_frame_select(g_xr_eye);
        }
        if (copied) {
            XrEyeMeta m;
            bool have = g_xr_eye >= 0 && (g_mv_stereo ? xr_stereo_meta_eye(g_xr_eye, &m) : xr_stereo_meta(&m));
            xr_frame_end_eye(have ? &m : NULL);
        }
        xr_pub_end(sw_pair);
    } else
#endif
    {
    // frame generation (runtime/nvn/vulkan/motion.c, fsr3.cpp; frame_generation = fsr3): the finished window image is copied, the in-between image
    // is made from the last two, and presented FIRST on a second window image; the real frame follows on the next vsync.
    VkSemaphore fg_done = VK_NULL_HANDLE;
    uint32_t fg_img = 0;
    bool fg_present = false;
    {
        extern bool motion_fg_wanted(void);
        extern VkImage motion_fg_run(VkCommandBuffer cb, VkImage win, VkFormat win_fmt, uint32_t w, uint32_t h);
        extern void vk_submit_more(VkSemaphore wait, VkSemaphore signal);
        if (!shot_path && motion_fg_wanted()) {
            VkImage win = g_vk.sc_images[cur_frame.image];
            image_barrier(cb, win, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImage gen = motion_fg_run(cb, win, g_vk.sc_format, g_vk.sc_extent.width, g_vk.sc_extent.height);
            image_barrier(cb, win, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            if (gen) {
                static VkSemaphore fg_acq[FRAMES];
                if (!fg_acq[slot]) fg_acq[slot] = binary_semaphore();
                VkResult ar = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, fg_acq[slot], VK_NULL_HANDLE, &fg_img);
                if (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR) {
                    VkImage dst = g_vk.sc_images[fg_img];
                    image_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                      .extent = {g_vk.sc_extent.width, g_vk.sc_extent.height, 1}};
                    vkCmdCopyImage(cb, gen, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
                    image_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
                    if (!done_sem[fg_img]) done_sem[fg_img] = binary_semaphore();
                    fg_done = done_sem[fg_img];
                    vk_submit_more(fg_acq[slot], fg_done);
                    fg_present = true;
                }
            }
        }
    }
    if (!shot_path && dlss_fg_swapchain()) { extern void motion_dlss_fg(VkCommandBuffer cb); motion_dlss_fg(cb); }  // (DLSS frame generation: tag this frame's inputs)
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
    if (fg_present) {  // the in-between image first (presentation order = call order)
        VkPresentInfoKHR pg = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &fg_done,
                               .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &fg_img};
        vkQueuePresentKHR(g_vk.queue, &pg);
    }
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    // (SUBOPTIMAL is what Android says for every frame while the compositor turns our upright images: not a reason to
    // rebuild - doing so each frame cut the Red Magic from 60 to 26 fps)
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !g_sc_compositor_rotates)) recreate_swapchain();
#ifdef __ANDROID__
    else if (r == VK_ERROR_SURFACE_LOST_KHR) surface_lost = true;
#endif
    }
    cur_frame.ok = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        vk_save_png(shot_path, px, w, h);
    }
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
#if defined(__ANDROID__)
    if (!s || !SDL_SaveBMP(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
#else
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
#endif
    SDL_DestroySurface(s);
    chmod(path, 0666);   // (the adb shell user pulls test shots)
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
extern void vk_present_vignette(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float strength);
extern float xr_fp_vignette(void);
extern void vk_present_dim(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float alpha);   // (exec.c: a uniform black veil)
extern void vk_world_snapshot(NvnTexture *t, int slot, uint64_t frame);   // (exec.c: the last 3D world frame kept as the menu backdrop, xr_view.h)
extern TexBackend *vk_world_snapshot_tex(int slot);
extern void vk_set_overlay_pic(TexBackend *b);
static NvnTexture *g_last_presented;   // (defined below)
extern void vk_present_tint(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8], float k);
extern void vk_present_ring(VkCommandBuffer cb, float cx, float cy, float hsx, float hsy, const float pv[8], float alpha);   // (exec.c: the lock-on brackets)
#include "../../xr/xr_lock.h"
#include "../../xr/xr_comfort.h"
// The lock-on feedback of xr_lock.h over one eye's rectangle r (window pixels): the soft vignette (a first-person one counts too: the stronger wins) and the bracket ring on the target at its depth.
static void lock_overlay(VkCommandBuffer cb, int eye, const double r[4], const float pv[8], float eye_x, bool fp_vignette_drawn) {
    vk_set_overlay_pic(g_last_presented ? vk_tex(g_last_presented, true) : NULL);   // (a descriptor source when there is no HUD panel image: exec.c)
    float lv = xr_lock_vignette();   // (a blue edge tint, not the black comfort vignette: it has to look different from it)
    (void)fp_vignette_drawn;
    if (lv > 0.001f) vk_present_tint(cb, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv, lv);
    float f[4], u, v, rad, al;
    xr_comfort_image_field(eye, f);
    bool mk = xr_lock_marker(f, eye_x, &u, &v, &rad, &al);
    { static uint64_t last; extern uint64_t renderer_present_count(void); uint64_t n = renderer_present_count();   // (LARECOMP_SSHD_LOCKON_LOG: what is drawn, once a second)
      static int lg = -1; if (lg < 0) lg = getenv("LARECOMP_SSHD_LOCKON_LOG") != NULL;
      if (lg && (mk || lv > 0.001f) && n > last + 60) { last = n; LOG("[xr_lock] draw eye %d: tint %.2f marker %d at u %.3f v %.3f radius %.3f alpha %.2f in rect %.0f %.0f %.0f x %.0f (field %.2f %.2f %.2f %.2f, eye_x %.2f)\n", eye, (double)lv, mk, (double)u, (double)v, (double)rad, (double)al, r[0], r[1], r[2], r[3], (double)f[0], (double)f[1], (double)f[2], (double)f[3], (double)eye_x); } }
    static int ring_off = -1; if (ring_off < 0) ring_off = getenv("LARECOMP_SSHD_LOCKON_RING") && !atoi(getenv("LARECOMP_SSHD_LOCKON_RING"));   // (test: LARECOMP_SSHD_LOCKON_RING=0 draws no brackets)
    if (mk && al > 0.01f && !ring_off) vk_present_ring(cb, (float)(r[0] + u * r[2]), (float)(r[1] + v * r[3]), (float)(rad * (f[2] + f[3]) / (f[0] + f[1]) * r[2]), (float)(rad * r[3]), pv, al);   // (square in view angle: the window image is stretched to the eye field)
    {   // the hand's aim reticle (xr_aim.c): a small ring on the aim point, at its depth
        extern bool xr_aim_reticle(const float field[4], float eye_x, float *u, float *v, float *radius, float *alpha);
        float au, av, arad, aal;
        if (xr_aim_reticle(f, eye_x, &au, &av, &arad, &aal)) vk_present_ring(cb, (float)(r[0] + au * r[2]), (float)(r[1] + av * r[3]), (float)(arad * (f[2] + f[3]) / (f[0] + f[1]) * r[2]), (float)(arad * r[3]), pv, aal);
    }
}
extern void vk_present_hud(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8]);  // (exec.c: the HUD panel image over the picture)
extern void vk_hudpanel_frame_end(uint64_t frame);
extern bool vk_hudpanel_ready(uint64_t frame);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

// (render thread: the game thread and the render thread each count the presents they have done: a queued frame is drawn with the
// count the game thread had when it queued it, and code on either side that works "once per present" keeps working)
static struct { uint64_t frames, total, counter; } g_fc[2];
#define frames (g_fc[rthr_side()].frames)
#define total_frames (g_fc[rthr_side()].total)
#define g_frame_counter (g_fc[rthr_side()].counter)
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

const float *vk_shot_crop(void) { return g_shot_crop; }

static int g_window_crop[4];
void backend_set_window_crop(const int crop[4]) {
    if (crop) memcpy(g_window_crop, crop, sizeof g_window_crop);
}

void backend_present(NvnTexture *t);
static bool sbs_representing;  // backend_represent: an old image again - no eye change, nothing stored (sbs below)
void backend_represent(void) {
    rthr_pause();  // (the game thread presents by itself here: everything queued first, then as without the render thread)
    sbs_representing = true;
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
    sbs_representing = false;
    if (rthr_on()) g_fc[0] = g_fc[1];
    rthr_resume();
}

// sshd-quest VR, side-by-side stereo preview on a monitor (LARECOMP_SSHD_SBS=1; game units between the eyes:
// LARECOMP_SSHD_IPD, default 6.4 = 6.4 cm). One game frame per eye, as in the sister project's two-pass stereo: even frames render the
// left eye, odd frames the right eye; every present shows the newest image of each eye in its half, 16:9
// letterboxed (presenting every frame keeps the game's vsync pacing). Best with the 120 fps mode
// (60 pairs a second). The eye of the next frame is set after each present (runtime/xr/xr_eye.c: P * E).
#include "../../xr/xr_eye.h"
#include "../../xr/xr_stream.h"
#include "../../xr/xr_view.h"
#include "../../xr/xr_head.h"
#include "../../xr/xr_hudpanel.h"
#include "../../xr/xr_comfort.h"
static int sbs_on = -1;
static float sbs_ipd = 6.4f;
static NvnTexture *sbs_tex[2];  // the newest image of each eye (the game's window textures rotate: both stay intact)
// the eye the frame now being built is drawn with (set after each real present). (render thread: a shared pair, the game thread sets it for its next frame)
static struct { int cur_eye; } g_sbs_sh[2];
RTHR_SHARE_CTOR(g_sbs_sh, false)
#define sbs_cur_eye (g_sbs_sh[rthr_side()].cur_eye)
static bool sbs_xr;              // Quest stereo mode (LARECOMP_SSHD_XR_MODE=stereo): the eyes go to the headset's eye swapchains, not side by side
static bool xr_hud_inset_mode(void) { static int m = -1; if (m < 0) { const char *e = getenv("LARECOMP_SSHD_XR_HUDMODE"); m = !(e && !strcmp(e, "quad")); } return m; }
#ifdef SKY_XR
extern bool vk_hudpanel_ready(uint64_t frame);
extern void vk_full_barrier(VkCommandBuffer cb);
// Quest: the HUD panel as an INSET drawn into both eye images inside the comfort box (default), or as an OpenXR quad layer (LARECOMP_SSHD_XR_HUDMODE=quad: its HUD image was seen in one eye only on the
// Quest 3S, and the compositor path needs a second swapchain; the inset is the same code the PC preview shows).
static bool sbs_xr_hud(void) { return sbs_xr && (!xr_hud_inset_mode() || xr_hudpanel_frame_text()); }
// The HUD panel's image (xr_hudpanel.h) into the HUD quad layer's swapchain image (xr.c xr_hud_*): a raw copy (rows flipped through a scratch image when the renderer's origin is lower-left). False: this frame has no HUD image to show (the quad goes away).
// The VR menu on its own transparent image (runtime/ui/menu.mm menu_render_card): after this frame's eye image was copied out, the window image is cleared to transparent and
// the menu's ImGui draw data is the only thing drawn into it, then it is copied into the card quad layer's swapchain (xr.c xr_card_*). The live world is untouched.
extern bool xr_view_menu_card(void);
extern void menu_render_card(void *cmd, uint32_t w, uint32_t h);
static bool xr_present_card(VkCommandBuffer cb) {
    if (!xr_view_menu_card()) return false;
    VkExtent2D e = g_vk.sc_extent;
    XrCopyTarget t;
    if (!xr_card_target(e.width, e.height, &t)) return false;
    VkImage img = g_vk.sc_images[cur_frame.image];
    image_barrier(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 0}}}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, e}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "device.c:1335");
    VkViewport vp = {0, 0, (float)e.width, (float)e.height, 0, 1};
    VkRect2D sc = {{0, 0}, e};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    menu_render_card((void *)cb, e.width, e.height);
    vkCmdEndRendering(cb);
    image_barrier(cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {t.w < e.width ? t.w : e.width, t.h < e.height ? t.h : e.height, 1}};
    vkCmdCopyImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    return true;
}
static bool xr_present_hud(VkCommandBuffer cb) {
    XrHudImage hi;
    if (!xr_hudpanel_enabled() || !vk_hudpanel_ready(total_frames) || !xr_hud_image(&hi)) return false;
    { static int nocopy = -1; if (nocopy < 0) nocopy = getenv("LARECOMP_SSHD_XR_HUD_NOCOPY") != NULL; if (nocopy) return false; }   // (test: the redirect runs, nothing is copied)
    if (hi.vk_format != 37 && hi.vk_format != 43) {   // RGBA8 UNORM / SRGB only
        static bool said;
        if (!said) said = true, LOG("[hudquad] HUD image format %d is not RGBA8: no quad\n", hi.vk_format);
        return false;
    }
    XrCopyTarget t;
    if (!xr_hud_target(hi.width, hi.height, &t)) return false;
    vk_full_barrier(cb);
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImage src = (VkImage)(uintptr_t)hi.vk_image;
    if (!hi.origin_lower_left) {
        VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {hi.width, hi.height, 1}};
        vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    } else {   // rows flipped: one blit UNORM -> UNORM into a scratch image (no colour conversion), then the raw copy into the (sRGB) swapchain image.
               // (A row-by-row copy of 720 regions stalled the Adreno driver for seconds and ate memory.)
        static VkImage tmp;
        static VmaAllocation tmp_mem;
        static uint32_t tmp_w, tmp_h;
        if (!tmp || tmp_w != hi.width || tmp_h != hi.height) {
            if (tmp) vkDeviceWaitIdle(g_vk.dev), vmaDestroyImage(g_vk.vma, tmp, tmp_mem), tmp = VK_NULL_HANDLE;
            VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                     .extent = {hi.width, hi.height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                     .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
            VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
            VK_CHECK(vmaCreateImage(g_vk.vma, &ici, &aci, &tmp, &tmp_mem, NULL));
            tmp_w = hi.width, tmp_h = hi.height;
        }
        image_barrier(cb, tmp, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, (int32_t)hi.height, 0}, {(int32_t)hi.width, 0, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)hi.width, (int32_t)hi.height, 1}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        image_barrier(cb, tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {hi.width, hi.height, 1}};
        vkCmdCopyImage(cb, tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    }
    image_barrier(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    return true;
}
#endif
static void sbs_set_eye(uint64_t next_frame) {
#ifdef SKY_XR
    if (sbs_xr && g_mv_stereo) { sbs_cur_eye = xr_stereo_next_pair(next_frame); return; }   // multiview: both eyes of one frame (-1: the flat view)
    if (sbs_xr) { sbs_cur_eye = xr_stereo_next(next_frame); return; }   // (-1: the flat view, the virtual screen)
#endif
    if (g_mv_stereo) {  // multiview: ONE game frame draws both eyes (left at +ipd/2 in E's translation, right at -ipd/2), one head pose for the pair
        float el[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, er[16];
        memcpy(er, el, sizeof er);
        el[3] = sbs_ipd / 2, er[3] = -sbs_ipd / 2;
        xr_stream_eye(0, el);
        xr_stream_eye(1, er);
        {   // LARECOMP_SSHD_HEAD_SEQ's roll (test): the eyes turn about their view axis, as with a tilted headset
            extern float xr_head_test_roll(void);
            float r = xr_head_test_roll();
            if (r != 0.0f && !xr_stream_wanted() && !xr_view_screen_mode()) {
                float c = cosf(r), sn = sinf(r), *m[2] = {el, er};
                for (int k = 0; k < 2; k++)
                    for (int j = 0; j < 4; j++) { float a = m[k][j], b = m[k][4 + j]; m[k][j] = c * a - sn * b, m[k][4 + j] = sn * a + c * b; }
            }
        }
        if (xr_stream_wanted()) {   // the stream host sizes the field by what the headset tells, each eye image fitted to its own (xr_stream_win.c)
            float f[2][4];
            if (xr_stream_fit(!xr_view_screen_mode(), f)) xr_eye_set_pair_fit(el, er, f);
            else xr_eye_set_pair(el, er);
        }
        else if (xr_view_screen_mode()) {   // the flat screen (menu, map, title, cutscene, loading): both eyes alike, no head turn, the game camera's own field
            el[3] = er[3] = 0;
            xr_head_set(false, 0, 0);
            xr_comfort_preview_pair(el, er, true);
        } else xr_comfort_preview_pair(el, er, false);   // play: the game camera widened to the headset's field, each eye image fitted to it (xr_comfort.h)
        sbs_cur_eye = 0;
        return;
    }
    float e[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    sbs_cur_eye = (int)(next_frame & 1);
    e[3] = sbs_cur_eye ? -sbs_ipd / 2 : sbs_ipd / 2;  // E = T(-eye offset): left eye at -ipd/2, right at +ipd/2
    if (xr_view_screen_mode()) {  // menu / cutscene / title / loading (runtime/xr/xr_view.c): the flat screen, both eyes alike, no head turn
        e[3] = 0;
        xr_head_set(false, 0, 0);
        xr_eye_set(e);
        return;
    }
    xr_stream_eye(next_frame, e);  // (LARECOMP_SSHD_STREAM=host: a connected headset's head pose, runtime/xr/xr_stream_win.c)
    xr_eye_set(e);
}
// -1: no stereo; else the eye of the frame being built (runtime/frame_rate.c: the right eye draws the same moment)
bool vk_stereo_on(void) { return sbs_on > 0; }  // (any stereo: the headset, the stream, the side-by-side preview)
int vk_stereo_eye(void) { return sbs_on > 0 && !g_mv_stereo ? sbs_cur_eye : -1; }  // (multiview: no alternating eyes, no frozen right-eye world)

// ---- test hooks for A/B comparisons inside ONE run (same scene, same camera): frame-timed phases, all off unless the env is set
//   LARECOMP_SSHD_TAA_AT="15400:0,16000:1"     temporal AA (upscaler = fsr3 / dlss) off / on from that present on (motion.c g_vrq_taa_off)
//   LARECOMP_SSAA_AT="15400:1,16300:2"          supersampling factor from that present on (quality.c g_vrq_ssaa)
//   LARECOMP_SSHD_RES_AT="600:0.667,1200:1"   render factor of the window image from that present on (xr_view.c xr_view_res_scale); LARECOMP_UPSCALER_AT="600:bilinear,900:fsr1,1200:nis"
//   LARECOMP_AA_AT="15400:off,15700:smaa"       spatial AA of the post chain (off | smaa | fxaa) from that present on
//   LARECOMP_WINDOW_SHOTS="15650,15950" + LARECOMP_WINDOW_SHOTS_DIR=<dir>   window screenshots <dir>/win_<present>.png
#define MKDIR_1(p) mkdir((p), 0755)
extern int g_vrq_taa_off;
extern float g_vrq_ssaa;
static const char *vrq_next(const char *p, long *at, char *val, size_t n) {   // "frame:value,frame:value": the next pair, NULL at the end
    if (!p || !*p) return NULL;
    char *e;
    *at = strtol(p, &e, 10);
    if (*e != ':') return NULL;
    e++;
    size_t i = 0;
    while (*e && *e != ',' && i + 1 < n) val[i++] = *e++;
    val[i] = 0;
    return *e == ',' ? e + 1 : e;
}
static void vrq_phases(uint64_t frame) {
    static int init;
    static const char *taa, *ssaa, *aa, *shots, *shots_dir, *resat, *upat;
    if (!init) {
        init = 1;
        taa = getenv("LARECOMP_SSHD_TAA_AT"), ssaa = getenv("LARECOMP_SSAA_AT"), aa = getenv("LARECOMP_AA_AT");
        resat = getenv("LARECOMP_SSHD_RES_AT"), upat = getenv("LARECOMP_UPSCALER_AT");
        shots = getenv("LARECOMP_WINDOW_SHOTS"), shots_dir = getenv("LARECOMP_WINDOW_SHOTS_DIR");
        if (shots && shots_dir) { char d[512]; snprintf(d, sizeof d, "%s", shots_dir); for (char *q = d + 1; *q; q++) if (*q == '/' || *q == '\\') { char c = *q; *q = 0; MKDIR_1(d); *q = c; } MKDIR_1(d); }
    }
    long at;
    char v[32];
    for (const char *p = taa; (p = vrq_next(p, &at, v, sizeof v));) if (at == (long)frame) { g_vrq_taa_off = atoi(v) == 0; LOG("[vrq] present %llu: temporal AA %s\n", (unsigned long long)frame, g_vrq_taa_off ? "OFF" : "on"); }
    for (const char *p = ssaa; (p = vrq_next(p, &at, v, sizeof v));) if (at == (long)frame) { g_vrq_ssaa = (float)atof(v); LOG("[vrq] present %llu: supersampling x%.2f\n", (unsigned long long)frame, g_vrq_ssaa); }
    for (const char *p = aa; (p = vrq_next(p, &at, v, sizeof v));) if (at == (long)frame) {
        g_settings.antialias = !strcmp(v, "off") ? AA_OFF : !strcmp(v, "fxaa") ? AA_FXAA : AA_SMAA;
        LOG("[vrq] present %llu: spatial AA %s\n", (unsigned long long)frame, v);
    }
    for (const char *p = resat; (p = vrq_next(p, &at, v, sizeof v));) if (at == (long)frame) {
        extern float g_xr_res_at;
        g_xr_res_at = (float)atof(v);
        LOG("[vrq] present %llu: eye render factor x%.3f of the window\n", (unsigned long long)frame, (double)g_xr_res_at);
    }
    for (const char *p = upat; (p = vrq_next(p, &at, v, sizeof v));) if (at == (long)frame) {
        g_settings.upscaler = !strcmp(v, "bilinear") ? UPSCALE_BILINEAR : !strcmp(v, "nis") ? UPSCALE_NIS : UPSCALE_FSR1;
        LOG("[vrq] present %llu: upscaler %s\n", (unsigned long long)frame, v);
    }
    if (shots && shots_dir) for (const char *p = shots; *p;) {
        char *e;
        long f = strtol(p, &e, 10);
        if (e == p) break;
        if (f == (long)frame) {
            extern char g_window_shot_request[256];
            snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/win_%05ld.png", shots_dir, f);
            LOG("[vrq] window shot %s\n", g_window_shot_request);
        }
        p = *e == ',' ? e + 1 : e;
    }
}

// ---- the side-by-side preview's composition (sshd-quest VR, xr_comfort.h). Each eye gets a rectangle of the window half with the SHAPE OF ITS FIELD (the eye image
// covers the headset's own field when the game is drawn wide: aspect about 0.93 for a Quest 3, 16:9 when not). 3D play fills it; the flat screen (menus, map,
// title, cutscenes), the HUD panel and our overlays are sized by angle inside it (xr_comfort_rect), never edge to edge.
extern void vk_present_backing(VkCommandBuffer cb, TexBackend *pic, float vx, float vy, float vw, float vh, const float pv[8], float alpha);
extern void vk_present_lensmask(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8], float n);
extern void menu_set_vr_rects(const float *rects, int n, float aspect);
extern bool menu_overlay_wanted(void);
extern bool menu_input_captured(void);
extern bool menu_render_stream(void *cmd, uint32_t w, uint32_t h);
extern bool vk_overlay_rt_begin(uint32_t w, uint32_t h);
extern void vk_overlay_rt_end(void);
extern void vk_overlay_inset(TexBackend *dst, int layer, bool flip);
extern void vk_hud_inset(TexBackend *dst, int layer, int hud_layer, float x, float y, float w, float h);
// The software keyboard's dialog is drawn while the game thread re-presents the last image: the stream gets that frame with the dialog on a COPY of the picture (the image itself must stay clean: the
// overlay would pile up on it frame after frame). A copy of the picture's description, made like the HUD panel's image.
static NvnTexture stream_scratch;
static TexBackend *stream_scratch_from(NvnTexture *t) {
    TexBackend *tb = vk_tex(t, true);
    if (!tb || !tb->image) return NULL;
    if (stream_scratch.format && (stream_scratch.width != t->width || stream_scratch.height != t->height || stream_scratch.format != t->format)) {
        backend_texture_destroyed(&stream_scratch);
        memset(&stream_scratch, 0, sizeof stream_scratch);
    }
    if (!stream_scratch.format) {
        stream_scratch = *t;
        stream_scratch.backend = NULL, stream_scratch.pool = NULL, stream_scratch.addr = 0, stream_scratch.pool_offset = 0, stream_scratch.stride = 0;
        stream_scratch.pending_rgba = NULL, stream_scratch.video_uploaded = false;
        stream_scratch.flags &= ~0x10u;
        snprintf(stream_scratch.label, sizeof stream_scratch.label, "stream-scratch");
    }
    TexBackend *sb = vk_tex(&stream_scratch, true);
    if (!sb || !sb->image) return NULL;
    if (tb->stereo && !sb->stereo) { if (vk_make_stereo(&stream_scratch)) sb = vk_tex(&stream_scratch, true); if (!sb || !sb->stereo) return NULL; }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageCopy rg[2];
    uint32_t n = tb->stereo ? 2 : 1;
    for (uint32_t i = 0; i < n; i++) rg[i] = (VkImageCopy){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, i, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, i, 1}, .extent = {tb->width, tb->height, 1}};
    vkCmdCopyImage(cb, tb->image, VK_IMAGE_LAYOUT_GENERAL, sb->image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    vk_full_barrier(cb);
    return sb;
}
static bool g_stream_scratch_sent;   // this present re-presented the last image with our overlay on a copy: that copy goes to the encoder
static bool g_stream_inset;   // this present's HUD went into the stream's eye images (the preview window then does not draw its panel again)
static void sbs_eye_rect(int eye, double dw, double dh, double r[4]) {
    float f[4];
    xr_comfort_image_field(eye, f);
    double asp = (double)(f[0] + f[1]) / (double)(f[2] + f[3]), hw = dw / 2, w = hw, h = w / asp;
    if (h > dh) h = dh, w = h * asp;
    r[0] = eye * hw + (hw - w) / 2, r[1] = (dh - h) / 2, r[2] = w, r[3] = h;
}
// A comfort panel of `kind` inside eye `eye`'s rectangle r, in window pixels; shift_ndc: its parallax (NDC of the eye image, + = right).
static bool sbs_panel_rect(int eye, XrComfortKind kind, const double r[4], float shift_ndc, float out[4]) {
    float f[4], q[4];
    xr_comfort_image_field(eye, f);
    if (!xr_comfort_rect(kind, 16.0f / 9.0f, f, q)) return false;
    out[0] = (float)(r[0] + q[0] * r[2]) + shift_ndc * (float)r[2] / 2, out[1] = (float)(r[1] + q[1] * r[3]), out[2] = (float)(q[2] * r[2]), out[3] = (float)(q[3] * r[3]);
    return true;
}
static float sbs_overlay_rects[2][4];
static int sbs_overlay_n;
static void sbs_compose(VkCommandBuffer cb, TexBackend *b, double dw, double dh, const float pv[8], bool mv) {
    bool screen = xr_view_screen_mode();
    float mask = xr_comfort_lens_mask();
    sbs_overlay_n = 0;
    for (int eye = 0; eye < 2; eye++) {
        double r[4];
        sbs_eye_rect(eye, dw, dh, r);
        TexBackend *img = mv ? b : vk_tex(sbs_tex[eye], true);
        int layer = mv && eye && !screen ? g_mv_right_layer : 0;   // (the HUD image is 2-layer as well, both alike)
        float eye_x = eye ? -sbs_ipd / 2 : +sbs_ipd / 2, pr[4];
        vk_eye_layer = layer;
        if (screen) {   // the flat picture as a virtual screen: centred, 60 degrees wide, 2.5 m away (the Quest's quad), the same picture in both eyes
            float f[4];
            xr_comfort_image_field(eye, f);
            float shift = 2.0f * (eye_x / 250.0f) / (f[0] + f[1]);
            {   // the frozen last world frame behind a menu / map, dimmed (xr_view_backdrop) instead of plain black
                float bd = xr_view_backdrop();
                TexBackend *snap = bd > 0 ? vk_world_snapshot_tex(mv ? 0 : eye) : NULL;
                if (snap) {
                    vk_eye_layer = snap->stereo ? eye : 0;
                    vk_present_draw(cb, snap, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv);
                    vk_eye_layer = 0;
                    vk_present_dim(cb, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv, bd);
                }
            }
            if (sbs_panel_rect(eye, XC_SCREEN, r, shift, pr)) {
                { static int said; if (!eye && said++ < 3) LOG("[xr_sbs] screen mode: the preview shows the %ux%u game picture at %.0fx%.0f window pixels per eye (preview only: the stream / headset gets the full image)\n", b->width, b->height, (double)pr[2], (double)pr[3]); }
                vk_present_draw(cb, img, pr[0], pr[1], pr[2], pr[3], pv);
                if (vk_hudpanel_ready(total_frames)) vk_present_hud(cb, pr[0], pr[1], pr[2], pr[3], pv);   // (a frame whose HUD was split just as the view turned to screen mode)
            } else {   // comfort off: the old fraction of the eye's rectangle
                double k = xr_view_screen_scale(), sw = r[2] * k, sh = r[3] * k;
                vk_present_draw(cb, img, (float)(r[0] + (r[2] - sw) / 2), (float)(r[1] + (r[3] - sh) / 2), (float)sw, (float)sh, pv);
                if (vk_hudpanel_ready(total_frames)) vk_present_hud(cb, (float)(r[0] + (r[2] - sw) / 2), (float)(r[1] + (r[3] - sh) / 2), (float)sw, (float)sh, pv);
            }
            if (sbs_panel_rect(eye, XC_OVERLAY, r, shift, pr)) memcpy(sbs_overlay_rects[eye], pr, sizeof pr), sbs_overlay_n = 2;
        } else {
            vk_present_draw(cb, img, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv);
            { float vg = xr_fp_vignette();   // first-person comfort vignette, under the HUD panel (the lock-on tint and brackets follow in lock_overlay)
              if (vg > 0.001f) vk_present_vignette(cb, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv, vg);
              lock_overlay(cb, eye, r, pv, eye_x, true); }
            { float cf = xr_view_cut_fade();   // the fade from black after a camera cut of a cutscene / conversation (xr_view.h), under the HUD panel
              if (cf > 0.001f) vk_present_dim(cb, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv, cf); }
            if (vk_hudpanel_ready(total_frames) && !g_stream_inset) {  // the HUD panel: one flat panel, both eyes the same image, offset by the parallax of its distance
                float sh = xr_hudpanel_shift_ndc(eye_x);
#ifdef SKY_XR
                extern void vk_appsw_hud(int eye, float vx, float vy, float vw, float vh, const float pv[8], float ex, float ey, float ew, float eh);   // (SpaceWarp: zero motion vectors under the panel)
#endif
                if (sbs_panel_rect(eye, XC_HUD, r, sh, pr)) {
                    vk_present_hud(cb, pr[0], pr[1], pr[2], pr[3], pv);
#ifdef SKY_XR
                    vk_appsw_hud(eye, pr[0], pr[1], pr[2], pr[3], pv, (float)r[0], (float)r[1], (float)r[2], (float)r[3]);
#endif
                } else {   // comfort off: the old fractions of the eye's rectangle
                    double k = xr_hudpanel_scale(), pw = r[2] * k, ph = r[3] * k, dy = xr_hudpanel_drop() * r[3];
                    vk_present_hud(cb, (float)(r[0] + (r[2] - pw) / 2 + sh * r[2] / 2), (float)(r[1] + (r[3] - ph) / 2 + dy), (float)pw, (float)ph, pv);
#ifdef SKY_XR
                    vk_appsw_hud(eye, (float)(r[0] + (r[2] - pw) / 2 + sh * r[2] / 2), (float)(r[1] + (r[3] - ph) / 2 + dy), (float)pw, (float)ph, pv, (float)r[0], (float)r[1], (float)r[2], (float)r[3]);
#endif
                }
            }
            if (sbs_panel_rect(eye, XC_OVERLAY, r, 0.0f, pr)) memcpy(sbs_overlay_rects[eye], pr, sizeof pr), sbs_overlay_n = 2;
        }
        vk_eye_layer = 0;
        if (mask > 0) vk_present_lensmask(cb, img, (float)r[0], (float)r[1], (float)r[2], (float)r[3], pv, mask);
    }
}

static void rt_present_item(void *d) { backend_present(*(NvnTexture **)d); rthr_frame_rendered(); }
void backend_present(NvnTexture *t) {
    // Render thread (render_thread.h): the game thread does the game's half here (view state, input, the next frame's head latch,
    // cheats / co-op) and queues the rest, which the render thread does when it gets there (rt_rend).
    if (rthr_try_resume()) g_fc[1] = g_fc[0];  // (back on after a recovery: this present is the first queued one again)
    const bool rt_game = rthr_on() && !rthr_render(), rt_rend = rthr_on() && !rt_game && !sbs_representing;
    if (!rt_game) vrq_phases(total_frames);
#ifdef SKY_XR
    {   // the software keyboard / our overlay is up while the game thread re-presents the last image: that frame is the flat screen (the overlay is drawn on it and goes to the screen quad)
        extern bool xr_view_menu_needs_flat(void);
        if (sbs_xr && sbs_representing && xr_view_menu_needs_flat() && sbs_cur_eye >= 0) { sbs_cur_eye = -1; xr_stereo_set_flat(true); }
    }
#endif
    if (sbs_on < 0) {
        const char *e = getenv("LARECOMP_SSHD_SBS");
        sbs_on = (e && atoi(e) != 0) || xr_stream_wanted();
#ifdef SKY_XR
        if (g_xr_on && xr_stereo_wanted()) {
            sbs_on = 1, sbs_xr = true;
            { const char *hq = getenv("LARECOMP_SSHD_XR_HUDQUAD"); if (!(hq && !atoi(hq))) xr_hudpanel_set_consumer(true); }   // (the HUD on an OpenXR quad layer: xr.c xr_hud_target)
            xr_hudpanel_set_text(true);
            LOG("[xr_sbs] Quest stereo mode: one game frame per eye into the eye swapchains\n");
            sbs_set_eye(0);
        }
#endif
        g_mv_fixed = true;
        if (getenv("LARECOMP_SSHD_IPD")) sbs_ipd = (float)atof(getenv("LARECOMP_SSHD_IPD"));
        if (sbs_on > 0 && g_vk.multiview && !(getenv("LARECOMP_SSHD_MV_STEREO") && !atoi(getenv("LARECOMP_SSHD_MV_STEREO")))) {
            g_mv_stereo = 1;
            LOG("[mv] multiview stereo: both eyes drawn from ONE game frame (LARECOMP_SSHD_MV_STEREO=0: the two-frame mode with 2-layer targets)\n");
            sbs_set_eye(0);
        }
        if (sbs_on) LOG("[xr_sbs] side-by-side stereo preview on: one game frame per eye, ipd %.2f game units\n", sbs_ipd);
        // the preview shows the HUD on its own panel (xr_hudpanel.h); the stream host and the Quest path do not unless they register themselves
        if (sbs_on > 0 && !sbs_xr && (!xr_stream_wanted() || (g_mv_stereo && xr_stream_hud_inset()))) xr_hudpanel_set_consumer(true);   // (the stream host draws the split-off HUD back into the eye images as an inset)
    }
    if (rt_game) {
        xr_view_update(total_frames, sbs_on > 0);
        uint64_t ticket = rthr_post(rt_present_item, &t, sizeof t, true);
        if (!rthr_on()) return;  // (a recovery turned the render thread off: that call did the whole present, both halves)
        rthr_frame_queued(ticket);
        extern bool menu_is_open(void);
        if (menu_is_open()) rthr_wait(ticket);  // (our menu acts on the game from inside present: the game thread stands still for it, as before)
        frames++, total_frames++, g_frame_counter++;
        rthr_frame_start_wait();
        rthr_feedback();
        goto game_half;
    }
    static bool mv_clean_img = true;  // (multiview) the image being presented has both eyes right; a re-presented old image keeps its verdict
    if (g_mv_stereo && !sbs_representing) mv_clean_img = vk_mv_clean() && vk_tex(t, true)->stereo;
    g_mv_right_layer = mv_clean_img ? 1 : 0;
    if (!sbs_representing) vk_hudpanel_frame_end(total_frames);  // (the HUD image of this frame is complete; the main target is bound as the game left it)
    if (sbs_on > 0 && !sbs_representing && sbs_cur_eye >= 0 && !sbs_xr && !g_mv_stereo) sbs_tex[sbs_cur_eye] = t;  // the eye this image was drawn with
    if (!sbs_representing && !rt_rend) xr_view_update(total_frames, sbs_on > 0);  // (view state: play / cutscene / menu / map / title / loading)
    static uint64_t pres_count;
    if (++pres_count % 60 == 1) LOG("[vk] present frame %llu\n", (unsigned long long)pres_count);
    if (pres_count == 60) rt_start_step("pictures");  // (runtime/startnote.h; here both the direct and the render-thread path pass)
    static bool in_world;
    if (!in_world && pres_count >= 60) {
        extern bool sshd_game_in_play(void);
        if (sshd_game_in_play()) in_world = true, rt_start_step("world");
    }
    g_last_presented = t;
    {   extern void vk_inv_present(NvnTexture *t);
        vk_inv_present(t);  // (LARECOMP_SSHD_MV_INV)
    }
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    // the last 3D world frame, kept (before the window's render pass begins) as the dimmed backdrop of the next flat menu / map (xr_view.h)
    if (sbs_on > 0 && !sbs_xr && !sbs_representing && xr_view_world_frame() && (!g_mv_stereo || mv_clean_img)) vk_world_snapshot(t, g_mv_stereo ? 0 : (sbs_cur_eye > 0 ? 1 : 0), total_frames);
    g_stream_inset = false;
    if (!sbs_representing && sbs_on > 0 && !sbs_xr && g_mv_stereo && xr_stream_wanted() && xr_stream_hud_inset() && !xr_view_screen_mode() && vk_hudpanel_ready(total_frames) && xr_comfort_enabled()) {
        // the stream's eye images carry the HUD as a head-locked panel inside the comfortable view (xr_comfort.h): +-25 x +-18 deg in third person, at full resolution
        for (int eye = 0; eye < 2; eye++) {
            if (eye && !g_mv_right_layer) break;   // (the frame was not clean: the right eye is the left image again, nothing of its own to put the panel into)
            float f[4], q[4];
            xr_comfort_image_field(eye, f);
            if (!xr_comfort_rect(XC_HUD, 16.0f / 9.0f, f, q)) break;
            float sh = xr_hudpanel_shift_ndc(eye ? -sbs_ipd / 2 : +sbs_ipd / 2);
            float W = (float)b->width, H = (float)b->height, x = q[0] * W + sh * W / 2, w = q[2] * W, h = q[3] * H, y = renderer_origin_lower_left() ? H - (q[1] + q[3]) * H : q[1] * H;
            int layer = eye ? g_mv_right_layer : 0;
            vk_hud_inset(b, layer, layer, x, y, w, h);
            g_stream_inset = true;
        }
    }
    g_stream_scratch_sent = false;
    if ((!sbs_representing || xr_stream_flat_active() || menu_input_captured()) && sbs_on > 0 && !sbs_xr && g_mv_stereo && xr_stream_wanted() && xr_comfort_enabled() && menu_overlay_wanted()) {
        // our overlays (the name dialog + keyboard, the menu, toasts, the radar) go into the streamed picture too: drawn into an overlay image of the eye size, then over the flat mono picture
        // (mono, the whole picture) or over both eye images (inside the comfortable box). The window draws the same frame afterwards.
        bool flat = xr_stream_flat_active();
        TexBackend *ob = b;   // (what the overlay goes over)
        if (sbs_representing) { ob = stream_scratch_from(t); if (ob) g_stream_scratch_sent = true; }
        uint32_t W = b->width, H = b->height;
        float rect[4];
        int use_rect = 0;
        if (!flat) {
            float f[4], q[4];
            xr_comfort_image_field(0, f);
            if (xr_comfort_rect(XC_OVERLAY, 16.0f / 9.0f, f, q)) rect[0] = q[0] * (float)W, rect[1] = q[1] * (float)H, rect[2] = q[2] * (float)W, rect[3] = q[3] * (float)H, use_rect = 1;
        }
        vk_overlay_rt_begin(W, H);
        menu_set_vr_rects(use_rect ? rect : NULL, use_rect, 16.0f / 9.0f);
        bool laid = menu_render_stream((void *)vk_cmd(), W, H);
        menu_set_vr_rects(NULL, 0, 0);
        vk_overlay_rt_end();
        if (laid && ob) {
            bool flip = renderer_origin_lower_left();
            vk_overlay_inset(ob, 0, flip);
            if (!flat && g_mv_right_layer) vk_overlay_inset(ob, g_mv_right_layer, flip);
        } else g_stream_scratch_sent = false;
    }
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    rtp_ev(RTP_MARK, 1, 0);
    bool have = vk_frame_begin(black);
    rtp_ev(RTP_MARK, 2, 0);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
#ifdef SKY_XR
        g_xr_used = g_vk.sc_extent;
        if (sbs_xr && !sbs_representing) {   // Quest stereo: an eye frame uses the eye-sized corner of the window image (the cost stays that of 1280x720), a flat frame (menus, map, cutscene, title) all of it: the screen channel is larger
            extern VkExtent2D xr_eye_extent(void);
            VkExtent2D ue = sbs_cur_eye >= 0 ? xr_eye_extent() : g_vk.sc_extent;
            if (ue.width <= g_vk.sc_extent.width && ue.height <= g_vk.sc_extent.height) g_xr_used = ue, dw = ue.width, dh = ue.height;
        }
#endif
        extern void widescreen_frame_end(uint64_t frame);
        widescreen_frame_end(total_frames);
        extern void widescreen_set_factor(float f);
        extern bool widescreen_allowed(void);
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution");
        // no GPU timer here (-1): dynamic resolution goes by the frame time
        OutScale os;
        {   // a flat screen sent to a headset as one full-size mono picture (xr_stream_flat_active): the game renders at least 1920x1080 for it, whatever the window's size
            double k = xr_stream_flat_active() ? fmax(1.0, fmax(1920.0 / dw, 1080.0 / dh)) : 1.0;
            static double lastk = 1.0;
            if (k != lastk) LOG("[xr_sbs] flat screen for the stream: the game renders at x%.2f of the window (%.0fx%.0f)\n", k, dw * k, dh * k), lastk = k;
            output_scale(dw * k, dh * k, widescreen_allowed(), SDL_GetTicksNS() / 1e9, -1, &os);
        }
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh, shape = os.shape;
        // interiors / dungeons: their 16:9 centre, or the part inside a room wider than one screen
        extern void widescreen_present_crop(uint64_t, double, float *, double *, double *, double *, double *);
        float crop[4];  // uv origin and size
        widescreen_present_crop(total_frames, shape, crop, &vx, &vy, &vw, &vh);
        if (t->present_crop[2] > 0 && t->present_crop[3] > 0 && t->width > 0 && t->height > 0) {  // (per texture: objects.c)
            float u0 = (float)t->present_crop[0] / t->width;
            float v0 = (float)t->present_crop[1] / t->height;
            float uw = (float)t->present_crop[2] / t->width;
            float vh = (float)t->present_crop[3] / t->height;
            crop[0] = u0 + crop[0] * uw;
            crop[1] = v0 + crop[1] * vh;
            crop[2] *= uw;
            crop[3] *= vh;
        }
        widescreen_set_factor((float)shape);
        renderer_set_scale((float)sx, (float)sy);
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        bool mv2 = false;  // multiview + Quest stereo: the window image is drawn once per eye
        sbs_overlay_n = 0;
        if (sbs_on && !sbs_xr && (g_mv_stereo || (sbs_tex[0] && sbs_tex[1]))) {  // both eyes (the two layers of this one image under multiview), each in its half of the window
            sbs_compose(cb, b, dw, dh, pv, g_mv_stereo);
        } else {
#ifdef SKY_XR
            mv2 = g_mv_stereo && sbs_xr && sbs_cur_eye >= 0 && !sbs_representing;
#endif
            vk_eye_layer = 0;
            vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv);
#ifdef SKY_XR
            if (sbs_xr && sbs_cur_eye >= 0 && !sbs_representing && !xr_view_screen_mode()) {   // the Quest's eye image: the lock-on feedback in it (this eye)
                double rr[4] = {vx, vy, vw, vh};
                float ee[16];
                int le = mv2 ? 0 : sbs_cur_eye;
                xr_eye_current_eye(le, ee);
                lock_overlay(cb, le, rr, pv, ee[3], false);
            }
#endif
            if (vk_hudpanel_ready(total_frames)) {
                if (!(sbs_xr && sbs_cur_eye >= 0 && !sbs_representing)) vk_present_hud(cb, (float)vx, (float)vy, (float)vw, (float)vh, pv);   // (a flat frame: the HUD back on the picture, as it was drawn)
                else if (xr_hud_inset_mode() && !xr_hudpanel_frame_text()) {   // an eye frame: the HUD panel inside the comfortable view, once, in the eye the frame is for (the quad mode shows it as a layer instead)
                    int e0 = mv2 ? 0 : sbs_cur_eye;
                    double r0[4] = {0, 0, dw, dh};
                    float pr0[4];
                    if (sbs_panel_rect(e0, XC_HUD, r0, xr_hudpanel_shift_ndc(e0 ? -sbs_ipd / 2 : +sbs_ipd / 2), pr0)) {
                        if (xr_view_state() == XV_TALK || xr_view_state() == XV_SHOP) vk_present_backing(cb, b, pr0[0] + pr0[2] * 0.17f, pr0[1] + pr0[3] * 0.64f, pr0[2] * 0.66f, pr0[3] * 0.35f, pv, 0.72f);   // (a dark backing under the message window)
                        vk_present_hud(cb, pr0[0], pr0[1], pr0[2], pr0[3], pv);
                    }
                }
            }
        }
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        if (sbs_xr && sbs_cur_eye >= 0 && !sbs_representing) {   // the Quest: the window image IS the eye image (drawn to the headset's field): the overlay inside its comfortable box
            double r[4] = {0, 0, dw, dh};
            float pr[4];
            if (sbs_panel_rect(mv2 ? 0 : sbs_cur_eye, XC_OVERLAY, r, 0.0f, pr)) memcpy(sbs_overlay_rects[0], pr, sizeof pr), sbs_overlay_n = 1;
        }
        menu_set_vr_rects(&sbs_overlay_rects[0][0], sbs_overlay_n, 16.0f / 9.0f);   // (our overlays sit inside each eye's comfortable box, xr_comfort.h)
        menu_render((void *)cb, (uint32_t)dw, (uint32_t)dh);
        menu_set_vr_rects(NULL, 0, 0);
#ifdef SKY_XR
        if (mv2) {  // eye 0 done: copy it out, draw the window image again with the right eye's layer
            char dd[240];
            bool dump = eyedump_due(total_frames + 1, dd, sizeof dd);
            if (dump) {
#ifdef _WIN32
                mkdir(dd);
#else
                mkdir(dd, 0777);
#endif
                XrEyeMeta m0, m1;
                bool a = xr_stereo_meta_eye(0, &m0), b2 = xr_stereo_meta_eye(1, &m1);
                float e0[16] = {0}, e1[16] = {0}, p00 = 0, p11 = 0;
                xr_eye_current_eye(0, e0), xr_eye_current_eye(1, e1);
                { extern bool xr_eye_main_fov(float *p00, float *p11, uint64_t *age); uint64_t ag; xr_eye_main_fov(&p00, &p11, &ag); }
                LOG("[eyedump] present %llu image %ux%u gameP00 %.5f P11 %.5f | eye0 %d pos %.4f %.4f %.4f q %.4f %.4f %.4f %.4f fov(tan l r u d) %.4f %.4f %.4f %.4f | eye1 %d pos %.4f %.4f %.4f q %.4f %.4f %.4f %.4f fov %.4f %.4f %.4f %.4f\n",
                    (unsigned long long)total_frames + 1, g_vk.sc_extent.width, g_vk.sc_extent.height, (double)p00, (double)p11,
                    a, (double)m0.pose.p[0], (double)m0.pose.p[1], (double)m0.pose.p[2], (double)m0.pose.q[0], (double)m0.pose.q[1], (double)m0.pose.q[2], (double)m0.pose.q[3],
                    (double)m0.fov[0], (double)m0.fov[1], (double)m0.fov[2], (double)m0.fov[3],
                    b2, (double)m1.pose.p[0], (double)m1.pose.p[1], (double)m1.pose.p[2], (double)m1.pose.q[0], (double)m1.pose.q[1], (double)m1.pose.q[2], (double)m1.pose.q[3],
                    (double)m1.fov[0], (double)m1.fov[1], (double)m1.fov[2], (double)m1.fov[3]);
                LOG("[eyedump] E0 row0 %.4f %.4f %.4f %.4f row1 %.4f %.4f %.4f %.4f row2 %.4f %.4f %.4f %.4f | E1 row0 %.4f %.4f %.4f %.4f\n",
                    (double)e0[0], (double)e0[1], (double)e0[2], (double)e0[3], (double)e0[4], (double)e0[5], (double)e0[6], (double)e0[7], (double)e0[8], (double)e0[9], (double)e0[10], (double)e0[11],
                    (double)e1[0], (double)e1[1], (double)e1[2], (double)e1[3]);
                snprintf(g_eyedump_dir, sizeof g_eyedump_dir, "%s", dd);
            }
            xr_mv_eye0_done(dump);
            vk_eye_layer = g_mv_right_layer;
            vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv);
            if (!xr_view_screen_mode()) {   // eye 1's lock-on feedback
                double rr[4] = {vx, vy, vw, vh};
                float ee[16];
                xr_eye_current_eye(1, ee);
                vk_eye_layer = 0;
                lock_overlay(cb, 1, rr, pv, ee[3], false);
                vk_eye_layer = g_mv_right_layer;
            }
            if (vk_hudpanel_ready(total_frames) && xr_hud_inset_mode() && !xr_hudpanel_frame_text()) {   // eye 1's HUD inset (its own layer of the HUD image)
                double r1[4] = {0, 0, dw, dh};
                float pr1[4];
                if (sbs_panel_rect(1, XC_HUD, r1, xr_hudpanel_shift_ndc(-sbs_ipd / 2), pr1)) {
                    if (xr_view_state() == XV_TALK || xr_view_state() == XV_SHOP) vk_present_backing(cb, b, pr1[0] + pr1[2] * 0.17f, pr1[1] + pr1[3] * 0.64f, pr1[2] * 0.66f, pr1[3] * 0.35f, pv, 0.72f);
                    vk_present_hud(cb, pr1[0], pr1[1], pr1[2], pr1[3], pv);
                }
            }
            vk_eye_layer = 0;
            {   // eye 1's overlay, inside its own comfortable box
                double r[4] = {0, 0, dw, dh};
                float pr[4];
                if (sbs_panel_rect(1, XC_OVERLAY, r, 0.0f, pr)) memcpy(sbs_overlay_rects[0], pr, sizeof pr), menu_set_vr_rects(&sbs_overlay_rects[0][0], 1, 16.0f / 9.0f);
            }
            menu_render((void *)cb, (uint32_t)dw, (uint32_t)dh);
            menu_set_vr_rects(NULL, 0, 0);
        }
#endif
        static long win_shot = -1;
        if (win_shot < 0) win_shot = getenv("LARECOMP_WINDOW_SHOT") ? atol(getenv("LARECOMP_WINDOW_SHOT")) : 0;
        bool shot = win_shot && (long)total_frames + 1 == win_shot;
        extern char g_window_shot_request[256];
#ifdef SKY_XR
        g_xr_eye = sbs_xr ? (mv2 ? 1 : sbs_cur_eye) : -1, g_xr_copy_skip = sbs_xr && sbs_representing && sbs_cur_eye >= 0;   // (a re-presented FLAT frame is copied: the name dialog / OSK of the software keyboard is drawn on it while the game thread waits in ShowKeyboard)
#endif
#ifdef SKY_XR
        if (g_eyedump_have) snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/eye1_%ld.%s", g_eyedump_dir, g_eyedump_at, EYEDUMP_EXT);
#endif
        rtp_ev(RTP_MARK, 3, 0);
        vk_frame_end(g_window_shot_request[0] ? g_window_shot_request : shot ? "build/window.png" : NULL);
        rtp_ev(RTP_MARK, 4, 0);
        g_window_shot_request[0] = 0;
#ifdef SKY_XR
        if (g_eyedump_have) {
            g_eyedump_have = false;
            char p0[256];
            snprintf(p0, sizeof p0, "%s/eye0_%ld.%s", g_eyedump_dir, g_eyedump_at, EYEDUMP_EXT);
            eyedump_save(p0, g_eyedump_e0.ptr, g_vk.sc_extent.width, g_vk.sc_extent.height);
        }
#endif
        if (shot && getenv("LARECOMP_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
    }
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    frames++;
    total_frames++;
    g_frame_counter++;
    if (g_stream_scratch_sent) xr_stream_frame(&stream_scratch, &stream_scratch, total_frames, true);   // (the dialog's frame: the stream goes on while the game thread waits in ShowKeyboard)
    if (sbs_on > 0 && !sbs_representing && !sbs_xr) {
        // a pair is complete when the image just presented was the right eye (no-op unless LARECOMP_SSHD_STREAM=host). BEFORE the present pacer sleeps: the picture goes to the encoder the
        // moment it is drawn, not after the wait for the next 60 Hz slot (that sleep was 6-10 ms of the stream's pose -> picture latency, stream60)
        if (g_mv_stereo) xr_stream_frame(t, t, total_frames, true);   // (multiview: one image, layers 0 / g_mv_right_layer)
        else xr_stream_frame(sbs_tex[0], sbs_tex[1], total_frames, sbs_cur_eye == 1);
    }
    extern void vk_pace_frame(void);
    rtp_ev(RTP_MARK, 5, 0);
    vk_pace_frame();  // (exec.c: the game's 30 fps mode when frames don't fit 60)
    rtp_ev(RTP_MARK, 6, 0);
    extern void perfmon_frame(void);
    extern void perfmon_set_gpu_mem(float game_mb, float total_mb);
    perfmon_frame();  // (runtime/perfmon.c: the performance overlay's frame times)
    if (total_frames % 30 == 0 && g_vk.vma) {  // the game's device-local allocations (VMA's count), and those heaps' size
        VmaBudget b[VK_MAX_MEMORY_HEAPS];
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetHeapBudgets(g_vk.vma, b);
        vmaGetMemoryProperties(g_vk.vma, &mp);
        uint64_t used = 0, size = 0;
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++)
            if (mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) used += b[i].usage, size += mp->memoryHeaps[i].size;
        perfmon_set_gpu_mem(used / 1048576.0f, size / 1048576.0f);
    }
game_half:;
    extern void input_frame(uint64_t frame);
    if (!rt_rend) input_frame(total_frames);
    if (sbs_on > 0 && !sbs_representing && !rt_rend) {
        sbs_set_eye(total_frames);   // (the head pose of the next frame is latched here, after the pacer's sleep: as late as possible)
        rtp_ev(RTP_MARK, 7, 0);
        xr_hudpanel_set_flat_frame(sbs_xr && sbs_cur_eye < 0);
    }
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // LARECOMP_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("LARECOMP_SLOW_FRAME_UNTIL") ? atol(getenv("LARECOMP_SLOW_FRAME_UNTIL")) : 0;
    if (!rt_game && slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    extern void warp_frame(uint64_t frame);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (LARECOMP_REBOOT_AT)
    extern void save_editor_frame(uint64_t frame);
    if (!rt_rend) {
        fnprof_frame(total_frames);
        warp_frame(total_frames);
        reboot_test_frame(total_frames);
        save_editor_frame(total_frames);
    }
    if (rt_game) return;
    extern void vk_level_change_check(void);
    vk_level_change_check();
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // LARECOMP_DEBUG_FRAMES=<n> (with LARECOMP_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // LARECOMP_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        const char *e = getenv("LARECOMP_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    { extern void renderer_video_frame(TexBackend *, uint64_t); renderer_video_frame(b, total_frames); }   // (LARECOMP_VIDEO)
    {   // LARECOMP_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        static const char *dir = "build/frames";  // LARECOMP_SHOT_DIR=<folder>: where they go (two instances of one build: one folder each)
        if (!init) { init = 1; next = getenv("LARECOMP_SHOT_AT"); const char *d = getenv("LARECOMP_SHOT_DIR"); if (d && *d) dir = d; if (next) mkdir("build/frames", 0755), mkdir(dir, 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("LARECOMP_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "%s/frame_%05llu.png", dir, (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    {   // LARECOMP_SHOT_T0=<frame>,<frame>,...: the game image at those frames AFTER the autoload's T0 (LARECOMP_AUTOLOAD_T0=1) -> <dir>/t0_NNNNN.png
        static const char *lst; static int init2; static const char *dir2 = "build/frames";
        extern bool autoload_script_frame(uint64_t *frame);
        if (!init2) { init2 = 1; lst = getenv("LARECOMP_SHOT_T0"); const char *d = getenv("LARECOMP_SHOT_DIR"); if (d && *d) dir2 = d; if (lst) mkdir("build/frames", 0755), mkdir(dir2, 0755); }
        uint64_t rel = total_frames;
        if (lst && autoload_script_frame(&rel) && rel != total_frames) {
            for (const char *p = lst; *p;) {
                long at = strtol(p, (char **)&p, 10);
                if (at == (long)rel) {
                    char path[256];
                    snprintf(path, sizeof path, "%s/t0_%05ld.png", dir2, at);
                    renderer_save_texture_tex(b, path);
                    if (getenv("LARECOMP_SHOT_T0_WIN")) {   // + the window picture (after the upscaler / AA / HUD composite), taken with the next present
                        extern char g_window_shot_request[256];
                        snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/win_%05ld.png", dir2, at);
                    }
                }
                if (*p == ',') p++; else break;
            }
        }
    }
    {   // a picture series asked for by the game side (coop_enemy.c, LARECOMP_COOP_ENEMY_DEATHSHOTS): every 4th frame while it counts down
        extern volatile int g_shot_burst;
        extern const char *g_shot_burst_tag;
        if (g_shot_burst > 0) {
            g_shot_burst--;
            if (total_frames % 4 == 0) {
                char path[256];
                mkdir("build/frames", 0755);
                snprintf(path, sizeof path, "build/frames/%s_%05llu.png", g_shot_burst_tag, (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
        }
    }
    {   // one picture asked for by the combat probe (runtime/hle/combat_probe.c: "shot <tag>", and its autopilot at a boss's last hits, death and after)
        extern volatile int g_probe_shot;
        extern char g_probe_shot_tag[32];
        if (g_probe_shot) {
            g_probe_shot = 0;
            const char *d = getenv("LARECOMP_SHOT_DIR");
            if (d && *d) {  // (only where a folder is given: the two instances of a co-op run get one each)
                char path[320];
                mkdir(d, 0755);
                snprintf(path, sizeof path, "%s/%s_%06llu.png", d, g_probe_shot_tag, (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until LARECOMP_WINDOW_SHOT exits
        if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        extern const char *game_level_name(void);
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms level %s (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, game_level_name(), renderer_stats());
        if (last_fps_time > 0 && rthr_on()) LOG("[rthr] %s\n", rthr_stats());
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
    {   extern void vk_mv_frame_end(void);
        vk_mv_frame_end();  // (LARECOMP_SSHD_MV=1: scene targets become 2-layer images between frames)
    }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    shader_prep_summary("exit");
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        vk_pipeline_cache_save();
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

#ifdef _WIN32
static void ensure_reshade_config(void) {
    const char *preset = "HenrikoMagnifico_Ultra_NO_MOTION_BLUR_v8.ini";
    FILE *f = fopen("ReShade.ini", "r");
    if (!f) {
        FILE *w = fopen("ReShade.ini", "w");
        if (w) {
            fprintf(w,
                "[GENERAL]\n"
                "EffectSearchPaths=.\\reshade-shaders\\Shaders\\**\n"
                "TextureSearchPaths=.\\reshade-shaders\\Textures\\**\n"
                "PresetPath=.\\%s\n"
                "PerformanceMode=1\n"
                "SkipLoadingDisabledEffects=1\n"
                "PreprocessorDefinitions=RESHADE_DEPTH_LINEARIZATION_FAR_PLANE=1000.0,RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN=1,RESHADE_DEPTH_INPUT_IS_REVERSED=1,RESHADE_DEPTH_INPUT_IS_LOGARITHMIC=0\n"
                "\n[INPUT]\n"
                "KeyOverlay=36,0,0,0\n"
                "KeyEffects=123,0,0,0\n"
                "\n[OVERLAY]\n"
                "TutorialProgress=4\n"
                "ShowFPS=0\n", preset);
            fclose(w);
        }
    } else {
        fclose(f);
    }
}
#endif

static void create_window_surface(void) {
#if defined(__ANDROID__)
    uint64_t surf_start = SDL_GetTicks();
    while (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) {
        SDL_PumpEvents();
        SDL_Delay(16);
        if (SDL_GetTicks() - surf_start > 5000) {
            FATAL("SDL_Vulkan_CreateSurface timed out waiting for Android surface: %s\n", SDL_GetError());
        }
    }
    surface_aw = android_window();
    LOG("[vk] Android Vulkan surface created successfully after %llu ms\n", (unsigned long long)(SDL_GetTicks() - surf_start));
#else
    if (!dlss_create_surface(window, g_vk.inst, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
#endif
}

#ifdef __ANDROID__
// The app to the background and back (SDL sends these from its event pump on this thread, as the activity pauses and
// resumes, before it blocks: a watch sees them even then): the game stops at its next present meanwhile
// (nvn/objects.c nvn_background). Not in the Quest's OpenXR mode: the headset's frame loop paces itself there. Hosting a
// headset keeps the game running: bg_hold checks plat_compute_hosting_active at the wait.
void nvn_background(bool on);
// SDL3 does not queue the app-lifecycle events (LAS #767, fix #769): SDL_PollEvent never returns them, so everything
// that must happen on a lifecycle change is done here, in the watch (it runs on the thread that sends them).
static bool SDLCALL background_watch(void *user, SDL_Event *e) {
    (void)user;
    static bool in_bg;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND || e->type == SDL_EVENT_DID_ENTER_BACKGROUND) {
        if (in_bg) return true;  // (WILL then DID: once)
        in_bg = true;
        extern int plat_compute_hosting_active(void) __attribute__((weak));   // (only the stream host build has it: platform/android_codec.c)
        bool hosting = plat_compute_hosting_active && plat_compute_hosting_active();
        LOG("[vk] Android background event: saving shader pipeline cache%s\n", hosting ? " (hosting a headset: audio and the game go on)" : " & pausing audio");
        if (g_vk.dev && g_vk.pcache) vk_pipeline_cache_save();
        extern void audio_pause_all(void);
        if (!hosting) audio_pause_all();
        if (!XR_MODE()) nvn_background(true);
    } else if (e->type == SDL_EVENT_WILL_ENTER_FOREGROUND || e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        if (!in_bg) return true;
        in_bg = false;
        LOG("[vk] Android foreground event: resuming audio\n");
        extern void audio_resume_all(void);
        audio_resume_all();
        if (!XR_MODE()) nvn_background(false);
    }
    return true;
}
#endif

// The player quits (the save is already finished). On Android go straight to the last step: exit() first runs the C++ clean-up of every library while the
// game's threads still run, and one of them then locked a destroyed mutex ("FORTIFY: pthread_mutex_lock called on a destroyed mutex", Quest 3: a crash
// report in the making after a good save). Elsewhere exit() as before (DLSS and a running game build have their own exit handlers).
void ui_quit_process(void) {
#ifdef __ANDROID__
    extern void coop_sshd_shutdown(void);
    coop_sshd_shutdown();   // (the partner is told; atexit did this before)
    quick_exit_handler();
#endif
    exit(0);
}

void ui_window_init(void) {
    if (window) return;
    LOG("[vk] initializing window\n");
#ifdef __ANDROID__
    SDL_AddEventWatch(background_watch, NULL);
#endif
    atexit(quick_exit_handler);
#ifdef _WIN32
    ensure_reshade_config();
    char manifest[1100], module[1100];
    settings_load();
    const char *reshade = getenv("SKYRECOMP_RESHADE");
    bool use_reshade = g_settings.reshade && (!reshade || strcmp(reshade, "0"));
    if (!use_reshade) {
        setenv("DISABLE_VK_LAYER_reshade_1", "1", 1);
        setenv("VK_LOADER_LAYERS_DISABLE", "~all~,*reshade*,VK_LAYER_reshade", 1);
        unsetenv("VK_INSTANCE_LAYERS");
        unsetenv("VK_LAYER_PATH");
        unsetenv("VK_ADD_LAYER_PATH");
        LOG("[reshade] disabled by settings\n");
    } else {
        unsetenv("DISABLE_VK_LAYER_reshade_1");
        unsetenv("VK_LOADER_LAYERS_DISABLE");
    }
    if (use_reshade &&
        rt_resource("reshade/ReShade64.json", "reshade/ReShade64.json", manifest, sizeof manifest) &&
        rt_resource("reshade/ReShade64.dll", "reshade/ReShade64.dll", module, sizeof module)) {
        char *end = strrchr(manifest, '/'), *back = strrchr(manifest, '\\');
        if (back && (!end || back > end)) end = back;
        if (end) {
            *end = 0;
            char paths[4096];
            const char *key = getenv("VK_LAYER_PATH") ? "VK_LAYER_PATH" : "VK_ADD_LAYER_PATH";
            const char *prior = getenv(key);
            if (snprintf(paths, sizeof paths, "%s%s%s", manifest, prior && *prior ? ";" : "", prior ? prior : "") < sizeof paths) {
                setenv(key, paths, 1);
                const char *layers = getenv("VK_INSTANCE_LAYERS");
                if (!layers || !strstr(layers, "VK_LAYER_reshade")) {
                    if (snprintf(paths, sizeof paths, "%s%sVK_LAYER_reshade", layers ? layers : "", layers && *layers ? ";" : "") < sizeof paths)
                        setenv("VK_INSTANCE_LAYERS", paths, 1);
                }
                LOG("[vk] local ReShade layer enabled\n");
            }
        }
    }
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#if defined(__ANDROID__)
    SDL_SetHint("SDL_ANDROID_ALLOW_RECREATE_ACTIVITY", "1");
#if defined(__ANDROID__)
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");  // Back = a key event (opens / closes the menu), not "close the app" (it dropped the player into the app below)
#endif
#endif
    settings_load();
    LOG("[vk] initializing SDL video and input\n");
#if defined(__ANDROID__)
    // Phones: landscape only (either way up). The manifest says sensorLandscape, but SDL sets the activity's
    // orientation again from this hint when the window is made, and with no hint a resizable window may rotate freely
    // (portrait looked squashed on the Red Magic).
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    rt_start_step("sdl");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    rt_start_step("window");
    LOG("[vk] SDL ready\n");
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                            getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow("Sky Recomp", win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    LOG("[vk] SDL window created at %llums\n", (unsigned long long)SDL_GetTicks());
    rt_window_icon(window);
    LOG("[vk] window icon ready at %llums\n", (unsigned long long)SDL_GetTicks());
    // Create Vulkan before requesting fullscreen; finish the transition before the game starts presenting.
    create_instance();
    extern void vk_reshade_init(void);
    vk_reshade_init();
    if (!XR_MODE()) create_window_surface();
    pick_device();
    create_device();
    LOG("[vk] device ready\n");
#ifdef SKY_XR
    if (g_xr_on && !xr_session_create(g_vk.inst, g_vk.phys, g_vk.dev, g_vk.qfam, 0)) xr_to_flat("OpenXR session could not be made");
#endif
    create_swapchain();
    LOG("[vk] swapchain ready\n");
    rt_start_step("gpu");
    vk_exec_init();
    LOG("[vk] execution ready\n");
    vk_shaders_init();
    LOG("[vk] shaders ready\n");
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) {
        if (!SDL_SetWindowFullscreen(window, true) || !SDL_SyncWindow(window))
            LOG("[vk] fullscreen transition: %s\n", SDL_GetError());
    }
}

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    rthr_pause();
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    // (every pointer to a game texture that outlives a frame must be dropped here: the guest memory it names is wiped and reused. A branch that keeps a second copy
    // of one of these, e.g. a shared pair for a render thread, has to clear that copy here too.)
    g_last_presented = NULL;
    sbs_tex[0] = sbs_tex[1] = NULL;
    g_stream_scratch_sent = false;
    memset(&stream_scratch, 0, sizeof stream_scratch);   // (its image went with vk_textures_reset; its description is the old game's)
    rthr_resume();
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    rthr_pause();
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
    rthr_resume();
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    uint64_t last_dump = SDL_GetTicksNS();
    for (;;) {
        if (rt_reboot_requested()) { input_mouse_update(window, false); return rt_reboot_requested(); }
        if (getenv("LARECOMP_DUMP_THREADS")) {
            uint64_t now = SDL_GetTicksNS();
            if (now - last_dump >= 3000000000ull) {
                last_dump = now;
                extern void kernel_dump_threads(void);
                kernel_dump_threads();
            }
        }
        SDL_Event e;
#if defined(__ANDROID__)
        // SDL_WaitEventTimeout spins on Android (the SDL main thread sat at 100 % of a core in SDL_UpdateJoysticks, found with simpleperf on the Quest 3):
        // poll, and sleep a few ms when nothing came. LARECOMP_UI_SLEEP_MS=0 keeps the old wait.
        static int ui_sleep = -1;
        if (ui_sleep < 0) { const char *s = getenv("LARECOMP_UI_SLEEP_MS"); ui_sleep = s ? atoi(s) : 4; }
        if (ui_sleep > 0) SDL_Delay((uint32_t)ui_sleep);
        while (ui_sleep > 0 ? SDL_PollEvent(&e) : SDL_WaitEventTimeout(&e, 16)) {
#else
        while (SDL_WaitEventTimeout(&e, 16)) {
#endif
            if (rt_reboot_requested()) break;
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                void save_finish(void);
                save_finish();
                ui_quit_process();
            }
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            bool consumed = menu_handle_event(&e);
            input_mouse_update(window, true);
            if (consumed) continue;
#if defined(__ANDROID__)
            extern bool touch_overlay_handle_event(const SDL_Event *e);
            if (touch_overlay_handle_event(&e)) continue;
            // SDL turns every touch into a left-click too: that would be a sword slash on top of the pad's own buttons
            if ((e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) && e.button.which == SDL_TOUCH_MOUSEID) continue;
            if (e.type == SDL_EVENT_MOUSE_MOTION && e.motion.which == SDL_TOUCH_MOUSEID) continue;
#endif
            input_handle_event(&e);
        }
        menu_apply_window_requests(window);
    }
}
