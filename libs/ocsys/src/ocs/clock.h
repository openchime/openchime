/* The one clock (docs/details/TESTING.md §2.3, ARCH-48). Every read of the
 * time in libs/openchimed/src/ocd/, shared/ and client/ goes through here, so a test can take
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
 *   - a capture device's waits on Windows (libs/ocav/src/ocv/capture.win32.c,
 *     capture.c), on the device in real time, and the time since the last
 *     input (platform.win32.c), on the system's own tick;
 *   - an SDL event's timestamp (libs/ocgui/src/ocg/platform.web.c), which
 *     is on SDL's own timeline, SDL_GetTicksNS, as SDL's events are;
 *   - ocs_clock_deadline(), the absolute deadline a pthread_cond_timedwait
 *     takes, `in_ms` from now on the real clock the condition variable was
 *     made with: the kernel waits in real time by its nature. A wait for a
 *     time on the held clock takes the difference: ocs_clock_deadline(&ts, c,
 *     due - ocs_clock_mono_ms()). Waking such waits when a test advances the
 *     clock is the next step (TESTING.md §2.3). */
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
