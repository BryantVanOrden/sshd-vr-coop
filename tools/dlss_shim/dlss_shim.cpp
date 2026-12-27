// sshd-quest: NVIDIA DLSS bridge, MSVC side. See dlss_shim.h for the model. Built by sshd/tools/build_dlss_shim.bat against Streamline SDK 2.14.x
// (MIT headers; NVIDIA's binaries are NOT in this repository). Uses Streamline's manual hooking for Vulkan.
#define NOMINMAX
#include <vulkan/vulkan.h>
#include <sl.h>
#include <sl_consts.h>
#include <sl_hooks.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_security.h>   // (defines verifyEmbeddedSignature in the header: include once)
#include <cmath>
#include <cstdarg>
#include <limits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "dlss_shim.h"

namespace {

struct Shim {
    bool inited = false, want_sr = false, want_fg = false, device_ok = false;
    DlssLogFn log = nullptr;
    char err[512] = {};
    HMODULE interposer = nullptr;
    DlssVkProxies px = {};
    sl::FrameToken *token = nullptr;
    uint32_t frame_index = 0;
    // cached options, so Streamline is only told when something changed
    bool sr_opt_valid[2] = {false, false}; sl::DLSSOptions sr_opt[2];   // per viewport (stereo: one per eye)
    bool constants_ok = false;
    VkPhysicalDevice phys = nullptr;
    float jitter_sign[2] = {-1.f, -1.f};   // measured with dlss_test (PSNR): Streamline wants the NEGATED sample offset; env LARECOMP_DLSS_JITTER_SIGN=sx,sy overrides
    bool verbose = false;
} g;

void emit(int level, const char *fmt, ...) {
    char buf[600];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (g.log) g.log(level, buf); else fprintf(stderr, "[dlss] %s\n", buf);
}
int fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(g.err, sizeof g.err, fmt, ap); va_end(ap);
    emit(2, "%s", g.err);
    return -1;
}

const char *res_str(sl::Result r) {
    static const char *const n[] = {"eOk", "eErrorIO", "eErrorDriverOutOfDate", "eErrorOSOutOfDate", "eErrorOSDisabledHWS", "eErrorDeviceNotCreated",
        "eErrorNoSupportedAdapterFound", "eErrorAdapterNotSupported", "eErrorNoPlugins", "eErrorVulkanAPI", "eErrorDXGIAPI", "eErrorD3DAPI", "eErrorNRDAPI",
        "eErrorNVAPI", "eErrorReflexAPI", "eErrorNGXFailed", "eErrorJSONParsing", "eErrorMissingProxy", "eErrorMissingResourceState", "eErrorInvalidIntegration",
        "eErrorMissingInputParameter", "eErrorNotInitialized", "eErrorComputeFailed", "eErrorInitNotCalled", "eErrorExceptionHandler", "eErrorInvalidParameter",
        "eErrorMissingConstants", "eErrorDuplicatedConstants", "eErrorMissingOrInvalidAPI", "eErrorCommonConstantsMissing", "eErrorUnsupportedInterface",
        "eErrorFeatureMissing", "eErrorFeatureNotSupported", "eErrorFeatureMissingHooks", "eErrorFeatureFailedToLoad", "eErrorFeatureWrongPriority",
        "eErrorFeatureMissingDependency", "eErrorFeatureManagerInvalidState", "eErrorInvalidState", "eWarnOutOfVRAM"};
    size_t i = (size_t)r;
    return i < sizeof n / sizeof *n ? n[i] : "?";
}

void SL_LOG(sl::LogType t, const char *msg) {
    if (t == sl::LogType::eInfo && !g.verbose) return;   // (Streamline is chatty at info level: NGX tries every model cache)
    std::string m(msg ? msg : "");
    while (!m.empty() && (m.back() == '\n' || m.back() == '\r')) m.pop_back();
    emit(t == sl::LogType::eError ? 2 : t == sl::LogType::eWarn ? 1 : 0, "sl: %s", m.c_str());
}

std::wstring widen(const char *s) {
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

std::wstring module_dir() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&module_dir, &self);
    wchar_t p[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, p, (DWORD)(sizeof p / sizeof *p));
    std::wstring s(p);
    size_t k = s.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"." : s.substr(0, k);
}

void join(char *dst, size_t cap, const char *const *names, uint32_t n) {
    dst[0] = 0;
    for (uint32_t i = 0; i < n && names; i++) {
        if (strlen(dst) + strlen(names[i]) + 2 >= cap) break;
        if (i) strcat(dst, " ");
        strcat(dst, names[i]);
    }
}

void fill_req(sl::Feature f, DlssFeatureReq *o, VkPhysicalDevice phys) {
    memset(o, 0, sizeof *o);
    sl::AdapterInfo ai{};
    ai.vkPhysicalDevice = phys;
    sl::Result r = slIsFeatureSupported(f, ai);
    o->result = (int)r;
    snprintf(o->result_str, sizeof o->result_str, "%s", res_str(r));
    o->supported = r == sl::Result::eOk;
    sl::FeatureRequirements rq{};
    sl::Result q = slGetFeatureRequirements(f, rq);
    if (q != sl::Result::eOk) {
        if (!o->supported) return;
        snprintf(o->result_str, sizeof o->result_str, "req: %s", res_str(q));
        return;
    }
    o->vulkan_ok = (rq.flags & sl::FeatureRequirementFlags::eVulkanSupported) ? 1 : 0;
    o->hw_sched_required = (rq.flags & sl::FeatureRequirementFlags::eHardwareSchedulingRequired) ? 1 : 0;
    o->vsync_off_required = (rq.flags & sl::FeatureRequirementFlags::eVSyncOffRequired) ? 1 : 0;
    o->max_viewports = rq.maxNumViewports;
    o->driver_detected[0] = rq.driverVersionDetected.major; o->driver_detected[1] = rq.driverVersionDetected.minor; o->driver_detected[2] = rq.driverVersionDetected.build;
    o->driver_required[0] = rq.driverVersionRequired.major; o->driver_required[1] = rq.driverVersionRequired.minor; o->driver_required[2] = rq.driverVersionRequired.build;
    o->os_detected[0] = rq.osVersionDetected.major; o->os_detected[1] = rq.osVersionDetected.minor; o->os_detected[2] = rq.osVersionDetected.build;
    o->os_required[0] = rq.osVersionRequired.major; o->os_required[1] = rq.osVersionRequired.minor; o->os_required[2] = rq.osVersionRequired.build;
    o->vk_graphics_queues = rq.vkNumGraphicsQueuesRequired; o->vk_compute_queues = rq.vkNumComputeQueuesRequired;
    o->vk_opticalflow_queues = rq.vkNumOpticalFlowQueuesRequired;
    join(o->vk_inst_ext, sizeof o->vk_inst_ext, rq.vkInstanceExtensions, rq.vkNumInstanceExtensions);
    join(o->vk_dev_ext, sizeof o->vk_dev_ext, rq.vkDeviceExtensions, rq.vkNumDeviceExtensions);
    join(o->vk_feat12, sizeof o->vk_feat12, rq.vkFeatures12, rq.vkNumFeatures12);
    join(o->vk_feat13, sizeof o->vk_feat13, rq.vkFeatures13, rq.vkNumFeatures13);
}

sl::ViewportHandle vp() { return sl::ViewportHandle(0u); }
sl::ViewportHandle vpn(uint32_t n) { return sl::ViewportHandle(n > 1 ? 1u : n); }   // stereo: viewport = eye

sl::DLSSMode map_mode(DlssQuality q) {
    switch (q) {
    case DLSS_Q_DLAA: return sl::DLSSMode::eDLAA;
    case DLSS_Q_QUALITY: return sl::DLSSMode::eMaxQuality;
    case DLSS_Q_BALANCED: return sl::DLSSMode::eBalanced;
    case DLSS_Q_PERFORMANCE: return sl::DLSSMode::eMaxPerformance;
    case DLSS_Q_ULTRA_PERFORMANCE: return sl::DLSSMode::eUltraPerformance;
    case DLSS_Q_ULTRA_QUALITY: return sl::DLSSMode::eUltraQuality;
    default: return sl::DLSSMode::eOff;
    }
}

sl::Resource make_res(const DlssImage &i) {
    sl::Resource r(sl::ResourceType::eTex2d, (void *)i.image, nullptr, (void *)i.view, (uint32_t)i.layout);
    r.width = i.width; r.height = i.height; r.nativeFormat = (uint32_t)i.format;
    r.mipLevels = 1; r.arrayLayers = 1; r.flags = 0; r.usage = (uint32_t)i.usage;
    return r;
}

// ---- 4x4 helpers (row-major, row-vector convention) ----
void mat_identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.f; }
bool mat_inverse(const float *m, float *o) {   // general 4x4 (cofactor), returns false when singular
    double a[16], inv[16];
    for (int i = 0; i < 16; i++) a[i] = m[i];
    inv[0] = a[5]*a[10]*a[15]-a[5]*a[11]*a[14]-a[9]*a[6]*a[15]+a[9]*a[7]*a[14]+a[13]*a[6]*a[11]-a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15]+a[4]*a[11]*a[14]+a[8]*a[6]*a[15]-a[8]*a[7]*a[14]-a[12]*a[6]*a[11]+a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15]-a[4]*a[11]*a[13]-a[8]*a[5]*a[15]+a[8]*a[7]*a[13]+a[12]*a[5]*a[11]-a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14]+a[4]*a[10]*a[13]+a[8]*a[5]*a[14]-a[8]*a[6]*a[13]-a[12]*a[5]*a[10]+a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15]+a[1]*a[11]*a[14]+a[9]*a[2]*a[15]-a[9]*a[3]*a[14]-a[13]*a[2]*a[11]+a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15]-a[0]*a[11]*a[14]-a[8]*a[2]*a[15]+a[8]*a[3]*a[14]+a[12]*a[2]*a[11]-a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15]+a[0]*a[11]*a[13]+a[8]*a[1]*a[15]-a[8]*a[3]*a[13]-a[12]*a[1]*a[11]+a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14]-a[0]*a[10]*a[13]-a[8]*a[1]*a[14]+a[8]*a[2]*a[13]+a[12]*a[1]*a[10]-a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15]-a[1]*a[7]*a[14]-a[5]*a[2]*a[15]+a[5]*a[3]*a[14]+a[13]*a[2]*a[7]-a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15]+a[0]*a[7]*a[14]+a[4]*a[2]*a[15]-a[4]*a[3]*a[14]-a[12]*a[2]*a[7]+a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15]-a[0]*a[7]*a[13]-a[4]*a[1]*a[15]+a[4]*a[3]*a[13]+a[12]*a[1]*a[7]-a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14]+a[0]*a[6]*a[13]+a[4]*a[1]*a[14]-a[4]*a[2]*a[13]-a[12]*a[1]*a[6]+a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11]+a[1]*a[7]*a[10]+a[5]*a[2]*a[11]-a[5]*a[3]*a[10]-a[9]*a[2]*a[7]+a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11]-a[0]*a[7]*a[10]-a[4]*a[2]*a[11]+a[4]*a[3]*a[10]+a[8]*a[2]*a[7]-a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11]+a[0]*a[7]*a[9]+a[4]*a[1]*a[11]-a[4]*a[3]*a[9]-a[8]*a[1]*a[7]+a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10]-a[0]*a[6]*a[9]-a[4]*a[1]*a[10]+a[4]*a[2]*a[9]+a[8]*a[1]*a[6]-a[8]*a[2]*a[5];
    double det = a[0]*inv[0] + a[1]*inv[4] + a[2]*inv[8] + a[3]*inv[12];
    if (std::fabs(det) < 1e-30) return false;
    for (int i = 0; i < 16; i++) o[i] = (float)(inv[i] / det);
    return true;
}
void set_mat(sl::float4x4 &d, const float *m) { for (int r = 0; r < 4; r++) d.setRow(r, sl::float4(m[r*4], m[r*4+1], m[r*4+2], m[r*4+3])); }

bool slready() { return g.inited && g.device_ok; }

// ---------------- API ----------------

int api_init(const DlssShimInit *in) {
    if (g.inited) return 0;
    if (!in || in->abi != DLSS_SHIM_ABI) return fail("dlss_shim: ABI mismatch");
    g.verbose = in->verbose != 0; g.log = in->log; g.want_sr = in->want_sr != 0; g.want_fg = in->want_fg != 0;
    if (!g.want_sr && !g.want_fg) return fail("dlss_shim: nothing requested");
    std::wstring dir = in->plugin_dir && *in->plugin_dir ? widen(in->plugin_dir) : module_dir();
    // The interposer must be NVIDIA's signed binary (the Streamline guide's rule), unless the development folder is being used on purpose.
    std::wstring ip = dir + L"\\sl.interposer.dll";
    if (GetFileAttributesW(ip.c_str()) == INVALID_FILE_ATTRIBUTES) return fail("sl.interposer.dll not found in the plugin folder (NVIDIA's Streamline binaries are not shipped with the game; see PLAN.md)");
    if (!in->dev_binaries && !sl::security::verifyEmbeddedSignature(ip.c_str())) return fail("sl.interposer.dll has no valid NVIDIA signature (use dev_binaries for the unsigned development build)");
    // delay loaded import: loading it by full path first makes the later import resolve to this very module
    g.interposer = LoadLibraryExW(ip.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g.interposer) return fail("LoadLibrary(sl.interposer.dll) failed: %lu", GetLastError());
    g.px.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)GetProcAddress(g.interposer, "vkGetInstanceProcAddr");
    g.px.get_device_proc_addr = (PFN_vkGetDeviceProcAddr)GetProcAddress(g.interposer, "vkGetDeviceProcAddr");
    if (!g.px.get_instance_proc_addr || !g.px.get_device_proc_addr) return fail("sl.interposer.dll lacks vkGetInstanceProcAddr / vkGetDeviceProcAddr");

    static std::wstring plugin_path, log_path;
    plugin_path = dir;
    static const wchar_t *paths[1];
    paths[0] = plugin_path.c_str();
    std::vector<sl::Feature> feats;
    if (g.want_sr) feats.push_back(sl::kFeatureDLSS);
    if (g.want_fg) { feats.push_back(sl::kFeatureDLSS_G); }
    feats.push_back(sl::kFeatureReflex);   // (Reflex + PCL are cheap and required by frame generation)
    feats.push_back(sl::kFeaturePCL);
    static std::vector<sl::Feature> keep;
    keep = feats;
    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = in->verbose ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    pref.pathsToPlugins = paths; pref.numPathsToPlugins = 1;
    if (in->log_dir && *in->log_dir) { log_path = widen(in->log_dir); pref.pathToLogsAndData = log_path.c_str(); }
    pref.logMessageCallback = SL_LOG;
    // no OTA / downloaded plugins: only the binaries next to the shim are ever loaded
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.featuresToLoad = keep.data(); pref.numFeaturesToLoad = (uint32_t)keep.size();
    pref.applicationId = in->app_id;
    // Production Streamline refuses NGX features with Streamline's temporary id: identify the project instead (engine "custom" + version + GUID).
    // The default GUID is this project's development one; NVIDIA asks for notification (and an id) before a commercial release.
    static std::string engine_version, project_id;
    engine_version = in->engine_version ? in->engine_version : "1.0.0";
    project_id = in->project_id ? in->project_id : "5F0A1B7C-2D4E-4C91-9A3B-7E5D8C1F0A42";
    if (!in->app_id) { pref.engineVersion = engine_version.c_str(); pref.projectId = project_id.c_str(); }
    pref.engine = sl::EngineType::eCustom;
    pref.renderAPI = sl::RenderAPI::eVulkan;
    sl::Result r = slInit(pref);
    if (r != sl::Result::eOk) return fail("slInit failed: %s", res_str(r));
    g.inited = true;
    // instance-level proxies
    VkInstance none = VK_NULL_HANDLE;
    g.px.create_instance = (PFN_vkCreateInstance)g.px.get_instance_proc_addr(none, "vkCreateInstance");
    g.px.create_device = (PFN_vkCreateDevice)g.px.get_instance_proc_addr(none, "vkCreateDevice");
    if (!g.px.create_instance || !g.px.create_device) { g.inited = false; slShutdown(); return fail("interposer returned no vkCreateInstance / vkCreateDevice proxy"); }
    if (const char *e = getenv("LARECOMP_DLSS_JITTER_SIGN")) sscanf(e, "%f,%f", &g.jitter_sign[0], &g.jitter_sign[1]);
    emit(0, "Streamline initialised (SR %d, FG %d), plugins from %ls", g.want_sr, g.want_fg, dir.c_str());
    return 0;
}

void api_shutdown(void) {
    if (!g.inited) return;
    if (g.device_ok && g.want_sr) { slFreeResources(sl::kFeatureDLSS, vpn(0)); slFreeResources(sl::kFeatureDLSS, vpn(1)); }
    slShutdown();
    g.inited = g.device_ok = false;
    g.token = nullptr;
}

const char *api_last_error(void) { return g.err; }
void api_get_proxies(DlssVkProxies *o) { *o = g.px; }

int api_instance_ready(VkInstance inst) {
    if (!g.inited) return fail("instance_ready before init");
    g.px.enum_physical_devices = (PFN_vkEnumeratePhysicalDevices)g.px.get_instance_proc_addr(inst, "vkEnumeratePhysicalDevices");
    g.px.create_win32_surface = g.px.get_instance_proc_addr(inst, "vkCreateWin32SurfaceKHR");
    g.px.destroy_surface = (PFN_vkDestroySurfaceKHR)g.px.get_instance_proc_addr(inst, "vkDestroySurfaceKHR");
    return g.px.enum_physical_devices ? 0 : fail("interposer returned no vkEnumeratePhysicalDevices proxy");
}

int api_query(VkPhysicalDevice phys, DlssShimCaps *c) {
    if (!g.inited) return fail("query before init");
    memset(c, 0, sizeof *c);
    g.phys = phys;
    c->sl_ready = 1;
    snprintf(c->sl_version, sizeof c->sl_version, "%d.%d.%d", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
    if (g.want_sr) fill_req(sl::kFeatureDLSS, &c->sr, phys);
    if (g.want_fg) fill_req(sl::kFeatureDLSS_G, &c->fg, phys);
    fill_req(sl::kFeatureReflex, &c->reflex, phys);
    sl::FeatureVersion v{};
    if (g.want_sr && slGetFeatureVersion(sl::kFeatureDLSS, v) == sl::Result::eOk) snprintf(c->dlss_ngx_version, sizeof c->dlss_ngx_version, "%s", v.versionNGX.toStr().c_str());
    if (g.want_fg && slGetFeatureVersion(sl::kFeatureDLSS_G, v) == sl::Result::eOk) snprintf(c->dlssg_ngx_version, sizeof c->dlssg_ngx_version, "%s", v.versionNGX.toStr().c_str());
    return 0;
}

int api_device_ready(VkInstance inst, VkPhysicalDevice phys, VkDevice dev) {
    if (!g.inited) return fail("device_ready before init");
    g.phys = phys;
    auto gd = g.px.get_device_proc_addr;
#define LOADP(field, name) g.px.field = (PFN_##name)gd(dev, #name)
    LOADP(create_swapchain, vkCreateSwapchainKHR); LOADP(destroy_swapchain, vkDestroySwapchainKHR);
    LOADP(get_swapchain_images, vkGetSwapchainImagesKHR); LOADP(acquire_next_image, vkAcquireNextImageKHR);
    LOADP(queue_present, vkQueuePresentKHR); LOADP(device_wait_idle, vkDeviceWaitIdle);
#undef LOADP
    (void)inst;
    if (!g.px.create_swapchain || !g.px.queue_present || !g.px.acquire_next_image) return fail("interposer returned no swapchain proxies");
    g.device_ok = true;
    return 0;
}

int api_sr_optimal(DlssQuality mode, uint32_t ow, uint32_t oh, uint32_t *rw, uint32_t *rh, uint32_t *minw, uint32_t *minh, uint32_t *maxw, uint32_t *maxh) {
    if (!slready()) return fail("sr_optimal: no device");
    sl::DLSSOptions o{};
    o.mode = map_mode(mode); o.outputWidth = ow; o.outputHeight = oh;
    sl::DLSSOptimalSettings s{};
    sl::Result r = slDLSSGetOptimalSettings(o, s);
    if (r != sl::Result::eOk) return fail("slDLSSGetOptimalSettings: %s", res_str(r));
    if (rw) *rw = s.optimalRenderWidth;
    if (rh) *rh = s.optimalRenderHeight;
    if (minw) *minw = s.renderWidthMin;
    if (minh) *minh = s.renderHeightMin;
    if (maxw) *maxw = s.renderWidthMax;
    if (maxh) *maxh = s.renderHeightMax;
    return 0;
}

int api_frame_begin(uint32_t idx) {
    if (!slready()) return fail("frame_begin: no device");
    g.frame_index = idx;
    g.constants_ok = false;
    sl::Result r = slGetNewFrameToken(g.token, &idx);
    if (r != sl::Result::eOk || !g.token) return fail("slGetNewFrameToken: %s", res_str(r));
    return 0;
}

int api_set_constants(const DlssCamera *c) {
    if (!slready() || !g.token) return fail("set_constants: no frame");
    sl::Constants k{};
    float vtc[16], ctv[16], cpc[16], pcc[16];
    if (c->view_to_clip) memcpy(vtc, c->view_to_clip, 64);
    else {   // reverse infinite Z, row-vector convention: transpose of the column-vector matrix the game builds
        float f = 1.0f / std::tan(c->fov_y * 0.5f), a = c->aspect > 0 ? c->aspect : (float)c->render_w / (float)(c->render_h ? c->render_h : 1);
        memset(vtc, 0, 64);
        vtc[0] = f / a; vtc[5] = f; vtc[11] = -1.f; vtc[14] = c->near_plane;
    }
    if (!mat_inverse(vtc, ctv)) mat_identity(ctv);
    if (c->clip_to_prev_clip) memcpy(cpc, c->clip_to_prev_clip, 64); else mat_identity(cpc);
    if (!mat_inverse(cpc, pcc)) mat_identity(pcc);
    set_mat(k.cameraViewToClip, vtc); set_mat(k.clipToCameraView, ctv);
    set_mat(k.clipToPrevClip, cpc); set_mat(k.prevClipToClip, pcc);
    float eye[16]; mat_identity(eye); set_mat(k.clipToLensClip, eye);
    k.jitterOffset = sl::float2(c->jitter[0] * g.jitter_sign[0], c->jitter[1] * g.jitter_sign[1]);
    k.mvecScale = sl::float2(c->mv_scale[0], c->mv_scale[1]);
    k.cameraPinholeOffset = sl::float2(0.f, 0.f);
    const float z3[3] = {0, 0, 0}, up[3] = {0, 1, 0}, rt[3] = {1, 0, 0}, fw[3] = {0, 0, 1};
    const float *p = c->cam_pos ? c->cam_pos : z3, *u = c->cam_up ? c->cam_up : up, *r2 = c->cam_right ? c->cam_right : rt, *f2 = c->cam_fwd ? c->cam_fwd : fw;
    k.cameraPos = sl::float3(p[0], p[1], p[2]); k.cameraUp = sl::float3(u[0], u[1], u[2]);
    k.cameraRight = sl::float3(r2[0], r2[1], r2[2]); k.cameraFwd = sl::float3(f2[0], f2[1], f2[2]);
    k.cameraNear = c->near_plane;
    k.cameraFar = std::isfinite(c->far_plane) && c->far_plane > c->near_plane && c->far_plane < 1.0e8f ? c->far_plane : 1.0e7f;   // (infinite far: a large finite number)
    k.cameraFOV = c->fov_y;
    k.cameraAspectRatio = c->aspect > 0 ? c->aspect : (float)c->render_w / (float)(c->render_h ? c->render_h : 1);
    k.motionVectorsInvalidValue = std::numeric_limits<float>::quiet_NaN();
    k.depthInverted = c->depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.cameraMotionIncluded = c->mv_includes_camera ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.motionVectors3D = sl::Boolean::eFalse;
    k.reset = c->reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.orthographicProjection = sl::Boolean::eFalse;
    k.motionVectorsDilated = sl::Boolean::eFalse;
    k.motionVectorsJittered = sl::Boolean::eFalse;
    sl::Result r = slSetConstants(k, *g.token, vpn(c->viewport));
    if (r != sl::Result::eOk) return fail("slSetConstants: %s", res_str(r));
    g.constants_ok = true;
    return 0;
}

int api_sr_evaluate(const DlssSrFrame *f) {
    if (!slready() || !g.token) return fail("sr_evaluate: no frame");
    if (!g.constants_ok) return fail("sr_evaluate: set_constants was not called this frame");
    sl::DLSSOptions o{};
    o.mode = map_mode(f->mode);
    o.outputWidth = f->out_w; o.outputHeight = f->out_h;
    o.preExposure = f->pre_exposure > 0 ? f->pre_exposure : 1.f;
    o.exposureScale = 1.f;
    o.colorBuffersHDR = f->hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    o.useAutoExposure = sl::Boolean::eFalse;   // (no exposure texture: Streamline falls back to auto exposure by itself)
    o.dlaaPreset = sl::DLSSPreset::ePresetK; o.qualityPreset = sl::DLSSPreset::ePresetK; o.balancedPreset = sl::DLSSPreset::ePresetK;
    o.performancePreset = sl::DLSSPreset::ePresetM; o.ultraPerformancePreset = sl::DLSSPreset::ePresetL; o.ultraQualityPreset = sl::DLSSPreset::ePresetK;
    const uint32_t vi = f->viewport > 1 ? 1u : f->viewport;
    if (!g.sr_opt_valid[vi] || memcmp(&o.mode, &g.sr_opt[vi].mode, sizeof o.mode) || o.outputWidth != g.sr_opt[vi].outputWidth || o.outputHeight != g.sr_opt[vi].outputHeight ||
        o.preExposure != g.sr_opt[vi].preExposure || o.colorBuffersHDR != g.sr_opt[vi].colorBuffersHDR) {
        sl::Result r = slDLSSSetOptions(vpn(vi), o);
        if (r != sl::Result::eOk) return fail("slDLSSSetOptions: %s", res_str(r));
        g.sr_opt[vi] = o; g.sr_opt_valid[vi] = true;
    }
    sl::Resource rc = make_res(f->color), rd = make_res(f->depth), rm = make_res(f->mv), ro = make_res(f->output);
    sl::Resource rr = make_res(f->reactive), re = make_res(f->exposure);
    sl::Extent ein{0, 0, f->render_w, f->render_h}, eout{0, 0, f->out_w, f->out_h}, e11{0, 0, 1, 1};
    std::vector<sl::ResourceTag> tags;
    tags.reserve(6);
    tags.emplace_back(&rc, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &ein);
    tags.emplace_back(&rd, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &ein);
    tags.emplace_back(&rm, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &ein);
    tags.emplace_back(&ro, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &eout);
    if (f->reactive.view) tags.emplace_back(&rr, sl::kBufferTypeBiasCurrentColorHint, sl::ResourceLifecycle::eValidUntilEvaluate, &ein);
    if (f->exposure.view) tags.emplace_back(&re, sl::kBufferTypeExposure, sl::ResourceLifecycle::eValidUntilEvaluate, &e11);
    sl::Result r = slSetTagForFrame(*g.token, vpn(vi), tags.data(), (uint32_t)tags.size(), (sl::CommandBuffer *)f->cb);
    if (r != sl::Result::eOk) return fail("slSetTagForFrame(SR): %s", res_str(r));
    sl::ViewportHandle v = vpn(vi);
    const sl::BaseStructure *inputs[] = {&v};
    r = slEvaluateFeature(sl::kFeatureDLSS, *g.token, inputs, 1, (sl::CommandBuffer *)f->cb);
    if (r != sl::Result::eOk) return fail("slEvaluateFeature(DLSS): %s", res_str(r));
    return 0;
}

void api_sr_release(void) {
    if (!slready() || !g.want_sr) return;
    slFreeResources(sl::kFeatureDLSS, vpn(0));
    slFreeResources(sl::kFeatureDLSS, vpn(1));
    g.sr_opt_valid[0] = g.sr_opt_valid[1] = false;
}

int api_fg_configure(const DlssFgConfig *c) {
    if (!slready() || !g.want_fg) return fail("fg_configure: frame generation not loaded");
    if (c->reflex_low_latency || c->on) {
        sl::ReflexOptions ro{};
        ro.mode = c->on ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
        sl::Result rr = slReflexSetOptions(ro);
        if (rr != sl::Result::eOk) emit(1, "slReflexSetOptions: %s", res_str(rr));
    }
    sl::DLSSGOptions o{};
    o.mode = c->on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    o.numFramesToGenerate = c->frames_to_generate ? c->frames_to_generate : 1;
    o.numBackBuffers = c->back_buffers;
    o.colorWidth = c->color_w; o.colorHeight = c->color_h; o.mvecDepthWidth = c->mvdepth_w; o.mvecDepthHeight = c->mvdepth_h;
    o.colorBufferFormat = (uint32_t)c->color_fmt; o.mvecBufferFormat = (uint32_t)c->mv_fmt;
    o.depthBufferFormat = (uint32_t)c->depth_fmt; o.hudLessBufferFormat = (uint32_t)c->hudless_fmt;
    sl::Result r = slDLSSGSetOptions(vp(), o);
    if (r != sl::Result::eOk) return fail("slDLSSGSetOptions: %s", res_str(r));
    return 0;
}

int api_fg_tag(const DlssFgFrame *f) {
    if (!slready() || !g.token) return fail("fg_tag: no frame");
    sl::Resource rh = make_res(f->hudless), rd = make_res(f->depth), rm = make_res(f->mv);
    sl::Extent eh{0, 0, f->hudless.width, f->hudless.height}, er{0, 0, f->depth.width, f->depth.height};
    sl::ResourceTag tags[3] = {
        sl::ResourceTag(&rh, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &eh),
        sl::ResourceTag(&rd, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &er),
        sl::ResourceTag(&rm, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &er)};
    sl::Result r = slSetTagForFrame(*g.token, vp(), tags, 3, (sl::CommandBuffer *)f->cb);
    if (r != sl::Result::eOk) return fail("slSetTagForFrame(FG): %s", res_str(r));
    return 0;
}

int api_fg_state(DlssFgState *s) {
    memset(s, 0, sizeof *s);
    if (!slready() || !g.want_fg) { s->result = -1; return -1; }
    sl::DLSSGState st{};
    sl::Result r = slDLSSGGetState(vp(), st, nullptr);
    s->result = (int)r;
    if (r != sl::Result::eOk) return -1;
    s->status = (int)st.status; s->frames_presented_since_last = st.numFramesActuallyPresented;
    s->frames_to_generate_max = st.numFramesToGenerateMax; s->min_width_or_height = st.minWidthOrHeight;
    return 0;
}

int api_marker(DlssMarker m) {
    if (!slready() || !g.token) return -1;
    return slPCLSetMarker((sl::PCLMarker)m, *g.token) == sl::Result::eOk ? 0 : -1;
}
int api_reflex_sleep(void) {
    if (!slready() || !g.token) return -1;
    return slReflexSleep(*g.token) == sl::Result::eOk ? 0 : -1;
}
uint64_t api_vram(void) {
    if (!slready() || !g.want_sr) return 0;
    sl::DLSSState st{};
    return slDLSSGetState(vp(), st) == sl::Result::eOk ? st.estimatedVRAMUsageInBytes : 0;
}

const DlssShimApi g_api = {
    DLSS_SHIM_ABI, api_init, api_shutdown, api_last_error, api_get_proxies, api_instance_ready, api_query, api_device_ready, api_sr_optimal,
    api_frame_begin, api_set_constants, api_sr_evaluate, api_sr_release, api_fg_configure, api_fg_tag, api_fg_state, api_marker, api_reflex_sleep, api_vram};

}  // namespace

extern "C" DLSS_SHIM_EXPORT const DlssShimApi *dlss_shim_get_api(uint32_t abi) { return abi == DLSS_SHIM_ABI ? &g_api : nullptr; }
