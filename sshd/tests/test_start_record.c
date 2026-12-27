/* test_start_record.c - the start menu's memory (sshd/stream/start_record.c): the take-over of the players' sshd.env, Continue, and the save folders.
 *   test_start_record <scratch dir> */
#include "../stream/start_record.h"
#include "../stream/sshd_save.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define MKD(p) _mkdir(p)
#else
#define MKD(p) mkdir((p), 0755)
#endif

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *const *g_env;   /* NAME, value, ..., NULL */
static const char *get(const char *n) {
    for (int i = 0; g_env[i]; i += 2) if (!strcmp(g_env[i], n)) return g_env[i + 1];
    return NULL;
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void make_save(const char *root, const char *dir, long long when, const char *stage, int hearts) {
    char p[1100];
    snprintf(p, sizeof p, "%s/%s", root, dir);
    MKD(p);
    snprintf(p, sizeof p, "%s/%s/save_0", root, dir);
    MKD(p);
    static uint8_t b[SSHD_SAVE_SIZE];
    memset(b, 0, sizeof b);
    memcpy(b, "PROJ", 4);
    b[0x1C] = 44;
    for (int i = 0; i < 4; i++) b[SSHD_SAVE_HDR + i * SSHD_SAVE_SLOT_STRIDE + 0x53ad] = 1;   /* empty files */
    uint8_t *d = b + SSHD_SAVE_HDR + 3 * SSHD_SAVE_SLOT_STRIDE;
    d[0x53ad] = 0;
    for (int i = 0; i < 8; i++) d[8 + i] = (uint8_t)((uint64_t)when >> (8 * i));
    put16(d + 0x5302, (unsigned)hearts * 4);
    snprintf((char *)d + 0x531c, 32, "%s", stage);
    sshd_save_fix_crc(b, 3);
    snprintf(p, sizeof p, "%s/%s/save_0/wiiking2.sav", root, dir);
    FILE *f = fopen(p, "wb");
    CHECK(f && fwrite(b, 1, sizeof b, f) == sizeof b);
    if (f) fclose(f);
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] : "startrec";
    MKD(root);
    StartEnvTake t;

    /* the two players' files, as they are on the headsets (NO_LAUNCHER and all) */
    static const char *const host[] = {"LARECOMP_SSHD_XR_MODE", "stereo", "LARECOMP_NO_LAUNCHER", "1", "LARECOMP_SSHD_FIRST_PERSON", "1", "LARECOMP_SSHD_FP_TURN", "smooth",
        "LARECOMP_SSHD_FP_VIGNETTE", "0.5", "LARECOMP_SSHD_JOYDUAL", "1", "LARECOMP_COOP", "host", "LARECOMP_COOP_ROLE", "link", "LARECOMP_SSHD_FP_EYE_FWD", "40",
        "LARECOMP_SSHD_HUD_DEPTH_M", "2.5", "LARECOMP_SSHD_FP_MOVE", "look", "LARECOMP_SSHD_HUD_EYE_SCALE", "0.50", "LARECOMP_SSHD_HUD_EYE_SCALE_Y", "0.38",
        "LARECOMP_SSHD_HUD_EYE_UP", "-0.03", "LARECOMP_SAVE_DIR", "save_ours", NULL};
    g_env = host;
    CHECK(start_env_take(get, &t));
    CHECK(t.rec.mode == START_HOST && t.rec.role == 0 && !strcmp(t.rec.save, "save_ours") && !strcmp(t.rec.partner, "Zelda"));
    CHECK(strstr(t.settings, "vr_first_person = 1\n") && strstr(t.settings, "vr_turn = 2\n") && strstr(t.settings, "vr_vignette = 0.5\n"));
    CHECK(strstr(t.settings, "vr_joydual = 1\n") && strstr(t.settings, "vr_eye_fwd = 40\n") && strstr(t.settings, "vr_hud_depth = 2.5\n"));
    CHECK(strstr(t.settings, "vr_hud_scale = 0.50\n") && strstr(t.settings, "vr_hud_up = -0.03\n") && strstr(t.settings, "vr_move_look = 1\n"));
    CHECK(strstr(t.settings, "vr_hud_tall = 0.760\n") && strstr(t.settings, "player_look = link\n"));
    bool unset_skip = false, unset_xr = false;
    for (int i = 0; START_PLAYER_VARS[i]; i++) unset_skip |= !strcmp(START_PLAYER_VARS[i], "LARECOMP_NO_LAUNCHER"), unset_xr |= !strcmp(START_PLAYER_VARS[i], "LARECOMP_SSHD_XR_MODE");
    CHECK(unset_skip && !unset_xr);   /* developer switches stay */

    static const char *const guest[] = {"LARECOMP_NO_LAUNCHER", "1", "LARECOMP_COOP", "join:192.168.1.20", "LARECOMP_COOP_ROLE", "zelda", "LARECOMP_SAVE_DIR", "save_ours_z2", NULL};
    g_env = guest;
    CHECK(start_env_take(get, &t));
    CHECK(t.rec.mode == START_JOIN && t.rec.role == 1 && !strcmp(t.rec.addr, "192.168.1.20") && !strcmp(t.rec.partner, "Link") && !strcmp(t.rec.save, "save_ours_z2"));

    static const char *const test_run[] = {"LARECOMP_NO_LAUNCHER", "1", "LARECOMP_SAVE_DIR", "/sdcard/x/files/save_fg", "LARECOMP_COOP", "host", NULL};
    g_env = test_run;
    CHECK(!start_env_take(get, &t) && !t.player);
    static const char *const marked[] = {"LARECOMP_NO_LAUNCHER", "1", "LARECOMP_SAVE_DIR", "save_startmenu", "LARECOMP_PLAYER_ENV", "1", NULL};
    g_env = marked;
    CHECK(start_env_take(get, &t) && t.rec.mode == START_SOLO && !t.rec.partner[0]);
    static const char *const nothing[] = {"LARECOMP_NO_LAUNCHER", "1", NULL};
    g_env = nothing;
    CHECK(!start_env_take(get, &t));

    /* the record: round trip, a missing file, a second write replaces */
    char path[1100];
    snprintf(path, sizeof path, "%s/start_menu.ini", root);
    remove(path);
    StartRecord r, back;
    CHECK(!start_record_load(path, &r) && r.mode == START_NONE && !r.taken);
    r.mode = START_JOIN, r.role = 1, r.taken = true;
    strcpy(r.save, "coop/Link-00ab"), strcpy(r.partner, "Link Smith"), strcpy(r.addr, "192.168.1.20:47800");
    CHECK(start_record_save(path, &r));
    CHECK(start_record_load(path, &back) && !memcmp(&r, &back, sizeof r));
    back.mode = START_SOLO, back.addr[0] = 0;
    CHECK(start_record_save(path, &back) && start_record_load(path, &r) && r.mode == START_SOLO && !r.addr[0]);
    char who[96];
    r.mode = START_HOST, r.role = 0, strcpy(r.partner, "Zelda");
    start_who_text(&r, who, sizeof who);
    CHECK(!strcmp(who, "Link, hosting for Zelda"));

    /* the save folders: newest first, place and hearts, folders without a game left out, a new game never lands on one */
    make_save(root, "save_ours", 1798000000, "F100", 6);
    make_save(root, "save", 1797000000, "F000", 3);
    char p[1100];
    snprintf(p, sizeof p, "%s/coop", root);
    MKD(p);
    make_save(root, "coop/Bo-1", 1799000000, "D100", 7);
    snprintf(p, sizeof p, "%s/save_empty", root);
    MKD(p);
    StartSaveEntry list[8];
    int n = start_save_list(root, list, 8);
    CHECK(n == 3 && !strcmp(list[0].dir, "coop/Bo-1") && !strcmp(list[1].dir, "save_ours") && !strcmp(list[2].dir, "save"));
    CHECK(list[1].s.hearts == 6 && !strcmp(list[1].s.stage, "F100") && list[1].s.when == 1798000000);
    CHECK(start_save_list(root, list, 2) == 2 && !strcmp(list[1].dir, "save_ours"));
    char place[96], when[48];
    CHECK(start_save_is_players("save") && start_save_is_players("save_ours_z2") && start_save_is_players("save_new2") && start_save_is_players("coop/Bo-1"));
    CHECK(!start_save_is_players("save_startmenu") && !start_save_is_players("save_lead") && !start_save_is_players("save_helditems"));
    start_save_text(&list[1].s, place, sizeof place, when, sizeof when);
    CHECK(!strcmp(place, "Faron Woods, 6 hearts") && when[0]);
    CHECK(start_new_save_dir(root, p, sizeof p) && !strcmp(p, "save_new1"));
    StartSave none;
    snprintf(p, sizeof p, "%s/save_empty", root);
    CHECK(!start_save_read(p, &none));
    start_save_text(&none, place, sizeof place, when, sizeof when);
    CHECK(!strcmp(place, "New game") && !when[0]);

    /* the partner is found again when the router gave them another address; the name counts before the address */
    StartRecord h;
    memset(&h, 0, sizeof h);
    snprintf(h.partner, sizeof h.partner, "Link");
    snprintf(h.addr, sizeof h.addr, "192.168.1.20");
    CHECK(start_host_match(&h, "Link", "192.168.1.200:47800") == 2);
    CHECK(start_host_match(&h, "Link", "192.168.1.20:47800") == 2);
    CHECK(start_host_match(&h, "Someone", "192.168.1.20:47800") == 1);
    CHECK(start_host_match(&h, "Someone", "192.168.1.12:47800") == 0);
    CHECK(start_host_match(&h, "Someone", "192.168.1.200") == 0);
    h.partner[0] = 0, h.addr[0] = 0;
    CHECK(start_host_match(&h, "", "192.168.1.20:47800") == 0);
    {   /* another network: which game is joined by itself */
        const char *nm[2] = {"Someone", "Link"}, *ad[2] = {"10.0.0.7:47800", "10.0.0.9:47800"};
        snprintf(h.addr, sizeof h.addr, "192.168.1.20");
        CHECK(start_host_pick(&h, nm, ad, 0) == -1);
        CHECK(start_host_pick(&h, nm, ad, 1) == 0);    /* no name known, one game: that one */
        CHECK(start_host_pick(&h, nm, ad, 2) == -1);   /* two: the player says which */
        snprintf(h.partner, sizeof h.partner, "Link");
        CHECK(start_host_pick(&h, nm, ad, 2) == 1);
        CHECK(start_host_pick(&h, nm, ad, 1) == -1);   /* somebody else's game is never joined by itself */
        nm[0] = "Link", ad[1] = "192.168.1.20:47800", nm[1] = "Someone";
        CHECK(start_host_pick(&h, nm, ad, 2) == 0);    /* the name before the address */
    }

    printf("test_start_record: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
