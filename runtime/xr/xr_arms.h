// sshd-quest VR: Link's forearms in first person, from each controller hand toward an estimated elbow (see xr_arms.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "xr_body.h"
// A skinned draw of Link's upper body in first person: true = its bone palette (slot 3) was replaced so that only the forearms show,
// at the controllers' hands; draw it. false = not ours (the caller's rules apply).
bool xr_arms_draw(uint64_t *slots, const XrBodyDraw *d);
bool xr_arms_forearm_delta(int side, uint64_t nowp, float D[12]);   // his forearm -> ours, view space; false: no forearm shown in the last presents
