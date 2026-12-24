/* The activity report (AUTH.md §3.6). A managed box tells central whether it
 * is idle, since when, what keeps it busy and when its timed work is next due
 * (activity.h), so central can stop its machine while nobody uses it and start
 * it again when it is needed: a signed machine request (ARCH-85's scheme,
 * push.h's ocd_machine_http), POST /v1/workspace/machine/activity at the
 * origin of OPENCHIME_ENROLL_URL, with ocd_activity_body's body.
 *
 * A worker thread reports at start, then every interval while the daemon runs,
 * and at once when the daemon goes idle or busy. The answers are the address
 * report's (ocd_address_report_disposition): a 2xx is recorded; no answer, 422,
 * 429 or 5xx is tried again, the wait doubling from the first retry up to the
 * maximum, with the activity as it is then; any other answer is a refusal, and
 * reporting stops until the next start. */
#ifndef OCD_ACTIVITY_REPORT_H
#define OCD_ACTIVITY_REPORT_H

#include <stdint.h>

/* Production's timings: a report every minute, a failed one tried again after
 * 5 s, the waits doubling to a minute. */
#define OCD_ACTIVITY_REPORT_SECS        60
#define OCD_ACTIVITY_FIRST_RETRY_SECS   5
#define OCD_ACTIVITY_RETRY_MAX_SECS     60

typedef struct {
    unsigned interval_ms;
    unsigned first_retry_ms;
    unsigned retry_max_ms;
} ocd_activity_report_timing;

typedef struct ocd_activity_report ocd_activity_report;

/* Start reporting. `enroll_url` is OPENCHIME_ENROLL_URL (only its origin is
 * used); audience and privkey_pem are the enrollment identity, copied.
 * `timing` NULL is production's. Becomes the activity's watcher. NULL on
 * failure. */
ocd_activity_report *ocd_activity_report_start(const char *enroll_url, const char *audience,
                                              const char *privkey_pem,
                                              const ocd_activity_report_timing *timing);

/* The same report without its thread: nothing is sent until the caller runs
 * ocd_activity_report_step. Stopped with ocd_activity_report_stop. */
ocd_activity_report *ocd_activity_report_new(const char *enroll_url, const char *audience,
                                            const char *privkey_pem,
                                            const ocd_activity_report_timing *timing);

/* Do, on the calling thread, what is due by `now_ms` (the monotonic clock): a
 * report, its retry, or a look at whether the last request stopped counting.
 * Returns when the next is due, UINT64_MAX when nothing is left until the next
 * start. The thread ocd_activity_report_start starts runs this. */
uint64_t ocd_activity_report_step(ocd_activity_report *r, uint64_t now_ms);

/* Stop: a request under way finishes, a wait ends at once, and the activity
 * has no watcher. A no-op for NULL. */
void ocd_activity_report_stop(ocd_activity_report *r);

#endif /* OCD_ACTIVITY_REPORT_H */
