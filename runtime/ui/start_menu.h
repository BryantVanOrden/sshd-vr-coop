// The headset's start menu (runtime/ui/start_menu.mm), drawn by the start screen (launcher.mm) before the game boots: Continue, Play alone, Host a game, Join a game,
// Settings, Play from a PC or phone. It sets this run's switches (multiplayer.h) and remembers the game (sshd/stream/start_record.h).
#pragma once
#include "imgui.h"

bool start_menu_wanted(bool on_headset);   // the headset, or LARECOMP_START_MENU=1 (tests on a PC)
void start_menu_enter(void);               // each time the start screen comes up
// One frame, inside the start screen's full-screen window. true: start the game now.
bool start_menu_draw(ImVec2 ds, ImFont *small_font, ImFont *menu_font, ImFont *title_font);
extern "C" void start_menu_take_over(void);   // main.c, once per launch: an older sshd.env's player choices into the settings and "Continue"
