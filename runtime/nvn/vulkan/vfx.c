// sshd-quest visual stack: GTAO, colour grade, CAS sharpen, contact shadows, ray-query sun shadows, reflections on up-facing
// surfaces and half-res GI, over SSHD's finished 3D picture and before its HUD. ALL OFF BY DEFAULT.
//
// Ported from the sister Breath of the Wild project (its runtime/nvn/vulkan/rtfx.inc, rtfx/*.frag,
// postfx/gtao*.frag, postfx/postfx_glsl.inc CAS, rust/rtfx_rt). Third-party credit lines of those files stay
// with them: GTAO after Jimenez et al. 2016 / Intel XeGTAO (MIT), CAS after Lou Kramer / AMD FidelityFX CAS (MIT).
//
// Where it hooks (the "visual stack"): exec.c draw_ calls vfx_draw() before every draw's render pass is
// begun. The main camera is recognised in vertex cbuf 0 (hardware cbuf 3: perspective P at +0, 3x4 view at +16, reverse infinite Z,
// near 1 unit: depth = 1 / distance); the first orthographic (HUD) draw after the 3D camera in the same present, into a target of the
// scene's size, is the point where the effects run: scene colour + scene depth are in their final 3D state, the HUD is not drawn yet.
// The effects run in the eye's view space (flat: the game's camera; SBS / stream: P * E of xr_eye, so each eye frame is its own camera).
//
// Settings: larecomp.ini  visual = off|balanced|max  and per effect  vfx_gtao vfx_grade vfx_sharpen vfx_shadows vfx_reflections vfx_gi
// vfx_quality vfx_sun  (empty = follow the preset); environment variables LARECOMP_VISUAL and LARECOMP_VFX_<KEY> win over the ini.
// Debug: LARECOMP_VFX_LOG=1 (GPU ms), LARECOMP_VFX_CYCLE=<frame> (A/B states of 60 frames), LARECOMP_VFX_VIEW=1..6, LARECOMP_VFX_DIAG=<frame>.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "../../settings.h"
#include "../../xr/xr_eye.h"
#include "vk.h"
#include "../../hle.h"

uint64_t renderer_present_count(void);
int vk_stereo_eye(void);
void renderer_flush(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);

#include "vfx_glsl.inc"
#ifdef _WIN32
// (windows.h would bring `near` / `far` macros: only the three calls are declared, under local names)
extern void *vfx_LoadLibraryA(const char *) __asm__("LoadLibraryA");
extern void *vfx_GetProcAddress(void *, const char *) __asm__("GetProcAddress");
extern unsigned long vfx_GetModuleFileNameA(void *, char *, unsigned long) __asm__("GetModuleFileNameA");
#endif
extern bool g_vk_rt_hw;

// ---------------------------------------------------------------------------------------------------------------- settings
typedef struct {
    int init, on;
    int gtao;      // 0 off, 1 half-res, 2 full-res
    int grade;     // 0 off, 1 clarity, 2 vivid, 3 warm, 9 a .cube file
    char cube[260];
    int sharpen;   // 0 off, 1 on
    int shadows;   // 0 off, 1 contact (depth march), 2 hardware ray query (rtfx_rt)
    int refl, gi;
    int quality;   // 0 low, 1 medium, 2 high
    float sun[3];  // towards the sun, world (y up)
    int sun_set;
    int lite;      // the headset path: one combined pass per eye (vfx/quest.frag) instead of the pass chain
    float cas;     // sharpen amount (CAS)
    float units;   // game units per metre
    int log, cycle, view, diag, diag2;
    float gtao_k, gi_k, refl_k, shadow_k;
    int rays, haze;                    // god rays (screen-space, towards the sun), aerial-perspective haze
    float rays_k, haze_k, haze_start, haze_dens;   // strengths; haze starts at haze_start metres, density per metre
    float clar, curve, sat, vign, tone;            // grade: local contrast, S curve, saturation, vignette, split tone
    float shadow_len, shadow_dark, ao_r;           // contact shadow reach (m) and darkness, AO radius (m)
    int period;    // frames per A/B state of LARECOMP_VFX_CYCLE (default 60)
    int sched_n;   // LARECOMP_VFX_SCHED="<frame>:<state>,..." (frames after the autoload's T0, LARECOMP_AUTOLOAD_T0=1): the A/B state from that frame on
    long sched_at[64]; int sched_st[64];
} VfxCfg;
static VfxCfg C;

static const char *opt(int i, const char *env) {
    const char *e = getenv(env);
    if (e && *e) return e;
    return i < 10 && g_settings.vfx_opt[i][0] ? g_settings.vfx_opt[i] : NULL;
}
static int optint(const char *s, int dflt) {
    if (!s) return dflt;
    if (!strcmp(s, "off") || !strcmp(s, "no") || !strcmp(s, "false")) return 0;
    if (!strcmp(s, "on") || !strcmp(s, "yes") || !strcmp(s, "true")) return 1;
    if (!strcmp(s, "half")) return 1;
    if (!strcmp(s, "full")) return 2;
    if (!strcmp(s, "contact")) return 1;
    if (!strcmp(s, "rt") || !strcmp(s, "raytrace") || !strcmp(s, "rayquery")) return 2;
    return atoi(s);
}

#define VFX_HEADSET_DEFAULT "off"   // the headset preset quest_vr's look when neither sshd.env nor skyrecomp.ini names one
static void cfg_init(void) {
    if (C.init) return;
    C.init = 1;
    settings_load();
    const char *vis = getenv("LARECOMP_VISUAL");
    if (!vis || !*vis) vis = g_settings.visual;
    {   // the PC remaster default is for the flat window: a headset / stereo preview / stream host keeps the stack off unless a preset was asked for
        extern bool g_visual_explicit;
        const char *e1 = getenv("LARECOMP_SSHD_SBS"), *e2 = getenv("LARECOMP_SSHD_PRESET_ACTIVE"), *e3 = getenv("LARECOMP_SSHD_STREAM"), *e4 = getenv("LARECOMP_SSHD_XR_MODE");
        bool env_visual = getenv("LARECOMP_VISUAL") && *getenv("LARECOMP_VISUAL");
        if (!env_visual && !g_visual_explicit && ((e1 && *e1 && *e1 != '0') || (e2 && *e2) || (e3 && *e3) || (e4 && *e4))) vis = "off";
        if (!env_visual && !g_visual_explicit && e2 && !strcmp(e2, "quest_vr")) vis = VFX_HEADSET_DEFAULT;
    }
    int preset = !strcmp(vis, "balanced") ? 1 : (!strcmp(vis, "max") || !strcmp(vis, "ultra")) ? 2 : !strcmp(vis, "quest") ? 3 : 0;
    C.quality = preset == 2 ? 2 : preset == 3 ? 0 : 1;
    // balanced: AO (half-res), clarity grade, sharpen, contact shadows (~0.7 ms on an RTX 4070 SUPER); max: everything, full-res AO, ray-query
    // shadows where the device has them (else contact), reflections, GI (~3 ms); quest: sharpen + vivid grade (AO, contact shadows and the ray-query
    // shadows are single keys on top: vfx_gtao = half, vfx_shadows = 1 | rt); budget notes in sshd/docs/visual-stack.md
    if (preset >= 1) C.gtao = 1, C.grade = 1, C.sharpen = 1, C.shadows = 1;
    if (preset == 2) C.gtao = 2, C.refl = 0, C.gi = 1, C.shadows = 1, C.rays = 1, C.haze = 1;   // (tuned on screenshots: reflections took pavement for water, the ray-query shadows were stair-stepped: both stay single keys)
    if (preset == 3) C.gtao = 0, C.grade = 2, C.sharpen = 1, C.shadows = 0, C.haze = 1, C.lite = 1;  // quest: what an Adreno 740 can afford, in one pass per eye (docs/remaster.md); AO / contact shadows by key
    const char *s;
    C.gtao = optint(opt(0, "LARECOMP_VFX_GTAO"), C.gtao);
    if ((s = opt(1, "LARECOMP_VFX_GRADE"))) {
        if (!strcmp(s, "off") || !strcmp(s, "0")) C.grade = 0;
        else if (!strcmp(s, "clarity") || !strcmp(s, "1") || !strcmp(s, "on")) C.grade = 1;
        else if (!strcmp(s, "vivid") || !strcmp(s, "2")) C.grade = 2;
        else if (!strcmp(s, "warm") || !strcmp(s, "3")) C.grade = 3;
        else { C.grade = 9; snprintf(C.cube, sizeof C.cube, "%s", s); }
    }
    C.sharpen = optint(opt(2, "LARECOMP_VFX_SHARPEN"), C.sharpen);
    C.rays = optint(opt(8, "LARECOMP_VFX_RAYS"), C.rays);
    C.haze = optint(opt(9, "LARECOMP_VFX_HAZE"), C.haze);
    C.shadows = optint(opt(3, "LARECOMP_VFX_SHADOWS"), C.shadows);
    C.refl = optint(opt(4, "LARECOMP_VFX_REFLECTIONS"), C.refl);
    C.gi = optint(opt(5, "LARECOMP_VFX_GI"), C.gi);
    C.quality = optint(opt(6, "LARECOMP_VFX_QUALITY"), C.quality);
    { const char *e = getenv("LARECOMP_VFX_LITE"); if (e && *e) C.lite = atoi(e); }
    if (C.quality < 0) C.quality = 0;
    if (C.quality > 2) C.quality = 2;
    C.sun[0] = 0.60f, C.sun[1] = 0.53f, C.sun[2] = 0.60f;   // (the game's key light, found by LARECOMP_VFX_LIGHTSCAN in Skyloft)
    if ((s = opt(7, "LARECOMP_VFX_SUN")) && sscanf(s, "%f,%f,%f", &C.sun[0], &C.sun[1], &C.sun[2]) == 3) C.sun_set = 1;
    float sl = sqrtf(C.sun[0] * C.sun[0] + C.sun[1] * C.sun[1] + C.sun[2] * C.sun[2]);
    if (sl < 1e-6f) { C.sun[0] = 0, C.sun[1] = 1, C.sun[2] = 0; sl = 1; }
    for (int i = 0; i < 3; i++) C.sun[i] /= sl;
    C.units = (s = getenv("LARECOMP_VFX_UNITS")) ? (float)atof(s) : 100.0f;
    C.gtao_k = (s = getenv("LARECOMP_VFX_GTAO_K")) ? (float)atof(s) : 1.0f;
    C.gi_k = (s = getenv("LARECOMP_VFX_GI_K")) ? (float)atof(s) : 0.6f;
    C.refl_k = (s = getenv("LARECOMP_VFX_REFL_K")) ? (float)atof(s) : 1.0f;
    C.shadow_k = (s = getenv("LARECOMP_VFX_SHADOW_K")) ? (float)atof(s) : 1.0f;
    C.rays_k = (s = getenv("LARECOMP_VFX_RAYS_K")) ? (float)atof(s) : 1.0f;
    C.haze_k = (s = getenv("LARECOMP_VFX_HAZE_K")) ? (float)atof(s) : 0.30f;
    C.haze_start = (s = getenv("LARECOMP_VFX_HAZE_START")) ? (float)atof(s) : 80.0f;
    C.haze_dens = (s = getenv("LARECOMP_VFX_HAZE_DENS")) ? (float)atof(s) : 0.003f;
    C.clar = (s = getenv("LARECOMP_VFX_CLAR")) ? (float)atof(s) : 0.22f;
    C.curve = (s = getenv("LARECOMP_VFX_CURVE")) ? (float)atof(s) : 0.12f;
    C.sat = (s = getenv("LARECOMP_VFX_SAT")) ? (float)atof(s) : 1.06f;
    C.vign = (s = getenv("LARECOMP_VFX_VIGN")) ? (float)atof(s) : 0.06f;
    C.tone = (s = getenv("LARECOMP_VFX_TONE")) ? (float)atof(s) : 0.35f;
    C.shadow_len = (s = getenv("LARECOMP_VFX_SHADOW_LEN")) ? (float)atof(s) : 1.2f;
    C.shadow_dark = (s = getenv("LARECOMP_VFX_SHADOW_DARK")) ? (float)atof(s) : 0.4f;
    C.ao_r = (s = getenv("LARECOMP_VFX_AO_R")) ? (float)atof(s) : 0.8f;
    if (preset == 3) {   // headset: a stronger vibrance than the PC's (no clarity behind it), no vignette (the image centre is not the eye's axis)
        if (!getenv("LARECOMP_VFX_SAT")) C.sat = 0.16f;
        if (!getenv("LARECOMP_VFX_CURVE")) C.curve = 0.16f;
        if (!getenv("LARECOMP_VFX_TONE")) C.tone = 0.45f;
        if (!getenv("LARECOMP_VFX_HAZE_START")) C.haze_start = 40.0f;   // (the headset look is judged from the ground: the far islands and towers are 40 - 200 m)
        if (!getenv("LARECOMP_VFX_HAZE_K")) C.haze_k = 0.35f;
        C.vign = 0.0f;
    } else if (C.lite && !getenv("LARECOMP_VFX_SAT")) C.sat = 0.14f;
    C.cas = (s = getenv("LARECOMP_VFX_CAS")) ? (float)atof(s) : preset == 3 ? 0.25f : 0.45f;   // (headset: stronger CAS shows the stair steps of 720p edges)
    if (preset == 3 && !getenv("LARECOMP_VFX_CAS")) {   // the compositor already sharpens the eye layer (xr_layer_filter 4 | 8): never sharpen twice
        const char *lf = getenv("LARECOMP_SSHD_XR_LAYER_FILTER");
        if ((lf ? atoi(lf) : g_settings.xr_layer_filter) & 12) C.sharpen = 0;
    }
    C.log = (s = getenv("LARECOMP_VFX_LOG")) ? atoi(s) : 0;
    C.cycle = (s = getenv("LARECOMP_VFX_CYCLE")) ? atoi(s) : 0;
    C.period = (s = getenv("LARECOMP_VFX_PERIOD")) && atoi(s) > 0 ? atoi(s) : 60;
    if ((s = getenv("LARECOMP_VFX_SCHED"))) {
        for (const char *p = s; *p && C.sched_n < 64;) {
            long at = strtol(p, (char **)&p, 10);
            if (*p != ':') break;
            int st = (int)strtol(p + 1, (char **)&p, 10);
            C.sched_at[C.sched_n] = at, C.sched_st[C.sched_n++] = st;
            if (*p == ',') p++; else break;
        }
        if (C.sched_n) C.cycle = 1;
    }
    C.view = (s = getenv("LARECOMP_VFX_VIEW")) ? atoi(s) : 0;
    C.diag = (s = getenv("LARECOMP_VFX_DIAG")) ? atoi(s) : 0;
    C.diag2 = (s = getenv("LARECOMP_VFX_DIAG2")) ? atoi(s) : 0;
    if (preset == 2 && C.shadows == 2 && !getenv("LARECOMP_VFX_SHADOWS") && !g_settings.vfx_opt[3][0]) C.shadows = 2;  // (falls back to contact shadows without hardware / the DLL)
    C.on = C.gtao || C.grade || C.sharpen || C.shadows || C.refl || C.gi || C.rays || C.haze || C.cycle;
    if (C.on || C.diag)
        LOG("[vfx] visual stack: preset %s, gtao %d, grade %d%s%s, sharpen %d, shadows %d, reflections %d, gi %d, rays %d, haze %d, quality %d, sun %.2f %.2f %.2f%s\n",
            preset == 2 ? "max" : preset == 1 ? "balanced" : preset == 3 ? "quest" : "off", C.gtao, C.grade, C.cube[0] ? " " : "", C.cube, C.sharpen, C.shadows, C.refl, C.gi, C.rays, C.haze,
            C.quality, C.sun[0], C.sun[1], C.sun[2], C.sun_set ? " (fixed)" : " (default)");
}
bool vfx_enabled(void) { cfg_init(); return C.on || C.diag; }
// device.c: ask for ray query + acceleration structures at device creation
bool vfx_wants_rt(void) {
    cfg_init();
    const char *e = getenv("LARECOMP_VFX_RT_HW");
    return C.shadows == 2 || (e && atoi(e));
}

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

// ---------------------------------------------------------------------------------------------------------------- camera
static bool approx(float a, float b) { return fabsf(a - b) < 1e-4f; }
static bool unit3(const float *r) { float l = r[0] * r[0] + r[1] * r[1] + r[2] * r[2]; return fabsf(l - 1) < 1e-3f; }
static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static bool is_camera(const float *u, uint64_t size) {
    if (size < 28 * 4) return false;
    if (!(approx(u[12], 0) && approx(u[13], 0) && approx(fabsf(u[14]), 1) && approx(u[15], 0) && fabsf(u[0]) > 0.1f && fabsf(u[5]) > 0.1f)) return false;
    const float *v = u + 16;
    if (!(unit3(v) && unit3(v + 4) && unit3(v + 8) && fabsf(dot3(v, v + 4)) < 1e-3f && fabsf(dot3(v, v + 8)) < 1e-3f && fabsf(dot3(v + 4, v + 8)) < 1e-3f)) return false;
    return true;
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
    // the views seen with the camera projection this present: the world's own view is the one most draws use (hair / sky / model setups differ)
    float views[12][12];
    unsigned vcount[12];
    int nviews;
} cam;
RT_ON_RESET(vfx_forget) { cam.depth = NULL, cam.nviews = 0; }   // (a reboot: the old game's depth texture)
static void cam_note_view(const float *v) {
    for (int i = 0; i < cam.nviews; i++) if (!memcmp(cam.views[i], v, 48)) { cam.vcount[i]++; return; }
    if (cam.nviews < 12) { memcpy(cam.views[cam.nviews], v, 48); cam.vcount[cam.nviews++] = 1; }
}
static uint64_t ran_frame = ~0ull;

// ---------------------------------------------------------------------------------------------------------------- images and pipelines
static VkPipelineLayout lay;
static VkDescriptorSetLayout set_lay;
#define NSH 8
static VkPipeline pipes[NSH][3];  // [shader][0 rgba8, 1 rg16f, 2 rgba16f]
static const char *const sh_name[NSH] = {"ao", "ao_apply", "gi", "refl", "apply", "final", "atmo", "quest"};
enum { SH_AO, SH_AO_APPLY, SH_GI, SH_REFL, SH_APPLY, SH_FINAL, SH_ATMO, SH_QUEST };

static VkPipeline get_pipe(int sh, VkFormat fmt) {
    int k = fmt == VK_FORMAT_R16G16_SFLOAT ? 1 : fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 2 : 0;
    if (pipes[sh][k]) return pipes[sh][k];
    if (!lay) {
        VkDescriptorSetLayoutBinding b[6];
        for (uint32_t i = 0; i < 5; i++) b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        b[5] = (VkDescriptorSetLayoutBinding){5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &set_lay));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_lay};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &lay));
    }
    char nm[48];
    snprintf(nm, sizeof nm, "vfx_%s.frag", sh_name[sh]);
    const char *src = NULL;
    for (size_t i = 0; i < sizeof vfx_shader_table / sizeof *vfx_shader_table; i++) if (!strcmp(vfx_shader_table[i].name, nm)) src = vfx_shader_table[i].src;
    VkShaderModule fs = src ? vk_compile_glsl(src, STAGE_FRAGMENT, nm) : VK_NULL_HANDLE;
    VkShaderModule vs = vk_builtin_shader("post.vert");
    if (!fs || !vs) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = lay};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) { LOG("[vfx] pipeline %s failed\n", nm); return VK_NULL_HANDLE; }
    pipes[sh][k] = p;
    return p;
}

static bool img_alloc(TexBackend *d, uint32_t w, uint32_t h, VkFormat f, bool storage) {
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
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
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
// a view of d, or of `fallback` when d was not allocated (the bound image is unused then: the shader's flags skip it)
static VkImageView cview_or(TexBackend *d, TexBackend *fallback) { return cview(d->image ? d : fallback); }

// ---------------------------------------------------------------------------------------------------------------- ray-traced sun shadows (rust/rtfx_rt)
// The Rust module (ported from the sister project's rust/rtfx_rt, MIT / same terms as the rest of this tree): msvc cdylib `rtfx_rt.dll` next to the
// exe, loaded with LoadLibrary (llvm-mingw cannot link msvc staticlibs). Per frame it turns the depth into a world-space (here: eye-space) vertex grid,
// builds a BLAS + one-instance TLAS over it and traces one ray_query ray per output pixel towards the sun's disc. Any failure leaves contact shadows.
typedef struct { PFN_vkGetInstanceProcAddr gipa; VkInstance inst; VkPhysicalDevice phys; VkDevice dev; uint32_t qfam; } RtDesc;
typedef struct {
    VkCommandBuffer cb; VkImageView depth_view, out_view; uint32_t rw, rh, ow, oh; float c2w[16], sun[4]; uint32_t flags, frame, grid; float bias;
} RtShadowDesc;
static struct {
    int tried; void *ctx;
    void *(*create)(const RtDesc *, char *, uint32_t);
    int (*shadow)(void *, const RtShadowDesc *);
    void (*last_error)(void *, char *, uint32_t);
} rtm;
static bool rt_ready(void) {
    if (rtm.ctx) return true;
    if (rtm.tried) return false;
    rtm.tried = 1;
#ifdef _WIN32
    if (!g_vk_rt_hw) { LOG("[vfx] shadows = 2 but the device has no ray query: contact shadows\n"); return false; }
    char path[520];
    unsigned long n = vfx_GetModuleFileNameA(NULL, path, sizeof path - 16);
    while (n > 0 && path[n - 1] != '\\' && path[n - 1] != '/') n--;
    snprintf(path + n, sizeof path - n, "rtfx_rt.dll");
    void *lib = vfx_LoadLibraryA(path);
    if (!lib) { LOG("[vfx] %s not found: contact shadows\n", path); return false; }
    rtm.create = (void *(*)(const RtDesc *, char *, uint32_t))vfx_GetProcAddress(lib, "rtfx_rt_create");
    rtm.shadow = (int (*)(void *, const RtShadowDesc *))vfx_GetProcAddress(lib, "rtfx_rt_shadow");
    rtm.last_error = (void (*)(void *, char *, uint32_t))vfx_GetProcAddress(lib, "rtfx_rt_last_error");
    uint32_t (*ver)(void) = (uint32_t (*)(void))vfx_GetProcAddress(lib, "rtfx_rt_abi_version");
    if (!rtm.create || !rtm.shadow || !ver || ver() != 1) { LOG("[vfx] rtfx_rt.dll: wrong ABI\n"); return false; }
    RtDesc d = {vkGetInstanceProcAddr, g_vk.inst, g_vk.phys, g_vk.dev, g_vk.qfam};
    char err[256] = "";
    rtm.ctx = rtm.create(&d, err, sizeof err);
    if (!rtm.ctx) { LOG("[vfx] rtfx_rt_create failed: %s\n", err); return false; }
    LOG("[vfx] ray-traced shadows: rtfx_rt.dll loaded, ray query on\n");
    return true;
#else
    return false;
#endif
}

// ---------------------------------------------------------------------------------------------------------------- the effects
typedef struct {
    float iproj[16], proj[16], pproj[16];
    float a[4], b[4], c[4], d[4], e[4], g[4];
    uint32_t f[4], h[4];
    float k[4], m[4], n[4], p[4];
} Ubo;

static bool run_view(VkCommandBuffer cb, int sh, const VkImageView *srcs, const bool *nearest, int n, VkImageView dv, VkFormat fmt, uint32_t dw, uint32_t dh, const Ubo *ub) {
    VkPipeline pipe = get_pipe(sh, fmt);
    if (!pipe || !dv) return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dw, dh}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, "vfx.c:393");
    VkDescriptorSet ds = vk_alloc_set(set_lay);
    VkDescriptorImageInfo ii[5];
    VkWriteDescriptorSet w[6];
    for (int i = 0; i < 5; i++) {
        VkImageView v = i < n && srcs[i] ? srcs[i] : srcs[0];
        bool nn = i < n ? nearest[i] : true;
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(!nn), v, VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
    }
    VkSpan sp = vk_transient_copy(ub, sizeof *ub, 256);
    VkDescriptorBufferInfo bi = {sp.buf, sp.off, sizeof *ub};
    w[5] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 5, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi};
    vkUpdateDescriptorSets(g_vk.dev, 6, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, lay, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dw, (float)dh, 0, 1};
    VkRect2D sc = {{0, 0}, {dw, dh}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    return true;
}
static bool run_pass(VkCommandBuffer cb, int sh, const VkImageView *srcs, const bool *nearest, int n, TexBackend *dst, const Ubo *ub) {
    return run_view(cb, sh, srcs, nearest, n, cview(dst), dst->format, dst->width, dst->height, ub);
}

// src_layer / dst_layer: the layer of a 2-layer (multiview) scene image the copy reads / writes (the scratch images are single-layer: 0)
static void copy_img(VkCommandBuffer cb, TexBackend *src, TexBackend *dst, uint32_t src_layer, uint32_t dst_layer) {
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, src_layer, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, dst_layer, 1},
                      .extent = {dst->width < src->width ? dst->width : src->width, dst->height < src->height ? dst->height : src->height, 1}};
    vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
}

static struct {
    TexBackend s[2], ao, gi[2][2], rf[2][2], lut, dummy, rts[2];
    int rt_fail;
    int lut_n, lut_tried, lut_ok;
    double prevM[2][16];
    uint64_t prev_frame[2];
    uint32_t prev_w[2], prev_h[2];
    bool have_prev[2];
    uint64_t n_run, eye_run[2];  // eye_run: runs of this eye (stereo preview: the two eyes alternate, each keeps its own history ping-pong and noise)
    int fails;
    VkQueryPool qp;
    double ms_acc[10];
    int ms_n;
    int cyc_state, cyc_seen;
    int cyc_orig[7];
    bool ts_ok;
} V;
bool vfx_ab_baseline(void) { return C.cycle && V.cyc_state == 0 && V.cyc_seen; }

#define TS 10
static void ts_read(uint64_t run) {
    if (!V.qp || run < 4) return;
    uint64_t r[TS];
    uint32_t slot = (uint32_t)((run + 1) & 3);
    if (vkGetQueryPoolResults(g_vk.dev, V.qp, slot * TS, TS, sizeof r, r, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    double per = g_vk.props.limits.timestampPeriod * 1e-6;
    double m[8];  // marks: 9 start, 0 after the copy-in, 1 ao, 2 gi, 3 refl, 4 apply (+ rt shadows), 5 atmo, 6 final, 7 after the copy-out
    m[0] = (double)(r[0] - r[9]) * per;
    for (int i = 1; i < 7; i++) m[i] = (double)(r[i] - r[i - 1]) * per;
    m[7] = (double)(r[7] - r[9]) * per;
    if (m[7] < 0 || m[7] > 200) return;
    for (int i = 0; i < 8; i++) V.ms_acc[i] += m[i];
    V.ms_n++;
}
static void ts(VkCommandBuffer cb, int mark) {
    if (V.qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, V.qp, (uint32_t)((V.n_run & 3) * TS + mark));
}

// .cube LUT -> strip image (N*N x N RGBA8, slices along x, red fastest)
static bool load_cube(const char *path, int *n_out, uint8_t **px) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[256];
    int n = 0;
    float *d = NULL;
    int cnt = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "LUT_3D_SIZE", 11)) { n = atoi(line + 11); if (n < 2 || n > 64) break; d = malloc((size_t)n * n * n * 3 * sizeof *d); }
        else if (d && (line[0] == '-' || line[0] == '.' || (line[0] >= '0' && line[0] <= '9'))) {
            float r, g, b;
            if (sscanf(line, "%f %f %f", &r, &g, &b) == 3 && cnt < n * n * n) { d[cnt * 3] = r, d[cnt * 3 + 1] = g, d[cnt * 3 + 2] = b; cnt++; }
        }
    }
    fclose(f);
    if (!d || cnt != n * n * n) { free(d); return false; }
    uint8_t *p = malloc((size_t)n * n * n * 4);
    for (int b = 0; b < n; b++) for (int g = 0; g < n; g++) for (int r = 0; r < n; r++) {
        const float *s = d + ((size_t)r + (size_t)n * (g + (size_t)n * b)) * 3;
        uint8_t *o = p + ((size_t)g * n * n + (size_t)b * n + r) * 4;
        for (int k = 0; k < 3; k++) { float v = s[k] < 0 ? 0 : s[k] > 1 ? 1 : s[k]; o[k] = (uint8_t)lroundf(v * 255.0f); }
        o[3] = 255;
    }
    free(d);
    *n_out = n;
    *px = p;
    return true;
}
static bool lut_prepare(VkCommandBuffer cb) {
    if (V.lut_tried) return V.lut_ok;
    V.lut_tried = 1;
    int n = 0;
    uint8_t *px = NULL;
    if (!load_cube(C.cube, &n, &px)) { LOG("[vfx] cannot read the .cube file %s: no grade\n", C.cube); return false; }
    if (!img_alloc(&V.lut, (uint32_t)(n * n), (uint32_t)n, VK_FORMAT_R8G8B8A8_UNORM, false)) { free(px); return false; }
    VkSpan s = vk_transient_copy(px, (uint64_t)n * n * n * 4, 16);
    VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {(uint32_t)(n * n), (uint32_t)n, 1}};
    vkCmdCopyBufferToImage(cb, s.buf, V.lut.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    free(px);
    V.lut_n = n;
    V.lut_ok = 1;
    LOG("[vfx] grade LUT %s: %d^3\n", C.cube, n);
    return true;
}

static const char *const cyc_name[12] = {"baseline (off)", "gtao", "grade", "sharpen", "contact shadows", "ray-traced shadows", "reflections", "gi", "all",
                                         "view: distance bands", "view: normals", "view: up-facing"};
// Variants: LARECOMP_VFX_VAR<n>="key=value,key=value" (state 20 + n of the schedule) = the configured stack with those keys changed. Keys: gtao grade sharpen
// shadows refl gi quality rays haze gtao_k gi_k refl_k shadow_k rays_k haze_k haze_start haze_dens clar curve sat vign tone sunx suny sunz
static void apply_var(VfxCfg *w, const char *spec) {
    char buf[400];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = tok, *v = eq + 1;
        float f = (float)atof(v);
        if (!strcmp(k, "gtao")) w->gtao = optint(v, 0);
        else if (!strcmp(k, "grade")) { w->grade = !strcmp(v, "off") ? 0 : !strcmp(v, "clarity") ? 1 : !strcmp(v, "vivid") ? 2 : !strcmp(v, "warm") ? 3 : (w->grade ? w->grade : 1); }
        else if (!strcmp(k, "sharpen")) w->sharpen = atoi(v);
        else if (!strcmp(k, "shadows")) w->shadows = optint(v, 0);
        else if (!strcmp(k, "refl")) w->refl = atoi(v);
        else if (!strcmp(k, "gi")) w->gi = atoi(v);
        else if (!strcmp(k, "quality")) w->quality = atoi(v) < 0 ? 0 : atoi(v) > 2 ? 2 : atoi(v);
        else if (!strcmp(k, "rays")) w->rays = atoi(v);
        else if (!strcmp(k, "haze")) w->haze = atoi(v);
        else if (!strcmp(k, "gtao_k")) w->gtao_k = f;
        else if (!strcmp(k, "gi_k")) w->gi_k = f;
        else if (!strcmp(k, "refl_k")) w->refl_k = f;
        else if (!strcmp(k, "shadow_k")) w->shadow_k = f;
        else if (!strcmp(k, "rays_k")) w->rays_k = f;
        else if (!strcmp(k, "haze_k")) w->haze_k = f;
        else if (!strcmp(k, "haze_start")) w->haze_start = f;
        else if (!strcmp(k, "haze_dens")) w->haze_dens = f;
        else if (!strcmp(k, "clar")) w->clar = f;
        else if (!strcmp(k, "curve")) w->curve = f;
        else if (!strcmp(k, "sat")) w->sat = f;
        else if (!strcmp(k, "vign")) w->vign = f;
        else if (!strcmp(k, "tone")) w->tone = f;
        else if (!strcmp(k, "cas")) w->cas = f;
        else if (!strcmp(k, "lite")) w->lite = atoi(v);
        else if (!strcmp(k, "shadow_len")) w->shadow_len = f;
        else if (!strcmp(k, "shadow_dark")) w->shadow_dark = f;
        else if (!strcmp(k, "ao_r")) w->ao_r = f;
        else if (!strcmp(k, "sunx")) w->sun[0] = f;
        else if (!strcmp(k, "suny")) w->sun[1] = f;
        else if (!strcmp(k, "sunz")) w->sun[2] = f;
    }
    float sl = sqrtf(w->sun[0] * w->sun[0] + w->sun[1] * w->sun[1] + w->sun[2] * w->sun[2]);
    if (sl > 1e-6f) for (int i = 0; i < 3; i++) w->sun[i] /= sl;
}
// LARECOMP_VFX_CYCLE=<frame>: from that present, `period` frames per state: baseline, each enabled effect alone, all, three debug views.
// LARECOMP_VFX_SCHED="<frame>:<state>,...": explicit states, frames counted from the autoload's T0 (docs/autoload.md). State numbers: 0 baseline, 1..8 as the
// cycle (1 gtao 2 grade 3 sharpen 4 contact 5 rt shadows 6 refl 7 gi 8 all), 9 / 10 / 11 debug views, 12 rays, 13 haze, 14 rays + haze, 20 + n variant n.
// W gets the config of the state (the global C otherwise); false: nothing runs this frame.
extern bool autoload_script_frame(uint64_t *frame);
static bool cycle_step(uint64_t now, VfxCfg *W) {
    long t = (long)now - C.cycle;
    int idx;
    if (C.sched_n) {
        uint64_t rel = now;
        if (!autoload_script_frame(&rel)) return false;
        idx = 0;
        for (int i = 0; i < C.sched_n; i++) if ((long)rel >= C.sched_at[i]) idx = C.sched_st[i];
        t = 0;
    } else {
        if (t < 0) return false;
        idx = (int)((t / C.period) % 15);
        if (idx > 11) idx = 12 + (idx - 12);   // 12, 13, 14
    }
    static int cyc_started;
    const char *nm = idx < 12 ? cyc_name[idx] : idx == 12 ? "rays" : idx == 13 ? "haze" : idx == 14 ? "rays + haze" : "variant";
    if (idx != V.cyc_state || !cyc_started) {
        cyc_started = 1;
        V.cyc_seen = 1;
        if (V.ms_n)
            LOG("[vfx] cycle state %d ended: GPU ms/frame: copy-in %.3f ao %.3f gi %.3f refl %.3f apply %.3f atmo %.3f final %.3f total %.3f (%d samples)\n", V.cyc_state,
                V.ms_acc[0] / V.ms_n, V.ms_acc[1] / V.ms_n, V.ms_acc[2] / V.ms_n, V.ms_acc[3] / V.ms_n, V.ms_acc[4] / V.ms_n,
                V.ms_acc[5] / V.ms_n, V.ms_acc[6] / V.ms_n, V.ms_acc[7] / V.ms_n, V.ms_n);
        memset(V.ms_acc, 0, sizeof V.ms_acc), V.ms_n = 0;
        V.cyc_state = idx;
        LOG("[vfx] cycle: present %llu -> state %d (%s)\n", (unsigned long long)now, idx, nm);
    }
    VfxCfg z = C;
    z.gtao = z.grade = z.sharpen = z.shadows = z.refl = z.gi = z.rays = z.haze = 0;
    z.view = 0;
    switch (idx) {
    case 0: *W = z; return false;
    case 1: z.gtao = C.gtao; break;
    case 2: z.grade = C.grade; break;
    case 3: z.sharpen = C.sharpen; break;
    case 4: z.shadows = C.shadows ? 1 : 0; break;
    case 5: z.shadows = C.shadows == 2 ? 2 : 0; break;
    case 6: z.refl = C.refl; break;
    case 7: z.gi = C.gi; break;
    case 8: z = C; break;
    case 12: z.rays = C.rays; break;
    case 13: z.haze = C.haze; break;
    case 14: z.rays = C.rays, z.haze = C.haze; break;
    case 9: case 10: case 11: z.shadows = 1; z.view = idx - 5; break;   // 9: view 4, 10: view 5, 11: view 6
    default:
        if (idx >= 20) {
            z = C;
            char nmv[24]; snprintf(nmv, sizeof nmv, "LARECOMP_VFX_VAR%d", idx - 20);
            const char *sp = getenv(nmv);
            if (sp) apply_var(&z, sp);
        }
        break;
    }
    *W = z;
    return z.gtao || z.grade || z.sharpen || z.shadows || z.refl || z.gi || z.rays || z.haze;
}

static bool fmt_ok(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}
static VkFormat unorm_of(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f; }

// Runs the enabled effects over the scene colour `color` using the scene depth `depth`; true when the colour image was rewritten.
// Multiview (a 2-layer scene image): called once per layer with layer = the eye (0 / 1); the scratch images stay single-layer (copied in from / out to that
// layer), the per-eye history is indexed by the layer, the eye camera is that eye's P * E. layer < 0: a mono image (alternate-frame eyes: the eye drawn now).
static bool vfx_run(NvnTexture *color, NvnTexture *depth, uint64_t now, int layer) {
    static const VkComponentMapping id = {0};
    VfxCfg W = C;
    if (C.cycle) {
        if (!cycle_step(now, &W)) return false;
        if (!W.view) W.view = C.view;
    }
    int gtao = W.gtao, grade = W.grade, sharpen = W.sharpen, shadows = W.shadows, refl = W.refl, gi = W.gi, view = W.view, rays = W.rays, haze = W.haze;
    if (!gtao && !grade && !sharpen && !shadows && !refl && !gi && !rays && !haze) return false;
    TexBackend *cb_ = vk_tex(color, true), *db = vk_tex(depth, true);
    if (!cb_ || !db || !cb_->image || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return false;
    if (!fmt_ok(cb_->format) || cb_->samples != 1 || db->samples != 1) {
        static int once;
        if (!once++) LOG("[vfx] scene colour format %d / samples %u not supported: skipped\n", (int)cb_->format, cb_->samples);
        return false;
    }
    uint32_t rw = cb_->width, rh = cb_->height;
    int eye = vk_stereo_eye();
    int es = layer >= 0 ? layer : (eye > 0 ? 1 : 0);
    uint32_t lyr = layer > 0 ? 1u : 0u;
    // ---- camera
    double P[16], E[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, Vx[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, Pe[16], Ve[16], iPe[16], iVe[16], Mw[16];
    for (int i = 0; i < 16; i++) P[i] = cam.P[i];
    for (int i = 0; i < 12; i++) Vx[i] = cam.V[i];
    float ef[16];
    if (layer >= 0 ? xr_eye_current_eye(layer, ef) : xr_eye_current(ef)) { for (int i = 0; i < 16; i++) E[i] = ef[i]; xr_eye_fit_proj(es, P); }   // (+ the headset eye's off-axis fit)
    m_mul(P, E, Pe);
    m_mul(E, Vx, Ve);
    m_mul(Pe, Vx, Mw);  // (P*E) * V = world -> clip
    if (!m_inv(Pe, iPe) || !m_inv(Ve, iVe)) return false;
    Ubo ub;
    memset(&ub, 0, sizeof ub);
    m_to_cols(iPe, ub.iproj);
    m_to_cols(Pe, ub.proj);
    // history (the same eye's previous frame)
    bool hist = V.have_prev[es] && now >= V.prev_frame[es] && now <= V.prev_frame[es] + 4 && V.prev_w[es] == rw && V.prev_h[es] == rh;
    double pp[16];
    if (hist) {
        // prev clip = prevM * world; world = inv(Ve) * eye  =>  pproj = prevM * inv(Ve); reject a jump of the camera
        m_mul(V.prevM[es], iVe, pp);
        double cur_c[3] = {-(Ve[0] * Ve[3] + Ve[4] * Ve[7] + Ve[8] * Ve[11]), 0, 0};
        (void)cur_c;
        m_to_cols(pp, ub.pproj);
    }
    // directions in eye space (the rotation of Ve)
    float sun_e[3], up_e[3];
    for (int r = 0; r < 3; r++) {
        sun_e[r] = (float)(Ve[r * 4] * W.sun[0] + Ve[r * 4 + 1] * W.sun[1] + Ve[r * 4 + 2] * W.sun[2]);
        up_e[r] = (float)Ve[r * 4 + 1];
    }
    float U = W.units;
    static const int gi_steps[3] = {8, 12, 18};
    static const float gi_radius[3] = {2.0f, 3.0f, 4.5f};
    static const uint32_t ao_slices[3] = {2, 3, 4}, ao_steps[3] = {6, 8, 10};
    uint32_t div = 2, tw = (rw + 1) / 2, th = (rh + 1) / 2;
    // flag 1: image row 0 is the screen's bottom (lower-left window origin: the present flips it); LARECOMP_VFX_FLIPY=1 inverts the guess
    static int flipy = -1, zminus;
    if (flipy < 0) { const char *e = getenv("LARECOMP_VFX_FLIPY"); zminus = getenv("LARECOMP_VFX_ZMINUS") != NULL; flipy = e && atoi(e) != 0; }
    uint32_t flags = ((nvn_window_origin() == 0) != (flipy != 0) ? 1u : 0u) | (zminus ? 2u : 0u) | 4u;
    (void)div;
    ub.a[0] = (float)rw, ub.a[1] = (float)rh, ub.a[2] = (float)tw, ub.a[3] = (float)th;
    ub.b[0] = sun_e[0], ub.b[1] = sun_e[1], ub.b[2] = sun_e[2], ub.b[3] = shadows ? 0.85f * W.shadow_k : 0.0f;
    ub.c[0] = gi ? 0.35f * W.gi_k : 0.0f, ub.c[1] = refl ? W.refl_k : 0.0f, ub.c[2] = gi_radius[W.quality] * U, ub.c[3] = 1.0f;
    ub.d[0] = up_e[0], ub.d[1] = up_e[1], ub.d[2] = up_e[2], ub.d[3] = U;
    ub.e[0] = W.ao_r * U, ub.e[1] = 1.0f * W.gtao_k, ub.e[2] = 1.3f, ub.e[3] = 20.0f * U;
    ub.g[0] = sharpen ? W.cas : 0.0f, ub.g[1] = grade ? 0.85f : 0.0f, ub.g[3] = 60.0f * U;
    ub.f[0] = flags, ub.f[1] = (uint32_t)V.eye_run[es], ub.f[2] = (uint32_t)gi_steps[W.quality], ub.f[3] = (uint32_t)view | (hist ? 256u : 0u);
    ub.h[0] = ao_slices[W.quality], ub.h[1] = ao_steps[W.quality], ub.h[2] = (uint32_t)grade;
    ub.p[0] = W.shadow_len, ub.p[1] = W.shadow_dark;
    ub.k[0] = W.clar, ub.k[1] = W.curve, ub.k[2] = W.sat, ub.k[3] = W.vign;
    {   // the sun's screen position (a direction: w = 0), for the god rays
        float se[4] = {sun_e[0], sun_e[1], sun_e[2], 0.0f};
        double cx = 0, cy = 0, cw = 0;
        for (int c = 0; c < 4; c++) { cx += Pe[0 * 4 + c] * se[c]; cy += Pe[1 * 4 + c] * se[c]; cw += Pe[3 * 4 + c] * se[c]; }
        float su = 0.5f, sv = 0.5f;
        if (cw > 1e-6) {
            float nx = (float)(cx / cw), ny = (float)(cy / cw);
            if (flags & 1u) su = 0.5f * nx + 0.5f, sv = 0.5f * ny + 0.5f; else su = 0.5f * nx + 0.5f, sv = 0.5f - 0.5f * ny;
        }
        ub.m[0] = su, ub.m[1] = sv, ub.m[2] = rays ? 0.5f * W.rays_k : 0.0f, ub.m[3] = haze ? W.haze_k : 0.0f;
        ub.n[0] = W.haze_start * U, ub.n[1] = W.haze_dens / U, ub.n[2] = 0.6f, ub.n[3] = W.tone;
    }

    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkFormat sf = unorm_of(cb_->format);
    bool lite = W.lite && !refl && !gi && !rays && !view && shadows != 2 && gtao != 2 && grade != 9 && cb_->format == sf;
    if (!img_alloc(&V.s[0], rw, rh, sf, false) || (!lite && !img_alloc(&V.s[1], rw, rh, sf, false))) return false;
    if (gtao && !img_alloc(&V.ao, gtao == 2 ? rw : tw, gtao == 2 ? rh : th, VK_FORMAT_R16G16_SFLOAT, false)) return false;
    int gi_cur = (int)(V.eye_run[es] & 1);
    if (gi || refl) {
        for (int p = 0; p < 2; p++)
            if (!img_alloc(&V.gi[es][p], tw, th, VK_FORMAT_R16G16B16A16_SFLOAT, false) || !img_alloc(&V.rf[es][p], tw, th, VK_FORMAT_R16G16B16A16_SFLOAT, false)) return false;
    }
    if (grade == 9) { if (!lut_prepare(cb)) { grade = 0; ub.g[1] = 0; } else ub.g[2] = (float)V.lut_n; }
    if (!V.qp && !V.ts_ok && (C.log || C.cycle)) {   // (timestamps only when someone reads them: they are not free on a tile GPU)
        V.ts_ok = true;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4 * TS};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &V.qp) != VK_SUCCESS) V.qp = VK_NULL_HANDLE;
    }
    ts_read(V.n_run);
    if (V.qp) vkCmdResetQueryPool(cb, V.qp, (uint32_t)((V.n_run & 3) * TS), TS);
    VkImageView dv = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, lyr, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (!dv) return false;
    ts(cb, 9);
    copy_img(cb, cb_, &V.s[0], lyr, 0);
    int cur = 0;
    ts(cb, 0);
    const bool nn5[5] = {true, false, false, false, false};
    bool ok = true;
    if (lite) {   // headset: AO trace (half-res, when asked), then ONE pass from the copy straight into the scene layer
        if (gtao) {
            ub.a[2] = (float)V.ao.width, ub.a[3] = (float)V.ao.height;
            VkImageView s[5] = {dv};
            ok = run_pass(cb, SH_AO, s, nn5, 1, &V.ao, &ub);
        }
        ts(cb, 1); ts(cb, 2); ts(cb, 3); ts(cb, 4); ts(cb, 5);
        ub.h[0] = gtao ? 1u : 0u;
        VkImageView s[5] = {dv, cview(&V.s[0]), gtao ? cview(&V.ao) : cview(&V.s[0])};
        const bool nq[5] = {true, true, true, false, false};
        VkImageView out = vk_image_view(cb_, VK_IMAGE_VIEW_TYPE_2D, sf, 0, 1, lyr, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        ok = ok && run_view(cb, SH_QUEST, s, nq, 3, out, sf, rw, rh, &ub);
        ts(cb, 6);
        vk_full_barrier(cb);
        ts(cb, 7);
        ts(cb, 8);
        if (!ok) { V.fails++; LOG("[vfx] the headset pass failed (%d)\n", V.fails); copy_img(cb, &V.s[0], cb_, 0, lyr); }
        goto done;
    }
    // ---- GTAO
    if (gtao) {
        ub.a[2] = (float)V.ao.width, ub.a[3] = (float)V.ao.height;
        VkImageView s[5] = {dv};
        ok = run_pass(cb, SH_AO, s, nn5, 1, &V.ao, &ub);
        if (ok) {
            VkImageView s2[5] = {dv, cview(&V.s[cur]), cview(&V.ao)};
            const bool n2[5] = {true, false, true, false, false};
            ub.a[2] = (float)V.ao.width, ub.a[3] = (float)V.ao.height;
            ok = run_pass(cb, SH_AO_APPLY, s2, n2, 3, &V.s[cur ^ 1], &ub);
            ub.a[2] = (float)tw, ub.a[3] = (float)th;
            cur ^= 1;
        }
    }
    ts(cb, 1);
    // ---- GI / reflection traces (read the picture after the AO)
    if (ok && (gi || refl)) {
        VkImageView cv = cview(&V.s[cur]);
        if (gi) {
            VkImageView s[5] = {dv, cv, cview(&V.gi[es][gi_cur ^ 1])};
            ok = run_pass(cb, SH_GI, s, nn5, 3, &V.gi[es][gi_cur], &ub);
        }
        ts(cb, 2);
        if (ok && refl) {
            VkImageView s[5] = {dv, cv, cview(&V.gi[es][gi_cur]), cview(&V.rf[es][gi_cur ^ 1])};
            ok = run_pass(cb, SH_REFL, s, nn5, 4, &V.rf[es][gi_cur], &ub);
        }
    } else ts(cb, 2);
    ts(cb, 3);
    if (ok && shadows == 2 && V.rt_fail < 4 && rt_ready() && img_alloc(&V.rts[es], tw, th, VK_FORMAT_R16_SFLOAT, true)) {
        RtShadowDesc sd = {.cb = cb, .depth_view = dv, .out_view = cview(&V.rts[es]), .rw = rw, .rh = rh, .ow = tw, .oh = th,
                           .flags = (flags & 6u) | ((flags & 1u) ? 0u : 1u), .frame = (uint32_t)V.n_run, .grid = W.quality == 0 ? 8u : W.quality == 1 ? 6u : 4u, .bias = 2.4f};
        memcpy(sd.c2w, ub.iproj, sizeof sd.c2w);
        sd.sun[0] = sun_e[0], sd.sun[1] = sun_e[1], sd.sun[2] = sun_e[2], sd.sun[3] = 0.012f;
        if (sd.out_view && rtm.shadow(rtm.ctx, &sd) == 0) ub.f[3] |= 512u;
        else { char er[200] = ""; rtm.last_error(rtm.ctx, er, sizeof er); LOG("[vfx] ray-traced shadows failed: %s\n", er); V.rt_fail++; }
    }
    // ---- apply: contact shadows + GI + reflections
    if (ok && (shadows || gi || refl)) {
        TexBackend *sc_ = &V.s[cur];
        VkImageView s[5] = {dv, cview(sc_), cview_or(&V.gi[es][gi_cur], sc_), cview_or(&V.rf[es][gi_cur], sc_), (ub.f[3] & 512u) ? cview_or(&V.rts[es], sc_) : cview(sc_)};
        ok = run_pass(cb, SH_APPLY, s, nn5, 5, &V.s[cur ^ 1], &ub);
        cur ^= 1;
    }
    ts(cb, 4);
    // ---- atmosphere: haze + god rays
    if (ok && (rays || haze)) {
        VkImageView s[5] = {dv, cview(&V.s[cur])};
        ok = run_pass(cb, SH_ATMO, s, nn5, 2, &V.s[cur ^ 1], &ub);
        cur ^= 1;
    }
    ts(cb, 5);
    // ---- final: sharpen + grade
    if (ok && (sharpen || grade)) {
        VkImageView s[5] = {dv, cview(&V.s[cur]), cview(&V.s[cur]), grade == 9 ? cview_or(&V.lut, &V.s[cur]) : cview(&V.s[cur])};
        ok = run_pass(cb, SH_FINAL, s, nn5, 4, &V.s[cur ^ 1], &ub);
        cur ^= 1;
    }
    ts(cb, 6);
    if (!ok) { V.fails++; LOG("[vfx] a pass failed (%d)\n", V.fails); }
    copy_img(cb, &V.s[cur], cb_, 0, lyr);
    ts(cb, 7);
    ts(cb, 8);
done:
    memcpy(V.prevM[es], Mw, sizeof Mw);
    V.prev_frame[es] = now, V.prev_w[es] = rw, V.prev_h[es] = rh, V.have_prev[es] = true;
    V.n_run++, V.eye_run[es]++;
    if (C.log && !C.cycle && V.ms_n >= 600) {
        double n = V.ms_n;
        LOG("[vfx] run %llu: GPU ms/frame: ao %.3f gi %.3f refl %.3f apply %.3f atmo %.3f final %.3f total(with copies) %.3f (%ux%u, q%d)\n", (unsigned long long)V.n_run, V.ms_acc[1] / n,
            V.ms_acc[2] / n, V.ms_acc[3] / n, V.ms_acc[4] / n, V.ms_acc[5] / n, V.ms_acc[6] / n, V.ms_acc[7] / n, rw, rh, W.quality);
        memset(V.ms_acc, 0, sizeof V.ms_acc), V.ms_n = 0;
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------- diagnostics
static bool diag_at(uint64_t now) { return C.diag && (now == (uint64_t)C.diag || (C.diag2 && now == (uint64_t)C.diag2)); }
static void diag_depth(NvnTexture *depth, NvnTexture *color) {
    TexBackend *db = vk_tex(depth, true);
    if (!db || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    vk_end_pass();
    uint32_t w = db->width, h = db->height;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, db->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *f = (const float *)out.ptr;
    float lo = 1e30f, hi = -1e30f;
    uint64_t zero = 0;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) { float v = f[i]; if (v < lo) lo = v; if (v > hi) hi = v; if (v == 0.0f) zero++; }
    LOG("[vfx-diag] depth %ux%u format %d: min %g max %g, %llu exact zeros (%.1f%%)\n", w, h, (int)db->format, lo, hi, (unsigned long long)zero, 100.0 * zero / ((double)w * h));
    {   // the depth as a picture: grey = sqrt(d / max), exact zeros red
        uint8_t *px = malloc((size_t)w * h * 4);
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
            float v = f[i];
            uint8_t g = (uint8_t)(255.0f * sqrtf(v > 0 && hi > 0 ? v / hi : 0.0f));
            px[i * 4] = v == 0.0f ? 255 : g, px[i * 4 + 1] = v == 0.0f ? 0 : g, px[i * 4 + 2] = v == 0.0f ? 0 : g, px[i * 4 + 3] = 255;
        }
        char path[96];
        snprintf(path, sizeof path, "build/vfx_depth_%llu.png", (unsigned long long)renderer_present_count());
        vk_save_png(path, px, w, h);
        free(px);
    }
    for (int ry = 0; ry < 7; ry++) {
        char line[256]; int o = 0;
        uint32_t y = ry == 6 ? h - 1 : (uint32_t)((uint64_t)h * ry / 6);
        for (int rx = 0; rx < 7; rx++) o += snprintf(line + o, sizeof line - o, " %10.6g", f[(uint64_t)y * w + (rx == 6 ? w - 1 : (uint32_t)((uint64_t)w * rx / 6))]);
        LOG("[vfx-diag] depth row y=%4u:%s\n", y, line);
    }
    (void)color;
}

static void diag_note(NvnTexture *color, NvnTexture *depth, const float *u0, uint64_t size, bool cam_, bool ortho, uint64_t fs) {
    static NvnTexture *lc, *ld;
    static uint64_t lf = ~0ull; static int lcam = -1, lort = -1, nd;
    uint64_t now = renderer_present_count();
    if (!diag_at(now)) return;
    if (now != lf) { lf = now; nd = 0; lc = ld = NULL; lcam = lort = -1; LOG("[vfx-diag] ===== frame %llu (stereo eye %d) =====\n", (unsigned long long)now, vk_stereo_eye()); }
    nd++;
    if (color != lc || depth != ld || (int)cam_ != lcam || (int)ortho != lort) {
        lc = color; ld = depth; lcam = cam_; lort = ortho;
        TexBackend *cb = color ? vk_tex(color, true) : NULL, *db = depth ? vk_tex(depth, true) : NULL;
        LOG("[vfx-diag] draw #%d: color %p %ux%u (tex %ux%u) fmt %#x vk %d, depth %p %ux%u fmt %#x vk %d, camera %d, ortho %d, fs %016llx, cbuf0 size %llu\n", nd,
            (void *)color, cb ? cb->width : 0, cb ? cb->height : 0, color ? color->width : 0, color ? color->height : 0, color ? color->format : 0, cb ? (int)cb->format : 0,
            (void *)depth, db ? db->width : 0, db ? db->height : 0, depth ? depth->format : 0, db ? (int)db->format : 0, cam_, ortho, (unsigned long long)fs, (unsigned long long)size);
        if (cam_ || ortho) {
            LOG("[vfx-diag]   cbuf0:");
            for (int i = 0; i < 32 && (uint64_t)i * 4 < size; i++) LOG(" %.4f", u0[i]);
            LOG("\n");
        }
    }
}


// ---------------------------------------------------------------------------------------------------------------- light finder (research)
// LARECOMP_VFX_LIGHTSCAN=<present>[,<present>...]: at those presents every draw's constant buffers are scanned for unit 3-vectors (a light direction). Each is
// counted twice: as given (a world-space light) and rotated by the world camera's view (an eye-space light, turned back into the world). The most frequent
// ones with y > 0.2 are logged ("[lightscan]"); a real sun shows up with the same world vector in presents with different camera yaw.
typedef struct { int16_t k[3]; uint8_t mode; uint32_t n; } LsEnt;
static LsEnt ls_tab[512];
static int ls_n;
static void ls_add(const float *v, int mode) {
    if (fabsf(v[1]) > 0.97f && 0) return;
    int16_t k[3] = {(int16_t)lroundf(v[0] * 40), (int16_t)lroundf(v[1] * 40), (int16_t)lroundf(v[2] * 40)};
    int ax = (abs(k[0]) >= 39) + (abs(k[1]) >= 39) + (abs(k[2]) >= 39);
    if (ax) return;   // axis-aligned vectors are bases, not lights
    for (int i = 0; i < ls_n; i++) if (ls_tab[i].mode == mode && !memcmp(ls_tab[i].k, k, 6)) { ls_tab[i].n++; return; }
    if (ls_n < 512) { memcpy(ls_tab[ls_n].k, k, 6); ls_tab[ls_n].mode = (uint8_t)mode; ls_tab[ls_n].n = 1; ls_n++; }
}
void vfx_lightscan(const uint64_t *ub, uint64_t fs_hash) {
    static const char *env; static int init;
    if (!init) { init = 1; env = getenv("LARECOMP_VFX_LIGHTSCAN"); }
    if (!env) return;
    uint64_t now = renderer_present_count();
    bool hit = false;
    for (const char *p = env; *p;) { long at = strtol(p, (char **)&p, 10); if (at == (long)now) hit = true; if (*p == ',') p++; else break; }
    static uint64_t last_hit;
    if (!hit) {
        if (ls_n && last_hit) {   // the present is over: report
            for (int pass = 0; pass < 2; pass++) {
                for (int rep = 0; rep < 8; rep++) {
                    int best = -1; uint32_t bn = 2;
                    for (int i = 0; i < ls_n; i++) if (ls_tab[i].mode == pass && ls_tab[i].n > bn && ls_tab[i].k[1] > 8) { bn = ls_tab[i].n; best = i; }
                    if (best < 0) break;
                    LOG("[lightscan] present %llu %s-space candidate: (%.3f, %.3f, %.3f) world, %u draws\n", (unsigned long long)last_hit, pass ? "eye" : "world",
                        ls_tab[best].k[0] / 40.0, ls_tab[best].k[1] / 40.0, ls_tab[best].k[2] / 40.0, ls_tab[best].n);
                    ls_tab[best].n = 0;
                }
            }
            ls_n = 0;
        }
        return;
    }
    last_hit = now;
    (void)fs_hash;
    const float *R = cam.V;   // 3 rows of 4: eye = R * world + t
    for (int st = 0; st < 6; st++)
        for (int i = 0; i < 18; i++) {
            uint64_t addr = ub[(st * 18 + i) * 2], size = ub[(st * 18 + i) * 2 + 1];
            if (!addr || size < 16 || size > 8192) continue;
            const float *f = (const float *)(uintptr_t)addr;
            for (uint64_t o = 0; o + 4 <= size / 4; o += 4) {
                float l = f[o] * f[o] + f[o + 1] * f[o + 1] + f[o + 2] * f[o + 2];
                if (!(fabsf(l - 1.0f) < 2e-3f)) continue;
                ls_add(f + o, 0);
                float w[3];
                for (int j = 0; j < 3; j++) w[j] = R[0 + j] * f[o] + R[4 + j] * f[o + 1] + R[8 + j] * f[o + 2];
                ls_add(w, 1);
            }
        }
}

// ---------------------------------------------------------------------------------------------------------------- the hook
// Called by exec.c draw_ for every draw before its render pass is begun. color / depth: the draw's first colour target and depth target.
void vfx_draw(NvnTexture *color, NvnTexture *depth, const void *u0, uint64_t u0size, uint64_t fs_hash) {
    cfg_init();
    if (!C.on && !C.diag) return;
    const float *u = (const float *)u0;
    if (!u || u0size < 64) { if (C.diag) diag_note(color, depth, u, u0size, false, false, fs_hash); return; }
    uint64_t now = renderer_present_count();
    bool is_cam = is_camera(u, u0size), ortho = !is_cam && is_ortho(u, u0size);
    if (C.diag) diag_note(color, depth, u, u0size, is_cam, ortho, fs_hash);
    if (is_cam && depth && color) {
        // the biggest perspective target of this present is the scene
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
    if (diag_at(now)) {
        diag_depth(cam.depth, color);
        char path[96];
        snprintf(path, sizeof path, "build/vfx_scene_%llu.png", (unsigned long long)now);
        renderer_save_texture_tex(cbk, path);
        LOG("[vfx-diag] trigger at this draw (first HUD ortho after the camera): scene colour saved to %s\n", path);
        LOG("[vfx-diag] camera P %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f\n", cam.P[0], cam.P[1], cam.P[2], cam.P[3], cam.P[4], cam.P[5],
            cam.P[6], cam.P[7], cam.P[8], cam.P[9], cam.P[10], cam.P[11], cam.P[12], cam.P[13], cam.P[14], cam.P[15]);
        LOG("[vfx-diag] camera V %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f; depth mode %u, window origin %u\n", cam.V[0], cam.V[1], cam.V[2], cam.V[3], cam.V[4], cam.V[5],
            cam.V[6], cam.V[7], cam.V[8], cam.V[9], cam.V[10], cam.V[11], nvn_depth_mode(), nvn_window_origin());
    }
    if (C.on) {
        static int fails_logged;
        if (V.fails < 8) {
            bool ok;
            if (g_mv_stereo && cbk->stereo && dbk->stereo && xr_eye_active()) {   // multiview: both layers of the one scene image, each its own camera / history
                static int said;
                if (!said++) LOG("[vfx] multiview: every effect runs once per layer (scratch images single-layer, history per eye, each eye's own P * E)\n");
                ok = vfx_run(color, cam.depth, now, 0);
                ok = vfx_run(color, cam.depth, now, 1) || ok;
            } else {
                if (cbk->stereo && !g_mv_stereo) {   // (a 2-layer image without the stereo drive: both layers are the same picture, the left one is processed)
                    static int said2;
                    if (!said2++) LOG("[vfx] multiview targets without stereo drive: effects on layer 0 only (both layers identical)\n");
                }
                ok = vfx_run(color, cam.depth, now, -1);
            }
            if (!ok && V.fails >= 8 && !fails_logged++) LOG("[vfx] too many failures: off\n");
        }
    }
}
