#pragma once
// Plain-C picture helpers for the Android movie player (movie_ndk.h); no Android headers, so
// sshd/tests/test_movie_yuv.c can include it on the PC.
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

// A decoder's output buffer (I420, or NV12 when semi) with its row stride and slice height -> three tight I420
// planes. left / top: the crop rectangle's origin (even).
static inline void movie_to_i420(const uint8_t *src, int semi, int stride, int slice, int left, int top,
                                 int w, int h, uint8_t *y, uint8_t *u, uint8_t *v) {
    const uint8_t *sy = src + (size_t)top * stride + left;
    for (int r = 0; r < h; r++) memcpy(y + (size_t)r * w, sy + (size_t)r * stride, w);
    int cw = w / 2, ch = h / 2;
    const uint8_t *c = src + (size_t)stride * slice;
    if (semi) {
        for (int r = 0; r < ch; r++) {
            const uint8_t *s = c + (size_t)(top / 2 + r) * stride + left;
            uint8_t *du = u + (size_t)r * cw, *dv = v + (size_t)r * cw;
            int x = 0;
#if defined(__aarch64__)
            for (; x + 16 <= cw; x += 16) {
                uint8x16x2_t p = vld2q_u8(s + 2 * x);
                vst1q_u8(du + x, p.val[0]);
                vst1q_u8(dv + x, p.val[1]);
            }
#endif
            for (; x < cw; x++) du[x] = s[2 * x], dv[x] = s[2 * x + 1];
        }
    } else {
        int cs = stride / 2;
        const uint8_t *cv = c + (size_t)cs * (slice / 2);
        for (int r = 0; r < ch; r++) {
            memcpy(u + (size_t)r * cw, c + (size_t)(top / 2 + r) * cs + left / 2, cw);
            memcpy(v + (size_t)r * cw, cv + (size_t)(top / 2 + r) * cs + left / 2, cw);
        }
    }
}

static inline uint8_t movie_clamp(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
// BT.601, limited range (what swscale assumes on the PC for these untagged movies)
static inline void movie_px(int y, int u, int v, uint8_t *d) {
    int c = 298 * (y - 16) + 128;
    u -= 128, v -= 128;
    d[0] = movie_clamp((c + 409 * v) >> 8);
    d[1] = movie_clamp((c - 100 * u - 208 * v) >> 8);
    d[2] = movie_clamp((c + 516 * u) >> 8);
    d[3] = 255;
}

static inline void movie_nv12_to_rgba(const uint8_t *yp, int ys, const uint8_t *uvp, int uvs, int w, int h,
                                      uint8_t *out, int os) {
    for (int r = 0; r < h; r++) {
        const uint8_t *y = yp + (size_t)r * ys, *uv = uvp + (size_t)(r / 2) * uvs;
        uint8_t *d = out + (size_t)r * os;
        int x = 0;
#if defined(__aarch64__)
        for (; x + 8 <= w; x += 8) {
            // 6-bit fixed point: 74 = 1.164, 102 = 1.596, 25 = 0.391, 52 = 0.813, 129 = 2.018
            uint8x8x2_t c = vuzp_u8(vld1_u8(uv + x), vdup_n_u8(128));
            uint8x8_t ud = vzip_u8(c.val[0], c.val[0]).val[0], vd = vzip_u8(c.val[1], c.val[1]).val[0];
            int16x8_t l = vmulq_n_s16(vreinterpretq_s16_u16(vsubl_u8(vld1_u8(y + x), vdup_n_u8(16))), 74);
            int16x8_t u = vreinterpretq_s16_u16(vsubl_u8(ud, vdup_n_u8(128)));
            int16x8_t v = vreinterpretq_s16_u16(vsubl_u8(vd, vdup_n_u8(128)));
            uint8x8x4_t p;
            p.val[0] = vqrshrun_n_s16(vqaddq_s16(l, vmulq_n_s16(v, 102)), 6);
            p.val[1] = vqrshrun_n_s16(vqsubq_s16(l, vmlaq_n_s16(vmulq_n_s16(u, 25), v, 52)), 6);
            p.val[2] = vqrshrun_n_s16(vqaddq_s16(l, vmulq_n_s16(u, 129)), 6);
            p.val[3] = vdup_n_u8(255);
            vst4_u8(d + 4 * x, p);
        }
#endif
        for (; x < w; x++) movie_px(y[x], uv[x & ~1], uv[(x & ~1) + 1], d + 4 * x);
    }
}
