/* compute_host.c - see compute_host.h */
#include "stream_ui.h"
#include "compute_host.h"
#include "devname.h"
#include "net_shim.h"
#include "save_journal.h"
#include "stream_link.h"
#include "save_sync.h"

#include <stdlib.h>
#include <string.h>

#define SESSION_TIMEOUT_MS 32000   /* a headset that is frozen (asleep, a long file write) and back within 30 s carries on */
#define OWN_STALL_GRACE_MS 5000    /* after this side was stalled: time to hear the headset again before judging */
#define AWAY_MS 5000               /* silent this long: "away" */
#define PRESENCE_MS 1000
#define RESEND_DIRTY_MS (3 * 60 * 1000)

typedef struct {
    int active;
    uint32_t token;
    uint64_t hid;
    char hname[COMPUTE_NAME_LEN];
    struct sockaddr_in addr;
    int ready;
    int away;                   /* nothing heard for AWAY_MS: shown as away; its place is kept until the link timeout */
    char replaced[700];         /* where the working copy's previous files went when the headset's save was mirrored over them ("" nothing to put back) */
    uint64_t mirrored_save;     /* the game saves in the working copy right after that mirror */
    uint64_t seen_save;         /* the game saves in the working copy as this headset can know them (session start, or what was last sent on "take it") */
    int pending_unresolved;     /* the ACK told the headset about unsynced progress and it has not answered take / keep yet */
    int flushing;               /* a SAVE_FLUSH waits for the headset's receipt */
    int broken;                 /* the headset's save could not be stored: the worker ends the session (the headset connects again) */
    uint32_t flush_id;          /* the manifest id of the DISCONNECT offer */
    SaveSync *sync;
    StreamHello hello;
    uint8_t ack_pkt[STREAM_MAX_PACKET];   /* the accept, to send again when the same HELLO arrives again */
    int ack_len;
} Session;

struct ComputeHost {
    uint64_t last_tick_ms;
    Link link;
    ComputeStreamInfo snap;   /* the last stream info read, for a caller while the writer is busy (under link.mu) */
    ComputeHostCfg cfg;
    ns_sock sock;
    ns_mutex mu;
    ns_thread th;
    int stop;
    int thread_started;
    Session s;
    uint64_t reserved_hid, reserved_until_ms;   /* the headset whose link dropped a moment ago */
    char reserved_name[COMPUTE_NAME_LEN];
    char error[48];
    uint32_t pseq;
    uint64_t next_presence_ms;
    uint32_t tseq[16];
    uint64_t rng;
    uint32_t serial;
    /* the working copy of the current headset */
    uint32_t gen;
    int dirty;
    uint32_t last_offer_gen;
    uint64_t last_offer_ms;
    int work_changed;                  /* the merge replaced files in the working copy at this session's start: a game that has it open must load it again */
    char name_source[32];
    uint32_t targets[16];
    int ntargets;
};

const char *compute_host_kind_name(int kind) { return kind == STREAM_KIND_ANDROID ? "android" : kind == STREAM_KIND_WINDOWS ? "windows" : "unknown"; }

#include <stdarg.h>
static void event(ComputeHost *h, int ev, const char *fmt, ...) {
    char t[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (h->cfg.on_event) h->cfg.on_event(h->cfg.ctx, ev, t);
}
static uint32_t rnd32(ComputeHost *h) {
    h->rng ^= h->rng << 13; h->rng ^= h->rng >> 7; h->rng ^= h->rng << 17;
    return (uint32_t)(h->rng >> 16);
}
static void fmt_version(uint16_t v, char *out, size_t cap) {
    if (v >= 100) snprintf(out, cap, "%u.%u.%u", v / 100, (v / 10) % 10, v % 10);
    else snprintf(out, cap, "%u", v);
}

/* ---- directories and the per-headset meta file ---------------------------------------------------------------------------- */
static void hid_hex(uint64_t id, char out[17]) { snprintf(out, 17, "%016llx", (unsigned long long)id); }
/* one working copy, staging folder and backup folder per headset id = per player (save_sync.c savesync_player_dir) */
static void work_dir(ComputeHost *h, uint64_t hid, char *out, size_t cap) { savesync_player_dir(h->cfg.base_dir, "work", hid, out, cap); }
static void stage_dir(ComputeHost *h, uint64_t hid, char *out, size_t cap) { savesync_player_dir(h->cfg.base_dir, "stage", hid, out, cap); }
static void backup_dir(ComputeHost *h, uint64_t hid, char *out, size_t cap) { savesync_player_dir(h->cfg.base_dir, "backup", hid, out, cap); }
static void meta_path(ComputeHost *h, uint64_t hid, char *out, size_t cap) { char x[17]; hid_hex(hid, x); snprintf(out, cap, "%s/work/%s.meta", h->cfg.base_dir, x); }
static void meta_load(ComputeHost *h, uint64_t hid, uint32_t *gen, int *dirty) {
    char p[700], t[256];
    *gen = 0; *dirty = 0;
    meta_path(h, hid, p, sizeof p);
    if (savefs_read_text(p, t, sizeof t) != 0) return;
    unsigned g = 0, d = 0;
    const char *a = strstr(t, "gen=");
    const char *b = strstr(t, "dirty=");
    if (a) g = (unsigned)strtoul(a + 4, NULL, 10);
    if (b) d = (unsigned)strtoul(b + 6, NULL, 10);
    *gen = g; *dirty = d != 0;
}
static void meta_write(ComputeHost *h, uint64_t hid, uint32_t gen, int dirty, const char *name) {
    char p[700], t[200];
    meta_path(h, hid, p, sizeof p);
    snprintf(t, sizeof t, "gen=%u\ndirty=%d\nname=%s\n", gen, dirty, name);
    savefs_write_text(p, t);
}
static void meta_save(ComputeHost *h) {
    if (h->s.active) meta_write(h, h->s.hid, h->gen, h->dirty, h->s.hname);
}
static void work_lock(ComputeHost *h) { if (h->cfg.save_lock) h->cfg.save_lock(h->cfg.ctx); }
static void work_unlock(ComputeHost *h) { if (h->cfg.save_unlock) h->cfg.save_unlock(h->cfg.ctx); }
static void archive_dir(ComputeHost *h, uint64_t hid, const char *why, char *out, size_t cap) {
    char st[32], x[17];
    savefs_stamp(st);
    hid_hex(hid, x);
    snprintf(out, cap, "%s/archive/%s-%s-%s", h->cfg.base_dir, x, st, why);
    for (int n = 2; savefs_exists(out) && n < 100; n++) snprintf(out, cap, "%s/archive/%s-%s-%s.%d", h->cfg.base_dir, x, st, why, n);
}

/* ---- sending -------------------------------------------------------------------------------------------------------------- */
static int sess_send(void *ctx, const uint8_t *buf, int n) {
    ComputeHost *h = (ComputeHost *)ctx;
    return ns_send(h->sock, buf, n, &h->s.addr);
}
static StreamHdr hdr(ComputeHost *h, int type, uint32_t session) {
    StreamHdr x;
    memset(&x, 0, sizeof x);
    x.version = STREAM_VERSION; x.type = (uint8_t)type; x.session = session; x.seq = h->tseq[type & 15]++;
    return x;
}
static void send_control(ComputeHost *h, const struct sockaddr_in *to, uint32_t session, int op, uint32_t a, uint32_t b, uint64_t t_ns) {
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr x = hdr(h, STREAM_T_CONTROL, session);
    StreamControl c = { (uint8_t)op, a, b, t_ns };
    int n = stream_pack_control(buf, sizeof buf, &x, &c);
    if (n > 0) ns_send(h->sock, buf, n, to);
}

/* ---- the state shown to the LAN ------------------------------------------------------------------------------------------- */
static int cur_state(ComputeHost *h, char text[48]) {
    text[0] = 0;
    if (h->error[0]) { snprintf(text, 48, "%s", h->error); return STREAM_CSTATE_ERROR; }
    if (h->s.active) return h->s.ready ? STREAM_CSTATE_IN_USE : STREAM_CSTATE_STARTING;
    return STREAM_CSTATE_FREE;
}
static void send_presence(ComputeHost *h) {
    StreamOffer o;
    memset(&o, 0, sizeof o);
    o.device_id = h->cfg.compute_id;
    snprintf(o.name, sizeof o.name, "%s", h->cfg.name);
    snprintf(o.model, sizeof o.model, "%s", h->cfg.model);
    o.kind = (uint8_t)h->cfg.kind; o.hw_encode = h->cfg.hw_encode; o.proto = h->cfg.proto ? h->cfg.proto : STREAM_COMPUTE_PROTO;
    snprintf(o.app_version, sizeof o.app_version, "%s", h->cfg.app_version);
    o.game_version = h->cfg.game_version; o.game_id = h->cfg.game_id; o.port = ns_port(h->sock);
    o.state = (uint8_t)cur_state(h, o.state_text);
    if (h->s.active) snprintf(o.using_name, sizeof o.using_name, "%s", h->s.hname);
    o.oflags = o.state != STREAM_CSTATE_FREE ? STREAM_OFFER_BUSY : 0;
    o.caps = h->cfg.caps; o.codecs = h->cfg.codecs; o.max_fps = h->cfg.max_fps; o.max_eye_w = h->cfg.max_eye_w; o.max_eye_h = h->cfg.max_eye_h;
    uint8_t buf[STREAM_MAX_PACKET];
    StreamHdr x = hdr(h, STREAM_T_OFFER, 0);
    int n = stream_pack_offer(buf, sizeof buf, &x, &o);
    if (n <= 0) return;
    uint16_t port = h->cfg.presence_port ? h->cfg.presence_port : STREAM_DEFAULT_PORT;
    for (int i = 0; i < h->ntargets; i++) {
        struct sockaddr_in to = ns_addr(h->targets[i], port);
        ns_send(h->sock, buf, n, &to);
    }
}

/* ---- sessions ------------------------------------------------------------------------------------------------------------- */
static void end_session(ComputeHost *h, const char *why, int send_bye) {
    if (!h->s.active) return;
    if (send_bye) send_control(h, &h->s.addr, h->s.token, STREAM_OP_BYE, h->s.broken ? STREAM_BYE_NOT_STORED : 0, 0, 0);
    if (!strcmp(why, "link lost") && h->cfg.reserve_ms >= 0) {
        h->reserved_hid = h->s.hid; h->reserved_until_ms = ns_now_ms() + (uint64_t)(h->cfg.reserve_ms ? h->cfg.reserve_ms : 60000);
        snprintf(h->reserved_name, sizeof h->reserved_name, "%s", h->s.hname);
    }
    meta_save(h);   /* the working copy and its dirty flag stay on disk: the next connect offers them */
    savesync_free(h->s.sync);
    char nm[COMPUTE_NAME_LEN];
    snprintf(nm, sizeof nm, "%s", h->s.hname);
    memset(&h->s, 0, sizeof h->s);
    link_peer(&h->link, 0, NULL);
    event(h, CH_EV_SESSION_END, "%s (%s)", why, nm);
}
static void sync_event(void *ctx, const SaveEvent *e);
static void do_offer_changes(ComputeHost *h, int reason);
/* the game saves below `w`, as one number (names and contents); the caller holds the work lock */
static uint64_t game_saves(const char *w) {
    SaveManifest m;
    uint64_t d = 1469598103934665603ull;
    if (savefs_scan(w, &m)) return 0;
    for (int i = 0; i < m.n; i++) {
        if (!strstr(m.e[i].path, "wiiking2.sav")) continue;
        for (const char *p = m.e[i].path; *p; p++) d = (d ^ (uint8_t)*p) * 1099511628211ull;
        for (int k = 0; k < 32; k++) d = (d ^ m.e[i].sha256[k]) * 1099511628211ull;
    }
    savefs_manifest_free(&m);
    return d;
}
static void archive_pending(ComputeHost *h) {
    char w[600], a[700];
    work_dir(h, h->s.hid, w, sizeof w);
    archive_dir(h, h->s.hid, "unsynced", a, sizeof a);
    if (savefs_exists(w)) {   /* a copy, never a move: a running game may have the working copy open */
        work_lock(h);
        int rc = savefs_copy_tree(w, a);
        work_unlock(h);
        if (rc) { savesync_log("host: could NOT archive the unsynced progress of \"%s\" to %s: it stays unsynced", h->s.hname, a); return; }
    }
    h->dirty = 0;
    h->s.pending_unresolved = 0;
    meta_save(h);
    event(h, CH_EV_SAVE_SYNCED, "unsynced progress parked in %s", a);
}

static void handle_hello(ComputeHost *h, const StreamHello *m, const struct sockaddr_in *from) {
    uint8_t buf[STREAM_MAX_PACKET];
    /* the headset repeats its HELLO until it hears the accept; while this side was busy they queue up. The same HELLO again is not a new session:
     * that would change the token under a headset that already took the first accept */
    if (h->s.active && h->s.hid == m->device_id && h->s.hello.nonce == m->nonce && h->s.ack_len > 0) {
        h->s.addr = *from;
        ns_send(h->sock, h->s.ack_pkt, h->s.ack_len, from);
        return;
    }
    StreamAck ack;
    memset(&ack, 0, sizeof ack);
    ack.nonce = m->nonce;
    ack.server_time_ns = ns_now_us() * 1000u;
    int reason = STREAM_REFUSE_NONE;
    char msg[96] = "", a[16], b[16];
    char st[48];
    int cs = cur_state(h, st);
    uint16_t myproto = h->cfg.proto ? h->cfg.proto : STREAM_COMPUTE_PROTO;
    if (m->proto != myproto) {
        reason = STREAM_REFUSE_VERSION;
        snprintf(msg, sizeof msg, UI_MSG_PROTO, myproto, m->proto);
    } else if (m->game_version && h->cfg.game_version && m->game_version != h->cfg.game_version) {
        reason = STREAM_REFUSE_GAME_VERSION;
        fmt_version(h->cfg.game_version, a, sizeof a); fmt_version(m->game_version, b, sizeof b);
        snprintf(msg, sizeof msg, UI_MSG_GAME_VERSION, a, b);
    } else if (m->game_id && h->cfg.game_id && m->game_id != h->cfg.game_id) {
        reason = STREAM_REFUSE_GAME_CODE;
        snprintf(msg, sizeof msg, UI_MSG_GAME_CODE,
                 (unsigned long long)(h->cfg.game_id >> 32), (unsigned long long)(m->game_id >> 32));
    } else if (cs == STREAM_CSTATE_ERROR) {
        reason = STREAM_REFUSE_NOT_READY;
        snprintf(msg, sizeof msg, "%s", st);
    } else if (h->cfg.admit && h->cfg.admit(h->cfg.ctx, m->device_id, m->name, msg, sizeof msg)) {
        reason = STREAM_REFUSE_BUSY;   /* (the session plan reserves this compute for another headset; msg says for whom) */
    } else if (h->s.active && h->s.hid != m->device_id) {
        reason = STREAM_REFUSE_BUSY;
        snprintf(msg, sizeof msg, UI_MSG_IN_USE, h->s.hname);
    } else if (!h->s.active && h->reserved_hid && h->reserved_hid != m->device_id && ns_now_ms() < h->reserved_until_ms) {
        reason = STREAM_REFUSE_BUSY;
        snprintf(msg, sizeof msg, UI_MSG_RESERVED, h->reserved_name);
    } else if (m->role == STREAM_ROLE_HEADSET && h->cfg.codecs && !(h->cfg.codecs & m->codecs)) {
        reason = STREAM_REFUSE_CODEC;
        snprintf(msg, sizeof msg, "No video codec in common.");
    }
    if (reason) {
        ack.accepted = 0; ack.reason = (uint8_t)reason;
        snprintf(ack.msg, sizeof ack.msg, "%s", msg);
        StreamHdr x = hdr(h, STREAM_T_ACK, 0);
        int n = stream_pack_ack(buf, sizeof buf, &x, &ack);
        if (n > 0) ns_send(h->sock, buf, n, from);
        event(h, CH_EV_REFUSED, "%s: %s", m->name, msg);
        return;
    }
    /* the same headset again (it crashed or its link flapped before our timeout): its new HELLO replaces the old session; the token changes, so the old one is dead */
    if (h->s.active) {
        end_session(h, "replaced by the same headset", 0);
    }
    memset(&h->s, 0, sizeof h->s);
    h->s.active = 1; h->s.hid = m->device_id; snprintf(h->s.hname, sizeof h->s.hname, "%s", m->name[0] ? m->name : "headset");
    if (h->reserved_hid == m->device_id) h->reserved_hid = 0;   /* (it is back: its place is not held for it once it leaves properly) */
    h->s.addr = *from;
    h->s.hello = *m;
    h->serial++;
    do { h->s.token = rnd32(h); } while (h->s.token == 0);
    link_peer(&h->link, h->s.token, from);
    char w[600], bk[600], bw[700];
    work_dir(h, h->s.hid, w, sizeof w);
    backup_dir(h, h->s.hid, bk, sizeof bk);
    snprintf(bw, sizeof bw, "%s/work", bk);
    savefs_mkdirs(w);
    meta_load(h, h->s.hid, &h->gen, &h->dirty);
    SaveSyncCfg sc;
    memset(&sc, 0, sizeof sc);
    sc.send = sess_send; sc.ctx = h; sc.session = &h->s.token; sc.on_event = sync_event;
    sc.timeout_ms = 40000;
    if (h->cfg.merge) {   /* the headset's save lands in a staging folder (a mirror of the headset); the newer rule decides what reaches the working copy (sync_event) */
        char sg[600];
        stage_dir(h, h->s.hid, sg, sizeof sg);
        savefs_mkdirs(sg);
        snprintf(sc.sink_root, sizeof sc.sink_root, "%s", sg);
    } else snprintf(sc.sink_root, sizeof sc.sink_root, "%s", w);
    snprintf(sc.backup_root, sizeof sc.backup_root, "%s", h->cfg.merge ? "" : bw);
    h->s.sync = savesync_new(&sc);
    h->work_changed = 0;
    savesync_log("host: session with headset \"%s\" (id %016llx): working copy %s%s", h->s.hname, (unsigned long long)h->s.hid, w, h->dirty ? " (holds progress the headset has not stored yet)" : "");
    snprintf(ack.msg, sizeof ack.msg, "id:%016llx", (unsigned long long)h->cfg.compute_id);   /* (the headset keeps its "last agreed" record per compute) */
    {   // a save the game was in the middle of writing when this compute died is rolled back before it is offered to anyone
        char s0[700];
        snprintf(s0, sizeof s0, "%s/save_0", w);
        if (savefs_exists(s0)) { work_lock(h); sj_recover(sj_open(s0)); work_unlock(h); }
    }
    if (h->cfg.merge) {
        char sg[600];
        stage_dir(h, h->s.hid, sg, sizeof sg);
        savefs_clear_files(sg);   /* (our own mirror of the headset: a file it no longer has must not come back from here) */
    }
    ack.accepted = 1; ack.codec = h->cfg.codecs & STREAM_CODEC_H265 ? STREAM_CODEC_H265 : h->cfg.codecs; ack.fps = h->cfg.max_fps; ack.eye_w = h->cfg.max_eye_w; ack.eye_h = h->cfg.max_eye_h;
    work_lock(h);
    h->s.seen_save = game_saves(w);
    work_unlock(h);
    SaveManifest sm;
    savefs_scan(w, &sm);
    if (h->dirty && sm.n > 0) {
        ack.flags |= STREAM_ACKF_PENDING_SAVE; ack.pending_gen = h->gen;
        savefs_newest_mtime(&sm, &ack.pending_mtime);
        h->s.pending_unresolved = 1;
    } else h->dirty = 0;
    savefs_manifest_free(&sm);
    StreamHdr x = hdr(h, STREAM_T_ACK, h->s.token);
    int n = stream_pack_ack(buf, sizeof buf, &x, &ack);
    if (n > 0) { ns_send(h->sock, buf, n, from); memcpy(h->s.ack_pkt, buf, (size_t)n); h->s.ack_len = n; }
    event(h, CH_EV_SESSION_START, "%s", h->s.hname);
    if (h->s.pending_unresolved) event(h, CH_EV_PENDING, "gen %u", h->gen);
}

static void do_offer_changes(ComputeHost *h, int reason) {
    char w[600];
    work_dir(h, h->s.hid, w, sizeof w);
    work_lock(h);
    int id = savesync_offer(h->s.sync, w, STREAM_SAVE_CHANGES, reason, h->gen);
    work_unlock(h);
    h->last_offer_gen = h->gen;
    h->last_offer_ms = ns_now_ms();
    savesync_log("host: sending the working copy of \"%s\" back to the headset (generation %u, %s)", h->s.hname, h->gen,
                 reason == STREAM_SAVE_R_AUTOSAVE ? "the game saved" : reason == STREAM_SAVE_R_DISCONNECT ? "session end" : "after the newer-save check");
    if (reason == STREAM_SAVE_R_DISCONNECT) h->s.flush_id = (uint32_t)id;
}
static void sync_event(void *ctx, const SaveEvent *e) {
    ComputeHost *h = (ComputeHost *)ctx;
    if (!h->s.active) return;
    if (e->ev == SAVE_EV_RECEIVED && e->role == STREAM_SAVE_BASE) {
        if (e->status == STREAM_SAVE_OK) {
            char w[600];
            work_dir(h, h->s.hid, w, sizeof w);
            if (h->cfg.merge) {   /* the headset has decided about anything held here before it offered this: its save is the truth, the working copy becomes its mirror */
                char sg[600], a[700];
                stage_dir(h, h->s.hid, sg, sizeof sg);
                if (h->dirty) archive_pending(h);   /* (it offered its save without taking ours: kept aside, never dropped) */
                archive_dir(h, h->s.hid, "replaced", a, sizeof a);
                int changed = 0;
                work_lock(h);
                /* the compute's game may have saved while this exchange ran (it plays on through a dropped link): the headset has not seen that save, so it is
                 * never overwritten. It stays, and is offered to the headset, whose newer-save rule judges it like any other */
                int unseen = game_saves(w) != h->s.seen_save;
                int rc = unseen ? 0 : savefs_mirror(sg, w, a, &changed);
                h->s.replaced[0] = 0;
                if (!rc && changed && savefs_exists(a)) snprintf(h->s.replaced, sizeof h->s.replaced, "%s", a);
                h->s.mirrored_save = game_saves(w);
                work_unlock(h);
                if (unseen) {
                    savesync_log("host: the game saved while \"%s\" was sending its save: the newer save stays here and is offered to the headset", h->s.hname);
                    h->gen++; h->dirty = 1; meta_save(h);
                    h->work_changed = 0; h->s.ready = 1;
                    event(h, CH_EV_MERGED, "%s", "same");
                    event(h, CH_EV_READY, "%s", w);
                    do_offer_changes(h, STREAM_SAVE_R_AUTOSAVE);
                    return;
                }
                if (rc) { h->s.broken = 1; event(h, CH_EV_REFUSED, "%s", "the headset's save could not be stored"); return; }
                h->work_changed = changed;
                event(h, CH_EV_MERGED, "%s", changed ? "changed" : "same");
                savesync_log("host: the headset's save is here (%d file(s) new, %d unchanged): the working copy %s", e->stored, e->same, changed ? "now mirrors it (what it replaced is in archive/)" : "already matched");
                h->dirty = 0; meta_save(h);
            }
            h->s.ready = 1;
            event(h, CH_EV_READY, "%s", w);
        } else event(h, CH_EV_REFUSED, "headset save could not be stored (status %d)", e->status);
    } else if (e->ev == SAVE_EV_OFFER_DONE) {
        if (e->status != STREAM_SAVE_OK) return;
        if (h->cfg.merge) return;   /* received is not stored: SAVE_APPLIED says stored */
        if (e->role == STREAM_SAVE_PENDING) {
            h->dirty = 0; h->s.pending_unresolved = 0; meta_save(h);
            event(h, CH_EV_SAVE_SYNCED, "pending progress taken by the headset (gen %u)", e->gen);
        } else if (e->role == STREAM_SAVE_CHANGES) {
            if (e->gen == h->gen) { h->dirty = 0; meta_save(h); }
            event(h, CH_EV_SAVE_SYNCED, "gen %u", e->gen);
            if (h->s.flushing && e->id == h->s.flush_id) {
                h->s.flushing = 0;
                send_control(h, &h->s.addr, h->s.token, STREAM_OP_SAVE_FLUSHED, h->gen, 0, 0);
            }
        }
    }
}

static void handle_control(ComputeHost *h, const StreamHdr *hd, const StreamControl *c, const struct sockaddr_in *from) {
    if (c->op == STREAM_OP_PING) {   /* anyone may ping: the headset's list shows the latency of every compute */
        send_control(h, from, h->s.active && hd->session == h->s.token ? h->s.token : 0, STREAM_OP_PONG, c->a, c->b, c->t_ns);
        return;
    }
    if (!h->s.active || hd->session != h->s.token) return;
    if (from->sin_addr.s_addr != h->s.addr.sin_addr.s_addr || from->sin_port != h->s.addr.sin_port) return;
    switch (c->op) {
    case STREAM_OP_BYE: end_session(h, "headset left", 0); break;
    case STREAM_OP_SAVE_FLUSH:
        if (h->dirty) { h->s.flushing = 1; do_offer_changes(h, STREAM_SAVE_R_DISCONNECT); }
        else send_control(h, &h->s.addr, h->s.token, STREAM_OP_SAVE_FLUSHED, h->gen, 0, 0);
        break;
    case STREAM_OP_SWITCH_ANSWER: event(h, CH_EV_SWITCH, "%s", c->a == 1 ? "yes" : "no"); break;
    case STREAM_OP_SAVE_TAKE: {
        char w[600];
        work_dir(h, h->s.hid, w, sizeof w);
        work_lock(h);
        h->s.seen_save = game_saves(w);
        savesync_offer(h->s.sync, w, STREAM_SAVE_PENDING, STREAM_SAVE_R_TAKE, h->gen);
        work_unlock(h);
        break;
    }
    case STREAM_OP_SAVE_APPLIED:
        if (c->a == h->gen) {
            if (h->dirty) savesync_log("host: \"%s\" stored generation %u", h->s.hname, h->gen);
            h->dirty = 0; h->s.pending_unresolved = 0; meta_save(h);
            event(h, CH_EV_SAVE_SYNCED, "gen %u", h->gen);
            if (h->s.flushing) { h->s.flushing = 0; send_control(h, &h->s.addr, h->s.token, STREAM_OP_SAVE_FLUSHED, h->gen, 0, 0); }
        }
        break;
    case STREAM_OP_SAVE_KEEP_MINE: if (h->s.pending_unresolved) archive_pending(h); break;
    default:
        if (h->cfg.on_stream) h->cfg.on_stream(h->cfg.ctx, hd, NULL, c);
        break;
    }
}

static void on_datagram(ComputeHost *h, const uint8_t *buf, int n, const struct sockaddr_in *from) {
    StreamHdr hd;
    const uint8_t *pl;
    size_t pn;
    if (stream_hdr_unpack(buf, (size_t)n, &hd, &pl, &pn) != STREAM_OK) return;
    if (hd.type == STREAM_T_HELLO) {
        StreamHello m;
        if (stream_unpack_hello(pl, pn, &m) == STREAM_OK) handle_hello(h, &m, from);
    } else if (hd.type == STREAM_T_CONTROL) {
        StreamControl c;
        if (stream_unpack_control(pl, pn, &c) == STREAM_OK) handle_control(h, &hd, &c, from);
    } else if (hd.type == STREAM_T_POSE) {
        StreamPoseMsg pm;
        if (!h->s.active || hd.session != h->s.token || from->sin_addr.s_addr != h->s.addr.sin_addr.s_addr || from->sin_port != h->s.addr.sin_port) return;
        if (h->cfg.on_stream && stream_unpack_pose(pl, pn, &pm) == STREAM_OK) h->cfg.on_stream(h->cfg.ctx, &hd, &pm, NULL);
    } else if (hd.type >= STREAM_T_SAVE_MANIFEST && hd.type <= STREAM_T_SAVE_DONE) {
        if (!h->s.active || hd.session != h->s.token || from->sin_addr.s_addr != h->s.addr.sin_addr.s_addr || from->sin_port != h->s.addr.sin_port) return;
        if (hd.type == STREAM_T_SAVE_MANIFEST) {
            StreamSaveManifest m;
            if (stream_unpack_save_manifest(pl, pn, &m) == STREAM_OK && m.role == STREAM_SAVE_BASE && h->s.pending_unresolved) archive_pending(h);   /* never overwrite unsynced progress unseen */
        }
        savesync_packet(h->s.sync, hd.type, pl, pn);
    }
}

/* head pose, buttons and the video's own requests go straight from the link thread to the game: they never wait for a save being written */
static int host_direct(void *ctx, const StreamHdr *hd, const uint8_t *pl, size_t pn) {
    ComputeHost *h = (ComputeHost *)ctx;
    if (hd->type == STREAM_T_POSE) {
        StreamPoseMsg pm;
        if (h->cfg.on_stream && stream_unpack_pose(pl, pn, &pm) == STREAM_OK) h->cfg.on_stream(h->cfg.ctx, hd, &pm, NULL);
        return 1;
    }
    if (hd->type != STREAM_T_CONTROL) return 0;
    StreamControl c;
    if (stream_unpack_control(pl, pn, &c) != STREAM_OK) return 1;
    if (c.op == STREAM_OP_BYE || c.op == STREAM_OP_SAVE_FLUSH || c.op == STREAM_OP_SAVE_TAKE || c.op == STREAM_OP_SAVE_APPLIED || c.op == STREAM_OP_SAVE_KEEP_MINE || c.op == STREAM_OP_SWITCH_ANSWER) return 0;
    if (h->cfg.on_stream) h->cfg.on_stream(h->cfg.ctx, hd, NULL, &c);
    return 1;
}

/* names what held the writer up (the link thread keeps the session alive meanwhile; this is for the log) */
static void took(const char *what, int arg, uint64_t since) {
    uint64_t ms = ns_now_ms() - since;
    if (ms > 3000) savesync_log("host: the writer spent %llu ms in %s %d", (unsigned long long)ms, what, arg);
}
static void *worker(void *p) {
    ComputeHost *h = (ComputeHost *)p;
    uint8_t buf[2048];
    NS_WRITER(ns_host_writers);
    while (!h->stop) {
        NS_WRITER(ns_host_rounds);
        link_beat(&h->link);
        link_wait(&h->link, 20);
        ns_mutex_lock(&h->mu);
        struct sockaddr_in from;
        int n, guard = 0;
        while (guard++ < 300 && (n = link_pop(&h->link, buf, sizeof buf, &from)) > 0) {
            uint64_t t0 = ns_now_ms();
            on_datagram(h, buf, n, &from);
            StreamHdr hd;
            const uint8_t *pl;
            size_t pn;
            took("a message of type", stream_hdr_unpack(buf, (size_t)n, &hd, &pl, &pn) == STREAM_OK ? hd.type : -1, t0);
        }
        uint64_t w = link_take_waited(&h->link);
        if (w > 3000) savesync_log("host: a message waited %llu ms for the writer (disk held it up)", (unsigned long long)w);
        uint64_t now = ns_now_ms();
        if (h->last_tick_ms && now - h->last_tick_ms > 1000) link_grace(&h->link);   /* (this process stood still: whoever wakes first) */
        h->last_tick_ms = now;
        if (h->s.active && (link_quiet_ms(&h->link) > AWAY_MS) != h->s.away) {
            h->s.away = !h->s.away;
            event(h, h->s.away ? CH_EV_AWAY : CH_EV_BACK, "%s", h->s.hname);
        }
        if (h->s.active) {
            uint64_t t0 = ns_now_ms();
            savesync_tick(h->s.sync);
            took("the save exchange's tick", 0, t0);
            if (h->s.broken) end_session(h, "the headset's save could not be stored", 1);
            else if (link_quiet_ms(&h->link) > SESSION_TIMEOUT_MS) { savesync_log("host: link to \"%s\" lost: nothing heard for %llu ms", h->s.hname, (unsigned long long)link_quiet_ms(&h->link)); end_session(h, "link lost", 0); }
            else if (h->cfg.merge && h->s.ready && h->dirty && !savesync_offering(h->s.sync) && now - h->last_offer_ms > RESEND_DIRTY_MS) do_offer_changes(h, STREAM_SAVE_R_AUTOSAVE);   /* the headset has not stored the last save: again, every few minutes */
        }
        if (now >= h->next_presence_ms) { uint64_t t0 = ns_now_ms(); send_presence(h); h->next_presence_ms = now + PRESENCE_MS; took("the presence broadcast", 0, t0); }
        ns_mutex_unlock(&h->mu);
    }
    NS_WRITER_END(ns_host_writers);
    return NULL;
}

ComputeHost *compute_host_start(const ComputeHostCfg *cfg) {
    ComputeHost *h = (ComputeHost *)calloc(1, sizeof *h);
    if (!h) return NULL;
    h->cfg = *cfg;
    if (!h->cfg.compute_id) h->cfg.compute_id = 1;
    devname_resolve(h->cfg.name, h->cfg.name, sizeof h->cfg.name, h->name_source, sizeof h->name_source);
    if (!h->cfg.max_fps) h->cfg.max_fps = 36;
    h->sock = ns_udp(cfg->port, 0);
    if (h->sock == NS_INVALID) { free(h); return NULL; }
    h->rng = ns_now_us() ^ (h->cfg.compute_id * 0x9e3779b97f4a7c15ull) ^ 0x1234567ull;
    if (!h->rng) h->rng = 88172645463325252ull;
    /* presence targets */
    if (cfg->targets && cfg->targets[0]) {
        char t[256];
        snprintf(t, sizeof t, "%s", cfg->targets);
        for (char *tok = t; tok && h->ntargets < 16;) {   /* (a comma list, split by hand: strtok is not thread safe) */
            char *comma = strchr(tok, ',');
            if (comma) *comma = 0;
            uint32_t ip;
            if (ns_parse_ip(tok, &ip) == 0) h->targets[h->ntargets++] = ip;
            tok = comma ? comma + 1 : NULL;
        }
    } else {
        h->ntargets = ns_broadcast_addrs(h->targets, 14);
        h->targets[h->ntargets++] = 0xffffffffu;
    }
    ns_mutex_init(&h->mu);
    savefs_mkdirs(h->cfg.base_dir);
    h->link.answer_strangers = 1; h->link.timeout_ms = SESSION_TIMEOUT_MS; h->link.grace_ms = OWN_STALL_GRACE_MS; h->link.direct = host_direct; h->link.ctx = h;
    if (link_start(&h->link, h->sock) != 0) { ns_close(h->sock); free(h); return NULL; }
    if (ns_thread_create(&h->th, worker, h) != 0) { link_stop(&h->link); ns_close(h->sock); free(h); return NULL; }
    h->thread_started = 1;
    return h;
}
void compute_host_stop(ComputeHost *h) {
    if (!h) return;
    ns_mutex_lock(&h->mu);
    int flush = h->s.active && h->s.ready && h->dirty && h->cfg.merge;
    if (flush) do_offer_changes(h, STREAM_SAVE_R_DISCONNECT);
    ns_mutex_unlock(&h->mu);
    for (int i = 0; flush && i < 80; i++) {   /* up to 4 s: the last save reaches the headset before this compute goes away */
        ns_sleep_ms(50);
        ns_mutex_lock(&h->mu);
        int still = h->s.active && h->dirty;
        ns_mutex_unlock(&h->mu);
        if (!still) break;
    }
    ns_mutex_lock(&h->mu);
    if (h->s.active) end_session(h, "compute stopped", 1);
    ns_mutex_unlock(&h->mu);
    h->stop = 1;
    if (h->thread_started) ns_thread_join(&h->th);
    link_stop(&h->link);
    ns_close(h->sock);
    ns_mutex_destroy(&h->mu);
    free(h);
}
void compute_host_info(ComputeHost *h, ComputeHostInfo *o) {
    memset(o, 0, sizeof *o);
    ns_mutex_lock(&h->mu);
    o->state = cur_state(h, o->state_text);
    o->away = h->s.active && h->s.away;
    snprintf(o->name, sizeof o->name, "%s", h->cfg.name); snprintf(o->name_source, sizeof o->name_source, "%s", h->name_source);
    o->session_active = h->s.active; o->ready = h->s.ready; o->dirty = h->dirty; o->work_changed = h->work_changed; o->gen = h->gen; o->port = ns_port(h->sock);
    if (h->s.active) {
        snprintf(o->using_name, sizeof o->using_name, "%s", h->s.hname);
        o->using_id = h->s.hid;
        work_dir(h, h->s.hid, o->workdir, sizeof o->workdir);
    }
    ns_mutex_unlock(&h->mu);
}
void compute_host_set_error(ComputeHost *h, const char *text) {
    ns_mutex_lock(&h->mu);
    snprintf(h->error, sizeof h->error, "%s", text ? text : "");
    ns_mutex_unlock(&h->mu);
}
void compute_host_save_changed(ComputeHost *h) {
    ns_mutex_lock(&h->mu);
    if (h->s.active) {
        h->gen++; h->dirty = 1;
        meta_save(h);
        if (h->s.ready) do_offer_changes(h, STREAM_SAVE_R_AUTOSAVE);
    }
    ns_mutex_unlock(&h->mu);
}
void compute_host_save_changed_for(ComputeHost *h, uint64_t hid) {
    ns_mutex_lock(&h->mu);
    if (h->s.active && h->s.hid == hid) {
        h->gen++; h->dirty = 1;
        meta_save(h);
        if (h->s.ready) do_offer_changes(h, STREAM_SAVE_R_AUTOSAVE);
    } else {
        uint32_t gen; int dirty;
        meta_load(h, hid, &gen, &dirty);
        meta_write(h, hid, gen + 1, 1, "headset");
    }
    ns_mutex_unlock(&h->mu);
}
void compute_host_switch_answer(ComputeHost *h, int take) {
    ns_mutex_lock(&h->mu);
    if (h->s.active && h->cfg.merge) {
        char w[600], sg[600], a[700];
        work_dir(h, h->s.hid, w, sizeof w);
        stage_dir(h, h->s.hid, sg, sizeof sg);
        archive_dir(h, h->s.hid, take ? "unsynced" : "not-loaded", a, sizeof a);
        work_lock(h);
        const int saved = game_saves(w) != h->s.mirrored_save;   /* the game saved while the question was open */
        const char *from = take ? (saved ? sg : NULL) : (!saved && h->s.replaced[0] ? h->s.replaced : NULL);
        if (from && savefs_mirror(from, w, a, NULL) != 0) savesync_log("host: could not put %s back into the working copy", from);
        else if (from) savesync_log("host: %s", take ? "the game had saved meanwhile (archived): the headset's save is in the working copy again" : "the computer's game goes on: its working copy is as it was before the headset's save");
        h->s.seen_save = h->s.mirrored_save = game_saves(w);
        work_unlock(h);
        h->s.replaced[0] = 0;
    }
    ns_mutex_unlock(&h->mu);
}
void compute_host_notice(ComputeHost *h, int notice) {
    if (!ns_mutex_trylock(&h->mu)) return;
    if (h->s.active) send_control(h, &h->s.addr, h->s.token, STREAM_OP_NOTICE, (uint32_t)notice, 0, 0);
    ns_mutex_unlock(&h->mu);
}
void compute_host_end_session(ComputeHost *h) {
    ns_mutex_lock(&h->mu);
    end_session(h, "ended by the compute", 1);
    ns_mutex_unlock(&h->mu);
}
void compute_host_stream_info(ComputeHost *h, ComputeStreamInfo *o) {
    memset(o, 0, sizeof *o);
    if (!ns_mutex_trylock(&h->mu)) {   /* (the writer is busy with a file: what was read last; the game's threads do not wait for a disk) */
        ns_mutex_lock(&h->link.mu);
        *o = h->snap;
        ns_mutex_unlock(&h->link.mu);
        return;
    }
    o->active = h->s.active; o->ready = h->s.ready; o->serial = h->serial;
    if (h->s.active) {
        o->token = h->s.token; o->hid = h->s.hid; o->hello = h->s.hello;
        ns_ip_text(&h->s.addr, o->ip, sizeof o->ip);
        o->port = ntohs(h->s.addr.sin_port);
    }
    ns_mutex_lock(&h->link.mu);
    h->snap = *o;
    ns_mutex_unlock(&h->link.mu);
    ns_mutex_unlock(&h->mu);
}
int compute_host_send(ComputeHost *h, const uint8_t *buf, int n) {
    struct sockaddr_in to;
    return link_session(&h->link, &to) ? ns_send(h->sock, buf, n, &to) : -1;
}
