// sshd-quest: standalone proof of the DLSS bridge, no game. Built with llvm-mingw (sshd/tools/build_dlss_test.sh), loads dlss_shim.dll at run time.
// Creates a Vulkan device the way runtime/nvn/vulkan/device.c does (Vulkan 1.3, dynamic rendering, sync2, timeline semaphores) but through
// Streamline's vkCreateInstance / vkCreateDevice proxies, renders a synthetic scene on the CPU (pattern panning + a sprite moving the other way,
// jittered every frame, depth and motion vectors known exactly), feeds 1280x720 frames through DLSS Super Resolution to 2560x1440 and writes PNGs
// plus PSNR against a supersampled ground truth. Also prints what Streamline says about frame generation on this GPU / driver.
//   dlss_test.exe [--out DIR] [--frames N] [--mvsign -1|1] [--quality perf|balanced|quality|dlaa] [--fg-window]
//   env LARECOMP_DLSS_JITTER_SIGN=sx,sy flips the sign the shim applies to the jitter (to find the right convention)
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <dbghelp.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "dlss_shim.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s failed: %d (line %d)\n", #x, r_, __LINE__); exit(2); } } while (0)

static void shim_log(int lvl, const char *m) { fprintf(stderr, "[%s] %s\n", lvl == 2 ? "ERR" : lvl == 1 ? "warn" : "info", m); }

// ---------------- PNG (stored deflate) ----------------
static uint32_t crc_table[256];
static void crc_init(void) { for (uint32_t n = 0; n < 256; n++) { uint32_t c = n; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; crc_table[n] = c; } }
static uint32_t crc_upd(uint32_t c, const uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) c = crc_table[(c ^ b[i]) & 255] ^ (c >> 8); return c; }
static void put32(FILE *f, uint32_t v) { uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; fwrite(b, 1, 4, f); }
static void chunk(FILE *f, const char *t, const uint8_t *d, uint32_t n) {
    put32(f, n); fwrite(t, 1, 4, f); if (n) fwrite(d, 1, n, f);
    uint32_t c = crc_upd(0xffffffffu, (const uint8_t *)t, 4); if (n) c = crc_upd(c, d, n); put32(f, c ^ 0xffffffffu);
}
static void write_png(const char *path, const uint8_t *rgba, int w, int h) {
    crc_init();
    FILE *f = fopen(path, "wb"); if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ih[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
    chunk(f, "IHDR", ih, 13);
    size_t rowlen = 1 + (size_t)w * 3, raw = rowlen * h;
    uint8_t *buf = malloc(raw);
    for (int y = 0; y < h; y++) { uint8_t *r = buf + rowlen * y; r[0] = 0; for (int x = 0; x < w; x++) { const uint8_t *s = rgba + ((size_t)y * w + x) * 4; r[1 + x * 3] = s[0]; r[2 + x * 3] = s[1]; r[3 + x * 3] = s[2]; } }
    size_t nblk = (raw + 65534) / 65535, zlen = 2 + raw + nblk * 5 + 4;
    uint8_t *z = malloc(zlen), *p = z; *p++ = 0x78; *p++ = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t off = 0; off < raw; off += 65535) {
        size_t n = raw - off < 65535 ? raw - off : 65535;
        *p++ = off + n >= raw; *p++ = (uint8_t)n; *p++ = (uint8_t)(n >> 8); *p++ = (uint8_t)~n; *p++ = (uint8_t)(~n >> 8);
        memcpy(p, buf + off, n); p += n;
        for (size_t i = 0; i < n; i++) { a = (a + buf[off + i]) % 65521; b = (b + a) % 65521; }
    }
    uint32_t ad = (b << 16) | a; *p++ = (uint8_t)(ad >> 24); *p++ = (uint8_t)(ad >> 16); *p++ = (uint8_t)(ad >> 8); *p++ = (uint8_t)ad;
    chunk(f, "IDAT", z, (uint32_t)(p - z)); chunk(f, "IEND", NULL, 0);
    fclose(f); free(buf); free(z);
}

// ---------------- synthetic scene ----------------
// World = output pixels (2560x1440). Background pattern pans by BG_V per frame, a striped sprite moves by SP_V per frame (texture sticks to it).
#define BG_VX 3.0f
#define BG_VY 1.0f
#define SP_VX (-4.0f)
#define SP_VY 2.0f
static float frac1(float x) { return x - floorf(x); }
static void shade_bg(float x, float y, uint8_t *o) {
    float d = sqrtf((x - 1280.f) * (x - 1280.f) + (y - 720.f) * (y - 720.f));
    float rings = 0.5f + 0.5f * sinf(d * 0.9f);                       // fine concentric rings (aliased at 1x)
    float diag = (frac1((x + y) / 7.0f) < 0.18f) ? 1.f : 0.f;          // thin diagonal lines
    int cx = (int)floorf(x / 48.f), cy = (int)floorf(y / 48.f);
    float chk = ((cx + cy) & 1) ? 0.78f : 0.30f;
    float v = chk * (0.55f + 0.45f * rings);
    v = diag > 0 ? 0.95f : v;
    // fine text-like grid in the lower part: 2px lines every 5px
    if (((int)floorf(y) / 360) % 2 == 1) v = (frac1(x / 5.f) < 0.4f || frac1(y / 5.f) < 0.4f) ? 0.9f : 0.15f;
    o[0] = (uint8_t)(255.f * (v * 0.9f)); o[1] = (uint8_t)(255.f * (v * 0.8f + 0.1f * chk)); o[2] = (uint8_t)(255.f * (v * 0.6f + 0.25f * (1.f - chk)));
}
static void shade_sprite(float u, float v, uint8_t *o) {
    float s = (frac1(u / 9.f) < 0.5f) ? 1.f : 0.2f, t = (frac1(v / 6.f) < 0.5f) ? 1.f : 0.5f;
    float k = s * t;
    o[0] = (uint8_t)(255.f * (0.95f * k + 0.05f)); o[1] = (uint8_t)(255.f * (0.25f * k + 0.05f)); o[2] = (uint8_t)(255.f * (0.15f + 0.1f * k));
}
// sprite: 520 x 360 rectangle, centre moves with time
static void sprite_centre(int t, float *cx, float *cy) { *cx = 1700.f + SP_VX * t; *cy = 560.f + SP_VY * t; }
// returns 1 when (x,y) is on the sprite
static int shade(int t, float x, float y, uint8_t *o) {
    float cx, cy; sprite_centre(t, &cx, &cy);
    if (fabsf(x - cx) < 260.f && fabsf(y - cy) < 180.f) { shade_sprite(x - cx + 260.f, y - cy + 180.f, o); o[3] = 255; return 1; }
    shade_bg(x - BG_VX * t, y - BG_VY * t, o); o[3] = 255; return 0;
}
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= b; r += f * (i % b); i /= b; } return r; }

// ---------------- Vulkan helpers ----------------
static VkPhysicalDevice g_phys; static VkDevice g_dev; static VkQueue g_q; static uint32_t g_qf;
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    fprintf(stderr, "no memory type\n"); exit(2);
}
typedef struct { VkImage img; VkImageView view; VkDeviceMemory mem; VkFormat fmt; uint32_t w, h; VkImageUsageFlags usage; } Img;
static Img make_img(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    Img i = {0}; i.fmt = fmt; i.w = w; i.h = h; i.usage = usage;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    CHECK(vkCreateImage(g_dev, &ci, NULL, &i.img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g_dev, i.img, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(vkAllocateMemory(g_dev, &ai, NULL, &i.mem)); CHECK(vkBindImageMemory(g_dev, i.img, i.mem, 0));
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i.img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = {aspect, 0, 1, 0, 1}};
    CHECK(vkCreateImageView(g_dev, &vi, NULL, &i.view));
    return i;
}
typedef struct { VkBuffer buf; VkDeviceMemory mem; void *ptr; size_t size; } Buf;
static Buf make_buf(size_t size, VkBufferUsageFlags usage) {
    Buf b = {0}; b.size = size;
    VkBufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    CHECK(vkCreateBuffer(g_dev, &ci, NULL, &b.buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g_dev, b.buf, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    CHECK(vkAllocateMemory(g_dev, &ai, NULL, &b.mem)); CHECK(vkBindBufferMemory(g_dev, b.buf, b.mem, 0));
    CHECK(vkMapMemory(g_dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.ptr));
    return b;
}
static void barrier_all(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static void to_general(VkCommandBuffer cb, Img *im, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = im->img, .subresourceRange = {aspect, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static DlssImage to_dlss(const Img *i, VkImageAspectFlags aspect) {
    DlssImage d = {0}; d.image = i->img; d.view = i->view; d.format = i->fmt; d.width = i->w; d.height = i->h; d.usage = i->usage; d.layout = VK_IMAGE_LAYOUT_GENERAL; d.aspect = aspect; return d;
}
static void copy_buf_to_img(VkCommandBuffer cb, Buf *b, Img *i) {
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {i->w, i->h, 1}};
    vkCmdCopyBufferToImage(cb, b->buf, i->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}
static uint16_t f2h(float f) {   // float -> half (round to nearest even enough for our values)
    union { float f; uint32_t u; } v = {f}; uint32_t s = (v.u >> 16) & 0x8000, e = ((v.u >> 23) & 0xff), m = v.u & 0x7fffff;
    if (e == 0) return (uint16_t)s;
    int ne = (int)e - 127 + 15;
    if (ne >= 31) return (uint16_t)(s | 0x7c00);
    if (ne <= 0) { if (ne < -10) return (uint16_t)s; m |= 0x800000; int sh = 14 - ne; return (uint16_t)(s | ((m + (1u << (sh - 1))) >> sh)); }
    return (uint16_t)(s | (ne << 10) | ((m + 0x1000) >> 13));
}

static double psnr(const uint8_t *a, const uint8_t *b, int w, int h, int margin) {
    double se = 0; size_t n = 0;
    for (int y = margin; y < h - margin; y++) for (int x = margin; x < w - margin; x++) for (int c = 0; c < 3; c++) {
        double d = (double)a[((size_t)y * w + x) * 4 + c] - b[((size_t)y * w + x) * 4 + c]; se += d * d; n++; }
    se /= (double)n; return se <= 0 ? 99.0 : 10.0 * log10(255.0 * 255.0 / se);
}

static LONG WINAPI crash_veh(EXCEPTION_POINTERS *ep) {
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (c != EXCEPTION_ACCESS_VIOLATION && c != EXCEPTION_ILLEGAL_INSTRUCTION && c != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    void *a = ep->ExceptionRecord->ExceptionAddress; HMODULE h = NULL; char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &h)) GetModuleFileNameA(h, name, MAX_PATH);
    fprintf(stderr, "CRASH code %08lx at %p = %s+0x%llx (access %s %p)\n", c, a, name, (unsigned long long)((char *)a - (char *)h),
            ep->ExceptionRecord->NumberParameters > 0 && ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", ep->ExceptionRecord->NumberParameters > 1 ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : NULL);
    {   void *fr[24]; USHORT n = CaptureStackBackTrace(0, 24, fr, NULL);
        for (USHORT i = 0; i < n; i++) { HMODULE m2 = NULL; char nm[MAX_PATH] = "?"; if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)fr[i], &m2)) GetModuleFileNameA(m2, nm, MAX_PATH);
            fprintf(stderr, "  #%u %p %s+0x%llx\n", i, fr[i], strrchr(nm, '\\') ? strrchr(nm, '\\') + 1 : nm, (unsigned long long)((char *)fr[i] - (char *)m2)); } }
    {   void **sp = (void **)ep->ContextRecord->Rsp;   // a call through a null pointer leaves its return address on top of the stack
        for (int i = 0; i < 12; i++) { void *v = sp[i]; HMODULE m2 = NULL; char nm[MAX_PATH]; if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)v, &m2) && GetModuleFileNameA(m2, nm, MAX_PATH))
            { char sym[sizeof(SYMBOL_INFO) + 256] = {0}; SYMBOL_INFO *si = (SYMBOL_INFO *)sym; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255; DWORD64 disp = 0;
              const char *fn = SymFromAddr(GetCurrentProcess(), (DWORD64)v, &disp, si) ? si->Name : "";
              fprintf(stderr, "  sp[%d] %p %s+0x%llx %s+0x%llx\n", i, v, strrchr(nm, '\\') ? strrchr(nm, '\\') + 1 : nm, (unsigned long long)((char *)v - (char *)m2), fn, (unsigned long long)disp); } } }
    fflush(stderr); return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------- frame generation through the Streamline swapchain proxies ----------------
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) { return m == WM_CLOSE ? (DestroyWindow(h), 0) : m == WM_DESTROY ? (PostQuitMessage(0), 0) : DefWindowProcA(h, m, w, l); }
static int fg_test(const DlssShimApi *api, const DlssVkProxies *px, VkInstance inst, int fg_on, int frames) {
    const uint32_t W = 1280, H = 720;
    WNDCLASSA wc = {.lpfnWndProc = wndproc, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "dlss_fg_test", .hCursor = LoadCursorA(NULL, IDC_ARROW)};
    RegisterClassA(&wc);
    RECT rc = {0, 0, (LONG)W, (LONG)H}; AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowA("dlss_fg_test", "dlss_test frame generation", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, wc.hInstance, NULL);
    VkWin32SurfaceCreateInfoKHR sci = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = wc.hInstance, .hwnd = hw};
    VkSurfaceKHR surf; CHECK(((PFN_vkCreateWin32SurfaceKHR)px->create_win32_surface)(inst, &sci, NULL, &surf));   // (through the proxy: Streamline records the HWND)
    VkBool32 pres = 0; vkGetPhysicalDeviceSurfaceSupportKHR(g_phys, g_qf, surf, &pres);
    uint32_t nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, surf, &nf, NULL); VkSurfaceFormatKHR sf[32]; if (nf > 32) nf = 32; vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, surf, &nf, sf);
    VkFormat sfmt = sf[0].format; VkColorSpaceKHR scs = sf[0].colorSpace;
    for (uint32_t i = 0; i < nf; i++) if (sf[i].format == VK_FORMAT_R8G8B8A8_UNORM && sf[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sfmt = sf[i].format; scs = sf[i].colorSpace; }
    uint32_t nm = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, surf, &nm, NULL); VkPresentModeKHR pm[8]; if (nm > 8) nm = 8; vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, surf, &nm, pm);
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < nm; i++) if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = VK_PRESENT_MODE_IMMEDIATE_KHR;   // Streamline: VSync off is required for DLSS-G
    VkSurfaceCapabilitiesKHR caps; vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, surf, &caps);
    uint32_t want_imgs = 3; if (want_imgs < caps.minImageCount) want_imgs = caps.minImageCount;
    printf("== FG window test: surface format %d, present mode %d (0 immediate, 2 fifo), presentation support %u, min images %u\n", (int)sfmt, (int)mode, (unsigned)pres, caps.minImageCount);
    DlssFgConfig fc = {.on = fg_on, .frames_to_generate = 1, .back_buffers = want_imgs, .color_w = W, .color_h = H, .mvdepth_w = W, .mvdepth_h = H,
        .color_fmt = sfmt, .mv_fmt = VK_FORMAT_R16G16_SFLOAT, .depth_fmt = VK_FORMAT_R32_SFLOAT, .hudless_fmt = VK_FORMAT_R8G8B8A8_UNORM, .reflex_low_latency = 1};
    if (api->fg_configure(&fc) != 0) { fprintf(stderr, "fg_configure: %s\n", api->last_error()); return 6; }
    VkSwapchainCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf, .minImageCount = want_imgs, .imageFormat = sfmt, .imageColorSpace = scs,
        .imageExtent = {W, H}, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE};
    VkSwapchainKHR sc; CHECK(px->create_swapchain(g_dev, &ci, NULL, &sc));
    uint32_t nimg = 0; px->get_swapchain_images(g_dev, sc, &nimg, NULL); VkImage simg[8]; if (nimg > 8) nimg = 8; px->get_swapchain_images(g_dev, sc, &nimg, simg);
    printf("== swapchain created through the proxy: %u images (asked %u)\n", nimg, want_imgs);

    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_qf};
    VkCommandPool pool; CHECK(vkCreateCommandPool(g_dev, &pci, NULL, &pool));
    enum { NF = 3 };
    VkCommandBuffer cbs[NF]; VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = NF};
    CHECK(vkAllocateCommandBuffers(g_dev, &cai, cbs));
    VkSemaphore acq[NF], prs[NF]; VkFence fen[NF];
    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    for (int i = 0; i < NF; i++) { CHECK(vkCreateSemaphore(g_dev, &semi, NULL, &acq[i])); CHECK(vkCreateSemaphore(g_dev, &semi, NULL, &prs[i])); CHECK(vkCreateFence(g_dev, &fci, NULL, &fen[i])); }
    const VkImageUsageFlags U = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    Img hudless[NF], depth[NF], mvi[NF]; Buf stc[NF], std_[NF], stm[NF];
    VkCommandBuffer cb0 = cbs[0];
    {   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; vkBeginCommandBuffer(cb0, &bi);
        for (int i = 0; i < NF; i++) {
            hudless[i] = make_img(VK_FORMAT_R8G8B8A8_UNORM, W, H, U, VK_IMAGE_ASPECT_COLOR_BIT); depth[i] = make_img(VK_FORMAT_R32_SFLOAT, W, H, U, VK_IMAGE_ASPECT_COLOR_BIT); mvi[i] = make_img(VK_FORMAT_R16G16_SFLOAT, W, H, U, VK_IMAGE_ASPECT_COLOR_BIT);
            to_general(cb0, &hudless[i], VK_IMAGE_ASPECT_COLOR_BIT); to_general(cb0, &depth[i], VK_IMAGE_ASPECT_COLOR_BIT); to_general(cb0, &mvi[i], VK_IMAGE_ASPECT_COLOR_BIT);
            stc[i] = make_buf((size_t)W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); std_[i] = make_buf((size_t)W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); stm[i] = make_buf((size_t)W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); }
        vkEndCommandBuffer(cb0);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb0}; vkResetFences(g_dev, 1, &fen[0]); CHECK(vkQueueSubmit(g_q, 1, &si, fen[0])); CHECK(vkWaitForFences(g_dev, 1, &fen[0], VK_TRUE, UINT64_MAX)); }

    unsigned long long presented = 0, loops = 0; int bad_status = 0, last_status = 0; uint32_t maxgen = 0, minwh = 0;
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    for (int n = 0; n < frames; n++) {
        MSG msg; while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        int f = n % NF;
        vkWaitForFences(g_dev, 1, &fen[f], VK_TRUE, UINT64_MAX); vkResetFences(g_dev, 1, &fen[f]);
        api->frame_begin((uint32_t)n);
        api->reflex_sleep(); api->marker(DLSS_M_SIM_START);
        // CPU "render" of the frame: native resolution, no jitter (FG wants the final frame + exact vectors)
        uint8_t *pc = stc[f].ptr; float *pdp = std_[f].ptr; uint16_t *pmv = stm[f].ptr;
        for (uint32_t y = 0; y < H; y += 1) for (uint32_t x = 0; x < W; x++) {
            uint8_t p4[4]; int isp = shade(n, (float)x * 2.0f + 1.0f, (float)y * 2.0f + 1.0f, p4); size_t k = (size_t)y * W + x; memcpy(pc + k * 4, p4, 4);
            pdp[k] = isp ? 0.02f : 0.01f; pmv[k * 2] = f2h(-(isp ? SP_VX : BG_VX) / 2.0f); pmv[k * 2 + 1] = f2h(-(isp ? SP_VY : BG_VY) / 2.0f); }
        api->marker(DLSS_M_SIM_END); api->marker(DLSS_M_RENDER_START);
        uint32_t idx = 0;
        VkResult ar = px->acquire_next_image(g_dev, sc, UINT64_MAX, acq[f], VK_NULL_HANDLE, &idx);   // (Streamline signals acq[f] when it is safe to render)
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) { fprintf(stderr, "acquire: %d\n", ar); return 6; }
        VkCommandBuffer cb = cbs[f]; vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; vkBeginCommandBuffer(cb, &bi);
        copy_buf_to_img(cb, &stc[f], &hudless[f]); copy_buf_to_img(cb, &std_[f], &depth[f]); copy_buf_to_img(cb, &stm[f], &mvi[f]); barrier_all(cb);
        VkImageMemoryBarrier b1 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = simg[idx], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
        VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {W, H, 1}};
        vkCmdCopyImage(cb, hudless[f].img, VK_IMAGE_LAYOUT_GENERAL, simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);   // (no HUD here: the finished frame == the hudless one)
        VkImageMemoryBarrier b2 = b1; b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = 0; b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
        DlssCamera cam = {0}; cam.mv_scale[0] = 1.0f / W; cam.mv_scale[1] = 1.0f / H; cam.near_plane = 1.f; cam.far_plane = INFINITY; cam.fov_y = 1.0f; cam.aspect = (float)W / H;
        cam.depth_inverted = 1; cam.mv_includes_camera = 1; cam.render_w = W; cam.render_h = H; cam.reset = (n == 0);
        api->set_constants(&cam);
        DlssFgFrame ff = {.cb = cb, .hudless = to_dlss(&hudless[f], VK_IMAGE_ASPECT_COLOR_BIT), .depth = to_dlss(&depth[f], VK_IMAGE_ASPECT_COLOR_BIT), .mv = to_dlss(&mvi[f], VK_IMAGE_ASPECT_COLOR_BIT)};
        if (api->fg_tag(&ff) != 0) { fprintf(stderr, "fg_tag: %s\n", api->last_error()); return 6; }
        vkEndCommandBuffer(cb);
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq[f], .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &prs[f]};
        CHECK(vkQueueSubmit(g_q, 1, &si, fen[f]));
        api->marker(DLSS_M_RENDER_END);
        api->marker(DLSS_M_PRESENT_START);
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &prs[f], .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx};
        VkResult pr = px->queue_present(g_q, &pi);
        api->marker(DLSS_M_PRESENT_END);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) { fprintf(stderr, "present: %d\n", pr); return 6; }
        if (n == 100) { presented = 0; loops = 0; QueryPerformanceCounter(&t0); }   // (statistics after a warm-up of 100 frames)
        loops++;
        DlssFgState st; if (api->fg_state(&st) == 0) { presented += st.frames_presented_since_last; last_status = st.status; if (n > 30 && st.status) bad_status++; maxgen = st.frames_to_generate_max; minwh = st.min_width_or_height; }
    }
    QueryPerformanceCounter(&t1); double sec = (double)(t1.QuadPart - t0.QuadPart) / fq.QuadPart;
    vkDeviceWaitIdle(g_dev);
    printf("== FG %s: %llu game frames (after 100 warm-up) in %.2f s (%.1f fps rendered), Streamline reports %llu presented frames (%.2f per game frame, %.1f fps shown); status bits last=%d, bad after warm-up=%d; max frames to generate %u, min width/height %u\n",
           fg_on ? "ON" : "OFF", loops, sec, loops / sec, presented, loops ? (double)presented / loops : 0.0, presented / sec, last_status, bad_status, maxgen, minwh);
    DlssFgConfig off = fc; off.on = 0; api->fg_configure(&off);
    px->device_wait_idle(g_dev); px->destroy_swapchain(g_dev, sc, NULL);
    DestroyWindow(hw);
    return 0;
}

int main(int argc, char **argv) {
    AddVectoredExceptionHandler(1, crash_veh);
    if (getenv("DLSS_SYMS")) { SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME); SymInitialize(GetCurrentProcess(), getenv("DLSS_SYMS"), TRUE); }   // (PDBs of the SDK: symbols\)
    const char *outdir = "."; int frames = 40; float mvsign = 1.f; int want_fg = 1, fg_window = 0, fg_on = 1, no_sr = 0; DlssQuality quality = DLSS_Q_PERFORMANCE; const char *qname = "perf";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mvsign") && i + 1 < argc) mvsign = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-fg")) want_fg = 0;
        else if (!strcmp(argv[i], "--fg-window")) fg_window = 1;
        else if (!strcmp(argv[i], "--fg-off")) fg_on = 0;
        else if (!strcmp(argv[i], "--no-sr")) no_sr = 1;
        else if (!strcmp(argv[i], "--quality") && i + 1 < argc) { qname = argv[++i]; quality = !strcmp(qname, "dlaa") ? DLSS_Q_DLAA : !strcmp(qname, "quality") ? DLSS_Q_QUALITY : !strcmp(qname, "balanced") ? DLSS_Q_BALANCED : DLSS_Q_PERFORMANCE; }
    }
    char dir[MAX_PATH]; GetModuleFileNameA(NULL, dir, MAX_PATH); char *sl = strrchr(dir, '\\'); if (sl) *sl = 0;
    char shim_path[MAX_PATH]; snprintf(shim_path, sizeof shim_path, "%s\\dlss_shim.dll", dir);
    HMODULE m = LoadLibraryExA(shim_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) { fprintf(stderr, "dlss_shim.dll not loadable (%lu): fall back, no DLSS\n", GetLastError()); return 3; }
    PFN_dlss_shim_get_api get = (PFN_dlss_shim_get_api)GetProcAddress(m, "dlss_shim_get_api");
    const DlssShimApi *api = get ? get(DLSS_SHIM_ABI) : NULL;
    if (!api) { fprintf(stderr, "dlss_shim.dll has no matching API\n"); return 3; }
    DlssShimInit in = {.abi = DLSS_SHIM_ABI, .log = shim_log, .want_sr = 1, .want_fg = want_fg, .dev_binaries = getenv("DLSS_DEV") != NULL, .verbose = getenv("DLSS_VERBOSE") != NULL};
    if (getenv("DLSS_APPID")) in.app_id = (uint32_t)atoi(getenv("DLSS_APPID")); if (getenv("DLSS_PROJECT")) in.project_id = getenv("DLSS_PROJECT");
    char logdir[MAX_PATH]; snprintf(logdir, sizeof logdir, "%s", outdir); in.log_dir = logdir;
    if (api->init(&in) != 0) { fprintf(stderr, "DLSS unavailable: %s\n", api->last_error()); return 3; }
    DlssVkProxies px; api->get_proxies(&px);

    // instance through Streamline's proxy
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "dlss_test", .apiVersion = VK_API_VERSION_1_3};
    const char *iext[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};   // (Streamline wants it for its debug names; without it sl.common crashed in init)
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = fg_window ? 3 : 1, .ppEnabledExtensionNames = iext};
    VkInstance inst; CHECK(px.create_instance(&ici, NULL, &inst));
    api->instance_ready(inst); api->get_proxies(&px);
    uint32_t np = 0; px.enum_physical_devices(inst, &np, NULL); VkPhysicalDevice pd[8]; if (np > 8) np = 8; px.enum_physical_devices(inst, &np, pd);   // (the proxy one: it maps device -> instance for Streamline)
    g_phys = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < np; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p); fprintf(stderr, "gpu %u: %s (vendor %04x)\n", i, p.deviceName, p.vendorID); if (p.vendorID == 0x10de && !g_phys) g_phys = pd[i]; }
    if (!g_phys) { fprintf(stderr, "no NVIDIA Vulkan device\n"); return 3; }
    DlssShimCaps caps; api->query(g_phys, &caps);
    printf("== Streamline %s  DLSS SR NGX %s  DLSS-G NGX %s\n", caps.sl_version, caps.dlss_ngx_version, caps.dlssg_ngx_version);
    const struct { const char *n; DlssFeatureReq *r; } feats[] = {{"DLSS SR", &caps.sr}, {"DLSS-G (frame generation)", &caps.fg}, {"Reflex", &caps.reflex}};
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !want_fg) continue;
        DlssFeatureReq *r = feats[i].r;
        printf("== %s: supported=%d (%s) vulkan_ok=%d hw_sched_required=%d vsync_off_required=%d\n   driver %u.%u.%u (needs >= %u.%u.%u)  os %u.%u.%u (needs >= %u.%u.%u)  max viewports %u\n"
               "   extra vk queues: graphics %u compute %u optical-flow %u\n   instance ext: %s\n   device ext: %s\n   vk1.2 features: %s\n   vk1.3 features: %s\n",
               feats[i].n, r->supported, r->result_str, r->vulkan_ok, r->hw_sched_required, r->vsync_off_required,
               r->driver_detected[0], r->driver_detected[1], r->driver_detected[2], r->driver_required[0], r->driver_required[1], r->driver_required[2],
               r->os_detected[0], r->os_detected[1], r->os_detected[2], r->os_required[0], r->os_required[1], r->os_required[2], r->max_viewports,
               r->vk_graphics_queues, r->vk_compute_queues, r->vk_opticalflow_queues, r->vk_inst_ext, r->vk_dev_ext, r->vk_feat12, r->vk_feat13);
    }
    fflush(stdout);
    if (!caps.sr.supported) { fprintf(stderr, "DLSS SR not supported here: %s\n", caps.sr.result_str); return 4; }

    // device (the features device.c asks for), through the proxy
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &nq, NULL); VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16; vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &nq, qp);
    g_qf = 0xffffffffu; for (uint32_t i = 0; i < nq; i++) if ((qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) { g_qf = i; break; }
    float prio = 1.f; VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_qf, .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE, .pNext = &f13};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext};
    CHECK(px.create_device(g_phys, &di, NULL, &g_dev));
    vkGetDeviceQueue(g_dev, g_qf, 0, &g_q);
    if (api->device_ready(inst, g_phys, g_dev) != 0) { fprintf(stderr, "device_ready: %s\n", api->last_error()); return 4; }
    api->get_proxies(&px);   // (device level proxies are filled by device_ready)

    if (no_sr) { int rcf = fg_test(api, &px, inst, fg_on, frames > 40 ? frames : 360); api->shutdown(); return rcf; }
    uint32_t rw = 0, rh = 0, minw, minh, maxw, maxh; const uint32_t OW = 2560, OH = 1440;
    if (api->sr_optimal(quality, OW, OH, &rw, &rh, &minw, &minh, &maxw, &maxh) != 0) { fprintf(stderr, "sr_optimal: %s\n", api->last_error()); return 4; }
    printf("== DLSS SR %s: output %ux%u -> optimal render %ux%u (dynamic range %ux%u .. %ux%u)\n", qname, OW, OH, rw, rh, minw, minh, maxw, maxh);
    if (quality == DLSS_Q_DLAA) { rw = OW; rh = OH; }

    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_qf};
    VkCommandPool pool; CHECK(vkCreateCommandPool(g_dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb; CHECK(vkAllocateCommandBuffers(g_dev, &cai, &cb));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CHECK(vkCreateFence(g_dev, &fci, NULL, &fence));

    const VkImageUsageFlags U = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    Img color = make_img(VK_FORMAT_R8G8B8A8_UNORM, rw, rh, U, VK_IMAGE_ASPECT_COLOR_BIT);
    Img depth = make_img(VK_FORMAT_R32_SFLOAT, rw, rh, U, VK_IMAGE_ASPECT_COLOR_BIT);
    Img mv = make_img(VK_FORMAT_R16G16_SFLOAT, rw, rh, U, VK_IMAGE_ASPECT_COLOR_BIT);
    Img out = make_img(VK_FORMAT_R8G8B8A8_UNORM, OW, OH, U, VK_IMAGE_ASPECT_COLOR_BIT);
    Buf sc = make_buf((size_t)rw * rh * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT), sd = make_buf((size_t)rw * rh * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
        sm = make_buf((size_t)rw * rh * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT), rb = make_buf((size_t)OW * OH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    {   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        to_general(cb, &color, VK_IMAGE_ASPECT_COLOR_BIT); to_general(cb, &depth, VK_IMAGE_ASPECT_COLOR_BIT); to_general(cb, &mv, VK_IMAGE_ASPECT_COLOR_BIT); to_general(cb, &out, VK_IMAGE_ASPECT_COLOR_BIT);
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        CHECK(vkQueueSubmit(g_q, 1, &si, fence)); CHECK(vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX)); vkResetFences(g_dev, 1, &fence); }

    float sx = (float)OW / rw, sy = (float)OH / rh;   // output px per render px
    int phases = (int)(8.0f * sx * sx); if (phases < 8) phases = 8;
    uint8_t *dlss_png = malloc((size_t)OW * OH * 4);
    double t_eval = 0; int ok_frames = 0;
    for (int t = 0; t < frames; t++) {
        float jx = halton(t % phases + 1, 2) - 0.5f, jy = halton(t % phases + 1, 3) - 0.5f;
        if (quality == DLSS_Q_DLAA) { /* same jitter */ }
        // CPU render: one point sample per render pixel at (pixel centre + jitter), in output pixel coordinates
        uint8_t *pc = sc.ptr; float *pd2 = sd.ptr; uint16_t *pm = sm.ptr;
        for (uint32_t y = 0; y < rh; y++) for (uint32_t x = 0; x < rw; x++) {
            float wx = ((float)x + 0.5f + jx) * sx, wy = ((float)y + 0.5f + jy) * sy;
            uint8_t px4[4]; int isp = shade(t, wx, wy, px4);
            size_t k = (size_t)y * rw + x; memcpy(pc + k * 4, px4, 4);
            pd2[k] = isp ? 0.02f : 0.01f;                                  // reverse Z: nearer = larger
            float vx = (isp ? SP_VX : BG_VX) / sx, vy = (isp ? SP_VY : BG_VY) / sy;   // render px per frame the content moves
            pm[k * 2] = f2h(-vx * mvsign); pm[k * 2 + 1] = f2h(-vy * mvsign);          // mv = previous - current
        }
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        copy_buf_to_img(cb, &sc, &color); copy_buf_to_img(cb, &sd, &depth); copy_buf_to_img(cb, &sm, &mv); barrier_all(cb);
        api->frame_begin((uint32_t)t);
        DlssCamera cam = {0};
        cam.jitter[0] = jx; cam.jitter[1] = jy; cam.mv_scale[0] = 1.0f / rw; cam.mv_scale[1] = 1.0f / rh;
        cam.near_plane = 1.f; cam.far_plane = INFINITY; cam.fov_y = 1.0f; cam.aspect = (float)rw / rh; cam.reset = (t == 0);
        cam.depth_inverted = 1; cam.mv_includes_camera = 1; cam.render_w = rw; cam.render_h = rh;
        if (api->set_constants(&cam) != 0) { fprintf(stderr, "set_constants: %s\n", api->last_error()); return 5; }
        DlssSrFrame f = {0};
        f.cb = cb; f.mode = quality; f.color = to_dlss(&color, VK_IMAGE_ASPECT_COLOR_BIT); f.depth = to_dlss(&depth, VK_IMAGE_ASPECT_COLOR_BIT);
        f.mv = to_dlss(&mv, VK_IMAGE_ASPECT_COLOR_BIT); f.output = to_dlss(&out, VK_IMAGE_ASPECT_COLOR_BIT);
        f.render_w = rw; f.render_h = rh; f.out_w = OW; f.out_h = OH; f.pre_exposure = 1.f; f.hdr = 0;
        if (api->sr_evaluate(&f) != 0) { fprintf(stderr, "sr_evaluate (frame %d): %s\n", t, api->last_error()); return 5; }
        ok_frames++;
        barrier_all(cb);
        if (t == frames - 1) { VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {OW, OH, 1}}; vkCmdCopyImageToBuffer(cb, out.img, VK_IMAGE_LAYOUT_GENERAL, rb.buf, 1, &c); }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        LARGE_INTEGER a, b2, fq; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&fq);
        CHECK(vkQueueSubmit(g_q, 1, &si, fence)); CHECK(vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX)); vkResetFences(g_dev, 1, &fence);
        QueryPerformanceCounter(&b2); if (t >= 8) t_eval += (double)(b2.QuadPart - a.QuadPart) / fq.QuadPart;
    }
    printf("== %d frames evaluated (%d without error), mean submit+wait of a frame after warm-up %.2f ms (incl. CPU staging copies)\n", frames, ok_frames, 1000.0 * t_eval / (frames > 8 ? frames - 8 : 1));
    uint64_t vram = api->vram_estimate(); printf("== DLSS SR VRAM estimate %.1f MiB\n", vram / 1048576.0);
    memcpy(dlss_png, rb.ptr, (size_t)OW * OH * 4);

    // references at the last frame T
    int T = frames - 1;
    uint8_t *gt = malloc((size_t)OW * OH * 4), *bil = malloc((size_t)OW * OH * 4), *inp = malloc((size_t)rw * rh * 4);
    for (uint32_t y = 0; y < OH; y++) for (uint32_t x = 0; x < OW; x++) {   // 3x3 supersampled ground truth
        float acc[3] = {0, 0, 0}; for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) { uint8_t p4[4]; shade(T, x + (i + 0.5f) / 3.f, y + (j + 0.5f) / 3.f, p4); for (int c = 0; c < 3; c++) acc[c] += p4[c]; }
        for (int c = 0; c < 3; c++) gt[((size_t)y * OW + x) * 4 + c] = (uint8_t)(acc[c] / 9.f + 0.5f); gt[((size_t)y * OW + x) * 4 + 3] = 255; }
    for (uint32_t y = 0; y < rh; y++) for (uint32_t x = 0; x < rw; x++) { shade(T, ((float)x + 0.5f) * sx, ((float)y + 0.5f) * sy, &inp[((size_t)y * rw + x) * 4]); }   // un-jittered input
    for (uint32_t y = 0; y < OH; y++) for (uint32_t x = 0; x < OW; x++) {   // bilinear upscale of that
        float u = ((float)x + 0.5f) / sx - 0.5f, v = ((float)y + 0.5f) / sy - 0.5f; int x0 = (int)floorf(u), y0 = (int)floorf(v); float fx = u - x0, fy = v - y0;
        for (int c = 0; c < 3; c++) {
            #define PX(xx, yy) inp[(((size_t)((yy) < 0 ? 0 : (yy) >= (int)rh ? (int)rh - 1 : (yy)) * rw) + ((xx) < 0 ? 0 : (xx) >= (int)rw ? (int)rw - 1 : (xx))) * 4 + c]
            float a = PX(x0, y0) * (1 - fx) + PX(x0 + 1, y0) * fx, b = PX(x0, y0 + 1) * (1 - fx) + PX(x0 + 1, y0 + 1) * fx;
            bil[((size_t)y * OW + x) * 4 + c] = (uint8_t)(a * (1 - fy) + b * fy + 0.5f); }
        bil[((size_t)y * OW + x) * 4 + 3] = 255; }
    int margin = 32;
    double p_bil = psnr(bil, gt, OW, OH, margin), p_dlss = psnr(dlss_png, gt, OW, OH, margin);
    printf("== PSNR vs 3x3-supersampled ground truth (frame %d, margin %d px): bilinear %.2f dB, DLSS %.2f dB (%+.2f dB)\n", T, margin, p_bil, p_dlss, p_dlss - p_bil);

    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\dlss_sr_input_%ux%u.png", outdir, rw, rh); write_png(path, inp, rw, rh);
    snprintf(path, sizeof path, "%s\\dlss_sr_bilinear_%ux%u.png", outdir, OW, OH); write_png(path, bil, OW, OH);
    snprintf(path, sizeof path, "%s\\dlss_sr_dlss_%ux%u.png", outdir, OW, OH); write_png(path, dlss_png, OW, OH);
    snprintf(path, sizeof path, "%s\\dlss_sr_groundtruth_%ux%u.png", outdir, OW, OH); write_png(path, gt, OW, OH);
    // before / after strip: 3 crops (bilinear | DLSS | truth) of the region around the sprite edge and the ring centre
    {   int cw = 420, ch = 300, cx0 = 1380, cy0 = 330; float scx, scy; sprite_centre(T, &scx, &scy); cx0 = (int)(scx - 260 - 120); cy0 = (int)(scy - 180 - 40);
        if (cx0 < 0) cx0 = 0; if (cy0 < 0) cy0 = 0;
        uint8_t *strip = malloc((size_t)(cw * 3 + 8) * ch * 4); memset(strip, 255, (size_t)(cw * 3 + 8) * ch * 4);
        const uint8_t *srcs[3] = {bil, dlss_png, gt};
        for (int s = 0; s < 3; s++) for (int y = 0; y < ch; y++) for (int x = 0; x < cw; x++) memcpy(&strip[((size_t)y * (cw * 3 + 8) + s * (cw + 4) + x) * 4], &srcs[s][((size_t)(cy0 + y) * OW + (cx0 + x)) * 4], 4);
        snprintf(path, sizeof path, "%s\\dlss_sr_before_after.png", outdir); write_png(path, strip, cw * 3 + 8, ch); free(strip); }
    printf("== wrote PNGs to %s\n", outdir);

    // frame generation side of the report
    printf("== frame generation: supported=%d (%s)\n", caps.fg.supported, caps.fg.result_str);
    fflush(stdout);
    vkDeviceWaitIdle(g_dev);
    api->sr_release();
    if (fg_window && caps.fg.supported) { int rcf = fg_test(api, &px, inst, fg_on, 360); api->shutdown(); return rcf; }
    api->shutdown();
    return 0;
}
