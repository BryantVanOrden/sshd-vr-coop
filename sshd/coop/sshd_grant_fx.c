#include "sshd_grant_fx.h"

int sshd_wheel_slot(uint16_t item) {
    switch (item) {
    case 19: case 90: case 91: return 0;           /* Bow, Iron Bow, Sacred Bow */
    case 53: case 75: case 76: case 77: return 1;  /* Beetle, Hook, Quick, Tough Beetle */
    case 92: return 2;                              /* Bomb Bag */
    case 71: case 140: return 3;                    /* Bug Net, Big Bug Net */
    case 52: case 105: return 4;                    /* Slingshot, Mighty Scattershot */
    case 20: return 5;                              /* Clawshots */
    case 137: return 6;                             /* Whip */
    case 49: return 7;                              /* Gust Bellows */
    default: return -1;
    }
}

SshdGrantFx sshd_grant_fx(uint16_t item) {
    SshdGrantFx fx = {false, false, 0};
    if (sshd_wheel_slot(item) >= 0) fx.wheel_item = true, fx.story = SSHD_STORY_B_WHEEL_UNLOCKED;
    else if (item >= 9 && item <= 14) fx.sword = true;
    else if (item == 112) fx.story = SSHD_STORY_POUCH_UNLOCKED;
    return fx;
}
