// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
#include "../../settings.h"
#include "../astc.h"
#include "../custom_tex.h"
#include "../renderer.h"
#include "../texpatch.h"
#include "scale_size.h"

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one, remap; } VkFmt;  // (remap: REMAP_*, in the sampled view)

// DEPTH24_STENCIL8 as itself where the GPU has it for everything the game does with depth (NVIDIA, Intel): half the
// bytes of D32_SFLOAT_S8_UINT (4 instead of 8 per pixel) for every depth test, clear and copy - the game copies its
// full-size depth twice a frame. AMD has no D24S8 attachments: D32S8 there (and on Metal). LARECOMP_VK_D24=0: D32S8.
static VkFormat depth24_stencil8(void) {
    static VkFormat f;
    if (!f) {
        const char *e = getenv("LARECOMP_VK_D24");
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        bool ok = (p.optimalTilingFeatures & want) == want && !(e && !atoi(e));
        f = ok ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        LOG("[vk] depth24 stencil8: %s\n", ok ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT");
    }
    return f;
}

static VkFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (VkFmt){VK_FORMAT_R8_UNORM};
    case 0x02: return (VkFmt){VK_FORMAT_R8_SNORM};
    case 0x03: return (VkFmt){VK_FORMAT_R8_UINT};
    case 0x04: return (VkFmt){VK_FORMAT_R8_SINT};
    case 0x05: return (VkFmt){VK_FORMAT_R16_SFLOAT};
    case 0x06: return (VkFmt){VK_FORMAT_R16_UNORM};
    case 0x07: return (VkFmt){VK_FORMAT_R16_SNORM};
    case 0x08: return (VkFmt){VK_FORMAT_R16_UINT};
    case 0x09: return (VkFmt){VK_FORMAT_R16_SINT};
    case 0x0A: return (VkFmt){VK_FORMAT_R32_SFLOAT};
    case 0x0B: return (VkFmt){VK_FORMAT_R32_UINT};
    case 0x0C: return (VkFmt){VK_FORMAT_R32_SINT};
    case 0x0D: return (VkFmt){VK_FORMAT_R8G8_UNORM};
    case 0x0E: return (VkFmt){VK_FORMAT_R8G8_SNORM};
    case 0x0F: return (VkFmt){VK_FORMAT_R8G8_UINT};
    case 0x10: return (VkFmt){VK_FORMAT_R8G8_SINT};
    case 0x11: return (VkFmt){VK_FORMAT_R16G16_SFLOAT};
    case 0x12: return (VkFmt){VK_FORMAT_R16G16_UNORM};
    case 0x13: return (VkFmt){VK_FORMAT_R16G16_SNORM};
    case 0x14: return (VkFmt){VK_FORMAT_R16G16_UINT};
    case 0x15: return (VkFmt){VK_FORMAT_R16G16_SINT};
    case 0x16: return (VkFmt){VK_FORMAT_R32G32_SFLOAT};
    case 0x17: return (VkFmt){VK_FORMAT_R32G32_UINT};
    case 0x18: return (VkFmt){VK_FORMAT_R32G32_SINT};
    case 0x19: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    case 0x26: return (VkFmt){VK_FORMAT_R8G8B8A8_SNORM};
    case 0x27: return (VkFmt){VK_FORMAT_R8G8B8A8_UINT};
    case 0x28: return (VkFmt){VK_FORMAT_R8G8B8A8_SINT};
    case 0x29: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT};
    case 0x2A: return (VkFmt){VK_FORMAT_R16G16B16A16_UNORM};
    case 0x2B: return (VkFmt){VK_FORMAT_R16G16B16A16_SNORM};
    case 0x2C: return (VkFmt){VK_FORMAT_R16G16B16A16_UINT};
    case 0x2D: return (VkFmt){VK_FORMAT_R16G16B16A16_SINT};
    case 0x2E: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT};
    case 0x2F: return (VkFmt){VK_FORMAT_R32G32B32A32_UINT};
    case 0x30: return (VkFmt){VK_FORMAT_R32G32B32A32_SINT};
    case 0x31: return (VkFmt){VK_FORMAT_S8_UINT};
    case 0x32: return (VkFmt){VK_FORMAT_D16_UNORM};
    case 0x33: return (VkFmt){VK_FORMAT_D32_SFLOAT};  // DEPTH24 (as on Metal: no 24-bit depth there)
    case 0x34: return (VkFmt){VK_FORMAT_D32_SFLOAT};
    case 0x35: return (VkFmt){depth24_stencil8()};
    case 0x36: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x37: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB, 0, 1};
    case 0x38: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB};
    // The 16-bit formats: NVN names their channels from the low bits up, as DXGI and Metal do (RGB565: red in bits 0-4,
    // RGBA4: red 0-3 ... alpha 12-15, BGR5A1: blue 0-4 ... alpha 15, A1BGR5: alpha 0 ... red 11-15). devkitPro/deko3d
    // source/maxwell/format_traits.inc: RGB565 is the hardware's B5G6R5 read R,G,B and doesn't render natively, BGR565 /
    // BGR5A1 render as the DXGI-ordered B5G6R5 / B5G5R5A1. Vulkan names them from the high bits: the nearest core format,
    // its channels put back in the view (remap, vk_view). Read with red in the high bits before: RGB565 brown wood was
    // blue.
    case 0x39: return (VkFmt){VK_FORMAT_R4G4B4A4_UNORM_PACK16, 0, 0, REMAP_REVERSE};  // RGBA4
    case 0x3A: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 1, REMAP_SWAP_RB};  // RGB5
    case 0x3B: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 0, REMAP_SWAP_RB};  // RGB5A1
    case 0x3C: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16, 0, 0, REMAP_SWAP_RB};    // RGB565
    case 0x3D: return (VkFmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    case 0x3E: return (VkFmt){VK_FORMAT_A2B10G10R10_UINT_PACK32};
    case 0x3F: return (VkFmt){VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    case 0x40: return (VkFmt){VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
    case 0x41: case 0x42: return (VkFmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
    case 0x43: return (VkFmt){VK_FORMAT_BC2_UNORM_BLOCK};
    case 0x44: return (VkFmt){VK_FORMAT_BC3_UNORM_BLOCK};
    case 0x45: case 0x46: return (VkFmt){VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
    case 0x47: return (VkFmt){VK_FORMAT_BC2_SRGB_BLOCK};
    case 0x48: return (VkFmt){VK_FORMAT_BC3_SRGB_BLOCK};
    case 0x49: return (VkFmt){VK_FORMAT_BC4_UNORM_BLOCK};
    case 0x4A: return (VkFmt){VK_FORMAT_BC4_SNORM_BLOCK};
    case 0x4B: return (VkFmt){VK_FORMAT_BC5_UNORM_BLOCK};
    // 0x4C = signed RGTC2; LARECOMP_BC5_UNORM=1 decodes it unsigned (see metal.m)
    case 0x4C: return (VkFmt){getenv("LARECOMP_BC5_UNORM") ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK};
    case 0x4D: return (VkFmt){VK_FORMAT_BC7_UNORM_BLOCK};
    case 0x4E: return (VkFmt){VK_FORMAT_BC7_SRGB_BLOCK};
    case 0x4F: return (VkFmt){VK_FORMAT_BC6H_SFLOAT_BLOCK};
    case 0x50: return (VkFmt){VK_FORMAT_BC6H_UFLOAT_BLOCK};
    case 0x6D: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
    case 0x71: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1};
    case 0x76: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 1};
    case 0x79: return (VkFmt){VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    case 0x7A: return (VkFmt){VK_FORMAT_ASTC_5x4_UNORM_BLOCK};
    case 0x7B: return (VkFmt){VK_FORMAT_ASTC_5x5_UNORM_BLOCK};
    case 0x7C: return (VkFmt){VK_FORMAT_ASTC_6x5_UNORM_BLOCK};
    case 0x7D: return (VkFmt){VK_FORMAT_ASTC_6x6_UNORM_BLOCK};
    case 0x7E: return (VkFmt){VK_FORMAT_ASTC_8x5_UNORM_BLOCK};
    case 0x7F: return (VkFmt){VK_FORMAT_ASTC_8x6_UNORM_BLOCK};
    case 0x80: return (VkFmt){VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    case 0x81: return (VkFmt){VK_FORMAT_ASTC_10x5_UNORM_BLOCK};
    case 0x82: return (VkFmt){VK_FORMAT_ASTC_10x6_UNORM_BLOCK};
    case 0x83: return (VkFmt){VK_FORMAT_ASTC_10x8_UNORM_BLOCK};
    case 0x84: return (VkFmt){VK_FORMAT_ASTC_10x10_UNORM_BLOCK};
    case 0x85: return (VkFmt){VK_FORMAT_ASTC_12x10_UNORM_BLOCK};
    case 0x86: return (VkFmt){VK_FORMAT_ASTC_12x12_UNORM_BLOCK};
    case 0x87: return (VkFmt){VK_FORMAT_ASTC_4x4_SRGB_BLOCK};
    case 0x88: return (VkFmt){VK_FORMAT_ASTC_5x4_SRGB_BLOCK};
    case 0x89: return (VkFmt){VK_FORMAT_ASTC_5x5_SRGB_BLOCK};
    case 0x8A: return (VkFmt){VK_FORMAT_ASTC_6x5_SRGB_BLOCK};
    case 0x8B: return (VkFmt){VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    case 0x8C: return (VkFmt){VK_FORMAT_ASTC_8x5_SRGB_BLOCK};
    case 0x8D: return (VkFmt){VK_FORMAT_ASTC_8x6_SRGB_BLOCK};
    case 0x8E: return (VkFmt){VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
    case 0x8F: return (VkFmt){VK_FORMAT_ASTC_10x5_SRGB_BLOCK};
    case 0x90: return (VkFmt){VK_FORMAT_ASTC_10x6_SRGB_BLOCK};
    case 0x91: return (VkFmt){VK_FORMAT_ASTC_10x8_SRGB_BLOCK};
    case 0x92: return (VkFmt){VK_FORMAT_ASTC_10x10_SRGB_BLOCK};
    case 0x93: return (VkFmt){VK_FORMAT_ASTC_12x10_SRGB_BLOCK};
    case 0x94: return (VkFmt){VK_FORMAT_ASTC_12x12_SRGB_BLOCK};
    case 0x95: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 1};  // BGR5 (the 16-bit formats: 0x39 above)
    case 0x96: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16};        // BGR5A1
    case 0x97: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};        // A1BGR5
    case 0x98: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM, 0, 1};
    case 0x99: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM};
    case 0x9A: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB, 0, 1};
    case 0x9B: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB};
    default: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
VkFormat vk_format(uint32_t f) { return fmt_of(f).vf; }
bool vk_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

static VkImageAspectFlags aspect_of(uint32_t f) {
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (renderer_format_is_depth(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static bool format_supports(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

// ================================================================== output resolution / per-frame clears
// Same rules as metal.m (see the comments there).
static float g_rs_x = 1, g_rs_y = 1;
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs_x; *sy = g_rs_y; }
uint64_t renderer_present_count(void);
static void rescale_live(void);
void renderer_set_scale(float sx, float sy) {
    static float lx, ly;
    bool changed = lx != sx || ly != sy;
    if (changed) LOG("[scale] render scale %.3f x %.3f -> %.3f x %.3f at present %llu\n", (double)lx, (double)ly, (double)sx, (double)sy, (unsigned long long)renderer_present_count());
    lx = sx, ly = sy;
    g_rs_x = sx; g_rs_y = sy;
    if (changed) rescale_live();
}
static bool tex_scalable(const NvnTexture *t) {
    if (getenv("LARECOMP_NO_SCALE")) return false;
    if (t->target != 1 || t->samples > 1 || !(t->flags & 8) || t->width < 32 || t->height < 16) return false;
    float a = (float)t->width / (float)t->height;
    return a > 1.74f && a < 1.81f;
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
void vk_level_change_check(void) {
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (strncmp(lv, last, sizeof last - 1) != 0) {
        strlcpy(last, lv, sizeof last);
        if (!strncmp(lv, "TelephoneBox", 12) || getenv("LARECOMP_CLEAR_ALL_LEVELS")) g_level_gen++;
    }
}

bool renderer_texture_frame_fresh(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_FRAME_CLEAR") == NULL;
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!on || !b || !b->scalable || b->frame_cleared == total_frames + 1) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}

bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_KEEP_TARGETS") != NULL;
    if (!b || keep || b->level_gen == g_level_gen) return false;
    if (!b->scalable) { b->level_gen = g_level_gen; return false; }
    bool fresh = b->level_gen != 0;
    b->level_gen = g_level_gen;
    return fresh;
}

void renderer_texture_mark_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b) b->presented = true;
}

bool renderer_texture_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && b->presented;
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b && (b->scalable || b->fixed > 0)) { *sx = b->sx; *sy = b->sy; }
    else { *sx = 1; *sy = 1; }
}

// ================================================================== images
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
                               .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

// Images destroyed by the guest are kept until the submissions that may use them have completed.
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; VkSampler smp; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);
static void ext_forget(VkImageView v);

// Stall tracer (LARECOMP_SLOW_MS=<ms>, off by default): logs texture work that took longer than that on the render thread.
static uint64_t slow_ns(void) {
    static int64_t ms = -2;
    if (ms == -2) { const char *e = getenv("LARECOMP_SLOW_MS"); ms = e ? atol(e) : -1; }
    return ms < 0 ? ~0ull : (uint64_t)ms * 1000000ull;
}
// Freeing hundreds of big HD images at once (a stage unload) is driver work of seconds on some GPUs: spread it over the next calls (this runs on every
// submission): at most ~2 ms of destroys per call, the rest stays queued. LARECOMP_HD_LEGACY=1 / vk_collect_dead_all(): everything at once.
static void collect_dead(bool all) {
    uint64_t st = SDL_GetTicksNS(), nd = (uint64_t)ndead;
    static int legacy = -1;
    if (legacy < 0) legacy = getenv("LARECOMP_HD_LEGACY") != NULL;
    if (legacy) all = true;
    uint64_t done = vk_completed_seq();
    int k = 0;
    bool stop = false;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done || stop) { dead[k++] = dead[i]; continue; }
        if (dead[i].smp) vkDestroySampler(g_vk.dev, dead[i].smp, NULL);
        else if (dead[i].view) { ext_forget(dead[i].view); vkDestroyImageView(g_vk.dev, dead[i].view, NULL); }
        else {
            vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
            if (!all && SDL_GetTicksNS() - st > 2000000ull) stop = true;
        }
    }
    ndead = k;
    if (slow_ns() != ~0ull && SDL_GetTicksNS() - st > slow_ns()) LOG("[slow] vk_collect_dead: %llu entries in %llu ms (%d kept)\n", (unsigned long long)nd, (unsigned long long)((SDL_GetTicksNS() - st) / 1000000), k);
}
void vk_collect_dead_all(void);
void vk_collect_dead(void) { collect_dead(false); }
void vk_collect_dead_all(void) { collect_dead(true); }

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->sx = b->scalable ? g_rs_x : b->fixed > 0 ? b->fixed : 1;
    b->sy = b->scalable ? g_rs_y : b->fixed > 0 ? b->fixed : 1;
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable || b->fixed > 0) {
        tw = vk_scaled_size(tw, b->sx); th = vk_scaled_size(th, b->sy);
    }
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    case 0: type = VK_IMAGE_TYPE_1D; th = 1; break;
    case 2: type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; break;
    case 3: type = VK_IMAGE_TYPE_1D; layers = t->height ? t->height : 1; th = 1; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; break;
    case 8: layers = 6; break;
    case 9: layers = t->depth ? t->depth : 6; break;
    default: break;
    }
    uint32_t levels = t->levels ? t->levels : 1;
    {   // never more levels than the size allows (scaled targets, odd guest values)
        uint32_t m = 1, sz = tw > th ? tw : th;
        if (depth > sz) sz = depth;
        while (sz > 1) { sz >>= 1; m++; }
        if (levels > m) levels = m;
    }
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) levels = 1;
    VkFormat vf = mf.vf;
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    b->astc_bw = b->astc_bh = 0;
    if (!format_supports(vf, need)) {
        bool astc = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
        const FormatInfo *fi = t->layout.fmt;
        if (astc && fi && fi->bpb == 16) {  // desktop GPUs: decoded on the CPU into an RGBA8 image of the same colour space
            b->astc_bw = fi->bw;
            b->astc_bh = fi->bh;
            b->astc_srgb = t->format >= 0x87;
            vf = b->astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        } else {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] format %d (nvn %#x) not supported: RGBA8 instead\n", vf, t->format);
            vf = VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageCreateFlags flags = 0;
    if (!depthfmt) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels,
                            .arrayLayers = b->stereo && layers == 1 && type == VK_IMAGE_TYPE_2D && samples == 1 ? 2 : layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    // Out of device memory: make the image in any memory it may live in, system memory included, before the format fallback below
    // (wrong for this failure: the format was fine) and its VK_CHECK. A GPU with little video memory ended the game on one big array.
    // Ported from the sister Breath of the Wild project's runtime. LARECOMP_TEX_HOST_RETRY=0: off.
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        static int host_retry = -1;
        if (host_retry < 0) {
            const char *e = getenv("LARECOMP_TEX_HOST_RETRY");
            host_retry = !(e && !strcmp(e, "0"));
            LOG("[vk] an image that finds no video memory is retried in system memory: %s (LARECOMP_TEX_HOST_RETRY=0: off)\n", host_retry ? "on" : "off");
        }
        if (host_retry) {
            VmaAllocationCreateInfo host_ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
            r = vmaCreateImage(g_vk.vma, &ci, &host_ai, &b->image, &b->mem, NULL);
            static int nlog;
            if (nlog++ < 8)
                LOG("[vk] video memory full: %ux%ux%u image (%u layers) put in system memory: %s\n", tw, th, depth, layers,
                    r == VK_SUCCESS ? "done" : "failed too");
        }
    }
    if (r != VK_SUCCESS) {
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u\n", r, t->format, t->width, t->height, t->depth, t->target);
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
        depthfmt = false;
    }
    b->format = vf;
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->aspect = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    if (depthfmt) {
        // New depth / stencil images start zeroed (as fresh memory reads on Apple GPUs). The game builds its depth
        // pyramid with depth-only copies, so the stencil of those images was never written: whatever the memory
        // held, different per image and per run, then failed or passed the depth-of-field passes' stencil test in
        // patches (flicker that came and went between runs, every other frame, below 1x internal resolution).
        VkCommandBuffer cb = vk_upload_cmd();
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
    } else if ((ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && (ci.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        // New colour render targets start zeroed too. The game shows one it has not drawn yet behind the boot screens:
        // black while the driver hands out fresh memory, whatever a freed buffer left there otherwise (Quest 3:
        // one start in three or four showed grey, blue or coloured noise behind the gyro card once the
        // vertex cache created and freed device buffers). LARECOMP_VK_NO_RT_CLEAR=1: as before.
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_VK_NO_RT_CLEAR") != NULL;
        if (!off) {
            VkCommandBuffer cb = vk_upload_cmd();
            VkClearColorValue zero = {{0, 0, 0, 0}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
            VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
            vkCmdPipelineBarrier2(cb, &di);
        }
    }
}

// Multiview scene target (LARECOMP_SSHD_MV=1): the image gets a second array layer while b->layers stays 1, so every code
// path that does not know about it sees layer 0 (the left eye) and the picture is unchanged. The flag survives
// reallocation (create_image). Contents restart: call at a frame boundary with no pass open.
static void destroy_image(TexBackend *b);
// Smallest render target that may become 2-layer: 32 px (the dream cutscene's blur chain ends at 112 x 199). The Gear screen static that made 128 the default for a day was not
// this floor but the render-size switch between the eye images and the flat screen (renderer_set_scale / rescale_live): fixed there. LARECOMP_SSHD_MV_MINPX=<px> overrides.
static int mv_min_px(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_SSHD_MV_MINPX"); v = e && atoi(e) > 0 ? atoi(e) : 32; }
    return v;
}
bool vk_stereo_eligible(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return g_vk.multiview && b && b->image && !(b->layers != 1 || b->levels != 1 || b->samples != 1 || b->depth != 1 || b->base_type != VK_IMAGE_VIEW_TYPE_2D ||
                                                   (t->flags & 0x10) || t->width < mv_min_px() || t->height < mv_min_px() || b->astc_bw);
}
bool vk_make_stereo(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!g_vk.multiview || !b || b->stereo || !b->image) return false;
    if (b->layers != 1 || b->levels != 1 || b->samples != 1 || b->depth != 1 || b->base_type != VK_IMAGE_VIEW_TYPE_2D || (t->flags & 0x10) ||
        t->width < mv_min_px() || t->height < mv_min_px() || b->astc_bw)
        return false;
    extern void vk_alias_texture_destroyed(NvnTexture *t);
    vk_alias_texture_destroyed(t);  // (an alias source hands its contents over first)
    b->stereo = true;
    destroy_image(b);
    create_image(t, b);
    LOG("[mv] target %p %ux%u (image %ux%u) fmt %#x is now a 2-layer image\n", (void *)t, t->width, t->height, b->width, b->height, t->format);
    return true;
}

static void defer(Dead d) {
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    d.seq = vk_pending_seq();
    dead[ndead++] = d;
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }
static void defer_sampler(void *s) { defer((Dead){.smp = (VkSampler)s}); }

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: LARECOMP_VK_DEVLOST_TRACE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

static uint64_t g_hd_alive, g_hd_alive_bytes;  // replacement images that exist now, and their allocations
static void hd_count(TexBackend *b) {
    VmaAllocationInfo info;
    vmaGetAllocationInfo(g_vk.vma, b->mem, &info);
    b->hd_bytes = info.size;
    g_hd_alive++, g_hd_alive_bytes += info.size;
}
void vk_hd_alive(uint64_t *n, uint64_t *bytes) { *n = g_hd_alive, *bytes = g_hd_alive_bytes; }
static void destroy_image(TexBackend *b) {
    views_forget(b);
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    if (b->hd_bytes) g_hd_alive--, g_hd_alive_bytes -= b->hd_bytes, b->hd_bytes = 0;
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// Live game textures: an in-place reboot (vk_textures_reset) destroys them all.
static NvnTexture **g_live;
static int g_nlive, g_cap_live;
static void live_add(NvnTexture *t, TexBackend *b) {
    if (g_nlive == g_cap_live) { g_cap_live = g_cap_live ? g_cap_live * 2 : 1024; g_live = realloc(g_live, g_cap_live * sizeof *g_live); }
    g_live[g_nlive++] = t;
    b->reg = g_nlive;
}
static void live_remove(TexBackend *b) {
    if (!b->reg) return;
    NvnTexture *last = g_live[--g_nlive];
    g_live[b->reg - 1] = last;
    if (last->backend) ((TexBackend *)last->backend)->reg = b->reg;
    b->reg = 0;
}

// The render size changed (the Quest switches between the eye images, 1280x720, and the flat screen, 1920x1080): every scalable target is allocated again, and its old
// picture is scaled into the new image so a target read LATER keeps its contents. The Gear screen draws the last world frame the game captured before the switch: the
// reallocated, uninitialised image showed as static (the two-frame mode, with no switch, was fine). Done here, at the present, with no pass open.
// LARECOMP_SSHD_KEEP_ON_RESCALE=0 turns the copy off.
// The present calls this with the window image's rendering already open, and a blit may not be recorded inside a rendering: it is ended around the copies. Without
// that, NVIDIA kept the blit's small destination as its colour target, the present then drew the whole window past it ("WIDTH CT violation") and the device was
// lost, at starts with a render target smaller than the window (resolution 25 % / 50 %).
static void rescale_live(void) {
    static int keep = -1;
    if (keep < 0) { const char *e = getenv("LARECOMP_SSHD_KEEP_ON_RESCALE"); keep = !(e && atoi(e) == 0); }
    if (!keep) return;
    vk_end_pass();
    int n = 0;
    VkCommandBuffer cb = NULL;
    bool open = false;
    for (int i = 0; i < g_nlive; i++) {
        NvnTexture *t = g_live[i];
        TexBackend *b = t ? t->backend : NULL;
        if (!b || !b->scalable || !b->image || (b->sx == g_rs_x && b->sy == g_rs_y)) continue;
        bool color = (b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && b->samples == 1 && b->levels == 1 && b->depth == 1 && b->base_type == VK_IMAGE_VIEW_TYPE_2D && b->layers == 1;
        if (!color) continue;
        VkImage oldimg = b->image;
        uint32_t ow = b->width, oh = b->height, olayers = b->stereo ? 2u : 1u;
        destroy_image(b);
        create_image(t, b);
        if (!b->image || !ow || !oh || !b->width || !b->height) continue;
        if (!cb) {
            open = vk_frame_suspend();
            cb = vk_cmd(); vk_full_barrier(cb);
        }
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, olayers}, .srcOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, b->stereo ? 2u : 1u}, .dstOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}}};
        vkCmdBlitImage(cb, oldimg, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        n++;
    }
    if (cb) vk_full_barrier(cb);
    if (open) vk_frame_resume();
    LOG("[scale] %d render targets kept their picture across the rescale\n", n);
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        if (b->scalable && (b->sx != g_rs_x || b->sy != g_rs_y)) {  // output resolution changed: reallocate (renderer_set_scale already did, keeping the picture)
            destroy_image(b);
            create_image(t, b);
        }
        return b;
    }
    vk_collect_dead();
    b = calloc(1, sizeof *b);
    b->scalable = tex_scalable(t);
    if (!b->scalable) {  // (closeup) projected-shadow textures at a multiple of their size: shadow_res = 2 | 4
        extern float quality_texture_scale(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
        float q = quality_texture_scale(t->target, t->samples, t->flags, t->width, t->height);
        if (q > 1.0f) { b->fixed = q; LOG("[quality] shadow texture %ux%u fmt %u -> x%.0f\n", t->width, t->height, t->format, q); }
    }
    create_image(t, b);
    t->backend = b;
    live_add(t, b);
    return b;
}

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;

void backend_texture_destroyed(NvnTexture *t) {
    uint64_t st = slow_ns() != ~0ull ? SDL_GetTicksNS() : 0;
    TexBackend *b = t->backend;
    if (b) {
        extern void vk_mv_forget_texture(NvnTexture *t);  // (exec.c: the multiview promote list holds the pointer until the frame's end)
        vk_mv_forget_texture(t);
        extern void vk_alias_texture_destroyed(NvnTexture *t);  // (exec.c copy aliases: a source's contents handed over)
        vk_alias_texture_destroyed(t);
        live_remove(b);
        destroy_image(b);
        free(b->pending_rgba);
        if (b->hd_job) custom_tex_cancel(b->hd_job);
        free(b);
    }
    pthread_mutex_lock(&pending_lock);
    free(t->pending_rgba);
    t->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    t->backend = NULL;
    if (st && SDL_GetTicksNS() - st > slow_ns()) LOG("[slow] backend_texture_destroyed %ux%u in %llu ms\n", t->width, t->height, (unsigned long long)((SDL_GetTicksNS() - st) / 1000000));
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go.
void vk_textures_reset(void) {
    int n = g_nlive;
    extern void vk_alias_reset(void);
    vk_alias_reset();
    while (g_nlive > 0) backend_texture_destroyed(g_live[g_nlive - 1]);
    vk_collect_dead_all();
    LOG("[vk] reboot: %d textures released\n", n);
}

// ================================================================== uploads (same change detection as metal.m)
static uint64_t full_hash_budget, full_hash_budget_frame;

// Four independent lanes (one serial multiply chain ran at ~1.5 bytes/cycle; dynamic textures are hashed every
// frame). Values are only compared within a run.
static uint64_t hash_full(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        h0 = (h0 ^ v[0]) * 0x100000001B3ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ v[1]) * 0x100000001B3ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ v[2]) * 0x100000001B3ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ v[3]) * 0x100000001B3ull; h3 ^= h3 >> 29;
    }
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 31);
}

static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t step = n > 4096 ? n / 4096 : 1;
    for (uint64_t i = 0; i < n; i += step) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

static void upload_pending(NvnTexture *t, TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = t->pending_rgba;
    uint32_t w = t->pending_w, h = t->pending_h, stride = t->pending_stride;
    t->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    if (w > b->width) w = b->width;
    if (h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_watch_skips;
static bool upload_custom_surface(NvnTexture *t, TexBackend *b, SDL_Surface *s);
static unsigned g_hd_codecs;
// Which block formats replacements may use: the device feature (enabled at device creation when present) and what the format allows.
static void hd_formats_init(void) {
    static bool done;
    if (done) return;
    done = true;
    VkPhysicalDeviceFeatures have;
    vkGetPhysicalDeviceFeatures(g_vk.phys, &have);
    VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    bool astc = have.textureCompressionASTC_LDR, bc = have.textureCompressionBC;
    VkFormat af[] = {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_5x5_UNORM_BLOCK, VK_FORMAT_ASTC_6x6_UNORM_BLOCK,
                     VK_FORMAT_ASTC_4x4_SRGB_BLOCK, VK_FORMAT_ASTC_5x5_SRGB_BLOCK, VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    for (int i = 0; astc && i < 6; i++) astc = format_supports(af[i], want);
    bc = bc && format_supports(VK_FORMAT_BC7_UNORM_BLOCK, want) && format_supports(VK_FORMAT_BC7_SRGB_BLOCK, want);
    g_hd_codecs = (astc ? 1u << SKTX_ASTC : 0) | (bc ? 1u << SKTX_BC7 : 0);
    custom_tex_set_formats(g_hd_codecs);
    LOG("[hd] compressed replacements: ASTC %s, BC7 %s (LARECOMP_HD_COMPRESSED=0: PNG only)\n", astc ? "yes" : "no", bc ? "yes" : "no");
}

// The blocks go up as they are, mips included: no decode, no blits. Takes ownership of img.
static bool upload_custom_blocks(NvnTexture *t, TexBackend *b, CustomImage *img) {
    const SktxInfo *in = &img->info;
    VkFormat format = in->codec == SKTX_BC7 ? (in->srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK)
        : in->bw == 4 ? (in->srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK)
        : in->bw == 5 ? (in->srgb ? VK_FORMAT_ASTC_5x5_SRGB_BLOCK : VK_FORMAT_ASTC_5x5_UNORM_BLOCK)
        : in->bw == 6 ? (in->srgb ? VK_FORMAT_ASTC_6x6_SRGB_BLOCK : VK_FORMAT_ASTC_6x6_UNORM_BLOCK)
        : (in->srgb ? VK_FORMAT_ASTC_8x8_SRGB_BLOCK : VK_FORMAT_ASTC_8x8_UNORM_BLOCK);
    uint32_t levels = t->levels > 1 ? in->levels : 1;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = {in->width, in->height, 1}, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image; VmaAllocation mem;
    VkResult result = vmaCreateImage(g_vk.vma, &ci, &ai, &image, &mem, NULL);
    if (result != VK_SUCCESS) {
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        result = vmaCreateImage(g_vk.vma, &ci, &ai, &image, &mem, NULL);
    }
    if (result != VK_SUCCESS) {  // this codec is not to be trusted here: PNGs from now on
        LOG("[custom_tex] compressed image failed (%d), PNG path for this codec from now on; keeping original %ux%u texture\n", result, t->width, t->height);
        g_hd_codecs &= ~(1u << in->codec);
        custom_tex_set_formats(g_hd_codecs);
        custom_image_free(img); return false;
    }
    VkSpan span = vk_transient(in->bytes, 16);
    memcpy(span.ptr, img->file + SKTX_HEADER, in->bytes);
    destroy_image(b);
    b->image = image; b->mem = mem; b->format = format;
    b->width = in->width; b->height = in->height; b->depth = b->layers = b->samples = 1; b->levels = levels;
    b->base_type = VK_IMAGE_VIEW_TYPE_2D; b->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    b->astc_bw = b->astc_bh = 0; b->custom = true; b->block = true;
    hd_count(b);
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, image, b->aspect);
    VkBufferImageCopy copy[15];
    VkDeviceSize at = span.off;
    for (uint32_t lv = 0; lv < levels && lv < 15; lv++) {
        uint32_t w = in->width >> lv, h = in->height >> lv;
        copy[lv] = (VkBufferImageCopy){.bufferOffset = at, .imageSubresource = {b->aspect, lv, 0, 1}, .imageExtent = {w ? w : 1, h ? h : 1, 1}};
        at += sktx_level_bytes(in, lv);
    }
    vkCmdCopyBufferToImage(cb, span.buf, image, VK_IMAGE_LAYOUT_GENERAL, levels < 15 ? levels : 15, copy);
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(cb, &dep);
    custom_image_free(img);
    return true;
}
static bool upload_custom_image(NvnTexture *t, TexBackend *b, CustomImage *img) {
    if (img->file) return upload_custom_blocks(t, b, img);
    SDL_Surface *s = img->surf; img->surf = NULL;
    return s && upload_custom_surface(t, b, s);
}
static bool upload_custom(NvnTexture *t, TexBackend *b) {
    CustomImage img;
    if (!g_settings.hd_textures) { SDL_Surface *s = custom_tex_load(t); if (s) SDL_DestroySurface(s); return false; }  // (the texture dump runs inside)
    return custom_tex_load_image(t, &img) && upload_custom_image(t, b, &img);
}
static bool upload_custom_surface(NvnTexture *t, TexBackend *b, SDL_Surface *s) {
    bool srgb = custom_tex_srgb(t->format);
    VkFormat format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t levels = 1;
    if (t->levels > 1) for (uint32_t n = s->w > s->h ? s->w : s->h; n > 1; n >>= 1) levels++;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = {(uint32_t)s->w, (uint32_t)s->h, 1}, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image; VmaAllocation mem;
    VkResult result = vmaCreateImage(g_vk.vma, &ci, &ai, &image, &mem, NULL);
    if (result != VK_SUCCESS) {
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        result = vmaCreateImage(g_vk.vma, &ci, &ai, &image, &mem, NULL);
    }
    if (result != VK_SUCCESS) {
        LOG("[custom_tex] GPU allocation failed (%d), keeping original %ux%u texture\n", result, t->width, t->height);
        SDL_DestroySurface(s); return false;
    }
    VkSpan span = vk_transient((uint64_t)s->w * s->h * 4, 16);
    for (int y = 0; y < s->h; y++) memcpy((uint8_t *)span.ptr + (size_t)y * s->w * 4, (uint8_t *)s->pixels + (size_t)y * s->pitch, (size_t)s->w * 4);
    destroy_image(b);
    b->image = image; b->mem = mem; b->format = format;
    b->width = s->w; b->height = s->h; b->depth = b->layers = b->samples = 1; b->levels = levels;
    b->base_type = VK_IMAGE_VIEW_TYPE_2D; b->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    b->astc_bw = b->astc_bh = 0; b->custom = true;
    hd_count(b);
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, image, b->aspect);
    VkBufferImageCopy copy = {.bufferOffset = span.off, .imageSubresource = {b->aspect, 0, 0, 1},
                             .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyBufferToImage(cb, span.buf, image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    for (uint32_t lv = 1; lv < levels; lv++) {
        vkCmdPipelineBarrier2(cb, &dep);
        uint32_t w = b->width >> (lv - 1), h = b->height >> (lv - 1);
        if (!w) w = 1;
        if (!h) h = 1;
        VkImageBlit blit = {.srcSubresource = {b->aspect, lv - 1, 0, 1}, .srcOffsets = {{0, 0, 0}, {w, h, 1}},
                           .dstSubresource = {b->aspect, lv, 0, 1}, .dstOffsets = {{0, 0, 0}, {w > 1 ? w / 2 : 1, h > 1 ? h / 2 : 1, 1}}};
        vkCmdBlitImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    }
    vkCmdPipelineBarrier2(cb, &dep);
    SDL_DestroySurface(s);
    return true;
}

// Asynchronous HD replacement: take a finished surface from the worker (a few MB of upload a frame at most, so no frame stalls) and swap it in.
// LARECOMP_HD_FRAME_MB (default 6) sets the per-frame budget. Counters in the [hd] log line (vk_hd_stats).
static uint64_t g_hd_applied, g_hd_applied_bytes, g_hd_none;
static void hd_pump(NvnTexture *t, TexBackend *b, uint64_t frame) {
    static uint64_t bfr; static size_t spent, budget;
    if (!budget) { const char *e = getenv("LARECOMP_HD_FRAME_MB"); budget = (size_t)(e && atoi(e) > 0 ? atoi(e) : 6) << 20; }
    if (bfr != frame) { bfr = frame; spent = 0; }
    if (b->hd_job == CUSTOM_TEX_BUSY) {
        if (!g_settings.hd_textures) { b->hd_job = NULL; return; }
        b->hd_job = custom_tex_request(t);
        return;
    }
    if (spent >= budget) return;
    // a big surface (2k / 4k: 22-89 MB of RGBA + mips) goes alone in a frame, and at most every 3rd frame, so no frame carries more than one
    static uint64_t last_big;
    size_t room = spent ? budget - spent : (frame >= last_big + 3 ? (size_t)-1 : budget);
    CustomImage img = {0};
    int r = custom_tex_poll(b->hd_job, &img, room);
    if (!r) return;
    b->hd_job = NULL;
    if (r < 0) { g_hd_none++; return; }
    size_t bytes = custom_image_bytes(&img);
    if (bytes > budget) last_big = frame;
    if (b->tp <= 0 && g_settings.hd_textures && b->uploaded && !b->no_hd && upload_custom_image(t, b, &img)) {
        spent += bytes; g_hd_applied++; g_hd_applied_bytes += bytes;
        if (g_hd_applied % 100 == 0) LOG("[hd] %llu replacements swapped in (%llu MB uploaded), %llu without a file\n", (unsigned long long)g_hd_applied, (unsigned long long)(g_hd_applied_bytes >> 20), (unsigned long long)g_hd_none);
    } else custom_image_free(&img);
}
void vk_hd_stats(uint64_t *applied, uint64_t *bytes, uint64_t *none) { *applied = g_hd_applied, *bytes = g_hd_applied_bytes, *none = g_hd_none; }

static void upload_texture(NvnTexture *t, TexBackend *b) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = vk_frame_counter();
    if (b->hd_job) hd_pump(t, b, frame);
    bool pack_changed = b->uploaded && b->custom_enabled != g_settings.hd_textures;
    if (!pack_changed && b->uploaded && b->checked_frame == frame) return;
    if (!pack_changed && b->uploaded && !b->dynamic && ((frame + ((uintptr_t)b >> 6)) & 7)) return;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    VkFmt mf = fmt_of(t->format);
    uint64_t total = tegra_total_size(&t->layout);
    b->checked_frame = frame;
    prof_tex_checks++;
    if (t->flags & 0x10) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
    static int always_full = -1;
    if (always_full < 0) always_full = getenv("LARECOMP_TEX_FULLHASH") ? 1 : 0;
    bool full = b->dynamic || !b->uploaded || always_full;
    bool written = false;  // (the CPU wrote pages of it since the last check: hashed whole, below)
    bool periodic = frame - b->full_frame >= 120 && full_hash_budget >= total;  // (safety net: a full hash now and then)
    if (!full && periodic) { full = true; full_hash_budget -= total; }
    // (button prompts / Hero Mode icon: re-uploaded when their look changes) A texture that is none of them (tp 0) was
    // compared against the references again at every check - deswizzled whole each time, 1.2 % of the game thread in
    // Skyloft on the Quest 3. The answer only depends on the texture's bytes: while write tracking says they are the
    // same as at the last check (the early return below), it is not asked again; every other path asks as before.
    bool restyle = pack_changed || (b->tp > 0 && b->uploaded && b->tp_gen != texpatch_generation());
    // The OS's page write tracking (exec.c vk_pages_changed, shared with the vertex cache): texture memory the CPU
    // hasn't written since the last check is not hashed at all (dynamic textures were fully hashed every frame,
    // ~2.4 MB a frame in the overworld). The periodic full hash stays as a safety net. LARECOMP_VK_TEX_WATCH=0: off.
    static int watch = -1;
    if (watch < 0) { const char *e = getenv("LARECOMP_VK_TEX_WATCH"); watch = !e || atoi(e) != 0; }
    if (watch && !always_full) {
        extern int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
        uint32_t now = 0;
        int ch = vk_pages_changed(t->addr, total, b->wgen, &now);
        // Pages the CPU wrote are hashed whole, never only sampled: this check takes the written-since mark, so a change the sample
        // missed would not be seen again until the periodic full hash. LARECOMP_TEX_WATCH_FULL=0: sampled.
        static int watch_full = -1;
        if (watch_full < 0) { const char *e = getenv("LARECOMP_TEX_WATCH_FULL"); watch_full = !e || atoi(e) != 0; }
        if (ch > 0 && watch_full) full = written = true;
        if (ch >= 0) {
            b->wgen = now;
            if (!ch && b->uploaded && !restyle) {
                // LARECOMP_VK_TEX_VERIFY=1 (test): hash it anyway; a difference is a write the tracking did not report
                static int verify = -1;
                if (verify < 0) verify = getenv("LARECOMP_VK_TEX_VERIFY") != NULL;
                if (verify && hash_full(mem, total) != b->data_hash) {
                    static int said;
                    if (said++ < 40) LOG("[vk] texture STALE: %ux%u fmt %#x at %llx (%llu bytes) changed without a written page (frame %llu)\n", t->width, t->height, t->format,
                                         (unsigned long long)t->addr, (unsigned long long)total, (unsigned long long)frame);
                }
                if (!periodic) { prof_tex_watch_skips++; return; }
                if (b->dynamic) full_hash_budget -= total;  // (the others took theirs above)
            }
        }
    }
    if (!b->tp) {
        b->tp = texpatch_identify(t) + 1;
        restyle = pack_changed || (b->tp > 0 && b->uploaded && b->tp_gen != texpatch_generation());
    }
    if (!restyle && b->uploaded) {
        prof_tex_samples++;
        uint64_t sh = fnv_sample(mem, total);
        if (sh == b->sample_hash && !periodic && !always_full && !written) {
            if (b->dynamic && ++b->unchanged_frames > 300) b->dynamic = false;
            return;
        }
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    uint64_t h = hash_full(mem, total);
    b->full_frame = frame;
    b->sample_hash = fnv_sample(mem, total);
    if (b->uploaded && h == b->data_hash && !restyle) {
        if (b->dynamic && ++b->unchanged_frames > 300) b->dynamic = false;
        return;
    }
    b->unchanged_frames = 0;
    if (b->uploaded && h != b->data_hash) b->dynamic = true;
    if (b->tp > 0) b->tp_gen = texpatch_generation();
    b->data_hash = h;
    b->custom_enabled = g_settings.hd_textures;
    b->uploaded = true;
    if (b->custom) { destroy_image(b); b->custom = b->block = false; create_image(t, b); }
    // Button-prompt edits take priority over external packs.
    if (b->hd_job) { custom_tex_cancel(b->hd_job); b->hd_job = NULL; }
    hd_formats_init();
    if (b->tp <= 0 && !b->no_hd && g_settings.hd_textures && custom_tex_async()) b->hd_job = custom_tex_request(t);   // (the original goes up now, the HD one follows: hd_pump)
    else if (b->tp <= 0 && !b->no_hd && upload_custom(t, b)) return;
    if (b->format != mf.vf && !b->astc_bw) return;  // unsupported format: nothing sensible to copy
    VkCommandBuffer cb = vk_upload_cmd();
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    bool linear = (t->flags & 0x10) != 0;
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * t->stride, l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, blocks, l.w, l.h, l.wb * 16);
                VkSpan s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                astc_decode_ldr(blocks, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
                free(blocks);
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.w, .bufferImageHeight = l.h,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                        .imageExtent = {l.w < level_w(b, lv) ? l.w : level_w(b, lv), l.h < level_h(b, lv) ? l.h : level_h(b, lv), 1}};
                vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                continue;
            }
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = mf.expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            VkSpan s = vk_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint8_t *lin = expand ? malloc(sz) : s.ptr;
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * t->stride, row);
            } else {
                tegra_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
            }
            if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, lin, l.w, l.h, row);
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
                free(lin);
            }
            uint32_t w = l.w, hh = l.h, d = l.d;
            // the copy stays inside the image's level: a texture allocated at the internal resolution (16:9, render
            // target sized) can still be filled from the CPU - the save slots' screenshots on the title screen. Its
            // full-size data overran the scaled image (only the width was clamped): GPU writes past the allocation,
            // a device loss below 1x after a seed switch.
            if (w > level_w(b, lv)) w = level_w(b, lv);
            if (hh > level_h(b, lv)) hh = level_h(b, lv);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = l.hb * fi->bh,
                                    .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect, lv,
                                                         b->depth > 1 ? 0 : layer, 1},
                                    .imageExtent = {w, b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : hh,
                                                    b->depth > 1 ? d : 1}};
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) continue;  // packed D/S: no CPU layout
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
    }
}

// A block-compressed replacement is about to be written by the GPU (not seen in the game): back to the original image and format.
static void vk_tex_drop_block(NvnTexture *t, TexBackend *b) {
    static int said;
    if (said++ < 5) LOG("[hd] %ux%u replacement dropped: the game writes this texture\n", t->width, t->height);
    b->no_hd = true; b->block = b->custom = false;
    destroy_image(b); create_image(t, b);
    b->uploaded = b->gpu_owned = false;
    upload_texture(t, b);
}

TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    TexBackend *b = tex_backend(t);
    if (t->video_uploaded) b->gpu_owned = true;
    if (t->pending_rgba) upload_pending(t, b);
    if (for_render) { if (b->block) vk_tex_drop_block(t, b); b->gpu_owned = true; }
    else if (!b->gpu_owned) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
        uint64_t st = slow_ns() != ~0ull ? SDL_GetTicksNS() : 0;
        upload_texture(t, b);
        if (st && SDL_GetTicksNS() - st > slow_ns()) LOG("[slow] upload_texture %ux%u fmt %#x custom %d in %llu ms\n", t->width, t->height, t->format, (int)b->custom, (unsigned long long)((SDL_GetTicksNS() - st) / 1000000));
        if (prof_up_ns != ~0ull) prof_up_ns += SDL_GetTicksNS() - t0;
    }
    return b;
}

void renderer_mark_gpu_owned(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    if (b->block) vk_tex_drop_block(t, b);
    b->gpu_owned = true;
}
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    if (!t) return;
    void *copy = malloc((size_t)stride * h);
    memcpy(copy, rgba, (size_t)stride * h);
    pthread_mutex_lock(&pending_lock);
    free(t->pending_rgba);
    t->pending_rgba = copy;
    t->pending_w = w; t->pending_h = h; t->pending_stride = stride;
    t->video_uploaded = true;
    if (t->backend) ((TexBackend *)t->backend)->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
static void views_forget(TexBackend *b) {
    vk_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer((Dead){.view = view_tab[i].view}); view_tab[i].b = NULL; view_tab[i].view = VK_NULL_HANDLE; }
}

// The size behind each view made here (direct-mapped, 8 probes), for vk_begin_rendering's check. A view that is not in the table is not checked.
#define EXT_TAB 32768
static struct { VkImageView view; uint32_t w, h; } ext_tab[EXT_TAB];
static uint32_t ext_slot(VkImageView v) { return (uint32_t)(((uint64_t)(uintptr_t)v * 0x9E3779B97F4A7C15ull) >> 40) & (EXT_TAB - 1); }
static void ext_note(VkImageView v, uint32_t w, uint32_t h) {
    uint32_t s = ext_slot(v), at = s;
    for (int i = 0; i < 8; i++, at = (at + 1) & (EXT_TAB - 1))
        if (ext_tab[at].view == v || !ext_tab[at].view) { s = at; break; }
    ext_tab[s].view = v, ext_tab[s].w = w, ext_tab[s].h = h;
}

// A destroyed view's handle may come back as a view made elsewhere (window, overlay, XR): its old size must not clamp that one. (The slot stays taken: probe chains.)
static void ext_forget(VkImageView v) {
    for (uint32_t s = ext_slot(v), k = 0; k < 8; k++, s = (s + 1) & (EXT_TAB - 1))
        if (ext_tab[s].view == v) { ext_tab[s].w = ext_tab[s].h = UINT32_MAX; return; }
}

VkExtent2D vk_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri, const char *what) {
    VkRenderingInfo r = *ri;
    VkRect2D *a = &r.renderArea;
    for (uint32_t i = 0; i < r.colorAttachmentCount + 2; i++) {
        const VkRenderingAttachmentInfo *at = i < r.colorAttachmentCount ? &r.pColorAttachments[i] : i == r.colorAttachmentCount ? r.pDepthAttachment : r.pStencilAttachment;
        if (!at || !at->imageView) continue;
        uint32_t s = ext_slot(at->imageView);
        for (int k = 0; k < 8; k++, s = (s + 1) & (EXT_TAB - 1)) {
            if (ext_tab[s].view != at->imageView) continue;
            uint32_t w = ext_tab[s].w, h = ext_tab[s].h;
            if (a->offset.x + a->extent.width > w || a->offset.y + a->extent.height > h) {
                static int nlog;
                if (nlog++ < 8)
                    LOG("[vk] render area %ux%u is larger than attachment %u (view %llx, %ux%u) in %s at present %llu, scale %.3f x %.3f: clamped\n", a->extent.width, a->extent.height, i,
                        (unsigned long long)(uintptr_t)at->imageView, w, h, what, (unsigned long long)renderer_present_count(), (double)g_rs_x, (double)g_rs_y);
                if (a->offset.x + a->extent.width > w) a->extent.width = w - a->offset.x;
                if (a->offset.y + a->extent.height > h) a->extent.height = h - a->offset.y;
            }
            break;
        }
    }
    vkCmdBeginRendering(cb, &r);
    return a->extent;
}

VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect) {
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 40 | (uint64_t)nlv << 48 | (uint64_t)aspect << 56;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.r << 32 | (uint64_t)sw.g << 40 | (uint64_t)sw.b << 48 | (uint64_t)sw.a << 56;
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) return e->view;
        if (!e->b) break;
    }
    extern uint64_t prof_views_created;
    prof_views_created++;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b->image, .viewType = type,
                                .format = fmt, .components = sw, .subresourceRange = {aspect, lv0, nlv, ly0, nly}};
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 20) LOG("[vk] view failed: type %d fmt %d (image fmt %d) levels %u+%u layers %u+%u\n", type, fmt, b->format, lv0, nlv, ly0, nly);
        return VK_NULL_HANDLE;
    }
    ext_note(v, level_w(b, lv0), level_h(b, lv0));
    ViewEnt *e = &view_tab[slot];
    if (e->b) { defer((Dead){.view = e->view}); vk_view_gen++; }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    return v;
}

bool vk_mv_attach;
bool vk_mv_sample_array;  // vk.h
int vk_eye_layer;         // vk.h
static VkImageViewType view_type_for(int textype) {
    switch (textype) {
    case TEXTYPE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case TEXTYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case TEXTYPE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case TEXTYPE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case TEXTYPE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case TEXTYPE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const VkComponentMapping IDENTITY = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

// render: attachment view (one level, one layer). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    TexBackend *b = vk_tex(t, render);
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (!b->block && vk_format(t->format) == b->format) fmt = vf;  // (fallback images and block replacements keep their own format)
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    if (render && vk_mv_attach && b->stereo && b->base_type == VK_IMAGE_VIEW_TYPE_2D)  // (multiview pass: both layers)
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D_ARRAY, fmt, 0, 1, 0, 2, IDENTITY, b->aspect);
    if (render) {
        VkImageViewType type = b->base_type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) return VK_NULL_HANDLE;  // (3D render targets: not used by the game)
        return vk_image_view(b, type, fmt, lv0, 1, ly0, 1, IDENTITY, b->aspect);
    }
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    VkComponentMapping sw = IDENTITY;
    if (!(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) && b->samples == 1) {
        const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
        if (!c[0] && !c[1] && !c[2] && !c[3]) c[0] = 2, c[1] = 3, c[2] = 4, c[3] = 5;  // never set: identity
        VkFmt f = fmt_of(t->format);
        for (int i = 0; i < 4; i++) {
            if (f.alpha_one && c[i] == 5) c[i] = 1;
            c[i] = renderer_remap_channel(f.remap, c[i]);
        }
        // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
        if (!(c[0] == 2 && c[1] == 3 && c[2] == 4 && c[3] == 5))
            sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                      (VkComponentSwizzle)(c[3] + 1)};
    }
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (b->samples > 1) return vk_dummy_view(want_textype);  // multisampled images can't be sampled as 2D
    if (b->stereo && have == VK_IMAGE_VIEW_TYPE_2D && want == VK_IMAGE_VIEW_TYPE_2D) {  // 2-layer image (multiview)
        if (vk_mv_sample_array) return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D_ARRAY, fmt, lv0, nlv, 0, 2, sw, aspect);
        ly0 = (uint32_t)vk_eye_layer, nly = 1;
    }
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY && (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_CUBE ? nly : 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->layers >= 6 && b->width == b->height)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    static int nlog;
    if (nlog++ < 30) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// 1x1 black textures for unbound slots, per type
VkImageView vk_dummy_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

// ================================================================== samplers
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkSampler vk_sampler(NvnSamplerDesc *d) {
    nvn_samplers_follow_aniso(defer_sampler);
    if (d->backend) return (VkSampler)d->backend;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->min_filter;
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 2: case 3:  // (mirrored repeat where the device has no mirror-clamp: device.c)
            modes[i] = g_vk.mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.mipLodBias = d->lod_bias;
    if (mf > 1 && !d->compare_mode) {  // (closeup) a negative bias for temporal upscaling: mipmapped colour samplers only
        extern float quality_mip_bias(void);
        float qb = quality_mip_bias();
        if (qb != 0.0f) si.mipLodBias = fmaxf(-4.0f, fminf(4.0f, si.mipLodBias + qb));
    }
    float af = nvn_sampler_aniso(d);
    if (g_vk.has_sampler_anisotropy && af > 1) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = fminf(af, 16); }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = getenv("LARECOMP_LOD_MIN") ? (float)atof(getenv("LARECOMP_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = getenv("LARECOMP_SAMPLER_TEST") != NULL;
    if (g_vk.has_sampler_anisotropy && stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = getenv("LARECOMP_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (border) {
        const float *c = d->border;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (g_vk.custom_border) {
            memcpy(cb.customBorderColor.float32, c, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            si.pNext = &cb;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    VkSampler s;
    VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    d->backend = (void *)s;
    return s;
}

VkSampler vk_default_sampler(bool linear) {
    static VkSampler s[2];
    if (!s[linear]) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s[linear]));
    }
    return s[linear];
}
