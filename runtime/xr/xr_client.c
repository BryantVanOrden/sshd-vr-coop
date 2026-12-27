// sshd-quest Quest flavor: the stream CLIENT (compute streaming, headset side). See xr_client.h and runtime/xr/README.md.
//
// Ported from the sister Breath of the Wild project's runtime/xr/xr_client.c (+ xr_client_{gpu,warp,yuv,ghost}.inc, credited in each): the Surface sink (measured there on a Quest 3: shown 60 fps,
// decode 7 ms), the GPU SINK (xr_client_gpu.inc: decode to buffers, NV12 -> RGBA by a shader into OUR OWN OpenXR Vulkan swapchain, so each layer carries exactly the pose its pixels were
// rendered for; the default), the depth-mesh WARP (a picture with a depth strip is redrawn on every display frame from the head's current pose) and the ghost measure. NOT ported: App SpaceWarp
// (sw_*), the CPU colour-conversion sink, the jitter / registration measures. The Opus audio is ported (xr_stream_audio.c). The text panel is our own (xr_client_panel.inc).
// With the Surface sink the "warp" is only the OpenXR compositor's own reprojection: every picture is a projection layer that carries the head pose and field it was RENDERED for (the VIDEO meta).
//
// What runs: no game. main() calls stream_client_run() instead of boot(): it connects to a compute host (presence UDP 47820 or LARECOMP_SSHD_STREAM_HOST=<ip>), makes a minimal
// Vulkan device for the OpenXR session (xr_init / xr_vk_* / xr_session_create with the client switch: no game swapchains) and installs client_frame() into xr.c's frame thread.
// Every display frame client_frame
//   1. locates the head, both eyes and both controllers and sends one POSE packet (head, eyes, controllers, buttons, sticks, triggers, grips) to the compute,
//   2. shows the newest decoded picture: the decoder's output Surface IS an OpenXR swapchain (xrCreateSwapchainAndroidSurfaceKHR); both eyes are sub-rectangles of it
//      (left | right half), each view carrying the pose (head pose of the meta + this eye's measured offset) and field the picture was rendered for,
//   3. asks for a keyframe (CONTROL KEYFRAME) when the decoder or the reassembly lost sync.
// The video arrives on the compute client's session socket (compute_client's stream tap) -> stream_rx (reassembly, loss policy) -> sdec (AMediaCodec, async, low latency) -> Surface.
// Threads: the compute client's worker (rx tap: reassembly, feeding the decoder), the decoder's callbacks (record the output), xr-frame (client_frame, decoder / swapchain creation),
// the main thread (SDL events, the exit).
#ifdef SKY_XR
#include <android/log.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <SDL3/SDL.h>

#include <volk.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../../sshd/stream/stream_ui.h"
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "../platform/android_codec.h"
#include "../platform/android_decode.h"
#include "../../sshd/stream/compute_client.h"
#include "../../sshd/stream/devname.h"
#include "../../sshd/stream/player_settings.h"
#include "../../sshd/stream/save_sync.h"
#include "../../sshd/stream/save_journal.h"
#include "../../sshd/stream/save_pick.h"
#include "../../sshd/plan/plan.h"
#include "../../sshd/stream/stream_proto.h"
#include "../../sshd/stream/stream_rx.h"
#include "xr.h"
#include "xr_hud.h"
#include "xr_client.h"
#include "xr_poselog.h"
#include "xr_comfort.h"
#include "xr_place.h"
#include "xr_controls.h"
#include "xr_font5x7.h"
#include "xr_stream_audio.h"

#define NMETA 32
#define NHIST 12
#define TAG "skyxr"
#define STAT_MAX 262144

typedef struct { uint32_t id; StreamVideoMeta m; } MetaRec;
typedef struct { uint32_t id; StreamVideoMeta m; uint64_t t_ns; } Shown;

// Touch input (actions): the booleans, floats, sticks and the 4 pose spaces the POSE packet carries
enum { A_A, A_B, A_X, A_Y, A_L3, A_R3, A_MENU, A_BOOL_N };
enum { A_TRIG_L, A_TRIG_R, A_SQZ_L, A_SQZ_R, A_FLOAT_N };
enum { A_STICK_L, A_STICK_R, A_VEC_N };

static struct {
    char ip[64];
    char save_dir[480];
    char last_compute[COMPUTE_NAME_LEN];
    float meta_lag_ms;                   // how long a picture takes from the decoder's "rendered" to the compositor's latch
    ComputeClient *cl;
    // vulkan (the session's device)
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;                       // the session's queue (family qfam, index 0): the gpu sink submits on it under xr_queue_lock()
    uint32_t qfam;
    XrSession session;
    // the sink: 0 auto (the GPU sink, the Surface if it cannot be set up), 1 Surface (LARECOMP_SSHD_STREAM_SINK=surface), 3 GPU only (=gpu)
    int sink_mode;
    _Atomic bool sink_gpu;               // the picture comes through buffers into our own swapchain (on_decoded records nothing; upload_latest does)
    bool gpu_ready;                      // (frame thread) the gpu sink's swapchain / textures / pipelines exist
    _Atomic bool dec_dead;               // the decoder reported an error: the frame thread makes a new one
    bool warp_caps;                      // the HELLO asks for the depth strip (STREAM_CAP_DEPTH)
    // the gpu sink: two staging buffers (the decoder's thread fills one, the frame thread uploads the other), see xr_client_gpu.inc
    VkBuffer vbuf[2];
    VkDeviceMemory vmem[2];
    uint8_t *vmap[2];
    _Atomic int vbusy[2];                // 0 free, 1 being filled, 2 filled and waiting
    _Atomic int vready;                  // index + 1 of the newest filled buffer
    StreamVideoMeta vmeta[2];
    uint32_t vid[2];
    float vdec_ms[2];
    VkImage vimg[8];
    uint32_t vn;
    VkCommandPool vpool;
    VkCommandBuffer vcb;
    VkFence vfence;
    double cvt_ms_sum, up_ms_sum;
    uint64_t cvt_n, up_n, cpu_dropped, replaced;
    // the head's views for this frame's display time (the depth warp's current views; the picture-coverage measure's reference)
    float cur_p[2][3], cur_q[2][4], cur_fov[2][4];   // eye position / orientation (x y z w) / XrFovf (left right up down, radians)
    bool cur_ok;
    double pc_sum, pc_max, pc_reach_max, pc_reach_sum;   // the PICTURE's own coverage (edge_metric): share of the view the picture does not cover / farthest uncovered ray, degrees
    uint64_t pc_n, pc_bad;
    // the decoder and its Surface swapchain
    PFN_xrCreateSwapchainAndroidSurfaceKHR create_surf;
    XrSwapchain sc;
    jobject jsurf;
    ANativeWindow *win;
    int sc_w, sc_h;
    StreamDecoder *dec;
    pthread_mutex_t dec_mu;              // the decoder pointer and the size it was made for: the rx thread feeds it, the frame thread swaps it
    _Atomic int want_w, want_h;
    uint64_t dec_retry_ns;
    StreamRx *rx;
    pthread_mutex_t rx_mu;               // the receiver is made anew for every connection (the main thread); the frame thread reads its counters
    _Atomic bool asking;                 // the panel asks which game to play: the buttons answer it and do not reach the game
    _Atomic bool btn_a, btn_b;           // the right hand's A / B as of the last sync (answers to the panel)
    pthread_mutex_t mu;
    MetaRec meta[NMETA];
    Shown hist[NHIST];
    unsigned nhist;
    uint64_t last_shown_ns;
    uint32_t last_shown_id, decode_us;
    // the pose side
    uint32_t pose_seq, ctl_seq;
    uint32_t last_recenter;
    float off_p[2][3], off_q[2][4];     // each eye's pose in the head's frame
    bool off_ok;
    float view_q[2][4]; bool view_ok;  // each eye's orientation as the head has it NOW (fake-head turns included): the black-edge measure's reference
    double ub_sum, ub_worst; uint64_t ub_n, ub_any;   // black-edge measure since the last 1 s log: share of the view's rays the shown picture does not cover
    float fake_period_s;               // LARECOMP_SSHD_XR_FAKE_PERIOD_S: the sweep period of the fake head (default 10 s; the ghost test uses a fast move-sweep)
    float fake_rate_dps;               // LARECOMP_SSHD_XR_FAKE_YAW_RATE: the head turns about the vertical at this rate (the headset lies still)
    XrFovf eye_fov[2]; bool fov_ok;    // each eye's field from xrLocateViews, told to the host (STREAM_OP_FOV_*) so it renders with it
    uint64_t last_fov_ns;
    float last_head_p[3], last_head_q[4]; bool last_head_ok;   // the newest real head pose (used when a picture carries no valid pose)
    _Atomic bool need_key;
    uint64_t last_key_req_ns, last_stats_ns;
    // the 1 s log
    uint64_t log_ns, shown_last, poses_sent, poses_last;
    double decode_ms_sum, pose_age_sum;
    uint64_t decode_n, pose_age_n, shown_frames;
    _Atomic bool running;
    // controllers
    XrActionSet set;
    XrAction bools[A_BOOL_N], floats[A_FLOAT_N], vecs[A_VEC_N], aim[2], grip[2], haptic[2];
    _Atomic uint32_t hap_amp_pm[2], hap_ms[2]; _Atomic float hap_freq[2];   // rumble pulses from the host (STREAM_T_HAPTIC), applied by the frame thread
    uint64_t hap_count;
    XrSpace aim_space[2], grip_space[2];
    bool in_ready, in_tried;
    // test aids, of the STREAMING CLIENT only (the headset's own game, start menu and map never read them): a fake head (LARECOMP_SSHD_XR_FAKEHEAD) and a synthetic controller script (LARECOMP_SSHD_XRCTL_SCRIPT) sent to the host in place of the real ones
    int fake_head;                       // 0 off, 1 yaw-sweep, 2 pitch-sweep, 3 move-sweep, 4 yaw-rate, 5 level
    uint64_t fake_t0_ns;
    XrCtlScript *script;
    uint64_t script_t0_ns, script_delay_ns, first_shown_ns;
    bool script_loop, script_logged;
    // latency statistics (all pictures since the first one): pose -> picture on the Surface (the headset's own clock), decode time
    float *age_ms, *dec_ms;
    unsigned nstat, stat_mark;
    uint64_t stat_ns, stat_t0_ns, stat_rx0, stat_lost0;
} C = {.mu = PTHREAD_MUTEX_INITIALIZER, .dec_mu = PTHREAD_MUTEX_INITIALIZER};

static uint64_t mono_ns(void) { return codec_now_ns(); }
static uint64_t dns(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }   // (an unsigned difference that cannot wrap: else "NO PICTURE FOR 18446744074 S")
static void clog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void clog(const char *fmt, ...) {
    char s[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, TAG, "[client] %s", s);
    fprintf(stderr, "[client] %s\n", s);
}
static bool xok(XrResult r, const char *what) {
    if (XR_SUCCEEDED(r)) return true;
    clog("%s failed (XrResult %d)", what, (int)r);
    return false;
}

// ---- small quaternion helpers (x y z w)
static void q_mul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void q_rot(const float q[4], const float v[3], float out[3]) {
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    out[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    out[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    out[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}
// Test aid (fake head "level"): a quad placed for that head, shown where that head would see it, so a screenshot of a headset lying any way tells whether
// it is upright.
static void level_view(const XrClientCtx *c, XrCompositionLayerQuad *quad) {
    if (C.fake_head != 5 || !C.last_head_ok) return;
    const float *h = C.last_head_q, back[4] = {-h[0], -h[1], -h[2], h[3]};
    const float pq[4] = {quad->pose.orientation.x, quad->pose.orientation.y, quad->pose.orientation.z, quad->pose.orientation.w};
    const float d[3] = {quad->pose.position.x - C.last_head_p[0], quad->pose.position.y - C.last_head_p[1], quad->pose.position.z - C.last_head_p[2]};
    float rq[4], rp[3];
    q_mul(back, pq, rq);
    q_rot(back, d, rp);
    quad->space = c->view;
    quad->pose = (XrPosef){{rq[0], rq[1], rq[2], rq[3]}, {rp[0], rp[1], rp[2]}};
}
static void q_conj(const float q[4], float o[4]) { o[0] = -q[0], o[1] = -q[1], o[2] = -q[2], o[3] = q[3]; }
static float q_angle_deg(const float a[4], const float b[4]) {
    float d = fabsf(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    return 2.0f * acosf(d > 1.0f ? 1.0f : d) * 57.29578f;
}

// (seen in the sister project: the frame thread stopped for good at the first decoded picture on a Quest 3S) where the frame thread is, and since when; the rx thread says so when it
// has not moved for 2 s
static _Atomic(const char *) s_where = "start";
static _Atomic uint64_t s_where_ns;
#define WHERE(x) (atomic_store(&s_where, (x)), atomic_store(&s_where_ns, mono_ns()))
static void where_watch(void) {
    static _Atomic uint64_t last;
    uint64_t t = mono_ns(), w = atomic_load(&s_where_ns), l = atomic_load(&last);
    if (w && t > w && t - w > 2000000000ull && dns(t, l) > 1000000000ull) { atomic_store(&last, t); clog("frame thread has been at \"%s\" for %.1f s", atomic_load(&s_where), (double)(t - w) / 1e9); }
}

// ================================================================== receive: stream_rx -> decoder -> Surface
static void rx_tap(void *ctx, const StreamHdr *hd, const uint8_t *pl, size_t n) {   // (the compute client's worker thread, its lock held)
    (void)ctx;
    where_watch();
    if (hd->type == STREAM_T_HAPTIC) {   // a rumble pulse for one hand: kept for the frame thread (the XR calls belong to it)
        StreamHaptic hp;
        if (stream_unpack_haptic(pl, n, &hp) == STREAM_OK) {
            atomic_store(&C.hap_freq[hp.hand], hp.freq_hz), atomic_store(&C.hap_ms[hp.hand], hp.duration_ms ? hp.duration_ms : 1);
            atomic_store(&C.hap_amp_pm[hp.hand], (uint32_t)(hp.amplitude * 1000.0f) + 1);   // (+1: 0 means no pulse pending)
        }
    } else if (hd->type == STREAM_T_VIDEO) stream_rx_packet(C.rx, hd, pl, n, mono_ns());
    else if (hd->type == STREAM_T_AUDIO) xr_stream_audio_rx(hd, pl, n);
}
static void on_need_key(void *ctx, const char *why) {
    (void)ctx;
    atomic_store(&C.need_key, true);
    static uint64_t last;
    uint64_t t = mono_ns();
    if (t - last > 1000000000ull) last = t, clog("keyframe requested (%s)", why);
}
static void on_frame(void *ctx, uint32_t id, int key, const StreamVideoMeta *m, const uint8_t *d, size_t n, uint64_t done_ns) {
    (void)ctx, (void)key, (void)done_ns;
    // the CODED height: a picture with a depth strip decodes to the colour (meta.height rows) with the strip under it, the strip's rows padded to 16 (host: strip_rows = (EH/4 + 15) & ~15;
    // 1296 + 336 = 1632); meta.width / height are the colour's (the sister project did the same, 2208 + 560 = 2768)
    bool depth = m->depth_w && m->near_m > 0.0f;
    int fh = depth ? m->height + ((m->depth_h + 15) & ~15) : m->height;
    static bool depth_seen, flat_seen;
    if (depth && !depth_seen) depth_seen = true, clog("depth strip seen: meta depth %ux%u per eye, near %.2f m, colour %ux%u, coded %dx%d", (unsigned)m->depth_w, (unsigned)m->depth_h, (double)m->near_m, (unsigned)m->width, (unsigned)m->height, (int)m->width, fh);
    if (!depth && !flat_seen) flat_seen = true, clog("picture without a depth strip: colour %ux%u%s", (unsigned)m->width, (unsigned)m->height, C.warp_caps ? " (depth was asked for: the host sends none yet, or not for this picture)" : "");
    pthread_mutex_lock(&C.dec_mu);
    if (!C.dec || atomic_load(&C.dec_dead) || m->width != C.sc_w || fh != C.sc_h) {   // the decoder and its sink are made by the frame thread for this size; a keyframe is asked for then
        pthread_mutex_unlock(&C.dec_mu);
        atomic_store(&C.want_w, m->width), atomic_store(&C.want_h, fh);
        return;
    }
    pthread_mutex_lock(&C.mu);
    C.meta[id % NMETA] = (MetaRec){id, *m};
    pthread_mutex_unlock(&C.mu);
    int r = sdec_feed(C.dec, d, n, id);
    pthread_mutex_unlock(&C.dec_mu);
    if (r <= 0) stream_rx_need_key(C.rx, r == 0 ? "no free decoder input" : "decoder failing", mono_ns());
}
static void on_decoded(void *ctx, uint32_t id, uint64_t queued_ns, uint64_t out_ns, int rendered) {   // (the decoder's thread) the picture is on the Surface
    (void)ctx;
    if (!rendered || atomic_load(&C.sink_gpu)) return;   // (the gpu sink records a picture when it is uploaded: xr_client_gpu.inc)
    pthread_mutex_lock(&C.mu);
    MetaRec *r = &C.meta[id % NMETA];
    if (r->id == id) {
        Shown s = {id, r->m, out_ns};
        C.hist[C.nhist++ % NHIST] = s;
        C.last_shown_ns = out_ns, C.last_shown_id = id;
        if (queued_ns) {
            C.decode_us = (uint32_t)(dns(out_ns, queued_ns) / 1000);
            C.decode_ms_sum += (double)dns(out_ns, queued_ns) / 1e6, C.decode_n++;
        }
        if (r->m.pose_ts_ns) C.pose_age_sum += (double)dns(out_ns, r->m.pose_ts_ns) / 1e6, C.pose_age_n++;   // (the headset's POSE t_ns is on this same monotonic clock)
        if (C.age_ms && C.nstat < STAT_MAX && r->m.pose_ts_ns && queued_ns) C.age_ms[C.nstat] = (float)((double)dns(out_ns, r->m.pose_ts_ns) / 1e6), C.dec_ms[C.nstat] = (float)((double)dns(out_ns, queued_ns) / 1e6), C.nstat++;
        if (!C.first_shown_ns) C.first_shown_ns = out_ns, C.stat_t0_ns = out_ns;
        C.shown_frames++;
    }
    pthread_mutex_unlock(&C.mu);
}
static void on_decoder_error(void *ctx, const char *what) {
    (void)ctx;
    clog("decoder error: %s", what);
    atomic_store(&C.dec_dead, true);   // the frame thread makes a new decoder at the next frame's size (on_frame asks for it)
    C.dec_retry_ns = mono_ns() + 1000000000ull;
}

typedef struct { XrSwapchain sc; jobject jsurf; ANativeWindow *win; StreamDecoder *dec; int w, h; } Video;
static void video_free(Video *v) {
    if (v->dec) sdec_destroy(v->dec);
    if (v->win) ANativeWindow_release(v->win);
    if (v->sc) {
        xr_queue_lock();
        xrDestroySwapchain(v->sc);
        xr_queue_unlock();
    }
    if (v->jsurf) {
        JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
        if (env) (*env)->DeleteGlobalRef(env, v->jsurf);
    }
    memset(v, 0, sizeof *v);
}

// ---- the last picture stays up across a stream restart. The host opens a new encoder at every menu open / close (a stereo eye pair against one flat mono picture: a new size), and the
// swapchain + decoder of the new size have no picture until the host's next keyframe is decoded: without this the headset is BLACK for that time. So the old swapchain is kept
// (its last released image is still there) and its last layer is submitted again, unchanged, until the new one has a picture (or HOLD_MAX_NS). A projection layer carries the pose it
// was drawn for, so the compositor keeps it steady under head turns. LARECOMP_SSHD_STREAM_HOLD=0: the old behaviour (black until the new picture).
#define HOLD_MAX_NS 2500000000ull
#define QUIET_LOST_MS 5000   // nothing from the compute for this long: "connection lost" (the session itself is given up much later, compute_client.c)
static struct {
    XrSwapchain sc;                  // the old swapchain, while it is held (0: nothing held)
    XrCompositionLayerProjection proj;
    XrCompositionLayerProjectionView pv[2];
    XrCompositionLayerQuad quad;
    int kind;                        // what was submitted last: 0 nothing, 1 the projection layer, 2 the flat quad
    int held;                        // the kind being held (0: none)
    uint64_t until_ns, drop_ns;      // give up at; (after the new picture) destroy the old swapchain at
    uint64_t gap_t0, black_t0;       // the measure: the size change seen at; black frames counted from
    uint64_t last_pic_ns;            // the old stream's last picture
    uint32_t held_frames, black_frames;
} H;
static bool hold_wanted(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_STREAM_HOLD"); on = !(e && !atoi(e)); }
    return on;
}
static void hold_drop(void) {
    if (H.sc) { xr_queue_lock(); xrDestroySwapchain(H.sc); xr_queue_unlock(); H.sc = XR_NULL_HANDLE; }
    H.held = 0, H.until_ns = H.drop_ns = 0;
}

#include "xr_client_gpu.inc"

// The Surface swapchain and the decoder for a w x h picture. The sister project found on a Quest 3 that the runtime accepts the create info when
// format, sampleCount, faceCount, arraySize and mipCount are ALL 0 (the XR_KHR_android_surface_swapchain text); a variant with usage SAMPLED|COLOR_ATTACHMENT is tried next.
static bool video_create_surface(const XrClientCtx *c, int w, int h) {
    if (!xr_client_has_surface_swapchain()) { clog("XR_KHR_android_surface_swapchain is not enabled: no way to show the decoded picture"); return false; }
    if (!C.create_surf && !xok(xrGetInstanceProcAddr(c->inst, "xrCreateSwapchainAndroidSurfaceKHR", (PFN_xrVoidFunction *)&C.create_surf), "xrGetInstanceProcAddr(xrCreateSwapchainAndroidSurfaceKHR)")) return false;
    static const struct { XrSwapchainUsageFlags usage; const char *name; } tries[] = {
        {0, "all zeros: format, sampleCount, faceCount, arraySize, mipCount, usageFlags"},
        {XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT, "all zeros, usageFlags SAMPLED|COLOR_ATTACHMENT"},
    };
    Video nv;
    memset(&nv, 0, sizeof nv);
    bool made = false;
    for (unsigned i = 0; i < sizeof tries / sizeof *tries && !made; i++) {
        XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = tries[i].usage;
        ci.width = (uint32_t)w, ci.height = (uint32_t)h;   // (format, sampleCount, faceCount, arraySize, mipCount stay 0)
        jobject surf = NULL;
        xr_queue_lock();
        XrResult r = C.create_surf(c->session, &ci, &nv.sc, &surf);
        xr_queue_unlock();
        clog("xrCreateSwapchainAndroidSurfaceKHR %dx%d (%s): %d%s", w, h, tries[i].name, (int)r, XR_SUCCEEDED(r) ? " (taken)" : "");
        if (XR_SUCCEEDED(r) && surf) {
            JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
            nv.jsurf = env ? (*env)->NewGlobalRef(env, surf) : NULL;
            nv.win = env ? ANativeWindow_fromSurface(env, surf) : NULL;
            made = nv.win != NULL;
            if (!made) clog("ANativeWindow_fromSurface gave nothing");
        }
        if (!made) video_free(&nv);
    }
    if (!made) return false;
    uint32_t n = 0;
    XrResult er = xrEnumerateSwapchainImages(nv.sc, 0, &n, NULL);
    clog("surface swapchain: %dx%d, xrEnumerateSwapchainImages -> %d (%u images)", w, h, (int)er, n);
    StreamAck ack;
    int fps = compute_client_ack(C.cl, &ack) == 0 && ack.fps ? ack.fps : 60;   // (before dec_mu: the compute client's lock is taken in there)
    char err[128] = "";
    StreamDecoderCfg dc = {.on_output = on_decoded, .on_error = on_decoder_error};
    nv.dec = sdec_create(&dc, nv.win, w, h, fps, err, sizeof err);
    if (!nv.dec) { clog("decoder not made: %s", err); video_free(&nv); return false; }
    nv.w = w, nv.h = h;
    pthread_mutex_lock(&C.dec_mu);   // the swap: the rx thread feeds the old decoder up to here, the new one from here
    Video old = {C.sc, C.jsurf, C.win, C.dec, C.sc_w, C.sc_h};
    C.sc = nv.sc, C.jsurf = nv.jsurf, C.win = nv.win, C.dec = nv.dec, C.sc_w = w, C.sc_h = h;
    atomic_store(&C.sink_gpu, false);   // (on_decoded records the pictures of the Surface)
    atomic_store(&C.dec_dead, false);
    pthread_mutex_unlock(&C.dec_mu);
    video_free(&old);
    pthread_mutex_lock(&C.mu);
    C.nhist = 0;   // (pictures of the old Surface are not on the new one)
    pthread_mutex_unlock(&C.mu);
    clog("decoder %s ready for %dx%d (%d fps stream): its output Surface is the OpenXR swapchain", sdec_codec_name(C.dec), w, h, fps);
    pthread_mutex_lock(&C.rx_mu), stream_rx_resync(C.rx), pthread_mutex_unlock(&C.rx_mu);
    atomic_store(&C.need_key, true);
    return true;
}

// Which sink. Default: the GPU sink (the Surface sink gives "jagged" head turns). The Surface swapchain is latched by the compositor at ITS time, so a picture that lands between
// our pick and the latch is shown with the previous picture's pose (1-4 degrees of pose error, shake rms about 2 deg at 90 deg/s); the gpu sink's swapchain image is ours, so every
// layer carries exactly the pose its pixels were drawn for (cost on a Quest 3S: copy 0.8 ms, draw + upload 1.3 ms, same shown fps). LARECOMP_SSHD_STREAM_SINK=surface brings
// the Surface path back; if the gpu sink cannot be set up the Surface is tried (unless =gpu).
static bool video_create(const XrClientCtx *c, int w, int h) {
    if (C.sink_mode == 1) { clog("sink: surface (LARECOMP_SSHD_STREAM_SINK=surface)"); return video_create_surface(c, w, h); }
    if (video_create_gpu(c, w, h)) return true;
    if (C.sink_mode == 3) return false;
    clog("the gpu sink could not be made: trying the Surface swapchain");
    gpu_teardown();   // (its views / framebuffers look at the swapchain the Surface path replaces)
    atomic_store(&C.sink_gpu, false);
    return video_create_surface(c, w, h);
}

// ================================================================== controllers (Touch actions) and the POSE packet
static XrPath xpath(XrInstance inst, const char *s) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(inst, s, &p);
    return p;
}
static XrAction make_action(const char *name, const char *loc, XrActionType t) {
    XrActionCreateInfo ci = {XR_TYPE_ACTION_CREATE_INFO};
    snprintf(ci.actionName, sizeof ci.actionName, "%s", name);
    snprintf(ci.localizedActionName, sizeof ci.localizedActionName, "%s", loc);
    ci.actionType = t;
    XrAction a = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateAction(C.set, &ci, &a))) clog("xrCreateAction(%s) failed", name);
    return a;
}
// The oculus/touch_controller profile (the Quest 3's Touch Plus controllers are served through it). Runs once, from the frame thread, before the first sync.
static void input_setup(const XrClientCtx *c) {
    C.in_tried = true;
    XrActionSetCreateInfo si = {XR_TYPE_ACTION_SET_CREATE_INFO};
    snprintf(si.actionSetName, sizeof si.actionSetName, "stream");
    snprintf(si.localizedActionSetName, sizeof si.localizedActionSetName, "Stream controls");
    if (!xok(xrCreateActionSet(c->inst, &si, &C.set), "xrCreateActionSet")) return;
    static const char *const bn[A_BOOL_N] = {"a", "b", "x", "y", "l3", "r3", "menu"};
    for (int i = 0; i < A_BOOL_N; i++) C.bools[i] = make_action(bn[i], bn[i], XR_ACTION_TYPE_BOOLEAN_INPUT);
    static const char *const fn[A_FLOAT_N] = {"trigger_l", "trigger_r", "squeeze_l", "squeeze_r"};
    for (int i = 0; i < A_FLOAT_N; i++) C.floats[i] = make_action(fn[i], fn[i], XR_ACTION_TYPE_FLOAT_INPUT);
    C.vecs[A_STICK_L] = make_action("stick_l", "Left stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    C.vecs[A_STICK_R] = make_action("stick_r", "Right stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    C.aim[0] = make_action("aim_l", "Left aim", XR_ACTION_TYPE_POSE_INPUT);
    C.aim[1] = make_action("aim_r", "Right aim", XR_ACTION_TYPE_POSE_INPUT);
    C.grip[0] = make_action("grip_l", "Left grip", XR_ACTION_TYPE_POSE_INPUT);
    C.grip[1] = make_action("grip_r", "Right grip", XR_ACTION_TYPE_POSE_INPUT);
    C.haptic[0] = make_action("haptic_l", "Left rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    C.haptic[1] = make_action("haptic_r", "Right rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    const struct { XrAction a; const char *p; } b[] = {
        {C.bools[A_A], "/user/hand/right/input/a/click"},          {C.bools[A_B], "/user/hand/right/input/b/click"},
        {C.bools[A_X], "/user/hand/left/input/x/click"},           {C.bools[A_Y], "/user/hand/left/input/y/click"},
        {C.bools[A_L3], "/user/hand/left/input/thumbstick/click"}, {C.bools[A_R3], "/user/hand/right/input/thumbstick/click"},
        {C.bools[A_MENU], "/user/hand/left/input/menu/click"},
        {C.floats[A_TRIG_L], "/user/hand/left/input/trigger/value"}, {C.floats[A_TRIG_R], "/user/hand/right/input/trigger/value"},
        {C.floats[A_SQZ_L], "/user/hand/left/input/squeeze/value"},  {C.floats[A_SQZ_R], "/user/hand/right/input/squeeze/value"},
        {C.vecs[A_STICK_L], "/user/hand/left/input/thumbstick"},     {C.vecs[A_STICK_R], "/user/hand/right/input/thumbstick"},
        {C.aim[0], "/user/hand/left/input/aim/pose"},   {C.aim[1], "/user/hand/right/input/aim/pose"},
        {C.grip[0], "/user/hand/left/input/grip/pose"}, {C.grip[1], "/user/hand/right/input/grip/pose"},
        {C.haptic[0], "/user/hand/left/output/haptic"}, {C.haptic[1], "/user/hand/right/output/haptic"},
    };
    XrActionSuggestedBinding sb[sizeof b / sizeof *b];
    for (size_t i = 0; i < sizeof b / sizeof *b; i++) sb[i] = (XrActionSuggestedBinding){b[i].a, xpath(c->inst, b[i].p)};
    XrInteractionProfileSuggestedBinding ib = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    ib.interactionProfile = xpath(c->inst, "/interaction_profiles/oculus/touch_controller");
    ib.suggestedBindings = sb;
    ib.countSuggestedBindings = (uint32_t)(sizeof sb / sizeof *sb);
    if (!xok(xrSuggestInteractionProfileBindings(c->inst, &ib), "xrSuggestInteractionProfileBindings")) return;
    XrSessionActionSetsAttachInfo ai = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &C.set;
    if (!xok(xrAttachSessionActionSets(c->session, &ai), "xrAttachSessionActionSets")) return;
    for (int h = 0; h < 2; h++) {   // (an action space needs the attach first)
        XrActionSpaceCreateInfo asi = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
        asi.poseInActionSpace.orientation.w = 1;
        asi.action = C.aim[h];
        if (XR_FAILED(xrCreateActionSpace(c->session, &asi, &C.aim_space[h]))) C.aim_space[h] = XR_NULL_HANDLE;
        asi.action = C.grip[h];
        if (XR_FAILED(xrCreateActionSpace(c->session, &asi, &C.grip_space[h]))) C.grip_space[h] = XR_NULL_HANDLE;
    }
    C.in_ready = true;
    clog("controller actions ready (oculus/touch_controller: sticks, A/B/X/Y, triggers, grips, stick clicks, menu, aim + grip poses)");
}
static bool get_bool(const XrClientCtx *c, XrAction a) {
    XrActionStateBoolean s = {XR_TYPE_ACTION_STATE_BOOLEAN};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    return XR_SUCCEEDED(xrGetActionStateBoolean(c->session, &gi, &s)) && s.isActive && s.currentState;
}
static float get_float(const XrClientCtx *c, XrAction a) {
    XrActionStateFloat s = {XR_TYPE_ACTION_STATE_FLOAT};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    return XR_SUCCEEDED(xrGetActionStateFloat(c->session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
}
static void get_vec(const XrClientCtx *c, XrAction a, float *x, float *y) {
    XrActionStateVector2f s = {XR_TYPE_ACTION_STATE_VECTOR2F};
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    *x = *y = 0;
    if (XR_SUCCEEDED(xrGetActionStateVector2f(c->session, &gi, &s)) && s.isActive) *x = s.currentState.x, *y = s.currentState.y;
}
// A pose action space in the base space with its velocities (grip: the hand's motion for the sword; aim: the pointing ray).
static bool locate_pose(XrSpace sp, const XrClientCtx *c, StreamPose *p, float lin[3], float ang[3]) {
    if (sp == XR_NULL_HANDLE) return false;
    XrSpaceVelocity vel = {XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION, &vel};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_FAILED(xrLocateSpace(sp, c->base, c->display, &loc)) || (loc.locationFlags & need) != need) return false;
    *p = (StreamPose){{loc.pose.position.x, loc.pose.position.y, loc.pose.position.z},
                      {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w}};
    if (lin && (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) lin[0] = vel.linearVelocity.x, lin[1] = vel.linearVelocity.y, lin[2] = vel.linearVelocity.z;
    if (ang && (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT)) ang[0] = vel.angularVelocity.x, ang[1] = vel.angularVelocity.y, ang[2] = vel.angularVelocity.z;
    return true;
}

// test driver: while <data root>/xrdrive.txt exists ("<id> <hold ms> <u> <v> <words>"), its words a / b hold those buttons for the panel's questions
static void drive_answers(uint64_t now) {
    static unsigned tick;
    static int id, which;
    static uint64_t until;
    if (tick++ % 6 == 0) {
        FILE *f = fopen("xrdrive.txt", "r");
        if (!f) { which = 0; return; }
        char line[160] = "";
        int n = 0, ms = 0, used = 0;
        float u, v;
        if (fgets(line, sizeof line, f) && sscanf(line, "%d %d %f %f %n", &n, &ms, &u, &v, &used) >= 4 && n != id) {
            id = n, until = now + (uint64_t)ms * 1000000ull;
            char words[180];
            snprintf(words, sizeof words, " %.*s ", (int)strcspn(line + used, "\r\n"), line + used);
            which = strstr(words, " a ") ? 1 : strstr(words, " b ") ? 2 : 0;
        }
        fclose(f);
    }
    if (which && now < until) atomic_store(which == 1 ? &C.btn_a : &C.btn_b, true);
}
static void send_pose(const XrClientCtx *c, uint64_t now) {
    StreamPoseMsg m;
    memset(&m, 0, sizeof m);
    m.t_ns = now;
    pthread_mutex_lock(&C.mu);
    m.last_frame_id = C.last_shown_id, m.decode_us = C.decode_us > 65535 ? 65535 : (uint16_t)C.decode_us;
    pthread_mutex_unlock(&C.mu);
    // head
    XrSpaceVelocity sv = {XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION, &sv};
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    bool head_ok = XR_SUCCEEDED(xrLocateSpace(c->view, c->base, c->display, &hl)) && (hl.locationFlags & need) == need;
    if (head_ok) {
        m.flags |= STREAM_POSE_HEAD_VALID;
        C.last_head_ok = true, C.last_head_p[0] = hl.pose.position.x, C.last_head_p[1] = hl.pose.position.y, C.last_head_p[2] = hl.pose.position.z;
        C.last_head_q[0] = hl.pose.orientation.x, C.last_head_q[1] = hl.pose.orientation.y, C.last_head_q[2] = hl.pose.orientation.z, C.last_head_q[3] = hl.pose.orientation.w;
        m.head = (StreamPose){{hl.pose.position.x, hl.pose.position.y, hl.pose.position.z}, {hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w}};
        xr_pose_log(m.head.p[0], m.head.p[1], m.head.p[2], m.head.q[0], m.head.q[1], m.head.q[2], m.head.q[3]);
        if (sv.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) m.lin_vel[0] = sv.linearVelocity.x, m.lin_vel[1] = sv.linearVelocity.y, m.lin_vel[2] = sv.linearVelocity.z;
        if (sv.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) m.ang_vel[0] = sv.angularVelocity.x, m.ang_vel[1] = sv.angularVelocity.y, m.ang_vel[2] = sv.angularVelocity.z;
    }
    // the eyes (their offsets from the head: the picture's views are rebuilt from the head pose it was rendered for)
    XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = c->display;
    li.space = c->base;
    XrViewState vs = {XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t nv = 0;
    const XrViewStateFlags vneed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    bool views_ok = XR_SUCCEEDED(xrLocateViews(c->session, &li, &vs, 2, &nv, v)) && nv == 2 && (vs.viewStateFlags & vneed) == vneed;
    if (views_ok) {
        m.flags |= STREAM_POSE_EYES;
        float hq[4] = {m.head.q[0], m.head.q[1], m.head.q[2], m.head.q[3]}, hc[4];
        q_conj(hq, hc);
        for (int i = 0; i < 2; i++) {
            const XrPosef *e = &v[i].pose;
            m.eye[i] = (StreamPose){{e->position.x, e->position.y, e->position.z}, {e->orientation.x, e->orientation.y, e->orientation.z, e->orientation.w}};
            if (head_ok) {
                float d[3] = {e->position.x - m.head.p[0], e->position.y - m.head.p[1], e->position.z - m.head.p[2]}, eq[4] = {e->orientation.x, e->orientation.y, e->orientation.z, e->orientation.w};
                q_rot(hc, d, C.off_p[i]);
                q_mul(hc, eq, C.off_q[i]);
            }
        }
        if (head_ok) C.off_ok = true;
        C.eye_fov[0] = v[0].fov, C.eye_fov[1] = v[1].fov, C.fov_ok = true;
        for (int i = 0; i < 2; i++) C.view_q[i][0] = v[i].pose.orientation.x, C.view_q[i][1] = v[i].pose.orientation.y, C.view_q[i][2] = v[i].pose.orientation.z, C.view_q[i][3] = v[i].pose.orientation.w;
        C.view_ok = true;
    }
    if (c->recenter != C.last_recenter) C.last_recenter = c->recenter, m.flags |= STREAM_POSE_RECENTERED;
    // controllers
    if (!C.in_tried) input_setup(c);
    if (C.in_ready) {
        XrActiveActionSet as = {C.set, XR_NULL_PATH};
        XrActionsSyncInfo sy = {XR_TYPE_ACTIONS_SYNC_INFO};
        sy.countActiveActionSets = 1;
        sy.activeActionSets = &as;
        bool synced = xrSyncActions(c->session, &sy) == XR_SUCCESS;
        atomic_store(&C.btn_a, synced && get_bool(c, C.bools[A_A]));
        atomic_store(&C.btn_b, synced && get_bool(c, C.bools[A_B]));
        drive_answers(now);
        if (synced) {   // (XR_SESSION_NOT_FOCUSED is another success code: the states are inactive, nothing is pressed)
            m.ctl[0].buttons = (get_bool(c, C.bools[A_X]) ? STREAM_BTN_A_X : 0u) | (get_bool(c, C.bools[A_Y]) ? STREAM_BTN_B_Y : 0u) |
                               (get_bool(c, C.bools[A_L3]) ? STREAM_BTN_STICK : 0u) | (get_bool(c, C.bools[A_MENU]) ? STREAM_BTN_MENU : 0u);
            m.ctl[1].buttons = (get_bool(c, C.bools[A_A]) ? STREAM_BTN_A_X : 0u) | (get_bool(c, C.bools[A_B]) ? STREAM_BTN_B_Y : 0u) |
                               (get_bool(c, C.bools[A_R3]) ? STREAM_BTN_STICK : 0u);
            for (int h = 0; h < 2; h++) {
                m.ctl[h].trigger = get_float(c, C.floats[h ? A_TRIG_R : A_TRIG_L]);
                m.ctl[h].squeeze = get_float(c, C.floats[h ? A_SQZ_R : A_SQZ_L]);
                get_vec(c, C.vecs[h ? A_STICK_R : A_STICK_L], &m.ctl[h].stick_x, &m.ctl[h].stick_y);
            }
        }
        for (int h = 0; h < 2; h++) {
            StreamController *k = &m.ctl[h];
            bool g = locate_pose(C.grip_space[h], c, &k->grip, k->lin_vel, k->ang_vel);
            bool a = locate_pose(C.aim_space[h], c, &k->aim, NULL, NULL);
            if (!a && g) k->aim = k->grip;
            if (g || a) m.flags |= h ? STREAM_POSE_R_VALID : STREAM_POSE_L_VALID;
        }
    }
    // the synthetic controller script replaces the hands (nobody holds them): the script's head is at 1.65 m, its hands move relative to it, so shift them to the real head
    if (C.script && C.first_shown_ns && now >= C.first_shown_ns + C.script_delay_ns) {
        if (!C.script_t0_ns) C.script_t0_ns = now, clog("xrctl script starts (%.1f s long%s)", xr_controls_script_end_ms(C.script) / 1000.0, C.script_loop ? ", looping" : "");
        double t = (double)(now - C.script_t0_ns) / 1e6, end = xr_controls_script_end_ms(C.script) + 1000.0;
        if (C.script_loop) t = fmod(t, end);
        if (t < end) {
            StreamPoseMsg sp;
            xr_controls_script_pose(C.script, t, &sp);
            static const float SH[3] = {0, 1.65f, 0};
            for (int hh = 0; hh < 2; hh++) {
                m.ctl[hh] = sp.ctl[hh];
                for (int j = 0; j < 3; j++) m.ctl[hh].aim.p[j] += m.head.p[j] - SH[j], m.ctl[hh].grip.p[j] += m.head.p[j] - SH[j];
            }
            m.flags = (uint16_t)((m.flags & ~(STREAM_POSE_L_VALID | STREAM_POSE_R_VALID)) | (sp.flags & (STREAM_POSE_L_VALID | STREAM_POSE_R_VALID)));
            if (!C.script_logged) C.script_logged = true;
        } else if (C.script_t0_ns && C.script_logged) {
            C.script_logged = false, C.script = NULL, clog("xrctl script done");
        }
    }
    // the fake head: what is SENT is swept (yaw +-40 deg / pitch +-20 deg / x +-0.3 m, 10 s period); the eye offsets above came from the real eyes and stay
    if (C.fake_head && (m.flags & STREAM_POSE_HEAD_VALID)) {
        double ts = (double)(now - C.fake_t0_ns) / 1e9, sn = sin(ts * 6.2831853 / (double)(C.fake_period_s > 0 ? C.fake_period_s : 10.0f));
        float a = (C.fake_head == 1 ? 40.0f : 20.0f) * 0.0174533f * (float)sn, r[4] = {0, 0, 0, 1}, o[4];
        float rate_rad = 0;   // the angular velocity the host is told (rad/s about up): the sweep's derivative, or the constant rate of the yaw-rate test
        if (C.fake_head == 1) rate_rad = 40.0f * 0.0174533f * (float)(cos(ts * 6.2831853 / 10.0) * 6.2831853 / 10.0);
        if (C.fake_head == 4) a = fmodf((float)(ts * (double)C.fake_rate_dps * 0.0174533), 6.2831853f), rate_rad = C.fake_rate_dps * 0.0174533f;
        if (C.fake_head == 1 || C.fake_head == 4) r[1] = sinf(a * 0.5f), r[3] = cosf(a * 0.5f);
        if (C.fake_head == 5) {   // a level head in the heading of the real one, however the headset lies
            const float yaw = xr_place_heading(m.head.q), level[4] = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)}, back[4] = {-m.head.q[0], -m.head.q[1], -m.head.q[2], m.head.q[3]};
            q_mul(level, back, r);
        }
        if (rate_rad != 0) m.ang_vel[0] = 0, m.ang_vel[1] = rate_rad, m.ang_vel[2] = 0;
        else if (C.fake_head == 2) r[0] = sinf(a * 0.5f), r[3] = cosf(a * 0.5f);
        if (C.fake_head == 3) {
            m.head.p[0] += 0.3f * (float)sn;
            for (int i = 0; i < 2; i++) m.eye[i].p[0] += 0.3f * (float)sn;
        } else {
            float hp[3] = {m.head.p[0], m.head.p[1], m.head.p[2]};
            if (C.fake_head == 1 || C.fake_head >= 4) q_mul(r, m.head.q, o); else q_mul(m.head.q, r, o);
            memcpy(m.head.q, o, sizeof o);
            if (C.fake_head == 5) memcpy(C.last_head_q, o, sizeof o);   // (the flat screen is placed for this head too)
            for (int i = 0; i < 2; i++) {   // (the eyes turn about the head, yaw about the world up through it)
                float d[3] = {m.eye[i].p[0] - hp[0], m.eye[i].p[1] - hp[1], m.eye[i].p[2] - hp[2]}, rd[3];
                q_rot(r, d, rd);
                for (int j = 0; j < 3; j++) m.eye[i].p[j] = hp[j] + rd[j];
                if (C.fake_head == 1 || C.fake_head >= 4) q_mul(r, m.eye[i].q, o); else q_mul(m.eye[i].q, r, o);
                memcpy(m.eye[i].q, o, sizeof o);
            }
        }
        static uint64_t lastlog;
        if (now - lastlog > 1000000000ull) lastlog = now, clog("fake head %s: sent yaw/pitch/x offset %.1f (deg or m, sweep phase %.2f)", C.fake_head == 1 ? "yaw-sweep" : C.fake_head == 2 ? "pitch-sweep" : C.fake_head == 4 ? "yaw-rate" : "move-sweep", C.fake_head == 3 ? 0.3 * sn : (double)(a / 0.0174533f), sn);
    }
    if (C.fake_head && (m.flags & STREAM_POSE_EYES)) {   // (the head as the host is told it is = the view the black-edge measure compares the picture with)
        for (int i = 0; i < 2; i++) memcpy(C.view_q[i], m.eye[i].q, sizeof C.view_q[i]);
    }
    if (views_ok) {   // the head's eyes for THIS frame's display time (after the fake head's turn, if any: the poses SENT are the poses the warp draws from and the measures compare with): the depth warp's current views
        for (int i = 0; i < 2; i++) {
            C.cur_p[i][0] = m.eye[i].p[0], C.cur_p[i][1] = m.eye[i].p[1], C.cur_p[i][2] = m.eye[i].p[2];
            C.cur_q[i][0] = m.eye[i].q[0], C.cur_q[i][1] = m.eye[i].q[1], C.cur_q[i][2] = m.eye[i].q[2], C.cur_q[i][3] = m.eye[i].q[3];
            C.cur_fov[i][0] = v[i].fov.angleLeft, C.cur_fov[i][1] = v[i].fov.angleRight, C.cur_fov[i][2] = v[i].fov.angleUp, C.cur_fov[i][3] = v[i].fov.angleDown;
        }
        C.cur_ok = true;
    }
    uint32_t token = compute_client_token(C.cl);
    if (!token) return;
    uint8_t buf[STREAM_MAX_PACKET];
    if (atomic_load(&C.asking))
        for (int k = 0; k < 2; k++) m.ctl[k].buttons = 0, m.ctl[k].trigger = m.ctl[k].squeeze = m.ctl[k].stick_x = m.ctl[k].stick_y = 0;
    StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_POSE, .session = token, .seq = C.pose_seq++};
    int n = stream_pack_pose(buf, sizeof buf, &h, &m);
    if (n > 0 && compute_client_send(C.cl, buf, n) == 0) C.poses_sent++;
}

static void send_control(int op, uint32_t a, uint32_t b) {
    uint32_t token = compute_client_token(C.cl);
    if (!token) return;
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_CONTROL, .session = token, .seq = C.ctl_seq++};
    StreamControl cm = {(uint8_t)op, a, b, mono_ns() / 1000};
    int n = stream_pack_control(buf, sizeof buf, &h, &cm);
    if (n > 0) compute_client_send(C.cl, buf, n);
}

// ================================================================== the frame
static bool pick_shown(uint64_t now, Shown *out) {
    bool ok = false;
    bool gpu = atomic_load(&C.sink_gpu);
    uint64_t lag = gpu ? 0 : (uint64_t)(C.meta_lag_ms * 1e6f);   // (the gpu sink has no latch to guess: the image we released IS the newest picture, its time is the upload time)
    pthread_mutex_lock(&C.mu);
    uint64_t best_t = 0;
    for (unsigned i = 0; i < NHIST && i < C.nhist; i++) {   // the newest picture that has had `lag` to reach the compositor
        const Shown *s = &C.hist[i];
        if ((gpu || s->t_ns + lag <= now) && s->t_ns >= best_t) *out = *s, best_t = s->t_ns, ok = true;   // (gpu: no time test: upload_latest stamps a picture a moment AFTER `now` was read)
    }
    if (!ok && C.nhist) {   // none old enough: the oldest we have (the first picture of a run)
        uint64_t old = ~0ull;
        for (unsigned i = 0; i < NHIST && i < C.nhist; i++) if (C.hist[i].t_ns < old) *out = C.hist[i], old = C.hist[i].t_ns, ok = true;
    }
    pthread_mutex_unlock(&C.mu);
    return ok;
}

static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static float pct_of(const float *v, unsigned n, float p, float *scratch) {
    if (!n) return 0;
    memcpy(scratch, v, n * sizeof *v);
    qsort(scratch, n, sizeof *scratch, cmp_f);
    unsigned i = (unsigned)(p * (float)(n - 1) + 0.5f);
    return scratch[i];
}
// Every 10 s (and once on leaving, final = true): pairs/s received, loss, pose -> picture latency percentiles (this window and everything since the first picture), decode time.
static void stat_line(uint64_t now, bool final_) {
    if (!C.age_ms) return;
    pthread_mutex_lock(&C.mu);
    unsigned n = C.nstat, m0 = C.stat_mark;
    pthread_mutex_unlock(&C.mu);
    if (!n || (!final_ && now - C.stat_ns < 10000000000ull)) return;
    float *tmp = malloc(n * sizeof *tmp);
    if (!tmp) return;
    StreamRxStats rs = {0};
    if (C.rx) stream_rx_stats(C.rx, &rs);
    double secs = (double)(now - (C.stat_t0_ns ? C.stat_t0_ns : now)) / 1e9, wsecs = C.stat_ns ? (double)(now - C.stat_ns) / 1e9 : secs;
    unsigned wn = n - m0;
    clog("STATS %s: %.1f s, pairs/s rx: window %.1f all %.1f, delivered %llu lost %llu late %llu skipped %llu | pose->frame ms window p50 %.1f p95 %.1f | all p50 %.1f p95 %.1f p99 %.1f max %.1f (n %u) | decode ms p50 %.1f p95 %.1f",
         final_ ? "FINAL" : "10s", secs, wsecs > 0 ? (double)wn / wsecs : 0, secs > 0 ? (double)n / secs : 0, (unsigned long long)rs.delivered, (unsigned long long)rs.lost,
         (unsigned long long)rs.late, (unsigned long long)rs.skipped, (double)pct_of(C.age_ms + m0, wn, 0.5f, tmp), (double)pct_of(C.age_ms + m0, wn, 0.95f, tmp),
         (double)pct_of(C.age_ms, n, 0.5f, tmp), (double)pct_of(C.age_ms, n, 0.95f, tmp), (double)pct_of(C.age_ms, n, 0.99f, tmp), (double)pct_of(C.age_ms, n, 1.0f, tmp), n,
         (double)pct_of(C.dec_ms, n, 0.5f, tmp), (double)pct_of(C.dec_ms, n, 0.95f, tmp));
    free(tmp);
    C.stat_mark = n, C.stat_ns = now;
}

static void log_second(uint64_t now, const ComputeStatus *st) {
    if (!C.log_ns) { C.log_ns = now; return; }
    if (dns(now, C.log_ns) < 1000000000ull) return;
    double secs = (double)dns(now, C.log_ns) / 1e9;
    StreamRxStats rs = {0};
    if (C.rx) stream_rx_stats(C.rx, &rs);
    uint64_t fed = 0, noin = 0, out = 0, rend = 0;
    if (C.dec) sdec_stats(C.dec, &fed, &noin, &out, &rend);
    pthread_mutex_lock(&C.mu);
    double dms = C.decode_n ? C.decode_ms_sum / (double)C.decode_n : 0, page = C.pose_age_n ? C.pose_age_sum / (double)C.pose_age_n : 0;
    uint64_t shown = C.shown_frames;
    C.decode_ms_sum = C.pose_age_sum = 0, C.decode_n = C.pose_age_n = 0;
    pthread_mutex_unlock(&C.mu);
    clog("%s: poses %.0f/s, rx %llu frames (lost %llu late %llu skipped %llu), decoder fed %llu out %llu (no input %llu), shown %.0f/s, decode %.1f ms, pose age %.1f ms",
         compute_client_status_name(st->status), (double)(C.poses_sent - C.poses_last) / secs, (unsigned long long)rs.delivered, (unsigned long long)rs.lost, (unsigned long long)rs.late,
         (unsigned long long)rs.skipped, (unsigned long long)fed, (unsigned long long)out, (unsigned long long)noin, (double)(shown - C.shown_last) / secs, dms, page);
    {   // the headset's measured latency (pose sample -> picture on screen) and black-edge share to the host every second (STREAM_OP_LATENCY: it predicts the head by it and sizes the overscan).
        // Two black-edge measures: the LAYER's (the pose it is submitted with: with the warp that is the current pose, so ~0) and the PICTURE's own coverage (edge_metric: the share of the
        // current view the picture itself does not cover = what the warp / the compositor leaves black). The host sizes its overscan by the picture's.
        double ub = C.ub_n ? C.ub_sum / (double)C.ub_n : 0, uw = C.ub_worst;
        double pcm = C.pc_n ? C.pc_sum / (double)C.pc_n : 0, pcx = C.pc_max, pcr = C.pc_reach_max, pca = C.pc_n ? C.pc_reach_sum / (double)C.pc_n : 0;
        uint64_t pcn = C.pc_n, pcb = C.pc_bad;
        if (page > 0) send_control(STREAM_OP_LATENCY, (uint32_t)(page * 1000.0), (uint32_t)((pcn ? pcm : ub) * 1000.0));
        if (C.ub_n) clog("black edge (layer, as submitted): %.2f%% of the view uncovered on average, worst frame %.1f%%, %llu of %llu layers with any", ub * 100.0, uw * 100.0, (unsigned long long)C.ub_any, (unsigned long long)C.ub_n);
        if (pcn) clog("black edge (picture's own coverage): %.2f%% of the view uncovered on average, worst frame %.1f%%, farthest %.1f deg past the picture (mean %.1f deg), %llu of %llu frames with any", pcm * 100.0, pcx * 100.0, pcr, pca, (unsigned long long)pcb, (unsigned long long)pcn);
        C.ub_sum = C.ub_worst = 0, C.ub_n = C.ub_any = 0;
        C.pc_sum = C.pc_max = C.pc_reach_max = C.pc_reach_sum = 0, C.pc_n = C.pc_bad = 0;
    }
    if (atomic_load(&C.sink_gpu)) {
        pthread_mutex_lock(&C.mu);
        double cvt = C.cvt_n ? C.cvt_ms_sum / (double)C.cvt_n : 0, upl = C.up_n ? C.up_ms_sum / (double)C.up_n : 0;
        C.cvt_ms_sum = C.up_ms_sum = 0, C.cvt_n = C.up_n = 0;
        pthread_mutex_unlock(&C.mu);
        clog("  sink gpu: plane copy %.1f ms (decoder thread), upload + draw %.1f ms (frame thread), decoded pictures replaced before shown %llu (total), dropped as late %llu (total)", cvt, upl, (unsigned long long)C.replaced, (unsigned long long)C.cpu_dropped);
        if (W.ok && W.active) {
            clog("warp: depth mesh on, tris %u, gpu %.2f ms per draw (%llu draws), grid %d%s", W.tris, W.n ? W.ms_sum / (double)W.n : 0.0, (unsigned long long)W.n, W.gn, W.mode ? " [synthetic test depth]" : "");
            W.ms_sum = 0, W.n = 0;
        }
        gh_log();
    }
    xr_stream_audio_client_log(secs);
    C.log_ns = now, C.poses_last = C.poses_sent, C.shown_last = shown;
}

static XrCompositionLayerProjection L_proj;
static XrCompositionLayerProjectionView L_pv[2];

// The PICTURE's own coverage (edge_metric): a 9 x 9 grid of rays across each eye's CURRENT field (cur_q / cur_fov of this frame's display time, a fake head included), turned into the
// frame of the picture's own render eye; the share outside the picture's field and how far past its edge the worst ray lies = what the warp / the compositor's reprojection leaves black.
// Counted once per submitted layer. (The layer-pose measure in client_frame reads ~0 for a warped picture: the layer carries the current pose; this one does not.)
static void pic_edge_metric(const StreamVideoMeta *m, const float hq[4]) {
    if (!C.cur_ok) return;
    int out = 0, tot = 0;
    float reach = 0;
    for (int i = 0; i < 2; i++) {
        float lq[4], lc[4];
        q_mul(hq, C.off_q[i], lq);
        q_conj(lq, lc);
        float tl = tanf(m->fov[i].left), tr = tanf(m->fov[i].right), tu = tanf(m->fov[i].up), td = tanf(m->fov[i].down);
        const float *cf = C.cur_fov[i];
        float cl = tanf(cf[0]), cr = tanf(cf[1]), cu = tanf(cf[2]), cd = tanf(cf[3]);
        for (int a = 0; a < 9; a++)
            for (int b = 0; b < 9; b++) {
                float dx = cl + (cr - cl) * (float)a / 8.0f, dy = cd + (cu - cd) * (float)b / 8.0f, d[3] = {dx, dy, -1.0f}, w[3], l[3];
                q_rot(C.cur_q[i], d, w);
                q_rot(lc, w, l);
                tot++;
                if (l[2] >= -1e-4f) { out++, reach = fmaxf(reach, 90.0f); continue; }
                float x = l[0] / -l[2], y = l[1] / -l[2], over = 0;
                if (x > tr) over = fmaxf(over, atanf(x) - atanf(tr));
                if (x < tl) over = fmaxf(over, atanf(tl) - atanf(x));
                if (y > tu) over = fmaxf(over, atanf(y) - atanf(tu));
                if (y < td) over = fmaxf(over, atanf(td) - atanf(y));
                if (over > 0) out++, reach = fmaxf(reach, over * 57.29578f);
            }
    }
    double f = (double)out / (double)tot;
    C.pc_sum += f, C.pc_n++, C.pc_reach_sum += reach;
    if (f > C.pc_max) C.pc_max = f;
    if (reach > C.pc_reach_max) C.pc_reach_max = reach;
    if (f > 0) C.pc_bad++;
}

// A flat screen (STREAM_CAP_FLAT, meta.flat): the decoded picture is ONE mono image the size the host rendered it at; it goes on a quad layer of the comfort box's width (60 degrees by
// default), world-locked 2.5 m ahead of where the head pointed when the flat run began, instead of the eye-pair projection layer.
static XrCompositionLayerQuad L_quad;
static bool flat_layer(const XrClientCtx *c, const StreamVideoMeta *m, uint64_t now, const XrCompositionLayerBaseHeader **layers) {
    static bool placed, announce;
    static uint64_t last_ns;
    static XrPosef pose;
    if (!C.sc || m->width != C.sc_w || m->height > C.sc_h || !C.last_head_ok) return false;
    const float held[4] = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
    if (!placed || dns(now, last_ns) > 1000000000ull || xr_place_inverted(held, C.last_head_q)) {   // a new flat run, or it would now be seen upside down
        float q[4], p[3];
        xr_place_screen(C.last_head_q, C.last_head_p, 2.5f, q, p);
        pose.orientation = (XrQuaternionf){q[0], q[1], q[2], q[3]};
        pose.position = (XrVector3f){p[0], p[1], p[2]};
        clog("flat screen placed: heading %.0f deg, head forward y %.2f", (double)(xr_place_heading(C.last_head_q) * 57.29578f), (double)(2.0f * (C.last_head_q[3] * C.last_head_q[0] - C.last_head_q[1] * C.last_head_q[2])));
        placed = true, announce = true;
    }
    last_ns = now;
    float wd = 60.0f, cy = 0;
    xr_comfort_extent_deg(XC_SCREEN, (float)m->width / (float)m->height, &wd, &cy);
    float w = 2.0f * 2.5f * tanf(wd * 0.5f * 0.01745329f);
    if (announce) announce = false, clog("flat screen: %ux%u mono picture on a quad, %.2f m wide at 2.5 m (the %.0f deg comfort box), %.1f px per degree at its middle", (unsigned)m->width, (unsigned)m->height, (double)w, (double)wd, (double)m->width / (double)wd);
    L_quad = (XrCompositionLayerQuad){XR_TYPE_COMPOSITION_LAYER_QUAD};
    L_quad.layerFlags = 0;
    L_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    L_quad.space = c->base;
    L_quad.pose = pose;
    level_view(c, &L_quad);
    layers[0] = (const XrCompositionLayerBaseHeader *)&L_quad;
    return true;
}
#include "xr_client_panel.inc"
static uint32_t client_picture(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers);
static uint32_t client_frame(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers, uint32_t max) {
    uint32_t n = client_picture(c, layers);
    if (n < max && atomic_load(&C.running)) n += panel_layer(c, mono_ns(), &layers[n]);
    return n;
}
static uint32_t client_picture_new(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers);
// The picture as client_picture_new builds it; when that has nothing to show right after a size change, or while the connection is down, the last layer again
// (the panel of client_frame goes over it). Logs what each size change cost.
static uint32_t client_picture(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers) {
    uint32_t n = client_picture_new(c, layers);
    uint64_t now = mono_ns();
    if (n) {
        if (H.gap_t0) {
            clog("stream size change: %.0f ms between the old stream's last picture and the new one's first; new decoder after %.0f ms; %u display frames held the old picture, %u display frames were black (%.0f ms)", (double)dns(now, H.last_pic_ns) / 1e6, (double)dns(now, H.gap_t0) / 1e6, H.held_frames, H.black_frames,
                 H.black_t0 ? (double)dns(now, H.black_t0) / 1e6 : 0.0);
            H.gap_t0 = H.black_t0 = 0, H.held_frames = H.black_frames = 0;
            if (H.sc) H.held = 0, H.drop_ns = now + 500000000ull;   // (the frame just sent may still use it: destroyed a little later)
        }
        if (H.sc && H.drop_ns && now > H.drop_ns) hold_drop();
        H.kind = layers[0] == (const XrCompositionLayerBaseHeader *)&L_quad ? 2 : 1;
        if (H.kind == 2) H.quad = L_quad;
        else H.proj = L_proj, H.pv[0] = L_pv[0], H.pv[1] = L_pv[1];
        return n;
    }
    if (!atomic_load(&C.running)) return 0;
    ComputeStatus st;
    compute_client_status(C.cl, &st);
    static uint64_t down_ns;
    if (st.status != CC_CONNECTED || st.quiet_ms > QUIET_LOST_MS) down_ns = now;
    const bool down = down_ns && now - down_ns < HOLD_MAX_NS;   // down, or only just back and still waiting for its first picture
    if (H.held && (now < H.until_ns || down)) {
        H.held_frames++;
        if (H.held == 2) layers[0] = (const XrCompositionLayerBaseHeader *)&H.quad;
        else {
            H.proj.views = H.pv;
            layers[0] = (const XrCompositionLayerBaseHeader *)&H.proj;
        }
        return 1;
    }
    if (down && H.kind && C.sc && hold_wanted()) {   // reconnecting: the last picture stays behind the panel (its swapchain still has it)
        if (H.kind == 2) layers[0] = (const XrCompositionLayerBaseHeader *)&H.quad;
        else {
            if (atomic_load(&C.sink_gpu) && W.ok && W.active && W.pv_ok)   // (the depth warp keeps redrawing the frozen picture from the head's pose: the layer carries those views)
                for (int i = 0; i < 2; i++) {
                    H.pv[i].pose.position = (XrVector3f){W.pv[i].p[0], W.pv[i].p[1], W.pv[i].p[2]};
                    H.pv[i].pose.orientation = (XrQuaternionf){W.pv[i].q[0], W.pv[i].q[1], W.pv[i].q[2], W.pv[i].q[3]};
                    H.pv[i].fov = (XrFovf){W.pv[i].fov[0], W.pv[i].fov[1], W.pv[i].fov[2], W.pv[i].fov[3]};
                }
            H.proj.views = H.pv;
            layers[0] = (const XrCompositionLayerBaseHeader *)&H.proj;
        }
        return 1;
    }
    if (H.held) { clog("stream size change: no new picture after %.0f ms: the old one is dropped", (double)HOLD_MAX_NS / 1e6); hold_drop(); }
    if (H.gap_t0) { if (!H.black_t0) H.black_t0 = now; H.black_frames++; }
    return 0;
}
static uint32_t client_picture_new(const XrClientCtx *c, const XrCompositionLayerBaseHeader **layers) {
    if (!atomic_load(&C.running)) return 0;   // (the app is leaving: the compute client is gone)
    uint64_t now = mono_ns();
    ComputeStatus st;
    compute_client_status(C.cl, &st);
    // the decoder and its Surface swapchain, for the size the stream says (made here: the XR calls belong to this thread)
    int ww = atomic_load(&C.want_w), wh = atomic_load(&C.want_h);
    if (ww && wh && (ww != C.sc_w || wh != C.sc_h || !C.dec || atomic_load(&C.dec_dead)) && now >= C.dec_retry_ns) {
        WHERE("frame: video_create");
        if (!video_create(c, ww, wh)) C.dec_retry_ns = now + 3000000000ull;
    }
    WHERE("frame: send_pose");
    send_pose(c, now);   // (nothing is sent without a session token)
    if (C.in_ready)
        for (int h = 0; h < 2; h++) {   // a rumble pulse the host sent (the game's vibration, STREAM_T_HAPTIC)
            uint32_t amp = atomic_exchange(&C.hap_amp_pm[h], 0);
            if (!amp) continue;
            XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
            vib.amplitude = (float)(amp - 1) / 1000.0f > 1.0f ? 1.0f : (float)(amp - 1) / 1000.0f;
            vib.duration = (XrDuration)atomic_load(&C.hap_ms[h]) * 1000000ll;
            vib.frequency = atomic_load(&C.hap_freq[h]) > 0 ? atomic_load(&C.hap_freq[h]) : XR_FREQUENCY_UNSPECIFIED;
            XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = C.haptic[h];
            XrResult hr = xrApplyHapticFeedback(c->session, &hi, (const XrHapticBaseHeader *)&vib);
            if (C.hap_count++ < 5) clog("haptic pulse: hand %c amp %.2f %u ms -> XrResult %d", h ? 'R' : 'L', (double)vib.amplitude, (unsigned)atomic_load(&C.hap_ms[h]), (int)hr);
        }
    if (C.fov_ok && dns(now, C.last_fov_ns) > 1000000000ull && compute_client_token(C.cl)) {   // the eyes' field to the host (once a second: UDP may drop one)
        C.last_fov_ns = now;
        for (int i = 0; i < 2; i++) {
            const XrFovf *f = &C.eye_fov[i];
            send_control(i ? STREAM_OP_FOV_R : STREAM_OP_FOV_L, STREAM_FOV_PACK(f->angleLeft) | STREAM_FOV_PACK(f->angleRight) << 16, STREAM_FOV_PACK(f->angleUp) | STREAM_FOV_PACK(f->angleDown) << 16);
        }
        const char *sh = getenv("LARECOMP_SSHD_STREAM_SEND_HUD");   // (0: tests, the host's own HUD inset as before)
        if (!sh || atoi(sh)) {   // our in-eye HUD place, so the host lays the HUD out as we would
            float kx, ky, up, depth;
            xr_hud_own(&kx, &ky, &up, &depth);
            send_control(STREAM_OP_HUD, (uint32_t)(kx * 10000.0f + 0.5f) | (uint32_t)(ky * 10000.0f + 0.5f) << 16, (uint32_t)(uint16_t)(int16_t)(up * 10000.0f) | (uint32_t)(depth * 100.0f + 0.5f) << 16);
        }
        static bool logged;
        if (!logged) logged = true, clog("eye fov sent to the host: left eye %.1f..%.1f x %.1f..%.1f deg, right eye %.1f..%.1f x %.1f..%.1f deg", (double)(C.eye_fov[0].angleLeft * 57.29578f), (double)(C.eye_fov[0].angleRight * 57.29578f),
                                         (double)(C.eye_fov[0].angleDown * 57.29578f), (double)(C.eye_fov[0].angleUp * 57.29578f), (double)(C.eye_fov[1].angleLeft * 57.29578f), (double)(C.eye_fov[1].angleRight * 57.29578f),
                                         (double)(C.eye_fov[1].angleDown * 57.29578f), (double)(C.eye_fov[1].angleUp * 57.29578f));
    }
    if (atomic_exchange(&C.need_key, false) && dns(now, C.last_key_req_ns) > 300000000ull) { C.last_key_req_ns = now; send_control(STREAM_OP_KEYFRAME, 0, 0); }
    if (dns(now, C.last_stats_ns) > 1000000000ull && st.status == CC_CONNECTED) {
        C.last_stats_ns = now;
        StreamRxStats rs;
        pthread_mutex_lock(&C.rx_mu);
        stream_rx_stats(C.rx, &rs);
        pthread_mutex_unlock(&C.rx_mu);
        send_control(STREAM_OP_STATS, (uint32_t)rs.delivered, (uint32_t)(rs.lost + rs.skipped));
    }
    WHERE("frame: log_second");
    pthread_mutex_lock(&C.rx_mu);
    log_second(now, &st);
    stat_line(now, false);
    pthread_mutex_unlock(&C.rx_mu);
    if (atomic_load(&C.sink_gpu) && C.sc) upload_latest();   // (the gpu sink: the newest picture into the swapchain image; with the warp the mesh is redrawn from the current head pose every frame)
    Shown sh;
    WHERE("frame: pick_shown");
    bool have = C.sc && pick_shown(now, &sh);
    WHERE("frame: layers, then xrEndFrame and the next xrWaitFrame");
    pthread_mutex_lock(&C.mu);
    uint64_t last = C.last_shown_ns;
    pthread_mutex_unlock(&C.mu);
    // (`last` can be a hair later than `now`: the decoder's thread / the upload a few lines up stamps it after `now` was read)
    bool fresh = have && last && (last >= now || now - last < 2000000000ull);
    if (!(fresh && C.off_ok)) return 0;   // no picture (yet, or for 2 s): the frame is empty
    if (sh.m.flat) return flat_layer(c, &sh.m, now, layers) ? 1 : 0;
    bool warped = atomic_load(&C.sink_gpu) && W.ok && W.active && W.pv_ok;
    if (warped) {   // the depth warp: the swapchain image holds the mesh drawn from the CURRENT views (warp_done), the layer carries those views and the colour part of the picture
        sh.id = W.id, sh.m = W.m;
        for (int i = 0; i < 2; i++) {
            L_pv[i] = (XrCompositionLayerProjectionView){XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            L_pv[i].pose.position = (XrVector3f){W.pv[i].p[0], W.pv[i].p[1], W.pv[i].p[2]};
            L_pv[i].pose.orientation = (XrQuaternionf){W.pv[i].q[0], W.pv[i].q[1], W.pv[i].q[2], W.pv[i].q[3]};
            L_pv[i].fov = (XrFovf){W.pv[i].fov[0], W.pv[i].fov[1], W.pv[i].fov[2], W.pv[i].fov[3]};
            L_pv[i].subImage.swapchain = C.sc;
            L_pv[i].subImage.imageRect = (XrRect2Di){{i * W.ew, 0}, {W.ew, W.eh}};
            L_pv[i].subImage.imageArrayIndex = 0;
        }
        pic_edge_metric(&W.m, W.m.pose.q);
    } else {
        const StreamVideoMeta *m = &sh.m;
        int hw = C.sc_w / 2, ph = m->depth_w && m->near_m > 0.0f ? m->height : C.sc_h;   // (a depth frame's colour is its top meta.height rows; the strip below is not part of the picture)
        float hq[4] = {m->pose.q[0], m->pose.q[1], m->pose.q[2], m->pose.q[3]}, hp[3] = {m->pose.p[0], m->pose.p[1], m->pose.p[2]};
        float qn = hq[0] * hq[0] + hq[1] * hq[1] + hq[2] * hq[2] + hq[3] * hq[3];
        if (!(qn > 0.9f && qn < 1.1f)) {   // the host sent no pose for this picture (not in stereo play yet, a flat menu): treat it as rendered for the head as it is now
            if (!C.last_head_ok) return 0;
            memcpy(hq, C.last_head_q, sizeof hq), memcpy(hp, C.last_head_p, sizeof hp);
            static uint64_t nl; if (now - nl > 5000000000ull) nl = now, clog("picture without a valid pose: shown at the current head pose");
        }
        for (int i = 0; i < 2; i++) {
            float r[3], q[4];
            q_rot(hq, C.off_p[i], r);
            q_mul(hq, C.off_q[i], q);
            L_pv[i] = (XrCompositionLayerProjectionView){XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            L_pv[i].pose.position = (XrVector3f){hp[0] + r[0], hp[1] + r[1], hp[2] + r[2]};
            L_pv[i].pose.orientation = (XrQuaternionf){q[0], q[1], q[2], q[3]};
            L_pv[i].fov = (XrFovf){m->fov[i].left, m->fov[i].right, m->fov[i].up, m->fov[i].down};
            L_pv[i].subImage.swapchain = C.sc;
            L_pv[i].subImage.imageRect = (XrRect2Di){{i * hw, 0}, {hw, ph}};
            L_pv[i].subImage.imageArrayIndex = 0;
        }
        pic_edge_metric(m, hq);
    }
    if (C.view_ok) {   // the black-edge measure (ray grid, after the sister project's xr_client.c): rays of the view the head has now, turned into the shown picture's eye frame; outside its field = left black by the compositor's reprojection
        double un = 0;
        for (int i = 0; i < 2; i++) {
            float pq[4] = {L_pv[i].pose.orientation.x, L_pv[i].pose.orientation.y, L_pv[i].pose.orientation.z, L_pv[i].pose.orientation.w}, pc[4], rel[4];
            q_conj(pq, pc);
            q_mul(pc, C.view_q[i], rel);   // view -> picture frame
            const XrFovf *vf = &C.eye_fov[i], *pf = &L_pv[i].fov;
            float tl = tanf(pf->angleLeft), tr = tanf(pf->angleRight), tu = tanf(pf->angleUp), td = tanf(pf->angleDown);
            int out = 0, tot = 0;
            for (int gy = 0; gy < 12; gy++)
                for (int gx = 0; gx < 12; gx++, tot++) {
                    float fx = (gx + 0.5f) / 12.0f, fy = (gy + 0.5f) / 12.0f;
                    float x = tanf(vf->angleLeft) + (tanf(vf->angleRight) - tanf(vf->angleLeft)) * fx, y = tanf(vf->angleDown) + (tanf(vf->angleUp) - tanf(vf->angleDown)) * fy;
                    float d[3] = {x, y, -1.0f}, o[3];
                    q_rot(rel, d, o);
                    if (o[2] >= -1e-3f) { out++; continue; }
                    float px = o[0] / -o[2], py = o[1] / -o[2];
                    if (px < tl || px > tr || py < td || py > tu) out++;
                }
            un += (double)out / (double)tot * 0.5;
        }
        C.ub_sum += un, C.ub_n++, C.ub_any += un > 0.0005, C.ub_worst = un > C.ub_worst ? un : C.ub_worst;
    }
    L_proj = (XrCompositionLayerProjection){XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    L_proj.space = c->base;
    L_proj.viewCount = 2;
    L_proj.views = L_pv;
    layers[0] = (const XrCompositionLayerBaseHeader *)&L_proj;
    return 1;
}

// ================================================================== the Vulkan device the session needs (nothing of the game's renderer runs)
static void vk_teardown(void) {
    if (C.dev) vkDestroyDevice(C.dev, NULL);
    if (C.inst) vkDestroyInstance(C.inst, NULL);
    C.dev = VK_NULL_HANDLE, C.inst = VK_NULL_HANDLE, C.pd = VK_NULL_HANDLE;
}
static bool vk_init(void) {
    if (volkInitialize() != VK_SUCCESS) { clog("no Vulkan loader"); return false; }
    if (!xr_init()) return false;   // (it said why)
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "SSHD Stream", .pEngineName = "SkyRecomp", .apiVersion = xr_vk_api_version(VK_API_VERSION_1_1)};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = xr_vk_create_instance(&ci, &C.inst);
    if (r != VK_SUCCESS) { clog("the runtime could not make the Vulkan instance (%d)", (int)r); C.inst = VK_NULL_HANDLE; return false; }
    volkLoadInstance(C.inst);
    C.pd = xr_vk_physical_device(C.inst);
    if (!C.pd) { clog("the runtime named no Vulkan GPU"); return false; }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(C.pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(C.pd, &nq, qp);
    C.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { C.qfam = i; break; }
    if (C.qfam == UINT32_MAX) { clog("no graphics queue family"); return false; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = C.qfam, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
    r = xr_vk_create_device(C.pd, &di, &C.dev);
    if (r != VK_SUCCESS) { clog("the runtime could not make the Vulkan device (%d)", (int)r); C.dev = VK_NULL_HANDLE; return false; }
    volkLoadDevice(C.dev);
    vkGetDeviceQueue(C.dev, C.qfam, 0, &C.queue);   // (the session's queue: xr_session_create is given family qfam, index 0; every submit of ours holds xr_queue_lock())
    return true;
}

// ================================================================== the connection (sshd/stream/compute_client)
// "the computer could not store your save": said on the panel until a session holds (the headset keeps its save and connects again by itself)
static char store_note[96];
static void on_cc_event(void *ctx, int ev, const char *text) {
    (void)ctx;
    static const char *const n[] = {"?", "CONNECTED", "REFUSED", "LOST", "SAVE_STORED", "PENDING", "DISCONNECTED", "FAILED"};
    clog("compute: %s %s", ev >= 1 && ev <= 7 ? n[ev] : "?", text ? text : "");
    if (ev == 6 && text && strstr(text, "could not store")) snprintf(store_note, sizeof store_note, "%s", "the computer could not\nstore your save yet.\nit is safe on this headset\nand is tried again.");
    if (ev == 4) {   // SAVE_STORED: the compute's copy came back; a change made in the streamed menu (player_settings.ini) is in it
        if (player_settings_apply(C.save_dir, "the compute")) settings_save();
    }
}
static void set_multicast_lock(bool on) {   // (MainActivity.setMulticastLock: the presence broadcast of the compute host is received only with it)
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return;
    jclass cl = (*env)->GetObjectClass(env, act);
    jmethodID mid = (*env)->GetStaticMethodID(env, cl, "setMulticastLock", "(Z)V");
    if (mid) (*env)->CallStaticVoidMethod(env, cl, mid, (jboolean)on);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, cl);
    (*env)->DeleteLocalRef(env, act);
}
// this headset's id (the compute keeps one working copy per headset): random once, kept in the data folder
static uint64_t headset_id(void) {
    char p[1200], t[40] = "";
    snprintf(p, sizeof p, "%s/stream_client", rt_data_root());
    savefs_mkdirs(p);
    strncat(p, "/headset_id", sizeof p - strlen(p) - 1);
    uint64_t h = savefs_read_text(p, t, sizeof t) == 0 ? strtoull(t, NULL, 16) : 0;
    if (!h) {
        FILE *f = fopen("/dev/urandom", "rb");
        if (!f || fread(&h, 1, sizeof h, f) != sizeof h || !h) h = mono_ns() | 1;
        if (f) fclose(f);
        snprintf(t, sizeof t, "%016llx", (unsigned long long)h);
        savefs_write_text(p, t);
    }
    return h;
}
// the folder this headset's player really uses: the start screen's answer (save / save_play); LARECOMP_SAVE_DIR wins (tests: a dummy folder)
static void headset_save_dir(char *out, size_t cap) {
    const char *d = getenv("LARECOMP_SAVE_DIR");
    if (!d || !*d) d = save_pick_dir(g_settings.save_dir);
    if (d[0] == '/') snprintf(out, cap, "%s", d);
    else snprintf(out, cap, "%s/%s", rt_data_root(), d);
}
// the start screen still has to ask which folder is the player's: stream nothing before that
bool stream_client_needs_start_screen(void) {
    const char *d = getenv("LARECOMP_SAVE_DIR");
    return !(d && *d) && !g_settings.save_dir[0] && save_pick_offer(rt_data_root(), NULL, NULL);
}
static bool client_start(void) {
    ComputeClientCfg c;
    memset(&c, 0, sizeof c);
    char src[32];
    const char *nm = getenv("LARECOMP_SSHD_STREAM_NAME");
    devname_resolve(nm, c.name, sizeof c.name, src, sizeof src);
    c.id = headset_id();
    c.game_version = 190;
    c.game_id = 0;   // not known: never refused on it (the headset has no game code in client mode)
    c.codecs = STREAM_CODEC_H265;
    c.display_hz = 72;
    c.eye_w = 1696, c.eye_h = 1296;   // (what the fake headset asks for too; the host encodes the game's own eye size)
    snprintf(c.model, sizeof c.model, "Quest");
    const char *ipd = getenv("LARECOMP_SSHD_IPD_UM");   // the host renders the eyes this far apart (0: its own 64 mm); the layer itself uses the measured eye offsets
    c.ipd_um = ipd ? (uint16_t)atoi(ipd) : 0;
    c.caps = STREAM_CAP_EYE_POSES | STREAM_CAP_FLAT;   // (FLAT: the host may send menus / map / title / cutscenes as one full-size mono picture; shown on a quad in the comfortable view, xr_comfort.h)
    {   // the depth strip (the warp's input) only when this headset will draw the mesh: the gpu sink in use and LARECOMP_SSHD_STREAM_WARP not 0 (the Surface sink cannot read the strip)
        const char *w = getenv("LARECOMP_SSHD_STREAM_WARP");
        C.warp_caps = C.sink_mode != 1 && !(w && *w && atoi(w) == 0);
        if (C.warp_caps) c.caps |= STREAM_CAP_DEPTH;
        clog("HELLO caps: eye poses%s (sink %s, LARECOMP_SSHD_STREAM_WARP %s)", C.warp_caps ? " + depth strip" : "", C.sink_mode == 1 ? "surface" : "gpu", w && *w ? w : "unset = on");
    }
    headset_save_dir(c.save_dir, sizeof c.save_dir);
    savefs_mkdirs(c.save_dir);
    {   // a save this headset's own game was in the middle of writing is put back first: the journal would otherwise roll back over what the sync writes
        char s0[600];
        snprintf(s0, sizeof s0, "%s/save_0", c.save_dir);
        if (savefs_exists(s0)) sj_recover(sj_open(s0));
    }
    snprintf(C.save_dir, sizeof C.save_dir, "%s", c.save_dir);
    clog("this headset's save: %s", c.save_dir);
    snprintf(c.state_dir, sizeof c.state_dir, "%s/stream_client/state", rt_data_root());
    player_settings_headset_dir(c.save_dir);   // this headset's player settings go to the compute with its save (sshd/stream/player_settings.h)
    snprintf(c.backup_dir, sizeof c.backup_dir, "%s/stream_client/backups", rt_data_root());
    snprintf(c.stage_dir, sizeof c.stage_dir, "%s/stream_client/incoming", rt_data_root());
    c.merge = 1;
    c.on_event = on_cc_event;
    C.cl = compute_client_start(&c);
    clog("headset \"%s\" (%s): %s", c.name, src, C.cl ? "sockets are up" : "the sockets could not be opened");
    return C.cl != NULL;
}
// Start a connection: LARECOMP_SSHD_STREAM_HOST=<ip[:port]>, else the compute used last, else the first free compute that presence (UDP 47820) shows. false: none to try.
static bool connect_start(void) {
    if (C.ip[0]) {
        char ip[64];
        snprintf(ip, sizeof ip, "%s", C.ip);
        char *colon = strchr(ip, ':');
        int port = 0;
        if (colon) *colon = 0, port = atoi(colon + 1);
        return compute_client_connect_addr(C.cl, ip, (uint16_t)port) == 0;
    }
    ComputeInfo ci[16];
    int n = compute_client_list(C.cl, ci, 16), pick = -1;
    for (int i = 0; i < n; i++)
        if (ci[i].compat == COMPUTE_COMPAT_OK && ci[i].state == STREAM_CSTATE_FREE && (C.last_compute[0] ? !strcmp(ci[i].name, C.last_compute) : pick < 0)) pick = i;
    if (pick < 0) return false;
    clog("found compute \"%s\" at %s:%u (%s)", ci[pick].name, ci[pick].addr, (unsigned)ci[pick].port, ci[pick].model);
    return compute_client_connect(C.cl, ci[pick].id) == 0;
}
static void on_need_key(void *ctx, const char *why);
static void on_frame(void *ctx, uint32_t id, int key, const StreamVideoMeta *m, const uint8_t *d, size_t n, uint64_t done_ns);
// a new receiver (frame numbers and audio positions start again with every session)
static bool receiver_new(int fps) {
    compute_client_set_stream_rx(C.cl, NULL, NULL);
    pthread_mutex_lock(&C.rx_mu);
    if (C.rx) stream_rx_free(C.rx);
    StreamRxCfg rc = {.on_frame = on_frame, .on_need_key = on_need_key, .fps_hint = fps};
    C.rx = stream_rx_new(&rc);
    pthread_mutex_unlock(&C.rx_mu);
    xr_stream_audio_client_reset();
    if (C.rx) compute_client_set_stream_rx(C.cl, rx_tap, NULL);
    return C.rx != NULL;
}
static void when_text(uint64_t unix_s, char *out, size_t cap) {
    time_t t = (time_t)unix_s;
    struct tm tmv;
    if (!unix_s || !localtime_r(&t, &tmv) || !strftime(out, cap, "%b %e %H:%M", &tmv)) snprintf(out, cap, "-");
}
// (test hook, adb: <data>/stream_client/press.txt holding "a" or "b" counts as that button held for its second; the file is removed)
static int test_press(void) {
    char p[1200], t[8] = "";
    snprintf(p, sizeof p, "%s/stream_client/press.txt", rt_data_root());
    if (savefs_read_text(p, t, sizeof t) != 0) return 0;
    remove(p);
    return t[0] == 'a' ? 1 : t[0] == 'b' ? 2 : 0;
}
// A button held for a second: 1 = A, 2 = B. armed only after both were seen up, so a press made in the game never answers a question.
static int held_button(uint64_t now, float *progress) {
    static bool armed;
    static uint64_t since;
    static int which;
    static uint64_t last_call;
    if (now - last_call > 500000000ull) armed = false, which = 0;
    last_call = now;
    int t = test_press();
    if (t) return t;
    int b = atomic_load(&C.btn_a) ? 1 : atomic_load(&C.btn_b) ? 2 : 0;
    *progress = 0;
    if (!b) { armed = true, which = 0; return 0; }
    if (!armed) return 0;
    if (b != which) which = b, since = now;
    *progress = (float)dns(now, since) / 1e9f;
    if (*progress < 1.0f) return 0;
    armed = false, which = 0;
    return b;
}
// The main thread's step, about 10 times a second: keep a connection, say on the panel what is going on, ask the save question. false: go to the start screen.
static bool connection_step(void) {
    static bool linked, ever;
    static uint64_t down_since, attempt_ns;
    static ComputeStatus st;
    static char refused[UI_MSG];
    static bool was_down;
    uint64_t now = mono_ns();
    compute_client_status(C.cl, &st);
    char text[768] = "";
    float prog = 0;
    // (nothing heard for a while: the panel says so, the session is held for longer; a compute that comes back carries on where it was)
    if (st.status == CC_CONNECTED && st.quiet_ms <= QUIET_LOST_MS) {
        if (!linked) {
            StreamAck ack;
            if (compute_client_ack(C.cl, &ack) == 0) clog("connected to %s: fps %u, eye %ux%u, codec %u, bitrate %u kbit/s%s", st.compute_name, ack.fps, ack.eye_w, ack.eye_h, ack.codec, ack.bitrate_kbps, ever ? " (again)" : "");
            snprintf(C.last_compute, sizeof C.last_compute, "%s", st.compute_name);
            atomic_store(&C.need_key, true);
            linked = ever = true;
        }
        down_since = 0;
        refused[0] = 0;
        pthread_mutex_lock(&C.mu);
        uint64_t shown = C.last_shown_ns;
        pthread_mutex_unlock(&C.mu);
        static uint64_t up_since;
        if (!up_since || was_down) up_since = now, was_down = false;
        bool quiet = dns(now, up_since) > 5000000000ull && (!shown || (now > shown && now - shown > 5000000000ull));
        if (dns(now, up_since) > 10000000000ull) store_note[0] = 0;
        const UiPanelRule rule = ui_panel_rule(P.failed, st.notice == STREAM_NOTICE_ASKING, 0, 1, 0);
        atomic_store(&C.asking, st.notice == STREAM_NOTICE_ASKING && rule == UI_AS_USUAL);   // (only a question that can be read takes the controls)
        static uint64_t asked_ns, unanswered_until;
        static bool chose;
        if (st.notice == STREAM_NOTICE_ASKING && rule == UI_ANSWER_KEEP) compute_client_answer_switch(C.cl, false);
        else if (st.notice == STREAM_NOTICE_ASKING) {
            if (!asked_ns || now - asked_ns > 40000000000ull) asked_ns = now, chose = false;
            int b = held_button(now, &prog);
            if (b) {
                chose = true;
                clog("the player chose: %s", b == 1 ? "load this headset's save on the computer" : "keep playing the computer's game");
                compute_client_answer_switch(C.cl, b == 1);
            }
            snprintf(text, sizeof text, "%s%s", UI_PANEL_ASK, prog > 0.1f ? "\nkeep holding..." : "");
        }
        // the question went away by itself after its 30 s: say what happened (the computer's game goes on, streamed to here)
        if (asked_ns && st.notice != STREAM_NOTICE_ASKING) {
            if (!chose && st.notice != STREAM_NOTICE_LOADING && now - asked_ns > 29000000000ull) unanswered_until = now + 8000000000ull, clog("nobody answered: nothing was changed, the computer's game goes on");
            asked_ns = 0;
        }
        panel_set(st.notice == STREAM_NOTICE_ASKING ? text
                  : st.notice == STREAM_NOTICE_LOADING ? UI_PANEL_LOADING
                  : now < unanswered_until ? UI_PANEL_UNANSWERED
                  : store_note[0] ? store_note : quiet ? "connected\nwaiting for the picture...\n\nsomeone at the computer\nmay have to confirm" : "");
        return true;
    }
    was_down = true;
    atomic_store(&C.asking, false);
    if (linked) linked = false, clog("connection lost (%s: %s)", compute_client_status_name(st.status), st.message);
    if (!down_since) down_since = now;
    double down = (double)dns(now, down_since) / 1e9;
    if (ui_panel_rule(P.failed, 0, st.status == CC_NEED_DECISION, 0, down) == UI_TO_START) return false;   // (nothing can be shown: nothing is decided or changed)
    if (st.status == CC_NEED_DECISION) {
        char mine[32], theirs[32], file[16];
        when_text(st.mine_unix, mine, sizeof mine);
        when_text(st.their_unix, theirs, sizeof theirs);
        if (st.held_slot == 3) snprintf(file, sizeof file, "autosave"); else snprintf(file, sizeof file, "file %d", st.held_slot + 1);
        int b = held_button(now, &prog);
        snprintf(text, sizeof text,
                 "two different saves (%s%s)\n\nthis headset:  %uh %02um  %s\n%.20s:  %uh %02um  %s\n\nhold a: keep this headset's\nhold b: take the other one\n\nthe one not taken stays as a backup\n%s",
                 file, st.held > 1 ? " and more" : "", (unsigned)(st.mine_play_s / 3600), (unsigned)(st.mine_play_s / 60 % 60), mine,
                 st.compute_name, (unsigned)(st.their_play_s / 3600), (unsigned)(st.their_play_s / 60 % 60), theirs, prog > 0.1f ? "keep holding..." : "");
        if (b) {
            clog("the player chose: %s", b == 1 ? "keep this headset's save" : "take the compute's save");
            compute_client_resolve(C.cl, b == 2);
        }
        down_since = now;
    } else {
        bool idle = st.status == CC_IDLE || st.status == CC_LOST || st.status == CC_FAILED || st.status == CC_REFUSED;
        bool tried = true;
        if (idle && dns(now, attempt_ns) > 2000000000ull) {
            attempt_ns = now;
            compute_client_clear_message(C.cl);
            if (!receiver_new(60) || !(tried = connect_start())) clog("no compute to connect to yet (%.0f s)", down);
        }
        int b = down > 15.0 ? held_button(now, &prog) : 0;
        if (b == 2) return false;
        if (st.message[0] && st.status == CC_REFUSED) snprintf(refused, sizeof refused, "%s", st.message);
        if (store_note[0]) snprintf(text, sizeof text, "%s%s", store_note, down > 15.0 ? (prog > 0.1f ? "\n\nkeep holding b..." : "\n\nhold b for the start screen") : "");
        else if ((st.status == CC_CONNECTING || st.status == CC_SYNCING) && st.message[0]) snprintf(text, sizeof text, "%s", st.message);   // (the computer is busy with a save)
        else if (st.status == CC_SYNCING) snprintf(text, sizeof text, "syncing your save...");
        else if (refused[0]) snprintf(text, sizeof text, "%s%s", refused, down > 15.0 ? (prog > 0.1f ? "\n\nkeep holding b..." : "\n\nhold b for the start screen") : "");
        else if (ever)
            snprintf(text, sizeof text, "connection lost, reconnecting...\n%u s\n\nyour progress up to the last\ngame save is kept%s", (unsigned)down,
                     down > 15.0 ? (prog > 0.1f ? "\n\nkeep holding b..." : "\n\nhold b for the start screen") : "");
        else
            snprintf(text, sizeof text, "%s\n\n%.60s%s", C.ip[0] || st.compute_name[0] ? "connecting to the computer..." : "looking for a pc or phone...",
                     st.status == CC_REFUSED ? st.message : "", down > 15.0 ? (prog > 0.1f ? "\n\nkeep holding b..." : "\n\nhold b for the start screen") : "");
        (void)tried;
    }
    panel_set(text);
    return true;
}
static void client_stop(void) {
    if (!C.cl) return;
    compute_client_set_stream_rx(C.cl, NULL, NULL);
    compute_client_stop(C.cl);   // (leaves a connected compute properly first)
    C.cl = NULL;
    set_multicast_lock(false);
}

// ================================================================== entry points
bool stream_client_wanted(void) {
    if (!xr_wanted()) return false;   // LARECOMP_XR=0: the flat window path, as everywhere in the quest flavor
    const char *e = getenv("LARECOMP_SSHD_STREAM");
    if (e && *e) return !strcasecmp(e, "client");   // (the environment decides: "host" or anything else is not the client)
    return g_settings.stream_client;
}

int stream_client_run(void) {
    const char *ip = getenv("LARECOMP_SSHD_STREAM_HOST");
    snprintf(C.ip, sizeof C.ip, "%s", ip && *ip ? ip : g_settings.stream_host);
    C.meta_lag_ms = getenv("LARECOMP_SSHD_STREAM_META_LAG_MS") ? (float)atof(getenv("LARECOMP_SSHD_STREAM_META_LAG_MS")) : 4.0f;
    {   // the sink: LARECOMP_SSHD_STREAM_SINK=surface (the old Surface swapchain) | gpu (the gpu sink only) | unset: the gpu sink, the Surface if it cannot be made
        const char *sk = getenv("LARECOMP_SSHD_STREAM_SINK");
        C.sink_mode = sk && !strcasecmp(sk, "surface") ? 1 : sk && !strcasecmp(sk, "gpu") ? 3 : 0;
    }
    clog("stream client: %s; sink %s (LARECOMP_SSHD_STREAM_SINK); picture lag guess for the Surface sink %.1f ms (the gpu sink needs none: 0)", C.ip[0] ? C.ip : "looking for a compute host on UDP 47820", C.sink_mode == 1 ? "surface" : C.sink_mode == 3 ? "gpu only" : "gpu, the Surface if it cannot be made", (double)C.meta_lag_ms);
    SDL_InitSubSystem(SDL_INIT_EVENTS);
    {   // test aids and colour switches
        const char *fk = getenv("LARECOMP_SSHD_XR_FAKEHEAD");
        C.fake_head = !fk ? 0 : !strcmp(fk, "yaw-sweep") ? 1 : !strcmp(fk, "pitch-sweep") ? 2 : !strcmp(fk, "move-sweep") ? 3 : !strcmp(fk, "level") ? 5 : 0;
        if (getenv("LARECOMP_SSHD_XR_FAKE_PERIOD_S")) C.fake_period_s = (float)atof(getenv("LARECOMP_SSHD_XR_FAKE_PERIOD_S"));
        const char *fr = getenv("LARECOMP_SSHD_XR_FAKE_YAW_RATE");   // <deg/s>: the head turns about the vertical at that constant rate (like LARECOMP_XR_FAKE_YAW_RATE); the headset lies still
        if (fr && atof(fr) != 0) C.fake_head = 4, C.fake_rate_dps = (float)atof(fr), fk = "yaw-rate";
        C.fake_t0_ns = mono_ns();
        const char *sp = getenv("LARECOMP_SSHD_XRCTL_SCRIPT");
        if (sp && *sp) {
            FILE *f = fopen(sp, "rb");
            char *buf = f ? malloc(1 << 20) : NULL;
            if (buf) {
                size_t n = fread(buf, 1, (1 << 20) - 1, f);
                buf[n] = 0;
                char err[200] = "";
                C.script = xr_controls_script_parse(buf, err, sizeof err);
                if (!C.script) clog("xrctl script %s: %s", sp, err);
                free(buf);
            } else clog("xrctl script %s cannot be read", sp);
            if (f) fclose(f);
            const char *d = getenv("LARECOMP_SSHD_XRCTL_DELAY_S");
            C.script_delay_ns = (uint64_t)((d ? atof(d) : 15.0) * 1e9);
            C.script_loop = getenv("LARECOMP_SSHD_XRCTL_LOOP") && atoi(getenv("LARECOMP_SSHD_XRCTL_LOOP"));
        }
        const char *col = getenv("LARECOMP_SSHD_STREAM_COLOR");   // full709 | limited709 | (unset: the stream's VUI decides)
        if (col && !strcmp(col, "full709")) sdec_set_color(1, 1, 3);
        else if (col && !strcmp(col, "limited709")) sdec_set_color(1, 2, 3);
        C.age_ms = malloc(STAT_MAX * sizeof(float)), C.dec_ms = malloc(STAT_MAX * sizeof(float));
        clog("test aids: fake head %s, xrctl script %s, decoder colour %s", fk ? fk : "off", C.script ? "loaded" : "none", col ? col : "from the VUI");
    }
    set_multicast_lock(true);
    if (!client_start()) { set_multicast_lock(false); return 1; }
    {   // announce this headset to the session planner on the other devices (sshd/plan): without it no planner could pick a headset for a VR player
        static char nm[DEVNAME_LEN], dir[1200];
        devname_default(nm, sizeof nm, NULL, 0);
        snprintf(dir, sizeof dir, "%s/plan", rt_data_root());
        PlanHost h;
        memset(&h, 0, sizeof h);
        h.device_id = plan_device_id_for(nm), h.device_name = nm, h.role = PLAN_ROLE_HEADSET, h.slots = 1, h.data_dir = dir;
        plan_set_host(&h);
        plan_start();
    }
    {   // the display rate that makes the stream's rate an even number of display frames (as the sister project does): the host's default 60 pairs/s -> 120 Hz.
        // LARECOMP_XR_HZ (the xr.c switch) or LARECOMP_SSHD_STREAM_HZ=<hz> win.
        const char *hz = getenv("LARECOMP_SSHD_STREAM_HZ");
        if (!getenv("LARECOMP_XR_HZ")) setenv("LARECOMP_XR_HZ", hz && atoi(hz) > 0 ? hz : "120", 1);
    }
    // 2. the receive side (made again for every connection)
    if (!receiver_new(60)) { clog("no receiver"); client_stop(); return 1; }
    // 3. OpenXR: the session with no game swapchains; the frame thread asks client_frame for the layers
    xr_client_prepare();
    bool ok = vk_init() && (C.sink_mode == 3 || xr_client_has_surface_swapchain() || C.sink_mode == 0);   // (the gpu sink needs no Surface extension)
    if (ok) ok = xr_session_create(C.inst, C.pd, C.dev, C.qfam, 0);
    if (!ok) {
        clog("OpenXR / Vulkan could not start the client: falling back to the normal quest flavor");
        vk_teardown();
        xr_client_abort();
        client_stop();
        stream_rx_free(C.rx);
        C.rx = NULL;
        return 1;
    }
    xr_client_install(client_frame);
    atomic_store(&C.running, true);
    clog("client running: head and controllers go to the compute at the display rate, the stream is decoded %s", C.sink_mode == 1 ? "into an OpenXR Surface swapchain" : "to buffers and drawn into our own OpenXR swapchain (gpu sink; the Surface if it cannot be made)");
    // 4. the main thread: the connection (made, kept, made again), events until the user leaves
    bool to_start = false;
    for (;;) {
        SDL_Event ev;
        if (SDL_WaitEventTimeout(&ev, 100) && (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_TERMINATING)) break;
        if (!connection_step()) { to_start = true; break; }
    }
    stat_line(mono_ns(), true);
    clog("leaving: disconnecting from the compute%s", to_start ? " (the player asked for the start screen)" : "");
    atomic_store(&C.running, false);
    client_stop();
    if (to_start) rt_restart_app("LARECOMP_SSHD_STREAM=off\nLARECOMP_NO_LAUNCHER=\nLARECOMP_AUTOLOAD=\n");
    return 0;
}
#else
typedef int xr_client_translation_unit_is_empty_without_SKY_XR;
#endif  // SKY_XR
