// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <vector>

#include "press_gate.h"
#include "imgui.h"
#include "option_rows.h"
#include "opt_fit.h"
#include "env_lock.h"
#include "../xr/xr_vrcfg.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
#endif
void treadmill_rows(void);  // plan_tab.mm: which KAT treadmill walks this player

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "../perfmon.h"
#include "../paths.h"
#include "menu.h"
extern "C" bool input_free_cam_active(void);  // runtime/hle/input.c: free camera session toggle
void input_reset(void);
void input_mouse_update(void *window, bool playing);
void save_editor_draw(float scale);  // save_editor.mm
extern "C" int game_in_play(void);  // hle/warp.c
void save_editor_on_open(void);
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
extern "C" void touch_overlay_render(float display_w, float display_h, float scale);
extern "C" bool touch_overlay_wanted(void);
bool android_export_saves(char *status, size_t status_sz);
bool android_import_saves(char *status, size_t status_sz);
#endif
void rando_tab_draw(float scale);
bool warp_tab_draw(float scale);  // warp_tab.mm: true when a warp started
extern "C" void cheats_draw(float scale);  // cheats.mm
extern "C" void difficulty_rows(void);  // difficulty.mm
extern "C" void loftwing_rows(void);    // difficulty.mm
extern "C" void drop_rows(void);        // difficulty.mm
extern "C" void link_rows(void);        // difficulty.mm
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};

// Zelda & Loftwing amiibo (runtime/services/nfp.c): the player loads their own figure's dump once; then Fi's
// "Use amiibo" recognises it. The file dialog opens on the main thread (macOS: AppKit panels only work there - from the
// render thread it aborted) and answers on another; the pick is handled on the menu's next frame.
extern "C" bool amiibo_loaded(void);
extern "C" bool amiibo_import(const char *path, char *msg, size_t cap);
static pthread_mutex_t amiibo_lock = PTHREAD_MUTEX_INITIALIZER;
static char amiibo_pick[1024], amiibo_msg[160];
static std::atomic<bool> g_amiibo_dialog{false};  // (opened on the main thread: menu_apply_window_requests)

static void SDLCALL amiibo_picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&amiibo_lock);
    snprintf(amiibo_pick, sizeof amiibo_pick, "%s", files[0]);
    pthread_mutex_unlock(&amiibo_lock);
}


struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

extern "C" bool xr_view_stereo(void);   // runtime/xr/xr_view.c
extern "C" bool xr_view_menu_card(void);
extern "C" int xr_view_state_int(void);
void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        save_editor_on_open();
        if (xr_view_stereo()) {   // (VR: the VR tab first; the first-time hint is done)
            extern int g_tab_request_ext;
            g_tab_request_ext = 13;
            if (!g_settings.vr_menu_hint_seen) g_settings.vr_menu_hint_seen = true;
        }
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// Nintendo layout: the right face button (A) confirms, the bottom one (B) goes back.
static ImGuiKey key_from_pad(Uint8 b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceDown;   // activate
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceRight; // cancel / back
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }
extern "C" void menu_toggle(void) { set_open(!g_open.load()); }
extern "C" bool menu_keyboard_up(void) { return g_kbd.load() == 1; }
static bool g_card_pass;   // VR: this menu_render call draws the menu alone for the hand card (device.c xr_present_card); every other call leaves the open menu out

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
#if defined(__ANDROID__)
                               (e->key.scancode == SDL_SCANCODE_AC_BACK && !g_open.load()) ||
#endif
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F10 && !typing) {  // performance overlay: off, FPS, full
            g_settings.perf_overlay = (g_settings.perf_overlay + 1) % 3;
            settings_save();
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && (e->key.scancode == SDL_SCANCODE_ESCAPE
#if defined(__ANDROID__)
                     || e->key.scancode == SDL_SCANCODE_AC_BACK
#endif
        )) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        {   // A pasted text (a join code, a name) arrives whole in one event: queued in pieces that fit a QEvent's text, cut only
            // between UTF-8 characters (it was cut at 31 bytes before)
            const char *t = e->text.text;
            while (t && *t) {
                size_t n = strlen(t), take = n < sizeof(QEvent::text) - 1 ? n : sizeof(QEvent::text) - 1;
                while (take > 0 && take < n && ((unsigned char)t[take] & 0xC0) == 0x80) take--;  // (not inside a character)
                if (!take) break;
                QEvent q = {};
                q.kind = QEvent::TEXT;
                memcpy(q.text, t, take);
                push(q);
                t += take;
            }
        }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (down && !typing && ((back_down && start_down) || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
#if defined(__ANDROID__)
    bool want_text = false;  // (the menu and the name entry have their own on-screen keyboard (osk.mm): the system one only covered the menu)
#else
    bool want_text = capturing();
#endif
    input_mouse_update(w, true);
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    static bool first = true;
#if defined(__ANDROID__)
    if (first) SDL_SendAndroidMessage(0x8002, g_is_skyward ? g_settings.frame_rate : 60);
#endif
    if (first || g_want_fullscreen_apply.exchange(false)) {
        first = false;
        SDL_SetWindowFullscreen(w, g_settings.fullscreen);
    }
    if (g_amiibo_dialog.exchange(false)) {
        static const SDL_DialogFileFilter f[] = {{"amiibo dump", "bin"}};
        SDL_ShowOpenFileDialog(amiibo_picked, NULL, w, f, 1, NULL, false);
    }
}

// ------------------------------------------------------------------ render thread
// Performance overlay (F10, Settings > Video), in the style of MangoHud and of Savage Wind Recomp's (MIT): the game's
// frame rate and frame times, and the machine's load, memory and temperatures (runtime/perfmon.c). Numbers the
// platform doesn't give read "-". FPS mode keeps the old corner counter's size.
static void perf_cell(const char *fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) ImGui::TextDisabled("-");
    else ImGui::Text(fmt, v);
}

#if defined(__ANDROID__)
#include <dlfcn.h>
typedef void* (*pfn_AThermal_acquireManager)(void);
typedef int (*pfn_AThermal_getCurrentThermalStatus)(void*);
typedef void (*pfn_AThermal_releaseManager)(void*);

static const char *android_get_thermal_str(void) {
    static void *libandroid = NULL;
    static pfn_AThermal_acquireManager acquire_mgr = NULL;
    static pfn_AThermal_getCurrentThermalStatus get_status = NULL;
    static pfn_AThermal_releaseManager release_mgr = NULL;
    static bool init_tried = false;

    if (!init_tried) {
        init_tried = true;
        libandroid = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (libandroid) {
            acquire_mgr = (pfn_AThermal_acquireManager)dlsym(libandroid, "AThermal_acquireManager");
            get_status = (pfn_AThermal_getCurrentThermalStatus)dlsym(libandroid, "AThermal_getCurrentThermalStatus");
            release_mgr = (pfn_AThermal_releaseManager)dlsym(libandroid, "AThermal_releaseManager");
        }
    }

    if (!acquire_mgr || !get_status || !release_mgr) return NULL;

    void *mgr = acquire_mgr();
    if (!mgr) return NULL;
    int status = get_status(mgr);
    release_mgr(mgr);

    switch (status) {
        case 0: return "Cool";
        case 1: return "Warm";
        case 2: return "Throttling";
        case 3: return "Severe Hot";
        case 4: return "Critical Hot";
        case 5: return "Emergency";
        default: return NULL;
    }
}
#endif

// "Preparing shaders N/M": the shader prewarm (runtime/nvn/vulkan/exec_prep.inc) while it runs. F10 or the Skip button end it.
extern "C" bool shader_prep_active(void);
extern "C" void shader_prep_progress(int *done, int *total);
extern "C" void shader_prep_skip(void);
static void shader_prep_overlay_draw(ImGuiIO &io, float scale) {
    int done = 0, total = 0;
    shader_prep_progress(&done, &total);
    ImGui::SetNextWindowPos(ImVec2(16 * scale, io.DisplaySize.y - 16 * scale), 0, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8 * scale, 4 * scale));
    ImGui::Begin("##shaderprep", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav |
                                           ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::SetWindowFontScale(0.65f);
    ImGui::Text("Preparing shaders %d/%d", done, total);
    ImGui::SameLine();
    if (ImGui::SmallButton("Skip")) shader_prep_skip();
    ImGui::End();
    ImGui::PopStyleVar();
}

static void perf_overlay_draw(ImGuiIO &io, float scale) {
    PerfStats s;
    perfmon_snapshot(&s);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(g_settings.perf_overlay == PERF_FPS ? 0.45f : 0.6f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6 * scale, 2 * scale));
    ImGui::Begin("##perf", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    if (g_settings.perf_overlay == PERF_FPS) {
        ImGui::SetWindowFontScale(0.65f);
#if defined(__ANDROID__)
        int sec = -1, pct = -1;
        SDL_PowerState pwr = SDL_GetPowerInfo(&sec, &pct);
        const char *thm = android_get_thermal_str();
        if (pct >= 0) {
            if (thm) {
                ImGui::Text("%.0f  %.1f ms  |  BAT %d%%%s  |  %s", s.fps, s.frame_ms_avg, pct,
                            pwr == SDL_POWERSTATE_CHARGING ? "+" : "", thm);
            } else {
                ImGui::Text("%.0f  %.1f ms  |  BAT %d%%%s", s.fps, s.frame_ms_avg, pct,
                            pwr == SDL_POWERSTATE_CHARGING ? "+" : "");
            }
        } else {
            if (thm) {
                ImGui::Text("%.0f  %.1f ms  |  %s", s.fps, s.frame_ms_avg, thm);
            } else {
                ImGui::Text("%.0f  %.1f ms", s.fps, s.frame_ms_avg);
            }
        }
#else
        ImGui::Text("%.0f  %.1f ms", s.fps, s.frame_ms_avg);
#endif
        ImGui::End();
        ImGui::PopStyleVar();
        return;
    }
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
                 fps_c(0.95f, 0.95f, 0.95f, 1);
    if (ImGui::BeginTable("##perft", 5, ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableNextColumn(); ImGui::TextColored(gpu_c, "GPU");
        perf_cell("%.0f%%", s.gpu_pct); perf_cell("%.0f C", s.gpu_temp_c); perf_cell("%.0f W", s.gpu_power_w);
        perf_cell("%.0f MHz", s.gpu_clock_mhz);
        ImGui::TableNextColumn(); ImGui::TextColored(gpu_c, "VRAM");
        perf_cell("%.2f GB", s.vram_used_mb < 0 ? -1 : s.vram_used_mb / 1024);
        perf_cell("/ %.1f GB", s.vram_total_mb < 0 ? -1 : s.vram_total_mb / 1024);
        perf_cell("game %.2f GB", s.vram_game_mb < 0 ? -1 : s.vram_game_mb / 1024);
        ImGui::TableNextColumn();
        ImGui::TableNextColumn(); ImGui::TextColored(cpu_c, "CPU");
        perf_cell("%.0f%%", s.cpu_total_pct); perf_cell("%.0f C", s.cpu_temp_c); perf_cell("game %.0f%%", s.cpu_game_pct);
        ImGui::TableNextColumn();
        if (s.cpu_temp_c >= 0 && s.cpu_temp_source) ImGui::TextDisabled("%s", s.cpu_temp_source);
        ImGui::TableNextColumn(); ImGui::TextColored(ram_c, "RAM");
        perf_cell("%.1f GB", s.ram_used_mb / 1024); perf_cell("/ %.1f GB", s.ram_total_mb / 1024);
        perf_cell("game %.2f GB", s.ram_game_mb / 1024);
        ImGui::TableNextColumn();
        ImGui::TableNextColumn(); ImGui::TextColored(fps_c, "FPS");
        perf_cell("%.0f", s.fps); perf_cell("%.1f ms", s.frame_ms_avg); perf_cell("1%% %.1f ms", s.frame_ms_low1);
        perf_cell("max %.1f ms", s.frame_ms_max);
        ImGui::EndTable();
    }
#if defined(__ANDROID__)
    int sec = -1, pct = -1;
    SDL_PowerState pwr = SDL_GetPowerInfo(&sec, &pct);
    const char *thm = android_get_thermal_str();
    if (pct >= 0) {
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Battery: %d%% %s", pct,
                           pwr == SDL_POWERSTATE_CHARGING ? "[Charging]" :
                           pwr == SDL_POWERSTATE_CHARGED ? "[Full]" : "");
    }
    if (thm) {
        ImVec4 thm_c = strcmp(thm, "Cool") == 0 ? ImVec4(0.45f, 0.95f, 0.75f, 1) :
                       strcmp(thm, "Warm") == 0 ? ImVec4(0.95f, 0.80f, 0.38f, 1) :
                       ImVec4(1.0f, 0.45f, 0.45f, 1);
        if (pct >= 0) ImGui::SameLine();
        ImGui::TextColored(thm_c, "|  Thermal: %s", thm);
    }
#endif
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, NULL, 0, top, ImVec2(360 * scale, 48 * scale));
    ImGui::TextDisabled("%s", s.gpu_name[0] ? s.gpu_name : "GPU");
    ImGui::TextDisabled("%s", s.cpu_name);
    ImGui::End();
    ImGui::PopStyleVar();
}

static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
int g_menu_start_vr;   // the headset start menu is drawing the settings (runtime/ui/start_menu.mm): the VR pages show, Quit does not
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.93f, 0.76f, 0.33f, 1), gold_dim(0.62f, 0.49f, 0.20f, 1), green(0.15f, 0.36f, 0.25f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.09f, 0.08f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0.09f, 0.13f, 0.11f, 0.85f);
    c[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.10f, 0.09f, 0.98f);
    c[ImGuiCol_Text] = ImVec4(0.96f, 0.94f, 0.88f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.58f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.13f, 0.19f, 0.16f, 1);
    c[ImGuiCol_FrameBgHovered] = green;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.19f, 0.45f, 0.31f, 1);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.22f, 0.18f, 1);
    c[ImGuiCol_ButtonHovered] = green;
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Header] = green;
    c[ImGuiCol_HeaderHovered] = ImVec4(0.19f, 0.45f, 0.31f, 1);
    c[ImGuiCol_HeaderActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.18f, 0.15f, 1);
    c[ImGuiCol_TabHovered] = green;
    c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.44f, 0.31f, 1);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_CheckMark] = gold;
    c[ImGuiCol_SliderGrab] = gold_dim;
    c[ImGuiCol_SliderGrabActive] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.36f, 0.30f, 1);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
#if defined(__ANDROID__)
                           "/system/fonts/Roboto-Regular.ttf", "/system/fonts/NotoSansCJK-Regular.ttc", "/system/fonts/DroidSans.ttf",
#endif
    };
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b); }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "fonts/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

// The Touch controllers (VR) drive the overlay like a gamepad: A activates, B backs out, stick / D-pad move, L / R and Plus / Minus as the shoulder / Start / Back keys. Only while the menu or the
// name dialog has the controls (the game gets nothing then: input.c menu_input_captured).
extern "C" bool input_xr_pad_state(uint64_t *buttons, int32_t *lx, int32_t *ly);
extern "C" bool input_xr_pointer(float *u, float *v);
static float g_vr_rect[2][4];
static int g_vr_n;
static float g_vr_aspect = 16.0f / 9.0f;
static PressGate g_press;
extern "C" void menu_pad_new_page(void) { press_gate_close(&g_press); }   // (start_menu.mm: what is held now is not the new page's press)
// (also the start screen's: runtime/ui/launcher.mm)
extern "C" void menu_xr_pad_nav(void *imgui_io, double dw, double dh);
static void xr_pad_nav(ImGuiIO &io, double dw, double dh) {
    uint64_t b;
    int32_t lx, ly;
    if (!input_xr_pad_state(&b, &lx, &ly)) return;
    press_gate_filter(&g_press, &b, &lx, &ly);
    float pu, pv;
    static bool was_laser, click_prev;
    bool laser = input_xr_pointer(&pu, &pv) && !(g_vr_n > 0);   // (the laser points at the flat screen: the overlay then fills the whole target)
    static bool stick_mode;   // the last thing used to move about was a stick: the ray (which shakes) does not take the selection back until it is moved
    static float su, sv;
    const bool trigger = ((b >> 9) & 1) || ((b >> 8) & 1);   // either hand's
    if (lx > 12000 || lx < -12000 || ly > 12000 || ly < -12000 || ((b >> 12) & 0xF)) stick_mode = true, su = pu, sv = pv;
    else if (stick_mode && laser && (trigger || fabsf(pu - su) + fabsf(pv - sv) > 0.06f)) stick_mode = false;
    // A is the click only if it went down while the ray was AT something; with the stick in use (or the ray on empty space) A presses what the stick has selected
    const bool a_click = press_gate_a(&g_press, (b >> 0) & 1, laser && !stick_mode && ImGui::IsAnyItemHovered());
    if (laser) {   // the right controller's aim ray: a mouse on the overlay; trigger (ZR) or A presses
        if (stick_mode) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        else io.AddMousePosEvent((float)(pu * dw), (float)(pv * dh));
        io.MouseDrawCursor = !stick_mode;   // (a small card: the pointer is drawn, big)
        ImGui::GetStyle().MouseCursorScale = 2.5f;
        bool click = trigger || a_click;
        if (click != click_prev) io.AddMouseButtonEvent(0, click);
        click_prev = click;
        g_last_pad = true;
        // ImGui presses the selected row only while the selection is shown, and pointing about hides it: with the ray on nothing, show it, so A always does something
        ImGuiContext &g = *ImGui::GetCurrentContext();
        if (!g.HoveredId && !g.ActiveId) g.NavCursorVisible = true;
    } else if (was_laser && click_prev) io.AddMouseButtonEvent(0, false), click_prev = false;
    if (!laser && was_laser) io.MouseDrawCursor = false;
    was_laser = laser;
    ui_vr_pointer(true);   // (headset controllers: a text field being typed in gets the on-screen keyboard, ui/osk.mm)
    if (a_click) b &= ~1ull;   // (A is the click then, not a second "activate" on whatever the navigation has focused, also after the ray has left the card)
    static uint64_t last_b;
    static int last_dir[4];
    struct { int bit; ImGuiKey key; } map[] = {{0, ImGuiKey_GamepadFaceDown}, {1, ImGuiKey_GamepadFaceRight}, {2, ImGuiKey_GamepadFaceUp}, {3, ImGuiKey_GamepadFaceLeft}, {6, ImGuiKey_GamepadL1}, {7, ImGuiKey_GamepadR1},
                                                {10, ImGuiKey_GamepadStart}, {11, ImGuiKey_GamepadBack}, {12, ImGuiKey_GamepadDpadLeft}, {13, ImGuiKey_GamepadDpadUp}, {14, ImGuiKey_GamepadDpadRight}, {15, ImGuiKey_GamepadDpadDown}};
    for (auto &m : map) {
        bool d = (b >> m.bit) & 1;
        if (d != (bool)((last_b >> m.bit) & 1)) io.AddKeyEvent(m.key, d);
    }
    last_b = b;
    const float v[4] = {lx / 32767.0f, ly / 32767.0f, 0, 0};   // (ly: up is positive on the pad)
    const ImGuiKey keys[4] = {ImGuiKey_GamepadLStickRight, ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickDown};
    const float val[4] = {v[0] > 0.3f ? v[0] : 0, v[1] > 0.3f ? v[1] : 0, v[0] < -0.3f ? -v[0] : 0, v[1] < -0.3f ? -v[1] : 0};
    for (int i = 0; i < 4; i++) {
        int on = val[i] > 0;
        if (on != last_dir[i] || on) io.AddKeyAnalogEvent(keys[i], on, val[i]);
        last_dir[i] = on;
    }
    if (b || lx || ly) g_last_pad = true;   // (the name dialog then shows the controller's on-screen keyboard)
}

extern "C" void menu_xr_pad_nav(void *imgui_io, double dw, double dh) { xr_pad_nav(*(ImGuiIO *)imgui_io, dw, dh); }

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

// Section header in the big font.
static void header(const char *t) {
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", t);
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::Spacing();
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", t);
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (ImGui::BeginCombo("##c", names[*value])) {
        for (int i = 0; i < n; i++) {
            if (ImGui::Selectable(names[i], i == *value)) { *value = i; changed = true; }
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

static bool slider(const char *label, float *value, float min, float max, const char *fmt) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    ImGui::SetNextItemWidth(-1);
    bool changed = ImGui::SliderFloat("##s", value, min, max, fmt);
    ImGui::PopID();
    return changed;
}

extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" bool input_pad_connected(void);
extern "C" double output_scale_dynamic_factor(void);

// A row whose value an environment variable decides (runtime/ui/env_lock.h): shown greyed with the value in force, and the description says why.
static const char *env_get(const char *name) { return getenv(name); }
static const char *env_row(int row, float *v, const char *desc) {
    const char *name;
    if (!env_lock(env_get, row, v, &name)) return desc;
    opt_disable_next();
    static char d[1200];
    snprintf(d, sizeof d, "%s (%s=%s): it can't be changed here.\n\n%s",
#ifdef __ANDROID__
             "Fixed by sshd.env",
#else
             "Fixed by the environment",
#endif
             name, getenv(name), desc);
    return d;
}
static bool env_flag(int row, bool setting, const char **desc) {
    float v = setting;
    *desc = env_row(row, &v, *desc);
    return v != 0;
}

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    opt_section("Display");
    const char *aspects[] = {"Unlocked", "Original 16:9"};
    opt_choice("Aspect ratio", &g_settings.aspect, aspects, 2, ASPECT_UNLOCKED,
               "Unlocked: the view fills the window, so wider (or taller) windows show more of the island - up to "
               "ultrawide; houses and dungeons keep their framing. Original 16:9: the game's own framing, with bars.");
#if defined(__ANDROID__)
    {   // (vulkan/device.c present_mode: FIFO waits for the screen, MAILBOX shows the newest finished image; present_fifo -1 / 1 / 0)
        static const char *vs[] = {"Automatic", "On", "Off"};
        float ev = g_settings.present_fifo < 0 ? 0 : g_settings.present_fifo ? 1 : 2;
        const char *d = env_row(ENVROW_FIFO, &ev,
                       "On: each finished frame waits for the screen to show it. Off: a newer frame replaces one still waiting, "
                       "a little smoother. Turn it on if the picture freezes for seconds while the sound and the game go on. "
                       "Automatic: on for Adreno 7xx GPUs, off for the others. Applies when the game starts.");
        int vi = (int)ev;
        if (opt_choice("Wait for the screen (FIFO)", &vi, vs, 3, 0, d))
            g_settings.present_fifo = vi == 0 ? -1 : vi == 1 ? 1 : 0;
    }
#endif
    bool fs = g_settings.fullscreen;
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_want_fullscreen_apply.store(true);
    }
    static const char *const perf_names[] = {"Off", "FPS", "Full"};
    if (opt_choice("Performance overlay", &g_settings.perf_overlay, perf_names, 3, PERF_OFF,
                   "Top right. FPS: the frame rate and frame time. Full: also GPU, CPU and RAM load, temperatures, "
                   "VRAM and a frame time graph, for benchmarking. F10 switches between them while you play."))
        settings_save();
    if (g_is_skyward) {
        const char *rates[] = {"60 FPS", "120 FPS (Experimental)"};
        int rate = g_settings.frame_rate == 120;
        if (opt_choice("Frame rate", &rate, rates, 2, 0,
                       "Sets the rendering target while preserving game speed. 120 FPS requires faster hardware and a high refresh rate display."))
        {
            g_settings.frame_rate = rate ? 120 : 60;
#if defined(__ANDROID__)
            SDL_SendAndroidMessage(0x8002, g_settings.frame_rate);  // (the display mode that matches: MainActivity.setRefreshFor)
#endif
        }
    }

    opt_section("Rendering");
    {
        const char *d = "The game's soft, watercolour look: the blur that melts the top and bottom of the picture and the far scenery "
               "into a painting. Off (the default): a sharp picture. On: the game's own look.";
        bool on = env_flag(ENVROW_PAINTERLY, g_settings.painterly, &d);
        if (opt_toggle("Painterly blur", &on, false, d)) g_settings.painterly = on;
    }
    static const char *const bloom_names[] = {"Off", "Low", "Normal"};  // BLOOM_* order
    {
        float v = g_settings.bloom;
        const char *d = env_row(ENVROW_BLOOM, &v, "The game's glow around bright things (sun, windows, sky). Off: none. Low (default): a faint glow that keeps the "
               "picture sharp. Normal: the game's own haze.");
        int b = (int)v;
        if (opt_choice("Bloom", &b, bloom_names, 3, BLOOM_LOW, d)) g_settings.bloom = b;
    }
#ifndef __APPLE__
    opt_toggle("HD Textures", &g_settings.hd_textures, true,
               "Uses the high-resolution texture pack when its folder exists (docs/texture-packs.md; on by default, loaded in the background so the game never waits for it). Off = the original textures. Changes apply while playing.");
#endif
#ifdef _WIN32
    {
        const char *d = "Enables the included lighting and colour effects. Off disables the effects while playing and prevents loading ReShade on the next launch. If started with ReShade off, close and reopen the application to enable it.";
        bool on = env_flag(ENVROW_RESHADE, g_settings.reshade, &d);
        if (opt_toggle("ReShade", &on, true, d)) g_settings.reshade = on, settings_save();
    }
#endif
#if defined(__ANDROID__)
    static const char *perf_presets[] = {"Custom", "Battery Saver (50% + FSR1)", "Balanced (75% + FSR1)", "Performance (Match Native)", "Ultra (Match + SMAA)"};
    static int current_preset = 0;
    if (opt_choice("Preset", &current_preset, perf_presets, 5, 0,
                   "Performance preset. Quick 1-tap graphics preset for your Android device's GPU and battery thermals.")) {
        if (current_preset == 1) {
            g_settings.res_mode = RES_Q50;
            g_settings.upscaler = UPSCALE_FSR1;
            g_settings.antialias = AA_OFF;
        } else if (current_preset == 2) {
            g_settings.res_mode = RES_Q75;
            g_settings.upscaler = UPSCALE_FSR1;
            g_settings.antialias = AA_FXAA;
        } else if (current_preset == 3) {
            g_settings.res_mode = RES_MATCH;
            g_settings.upscaler = UPSCALE_FSR1;
            g_settings.antialias = AA_OFF;
        } else if (current_preset == 4) {
            g_settings.res_mode = RES_MATCH;
            g_settings.upscaler = UPSCALE_FSR1;
            g_settings.antialias = AA_SMAA;
        }
        settings_save();
    }
#endif
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x)
    static const char *res[] = {"25%", "50%", "75%", "Match display", "Dynamic", "1x", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, 1, 2, 3, 4};
    enum { RES_MATCH_AT = 3 };
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        char d[400];
        int n = snprintf(d, sizeof d, "How sharp the 3D image is. Match display: your screen's own resolution. Dynamic: "
                                      "as sharp as your GPU keeps at full speed. 1x-4x: the Switch's 1080p times that. "
                                      "75%% / 50%% / 25%%: a share of the display, for slower machines.\n\nRendering at "
                                      "%.0f x %.0f.", 1920.0 * sx, 1080.0 * sy);
        if (g_settings.res_mode == RES_DYNAMIC)
            snprintf(d + n, sizeof d - n, " Dynamic: %.0f%% of the display right now.", output_scale_dynamic_factor() * 100);
        float sc = 0;
        const char *dd = env_row(ENVROW_SCALE, &sc, d);
        if (sc > 0) {
            char val[16];
            snprintf(val, sizeof val, "%gx", sc);
            opt_action("Internal resolution", val, dd);
        } else if (opt_choice("Internal resolution", &ri, res, NRES, RES_MATCH_AT, d, false))
            g_settings.res_mode = res_mode[ri];
    }
    {   // each OS's own upscaler next to bilinear (UPSCALE_SHARP: MetalFX on macOS, AMD FSR 1 on Windows)
#ifdef __APPLE__
        static const char *ups[] = {"Bilinear", "MetalFX"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                         "upscaler, sharper. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
#else
        static const char *ups[] = {"Bilinear", "AMD FSR 1", "NVIDIA NIS"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. AMD FSR 1: "
                         "AMD FidelityFX edge-aware upscaling and sharpening. NVIDIA NIS: NVIDIA Image Scaling with "
                         "directional 6-tap filtering and adaptive sharpening. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : g_settings.upscaler == UPSCALE_NIS ? 2 : 1;
#endif
        float fu = 0;
        const char *fd = env_row(ENVROW_UPSCALER, &fu, ud);
        if (fd != ud) {
            opt_action("Upscaler", fu > 0 ? "DLSS" : "FSR 3", fd);
        } else {
        char udm[512];
        if (g_settings.res_mode == RES_MATCH) {  // (renders at the window's size: nothing to scale up)
            snprintf(udm, sizeof udm, "%s\n\nNot used at Match display: the game already renders at your display's resolution.", ud);
            ud = udm;
            opt_disable_next();
        }
#ifdef __APPLE__
        if (opt_choice("Upscaler", &ui, ups, 2, 1, ud)) g_settings.upscaler = ui ? UPSCALE_SHARP : UPSCALE_BILINEAR;
#else
        if (opt_choice("Upscaler", &ui, ups, 3, 1, ud)) g_settings.upscaler = ui == 2 ? UPSCALE_NIS : ui == 1 ? UPSCALE_FSR1 : UPSCALE_BILINEAR;
#endif
        }
    }
    static const char *aa[] = {"Off", "SMAA", "FXAA"};  // AA_* order
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, 3, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
               "blends only along them, so textures stay sharp. FXAA: smooths more edges, including thin and curved "
               "ones, but softens the whole image a little. Both are most useful at a lower internal resolution; for "
               "the cleanest image, raise Internal resolution above your display's (supersampling).");
    {
        static const char *af[] = {"Game", "2x", "4x", "8x", "16x"};
        static const int af_level[] = {0, 2, 4, 8, 16};
        int ai = 0;
        for (int i = 0; i < 5; i++) if (af_level[i] == g_settings.aniso) ai = i;
        float v = -1;   // (stays -1 unless the environment decides)
        const char *d = env_row(ENVROW_ANISO, &v, "Keeps textures sharp when seen at a shallow angle - paths, floors and walls stretching into the "
                       "distance - instead of blurring them. Game: the level the game asks for. 16x: sharpest; costs "
                       "little on most GPUs.");
        for (int i = 0; i < 5; i++) if (v >= 0 && af_level[i] == (int)v) ai = i;
        if (opt_choice("Anisotropic filtering", &ai, af, 5, 0, d))
            g_settings.aniso = af_level[ai];
    }
    static const char *shc[] = {"Hybrid", "Wait", "Async"};  // SHADERS_* order
    {
        float v = g_settings.shader_compile;
        const char *d = env_row(ENVROW_SHADERS, &v, "What happens the first time something needs a new shader. Hybrid: what's drawn every frame appears "
               "a moment later instead of the game pausing, while shadows and other reused images still wait, so they "
               "are never wrong. Wait: everything waits, which can stutter. Async: nothing waits, so a shadow can be "
               "missing until it's redrawn.");
        int m = (int)v;
        if (opt_choice("Shader compilation (Experimental)", &m, shc, 3, SHADERS_HYBRID, d)) g_settings.shader_compile = m;
    }
    opt_end();
}

static void amiibo_rows(void) {
    pthread_mutex_lock(&amiibo_lock);
    if (amiibo_pick[0]) {
        amiibo_import(amiibo_pick, amiibo_msg, sizeof amiibo_msg);
        amiibo_pick[0] = 0;
    }
    pthread_mutex_unlock(&amiibo_lock);
    bool have = amiibo_loaded();
    char d[400];
    snprintf(d, sizeof d, "In Fi's menu, \"Use amiibo\" recognises your Zelda & Loftwing amiibo right away: from the surface "
             "Fi takes you to the sky, and from the sky back to the spot you left. Needs your own figure's dump, loaded "
             "below.%s%s", amiibo_msg[0] ? "\n\n" : "", amiibo_msg);
    if (!have) opt_disable_next();
    opt_toggle("Zelda & Loftwing amiibo", &g_settings.amiibo, true, d);
    snprintf(d, sizeof d, "Pick a dump of your own Zelda & Loftwing amiibo (a .bin made with an NFC phone app such as "
             "TagMo). A copy is kept in the game's data folder; only the figure's ID is read from it.%s%s",
             amiibo_msg[0] ? "\n\n" : "", amiibo_msg);
    if (opt_button(have ? "Load another amiibo dump" : "Load amiibo dump", d)) g_amiibo_dialog = true;
}


// Gameplay: the game's text language, difficulty, accessibility and the Zelda & Loftwing amiibo
static void tab_gameplay(void) {
    opt_begin("##gameplay", ImGui::GetFontSize() / 34);
    opt_section("Game");
    const char *names[N_LANGUAGES];
    for (int i = 0; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
    int lang = g_settings.language;
    if (opt_choice("Language", &lang, names, N_LANGUAGES, LANG_AUTO,
                   "The game's text language. Changing language requires restarting the game to reload text archives.")) {
        g_settings.language = lang;
        settings_save();
    }
    if (settings_language_pending()) {
        if (opt_button("Restart to apply language",
                       "Restarts the game immediately to reload text in the chosen language. Progress since your last save will be lost.")) {
            settings_save();
            rt_request_reboot(RT_REBOOT_GAME);
            set_open(false);
        }
    }
    opt_section("Difficulty");
    difficulty_rows();
    opt_section("Link");
    link_rows();
    opt_section("Loftwing");
    loftwing_rows();
    opt_section("Drops");
    drop_rows();
    opt_section("Accessibility");
    static const char *const cb[] = {"Off", "Red-weak (protan)", "Green-weak (deutan)", "Blue-weak (tritan)"};
    opt_choice("Color blind mode", &g_settings.colorblind, cb, 4, COLORBLIND_OFF,
               "Shifts the colors you can't tell apart into ones you can (daltonization), for each common kind of "
               "color blindness. Applies to the whole game picture.");
    opt_section("amiibo");
    amiibo_rows();
    opt_end();
}

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c); never part of a seed
__attribute__((unused)) static void tab_cosmetics(void) {
    opt_begin("##cosmetics", ImGui::GetFontSize() / 34);
    opt_section("Colors");
    opt_choice("Tunic color", &g_settings.tunic, g_tunic_colours, N_TUNIC_COLOURS, 0,
               "Link's tunic color. Default: the game's own (or the randomizer seed's).");
    opt_choice("Heart color", &g_settings.hearts, g_heart_colours, N_HEART_COLOURS, 0,
               "The color of the hearts on the HUD.");
    if (opt_action("Random colors", "", "Picks a random tunic and heart color (any other color, Default included).")) {
        g_settings.tunic = (g_settings.tunic + 1 + rand() % (N_TUNIC_COLOURS - 1)) % N_TUNIC_COLOURS;
        g_settings.hearts = (g_settings.hearts + 1 + rand() % (N_HEART_COLOURS - 1)) % N_HEART_COLOURS;
    }
    opt_end();
}


// Multiplayer (start screen Settings and in game): the player's name, how they appear (Link / Zelda, live in a session),
// the partner on the HUD, and the session's state. Hosting and joining are on the start screen's MULTIPLAYER page.
extern "C" {
#include "../coop/coop_sshd.h"
#include "../../sshd/coop/sshd_wire.h"  // (SSHD_ROLE_*)
#include "../coop/coop_world.h"
int coop_flags_story_state(int *held, int *my_step, int *partner_step);
const char *coop_flags_sharing_status(void);
int coop_flags_adventure(void);
void coop_flags_adv_confirm(void);
bool mp_name_ok(const char *name);
void mp_name_set(const char *name);
}
static void tab_multiplayer(bool in_game) {
    opt_begin("##multiplayer", ImGui::GetFontSize() / 34);
    CoopSshdView v;
    bool session = in_game && coop_sshd_view(&v);
    opt_section("You");
    static char name[24];
    static bool loaded;
    if (!loaded || !opt_text_editing("Your name")) snprintf(name, sizeof name, "%s", g_settings.player_name), loaded = true;
    const char *env_name = env_fixed_name(env_get);
    if (env_name) {
        opt_action("Your name", env_name, "Fixed by the environment (LARECOMP_COOP_NAME): it can't be changed here.", false);
    } else {
    if (session) opt_disable_next();
    if (opt_text("Your name", name, sizeof name, "Your name",
                 session ? "Shown to your partner. It can't change during a session (the host keeps your items under it): "
                           "change it on the start menu."
                         : "Shown to your partner when you play together; the game keeps your own items and progress under it."))
        if (mp_name_ok(name)) mp_name_set(name);
    }
    static const char *const looks[] = {"Link", "Zelda"};
    int look = session ? v.my_look == SSHD_ROLE_ZELDA : g_settings.player_look;   // (in a session: how the partner really sees you)
    if (opt_choice("Appear as", &look, looks, 2, 0,
                   "How your partner sees you. In a session it changes at once; otherwise it's used the next time you host or join.")) {
        g_settings.player_look = look;
        if (session) coop_sshd_set_look(look);
    }
    opt_section("Partner");
    opt_toggle("Partner on the HUD", &g_settings.coop_hud_partner, true,
               "Your partner's name and hearts on screen (in VR on the HUD panel).");
    {   // the partner radar's size (percent of the normal size); Auto = a fifth in VR (a fifth stays out of the way), full size on a screen
        static const char *rs[] = {"Auto", "10%", "20%", "35%", "50%", "75%", "100%", "150%"};
        static const int rv[] = {0, 10, 20, 35, 50, 75, 100, 150};
        int ri = 0;
        for (int i = 0; i < 8; i++) if (rv[i] == g_settings.coop_radar_size) ri = i;
        float unused = 0;
        const char *d = env_row(ENVROW_RADAR, &unused, "How big the partner radar is: Auto is 35% in VR and 100% on a screen. It always stays inside the comfortable part of the view in VR.");
        if (opt_choice("Radar size", &ri, rs, 8, 0, d)) g_settings.coop_radar_size = rv[ri];
    }
    {
        const char *d = "You and your partner fight the same enemies: each enemy is run by whoever is nearer or hit it last, your hits count on their screen "
               "and theirs on yours, and a kill is a kill for both. Bosses and the Silent Realm stay each player's own. Takes effect in the next area.";
        bool on = env_flag(ENVROW_SHARE_ENEMIES, g_settings.coop_enemies, &d);
        if (opt_toggle("Share enemies", &on, true, d)) g_settings.coop_enemies = on;
    }
    {
        const char *d = "You and your partner fight the same boss: a hit by either of you lowers the boss on both screens. Each of you still plays your own boss "
               "(own cutscenes, own heart container), and a shared hit never kills it: you land the last blow yourself. Off: each player's boss fight is their own. "
               "Both of you need it on. Takes effect in the next boss room.";
        bool on = env_flag(ENVROW_TOG_BOSSES, g_settings.coop_bosses, &d);
        if (opt_toggle("Bosses together", &on, true, d)) g_settings.coop_bosses = on;
    }
    {
        const char *d = "Mini-bosses that the enemy sharing does not already take: the damage of both players counts on both. Both of you need it on. Takes effect in the next room.";
        bool on = env_flag(ENVROW_TOG_MINIBOSSES, g_settings.coop_minibosses, &d);
        if (opt_toggle("Mini-bosses together", &on, true, d)) g_settings.coop_minibosses = on;
    }
    {
        const char *d = "You and your partner can be in the same Silent Realm: a tear either of you takes is gone for both and counts for both. The timer and the Guardians stay each "
               "player's own; if one of you is caught, only they are sent back. Both of you need it on. Takes effect the next time you enter a realm.";
        bool on = env_flag(ENVROW_TOG_REALMS, g_settings.coop_realms, &d);
        if (opt_toggle("Silent Realms together", &on, true, d)) g_settings.coop_realms = on;
    }
    {
        const char *d = "When one of you starts a story scene or a talk, the other joins the same one (same area, same part of the story). Text boxes advance together, the one "
                        "who started it answers questions, and skipping needs both. Both of you need it on.";
        if (opt_toggle("Scenes together", &g_settings.coop_scenes, true, d)) {}
    }
    {
        const char *d = "Some boss fights are each player's own (Moldarach, the Imprisoned, Levias, Ghirahim 3, Demise). On: if your partner wins first, that win does not count "
               "for you until you have won yours, so your fight, ending and rewards stay yours. Off: go on without your own fight and take over your partner's progress.";
        bool on = env_flag(ENVROW_BOSS_WAIT, g_settings.coop_boss_wait, &d);
        if (opt_toggle("Wait for my own boss fights", &on, true, d)) g_settings.coop_boss_wait = on;
    }
    if (in_game) {
        opt_section("Session");
        char st[160], plabel[32];
        if (!session) snprintf(st, sizeof st, "Single player");
        else if (v.partner_up)
            snprintf(st, sizeof st, "%s %s%s (%d ms)", v.host ? "Playing with" : "In the game of", coop_sshd_partner_label(&v, plabel, sizeof plabel),
                     v.host ? "" : "", v.rtt_ms);
        else snprintf(st, sizeof st, v.host ? "Hosting - waiting for someone to join" : "Joining - waiting for the host");
        opt_action("Status", st, session ? "To leave, go back to the start menu (Quit tab). Your progress is in your save; the host also "
                                           "keeps your own items under your name." : "Host or join from the start menu.", false);
        if (session) opt_action("Sharing", coop_flags_sharing_status(), "Whether story progress, doors, keys and rupees are passing between you right now, and if not, why.", false);
        // "Join <partner> here" (story steps, sshd/docs/coop-story-design.md): the catch-up of the player who is behind in the main story, and the way out when
        // something is stuck. Shown whenever the partner is level or ahead; asks once more before it reloads.
        if (session && v.partner_up && coop_flags_adventure()) {
            static int ours;
            int a = coop_flags_adventure();
            if (opt_action(ours && a == 1 ? "Yes, this is our shared adventure" : "This is our shared adventure", a == 2 ? "Waiting for your partner to choose it too" : "Both of you must choose it",
                           "Your two files are far apart in the story and were never marked as one adventure, so nothing is shared. If they are: choose this on BOTH sides. "
                           "Each save is backed up first. After that switches, doors, keys and rupees pass again, and the story as usual (the one behind gets it when they are there, or joins).", false) && a == 1) {
                if (!ours) ours = 1;
                else { ours = 0; coop_flags_adv_confirm(); }
            }
        }
        if (session && v.partner_up) {
            static int ask;
            int held = 0, mine = -1, theirs = -1, rel = coop_flags_story_state(&held, &mine, &theirs);
            char jm[160] = "", lbl[64], d[560], val[96];
            int js = coop_world_join_state(jm, sizeof jm);
            coop_sshd_partner_label(&v, plabel, sizeof plabel);
            if (js == COOP_JOIN_ASKING || js == COOP_JOIN_RECEIVING || js == COOP_JOIN_READY || js == COOP_JOIN_REBOOTING) {
                ask = 0;
                snprintf(d, sizeof d, "%s\n\nStops before the reload; nothing has changed yet.", jm);   // the status sentence is too long for the row: it would be drawn over the label
                if (opt_action("Cancel joining", "Waiting...", d, false) && js != COOP_JOIN_REBOOTING) coop_world_join_cancel();
            } else if (rel >= 0 || coop_flags_adventure()) {
                snprintf(lbl, sizeof lbl, ask ? "Yes, join %s here" : "Join %s here", plabel);
                if (rel > 0) snprintf(val, sizeof val, "%s is further in the story", plabel);
                else if (held > 0) snprintf(val, sizeof val, "%d story things of %s wait for you", held, plabel);
                else snprintf(val, sizeof val, "Stuck? This reloads %s's world", plabel);
                snprintf(d, sizeof d, "Your game loads again with %s's story as it is now; you may appear at their last save point, not beside them. You keep your own items, pouch, chests and hearts as of YOUR last save, so save first "
                                      "(no save yet: you start with %s's things). Your own story is replaced by theirs.%s%s",
                         plabel, plabel, js == COOP_JOIN_FAILED ? "\n\nLast try: " : "", js == COOP_JOIN_FAILED ? jm : "");
                if (opt_action(lbl, val, d, false)) {
                    if (!ask) ask = 1;
                    else { ask = 0; coop_world_join_request(); }
                }
            } else {
                ask = 0;
                snprintf(val, sizeof val, rel < 0 ? "%s is behind you" : "You are level", plabel);
                snprintf(d, sizeof d, "Where you both are in the main story. A player who is behind can join the other from this menu: \"Join ... here\" appears on their side.");
                opt_action("Story", val, d, false);
            }
        }
    }
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    char vd[300] = "The game's volume. 100% is the game's own level; above it, louder.";
    if (const char *gain = getenv("LARECOMP_AUDIO_GAIN"))   // (services/audio.c multiplies the two)
        snprintf(vd + strlen(vd), sizeof vd - strlen(vd), "\n\nThe environment (LARECOMP_AUDIO_GAIN=%s) multiplies this: you hear %.0f%%.", gain, pct * atof(gain));
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%", vd))
        g_settings.volume = pct / 100.0f;
    // Music / Sound effects: the game's own sound players (runtime/hle/snd_mix.c, sshd/docs/visual-options.md); live
    float mpct = roundf(g_settings.music_volume * 100);
    if (opt_slider("Music", &mpct, 0, 100, 5, 100, "%g%%",
                   "How loud the music is - area and battle music, fanfares - on top of Volume. 100% is the game's own level."))
        g_settings.music_volume = mpct / 100.0f;
    float spct = roundf(g_settings.sfx_volume * 100);
    if (opt_slider("Sound effects", &spct, 0, 100, 5, 100, "%g%%",
                   "How loud everything that is not music is - sword and steps, voices, birds, wind and water - on top of "
                   "Volume. 100% is the game's own level."))
        g_settings.sfx_volume = spct / 100.0f;
    {
        const char *d = "Spoken dialogue, made ahead of time on a PC (needs the voice packs; without them nothing changes). The characters' "
                        "own grunts are turned down while a line is spoken.";
        bool on = env_flag(ENVROW_VOICES, g_settings.voices, &d);
        if (opt_toggle("Voice acting", &on, true, d)) g_settings.voices = on;
        if (on) {
            float vpct = roundf(g_settings.voice_volume * 100);
            if (opt_slider("Voice volume", &vpct, 0, 100, 5, 100, "%g%%", "How loud the spoken dialogue is, on top of Volume."))
                g_settings.voice_volume = vpct / 100.0f;
        }
    }
    opt_toggle("Battle music for normal enemies", &g_settings.battle_music_normal, true,
               "On: the music changes to the fight theme when ordinary enemies notice you (the game's own behaviour). "
               "Off: ordinary fights keep the area's music playing; mini-bosses and bosses still have their own music.");
    {
        const char *d = "The game's echo in caves, dungeons and big rooms.";
        bool on = env_flag(ENVROW_REVERB, g_settings.reverb, &d);
        if (opt_toggle("Room reverb", &on, true, d)) g_settings.reverb = on;
    }
    {
        const char *d = "Sound in the game's movies (the opening and the ending). Applies the next time a movie starts.";
        bool on = env_flag(ENVROW_MOVIE_AUDIO, g_settings.movie_audio, &d);
        if (opt_toggle("Movie audio", &on, true, d)) g_settings.movie_audio = on;
    }
    opt_end();
}

// ---- VR (Quest): the VR tab and the Touch mapping. Settings are skyrecomp.ini vr_* keys (settings.h), live; a LARECOMP_SSHD_* env var for the same thing still overrides (tests).
// Opened by holding left X for 1 s (runtime/xr/xr_quest_input.c); the card floats above the left hand and the right controller points at it, as in the sister Breath of the Wild
// project's VR (runtime/xr/xr_ui.cpp, xr_remote.c hand_panel_place).
static void tab_vr(void) {
    opt_begin("##vr", ImGui::GetFontSize() / 34);
    bool ch = false;
    opt_section("View");
    {
        const char *d = "Your eyes are Link's eyes: his head is hidden and you look where you look. Off: the game camera behind him, turned by your head.";
        bool on = env_flag(ENVROW_FIRST_PERSON, g_settings.vr_first_person, &d);
        if (opt_toggle("First person", &on, false, d)) g_settings.vr_first_person = on, ch = true;
    }
    {
        const char *d = "First person: Link's hands follow your controllers.";
        bool on = env_flag(ENVROW_HANDS, g_settings.vr_hands, &d);
        if (opt_toggle("Hands", &on, true, d)) g_settings.vr_hands = on, ch = true;
    }
    {
        const char *d = "Two players, first person: your partner sees your arms, hands and head move as you move them.";
        bool on = env_flag(ENVROW_REAL_ARMS, g_settings.vr_coop_arms, &d);
        if (opt_toggle("Show my real arms to my partner", &on, true, d)) g_settings.vr_coop_arms = on, ch = true;
    }
    {
        float v = g_settings.vr_eye_fwd;
        const char *d = env_row(ENVROW_EYE_FWD, &v, "How far in front of Link's head the eye sits, in game units. Raise it if you see the inside of his head or his shoulders.");
        if (opt_slider("Eye forward", &v, 0, 80, 2, 30, "%g", d)) g_settings.vr_eye_fwd = v, ch = true;
    }
    {
        static const char *const cs[] = {"3D", "On the screen"};
        float f = g_settings.vr_cut_screen;
        const char *d = env_row(ENVROW_CUT_SCREEN, &f, "3D: cutscenes play around you with a fade at each cut. On the screen: on the big flat screen in front of you.");
        int v = (int)f;
        if (opt_choice("Cutscenes", &v, cs, 2, 0, d)) g_settings.vr_cut_screen = v, ch = true;
    }
    {
        const char *d = "Background blur in cutscenes. The game blurs what is far away in story scenes. Off in VR: your eyes focus by themselves.";
        bool on = env_flag(ENVROW_CUT_BLUR, g_settings.vr_cut_blur, &d);
        if (opt_toggle("Cutscene blur", &on, false, d)) g_settings.vr_cut_blur = on, ch = true;
    }
    opt_section("Moving and turning");
    {
        static const char *const ts[] = {"Off", "Snap", "Smooth"};
        float tf = g_settings.vr_turn;
        const char *td = env_row(ENVROW_TURN, &tf, "Right stick left / right. Smooth turns continuously, snap turns in steps, off leaves the stick to the game.");
        int turn = (int)tf;
        if (opt_choice("Turning", &turn, ts, 3, 2, td)) g_settings.vr_turn = turn, ch = true;
        static const char *const mv[] = {"Look", "Body"};
        float f = g_settings.vr_move_look ? 0 : 1;
        const char *d = env_row(ENVROW_MOVE, &f, "Look: forward is where your head looks. Body: forward is where Link faces.");
        int v = (int)f;
        if (opt_choice("Move by", &v, mv, 2, 0, d)) g_settings.vr_move_look = v == 0, ch = true;
    }
    {
        float v = g_settings.vr_turn_speed;
        const char *d = env_row(ENVROW_TURN_SPEED, &v, "Smooth turning speed.");
        if (opt_slider("Turn speed", &v, 30, 300, 10, 120, "%g deg/s", d)) g_settings.vr_turn_speed = v, ch = true;
    }
    {
        float v = g_settings.vr_snap_deg;
        const char *d = env_row(ENVROW_SNAP_DEG, &v, "Snap turning step.");
        if (opt_slider("Snap angle", &v, 10, 90, 5, 30, "%g deg", d)) g_settings.vr_snap_deg = v, ch = true;
    }
    {
        float v = g_settings.vr_vignette;
        const char *d = env_row(ENVROW_VIGNETTE, &v, "Darkens the edge of the view while you move and turn fast, for comfort. 0 = off.");
        if (opt_slider("Vignette", &v, 0, 1, 0.05f, 0, "%.2f", d)) g_settings.vr_vignette = v, ch = true;
    }
    treadmill_rows();
    opt_section("Picture");
    {
        const char *d = "The game draws 36 pictures a second and the headset makes the ones between, for a steady 72. Turns itself off where the game is too slow for it. Try it: if moving things smear or wobble, turn it off.";
        bool on = env_flag(ENVROW_SPACEWARP, g_settings.xr_spacewarp, &d);
        if (opt_toggle("Smooth motion (SpaceWarp)", &on, false, d)) g_settings.xr_spacewarp = on, ch = true;
    }
    {
        bool sharp = (g_settings.xr_layer_filter & 12) != 0;
        const char *d = "The headset sharpens the picture when it enlarges it to the display.";
        sharp = env_flag(ENVROW_SHARPEN, sharp, &d);
        if (opt_toggle("Sharpen", &sharp, true, d)) g_settings.xr_layer_filter = (g_settings.xr_layer_filter & 3) | (sharp ? 4 : 0), ch = true;
    }
    {
        const char *d = "Talk and shop boxes are drawn as their own sharp panel. While a box is up the game loses about 4 pictures a second.";
        bool on = env_flag(ENVROW_SHARP_TEXT, g_settings.vr_sharp_text, &d);
        if (opt_toggle("Sharper text (a little slower)", &on, true, d)) g_settings.vr_sharp_text = on, ch = true;
    }
    opt_section("Sword");
    {
        const char *d = "The right controller is the sword and the left one the shield (the game's own motion controls). Needs a restart of the game to change.";
        bool on = env_flag(ENVROW_SWORD, g_settings.vr_joydual, &d);
        if (opt_toggle("Sword on hand", &on, false, d)) g_settings.vr_joydual = on, ch = true;
    }
    opt_section("HUD");
    {
        float v = g_settings.vr_hud_scale;
        const char *d = env_row(ENVROW_HUD_SCALE, &v, "Hearts and buttons, shrunk toward the middle of your view. 1 = the game's own layout.");
        if (opt_slider("HUD scale", &v, 0.3f, 1.2f, 0.02f, 0.72f, "%.2f", d)) g_settings.vr_hud_scale = v, ch = true;
    }
    {
        float tall = g_settings.vr_hud_tall > 0 ? g_settings.vr_hud_tall : 0.76f;
        float ky = 0;
        const char *d = env_row(ENVROW_HUD_SCALE_Y, &ky, "How tall the HUD is for its width. Smaller = flatter.");
        if (ky > 0) {   // (the environment sets the vertical scale itself: the row is that over the horizontal one in force)
            float kx = g_settings.vr_hud_scale;
            const char *n;
            env_lock(env_get, ENVROW_HUD_SCALE, &kx, &n);
            tall = kx > 0 ? ky / kx : tall;
        }
        if (opt_slider("HUD height", &tall, 0.4f, 1.2f, 0.02f, 0.76f, "%.2f", d)) g_settings.vr_hud_tall = tall, ch = true;
    }
    {
        float v = g_settings.vr_hud_up;
        const char *d = env_row(ENVROW_HUD_UP, &v, "Moves the HUD up (down when negative).");
        if (opt_slider("HUD raise", &v, -0.1f, 0.4f, 0.01f, 0.10f, "%.2f", d)) g_settings.vr_hud_up = v, ch = true;
    }
    {
        float v = g_settings.vr_hud_depth;
        const char *d = env_row(ENVROW_HUD_DEPTH, &v, "How far away the HUD floats. 0 = the default.");
        if (opt_slider("HUD depth", &v, 0, 6, 0.1f, 0, "%.1f m", d)) g_settings.vr_hud_depth = v, ch = true;
    }
    opt_section("Radar (co-op)");
    {
        int rs = g_settings.coop_radar_size;
        float unused = 0;
        const char *rd = env_row(ENVROW_RADAR, &unused, "The partner radar's size. Auto: 35% in VR.");
        if (opt_int("Radar size", &rs, 0, 200, 5, 0, "%d%%", rd, "Auto")) {
            g_settings.coop_radar_size = rs > 0 && rs < 10 ? 10 : rs, ch = true;
        }
        float dx = g_settings.vr_radar_dx > -1 ? g_settings.vr_radar_dx : 0.03f, dy = g_settings.vr_radar_dy > -1 ? g_settings.vr_radar_dy : 0.05f;
        const char *xd = env_row(ENVROW_RADAR_DX, &dx, "Radar left (-) / right (+), as a fraction of the picture.");
        if (opt_slider("Radar offset X", &dx, -0.3f, 0.3f, 0.01f, 0.03f, "%.2f", xd)) g_settings.vr_radar_dx = dx < -0.995f ? -0.99f : dx, ch = true;
        const char *yd = env_row(ENVROW_RADAR_DY, &dy, "Radar up (-) / down (+).");
        if (opt_slider("Radar offset Y", &dy, -0.3f, 0.3f, 0.01f, 0.05f, "%.2f", yd)) g_settings.vr_radar_dy = dy < -0.995f ? -0.99f : dy, ch = true;
    }
    opt_section("Recenter");
    if (opt_button("Recenter now", "Forward is where you look now (also: hold both stick clicks 1 s).")) xr_vrcfg_recenter();
    if (ch) settings_save();
    opt_end();
}

// The Touch mapping, as xr_controls.c has it (sshd/docs/vr-views-controls.md)
extern "C" void vr_guide_cards(float scale);   // runtime/ui/vr_guide.mm
static void tab_vr_controls(void) {
    static const char *const rows[][2] = {
        {"Left stick", "Move. Click: crouch and sneak"},
        {"Right stick", "Turn (smooth / snap, see the VR tab). Click: the map"},
        {"A", "Action: talk, pick up, open. Hold: dash"},
        {"B", "Back"},
        {"Left X", "Tap: Fi. Hold 1 s: this menu"},
        {"Left Y", "Dowsing"},
        {"Left Menu", "Pause"},
        {"Right trigger", "Use the held item (slingshot, bow, bombs, clawshots)"},
        {"Left trigger", "Lock on (target)"},
        {"Swing the right controller", "Sword (stab by pushing it forward); left controller up: shield"},
        {"Grip free", "Left: shield (L). Right: R"},
        {"Right grip at the shoulder", "Draw / sheathe the sword"},
        {"Right grip at the hip", "Item wheel"},
        {"Left grip at the hip", "Adventure Pouch"},
        {"Both sticks held 1 s", "Recenter"},
    };
    // the animated cards first (no scrolling to find them), the plain list under them
    vr_guide_cards(ImGui::GetFontSize() / 34);   // (runtime/ui/vr_guide.mm: one animated card per action; the cards are the controller cursor's stops)
    ImGui::Spacing();
    header("Controls (Touch), as a list");
    for (auto &r : rows) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.93f, 0.76f, 0.33f, 1));
        ImGui::TextUnformatted(r[0]);
        ImGui::PopStyleColor();
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.38f);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(r[1]);
        ImGui::PopTextWrapPos();
    }
    ImGui::Spacing();
    hint("In this menu: the right controller points (trigger or A clicks), the left stick and A / B also work. B or holding left X again closes it.");
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
#ifdef SKY_XR
extern "C" void rt_restart_app(const char *env);   // runtime/main.c
extern "C" void coop_sshd_shutdown(void);
extern "C" bool fs_save_lock(void);                // runtime/services/fs.c: no save is half written while held
#endif
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? "\n\nProgress since your last save is lost." : "";
    char d1[200], d2[200];
    snprintf(d1, sizeof d1, "Leaves the game and goes back to the start menu. Nothing is saved by this: save in the game first.");
    snprintf(d2, sizeof d2, "Closes Sky Recomp.%s", lost);
    static int asked;
    if (ask != asked) opt_focus_first(true), asked = ask;   // (the rows change: without this nothing has the stick's selection)
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Back to start menu", "", in_game ? d1 : "You're on the start menu.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
        if (opt_action(ask == 1 ? "Yes, go back" : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                coop_world_forget_join();
#ifdef SKY_XR
                // a new process of the app: co-op and every per-game switch start afresh (an in-place reboot keeps the old session's)
                coop_sshd_shutdown();
                fs_save_lock();
                rt_restart_app("LARECOMP_NO_LAUNCHER=\n");
#endif
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
    }
    opt_end();
}

// (the same for the older label / combo rows)
static void env_choice(int row, const char *label, int *value, const char *const *names, int n) {
    float v = *value;
    const char *why = env_row(row, &v, "");
    opt_disable_next_clear();
    if (!why[0]) {
        choice(label, value, names, n);
        return;
    }
    int shown = (int)v;
    ImGui::BeginDisabled();
    choice(label, &shown, names, n);
    ImGui::EndDisabled();
    hint(why);
}

static void tab_about(void) {
    header("Movement");
    toggle("D-pad moves Link", &g_settings.dpad_move);
    toggle("Free camera look", &g_settings.free_cam);
    hint("Moving the right stick looks around without having to hold L first. A short L press switches it off/on "
         "for this session; holding L while the eye is on turns the free camera off for the hold, so the right "
         "stick swings the sword. The eye at the bottom right shows the state. Targeting (ZL), items (ZR) and "
         "the pouch (R) keep their normal right-stick behavior.");
    if (g_settings.free_cam) {
        slider("Free camera sensitivity", &g_settings.free_cam_sens, 0.25f, 2.0f, "%.2fx");
        hint("How fast the right stick turns the camera while free camera look is active (1.00x = the game's speed).");
        toggle("Mouse camera and combat", &g_settings.mouse_controls);
        if (g_settings.mouse_controls) {
            slider("Mouse sensitivity", &g_settings.mouse_sens, 0.25f, 4.0f, "%.2fx");
            hint("Move the mouse to look around. Left click: sword slash (move before clicking to choose direction). "
                 "Right click: target / shield bash. Middle click: sword thrust. Hold Left Alt or Mouse 4 for item aim: "
                 "left click readies / uses the selected item; hold and release to fire the bow. "
                 "Hold 3: item wheel. Mouse 5 or E: pouch. "
                 "K still interacts. Esc releases the mouse. Explicit mouse button bindings take priority.");
        }
    }
    slider("Gyro sensitivity", &g_settings.gyro_sens, 0.1f, 2.0f, "%.2fx");
    hint("How far the aim moves when you turn a controller with a gyro (bow, slingshot, first-person view). "
         "1.00x = the controller's own motion; lower it if the aim is too twitchy.");
    ImGui::Spacing();
    header("Button prompts");
    {
        static const char *const fam[] = {"Nintendo", "Xbox", "PlayStation", "Steam Controller"};
        char autol[64];
        snprintf(autol, sizeof autol, "Auto (%s)", input_pad_connected() ? fam[input_pad_family() & 3] : "Keyboard");
        const char *names[] = {autol, "Nintendo", "Xbox", "PlayStation", "Keyboard", "Quest Touch", "Steam Controller"};
        env_choice(ENVROW_PROMPTS, "Button icons", &g_settings.prompts, names, 7);
        static const char *const looks[] = {"Light (the game's own)", "Dark"};
        env_choice(ENVROW_PROMPT_LOOK, "Button look", &g_settings.prompt_look, looks, 2);
    }
    hint("Xbox, PlayStation and keyboard icons: light buttons like the game's own, or dark ones.");
    ImGui::Spacing();
    header("Controls");
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    ImGui::Spacing();
    header("Menu");
    ImGui::TextUnformatted("Open / close this menu:  F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start");
    ImGui::TextUnformatted("Switch tabs:  L / R  (Q / E)        Back:  B  (Esc)");
    ImGui::TextUnformatted("Fullscreen:  F11 / Alt+Enter");
#if defined(__ANDROID__)
    ImGui::Spacing();
    header("Save Data Management");
    char save_dir_buf[512];
    snprintf(save_dir_buf, sizeof(save_dir_buf), "App Saves: %s/save", rt_data_root());
    ImGui::TextUnformatted(save_dir_buf);
    static char s_save_msg[128] = "";
    if (ImGui::Button("Export Saves to Downloads (SkyRecomp_Saves)", ImVec2(-FLT_MIN, 0))) {
        android_export_saves(s_save_msg, sizeof(s_save_msg));
    }
    if (ImGui::Button("Import Saves from Downloads (SkyRecomp_Saves)", ImVec2(-FLT_MIN, 0))) {
        android_import_saves(s_save_msg, sizeof(s_save_msg));
    }
    if (s_save_msg[0]) {
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", s_save_msg);
    }
#endif
}

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool coop_radar_wanted(void);                                       // runtime/ui/coop_radar.mm
extern "C" void coop_radar_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool tracker_overlay_wanted(void);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Enter your name");
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)", (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    {   // VR: the player's own name (settings Multiplayer > Your name) is the quick-accept: Menu / Start confirms it at once
        extern bool xr_view_stereo(void);
        if (g_settings.player_name[0] && xr_view_stereo()) snprintf(g_kbd_text, sizeof g_kbd_text, "%s", g_settings.player_name);
    }
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

extern void tab_mods(float scale);
extern void tab_play_together(float scale);  // plan_tab.mm: the start screen's planner (Settings page before the game boots)

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[16];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    if (prelaunch) tabs[ntabs++] = {"Play together", 11, true};  // (start screen only: the plan decides how PLAY starts)
    if (!prelaunch && (xr_view_stereo() || g_menu_start_vr)) {   // VR: our settings first (hold left X 1 s opens this menu)
        tabs[ntabs++] = {"VR", 13, true};
        tabs[ntabs++] = {"VR controls", 14, true};
    }
    tabs[ntabs++] = {"Multiplayer", 12, true};  // (name, appear as Link / Zelda, partner HUD, session state)
    static const char *names[] = {"Video", "Audio", "Save Editor", "Randomizer", "Warp", "Cheats", "Gameplay",
                                  "Cosmetics", "Controls", "Quit", "Mods"};
    static const int order[] = {8, 0, 1, 6, 5, 9};  // Controls, Video, Audio, Gameplay, Cheats, Quit (Mods: hidden for now)
    for (int i : order)  // (Quit: in game only - the start screen has its own QUIT)
        if (i != 9 || (!prelaunch && !g_menu_start_vr)) tabs[ntabs++] = {names[i], i, true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
        }
    }
    // Down with the cursor on the tab bar: the page's first row (option rows; other pages keep ImGui's own pick)
    bool down_from_tab = focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                         (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    opt_focus_first(down_from_tab);
    // every tab's name whole: less room around the names when the bar is narrow (the headset's start menu), a smaller bar font as the last resort
    float texts = 0, tab_font = 1.0f;
    for (int k = 0; k < ntabs; k++) texts += ImGui::CalcTextSize(tabs[k].name).x;
    const ImGuiStyle &st = ImGui::GetStyle();
    const float bar_w = ImGui::GetContentRegionAvail().x;
    const bool tight = texts + ntabs * (ImGui::CalcTextSize("    ").x + 2 * st.FramePadding.x + st.ItemInnerSpacing.x) > bar_w;
    const float tab_pad = tight ? opt_tab_pad(texts, ntabs, st.ItemInnerSpacing.x, bar_w, st.FramePadding.x, &tab_font) : st.FramePadding.x;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(tab_pad, st.FramePadding.y));
    const bool bar = ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons);
    ImGui::PopStyleVar();
    if (bar) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[64];
            snprintf(lbl, sizeof lbl, tight ? "%s###%s" : prelaunch ? " %s " : "  %s  ", t.name, t.name);  // (ten tabs: tighter, so none is cut short)
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(0.19f, 0.27f, 0.22f, 1));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(0.19f, 0.27f, 0.22f, 1));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = tabs[0].id;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            if (tab_font < 1.0f) ImGui::SetWindowFontScale(tab_font);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            if (tab_font < 1.0f) ImGui::SetWindowFontScale(1.0f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          IM_COL32(236, 194, 84, 255));  // (the menu's gold)
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8 || t.id == 10 || t.id == 14)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 6: tab_gameplay(); break;
                case 5: cheats_draw(scale); break;
                case 8: tab_about(); break;
                case 10: tab_mods(scale); break;
                case 11: tab_play_together(scale); break;
                case 12: tab_multiplayer(in_game); break;
                case 13: tab_vr(); break;
                case 14: tab_vr_controls(); break;
                case 9: tab_quit(scale, in_game); break;
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first(false);  // (a page without option rows: nothing took it)
        ImGui::EndTabBar();
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

extern "C" void menu_set_vr_rects(const float *rects, int n, float aspect) {
    g_vr_n = rects && n > 0 ? (n > 2 ? 2 : n) : 0;
    if (g_vr_n) memcpy(g_vr_rect, rects, g_vr_n * 4 * sizeof(float)), g_vr_aspect = aspect > 0.2f ? aspect : 16.0f / 9.0f;
}

#ifndef __APPLE__
// The final stage of a frame: the layout (tw x th) is stretched into the VR rects (or the whole target) and drawn by the backend. restore: the vertices are moved back afterwards (the stream overlay draws the
// frame first, the window draws the same frame again later from its original layout coordinates).
static bool g_stream_pass, g_stream_laid;
static double g_sf_tw, g_sf_th;
static void stream_draw_frame(void *cmd, ImDrawData *dd, double win_w, double win_h, bool vr, double tw, double th, bool restore) {
    float rects[2][4];
    int n = vr ? g_vr_n : 1;
    if (vr) memcpy(rects, g_vr_rect, sizeof rects);
    else rects[0][0] = 0, rects[0][1] = 0, rects[0][2] = (float)win_w, rects[0][3] = (float)win_h;
    if (!vr && !restore && fabs(tw - win_w) < 0.5 && fabs(th - win_h) < 0.5) {   // the plain case: the layout IS the target
        ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)cmd);
        return;
    }
    const float sx = rects[0][2] / (float)tw, sy = rects[0][3] / (float)th;
    dd->DisplayPos = ImVec2(0, 0), dd->DisplaySize = ImVec2((float)win_w, (float)win_h), dd->FramebufferScale = ImVec2(1, 1);
    float cur[2] = {0, 0};
    for (int r = 0; r < n; r++) {
        const float dx = rects[r][0] - cur[0], dy = rects[r][1] - cur[1];
        const float mx = r == 0 ? sx : 1.0f, my = r == 0 ? sy : 1.0f;   // (the first pass scales; the next only move)
        for (int k = 0; k < dd->CmdListsCount; k++) {
            ImDrawList *l = dd->CmdLists[k];
            for (ImDrawVert &v : l->VtxBuffer) v.pos.x = v.pos.x * mx + dx, v.pos.y = v.pos.y * my + dy;
            for (ImDrawCmd &c : l->CmdBuffer) c.ClipRect = ImVec4(c.ClipRect.x * mx + dx, c.ClipRect.y * my + dy, c.ClipRect.z * mx + dx, c.ClipRect.w * my + dy);
        }
        cur[0] = rects[r][0], cur[1] = rects[r][1];
        ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)cmd);
    }
    if (restore) {   // back to the layout's own coordinates: undo the last offset, then the scale and the first offset
        for (int k = 0; k < dd->CmdListsCount; k++) {
            ImDrawList *l = dd->CmdLists[k];
            for (ImDrawVert &v : l->VtxBuffer) v.pos.x = (v.pos.x - cur[0]) / sx, v.pos.y = (v.pos.y - cur[1]) / sy;
            for (ImDrawCmd &c : l->CmdBuffer) c.ClipRect = ImVec4((c.ClipRect.x - cur[0]) / sx, (c.ClipRect.y - cur[1]) / sy, (c.ClipRect.z - cur[0]) / sx, (c.ClipRect.w - cur[1]) / sy);
        }
    }
    g_vr_n = 0;
}
#endif

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double win_w = target_w, win_h = target_h;
    // VR: the overlay is laid out in a virtual display of the first rect's width and the overlay's aspect, then placed into each rect (below)
    const bool vr = g_vr_n > 0 && g_vr_rect[0][2] > 8 && g_vr_rect[0][3] > 8;
    const double tw = vr ? g_vr_rect[0][2] : win_w, th = vr ? g_vr_rect[0][2] / g_vr_aspect : win_h;
    if (g_stream_laid && !g_stream_pass) {   // this present's frame was already laid out (and drawn into the stream's overlay image): draw the same frame into the window
        g_stream_laid = false;
        stream_draw_frame(cmd, ImGui::GetDrawData(), win_w, win_h, vr, g_sf_tw, g_sf_th, false);
        g_vr_n = 0;
        return;
    }
#endif
    if (xr_vrcfg_menu_toggle_take() && !g_kbd.load()) set_open(!g_open.load());   // (left X held 1 s on the Touch controllers: runtime/xr/xr_quest_input.c)
    bool open = g_open.load();
    // VR: the menu lives ONLY on the hand card (menu_render_card: its own transparent image, the live 3D world keeps running behind it). The eye images and the flat screen never
    // carry it (seen in play tests: a second big copy; a frozen world).
    const bool cp = g_card_pass;
    if (open && !cp && xr_view_menu_card()) { g_vr_n = 0; return; }
    static double hint_t0 = -1, hint_shown;   // the first-time hint: until the menu was opened once, 20 s of play per session
    bool vrhint = !cp && !open && !g_settings.vr_menu_hint_seen && xr_view_stereo() && xr_view_state_int() == 0 && hint_shown < 20.0;
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool radar = coop_radar_wanted() && !cp;
    bool kbd = g_kbd.load() == 1;
#if defined(__ANDROID__)
    bool touch = !open && touch_overlay_wanted();  // (the on-screen pad needs the ImGui pass every frame)
#else
    const bool touch = false;
#endif
    if (!open && !kbd && !touch && !vrhint && g_settings.perf_overlay == PERF_OFF && !inv && !trk && !chaos && !radar && !g_settings.free_cam) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    if (open || kbd) xr_pad_nav(io, win_w, win_h);   // (Touch controllers: VR)
#ifndef __APPLE__
    if (vr && io.MousePos.x > -1e8f) {  // (mouse: window pixels -> the virtual display of the first rect)
        io.MousePos.x = (io.MousePos.x - g_vr_rect[0][0]) * (float)(tw / g_vr_rect[0][2]);
        io.MousePos.y = (io.MousePos.y - g_vr_rect[0][1]) * (float)(th / g_vr_rect[0][3]);
    }
#endif
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
#if defined(__ANDROID__)
    float disp_scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (disp_scale > 1.0f) scale = fmaxf(scale, (float)(th / 1080.0) * (disp_scale * 0.45f));  // (0.75 made the menu fill the screen with two rows on a 3.25x phone)
    if (scale < 0.75f) scale = 0.75f;
#else
    if (scale < 0.45f) scale = 0.45f;
#endif
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (g_settings.perf_overlay != PERF_OFF && !cp) perf_overlay_draw(io, scale);
    if (shader_prep_active() && !cp) shader_prep_overlay_draw(io, scale);

    if (g_settings.free_cam && !cp) {
        // Free camera mode, bottom right, no text: an eye while it is on, a crossed-out eye while L toggled it off.
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        const float s = scale;
        const ImVec2 c(io.DisplaySize.x - 30 * s, io.DisplaySize.y - 28 * s);
        const float rx = 14 * s, ry = 8 * s;
        const bool on = input_free_cam_active();
        const ImU32 line = on ? IM_COL32(240, 235, 220, 80) : IM_COL32(240, 235, 220, 38);
        dl->AddBezierQuadratic(ImVec2(c.x - rx, c.y), ImVec2(c.x, c.y - ry * 1.6f), ImVec2(c.x + rx, c.y), line, 1.5f * s);
        dl->AddBezierQuadratic(ImVec2(c.x - rx, c.y), ImVec2(c.x, c.y + ry * 1.6f), ImVec2(c.x + rx, c.y), line, 1.5f * s);
        dl->AddCircleFilled(c, 3.2f * s, on ? IM_COL32(240, 235, 220, 120) : IM_COL32(240, 235, 220, 55));
        if (!on)
            dl->AddLine(ImVec2(c.x - rx * 0.9f, c.y + ry * 1.2f), ImVec2(c.x + rx * 0.9f, c.y - ry * 1.2f),
                        IM_COL32(240, 235, 220, 90), 1.5f * s);
    }

    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (radar) coop_radar_draw(io.DisplaySize, nullptr, scale);  // (co-op partner marker)
    if (vrhint) {   // First-time hint: how to open the menu
        hint_shown += io.DeltaTime;
        (void)hint_t0;
        const char *msg = "Hold left X for 1 second: the VR menu (settings, recenter, controls)";
        ImFont *hf = ImGui::GetFont();
        float hsz = ImGui::GetFontSize() * 1.1f;
        ImVec2 ts = hf->CalcTextSizeA(hsz, 1e9f, 0, msg);
        if (ts.x > io.DisplaySize.x - 48 * scale) hsz *= (io.DisplaySize.x - 48 * scale) / ts.x, ts = hf->CalcTextSizeA(hsz, 1e9f, 0, msg);   // (it lost both ends in the streamed / headset box)
        ImVec2 tp((io.DisplaySize.x - ts.x) * 0.5f, io.DisplaySize.y * 0.22f);   // (under the co-op notices' line at 0.12)
        ImDrawList *fl = ImGui::GetForegroundDrawList();
        fl->AddRectFilled(ImVec2(tp.x - 16 * scale, tp.y - 8 * scale), ImVec2(tp.x + ts.x + 16 * scale, tp.y + ts.y + 8 * scale), IM_COL32(10, 14, 20, 190), 10 * scale);
        fl->AddText(hf, hsz, tp, IM_COL32(255, 230, 150, 255), msg);
    }
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

#if defined(__ANDROID__)
    if (!open) {
        touch_overlay_render(io.DisplaySize.x, io.DisplaySize.y, scale);
    }
#endif

    if (open) {
        // dim the game behind the menu
        if (!cp) ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));   // (the card is just the menu: the world behind it is live)
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home.)
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Settings");
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? IM_COL32(236, 194, 84, 255) : IM_COL32(220, 216, 205, 255);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImDrawData *dd = ImGui::GetDrawData();
    stream_draw_frame(cmd, dd, win_w, win_h, vr, tw, th, g_stream_pass);
    if (g_stream_pass) g_stream_laid = true, g_sf_tw = tw, g_sf_th = th;
#endif
}

#ifndef __APPLE__
// VR: the open menu drawn alone into the current (cleared, transparent) image for the hand card quad layer (runtime/nvn/vulkan/device.c xr_present_card)
extern "C" void menu_render_card(void *cmd, uint32_t w, uint32_t h) {
    g_card_pass = true;
    menu_set_vr_rects(NULL, 0, 0);
    menu_render(cmd, w, h);
    g_card_pass = false;
}
#endif

// Anything to draw this present (the menu, the name dialog, toasts, the radar, the overlays)? The stream host asks before it makes its overlay image.
extern "C" bool menu_overlay_wanted(void) {
    return g_open.load() || g_kbd.load() == 1 || inventory_overlay_wanted() || tracker_overlay_wanted() || chaos_overlay_wanted() || coop_radar_wanted() || g_settings.perf_overlay != PERF_OFF || g_settings.free_cam;
}
#ifndef __APPLE__
// The stream host (runtime/nvn/vulkan/device.c): the overlay frame drawn into the stream's own transparent image (cmd is inside its rendering, w x h its size; the rect set by menu_set_vr_rects places it).
// The frame is kept: the window draw of the same present reuses it. False: nothing to draw this frame.
extern "C" bool menu_render_stream(void *cmd, uint32_t w, uint32_t h) {
    g_stream_laid = false;
    g_stream_pass = true;
    menu_render(cmd, w, h);
    g_stream_pass = false;
    return g_stream_laid;
}
#endif
