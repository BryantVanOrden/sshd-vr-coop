#pragma once
// (split out of movie.c so sshd/tests/test_movie_audio.c can include it)
#include <stdbool.h>
#include <stdint.h>
#if !defined(__ANDROID__)   // (Android: AVFrame comes from movie_ndk.h, included before this)
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
#endif

// Any FFmpeg sample format (planar or packed float, double, s16, s32, u8) -> interleaved s16, at most cap_samples
// values; returns the samples per channel written. vorbis51: FFmpeg reorders Vorbis 5.1 to FL FR FC LFE BL BR, the
// game expects Vorbis order (FL FC FR BL BR LFE) and reorders itself. (SkywardRecomp 6896244, MIT; it read only FLTP
// before and every other format came out as silence.)
static inline int movie_audio_to_s16(const AVFrame *f, int16_t *out, int cap_samples, bool vorbis51) {
    static const int vorbis_order[6] = {0, 2, 1, 4, 5, 3};
    int ch = f->ch_layout.nb_channels, n = f->nb_samples;
    if (ch <= 0) return 0;
    if (n * ch > cap_samples) n = cap_samples / ch;
    bool planar = av_sample_fmt_is_planar(f->format);
    enum AVSampleFormat packed = av_get_packed_sample_fmt(f->format);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < ch; k++) {
            int src = vorbis51 ? vorbis_order[k] : k, at = planar ? i : i * ch + src;
            const uint8_t *data = f->extended_data[planar ? src : 0];
            float s = packed == AV_SAMPLE_FMT_FLT ? ((const float *)data)[at]
                    : packed == AV_SAMPLE_FMT_DBL ? (float)((const double *)data)[at]
                    : packed == AV_SAMPLE_FMT_S16 ? ((const int16_t *)data)[at] / 32768.0f
                    : packed == AV_SAMPLE_FMT_S32 ? ((const int32_t *)data)[at] / 2147483648.0f
                    : packed == AV_SAMPLE_FMT_U8 ? (data[at] - 128) / 128.0f : 0.0f;  // (unknown: silence, timing kept)
            if (s > 1.0f) s = 1.0f;
            if (s < -1.0f) s = -1.0f;
            out[i * ch + k] = (int16_t)(s * 32767.0f);
        }
    return n;
}
