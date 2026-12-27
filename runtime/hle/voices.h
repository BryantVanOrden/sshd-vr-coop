// Voice acting playback (runtime/hle/voices.c). Off (the default) it does nothing: each entry point is one test.
#pragma once
#include <stdint.h>

// Audio thread, once per block: look at the game's message window and add the voice to the interleaved stereo block
void voices_mix(float *stereo, uint32_t frames, uint32_t rate, const void *renderer);
// The renderer's thread has ended (a reboot in this process, or the game closed it): the next one that mixes speaks
void voices_renderer_gone(const void *renderer);
// Sound thread (runtime/hle/snd_mix.c): the level for the game's own sound player `index` while a voice speaks (1 = untouched)
float voices_duck(int player);
// Co-op thread: the partner chose a reply
void voices_rx_reply(const void *data, int len);
