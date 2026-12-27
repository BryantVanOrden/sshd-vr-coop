// The headset's start menu: see start_menu.h. Laid out in units of 1/1080 of the virtual screen's height, inside a centred column (the whole screen is in the lens's view;
// the column keeps the text away from its edges). Every choice is a big card: the controller's ray points and its trigger clicks, or the stick moves and A presses.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "multiplayer.h"
#include "osk.h"
#include "start_menu.h"

extern "C" {
#include "../rt.h"
#include "../settings.h"
#include "../coop/coop_world.h"
#include "../coop/coop_flags.h"
#include "../../sshd/coop/sshd_world_net.h"
#include "../../sshd/stream/saves_backup.h"
#include "../../sshd/stream/start_record.h"
const StartEnvTake *rt_start_env_take(void);   // runtime/paths.c
}
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
void menu_tabs_focus(bool first_tab);
extern "C" void menu_pad_new_page(void);
extern int g_menu_start_vr;

extern "C" void start_menu_take_over(void) {
    const StartEnvTake *t = rt_start_env_take();
    if (!t->player) return;
    settings_load();
    StartRecord r;
    start_record_load(START_RECORD_FILE, &r);
    if (r.taken) return;   // (from then on the menus rule)
    settings_apply_text(t->settings);
    if (t->rec.mode == START_SOLO) g_settings.coop_enable = false;
    settings_save();
    r = t->rec;
    r.taken = true;
    bool ok = start_record_save(START_RECORD_FILE, &r);
    LOG("[start] took over the older sshd.env: %s, save %s, settings:\n%s%s\n", r.mode == START_HOST ? "host" : r.mode == START_JOIN ? "join" : "alone", r.save, t->settings,
        ok ? "" : "(the record could NOT be written)");
}

namespace {

enum Page { HOME, SOLO, HOST, JOIN, JOINSET, WAIT, FETCH, ADDRESS, SETTINGS, QUIT, SHARED };
Page page;
char shared_dir[256];      // (SHARED: the save about to be played alone, and what is kept in it of the game the two play together)
SshdKeepInfo shared;
char shared_msg[200];
int focus_frames;          // the page's default card takes the stick's cursor for a few frames
bool had_games;            // (the join page: the first game to appear takes the selection)
bool play;
StartRecord rec;
StartSaveEntry saves[12];
int nsaves;
int host_role, join_role;
MpGame target;             // the game being joined (device_id 0: a typed address)
char typed[80];
double since, found_at;
float fetch_prog;
char fetch_msg[200];
bool fetch_failed;

float U;                   // one unit in pixels
ImFont *F_small, *F_menu, *F_title;

const ImU32 GOLD = IM_COL32(238, 198, 92, 255), GOLD_HI = IM_COL32(255, 230, 142, 255), IVORY = IM_COL32(246, 241, 227, 255), MUTED = IM_COL32(186, 196, 186, 255),
            TEAL = IM_COL32(120, 222, 212, 255);

const char *who(int role) { return role ? "Zelda" : "Link"; }

void list_saves() {
    static StartSaveEntry all[64];
    const char *dev = getenv("LARECOMP_SHOW_ALL_SAVES");
    int n = start_save_list(".", all, 64);
    nsaves = 0;
    for (int i = 0; i < n && nsaves < 12; i++)
        if ((dev && atoi(dev)) || start_save_is_players(all[i].dir) || !strcmp(all[i].dir, rec.save)) saves[nsaves++] = all[i];
}

void go_to(Page p) {
    menu_pad_new_page();
    page = p;
    focus_frames = 4;
    since = ImGui::GetTime();
    found_at = 0;
    had_games = false;
    if (p == HOME || p == SOLO || p == HOST || p == JOINSET) list_saves();
    if (p == JOIN || p == WAIT) mp_lobby_open();
    if (p == SETTINGS) menu_tabs_focus(true);
}

void text(ImFont *f, float size, ImVec2 at, ImU32 col, const char *t, float wrap = 0) {
    ImGui::GetWindowDrawList()->AddText(f, size * U, at, col, t, NULL, wrap);
}
void text_mid(ImFont *f, float size, float cx, float y, ImU32 col, const char *t) {
    ImVec2 s = f->CalcTextSizeA(size * U, FLT_MAX, 0, t);
    text(f, size, ImVec2(cx - s.x * 0.5f, y), col, t);
}

// A card. def: the page's default. chosen: the selected one of a set. x, y, w, h in units from the screen's left / top.
bool card(const char *id, float x, float y, float w, float h, const char *title, const char *sub = NULL, const char *sub2 = NULL, bool def = false, bool chosen = false,
          float tsize = 52) {
    ImVec2 o = ImGui::GetWindowPos(), a(o.x + x * U, o.y + y * U - ImGui::GetScrollY()), b(a.x + w * U, a.y + h * U);
    ImGui::SetCursorScreenPos(a);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w * U, h * U), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (def && focus_frames > 0) {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
    }
    if (ImGui::IsItemHovered()) {   // (one selection: it follows the pointer)
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
    }
    bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible && !ImGui::IsAnyItemHovered());
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, hot ? IM_COL32(56, 74, 62, 250) : chosen ? IM_COL32(74, 58, 20, 250) : IM_COL32(24, 40, 44, 245), 16 * U);
    dl->AddRect(a, b, hot ? GOLD_HI : chosen ? GOLD : IM_COL32(238, 198, 92, 80), 16 * U, 0, (hot ? 5.0f : chosen ? 3.0f : 1.5f) * U);
    float total = tsize + (sub ? 40 : 0) + (sub2 ? 36 : 0), ty = a.y + (h - total) * 0.5f * U;
    dl->PushClipRect(a, b, true);
    text_mid(F_menu, tsize, (a.x + b.x) * 0.5f, ty, hot ? GOLD_HI : IVORY, title);
    ty += (tsize + 4) * U;
    if (sub) text_mid(F_small, 34, (a.x + b.x) * 0.5f, ty, chosen || hot ? IVORY : MUTED, sub), ty += 38 * U;
    if (sub2) text_mid(F_small, 30, (a.x + b.x) * 0.5f, ty, TEAL, sub2);
    dl->PopClipRect();
    return pressed;
}

// ------------------------------------------------------------------ starting
void remember(int mode, int role, const char *save, const char *partner, const char *addr) {
    bool taken = rec.taken;
    StartRecord r;
    memset(&r, 0, sizeof r);
    r.mode = mode, r.role = role, r.taken = taken;
    snprintf(r.save, sizeof r.save, "%s", save);
    snprintf(r.partner, sizeof r.partner, "%s", partner ? partner : "");
    snprintf(r.addr, sizeof r.addr, "%.*s", (int)(addr ? strcspn(addr, ":") : 0), addr ? addr : "");
    if (!start_record_save(START_RECORD_FILE, &r)) LOG("[start] cannot write %s\n", START_RECORD_FILE);
    rec = r;
}

void start_game(int mode, int role, const char *save_dir, const char *partner, const char *addr) {
    std::string save = save_dir;   // (may point into rec, which is rewritten)
    std::string mate = partner ? partner : "", at = addr ? addr : "";
    mp_lobby_close();
    if (mode == START_HOST) mp_start_host(role);
    else if (mode == START_JOIN) mp_join_own(at.c_str(), role);
    else {
        mp_clear_run_env();
        mp_run_env("LARECOMP_COOP", NULL);
        g_settings.coop_enable = false;
    }
    mkdir(save.c_str(), 0775);
    mp_run_env("LARECOMP_SAVE_DIR", save.c_str());
    remember(mode, role, save.c_str(), mate.c_str(), at.c_str());
    settings_save();
    LOG("[start] %s as %s, save %s%s%s\n", mode == START_HOST ? "hosting" : mode == START_JOIN ? "joining" : "playing alone", who(role), save.c_str(), at.empty() ? "" : ", host at ",
        at.c_str());
    play = true;
}

void go_to(Page p);
// Play alone. When the two got further together than this save's own game, the player chooses which one to go on with (sshd/docs/coop-world-save.md).
void start_solo(const char *dir) {
    snprintf(shared_dir, sizeof shared_dir, "%s", dir);
    shared_msg[0] = 0;
    if (sshd_keep_info(shared_dir, &shared) && sshd_keep_is_further(&shared)) go_to(SHARED);
    else start_game(START_SOLO, 0, dir, NULL, NULL);
}
void start_shared() {
    char how[160], v[8];
    int slot = -1;
    if (!saves_backup_make("before-shared", false)) { snprintf(shared_msg, sizeof shared_msg, "Your saves could not be backed up, so nothing was changed."); return; }
    if (sshd_keep_use(shared_dir, g_settings.player_name[0] ? g_settings.player_name : "Player", g_settings.player_look ? 1 : 0, &slot, how, sizeof how)) {
        snprintf(shared_msg, sizeof shared_msg, "That did not work: %.120s", how);
        return;
    }
    coop_flags_adv_carry_mark(shared_dir, shared.mark);
    LOG("[start] going on alone from the shared adventure kept in %s: story step %d (own game: %d), file %d; %s\n", shared_dir, shared.their_step, shared.my_step, slot, how);
    start_game(START_SOLO, 0, shared_dir, NULL, NULL);
    snprintf(v, sizeof v, "%d", slot);
    mp_run_env("LARECOMP_AUTOLOAD", v);
}

void start_stream() {
    mp_lobby_close();
    mp_clear_run_env();
    mp_run_env("LARECOMP_SSHD_STREAM", "client");
    const char *save = rec.save[0] ? rec.save : nsaves ? saves[0].dir : "save";
    mp_run_env("LARECOMP_SAVE_DIR", save);
    play = true;
}

// ------------------------------------------------------------------ pages
bool back_key() {
    return !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !ui_text_busy() &&
           (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));
}

void header(const char *title, float cx) { text_mid(F_menu, 62, cx, ImGui::GetWindowPos().y + 78 * U, GOLD_HI, title); }

// "Faron Woods, 6 hearts" and "Mon 21 Dec, 22:41". Folders are never named to a player: of rows that would read the same, the ones besides the first are called copies
// (the first: the last played one, else the first in the list). copies = false: no such mark (the Continue button). LARECOMP_SHOW_ALL_SAVES=1 names the folders.
void save_line(const char *dir, const StartSave &s, char *a, size_t na, char *b, size_t nb, bool copies = true) {
    char when[48];
    start_save_text(&s, a, na, when, sizeof when);
    const char *dev = getenv("LARECOMP_SHOW_ALL_SAVES");
    int copy = 0;
    if (copies && strcmp(dir, rec.save)) {
        bool before = true;   // (rows above this one; the last played row counts wherever it is)
        for (int i = 0; i < nsaves; i++) {
            const bool self = !strcmp(saves[i].dir, dir);
            if (self) { before = false; continue; }
            if (!before && strcmp(saves[i].dir, rec.save)) continue;
            char a2[96], w2[48];
            start_save_text(&saves[i].s, a2, sizeof a2, w2, sizeof w2);
            if (!strcmp(a, a2) && !strcmp(when, w2)) copy++;
        }
    }
    if (!strncmp(dir, "coop/", 5)) {
        std::string n = dir + 5;
        size_t cut = n.rfind('-');
        if (cut != std::string::npos) n.resize(cut);
        snprintf(b, nb, "%s  -  in %s's world", when, n.c_str());
    } else
        snprintf(b, nb, "%s", when);
    size_t len = strlen(b);
    if (dev && atoi(dev)) snprintf(b + len, nb - len, "  -  folder %s", dir);
    else if (copy == 1) snprintf(b + len, nb - len, "  -  copy");
    else if (copy > 1) snprintf(b + len, nb - len, "  -  copy %d", copy);
}

// The save cards from y down (a scrolling list). Returns the picked folder, or "".
std::string save_list(float x, float y, float w, float h, bool focus_first) {
    std::string picked;
    ImVec2 o = ImGui::GetWindowPos();
    ImGui::SetCursorScreenPos(ImVec2(o.x + x * U, o.y + y * U));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##saves", ImVec2(w * U, h * U), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    float yy = 4;
    int last = -1;
    for (int i = 0; i < nsaves; i++)
        if (!strcmp(saves[i].dir, rec.save)) last = i;
    // The list opens on a whole card (the default about in the middle): a card cut in half at the top read as lying over the line above it.
    const float def_top = yy + 120.0f * (last < 0 ? 0 : last);
    float top = yy;
    while (def_top - top > (h - 140) * 0.5f) top += 120;   // (the rows above the default are all 120)
    const bool place = focus_first && focus_frames > 0;
    if (place) ImGui::SetScrollY((top - 4) * U);
    for (int i = 0; i < nsaves; i++) {
        char a[96], b[128], id[24];
        save_line(saves[i].dir, saves[i].s, a, sizeof a, b, sizeof b);
        snprintf(id, sizeof id, "##s%d", i);
        const bool def = focus_first && i == (last < 0 ? 0 : last);
        if (card(id, 4, yy, w - 30, i == last ? 140 : 108, a, b, i == last ? "last played" : NULL, def, false, 44)) picked = saves[i].dir;
        yy += i == last ? 152 : 120;
    }
    if (card("##new", 4, yy, w - 30, 100, "New game", NULL, NULL, focus_first && !nsaves, false, 44)) {
        char d[64];
        if (start_new_save_dir(".", d, sizeof d)) picked = d;
    }
    // (room under the last card, so that the scroll above is not cut short at the list's end)
    const float end = yy + 100, want = focus_first && nsaves ? top - 4 + h : 0;
    ImGui::SetCursorScreenPos(ImVec2(o.x + x * U, ImGui::GetWindowPos().y + end * U - ImGui::GetScrollY()));
    ImGui::Dummy(ImVec2(1, (want > end ? want - end : 4) * U));
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    return picked;
}

void role_cards(float x, float y, float w, int *role, const char *host_is) {
    for (int i = 0; i < 2; i++) {
        char t[64];
        snprintf(t, sizeof t, "%s%s", who(i), *role == i ? "  (you)" : "");
        if (card(i ? "##zelda" : "##link", x + i * (w / 2 + 8), y, w / 2 - 8, 96, t, host_is && !strcmp(host_is, who(i)) ? "the host's character" : NULL, NULL, false, *role == i, 44))
            *role = i;
    }
}

}  // namespace

bool start_menu_wanted(bool on_headset) {
    static int forced = -1;
    if (forced < 0) { const char *e = getenv("LARECOMP_START_MENU"); forced = e ? atoi(e) : -2; }
    return forced == -2 ? on_headset : forced != 0;
}

void start_menu_enter(void) {
    play = false;
    mp_clear_run_env();
    start_record_load(START_RECORD_FILE, &rec);
    menu_pad_new_page();
    page = HOME;
    focus_frames = 30;   // (the headset's first frames are dropped while the session starts)
    list_saves();
}

bool start_menu_draw(ImVec2 ds, ImFont *small_font, ImFont *menu_font, ImFont *title_font) {
    F_small = small_font, F_menu = menu_font, F_title = title_font;
    U = ds.y / 1080.0f;
    const float W = 1240, X = (ds.x / U - W) * 0.5f, cx = ImGui::GetWindowPos().x + ds.x * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 o = ImGui::GetWindowPos();
    dl->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(4, 10, 14, 150));
    ImVec2 pa(o.x + (X - 40) * U, o.y + 44 * U), pb(o.x + (X + W + 40) * U, o.y + 1036 * U);
    dl->AddRectFilled(pa, pb, IM_COL32(13, 23, 26, 242), 22 * U);
    dl->AddRect(pa, pb, IM_COL32(238, 198, 92, 130), 22 * U, 0, 2.5f * U);
    const bool B = back_key();
    Page was = page;
    auto back_card = [&](Page to) {
        if (card("##back", X, 68, 190, 80, "Back", NULL, NULL, false, false, 40) || (B && page == was)) go_to(to);
    };

    if (page == HOME) {
        text_mid(F_title, 80, cx, o.y + 70 * U, GOLD_HI, "Skyward Sword");
        if (g_settings.player_name[0]) {
            char n[64];
            snprintf(n, sizeof n, "You are %s", g_settings.player_name);
            text_mid(F_small, 32, cx, o.y + 160 * U, MUTED, n);
        }
        StartRecord c = rec;
        if (c.mode == START_NONE && nsaves) c.mode = START_SOLO, snprintf(c.save, sizeof c.save, "%s", saves[0].dir);
        float y = 210;
        if (c.mode != START_NONE) {
            char whos[96], a[96], b[128], line[240];
            StartSave s;
            start_save_read(c.save, &s);
            start_who_text(&c, whos, sizeof whos);
            save_line(c.save, s, a, sizeof a, b, sizeof b, false);
            snprintf(line, sizeof line, "%s  -  %s", a, b);
            if (card("##cont", X, y, W, 200, "Continue", whos, line, true, false, 72)) {
                if (c.mode == START_JOIN) rec = c, join_role = c.role, go_to(WAIT);
                else if (c.mode == START_SOLO) start_solo(c.save);
                else start_game(c.mode, c.role, c.save, c.partner, NULL);
            }
            y += 218;
        }
        const float w2 = (W - 18) / 2;
        if (card("##solo", X, y, w2, 150, "Play alone", "Pick a save", NULL, c.mode == START_NONE)) go_to(SOLO);
        if (card("##host", X + w2 + 18, y, w2, 150, "Host a game", "Your partner joins you")) host_role = rec.mode ? rec.role : g_settings.player_look, go_to(HOST);
        y += 168;
        if (card("##join", X, y, w2, 150, "Join a game", "Find your partner's game")) go_to(JOIN);
        if (card("##set", X + w2 + 18, y, w2, 150, "Settings", "Picture, sound, VR, controls, co-op")) go_to(SETTINGS);
        y += 168;
        if (card("##stream", X, y, W, 104, "Play from a PC or phone", "It runs the game, this headset shows it", NULL, false, false, 40)) start_stream();
        text(F_small, 32, ImVec2(o.x + X * U, o.y + 966 * U), GOLD, "In the game: hold the left X button for the menu");
        if (card("##quit", X + W - 190, 946, 190, 72, "Quit", NULL, NULL, false, false, 38)) go_to(QUIT);
    } else if (page == QUIT) {
        header("Close the game?", cx);
        text_mid(F_small, 38, cx, o.y + 300 * U, MUTED, "Your saves stay as they are.");
        if (card("##no", X + 100, 440, 500, 150, "Stay", NULL, NULL, true) || B) go_to(HOME);
        if (card("##yes", X + 640, 440, 500, 150, "Close")) exit(0);
    } else if (page == SOLO) {
        header("Play alone", cx);
        std::string d = save_list(X + 120, 200, W - 240, 800, true);
        if (!d.empty()) start_solo(d.c_str());
        back_card(HOME);
    } else if (page == SHARED) {
        header("You two got further together", cx);
        char a[120], b[120];
        text_mid(F_small, 36, cx, o.y + 250 * U, MUTED, "Which game do you want to play? You keep your own items either way.");
        snprintf(a, sizeof a, "Next in the story: %s", sshd_story_step_name(shared.their_step));
        snprintf(b, sizeof b, shared.my_step >= 0 ? "Next in the story: %s" : "No game yet", sshd_story_step_name(shared.my_step));
        if (card("##shared", X + 120, 340, W - 240, 170, "Go on from our game", a, "Your own save is backed up first", true)) start_shared();
        if (card("##own", X + 120, 534, W - 240, 150, "Go on from my own save", b)) start_game(START_SOLO, 0, shared_dir, NULL, NULL);
        if (shared_msg[0]) text_mid(F_small, 34, cx, o.y + 730 * U, IVORY, shared_msg);
        back_card(HOME);
    } else if (page == HOST) {
        header("Host a game", cx);
        role_cards(X + 120, 180, W - 240, &host_role, NULL);
        text_mid(F_small, 34, cx, o.y + 296 * U, MUTED, "Pick the save to start. Your partner can join at any time.");
        std::string d = save_list(X + 120, 376, W - 240, 634, true);
        if (!d.empty()) start_game(START_HOST, host_role, d.c_str(), rec.mode >= START_HOST && rec.role == host_role ? rec.partner : NULL, NULL);
        back_card(HOME);
    } else if (page == JOIN) {
        header("Join a game", cx);
        MpGame games[6];
        int n = mp_lobby_games(games, 4);
        if (n && !had_games) focus_frames = 4;
        had_games = n > 0;
        float y = 210;
        if (!n) {
            static const char *const d[] = {"", ".", "..", "..."};
            char t[64];
            snprintf(t, sizeof t, "Looking for games on this Wi-Fi%s", d[(int)(ImGui::GetTime() * 2) % 4]);
            text_mid(F_menu, 46, cx, o.y + 260 * U, IVORY, t);
            text_mid(F_small, 34, cx, o.y + 340 * U, MUTED, "Your partner picks \"Host a game\" (or Continue) first.");
            if (ImGui::GetTime() - since > 12) text_mid(F_small, 34, cx, o.y + 390 * U, MUTED, "Both headsets must be on the same Wi-Fi.");
            y = 460;
        }
        for (int i = 0; i < n; i++) {
            char t[64], s[96], id[24];
            snprintf(t, sizeof t, "%s's game", games[i].host_name);
            snprintf(s, sizeof s, "Playing %s, on a %s%s", who(games[i].host_look), games[i].model, games[i].full ? " - someone is in it" : "");
            snprintf(id, sizeof id, "##g%d", i);
            if (card(id, X + 120, y, W - 240, 132, t, s, NULL, i == 0)) target = games[i], join_role = !games[i].host_look, go_to(JOINSET);
            y += 148;
        }
        if (rec.mode == START_JOIN) {
            char t[64];
            snprintf(t, sizeof t, "Wait for %s's game", rec.partner[0] ? rec.partner : "your partner");
            if (card("##wait", X + 120, 720, W - 240, 110, t, "as last time", NULL, !n, false, 44)) join_role = rec.role, go_to(WAIT);
        }
        if (card("##addr", X + 120, 850, W - 240, 100, "Not in the list? Type the address", NULL, NULL, !n && rec.mode != START_JOIN, false, 40)) go_to(ADDRESS);
        back_card(HOME);
    } else if (page == ADDRESS) {
        header("The host's address", cx);
        text_mid(F_small, 34, cx, o.y + 220 * U, MUTED, "Four numbers with dots, from the host's Wi-Fi settings.");
        ImGui::SetCursorScreenPos(ImVec2(o.x + (X + 300) * U, o.y + 300 * U));
        ImGui::SetNextItemWidth((W - 600) * U);
        ui_input_text("##typed", typed, sizeof typed, 0, "192.168.1.20", "Host's address");
        if (card("##addrgo", X + 300, 400, W - 600, 130, "Next", NULL, NULL, true) && typed[0]) {
            memset(&target, 0, sizeof target);
            snprintf(target.addr, sizeof target.addr, "%s", typed);
            join_role = rec.mode == START_JOIN ? rec.role : g_settings.player_look;
            go_to(JOINSET);
        }
        back_card(JOIN);
    } else if (page == JOINSET) {
        char t[96];
        const char *host = target.host_name[0] ? target.host_name : NULL;
        if (host) snprintf(t, sizeof t, "Join %s's game", host);
        else snprintf(t, sizeof t, "Join the game at %s", target.addr);
        header(t, cx);
        role_cards(X + 120, 180, W - 240, &join_role, host ? who(target.host_look) : NULL);
        snprintf(t, sizeof t, "Take %s's place in the story", host ? host : "the host");
        if (card("##place", X + 120, 296, W - 240, 132, t, "Their world comes to you; your own items stay yours", NULL, false, false, 44)) {
            fetch_failed = false, fetch_prog = 0, fetch_msg[0] = 0;
            go_to(FETCH);
            if (!mp_join_begin(target.addr, target.host_name, target.device_id, join_role)) fetch_failed = true, snprintf(fetch_msg, sizeof fetch_msg, "Could not start.");
        }
        text_mid(F_small, 34, cx, o.y + 446 * U, MUTED, "Or play on your own save:");
        std::string d = save_list(X + 120, 512, W - 240, 500, true);
        if (!d.empty()) {
            if (target.device_id) start_game(START_JOIN, join_role, d.c_str(), target.host_name, target.addr);
            else {   // a typed address: wait until it is there
                remember(START_JOIN, join_role, d.c_str(), "", target.addr);
                go_to(WAIT);
            }
        }
        back_card(JOIN);
    } else if (page == WAIT) {
        const char *mate = rec.partner[0] ? rec.partner : "your partner";
        MpGame games[6];
        int n = mp_lobby_games(games, 4);
        const char *names[6], *addrs[6];
        for (int i = 0; i < n; i++) names[i] = games[i].host_name, addrs[i] = games[i].addr;
        int match = start_host_pick(&rec, names, addrs, n);
        char t[96];
        if (match >= 0) {
            if (!found_at) found_at = ImGui::GetTime();
            snprintf(t, sizeof t, "Found %s's game", games[match].host_name);
        } else
            found_at = 0, snprintf(t, sizeof t, "Waiting for %s's game", mate);
        header(t, cx);
        if (match >= 0) text_mid(F_small, 38, cx, o.y + 220 * U, TEAL, "Joining...");
        else {
            text_mid(F_small, 38, cx, o.y + 220 * U, IVORY, "It starts by itself as soon as their game is up.");
            if (ImGui::GetTime() - since > 15) {
                char l[200];
                snprintf(l, sizeof l, "Not seen yet. Is their game running, on the same Wi-Fi?");
                text_mid(F_small, 34, cx, o.y + 280 * U, MUTED, l);
            }
        }
        if (card("##now", X + 120, 360, W - 240, 150, "Start now", "You play; you meet when their game is up", NULL, true))
            start_game(START_JOIN, join_role, rec.save, rec.partner, match >= 0 ? games[match].addr : rec.addr);
        float y = 540;
        for (int i = 0; i < n && match < 0 && i < 2; i++) {   // another game is up: offered, never taken by itself
            char l[96], id[24];
            snprintf(l, sizeof l, "Join %s's game instead", games[i].host_name);
            snprintf(id, sizeof id, "##o%d", i);
            if (card(id, X + 120, y, W - 240, 100, l, NULL, NULL, false, false, 40)) start_game(START_JOIN, join_role, rec.save, games[i].host_name, games[i].addr);
            y += 116;
        }
        if (match < 0 && card("##chg", X + 120, 850, W - 240, 100, "Pick another game or address", NULL, NULL, false, false, 40)) go_to(JOIN);
        back_card(HOME);
        if (page == WAIT && match >= 0 && !play && ImGui::GetTime() - found_at > 1.2) start_game(START_JOIN, join_role, rec.save, games[match].host_name, games[match].addr);
    } else if (page == FETCH) {
        const char *host = target.host_name[0] ? target.host_name : "the host";
        char t[96];
        snprintf(t, sizeof t, "Getting %s's world", host);
        header(fetch_failed ? "Could not get the world" : t, cx);
        if (!fetch_failed) {
            int st = mp_join_poll(&fetch_prog, fetch_msg, sizeof fetch_msg);
            ImVec2 a(o.x + (X + 120) * U, o.y + 380 * U), b(o.x + (X + W - 120) * U, o.y + 420 * U);
            dl->AddRectFilled(a, b, IM_COL32(255, 255, 255, 30), 20 * U);
            if (fetch_prog > 0) dl->AddRectFilled(a, ImVec2(a.x + (b.x - a.x) * fetch_prog, b.y), GOLD, 20 * U);
            if (st == COOP_FETCH_DONE) {
                mp_join_finish();
                const char *d = getenv("LARECOMP_SAVE_DIR");
                remember(START_JOIN, join_role, d ? d : "save", target.host_name, target.addr);
                settings_save();
                play = true;
            } else if (st == COOP_FETCH_FAILED)
                fetch_failed = true;
        }
        text(F_small, 38, ImVec2(o.x + (X + 120) * U, o.y + 240 * U), fetch_failed ? GOLD : IVORY, fetch_msg[0] ? fetch_msg : "Connecting...", (W - 240) * U);
        if (fetch_failed && card("##again", X + 120, 520, W - 240, 140, "Try again", NULL, NULL, true)) {
            fetch_failed = !mp_join_begin(target.addr, target.host_name, target.device_id, join_role);
            fetch_msg[0] = 0, fetch_prog = 0;
        }
        if (card("##cancel", X + 120, fetch_failed ? 680 : 520, W - 240, 110, "Cancel", "Nothing of yours is changed", NULL, !fetch_failed, false, 44) || B) {
            mp_join_cancel();
            go_to(JOIN);
        }
    } else if (page == SETTINGS) {
        header("Settings", cx);
        ImGui::SetCursorScreenPos(ImVec2(o.x + X * U, o.y + 160 * U));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##startset", ImVec2(W * U, 860 * U), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
        const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
        const float was_scale = F_menu->Scale;
        F_menu->Scale = was_scale * 36.0f * U / (F_menu->FontSize * was_scale);   // (rows of 36 units)
        ImGui::PushFont(F_menu);
        g_menu_start_vr = 1;
        menu_tabs_draw(U * 1.2f, F_menu, F_menu, false, NULL);
        g_menu_start_vr = 0;
        ImGui::PopFont();
        F_menu->Scale = was_scale;
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (card("##back", X, 68, 190, 80, "Back", NULL, NULL, false, false, 40) || (B && !popup)) {
            settings_save();
            go_to(HOME);
        }
    }
    if (focus_frames > 0 && page == was) focus_frames--;
    if (play) mp_lobby_close();
    return play;
}
