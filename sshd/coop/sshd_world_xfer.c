/* sshd_world_xfer.c - see sshd_world_xfer.h */
#include "sshd_world_xfer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir((p), 0755)
#endif

#include "sshd_flags.h"
#include "../stream/sshd_save.h"

/* ================================================================== RLE */
int sshd_rle_pack(const uint8_t *in, int n, uint8_t *out, int cap) {
    int o = 0, i = 0, lit = -1;   /* lit: index in out of the open literal block's control byte, -1 = none */
    while (i < n) {
        int run = 1;
        while (i + run < n && in[i + run] == in[i] && run < 131) run++;
        if (run >= 4) {
            if (o + 2 > cap) return -1;
            out[o++] = (uint8_t)(128 + run - 4), out[o++] = in[i];
            lit = -1, i += run;
        } else {
            if (lit < 0 || out[lit] == 127) {
                if (o + 2 > cap) return -1;
                lit = o, out[o++] = 0, out[o++] = in[i++];
            } else {
                if (o + 1 > cap) return -1;
                out[o++] = in[i++];
                out[lit]++;
            }
        }
    }
    return o;
}
int sshd_rle_unpack(const uint8_t *in, int n, uint8_t *out, int cap) {
    int i = 0, o = 0;
    while (i < n) {
        uint8_t c = in[i++];
        if (c < 128) {
            int k = c + 1;
            if (i + k > n || o + k > cap) return -1;
            memcpy(out + o, in + i, (size_t)k), o += k, i += k;
        } else {
            int k = c - 128 + 4;
            if (i >= n || o + k > cap) return -1;
            memset(out + o, in[i++], (size_t)k), o += k;
        }
    }
    return o;
}

/* ================================================================== the record */
/* Slot-relative byte ranges that belong to the PLAYER (everything the world regions of sshd_flags.c are not). Layout: the decomp's SaveFile (save_file.h),
 * same size as SSHD's (0x53c0). Checked against real SSHD saves: health 24 / 24 at 0x5302, B item / pouch slots at 0x53ae, name UTF-16LE at 0x8d4. The pouch
 * and item-check arrays are the decomp's, not yet seen filled on SSHD. Personal STORY flags (shop marks) are NOT here: the story flags are a packed set whose
 * layout comes from tables in game memory (sshd/docs/coop-world-save.md). */
const SshdPersonalRange sshd_personal_ranges[] = {
    {0x07c0, 0x0110, "adventure pouch + item check items"},
    {0x08d4, 0x0010, "file name (8 x UTF-16)"},
    {0x09e4, 0x0080, "item flags (what I own)"},
    {0x2a64, 0x0500, "chest flags (each chest opens once for each player)"},
    {0x52f4, 0x000c, "potion timers"},
    {0x5302, 0x0006, "hearts: capacity, (unused), current"},
    {0x53ae, 0x0005, "equipped B item, last used pouch slot, shield slot, dowsing slot"},
};
const int sshd_personal_range_count = (int)(sizeof sshd_personal_ranges / sizeof sshd_personal_ranges[0]);

#define REC_HDR 44
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static unsigned get16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }
static const uint8_t *slot_ptr(const uint8_t *f, int s) { return f + SSHD_SAVE_HDR + (size_t)s * SSHD_SAVE_SLOT_STRIDE; }

int sshd_record_build(const uint8_t *sav, const uint8_t *skip, int skip_len, const char *name, int role, uint64_t stamp, uint8_t *out, int cap) {
    SshdSave p;
    if (sshd_save_parse(sav, SSHD_SAVE_SIZE, &p)) return -1;
    int mask = 0, nslots = 0;
    uint64_t newest = 0;
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++)
        if (p.slot[s].used && p.slot[s].checksum_ok) {
            mask |= 1 << s, nslots++;
            if (p.slot[s].saved_unix > newest) newest = p.slot[s].saved_unix;
        }
    if (!mask) return -1;
    if (skip_len < 0 || skip_len > SSHD_SKIP_SIZE || !skip) skip_len = 0;
    int nr = sshd_personal_range_count, per = 0;
    for (int i = 0; i < nr; i++) per += (int)sshd_personal_ranges[i].size;
    int len = REC_HDR + 4 * nr + nslots * per + 2 + skip_len + 4;
    if (len > cap) return -1;
    memset(out, 0, (size_t)len);
    memcpy(out, "SSRC", 4);
    put16(out + 4, SSHD_REC_VERSION);
    if (name) strncpy((char *)out + 8, name, SSHD_REC_NAME - 1);
    out[32] = (uint8_t)role, out[33] = (uint8_t)mask, out[34] = (uint8_t)nr;
    put64(out + 36, stamp ? stamp : newest);
    uint8_t *w = out + REC_HDR;
    for (int i = 0; i < nr; i++) put16(w, sshd_personal_ranges[i].off), put16(w + 2, sshd_personal_ranges[i].size), w += 4;
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++)
        if (mask >> s & 1)
            for (int i = 0; i < nr; i++) memcpy(w, slot_ptr(sav, s) + sshd_personal_ranges[i].off, sshd_personal_ranges[i].size), w += sshd_personal_ranges[i].size;
    put16(w, (unsigned)skip_len), w += 2;
    if (skip_len) memcpy(w, skip, (size_t)skip_len), w += skip_len;
    put32(w, sshd_crc32(out, (size_t)(w - out), 0));
    return (int)(w + 4 - out);
}

/* the ranges of a record, validated; fills off/size (nr <= 16) */
static bool rec_ranges(const uint8_t *rec, int len, int *nr, uint32_t off[16], uint32_t size[16], int *per) {
    int n = rec[34];
    if (n < 1 || n > 16 || len < REC_HDR + 4 * n + 2 + 4) return false;
    *per = 0;
    for (int i = 0; i < n; i++) {
        off[i] = get16(rec + REC_HDR + 4 * i), size[i] = get16(rec + REC_HDR + 4 * i + 2);
        if (!size[i] || off[i] + size[i] > SSHD_SAVE_SLOT_DATA) return false;
        for (int r = 0; r < sshd_save_region_count; r++)   /* a record can never touch the world */
            if (sshd_save_regions[r].world && off[i] < sshd_save_regions[r].off + sshd_save_regions[r].size && sshd_save_regions[r].off < off[i] + size[i]) return false;
        *per += (int)size[i];
    }
    *nr = n;
    return true;
}

bool sshd_record_parse(const uint8_t *rec, int len, SshdRecInfo *info) {
    if (!rec || len < REC_HDR + 6 || len > SSHD_REC_MAX || memcmp(rec, "SSRC", 4) || get16(rec + 4) != SSHD_REC_VERSION) return false;
    if (get32(rec + len - 4) != sshd_crc32(rec, (size_t)len - 4, 0)) return false;
    int nr, per;
    uint32_t off[16], size[16];
    if (!rec_ranges(rec, len, &nr, off, size, &per)) return false;
    int mask = rec[33], ns = 0;
    if (mask & ~0xf) return false;
    for (int s = 0; s < 4; s++) ns += mask >> s & 1;
    int p = REC_HDR + 4 * nr + ns * per;
    if (p + 2 + 4 > len) return false;
    int sk = (int)get16(rec + p);
    if (sk > SSHD_SKIP_SIZE || p + 2 + sk + 4 != len) return false;
    if (info) {
        memset(info, 0, sizeof *info);
        memcpy(info->name, rec + 8, SSHD_REC_NAME - 1);
        info->role = rec[32], info->slot_mask = (uint8_t)mask, info->stamp = get64(rec + 36), info->skip_len = sk;
    }
    return true;
}

int sshd_record_apply(uint8_t *world, const uint8_t *rec, int len, uint8_t *skip_out, int *skip_len) {
    SshdRecInfo ri;
    SshdSave p;
    if (skip_len) *skip_len = 0;
    if (!sshd_record_parse(rec, len, &ri) || sshd_save_parse(world, SSHD_SAVE_SIZE, &p)) return -1;
    int nr, per;
    uint32_t off[16], size[16];
    rec_ranges(rec, len, &nr, off, size, &per);
    const uint8_t *r = rec + REC_HDR + 4 * nr;
    int n = 0;
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++) {
        if (!(ri.slot_mask >> s & 1)) continue;
        if (p.slot[s].used) {
            uint8_t *d = world + SSHD_SAVE_HDR + (size_t)s * SSHD_SAVE_SLOT_STRIDE;
            const uint8_t *q = r;
            for (int i = 0; i < nr; i++) memcpy(d + off[i], q, size[i]), q += size[i];
            sshd_save_fix_crc(world, s);
            n++;
        }
        r += per;
    }
    if (ri.skip_len && skip_out) memcpy(skip_out, r + 2, (size_t)ri.skip_len), *skip_len = ri.skip_len;
    return n;
}

/* A record is kept by file number, but the file that is about to be booted is the HOST's choice. Without these two the player would be given what the record has
   under that number: the host's things when it has none (seen on devices: 4 hearts and 184 rupees became the host's 20 and 9900), or those of an
   old, other game of their own. put_slot: the record's file `from` goes into the world's file `to`; 1 = done, 0 = the record has no file `from` or `to` is not
   used, -1 = bad input. fill_slot: when the record has no file of that number, its first one (the autosave last) stands in. */
int sshd_record_put_slot(uint8_t *world, const uint8_t *rec, int len, int from, int to) {
    SshdRecInfo ri;
    SshdSave p;
    if (from < 0 || from >= SSHD_SAVE_SLOTS || to < 0 || to >= SSHD_SAVE_SLOTS || !sshd_record_parse(rec, len, &ri) || sshd_save_parse(world, SSHD_SAVE_SIZE, &p)) return -1;
    if (!(ri.slot_mask >> from & 1) || !p.slot[to].used) return 0;
    int nr, per;
    uint32_t off[16], size[16];
    rec_ranges(rec, len, &nr, off, size, &per);
    const uint8_t *q = rec + REC_HDR + 4 * nr;   /* (the files follow in number order) */
    for (int s = 0; s < from; s++) if (ri.slot_mask >> s & 1) q += per;
    uint8_t *d = world + SSHD_SAVE_HDR + (size_t)to * SSHD_SAVE_SLOT_STRIDE;
    for (int i = 0; i < nr; i++) memcpy(d + off[i], q, size[i]), q += size[i];
    sshd_save_fix_crc(world, to);
    return 1;
}
int sshd_record_fill_slot(uint8_t *world, const uint8_t *rec, int len, int slot) {
    SshdRecInfo ri;
    if (slot < 0 || slot >= SSHD_SAVE_SLOTS || !sshd_record_parse(rec, len, &ri)) return -1;
    if (ri.slot_mask >> slot & 1) return 0;
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++) if (ri.slot_mask >> s & 1) return sshd_record_put_slot(world, rec, len, s, slot);
    return 0;
}

/* ================================================================== the store */
void sshd_store_safe_name(const char *name, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(name ? name : ""); *p && o + 3 < cap && o < 60; p++) {
        unsigned c = *p;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, cap - o, "%%%02x", c);
    }
    if (!o) out[o++] = '_';
    out[o] = 0;
}
static void store_path(const char *dir, const char *name, const char *ext, char *out, size_t cap) {
    char safe[200];
    sshd_store_safe_name(name, safe, sizeof safe);
    snprintf(out, cap, "%s/coop_players/%s.%s", dir, safe, ext);
}
uint8_t *sshd_file_read(const char *path, int *n, int maxn) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = NULL;
    if (len > 0 && len <= maxn && (b = (uint8_t *)malloc((size_t)len)) && fread(b, 1, (size_t)len, f) != (size_t)len) free(b), b = NULL;
    fclose(f);
    if (b) *n = (int)len;
    return b;
}
int sshd_file_write(const char *path, const uint8_t *b, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = fwrite(b, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return -1; }
    remove(path);
    return rename(tmp, path) == 0 ? 0 : -1;
}
void sshd_make_dirs(const char *path) {
    char t[1100];
    snprintf(t, sizeof t, "%s", path);
    for (char *q = t + 1; *q; q++)
        if ((*q == '/' || *q == '\\') && q[-1] != ':') { char c = *q; *q = 0; MKDIR(t); *q = c; }
    MKDIR(t);
}
uint8_t *sshd_store_get(const char *dir, const char *name, int *len, uint64_t *stamp) {
    char p[1100];
    store_path(dir, name, "rec", p, sizeof p);
    int n = 0;
    uint8_t *b = sshd_file_read(p, &n, SSHD_REC_MAX);
    SshdRecInfo ri;
    if (!b) return NULL;
    if (!sshd_record_parse(b, n, &ri)) { free(b); return NULL; }
    *len = n;
    if (stamp) *stamp = ri.stamp;
    return b;
}
int sshd_store_put(const char *dir, const char *name, const uint8_t *rec, int len) {
    SshdRecInfo ri, old;
    if (!sshd_record_parse(rec, len, &ri)) return -1;
    char p[1100];
    snprintf(p, sizeof p, "%s/coop_players", dir);
    MKDIR(p);
    int on = 0;
    uint8_t *o = sshd_store_get(dir, name, &on, NULL);
    if (o) {
        bool newer = sshd_record_parse(o, on, &old) && old.stamp > ri.stamp;
        free(o);
        if (newer) return 1;
    }
    store_path(dir, name, "rec", p, sizeof p);
    if (sshd_file_write(p, rec, (size_t)len)) return -1;
    char ts[48];
    int tn = snprintf(ts, sizeof ts, "%llu\n", (unsigned long long)ri.stamp);
    store_path(dir, name, "ts", p, sizeof p);
    sshd_file_write(p, (const uint8_t *)ts, (size_t)tn);
    return 0;
}

/* ================================================================== blob transfer */
#define WINDOW 32
#define RTO_MS 300
static int nchunks_of(uint32_t total) { return (int)((total + SSHD_XFER_CHUNK - 1) / SSHD_XFER_CHUNK); }

bool sshd_xfer_tx_start(SshdXferTx *t, int kind, const uint8_t *raw, int n) {
    sshd_xfer_tx_free(t);
    memset(t, 0, sizeof *t);
    t->kind = kind;
    if (n > 0 && raw) {
        uint8_t *pk = (uint8_t *)malloc((size_t)n + (size_t)n / 100 + 16);
        if (!pk) return false;
        int pn = sshd_rle_pack(raw, n, pk, n + n / 100 + 16);
        if (pn <= 0 || pn > SSHD_XFER_MAX) { free(pk); return false; }
        t->data = pk, t->total = (uint32_t)pn, t->crc = sshd_crc32(pk, (size_t)pn, 0), t->id = (uint16_t)(t->crc & 0xffff);
        t->nchunks = nchunks_of(t->total);
        t->acked = (uint8_t *)calloc((size_t)t->nchunks, 1);
        t->sent_ms = (uint32_t *)calloc((size_t)t->nchunks, sizeof(uint32_t));
        if (!t->acked || !t->sent_ms) { sshd_xfer_tx_free(t); return false; }
    }
    t->active = true;
    return true;
}
void sshd_xfer_tx_free(SshdXferTx *t) {
    free(t->data), free(t->acked), free(t->sent_ms);
    memset(t, 0, sizeof *t);
}
static void send_head(SshdXferTx *t, uint32_t now, SshdXferSend send, void *u) {
    uint8_t h[12] = {1, (uint8_t)t->kind};
    put16(h + 2, t->id), put32(h + 4, t->total), put32(h + 8, t->crc);
    if (send(u, SSHD_EV_XFER_HEAD, h, sizeof h)) t->head_ms = now | 1;
}
void sshd_xfer_tx_tick(SshdXferTx *t, uint32_t now, SshdXferSend send, void *u) {
    if (!t->active || t->done) return;
    if (!t->started) {
        if (!t->head_ms || now - t->head_ms > 400) send_head(t, now, send, u);
        return;
    }
    if (t->last_ack_ms && now - t->last_ack_ms > 2000 && now - t->head_ms > 1000) { send_head(t, now, send, u); return; }   /* the receiver went quiet: ask for its state again */
    int seen = 0;
    for (int i = t->base; i < t->nchunks && seen < WINDOW; i++) {
        if (t->acked[i]) continue;
        seen++;
        if (t->sent_ms[i] && now - (t->sent_ms[i] - 1) < RTO_MS) continue;
        uint8_t d[6 + SSHD_XFER_CHUNK] = {1, (uint8_t)t->kind};
        put16(d + 2, t->id), put16(d + 4, (unsigned)i);
        int off = i * SSHD_XFER_CHUNK, n = (int)t->total - off;
        if (n > SSHD_XFER_CHUNK) n = SSHD_XFER_CHUNK;
        memcpy(d + 6, t->data + off, (size_t)n);
        if (!send(u, SSHD_EV_XFER_DATA, d, 6 + n)) return;
        if (t->sent_ms[i]) t->resent++;
        t->sent_ms[i] = now + 1;
    }
}
bool sshd_xfer_tx_on_ack(SshdXferTx *t, const uint8_t *d, int len) {
    if (!t->active || len < 12 || d[0] != 1 || d[1] != t->kind || get16(d + 2) != t->id) return false;
    unsigned base = get16(d + 4);
    uint32_t bits = get32(d + 6);
    int flags = d[10];
    t->started = true;
    t->last_ack_ms = t->head_ms ? t->head_ms : 1;
    if (flags & 5) { t->done = true; for (int i = 0; i < t->nchunks; i++) t->acked[i] = 1; t->base = t->nchunks; return true; }
    if (flags & 2) { memset(t->acked, 0, (size_t)t->nchunks); memset(t->sent_ms, 0, (size_t)t->nchunks * 4); t->base = 0; t->started = false; t->head_ms = 0; return true; }
    for (unsigned i = 0; i < base && i < (unsigned)t->nchunks; i++) t->acked[i] = 1;
    for (int b = 0; b < 32; b++)
        if ((bits >> b & 1) && base + (unsigned)b < (unsigned)t->nchunks) t->acked[base + (unsigned)b] = 1;
    while (t->base < t->nchunks && t->acked[t->base]) t->base++;
    return true;
}
float sshd_xfer_tx_progress(const SshdXferTx *t) {
    if (!t->active) return 0;
    if (t->done || !t->nchunks) return t->done ? 1.0f : 0.0f;
    return (float)t->base / (float)t->nchunks;
}

void sshd_xfer_rx_free(SshdXferRx *r) {
    free(r->data), free(r->got);
    memset(r, 0, sizeof *r);
}
static void send_ack(SshdXferRx *r, int flags, uint32_t now, SshdXferSend send, void *u) {
    uint8_t a[12] = {1, (uint8_t)r->kind};
    int base = 0;
    uint32_t bits = 0;
    if (r->got) {
        while (base < r->nchunks && r->got[base]) base++;
        for (int b = 0; b < 32 && base + b < r->nchunks; b++) if (r->got[base + b]) bits |= 1u << b;
    }
    put16(a + 2, r->id), put16(a + 4, (unsigned)base), put32(a + 6, bits), a[10] = (uint8_t)flags;
    if (send(u, SSHD_EV_XFER_ACK, a, sizeof a)) r->last_ack_ms = now | 1, r->since_ack = 0;
}
bool sshd_xfer_rx_on_head(SshdXferRx *r, const uint8_t *d, int len, uint32_t now, SshdXferSend send, void *u) {
    if (len < 12 || d[0] != 1) return false;
    int kind = d[1];
    uint16_t id = (uint16_t)get16(d + 2);
    uint32_t total = get32(d + 4), crc = get32(d + 8);
    if (total > SSHD_XFER_MAX || kind < 1 || kind >= SSHD_XK_COUNT) return false;
    if (r->active && r->kind == kind && r->id == id && r->total == total && r->crc == crc) { send_ack(r, r->done ? 1 : 0, now, send, u); return true; }   /* same blob again: resume */
    sshd_xfer_rx_free(r);
    r->kind = kind, r->id = id, r->total = total, r->crc = crc, r->nchunks = nchunks_of(total), r->active = true;
    if (total == 0) { r->done = true; send_ack(r, 1, now, send, u); return true; }
    r->data = (uint8_t *)malloc(total), r->got = (uint8_t *)calloc((size_t)r->nchunks, 1);
    if (!r->data || !r->got) { sshd_xfer_rx_free(r); return false; }
    send_ack(r, 0, now, send, u);
    return true;
}
bool sshd_xfer_rx_on_data(SshdXferRx *r, const uint8_t *d, int len, uint32_t now, SshdXferSend send, void *u) {
    if (!r->active || len < 7 || d[0] != 1 || d[1] != r->kind || get16(d + 2) != r->id) return false;
    if (r->done) { send_ack(r, 1, now, send, u); return true; }
    unsigned idx = get16(d + 4);
    if (idx >= (unsigned)r->nchunks) return false;
    int off = (int)idx * SSHD_XFER_CHUNK, want = (int)r->total - off;
    if (want > SSHD_XFER_CHUNK) want = SSHD_XFER_CHUNK;
    if (len - 6 != want) return false;
    if (!r->got[idx]) { memcpy(r->data + off, d + 6, (size_t)want); r->got[idx] = 1, r->have++; }
    r->since_ack++;
    if (r->have == r->nchunks) {
        if (sshd_crc32(r->data, r->total, 0) == r->crc) { r->done = true; send_ack(r, 1, now, send, u); }
        else { r->failed = true; r->have = 0; memset(r->got, 0, (size_t)r->nchunks); send_ack(r, 2, now, send, u); }
    } else if (r->since_ack >= 8) send_ack(r, 0, now, send, u);
    return true;
}
void sshd_xfer_rx_tick(SshdXferRx *r, uint32_t now, SshdXferSend send, void *u) {
    if (!r->active || r->done) return;
    if (!r->last_ack_ms || now - r->last_ack_ms > 150) send_ack(r, 0, now, send, u);
}
float sshd_xfer_rx_progress(const SshdXferRx *r) {
    if (!r->active) return 0;
    if (r->done || !r->nchunks) return r->done ? 1.0f : 0.0f;
    return (float)r->have / (float)r->nchunks;
}
uint8_t *sshd_xfer_rx_take(SshdXferRx *r, int *n, bool *empty) {
    *n = 0;
    if (empty) *empty = false;
    if (!r->active || !r->done) return NULL;
    if (r->total == 0) { if (empty) *empty = true; return NULL; }
    uint8_t *out = (uint8_t *)malloc(SSHD_XFER_MAX);
    if (!out) return NULL;
    int k = sshd_rle_unpack(r->data, (int)r->total, out, SSHD_XFER_MAX);
    if (k < 0) { free(out); return NULL; }
    *n = k;
    return out;
}
