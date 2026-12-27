// sshd-quest VR: the game's Beetle (dAcBoomerang_c) as the first-person view reads it. Game thread only.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct XrBeetle {
    float pos[3];       // the actor's place (world)
    int16_t rot[3];     // the actor's angles (x pitch, y heading, z bank; s16)
    char state[24];     // the actor's state name ("Wait", "Move", "ReturnWait", ...)
    uint64_t actor;
} XrBeetle;

// The Beetle's actor this present frame. False: none found (not equipped, or Link is gone). `look` = search the actor list when it is not known.
bool xr_beetle_read(XrBeetle *b, bool look);
