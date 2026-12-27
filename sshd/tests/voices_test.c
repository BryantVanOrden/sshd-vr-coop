/* voices_test <scratch dir>: runtime/hle/voices.c run against a fake message window and a pack of test tones (runtime/hle/voices_core.h is inside it).
 * With -DSSHD_HAVE_OPUS <opus/opus.h> libopus.a it also plays an Opus clip and prints what decoding costs. */
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* what voices.c takes from the runtime */
static uint8_t g_fake_window[0x2000], g_fake_tag[0x1000];
static uint8_t g_fake_main[0x1940000];   /* the game module: window and message manager pointers, event manager, step byte */
static uint8_t g_fake_manager[0x600];
#define MAIN_BASE ((uint64_t)(uintptr_t)g_fake_main)
#define GUEST_LO 0x10000ull
#define GUEST_HI UINT64_MAX
static struct { bool voices; float voice_volume; int player_look; } g_settings = {false, 1.0f, 0};
static int g_is_skyward_100 = 1;
static char g_log[1 << 16];
#define LOG(...) (void)snprintf(g_log + strlen(g_log), sizeof g_log - strlen(g_log), __VA_ARGS__)
static uint64_t g_ms;
static uint64_t SDL_GetTicks(void) { return g_ms; }
typedef struct { uint8_t my_look; } CoopSshdView;
static int g_look, g_sent_option = -1, g_sent_zelda = -1;
static int g_alone;  // no co-op session: the view says nothing
static bool coop_sshd_view(CoopSshdView *v) { v->my_look = g_alone ? 0 : (uint8_t)g_look; return !g_alone; }
static bool coop_sshd_send_event(uint16_t type, const void *data, int len) {
    (void)type, (void)len;
    g_sent_option = ((const uint8_t *)data)[64], g_sent_zelda = ((const uint8_t *)data)[65];
    return true;
}
static bool g_partner_chose;
static bool coop_scenes_choice_is_partners(void) { return g_partner_chose; }
static bool g_led;
static int g_partner_look;
static bool coop_scenes_led_by_partner(void) { return g_led; }
static int coop_sshd_partner_look(void) { return g_partner_look; }
static char g_stage[8] = "F001r";
static bool coop_sshd_live_stage(char stage[8], int8_t *room, int8_t *layer) { *room = *layer = 0; memcpy(stage, g_stage, 8); return true; }
#define VOICES_TEST 1
static int g_style;           /* the controls in use (runtime/nvn/prompt_icons.h STYLE_*) */
static bool g_rebound;
#define BIND_DEV_PAD 1
static bool bind_is_default(int dev) { return dev != BIND_DEV_PAD || !g_rebound; }
static int prompts_style_now(void) { return g_style; }
static uint64_t g_load_hash;
static volatile int g_loads;  /* loads of g_load_hash */
#define VOICES_LOADED(hash) (void)((hash) == g_load_hash && g_loads++)
#include "../../runtime/hle/voices.c"

static void clear_log(void) { g_log[0] = 0; }
static int checks, fails;
#define CHECK(x) do { checks++; if (!(x)) fails++, printf("  FAIL line %d: %s\n", __LINE__, #x); } while (0)

/* clips: constant samples, so the block says which one is playing */
enum { V_P0 = 1000, V_P1 = 2000, V_NEXT = 3000, V_LINK = 4000, V_ZELDA = 5000, V_HEAD = 6000, V_42 = 7000, V_NAME = 8000, V_TAIL = 9000, V_DEMO = 1500, V_DEMO1 = 2500 };
typedef struct { uint64_t hash; const void *data; uint32_t bytes, samples, flags; uint16_t codec, preskip; int value; } Item;
static Item g_item[32];
static int g_items;
static void clip(uint64_t hash, int value, int samples, uint32_t flags) { g_item[g_items++] = (Item){hash, NULL, (uint32_t)samples * 2, (uint32_t)samples, flags, 0, 0, value}; }
static int by_hash(const void *a, const void *b) {
    const uint64_t x = ((const Item *)a)->hash, y = ((const Item *)b)->hash;
    return x < y ? -1 : x > y;
}
static void write_pack(const char *path, const uint8_t *opus, uint32_t opus_bytes, uint32_t opus_samples, uint16_t preskip) {
    static struct { VoiceRecipe r; VoiceStep s[4]; } rec;
    clip(voices_key("TEST_01", 0, 0, ""), V_P0, 48000, 0);
    clip(voices_key("BTN_01", 0, 0, ""), V_P0, 48000, 0);
    clip(voices_key("BTN_01", 0, 0, "touch"), V_P1, 48000, 0);
    clip(voices_key("BTN_01", 0, 0, "xbox"), V_NEXT, 48000, 0);
    clip(voices_key("SIGN_02", 0, 0, "link"), V_LINK, 24000, 0);
    clip(voices_key("SIGN_02", 0, 0, "link|touch"), V_ZELDA, 24000, 0);
    clip(voices_key("TEST_01", 0, 1, ""), V_P1, 48000, 0);
    clip(voices_key("TEST_02", 0, 0, ""), V_NEXT, 48000, VOICE_STANDIN);
    clip(voices_key("KAN_10", 0, 0, ""), V_P0, 9600, 0);
    clip(voices_key("SIGN_01", 0, 0, "link"), V_LINK, 24000, 0);
    clip(voices_key("SIGN_01", 0, 0, "zelda"), V_ZELDA, 24000, 0);
    clip(voices_key("TEST_01", 1, 1, "link"), V_LINK, 24000, 0);
    clip(voices_key("TEST_01", 1, 1, "zelda"), V_ZELDA, 24000, 0);
    clip(voices_key("Demo_01", 0, 0, ""), V_DEMO, 48000, 0);
    clip(voices_key("Demo_01", 0, 1, ""), V_DEMO1, 48000, 0);
    clip(voices_key("Demo_02", 0, 0, ""), V_DEMO, 240000, 0);  /* longer than its box; page 1 has no clip */
    clip(voices_key("DS_10_01@401", 0, 0, ""), V_P0, 48000, 0);  /* a label two files have with different text */
    clip(voices_key("DS_10_01@402", 0, 0, ""), V_P1, 48000, 0);
    clip(voices_key("DS_10_01", 0, 0, ""), V_DEMO, 48000, 0);    /* made before the files were told apart: never played */
    clip(voices_part_key("num", "fi", "h3"), V_HEAD, 2400, 0);
    clip(voices_part_key("num", "fi", "42"), V_42, 2400, 0);
    clip(voices_part_key("name", "fi", "hornet larvae"), V_NAME, 2400, 0);
    clip(voices_part_key("part", "fi", "tail"), V_TAIL, 2400, 0);
    strcpy(rec.r.voice, "fi");
    rec.r.count = 3;
    rec.s[0] = (VoiceStep){1, 0, 0, {0}, 0};                                          /* number argument 0 */
    rec.s[1] = (VoiceStep){2, 1, 0, {0}, 0};                                          /* name argument 1 */
    rec.s[2] = (VoiceStep){0, 0, 0, {0}, voices_part_key("part", "fi", "tail")};
    g_item[g_items++] = (Item){voices_key("TEST_VAR", 0, 0, ""), &rec, sizeof rec.r + 3 * sizeof rec.s[0], 0, 0, 2, 0, 0};
    if (opus) g_item[g_items++] = (Item){voices_key("TEST_OPUS", 0, 0, ""), opus, opus_bytes, opus_samples, 0, 1, preskip, 0};
    qsort(g_item, (size_t)g_items, sizeof *g_item, by_hash);
    FILE *f = fopen(path, "wb");
    const uint32_t n = (uint32_t)g_items;
    uint64_t at = 8 + n * sizeof(VoiceEntry);
    fwrite("SVP1", 1, 4, f), fwrite(&n, 4, 1, f);
    for (int i = 0; i < g_items; i++) {
        const VoiceEntry e = {g_item[i].hash, at, g_item[i].bytes, g_item[i].samples, g_item[i].codec, g_item[i].preskip, g_item[i].flags};
        fwrite(&e, sizeof e, 1, f);
        at += e.bytes;
    }
    for (int i = 0; i < g_items; i++) {
        if (g_item[i].data) fwrite(g_item[i].data, 1, g_item[i].bytes, f);
        else for (uint32_t k = 0; k < g_item[i].samples; k++) { const int16_t v = (int16_t)g_item[i].value; fwrite(&v, 2, 1, f); }
    }
    fclose(f);
}

static float g_block[480];
static const void *g_renderer = g_block;
static void block(void) {  /* one 5 ms renderer block */
    memset(g_block, 0, sizeof g_block);
    voices_mix(g_block, 240, 48000, g_renderer);
    g_ms += 5;
}
static int level(void) { return (int)lrintf(g_block[478] * 32768.0f); }  /* (the last frame: fades are over by then, or not) */
static void run(int blocks) { while (blocks--) block(); }
static void settle(void) {  /* give the loader thread time, then play past the fade-in */
    block();
    usleep(30000);
    run(4);
}
enum { S_HIDDEN = 0x1664900, S_IN = 0x16649b8, S_TEXT = 0x1664a00, S_PAGE0 = 0x1664a48, S_PAGE1 = 0x1664a90, S_END0 = 0x1664ad8, S_END1 = 0x1664b20,
       S_SELECT = 0x1664bb0, S_OUT = 0x1664cd0, S_DIN = 0x1664df0, S_DWAIT = 0x1664e38, S_DOUT = 0x1664e80 };
static void window(uint32_t state) {
    const uint64_t st = MAIN_BASE + state;
    memcpy(g_fake_window + 0x58, &st, 8);
}
static void label(const char *l) { memset(g_fake_window + 0xb74, 0, 64), strcpy((char *)g_fake_window + 0xb74, l); }
static void pending(const char *l) { memset(g_fake_window + 0xb34, 0, 64), strcpy((char *)g_fake_window + 0xb34, l), g_fake_window[0xbf8] = l[0] != 0; }
static void chosen(int options, int selected) { g_fake_tag[0x926] = (uint8_t)options; memcpy(g_fake_window + 0xc18, &selected, 4); }
static void timer(int timed, int counts, int window_type) {
    g_fake_window[0xbf9] = (uint8_t)timed, g_fake_tag[0x924] = (uint8_t)window_type;
    memcpy(g_fake_tag + 0x840, &counts, 4);
}
static int counts(void) { int c; memcpy(&c, g_fake_tag + 0x840, 4); return c; }
static void hide(void) {
    window(S_HIDDEN), pending(""), chosen(0, -1), timer(0, -1, 0);
    run(40);  /* (past any fade) */
}
static void open_box(const char *l) {
    label(l), window(S_IN);
    settle();
}

static void current_file(int file) { memcpy(g_fake_manager + 0x5e8, &file, 4); }

static void name_checks(void) {
    char a[64], b[64];
    voices_name_of(a, "TEST_01", 66);
    CHECK(!strcmp(a, "TEST_01"));
    voices_name_of(a, "DS_10_01", 66);
    CHECK(!strcmp(a, "DS_10_01@401"));
    voices_name_of(a, "DS_10_01", 67);
    CHECK(!strcmp(a, "DS_10_01@402"));
    voices_name_of(a, "DS_10_01", 19);  /* a file without the label: the first that has it, as the game searches */
    CHECK(!strcmp(a, "DS_10_01@401"));
    voices_name_of(a, "DS_10_01", -1);
    CHECK(!strcmp(a, "DS_10_01@401"));
    /* the name is settled when the label appears, also as the next one, and stays while the box is up */
    VoiceNames n = {0};
    strcpy(a, "TEST_01"), strcpy(b, "DS_10_01");
    voices_names(&n, a, b, 67, 1);
    CHECK(!strcmp(a, "TEST_01") && !strcmp(b, "DS_10_01@402"));
    strcpy(a, "DS_10_01"), strcpy(b, "DS_10_01");
    voices_names(&n, a, b, 66, 1);
    CHECK(!strcmp(a, "DS_10_01@402") && !strcmp(b, "DS_10_01@402"));
    strcpy(a, "DS_10_01"), strcpy(b, "");
    voices_names(&n, a, b, 66, 0);
    CHECK(!strcmp(a, "DS_10_01@401"));
    strcpy(a, "DS_10_01"), strcpy(b, "");
    voices_names(&n, a, b, 67, 1);
    CHECK(!strcmp(a, "DS_10_01@402"));
}

static void core_checks(void) {
    char w[8][12];
    CHECK(voices_number_words(0, 0, w, 8) == 1 && !strcmp(w[0], "0"));
    CHECK(voices_number_words(42, 0, w, 8) == 1 && !strcmp(w[0], "42"));
    CHECK(voices_number_words(300, 0, w, 8) == 1 && !strcmp(w[0], "h3"));
    CHECK(voices_number_words(1205, 0, w, 8) == 4 && !strcmp(w[0], "1") && !strcmp(w[1], "thousand") && !strcmp(w[2], "h2") && !strcmp(w[3], "5"));
    CHECK(voices_number_words(5, 2, w, 8) == 1 && !strcmp(w[0], "o5"));
    CHECK(voices_number_words(999999, 0, w, 8) == 5);
    CHECK(voices_number_words(-1, 0, w, 8) == -1 && voices_number_words(1000000, 0, w, 8) == -1);
    const uint16_t raw[] = {'H', 'o', 'r', 'n', 'e', 't', ' ', ' ', 0x0e, 3, 1, 2, 0xcd01, 'L', 'a', 'r', 'v', 'a', 'e', ' ', 0};
    char name[64];
    voices_name(raw, (int)(sizeof raw / 2), name);
    CHECK(!strcmp(name, "hornet larvae"));
    CHECK(voices_hold_safe("TEST", 1) && !voices_hold_safe("TEST", 30) && !voices_hold_safe("Demo01_01:02", 1));
}

/* the question TEST_01, option 1 chosen, the next message TEST_02 (a reply clip is 0.5 s, a line 1 s) */
static void ask(void) {
    hide();
    run(400);
    open_box("TEST_01");
    chosen(2, -1), window(S_SELECT);
    run(3);
}
static void next_message(void) { label("TEST_02"), window(S_TEXT), chosen(0, 1); }
static void next_box_no_reply(void) { label("TEST_02"), window(S_TEXT), chosen(0, -1); }

static void reply_order_checks(void) {
    uint8_t msg[66] = "TEST_01";
    msg[64] = 1, msg[65] = 0;
    /* the next line waits for the reply, then 150 ms more */
    ask();
    next_message();
    settle();
    run(25);
    CHECK(level() == V_LINK);
    run(60);
    CHECK(level() == V_LINK && g_ch[CH_LINE].part < 0);
    int heard_both = 0, quiet = 0;
    for (int i = 0; i < 100 && level() != V_NEXT; i++) {
        block();
        if (level() == 0) quiet++;
        if (level() > V_NEXT && level() != V_LINK) heard_both++;
    }
    CHECK(level() == V_NEXT && !heard_both && quiet >= 28 && quiet <= 34);
    /* no reply: no delay at all */
    ask();
    next_box_no_reply();
    block();
    usleep(30000);
    block();
    CHECK(g_ch[CH_LINE].part == 0 && !g_ch[CH_LINE].waited);
    /* the page is turned while the line waits: that line is dropped for the new one */
    ask();
    next_message();
    settle();
    run(25);
    CHECK(level() == V_LINK && g_ch[CH_LINE].part < 0);
    open_box("TEST_01");
    run(160);
    CHECK(level() == V_P0);
    /* the box is closed while the line waits: it is never said */
    ask();
    next_message();
    settle();
    run(25);
    window(S_HIDDEN);
    run(120);
    CHECK(level() == 0 && g_ch[CH_LINE].slot == -1);
    /* the partner's reply comes just after my next line began: the reply, then the line from its start */
    ask();
    g_partner_chose = true;
    next_message();
    settle();
    run(25);
    CHECK(level() == V_NEXT);
    run(100);  /* 0.5 s into the line */
    voices_rx_reply(msg, sizeof msg);
    run(40);
    CHECK(level() == V_LINK);
    run(230);  /* the reply, the gap, and most of a whole line again */
    CHECK(level() == V_NEXT);
    g_partner_chose = false;
    /* ...but well into the line it is not said over it */
    ask();
    g_partner_chose = true;
    next_message();
    settle();
    run(25);
    clear_log();
    g_ms += 1600;
    voices_rx_reply(msg, sizeof msg);
    run(20);
    CHECK(level() == V_NEXT && strstr(g_log, "too late") != NULL);
    g_partner_chose = false;
    /* the partner's reply while the question is still being said: the question gives way */
    ask();
    CHECK(level() == V_P0);
    voices_rx_reply(msg, sizeof msg);
    settle();
    run(30);
    CHECK(level() == V_LINK);
    hide();
    run(400);
}

static void plate_checks(void) {
    timer(0, -1, 22);
    hide();
    g_fake_tag[0x924] = 22;
    open_box("KAN_10");
    CHECK(level() == V_P0);
    hide();
    g_fake_tag[0x924] = 22;
    open_box("KAN_10");
    CHECK(level() == 0);  /* once in a visit */
    hide();
    strcpy(g_stage, "F000");
    block();
    strcpy(g_stage, "F001r");
    g_fake_tag[0x924] = 22;
    open_box("KAN_10");
    CHECK(level() == V_P0);
    hide();
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char path[1024];
    uint8_t *opus = NULL;
    uint32_t opus_bytes = 0, opus_samples = 0;
    uint16_t preskip = 0;
#ifdef SSHD_HAVE_OPUS
    {   /* 10 s of a swept tone, 48 kHz mono, 32 kbit/s, 20 ms packets */
        int err, look = 0;
        OpusEncoder *enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, &err);
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
        opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&look));
        preskip = (uint16_t)look;
        opus = malloc(1 << 20);
        int16_t in[960];
        double ph = 0;
        for (int p = 0; p < 500; p++) {
            for (int i = 0; i < 960; i++) ph += 6.2831853 * (150 + p) / 48000, in[i] = (int16_t)(8000 * (sin(ph) + 0.5 * sin(3 * ph)));
            const int len = opus_encode(enc, in, 960, opus + opus_bytes + 2, 1000);
            opus[opus_bytes] = (uint8_t)len, opus[opus_bytes + 1] = (uint8_t)(len >> 8), opus_bytes += 2 + (uint32_t)len;
        }
        opus_samples = 500 * 960 - preskip;
        printf("opus: %u bytes for 10 s = %.1f kbit/s, preskip %u\n", opus_bytes, opus_bytes * 8 / 10000.0, preskip);
        OpusDecoder *dec = opus_decoder_create(48000, 1, &err);
        int16_t out[5760];
        const clock_t c0 = clock();
        for (int round = 0; round < 20; round++)
            for (uint32_t pos = 0; pos < opus_bytes;) {
                const int len = opus[pos] | opus[pos + 1] << 8;
                opus_decode(dec, opus + pos + 2, len, out, 5760, 0);
                pos += 2 + (uint32_t)len;
            }
        printf("opus decode: %.3f ms of one core per second of speech (decoder state %d bytes)\n", 1000.0 * (double)(clock() - c0) / CLOCKS_PER_SEC / 200.0,
               opus_decoder_get_size(1));
    }
#endif
    snprintf(path, sizeof path, "%s/voices0.svp", dir);
    write_pack(path, opus, opus_bytes, opus_samples, preskip);
    static char env[1100];
    snprintf(env, sizeof env, "LARECOMP_SSHD_VOICES_DIR=%s", dir);
    putenv(env);
    *(uint64_t *)(g_fake_main + 0x183ca18) = (uint64_t)(uintptr_t)g_fake_window;
    const uint64_t tp = (uint64_t)(uintptr_t)g_fake_tag;
    memcpy(g_fake_window + 0xa90, &tp, 8);
    *(uint64_t *)(g_fake_main + 0x192e040) = (uint64_t)(uintptr_t)g_fake_manager;
    core_checks();
    name_checks();

    /* off (the default): nothing at all */
    label("TEST_01"), window(S_TEXT), timer(0, -1, 0), chosen(0, -1);
    settle();
    CHECK(level() == 0 && voices_duck(15) == 1.0f);
    /* on: the box opens, page 0 plays and the NPC grunts go down */
    g_settings.voices = true;
    hide();
    open_box("TEST_01");
    CHECK(level() == V_P0);
    CHECK(voices_duck(15) < 0.5f && voices_duck(6) == 1.0f && voices_duck(0) == 1.0f);
    window(S_TEXT);
    run(3);
    CHECK(level() == V_P0);
    /* the page is turned: the next clip starts on the press, before the text, and only once */
    window(S_PAGE0);
    run(3);
    CHECK(level() == V_P0);
    window(S_PAGE1);
    settle();
    run(30);
    CHECK(level() == V_P1);
    const int before = g_track.page;
    window(S_TEXT);
    run(3);
    CHECK(before == 1 && g_track.page == 1 && level() == V_P1);
    /* the last page is left with another message following: it starts on the press too */
    pending("TEST_02"), window(S_END0);
    run(3);
    window(S_END1);
    settle();
    run(25);
    CHECK(level() == V_NEXT);
    label("TEST_02"), window(S_TEXT), pending("");
    run(2);
    CHECK(level() == V_NEXT && !g_track.early);
    CHECK(strstr(g_log, "stand-in voice: TEST_02") != NULL);
    /* a question: option 1 is chosen, then the next message comes; the reply is heard with it, in the chooser's voice, and sent on */
    hide();
    open_box("TEST_01");
    chosen(2, -1), window(S_SELECT);
    run(3);
    g_look = 0;
    label("TEST_02"), window(S_TEXT), chosen(0, 1);
    settle();
    run(30);
    CHECK(g_sent_option == 1 && g_sent_zelda == 0);
    CHECK(voices_duck(6) < 0.5f);
    /* closing the box stops the line softly; the reply may finish */
    window(S_OUT);
    run(40);
    CHECK(level() == V_LINK);
    run(100);
    CHECK(level() == 0 && voices_duck(15) == 1.0f && voices_duck(6) == 1.0f);
    /* the partner's reply arrives over co-op: heard in the partner's voice */
    uint8_t msg[66] = "TEST_01";
    msg[64] = 1, msg[65] = 1;
    voices_rx_reply(msg, sizeof msg);
    settle();
    CHECK(level() == V_ZELDA);
    run(150);
    /* the same talk for both: I am Zelda, Link chooses; his choice is made again in my window a moment later. His voice only, and nothing goes back to him */
    hide();
    open_box("TEST_01");
    chosen(2, -1), window(S_SELECT);
    run(3);
    g_look = 1, g_sent_option = g_sent_zelda = -1, g_partner_chose = true;
    msg[65] = 0;
    voices_rx_reply(msg, sizeof msg);
    run(3);
    label("TEST_02"), window(S_TEXT), chosen(0, 1);
    settle();
    run(30);
    window(S_OUT);
    run(40);
    CHECK(level() == V_LINK);
    CHECK(g_sent_option == -1 && g_sent_zelda == -1);
    g_partner_chose = false, g_look = 0;
    run(150);
    reply_order_checks();
    plate_checks();
    /* a sign: read aloud by the one who went to read it; in the partner's window too */
    for (int i = 0; i < 4; i++) {   /* me Link, me Zelda, then the partner reads: they Zelda (I Link), they Link (I Zelda) */
        hide();
        g_led = i >= 2, g_look = i & 1, g_partner_look = !(i & 1);
        open_box("SIGN_01");
        CHECK(level() == (i == 0 || i == 3 ? V_LINK : V_ZELDA));
    }
    g_led = false, g_look = 0;
    hide();
    run(100);
    /* skipping: the box disappears in the middle of a line, which fades within 120 ms */
    hide();
    open_box("TEST_01");
    CHECK(level() == V_P0);
    window(S_HIDDEN);
    run(5);
    CHECK(level() > 0 && level() < V_P0);
    run(25);
    CHECK(level() == 0);
    /* a line with no clip: silent, the grunt is left alone, and the log names it */
    hide();
    open_box("NO_SUCH");
    CHECK(level() == 0 && voices_duck(15) == 1.0f && strstr(g_log, "no clip: NO_SUCH") != NULL);
    /* a timed talk box is held while its line runs, then turns, with the next page's clip just ahead */
    hide();
    timer(1, 40, 1);
    open_box("TEST_01");
    window(S_PAGE0), timer(1, 2, 1);
    run(3);
    CHECK(counts() > 2 && level() == V_P0 && g_track.page == 0);
    for (int i = 0; i < 40; i++) timer(1, 1, 1), run(10);  /* (the game counting down; the line is 1 s long) */
    CHECK(g_track.page == 1 && strstr(g_log, "holding TEST_01") != NULL);
    timer(1, 0, 1);
    run(2);
    CHECK(counts() == 0);
    /* cinematic subtitles are never held: the next page takes over ahead of the turn */
    hide();
    timer(1, 90, 30);
    open_box("Demo_01");
    window(S_DWAIT), timer(1, 2, 30);
    run(3);
    CHECK(counts() == 2 && level() == V_DEMO);
    window(S_DOUT), timer(1, 0, 30);
    run(3);
    CHECK(level() == V_DEMO && g_track.live);  /* (the box blinks out between pages: the line is not cut there) */
    window(S_DIN);
    settle();
    run(30);
    CHECK(g_track.page == 1 && level() == V_DEMO1);
    /* a cutscene line longer than its page runs on over a page without a voice, and a moment past its box */
    hide();
    timer(1, 90, 30);
    open_box("Demo_02");
    window(S_DWAIT), timer(1, 2, 30);
    run(3);
    window(S_DOUT), timer(1, 0, 30);
    run(3);
    window(S_DIN), timer(1, 60, 30);
    settle();
    run(40);  /* (the cutscene line before this one ran on too: its fade is over) */
    CHECK(g_track.page == 1 && level() == V_DEMO);  /* (page 1 has no clip) */
    window(S_HIDDEN), timer(0, -1, 0);
    run(200);  /* 1 s */
    CHECK(level() == V_DEMO);
    run(400);  /* past RUN_ON_MS */
    CHECK(level() == 0);
    /* a talk line is still cut by a page without a voice, and by its box closing */
    hide();
    open_box("TEST_02");
    window(S_HIDDEN);
    run(40);
    CHECK(level() == 0);
    /* a line with filled-in values: the number and the name from the message, joined */
    hide();
    { const int n = 342; memcpy(g_fake_tag + 0x8ac, &n, 4); }
    { const char *t = "Hornet Larvae"; uint16_t *u = (uint16_t *)(g_fake_tag + 0x9f8 + 128); for (int i = 0; i <= (int)strlen(t); i++) u[i] = (uint8_t)t[i]; }
    open_box("TEST_VAR");
    CHECK(level() == V_HEAD);
    run(8);
    CHECK(level() == V_42);
    run(10);
    CHECK(level() == V_NAME);
    run(10);
    CHECK(level() == V_TAIL);
    run(12);
    CHECK(level() == 0);
    /* a value with no clip: the whole line stays silent */
    hide();
    { const int n = 7; memcpy(g_fake_tag + 0x8ac, &n, 4); }
    open_box("TEST_VAR");
    CHECK(level() == 0);
    if (opus) {
        hide();
        open_box("TEST_OPUS");
        float peak = 0;
        run(20);
        for (int i = 0; i < 480; i++) peak = fabsf(g_block[i]) > peak ? fabsf(g_block[i]) : peak;
        CHECK(peak > 0.1f && peak < 0.6f);
    }
    /* arguments change between the preload and the text: an ordinary clip is not read again, a spliced line is */
    {
        const uint64_t plain = voices_key("TEST_02", 0, 0, ""), var = voices_key("TEST_VAR", 0, 0, "");
        int n = 300;
        hide();
        memset(g_slot, 0, sizeof g_slot), g_track.next[0] = 0;  /* (nothing cached or announced; the loader is idle) */
        g_load_hash = plain, g_loads = 0;
        memcpy(g_fake_tag + 0x8ac, &n, 4);
        pending("TEST_02"), block(), usleep(30000);
        CHECK(g_loads == 1);
        n = 301, memcpy(g_fake_tag + 0x8ac, &n, 4);
        pending(""), open_box("TEST_02");
        CHECK(g_loads == 1 && level() == V_NEXT);
        hide();
        g_load_hash = var, g_loads = 0, g_track.next[0] = 0;
        n = 300, memcpy(g_fake_tag + 0x8ac, &n, 4);
        pending("TEST_VAR"), block(), usleep(30000);
        CHECK(g_loads == 1);
        n = 42, memcpy(g_fake_tag + 0x8ac, &n, 4);
        pending(""), open_box("TEST_VAR");
        CHECK(g_loads == 2);
        CHECK(level() == V_42);
    }
    /* volume, and off again while speaking */
    hide();
    // 48 kHz clips at the 32 kHz the game mixes: length, pitch and level stay, in whatever pieces it is fed
    {
        static int16_t in[48000], out[33000];
        int16_t hist[VOICE_TAPS] = {0};
        uint32_t phase = 0, made = 0, crossings = 0;
        float peak = 0, err = 0;
        for (int i = 0; i < 48000; i++) in[i] = (int16_t)(16000 * sinf(6.2831853f * 1000 * (float)i / 48000));
        for (uint32_t i = 0, n; i < 48000; i += n) { n = 1 + i % 959; if (n > 48000 - i) n = 48000 - i; made += voices_resample(hist, &phase, in + i, n, 32000, out + made, 33000 - made); }
        CHECK(made == 32000);
        for (uint32_t i = 100; i < 31900; i++) {
            crossings += out[i - 1] < 0 && out[i] >= 0;
            if (fabsf((float)out[i]) > peak) peak = fabsf((float)out[i]);
            const float want = 16000 * sinf(6.2831853f * 1000 * ((float)i / 32000 - 4.0f / 48000)), d = fabsf(out[i] - want);  // (4 input samples late)
            if (d > err) err = d;
        }
        CHECK(crossings >= 992 && crossings <= 995);
        CHECK(peak > 15800 && peak < 16200);
        CHECK(err < 160);   // -40 dB
    }
    // whose voice answers: in a session how the partner sees me, alone the setting
    g_alone = 0, g_look = 1, g_settings.player_look = 0; CHECK(playing_as_zelda());
    g_look = 0, g_settings.player_look = 1;              CHECK(!playing_as_zelda());
    g_alone = 1;                                         CHECK(playing_as_zelda());
    g_settings.player_look = 0;                          CHECK(!playing_as_zelda());
    g_alone = 0;

    /* the same label from two files: each gets its own clip, never the one keyed by the label alone */
    current_file(67);
    open_box("DS_10_01");
    CHECK(level() == V_P1);
    hide();
    current_file(66);
    open_box("DS_10_01");
    CHECK(level() == V_P0);
    hide();

    /* a line with a button: the clip that names the controls in use; keys, a rebound pad or a missing clip: the plain one */
    static const struct { int style; bool rebound; int level; } by[] = {{STYLE_TOUCH, false, V_P1}, {STYLE_XBOX, false, V_NEXT}, {STYLE_STEAM, false, V_NEXT},
        {STYLE_XBOX, true, V_P0}, {STYLE_TOUCH, true, V_P1}, {STYLE_PS, false, V_P0}, {STYLE_KEYBOARD, false, V_P0}};
    for (size_t i = 0; i < sizeof by / sizeof *by; i++) {
        g_style = by[i].style, g_rebound = by[i].rebound;
        open_box("BTN_01");
        CHECK(level() == by[i].level);
        hide();
    }
    g_style = STYLE_TOUCH, g_rebound = false;
    open_box("SIGN_02");
    CHECK(level() == V_ZELDA);   /* (the sign's own reader, in the words for Touch) */
    hide();
    g_style = STYLE_NINTENDO;
    open_box("SIGN_02");
    CHECK(level() == V_LINK);
    hide();

    /* a reboot in this process (joining a co-op game) in the middle of a line: the new game's renderer speaks, and not the old line */
    g_style = STYLE_TOUCH;
    open_box("TEST_01");
    CHECK(level() == V_P0);
    static int second, never;
    voices_renderer_gone(&never);   /* (another renderer's end changes nothing) */
    block();
    CHECK(level() == V_P0);
    voices_renderer_gone(g_renderer);
    g_renderer = &second;
    window(S_HIDDEN);
    block();
    CHECK(level() == 0 && voices_duck(15) == 1.0f);
    open_box("TEST_02");
    CHECK(level() == V_NEXT);
    g_renderer = g_block;       /* (a second renderer of the same game stays silent) */
    block();
    CHECK(level() == 0);
    g_renderer = &second;
    hide();

    g_settings.voice_volume = 0.5f;
    open_box("TEST_01");
    CHECK(level() == V_P0 / 2);
    g_settings.voices = false;
    block();
    CHECK(level() == 0 && voices_duck(15) == 1.0f);

    printf("voices: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
