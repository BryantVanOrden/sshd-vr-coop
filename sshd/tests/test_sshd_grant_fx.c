/* test_sshd_grant_fx.c - the side effects a mirrored item needs besides its flag (wheel unlock, sword cache, pouch tab). */
#include <stdio.h>
#include "../coop/sshd_grant_fx.h"
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(void) {
    static const uint16_t wheel[] = {19, 90, 91, 92, 53, 75, 76, 77, 71, 140, 52, 105, 20, 137, 49};
    for (unsigned i = 0; i < sizeof wheel / sizeof *wheel; i++) {
        SshdGrantFx f = sshd_grant_fx(wheel[i]);
        CHECK(f.wheel_item && !f.sword && f.story == 58);
        CHECK(sshd_wheel_slot(wheel[i]) >= 0 && sshd_wheel_slot(wheel[i]) < 8);
    }
    CHECK(sshd_wheel_slot(19) == 0 && sshd_wheel_slot(53) == 1 && sshd_wheel_slot(92) == 2 && sshd_wheel_slot(52) == 4 && sshd_wheel_slot(20) == 5 && sshd_wheel_slot(137) == 6 && sshd_wheel_slot(49) == 7);
    for (uint16_t s = 9; s <= 14; s++) { SshdGrantFx f = sshd_grant_fx(s); CHECK(f.sword && !f.wheel_item && f.story == 0); }
    { SshdGrantFx f = sshd_grant_fx(112); CHECK(!f.wheel_item && !f.sword && f.story == 30); }
    { SshdGrantFx f = sshd_grant_fx(99); CHECK(!f.wheel_item && !f.sword && f.story == 0); }   /* Mogma Mitts: passive, the flag is all */
    { SshdGrantFx f = sshd_grant_fx(138); CHECK(!f.wheel_item && !f.sword && f.story == 0); }
    { SshdGrantFx f = sshd_grant_fx(3); CHECK(!f.wheel_item && !f.sword && f.story == 0); }
    CHECK(sshd_wheel_slot(15) == -1);
    if (fails) { printf("test_sshd_grant_fx: %d FAILED\n", fails); return 1; }
    printf("test_sshd_grant_fx: ok\n");
    return 0;
}
