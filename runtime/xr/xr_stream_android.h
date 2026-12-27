// sshd-quest compute streaming, host side on Android: the encoder half (xr_stream_android.c). The shared host (xr_stream_win.c, built for Windows and, with SSHD_STREAM_HOST, for the
// Android flat flavor) owns the protocol, the poses, the pad and the statistics; this file turns "the two eye images of one pair" into HEVC access units:
// the pair is blitted side by side into a Vulkan swapchain whose ANativeWindow is the input Surface of an NDK AMediaCodec hardware encoder (no CPU readback, no colour
// conversion on the CPU), and a thread of ours drains the encoder's output.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../nvn/vulkan/vk.h"

typedef struct XaEnc XaEnc;
// One access unit: data (Annex B, parameter sets in front of every key frame), key, the time the picture was handed to the encoder (xa_submit's ts_ns, matched from the codec's
// presentation time), and the time it came out.
typedef void (*XaOut)(void *user, const uint8_t *data, size_t n, bool key, uint64_t submit_ns, uint64_t out_ns);

// Opens the encoder for one picture of w x h (both eyes side by side, so w = 2 * eye width). codec_name: out, the encoder's name. NULL and a reason in why when it cannot.
XaEnc *xa_open(int w, int h, int fps, int kbps, XaOut cb, void *user, char *codec_name, size_t name_cap, char *why, size_t why_cap);
// Blits left and right (the game's eye images, any size: scaled to half of the picture each; flip = stored bottom row first) into the next swapchain image and presents it.
// 1: handed to the encoder (*ts_ns = now, *cpu_ms = the time spent recording and submitting), 0: no free image yet (the picture is dropped), -1: failed.
int xa_submit(XaEnc *e, TexBackend *left, TexBackend *right, bool flip, uint64_t *ts_ns, float *cpu_ms);
void xa_request_key(XaEnc *e);
void xa_set_bitrate(XaEnc *e, int kbps);
void xa_close(XaEnc *e);
// Counters for the log: pictures in / out of the codec, pictures the codec could not match to a submit.
void xa_stats(XaEnc *e, uint64_t *in, uint64_t *out, uint64_t *unmatched, double *ts_offset_ms);
