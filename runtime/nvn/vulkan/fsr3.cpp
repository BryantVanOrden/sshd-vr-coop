// sshd-quest: AMD FSR 3 backend (temporal upscaler, and frame interpolation) of the temporal interface (temporal.h), through the FidelityFX SDK 2.4.0
// DLLs (amd_fidelityfx_loader_vk.dll + amd_fidelityfx_upscaler_vk.dll + amd_fidelityfx_framegeneration_vk.dll next to the exe; see
// third_party/fidelityfx/README.md). The headers are the SDK's (MIT); the DLLs are AMD's signed binaries (binary redistribution licence, not in git).
// Loaded with LoadLibrary (our exe is built with llvm-mingw; the loader's import library is an MSVC one), so a missing DLL only disables the effect.
#ifdef _WIN32
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <windows.h>
#include "temporal.h"
#include "../../rt.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/api/include/ffx_api.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/api/include/ffx_api_types.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/api/include/ffx_api_loader.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/api/include/vk/ffx_api_vk.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/upscalers/include/ffx_upscale.h"
#include "../../../third_party/fidelityfx/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h"

extern "C" {
extern VkDevice fsr3_vk_device(void);
extern VkPhysicalDevice fsr3_vk_physical_device(void);
}

namespace {

ffxFunctions F;
bool g_loaded, g_tried;
ffxContext g_up;       // eye 0 (the only one outside stereo)
ffxContext g_up1;      // eye 1 (stereo: one upscaler context, so one history, per eye)
ffxContext g_fg;
uint32_t g_rw, g_rh, g_ow, g_oh;

void on_message(uint32_t type, const wchar_t *msg) { LOG("[fsr3] %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg); }

bool load() {
    if (g_tried) return g_loaded;
    g_tried = true;
    char path[520];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof path - 64);
    while (n > 0 && path[n - 1] != '\\' && path[n - 1] != '/') n--;
    snprintf(path + n, sizeof path - n, "amd_fidelityfx_loader_vk.dll");
    HMODULE m = LoadLibraryA(path);
    if (!m) { LOG("[fsr3] %s not found\n", path); return false; }
    F.CreateContext = (PfnFfxCreateContext)GetProcAddress(m, "ffxCreateContext");
    F.DestroyContext = (PfnFfxDestroyContext)GetProcAddress(m, "ffxDestroyContext");
    F.Configure = (PfnFfxConfigure)GetProcAddress(m, "ffxConfigure");
    F.Query = (PfnFfxQuery)GetProcAddress(m, "ffxQuery");
    F.Dispatch = (PfnFfxDispatch)GetProcAddress(m, "ffxDispatch");
    if (!F.CreateContext || !F.Dispatch || !F.DestroyContext || !F.Query) { LOG("[fsr3] loader: entry points missing\n"); return false; }
    g_loaded = true;
    return true;
}

uint32_t ffx_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_R32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_R8_UNORM: return FFX_API_SURFACE_FORMAT_R8_UNORM;
    default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

FfxApiResource res(VkImage img, VkFormat fmt, uint32_t w, uint32_t h, uint32_t usage, uint32_t state) {
    FfxApiResource r = {};
    if (!img) return r;
    r.resource = (void *)img;
    r.state = state;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffx_format(fmt);
    r.description.width = w;
    r.description.height = h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    return r;
}

void transition(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

void destroy_all() {
    if (g_up) F.DestroyContext(&g_up, NULL), g_up = NULL;
    if (g_up1) F.DestroyContext(&g_up1, NULL), g_up1 = NULL;
    if (g_fg) F.DestroyContext(&g_fg, NULL), g_fg = NULL;
}

bool fsr3_init(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int eye) {
    if (!load()) return false;
    if (vkDeviceWaitIdle(fsr3_vk_device()) != VK_SUCCESS) return false;
    ffxContext &up = eye ? g_up1 : g_up;
    if (up) F.DestroyContext(&up, NULL), up = NULL;
    ffxCreateContextDescUpscale cu = {};
    cu.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cu.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (getenv("LARECOMP_SSHD_FSR3_DEBUG")) cu.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    cu.maxRenderSize = {rw, rh};
    cu.maxUpscaleSize = {ow, oh};
    cu.fpMessage = on_message;
    ffxCreateBackendVKDesc bk = {};
    bk.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    bk.deviceContext.vkDevice = fsr3_vk_device();
    bk.deviceContext.vkPhysicalDevice = fsr3_vk_physical_device();
    bk.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
    ffxCreateContextDescUpscaleVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.version = FFX_UPSCALER_VERSION;
    cu.header.pNext = &bk.header;
    bk.header.pNext = &ver.header;
    ffxReturnCode_t rc = F.CreateContext(&up, &cu.header, NULL);
    if (rc != FFX_API_RETURN_OK) { LOG("[fsr3] upscaler context (eye %d) failed: %u\n", eye, rc); up = NULL; return false; }
    g_rw = rw, g_rh = rh, g_ow = ow, g_oh = oh;
    return true;
}

int fsr3_phase_count(uint32_t rw, uint32_t ow) {
    float ratio = rw ? (float)ow / (float)rw : 1.0f;
    int n = (int)lroundf(8.0f * ratio * ratio);  // AMD's formula: 8 * (display / render)^2
    return n < 8 ? 8 : n;
}

float halton(int i, int b) {
    float f = 1.0f, r = 0.0f;
    while (i > 0) { f /= (float)b; r += f * (float)(i % b); i /= b; }
    return r;
}
bool fsr3_jitter(int index, int phases, float *x, float *y) {
    (void)phases;
    *x = halton(index + 1, 2) - 0.5f;
    *y = halton(index + 1, 3) - 0.5f;
    return true;
}

bool fsr3_upscale(const TemporalInputs *in) {
    ffxContext &up = in->eye ? g_up1 : g_up;
    if (!up) return false;
    VkCommandBuffer cb = in->cb;
    // inputs go through SHADER_READ_ONLY (the SDK's contract), the output stays GENERAL (UAV)
    VkImage ins[3] = {in->color, in->depth, in->mv};
    for (VkImage i : ins) transition(cb, i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = cb;
    d.color = res(in->color, in->color_fmt, in->render_w, in->render_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.depth = res(in->depth, in->depth_fmt, in->render_w, in->render_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = res(in->mv, in->mv_fmt, in->render_w, in->render_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.output = res(in->output, in->output_fmt, in->out_w, in->out_h, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset = {in->jitter_px[0], in->jitter_px[1]};
    d.motionVectorScale = {1.0f, 1.0f};  // pixels
    d.renderSize = {in->render_w, in->render_h};
    d.upscaleSize = {in->out_w, in->out_h};
    d.enableSharpening = false;
    d.sharpness = 0.0f;
    d.frameTimeDelta = in->frame_time_ms;
    d.preExposure = in->pre_exposure > 0 ? in->pre_exposure : 1.0f;
    d.reset = in->reset;
    d.cameraNear = in->near_plane;
    d.cameraFar = in->far_plane;
    d.cameraFovAngleVertical = in->fov_y;
    d.viewSpaceToMetersFactor = in->units_to_meters;
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    ffxReturnCode_t rc = F.Dispatch(&up, &d.header);
    for (VkImage i : ins) transition(cb, i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    if (rc != FFX_API_RETURN_OK) { LOG("[fsr3] upscale dispatch: %u\n", rc); return false; }
    return true;
}

// ---- frame interpolation (no swapchain context: FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY; we present the generated image ourselves)
bool g_fg_ok;
uint32_t g_fg_ow, g_fg_oh;

bool fsr3_fg_init(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, VkFormat back_fmt, VkFormat hudless_fmt) {
    if (!load()) return false;
    if (vkDeviceWaitIdle(fsr3_vk_device()) != VK_SUCCESS) return false;
    if (g_fg) F.DestroyContext(&g_fg, NULL), g_fg = NULL;
    g_fg_ok = false;
    ffxCreateContextDescFrameGeneration cf = {};
    cf.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    cf.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (getenv("LARECOMP_SSHD_FSR3_DEBUG")) cf.flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;
    cf.displaySize = {ow, oh};
    cf.maxRenderSize = {rw, rh};
    cf.backBufferFormat = ffx_format(back_fmt);
    ffxCreateContextDescFrameGenerationHudless hl = {};
    hl.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hl.hudlessBackBufferFormat = ffx_format(hudless_fmt);
    ffxCreateBackendVKDesc bk = {};
    bk.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    bk.deviceContext.vkDevice = fsr3_vk_device();
    bk.deviceContext.vkPhysicalDevice = fsr3_vk_physical_device();
    bk.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
    ffxCreateContextDescFrameGenerationVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.version = FFX_FRAMEGENERATION_VERSION;
    cf.header.pNext = &hl.header;
    hl.header.pNext = &bk.header;
    bk.header.pNext = &ver.header;
    ffxReturnCode_t rc = F.CreateContext(&g_fg, &cf.header, NULL);
    if (rc != FFX_API_RETURN_OK) { LOG("[fsr3] frame generation context failed: %u\n", rc); g_fg = NULL; return false; }
    g_fg_ok = true;
    g_fg_ow = ow, g_fg_oh = oh;
    return true;
}

bool fsr3_interpolate(const TemporalFgInputs *in) {
    if (!g_fg || !g_fg_ok) return false;
    VkCommandBuffer cb = in->cb;
    VkImage ins[4] = {in->depth, in->mv, in->hudless, in->current};
    for (VkImage i : ins) transition(cb, i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    FfxApiResource hudless = res(in->hudless, in->hudless_fmt, in->out_w, in->out_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    ffxConfigureDescFrameGeneration cfg = {};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = NULL;
    cfg.frameGenerationEnabled = true;
    cfg.allowAsyncWorkloads = false;
    cfg.HUDLessColor = hudless;
    cfg.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    cfg.onlyPresentGenerated = false;
    cfg.generationRect = {0, 0, (int32_t)in->out_w, (int32_t)in->out_h};
    cfg.frameID = in->frame_index;
    ffxReturnCode_t rc = F.Configure(&g_fg, &cfg.header);
    bool ok = rc == FFX_API_RETURN_OK;
    if (!ok) LOG("[fsr3] frame generation configure: %u\n", rc);
    if (ok) {
        ffxDispatchDescFrameGenerationPrepareV2 p = {};
        p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        p.frameID = in->frame_index;
        p.flags = 0;
        p.commandList = cb;
        p.renderSize = {in->render_w, in->render_h};
        p.jitterOffset = {in->jitter_px[0], in->jitter_px[1]};
        p.motionVectorScale = {1.0f, 1.0f};
        p.frameTimeDelta = in->frame_time_ms;
        p.reset = in->reset;
        p.cameraNear = in->near_plane;
        p.cameraFar = in->far_plane;
        p.cameraFovAngleVertical = in->fov_y;
        p.viewSpaceToMetersFactor = in->units_to_meters;
        p.depth = res(in->depth, VK_FORMAT_R32_SFLOAT, in->render_w, in->render_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        p.motionVectors = res(in->mv, VK_FORMAT_R16G16_SFLOAT, in->render_w, in->render_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        memcpy(p.cameraPosition, in->cam_pos, 12), memcpy(p.cameraUp, in->cam_up, 12), memcpy(p.cameraRight, in->cam_right, 12), memcpy(p.cameraForward, in->cam_fwd, 12);
        rc = F.Dispatch(&g_fg, &p.header);
        ok = rc == FFX_API_RETURN_OK;
        if (!ok) LOG("[fsr3] frame generation prepare: %u\n", rc);
    }
    if (ok) {
        ffxDispatchDescFrameGeneration d = {};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        d.commandList = cb;
        d.presentColor = res(in->current, in->current_fmt, in->out_w, in->out_h, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.outputs[0] = res(in->output, in->output_fmt, in->out_w, in->out_h, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        d.numGeneratedFrames = 1;
        d.reset = in->reset;
        d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        d.generationRect = {0, 0, (int32_t)in->out_w, (int32_t)in->out_h};
        d.frameID = in->frame_index;
        rc = F.Dispatch(&g_fg, &d.header);
        ok = rc == FFX_API_RETURN_OK;
        if (!ok) LOG("[fsr3] frame generation dispatch: %u\n", rc);
    }
    for (VkImage i : ins) transition(cb, i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    return ok;
}

void fsr3_shutdown() { destroy_all(); }

const TemporalBackend backend_ = {"fsr3", fsr3_init, fsr3_phase_count, fsr3_jitter, fsr3_upscale, fsr3_fg_init, fsr3_interpolate, fsr3_shutdown};

}  // namespace

extern "C" const TemporalBackend *fsr3_backend(void) { return load() ? &backend_ : NULL; }
#else
#include "temporal.h"
extern "C" const TemporalBackend *fsr3_backend(void) { return NULL; }
#endif
