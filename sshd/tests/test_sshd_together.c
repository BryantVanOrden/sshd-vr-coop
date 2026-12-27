/* Unit checks for sshd/coop/sshd_together.[ch]: stage kinds, modes, wire round trips, the tear set, boss health sharing. */
#include <stdio.h>
#include <string.h>
#include "../coop/sshd_together.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main(void) {
    CHECK(sshd_tog_stage_kind("S100") == SSHD_STAGE_REALM);
    CHECK(sshd_tog_stage_kind("S000") == SSHD_STAGE_REALM);
    CHECK(sshd_tog_stage_kind("B100") == SSHD_STAGE_BOSS);
    CHECK(sshd_tog_stage_kind("B201_1") == SSHD_STAGE_BOSS);
    CHECK(sshd_tog_stage_kind("D100") == SSHD_STAGE_OTHER);
    CHECK(sshd_tog_stage_kind("F000") == SSHD_STAGE_OTHER);
    CHECK(sshd_tog_stage_kind("F001r") == SSHD_STAGE_OTHER);
    CHECK(sshd_tog_stage_kind("") == SSHD_STAGE_OTHER);
    CHECK(sshd_tog_stage_kind(NULL) == SSHD_STAGE_OTHER);
    CHECK(sshd_tog_stage_kind("Sx00") == SSHD_STAGE_OTHER);

    CHECK(sshd_tog_effective(7, 7) == 7);
    CHECK(sshd_tog_effective(7, 5) == 5);
    CHECK(sshd_tog_effective(2, 4) == 0);
    CHECK(sshd_tog_effective(0xff, 0xff) == 7);

    uint8_t b[16];
    SshdTogHello h = {5}, h2;
    sshd_tog_hello_encode(&h, b);
    CHECK(sshd_tog_hello_decode(b, SSHD_TOG_HELLO_SIZE, &h2) && h2.modes == 5);
    CHECK(!sshd_tog_hello_decode(b, 2, &h2));
    b[0] = 9;
    CHECK(!sshd_tog_hello_decode(b, SSHD_TOG_HELLO_SIZE, &h2));

    SshdTogRealm r = {SSHD_REALM_TEAR, 0x1234, 0xdeadbeef, 7}, r2;
    sshd_tog_realm_encode(&r, b);
    CHECK(sshd_tog_realm_decode(b, SSHD_TOG_REALM_SIZE, &r2) && r2.op == SSHD_REALM_TEAR && r2.stage == 0x1234 && r2.key == 0xdeadbeef && r2.n == 7);
    b[1] = 0;
    CHECK(!sshd_tog_realm_decode(b, SSHD_TOG_REALM_SIZE, &r2));
    b[1] = 9;
    CHECK(!sshd_tog_realm_decode(b, SSHD_TOG_REALM_SIZE, &r2));
    CHECK(!sshd_tog_realm_decode(b, 5, &r2));

    SshdTogBoss bo = {SSHD_BOSS_HP, 0xabcd, 0x01020304, 321, 3}, bo2;
    sshd_tog_boss_encode(&bo, b);
    CHECK(sshd_tog_boss_decode(b, SSHD_TOG_BOSS_SIZE, &bo2) && bo2.op == SSHD_BOSS_HP && bo2.stage == 0xabcd && bo2.key == 0x01020304 && bo2.hp == 321 && bo2.epoch == 3);
    b[1] = 7;
    CHECK(!sshd_tog_boss_decode(b, SSHD_TOG_BOSS_SIZE, &bo2));

    /* tears: counted once, mine / theirs, full set */
    SshdTearSet t;
    sshd_tears_clear(&t);
    CHECK(sshd_tears_add(&t, 11, true) == 1);
    CHECK(sshd_tears_add(&t, 12, false) == 1);
    CHECK(sshd_tears_add(&t, 11, false) == 0);  /* both took it at once: one tear */
    CHECK(sshd_tears_add(&t, 12, true) == 0);
    CHECK(sshd_tears_total(&t) == 2 && sshd_tears_has(&t, 12) && !sshd_tears_has(&t, 13));
    for (uint32_t k = 100; k < 100 + SSHD_TEARS_MAX; k++) sshd_tears_add(&t, k, true);
    CHECK(sshd_tears_total(&t) == SSHD_TEARS_MAX);
    CHECK(sshd_tears_add(&t, 9999, true) == -1);

    /* boss health: local changes */
    SshdBossLocal bl = {0};
    uint8_t ep;
    CHECK(!sshd_boss_local_update(&bl, 20, &ep) && ep == 0);   /* baseline */
    CHECK(!sshd_boss_local_update(&bl, 20, &ep));              /* unchanged */
    CHECK(sshd_boss_local_update(&bl, 16, &ep) && ep == 0);    /* hit */
    CHECK(!sshd_boss_local_update(&bl, 16, &ep));
    CHECK(!sshd_boss_local_update(&bl, 19, &ep) && ep == 0);   /* a heal inside the phase (from 16 of 20): not a new phase */
    CHECK(sshd_boss_local_update(&bl, 8, &ep) && ep == 0);
    CHECK(!sshd_boss_local_update(&bl, 12, &ep) && ep == 0);   /* a partial heal from below half: not a refill */
    CHECK(sshd_boss_local_update(&bl, 6, &ep) && ep == 0);
    CHECK(sshd_boss_local_update(&bl, 30, &ep) && ep == 1);    /* refilled: new phase */
    CHECK(sshd_boss_local_update(&bl, 29, &ep) && ep == 1);
    /* remote */
    CHECK(sshd_boss_apply_remote(&bl, 29, 20, 1) == 20);       /* partner is lower: follow */
    CHECK(sshd_boss_apply_remote(&bl, 29, 29, 1) == 29);       /* equal: nothing */
    CHECK(sshd_boss_apply_remote(&bl, 29, 35, 1) == 29);       /* higher: nothing (health only goes down) */
    CHECK(sshd_boss_apply_remote(&bl, 29, 10, 0) == 29);       /* other epoch: not this phase */
    CHECK(sshd_boss_apply_remote(&bl, 29, 0, 1) == SSHD_BOSS_FLOOR);  /* partner's boss died: mine stops at the floor */
    CHECK(sshd_boss_apply_remote(&bl, 0, 5, 1) == 0);          /* my boss is dead already */
    SshdBossLocal none = {0};
    CHECK(sshd_boss_apply_remote(&none, 20, 5, 0) == 20);      /* not started */
    CHECK(sshd_boss_hp_plausible(12) && !sshd_boss_hp_plausible(0) && !sshd_boss_hp_plausible(0x5000));

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
