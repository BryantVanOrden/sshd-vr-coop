// sshd-quest VR: view states (runtime/xr/xr_view.c). In stereo play the world is 3D; ONLY the true full-screen states (pause / Gear, map, the title and
// file select, loading, the game's movie files, and cutscenes when LARECOMP_SSHD_CUTSCENE=screen) switch to a flat virtual screen ("screen mode": the
// picture in mono, both eyes the same, no head turn of the game camera). Everything that happens in the 3D world stays stereo:
//   talk      the message window is open (NPC dialogue, item-get "You got X", sailcloth / harp prompts: the simple window): world stays 3D, text on the HUD panel
//   shop      the shop layout (Beedle, the Bazaar shops, Gondo, the potion shop) is open: world stays 3D, the UI on the HUD panel
//   cutscene  an in-engine event with no message window: stereo from the cutscene camera, the head turns it, a short fade at every camera cut
// Over a flat menu / map the last 3D world frame is kept as a dimmed backdrop (xr_view_backdrop) instead of black.
// Everything is OFF unless stereo is on (LARECOMP_SSHD_SBS=1 / the stream host / the XR path), or one of the env switches below is set,
// so the flat game is unchanged.
//   LARECOMP_SSHD_VIEW=0             no view states at all, even in stereo (the old edge-to-edge look); screen mode is otherwise ON whenever stereo is
//   LARECOMP_SSHD_VIEW=1             read the game's state and log changes even without stereo (no picture change)
//   LARECOMP_SSHD_VIEW_LOG=2         also log the raw signals (state-manager fields, event state) with every change
//   LARECOMP_SSHD_VIEW_FORCE=<state> play | cutscene | menu | map | title | loading | talk | shop | movie: use that state whatever the game says
//   LARECOMP_SSHD_SCREEN_SCALE=<f>   (only with LARECOMP_SSHD_COMFORT=0) size of the virtual screen as a fraction of each half; the default is xr_comfort.h: 60 degrees wide
//   LARECOMP_SSHD_FIRST_PERSON=1     in play / talk / shop, the game camera sits at Link's head (xr_head.c); never in a cutscene (it has its own camera)
//   LARECOMP_SSHD_CUTSCENE=3d|screen in-engine cutscenes: stereo from the cutscene camera (default) or the flat virtual screen. Conversations stay 3D either way.
//   LARECOMP_SSHD_TALK_EVENTS=<a,b>  event-name substrings that are conversations, not cutscenes (default "Talk")
//   LARECOMP_SSHD_CUT_FADE=<s>       fade from black after a camera cut in a cutscene / conversation (seconds, default 0.35, 0 = off)
//   LARECOMP_SSHD_CUT_DIST / _CUT_DEG  a cut is a camera that jumps this far (game units, default 250) or turns this much (degrees, default 40) in one frame
//   LARECOMP_SSHD_BACKDROP=<alpha>   how dark the frozen world behind a flat menu / map is drawn (alpha of black, default 0.7; 0 = plain black as before)
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { XV_PLAY, XV_CUTSCENE, XV_MENU, XV_MAP, XV_TITLE, XV_LOADING, XV_TALK, XV_SHOP, XV_MOVIE, XV_COUNT } XrViewState;

// Once per real present (render thread), before the picture is composed. stereo = the stereo preview / stream / XR path is on.
void xr_view_update(uint64_t frame, bool stereo);
XrViewState xr_view_state(void);
bool xr_view_in_event(void);          // a story scene / event is running (the game's event manager)
const char *xr_view_name(XrViewState s);
// True when stereo is on and the view is a full-screen state: show the picture mono on the flat screen, eye offset 0, no head turn.
bool xr_view_screen_mode(void);
// Size of the virtual screen as a fraction of one eye's half.
float xr_view_screen_scale(void);
// LARECOMP_SSHD_FIRST_PERSON=1 and the view is play / talk / shop: the LookAtCamera hook puts the camera at Link's head.
bool xr_view_first_person(void);
// An event runs right now (EventManager state, not 0 / 7): a door, a chest, a talk, a scene. The game thread.
bool xr_view_event_running(void);
// Link's position (3 floats, game units, y up) and yaw (radians); false when he is not there.
const float *xr_view_game_cam(void);   // the game's view matrix (3x4 rows, main+0x5b30e78); the render thread gets the queued frame's copy (nvn/render_thread.h)
bool xr_view_player(float pos[3], float *yaw);
// Render size factor of the XR window image for this present (1 = the whole window; LARECOMP_SSHD_RES_PLAY / _RES_HI, xr_view.c).
float xr_view_res_scale(void);
void xr_view_stage(char out[9]);   // the stage of the frame being drawn ("" = none)
// True when stereo is on (the preview, the stream host or the XR path), as xr_view_update was last told.
bool xr_view_stereo(void);
bool xr_view_menu_card(void);         // the VR menu is open and drawn on the card at the left hand (live 3D stays)
bool xr_view_menu_needs_flat(void);   // the menu / name dialog needs the flat screen

// ---- 3D cutscene comfort and the frozen backdrop (vr3d)
// A camera moved by the LookAtCamera hook (xr_head.c), with the position / target the GAME wanted: a jump is a cut (cutscene / conversation states only).
void xr_view_note_camera(uint64_t cam, const float pos[3], const float at[3]);
// Black fade over both eyes after a cut: 0 = none .. 1 = black, falling to 0 over LARECOMP_SSHD_CUT_FADE seconds (the world, not the HUD panel).
float xr_view_cut_fade(void);
// How dark the frozen last world frame is drawn behind the flat screen (alpha of black over it) for a menu / map; 0 = no backdrop (plain black).
float xr_view_backdrop(void);
// True while the picture being presented is a 3D world frame (stereo, not a screen-mode frame): the renderer keeps it as the backdrop of the next menu.
bool xr_view_world_frame(void);
