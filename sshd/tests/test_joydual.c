// runtime/hle/joydual.h: flat / headset / host / host after the headset left.
#include <stdio.h>
#include "../../runtime/hle/joydual.h"

static int fails;
#define CHECK(x) do { if (!(x)) fails++, printf("FAILED line %d: %s\n", __LINE__, #x); } while (0)

int main(void) {
    // flat play, no stream: the setting (off on a computer or a phone), never because a host once had a headset
    CHECK(!joydual_style_for(NULL, false, false, false));
    CHECK(!joydual_style_for(NULL, false, false, true));
    // the headset's own build: the setting (on by default there); its player's "off" holds
    CHECK(joydual_style_for(NULL, true, false, false));
    CHECK(joydual_held(true, false, false));
    CHECK(!joydual_style_for(NULL, false, false, false));
    // a host that never had a headset with hands: Pro, even with vr_joydual = 1 left in its ini
    CHECK(!joydual_style_for(NULL, true, true, false));
    CHECK(!joydual_held(false, true, true));
    // a host whose last headset had hands: the pair; motion controls only once a hand is there
    CHECK(joydual_style_for(NULL, false, true, true));
    CHECK(!joydual_held(true, true, false));
    CHECK(joydual_held(true, true, true));
    // after that headset left (the session's hands are forgotten): button controls again
    CHECK(!joydual_held(true, true, false));
    // the environment wins everywhere; empty is unset
    CHECK(!joydual_style_for("0", true, true, true));
    CHECK(joydual_style_for("1", false, false, false));
    CHECK(!joydual_style_for("", false, true, false));
    // a headset's "motion controls off" is in its own settings file; no file or no such line says nothing
    CHECK(joydual_headset_off("# x\nvr_hands = 1\nvr_joydual = 0\n"));
    CHECK(!joydual_headset_off("vr_joydual = 1\n"));
    CHECK(!joydual_headset_off("vr_hands = 1\n"));
    CHECK(!joydual_headset_off(""));
    printf("%s\n", fails ? "joydual: FAILED" : "joydual: ok");
    return fails ? 1 : 0;
}
