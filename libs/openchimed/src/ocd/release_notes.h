/*
 * Release notes for the clients (docs/details/CLIENT.md, "What's new";
 * PROTOCOL.md §5.16r). A client asks its own daemon for a build's notes, and
 * this worker asks central for them with the workspace's credential: a signed
 * GET (push.h's ocd_machine_http, ARCH-85's scheme) to
 * <origin of OPENCHIME_ENROLL_URL>/v1/workspace/releases/build/<build id>,
 * on a thread of its own, so the net loop never waits on central.
 *
 * Answers are kept in memory: central's answer (200 with the notes, or 404 for
 * a build that is no release) for OCD_RELEASE_NOTES_CACHE_MS, a failure (no
 * answer, any other status, or a body over OCW_RELEASE_NOTES_MAX) for
 * OCD_RELEASE_NOTES_FAIL_MS, and at most OCD_RELEASE_NOTES_CACHE_MAX build ids,
 * the least recently used dropped first. One fetch per build id at a time:
 * everyone who asks while it runs is answered by it.
 */
#ifndef OCD_RELEASE_NOTES_H
#define OCD_RELEASE_NOTES_H

#include <stddef.h>
#include <stdint.h>

#define OCD_RELEASE_NOTES_CACHE_MS  (6ull * 60 * 60 * 1000)   /* 6 hours */
#define OCD_RELEASE_NOTES_FAIL_MS   (5ull * 60 * 1000)        /* 5 minutes */
#define OCD_RELEASE_NOTES_CACHE_MAX 32

/* Unix time in milliseconds. */
typedef uint64_t (*ocd_rn_clock)(void *ctx);

typedef struct ocd_release_notes_worker ocd_release_notes_worker;

/* An answer for one asker. `ok` 0 means unavailable (RELEASE_NOTES_UNAVAILABLE);
 * otherwise `status` is central's (200 or 404) and `body` its body (heap, may be
 * NULL when empty). */
typedef struct {
    uint64_t conn_id;
    char     build_id[65];
    int      ok;
    int      status;
    char    *body;
    size_t   body_len;
} ocd_rn_answer;

/* Start the worker. `enroll_url` is OPENCHIME_ENROLL_URL (only its origin is
 * used); audience and privkey_pem are the enrollment identity; all are copied.
 * `clock` NULL is the system's. NULL on failure. */
ocd_release_notes_worker *ocd_release_notes_start(const char *enroll_url, const char *audience,
                                                const char *privkey_pem, ocd_rn_clock clock, void *clock_ctx);

/* The same worker without its thread: nothing is fetched until the caller runs
 * ocd_release_notes_step. Stopped with ocd_release_notes_stop. */
ocd_release_notes_worker *ocd_release_notes_new(const char *enroll_url, const char *audience,
                                              const char *privkey_pem, ocd_rn_clock clock, void *clock_ctx);

/* Make, on the calling thread, every fetch waiting, each answer held as of
 * `now_ms` (the worker's clock) and handed to its askers through
 * ocd_release_notes_next. Returns how many fetches it made. The thread
 * ocd_release_notes_start starts runs this. */
int ocd_release_notes_step(ocd_release_notes_worker *w, uint64_t now_ms);

/* Readable when an answer is waiting. */
int ocd_release_notes_eventfd(ocd_release_notes_worker *w);

/* `conn_id` asks for `build_id` (a plain token; the frame's decoder checked it).
 * 1 with `now` filled when the cache answers at once; 0 when it is fetched and
 * answered later through ocd_release_notes_next. Never blocks. */
int ocd_release_notes_ask(ocd_release_notes_worker *w, const char *build_id, uint64_t conn_id, ocd_rn_answer *now);

/* The next answer fetched: 1 with `a`, or 0. */
int ocd_release_notes_next(ocd_release_notes_worker *w, ocd_rn_answer *a);

/* Free an answer's body. */
void ocd_rn_answer_free(ocd_rn_answer *a);

/* Stop: a fetch under way finishes, waiting askers are dropped. A no-op for NULL. */
void ocd_release_notes_stop(ocd_release_notes_worker *w);

/* ---- exposed for testing ---- */

#endif /* OCD_RELEASE_NOTES_H */
