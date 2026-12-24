/* The feed worker (REQ-403): on a thread of its own, it fetches each feed the
 * net loop hands it -- through the same gate a link preview's fetch goes
 * through (ocd_public_get, unfurl.h): public addresses only, a 5-second
 * bound, a 2 MiB cap, asking with the validators the last answer gave -- reads
 * it (feed.h), and hands the writer what it found as an OCD_JOB_FEED_STORE:
 * the outcome, the validators, the feed's title, its newest item and the new
 * items to post. The net loop never waits on it. */
#ifndef OCD_FEED_WORKER_H
#define OCD_FEED_WORKER_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/dbwriter.h"
#include "ocd/feed.h"
#include "ocd/unfurl.h"

#define OCD_FEED_TIMEOUT_MS 5000
#define OCD_FEED_MAX_BYTES  (2u * 1024u * 1024u)
/* Feeds handed over and not yet done, at most. */
#define OCD_FEED_INFLIGHT_MAX 8

/* One feed to fetch, as the writer gave it (OCD_RES_FEEDS_DUE). */
typedef struct {
    uint64_t feed_id;
    char     url[OCW_FEED_URL_MAX + 1];
    char     etag[256];
    char     last_modified[128];
    char     last_item[OCD_FEED_ID_MAX];
} ocd_feed_due;

/* One GET: `extra` its conditional header lines. 0 with `out` filled, or -1
 * when no answer came. The real one is ocd_public_get. */
typedef int (*ocd_feed_fetch)(void *ctx, const char *url, const char *extra, ocd_public_resp *out);

typedef struct ocd_feed_worker ocd_feed_worker;

/* Start the worker, which submits its stores to `dbw`. `fetch` NULL is the real
 * one. NULL on failure. */
ocd_feed_worker *ocd_feed_worker_start(ocd_dbwriter *dbw, ocd_feed_fetch fetch, void *ctx);
/* The same worker without its thread: nothing is fetched until the caller
 * runs ocd_feed_worker_step. Stopped with ocd_feed_worker_stop. */
ocd_feed_worker *ocd_feed_worker_new(ocd_dbwriter *dbw, ocd_feed_fetch fetch, void *ctx);
/* Fetch, on the calling thread, every feed handed over, each store submitted
 * to the writer. How many it fetched. The thread ocd_feed_worker_start starts
 * does the same. */
int  ocd_feed_worker_step(ocd_feed_worker *w);
/* Hand over a feed (copied). Never blocks; dropped when OCD_FEED_INFLIGHT_MAX
 * are waiting, as it is taken again an interval later. */
void ocd_feed_worker_poll(ocd_feed_worker *w, const ocd_feed_due *d);
/* How many are handed over and not done. */
int  ocd_feed_worker_pending(ocd_feed_worker *w);
/* Stop: a fetch under way finishes, the rest are dropped. A no-op for NULL. */
void ocd_feed_worker_stop(ocd_feed_worker *w);

/* ---- exposed for testing ---- */

/* The conditional header lines asking for `d` again: If-None-Match with its
 * ETag, If-Modified-Since with its Last-Modified, each when it has one. */
void ocd_feed_request_headers(const ocd_feed_due *d, char *out, size_t cap);

/* What a fetch of `d` comes to, as the writer's job: `fetched` 0 when no
 * answer came. A 304 is unchanged; a 200 within the cap that reads as a feed
 * is its title, newest item and new items (ocd_feed_new_items), oldest first,
 * as messages; anything else failed. NULL only when there is no memory. */
ocd_job *ocd_feed_store_job(const ocd_feed_due *d, int fetched, const ocd_public_resp *r);

#endif /* OCD_FEED_WORKER_H */
