// sshd-quest compute streaming, the PC side (Windows): LARECOMP_SSHD_STREAM=host. Ported from the sister Breath of the Wild project's xr_stream_win.c (NVENC H.265 low latency) and
// rewritten for Sky Recomp's stereo preview: the game renders ONE FRAME PER EYE (LARECOMP_SSHD_SBS, device.c keeps the newest image of each eye); when the right eye
// has been presented the two images are copied by the GPU side by side into a host-visible buffer (vkCmdCopyImageToBuffer, no wait on the render thread), the
// "sshd-stream-enc" thread hands the buffer to NVENC (system-memory ABGR input, P1, ultra-low-latency, CBR, no B-frames, IDR on request and every 2 s) and the access
// units go out as VIDEO packets (sshd/stream/stream_tx.c) with the head pose the pair was rendered with. POSE packets of the headset come back through the compute
// host's stream tap; the newest one, relative to the pose at the start of the session (yaw and position), becomes the eye transform E (xr_eye_set via device.c's
// sbs_set_eye -> xr_stream_eye): E = [R^T | -R^T * eye_position] with the eye at +-ipd/2 on the head's own x axis. Off unless LARECOMP_SSHD_STREAM=host.
// NVENC and CUDA are loaded at run time (nvEncodeAPI64.dll, nvcuda.dll: the NVIDIA driver's); the header (NVIDIA, MIT) is work/deps-extra/include/nvEncodeAPI.h (never
// committed). Without the header or the driver the game plays on as the plain stereo preview and says so in the log.
// Switches: LARECOMP_SSHD_STREAM=host, LARECOMP_SSHD_STREAM_TARGETS=<comma list of IPv4 presence targets> (default: broadcast on every interface; tests: 127.0.0.1),
// LARECOMP_SSHD_STREAM_FPS (pairs/s cap, 60), _MBPS (40), _FOV_DEG (vertical field of view the game renders, 50: not read from the game yet), _UNITS_PER_M (100),
// _ADAPT (1: the bitrate follows the link, under _MBPS), _MBPS_MIN (30, its floor), _SPREAD_US (2000), _DIR (the compute host's work directory), _NV_PRESET (1..7), _PNG=<dir> (the first pairs as PNG, before NVENC).
// Audio (xr_stream_audio.c): LARECOMP_SSHD_STREAM_AUDIO=0 (off), _AUDIO_KBPS (128), _MUTE_LOCAL=0 (the PC keeps its own sound; default: muted while a headset is connected).
#include "../../sshd/stream/stream_ui.h"
#include "../../sshd/stream/stream_adapt.h"
#include "xr_stream.h"
#include "xr_place.h"
#include "xr_hud.h"
#include "xr_hudpanel.h"

#if !defined(_WIN32) && !defined(SSHD_STREAM_HOST)
bool xr_stream_wanted(void) { return false; }
void xr_stream_frame(struct NvnTexture *l, struct NvnTexture *r, uint64_t f, bool pair_done) { (void)l, (void)r, (void)f, (void)pair_done; }
void xr_stream_eye(uint64_t n, float e[16]) { (void)n, (void)e; }
bool xr_stream_fit(bool allow, float f[2][4]) { (void)allow, (void)f; return false; }
bool xr_stream_flat_active(void) { return false; }
bool xr_stream_hud_inset(void) { return false; }
void xr_stream_haptic(int hand, float amplitude, float freq_hz, int ms) { (void)hand, (void)amplitude, (void)freq_hz, (void)ms; }
void xr_stream_save_changed(const char *save0) { (void)save0; }
#else
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../sshd/stream/compute_host.h"
#include "../../sshd/stream/net_shim.h"
#include "../../sshd/stream/stream_proto.h"
#include "../../sshd/stream/stream_tx.h"
#include "../../sshd/stream/player_settings.h"
#include "../settings.h"
#include "../rt.h"
#include "../hle.h"
#include <SDL3/SDL.h>
#include "../nvn/vulkan/vk.h"
#include "../hle/motion_hands.h"
#include "../hle/joydual.h"
#include "xr_controls.h"
#include "xr_comfort.h"
#include "xr_eye.h"
#include "xr_fov.h"
#include "xr_view.h"
#include "xr_stream_audio.h"
#ifdef __ANDROID__   // the Android flat flavor (SSHD_STREAM_HOST): same host, AMediaCodec instead of NVENC (xr_stream_android.c)
#include "xr_stream_android.h"
#include "xr_stream_plat.h"
#include "../platform/android_codec.h"
#endif

#if defined(_WIN32) && __has_include("nvEncodeAPI.h")
#include "nvEncodeAPI.h"
#define HAVE_NVENC 1
#else
#define HAVE_NVENC 0
#endif

#define NSLOT 3
#define NSAMP 256

typedef struct {
    uint64_t render_ns, ready_ns, pose_ts_ns;
    float head_p[3], head_q[4];
    float fov[2][4];  // per eye: the field this pair was drawn with (left, right, up, down; radians); all 0: not known
    uint64_t seq;     // submission order (the encoder thread takes the oldest copy first)
    bool mono;        // a flat mono picture (STREAM_CAP_FLAT), not an eye pair
    bool has_depth;   // this pair's scene depth was copied into the slot's depth buffer (else its strip rows go out black = far)
    bool depth24;     // that depth image is D24S8 (the 24 bits in the low bits of each word), else D32S8 (float)
    uint32_t dsw, dsh;   // the depth image's size
    float za, zb;     // the camera's projection rows 2: stored = zb / dist - za (SSHD: 0, 1: stored = 1 / dist in game units, reverse Z, 0 = infinity)
} Rec;
typedef struct {
    VkBuffer buf;
    VmaAllocation mem;
    uint8_t *map;
    VkCommandBuffer cb;
    VkFence fence;
    VkBuffer dbuf;       // the depth strip's source: both eyes' scene depth (depth aspect, 4 bytes a texel), only with the strip
    VmaAllocation dmem;
    uint8_t *dmap;
    uint8_t *strip;      // the strip as grey bytes, 2*dw x dh (left eye | right eye), already upright; built on the encoder thread
    _Atomic int state;   // 0 free, 1 GPU copy in flight, 2 ready for the encoder
    Rec rec;
} Slot;
typedef struct { float p[3], q[4]; uint64_t t_ns; bool valid; } HeadPose;

static struct {
    bool wanted, init, dead, flip;   // flip: the eye images are stored bottom row first
    ComputeHost *host;
    uint32_t serial, token;
    bool net_on;
    int fps, mbps, spread_us;
    float fov_deg, units_per_m, ipd_units;
    int fov_mode;                  // 0: the game's own field + the assumed fov_deg in the meta, 1: the headset's per-eye field (STREAM_OP_FOV_*), 2: a fixed <h>x<v>
    float fov_fix_h, fov_fix_v, fov_scale;
    float eye_fov[2][4];           // what the headset reported (left, right, up, down; radians)
    bool eye_fov_ok[2];
    float req_h, req_v;            // the last xr_fov_request
    float base_h, base_v;          // the headset's own field (before the overscan), degrees
    bool fit_on;                   // the frame being drawn has each eye image fitted to fit_tan (xr_stream_fit)
    float fit_tan[2][4];           // tangents left, right, up, down
    float lat_ema_ms;              // the headset's measured pose age (STREAM_OP_LATENCY, smoothed); < 0: none yet
    int predict_mode;              // 0 off, 1 auto (the measured latency), 2 fixed predict_fixed_ms
    float predict_fixed_ms, predict_extra_ms, over_k, over_max, over_deg, turn_dps, black_pm_ema;
    uint64_t copy_seq;
    // encoder
    int ew, eh, enc_w;   // one eye's size; the encoded picture is 2*ew x eh
    int bfmt;            // NV_ENC_BUFFER_FORMAT_ABGR (R8G8B8A8) or ARGB (B8G8R8A8), as the NVENC enum value
    bool vk_ok, nv_ok;
    // depth strip (STREAM_CAP_DEPTH): see depth_want() and the strip comment above send_unit
    bool depth_cap;      // the headset's HELLO asks for it
    bool flat_cap;       // the headset's HELLO has STREAM_CAP_FLAT: its flat screens may go out as ONE full-size mono picture (xr_stream_flat_active)
    bool mono;           // the running encoder is the mono one (enc_w = ew)
    bool depth_on;       // the running encoder carries the strip
    bool mv_now;         // this picture comes from the multiview target (the only mode with a scene depth)
    int enc_h, col_h, strip_rows;   // coded height (colour + strip rows), the colour part's height (= eh), the strip's coded rows
    uint32_t dw, dh;     // one eye's depth image in the strip (ew/4 x eh/4)
    float dep_ms[NSAMP]; unsigned dep_n;
    _Atomic uint64_t dep_frames, dep_missing;
    float dep_smin, dep_smax;   // the raw stored depth range seen in the last second (diagnostic: checks the reverse-Z / 1 over distance assumption)
    uint64_t next_try_ns;
    HANDLE th, ev;
    _Atomic bool th_stop;
#ifdef __ANDROID__
    XaEnc *xa;                 // the MediaCodec encoder (xr_stream_android.c)
    Rec ring[64];              // the pairs handed to it, found again by the submit time the encoder reports
    unsigned ring_n;
    char codec_name[96];
    int src_w, src_h;          // the game's eye image the encoder was opened for
#endif
    Slot slot[NSLOT];
    VkCommandPool pool;
    CRITICAL_SECTION mu;      // samples, the pose
    _Atomic bool want_key, paused;
    char play_dir[600];                               // the headset's working copy (CH_EV_READY)
    atomic_bool hands_seen, poses_seen, style_due;    // this session: a tracked hand, a pose at all; the game has to start again with the pair
    char switch_dir[600];                             // the headset's working copy the app must start again for
    _Atomic bool switch_due, switch_asked;
    _Atomic int switch_answer;
    _Atomic bool switch_by_headset;
    _Atomic uint32_t switch_round;                    // counts questions that are over: a box of an earlier one decides nothing
    _Atomic bool switch_declined;                    // the person here keeps playing (or nobody answered): headsets are turned away while the game is in play
    uint64_t switch_asked_ns;
    uint64_t switch_go_ns;                             // a game in play starts again at this time (the headset has been told)
    _Atomic uint32_t req_kbps;
    // the bitrate follows the link (stream_adapt.h): the headset's last STREAM_OP_STATS (delivered << 32 | missed), taken by the thread that owns the encoder
    _Atomic uint64_t stats;
    _Atomic bool stats_new;
    StreamAdapt ad;
    bool adapt_on;
    int floor_kbps;
    unsigned adapt_unlogged;
    uint64_t adapt_ns, adapt_bytes, adapt_log_ns;
    uint64_t last_key_ns, last_sub_ns, last_log_ns;
    uint32_t next_id;
    StreamTx *tx;
    // poses
    uint64_t latch_ns;
    HeadPose latest, latch;   // the newest from the headset; the one this pair is rendered with (latched before the left eye)
    uint32_t pose_seq;
    bool pose_have, ref_set, recenter;
    float ref_q[4], ref_p[3];
    uint64_t pose_count, last_pose_count, pose_last_ns;
    float lat_us, black_pm;
    // controllers (on_stream, the compute host's rx thread): what was last handed to the game's pad, and the log of changes
    uint64_t pad_buttons;
    int32_t pad_lx, pad_ly, pad_rx, pad_ry;
    bool pad_held[4];                 // trigger / squeeze hysteresis: L trigger, R trigger, L squeeze, R squeeze
    bool pad_any, joydual;
    unsigned pad_logged;
    struct { uint64_t t, rx; } prx[64];
    unsigned prx_n;
    // counters and samples
    _Atomic uint64_t sub, dropped_busy, dropped_fps, out_frames, out_bytes, out_keys;
    float enc_ms[NSAMP], nv_ms[NSAMP], cp_ms[NSAMP], p2s_ms[NSAMP], lat_ms[NSAMP], rnd_ms[NSAMP];   // lat: pose arrived -> latched for a frame; rnd: latched -> its copy starts (game frame + render)
    unsigned enc_n, nv_n, cp_n, p2s_n, lat_n, rnd_n;
    uint64_t last_out, last_bytes, last_sub;
    int png_left;
    char png_dir[260];
} S;

#ifdef __ANDROID__
#define ENC_NAME "MediaCodec"
#define CP_NAME "blit submit"
#else
#define ENC_NAME "NVENC"
#define CP_NAME "GPU copy"
#endif
extern bool renderer_origin_lower_left(void);   // runtime/nvn/renderer.h
static uint64_t now_ns(void) { return ns_now_us() * 1000ull; }
static void slog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void slog(const char *fmt, ...) {
    char s[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[sshd_stream] %s\n", s);
    fflush(stderr);
}
// The rate the encoder should run at (an encoder opened again starts there, not at the cap).
static int enc_kbps(void) { return S.adapt_on && S.ad.cur_kbps > 0 ? S.ad.cur_kbps : S.mbps * 1000; }
static void adapt_reset(void) { stream_adapt_reset(&S.ad, S.mbps * 1000), atomic_store(&S.stats_new, false), S.adapt_ns = 0; }
// On the thread that reconfigures the encoder: the rate to set now, 0: leave it. A SET_BITRATE is the new cap; otherwise the headset's report may move the rate.
static int rate_step(void) {
    uint32_t kb = atomic_exchange(&S.req_kbps, 0);
    if (kb) { S.mbps = (int)(kb / 1000); stream_adapt_reset(&S.ad, (int)kb); return (int)kb; }
    if (!atomic_exchange(&S.stats_new, false) || !S.adapt_on) return 0;
    uint64_t st = atomic_load(&S.stats), t = now_ns(), bytes = atomic_load(&S.out_bytes);
    int actual = S.adapt_ns && t > S.adapt_ns && bytes >= S.adapt_bytes ? (int)((double)(bytes - S.adapt_bytes) * 8e6 / (double)(t - S.adapt_ns)) : 0;
    S.adapt_ns = t, S.adapt_bytes = bytes;
    uint32_t shown = (uint32_t)(st >> 32), missed = (uint32_t)st, ds = shown - S.ad.shown, dm = missed - S.ad.missed;
    int was = S.ad.cur_kbps, want = stream_adapt_report(&S.ad, S.mbps * 1000, S.floor_kbps, shown, missed, actual);
    if (!want) return 0;
    if (S.adapt_log_ns && t - S.adapt_log_ns < 5000000000ull) S.adapt_unlogged++;
    else {
        slog("bitrate follows the link: %.1f -> %.1f Mbit/s (cap %d; %u of %u frames missed, sending %.1f Mbit/s; %u changes not logged)", was / 1000.0, want / 1000.0, S.mbps, dm, ds + dm, actual / 1000.0, S.adapt_unlogged);
        S.adapt_log_ns = t, S.adapt_unlogged = 0;
    }
    return want;
}
static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void pctl(const float *v, unsigned n, float *p50, float *p95) {
    float t[NSAMP];
    if (n > NSAMP) n = NSAMP;
    if (!n) { *p50 = *p95 = 0; return; }
    memcpy(t, v, n * sizeof *t);
    qsort(t, n, sizeof *t, cmp_f);
    *p50 = t[n / 2], *p95 = t[(n * 95) / 100 >= n ? n - 1 : (n * 95) / 100];
}
static void push(float *ring, unsigned *n, float v) { ring[(*n)++ % NSAMP] = v; }
static int env_int(const char *name, int dflt) { const char *e = getenv(name); return e && *e ? atoi(e) : dflt; }
static float env_f(const char *name, float dflt) { const char *e = getenv(name); return e && *e ? (float)atof(e) : dflt; }

bool xr_stream_wanted(void) {
    static int w = -1;
    if (w < 0) { const char *e = getenv("LARECOMP_SSHD_STREAM"); w = e && !_stricmp(e, "host"); }
    return w != 0;
}

// ================================================================== NVENC (and CUDA, for the encoder's device), loaded at run time
#if HAVE_NVENC
typedef int (*PFN_cuInit)(unsigned);
typedef int (*PFN_cuDeviceGet)(int *, int);
typedef int (*PFN_cuCtxCreate)(void **, unsigned, int);
static struct {
    HMODULE nvenc, cuda;
    NV_ENCODE_API_FUNCTION_LIST fn;
    void *cu_ctx, *enc;
    NV_ENC_INPUT_PTR in;
    NV_ENC_OUTPUT_PTR out;
    NV_ENC_INITIALIZE_PARAMS init;
    NV_ENC_CONFIG cfg;
} N;

// Loads the driver's DLLs and the function table, makes the CUDA context (all of it once). false: no NVENC on this PC.
static bool nv_load(void) {
    if (N.fn.nvEncOpenEncodeSessionEx) return true;
    N.nvenc = LoadLibraryA("nvEncodeAPI64.dll");
    N.cuda = LoadLibraryA("nvcuda.dll");
    if (!N.nvenc || !N.cuda) { slog("NVENC: nvEncodeAPI64.dll / nvcuda.dll not found (no NVIDIA driver?)"); return false; }
    typedef NVENCSTATUS(NVENCAPI * PFN_create)(NV_ENCODE_API_FUNCTION_LIST *);
    PFN_create create = (PFN_create)(void *)GetProcAddress(N.nvenc, "NvEncodeAPICreateInstance");
    if (!create) { slog("NVENC: no NvEncodeAPICreateInstance"); return false; }
    memset(&N.fn, 0, sizeof N.fn);
    N.fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create(&N.fn) != NV_ENC_SUCCESS) { slog("NVENC: CreateInstance failed"); memset(&N.fn, 0, sizeof N.fn); return false; }
    PFN_cuInit cuInit = (PFN_cuInit)(void *)GetProcAddress(N.cuda, "cuInit");
    PFN_cuDeviceGet cuDeviceGet = (PFN_cuDeviceGet)(void *)GetProcAddress(N.cuda, "cuDeviceGet");
    PFN_cuCtxCreate cuCtxCreate = (PFN_cuCtxCreate)(void *)GetProcAddress(N.cuda, "cuCtxCreate_v2");
    int dev = 0;
    if (!cuInit || !cuDeviceGet || !cuCtxCreate || cuInit(0) || cuDeviceGet(&dev, 0) || cuCtxCreate(&N.cu_ctx, 0, dev)) {
        slog("NVENC: no CUDA device context");
        memset(&N.fn, 0, sizeof N.fn);
        return false;
    }
    return true;
}
static bool nv_open(int w, int h) {
    if (!nv_load()) return false;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op;
    memset(&op, 0, sizeof op);
    op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    op.device = N.cu_ctx;
    op.apiVersion = NVENCAPI_VERSION;
    if (N.fn.nvEncOpenEncodeSessionEx(&op, &N.enc) != NV_ENC_SUCCESS) { slog("NVENC: OpenEncodeSessionEx failed (header API %d.%d: the driver may be older)", NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION); return false; }
    static const GUID *all_presets[] = {&NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID, &NV_ENC_PRESET_P4_GUID, &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID, &NV_ENC_PRESET_P7_GUID};
    int want = env_int("LARECOMP_SSHD_STREAM_NV_PRESET", 1);
    if (want < 1 || want > 7) want = 1;
    const GUID *preset = all_presets[want - 1];
    NV_ENC_TUNING_INFO tune = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    NV_ENC_PRESET_CONFIG pc;
    memset(&pc, 0, sizeof pc);
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    NVENCSTATUS ps = N.fn.nvEncGetEncodePresetConfigEx(N.enc, NV_ENC_CODEC_HEVC_GUID, *preset, tune, &pc);
    if (ps != NV_ENC_SUCCESS) { slog("NVENC: HEVC preset P%d: status %d", want, (int)ps); return false; }
    N.cfg = pc.presetCfg;
    N.cfg.version = NV_ENC_CONFIG_VER;
    int gop = S.fps * 2;
    N.cfg.gopLength = (uint32_t)gop;                    // an IDR every 2 s (a request adds more)
    N.cfg.frameIntervalP = 1;                           // no B-frames
    N.cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    N.cfg.rcParams.averageBitRate = (uint32_t)enc_kbps() * 1000u;
    N.cfg.rcParams.maxBitRate = N.cfg.rcParams.averageBitRate;
    N.cfg.rcParams.vbvBufferSize = N.cfg.rcParams.averageBitRate / (uint32_t)S.fps;   // one frame of buffer: low latency
    N.cfg.rcParams.vbvInitialDelay = N.cfg.rcParams.vbvBufferSize;
    N.cfg.rcParams.enableAQ = 1, N.cfg.rcParams.aqStrength = 8;
    N.cfg.encodeCodecConfig.hevcConfig.idrPeriod = (uint32_t)gop;
    N.cfg.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
    N.cfg.encodeCodecConfig.hevcConfig.chromaFormatIDC = 1;
    N.cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoSignalTypePresentFlag = 1;
    N.cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourDescriptionPresentFlag = 1;
    N.cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourPrimaries = 1;   // BT.709
    N.cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters.transferCharacteristics = 1;
    N.cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourMatrix = 1;
    memset(&N.init, 0, sizeof N.init);
    N.init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    N.init.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
    N.init.presetGUID = *preset;
    N.init.encodeWidth = N.init.darWidth = (uint32_t)w;
    N.init.encodeHeight = N.init.darHeight = (uint32_t)h;
    N.init.frameRateNum = (uint32_t)S.fps, N.init.frameRateDen = 1;
    N.init.enablePTD = 1;
    N.init.tuningInfo = tune;
    N.init.encodeConfig = &N.cfg;
    NVENCSTATUS st = N.fn.nvEncInitializeEncoder(N.enc, &N.init);
    if (st != NV_ENC_SUCCESS) { slog("NVENC: InitializeEncoder %dx%d failed (%d)", w, h, (int)st); return false; }
    NV_ENC_CREATE_INPUT_BUFFER ci;
    memset(&ci, 0, sizeof ci);
    ci.version = NV_ENC_CREATE_INPUT_BUFFER_VER;
    ci.width = (uint32_t)w, ci.height = (uint32_t)h;
    ci.bufferFmt = (NV_ENC_BUFFER_FORMAT)S.bfmt;
    if (N.fn.nvEncCreateInputBuffer(N.enc, &ci) != NV_ENC_SUCCESS) { slog("NVENC: CreateInputBuffer failed"); return false; }
    N.in = ci.inputBuffer;
    NV_ENC_CREATE_BITSTREAM_BUFFER cb;
    memset(&cb, 0, sizeof cb);
    cb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    if (N.fn.nvEncCreateBitstreamBuffer(N.enc, &cb) != NV_ENC_SUCCESS) { slog("NVENC: CreateBitstreamBuffer failed"); return false; }
    N.out = cb.bitstreamBuffer;
    slog("NVENC H.265 on the CUDA device: %dx%d (two eyes side by side), %d fps, %d Mbit/s CBR, preset P%d ultra-low-latency, no B-frames, IDR every 2 s and on request, system-memory %s input",
         w, h, S.fps, S.mbps, want, S.bfmt == NV_ENC_BUFFER_FORMAT_ABGR ? "ABGR" : "ARGB");
    return true;
}
static void nv_close(void) {
    if (!N.enc) return;
    if (N.in) N.fn.nvEncDestroyInputBuffer(N.enc, N.in);
    if (N.out) N.fn.nvEncDestroyBitstreamBuffer(N.enc, N.out);
    N.fn.nvEncDestroyEncoder(N.enc);
    N.enc = NULL, N.in = NULL, N.out = NULL;
}
static bool nv_reconfigure_rate(int kbps) {
    N.cfg.rcParams.averageBitRate = (uint32_t)kbps * 1000u;
    N.cfg.rcParams.maxBitRate = N.cfg.rcParams.averageBitRate;
    N.cfg.rcParams.vbvBufferSize = N.cfg.rcParams.averageBitRate / (uint32_t)S.fps;
    N.cfg.rcParams.vbvInitialDelay = N.cfg.rcParams.vbvBufferSize;
    NV_ENC_RECONFIGURE_PARAMS rp;
    memset(&rp, 0, sizeof rp);
    rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = N.init;
    rp.reInitEncodeParams.encodeConfig = &N.cfg;
    return N.fn.nvEncReconfigureEncoder(N.enc, &rp) == NV_ENC_SUCCESS;
}
// One picture: copy the staged pixels into the input buffer, encode, hand the bitstream to out().
// h: the colour rows; strip (2*S.dw x S.dh grey bytes, upright) / S.enc_h - h more rows under them (black where there is no strip)
static bool nv_encode(const uint8_t *src, int w, int h, const uint8_t *strip, bool force_idr, uint64_t pts, void (*out)(const uint8_t *d, size_t n, bool key, void *u), void *u) {
    NV_ENC_LOCK_INPUT_BUFFER li;
    memset(&li, 0, sizeof li);
    li.version = NV_ENC_LOCK_INPUT_BUFFER_VER;
    li.inputBuffer = N.in;
    if (N.fn.nvEncLockInputBuffer(N.enc, &li) != NV_ENC_SUCCESS) return false;
    for (int y = 0; y < h; y++) memcpy((uint8_t *)li.bufferDataPtr + (size_t)y * li.pitch, src + (size_t)(S.flip ? h - 1 - y : y) * w * 4, (size_t)w * 4);   // (a lower-left-origin window image is stored upside down)
    for (int y = h; y < S.enc_h; y++) {   // the depth strip rows: grey R=G=B, A 255 (the same bytes in ABGR and ARGB); right of the two eyes' images and below them: black
        uint8_t *row = (uint8_t *)li.bufferDataPtr + (size_t)y * li.pitch;
        memset(row, 0, (size_t)w * 4);
        if (strip && y - h < (int)S.dh)
            for (int x = 0; x < 2 * (int)S.dw; x++) { uint8_t g = strip[(size_t)(y - h) * 2 * S.dw + (size_t)x]; row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = g, row[x * 4 + 3] = 255; }
    }
    N.fn.nvEncUnlockInputBuffer(N.enc, N.in);
    NV_ENC_PIC_PARAMS pp;
    memset(&pp, 0, sizeof pp);
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputBuffer = N.in;
    pp.bufferFmt = (NV_ENC_BUFFER_FORMAT)S.bfmt;
    pp.inputWidth = (uint32_t)w, pp.inputHeight = (uint32_t)S.enc_h;
    pp.outputBitstream = N.out;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputTimeStamp = pts;
    if (force_idr) pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    NVENCSTATUS st = N.fn.nvEncEncodePicture(N.enc, &pp);
    if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) return false;
    NV_ENC_LOCK_BITSTREAM lb;
    memset(&lb, 0, sizeof lb);
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = N.out;
    if (N.fn.nvEncLockBitstream(N.enc, &lb) != NV_ENC_SUCCESS) return false;
    out((const uint8_t *)lb.bitstreamBufferPtr, lb.bitstreamSizeInBytes, lb.pictureType == NV_ENC_PIC_TYPE_IDR, u);
    N.fn.nvEncUnlockBitstream(N.enc, N.out);
    return true;
}
#else
static bool nv_load(void) { slog("built without nvEncodeAPI.h (work/deps-extra/include): the encoder is off"); return false; }
static bool nv_open(int w, int h) { (void)w, (void)h; return nv_load(); }
static void nv_close(void) {}
static bool nv_reconfigure_rate(int kbps) { (void)kbps; return false; }
static bool nv_encode(const uint8_t *src, int w, int h, const uint8_t *strip, bool force_idr, uint64_t pts, void (*out)(const uint8_t *, size_t, bool, void *), void *u) { (void)src, (void)w, (void)h, (void)strip, (void)force_idr, (void)pts, (void)out, (void)u; return false; }
#endif
#if HAVE_NVENC
#define FMT_ABGR ((int)NV_ENC_BUFFER_FORMAT_ABGR)
#define FMT_ARGB ((int)NV_ENC_BUFFER_FORMAT_ARGB)
#else
#define FMT_ABGR 0
#define FMT_ARGB 1
#endif

// ================================================================== Vulkan staging: the two eye images side by side in a host-visible buffer
static void vk_free_slots(void) {
    if (!S.vk_ok) return;
    vkDeviceWaitIdle(g_vk.dev);
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &S.slot[i];
        if (s->buf) vmaDestroyBuffer(g_vk.vma, s->buf, s->mem);
        if (s->dbuf) vmaDestroyBuffer(g_vk.vma, s->dbuf, s->dmem);
        free(s->strip);
        if (s->fence) vkDestroyFence(g_vk.dev, s->fence, NULL);
        memset(s, 0, sizeof *s);
    }
    if (S.pool) vkDestroyCommandPool(g_vk.dev, S.pool, NULL), S.pool = VK_NULL_HANDLE;
    S.vk_ok = false;
}
static bool vk_setup(size_t bytes, size_t dbytes, size_t strip_bytes) {
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    if (vkCreateCommandPool(g_vk.dev, &pi, NULL, &S.pool) != VK_SUCCESS) return false;
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &S.slot[i];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &s->buf, &s->mem, &info) != VK_SUCCESS) return false;
        s->map = info.pMappedData;
        if (dbytes) {   // the depth strip's source (both eyes' depth, 4 bytes a texel) and the grey strip made from it
            VkBufferCreateInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = dbytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationInfo dinfo;
            if (vmaCreateBuffer(g_vk.vma, &di, &ai, &s->dbuf, &s->dmem, &dinfo) != VK_SUCCESS) return false;
            s->dmap = dinfo.pMappedData;
            s->strip = calloc(1, strip_bytes);
            if (!s->strip) return false;
        }
        VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = S.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vkAllocateCommandBuffers(g_vk.dev, &ci, &s->cb) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(g_vk.dev, &fi, NULL, &s->fence) != VK_SUCCESS) return false;
    }
    S.vk_ok = true;
    return true;
}

// ================================================================== sending
static int tx_host(void *ctx, const uint8_t *buf, int n) { (void)ctx; return S.host ? compute_host_send(S.host, buf, n) : -1; }
static void sym_fov(StreamFov out[2]) {
    float vh = S.fov_deg * 0.5f * 3.14159265f / 180.0f, aspect = (float)S.ew / (float)S.eh;
    float up = tanf(vh), side = up * aspect;
    StreamFov f = {-atanf(side), atanf(side), atanf(up), -atanf(up)};
    out[0] = out[1] = f;
}
typedef struct { const Rec *rc; uint64_t t_in; } OutCtx;
static void send_unit(const uint8_t *data, size_t len, bool key, const Rec *rc, uint64_t enc_us) {
    StreamVideoMeta m;
    memset(&m, 0, sizeof m);
    m.pose_ts_ns = rc->pose_ts_ns;
    m.render_ts_ns = rc->render_ns;
    m.encode_us = (uint32_t)(enc_us > 0xffffffffull ? 0xffffffffull : enc_us);
    memcpy(m.pose.p, rc->head_p, sizeof m.pose.p), memcpy(m.pose.q, rc->head_q, sizeof m.pose.q);
    if (rc->fov[0][1] > 0)   // the field the game really drew, per eye (the client lays the picture out with it)
        for (int e = 0; e < 2; e++) m.fov[e] = (StreamFov){rc->fov[e][0], rc->fov[e][1], rc->fov[e][2], rc->fov[e][3]};
    else sym_fov(m.fov);
    m.flat = rc->mono;   // (eye_mask 1 on the wire: stream_tx.c)
    m.width = (uint16_t)S.enc_w, m.height = (uint16_t)S.eh;   // the colour plane is both eyes side by side: eye_mask 3 (STREAM_LAYOUT_SBS); with a strip the decoded frame is taller (S.enc_h), width / height stay the colour size
    if (S.depth_on) m.near_m = STREAM_DEPTH_NEAR_M, m.depth_w = (uint16_t)S.dw, m.depth_h = (uint16_t)S.dh;   // EVERY frame of a strip-carrying encoder says so (a picture without depth has a black strip, but the frame is just as tall)
    int n = stream_tx_frame(S.tx, ++S.next_id, key, &m, data, len, S.spread_us);
    if (n < 0) { slog("send failed for frame %u (%d)", S.next_id, n); return; }
    atomic_fetch_add(&S.out_frames, 1);
    atomic_fetch_add(&S.out_bytes, len);
    if (key) atomic_fetch_add(&S.out_keys, 1);
    if (rc->pose_ts_ns > 0)
        for (int i = 0; i < 64; i++)
            if (S.prx[i].t == rc->pose_ts_ns && S.prx[i].rx) {
                EnterCriticalSection(&S.mu);
                push(S.p2s_ms, &S.p2s_n, (float)(now_ns() - S.prx[i].rx) / 1e6f);
                LeaveCriticalSection(&S.mu);
                break;
            }
}
static void on_bitstream(const uint8_t *d, size_t n, bool key, void *u) {
    OutCtx *c = (OutCtx *)u;
    uint64_t t = now_ns();
    if (!n || atomic_load(&S.paused)) return;
    send_unit(d, n, key, c->rc, (t - c->t_in) / 1000);
    EnterCriticalSection(&S.mu);
    push(S.nv_ms, &S.nv_n, (float)(t - c->t_in) / 1e6f);
    push(S.enc_ms, &S.enc_n, (float)(t - c->rc->ready_ns) / 1e6f);   // the pair copied to the access unit sent
    LeaveCriticalSection(&S.mu);
}

// LARECOMP_SSHD_STREAM_PNG=<dir>: the first pairs (and one more every 10 s) as pair_<n>.png, the encoder's input, so the image path can be checked before NVENC.
static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n) {
    static uint32_t tab[256];
    if (!tab[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1; tab[i] = v; }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = tab[(c ^ p[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void png_chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) {
    uint8_t h[8] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], (uint8_t)type[3]};
    fwrite(h, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    uint32_t c = png_crc(png_crc(0, h + 4, 4), d, n);
    uint8_t t[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
    fwrite(t, 1, 4, f);
}
static void dump_png(const char *path, const uint8_t *px, int w, int h, bool bgra) {   // half size, RGB, stored (uncompressed) deflate
    int ow = w / 2, oh = h / 2;
    size_t row = 1 + (size_t)ow * 3, raw = row * oh;
    uint8_t *img = malloc(raw);
    if (!img) return;
    for (int y = 0; y < oh; y++) {
        uint8_t *o = img + y * row;
        *o++ = 0;
        for (int x = 0; x < ow; x++) {
            const uint8_t *s = px + ((size_t)(S.flip ? h - 1 - 2 * y : 2 * y) * w + 2 * x) * 4;
            *o++ = bgra ? s[2] : s[0], *o++ = s[1], *o++ = bgra ? s[0] : s[2];
        }
    }
    size_t nblk = (raw + 65534) / 65535, zn = 2 + raw + nblk * 5 + 4;
    uint8_t *z = malloc(zn), *q = z;
    if (!z) { free(img); return; }
    *q++ = 0x78, *q++ = 1;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw; i++) { a = (a + img[i]) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < raw; off += 65535) {
        size_t n = raw - off < 65535 ? raw - off : 65535;
        *q++ = off + n >= raw, *q++ = (uint8_t)n, *q++ = (uint8_t)(n >> 8), *q++ = (uint8_t)~n, *q++ = (uint8_t)(~n >> 8);
        memcpy(q, img + off, n), q += n;
    }
    uint32_t ad = (b << 16) | a;
    *q++ = (uint8_t)(ad >> 24), *q++ = (uint8_t)(ad >> 16), *q++ = (uint8_t)(ad >> 8), *q++ = (uint8_t)ad;
    FILE *f = fopen(path, "wb");
    if (f) {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
        uint8_t ih[13] = {(uint8_t)(ow >> 24), (uint8_t)(ow >> 16), (uint8_t)(ow >> 8), (uint8_t)ow, (uint8_t)(oh >> 24), (uint8_t)(oh >> 16), (uint8_t)(oh >> 8), (uint8_t)oh, 8, 2, 0, 0, 0};
        fwrite(sig, 1, 8, f);
        png_chunk(f, "IHDR", ih, 13);
        png_chunk(f, "IDAT", z, (uint32_t)(q - z));
        png_chunk(f, "IEND", NULL, 0);
        fclose(f);
    }
    free(z), free(img);
}
static void maybe_dump(const Slot *s) {
    static uint64_t n, last;
    if (!S.png_dir[0]) return;
    uint64_t t = now_ns();
    if (S.png_left <= 0 && t - last < (s->rec.mono ? 1500000000ull : 10000000000ull)) return;   // (a flat mono picture: every 1.5 s, the Gear menu is only a few seconds long)
    if (S.png_left > 0) S.png_left--;
    last = t;
    char p[300];
    snprintf(p, sizeof p, "%s\\%s_%03llu.png", S.png_dir, s->rec.mono ? "flat" : "pair", (unsigned long long)n++);
    dump_png(p, s->map, S.enc_w, S.eh, S.bfmt == FMT_ARGB);
}

// The field the game camera draws with now: the multiview / stereo camera's own P (tan of the half angles = 1 / |P00|, 1 / |P11|), so the picture and the layer the headset
// submits agree. Not known (no 3D camera for 3+ presents: menu, title): all 0 and the meta carries the assumed symmetric field.
static void rec_fov(Rec *r) {
    float p00, p11;
    uint64_t age = 0;
    memset(r->fov, 0, sizeof r->fov);
    if (xr_view_screen_mode() && xr_comfort_enabled() && S.ew > 0 && S.eh > 0) {   // menu / map / title / cutscene / loading: the flat picture fills the eye image, so it is declared
        float wd, cy;                                                              // as the comfortable screen's angle (xr_comfort.h: 60 deg wide): the client lays it out so, the rest of the lens stays empty
        float aspect = (float)S.ew / (float)S.eh;
        xr_comfort_extent_deg(XC_SCREEN, aspect, &wd, &cy);
        float h = wd * 0.5f * 3.14159265f / 180.0f, v = atanf(tanf(h) / aspect);
        for (int e = 0; e < 2; e++) r->fov[e][0] = -h, r->fov[e][1] = h, r->fov[e][2] = v, r->fov[e][3] = -v;
        static bool said;   // (screen mode: the raw game picture, eye-image sized, is what is encoded; the PC preview's small copy is only the window)
        if (!said) said = true, slog("screen mode: sending the full %dx%d game picture (not the preview's shrunk copy), declared as %.0f deg wide = %.1f px per degree at the middle", S.ew, S.eh, (double)wd, (double)S.ew / (double)wd);
        return;
    }
    if (xr_eye_main_fov(&p00, &p11, &age) && age < 3 && p00 != 0 && p11 != 0) {
        float h = atanf(1.0f / fabsf(p00)), v = atanf(1.0f / fabsf(p11));
        for (int e = 0; e < 2; e++) {
            const float *f = S.fit_tan[e];
            if (S.fit_on) r->fov[e][0] = -atanf(f[0]), r->fov[e][1] = atanf(f[1]), r->fov[e][2] = atanf(f[2]), r->fov[e][3] = -atanf(f[3]);
            else r->fov[e][0] = -h, r->fov[e][1] = h, r->fov[e][2] = v, r->fov[e][3] = -v;
        }
    }
}

#ifdef _WIN32
// The copies are waited for HERE (fence wait on the encoder thread), not noticed by the render thread at its next present: that cost one whole game frame (16.7 ms "GPU copy" in
// the stream3s log) between the copy being done and NVENC starting.
static Slot *next_copy(void) {   // the oldest slot whose copy was submitted and not encoded yet
    Slot *best = NULL;
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &S.slot[i];
        int st = atomic_load(&s->state);
        if ((st == 1 || st == 2) && (!best || s->rec.seq < best->rec.seq)) best = s;
    }
    return best;
}
// The depth strip, on the encoder thread: the slot's depth buffer (both eyes, the game's depth image size, 4 bytes a texel: a D32 float or a D24 in the low 24 bits) -> one eye's
// dw x dh grey image per eye (left eye | right eye in s->strip). Each output texel looks at 2x2 samples of its source block and keeps the NEAREST (largest stored value; reverse Z, and a
// float or a 24-bit unorm compares like an integer): a thin near object stays in the strip. stored = zb / dist - za (dist: view-space distance along the camera axis, game units),
// d = clamp(NEAR_M / z_m, 0, 1) with z_m = dist / units_per_m, grey = round(255 * sqrt(d)); no depth (stored 0 = sky / cleared) = 0.
static void depth_strip(Slot *s) {
    const Rec *r = &s->rec;
    const int dw = (int)S.dw, dh = (int)S.dh, sw = (int)r->dsw, sh = (int)r->dsh;
    const float k = STREAM_DEPTH_NEAR_M * S.units_per_m / r->zb;
    uint32_t smin = 0xffffffffu, smax = 0;
    for (int e = 0; e < 2; e++) {
        const uint32_t *px = (const uint32_t *)(s->dmap + (size_t)e * sw * sh * 4);
        for (int oy = 0; oy < dh; oy++) {
            int sy = S.flip ? dh - 1 - oy : oy, y0 = sy * sh / dh, y1 = (sy + 1) * sh / dh, ha = y1 - y0 > 0 ? y1 - y0 : 1;
            const uint32_t *ra = px + (size_t)(y0 + ha / 4) * sw, *rb = px + (size_t)(y0 + (ha * 3) / 4) * sw;
            uint8_t *o = s->strip + (size_t)oy * 2 * dw + (size_t)e * dw;
            for (int ox = 0; ox < dw; ox++) {
                int x0 = ox * sw / dw, x1 = (ox + 1) * sw / dw, wa = x1 - x0 > 0 ? x1 - x0 : 1, xa = x0 + wa / 4, xb = x0 + (wa * 3) / 4;
                uint32_t a = ra[xa], b = ra[xb], c = rb[xa], d = rb[xb], m;
                if (r->depth24) a &= 0xffffffu, b &= 0xffffffu, c &= 0xffffffu, d &= 0xffffffu;
                m = a > b ? a : b;
                { uint32_t m2 = c > d ? c : d; if (m2 > m) m = m2; }
                if (!m || (!r->depth24 && m >= 0x7f800000u)) { o[ox] = 0; continue; }   // (0, or an Inf / NaN pattern: none)
                if (m < smin) smin = m;
                if (m > smax) smax = m;
                float st = r->depth24 ? (float)m * (1.0f / 16777215.0f) : *(const float *)&m, v = st + r->za;
                float dd = v > 0 ? k * v : 0;
                o[ox] = dd <= 0 ? 0 : dd >= 1 ? 255 : (uint8_t)(255.0f * sqrtf(dd) + 0.5f);
            }
        }
    }
    if (smax) {
        float fa = r->depth24 ? (float)smin * (1.0f / 16777215.0f) : *(const float *)&smin, fb = r->depth24 ? (float)smax * (1.0f / 16777215.0f) : *(const float *)&smax;
        EnterCriticalSection(&S.mu);
        if (S.dep_smax == 0 || fa < S.dep_smin) S.dep_smin = fa;
        if (fb > S.dep_smax) S.dep_smax = fb;
        LeaveCriticalSection(&S.mu);
    }
}
static DWORD WINAPI enc_thread(void *arg) {
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    while (!atomic_load(&S.th_stop)) {
        int kb = S.nv_ok ? rate_step() : 0;
        if (kb && !nv_reconfigure_rate(kb)) slog("NVENC: the bitrate change to %d kbit/s was refused: the rate stays as configured from here", kb), S.adapt_on = false;
        Slot *s = next_copy();
        if (!s) { WaitForSingleObject(S.ev, 20); continue; }
        if (atomic_load(&s->state) == 1) {
            if (vkWaitForFences(g_vk.dev, 1, &s->fence, VK_TRUE, 8000000ull) != VK_SUCCESS) continue;
            uint64_t t1 = now_ns();
            EnterCriticalSection(&S.mu);
            push(S.cp_ms, &S.cp_n, (float)(t1 - s->rec.ready_ns) / 1e6f);
            LeaveCriticalSection(&S.mu);
            s->rec.ready_ns = t1;
            atomic_store(&s->state, 2);
        }
        bool idr = atomic_exchange(&S.want_key, false);   // (NVENC's own GOP gives the IDR every 2 s)
        maybe_dump(s);
        const uint8_t *strip = NULL;
        if (S.depth_on) {
            if (s->rec.has_depth) {
                uint64_t d0 = now_ns();
                depth_strip(s);
                strip = s->strip;
                EnterCriticalSection(&S.mu);
                push(S.dep_ms, &S.dep_n, (float)(now_ns() - d0) / 1e6f);
                LeaveCriticalSection(&S.mu);
                atomic_fetch_add(&S.dep_frames, 1);
            } else atomic_fetch_add(&S.dep_missing, 1);   // (no depth image for this picture: its strip rows black = far, never the previous picture's)
        }
        OutCtx c = {&s->rec, now_ns()};
        if (idr) S.last_key_ns = c.t_in;
        if (!nv_encode(s->map, S.enc_w, S.eh, strip, idr, S.next_id, on_bitstream, &c)) {
            static int n;
            if (n++ < 5) slog("NVENC: encoding a picture failed");
        }
        atomic_store(&s->state, 0);
    }
    return 0;
}

// ================================================================== encoder life
static void enc_stop(void) {
    if (!S.nv_ok) return;
    atomic_store(&S.th_stop, true);
    if (S.th) WaitForSingleObject(S.th, 2000), CloseHandle(S.th), S.th = NULL;
    if (S.ev) CloseHandle(S.ev), S.ev = NULL;
    nv_close();
    if (S.tx) stream_tx_free(S.tx), S.tx = NULL;
    for (int i = 0; i < NSLOT; i++) atomic_store(&S.slot[i].state, 0);
    S.nv_ok = false;
}
// The strip: asked for by the headset (HELLO caps), not refused (LARECOMP_SSHD_STREAM_DEPTH=0), from the multiview target (the only mode that has the scene depth: one image, two
// layers) and with eye sizes the quarter size divides.
static bool depth_want(int ew, int eh) {
    static int refused = -1;
    if (refused < 0) refused = env_int("LARECOMP_SSHD_STREAM_DEPTH", 1) == 0;
    return S.depth_cap && !refused && S.mv_now && ew % 4 == 0 && eh % 4 == 0 && ew >= 64 && eh >= 64;
}
static bool ensure_encoder(int ew, int eh, VkFormat fmt, bool mono) {
    int bf = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB ? FMT_ARGB : FMT_ABGR;
    if (fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB && bf == FMT_ABGR) {
        static int w;
        if (!w++) slog("eye image format %d is not 8-bit RGBA/BGRA: no picture goes out", (int)fmt);
        return false;
    }
    bool dep = depth_want(ew, eh) && !mono;
    if (S.nv_ok && S.mono != mono) { slog("%s: encoder restarted for the %s picture", mono ? "screen mode" : "back in stereo", mono ? "flat mono" : "eye pair"); enc_stop(); vk_free_slots(); }
    if (S.nv_ok && (S.ew != ew || S.eh != eh || S.bfmt != bf || S.depth_on != dep)) {
        static int dep_restarts;
        if (S.ew == ew && S.eh == eh && S.bfmt == bf && dep_restarts++ >= 8) return true;   // (only the strip changed, too often: keep what runs)
        slog("the eye image is now %dx%d%s: encoder restarted", ew, eh, S.depth_on != dep ? (dep ? ", the depth strip is wanted" : ", the depth strip is not wanted any more") : "");
        enc_stop(); vk_free_slots();
    }
    if (S.nv_ok) return true;
    uint64_t t = now_ns();
    if (t < S.next_try_ns) return false;
    S.mono = mono;
    S.ew = ew, S.eh = eh, S.enc_w = mono ? ew : ew * 2, S.bfmt = bf, S.flip = renderer_origin_lower_left();
    S.depth_on = dep, S.col_h = eh, S.dw = dep ? (uint32_t)ew / 4 : 0, S.dh = dep ? (uint32_t)eh / 4 : 0;
    S.strip_rows = dep ? (eh / 4 + 15) & ~15 : 0, S.enc_h = eh + S.strip_rows;
    slog("encoder: %s %dx%d (%s), coded %dx%d%s", mono ? "FLAT mono picture" : "eye image", ew, eh, bf == FMT_ARGB ? "B8G8R8A8" : "R8G8B8A8", S.enc_w, eh, S.flip ? ", flipped (lower-left origin)" : "");
    if (dep) slog("depth strip ON: coded picture %dx%d = colour %dx%d + %d strip rows (one eye's depth %ux%u, left eye at x 0, right at x %u, from row %d; the rest black), near %.2f m, grey = round(255*sqrt(clamp(near / z_m))) from the game's reverse-Z depth (stored = 1 / distance), %.0f units a metre",
                  S.enc_w, S.enc_h, S.enc_w, eh, S.strip_rows, S.dw, S.dh, S.dw, eh, (double)STREAM_DEPTH_NEAR_M, (double)S.units_per_m);
    if ((!S.vk_ok && !vk_setup((size_t)S.enc_w * (size_t)eh * 4, dep ? (size_t)S.enc_w * (size_t)eh * 4 : 0, dep ? (size_t)2 * S.dw * S.dh : 0)) || !nv_open(S.enc_w, S.enc_h)) {
        nv_close();
        S.next_try_ns = t + 20000000000ull;
        static int once;
        if (!once++) slog("the encoder could not be started: no picture goes out (tried again every 20 s)");
        return false;
    }
    S.tx = stream_tx_new(tx_host, NULL);
    if (!S.tx) return false;
    stream_tx_set_session(S.tx, S.token);
    S.last_key_ns = t;
    atomic_store(&S.th_stop, false);
    S.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    S.th = CreateThread(NULL, 0, enc_thread, NULL, 0, NULL);
    S.nv_ok = true;
    return true;
}

// ================================================================== the copy: both eye images, one after the other, into a slot's buffer
static void copy_pair(TexBackend *bl, TexBackend *br) {
    uint64_t t0 = now_ns();
    Slot *s = NULL;
    for (int i = 0; i < NSLOT; i++) if (atomic_load(&S.slot[i].state) == 0) { s = &S.slot[i]; break; }
    if (!s) { atomic_fetch_add(&S.dropped_busy, 1); return; }
    VkCommandBuffer cb = s->cb;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);   // (every image lives in GENERAL: vk.h)
    TexBackend *eye[2] = {bl, br};
    extern int g_mv_right_layer;   // multiview (device.c): one image for both eyes, the right eye is its layer 1 (0: the frame was not clean, the left eye twice)
    for (uint32_t e = 0; e < (S.mono ? 1u : 2u); e++) {
        uint32_t layer = bl == br && bl->stereo ? (e ? (uint32_t)g_mv_right_layer : 0) : 0;
        VkBufferImageCopy rg = {.bufferOffset = (VkDeviceSize)e * (uint32_t)S.ew * 4, .bufferRowLength = (uint32_t)S.enc_w, .bufferImageHeight = (uint32_t)S.eh,
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1}, .imageExtent = {(uint32_t)S.ew, (uint32_t)S.eh, 1}};
        vkCmdCopyImageToBuffer(cb, eye[e]->image, VK_IMAGE_LAYOUT_GENERAL, s->buf, 1, &rg);
    }
    // the depth strip's source: the scene depth of this multiview frame, layer 0 / the right eye's layer, into the slot's depth buffer (same command buffer: same submission, same fence)
    bool dep = false, d24 = false;
    uint32_t dsw = 0, dsh = 0;
    float za = 0, zb = 0;
    if (S.depth_on && s->dbuf && bl == br && bl->stereo) {
        extern TexBackend *vk_mv_scene_depth(void);
        TexBackend *d = vk_mv_scene_depth();
        float p00, p11;
        uint64_t age = 0;
        bool fresh = xr_eye_main_fov(&p00, &p11, &age) && age < 3 && xr_eye_main_zrow(&za, &zb) && zb > 0;
        d24 = d && d->format == VK_FORMAT_D24_UNORM_S8_UINT;
        if (fresh && d && d->image && (d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && d->samples == 1 && d->stereo && (d24 || d->format == VK_FORMAT_D32_SFLOAT_S8_UINT || d->format == VK_FORMAT_D32_SFLOAT) &&
            (size_t)d->width * d->height <= (size_t)S.ew * S.eh) {
            dsw = d->width, dsh = d->height;
            for (uint32_t e = 0; e < 2; e++) {
                uint32_t layer = e ? (uint32_t)g_mv_right_layer : 0;
                VkBufferImageCopy dr = {.bufferOffset = (VkDeviceSize)e * dsw * dsh * 4, .bufferRowLength = dsw, .bufferImageHeight = dsh,
                                        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1}, .imageExtent = {dsw, dsh, 1}};
                vkCmdCopyImageToBuffer(cb, d->image, VK_IMAGE_LAYOUT_GENERAL, s->dbuf, 1, &dr);
            }
            dep = true;
        } else {
            static int w;
            if (w++ < 3 && S.latch_ns) slog("depth strip: no scene depth for this picture (camera fresh %d, depth image %s): black strip", (int)fresh, d ? "unusable" : "none");
        }
    }
    VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb);
    vkResetFences(g_vk.dev, 1, &s->fence);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (vkQueueSubmit(g_vk.queue, 1, &si, s->fence) != VK_SUCCESS) { slog("submit of the readback copy failed"); return; }
    s->rec = (Rec){.mono = S.mono, .render_ns = S.latch_ns, .ready_ns = 0, .pose_ts_ns = S.latch.t_ns, .seq = ++S.copy_seq};
    memcpy(s->rec.head_p, S.latch.p, sizeof s->rec.head_p), memcpy(s->rec.head_q, S.latch.q, sizeof s->rec.head_q);
    rec_fov(&s->rec);
    s->rec.has_depth = dep, s->rec.depth24 = d24, s->rec.dsw = dsw, s->rec.dsh = dsh, s->rec.za = za, s->rec.zb = zb;
    s->rec.ready_ns = t0;   // (the copy starts here; the encoder thread waits for the fence)
    if (S.latch_ns && t0 > S.latch_ns) { EnterCriticalSection(&S.mu); push(S.rnd_ms, &S.rnd_n, (float)(t0 - S.latch_ns) / 1e6f); LeaveCriticalSection(&S.mu); }
    atomic_store(&s->state, 1);
    if (S.ev) SetEvent(S.ev);
    S.last_sub_ns = t0;
    atomic_fetch_add(&S.sub, 1);
}
static void poll_copies(void) {}   // (the encoder thread waits for its copies)

#else   // __ANDROID__ (SSHD_STREAM_HOST): the encoder is an AMediaCodec on a Surface the pair is blitted to (xr_stream_android.c); the same four seams

// the codec's output thread: one access unit. The ring finds the pair it was made from by the submit time xa_submit returned.
static void xa_out(void *u, const uint8_t *d, size_t n, bool key, uint64_t submit_ns, uint64_t out_ns) {
    (void)u, (void)out_ns;
    const Rec *rc = NULL;
    for (unsigned i = 0; i < 64; i++) if (S.ring[i].ready_ns == submit_ns) { rc = &S.ring[i]; break; }
    static const Rec none;   // (not found: the pair was not in the ring yet; sent without its pose stamp)
    if (!rc) rc = &none;
    Rec cp = *rc;   // (the ring slot may be reused while this goes out)
    OutCtx c = {&cp, submit_ns};
    if (key) S.last_key_ns = out_ns;
    on_bitstream(d, n, key, &c);
}
static void enc_stop(void) {
    if (!S.nv_ok) return;
    xa_close(S.xa);   // (joins the output thread first: nothing sends after this)
    S.xa = NULL;
    if (S.tx) stream_tx_free(S.tx), S.tx = NULL;
    S.nv_ok = false;
}
static bool ensure_encoder(int ew, int eh, VkFormat fmt, bool mono) {
    (void)mono;   // (the phone host sends eye pairs only)
    if (S.nv_ok && (S.src_w != ew || S.src_h != eh)) { slog("the eye image is now %dx%d: encoder restarted", ew, eh); enc_stop(); }
    if (S.nv_ok) return true;
    uint64_t t = now_ns();
    if (t < S.next_try_ns) return false;
    // the picture is both eyes side by side; the eye is scaled down on the GPU to LARECOMP_SSHD_STREAM_EYE_H lines (default 720) keeping the game's aspect, sizes even
    int th = env_int("LARECOMP_SSHD_STREAM_EYE_H", 720);
    if (th < 144 || th > eh) th = eh;
    int tw = (int)((int64_t)th * ew / eh + 1) & ~1;
    th &= ~1;
    S.src_w = ew, S.src_h = eh, S.flip = renderer_origin_lower_left();
    char why[160] = "";
    slog("encoder: eye image %dx%d (format %d) -> %dx%d per eye, both eyes %dx%d%s", ew, eh, (int)fmt, tw, th, tw * 2, th, S.flip ? ", flipped (lower-left origin)" : "");
    S.xa = xa_open(tw * 2, th, S.fps, enc_kbps(), xa_out, NULL, S.codec_name, sizeof S.codec_name, why, sizeof why);
    if (!S.xa) {
        S.next_try_ns = t + 20000000000ull;
        slog("the encoder could not be started (%s): no picture goes out (tried again every 20 s)", why);
        return false;
    }
    S.ew = tw, S.eh = th, S.enc_w = tw * 2;
    S.tx = stream_tx_new(tx_host, NULL);
    if (!S.tx) { xa_close(S.xa), S.xa = NULL; return false; }
    stream_tx_set_session(S.tx, S.token);
    S.last_key_ns = t;
    S.nv_ok = true;
    return true;
}
static void copy_pair(TexBackend *bl, TexBackend *br) {
    uint64_t ts = 0;
    float cpu = 0;
    int r = xa_submit(S.xa, bl, br, S.flip, &ts, &cpu);
    if (r == 0) { atomic_fetch_add(&S.dropped_busy, 1); return; }
    if (r < 0) {
        static int n;
        if (n++ < 5) slog("handing the pair to the encoder failed");
        S.next_try_ns = now_ns() + 5000000000ull;
        enc_stop();
        return;
    }
    Rec *rc = &S.ring[S.ring_n++ % 64];
    *rc = (Rec){.render_ns = S.latch_ns, .ready_ns = ts, .pose_ts_ns = S.latch.t_ns};
    memcpy(rc->head_p, S.latch.p, sizeof rc->head_p), memcpy(rc->head_q, S.latch.q, sizeof rc->head_q);
    rec_fov(rc);
    EnterCriticalSection(&S.mu);
    push(S.cp_ms, &S.cp_n, cpu);
    LeaveCriticalSection(&S.mu);
    S.last_sub_ns = ts;
    atomic_fetch_add(&S.sub, 1);
}
// (the Windows version polls its readback copies; here it passes on what the headset asked for)
static void poll_copies(void) {
    if (!S.xa) return;
    if (atomic_exchange(&S.want_key, false)) xa_request_key(S.xa);
    int kb = rate_step();
    if (kb) xa_set_bitrate(S.xa, kb);
}
#endif   // _WIN32 / __ANDROID__

// ================================================================== poses: from the headset, to the eye transform
static void qmul(const float a[4], const float b[4], float o[4]) {   // x y z w
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void qrot(const float q[4], const float v[3], float o[3]) {   // q * v * q^-1
    float t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]);
    o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]);
    o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}
// The eye transform of the latched head pose for the left (even frame) or right eye. Head pose relative to the session's reference pose (yaw and position of the first
// pose after the start or a recenter), game units. E = [R^T | -R^T * p_eye] (view space -> eye space, as xr_eye.h).
static void eye_from_pose(const HeadPose *h, bool right, float e[16]) {
    if (!S.ref_set) {
        const float yaw = xr_place_heading(h->q);   // (the body's heading, also from a headset that lies past the vertical)
        S.ref_q[0] = 0, S.ref_q[1] = sinf(yaw * 0.5f), S.ref_q[2] = 0, S.ref_q[3] = cosf(yaw * 0.5f);
        memcpy(S.ref_p, h->p, sizeof S.ref_p);
        S.ref_set = true;
        slog("reference pose: yaw %.1f deg, head at %.2f %.2f %.2f m", (double)(yaw * 57.29578f), (double)h->p[0], (double)h->p[1], (double)h->p[2]);
    }
    float rc[4] = {-S.ref_q[0], -S.ref_q[1], -S.ref_q[2], S.ref_q[3]}, q[4], d[3] = {h->p[0] - S.ref_p[0], h->p[1] - S.ref_p[1], h->p[2] - S.ref_p[2]}, p[3];
    qmul(rc, h->q, q);
    qrot(rc, d, p);
    // LARECOMP_SSHD_HEAD_GAME (default on, 0 off): yaw / pitch into the GAME camera (runtime/xr/xr_head.c: culling and aiming follow
    // the head, and movement goes where one looks), E keeps only the rest (roll, position, eye offset) in the turned camera's
    // frame. (The game may apply the head a frame off the pose this pair is tagged with.)
    static int head_game = -1;
    if (head_game < 0) { const char *hg = getenv("LARECOMP_SSHD_HEAD_GAME"); head_game = !(hg && *hg && atoi(hg) == 0); }
    if (head_game) {
        float f0[3] = {0, 0, -1}, f[3];
        qrot(q, f0, f);
        float yaw = atan2f(-f[0], -f[2]), pitch = asinf(f[1] < -1 ? -1 : f[1] > 1 ? 1 : f[1]);
        extern void xr_head_set(bool on, float yaw, float pitch);
        extern bool xr_head_applied_since(uint64_t frame);
        extern uint64_t renderer_present_count(void);
        xr_head_set(true, yaw, pitch);
        { extern void kat_sshd_set_cam_yaw(float yaw); kat_sshd_set_cam_yaw(yaw); }   // (treadmill body mode: the camera turned by the head)
        // only take yaw / pitch out of E while the game camera really takes them (else the picture would lose them)
        uint64_t pc = renderer_present_count();
        if (!xr_head_applied_since(pc > 3 ? pc - 3 : 0)) goto keep_full_rotation;
        float qy[4] = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)}, qp[4] = {sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f)}, qyp[4], qi[4], qr[4], pr[3];
        qmul(qy, qp, qyp);
        qi[0] = -qyp[0], qi[1] = -qyp[1], qi[2] = -qyp[2], qi[3] = qyp[3];
        qmul(qi, q, qr);      // the residual rotation (roll)
        qrot(qi, p, pr);      // the head's movement, in the turned camera's frame
        memcpy(q, qr, sizeof qr);
        memcpy(p, pr, sizeof pr);
    }
keep_full_rotation:;
    float off[3] = {(right ? 0.5f : -0.5f) * S.ipd_units, 0, 0}, ro[3];
    qrot(q, off, ro);
    float pe[3] = {p[0] * S.units_per_m + ro[0], p[1] * S.units_per_m + ro[1], p[2] * S.units_per_m + ro[2]};
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                     {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                     {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    memset(e, 0, 16 * sizeof *e);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) e[i * 4 + j] = r[j][i];   // R^T
        e[i * 4 + 3] = -(r[0][i] * pe[0] + r[1][i] * pe[1] + r[2][i] * pe[2]);
    }
    e[15] = 1;
}
// each eye's own asymmetric field, as the Quest's own stereo path does (xr_stereo.c, LARECOMP_SSHD_XR_FIT); only with multiview, where both eyes are one frame
static bool fit_wanted(void) {
    static int on = -1;
    if (on < 0) on = env_int("LARECOMP_SSHD_XR_FIT", 1) != 0;
    return on && g_mv_stereo && S.fov_mode == 1;
}
bool xr_stream_fit(bool allow, float f[2][4]) {
    bool ok = allow && S.net_on && !S.dead && fit_wanted();
    if (ok) {
        EnterCriticalSection(&S.mu);
        ok = S.eye_fov_ok[0] && S.eye_fov_ok[1];
        const float over = S.over_deg * 0.0174533f;
        for (int e = 0; ok && e < 2; e++)
            for (int k = 0; k < 4; k++) {   // (told as angles: left and down are negative)
                float a = (k == 0 || k == 3 ? -S.eye_fov[e][k] : S.eye_fov[e][k]) * S.fov_scale + over;
                f[e][k] = tanf(a > 1.4f ? 1.4f : a);
            }
        if (ok) {   // (the headset's own field, without the overscan, for the 2D layout: xr_comfort.h)
            float own[2][4];
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < 4; k++) own[e][k] = tanf(k == 0 || k == 3 ? -S.eye_fov[e][k] : S.eye_fov[e][k]);
            xr_comfort_set_headset_fov(own);
        }
        LeaveCriticalSection(&S.mu);
    }
    S.fit_on = ok;
    if (ok) {
        memcpy(S.fit_tan, f, sizeof S.fit_tan);
        static bool said;
        if (!said) said = true, slog("each eye image is fitted to its own field (deg left/right/up/down): L %.0f/%.0f/%.0f/%.0f, R %.0f/%.0f/%.0f/%.0f (LARECOMP_SSHD_XR_FIT=0: both symmetric)",
            atanf(f[0][0]) * 57.29578, atanf(f[0][1]) * 57.29578, atanf(f[0][2]) * 57.29578, atanf(f[0][3]) * 57.29578, atanf(f[1][0]) * 57.29578, atanf(f[1][1]) * 57.29578, atanf(f[1][2]) * 57.29578, atanf(f[1][3]) * 57.29578);
    }
    xr_comfort_set_wide(ok);   // (2D things are laid out against the field the eye images cover)
    return ok;
}
void xr_stream_eye(uint64_t next_frame, float e[16]) {
    if (!S.net_on || S.dead) return;
    bool right = next_frame & 1;
    if (!right) {   // the pair's pose is taken before its left eye and kept for the right
        EnterCriticalSection(&S.mu);
        S.latch = S.latest, S.latch_ns = now_ns();
        if (S.recenter) S.recenter = false, S.ref_set = false;
        for (int i = 0; i < 64; i++)   // (how old the pose is when a frame takes it: its arrival -> now)
            if (S.latch.valid && S.prx[i].t == S.latch.t_ns && S.prx[i].rx) { push(S.lat_ms, &S.lat_n, (float)(S.latch_ns - S.prx[i].rx) / 1e6f); break; }
        LeaveCriticalSection(&S.mu);
    }
    if (!S.latch.valid) return;
    eye_from_pose(&S.latch, right, e);
}
// ---- the Touch controllers -> the game's pad, through runtime/hle/input.c's touch_set_buttons / touch_set_sticks (the entry the Android touch overlay uses, ORed with the keyboard and the
// host's own pad, only written while a headset is served). The table of what each Touch button does is the head of runtime/xr/xr_controls.c.
extern void touch_set_buttons(uint64_t buttons);                      // runtime/hle/input.c
extern void touch_set_sticks(int32_t lx, int32_t ly, int32_t rx, int32_t ry);
static void pad_release(const char *why) {
    EnterCriticalSection(&S.mu);
    if (!S.pad_any) { LeaveCriticalSection(&S.mu); return; }
    S.pad_any = false, S.pad_buttons = 0, S.pad_lx = S.pad_ly = S.pad_rx = S.pad_ry = 0;
    memset(S.pad_held, 0, sizeof S.pad_held);
    touch_set_buttons(0), touch_set_sticks(0, 0, 0, 0);
    LeaveCriticalSection(&S.mu);
    slog("headset pad: released (%s)", why);
}
// The mapping itself (buttons, grip zones, tap / hold, comfort turn, the sword / shield motion with its linear acceleration) is runtime/xr/xr_controls.c, the same code the
// no-headset script (LARECOMP_SSHD_XRCTL_SCRIPT) and the unit test run. Here: the session's reference yaw in, the game's pad and the Joy-Con motion feed out (JOYDUAL).
static XrCtl g_xctl;
static bool g_xctl_init;
static void controls_from_pose(const StreamPoseMsg *p) {
    float ref[4];
    EnterCriticalSection(&S.mu);
    bool have_ref = S.ref_set;
    if (have_ref) memcpy(ref, S.ref_q, sizeof ref);
    if (!g_xctl_init) { XrCtlConfig cfg; xr_controls_config_default(&cfg), xr_controls_config_env(&cfg), xr_controls_init(&g_xctl, &cfg), g_xctl_init = true; }
    { extern void xr_fp_hands_pose(const StreamPoseMsg *m, const float ref_q[4]); xr_fp_hands_pose(p, have_ref ? ref : NULL); }   // (first person: Link's hands at the controllers)
    XrCtlOut o;
    { extern bool xr_chase_riding_seen(void); g_xctl.riding = xr_chase_riding_seen(); }
    { extern int xr_fp_body_state(void); extern int xr_fp_rope_lean(void); extern bool xr_fp_climb_hands(void); g_xctl.body = xr_fp_body_state(), g_xctl.rope_lean = xr_fp_rope_lean(), g_xctl.no_pull = !xr_fp_climb_hands(); }
    xr_controls_update(&g_xctl, p, have_ref ? ref : NULL, now_ns(), &o);   // (before the first picture the head's own yaw is the reference)
    if (o.recenter) { S.recenter = true; extern void xr_fp_recenter(void); xr_fp_recenter(); }   // (first person: the base heading back to the game camera's)
    uint64_t b = o.pad.buttons;
    if (b != S.pad_buttons || o.pad.lx != S.pad_lx || o.pad.ly != S.pad_ly || o.pad.rx != S.pad_rx || o.pad.ry != S.pad_ry) {
        if (S.pad_logged < 400)   // (one line per change, the first 400: the loopback test greps them)
            S.pad_logged++, slog("headset pad: buttons 0x%04llx sticks L %d,%d R %d,%d", (unsigned long long)b, (int)o.pad.lx, (int)o.pad.ly, (int)o.pad.rx, (int)o.pad.ry);
        S.pad_buttons = b, S.pad_lx = o.pad.lx, S.pad_ly = o.pad.ly, S.pad_rx = o.pad.rx, S.pad_ry = o.pad.ry;
    }
    S.pad_any = true;
    LeaveCriticalSection(&S.mu);
    if (o.menu_request) slog("headset: VR menu requested (left X held 1 s; no VR menu in this build yet)");
    atomic_store(&S.poses_seen, true);
    if ((p->flags & (STREAM_POSE_L_VALID | STREAM_POSE_R_VALID)) && !atomic_exchange(&S.hands_seen, true) && !S.joydual && !getenv("LARECOMP_SSHD_JOYDUAL")) atomic_store(&S.style_due, true);
    if (!S.joydual) { o.hand[0].on = o.hand[1].on = false; }   // (the motion feed is only advertised with the dual Joy-Con, input.c)
    xr_controls_apply(&o);
    if (o.buzz > 0) xr_stream_haptic(1, o.buzz, 0, o.buzz_ms);
    if (o.cue > 0) xr_stream_haptic(o.cue_hand, o.cue, 0, 50);
    static uint64_t last_log[2];
    uint64_t tn = now_ns();
    for (int h = 0; h < 2; h++)
        if (S.joydual && o.hand[h].on && tn - last_log[h] > 1000000000ull) {   // (once a second per hand: the switch-axes quaternion, its yaw about z (up, + = left turn) and the rates)
            last_log[h] = tn;
            const float *qsw = o.hand[h].q, *w = o.hand[h].w;
            slog("hand %c: q_switch %.3f %.3f %.3f %.3f (yaw about up %.1f deg), w %.3f %.3f %.3f rot/s", h ? 'R' : 'L', (double)qsw[0], (double)qsw[1], (double)qsw[2], (double)qsw[3],
                 (double)(2.0f * atan2f(qsw[2], qsw[3]) * 57.29578f), (double)w[0], (double)w[1], (double)w[2]);
        }
}
// The headset's eye field (STREAM_OP_FOV_L / _R) becomes the game camera's field, as the Quest's own stereo path does (xr_stereo.c fov_update): the camera is widened to cover the
// larger horizontal and the vertical angle (runtime/quality.c writes it before the game builds its projection and culling frustum); the picture's meta then carries what the
// camera drew with (rec_fov), which is also what the headset's layer is laid out with.
// Overscan (ported from that project's xr_remote.c turn hint, LARECOMP_COMPUTE_OVERSCAN_*): when the head turns, the picture is drawn wider by turn rate x (latency + a refresh) x k on each side, up to
// over_max degrees, so the compositor's reprojection of an old picture to the newest head pose does not leave black edges (measured at 300 deg/s: black 6 % -> 0 %). k is 0.5 when the pose
// is predicted ahead by the latency (half of the turn is already covered), else 1.
static void fov_apply(void) {
    if (S.fov_mode == 0 || S.base_h <= 0 || S.base_v <= 0) return;
    float lat = S.lat_ema_ms < 0 ? 60.0f : S.lat_ema_ms;
    float want = S.turn_dps * (lat + 12.0f) / 1000.0f * (S.predict_mode ? S.over_k : 1.0f);
    if (want > S.over_max) want = S.over_max;
    S.over_deg = want > S.over_deg ? want : S.over_deg * 0.985f;   // up at once, down slowly (the field must not flutter)
    if (S.over_deg < 0.25f) S.over_deg = 0;
    float rh = S.base_h + 2.0f * S.over_deg, rv = S.base_v + 2.0f * S.over_deg;
    if (rh > 170.0f) rh = 170.0f;
    if (rv > 160.0f) rv = 160.0f;
    if (fabsf(rh - S.req_h) > 0.5f || fabsf(rv - S.req_v) > 0.5f) {
        S.req_h = rh, S.req_v = rv;
        xr_fov_request(rh, rv);
        static uint64_t last;
        uint64_t t = now_ns();
        if (t - last > 2000000000ull) last = t, slog("game field of view request: %.1f x %.1f deg (headset field %.1f x %.1f + overscan %.1f deg a side, turn %.0f deg/s, latency %.0f ms)", (double)rh, (double)rv,
                                                      (double)S.base_h, (double)S.base_v, (double)S.over_deg, (double)S.turn_dps, (double)lat);
    }
}
static void fov_from_headset(int eye, uint32_t a, uint32_t b) {
    if (S.fov_mode != 1 || eye < 0 || eye > 1) return;
    float f[4] = {STREAM_FOV_UNPACK(a), STREAM_FOV_UNPACK(a >> 16), STREAM_FOV_UNPACK(b), STREAM_FOV_UNPACK(b >> 16)};   // left, right, up, down
    if (!(f[1] > f[0] && f[2] > f[3] && f[1] - f[0] < 3.0f && f[2] - f[3] < 3.0f)) return;
    EnterCriticalSection(&S.mu);
    memcpy(S.eye_fov[eye], f, sizeof f), S.eye_fov_ok[eye] = true;
    bool both = S.eye_fov_ok[0] && S.eye_fov_ok[1];
    float w0 = S.eye_fov[0][1] - S.eye_fov[0][0], w1 = S.eye_fov[1][1] - S.eye_fov[1][0], v0 = S.eye_fov[0][2] - S.eye_fov[0][3], v1 = S.eye_fov[1][2] - S.eye_fov[1][3];
    LeaveCriticalSection(&S.mu);
    if (!both) return;
    S.base_h = (w0 > w1 ? w0 : w1) * 57.29578f * S.fov_scale, S.base_v = (v0 > v1 ? v0 : v1) * 57.29578f * S.fov_scale;
    if (fit_wanted()) {   // the game camera (culling, LOD) must cover the widest side of either eye, both ways: twice the largest half angle
        float mh = 0, mv = 0;
        for (int e = 0; e < 2; e++) {
            mh = fmaxf(mh, fmaxf(-S.eye_fov[e][0], S.eye_fov[e][1]));
            mv = fmaxf(mv, fmaxf(S.eye_fov[e][2], -S.eye_fov[e][3]));
        }
        S.base_h = 2 * mh * 57.29578f * S.fov_scale, S.base_v = 2 * mv * 57.29578f * S.fov_scale;
    }
    fov_apply();
}
static atomic_int g_hud_remote;   // the headset sent its in-eye HUD place: no inset
// LARECOMP_SSHD_STREAM_HUD_INSET=0 / 1 set by hand keeps the old behaviour (edge to edge / inset)
static bool hud_from_headset_allowed(void) { return !getenv("LARECOMP_SSHD_STREAM_HUD_INSET"); }
static void on_stream(void *ctx, const StreamHdr *hd, const StreamPoseMsg *pose, const StreamControl *ctl) {
    (void)ctx;
    if (pose) {
        if (S.pose_have && (int32_t)(hd->seq - S.pose_seq) <= 0) return;
        S.pose_seq = hd->seq, S.pose_have = true;
        uint64_t rx = now_ns();
        EnterCriticalSection(&S.mu);
        S.pose_count++, S.pose_last_ns = rx;
        S.prx[S.prx_n++ % 64] = (typeof(S.prx[0])){pose->t_ns, rx};
        if ((pose->flags & STREAM_POSE_HEAD_VALID)) {
            memcpy(S.latest.p, pose->head.p, sizeof S.latest.p), memcpy(S.latest.q, pose->head.q, sizeof S.latest.q);
            S.latest.t_ns = pose->t_ns, S.latest.valid = true;
            // the pose a little AHEAD (as xr_remote_net_pose there): by the measured pose age (the picture is shown that long after the pose was taken), position along its velocity, orientation
            // turned by its angular velocity (about the tracking axes). The layer the headset submits carries this predicted pose; its compositor reprojects the rest.
            float horizon = S.predict_mode == 0 ? 0.0f : S.predict_mode == 2 ? S.predict_fixed_ms : (S.lat_ema_ms < 0 ? 60.0f : S.lat_ema_ms) + S.predict_extra_ms;
            horizon = horizon < 0 ? 0 : horizon > 150.0f ? 0.15f : horizon / 1000.0f;
            float w = sqrtf(pose->ang_vel[0] * pose->ang_vel[0] + pose->ang_vel[1] * pose->ang_vel[1] + pose->ang_vel[2] * pose->ang_vel[2]);
            S.turn_dps = w * 57.29578f;
            if (horizon > 0) {
                for (int i = 0; i < 3; i++) S.latest.p[i] += pose->lin_vel[i] * horizon;
                if (w > 1e-4f) {
                    float ang = w * horizon, sn = sinf(ang * 0.5f) / w, dq[4] = {pose->ang_vel[0] * sn, pose->ang_vel[1] * sn, pose->ang_vel[2] * sn, cosf(ang * 0.5f)}, o[4];
                    qmul(dq, S.latest.q, o);
                    float l = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2] + o[3] * o[3]);
                    for (int i = 0; i < 4; i++) S.latest.q[i] = o[i] / (l > 1e-6f ? l : 1.0f);
                }
            }
        }
        if (pose->flags & STREAM_POSE_RECENTERED) S.recenter = true;
        LeaveCriticalSection(&S.mu);
        if (!atomic_load(&S.paused)) {
            controls_from_pose(pose);
        }
        if (S.fov_mode == 1) fov_apply();
        return;
    }
    if (!ctl) return;
    switch (ctl->op) {
    case STREAM_OP_KEYFRAME: atomic_store(&S.want_key, true); break;
    case STREAM_OP_SET_BITRATE: if (ctl->a >= 2000 && ctl->a <= 400000) atomic_store(&S.req_kbps, ctl->a); break;
    case STREAM_OP_STATS: atomic_store(&S.stats, (uint64_t)ctl->a << 32 | ctl->b); atomic_store(&S.stats_new, true); break;
    case STREAM_OP_PAUSE: if (ctl->a) pad_release("the headset paused"); atomic_store(&S.paused, ctl->a != 0); slog("the headset %s the picture", ctl->a ? "paused" : "resumed"); if (!ctl->a) atomic_store(&S.want_key, true); break;
    case STREAM_OP_RECENTER: S.recenter = true; break;
    case STREAM_OP_LATENCY: {
        S.lat_us = (float)ctl->a, S.black_pm = (float)ctl->b;
        float ms = (float)ctl->a / 1000.0f;
        if (ms > 0 && ms < 1000.0f) S.lat_ema_ms = S.lat_ema_ms < 0 ? ms : S.lat_ema_ms * 0.8f + ms * 0.2f;
        S.black_pm_ema = S.black_pm_ema * 0.8f + (float)ctl->b * 0.2f;
        break;
    }
    case STREAM_OP_HUD: {   // the headset's in-eye HUD place: draw the HUD into the eye pictures that way (no inset panel)
        const float kx = (float)(ctl->a & 0xffff) / 10000.0f, ky = (float)(ctl->a >> 16) / 10000.0f, up = (float)(int16_t)(ctl->b & 0xffff) / 10000.0f, d = (float)(ctl->b >> 16) / 100.0f;
        if (!hud_from_headset_allowed() || !(kx > 0.2f && kx <= 1.5f && ky > 0.2f && ky <= 1.5f && d > 0.05f)) break;
        xr_hud_remote(kx, ky, up, d);
        if (!atomic_exchange(&g_hud_remote, 1)) {
            xr_hudpanel_set_consumer(false);
            slog("HUD: laid out in the eye pictures with the headset's own values: scale %.2f x %.2f, raised %.2f, %.2f m", (double)kx, (double)ky, (double)up, (double)d);
        }
        break;
    }
    case STREAM_OP_FOV_L: fov_from_headset(0, ctl->a, ctl->b); break;
    case STREAM_OP_FOV_R: fov_from_headset(1, ctl->a, ctl->b); break;
    default: break;
    }
}

// ================================================================== host, session, per-frame entry
static void work_lock(void *ctx) { (void)ctx; fs_save_hold(); }
static void work_unlock(void *ctx) { (void)ctx; fs_save_unlock(); }
void xr_stream_save_changed(const char *save0) {   // ".../work/<16 hex digits>/save_0"
    size_t n = strlen(save0);
    if (!S.host || n < 23) return;
    uint64_t hid = strtoull(save0 + n - 23, NULL, 16);
    if (!hid) return;
    slog("the game saved: the working copy of headset %016llx changed", (unsigned long long)hid);
    compute_host_save_changed_for(S.host, hid);
}
// The game has to start again for the headset's save. At the title or the file select: at once. In the middle of a game played here: the person at this screen is
// asked first (the progress since their last save would be lost). LARECOMP_SSHD_STREAM_SWITCH=yes|no answers without the box (tests).
static int switch_ask(void *unused) {
    (void)unused;
    const unsigned asked = atomic_load(&S.switch_round);
    const SDL_MessageBoxButtonData b[2] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Keep playing here"}, {0, 1, "Switch to the headset"}};
    const SDL_MessageBoxData d = {SDL_MESSAGEBOX_WARNING, NULL, "A headset wants to play",
                                  "A headset has connected. To play its save the game has to start again, and what was not saved here is lost.\n\nSave first if you want to keep it, then choose.", 2, b, NULL};
    int hit = 0;
    if (!SDL_ShowMessageBox(&d, &hit)) hit = 0;
    int none = 0;   // (the headset may have answered, or the question is over: a box left standing decides nothing)
    if (asked == atomic_load(&S.switch_round)) atomic_compare_exchange_strong(&S.switch_answer, &none, hit == 1 ? 1 : 2);
    return 0;
}
static void session_end(const char *why);
void xr_stream_host_stop(void);
// LARECOMP_SSHD_STREAM_SWITCH (tests): yes | no | wait (nobody answers); NULL: the person here answers the box. A scripted run (LARECOMP_INPUT /
// _INPUT_FILE) has nobody at the screen: it says yes, or what the file <input file>.switch holds at that moment.
static const char *switch_told(void) {
    static char buf[8];
    const char *e = getenv("LARECOMP_SSHD_STREAM_SWITCH"), *in = getenv("LARECOMP_INPUT_FILE");
    if (e) return e;
    if (!in && !getenv("LARECOMP_INPUT")) return NULL;
    char path[600];
    snprintf(path, sizeof path, "%s.switch", in ? in : "");
    FILE *f = in ? fopen(path, "rb") : NULL;
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    while (n && (uint8_t)buf[n - 1] <= ' ') n--;
    buf[n] = 0;
    return n ? buf : "yes";
}
// "keep playing here" (at this screen): this game is not touched; the headset is told why and turned away until the game here is at the title.
static void switch_decline(const char *why) {
    slog("%s: the game played here goes on, the headset is told so", why);
    atomic_store(&S.switch_declined, true);
    atomic_store(&S.switch_due, false);
    atomic_fetch_add(&S.switch_round, 1);
    compute_host_switch_answer(S.host, 0);   // (the working copy as the game being played knows it)
    compute_host_end_session(S.host);
}
static int switch_admit(void *ctx, uint64_t id, const char *name, char *msg, size_t cap) {
    (void)ctx; (void)id; (void)name;
    const char *told = switch_told();
    if (atomic_load(&S.switch_declined) && sshd_game_in_play() && atomic_load(&S.switch_answer) != 1 && !(told && !strcmp(told, "yes"))) {
        snprintf(msg, cap, "%s", UI_MSG_PLAYED);
        return 1;
    }
    if (atomic_exchange(&S.switch_declined, false) && atomic_load(&S.switch_answer) == 2) atomic_store(&S.switch_answer, 0), atomic_store(&S.switch_asked, false);
    S.switch_asked_ns = now_ns();   // (a box still open from before: its minute starts again with this headset)
    return 0;
}
static void switch_notice(int notice) {
    static uint64_t last;
    if (now_ns() - last < 500000000ull) return;
    last = now_ns();
    compute_host_notice(S.host, notice);
}
// The controllers the game is told of are fixed at its boot: a host's first headset with tracked hands is remembered, and the game starts again with the pair
// unless one is being played (then the next start has it). A session without any hand (a flat client) forgets it, for the next start.
static void restart_app(const char *play_dir, const char *why);
static void hands_remember(bool had) {
    if (g_settings.stream_hands == had) return;
    g_settings.stream_hands = had;
    settings_save();
}
static void style_step(void) {
    if (!atomic_exchange(&S.style_due, false)) return;
    hands_remember(true);
    if (atomic_load(&S.switch_due)) return;   // (the restart for its save brings the pair along)
    if (sshd_game_in_play()) { slog("this headset has tracked hands: the game being played goes on with a Pro Controller, the next start tells it of a Joy-Con pair"); return; }
    restart_app(S.play_dir, "starting again with a Joy-Con pair for the headset's hands (it reconnects by itself)");
}
// The game again in a new process, playing the headset's working copy play_dir.
static void restart_app(const char *play_dir, const char *why) {
    char env[1600], path[700], ini[8192];
    snprintf(env, sizeof env, "LARECOMP_SSHD_STREAM=host\nLARECOMP_SSHD_STREAM_PLAY=%s\nLARECOMP_NO_LAUNCHER=1\n", play_dir);
    snprintf(path, sizeof path, "%s/" PLAYER_SETTINGS_FILE, play_dir);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(ini, 1, sizeof ini - 1, f) : 0;
    if (f) fclose(f);
    ini[n] = 0;
    if (joydual_headset_off(ini) && !getenv("LARECOMP_SSHD_JOYDUAL")) SDL_strlcat(env, "LARECOMP_SSHD_JOYDUAL=0\n", sizeof env);   // (the headset's "motion controls off")
    slog("%s", why);
    session_end("restarting");
    xr_stream_host_stop();
    fs_save_hold();   // (no save is in the middle of being written)
    rt_restart_app(env);
}
static void switch_step(void) {
    if (!atomic_load(&S.switch_due)) { S.switch_go_ns = 0; return; }
    int answer = atomic_load(&S.switch_answer);   // 0 not asked / waiting, 1 yes, 2 no
    if (sshd_game_in_play() && answer != 1) {
        const bool asked = atomic_load(&S.switch_asked);
        switch (ui_switch(switch_told(), answer, atomic_load(&S.switch_by_headset), asked, asked ? now_ns() - S.switch_asked_ns : 0)) {
        case UI_SW_LOAD: atomic_store(&S.switch_answer, 1); break;
        case UI_SW_DECLINE: switch_decline("keep playing here"); break;
        case UI_SW_KEEP:   // its player said so, or nobody answered: the session stays, this game goes on, nothing is loaded
            slog("%s: the game played here goes on, nothing is loaded, the headset plays it", answer == 2 ? "the headset answered" : "nobody answered in 30 s");
            atomic_store(&S.switch_due, false);
            atomic_fetch_add(&S.switch_round, 1);
            compute_host_switch_answer(S.host, 0);
            atomic_store(&S.switch_answer, 0), atomic_store(&S.switch_asked, false), atomic_store(&S.switch_by_headset, false);
            break;
        case UI_SW_ASK:
            if (!atomic_exchange(&S.switch_asked, true)) {
                slog("a game is being played here: asking before switching to the headset's save");
                S.switch_asked_ns = now_ns();
                if (!switch_told()) { SDL_Thread *t = SDL_CreateThread(switch_ask, "switch-ask", NULL); if (t) SDL_DetachThread(t); }
            }
            break;
        default: break;
        }
        if (atomic_load(&S.switch_due)) switch_notice(STREAM_NOTICE_ASKING);   // (the box is on this screen: the headset would see nothing of it)
        return;
    }
    // A game in play loses what it did not save: the headset is told first, and has a few seconds to read it.
    if (sshd_game_in_play()) {
        if (!S.switch_go_ns) compute_host_switch_answer(S.host, 1), S.switch_go_ns = now_ns() + 5000000000ull, slog("the headset is told: the game starts again for its save in 5 s");
        if (now_ns() < S.switch_go_ns) { switch_notice(STREAM_NOTICE_LOADING); return; }
    }
    restart_app(S.switch_dir, "starting again to play the headset's save (the headset reconnects by itself)");
}
static void on_host_event(void *ctx, int ev, const char *text) {
    (void)ctx;
    static bool merged_changed;
    static const char *n[] = {"?", "SESSION_START", "READY", "SAVE_SYNCED", "SESSION_END", "REFUSED", "PENDING", "MERGED", "AWAY", "BACK", "SWITCH"};
    slog("compute host: %s %s", ev >= 1 && ev <= 10 ? n[ev] : "?", text ? text : "");
    // the headset's player settings (name, look, hand, HUD, comfort...) ride its save: used while it plays here, this compute's own put back when it leaves
    if (ev == 7) merged_changed = text && !strcmp(text, "changed");
    // and the game plays that headset's save (services/fs.c; it boots again when it had already read another one)
    if (ev == 2 && text && *text) {   // READY: the text is the headset's working copy
        player_settings_session_start(text);
        snprintf(S.play_dir, sizeof S.play_dir, "%s", text);
        // (KEEP_SAVE=1, tests: the game stays on its own save, no reboot)
        if (!env_int("LARECOMP_SSHD_STREAM_KEEP_SAVE", 0) && fs_stream_play(text, merged_changed)) snprintf(S.switch_dir, sizeof S.switch_dir, "%s", text), atomic_store(&S.switch_due, true);   // (xr_stream_frame decides when)
        merged_changed = false;
    } else if (ev == 10) {   // CH_EV_SWITCH: the headset's player answered
        int none = 0;
        if (atomic_load(&S.switch_due) && atomic_compare_exchange_strong(&S.switch_answer, &none, text && !strcmp(text, "yes") ? 1 : 2)) atomic_store(&S.switch_by_headset, true);
    } else if (ev == 4) player_settings_session_end(), atomic_store(&S.switch_due, false);   // SESSION_END
}
static uint64_t stable_id(void) {
    char nm[128] = "sshd-pc";
#ifdef __ANDROID__
    char dn[96];
    extern int plat_android_device_name(char *out, size_t cap);
    if (plat_android_device_name(dn, sizeof dn)) snprintf(nm, sizeof nm, "android:%s", dn);
#else
    DWORD n = sizeof nm;
    GetComputerNameA(nm, &n);
#endif
    uint64_t h = 1469598103934665603ull ^ 0x5348444cull;
    for (const char *p = nm; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h ? h : 1;
}
static int audio_send(const uint8_t *buf, int n) { return S.host ? compute_host_send(S.host, buf, n) : -1; }
static void stream_init(void) {
    S.init = true;
    InitializeCriticalSection(&S.mu);
    S.fps = env_int("LARECOMP_SSHD_STREAM_FPS", 60);
    if (S.fps < 10 || S.fps > 120) S.fps = 60;
    S.mbps = env_int("LARECOMP_SSHD_STREAM_MBPS", 40);
    if (S.mbps < 2) S.mbps = 2;
    if (S.mbps > 400) S.mbps = 400;
    S.adapt_on = env_int("LARECOMP_SSHD_STREAM_ADAPT", 1) != 0;
    S.floor_kbps = env_int("LARECOMP_SSHD_STREAM_MBPS_MIN", STREAM_ADAPT_FLOOR_KBPS / 1000) * 1000;
    adapt_reset();
    S.spread_us = env_int("LARECOMP_SSHD_STREAM_SPREAD_US", 2000);
    S.fov_deg = env_f("LARECOMP_SSHD_STREAM_FOV_DEG", 50.0f);   // (only the meta of a picture whose camera was not seen: menus)
    {   // LARECOMP_SSHD_STREAM_FOV = eye (default: the headset's own field, told by the client) | off (the game's own field) | <h>x<v> (fixed, degrees); _FOV_SCALE (1)
        const char *fv = getenv("LARECOMP_SSHD_STREAM_FOV");
        S.fov_scale = env_f("LARECOMP_SSHD_STREAM_FOV_SCALE", 1.0f);
        if (S.fov_scale < 0.3f || S.fov_scale > 2.0f) S.fov_scale = 1.0f;
        S.fov_mode = 1;
        S.lat_ema_ms = -1.0f;
        {   // LARECOMP_SSHD_STREAM_PREDICT = auto (default: the headset's measured pose age) | 0 | <ms>; _PREDICT_EXTRA_MS; LARECOMP_SSHD_STREAM_OVERSCAN_K (0.5 with prediction), _OVERSCAN_MAX (30 deg a side, 0 = none)
            const char *pr = getenv("LARECOMP_SSHD_STREAM_PREDICT");
            S.predict_mode = !pr || !*pr || !strcmp(pr, "auto") || !strcmp(pr, "1") ? 1 : atof(pr) > 0 ? 2 : 0;
            S.predict_fixed_ms = pr ? (float)atof(pr) : 0;
            S.predict_extra_ms = env_f("LARECOMP_SSHD_STREAM_PREDICT_EXTRA_MS", 0.0f);
            S.over_k = env_f("LARECOMP_SSHD_STREAM_OVERSCAN_K", 0.5f);
            S.over_max = env_f("LARECOMP_SSHD_STREAM_OVERSCAN_MAX", 30.0f);
        }
        if (fv && (!_stricmp(fv, "off") || !strcmp(fv, "0"))) S.fov_mode = 0;
        else if (fv && sscanf(fv, "%fx%f", &S.fov_fix_h, &S.fov_fix_v) == 2) S.fov_mode = 2;
    }
    S.units_per_m = env_f("LARECOMP_SSHD_UNITS_PER_M", 100.0f);
    S.ipd_units = env_f("LARECOMP_SSHD_IPD", 6.4f);
    { extern bool input_joydual_style(void); S.joydual = input_joydual_style(); }   // (LARECOMP_SSHD_JOYDUAL, on by default on a host)
    const char *pd = getenv("LARECOMP_SSHD_STREAM_PNG");
    if (pd && *pd) snprintf(S.png_dir, sizeof S.png_dir, "%s", pd), S.png_left = 5, CreateDirectoryA(pd, NULL);
#ifdef __ANDROID__
    // (the codec is picked when a headset connects: xa_open)
#else
    if (!nv_load()) { slog("NVENC is not available: no streaming, the game plays on as the plain stereo preview"); S.dead = true; return; }
#endif
    ns_init();
    ComputeHostCfg c;
    memset(&c, 0, sizeof c);
#ifdef __ANDROID__
    { char pm[96] = "Phone"; extern int plat_android_device_name(char *out, size_t cap); char dn[96]; if (plat_android_device_name(dn, sizeof dn)) { const char *nl = strchr(dn, '\n'); snprintf(pm, sizeof pm, "%s", nl ? nl + 1 : dn); } snprintf(c.model, sizeof c.model, "%s", pm); }
    c.kind = STREAM_KIND_ANDROID;
#else
    snprintf(c.model, sizeof c.model, "PC");
    c.kind = STREAM_KIND_WINDOWS;
#endif
    c.compute_id = stable_id();
    snprintf(c.app_version, sizeof c.app_version, "sshd-dev");
    c.game_version = 190;
    c.game_id = 0;   // not known: never refused on it
    c.codecs = STREAM_CODEC_H265;
    c.hw_encode = 1;
    c.max_eye_w = 2560, c.max_eye_h = 2560, c.max_fps = (uint8_t)S.fps;
    c.caps = STREAM_CAP_EYE_POSES;
    const char *dir = getenv("LARECOMP_SSHD_STREAM_DIR");
    snprintf(c.base_dir, sizeof c.base_dir, "%s", dir && *dir ? dir : "stream_compute");
    c.merge = 1;
    c.save_lock = work_lock, c.save_unlock = work_unlock;
    c.presence_port = STREAM_DEFAULT_PORT;
    c.port = STREAM_COMPUTE_PORT;
    const char *tg = getenv("LARECOMP_SSHD_STREAM_TARGETS");
    c.targets = tg && *tg ? tg : NULL;
    c.on_event = on_host_event;
    c.admit = switch_admit;
    c.on_stream = on_stream;
    S.host = compute_host_start(&c);
    if (!S.host && c.port) { c.port = 0; S.host = compute_host_start(&c); }
    if (!S.host) { slog("the compute host could not start (sockets): no streaming"); S.dead = true; return; }
#ifdef __ANDROID__
    plat_compute_hosting(1);   // (the phone keeps going in the background / with the screen off: wake + Wi-Fi + multicast locks, foreground service)
#endif
    xr_stream_audio_init(audio_send);   // (the game's final mix, Opus, to the headset while a session runs: xr_stream_audio.c)
    slog("compute streaming ON (host): announcing on UDP %d%s%s, session UDP %d, H.265 %s, %d pairs/s cap, %d Mbit/s, field of view %s, game units/m %.0f",
         STREAM_DEFAULT_PORT, tg ? " to " : " (broadcast)", tg ? tg : "", STREAM_COMPUTE_PORT, ENC_NAME, S.fps, S.mbps,
         S.fov_mode == 1 ? "the headset's eye field (client tells it)" : S.fov_mode == 2 ? "fixed" : "the game's own", (double)S.units_per_m);
}
// Hosting ends: the host stops and the locks and the foreground service are released. Call it with no session running (the app's exit path; MainActivity.onDestroy releases the Java side too).
void xr_stream_host_stop(void) {
    if (S.host) compute_host_stop(S.host), S.host = NULL;
#ifdef __ANDROID__
    plat_compute_hosting(0);
#endif
}
static void session_end(const char *why) {
    if (S.nv_ok) slog("%s: encoder stopped (%llu frames, %llu keyframes sent)", why, (unsigned long long)atomic_load(&S.out_frames), (unsigned long long)atomic_load(&S.out_keys));
    enc_stop();
    xr_stream_audio_session(0, false);
    EnterCriticalSection(&S.mu);
    memset(&S.latest, 0, sizeof S.latest), memset(&S.latch, 0, sizeof S.latch);
    S.pose_have = false, S.ref_set = false, S.net_on = false, S.token = 0;
    LeaveCriticalSection(&S.mu);
    { extern void xr_head_set(bool on, float yaw, float pitch); xr_head_set(false, 0, 0); }  // (the game camera back to the game's own)
    if (S.fov_mode == 1) xr_fov_release();
    S.fit_on = false;
    memset(S.eye_fov_ok, 0, sizeof S.eye_fov_ok), S.req_h = S.req_v = S.base_h = S.base_v = S.over_deg = 0, S.lat_ema_ms = -1.0f;
    atomic_store(&S.paused, false);
    pad_release(why);
    if (S.joydual) { float z4[4] = {0, 0, 0, 1}, z3[3] = {0, 0, 0}; input_motion_hand(0, false, z4, z3), input_motion_hand(1, false, z4, z3); }
    { extern void input_joydual_session_end(void); input_joydual_session_end(); }
    const bool hands = atomic_exchange(&S.hands_seen, false), poses = atomic_exchange(&S.poses_seen, false);
    if (poses && !hands) hands_remember(false);
}
// The game reboots inside this process (seed switch, start screen): the encoder stops before the renderer drops the old game's textures; the next picture starts it again.
RT_ON_RESET(stream_game_reboots) { if (S.net_on) session_end("the game reboots"); }
static void session_start(const ComputeStreamInfo *si) {
    if (atomic_exchange(&g_hud_remote, 0)) { xr_hud_remote(0, 0, 0, 0); xr_hudpanel_set_consumer(true); }   // (the next headset says its own; an older one gets the inset)
    if (S.net_on || S.nv_ok) session_end("session replaced");
    S.token = si->token, S.serial = si->serial;
    adapt_reset();   // (the encoder is stopped here: a new headset starts at the cap)
    S.next_id = 0;   // frame numbers run through the whole session, over every encoder restart (menus): the headset's receiver drops a frame whose number is not newer than its last
    S.depth_cap = (si->hello.caps & STREAM_CAP_DEPTH) != 0;
    S.flat_cap = (si->hello.caps & STREAM_CAP_FLAT) != 0 && env_int("LARECOMP_SSHD_STREAM_FLAT", 1) != 0;
    slog("flat screens: the headset %s (CAP_FLAT): menus / map / title / cutscenes %s", (si->hello.caps & STREAM_CAP_FLAT) ? "can show a mono picture" : "cannot", S.flat_cap ? "go out as ONE full-size mono picture (the game renders at least 1920x1080 then)" : "stay in the eye pair");
    S.ipd_units = si->hello.ipd_um ? (float)si->hello.ipd_um / 10000.0f : env_f("LARECOMP_SSHD_IPD", 6.4f);
    EnterCriticalSection(&S.mu);
    S.net_on = true;
    LeaveCriticalSection(&S.mu);
    slog("depth strip: the headset %s (CAP_DEPTH), LARECOMP_SSHD_STREAM_DEPTH=%s: the strip is %s", S.depth_cap ? "asks for it" : "does not ask for it", getenv("LARECOMP_SSHD_STREAM_DEPTH") ? getenv("LARECOMP_SSHD_STREAM_DEPTH") : "unset",
         S.depth_cap && env_int("LARECOMP_SSHD_STREAM_DEPTH", 1) ? "sent when the game draws multiview (LARECOMP_SSHD_MV=1)" : "not sent");
    slog("headset \"%s\" (%s) at %s:%u is served: display %u Hz, it asked for %ux%u per eye, ipd %.1f game units", si->hello.name, si->hello.model, si->ip, si->port, si->hello.display_hz, si->hello.eye_w,
         si->hello.eye_h, (double)S.ipd_units);
    S.last_log_ns = now_ns();
    S.lat_ema_ms = -1.0f;
    if (S.fov_mode == 2) xr_fov_request(S.fov_fix_h, S.fov_fix_v), slog("game field of view request: %.1f x %.1f deg (fixed)", (double)S.fov_fix_h, (double)S.fov_fix_v);
    xr_stream_audio_session(si->token, true);
}
// A rumble pulse for one hand of the headset (STREAM_T_HAPTIC; the client plays it with xrApplyHapticFeedback). The game's own vibration calls are inert stubs in this port (runtime/hle/input.c),
// so nothing calls this from play yet; LARECOMP_SSHD_STREAM_HAPTIC_TEST=1 sends one every 5 s to the hands in turn.
void xr_stream_haptic(int hand, float amplitude, float freq_hz, int ms) {
    if (!S.net_on || !S.token || !S.host) return;
    static uint32_t seq;
    uint8_t buf[64];
    StreamHdr h = {.version = STREAM_VERSION, .type = STREAM_T_HAPTIC, .session = S.token, .seq = seq++};
    StreamHaptic hp = {.hand = hand ? 1 : 0, .amplitude = amplitude, .freq_hz = freq_hz, .duration_ms = (uint16_t)(ms < 1 ? 1 : ms > 5000 ? 5000 : ms)};
    int n = stream_pack_haptic(buf, sizeof buf, &h, &hp);
    if (n > 0) compute_host_send(S.host, buf, n);
}
static void second_log(uint64_t t) {
    if (!S.last_log_ns) S.last_log_ns = t;
    if (t - S.last_log_ns < 1000000000ull) return;
    double secs = (double)(t - S.last_log_ns) / 1e9;
    uint64_t out = atomic_load(&S.out_frames), bytes = atomic_load(&S.out_bytes), sub = atomic_load(&S.sub);
    float e50, e95, c50, c95, n50, n95, l50, l95, a50, a95, r50, r95;
    EnterCriticalSection(&S.mu);
    pctl(S.enc_ms, S.enc_n, &e50, &e95);
    pctl(S.cp_ms, S.cp_n, &c50, &c95);
    pctl(S.nv_ms, S.nv_n, &n50, &n95);
    pctl(S.p2s_ms, S.p2s_n, &l50, &l95);
    pctl(S.lat_ms, S.lat_n, &a50, &a95);
    pctl(S.rnd_ms, S.rnd_n, &r50, &r95);
    S.enc_n = S.cp_n = S.nv_n = S.p2s_n = S.lat_n = S.rnd_n = 0;
    uint64_t pc = S.pose_count;
    LeaveCriticalSection(&S.mu);
    uint64_t pk = 0, by = 0, fail = 0;
    if (S.tx) stream_tx_stats(S.tx, &pk, &by, &fail);
    slog("enc %.0f pairs/s, %.1f Mbit/s, ready->sent %.1f/%.1f ms p50/p95 | %s %.1f/%.1f ms, %s %.1f/%.1f ms | copies %.0f/s, dropped busy %llu cap %llu, keys %llu, packets %llu, send fail %llu | poses %.0f/s, pose->sent %.1f/%.1f ms (pose wait for a frame %.1f/%.1f, frame render %.1f/%.1f), headset pose age %.1f ms",
         (double)(out - S.last_out) / secs, (double)(bytes - S.last_bytes) * 8.0 / secs / 1e6, e50, e95, CP_NAME, c50, c95, ENC_NAME, n50, n95, (double)(sub - S.last_sub) / secs, (unsigned long long)atomic_load(&S.dropped_busy),
         (unsigned long long)atomic_load(&S.dropped_fps), (unsigned long long)atomic_load(&S.out_keys), (unsigned long long)pk, (unsigned long long)fail, (double)(pc - S.last_pose_count) / secs, l50, l95, a50, a95, r50, r95, (double)S.lat_us / 1000.0);
    slog("headset reports: pose age %.1f ms (smoothed %.1f), black edge %.2f %%, head turn %.0f deg/s, prediction %s, overscan %.1f deg a side, game field %.1f x %.1f deg", (double)S.lat_us / 1000.0, (double)S.lat_ema_ms,
         (double)S.black_pm / 10.0, (double)S.turn_dps, S.predict_mode == 0 ? "off" : S.predict_mode == 2 ? "fixed" : "by the measured latency", (double)S.over_deg, (double)S.req_h, (double)S.req_v);
    if (S.depth_on) {
        float d50, d95, smin, smax;
        EnterCriticalSection(&S.mu);
        pctl(S.dep_ms, S.dep_n, &d50, &d95);
        S.dep_n = 0;
        smin = S.dep_smin, smax = S.dep_smax;
        S.dep_smin = S.dep_smax = 0;
        LeaveCriticalSection(&S.mu);
        static uint64_t last_df, last_dm;
        uint64_t df = atomic_load(&S.dep_frames), dm = atomic_load(&S.dep_missing);
        slog("depth strip: %.0f/s with depth, %.0f/s black (no scene depth), strip build on the encoder thread %.2f/%.2f ms p50/p95, stored depth range %.3g .. %.3g (nearest %.2f m, farthest seen %.1f m)",
             (double)(df - last_df) / secs, (double)(dm - last_dm) / secs, d50, d95, (double)smin, (double)smax, smax > 0 ? (double)(1.0f / smax / S.units_per_m) : 0.0, smin > 0 ? (double)(1.0f / smin / S.units_per_m) : 0.0);
        last_df = df, last_dm = dm;
    }
    xr_stream_audio_log(secs);
    S.last_log_ns = t, S.last_out = out, S.last_bytes = bytes, S.last_sub = sub, S.last_pose_count = pc;
}
// True while a connected headset that can show a mono picture (STREAM_CAP_FLAT) is looking at a flat screen (menu, map, title, cutscene, loading): the host sends ONE full-size picture
// (eye_mask 1, an encoder of its own size) and device.c renders the game at least 1920x1080 for it. Render thread.
bool xr_stream_flat_active(void) {
#ifdef _WIN32
    return S.flat_cap && S.net_on && !S.dead && xr_view_screen_mode();
#else
    return false;
#endif
}
// The HUD goes into the stream's eye images as a head-locked inset inside the comfortable view (device.c, vk_hud_inset); LARECOMP_SSHD_STREAM_HUD_INSET=0 leaves it edge to edge in the eye images.
bool xr_stream_hud_inset(void) { static int on = -1; if (on < 0) on = env_int("LARECOMP_SSHD_STREAM_HUD_INSET", 1) != 0; return on && !atomic_load(&g_hud_remote); }
void xr_stream_frame(struct NvnTexture *left, struct NvnTexture *right, uint64_t frame, bool pair_done) {
    if (S.dead || !xr_stream_wanted()) return;
    if (!S.init) stream_init();
    if (S.dead) return;
    uint64_t t = now_ns();
    switch_step();
    style_step();
    if (!S.host) return;
    ComputeStreamInfo si;
    compute_host_stream_info(S.host, &si);
    bool want = si.active && si.ready && !atomic_load(&S.switch_due);
    if (want && (!S.net_on || si.serial != S.serial)) session_start(&si);
    else if (!want && S.net_on) session_end("session ended");
    if (S.net_on) second_log(t);
    if (S.net_on) {   // (test: LARECOMP_SSHD_STREAM_HAPTIC_TEST=1)
        static int test = -1;
        static uint64_t last;
        if (test < 0) test = env_int("LARECOMP_SSHD_STREAM_HAPTIC_TEST", 0);
        if (test && t - last > 5000000000ull) { static int hand; last = t; xr_stream_haptic(hand ^= 1, 0.8f, 0, 120); slog("haptic test pulse sent to hand %c", hand ? 'R' : 'L'); }
    }
    if (S.net_on && S.pad_any && S.pose_last_ns && t > S.pose_last_ns && t - S.pose_last_ns > 500000000ull) pad_release("no pose for 0.5 s");   // (a stale button must not stay held)
    if (!S.net_on || !left || !right) return;
    poll_copies();
    if (frame < 2 || !pair_done) return;   // a pair is complete when the right eye has just been presented (device.c)
    if (atomic_load(&S.paused) || !S.token) return;
    if (S.last_sub_ns && t - S.last_sub_ns < 1000000000ull / (uint64_t)S.fps * 60 / 100) { atomic_fetch_add(&S.dropped_fps, 1); return; }
    TexBackend *bl = vk_tex(left, true), *br = vk_tex(right, true);
    if (!bl || !br || !bl->image || !br->image || bl->width != br->width || bl->height != br->height) return;
    S.mv_now = bl == br;
    if (!ensure_encoder((int)bl->width, (int)bl->height, bl->format, xr_stream_flat_active())) return;
    copy_pair(bl, br);
}
#endif   // _WIN32
