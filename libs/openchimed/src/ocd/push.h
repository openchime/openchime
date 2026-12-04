/* Outbound mobile-push emitter (ARCH-85, REQ-132/133). The daemon owns the device
 * registry and the notify decision; this worker turns a freshly-sent message into
 * a contentless notification batch and POSTs it to central's push gateway over
 * CA-verified HTTPS, signed with the enrollment key. Central
 * never dials the daemon (ARCH-56); the invitation mail report (invite_mail.h)
 * is the other daemon->central runtime channel, and rides this one's transport. Recipient selection runs on the worker's own read-only SQLite
 * connection, off the net/writer hot path (ARCH-66). See docs/details/AUTH.md / PUSH.
 */
#ifndef OCD_PUSH_H
#define OCD_PUSH_H

#include <stddef.h>
#include <stdint.h>

#include <sqlite3.h>

#include "ocd/dbwriter.h"
#include "ocw/protocol.h"   /* OCW_DEVICE_TOKEN_MAX, OC_PUSH_* */

typedef struct ocd_push ocd_push;

/* Start the emitter. Opens its own read-only connection to db_path; `dbw` is used
 * to prune stale tokens central reports. Returns NULL on failure or if push_url is
 * empty. audience + privkey_pem are the enrollment identity (copied). */
ocd_push *ocd_push_start(const char *db_path, ocd_dbwriter *dbw,
                       const char *push_url, const char *audience,
                       const char *privkey_pem);

/* The same emitter without its thread: nothing is sent until the caller runs
 * ocd_push_step. Stopped with ocd_push_stop. */
ocd_push *ocd_push_new(const char *db_path, ocd_dbwriter *dbw,
                     const char *push_url, const char *audience,
                     const char *privkey_pem);

/* Send, on the calling thread, every notification queued, each decided as of
 * `now_ms` (the wall clock, ocs_clock_wall_ms); the stale tokens central names
 * are handed to the writer to prune. Returns how many it took from the queue.
 * The thread ocd_push_start starts runs this. */
int ocd_push_step(ocd_push *p, uint64_t now_ms);

/* Enqueue a notify decision for a just-committed message. Fire-and-forget; never
 * blocks the caller (the net loop). A no-op if p is NULL. */
void ocd_push_notify(ocd_push *p, uint64_t channel_id, uint64_t author_id,
                    uint64_t message_id, uint64_t root_id);

/* Enqueue a call invitation's push (REQ-302): to `invitee` alone, treated as a
 * mention of them, with "kind":"call" in the contentless payload so the gateway
 * can raise a call-style notification. Fire-and-forget; a no-op if p is NULL. */
void ocd_push_notify_call(ocd_push *p, uint64_t channel_id, uint64_t inviter, uint64_t invitee);

/* Enqueue a reminder come due (REQ-283): to `user_id` alone, decided as a call
 * invitation is -- a mute, the schedule and a pause silence it -- with
 * "kind":"reminder" in the contentless payload. Never mail. A no-op if p is NULL. */
void ocd_push_notify_reminder(ocd_push *p, uint64_t channel_id, uint64_t user_id);

/* ocd_push_build_body_kind's `kind`: 0 a message, these the others. */
#define OCD_PUSH_KIND_CALL     1
#define OCD_PUSH_KIND_REMINDER 2

void ocd_push_stop(ocd_push *p);

/* One signed request to central, for the emitters beside this one (the
 * invitation mail report, invite_mail.h): the same transport and the same ARCH-85
 * signing as a push batch. `url` is the scheme and authority to talk to
 * ("https://central.example[:port]"); anything after the authority is ignored.
 * Blocking, so call it from a worker, never the net loop. */
typedef struct ocd_machine_http ocd_machine_http;
ocd_machine_http *ocd_machine_http_open(const char *url);
/* POST `body` (JSON) to `path`, signed with the enrollment key. Returns 0 with
 * the HTTP status in *status, or -1 when no HTTP answer came back at all. */
int  ocd_machine_http_post(ocd_machine_http *h, const char *path, const char *audience,
                          const char *privkey_pem, const char *body, int *status);
/* The same, with central's answer body, de-chunked and NUL-terminated, in `resp`
 * (at most resp_cap - 1 bytes of it). */
int  ocd_machine_http_post_read(ocd_machine_http *h, const char *path, const char *audience,
                               const char *privkey_pem, const char *body, int *status,
                               char *resp, size_t resp_cap);
/* GET `path`, signed over the method, the path and an empty body. The answer's
 * body, de-chunked, is in `resp` with its length in *resp_len (at most
 * resp_cap - 1 bytes, NUL-terminated); a longer one is cut at that and
 * *resp_len is resp_cap - 1, so a caller can tell. */
int  ocd_machine_http_get_read(ocd_machine_http *h, const char *path, const char *audience,
                              const char *privkey_pem, int *status, char *resp, size_t resp_cap,
                              size_t *resp_len);
void ocd_machine_http_close(ocd_machine_http *h);

/* ---- exposed for testing ---- */

/* True when now_min (minutes-of-day UTC, 0..1439) is inside the DND window
 * [start,end); handles the wrap-around case start > end. enabled==0 -> 0. */
int ocd_push_dnd_active(int enabled, int start_min, int end_min, int now_min);
/* The schedule predicate lives in libs/octext/src/oct/notify.h: the client has to agree with
 * it, and a copy on each side is a disagreement waiting to happen (ARCH-103). */

typedef struct { uint8_t platform; char token[OCW_DEVICE_TOKEN_MAX]; } ocd_push_target;

/* Collect push recipients for a message in channel_id from author_id: members
 * minus the author, notification level ALL (absent==ALL; MENTIONS/NONE excluded),
 * not in DND at now_min, with a device token. Fills up to `max`; returns count. */
/* `message_id` is what makes the MENTIONS level answerable; pass 0 to mean "no
 * particular message", which then selects only level-ALL recipients. */
/* `now_min` is the minute of the day the recurring window is compared against;
 * `now_ms` is the wall instant a pause is compared against (REQ-278). Both are
 * passed in rather than read here, so a test can state the moment it means. */
/* `root_id` is the thread root for a reply and 0 for a channel send; a reply
 * additionally notifies the thread's participants at level MENTIONS (REQ-061,
 * ARCH-104). */
int ocd_push_collect(sqlite3 *db, uint64_t channel_id, uint64_t author_id,
                    uint64_t message_id, uint64_t root_id, int now_min,
                    uint64_t now_ms, ocd_push_target *out, int max);

/* The same, for a call invitation: `invitee`'s device tokens, if the invitation
 * notifies them -- the MENTIONS level passes it; mute, the schedule and a pause
 * silence it (ARCH-103). */
int ocd_push_collect_call(sqlite3 *db, uint64_t channel_id, uint64_t inviter, uint64_t invitee,
                         uint64_t now_ms, ocd_push_target *out, int max);

/* Sign a machine request with the enrollment key: the canonical string
 * openchime-machine-v2|<METHOD>|<path>|<aud>|<ts>|<sha256hex(body)>, so the
 * signature is good for that one endpoint and method (AUTH.md §8.7). `path` is
 * the request's path and query as sent. base64(DER ECDSA) into sig_b64; 0 on
 * success. The request carries OCD_MACHINE_SIG_VERSION_HEADER beside it. */
#define OCD_MACHINE_SIG_VERSION_HEADER "X-OpenChime-Signature-Version: 2\r\n"
int ocd_push_sign(const char *privkey_pem, const char *method, const char *path, const char *audience,
                 const char *body, long ts, char *sig_b64, size_t sig_cap);

/* Build the contentless notify JSON body from targets. Returns 0 on success. */
int ocd_push_build_body(uint64_t channel_id, const ocd_push_target *targets, int n,
                       char *out, size_t cap);
/* The same with `call` set: each notification also says "kind":"call", or
 * "kind":"reminder" for OCD_PUSH_KIND_REMINDER. Still no names and no content. */
int ocd_push_build_body_kind(uint64_t channel_id, int call, const ocd_push_target *targets, int n,
                            char *out, size_t cap);

#endif /* OCD_PUSH_H */
