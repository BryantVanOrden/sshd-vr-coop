// Link's effects on the sword he holds: the game makes the particles of the Skyward Strike's charge and glow around ITS sword, the headset draws the sword at the controller.
#pragma once
#include <stdbool.h>
#include <stdint.h>
// draw thread, at the sword's own draw (xr_body.c item_place): drawn = A x the game's, view space 3x4
void xr_fx_sword(const float A[12]);
// draw thread, for an instanced draw whose instances carry their model -> view rows (particles). inst = a copy of the instance stream, `count` instances of `stride` bytes; off[0..2] the byte
// offsets of the three rows, off[3..5] those of a screen matrix or -1; cam = the draw's camera 4x4 (may be NULL). The instances of the sword's particles are moved in the copy; true = any was.
bool xr_fx_particles(uint8_t *inst, uint32_t stride, uint32_t count, const int off[6], const float *cam);
