// The game's messages in the words of the controls in use: the pack and what it does to the bytes read from the RomFS (runtime/hle/prompt_text_core.h). Made-up bytes.
#include <stdio.h>
#include <stdlib.h>

#include "../../runtime/hle/prompt_text_core.h"

static int checks, fails;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static size_t record(uint8_t *d, const char *path, uint32_t off, uint32_t len, uint32_t mask, const char *orig, const char *touch, const char *pad) {
    size_t at = 0;
    memset(d, 0, 64), strcpy((char *)d, path), at = 64;
    memcpy(d + at, &off, 4), memcpy(d + at + 4, &len, 4), memcpy(d + at + 8, &mask, 4), at += 12;
    memcpy(d + at, orig, len), at += len;
    if (mask & 1) memcpy(d + at, touch, len), at += len;
    if (mask & 2) memcpy(d + at, pad, len), at += len;
    return at;
}

int main(void) {
    static uint8_t pack[1024];
    uint32_t n = 2;
    memcpy(pack, "SPT1", 4), memcpy(pack + 4, &n, 4);
    size_t size = 8;
    size += record(pack + size, "US/a.arc", 4, 8, 3, "ORIGINAL", "TOUCH...", "PAD.....");
    size += record(pack + size, "US/b.arc", 0, 5, 1, "other", "TOUCH", NULL);
    PtRecord r[PT_MAX_RECORDS];
    CHECK(pt_parse(pack, size, r, PT_MAX_RECORDS) == 2);
    CHECK(!strcmp(r[0].path, "US/a.arc") && r[0].off == 4 && r[0].len == 8);
    CHECK(r[1].text[PT_PAD] == r[1].text[PT_ORIGINAL]);   // (no variant: the original)
    CHECK(pt_parse(pack, size - 1, r, PT_MAX_RECORDS) == -1);
    CHECK(pt_parse(pack, 6, r, PT_MAX_RECORDS) == -1);
    CHECK(pt_parse((const uint8_t *)"nope1234", 8, r, PT_MAX_RECORDS) == -1);
    CHECK(pt_parse(pack, size, r, PT_MAX_RECORDS) == 2);

    // an image: record 0 at 100 + 4, record 1 at 300
    static uint8_t image[512], mem[512];
    memcpy(image + 104, "ORIGINAL", 8), memcpy(image + 300, "other", 5);
    r[0].abs = 104, r[1].abs = 300;
    memcpy(mem, image, sizeof mem);
    pt_read(r, 2, PT_TOUCH, 0, mem, 512);   // the whole at once
    CHECK(!memcmp(mem + 104, "TOUCH...", 8) && !memcmp(mem + 300, "TOUCH", 5));
    CHECK(r[0].placed == mem + 104 && r[1].placed == mem + 300);
    CHECK(pt_rewrite(&r[0], PT_PAD) && !memcmp(mem + 104, "PAD.....", 8));
    CHECK(pt_rewrite(&r[0], PT_ORIGINAL) && !memcmp(mem + 104, "ORIGINAL", 8));
    memcpy(mem + 104, "reused!!", 8);   // the memory serves something else now: left alone
    CHECK(!pt_rewrite(&r[0], PT_TOUCH) && !memcmp(mem + 104, "reused!!", 8) && !r[0].placed);

    r[0].placed = NULL;
    memcpy(mem, image, sizeof mem);
    pt_read(r, 2, PT_PAD, 100, mem + 100, 7);    // in two pieces that cut the section
    pt_read(r, 2, PT_PAD, 107, mem + 107, 100);
    CHECK(!memcmp(mem + 104, "PAD.....", 8));
    CHECK(!r[0].placed);   // (not read in one: no rewrite in memory; the next load has it)
    pt_read(r, 2, PT_PAD, 300, mem + 300, 5);
    CHECK(!memcmp(mem + 300, "other", 5));       // (record 1 has no pad words)

    memcpy(mem, image, sizeof mem);
    memcpy(mem + 104, "Deutsch!", 8);            // another language or version: left alone, and switched off
    pt_read(r, 2, PT_TOUCH, 0, mem, 200);
    CHECK(!memcmp(mem + 104, "Deutsch!", 8) && !r[0].usable);

    printf("test_prompt_text: %d checks, %s\n", checks, fails ? "FAILED" : "all passed");
    return fails != 0;
}
