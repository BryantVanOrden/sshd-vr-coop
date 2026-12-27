// Android: the driver's shader compiler must run with the host's FPCR (0), not the game's flush-to-zero.
//
// Ported from android-recomp (mamcjr, MIT) bc2b9ec "shaders and pipelines compiled with the host's FPCR" (itself from
// LASRecompAndroid 2d4996cf). The game's code (AArch64 inline asm on an ARM host: --simd asm) sets FPCR itself; it stays
// set through the NVN calls on the game's threads, and Linux copies it to every thread made from there. So the Vulkan
// driver's own compiler ran with the game's flush-to-zero: on Qualcomm's driver (891.11) a lit scene came out ~2^12 too
// bright at a bloom pass (Swap2-Native). Every pipeline / shader module creation (wrapped in volk's table), vkCreateDevice,
// shaderc and the host threads that compile or translate run with FPCR 0 and put the caller's FPCR back.
// LARECOMP_VK_GUEST_FPCR=1 (diagnostic): the inherited FPCR kept. Other hosts (Windows, Linux x86): nothing here.
#if defined(__ANDROID__) && defined(__aarch64__)
#include <stdatomic.h>
#include <stdlib.h>

#include "../../rt.h"
#include "vk.h"

static inline uint64_t fp_get(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static inline void fp_set(uint64_t v) { __asm__ volatile("msr fpcr, %0" :: "r"(v)); }
static bool fp_guest_kept(void) {
    static int kept = -1;
    if (kept < 0) { const char *e = getenv("LARECOMP_VK_GUEST_FPCR"); kept = e && atoi(e) != 0; }
    return kept;
}

uint64_t vk_fp_host(const char *where) {
    uint64_t v = fp_get();
    if (!v) return 0;
    static atomic_int logged;
    if (!atomic_exchange(&logged, 1))
        LOG("[vk] %s: started with the game's FPCR 0x%llx, %s\n", where, (unsigned long long)v,
            fp_guest_kept() ? "kept (LARECOMP_VK_GUEST_FPCR)" : "the host's (0) set");
    if (fp_guest_kept()) return 0;
    fp_set(0);
    return v;
}
void vk_fp_put(uint64_t v) { if (v) fp_set(v); }
void vk_fp_thread(const char *name) { (void)vk_fp_host(name); }

#ifdef SKY_USE_VOLK
static PFN_vkCreateGraphicsPipelines real_create_graphics;
static PFN_vkCreateComputePipelines real_create_compute;
static PFN_vkCreateShaderModule real_create_module;
static VKAPI_ATTR VkResult VKAPI_CALL fp_create_graphics(VkDevice d, VkPipelineCache c, uint32_t n,
                                                          const VkGraphicsPipelineCreateInfo *ci,
                                                          const VkAllocationCallbacks *a, VkPipeline *p) {
    uint64_t f = vk_fp_host("a pipeline");
    VkResult r = real_create_graphics(d, c, n, ci, a, p);
    vk_fp_put(f);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fp_create_compute(VkDevice d, VkPipelineCache c, uint32_t n,
                                                         const VkComputePipelineCreateInfo *ci,
                                                         const VkAllocationCallbacks *a, VkPipeline *p) {
    uint64_t f = vk_fp_host("a pipeline");
    VkResult r = real_create_compute(d, c, n, ci, a, p);
    vk_fp_put(f);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fp_create_module(VkDevice d, const VkShaderModuleCreateInfo *ci,
                                                        const VkAllocationCallbacks *a, VkShaderModule *m) {
    uint64_t f = vk_fp_host("a shader module");
    VkResult r = real_create_module(d, ci, a, m);
    vk_fp_put(f);
    return r;
}
// After volkLoadDevice: every caller goes through volk's pointers.
void vk_fp_wrap_compiles(void) {
    if (real_create_graphics) return;
    real_create_graphics = vkCreateGraphicsPipelines, vkCreateGraphicsPipelines = fp_create_graphics;
    real_create_compute = vkCreateComputePipelines, vkCreateComputePipelines = fp_create_compute;
    real_create_module = vkCreateShaderModule, vkCreateShaderModule = fp_create_module;
}
#else
void vk_fp_wrap_compiles(void) {}
#endif
#endif
