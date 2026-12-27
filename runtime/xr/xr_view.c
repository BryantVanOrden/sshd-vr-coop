// sshd-quest VR: view state detection (see xr_view.h). All signals are read from the game's memory (Switch v1.0.0 main module, offsets from MAIN_BASE);
// how they were found and checked: sshd/docs/vr-views-controls.md.
//   dScTitle_c::sInstance            main+0x2bf9a88  (non-null while the title scene exists: set in its constructor 0xdf9120.., cleared in its destructor 0xdfa0ac)
//   dLytControlGame_c::sInstance     main+0x183ac40  (the in-game HUD / pause / map controller; null on the title, in boot and between scenes)
//     its mStateMgr is at +0xc0; the current state id pointer is one of the qwords there; the state ids are statics:
//     Normal 0x164f988, Pause_SetRes 0x164fa40, Pause_SyncRes 0x164fa88, Pause 0x164fad0, Pause_DelRes 0x164fb18,
//     Map_SetRes 0x164fb60, Map_SyncRes 0x164fba8, Map 0x164fbf0, Map_DelRes 0x164fc38
//   EventManager::sInstance          main+0x182ded8, mState (int) at +0x248, mStateFlags at +0x24c (0 = no event, 7 = the decomp's isInEvent0Or7 "idle" value, seen for 20 frames at a load; other values = event running, 2 in cutscenes)
//   Link: main+0x1826ad0 (dAcPy_c *), position +0x144, yaw s16 +0x13e
// Finer signals. The sInstance statics come from the isVisible / state-chain code (`adrp; ldr x8,[x8,#o]; ldr x0,[x8,#m]; adrp x1 StateID_Invisible; ...`):
//   dLytMsgWindow_c::sInstance       main+0x183ca18 (the message window, embedded in dLytControlGame_c); states Invisible 0x1664900, In, OutputText, WaitKey*, Out, Explain*, Demo*:
//                                    anything but Invisible = a message is on screen (NPC talk, item-get "You got X", Fi / sword text)
//   dLytSimpleWindow_c::sInstance    main+0x183cb28 (prompts: sailcloth, harp, tutorial boxes); its state manager is reached through the pointer at +0x80; Invisible 0x166b170
//   dLytShop_c::sInstance            main+0x183cb00 (the shop layout); None 0x166a8c8 / End 0x166ab78 = closed, SelectIn .. MaterialCheck .. Out = open
//   EventManager's current event name  a 32-byte string inside the manager (Event::eventName of the decomp); found by scanning the manager for a NUL-ended identifier
//   movie                            hle/movie.c: a video decoder started and not stopped
// The state of each layout is found by SCANNING its object (and the manager object it points to) for the known state-id pointers (first hit = current), as the control game's is;
// LARECOMP_SSHD_VIEW_LOG=2 logs what was found where.
#include "xr_view.h"
#include "../settings.h"
#include "xr_vrcfg.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../rt.h"
#ifdef _WIN32
#include <direct.h>
#define MKDIR_1(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR_1(p) mkdir((p), 0755)
#endif
#include "xr_chase.h"
#include "xr_head.h"
#include "xr_lock.h"
#include "../nvn/render_thread.h"

#define OFF_TITLE 0x2bf9a88ull
#define OFF_CTRL 0x183ac40ull
#define OFF_EVENT 0x182ded8ull
#define OFF_EVENT_STATE 0x248ull
#define OFF_EVENT_FLAGS 0x24cull
#define OFF_PLAYER 0x1826ad0ull
#define OFF_STAGE 0x2bf98d8ull
#define OFF_NEXT_STAGE 0x2bf9904ull
#define OFF_MSG 0x183ca18ull
#define OFF_SIMPLE 0x183cb28ull
#define OFF_SHOP 0x183cb00ull
#define OFF_TUT 0x183ac48ull    // dLytControllerTutorial_c::sInstance (HD only): the "Point the Joy-Con (R) at the screen and press Y" card; state manager through +0x68
#define OFF_SAVE 0x183cae0ull   // dLytSaveMgr_c::sInstance (the save menu at a bird statue)
#define CTRL_MGR 0xa0ull   // window scanned for state id pointers: +0xa0 .. +0x120
#define CTRL_MGR_END 0x120ull

static const struct { uint32_t off; const char *name; XrViewState view; } k_ids[] = {
    {0x164f988, "Normal", XV_PLAY},        {0x164fa40, "Pause_SetRes", XV_MENU}, {0x164fa88, "Pause_SyncRes", XV_MENU},
    {0x164fad0, "Pause", XV_MENU},         {0x164fb18, "Pause_DelRes", XV_MENU}, {0x164fb60, "Map_SetRes", XV_MAP},
    {0x164fba8, "Map_SyncRes", XV_MAP},    {0x164fbf0, "Map", XV_MAP},           {0x164fc38, "Map_DelRes", XV_MAP},
};
#define N_IDS (int)(sizeof k_ids / sizeof k_ids[0])

typedef struct { uint32_t off; const char *name; bool idle; } IdName;
static const IdName k_msg[] = {
    {0x1664900, "Invisible", true}, {0x16649b8, "In"}, {0x1664a00, "OutputText"}, {0x1664a48, "WaitKeyChangePage0"}, {0x1664a90, "WaitKeyChangePage1"},
    {0x1664ad8, "WaitKeyMsgEnd0"}, {0x1664b20, "WaitKeyMsgEnd1"}, {0x1664b68, "WaitKeyMsgEnd2"}, {0x1664bb0, "WaitKeySelectQuestion"}, {0x1664bf8, "MapOpen"},
    {0x1664c40, "WaitKeyMapClose"}, {0x1664c88, "MapClose"}, {0x1664cd0, "Out"}, {0x1664d18, "ExplainIn"}, {0x1664d60, "ExplainVisible"}, {0x1664da8, "ExplainOut"},
    {0x1664df0, "DemoIn"}, {0x1664e38, "DemoVisible"}, {0x1664e80, "DemoOut"},
};
static const IdName k_simple[] = {{0x166b170, "Invisible", true}, {0x166b228, "In"}, {0x166b270, "OutputText"}, {0x166b2b8, "Out"}};
static const IdName k_shop[] = {
    {0x166a8c8, "None", true}, {0x166ab78, "End", true}, {0x166a980, "SelectIn"}, {0x166a9c8, "SelectCheck"}, {0x166aa10, "SelectOut"}, {0x166aa58, "OutIn"},
    {0x166aaa0, "MaterialCheck"}, {0x166aae8, "Out"}, {0x166ab30, "InOut"},
};
static const IdName k_save[] = {{0x16697e0, "Init", true}, {0x1669898, "FadeOut"}, {0x1669928, "FadeIn"}, {0x16698e0, "Select"}};
#define N_SAVE (int)(sizeof k_save / sizeof k_save[0])
static const IdName k_tut[] = {{0x16519d8, "Invisible", true}, {0x1651a90, "In"}, {0x1651ad8, "Wait"}, {0x1651b20, "Out"}};
#define N_TUT (int)(sizeof k_tut / sizeof k_tut[0])
#define N_MSG (int)(sizeof k_msg / sizeof k_msg[0])
#define N_SIMPLE (int)(sizeof k_simple / sizeof k_simple[0])
#define N_SHOP (int)(sizeof k_shop / sizeof k_shop[0])

// (reads of the game's memory: reported in the render thread's check mode when the render thread does one)
static uint64_t rd64_(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint32_t rd32_(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
#define rd64(a) (rthr_live_note(a), rd64_(a))
#define rd32(a) (rthr_live_note(a), rd32_(a))
static bool plausible(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }

// The first state-id pointer of `ids` in [from, to) of the object at `obj` (-1: none); *foff = where.
static int scan_state(uint64_t obj, uint32_t from, uint32_t to, const IdName *ids, int n, int *foff) {
    for (uint32_t o = from; o < to; o += 8) {
        uint64_t v = rd64(obj + o);
        if (v < MAIN_BASE || v > MAIN_BASE + 0x2000000ull) continue;
        for (int i = 0; i < n; i++)
            if (v == MAIN_BASE + ids[i].off) { if (foff) *foff = (int)o; return i; }
    }
    return -1;
}
// A layout's state: in the object itself (window 0x100) or in the manager the pointer at +ptr_off leads to (window 0x80). *where: the offset (0x1000 + o in the manager), -1 = not found.
static int layout_state(uint64_t inst_static, uint32_t ptr_off, const IdName *ids, int n, int *where) {
    *where = -1;
    uint64_t o = rd64(MAIN_BASE + inst_static);
    if (!plausible(o)) return -1;
    int off = 0, i = scan_state(o, 0, 0x100, ids, n, &off);
    if (i >= 0) { *where = off; return i; }
    uint64_t m = rd64(o + ptr_off);
    if (plausible(m) && (i = scan_state(m, 0, 0x80, ids, n, &off)) >= 0) { *where = 0x1000 + off; return i; }
    return -1;
}
// (hle/movie.c) a video decoder is running; absent in a build without the movie player
__attribute__((weak)) bool movie_video_playing(void) { return false; }

// (render thread, nvn/render_thread.h: a shared pair. The game thread decides the view state at its present; the render thread draws each
// queued frame with the state that frame was queued with. player: Link as xr_view_player reads him, captured on the game thread)
#include "../nvn/render_thread.h"
static struct ViewShared {
    XrViewState state;
    bool in_ev;
    bool cut_event;       // the current event is a cutscene, not a conversation (its name matched no LARECOMP_SSHD_TALK_EVENTS word)
    bool world_ok;        // a real 3D world frame has been drawn since the last title / stage load: only then is there a frozen world to dim behind a menu
    bool stereo;
    bool player_ok; float player_pos[3], player_yaw;
    char stage[9];
    float cam[12];        // the game's view matrix (main+0x5b30e78, 3x4 rows)
    bool text_live;       // the message window is changing (opening, typing, turning a page, closing): the reading panel is redrawn every frame
} g_view_sh[2] = {{.state = XV_PLAY}, {.state = XV_PLAY}};
RTHR_SHARE_CTOR(g_view_sh, false)
#define g_state (g_view_sh[rthr_side()].state)
#define g_in_ev (g_view_sh[rthr_side()].in_ev)
#define g_cut_event (g_view_sh[rthr_side()].cut_event)
#define g_world_ok (g_view_sh[rthr_side()].world_ok)
#define g_stereo (g_view_sh[rthr_side()].stereo)
static bool g_save_flat;   // the save menu (dLytSaveMgr) as a flat-screen state: OFF until its sInstance is verified (the guessed one gave a false hit; LARECOMP_SSHD_SAVE_FLAT=1 turns it on)
static bool g_cut_screen, g_cut_env;      // LARECOMP_SSHD_CUTSCENE=screen
static char g_talk_names[96] = "Talk,talk_cancel";
static bool g_asked_ev;   // this event was started by the player's own A or D-pad down (a talk, a sign, a chest, Fi): first person stays through it, from its first frame; an event that starts by itself may be a staged scene
static char g_ev_name[40];
static float g_cut_fade_s = 0.35f, g_cut_dist = 250.0f, g_cut_deg = 40.0f, g_backdrop = 0.7f;
static uint64_t shot_due;
static XrViewState shot_state;
static XrViewState g_forced = XV_COUNT;
static int g_enabled = -1;  // 1: any view feature wanted by env
static int g_log;
static bool g_off;     // LARECOMP_SSHD_VIEW=0: no view states at all, even in stereo (stereo play everywhere, menus edge to edge: for comparison)
static int g_first_person = -1;
static _Atomic float g_scale = 0.8f;

const char *xr_view_name(XrViewState s) {
    static const char *n[] = {"play", "cutscene", "menu", "map", "title", "loading", "talk", "shop", "movie", "?"};
    return n[s < XV_COUNT ? s : XV_COUNT];
}

static void env_init(void) {
    const char *f = getenv("LARECOMP_SSHD_VIEW_FORCE"), *v = getenv("LARECOMP_SSHD_VIEW"), *l = getenv("LARECOMP_SSHD_VIEW_LOG");
    g_first_person = getenv("LARECOMP_SSHD_FIRST_PERSON") && atoi(getenv("LARECOMP_SSHD_FIRST_PERSON")) != 0;
    g_log = l ? atoi(l) : 0;
    if (f) {
        for (int s = 0; s < XV_COUNT; s++) if (!strcmp(f, xr_view_name((XrViewState)s))) g_forced = (XrViewState)s;
        if (g_forced == XV_COUNT) LOG("[xr_view] LARECOMP_SSHD_VIEW_FORCE=%s is not a state (play cutscene menu map title loading talk shop movie)\n", f);
    }
    const char *sc = getenv("LARECOMP_SSHD_SCREEN_SCALE");
    if (sc && atof(sc) > 0.1 && atof(sc) <= 1.0) atomic_store(&g_scale, (float)atof(sc));
    { const char *c = getenv("LARECOMP_SSHD_CUTSCENE"); g_cut_env = c != NULL; g_cut_screen = c && !strcmp(c, "screen"); }
    { const char *c = getenv("LARECOMP_SSHD_SAVE_FLAT"); if (c && atoi(c) != 0) g_save_flat = true; }
    { const char *t = getenv("LARECOMP_SSHD_TALK_EVENTS"); if (t && *t) snprintf(g_talk_names, sizeof g_talk_names, "%s", t); }
    if (getenv("LARECOMP_SSHD_CUT_FADE")) g_cut_fade_s = (float)atof(getenv("LARECOMP_SSHD_CUT_FADE"));
    if (getenv("LARECOMP_SSHD_CUT_DIST")) g_cut_dist = (float)atof(getenv("LARECOMP_SSHD_CUT_DIST"));
    if (getenv("LARECOMP_SSHD_CUT_DEG")) g_cut_deg = (float)atof(getenv("LARECOMP_SSHD_CUT_DEG"));
    if (getenv("LARECOMP_SSHD_BACKDROP")) g_backdrop = (float)atof(getenv("LARECOMP_SSHD_BACKDROP"));
    g_off = v && atoi(v) == 0 && g_forced == XV_COUNT;
    g_enabled = g_forced != XV_COUNT || g_first_person || (v && atoi(v) != 0) || g_log;
    // Screen mode (menu, map, title, loading, movies -> the flat virtual screen, sized by xr_comfort.h) is ON whenever stereo is on, on every path:
    // the PC side-by-side preview, the stream host and the Quest. LARECOMP_SSHD_VIEW=0 turns it off. Talk, shops and (by default) cutscenes stay 3D.
    LOG("[xr_view] screen mode in stereo: %s (LARECOMP_SSHD_VIEW=0 turns it off)\n", g_off ? "OFF" : "on");
    LOG("[xr_view] 3D: dialogue, shops, item-get; cutscenes %s (LARECOMP_SSHD_CUTSCENE=3d|screen); conversation event names contain \"%s\"; cut fade %.2f s (jump %.0f units / %.0f deg); menu backdrop dim %.2f\n",
        g_cut_screen ? "on the flat screen" : "3D", g_talk_names, (double)g_cut_fade_s, (double)g_cut_dist, (double)g_cut_deg, (double)g_backdrop);
    if (g_enabled) LOG("[xr_view] on: force %s, first person %d, log %d, screen scale %.2f\n", g_forced == XV_COUNT ? "-" : xr_view_name(g_forced), g_first_person, g_log, (double)atomic_load(&g_scale));
}

// raw signals
typedef struct {
    bool title; uint64_t ctrl; int mgr_hits; int mgr_off[4], mgr_id[4]; XrViewState mgr_view; int event; int event_flags; bool ev_ok;
    int msg, msg_at, simple, simple_at, shop, shop_at, save, save_at, tut, tut_at;   // state index in k_msg / k_simple / k_shop (-1 = not found), where it was found
    bool msg_open, simple_open, shop_open, save_open, tut_open, movie;
    char evname[40]; int evname_at;
} Sig;

bool xr_view_event_running(void) {
    uint64_t e = rd64(MAIN_BASE + OFF_EVENT);
    if (e < GUEST_LO || e >= GUEST_HI || (e & 7)) return false;
    int st = (int)rd32(e + OFF_EVENT_STATE);
    return st != 0 && st != 7;
}
// The event manager's current event name: the first NUL-ended identifier (3..31 chars of [A-Za-z0-9_]) in 0x40..0x240, at a 4-byte boundary, whose predecessor is not a name character.
static void event_name(uint64_t e, char *out, int *at) {
    out[0] = 0, *at = -1;
    const uint8_t *b = (const uint8_t *)(uintptr_t)e;
    for (int o = 0x40; o < 0x240; o += 4) {
        int n = 0;
        while (n < 32 && ((b[o + n] >= '0' && b[o + n] <= '9') || (b[o + n] >= 'A' && b[o + n] <= 'Z') || (b[o + n] >= 'a' && b[o + n] <= 'z') || b[o + n] == '_')) n++;
        if (n >= 3 && n < 32 && b[o + n] == 0 && !(b[o] >= '0' && b[o] <= '9')) {
            int s = o;   // the name may begin before the first aligned word found: without this "DeadDamage" read as "Damage", "ShortDiveStart" as "tDiveStart"
            while (s > 0x20 && o + n - s < 31 && ((b[s - 1] >= '0' && b[s - 1] <= '9') || (b[s - 1] >= 'A' && b[s - 1] <= 'Z') || (b[s - 1] >= 'a' && b[s - 1] <= 'z') || b[s - 1] == '_')) s--;
            n += o - s, o = s;
            memcpy(out, b + o, (size_t)n + 1), *at = o;
            return;
        }
    }
}

static void read_signals(Sig *s) {
    memset(s, 0, sizeof *s);
    s->mgr_view = XV_PLAY;
    s->title = rd64(MAIN_BASE + OFF_TITLE) != 0;
    uint64_t c = rd64(MAIN_BASE + OFF_CTRL);
    if (plausible(c)) {
        s->ctrl = c;
        for (uint64_t o = CTRL_MGR; o < CTRL_MGR_END; o += 8) {
            uint64_t v = rd64(c + o);
            if (v < MAIN_BASE) continue;
            for (int i = 0; i < N_IDS; i++)
                if (v == MAIN_BASE + k_ids[i].off) {
                    if (s->mgr_hits < 4) s->mgr_off[s->mgr_hits] = (int)o, s->mgr_id[s->mgr_hits] = i;
                    s->mgr_hits++;
                }
        }
        // the current state id: the first field of the manager that holds one (see the doc: which field is which)
        if (s->mgr_hits) s->mgr_view = k_ids[s->mgr_id[0]].view;
        s->msg = layout_state(OFF_MSG, 0x68, k_msg, N_MSG, &s->msg_at);
        s->simple = layout_state(OFF_SIMPLE, 0x80, k_simple, N_SIMPLE, &s->simple_at);
        s->shop = layout_state(OFF_SHOP, 0x148, k_shop, N_SHOP, &s->shop_at);
        s->save = layout_state(OFF_SAVE, 0x80, k_save, N_SAVE, &s->save_at);
        s->save_open = s->save >= 0 && !k_save[s->save].idle;
        s->msg_open = s->msg >= 0 && !k_msg[s->msg].idle;
        s->simple_open = s->simple >= 0 && !k_simple[s->simple].idle;
        s->shop_open = s->shop >= 0 && !k_shop[s->shop].idle;
    }
    s->tut = layout_state(OFF_TUT, 0x68, k_tut, N_TUT, &s->tut_at);   // (its own object: also on the title / file select, where there is no control game)
    s->tut_open = s->tut >= 0 && !k_tut[s->tut].idle;
    uint64_t e = rd64(MAIN_BASE + OFF_EVENT);
    if (plausible(e)) {
        s->ev_ok = true, s->event = (int)rd32(e + OFF_EVENT_STATE), s->event_flags = (int)rd32(e + OFF_EVENT_FLAGS);
        if (s->event != 0 && s->event != 7) event_name(e, s->evname, &s->evname_at);
    }
    s->movie = movie_video_playing();
}

static bool name_is_talk(const char *n) {
    if (!n[0]) return false;
    char list[96];
    snprintf(list, sizeof list, "%s", g_talk_names);
    for (char *w = strtok(list, ","); w; w = strtok(NULL, ","))
        if (*w && strstr(n, w)) return true;
    return false;
}

static XrViewState decide(const Sig *s) {
    static int ev_on, ev_off, load_n, talk_hold, shop_hold, ctrl_n;
    if (s->title) { load_n = 0; g_in_ev = false; g_cut_event = false; return XV_TITLE; }
    if (s->movie) { g_cut_event = false; return XV_MOVIE; }   // the game's own video files (the opening, the ending): always the flat screen
    if (!s->ctrl) {
        g_in_ev = false;  // (a stage change ends the event; its state is read again from the new scene)
        g_cut_event = false;
        talk_hold = shop_hold = 0;
        ctrl_n = 0;
        if (++load_n >= 2) return XV_LOADING;   // (2 frames, was 4: a loading screen drawn in a mono pass flickered between the eyes while the view was still stereo)
        return g_state == XV_PLAY || g_state == XV_CUTSCENE || g_state == XV_TALK || g_state == XV_SHOP ? g_state : XV_LOADING; }
    load_n = 0;
    if (g_state != XV_LOADING) ctrl_n = 0;
    else if (++ctrl_n < 8) return XV_LOADING;   // the scene exists again but a loading screen is often still fading: stay on the flat screen 8 frames longer
    if (s->tut_open) { talk_hold = shop_hold = 0; return XV_MENU; }   // the controller card: a flat 2D screen (the world, if any, dimmed behind it)
    if (s->mgr_view != XV_PLAY) { talk_hold = shop_hold = 0; return s->mgr_view; }   // pause / Gear / map: the flat screen
    if (s->save_open && g_save_flat) { talk_hold = shop_hold = 0; return XV_MENU; }   // the save menu: the flat screen
    // a cutscene / event: mState != 0; a couple of frames in, longer out, so a one-frame event does not flash the screen
    if (s->event != 0 && s->event != 7) { ev_on++; ev_off = 0; } else { ev_off++; ev_on = 0; }
    if (!g_in_ev && ev_on >= 3) g_in_ev = true;
    if (g_in_ev && ev_off >= 20) g_in_ev = false;
    // a conversation or a cutscene: by the event's name when one was read ("...Talk..." = conversation); an event with no readable name counts as a cutscene
    {   // the game gives an ordinary talk no name to tell it by ("dMedicine"), and its camera runs some 40 frames before the first message: what tells it is that the
        // player just asked - a fresh press of A (talk, examine) or D-pad down (Fi, the X tap). A fresh press, not the button held, and
        // running into a story trigger must still be the story scene it is.
        static int since = 1000;
        static uint64_t was;
        static bool was_ev;
        extern uint64_t input_buttons_now(void);
        uint64_t b = input_buttons_now() & (1u << 0 | 1u << 15);   // (A, D-pad down)
        since = b & ~was ? 0 : since < 1000 ? since + 1 : since;
        was = b;
        bool ev = s->event != 0 && s->event != 7;
        if (ev && !was_ev && !g_in_ev) g_asked_ev = since <= 20;
        else if (!ev && !g_in_ev) g_asked_ev = false;
        was_ev = ev;
    }
    g_cut_event = g_in_ev && !g_asked_ev && !name_is_talk(s->evname[0] ? s->evname : g_ev_name);
    // the message window / shop layout (held a little after they close: a conversation has gaps between messages, and the camera must not change in them)
    if (s->shop_open) shop_hold = 45; else if (shop_hold > 0) shop_hold--;
    if (s->msg_open || s->simple_open) talk_hold = 45; else if (talk_hold > 0) talk_hold--;
    if (shop_hold) return XV_SHOP;
    if (talk_hold) return XV_TALK;
    return g_in_ev ? (g_asked_ev ? XV_TALK : XV_CUTSCENE) : XV_PLAY;
}

static void log_change(uint64_t frame, XrViewState ns, const Sig *s) {
    const uint8_t *st = (const uint8_t *)(uintptr_t)(MAIN_BASE + OFF_STAGE);
    char stage[9] = {0};
    for (int i = 0; i < 8 && st[i] >= 0x20 && st[i] < 0x7f; i++) stage[i] = (char)st[i];
    LOG("[xr_view] frame %llu: %s -> %s (title %d, ctrl %s, event state %d flags %#x name \"%s\"%s, msg %s, simple %s, shop %s, save %s, movie %d, card %s, stage %s)\n", (unsigned long long)frame,
        xr_view_name(g_state), xr_view_name(ns), s->title, s->ctrl ? "yes" : "no", s->event, s->event_flags, s->evname, s->ev_ok ? "" : " (no manager)",
        s->msg >= 0 ? k_msg[s->msg].name : "?", s->simple >= 0 ? k_simple[s->simple].name : "?", s->shop >= 0 ? k_shop[s->shop].name : "?", s->save >= 0 ? k_save[s->save].name : "?", s->movie, s->tut >= 0 ? k_tut[s->tut].name : "?", stage);
    if (g_log >= 2) {
        LOG("[xr_view]   state-manager fields:");
        for (int i = 0; i < s->mgr_hits && i < 4; i++) LOG(" +0x%x=%s", s->mgr_off[i], k_ids[s->mgr_id[i]].name);
        LOG(" (%d hits); msg found at %#x, simple at %#x, shop at %#x, save at %#x, event name at %#x; cutscene event %d\n", s->mgr_hits, s->msg_at, s->simple_at, s->shop_at, s->save_at, s->evname_at, g_cut_event);
    }
}

void xr_view_update(uint64_t frame, bool stereo) {
    if (g_enabled < 0) env_init();
    g_stereo = stereo;
    { extern void xr_fp_tick(uint64_t frame); xr_fp_tick(frame); }
    if (!stereo && !g_enabled) return;
    if (g_off) { g_state = XV_PLAY; return; }
    if (!g_is_skyward_100) return;
    Sig s;
    read_signals(&s);
    if (s.evname[0]) snprintf(g_ev_name, sizeof g_ev_name, "%s", s.evname); else if (!g_in_ev && s.event == 0) g_ev_name[0] = 0;
    XrViewState ns = g_forced != XV_COUNT ? g_forced : decide(&s);
    {   // the reading panel's redraw rate (xr_view_text_live): every frame while a window is not standing still, and for 15 frames after any change of it
        static int l_msg = -2, l_simple = -2, l_shop = -2, since;
        if (s.msg != l_msg || s.simple != l_simple || s.shop != l_shop || ns != g_state) since = 0; else if (since < 1000) since++;
        l_msg = s.msg, l_simple = s.simple, l_shop = s.shop;
        const char *m = s.msg_open ? k_msg[s.msg].name : NULL;
        const bool waiting = m && (strncmp(m, "WaitKey", 7) == 0 || strstr(m, "Visible") != NULL);   // (the game waits for a button: only its arrow moves)
        const bool still = (waiting && !s.simple_open) || (!s.msg_open && !s.simple_open && s.shop_open);
        g_view_sh[0].text_live = !still || since < 15;
    }
    // the finer signals are logged when they change on their own too (an event name, a message window opening inside one event)
    static int l_msg = -2, l_simple = -2, l_shop = -2, l_save = -2, l_event = -1;
    static char l_name[40];
    if (g_log && (s.msg_open != (l_msg > 0) || s.simple_open != (l_simple > 0) || s.shop_open != (l_shop > 0) || s.save_open != (l_save > 0) || (s.event != l_event && ns == g_state) || strcmp(l_name, s.evname))) {
        LOG("[xr_view] frame %llu: signals: msg %s (%d) simple %s (%d) shop %s (%d) save %s (%d) event %d flags %#x name \"%s\" movie %d -> state %s\n", (unsigned long long)frame,
            s.msg >= 0 ? k_msg[s.msg].name : "?", s.msg_open, s.simple >= 0 ? k_simple[s.simple].name : "?", s.simple_open, s.shop >= 0 ? k_shop[s.shop].name : "?", s.shop_open, s.save >= 0 ? k_save[s.save].name : "?", s.save_open,
            s.event, s.event_flags, s.evname, s.movie, xr_view_name(ns));
    }
    l_msg = s.msg_open ? 1 : 0, l_simple = s.simple_open ? 1 : 0, l_shop = s.shop_open ? 1 : 0, l_save = s.save_open ? 1 : 0, l_event = s.event, snprintf(l_name, sizeof l_name, "%s", s.evname);
    {   // LARECOMP_SSHD_VIEW_HEAD_SWEEP=1: a synthetic head that looks around (yaw +-22 deg over 8 s, pitch +-8 over 11 s) while the view is 3D: test without a headset
        static int sweep = -1;
        if (sweep < 0) { const char *e = getenv("LARECOMP_SSHD_VIEW_HEAD_SWEEP"); sweep = e && atoi(e) != 0; }
        if (sweep > 0 && stereo) {
            float t = (float)frame / 60.0f;
            if (g_state != XV_TITLE && !xr_view_screen_mode()) xr_head_set(true, 22.0f * sinf(t * 0.7853982f) * 0.01745329f, 8.0f * sinf(t * 0.5712f) * 0.01745329f);
        }
    }
    xr_lock_tick(frame, stereo, stereo && (g_state == XV_PLAY || g_state == XV_SHOP) && !xr_view_screen_mode());
    static uint64_t st_frame, st_ns;   // fps of each state (presents / second while in it), logged when it ends
    { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
      if (!st_ns) st_frame = frame, st_ns = now_ns;
      if (ns != g_state) {
          if (frame > st_frame + 10 && now_ns > st_ns) LOG("[xr_view] %s lasted %llu presents, %.1f fps\n", xr_view_name(g_state), (unsigned long long)(frame - st_frame), (double)(frame - st_frame) * 1e9 / (double)(now_ns - st_ns));
          st_frame = frame, st_ns = now_ns;
      } }
    if (ns != g_state) {
        log_change(frame, ns, &s);
        g_state = ns;
        if (ns == XV_TITLE || ns == XV_LOADING) g_world_ok = false;
        shot_due = frame + (ns == XV_TITLE ? 900 : 30), shot_state = ns;  // (the title starts with a movie: later)
    }
    if (stereo && !g_world_ok && xr_view_world_frame()) {   // a main camera was drawn in a 3D state: the eye images now hold a real world frame (never an uninitialised one)
        extern bool xr_eye_main_fov(float *p00, float *p11, uint64_t *age);
        float p00, p11;
        uint64_t age;
        if (xr_eye_main_fov(&p00, &p11, &age) && age <= 2) { g_world_ok = true; LOG("[xr_view] frame %llu: a world frame exists: menus get the dimmed backdrop from now on\n", (unsigned long long)frame); }
    }
    {   // the controller card (dLytControllerTutorial_c, "Point the Joy-Con (R) at the screen and press Y"): a hint, then Y pressed for the player
        extern volatile int g_inject_y;
        extern void coop_toast_push(const char *text) __attribute__((weak));
        static uint64_t since;
        static int tries, ac = -1;
        if (ac < 0) { const char *e = getenv("LARECOMP_SSHD_AUTO_CALIBRATE"); ac = !(e && atoi(e) == 0); }
        extern bool input_joydual_style(void);
        if (s.tut_open && (stereo || input_joydual_style())) {
            if (!since) {
                since = frame, tries = 0;
                LOG("[xr_view] frame %llu: the controller card is open (%s)%s\n", (unsigned long long)frame, k_tut[s.tut].name, ac ? ": Y is pressed for you in 2 s" : "");
                if (coop_toast_push) coop_toast_push(ac ? "Calibrating: hold your right controller still, pointing ahead" : "Point your right controller ahead and press Y on the left controller");
            }
            if (ac && s.tut == 2 && frame >= since + 120 + (uint64_t)tries * 240 && tries < 4) {   // (Wait state: the card is up)
                g_inject_y = 1, tries++;
                LOG("[xr_view] frame %llu: auto-calibrate: Y pressed (try %d)\n", (unsigned long long)frame, tries);
            }
            if ((!ac || tries >= 4) && coop_toast_push && (frame - since) % 360 == 300) coop_toast_push("Point your right controller ahead and press Y on the left controller");
        } else since = 0;
        // The card's own layout state could not be found (dLytControllerTutorial_c's sInstance reads "Invisible" while the card is up: probably another object shows it). What is
        // known: with LARECOMP_SSHD_JOYDUAL the card sits on the title scene after the file-select A and waits for Y. So with JOYDUAL, the title scene gets a Y press (8 presents) every
        // 5 s from present 900 on until a stage loads. (Y does nothing on the title / file select.)
        static int jd = -1;
        if (jd < 0) { extern bool input_joydual_style(void); jd = input_joydual_style(); }
        if (ac && jd && g_state == XV_TITLE && frame >= 900 && frame % 300 == 0) {
            g_inject_y = 1;
            LOG("[xr_view] frame %llu: JOYDUAL on the title scene: Y pressed for the controller card (every 300 presents until a stage loads)\n", (unsigned long long)frame);
        }
    }
    // LARECOMP_SSHD_VIEW_SHOTS=<dir>: a window screenshot 30 presents after every state change (<dir>/view_<n>_<state>.png)
    static const char *shots_dir;
    static int shots_init;
    if (!shots_init) {
        shots_init = 1;
        shots_dir = getenv("LARECOMP_SSHD_VIEW_SHOTS");
        if (shots_dir && *shots_dir) {  // (the folder may not exist: make it, parents too, or every shot is lost silently)
            char d[512];
            snprintf(d, sizeof d, "%s", shots_dir);
            for (char *q = d + 1; *q; q++)
                if (*q == '/' || *q == '\\') { char c = *q; *q = 0; MKDIR_1(d); *q = c; }
            MKDIR_1(d);
        }
    }
    {   // LARECOMP_SSHD_VIEW_SHOT_EVERY=<n>[:<from>]: also a window screenshot every n presents (from that present on), <dir>/view_f<present>_<state>.png
        static long every = -2, from;
        if (every == -2) { const char *e = getenv("LARECOMP_SSHD_VIEW_SHOT_EVERY"); every = e ? atol(e) : 0; if (e && strchr(e, ':')) from = atol(strchr(e, ':') + 1); }
        extern char g_window_shot_request[256];
        if (shots_dir && every > 0 && (long)frame >= from && frame % (uint64_t)every == 0 && !g_window_shot_request[0])
            snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/view_f%06llu_%s.png", shots_dir, (unsigned long long)frame, xr_view_name(g_state));
    }
    if (shots_dir && shot_due && frame >= shot_due) {
        static int n;
        extern char g_window_shot_request[256];
        snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/view_%02d_%s.png", shots_dir, ++n, xr_view_name(shot_state));
        LOG("[xr_view] window shot %s\n", g_window_shot_request);
        shot_due = 0;
    }
    if (g_log >= 2 && frame % 300 == 0 && frame > 600) {   // (card hunt) what the tutorial's static holds, and the first words of it
        uint64_t o = rd64(MAIN_BASE + OFF_TUT);
        LOG("[xr_view] f%llu card object %llx (plausible %d) state %d:", (unsigned long long)frame, (unsigned long long)o, plausible(o), s.tut);
        if (plausible(o)) for (int i = 0x60; i < 0xe0; i += 8) LOG(" %llx", (unsigned long long)rd64(o + (uint64_t)i));
        LOG("\n");
    }
    if (g_log >= 3 && frame % 30 == 0) {
        LOG("[xr_view] f%llu raw: title %d ctrl %llx mgr_hits %d", (unsigned long long)frame, s.title, (unsigned long long)s.ctrl, s.mgr_hits);
        for (int i = 0; i < s.mgr_hits && i < 4; i++) LOG(" +0x%x=%s", s.mgr_off[i], k_ids[s.mgr_id[i]].name);
        LOG(" event %d next-stage-first-char %c\n", s.event, *(const char *)(uintptr_t)(MAIN_BASE + OFF_NEXT_STAGE));
    }
}

XrViewState xr_view_state(void) { return g_state; }
int xr_view_state_int(void) { return (int)g_state; }
bool xr_view_text_live(void) { return g_view_sh[rthr_side()].text_live; }
// The flat virtual screen: the true full-screen states; a cutscene only when asked for (LARECOMP_SSHD_CUTSCENE=screen), a conversation inside one included (no flip-flop between the two views).
extern bool menu_input_captured(void);   // runtime/ui/menu.mm: the overlay menu / the name dialog is up
// The VR menu (hold left X) is a card at the left hand while the game keeps drawing live stereo 3D: only in the 3D world views (a state that is a flat screen anyway
// - title, loading, the game's own pause / map - keeps the old way) and not while the name dialog / on-screen keyboard is up (those are the flat screen's).
extern bool menu_is_open(void);        // runtime/ui/menu.mm
extern bool menu_keyboard_up(void);    // runtime/ui/menu.mm
static bool state_is_screen(void) {
    switch (g_state) {
    case XV_MENU: case XV_MAP: case XV_TITLE: case XV_LOADING: case XV_MOVIE: return true;
    case XV_CUTSCENE: return g_cut_screen || xr_chase_wants_screen();
    case XV_TALK: return (g_cut_screen && g_cut_event) || xr_chase_wants_screen();
    default: return xr_chase_wants_screen();
    }
}
bool xr_view_menu_card(void) { return g_stereo && xr_vrcfg_card_capable() && !g_off && menu_is_open() && !menu_keyboard_up() && !state_is_screen(); }
bool xr_view_menu_needs_flat(void) { return g_stereo && !g_off && menu_input_captured() && !xr_view_menu_card(); }
bool xr_view_screen_mode(void) {
    if (!g_stereo) return false;
    if (!g_cut_env) g_cut_screen = g_settings.vr_cut_screen;   // (VR menu: Cutscenes 3D / screen, live)
    if (xr_view_menu_needs_flat()) return true;   // our overlay (the name dialog + on-screen keyboard; the menu when it cannot be a card) is drawn on the flat screen: the comfort box, full resolution, the laser reaches it
    switch (g_state) {
    case XV_MENU: case XV_MAP: case XV_TITLE: case XV_LOADING: case XV_MOVIE: return true;
    case XV_CUTSCENE: return g_cut_screen || xr_chase_wants_screen();
    case XV_TALK: return (g_cut_screen && g_cut_event) || xr_chase_wants_screen();
    default: return xr_chase_wants_screen();
    }
}
// Dynamic eye resolution: the XR window image is made as big as the best state needs (LARECOMP_XR_RES), and the game renders into it at a
// factor of that size per view state: LARECOMP_SSHD_RES_PLAY (default 1) while playing, LARECOMP_SSHD_RES_HI (default 1) in cutscenes, conversations, shops and the
// flat states (menu, map, title, loading, movie). Example for a 1920x1080 window: RES_PLAY=0.667 (1280x720 in play), RES_HI=1 (1920x1080 in a cutscene).
// Every change reallocates the render targets (a short hitch), so the high resolution is kept 3 s after the last high-state frame (no flip-flop between talk and play).
float g_xr_res_at;   // test hook (device.c vrq_phases, LARECOMP_SSHD_RES_AT): a frame-timed factor that overrides the per-state ones
float xr_view_res_scale(void) {
    if (g_xr_res_at > 0.2f) return g_xr_res_at;
    static float lo = -1, hi = 1;
    static uint64_t hi_until;
    if (lo < 0) {
        const char *a = getenv("LARECOMP_SSHD_RES_PLAY"), *b = getenv("LARECOMP_SSHD_RES_HI");
        lo = a && atof(a) > 0.2 && atof(a) <= 1.0 ? (float)atof(a) : 1.0f;
        hi = b && atof(b) > 0.2 && atof(b) <= 1.0 ? (float)atof(b) : 1.0f;
        if (lo != 1.0f || hi != 1.0f) LOG("[xr_view] dynamic eye resolution: x%.3f in play, x%.3f in cutscenes / talk / flat states of the window image\n", (double)lo, (double)hi);
    }
    if (!g_stereo || g_off || lo == hi) return lo == hi ? lo : 1.0f;
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    if (g_state != XV_PLAY) hi_until = now + 180;
    return now < hi_until ? hi : lo;
}
bool xr_view_stereo(void) { return g_stereo; }
float xr_view_screen_scale(void) { return atomic_load(&g_scale); }
bool xr_view_world_frame(void) { return g_stereo && !g_off && g_backdrop > 0.001f && g_state != XV_TITLE && g_state != XV_LOADING && g_state != XV_MOVIE && !xr_view_screen_mode(); }
float xr_view_backdrop(void) {
    if (g_enabled < 0) env_init();
    return g_stereo && !g_off && g_world_ok && (g_state == XV_MENU || g_state == XV_MAP) && g_backdrop > 0.001f ? (g_backdrop > 1.0f ? 1.0f : g_backdrop) : 0.0f;
}
bool xr_view_in_event(void) { return g_in_ev; }

bool xr_view_first_person(void) {
    if (g_first_person < 0) env_init();
    // LARECOMP_SSHD_FIRST_PERSON_AT=<present frame>[:<frame>]: first person from the first frame on, off again from the second (test: a pair of shots in one run)
    static long on_at = -2, off_at = -1;
    if (on_at == -2) {
        const char *e = getenv("LARECOMP_SSHD_FIRST_PERSON_AT");
        on_at = e ? atol(e) : -1;
        if (e && strchr(e, ':')) off_at = atol(strchr(e, ':') + 1);
    }
    static int fp_env = -1;
    if (fp_env < 0) fp_env = getenv("LARECOMP_SSHD_FIRST_PERSON") != NULL;
    bool on = fp_env ? g_first_person > 0 : g_settings.vr_first_person;   // (the VR menu's First person row; the env var wins)
    if (on_at >= 0) {
        extern uint64_t renderer_present_count(void);
        long f = (long)renderer_present_count();
        on = f >= on_at && (off_at < 0 || f < off_at);
    }
        // a conversation or a message in an event keeps the player's own eyes (the game's conversation camera floats high over Link's shoulder: owner); only a
    // message-less event (a real cutscene) uses its own camera. The first-person camera only places the eye at Link's head and keeps the player's heading (xr_firstperson.c).
    return on && (g_state == XV_PLAY || g_state == XV_SHOP || g_state == XV_TALK);
}
static bool view_player_live(float pos[3], float *yaw);
#define OFF_CAM_VIEW 0x5b30e78ull
static void stage_live(char out[9]) {
    const uint8_t *st = (const uint8_t *)(uintptr_t)(MAIN_BASE + OFF_STAGE);
    memset(out, 0, 9);
    for (int i = 0; i < 8 && st[i] >= 0x20 && st[i] < 0x7f; i++) out[i] = (char)st[i];
}
static void view_capture(void) {
    struct ViewShared *v = &g_view_sh[0];
    if (!g_is_skyward_100) return;
    v->player_ok = view_player_live(v->player_pos, &v->player_yaw);
    stage_live(v->stage);
    memcpy(v->cam, (const void *)(uintptr_t)(MAIN_BASE + OFF_CAM_VIEW), sizeof v->cam);
}
// The game's current view matrix (3x4 rows): the game's own memory, or on the render thread the copy taken when the frame it draws was queued.
const float *xr_view_game_cam(void) { return rthr_render() ? g_view_sh[1].cam : (const float *)(uintptr_t)(MAIN_BASE + OFF_CAM_VIEW); }
__attribute__((constructor)) static void view_capture_ctor(void) { rthr_capture(view_capture); }
void xr_view_stage(char out[9]) {   // the stage of the frame being drawn ("B400"; "" = none)
    if (!g_is_skyward_100) { memset(out, 0, 9); return; }
    if (rthr_render()) memcpy(out, g_view_sh[1].stage, 9);
    else stage_live(out);
}
bool xr_view_player(float pos[3], float *yaw) {
    if (rthr_render()) {  // (the render thread: Link as he was when the frame being drawn was queued, not where the game has moved him since)
        const struct ViewShared *v = &g_view_sh[1];
        if (v->player_ok) memcpy(pos, v->player_pos, 12), *yaw = v->player_yaw;
        return v->player_ok;
    }
    return view_player_live(pos, yaw);
}
static bool view_player_live(float pos[3], float *yaw) {
    uint64_t p = rd64(MAIN_BASE + OFF_PLAYER);
    if (!plausible(p) || rd64(p) != MAIN_BASE + 0x1637D28ull) return false;  // (Link's vtable, as runtime/coop/coop_sshd.c)
    for (int i = 0; i < 3; i++) { uint32_t u = rd32(p + 0x144 + 4 * i); memcpy(&pos[i], &u, 4); if (!isfinite(pos[i])) return false; }
    int16_t y = (int16_t)*(volatile uint16_t *)(uintptr_t)(p + 0x13e);
    *yaw = (float)y * 3.14159265f / 32768.0f;
    return true;
}

// ---- camera cuts: the fade from black that keeps a hard cut of a cutscene camera comfortable in a headset
#define MAX_CUT_CAMS 8
static struct { uint64_t obj, seen; float pos[3], at[3]; } g_cc[MAX_CUT_CAMS];
static _Atomic uint64_t g_cut_at;   // present count of the last cut + 1 (0 = none)
void xr_view_note_camera(uint64_t cam, const float pos[3], const float at[3]) {
    if (g_enabled < 0) env_init();
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    int i, fr = -1;
    for (i = 0; i < MAX_CUT_CAMS; i++) {
        if (g_cc[i].obj == cam) break;
        if (g_cc[i].obj && now > g_cc[i].seen + 120) g_cc[i].obj = 0;
        if (!g_cc[i].obj && fr < 0) fr = i;
    }
    if (i == MAX_CUT_CAMS) {   // a camera seen for the first time: no cut yet
        if (fr < 0) return;
        i = fr, g_cc[i].obj = cam;
        memcpy(g_cc[i].pos, pos, 12), memcpy(g_cc[i].at, at, 12), g_cc[i].seen = now;
        return;
    }
    bool event_view = g_stereo && g_cut_fade_s > 0.01f && !(g_asked_ev && xr_view_first_person()) && (g_state == XV_CUTSCENE || g_state == XV_TALK || g_in_ev);
    if (event_view && now <= g_cc[i].seen + 3) {
        float d = sqrtf((pos[0] - g_cc[i].pos[0]) * (pos[0] - g_cc[i].pos[0]) + (pos[1] - g_cc[i].pos[1]) * (pos[1] - g_cc[i].pos[1]) + (pos[2] - g_cc[i].pos[2]) * (pos[2] - g_cc[i].pos[2]));
        float a[3] = {at[0] - pos[0], at[1] - pos[1], at[2] - pos[2]}, b[3] = {g_cc[i].at[0] - g_cc[i].pos[0], g_cc[i].at[1] - g_cc[i].pos[1], g_cc[i].at[2] - g_cc[i].pos[2]};
        float la = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), lb = sqrtf(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
        float ang = la > 1e-3f && lb > 1e-3f ? acosf(fmaxf(-1.0f, fminf(1.0f, (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (la * lb)))) * 57.29578f : 0.0f;
        uint64_t last = atomic_load(&g_cut_at);
        if ((d > g_cut_dist || ang > g_cut_deg) && (!last || now > last + 20)) {
            atomic_store(&g_cut_at, now + 1);
            LOG("[xr_view] frame %llu: camera cut in %s (moved %.0f units, turned %.0f deg): fade from black %.2f s\n", (unsigned long long)now, xr_view_name(g_state), (double)d, (double)ang, (double)g_cut_fade_s);
        }
    }
    memcpy(g_cc[i].pos, pos, 12), memcpy(g_cc[i].at, at, 12), g_cc[i].seen = now;
}
float xr_view_cut_fade(void) {
    uint64_t at = atomic_load(&g_cut_at);
    if (!at || g_cut_fade_s <= 0.01f) return 0.0f;
    extern uint64_t renderer_present_count(void);
    float t = (float)(renderer_present_count() + 1 - at) / 60.0f;   // the frame being composed is at + 1 at the earliest
    if (t < 0.05f) return 1.0f;                                       // (3 frames of black: the cut itself is hidden)
    if (t >= g_cut_fade_s) return 0.0f;
    float k = 1.0f - (t - 0.05f) / (g_cut_fade_s - 0.05f);
    return k * k;
}

// The Quest stereo path (runtime/xr/xr_stereo.c) asks this each frame: true = the flat virtual screen (strong definition of its weak default).
bool xr_view_wants_flat(void) { return xr_view_screen_mode(); }
