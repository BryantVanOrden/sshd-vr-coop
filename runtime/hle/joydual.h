// Which controllers the game is told about: a dual Joy-Con pair (motion controls) or a Pro Controller. Pure decisions, sshd/tests/test_joydual.c.
#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// The style, fixed at boot (the game asks for its sensors before any headset has connected). LARECOMP_SSHD_JOYDUAL wins. A stream host follows what its last
// headset had: the pair only after one with tracked hands (not the ini's vr_joydual: a headset's session writes it there). Elsewhere the setting.
static inline bool joydual_style_for(const char *env, bool setting, bool host, bool host_had_hands) {
    if (env && *env) return atoi(env) != 0;
    return host ? host_had_hands : setting;
}
// Whether the game's "controls" option is held at motion controls now. On a host's own choice only from a session's first tracked hand to that session's end:
// whoever plays at the computer before or after keeps button controls.
static inline bool joydual_held(bool style, bool by_host, bool session_hands) { return style && (!by_host || session_hands); }
// Whether a headset's own player settings file (player_settings.ini in its working copy) says "motion controls off". A headset that sent none says nothing: a
// computer's own vr_joydual is off by default and must not turn the pair off for the restart that is meant to bring it.
static inline bool joydual_headset_off(const char *ini) {
    for (const char *p = ini; p && *p;) {
        if (!strncmp(p, "vr_joydual = ", 13)) return atoi(p + 13) == 0;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return false;
}
