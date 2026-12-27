/* Session plan model: defaults, validation (VR needs a headset, one Link + one Zelda per world, KAT needs VR ...), text round-trip, files (plan.ini, presets),
 * lock / unlock, reservation of a compute for a headset. No network. Usage: test_plan <scratch dir> */
#include "../plan/plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static void quiet(const char *l) { (void)l; }

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "plan_scratch";
    plan_set_logger(quiet);
    PlanHost h; memset(&h, 0, sizeof h);
    h.device_id = 0xA1; h.device_name = "GAMING-PC"; h.role = PLAN_ROLE_COMPUTE; h.slots = 4; h.data_dir = dir;
    plan_set_host(&h);
    CHECK(PLAN_PORT == 47830);

    Plan p;
    plan_make_default(&p, 2);
    CHECK(p.nplayers == 2 && p.p[0].character == PLAN_CHAR_LINK && p.p[1].character == PLAN_CHAR_ZELDA);
    CHECK(p.p[0].render == PLAN_RENDER_PC && !p.p[0].vr && p.p[0].compute_id == 0xA1 && p.p[0].input == PLAN_IN_KEYBOARD && p.p[1].input == PLAN_IN_GAMEPAD);
    char why[200];
    CHECK(plan_validate(&p, why, sizeof why));
    CHECK(p.p[0].slot == 1 && p.p[1].slot == 2 && p.host[0] == 0);

    /* validation */
    Plan q = p;
    q.p[0].vr = 1; plan_fix(&q);
    CHECK(q.p[0].input == PLAN_IN_HEADSET && !plan_validate(&q, why, sizeof why) && strstr(why, "no headset"));
    q.p[0].headset_id = 0xB1; snprintf(q.p[0].headset_name, PLAN_NAME, "Quest A"); plan_fix(&q);
    CHECK(plan_validate(&q, why, sizeof why));
    q.p[0].kat = 1; plan_fix(&q);
    CHECK(q.p[0].kat == 1 && plan_validate(&q, why, sizeof why));
    q.p[1].kat = 1; plan_fix(&q);
    CHECK(q.p[1].kat == 0);                                      /* a flat player cannot have the treadmill */
    q = p; q.p[1].character = PLAN_CHAR_LINK;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "Link"));
    q = p; q.p[1].group = 1; q.p[1].character = PLAN_CHAR_LINK; plan_fix(&q);
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "save file"));   /* two worlds on one PC need different save files */
    q.p[1].save_slot = 2; CHECK(plan_validate(&q, why, sizeof why));
    q = p; q.p[0].render = PLAN_RENDER_HEADSET; plan_fix(&q);
    CHECK(!plan_validate(&q, why, sizeof why));                  /* a flat player cannot be "standalone on a headset" */
    q = p; snprintf(q.p[1].name, PLAN_NAME, "%s", q.p[0].name);
    CHECK(!plan_validate(&q, why, sizeof why));

    /* save file rules: the files are 1..3 of one wiiking2.sav; one world on one device is one game = one file; worlds on one device need different files */
    q = p; q.p[1].save_slot = 2;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "same save file"));      /* Link and Zelda of one world on one PC: one game, one file */
    plan_fix(&q);
    CHECK(q.p[1].save_slot == q.p[0].save_slot && plan_validate(&q, why, sizeof why));   /* ... and every edit repairs it */
    q = p; q.p[0].save_slot = 0;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "1 to 3"));              /* 0 is not a file (an older text had 0-based slots) */
    plan_fix(&q);
    CHECK(q.p[0].save_slot == 1 && q.p[1].save_slot == 1);
    q = p; q.p[0].save_slot = 4; plan_fix(&q); CHECK(q.p[0].save_slot == 1);
    q = p; q.p[0].group = 1; q.p[1].group = 0; q.p[1].character = PLAN_CHAR_LINK; q.p[0].character = PLAN_CHAR_ZELDA;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "Zelda cannot play alone"));   /* a solo Zelda is not allowed */
    q = p; q.p[1].character = PLAN_CHAR_LINK; q.p[1].group = 1; q.p[1].save_slot = 2; plan_fix(&q);
    CHECK(plan_validate(&q, why, sizeof why));                                          /* a solo Link (second world, own file) is fine */
    /* the other devices are free: two PCs may both use file 1 for different worlds */
    q = p; q.p[1].group = 1; q.p[1].character = PLAN_CHAR_LINK; q.p[1].compute_id = 0xA2; snprintf(q.p[1].compute_name, PLAN_NAME, "Other PC"); q.p[1].save_slot = 1; plan_fix(&q);
    CHECK(plan_validate(&q, why, sizeof why));
    /* a standalone headset is its own device: different worlds on ONE headset share nothing either */
    q = p; q.p[0].vr = 1; q.p[0].render = PLAN_RENDER_HEADSET; q.p[0].headset_id = 0xB1; q.p[1].vr = 1; q.p[1].render = PLAN_RENDER_HEADSET; q.p[1].headset_id = 0xB2;
    q.p[1].group = 1; q.p[1].character = PLAN_CHAR_LINK; plan_fix(&q);
    CHECK(plan_validate(&q, why, sizeof why));                                          /* two headsets: two devices, same file number is fine */
    /* the number of players: explicit errors, never a silent cut */
    plan_make_default(&q, 4);
    CHECK(q.nplayers == 4 && q.p[2].group == 1 && q.p[3].group == 1 && q.p[2].save_slot == 2 && plan_validate(&q, why, sizeof why));   /* 4 = two worlds of two */
    q.p[2].group = 0; q.p[3].group = 0;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "two players at most"));  /* three or four in one world */
    q = p; q.nplayers = 5;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "1 to 4"));
    q.nplayers = 0;
    CHECK(!plan_validate(&q, why, sizeof why) && strstr(why, "1 to 4"));
    {   /* a text with five players is refused as a whole */
        char big[4096];
        plan_make_default(&q, 4);
        int bn = plan_to_text(&q, big, sizeof big);
        CHECK(bn > 0);
        const char *pl = strstr(big, "p=");
        char extra[256];
        const char *pe = strchr(pl, '\n');
        snprintf(extra, sizeof extra, "%.*s\n", (int)(pe - pl), pl);
        strcat(big, extra);
        Plan bigp;
        CHECK(!plan_from_text(big, &bigp));
        big[bn] = 0;
    }

    /* text round trip, every field */
    q = p;
    q.p[0].vr = 1; q.p[0].headset_id = 0xB1; snprintf(q.p[0].headset_name, PLAN_NAME, "Quest A"); q.p[0].kat = 1; q.p[0].render = PLAN_RENDER_PHONE; q.p[0].save_slot = 2;
    q.p[0].compute_id = 0xC3; snprintf(q.p[0].compute_name, PLAN_NAME, "Red Magic");
    q.p[1].save_slot = 1; q.p[1].pad = 3;
    snprintf(q.name, sizeof q.name, "Link and Zelda"); q.id = 0x1234567890abcdefull; q.version = 7; q.stamp = 1800000000; q.locked = true; q.sender_id = 0xA1; snprintf(q.sender_name, PLAN_NAME, "GAMING-PC");
    plan_fix(&q);
    char txt[2048];
    int n = plan_to_text(&q, txt, sizeof txt);
    CHECK(n > 0 && strncmp(txt, "sshdplan 1", 10) == 0);
    Plan r;
    CHECK(plan_from_text(txt, &r));
    CHECK(r.id == q.id && r.version == 7 && r.locked && r.nplayers == 2 && !strcmp(r.name, q.name) && r.sender_id == 0xA1);
    CHECK(!memcmp(&r.p[0], &q.p[0], sizeof r.p[0]) && !memcmp(&r.p[1], &q.p[1], sizeof r.p[1]));
    CHECK(r.p[0].kat == 1 && r.p[0].vr == 1 && r.p[0].render == PLAN_RENDER_PHONE && r.p[0].save_slot == 2 && r.p[1].pad == 3);
    CHECK(!plan_from_text("swplan 1\nid=1\n", &r));               /* the sister project's plan text is not ours */
    CHECK(!plan_from_text("garbage", &r));
    CHECK(plan_to_text(&q, txt, 40) == 0);                        /* does not fit: 0, no overflow */

    /* files, lock, unlock */
    plan_net_set_port(47833); plan_net_loopback_only(true);       /* (the LAN thread: its own test port, no LAN broadcast) */
    plan_start();
    plan_stop();
    plan_edit(&p);
    plan_get(&r);
    CHECK(r.nplayers == 2 && !r.locked);
    CHECK(plan_lock());
    CHECK(plan_active());
    plan_get(&r);
    CHECK(r.locked && r.id && r.version == 1 && r.sender_id == 0xA1 && r.name[0]);
    CHECK(plan_preset_save(&r, "Evening") && plan_preset_save(&r, "Weekend"));
    char names[8][PLAN_TITLE];
    CHECK(plan_presets(names, 8) == 2);
    Plan lp;
    CHECK(plan_preset_load("Evening", &lp) && !lp.locked && lp.id == 0 && lp.nplayers == 2);
    CHECK(plan_last(&lp, why, sizeof why) && why[0]);
    CHECK(plan_preset_delete("Weekend") && plan_presets(names, 8) == 1);
    int ch, vr, sl, kat;
    CHECK(plan_my_look(&ch, &vr, &sl, &kat) && ch == PLAN_CHAR_LINK && vr == 0 && sl == 1 && kat == 0);   /* the game's file 1 */
    char nm[PLAN_NAME];
    CHECK(plan_my_player_name(nm, sizeof nm) && !strcmp(nm, "Player 1"));
    plan_unlock();
    CHECK(!plan_active());
    plan_get(&r);
    CHECK(!r.locked && r.version == 2);

    /* reservation: this PC is reserved for Ana's headset */
    plan_make_default(&q, 1);
    q.p[0].vr = 1; q.p[0].headset_id = 0xB1; snprintf(q.p[0].headset_name, PLAN_NAME, "Quest A"); snprintf(q.p[0].name, PLAN_NAME, "Ana");
    plan_fix(&q);
    plan_edit(&q);
    CHECK(plan_lock());
    char msg[160], who[PLAN_NAME], hs[PLAN_NAME];
    CHECK(plan_admit(0xB1, "Quest A", msg, sizeof msg));
    CHECK(!plan_admit(0xB2, "Quest B", msg, sizeof msg) && strstr(msg, "Reserved for Ana"));
    CHECK(plan_reserved_for(who, sizeof who, hs, sizeof hs) && !strcmp(who, "Ana") && !strcmp(hs, "Quest A"));
    plan_unlock();
    CHECK(plan_admit(0xB2, "Quest B", msg, sizeof msg));          /* no locked plan: open as always */
    printf("test_plan: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
