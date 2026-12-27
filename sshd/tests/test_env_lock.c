/* test_env_lock <menu.mm>: which menu rows sshd.env fixes and the value each then shows (runtime/ui/env_lock.h); every row id is used by the menu. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "env_lock.h"

static const char *g_env[8];   /* name, value pairs */
static const char *get(const char *n) {
    for (int i = 0; i < 8 && g_env[i]; i += 2)
        if (!strcmp(g_env[i], n)) return g_env[i + 1];
    return NULL;
}
static int checks, fails;
/* env: up to two variables; want_fixed; want: the value shown (the row holds `cur` before) */
static void row(int id, const char *n1, const char *v1, const char *n2, const char *v2, float cur, int want_fixed, float want) {
    memset(g_env, 0, sizeof g_env);
    g_env[0] = n1, g_env[1] = v1, g_env[2] = n2, g_env[3] = v2;
    float v = cur;
    const char *name = "x";
    const int fixed = env_lock(get, id, &v, &name);
    checks++;
    if (fixed != want_fixed || fabsf(v - want) > 1e-4f || (fixed ? !name || !get(name) : name != NULL))
        fails++, printf("  FAIL row %d %s=%s: fixed %d value %g (%s), wanted %d %g\n", id, n1 ? n1 : "-", v1 ? v1 : "", fixed, (double)v, name ? name : "-", want_fixed, (double)want);
}
#define ONE(id, n, val, cur, fixed, want) row(id, n, val, NULL, NULL, cur, fixed, want)

int main(int argc, char **argv) {
    /* nothing set: no row is fixed and every value stays */
    for (int i = 0; i < ENVROW_COUNT; i++) row(i, NULL, NULL, NULL, NULL, 0.25f, 0, 0.25f);
    /* the players' sshd.env on the headset: the setting says off, the file forces on */
    ONE(ENVROW_FIRST_PERSON, "LARECOMP_SSHD_FIRST_PERSON", "1", 0, 1, 1);
    ONE(ENVROW_FIRST_PERSON, "LARECOMP_SSHD_FIRST_PERSON", "0", 1, 1, 0);
    ONE(ENVROW_TURN, "LARECOMP_SSHD_FP_TURN", "smooth", 1, 1, 2);
    ONE(ENVROW_TURN, "LARECOMP_SSHD_FP_TURN", "snap", 2, 1, 1);
    ONE(ENVROW_TURN, "LARECOMP_SSHD_FP_TURN", "off", 2, 1, 0);
    ONE(ENVROW_MOVE, "LARECOMP_SSHD_FP_MOVE", "look", 1, 1, 0);
    ONE(ENVROW_MOVE, "LARECOMP_SSHD_FP_MOVE", "body", 0, 1, 1);
    ONE(ENVROW_VIGNETTE, "LARECOMP_SSHD_FP_VIGNETTE", "0.5", 0, 1, 0.5f);
    ONE(ENVROW_VIGNETTE, "LARECOMP_SSHD_FP_VIGNETTE", "7", 0, 1, 1);
    ONE(ENVROW_SWORD, "LARECOMP_SSHD_JOYDUAL", "1", 0, 1, 1);
    ONE(ENVROW_EYE_FWD, "LARECOMP_SSHD_FP_EYE_FWD", "40", 30, 1, 40);
    ONE(ENVROW_HUD_SCALE, "LARECOMP_SSHD_HUD_EYE_SCALE", "0.50", 0.72f, 1, 0.5f);
    ONE(ENVROW_HUD_SCALE, "LARECOMP_SSHD_HUD_EYE_SCALE", "9", 0.5f, 1, 0.72f);
    ONE(ENVROW_HUD_SCALE_Y, "LARECOMP_SSHD_HUD_EYE_SCALE_Y", "0.38", 0, 1, 0.38f);
    ONE(ENVROW_HUD_SCALE_Y, "LARECOMP_SSHD_HUD_EYE_SCALE_Y", "9", 0, 0, 0);
    ONE(ENVROW_HUD_UP, "LARECOMP_SSHD_HUD_EYE_UP", "-0.03", 0.1f, 1, -0.03f);
    ONE(ENVROW_HUD_DEPTH, "LARECOMP_SSHD_HUD_DEPTH_M", "2.5", 0, 1, 2.5f);
    row(ENVROW_HUD_DEPTH, "LARECOMP_SSHD_HUD_DEPTH", "0", "LARECOMP_SSHD_HUD_DEPTH_M", "2.5", 3, 1, 0);
    /* the others */
    ONE(ENVROW_HANDS, "LARECOMP_SSHD_FP_HANDS", "hide", 1, 1, 0);
    ONE(ENVROW_REAL_ARMS, "LARECOMP_COOP_REAL_ARMS", "0", 1, 1, 0);
    ONE(ENVROW_REAL_ARMS, "LARECOMP_COOP_REAL_ARMS", "", 1, 0, 1);
    ONE(ENVROW_CUT_SCREEN, "LARECOMP_SSHD_CUTSCENE", "screen", 0, 1, 1);
    ONE(ENVROW_CUT_BLUR, "LARECOMP_SSHD_DOF", "0", 1, 1, 0);
    ONE(ENVROW_TURN_SPEED, "LARECOMP_SSHD_FP_TURN_SPEED", "90", 120, 1, 90);
    row(ENVROW_TURN_SPEED, "LARECOMP_SSHD_FP_TURN_SPEED", "90", "LARECOMP_SSHD_FP_SMOOTH_DEG_S", "200", 120, 1, 200);
    ONE(ENVROW_SNAP_DEG, "LARECOMP_SSHD_FP_SNAP_DEG", "45", 30, 1, 45);
    ONE(ENVROW_SPACEWARP, "LARECOMP_SSHD_XR_SPACEWARP", "1", 0, 1, 1);
    ONE(ENVROW_SHARPEN, "LARECOMP_SSHD_XR_LAYER_FILTER", "0", 1, 1, 0);
    ONE(ENVROW_SHARPEN, "LARECOMP_SSHD_XR_LAYER_FILTER", "4", 0, 1, 1);
    ONE(ENVROW_SHARP_TEXT, "LARECOMP_SSHD_XR_TEXT", "0", 1, 1, 0);
    ONE(ENVROW_SHARP_TEXT, "LARECOMP_SSHD_XR_TEXT", "1", 0, 0, 0);
    ONE(ENVROW_RADAR, "LARECOMP_COOP_RADAR", "0", 0.5f, 1, 0.5f);
    ONE(ENVROW_RADAR, "LARECOMP_COOP_RADAR", "1", 0.5f, 0, 0.5f);
    ONE(ENVROW_RADAR_DX, "LARECOMP_COOP_RADAR_DX", "0.1", 0, 1, 0.1f);
    ONE(ENVROW_RADAR_DY, "LARECOMP_COOP_RADAR_DY", "-0.1", 0, 1, -0.1f);
    ONE(ENVROW_SHARE_ENEMIES, "LARECOMP_COOP_ENEMY", "0", 1, 1, 0);
    ONE(ENVROW_SHARE_ENEMIES, "LARECOMP_COOP_ENEMY", "1", 0, 0, 0);
    ONE(ENVROW_TOG_BOSSES, "LARECOMP_COOP_TOG_MODES", "5", 0, 1, 1);
    ONE(ENVROW_TOG_MINIBOSSES, "LARECOMP_COOP_TOG_MODES", "5", 1, 1, 0);
    ONE(ENVROW_TOG_REALMS, "LARECOMP_COOP_TOG_MODES", "5", 0, 1, 1);
    ONE(ENVROW_TOG_REALMS, "LARECOMP_COOP_TOGETHER", "0", 1, 1, 0);
    ONE(ENVROW_BOSS_WAIT, "LARECOMP_COOP_BOSS_WAIT", "0", 1, 1, 0);
    ONE(ENVROW_FIFO, "LARECOMP_VK_PRESENT", "fifo", 0, 1, 1);
    ONE(ENVROW_PAINTERLY, "LARECOMP_PAINTERLY", "1", 0, 1, 1);
    ONE(ENVROW_BLOOM, "LARECOMP_BLOOM", "2", 1, 1, 2);
    ONE(ENVROW_BLOOM, "LARECOMP_BLOOM", "-1", 1, 0, 1);
    ONE(ENVROW_RESHADE, "SKYRECOMP_RESHADE", "0", 1, 1, 0);
    ONE(ENVROW_SCALE, "LARECOMP_SCALE", "1.5", 0, 1, 1.5f);
    ONE(ENVROW_UPSCALER, "LARECOMP_SSHD_UPSCALER", "dlss", 0, 1, 1);
    ONE(ENVROW_UPSCALER, "LARECOMP_SSHD_UPSCALER", "nis", 0, 0, 0);
    ONE(ENVROW_ANISO, "LARECOMP_ANISO", "game", -1, 1, 0);
    ONE(ENVROW_ANISO, "LARECOMP_ANISO", "12", -1, 1, 8);
    ONE(ENVROW_SHADERS, "LARECOMP_SYNC_SHADERS", "0", 0, 1, 2);
    ONE(ENVROW_SHADERS, "LARECOMP_SYNC_SHADERS", "1", 0, 1, 1);
    ONE(ENVROW_VOICES, "LARECOMP_SSHD_VOICES", "1", 0, 1, 1);
    ONE(ENVROW_VOICES, "LARECOMP_SSHD_VOICES", "0", 1, 1, 0);
    ONE(ENVROW_MOVIE_AUDIO, "LARECOMP_NO_MOVIE_AUDIO", "", 1, 1, 0);
    ONE(ENVROW_REVERB, "LARECOMP_NO_REVERB", "1", 1, 1, 0);
    ONE(ENVROW_PROMPTS, "LARECOMP_PROMPTS", "xbox", 0, 1, 2);
    row(ENVROW_PROMPTS, "LARECOMP_PROMPTS", "xbox", "LARECOMP_PROMPTS_UNTIL", "100", 0, 0, 0);
    ONE(ENVROW_PROMPT_LOOK, "LARECOMP_PROMPT_LOOK", "dark", 0, 1, 1);
    /* "Your name": fixed by a variable of the file, not by the app's own hand-over after a world fetch */
    memset(g_env, 0, sizeof g_env);
    checks++; if (env_fixed_name(get)) fails++, printf("  FAIL: name fixed with no variable\n");
    g_env[0] = "LARECOMP_COOP_NAME", g_env[1] = "Ann";
    checks++; if (!env_fixed_name(get)) fails++, printf("  FAIL: name not fixed by LARECOMP_COOP_NAME\n");
    g_env[2] = "LARECOMP_COOP_FETCHED", g_env[3] = "1";
    checks++; if (env_fixed_name(get)) fails++, printf("  FAIL: name fixed after a world fetch\n");
    /* every id is used by a row of the menu */
    if (argc > 1) {
        static const char *const ids[] = {"FIRST_PERSON", "HANDS", "REAL_ARMS", "EYE_FWD", "CUT_SCREEN", "CUT_BLUR", "TURN", "MOVE", "TURN_SPEED", "SNAP_DEG", "VIGNETTE",
            "SPACEWARP", "SHARPEN", "SHARP_TEXT", "SWORD", "HUD_SCALE", "HUD_SCALE_Y", "HUD_UP", "HUD_DEPTH", "RADAR", "RADAR_DX", "RADAR_DY", "SHARE_ENEMIES", "TOG_BOSSES",
            "TOG_MINIBOSSES", "TOG_REALMS", "BOSS_WAIT", "FIFO", "PAINTERLY", "BLOOM", "RESHADE", "SCALE", "UPSCALER", "ANISO", "SHADERS", "MOVIE_AUDIO", "REVERB", "PROMPTS", "PROMPT_LOOK", "VOICES"};
        static char src[1 << 20];
        FILE *f = fopen(argv[1], "rb");
        const size_t n = f ? fread(src, 1, sizeof src - 1, f) : 0;
        if (f) fclose(f);
        src[n] = 0;
        checks++;
        if (sizeof ids / sizeof *ids != ENVROW_COUNT) fails++, printf("  the id list is out of date\n");
        for (size_t i = 0; i < sizeof ids / sizeof *ids; i++) {
            char a[64], b[64];
            snprintf(a, sizeof a, "ENVROW_%s,", ids[i]);
            snprintf(b, sizeof b, "ENVROW_%s)", ids[i]);
            checks++;
            if (!strstr(src, a) && !strstr(src, b)) fails++, printf("  FAIL: no menu row uses ENVROW_%s\n", ids[i]);
        }
    }
    printf("test_env_lock: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
