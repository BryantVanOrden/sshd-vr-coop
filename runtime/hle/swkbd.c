// Software keyboard (naming Link on a new file, ...). On the Switch nn::swkbd::ShowKeyboard launches the keyboard
// library applet; our am service has no applets, so the game crashed. ShowKeyboard is replaced here: the overlay
// (runtime/ui/menu.mm menu_keyboard_run) asks for the text - typed directly with a keyboard, an on-screen keyboard
// with a controller - while this (game) thread keeps re-presenting the last frame.
#include <stdio.h>
#include <string.h>
#include <SDL3/SDL_stdinc.h>

#include "../hle.h"

int menu_keyboard_run(const char *initial, int max_len, char *out, int cap);  // runtime/ui/menu.mm

// UTF-16LE <-> UTF-8 by hand, not SDL_iconv_string: on Android SDL uses bionic's iconv, and UTF-8 -> UTF-16LE never
// returned there (the game hung after naming Link, Red Magic + Quest 3; host stack: SDL_iconv_string ->
// iconv -> mbrtoc32). Unpaired surrogates and bad bytes become U+FFFD.
static size_t u16_to_utf8(const uint16_t *u, size_t n, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n && u[i]; i++) {
        uint32_t cp = u[i];
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < n && u[i + 1] >= 0xdc00 && u[i + 1] <= 0xdfff)
            cp = 0x10000 + ((cp - 0xd800) << 10) + (u[++i] - 0xdc00);
        else if (cp >= 0xd800 && cp <= 0xdfff) cp = 0xfffd;
        char b[4];
        size_t k = cp < 0x80 ? (b[0] = (char)cp, 1)
                 : cp < 0x800 ? (b[0] = (char)(0xc0 | cp >> 6), b[1] = (char)(0x80 | (cp & 0x3f)), 2)
                 : cp < 0x10000 ? (b[0] = (char)(0xe0 | cp >> 12), b[1] = (char)(0x80 | ((cp >> 6) & 0x3f)), b[2] = (char)(0x80 | (cp & 0x3f)), 3)
                 : (b[0] = (char)(0xf0 | cp >> 18), b[1] = (char)(0x80 | ((cp >> 12) & 0x3f)), b[2] = (char)(0x80 | ((cp >> 6) & 0x3f)), b[3] = (char)(0x80 | (cp & 0x3f)), 4);
        if (o + k >= cap) break;
        memcpy(out + o, b, k);
        o += k;
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
}

// UTF-8 -> UTF-16LE, at most cap units (no terminator written); a pair is never split. Returns the units written.
static size_t utf8_to_u16(const char *s, uint16_t *out, size_t cap) {
    const unsigned char *p = (const unsigned char *)s;
    size_t o = 0;
    while (*p) {
        uint32_t cp;
        int k;
        if (*p < 0x80) { cp = *p; k = 1; }
        else if ((*p & 0xe0) == 0xc0) { cp = *p & 0x1f; k = 2; }
        else if ((*p & 0xf0) == 0xe0) { cp = *p & 0x0f; k = 3; }
        else if ((*p & 0xf8) == 0xf0) { cp = *p & 0x07; k = 4; }
        else { cp = 0xfffd; k = 1; }
        for (int j = 1; j < k; j++) {
            if ((p[j] & 0xc0) != 0x80) { cp = 0xfffd; k = j; break; }
            cp = cp << 6 | (p[j] & 0x3f);
        }
        p += k;
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
        if (cp >= 0x10000) {
            if (o + 2 > cap) break;
            cp -= 0x10000;
            out[o++] = (uint16_t)(0xd800 + (cp >> 10));
            out[o++] = (uint16_t)(0xdc00 + (cp & 0x3ff));
        } else {
            if (o + 1 > cap) break;
            out[o++] = (uint16_t)cp;
        }
    }
    return o;
}

// nn::swkbd::ShowKeyboard(nn::swkbd::String *out, const nn::swkbd::ShowKeyboardArg &arg) -> nn::Result
// String = {void *ptr; size_t bufSize}
// ShowKeyboardArg (probed while naming Link): +0x3ac text max length, +0x3b0 min length, +0x3c0 / +0x3c4
// initial text offset / length (UTF-16) in the work buffer at +0x4d0.
// KeyboardConfig::IsUseUtf8 (+0x3bd) selects the output encoding; otherwise it is UTF-16LE.
HLE_FUNC("_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", swkbd_show) {
    uint64_t out = c->x[0], arg = c->x[1];
    uint64_t ptr = LD64(out), size = LD64(out + 8);
    int max_len = (int)*(const int32_t *)(uintptr_t)(arg + 0x3ac);
    uint32_t off = *(const uint32_t *)(uintptr_t)(arg + 0x3c0), n = *(const uint32_t *)(uintptr_t)(arg + 0x3c4);
    uint64_t wb = LD64(arg + 0x4d0);
    char initial[96] = "";
    if (wb && n) {
        // Bound the read and supply our own terminator (the length excludes NUL).
        uint16_t u[96] = {0};
        size_t count = n < 95 ? n : 95;
        memcpy(u, (const void *)(uintptr_t)(wb + off), count * 2);
        if (count && u[count - 1] >= 0xd800 && u[count - 1] <= 0xdbff) u[--count] = 0;
        u16_to_utf8(u, count, initial, sizeof initial);
    }
    char text[96] = {0};
    int ok = menu_keyboard_run(initial, max_len, text, sizeof text);
    if (!ok) snprintf(text, sizeof text, "%s", initial);  // cancelled: keep what was there
    LOG("[swkbd] name entry (max %d, initial \"%s\"): %s \"%s\"\n", max_len, initial, ok ? "entered" : "cancelled", text);
    if (ptr && size) {
        memset((void *)(uintptr_t)ptr, 0, size);
        if (*(const uint8_t *)(uintptr_t)(arg + 0x3bd)) {
            SDL_utf8strlcpy((char *)(uintptr_t)ptr, text, size);
        } else if (size >= 2) {
            size_t cap = size / 2 - 1;  // (the buffer was zeroed: the terminator is there)
            if (max_len > 0 && cap > (size_t)max_len) cap = (size_t)max_len;
            uint16_t u[96];
            if (cap > 96) cap = 96;
            size_t count = utf8_to_u16(text, u, cap);
            memcpy((void *)(uintptr_t)ptr, u, count * 2);
        }
    }
    c->x[0] = 0;
}
