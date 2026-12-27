// Voice acting: the game's messages are spoken from clips made ahead of time on the PC (sshd/docs/voices.md). Silent until clips are installed; switch: Settings > Sound > Voice acting,
// or LARECOMP_SSHD_VOICES=1 / 0. LARECOMP_SSHD_VOICES=2 also logs the number arguments of the message (to find them for variable lines).
//
// The audio thread looks at the message window every block (~5 ms) - nothing in the game is hooked: the function that loads a message is called directly by
// the recompiled code, so hle_override cannot see it. Clips are read from voices/voices0.svp .. voices7.svp (LARECOMP_SSHD_VOICES_DIR) by a loader thread,
// started the first time the voices are on, and decoded here block by block.
//
// Early starts: a clip begins when the button press is accepted (the text follows the button's animation), or LARECOMP_SSHD_VOICES_LEAD_MS (100) before a
// timed box turns. A timed talk box whose clip is still running is held by writing its timer (never cinematic subtitles). The timer counts the game's own
// steps: each pass takes the byte at main+0x181bd40 off it (main+0xbe181c); a count is 1/30 s (sshd/docs/voices.md). It is also measured
// here and logged as a check.
//
// Window fields (Switch 1.0.0, main offsets; read from the code of exefs/main, not yet checked in a running game):
//   M = *(main+0x192e040) (dMessage); M+0x5e8 the current text file (which of the files that share a label is shown)
//   W = *(main+0x183ca18); W+0x58 state; W+0xb34 next label, W+0xb74 label on screen (64 bytes); W+0xc18 chosen reply;
//   W+0xbf8 another message follows, W+0xbf9 this box turns by itself
//   T = *(W+0xa90) (tag processor); T+0x840 the turn timer, T+0x8ac number arguments, T+0x9f8 name arguments (8 x 64 UTF-16), T+0x920 speaker,
//   T+0x924 window type, T+0x926 number of replies.
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifndef VOICES_TEST  // (sshd/tests/voices_test.c provides these itself and runs this file against a fake window)
#include <SDL3/SDL.h>

#include "../coop/coop_scenes.h"
#include "../coop/coop_sshd.h"
#include "../input_bind.h"
#include "../rt.h"
#include "../settings.h"
#endif
#include <errno.h>
#include "voices.h"
#include "voices_core.h"
#ifdef SSHD_HAVE_OPUS
#include <opus/opus.h>
#endif

#define MSG_WINDOW_PTR (MAIN_BASE + 0x183ca18ull)
#define MSG_MANAGER_PTR (MAIN_BASE + 0x192e040ull)
#define EV_VOICE_REPLY 150      // co-op event: {char label[64]; u8 option; u8 zelda}
#define DUCK_LEVEL 0.2f
#define DUCK_NPC_VOICE 15       // SoundPlayer PL_SE_NPC_VOICE: the grunts
#define DUCK_LINK_VOICE 6       // PL_SE_LINK_VOICE
#define PACKS 8
#define SLOTS 6
#define LATE_MS 500             // a clip that is not loaded this long after its text appeared is not started
#define RUN_ON_MS 2500          // how long a cutscene line may go on after its box closed
#ifndef VOICES_LOADED
#define VOICES_LOADED(hash) ((void)0)  // (the test counts loads)
#endif
#define FADE_IN (1.0f / 240)    // 5 ms
#define FADE_OUT (1.0f / 5760)  // 120 ms: a line that is replaced or closed

typedef struct { uint32_t at, bytes, samples; uint16_t codec, preskip; } Seg;  // one clip inside a slot's data
typedef struct {
    uint64_t hash, values_hash, stamp;
    int state, parts, recipe;
    uint32_t flags;
    uint8_t *data;
    Seg seg[VOICE_MAX_PARTS];
    VoiceValues values;
} Slot;
enum { S_EMPTY, S_WANTED, S_LOADING, S_READY, S_MISSING };
typedef struct {
    int slot;                   // -1: silent
    int part;                   // which clip of the slot
    char label[VOICE_LABEL];
    int page;
    uint32_t pos, skip, left;   // byte position in the clip; 48 kHz samples to drop (Opus preskip); 48 kHz samples still to come
    int16_t hist[VOICE_TAPS];   // the last input samples, for the change of rate
    uint32_t phase;             // position of the next output sample behind hist, in 1/65536 of an input sample
    uint64_t asked_ms, begun_ms, until_ms;  // until_ms: the box is gone, the line may still run to here
    int own_clock;                          // said on a box that turns by itself and is never held
    int waited;                             // held back until the reply was over
    int16_t pcm[VOICE_OUT_MAX]; // at the game's rate
    uint32_t have, used;
    float gain, target;
#ifdef SSHD_HAVE_OPUS
    OpusDecoder *dec;
#endif
} Chan;
enum { CH_LINE, CH_REPLY, CH_TAIL, CHANNELS };  // TAIL: the line being replaced, fading out

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static Slot g_slot[SLOTS];
static Chan g_ch[CHANNELS] = {{.slot = -1}, {.slot = -1}, {.slot = -1}};
static struct { FILE *f; VoiceEntry *e; uint32_t n; } g_pack[PACKS];  // loader thread only
static VoiceTrack g_track;
static _Atomic int g_duck;                   // bit 0: a line is speaking, bit 1: a reply
bool voices_speaking(void) { return atomic_load_explicit(&g_duck, memory_order_relaxed) != 0; }
static uint64_t g_stamp, g_shown_ms;
static uint32_t g_rate_out = 48000;          // what the game mixes at (Skyward Sword HD: 32000)
static struct { char label[VOICE_LABEL]; int option, zelda, set; } g_rx;  // under g_lock

static int voices_env(void) {
    static int v = -2;
    if (v == -2) { const char *e = getenv("LARECOMP_SSHD_VOICES"); v = e ? atoi(e) : -1; }
    return v;
}
static bool voices_on(void) { const int e = voices_env(); return e < 0 ? g_settings.voices : e != 0; }

static int g_packs_open;   // under g_lock: the loader is through with open_packs, the tables no longer change

// ---- the loader thread
static void open_packs(void) {
    const char *dir = getenv("LARECOMP_SSHD_VOICES_DIR");
    uint32_t total = 0;
    for (int i = 0; i < PACKS; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/voices%d.svp", dir ? dir : "voices", i);
        FILE *f = fopen(path, "rb");
        if (!f) {
            if (errno != ENOENT) LOG("[voices] %s: %s\n", path, strerror(errno));   // (a folder made over USB is closed to the app until it is opened up)
            continue;
        }
        char magic[4];
        uint32_t n = 0;
        VoiceEntry *e = NULL;
        if (fread(magic, 1, 4, f) == 4 && !memcmp(magic, "SVP1", 4) && fread(&n, 4, 1, f) == 1 && n && n < 100000 && (e = malloc((size_t)n * sizeof *e)) &&
            fread(e, sizeof *e, n, f) == n) {
            g_pack[i].f = f, g_pack[i].e = e, g_pack[i].n = n, total += n;
        } else {
            LOG("[voices] %s: not a voice pack\n", path);
            free(e);
            fclose(f);
        }
    }
    LOG("[voices] %u clips in the packs\n", total);
}

static const VoiceEntry *lookup(uint64_t hash, FILE **f) {
    for (int i = 0; i < PACKS; i++) {
        const VoiceEntry *e = g_pack[i].f ? voices_find(g_pack[i].e, g_pack[i].n, hash) : NULL;
        if (e) { *f = g_pack[i].f; return e; }
    }
    return NULL;
}

// Reads one clip behind what `data` holds; 0 = no such clip
static int append(uint64_t hash, uint8_t **data, uint32_t *bytes, Seg *seg) {
    FILE *f;
    const VoiceEntry *e = lookup(hash, &f);
    if (!e || !e->bytes || e->bytes > 4u << 20 || e->codec > 1) return 0;
    uint8_t *d = realloc(*data, (size_t)*bytes + e->bytes);
    if (!d) return 0;
    *data = d;
    if (fseek(f, (long)e->offset, SEEK_SET) || fread(d + *bytes, 1, e->bytes, f) != e->bytes) return 0;
    *seg = (Seg){*bytes, e->bytes, e->samples, e->codec, e->preskip};
    *bytes += e->bytes;
    return 1;
}

static void *loader(void *arg) {
    (void)arg;
    open_packs();
    pthread_mutex_lock(&g_lock);
    g_packs_open = 1;
    for (;;) {
        int s = -1;
        for (int i = 0; i < SLOTS; i++)
            if (g_slot[i].state == S_WANTED && (s < 0 || g_slot[i].stamp > g_slot[s].stamp)) s = i;  // newest first: it is the one on screen
        if (s < 0) { pthread_cond_wait(&g_wake, &g_lock); continue; }
        const uint64_t hash = g_slot[s].hash;
        const VoiceValues values = g_slot[s].values;
        g_slot[s].state = S_LOADING;
        VOICES_LOADED(hash);
        uint8_t *old = g_slot[s].data;
        g_slot[s].data = NULL;
        pthread_mutex_unlock(&g_lock);
        free(old);
        uint8_t *data = NULL;
        uint32_t bytes = 0, flags = 0;
        int parts = 0, recipe = 0;
        Seg seg[VOICE_MAX_PARTS];
        FILE *f;
        const VoiceEntry *e = lookup(hash, &f);
        if (e) flags = e->flags;
        if (e && e->codec == 2) {
            uint8_t r[sizeof(VoiceRecipe) + VOICE_MAX_PARTS * sizeof(VoiceStep)];
            uint64_t list[VOICE_MAX_PARTS];
            recipe = 1;
            const int n = e->bytes <= sizeof r && !fseek(f, (long)e->offset, SEEK_SET) && fread(r, 1, e->bytes, f) == e->bytes
                              ? voices_expand(r, e->bytes, &values, list, VOICE_MAX_PARTS)
                              : -1;
            for (int i = 0; i < n; i++, parts++)
                if (!append(list[i], &data, &bytes, &seg[parts])) {  // (never half a sentence)
                    LOG("[voices] a part of a spliced line is not in the packs (part %d of %d)\n", i + 1, n);
                    parts = 0;
                    break;
                }
        } else if (e) {
            parts = append(hash, &data, &bytes, &seg[0]);
        }
        if (!parts) free(data), data = NULL;
        pthread_mutex_lock(&g_lock);
        g_slot[s].data = data, g_slot[s].parts = parts, g_slot[s].recipe = recipe, g_slot[s].flags = flags;
        memcpy(g_slot[s].seg, seg, (size_t)parts * sizeof *seg);
        g_slot[s].state = parts ? S_READY : S_MISSING;
    }
}

// ---- audio thread (all of the below holds g_lock)
static bool slot_in_use(int s) { return g_ch[CH_LINE].slot == s || g_ch[CH_REPLY].slot == s || g_ch[CH_TAIL].slot == s; }

// The whole guest window is readable (Linux, Android, macOS map all of it; on Windows an untouched page is committed by the fault handler), so
// a wrong pointer inside it reads as junk, not a crash: the range test is enough, as in the co-op code. The margin covers the fields read behind it.
static bool guest_ok(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI - 0x10000 && !(p & 7); }
static uint64_t peek64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }

static void read_text(char *dst, uint64_t at, int size) {
    const volatile char *s = (const volatile char *)(uintptr_t)at;
    int i = 0;
    for (; i < size - 1; i++) {
        const char c = s[i];
        if (!c) break;
        if (c < 0x20 || c > 0x7e) { i = 0; break; }  // (not a text)
        dst[i] = c;
    }
    dst[i] = 0;
}

static uint64_t values_hash(const VoiceValues *v) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const uint8_t *p = (const uint8_t *)v, *end = p + sizeof *v; p < end; p++) h = (h ^ *p) * 0x100000001b3ull;
    return h;
}
static int g_file = -1;        // the game's current message file at this look
static VoiceValues g_values;   // the message's arguments at this look
static uint64_t g_values_hash;

// Only a spliced line depends on the argument values: an ordinary clip is the same whatever they are
static bool stale(const Slot *s) { return s->recipe && s->values_hash != g_values_hash; }

// The slot holding this clip, asking the loader for it when there is none
static int want(uint64_t hash) {
    int victim = -1;
    for (int i = 0; i < SLOTS; i++) {
        Slot *s = &g_slot[i];
        if (s->state == S_EMPTY || s->hash != hash) continue;
        if (s->state == S_WANTED) s->values = g_values, s->values_hash = g_values_hash;  // (not read yet: take the newest)
        else if (s->state != S_LOADING && stale(s)) continue;  // (one still loading is judged when it is ready: play_channel)
        s->stamp = ++g_stamp;
        return i;
    }
    for (int i = 0; i < SLOTS; i++)
        if (g_slot[i].state != S_LOADING && !slot_in_use(i) && (victim < 0 || g_slot[i].stamp < g_slot[victim].stamp)) victim = i;
    if (victim < 0) return -1;
    g_slot[victim].hash = hash, g_slot[victim].values_hash = g_values_hash, g_slot[victim].values = g_values, g_slot[victim].recipe = 0;
    g_slot[victim].state = S_WANTED, g_slot[victim].stamp = ++g_stamp;
    pthread_cond_signal(&g_wake);
    return victim;
}

// A line does not start under a reply (own or the partner's): it begins REPLY_GAP_MS after it. Lines on the pictures' clock (cutscenes) never wait,
// they would lose their sync; neither does anything when there is no reply.
#define REPLY_GAP_MS 150
#define REPLY_WAIT_MS 6000
#define RESTART_MS 1500          // the partner's reply finds my line this young: the line starts again after it
static uint64_t g_reply_over_ms;  // when the last reply's clip ran out
static bool line_waits(const Chan *ch) {
    const uint64_t now = SDL_GetTicks();
    if (ch->own_clock || !strncmp(ch->label, "Demo", 4) || now - ch->asked_ms > REPLY_WAIT_MS) return false;
    return (g_ch[CH_REPLY].slot >= 0 && g_ch[CH_REPLY].target > 0) || (g_reply_over_ms && now - g_reply_over_ms < REPLY_GAP_MS);
}

static void start(int c, const char *label, int page, uint64_t hash) {
    Chan *ch = &g_ch[c];
    const int slot = want(hash);
    // a line on the pictures' clock is not cut for a page that has no voice (the page was preloaded, so that is known by now)
    if (c == CH_LINE && ch->own_clock && ch->slot >= 0 && ch->target > 0 && slot >= 0 && g_slot[slot].state == S_MISSING) {
        LOG("[voices] %s page %d has no clip: %s runs on\n", label, page, ch->label);
        return;
    }
    if (ch->slot >= 0 && ch->gain > 0) {  // let what is playing fade on the tail channel
        const Chan t = g_ch[CH_TAIL];
        g_ch[CH_TAIL] = *ch;
        g_ch[CH_TAIL].target = 0;
        *ch = t;                          // (keeps a decoder on each)
    }
    ch->slot = slot, ch->own_clock = 0, ch->until_ms = 0;
    voices_copy_label(ch->label, label);
    ch->page = page, ch->part = -1;
    ch->pos = 0, ch->have = ch->used = 0, ch->gain = 0, ch->target = 1, ch->skip = 0, ch->left = 0, ch->asked_ms = SDL_GetTicks(), ch->begun_ms = 0, ch->waited = 0;
}

// What the table of speakers is missing: the message, the event it belongs to and the actor who owns it
static void note_speaker(const char *why, const Chan *ch) {
    char event[32] = "";
    unsigned profile = 0;
    const uint64_t em = peek64(MAIN_BASE + 0x182ded8ull);
    if (guest_ok(em)) {
        read_text(event, em + 0xf0, sizeof event);
        const uint64_t owner = peek64(em + 0xb0);
        if (guest_ok(owner)) profile = *(volatile uint16_t *)(uintptr_t)(owner + 0x10);
    }
    LOG("[voices] %s: %s page %d (event \"%s\", actor profile %u)\n", why, ch->label, ch->page, event, profile);
}

static bool next_part(Chan *ch, const Slot *s) {
    if (++ch->part >= s->parts) return false;
    ch->pos = 0, ch->have = ch->used = 0, ch->skip = s->seg[ch->part].preskip, ch->left = s->seg[ch->part].samples;
    memset(ch->hist, 0, sizeof ch->hist), ch->phase = 0;
#ifdef SSHD_HAVE_OPUS
    if (ch->dec) opus_decoder_ctl(ch->dec, OPUS_RESET_STATE);
#endif
    return true;
}

// The next samples of a channel, at the game's rate; false at the end of the clip
static bool refill(Chan *ch, const Slot *s) {
    static int16_t in[5760];   // (audio thread only)
    const Seg *g = &s->seg[ch->part];
    const uint8_t *data = s->data + g->at;
    uint32_t n = 0;
    ch->used = 0, ch->have = 0;
    if (!ch->left) return false;
    if (g->codec == 0) {
        n = (g->bytes - ch->pos) / 2;
        if (n > 960) n = 960;
        memcpy(in, data + ch->pos, (size_t)n * 2);
        ch->pos += n * 2;
    }
#ifdef SSHD_HAVE_OPUS
    else if (g->codec == 1 && ch->pos + 2 <= g->bytes) {
        const uint32_t len = data[ch->pos] | data[ch->pos + 1] << 8;
        if (!ch->dec) { int err; ch->dec = opus_decoder_create(48000, 1, &err); }
        if (!ch->dec || !len || ch->pos + 2 + len > g->bytes) return false;
        const int got = opus_decode(ch->dec, data + ch->pos + 2, (opus_int32)len, in, 5760, 0);
        ch->pos += 2 + len;
        if (got <= 0) return false;
        n = (uint32_t)got;
    }
#endif
    if (!n) return false;
    const uint32_t drop = ch->skip < n ? ch->skip : n;
    ch->skip -= drop, n -= drop;
    if (n > ch->left) n = ch->left;
    ch->left -= n;
    ch->have = voices_resample(ch->hist, &ch->phase, in + drop, n, g_rate_out, ch->pcm, VOICE_OUT_MAX);
    return true;
}

static void play_channel(int c, float *stereo, uint32_t frames, float volume) {
    Chan *ch = &g_ch[c];
    if (ch->slot < 0) return;
    const Slot *s = &g_slot[ch->slot];
    // loaded with other values than the message now has (it was preloaded, or still loading when asked for): read it again
    if (ch->part < 0 && ch->target > 0 && (s->state == S_READY || s->state == S_MISSING) && stale(s)) {
        ch->slot = want(s->hash);
        return;
    }
    if (s->state == S_MISSING) {
        if (c == CH_LINE) note_speaker("no clip", ch);
        ch->slot = -1;
        return;
    }
    if (s->state != S_READY) {
        if (SDL_GetTicks() - ch->asked_ms > LATE_MS || ch->target == 0) ch->slot = -1;
        return;
    }
    if (ch->part < 0) {
        if (c == CH_LINE) {
            if (ch->target == 0) { ch->slot = -1; return; }  // dropped before it began: the page was turned or the box closed
            if (line_waits(ch)) { ch->waited = 1; return; }
            if (ch->waited) LOG("[voices] %s page %d waited %llu ms for the reply\n", ch->label, ch->page, (unsigned long long)(SDL_GetTicks() - ch->asked_ms));
        }
        if (c == CH_LINE && (s->flags & VOICE_STANDIN)) note_speaker("stand-in voice", ch);
        if (!next_part(ch, s)) { ch->slot = -1; return; }
        ch->begun_ms = SDL_GetTicks();
    }
    while (frames) {
        if (ch->used == ch->have) {
            if (!refill(ch, s) && !next_part(ch, s)) {
                if (c == CH_REPLY) g_reply_over_ms = SDL_GetTicks();
                ch->slot = -1;
                return;
            }
            continue;
        }
        uint32_t n = ch->have - ch->used;
        if (n > frames) n = frames;
        ch->gain = voices_mix_mono(stereo, ch->pcm + ch->used, n, ch->gain, ch->target * volume, FADE_IN * 48000 / (float)g_rate_out, FADE_OUT * 48000 / (float)g_rate_out);
        ch->used += n, stereo += 2 * n, frames -= n;
        if (ch->target == 0 && ch->gain <= 0) { ch->slot = -1; return; }
    }
}

static bool playing_as_zelda(void) {
    CoopSshdView v;
    // SSHD_ROLE_ZELDA (sshd/coop/sshd_proto.h). In a session: how the partner sees me; playing alone: the setting (as zelda_skin.c does it)
    return (coop_sshd_view(&v) ? v.my_look : g_settings.player_look) == 1;
}

#ifndef VOICES_TEST
extern int prompts_style_now(void);   // runtime/nvn/texpatch.c: the controls the button pictures name
#endif

// The clip of `who` for a page: the one that names the buttons of the controls in use when the packs have it, else the plain one
static uint64_t scheme_key(const char *label, int page, const char *who, const char *scheme) {
    if (g_packs_open && *scheme) {
        char both[32];
        snprintf(both, sizeof both, "%s%s%s", who, *who ? "|" : "", scheme);
        const uint64_t k = voices_key(label, 0, page, both);
        FILE *f;
        if (lookup(k, &f)) return k;
    }
    return voices_key(label, 0, page, who);
}

// The clip of a page. A sign has one in Link's voice and one in Zelda's: the one who went to read it reads it aloud, also when both of us look at it
static uint64_t line_key(const char *label, int page) {
    const char *scheme = voices_scheme(prompts_style_now(), !bind_is_default(BIND_DEV_PAD));
    if (g_packs_open) {
        const bool zelda = coop_scenes_led_by_partner() ? coop_sshd_partner_look() == 1 : playing_as_zelda();
        const uint64_t read = scheme_key(label, page, zelda ? "zelda" : "link", scheme);
        FILE *f;
        if (lookup(read, &f)) return read;
    }
    return scheme_key(label, page, "", scheme);
}

static void send_reply(const char *label, int option, bool zelda) {
    uint8_t msg[VOICE_LABEL + 2] = {0};
    voices_copy_label((char *)msg, label);
    msg[VOICE_LABEL] = (uint8_t)option, msg[VOICE_LABEL + 1] = zelda;
    coop_sshd_send_event(EV_VOICE_REPLY, msg, (int)sizeof msg);
}

void voices_rx_reply(const void *data, int len) {
    if (len != VOICE_LABEL + 2 || !voices_on()) return;
    const uint8_t *m = data;
    pthread_mutex_lock(&g_lock);
    voices_copy_label(g_rx.label, (const char *)m);
    g_rx.option = m[VOICE_LABEL], g_rx.zelda = m[VOICE_LABEL + 1], g_rx.set = 1;
    pthread_mutex_unlock(&g_lock);
}

// How long each page stayed up (sshd/tools/voices/generate.py --times fits cutscene lines into it)
static char g_shown[VOICE_LABEL];
static int g_shown_page;
static void shown_done(uint64_t now) {
    if (g_shown_ms) LOG("[voices] %s page %d up %llu ms\n", g_shown, g_shown_page, (unsigned long long)(now - g_shown_ms));
}

// The partner's reply has come. Mostly my window has not moved yet; but theirs may have been told late (their game stalls), and mine is a line further.
static void partner_reply(void) {
    Chan *l = &g_ch[CH_LINE];
    if (l->slot >= 0 && l->target > 0 && !l->own_clock) {
        if (g_track.live && !g_track.replied && !strncmp(g_track.label, g_rx.label, VOICE_LABEL - 1)) {
            l->target = 0;  // still the question: it has been answered
        } else if (l->part >= 0 && SDL_GetTicks() - l->begun_ms < RESTART_MS) {
            char again[VOICE_LABEL];
            voices_copy_label(again, l->label);
            LOG("[voices] %s page %d starts again after the partner's reply\n", again, l->page);
            start(CH_LINE, again, l->page, g_slot[l->slot].hash);
        } else if (l->part >= 0) {  // well into the line: an answer heard after what it led to is no use, and it is not said over the line
            LOG("[voices] %s reply %d from the partner came too late, not said\n", g_rx.label, g_rx.option);
            return;
        }
    }
    start(CH_REPLY, g_rx.label, g_rx.option, voices_key(g_rx.label, 1, g_rx.option, g_rx.zelda ? "zelda" : "link"));
}

// A door plate (window 22) opens by itself whenever one stands before the door and looks at it (the AutoMes actor, main+0xe3ee70: within its radius,
// in front of it, facing it within 45 degrees; no button): it is read out once per visit of a stage.
static struct { char stage[8]; uint64_t said[64]; int n, quiet; } g_plates;
static bool plate_said(const char *label, int page, int window_type) {
    if (window_type != 22 || (strncmp(label, "KAN_", 4) && strncmp(label, "DS_5", 4))) return false;
    if (page) return g_plates.quiet;
    const uint64_t h = voices_key(label, 0, 0, "");
    g_plates.quiet = 0;
    for (int i = 0; i < g_plates.n && i < 64; i++) g_plates.quiet |= g_plates.said[i] == h;
    if (!g_plates.quiet) g_plates.said[g_plates.n++ % 64] = h;
    return g_plates.quiet;
}
static void plates_stage(void) {
    char stage[8] = "";
    int8_t room, layer;
    if (coop_sshd_live_stage(stage, &room, &layer) && memcmp(stage, g_plates.stage, 8)) memcpy(g_plates.stage, stage, 8), g_plates.n = 0;
}

static void events(const VoiceEvent *ev, int n, uint64_t tag) {
    for (int i = 0; i < n; i++) {
        const VoiceEvent *e = &ev[i];
        const uint64_t now = SDL_GetTicks();
        switch (e->kind) {
        case VE_PRELOAD:
            want(line_key(e->label, e->index));
            break;
        case VE_PLAY:
            // (the time the previous page stayed up: what a cutscene's voice clips have to fit into)
            shown_done(now);
            g_shown_ms = now, g_shown_page = e->index;
            voices_copy_label(g_shown, e->label);
            LOG("[voices] %s page %d (window %u, speaker %u, file %d)\n", e->label, e->index, tag ? *(volatile uint8_t *)(uintptr_t)(tag + 0x924) : 0,
                tag ? *(volatile uint32_t *)(uintptr_t)(tag + 0x920) : 0, g_file);
            if (voices_env() >= 2 && tag) {
                char words[200];
                int at = 0;
                for (uint32_t o = 0x8a8; o < 0x8e0; o += 4) at += snprintf(words + at, sizeof words - at, " %x", *(volatile uint32_t *)(uintptr_t)(tag + o));
                LOG("[voices] tag words 8a8..:%s\n", words);
            }
            if (plate_said(e->label, e->index, tag ? *(volatile uint8_t *)(uintptr_t)(tag + 0x924) : 0)) { g_ch[CH_LINE].target = 0; break; }
            start(CH_LINE, e->label, e->index, line_key(e->label, e->index));
            break;
        case VE_REPLY: {
            // in a talk we are both in, the partner's choice is made again in my window: their game has said it to both of us, in their voice
            if (coop_scenes_choice_is_partners()) { LOG("[voices] %s reply %d is the partner's\n", e->label, e->index); break; }
            const bool zelda = playing_as_zelda();
            LOG("[voices] %s reply %d (%s)\n", e->label, e->index, zelda ? "Zelda" : "Link");
            if (!g_ch[CH_LINE].own_clock) g_ch[CH_LINE].target = 0;  // (the question, if it is still being said)
            start(CH_REPLY, e->label, e->index, voices_key(e->label, 1, e->index, zelda ? "zelda" : "link"));
            send_reply(e->label, e->index, zelda);
            break;
        }
        case VE_STOP:
            shown_done(now);
            g_shown_ms = 0;
            // (the reply is short and may finish after its box; so may a line on the pictures' clock, for a moment)
            if (g_ch[CH_LINE].own_clock) g_ch[CH_LINE].until_ms = now + RUN_ON_MS;
            else g_ch[CH_LINE].target = 0;
            break;
        }
    }
}

// How long one count of the box timer is, measured while it runs
static float g_tick_ms = 1000.0f / 30;
static struct { int timer; uint64_t ms; int told; } g_rate = {-1, 0, 0};
static void measure(int timed, int timer) {
    const uint64_t now = SDL_GetTicks();
    if (!timed || timer < 0 || g_rate.timer < 0 || timer > g_rate.timer) { g_rate.timer = timed ? timer : -1, g_rate.ms = now; return; }
    if (g_rate.timer - timer < 15) return;
    const float ms = (float)(now - g_rate.ms) / (float)(g_rate.timer - timer);
    if (ms > 3 && ms < 100) {
        g_tick_ms = ms;
        if (!g_rate.told) LOG("[voices] box timer: %.1f ms a count (step byte %u)\n", ms, *(volatile uint8_t *)(uintptr_t)(MAIN_BASE + 0x181bd40ull)), g_rate.told = 1;
    }
    g_rate.timer = timer, g_rate.ms = now;
}
static int lead_ms(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_SSHD_VOICES_LEAD_MS"); v = e ? atoi(e) : 100; if (v < 0 || v > 1000) v = 100; }
    return v;
}

static void look_at_window(void) {
    static uint64_t held_since;
    VoiceObs o = {.win = VW_NONE, .label = "", .next = "", .selected = -1};
    char label[VOICE_LABEL] = "", next[VOICE_LABEL] = "";
    uint64_t tag = 0;
    int window_type = 0;
    const uint64_t w = peek64(MSG_WINDOW_PTR);
    memset(&g_values, 0, sizeof g_values);
    if (guest_ok(w)) {
        o.win = voices_win_class((uint32_t)(peek64(w + 0x58) - MAIN_BASE));
        read_text(next, w + 0xb34, VOICE_LABEL);
        read_text(label, w + 0xb74, VOICE_LABEL);
        static VoiceNames names;
        const uint64_t m = peek64(MSG_MANAGER_PTR);
        g_file = guest_ok(m) ? *(volatile int32_t *)(uintptr_t)(m + 0x5e8) : -1;
        voices_names(&names, label, next, g_file, o.win != VW_NONE && o.win != VW_HIDDEN && o.win != VW_OUT);
        o.label = label, o.next = next;
        o.selected = *(volatile int32_t *)(uintptr_t)(w + 0xc18);
        o.next_pending = *(volatile uint8_t *)(uintptr_t)(w + 0xbf8) != 0;
        o.timed = *(volatile uint8_t *)(uintptr_t)(w + 0xbf9) != 0;
        const uint64_t t = peek64(w + 0xa90);
        if (guest_ok(t)) {
            tag = t, o.options = *(volatile uint8_t *)(uintptr_t)(t + 0x926);
            o.timer = *(volatile int32_t *)(uintptr_t)(t + 0x840);
            window_type = *(volatile uint8_t *)(uintptr_t)(t + 0x924);
            for (int i = 0; i < 10; i++) g_values.number[i] = *(volatile int32_t *)(uintptr_t)(t + 0x8ac + 4 * i);
            for (int i = 0; i < 8; i++) voices_name((const uint16_t *)(uintptr_t)(t + 0x9f8 + 128 * i), 64, g_values.name[i]);
        }
        if (o.options > 4) o.options = 0;
        if (!tag || o.timer < 0) o.timed = 0;
    }
    g_values_hash = values_hash(&g_values);
    plates_stage();
    measure(o.timed, o.timer);
    o.lead = (int)((float)lead_ms() / g_tick_ms + 0.5f);
    if (o.lead < 2) o.lead = 2;

    // a timed box whose line is still being said: hold it if that is safe here, else the next clip takes over with a fade
    const int line = g_ch[CH_LINE].slot;
    const int speaking = line >= 0 && g_ch[CH_LINE].target > 0 && g_slot[line].state != S_MISSING;
    const int safe = voices_hold_safe(label, window_type);
    const uint64_t held = held_since ? SDL_GetTicks() - held_since : 0;
    const int hold = voices_hold(&o, speaking && !g_track.early, safe, held);
    o.wait_voice = speaking && safe && o.timed && held <= VOICE_HOLD_MAX_MS;
    if (hold >= 0) {
        if (!held_since) held_since = SDL_GetTicks(), LOG("[voices] holding %s for its voice\n", label);
        *(volatile int32_t *)(uintptr_t)(tag + 0x840) = hold;
        o.timer = hold;
    } else if (!speaking || !o.timed) {
        if (held_since) LOG("[voices] held for %llu ms\n", (unsigned long long)held);
        held_since = 0;
    }

    const int was_early = g_track.early;
    VoiceEvent ev[VOICE_MAX_EVENTS];
    events(ev, voices_track(&g_track, &o, ev), tag);
    Chan *said = &g_ch[CH_LINE];
    if (o.timed && !safe && said->slot >= 0 && !strncmp(said->label, label, VOICE_LABEL - 1)) said->own_clock = 1;
    if (said->until_ms && SDL_GetTicks() > said->until_ms) said->target = 0, said->until_ms = 0;
    // voice against text, for checking: how long the clip had been playing when the game put the text up
    if (voices_env() >= 1 && was_early && !g_track.early && g_ch[CH_LINE].slot >= 0) {
        const Chan *l = &g_ch[CH_LINE];
        const uint64_t now = SDL_GetTicks();
        LOG("[voices] %s page %d: text %llu ms after the press, voice %s%llu ms before it\n", l->label, l->page, (unsigned long long)(now - l->asked_ms),
            l->begun_ms ? "" : "NOT YET ", (unsigned long long)(l->begun_ms ? now - l->begun_ms : 0));
    }
    // a spliced line started ahead of its text: its values may only have arrived with the text
    const Chan *ch = &g_ch[CH_LINE];
    if (was_early == 2 && !g_track.early && ch->slot >= 0 && g_slot[ch->slot].recipe && g_slot[ch->slot].values_hash != g_values_hash)
        start(CH_LINE, g_track.label, 0, line_key(g_track.label, 0));
}

static const void *g_owner;   // the game has one renderer; a second one must not advance the clips
// A reboot in this process (whoever JOINS a co-op game, back to the title): the renderer is a new one, and nothing of the old game is being said.
// (If the old renderer stayed the owner, the player who joined would hear no voice at all until the app was started again.)
// Called when that renderer's thread has ENDED (services/audio.c audren_free), not from a reset hook: hooks run in no fixed order, and the old
// thread, still mixing, made itself the owner once more.
void voices_renderer_gone(const void *renderer) {
    pthread_mutex_lock(&g_lock);
    if (g_owner != renderer) { pthread_mutex_unlock(&g_lock); return; }
    g_owner = NULL;
    for (int c = 0; c < CHANNELS; c++) memset(&g_ch[c], 0, sizeof g_ch[c]), g_ch[c].slot = -1;
    memset(&g_track, 0, sizeof g_track);
    memset(&g_plates, 0, sizeof g_plates);
    g_shown_ms = 0, g_rx.set = 0, g_rate.timer = -1;
    atomic_store(&g_duck, 0);
    pthread_mutex_unlock(&g_lock);
}

void voices_mix(float *stereo, uint32_t frames, uint32_t rate, const void *renderer) {
    static int thread;          // 0 not started, 1 running, -1 failed
    static bool warned;
    if (!voices_on()) {
        if (atomic_load_explicit(&g_duck, memory_order_relaxed)) {
            atomic_store(&g_duck, 0);
            for (int c = 0; c < CHANNELS; c++) g_ch[c].slot = -1;
            memset(&g_track, 0, sizeof g_track);
        }
        return;
    }
    if (!g_is_skyward_100) return;
    if (!g_owner) g_owner = renderer, LOG("[voices] speaking through renderer %p\n", renderer);
    if (g_owner != renderer) return;
    if (rate < 16000 || rate > 48000) {
        if (!warned) LOG("[voices] the game mixes at %u Hz: not supported\n", rate), warned = true;
        return;
    }
    if (rate != g_rate_out || !warned) LOG("[voices] on: the game mixes at %u Hz\n", rate), g_rate_out = rate, warned = true;
    if (!thread) {
        pthread_t th;
        thread = pthread_create(&th, NULL, loader, NULL) ? -1 : 1;
        if (thread > 0) pthread_detach(th);
    }
    if (thread < 0) return;
    pthread_mutex_lock(&g_lock);
    look_at_window();
    if (g_rx.set) {
        g_rx.set = 0;
        partner_reply();
    }
    const float volume = g_settings.voice_volume;
    for (int c = 0; c < CHANNELS; c++) play_channel(c, stereo, frames, volume);
    // duck only while a clip really plays: with no clip for a line the game's grunt is all there is
    int duck = 0;
    if (g_ch[CH_LINE].slot >= 0 && g_slot[g_ch[CH_LINE].slot].state == S_READY) duck |= 1;
    if (g_ch[CH_REPLY].slot >= 0 && g_slot[g_ch[CH_REPLY].slot].state == S_READY) duck |= 2;
    atomic_store(&g_duck, duck);
    pthread_mutex_unlock(&g_lock);
}

float voices_duck(int player) {
    const int d = atomic_load_explicit(&g_duck, memory_order_relaxed);
    if (!d) return 1.0f;
    return ((d & 1) && player == DUCK_NPC_VOICE) || ((d & 2) && player == DUCK_LINK_VOICE) ? DUCK_LEVEL : 1.0f;
}
