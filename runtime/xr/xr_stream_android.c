// sshd-quest compute streaming, host side on Android: the HEVC encoder (see xr_stream_android.h). The Windows host copies both eye images into system memory for NVENC; here the
// pair never leaves the GPU: it is blitted side by side into a Vulkan swapchain created on the INPUT SURFACE of an NDK AMediaCodec hardware encoder (surface mode,
// COLOR_FormatSurface), so the colour conversion and the encode are the SoC's. The output side is a thread of ours with synchronous dequeueOutputBuffer (no codec callbacks: the
// NDK runs those on the looper that also serves our own calls, see android_decode.c).
// Switches: LARECOMP_SSHD_STREAM_CODEC_NAME=<name> (force a codec by name), _KEY_SECS (key frame interval, 2).
#if defined(__ANDROID__) && defined(SSHD_STREAM_HOST)
#include "xr_stream_android.h"

#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../platform/android_codec.h"

#define XA_MAXIMG 64   // (the codec surface asks for at least 34 images)
#define NSL 3     // frames in flight (command buffer, fence, acquire semaphore)
#define NREC 64   // submit times kept for matching the codec's presentation times

struct XaEnc {
    AMediaCodec *codec;
    ANativeWindow *win;
    char name[96];
    int w, h, fps, kbps;
    XaOut cb;
    void *user;
    // Vulkan
    VkSurfaceKHR surf;
    VkSwapchainKHR sc;
    VkFormat fmt;
    uint32_t nimg;
    VkImage img[XA_MAXIMG];
    VkSemaphore rel[XA_MAXIMG];
    VkCommandPool pool;
    VkCommandBuffer cmd[NSL];
    VkFence fence[NSL];
    VkSemaphore acq[NSL];
    uint32_t slot;
    bool vk_ok;
    // output thread
    pthread_t th;
    bool th_started;
    _Atomic bool stop, want_key;
    _Atomic int req_kbps;
    uint8_t *cfg;       // the codec's parameter sets (VPS / SPS / PPS)
    size_t cfg_n;
    uint8_t *joined;    // cfg + key frame
    size_t joined_cap;
    // matching
    uint64_t sub_ns[NREC], nsub;
    int64_t off_ns;     // codec presentation time minus our submit time (learned from the first picture)
    bool off_set;
    _Atomic uint64_t in, out, unmatched;
    double off_ms;
};

static uint64_t now_ns(void) { return codec_now_ns(); }

// ------------------------------------------------------------------ encoder output
static bool starts_with_vps(const uint8_t *d, size_t n) {
    size_t i = n > 4 && d[2] == 1 ? 3 : (n > 5 && d[2] == 0 && d[3] == 1 ? 4 : 0);
    return i && i < n && ((d[i] >> 1) & 0x3f) == 32;
}
static void deliver(XaEnc *e, const uint8_t *d, size_t n, bool key, int64_t pts_us) {
    uint64_t out_ns = now_ns();
    // which submit is this? (the codec stamps the picture with the buffer queue's timestamp: the time of the present, on the same monotonic clock; a constant offset is learned)
    uint64_t have = e->nsub < NREC ? e->nsub : NREC, base = e->nsub - have;
    uint64_t best = 0;
    int64_t bd = INT64_MAX;
    if (!e->off_set && have) { e->off_ns = pts_us * 1000 - (int64_t)e->sub_ns[base % NREC]; e->off_set = true; e->off_ms = (double)e->off_ns / 1e6; }
    for (uint64_t i = base; i < e->nsub; i++) {
        int64_t d2 = pts_us * 1000 - e->off_ns - (int64_t)e->sub_ns[i % NREC];
        if (d2 < 0) d2 = -d2;
        if (d2 < bd) bd = d2, best = i;
    }
    uint64_t sub_ns = have ? e->sub_ns[best % NREC] : out_ns;
    if (!have || bd > 40000000) atomic_fetch_add(&e->unmatched, 1);
    atomic_fetch_add(&e->out, 1);
    if (key && e->cfg_n && !starts_with_vps(d, n)) {
        if (e->joined_cap < e->cfg_n + n) { e->joined_cap = (e->cfg_n + n) * 2; e->joined = realloc(e->joined, e->joined_cap); }
        memcpy(e->joined, e->cfg, e->cfg_n);
        memcpy(e->joined + e->cfg_n, d, n);
        e->cb(e->user, e->joined, e->cfg_n + n, true, sub_ns, out_ns);
    } else e->cb(e->user, d, n, key, sub_ns, out_ns);
}
static void *out_thread(void *u) {
    XaEnc *e = (XaEnc *)u;
    pthread_setname_np(pthread_self(), "sshd-stream-enc");
    while (!atomic_load(&e->stop)) {
        if (atomic_exchange(&e->want_key, false)) {
            AMediaFormat *p = AMediaFormat_new();
            AMediaFormat_setInt32(p, "request-sync", 0);
            AMediaCodec_setParameters(e->codec, p);
            AMediaFormat_delete(p);
        }
        int kb = atomic_exchange(&e->req_kbps, 0);
        if (kb > 0) {
            AMediaFormat *p = AMediaFormat_new();
            AMediaFormat_setInt32(p, "video-bitrate", kb * 1000);
            media_status_t s = AMediaCodec_setParameters(e->codec, p);
            AMediaFormat_delete(p);
            LOG("[sshd_stream] encoder: bitrate -> %d kbit/s (%s)\n", kb, s == AMEDIA_OK ? "ok" : "refused");
        }
        AMediaCodecBufferInfo info;
        ssize_t i = AMediaCodec_dequeueOutputBuffer(e->codec, &info, 5000);
        if (i >= 0) {
            size_t cap = 0;
            uint8_t *p = AMediaCodec_getOutputBuffer(e->codec, (size_t)i, &cap);
            if (p && info.size > 0 && (size_t)info.offset + (size_t)info.size <= cap) {
                p += info.offset;
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                    free(e->cfg);
                    e->cfg = malloc((size_t)info.size);
                    memcpy(e->cfg, p, (size_t)info.size);
                    e->cfg_n = (size_t)info.size;
                    LOG("[sshd_stream] encoder: parameter sets %d bytes\n", (int)info.size);
                } else deliver(e, p, (size_t)info.size, (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0, info.presentationTimeUs);
            }
            AMediaCodec_releaseOutputBuffer(e->codec, (size_t)i, false);
        } else if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *f = AMediaCodec_getOutputFormat(e->codec);
            LOG("[sshd_stream] encoder: output format %s\n", f ? AMediaFormat_toString(f) : "?");
            if (f) AMediaFormat_delete(f);
        }
    }
    return NULL;
}

// ------------------------------------------------------------------ Vulkan side: the swapchain on the codec's surface
static bool vk_side(XaEnc *e, VkFormat src_fmt) {
    VkAndroidSurfaceCreateInfoKHR si = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = e->win};
    VkResult r = vkCreateAndroidSurfaceKHR(g_vk.inst, &si, NULL, &e->surf);
    if (r != VK_SUCCESS) { LOG("[sshd_stream] encoder: vkCreateAndroidSurfaceKHR failed (%d)\n", (int)r); return false; }
    VkBool32 sup = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, e->surf, &sup);
    if (!sup) { LOG("[sshd_stream] encoder: the game's queue family cannot present to the codec surface\n"); return false; }
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, e->surf, &caps);
    uint32_t nf = 0;
    VkSurfaceFormatKHR fm[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, e->surf, &nf, NULL);
    if (nf > 32) nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, e->surf, &nf, fm);
    // the same bytes as the game's image where possible (a blit between UNORM and sRGB would change the values): same format, else the same family with red / blue swapped
    VkFormat swapped = src_fmt == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_B8G8R8A8_UNORM : src_fmt == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_R8G8B8A8_UNORM
                     : src_fmt == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_B8G8R8A8_SRGB : src_fmt == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_UNDEFINED;
    int pick = -1;
    char list[400] = "";
    for (uint32_t i = 0; i < nf; i++) {
        size_t l = strlen(list);
        snprintf(list + l, sizeof list - l, "%d/%d ", (int)fm[i].format, (int)fm[i].colorSpace);
        if (fm[i].format == src_fmt && pick < 0) pick = (int)i;
    }
    for (uint32_t i = 0; i < nf && pick < 0; i++) if (fm[i].format == swapped) pick = (int)i;
    for (uint32_t i = 0; i < nf && pick < 0; i++) if (fm[i].format == VK_FORMAT_R8G8B8A8_UNORM) pick = (int)i;
    LOG("[sshd_stream] encoder: codec surface formats (format/colorspace): %s| game eye format %d -> %s; caps: images %u..%u, extent %ux%u, usage 0x%x, alpha 0x%x\n", list, (int)src_fmt,
        pick >= 0 ? "picked" : "NONE", caps.minImageCount, caps.maxImageCount, caps.currentExtent.width, caps.currentExtent.height, (unsigned)caps.supportedUsageFlags,
        (unsigned)caps.supportedCompositeAlpha);
    if (pick < 0) return false;
    e->fmt = fm[pick].format;
    VkCompositeAlphaFlagBitsKHR ca = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                   : (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR : VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    uint32_t want = 4;   // (raised to the surface's minimum)
    if (want < caps.minImageCount) want = caps.minImageCount;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
    VkSwapchainCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = e->surf, .minImageCount = want, .imageFormat = fm[pick].format,
                                   .imageColorSpace = fm[pick].colorSpace, .imageExtent = {(uint32_t)e->w, (uint32_t)e->h}, .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                   .preTransform = caps.currentTransform, .compositeAlpha = ca, .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    r = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &e->sc);
    if (r != VK_SUCCESS) { LOG("[sshd_stream] encoder: vkCreateSwapchainKHR %dx%d failed (%d)\n", e->w, e->h, (int)r); return false; }
    vkGetSwapchainImagesKHR(g_vk.dev, e->sc, &e->nimg, NULL);
    if (e->nimg > XA_MAXIMG) e->nimg = XA_MAXIMG;
    vkGetSwapchainImagesKHR(g_vk.dev, e->sc, &e->nimg, e->img);
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    if (vkCreateCommandPool(g_vk.dev, &pi, NULL, &e->pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = e->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NSL};
    if (vkAllocateCommandBuffers(g_vk.dev, &ai, e->cmd) != VK_SUCCESS) return false;
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    for (int i = 0; i < NSL; i++) if (vkCreateFence(g_vk.dev, &fci, NULL, &e->fence[i]) != VK_SUCCESS || vkCreateSemaphore(g_vk.dev, &sci, NULL, &e->acq[i]) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < e->nimg; i++) if (vkCreateSemaphore(g_vk.dev, &sci, NULL, &e->rel[i]) != VK_SUCCESS) return false;
    LOG("[sshd_stream] encoder: swapchain on the codec surface: %u images %dx%d format %d, FIFO\n", e->nimg, e->w, e->h, (int)e->fmt);
    e->vk_ok = true;
    return true;
}
static void vk_side_free(XaEnc *e) {
    if (e->surf || e->sc || e->pool) vkDeviceWaitIdle(g_vk.dev);
    for (int i = 0; i < NSL; i++) {
        if (e->fence[i]) vkDestroyFence(g_vk.dev, e->fence[i], NULL);
        if (e->acq[i]) vkDestroySemaphore(g_vk.dev, e->acq[i], NULL);
    }
    for (uint32_t i = 0; i < e->nimg; i++) if (e->rel[i]) vkDestroySemaphore(g_vk.dev, e->rel[i], NULL);
    if (e->pool) vkDestroyCommandPool(g_vk.dev, e->pool, NULL);
    if (e->sc) vkDestroySwapchainKHR(g_vk.dev, e->sc, NULL);
    if (e->surf) vkDestroySurfaceKHR(g_vk.inst, e->surf, NULL);
    e->vk_ok = false;
}

// ------------------------------------------------------------------ open / close
XaEnc *xa_open(int w, int h, int fps, int kbps, XaOut cb, void *user, char *codec_name, size_t name_cap, char *why, size_t why_cap) {
    XaEnc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->w = w, e->h = h, e->fps = fps, e->kbps = kbps, e->cb = cb, e->user = user;
    const char *forced = getenv("LARECOMP_SSHD_STREAM_CODEC_NAME");
    char sum[400] = "";
    if (forced && *forced) snprintf(e->name, sizeof e->name, "%s", forced);
    else codec_pick("video/hevc", 1, w, h, fps, e->name, sizeof e->name, sum, sizeof sum);
    e->codec = codec_create("video/hevc", 1, e->name);
    if (!e->codec) { snprintf(why, why_cap, "no HEVC encoder (%s)", e->name); free(e); return NULL; }
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, "mime", "video/hevc");
    AMediaFormat_setInt32(f, "width", w);
    AMediaFormat_setInt32(f, "height", h);
    AMediaFormat_setInt32(f, "bitrate", kbps * 1000);
    AMediaFormat_setInt32(f, "frame-rate", fps);
    const char *ks = getenv("LARECOMP_SSHD_STREAM_KEY_SECS");
    AMediaFormat_setInt32(f, "i-frame-interval", ks && atoi(ks) > 0 ? atoi(ks) : 2);
    AMediaFormat_setInt32(f, "color-format", 0x7F000789);   // COLOR_FormatSurface
    AMediaFormat_setInt32(f, "bitrate-mode", 2);            // CBR
    AMediaFormat_setInt32(f, "low-latency", 1);
    AMediaFormat_setInt32(f, "latency", 1);
    AMediaFormat_setInt32(f, "priority", 0);                // real time
    AMediaFormat_setInt32(f, "operating-rate", fps);
    AMediaFormat_setInt32(f, "profile", 1);                 // HEVC Main
    const char *cr = getenv("LARECOMP_SSHD_STREAM_RANGE");   // 1 full (default), 2 limited
    AMediaFormat_setInt32(f, "color-standard", 1);          // BT.709
    AMediaFormat_setInt32(f, "color-range", cr && atoi(cr) == 2 ? 2 : 1);
    AMediaFormat_setInt32(f, "color-transfer", 3);
    media_status_t s = AMediaCodec_configure(e->codec, f, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(f);
    if (s != AMEDIA_OK) {
        snprintf(why, why_cap, "configure %dx%d %d kbit/s failed (%d) on %s", w, h, kbps, (int)s, e->name);
        AMediaCodec_delete(e->codec), free(e);
        return NULL;
    }
    if (AMediaCodec_createInputSurface(e->codec, &e->win) != AMEDIA_OK || !e->win) {
        snprintf(why, why_cap, "createInputSurface failed on %s", e->name);
        AMediaCodec_delete(e->codec), free(e);
        return NULL;
    }
    if (AMediaCodec_start(e->codec) != AMEDIA_OK) {
        snprintf(why, why_cap, "start failed on %s", e->name);
        ANativeWindow_release(e->win), AMediaCodec_delete(e->codec), free(e);
        return NULL;
    }
    snprintf(codec_name, name_cap, "%s", e->name);
    LOG("[sshd_stream] encoder: %s HEVC %dx%d, %d fps, %d kbit/s CBR, surface input, low latency, BT.709\n", e->name, w, h, fps, kbps);
    atomic_store(&e->stop, false);
    if (pthread_create(&e->th, NULL, out_thread, e) == 0) e->th_started = true;
    return e;
}
void xa_close(XaEnc *e) {
    if (!e) return;
    atomic_store(&e->stop, true);
    if (e->th_started) pthread_join(e->th, NULL);
    vk_side_free(e);
    AMediaCodec_stop(e->codec);
    ANativeWindow_release(e->win);
    AMediaCodec_delete(e->codec);
    free(e->cfg), free(e->joined), free(e);
}
void xa_request_key(XaEnc *e) { if (e) atomic_store(&e->want_key, true); }
void xa_set_bitrate(XaEnc *e, int kbps) { if (e && kbps > 0) { e->kbps = kbps; atomic_store(&e->req_kbps, kbps); } }
void xa_stats(XaEnc *e, uint64_t *in, uint64_t *out, uint64_t *unmatched, double *off_ms) {
    *in = atomic_load(&e->in), *out = atomic_load(&e->out), *unmatched = atomic_load(&e->unmatched), *off_ms = e->off_ms;
}

// ------------------------------------------------------------------ one pair
static void barrier_img(VkCommandBuffer cb, VkImage im, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da, .oldLayout = from, .newLayout = to,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im,
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}
int xa_submit(XaEnc *e, TexBackend *left, TexBackend *right, bool flip, uint64_t *ts_ns, float *cpu_ms) {
    uint64_t t0 = now_ns();
    if (!e->vk_ok && !vk_side(e, left->format)) { vk_side_free(e); return -1; }
    uint32_t k = e->slot;
    if (vkGetFenceStatus(g_vk.dev, e->fence[k]) != VK_SUCCESS) return 0;
    uint32_t idx = 0;
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, e->sc, 0, e->acq[k], VK_NULL_HANDLE, &idx);
    if (r == VK_NOT_READY || r == VK_TIMEOUT) return 0;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[sshd_stream] encoder: acquire failed (%d)\n", (int)r); return -1; }
    VkCommandBuffer cb = e->cmd[k];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);   // (every game image lives in GENERAL: vk.h)
    barrier_img(cb, e->img[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    TexBackend *eye[2] = {left, right};
    int hw = e->w / 2;
    for (int i = 0; i < 2; i++) {
        int y0 = flip ? e->h : 0, y1 = flip ? 0 : e->h;
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)eye[i]->width, (int32_t)eye[i]->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{i * hw, y0, 0}, {i * hw + hw, y1, 1}}};
        bool same = (int)eye[i]->width == hw && (int)eye[i]->height == e->h;
        vkCmdBlitImage(cb, eye[i]->image, VK_IMAGE_LAYOUT_GENERAL, e->img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    barrier_img(cb, e->img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cb);
    vkResetFences(g_vk.dev, 1, &e->fence[k]);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &e->acq[k], .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &cb,
                       .signalSemaphoreCount = 1, .pSignalSemaphores = &e->rel[idx]};
    if (vkQueueSubmit(g_vk.queue, 1, &si, e->fence[k]) != VK_SUCCESS) { LOG("[sshd_stream] encoder: submit failed\n"); return -1; }
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &e->rel[idx], .swapchainCount = 1, .pSwapchains = &e->sc, .pImageIndices = &idx};
    uint64_t tp = now_ns();
    r = vkQueuePresentKHR(g_vk.queue, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[sshd_stream] encoder: present failed (%d)\n", (int)r); return -1; }
    e->sub_ns[e->nsub++ % NREC] = tp;
    atomic_fetch_add(&e->in, 1);
    e->slot = (k + 1) % NSL;
    *ts_ns = tp;
    *cpu_ms = (float)(now_ns() - t0) / 1e6f;
    return 1;
}
#endif
