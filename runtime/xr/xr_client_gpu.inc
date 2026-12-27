// sshd-quest: the GPU SINK of the stream client (included by xr_client.c after video_free). Ported from the sister Breath of the Wild project's runtime/xr/xr_client.c (video_create_cpu(..., gpu = true),
// on_buffer, copy_planes, find_mem3, upload_latest, gpu_setup / gpu_free / gpu_copy / gpu_draw, and the depth-mesh warp warp_* of the same file; App SpaceWarp (sw_*), the CPU
// colour-conversion sink and the jitter / registration measures are NOT ported).
//
// The decoder gives buffers (no Surface); the two NV12 planes are copied (on the decoder's thread) into one of two host-visible staging buffers; the frame thread copies the newest one into two
// textures (R8 Y, R8G8 UV) and a shader converts them into OUR OWN OpenXR Vulkan swapchain image (RGBA8 sRGB, both eyes side by side), so every layer carries exactly the pose its
// pixels were drawn for. With a depth strip under the colour (STREAM_VF_DEPTH) the picture is drawn as a depth mesh from the head's CURRENT pose on every display frame (warp_*).
// Threads: on_buffer = the decoder's callback thread; everything else = the frame thread (xr.c's frame thread; the XR and Vulkan calls belong to it).
// Locks: xr_queue_lock() around every vkQueueSubmit / vkQueueWaitIdle (the runtime uses the session's queue inside its own calls); C.mu for the picture history;
// C.dec_mu for the decoder pointer / size swap (taken in video_create_gpu only); the two staging buffers are handed over by the atomic vbusy / vready.
static uint32_t find_mem3(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(C.pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
// the two planes as the GPU sink wants them: Y (w x h) then interleaved UV (w x h/2), tightly packed
static bool copy_planes(const uint8_t *src, size_t size, int w, int h, int stride, int slice, int cf, uint8_t *dst) {
    size_t ysz = (size_t)stride * (size_t)slice;
    for (int j = 0; j < h; j++) memcpy(dst + (size_t)j * (size_t)w, src + (size_t)j * (size_t)stride, (size_t)w);
    uint8_t *uvd = dst + (size_t)w * (size_t)h;
    if (cf == 21 && size >= ysz + (size_t)stride * (size_t)(h / 2 - 1) + (size_t)w) {
        for (int j = 0; j < h / 2; j++) memcpy(uvd + (size_t)j * (size_t)w, src + ysz + (size_t)j * (size_t)stride, (size_t)w);
        return true;
    }
    if (cf == 19 && size >= ysz + 2 * (size_t)(stride / 2) * (size_t)(slice / 2) - (size_t)(stride / 2 - w / 2)) {
        const uint8_t *pu = src + ysz, *pv = pu + (size_t)(stride / 2) * (size_t)(slice / 2);
        for (int j = 0; j < h / 2; j++) {
            const uint8_t *u = pu + (size_t)j * (size_t)(stride / 2), *v = pv + (size_t)j * (size_t)(stride / 2);
            uint8_t *o = uvd + (size_t)j * (size_t)w;
            for (int i = 0; i < w / 2; i++) o[2 * i] = u[i], o[2 * i + 1] = v[i];
        }
        return true;
    }
    return false;
}
static void on_buffer(void *ctx, uint32_t id, const uint8_t *d, size_t n, int w, int h, int stride, int slice, int cf, uint64_t queued_ns) {   // (the decoder's thread)
    (void)ctx;
    static int first;
    uint64_t t0 = mono_ns();
    if (first < 3) { first++; clog("decoded buffer: %dx%d, stride %d, slice %d, color-format %d, %zu bytes (swapchain %dx%d)", w, h, stride, slice, cf, n, C.sc_w, C.sc_h); }
    if (queued_ns && dns(t0, queued_ns) > 90000000ull) { C.cpu_dropped++; return; }   // (behind: the newest matters)
    if (w == C.sc_w && h > C.sc_h && h - C.sc_h < 64) h = C.sc_h;   // (a decoder that reports the padded height: the picture is the top rows; the planes are read by stride / slice)
    if (w != C.sc_w || h != C.sc_h) { static int bad; if (bad++ < 3) clog("decoded size %dx%d is not the swapchain's %dx%d", w, h, C.sc_w, C.sc_h); return; }
    int b = -1;
    int cur = atomic_load(&C.vready) - 1;
    for (int i = 0; i < 2; i++) if (i != cur && atomic_load(&C.vbusy[i]) == 0) { b = i; break; }
    if (b < 0) { C.cpu_dropped++; return; }
    atomic_store(&C.vbusy[b], 1);
    if (!C.vmap[b] || !copy_planes(d, n, w, h, stride, slice, cf, C.vmap[b])) {
        static int bad2;
        if (bad2++ < 3) clog("decoder output color-format %d is not handled (NV12 and I420 are) or the staging buffer is gone", cf);
        atomic_store(&C.vbusy[b], 0);
        return;
    }
    pthread_mutex_lock(&C.mu);
    MetaRec *r = &C.meta[id % NMETA];
    bool have = r->id == id;
    if (have) C.vmeta[b] = r->m;
    C.cvt_ms_sum += (double)dns(mono_ns(), t0) / 1e6, C.cvt_n++;
    if (queued_ns) {
        C.decode_us = (uint32_t)(dns(t0, queued_ns) / 1000), C.decode_ms_sum += (double)dns(t0, queued_ns) / 1e6, C.decode_n++;
        C.vdec_ms[b] = (float)((double)dns(t0, queued_ns) / 1e6);
    } else C.vdec_ms[b] = 0;
    pthread_mutex_unlock(&C.mu);
    if (!have) { atomic_store(&C.vbusy[b], 0); return; }
    C.vid[b] = id;
    atomic_store(&C.vbusy[b], 2);   // converted: waits for the frame thread
    // (a copied picture the frame thread never took is replaced by this one: its buffer must come back (seen: after the first such case one of the two buffers stayed "waiting"
    // for good and every frame that arrived before the previous upload was dropped))
    int old = atomic_exchange(&C.vready, b + 1);
    if (old && old - 1 != b) atomic_store(&C.vbusy[old - 1], 0), C.replaced++;   // (a decoded picture replaced before it was shown)
}

static void gpu_copy(VkCommandBuffer cb, int b);
static void gpu_draw(VkCommandBuffer cb, uint32_t idx);
static bool warp_pick(int b);                    // a new picture is in staging buffer b: does it get the depth mesh? (sets the warp's state)
static bool warp_live(void);                     // the last picture is drawn as a mesh: it is redrawn every display frame
static void warp_record(VkCommandBuffer cb, uint32_t idx, bool copied);
static void warp_done(void);                     // after the submit's fence: the gpu time
// (the frame thread) upload the newest converted picture into the swapchain image and record it as shown. With the depth warp the picture only goes to the textures, and
// the mesh is drawn from the head's CURRENT pose into the swapchain image on every display frame, with a new picture or without one.
static void upload_latest(void) {
    if (!C.gpu_ready || !C.sc) return;
    int v = atomic_exchange(&C.vready, 0);
    if (!v && !warp_live()) return;
    int b = v - 1;
    bool wp = v ? warp_pick(b) : true;
    uint64_t t0 = mono_ns();
    uint32_t idx = 0;
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    wi.timeout = 50 * 1000 * 1000;
    WHERE("upload: xrAcquireSwapchainImage");
    if (!xok(xrAcquireSwapchainImage(C.sc, NULL, &idx), "xrAcquireSwapchainImage(video)")) { if (b >= 0) atomic_store(&C.vbusy[b], 0); return; }
    WHERE("upload: xrWaitSwapchainImage");
    if (idx >= C.vn || xrWaitSwapchainImage(C.sc, &wi) != XR_SUCCESS) { xrReleaseSwapchainImage(C.sc, &ri); if (b >= 0) atomic_store(&C.vbusy[b], 0); return; }
    WHERE("upload: record commands");
    VkCommandBuffer cb = C.vcb;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    if (v) gpu_copy(cb, b);
    if (wp) warp_record(cb, idx, v != 0); else gpu_draw(cb, idx);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    WHERE("upload: queue lock");
    xr_queue_lock();
    WHERE("upload: vkQueueSubmit");
    VkResult sr = vkQueueSubmit(C.queue, 1, &si, C.vfence);
    xr_queue_unlock();
    WHERE("upload: vkWaitForFences");
    if (sr == VK_SUCCESS) { vkWaitForFences(C.dev, 1, &C.vfence, VK_TRUE, 200000000ull); vkResetFences(C.dev, 1, &C.vfence); }
    WHERE("upload: xrReleaseSwapchainImage");
    xrReleaseSwapchainImage(C.sc, &ri);
    if (sr != VK_SUCCESS) { static int bad; if (bad++ < 5) clog("upload: vkQueueSubmit failed (%d)", (int)sr); if (b >= 0) atomic_store(&C.vbusy[b], 0); return; }
    if (wp) warp_done();
    if (!v) return;   // (a redraw of the mesh for the new head pose: nothing new was shown)
    uint64_t t1 = mono_ns();
    WHERE("upload: C.mu");
    pthread_mutex_lock(&C.mu);
    Shown s = {C.vid[b], C.vmeta[b], t1};   // (the time the picture's pixels were put into the swapchain image: the layer shows them from the next layer on, no latch guess)
    C.hist[C.nhist++ % NHIST] = s;
    C.last_shown_ns = t1, C.last_shown_id = C.vid[b];
    if (s.m.pose_ts_ns) C.pose_age_sum += (double)dns(t1, s.m.pose_ts_ns) / 1e6, C.pose_age_n++;
    if (C.age_ms && C.nstat < STAT_MAX && s.m.pose_ts_ns) C.age_ms[C.nstat] = (float)((double)dns(t1, s.m.pose_ts_ns) / 1e6), C.dec_ms[C.nstat] = C.vdec_ms[b], C.nstat++;
    if (!C.first_shown_ns) C.first_shown_ns = t1, C.stat_t0_ns = t1;
    C.up_ms_sum += (double)dns(t1, t0) / 1e6, C.up_n++;
    C.shown_frames++;
    pthread_mutex_unlock(&C.mu);
    atomic_store(&C.vbusy[b], 0);
}
// ================================================================== the GPU sink: the two NV12 planes go to two small textures, one full-screen triangle converts into the swapchain image
// (BT.709 limited range YUV -> gamma RGB -> LINEAR, because the swapchain is RGBA8 sRGB: its attachment encodes on write, so the bytes stored equal the gamma-encoded values the cpu
// sink wrote raw: no double gamma, the same picture). Shaders: runtime/xr/yuv.vert.glsl / yuv.frag.glsl, precompiled into xr_client_yuv.inc.
#include "xr_client_yuv.inc"
static struct {
    bool ok;
    VkImage img[2];
    VkDeviceMemory mem[2];
    VkImageView view[2];
    VkSampler samp;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkDescriptorSet dset;
    VkPipelineLayout pl;
    VkRenderPass rp;
    VkPipeline pipe;
    VkFramebuffer fb[8];
    VkImageView swv[8];
    uint32_t nfb;
} G;

static void warp_setup(int w, int h, uint32_t n);
static void warp_free(void);
static void gpu_free(void) {
    if (!C.dev) return;
    warp_free();
    for (uint32_t i = 0; i < 8; i++) {   // (up to 8: a failed setup may have made a view without its framebuffer)
        if (G.fb[i]) vkDestroyFramebuffer(C.dev, G.fb[i], NULL);
        if (G.swv[i]) vkDestroyImageView(C.dev, G.swv[i], NULL);
    }
    for (int i = 0; i < 2; i++) {
        if (G.view[i]) vkDestroyImageView(C.dev, G.view[i], NULL);
        if (G.img[i]) vkDestroyImage(C.dev, G.img[i], NULL);
        if (G.mem[i]) vkFreeMemory(C.dev, G.mem[i], NULL);
    }
    if (G.pipe) vkDestroyPipeline(C.dev, G.pipe, NULL);
    if (G.rp) vkDestroyRenderPass(C.dev, G.rp, NULL);
    if (G.pl) vkDestroyPipelineLayout(C.dev, G.pl, NULL);
    if (G.dpool) vkDestroyDescriptorPool(C.dev, G.dpool, NULL);
    if (G.dsl) vkDestroyDescriptorSetLayout(C.dev, G.dsl, NULL);
    if (G.samp) vkDestroySampler(C.dev, G.samp, NULL);
    memset(&G, 0, sizeof G);
}

// textures for a w x h picture, the render pass, the pipeline, one framebuffer per swapchain image. The swapchain's images are C.vimg[0..n).
static bool gpu_setup(int w, int h, uint32_t n) {
    gpu_free();
    const VkFormat tf[2] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM};
    const uint32_t tw[2] = {(uint32_t)w, (uint32_t)w / 2}, th[2] = {(uint32_t)h, (uint32_t)h / 2};
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = tf[i], .extent = {tw[i], th[i], 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkMemoryRequirements mr;
        if (vkCreateImage(C.dev, &ci, NULL, &G.img[i]) != VK_SUCCESS) goto fail;
        vkGetImageMemoryRequirements(C.dev, G.img[i], &mr);
        uint32_t mt = find_mem3(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = find_mem3(mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
        if (mt == UINT32_MAX || vkAllocateMemory(C.dev, &ma, NULL, &G.mem[i]) != VK_SUCCESS || vkBindImageMemory(C.dev, G.img[i], G.mem[i], 0) != VK_SUCCESS) goto fail;
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = G.img[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = tf[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(C.dev, &vi, NULL, &G.view[i]) != VK_SUCCESS) goto fail;
    }
    VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                               .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .maxLod = 0.25f};
    if (vkCreateSampler(C.dev, &sci, NULL, &G.samp) != VK_SUCCESS) goto fail;
    VkDescriptorSetLayoutBinding lb[2];
    for (int i = 0; i < 2; i++) lb[i] = (VkDescriptorSetLayoutBinding){.binding = (uint32_t)i, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | (i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : 0)};   // (the Y plane is also read by the warp's vertex shader: the depth strip)
    VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = lb};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
    if (vkCreateDescriptorSetLayout(C.dev, &dli, NULL, &G.dsl) != VK_SUCCESS || vkCreateDescriptorPool(C.dev, &dpi, NULL, &G.dpool) != VK_SUCCESS) goto fail;
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = G.dpool, .descriptorSetCount = 1, .pSetLayouts = &G.dsl};
    if (vkAllocateDescriptorSets(C.dev, &dai, &G.dset) != VK_SUCCESS) goto fail;
    VkDescriptorImageInfo di[2];
    VkWriteDescriptorSet wr[2];
    for (int i = 0; i < 2; i++) {
        di[i] = (VkDescriptorImageInfo){G.samp, G.view[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = G.dset, .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &di[i]};
    }
    vkUpdateDescriptorSets(C.dev, 2, wr, 0, NULL);
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &G.dsl};
    if (vkCreatePipelineLayout(C.dev, &pli, NULL, &G.pl) != VK_SUCCESS) goto fail;
    VkAttachmentDescription at = {.format = VK_FORMAT_R8G8B8A8_SRGB, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                  .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                  .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ar};
    VkSubpassDependency dep[2] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0}};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &at, .subpassCount = 1, .pSubpasses = &sp, .dependencyCount = 2, .pDependencies = dep};
    if (vkCreateRenderPass(C.dev, &rpi, NULL, &G.rp) != VK_SUCCESS) goto fail;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smv = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof yuv_vert_spv, .pCode = yuv_vert_spv};
    VkShaderModuleCreateInfo smf = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof yuv_frag_spv, .pCode = yuv_frag_spv};
    if (vkCreateShaderModule(C.dev, &smv, NULL, &vs) != VK_SUCCESS || vkCreateShaderModule(C.dev, &smf, NULL, &fs) != VK_SUCCESS) goto fail;
    VkPipelineShaderStageCreateInfo st[2] = {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
                                             {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {(uint32_t)w, (uint32_t)h}};
    VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vin, .pInputAssemblyState = &ia,
                                       .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = G.pl, .renderPass = G.rp, .subpass = 0};
    VkResult pr = vkCreateGraphicsPipelines(C.dev, VK_NULL_HANDLE, 1, &gp, NULL, &G.pipe);
    vkDestroyShaderModule(C.dev, vs, NULL), vkDestroyShaderModule(C.dev, fs, NULL);
    if (pr != VK_SUCCESS) { clog("gpu sink: pipeline creation failed (%d)", (int)pr); goto fail; }
    for (uint32_t i = 0; i < n && i < 8; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = C.vimg[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_SRGB,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = G.rp, .attachmentCount = 1, .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1};
        if (vkCreateImageView(C.dev, &vi, NULL, &G.swv[i]) != VK_SUCCESS) goto fail;
        fi.pAttachments = &G.swv[i];
        if (vkCreateFramebuffer(C.dev, &fi, NULL, &G.fb[i]) != VK_SUCCESS) goto fail;
        G.nfb = i + 1;
    }
    G.ok = true;
    warp_setup(w, h, n);
    clog("sink: gpu: textures R8 %dx%d + R8G8 %dx%d, a render pass and a full-screen triangle into %u swapchain images (BT.709 limited -> gamma RGB -> linear for the sRGB attachment)", w, h, w / 2, h / 2, n);
    return true;
fail:
    clog("gpu sink: Vulkan setup failed");
    gpu_free();
    return false;
}

// (the frame thread) the staging buffer b (Y then UV, tightly packed) into the textures, then the triangle into swapchain image idx. The command buffer is recorded here.
static void gpu_copy(VkCommandBuffer cb, int b) {   // the staging buffer into the two textures
    VkImageMemoryBarrier bar[2];
    for (int i = 0; i < 2; i++)
        bar[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_READ_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = G.img[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, bar);
    VkBufferImageCopy cp[2] = {
        {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {(uint32_t)C.sc_w, (uint32_t)C.sc_h, 1}},
        {.bufferOffset = (VkDeviceSize)C.sc_w * (VkDeviceSize)C.sc_h, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {(uint32_t)C.sc_w / 2, (uint32_t)C.sc_h / 2, 1}}};
    vkCmdCopyBufferToImage(cb, C.vbuf[b], G.img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp[0]);
    vkCmdCopyBufferToImage(cb, C.vbuf[b], G.img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp[1]);
    for (int i = 0; i < 2; i++) {
        bar[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, bar[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bar[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, bar[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, bar);
}
static void gpu_draw(VkCommandBuffer cb, uint32_t idx) {   // the flat conversion: one triangle into swapchain image idx
    VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = G.rp, .framebuffer = G.fb[idx], .renderArea = {{0, 0}, {(uint32_t)C.sc_w, (uint32_t)C.sc_h}}};
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, G.pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, G.pl, 0, 1, &G.dset, 0, NULL);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
}
// ================================================================== the depth warp (the headset side of "depth reprojection")
// A picture with a depth strip (STREAM_VF_DEPTH) is not shown flat. Its textures stay on the GPU and on EVERY display frame an N x N mesh per eye (N = 256 by default) is drawn into the swapchain image
// from the head's CURRENT pose (xrLocateViews for this frame's display time): each vertex takes the strip's depth, unprojects with the pose and fov the picture was RENDERED with,
// and projects with the current view; the layer carries the current pose, so the compositor only corrects the last few milliseconds. Cells whose corner depths differ by more than
// a ratio (1.3) are dropped; the backdrop pass (the far side of each neighbourhood, depth-tested after the mesh) fills those holes. No depth strip: today's flat path, unchanged.
// Switches (env only): LARECOMP_SSHD_STREAM_WARP=0|1 (default on when depth arrives); LARECOMP_SSHD_STREAM_WARP_TEST=1|2 draws any picture as a mesh with a synthetic depth
// (1: 2 m everywhere, 2: a gradient 1..7 m left to right); _WARP_RATIO (1.3); _WARP_GRID (256); LARECOMP_SSHD_STREAM_DEPTH_FULL=1 if the strip's luma were full range (default: limited, like the colour).
#include "xr_client_warp.inc"
#define WN (W.gn)   // the mesh's cells per eye side (LARECOMP_STREAM_WARP_GRID / ini stream_warp_grid, default 256, at most the strip's own resolution): set per picture in warp_pick
#define WARP_GRID_DEFAULT 128   // (the sister project: 256 at 72-90 Hz; on a Quest 3 at 120 Hz the 256 mesh cost 4.7-6 ms a draw against an 8.3 ms frame: 128 costs 1.5 ms, measured)
#define WARP_GRID_MAX 1024
typedef struct { float q[4], t[4], rf[4], cf[4], crect[4], drect[4], ex[4], ex2[4]; } WarpPC;
typedef struct { float p[3], q[4], fov[4]; } WarpView;   // fov: left right up down (radians)
static struct { int on, test, grid; float ratio; bool full, init; } WC;
static struct {
    bool ok, ts;
    int gn;   // (WN) cells per eye side now
    VkPipelineLayout pl;
    VkRenderPass rp;
    VkPipeline pipe;
    VkImage dimg;
    VkDeviceMemory dmem;
    VkImageView dview;
    VkFramebuffer fb[8];
    uint32_t nfb;
    VkQueryPool qp;
    double tsp;
    uint64_t tmask;
    bool active, pv_ok;
    StreamVideoMeta m;
    uint32_t id, tris;
    int mode;
    WarpView pv[2], pvn[2];   // the views of the last drawn frame (the layer's), and of the one being recorded
    int ew, eh;
    double ms_sum;
    uint64_t n;
    bool logged_off;
    float rpp[2][3], rq[2][4];   // the picture's render eyes (position, orientation): the ghost measure's "warp distance"
    // set 1 of the pipeline layout: the per-eye uniforms the shared warp.vert reads in its motion-vector branch (App SpaceWarp, not ported: the buffer stays zero and the branch is never taken)
    VkDescriptorSetLayout dsl1;
    VkDescriptorPool dpool1;
    VkDescriptorSet dset1;
    VkBuffer ubuf;
    VkDeviceMemory umem;
    uint8_t *umap;
} W;
typedef struct { float qp[4], tp[4], mrect[4], mx[4], ms[4]; } WarpUB;
static void warp_cfg(void) {
    if (WC.init) return;
    WC.init = true;
    const char *e = getenv("LARECOMP_SSHD_STREAM_WARP");
    WC.on = e && *e ? atoi(e) != 0 : true;
    e = getenv("LARECOMP_SSHD_STREAM_WARP_TEST");
    WC.test = e && *e ? atoi(e) : 0;
    e = getenv("LARECOMP_SSHD_STREAM_WARP_RATIO");
    WC.ratio = e && atof(e) > 1.0 ? (float)atof(e) : 1.3f;
    e = getenv("LARECOMP_SSHD_STREAM_DEPTH_FULL");
    WC.full = e && atoi(e) != 0;
    e = getenv("LARECOMP_SSHD_STREAM_WARP_GRID");
    WC.grid = e && *e ? atoi(e) : 0;
    if (WC.grid <= 0) WC.grid = WARP_GRID_DEFAULT;
    if (WC.grid < 8) WC.grid = 8;
    if (WC.grid > WARP_GRID_MAX) WC.grid = WARP_GRID_MAX;
    clog("warp: %s (LARECOMP_SSHD_STREAM_WARP), test depth %d (_WARP_TEST), discontinuity ratio %.2f (_WARP_RATIO), grid %d (_WARP_GRID), depth luma %s range (_DEPTH_FULL)", WC.on ? "on when the stream carries depth" : "off", WC.test, (double)WC.ratio, WC.grid, WC.full ? "full" : "limited");
}
static void warp_free(void) {
    if (!C.dev) return;
    for (uint32_t i = 0; i < 8; i++) if (W.fb[i]) vkDestroyFramebuffer(C.dev, W.fb[i], NULL);
    if (W.umap) vkUnmapMemory(C.dev, W.umem);
    if (W.ubuf) vkDestroyBuffer(C.dev, W.ubuf, NULL);
    if (W.umem) vkFreeMemory(C.dev, W.umem, NULL);
    if (W.dpool1) vkDestroyDescriptorPool(C.dev, W.dpool1, NULL);
    if (W.dsl1) vkDestroyDescriptorSetLayout(C.dev, W.dsl1, NULL);
    if (W.qp) vkDestroyQueryPool(C.dev, W.qp, NULL);
    if (W.pipe) vkDestroyPipeline(C.dev, W.pipe, NULL);
    if (W.rp) vkDestroyRenderPass(C.dev, W.rp, NULL);
    if (W.pl) vkDestroyPipelineLayout(C.dev, W.pl, NULL);
    if (W.dview) vkDestroyImageView(C.dev, W.dview, NULL);
    if (W.dimg) vkDestroyImage(C.dev, W.dimg, NULL);
    if (W.dmem) vkFreeMemory(C.dev, W.dmem, NULL);
    memset(&W, 0, sizeof W);
}
static void warp_setup(int w, int h, uint32_t n) {
    warp_cfg();
    if (!WC.on && !WC.test) return;
    memset(&W, 0, sizeof W);
    W.gn = WC.grid;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_D32_SFLOAT, .extent = {(uint32_t)w, (uint32_t)h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkMemoryRequirements mr;
    if (vkCreateImage(C.dev, &ci, NULL, &W.dimg) != VK_SUCCESS) goto fail;
    vkGetImageMemoryRequirements(C.dev, W.dimg, &mr);
    uint32_t mt = find_mem3(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);   // (a tiler never needs the depth in memory)
    if (mt == UINT32_MAX) mt = find_mem3(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
    if (mt == UINT32_MAX || vkAllocateMemory(C.dev, &ma, NULL, &W.dmem) != VK_SUCCESS || vkBindImageMemory(C.dev, W.dimg, W.dmem, 0) != VK_SUCCESS) goto fail;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = W.dimg, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_D32_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(C.dev, &vi, NULL, &W.dview) != VK_SUCCESS) goto fail;
    {   // set 1: the per-eye uniforms of the motion pass (host visible, coherent, written every frame)
        VkDescriptorSetLayoutBinding ub = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT};
        VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &ub};
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
        VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
        if (vkCreateDescriptorSetLayout(C.dev, &dli, NULL, &W.dsl1) != VK_SUCCESS || vkCreateDescriptorPool(C.dev, &dpi, NULL, &W.dpool1) != VK_SUCCESS) goto fail;
        VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = W.dpool1, .descriptorSetCount = 1, .pSetLayouts = &W.dsl1};
        if (vkAllocateDescriptorSets(C.dev, &dai, &W.dset1) != VK_SUCCESS) goto fail;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * sizeof(WarpUB), .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VkMemoryRequirements bmr;
        void *map = NULL;
        if (vkCreateBuffer(C.dev, &bi, NULL, &W.ubuf) != VK_SUCCESS) goto fail;
        vkGetBufferMemoryRequirements(C.dev, W.ubuf, &bmr);
        uint32_t bmt = find_mem3(bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo bma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bmr.size, .memoryTypeIndex = bmt};
        if (bmt == UINT32_MAX || vkAllocateMemory(C.dev, &bma, NULL, &W.umem) != VK_SUCCESS || vkBindBufferMemory(C.dev, W.ubuf, W.umem, 0) != VK_SUCCESS || vkMapMemory(C.dev, W.umem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) goto fail;
        W.umap = (uint8_t *)map;
        memset(W.umap, 0, 2 * sizeof(WarpUB));
        VkDescriptorBufferInfo dbi = {W.ubuf, 0, 2 * sizeof(WarpUB)};
        VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = W.dset1, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &dbi};
        vkUpdateDescriptorSets(C.dev, 1, &wr, 0, NULL);
    }
    VkDescriptorSetLayout sls[2] = {G.dsl, W.dsl1};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(WarpPC)};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sls, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    if (vkCreatePipelineLayout(C.dev, &pli, NULL, &W.pl) != VK_SUCCESS) goto fail;
    VkAttachmentDescription at[2] = {
        {.format = VK_FORMAT_R8G8B8A8_SRGB, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {.format = VK_FORMAT_D32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ar, .pDepthStencilAttachment = &dr};
    VkSubpassDependency dep[2] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
         VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0}};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = at, .subpassCount = 1, .pSubpasses = &sp, .dependencyCount = 2, .pDependencies = dep};
    if (vkCreateRenderPass(C.dev, &rpi, NULL, &W.rp) != VK_SUCCESS) goto fail;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smv = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof warp_vert_spv, .pCode = warp_vert_spv};
    VkShaderModuleCreateInfo smf = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof warp_frag_spv, .pCode = warp_frag_spv};
    if (vkCreateShaderModule(C.dev, &smv, NULL, &vs) != VK_SUCCESS || vkCreateShaderModule(C.dev, &smf, NULL, &fs) != VK_SUCCESS) goto fail;
    VkPipelineShaderStageCreateInfo st[2] = {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
                                             {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dys = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vps,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dys, .layout = W.pl, .renderPass = W.rp, .subpass = 0};
    VkResult pr = vkCreateGraphicsPipelines(C.dev, VK_NULL_HANDLE, 1, &gp, NULL, &W.pipe);
    vkDestroyShaderModule(C.dev, vs, NULL), vkDestroyShaderModule(C.dev, fs, NULL);
    if (pr != VK_SUCCESS) { clog("warp: pipeline creation failed (%d)", (int)pr); goto fail; }
    for (uint32_t i = 0; i < n && i < 8; i++) {
        VkImageView atv[2] = {G.swv[i], W.dview};
        VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = W.rp, .attachmentCount = 2, .pAttachments = atv, .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1};
        if (vkCreateFramebuffer(C.dev, &fi, NULL, &W.fb[i]) != VK_SUCCESS) goto fail;
        W.nfb = i + 1;
    }
    {   // the gpu time of the mesh pass: two timestamps (the queue's period; no stamps, no figure)
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(C.pd, &pp);
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(C.pd, &nq, NULL);
        VkQueueFamilyProperties qp[16];
        if (nq > 16) nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(C.pd, &nq, qp);
        uint32_t bits = C.qfam < nq ? qp[C.qfam].timestampValidBits : 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        if (bits && vkCreateQueryPool(C.dev, &qi, NULL, &W.qp) == VK_SUCCESS) W.ts = true, W.tsp = (double)pp.limits.timestampPeriod, W.tmask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    }
    W.ok = true;
    clog("warp: ready: %dx%d depth attachment (%s), %d x %d mesh per eye, gpu timestamps %s", w, h, mt != UINT32_MAX ? "device local" : "?", WN, WN, W.ts ? "yes" : "no");
    return;
fail:
    clog("warp: Vulkan setup failed: the flat path stays");
    warp_free();
}
// the mesh's own triangle test, on the CPU, for the triangle count (and a sanity check of the strip): the triangles of the 2 x N x N cells whose three corners are within the ratio (as warp.vert.glsl)
static uint32_t warp_count_tris(const uint8_t *y, int w, const StreamVideoMeta *m) {
    uint32_t kept = 0;
    static float z[2][WARP_GRID_MAX + 1];
    for (int eye = 0; eye < 2; eye++) {
        int x0 = eye * m->depth_w, y0 = m->height, dw = m->depth_w, dh = m->depth_h;
        for (int gy = 0; gy <= WN; gy++) {
            float *zr = z[gy & 1];
            int ty = y0 + (gy * (dh - 1) + WN / 2) / WN;
            for (int gx = 0; gx <= WN; gx++) {
                int tx = x0 + (gx * (dw - 1) + WN / 2) / WN;
                float v = (float)y[(size_t)ty * (size_t)w + (size_t)tx], g = WC.full ? v / 255.0f : fminf(fmaxf((v - 16.0f) / 219.0f, 0.0f), 1.0f);
                zr[gx] = m->near_m / fmaxf(g * g, 1e-4f);
            }
            if (!gy) continue;
            const float *za = z[(gy - 1) & 1], *zb = zr;
            for (int gx = 0; gx < WN; gx++) {
                float a = za[gx], b = za[gx + 1], c = zb[gx], d = zb[gx + 1];   // triangle 0: a b c, triangle 1: b d c
                if (fmaxf(a, fmaxf(b, c)) <= WC.ratio * fminf(a, fminf(b, c))) kept++;
                if (fmaxf(b, fmaxf(d, c)) <= WC.ratio * fminf(b, fminf(d, c))) kept++;
            }
        }
    }
    return kept;
}
static bool warp_live(void) { return W.ok && W.active; }
#include "xr_client_ghost.inc"
static void warp_note(const char *what) {   // one log line per change of the picture class / the warp's state (not one per picture)
    static const char *last;
    if (last != what) last = what, clog("warp: %s", what);
}
static bool warp_pick(int b) {
    warp_cfg();
    const StreamVideoMeta *m = &C.vmeta[b];
    bool dep = m->depth_w && m->near_m > 0.0f;
    int mode = dep ? 0 : WC.test;
    W.active = false;
    if (!W.ok) { warp_note(dep ? "depth picture: warp OFF (the warp's pipeline is not set up)" : "picture without depth: flat conversion"); return false; }
    if (dep ? !WC.on : mode == 0) { warp_note(dep ? "depth picture: warp OFF (LARECOMP_SSHD_STREAM_WARP=0): flat conversion" : "picture without depth: flat conversion"); return false; }
    if (!C.off_ok) { warp_note("warp OFF for now: the eye offsets are not known yet"); return false; }
    { const float *q = m->pose.q; float qn = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]; if (!(qn > 0.9f && qn < 1.1f)) { warp_note("warp OFF for pictures without a valid head pose (flat menus): the head pose now is used by the flat layer"); return false; } }
    if (m->width != C.sc_w || m->width < 64 || (dep && (m->depth_w < 2 || m->depth_h < 2 || m->depth_w * 2 > m->width || m->height + m->depth_h > C.sc_h || m->height > C.sc_h)) || (!dep && m->height > C.sc_h)) {
        if (!W.logged_off) W.logged_off = true, clog("warp: off: the frame geometry does not fit (%dx%d colour, depth %dx%d, decoded %dx%d)", m->width, m->height, m->depth_w, m->depth_h, C.sc_w, C.sc_h);
        warp_note("warp OFF: the picture's geometry does not fit the decoded size");
        return false;
    }
    warp_note(dep ? "depth picture: warp ON (depth mesh from the current head pose every display frame)" : "picture without depth: warp ON with the synthetic test depth (LARECOMP_SSHD_STREAM_WARP_TEST)");
    W.gn = WC.grid;
    if (dep) { int cap = m->depth_w > m->depth_h ? m->depth_w : m->depth_h; if (W.gn > cap) W.gn = cap; }   // (finer than the strip itself adds nothing)
    W.m = *m, W.id = C.vid[b], W.mode = mode, W.ew = m->width / 2, W.eh = m->height;
    W.tris = dep ? warp_count_tris(C.vmap[b], C.sc_w, m) : 2u * 2u * WN * WN;
    if (dep) gh_picture(b, C.vid[b]);   // (the ghost measure: this picture against the previous one)
    W.active = true;
    return true;
}
// (the frame thread, inside the command buffer: textures already hold the picture) the mesh of both eyes from the current views
static void warp_record(VkCommandBuffer cb, uint32_t idx, bool copied) {
    (void)copied;
    const StreamVideoMeta *m = &W.m;
    float hq[4] = {m->pose.q[0], m->pose.q[1], m->pose.q[2], m->pose.q[3]};
    WarpPC pc[2];
    for (int i = 0; i < 2; i++) {
        float r[3], qr[4], pr[3];
        q_rot(hq, C.off_p[i], r);
        q_mul(hq, C.off_q[i], qr);
        pr[0] = m->pose.p[0] + r[0], pr[1] = m->pose.p[1] + r[1], pr[2] = m->pose.p[2] + r[2];
        float rfa[4] = {m->fov[i].left, m->fov[i].right, m->fov[i].up, m->fov[i].down};
        memcpy(W.rpp[i], pr, sizeof pr), memcpy(W.rq[i], qr, sizeof qr);
        WarpView *v = &W.pvn[i];
        if (C.cur_ok) {
            memcpy(v->p, C.cur_p[i], sizeof v->p), memcpy(v->q, C.cur_q[i], sizeof v->q), memcpy(v->fov, C.cur_fov[i], sizeof v->fov);
        } else {
            memcpy(v->p, pr, sizeof v->p), memcpy(v->q, qr, sizeof v->q), memcpy(v->fov, rfa, sizeof v->fov);
        }
        float qc[4], qrel[4], d[3] = {pr[0] - v->p[0], pr[1] - v->p[1], pr[2] - v->p[2]}, tr[3];
        q_conj(v->q, qc);
        q_mul(qc, qr, qrel);
        q_rot(qc, d, tr);
        WarpPC *p = &pc[i];
        memcpy(p->q, qrel, sizeof p->q);
        p->t[0] = tr[0], p->t[1] = tr[1], p->t[2] = tr[2], p->t[3] = WC.ratio;
        p->rf[0] = tanf(rfa[0]), p->rf[1] = tanf(rfa[1]), p->rf[2] = tanf(rfa[2]), p->rf[3] = tanf(rfa[3]);
        p->cf[0] = tanf(v->fov[0]), p->cf[1] = tanf(v->fov[1]), p->cf[2] = tanf(v->fov[2]), p->cf[3] = tanf(v->fov[3]);
        float fw = (float)C.sc_w, fh = (float)C.sc_h;
        p->crect[0] = (float)(i * W.ew) / fw, p->crect[1] = 0, p->crect[2] = (float)W.ew / fw, p->crect[3] = (float)W.eh / fh;
        p->drect[0] = (float)(i * m->depth_w), p->drect[1] = (float)m->height, p->drect[2] = (float)m->depth_w, p->drect[3] = (float)m->depth_h;
        p->ex[0] = (float)W.mode, p->ex[1] = WC.full ? 1.0f : 0.0f, p->ex[2] = m->near_m > 0 ? m->near_m : 0.25f, p->ex[3] = 0;
        p->ex2[0] = 0.5f / fw, p->ex2[1] = 0.5f / fh, p->ex2[2] = 0, p->ex2[3] = (float)WN;
    }
    gh_displayed(W.rpp, W.rq);
    if (W.ts) vkCmdResetQueryPool(cb, W.qp, 0, 2), vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, W.qp, 0);
    VkClearValue cv[2] = {{.color = {{0.0f, 0.0f, 0.0f, 1.0f}}}, {.depthStencil = {1.0f, 0}}};
    VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = W.rp, .framebuffer = W.fb[idx], .renderArea = {{0, 0}, {(uint32_t)C.sc_w, (uint32_t)W.eh}}, .clearValueCount = 2, .pClearValues = cv};
    vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, W.pipe);
    VkDescriptorSet sets[2] = {G.dset, W.dset1};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, W.pl, 0, 2, sets, 0, NULL);
    for (int i = 0; i < 2; i++) {
        VkViewport vp = {(float)(i * W.ew), 0, (float)W.ew, (float)W.eh, 0, 1};
        VkRect2D sc = {{i * W.ew, 0}, {(uint32_t)W.ew, (uint32_t)W.eh}};
        vkCmdSetViewport(cb, 0, 1, &vp), vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdPushConstants(cb, W.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(WarpPC), &pc[i]);
        vkCmdDraw(cb, (uint32_t)(WN * WN * 6), 3, 0, 0);   // instance 0: the near layer, 1: the far layer, 2: the fill (warp.vert.glsl; the cut is per pixel in warp.frag)
    }
    vkCmdEndRenderPass(cb);
    if (W.ts) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, W.qp, 1);
}
static void warp_done(void) {   // (after the submit's fence) the views of the frame just drawn are the layer's
    memcpy(W.pv, W.pvn, sizeof W.pv);
    W.pv_ok = true;
    if (W.ts) {
        uint64_t t[2];
        if (vkGetQueryPoolResults(C.dev, W.qp, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            W.ms_sum += (double)((t[1] - t[0]) & W.tmask) * W.tsp / 1e6, W.n++;
        }
    }
}
// The staging buffers and everything built on them. The GPU is idle here (every upload waits for its fence); the queue is waited for anyway.
static void gpu_buffers_free(void) {
    gpu_free();
    if (!C.dev || (!C.vpool && !C.vbuf[0])) return;
    xr_queue_lock();
    vkQueueWaitIdle(C.queue);
    xr_queue_unlock();
    for (int i = 0; i < 2; i++) {
        if (C.vmap[i]) vkUnmapMemory(C.dev, C.vmem[i]), C.vmap[i] = NULL;
        if (C.vbuf[i]) vkDestroyBuffer(C.dev, C.vbuf[i], NULL), C.vbuf[i] = VK_NULL_HANDLE;
        if (C.vmem[i]) vkFreeMemory(C.dev, C.vmem[i], NULL), C.vmem[i] = VK_NULL_HANDLE;
        atomic_store(&C.vbusy[i], 0);
    }
    atomic_store(&C.vready, 0);
}
// Everything of the gpu sink away (the Surface path takes over): nothing of ours may still look at the swapchain that is destroyed next.
static void gpu_teardown(void) {
    C.gpu_ready = false;
    pthread_mutex_lock(&C.dec_mu);   // (the decoder's callbacks fill the staging buffers: it goes first)
    StreamDecoder *od = C.dec;
    C.dec = NULL;
    pthread_mutex_unlock(&C.dec_mu);
    if (od) sdec_destroy(od);
    gpu_buffers_free();
    C.vn = 0;
}

// The GPU sink for a w x h CODED picture (with a depth strip: the colour rows + the strip's rows): an RGBA8 sRGB Vulkan swapchain of that size, two staging buffers, the decoder with
// buffer output, the conversion pipeline and (with depth) the warp. The old decoder is destroyed FIRST: its callbacks write into the staging buffers that may be re-made here.
static bool video_create_gpu(const XrClientCtx *c, int w, int h) {
    const uint64_t gap_t0 = mono_ns();
    C.session = c->session;
    if (!C.queue) { clog("gpu sink: no Vulkan queue"); return false; }
    uint32_t nf = 0;
    xrEnumerateSwapchainFormats(c->session, 0, &nf, NULL);
    int64_t *fm = calloc(nf ? nf : 1, sizeof *fm), pick = 0;
    if (!fm) return false;
    xrEnumerateSwapchainFormats(c->session, nf, &nf, fm);
    for (uint32_t i = 0; i < nf; i++) if (fm[i] == VK_FORMAT_R8G8B8A8_SRGB) pick = fm[i];
    free(fm);
    if (!pick) { clog("gpu sink: the runtime offers no RGBA8 sRGB swapchain format (%u formats)", nf); return false; }
    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = pick, ci.sampleCount = 1, ci.width = (uint32_t)w, ci.height = (uint32_t)h, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
    Video nv;
    memset(&nv, 0, sizeof nv);
    xr_queue_lock();
    XrResult r = xrCreateSwapchain(c->session, &ci, &nv.sc);
    xr_queue_unlock();
    clog("gpu sink: xrCreateSwapchain %dx%d RGBA8 sRGB (usage COLOR_ATTACHMENT|TRANSFER_DST|SAMPLED): %d", w, h, (int)r);
    if (XR_FAILED(r)) return false;
    XrSwapchainImageVulkan2KHR si[8];
    for (int i = 0; i < 8; i++) si[i] = (XrSwapchainImageVulkan2KHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
    uint32_t n = 0;
    if (!xok(xrEnumerateSwapchainImages(nv.sc, 8, &n, (XrSwapchainImageBaseHeader *)si), "xrEnumerateSwapchainImages(video)") || !n) { video_free(&nv); return false; }
    clog("gpu sink: swapchain %dx%d, %u images", w, h, n);
    // the command pool, buffer and fence (once)
    if (!C.vpool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = C.qfam};
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateCommandPool(C.dev, &pi, NULL, &C.vpool) != VK_SUCCESS) { video_free(&nv); return false; }
        ai.commandPool = C.vpool;
        if (vkAllocateCommandBuffers(C.dev, &ai, &C.vcb) != VK_SUCCESS || vkCreateFence(C.dev, &fi, NULL, &C.vfence) != VK_SUCCESS) { video_free(&nv); return false; }
    }
    C.gpu_ready = false;   // (nothing is uploaded until the end: the old state is being replaced)
    // the old decoder goes first (the rx thread then finds none and asks for a new size; its output callbacks are over when sdec_destroy returns)
    pthread_mutex_lock(&C.dec_mu);
    StreamDecoder *od = C.dec;
    C.dec = NULL;
    bool same = C.sc_w == w && C.sc_h == h && C.vbuf[0];
    pthread_mutex_unlock(&C.dec_mu);
    if (od) sdec_destroy(od);
    if (!same) {
        gpu_buffers_free();
        for (int i = 0; i < 2; i++) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)w * (VkDeviceSize)h * 3 / 2, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
            VkMemoryRequirements mr;
            void *map = NULL;
            bool ok = vkCreateBuffer(C.dev, &bi, NULL, &C.vbuf[i]) == VK_SUCCESS;
            if (ok) {
                vkGetBufferMemoryRequirements(C.dev, C.vbuf[i], &mr);
                uint32_t mt = find_mem3(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
                ok = mt != UINT32_MAX && vkAllocateMemory(C.dev, &ma, NULL, &C.vmem[i]) == VK_SUCCESS && vkBindBufferMemory(C.dev, C.vbuf[i], C.vmem[i], 0) == VK_SUCCESS &&
                     vkMapMemory(C.dev, C.vmem[i], 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS;
            }
            if (!ok) { clog("gpu sink: no host-visible memory for the staging buffers"); gpu_buffers_free(); video_free(&nv); return false; }
            C.vmap[i] = (uint8_t *)map;
        }
    }
    for (int i = 0; i < 2; i++) atomic_store(&C.vbusy[i], 0);   // (a picture of the dead decoder is not shown)
    atomic_store(&C.vready, 0);
    StreamAck ack;
    int fps = compute_client_ack(C.cl, &ack) == 0 && ack.fps ? ack.fps : 60;   // (before dec_mu: the compute client's lock is taken in there)
    char err[128] = "";
    StreamDecoderCfg dc = {.on_output = on_decoded, .on_error = on_decoder_error, .on_buffer = on_buffer};
    nv.dec = sdec_create(&dc, NULL, w, h, fps, err, sizeof err);
    if (!nv.dec) { clog("gpu sink: decoder not made: %s", err); video_free(&nv); return false; }
    nv.w = w, nv.h = h;
    for (uint32_t i = 0; i < n; i++) C.vimg[i] = si[i].image;
    C.vn = n;
    if (!gpu_setup(w, h, n)) { video_free(&nv); C.vn = 0; return false; }   // (the destroyed views / framebuffers were the old swapchain's: it is still alive)
    pthread_mutex_lock(&C.dec_mu);   // the swap: the rx thread feeds nothing up to here, the new decoder from here
    Video old = {C.sc, C.jsurf, C.win, C.dec, C.sc_w, C.sc_h};
    C.sc = nv.sc, C.jsurf = NULL, C.win = NULL, C.dec = nv.dec, C.sc_w = w, C.sc_h = h;
    atomic_store(&C.sink_gpu, true);
    atomic_store(&C.dec_dead, false);
    pthread_mutex_unlock(&C.dec_mu);
    if (old.sc) {
        if (!H.gap_t0) {
            H.gap_t0 = gap_t0;
            pthread_mutex_lock(&C.mu);
            H.last_pic_ns = C.last_shown_ns;
            pthread_mutex_unlock(&C.mu);
        }
        if (hold_wanted() && H.kind) {   // the old swapchain stays, its last layer goes on being submitted (client_frame)
            if (!H.held) {
                hold_drop();
                H.sc = old.sc, H.held = H.kind, old.sc = XR_NULL_HANDLE;
                H.until_ns = mono_ns() + HOLD_MAX_NS;
            }   // (a second change before the first picture: the held one is still the last that was seen; this new-and-empty one just goes)
        }
        H.kind = 0;
    }
    video_free(&old);
    pthread_mutex_lock(&C.mu);
    C.nhist = 0;   // (pictures of the old swapchain are not on the new one)
    pthread_mutex_unlock(&C.mu);
    C.gpu_ready = true;
    clog("sink: gpu (decoder %s to buffers, planes copied, converted by a shader into a %d-image Vulkan swapchain %dx%d, %d fps stream)", sdec_codec_name(C.dec), (int)n, w, h, fps);
    pthread_mutex_lock(&C.rx_mu), stream_rx_resync(C.rx), pthread_mutex_unlock(&C.rx_mu);
    atomic_store(&C.need_key, true);
    return true;
}
