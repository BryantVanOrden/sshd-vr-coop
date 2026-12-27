/* sshd_world_xfer.h - co-op "who owns what" for saves: the per-player RECORD, the host's store of records by player name, a small byte-RLE codec and the
 * CHUNKED RELIABLE BLOB transfer that carries the host's world (its wiiking2.sav) and the records over the co-op link's events.
 * Pure C + stdio, no game memory, no sockets: the transfer talks to a send callback and is fed events, so tests can run it over a lossy / reordering pipe.
 * Design: sshd/docs/coop-world-save.md. Event types 96..111 are this module's (sshd/coop/README.md).
 *
 * RECORD (version 1): the personal parts of a player's wiiking2.sav. The model is "world from the host, personal from the player" (sshd_flags.h
 * sshd_save_regions are the world; the personal ranges below are what a record carries, nothing else):
 *   "SSRC" | ver u16 = 1 | flags u16 (0) | name[24] | role u8 | slot_mask u8 (bit s: game file s present) | nranges u8 | pad u8 | stamp u64 (unix s)
 *   | nranges * { off u16, size u16 } | for each slot in the mask, each range's bytes | skip_len u16 | skip.dat bytes | crc32 u32 (of everything before)
 * The ranges are self-describing (a newer build may carry more); a range that
 * overlaps a world region or is outside the slot makes the whole record invalid (a stored record can never change the world). */
#ifndef SSHD_WORLD_XFER_H
#define SSHD_WORLD_XFER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_REC_VERSION 1
#define SSHD_REC_NAME 24
#define SSHD_SKIP_SIZE 160
#define SSHD_REC_MAX 16384      /* a record is far below this (4 files * ~2.2 KB + skip.dat) */

/* ---- byte RLE: control c < 128: c+1 literal bytes follow; c >= 128: the next byte repeated c-128+4 times (4..131). Returns the length, -1 = no room / bad input. */
int sshd_rle_pack(const uint8_t *in, int n, uint8_t *out, int cap);
int sshd_rle_unpack(const uint8_t *in, int n, uint8_t *out, int cap);

/* ---- the record */
typedef struct { uint32_t off, size; const char *name; } SshdPersonalRange;
extern const SshdPersonalRange sshd_personal_ranges[];
extern const int sshd_personal_range_count;
typedef struct { char name[SSHD_REC_NAME]; uint8_t role; uint8_t slot_mask; uint64_t stamp; int skip_len; } SshdRecInfo;
/* Build from a wiiking2.sav (SSHD_SAVE_SIZE bytes) and skip.dat (NULL / 0 = none). Slots that are unused or fail their CRC are left out.
 * stamp 0 = the newest savedTime of the slots in the record (so a record is as new as the save it came from). Returns the length, -1 on error (not a save, no usable slot, no room). */
int sshd_record_build(const uint8_t *sav, const uint8_t *skip, int skip_len, const char *name, int role, uint64_t stamp, uint8_t *out, int cap);
/* Validate (magic, version, CRC, ranges inside the slot and clear of the world regions) and read the header. */
bool sshd_record_parse(const uint8_t *rec, int len, SshdRecInfo *info);
/* Lay the record's personal ranges over `world` (a wiiking2.sav buffer, edited in place) for every game file that is used in BOTH; fixes the CRCs.
 * skip_out (SSHD_SKIP_SIZE bytes) receives the record's skip.dat when it has one (*skip_len = its size, else 0). Returns the number of game files personalised, -1 invalid. */
int sshd_record_apply(uint8_t *world, const uint8_t *rec, int len, uint8_t *skip_out, int *skip_len);
int sshd_record_put_slot(uint8_t *world, const uint8_t *rec, int len, int from, int to);
int sshd_record_fill_slot(uint8_t *world, const uint8_t *rec, int len, int slot);   // the file to be booted, when the record has none of that number

/* small file helpers: whole file into a malloc'ed buffer (NULL if missing / empty / bigger than maxn); write through <path>.tmp + rename (0 ok) */
uint8_t *sshd_file_read(const char *path, int *n, int maxn);
int sshd_file_write(const char *path, const uint8_t *b, size_t n);
void sshd_make_dirs(const char *path);   /* mkdir -p */

/* ---- the host's store: <dir>/coop_players/<safe name>.rec (+ .ts, the stamp as text). Names are case-insensitive (the folder may be). */
void sshd_store_safe_name(const char *name, char *out, size_t cap);
/* 0 stored, 1 not stored because the stored one is newer, -1 invalid record / io error. */
int sshd_store_put(const char *dir, const char *name, const uint8_t *rec, int len);
/* malloc'ed record (caller frees), or NULL when this name has none. */
uint8_t *sshd_store_get(const char *dir, const char *name, int *len, uint64_t *stamp);

/* ---- chunked reliable blob transfer over events.  Wire, little endian:
 *   REQ   (96): ver u8=1 | want u8 (1 world, 2 my record) | role u8 | rsvd u8 | name[24]                                    28 bytes (guest -> host)
 *   HEAD  (97): ver u8 | kind u8 | id u16 | total u32 | crc32 u32                                                              12 bytes (sender -> receiver; total 0 = "none")
 *   DATA  (98): ver u8 | kind u8 | id u16 | idx u16 | bytes (up to SSHD_XFER_CHUNK)                                            6 + n
 *   ACK   (99): ver u8 | kind u8 | id u16 | base u16 | bits u32 | flags u8                                                     12 bytes: chunks < base all received, bit i = chunk base+i;
 *                flags 1 = complete and CRC verified, 2 = CRC failed (restart), 4 = unknown / not wanted
 *   SAVED(100): ver u8 | who u8 (0 host, 1 guest) | rsvd u16 | stamp u64   "my game just wrote its save"                        12 bytes
 * The blob is RLE packed before sending; the CRC covers the packed bytes. id = low 16 bits of that CRC, so the same content has the same id and a receiver that
 * lost the connection keeps its partial blob: the sender restarts from the receiver's ACK (resume). */
#define SSHD_EV_WORLD_REQ 96
#define SSHD_EV_XFER_HEAD 97
#define SSHD_EV_XFER_DATA 98
#define SSHD_EV_XFER_ACK 99
#define SSHD_EV_SAVED 100
#define SSHD_XFER_CHUNK 88
#define SSHD_XFER_MAX (1 << 20)
enum { SSHD_XK_WORLD = 1, SSHD_XK_RECORD = 2, SSHD_XK_RECORD_UP = 3, SSHD_XK_KEEP = 4, SSHD_XK_COUNT = 5 };   /* KEEP, either way: the last save, to be kept (sshd_world_set_keep) */   /* host -> guest: world, the guest's stored record; guest -> host: its record */

typedef bool (*SshdXferSend)(void *user, uint16_t type, const void *data, int len);   /* false: the queue is full, try again later */

typedef struct {
    int kind; uint16_t id; uint32_t total, crc; int nchunks;
    uint8_t *data; uint8_t *acked; uint32_t *sent_ms;   /* acked[i]: the receiver has chunk i */
    bool active, done, started;                          /* started: the receiver answered the HEAD */
    uint32_t head_ms, last_ack_ms, resent;
    int base;                                            /* first chunk not yet acked */
} SshdXferTx;
typedef struct {
    int kind; uint16_t id; uint32_t total, crc; int nchunks, have;
    uint8_t *data; uint8_t *got;
    bool active, done, failed;
    uint32_t last_ack_ms; int since_ack;
} SshdXferRx;

/* the sender: take a copy of `raw`, pack it, announce it. NULL / 0 length = an empty blob ("none"). */
bool sshd_xfer_tx_start(SshdXferTx *t, int kind, const uint8_t *raw, int n);
void sshd_xfer_tx_free(SshdXferTx *t);
void sshd_xfer_tx_tick(SshdXferTx *t, uint32_t now_ms, SshdXferSend send, void *user);   /* sends / resends; flow controlled by `send` returning false */
bool sshd_xfer_tx_on_ack(SshdXferTx *t, const uint8_t *d, int len);                       /* true: it was for this blob */
float sshd_xfer_tx_progress(const SshdXferTx *t);
/* the receiver */
void sshd_xfer_rx_free(SshdXferRx *r);
bool sshd_xfer_rx_on_head(SshdXferRx *r, const uint8_t *d, int len, uint32_t now_ms, SshdXferSend send, void *user);
bool sshd_xfer_rx_on_data(SshdXferRx *r, const uint8_t *d, int len, uint32_t now_ms, SshdXferSend send, void *user);
void sshd_xfer_rx_tick(SshdXferRx *r, uint32_t now_ms, SshdXferSend send, void *user);    /* a periodic ACK while incomplete (also covers a lost ACK) */
float sshd_xfer_rx_progress(const SshdXferRx *r);
/* the finished blob unpacked into a malloc'ed buffer (caller frees); NULL until done, or when the blob was empty (*n = 0, return NULL, *empty = true) */
uint8_t *sshd_xfer_rx_take(SshdXferRx *r, int *n, bool *empty);

#ifdef __cplusplus
}
#endif
#endif
