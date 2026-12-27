// sshd-quest compute streaming, host side (Windows): the game runs in stereo (LARECOMP_SSHD_SBS, one game frame per eye) and each pair goes to a
// headset as H.265 (NVENC) over the SSVT protocol (sshd/stream); the headset's head pose comes back and sets the eye cameras (xr_eye_set).
// Switched on with LARECOMP_SSHD_STREAM=host (off by default). runtime/xr/xr_stream_win.c; elsewhere these are no-ops.
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct NvnTexture;

// True when LARECOMP_SSHD_STREAM=host (device.c then turns the stereo preview on too).
bool xr_stream_wanted(void);
// After a frame's present (render thread): the newest image of each eye and the frame counter (already advanced). Starts the compute host on the
// first call; when the right eye was just presented, hands the pair to the encoder.
void xr_stream_frame(struct NvnTexture *left, struct NvnTexture *right, uint64_t frame, bool pair_done);
// A game save was committed in the working copy `save0` (<stream dir>/work/<headset id>/save_0): sent to that headset, or kept as unsynced until it returns. (services/fs.c)
void xr_stream_save_changed(const char *save0);
// services/fs.c: the game plays the headset's working copy from now on (changed: files in it were replaced just now). true: it has already read another
// save, so nothing was switched - the app has to start again with LARECOMP_SSHD_STREAM_PLAY=<workdir>
bool fs_stream_play(const char *workdir, bool changed);
// hle/autoload.c: Link is in a level (not the title, the file select or a load): switching saves now would lose what was not saved
bool sshd_game_in_play(void);
void fs_save_hold(void);
void fs_save_unlock(void);
// Before the frame `next_frame` is rendered (even = left eye): lets a connected headset's head pose change the eye transform e (4x4 row-major).
void xr_stream_eye(uint64_t next_frame, float e[16]);
// Multiview host, before a frame: the eye fields the headset told (tangents left, right, up, down per eye, overscan included) that the two eye images are
// to be fitted to (xr_eye_set_pair_fit). false: no fit (allow false, no headset field yet, a fixed or off game field, LARECOMP_SSHD_XR_FIT=0).
bool xr_stream_fit(bool allow, float f[2][4]);
// A rumble pulse for one of the headset's hands (0 left, 1 right; amplitude 0..1, frequency 0 = default). No-op without a connected headset.
void xr_stream_haptic(int hand, float amplitude, float freq_hz, int ms);
// True while a headset that has STREAM_CAP_FLAT looks at a flat screen (menu, map, title, cutscene, loading): the flat picture goes out as ONE full-size mono picture.
bool xr_stream_flat_active(void);
// The HUD panel goes into the stream's eye images as an inset (device.c vk_hud_inset). LARECOMP_SSHD_STREAM_HUD_INSET=0 off.
bool xr_stream_hud_inset(void);
