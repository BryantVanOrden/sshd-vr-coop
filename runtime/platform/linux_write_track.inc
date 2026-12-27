// Linux / Android: page write tracking for the guest window, and the guest memory calls that have to know about it.
// Included by linux.c (after plat_wt_lo / plat_wt_hi and the wt_lo / wt_hi names) and by sshd/tests/wt_test.c.
// ---- write tracking (plat_written_pages) by page protection
// Linux has no MEM_WRITE_WATCH. The kernel's own trackers are not there on the Quest 3 (5.10, arm64: no soft-dirty bits,
// userfaultfd without write-protect mode; checked), so the pages a user asked about are made read-only and the
// first write to each one faults: the SIGSEGV handler (crash_handler -> wt_fault) opens the page again and marks it written.
//  - state per 4K page of the guest window: 1 = clean (read-only), 0 = written or never asked about (read / write).
//  - a query (plat_written_pages) reports the pages that are not clean and makes them clean again: state first, then
//    mprotect. A write that lands in between does not fault, but the caller reads the memory after the query, so it is
//    in what the caller copies. The handler goes the other way round (mprotect, then state), without any lock: a state
//    of clean is never left on a writable page (the reverse, "written" on a read-only page, can happen and is harmless:
//    see wt_fault).
//  - pages written again and again (per-frame vertex data) would fault every frame: they go "hot" - left writable and
//    reported as written at every query - and are tried again after 32-255 queries.
//  - the kernel does not fault when it writes for us: read() into a read-only page stops short or fails with EFAULT.
//    Every host call that makes the kernel write guest memory goes between plat_guest_write_begin / _end (file reads:
//    runtime/services/fs.c; linux_compat.h wraps pread / read / fread for the rest): the pages are opened first and
//    stay out of tracking until the call is over. plat_commit, plat_decommit, plat_protect and plat_reset_guest do the same.
//  - never together with host-memory imports (VK_EXT_external_memory_host): the driver pins the pages, and a write
//    fault on a pinned page after an mprotect round trip copies it on kernels before 5.19 - the GPU would keep reading
//    the old page. The renderer asks for tracking only when imports are off (exec.c pt_init).
// LARECOMP_WRITE_TRACK=0 / 1: off / on (default: on for Android, off elsewhere - not tried on a desktop yet).
static _Atomic(_Atomic(uint8_t) *) wt_state;
static uint8_t *wt_heat, *wt_skip;  // (query side only, under wt_mu)
static pthread_mutex_t wt_mu = PTHREAD_MUTEX_INITIALIZER;
#define WT_PAGE 4096ull
#define WT_BUSY 32
static struct { uint64_t lo, hi; } wt_busy[WT_BUSY];  // page indices the kernel is writing now (wt_mu)
static int wt_nbusy;
static _Atomic uint64_t wt_faults, wt_retries;
// Counts every event after which a page that a query left clean may be reported again: a write fault, pages opened for
// the OS or by plat_commit / plat_decommit / plat_protect, a reset. While it stands still, a range whose last query
// reported nothing still has nothing to report (plat_write_gen: the renderer skips those queries).
static _Atomic uint64_t wt_gen = 1;
uint64_t plat_write_gen(void) { return atomic_load_explicit(&wt_gen, memory_order_acquire); }
static uint64_t wt_protects, wt_hot_reports, wt_queries, wt_protect_fails, wt_kernel_opens;

static void crash_handler(int sig, siginfo_t *si, void *ctx);

// The fault handler's part (any thread, async-signal-safe: one syscall and atomics). True: a tracked page, now writable.
static bool wt_fault(uint64_t fa) {
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_acquire);
    fa &= 0x00FFFFFFFFFFFFFFull;  // (arm64: the tag byte)
    if (!state || fa < wt_lo || fa >= wt_hi) return false;
    uint64_t p = (fa - wt_lo) / WT_PAGE;
    static _Atomic uint64_t last_fa;
    static _Atomic int repeats;
    if (atomic_load_explicit(&state[p], memory_order_acquire)) {
        int en = errno;
        mprotect((void *)(uintptr_t)(fa & ~(WT_PAGE - 1)), WT_PAGE, PROT_READ | PROT_WRITE);
        errno = en;
        atomic_store_explicit(&state[p], 0, memory_order_release);
        atomic_fetch_add_explicit(&wt_gen, 1, memory_order_release);
        atomic_fetch_add_explicit(&wt_faults, 1, memory_order_relaxed);
        atomic_store_explicit(&repeats, 0, memory_order_relaxed);
        return true;
    }
    // Not clean, and still it faulted. Two ways, both seen by sshd/tests/wt_test.c on the Quest 3:
    //  - another thread faulted on the same page and opened it between our fault and now: the write just runs again;
    //  - a handler that saw "clean" before a query's turn opened the page between that query's state store and its
    //    mprotect: the page ended up read-only with the state "written". That state is safe (the next query reports
    //    the page), but the writer would fault here forever: so open it. State stays "written".
    // Anything else (a jump into guest data: not a write) faults over and over and is handed on after a few tries.
    if (atomic_exchange_explicit(&last_fa, fa, memory_order_relaxed) != fa) atomic_store_explicit(&repeats, 0, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&repeats, 1, memory_order_relaxed) > 64) return false;
    int en = errno;
    mprotect((void *)(uintptr_t)(fa & ~(WT_PAGE - 1)), WT_PAGE, PROT_READ | PROT_WRITE);
    errno = en;
    // (and the state after the mprotect, as above: a query may have taken its turn since we looked - "clean" must
    // never stay on a page this handler has just opened)
    atomic_store_explicit(&state[p], 0, memory_order_release);
    atomic_fetch_add_explicit(&wt_gen, 1, memory_order_release);
    atomic_fetch_add_explicit(&wt_retries, 1, memory_order_relaxed);
    return true;
}

static bool wt_init(void) {
    static int on = -1;  // (wt_mu)
    if (on >= 0) return on;
    on = 0;
    const char *e = getenv("LARECOMP_WRITE_TRACK");
#if defined(__ANDROID__)
    bool want = !e || atoi(e) != 0;
#else
    bool want = e && atoi(e) != 0;
#endif
    if (!want || !wt_lo || sysconf(_SC_PAGESIZE) != (long)WT_PAGE) return false;
    uint64_t n = (wt_hi - wt_lo) / WT_PAGE;
    uint8_t *m = mmap(NULL, n * 3, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return false;
    struct sigaction cur;  // the handler must be there before the first page is protected (it is, once a guest thread runs)
    if (sigaction(SIGSEGV, NULL, &cur) || !(cur.sa_flags & SA_SIGINFO) || cur.sa_sigaction != crash_handler) {
        struct sigaction sa = {0};
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        if (sigaction(SIGSEGV, &sa, NULL)) { munmap(m, n * 3); return false; }
    }
    wt_heat = m + n, wt_skip = m + 2 * n;
    atomic_store_explicit(&wt_state, (_Atomic(uint8_t) *)m, memory_order_release);
    fprintf(stderr, "[plat] page write tracking by mprotect: window %llx-%llx (LARECOMP_WRITE_TRACK=0 turns it off)\n",
            (unsigned long long)wt_lo, (unsigned long long)wt_hi);
    return on = 1;
}

// Pages [p0, p1) writable again and marked written (wt_mu held). mprotect before the state, as in the handler.
static void wt_open(uint64_t p0, uint64_t p1) {
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_relaxed);
    atomic_fetch_add_explicit(&wt_gen, 1, memory_order_release);
    if (!state) return;
    for (uint64_t p = p0; p < p1;) {
        if (!atomic_load_explicit(&state[p], memory_order_relaxed)) { p++; continue; }
        uint64_t q = p + 1;
        while (q < p1 && atomic_load_explicit(&state[q], memory_order_relaxed)) q++;
        mprotect((void *)(uintptr_t)(wt_lo + p * WT_PAGE), (q - p) * WT_PAGE, PROT_READ | PROT_WRITE);
        for (uint64_t k = p; k < q; k++) atomic_store_explicit(&state[k], 0, memory_order_release);
        p = q;
    }
}

// [addr, addr + size) clipped to the window, as page indices. False: nothing of it is guest memory.
static bool wt_span(uint64_t addr, uint64_t size, uint64_t *p0, uint64_t *p1) {
    addr &= 0x00FFFFFFFFFFFFFFull;
    if (!wt_lo || !size || addr >= wt_hi || addr + size <= wt_lo) return false;
    uint64_t a = addr < wt_lo ? wt_lo : addr, b = addr + size > wt_hi ? wt_hi : addr + size;
    *p0 = (a - wt_lo) / WT_PAGE;
    *p1 = (b - wt_lo + WT_PAGE - 1) / WT_PAGE;
    return true;
}

static void wt_touch(uint64_t addr, uint64_t size) {
    uint64_t p0, p1;
    if (!atomic_load_explicit(&wt_state, memory_order_acquire) || !wt_span(addr, size, &p0, &p1)) return;
    pthread_mutex_lock(&wt_mu);
    wt_open(p0, p1);
    pthread_mutex_unlock(&wt_mu);
}

void plat_guest_write_begin(uint64_t addr, uint64_t size) {
    uint64_t p0, p1;
    if (!wt_span(addr, size, &p0, &p1)) return;
    pthread_mutex_lock(&wt_mu);
    while (wt_nbusy == WT_BUSY) {  // (more concurrent kernel writers than slots: wait for one to finish)
        pthread_mutex_unlock(&wt_mu);
        sched_yield();
        pthread_mutex_lock(&wt_mu);
    }
    wt_busy[wt_nbusy].lo = p0, wt_busy[wt_nbusy++].hi = p1;
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_relaxed);
    for (uint64_t p = p0; state && p < p1; p++) wt_kernel_opens += atomic_load_explicit(&state[p], memory_order_relaxed);  // (the log: read-only pages a file read would have hit)
    wt_open(p0, p1);
    pthread_mutex_unlock(&wt_mu);
}

void plat_guest_write_end(uint64_t addr, uint64_t size) {
    uint64_t p0, p1;
    if (!wt_span(addr, size, &p0, &p1)) return;
    pthread_mutex_lock(&wt_mu);
    for (int i = 0; i < wt_nbusy; i++)
        if (wt_busy[i].lo == p0 && wt_busy[i].hi == p1) { wt_busy[i] = wt_busy[--wt_nbusy]; break; }
    pthread_mutex_unlock(&wt_mu);
}

void plat_write_track_stats(uint64_t out[8]) {
    out[6] = wt_protect_fails, out[7] = wt_kernel_opens;
    out[0] = atomic_load_explicit(&wt_faults, memory_order_relaxed);
    out[1] = wt_protects, out[2] = wt_hot_reports, out[3] = wt_queries;
    out[4] = atomic_load_explicit(&wt_retries, memory_order_relaxed);
    out[5] = atomic_load_explicit(&wt_state, memory_order_relaxed) != NULL;
}

#define WT_HEAT_WRITE 4   // a page found written: heat up by this, found clean: down by 1
#define WT_HEAT_HOT 12    // hot from here: written in more than one query out of four
#define WT_HEAT_MAX 60

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (max <= 0 || !size || (addr & (WT_PAGE - 1)) || addr < wt_lo || addr + size > wt_hi) return -1;
    pthread_mutex_lock(&wt_mu);
    if (!wt_init()) { pthread_mutex_unlock(&wt_mu); return -1; }
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_relaxed);
    *page = WT_PAGE;
    uint64_t p0 = (addr - wt_lo) / WT_PAGE, p1 = (addr + size - wt_lo + WT_PAGE - 1) / WT_PAGE;
    uint64_t run = ~0ull, n = 0;
    wt_queries++;
    for (uint64_t p = p0; p <= p1; p++) {
        bool protect = false;
        if (p < p1) {
            if (!(p & 7) && p + 8 <= p1 && run == ~0ull) {  // eight clean, cold pages at once (static geometry)
                uint64_t s8, h8;
                memcpy(&s8, &state[p], 8);
                memcpy(&h8, &wt_heat[p], 8);
                if (s8 == 0x0101010101010101ull && !h8) { p += 7; continue; }
            }
            if (atomic_load_explicit(&state[p], memory_order_acquire)) {
                if (wt_heat[p]) wt_heat[p]--;
            } else {
                if (n < (uint64_t)max) pages[n] = wt_lo + p * WT_PAGE;
                n++;
                bool busy = false;
                for (int i = 0; i < wt_nbusy && !busy; i++) busy = p >= wt_busy[i].lo && p < wt_busy[i].hi;
                if (busy) {
                } else if (wt_skip[p] > 1) {  // hot: stays writable
                    wt_skip[p]--;
                    wt_hot_reports++;
                } else if (wt_skip[p] == 1) {  // hot long enough: watched again
                    wt_skip[p] = 0;
                    protect = true;
                } else {
                    uint8_t h = wt_heat[p] + WT_HEAT_WRITE > WT_HEAT_MAX ? WT_HEAT_MAX : (uint8_t)(wt_heat[p] + WT_HEAT_WRITE);
                    wt_heat[p] = h;
                    if (h >= WT_HEAT_HOT) wt_skip[p] = h >= 40 ? 255 : h >= 28 ? 128 : h >= 20 ? 64 : 32;
                    else protect = true;
                }
            }
        }
        if (protect) {
            atomic_store_explicit(&state[p], 1, memory_order_release);
            if (run == ~0ull) run = p;
        } else if (run != ~0ull) {
            if (mprotect((void *)(uintptr_t)(wt_lo + run * WT_PAGE), (p - run) * WT_PAGE, PROT_READ)) {
                // (refused - the process's mapping count is at its limit: still writable, so not clean; reported again next time)
                for (uint64_t k = run; k < p; k++) atomic_store_explicit(&state[k], 0, memory_order_release);
                wt_protect_fails++;
            }
            wt_protects++;
            run = ~0ull;
        }
    }
    pthread_mutex_unlock(&wt_mu);
    return n > (uint64_t)max ? max : (int)n;
}

// Fresh zero pages over the whole window (the old ones are released at once). The new mapping is read / write
// everywhere: write tracking starts over.
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    pthread_mutex_lock(&wt_mu);
    bool ok = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                   -1, 0) == (void *)(uintptr_t)lo;
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_relaxed);
    if (state) madvise(state, (wt_hi - wt_lo) / WT_PAGE * 3, MADV_DONTNEED);  // (state, heat, skip: all zero again)
    atomic_fetch_add_explicit(&wt_gen, 1, memory_order_release);
    pthread_mutex_unlock(&wt_mu);
    return ok;
}

// (the whole window is backed from the start; what is asked here is "the OS is about to write this": out of write tracking)
void plat_commit(uint64_t addr, uint64_t size) { wt_touch(addr, size); }

void plat_decommit(uint64_t addr, uint64_t size) {
    uint64_t a = (addr + 0xFFF) & ~0xFFFull, e = (addr + size) & ~0xFFFull;  // (whole pages inside the range only)
    if (e <= a) return;
    // The pages change without a fault: marked written AFTER they changed, and no query in between (wt_mu) - a query
    // between a mark and the change would take the mark and copy the old bytes.
    uint64_t p0, p1;
    pthread_mutex_lock(&wt_mu);
    madvise((void *)(uintptr_t)a, e - a, MADV_DONTNEED);  // (private anonymous memory: freed, reads as zero)
    if (wt_span(a, e - a, &p0, &p1)) wt_open(p0, p1);
    pthread_mutex_unlock(&wt_mu);
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    // The caller's protection replaces ours: these pages count as written from now on (state only - a later query
    // makes them read-only again, so a PROT_NONE debug watch and write tracking of the same page don't mix).
    uint64_t p0, p1;
    pthread_mutex_lock(&wt_mu);
    _Atomic(uint8_t) *state = atomic_load_explicit(&wt_state, memory_order_relaxed);
    int r = mprotect((void *)(uintptr_t)addr, size, p);
    atomic_fetch_add_explicit(&wt_gen, 1, memory_order_release);
    if (state && wt_span(addr, size, &p0, &p1))
        for (uint64_t k = p0; k < p1; k++) atomic_store_explicit(&state[k], 0, memory_order_release);
    pthread_mutex_unlock(&wt_mu);
    return r;
}
