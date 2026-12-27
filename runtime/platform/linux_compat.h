// What glibc before 2.38 lacks (included via runtime/platform.h on Linux only): the AppImage is built against
// Ubuntu 22.04's glibc 2.35 (no strlcpy / strlcat until 2.38, no arc4random until 2.36).
#pragma once
#include <stdint.h>
#include <string.h>

#if defined(__ANDROID__)
#include <stdlib.h>
// Android Bionic natively provides strlcpy, strlcat, arc4random and arc4random_uniform in libc
#else
#include <sys/random.h>

#ifndef __GLIBC_PREREQ
#define __GLIBC_PREREQ(maj, min) 0
#endif

#if !__GLIBC_PREREQ(2, 38)
static inline size_t strlcpy(char *d, const char *s, size_t n) {
    size_t len = strlen(s);
    if (n) {
        size_t k = len < n - 1 ? len : n - 1;
        memcpy(d, s, k);
        d[k] = 0;
    }
    return len;
}
static inline size_t strlcat(char *d, const char *s, size_t n) {
    size_t dl = strnlen(d, n);
    if (dl == n) return n + strlen(s);
    return dl + strlcpy(d + dl, s, n - dl);
}
#endif

#if !__GLIBC_PREREQ(2, 36)
static inline uint32_t arc4random(void) {
    uint32_t v = 0;
    while (getrandom(&v, sizeof v, 0) != sizeof v) {}
    return v;
}
static inline uint32_t arc4random_uniform(uint32_t n) {
    if (n < 2) return 0;
    uint32_t min = -n % n, r;  // reject the low values that would bias the modulo
    do r = arc4random(); while (r < min);
    return r % n;
}
#endif
#endif

// Write tracking by page protection (platform/linux.c): the kernel stops short (or fails with EFAULT) when it is asked
// to read a file into a read-only guest page. These wrap the calls that hand the kernel a destination buffer: one that
// lies in the guest window is opened first and kept out of tracking until the call returns. C only (C++ uses std::).
#ifndef __cplusplus
#include <stdio.h>
#include <unistd.h>
extern uint64_t plat_wt_lo, plat_wt_hi;  // the guest window (0, 0 before it is claimed)
void plat_guest_write_begin(uint64_t addr, uint64_t size);
void plat_guest_write_end(uint64_t addr, uint64_t size);
static inline int plat_wt_guest(const void *p, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p & 0x00FFFFFFFFFFFFFFull;
    return n && a < plat_wt_hi && a + n > plat_wt_lo;
}
static inline ssize_t plat_wt_pread(int fd, void *buf, size_t n, off_t off) {
    if (!plat_wt_guest(buf, n)) return pread(fd, buf, n, off);
    plat_guest_write_begin((uint64_t)(uintptr_t)buf, n);
    ssize_t r = pread(fd, buf, n, off);
    plat_guest_write_end((uint64_t)(uintptr_t)buf, n);
    return r;
}
static inline ssize_t plat_wt_read(int fd, void *buf, size_t n) {
    if (!plat_wt_guest(buf, n)) return read(fd, buf, n);
    plat_guest_write_begin((uint64_t)(uintptr_t)buf, n);
    ssize_t r = read(fd, buf, n);
    plat_guest_write_end((uint64_t)(uintptr_t)buf, n);
    return r;
}
static inline size_t plat_wt_fread(void *buf, size_t sz, size_t cnt, FILE *f) {
    if (!plat_wt_guest(buf, sz * cnt)) return fread(buf, sz, cnt, f);
    plat_guest_write_begin((uint64_t)(uintptr_t)buf, sz * cnt);
    size_t r = fread(buf, sz, cnt, f);
    plat_guest_write_end((uint64_t)(uintptr_t)buf, sz * cnt);
    return r;
}
#define pread(fd, buf, n, off) plat_wt_pread(fd, buf, n, off)
#define read(fd, buf, n) plat_wt_read(fd, buf, n)
#define fread(buf, sz, cnt, f) plat_wt_fread(buf, sz, cnt, f)
#endif
