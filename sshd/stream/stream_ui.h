/* stream_ui.h - what a player of the streaming sees and what is decided for them: the sentences, the panel's line breaking, and the two rules (a panel that
 * cannot be made; the computer's "a headset wants to play" question). Pure C, no I/O, so sshd/tests/test_stream_ui.c checks every sentence and both rules. */
#ifndef SSHD_STREAM_UI_H
#define SSHD_STREAM_UI_H
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* ---- sentences. One that travels in the computer's ACK must fit StreamAck.msg (95 characters); one kept on the headset, UI_MSG - 1. A computer's name is at
 * most 47 characters. */
#define UI_MSG 160
#define UI_MSG_PLAYED "The computer is being played right now. It connects when that player is at the title."
#define UI_MSG_RESERVED "Waiting for %.40s to reconnect. Try again in a minute."
#define UI_MSG_IN_USE "In use by %.40s."
#define UI_MSG_GAME_VERSION "This compute runs game %s, your headset runs %s."
#define UI_MSG_PROTO "Different app versions: compute speaks protocol %u, headset %u. Update the older one."
#define UI_MSG_GAME_CODE "Game code differs (compute %08llx, headset %08llx): build both from the same game files."
#define UI_MSG_NO_ANSWER "No answer from %.47s."
#define UI_MSG_EXCHANGE "The save exchange with %.47s stopped."
#define UI_MSG_LOST "Lost %.47s. Its latest progress stays there and is offered when you connect again."
#define UI_MSG_NOT_FETCHED "The last save could not be fetched from %.47s. It stays there and is offered next time."
#define UI_MSG_SAVING "%.40s is still saving. Please wait..."
#define UI_MSG_NOT_STORED_THERE "The compute could not store your save. Nothing was changed on your headset."
#define UI_MSG_FILE_NOT_STORED "A save file from the compute could not be stored safely. Your headset's save is unchanged."
#define UI_MSG_SAVE_NOT_STORED "A save from the compute could not be stored safely. Your headset's save is unchanged."

#define UI_PANEL_ASK "the computer's game has\nprogress that is not saved.\n\nhold a: load this headset's\nsave (that progress is lost)\nhold b: play the computer's\ngame on\n\nno answer in 30 s:\nnothing is changed"
#define UI_PANEL_UNANSWERED "no answer: nothing was changed.\nthe computer's game goes on."
#define UI_PANEL_LOADING "the computer's game starts\nagain now with this\nheadset's save.\n\nwhat was not saved there\nis lost."

/* Break `in` into lines of at most `cols` characters, at spaces where there is one; nothing is left out unless `out` is too small. Returns the lines. */
static inline int ui_wrap(const char *in, int cols, char *out, size_t cap) {
    size_t n = 0;
    int lines = 1;
    if (!cap) return 0;
    while (*in && n + 2 < cap) {
        size_t len = strcspn(in, "\n");
        if (len > (size_t)cols) {
            size_t cut = (size_t)cols;
            while (cut > 0 && in[cut] != ' ') cut--;
            len = cut ? cut : (size_t)cols;
        }
        if (len > cap - 2 - n) len = cap - 2 - n;
        memcpy(out + n, in, len);
        n += len, in += len;
        if (*in == ' ' || *in == '\n') in++;
        else if (!*in) break;
        out[n++] = '\n';
        lines++;
    }
    out[n] = 0;
    return lines;
}

/* ---- the panel cannot be made: nobody can be asked or told anything. Never a black view with dead controls: the picture stays, the controls stay with the
 * game, and every question is answered "nothing is changed". */
typedef enum {
    UI_AS_USUAL = 0,   /* the panel works (or there is nothing to decide) */
    UI_ANSWER_KEEP,    /* the computer asks: answer "keep the computer's game", controls stay with the game */
    UI_TO_START        /* a question that must not be answered for them, or no computer to show: the start screen (which has its own menus), nothing changed */
} UiPanelRule;
static inline UiPanelRule ui_panel_rule(int panel_broken, int asking, int need_decision, int connected, double down_s) {
    if (!panel_broken) return UI_AS_USUAL;
    if (need_decision) return UI_TO_START;
    if (asking) return UI_ANSWER_KEEP;
    if (!connected && down_s > 15.0) return UI_TO_START;
    return UI_AS_USUAL;
}

/* ---- the computer: a headset's save is waiting to be loaded while a game is being played here. */
typedef enum {
    UI_SW_WAIT = 0,   /* asked, no answer yet */
    UI_SW_ASK,        /* ask now */
    UI_SW_KEEP,       /* this game goes on and the headset stays connected, playing it: its player said so, or nobody said anything for 30 s */
    UI_SW_DECLINE,    /* the person at the computer said "keep playing here": the headset is turned away */
    UI_SW_LOAD        /* yes: warn, then start again with the headset's save */
} UiSwitch;
/* told: LARECOMP_SSHD_STREAM_SWITCH (tests) or NULL; answer: 0 none, 1 yes, 2 no */
static inline UiSwitch ui_switch(const char *told, int answer, int by_headset, int asked, unsigned long long waited_ns) {
    if (answer == 1 || (told && !strcmp(told, "yes"))) return UI_SW_LOAD;
    if (told && !strcmp(told, "no")) return UI_SW_DECLINE;
    if (answer == 2) return by_headset ? UI_SW_KEEP : UI_SW_DECLINE;
    if (!asked) return UI_SW_ASK;
    return waited_ns > 30000000000ull ? UI_SW_KEEP : UI_SW_WAIT;
}
#endif
