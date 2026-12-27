// The game's own messages rewritten for the controls in use (sshd/docs/button-prompts.md), the pure half: no files, no game. Tested by
// sshd/tests/test_prompt_text.c; the other half is prompt_text.c.
//
// prompts_en.dat (sshd/tools/prompts/make_text.py, from the player's own game files; game text, never in git), little endian:
//   "SPT1", u32 records; each: char path[64] (RomFS), u32 off, u32 len, u32 mask, orig[len], then touch[len] if mask & 1, then pad[len] if mask & 2.
// A record is the whole text section of one message file inside an archive: same place, same length, other words.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { PT_ORIGINAL, PT_TOUCH, PT_PAD };  // which words
#define PT_MAX_RECORDS 32
typedef struct {
    char path[65];
    uint32_t off, len;
    const uint8_t *text[3];   // by PT_*; a variant the pack does not have is the original
    uint64_t abs;             // where the section starts in the RomFS image (prompt_text.c)
    uint8_t *placed;          // where the game has read the whole section to (guest memory), for a change of controls; NULL: not seen
    bool usable;              // the image holds the original words there (checked as they are read)
} PtRecord;

// -> the number of records, or -1: not a pack
static inline int pt_parse(const uint8_t *d, size_t n, PtRecord *out, int max) {
    uint32_t count;
    if (n < 8 || memcmp(d, "SPT1", 4)) return -1;
    memcpy(&count, d + 4, 4);
    if (count > (uint32_t)max) return -1;
    size_t at = 8;
    for (uint32_t i = 0; i < count; i++) {
        PtRecord *r = &out[i];
        uint32_t mask;
        if (n - at < 76) return -1;
        memset(r, 0, sizeof *r);
        memcpy(r->path, d + at, 64);
        memcpy(&r->off, d + at + 64, 4), memcpy(&r->len, d + at + 68, 4), memcpy(&mask, d + at + 72, 4);
        at += 76;
        const int parts = 1 + (mask & 1) + (mask >> 1 & 1);
        if (!r->len || r->len > 1u << 20 || mask > 3 || (n - at) / (size_t)parts < r->len) return -1;
        r->text[PT_ORIGINAL] = r->text[PT_TOUCH] = r->text[PT_PAD] = d + at;
        at += r->len;
        if (mask & 1) r->text[PT_TOUCH] = d + at, at += r->len;
        if (mask & 2) r->text[PT_PAD] = d + at, at += r->len;
        r->usable = true;
    }
    return (int)count;
}

// `buf` holds `n` bytes just read from image offset `off`: put the words `which` over every record's part of it. A part that does not hold the original
// words (another version or language of the game) switches its record off.
static inline void pt_read(PtRecord *r, int records, int which, uint64_t off, uint8_t *buf, uint64_t n) {
    for (int i = 0; i < records; i++, r++) {
        const uint64_t from = r->abs > off ? r->abs : off, to = r->abs + r->len < off + n ? r->abs + r->len : off + n;
        if (!r->usable || !r->abs || from >= to) continue;
        if (memcmp(buf + (from - off), r->text[PT_ORIGINAL] + (from - r->abs), (size_t)(to - from))) {
            r->usable = false;
            r->placed = NULL;
            continue;
        }
        memcpy(buf + (from - off), r->text[which] + (from - r->abs), (size_t)(to - from));
        if (from == r->abs && to == r->abs + r->len) r->placed = buf + (from - off);
    }
}

// The controls changed: write the new words where the section was read to, if it is still there (the memory holds one of its three texts)
static inline bool pt_rewrite(PtRecord *r, int which) {
    if (!r->usable || !r->placed) return false;
    for (int k = 0; k < 3; k++)
        if (!memcmp(r->placed, r->text[k], r->len)) {
            memcpy(r->placed, r->text[which], r->len);
            return true;
        }
    r->placed = NULL;   // (freed and used for something else)
    return false;
}
