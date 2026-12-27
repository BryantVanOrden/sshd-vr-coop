// User settings (larecomp.ini next to the executable's working directory), edited from the in-game menu.
#pragma once
#include <stdbool.h>
#include <stddef.h>

enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12 };
// (11 was 67% of the display: larecomp.ini "67%" now loads as RES_Q75)
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows: AMD FSR 1 */, UPSCALE_NIS = 3 /* NVIDIA Image Scaling */, UPSCALE_FSR3 = 4 /* temporal: AMD FSR 3 (runtime/nvn/vulkan/motion.c, fsr3.cpp) */, UPSCALE_DLSS = 5 /* reserved (later helper) */ };
enum { FRAMEGEN_OFF = 0, FRAMEGEN_FSR3 = 1, FRAMEGEN_DLSS = 2 /* reserved */ };
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1, AA_FXAA = 2 };
enum { BLOOM_OFF = 0, BLOOM_LOW = 1, BLOOM_NORMAL = 2 };  // the game's own bloom / haze glow
enum { COLORBLIND_OFF, COLORBLIND_PROTAN, COLORBLIND_DEUTAN, COLORBLIND_TRITAN };
enum { PERF_OFF = 0, PERF_FPS = 1, PERF_FULL = 2 };  // the performance overlay (runtime/perfmon.c, F10)
// What a draw does when its shaders or pipeline are still compiling (renderer.m, vulkan/exec.c): hybrid skips only
// draws that are redrawn every frame and waits for the rest; wait never skips (stutters); async always skips
enum { SHADERS_HYBRID = 0, SHADERS_WAIT = 1, SHADERS_ASYNC = 2 };
enum { PROMPTS_AUTO = 0, PROMPTS_NINTENDO = 1, PROMPTS_XBOX = 2, PROMPTS_PLAYSTATION = 3, PROMPTS_KEYBOARD = 4, PROMPTS_TOUCH = 5, PROMPTS_STEAM = 6 };
enum { PROMPT_LOOK_LIGHT = 0, PROMPT_LOOK_DARK = 1 };
enum { CHAOS_LETTERS_OFF = 0, CHAOS_LETTERS_EXPLORED = 1, CHAOS_LETTERS_MAP = 2 /* explored, all with the Map */ };
enum { GAME_BUILD_FAST = 0, GAME_BUILD_OPTIMIZED = 1 };  // the start screen's game code build: runtime/gamebuild.h
// System language served to the game (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 15 };
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "ja", "en-US", "es", ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu ("Auto", "Japanese", ..., "Spanish")

typedef struct {
    int present_fifo;    // Android swapchain present mode: 1 FIFO (each image waits for the screen), 0 MAILBOX, -1 Automatic:
                         // FIFO on Adreno 7xx (the picture froze for seconds with MAILBOX), MAILBOX elsewhere
                         // (vulkan/device.c present_mode; LARECOMP_VK_PRESENT still overrides it)
    int aspect;          // ASPECT_*: unlocked = fill the window (wider/taller views), original = 16:9 with bars
    bool fullscreen;
    int res_mode;        // RES_MATCH, 1..4 (N x the Switch's 1080p), RES_DYNAMIC, RES_Q75/50/25 (share of the display)
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS, FSR 1: Windows)
    int frame_generation; // FRAMEGEN_*: interpolated frames between the game's (PC, off by default)
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    int aniso;           // anisotropic filtering at least this (2..16; 0 = the game's own): nvn_sampler_aniso
    float volume;        // master volume, 1 = 100%
    bool reverb;         // room reverb effect
    bool movie_audio;
    float music_volume;  // music only (the game's BGM players), 1 = the game's level: runtime/hle/snd_mix.c
    float sfx_volume;    // everything that is not music: effects, voices, ambience
    bool battle_music_normal; // false: only bosses switch to the battle music; normal enemies leave the area music playing
    bool voices;          // voice acting (runtime/hle/voices.c, sshd/docs/voices.md); needs voice packs
    float voice_volume;   // 0..1
    int perf_overlay;    // PERF_*: off, the frame rate, or the full overlay (F10 cycles them)
    int shader_compile;  // SHADERS_*: see shader_compile_mode
    bool hd_textures;    // external texture replacements, applied live on Vulkan
    bool reshade;        // load the bundled Windows ReShade layer on the next launch
    int frame_rate;       // 60 or 120; the Skyward Sword simulation step follows this target
    bool dpad_move;      // the d-pad (and arrow keys) move Link like the stick
    bool free_cam;       // right stick looks around without holding L
    float free_cam_sens; // camera-only stick speed, 0.25x to 2x
    bool mouse_controls; // mouse camera and combat while free camera look is enabled
    float mouse_sens;    // relative mouse speed, 0.25x to 4x
    float gyro_sens;     // controller gyro aim speed, 0.1x to 2x: runtime/hle/input.c motion_sample
    bool move_360;       // analog movement in any direction (the game snaps the stick to 8): runtime/hle/qol.c
    bool blur_removal;   // (legacy key) no tilt-shift blur at the top / bottom of the screen: now follows `painterly`
    bool painterly;      // the game's painterly softening (tilt-shift / distance blur); default off
    int bloom;           // BLOOM_*: the game's bloom / haze glow
    bool hide_hero_icon; // no Hero Mode icon on the HUD
    bool mirror_mode;    // the world mirrored left to right (Gameplay tab): renderers + runtime/hle/input.c
    bool amiibo;         // Fi's "Use amiibo" finds the player's loaded Zelda & Loftwing dump (runtime/services/nfp.c)
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int prompts;         // PROMPTS_*: button glyphs (auto = follow the controller SDL reports): runtime/nvn/texpatch.c
    int prompt_look;     // PROMPT_LOOK_*: those glyphs light like the game's own, or dark
    bool inv_keys;       // randomizer: show every dungeon's keys on the pause menu's Items page
    bool tracker;        // randomizer: check tracker on the pause menu's Map page
    int chaos_letters;   // CHAOS_LETTERS_*: room-shuffle doorway letters on the dungeon map
    bool aspect_asked;   // the start screen's one-time "authentic 16:9 or unlocked?" question was answered
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    int game_build;      // GAME_BUILD_*: a faster build of the game code, or faster game code (start screen, Set up)
    // cheats (runtime/ui/cheats.mm), applied every frame while a save is loaded
    bool cheat_hearts;   // health kept full
    bool cheat_stamina;  // the stamina gauge never drains (tools/patches.py STAMINA_STORE_SITE)
    bool cheat_rupees;   // rupees kept at 9900
    bool cheat_beetle;   // the Beetle's flight timer never runs out (tools/patches.py BEETLE_TIMER_SITE)
    bool cheat_dash;     // the Loftwing's dashes are never used up (tools/patches.py DASH_USE_SITE)
    bool cheat_skyward;  // the sword stays charged with a Skyward Strike (runtime/ui/cheats.mm)
    bool cheat_hookshot; // hookshot latches onto any surface (Gameplay tab; runtime/hle/hookshot.c; seeds made with it: always)
    bool no_buff_drops;  // no Guardian Acorns / Pieces of Power (Gameplay tab; runtime/hle/qol.c; seeds made with it: always)
    // difficulty (runtime/ui/difficulty.mm)
    float diff_damage;   // damage taken multiplier (1 = normal)
    bool diff_ohko;      // any hit kills
    bool diff_hero;      // Hero Mode flag forced on in the loaded save (2x damage, no recovery hearts)
    int colorblind;      // COLORBLIND_*: colour filter in the present shader (runtime/nvn/output_scale.c)
    int dash_max;        // Loftwing dash charges, 3 (the game's) to 7 (tools/patches.py DASH_START_SITE, DASH_CAP_SITE)
    float flight_speed;  // Loftwing forward speed multiplier (tools/patches.py FLIGHT_SPEED_SITE)
    float walk_speed;    // Link's walking / running speed multiplier (tools/patches.py WALK_SPEED_SITE)
    bool drop_hearts, drop_rupees, drop_ammo, drop_treasures;  // drop kinds allowed (tools/patches.py DROP_*, TREASURE_*)
    bool drop_always;    // drop tables and treasure rolls never come up empty (Cheats tab)
    // cosmetics (runtime/ui/cosmetics.mm; applied live by runtime/nvn/texpatch.c), never part of a seed
    int tunic;           // index into g_tunic_colours (0 = Default: the game's / the seed's own)
    int hearts;          // index into g_heart_colours (0 = Default red)
    // co-op (runtime/coop/coop_sshd.c; env LARECOMP_COOP=host|join:<ip>, LARECOMP_COOP_ROLE=link|zelda override these)
    bool coop_enable;    // exchange player state with a partner (default off)
    int coop_role;       // 0 = Link, 1 = Zelda (sshd_wire.h SSHD_ROLE_*)
    bool coop_host;      // open the room (otherwise join coop_join)
    char coop_join[64];  // the host's address "1.2.3.4[:port]" or an invite
    char coop_code[16];  // join code of the room ("" = open room)
    // the player (start screen: asked once, required; runtime/ui/multiplayer.mm). Co-op knows whose stuff is whose by
    // this name: the host keeps each guest's own items / chests under it (runtime/coop/coop_world.c)
    char save_dir[16];     // "" not asked / "save" / "save_play": which folder a launch reads (sshd/stream/save_pick.h; env LARECOMP_SAVE_DIR wins)
    char player_name[24];  // UTF-8, 1-23 bytes
    int player_look;       // 0 = appear as Link, 1 = as Zelda (what the partner sees; changeable in game)
    bool coop_hud_partner; // the partner's name and hearts on the HUD (default on)
    int coop_radar_size;   // the partner radar's size in percent (10..200); 0 = auto: 35 in VR, 100 otherwise (Multiplayer > Radar size)
    bool coop_bosses;      // bosses together: both players fight the same boss, hits count on both (default on; per-player fallback when off; see sshd/docs/coop-together.md)
    bool coop_minibosses;  // mini-bosses together (default on)
    bool coop_scenes;      // story scenes and talks together: the partner joins mine, text boxes in step (default on; sshd/docs/coop-scenes.md)
    bool coop_realms;      // Silent Realms together: the tears are shared (default on)
    bool coop_boss_wait;   // a boss with a fight of its own for each player: the partner's win does not count for me until I have won (default on)
    bool coop_enemies;     // share enemies with the partner while co-op is on (default on; env LARECOMP_COOP_ENEMY=0 forces it off)
    // treadmill (runtime/hle/kat_sshd.c; env LARECOMP_KAT=0 forces it off): the KAT Walk adds to the left stick. Default off
    bool kat_enable;
    char kat_serial[16]; // "" = this player's own treadmill (kat.h kat_home), or a serial
    float kat_run, kat_dash;   // treadmill speed (KAT Gateway's units) of a full run / from which Link dashes; 0 = the calibration of the treadmill in use (sshd/kat/kat.h kat_calib)
    // "Play together" tab (runtime/ui/plan_tab.mm): the name of the player on this device; the plan itself lives in plan.ini
    char plan_name[24];
    char rando_seed[128];  // active randomizer seed (rando/<name>/), empty = vanilla
    char stream_host[64]; // stream_client: the compute host's address "ip[:port]" ("" = look for one on UDP 47820); LARECOMP_SSHD_STREAM_HOST overrides
    bool stream_hands;   // stream host: its last headset had tracked hands, so the game is told of a dual Joy-Con pair (runtime/hle/joydual.h)
    bool stream_client;  // Quest (SKY_XR): start as the compute-stream client (runtime/xr/xr_client.c) instead of the game; LARECOMP_SSHD_STREAM=client forces it, =host / anything else not. Default off
    // VR tab (runtime/ui/menu.mm, runtime/xr/xr_vrcfg.c): live; each LARECOMP_SSHD_* env var of the same meaning still overrides it (tests)
    bool vr_first_person;   // LARECOMP_SSHD_FIRST_PERSON (default off)
    int vr_turn;            // 0 off, 1 snap, 2 smooth: LARECOMP_SSHD_FP_TURN (default smooth)
    float vr_turn_speed;    // smooth turn deg/s: LARECOMP_SSHD_FP_SMOOTH_DEG_S (120)
    float vr_snap_deg;      // snap step: LARECOMP_SSHD_FP_SNAP_DEG (30)
    bool vr_move_look;      // move by the look direction (else the body): LARECOMP_SSHD_FP_MOVE=look|body (look)
    bool vr_joydual;        // sword on the right hand (dual Joy-Con motion): LARECOMP_SSHD_JOYDUAL; read at start
    bool vr_rope_assist;    // tightrope balance by the hands (runtime/xr/xr_rope.h): LARECOMP_SSHD_ROPE_ASSIST (on)
    bool vr_climb_view;     // ladders, vines, ledges in first person (runtime/xr/xr_climb.h); off = third person, as before (on)
    bool vr_climb_hands;    // climbing by squeezing and pulling with the hands, beside the stick (on)
    bool vr_key_mini;       // boss door: a small copy of the lock and key at the other hand (runtime/xr/xr_bosskey.c): LARECOMP_SSHD_KEY_MINI (on)
    float vr_eye_fwd;       // first person eye forward offset, game units: LARECOMP_SSHD_FP_EYE_FWD (30)
    float vr_hud_scale;     // in-eye HUD scale: LARECOMP_SSHD_HUD_EYE_SCALE (0.72)
    float vr_hud_tall;      // in-eye HUD height as a share of its width (0 = the default, 0.76): LARECOMP_SSHD_HUD_EYE_SCALE_Y
    float vr_hud_up;        // in-eye HUD raise (NDC): LARECOMP_SSHD_HUD_EYE_UP (0.10)
    float vr_hud_depth;     // HUD depth in metres, 0 = each path's own default: LARECOMP_SSHD_HUD_DEPTH_M
    float vr_radar_dx, vr_radar_dy; // partner radar offset (fractions of the display, + = right / down); -1 = auto: LARECOMP_COOP_RADAR_DX / _DY
    float vr_vignette;      // comfort vignette 0..1: LARECOMP_SSHD_FP_VIGNETTE (0)
    bool vr_hands;          // first person: the controllers' hands shown: LARECOMP_SSHD_FP_HANDS=hide (shown)
    bool vr_coop_arms;      // co-op: the partner sees my real arms, hands and head (runtime/coop/coop_arms.c): LARECOMP_COOP_REAL_ARMS=0 (on)
    bool vr_cut_blur;       // the game's background blur in story scenes, in VR (off): LARECOMP_SSHD_DOF=0/1
    bool vr_cut_screen;     // cutscenes on the flat screen instead of 3D: LARECOMP_SSHD_CUTSCENE=screen
    bool vr_sharp_text;     // text of talk and shop boxes on its own sharp layer (costs ~4 fps while a box is up): LARECOMP_SSHD_XR_TEXT=0 wins
    bool vr_menu_hint_seen; // the first-time "hold X" hint was shown
    bool xr_head_locked; // Quest (SKY_XR) screen mode: the virtual screen follows the head (default: world-locked 2.5 m ahead); LARECOMP_XR_SCREEN=head|world
    bool xr_spacewarp;   // Quest stereo: Application SpaceWarp (the game at half the display rate, the headset makes the frames between; sshd/docs/quest-spacewarp.md). Default off; LARECOMP_SSHD_XR_SPACEWARP=0|1 wins
    int xr_layer_filter; // Quest stereo: the compositor's filters on the eye layer: sum of 1 supersampling, 2 quality supersampling, 4 sharpening, 8 quality sharpening (0 none); LARECOMP_SSHD_XR_LAYER_FILTER wins
    // visual stack (runtime/nvn/vulkan/vfx.c; ini keys visual / vfx_*; env LARECOMP_VISUAL / LARECOMP_VFX_*): all off by default
    char visual[16];       // "" / off / balanced / max: the combined preset
    char vfx_opt[10][96];  // per-effect overrides, "" = follow the preset: gtao grade sharpen shadows reflections gi quality sun rays haze
    char rom_path[1024];   // path to user ROM file (.nsp, .xci)
    char keys_path[1024];  // path to user keys file (prod.keys, title.keys)
#if defined(__ANDROID__)
    bool touch_enabled;
    bool touch_haptics;
    bool touch_auto_hide;
    float touch_opacity;
    float touch_scale;
    float touch_lstick_x, touch_lstick_y;
    float touch_rstick_x, touch_rstick_y;
    float touch_face_x, touch_face_y;
    float touch_dpad_x, touch_dpad_y;
    float touch_safe_inset;
#endif
} Settings;

enum { N_TUNIC_COLOURS = 13, N_HEART_COLOURS = 9 };
extern const char *const g_tunic_colours[N_TUNIC_COLOURS];
extern const char *const g_heart_colours[N_HEART_COLOURS];

extern Settings g_settings;

void settings_load(void);
void settings_save(void);
// Key = value lines applied now (only the keys named; not saved), and the lines of the ini for some keys ("name" or "prefix*"): the player's settings that travel
// with a save (sshd/stream/player_settings.h). apply: the number of lines; dump: bytes written.
int settings_apply_text(const char *text);
int settings_dump_keys(const char *const *keys, int nkeys, char *out, size_t cap);
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
const char *settings_language_code(void);  // SDK code: Skyward Sword uses zh-Hans / zh-Hant.
// That code's name for the menu ("Spanish")
const char *settings_language_name(void);
void settings_game_started(void);
// The SHADERS_* mode in effect: the setting, or LARECOMP_SYNC_SHADERS (1 = wait, 0 = async; tests) when set
int shader_compile_mode(void);
bool settings_language_pending(void);
