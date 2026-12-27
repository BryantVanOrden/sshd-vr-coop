// Dowsing (0x68) and looking through his eyes (0x56) begin where the player looks. The game starts their look yaw (link +0x422) at the game camera's heading, and in first
// person that camera stays behind: comfort turns only turn our own view (xr_firstperson.c F.base). So the view swung to wherever the game's camera happened to be.
// xr_aim.c writes the view's base heading into the look yaw and his facing on the first calls of the action, before the game's own camera for it is made; from then on the
// stick and the right hand's motion steer it, as the game does. The head's turn is added on top by the camera, as before (so the head's yaw is NOT part of what is written).
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define XR_LOOK_GAP 10u     // presents without the action's function: the action has started anew
#define XR_LOOK_CALLS 3     // calls at the start that are given the heading

typedef struct { uint64_t last; int left; bool seen; } XrLookStart;

static inline bool xr_look_action(uint32_t a) { return a == 0x56 || a == 0x68; }

// Every call of a look action's function. may: first person, no lock-on target and the hand does not aim this action. true: write the heading in this call.
static inline bool xr_look_start(XrLookStart *s, uint64_t now, bool may) {
    if (!s->seen || now > s->last + XR_LOOK_GAP) s->left = XR_LOOK_CALLS;
    s->last = now, s->seen = true;
    if (!may) { s->left = 0; return false; }   // (not eligible at its start: not taken over half way through either)
    if (s->left <= 0) return false;
    s->left--;
    return true;
}

static inline int16_t xr_look_yaw16(float rad) { return (int16_t)(uint16_t)(long)lroundf(rad * (32768.0f / 3.14159265358979f)); }
