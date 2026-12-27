// sshd-quest VR: the boss door's key puzzle by hand (runtime/xr/xr_bosskey.c; sshd/docs/vr-boss-key.md).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../../sshd/stream/stream_proto.h"

void xr_bosskey_boot(void);                          // runtime/main.c, before any game code runs
void xr_bosskey_pose(const StreamPoseMsg *m);        // every headset pose sample (xr_firstperson.c's feed)
void xr_bosskey_buttons(uint64_t *buttons);          // the pad after all sources (runtime/hle/input.c): the push's A press
bool xr_bosskey_take_buzz(float *amp, int *ms);      // a pending buzz for the key hand (xr_controls.c)

// the draw path: the small copy of the lock and key at the other hand
typedef struct {
    float rm[9], size;                 // view space: p' = to + size * rm (p - from)
    float from[3], to[3];
    float key[3];                      // the key's place (view space), and how far it is moved away from the lock in the copy (view space)
    float gap[3];
    int log;
} XrBossKeyMini;
bool xr_bosskey_mini(XrBossKeyMini *o);              // false: no copy now
