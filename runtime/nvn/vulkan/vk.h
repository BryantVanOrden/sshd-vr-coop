// Vulkan backend for the NVN layer (Windows; macOS uses runtime/nvn/metal.m + renderer.m).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (GLSL -> SPIR-V, programs,
// pipelines). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef SKY_USE_VOLK
// sshd-quest: Vulkan through volk (MIT, the sister Breath of the Wild project's copy), loaded at run time - the NDK's libvulkan stub
// exports only Vulkan 1.1, and the VR layer (OpenXR) will want the same loader. Build-wide: VK_NO_PROTOTYPES.
#include <volk.h>
#else
#include <vulkan/vulkan.h>
#endif
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"
#include "../maxwell/shader.h"

void vk_device_fault_report(void);
void vk_memory_report(void);
void vk_memory_line(void);                 // the [mem] line: used / reserved, blocks, replacements alive, upload ring
void vk_memory_allocated(uint64_t size);  // a vkAllocateMemory made outside VMA (counted in that line)
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    if (r_ == VK_ERROR_OUT_OF_DEVICE_MEMORY || r_ == VK_ERROR_OUT_OF_HOST_MEMORY) vk_memory_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import, logic_op, mirror_clamp;
    bool list_restart;         // VK_EXT_primitive_topology_list_restart (exec.c draw_: restart on list topologies; SkywardRecomp fa6f816)
    bool multiview;            // VK 1.1 multiview feature enabled (LARECOMP_SSHD_MV=1 and the GPU has it)
    uint32_t mv_max_views;     // VkPhysicalDeviceVulkan11Properties.maxMultiviewViewCount
    bool has_depth_clamp, has_dual_src_blend, has_fill_mode_non_solid, has_sampler_anisotropy, has_shader_clip_distance;
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[8];
    VkImageView sc_views[8];
} VkG;
extern VkG g_vk;
extern int g_mv;  // multiview wanted (LARECOMP_SSHD_MV, or a stream host; device.c vk_mv_decide); g_vk.multiview says whether the GPU took it
void vk_mv_decide(void);  // at device creation and before every game boot

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
bool vk_window_rendering(VkCommandBuffer cb);  // (device.c: cb has the window image's rendering open)
bool vk_frame_suspend(void);                   // (device.c: ends it if open, true if it did)
void vk_frame_resume(void);
void vk_end_pass(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
typedef struct TexBackend {
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    bool gpu_owned, uploaded, dynamic, custom, custom_enabled;
    void *hd_job;  // asynchronous HD replacement in flight (custom_tex.h), NULL / CUSTOM_TEX_BUSY / a job
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    uint32_t wgen;  // page write tracking generation at the last upload check (textures.c)
    uint32_t unchanged_frames;
    bool scalable, presented;
    uint64_t mv_dep;  // multiview stereo: present count of the last draw into this target whose inputs were per-eye (it must be a 2-layer image too)
    bool stereo;  // 2-layer image (multiview, LARECOMP_SSHD_MV=1): b->layers stays 1 so every old path sees layer 0 = the left eye
    uint64_t touched_frame, frame_cleared;
    uint32_t level_gen;
    float sx, sy;
    float fixed;  // quality.c: a render target allocated this much bigger (projected-shadow textures), 0 = no
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 on upload (runtime/nvn/astc.c)
    bool block;    // custom and block compressed (.sastc / .sbc7): sampled only, never a copy or render target
    bool no_hd;    // was a copy / render target: keeps the original
    bool astc_srgb;
    int tp;              // runtime/nvn/texpatch.c: 0 not checked yet, -1 none, else known UI texture + 1
    uint32_t tp_gen;     // texpatch_generation() it was last uploaded with
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    uint64_t hd_bytes;  // memory of the replacement image it holds (0: the game's own), for the [mem] line
} TexBackend;

TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
// vkCmdBeginRendering with the render area held inside every attachment (a larger one loses the NVIDIA device); logs when it had to. Returns the area used.
VkExtent2D vk_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri, const char *what);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
// Multiview (LARECOMP_SSHD_MV=1). A render view (vk_view render=true) of a stereo image is a 2-layer 2D_ARRAY view while
// vk_mv_attach is set (exec.c begin_pass, for a pass whose every attachment is stereo); else the single layer-0 view.
extern bool vk_mv_attach;
// A sampled view (vk_view render=false, 2D) of a stereo image: both layers as a 2D_ARRAY while vk_mv_sample_array is set (a shader reading it by
// gl_ViewIndex), else the single layer vk_eye_layer (0 = left eye; the present / SBS / stream code sets 1 for the right eye).
extern bool vk_mv_sample_array;
extern int vk_eye_layer;
extern int g_mv_stereo;  // device.c: multiview stereo is driving the frame (LARECOMP_SSHD_MV=1 with SBS / the stream / Quest stereo): one game frame = both eyes
int vk_mv_clean(void);   // exec.c: 1 when the frame just drawn has both layers right (else present layer 0 for both eyes)
// Turns t into a 2-layer scene target (contents restart; call between frames, no pass open). false: not eligible.
bool vk_make_stereo(NvnTexture *t);
bool vk_stereo_eligible(NvnTexture *t);
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
uint64_t vk_frame_counter(void);

// ---- shaders / pipelines (shaders.c)
VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name);  // NULL on failure (logged)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)

// ---- device / window (device.c)
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);

// (fp_host.c) FPCR 0 for the driver's compiler on Android (android-recomp bc2b9ec): vk_fp_host returns the caller's FPCR
// (0: nothing to put back) and sets 0, vk_fp_put puts it back; vk_fp_thread at the start of a host thread made from a game
// thread (it inherited the game's flush-to-zero); vk_fp_wrap_compiles wraps volk's pipeline / shader module creation.
// Windows and Linux x86: no-ops.
#if defined(__ANDROID__) && defined(__aarch64__)
uint64_t vk_fp_host(const char *where);
void vk_fp_put(uint64_t v);
void vk_fp_thread(const char *name);
void vk_fp_wrap_compiles(void);
#else
static inline uint64_t vk_fp_host(const char *where) { (void)where; return 0; }
static inline void vk_fp_put(uint64_t v) { (void)v; }
static inline void vk_fp_thread(const char *name) { (void)name; }
static inline void vk_fp_wrap_compiles(void) {}
#endif
