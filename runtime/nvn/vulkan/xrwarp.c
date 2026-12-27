// sshd-quest VR (Quest standalone, LARECOMP_SSHD_XR_WARP=1, off by default): a depth-aware positional reprojection of the last eye images to the CURRENT head pose,
// once per DISPLAY frame. The game (50-67 fps) and the display (72 Hz) do not run in step, and the compositor only corrects rotation, so a strafe past a
// near object shows it doubled or smeared. Here the frame thread redraws each eye's image as a depth mesh seen from the head pose of the display time:
//   game thread (device.c, multiview stereo): after each eye's window image is finished it is copied (and the scene depth layer of that eye) into the next of three
//     capture sets; after the frame's submission xrwarp_commit() publishes the set with the pose / field the eyes were drawn for;
//   frame thread (xr.c frame_once): xrwarp_frame() draws a grid mesh per eye: each vertex takes the depth stored under it (1 / distance in game units, reverse Z; 100 units
//     a metre), unprojects it with the render eye's field and pose, moves it into the current eye and projects it with the current field. A depth buffer lets the nearer
//     sheet win where the mesh folds over. The result goes into a warp swapchain (xr.c) that the layer carries with the CURRENT poses, so the compositor adds only its own
//     rotation timewarp. Prototype: no disocclusion fill (stretched triangles at silhouettes, black at the image edge), the HUD in the eye image is warped with the world.
// The frame thread submits on the game's queue through vkQueueSubmit2, which xr.c wraps with xr_queue_lock (xr_hook_queue_submit). GPU time: "[xrwarp]" every 144 frames.
#include "vk.h"
#include "shaders.h"
#ifdef SKY_XR
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../../xr/xr.h"
#include "../../rt.h"

#define NSET 3
#define GRID 96   // cells per eye side
typedef struct {
    VkImage col[2], dep[2];
    VmaAllocation cm[2], dm[2];
    VkImageView colv[2], depv[2];
    VkDescriptorSet ds[2];
    XrEyeMeta meta[2];
} WSet;
static struct {
    int tried, ok;
    uint32_t cw, ch, dw, dh;
    WSet set[NSET];
    int cap;                        // the set the game thread is filling
    _Atomic int latest;             // the newest committed set (-1: none)
    VkImage out[2], zimg;
    VmaAllocation om[2], zm;
    VkImageView outv[2], zv;
    VkSampler samp_lin, samp_near;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkQueryPool qp;
    double acc_gpu, acc_cpu;
    uint32_t nfr, nlate;
    uint64_t seq_used;
    VkBuffer dumpb;
    VmaAllocation dumpm;
    void *dumpp;
    uint64_t dframe;
    int dump_now;
} W = {.latest = -1};

static const char *k_vs =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D colTex;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depTex;\n"
    "layout(push_constant) uniform PC { vec4 m0; vec4 m1; vec4 m2; vec4 rt; vec4 ct; vec4 ex; } pc;\n"   // rows of the render-eye -> current-eye transform (xyz | translation in w); tangents l r u d; ex.x = grid cells
    "layout(location = 0) out vec2 uv;\n"
    "void main() {\n"
    "  const ivec2 o6[6] = ivec2[](ivec2(0,0), ivec2(1,0), ivec2(0,1), ivec2(1,0), ivec2(1,1), ivec2(0,1));\n"
    "  int N = int(pc.ex.x + 0.5);\n"
    "  int cell = gl_VertexIndex / 6, k = gl_VertexIndex % 6;\n"
    "  ivec2 g = ivec2(cell % N, cell / N) + o6[k];\n"
    "  uv = vec2(g) / float(N);\n"
    "  float s = texture(depTex, uv).r;\n"                 // 1 / distance in game units (reverse Z), 0 = infinity
    "  float z = 0.01 / max(s, 1e-5);\n"                    // metres along the view axis
    "  vec2 t = vec2(-pc.rt.x + (pc.rt.x + pc.rt.y) * uv.x, pc.rt.z - (pc.rt.z + pc.rt.w) * uv.y);\n"
    "  vec3 pv = vec3(t * z, -z);\n"
    "  vec3 pcur = vec3(dot(pc.m0.xyz, pv) + pc.m0.w, dot(pc.m1.xyz, pv) + pc.m1.w, dot(pc.m2.xyz, pv) + pc.m2.w);\n"
    "  if (pcur.z > -0.02) { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); return; }\n"
    "  float x = pcur.x / -pcur.z, y = pcur.y / -pcur.z;\n"
    "  float u2 = (x + pc.ct.x) / (pc.ct.x + pc.ct.y), v2 = (pc.ct.z - y) / (pc.ct.z + pc.ct.w);\n"
    "  gl_Position = vec4(2.0 * u2 - 1.0, 2.0 * v2 - 1.0, clamp(-pcur.z / 2000.0, 0.0, 1.0), 1.0);\n"
    "}\n";
static const char *k_fs =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D colTex;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depTex;\n"
    "layout(location = 0) in vec2 uv;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { o = vec4(texture(colTex, uv).rgb, 1.0); }\n";

bool xrwarp_wanted(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_XR_WARP"); on = e && atoi(e) != 0; if (on) LOG("[xrwarp] LARECOMP_SSHD_XR_WARP=1: depth reprojection of the eye images to the display-time head pose\n"); }
    return on;
}

static void barrier_all(VkCommandBuffer cb) { vk_full_barrier(cb); }
static void layout_general(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = 0,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img, .subresourceRange = {asp, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}
static bool make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp, VkImage *img, VmaAllocation *mem, VkImageView *view) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, img, mem, NULL) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt, .subresourceRange = {asp, 0, 1, 0, 1}};
    return vkCreateImageView(g_vk.dev, &vi, NULL, view) == VK_SUCCESS;
}

// First capture: sizes are known (the window image, the scene depth). Everything is made here, on the game thread.
static bool warp_init(VkCommandBuffer cbi, uint32_t cw, uint32_t ch, uint32_t dw, uint32_t dh) {
    W.tried = 1;
    W.cw = cw, W.ch = ch, W.dw = dw, W.dh = dh;
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    if (vkCreateCommandPool(g_vk.dev, &pci, NULL, &W.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = W.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(g_vk.dev, &ai, &W.cb) != VK_SUCCESS) return false;
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(g_vk.dev, &fi, NULL, &W.fence) != VK_SUCCESS) return false;
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    vkCreateQueryPool(g_vk.dev, &qi, NULL, &W.qp);
    VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    vkCreateSampler(g_vk.dev, &sci, NULL, &W.samp_lin);
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    vkCreateSampler(g_vk.dev, &sci, NULL, &W.samp_near);
    VkDescriptorSetLayoutBinding lb[2];
    for (int i = 0; i < 2; i++) lb[i] = (VkDescriptorSetLayoutBinding){.binding = (uint32_t)i, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
                                                                         .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = lb};
    vkCreateDescriptorSetLayout(g_vk.dev, &dli, NULL, &W.dsl);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NSET * 2 * 2};
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = NSET * 2, .poolSizeCount = 1, .pPoolSizes = &ps};
    vkCreateDescriptorPool(g_vk.dev, &dpi, NULL, &W.dpool);
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 96};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &W.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &W.pl);
    // images
    const VkImageUsageFlags cu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (int s = 0; s < NSET; s++)
        for (int e = 0; e < 2; e++) {
            if (!make_image(cw, ch, VK_FORMAT_R8G8B8A8_UNORM, cu, VK_IMAGE_ASPECT_COLOR_BIT, &W.set[s].col[e], &W.set[s].cm[e], &W.set[s].colv[e])) return false;
            if (!make_image(dw, dh, VK_FORMAT_D32_SFLOAT, cu, VK_IMAGE_ASPECT_DEPTH_BIT, &W.set[s].dep[e], &W.set[s].dm[e], &W.set[s].depv[e])) return false;
            VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = W.dpool, .descriptorSetCount = 1, .pSetLayouts = &W.dsl};
            if (vkAllocateDescriptorSets(g_vk.dev, &dai, &W.set[s].ds[e]) != VK_SUCCESS) return false;
            VkDescriptorImageInfo ii[2] = {{W.samp_lin, W.set[s].colv[e], VK_IMAGE_LAYOUT_GENERAL}, {W.samp_near, W.set[s].depv[e], VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wr[2];
            for (int i = 0; i < 2; i++) wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = W.set[s].ds[e], .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                                                        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
            vkUpdateDescriptorSets(g_vk.dev, 2, wr, 0, NULL);
        }
    for (int e = 0; e < 2; e++)
        if (!make_image(cw, ch, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &W.out[e], &W.om[e], &W.outv[e])) return false;
    if (!make_image(cw, ch, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, &W.zimg, &W.zm, &W.zv)) return false;
    // pipeline
    size_t nv = 0, nf = 0;
    uint32_t *vs = vk_glsl_to_spirv(k_vs, STAGE_VERTEX, "xrwarp.vert", &nv), *fs = vk_glsl_to_spirv(k_fs, STAGE_FRAGMENT, "xrwarp.frag", &nf);
    if (!vs || !fs) return false;
    VkShaderModuleCreateInfo smv = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nv * 4, .pCode = vs}, smf = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nf * 4, .pCode = fs};
    VkShaderModule mv, mf;
    vkCreateShaderModule(g_vk.dev, &smv, NULL, &mv);
    vkCreateShaderModule(g_vk.dev, &smf, NULL, &mf);
    VkPipelineShaderStageCreateInfo st[2] = {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = mv, .pName = "main"},
                                             {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = mf, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rc, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = W.pl};
    VkResult pr2 = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &gp, NULL, &W.pipe);
    free(vs), free(fs);
    if (pr2 != VK_SUCCESS) { LOG("[xrwarp] pipeline creation failed (%d)\n", (int)pr2); return false; }
    // every image to GENERAL once
    for (int s = 0; s < NSET; s++)
        for (int e = 0; e < 2; e++) { layout_general(cbi, W.set[s].col[e], VK_IMAGE_ASPECT_COLOR_BIT); layout_general(cbi, W.set[s].dep[e], VK_IMAGE_ASPECT_DEPTH_BIT); }
    for (int e = 0; e < 2; e++) layout_general(cbi, W.out[e], VK_IMAGE_ASPECT_COLOR_BIT);
    layout_general(cbi, W.zimg, VK_IMAGE_ASPECT_DEPTH_BIT);
    barrier_all(cbi);
    LOG("[xrwarp] ready: colour %ux%u, scene depth %ux%u, %d x %d cells per eye, %d capture sets\n", cw, ch, dw, dh, GRID, GRID, NSET);
    W.ok = 1;
    return true;
}

// ---- game thread
// The eye's finished window image (still in TRANSFER_SRC, device.c xr_present_copy) into the capture set. Eye 0 starts a new set.
void xrwarp_capture_color(VkCommandBuffer cb, int eye, VkImage window, uint32_t w, uint32_t h, uint32_t depth_w, uint32_t depth_h) {
    if (!xrwarp_wanted() || eye < 0 || eye > 1) return;
    if (!W.tried && !warp_init(cb, w, h, depth_w ? depth_w : w, depth_h ? depth_h : h)) { LOG("[xrwarp] setup failed: no warp\n"); return; }
    if (!W.ok || w != W.cw || h != W.ch) return;
    if (eye == 0) { int l = atomic_load(&W.latest); W.cap = (l + 1) % NSET; }
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {w, h, 1}};
    vkCmdCopyImage(cb, window, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, W.set[W.cap].col[eye], VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}
// The scene depth (the eye's layer, the game's depth format D32S8 / D32) into the capture set. Only the depth aspect is copied.
void xrwarp_capture_depth(VkCommandBuffer cb, int eye, VkImage depth, uint32_t w, uint32_t h, uint32_t layer) {
    if (!W.ok || eye < 0 || eye > 1 || w != W.dw || h != W.dh) return;
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1}, .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .extent = {w, h, 1}};
    vkCmdCopyImage(cb, depth, VK_IMAGE_LAYOUT_GENERAL, W.set[W.cap].dep[eye], VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}
bool xrwarp_ready(void) { return W.ok; }
// After the submission that holds both eyes' copies: the set is complete; the poses / fields the eyes were drawn for ride with it.
void xrwarp_commit(const XrEyeMeta *m0, const XrEyeMeta *m1) {
    if (!W.ok || !m0 || !m1 || !m0->valid || !m1->valid) return;
    W.set[W.cap].meta[0] = *m0, W.set[W.cap].meta[1] = *m1;
    atomic_store(&W.latest, W.cap);
}

// ---- frame thread
static void qmul_(const float *a, const float *b, float *o) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void qmat(const float *q, float r[3][3]) {   // rotation matrix of q (x y z w)
    float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0][0] = 1 - 2 * (y * y + z * z), r[0][1] = 2 * (x * y - z * w), r[0][2] = 2 * (x * z + y * w);
    r[1][0] = 2 * (x * y + z * w), r[1][1] = 1 - 2 * (x * x + z * z), r[1][2] = 2 * (y * z - x * w);
    r[2][0] = 2 * (x * z - y * w), r[2][1] = 2 * (y * z + x * w), r[2][2] = 1 - 2 * (x * x + y * y);
}
static void tonow(double *t) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); *t = ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }

// LARECOMP_SSHD_XR_WARP_DUMP=<dir>: every 200th display frame both warped eye images as <dir>/warp_<n>_e<eye>.bmp (a test without a camera: with the head still the warp's output
// has to equal the plain eye image; with LARECOMP_SSHD_XR_FAKEHEAD=yaw-sweep it has to stay put while the game's own image sweeps).
static void dump_bmp(const char *dir, uint64_t n, int e, const uint8_t *rgba, uint32_t w, uint32_t h) {
    char path[512];
    snprintf(path, sizeof path, "%s/warp_%llu_e%d.bmp", dir, (unsigned long long)n, e);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t row = (w * 3 + 3) & ~3u, sz = 54 + row * h;
    uint8_t hd[54] = {'B', 'M'};
    memcpy(hd + 2, &sz, 4);
    uint32_t off = 54, bi = 40, pl = 1, bpp = 24;
    memcpy(hd + 10, &off, 4), memcpy(hd + 14, &bi, 4), memcpy(hd + 18, &w, 4), memcpy(hd + 22, &h, 4);
    memcpy(hd + 26, &pl, 2), memcpy(hd + 28, &bpp, 2);
    fwrite(hd, 1, 54, f);
    uint8_t *line = calloc(1, row);
    for (int y = (int)h - 1; y >= 0; y--) {
        for (uint32_t x = 0; x < w; x++) { const uint8_t *p = rgba + ((size_t)y * w + x) * 4; line[x * 3] = p[2], line[x * 3 + 1] = p[1], line[x * 3 + 2] = p[0]; }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    chmod(path, 0666);
    LOG("[xrwarp] wrote %s\n", path);
}

// Draw both eyes from the newest committed set as seen from the current eyes (cur[e]: pose in LOCAL, fov tangents l r u d positive), copy them into the two swapchain
// images (UNORM -> the sRGB twins, as the game's own copy) and wait for the GPU. False: nothing to show yet (the caller keeps the plain eye layer).
bool xrwarp_frame(const XrEyeMeta cur[2], const XrCopyTarget tgt[2]) {
    int li = atomic_load(&W.latest);
    if (!W.ok || li < 0) return false;
    double t0, t1;
    tonow(&t0);
    WSet *S = &W.set[li];
    static const char *ddir = (const char *)1;
    if (ddir == (const char *)1) ddir = getenv("LARECOMP_SSHD_XR_WARP_DUMP");
    W.dump_now = 0;
    static long every = -1, dmax = 0, dn = 0;
    if (every < 0) { const char *q = getenv("LARECOMP_SSHD_XR_WARP_DUMP_EVERY"), *m = getenv("LARECOMP_SSHD_XR_WARP_DUMP_MAX"); every = q && atol(q) > 0 ? atol(q) : 200; dmax = m ? atol(m) : 1000000; }
    if (ddir && (++W.dframe % every) == 0 && dn < dmax) {
        dn++;
        if (!W.dumpb) {
            VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)W.cw * W.ch * 8, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
            VmaAllocationInfo inf;
            if (vmaCreateBuffer(g_vk.vma, &bci, &aci, &W.dumpb, &W.dumpm, &inf) == VK_SUCCESS) W.dumpp = inf.pMappedData;
        }
        W.dump_now = W.dumpp != NULL;
    }
    VkCommandBuffer cb = W.cb;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdResetQueryPool(cb, W.qp, 0, 2);
    barrier_all(cb);   // the game's copies (earlier submissions) before the reads here
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, W.qp, 0);
    for (int e = 0; e < 2; e++) {
        const XrEyeMeta *r = &S->meta[e], *c = &cur[e];
        float Rr[3][3], Rc[3][3];
        qmat(r->pose.q, Rr), qmat(c->pose.q, Rc);
        float M[3][3], t[3], d[3] = {r->pose.p[0] - c->pose.p[0], r->pose.p[1] - c->pose.p[1], r->pose.p[2] - c->pose.p[2]};
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) { M[i][j] = 0; for (int k = 0; k < 3; k++) M[i][j] += Rc[k][i] * Rr[k][j]; }   // Rc^T * Rr
            t[i] = Rc[0][i] * d[0] + Rc[1][i] * d[1] + Rc[2][i] * d[2];                                                // Rc^T * (p_r - p_c)
        }
        float pc[24] = {M[0][0], M[0][1], M[0][2], t[0], M[1][0], M[1][1], M[1][2], t[1], M[2][0], M[2][1], M[2][2], t[2],
                        r->fov[0], r->fov[1], r->fov[2], r->fov[3], c->fov[0], c->fov[1], c->fov[2], c->fov[3], (float)GRID, 0, 0, 0};
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = W.outv[e], .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 1}}}};
        VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = W.zv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue = {.depthStencil = {1.0f, 0}}};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W.cw, W.ch}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da};
        vkCmdBeginRendering(cb, &ri);
        VkViewport vp = {0, 0, (float)W.cw, (float)W.ch, 0, 1};
        VkRect2D sc = {{0, 0}, {W.cw, W.ch}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, W.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, W.pl, 0, 1, &S->ds[e], 0, NULL);
        vkCmdPushConstants(cb, W.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 96, pc);
        vkCmdDraw(cb, GRID * GRID * 6, 1, 0, 0);
        vkCmdEndRendering(cb);
        barrier_all(cb);
        if (W.dump_now) {
            VkBufferImageCopy bc = {.bufferOffset = (VkDeviceSize)e * W.cw * W.ch * 4, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W.cw, W.ch, 1}};
            static int srcm = -1;
            if (srcm < 0) { const char *q = getenv("LARECOMP_SSHD_XR_WARP_SRC"); srcm = q && atoi(q); }
            vkCmdCopyImageToBuffer(cb, srcm ? S->col[e] : W.out[e], VK_IMAGE_LAYOUT_GENERAL, W.dumpb, 1, &bc);   // (LARECOMP_SSHD_XR_WARP_SRC=1: the captured plain eye image instead: a picture of what the game drew)
        }
        // the finished image into the swapchain image (UNDEFINED -> TRANSFER_DST -> COLOR_ATTACHMENT_OPTIMAL, what the compositor expects)
        VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = tgt[e].image,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
        vkCmdPipelineBarrier2(cb, &di);
        VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {tgt[e].w < W.cw ? tgt[e].w : W.cw, tgt[e].h < W.ch ? tgt[e].h : W.ch, 1}};
        vkCmdCopyImage(cb, W.out[e], VK_IMAGE_LAYOUT_GENERAL, tgt[e].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier2(cb, &di);
    }
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, W.qp, 1);
    vkEndCommandBuffer(cb);
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi};
    vkResetFences(g_vk.dev, 1, &W.fence);
    if (vkQueueSubmit2(g_vk.queue, 1, &si, W.fence) != VK_SUCCESS) return false;   // (volk's pointer: wrapped by xr_hook_queue_submit with the queue lock)
    if (vkWaitForFences(g_vk.dev, 1, &W.fence, VK_TRUE, 50ull * 1000 * 1000) != VK_SUCCESS) { W.nlate++; return false; }
    uint64_t ts[2];
    if (vkGetQueryPoolResults(g_vk.dev, W.qp, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        W.acc_gpu += (double)(ts[1] - ts[0]) * (double)g_vk.props.limits.timestampPeriod / 1e6;
    if (W.dump_now) for (int e = 0; e < 2; e++) dump_bmp(ddir, W.dframe, e, (const uint8_t *)W.dumpp + (size_t)e * W.cw * W.ch * 4, W.cw, W.ch);
    tonow(&t1);
    W.acc_cpu += t1 - t0;
    if (++W.nfr == 144) {
        LOG("[xrwarp] %u display frames: gpu %.2f ms, cpu (record + submit + wait) %.2f ms per frame, %u fence timeouts\n", W.nfr, W.acc_gpu / W.nfr, W.acc_cpu / W.nfr, W.nlate);
        W.nfr = 0, W.acc_gpu = W.acc_cpu = 0;
    }
    return true;
}
#else
// (no OpenXR in this build)
#endif
