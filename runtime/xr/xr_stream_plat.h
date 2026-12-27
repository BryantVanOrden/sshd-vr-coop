// sshd-quest compute streaming, host side: the few Win32 names xr_stream_win.c uses (critical section, thread handle, computer name), as POSIX for the Android
// build of the same file (SSHD_STREAM_HOST, flat flavor). Header only; Windows includes nothing from here.
#pragma once
#ifdef __ANDROID__
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void *HANDLE;
typedef unsigned long DWORD;
typedef struct { pthread_mutex_t m; } CRITICAL_SECTION;   // (recursive, as Win32's)
static inline void InitializeCriticalSection(CRITICAL_SECTION *c) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&c->m, &a);
    pthread_mutexattr_destroy(&a);
}
static inline void EnterCriticalSection(CRITICAL_SECTION *c) { pthread_mutex_lock(&c->m); }
static inline void LeaveCriticalSection(CRITICAL_SECTION *c) { pthread_mutex_unlock(&c->m); }
#define _stricmp strcasecmp
#define CreateDirectoryA(p, sa) mkdir((p), 0777)
#endif
