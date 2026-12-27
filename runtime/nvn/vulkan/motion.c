// sshd-quest temporal foundation: camera motion vectors, sub-pixel jitter, the FSR 3 temporal upscaler and the interpolation input.
// ALL OFF BY DEFAULT: upscaler = fsr3 (ini) / LARECOMP_SSHD_UPSCALER=fsr3, frame_generation = fsr3 / LARECOMP_SSHD_FRAMEGEN=fsr3,
// LARECOMP_SSHD_MV_DEBUG=1 (shows the vectors as colour instead of the picture).
//
// Where it hooks (same point as the visual stack, runtime/nvn/vulkan/vfx.c): exec.c draw_ calls motion_draw() before every draw; the main camera
// is recognised in vertex cbuf 0 (P at +0 floats, reverse infinite Z, near = 1 unit: depth = 1 / view distance; 3x4 view at +16), and the first
// orthographic (HUD) draw after the camera, into a target of the scene's size, is the trigger: scene colour + depth are final, no HUD yet.
// There: (1) a pass turns depth + this and the last frame's camera into motion vectors (current -> previous, pixels, jitter removed) and a
// R32F depth copy, (2) the scene colour is copied (HUD-less colour), (3) the backend (temporal.h) upscales it to the display size.
// The HUD then draws on top of the game image as always; at present (exec.c post_process) a composite pass takes the upscaled picture everywhere
// the HUD / post draws left the pixels unchanged and the ordinary (EASU / RCAS) upscale of the finished image where they did not, so the HUD stays sharp.
// Jitter: the main camera's vertex cbuf 0 projection gets a Halton sub-pixel offset (motion_jitter_cbuf0, called where exec.c patches that
// buffer for xr_eye). Stereo (xr_eye active, vrquality branch): every eye is its own temporal history: alternate-frame eyes (LARECOMP_SSHD_SBS=1) keep
// one state / upscaler context per eye and run once per present for the eye that was drawn; multiview (LARECOMP_SSHD_MV=1) runs both layers of the one
// 2-layer scene image at the trigger. Frame generation stays mono-only.
// Camera motion only: moving objects carry the camera vector (no per-draw previous matrices yet), see sshd/docs/frame-generation.md.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <SDL3/SDL.h>
#include "../../settings.h"
#include "../../xr/xr_eye.h"
#include "vk.h"
#include "../../hle.h"
#include "temporal.h"
#include "dlss.h"

uint64_t renderer_present_count(void);
int vk_stereo_eye(void);
uint32_t nvn_window_origin(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

// ---------------------------------------------------------------------------------------------------------------- settings
static struct {
    int init, up, fg, dbg, log;
    int up_dlss, fg_dlss;      // upscaler = dlss (the temporal upscaler is dlss.c's), frame_generation = dlss (Streamline's swapchain FG)
    const TemporalBackend *be, *fgbe;
    int be_tried, fgbe_tried;
} C;

static void cfg_init(void) {
    if (C.init) return;
    C.init = 1;
    settings_load();
    const char *e = getenv("LARECOMP_SSHD_UPSCALER");
    int up = e && *e ? (!strcmp(e, "fsr3") ? UPSCALE_FSR3 : !strcmp(e, "dlss") ? UPSCALE_DLSS : -1) : g_settings.upscaler;
    C.up_dlss = up == UPSCALE_DLSS && dlss_wanted_sr();
    C.up = up == UPSCALE_FSR3 || C.up_dlss;
    e = getenv("LARECOMP_SSHD_FRAMEGEN");
    int fg = e && *e ? (!strcmp(e, "fsr3") ? FRAMEGEN_FSR3 : !strcmp(e, "dlss") ? FRAMEGEN_DLSS : FRAMEGEN_OFF) : g_settings.frame_generation;
    C.fg = fg == FRAMEGEN_FSR3;
    C.fg_dlss = fg == FRAMEGEN_DLSS && dlss_wanted_fg();
    C.dbg = (e = getenv("LARECOMP_SSHD_MV_DEBUG")) && atoi(e) != 0;
    C.log = (e = getenv("LARECOMP_SSHD_TEMPORAL_LOG")) ? atoi(e) : 0;
    if (C.up || C.fg || C.fg_dlss || C.dbg) LOG("[motion] temporal foundation: upscaler %s %d, frame generation fsr3 %d dlss %d, MV debug %d\n", C.up_dlss ? "dlss" : "fsr3", C.up, C.fg, C.fg_dlss, C.dbg);
}
bool motion_enabled(void) { cfg_init(); return C.up || C.fg || C.fg_dlss || C.dbg; }
bool motion_upscale_on(void) { cfg_init(); return C.up; }
bool motion_framegen_on(void) { cfg_init(); return C.fg; }
// device.c: the FidelityFX backend wants extra device features (storage image formats, 16-bit maths, ...) when it is going to run
bool motion_wants_device_features(void) { cfg_init(); return (C.up && !C.up_dlss) || C.fg; }

// ---------------------------------------------------------------------------------------------------------------- matrices (row-major double)
typedef double M4[16];
static void m_mul(const double *a, const double *b, double *o) {
    double t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) t[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    memcpy(o, t, sizeof t);
}
static bool m_inv(const double *m, double *o) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) a[r][c] = m[r * 4 + c], a[r][4 + c] = r == c;
    for (int i = 0; i < 4; i++) {
        int p = i;
        for (int r = i + 1; r < 4; r++) if (fabs(a[r][i]) > fabs(a[p][i])) p = r;
        if (fabs(a[p][i]) < 1e-12) return false;
        if (p != i) for (int c = 0; c < 8; c++) { double t = a[i][c]; a[i][c] = a[p][c]; a[p][c] = t; }
        double d = a[i][i];
        for (int c = 0; c < 8; c++) a[i][c] /= d;
        for (int r = 0; r < 4; r++) if (r != i) {
            double f = a[r][i];
            if (f != 0) for (int c = 0; c < 8; c++) a[r][c] -= f * a[i][c];
        }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][4 + c];
    return true;
}
static void m_to_cols(const double *m, float *o) {  // GLSL mat4: column c at o[4c..4c+3]
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[c * 4 + r] = (float)m[r * 4 + c];
}

// ---------------------------------------------------------------------------------------------------------------- camera (same rules as vfx.c)
static bool approx(float a, float b) { return fabsf(a - b) < 1e-4f; }
static bool unit3(const float *r) { float l = r[0] * r[0] + r[1] * r[1] + r[2] * r[2]; return fabsf(l - 1) < 1e-3f; }
static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static bool is_camera(const float *u, uint64_t size) {
    if (size < 28 * 4) return false;
    if (!(approx(u[12], 0) && approx(u[13], 0) && approx(fabsf(u[14]), 1) && approx(u[15], 0) && fabsf(u[0]) > 0.1f && fabsf(u[5]) > 0.1f)) return false;
    const float *v = u + 16;
    return unit3(v) && unit3(v + 4) && unit3(v + 8) && fabsf(dot3(v, v + 4)) < 1e-3f && fabsf(dot3(v, v + 8)) < 1e-3f && fabsf(dot3(v + 4, v + 8)) < 1e-3f;
}
static bool is_ortho(const float *u, uint64_t size) {  // the HUD's setup (xr_hud.c rule): centred orthographic, no rotation
    if (size < 64) return false;
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1) return false;
    if (fabsf(u[0]) < 1e-5f || fabsf(u[5]) < 1e-5f || fabsf(u[1]) > 1e-6f || fabsf(u[4]) > 1e-6f || fabsf(u[2]) > 1e-6f || fabsf(u[6]) > 1e-6f) return false;
    return true;
}
static struct {
    float P[16], V[12];
    uint64_t frame;
    NvnTexture *depth;
    unsigned w, h;
    float views[12][12];
    unsigned vcount[12];
    int nviews;
} cam;
RT_ON_RESET(motion_forget) { cam.depth = NULL, cam.nviews = 0; }   // (a reboot: the old game's depth texture)
static void cam_note_view(const float *v) {
    for (int i = 0; i < cam.nviews; i++) if (!memcmp(cam.views[i], v, 48)) { cam.vcount[i]++; return; }
    if (cam.nviews < 12) { memcpy(cam.views[cam.nviews], v, 48); cam.vcount[cam.nviews++] = 1; }
}
static uint64_t ran_frame = ~0ull;
int g_vrq_taa_off;   // test hook, device.c vrq_phases
extern int vk_mv_clean(void);
// multiview: the right layer holds the right eye only when the frame is clean (else the present shows layer 0 twice; the right eye's temporal run then
// reads layer 0 too, so its history never sees a wrong-eye image)
static bool g_mv_right_layer_ok(void) { return vk_mv_clean() != 0; }
static uint64_t fg_shot_pending;  // LARECOMP_SSHD_FG_SHOT=<present>: save the interpolated image made at that present (written at the next trigger)

// ---------------------------------------------------------------------------------------------------------------- state across frames
static struct {
    bool have;
    double M[16];          // last frame's world -> clip (P * V, unjittered)
    double pos[3];         // last camera position
    double fwd[3];
    uint64_t frame;
    uint32_t w, h;
    uint64_t ticks;
    uint64_t index;        // jitter sequence index
    // jitter chosen for the present `jit_frame`, and whether a draw really carried it
    uint64_t jit_frame, jit_used;
    float jx, jy;          // pixels, image coordinates (x right, y towards higher rows)
    uint32_t disp_w, disp_h;  // output size (last seen in the present composite, else the swapchain)
    int be_ready;
    uint32_t be_rw, be_rh, be_ow, be_oh;
    // result of this present's upscale, consumed by the composite
    uint64_t up_frame;
    bool up_ok;
    uint32_t up_w, up_h;
    // this present's run, for frame generation
    uint64_t run_frame;    // present count of the last motion_run
    bool run_reset;
    float run_dt, run_jx, run_jy, run_near, run_fov;
    float cam_pos[3], cam_up[3], cam_right[3], cam_fwd[3];
    uint32_t fg_rw, fg_rh, fg_ow, fg_oh;
    int fg_ready;
    uint64_t fg_last, fg_id;  // present count of the last interpolation, running frame id
    TexBackend *up_game;      // stereo: the game image this eye's last run belongs to (present picks the eye by it)
} SS[2];
static int g_eye;             // the state slot in use: 0 (mono, or the left eye) / 1 (the right eye)
#define S SS[g_eye]

VkDevice fsr3_vk_device(void) { return g_vk.dev; }
VkPhysicalDevice fsr3_vk_physical_device(void) { return g_vk.phys; }

static const TemporalBackend *backend(void) {
    if (!C.be_tried) {
        C.be_tried = 1;
        C.be = C.up_dlss ? dlss_backend() : fsr3_backend();
        if (!C.be) LOG("[motion] %s backend unavailable (%s): no temporal upscaling\n", C.up_dlss ? "DLSS" : "FSR 3", C.up_dlss ? "dlss_shim.dll / NVIDIA DLLs / GPU, see [dlss] lines" : "amd_fidelityfx_*_vk.dll next to the exe?");
    }
    return C.be;
}
// frame generation by interpolation (FSR 3) is always the fsr3 backend, whichever upscaler runs
static const TemporalBackend *fg_backend(void) {
    if (!C.fgbe_tried) { C.fgbe_tried = 1; C.fgbe = fsr3_backend(); }
    return C.fgbe;
}

// ---------------------------------------------------------------------------------------------------------------- jitter
static bool row0_bottom(void) { return nvn_window_origin() == 0; }

static void jitter_for(uint64_t now) {
    if (S.jit_frame == now) return;
    S.jit_frame = now;
    S.jx = S.jy = 0;
    const TemporalBackend *be = C.up ? backend() : NULL;
    if (!be || !S.be_ready || !S.have || now > S.frame + 3) return;
    int phases = be->jitter_phase_count(S.be_rw, S.be_ow);
    float x = 0, y = 0;
    if (phases > 0 && be->jitter_offset((int)(S.index % (uint64_t)phases), phases, &x, &y)) S.jx = x, S.jy = y;
}

// exec.c cbuf_info: buf = a copy of the vertex cbuf 0 of a draw into the main render target (size bytes); true when it was modified.
// Called after xr_eye's own patch (which already recognised the camera); only draws with the main camera's projection carry the jitter.
// Shared by the flat and the stereo patch: clip' = clip + (nx, ny) * w, w being row 3 of the (possibly eye-transformed) projection: row0 += nx * row3,
// row1 += ny * row3 (flat: row 3 is 0 0 -1 0, so P[0][2] -= nx, P[1][2] -= ny).
static bool jitter_buf(float *u) {
    uint64_t now = renderer_present_count();
    jitter_for(now);
    if (S.jx == 0 && S.jy == 0) return false;
    float nx = 2.0f * S.jx / (float)S.be_rw;
    float ny = (row0_bottom() ? 2.0f : -2.0f) * S.jy / (float)S.be_rh;
    for (int c = 0; c < 4; c++) { u[c] += nx * u[12 + c]; u[4 + c] += ny * u[12 + c]; }
    S.jit_used = now;
    return true;
}
bool motion_jitter_cbuf0(void *buf, uint64_t size, unsigned rt_w, unsigned rt_h) {
    cfg_init();
    if (!C.up || size < 28 * 4 || xr_eye_active()) return false;
    if (!xr_eye_recognize(buf, size, rt_w, rt_h)) return false;
    g_eye = 0;
    return jitter_buf((float *)buf);
}
// Stereo: buf is the main camera's cbuf 0 after the eye patch (P * E, exec.c); eye = the multiview eye (ignored for alternate-frame eyes: the eye drawn now).
bool motion_jitter_apply(void *buf, uint64_t size, int eye) {
    cfg_init();
    if (!C.up || size < 16 * 4) return false;
    g_eye = g_mv_stereo ? (eye ? 1 : 0) : (vk_stereo_eye() > 0 ? 1 : 0);
    return jitter_buf((float *)buf);
}

// ---------------------------------------------------------------------------------------------------------------- images
static bool img_alloc(TexBackend *d, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags extra) {
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {w, h, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | extra};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return false; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return true;
}
static VkImageView cview(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}
static void copy_img(VkCommandBuffer cb, TexBackend *src, TexBackend *dst, uint32_t src_layer) {
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, src_layer, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {dst->width < src->width ? dst->width : src->width, dst->height < src->height ? dst->height : src->height, 1}};
    vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
}

static struct {
    TexBackend scene[2];   // HUD-less scene colour (render size, RGBA8 UNORM), per eye
    TexBackend mv, depth, dbg;
    TexBackend up[2];      // upscaled picture (display size), per eye
    TexBackend out;     // composite result (display size)
    TexBackend fgcur, fgout, hudless;  // frame generation: the finished window image, the interpolated image, the HUD-less scene (display size)
    VkQueryPool qp;
    bool ts_ok;
    double ms_acc[4];
    int ms_n;
    uint64_t runs;
} G;

// ---------------------------------------------------------------------------------------------------------------- fullscreen passes
static VkPipelineLayout lay;
static VkDescriptorSetLayout set_lay;
static VkPipeline pipes[4];  // 0 motion (2 targets), 1 debug view, 2 composite, 3 plain copy
enum { P_MOTION, P_DEBUG, P_COMPOSITE, P_COPY };

static const char *const SH_MOTION =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D depthTex;\n"
    "layout(std140, set = 0, binding = 4) uniform UB {\n"
    "  mat4 iproj;   // clip -> view (unjittered projection)\n"
    "  mat4 pproj;   // view (this frame) -> clip of the previous frame\n"
    "  vec4 a;       // render w, render h, jitter ndc x, jitter ndc y\n"
    "  uvec4 f;      // 1 row 0 = screen bottom, 2 history valid\n"
    "} u;\n"
    "layout(location = 0) out vec2 oMv;\n"
    "layout(location = 1) out float oDepth;\n"
    "vec2 ndcOf(vec2 uv) { return (u.f.x & 1u) != 0u ? vec2(2.0 * uv.x - 1.0, 2.0 * uv.y - 1.0) : vec2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y); }\n"
    "vec2 uvOfNdc(vec2 n) { return (u.f.x & 1u) != 0u ? vec2(0.5 * n.x + 0.5, 0.5 * n.y + 0.5) : vec2(0.5 * n.x + 0.5, 0.5 - 0.5 * n.y); }\n"
    "void main() {\n"
    "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "  float d = texelFetch(depthTex, ip, 0).r;\n"
    "  oDepth = d;\n"
    "  if ((u.f.y & 2u) == 0u) { oMv = vec2(0.0); return; }\n"
    "  vec2 uv = (vec2(ip) + 0.5) / u.a.xy;\n"
    "  vec2 n = ndcOf(uv) - u.a.zw;                       // where this surface point projects without the jitter\n"
    "  vec4 e = u.iproj * vec4(n, max(d, 1e-7), 1.0);     // (sky: far away, only the rotation counts)\n"
    "  vec3 pe = e.xyz / e.w;\n"
    "  vec4 pc = u.pproj * vec4(pe, 1.0);\n"
    "  vec2 uvp = uvOfNdc(pc.xy / pc.w);\n"
    "  oMv = (uvp - uvOfNdc(n)) * u.a.xy;                 // pixels, current -> previous\n"
    "}\n";

static const char *const SH_DEBUG =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D mvTex;\n"
    "layout(set = 0, binding = 1) uniform sampler2D colTex;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 hsv(float h, float s, float v) { vec3 k = clamp(abs(fract(h + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0, 0.0, 1.0); return v * mix(vec3(1.0), k, s); }\n"
    "void main() {\n"
    "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "  vec2 m = texelFetch(mvTex, ip, 0).rg;\n"
    "  float l = length(m);\n"
    "  vec3 base = texelFetch(colTex, ip, 0).rgb * 0.25;\n"
    "  if (l < 0.02) { o = vec4(base, 1.0); return; }\n"
    "  float h = atan(m.y, m.x) / 6.2831853 + 0.5;\n"
    "  o = vec4(mix(base, hsv(h, 1.0, 1.0), clamp(0.35 + l / 6.0, 0.0, 1.0)), 1.0);\n"
    "}\n";

// composite: t0 = upscaled picture (display size), t1 = the finished game image (render size, HUD included), t2 = the HUD-less copy, t3 = the ordinary
// upscale of t1 (display size). Pixels the HUD / post draws changed (3x3 neighbourhood in render pixels) take t3, the rest t0.
static const char *const SH_COMPOSITE =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D tUp;\n"
    "layout(set = 0, binding = 1) uniform sampler2D tFin;\n"
    "layout(set = 0, binding = 2) uniform sampler2D tPre;\n"
    "layout(set = 0, binding = 3) uniform sampler2D tFb;\n"
    "layout(std140, set = 0, binding = 4) uniform UB { vec4 a; } u;  // out w, out h, 0, 0\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / u.a.xy;\n"
    "  ivec2 rs = textureSize(tFin, 0);\n"
    "  ivec2 ip = ivec2(uv * vec2(rs));\n"
    "  float m = 0.0;\n"
    "  for (int y = -1; y <= 1; y++)\n"
    "    for (int x = -1; x <= 1; x++) {\n"
    "      ivec2 q = clamp(ip + ivec2(x, y), ivec2(0), rs - 1);\n"
    "      vec3 d = abs(texelFetch(tFin, q, 0).rgb - texelFetch(tPre, q, 0).rgb);\n"
    "      m = max(m, max(d.r, max(d.g, d.b)));\n"
    "    }\n"
    "  vec3 up = texture(tUp, uv).rgb, fb = texture(tFb, uv).rgb;\n"
    "  o = vec4(m > 0.003 ? fb : up, 1.0);\n"
    "}\n";

static const char *const SH_COPY =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D tSrc;\n"
    "layout(std140, set = 0, binding = 4) uniform UB { vec4 a; } u;  // out w, out h\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { o = vec4(texture(tSrc, gl_FragCoord.xy / u.a.xy).rgb, 1.0); }\n";

static VkPipeline get_pipe(int which) {
    if (pipes[which]) return pipes[which];
    if (!lay) {
        VkDescriptorSetLayoutBinding b[5];
        for (uint32_t i = 0; i < 4; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        b[4] = (VkDescriptorSetLayoutBinding){4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 5, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &set_lay));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_lay};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &lay));
    }
    static const char *const names[4] = {"motion_mv.frag", "motion_debug.frag", "motion_composite.frag", "motion_copy.frag"};
    const char *src = which == P_MOTION ? SH_MOTION : which == P_DEBUG ? SH_DEBUG : which == P_COPY ? SH_COPY : SH_COMPOSITE;
    VkShaderModule fs = vk_compile_glsl(src, STAGE_FRAGMENT, names[which]);
    VkShaderModule vs = vk_builtin_shader("post.vert");
    if (!fs || !vs) return VK_NULL_HANDLE;
    VkFormat fmts[2];
    uint32_t nt = 1;
    if (which == P_MOTION) { fmts[0] = VK_FORMAT_R16G16_SFLOAT; fmts[1] = VK_FORMAT_R32_SFLOAT; nt = 2; }
    else if (which == P_DEBUG) fmts[0] = VK_FORMAT_R8G8B8A8_UNORM;
    else fmts[0] = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = nt, .pAttachments = cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = nt, .pColorAttachmentFormats = fmts};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = lay};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) { LOG("[motion] pipeline %s failed\n", names[which]); return VK_NULL_HANDLE; }
    pipes[which] = p;
    return p;
}

// one fullscreen triangle into 1-2 targets; srcs sampled with sampler (linear when lin[i])
static bool run_pass(VkCommandBuffer cb, int which, VkImageView *srcs, const bool *lin, int n, TexBackend **dsts, int nd, const void *ub, size_t ubsize) {
    VkPipeline pipe = get_pipe(which);
    if (!pipe) return false;
    VkRenderingAttachmentInfo ca[2];
    for (int i = 0; i < nd; i++) {
        VkImageView dv = cview(dsts[i]);
        if (!dv) return false;
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    }
    vk_full_barrier(cb);
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dsts[0]->width, dsts[0]->height}}, .layerCount = 1,
                          .colorAttachmentCount = (uint32_t)nd, .pColorAttachments = ca};
    vk_begin_rendering(cb, &ri, "motion.c:411");
    VkDescriptorSet ds = vk_alloc_set(set_lay);
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < 4; i++) {
        VkImageView v = i < n && srcs[i] ? srcs[i] : srcs[0];
        bool l = i < n ? lin[i] : false;
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(l), v, VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
    }
    VkSpan sp = vk_transient_copy(ub, ubsize, 256);
    VkDescriptorBufferInfo bi = {sp.buf, sp.off, ubsize};
    w[4] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 4, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi};
    vkUpdateDescriptorSets(g_vk.dev, 5, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, lay, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dsts[0]->width, (float)dsts[0]->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dsts[0]->width, dsts[0]->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- GPU timing
#define TS 4
static void ts_read(uint64_t run) {
    if (!G.qp || run < 4) return;
    uint64_t r[TS];
    uint32_t slot = (uint32_t)((run + 1) & 3);
    if (vkGetQueryPoolResults(g_vk.dev, G.qp, slot * TS, 3, sizeof r, r, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    double per = g_vk.props.limits.timestampPeriod * 1e-6;
    double m[3] = {(double)(r[1] - r[0]) * per, (double)(r[2] - r[1]) * per, (double)(r[2] - r[0]) * per};  // motion + copy, upscale, total
    if (m[2] < 0 || m[2] > 200) return;
    for (int i = 0; i < 3; i++) G.ms_acc[i] += m[i];
    G.ms_n++;
}
static void ts(VkCommandBuffer cb, int mark) {
    if (G.qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, G.qp, (uint32_t)((G.runs & 3) * TS + mark));
}

// ---------------------------------------------------------------------------------------------------------------- the run (at the HUD trigger)
static VkFormat unorm_of(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f; }

// eye / layer: 0 / 0 for a mono frame; alternate-frame stereo: the eye drawn now, layer 0; multiview: the layer of the two-layer scene image.
// stereo: the eye transform E (P * E) is part of the camera: V_eff = E * V.
static bool motion_run(NvnTexture *color, NvnTexture *depth, uint64_t now, int eye, uint32_t layer, bool stereo) {
    g_eye = eye;
    if (fg_shot_pending) {
        extern void renderer_flush(void);
        char path[96];
        snprintf(path, sizeof path, "build/fg_window_generated_%llu.png", (unsigned long long)fg_shot_pending);
        vk_end_pass();
        renderer_save_texture_tex(&G.fgout, path);
        LOG("[motion] saved the interpolated image of present %llu to %s\n", (unsigned long long)fg_shot_pending, path);
        fg_shot_pending = 0;
    }
    static const VkComponentMapping id = {0};
    TexBackend *cb_ = vk_tex(color, true), *db = vk_tex(depth, true);
    if (!cb_ || !db || !cb_->image || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || cb_->samples != 1 || db->samples != 1) return false;
    VkFormat sf = unorm_of(cb_->format);
    if (sf != VK_FORMAT_R8G8B8A8_UNORM && sf != VK_FORMAT_B8G8R8A8_UNORM) return false;
    uint32_t rw = cb_->width, rh = cb_->height;
    uint64_t t = SDL_GetTicksNS();
    float dt_ms = S.ticks ? (float)((t - S.ticks) * 1e-6) : 16.6f;
    if (dt_ms < 1.0f) dt_ms = 1.0f;
    if (dt_ms > 100.0f) dt_ms = 100.0f;
    S.ticks = t;

    // ---- camera: current world -> view V (4x4), unjittered projection P
    double P[16], V[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, iP[16], iV[16], M[16];
    for (int i = 0; i < 16; i++) P[i] = cam.P[i];
    for (int i = 0; i < 12; i++) V[i] = cam.V[i];
    if (stereo) {
        float E[16];
        if (xr_eye_current_eye(eye, E)) {
            double Ed[16], T[16];
            for (int i = 0; i < 16; i++) Ed[i] = E[i];
            xr_eye_fit_proj(eye, P);   // (the headset eye's off-axis fit)
            m_mul(Ed, V, T);
            memcpy(V, T, sizeof V);
        }
    }
    if (!m_inv(P, iP) || !m_inv(V, iV)) return false;
    m_mul(P, V, M);
    // camera position (world) = -R^T t, forward = -R row 2
    double pos[3], fwd[3];
    for (int c = 0; c < 3; c++) pos[c] = -(V[c] * V[3] + V[4 + c] * V[7] + V[8 + c] * V[11]);
    for (int c = 0; c < 3; c++) fwd[c] = -V[8 + c];
    bool hist = S.have && now > S.frame && now <= S.frame + 3 && S.w == rw && S.h == rh;
    bool reset = !hist;
    if (hist) {
        double dp = sqrt((pos[0] - S.pos[0]) * (pos[0] - S.pos[0]) + (pos[1] - S.pos[1]) * (pos[1] - S.pos[1]) + (pos[2] - S.pos[2]) * (pos[2] - S.pos[2]));
        double cosr = fwd[0] * S.fwd[0] + fwd[1] * S.fwd[1] + fwd[2] * S.fwd[2];
        if (dp > 600.0 || cosr < 0.8) reset = true;  // a camera cut (60 m in one frame, or 37 degrees)
    }

    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    const TemporalBackend *be = C.up && !C.dbg ? backend() : NULL;
    // output size: what the last present composite asked for, else the window
    uint32_t ow = S.disp_w ? S.disp_w : g_vk.sc_extent.width, oh = S.disp_h ? S.disp_h : g_vk.sc_extent.height;
    if (be && (!S.be_ready || S.be_rw != rw || S.be_rh != rh || S.be_ow != ow || S.be_oh != oh)) {
        S.be_ready = be->init(rw, rh, ow, oh, eye) ? 1 : -1;
        S.be_rw = rw, S.be_rh = rh, S.be_ow = ow, S.be_oh = oh;
        reset = true;
        LOG("[motion] %s context%s %ux%u -> %ux%u: %s\n", be->name, stereo ? (eye ? " (right eye)" : " (left eye)") : "", rw, rh, ow, oh, S.be_ready > 0 ? "ready" : "FAILED");
    }
    if (be && S.be_ready < 0) be = NULL;

    if (!img_alloc(&G.scene[eye], rw, rh, sf, 0) || !img_alloc(&G.mv, rw, rh, VK_FORMAT_R16G16_SFLOAT, 0) || !img_alloc(&G.depth, rw, rh, VK_FORMAT_R32_SFLOAT, 0)) return false;
    if (be && (!img_alloc(&G.up[eye], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT))) be = NULL;
    if (C.dbg && !img_alloc(&G.dbg, rw, rh, VK_FORMAT_R8G8B8A8_UNORM, 0)) return false;
    if (!G.qp && !G.ts_ok) {
        G.ts_ok = true;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4 * TS + 8};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &G.qp) != VK_SUCCESS) G.qp = VK_NULL_HANDLE;
    }
    ts_read(G.runs);
    if (G.qp) vkCmdResetQueryPool(cb, G.qp, (uint32_t)((G.runs & 3) * TS), TS);
    ts(cb, 0);

    // ---- motion vectors + depth copy
    struct { float iproj[16], pproj[16], a[4]; uint32_t f[4]; } ub;
    memset(&ub, 0, sizeof ub);
    m_to_cols(iP, ub.iproj);
    if (hist) {
        double pp[16];
        m_mul(S.M, iV, pp);  // prev clip = prevM * world, world = inv(V) * view
        m_to_cols(pp, ub.pproj);
    }
    bool used = S.jit_used == now;
    float jx = used ? S.jx : 0.0f, jy = used ? S.jy : 0.0f;
    ub.a[0] = (float)rw, ub.a[1] = (float)rh;
    ub.a[2] = 2.0f * jx / (float)rw;
    ub.a[3] = (row0_bottom() ? 2.0f : -2.0f) * jy / (float)rh;
    ub.f[0] = row0_bottom() ? 1u : 0u;
    ub.f[1] = hist ? 2u : 0u;
    VkImageView dv = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, layer, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (!dv) return false;
    {
        VkImageView s[1] = {dv};
        const bool lin[1] = {false};
        TexBackend *d[2] = {&G.mv, &G.depth};
        if (!run_pass(cb, P_MOTION, s, lin, 1, d, 2, &ub, sizeof ub)) return false;
    }
    copy_img(cb, cb_, &G.scene[eye], layer);  // (SRGB game image -> UNORM copy: the bytes as written)
    ts(cb, 1);

    bool ok = true;
    if (C.dbg) {
        VkImageView s[2] = {cview(&G.mv), cview(&G.scene[eye])};
        const bool lin[2] = {false, false};
        TexBackend *d[1] = {&G.dbg};
        ok = run_pass(cb, P_DEBUG, s, lin, 2, d, 1, &ub, 16);
        if (ok) copy_img(cb, &G.dbg, cb_, 0);  // the vectors replace the picture
    } else if (be) {
        TemporalInputs in;
        memset(&in, 0, sizeof in);
        in.cb = cb;
        in.color = G.scene[eye].image, in.color_fmt = G.scene[eye].format;
        in.depth = G.depth.image, in.depth_fmt = G.depth.format;
        in.mv = G.mv.image, in.mv_fmt = G.mv.format;
        in.output = G.up[eye].image, in.output_fmt = G.up[eye].format;
        in.eye = eye;
        in.render_w = rw, in.render_h = rh, in.out_w = ow, in.out_h = oh;
        in.jitter_px[0] = jx, in.jitter_px[1] = jy;
        float p11 = fabsf(cam.P[5]);
        in.near_plane = fabsf(cam.P[11]) > 1e-6f ? fabsf(cam.P[11]) : 1.0f;
        in.far_plane = 1e30f;
        in.fov_y = 2.0f * atanf(1.0f / p11);
        in.units_to_meters = 0.01f;
        in.frame_time_ms = dt_ms;
        in.pre_exposure = 1.0f;
        in.reset = reset;
        in.frame_index = S.index;
        for (int i = 0; i < 16; i++) in.view_to_clip[i] = (float)P[i];
        if (hist) {
            double iM[16], c2p[16];
            if (m_inv(M, iM)) { m_mul(S.M, iM, c2p); for (int i = 0; i < 16; i++) in.clip_to_prev_clip[i] = (float)c2p[i]; }
        }
        for (int c = 0; c < 3; c++) { in.cam_pos[c] = (float)pos[c]; in.cam_right[c] = (float)V[c]; in.cam_up[c] = (float)V[4 + c]; in.cam_fwd[c] = (float)fwd[c]; }
        if (be->upscale(&in)) {
            S.up_ok = true, S.up_frame = now, S.up_w = ow, S.up_h = oh, S.up_game = cb_;
        } else {
            static int fails;
            if (fails++ < 5) LOG("[motion] %s upscale dispatch failed\n", be->name);
        }
        vk_full_barrier(cb);
    }
    ts(cb, 2);

    // ---- for frame generation (motion_fg_run at present)
    S.run_frame = now, S.run_reset = reset, S.run_dt = dt_ms, S.run_jx = jx, S.run_jy = jy;
    S.run_near = fabsf(cam.P[11]) > 1e-6f ? fabsf(cam.P[11]) : 1.0f;
    S.run_fov = 2.0f * atanf(1.0f / fabsf(cam.P[5]));
    for (int c = 0; c < 3; c++) {
        S.cam_pos[c] = (float)pos[c];
        S.cam_right[c] = (float)V[c];
        S.cam_up[c] = (float)V[4 + c];
        S.cam_fwd[c] = (float)fwd[c];
    }
    // ---- history for the next frame
    memcpy(S.M, M, sizeof M);
    memcpy(S.pos, pos, sizeof pos);
    memcpy(S.fwd, fwd, sizeof fwd);
    S.have = true, S.frame = now, S.w = rw, S.h = rh;
    S.index++;
    G.runs++;
    if (C.log && G.ms_n >= 120) {
        double n = G.ms_n;
        LOG("[motion] run %llu: GPU ms/frame: motion+copy %.3f, upscale %.3f, total %.3f (%ux%u -> %ux%u, jitter %.3f %.3f)\n", (unsigned long long)G.runs,
            G.ms_acc[0] / n, G.ms_acc[1] / n, G.ms_acc[2] / n, rw, rh, ow, oh, jx, jy);
        memset(G.ms_acc, 0, sizeof G.ms_acc), G.ms_n = 0;
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------- the hook
void motion_draw(NvnTexture *color, NvnTexture *depth, const void *u0, uint64_t u0size, uint64_t fs_hash) {
    (void)fs_hash;
    cfg_init();
    if (!C.up && !C.fg && !C.fg_dlss && !C.dbg) return;
    const float *u = (const float *)u0;
    if (!u || u0size < 64) return;
    uint64_t now = renderer_present_count();
    bool is_cam = is_camera(u, u0size), ortho = !is_cam && is_ortho(u, u0size);
    if (is_cam && depth && color) {
        TexBackend *db = vk_tex(depth, true);
        if (cam.frame != (now ? now : 1)) cam.nviews = 0;
        if (cam.frame != (now ? now : 1) || (db && (uint64_t)db->width * db->height >= (uint64_t)cam.w * cam.h)) {
            memcpy(cam.P, u, sizeof cam.P);
            cam.frame = now ? now : 1;
            cam.depth = depth;
            cam.w = db ? db->width : 0, cam.h = db ? db->height : 0;
        }
        cam_note_view(u + 16);
        int best = 0;
        for (int i = 1; i < cam.nviews; i++) if (cam.vcount[i] > cam.vcount[best]) best = i;
        memcpy(cam.V, cam.views[best], sizeof cam.V);
        return;
    }
    if (!ortho || !color || cam.frame != (now ? now : 1) || ran_frame == now || !cam.depth) return;
    TexBackend *cbk = vk_tex(color, true), *dbk = vk_tex(cam.depth, true);
    if (!cbk || !dbk || cbk->width != dbk->width || cbk->height != dbk->height) return;  // (not the scene's size: a blur / bloom buffer)
    ran_frame = now;
    if (g_vrq_taa_off) {   // test hook (LARECOMP_SSHD_TAA_AT): the temporal path stands down, histories reset, the ordinary post chain shows the picture
        for (int i = 0; i < 2; i++) SS[i].have = false, SS[i].up_ok = false;
        return;
    }
    if (!xr_eye_active()) { motion_run(color, cam.depth, now, 0, 0, false); return; }
    // stereo: every eye is its own history (state slot, upscaler context / DLSS viewport, jitter sequence, HUD-less copy, output)
    if (g_mv_stereo && cbk->stereo && dbk->stereo) {   // multiview: both layers of this one frame
        static int said;
        if (!said++) LOG("[motion] stereo (multiview): temporal %s per eye, both layers of the 2-layer scene image, separate history / jitter / vectors\n", C.up_dlss ? "DLSS" : "FSR 3");
        motion_run(color, cam.depth, now, 0, 0, true);
        if (g_mv_right_layer_ok()) motion_run(color, cam.depth, now, 1, 1, true);
        else { SS[1].have = false; SS[1].up_ok = false; }   // (not clean: the present shows the left layer twice; the right eye's history must not see it)
        return;
    }
    {   // alternate-frame eyes: the eye this frame was drawn for
        static int said;
        if (!said++) LOG("[motion] stereo (alternate-frame eyes): temporal %s per eye, one history per eye\n", C.up_dlss ? "DLSS" : "FSR 3");
        int eye = vk_stereo_eye() > 0 ? 1 : 0;
        motion_run(color, cam.depth, now, eye, 0, true);
    }
}

// ---------------------------------------------------------------------------------------------------------------- present
// exec.c post_process: is there an upscaled picture of THIS game image? (consumed by motion_composite)
bool motion_present_ready(TexBackend *game, uint32_t ow, uint32_t oh) {
    if (!C.init) return false;
    bool stereo = xr_eye_active();
    if (stereo) {   // which eye's result belongs to this image: the layer being presented (multiview), else the eye whose run drew this image
        if (g_mv_stereo && game->stereo) g_eye = vk_eye_layer ? 1 : 0;
        else if (SS[1].up_game == game && SS[0].up_game != game) g_eye = 1;
        else if (SS[0].up_game == game) g_eye = 0;
        else {   // an image no run saw: both eyes learn the size
            SS[0].disp_w = SS[1].disp_w = ow, SS[0].disp_h = SS[1].disp_h = oh;
            return false;
        }
    } else g_eye = 0;
    S.disp_w = ow, S.disp_h = oh;  // (the next frame's output size)
    if (!S.up_ok) return false;
    uint64_t now = renderer_present_count();
    if (!stereo) {
        S.up_ok = false;               // one use per run
        if (now > S.up_frame + 1) return false;
    } else {
        // stereo: the image is presented again until its eye is drawn anew (alternate frames: every present shows both eyes' newest images)
        if (now > S.up_frame + (g_mv_stereo ? 1 : 3)) return false;
        if (S.up_game != game) return false;
    }
    if (!G.up[g_eye].image || G.scene[g_eye].width != game->width || G.scene[g_eye].height != game->height) return false;
    return true;
}

// the final picture: the upscaled scene where the HUD / post draws did not touch the pixels, `fallback` (the ordinary upscale of the finished
// image, display size) elsewhere. fin = the finished game image (raw view), out size ow x oh.
VkImageView motion_composite(VkCommandBuffer cb, VkImageView fin, VkImageView fallback, uint32_t ow, uint32_t oh) {
    if (!img_alloc(&G.out, ow, oh, VK_FORMAT_R8G8B8A8_UNORM, 0)) return fallback;
    VkImageView s[4] = {cview(&G.up[g_eye]), fin, cview(&G.scene[g_eye]), fallback};   // (g_eye: chosen by motion_present_ready for this image)
    const bool lin[4] = {true, false, false, true};
    float ub[4] = {(float)ow, (float)oh, 0, 0};
    TexBackend *d[1] = {&G.out};
    if (!run_pass(cb, P_COMPOSITE, s, lin, 4, d, 1, ub, sizeof ub)) return fallback;
    vk_full_barrier(cb);
    return cview(&G.out);
}

// ---------------------------------------------------------------------------------------------------------------- frame generation (device.c vk_frame_end)
bool motion_fg_wanted(void) { cfg_init(); return C.fg && !C.dbg; }

// win: the finished window image (display size, TRANSFER_SRC_OPTIMAL, outside rendering). Copies it, builds the HUD-less twin, runs the backend and
// returns the interpolated image (GENERAL, swapchain format, display size) to be presented BEFORE `win`, or VK_NULL_HANDLE (nothing generated).
VkImage motion_fg_run(VkCommandBuffer cb, VkImage win, VkFormat win_fmt, uint32_t w, uint32_t h) {
    uint64_t now = renderer_present_count();
    const TemporalBackend *be = fg_backend();
    g_eye = 0;
    if (xr_eye_active()) return VK_NULL_HANDLE;   // (frame generation is mono-only: the window holds two eyes)
    if (!be || !be->interpolate || !be->fg_init || S.run_frame != now || !G.scene[0].image) return VK_NULL_HANDLE;
    if (S.disp_w + 1 < w || S.disp_w > w + 1 || S.disp_h + 1 < h || S.disp_h > h + 1) {  // the game image does not fill the window (bars): not handled
        static int once;
        if (!once++) LOG("[motion] frame generation needs the game image to fill the window (%ux%u vs %ux%u): off\n", S.disp_w, S.disp_h, w, h);
        return VK_NULL_HANDLE;
    }
    uint32_t rw = G.scene[0].width, rh = G.scene[0].height;
    if (S.fg_ready == 0 || S.fg_rw != rw || S.fg_rh != rh || S.fg_ow != w || S.fg_oh != h) {
        S.fg_ready = be->fg_init(rw, rh, w, h, win_fmt, VK_FORMAT_R8G8B8A8_UNORM) ? 1 : -1;
        S.fg_rw = rw, S.fg_rh = rh, S.fg_ow = w, S.fg_oh = h;
        S.fg_last = 0;
        LOG("[motion] %s frame generation context %ux%u -> %ux%u: %s\n", be->name, rw, rh, w, h, S.fg_ready > 0 ? "ready" : "FAILED");
    }
    if (S.fg_ready <= 0) return VK_NULL_HANDLE;
    if (!img_alloc(&G.fgcur, w, h, win_fmt, 0) || !img_alloc(&G.fgout, w, h, win_fmt, VK_IMAGE_USAGE_STORAGE_BIT) ||
        !img_alloc(&G.hudless, w, h, VK_FORMAT_R8G8B8A8_UNORM, 0)) return VK_NULL_HANDLE;
    // current window image -> fgcur
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {w, h, 1}};
    vkCmdCopyImage(cb, win, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, G.fgcur.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    // HUD-less twin: the upscaled scene (fsr3) or the scene scaled up
    {
        TexBackend *src = G.up[0].image && G.up[0].width == w ? &G.up[0] : &G.scene[0];
        VkImageView s[1] = {cview(src)};
        const bool lin[1] = {true};
        float ub[4] = {(float)w, (float)h, 0, 0};
        TexBackend *d[1] = {&G.hudless};
        if (!run_pass(cb, P_COPY, s, lin, 1, d, 1, ub, sizeof ub)) return VK_NULL_HANDLE;
    }
    vk_full_barrier(cb);
    bool consecutive = S.fg_last && now == S.fg_last + 1;
    if (!consecutive) S.fg_id += 2;  // (any jump other than +1 resets the generator's history)
    else S.fg_id++;
    TemporalFgInputs in;
    memset(&in, 0, sizeof in);
    in.cb = cb;
    in.current = G.fgcur.image, in.current_fmt = win_fmt;
    in.hudless = G.hudless.image, in.hudless_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    in.depth = G.depth.image, in.mv = G.mv.image;
    in.output = G.fgout.image, in.output_fmt = win_fmt;
    in.render_w = rw, in.render_h = rh, in.out_w = w, in.out_h = h;
    in.jitter_px[0] = S.run_jx, in.jitter_px[1] = S.run_jy;
    in.near_plane = S.run_near, in.far_plane = 1e30f, in.fov_y = S.run_fov, in.units_to_meters = 0.01f, in.frame_time_ms = S.run_dt;
    in.reset = S.run_reset || !consecutive;
    in.frame_index = S.fg_id;
    memcpy(in.cam_pos, S.cam_pos, 12), memcpy(in.cam_up, S.cam_up, 12), memcpy(in.cam_right, S.cam_right, 12), memcpy(in.cam_fwd, S.cam_fwd, 12);
    static uint64_t fgn; static double fg_ms, fg_msn;
    if (G.qp) {  // GPU time of the whole interpolation step (prepare + dispatch), 4-deep ring read back later
        uint64_t r[2];
        uint32_t rs = (uint32_t)((fgn + 1) & 3);
        if (fgn >= 4 && vkGetQueryPoolResults(g_vk.dev, G.qp, 4 * TS + rs * 2, 2, sizeof r, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double ms = (double)(r[1] - r[0]) * g_vk.props.limits.timestampPeriod * 1e-6;
            if (ms >= 0 && ms < 200) fg_ms += ms, fg_msn++;
        }
        vkCmdResetQueryPool(cb, G.qp, 4 * TS + (uint32_t)(fgn & 3) * 2, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, G.qp, 4 * TS + (uint32_t)(fgn & 3) * 2);
    }
    bool ok = be->interpolate(&in);
    vk_full_barrier(cb);
    if (G.qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, G.qp, 4 * TS + (uint32_t)(fgn & 3) * 2 + 1);
    fgn++;
    S.fg_last = now;
    {
        static uint64_t ngen, t_first; static long shot_at = -2;
        if (shot_at == -2) { const char *e = getenv("LARECOMP_SSHD_FG_SHOT"); shot_at = e ? atol(e) : -1; }
        if (ok && consecutive) {
            if (!ngen) {
                t_first = SDL_GetTicksNS();
                SDL_DisplayID d = SDL_GetPrimaryDisplay();
                const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
                LOG("[motion] frame generation running; primary display %.1f Hz\n", m ? m->refresh_rate : 0.0f);
            }
            ngen++;
            if (ngen % 600 == 0) LOG("[motion] frame generation: %llu interpolated images in %.1f s, interpolation step %.3f ms GPU (avg of %.0f)\n", (unsigned long long)ngen, (double)(SDL_GetTicksNS() - t_first) * 1e-9, fg_msn ? fg_ms / fg_msn : 0.0, fg_msn);
            if (shot_at >= 0 && (uint64_t)shot_at <= now) { fg_shot_pending = now; shot_at = -1; }
        }
    }
    if (!ok || !consecutive) return VK_NULL_HANDLE;  // (the first frame after a gap only primes the history)
    return G.fgout.image;
}

// ---------------------------------------------------------------------------------------------------------------- DLSS frame generation (device.c vk_frame_end)
// Streamline makes the in-between frame inside vkQueuePresentKHR from what is tagged here: the HUD-less display-size picture (the DLSS / FSR upscale,
// or the scene scaled up), the depth and the motion vectors of this frame. The finished frame (HUD included) is the window image itself.
void motion_dlss_fg(VkCommandBuffer cb) {
    uint64_t now = renderer_present_count();
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    g_eye = 0;
    if (xr_eye_active()) return;   // (mono-only)
    if (S.run_frame != now || !G.scene[0].image || !G.depth.image || !G.mv.image) return;
    if (S.disp_w + 1 < w || S.disp_w > w + 1 || S.disp_h + 1 < h || S.disp_h > h + 1) {
        static int once;
        if (!once++) LOG("[motion] DLSS frame generation needs the game image to fill the window (%ux%u vs %ux%u): no tags this frame\n", S.disp_w, S.disp_h, w, h);
        return;
    }
    if (!img_alloc(&G.hudless, w, h, VK_FORMAT_R8G8B8A8_UNORM, 0)) return;
    bool sr_ran = C.up_dlss && S.up_frame == now && G.up[0].image && G.up[0].width == w;
    {
        TexBackend *src = sr_ran ? &G.up[0] : &G.scene[0];
        VkImageView s[1] = {cview(src)};
        const bool lin[1] = {true};
        float ub[4] = {(float)w, (float)h, 0, 0};
        TexBackend *d[1] = {&G.hudless};
        if (!run_pass(cb, P_COPY, s, lin, 1, d, 1, ub, sizeof ub)) return;
    }
    vk_full_barrier(cb);
    TemporalFgInputs in;
    memset(&in, 0, sizeof in);
    in.cb = cb;
    in.hudless = G.hudless.image, in.hudless_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    in.depth = G.depth.image, in.mv = G.mv.image;
    in.render_w = G.scene[0].width, in.render_h = G.scene[0].height, in.out_w = w, in.out_h = h;
    in.near_plane = S.run_near, in.far_plane = 1e30f, in.fov_y = S.run_fov, in.units_to_meters = 0.01f, in.frame_time_ms = S.run_dt;
    in.reset = S.run_reset;
    memcpy(in.cam_pos, S.cam_pos, 12), memcpy(in.cam_up, S.cam_up, 12), memcpy(in.cam_right, S.cam_right, 12), memcpy(in.cam_fwd, S.cam_fwd, 12);
    dlss_fg_frame(&in, sr_ran);
}
