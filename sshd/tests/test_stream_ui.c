/* What a player of the streaming sees and what is decided for them (sshd/stream/stream_ui.h): every sentence arrives whole (the longest computer name included)
 * and every line of it is on the panel; a panel that cannot be made never leaves dead controls in a black view; nobody answering keeps the computer's game. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../stream/compute_client.h"
#include "../stream/stream_proto.h"
#include "../stream/stream_ui.h"
#include "../../runtime/xr/xr_place.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define COLS (1024 / 30 - 1)   /* xr_client_panel.inc: PANEL_COLS, and one scale smaller */
#define COLS_SMALL (1024 / 24 - 1)
static void squash(const char *in, char *out) { for (; *in; in++) if (*in != ' ' && *in != '\n') *out++ = *in; *out = 0; }
static void on_panel(const char *text) {   /* every letter of it, in lines that fit, on a panel that has room for the lines */
    static char w[2048], a[2048], b[2048];
    int lines = ui_wrap(text, COLS, w, sizeof w), cols = COLS, room = 512 / 45;
    if (lines > room) cols = COLS_SMALL, room = 512 / 36, lines = ui_wrap(text, cols, w, sizeof w);
    CHECK(lines <= room);
    for (const char *p = w; *p;) { size_t n = strcspn(p, "\n"); CHECK((int)n <= cols); p += n + (p[n] == '\n'); }
    squash(text, a), squash(w, b);
    CHECK(!strcmp(a, b));
    if (lines > room || strcmp(a, b)) printf("  for: %s\n", text);
}

int main(void) {
    static const char name[48] = "Abcdefghij Klmnopqrst Uvwxyz Abcdefghij Klmnopq";   /* 47: COMPUTE_NAME_LEN - 1 */
    CHECK(strlen(name) == 47);
    char m[20][1024];
    int wire[20] = {0}, n = 0;
    #define ADD(w, ...) do { snprintf(m[n], sizeof m[n], __VA_ARGS__); wire[n++] = w; } while (0)
    ADD(1, "%s", UI_MSG_PLAYED);
    ADD(1, UI_MSG_RESERVED, name);
    ADD(1, UI_MSG_IN_USE, name);
    ADD(1, UI_MSG_GAME_VERSION, "255.255.255", "255.255.255");
    ADD(1, UI_MSG_PROTO, 65535u, 65535u);
    ADD(1, UI_MSG_GAME_CODE, 0xffffffffull, 0xffffffffull);
    ADD(0, UI_MSG_NO_ANSWER, name);
    ADD(0, UI_MSG_EXCHANGE, name);
    ADD(0, UI_MSG_LOST, name);
    ADD(0, UI_MSG_NOT_FETCHED, name);
    ADD(0, UI_MSG_SAVING, name);
    ADD(0, "%s", UI_MSG_NOT_STORED_THERE);
    ADD(0, "%s", UI_MSG_FILE_NOT_STORED);
    ADD(0, "%s", UI_MSG_SAVE_NOT_STORED);
    ComputeStatus st;
    CHECK(sizeof st.message >= UI_MSG);
    for (int i = 0; i < n; i++) {
        CHECK(strlen(m[i]) < (wire[i] ? sizeof ((StreamAck *)0)->msg : (size_t)UI_MSG));
        if (strlen(m[i]) >= (wire[i] ? sizeof ((StreamAck *)0)->msg : (size_t)UI_MSG)) printf("  %zu: %s\n", strlen(m[i]), m[i]);
        char with[1400];
        snprintf(with, sizeof with, "%s\n\nkeep holding b...", m[i]);
        on_panel(with);
        snprintf(with, sizeof with, "%s\n\nhold b for the start screen", m[i]);
        on_panel(with);
    }
    char ask[600];
    snprintf(ask, sizeof ask, "%s\nkeep holding...", UI_PANEL_ASK);
    on_panel(ask);
    on_panel(UI_PANEL_UNANSWERED);
    on_panel(UI_PANEL_LOADING);
    on_panel("two different saves (autosave and more)\n\nthis headset:  999h 59m  22 Dec 23:59\nAbcdefghij Klmnopqr:  999h 59m  22 Dec 23:59\n\nhold a: keep this headset's\nhold b: take the other one\n\nthe one not taken stays as a backup\nkeep holding...");

    /* the panel cannot be made */
    CHECK(ui_panel_rule(0, 1, 0, 1, 0) == UI_AS_USUAL);
    CHECK(ui_panel_rule(1, 0, 0, 1, 0) == UI_AS_USUAL);      /* playing: the picture and the controls go on */
    CHECK(ui_panel_rule(1, 1, 0, 1, 0) == UI_ANSWER_KEEP);   /* asked: "nothing is changed", at once */
    CHECK(ui_panel_rule(1, 0, 1, 0, 0) == UI_TO_START);      /* two different saves: neither is chosen for them */
    CHECK(ui_panel_rule(1, 0, 0, 0, 3) == UI_AS_USUAL);
    CHECK(ui_panel_rule(1, 0, 0, 0, 16) == UI_TO_START);     /* no computer and no text: not left in the dark */

    /* the computer's question */
    CHECK(ui_switch(NULL, 0, 0, 0, 0) == UI_SW_ASK);
    CHECK(ui_switch(NULL, 0, 0, 1, 29000000000ull) == UI_SW_WAIT);
    CHECK(ui_switch(NULL, 0, 0, 1, 31000000000ull) == UI_SW_KEEP);   /* nobody: the headset carries on with the game as it is */
    CHECK(ui_switch(NULL, 2, 1, 1, 1) == UI_SW_KEEP);
    CHECK(ui_switch(NULL, 2, 0, 1, 1) == UI_SW_DECLINE);
    CHECK(ui_switch(NULL, 1, 1, 1, 1) == UI_SW_LOAD);
    CHECK(ui_switch("yes", 0, 0, 0, 0) == UI_SW_LOAD);
    CHECK(ui_switch("no", 0, 0, 0, 0) == UI_SW_DECLINE);
    CHECK(ui_switch("wait", 0, 0, 1, 31000000000ull) == UI_SW_KEEP);

    /* a panel that is out of view is placed again: what was placed for this head is in view, and not for a head turned round */
    const float ahead[4] = {0, 0, 0, 1}, behind[4] = {0, 1, 0, 0}, down[4] = {-0.7071f, 0, 0, 0.7071f}, head[3] = {0, 1.6f, 0};
    float q[4], p[3];
    xr_place_screen(ahead, head, 2.0f, q, p);
    CHECK(xr_place_visible(p, ahead, head) && !xr_place_visible(p, behind, head) && !xr_place_visible(p, down, head));
    xr_place_screen(down, head, 2.0f, q, p);
    CHECK(xr_place_visible(p, down, head) && !xr_place_visible(p, ahead, head));

    printf("test_stream_ui: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
