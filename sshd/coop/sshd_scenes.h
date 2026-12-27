/* sshd_scenes.h - "scenes together": the protocol that lets two games play the same story scene or talk in step. Pure C, no game memory, no sockets
 * (design and risks: sshd/docs/coop-scenes.md; the game side: runtime/coop/coop_scenes.c; test: sshd/tests/test_sshd_scenes.c).
 *
 * The one who starts a scene is its LEADER: it says which scene (SceneDesc) with BEGIN. The other (FOLLOWER) starts the same scene in its own game.
 * From then on each side only says where it is (STATE: the number of text boxes it has reached, whether it waits at one, what it asks for), on every change
 * and every SSHD_SC_BEAT_MS. Nothing depends on one single message arriving, so a resend, a delay or a reorder is harmless; a partner that is silent,
 * paused (menu, headset off), gone or in another scene never holds the other: every wait ends.
 *
 * Text boxes: at box k a game's A button is withheld until both are at box k (or the partner is past it) and one of the two has pressed; then both get one
 * press. A partner that is behind is given up to SSHD_SC_WAIT_MS after my press. The one behind (late join) presses by itself, dimmed, until level.
 * A choice is the leader's: the follower's buttons are withheld and its game takes the leader's reply (or it answers itself when that does not come). A skip needs both. */
#ifndef SSHD_SCENES_H
#define SSHD_SCENES_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_EV_SC_HELLO 128   /* ver(1)=1 | on(1) | rsvd(2)                                                                          4 bytes */
#define SSHD_EV_SC_BEGIN 129   /* ver(1)=1 | asked(1) | step+1(1) | rsvd(1) | serial u32 | stage[8] | room s32 | toolid s32 | name[32] | owner u32 | pos 3f | yaw s16 | plain | nowhere | priority | eflags   76 */
#define SSHD_EV_SC_KNOTS 131   /* ver(1)=1 | mask(1) | rsvd(2) | stage[8]                                                             12 bytes: which of the
                                * four knots before the caged Loftwing are cut in my world; said every 500 ms while I stand in that stage */
#define SSHD_SC_KNOTS_SIZE 12
#define SSHD_EV_SC_SYNC 132    /* ver(1)=1 | kind(1) | rsvd(2) | serial u32 | scene (hash of the event name) u32 | value u32                16 bytes: the start gate and the pace (below) */
#define SSHD_SC_SYNC_SIZE 16
#define SSHD_EV_SC_STATE 130   /* ver(1)=1 | flags(1) | nanswers(1) | rsvd(1) | serial u32 | box u16 | press u16 | 8 x answer 4 bytes   44 bytes */
#define SSHD_SC_HELLO_SIZE 4
#define SSHD_SC_BEGIN_SIZE 92
/* Mixed builds. HELLO's third byte says the revision of these messages (0 = the builds before there was one: BEGIN of 84 bytes, without owner2 and talks).
 * Both lengths are taken; a partner of an older revision is sent the short one. A build from before "scenes together" says no HELLO at all (and drops these
 * events). Either way the player here is told once a connection. */
#define SSHD_SC_REV 3
#define SSHD_SC_BEGIN_OLD 84
#define SSHD_SC_NO_HELLO_MS 25000   /* the partner is in the world this long without a HELLO (it says one every 10 s) */
#define SSHD_SC_ANSWERS 8           /* the replies the leader has taken, in every STATE: box u16 | reply u8 | replies u8 */
#define SSHD_SC_STATE_SIZE (12 + 4 * SSHD_SC_ANSWERS)
#define SSHD_SC_FREE_MS 1500        /* the leader is past my question (or its scene over, or silent) and I still stand at it: I answer myself */
#define SSHD_SC_PRESSED_MS 3000     /* a press the module made has not moved the box in this long: my buttons are mine again */

#define SSHD_SC_BEAT_MS 500
#define SSHD_SC_STALE_MS 3000       /* no STATE for this long: the partner no longer holds me */
#define SSHD_SC_JOIN_MS 8000        /* the follower has this long to get its own game into the scene */
#define SSHD_SC_WAIT_MS 5000        /* after my press at a box the partner has not reached: this long, then go on */
#define SSHD_SC_GIVEUP_MS 30000     /* at a box both have reached and nobody pressed: nothing to do (not a wait); a partner who is behind and not moving this long is left */
#define SSHD_SC_BEGIN_MS 1500       /* the leader says BEGIN again while the partner has not arrived (it may walk in later) */
#define SSHD_SC_END_SAY_MS 5000     /* and says ENDED for this long after (with every beat) */
#define SSHD_SC_LATE_END_MS 4000    /* the leader's scene is over and I have not started: still worth starting (a short talk) */
#define SSHD_SC_PRESS_GAP_MS 300    /* between two presses the module makes itself */
#define SSHD_SC_SKIP_MS 10000       /* the leader's skip goes through alone after this long without the partner's agreement */

enum { SSHD_SCF_WAITING = 1, SSHD_SCF_CHOICE = 2, SSHD_SCF_ENDED = 4, SSHD_SCF_PAUSED = 8, SSHD_SCF_SKIP = 16, SSHD_SCF_DECLINED = 32, SSHD_SCF_JOINED = 64 };
/* the reply taken at a question box (n = replies the box had) */
typedef struct { uint16_t box; uint8_t reply, n; } SshdAnswer;

typedef struct {
    char stage[8];
    int32_t room, toolid;
    char name[32];
    uint32_t owner;              /* actor key of the event's owner (sshd_enemy_key), 0 = none */
    float pos[3];                /* where the leader stood when it began */
    int16_t yaw;
    uint8_t asked;               /* the leader started it with a button press (a talk, a sign) */
    uint8_t step;                /* the leader's story step + 1 (0 = not known) */
    uint8_t story;               /* a story scene or a talk with a story character: the partner is brought from anywhere in the stage. 0 = small talk: only when near */
    int32_t priority;            /* the event's own priority and flags: with them the partner's game can start it itself, */
    uint32_t eflags;
    uint8_t plain;               /* ... when the event carries no pointers (no script data, no callbacks) */
    uint8_t nowhere;             /* pos / yaw are not known (the scene began right after a stage change): never move anybody there */
    /* The owner again, known by profile + room + spawn cell only (no object id, no parameters): the same person on another stage layer has another `owner`.
     * 0 = none. */
    uint32_t owner2;
    uint8_t talks;               /* a text window has opened in the scene (only then does a line say "your partner is talking") */
    /* The room the leader's Link is in (actor +0x17c) when the scene begins: 0 = not said (an older build), 255 = not known, else the room + 1.
     * The partner joins only from that room (sshd_sc_room_ok). */
    uint8_t lroom;
} SshdSceneDesc;
static inline uint8_t sshd_sc_room_code(int room) { return room >= 0 && room < 63 ? (uint8_t)(room + 1) : 255; }
/* May I be brought into a scene of a leader in `lroom` while my Link is in `my_room`? Never into or from another room: a scene started on the other side
 * of a door never ends there (the Stalfos intro), and a join across rooms puts Link into a room the game has not walked him into. */
static inline bool sshd_sc_room_ok(uint8_t lroom, int my_room) { return !lroom || (lroom != 255 && my_room >= 0 && my_room == lroom - 1); }
/* My actor that owns the partner's scene stands in `room` (-1 = none). `asked`: a talk; `away`: it is not where the leader stood, so I would be put in front
 * of it. A talk's speaker must then be known to stand in the leader's room; anything else is refused only when its room is known and differs. */
static inline bool sshd_sc_owner_room_ok(bool asked, bool away, uint8_t lroom, int room) {
    if (!lroom || lroom == 255) return true;   /* (lroom 255: sshd_sc_room_ok has refused already) */
    bool known = room >= 0 && room < 63;
    if (asked && away) return known && room == lroom - 1;
    return !known || room == lroom - 1;
}
/* A scene I joined as the follower still runs here although the leader's is over (or the leader is gone), and no new text box for this long: my game is
 * told to finish it (EventManager::finishEvent). Seen: a follower's start scene that never ended. */
/* What counts as getting on: a text box open or a new one, a new cut of the film. How long without any of that: a scene with no film running has only its
 * actor's code to move it (the longest textless scene measured here, start to end: 7.9 s); a film running may hold one long shot (no lengths measured:
 * twice the bare limit and more). A menu stops the clock, it does not start it again: the player who is held opens it, and that was seen to turn a
 * 60 s limit into 83 s. */
#define SSHD_SC_STUCK_MS 8000
#define SSHD_SC_STUCK_FILM_MS 20000
#define SSHD_SC_ORPHAN_FILM_MS 40000   /* a film whose actor is gone, nobody else done with it: a tag that starts a film may delete itself, so a long shot gets longer */
#define SSHD_SC_STUCK_AGAIN_MS 10000
/* A scene of my OWN game whose actor has gone (deleted under it): nothing is left to end it (SF_start: the partner's kill removed the Stalfos in the
 * middle of her copy's intro, and she stood locked). Told by three things together, for the limits above: the running event had a living actor other than Link
 * when it began and has none now, no text box, no new film cut. A scene, talk, door, chest or boss intro keeps its actor; one that drops it goes on with a box
 * or a cut within the limit. Lead, follower or alone. */
typedef struct { uint64_t key, at; uint32_t box, cut; int64_t run; } SshdStill;   /* `at` 0 = the clock is not running */
/* once a tick while the clock should run: true = it has stood for `limit` ms without getting on, menus not counted (again after SSHD_SC_STUCK_AGAIN_MS) */
bool sshd_sc_still(SshdStill *s, bool box_open, uint32_t box_serial, uint32_t film_cut, bool paused, int64_t limit, uint64_t now_ms);
#define SSHD_SC_WORDS_MS 6000    /* a scene with no text window yet: this long before anything is said or offered about it */
/* ---- the stall recorder: an event or text box that has not changed for 45 s although the player pressed A or B five times ---- */
#define SSHD_SC_STALL_MS 45000
#define SSHD_SC_STALL_PRESSES 5
#define SSHD_SC_STALL_FILES 5
typedef struct { uint64_t key, since; int presses; bool done; } SshdStall;
/* Once a tick. `key` = whatever changes when the game gets on; `active` = an event or a text box is up. True once per stall: write the report now. */
bool sshd_sc_stall(SshdStall *s, uint64_t key, bool active, bool pressed, uint64_t now_ms);
/* Write a report as <dir>/stall.txt; the ones before move to stall.txt.1 .. .4 (runtime/rtnote.h, the oldest goes). */
void sshd_sc_stall_save(const char *dir, const char *text);
/* May this Link be brought into a scene? Standing, walking or running on the ground (mCurrentAction +0x468: 0-2 idle, 3 walking / running) with empty hands
 * (the carried actor, +0x1b90); not in the air (flag 0x2), climbing, swimming, hanging, crawling or on a rope (mActionFlags +0x460). Everything else is
 * busy: a roll, the sword, carrying 0x43 / throwing 0x41 / putting down 0x42, 0x44, grab / push / pull 0x6a-0x6c, the Loftwing. */
bool sshd_sc_link_free(uint32_t action, uint32_t flags, uint64_t carried);
/* The knots of both worlds as one: what mine should be after hearing the partner's. A knot never comes back, and nothing changes while an event runs here
 * (the next message says it again). */
uint8_t sshd_sc_knots(uint8_t mine, uint8_t theirs, bool in_event);
/* Link's own entry into an area ("DefaultStart", "TitleStart", "ShortDiveStart": the game's events of that name with no other owner than Link). It plays for
 * everybody who loads and is nobody's story: a host was moved to the place of a Link who was not in the world yet, and fell out of it. */
bool sshd_sc_entry(const char *name, bool other_owner);
/* a door's, gate's or chest's own little event, or an item held up: no scene to share, offer or say anything about. `owner` = profile of the actor that
 * owns the event, 0 = none */
bool sshd_sc_prop(const char *name, unsigned owner);
/* An event an actor's own code makes up for its own state, named after the actor's class ("dAcEEye_c_chanceDown", "ECaptain_c_dead"): only that actor ends
 * it, and the partner's actor is not in that state. Started from outside it never ends (the wall eye). Counted as prop: never shared; what it
 * does comes over with the flags. The names of this form in the 1.0.0 main executable: dAcEEye, dAcEremly, dAcBvd (two), ECaptain (eight),
 * ELizarufos, EPh. */
bool sshd_sc_actor_state(const char *name);
/* Where a joiner may be put. ground(u, p): 1 = the game has ground under p (near p's height), 0 = none, -1 = it cannot be asked (then p is used, and the
 * way back below catches a bad one). `behind` is where the walked step starts, `spot` the partner's place (both the same when nothing is walked). */
typedef int (*SshdScGround)(void *u, const float p[3]);
enum { SSHD_SC_PUT_NOT, SSHD_SC_PUT_BEHIND, SSHD_SC_PUT_SPOT };
static inline int sshd_sc_put(SshdScGround ground, void *u, const float behind[3], const float spot[3], bool walking) {
    if (walking && ground(u, behind)) return SSHD_SC_PUT_BEHIND;
    if (ground(u, spot)) return SSHD_SC_PUT_SPOT;
    return SSHD_SC_PUT_NOT;
}
/* brought to a place without ground: this far below it, and still falling */
static inline bool sshd_sc_fell(float ground, float y) { return y < ground - 300.0f; }
bool sshd_scene_same(const SshdSceneDesc *a, const SshdSceneDesc *b);
/* ---- scenes my player has finished: nobody is brought back into one (being pulled back into a cutscene just
 * seen). A film counts for good. A talk under a name the game uses for many talks (or one that was asked for) counts only at the story step it was heard at:
 * the same person says something else later; that one is offered, as small talk is, never forced. */
typedef struct { char stage[8]; char name[32]; int32_t toolid; uint32_t owner, owner2; uint8_t asked, step; } SshdSeen;
#define SSHD_SC_SEEN_MAX 256
/* one line of the note kept beside the save ("<mark> <stage> <toolid> <owner> <owner2> <asked> <step> <name>"), and back; false = not such a line */
int sshd_sc_seen_print(char *out, int cap, uint64_t mark, const SshdSeen *e);
bool sshd_sc_seen_parse(const char *line, uint64_t *mark, SshdSeen *e);
/* a talk the game names like many others */
bool sshd_sc_common_talk(const SshdSceneDesc *d);

/* ---- starting together and staying together ----
 * A cutscene runs one step per game frame, so two games that start it apart, or draw at different speeds, show it apart (measured: 2.15 s at the start, 2.2 s
 * at the end). Gate: at the first frame of a shared scene both games stand still until both are there. The follower says HERE; the leader measures the round
 * trip (PING / PONG), says GO and goes on half a round trip later, the follower goes on when GO arrives. Every message may be lost (all are said again), and
 * the wait has an end: SSHD_SC_GATE_MS. Pace (off unless `pace` is set): afterwards each says how many frames of the scene it has run; the one ahead sleeps a very little each frame.
 * It is kept small on purpose: the sound runs on its own clock, so every ms slept puts my picture behind my own sound, and a partner that draws under
 * SSHD_SC_PACE_MIN_FPS is not waited for at all (the text boxes close the gap, as before). */
#define SSHD_SC_GATE_MS 1200         /* the longest the leader stands still at the start of a scene */
#define SSHD_SC_GATE_FOLLOW_MS 1500  /* ... and the follower, so the leader's GO can still arrive: nobody stands longer than this */
#define SSHD_SC_GATE_SAY_MS 100
#define SSHD_SC_PACE_SAY_MS 200
#define SSHD_SC_PACE_SLACK 4         /* frames ahead that are left alone */
#define SSHD_SC_PACE_FAR 120         /* further ahead than this: the partner is a late joiner or elsewhere in the scene, not slow: nothing is slowed */
#define SSHD_SC_PACE_STEP_MS 2       /* most sleep per frame */
#define SSHD_SC_PACE_MIN_FPS 50      /* the partner's own rate, over SSHD_SC_PACE_RATE_MS; not known or lower: no sleep */
#define SSHD_SC_PACE_RATE_MS 1000
#define SSHD_SC_PACE_TOTAL_MS 1500   /* most sleep per scene */
enum { SSHD_SCG_HERE = 1, SSHD_SCG_PING, SSHD_SCG_PONG, SSHD_SCG_GO, SSHD_SCG_FRAMES };
typedef bool (*SshdSceneSend)(void *u, uint16_t type, const void *data, int len);
typedef struct {
    SshdSceneSend send;
    void *user;
    uint32_t serial, scene;          /* the scene gated last */
    bool leader, holding, released;
    uint64_t since, said_at, ping_at, go_at, release_at;
    bool here, go, pong;             /* heard for this scene */
    uint32_t p_serial, p_scene;      /* the partner's last HERE (it may come before I am there) */
    uint32_t step, p_step;           /* the story step: mine, and the HERE's (0 = not known) */
    uint64_t p_at;
    uint32_t rtt;
    uint32_t p_frames;               /* ... and its last frame count */
    uint64_t p_frames_at, frames_said_at;
    uint32_t rate_frames, p_fps;     /* where the running measurement of the partner's rate began, and the last result (0 = not yet) */
    uint64_t rate_at;
    uint32_t paced_ms;
    bool pace;                       /* brake the game that is ahead; off after sshd_gate_init (it puts the picture behind the music) */
    /* counters for the log */
    uint32_t n_together, n_timed_out, n_given_up;
} SshdGate;
void sshd_gate_init(SshdGate *g, SshdSceneSend send, void *user);
/* an event SSHD_EV_SC_SYNC; false when malformed. (A PING is answered at once.) */
bool sshd_gate_on_event(SshdGate *g, const void *data, int len, uint64_t now_ms);
/* my game is at the first frame of this scene, shared with the partner: hold from now */
void sshd_gate_begin(SshdGate *g, uint32_t serial, uint32_t scene, uint32_t step, bool leader, uint64_t now_ms);
/* while holding, call every few ms: true = stand still. `give_up`: the partner is gone, has declined, is paused or elsewhere. */
bool sshd_gate_hold(SshdGate *g, bool give_up, uint64_t now_ms);
/* once a game frame in the gated scene with my frame count since the release: the ms to sleep in this frame (0..SSHD_SC_PACE_STEP_MS) */
uint32_t sshd_gate_pace(SshdGate *g, uint32_t frames, uint64_t now_ms);
uint32_t sshd_scene_hash(const char *name);

/* what the game tells the module each frame */
typedef struct {
    bool on;                     /* my switch */
    bool partner_up;
    bool paused;                 /* my player cannot act: a menu, the headset off, a game over */
    bool other_layer;            /* the partner is in my stage on another layer (the layer is chosen when a stage loads: one of us has reloaded since) */
    bool in_event;               /* a story scene or talk runs in my game */
    SshdSceneDesc ev;            /* ... this one */
    bool box_open;               /* a text box waits for a press */
    bool box_choice;             /* ... and it is a question */
    uint32_t box_serial;         /* counts the boxes that have opened since the game started */
    bool press_ok;               /* my player pressed A / B this frame (a fresh press) */
    bool press_skip;             /* my player pressed the skip button this frame */
    uint8_t choices;             /* the replies of the question box that is open (0 = not known) */
    uint8_t answer;              /* my game has just taken reply `answer` - 1 at the question (0 = none) */
    char stage[8];               /* where I am */
    bool can_start;              /* calm: in play, no event, no menu */
    uint8_t step;                /* my story step + 1 (0 = not known) */
    float pos[3];                /* where I stand */
    bool busy;                   /* I am in a state in which the game would start no event (flying, swimming, climbing, carrying, aiming, fighting, loading): join later */
    bool join;                   /* my player just pressed + on the offer to join small talk / a shop */
    uint8_t my_room;             /* my Link's room as sshd_sc_room_code says it (0 = not given: not checked) */
    bool partner_in_world;       /* the partner's own position is arriving: its game runs */
    bool film;                   /* a film is running in my event (the film player has a track that is not over) */
    uint32_t film_cut;           /* ... and this changes whenever one of its tracks gets to another cut */
    bool owner_gone;             /* any event runs in my game, one that had an actor of its own when it began and has lost it */
    uint32_t event_hash;         /* ... which one (name and stage) */
} SshdSceneIn;

enum { SSHD_SCA_NONE = 0, SSHD_SCA_START = 1 };   /* START: put my game into `start` (one call; ask again only on a new scene) */
enum { SSHD_SCN_NEAR = 20, SSHD_SCN_OWNER, SSHD_SCN_LATER, SSHD_SCN_ASK, SSHD_SCN_LAYER /* declined, nothing is said */, SSHD_SCN_ASK_WATCH /* joining offered, nobody is talking */, SSHD_SCN_VERSION /* the partner has another build */, SSHD_SCN_SEEN /* declined: I have finished this one; nothing is said */,
       SSHD_SCN_OWN /* declined: an actor's own state (sshd_sc_actor_state); nothing is said */ };
/* another layer: only a scene whose owner actor stands in my game can be brought to me (at an unknown place: a talk, or a plain event) */
bool sshd_sc_layer_ok(const SshdSceneDesc *d, bool owner_here);
enum { SSHD_SCN_NONE = 0, SSHD_SCN_JOINING, SSHD_SCN_FAILED, SSHD_SCN_ALONE, SSHD_SCN_STEP, SSHD_SCN_FAR, SSHD_SCN_PARTNER_GONE, SSHD_SCN_SKIP_ASKED, SSHD_SCN_SKIP_WAIT };

typedef struct {
    bool hold_ok;                /* withhold A / B from the game this frame */
    bool hold_skip;              /* withhold the skip button */
    bool hold_moves;             /* withhold the stick / d-pad (a choice the leader makes) */
    uint8_t take;                /* set my question box to reply `take` - 1 (the leader's), every tick it is set; press_ok confirms */
    bool press_ok;               /* press A this frame */
    bool press_skip;
    bool dim;                    /* "Joining your partner's scene": dim the picture */
    int action;                  /* SSHD_SCA_* */
    SshdSceneDesc start;
    int notice;                  /* SSHD_SCN_*, once */
    bool offer;                  /* small talk near me: joining is offered; the next + is the answer (in->join) */
    bool finish;                 /* the scene running here is stuck: tell the game to finish it (said again every SSHD_SC_STUCK_AGAIN_MS while it runs) */
    bool finish_orphan;          /* ... because its actor has gone */
} SshdSceneOut;

typedef enum { SSHD_SCS_IDLE = 0, SSHD_SCS_LEAD, SSHD_SCS_PREP, SSHD_SCS_STARTING, SSHD_SCS_FOLLOW, SSHD_SCS_ALONE } SshdSceneState;

#define SSHD_SC_NEAR 700.0f        /* small talk: this near to where the partner stands (walking up to them joins) */

/* may this scene be started in my game now? false = the actor that owns it is not loaded here */
/* 0 = no; 1 = the very actor (by `owner`); 2 = the one living actor that matches `owner2` */
typedef int (*SshdSceneHave)(void *u, const SshdSceneDesc *d);
/* Which of my n actors owns the partner's scene: the one with the exact key, whenever there is one; else the one living actor that matches owner2, only if
 * exactly one does (two guards of one kind in one cell: none). -1 = none. *how (may be NULL) = 0, 1 or 2 as above. */
int sshd_sc_owner_pick(const SshdSceneDesc *d, const uint32_t *key, const uint32_t *key2, const bool *alive, int n, int *how);

typedef struct {
    SshdSceneSend send;
    SshdSceneHave have;          /* may be NULL */
    void *user;
    bool host;
    bool partner_on, hello_sent_on, hello_said, was_up;
    uint64_t hello_at;
    SshdSceneState state;
    uint32_t serial;             /* the scene I am in / asked to join */
    uint32_t next_serial;
    SshdSceneDesc desc;
    uint64_t since;              /* when the state began */
    bool was_in_event;
    uint32_t box_base;           /* box_serial at the start of the scene */
    uint16_t box;                /* boxes of this scene reached */
    uint64_t pressed_at;         /* my press at the box I wait at (0 = none) */
    uint16_t press_box;          /* the highest box I have pressed for (sent) */
    uint64_t made_at;            /* my last made press */
    bool want_skip, skip_done, skip_told;
    uint64_t skip_at;
    uint8_t ended_flags;
    bool late;                   /* I joined a scene that was already past its start */
    /* the partner's last word for this serial */
    bool p_have;
    uint8_t p_flags, p_nanswers;
    SshdAnswer p_answers[SSHD_SC_ANSWERS];
    uint16_t p_box, p_press;
    uint64_t asked_at;           /* when the partner's BEGIN was taken up */
    uint16_t p_waited;           /* the highest box the partner has ever said it waits at (two STATEs may arrive between two ticks: only the last is seen) */
    uint64_t p_at, p_box_moved_at;
    /* question boxes */
    SshdAnswer answers[SSHD_SC_ANSWERS];   /* mine, the newest last */
    uint8_t nanswers;
    uint16_t choice_box;         /* the question box I last had open */
    uint8_t choice_n;
    uint16_t freed_box;          /* this box is mine alone: nothing is held or pressed for me (0 = none) */
    uint64_t gone_at;            /* since when the partner has been past my question (0 = not) */
    uint64_t pressing_at;        /* the first press made for the box I have open (0 = none) */
    /* what was sent */
    uint8_t sent[SSHD_SC_STATE_SIZE];
    uint64_t sent_at;
    /* a BEGIN that waits for the game thread */
    bool begin_have;
    uint32_t begin_serial;
    SshdSceneDesc begin;
    uint32_t refused_serial;     /* a scene I tried and could not join: not again */
    uint32_t line_serial;        /* the scene a line was said for */
    uint32_t told_serial;        /* ... and the one a notice was given for */
    uint32_t heard_serial;       /* the scene whose BEGIN I heard first, and when */
    uint64_t heard_at;
    uint8_t told_talks;
    bool loose;                  /* my owner actor is known by owner2 only: if my game's own event turns out another one, it plays on without a word */
    bool heard_hello, version_said;
    uint8_t partner_rev;         /* from its HELLO */
    uint64_t no_hello_since;     /* 0 = not counting */
    int told_why;
    uint64_t join_until;         /* my yes to an offer holds this long */
    uint64_t offer_until;
    uint32_t later_serial;       /* ... and the one "you will join when you can" was said for */
    uint64_t begin_at;           /* my last BEGIN */
    uint32_t ended_serial;
    uint64_t ended_until;
    /* counters for the log */
    uint32_t n_led, n_followed, n_waited_out, n_declined;
    /* the way out of a followed scene that never ends */
    bool followed, leader_over;  /* I follow(ed) a scene that still runs here; the leader's is over or the leader is gone */
    SshdStill stuck, orphan;                   /* the two clocks: a followed scene whose leader is done; a scene whose actor has gone */
    uint32_t stuck_ms;                         /* a test's limit for both (0 = SSHD_SC_STUCK_[FILM_]MS) */
    uint64_t quiet_since;
    uint32_t followed_serial;
    SshdSceneDesc followed_desc;     /* only this very scene is ever finished, not what my game runs after it */
    SshdSeen seen[SSHD_SC_SEEN_MAX]; /* the scenes I have finished, the oldest replaced */
    uint32_t n_seen;
} SshdScenes;

void sshd_scenes_init(SshdScenes *s, SshdSceneSend send, void *user, bool host);
/* an event from the partner (SSHD_EV_SC_*); false when malformed / not ours */
bool sshd_scenes_on_event(SshdScenes *s, uint16_t type, const void *data, int len, uint64_t now_ms);
/* my game ran this scene to its end: true = new in the list. (sshd_scenes_init forgets the list.) */
bool sshd_sc_seen_add(SshdScenes *s, const SshdSceneDesc *d);
bool sshd_sc_seen_put(SshdScenes *s, const SshdSeen *e);
bool sshd_sc_seen(const SshdScenes *s, const SshdSceneDesc *d);
/* once a frame */
void sshd_scenes_tick(SshdScenes *s, const SshdSceneIn *in, uint64_t now_ms, SshdSceneOut *out);
/* does the leader's gate wait at all: not for a partner on another layer who cannot be brought (unless they are in the scene already) */
bool sshd_sc_gate_worth(const SshdScenes *s, bool other_layer);
bool sshd_scenes_active(const SshdScenes *s);   /* both sides have it on */

#ifdef __cplusplus
}
#endif
#endif
