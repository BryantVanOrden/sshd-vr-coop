// sshd-quest: copied from the sister Breath of the Wild project (runtime/platform/android_codec.h): MediaCodec helpers of the stream client.
// Android MediaCodec helpers shared by the compute (phone) and quest (headset) flavours of the stream.
// The NDK has no MediaCodecList, so the codec list is read through JNI: which hardware codec to ask for by name, and what it says about the size and rate.
#pragma once
#ifdef __ANDROID__
#include <stddef.h>
#include <stdint.h>
#include <media/NdkMediaCodec.h>

#ifdef __cplusplus
extern "C" {
#endif

// Looks for a hardware-accelerated codec of `mime` ("video/hevc"), an encoder or a decoder, never the Google software one when another exists.
// Logs every candidate and what the chosen one reports for w x h at `fps` (size supported, rate supported, bitrate range, achievable rates, low latency
// feature, instances) under "[codec]". name: the chosen codec's name ("" when none could be found: ask AMediaCodec by type instead). Returns 1 when a
// hardware codec was found. summary (optional): the one-line capability text for the app's log / UI.
int codec_pick(const char *mime, int encoder, int w, int h, int fps, char *name, size_t cap, char *summary, size_t scap);

// AMediaCodec_createCodecByName(name) when name is not empty, else the default codec of the type.
AMediaCodec *codec_create(const char *mime, int encoder, const char *name);

uint64_t codec_now_ns(void);   // CLOCK_MONOTONIC

// The phone hosts a headset: on = wake lock + Wi-Fi low-latency lock + multicast lock + foreground service "Hosting a headset" (MainActivity.computeHosting);
// off releases them all. plat_compute_hosting_active(): 1 while on (no background pause then).
void plat_compute_hosting(int on);
int plat_compute_hosting_active(void);

#ifdef __cplusplus
}
#endif
#endif
