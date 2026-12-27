// Controller input: SDL keyboard/gamepad -> nn::hid Npad state.
//
// Both go through the player's bindings (runtime/hle/bindings.c, defaults there: keyboard WASD left stick, arrows
// d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter / Backspace = Plus / Minus, numpad 8/4/5/6 right stick;
// controller by position, Switch A = east).
#include <SDL3/SDL.h>
#include "joydual.h"
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#endif
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../nvn/nvn.h"
#include "../nvn/renderer.h"
#include "../settings.h"
#include "../input_bind.h"
#include "stick.h"
#include "motion.h"
#include "../frame_rate.h"
#include "../nvn/prompt_scheme.h"
#include "prompt_text.h"
#include "kat_dash.h"

extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN
};

_Static_assert(BTN_DOWN == BIND_DOWN && BTN_ZL == BIND_ZL, "bindings follow the button bits");

static _Atomic uint64_t key_buttons, pad_buttons;
static _Atomic uint64_t touch_buttons;
static _Atomic int32_t touch_lx, touch_ly, touch_rx, touch_ry;

void touch_set_buttons(uint64_t buttons) {
    atomic_store(&touch_buttons, buttons);
}

// The Touch controllers' pad (xr_controls_apply fills touch_*): the overlay menu / name dialog reads it for its own navigation while it has the controls (menu.mm xr_pad_nav).
static _Atomic bool xr_pad_seen;
static _Atomic float xr_ptr_u, xr_ptr_v;
static _Atomic bool xr_ptr_on;   // the right controller's laser hits the flat screen quad: u, v in 0..1 over it (menu.mm turns it into the mouse)
void input_xr_pointer_set(bool on, float u, float v) { atomic_store(&xr_ptr_u, u), atomic_store(&xr_ptr_v, v), atomic_store(&xr_ptr_on, on); }
bool input_xr_pointer(float *u, float *v) { *u = atomic_load(&xr_ptr_u), *v = atomic_load(&xr_ptr_v); return atomic_load(&xr_ptr_on); }
void input_xr_pad_note(void) { atomic_store(&xr_pad_seen, true); }
bool input_xr_pad_state(uint64_t *buttons, int32_t *lx, int32_t *ly) {
    if (!atomic_load(&xr_pad_seen)) return false;
    *buttons = atomic_load(&touch_buttons), *lx = atomic_load(&touch_lx), *ly = atomic_load(&touch_ly);
    return true;
}

void touch_set_sticks(int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    atomic_store(&touch_lx, lx);
    atomic_store(&touch_ly, ly);
    atomic_store(&touch_rx, rx);
    atomic_store(&touch_ry, ry);
}
static _Atomic int32_t key_lx, key_ly, key_rx, key_ry, pad_lx, pad_ly, pad_rx, pad_ry;
static _Atomic bool mouse_btn_left, mouse_btn_right, mouse_btn_middle, mouse_btn_x1, mouse_btn_x2;
static uint8_t keys_down[SDL_SCANCODE_COUNT];
static SDL_Gamepad *pad;
bool input_has_gamepad(void) {
    return pad != NULL;
}
static _Atomic int64_t sampling;
static _Atomic bool mouse_captured;
static bool mouse_skip_motion;
static _Atomic int32_t mouse_dx, mouse_dy, mouse_rx, mouse_ry;
static _Atomic int32_t mouse_slash_x, mouse_slash_y;
static _Atomic uint64_t mouse_slash_until, mouse_shield_until;
// Hold and swing: while left is held, the mouse's travel since the press is the sword stick (mouse_sx / mouse_sy, kept in
// its circle), so a flick swings that way and the game's own stick gestures work; mouse_swung: it went past half tilt
static _Atomic bool mouse_swinging, mouse_swung;
static _Atomic int32_t mouse_sx, mouse_sy;
static uint64_t mouse_frame_ns;

static bool mouse_unbound(int button) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) if (g_bind_key[i] == 512 + button) return false;
    return true;
}

static void mouse_add_motion(_Atomic int32_t *axis, float delta) {
    if (!isfinite(delta)) return;
    int32_t add = (int32_t)(fmaxf(-8192, fminf(8192, delta)) * 256), old = atomic_load(axis), next;
    do { next = old + add; next = next < -8388352 ? -8388352 : next > 8388352 ? 8388352 : next; }
    while (!atomic_compare_exchange_weak(axis, &old, next));
}

static void mouse_frame(uint64_t now) {
    double dt = mouse_frame_ns && now > mouse_frame_ns ? (now - mouse_frame_ns) * 1e-9 : 1.0 / 60;
    mouse_frame_ns = now;
    dt = fmax(1.0 / 240, fmin(.1, dt));
    double gain = 1400.0 / (60 * dt * 256) * g_settings.mouse_sens;
    int32_t dx = atomic_exchange(&mouse_dx, 0), dy = atomic_exchange(&mouse_dy, 0);
    mouse_rx = (int32_t)fmax(-32767, fmin(32767, dx * gain));
    mouse_ry = (int32_t)fmax(-32767, fmin(32767, -dy * gain));
    if (mouse_swinging) {  // (full tilt: 60 pixels of travel at 1x)
        double k = 32767.0 / (60 * 256) * g_settings.mouse_sens;
        double x = mouse_sx + dx * k, y = mouse_sy - dy * k, r = hypot(x, y);
        if (r > 32767) x *= 32767 / r, y *= 32767 / r;
        mouse_sx = (int32_t)x, mouse_sy = (int32_t)y;
        if (r > 16384) mouse_swung = true;
    }
}

// Host keys / buttons held by a test script (LARECOMP_HOST_INPUT, input_frame): they go through the bindings
static uint8_t test_keys[SDL_SCANCODE_COUNT];
static _Atomic uint32_t test_pad;
static _Atomic int32_t test_lx, test_ly;  // (a resting stick's drift: "lstick" in LARECOMP_HOST_INPUT)
static bool host_test;  // (then a real controller is left out: the player's own pad must not spoil the test)

static int held_key(int sc) {
    if (sc > 512 && sc <= 512 + 5) {
        int btn = sc - 512;
        if (btn == SDL_BUTTON_LEFT) return atomic_load(&mouse_btn_left);
        if (btn == SDL_BUTTON_MIDDLE) return atomic_load(&mouse_btn_middle);
        if (btn == SDL_BUTTON_RIGHT) return atomic_load(&mouse_btn_right);
        if (btn == SDL_BUTTON_X1) return atomic_load(&mouse_btn_x1);
        if (btn == SDL_BUTTON_X2) return atomic_load(&mouse_btn_x2);
        return 0;
    }
    return sc > 0 && sc < SDL_SCANCODE_COUNT && (keys_down[sc] || test_keys[sc]);
}

static bool mouse_item_mode(void) {
    return held_key(SDL_SCANCODE_LALT) || (mouse_btn_x1 && mouse_unbound(SDL_BUTTON_X1));
}

// Through the bindings (runtime/hle/bindings.c: g_bind_key), read on every key event, so a rebind applies at once.
static void recompute_keyboard(void) {
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (held_key(g_bind_key[i])) b |= 1ull << i;
    key_buttons = b;
    key_lx = (held_key(g_bind_key[BIND_LS_RIGHT]) - held_key(g_bind_key[BIND_LS_LEFT])) * 32767;
    key_ly = (held_key(g_bind_key[BIND_LS_UP]) - held_key(g_bind_key[BIND_LS_DOWN])) * 32767;
    key_rx = (held_key(g_bind_key[BIND_RS_RIGHT]) - held_key(g_bind_key[BIND_RS_LEFT])) * 32767;
    key_ry = (held_key(g_bind_key[BIND_RS_UP]) - held_key(g_bind_key[BIND_RS_DOWN])) * 32767;
}

// Controller buttons (and the triggers as buttons) -> Switch buttons through g_bind_pad; the sticks stay the sticks.
static void recompute_pad(void) {
    uint32_t host = test_pad;
    if (pad && !host_test) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1)) b |= 1ull << i;
    pad_buttons = b;
    if (!pad || host_test) { pad_lx = test_lx, pad_ly = test_ly, pad_rx = pad_ry = 0; return; }
    int32_t lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
    int32_t ly = -(int32_t)SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    int32_t rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
    int32_t ry = -(int32_t)SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    // Resting-pad drift must not become movement or sword input.
    input_stick_deadzone(&lx, &ly);
    input_stick_deadzone(&rx, &ry);
    pad_lx = lx; pad_ly = ly; pad_rx = rx; pad_ry = ry;
}

// Forget held keys (the menu took focus); the gamepad is re-read on its next event.
void input_reset(void) {
    memset(keys_down, 0, sizeof keys_down);
    atomic_store(&mouse_btn_left, false);
    atomic_store(&mouse_btn_right, false);
    atomic_store(&mouse_btn_middle, false);
    atomic_store(&mouse_btn_x1, false);
    atomic_store(&mouse_btn_x2, false);
    mouse_dx = mouse_dy = mouse_rx = mouse_ry = 0;
    mouse_slash_until = mouse_shield_until = 0;
    mouse_swinging = mouse_swung = false;
    mouse_sx = mouse_sy = 0;
    recompute_keyboard();
}

void input_mouse_update(void *win, bool playing) {
    SDL_Window *w = win;
    bool want = playing && g_is_skyward && g_settings.free_cam && g_settings.mouse_controls &&
                !menu_input_captured() && (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS);
    if (want == atomic_load(&mouse_captured)) return;
    if (!SDL_SetWindowRelativeMouseMode(w, want)) {
        LOG("[input] relative mouse mode: %s\n", SDL_GetError());
        return;
    }
    mouse_captured = want;
    mouse_skip_motion = want;  // The event that recaptured the cursor may still contain an absolute-mode delta.
    input_reset();
}

volatile int g_debug_frame_request;  // F9: dump the next frame's passes (build/pass_*.png) + draw log

// Events a test pushes (LARECOMP_HOST_INPUT type: / sdlkey: / sdlpad:) carry this device id: they go the whole way, menu first.
#define TEST_DEVICE 0x7E57u
static bool test_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return e->key.which == TEST_DEVICE;
    case SDL_EVENT_TEXT_INPUT: return e->text.windowID == TEST_DEVICE;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: return e->gbutton.which == TEST_DEVICE;
    default: return false;
    }
}

// Scripted test runs ignore the user's own input (a key or stick touched while a test drives Link spoils it):
// LARECOMP_NO_USER_INPUT=1, on by default whenever LARECOMP_INPUT / LARECOMP_DOORJUMP_TEST / LARECOMP_PLACE is set
// (or LARECOMP_HOST_INPUT / LARECOMP_BIND_TEST; LARECOMP_NO_USER_INPUT=0 lets it through again).
bool input_user_blocked(const SDL_Event *e) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        on = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                 getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (on) LOG("[input] scripted run: keyboard, mouse and controllers ignored\n");
    }
    if (!on) return false;
    if (test_event(e)) return false;  // (LARECOMP_HOST_INPUT type: / sdlkey: / sdlpad: - the test's own presses)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: case SDL_EVENT_JOYSTICK_ADDED:
    case SDL_EVENT_JOYSTICK_AXIS_MOTION:
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: case SDL_EVENT_JOYSTICK_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

// Controller family for the button prompts (runtime/nvn/texpatch.c): 0 Nintendo / other / none, 1 Xbox, 2 PlayStation, 3 Steam Controller.
// LARECOMP_PAD_TYPE=xbox|playstation|nintendo|steam pretends one is attached (tests).
static _Atomic int pad_family;
static void note_family(void) {
    int f = 0;
    if (pad) switch (SDL_GetGamepadType(pad)) {
        case SDL_GAMEPAD_TYPE_XBOX360: case SDL_GAMEPAD_TYPE_XBOXONE: f = 1; break;
        case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: f = 2; break;
        default: break;
    }
    if (pad) f = prompt_family(f, SDL_GetGamepadVendor(pad), SDL_GetGamepadProduct(pad));
    if (f != pad_family) LOG("[input] button prompts: %s controller\n", f == 1 ? "Xbox" : f == 2 ? "PlayStation" : f == 3 ? "Steam" : "Nintendo / other");
    pad_family = f;
}
int input_pad_family(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("LARECOMP_PAD_TYPE");
        env = !e ? -1 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") || !strcmp(e, "ps") ? 2 : !strcmp(e, "steam") ? 3 : 0;
    }
    return env >= 0 ? env : pad_family;
}
// What was used last, for the prompts of Auto (runtime/nvn/prompt_scheme.h prompt_use)
static PromptUse s_use;
static _Atomic int s_last_device;
int input_last_device(void) { return s_last_device; }
static void note_use(const SDL_Event *e) {
    int device = USE_NONE;
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: device = USE_PAD; break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: if (e->gaxis.value > 16000 || e->gaxis.value < -16000) device = USE_PAD; break;
    case SDL_EVENT_KEY_DOWN: if (!e->key.repeat) device = USE_KEYS; break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: device = USE_KEYS; break;
    case SDL_EVENT_MOUSE_MOTION: if (e->motion.xrel * e->motion.xrel + e->motion.yrel * e->motion.yrel >= 64) device = USE_KEYS; break;
    default: break;
    }
    if (device != USE_NONE) s_last_device = prompt_use(&s_use, device, SDL_GetTicks());
}

// A controller is open (or LARECOMP_PAD_TYPE pretends one): Auto prompts follow it, else the keyboard's
bool input_pad_connected(void) { return pad || getenv("LARECOMP_PAD_TYPE"); }

// The controller's motion, for the game's six-axis sensor (gyro aiming and the motion camera, which the game offers
// with a Pro Controller): written by sensor events on the main thread, read by GetSixAxisSensorState on the game's.
// Switch units and axes (runtime/hle/motion.h): acceleration in g, angular velocity in rotations / s, angle in
// rotations, q the controller's orientation since it was connected.
static pthread_mutex_t motion_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { bool on; float acc[3], vel[3], angle[3], q[4]; uint64_t t; } motion = {.q = {0, 0, 0, 1}};

// Rest bias and clock ratio per source (motion.h): the controller's (SDL gamepad sensor events) and the phone's own gyro
// (which == 0). A new controller starts both afresh; the phone's bias is kept.
static MotionBias bias_pad, bias_phone;
static MotionClock clock_pad;
static void motion_reset(bool on) {
    pthread_mutex_lock(&motion_lock);
    memset(&motion, 0, sizeof motion);
    memset(&bias_pad, 0, sizeof bias_pad);
    memset(&clock_pad, 0, sizeof clock_pad);
    motion.q[3] = 1;
    motion.on = on;
    pthread_mutex_unlock(&motion_lock);
}

static const MotionMap *motion_axes(void) {  // (main thread only)
    static MotionMap m;
    static bool done;
    if (!done) {
        done = true;
        const char *e = getenv("LARECOMP_GYRO_MAP");
        if (!e || !motion_parse_map(e, &m)) {
            if (e) LOG("[input] LARECOMP_GYRO_MAP=%s: not like \"x,-z,y\", ignored\n", e);
            motion_parse_map("x,-z,y", &m);
        }
    }
    return &m;
}

static void motion_sample(const SDL_GamepadSensorEvent *s) {
    float v[3];
    motion_map(motion_axes(), s->data, v);
    if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) return;  // (a broken driver's sample: never into the angles)
    bool phone = s->which == 0;
    bool menu = menu_input_captured();  // (the overlay has the controls: the aim stays where it was, no jump after)
    uint64_t t = s->sensor_timestamp ? s->sensor_timestamp : s->timestamp;
    pthread_mutex_lock(&motion_lock);
    if (s->sensor == SDL_SENSOR_ACCEL) {
        for (int i = 0; i < 3; i++) motion.acc[i] = -v[i] / SDL_STANDARD_GRAVITY;  // (SDL: the push against gravity)
    } else if (s->sensor == SDL_SENSOR_GYRO) {
        float dt;
        if (phone) {
            dt = motion.t && t > motion.t ? (float)((double)(t - motion.t) * 1e-9) : 0;
            if (dt > 0.1f) dt = 0;  // (a gap: the sensor slept, or events were held up)
        } else {  // (a controller's sensor clock can run fast against real time: motion_clock_dt measures and corrects it)
            dt = motion_clock_dt(&clock_pad, s->sensor_timestamp, s->timestamp ? s->timestamp : SDL_GetTicksNS());
        }
        if (!isfinite(dt) || dt < 0) dt = 0;
        motion.t = t;
        {   // the rest bias: learned while the sensor has been still for 1.5 s, then taken off
            MotionBias *b = phone ? &bias_phone : &bias_pad;
            motion_bias_feed(b, v, motion.acc, s->timestamp ? s->timestamp : SDL_GetTicksNS());
            if (b->ready) for (int i = 0; i < 3; i++) v[i] -= b->bias[i];
        }
        // (gyro_sens scales the turn, so the angle and orientation below follow it too; a third-party pad in
        // Switch mode can report a much faster gyro than a Pro Controller)
        for (int i = 0; i < 3; i++) motion.vel[i] = menu ? 0 : v[i] / (2 * (float)M_PI) * g_settings.gyro_sens;
        for (int i = 0; i < 3; i++) motion.angle[i] += motion.vel[i] * dt;
        motion_integrate(motion.q, motion.vel, dt);
        if (!isfinite(motion.q[0] + motion.q[1] + motion.q[2] + motion.q[3])) memset(motion.q, 0, sizeof motion.q), motion.q[3] = 1;
    }
    pthread_mutex_unlock(&motion_lock);
}

// A gamepad with no axis at all is not a controller to play with: a phone's fingerprint sensor can register one (seen on
// the OnePlus 7 Pro's "gf_input": navigation keys and a BTN_EAST). Left out wherever the app asks whether a
// controller is connected, so the touch controls show and it never takes the game's pad. LARECOMP_PAD_ANY=1: all count.
// The answer is kept per id (SDL gives a reconnected device a new one). (ported from the sister Breath of the Wild project)
bool input_pad_usable(uint32_t id) {
    static int any = -1;
    if (any < 0) any = getenv("LARECOMP_PAD_ANY") && atoi(getenv("LARECOMP_PAD_ANY"));
    if (any) return true;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint32_t id; bool usable; } seen[16];
    static unsigned nseen;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < nseen && i < 16; i++)
        if (seen[i].id == id) { bool u = seen[i].usable; pthread_mutex_unlock(&lock); return u; }
    pthread_mutex_unlock(&lock);
    SDL_Gamepad *g = SDL_OpenGamepad((SDL_JoystickID)id);  // (counted: closing it leaves another opener's open)
    int axes = g ? SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(g)) : -1;
    bool usable = axes != 0;  // (one that can't be opened: as before)
    if (!usable) LOG("[input] gamepad %u: %s has no axes - not a controller, left out (LARECOMP_PAD_ANY=1: counted)\n",
                     (unsigned)id, SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "(unnamed)");
    if (g) SDL_CloseGamepad(g);
    pthread_mutex_lock(&lock);
    seen[nseen % 16].id = id, seen[nseen % 16].usable = usable;
    nseen++;
    pthread_mutex_unlock(&lock);
    return usable;
}
// The first usable gamepad's id, other than `skip` (0: none)
uint32_t input_pad_first_except(uint32_t skip) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    uint32_t first = 0;
    for (int i = 0; ids && i < n && !first; i++) if (ids[i] != skip && input_pad_usable(ids[i])) first = ids[i];
    SDL_free(ids);
    return first;
}
uint32_t input_pad_first(void) { return input_pad_first_except(0); }
bool input_pad_present(void) { return input_pad_first() != 0; }

static void pad_opened(void);
static bool pad_try_open(uint32_t id) {  // true: `pad` is this one now
    if (!id || !input_pad_usable(id)) return false;
    pad = SDL_OpenGamepad(id);
    if (pad) pad_opened();
    return pad != NULL;
}

static void pad_opened(void) {  // its name, its button prompts, its gyro (DualSense, DualShock 4, Switch controllers)
    bool gyro = SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true);
    if (gyro && SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
    const char *pname = SDL_GetGamepadName(pad);
    LOG("[input] gamepad: %s (%s)\n", pname ? pname : "controller", gyro ? "gyro" : "no gyro");
#if defined(__ANDROID__)
    char msg[128];
    snprintf(msg, sizeof(msg), "Controller Connected: %s", pname ? pname : "Gamepad");
    SDL_ShowAndroidToast(msg, 0, -1, 0, 0);
#endif
    note_family();
    motion_reset(gyro);
}

void input_handle_event(const SDL_Event *e) {
    note_use(e);
    static bool scanned;  // pads present at startup: their ADDED event may have gone to the start screen's loop
    if (!scanned) {
        scanned = true;
#if defined(__ANDROID__)
        const char *pref = SDL_GetAndroidExternalStoragePath();
        if (pref) {
            char map_path[512];
            snprintf(map_path, sizeof(map_path), "%s/gamecontrollerdb.txt", pref);
            int added = SDL_AddGamepadMappingsFromFile(map_path);
            if (added > 0) {
                LOG("[input] Loaded %d custom gamepad mappings from %s\n", added, map_path);
            }
        }
#endif
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n && !pad; i++) pad_try_open(ids[i]);  // (the first usable one)
        SDL_free(ids);
#if defined(__ANDROID__)
        int count = 0;
        SDL_SensorID *sensors = SDL_GetSensors(&count);
        if (sensors) {
            for (int i = 0; i < count; i++) {
                SDL_SensorType type = SDL_GetSensorTypeForID(sensors[i]);
                if (type == SDL_SENSOR_GYRO) {
                    SDL_Sensor *s = SDL_OpenSensor(sensors[i]);
                    if (s) {
                        LOG("[input] Android Gyroscope opened (ID %u)\n", (unsigned int)sensors[i]);
                        motion_reset(true);
                    }
                } else if (type == SDL_SENSOR_ACCEL) {
                    SDL_Sensor *s = SDL_OpenSensor(sensors[i]);
                    if (s) {
                        LOG("[input] Android Accelerometer opened (ID %u)\n", (unsigned int)sensors[i]);
                    }
                }
            }
            SDL_free(sensors);
        }
#endif
    }
    switch (e->type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        input_reset();
        break;
#if defined(__ANDROID__)
    case SDL_EVENT_SENSOR_UPDATE: {
        SDL_SensorType stype = SDL_GetSensorTypeForID(e->sensor.which);
        if (stype == SDL_SENSOR_GYRO || stype == SDL_SENSOR_ACCEL) {
            SDL_GamepadSensorEvent gs;
            memset(&gs, 0, sizeof gs);
            gs.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
            gs.which = 0;
            gs.sensor = stype;
            memcpy(gs.data, e->sensor.data, sizeof(float) * 3);
            gs.sensor_timestamp = e->sensor.sensor_timestamp;
            gs.timestamp = e->sensor.timestamp;
            motion_sample(&gs);
        }
        break;
    }
#endif
    case SDL_EVENT_MOUSE_MOTION:
        if (mouse_captured && !menu_input_captured()) {
            if (mouse_skip_motion) { mouse_skip_motion = false; break; }
            mouse_add_motion(&mouse_dx, e->motion.xrel);
            mouse_add_motion(&mouse_dy, e->motion.yrel);
        }
        break;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat) g_debug_frame_request = 1;
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        recompute_keyboard();
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!menu_input_captured()) {
            bool down = (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            uint8_t btn = e->button.button;
            if (btn == SDL_BUTTON_LEFT) atomic_store(&mouse_btn_left, down);
            else if (btn == SDL_BUTTON_RIGHT) atomic_store(&mouse_btn_right, down);
            else if (btn == SDL_BUTTON_MIDDLE) atomic_store(&mouse_btn_middle, down);
            else if (btn == SDL_BUTTON_X1) atomic_store(&mouse_btn_x1, down);
            else if (btn == SDL_BUTTON_X2) atomic_store(&mouse_btn_x2, down);
            recompute_keyboard();
            if (down && mouse_captured && mouse_unbound(btn)) {
                uint64_t now = SDL_GetTicks();
                if (btn == SDL_BUTTON_LEFT && !((key_buttons | pad_buttons) & (1ull << BTN_ZR)) && !mouse_item_mode()) {
                    mouse_sx = mouse_sy = 0;
                    mouse_swung = false;
                    mouse_swinging = true;
                }
                if (btn == SDL_BUTTON_RIGHT && !mouse_item_mode()) mouse_shield_until = now + 80;
            }
            if (!down && btn == SDL_BUTTON_LEFT && mouse_swinging) {  // released without swinging: a horizontal slash
                mouse_swinging = false;
                mouse_sx = mouse_sy = 0;
                if (!mouse_swung && !mouse_item_mode()) mouse_slash_x = 32767, mouse_slash_y = 0, mouse_slash_until = SDL_GetTicks() + 100;
            }
        }
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!pad) pad_try_open(e->gdevice.which);  // (a pad added later, with none open)
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (pad && SDL_GetGamepadID(pad) == e->gdevice.which) {
            // (its sensors off: a controller left streaming its gyro drains it and floods the event queue)
            if (SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO)) SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, false);
            if (SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, false);
            SDL_CloseGamepad(pad);
            pad = NULL;
            note_family();
            motion_reset(false);
            pad_try_open(input_pad_first_except(e->gdevice.which));  // (another one still connected: it takes over)
#if defined(__ANDROID__)
            SDL_ShowAndroidToast("Controller Disconnected", 0, -1, 0, 0);
#endif
        }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        if (pad && !host_test && SDL_GetGamepadID(pad) == e->gsensor.which) motion_sample(&e->gsensor);
        break;
    }
}

// Scripted input for testing: LARECOMP_INPUT="frame:BUTTON:frames,..." (BUTTON = A,B,X,Y,L,R,ZL,ZR,PLUS,
// MINUS,LEFT,UP,RIGHT,DOWN, or STICK_UP/DOWN/LEFT/RIGHT, RSTICK_UP/DOWN/LEFT/RIGHT, STICK_<degrees>: full tilt at
// that angle, 0 = right, 90 = up).
static _Atomic uint64_t script_buttons;
static _Atomic int32_t script_lx, script_ly, script_rx, script_ry;

// Tests of the bindings, through them like a real player:
// LARECOMP_HOST_INPUT="frame:key:<SDL key name>:frames,frame:pad:<button>:frames,..." holds a host key / controller
//   button (names as in larecomp.ini's bind_* lines: "Z", "Keypad 0", "south", "ltrigger"...);
//   "frame:lstick:<x>/<y>:frames" holds the controller's left stick there (raw SDL units, y up: a drifting stick).
// "frame:type:<text>" types <text> as real key events (down, text, up per character), through the overlay menu / name
//   entry first like a player's typing; "{Escape}" (any SDL key name) presses that key. No ',' or ':' in <text>.
// "frame:sdlpad:<button>:frames" / "frame:sdlkey:<key>:frames" hold a controller button / key as real events (down
//   at frame, up `frames` later): they reach menus and the on-screen keyboard first, as a player's would.
// "frame:shot:<name>" saves the window (game + menus) to build/<name>.png.
// LARECOMP_BIND_TEST="frame:pad|key:<input>:<host>,..." starts a rebind capture of <input> (bind_* name: a, zl,
//   ls_up...) at that frame (the Controls tab shows it waiting) and presses <host> 90 frames later ("esc" cancels,
//   "wait" lets it time out); "frame:reset:pad|key" resets to the defaults.
static void push_key(SDL_Scancode sc, SDL_Keymod mod, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.which = TEST_DEVICE, e.key.scancode = sc, e.key.mod = mod, e.key.down = down;
    e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
    SDL_PushEvent(&e);
}
static void test_push(uint64_t frame, unsigned long start, unsigned long len, const char *dev, const char *arg) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    if (!strcmp(dev, "shot")) {
        extern char g_window_shot_request[256];  // runtime/hle/hookshot.c
        if (frame == start) snprintf(g_window_shot_request, sizeof g_window_shot_request, "build/%s.png", arg);
        return;
    }
    if (!strcmp(dev, "sdlkey")) {
        if (frame == start || frame == start + len) push_key(SDL_GetScancodeFromName(arg), SDL_KMOD_NONE, frame == start);
        return;
    }
    if (!strcmp(dev, "sdlpad")) {
        int b = bind_pad_from_name(arg);
        if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.which = TEST_DEVICE, e.gbutton.button = (Uint8)b, e.gbutton.down = frame == start;
        SDL_PushEvent(&e);
        return;
    }
    if (frame != start) return;
    LOG("[input] test: typing \"%s\"\n", arg);
    static char ascii[128][2];  // (a text event keeps a pointer to its text: these live on)
    for (const char *p = arg; *p; p++) {
        if (*p == '{' && strchr(p, '}')) {  // a named key
            char nm[32];
            size_t n = (size_t)(strchr(p, '}') - p - 1);
            snprintf(nm, sizeof nm, "%.*s", (int)(n < sizeof nm ? n : sizeof nm - 1), p + 1);
            SDL_Scancode sc = SDL_GetScancodeFromName(nm);
            push_key(sc, SDL_KMOD_NONE, true), push_key(sc, SDL_KMOD_NONE, false);
            p += n + 1;
            continue;
        }
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey((SDL_Keycode)tolower((unsigned char)*p), &mod);
        if (isupper((unsigned char)*p)) mod |= SDL_KMOD_LSHIFT;
        push_key(sc, mod, true);
        int c = *p & 0x7f;
        ascii[c][0] = (char)c;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.windowID = TEST_DEVICE, e.text.text = ascii[c];
        SDL_PushEvent(&e);
        push_key(sc, mod, false);
    }
}

static void host_test_frame(uint64_t frame) {
    static const char *hspec, *bspec;
    static int init;
    if (!init) { init = 1; hspec = getenv("LARECOMP_HOST_INPUT"); bspec = getenv("LARECOMP_BIND_TEST"); host_test = hspec; }
    static char live_spec[16384];
    const char *live_path = getenv("LARECOMP_INPUT_FILE");
    if (live_path) {
        FILE *f = fopen(live_path, "rb");
        size_t n = f ? fread(live_spec, 1, sizeof live_spec - 1, f) : 0;
        if (f) fclose(f);
        live_spec[n] = 0;
        hspec = live_spec;
        host_test = true;
    }
    char buf[2048];
    if (hspec) {
        uint8_t keys[SDL_SCANCODE_COUNT] = {0};
        uint32_t padm = 0;
        int32_t sx = 0, sy = 0;
        snprintf(buf, sizeof buf, "%s", hspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0, len = 10;
            char dev[8] = "", name[400] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%399[^:]:%lu", &start, dev, name, &len) < 3) continue;
            if (!strcmp(dev, "type") || !strcmp(dev, "sdlpad") || !strcmp(dev, "sdlkey") || !strcmp(dev, "shot")) {
                test_push(frame, start, len, dev, name);
                continue;
            }
            if (frame < start || frame >= start + len) continue;
            if (!strcmp(dev, "key")) { SDL_Scancode sc = SDL_GetScancodeFromName(name); if (sc) keys[sc] = 1; }
            else if (!strcmp(dev, "lstick")) sscanf(name, "%d/%d", &sx, &sy);
            else { int h = bind_pad_from_name(name); if (h >= 0) padm |= 1u << h; }
        }
        bool kch = memcmp(keys, test_keys, sizeof keys) != 0, pch = padm != test_pad || sx != test_lx || sy != test_ly;
        memcpy(test_keys, keys, sizeof keys);
        test_pad = padm;
        test_lx = sx, test_ly = sy;
        if (kch) recompute_keyboard();
        if (pch) recompute_pad();
    }
    if (bspec) {
        snprintf(buf, sizeof buf, "%s", bspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0;
            char dev[8] = "", in[16] = "", host[40] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%15[a-z_]:%39[^:]", &start, dev, in, host) < 3) continue;
            if (!strcmp(dev, "reset")) { if (frame == start) bind_reset(!strcmp(in, "key") ? BIND_DEV_KEY : BIND_DEV_PAD); continue; }
            int d = !strcmp(dev, "key") ? BIND_DEV_KEY : BIND_DEV_PAD;
            if (frame == start) {
                LOG("[input] test: capture %s %s\n", dev, in);
                bind_capture_begin(d, bind_slot_from_name(in));
            }
            if (frame == start + 90 && strcmp(host, "wait")) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                if (!strcmp(host, "esc") || d == BIND_DEV_KEY) {
                    e.type = SDL_EVENT_KEY_DOWN;
                    e.key.scancode = !strcmp(host, "esc") ? SDL_SCANCODE_ESCAPE : SDL_GetScancodeFromName(host);
                } else {
                    int h = bind_pad_from_name(host);
                    if (h >= PADB_LTRIGGER) {
                        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                        e.gaxis.axis = h == PADB_LTRIGGER ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                        e.gaxis.value = 32767;
                    } else {
                        e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                        e.gbutton.button = (Uint8)h;
                    }
                }
                bind_capture_event(&e);
            }
        }
    }
}

static uint64_t g_pad_obj;
volatile uint64_t g_pad_last_buttons;   // the buttons the game was last given (xr_lock.c: ZL held = lock-on)
// Motion controls switched on in a running game (sword_probe.c): it puts up its card ("Point the Joy-Con (R) at the screen and press Y") and takes nothing
// else until Y. No flag of the card itself is known (xr_view.c's OFF_TUT reads "Invisible" with it up), so Y is pressed for the player by what IS seen:
// within 10 s of OUR switch, only while Link's tick (which calls motion_option_tick) has stood still for half a second, at most 3 times, never once the
// player presses a button. With motion controls Y is the game's gyro reset. It has to run here, at a pad read: nothing of Link runs with the card up.
static _Atomic uint64_t card_switched, card_tick;   // plat_now_ns
void input_card_switched(bool on) { atomic_store(&card_switched, on ? plat_now_ns() : 0); }
void input_card_tick(void) { atomic_store(&card_tick, plat_now_ns()); }
static void card_after_switch(uint64_t held) {
    static uint64_t of, last;
    static int pressed;
    const uint64_t at = atomic_load(&card_switched), now = plat_now_ns();
    if (!at) return;
    if (at != of) of = at, last = 0, pressed = 0;
    if (held || pressed >= 3 || now - at > 10000000000ull) {
        LOG("[input] the controller card: done watching this switch after %d presses (%s)\n", pressed, held ? "the player pressed a button" : pressed >= 3 ? "three presses" : "10 s over");
        atomic_store(&card_switched, 0); return;
    }
    if (now - atomic_load(&card_tick) < 500000000ull || now - at < 1500000000ull || (last && now - last < 2500000000ull)) return;
    extern volatile int g_inject_y;
    g_inject_y = 1, last = now, pressed++;
    LOG("[input] the controller card: Y pressed for the player (%d)\n", pressed);
}
volatile int g_inject_y;     // frames to hold Y for the game (xr_view.c: the controller-calibration card is answered for the player)
volatile int g_inject_plus;  // frames to hold Plus for the game (movie.c: A/B skip the opening on rando seeds)
RT_ON_RESET(input_reboot_reset) { g_pad_obj = 0; g_inject_plus = 0; input_reset(); mouse_frame_ns = 0; }
void input_frame(uint64_t frame) {
    mouse_frame(SDL_GetTicksNS());
    if (g_pad_obj && getenv("LARECOMP_DUMP_PAD") && frame % 600 == 0) {
        const uint8_t *m = (const uint8_t *)(uintptr_t)(g_pad_obj - 0x98);
        LOG("[pad] mgr %llx 4e0=%u 4e4=%u 4e8=%u 548=%#x 54c..=%02x %02x %02x 56c=%02x\n", g_pad_obj - 0x98,
            *(uint32_t *)(m + 0x4e0), *(uint32_t *)(m + 0x4e4), *(uint32_t *)(m + 0x4e8), *(uint32_t *)(m + 0x548),
            m[0x54c], m[0x54d], m[0x54e], m[0x56c]);
        for (int i = 0; i < 9; i++) {
            const uint8_t *o = m + 0x98 + 0x48 * i;
            uint64_t player = *(uint64_t *)(m + 0x10 * i);
            LOG("[pad]  ctl%d id %#x style %#x btn %#x conn %d %d | player %llx [8]=%u\n", i, *(uint32_t *)(o + 8),
                *(uint32_t *)(o + 0xc), *(uint32_t *)(o + 0x14), o[0x44], o[0x45], player,
                player ? *(uint32_t *)(uintptr_t)(player + 8) : 0);
        }
    }
    extern void watch_arm(void);
    watch_arm();
    host_test_frame(frame);
    const char *spec = getenv("LARECOMP_INPUT");
    // Optional live test script: edit frame:BUTTON:duration entries without
    // restarting a long gameplay reproduction. Inactive in normal gameplay.
    static char file_spec[16384];
    const char *script_path = getenv("LARECOMP_INPUT_FILE");
    if (script_path) {
        FILE *f = fopen(script_path, "rb");
        size_t n = f ? fread(file_spec, 1, sizeof file_spec - 1, f) : 0;
        if (f) fclose(f);
        file_spec[n] = 0;
        spec = file_spec;
    }
    // (the test probe's "btn" holds, runtime/hle/combat_probe.c, are applied below: with LARECOMP_CPROBE=1 go on without a script, or they are silently lost)
    const char *probe = getenv("LARECOMP_CPROBE");
    if (!spec && probe && *probe == '1') spec = "";
    if (!spec) return;
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS",
                                        "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    static char buf[16384];  // (long scripted sessions: the perf walk is ~4 KB)
    snprintf(buf, sizeof buf, "%s", spec);
    extern bool autoload_script_frame(uint64_t *frame);  // LARECOMP_AUTOLOAD_T0=1: script frames count from the loaded stage (runtime/hle/autoload.c)
    uint64_t sframe = frame;
    if (!autoload_script_frame(&sframe)) buf[0] = 0;  // (still loading: no scripted input yet)
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        unsigned long start = 0, len = 10;
        char name[32] = "";
        if (sscanf(tok, "%lu:%31[A-Z_0-9]:%lu", &start, name, &len) < 2) continue;
        if (sframe < start || sframe >= start + len) continue;
        if (!strcmp(name, "STICK_UP")) ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) rx = 32767;
        else if (!strncmp(name, "STICK_", 6) && name[6] >= '0' && name[6] <= '9') {
            double r = atoi(name + 6) * 3.14159265358979 / 180;
            lx = (int32_t)lround(cos(r) * 32767), ly = (int32_t)lround(sin(r) * 32767);
        }
        for (int i = 0; i < 16; i++) if (!strcmp(name, names[i])) b |= 1ull << i;
    }
    if (getenv("LARECOMP_COOP_DOORTEST") || getenv("LARECOMP_COOP_DOORWALK")) {  // the two-player door test, the walk legs (runtime/coop/coop_flags.c)
        extern void coop_door_test_input(uint64_t *btn, int32_t *lx, int32_t *ly);
        coop_door_test_input(&b, &lx, &ly);
    }
    if (getenv("LARECOMP_COOP_WHEEL_TEST")) {  // the partner-item play test (runtime/coop/coop_flags.c)
        extern void coop_wheel_test_input(uint64_t frame, uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
        coop_wheel_test_input(frame, &b, &lx, &ly, &rx, &ry);
    }
    if (getenv("LARECOMP_P1_SCRIPT")) {  // Link 1's input relative to the second Link's appearance (runtime/coop/partner_link.c)
        extern void rt_partner_link_p1_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
        rt_partner_link_p1_input(&b, &lx, &ly, &rx, &ry);
    }
    {  // (runtime/hle/combat_probe.c, off unless LARECOMP_CPROBE=1)
        extern void combat_probe_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
        combat_probe_input(&b, &lx, &ly, &rx, &ry);
    }
    {  // test hooks steering the stick (runtime/hle/doorjump.c LARECOMP_DOORJUMP_TEST)
        extern int32_t g_test_lx, g_test_ly;
        extern uint64_t g_test_stick_until;
        if (frame < g_test_stick_until) { lx = g_test_lx; ly = g_test_ly; }
        extern uint64_t g_test_buttons, g_test_buttons_until;  // (LARECOMP_PLACE action script)
        if (frame < g_test_buttons_until) b |= g_test_buttons;
    }
    static int a_log = -1, a_down, a_n;   // (test runs: say that the scripted A presses reach the game)
    if (a_log < 0) a_log = getenv("LARECOMP_COOP_TEST_WALK") != NULL;
    if (a_log) { int d = (int)(b & 1); if (d && !a_down && ++a_n % 10 == 1) LOG("[input] scripted A press %d (frame %llu)\n", a_n, (unsigned long long)frame); a_down = d; }
    if (script_path) {   // (the live test file: say what reached the game and when, so a press that did nothing can be told from one that never arrived)
        static uint64_t was_b;
        static int32_t was_lx, was_ly;
        static unsigned said;
        if ((b != was_b || lx != was_lx || ly != was_ly) && said < 2000)
            said++, LOG("[input] script frame %llu: buttons %llx, left stick %d %d\n", (unsigned long long)frame, (unsigned long long)b, (int)lx, (int)ly);
        was_b = b, was_lx = lx, was_ly = ly;
    }
    script_buttons = b;
    script_lx = lx;
    script_ly = ly;
    script_rx = rx;
    script_ry = ry;
}

extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)

// Buttons held right now (keyboard, gamepad, test script), independent of whether the game polls (movies).
uint64_t input_buttons_now(void) { return (menu_input_captured() ? 0 : key_buttons | pad_buttons | atomic_load(&touch_buttons)) | script_buttons; }

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// Free camera look, session toggle: a short L press switches it off/on without touching the setting
// (the setting itself is g_settings.free_cam). Holding L longer than FREE_CAM_TAP_MS does nothing, so a
// held L keeps its game function. free_cam_l_down / free_cam_l_ms are the press edge and its time.
enum { FREE_CAM_TAP_MS = 300 };
static bool free_cam_on = true;
static bool free_cam_active;
static bool free_cam_l_down;
static uint64_t free_cam_l_ms;

// For the on-screen indicator (runtime/ui/menu.mm).
bool input_free_cam_active(void) { return free_cam_active; }
RT_ON_RESET(free_camera_reset) { free_cam_on = true; free_cam_l_down = false; free_cam_active = false; }

static uint64_t free_camera_input(uint64_t b, int32_t *right_x, int32_t *right_y, uint64_t now, bool captured) {
    if (!g_is_skyward || captured) { free_cam_l_down = false; free_cam_active = false; return b; }
    int32_t rx = *right_x, ry = *right_y;
    // Free camera look: moving the right stick acts as if L were held too, so the camera turns without
    // needing to hold L first. rx/ry already have the deadzone applied above.
    //  - A short L press is a session toggle (off/on, the setting stays as it is).
    //  - Holding L while it is on turns the free camera off for the hold and withholds L itself, so the right
    //    stick swings the sword; releasing L brings the free camera back (the setting is not changed).
    //  - While using items (ZR), targeting (ZL) or holding the pouch wheel (R) it is off anyway: the
    //    stick keeps its game action there.
    //  - free_cam_sens scales the stick for the camera only (1.00x = the game's own speed).
    if (g_settings.free_cam) {
        const bool l_now = (b & (1ull << BTN_L)) != 0;
        if (l_now && !free_cam_l_down) {   // press: remember when it started
            free_cam_l_down = true;
            free_cam_l_ms = now;
        } else if (!l_now && free_cam_l_down) {   // release: a short tap toggles, a hold does not
            free_cam_l_down = false;
            if (now - free_cam_l_ms <= FREE_CAM_TAP_MS) {
                free_cam_on = !free_cam_on;
                LOG("[freecam] free camera %s (short L press)\n", free_cam_on ? "on" : "off");
            }
        }
        const bool hold_off = l_now && free_cam_on;   // L held while the eye is on: the stick fights
        if (hold_off) b &= ~(1ull << BTN_L);          // ...without the game seeing L+stick (its camera)
        // (R3 too: rolling and the sword pull press the right stick, which nudges it - as L + R3 the game ignored them, #86)
        const bool r_held = (b & ((1ull << BTN_R) | (1ull << BTN_RSTICK))) != 0;
        const bool zl_held = (b & (1ull << BTN_ZL)) != 0, zr_held = (b & (1ull << BTN_ZR)) != 0;
        if (!free_cam_on || hold_off || r_held || zl_held || zr_held) {
            // no free camera: the stick keeps its own game action (sword, aim, item wheel)
        } else if (rx || ry) {
            const float sens = g_settings.free_cam_sens;
            if (sens > 0.0f && sens != 1.0f) {
                rx = clamp_axis((int32_t)((float)rx * sens));
                ry = clamp_axis((int32_t)((float)ry * sens));
            }
            b |= 1ull << BTN_L;
        }
    } else {
        free_cam_on = true;   // switching the setting back on starts with the free camera active
        free_cam_l_down = false;
    }
    free_cam_active = g_settings.free_cam && free_cam_on && !(b & ((1ull << BTN_R) | (1ull << BTN_RSTICK) | (1ull << BTN_ZL) | (1ull << BTN_ZR))) && !free_cam_l_down;
    *right_x = rx; *right_y = ry;
    b &= ~(0xfull << 20);
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    return b;
}

static bool mouse_input(uint64_t *buttons, int32_t *rx, int32_t *ry, uint64_t now, bool captured) {
    if (!mouse_captured || captured || !g_is_skyward || !g_settings.free_cam || !g_settings.mouse_controls) return false;
    uint64_t b = *buttons;
    bool item_mode = mouse_item_mode();
    if (item_mode) mouse_slash_until = 0;
    if (mouse_btn_right && mouse_unbound(SDL_BUTTON_RIGHT)) b |= 1ull << BTN_ZL;
    if (!item_mode && now < mouse_shield_until && mouse_unbound(SDL_BUTTON_RIGHT)) b |= 1ull << BTN_LSTICK;
    if (mouse_btn_x2 && mouse_unbound(SDL_BUTTON_X2)) b |= 1ull << BTN_R;
    bool thrust = !item_mode && mouse_btn_middle && mouse_unbound(SDL_BUTTON_MIDDLE);
    if (thrust) b |= 1ull << BTN_RSTICK;
    bool item = item_mode || (b & (1ull << BTN_ZR)) != 0;
    if (item_mode && mouse_btn_left && mouse_unbound(SDL_BUTTON_LEFT)) b |= 1ull << BTN_ZR;
    bool slash = !item && now < mouse_slash_until && mouse_unbound(SDL_BUTTON_LEFT);
    bool swing = !item && mouse_swinging;
    // A click starts at neutral, then flicks the stick; time-based pulses work at both 60 and 120 FPS.
    if (swing) {
        *rx = mouse_sx;
        *ry = mouse_sy;
    } else if (slash) {
        bool neutral = mouse_slash_until - now > 80;
        *rx = neutral ? 0 : mouse_slash_x;
        *ry = neutral ? 0 : mouse_slash_y;
    } else if (item || (b & (1ull << BTN_R)) || (free_cam_on && !(b & (1ull << BTN_ZL)))) {
        *rx = clamp_axis(*rx + mouse_rx); *ry = clamp_axis(*ry + mouse_ry);
    }
    if (slash || swing || thrust || item_mode) b &= ~(1ull << BTN_L);
    *buttons = b;
    return slash || swing || thrust || item_mode;
}

// NpadFullKeyState / NpadHandheldState / NpadJoy*State share this layout (0x28 bytes):
// {int64 sampling, u64 buttons, AnalogStick L {x,y}, AnalogStick R {x,y}, u32 attributes}
static bool joydual_on(void);  // (sshd-quest motion spike, below)
// The second Link's input (runtime/coop/partner_link.c): while `on`, the game's next pad reads see this instead of the real input, so the game's own pad update can be run once for P2.
volatile int g_hid_override_on;
uint64_t g_hid_override_b;     // button bits in this file's numbering (BTN_*), stick direction bits 16..23 are derived below
int32_t g_hid_override_lx, g_hid_override_ly, g_hid_override_rx, g_hid_override_ry;
static void fill_state(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    memset(s, 0, 0x28);
    // Samples advance on a steady input clock, including while rendering/loading is stalled.
    *(int64_t *)s = sampling = (int64_t)(plat_now_ns() / 4000000ull) + 1;
    if (id != 0) return;
    if (g_is_skyward) prompt_text_frame();   // (a change of controls rewrites the messages in memory)

    if (g_is_las) {
        extern void warp_game_tick(Cpu *c);
        warp_game_tick(c);  // game main thread, once per frame: apply a queued warp
        extern void give_item_tick(Cpu *c, uint64_t frame); extern uint64_t renderer_present_count(void);
        give_item_tick(c, renderer_present_count());
        extern void chamber_game_tick(Cpu *c, uint64_t frame);
        chamber_game_tick(c, renderer_present_count());
        extern void digs_game_tick(Cpu *c, uint64_t frame);
        digs_game_tick(c, renderer_present_count());
        extern void qol_tick(void);
        qol_tick();
        extern void pets_game_tick(Cpu *c);
        pets_game_tick(c);
    }
    extern int g_start_screen;
    if (g_is_skyward && !g_start_screen) {  // Skyward Sword: the game's post-effect programs and sound players (runtime/hle/postfx.c, snd_mix.c), every pad read of player 1
        extern void postfx_tick(void);
        extern void snd_mix_tick(void);
        postfx_tick();
        snd_mix_tick();
    }
    extern uint64_t g_watch_lo, g_watch_hi;
    if (id == 0 && !g_pad_obj) g_pad_obj = c->x[1] - 8;
    if (id == 0 && !g_watch_lo && getenv("LARECOMP_WATCH_PAD")) {
        unsigned lo = 0x98 + 0x10, hi = 0x98 + 0x48;  // offsets from the controller manager
        sscanf(getenv("LARECOMP_WATCH_PAD"), "%x,%x", &lo, &hi);
        g_watch_lo = c->x[1] - 8 - 0x98 + lo;
        g_watch_hi = c->x[1] - 8 - 0x98 + hi;
        LOG("[input] watching controller object %llx\n", c->x[1] - 8);
    }
    bool menu = menu_input_captured();  // the overlay menu / name entry has the controls (typing there isn't for the game)
    uint64_t tb = atomic_load(&touch_buttons);
    uint64_t b = menu ? script_buttons : key_buttons | pad_buttons | tb | script_buttons;
    if (tb && getenv("SSHD_TOUCH_LOG")) {
        static uint64_t last_log;
        if (SDL_GetTicks() - last_log > 200) { last_log = SDL_GetTicks(); LOG("[input] touch buttons %llx menu %d b %llx id %d\n", (unsigned long long)tb, menu, (unsigned long long)b, id); }
    }
    card_after_switch(b);   // (before the injections: b is what the player holds)
    {   // injected Plus: held for ~10 presented frames (the game polls several times per frame)
        extern uint64_t renderer_present_count(void);
        static uint64_t until;
        if (g_inject_plus > 0) { until = renderer_present_count() + 10; g_inject_plus = 0; }
        if (renderer_present_count() < until) b |= 1ull << BTN_PLUS;
        static uint64_t until_y;
        if (g_inject_y > 0) { until_y = renderer_present_count() + 8; g_inject_y = 0; }
        if (renderer_present_count() < until_y) b |= 1ull << BTN_Y;
        g_pad_last_buttons = b;
    }
    int32_t t_lx = atomic_load(&touch_lx), t_ly = atomic_load(&touch_ly);
    int32_t t_rx = atomic_load(&touch_rx), t_ry = atomic_load(&touch_ry);
    int32_t lx = clamp_axis((menu ? 0 : key_lx + pad_lx + t_lx) + script_lx), ly = clamp_axis((menu ? 0 : key_ly + pad_ly + t_ly) + script_ly);
    int32_t rx = clamp_axis((menu ? 0 : key_rx + pad_rx + t_rx) + script_rx), ry = clamp_axis((menu ? 0 : key_ry + pad_ry + t_ry) + script_ry);
    uint64_t now = SDL_GetTicks();
    bool mouse_sword = mouse_input(&b, &rx, &ry, now, menu);
    input_stick_circle(&lx, &ly);
    input_stick_circle(&rx, &ry);
    {   // KAT Walk treadmill (off unless asked for: runtime/hle/kat_sshd.c): its walking adds to the left stick
        extern bool kat_sshd_stick_ex(bool in_world, int32_t *lx, int32_t *ly, bool *dash);
        extern int g_start_screen;
        extern int xr_view_state(void);   // (runtime/xr/xr_view.h: 0 = XV_PLAY; stays 0 outside VR)
        bool dash = false;
        // (the game's own menus, the map, talks, shops and scenes: the stick is a cursor there and belongs to the hand)
        kat_sshd_stick_ex(!menu && g_is_skyward && !g_start_screen && xr_view_state() == 0, &lx, &ly, &dash);
        {   // SSHD's sprint is B held while running; when it may be held: kat_dash.h
            extern bool sshd_dash_link(KatDashLink *out);   // (runtime/hle/sword_probe.c)
            static KatDash kd;
            KatDashLink link;
            const bool have = dash && g_is_skyward && sshd_dash_link(&link);
            b |= kat_dash_step(&kd, dash, have ? &link : NULL, plat_now_ns());
        }
    }
    {   // first person (runtime/xr/xr_firstperson.c; a no-op unless it is on): comfort turn from the right stick, the left stick into the game camera's frame, trigger -> Link faces the view
        extern void xr_fp_input(bool in_world, uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
        extern int g_start_screen;
        if (g_is_skyward) xr_fp_input(!menu && !g_start_screen, &b, &lx, &ly, &rx, &ry);
        extern void xr_bosskey_buttons(uint64_t *buttons);
        if (g_is_skyward && !menu) xr_bosskey_buttons(&b);
    }

    extern bool mirror_input(void);  // mirror mode, the world on screen (runtime/hle/mirror.c): left and right swap
    bool mirrored = !menu && mirror_input();
    if (mirrored) {
        lx = -lx;
        uint64_t l = (b >> BTN_LEFT) & 1, r = (b >> BTN_RIGHT) & 1;
        b = (b & ~((1ull << BTN_LEFT) | (1ull << BTN_RIGHT))) | (l << BTN_RIGHT) | (r << BTN_LEFT);
    }
    // d-pad / arrow keys walk (setting) while the stick is at rest. "At rest" has a dead zone: a controller's stick
    // never reads exactly 0 (a DualSense rests at a few hundred), which used to turn the d-pad off altogether.
    if (!menu && g_settings.dpad_move && (int64_t)lx * lx + (int64_t)ly * ly < 8000ll * 8000) {
        uint64_t d = key_buttons | pad_buttons | tb | script_buttons;
        int dx = (int)((d >> BTN_RIGHT) & 1) - (int)((d >> BTN_LEFT) & 1);
        if (mirrored) dx = -dx;
        int dy = (int)((d >> BTN_UP) & 1) - (int)((d >> BTN_DOWN) & 1);
        int32_t m = dx && dy ? 23170 : 32767;  // diagonals: same speed (32767 / sqrt 2)
        if (dx || dy) lx = dx * m, ly = dy * m;
    }
    {   // door jumps stop Link for a moment before moving him (runtime/hle/doorjump.c): stick + d-pad released
        extern int32_t g_stick_lx, g_stick_ly;  // (what the player holds, before that: doorjump.c reads it)
        g_stick_lx = lx, g_stick_ly = ly;
        extern uint64_t g_stick_freeze_until;
        extern uint64_t renderer_present_count(void);
        if (renderer_present_count() < g_stick_freeze_until) {
            lx = ly = 0;
            b &= ~(0xfull << 12);
        }
    }
    // stick directions also appear as buttons (bits 16-23)
    if (lx < -16000) b |= 1ull << 16;
    if (ly > 16000) b |= 1ull << 17;
    if (lx > 16000) b |= 1ull << 18;
    if (ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    if (g_is_las) {   // the pause menu's companion slot (runtime/hle/pets.c) takes the d-pad / sticks / A while the cursor is on it
        extern uint64_t pets_menu_input(uint64_t b, int32_t st[4]);
        int32_t st[4] = {lx, ly, rx, ry};
        b = pets_menu_input(b, st);
        lx = st[0], ly = st[1], rx = st[2], ry = st[3];
    }
    b = free_camera_input(b, &rx, &ry, now, menu || mouse_sword);
    b &= ~(0xfull << 20);
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    if (g_hid_override_on) {
        b = g_hid_override_b & ~(0xffull << 16); lx = g_hid_override_lx; ly = g_hid_override_ly; rx = g_hid_override_rx; ry = g_hid_override_ry;
        if (lx < -16000) b |= 1ull << 16;
        if (ly > 16000) b |= 1ull << 17;
        if (lx > 16000) b |= 1ull << 18;
        if (ly < -16000) b |= 1ull << 19;
        if (rx < -16000) b |= 1ull << 20;
        if (ry > 16000) b |= 1ull << 21;
        if (rx > 16000) b |= 1ull << 22;
        if (ry < -16000) b |= 1ull << 23;
    }
    if (!menu && g_is_skyward) {   // scenes together (runtime/coop/coop_scenes.c): the buttons of a scene that two games share
        extern void coop_scenes_input(uint64_t *btn, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
        coop_scenes_input(&b, &lx, &ly, &rx, &ry);
    }
    *(uint64_t *)(s + 8) = b;
    static uint64_t last_b;
    if (b != last_b && getenv("LARECOMP_INPUT")) LOG("[input] id %#x buttons %#llx (sampling %lld, lr %llx)\n", id, (unsigned long long)b, (long long)sampling, c->x[30]);
    last_b = b;
    *(int32_t *)(s + 16) = lx;
    *(int32_t *)(s + 20) = ly;
    if (!g_hid_override_on) { extern void input_note_rstick(int32_t ry); input_note_rstick(ry); }
    *(int32_t *)(s + 24) = rx;
    *(int32_t *)(s + 28) = ry;
    // IsConnected; a Joy-Con pair also says IsLeftConnected (bit 2) and IsRightConnected (bit 4)
    *(uint32_t *)(s + 32) = joydual_on() ? 0x15 : 1;
}

HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { fill_state(c); }

// FullKey style set on Player 1 (NpadId::No1 = 0)
// sshd-quest VR motion spike: LARECOMP_SSHD_JOYDUAL=1 advertises two detached Joy-Con (NpadStyleJoyDual, bit 2) on
// Player 1, with a left and a right six-axis handle - the style SSHD's motion controls need (the VR controllers will
// feed them). Off by default: a Pro Controller (FullKey) as before.
// (joydual.h decides; unset, a stream host follows its last headset)
static int joydual = -1;
static bool joydual_for_host;  // a stream host's own choice (no LARECOMP_SSHD_JOYDUAL)
static bool joydual_on(void) {
    if (joydual < 0) {
        const char *e = getenv("LARECOMP_SSHD_JOYDUAL"), *st = getenv("LARECOMP_SSHD_STREAM");
        const bool host = st && !SDL_strcasecmp(st, "host");
        joydual_for_host = host && !(e && *e);
        joydual = joydual_style_for(e, g_settings.vr_joydual, host, g_settings.stream_hands);
        if (joydual) LOG("[input] motion spike: advertising dual Joy-Con%s\n", joydual_for_host ? " (stream host: its last headset had tracked hands; LARECOMP_SSHD_JOYDUAL=0: a Pro Controller)" : "");
    }
    return joydual;
}
bool input_joydual_style(void) { return joydual_on(); }
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    c->x[0] = (id == 0) ? (joydual_on() ? 4 : 1) : 0;
}

// SixAxisSensor HLE stubs (Pro Controller / FullKey has 1 handle)
HLE_FUNC("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_sixaxis_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)c->x[1];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    static int told;
    if (told++ < 8) LOG("[input] GetSixAxisSensorHandles(count %d, id %u, styles %#llx)\n", count, id, (unsigned long long)c->x[3]);
    if (id == 0 && joydual_on() && count >= 2 && out) {  // left, right
        out[0] = 1;
        out[1] = 2;
        c->x[0] = 2;
    } else if (id == 0 && count >= 1 && out) {
        out[0] = 1;
        c->x[0] = 1;
    } else {
        c->x[0] = 0;
    }
}
HLE_FUNC("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_start_sixaxis) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_stop_sixaxis) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3hid25EnableSixAxisSensorFusionERKNS0_19SixAxisSensorHandleEb", hid_enable_sixaxis_fusion) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3hid32SetSixAxisSensorFusionParametersERKNS0_19SixAxisSensorHandleEff", hid_set_sixaxis_fusion) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE", hid_set_gyro_drift) { c->x[0] = 0; }
// ---- sshd-quest: per-hand six-axis state (motion_hands.h), used for handles 1 (left) and 2 (right) in dual Joy-Con mode
#include "motion_hands.h"
#include "motion_test.h"
static struct { bool on; float q[4], w[3], angle[3], lin[3]; uint64_t lin_ns, angle_ns; float pk_w[3], pk_a[3], held_w[3], held_a[3]; uint64_t held_frame; } g_hand[2] = {{.q = {0, 0, 0, 1}}, {.q = {0, 0, 0, 1}}};
// Peak hold (LARECOMP_SSHD_SIXAXIS_PEAK=0 turns it off): the game takes ONE six-axis sample per frame (a Switch gives it every 5 ms sample), and the poses arrive at 72-250 Hz while the headset
// renders 38-60 frames/s, so the 40 ms acceleration peak of a thrust (and a fast stroke's turn) is often between two frames and the game never sees it (the stab was recognised about one time in three
// on the Quest). Each hand therefore keeps the largest |gyro| and the largest |acceleration| fed since the game last looked and the game reads those, once per presented frame.
static float v3n(const float v[3]) { return v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; }
static bool peak_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("LARECOMP_SSHD_SIXAXIS_PEAK"); on = !(e && atoi(e) == 0); } return on; }
void input_motion_hand(int hand, bool on, const float q[4], const float w[3]) {
    if (hand < 0 || hand > 1) return;
    pthread_mutex_lock(&motion_lock);
    g_hand[hand].on = on;
    if (on) {
        memcpy(g_hand[hand].q, q, sizeof g_hand[hand].q), memcpy(g_hand[hand].w, w, sizeof g_hand[hand].w);
        if (v3n(w) > v3n(g_hand[hand].pk_w)) memcpy(g_hand[hand].pk_w, w, sizeof g_hand[hand].pk_w);
    } else memset(g_hand[hand].lin, 0, sizeof g_hand[hand].lin), memset(g_hand[hand].pk_w, 0, sizeof g_hand[hand].pk_w), memset(g_hand[hand].pk_a, 0, sizeof g_hand[hand].pk_a);
    pthread_mutex_unlock(&motion_lock);
}
void input_motion_hand_accel(int hand, const float a_g[3]) {
    if (hand < 0 || hand > 1) return;
    pthread_mutex_lock(&motion_lock);
    for (int i = 0; i < 3; i++) g_hand[hand].lin[i] = a_g[i] > 8.0f ? 8.0f : a_g[i] < -8.0f ? -8.0f : a_g[i];
    g_hand[hand].lin_ns = plat_now_ns();
    if (v3n(g_hand[hand].lin) > v3n(g_hand[hand].pk_a)) memcpy(g_hand[hand].pk_a, g_hand[hand].lin, sizeof g_hand[hand].pk_a);
    pthread_mutex_unlock(&motion_lock);
}
// LARECOMP_SSHD_MOTION_TEST=<frame>: from that frame the right hand sweeps the pointer (yaw +-20 deg over 4 s, pitch
// +-10 deg over 3 s), the left hand rests - a stand-in for the VR controllers. LARECOMP_SSHD_MOTION_TEST_GESTURES=1: after the first
// 4 s of that sweep the hand repeats a sword swing and a stab (with their acceleration) every 4 s (runtime/hle/motion_test.h).
extern void xr_controls_script_tick(void);   // runtime/xr/xr_controls.c
static void motion_test_tick(void) {
    static long start = -2;
    static int gestures;
    if (start == -2) {
        const char *e = getenv("LARECOMP_SSHD_MOTION_TEST"), *g = getenv("LARECOMP_SSHD_MOTION_TEST_GESTURES");
        start = e ? atol(e) : -1;
        gestures = g && atoi(g) != 0;
        if (start >= 0) LOG("[input] motion test: right hand sweep from frame %ld%s\n", start, gestures ? ", then swings and stabs" : "");
    }
    if (start < 0) return;
    extern uint64_t renderer_present_count(void);
    long f = (long)renderer_present_count() - start;
    if (f < 0) return;
    float q[4], w[3], a[3];
    motion_test_pose(f / 60.0, gestures, q, w, a);
    input_motion_hand(1, true, q, w);
    input_motion_hand_accel(1, a);
}

// Motion controllers are what the player holds (sword_probe.c holds the game's motion-controls option then, vr_hits.c helps the swings). A host that advertises
// the pair by default waits for a headset's hands: whoever plays at the computer before that keeps their button controls.
// (the latch: a moment without tracking must not flip the game's option back and forth; it ends with the headset's session)
static bool g_hands_session;
bool input_joydual_on(void) { g_hands_session |= g_hand[0].on || g_hand[1].on; return joydual_held(joydual_on(), joydual_for_host, g_hands_session); }
void input_joydual_session_end(void) { g_hands_session = false; }
// The pair by a host's own choice and no hands there: the game's option is held at button controls, or a save set to motion controls has no sword by stick.
bool input_joydual_buttons(void) { return joydual_on() && joydual_for_host && !input_joydual_on(); }
HLE_FUNC("_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE", hid_get_sixaxis_state) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    {
        static uint32_t seen_mask;
        uint32_t h = c->x[1] ? *(const uint32_t *)(uintptr_t)c->x[1] : 0;
        if (h < 32 && !(seen_mask & (1u << h))) { seen_mask |= 1u << h; LOG("[input] the game reads six-axis handle %u\n", h); }
    }
    static int64_t sixaxis_samp;
    memset(s, 0, 0x60);
    *(int64_t *)(s + 0x00) = (int64_t)rt_frame_period_ns();  // deltaTimeNanoSeconds
    *(int64_t *)(s + 0x08) = ++sixaxis_samp; // samplingNumber
    uint32_t hnd = c->x[1] ? *(const uint32_t *)(uintptr_t)c->x[1] : 0;
    motion_test_tick();
    xr_controls_script_tick();   // LARECOMP_SSHD_XRCTL_SCRIPT: synthetic Touch poses (runtime/xr/xr_controls.c); a no-op without it
    pthread_mutex_lock(&motion_lock);
    if (joydual_on() && (hnd == 1 || hnd == 2) && g_hand[hnd - 1].on) {  // a VR controller (or the motion test)
        float *q = g_hand[hnd - 1].q, d[9], acc[3];
        motion_dir_from_q(q, d);
        // acceleration: gravity (-(world up in the controller frame): z = -1 when level, motion.h) plus the hand's own, if fed lately
        uint64_t now = plat_now_ns();
        float *gw = g_hand[hnd - 1].w, lin_use[3];
        memcpy(lin_use, g_hand[hnd - 1].lin, sizeof lin_use);
        if (peak_on()) {   // (one look per presented frame: the peaks since the last one, then the same values for every read of this frame)
            extern uint64_t renderer_present_count(void);
            uint64_t fr = renderer_present_count();
            if (g_hand[hnd - 1].held_frame != fr + 1) {
                g_hand[hnd - 1].held_frame = fr + 1;
                memcpy(g_hand[hnd - 1].held_w, g_hand[hnd - 1].pk_w, 12), memcpy(g_hand[hnd - 1].held_a, g_hand[hnd - 1].pk_a, 12);
                memcpy(g_hand[hnd - 1].pk_w, gw, 12), memcpy(g_hand[hnd - 1].pk_a, g_hand[hnd - 1].lin, 12);   // (the next window starts from the current sample)
            }
            if (v3n(g_hand[hnd - 1].held_w) > v3n(gw)) gw = g_hand[hnd - 1].held_w;
            if (v3n(g_hand[hnd - 1].held_a) > v3n(lin_use)) memcpy(lin_use, g_hand[hnd - 1].held_a, sizeof lin_use);
        }
        motion_hand_accel(d, now - g_hand[hnd - 1].lin_ns < 150000000ull ? lin_use : NULL, acc);
        memcpy(s + 0x10, acc, 12);
        memcpy(s + 0x1C, gw, 12);
        // the angle integrates over real time since this hand was last read (not once per call: the game reads it several times a frame)
        motion_angle_step(g_hand[hnd - 1].angle, g_hand[hnd - 1].w, motion_dt(&g_hand[hnd - 1].angle_ns, now, 0.1f));
        memcpy(s + 0x28, g_hand[hnd - 1].angle, 12);
        memcpy(s + 0x34, d, 36);
    } else if (motion.on) {  // a controller with a gyro (the motion state above)
        memcpy(s + 0x10, motion.acc, 12);    // acceleration
        memcpy(s + 0x1C, motion.vel, 12);    // angularVelocity
        memcpy(s + 0x28, motion.angle, 12);  // angle
        motion_dir_from_q(motion.q, (float *)(s + 0x34));  // direction
    } else {  // none: a controller at rest
        *(float *)(s + 0x18) = -1.0f;            // acceleration.z = -1g (level at rest: the same as a tracked hand, motion.h)
        *(float *)(s + 0x34) = 1.0f;             // direction[0][0]
        *(float *)(s + 0x44) = 1.0f;             // direction[1][1]
        *(float *)(s + 0x54) = 1.0f;             // direction[2][2]
    }
    pthread_mutex_unlock(&motion_lock);
    *(uint32_t *)(s + 0x58) = 1;             // attributes = IsConnected
    c->x[0] = 0;
}
// (this, out): the quaternion of that state's own direction (identity for one at rest)
HLE_FUNC("_ZNK2nn3hid18SixAxisSensorState13GetQuaternionEPNS_4util4neon12Vector4fTypeE", hid_sixaxis_quat) {
    float *q = (float *)(uintptr_t)c->x[1];
    if (q) motion_q_from_dir((const float *)(uintptr_t)(c->x[0] + 0x34), q);
    c->x[0] = 0;
}

// Controller Support Applet HLE stubs: immediately report Player 1 (NpadId::No1 = 0) connected
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", hid_show_controller_support) {
    if (c->x[0]) {
        uint8_t *info = (uint8_t *)(uintptr_t)c->x[0];
        memset(info, 0, 8);
        info[0] = 1;                  // playerCount = 1
        *(uint32_t *)(info + 4) = 0;  // selectedId = NpadId::No1 (0)
    }
    LOG("[input] ShowControllerSupport -> playerCount=1, selectedId=0\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportERKNS0_20ControllerSupportArgE", hid_show_controller_support_noinfo) {
    LOG("[input] ShowControllerSupport(noinfo) -> ok\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3hid6detail25ShowControllerSupportCoreEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgERKNS0_6system27ControllerSupportArgPrivateE", hid_show_controller_support_core) {
    if (c->x[0]) {
        uint8_t *info = (uint8_t *)(uintptr_t)c->x[0];
        memset(info, 0, 8);
        info[0] = 1;
        *(uint32_t *)(info + 4) = 0;
    }
    LOG("[input] ShowControllerSupportCore -> playerCount=1, selectedId=0\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3hid24ShowControllerStrapGuideEv", hid_show_strap_guide_void) {
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3hid24ShowControllerStrapGuideERKNS0_23ControllerStrapGuideArgE", hid_show_strap_guide) {
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3hid28ShowControllerFirmwareUpdateERKNS0_27ControllerFirmwareUpdateArgE", hid_show_firmware_update) {
    c->x[0] = 0;
}

// BindNpadStyleSetUpdateEvent(id, SystemEventType*, clear mode): signaled once so the game sees a
// controller connected.
#include "../kernel.h"
HLE_FUNC("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", hid_bind_style_event) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    uint64_t clear_mode = c->x[2];
    c->x[0] = c->x[1];
    c->x[1] = r;
    c->x[2] = 0;
    c->x[3] = clear_mode;
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    LOG("[input] style set update event bound\n");
}

// Vibration devices: accepted but inert (the SDK's vibration node graph stays recompiled).
HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) { (void)c; }
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_vibration_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int n = (int)c->x[1] < 2 ? (int)c->x[1] : 2;
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    for (int i = 0; i < n; i++) out[i] = (id & 0xFF) << 8 | (uint32_t)i | 0x03000000u;  // type, player, position
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vibration_info) {
    uint32_t *info = (uint32_t *)(uintptr_t)c->x[0];
    uint32_t h = *(uint32_t *)(uintptr_t)c->x[1];
    info[0] = 1;        // VibrationDeviceType_LinearResonantActuator
    info[1] = h & 1;    // position: left / right
}



