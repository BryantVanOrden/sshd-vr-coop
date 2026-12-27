// Unit test of runtime/hle/movie_audio.h ( SkywardRecomp 6896244, MIT): any FFmpeg sample format -> s16.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include "../../runtime/hle/movie_audio.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static AVFrame *mk(enum AVSampleFormat fmt, int ch, int n) {
    AVFrame *f = av_frame_alloc();
    f->format = fmt; f->nb_samples = n;
    av_channel_layout_default(&f->ch_layout, ch);
    if (av_frame_get_buffer(f, 0) < 0) { printf("alloc failed\n"); fails++; }
    return f;
}

int main(void) {
    int16_t out[64];
    // planar float, stereo: 0.5 and -0.5
    AVFrame *f = mk(AV_SAMPLE_FMT_FLTP, 2, 4);
    for (int i = 0; i < 4; i++) { ((float *)f->extended_data[0])[i] = 0.5f; ((float *)f->extended_data[1])[i] = -0.5f; }
    CHECK(movie_audio_to_s16(f, out, 64, false) == 4);
    CHECK(out[0] == 16383 && out[1] == -16383 && out[6] == 16383);
    av_frame_free(&f);
    // packed s16 stereo is copied through
    f = mk(AV_SAMPLE_FMT_S16, 2, 3);
    for (int i = 0; i < 6; i++) ((int16_t *)f->extended_data[0])[i] = (int16_t)(i * 1000 - 2000);
    CHECK(movie_audio_to_s16(f, out, 64, false) == 3);
    CHECK(abs(out[0] + 2000) <= 2 && abs(out[5] - 3000) <= 2);
    av_frame_free(&f);
    // packed s32, double planar, u8 mono: not silent
    f = mk(AV_SAMPLE_FMT_S32, 1, 2);
    ((int32_t *)f->extended_data[0])[0] = 1 << 30; ((int32_t *)f->extended_data[0])[1] = -(1 << 30);
    CHECK(movie_audio_to_s16(f, out, 64, false) == 2 && out[0] > 16000 && out[1] < -16000);
    av_frame_free(&f);
    f = mk(AV_SAMPLE_FMT_DBLP, 2, 2);
    ((double *)f->extended_data[0])[0] = 1.0; ((double *)f->extended_data[1])[0] = -1.0;
    CHECK(movie_audio_to_s16(f, out, 64, false) == 2 && out[0] == 32767 && out[1] == -32767);
    av_frame_free(&f);
    f = mk(AV_SAMPLE_FMT_U8, 1, 2);
    f->extended_data[0][0] = 255; f->extended_data[0][1] = 0;
    CHECK(movie_audio_to_s16(f, out, 64, false) == 2 && out[0] > 32000 && out[1] <= -32000);
    av_frame_free(&f);
    // cap, and Vorbis 5.1 reorder (output k takes input vorbis_order[k])
    f = mk(AV_SAMPLE_FMT_FLTP, 6, 8);
    for (int c = 0; c < 6; c++) for (int i = 0; i < 8; i++) ((float *)f->extended_data[c])[i] = c / 10.0f;
    CHECK(movie_audio_to_s16(f, out, 12, true) == 2);        // 12 values / 6 channels
    CHECK(out[1] == (int16_t)(0.2f * 32767.0f) && out[2] == (int16_t)(0.1f * 32767.0f));
    av_frame_free(&f);
    printf(fails ? "test_movie_audio: %d FAILED\n" : "test_movie_audio: ok\n", fails);
    return fails != 0;
}
