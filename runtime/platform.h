// Host OS layer: everything the runtime needs that differs between macOS and Windows.
// Implementations: runtime/platform/macos.c, runtime/platform/windows.c (the Makefile picks one).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#ifdef _WIN32
#include "platform/win_compat.h"
#elif defined(__linux__)
#include "platform/linux_compat.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- guest address space
// Claim [lo, hi) for the guest at exactly that address, readable/writable (pages may be backed lazily).
// Android (rt.h RT_DYN_BASE): lo = 0 places the window wherever there is room (below 2^39, 4 GB aligned) and sets
// g_guest_lo, hi - lo being its size; a lo != 0 claims exactly that range, as elsewhere.
bool plat_reserve_guest(uint64_t lo, uint64_t hi);
// Make sure [addr, addr+size) inside the guest window is backed (before the OS itself writes there, e.g.
// file reads); a no-op where the whole window is backed from the start.
void plat_commit(uint64_t addr, uint64_t size);
// Give the backing of [addr, addr+size) inside the guest window back to the OS (the guest unmapped it): the pages read as zero
// if anything touches them again (Windows: committed again on the first access). The window stays claimed.
void plat_decommit(uint64_t addr, uint64_t size);
// In-place reboot: every page of [lo, hi) back to zero (and unbacked), the window still claimed.
bool plat_reset_guest(uint64_t lo, uint64_t hi);
// Pages of [addr, addr+size) in the guest window the CPU wrote since the last call over them (write tracking: Windows
// MEM_WRITE_WATCH), their addresses into pages[] (at most max), and the tracking reset for the range. Returns the
// count (max: maybe more), or -1 where there is no tracking (macOS; Linux / Android: by page protection, see
// platform/linux.c - the first query over a page starts watching it). Page size: *page.
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page);
// Linux / Android track writes by page protection (platform/linux.c), and the kernel does not fault on its own writes:
// any host call that makes the OS write into guest memory (a file read straight into a guest buffer) goes between
// these two, so the pages are writable and count as written. No-ops where tracking needs no help (Windows, macOS).
// (linux_compat.h already wraps pread / read / fread this way for C files that include this header.)
#if defined(__linux__)
void plat_guest_write_begin(uint64_t addr, uint64_t size);
void plat_guest_write_end(uint64_t addr, uint64_t size);
// faults taken, protect calls, hot page reports, queries, fault retries, tracking on, refused protects, read-only pages opened for OS writes
void plat_write_track_stats(uint64_t out[8]);
// Changes whenever a page a query left clean may be reported again. While it is the same as at a query that reported
// no page for a range, that range has nothing to report: the query can be skipped.
uint64_t plat_write_gen(void);
#else
static inline uint64_t plat_write_gen(void) { static uint64_t g; return ++g; }  // (never the same twice: always ask)
static inline void plat_guest_write_begin(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
static inline void plat_guest_write_end(uint64_t addr, uint64_t size) { (void)addr; (void)size; }
static inline void plat_write_track_stats(uint64_t out[8]) { for (int i = 0; i < 8; i++) out[i] = 0; }
#endif
enum { PLAT_PROT_NONE = 0, PLAT_PROT_READ = 1, PLAT_PROT_RW = 3 };
int plat_protect(uint64_t addr, uint64_t size, int prot);  // 0 on success
#define PLAT_PAGE 0x4000ull  // largest page size we deal with (macOS 16K; multiple of Windows' 4K)

// ---- time
uint64_t plat_now_ns(void);                // monotonic
void plat_sleep_until_ns(uint64_t t);      // precise wait for plat_now_ns() >= t
void plat_thread_realtime(uint64_t period_ns);  // periodic timing thread (vsync): don't coalesce its timers
#ifdef _WIN32
// One waiter per guest thread. Reset while holding the kernel lock, then unlock
// before waiting; signalers hold that same lock, so a wake cannot be lost.
void *plat_waiter_create(void);
void plat_waiter_destroy(void *waiter);
void plat_waiter_reset(void *waiter);
void plat_waiter_signal(void *waiter);
bool plat_waiter_wait(void *waiter, int64_t timeout_ns);
#endif

// ---- process
void plat_init(void);                                // first thing in main()
bool plat_exe_path(char *buf, size_t size);
void plat_exec(char *const argv[]);  // replace the process (NULL = same command line); returns only on failure
#if defined(_WIN32) || defined(__linux__)
void plat_terminate(void);  // end the process now, skipping DLL teardown (exit status 0)
#endif

// Child processes (seed generator, game-file extraction). stdout + stderr go to log_path (NULL = /dev/null).
typedef intptr_t PlatProc;  // 0 = failed to start
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log);
int plat_proc_wait(PlatProc p, bool block);  // exit code, or -1 while still running (block = false)
void plat_proc_kill(PlatProc p);             // end it and what it started (then it's gone: no wait)
bool plat_remove_tree(const char *dir);      // rm -rf
#ifdef _WIN32
#define PLAT_EXE_SUFFIX ".exe"
#define PLAT_VENV_PYTHON "venv/Scripts/python.exe"  // relative to the venv's parent
#else
#define PLAT_EXE_SUFFIX ""
#define PLAT_VENV_PYTHON "venv/bin/python"
#endif

// ---- diagnostics
// Name of the host function containing pc (guest functions are f_<addr>), NULL if unknown.
const char *plat_symbol(uint64_t pc, uint64_t *offset);
void plat_print_backtrace(void);
// The host stack of another thread, printed by that thread (a signal; Linux / Android only, a no-op elsewhere): the
// freeze watchdog uses it for guest threads that run without waiting.
void plat_backtrace_thread(pthread_t thread);
void plat_fatal_notice(void);  // a fatal error is about to end the process: tell the user (Windows release: message box)
void plat_crash_handler_install(void);  // per thread where the OS needs it (alternate signal stack)
// Called by the crash handler (runtime/dispatch.c): true = fault handled (watchpoint), resume.
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc);
void rt_fault_report(const char *what, uint64_t fault_addr, uint64_t host_pc, uint64_t host_lr) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
