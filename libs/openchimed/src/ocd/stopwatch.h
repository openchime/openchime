/* The stop watch: a bound on how long the daemon takes to stop. Whatever stops
 * the daemon's machine waits OCD_STOP_HOST_SECS after SIGTERM before it kills
 * it, so the daemon is out within OCD_STOP_SECS: each service stops as it does,
 * and once the watch's time is up the overdue hook is called once, with the
 * stage still stopping, to log it and end the process (main.c's asks the
 * database writer to finish first, and gives it OCD_STOP_WRITER_GRACE_SECS).
 *
 * The watch is armed at start and started from the signal handler
 * (ocd_stopwatch_trigger is async-signal-safe), so its time counts from the
 * signal. Its steps run on the held clock in tests. */
#ifndef OCD_STOPWATCH_H
#define OCD_STOPWATCH_H

#include <stdint.h>

#define OCD_STOP_HOST_SECS         120   /* the host's wait after SIGTERM before it kills the machine */
#define OCD_STOP_SECS              110   /* the daemon is out within this */
#define OCD_STOP_WRITER_GRACE_SECS 5     /* the writer's time to finish once the watch is up */
/* The watch's own time: what is left once the writer's grace is set aside. */
#define OCD_STOP_WATCH_SECS        (OCD_STOP_SECS - OCD_STOP_WRITER_GRACE_SECS)

typedef struct ocd_stopwatch ocd_stopwatch;

/* A watch of `limit_ms` calling `overdue(ctx, stage)` once when it is up.
 * Not started; NULL on failure. */
ocd_stopwatch *ocd_stopwatch_new(uint64_t limit_ms, void (*overdue)(void *ctx, const char *stage), void *ctx);

/* The stop began at `now_ms` (monotonic); a second begin is ignored. */
void ocd_stopwatch_begin(ocd_stopwatch *w, uint64_t now_ms);
/* What is stopping now, for the log: a string that outlives the watch. */
void ocd_stopwatch_stage(ocd_stopwatch *w, const char *stage);
/* The stop finished: the hook is never called after this. */
void ocd_stopwatch_done(ocd_stopwatch *w);
/* At `now_ms`: the hook called, once, when the time is up and the stop is not
 * done. When next to look, UINT64_MAX for never (not begun, done, or called). */
uint64_t ocd_stopwatch_step(ocd_stopwatch *w, uint64_t now_ms);

/* A thread that waits for the trigger, then begins the watch and steps it. */
int  ocd_stopwatch_arm(ocd_stopwatch *w);
/* Start the stop: async-signal-safe, so a signal handler calls it. */
void ocd_stopwatch_trigger(ocd_stopwatch *w);
/* Done, the thread joined, and the watch freed. A no-op for NULL. */
void ocd_stopwatch_free(ocd_stopwatch *w);

#endif /* OCD_STOPWATCH_H */
