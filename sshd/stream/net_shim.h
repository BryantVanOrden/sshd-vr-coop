/* net_shim.h - the few socket, clock and thread calls the compute layer needs, for POSIX (Linux, Android, macOS) and Winsock (Windows).
 * Header only, static functions. Sockets are UDP, IPv4, non-blocking. No game code, no JNI. */
#ifndef NET_SHIM_H
#define NET_SHIM_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
typedef SOCKET ns_sock;
#define NS_INVALID INVALID_SOCKET
typedef struct { HANDLE h; } ns_thread;
typedef CRITICAL_SECTION ns_mutex;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
typedef int ns_sock;
#define NS_INVALID (-1)
typedef struct { pthread_t t; } ns_thread;
typedef pthread_mutex_t ns_mutex;
#endif

static inline int ns_init(void) {
#ifdef _WIN32
    static int done;
    if (!done) { WSADATA d; if (WSAStartup(MAKEWORD(2, 2), &d) != 0) return -1; done = 1; }
#endif
    return 0;
}
static inline void ns_close(ns_sock s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}
#ifdef NS_CLOCK_SKEW
extern volatile uint64_t ns_skew_ms;   /* tests only: they move the millisecond clock ahead instead of waiting out a timeout */
/* ... and only as fast as the writers (compute_host.c / compute_client.c workers) come round: a disk that holds one must not be multiplied by the test */
extern volatile uint32_t ns_host_writers, ns_host_rounds, ns_client_writers, ns_client_rounds;
#define NS_WRITER(x) __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)
#define NS_WRITER_END(x) __atomic_sub_fetch(&(x), 1, __ATOMIC_SEQ_CST)
#else
#define NS_WRITER(x) ((void)0)
#define NS_WRITER_END(x) ((void)0)
#endif
static inline uint64_t ns_now_ms(void) {
#ifdef _WIN32
    uint64_t ms = (uint64_t)GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t ms = (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
#endif
#ifdef NS_CLOCK_SKEW
    ms += ns_skew_ms;
#endif
    return ms;
}
/* counter ticks at `f` a second to microseconds, whole seconds first: ticks * 1000000 in one step overflows int64 after 10.7 days of uptime at 10 MHz */
static inline uint64_t ns_ticks_us(uint64_t c, uint64_t f) { return c / f * 1000000u + c % f * 1000000u / f; }
static inline uint64_t ns_now_us(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return ns_ticks_us((uint64_t)c.QuadPart, (uint64_t)f.QuadPart);
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
#endif
}
static inline uint64_t ns_unix_s(void) {
#ifdef _WIN32
    FILETIME ft; ULARGE_INTEGER u;
    GetSystemTimeAsFileTime(&ft); u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    return (u.QuadPart - 116444736000000000ull) / 10000000ull;
#else
    return (uint64_t)time(NULL);
#endif
}
static inline void ns_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
#endif
}
/* A UDP socket bound to 0.0.0.0:port (0 = any free port), non-blocking. reuse: several sockets may listen on the port (presence). */
static inline ns_sock ns_udp(uint16_t port, int reuse) {
    ns_init();
    ns_sock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == NS_INVALID) return NS_INVALID;
    int one = 1, big = 4 << 20;   /* (a video frame arrives as a burst of ~100 datagrams: 4 MB holds a few frames while the worker thread is busy) */
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&big, sizeof big);   /* (and the sender's side of the same burst: see ns_send) */
    if (reuse) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#ifdef SO_REUSEPORT
        setsockopt(s, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof one);
#endif
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { ns_close(s); return NS_INVALID; }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    {   /* Windows reports ICMP "port unreachable" of a UDP send as a recv error: switch that off */
        DWORD bytes = 0; BOOL no = FALSE;
        WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, NULL, 0, &bytes, NULL, NULL);
    }
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    return s;
}
static inline uint16_t ns_port(ns_sock s) {
    struct sockaddr_in a; socklen_t l = sizeof a;
    memset(&a, 0, sizeof a);
    getsockname(s, (struct sockaddr *)&a, &l);
    return ntohs(a.sin_port);
}
/* Waits up to ms for data on s. 1 = readable. */
static inline int ns_wait(ns_sock s, int ms) {
    fd_set r;
    FD_ZERO(&r); FD_SET(s, &r);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    return select((int)s + 1, &r, NULL, NULL, &tv) > 0;
}
/* One datagram, or 0 when there is none, -1 on a hard error. */
static inline int ns_recv(ns_sock s, uint8_t *buf, size_t cap, struct sockaddr_in *from) {
    socklen_t l = sizeof *from;
    int n = (int)recvfrom(s, (char *)buf, (int)cap, 0, (struct sockaddr *)from, &l);
    if (n >= 0) return n == 0 ? 0 : n;
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : (WSAGetLastError() == WSAECONNRESET ? 0 : -1);
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNREFUSED ? 0 : -1;
#endif
}
/* One datagram. The socket is non-blocking: when its send buffer is full the datagram is NOT dropped at once (first real run PC -> Quest 3S: a third of
   all video packets failed to send on Windows, so nearly every frame arrived incomplete): wait for room, up to ~8 ms in all, then give up. */
static inline int ns_send(ns_sock s, const uint8_t *buf, int n, const struct sockaddr_in *to) {
    for (int tries = 0; tries < 5; tries++) {
        if ((int)sendto(s, (const char *)buf, n, 0, (const struct sockaddr *)to, sizeof *to) == n) return 0;
#ifdef _WIN32
        if (WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAENOBUFS) return -1;
#else
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOBUFS && errno != EINTR) return -1;
#endif
        fd_set w;
        FD_ZERO(&w); FD_SET(s, &w);
        struct timeval tv = { 0, 2000 };
        select((int)s + 1, NULL, &w, NULL, &tv);
    }
    return -1;
}
static inline struct sockaddr_in ns_addr(uint32_t ip_host_order, uint16_t port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip_host_order); a.sin_port = htons(port);
    return a;
}
static inline int ns_parse_ip(const char *text, uint32_t *ip_host_order) {
    struct in_addr a;
    if (inet_pton(AF_INET, text, &a) != 1) return -1;
    *ip_host_order = ntohl(a.s_addr);
    return 0;
}
static inline void ns_ip_text(const struct sockaddr_in *a, char *out, size_t cap) {
    char t[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, (void *)&a->sin_addr, t, sizeof t);
    snprintf(out, cap, "%s", t);
}
/* Each up IPv4 interface's directed broadcast address (host order), loopback and 0.0.0.0 left out. Returns how many. */
static inline int ns_broadcast_addrs(uint32_t *out, int max) {
    int n = 0;
#ifdef _WIN32
    ULONG len = 15000;
    IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)malloc(len);
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &len) == NO_ERROR) {
        for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET || n >= max) continue;
                uint32_t ip = ntohl(((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
                uint32_t mask = u->OnLinkPrefixLength >= 32 ? 0xffffffffu : ~(0xffffffffu >> u->OnLinkPrefixLength);
                out[n++] = ip | ~mask;
            }
        }
    }
    free(aa);
#else
    struct ifaddrs *ifa = NULL, *p;
    if (getifaddrs(&ifa) != 0) return 0;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || !p->ifa_netmask || p->ifa_addr->sa_family != AF_INET || n >= max) continue;
        if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        uint32_t mask = ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
        out[n++] = ip | ~mask;
    }
    freeifaddrs(ifa);
#endif
    return n;
}
static inline void ns_host_name(char *out, size_t cap) {
    out[0] = 0;
    ns_init();
    if (gethostname(out, (int)cap) != 0) snprintf(out, cap, "%s", "device");
    out[cap - 1] = 0;
}

/* ---- threads and mutexes ---------------------------------------------------------------------------------------------- */
#ifdef _WIN32
typedef struct { void *(*fn)(void *); void *arg; } ns_thread_start_t;
static inline DWORD WINAPI ns_thread_tramp(LPVOID p) {
    ns_thread_start_t s = *(ns_thread_start_t *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
static inline int ns_thread_create(ns_thread *t, void *(*fn)(void *), void *arg) {
    ns_thread_start_t *s = (ns_thread_start_t *)malloc(sizeof *s);
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    t->h = CreateThread(NULL, 0, ns_thread_tramp, s, 0, NULL);
    return t->h ? 0 : -1;
}
static inline void ns_thread_join(ns_thread *t) { if (t->h) { WaitForSingleObject(t->h, INFINITE); CloseHandle(t->h); t->h = NULL; } }
static inline void ns_mutex_init(ns_mutex *m) { InitializeCriticalSection(m); }
static inline void ns_mutex_lock(ns_mutex *m) { EnterCriticalSection(m); }
static inline int ns_mutex_trylock(ns_mutex *m) { return TryEnterCriticalSection(m) != 0; }
static inline void ns_mutex_unlock(ns_mutex *m) { LeaveCriticalSection(m); }
static inline void ns_mutex_destroy(ns_mutex *m) { DeleteCriticalSection(m); }
#else
static inline int ns_thread_create(ns_thread *t, void *(*fn)(void *), void *arg) { return pthread_create(&t->t, NULL, fn, arg); }
static inline void ns_thread_join(ns_thread *t) { pthread_join(t->t, NULL); }
static inline void ns_mutex_init(ns_mutex *m) { pthread_mutex_init(m, NULL); }
static inline void ns_mutex_lock(ns_mutex *m) { pthread_mutex_lock(m); }
static inline int ns_mutex_trylock(ns_mutex *m) { return pthread_mutex_trylock(m) == 0; }
static inline void ns_mutex_unlock(ns_mutex *m) { pthread_mutex_unlock(m); }
static inline void ns_mutex_destroy(ns_mutex *m) { pthread_mutex_destroy(m); }
#endif

#endif
