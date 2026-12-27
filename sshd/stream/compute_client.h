/* compute_client.h - the headset side of "Connect to compute": find the computes on the LAN, show them (name, kind, state, latency, whether this headset
 * can use them), connect to one, keep the headset's save in step with the compute's working copy. No rendering, no video: that is milestone M3.
 * Portable C: POSIX and Winsock through net_shim.h. One worker thread; every call is thread safe, events run on the worker thread (do not call back into
 * the client from an event: just store the text). Design: the sister Breath of the Wild project's streaming design ("Compute"). */
#ifndef COMPUTE_CLIENT_H
#define COMPUTE_CLIENT_H

#include "compute_host.h"
#include "stream_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { COMPUTE_COMPAT_OK = 0, COMPUTE_COMPAT_PROTO = 1, COMPUTE_COMPAT_GAME_VERSION = 2, COMPUTE_COMPAT_GAME_CODE = 3, COMPUTE_COMPAT_CODEC = 4 };
enum {
    CC_IDLE = 0,            /* standalone: no compute chosen */
    CC_CONNECTING,          /* HELLO sent, waiting for the answer */
    CC_NEED_DECISION,       /* accepted, but the compute holds progress from an earlier session that never reached this headset: take it / keep mine */
    CC_SYNCING,             /* the save is being exchanged (BASE offered, or pending progress being taken) */
    CC_CONNECTED,           /* in use: the save is in step, the game runs on the compute */
    CC_DISCONNECTING,       /* fetching the last save, then leaving */
    CC_REFUSED,             /* the compute said no: message tells why */
    CC_FAILED,              /* no answer, or the save could not be stored: message */
    CC_LOST                 /* the link died; the compute keeps the working copy and offers it at the next connect */
};
enum {
    CC_EV_CONNECTED = 1,    /* text: the compute's name */
    CC_EV_REFUSED = 2,      /* text: the message */
    CC_EV_LOST = 3,
    CC_EV_SAVE_STORED = 4,  /* the headset stored files from the compute (text: how many, which generation) */
    CC_EV_PENDING = 5,      /* the compute holds newer progress: ask the player (take it / keep mine) */
    CC_EV_DISCONNECTED = 6,
    CC_EV_FAILED = 7
};

typedef struct {
    char name[COMPUTE_NAME_LEN];         /* this headset's name as the compute shows it ("in use by <name>") */
    uint64_t id;                         /* stable, non-zero */
    uint16_t game_version;               /* 190 */
    uint64_t game_id;                    /* GAMELIB_ID of this headset's game code; 0 = not known */
    uint16_t proto;                      /* 0 = STREAM_COMPUTE_PROTO */
    uint8_t codecs;                      /* decodable: STREAM_CODEC_* (0 = H.265) */
    uint16_t display_hz, eye_w, eye_h;
    char model[STREAM_MODEL_LEN];        /* "Quest 3", "Quest 3S": the compute picks the lens fields from it ("" = "Quest") */
    uint16_t ipd_um;                     /* 0 = not known */
    uint32_t caps;                       /* STREAM_CAP_* this headset offers (0 = Opus + haptic as before) */
    char save_dir[480];                  /* the headset's own save tree: the source of truth */
    char backup_dir[480];                /* previous generations of every file a sync replaced (dated) */
    int merge;                           /* 1: the apply rule (save_sync.h savesync_headset_apply): what the compute sends lands in stage_dir; this headset's save only takes the compute's
                                            progress on top of what both last agreed on; anything else is NEED_DECISION (waiting progress) or left for the next connect. 0: the first protocol */
    char stage_dir[480];                 /* (merge) outside save_dir: a mirror of what the compute sent; the save itself is only changed by the merge */
    char state_dir[480];                 /* (merge) what both sides last agreed on, one file per compute and save folder ("" = <stage_dir>-state) */
    uint16_t presence_port;              /* 0 = STREAM_DEFAULT_PORT */
    void (*on_event)(void *ctx, int ev, const char *text);
    void *ctx;
} ComputeClientCfg;

typedef struct {
    uint64_t id;
    char name[COMPUTE_NAME_LEN], model[STREAM_MODEL_LEN];
    int kind;                            /* STREAM_KIND_* */
    int state;                           /* STREAM_CSTATE_* (as announced) */
    char state_text[48];
    char using_name[COMPUTE_NAME_LEN];   /* "in use by <using_name>" when state is IN_USE or STARTING */
    char addr[32];
    uint16_t port;
    char app_version[16];
    uint16_t game_version;
    uint64_t game_id;
    uint8_t hw_encode, codecs;
    uint16_t max_eye_w, max_eye_h;
    int latency_us;                      /* round trip of the last ping, -1 not measured yet */
    double age_s;                        /* since its last presence datagram */
    int compat;                          /* COMPUTE_COMPAT_*: can this headset use it? */
    char compat_msg[96];                 /* the clear message when not */
    int is_current;                      /* the one this headset is connected to / connecting to */
} ComputeInfo;

typedef struct {
    int status;                          /* CC_* */
    uint64_t compute_id;
    char compute_name[COMPUTE_NAME_LEN];
    int kind;
    char message[160];                    /* REFUSED / FAILED / LOST: a sentence for the person */
    uint32_t pending_gen;                /* NEED_DECISION: the compute's generation and the time of its newest file */
    uint64_t pending_mtime;
    int latency_us;
    int quiet_ms;                        /* SYNCING / CONNECTED: since anything was heard from the compute */
    int files_done, files_total;         /* SYNCING */
    int notice;                          /* STREAM_NOTICE_* the compute is saying right now, 0 none */
    /* NEED_DECISION (merge): the game file the question is about (0..2 = files 1..3, 3 = autosave), how many files are in question, play time and save time of each side */
    int held, held_slot;
    uint64_t mine_play_s, their_play_s, mine_unix, their_unix;
} ComputeStatus;

typedef struct ComputeClient ComputeClient;
ComputeClient *compute_client_start(const ComputeClientCfg *cfg);   /* NULL on a socket error */
void compute_client_stop(ComputeClient *c);                         /* leaves a connected compute properly first (flushes the save, up to 8 s) */
int  compute_client_list(ComputeClient *c, ComputeInfo *out, int max);   /* computes heard within the last 4 s, sorted by name */
int  compute_client_connect(ComputeClient *c, uint64_t compute_id);      /* 0: started (watch compute_client_status); -1: unknown compute. The compute decides: a busy or mismatched one refuses */
void compute_client_disconnect(ComputeClient *c);                        /* asynchronous: DISCONNECTING, then IDLE */
void compute_client_resolve(ComputeClient *c, int take);                 /* NEED_DECISION: 1 take the compute's progress, 0 keep mine (the compute parks its copy, never deletes it) */
void compute_client_status(ComputeClient *c, ComputeStatus *out);
void compute_client_answer_switch(ComputeClient *c, int take);           /* notice == STREAM_NOTICE_ASKING: 1 load my save, 0 keep playing the computer's game (repeated until the compute stops asking) */
void compute_client_clear_message(ComputeClient *c);                     /* back from REFUSED / FAILED / LOST to IDLE */
void compute_version_text(uint16_t v, char *out, size_t cap);            /* 190 -> "1.9.0" */
const char *compute_client_status_name(int status);

/* ---- the stream tap (first end-to-end version: picture + head tracking + controllers) ------------------------------------------------
 * Video chunks of the connected compute are handed to the rx callback (worker thread, client lock held: copy and return); the app sends its
 * POSE packets and CONTROL requests through compute_client_send, headed with compute_client_token. */
typedef void (*ComputeStreamRx)(void *ctx, const StreamHdr *hd, const uint8_t *payload, size_t n);
void compute_client_set_stream_rx(ComputeClient *c, ComputeStreamRx fn, void *ctx);
uint32_t compute_client_token(ComputeClient *c);                              /* the session token, 0 when there is no session */
int  compute_client_send(ComputeClient *c, const uint8_t *buf, int n);        /* one datagram to the connected compute: 0 sent, -1 no session / error. Any thread */
int  compute_client_ack(ComputeClient *c, StreamAck *out);                    /* the accepted ACK of this session (fps, eye size, codec, bitrate): 0 ok, -1 none */
/* Connect straight to an address (a test, SSHD_STREAM_CLIENT=<ip>, the runtime's choice): no presence needed. port 0: STREAM_COMPUTE_PORT. 0 started, -1 busy / bad address. */
int  compute_client_connect_addr(ComputeClient *c, const char *ip, uint16_t port);

#ifdef __cplusplus
}
#endif
#endif
