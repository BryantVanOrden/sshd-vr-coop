// sshd-quest: the motion vector and depth images of Application SpaceWarp (Quest; runtime/xr/xr.c xr_sw_*; sshd/docs/quest-spacewarp.md). Included by exec.c.
//
// Once per stereo (multiview) game frame, at present (device.c vk_frame_end -> vk_appsw_frame), ONE low-resolution multiview pass draws both eyes' layers of the
// runtime's motion vector swapchain (RGBA16F: current NDC - previous NDC, xyz; x right, y UP) and depth swapchain:
//   1. a full-screen triangle: every pixel takes the scene depth and the vector the camera alone gives it (this frame's P'e * V against the last frame's,
//      P'e = the eye's own projection as the game's draws got it from CBMV, so head movement, the game camera's travel and the eye offsets are all in it). Exact for
//      everything that does not move by itself.
//   2. the frame's MOVING opaque draws again (Link, the partner, enemies, NPCs, the sword, carried things, the first-person hands): each with its own vertex program
//      in the "motion" variant (maxwell ShaderKey.motion: the program runs twice, first with LAST frame's constant buffers: the bone palette, the model-view
//      matrix, last frame's eye projections), so the two clip positions of every vertex leave as varyings; the fragment stage writes their difference where the
//      fragment IS the visible surface (its depth equals the scene depth: no depth attachment test, so cut-out textures, occluders and back faces sort themselves out).
// Which draws move: every opaque main-camera draw of the multiview scene pass is recorded (its vertex constant buffers snapshotted: cb3, cb4, cb6); at the end of
// the frame a draw whose model -> world matrix (rigid: cb3 rows 4..6; skinned: palette entries) equals last frame's is static and costs nothing more.
// A draw is matched with its last-frame self by (vertex program, vertex buffer, index range, count) and its order among equals.
// Blended draws (particles, water, glass) and the HUD are never recorded: they keep the camera vector of what is behind them.
#ifdef SKY_XR
#include <sys/stat.h>
#include "../../xr/xr.h"
extern int g_mv_right_layer;
float xr_fp_near_units(void);

#define MO_MAXREC 6000
#define MO_ARENA (12u << 20)
#define MO_TAB 16384
#define MO_NBI 24
typedef struct {
    uint64_t key;
    NvnProgram *np;
    ShaderKey vkey, fkey;
    // vertex input (as the draw's PipeKey)
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32], attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t topo_class, restart, indexed, isz;
    uint8_t expand, mode, itype;   // a topology Vulkan does not have (quads, ...): the indices are made again at the pass (expand_indices)
    VkPrimitiveTopology topo;
    uint64_t vaddr[16], vsize[16], vneed[16];
    uint64_t iaddr;
    uint32_t count, first, inst, base_inst;
    int32_t base_vertex;
    float vp[6];
    // the main draw's vertex set
    VkDescriptorBufferInfo bi[MO_NBI];
    uint8_t bind[MO_NBI];
    VkDescriptorType btype[MO_NBI];
    int nbi;
    // snapshots (offset into the frame's arena, bytes): cb3, cb4, cb6
    uint32_t snap_off[3], snap_size[3];
    bool skinned;
} MoRec;
typedef struct { MoRec *rec; int nrec; uint8_t *arena; uint32_t used; uint64_t tkey[MO_TAB]; int32_t tidx[MO_TAB]; uint64_t frame; float P[2][16], V[12]; bool cam; } MoFrame;
static struct {
    int init, on, objects, allmove, hud;
    uint64_t n_hud, dbg_hud[6];
    // LARECOMP_SSHD_XR_SW_DUMP=<dir>[:<every n frames>]: the motion vector image (both layers, RGBA16F) of every n-th frame as <dir>/mv_<k>.bin (16 bytes: w, h, layers, frame; then the texels)
    VkBuffer dump_buf;
    VmaAllocation dump_mem;
    void *dump_ptr;
    uint64_t dump_frame, dump_seq;
    uint32_t dump_w, dump_h, dump_n;
    uint64_t fid;                 // this module's own frame number (one per present)
    float tol;
    MoFrame f[2];
    int cur;
    // this frame's camera, as the draws carry it
    uint64_t cam_frame;
    float P[2][16];
    float views[12][12];
    unsigned vcount[12];
    int nviews;
    // ordinal of equal draws within the frame
    uint64_t okey[MO_TAB];
    uint32_t ocnt[MO_TAB];
    uint64_t oframe[MO_TAB];
    // pass objects
    VkDescriptorSetLayout fs_layout;
    VkPipelineLayout pre_layout;
    VkPipeline pre_pipe;
    VkShaderModule obj_fs;
    VkFormat dfmt;
    struct { VkImage img; VkImageView view; } views_c[16], views_d[16];
    struct { Prog *p; VkPipelineLayout l; } pl[512];
    int npl;
    struct { uint64_t key; VkPipeline pipe; } pipes[1024];
    // stats
    uint64_t n_frames, n_rec, n_moving, n_drawn, n_nohist, n_notready, n_far, n_full;
    double ms_acc;
    uint64_t ms_n;
    uint64_t last_run;
    bool last_skip;
} MO;

static void mo_init(void) {
    if (MO.init) return;
    MO.init = 1;
    MO.fid = 1;
    MO.on = xr_sw_capable();   // (whether it runs is asked every frame: xr_sw_active, the VR menu's row)
    const char *e = getenv("LARECOMP_SSHD_XR_SW_OBJECTS");   // 0: camera vectors only (the moving draws are not drawn again)
    MO.objects = !(e && atoi(e) == 0);
    e = getenv("LARECOMP_SSHD_XR_SW_HUD");   // 0: the in-eye HUD keeps the vectors of the scene behind it
    MO.hud = !(e && atoi(e) == 0);
    e = getenv("LARECOMP_SSHD_XR_SW_ALLMOVE");   // test: every recorded draw is drawn again (a static one must give the camera vector the depth pass gave)
    MO.allmove = e && atoi(e) != 0;
    e = getenv("LARECOMP_SSHD_XR_SW_TOL");
    MO.tol = e && atof(e) > 0 ? (float)atof(e) : 0.03f;
    if (!MO.on) return;
    LOG("[appsw] motion vectors for Application SpaceWarp: camera vectors from depth%s, depth tolerance %.3f\n", MO.objects ? " + the moving opaque draws drawn again with last frame's matrices" : " only (LARECOMP_SSHD_XR_SW_OBJECTS=0)", (double)MO.tol);
}
// the record buffers (about 40 MB) are made when SpaceWarp is first switched on
static bool mo_alloc(void) {
    if (MO.f[0].rec) return true;
    for (int i = 0; i < 2; i++) {
        MO.f[i].rec = calloc(MO_MAXREC, sizeof(MoRec));
        MO.f[i].arena = malloc(MO_ARENA);
        if (!MO.f[i].rec || !MO.f[i].arena) { MO.on = 0; return false; }
    }
    return true;
}
static inline bool mo_recording(void) { return MO.on && MO.objects && g_mv_stereo && xr_sw_active() && xr_sw_allowed() && mo_alloc(); }

// cbmv_info: the two eyes' projections (rows 0..3 each) a main-camera draw gets, and its cb3 (the view matrix in rows 4..6: the most common one of the frame is the camera's)
static void mo_note_cam(const float *cbmv, const float *cb3, uint64_t size) {
    if (!MO.init) mo_init();
    if (!MO.on || size < 28 * 4) return;
    uint64_t now = MO.fid;
    if (MO.cam_frame != now) { MO.cam_frame = now; MO.nviews = 0; }
    memcpy(MO.P[0], cbmv, 64);
    memcpy(MO.P[1], cbmv + 16, 64);
    const float *v = cb3 + 16;
    for (int i = 0; i < MO.nviews; i++) if (!memcmp(MO.views[i], v, 48)) { MO.vcount[i]++; return; }
    if (MO.nviews < 12) { memcpy(MO.views[MO.nviews], v, 48); MO.vcount[MO.nviews++] = 1; }
}

// ---- recording (draw_inner)
static uint32_t mo_rec_mode;   // (set by draw_inner before a record call: the draw's NVN primitive mode and whether Vulkan has it)
static bool mo_rec_native;
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count);
typedef struct MoCap { VkDescriptorBufferInfo bi[MO_NBI]; VkDescriptorImageInfo ii[MO_NBI]; uint8_t bind[MO_NBI]; VkDescriptorType btype[MO_NBI]; const void *ptr[MO_NBI]; int n; bool over; } MoCap;
static void mo_cap_add(uint32_t binding, VkDescriptorType type, VkDescriptorBufferInfo bi) {
    MoCap *c = mo_cap;
    if (c->n >= MO_NBI) { c->over = true; return; }
    c->bi[c->n] = bi, c->bind[c->n] = (uint8_t)binding, c->btype[c->n] = type, c->ptr[c->n] = mo_last_ptr;
    c->n++;
}
static void mo_cap_image(uint32_t binding, VkDescriptorType type, VkDescriptorImageInfo ii) {
    MoCap *c = mo_cap;
    if (c->n >= MO_NBI) { c->over = true; return; }
    c->ii[c->n] = ii, c->bind[c->n] = (uint8_t)binding, c->btype[c->n] = type, c->ptr[c->n] = NULL;
    c->n++;
}
// The in-eye HUD (hearts, prompts, the item wheel drawn into the eye images): its pixels are fixed to the head, so their vector is zero. Each HUD draw of the frame is drawn
// again at the end of the pass with its OWN program and textures, blended so that the vector under it fades to zero by the draw's alpha (ZERO, ONE_MINUS_SRC_ALPHA).
#define MO_MAXHUD 320
typedef struct { MoRec m; Prog *pr; MoCap f; VkRect2D sc; } MoHud;
static MoHud *mo_hud;
static int mo_nhud;
static uint64_t mo_hud_frame;
static int mo_cbmv_kind;   // what the last cbmv_info call gave: 1 the main camera's eye projections, 2 the HUD's shifted ortho, 0 the draw's own rows
static uint64_t mo_hash(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }

static void mo_fill(MoRec *m, const ShaderKey *vkey, const ShaderKey *fkey, const PipeKey *k, const MoCap *cap, VkPrimitiveTopology topo, bool restart, bool indexed,
                    uint32_t itype, uint64_t iaddr, uint32_t count, uint32_t first, int32_t base_vertex, uint32_t inst, uint32_t base_inst, const uint64_t *vneed) {
    m->np = st.program, m->vkey = *vkey, m->fkey = *fkey;
    memcpy(m->attr_fmt, k->attr_fmt, sizeof m->attr_fmt), memcpy(m->attr_off, k->attr_off, sizeof m->attr_off), memcpy(m->attr_bind, k->attr_bind, sizeof m->attr_bind);
    m->attr_mask = k->attr_mask, m->used_streams = k->used_streams;
    memcpy(m->stride, k->stride, sizeof m->stride), memcpy(m->divisor, k->divisor, sizeof m->divisor);
    m->topo_class = k->topo_class, m->restart = restart, m->indexed = indexed, m->isz = indexed ? (itype == 1 ? 2 : 4) : 0, m->topo = topo;
    m->expand = !mo_rec_native, m->mode = (uint8_t)mo_rec_mode, m->itype = (uint8_t)itype;
    for (int s = 0; s < 16; s++) m->vaddr[s] = st.vbuf[s].addr, m->vsize[s] = st.vbuf[s].size, m->vneed[s] = vneed[s];
    m->iaddr = iaddr, m->count = count, m->first = first, m->inst = inst, m->base_inst = base_inst, m->base_vertex = base_vertex;
    memcpy(m->vp, mo_vp, sizeof m->vp);
    memcpy(m->bi, cap->bi, sizeof m->bi), memcpy(m->bind, cap->bind, sizeof m->bind), memcpy(m->btype, cap->btype, sizeof m->btype);
    m->nbi = cap->n;
}
static void mo_record_hud(Prog *pr, const ShaderKey *vkey, const ShaderKey *fkey, const PipeKey *k, const MoCap *cap, const MoCap *fcap, VkPrimitiveTopology topo, bool restart, bool indexed,
                          uint32_t itype, uint64_t iaddr, uint32_t count, uint32_t first, int32_t base_vertex, uint32_t inst, uint32_t base_inst, const uint64_t *vneed) {
    if (!mo_hud && !(mo_hud = calloc(MO_MAXHUD, sizeof *mo_hud))) return;
    if (mo_hud_frame != MO.fid) mo_hud_frame = MO.fid, mo_nhud = 0;
    if (ring_hold == ~0ull) ring_hold = vk_pending_seq();
    if (cap->over || fcap->over || mo_nhud >= MO_MAXHUD) { MO.n_full++; return; }
    MoHud *h = &mo_hud[mo_nhud++];
    mo_fill(&h->m, vkey, fkey, k, cap, topo, restart, indexed, itype, iaddr, count, first, base_vertex, inst, base_inst, vneed);
    h->pr = pr, h->f = *fcap, h->sc = scissor_rect();
}
static void mo_record(Prog *pr, const ShaderKey *vkey, const ShaderKey *fkey, const PipeKey *k, const MoCap *cap, VkPrimitiveTopology topo, bool restart, bool indexed,
                      uint32_t itype, uint64_t iaddr, uint32_t count, uint32_t first, int32_t base_vertex, uint32_t inst, uint32_t base_inst, const uint64_t *vneed) {
    MoFrame *f = &MO.f[MO.cur];
    uint64_t now = MO.fid;
    if (f->frame != now) {   // the first record of a frame
        f->frame = now, f->nrec = 0, f->used = 0, f->cam = false;
        memset(f->tkey, 0, sizeof f->tkey);
        if (ring_hold == ~0ull) ring_hold = vk_pending_seq();   // (the recorded constant buffers live in the transient ring until the pass at present)
    }
    if (cap->over || f->nrec >= MO_MAXREC) { MO.n_full++; return; }
    (void)pr;
    MoRec *m = &f->rec[f->nrec];
    mo_fill(m, vkey, fkey, k, cap, topo, restart, indexed, itype, iaddr, count, first, base_vertex, inst, base_inst, vneed);
    // the key: program, mesh, range; then its order among equal draws of this frame
    uint64_t h = mo_hash(0x1234567ull, st.program->stages[0].code_addr);
    h = mo_hash(h, st.vbuf[0].addr), h = mo_hash(h, indexed ? iaddr : first), h = mo_hash(h, count);
    uint32_t os = (uint32_t)h & (MO_TAB - 1), ord = 0;
    for (int probe = 0; probe < 8; probe++, os = (os + 1) & (MO_TAB - 1)) {
        if (MO.oframe[os] != now || MO.okey[os] == h) {
            if (MO.oframe[os] != now) MO.oframe[os] = now, MO.okey[os] = h, MO.ocnt[os] = 0;
            ord = MO.ocnt[os]++;
            break;
        }
    }
    m->key = mo_hash(h, ord) | 1;
    static const int snapb[3] = {3, 4, 6};
    for (int j = 0; j < 3; j++) {
        m->snap_off[j] = m->snap_size[j] = 0;
        for (int i = 0; i < cap->n; i++) {
            if (cap->bind[i] != snapb[j] || !cap->ptr[i]) continue;
            uint32_t sz = (uint32_t)cap->bi[i].range;
            if (j == 2) { uint64_t rs = st.ubuf[0][3].size; if (rs && rs < sz) sz = (uint32_t)rs; }   // (the palette's real length, not the 64 KB the shader declares)
            if (f->used + sz > MO_ARENA) { MO.n_full++; return; }
            memcpy(f->arena + f->used, cap->ptr[i], sz);
            m->snap_off[j] = f->used, m->snap_size[j] = sz;
            f->used += (sz + 15) & ~15u;
        }
    }
    if (m->snap_size[0] < 28 * 4) return;   // (no camera block: not a draw this pass understands)
    m->skinned = m->snap_size[2] >= 48;
    uint32_t ts = (uint32_t)(m->key >> 7) & (MO_TAB - 1);
    for (int probe = 0; probe < 16; probe++, ts = (ts + 1) & (MO_TAB - 1))
        if (!f->tkey[ts]) { f->tkey[ts] = m->key, f->tidx[ts] = f->nrec; break; }
    f->nrec++;
    MO.n_rec++;
}
static MoRec *mo_find(MoFrame *f, uint64_t key) {
    uint32_t ts = (uint32_t)(key >> 7) & (MO_TAB - 1);
    for (int probe = 0; probe < 16; probe++, ts = (ts + 1) & (MO_TAB - 1)) {
        if (!f->tkey[ts]) return NULL;
        if (f->tkey[ts] == key) return &f->rec[f->tidx[ts]];
    }
    return NULL;
}

// ---- matrices (row-major doubles; 3x4 affine as 4x4)
static void mo_mul(const double *a, const double *b, double *o) {
    double t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) t[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    memcpy(o, t, sizeof t);
}
static bool mo_inv(const double *m, double *o) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) a[r][c] = m[r * 4 + c], a[r][4 + c] = r == c;
    for (int i = 0; i < 4; i++) {
        int p = i;
        for (int r = i + 1; r < 4; r++) if (fabs(a[r][i]) > fabs(a[p][i])) p = r;
        if (fabs(a[p][i]) < 1e-14) return false;
        if (p != i) for (int c = 0; c < 8; c++) { double t = a[i][c]; a[i][c] = a[p][c]; a[p][c] = t; }
        double d = a[i][i];
        for (int c = 0; c < 8; c++) a[i][c] /= d;
        for (int r = 0; r < 4; r++) if (r != i) {
            double fct = a[r][i];
            if (fct != 0) for (int c = 0; c < 8; c++) a[r][c] -= fct * a[i][c];
        }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][4 + c];
    return true;
}
static void mo_m34(const float *m, double *o) { for (int i = 0; i < 12; i++) o[i] = m[i]; o[12] = o[13] = o[14] = 0, o[15] = 1; }
// the model -> world matrix of a model -> view matrix m (3x4 floats) under the inverse view iv: has it changed against (pm, piv)? 0 same, 1 moved, 2 moved impossibly far (not the same object)
static int mo_moved(const float *m, const double *iv, const float *pm, const double *piv) {
    double a[16], b[16], wa[16], wb[16];
    mo_m34(m, a), mo_m34(pm, b);
    mo_mul(iv, a, wa), mo_mul(piv, b, wb);
    double dr = 0, dt = 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) { double d = fabs(wa[r * 4 + c] - wb[r * 4 + c]); if (d > dr) dr = d; }
        double d = fabs(wa[r * 4 + 3] - wb[r * 4 + 3]);
        if (d > dt) dt = d;
    }
    if (dt > 400.0) return 2;                       // 4 m in one frame
    return dr > 2e-4 || dt > 0.08;                  // (float noise of view * model at world coordinates of a few thousand units stays well under 0.08 units = 0.8 mm)
}

// ---- pass objects
static const char *const MO_PRE_FS =
    "#version 460\n"
    "#extension GL_EXT_multiview : require\n"
    "layout(set = 0, binding = 0) uniform sampler2DArray depthTex;\n"
    "layout(std140, set = 0, binding = 1) uniform UB { mat4 c2p[2]; vec4 a; vec4 b; ivec4 f; vec4 c; } u;\n"   // a: scene w, h, depth scale, depth [-1, 1] mode; b: history, 0, target w, h; f: right layer, row 0 = bottom; c: tolerance
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / u.b.zw;\n"
    "  vec2 suv = vec2(uv.x, u.f.y != 0 ? 1.0 - uv.y : uv.y);\n"
    "  int layer = gl_ViewIndex == 1 ? u.f.x : 0;\n"
    "  float d = texelFetch(depthTex, ivec3(ivec2(suv * u.a.xy), layer), 0).r;\n"
    "  gl_FragDepth = d;\n"
    "  o = vec4(0.0);\n"
    "  if (u.c.w > 0.5) { o = vec4(u.c.y, u.c.z, 0.0, 0.0); return; }\n"   // (test: one constant vector everywhere)
    "  if (u.b.x < 0.5) return;\n"
    "  float zn = max(d, 1e-7) / u.a.z;\n"
    "  vec4 raw = vec4(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y, u.a.w > 0.5 ? 2.0 * zn - 1.0 : zn, 1.0);\n"
    "  vec4 p = u.c2p[gl_ViewIndex] * raw;\n"
    "  if (p.w <= 1e-9) return;\n"
    "  vec3 pn = p.xyz / p.w;\n"
    "  float zp = (u.a.w > 0.5 ? 0.5 * (pn.z + 1.0) : pn.z) * u.a.z;\n"
    "  o = vec4(raw.x - pn.x, raw.y - pn.y, d - zp, 0.0);\n"   // (+y up: measured on the Quest 3 with LARECOMP_SSHD_XR_SW_TEST_MV, see the doc)
    "}\n";
static const char *const MO_OBJ_FS =
    "#version 460\n"
    "#extension GL_EXT_multiview : require\n"
    "layout(set = 1, binding = 0) uniform sampler2DArray depthTex;\n"
    "layout(std140, set = 1, binding = 1) uniform UB { mat4 c2p[2]; vec4 a; vec4 b; ivec4 f; vec4 c; } u;\n"
    "layout(push_constant) uniform PC { vec4 q; } pc;\n"   // q: depth range near, far - near, y sign
    "layout(location = 30) in vec4 mvc_;\n"
    "layout(location = 31) in vec4 mvp_;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / u.b.zw;\n"
    "  vec2 suv = vec2(uv.x, u.f.y != 0 ? 1.0 - uv.y : uv.y);\n"
    "  int layer = gl_ViewIndex == 1 ? u.f.x : 0;\n"
    "  ivec2 i0 = ivec2(floor(suv * u.a.xy - 0.5)), mx = ivec2(u.a.xy) - 1;\n"
    "  float z = gl_FragCoord.z;\n"
    "  bool vis = false;\n"
    "  for (int k = 0; k < 4; k++) {\n"
    "    float d = texelFetch(depthTex, ivec3(clamp(i0 + ivec2(k & 1, k >> 1), ivec2(0), mx), layer), 0).r;\n"
    "    if (abs(d - z) <= u.c.x * max(d, z) + 1e-7) vis = true;\n"
    "  }\n"
    "  if (!vis || mvc_.w <= 1e-9 || mvp_.w <= 1e-9) discard;\n"
    "  vec3 c = mvc_.xyz / mvc_.w, p = mvp_.xyz / mvp_.w;\n"
    "  o = vec4(c.x - p.x, pc.q.z * (c.y - p.y), (c.z - p.z) * pc.q.y, 1.0);\n"   // (alpha is not read by the runtime: 1 marks the pixels a moving draw wrote, for the dump)
    "}\n";

static VkImageView mo_view(VkImage img, VkFormat fmt, VkImageAspectFlags asp, bool depth) {
    typeof(MO.views_c[0]) *tab = depth ? MO.views_d : MO.views_c;
    for (int i = 0; i < 16; i++) if (tab[i].img == img) return tab[i].view;
    for (int i = 0; i < 16; i++)
        if (!tab[i].img) {
            VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = fmt, .subresourceRange = {asp, 0, 1, 0, 2}};
            if (vkCreateImageView(g_vk.dev, &vi, NULL, &tab[i].view) != VK_SUCCESS) return VK_NULL_HANDLE;
            tab[i].img = img;
            return tab[i].view;
        }
    return VK_NULL_HANDLE;
}
static bool mo_objects_init(VkFormat dfmt) {
    if (MO.pre_pipe) return true;
    static bool failed;
    if (failed) return false;
    failed = true;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &MO.fs_layout) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &MO.fs_layout};
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &MO.pre_layout) != VK_SUCCESS) return false;
    VkShaderModule vs = vk_builtin_shader("post.vert"), fs = vk_compile_glsl(MO_PRE_FS, STAGE_FRAGMENT, "appsw_camera.frag");
    MO.obj_fs = vk_compile_glsl(MO_OBJ_FS, STAGE_FRAGMENT, "appsw_object.frag");
    if (!vs || !fs || !MO.obj_fs) return false;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_ALWAYS};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat cf = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = dfmt, .viewMask = 3};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = MO.pre_layout};
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &MO.pre_pipe) != VK_SUCCESS) { MO.pre_pipe = VK_NULL_HANDLE; LOG("[appsw] the camera vector pipeline could not be made\n"); return false; }
    MO.dfmt = dfmt;
    failed = false;
    return true;
}
static VkPipelineLayout mo_layout(Prog *pm) {
    for (int i = 0; i < MO.npl; i++) if (MO.pl[i].p == pm) return MO.pl[i].l;
    if (MO.npl >= 512) return VK_NULL_HANDLE;
    VkDescriptorSetLayout sets[2] = {pm->set_layout[0], MO.fs_layout};
    VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkPipelineLayout l = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &l) != VK_SUCCESS) return VK_NULL_HANDLE;
    MO.pl[MO.npl].p = pm, MO.pl[MO.npl].l = l, MO.npl++;
    return l;
}
// the draw's vertex input with the motion program and the pass's formats (built on first use, on this thread: a moving draw's first frame keeps the camera vector)
static VkPipeline mo_pipeline(const MoRec *m, Prog *pm, VkPipelineLayout layout) {
    uint64_t h = mo_hash(0x77ull, (uint64_t)(uintptr_t)pm);
    h = hash_words(h, m->attr_fmt, sizeof m->attr_fmt), h = hash_words(h, m->attr_off, sizeof m->attr_off), h = hash_words(h, m->attr_bind, sizeof m->attr_bind);
    h = hash_words(h, m->stride, sizeof m->stride), h = hash_words(h, m->divisor, sizeof m->divisor);
    h = mo_hash(h, m->attr_mask), h = mo_hash(h, m->used_streams), h = mo_hash(h, m->topo_class);
    if (!h) h = 1;
    uint32_t s = (uint32_t)(h ^ (h >> 31)) & 1023;
    for (int probe = 0; probe < 1024; probe++, s = (s + 1) & 1023) {
        if (MO.pipes[s].key == h) return MO.pipes[s].pipe;
        if (!MO.pipes[s].key) break;
    }
    if (MO.pipes[s].key) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = pm->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = MO.obj_fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (m->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, m->attr_bind[i], m->attr_fmt[i], m->attr_off[i]};
    for (uint32_t st_ = 0; st_ < 17; st_++) {
        if (!(m->used_streams & (1u << st_))) continue;
        bool inst = m->divisor[st_] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){st_, m->stride[st_], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && m->divisor[st_] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){st_, m->divisor[st_]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT, .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL, .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo_class_base(m->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkFormat cf = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = MO.dfmt, .viewMask = 3};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout};
    VkPipeline p = VK_NULL_HANDLE;
    uint64_t t0 = plat_now_ns();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p);
    vk_shader_build_add(plat_now_ns() - t0);
    if (r != VK_SUCCESS) { static int n; if (n++ < 5) LOG("[appsw] a motion pipeline could not be made (%d)\n", (int)r); p = VK_NULL_HANDLE; }
    MO.pipes[s].key = h, MO.pipes[s].pipe = p;
    return p;
}

static bool mo_streams(const MoRec *m, VkBuffer *vbuf, VkDeviceSize *voff, VkBuffer *ibuf, VkDeviceSize *ioff, uint32_t *icount);
static void mo_issue(VkCommandBuffer cb, const MoRec *m, VkBuffer ibuf, VkDeviceSize ioff, uint32_t icount);
// one recorded draw, again, with its motion program. False: not drawn (the pixel keeps the camera vector).
static bool mo_draw(VkCommandBuffer cb, const MoRec *m, const MoRec *pv, const MoFrame *pf, VkDescriptorSet fset, VkDescriptorBufferInfo prev_cbmv, uint32_t tw, uint32_t th,
                    uint32_t sw_, uint32_t sh_, bool row0_bottom) {
    ShaderKey vk_ = m->vkey, fk = m->fkey;
    vk_.motion = 1;
    Prog *pm = get_program(m->np, &vk_, &fk, false);
    if (!pm || atomic_load(&pm->state) != 1 || !pm->vi->motion_ok) { MO.n_notready++; return false; }
    if (pm->dyn) return false;   // (never: its last-frame twins sit at bindings 100+, which keeps make_layout from making the program's uniform buffers dynamic; the sets below are plain, with absolute offsets)
    VkPipelineLayout layout = mo_layout(pm);
    if (!layout) return false;
    VkPipeline pipe = mo_pipeline(m, pm, layout);
    if (!pipe) return false;
    // the vertex set: this frame's buffers as the main draw had them, last frame's snapshots at the twin bindings
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    int n = 0;
    static const int snapb[3] = {3, 4, 6};
    for (int i = 0; i < pm->nbinds; i++) {
        VkBindingInfo *b = &pm->binds[i];
        if (b->set != 0) continue;
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) return false;
        int cur = -1;
        uint32_t want = b->binding >= MOTION_PREV_BINDING && b->binding < MOTION_PREV_BINDING + 18 ? b->binding - MOTION_PREV_BINDING : b->binding == MOTION_PREV_CBMV_BINDING ? CBMV_BUFFER_INDEX : b->binding;
        for (int j = 0; j < m->nbi; j++) if (m->bind[j] == want) cur = j;
        if (cur < 0) return false;
        if (b->binding == MOTION_PREV_CBMV_BINDING) bi[n] = prev_cbmv;
        else if (b->binding >= MOTION_PREV_BINDING) {
            int j = want == 3 ? 0 : want == 4 ? 1 : want == 6 ? 2 : -1;
            (void)snapb;
            if (j < 0 || !pv->snap_size[j]) return false;
            uint32_t sz = (uint32_t)m->bi[cur].range, have = pv->snap_size[j] < sz ? pv->snap_size[j] : sz;
            VkSpan sp = vk_transient(sz, 256);
            memcpy(sp.ptr, pf->arena + pv->snap_off[j], have);
            if (have < sz) memset((uint8_t *)sp.ptr + have, 0, sz - have);
            bi[n] = (VkDescriptorBufferInfo){sp.buf, sp.off, sz};
        } else bi[n] = m->bi[cur];
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding, .descriptorCount = 1, .descriptorType = b->type, .pBufferInfo = &bi[n]};
        n++;
    }
    // vertex / index data: found again from the guest addresses (the cache entry or import the main draw used, else a copy)
    VkBuffer vbuf[17], ibuf;
    VkDeviceSize voff[17], ioff;
    uint32_t icount;
    if (!mo_streams(m, vbuf, voff, &ibuf, &ioff, &icount)) return false;
    VkDescriptorSet vset = vk_alloc_set(pm->set_layout[0]);
    for (int i = 0; i < n; i++) w[i].dstSet = vset;
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkDescriptorSet sets[2] = {vset, fset};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, sets, 0, NULL);
    float kx = (float)tw / (float)sw_, ky = (float)th / (float)sh_;
    float x = m->vp[0] * kx, y = m->vp[1] * ky, vw = m->vp[2] * kx, vh = m->vp[3] * ky;
    float zn = fminf(fmaxf(m->vp[4], 0), 1), zf = fminf(fmaxf(m->vp[5], 0), 1);
    // the game's own viewport is negative-height (y up); where row 0 of the scene image is the screen's bottom the pass turns the picture upright (the swapchain image's row 0 is the top)
    VkViewport vp = row0_bottom ? (VkViewport){x, (float)th - (y + vh), vw, vh, zn, zf} : (VkViewport){x, y + vh, vw, -vh, zn, zf};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetPrimitiveTopology(cb, m->expand ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : m->topo);
    vkCmdSetPrimitiveRestartEnable(cb, m->restart);
    float pc[4] = {zn, zf - zn, m->vkey.flip_y ? -1.0f : 1.0f, 0};   // (the vectors' y is up, as the game's own clip space before its flip)
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    for (int s = 0; s < 17; s++)
        if (m->used_streams & (1u << s)) vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &vbuf[s], &voff[s]);
    mo_issue(cb, m, ibuf, ioff, icount);
    return true;
}

static bool mo_streams(const MoRec *m, VkBuffer *vbuf, VkDeviceSize *voff, VkBuffer *ibuf, VkDeviceSize *ioff, uint32_t *icount) {
    for (int s = 0; s < 17; s++) {
        if (!(m->used_streams & (1u << s))) continue;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            VkSpan sp = vk_transient_copy(zero, 16, 16);
            vbuf[s] = sp.buf, voff[s] = sp.off;
            continue;
        }
        if (m->vaddr[s] && m->vsize[s] && guest_direct(m->vaddr[s], m->vsize[s], &vbuf[s], &voff[s])) continue;
        if (!m->vaddr[s]) { static const uint8_t zero[256]; VkSpan sp = vk_transient_copy(zero, 256, 16); vbuf[s] = sp.buf, voff[s] = sp.off; continue; }
        if (!m->vneed[s]) return false;
        VkSpan sp = guest_copy(m->vaddr[s], m->vneed[s]);
        vbuf[s] = sp.buf, voff[s] = sp.off;
    }
    *ibuf = VK_NULL_HANDLE, *ioff = 0;
    *icount = m->count;
    if (m->expand) {
        uint32_t n = 0;
        uint32_t *e = expand_indices(m->mode, m->count, m->indexed ? (const void *)(uintptr_t)m->iaddr : NULL, (int)m->itype, m->indexed ? 0 : m->first, &n);
        if (!e || !n) { free(e); return false; }
        VkSpan sp = vk_transient_copy(e, (uint64_t)n * 4 + 4, 4);
        free(e);
        *ibuf = sp.buf, *ioff = sp.off, *icount = n;
    } else if (m->indexed) {
        uint64_t bytes = (uint64_t)m->count * m->isz;
        if (!(m->iaddr % m->isz == 0 && guest_direct(m->iaddr, bytes, ibuf, ioff))) {
            VkSpan sp = vk_transient_copy((const void *)(uintptr_t)m->iaddr, bytes + 4, 4);
            *ibuf = sp.buf, *ioff = sp.off;
        }
    }
    return true;
}
static void mo_issue(VkCommandBuffer cb, const MoRec *m, VkBuffer ibuf, VkDeviceSize ioff, uint32_t icount) {
    if (m->expand) {
        vkCmdBindIndexBuffer(cb, ibuf, ioff, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cb, icount, m->inst, 0, m->base_vertex, m->base_inst);
    } else if (m->indexed) {
        vkCmdBindIndexBuffer(cb, ibuf, ioff, m->isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cb, m->count, m->inst, 0, m->base_vertex, m->base_inst);
    } else vkCmdDraw(cb, m->count, m->inst, m->first, m->base_inst);
}
static VkPipeline mo_hud_pipeline(const MoRec *m, Prog *pr) {
    uint64_t h = mo_hash(0x4855ull, (uint64_t)(uintptr_t)pr);
    h = hash_words(h, m->attr_fmt, sizeof m->attr_fmt), h = hash_words(h, m->attr_off, sizeof m->attr_off), h = hash_words(h, m->attr_bind, sizeof m->attr_bind);
    h = hash_words(h, m->stride, sizeof m->stride), h = hash_words(h, m->divisor, sizeof m->divisor);
    h = mo_hash(h, m->attr_mask), h = mo_hash(h, m->used_streams), h = mo_hash(h, m->topo_class);
    if (!h) h = 1;
    uint32_t s = (uint32_t)(h ^ (h >> 31)) & 1023;
    for (int probe = 0; probe < 1024; probe++, s = (s + 1) & 1023) {
        if (MO.pipes[s].key == h) return MO.pipes[s].pipe;
        if (!MO.pipes[s].key) break;
    }
    if (MO.pipes[s].key) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = pr->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = pr->fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    uint32_t na = 0, nb = 0;
    for (int i = 0; i < 32; i++)
        if (m->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, m->attr_bind[i], m->attr_fmt[i], m->attr_off[i]};
    for (uint32_t st_ = 0; st_ < 17; st_++)
        if (m->used_streams & (1u << st_)) vb[nb++] = (VkVertexInputBindingDescription){st_, m->stride[st_], m->divisor[st_] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo_class_base(m->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    // the vector under the HUD's pixel fades to zero by the pixel's alpha
    VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                               .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkFormat cf = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = MO.dfmt, .viewMask = 3};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pr->layout};
    VkPipeline p = VK_NULL_HANDLE;
    uint64_t t0 = plat_now_ns();
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vk_shader_build_add(plat_now_ns() - t0);
    MO.pipes[s].key = h, MO.pipes[s].pipe = p;
    return p;
}
static bool mo_draw_hud(VkCommandBuffer cb, const MoHud *h, uint32_t tw, uint32_t th, uint32_t sw_, uint32_t sh_, bool row0_bottom) {
    const MoRec *m = &h->m;
    Prog *pr = h->pr;
    if (!pr || atomic_load(&pr->state) != 1 || !(pr->fi->out_mask & 0xF)) return false;
    VkPipeline pipe = mo_hud_pipeline(m, pr);
    if (!pipe) return false;
    // The program's own sets, made again from the recorded bindings (absolute offsets). A program with dynamic uniform buffers (exec.c make_layout, the default on Android)
    // gets them as the main draw does: offset 0 in the set, the real offsets at bind time in the order of dyn_bind (set 0's, then set 1's).
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo wb[MAX_BIND];
    uint32_t dyn_at[2][32] = {{0}}, dyn_off[64];
    int n = 0;
    for (int i = 0; i < pr->nbinds; i++) {
        VkBindingInfo *b = &pr->binds[i];
        int cur = -1;
        if (b->set > 1) return false;
        const MoCap *fc = &h->f;
        if (b->set == 0) { for (int j = 0; j < m->nbi; j++) if (m->bind[j] == b->binding) cur = j; }
        else { for (int j = 0; j < fc->n; j++) if (fc->bind[j] == b->binding) cur = j; }
        if (cur < 0) return false;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding, .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) { if (b->set == 0) return false; w[n].pImageInfo = &fc->ii[cur]; }
        else {
            wb[n] = b->set == 0 ? m->bi[cur] : fc->bi[cur];
            if (pr->dyn && b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                w[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                dyn_at[b->set][b->binding & 31] = (uint32_t)wb[n].offset;
                wb[n].offset = 0;
            }
            w[n].pBufferInfo = &wb[n];
        }
        w[n].dstSet = (VkDescriptorSet)(uintptr_t)b->set;   // (the set index for now)
        n++;
    }
    uint32_t ndyn = 0;
    if (pr->dyn) for (int st_ = 0; st_ < 2; st_++) for (int k = 0; k < pr->ndyn[st_]; k++) dyn_off[ndyn++] = dyn_at[st_][pr->dyn_bind[st_][k]];
    VkBuffer vbuf[17], ibuf;
    VkDeviceSize voff[17], ioff;
    uint32_t icount;
    if (!mo_streams(m, vbuf, voff, &ibuf, &ioff, &icount)) return false;
    VkDescriptorSet sets[2] = {vk_alloc_set(pr->set_layout[0]), vk_alloc_set(pr->set_layout[1])};
    for (int i = 0; i < n; i++) w[i].dstSet = sets[(uintptr_t)w[i].dstSet ? 1 : 0];
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, ndyn, dyn_off);
    float kx = (float)tw / (float)sw_, ky = (float)th / (float)sh_;
    float x = m->vp[0] * kx, y = m->vp[1] * ky, vw = m->vp[2] * kx, vh = m->vp[3] * ky;
    VkViewport vp = row0_bottom ? (VkViewport){x, (float)th - (y + vh), vw, vh, 0, 1} : (VkViewport){x, y + vh, vw, -vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    int sx0 = (int)floorf((float)h->sc.offset.x * kx), sx1 = (int)ceilf((float)(h->sc.offset.x + (int)h->sc.extent.width) * kx);
    int sy0 = (int)floorf((float)h->sc.offset.y * ky), sy1 = (int)ceilf((float)(h->sc.offset.y + (int)h->sc.extent.height) * ky);
    if (row0_bottom) { int a = (int)th - sy1, b2 = (int)th - sy0; sy0 = a, sy1 = b2; }
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > (int)tw) sx1 = (int)tw;
    if (sy1 > (int)th) sy1 = (int)th;
    if (sx1 <= sx0 || sy1 <= sy0) return false;
    VkRect2D sc = {{sx0, sy0}, {(uint32_t)(sx1 - sx0), (uint32_t)(sy1 - sy0)}};
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdSetPrimitiveTopology(cb, m->expand ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : m->topo);
    vkCmdSetPrimitiveRestartEnable(cb, m->restart);
    for (int s = 0; s < 17; s++)
        if (m->used_streams & (1u << s)) vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &vbuf[s], &voff[s]);
    mo_issue(cb, m, ibuf, ioff, icount);
    return true;
}

// The HUD panel image drawn over each eye at present (device.c: the cropped first-person HUD, the panel when it is not a quad layer): where it is and what part of the image.
static struct { uint64_t frame; bool have[2]; float rect[2][4], crop[2][4], flip; VkPipeline pipe; VkPipelineLayout layout; VkDescriptorSetLayout dsl; bool failed; } MH;
void vk_appsw_hud(int eye, float vx, float vy, float vw, float vh, const float pv[8], float ex, float ey, float ew, float eh) {
    if (!MO.on || !MO.hud || eye < 0 || eye > 1 || ew <= 0 || eh <= 0) return;
    if (MH.frame != MO.fid) MH.frame = MO.fid, MH.have[0] = MH.have[1] = false;
    MH.have[eye] = true;
    MH.rect[eye][0] = 2.0f * (vx - ex) / ew - 1.0f, MH.rect[eye][1] = 2.0f * (vy - ey) / eh - 1.0f, MH.rect[eye][2] = 2.0f * vw / ew, MH.rect[eye][3] = 2.0f * vh / eh;
    memcpy(MH.crop[eye], pv + 4, 16);
    MH.flip = pv[0];
}
static void mo_hud_panel(VkCommandBuffer cb, uint32_t tw, uint32_t th) {
    TexBackend *hb = hud_fake_tex.backend;
    if (MH.failed || MH.frame != MO.fid || !(MH.have[0] || MH.have[1]) || !hb || !hb->image) return;
    if (!MH.pipe) {
        MH.failed = true;
        static const char *const VS =
            "#version 460\n#extension GL_EXT_multiview : require\n"
            "layout(std140, set = 0, binding = 1) uniform UB { vec4 rect[2]; vec4 crop[2]; vec4 fl; } u;\n"
            "layout(location = 0) out vec2 uv;\n"
            "void main() {\n"
            "  vec2 p = vec2(gl_VertexIndex & 1, (gl_VertexIndex >> 1) & 1);\n"
            "  vec4 r = u.rect[gl_ViewIndex];\n"
            "  gl_Position = vec4(r.xy + p * r.zw, 0.0, 1.0);\n"
            "  vec4 c = u.crop[gl_ViewIndex];\n"
            "  uv = c.xy + vec2(p.x, u.fl.x > 0.5 ? 1.0 - p.y : p.y) * c.zw;\n"
            "}\n";
        static const char *const FS =
            "#version 450\n"
            "layout(set = 0, binding = 0) uniform sampler2D t;\n"
            "layout(location = 0) in vec2 uv;\n"
            "layout(location = 0) out vec4 o;\n"
            "void main() { o = vec4(0.0, 0.0, 0.0, texture(t, uv).a); }\n";
        VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
        if (vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &MH.dsl) != VK_SUCCESS) return;
        VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &MH.dsl};
        if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &MH.layout) != VK_SUCCESS) return;
        VkShaderModule vs = vk_compile_glsl(VS, STAGE_VERTEX, "appsw_hud.vert"), fs = vk_compile_glsl(FS, STAGE_FRAGMENT, "appsw_hud.frag");
        if (!vs || !fs) return;
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                                   .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
        VkFormat cf = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = MO.dfmt, .viewMask = 3};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = MH.layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &MH.pipe) != VK_SUCCESS) { MH.pipe = VK_NULL_HANDLE; return; }
        MH.failed = false;
    }
    struct { float rect[2][4], crop[2][4], fl[4]; } ub;
    memset(&ub, 0, sizeof ub);
    for (int e = 0; e < 2; e++) if (MH.have[e]) memcpy(ub.rect[e], MH.rect[e], 16), memcpy(ub.crop[e], MH.crop[e], 16);
    ub.fl[0] = MH.flip;
    int keep = vk_eye_layer;
    vk_eye_layer = 0;
    VkImageView hv = raw_view(hb);
    vk_eye_layer = keep;
    if (!hv) return;
    VkDescriptorSet dset = vk_alloc_set(MH.dsl);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), hv, VK_IMAGE_LAYOUT_GENERAL};
    VkSpan usp = vk_transient_copy(&ub, sizeof ub, 256);
    VkDescriptorBufferInfo ubi = {usp.buf, usp.off, sizeof ub};
    VkWriteDescriptorSet w[2] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
                                 {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &ubi}};
    vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
    VkViewport vp = {0, 0, (float)tw, (float)th, 0, 1};
    VkRect2D sc = {{0, 0}, {tw, th}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, MH.pipe);
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, MH.layout, 0, 1, &dset, 0, NULL);
    vkCmdDraw(cb, 4, 1, 0, 0);
    MO.n_hud++;
}

static void mo_layout_to(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = 0,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = to, .image = img, .subresourceRange = {asp, 0, 1, 0, 2},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

static void mo_dump(VkCommandBuffer cb, VkImage mvimg, uint32_t tw, uint32_t th) {
    static const char *dir = (const char *)1;
    static long every = 120;
    static char dbuf[300];
    if (dir == (const char *)1) {
        dir = getenv("LARECOMP_SSHD_XR_SW_DUMP");
        if (dir) { snprintf(dbuf, sizeof dbuf, "%s", dir); char *c = strrchr(dbuf, ':'); if (c && c > dbuf + 2) { *c = 0; every = atol(c + 1) > 0 ? atol(c + 1) : 120; } dir = dbuf; }
    }
    if (!dir) return;
    if (MO.dump_frame && vk_completed_seq() >= MO.dump_seq && MO.dump_ptr) {   // the copy of an earlier frame is done: write it
        char path[400];
        snprintf(path, sizeof path, "%s/mv_%u.bin", dir, MO.dump_n++);
        FILE *fp = fopen(path, "wb");
        if (fp) {
            uint32_t hd[4] = {MO.dump_w, MO.dump_h, 2, (uint32_t)MO.dump_frame};
            fwrite(hd, 1, sizeof hd, fp);
            fwrite(MO.dump_ptr, 1, (size_t)MO.dump_w * MO.dump_h * 16, fp);
            fclose(fp);
            chmod(path, 0666);
            LOG("[appsw] wrote %s (frame %llu)\n", path, (unsigned long long)MO.dump_frame);
        }
        MO.dump_frame = 0;
    }
    if (MO.dump_frame || MO.dump_n >= 40 || MO.fid % (uint64_t)every) return;
    if (!MO.dump_buf) {
        VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)tw * th * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo inf;
        if (vmaCreateBuffer(g_vk.vma, &bci, &aci, &MO.dump_buf, &MO.dump_mem, &inf) != VK_SUCCESS) { MO.dump_buf = VK_NULL_HANDLE; return; }
        MO.dump_ptr = inf.pMappedData;
    }
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .image = mvimg, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
    VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2}, .imageExtent = {tw, th, 1}};
    vkCmdCopyImageToBuffer(cb, mvimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, MO.dump_buf, 1, &bc);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier2(cb, &di);
    MO.dump_frame = MO.fid, MO.dump_seq = vk_pending_seq(), MO.dump_w = tw, MO.dump_h = th;
}

// Every present (device.c vk_frame_end, before the frame's submission; no pass open). pair: this present completes a stereo multiview frame whose eye images go out.
// True: the motion vector and depth images were drawn: xr_sw_release() after the submission, with *skip.
bool vk_appsw_frame(VkCommandBuffer cb, bool pair, bool *skip) {
    if (!MO.init) mo_init();
    if (!MO.on) return false;
    uint64_t now = MO.fid;
    MoFrame *f = &MO.f[MO.cur], *pf = &MO.f[MO.cur ^ 1];
    bool drawn = false;
    *skip = false;
    if (!xr_sw_active()) {   // (switched off: nothing is drawn; a hold left by records of the moment it was switched off is let go)
        if (ring_hold != ~0ull) {
            uint64_t pend = vk_pending_seq();
            for (int i = 0; i < nchunks; i++) if (chunks[i].seq >= ring_hold && chunks[i].seq < pend) chunks[i].seq = pend;
            ring_hold = ~0ull;
        }
        MO.fid++;
        return false;
    }
    uint32_t tw, th;
    int64_t dfmt;
    VkImage mvimg, dpimg;
    TexBackend *sd = vk_mv_scene_depth();
    bool cam = MO.cam_frame == now && MO.nviews > 0;
    if (f->frame != now) f->frame = now, f->nrec = 0, f->used = 0, memset(f->tkey, 0, sizeof f->tkey);   // (a frame without recorded draws)
    if (cam) {
        int best = 0;
        for (int i = 1; i < MO.nviews; i++) if (MO.vcount[i] > MO.vcount[best]) best = i;
        memcpy(f->V, MO.views[best], sizeof f->V);
        memcpy(f->P, MO.P, sizeof f->P);
    }
    f->cam = cam;
    if (pair && cam && xr_sw_active() && xr_sw_allowed() && mo_alloc() && sd && sd->image && sd->stereo && (sd->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && sd->samples == 1 && xr_sw_size(&tw, &th, &dfmt) &&
        mo_objects_init((VkFormat)dfmt) && xr_sw_target(&mvimg, &dpimg)) {
        uint64_t t0 = plat_now_ns();
        VkImageView cv = mo_view(mvimg, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, false), dv = mo_view(dpimg, (VkFormat)dfmt, VK_IMAGE_ASPECT_DEPTH_BIT, true);
        static const VkComponentMapping id = {0};
        VkImageView sdv = vk_image_view(sd, VK_IMAGE_VIEW_TYPE_2D_ARRAY, sd->format, 0, 1, 0, 2, id, VK_IMAGE_ASPECT_DEPTH_BIT);
        bool hist = pf->cam && pf->frame + 1 == now;
        bool row0_bottom = nvn_window_origin() == 0;
        float ks = xr_fp_near_units() > 1.5f ? 1.0f / xr_fp_near_units() : 1.0f;
        struct { float c2p[2][16], a[4], b[4]; int32_t fl[4]; float c[4]; } ub;
        memset(&ub, 0, sizeof ub);
        double V[16], iV[16], pV[16], ipV[16];
        mo_m34(f->V, V), mo_m34(pf->V, pV);
        bool okm = mo_inv(V, iV);
        if (hist) okm = okm && mo_inv(pV, ipV);
        if (hist && okm) {   // a camera cut: no history (and the compositor is told not to extrapolate from this frame)
            double dp = 0;
            for (int c = 0; c < 3; c++) { double d = iV[c * 4 + 3] - ipV[c * 4 + 3]; dp += d * d; }
            double cosr = iV[2] * ipV[2] + iV[6] * ipV[6] + iV[10] * ipV[10];
            if (sqrt(dp) > 600.0 || cosr < 0.8) hist = false;
        }
        if (!okm) hist = false;
        for (int e = 0; e < 2 && hist; e++) {
            double P[16], pP[16], M[16], pM[16], iM[16], A[16];
            for (int i = 0; i < 16; i++) P[i] = f->P[e][i], pP[i] = pf->P[e][i];
            mo_mul(P, V, M), mo_mul(pP, pV, pM);
            if (!mo_inv(M, iM)) { hist = false; break; }
            mo_mul(pM, iM, A);
            for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) ub.c2p[e][c * 4 + r] = (float)A[r * 4 + c];
        }
        *skip = !hist;
        ub.a[0] = (float)sd->width, ub.a[1] = (float)sd->height, ub.a[2] = ks, ub.a[3] = nvn_depth_mode() == 0 ? 1.0f : 0.0f;
        ub.b[0] = hist ? 1.0f : 0.0f, ub.b[2] = (float)tw, ub.b[3] = (float)th;
        ub.fl[0] = g_mv_right_layer, ub.fl[1] = row0_bottom;
        ub.c[0] = MO.tol;
        {   // LARECOMP_SSHD_XR_SW_TEST_MV=<x>,<y> (test of the vector convention with a still head and a still scene): every pixel gets this vector (NDC, +x right, +y up); the frames the compositor makes must then show the whole picture moved half of it in that direction
            static int tm = -1;
            static float tx, ty;
            if (tm < 0) { const char *e = getenv("LARECOMP_SSHD_XR_SW_TEST_MV"); tm = e && sscanf(e, "%f,%f", &tx, &ty) == 2; }
            if (tm) ub.c[1] = tx, ub.c[2] = ty, ub.c[3] = 1.0f, hist = false, *skip = false;
        }
        if (cv && dv && sdv) {
            vk_full_barrier(cb);
            mo_layout_to(cb, mvimg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            mo_layout_to(cb, dpimg, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = cv, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {tw, th}}, .layerCount = 1, .viewMask = 3, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da};
            vk_begin_rendering(cb, &ri, "exec_motion.inc:882");
            VkDescriptorSet fset = vk_alloc_set(MO.fs_layout);
            VkDescriptorImageInfo ii = {vk_default_sampler(false), sdv, VK_IMAGE_LAYOUT_GENERAL};
            VkSpan usp = vk_transient_copy(&ub, sizeof ub, 256);
            VkDescriptorBufferInfo ubi = {usp.buf, usp.off, sizeof ub};
            VkWriteDescriptorSet w[2] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = fset, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
                                         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = fset, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &ubi}};
            vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
            VkViewport vp = {0, 0, (float)tw, (float)th, 0, 1};
            VkRect2D sc = {{0, 0}, {tw, th}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, MO.pre_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, MO.pre_layout, 0, 1, &fset, 0, NULL);
            vkCmdDraw(cb, 3, 1, 0, 0);
            // the moving draws
            if (hist && MO.objects && f->nrec) {
                float pcb[64];
                memset(pcb, 0, sizeof pcb);
                memcpy(pcb, pf->P[0], 64), memcpy(pcb + 16, pf->P[1], 64);
                VkSpan psp = vk_transient_copy(pcb, sizeof pcb, 256);
                VkDescriptorBufferInfo prev_cbmv = {psp.buf, psp.off, sizeof pcb};
                bool dyn_set = false;
                for (int i = 0; i < f->nrec; i++) {
                    MoRec *m = &f->rec[i];
                    MoRec *pv = mo_find(pf, m->key);
                    if (!pv || pv->np != m->np || pv->skinned != m->skinned || pv->snap_size[0] < 28 * 4) { MO.n_nohist++; continue; }
                    int mv = 0;
                    if (m->skinned) {   // palette entries: a spread of them (every 1 / 12 of the palette)
                        uint32_t nmat = m->snap_size[2] / 48, pn = pv->snap_size[2] / 48;
                        if (pn < nmat) nmat = pn;
                        uint32_t step = nmat / 12 ? nmat / 12 : 1;
                        const float *a = (const float *)(f->arena + m->snap_off[2]), *b = (const float *)(pf->arena + pv->snap_off[2]);
                        for (uint32_t j = 0; j < nmat && mv != 2; j += step) { int r = mo_moved(a + j * 12, iV, b + j * 12, ipV); if (r > mv) mv = r; }
                    } else mv = mo_moved((const float *)(f->arena + m->snap_off[0]) + 16, iV, (const float *)(pf->arena + pv->snap_off[0]) + 16, ipV);
                    if (mv == 2) { MO.n_far++; continue; }
                    if (!mv && !MO.allmove) continue;
                    MO.n_moving++;
                    if (!dyn_set) { dyn_set = true; dyn_defaults(cb); vkCmdSetScissor(cb, 0, 1, &sc); }
                    if (mo_draw(cb, m, pv, pf, fset, prev_cbmv, tw, th, sd->width, sd->height, row0_bottom)) MO.n_drawn++;
                }
            }
            if (hist && MO.hud && mo_hud && mo_hud_frame == now && mo_nhud) {   // the in-eye HUD: zero vectors under it
                dyn_defaults(cb);
                for (int i = 0; i < mo_nhud; i++) if (mo_draw_hud(cb, &mo_hud[i], tw, th, sd->width, sd->height, row0_bottom)) MO.n_hud++;
            }
            if (hist && MO.hud) mo_hud_panel(cb, tw, th);   // (the HUD panel image drawn over the eyes at present)
            vkCmdEndRendering(cb);
            mo_dump(cb, mvimg, tw, th);
            ss_forget();
            drawn = true;
            MO.ms_acc += (double)(plat_now_ns() - t0) / 1e6, MO.ms_n++;
        }
    }
    // the transient chunks the records point into are in use until this submission is done
    if (ring_hold != ~0ull) {
        uint64_t pend = vk_pending_seq();
        for (int i = 0; i < nchunks; i++) if (chunks[i].seq >= ring_hold && chunks[i].seq < pend) chunks[i].seq = pend;
        ring_hold = ~0ull;
    }
    MO.cur ^= 1;   // this frame becomes the last one
    MO.fid++;
    MO.last_skip = *skip;
    if (drawn) MO.n_frames++;
    if (drawn && MO.n_frames % 360 == 0) {
        double n = 360.0;
        LOG("[appsw] per frame: %.0f opaque scene draws recorded, %.1f moving, %.1f drawn again (%.1f without a last-frame self, %.1f program not ready, %.2f jumped, %.2f over the limits), %.1f HUD draws; pass cpu %.2f ms\n",
            (double)MO.n_rec / n, (double)MO.n_moving / n, (double)MO.n_drawn / n, (double)MO.n_nohist / n, (double)MO.n_notready / n, (double)MO.n_far / n, (double)MO.n_full / n, (double)MO.n_hud / n, MO.ms_n ? MO.ms_acc / (double)MO.ms_n : 0.0);
        LOG("[appsw] HUD draws per frame: %.1f candidates, %.1f with the HUD's camera; other multiview draws %.1f (%.1f not scene-sized, %.1f with vertex textures, %.1f into the HUD panel image)\n", (double)MO.dbg_hud[0] / n, (double)MO.dbg_hud[1] / n,
            (double)MO.dbg_hud[2] / n, (double)MO.dbg_hud[3] / n, (double)MO.dbg_hud[4] / n, (double)MO.dbg_hud[5] / n);
        memset(MO.dbg_hud, 0, sizeof MO.dbg_hud);
        MO.n_hud = 0;
        MO.n_rec = MO.n_moving = MO.n_drawn = MO.n_nohist = MO.n_notready = MO.n_far = MO.n_full = 0, MO.ms_acc = 0, MO.ms_n = 0;
    }
    return drawn;
}
#endif
