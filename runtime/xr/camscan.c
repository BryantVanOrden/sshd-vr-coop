// sshd-quest VR research: find SSHD's camera in the vertex-stage constant buffers (the stereo renderer will rewrite
// view / projection there per eye, as a camera-row matcher does). Off by default.
// LARECOMP_SSHD_CAMSCAN=<frame>: on that present frame (and the next LARECOMP_SSHD_CAMSCAN_N-1, default 1), every draw's
// vertex UBO slots are searched for a perspective projection (a 4x4 whose last row or column is 0 0 -1 0) and for a
// view matrix (3x4 rows with an orthonormal 3x3 part). Each (slot, size, offset, kind) is logged once per frame with
// the matrix, so the scene camera's buffer can be told from shadow / UI / effect ones.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static long g_at = -2, g_n = 1;
static uint64_t g_frame;
#define SEEN_MAX 512
static uint64_t g_seen[SEEN_MAX];
static int g_nseen;

static bool approx(float a, float b) { return fabsf(a - b) < 1e-4f; }
static bool unit3(const float *r) { float l = r[0] * r[0] + r[1] * r[1] + r[2] * r[2]; return fabsf(l - 1) < 1e-3f; }
static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// every entry 0 or +-1: an axis permutation (texture / effect setups), not a camera
static bool axis_perm(const float *m) {
    for (int i = 0; i < 12; i++) if ((i & 3) != 3 && !approx(m[i], 0) && !approx(fabsf(m[i]), 1)) return false;
    return true;
}
// rows r0..r2 of a 3x4 (stride 4)
static bool view_rows(const float *m) {
    return unit3(m) && unit3(m + 4) && unit3(m + 8) && fabsf(dot3(m, m + 4)) < 1e-3f && fabsf(dot3(m, m + 8)) < 1e-3f &&
           fabsf(dot3(m + 4, m + 8)) < 1e-3f && !axis_perm(m);
}
static bool persp_rowmajor(const float *m) { return approx(m[12], 0) && approx(m[13], 0) && approx(fabsf(m[14]), 1) && approx(m[15], 0) && fabsf(m[0]) > 0.1f && fabsf(m[5]) > 0.1f; }
static bool persp_colmajor(const float *m) { return approx(m[3], 0) && approx(m[7], 0) && approx(fabsf(m[11]), 1) && approx(m[15], 0) && fabsf(m[0]) > 0.1f && fabsf(m[5]) > 0.1f; }

// slots: nslots {addr, size} pairs (exec.c's Range)
// LARECOMP_SSHD_CAMFIND=1 (with CAMSCAN): on the scan frame, search the guest heap for the main view's 12 floats (the
// game's camera object holds the view it computed; the renderer copies it into cbuf 0) and log where they are, with
// the 64 floats around each hit - the camera object's eye / at / up / fovy fields are near.
static void camfind(const float *view, uint64_t frame) {
    static uint64_t done_frame = ~0ull;
    if (!getenv("LARECOMP_SSHD_CAMFIND") || done_frame == frame) return;
    done_frame = frame;
    int hits = 0;
#ifdef _WIN32
    uint64_t a = GUEST_ADDR(0x7000000000ull), end = HEAP_BASE + HEAP_MAX;  // modules (.data / .bss), alias, heap
    while (a < end && hits < 48) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) break;
        uint64_t rb = (uint64_t)(uintptr_t)mi.BaseAddress, re = rb + mi.RegionSize;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            for (uint64_t p = rb; p + 48 <= re && hits < 48; p += 4) {
                const float *f = (const float *)(uintptr_t)p;
                // the view as is (rows), or its rotation transposed (columns: x y z axes as vectors)
                bool rows = f[0] == view[0] && f[1] == view[1] && f[2] == view[2] && !memcmp(f, view, 48);
                bool cols = f[0] == view[0] && f[1] == view[4] && f[2] == view[8] && f[3] == view[1] && f[4] == view[5] && f[5] == view[9];
                if (!rows && !cols) continue;
                // per-draw constant buffer copies: the projection sits right before the view (skip them)
                if (rows && p - rb >= 64 && approx(f[-4], 0) && approx(f[-3], 0) && approx(f[-2], -1) && approx(f[-1], 0)) continue;
                hits++;
                LOG("[camfind] frame %llu view %s at %llx (main +%llx)\n", (unsigned long long)frame, rows ? "rows" : "columns",
                    (unsigned long long)p, (unsigned long long)(p - MAIN_BASE));
                if (hits <= 8) {
                    const float *w = f - 32;
                    for (int r = 0; r < 96; r += 4)
                        LOG("[camfind]   %+4d %12.4f %12.4f %12.4f %12.4f\n", (r - 32) * 4, w[r], w[r + 1], w[r + 2], w[r + 3]);
                }
            }
        }
        a = re;
    }
    // the camera's eye in the world (-R^T t): an EGG::LookAtCamera keeps it as mPos (Switch: vtable, view 3x4 at +8,
    // old view at +0x38, mPos +0x68, mAt +0x74, mUp +0x80). Fuzzy (the game thread may already be a frame ahead).
    float eye[3];
    for (int i = 0; i < 3; i++) eye[i] = -(view[i] * view[3] + view[4 + i] * view[7] + view[8 + i] * view[11]);
    LOG("[camfind] frame %llu: camera eye (%.2f %.2f %.2f); looking for it as floats\n", (unsigned long long)frame, eye[0], eye[1], eye[2]);
    int ehits = 0;
    a = GUEST_ADDR(0x7000000000ull);
    while (a < end && ehits < 32) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) break;
        uint64_t rb = (uint64_t)(uintptr_t)mi.BaseAddress, re = rb + mi.RegionSize;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            for (uint64_t p = rb + 0x70; p + 0x40 <= re && ehits < 32; p += 4) {
                const float *f = (const float *)(uintptr_t)p;
                if (!(fabsf(f[0] - eye[0]) <= 2 && fabsf(f[1] - eye[1]) <= 2 && fabsf(f[2] - eye[2]) <= 2)) continue;  // (NaN fails)
                // an mAt beside it: finite and within 5000 units of the eye
                if (!(fabsf(f[3] - eye[0]) < 5000 && fabsf(f[4] - eye[1]) < 5000 && fabsf(f[5] - eye[2]) < 5000)) continue;
                ehits++;
                const float *v = (const float *)(uintptr_t)(p - 0x60);  // where a LookAtCamera's view would be
                bool lac = view_rows(v);
                LOG("[camfind] eye at %llx (main +%llx)%s: next %.2f %.2f %.2f | %.2f %.2f %.2f\n", (unsigned long long)p,
                    (unsigned long long)(p - MAIN_BASE), lac ? " <- view 0x60 before: LookAtCamera layout" : "",
                    f[3], f[4], f[5], f[6], f[7], f[8]);
                if (lac) {  // the object: vtable pointer at eye - 0x68; its first virtual functions (main-relative)
                    uint64_t obj = p - 0x68, vt = *(const uint64_t *)(uintptr_t)obj;
                    LOG("[camfind]   LookAtCamera object %llx (main +%llx), vtable %llx (main +%llx):", (unsigned long long)obj,
                        (unsigned long long)(obj - MAIN_BASE), (unsigned long long)vt, (unsigned long long)(vt - MAIN_BASE));
                    if (vt >= MAIN_BASE && vt < MAIN_BASE + 0x30000000ull)
                        for (int i = 0; i < 12; i++) LOG(" [%d] +%llx", i, (unsigned long long)(*(const uint64_t *)(uintptr_t)(vt + 8 * i) - MAIN_BASE));
                    LOG("\n");
                }
            }
        }
        a = re;
    }
#endif
    LOG("[camfind] frame %llu: %d copies of the main view in the heap\n", (unsigned long long)frame, hits);
}

static unsigned g_draws, g_cam_draws, g_rt_hist[8][3];  // per frame: draws, draws whose slot 0 holds proj+view; render targets of those
static void frame_summary(void) {
    if (!g_draws) return;
    LOG("[camscan] frame %llu summary: %u draws, %u with the slot-0 camera (proj +0, view +16)\n", (unsigned long long)g_frame, g_draws, g_cam_draws);
    for (int i = 0; i < 8 && g_rt_hist[i][2]; i++) LOG("[camscan]   camera draws into %ux%u: %u\n", g_rt_hist[i][0], g_rt_hist[i][1], g_rt_hist[i][2]);
    g_draws = g_cam_draws = 0; memset(g_rt_hist, 0, sizeof g_rt_hist);
}

void sshd_camscan_draw(int stage, const uint64_t *slots, int nslots, uint64_t fs_hash, unsigned rt_w, unsigned rt_h) {
    if (g_at == -2) {
        const char *e = getenv("LARECOMP_SSHD_CAMSCAN");
        g_at = e ? atol(e) : -1;
        const char *n = getenv("LARECOMP_SSHD_CAMSCAN_N");
        if (n) g_n = atol(n);
    }
    if (g_at < 0) return;
    extern uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    if ((long)f < g_at || (long)f >= g_at + g_n) { if (f != g_frame) { frame_summary(); g_frame = f; } return; }
    if (f != g_frame) { frame_summary(); g_frame = f; g_nseen = 0; LOG("[camscan] frame %llu\n", (unsigned long long)f); }
    if (stage == 0) {
        g_draws++;
        const float *c0 = slots[0] && slots[1] >= 112 ? (const float *)(uintptr_t)slots[0] : NULL;
        bool is_cam = c0 && persp_rowmajor(c0) && view_rows(c0 + 16);
        // LARECOMP_SSHD_CAMSCAN_MISS=<width>: main-pass draws (render target that wide) WITHOUT the slot-0 camera,
        // once per fragment shader: their slot 0 head, to find how they get the camera (hair, hands, effects ...)
        static long miss_w = -2;
        if (miss_w == -2) { const char *e = getenv("LARECOMP_SSHD_CAMSCAN_MISS"); miss_w = e ? atol(e) : -1; }
        if (!is_cam && miss_w > 0 && rt_w == (unsigned)miss_w) {
            static uint64_t seen_fs[256]; static int nseen_fs;
            bool seen = false;
            for (int i = 0; i < nseen_fs; i++) if (seen_fs[i] == fs_hash) { seen = true; break; }
            if (!seen && nseen_fs < 256) {
                seen_fs[nseen_fs++] = fs_hash;
                LOG("[camscan] miss fs %016llx rt %ux%u slots:", (unsigned long long)fs_hash, rt_w, rt_h);
                for (int s2 = 0; s2 < nslots; s2++) if (slots[2 * s2]) LOG(" %d:%llu", s2, (unsigned long long)slots[2 * s2 + 1]);
                LOG("\n");
                for (int s2 = 0; s2 < 3 && s2 < nslots; s2++) {
                    if (!slots[2 * s2] || slots[2 * s2 + 1] < 16) continue;
                    const float *m = (const float *)(uintptr_t)slots[2 * s2];
                    for (int r0 = 0; r0 < 32 && r0 * 4 < (int)slots[2 * s2 + 1]; r0 += 4)
                        LOG("[camscan]   s%d +%2d %10.4f %10.4f %10.4f %10.4f\n", s2, r0, m[r0], m[r0 + 1], m[r0 + 2], m[r0 + 3]);
                }
            }
        }
        if (is_cam) camfind(c0 + 16, f);
        if (is_cam) {
            g_cam_draws++;
            for (int i = 0; i < 8; i++) {
                if (!g_rt_hist[i][2]) { g_rt_hist[i][0] = rt_w, g_rt_hist[i][1] = rt_h; }
                if (g_rt_hist[i][0] == rt_w && g_rt_hist[i][1] == rt_h) { g_rt_hist[i][2]++; break; }
            }
        }
    }
    {   // LARECOMP_SSHD_CAMDUMP_FS=<hash>,<hash>: every stage slot of those fragment shaders' draws, 64 floats each
        static uint64_t want[8]; static int nw = -1;
        if (nw < 0) { nw = 0; for (const char *p = getenv("LARECOMP_SSHD_CAMDUMP_FS"); p && *p && nw < 8;) { want[nw++] = strtoull(p, (char **)&p, 16); while (*p == ',') p++; } }
        static uint64_t dumped[8]; static uint64_t dumped_frame;
        if (dumped_frame != f) { memset(dumped, 0, sizeof dumped); dumped_frame = f; }
        for (int i = 0; i < nw; i++) if (want[i] == fs_hash && !dumped[i]) {
            dumped[i] = 1;
            for (int s2 = 0; s2 < nslots; s2++) {
                uint64_t a2 = slots[2 * s2], z2 = slots[2 * s2 + 1];
                if (!a2 || !z2) continue;
                const float *u2 = (const float *)(uintptr_t)a2;
                LOG("[camdump] fs %016llx stage %d slot %d size %llu:\n", (unsigned long long)fs_hash, stage, s2, (unsigned long long)z2);
                for (int r0 = 0; r0 < 64 && r0 * 4 < (int)z2; r0 += 4)
                    LOG("[camdump]   +%3d %10.4f %10.4f %10.4f %10.4f\n", r0, u2[r0], u2[r0 + 1], u2[r0 + 2], u2[r0 + 3]);
            }
        }
    }
    for (int s = 0; s < nslots; s++) {
        uint64_t a = slots[2 * s], sz = slots[2 * s + 1];
        if (!a || sz < 48) continue;
        const float *u = (const float *)(uintptr_t)a;
        int nf = (int)(sz / 4);
        for (int k = 0; k + 12 <= nf; k += 4) {
            int kind = 0;
            if (k + 16 <= nf && persp_rowmajor(u + k)) kind = 1;
            else if (k + 16 <= nf && persp_colmajor(u + k)) kind = 2;
            else if (view_rows(u + k)) kind = 3;
            if (!kind) continue;
            uint64_t key = ((uint64_t)stage << 60) ^ ((uint64_t)s << 52) ^ (sz << 20) ^ ((uint64_t)k << 2) ^ kind;
            bool seen = false;
            for (int i = 0; i < g_nseen; i++) if (g_seen[i] == key) { seen = true; break; }
            if (seen) continue;
            if (g_nseen < SEEN_MAX) g_seen[g_nseen++] = key;
            static const char *const names[] = {"", "proj(row-major)", "proj(col-major)", "view 3x4"};
            LOG("[camscan] stage %d slot %d size %llu +%d floats: %s (addr %llx, fs %016llx, rt %ux%u)\n", stage, s,
                (unsigned long long)sz, k, names[kind], (unsigned long long)a, (unsigned long long)fs_hash, rt_w, rt_h);
            int cnt = kind == 3 ? 12 : 16;
            char line[512]; int o = 0;
            for (int i = 0; i < cnt && o < (int)sizeof line - 16; i++) o += snprintf(line + o, sizeof line - o, " %.4f", u[k + i]);
            LOG("[camscan]   %s\n", line);
            if (kind == 3) k += 8;
            else k += 12;
        }
    }
}
