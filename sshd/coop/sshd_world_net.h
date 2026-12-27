/* sshd_world_net.h - the world / record protocol of one co-op session endpoint (host or guest), on top of sshd_world_xfer.h's blobs. Pure C (stdio); the
 * event pipe is a callback, so it runs the same on a CoopNet (runtime/coop/coop_world.c, the fetch client) and on a test's fake pipe. Not thread safe: one
 * thread owns an endpoint (the co-op thread, or the fetch thread).
 *
 *  HOST  answers REQ: sends its current save file (<save_root>/save_0/wiiking2.sav) as the WORLD blob and the stored record of the asking player (by name) as the
 *        RECORD blob; receives RECORD_UP blobs from the guest and stores them by name (<save_root>/coop_players/<name>.rec); on its own save tells the guest (SAVED)
 *        and the guest answers with a fresh record.
 *  EITHER side, in game, may fetch the partner's current save file the same way (REQ -> WORLD + RECORD, the record empty from a guest): the catch-up of a player
 *        who is behind in the story. A world blob is only ever accepted by an endpoint that asked for one.
 *  GUEST fetch: REQ -> receives world + own record. In game: uploads its own record (built from <save_root>/save_0 on disk) after connecting, on its own save, when
 *        the host says it saved, and every 30 s when it changed. */
#ifndef SSHD_WORLD_NET_H
#define SSHD_WORLD_NET_H
#include "sshd_world_xfer.h"
#include "sshd_story.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool host;
    char name[SSHD_REC_NAME];    /* mine (the guest sends it; the host's own name for logs) */
    int role;                    /* 0 Link, 1 Zelda */
    char save_root[512];         /* the save folder root: <root>/save_0/wiiking2.sav (+ skip.dat), <root>/coop_players */
    SshdXferSend send;
    void *user;
    void (*log)(void *user, const char *line);
    bool live_state;             /* a world request waits for the state being PLAYED (sshd_world_offer_live); without it the saved file is sent at once */
} SshdWorldCfg;

typedef struct SshdWorld SshdWorld;
SshdWorld *sshd_world_create(const SshdWorldCfg *cfg);
void sshd_world_destroy(SshdWorld *w);
/* the partner's player name as the session knows it (HELLO / WELCOME): the host stores records under it. */
void sshd_world_set_peer(SshdWorld *w, const char *name);
/* an event of type 96..111 from the partner (now_ms: any monotonic clock); false = not mine / malformed */
bool sshd_world_on_event(SshdWorld *w, uint16_t type, const uint8_t *d, int len, uint32_t now_ms);
/* ~20 Hz; partner_up = the session is connected (a guest uploads only then) */
void sshd_world_tick(SshdWorld *w, uint32_t now_ms, bool partner_up);
/* my game wrote its save (the file is quiet now): tell the partner; a guest also uploads its record now */
void sshd_world_local_saved(SshdWorld *w, uint32_t now_ms);

/* ---- guest, before the game: fetch */
enum { SSHD_FETCH_IDLE, SSHD_FETCH_ASKING, SSHD_FETCH_RECEIVING, SSHD_FETCH_DONE, SSHD_FETCH_FAILED };
void sshd_world_fetch_begin(SshdWorld *w, uint32_t now_ms);
/* The same in game, over the running session, by either side ("Join <partner> here"): the partner answers with its current save file (a guest sends no record: the
 * asker's own items then come from its own save, sshd_world_compose_save). Call sshd_world_fetch_end after taking the result (or to give up): the endpoint goes back
 * to its in-game work and takes no world again until asked. */
void sshd_world_fetch_end(SshdWorld *w);
int sshd_world_fetch_state(SshdWorld *w, float *progress);
/* after DONE: malloc'ed world file (NULL: the host has no save yet) and the host's stored record for me (NULL: none); caller frees */
void sshd_world_fetch_result(SshdWorld *w, uint8_t **world, int *wn, uint8_t **rec, int *rn);

/* The guest's save folder after a fetch: <dir>/save_0/wiiking2.sav = `world` (edited in place) with the best personal record laid over it, in this order:
 * the host's record of me, or this folder's previous save when it is NEWER (saved time), else nothing (fresh: the host's file as it is). The old file is kept as
 * wiiking2.sav.before-fetch; the record's skip.dat replaces skip.dat. 0 ok (*source: 0 fresh, 1 host's record, 2 this device's previous copy; `how` = a sentence), -1 error (`how` says why). */
int sshd_world_compose_save(const char *dir, const char *name, int role, uint8_t *world, int wn, const uint8_t *host_rec, int hrn, int *source, char *how, size_t cap);

/* "Join <partner> here": what to do with the partner's save file `world`. Picks the game file saved last (*slot, the index to load) and reads its story step
 * (*their_step, sshd_story.h). 0 = go; -1 = no save / no game in it; -2 = that save is from BEFORE my own step (my_step, -1 = not known): joining it would take
 * me back, so it is refused. `why` = a sentence for the player. */
int sshd_world_join_plan(const uint8_t *world, int wn, int my_step, int *slot, int *their_step, char *why, size_t cap);

/* ---- the state being played (cfg.live_state). A player's "Join" wants where the partner IS, not where they saved: while sshd_world_live_wanted the caller, at a
   calm moment of its game, hands over the live save file's data (SSHD_SAVE_SLOT_DATA bytes, what a save would write) and the file number it plays. It goes out
   as a copy of the saved wiiking2.sav with that file replaced; the file on disk is never written. No offer within SSHD_LIVE_WAIT_MS: the saved file goes, and
   the asker is told so (sshd_world_fetch_was_save). */
#define SSHD_LIVE_WAIT_MS 20000u
#define SSHD_EV_WORLD_FROM 101   /* [1, 0 = the state being played / 1 = the last save] before the world blob; [1, 2] = still in the opening, wait */
bool sshd_world_place_ok(const uint8_t *data);   /* the file's stage name (+0x531C) is one a boot can go to; without one the live data is not sent */
/* A new game until its first save (in Link's room, after the opening) names no place, or the opening's F405. Nothing is handed over then: a "Join" from inside a
   game is held until that save (the asker is told, WORLD_FROM 2, about once a second; it stops when the asker stops asking). A fetch from the start screen is not
   held: it gets the saved file at once. The caller says whether its live file is in the opening (sshd_world_set_opening), calm moment or not. */
bool sshd_world_in_opening(const uint8_t *data);
void sshd_world_set_opening(SshdWorld *w, bool opening);
bool sshd_world_holding(const SshdWorld *w);                       /* host: a partner is waiting for my opening to end */
bool sshd_world_fetch_held(const SshdWorld *w, uint32_t now_ms);   /* asker: the partner said it is still in the opening */
bool sshd_world_live_wanted(const SshdWorld *w);
bool sshd_world_offer_live(SshdWorld *w, const uint8_t *data, int slot, uint64_t now_unix, uint32_t now_ms);
bool sshd_world_fetch_was_save(const SshdWorld *w);

/* ---- the shared adventure kept on BOTH devices (sshd/docs/coop-world-save.md, "Playing alone for a while"). While the two play one adventure (mark, not 0) an endpoint
   asks for the partner's save file when they connect and after each of the partner's saves, at most every SSHD_KEEP_EVERY_MS, and keeps it in
   <save_root>/coop_shared/world.sav (the one before: world.sav.1) with info.txt. It is only a copy: the game being played is never touched by it. */
#define SSHD_KEEP_DIR "coop_shared"
#define SSHD_KEEP_EVERY_MS 30000u
#define SSHD_KEEP_ITEMS 512
void sshd_world_set_keep(SshdWorld *w, uint64_t mark);
typedef struct {
    uint64_t mark;               /* the adventure it belongs to */
    long long when;              /* received, unix seconds */
    char partner[SSHD_REC_NAME];
    int slot, their_step;        /* the partner's file saved last, and its story step */
    int my_step;                 /* of this folder's own file saved last; -1: none */
} SshdKeepInfo;
bool sshd_keep_info(const char *dir, SshdKeepInfo *out);      /* false: nothing usable is kept in this save folder */
bool sshd_keep_is_further(const SshdKeepInfo *k);             /* worth offering: the shared adventure got further in the story than this folder's own game */
/* go on from the kept world with my own things (sshd_world_compose_save: the old file stays as wiiking2.sav.before-fetch). 0 ok (*slot: the file to load), -1 error */
int sshd_keep_use(const char *dir, const char *name, int role, int *slot, char *how, size_t cap);
/* the shared items the partner owns: step[id] = the partner's story step when it was seen to own it, -1 = not known to. For the repair of a game played alone. */
bool sshd_keep_items_read(const char *dir, uint64_t *mark, int16_t step[SSHD_KEEP_ITEMS]);
bool sshd_keep_items_write(const char *dir, uint64_t mark, const int16_t step[SSHD_KEEP_ITEMS]);

/* ---- counters (tests, log) */
typedef struct { uint32_t reqs, worlds_sent, records_stored, records_rejected, saved_rx, uploads, upload_skips, record_sends, keeps_sent, keeps_stored; uint64_t last_stored_stamp; } SshdWorldStats;
void sshd_world_stats(const SshdWorld *w, SshdWorldStats *out);

#ifdef __cplusplus
}
#endif
#endif
