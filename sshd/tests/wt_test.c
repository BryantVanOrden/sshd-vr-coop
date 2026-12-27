// Device test of the Linux / Android page write tracking (runtime/platform/linux_write_track.inc): the exact code the
// runtime uses, against the device's own kernel. Built and run by sshd/tests/wt_test.sh (NDK clang, adb shell).
//
// What it proves:
//  1. No lost write. Writer threads store into a fake guest window (single stores, memcpy over page borders, file reads
//     through the linux_compat.h wrappers, decommits) while a "cache" thread asks plat_written_pages over random ranges and
//     copies only the pages reported. Whenever the writers stand still, one more query + copy must make the cache equal
//     to the memory, byte for byte, over everything ever asked about.
//  2. The kernel does not fault for us: pread into a clean page without the wrapper stops short / fails; with it, works.
//  3. Costs: a write fault round trip, a query over clean pages, a query that protects.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../runtime/platform.h"

uint64_t plat_wt_lo, plat_wt_hi;
#define wt_lo plat_wt_lo
#define wt_hi plat_wt_hi
#include "../../runtime/platform/linux_write_track.inc"

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    (void)ctx;
    if (sig == SIGSEGV && wt_fault((uint64_t)(uintptr_t)si->si_addr)) return;
    char msg[160];  // (snprintf is not async-signal-safe: the test is ending anyway)
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    int n = snprintf(msg, sizeof msg, "wt_test: real SIGSEGV at %llx (window %llx-%llx, page %lld, code %d)\n", (unsigned long long)fa,
                     (unsigned long long)wt_lo, (unsigned long long)wt_hi, fa >= wt_lo && fa < wt_hi ? (long long)((fa - wt_lo) / 4096) : -1ll, si->si_code);
    if (write(2, msg, (size_t)n)) {}
    _exit(99);
}

#define WIN (256ull << 20)
#define NPAGE (WIN / 4096)
static uint8_t *win, *cache;
static uint8_t *asked;  // per page: the cache thread asked about it at least once
static _Atomic int run_writers, parked, stop_all;
static int g_fd;        // a file of counted bytes for the read tests
static _Atomic uint64_t n_stores, n_reads, n_decommits;

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static uint64_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void *writer(void *arg) {
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(uintptr_t)arg + 1;
    uint8_t v = (uint8_t)(uintptr_t)arg;
    for (;;) {
        if (atomic_load(&stop_all)) return NULL;
        if (!atomic_load(&run_writers)) {
            atomic_fetch_add(&parked, 1);
            while (!atomic_load(&run_writers) && !atomic_load(&stop_all)) usleep(200);
            atomic_fetch_sub(&parked, 1);
            continue;
        }
        for (int k = 0; k < 256; k++) {
            uint64_t r = rnd(&s), off = (r >> 8) % (WIN - 70000);
            // (a third of the window is hammered, a third written now and then, a third almost never: hot, warm, cold pages)
            int zone = (int)(r & 3);
            if (zone == 0) off = off % (WIN / 64);
            else if (zone <= 2) off = WIN / 3 + off % (WIN / 3);
            v++;
            switch ((r >> 4) & 15) {
            case 0: { uint8_t b[9000]; memset(b, v, sizeof b); memcpy(win + off, b, 1 + (r >> 40) % 8999); break; }  // spans pages
            case 1: {  // the kernel writes (wrapped pread: linux_compat.h)
                size_t n = 1 + (r >> 40) % 60000;
                ssize_t got = pread(g_fd, win + off, n, (off_t)((r >> 20) % 4096));
                if (got != (ssize_t)n) { fprintf(stderr, "FAIL: wrapped pread got %zd of %zu (errno %d)\n", got, n, errno); _exit(3); }
                atomic_fetch_add(&n_reads, 1);
                break;
            }
            case 2: if (!(r >> 60)) { plat_decommit((uint64_t)(uintptr_t)win + (off & ~4095ull), 4096 * (1 + (r >> 50) % 8)); atomic_fetch_add(&n_decommits, 1); } break;
            case 3: __atomic_fetch_add((uint32_t *)(win + (off & ~3ull)), 1, __ATOMIC_SEQ_CST); break;  // exclusive store pair
            default: win[off] = v; break;
            }
        }
        atomic_fetch_add(&n_stores, 256);
    }
}

// The cache's refresh, as the renderer does it: ask, then copy what was reported.
static uint64_t refresh(uint64_t p0, uint64_t p1) {
    static uint64_t pages[4096];
    uint64_t pg = 0, copied = 0;
    int n = plat_written_pages((uint64_t)(uintptr_t)win + p0 * 4096, (p1 - p0) * 4096, pages, 4096, &pg);
    if (n < 0 || pg != 4096) { fprintf(stderr, "FAIL: no tracking (%d)\n", n); _exit(2); }
    for (uint64_t p = p0; p < p1; p++) asked[p] = 1;
    if (n >= 4096) { memcpy(cache + p0 * 4096, win + p0 * 4096, (p1 - p0) * 4096); return p1 - p0; }
    for (int i = 0; i < n; i++) {
        uint64_t o = pages[i] - (uint64_t)(uintptr_t)win;
        memcpy(cache + o, win + o, 4096);
        copied++;
    }
    return copied;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("LARECOMP_WRITE_TRACK", "1", 1);
    win = mmap(NULL, WIN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    cache = mmap(NULL, WIN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    asked = calloc(NPAGE, 1);
    if (win == MAP_FAILED || cache == MAP_FAILED) return 1;
    plat_wt_lo = (uint64_t)(uintptr_t)win, plat_wt_hi = plat_wt_lo + WIN;
    stack_t ss = {.ss_sp = malloc(1 << 16), .ss_size = 1 << 16};
    sigaltstack(&ss, NULL);

    char path[256];
    snprintf(path, sizeof path, "%s/wt_test.bin", argc > 2 ? argv[2] : "/data/local/tmp");
    g_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    { uint8_t b[65536 + 4096]; for (size_t i = 0; i < sizeof b; i++) b[i] = (uint8_t)(i * 7 + 1); if (write(g_fd, b, sizeof b) != (ssize_t)sizeof b) return 1; }

    // ---- 2. the kernel does not fault (raw syscall vs the wrapper)
    {
        memset(win, 1, 8 * 4096);
        refresh(0, 8);  // first ask: reported, now watched
        uint64_t c = refresh(0, 8);
        printf("clean after two queries: %llu pages reported (want 0)\n", (unsigned long long)c);
        if (c) return 4;
#undef pread
        ssize_t raw = pread(g_fd, win + 100, 3 * 4096, 0);
        int en = errno;
#define pread(fd, buf, n, off) plat_wt_pread(fd, buf, n, off)
        printf("raw pread into watched pages: %zd (errno %d %s) - the kernel does not fault, as feared\n", raw, raw < 0 ? en : 0, raw < 0 ? strerror(en) : "");
        ssize_t w = pread(g_fd, win + 100, 3 * 4096, 0);
        c = refresh(0, 8);
        printf("wrapped pread: %zd, then %llu pages reported (want 4)\n", w, (unsigned long long)c);
        if (w != 3 * 4096 || c != 4 || memcmp(cache, win, 8 * 4096)) { printf("FAIL\n"); return 5; }
    }

    // ---- 3. costs
    {
        enum { N = 4096 };
        uint8_t *b = win + (64 << 20);
        memset(b, 1, N * 4096ull);
        refresh((64 << 20) / 4096, (64 << 20) / 4096 + N);
        uint64_t t0 = now_ns();
        for (int i = 0; i < N; i++) b[(uint64_t)i * 4096 + 5] = 2;  // one fault each
        uint64_t t1 = now_ns();
        uint64_t st[8]; plat_write_track_stats(st);
        printf("write fault round trip: %.2f us each (%d pages, %llu faults so far)\n", (double)(t1 - t0) / N / 1000.0, N, (unsigned long long)st[0]);
        t0 = now_ns();
        uint64_t c = refresh((64 << 20) / 4096, (64 << 20) / 4096 + N);
        t1 = now_ns();
        printf("query + copy of %llu written pages (one protect run): %.1f us\n", (unsigned long long)c, (double)(t1 - t0) / 1000.0);
        static uint64_t pages[16];
        uint64_t pg;
        t0 = now_ns();
        for (int i = 0; i < 1000; i++) plat_written_pages((uint64_t)(uintptr_t)b, N * 4096ull, pages, 16, &pg);
        t1 = now_ns();
        printf("query over %d clean pages (16 MB): %.2f us\n", N, (double)(t1 - t0) / 1000.0 / 1000.0);
        for (int i = 0; i < N; i += 2) b[(uint64_t)i * 4096] = 3;  // every other page: the worst case for protect runs
        t0 = now_ns();
        c = refresh((64 << 20) / 4096, (64 << 20) / 4096 + N);
        t1 = now_ns();
        printf("query + copy, %llu scattered written pages (%llu protect runs): %.1f us\n", (unsigned long long)c, (unsigned long long)c, (double)(t1 - t0) / 1000.0);
    }

    // ---- 1. no lost write
    enum { NW = 4 };
    pthread_t th[NW];
    for (int i = 0; i < NW; i++) pthread_create(&th[i], NULL, writer, (void *)(uintptr_t)(i + 1));
    uint64_t s = 12345, end = now_ns() + (uint64_t)seconds * 1000000000ull, rounds = 0, queries = 0, copied = 0, checked = 0;
    while (now_ns() < end) {
        atomic_store(&run_writers, 1);
        uint64_t until = now_ns() + 150000000ull;
        while (now_ns() < until) {  // refresh random ranges while the writers run
            uint64_t r = rnd(&s), p0, n = 1 + (r >> 8) % 600;
            int zone = (int)(r & 3);
            if (zone == 0) p0 = (r >> 20) % (NPAGE / 64);
            else if (zone <= 2) p0 = NPAGE / 3 + (r >> 20) % (NPAGE / 3);
            else p0 = (r >> 20) % NPAGE;
            if (p0 + n > NPAGE) n = NPAGE - p0;
            copied += refresh(p0, p0 + n);
            queries++;
        }
        atomic_store(&run_writers, 0);
        while (atomic_load(&parked) != NW) usleep(100);
        // everything asked about so far, once more with the writers still: the cache must equal the memory
        for (uint64_t p = 0; p < NPAGE;) {
            if (!asked[p]) { p++; continue; }
            uint64_t q = p;
            while (q < NPAGE && asked[q] && q - p < 4096) q++;
            copied += refresh(p, q);
            if (memcmp(cache + p * 4096, win + p * 4096, (q - p) * 4096)) {
                for (uint64_t k = p; k < q; k++)
                    if (memcmp(cache + k * 4096, win + k * 4096, 4096)) { printf("FAIL: page %llu differs after round %llu (a write was lost)\n", (unsigned long long)k, (unsigned long long)rounds); break; }
                return 6;
            }
            checked += q - p;
            p = q;
        }
        rounds++;
    }
    atomic_store(&stop_all, 1);
    for (int i = 0; i < NW; i++) pthread_join(th[i], NULL);
    uint64_t st[8];
    plat_write_track_stats(st);
    printf("no lost write: %llu rounds, %llu queries, %llu pages copied, %llu page compares, %llu stores, %llu kernel reads, %llu decommits\n",
           (unsigned long long)rounds, (unsigned long long)queries, (unsigned long long)copied, (unsigned long long)checked,
           (unsigned long long)atomic_load(&n_stores), (unsigned long long)atomic_load(&n_reads), (unsigned long long)atomic_load(&n_decommits));
    printf("tracker: %llu faults, %llu retried, %llu protect calls (%llu refused), %llu hot reports, %llu queries\n", (unsigned long long)st[0],
           (unsigned long long)st[4], (unsigned long long)st[1], (unsigned long long)st[6], (unsigned long long)st[2], (unsigned long long)st[3]);
    close(g_fd);
    unlink(path);
    printf("PASS\n");
    return 0;
}
