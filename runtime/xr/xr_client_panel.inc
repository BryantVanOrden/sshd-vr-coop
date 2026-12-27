// sshd-quest: the stream client's text panel (included by xr_client.c): what the headset shows when there is no game picture to show, or when the player is asked
// something: connecting, connection lost, "two different saves". A quad layer with our own swapchain; the text is drawn on the CPU with the 5x7 font of the sister
// project (xr_font5x7.h) and copied only when it changes. Threads: panel_set = any thread; panel_layer = the frame thread.
#define PANEL_W 1024
#define PANEL_H 512
#define PANEL_SCALE 5
#define PANEL_COLS (PANEL_W / (6 * PANEL_SCALE) - 1)
#define PANEL_LINES (PANEL_H / (9 * PANEL_SCALE))
static struct {
    pthread_mutex_t mu;
    char text[768], drawn[768];
    XrSwapchain sc;
    VkImage img[8];
    uint32_t n;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    _Atomic bool failed;   // the panel cannot be made or drawn: ui_panel_rule
    bool placed, shown_logged;
    uint32_t upload_fails, recenter;
    uint64_t away_ns;
    uint64_t last_ns;
    XrPosef pose;
    XrCompositionLayerQuad quad;
} P = {.mu = PTHREAD_MUTEX_INITIALIZER};

static void panel_set(const char *text) {   // "" hides it
    pthread_mutex_lock(&P.mu);
    if (strcmp(P.text, text ? text : "")) {
        snprintf(P.text, sizeof P.text, "%s", text ? text : "");
        if (P.text[0]) { char one[768]; snprintf(one, sizeof one, "%s", P.text); for (char *p = one; *p; p++) if (*p == '\n') *p = '/'; clog("panel: %s", one); }
    }
    pthread_mutex_unlock(&P.mu);
}
static bool panel_make(const XrClientCtx *c) {
    int64_t pick = 0;
    uint32_t nf = 0;   // the count first: the Quest 3 offers more formats than a fixed list, and then nothing is listed (no panel, ever: a black view for every question)
    xrEnumerateSwapchainFormats(c->session, 0, &nf, NULL);
    int64_t *fm = calloc(nf ? nf : 1, sizeof *fm);
    if (fm && xrEnumerateSwapchainFormats(c->session, nf, &nf, fm) == XR_SUCCESS)
        for (uint32_t i = 0; i < nf; i++) if (fm[i] == VK_FORMAT_R8G8B8A8_SRGB) pick = fm[i];
    free(fm);
    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = pick, ci.sampleCount = 1, ci.width = PANEL_W, ci.height = PANEL_H, ci.faceCount = 1, ci.arraySize = 1, ci.mipCount = 1;
    xr_queue_lock();
    XrResult r = pick ? xrCreateSwapchain(c->session, &ci, &P.sc) : XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    xr_queue_unlock();
    if (!xok(r, "xrCreateSwapchain(panel)")) return false;
    XrSwapchainImageVulkanKHR im[8];
    for (int i = 0; i < 8; i++) im[i] = (XrSwapchainImageVulkanKHR){XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR};
    if (!xok(xrEnumerateSwapchainImages(P.sc, 8, &P.n, (XrSwapchainImageBaseHeader *)im), "xrEnumerateSwapchainImages(panel)")) return false;
    for (uint32_t i = 0; i < P.n; i++) P.img[i] = im[i].image;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PANEL_W * PANEL_H * 4, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    if (vkCreateBuffer(C.dev, &bi, NULL, &P.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(C.dev, P.buf, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = find_mem3(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    if (vkAllocateMemory(C.dev, &ai, NULL, &P.mem) != VK_SUCCESS || vkBindBufferMemory(C.dev, P.buf, P.mem, 0) != VK_SUCCESS || vkMapMemory(C.dev, P.mem, 0, VK_WHOLE_SIZE, 0, (void **)&P.map) != VK_SUCCESS) return false;
    VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = C.qfam};
    if (vkCreateCommandPool(C.dev, &pc, NULL, &P.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = P.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return vkAllocateCommandBuffers(C.dev, &ca, &P.cb) == VK_SUCCESS && vkCreateFence(C.dev, &fi, NULL, &P.fence) == VK_SUCCESS;
}
static void panel_paint(const char *text) {   // white on a dark card, lines centred
    static char wrapped[1024];
    int lines = ui_wrap(text, PANEL_COLS, wrapped, sizeof wrapped), scale = PANEL_SCALE;
    if (lines > PANEL_LINES) scale = PANEL_SCALE - 1, lines = ui_wrap(text, PANEL_W / (6 * scale) - 1, wrapped, sizeof wrapped);   // (a long one: smaller, never cut)
    text = wrapped;
    uint32_t *px = (uint32_t *)P.map;
    for (int i = 0; i < PANEL_W * PANEL_H; i++) px[i] = 0xF0201410u;   // (bytes R G B A: a dark blue-grey, nearly opaque)
    int lh = 9 * scale, y = (PANEL_H - lines * lh) / 2;
    for (const char *p = text; *p;) {
        const char *e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        int x = (PANEL_W - len * 6 * scale) / 2;
        for (int i = 0; i < len && y >= 0 && y + 7 * scale <= PANEL_H; i++, x += 6 * scale) {
            const uint8_t *g = glyph(p[i]);
            for (int r = 0; r < 7 * scale; r++)
                for (int k = 0; k < 5 * scale; k++)
                    if (g[r / scale] & (16 >> (k / scale))) px[(y + r) * PANEL_W + x + k] = 0xFFFFFFFFu;
        }
        y += lh;
        p = e ? e + 1 : p + strlen(p);
    }
}
static bool panel_upload(const char *text) {
    uint32_t idx = 0;
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    wi.timeout = 100 * 1000 * 1000;
    if (!xok(xrAcquireSwapchainImage(P.sc, NULL, &idx), "xrAcquireSwapchainImage(panel)")) return false;
    if (idx >= P.n || xrWaitSwapchainImage(P.sc, &wi) != XR_SUCCESS) { xrReleaseSwapchainImage(P.sc, &ri); return false; }
    panel_paint(text);
    vkResetCommandBuffer(P.cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(P.cb, &bi);
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                              .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .image = P.img[idx], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(P.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy cp = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {PANEL_W, PANEL_H, 1}};
    vkCmdCopyBufferToImage(P.cb, P.buf, P.img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(P.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    vkEndCommandBuffer(P.cb);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &P.cb};
    xr_queue_lock();
    VkResult sr = vkQueueSubmit(C.queue, 1, &si, P.fence);
    xr_queue_unlock();
    if (sr == VK_SUCCESS) { vkWaitForFences(C.dev, 1, &P.fence, VK_TRUE, 200000000ull); vkResetFences(C.dev, 1, &P.fence); }
    xrReleaseSwapchainImage(P.sc, &ri);
    return sr == VK_SUCCESS;
}
// the panel's layer for this frame: 1 when there is something to show. World-locked 2 m ahead of where the head pointed when it appeared (upright unless they look far up or down).
static uint32_t panel_layer(const XrClientCtx *c, uint64_t now, const XrCompositionLayerBaseHeader **layer) {
    static char text[768];
    pthread_mutex_lock(&P.mu);
    snprintf(text, sizeof text, "%s", P.text);
    pthread_mutex_unlock(&P.mu);
    if (!text[0] || P.failed) return 0;
    if (!P.sc && !panel_make(c)) { P.failed = true; clog("the text panel could not be made"); return 0; }
    if (strcmp(text, P.drawn)) {
        if (!panel_upload(text)) {
            if (++P.upload_fails == 60) P.failed = true, clog("the text panel cannot be drawn");
            return 0;
        }
        P.upload_fails = 0, P.shown_logged = false;
        snprintf(P.drawn, sizeof P.drawn, "%s", text);
    }
    const float held[4] = {P.pose.orientation.x, P.pose.orientation.y, P.pose.orientation.z, P.pose.orientation.w};
    // a world-locked text nobody can see is a black view: placed again when it has been out of view for a second (put early, before the head was known well,
    // or the wearer turned away), after a recenter, and when it would read upside down
    const float at[3] = {P.pose.position.x, P.pose.position.y, P.pose.position.z};
    if (!C.last_head_ok || xr_place_visible(at, C.last_head_q, C.last_head_p)) P.away_ns = 0;
    else if (!P.away_ns) P.away_ns = now;
    if (!P.placed || dns(now, P.last_ns) > 1000000000ull || P.recenter != c->recenter || (P.away_ns && dns(now, P.away_ns) > 1000000000ull) || (C.last_head_ok && xr_place_inverted(held, C.last_head_q))) {
        P.recenter = c->recenter, P.away_ns = 0, P.shown_logged = false;
        P.pose = (XrPosef){.orientation = {0, 0, 0, 1}, .position = {0, 1.4f, -2.0f}};
        if (C.last_head_ok) {
            float q[4], p[3];
            xr_place_screen(C.last_head_q, C.last_head_p, 2.0f, q, p);
            P.pose.orientation = (XrQuaternionf){q[0], q[1], q[2], q[3]};
            P.pose.position = (XrVector3f){p[0], p[1], p[2]};
            P.placed = true;
        }
    }
    P.last_ns = now;
    P.quad = (XrCompositionLayerQuad){XR_TYPE_COMPOSITION_LAYER_QUAD};
    P.quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    P.quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    P.quad.space = c->base;
    P.quad.pose = P.pose;
    level_view(c, &P.quad);
    P.quad.size = (XrExtent2Df){1.6f, 0.8f};
    P.quad.subImage.swapchain = P.sc;
    P.quad.subImage.imageRect = (XrRect2Di){{0, 0}, {PANEL_W, PANEL_H}};
    if (!P.shown_logged) {
        P.shown_logged = true;
        clog("panel layer: drawn and submitted at %.2f %.2f %.2f (%s)", (double)P.pose.position.x, (double)P.pose.position.y, (double)P.pose.position.z, C.last_head_ok ? (xr_place_visible((float[3]){P.pose.position.x, P.pose.position.y, P.pose.position.z}, C.last_head_q, C.last_head_p) ? "in view" : "out of view") : "head not known");
    }
    *layer = (const XrCompositionLayerBaseHeader *)&P.quad;
    return 1;
}
