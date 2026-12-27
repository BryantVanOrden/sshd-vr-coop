// Game audio over the stream: see xr_stream_audio.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../sshd/stream/stream_proto.h"

#ifdef __cplusplus
extern "C" {
#endif
typedef int (*XrAudioSend)(const uint8_t *buf, int n);   // one datagram to the headset: 0 sent
// compute (Windows, xr_stream_win.c)
void xr_stream_audio_init(XrAudioSend send);           // installs the audio renderer's tap and the local-mute hook
void xr_stream_audio_session(uint32_t token, bool on); // a headset session starts (token) or ends
void xr_stream_audio_log(double secs);                 // the per-second "[sshd_stream] audio: tx ..." line
// headset (Quest client, xr_client.c)
void xr_stream_audio_rx(const StreamHdr *hd, const uint8_t *payload, size_t n);   // one STREAM_T_AUDIO datagram
void xr_stream_audio_client_log(double secs);
#ifdef __cplusplus
}
#endif
void xr_stream_audio_client_reset(void);   // a new session: the client's jitter buffer starts over
