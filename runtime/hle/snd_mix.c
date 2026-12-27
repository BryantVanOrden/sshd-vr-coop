// Music / Sound effects volume and the battle-music switch, made in the game's own sound system (Skyward Sword HD 1.0.0).
//
// The game mixes its sounds itself (a port of nw4r::snd: the audio renderer only ever sees about six mono PCM voices), so
// music and effects cannot be told apart in runtime/services/audio.c. They are apart in the game's sound players: every
// sound of the archive plays on one nw4r::snd::SoundPlayer, chosen by the archive (WZSound.brsar, 23 players):
//    0 PL_BGM   1 PL_BGM_BATTLE   2 PL_FANFARE   22 PL_BGM_MUTE                      -> music
//    3 PL_SE_SYSTEM .. 20 PL_SE_EVENT (Link, voices, footsteps, enemies, objects, NPCs, grass, ambience, events) -> effects
//    21 PL_DUMMY (labels, nothing audible)
// The cutscene archives (Sound/demo/*.brsar) use the same player numbers (22 players, no PL_BGM_MUTE).
//
// Where (main, 1.0.0; found by disassembly from the "nw4r::snd::detail::SoundThread" thread name and the INT_MAX / 1.0f
// constructor run):
//   nw4r::snd::SoundArchivePlayer::Setup            0x101d578   builds the players: count at +0x78, array at +0x80
//   nw4r::snd::SoundPlayer                          0x88 bytes  +0x48 playable count, +0x4c limit (INT_MAX), +0x50 mVolume,
//                                                               +0x54 lpf, +0x58 output line, +0x5c mMainOutVolume, +0x60 biquad,
//                                                               +0x68 remote out x4, +0x78 main send, +0x7c fx send x3
//   nw4r::snd::detail::BasicSound::UpdateParam      0x100ef28   sound+0x20 = its SoundPlayer; volume *= player.mVolume (+0x50),
//                                                               main out = sound.mainOut (+0xfc) * player.mMainOutVolume (+0x5c)
//   the game's sound manager (0xe78 bytes)          * at 0x2bfea98; its SoundArchivePlayer * at +0xcd0 (the object itself is +0xd00)
//   the cutscene archive holder (0x328 bytes)       * at 0x2bfed40; its SoundArchivePlayer is embedded at +0x1b8
//   SoundArchivePlayer::Shutdown                    0x101dce8   zeroes count and array (so a closed cutscene archive reads as empty)
//
// The sliders scale each sound's volume where the game hands it to the mixer. BasicSound::UpdateParam multiplies the
// sound's own volume, its fades and its player's mVolume, keeps the product on its stack ([x29 - 0x14]), calls the
// sound's virtual GetBasicPlayer (vtable +0x40: `add x0, x0, #0x160; ret` at 0x10125dc for SeqSound, 0x1030528 for
// StrmSound, 0x1034a08 for WaveSound) and then stores the product into that player's volume (+8). Virtual calls go
// through the dispatcher, so the three getters are wrapped (hle_override): when the caller is UpdateParam (return
// address 0x100f10c) the product on its stack is multiplied by the Music or the Sound effects level of the sound's
// SoundPlayer (sound +0x20 -> index in the archive player's array). Nothing of the game's is written: its own fades
// of mVolume (pause-menu dimming, area changes: it writes them every frame of a fade) keep working, and there is no
// frame in which the game's value plays unscaled.
//   Not used: mMainOutVolume (+0x5c). It is carried to every voice (voice +0xf4) and multiplied into the nw4r mix
//   levels (0x102a8b4), but setting it to 0 changed nothing audible (on a phone: -25.5 dBFS with every player at 0).
//   Writing mVolume itself does silence the players (-82 dBFS), but the game writes it too, and
//   UpdateParam runs right after the game's write and before any tick of ours.
//
// Battle music for normal enemies: the BGM manager (* at 0x2bfec20) keeps the battle sound object at +0x360. Its byte
// +0x249 is the game's own "ordinary battle music may start" flag: set by the object's reset (0xf3c6c8), cleared when
// the object starts mini-boss / battle-room music (0xf3c78c), and tested by the enemy watch (0xf7bdb8, which counts the
// enemies that noticed Link and calls playBattleBgm(-1 = BGM_BATTLE2 0x1588) at 0xf7bebc / 0xf7bee0) and by the battle's
// end (0xf3b130). With the setting off the flag is held at 0 while no ordinary battle music is playing, so the watch
// never starts it; mini-boss, battle-room and boss music start through other calls and are untouched. A battle tune that
// is already playing is left to end by itself (its end needs the flag).
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "voices.h"
#include "../hle.h"
#include "../settings.h"

// LARECOMP_SND_SCAN=<frame> (research): log every run  [vol][0.0][small int][1.0 x5]  in writable guest memory
static void snd_scan(uint64_t frame) {
    static long at = -2;
    if (at == -2) { const char *e = getenv("LARECOMP_SND_SCAN"); at = e ? atol(e) : -1; }
    if (at < 0 || (long)frame < at) return;
    at = -1;
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    uint64_t ra[64], rs[64];
    int nr = kernel_data_regions(ra, rs, 64), n = 0;
    for (int i = 0; i < nr; i++) {
        const uint32_t *p = (const uint32_t *)(uintptr_t)ra[i];
        uint64_t nw = rs[i] / 4;
        for (uint64_t k = 0; k + 8 <= nw && n < 400; k++) {
            if (p[k + 1] != 0 || p[k + 2] > 64 || p[k + 3] != 0x3f800000u) continue;
            int j = 3;
            while (j < 8 && p[k + j] == 0x3f800000u) j++;
            if (j < 8) continue;
            float v;
            memcpy(&v, &p[k], 4);
            if (!(v >= 0 && v <= 4)) continue;
            uint64_t a = ra[i] + k * 4;
            LOG("[sndscan] %llx vol %g int %u |", (unsigned long long)a, v, p[k + 2]);
            for (int d = -12; d < 24 && k + d < nw; d++) LOG(" %x", p[k + d]);
            LOG("\n");
            n++;
        }
    }
    LOG("[sndscan] %d hits\n", n);
}

#define SND_MGR_PTR (MAIN_BASE + 0x2bfea98ull)   // the game's sound manager *
#define SND_MGR_ARCHIVE_PLAYER 0xcd0              // -> SoundArchivePlayer *
#define SND_DEMO_PTR (MAIN_BASE + 0x2bfed40ull)  // the cutscene archive holder *
#define SND_DEMO_ARCHIVE_PLAYER 0x1b8             // SoundArchivePlayer (embedded)
#define BGM_MGR_PTR (MAIN_BASE + 0x2bfec20ull)   // the BGM manager *
#define BGM_BATTLE_OBJ 0x360                      // -> the battle sound object
#define BATTLE_SOUND 0x8                          // object: its playing sound (BasicSound *) or 0
#define BATTLE_ALLOWED 0x249                      // object: ordinary battle music may start (u8)
#define SOUND_ID 0xcc                             // BasicSound: sound id
#define SOUND_PLAYER 0x20                         // BasicSound: its SoundPlayer *
#define BGM_BATTLE2 0x1588u
#define AP_PLAYER_COUNT 0x78
#define AP_PLAYERS 0x80
#define SP_SIZE 0x88
#define SP_VOLUME 0x50
#define MAX_PLAYERS 32

static bool is_music_player(int i) { return i <= 2 || i == 22; }  // PL_BGM, PL_BGM_BATTLE, PL_FANFARE, PL_BGM_MUTE

static float clamp01(float v) { return !(v > 0) ? 0 : v > 1 ? 1 : v; }

// The frame for the test windows below: counted from the autoloaded stage with LARECOMP_AUTOLOAD_T0=1 (as scripted input)
static bool window_frame(uint64_t *f) {
    extern bool autoload_script_frame(uint64_t *frame);
    return autoload_script_frame(f);
}

// What the players should have now: the settings, or a test override.
//   LARECOMP_SND_MUSIC=<0..1>, LARECOMP_SND_SFX=<0..1>           fixed levels
//   LARECOMP_SND_AT="from-to:music:sfx;from-to:music:sfx;..."    levels between those frames ('/' works as ';', for launch scripts that split on ';')
//   LARECOMP_BATTLE_BGM=0/1, LARECOMP_BATTLE_BGM_AT="from-to:0;..."
static void wanted(uint64_t now, float *music, float *sfx, bool *battle) {
    *music = g_settings.music_volume, *sfx = g_settings.sfx_volume, *battle = g_settings.battle_music_normal;
    const char *e;
    if ((e = ENV("LARECOMP_SND_MUSIC"))) *music = (float)atof(e);
    if ((e = ENV("LARECOMP_SND_SFX"))) *sfx = (float)atof(e);
    if ((e = ENV("LARECOMP_BATTLE_BGM"))) *battle = atoi(e) != 0;
    uint64_t f = now;
    bool timed = window_frame(&f);
    for (const char *p = timed ? ENV("LARECOMP_SND_AT") : NULL; p && *p;) {
        unsigned long long a, b; float m, s; int n = 0;
        if (sscanf(p, "%llu-%llu:%f:%f%n", &a, &b, &m, &s, &n) != 4 || !n) break;
        if (f >= a && f < b) *music = m, *sfx = s;
        p += n;
        while (*p == ';' || *p == '/') p++;
    }
    for (const char *p = timed ? ENV("LARECOMP_BATTLE_BGM_AT") : NULL; p && *p;) {
        unsigned long long a, b; int on, n = 0;
        if (sscanf(p, "%llu-%llu:%d%n", &a, &b, &on, &n) != 3 || !n) break;
        if (f >= a && f < b) *battle = on != 0;
        p += n;
        while (*p == ';' || *p == '/') p++;
    }
    *music = clamp01(*music), *sfx = clamp01(*sfx);
}

static float ldf(uint64_t a) { float v; uint32_t u = LD32(a); memcpy(&v, &u, 4); return v; }

static _Atomic uint32_t g_music_bits = 0x3f800000u, g_sfx_bits = 0x3f800000u;  // the levels now (float bits; set each tick)
static int g_log_left = -1;  // LARECOMP_SND_LOG=<lines> (research): the game's own mVolume changes per player
static float g_seen_vol[2][MAX_PLAYERS];
static uint64_t g_seen_array[2];
static bool g_battle_held;       // we cleared the battle flag (the game had it set)
static uint32_t g_battle_id;     // the battle object's sound id last seen (log)
static _Atomic uint64_t g_scaled;  // volumes scaled so far (log)
static void trace_reset(void);
RT_ON_RESET(snd_mix_reset) { trace_reset(); memset(g_seen_array, 0, sizeof g_seen_array); g_battle_held = false; g_battle_id = 0; }

// The SoundArchivePlayers: 0 = the game's, 1 = the cutscene archive's (0 while there is none)
static uint64_t archive_player(int which) {
    uint64_t o = LD64(which ? SND_DEMO_PTR : SND_MGR_PTR);
    return !o ? 0 : which ? o + SND_DEMO_ARCHIVE_PLAYER : LD64(o + SND_MGR_ARCHIVE_PLAYER);
}

// The index of a SoundPlayer in its archive player's array, or -1 if it is in neither
static int player_index(uint64_t pl) {
    for (int which = 0; which < 2; which++) {
        uint64_t ap = archive_player(which);
        if (!ap) continue;
        uint64_t n = LD64(ap + AP_PLAYER_COUNT), arr = LD64(ap + AP_PLAYERS);
        if (!n || n > MAX_PLAYERS || !arr || pl < arr || pl >= arr + n * SP_SIZE || (pl - arr) % SP_SIZE) continue;
        return (int)((pl - arr) / SP_SIZE);
    }
    return -1;
}

// The sound trace: which sounds play, so a log can answer "was there music in that scene" (a headset has no other record).
// Fed from UpdateParam (the sound thread, every sound every sound frame); the table is that thread's alone. A start and a
// stop line per music sound, and one when its volume reaches 0 or leaves it: a few lines per scene. LARECOMP_SND_TRACE=2:
// every sound; 0: off. The id is the archive's sound index (BGM_Demo.. = the cutscene's streamed music, on PL_BGM).
#define TRACE_MAX 192
#define TRACE_GONE 90  // presents without an update: the sound ended (or is paused)
static struct { uint64_t snd, last; uint32_t id; int player; bool audible; } g_trace[TRACE_MAX];

static void trace_reset(void) { memset(g_trace, 0, sizeof g_trace); }

static void trace_line(const char *what, uint32_t id, int player, float vol, float player_vol, uint64_t now) {
    extern _Atomic uint64_t g_audio_wav_frames;
    LOG("[snd] f%llu sound %u %s (player %d, volume %.3f, player volume %.3f, wav frame %llu)\n", (unsigned long long)now, (unsigned)id, what, player,
        vol, player_vol, (unsigned long long)g_audio_wav_frames);
}

static void trace_sound(uint64_t snd, float vol) {
    static int level = -1;
    static uint64_t swept;
    if (level == -1) { const char *e = getenv("LARECOMP_SND_TRACE"); level = e ? atoi(e) : 1; }
    if (level <= 0) return;
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    if (now != swept) {
        swept = now;
        for (int i = 0; i < TRACE_MAX; i++)
            if (g_trace[i].snd && now > g_trace[i].last + TRACE_GONE) {
                trace_line("stopped", g_trace[i].id, g_trace[i].player, 0, 0, g_trace[i].last);
                g_trace[i].snd = 0;
            }
    }
    uint64_t pl = LD64(snd + SOUND_PLAYER);
    int player = player_index(pl);
    if (player < 0 || (level < 2 && !is_music_player(player))) return;
    uint32_t id = LD32(snd + SOUND_ID);
    int free_slot = -1;
    for (int i = 0; i < TRACE_MAX; i++) {
        if (g_trace[i].snd == snd && g_trace[i].id == id) {
            g_trace[i].last = now;
            if (g_trace[i].audible != (vol > 0.001f)) {
                g_trace[i].audible = vol > 0.001f;
                trace_line(g_trace[i].audible ? "audible" : "silent", id, player, vol, ldf(pl + SP_VOLUME), now);
            }
            return;
        }
        if (!g_trace[i].snd && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return;
    g_trace[free_slot].snd = snd, g_trace[free_slot].id = id, g_trace[free_slot].player = player, g_trace[free_slot].last = now;
    g_trace[free_slot].audible = vol > 0.001f;
    trace_line("starts", id, player, vol, ldf(pl + SP_VOLUME), now);
}

// GetBasicPlayer of the three sound classes, wrapped: scale the volume UpdateParam is about to store (see the top)
#define GET_PLAYER_SEQ (MAIN_BASE + 0x10125dcull)
#define GET_PLAYER_STRM (MAIN_BASE + 0x1030528ull)
#define GET_PLAYER_WAVE (MAIN_BASE + 0x1034a08ull)
#define UPDATE_PARAM_RET 0x100f10cull            // the instruction after UpdateParam's call (main offset)
#define UPDATE_PARAM_VOLUME 0x14                  // the volume product: [x29 - 0x14]
static void scale_volume(Cpu *c) {
    uint64_t lr = c->x[30];
    if (lr != MAIN_BASE + UPDATE_PARAM_RET && lr != 0x7100004000ull + UPDATE_PARAM_RET) return;
    trace_sound(c->x[0], ldf(c->x[29] - UPDATE_PARAM_VOLUME));  // (the game's own volume, before the sliders)
    uint32_t mb = g_music_bits, sb = g_sfx_bits;
    const bool speaking = voices_duck(15) != 1.0f || voices_duck(6) != 1.0f;  // (voice acting ducks the grunts)
    if (mb == 0x3f800000u && sb == 0x3f800000u && !speaking) return;  // (both at the game's level: nothing to do)
    int i = player_index(LD64(c->x[0] + SOUND_PLAYER));
    if (i < 0) return;
    float level, v;
    uint32_t lb = is_music_player(i) ? mb : sb;
    memcpy(&level, &lb, 4);
    uint64_t ea = c->x[29] - UPDATE_PARAM_VOLUME;
    v = ldf(ea) * level * voices_duck(i);
    uint32_t u;
    memcpy(&u, &v, 4);
    ST32(ea, u);
    g_scaled++;
}
static void get_player_seq(Cpu *c) { scale_volume(c); dispatch_lookup(GET_PLAYER_SEQ)(c); }
static void get_player_strm(Cpu *c) { scale_volume(c); dispatch_lookup(GET_PLAYER_STRM)(c); }
static void get_player_wave(Cpu *c) { scale_volume(c); dispatch_lookup(GET_PLAYER_WAVE)(c); }

// Per tick: log a newly set up archive, and (LARECOMP_SND_LOG) what the game does with mVolume
static void watch_players(int which, float music, float sfx, uint64_t now) {
    uint64_t ap = archive_player(which);
    if (!ap) return;
    uint64_t n = LD64(ap + AP_PLAYER_COUNT), arr = LD64(ap + AP_PLAYERS);
    if (!n || n > MAX_PLAYERS || !arr) { g_seen_array[which] = 0; return; }  // (not set up, or shut down)
    bool fresh = g_seen_array[which] != arr;
    if (fresh) {
        g_seen_array[which] = arr;
        LOG("[snd] f%llu %s archive: %llu sound players at %llx (music %.2f, effects %.2f)\n", (unsigned long long)now,
            which ? "cutscene" : "main", (unsigned long long)n, (unsigned long long)arr, music, sfx);
    }
    for (uint64_t i = 0; i < n && g_log_left > 0; i++) {
        float vol = ldf(arr + i * SP_SIZE + SP_VOLUME);
        if (fresh || vol != g_seen_vol[which][i]) { g_log_left--; LOG("[sndlog] f%llu %s player %2llu mVolume %g (was %g)\n", (unsigned long long)now, which ? "demo" : "main", (unsigned long long)i, vol, fresh ? -1.0f : g_seen_vol[which][i]); }
        g_seen_vol[which][i] = vol;
    }
}

// LARECOMP_SND_SOUNDS=<dumps> (research): every 120 frames, the sounds on each player's list (BasicSound: list link +0x130,
// id +0xcc, player +0x20, initial volume +0xe0, output line +0xf8, main out +0xfc)
static void dump_sounds(int which, uint64_t ap, uint64_t now) {
    static int left = -1;
    static uint64_t last[2];
    if (left == -1) { const char *e = getenv("LARECOMP_SND_SOUNDS"); left = e ? atoi(e) : 0; }
    if (left <= 0 || !ap || now < last[which] + 120) return;
    last[which] = now;
    left--;
    uint64_t n = LD64(ap + AP_PLAYER_COUNT), arr = LD64(ap + AP_PLAYERS);
    if (!n || n > MAX_PLAYERS || !arr) return;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t p = arr + i * SP_SIZE, head = p + 8;
        char line[600]; int o = 0, k = 0;
        for (uint64_t node = LD64(head); node && node != head && k < 12 && o < 520; node = LD64(node), k++) {
            uint64_t snd = node - 0x130;
            o += snprintf(line + o, sizeof line - o, " [id %x vt %llx pl%s vol %.2f line %x mo %.2f]", LD32(snd + SOUND_ID), (unsigned long long)(LD64(snd) - MAIN_BASE),
                          LD64(snd + 0x20) == p ? "=" : "!", ldf(snd + 0xe0), LD32(snd + 0xf8), ldf(snd + 0xfc));
        }
        if (k) LOG("[sndsounds] f%llu %s player %2llu (count %llu, mVolume %.2f):%s\n", (unsigned long long)now, which ? "demo" : "main", (unsigned long long)i,
                   (unsigned long long)LD64(p), ldf(p + SP_VOLUME), line);
    }
}

static void apply_battle(bool allow, uint64_t now) {
    uint64_t mgr = LD64(BGM_MGR_PTR), obj = mgr ? LD64(mgr + BGM_BATTLE_OBJ) : 0;
    if (!obj) { g_battle_held = false; return; }
    uint64_t snd = LD64(obj + BATTLE_SOUND);
    uint32_t id = snd ? LD32(snd + SOUND_ID) : 0;
    if (id != g_battle_id) {
        if (id) LOG("[snd] f%llu battle music: sound %x%s starts\n", (unsigned long long)now, id, id == BGM_BATTLE2 ? " (ordinary enemies)" : "");
        else LOG("[snd] f%llu battle music: sound %x ended\n", (unsigned long long)now, g_battle_id);
        g_battle_id = id;
    }
    if (id && id != BGM_BATTLE2) g_battle_held = false;  // (mini-boss / battle-room music: the game cleared the flag itself)
    uint8_t flag = LD8(obj + BATTLE_ALLOWED);
    if (!allow) {
        if (flag && id != BGM_BATTLE2) {
            ST8(obj + BATTLE_ALLOWED, 0);
            if (!g_battle_held) LOG("[snd] f%llu battle music for normal enemies: held off\n", (unsigned long long)now);
            g_battle_held = true;
        }
    } else if (g_battle_held) {
        if (!flag) ST8(obj + BATTLE_ALLOWED, 1);
        g_battle_held = false;
        LOG("[snd] f%llu battle music for normal enemies: allowed again\n", (unsigned long long)now);
    }
}

// The battle sound object's reset (virtual, vtable main+0x1689558: it sets the flag after every battle tune ends) runs
// through the dispatcher, so it is wrapped: with the setting off the flag is cleared again before the enemy watch can
// see it set (the per-frame hold above alone would leave one frame open).
#define BATTLE_RESET (MAIN_BASE + 0xf3c6c8ull)
static void battle_reset_hook(Cpu *c) {
    uint64_t obj = c->x[0];
    dispatch_lookup(BATTLE_RESET)(c);
    float music, sfx; bool battle;
    extern uint64_t renderer_present_count(void);
    wanted(renderer_present_count(), &music, &sfx, &battle);
    uint64_t mgr = LD64(BGM_MGR_PTR);
    if (!battle && mgr && obj && LD64(mgr + BGM_BATTLE_OBJ) == obj && LD8(obj + BATTLE_ALLOWED)) { ST8(obj + BATTLE_ALLOWED, 0); g_battle_held = true; }
}

// boot (runtime/main.c), before any game code runs (the dispatcher caches function addresses)
void snd_mix_boot(void) {
    static bool hooked;
    if (hooked || !g_is_skyward_100) return;
    hooked = true;
    hle_override(BATTLE_RESET, battle_reset_hook, "snd_battle_reset");
    hle_override(GET_PLAYER_SEQ, get_player_seq, "snd_seq_player");
    hle_override(GET_PLAYER_STRM, get_player_strm, "snd_strm_player");
    hle_override(GET_PLAYER_WAVE, get_player_wave, "snd_wave_player");
}

// LARECOMP_SND_GOTO="<frame>:<x>,<y>,<z>" (test): at that frame put Link there (next to enemies, for the battle-music proof).
// The same move as runtime/coop/coop_enemy.c's LARECOMP_COOP_ENEMY_GOTO: every copy of his position shifts by the same step.
static void test_goto(uint64_t now) {
    static int state;  // 0 = not read, 1 = waiting, 2 = done / off
    static unsigned long long at; static float to[3];
    if (state == 2) return;
    if (!state) { const char *e = getenv("LARECOMP_SND_GOTO"); state = e && sscanf(e, "%llu:%f,%f,%f", &at, &to[0], &to[1], &to[2]) == 4 ? 1 : 2; if (state == 2) return; }
    uint64_t f = now;
    if (!window_frame(&f) || f < at) return;
    static const int SPOTS[] = {0x144, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
    static const int MTX_T[3] = {0x200, 0x210, 0x220};
    uint64_t pl = LD64(MAIN_BASE + 0x1826AD0ull);
    if (!pl || LD64(pl) != MAIN_BASE + 0x1637D28ull) return;
    float *me = (float *)(uintptr_t)(pl + 0x144), d[3];
    for (int k = 0; k < 3; k++) d[k] = to[k] - me[k];
    LOG("[snd] f%llu TEST: Link goes from %.0f %.0f %.0f to %.0f %.0f %.0f\n", (unsigned long long)now, me[0], me[1], me[2], to[0], to[1], to[2]);
    for (unsigned q = 0; q < sizeof SPOTS / sizeof *SPOTS; q++) for (int k = 0; k < 3; k++) ((float *)(uintptr_t)(pl + SPOTS[q]))[k] += d[k];
    for (int k = 0; k < 3; k++) *(float *)(uintptr_t)(pl + MTX_T[k]) += d[k], ((float *)(uintptr_t)(MAIN_BASE + 0x1829a30ull))[k] += d[k];
    state = 2;
}

static void snd_apply(uint64_t now) {
    if (!g_is_skyward_100) return;  // (the addresses are 1.0.0's)
    if (g_log_left == -1) { const char *e = getenv("LARECOMP_SND_LOG"); g_log_left = e ? atoi(e) : 0; }
    float music, sfx; bool battle;
    wanted(now, &music, &sfx, &battle);
    {   // (log each change, with the WAV position of LARECOMP_AUDIO_WAV: the proof's windows)
        static float lm = -1, ls = -1; static int lb = -1;
        if (music != lm || sfx != ls || (int)battle != lb) {
            extern _Atomic uint64_t g_audio_wav_frames;
            uint64_t f = now; bool in = window_frame(&f);
            LOG("[snd] f%llu (stage frame %lld): music %.2f effects %.2f battle music %d, wav frame %llu (volumes scaled so far %llu)\n", (unsigned long long)now, in ? (long long)f : -1ll,
                music, sfx, (int)battle, (unsigned long long)g_audio_wav_frames, (unsigned long long)g_scaled);
            lm = music, ls = sfx, lb = battle;
        }
    }
    uint32_t u;
    memcpy(&u, &music, 4); g_music_bits = u;
    memcpy(&u, &sfx, 4); g_sfx_bits = u;
    watch_players(0, music, sfx, now);
    watch_players(1, music, sfx, now);
    apply_battle(battle, now);
    test_goto(now);
    dump_sounds(0, archive_player(0), now);
    dump_sounds(1, archive_player(1), now);
}

void snd_mix_tick(void) {
    extern uint64_t renderer_present_count(void);
    extern void warp_re_tick(uint64_t);
    snd_scan(renderer_present_count());
    snd_apply(renderer_present_count());
    warp_re_tick(renderer_present_count());
}
