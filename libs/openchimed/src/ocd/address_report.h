/* The address report (AUTH.md §3.6). A connected self-hosted workspace asks
 * central to record the address it is reached at, so central can mail its
 * invitations and open it from a link: a signed machine request (ARCH-85's
 * scheme, push.h's ocd_machine_http), POST /api/machine/address at the origin of
 * OPENCHIME_ENROLL_URL, with the body ocd_enroll_address_body builds -- the
 * server's DNS name, or {} with none, when central proves the address the report
 * came from. Central records an address only once the server there signs a nonce
 * with the workspace's key (/enroll-proof).
 *
 * A worker thread reports in rounds: at start, then every repeat interval while
 * the daemon runs, so a server whose address changes is proved at the new one.
 * In a round, a 2xx ends the round; no answer, 422 (central could not check the
 * address), 429 or 5xx is tried again, the wait doubling from the first retry up
 * to the maximum, until the round's time is up; any other answer is a refusal,
 * and reporting stops until the next start. A round hook, when given, is called
 * after each round, on the worker; after a refusal the rounds go on for it alone,
 * with no request (main.c's check that central still lists an adopted name).
 */
#ifndef OCD_ADDRESS_REPORT_H
#define OCD_ADDRESS_REPORT_H

#include <stddef.h>
#include <stdint.h>

/* Production's timings: the first retry after 5 s, waits doubling to a minute
 * (central checks an address once a minute at most), a round of fifteen
 * minutes, and a round every two hours. */
#define OCD_ADDRESS_FIRST_RETRY_SECS 5
#define OCD_ADDRESS_RETRY_MAX_SECS   60
#define OCD_ADDRESS_ROUND_SECS       900
#define OCD_ADDRESS_REPEAT_SECS      7200

typedef struct {
    unsigned first_retry_ms;
    unsigned retry_max_ms;
    unsigned round_ms;
    unsigned repeat_ms;
} ocd_address_report_timing;

typedef struct ocd_address_report ocd_address_report;

/* Start reporting `body`. `enroll_url` is OPENCHIME_ENROLL_URL (only its origin
 * is used); audience and privkey_pem are the enrollment identity; all three and
 * the body are copied. `timing` NULL is production's. `on_round` (NULL for none)
 * is called with `ctx` after each round. NULL on failure. */
ocd_address_report *ocd_address_report_start(const char *enroll_url, const char *audience,
                                           const char *privkey_pem, const char *body,
                                           const ocd_address_report_timing *timing,
                                           void (*on_round)(void *ctx), void *ctx);

/* The same report without its thread: nothing is sent until the caller runs
 * ocd_address_report_step. Stopped with ocd_address_report_stop. */
ocd_address_report *ocd_address_report_new(const char *enroll_url, const char *audience,
                                         const char *privkey_pem, const char *body,
                                         const ocd_address_report_timing *timing,
                                         void (*on_round)(void *ctx), void *ctx);

/* Do, on the calling thread, what is due by `now_ms` (the monotonic clock,
 * ocs_clock_mono_ms): a request, its retry, or the round hook, the next wait
 * counted from `now_ms`. Returns when the next is due, UINT64_MAX when nothing
 * is left until the next start. The thread ocd_address_report_start starts
 * runs this. */
uint64_t ocd_address_report_step(ocd_address_report *r, uint64_t now_ms);

/* Stop: a request under way finishes, and a wait ends at once. A no-op for NULL. */
void ocd_address_report_stop(ocd_address_report *r);

/* ---- exposed for testing ---- */

/* What an answer means: `sent` 0 when no HTTP answer came back, else the status. */
typedef enum { OCD_ADDRESS_RECORDED, OCD_ADDRESS_REFUSED, OCD_ADDRESS_RETRY } ocd_address_next;
ocd_address_next ocd_address_report_disposition(int sent, int status);

/* The address central says it recorded: the `address` member of its answer.
 * 0 with it in `out`, or -1 when the answer carries none. */
int ocd_address_report_recorded(const char *resp, char *out, size_t cap);

#endif /* OCD_ADDRESS_REPORT_H */
