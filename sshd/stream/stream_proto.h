/* stream_proto.h - wire protocol between the phone (renders the game, encodes) and the headset (decodes, shows).
 * Design: the sister Breath of the Wild project's streaming design. Pure C11, no I/O, no game code, no platform headers: the same file is used
 * by the phone's streaming server, the Quest client and the desktop viewer/tests.
 *
 * Rules:
 *  - Every multi-byte field is little-endian on the wire and is packed/unpacked byte by byte (no struct casts), so
 *    host endianness and struct padding never matter. Floats travel as IEEE-754 binary32 bit patterns.
 *  - One UDP datagram = one packet = 16-byte header + one payload. A datagram that does not parse is dropped silently.
 *  - Poses are position (metres) + quaternion (x,y,z,w), in the headset's tracking space (OpenXR LOCAL/STAGE, y up, -z forward).
 *  - Timestamps are nanoseconds on the sender's own monotonic clock. A receiver never compares clocks directly: it echoes
 *    the timestamp it was sent (pose_ts_ns) and the sender measures the round trip itself (see STREAM_OP_PING).
 *  - Unknown trailing bytes after a known payload are an error (STREAM_E_LEN): the version number is the only way to grow a packet.
 */
#ifndef STREAM_PROTO_H
#define STREAM_PROTO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_MAGIC        0x54565353u  /* bytes 'S','S','V','T' on the wire (the sister Breath of the Wild project uses 'B','V','S','T': a peer of the other game fails the magic check and is dropped) */
#define STREAM_GAME_TAG     "SSHD"        /* the game this protocol belongs to; carried by the magic, see stream/README.md */
#define STREAM_VERSION      1
#define STREAM_HDR_SIZE     16
#define STREAM_MAX_PACKET   1400         /* whole datagram; fits a 1500-byte MTU with IP/UDP, also over USB NCM and Wi-Fi */
#define STREAM_MODEL_LEN    16
#define STREAM_DEVNAME_LEN  48           /* device names (compute and headset) on the wire, NUL included */
#define STREAM_NAME_LEN     16
#define STREAM_DEFAULT_PORT 47820        /* the PRESENCE (OFFER) datagram is broadcast to this port; clients listen on it (co-op presence is 47801: no collision) */
#define STREAM_COMPUTE_PORT 47821        /* a compute's own session socket (video, audio, control, saves); the port is advertised in PRESENCE, so any port works */
#define STREAM_COMPUTE_PROTO 1           /* the compute handshake/save protocol revision: a different one is refused with a message */
#define STREAM_SAVE_PATH    112          /* longest relative save path (bytes, NUL included) */
#define STREAM_SAVE_PER_PART 8           /* files per manifest datagram */
#define STREAM_SAVE_CHUNK   1200         /* bytes of file data per SAVE_DATA */

enum StreamType {
    STREAM_T_HELLO    = 1,  /* headset -> phone: who I am, what I can decode, my display and optics */
    STREAM_T_ACK      = 2,  /* phone -> headset: accepted or refused, and the chosen stream parameters */
    STREAM_T_POSE     = 3,  /* headset -> phone, 120-250 Hz: head pose, controllers, input, feedback numbers */
    STREAM_T_VIDEO    = 4,  /* phone -> headset: one chunk of one encoded frame (color, depth or motion plane) */
    STREAM_T_AUDIO    = 5,  /* both ways: one Opus frame. Down: game audio (stereo). Up: the headset microphone (mono) for co-op voice */
    STREAM_T_HAPTIC   = 6,  /* phone -> headset: a rumble pulse for one hand */
    STREAM_T_CONTROL  = 7,  /* both ways: ping/pong, keyframe request, rate changes, stats, bye */
    STREAM_T_OFFER    = 8,  /* compute -> broadcast: the compute's PRESENCE (offline discovery, once a second): name, kind, versions, state */
    STREAM_T_SAVE_MANIFEST = 9,   /* both ways: "these files are on offer" (per file: path, size, mtime, sha256), in parts of up to 8 files */
    STREAM_T_SAVE_GET  = 10,      /* both ways: send me bytes [offset, offset+len) of file idx of manifest id (the receiver pulls) */
    STREAM_T_SAVE_DATA = 11,      /* both ways: those bytes */
    STREAM_T_SAVE_DONE = 12       /* both ways: "I stored manifest id: this is how it went" */
};

enum StreamErr {
    STREAM_OK       = 0,
    STREAM_E_SHORT  = -1,   /* datagram or buffer too small */
    STREAM_E_MAGIC  = -2,
    STREAM_E_VERSION= -3,
    STREAM_E_TYPE   = -4,
    STREAM_E_LEN    = -5,   /* payload length does not match what the type needs */
    STREAM_E_RANGE  = -6,   /* a field is out of its legal range */
    STREAM_E_PATH   = -7    /* a save path is not a plain relative path */
};

/* ---- common header ---------------------------------------------------------------------------------------------------- */
typedef struct {
    uint8_t  version;       /* STREAM_VERSION */
    uint8_t  type;          /* enum StreamType */
    uint16_t flags;         /* per type, 0 unless the type says */
    uint32_t session;       /* chosen by the headset in HELLO (random, non-zero); 0 only in OFFER and the first HELLO retry */
    uint32_t seq;           /* per sender and per type, +1 per packet, wraps; gaps = loss */
} StreamHdr;

/* ---- shared small types ------------------------------------------------------------------------------------------------ */
typedef struct { float p[3]; float q[4]; } StreamPose;           /* position m; quaternion x,y,z,w (unit) */
typedef struct { float left, right, up, down; } StreamFov;       /* OpenXR style half angles in radians: left/down negative */

/* ---- HELLO ------------------------------------------------------------------------------------------------------------ */
enum { STREAM_NOTICE_ASKING = 1,   /* STREAM_OP_NOTICE: the computer is being played, it asks there before it loads this headset's save */
       STREAM_NOTICE_LOADING = 2 };  /* it is about to start again and load this headset's save */
enum { STREAM_ROLE_HEADSET = 1, STREAM_ROLE_VIEWER = 2 };        /* viewer: the desktop test client */
enum { STREAM_CODEC_NONE = 0, STREAM_CODEC_H265 = 1, STREAM_CODEC_AV1 = 2, STREAM_CODEC_H264 = 4 };  /* bit mask in HELLO, one value in ACK */
enum {
    STREAM_CAP_DEPTH    = 1,   /* can use a depth side stream */
    STREAM_CAP_MOTION   = 2,   /* can use a motion-vector side stream (space warp) */
    STREAM_CAP_FOVEATED = 4,   /* understands the distorted/foveated eye layout (STREAM_LAYOUT_FOVEATED) */
    STREAM_CAP_OPUS     = 8,
    STREAM_CAP_HAPTIC   = 16,
    STREAM_CAP_EYE_POSES= 32,  /* sends per-eye poses in POSE (otherwise the phone derives them from ipd_um) */
    STREAM_CAP_FLAT     = 64   /* shows a MONO full-size picture (VIDEO eye_mask 1, StreamVideoMeta.flat) on a flat quad: the host sends the game's flat screens (menu, map, title, cutscene) that way. A host never sends it to a headset without this bit (an older client would draw the picture as a single eye of an SBS pair) */
};
typedef struct {
    uint8_t   role;
    uint8_t   codecs;                    /* mask of STREAM_CODEC_* the receiver can hardware-decode at eye_w x eye_h */
    uint32_t  caps;                      /* STREAM_CAP_* */
    uint64_t  device_id;                 /* same stable per-install id the co-op presence datagram uses; never 0 */
    char      model[STREAM_MODEL_LEN];   /* "Quest 3", "Quest 3S", "PC" (NUL padded, printable ASCII) */
    uint16_t  display_hz;                /* 72, 90, 120 */
    uint16_t  eye_w, eye_h;              /* the largest per-eye image the receiver asks for */
    uint16_t  ipd_um;                    /* interpupillary distance, micrometres */
    uint32_t  max_bitrate_kbps;          /* what the link and decoder can take; 0 = no opinion */
    StreamFov fov[2];                    /* per eye (0 left), as the headset reports them */
    char      name[STREAM_DEVNAME_LEN];  /* the headset's name as its owner sees it ("Alex's Quest 3"): printable UTF-8, 48 bytes */
    uint32_t  nonce;                     /* random, echoed in the ACK so a retried HELLO matches its answer (the session token comes from the compute) */
    uint16_t  proto;                     /* STREAM_COMPUTE_PROTO of the sender */
    uint16_t  game_version;              /* the game version the headset's game is (190 = 1.9.0); 0 = not known */
    uint64_t  game_id;                   /* GAMELIB_ID of the headset's game code; 0 = not known */
} StreamHello;

/* ---- ACK -------------------------------------------------------------------------------------------------------------- */
enum { STREAM_LAYOUT_SBS = 0, STREAM_LAYOUT_STACKED = 1, STREAM_LAYOUT_TWO_STREAMS = 2, STREAM_LAYOUT_FOVEATED = 3 };
enum { STREAM_REFUSE_NONE = 0, STREAM_REFUSE_BUSY = 1, STREAM_REFUSE_VERSION = 2, STREAM_REFUSE_CODEC = 3, STREAM_REFUSE_NO_GAME = 4,
       STREAM_REFUSE_GAME_VERSION = 5, STREAM_REFUSE_GAME_CODE = 6, STREAM_REFUSE_NOT_READY = 7 };
enum { STREAM_ACKF_PENDING_SAVE = 1 };   /* the compute holds progress for THIS headset that never reached it (the link died): pending_gen / pending_mtime */
typedef struct {
    uint8_t  accepted;                   /* 1 = stream starts, 0 = refused (reason) */
    uint8_t  reason;                     /* STREAM_REFUSE_* */
    uint8_t  codec;                      /* one STREAM_CODEC_* */
    uint8_t  fps;                        /* render/encode rate the phone will try to hold (36, 45...) */
    uint16_t eye_w, eye_h;               /* encoded size of ONE eye; the video plane is (SBS: 2*eye_w x eye_h) */
    uint32_t bitrate_kbps;
    uint8_t  layout;                     /* STREAM_LAYOUT_* */
    uint8_t  audio_codec;                /* 0 none, 1 Opus 48 kHz stereo */
    uint16_t flags;                      /* STREAM_ACKF_* */
    uint64_t server_time_ns;             /* phone clock when the ACK was sent (logging only) */
    uint32_t nonce;                      /* the HELLO's nonce. The ACK's header.session is the SESSION TOKEN, chosen by the compute: every later packet carries it */
    uint32_t pending_gen;                /* (PENDING_SAVE) the compute's save generation */
    uint64_t pending_mtime;              /* (PENDING_SAVE) unix seconds of its newest file */
    char     msg[96];                    /* a sentence for the person when refused ("This compute runs game 1.6.0, yours is 1.9.0"); "" otherwise */
} StreamAck;

/* ---- POSE (+ input), headset -> phone, 120-250 Hz -------------------------------------------------------------------- */
enum {
    STREAM_POSE_HEAD_VALID = 1, STREAM_POSE_L_VALID = 2, STREAM_POSE_R_VALID = 4, STREAM_POSE_EYES = 8,
    STREAM_POSE_RECENTERED = 16  /* the player recentered: the phone must re-anchor its camera */
};
enum {  /* button bits in StreamController.buttons: the Touch controller, same meaning on both hands where it exists */
    STREAM_BTN_A_X = 1, STREAM_BTN_B_Y = 2, STREAM_BTN_STICK = 4, STREAM_BTN_MENU = 8,
    STREAM_BTN_TRIGGER_TOUCH = 16, STREAM_BTN_GRIP_TOUCH = 32, STREAM_BTN_THUMB_REST = 64
};
typedef struct {
    StreamPose aim;                      /* pointing ray pose */
    StreamPose grip;                     /* hand/handle pose */
    uint32_t   buttons;                  /* STREAM_BTN_* */
    float      trigger, squeeze;         /* 0..1 */
    float      stick_x, stick_y;         /* -1..1 */
    float      lin_vel[3], ang_vel[3];   /* grip velocity (m/s, rad/s) in tracking space: the sword-swing / throw analysis (xr_body.c) needs it */
} StreamController;
typedef struct {
    uint64_t   t_ns;                     /* headset clock: the time of this sample (echoed back in VIDEO meta as pose_ts_ns) */
    uint32_t   last_frame_id;            /* newest video frame fully decoded and shown (loss/late feedback; 0 = none yet) */
    uint16_t   flags;                    /* STREAM_POSE_* */
    uint16_t   decode_us;                /* decode time of that frame, microseconds, saturating */
    StreamPose head;
    float      lin_vel[3], ang_vel[3];   /* head velocities (m/s, rad/s): lets the phone predict to the display time */
    StreamController ctl[2];             /* 0 left, 1 right */
    StreamPose eye[2];                   /* only when STREAM_POSE_EYES: per-eye pose in tracking space */
} StreamPoseMsg;

/* ---- VIDEO chunk ------------------------------------------------------------------------------------------------------ */
enum { STREAM_VF_KEY = 1, STREAM_VF_META = 2, STREAM_VF_LAST = 4, STREAM_VF_SIDE = 8,
       STREAM_VF_DEPTH = 16,
       STREAM_VF_MOTION = 32 };   /* MOTION strip beside the depth strip (spec v2), on every chunk like DEPTH: chunk 0 carries 4 more meta bytes (motion_scale) */  /* HAS_DEPTH, set on EVERY chunk of the frame: the frame is (2*EW) x (EH + EH/4), colour on top and the depth strip below.
                                   Chunk 0 then carries STREAM_DEPTH_META more meta bytes and that many fewer data bytes; the other chunks are unchanged.
                                   Only sent to a headset whose HELLO has STREAM_CAP_DEPTH: an old client never sees it (it would stretch the taller frame). */
#define STREAM_DEPTH_REV    1       /* strip layout revision, sent in the chunk fec_group byte when STREAM_VF_DEPTH is set */
#define STREAM_DEPTH_NEAR_M 0.25f   /* d = clamp(NEAR_M / z_m, 0, 1); strip grey = round(255*sqrt(d)); sky/none = 0 */
#define STREAM_DEPTH_META   8       /* extra meta bytes in chunk 0 with STREAM_VF_DEPTH: near_m 4, depth_w 2, depth_h 2 */
#define STREAM_MOTION_META  4       /* extra meta bytes in chunk 0 with STREAM_VF_MOTION: motion_scale 4 */
#define STREAM_VF_EXTRA(vf) ((((vf) & STREAM_VF_DEPTH) ? STREAM_DEPTH_META : 0) + (((vf) & STREAM_VF_MOTION) ? STREAM_MOTION_META : 0))   /* meta bytes the flags add to chunk 0 (and data bytes it loses) */
#define STREAM_MOTION_SCALE 2.0f    /* motion strip: R = 128 + clamp(dx / scale), G = 128 + clamp(dy / scale), B = 128; dx, dy in eye pixels of the full-size picture (previous picture -> this one); the strip is at x = 2*depth_w .. 4*depth_w, y = height, left eye then right */
enum { STREAM_PLANE_COLOR = 0, STREAM_PLANE_DEPTH = 1, STREAM_PLANE_MOTION = 2 };
typedef struct {                          /* present only in chunk 0 of a frame (flag STREAM_VF_META) */
    uint64_t   pose_ts_ns;               /* the headset sample time (POSE.t_ns) of the head pose this frame was rendered for */
    uint64_t   render_ts_ns;             /* phone clock at the start of this frame's render (logging, pacing) */
    uint32_t   encode_us;                /* time the encoder took for this frame */
    StreamPose pose;                     /* the head pose the frame was RENDERED with: the headset submits the layer with exactly this */
    StreamFov  fov[2];                   /* the fov each eye was rendered with (the projection layer's per-eye fov) */
    uint16_t   width, height;            /* COLOUR plane size (with depth the encoded frame is taller: height + height/4, the strip starts at y = height) */
    float      near_m;                   /* STREAM_VF_DEPTH only (else 0): the NEAR_M the strip was encoded with */
    uint16_t   depth_w, depth_h;         /* STREAM_VF_DEPTH only: ONE eye depth image (EW/4 x EH/4); left eye at x=0, right at x=depth_w, y=height */
    float      motion_scale;             /* STREAM_VF_MOTION only (else 0): eye pixels per grey step of the motion strip */
    uint8_t    flat;                     /* not on the wire: set on unpack when the chunk's eye_mask is 1 (a mono flat picture; width / height are its size, fov[0] its field as a flat quad: STREAM_CAP_FLAT) */
} StreamVideoMeta;
typedef struct {
    uint32_t   frame_id;                 /* +1 per frame, per plane stream shares the id of its colour frame */
    uint16_t   chunk_idx, chunk_cnt;     /* 0-based, count (1..STREAM_MAX_CHUNKS) */
    uint16_t   vflags;                   /* STREAM_VF_* */
    uint8_t    codec;                    /* STREAM_CODEC_* */
    uint8_t    eye_mask;                 /* 1 left, 2 right, 3 both (side by side in one bitstream) */
    uint8_t    plane;                    /* STREAM_PLANE_* */
    uint8_t    fec_group;                /* reserved for forward error correction (0 = none in version 1) */
    StreamVideoMeta meta;                /* valid when vflags & STREAM_VF_META (chunk_idx == 0) */
    const uint8_t *data;                 /* unpack: points into the datagram; pack: the caller's bytes */
    uint16_t   len;                      /* payload bytes in this chunk */
} StreamVideoChunk;
#define STREAM_MAX_CHUNKS 1024           /* 1024 * ~1300 B = 1.3 MB: far above one frame */

/* ---- AUDIO, HAPTIC, CONTROL, OFFER ------------------------------------------------------------------------------------ */
typedef struct {
    uint64_t sample_pos;                 /* 48 kHz sample index of the first sample: the receiver's jitter buffer orders and fills by it */
    uint8_t  codec;                      /* 1 = Opus */
    uint8_t  channels;                   /* 1 or 2 */
    uint16_t frame_samples;              /* per channel: 120, 240, 480, 960 */
    const uint8_t *data;                 /* the Opus packet */
    uint16_t len;
} StreamAudio;
typedef struct {
    uint8_t hand;                        /* 0 left, 1 right */
    uint8_t reserved;
    float   amplitude;                   /* 0..1 */
    float   freq_hz;                     /* 0 = the device default */
    uint16_t duration_ms;
} StreamHaptic;
enum {
    STREAM_OP_PING = 1,                  /* a = ping id, t_ns = sender's clock; the peer answers PONG with the same a and t_ns */
    STREAM_OP_PONG = 2,
    STREAM_OP_KEYFRAME = 3,              /* headset -> phone: the decoder lost sync, send an IDR now */
    STREAM_OP_SET_BITRATE = 4,           /* a = kbps (headset asks the phone to adapt to the link) */
    STREAM_OP_SET_FPS = 5,               /* a = fps */
    STREAM_OP_STATS = 6,                 /* headset -> phone every second: a = frames shown, b = frames missed (late/lost) */
    STREAM_OP_BYE = 7,                   /* either side: the session ends; a = reason (STREAM_BYE_*) */
    STREAM_OP_PAUSE = 8,                 /* headset -> phone: a = 1 headset off the head / menu: stop encoding; 0 resume */
    STREAM_OP_RECENTER = 9,              /* headset -> phone: re-anchor */
    STREAM_OP_SAVE_FLUSH = 10,           /* headset -> compute: offer me whatever the game saved that I have not stored (before a disconnect) */
    STREAM_OP_SAVE_FLUSHED = 11,         /* compute -> headset: everything is offered and acknowledged; a = gen */
    STREAM_OP_SAVE_TAKE = 12,            /* headset -> compute: "take it": send me your pending progress as a PENDING manifest */
    STREAM_OP_SAVE_KEEP_MINE = 13,       /* headset -> compute: "keep mine": archive your pending progress (never deleted), expect my BASE */
    STREAM_OP_LATENCY = 14,              /* headset -> compute every second: a = mean pose age in microseconds (pose sample -> picture decoded), b = black-edge permille (logging) */
    STREAM_OP_FOV_L = 15,                /* headset -> compute (about once a second): the left eye's OpenXR field: a = left | right << 16, b = up | down << 16, each an int16 in 1e-4 rad (left, down negative) */
    STREAM_OP_FOV_R = 16,                /* the same for the right eye */
    STREAM_OP_SAVE_APPLIED = 17,         /* headset -> compute: the save of generation a is IN my save folder (verified and stored), not merely received: only now is the compute's copy no longer "unsynced" */
    STREAM_OP_HUD = 18,                  /* VR headset -> compute (about once a second): its own in-eye HUD place, so the streamed eye pictures lay the HUD out as the headset would itself:
                                            a = scale x | scale y << 16 (each in 1e-4), b = raise in NDC (int16, 1e-4) | HUD depth in cm << 16 */
    STREAM_OP_WAIT = 19,                 /* compute -> headset, from its link thread: "I am here, still busy with a save, please wait"; a = the HELLO's nonce while connecting */
    STREAM_OP_NOTICE = 20,               /* compute -> headset, repeated while it holds: a = STREAM_NOTICE_*, something the player should know before it happens */
    STREAM_OP_SWITCH_ANSWER = 21,        /* headset -> compute: the answer to STREAM_NOTICE_ASKING: a = 1 load my save, 2 keep playing the computer's game */
    STREAM_OP_LAST = STREAM_OP_SWITCH_ANSWER
};
#define STREAM_FOV_PACK(x) ((uint32_t)(uint16_t)(int16_t)((x) * 10000.0f + ((x) < 0 ? -0.5f : 0.5f)))
#define STREAM_FOV_UNPACK(v) ((float)(int16_t)(uint16_t)(v) * 1e-4f)
typedef struct { uint8_t op; uint32_t a, b; uint64_t t_ns; } StreamControl;
enum { STREAM_BYE_NOT_STORED = 1 };      /* the compute could not store the headset's save (the headset still has it: it connects again) */
enum { STREAM_OFFER_BUSY = 1 };          /* a headset is already connected (state IN_USE) */
enum { STREAM_KIND_ANDROID = 1, STREAM_KIND_WINDOWS = 2 };
enum { STREAM_CSTATE_FREE = 0, STREAM_CSTATE_IN_USE = 1, STREAM_CSTATE_STARTING = 2, STREAM_CSTATE_ERROR = 3 };
typedef struct {                         /* the compute's presence, about once a second while "Compute host" is on */
    uint64_t device_id;                  /* the compute's stable id (never 0; the co-op device id) */
    char     name[STREAM_DEVNAME_LEN];   /* the compute's name: typed, else the device's own (Bluetooth / device name), 48 bytes */
    char     model[STREAM_MODEL_LEN];    /* "Red Magic 10 Pro", "PC": cut to 15 characters */
    uint8_t  kind;                       /* STREAM_KIND_* */
    uint8_t  state;                      /* STREAM_CSTATE_* */
    uint8_t  hw_encode;                  /* 1: a hardware encoder was found for the codecs below */
    uint8_t  reserved;
    uint16_t proto;                      /* STREAM_COMPUTE_PROTO */
    char     app_version[16];            /* the app's version text ("0.7.3-quest") */
    uint16_t game_version;               /* the game this compute runs (190) */
    uint64_t game_id;                    /* GAMELIB_ID of its game code */
    uint16_t port;                       /* where to send HELLO (UDP) */
    uint16_t oflags;                     /* STREAM_OFFER_* */
    uint32_t caps;                       /* STREAM_CAP_* the server supports */
    uint8_t  codecs;                     /* STREAM_CODEC_* mask the server can encode */
    uint8_t  max_fps;
    uint16_t max_eye_w, max_eye_h;       /* the largest per-eye picture it will encode */
    char     using_name[STREAM_DEVNAME_LEN];  /* state IN_USE: the name of the headset using it; else "" */
    char     state_text[48];             /* state ERROR / STARTING: one line for the person; else "" */
} StreamOffer;

/* ---- SAVE channel: manifests, pulls, data, receipts ------------------------------------------------------------------ */
enum { STREAM_SAVE_BASE = 1,      /* the headset's save, offered to the compute at connect: it becomes the compute's working copy */
       STREAM_SAVE_CHANGES = 2,   /* the compute's working copy after a game save / at disconnect: the headset stores what changed */
       STREAM_SAVE_PENDING = 3 }; /* the compute's unsynced progress from an earlier session, sent because the headset asked to take it */
enum { STREAM_SAVE_R_CONNECT = 1, STREAM_SAVE_R_AUTOSAVE = 2, STREAM_SAVE_R_DISCONNECT = 3, STREAM_SAVE_R_RESUME = 4, STREAM_SAVE_R_TAKE = 5 };
typedef struct {
    char     path[STREAM_SAVE_PATH];     /* relative, '/' separators, no "..", no drive, no leading '/' (NUL padded) */
    uint64_t size, mtime;                /* bytes; unix seconds */
    uint8_t  sha256[32];
} StreamSaveEntry;
typedef struct {
    uint32_t manifest_id;                /* the offerer's counter: one offer = one id, whatever it has parts for */
    uint16_t part, parts;                /* 0-based part, count */
    uint8_t  role, reason;               /* STREAM_SAVE_*, STREAM_SAVE_R_* */
    uint32_t gen;                        /* the compute's save generation this belongs to (0 for a BASE) */
    uint16_t total_files;                /* files in the whole manifest */
    uint8_t  n;                          /* entries in this part (<= STREAM_SAVE_PER_PART) */
    StreamSaveEntry e[STREAM_SAVE_PER_PART];
} StreamSaveManifest;
typedef struct { uint32_t manifest_id; uint16_t file_idx; uint64_t offset; uint16_t len; } StreamSaveGet;   /* file_idx counts across all parts */
enum { STREAM_SAVE_DF_EOF = 1, STREAM_SAVE_DF_ERROR = 2 };
typedef struct {
    uint32_t manifest_id; uint16_t file_idx, flags; uint64_t offset;
    const uint8_t *data; uint16_t len;
} StreamSaveData;
enum { STREAM_SAVE_OK = 0, STREAM_SAVE_HASH_FAIL = 1, STREAM_SAVE_STORE_FAIL = 2, STREAM_SAVE_REJECTED = 3, STREAM_SAVE_STALE = 4 };
typedef struct { uint32_t manifest_id, gen; uint8_t status; uint16_t stored, same; } StreamSaveDone;   /* stored: files written; same: files already identical */
int stream_save_path_ok(const char *path);   /* 1 when path is a plain relative path inside the save tree */

/* ---- header ----------------------------------------------------------------------------------------------------------- */
/* Writes the 16-byte header. Returns STREAM_HDR_SIZE or a negative StreamErr. */
int stream_hdr_pack(uint8_t *buf, size_t cap, const StreamHdr *h);
/* Parses and validates magic, version (exactly STREAM_VERSION), type (1..12). On success payload and payload_len describe the bytes after the header. */
int stream_hdr_unpack(const uint8_t *buf, size_t len, StreamHdr *h, const uint8_t **payload, size_t *payload_len);

/* ---- whole packets: each pack_* writes header + payload and returns the datagram size, or a negative StreamErr.
 * Each unpack_* takes the PAYLOAD from stream_hdr_unpack and returns STREAM_OK or a negative StreamErr. ------------------ */
int stream_pack_hello(uint8_t *buf, size_t cap, StreamHdr *h, const StreamHello *m);
int stream_unpack_hello(const uint8_t *p, size_t n, StreamHello *m);
int stream_pack_ack(uint8_t *buf, size_t cap, StreamHdr *h, const StreamAck *m);
int stream_unpack_ack(const uint8_t *p, size_t n, StreamAck *m);
int stream_pack_pose(uint8_t *buf, size_t cap, StreamHdr *h, const StreamPoseMsg *m);
int stream_unpack_pose(const uint8_t *p, size_t n, StreamPoseMsg *m);
int stream_pack_video(uint8_t *buf, size_t cap, StreamHdr *h, const StreamVideoChunk *m);
int stream_unpack_video(const uint8_t *p, size_t n, StreamVideoChunk *m);
int stream_pack_audio(uint8_t *buf, size_t cap, StreamHdr *h, const StreamAudio *m);
int stream_unpack_audio(const uint8_t *p, size_t n, StreamAudio *m);
int stream_pack_haptic(uint8_t *buf, size_t cap, StreamHdr *h, const StreamHaptic *m);
int stream_unpack_haptic(const uint8_t *p, size_t n, StreamHaptic *m);
int stream_pack_control(uint8_t *buf, size_t cap, StreamHdr *h, const StreamControl *m);
int stream_unpack_control(const uint8_t *p, size_t n, StreamControl *m);
int stream_pack_offer(uint8_t *buf, size_t cap, StreamHdr *h, const StreamOffer *m);
int stream_unpack_offer(const uint8_t *p, size_t n, StreamOffer *m);
int stream_pack_save_manifest(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveManifest *m);
int stream_unpack_save_manifest(const uint8_t *p, size_t n, StreamSaveManifest *m);
int stream_pack_save_get(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveGet *m);
int stream_unpack_save_get(const uint8_t *p, size_t n, StreamSaveGet *m);
int stream_pack_save_data(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveData *m);
int stream_unpack_save_data(const uint8_t *p, size_t n, StreamSaveData *m);
int stream_pack_save_done(uint8_t *buf, size_t cap, StreamHdr *h, const StreamSaveDone *m);
int stream_unpack_save_done(const uint8_t *p, size_t n, StreamSaveDone *m);

/* Largest video payload per chunk so that a chunk-0 datagram (with META) still fits STREAM_MAX_PACKET. */
size_t stream_video_max_payload(int with_meta);

/* ---- frame chunker and reassembler ------------------------------------------------------------------------------------ */
/* Splits one encoded frame into chunks. For i in 0..chunk_cnt-1 call stream_frame_chunk(); each returns the datagram size.
 * The caller fills h (session, seq; seq is incremented by the caller). meta is copied into chunk 0 only. */
int stream_frame_chunk_count(size_t frame_len);
int stream_frame_chunk_count_ex(size_t frame_len, int depth);   /* depth: the frame is sent with STREAM_VF_DEPTH */
int stream_frame_chunk_count_x(size_t frame_len, unsigned vflags);   /* the same from the flags (STREAM_VF_DEPTH | STREAM_VF_MOTION) */
int stream_frame_chunk(uint8_t *buf, size_t cap, StreamHdr *h, uint32_t frame_id, uint8_t codec, uint8_t eye_mask, uint8_t plane,
                       int key, const StreamVideoMeta *meta, const uint8_t *frame, size_t frame_len, int chunk_idx);

typedef struct {
    uint32_t frame_id;
    int      active, have_meta, dropped;
    uint16_t chunk_cnt, got;
    uint8_t  codec, eye_mask, plane, key;
    StreamVideoMeta meta;
    uint8_t *buf; size_t cap, len;       /* frame bytes; len is exact once complete */
    uint8_t *seen;                       /* one byte per chunk (STREAM_MAX_CHUNKS) */
} StreamReasm;
/* Chunk sizes are fixed: every chunk except the last of a frame carries exactly stream_video_max_payload(0) bytes, except chunk 0
 * which carries stream_video_max_payload(1) (its META takes the difference). So a chunk's byte offset is known from its index alone
 * and chunks may arrive in any order: offset(0)=0, offset(i)=P0+(i-1)*P. */
void stream_reasm_init(StreamReasm *r, size_t max_frame_bytes);
void stream_reasm_free(StreamReasm *r);
/* Feed one parsed chunk. Returns 1 when the frame just completed (frame in r->buf, r->len), 0 otherwise (needs more, or the chunk was
 * stale/duplicate), negative StreamErr on a malformed chunk. A chunk of a NEWER frame_id drops the unfinished older frame (the caller
 * may count it as lost and request a keyframe when the dropped frame was a keyframe or when the codec is not intra-refresh). */
int stream_reasm_feed(StreamReasm *r, const StreamVideoChunk *c);
/* After a feed returned 0 because a newer frame displaced an older one, this says so (and clears the flag). */
int stream_reasm_dropped(StreamReasm *r);

#ifdef __cplusplus
}
#endif
#endif
