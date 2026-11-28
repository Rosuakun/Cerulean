#pragma once
// host-test shim (Windows, MSVC runtime): the few pthread calls the tested files use
#include <windows.h>
#include <process.h>
#include <stdlib.h>
typedef SRWLOCK pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
static inline int pthread_mutex_lock(pthread_mutex_t *m) { AcquireSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { ReleaseSRWLockExclusive(m); return 0; }
typedef CONDITION_VARIABLE pthread_cond_t;
#define PTHREAD_COND_INITIALIZER CONDITION_VARIABLE_INIT
static inline int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); return 0; }
static inline int pthread_cond_signal(pthread_cond_t *c) { WakeConditionVariable(c); return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t *c) { WakeAllConditionVariable(c); return 0; }
typedef HANDLE pthread_t;
typedef struct { void *(*fn)(void *); void *arg; } shim_start_;
static unsigned __stdcall shim_tramp_(void *p) { shim_start_ s = *(shim_start_ *)p; free(p); s.fn(s.arg); return 0; }
static inline int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg) {
    shim_start_ *s = malloc(sizeof *s); s->fn = fn; s->arg = arg;
    *t = (HANDLE)_beginthreadex(NULL, 0, shim_tramp_, s, 0, NULL);
    return *t ? 0 : -1;
}
static inline int pthread_join(pthread_t t, void **r) { WaitForSingleObject(t, INFINITE); CloseHandle(t); return 0; }
static inline int pthread_detach(pthread_t t) { CloseHandle(t); return 0; }
