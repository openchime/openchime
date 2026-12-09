/* The one clock (docs/details/TESTING.md §2.3, ARCH-48). Every read of the
 * time in the daemon, the libraries and the clients goes through here, so a test can take
 * the clock and move it: a timer, a backoff, an expiry or an age is then
 * checked by advancing the clock past it, not by waiting for it.
 *
 *   ocs_clock_mono_ms()  the monotonic clock, in ms: ages, timers, deadlines the
 *                       code checks itself. Never goes back.
 *   ocs_clock_wall_ms()  the wall clock, in ms since 1970: timestamps written,
 *                       sent or compared with another machine's.
 *   ocs_clock_wall_s()   the same in whole seconds, for what took time(NULL).
 *
 * Held (ocs_clock_hold), both read what the test set and move only when it
 * says: ocs_clock_advance moves both together, ocs_clock_set_wall the wall
 * clock alone (a clock stepped by NTP, say). ocs_clock_release gives back the
 * real ones. Reads and moves are atomic, so any thread may read while a test
 * moves it; the two clocks are not read as one pair.
 *
 * Two kinds of time do not come from the held clock:
 *   - ocs_clock_real_ns(), how long work really took (a render's real-time
 *     factor, a transcode's duration in the log): held, it would read zero;
 *     ocs_clock_real_ts() is the same reading as a timespec;
 *   - ocs_clock_cpu_ns(), the CPU time the calling thread has used;
 *   - the sign-in probe's bound (oca_net_probe_ex) and the app's HTTPS
 *     fetch's (oca_https_get, the .well-known document's), waits on a socket
 *     inside one blocking call, which nothing could advance a held clock past;
 *   - a capture device's waits on Windows (libs/ocav/src/ocv/capture.win32.c,
 *     capture.c), on the device in real time, and the time since the last
 *     input (platform.win32.c), on the system's own tick;
 *   - an SDL event's timestamp (libs/ocgui/src/ocg/platform.web.c), which
 *     is on SDL's own timeline, SDL_GetTicksNS, as SDL's events are;
 *   - ocs_clock_deadline(), the absolute deadline a pthread_cond_timedwait
 *     takes, `in_ms` from now on the real clock the condition variable was
 *     made with: the kernel waits in real time by its nature.
 *
 * A wait for a time on the monotonic clock is ocs_clock_wait_until: a
 * pthread_cond_timedwait on the real clock, but with the clock held, in the
 * harness and test builds, it ends only when the held clock reaches the time
 * or the condition is signalled, and ocs_clock_advance wakes it at once, so a
 * worker asleep until a held time wakes when a test moves the clock past it
 * (TESTING.md §2.3). A `due_mono_ms` of UINT64_MAX waits for a signal alone,
 * and is still woken by an advance. ocs_clock_sleep_ms is the same wait with
 * nothing to be signalled by. */
#ifndef OCS_CLOCK_H
#define OCS_CLOCK_H

#include <stdint.h>
#include <time.h>

uint64_t ocs_clock_mono_ms(void);
uint64_t ocs_clock_wall_ms(void);
time_t   ocs_clock_wall_s(void);
uint64_t ocs_clock_real_ns(void);
uint64_t ocs_clock_cpu_ns(void);
#ifndef _WIN32
void ocs_clock_real_ts(struct timespec *ts);
void ocs_clock_deadline(struct timespec *ts, clockid_t clock, uint64_t in_ms);
#endif
#if !defined(_WIN32)
#include <pthread.h>
/* With `mu` held, wait on `cv` -- made on `cv_clock` -- until it is signalled
 * or the monotonic clock reads `due_mono_ms`. 0 when signalled (or woken
 * early: the caller looks at its state again, as after any condition wait),
 * ETIMEDOUT once the time has come. `mu` is held again on return. */
int  ocs_clock_wait_until(pthread_cond_t *cv, pthread_mutex_t *mu, clockid_t cv_clock, uint64_t due_mono_ms);
/* Sleep `ms` on the monotonic clock: held, until a test moves it that far. */
void ocs_clock_sleep_ms(uint64_t ms);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness and test builds: on, each ocs_clock_advance returns only once
 * every thread it woke from ocs_clock_wait_until is waiting in it again (or has
 * ended), so what came due has been done when it returns. Off by default. */
void ocs_clock_settle_harness(int on);
/* This thread is never waited for: an advance that wakes it returns without
 * it, for a thread whose step may need the very loop that is advancing the
 * clock (the certificate worker, whose CA dials back into the listener). It
 * counts its own work instead (harness.h). */
void ocs_clock_settle_exempt_harness(void);
#endif
#endif

void ocs_clock_hold(uint64_t mono_ms, uint64_t wall_ms);
/* The wall clock alone held at `wall_ms`, the monotonic clock running: the
 * dates written are the test's while every timer keeps real time (a nightly
 * suite with real threads). ocs_clock_advance then moves the wall clock alone. */
void ocs_clock_hold_wall(uint64_t wall_ms);
void ocs_clock_advance(uint64_t ms);
void ocs_clock_set_wall(uint64_t wall_ms);
void ocs_clock_release(void);
int  ocs_clock_held(void);

#endif
