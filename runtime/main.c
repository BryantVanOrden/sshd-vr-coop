// LAS Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include "gamelib.h"
#include "paths.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"
#include "rando.h"
#include "startnote.h"
#include <sys/stat.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif
#ifdef SKY_XR
#include "xr/xr_client.h"
#endif
#ifdef __ANDROID__
#include <jni.h>
#endif

void save_finish(void);   // services/fs.c

const char *g_romfs_dir;

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void rtld_init_sdk(Cpu *c) {
    for (int i = 1; i < g_nmodules; i++) module_init(c, &g_modules[i]);
}
static void rtld_init_main(Cpu *c) { module_init(c, &g_modules[0]); }

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
__attribute__((constructor(101))) static void reserve_guest_space(void) {
#if defined(RT_DYN_BASE)
    // Android: the window goes where the process has room (rt.h, plat_reserve_guest), before any game code runs.
    // LARECOMP_DYN_BASE=0 asks for the desktop's fixed address instead (the same dyn-base game code runs there).
    const char *dyn = getenv("LARECOMP_DYN_BASE");
    bool fixed = dyn && !strcmp(dyn, "0");
    uint64_t want = fixed ? GUEST_CANON : 0;
    if (plat_reserve_guest(want, want + GUEST_SPAN)) {
        LOG("[android] guest window %#llx-%#llx (%s)\n", (unsigned long long)GUEST_LO, (unsigned long long)GUEST_HI,
            fixed ? "fixed: LARECOMP_DYN_BASE=0" : "chosen at run time");
        return;
    }
    fprintf(stderr, "FATAL: no room for the guest window (%#llx bytes%s)\n", (unsigned long long)GUEST_SPAN,
            fixed ? ", fixed at 0x7000000000 by LARECOMP_DYN_BASE=0" : " below 2^39");
    LOG("FATAL: no room for the guest window in the Android address space\n");
    return;
#else
    if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
#endif
}

// A new process of this app, with these KEY=value lines for that one run (an empty value unsets). Used where the running process cannot do it: the headset's
// stream client owns its own XR session, and the stream host starts again to play another save. Android: <data>/next_run.env (runtime/paths.c reads and
// removes it) and MainActivity.restartApp; elsewhere the environment is inherited.
void rt_restart_app(const char *env) {
    LOG("[restart] the app starts again\n");
#ifdef __ANDROID__
    FILE *f = fopen("next_run.env", "wb");
    if (f) fputs(env, f), fclose(f);
    JNIEnv *je = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (je && act) {
        jclass cl = (*je)->GetObjectClass(je, act);
        jmethodID mid = (*je)->GetStaticMethodID(je, cl, "restartApp", "()V");
        if (mid) (*je)->CallStaticVoidMethod(je, cl, mid);
    }
    for (;;) SDL_Delay(100);   // (restartApp ends this process)
#else
    char line[1600];
    for (const char *p = env; *p;) {
        size_t n = strcspn(p, "\n");
        snprintf(line, sizeof line, "%.*s", (int)n, p);
        p += n + (p[n] == '\n');
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        if (eq[1]) setenv(line, eq + 1, 1); else unsetenv(line);
    }
    // the same command line from the same directory: its relative arguments ("extracted") mean the same again
    if (*rt_start_dir() && chdir(rt_start_dir()) != 0) LOG("[restart] chdir(%s) failed\n", rt_start_dir());
    plat_exec(NULL);
    LOG("[restart] could not start the app again\n");
#endif
}

// ------------------------------------------------------------------ boot / in-place reboot
// Switching seeds (or vanilla) and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, seed data, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
static _Atomic uint64_t diagnostic_progress_ns, diagnostic_frame;
static _Atomic bool diagnostic_running;
static pthread_t diagnostic_thread;
static _Atomic uint64_t diagnostic_report_ns;

static bool diagnostic_stalled(uint64_t now) {
    uint64_t last = diagnostic_progress_ns;
    if (!last || now < last || now - last < 15000000000ull) return false;
    if (diagnostic_report_ns >= last && now - diagnostic_report_ns < 30000000000ull) return false;
    diagnostic_report_ns = now;
    return true;
}

static void *diagnostic_watchdog(void *arg) {
    (void)arg;
    while (diagnostic_running) {
        plat_sleep_until_ns(plat_now_ns() + 1000000000ull);
        uint64_t now = plat_now_ns();
        if (!diagnostic_running || !diagnostic_stalled(now)) continue;
        uint64_t last = diagnostic_progress_ns;
        LOG("[diagnostics] possible freeze: no presented frame for %llus (last frame %llu). "
            "Long loading or shader compilation can also cause this.\n",
            (unsigned long long)((now > last ? now - last : 0) / 1000000000ull),
            (unsigned long long)diagnostic_frame);
        if (!kernel_try_dump_threads()) LOG("[diagnostics] kernel lock busy; thread dump skipped to avoid blocking\n");
        fflush(stderr);
    }
    return NULL;
}

// sshd-quest: LARECOMP_HITCH_MS=<ms> - when no frame has been presented for that long (a hitch, far below the 15 s
// freeze watchdog), dump the guest threads once for that stall (what the game is doing during it). Off by default.
static void *hitch_sampler(void *arg) {
    long ms = (long)(intptr_t)arg;
    uint64_t dumped_for = 0;
    for (;;) {  // (runs for the process's life: started before diagnostic_running is set)
        plat_sleep_until_ns(plat_now_ns() + 5000000ull);
        uint64_t now = plat_now_ns(), last = diagnostic_progress_ns;
        if (!last || last == dumped_for || now < last + (uint64_t)ms * 1000000ull) continue;
        dumped_for = last;
        LOG("[hitch] no frame for %llu ms (frame %llu): guest threads now:\n", (unsigned long long)((now - last) / 1000000ull),
            (unsigned long long)diagnostic_frame);
        if (!kernel_try_dump_threads()) LOG("[hitch] kernel lock busy (a guest thread holds it)\n");
    }
    return NULL;
}

static void diagnostics_start(void) {
    if (getenv("LARECOMP_HITCH_MS")) {
        static pthread_t ht;
        long ms = atol(getenv("LARECOMP_HITCH_MS"));
        if (ms > 0 && pthread_create(&ht, NULL, hitch_sampler, (void *)(intptr_t)ms) == 0) LOG("[hitch] sampler on: %ld ms\n", ms);
    }
    diagnostic_progress_ns = plat_now_ns(); diagnostic_report_ns = 0;
    diagnostic_running = true;
    int error = pthread_create(&diagnostic_thread, NULL, diagnostic_watchdog, NULL);
    if (error) {
        diagnostic_running = false;
        LOG("[diagnostics] watchdog could not start: %s\n", strerror(error));
    } else LOG("[diagnostics] freeze watchdog enabled (15 seconds without a frame)\n");
}
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// LARECOMP_REBOOT_AT=<frame>:<seed | vanilla | title>[,...] (test): at that presented frame, switch to the seed /
// vanilla in place, or go back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays the saved choice).
// Frames count on across reboots. Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    diagnostic_frame = frame;
    diagnostic_progress_ns = plat_now_ns();
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("LARECOMP_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    if (!strcmp(what, "title")) { rt_request_reboot(RT_REBOOT_TITLE); return; }
    // (a test run: the next boot's seed without saving it - larecomp.ini is the player's choice)
    setenv("LARECOMP_RANDO_SEED", strcmp(what, "vanilla") ? what : "", 1);   // (the environment: the reboot reads the ini again)
    rt_request_reboot(RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) {
            LOG("window closed\n");
            save_finish();
#ifdef __ANDROID__
            void ui_quit_process(void);
            ui_quit_process();   // (nvn/vulkan/device.c: no library clean-up under the running threads)
#endif
            exit(0);
        }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    if (atomic_exchange(&diagnostic_running, false)) pthread_join(diagnostic_thread, NULL);
    kernel_stop_threads(reboot_idle);
    // The reset hooks (the audio renderer's among them) run BEFORE the renderer's reset: guest memory is still mapped for them, and
    // the audio renderer reads it (LAS #1000: backend_reset first left it reading unmapped memory).
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    backend_clear_window();
    backend_reset();
    kernel_reset();
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
#ifdef _WIN32
    { extern void plat_log_commit(const char *); plat_log_commit("after load"); }
#endif
    rando_boot();  // the chosen seed's data patches go into the freshly loaded module
    { extern void settings_load(void); settings_load(); }
    settings_game_started();
    kernel_init();
    dispatch_init();
    { extern void quality_boot(void); quality_boot(); }  // runtime/quality.c: grass draw distance wrapper
    { extern void autoload_boot(void); autoload_boot(); }  // LARECOMP_AUTOLOAD (runtime/hle/autoload.c): off unless set
    { extern void vr_hits_boot(void); vr_hits_boot(); }  // VR sword hits (runtime/hle/vr_hits.c)
    { extern void xr_aim_boot(void); xr_aim_boot(); }  // VR: items aimed by the hand (runtime/xr/xr_aim.c)
    { extern void xr_bosskey_boot(void); xr_bosskey_boot(); }  // VR: the boss door's key by hand (runtime/xr/xr_bosskey.c)
    { extern void snd_mix_boot(void); snd_mix_boot(); }  // Skyward Sword: the battle-music switch's hook (runtime/hle/snd_mix.c)
    { extern void custom_tex_init(void); custom_tex_init(); }

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x\n", prio, stack_size);

    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn);  // nn::init::Start(thread_handle, args_region, init, fini)
    diagnostics_start();
}

// The start's steps, kept in start_notes.txt for the last three starts (runtime/startnote.h). The "build" is when this one was installed (Android) or
// built (elsewhere): a crash at the first start after an install is then seen as such.
static StartNote g_startnote;
void rt_start_step(const char *step) { startnote_step(&g_startnote, step); }
static void start_note_begin(void) {
    char path[1024] = "", build[64] = "unknown", said[256];
#ifdef __ANDROID__
    Dl_info di = {0};
    if (dladdr((void *)rt_start_step, &di) && di.dli_fname) {
        snprintf(path, sizeof path, "%s", di.dli_fname);
        char *slash = strrchr(path, '/');
        if (slash) *slash = 0;  // (the folder: the libraries in it keep the APK's own dates)
    }
#else
    if (!plat_exe_path(path, sizeof path)) path[0] = 0;
#endif
    struct stat st;
    if (path[0] && !stat(path, &st)) {
        time_t t = st.st_mtime;
        struct tm *tm = localtime(&t);
        if (tm) strftime(build, sizeof build, "%Y-%m-%d %H:%M:%S", tm);
    }
    if (startnote_begin(&g_startnote, build, said, sizeof said)) LOG("[start] the run before this one: %s (start_notes.txt)\n", said);
}

int main(int argc, char **argv) {
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool skip_launcher = getenv("LARECOMP_NO_LAUNCHER") || getenv("LARECOMP_INPUT") || getenv("LARECOMP_INPUT_FILE");  // tests boot straight in
    static char arg_root[PATH_MAX];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    start_note_begin();
    if (getenv("LARECOMP_NO_LAUNCHER") || getenv("LARECOMP_INPUT") || getenv("LARECOMP_INPUT_FILE")) skip_launcher = true;  // (again: Android's sshd.env is read by rt_paths_init)
#ifdef SKY_XR
    {   // once: the choices an older sshd.env carried become settings and the "Continue" game (sshd/stream/start_record.h)
        extern void start_menu_take_over(void);
        start_menu_take_over();
    }
    {   // Quest flavor as the compute-stream client (LARECOMP_SSHD_STREAM=client or the setting stream_client): no game runs here; any failure goes on as the normal quest flavor
        extern void settings_load(void);
        settings_load();
        if (stream_client_wanted()) {
            if (stream_client_needs_start_screen()) skip_launcher = false;
            else {
                extern void saves_backup_config(const char *base, bool (*lock)(void), void (*unlock)(void));
                extern void saves_backup_startup(void);
                saves_backup_config(".", NULL, NULL);
                saves_backup_startup();   // (the day's backup: a streamed session writes into the saves too)
                rt_start_step("stream");  // (the client draws its own screen, a host's game: the start is over)
                if (stream_client_run() == 0) return 0;
                LOG("[xr] the stream client could not start: normal quest flavor (screen mode / standalone)\n");
            }
        }
    }
#endif
    {   // the saves are backed up once a day (a thread: sshd/stream/saves_backup.h), and by every co-op session (services/fs.c, coop/coop_sshd.c)
        extern bool fs_save_lock(void);
        extern void fs_save_unlock(void);
        extern void saves_backup_config(const char *base, bool (*lock)(void), void (*unlock)(void));
        extern void saves_backup_startup(void);
        saves_backup_config(".", fs_save_lock, fs_save_unlock);
        saves_backup_startup();
    }
    for (bool title = !skip_launcher;;) {
        if (title) {  // start screen (runtime/ui/launcher.mm): game files setup, seed choice, settings
            extern void launcher_run(const char *root);
            launcher_run(root);
#ifdef SKY_XR
            // PLAY for a player whose game runs on a PC or phone (a locked plan, or the stream_client setting): the client needs a fresh process (its own XR session)
            if (stream_client_wanted() && !stream_client_needs_start_screen()) {
                char env[200];
                const char *h = getenv("LARECOMP_SSHD_STREAM_HOST"), *sd = getenv("LARECOMP_SAVE_DIR");
                snprintf(env, sizeof env, "LARECOMP_SSHD_STREAM=client\n%s%s%s", h ? "LARECOMP_SSHD_STREAM_HOST=" : "", h ? h : "", h ? "\n" : "");
                if (sd && *sd) snprintf(env + strlen(env), sizeof env - strlen(env), "LARECOMP_SAVE_DIR=%.100s\n", sd);
                rt_restart_app(env);
            }
#endif
        }
#ifndef __APPLE__
        { extern void vk_mv_decide(void); vk_mv_decide(); }   // (the start screen may just have chosen "stream host")
#endif
        boot(root);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        title = kind == RT_REBOOT_TITLE;
    }
}
