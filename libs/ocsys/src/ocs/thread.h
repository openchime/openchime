/*
 * Thread/mutex/condvar shim (ARCH-81). The client core owns a network thread and
 * two mutex+condvar queues, written against pthreads. This is the one seam that
 * needs a real abstraction to build on Windows (sockets are already shimmed in
 * libs/ocnet/src/ocn/sock.h; DNS and RNG are backend swaps). POSIX passes straight through
 * to pthreads; Windows maps to CRITICAL_SECTION + CONDITION_VARIABLE + a thread
 * handle. The daemon is untouched — it keeps using pthreads directly.
 *
 * The thread entry keeps the pthread signature (void *(*)(void *)) so callers
 * are identical on both platforms; Windows trampolines through _beginthreadex.
 */

#ifndef OCS_THREAD_H
#define OCS_THREAD_H

typedef void *(*ocs_thread_fn)(void *);

#ifndef _WIN32
/* ---- POSIX ---- */
#include <pthread.h>

typedef pthread_mutex_t ocs_mutex;
typedef pthread_cond_t  ocs_cond;
typedef pthread_t       ocs_thread;

static inline void ocs_mutex_init(ocs_mutex *m)    { pthread_mutex_init(m, NULL); }
static inline void ocs_mutex_destroy(ocs_mutex *m) { pthread_mutex_destroy(m); }
static inline void ocs_mutex_lock(ocs_mutex *m)    { pthread_mutex_lock(m); }
static inline void ocs_mutex_unlock(ocs_mutex *m)  { pthread_mutex_unlock(m); }

static inline void ocs_cond_init(ocs_cond *c)      { pthread_cond_init(c, NULL); }
static inline void ocs_cond_destroy(ocs_cond *c)   { pthread_cond_destroy(c); }
static inline void ocs_cond_wait(ocs_cond *c, ocs_mutex *m) { pthread_cond_wait(c, m); }
static inline void ocs_cond_signal(ocs_cond *c)    { pthread_cond_signal(c); }

static inline int  ocs_thread_create(ocs_thread *t, ocs_thread_fn fn, void *arg) {
    return pthread_create(t, NULL, fn, arg);
}
static inline void ocs_thread_join(ocs_thread t)   { pthread_join(t, NULL); }
/* Nobody will join it: it ends on its own. */
static inline void ocs_thread_detach(ocs_thread t) { pthread_detach(t); }

/* Something done once, whichever thread comes to it first. */
typedef pthread_once_t ocs_once;
#define OCS_ONCE_INIT PTHREAD_ONCE_INIT
static inline void ocs_once_run(ocs_once *o, void (*fn)(void)) { pthread_once(o, fn); }

#else
/* ---- Windows ---- */
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#include <stdlib.h>
#include <stdint.h>

typedef CRITICAL_SECTION   ocs_mutex;
typedef CONDITION_VARIABLE ocs_cond;
typedef HANDLE             ocs_thread;

static inline void ocs_mutex_init(ocs_mutex *m)    { InitializeCriticalSection(m); }
static inline void ocs_mutex_destroy(ocs_mutex *m) { DeleteCriticalSection(m); }
static inline void ocs_mutex_lock(ocs_mutex *m)    { EnterCriticalSection(m); }
static inline void ocs_mutex_unlock(ocs_mutex *m)  { LeaveCriticalSection(m); }

static inline void ocs_cond_init(ocs_cond *c)      { InitializeConditionVariable(c); }
static inline void ocs_cond_destroy(ocs_cond *c)   { (void)c; /* no destroy on Win32 */ }
static inline void ocs_cond_wait(ocs_cond *c, ocs_mutex *m) {
    SleepConditionVariableCS(c, m, INFINITE);
}
static inline void ocs_cond_signal(ocs_cond *c)    { WakeConditionVariable(c); }

/* Trampoline: _beginthreadex wants unsigned __stdcall(void*); we carry the
 * pthread-shaped fn+arg through and discard the void* return. */
struct ocs__thunk { ocs_thread_fn fn; void *arg; };
static unsigned __stdcall ocs__thread_entry(void *p) {
    struct ocs__thunk t = *(struct ocs__thunk *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}
static inline int ocs_thread_create(ocs_thread *t, ocs_thread_fn fn, void *arg) {
    struct ocs__thunk *th = (struct ocs__thunk *)malloc(sizeof *th);
    if (!th) return -1;
    th->fn = fn; th->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, ocs__thread_entry, th, 0, NULL);
    if (!h) { free(th); return -1; }
    *t = (HANDLE)h;
    return 0;
}
static inline void ocs_thread_join(ocs_thread t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static inline void ocs_thread_detach(ocs_thread t) { CloseHandle(t); }

/* Something done once, whichever thread comes to it first. */
typedef INIT_ONCE ocs_once;
#define OCS_ONCE_INIT INIT_ONCE_STATIC_INIT
static BOOL CALLBACK ocs__once_entry(PINIT_ONCE o, PVOID p, PVOID *ctx) {
    (void)o; (void)ctx;
    (*(void (**)(void))p)();
    return TRUE;
}
static inline void ocs_once_run(ocs_once *o, void (*fn)(void)) {
    InitOnceExecuteOnce(o, ocs__once_entry, &fn, NULL);
}

#endif /* _WIN32 */

#endif /* OCS_THREAD_H */
