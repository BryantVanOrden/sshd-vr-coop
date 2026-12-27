// env_lock.h - which menu rows an environment variable (sshd.env) decides, and the value that is then really in force.
// Each row repeats the parse of the code that reads the variable (named beside it): change both together.
// No ImGui: shared by runtime/ui/menu.mm and the unit test sshd/tests/test_env_lock.c.
#ifndef UI_ENV_LOCK_H
#define UI_ENV_LOCK_H
#include <stdlib.h>
#include <string.h>

enum EnvRow {
    ENVROW_FIRST_PERSON, ENVROW_HANDS, ENVROW_REAL_ARMS, ENVROW_EYE_FWD, ENVROW_CUT_SCREEN, ENVROW_CUT_BLUR, ENVROW_TURN, ENVROW_MOVE,
    ENVROW_TURN_SPEED, ENVROW_SNAP_DEG, ENVROW_VIGNETTE, ENVROW_SPACEWARP, ENVROW_SHARPEN, ENVROW_SHARP_TEXT, ENVROW_SWORD,
    ENVROW_HUD_SCALE, ENVROW_HUD_SCALE_Y, ENVROW_HUD_UP, ENVROW_HUD_DEPTH, ENVROW_RADAR, ENVROW_RADAR_DX, ENVROW_RADAR_DY,
    ENVROW_SHARE_ENEMIES, ENVROW_TOG_BOSSES, ENVROW_TOG_MINIBOSSES, ENVROW_TOG_REALMS, ENVROW_BOSS_WAIT,
    ENVROW_FIFO, ENVROW_PAINTERLY, ENVROW_BLOOM, ENVROW_RESHADE, ENVROW_SCALE, ENVROW_UPSCALER, ENVROW_ANISO, ENVROW_SHADERS,
    ENVROW_MOVIE_AUDIO, ENVROW_REVERB, ENVROW_PROMPTS, ENVROW_PROMPT_LOOK,
    ENVROW_VOICES,
    ENVROW_COUNT
};
typedef const char *(*EnvGet)(const char *name);

// "Your name": the name LARECOMP_COOP_NAME fixes, else NULL. After "Get the host's world" the app itself hands this run the player's own name (next_run.env, with
// LARECOMP_COOP_FETCHED): the row stays editable then, and a change counts from the next start.
static inline const char *env_fixed_name(EnvGet get) {
    const char *n = get("LARECOMP_COOP_NAME"), *f = get("LARECOMP_COOP_FETCHED");
    return n && *n && !(f && atoi(f)) ? n : NULL;
}

// true: the row is fixed. *name = the variable that does it, *v = the value in force, in the row's own units
// (toggles 0 / 1; choices the index noted; *v comes in holding the setting and stays where the row has no value of its own).
static inline int env_lock(EnvGet get, int row, float *v, const char **name) {
    const char *e = NULL;
#define SET(n) ((e = get(*name = n)) != NULL)
#define FULL(n) (SET(n) && *e)
    switch (row) {
    case ENVROW_VOICES: if (SET("LARECOMP_SSHD_VOICES")) return *v = atoi(e) != 0, 1; break;   // hle/voices.c
    case ENVROW_FIRST_PERSON: if (SET("LARECOMP_SSHD_FIRST_PERSON")) return *v = atoi(e) != 0, 1; break;   // xr_view.c
    case ENVROW_HANDS: if (SET("LARECOMP_SSHD_FP_HANDS")) return *v = strcmp(e, "hide") != 0, 1; break;   // xr_firstperson.c
    case ENVROW_REAL_ARMS: if (FULL("LARECOMP_COOP_REAL_ARMS")) return *v = atoi(e) != 0, 1; break;   // coop_arms_glue.c
    case ENVROW_EYE_FWD: if (SET("LARECOMP_SSHD_FP_EYE_FWD")) return *v = (float)atof(e), 1; break;
    case ENVROW_CUT_SCREEN: if (SET("LARECOMP_SSHD_CUTSCENE")) return *v = !strcmp(e, "screen"), 1; break;   // xr_view.c; 0 3D, 1 screen
    case ENVROW_CUT_BLUR: if (SET("LARECOMP_SSHD_DOF")) return *v = atoi(e) != 0, 1; break;   // exec.c
    case ENVROW_TURN: if (SET("LARECOMP_SSHD_FP_TURN")) return *v = !strcmp(e, "snap") ? 1 : !strcmp(e, "off") ? 0 : 2, 1; break;   // 0 off, 1 snap, 2 smooth
    case ENVROW_MOVE: if (SET("LARECOMP_SSHD_FP_MOVE")) return *v = !strcmp(e, "body"), 1; break;   // 0 look, 1 body
    case ENVROW_TURN_SPEED:
        if (SET("LARECOMP_SSHD_FP_SMOOTH_DEG_S") || SET("LARECOMP_SSHD_FP_TURN_SPEED")) return *v = (float)atof(e), 1;
        break;
    case ENVROW_SNAP_DEG: if (SET("LARECOMP_SSHD_FP_SNAP_DEG")) return *v = (float)atof(e), 1; break;
    case ENVROW_VIGNETTE: if (SET("LARECOMP_SSHD_FP_VIGNETTE")) { const float f = (float)atof(e); return *v = f < 0 ? 0 : f > 1 ? 1 : f, 1; } break;
    case ENVROW_SPACEWARP: if (FULL("LARECOMP_SSHD_XR_SPACEWARP")) return *v = atoi(e) != 0, 1; break;   // xr.c
    case ENVROW_SHARPEN: if (SET("LARECOMP_SSHD_XR_LAYER_FILTER")) return *v = (atoi(e) & 12) != 0, 1; break;   // xr.c
    case ENVROW_SHARP_TEXT: if (SET("LARECOMP_SSHD_XR_TEXT") && atoi(e) == 0) return *v = 0, 1; break;   // xr_hudpanel.c (only 0 decides)
    case ENVROW_SWORD: if (SET("LARECOMP_SSHD_JOYDUAL")) return *v = atoi(e) != 0, 1; break;   // input.c, xr_view.c
    case ENVROW_HUD_SCALE:   // xr_hud.c (an unusable value gives the built-in 0.72, not the setting)
        if (SET("LARECOMP_SSHD_HUD_EYE_SCALE")) { const float f = (float)atof(e); return *v = f > 0.2f && f <= 1.5f ? f : 0.72f, 1; }
        break;
    case ENVROW_HUD_SCALE_Y:   // the vertical scale itself; the row shows it over the horizontal one
        if (SET("LARECOMP_SSHD_HUD_EYE_SCALE_Y")) { const float f = (float)atof(e); if (f > 0.2f && f <= 1.5f) return *v = f, 1; }
        break;
    case ENVROW_HUD_UP: if (SET("LARECOMP_SSHD_HUD_EYE_UP")) return *v = (float)atof(e), 1; break;
    case ENVROW_HUD_DEPTH:
        if (SET("LARECOMP_SSHD_HUD_DEPTH") && atoi(e) == 0) return *v = 0, 1;
        if (SET("LARECOMP_SSHD_HUD_DEPTH_M") && atof(e) > 0.05) return *v = (float)atof(e), 1;
        break;
    case ENVROW_RADAR: if (SET("LARECOMP_COOP_RADAR") && *e == '0') return 1; break;   // coop_radar.mm: the radar is off
    case ENVROW_RADAR_DX: if (SET("LARECOMP_COOP_RADAR_DX")) return *v = (float)atof(e), 1; break;
    case ENVROW_RADAR_DY: if (SET("LARECOMP_COOP_RADAR_DY")) return *v = (float)atof(e), 1; break;
    case ENVROW_SHARE_ENEMIES: if (FULL("LARECOMP_COOP_ENEMY") && (!strcmp(e, "0") || !strcmp(e, "log"))) return *v = 0, 1; break;   // coop_enemy.c
    case ENVROW_TOG_BOSSES: case ENVROW_TOG_MINIBOSSES: case ENVROW_TOG_REALMS:   // coop_together.c
        if (FULL("LARECOMP_COOP_TOG_MODES")) return *v = (atoi(e) & (1 << (row - ENVROW_TOG_BOSSES))) != 0, 1;
        if (FULL("LARECOMP_COOP_TOGETHER") && (!strcmp(e, "0") || !strcmp(e, "log"))) return *v = 0, 1;
        break;
    case ENVROW_BOSS_WAIT: if (SET("LARECOMP_COOP_BOSS_WAIT")) return *v = *e != '0', 1; break;   // coop_flags.c
    case ENVROW_FIFO: if (SET("LARECOMP_VK_PRESENT")) return *v = !strcmp(e, "fifo") ? 1 : 2, 1; break;   // device.c; 1 on, 2 off
    case ENVROW_PAINTERLY: if (SET("LARECOMP_PAINTERLY")) return *v = atoi(e) != 0, 1; break;   // postfx.c
    case ENVROW_BLOOM: if (SET("LARECOMP_BLOOM") && atoi(e) >= 0) return *v = atoi(e) > 2 ? 2 : atoi(e), 1; break;
    case ENVROW_RESHADE: if (SET("SKYRECOMP_RESHADE") && !strcmp(e, "0")) return *v = 0, 1; break;   // device.c
    case ENVROW_SCALE: if (SET("LARECOMP_SCALE") && atof(e) > 0) return *v = (float)atof(e), 1; break;   // output_scale.c
    case ENVROW_UPSCALER:   // motion.c; 0 FSR 3, 1 DLSS
        if (FULL("LARECOMP_SSHD_UPSCALER") && (!strcmp(e, "fsr3") || !strcmp(e, "dlss"))) return *v = !strcmp(e, "dlss"), 1;
        break;
    case ENVROW_ANISO:   // quality.c; the level itself
        if (FULL("LARECOMP_ANISO")) { const int n = !strcmp(e, "game") ? 0 : atoi(e); if (n < 0) break; return *v = n >= 16 ? 16 : n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 0, 1; }
        break;
    case ENVROW_SHADERS: if (SET("LARECOMP_SYNC_SHADERS")) return *v = atoi(e) == 0 && *e ? 2 : 1, 1; break;   // settings.c; 1 wait, 2 async
    case ENVROW_MOVIE_AUDIO: if (SET("LARECOMP_NO_MOVIE_AUDIO")) return *v = 0, 1; break;   // movie.c
    case ENVROW_REVERB: if (SET("LARECOMP_NO_REVERB")) return *v = 0, 1; break;   // audio.c
    case ENVROW_PROMPTS:   // texpatch.c; the menu's order (auto, Nintendo, Xbox, PlayStation, keyboard, Touch, Steam). With _UNTIL the setting takes over again: not fixed.
        if (SET("LARECOMP_PROMPTS") && !get("LARECOMP_PROMPTS_UNTIL"))
            return *v = !strcmp(e, "nintendo") ? 1 : !strcmp(e, "xbox") ? 2 : !strcmp(e, "playstation") ? 3 : !strcmp(e, "keyboard") ? 4 : !strcmp(e, "touch") ? 5 : !strcmp(e, "steam") ? 6 : 0, 1;
        break;
    case ENVROW_PROMPT_LOOK: if (SET("LARECOMP_PROMPT_LOOK")) return *v = !strcmp(e, "dark"), 1; break;
    }
#undef SET
#undef FULL
    *name = NULL;
    return 0;
}
#endif
