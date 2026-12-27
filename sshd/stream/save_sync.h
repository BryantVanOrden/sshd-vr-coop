/* save_sync.h - the save channel: a directory tree offered as a manifest, pulled in chunks with resume, verified by SHA-256, stored atomically with the
 * previous generation kept. Symmetric: the same engine runs on the headset and on the compute; each side can OFFER a tree and RECEIVE one.
 * No sockets here: the caller gives a send function and feeds the engine the SAVE_* packets it gets (stream_proto.h types 9 to 12).
 * Rules (from the sister Breath of the Wild project's streaming design, "Save ownership and sync"): nothing is ever deleted on either side (a file that is missing from an offer is
 * left alone, a replaced file goes to the backup tree first), a receiver only ever writes below its sink root, and every path is validated. */
#ifndef SAVE_SYNC_H
#define SAVE_SYNC_H

#include "stream_proto.h"
#include "sshd_save.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- file tree helpers (also used by the compute host) --------------------------------------------------------------- */
typedef struct { StreamSaveEntry *e; int n, cap; } SaveManifest;
#define SAVE_MAX_FILES 2000
#define SAVE_MAX_FILE_BYTES (256u << 20)
int  savefs_scan(const char *root, SaveManifest *out);                 /* regular files below root (not .sync*), sorted by path; 0 ok, -1 error. A missing root is an empty manifest */
void savefs_manifest_free(SaveManifest *m);
int  savefs_mkdirs(const char *path);                                  /* mkdir -p; 0 ok */
int  savefs_exists(const char *path);
int  savefs_copy_tree(const char *src, const char *dst);               /* copy every file (used to archive; never removes) */
int  savefs_rename_dir(const char *from, const char *to);              /* move a directory away (archive); 0 ok */
int  savefs_hash_file(const char *path, uint8_t sha[32], uint64_t *size);
int  savefs_newest_mtime(const SaveManifest *m, uint64_t *mtime);
int  savefs_read_text(const char *path, char *out, size_t cap);
int  savefs_write_text(const char *path, const char *text);            /* atomic: temp + rename */
void savefs_stamp(char out[32]);                                       /* "20261210-153042" local time */


/* ---- the merge rule: who wins when two copies of the saves meet (stream/save_sync.c; model: sshd/docs/save-format.md, reader: sshd_save.h) ------------------------ */
typedef struct {
    int present;                       /* the folder has a wiiking2.sav */
    int have_playtime; uint32_t playtime;   /* the largest play time (seconds) of its valid, used game files */
    uint64_t mtime, size;
    uint8_t sha[32];
} SaveScore;
typedef struct { int taken, kept, tied, same, errors, files, top_taken, conflicts, skipped; } SaveMergeReport;
/* counts are per GAME FILE (slot inside wiiking2.sav; empty-on-both are not counted): taken (incoming won) / kept (local won) / tied (different but undecided, local kept) /
 * same; conflicts = taken although the two sides were different games (different record UUID); skipped = a wiiking2.sav left alone (unreadable, or header versions differ) */
void savesync_set_logger(void (*fn)(const char *line));                /* every decision is logged as "[savesync] ..." (default: stderr); the app passes its own log */
void savesync_log(const char *fmt, ...);
int  savemerge_read_playtime(const uint8_t *wiiking2, size_t n, uint32_t *out_seconds);   /* 0 ok; -1 not a wiiking2.sav or no used valid file */
int  savemerge_score(const char *dir, SaveScore *out);                 /* dir holds wiiking2.sav; 0 ok, -1 absent / unreadable (present = 0) */
/* >0: a (incoming) is newer, <0: b (local) is, 0: identical, both empty or undecided (why: the reason, for the log).
 * Rule: an unusable (bad checksum) file loses to a valid one; a file on one side only wins; identical is the same; higher play time, then later save time,
 * then higher save counter; else undecided (local kept). */
int  savemerge_compare_slot(const SshdSaveSlot *a, const SshdSaveSlot *b, char *why, size_t cap);
/* Merge from_root INTO to_root, per game file inside each wiiking2.sav (backups under backup_root/<stamp>/, checksums recomputed, nothing deleted); other files by mtime.
 * 0 ok, -1 a store failed (the local copy stays whole). */
int  savemerge(const char *from_root, const char *to_root, const char *backup_root, const char *tag, SaveMergeReport *rep);

/* ---- the headset's apply rule: what a compute sends back reaches the player's REAL save only through this -----------------------------------------
 * The headset remembers, per compute, what both sides last agreed on (the base file: per game file its record UUID and CRC). A game file of the compute is taken
 * without asking only when this headset's copy is still the base AND the incoming one is neither older nor less far (saved later-or-equal and at least the same
 * play time). Only this headset changed it: kept. Anything else (both changed, no base, older or less far) is HELD: the player is asked, nothing is written for
 * it. A file with a bad checksum is never written, and a game file is never removed (deletions do not travel). Every replaced file is backed up first; the new
 * wiiking2.sav is written beside the old one, read back and verified (CRC of each game file), then renamed over it. */
#define SAVE_OWNER_FILE "stream_owner.txt"   /* written by the headset into the tree it offers: "<headset id> <lineage>"; it travels with every copy made of that tree */
enum { SAVE_ASK = 0, SAVE_TAKE_THEIRS = 1, SAVE_KEEP_MINE = 2 };
typedef struct {
    int taken, kept, same, held, errors;
    int first_held;                                  /* the first game file that is held (0..2 = files 1..3, 3 = autosave) */
    uint64_t mine_play_s, their_play_s, mine_unix, their_unix;   /* of that file */
} SaveApplyReport;
/* from_root: the staged mirror of the compute; save_root: the headset's save folder (holds save_0/); base_file: "" = no memory (everything that differs is held).
 * answer: what to do with held files (SAVE_ASK: leave them). 0 ok, -1 a store failed. The base file is updated for the files both sides now agree on. */
int  savesync_headset_apply(const char *from_root, const char *save_root, const char *backup_root, const char *base_file, int answer, SaveApplyReport *rep);
/* Both sides hold save_root's files now (the compute stored what the headset offered): remember them. */
void savesync_base_write(const char *base_file, const char *save_root);
/* Make dst a mirror of src: a changed or missing file is copied (atomically), a file src lacks is removed - only after the whole of dst was copied to archive_dir
 * ("" or the save folders unchanged: nothing is archived). *changed: something in the save folders differed. 0 ok, -1 a step failed (dst may be partly updated; the archive holds the old state). */
int  savefs_mirror(const char *src, const char *dst, const char *archive_dir, int *changed);
void savefs_clear_files(const char *root);                             /* removes the regular files below root (a staging folder of ours; .sync resume files stay) */
void savesync_player_dir(const char *base, const char *kind, uint64_t headset_id, char *out, size_t cap);   /* <base>/<kind>/<id>: a compute keeps one working copy per headset */
void savefs_test_cut(int n);                                           /* tests only: exit the process at the n-th store step */
int  savefs_check_access(const char *root, char *result, size_t cap);   /* can this process read, write and replace all of it: failures, and a line to log */
int  savefs_copy_file(const char *from, const char *to);               /* atomic copy that keeps the source's mtime */

/* ---- the engine ------------------------------------------------------------------------------------------------------ */
enum {
    SAVE_EV_OFFER_DONE = 1,    /* the peer stored what I offered: id, gen, status, stored, same */
    SAVE_EV_RECEIVED = 2,      /* I stored an offer from the peer (or failed to): id, role, reason, gen, status, stored, same */
    SAVE_EV_PROGRESS = 3,      /* receiving: files_done / files_total, bytes_done / bytes_total */
    SAVE_EV_ABORTED = 4        /* a receive stopped without finishing (no data for the timeout); part files are kept for the resume */
};
typedef struct {
    int ev;
    uint32_t id, gen;
    int role, reason, status;
    int stored, same;
    int files_done, files_total;
    uint64_t bytes_done, bytes_total;
} SaveEvent;

typedef struct {
    int (*send)(void *ctx, const uint8_t *datagram, int n);            /* one datagram to the peer; <0 on failure */
    uint32_t *session;                                                 /* the session token the caller currently uses in headers (read at every send) */
    void *ctx;
    void (*on_event)(void *ctx, const SaveEvent *e);
    char sink_root[480];                                               /* where received files go ("" = refuse offers: DONE REJECTED) */
    char backup_root[480];                                             /* previous generations of replaced files */
    int timeout_ms;                                                    /* abort a receive after this long without data (default 15000) */
    int retry_ms;                                                      /* ask again for a chunk (and re-send an unanswered manifest) after this long (default 500) */
} SaveSyncCfg;

typedef struct SaveSync SaveSync;
SaveSync *savesync_new(const SaveSyncCfg *cfg);
void savesync_free(SaveSync *s);                                       /* writes the resume marks; part files stay */
void savesync_set_sink(SaveSync *s, const char *sink_root, const char *backup_root);
/* Scan src_root and offer it: send the manifest parts, then serve the peer's GETs until it answers DONE. Returns the manifest id (>0) or -1. */
int  savesync_offer(SaveSync *s, const char *src_root, int role, int reason, uint32_t gen);
/* Feed one SAVE_* payload (type = STREAM_T_SAVE_*, payload from stream_hdr_unpack). Returns 0, or a negative StreamErr when it did not parse. */
int  savesync_packet(SaveSync *s, int type, const uint8_t *payload, size_t n);
void savesync_tick(SaveSync *s);                                       /* every 20 to 100 ms: retries, window refill, timeouts */
int  savesync_receiving(const SaveSync *s);                            /* a receive is in progress */
int  savesync_offering(const SaveSync *s);                             /* an offer of mine is not yet acknowledged */
uint64_t savesync_get_count(const SaveSync *s);                        /* GET requests sent so far (tests: proof that a resume asked for less) */
uint64_t savesync_get_offset_zero_count(const SaveSync *s);            /* ... of them for offset 0 */

#ifdef __cplusplus
}
#endif
#endif
