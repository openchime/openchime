/* The one clock -- see clock.h. The real clocks are the platform's
 * (clock.<platform>.c): on POSIX clock_gettime, on Windows GetTickCount64 and
 * the system time. */
#include "ocs/clock.h"
#include "ocs/clock.priv.h"

/* What is held: nothing, both clocks (ocs_clock_hold), or the wall clock alone
 * (ocs_clock_hold_wall). */
enum { HELD_NONE, HELD_BOTH, HELD_WALL };
static int      g_held;
static uint64_t g_mono_ms, g_wall_ms;

int ocs_clock_held(void) { return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE); }

uint64_t ocs_clock_mono_ms(void) {
    return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == HELD_BOTH ? __atomic_load_n(&g_mono_ms, __ATOMIC_ACQUIRE)
                                                                : ocs_clock_real_mono_ms();
}

uint64_t ocs_clock_wall_ms(void) {
    return ocs_clock_held() ? __atomic_load_n(&g_wall_ms, __ATOMIC_ACQUIRE) : ocs_clock_real_wall_ms();
}

time_t ocs_clock_wall_s(void) { return (time_t)(ocs_clock_wall_ms() / 1000u); }

void ocs_clock_hold(uint64_t mono_ms, uint64_t wall_ms) {
    __atomic_store_n(&g_mono_ms, mono_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held, HELD_BOTH, __ATOMIC_RELEASE);
}

void ocs_clock_hold_wall(uint64_t wall_ms) {
    __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held, HELD_WALL, __ATOMIC_RELEASE);
}

#if !defined(_WIN32) && (defined(OC_HARNESS) || defined(OC_TEST_SEAMS))
static void waiters_harness_wake(void);
#endif

void ocs_clock_advance(uint64_t ms) {
    if (__atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == HELD_BOTH) __atomic_add_fetch(&g_mono_ms, ms, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_wall_ms, ms, __ATOMIC_ACQ_REL);
#if !defined(_WIN32) && (defined(OC_HARNESS) || defined(OC_TEST_SEAMS))
    waiters_harness_wake();
#endif
}

void ocs_clock_set_wall(uint64_t wall_ms) { __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE); }

void ocs_clock_release(void) { __atomic_store_n(&g_held, HELD_NONE, __ATOMIC_RELEASE); }

#if !defined(_WIN32)
#include <errno.h>
#include <stdlib.h>
#include <time.h>

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds: every wait on the held monotonic clock is on a
 * list, so an advance wakes each. A waiter is on it from before it reads the
 * clock until after it last looks, and an advance moves the clock before it
 * reads the list, so no advance falls between a look and the wait it decides
 * on. An advance takes each waiter's mutex to signal under it, never under the
 * list's lock; a waiter leaves the list only with its own mutex let go and once
 * no advance is signalling it, so neither waits on the other.
 *
 * Settling (ocs_clock_settle_harness): an advance then returns only once every
 * thread it woke is waiting again -- having looked, and done what was due -- or
 * has ended. A thread is known by a record of its own, made at its first wait
 * and dropped when it ends. */
typedef struct thread_harness {
    int                    in_wait;   /* inside ocs_clock_wait_until */
    uint64_t               epoch;     /* the advance it last began waiting after */
    int                    woken;     /* an advance woke it and waits for it to settle */
    int                    exempt;    /* never waited for (ocs_clock_settle_exempt_harness) */
    void                 (*begin)(void), (*end)(void);   /* an exempt one's work, counted */
    int                    owed;      /* begun and not ended */
    struct thread_harness *next;
} thread_harness;

typedef struct waiter_harness {
    pthread_cond_t        *cv;
    pthread_mutex_t       *mu;
    thread_harness        *th;
    int                    busy;     /* advances signalling it now */
    uint64_t               due;      /* what it waits for */
    struct waiter_harness *next;
} waiter_harness;

static pthread_mutex_t  g_wmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_wcv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t  g_advance_mu = PTHREAD_MUTEX_INITIALIZER;   /* one advance at a time */
static waiter_harness  *g_waiters;
static thread_harness  *g_threads;
static uint64_t         g_epoch;
static int              g_settle;
static pthread_key_t    g_thread_key;
static pthread_once_t   g_thread_once = PTHREAD_ONCE_INIT;

static void thread_harness_end(void *v) {
    thread_harness *t = v;
    pthread_mutex_lock(&g_wmu);
    for (thread_harness **pp = &g_threads; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
    if (t->owed) t->end();
    pthread_cond_broadcast(&g_wcv);
    pthread_mutex_unlock(&g_wmu);
    free(t);
}

static void thread_harness_key(void) { pthread_key_create(&g_thread_key, thread_harness_end); }

/* This thread's record, made on its first wait; NULL when none can be made. */
static thread_harness *thread_harness_self(void) {
    pthread_once(&g_thread_once, thread_harness_key);
    thread_harness *t = pthread_getspecific(g_thread_key);
    if (t) return t;
    t = calloc(1, sizeof *t);
    if (!t) return NULL;
    pthread_mutex_lock(&g_wmu);
    t->next = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_wmu);
    pthread_setspecific(g_thread_key, t);
    return t;
}

void ocs_clock_settle_harness(int on) { __atomic_store_n(&g_settle, on ? 1 : 0, __ATOMIC_RELEASE); }

/* An exempt thread's work begun, or ended. Under the list's lock. */
static void owe(thread_harness *t, int on) {
    if (!t->begin || t->owed == on) return;
    t->owed = on;
    if (on) t->begin(); else t->end();
}

void ocs_clock_settle_exempt_harness(void (*begin)(void), void (*end)(void)) {
    thread_harness *t = thread_harness_self();
    if (!t) return;
    pthread_mutex_lock(&g_wmu);
    t->exempt = 1;
    t->begin = begin; t->end = end;
    t->owed = begin != NULL;             /* its first step, counted by who started it */
    pthread_cond_broadcast(&g_wcv);
    pthread_mutex_unlock(&g_wmu);
}

static void waiter_harness_add(waiter_harness *w) {
    pthread_mutex_lock(&g_wmu);
    w->busy = 0;
    w->next = g_waiters;
    g_waiters = w;
    if (w->th) {
        w->th->in_wait = 1; w->th->epoch = g_epoch;
        if (ocs_clock_mono_ms() < w->due) owe(w->th, 0);     /* what came due is done */
    }
    pthread_cond_broadcast(&g_wcv);      /* a thread an advance woke is waiting again */
    pthread_mutex_unlock(&g_wmu);
}

/* Called with the waiter's mutex held; returns with it held again. */
static void waiter_harness_remove(waiter_harness *w) {
    pthread_mutex_unlock(w->mu);
    pthread_mutex_lock(&g_wmu);
    while (w->busy) pthread_cond_wait(&g_wcv, &g_wmu);
    for (waiter_harness **pp = &g_waiters; *pp; pp = &(*pp)->next)
        if (*pp == w) { *pp = w->next; break; }
    if (w->th) {
        w->th->in_wait = 0;
        if (ocs_clock_mono_ms() >= w->due) owe(w->th, 1);
    }
    pthread_mutex_unlock(&g_wmu);
    pthread_mutex_lock(w->mu);
}

/* Whether a thread an advance woke has not yet settled: waiting again since. */
static int unsettled(void) {
    for (thread_harness *t = g_threads; t; t = t->next)
        if (t->woken && !t->exempt && !(t->in_wait && t->epoch == g_epoch)) return 1;
    return 0;
}

static void waiters_harness_wake(void) {
    enum { MAX = 256 };
    waiter_harness *each[MAX];
    int n = 0;
    pthread_mutex_lock(&g_advance_mu);
    pthread_mutex_lock(&g_wmu);
    g_epoch++;
    for (waiter_harness *w = g_waiters; w && n < MAX; w = w->next) {
        w->busy++;
        each[n++] = w;
        if (w->th) {
            w->th->woken = 1;
            if (ocs_clock_mono_ms() >= w->due) owe(w->th, 1);    /* counted before the advance returns */
        }
    }
    pthread_mutex_unlock(&g_wmu);
    for (int i = 0; i < n; i++) {
        pthread_mutex_lock(each[i]->mu);
        pthread_cond_broadcast(each[i]->cv);
        pthread_mutex_unlock(each[i]->mu);
    }
    pthread_mutex_lock(&g_wmu);
    for (int i = 0; i < n; i++) each[i]->busy--;
    pthread_cond_broadcast(&g_wcv);
    if (__atomic_load_n(&g_settle, __ATOMIC_ACQUIRE))
        while (unsettled()) pthread_cond_wait(&g_wcv, &g_wmu);
    for (thread_harness *t = g_threads; t; t = t->next) t->woken = 0;
    pthread_mutex_unlock(&g_wmu);
    pthread_mutex_unlock(&g_advance_mu);
}
#endif

int ocs_clock_wait_until(pthread_cond_t *cv, pthread_mutex_t *mu, clockid_t cv_clock, uint64_t due_mono_ms) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (__atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == HELD_BOTH) {
        waiter_harness me = { cv, mu, thread_harness_self(), 0, due_mono_ms, NULL };
        waiter_harness_add(&me);
        int rc = 0;
        if (ocs_clock_mono_ms() >= due_mono_ms) rc = ETIMEDOUT;
        else pthread_cond_wait(cv, mu);     /* a signal, or an advance: either way the caller looks again */
        if (!rc && ocs_clock_mono_ms() >= due_mono_ms) rc = ETIMEDOUT;
        waiter_harness_remove(&me);
        return rc;
    }
#endif
    if (due_mono_ms == UINT64_MAX) return pthread_cond_wait(cv, mu);
    uint64_t now = ocs_clock_mono_ms();
    if (now >= due_mono_ms) return ETIMEDOUT;
    struct timespec ts;
    ocs_clock_deadline(&ts, cv_clock, due_mono_ms - now);
    int rc = pthread_cond_timedwait(cv, mu, &ts);
    return rc == ETIMEDOUT || ocs_clock_mono_ms() >= due_mono_ms ? ETIMEDOUT : 0;
}

void ocs_clock_sleep_ms(uint64_t ms) {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t  cv = PTHREAD_COND_INITIALIZER;
    uint64_t due = ocs_clock_mono_ms() + ms;
    pthread_mutex_lock(&mu);
    while (ocs_clock_wait_until(&cv, &mu, CLOCK_REALTIME, due) != ETIMEDOUT) {}
    pthread_mutex_unlock(&mu);
}
#endif
