#include "settings.h"
#include "quality.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <unistd.h>
#include <SDL3/SDL_locale.h>
#include <SDL3/SDL_stdinc.h>

#include "hle.h"
#include "input_bind.h"
#include "mods.h"
#include "../sshd/stream/player_settings.h"
#if defined(__ANDROID__)
#include "ui/touch_overlay.h"
#endif

#define SETTINGS_FILE settings_file()

// SKYRECOMP_SETTINGS=<path>: another settings file (test runs never touch the player's skyrecomp.ini)
static const char *settings_file(void) {
    const char *e = getenv("SKYRECOMP_SETTINGS");
    if (!e || !*e) e = getenv("LARECOMP_SETTINGS");
    return e && *e ? e : "skyrecomp.ini";
}

#define REMASTER_VISUAL "max"
bool g_visual_explicit;   // the ini (or the menu) named a `visual` preset: not just the PC remaster default
Settings g_settings = {
#if defined(__ANDROID__)
    .present_fifo = -1,
    .aspect = ASPECT_UNLOCKED,  // phones are wider than 16:9 (the Red Magic is 2.2:1): fill the screen, no bars
#else
    .aspect = ASPECT_ORIGINAL,
#endif
    .fullscreen = false,
    .coop_hud_partner = true,
    .vr_turn = 2, .vr_turn_speed = 120.0f, .vr_snap_deg = 30.0f, .vr_move_look = true, .vr_rope_assist = true, .vr_climb_view = true, .vr_climb_hands = true, .vr_key_mini = true,
#ifdef SKY_XR   // the Quest build: tuned play settings (from tests in the headset); the VR menu changes them
    .vr_first_person = true, .vr_joydual = true, .vr_eye_fwd = 40.0f, .vr_hud_scale = 0.50f, .vr_hud_up = -0.03f, .vr_hud_depth = 2.5f, .vr_vignette = 0.5f, .vr_sharp_text = true,
#else
    .vr_eye_fwd = 30.0f, .vr_hud_scale = 0.72f, .vr_hud_up = 0.10f,
#endif
    .vr_radar_dx = -1.0f, .vr_radar_dy = -1.0f, .vr_hands = true, .vr_coop_arms = true,
    .coop_enemies = true,
    .coop_boss_wait = true,
    .coop_bosses = true,
    .coop_minibosses = true,   // (tested: the Skyview Stalfos room on two instances, sshd/docs/coop-together.md)
    .coop_realms = true,
    .coop_scenes = true,
    .aspect_asked = true,
    .menu_tip_seen = true,
    .volume = 1.0f,
    .free_cam_sens = 1.0f,
    .mouse_controls = true,
    .mouse_sens = 1.0f,
    .gyro_sens = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .music_volume = 1.0f,
    .sfx_volume = 1.0f,
    .battle_music_normal = true,
    .voices = true,             // (silent until clips are installed)
    .voice_volume = 1.0f,
    .painterly = false,
    .bloom = BLOOM_LOW,
    .perf_overlay = PERF_OFF,
    .shader_compile = SHADERS_HYBRID,
    .amiibo = true,
#if !defined(__ANDROID__)
    .aniso = 16, .antialias = AA_SMAA, .visual = REMASTER_VISUAL,   // the PC remaster defaults (docs/remaster.md)
#endif
    .hd_textures = true,  // on by default everywhere; it only does something when a pack folder exists (custom_tex.c, docs/texture-packs.md "Defaults")
    .reshade = true,
    .frame_rate = 60,
    .inv_keys = true,
    .tracker = true,
    .chaos_letters = CHAOS_LETTERS_MAP,
    .diff_damage = 1.0f,
    .dash_max = 3,
    .flight_speed = 1.0f,
    .walk_speed = 1.0f,
    .drop_hearts = true,
    .drop_rupees = true,
    .drop_ammo = true,
    .drop_treasures = true,
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Windows)
#if defined(__ANDROID__)
    .touch_enabled = true,
    .touch_haptics = true,
#if defined(__ANDROID__)
    .touch_auto_hide = true,  // a connected controller takes over; the pad comes back when it is unplugged
#else
    .touch_auto_hide = false,
#endif
    .touch_opacity = 0.65f,
    .touch_scale = 1.0f,
    .touch_lstick_x = 0.0f,
    .touch_lstick_y = 0.0f,
    .touch_rstick_x = 0.0f,
    .touch_rstick_y = 0.0f,
    .touch_face_x = 0.0f,
    .touch_face_y = 0.0f,
    .touch_dpad_x = 0.0f,
    .touch_dpad_y = 0.0f,
    .touch_safe_inset = 0.0f,
#endif
};

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them.
const char *const g_language_codes[N_LANGUAGES] = {
    "default", "en-US", "en-GB", "es", "es-419", "fr", "fr-CA", "de", "it", "nl", "ru", "ja", "ko", "zh-CN", "zh-TW"
};
const char *const g_language_names[N_LANGUAGES] = {
    "Default (English)", "English (US)", "English (UK)", "Spanish (Europe)", "Spanish (Latin America)",
    "French (Europe)", "French (Canada)", "German", "Italian", "Dutch", "Russian", "Japanese", "Korean",
    "Chinese (Simplified)", "Chinese (Traditional)"
};

extern bool romfs_find_file(const char *rel, int *out_fd, uint64_t *out_off, uint64_t *out_size);

static const char *language_for_locale(const char *locale) {
    if (!locale || !*locale) return NULL;
    char language[8];
    size_t n = strcspn(locale, "_- .@");
    if (!n || n >= sizeof language) return NULL;
    for (size_t i = 0; i < n; i++) language[i] = (char)tolower((unsigned char)locale[i]);
    language[n] = 0;
    if (!strcmp(language, "zh")) {
        bool traditional = false;
        const char *p = locale + n;
        while (*p == '_' || *p == '-') {
            p++;
            size_t length = strcspn(p, "_- .@");
            char part[8] = {0};
            if (length < sizeof part) {
                for (size_t i = 0; i < length; i++) part[i] = (char)tolower((unsigned char)p[i]);
                if (!strcmp(part, "hans")) return "zh-Hans";
                if (!strcmp(part, "hant")) return "zh-Hant";
                if (!strcmp(part, "tw") || !strcmp(part, "hk") || !strcmp(part, "mo")) traditional = true;
            }
            p += length;
        }
        return traditional ? "zh-Hant" : "zh-Hans";
    }
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
        {"de", "de"}, {"it", "it"}, {"fr", "fr"}, {"es", "es"}, {"en", "en-US"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(language, map[i].loc)) return map[i].code;
    return NULL;
}

const char *settings_language(void) {
    int i = g_settings.language;
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : "default";
}

const char *settings_language_code(void) {
    const char *code = settings_language();

    // Default / English resolution:
    if (!strcmp(code, "default") || !strcmp(code, "en") || !strcmp(code, "en-US")) {
        // If US English is missing from the game's RomFS but EU English exists, use en-GB!
        if (!romfs_find_file("US/Object/en_US/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("EU/Object/en_GB/0-Common.arc", NULL, NULL, NULL)) {
            return "en-GB";
        }
        return "en-US";
    }
    if (!strcmp(code, "en-GB")) {
        if (!romfs_find_file("EU/Object/en_GB/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("US/Object/en_US/0-Common.arc", NULL, NULL, NULL)) {
            return "en-US";
        }
        return "en-GB";
    }
    // Spanish resolution:
    if (!strcmp(code, "es")) {
        if (!romfs_find_file("EU/Object/es_ES/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("US/Object/es_US/0-Common.arc", NULL, NULL, NULL)) {
            return "es-419";
        }
        return "es";
    }
    if (!strcmp(code, "es-419")) {
        if (!romfs_find_file("US/Object/es_US/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("EU/Object/es_ES/0-Common.arc", NULL, NULL, NULL)) {
            return "es";
        }
        return "es-419";
    }
    // French resolution:
    if (!strcmp(code, "fr")) {
        if (!romfs_find_file("EU/Object/fr_FR/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("US/Object/fr_US/0-Common.arc", NULL, NULL, NULL)) {
            return "fr-CA";
        }
        return "fr";
    }
    if (!strcmp(code, "fr-CA")) {
        if (!romfs_find_file("US/Object/fr_US/0-Common.arc", NULL, NULL, NULL) &&
            romfs_find_file("EU/Object/fr_FR/0-Common.arc", NULL, NULL, NULL)) {
            return "fr";
        }
        return "fr-CA";
    }
    if (!strcmp(code, "zh-CN") || !strcmp(code, "zh-Hans")) return "zh-Hans";
    if (!strcmp(code, "zh-TW") || !strcmp(code, "zh-Hant")) return "zh-Hant";
    return code;
}

const char *settings_language_name(void) {
    int i = g_settings.language;
    if (i > LANG_AUTO && i < N_LANGUAGES) {
        return g_language_names[i];
    }
    if (!strcmp(settings_language_code(), "en-GB")) return "English (UK)";
    return "English (US)";
}

static char game_language[8];
RT_ON_RESET(language_reset) { game_language[0] = 0; }
void settings_game_started(void) {
    snprintf(game_language, sizeof game_language, "%s", settings_language_code());
    LOG("[language] game starting in %s\n", game_language);
}
int shader_compile_mode(void) {
    const char *e = ENV("LARECOMP_SYNC_SHADERS");
    if (e) return atoi(e) == 0 && *e ? SHADERS_ASYNC : SHADERS_WAIT;
    return g_settings.shader_compile;
}

bool settings_language_pending(void) {
    return game_language[0] && strcmp(game_language, settings_language_code()) != 0;
}

static bool s_settings_loaded;
RT_ON_RESET(settings_reset) { s_settings_loaded = false; }

// The ini's lines, applied to g_settings. boot: the whole file at app start (a file from before a key was added gets that key's old-file default); false: a few keys
// from elsewhere (settings_apply_text: a player's settings that travel with a save), which must not touch what the lines don't name.
#ifdef SKY_XR
static int s_vr_defaults;   // the ini was written with the Quest defaults
#endif
static void settings_parse(FILE *f, bool boot) {
    char line[2048];
    bool tip_key = false, aspect_key = false, hd_v2 = false, rm_v1 = false;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;  // Windows uses binary stdio, so CRLF must be removed explicitly.
        char key[64];
        char val[1024] = "";
        if (sscanf(line, " %63[^= ] = %1023[^\n]", key, val) < 1) continue;
        if (!strcmp(key, "rando_seed")) {
            if (sscanf(line, " %63[^= ] = %1023[^\n]", key, val) != 2) val[0] = 0;
            strlcpy(g_settings.rando_seed, val, sizeof g_settings.rando_seed);
            continue;
        }
        if (!strcmp(key, "rom_path")) {
            if (sscanf(line, " %63[^= ] = %1023[^\n]", key, val) != 2) val[0] = 0;
            strlcpy(g_settings.rom_path, val, sizeof g_settings.rom_path);
            continue;
        }
        if (!strcmp(key, "keys_path")) {
            if (sscanf(line, " %63[^= ] = %1023[^\n]", key, val) != 2) val[0] = 0;
            strlcpy(g_settings.keys_path, val, sizeof g_settings.keys_path);
            continue;
        }
        if (!strcmp(key, "aspect")) g_settings.aspect = !strcmp(val, "original") ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        else if (!strcmp(key, "present_fifo")) g_settings.present_fifo = !strcmp(val, "auto") ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "xr_head_locked")) g_settings.xr_head_locked = atoi(val) != 0;
        else if (!strcmp(key, "xr_spacewarp")) g_settings.xr_spacewarp = atoi(val) != 0;
        else if (!strcmp(key, "xr_layer_filter")) g_settings.xr_layer_filter = atoi(val) & 15;
        else if (!strcmp(key, "stream_client")) g_settings.stream_client = atoi(val) != 0;
        else if (!strcmp(key, "stream_hands")) g_settings.stream_hands = atoi(val) != 0;
        else if (!strcmp(key, "stream_host")) strlcpy(g_settings.stream_host, val, sizeof g_settings.stream_host);
        else if (!strcmp(key, "hd_textures")) g_settings.hd_textures = atoi(val) != 0;
        else if (!strcmp(key, "hd_default_v2")) hd_v2 = true;
        else if (!strcmp(key, "remaster_v1")) rm_v1 = true;
        else if (!strcmp(key, "reshade")) g_settings.reshade = atoi(val) != 0;
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "music_volume")) g_settings.music_volume = (float)atof(val);
        else if (!strcmp(key, "sfx_volume")) g_settings.sfx_volume = (float)atof(val);
        else if (!strcmp(key, "battle_music_normal")) g_settings.battle_music_normal = atoi(val) != 0;
        else if (!strcmp(key, "voices")) g_settings.voices = atoi(val) != 0;
        else if (!strcmp(key, "voice_volume")) g_settings.voice_volume = (float)atof(val);
        else if (!strcmp(key, "painterly")) g_settings.painterly = atoi(val) != 0;
        else if (!strcmp(key, "bloom")) g_settings.bloom = !strcmp(val, "off") ? BLOOM_OFF : !strcmp(val, "low") ? BLOOM_LOW : BLOOM_NORMAL;
        else if (!strcmp(key, "show_fps")) g_settings.perf_overlay = atoi(val) ? PERF_FPS : PERF_OFF;  // (older files)
        else if (!strcmp(key, "perf_overlay"))
            g_settings.perf_overlay = !strcmp(val, "full") ? PERF_FULL : !strcmp(val, "fps") ? PERF_FPS : PERF_OFF;
        else if (!strcmp(key, "shader_compile"))
            g_settings.shader_compile = !strcmp(val, "wait") ? SHADERS_WAIT : !strcmp(val, "async") ? SHADERS_ASYNC : SHADERS_HYBRID;
        else if (!strcmp(key, "frame_rate")) g_settings.frame_rate = atoi(val) == 120 ? 120 : 60;
        else if (!strcmp(key, "game_build")) g_settings.game_build = !strcmp(val, "optimized") ? GAME_BUILD_OPTIMIZED : GAME_BUILD_FAST;
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "dynamic") ? RES_DYNAMIC : (!strcmp(val, "75%") || !strcmp(val, "67%")) ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;  // (5x-8x were removed)
        }
        else if (!strcmp(key, "upscaler")) g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR : !strcmp(val, "nis") ? UPSCALE_NIS : !strcmp(val, "fsr1") ? UPSCALE_FSR1 : !strcmp(val, "fsr3") ? UPSCALE_FSR3 : !strcmp(val, "dlss") ? UPSCALE_DLSS : UPSCALE_SHARP;  // (metalfx / fsr1 / nis)
        else if (!strcmp(key, "frame_generation")) g_settings.frame_generation = !strcmp(val, "fsr3") ? FRAMEGEN_FSR3 : !strcmp(val, "dlss") ? FRAMEGEN_DLSS : FRAMEGEN_OFF;
        else if (!strcmp(key, "aniso")) g_settings.aniso = !strcmp(val, "game") ? 0 : atoi(val) >= 16 ? 16 : atoi(val) >= 8 ? 8 : atoi(val) >= 4 ? 4 : atoi(val) >= 2 ? 2 : 0;
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : !strcmp(val, "fxaa") ? AA_FXAA : AA_SMAA;
        else if (!strcmp(key, "visual")) { strlcpy(g_settings.visual, val, sizeof g_settings.visual); g_visual_explicit = true; }
        else if (!strncmp(key, "vfx_", 4)) {  // (visual stack effects, runtime/nvn/vulkan/vfx.c: vfx_gtao ... vfx_sun)
            static const char *const names[10] = {"gtao", "grade", "sharpen", "shadows", "reflections", "gi", "quality", "sun", "rays", "haze"};
            for (int i = 0; i < 10; i++) if (!strcmp(key + 4, names[i])) strlcpy(g_settings.vfx_opt[i], val, sizeof g_settings.vfx_opt[i]);
        }
        else if (!strcmp(key, "inv_keys")) g_settings.inv_keys = atoi(val) != 0;
        else if (!strcmp(key, "dpad_move")) g_settings.dpad_move = atoi(val) != 0;
        else if (!strcmp(key, "free_cam")) g_settings.free_cam = atoi(val) != 0;
        else if (!strcmp(key, "free_cam_sens")) g_settings.free_cam_sens = (float)atof(val);
        else if (!strcmp(key, "mouse_controls")) g_settings.mouse_controls = atoi(val) != 0;
        else if (!strcmp(key, "mouse_sens")) g_settings.mouse_sens = (float)atof(val);
        else if (!strcmp(key, "gyro_sens")) g_settings.gyro_sens = (float)atof(val);
        else if (!strcmp(key, "move_360")) g_settings.move_360 = atoi(val) != 0;
        else if (!strcmp(key, "disabled_mods") || !strcmp(key, "mod_order")) mods_settings_load(key, val);
        else if (!strcmp(key, "blur_removal")) g_settings.blur_removal = atoi(val) != 0;
        else if (!strcmp(key, "hide_hero_icon")) g_settings.hide_hero_icon = atoi(val) != 0;
        else if (!strcmp(key, "amiibo")) g_settings.amiibo = atoi(val) != 0;
        else if (!strcmp(key, "mirror_mode")) g_settings.mirror_mode = atoi(val) != 0;
#if defined(__ANDROID__)
        else if (!strcmp(key, "touch_enabled")) {
            g_settings.touch_enabled = atoi(val) != 0;
            touch_overlay_set_enabled(g_settings.touch_enabled);
        }
        else if (!strcmp(key, "touch_haptics")) {
            g_settings.touch_haptics = atoi(val) != 0;
            touch_overlay_set_haptics(g_settings.touch_haptics);
        }
        else if (!strcmp(key, "touch_auto_hide")) {
            g_settings.touch_auto_hide = atoi(val) != 0;
            touch_overlay_set_auto_hide(g_settings.touch_auto_hide);
        }
        else if (!strcmp(key, "touch_opacity")) {
            g_settings.touch_opacity = (float)atof(val);
            touch_overlay_set_opacity(g_settings.touch_opacity);
        }
        else if (!strcmp(key, "touch_scale")) {
            g_settings.touch_scale = (float)atof(val);
            touch_overlay_set_scale(g_settings.touch_scale);
        }
        else if (!strcmp(key, "touch_lstick_x")) g_settings.touch_lstick_x = (float)atof(val);
        else if (!strcmp(key, "touch_lstick_y")) g_settings.touch_lstick_y = (float)atof(val);
        else if (!strcmp(key, "touch_rstick_x")) g_settings.touch_rstick_x = (float)atof(val);
        else if (!strcmp(key, "touch_rstick_y")) g_settings.touch_rstick_y = (float)atof(val);
        else if (!strcmp(key, "touch_face_x")) g_settings.touch_face_x = (float)atof(val);
        else if (!strcmp(key, "touch_face_y")) g_settings.touch_face_y = (float)atof(val);
        else if (!strcmp(key, "touch_dpad_x")) g_settings.touch_dpad_x = (float)atof(val);
        else if (!strcmp(key, "touch_dpad_y")) {
            g_settings.touch_dpad_y = (float)atof(val);
            touch_overlay_set_offsets(g_settings.touch_lstick_x, g_settings.touch_lstick_y,
                                      g_settings.touch_rstick_x, g_settings.touch_rstick_y,
                                      g_settings.touch_face_x, g_settings.touch_face_y,
                                      g_settings.touch_dpad_x, g_settings.touch_dpad_y);
        }
        else if (!strcmp(key, "touch_safe_inset")) {
            g_settings.touch_safe_inset = (float)atof(val);
            touch_overlay_set_safe_inset(g_settings.touch_safe_inset);
        }
#endif
        else if (!strcmp(key, "prompts")) g_settings.prompts = !strcmp(val, "nintendo") ? PROMPTS_NINTENDO : !strcmp(val, "xbox") ?
                                                              PROMPTS_XBOX : !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION :
                                                              !strcmp(val, "keyboard") ? PROMPTS_KEYBOARD :
                                                              !strcmp(val, "touch") ? PROMPTS_TOUCH : !strcmp(val, "steam") ? PROMPTS_STEAM : PROMPTS_AUTO;
        else if (!strcmp(key, "prompt_look")) g_settings.prompt_look = !strcmp(val, "dark") ? PROMPT_LOOK_DARK : PROMPT_LOOK_LIGHT;
        else if (!strcmp(key, "language")) {
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++) {
                if (!strcasecmp(val, g_language_codes[i])) { g_settings.language = i; break; }
                if (!strcasecmp(val, "zh-Hans") && !strcmp(g_language_codes[i], "zh-CN")) { g_settings.language = i; break; }
                if (!strcasecmp(val, "zh-Hant") && !strcmp(g_language_codes[i], "zh-TW")) { g_settings.language = i; break; }
                if (!strcasecmp(val, "en") && !strcmp(g_language_codes[i], "en-US")) { g_settings.language = i; break; }
            }
        }
        else if (!strcmp(key, "tracker")) g_settings.tracker = atoi(val) != 0;
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else if (!strcmp(key, "aspect_asked")) g_settings.aspect_asked = atoi(val) != 0, aspect_key = true;
        else if (!strcmp(key, "chaos_letters"))
            g_settings.chaos_letters = !strcmp(val, "off") ? CHAOS_LETTERS_OFF : !strcmp(val, "explored") ? CHAOS_LETTERS_EXPLORED : CHAOS_LETTERS_MAP;
        else if (!strcmp(key, "cheat_hearts")) g_settings.cheat_hearts = atoi(val) != 0;
        else if (!strcmp(key, "cheat_stamina")) g_settings.cheat_stamina = atoi(val) != 0;
        else if (!strcmp(key, "cheat_beetle")) g_settings.cheat_beetle = atoi(val) != 0;
        else if (!strcmp(key, "cheat_dash")) g_settings.cheat_dash = atoi(val) != 0;
        else if (!strcmp(key, "dash_max")) g_settings.dash_max = atoi(val) >= 3 && atoi(val) <= 7 ? atoi(val) : 3;
        else if (!strcmp(key, "flight_speed")) g_settings.flight_speed = (float)atof(val);
        else if (!strcmp(key, "walk_speed")) g_settings.walk_speed = (float)atof(val);
        else if (!strcmp(key, "cheat_skyward")) g_settings.cheat_skyward = atoi(val) != 0;
        else if (!strcmp(key, "coop_enable")) g_settings.coop_enable = atoi(val) != 0;
        else if (!strcmp(key, "coop_role")) g_settings.coop_role = (!strcmp(val, "zelda") || !strcmp(val, "1")) ? 1 : 0;
        else if (!strcmp(key, "coop_host")) g_settings.coop_host = atoi(val) != 0;
        else if (!strcmp(key, "coop_join")) strlcpy(g_settings.coop_join, val, sizeof g_settings.coop_join);
        else if (!strcmp(key, "kat_enable")) g_settings.kat_enable = atoi(val) != 0;
        else if (!strcmp(key, "kat_run")) g_settings.kat_run = (float)atof(val);
        else if (!strcmp(key, "kat_dash")) g_settings.kat_dash = (float)atof(val);
        else if (!strcmp(key, "kat_serial")) strlcpy(g_settings.kat_serial, val, sizeof g_settings.kat_serial);
        else if (!strcmp(key, "plan_name")) strlcpy(g_settings.plan_name, val, sizeof g_settings.plan_name);
        else if (!strcmp(key, "coop_code")) strlcpy(g_settings.coop_code, val, sizeof g_settings.coop_code);
        else if (!strcmp(key, "save_dir")) strlcpy(g_settings.save_dir, val, sizeof g_settings.save_dir);
#ifdef SKY_XR
        else if (!strcmp(key, "vr_defaults")) s_vr_defaults = atoi(val);
#endif
        else if (!strcmp(key, "player_name")) strlcpy(g_settings.player_name, val, sizeof g_settings.player_name);
        else if (!strcmp(key, "player_look")) g_settings.player_look = (!strcmp(val, "zelda") || !strcmp(val, "1")) ? 1 : 0;
        else if (!strcmp(key, "coop_hud_partner")) g_settings.coop_hud_partner = atoi(val) != 0;
        else if (!strcmp(key, "coop_radar_size")) g_settings.coop_radar_size = atoi(val) >= 10 && atoi(val) <= 200 ? atoi(val) : 0;
        else if (!strcmp(key, "vr_first_person")) g_settings.vr_first_person = atoi(val) != 0;
        else if (!strcmp(key, "vr_turn")) g_settings.vr_turn = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        else if (!strcmp(key, "vr_turn_speed")) g_settings.vr_turn_speed = (float)atof(val);
        else if (!strcmp(key, "vr_snap_deg")) g_settings.vr_snap_deg = (float)atof(val);
        else if (!strcmp(key, "vr_move_look")) g_settings.vr_move_look = atoi(val) != 0;
        else if (!strcmp(key, "vr_rope_assist")) g_settings.vr_rope_assist = atoi(val) != 0;
        else if (!strcmp(key, "vr_key_mini")) g_settings.vr_key_mini = atoi(val) != 0;
        else if (!strcmp(key, "vr_climb_view")) g_settings.vr_climb_view = atoi(val) != 0;
        else if (!strcmp(key, "vr_climb_hands")) g_settings.vr_climb_hands = atoi(val) != 0;
        else if (!strcmp(key, "vr_joydual")) g_settings.vr_joydual = atoi(val) != 0;
        else if (!strcmp(key, "vr_eye_fwd")) g_settings.vr_eye_fwd = (float)atof(val);
        else if (!strcmp(key, "vr_hud_scale")) g_settings.vr_hud_scale = (float)atof(val);
        else if (!strcmp(key, "vr_hud_tall")) g_settings.vr_hud_tall = (float)atof(val);
        else if (!strcmp(key, "vr_hud_up")) g_settings.vr_hud_up = (float)atof(val);
        else if (!strcmp(key, "vr_hud_depth")) g_settings.vr_hud_depth = (float)atof(val);
        else if (!strcmp(key, "vr_radar_dx")) g_settings.vr_radar_dx = (float)atof(val);
        else if (!strcmp(key, "vr_radar_dy")) g_settings.vr_radar_dy = (float)atof(val);
        else if (!strcmp(key, "vr_vignette")) g_settings.vr_vignette = (float)atof(val);
        else if (!strcmp(key, "vr_hands")) g_settings.vr_hands = atoi(val) != 0;
        else if (!strcmp(key, "vr_coop_arms")) g_settings.vr_coop_arms = atoi(val) != 0;
        else if (!strcmp(key, "vr_cut_blur")) g_settings.vr_cut_blur = atoi(val) != 0;
        else if (!strcmp(key, "vr_cut_screen")) g_settings.vr_cut_screen = atoi(val) != 0;
        else if (!strcmp(key, "vr_sharp_text")) g_settings.vr_sharp_text = atoi(val) != 0;
        else if (!strcmp(key, "vr_menu_hint_seen")) g_settings.vr_menu_hint_seen = atoi(val) != 0;
        else if (!strcmp(key, "coop_enemies")) g_settings.coop_enemies = atoi(val) != 0;
        else if (!strcmp(key, "coop_boss_wait")) g_settings.coop_boss_wait = atoi(val) != 0;
        else if (!strcmp(key, "coop_bosses")) g_settings.coop_bosses = atoi(val) != 0;
        else if (!strcmp(key, "coop_minibosses")) g_settings.coop_minibosses = atoi(val) != 0;
        else if (!strcmp(key, "coop_realms")) g_settings.coop_realms = atoi(val) != 0;
        else if (!strcmp(key, "coop_scenes")) g_settings.coop_scenes = atoi(val) != 0;
        else if (!strcmp(key, "drop_hearts")) g_settings.drop_hearts = atoi(val) != 0;
        else if (!strcmp(key, "drop_rupees")) g_settings.drop_rupees = atoi(val) != 0;
        else if (!strcmp(key, "drop_ammo")) g_settings.drop_ammo = atoi(val) != 0;
        else if (!strcmp(key, "drop_treasures")) g_settings.drop_treasures = atoi(val) != 0;
        else if (!strcmp(key, "drop_always")) g_settings.drop_always = atoi(val) != 0;
        else if (!strcmp(key, "cheat_rupees")) g_settings.cheat_rupees = atoi(val) != 0;
        else if (!strcmp(key, "cheat_hookshot")) g_settings.cheat_hookshot = atoi(val) != 0;
        else if (!strcmp(key, "no_buff_drops")) g_settings.no_buff_drops = atoi(val) != 0;
        else if (!strcmp(key, "diff_damage")) g_settings.diff_damage = (float)atof(val);
        else if (!strcmp(key, "diff_ohko")) g_settings.diff_ohko = atoi(val) != 0;
        else if (!strcmp(key, "diff_hero")) g_settings.diff_hero = atoi(val) != 0;
        else if (!strcmp(key, "colorblind")) g_settings.colorblind = atoi(val) >= 0 && atoi(val) <= 3 ? atoi(val) : 0;
        else if (!strcmp(key, "tunic")) { for (int i = 0; i < N_TUNIC_COLOURS; i++) if (!strcmp(val, g_tunic_colours[i])) g_settings.tunic = i; }
        else if (!strcmp(key, "hearts")) { for (int i = 0; i < N_HEART_COLOURS; i++) if (!strcmp(val, g_heart_colours[i])) g_settings.hearts = i; }
        else if (!quality_ini(key, val)) bind_settings_load(key, val);  // quality.c keys; bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
#if !defined(__ANDROID__)
    // the PC remaster defaults (docs/remaster.md): an older skyrecomp.ini saved "game" filtering and no anti-aliasing: take the new defaults once
    if (boot && !rm_v1) { if (!g_settings.aniso) g_settings.aniso = 16; if (g_settings.antialias == AA_OFF) g_settings.antialias = AA_SMAA; if (!g_settings.visual[0]) strlcpy(g_settings.visual, REMASTER_VISUAL, sizeof g_settings.visual);
        { extern bool dlss_shim_present(void); if (g_settings.upscaler == UPSCALE_SHARP && dlss_shim_present()) g_settings.upscaler = UPSCALE_DLSS; } }
#endif
    if (boot && !hd_v2) g_settings.hd_textures = true;   // an older skyrecomp.ini saved the old default (off on Android): HD textures are on by default now, once
    if (boot && !tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    if (boot && !aspect_key) g_settings.aspect_asked = true;  // (likewise: the aspect ratio was chosen already)
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    if (g_settings.music_volume < 0) g_settings.music_volume = 0;
    if (g_settings.music_volume > 1) g_settings.music_volume = 1;  // (the game's players take 0..1)
    if (g_settings.sfx_volume < 0) g_settings.sfx_volume = 0;
    if (g_settings.sfx_volume > 1) g_settings.sfx_volume = 1;
    if (!(g_settings.voice_volume >= 0 && g_settings.voice_volume <= 1)) g_settings.voice_volume = 1;
    if (!isfinite(g_settings.free_cam_sens)) g_settings.free_cam_sens = 1.0f;
    if (g_settings.free_cam_sens < 0.25f) g_settings.free_cam_sens = 0.25f;
    if (g_settings.free_cam_sens > 2.0f) g_settings.free_cam_sens = 2.0f;
    if (!isfinite(g_settings.mouse_sens)) g_settings.mouse_sens = 1.0f;
    if (g_settings.mouse_sens < 0.25f) g_settings.mouse_sens = 0.25f;
    if (g_settings.mouse_sens > 4.0f) g_settings.mouse_sens = 4.0f;
    if (!isfinite(g_settings.gyro_sens)) g_settings.gyro_sens = 1.0f;
    if (g_settings.gyro_sens < 0.1f) g_settings.gyro_sens = 0.1f;
    if (g_settings.gyro_sens > 2.0f) g_settings.gyro_sens = 2.0f;
}

static bool s_player_bound;
static void player_bind(void) {   // the player's settings that travel with a save (sshd/stream/player_settings.h) read and set them through here
    static const PlayerSettingsIO io = {settings_dump_keys, settings_apply_text, settings_save};
    if (s_player_bound) return;
    s_player_bound = true;
    player_settings_set_io(&io);
}

void settings_load(void) {
    player_bind();
    if (s_settings_loaded) return;
    s_settings_loaded = true;
    if (getenv("LARECOMP_SSHD_PRESET_ACTIVE")) {
        g_settings.antialias = AA_SMAA;
        g_settings.aniso = 4;   // anisotropic filtering: ground and walls stay sharp at grazing angles; no measurable cost (sshd/docs/remaster.md, "Quest preset")
        g_settings.xr_layer_filter = 4;   // the compositor's sharpening on the eye layer: the 1280x720 eye image is magnified to the panel, measured clearly sharper for +0.2 ms of compositor time (docs/quest-spacewarp.md)
        if (access("packs/quest", F_OK) == 0) g_settings.hd_textures = true;   // the Quest-sized set was pushed (push_android_textures.sh SET=quest): it is measured to fit (docs/texture-packs.md)
    }   // preset quest_vr (paths.c); skyrecomp.ini below may still change it
    FILE *f = fopen(SETTINGS_FILE, "r");
#if !defined(__ANDROID__)
    if (!f) { extern bool dlss_shim_present(void); if (g_settings.upscaler == UPSCALE_SHARP && dlss_shim_present()) g_settings.upscaler = UPSCALE_DLSS; }   // (no ini yet: DLAA when the NVIDIA bridge is there)
#endif
    if (!f) return;
    settings_parse(f, true);
#ifdef SKY_XR
    if (!s_vr_defaults) {   // an ini from before the Quest defaults holds the old factory values: those (and only those) move to the new ones; a changed value stays
        g_settings.vr_first_person = true, g_settings.vr_joydual = true;
        if (g_settings.vr_eye_fwd == 30.0f) g_settings.vr_eye_fwd = 40.0f;
        if (g_settings.vr_hud_scale > 0.715f && g_settings.vr_hud_scale < 0.725f) g_settings.vr_hud_scale = 0.50f;
        if (g_settings.vr_hud_up > 0.095f && g_settings.vr_hud_up < 0.105f) g_settings.vr_hud_up = -0.03f;
        if (g_settings.vr_hud_depth == 0.0f) g_settings.vr_hud_depth = 2.5f;
        if (g_settings.vr_vignette == 0.0f) g_settings.vr_vignette = 0.5f;
        LOG("[settings] Quest VR defaults applied to an older ini\n");
    }
#endif
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

// "key = value" lines (the ini's format) applied now, only the keys named; the number of lines. Not saved: the caller decides (settings_save).
static void settings_write(FILE *f);
int settings_apply_text(const char *text) {
    char path[1200];
    snprintf(path, sizeof path, "%s.apply", SETTINGS_FILE);
    FILE *w = fopen(path, "wb");
    if (!w) return 0;
    fputs(text, w);
    fclose(w);
    int n = 0;
    for (const char *p = text; *p;) {   // (the lines that set something)
        const char *eol = strchr(p, '\n');
        const char *eq = memchr(p, '=', eol ? (size_t)(eol - p) : strlen(p));
        if (eq && *p != '#') n++;
        p = eol ? eol + 1 : p + strlen(p);
    }
    FILE *r = fopen(path, "r");
    if (!r) return 0;
    settings_parse(r, false);   // (closes r)
    remove(path);
    return n;
}

// The lines of the ini that name one of `keys` ("name" exact, "prefix*" any key starting with it), as settings_save writes them: written to the ini's own format and
// read back by key. Returns the bytes written to out.
int settings_dump_keys(const char *const *keys, int nkeys, char *out, size_t cap) {
    if (!cap) return 0;
    out[0] = 0;
    char path[1200];
    snprintf(path, sizeof path, "%s.dump", SETTINGS_FILE);
    FILE *w = fopen(path, "w");
    if (!w) return 0;
    settings_write(w);
    fclose(w);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = 0;
    char line[1300];
    while (fgets(line, sizeof line, f)) {
        char key[64];
        if (sscanf(line, " %63[^= ] =", key) < 1 || key[0] == '#') continue;
        bool want = false;
        for (int i = 0; i < nkeys && !want; i++) {
            size_t kl = strlen(keys[i]);
            want = kl && keys[i][kl - 1] == '*' ? !strncmp(key, keys[i], kl - 1) : !strcmp(key, keys[i]);
        }
        size_t l = strlen(line);
        if (want && n + l + 1 < cap) memcpy(out + n, line, l), n += l, out[n] = 0;
    }
    fclose(f);
    remove(path);
    return (int)n;
}

static void settings_write(FILE *f) {   // (the whole file: settings_save, settings_dump_keys)
    fprintf(f, "# Sky Recomp settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_ORIGINAL ? "original" : "unlocked");
    fprintf(f, "present_fifo = %s\n", g_settings.present_fifo < 0 ? "auto" : g_settings.present_fifo ? "1" : "0");
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    fprintf(f, "xr_head_locked = %d\n", g_settings.xr_head_locked);
    fprintf(f, "xr_spacewarp = %d\n", g_settings.xr_spacewarp);
    fprintf(f, "xr_layer_filter = %d\n", g_settings.xr_layer_filter);
    fprintf(f, "stream_client = %d\nstream_host = %s\n", g_settings.stream_client, g_settings.stream_host);
    fprintf(f, "stream_hands = %d\n", g_settings.stream_hands);
    fprintf(f, "hd_textures = %d\nhd_default_v2 = 1\nreshade = %d\nremaster_v1 = 1\n", g_settings.hd_textures, g_settings.reshade);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "music_volume = %.2f\nsfx_volume = %.2f\nbattle_music_normal = %d\n", g_settings.music_volume, g_settings.sfx_volume, g_settings.battle_music_normal);
    fprintf(f, "voices = %d\nvoice_volume = %.2f\n", g_settings.voices, g_settings.voice_volume);
    fprintf(f, "painterly = %d\nbloom = %s\n", g_settings.painterly, g_settings.bloom == BLOOM_OFF ? "off" : g_settings.bloom == BLOOM_LOW ? "low" : "normal");
    fprintf(f, "perf_overlay = %s\n", g_settings.perf_overlay == PERF_FULL ? "full" : g_settings.perf_overlay == PERF_FPS ? "fps" : "off");
    fprintf(f, "shader_compile = %s\n", g_settings.shader_compile == SHADERS_WAIT ? "wait" : g_settings.shader_compile == SHADERS_ASYNC ? "async" : "hybrid");
    fprintf(f, "frame_rate = %d\n", g_settings.frame_rate);
    fprintf(f, "game_build = %s\n", g_settings.game_build == GAME_BUILD_OPTIMIZED ? "optimized" : "fast");
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_NIS ? "nis" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" : g_settings.upscaler == UPSCALE_FSR3 ? "fsr3" : g_settings.upscaler == UPSCALE_DLSS ? "dlss" : "bilinear");
    fprintf(f, "frame_generation = %s\n", g_settings.frame_generation == FRAMEGEN_FSR3 ? "fsr3" : g_settings.frame_generation == FRAMEGEN_DLSS ? "dlss" : "off");
    if (g_settings.aniso) fprintf(f, "aniso = %d\n", g_settings.aniso);
    else fprintf(f, "aniso = game\n");
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : g_settings.antialias == AA_FXAA ? "fxaa" : "off");
    if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "inv_keys = %d\n", g_settings.inv_keys);
    fprintf(f, "dpad_move = %d\n", g_settings.dpad_move);
    fprintf(f, "free_cam = %d\nfree_cam_sens = %.2f\n", g_settings.free_cam, g_settings.free_cam_sens);
    fprintf(f, "mouse_controls = %d\nmouse_sens = %.2f\n", g_settings.mouse_controls, g_settings.mouse_sens);
    fprintf(f, "gyro_sens = %.2f\n", g_settings.gyro_sens);
    fprintf(f, "move_360 = %d\nblur_removal = %d\nhide_hero_icon = %d\n", g_settings.move_360, g_settings.blur_removal,
            g_settings.hide_hero_icon);
    fprintf(f, "amiibo = %d\n", g_settings.amiibo);
    if (g_settings.visual[0]) fprintf(f, "visual = %s\n", g_settings.visual);
    quality_ini_save(f);
    {
        static const char *const names[10] = {"gtao", "grade", "sharpen", "shadows", "reflections", "gi", "quality", "sun", "rays", "haze"};
        for (int i = 0; i < 10; i++) if (g_settings.vfx_opt[i][0]) fprintf(f, "vfx_%s = %s\n", names[i], g_settings.vfx_opt[i]);
    }
    mods_settings_save(f);
    static const char *const prompts[] = {"auto", "nintendo", "xbox", "playstation", "keyboard", "touch", "steam"};
    fprintf(f, "prompts = %s\n", g_settings.prompts >= 0 && g_settings.prompts < 7 ? prompts[g_settings.prompts] : "auto");
    fprintf(f, "prompt_look = %s\n", g_settings.prompt_look == PROMPT_LOOK_DARK ? "dark" : "light");
    fprintf(f, "mirror_mode = %d\n", g_settings.mirror_mode);
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "tracker = %d\n", g_settings.tracker);
    fprintf(f, "aspect_asked = %d\n", g_settings.aspect_asked);
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    static const char *const letters[] = {"off", "explored", "map"};
    fprintf(f, "chaos_letters = %s\n", letters[g_settings.chaos_letters]);
    fprintf(f, "cheat_hearts = %d\ncheat_stamina = %d\ncheat_rupees = %d\ncheat_beetle = %d\n", g_settings.cheat_hearts,
            g_settings.cheat_stamina, g_settings.cheat_rupees, g_settings.cheat_beetle);
    fprintf(f, "cheat_dash = %d\ndash_max = %d\nflight_speed = %.2f\n", g_settings.cheat_dash, g_settings.dash_max,
            g_settings.flight_speed);
    fprintf(f, "walk_speed = %.2f\ncheat_skyward = %d\n", g_settings.walk_speed, g_settings.cheat_skyward);
    fprintf(f, "drop_hearts = %d\ndrop_rupees = %d\ndrop_ammo = %d\ndrop_treasures = %d\ndrop_always = %d\n",
            g_settings.drop_hearts, g_settings.drop_rupees, g_settings.drop_ammo, g_settings.drop_treasures,
            g_settings.drop_always);
    fprintf(f, "coop_enable = %d\ncoop_role = %s\ncoop_host = %d\ncoop_join = %s\ncoop_code = %s\n", g_settings.coop_enable,
            g_settings.coop_role ? "zelda" : "link", g_settings.coop_host, g_settings.coop_join, g_settings.coop_code);
    fprintf(f, "player_name = %s\nplayer_look = %s\ncoop_hud_partner = %d\ncoop_enemies = %d\ncoop_radar_size = %d\n", g_settings.player_name,
            g_settings.player_look ? "zelda" : "link", g_settings.coop_hud_partner, g_settings.coop_enemies, g_settings.coop_radar_size);
    fprintf(f, "vr_first_person = %d\nvr_turn = %d\nvr_turn_speed = %.1f\nvr_snap_deg = %.1f\nvr_move_look = %d\nvr_joydual = %d\nvr_eye_fwd = %.1f\nvr_rope_assist = %d\nvr_climb_view = %d\nvr_climb_hands = %d\nvr_key_mini = %d\n", g_settings.vr_first_person,
            g_settings.vr_turn, g_settings.vr_turn_speed, g_settings.vr_snap_deg, g_settings.vr_move_look, g_settings.vr_joydual, g_settings.vr_eye_fwd, g_settings.vr_rope_assist, g_settings.vr_climb_view, g_settings.vr_climb_hands, g_settings.vr_key_mini);
    fprintf(f, "vr_hud_tall = %.3f\n", g_settings.vr_hud_tall);
    fprintf(f, "vr_hud_scale = %.2f\nvr_hud_up = %.3f\nvr_hud_depth = %.2f\nvr_radar_dx = %.3f\nvr_radar_dy = %.3f\nvr_vignette = %.2f\nvr_hands = %d\nvr_coop_arms = %d\nvr_cut_screen = %d\nvr_cut_blur = %d\nvr_menu_hint_seen = %d\nvr_sharp_text = %d\n",
            g_settings.vr_hud_scale, g_settings.vr_hud_up, g_settings.vr_hud_depth, g_settings.vr_radar_dx, g_settings.vr_radar_dy, g_settings.vr_vignette, g_settings.vr_hands, g_settings.vr_coop_arms, g_settings.vr_cut_screen, g_settings.vr_cut_blur,
            g_settings.vr_menu_hint_seen, g_settings.vr_sharp_text);
    fprintf(f, "coop_boss_wait = %d\n", g_settings.coop_boss_wait);
    fprintf(f, "save_dir = %s\n", g_settings.save_dir);
#ifdef SKY_XR
    fprintf(f, "vr_defaults = 1\n");
#endif
    fprintf(f, "coop_bosses = %d\ncoop_minibosses = %d\ncoop_realms = %d\n", g_settings.coop_bosses, g_settings.coop_minibosses, g_settings.coop_realms);
    fprintf(f, "coop_scenes = %d\n", g_settings.coop_scenes);
    fprintf(f, "kat_enable = %d\nkat_serial = %s\nkat_run = %g\nkat_dash = %g\nplan_name = %s\n", g_settings.kat_enable, g_settings.kat_serial, g_settings.kat_run, g_settings.kat_dash, g_settings.plan_name);
    fprintf(f, "cheat_hookshot = %d\n", g_settings.cheat_hookshot);
    fprintf(f, "no_buff_drops = %d\n", g_settings.no_buff_drops);
    fprintf(f, "diff_damage = %.2f\ndiff_ohko = %d\ndiff_hero = %d\n", g_settings.diff_damage, g_settings.diff_ohko,
            g_settings.diff_hero);
    fprintf(f, "colorblind = %d\n", g_settings.colorblind);
    fprintf(f, "tunic = %s\nhearts = %s\n", g_tunic_colours[g_settings.tunic], g_heart_colours[g_settings.hearts]);
    bind_settings_save(f);
    fprintf(f, "rando_seed = %s\n", g_settings.rando_seed);
    fprintf(f, "rom_path = %s\n", g_settings.rom_path);
    fprintf(f, "keys_path = %s\n", g_settings.keys_path);
#if defined(__ANDROID__)
    fprintf(f, "touch_enabled = %d\n", touch_overlay_is_enabled() ? 1 : 0);
    fprintf(f, "touch_haptics = %d\n", touch_overlay_get_haptics() ? 1 : 0);
    fprintf(f, "touch_auto_hide = %d\n", touch_overlay_get_auto_hide() ? 1 : 0);
    fprintf(f, "touch_opacity = %.2f\n", touch_overlay_get_opacity());
    fprintf(f, "touch_scale = %.2f\n", touch_overlay_get_scale());
    float lx, ly, rx, ry, fx, fy, dx, dy;
    touch_overlay_get_offsets(&lx, &ly, &rx, &ry, &fx, &fy, &dx, &dy);
    fprintf(f, "touch_lstick_x = %.1f\ntouch_lstick_y = %.1f\n", lx, ly);
    fprintf(f, "touch_rstick_x = %.1f\ntouch_rstick_y = %.1f\n", rx, ry);
    fprintf(f, "touch_face_x = %.1f\ntouch_face_y = %.1f\n", fx, fy);
    fprintf(f, "touch_dpad_x = %.1f\ntouch_dpad_y = %.1f\n", dx, dy);
    fprintf(f, "touch_safe_inset = %.1f\n", touch_overlay_get_safe_inset());
#endif
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    settings_write(f);
    fclose(f);
    if (s_player_bound) player_settings_on_saved();   // (the headset's player_settings.ini follows; a compute with a headset's session writes the working copy's)
}
