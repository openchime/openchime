/*
 * The daemon's harness (docs/details/TESTING.md §2.2c): what the nightly suite
 * drives the harness build of the daemon through, beside the SYNC barrier
 * (netloop.presence.c) and the CLOCK_ADVANCE frame (netloop.harness.c).
 *
 * The work counter. SYNC and CLOCK_ADVANCE are answered once everything that
 * started is done: the writer's jobs (ocd_dbwriter_outstanding) and the work
 * done off the writer -- a transfer, a preview, a push, a worker's job, an
 * app's run in the runtime -- and
 * the results it hands back to the loop. Each such piece of work is counted
 * from when it is handed over until its result has been taken in (or it ends
 * with none), by OCD_HARNESS_WORK_BEGIN and OCD_HARNESS_WORK_END. Work that
 * waits for a time on the clock is not counted while it waits: it is started
 * again by the advance that brings its time.
 *
 * Declared only in the harness and test builds; in what ships the two macros
 * are nothing.
 */
#ifndef OCD_HARNESS_H
#define OCD_HARNESS_H

#include <stddef.h>
#include <stdint.h>

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)

/* One piece of work begun and ended. When the count falls to zero the loop is
 * woken (ocd_harness_work_wake_fd), so a barrier waiting on it is answered. */
void     ocd_harness_work_begin(void);
void     ocd_harness_work_end(void);
/* The work counted now. */
uint32_t ocd_harness_work_count(void);
/* An eventfd written once each time the count falls to zero; -1 for none. */
void     ocd_harness_work_wake_fd(int fd);
/* The count back to zero, as a loop starts: what an earlier loop in the same
 * process (a test suite's) left counted is not this one's. */
void     ocd_harness_work_reset(void);

/* The outbound resolver (OPENCHIME_DEV_HARNESS_RESOLVE, `name=address,…`): the
 * address `name` maps to, into `addr`. An address `driver:<IPv4>:<port>` is one
 * of the driver's own servers, on loopback, and its port replaces the URL's
 * (`port`); any other is an address as DNS would give it. 2 for the driver's,
 * which the public-address gate lets through; 1 for any other mapped name,
 * which still meets the gate; 0 when a map is set and does not name it (not
 * found); -1 when no map is set (resolve as usual). */
int ocd_harness_resolve(const char *name, char *addr, size_t acap, char *port, size_t pcap);

#define OCD_HARNESS_WORK_BEGIN() ocd_harness_work_begin()
#define OCD_HARNESS_WORK_END()   ocd_harness_work_end()

#else

#define OCD_HARNESS_WORK_BEGIN() ((void)0)
#define OCD_HARNESS_WORK_END()   ((void)0)

#endif

#endif /* OCD_HARNESS_H */
