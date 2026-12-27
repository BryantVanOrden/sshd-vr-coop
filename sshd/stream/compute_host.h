/* compute_host.h - the compute side of "Connect to compute": a Windows PC or an Android phone that runs the game and serves ONE headset.
 * This layer is everything that needs no renderer: announce on the LAN, accept one headset (and refuse a second, a mismatched game, another protocol),
 * keep the headset's save as a working copy, send changed files back, survive a dead link. The game, the encoder and the video are not here: the app
 * gets an event when a headset is ready and the work directory to play from, and calls compute_host_save_changed() when the game saved.
 * Design: the sister Breath of the Wild project's streaming design ("Compute"). Portable C: POSIX and Winsock through net_shim.h. One worker thread; every call is thread safe. */
#ifndef COMPUTE_HOST_H
#define COMPUTE_HOST_H

#include <stddef.h>

#include "stream_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define COMPUTE_NAME_LEN 48

enum {
    CH_EV_SESSION_START = 1,   /* a headset was accepted (text: its name); the compute is STARTING */
    CH_EV_READY = 2,           /* the headset's save is the working copy now: the game may start from workdir (text: the directory) */
    CH_EV_SAVE_SYNCED = 3,     /* the headset stored the working copy of this generation (text: "gen N") */
    CH_EV_SESSION_END = 4,     /* the session ended (text: why: "headset left", "link lost", "replaced by the same headset") */
    CH_EV_REFUSED = 5,         /* a HELLO was refused (text: the message the headset got) */
    CH_EV_PENDING = 6,         /* the headset was told it has unsynced progress here (text: "gen N") */
    CH_EV_MERGED = 7,           /* (merge) the headset's save was compared with the working copy; sent just before CH_EV_READY. text: "changed" (files of the working copy were replaced:
                                  a game that has it open must load it again) or "same" */
    CH_EV_AWAY = 8,            /* the headset has been silent for 5 s (text: its name); its session is kept until the link timeout */
    CH_EV_BACK = 9,            /* and it is heard again */
    CH_EV_SWITCH = 10          /* the headset answered STREAM_NOTICE_ASKING (text: "yes" load its save, "no" keep the computer's game) */
};
typedef struct {
    char name[COMPUTE_NAME_LEN];       /* typed by the user; empty: the device's own name (stream/devname.h). Cleaned either way */
    char model[STREAM_MODEL_LEN];
    int kind;                          /* STREAM_KIND_ANDROID | STREAM_KIND_WINDOWS */
    uint64_t compute_id;               /* stable, non-zero */
    char app_version[16];
    uint16_t game_version;             /* 190 */
    uint64_t game_id;                  /* GAMELIB_ID; 0 = not known (never refused on it) */
    uint16_t proto;                    /* 0 = STREAM_COMPUTE_PROTO (tests set another to prove the refusal) */
    uint8_t codecs;                    /* STREAM_CODEC_* it can encode */
    uint8_t hw_encode;
    uint16_t max_eye_w, max_eye_h;
    uint8_t max_fps;
    uint32_t caps;
    char base_dir[480];                /* work/<headset id>/ = the working copy, backup/<headset id>/ = replaced files, archive/ = parked progress */
    uint16_t presence_port;            /* 0 = STREAM_DEFAULT_PORT */
    uint16_t port;                     /* the session socket; 0 = any free port */
    int merge;                         /* 1: the headset's save is staged and the working copy made its mirror (the headset decides what becomes of the progress held here BEFORE it offers
                                          its save; whatever is replaced goes to archive/); unsynced progress stays "dirty" until the headset says it stored it (SAVE_APPLIED). 0: the first protocol */
    int reserve_ms;                    /* after a headset's link is lost, nobody else is admitted for this long (it is reconnecting); 0 = 60000, < 0 none */
    void (*save_lock)(void *ctx);      /* held around every read or change of a working copy (the game may be playing it); NULL: none. Never call compute_host_* while holding it */
    void (*save_unlock)(void *ctx);
    const char *targets;               /* optional comma list of IPv4 presence targets; default: every interface's broadcast address and 255.255.255.255 */
    /* Session plan (runtime/plan.c): called for a HELLO that passed the version checks, before "busy": 0 admits the headset, non-zero refuses it with the sentence written into
     * msg (it reaches the headset as a refusal of reason BUSY: no new wire value). NULL: everybody is admitted as before. */
    int (*admit)(void *ctx, uint64_t device_id, const char *name, char *msg, size_t cap);
    void (*on_event)(void *ctx, int ev, const char *text);
    /* The stream tap (first end-to-end version): called on the worker thread, with the host's lock held (copy, do not call back into the host), for a packet of
     * the connected headset that is not the host's own business: a POSE (pose != NULL; hd->seq is the per-type sequence: "newest wins" is the caller's rule) or
     * a CONTROL (ctl != NULL) with an op the host does not handle itself (KEYFRAME, SET_BITRATE, SET_FPS, STATS, PAUSE, RECENTER). Only valid-token packets from
     * the session's address arrive here. */
    void (*on_stream)(void *ctx, const StreamHdr *hd, const StreamPoseMsg *pose, const StreamControl *ctl);
    void *ctx;
} ComputeHostCfg;

/* What the streaming side needs to know about the session (compute_host_stream_info) */
typedef struct {
    int active, ready;                 /* a headset is in the session; its save is the working copy (the game may run) */
    uint32_t token;                    /* every packet of the session carries it in the header's session field */
    uint64_t hid;                      /* the headset's id */
    StreamHello hello;                 /* its HELLO: model, display Hz, eye size, fov, ipd, caps, codecs */
    char ip[24];                       /* the headset's address, text */
    uint16_t port;
    uint32_t serial;                   /* counts sessions: changes when a session starts (a new token may be the same headset) */
} ComputeStreamInfo;

typedef struct {
    int state;                         /* STREAM_CSTATE_* */
    char state_text[48];
    char using_name[COMPUTE_NAME_LEN]; /* the headset in the session ("" none) */
    uint64_t using_id;
    int session_active;
    int ready;                         /* the working copy is in place (CH_EV_READY happened) */
    int dirty;                         /* the working copy has changes the headset has not stored */
    int away;                          /* the session's headset has been silent for 5 s: it keeps its place until the link timeout */
    int work_changed;                  /* (merge) this session's start replaced files of the working copy: a game that already has it open must load it again */
    uint32_t gen;
    char workdir[480];
    uint16_t port;
    char name[COMPUTE_NAME_LEN];       /* the name announced */
    char name_source[32];              /* "typed", "Bluetooth radio", "computer name", "host name", "settings device_name"... */
} ComputeHostInfo;

typedef struct ComputeHost ComputeHost;
ComputeHost *compute_host_start(const ComputeHostCfg *cfg);   /* NULL on a socket error */
void compute_host_stop(ComputeHost *h);                       /* ends a session politely (BYE) and stops announcing */
void compute_host_info(ComputeHost *h, ComputeHostInfo *out);
void compute_host_set_error(ComputeHost *h, const char *text);   /* "" clears it: the state shows as ERROR while set */
void compute_host_save_changed(ComputeHost *h);               /* the game saved: mark the working copy changed and offer it to the headset now */
/* the same for the working copy of headset `hid`, which the game may go on playing after that headset left: kept as unsynced progress and offered when it returns */
void compute_host_save_changed_for(ComputeHost *h, uint64_t hid);
void compute_host_notice(ComputeHost *h, int notice);      /* STREAM_NOTICE_* to the headset of the session; call again while it holds. Never waits */
/* How the question ended, to be called before the game starts again or goes on. take 1: the headset's save is loaded - put back in the working copy if the game
 * saved over it meanwhile (that save is archived). take 0: the computer's game goes on - the working copy gets back what it held before the headset's save was
 * mirrored into it, unless the game has saved since (then its newer save stays). */
void compute_host_switch_answer(ComputeHost *h, int take);
void compute_host_end_session(ComputeHost *h);                /* the app ends it (BYE) */
void compute_host_stream_info(ComputeHost *h, ComputeStreamInfo *out);   /* thread safe; any thread */
/* Sends one datagram (a video chunk, built with the session token) to the headset of the session. 0 sent, -1 no session or a socket error. Any thread. */
int compute_host_send(ComputeHost *h, const uint8_t *buf, int n);
const char *compute_host_kind_name(int kind);

#ifdef __cplusplus
}
#endif
#endif
