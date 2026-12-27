/* compute_client.c - see compute_client.h */
#include "stream_ui.h"
#include "compute_client.h"
#include "devname.h"
#include "net_shim.h"
#include "stream_link.h"
#include "save_sync.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define MAX_COMPUTES 16
#define LIST_AGE_S 4.0
#define LINK_TIMEOUT_MS 32000     /* a compute that is frozen (a loaded PC, a sleeping phone) and back within 30 s carries on; the app says "lost" on the panel long before (quiet_ms) */
#define HELLO_TIMEOUT_MS 12000    /* the compute hashes its copy of the save before it answers: seconds on a busy PC */
#define SYNC_STALL_MS 45000       /* "syncing" with no save traffic for this long: a message of the exchange was lost */
#define OWN_STALL_GRACE_MS 5000   /* after we were stalled or asleep ourselves: time to hear the compute again before judging */
#define NOTICE_MS 3500           /* a notice of the compute is shown this long after it was last said */
#define FLUSH_TIMEOUT_MS 8000

typedef struct {
    int used;
    StreamOffer o;
    struct sockaddr_in addr;
    uint64_t last_seen_ms, last_ping_ms;
    int latency_us;
} Seen;

struct ComputeClient {
    ComputeClientCfg cfg;
    ns_sock pres, sock;
    ns_mutex mu;
    ns_thread th;
    int stop, thread_started;
    Seen seen[MAX_COMPUTES];
    uint32_t tseq[16];
    uint64_t rng;
    /* the session */
    int status;
    uint64_t cid;
    char cname[COMPUTE_NAME_LEN];
    int ckind;
    struct sockaddr_in caddr;
    uint32_t token;
    uint32_t nonce;
    char message[UI_MSG];
    uint64_t t_start_ms, last_hello_ms, last_ping_ms, t_disc_ms;
    uint64_t last_tick_ms;
    Link link;
    int resolve_req;           /* 1 keep mine, 2 take theirs: asked by any thread (under link.mu), done by the writer */
    ComputeStatus snap;        /* the last status read: for a caller while the writer is busy with a file (under link.mu) */
    uint64_t sync_ms;          /* the last sign of the save exchange (kept at "now" outside CC_SYNCING) */
    uint32_t pending_gen;
    uint64_t pending_mtime;
    int taking, base_id, flushed, have_current_latency;
    int notice; uint64_t notice_ms;
    int switch_answer;                   /* 0 none, 1 load my save, 2 keep the computer's game */
    int latency_us;
    int files_done, files_total;
    SaveSync *sync;
    ComputeStreamRx rx_fn;
    void *rx_ctx;
    StreamAck ack;
    int have_ack;
    uint32_t seq_out[16];
    uint64_t peer_id;                /* the compute's id, from its ACK */
    int question, question_role;     /* (merge) NEED_DECISION about staged files that were not applied */
    uint32_t question_gen;
    SaveApplyReport qrep;
    int deferred_status;             /* a failure found inside a SaveSync callback: applied after it returned (the engine cannot be freed from its own callback) */
    char deferred_msg[UI_MSG];
};

const char *compute_client_status_name(int s) {
    static const char *n[] = { "idle", "connecting", "need-decision", "syncing", "connected", "disconnecting", "refused", "failed", "lost" };
    return s >= 0 && s <= CC_LOST ? n[s] : "?";
}
void compute_version_text(uint16_t v, char *out, size_t cap) {
    if (v >= 100) snprintf(out, cap, "%u.%u.%u", v / 100, (v / 10) % 10, v % 10);
    else snprintf(out, cap, "%u", v);
}
static void event(ComputeClient *c, int ev, const char *fmt, ...) {
    char t[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (c->cfg.on_event) c->cfg.on_event(c->cfg.ctx, ev, t);
}
static uint32_t rnd32(ComputeClient *c) {
    c->rng ^= c->rng << 13; c->rng ^= c->rng >> 7; c->rng ^= c->rng << 17;
    return (uint32_t)(c->rng >> 16);
}
static StreamHdr hdr(ComputeClient *c, int type, uint32_t session) {
    StreamHdr x;
    memset(&x, 0, sizeof x);
    x.version = STREAM_VERSION; x.type = (uint8_t)type; x.session = session; x.seq = c->tseq[type & 15]++;
    return x;
}
static void send_control(ComputeClient *c, uint32_t session, int op, uint32_t a, uint32_t b, uint64_t t_ns, const struct sockaddr_in *to) {
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr x = hdr(c, STREAM_T_CONTROL, session);
    StreamControl m = { (uint8_t)op, a, b, t_ns };
    int n = stream_pack_control(buf, sizeof buf, &x, &m);
    if (n > 0) ns_send(c->sock, buf, n, to);
}
static int sess_send(void *ctx, const uint8_t *buf, int n) {
    ComputeClient *c = (ComputeClient *)ctx;
    return ns_send(c->sock, buf, n, &c->caddr);
}

/* ---- compatibility ---------------------------------------------------------------------------------------------------------- */
static int compat_of(ComputeClient *c, const StreamOffer *o, char *msg, size_t cap) {
    char a[16], b[16];
    msg[0] = 0;
    uint16_t myproto = c->cfg.proto ? c->cfg.proto : STREAM_COMPUTE_PROTO;
    if (o->proto != myproto) {
        snprintf(msg, cap, "Different app versions (compute: protocol %u, headset: %u). Update the older one.", o->proto, myproto);
        return COMPUTE_COMPAT_PROTO;
    }
    if (c->cfg.game_version && o->game_version && c->cfg.game_version != o->game_version) {
        compute_version_text(o->game_version, a, sizeof a); compute_version_text(c->cfg.game_version, b, sizeof b);
        snprintf(msg, cap, "This compute runs game %s, your headset runs %s.", a, b);
        return COMPUTE_COMPAT_GAME_VERSION;
    }
    if (c->cfg.game_id && o->game_id && c->cfg.game_id != o->game_id) {
        snprintf(msg, cap, "The game code differs from this headset's: both must be built from the same game files.");
        return COMPUTE_COMPAT_GAME_CODE;
    }
    uint8_t mine = c->cfg.codecs ? c->cfg.codecs : STREAM_CODEC_H265;
    if (o->codecs && !(o->codecs & mine)) { snprintf(msg, cap, "No video codec in common."); return COMPUTE_COMPAT_CODEC; }
    return COMPUTE_COMPAT_OK;
}

/* ---- the session ------------------------------------------------------------------------------------------------------------ */
static void drop_session(ComputeClient *c) {
    savesync_free(c->sync);
    c->sync = NULL;
    link_peer(&c->link, 0, NULL);
    c->token = 0; c->taking = 0; c->flushed = 0; c->base_id = 0; c->have_ack = 0; c->question = 0; c->notice = 0; c->switch_answer = 0;
    c->deferred_status = 0;                       /* (nothing of the old session acts on the next one) */
    ns_mutex_lock(&c->link.mu);
    c->resolve_req = 0;
    ns_mutex_unlock(&c->link.mu);
}
static void fail(ComputeClient *c, int status, const char *msg) {
    drop_session(c);
    c->status = status;
    snprintf(c->message, sizeof c->message, "%s", msg);
    savesync_log("headset: %s", msg);
    event(c, status == CC_REFUSED ? CC_EV_REFUSED : status == CC_LOST ? CC_EV_LOST : CC_EV_FAILED, "%s", msg);
}
/* ---- whose copy is it: the headset marks what it offers, and takes back only what carries one of its own marks --------------------- */
#define MARKS 16
static void marks_path(ComputeClient *c, char *out, size_t cap) {
    const char *leaf = c->cfg.save_dir;
    for (const char *p = c->cfg.save_dir; *p; p++) if ((*p == '/' || *p == '\\') && p[1]) leaf = p + 1;
    if (c->cfg.state_dir[0]) snprintf(out, cap, "%s/marks-%s.txt", c->cfg.state_dir, leaf);
    else snprintf(out, cap, "%s-state/marks-%s.txt", c->cfg.stage_dir, leaf);
}
static void mark_offer(ComputeClient *c) {
    char path[1100], marks[MARKS * 64] = "", mine[64], file[700], dir[1100];
    uint32_t a = rnd32(c), b = rnd32(c);
    snprintf(mine, sizeof mine, "%016llx %08x%08x\n", (unsigned long long)c->cfg.id, a, b);
    marks_path(c, path, sizeof path);
    snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; savefs_mkdirs(dir); }
    savefs_read_text(path, marks, sizeof marks);
    char all[MARKS * 64 + 64];
    snprintf(all, sizeof all, "%s%s", mine, marks);
    int lines = 0;
    for (char *p = all; *p; p++) if (*p == '\n' && ++lines == MARKS) { p[1] = 0; break; }
    savefs_write_text(path, all);
    snprintf(file, sizeof file, "%s/" SAVE_OWNER_FILE, c->cfg.save_dir);
    savefs_write_text(file, mine);
}
/* the staged copy carries a mark this headset made for this save folder */
static int mark_ok(ComputeClient *c, char *why, size_t cap) {
    char file[700], path[1100], got[64] = "", marks[MARKS * 64] = "";
    snprintf(file, sizeof file, "%s/" SAVE_OWNER_FILE, c->cfg.stage_dir);
    marks_path(c, path, sizeof path);
    if (savefs_read_text(file, got, sizeof got) != 0 || strlen(got) < 33) { snprintf(why, cap, "it does not say whose it is"); return 0; }
    got[strcspn(got, "\r\n")] = 0;
    if (strtoull(got, NULL, 16) != c->cfg.id) { snprintf(why, cap, "it was made from another headset's save (%.16s)", got); return 0; }
    savefs_read_text(path, marks, sizeof marks);
    if (!strstr(marks, got)) { snprintf(why, cap, "it does not descend from any copy this headset gave out (%s)", got); return 0; }
    return 1;
}
static void start_base(ComputeClient *c) {
    c->status = CC_SYNCING;
    c->taking = 0;
    if (c->cfg.merge) mark_offer(c);
    c->base_id = savesync_offer(c->sync, c->cfg.save_dir, STREAM_SAVE_BASE, STREAM_SAVE_R_CONNECT, 0);
}
static void base_path(ComputeClient *c, char *out, size_t cap) {
    const char *leaf = c->cfg.save_dir;
    for (const char *p = c->cfg.save_dir; *p; p++) if ((*p == '/' || *p == '\\') && p[1]) leaf = p + 1;
    if (c->cfg.state_dir[0]) snprintf(out, cap, "%s/base-%016llx-%s.txt", c->cfg.state_dir, (unsigned long long)c->peer_id, leaf);
    else snprintf(out, cap, "%s-state/base-%016llx-%s.txt", c->cfg.stage_dir, (unsigned long long)c->peer_id, leaf);
}
static void send_applied(ComputeClient *c, uint32_t gen) { send_control(c, c->token, STREAM_OP_SAVE_APPLIED, gen, 0, 0, &c->caddr); }
/* apply the staged files to this headset's save; 0 done, 1 held (a question is due), -1 failed, -2 refused (not a copy of this headset's save) */
static int apply_staged(ComputeClient *c, int answer) {
    char base[1100], why[120];
    if (!mark_ok(c, why, sizeof why)) { savesync_log("headset: REFUSED the save from %s: %s", c->cname, why); return -2; }
    base_path(c, base, sizeof base);
    SaveApplyReport rep;
    savesync_headset_apply(c->cfg.stage_dir, c->cfg.save_dir, c->cfg.backup_dir, base, answer, &rep);
    c->qrep = rep;
    savesync_log("headset: result: %d game file(s) taken from the compute, %d kept, %d held for the player, %d identical, %d failed", rep.taken, rep.kept, rep.held, rep.same, rep.errors);
    if (rep.taken) event(c, CC_EV_SAVE_STORED, "%d game file(s) from %s", rep.taken, c->cname);
    return rep.errors ? -1 : rep.held ? 1 : 0;
}
static void defer_fail(ComputeClient *c, const char *msg) { c->deferred_status = CC_FAILED; snprintf(c->deferred_msg, sizeof c->deferred_msg, "%s", msg); }
static void sync_event(void *ctx, const SaveEvent *e) {
    ComputeClient *c = (ComputeClient *)ctx;
    if (e->ev == SAVE_EV_PROGRESS) { c->files_done = e->files_done; c->files_total = e->files_total; return; }
    if (e->ev == SAVE_EV_OFFER_DONE && e->role == STREAM_SAVE_BASE) {
        if (e->status == STREAM_SAVE_OK) {
            if (c->cfg.merge) {   /* the compute mirrors this headset now: the point both sides agree on */
                char base[1100];
                base_path(c, base, sizeof base);
                savesync_base_write(base, c->cfg.save_dir);
            }
            c->status = CC_CONNECTED;
            c->message[0] = 0;
                event(c, CC_EV_CONNECTED, "%s", c->cname);
        } else defer_fail(c, UI_MSG_NOT_STORED_THERE);
    } else if (e->ev == SAVE_EV_RECEIVED) {
        if (e->status != STREAM_SAVE_OK) {
            defer_fail(c, UI_MSG_FILE_NOT_STORED);
            return;
        }
        if (c->cfg.merge) {   /* the compute's copy is in the staging folder: the apply rule decides what reaches this headset's save */
            savesync_log("headset: %d file(s) from %s arrived (generation %u); comparing them with this headset's save", e->stored, c->cname, e->gen);
            int r = apply_staged(c, SAVE_ASK);
            if (r == -2) {   /* nothing of it is stored; waiting progress is left in the compute's archive and the session goes on with this headset's save */
                if (e->role == STREAM_SAVE_PENDING && c->taking) { send_control(c, c->token, STREAM_OP_SAVE_KEEP_MINE, 0, 0, 0, &c->caddr); start_base(c); }
                return;
            }
            if (r < 0) { defer_fail(c, UI_MSG_SAVE_NOT_STORED); return; }
            if (r == 0) send_applied(c, e->gen);
            else if (e->role == STREAM_SAVE_PENDING && c->taking) {
                c->question = 1; c->question_role = e->role; c->question_gen = e->gen;
                c->status = CC_NEED_DECISION;
                event(c, CC_EV_PENDING, "%s holds progress that does not follow this headset's save: asking", c->cname);
                return;
            } else savesync_log("headset: %d game file(s) from %s are not stored: the question is asked at the next connect", c->qrep.held, c->cname);
        } else if (e->stored) event(c, CC_EV_SAVE_STORED, "%d file(s) from %s, generation %u", e->stored, c->cname, e->gen);
        if (e->role == STREAM_SAVE_PENDING && c->taking) start_base(c);   /* the compute's progress is stored: now offer the (merged) save as the base */
    }
}
static void begin_session(ComputeClient *c, const StreamAck *a, uint32_t token) {
    c->token = token;
    c->message[0] = 0;
    link_peer(&c->link, token, &c->caddr);
    c->ack = *a; c->have_ack = 1;
    c->peer_id = strncmp(a->msg, "id:", 3) ? c->cid : strtoull(a->msg + 3, NULL, 16);
    c->sync_ms = ns_now_ms();
    SaveSyncCfg sc;
    memset(&sc, 0, sizeof sc);
    sc.send = sess_send; sc.ctx = c; sc.session = &c->token; sc.on_event = sync_event;
    sc.timeout_ms = 40000;   /* (longer than the link timeout: a transfer outlasts a freeze the session outlasts) */
    if (c->cfg.merge && c->cfg.stage_dir[0]) {
        savefs_mkdirs(c->cfg.stage_dir);
        savefs_clear_files(c->cfg.stage_dir);   /* (ours: what an earlier session or another compute left there must not be applied) */
        snprintf(sc.sink_root, sizeof sc.sink_root, "%s", c->cfg.stage_dir);
        sc.backup_root[0] = 0;
    } else {
        c->cfg.merge = 0;   /* (no staging folder given: the first protocol) */
        snprintf(sc.sink_root, sizeof sc.sink_root, "%s", c->cfg.save_dir);
        snprintf(sc.backup_root, sizeof sc.backup_root, "%s", c->cfg.backup_dir);
    }
    c->sync = savesync_new(&sc);
    c->files_done = c->files_total = 0;
    savesync_log("headset: connected to %s: offering this headset's save (%s)", c->cname, c->cfg.save_dir);
    if ((a->flags & STREAM_ACKF_PENDING_SAVE) && c->cfg.merge) {   /* progress waits on the compute: take it into the staging folder; the merge keeps whichever slots are newer */
        savesync_log("headset: %s holds progress this headset has not stored: taking it for the newer-save check", c->cname);
        c->status = CC_SYNCING; c->taking = 1; c->pending_gen = a->pending_gen; c->pending_mtime = a->pending_mtime;
        send_control(c, c->token, STREAM_OP_SAVE_TAKE, 0, 0, 0, &c->caddr);
    } else if (a->flags & STREAM_ACKF_PENDING_SAVE) {
        c->status = CC_NEED_DECISION;
        c->pending_gen = a->pending_gen; c->pending_mtime = a->pending_mtime;
        event(c, CC_EV_PENDING, "newer progress on %s (generation %u)", c->cname, a->pending_gen);
    } else start_base(c);
}
static void handle_ack(ComputeClient *c, const StreamHdr *h, const StreamAck *a) {
    if (c->status != CC_CONNECTING || a->nonce != c->nonce) return;
    if (!a->accepted) {
        char m[UI_MSG];
        if (a->msg[0]) snprintf(m, sizeof m, "%s", a->msg);
        else snprintf(m, sizeof m, "%s refused the connection (reason %d).", c->cname, a->reason);
        fail(c, CC_REFUSED, m);
        return;
    }
    if (h->session == 0) { fail(c, CC_FAILED, "The compute sent no session token."); return; }
    begin_session(c, a, h->session);
}
static void send_hello(ComputeClient *c) {
    StreamHello m;
    memset(&m, 0, sizeof m);
    m.role = STREAM_ROLE_HEADSET; m.codecs = c->cfg.codecs ? c->cfg.codecs : STREAM_CODEC_H265;
    m.caps = c->cfg.caps ? c->cfg.caps : (STREAM_CAP_OPUS | STREAM_CAP_HAPTIC);
    m.ipd_um = c->cfg.ipd_um;
    m.device_id = c->cfg.id; snprintf(m.model, sizeof m.model, "%s", c->cfg.model[0] ? c->cfg.model : "Quest"); m.display_hz = c->cfg.display_hz; m.eye_w = c->cfg.eye_w; m.eye_h = c->cfg.eye_h;
    snprintf(m.name, sizeof m.name, "%s", c->cfg.name);
    m.nonce = c->nonce; m.proto = c->cfg.proto ? c->cfg.proto : STREAM_COMPUTE_PROTO; m.game_version = c->cfg.game_version; m.game_id = c->cfg.game_id;
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr x = hdr(c, STREAM_T_HELLO, 0);
    int n = stream_pack_hello(buf, sizeof buf, &x, &m);
    if (n > 0) ns_send(c->sock, buf, n, &c->caddr);
    c->last_hello_ms = ns_now_ms();
}

static void on_presence(ComputeClient *c, const uint8_t *buf, int n, const struct sockaddr_in *from) {
    StreamHdr h;
    const uint8_t *pl;
    size_t pn;
    StreamOffer o;
    if (stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK || h.type != STREAM_T_OFFER || stream_unpack_offer(pl, pn, &o) != STREAM_OK) return;
    if (o.device_id == c->cfg.id) return;
    int slot = -1;
    for (int i = 0; i < MAX_COMPUTES; i++) if (c->seen[i].used && c->seen[i].o.device_id == o.device_id) slot = i;
    if (slot < 0) for (int i = 0; i < MAX_COMPUTES; i++) if (!c->seen[i].used) { slot = i; break; }
    if (slot < 0) return;
    Seen *s = &c->seen[slot];
    if (!s->used) { memset(s, 0, sizeof *s); s->latency_us = -1; s->used = 1; }
    s->o = o;
    s->addr = ns_addr(ntohl(from->sin_addr.s_addr), o.port);
    s->last_seen_ms = ns_now_ms();
}
static void on_datagram(ComputeClient *c, const uint8_t *buf, int n, const struct sockaddr_in *from) {
    StreamHdr h;
    const uint8_t *pl;
    size_t pn;
    if (stream_hdr_unpack(buf, (size_t)n, &h, &pl, &pn) != STREAM_OK) return;
    if (h.type == STREAM_T_ACK) {
        StreamAck a;
        if (stream_unpack_ack(pl, pn, &a) == STREAM_OK && from->sin_addr.s_addr == c->caddr.sin_addr.s_addr) handle_ack(c, &h, &a);
        return;
    }
    if (h.type == STREAM_T_CONTROL) {
        StreamControl m;
        if (stream_unpack_control(pl, pn, &m) != STREAM_OK) return;
        uint64_t now_us = ns_now_us();
        if (m.op == STREAM_OP_PONG) {
            int lat = (int)(now_us - m.t_ns);
            for (int i = 0; i < MAX_COMPUTES; i++)
                if (c->seen[i].used && c->seen[i].addr.sin_addr.s_addr == from->sin_addr.s_addr && c->seen[i].addr.sin_port == from->sin_port) c->seen[i].latency_us = lat;
            if (c->token && h.session == c->token) { c->latency_us = lat; }
            return;
        }
        if (m.op == STREAM_OP_WAIT) {   /* the compute is there and busy with a save: nothing that waits for it gives up meanwhile */
            int connecting = c->status == CC_CONNECTING && m.a == c->nonce && from->sin_addr.s_addr == c->caddr.sin_addr.s_addr;
            int inside = c->token && h.session == c->token && (c->status == CC_SYNCING || c->status == CC_DISCONNECTING);
            if (!connecting && !inside) return;
            c->t_start_ms = c->t_disc_ms = c->sync_ms = ns_now_ms();
            snprintf(c->message, sizeof c->message, UI_MSG_SAVING, c->cname);
            return;
        }
        if (!c->token || h.session != c->token) return;
        if (m.op == STREAM_OP_SAVE_FLUSHED) c->flushed = 1;
        else if (m.op == STREAM_OP_NOTICE) {
            c->notice = (int)m.a, c->notice_ms = ns_now_ms();
            if (m.a == STREAM_NOTICE_ASKING && c->switch_answer) send_control(c, c->token, STREAM_OP_SWITCH_ANSWER, (uint32_t)c->switch_answer, 0, 0, &c->caddr);
        }
        else if (m.op == STREAM_OP_BYE && c->status != CC_DISCONNECTING) {
            char t[96];
            if (m.a == STREAM_BYE_NOT_STORED) snprintf(t, sizeof t, "%.40s could not store your save yet.", c->cname);
            else snprintf(t, sizeof t, "%s ended the session.", c->cname);
            drop_session(c);
            c->status = CC_IDLE;
            if (m.a == STREAM_BYE_NOT_STORED) snprintf(c->message, sizeof c->message, "%s", t);
            event(c, CC_EV_DISCONNECTED, "%s", t);
        }
        return;
    }
    if (h.type >= STREAM_T_SAVE_MANIFEST && h.type <= STREAM_T_SAVE_DONE && c->token && h.session == c->token && c->sync) {
        c->sync_ms = ns_now_ms();
        savesync_packet(c->sync, h.type, pl, pn);
    }
}

/* video, sound and rumble go straight from the link thread to their receiver: they never wait for a save being written */
static int client_direct(void *ctx, const StreamHdr *h, const uint8_t *pl, size_t pn) {
    ComputeClient *c = (ComputeClient *)ctx;
    if (h->type != STREAM_T_VIDEO && h->type != STREAM_T_AUDIO && h->type != STREAM_T_HAPTIC) return 0;
    if (c->rx_fn) c->rx_fn(c->rx_ctx, h, pl, pn);
    return 1;
}
static void resolve(ComputeClient *c, int take);

static void tick(ComputeClient *c) {
    uint64_t now = ns_now_ms();
    if (c->last_tick_ms && now - c->last_tick_ms > 1000) {   /* (this process stood still: whoever wakes first) */
        link_grace(&c->link);
        c->t_start_ms += now - c->last_tick_ms;              /* (and the HELLOs it did not send meanwhile are no silence of the compute's) */
        if (c->t_start_ms > now) c->t_start_ms = now;       /* (a connect made during that standstill: never in the future, or it reads as timed out) */
    }
    c->last_tick_ms = now;
    if (c->status != CC_SYNCING) c->sync_ms = now;
    if (c->deferred_status) { int st = c->deferred_status; c->deferred_status = 0; fail(c, st, c->deferred_msg); }
    /* ping every compute heard (the list's latency) */
    for (int i = 0; i < MAX_COMPUTES; i++) {
        Seen *s = &c->seen[i];
        if (!s->used) continue;
        if (now - s->last_seen_ms > 15000) { s->used = 0; continue; }
        if (now - s->last_ping_ms >= 2000 && now - s->last_seen_ms < 4000) {
            send_control(c, 0, STREAM_OP_PING, (uint32_t)i, 0, ns_now_us(), &s->addr);
            s->last_ping_ms = now;
        }
    }
    switch (c->status) {
    case CC_CONNECTING:
        if (now - c->t_start_ms > HELLO_TIMEOUT_MS) { char m[UI_MSG]; snprintf(m, sizeof m, UI_MSG_NO_ANSWER, c->cname); fail(c, CC_FAILED, m); }
        else if (now - c->last_hello_ms >= 300) send_hello(c);
        break;
    case CC_NEED_DECISION:
    case CC_SYNCING:
    case CC_CONNECTED:
        if (c->sync) savesync_tick(c->sync);
        /* some messages of the exchange are sent once (take yours); the pings would keep a session alive that waits for one for ever. A new session
         * starts the exchange over, and nothing is lost by that: files are replaced whole and the compute keeps what was not confirmed */
        if (c->status == CC_SYNCING && now > c->sync_ms && now - c->sync_ms > SYNC_STALL_MS) {
            char m[UI_MSG];
            snprintf(m, sizeof m, UI_MSG_EXCHANGE, c->cname);
            savesync_log("headset: no save traffic for %llu ms while syncing with %s: connecting again", (unsigned long long)(now - c->sync_ms), c->cname);
            send_control(c, c->token, STREAM_OP_BYE, 0, 0, 0, &c->caddr);
            fail(c, CC_LOST, m);
            break;
        }
        if (link_quiet_ms(&c->link) > LINK_TIMEOUT_MS) {
            savesync_log("headset: link to %s lost: nothing heard for %llu ms", c->cname, (unsigned long long)link_quiet_ms(&c->link));
            char m[UI_MSG];
            snprintf(m, sizeof m, UI_MSG_LOST, c->cname);
            fail(c, CC_LOST, m);
        }
        break;
    case CC_DISCONNECTING:
        if (c->sync) savesync_tick(c->sync);
        if ((c->flushed && !(c->sync && savesync_receiving(c->sync))) || now - c->t_disc_ms > FLUSH_TIMEOUT_MS) {
            int ok = c->flushed;
            send_control(c, c->token, STREAM_OP_BYE, 0, 0, 0, &c->caddr);
            drop_session(c);
            c->status = CC_IDLE;
            c->message[0] = 0;
            if (!ok) snprintf(c->message, sizeof c->message, UI_MSG_NOT_FETCHED, c->cname);
            event(c, CC_EV_DISCONNECTED, "%s", ok ? c->cname : c->message);
        }
        break;
    default: break;
    }
}

static void *worker(void *p) {
    ComputeClient *c = (ComputeClient *)p;
    uint8_t buf[2048];
    NS_WRITER(ns_client_writers);
    while (!c->stop) {
        NS_WRITER(ns_client_rounds);
        link_wait(&c->link, 10);
        ns_mutex_lock(&c->mu);
        struct sockaddr_in from;
        int n, guard = 0;
        while (guard++ < 300 && (n = ns_recv(c->pres, buf, sizeof buf, &from)) > 0) on_presence(c, buf, n, &from);
        guard = 0;
        while (guard++ < 300 && (n = link_pop(&c->link, buf, sizeof buf, &from)) > 0) on_datagram(c, buf, n, &from);
        uint64_t w = link_take_waited(&c->link);
        if (w > 3000) savesync_log("headset: a message waited %llu ms for the writer (disk held it up)", (unsigned long long)w);
        ns_mutex_lock(&c->link.mu);
        int req = c->resolve_req;
        c->resolve_req = 0;
        ns_mutex_unlock(&c->link.mu);
        if (req) resolve(c, req == 2);
        tick(c);
        ns_mutex_unlock(&c->mu);
    }
    NS_WRITER_END(ns_client_writers);
    return NULL;
}

ComputeClient *compute_client_start(const ComputeClientCfg *cfg) {
    ComputeClient *c = (ComputeClient *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->cfg = *cfg;
    if (!c->cfg.id) c->cfg.id = 2;
    devname_resolve(c->cfg.name, c->cfg.name, sizeof c->cfg.name, NULL, 0);   /* typed wins, else the device's own name */
    c->pres = ns_udp(cfg->presence_port ? cfg->presence_port : STREAM_DEFAULT_PORT, 1);
    c->sock = ns_udp(0, 0);
    if (c->pres == NS_INVALID || c->sock == NS_INVALID) {
        if (c->pres != NS_INVALID) ns_close(c->pres);
        if (c->sock != NS_INVALID) ns_close(c->sock);
        free(c);
        return NULL;
    }
    c->rng = ns_now_us() ^ (c->cfg.id * 0x9e3779b97f4a7c15ull) ^ 0xabcdefull;
    if (!c->rng) c->rng = 88172645463325252ull;
    c->latency_us = -1;
    savefs_mkdirs(c->cfg.save_dir);
    ns_mutex_init(&c->mu);
    c->link.send_pings = 1; c->link.timeout_ms = LINK_TIMEOUT_MS; c->link.grace_ms = OWN_STALL_GRACE_MS; c->link.direct = client_direct; c->link.ctx = c;
    if (link_start(&c->link, c->sock) != 0) { ns_close(c->pres); ns_close(c->sock); free(c); return NULL; }
    if (ns_thread_create(&c->th, worker, c) != 0) { link_stop(&c->link); ns_close(c->pres); ns_close(c->sock); free(c); return NULL; }
    c->thread_started = 1;
    return c;
}
void compute_client_stop(ComputeClient *c) {
    if (!c) return;
    compute_client_disconnect(c);
    for (int i = 0; i < 90; i++) {   /* up to ~9 s for the flush */
        ComputeStatus st;
        compute_client_status(c, &st);
        if (st.status != CC_DISCONNECTING) break;
        ns_sleep_ms(100);
    }
    c->stop = 1;
    if (c->thread_started) ns_thread_join(&c->th);
    savesync_free(c->sync);
    link_stop(&c->link);
    ns_close(c->pres); ns_close(c->sock);
    ns_mutex_destroy(&c->mu);
    free(c);
}
static int cmp_info(const void *a, const void *b) { return strcmp(((const ComputeInfo *)a)->name, ((const ComputeInfo *)b)->name); }
int compute_client_list(ComputeClient *c, ComputeInfo *out, int max) {
    int n = 0;
    ns_mutex_lock(&c->mu);
    uint64_t now = ns_now_ms();
    for (int i = 0; i < MAX_COMPUTES && n < max; i++) {
        Seen *s = &c->seen[i];
        if (!s->used) continue;
        double age = (double)(now - s->last_seen_ms) / 1000.0;
        if (age > LIST_AGE_S) continue;
        ComputeInfo *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->id = s->o.device_id;
        snprintf(o->name, sizeof o->name, "%s", s->o.name);
        snprintf(o->model, sizeof o->model, "%s", s->o.model);
        o->kind = s->o.kind; o->state = s->o.state;
        snprintf(o->state_text, sizeof o->state_text, "%s", s->o.state_text);
        snprintf(o->using_name, sizeof o->using_name, "%s", s->o.using_name);
        ns_ip_text(&s->addr, o->addr, sizeof o->addr);
        o->port = s->o.port;
        snprintf(o->app_version, sizeof o->app_version, "%s", s->o.app_version);
        o->game_version = s->o.game_version; o->game_id = s->o.game_id; o->hw_encode = s->o.hw_encode; o->codecs = s->o.codecs;
        o->max_eye_w = s->o.max_eye_w; o->max_eye_h = s->o.max_eye_h;
        o->latency_us = s->latency_us; o->age_s = age;
        o->compat = compat_of(c, &s->o, o->compat_msg, sizeof o->compat_msg);
        o->is_current = c->status != CC_IDLE && c->status < CC_REFUSED && c->cid == s->o.device_id;
    }
    ns_mutex_unlock(&c->mu);
    qsort(out, (size_t)n, sizeof *out, cmp_info);
    return n;
}
int compute_client_connect(ComputeClient *c, uint64_t id) {
    int rc = -1;
    ns_mutex_lock(&c->mu);
    for (int i = 0; i < MAX_COMPUTES; i++) {
        Seen *s = &c->seen[i];
        if (!s->used || s->o.device_id != id) continue;
        if (c->status != CC_IDLE && c->status != CC_REFUSED && c->status != CC_FAILED && c->status != CC_LOST) break;   /* leave the current one first */
        drop_session(c);
        c->cid = id; snprintf(c->cname, sizeof c->cname, "%s", s->o.name); c->ckind = s->o.kind;
        c->caddr = s->addr;
        c->status = CC_CONNECTING;
        c->message[0] = 0;
        c->nonce = rnd32(c) | 1;
        c->t_start_ms = ns_now_ms();
        c->latency_us = -1;
        send_hello(c);
        rc = 0;
        break;
    }
    ns_mutex_unlock(&c->mu);
    return rc;
}
void compute_client_disconnect(ComputeClient *c) {
    ns_mutex_lock(&c->mu);
    if (c->status == CC_CONNECTING) { drop_session(c); c->status = CC_IDLE; }
    else if (c->status == CC_NEED_DECISION || c->status == CC_SYNCING || c->status == CC_CONNECTED) {
        c->status = CC_DISCONNECTING;
        c->flushed = 0;
        c->t_disc_ms = ns_now_ms();
        send_control(c, c->token, STREAM_OP_SAVE_FLUSH, 0, 0, 0, &c->caddr);
    }
    ns_mutex_unlock(&c->mu);
}
void compute_client_resolve(ComputeClient *c, int take) {
    ns_mutex_lock(&c->link.mu);
    c->resolve_req = take ? 2 : 1;
    ns_mutex_unlock(&c->link.mu);
}
static void resolve(ComputeClient *c, int take) {
    if (c->status == CC_NEED_DECISION && c->sync && c->question) {
        c->question = 0;
        if (apply_staged(c, take ? SAVE_TAKE_THEIRS : SAVE_KEEP_MINE) < 0) fail(c, CC_FAILED, UI_MSG_SAVE_NOT_STORED);
        else {
            if (take) send_applied(c, c->question_gen);
            else send_control(c, c->token, STREAM_OP_SAVE_KEEP_MINE, 0, 0, 0, &c->caddr);   /* (the compute keeps its copy in archive/) */
            c->status = CC_SYNCING;
            start_base(c);
        }
    } else if (c->status == CC_NEED_DECISION && c->sync) {
        if (take) {
            c->status = CC_SYNCING;
            c->taking = 1;
            send_control(c, c->token, STREAM_OP_SAVE_TAKE, 0, 0, 0, &c->caddr);
        } else {
            send_control(c, c->token, STREAM_OP_SAVE_KEEP_MINE, 0, 0, 0, &c->caddr);
            start_base(c);
        }
    }
}
void compute_client_clear_message(ComputeClient *c) {
    ns_mutex_lock(&c->mu);
    if (c->status == CC_REFUSED || c->status == CC_FAILED || c->status == CC_LOST) { c->status = CC_IDLE; c->message[0] = 0; }
    ns_mutex_unlock(&c->mu);
}
/* never waits for the writer: while it is busy with a file the last status read is given again (with a current quiet_ms) */
void compute_client_answer_switch(ComputeClient *c, int take) {
    ns_mutex_lock(&c->mu);
    if (c->token) {
        c->switch_answer = take ? 1 : 2;
        send_control(c, c->token, STREAM_OP_SWITCH_ANSWER, (uint32_t)c->switch_answer, 0, 0, &c->caddr);
    }
    ns_mutex_unlock(&c->mu);
}
void compute_client_status(ComputeClient *c, ComputeStatus *o) {
    memset(o, 0, sizeof *o);
    if (!ns_mutex_trylock(&c->mu)) {
        ns_mutex_lock(&c->link.mu);
        *o = c->snap;
        ns_mutex_unlock(&c->link.mu);
        if (o->status == CC_CONNECTED || o->status == CC_SYNCING) o->quiet_ms = (int)link_quiet_ms(&c->link);
        return;
    }
    o->status = c->status; o->compute_id = c->cid; snprintf(o->compute_name, sizeof o->compute_name, "%s", c->cname); o->kind = c->ckind;
    snprintf(o->message, sizeof o->message, "%s", c->message);
    o->pending_gen = c->pending_gen; o->pending_mtime = c->pending_mtime; o->latency_us = c->latency_us;
    o->files_done = c->files_done; o->files_total = c->files_total;
    if (c->notice && c->status == CC_CONNECTED && ns_now_ms() - c->notice_ms < NOTICE_MS && !(c->notice == STREAM_NOTICE_ASKING && c->switch_answer)) o->notice = c->notice;
    if (c->status == CC_CONNECTED || c->status == CC_SYNCING) {
        o->quiet_ms = (int)link_quiet_ms(&c->link);
        ns_mutex_lock(&c->link.mu);
        if (c->link.latency_us >= 0) o->latency_us = c->link.latency_us;
        ns_mutex_unlock(&c->link.mu);
    }
    if (c->question) {
        o->held = c->qrep.held; o->held_slot = c->qrep.first_held;
        o->mine_play_s = c->qrep.mine_play_s; o->their_play_s = c->qrep.their_play_s;
        o->mine_unix = c->qrep.mine_unix; o->their_unix = c->qrep.their_unix;
    }
    ns_mutex_lock(&c->link.mu);
    c->snap = *o;
    ns_mutex_unlock(&c->link.mu);
    ns_mutex_unlock(&c->mu);
}

/* ---- the stream tap ---------------------------------------------------------------------------------------------------------------- */
void compute_client_set_stream_rx(ComputeClient *c, ComputeStreamRx fn, void *ctx) {
    ns_mutex_lock(&c->link.direct_mu);   /* (returns once no call of the old receiver is running) */
    c->rx_fn = fn; c->rx_ctx = ctx;
    ns_mutex_unlock(&c->link.direct_mu);
}
uint32_t compute_client_token(ComputeClient *c) { return link_session(&c->link, NULL); }
int compute_client_send(ComputeClient *c, const uint8_t *buf, int n) {
    struct sockaddr_in to;
    return link_session(&c->link, &to) ? ns_send(c->sock, buf, n, &to) : -1;
}
int compute_client_ack(ComputeClient *c, StreamAck *out) {
    ns_mutex_lock(&c->mu);
    int ok = c->have_ack;
    if (ok) *out = c->ack;
    ns_mutex_unlock(&c->mu);
    return ok ? 0 : -1;
}
int compute_client_connect_addr(ComputeClient *c, const char *ip, uint16_t port) {
    uint32_t a;
    if (ns_parse_ip(ip, &a) != 0) return -1;
    int rc = -1;
    ns_mutex_lock(&c->mu);
    if (c->status == CC_IDLE || c->status == CC_REFUSED || c->status == CC_FAILED || c->status == CC_LOST) {
        drop_session(c);
        c->cid = 0; snprintf(c->cname, sizeof c->cname, "%s", ip); c->ckind = 0;
        c->caddr = ns_addr(a, port ? port : STREAM_COMPUTE_PORT);
        c->status = CC_CONNECTING;
        c->message[0] = 0;
        c->nonce = rnd32(c) | 1;
        c->t_start_ms = ns_now_ms();
        c->latency_us = -1;
        send_hello(c);
        rc = 0;
    }
    ns_mutex_unlock(&c->mu);
    return rc;
}
