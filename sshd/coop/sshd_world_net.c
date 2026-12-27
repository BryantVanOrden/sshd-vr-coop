/* sshd_world_net.c - see sshd_world_net.h */
#include "sshd_world_net.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../stream/sshd_save.h"
#define SSHD_SAVE_SIZE_MAX (SSHD_SAVE_SIZE + 4096)

struct SshdWorld {
    SshdWorldCfg c;
    char peer[SSHD_REC_NAME];
    SshdXferTx tx[SSHD_XK_COUNT];
    SshdXferRx rx[SSHD_XK_COUNT];
    SshdWorldStats st;
    /* guest */
    bool fetching, fetch_failed, fetch_asked;
    uint32_t req_ms, upload_ms, saved_sent_ms;
    uint32_t last_up_crc; bool have_up_crc, up_pending_crc;   /* last_up_crc: the record the host has acknowledged */
    uint32_t cur_up_crc;
    bool upload_wanted;
    bool live_pending, from_save; uint32_t live_since, live_sent_ms;   /* a request waiting for the state being played; asker: what came was the last save */
    bool live_ingame, opening; uint32_t live_req_ms, held_sent_ms;   /* host: the asker is a player in their game ("Join"), and mine is still in the opening */
    uint32_t held_rx_ms;   /* asker: when the partner last said it is in the opening (0 = not) */
    uint64_t keep_mark; bool keep_wanted, keep_busy, was_up;   /* the partner's save, kept here: wanted (connected / it saved), asked for */
    uint32_t keep_ms, keep_asked_ms; bool keep_once;
    uint32_t up_taken_crc; bool up_taken;   /* host: the RECORD_UP blob already stored (a repeated HEAD / chunk must not store it again) */
};

static void lg(SshdWorld *w, const char *fmt, ...) {
    if (!w->c.log) return;
    char b[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    w->c.log(w->c.user, b);
}
SshdWorld *sshd_world_create(const SshdWorldCfg *cfg) {
    SshdWorld *w = (SshdWorld *)calloc(1, sizeof *w);
    if (w) w->c = *cfg;
    return w;
}
void sshd_world_destroy(SshdWorld *w) {
    if (!w) return;
    for (int i = 0; i < SSHD_XK_COUNT; i++) sshd_xfer_tx_free(&w->tx[i]), sshd_xfer_rx_free(&w->rx[i]);
    free(w);
}
void sshd_world_set_peer(SshdWorld *w, const char *name) {
    memset(w->peer, 0, sizeof w->peer);
    if (name) strncpy(w->peer, name, sizeof w->peer - 1);
}
void sshd_world_stats(const SshdWorld *w, SshdWorldStats *out) { *out = w->st; }

static void path_of(SshdWorld *w, const char *file, char *out, size_t cap) { snprintf(out, cap, "%s/save_0/%s", w->c.save_root, file); }

/* A new game until its first save: the live file holds no place, or still the title's / opening's F405. */
bool sshd_world_in_opening(const uint8_t *data) { return !data[0x531C] || !strncmp((const char *)data + 0x531C, "F405", 5); }
/* A stage name of the game: F000, D003_1, F004r, S200, B101... (before the first save the live file's place may hold nothing) */
bool sshd_world_place_ok(const uint8_t *data) {
    const uint8_t *s = data + 0x531C;
    if (!s[0] || !strchr("FDSB", (char)s[0])) return false;
    for (int i = 1; i < 4; i++) if (s[i] < '0' || s[i] > '9') return false;
    int i = 4;
    if (s[i] >= 'a' && s[i] <= 'z') i++;
    if (s[i] == '_' && s[i + 1] >= '0' && s[i + 1] <= '9') i += 2;
    return s[i] == 0;
}
/* A host that never saved (both just started a new game) has no wiiking2.sav to put the played file into: the container of sshd/docs/save-format.md with four
   empty files. The used file gets a random id in its record, twice, as the game's own saves have. */
static uint8_t *blank_save(int slot, uint64_t seed) {
    uint8_t *f = (uint8_t *)calloc(1, SSHD_SAVE_SIZE);
    if (!f) return NULL;
    memcpy(f, "PROJ", 4);
    f[0x1C] = 43;   /* v1.0.0, the build this is */
    uint8_t *r = f + SSHD_SAVE_REC_OFF + (size_t)slot * SSHD_SAVE_REC_SIZE;
    for (int i = 0; i < 16; i++) seed = seed * 6364136223846793005ull + 1442695040888963407ull, r[i] = r[0x54 + i] = (uint8_t)(seed >> 56);
    for (int i = 0; i < SSHD_SAVE_SLOTS; i++) {
        f[SSHD_SAVE_HDR + (size_t)i * SSHD_SAVE_SLOT_STRIDE + 0x53AD] = 1;   /* empty */
        sshd_save_fix_crc(f, i);
    }
    return f;
}

/* ---- the world blob: the saved file, or that file with the data being played in it */
static void send_world(SshdWorld *w, const uint8_t *live, int slot, uint64_t now_unix) {
    char p[700];
    if (live && !sshd_world_place_ok(live)) {
        lg(w, "the game being played has no place to load into yet (\"%.8s\"): not sent", (const char *)live + 0x531C);
        live = NULL;
    }
    path_of(w, "wiiking2.sav", p, sizeof p);
    int n = 0;
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    if (f && n != (int)SSHD_SAVE_SIZE) free(f), f = NULL, n = 0;   /* not a wiiking2.sav */
    if (!f && live) f = blank_save(slot, now_unix), n = f ? (int)SSHD_SAVE_SIZE : 0;
    if (f && live) {
        uint8_t *d = f + SSHD_SAVE_HDR + (size_t)slot * SSHD_SAVE_SLOT_STRIDE;
        memcpy(d, live, SSHD_SAVE_SLOT_DATA);
        d[0x53AD] = 0;   /* a used file, even if it was never saved */
        for (int i = 0; i < 8; i++) d[8 + i] = (uint8_t)(now_unix >> (8 * i));   /* the newest file: the one that gets booted */
        sshd_save_fix_crc(f, slot);
    }
    uint8_t from[2] = {1, (uint8_t)(live ? 0 : 1)};
    if (w->c.live_state) w->c.send(w->c.user, SSHD_EV_WORLD_FROM, from, sizeof from);
    sshd_xfer_tx_start(&w->tx[SSHD_XK_WORLD], SSHD_XK_WORLD, f, n);
    lg(w, "sending %s (%d bytes packed %u)", !f ? "nothing (no save file yet)" : live ? "the state being played" : "my last save", n, w->tx[SSHD_XK_WORLD].total);
    free(f);
    w->st.worlds_sent++;
}
bool sshd_world_live_wanted(const SshdWorld *w) { return w->live_pending; }
bool sshd_world_offer_live(SshdWorld *w, const uint8_t *data, int slot, uint64_t now_unix, uint32_t now) {
    if (!w->live_pending || !data || slot < 0 || slot >= SSHD_SAVE_SLOTS) return false;
    if (w->live_ingame && sshd_world_in_opening(data)) return w->opening = true, false;   /* never handed over: the asker waits for the first save */
    w->live_pending = false, w->live_sent_ms = now | 1;
    send_world(w, data, slot, now_unix);
    return true;
}
bool sshd_world_fetch_was_save(const SshdWorld *w) { return w->from_save; }
void sshd_world_set_opening(SshdWorld *w, bool opening) { w->opening = opening; }
bool sshd_world_holding(const SshdWorld *w) { return w->live_pending && w->live_ingame && w->opening; }
bool sshd_world_fetch_held(const SshdWorld *w, uint32_t now) { return w->fetching && w->held_rx_ms && now - w->held_rx_ms < 5000; }

/* ---- the partner's last save, kept on this device too */
static void keep_path(const char *root, const char *file, char *out, size_t cap) { snprintf(out, cap, "%s/" SSHD_KEEP_DIR "/%s", root, file); }
void sshd_world_set_keep(SshdWorld *w, uint64_t mark) {
    if (mark && mark != w->keep_mark) w->keep_wanted = true;
    w->keep_mark = mark;
}
static void keep_send(SshdWorld *w, uint32_t have_crc) {   /* my last save, or "nothing newer" */
    SshdXferTx *t = &w->tx[SSHD_XK_KEEP];
    if (t->active && !t->done) return;   /* on its way (the asker repeats itself) */
    char p[700];
    int n = 0;
    path_of(w, "wiiking2.sav", p, sizeof p);
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    bool send = f && n == (int)SSHD_SAVE_SIZE && sshd_crc32(f, (size_t)n, 0) != have_crc;
    sshd_xfer_tx_start(t, SSHD_XK_KEEP, send ? f : NULL, send ? n : 0);
    if (send) w->st.keeps_sent++, lg(w, "sending my last save to be kept on the partner's device too (packed %u)", t->total);
    free(f);
}
static void keep_store(SshdWorld *w) {
    int n = 0, slot = -1, their = -1;
    bool empty;
    char p[760], old[780], dir[700], why[160], info[160];
    uint8_t *f = sshd_xfer_rx_take(&w->rx[SSHD_XK_KEEP], &n, &empty);
    if (!f) return;
    if (!w->keep_mark || sshd_world_join_plan(f, n, -1, &slot, &their, why, sizeof why)) { lg(w, "the partner's save is not kept: %s", w->keep_mark ? why : "not one adventure"); free(f); return; }
    snprintf(dir, sizeof dir, "%s/" SSHD_KEEP_DIR, w->c.save_root);
    sshd_make_dirs(dir);
    keep_path(w->c.save_root, "world.sav", p, sizeof p), snprintf(old, sizeof old, "%s.1", p);
    int on = 0;
    uint8_t *o = sshd_file_read(p, &on, SSHD_SAVE_SIZE_MAX);
    if (o) sshd_file_write(old, o, (size_t)on);
    free(o);
    bool ok = !sshd_file_write(p, f, (size_t)n);
    keep_path(w->c.save_root, "info.txt", p, sizeof p);
    int k = snprintf(info, sizeof info, "%llx %lld %s\n", (unsigned long long)w->keep_mark, (long long)time(NULL), w->peer);
    ok = ok && !sshd_file_write(p, (const uint8_t *)info, (size_t)k);
    if (ok) w->st.keeps_stored++;
    lg(w, ok ? "%s's last save is kept here too (story step %d)" : "%s's last save could NOT be kept here (step %d)", w->peer[0] ? w->peer : "the partner", their);
    free(f);
}
static void keep_tick(SshdWorld *w, uint32_t now, bool up) {
    if (up && !w->was_up) w->keep_wanted = true;
    w->was_up = up;
    if (!up) { w->keep_busy = false; return; }
    if (w->keep_busy) {
        if (w->rx[SSHD_XK_KEEP].active && w->rx[SSHD_XK_KEEP].done) { w->keep_busy = false; keep_store(w); return; }
        if (now - w->keep_ms > 120000) { w->keep_busy = false; return; }   /* (an older program does not answer) */
        if (w->rx[SSHD_XK_KEEP].active || now - w->keep_asked_ms < 5000) return;
    } else {
        if (!w->keep_wanted || !w->keep_mark || w->fetching || (w->keep_once && now - w->keep_ms < SSHD_KEEP_EVERY_MS)) return;
        w->keep_wanted = false, w->keep_busy = w->keep_once = true, w->keep_ms = now;
        sshd_xfer_rx_free(&w->rx[SSHD_XK_KEEP]);
    }
    char p[760];
    int n = 0;
    keep_path(w->c.save_root, "world.sav", p, sizeof p);
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    uint32_t crc = f ? sshd_crc32(f, (size_t)n, 0) : 0;
    free(f);
    SshdKeepInfo k;
    if (!sshd_keep_info(w->c.save_root, &k) || k.mark != w->keep_mark) crc = 0;   /* (of another adventure: the same file must be noted anew) */
    uint8_t q[32] = {1, 8, (uint8_t)w->c.role};
    strncpy((char *)q + 4, w->c.name, SSHD_REC_NAME - 1);
    for (int i = 0; i < 4; i++) q[28 + i] = (uint8_t)(crc >> (8 * i));
    w->c.send(w->c.user, SSHD_EV_WORLD_REQ, q, sizeof q);
    w->keep_asked_ms = now;
}
static int newest_step(const char *dir) {   /* the story step of this folder's file saved last */
    char p[760], why[160];
    int n = 0, slot = -1, step = -1;
    snprintf(p, sizeof p, "%s/save_0/wiiking2.sav", dir);
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    if (!f || sshd_world_join_plan(f, n, -1, &slot, &step, why, sizeof why)) step = -1;
    free(f);
    return step;
}
bool sshd_keep_info(const char *dir, SshdKeepInfo *k) {
    char p[760], why[160];
    memset(k, 0, sizeof *k);
    k->slot = k->their_step = k->my_step = -1;
    keep_path(dir, "info.txt", p, sizeof p);
    FILE *t = fopen(p, "rb");
    if (!t) return false;
    unsigned long long mark = 0;
    int got = fscanf(t, "%llx %lld %23[^\n]", &mark, &k->when, k->partner);
    fclose(t);
    if (got < 2 || !mark) return false;
    k->mark = mark;
    int n = 0;
    keep_path(dir, "world.sav", p, sizeof p);
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    bool ok = f && !sshd_world_join_plan(f, n, -1, &k->slot, &k->their_step, why, sizeof why);
    free(f);
    if (ok) k->my_step = newest_step(dir);
    return ok;
}
bool sshd_keep_is_further(const SshdKeepInfo *k) { return k->slot >= 0 && k->their_step > k->my_step; }
int sshd_keep_use(const char *dir, const char *name, int role, int *slot, char *how, size_t cap) {
    SshdKeepInfo k;
    char p[760];
    int n = 0, src = 0;
    if (!sshd_keep_info(dir, &k)) { snprintf(how, cap, "no shared adventure is kept in this save"); return -1; }
    keep_path(dir, "world.sav", p, sizeof p);
    uint8_t *f = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    int rc = f ? sshd_world_compose_save(dir, name, role, f, n, NULL, 0, &src, how, cap) : -1;
    free(f);
    *slot = k.slot;
    return rc;
}
bool sshd_keep_items_read(const char *dir, uint64_t *mark, int16_t step[SSHD_KEEP_ITEMS]) {
    char p[760];
    for (int i = 0; i < SSHD_KEEP_ITEMS; i++) step[i] = -1;
    keep_path(dir, "items.txt", p, sizeof p);
    FILE *f = fopen(p, "rb");
    unsigned long long m = 0;
    if (!f) return false;
    if (fscanf(f, "%llx", &m) != 1) m = 0;
    int id, st;
    while (m && fscanf(f, "%d %d", &id, &st) == 2) if (id >= 0 && id < SSHD_KEEP_ITEMS && st >= 0 && st <= SSHD_STORY_MAX_STEP) step[id] = (int16_t)st;
    fclose(f);
    *mark = m;
    return m != 0;
}
bool sshd_keep_items_write(const char *dir, uint64_t mark, const int16_t step[SSHD_KEEP_ITEMS]) {
    static char b[SSHD_KEEP_ITEMS * 12 + 40];
    char p[760];
    snprintf(p, sizeof p, "%s/" SSHD_KEEP_DIR, dir);
    sshd_make_dirs(p);
    int n = snprintf(b, sizeof b, "%llx\n", (unsigned long long)mark);
    for (int i = 0; i < SSHD_KEEP_ITEMS; i++) if (step[i] >= 0) n += snprintf(b + n, sizeof b - (size_t)n, "%d %d\n", i, step[i]);
    keep_path(dir, "items.txt", p, sizeof p);
    return !sshd_file_write(p, (const uint8_t *)b, (size_t)n);
}

/* ---- host: a request */
static void host_request(SshdWorld *w, const uint8_t *d, int len, uint32_t now) {
    if (len < 28 || d[0] != 1) return;
    char name[SSHD_REC_NAME] = {0};
    memcpy(name, d + 4, SSHD_REC_NAME - 1);
    const char *key = w->peer[0] ? w->peer : name;
    int want = d[1];
    w->st.reqs++;
    if (want & 8) keep_send(w, len >= 32 ? (uint32_t)d[28] | (uint32_t)d[29] << 8 | (uint32_t)d[30] << 16 | (uint32_t)d[31] << 24 : 0);
    if (want & 1) {
        w->live_ingame = (want & 4) != 0, w->live_req_ms = now;
        if (!w->c.live_state) send_world(w, NULL, 0, 0);
        else if (!w->live_pending && !(w->live_sent_ms && now - w->live_sent_ms < 10000 && !w->tx[SSHD_XK_WORLD].done)) {   /* (the asker repeats itself until the blob starts) */
            w->live_pending = true, w->live_since = now;
            lg(w, "world request from %s: waiting for a calm moment to take the state being played", key);
        }
    }
    if (want & 2) {
        int n = 0;
        uint64_t stamp = 0;
        uint8_t *r = w->c.host ? sshd_store_get(w->c.save_root, key, &n, &stamp) : NULL;   /* (a guest keeps no records: the host's own items come from its own save) */
        sshd_xfer_tx_start(&w->tx[SSHD_XK_RECORD], SSHD_XK_RECORD, r, n);
        w->st.record_sends++;
        lg(w, "record request from %s: %s", key, r ? "sending the stored record" : "no record stored for this name");
        free(r);
    }
}

static void host_record_in(SshdWorld *w) {
    int n = 0;
    bool empty;
    uint8_t *r = sshd_xfer_rx_take(&w->rx[SSHD_XK_RECORD_UP], &n, &empty);
    SshdRecInfo ri;
    if (!r) return;
    const char *key = w->peer[0] ? w->peer : NULL;
    if (!sshd_record_parse(r, n, &ri)) { w->st.records_rejected++; lg(w, "record from the partner is invalid: dropped"); free(r); return; }
    if (!key) key = ri.name;
    int rc = sshd_store_put(w->c.save_root, key, r, n);
    if (rc == 0) w->st.records_stored++, w->st.last_stored_stamp = ri.stamp, lg(w, "stored %s's record (%d bytes, files mask %x, saved at %llu)", key, n, ri.slot_mask, (unsigned long long)ri.stamp);
    else if (rc == 1) lg(w, "%s's record is older than the stored one: kept the stored one", key);
    else w->st.records_rejected++, lg(w, "could not store %s's record", key);
    free(r);
}

/* ---- guest: upload my record */
static void guest_upload(SshdWorld *w, bool force) {
    char p[700];
    path_of(w, "wiiking2.sav", p, sizeof p);
    int n = 0, sn = 0;
    uint8_t *sav = sshd_file_read(p, &n, SSHD_SAVE_SIZE_MAX);
    if (!sav || n != (int)SSHD_SAVE_SIZE) { free(sav); return; }
    path_of(w, "skip.dat", p, sizeof p);
    uint8_t *skip = sshd_file_read(p, &sn, 4096);
    uint8_t rec[SSHD_REC_MAX];
    int rn = sshd_record_build(sav, skip, sn, w->c.name, w->c.role, 0, rec, sizeof rec);
    free(sav), free(skip);
    if (rn < 0) return;
    uint32_t crc = (uint32_t)rec[rn - 4] | (uint32_t)rec[rn - 3] << 8 | (uint32_t)rec[rn - 2] << 16 | (uint32_t)rec[rn - 1] << 24;   /* the record's own CRC field (a CRC over the whole record would be a constant) */
    SshdXferTx *t = &w->tx[SSHD_XK_RECORD_UP];
    if (t->active && !t->done && w->cur_up_crc == crc) { w->st.upload_skips++; return; }   /* this very record is on its way */
    if (w->have_up_crc && w->last_up_crc == crc && !force) { w->st.upload_skips++; return; }
    if (w->have_up_crc && w->last_up_crc == crc && !(t->active && !t->done)) { w->st.upload_skips++; return; }   /* the host has it: even a forced upload has nothing new */
    if (sshd_xfer_tx_start(t, SSHD_XK_RECORD_UP, rec, rn)) {
        w->cur_up_crc = crc, w->st.uploads++;
        lg(w, "uploading my record to the host (%d bytes)", rn);
    }
}

bool sshd_world_on_event(SshdWorld *w, uint16_t type, const uint8_t *d, int len, uint32_t now) {
    switch (type) {
    case SSHD_EV_WORLD_REQ:
        /* (a guest answers too: "Join <partner> here" of a host that is behind in the story takes the guest's world. It gives its save file, it never takes one unasked.) */
        host_request(w, d, len, now);
        return true;
    case SSHD_EV_XFER_HEAD: case SSHD_EV_XFER_DATA: {
        if (len < 6 || d[0] != 1) return false;
        int kind = d[1];
        bool ok = (w->c.host && kind == SSHD_XK_RECORD_UP) || (w->fetching && (kind == SSHD_XK_WORLD || kind == SSHD_XK_RECORD)) || (kind == SSHD_XK_KEEP && (w->keep_busy || w->rx[kind].active));   /* a world only while I asked for one */
        if (!ok) return true;   /* ours but unwanted: dropped */
        SshdXferRx *r = &w->rx[kind];
        bool b = type == SSHD_EV_XFER_HEAD ? sshd_xfer_rx_on_head(r, d, len, now, w->c.send, w->c.user) : sshd_xfer_rx_on_data(r, d, len, now, w->c.send, w->c.user);
        if (b && w->c.host && r->done && kind == SSHD_XK_RECORD_UP && !(w->up_taken && w->up_taken_crc == r->crc)) w->up_taken = true, w->up_taken_crc = r->crc, host_record_in(w);
        return b;
    }
    case SSHD_EV_XFER_ACK: {
        if (len < 12 || d[0] != 1 || d[1] >= SSHD_XK_COUNT) return false;
        SshdXferTx *t = &w->tx[d[1]];
        bool wasdone = t->done;
        bool b = sshd_xfer_tx_on_ack(t, d, len);
        if (b && !wasdone && t->done && !w->c.host && d[1] == SSHD_XK_RECORD_UP) w->last_up_crc = w->cur_up_crc, w->have_up_crc = true, lg(w, "the host has my record");
        return b;
    }
    case SSHD_EV_WORLD_FROM:
        if (len < 2 || d[0] != 1) return false;
        if (w->fetching) w->from_save = d[1] == 1, w->held_rx_ms = d[1] == 2 ? now | 1 : 0;
        return true;
    case SSHD_EV_SAVED:
        if (len < 12) return false;
        w->st.saved_rx++;
        lg(w, "%s saved their game", d[1] ? "the guest" : "the host");
        w->keep_wanted = true;
        if (!w->c.host && d[1] == 0) w->upload_wanted = true;   /* the host saved: send my newest record so it is in the host's store for this save */
        return true;
    default: return false;
    }
}

void sshd_world_tick(SshdWorld *w, uint32_t now, bool up) {
    for (int k = 0; k < SSHD_XK_COUNT; k++) {
        sshd_xfer_tx_tick(&w->tx[k], now, w->c.send, w->c.user);
        if (w->rx[k].active && !w->rx[k].done) sshd_xfer_rx_tick(&w->rx[k], now, w->c.send, w->c.user);
    }
    keep_tick(w, now, up);
    if (w->live_pending && up && w->opening) {
        if (!w->live_ingame) w->live_pending = false, send_world(w, NULL, 0, 0);   /* a fetch from the start screen: it starts its own game and is never held */
        else if (now - w->live_req_ms > 6000) w->live_pending = false;   /* the asker stopped asking (cancelled) */
        else {
            w->live_since = now;   /* the wait for a calm moment starts when the opening is over */
            uint8_t held[2] = {1, 2};
            if ((!w->held_sent_ms || now - w->held_sent_ms > 1000) && w->c.send(w->c.user, SSHD_EV_WORLD_FROM, held, sizeof held)) w->held_sent_ms = now | 1;
        }
    }
    if (w->live_pending && (!up || now - w->live_since >= SSHD_LIVE_WAIT_MS)) {
        w->live_pending = false;
        if (up) send_world(w, NULL, 0, 0);   /* no calm moment: the last save, and it says so */
    }
    if (w->fetching && !w->fetch_failed) {   /* keep asking until the host answers (the request is a plain event: the link resends it, but a host that was not up yet drops it) */
        bool answered = w->rx[SSHD_XK_WORLD].active && w->rx[SSHD_XK_RECORD].active;
        if (!answered && (!w->req_ms || now - w->req_ms > 1500) && up) {
            /* 1: the world, 2: my record, only what has not started to arrive (a long wait must not fetch the record again every 1.5 s); 4: I am in my game ("Join"), not at the start screen */
            uint8_t want = (uint8_t)((w->rx[SSHD_XK_WORLD].active ? 0 : 1) | (w->rx[SSHD_XK_RECORD].active ? 0 : 2) | (w->c.live_state ? 4 : 0));
            uint8_t q[28] = {1, want, (uint8_t)w->c.role};
            strncpy((char *)q + 4, w->c.name, SSHD_REC_NAME - 1);
            if (w->c.send(w->c.user, SSHD_EV_WORLD_REQ, q, sizeof q)) w->req_ms = now | 1;
        }
        return;
    }
    if (w->c.host) return;
    if (!up) return;
    if (!w->upload_ms) w->upload_ms = now | 1, w->upload_wanted = true;   /* just connected */
    if (w->upload_wanted || now - w->upload_ms > 30000) {
        w->upload_wanted = false, w->upload_ms = now | 1;
        guest_upload(w, false);
    }
}

void sshd_world_local_saved(SshdWorld *w, uint32_t now) {
    uint8_t s[12] = {1, (uint8_t)(w->c.host ? 0 : 1)};
    if (w->c.send(w->c.user, SSHD_EV_SAVED, s, sizeof s)) w->saved_sent_ms = now;
    if (!w->c.host) { guest_upload(w, true); w->upload_ms = now | 1; }
}

void sshd_world_fetch_begin(SshdWorld *w, uint32_t now) {
    (void)now;
    for (int i = 0; i < SSHD_XK_COUNT; i++) if (i != SSHD_XK_KEEP) sshd_xfer_rx_free(&w->rx[i]);
    w->fetching = true, w->fetch_failed = false, w->req_ms = 0, w->from_save = false, w->held_rx_ms = 0;
}
void sshd_world_fetch_end(SshdWorld *w) { w->fetching = false; }
int sshd_world_fetch_state(SshdWorld *w, float *progress) {
    if (progress) *progress = 0;
    if (!w->fetching) return SSHD_FETCH_IDLE;
    SshdXferRx *a = &w->rx[SSHD_XK_WORLD], *b = &w->rx[SSHD_XK_RECORD];
    if (progress) *progress = (sshd_xfer_rx_progress(a) * 0.9f + sshd_xfer_rx_progress(b) * 0.1f);
    if (a->active && b->active && a->done && b->done) { if (progress) *progress = 1; return SSHD_FETCH_DONE; }
    if (a->active || b->active) return SSHD_FETCH_RECEIVING;
    return SSHD_FETCH_ASKING;
}
void sshd_world_fetch_result(SshdWorld *w, uint8_t **world, int *wn, uint8_t **rec, int *rn) {
    bool e;
    *world = sshd_xfer_rx_take(&w->rx[SSHD_XK_WORLD], wn, &e);
    *rec = sshd_xfer_rx_take(&w->rx[SSHD_XK_RECORD], rn, &e);
}

int sshd_world_compose_save(const char *dir, const char *name, int role, uint8_t *world, int wn, const uint8_t *host_rec, int hrn, int *source, char *how, size_t cap) {
    char sav[800], skp[800], bak[820], sd[800];
    snprintf(sav, sizeof sav, "%s/save_0/wiiking2.sav", dir), snprintf(skp, sizeof skp, "%s/save_0/skip.dat", dir), snprintf(bak, sizeof bak, "%s.before-fetch", sav);
    snprintf(sd, sizeof sd, "%s/save_0", dir);
    *source = 0;
    if (wn != (int)SSHD_SAVE_SIZE) { snprintf(how, cap, "the host's file is not a save (%d bytes)", wn); return -1; }
    sshd_make_dirs(sd);
    int on = 0, skn = 0;
    uint8_t *old = sshd_file_read(sav, &on, SSHD_SAVE_SIZE_MAX), *oskip = sshd_file_read(skp, &skn, 4096);
    uint8_t local[SSHD_REC_MAX];
    int ln = -1;
    if (old && on == (int)SSHD_SAVE_SIZE) ln = sshd_record_build(old, oskip, skn, name, role, 0, local, sizeof local);
    SshdRecInfo hi, li;
    bool have_h = host_rec && hrn > 0 && sshd_record_parse(host_rec, hrn, &hi);
    bool have_l = ln > 0 && sshd_record_parse(local, ln, &li);
    const uint8_t *use = NULL;
    int un = 0, rc = 0;
    const char *msg;
    if (have_h && (!have_l || hi.stamp >= li.stamp)) use = host_rec, un = hrn, *source = 1, msg = "your items come from the host's record of you";
    else if (have_l) use = local, un = ln, *source = 2, msg = "your items come from your last session on this device (the host had no newer record)";
    else msg = "new here: you start with the host's file (your own items and chests build up as you play)";
    uint8_t skip_out[SSHD_SKIP_SIZE];
    int sk = 0;
    if (use && sshd_record_apply(world, use, un, skip_out, &sk) < 0) { snprintf(how, cap, "the record could not be applied"); rc = -1; goto out; }
    if (use) {   /* the file that is about to be booted keeps this player's things even when theirs is in another file */
        int boot = -1, their = -1;
        char why[96];
        if (!sshd_world_join_plan(world, wn, -1, &boot, &their, why, sizeof why)) {
            int mine = -1;   /* the file this player saved last on this device is the game they are playing */
            SshdSave os;
            if (old && on == (int)SSHD_SAVE_SIZE && !sshd_save_parse(old, (size_t)on, &os))
                for (int i = 0; i < SSHD_SAVE_SLOTS; i++)
                    if (os.slot[i].used && os.slot[i].checksum_ok && (mine < 0 || os.slot[i].saved_unix >= os.slot[mine].saved_unix)) mine = i;
            if (mine < 0 || sshd_record_put_slot(world, use, un, mine, boot) != 1) sshd_record_fill_slot(world, use, un, boot);
        }
    }
    if (old) {   /* two generations: a second "Join" must not be the end of the save from before the first */
        char bak2[830];
        snprintf(bak2, sizeof bak2, "%s.2", bak);
        int pn = 0;
        uint8_t *prev = sshd_file_read(bak, &pn, SSHD_SAVE_SIZE_MAX);
        if (prev) sshd_file_write(bak2, prev, (size_t)pn);
        free(prev);
        if (sshd_file_write(bak, old, (size_t)on)) { snprintf(how, cap, "your save could not be backed up, so it was left as it is"); rc = -1; goto out; }
    }
    if (sshd_file_write(sav, world, (size_t)wn)) { snprintf(how, cap, "cannot write %s", sav); rc = -1; goto out; }
    if (sk > 0) sshd_file_write(skp, skip_out, (size_t)sk);
    snprintf(how, cap, "%s", msg);
out:
    free(old), free(oskip);
    return rc;
}

int sshd_world_join_plan(const uint8_t *world, int wn, int my_step, int *slot, int *their_step, char *why, size_t cap) {
    SshdSave sv;
    *slot = -1, *their_step = -1;
    if (!world || wn != (int)SSHD_SAVE_SIZE || sshd_save_parse(world, (size_t)wn, &sv)) { snprintf(why, cap, "your partner has not saved a game yet"); return -1; }
    for (int i = 0; i < SSHD_SAVE_SLOTS; i++)   /* the file saved last (the same time: the autosave, which the game writes after the file) */
        if (sv.slot[i].used && sv.slot[i].checksum_ok && (*slot < 0 || sv.slot[i].saved_unix >= sv.slot[*slot].saved_unix)) *slot = i;
    if (*slot < 0) { snprintf(why, cap, "your partner's save has no game in it yet"); return -1; }
    *their_step = sshd_story_step_of_slot(world + SSHD_SAVE_HDR + (size_t)*slot * SSHD_SAVE_SLOT_STRIDE);
    if (my_step >= 0 && *their_step < my_step) {
        snprintf(why, cap, "your partner's last save is from before where you are in the story (%s): they need to save first", sshd_story_step_name(*their_step));
        return -2;
    }
    snprintf(why, cap, "ok");
    return 0;
}
