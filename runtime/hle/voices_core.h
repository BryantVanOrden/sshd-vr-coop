// Voice acting, the pure half (no game memory, no files, no threads; tested by sshd/tests/voices_test.c): which clip to play when the game's message window
// changes, and the pack format. The other half is voices.c. Design and numbers: sshd/docs/voices.md.
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../nvn/prompt_icons.h"
#include "voices_labels.h"

#define VOICE_LABEL 64

// The message window's states (main+0x1664900.., the k_msg list of runtime/xr/xr_view.c), folded to what playback needs. The two-step waits matter: the
// button press is accepted on the step from the first to the second (ChangePage0 -> 1, MsgEnd0 -> 1), and the new text comes after the button's animation.
typedef enum { VW_NONE, VW_HIDDEN, VW_IN, VW_TEXT, VW_PAGEWAIT, VW_PAGEGO, VW_ENDWAIT, VW_ENDGO, VW_VISIBLE, VW_DEMOWAIT, VW_DEMOOUT, VW_SELECT, VW_OUT } VoiceWin;

static inline VoiceWin voices_win_class(uint32_t state_off) {
    switch (state_off) {
    case 0x1664900: return VW_HIDDEN;
    case 0x16649b8: case 0x1664df0: return VW_IN;              // In, DemoIn
    case 0x1664a00: return VW_TEXT;                            // OutputText
    case 0x1664a48: return VW_PAGEWAIT;                        // WaitKeyChangePage0: waits for the button or the timer
    case 0x1664a90: return VW_PAGEGO;                          // WaitKeyChangePage1: pressed
    case 0x1664ad8: return VW_ENDWAIT;                         // WaitKeyMsgEnd0
    case 0x1664b20: return VW_ENDGO;                           // WaitKeyMsgEnd1: pressed
    case 0x1664bb0: return VW_SELECT;                          // WaitKeySelectQuestion
    case 0x1664cd0: return VW_OUT;                             // Out
    case 0x1664e38: return VW_DEMOWAIT;                        // DemoVisible: waits for the timer
    case 0x1664e80: return VW_DEMOOUT;                         // DemoOut: the box goes, then either the next page (DemoIn) or nothing
    case 0x1664b68:                                            // WaitKeyMsgEnd2
    case 0x1664bf8: case 0x1664c40: case 0x1664c88: case 0x1664d18: case 0x1664d60: case 0x1664da8: return VW_VISIBLE;  // map, explain
    default: return VW_NONE;
    }
}

typedef struct {
    VoiceWin win;
    const char *label;     // the message on screen ("" = none)
    const char *next;      // the message asked for next (set before the box opens: preload)
    int options, selected; // reply options of this message; the one chosen (-1: none yet)
    int next_pending;      // the window will show `next` when this message is done
    int timed, timer;      // the box turns by itself; counts left
    int lead;              // counts before a timed turn at which the next clip starts (voice with or just before the text)
    int wait_voice;        // a timed box is being held until the clip is over (voices_hold): no early start yet
} VoiceObs;

typedef enum { VE_PRELOAD, VE_PLAY, VE_REPLY, VE_STOP } VoiceEventKind;
typedef struct { VoiceEventKind kind; int index; char label[VOICE_LABEL]; } VoiceEvent;  // index: page, or reply option
#define VOICE_MAX_EVENTS 8

typedef struct {
    char label[VOICE_LABEL], next[VOICE_LABEL], old[VOICE_LABEL];
    int page, live, replied, options;
    int early;             // 1: the next page was started before its text; 2: the next message was (the box still shows `old`)
    VoiceWin win;
} VoiceTrack;

static inline void voices_copy_label(char *dst, const char *src) {
    size_t i = 0;
    while (src && i < VOICE_LABEL - 1 && src[i]) dst[i] = src[i], i++;
    dst[i] = 0;
}

static inline void voices_emit(VoiceEvent *ev, int *n, VoiceEventKind kind, const char *label, int index) {
    if (*n >= VOICE_MAX_EVENTS) return;
    ev[*n].kind = kind, ev[*n].index = index;
    voices_copy_label(ev[*n].label, label);
    (*n)++;
}

static inline void voices_play(VoiceTrack *t, VoiceEvent *ev, int *n) {
    voices_emit(ev, n, VE_PLAY, t->label, t->page);
    voices_emit(ev, n, VE_PRELOAD, t->label, t->page + 1);
}

static inline void voices_new_message(VoiceTrack *t, const char *label, VoiceEvent *ev, int *n) {
    voices_copy_label(t->label, label);
    t->page = 0, t->live = 1, t->replied = 0, t->early = 0;
    voices_play(t, ev, n);
}

static inline int voices_pagewait(VoiceWin w) { return w == VW_PAGEWAIT || w == VW_PAGEGO; }

// One look at the window -> what to do. Returns the number of events.
static inline int voices_track(VoiceTrack *t, const VoiceObs *o, VoiceEvent *ev) {
    int n = 0;
    // a reply was chosen: the window left the question with a selection (the label is still the question's, `t->label`)
    if (t->live && !t->replied && t->win == VW_SELECT && o->win != VW_SELECT && o->selected >= 0 && o->selected < t->options) {
        voices_emit(ev, &n, VE_REPLY, t->label, o->selected);
        t->replied = 1;
    }
    // (the count is taken while the question is up: the next message may replace it in the same look)
    if (o->win == VW_SELECT) t->options = o->options;
    if (o->win == VW_NONE || o->win == VW_HIDDEN || o->win == VW_OUT) {
        if (t->live) voices_emit(ev, &n, VE_STOP, t->label, t->page);
        t->live = 0, t->early = 0;
    } else if (o->win != VW_DEMOOUT && o->label && o->label[0]) {
        const int same = t->live && !strncmp(t->label, o->label, VOICE_LABEL - 1);
        if (!same) {
            // (started ahead: the box still shows the old message until the button's animation is over)
            if (!(t->live && t->early == 2 && !strncmp(t->old, o->label, VOICE_LABEL - 1))) voices_new_message(t, o->label, ev, &n);
        } else if (t->early == 2) {
            if (o->win == VW_TEXT || o->win == VW_IN) t->early = 0;
        } else if ((voices_pagewait(t->win) && !voices_pagewait(o->win)) || (t->win == VW_DEMOOUT)) {
            if (t->early == 1) t->early = 0;
            else t->page++, voices_play(t, ev, &n);
        }
        // start ahead of the text: the press was accepted, or a timed box is about to turn
        const int due = o->timed && o->timer <= o->lead && !o->wait_voice;
        if (t->live && !t->early && !strncmp(t->label, o->label, VOICE_LABEL - 1)) {
            if ((t->win == VW_PAGEWAIT && o->win == VW_PAGEGO) || (o->win == VW_PAGEWAIT && due)) {
                t->page++, t->early = 1;
                voices_play(t, ev, &n);
            } else if (o->next_pending && o->next && o->next[0] && ((t->win == VW_ENDWAIT && o->win == VW_ENDGO) || (o->win == VW_ENDWAIT && due))) {
                voices_copy_label(t->old, o->label);
                voices_new_message(t, o->next, ev, &n);
                t->early = 2;
            }
        }
    }
    if (o->next && o->next[0] && strncmp(t->next, o->next, VOICE_LABEL - 1)) {
        voices_copy_label(t->next, o->next);
        if (!t->live || strncmp(t->label, t->next, VOICE_LABEL - 1)) voices_emit(ev, &n, VE_PRELOAD, t->next, 0);
    }
    t->win = o->win;
    return n;
}

// May a timed box be held for its voice? Not cinematic subtitles (window type 30) or demo messages: the pictures run on their own clock.
static inline int voices_hold_safe(const char *label, int window_type) { return window_type != 30 && strncmp(label, "Demo", 4) != 0; }

#define VOICE_HOLD_MAX_MS 12000
// -> the value to write into the box's timer so it does not turn yet, or -1 to leave it
static inline int voices_hold(const VoiceObs *o, int speaking, int safe, uint64_t held_ms) {
    if (!safe || !speaking || !o->timed || held_ms > VOICE_HOLD_MAX_MS) return -1;
    if (o->win != VW_PAGEWAIT && o->win != VW_ENDWAIT) return -1;
    return o->timer <= o->lead + 1 ? o->lead + 2 : -1;
}

// ---- the pack: "SVP1", u32 count, `count` entries sorted by hash, then the clips. Little-endian. Written by sshd/tools/voices/pack.py.
// codec 0: 48 kHz mono PCM16 (tests); 1: 48 kHz mono Opus, each packet preceded by its u16 length; 2: a recipe (a line with filled-in values: VoiceRecipe).
typedef struct { uint64_t hash, offset; uint32_t bytes, samples; uint16_t codec, preskip; uint32_t flags; } VoiceEntry;
#define VOICE_STANDIN 1u   // VoiceEntry.flags: the speaker was not known, a stand-in voice (logged while playing, to fill the table)
_Static_assert(sizeof(VoiceEntry) == 32, "pack entry layout");

// The name a label's clips are made under: the label, or "<label>@<file number>" when the message files disagree about its text. `file` is the
// game's current text file (dMessage +0x5e8): as in the game, that file's text if it has the label, else the first file's that has it.
static inline void voices_name_of(char *dst, const char *label, int file) {
    const VoiceAmbiguous *use = NULL;
    for (size_t i = 0; label[0] && i < sizeof k_voice_ambiguous / sizeof *k_voice_ambiguous; i++) {
        const VoiceAmbiguous *a = &k_voice_ambiguous[i];
        if (strcmp(a->label, label)) continue;
        if (!use || a->file == file) use = a;
    }
    if (use) snprintf(dst, VOICE_LABEL, "%.*s@%u", VOICE_LABEL - 8, label, use->as);
    else voices_copy_label(dst, label);
}

// The names of the label on screen and the next one, each settled when the window first has it: another flow may move the current file while
// the box is up. A closed window forgets them (the same label may mean another file the next time).
typedef struct { char raw[VOICE_LABEL], name[VOICE_LABEL], next_raw[VOICE_LABEL], next_name[VOICE_LABEL]; } VoiceNames;
static inline void voices_names(VoiceNames *n, char *label, char *next, int file, int open) {
    if (!open) {
        memset(n, 0, sizeof *n);
        char was[VOICE_LABEL];
        voices_copy_label(was, label), voices_name_of(label, was, file);
        voices_copy_label(was, next), voices_name_of(next, was, file);
        return;
    }
    if (strncmp(n->next_raw, next, VOICE_LABEL - 1)) voices_copy_label(n->next_raw, next), voices_name_of(n->next_name, next, file);
    if (strncmp(n->raw, label, VOICE_LABEL - 1)) {
        if (!strncmp(n->next_raw, label, VOICE_LABEL - 1)) voices_copy_label(n->name, n->next_name);
        else voices_name_of(n->name, label, file);
        voices_copy_label(n->raw, label);
    }
    voices_copy_label(label, n->name), voices_copy_label(next, n->next_name);
}

// The clips of a line that names buttons, one per kind of controls: "<the key>|<word>" (sshd/tools/voices/generate.py --buttons). "" = keys, or a pad whose
// buttons are rebound: the plain clip, which says "the button". A Steam Controller's buttons are named as an Xbox pad's.
static inline const char *voices_scheme(int style, bool pad_rebound) {
    if (style == STYLE_TOUCH) return "touch";
    if (pad_rebound) return "";
    return style == STYLE_NINTENDO ? "nintendo" : style == STYLE_XBOX || style == STYLE_STEAM ? "xbox" : style == STYLE_PS ? "playstation" : "";
}

// "<label>|p<page>" for a page of a message (a sign: "<label>|p<page>|<link or zelda>"), "<label>|c<option>|<link or zelda>" for a reply
static inline uint64_t voices_key(const char *label, int reply, int index, const char *who) {
    char s[VOICE_LABEL + 32];
    if (reply) snprintf(s, sizeof s, "%s|c%d|%s", label, index, who);
    else snprintf(s, sizeof s, *who ? "%s|p%d|%s" : "%s|p%d", label, index, who);
    uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a
    for (const char *p = s; *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
    return h;
}

static inline const VoiceEntry *voices_find(const VoiceEntry *e, uint32_t count, uint64_t hash) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (e[mid].hash < hash) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && e[lo].hash == hash ? &e[lo] : NULL;
}

// ---- lines with filled-in values: the pack holds the fixed words and one clip per number word and per name, and a recipe to join them
typedef struct { char voice[16]; uint32_t count, reserved; } VoiceRecipe;                  // followed by `count` steps
typedef struct { uint8_t type, arg, digits, pad[5]; uint64_t hash; } VoiceStep;             // type 0: the clip `hash`; 1: number argument `arg`; 2: name argument `arg`
_Static_assert(sizeof(VoiceRecipe) == 24 && sizeof(VoiceStep) == 16, "recipe layout");
typedef struct { int32_t number[10]; char name[8][VOICE_LABEL]; } VoiceValues;              // what the message's tag processor holds
#define VOICE_MAX_PARTS 24

// "<kind>|<voice>|<word>": kind "num" or "name"
static inline uint64_t voices_part_key(const char *kind, const char *voice, const char *word) {
    char s[128];
    snprintf(s, sizeof s, "%s|%.15s|%s", kind, voice, word);
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *p = s; *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
    return h;
}

// A number as clip words: 0..99 whole, "h1".."h9" hundreds, "thousand"; `digits` 2 makes 0..9 "o0".."o9" ("oh five", for times). -1: out of range
static inline int voices_number_words(int32_t n, int digits, char out[][12], int max) {
    if (n < 0 || n > 999999) return -1;
    int k = 0;
    if (n >= 1000) {
        k = voices_number_words(n / 1000, 0, out, max);
        if (k < 0 || k >= max) return -1;
        snprintf(out[k++], 12, "thousand");
        n %= 1000;
        if (!n) return k;
        digits = 0;
    }
    if (n >= 100) {
        if (k >= max) return -1;
        snprintf(out[k++], 12, "h%d", (int)(n / 100));
        n %= 100;
        if (!n) return k;
        digits = 0;
    }
    if (k >= max) return -1;
    if (digits >= 2 && n < 10) snprintf(out[k++], 12, "o%d", (int)n);
    else snprintf(out[k++], 12, "%d", (int)n);
    return k;
}

// A name as the game holds it (UTF-16 with control tags) -> the words used in its key: lower case, single spaces
static inline void voices_name(const uint16_t *src, int units, char *dst) {
    int k = 0;
    for (int i = 0; i < units && src[i] && k < VOICE_LABEL - 1; i++) {
        uint16_t c = src[i];
        if (c == 0x0e) { if (i + 3 >= units) break; i += 3 + src[i + 3] / 2; continue; }  // 0x0E group tag bytes args
        if (c == 0x0f) { i += 2; continue; }                                              // 0x0F group tag
        if (c == '\n' || c == '\t') c = ' ';
        if (c < 0x20 || c > 0x7e || (c == ' ' && (!k || dst[k - 1] == ' '))) continue;
        dst[k++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

// -> the clip hashes of a recipe with the values filled in; -1: not a usable recipe or a value nothing can say
static inline int voices_expand(const uint8_t *data, uint32_t bytes, const VoiceValues *v, uint64_t *out, int max) {
    VoiceRecipe r;
    if (bytes < sizeof r) return -1;
    memcpy(&r, data, sizeof r);
    if (r.count > VOICE_MAX_PARTS || bytes < sizeof r + r.count * sizeof(VoiceStep)) return -1;
    r.voice[15] = 0;
    int n = 0;
    for (uint32_t i = 0; i < r.count; i++) {
        VoiceStep s;
        memcpy(&s, data + sizeof r + i * sizeof s, sizeof s);
        if (s.type == 0) {
            if (n >= max) return -1;
            out[n++] = s.hash;
        } else if (s.type == 1 && s.arg < 10) {
            char words[8][12];
            const int k = voices_number_words(v->number[s.arg], s.digits, words, 8);
            if (k < 0 || n + k > max) return -1;
            for (int w = 0; w < k; w++) out[n++] = voices_part_key("num", r.voice, words[w]);
        } else if (s.type == 2 && s.arg < 8 && v->name[s.arg][0]) {
            if (n >= max) return -1;
            out[n++] = voices_part_key("name", r.voice, v->name[s.arg]);
        } else {
            return -1;
        }
    }
    return n;
}

// ---- 48 kHz clips to the rate the game mixes at (32000): an 8-tap windowed sinc. The clips hold nothing above 12 kHz, so nothing can fold back.
#define VOICE_TAPS 8
#define VOICE_OUT_MAX 5776   // a whole Opus packet (120 ms) at 48 kHz and a little
#define VOICE_PHASES 64
static inline const float *voices_kernel(uint32_t phase16) {
    static float k[VOICE_PHASES][VOICE_TAPS];
    static int made;
    if (!made) {
        for (int p = 0; p < VOICE_PHASES; p++) {
            float sum = 0;
            for (int t = 0; t < VOICE_TAPS; t++) {
                const float x = (float)(t - (VOICE_TAPS / 2 - 1)) - (float)p / VOICE_PHASES, pi = 3.14159265f;
                const float w = 0.5f + 0.5f * cosf(pi * x / (VOICE_TAPS / 2 + 0.01f));
                k[p][t] = (fabsf(x) < 1e-6f ? 1.0f : sinf(pi * x) / (pi * x)) * w;
                sum += k[p][t];
            }
            for (int t = 0; t < VOICE_TAPS; t++) k[p][t] /= sum;
        }
        made = 1;
    }
    return k[(phase16 & 0xffff) * VOICE_PHASES >> 16];
}
// -> samples written. `hist` and `phase` carry over from call to call (both 0 at the start of a clip).
static inline uint32_t voices_resample(int16_t hist[VOICE_TAPS], uint32_t *phase, const int16_t *in, uint32_t n, uint32_t rate, int16_t *out, uint32_t max) {
    if (rate == 48000) { memcpy(out, in, (size_t)n * 2); return n; }
    const uint32_t step = (uint32_t)((48000ull << 16) / rate);
    uint32_t at = *phase, made = 0;
    for (uint32_t i = 0; i < n; i++) {
        memmove(hist, hist + 1, (VOICE_TAPS - 1) * sizeof *hist);
        hist[VOICE_TAPS - 1] = in[i];
        for (; at < 0x10000; at += step) {
            const float *k = voices_kernel(at);
            float v = 0;
            for (int t = 0; t < VOICE_TAPS; t++) v += k[t] * hist[t];
            if (made < max) out[made++] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lrintf(v));
        }
        at -= 0x10000;
    }
    *phase = at;
    return made;
}

// Adds mono samples into interleaved stereo with a gain that moves to `target` by `step` per frame (a quick start, a soft stop)
static inline float voices_mix_mono(float *stereo, const int16_t *mono, uint32_t frames, float gain, float target, float up, float down) {
    for (uint32_t i = 0; i < frames; i++) {
        if (gain < target) gain = gain + up > target ? target : gain + up;
        else if (gain > target) gain = gain - down < target ? target : gain - down;
        const float v = (float)mono[i] * (1.0f / 32768.0f) * gain;
        stereo[2 * i] += v, stereo[2 * i + 1] += v;
    }
    return gain;
}
