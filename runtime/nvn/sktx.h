// The block-compressed replacement texture files (.sastc / .sbc7) written by sshd/tools/texcomp: a 24-byte header and the mip levels,
// largest first (layout: sshd/tools/texcomp/src/container.rs). Parsing only; no dependencies, tested by sshd/tests/test_sktx.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SKTX_ASTC = 1, SKTX_BC7 = 2 };
#define SKTX_HEADER 24

typedef struct {
    uint8_t codec, srgb, bw, bh;
    uint32_t levels, width, height;
    uint32_t bytes;   // all levels
} SktxInfo;

// Bytes of one level: whole blocks of 16 bytes.
size_t sktx_level_bytes(const SktxInfo *i, uint32_t level);
// `data` is the whole file. False for anything that is not exactly a well-formed file (then the caller keeps the PNG path).
bool sktx_parse(const uint8_t *data, size_t size, SktxInfo *out);
