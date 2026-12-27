// The Android movie player (runtime/hle/movie_ndk.h) on a device, with a clip of our own (sshd/tests/android_movie_ndk.sh
// makes it with ffmpeg's test pictures): every frame and every audio buffer arrives, in time order, then the end.
#include <dlfcn.h>
#include <stdio.h>
#define MNDK_LOG(...) printf(__VA_ARGS__)
#include "../../runtime/hle/movie_ndk.h"

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // (an app process has binder threads; a shell program must start them itself or the codecs never answer)
    void *bn = dlopen("libbinder_ndk.so", RTLD_NOW);
    void (*pool)(void) = bn ? (void (*)(void))dlsym(bn, "ABinderProcess_startThreadPool") : NULL;
    if (pool) pool();
    int want = argc > 2 ? atoi(argv[2]) : 120;
    AVFormatContext *f = NULL;
    if (avformat_open_input(&f, argv[1], NULL, NULL) < 0 || avformat_find_stream_info(f, NULL) < 0) return printf("FAIL open\n"), 1;
    AVCodecContext *dec[MNDK_STREAMS] = {0};
    int frames = 0, samples = 0, order = 1;
    int64_t last[MNDK_STREAMS], t_conv = 0, t0 = av_gettime_relative();
    for (unsigned i = 0; i < f->nb_streams; i++) {
        AVCodecParameters *p = f->streams[i]->codecpar;
        printf("track %u: type %d, %dx%d %.2f fps, %d Hz %d ch\n", i, p->codec_type, p->width, p->height, av_q2d(f->streams[i]->avg_frame_rate), p->sample_rate, p->ch_layout.nb_channels);
        dec[i] = avcodec_alloc_context3(avcodec_find_decoder(p->codec_id));
        avcodec_parameters_to_context(dec[i], p);
        if (avcodec_open2(dec[i], avcodec_find_decoder(p->codec_id), NULL) < 0) return printf("FAIL decoder\n"), 1;
        last[i] = -1;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    uint8_t *nv = NULL, *rgba = NULL;
    for (int eof = 0; !eof;) {
        eof = av_read_frame(f, pkt) < 0;
        for (unsigned i = 0; i < f->nb_streams; i++) {
            if (!eof && (int)i != pkt->stream_index) continue;
            avcodec_send_packet(dec[i], eof ? NULL : pkt);
            while (avcodec_receive_frame(dec[i], fr) == 0) {
                if (fr->pts < last[i]) order = 0;
                last[i] = fr->pts;
                if (!dec[i]->video) { samples += fr->nb_samples; continue; }
                frames++;
                int w = fr->width, h = fr->height;
                if (!nv) nv = malloc((size_t)w * h * 2), rgba = malloc((size_t)w * h * 4);
                int64_t a = av_gettime_relative();
                for (int y = 0; y < h / 2; y++)
                    for (int x = 0; x < w / 2; x++) nv[y * w + 2 * x] = fr->data[1][y * w / 2 + x], nv[y * w + 2 * x + 1] = fr->data[2][y * w / 2 + x];
                movie_nv12_to_rgba(fr->data[0], w, nv, w, w, h, rgba, w * 4);
                t_conv += av_gettime_relative() - a;
                if (frames == 1) printf("first picture: top left %d %d %d, centre %d %d %d\n", rgba[0], rgba[1], rgba[2], rgba[(h / 2 * w + w / 2) * 4], rgba[(h / 2 * w + w / 2) * 4 + 1], rgba[(h / 2 * w + w / 2) * 4 + 2]);
            }
        }
    }
    double s = (av_gettime_relative() - t0) / 1e6;
    printf("%d pictures (want %d), %d audio samples, order %s, %.2f s total, %.1f ms a picture to convert\n", frames, want, samples,
           order ? "ok" : "WRONG", s, frames ? t_conv / 1000.0 / frames : 0.0);
    for (unsigned i = 0; i < f->nb_streams; i++) avcodec_free_context(&dec[i]);
    avformat_close_input(&f);
    int ok = frames == want && samples > 0 && order && !atomic_load(&mndk_dead);
    printf(ok ? "ok\n" : "FAIL\n");
    return !ok;
}
