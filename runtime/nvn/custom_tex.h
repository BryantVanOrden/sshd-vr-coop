#pragma once
#include <SDL3/SDL.h>
#include "nvn.h"
#include "sktx.h"

void custom_tex_init(void);
int custom_tex_count(void);
// Caller owns the returned RGBA32 surface; NULL leaves the original texture intact. PNG only (tools, tests).
SDL_Surface *custom_tex_load(const NvnTexture *t);

// A replacement as the renderer takes it: either an RGBA32 surface (from the PNG) or a whole .sastc / .sbc7 file (blocks at
// file + SKTX_HEADER, described by info). The compressed file next to the PNG is used when the renderer said it can sample the codec
// (custom_tex_set_formats) and the file is well formed; anything else falls back to the PNG. LARECOMP_HD_COMPRESSED=0: PNG only.
typedef struct { SDL_Surface *surf; uint8_t *file; SktxInfo info; } CustomImage;
void custom_tex_set_formats(unsigned codecs);   // bit 1 << SKTX_ASTC, bit 1 << SKTX_BC7
bool custom_tex_load_image(const NvnTexture *t, CustomImage *out);
size_t custom_image_bytes(const CustomImage *i);   // what it costs to upload (without the mips the GPU makes of a surface)
void custom_image_free(CustomImage *i);

// Asynchronous replacement (the Quest / Android default; LARECOMP_HD_SYNC=1 = the old synchronous path): the game thread uploads the original at once and
// only copies the texture's data (custom_tex_request); a worker thread hashes it, finds the PNG, decodes and converts it; the render thread then
// takes the finished surface (custom_tex_poll) a few MB per frame and swaps the image in. No frame ever waits for a PNG.
bool custom_tex_srgb(uint32_t nvn_format);
bool custom_tex_async(void);
#define CUSTOM_TEX_BUSY ((void *)1)   // the request queue is full: ask again later
void *custom_tex_request(const NvnTexture *t);   // NULL: no replacement can exist for this texture
// 0 = not ready (or larger than max_bytes), 1 = *out is the replacement (caller frees it), -1 = no replacement after all. 1 / -1 end the job.
int custom_tex_poll(void *job, CustomImage *out, size_t max_bytes);
void custom_tex_cancel(void *job);

