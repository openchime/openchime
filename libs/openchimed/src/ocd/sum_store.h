/*
 * OpenChime — summaries in the database (REQ-310, ARCH-116, docs/details/SUMMARIES.md §4).
 *
 * The SQL of summaries, apart from the rest of the writer: reading a channel's
 * messages for a period (the summary worker's own read connection), finding a
 * node built before, storing new nodes (the writer, under the guard that their
 * messages are still as they were), and purging the nodes a changed message
 * was built into (the writer, in the same transaction as the change).
 */
#ifndef OCD_SUM_STORE_H
#define OCD_SUM_STORE_H

#include <stddef.h>
#include <stdint.h>

#include "sqlite3.h"
#include "ocd/sum_core.h"

#define OCD_SUM_KIND_CHUNK   0
#define OCD_SUM_KIND_THREAD  1
#define OCD_SUM_KIND_SECTION 2
#define OCD_SUM_KIND_PERIOD  3

/* A channel's messages for a period: every top-level message and every thread
 * whose last activity is in [start, end), people's and integrations' posts (no
 * call events or deleted messages), as plain text, sorted by id; an
 * integration's post is by the name it signs with. */
typedef struct {
    ocd_sum_msg *msgs;
    int         n;
    char        channel[128];
} ocd_sum_window;
int  ocd_sum_load_window(sqlite3 *db, int64_t channel, int64_t start_ms, int64_t end_ms, ocd_sum_window *w);
void ocd_sum_window_free(ocd_sum_window *w);
/* A thread's messages: its root and every reply (REQ-310's thread scope). */
int  ocd_sum_load_thread(sqlite3 *db, int64_t channel, int64_t root, ocd_sum_window *w);
/* A thread's own summary, `root`, over [start, end): as ocd_sum_find_period,
 * which finds only spans of a conversation. */
int ocd_sum_find_thread(sqlite3 *db, int64_t channel, int64_t root, int64_t start_ms, int64_t end_ms,
                        const char *version, int allow_old, int64_t *id, char **body, char *got_version, size_t vcap);

/* Who posted in [start, end) of `channel` and how much, as JSON members
 * appended to `out`: "posters":[{"id":<user id, 0 an integration>,"name":"..."}]
 * (most messages first), "count":<messages>. 0 or -1. */
/* Until set back to 0: who posted, and how much, counts only thread `root`. */
void ocd_sum_people_root(int64_t root);
int ocd_sum_span_people(sqlite3 *db, int64_t channel, int64_t start_ms, int64_t end_ms, ocd_sum_buf *out);

/* The messages `ids` as a summary's sources, a JSON member appended to `out`:
 * "sources":{"<id>":{"author","author_id" (0 an integration),"at","parent"
 * (the thread root, 0 none),"text" (plain, whole)}}; a deleted one is left
 * out. 0 or -1. */
int ocd_sum_sources(sqlite3 *db, const int64_t *ids, int n, ocd_sum_buf *out);


/* A node with these inputs (ikey) built with `version`: 1 and its id and body
 * (heap) if there is one, else 0. */
int ocd_sum_find_ikey(sqlite3 *db, const char *ikey, const char *version, int64_t *id, char **body);

/* The period summary of [start, end) in `channel` for `tz_offset_min`: the one
 * built with `version` if there is one, else (when `allow_old`) the newest built
 * with any version, its version into `got_version`. 1 and id/body (heap) if
 * found, else 0. */
int ocd_sum_find_period(sqlite3 *db, int64_t channel, int64_t start_ms, int64_t end_ms, int tz_offset_min,
                       const char *version, int allow_old, int64_t *id, char **body,
                       char *got_version, size_t vcap);

/* One input of a node about to be stored: a message (with its edited-at stamp
 * as read), a node already stored, or a node earlier in the same store. */
#define OCD_SUM_IN_MSG  0
#define OCD_SUM_IN_NODE 1
#define OCD_SUM_IN_NEW  2
typedef struct {
    int     kind;
    int64_t id;          /* MSG: message id; NODE: node id; NEW: index into the batch */
    int64_t stamp;       /* MSG: edited_at_ms as read (0 never edited) */
} ocd_sum_input;

typedef struct {
    int           kind;              /* OCD_SUM_KIND_* */
    char          ikey[72];
    int64_t       root_id, first_msg_id, last_msg_id;
    int64_t       start_ms, end_ms;
    int           tz_offset_min;
    char         *body;              /* heap, owned by the batch */
    uint32_t      tokens_in, cpu_ms;
    ocd_sum_input *in;                /* heap */
    int           n_in;
    int64_t       id;                /* filled by ocd_sum_store */
} ocd_sum_new;

/* Store `n` nodes in one transaction, after checking every message input still
 * exists, undeleted, with the stamp it was read with, and every node input still
 * exists. 0 stored (ids filled), 1 refused because something changed meanwhile,
 * -1 on a database error. */
int ocd_sum_store(sqlite3 *db, int64_t channel, const char *version, ocd_sum_new *nodes, int n);

/* Free the batch's heap parts. */
void ocd_sum_new_free(ocd_sum_new *nodes, int n);

/* A message changed: `msg_id` in `channel` was sent, edited, deleted, restored
 * or removed, in the thread rooted at `root_id` (its own id when top-level), at
 * `created_ms`. Deletes every node built on it or on its thread, every period
 * summary whose span holds that moment, and every node built on those, up the
 * tree. Returns the number of nodes deleted, or -1. For the writer, inside the
 * transaction that changed the message. */
int ocd_sum_purge(sqlite3 *db, int64_t channel, int64_t msg_id, int64_t root_id, int64_t created_ms);

/* At a start: every request in the queue (summary_requests) waits again,
 * watched by nobody -- its connection went with the daemon that stopped -- to
 * be made and told as a notice. */
void ocd_sum_requeue(sqlite3 *db);

/* Called, from the writer's thread, for every message a purge was for: the
 * summary worker wakes to summarize again. NULL (the default) calls nothing. */
void ocd_sum_on_change(void (*fn)(int64_t channel, int64_t at_ms));

/* Where a cut that must include `start_ms` begins: the first message after the
 * last quiet gap (longer than `gap_ms`) before it, so that every cut covering
 * `start_ms` makes the same chunks from there on and they are found again. */
int64_t ocd_sum_anchor(sqlite3 *db, int64_t channel, int64_t start_ms, uint64_t gap_ms);

/* A stable name for a list of inputs ("<tag>:" and 16 hex digits). */
void ocd_sum_ikey(char tag, const ocd_sum_input *in, int n, char *out, size_t cap);

#endif
