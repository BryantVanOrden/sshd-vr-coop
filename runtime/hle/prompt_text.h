// The game's messages in the words of the controls in use (prompt_text.c).
#pragma once
#include <stdint.h>

void prompt_text_read(uint64_t off, uint8_t *buf, uint64_t n);   // every RomFS read (runtime/services/fs.c), `off` in the image
void prompt_text_frame(void);                                    // once a frame: a change of controls rewrites what is in memory
