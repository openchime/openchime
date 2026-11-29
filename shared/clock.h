/* The one clock (docs/details/TESTING.md §2.3, ARCH-48). Every read of the
 * time in daemon/, shared/ and client/ goes through here, so a test can take
 * the clock and move it: a timer, a backoff, an expiry or an age is then
 * checked by advancing the clock past it, not by waiting for it.
 *
 *   oc_clock_mono_ms()  the monotonic clock, in ms: ages, timers, deadlines the
 *                       code checks itself. Never goes back.
 *   oc_clock_wall_ms()  the wall clock, in ms since 1970: timestamps written,
 *                       sent or compared with another machine's.
 *   oc_clock_wall_s()   the same in whole seconds, for what took time(NULL).
 *
 * Held (oc_clock_hold), both read what the test set and move only when it
 * says: oc_clock_advance moves both together, oc_clock_set_wall the wall
 * clock alone (a clock stepped by NTP, say). oc_clock_release gives back the
 * real ones. Reads and moves are atomic, so any thread may read while a test
 * moves it; the two clocks are not read as one pair.
 *
 * Two kinds of time do not come from the held clock:
 *   - oc_clock_real_ns(), how long work really took (a render's real-time
 *     factor, a transcode's duration in the log): held, it would read zero;
 *     oc_clock_real_ts() is the same reading as a timespec;
 *   - oc_clock_cpu_ns(), the CPU time the calling thread has used;
 *   - a capture device's waits on Windows (client/core/media/cap_mf.c,
 *     cap_wgc.c), on the device in real time, and the time since the last
 *     input (plat_win32.c), on the system's own tick;
 *   - an SDL event's timestamp (client/gui/platform/web/plat_web.c), which
 *     is on SDL's own timeline, SDL_GetTicksNS, as SDL's events are;
 *   - oc_clock_deadline(), the absolute deadline a pthread_cond_timedwait
 *     takes, `in_ms` from now on the real clock the condition variable was
 *     made with: the kernel waits in real time by its nature. A wait for a
 *     time on the held clock takes the difference: oc_clock_deadline(&ts, c,
 *     due - oc_clock_mono_ms()). Waking such waits when a test advances the
 *     clock is the next step (TESTING.md §2.3). */
#ifndef OC_CLOCK_H
#define OC_CLOCK_H

#include <stdint.h>
#include <time.h>

uint64_t oc_clock_mono_ms(void);
uint64_t oc_clock_wall_ms(void);
time_t   oc_clock_wall_s(void);
uint64_t oc_clock_real_ns(void);
uint64_t oc_clock_cpu_ns(void);
#ifndef _WIN32
void oc_clock_real_ts(struct timespec *ts);
void oc_clock_deadline(struct timespec *ts, clockid_t clock, uint64_t in_ms);
#endif

void oc_clock_hold(uint64_t mono_ms, uint64_t wall_ms);
void oc_clock_advance(uint64_t ms);
void oc_clock_set_wall(uint64_t wall_ms);
void oc_clock_release(void);
int  oc_clock_held(void);

#endif
