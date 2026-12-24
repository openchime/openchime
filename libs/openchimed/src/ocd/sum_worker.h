/*
 * OpenChime — the summary worker (REQ-310, ARCH-116, docs/details/SUMMARIES.md §5).
 *
 * One thread, at the lowest priority the kernel has (SCHED_IDLE, nice 19), with
 * one model call at a time on one core. Everything it makes goes through one
 * summarize step and one recursion: what fits OCD_SUM_THRESHOLD_TOKENS is
 * summarized once; what does not is cut into sections that fit, each
 * summarized, and the section summaries go through the same recursion. A
 * message too big for a chunk, a thread too big for a chunk and a period are
 * all made that way, and every node already stored is reused. New nodes go to
 * the writer in one batch.
 *
 * Requests someone is waiting on come first: they are rows of
 * summary_requests, taken oldest first, and one arriving stops any idle work
 * in progress (which is done again later). When there are none and the
 * machine has been quiet a while, it summarizes what a changed message left
 * unsummarized, then every channel's chunks of the last OCD_SUM_BACKGROUND_DAYS
 * from the newest back, then the periods people asked for before that a
 * change has since purged, then the periods an older model or prompt made.
 * The load gate (sum_load.h) pauses it whenever the machine is busy.
 *
 * It reads through its own read-only connection; it never writes the database
 * itself: the sink does, through the writer.
 */
#ifndef OCD_SUM_WORKER_H
#define OCD_SUM_WORKER_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/sum_engine.h"
#include "ocd/sum_load.h"
#include "ocd/sum_store.h"

/* How many requests may wait (summary_requests); and how long the model stays
 * loaded unused. */
#define OCD_SUM_QUEUE_MAX       64
/* How long a summary's notice is kept once it was seen (opened, dismissed, or
 * delivered live); an unseen one is kept until it is. */
#define OCD_SUM_NOTICE_KEEP_MS  (24ull * 60u * 60u * 1000u)
#define OCD_SUM_UNLOAD_IDLE_MS  (5u * 60u * 1000u)
/* How far back idle work summarizes each channel ahead of time: the longest
 * span offered as a preset. Older spans are made when someone asks. */
#define OCD_SUM_BACKGROUND_DAYS 7

/* The answer to one request, or a batch the worker made on its own. */
typedef struct {
    uint64_t    conn_id;      /* who was watching when it was taken; the store reads it again */
    uint32_t    req_id;
    int64_t     request_id;   /* its row in summary_requests, 0 for none */
    int64_t     channel, start_ms, end_ms;
    int         tz_offset_min;
    int         ok;
    int64_t     summary_id;   /* ok, and the period already stored: its id */
    const char *body;         /* ok: the summary as clients read it (SUMMARIES.md §3) */
    const char *version;
    const char *err;          /* !ok: why */
    int         dropped;      /* notes and sentences the checks took out while making it */
    int         rewrites;     /* calls that wrote a summary or a part of one again, shorter */
    int         reasks;       /* answers that ran away and were asked for once more */
    int         retries;      /* requests sent again after a 429 or a 5xx, and the wait in all */
    uint32_t    wait_ms;
} ocd_sum_answer;

/* Where the worker's results go. `store` writes the batch (which may be empty)
 * and answers the request when `a->request_id` is set; when the batch is not empty
 * and a period was asked for and made (`a->ok`), its last node is that period.
 * A build that failed (`!a->ok`) still hands over the nodes it finished, to be
 * stored and found by the next build; the request is answered with the error
 * whatever the store said. It returns 0, 1 if refused because a message
 * changed meanwhile (the worker builds again), or -1. Runs on the worker's
 * thread. */
/* A call's transcript to take notes on (CALLS.md §8.5): which call, who told
 * it, and where the told part starts -- handed back with the notes. */
typedef struct { uint64_t call_id, by; uint32_t from_ms; } ocd_sum_call;
typedef struct {
    int  (*store)(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n);
    /* The notes on a call's transcript (ocd_sum_worker_call_notes): one line
     * each, "- (kind) topic: fact"; NULL when none could be made. NULL: notes
     * are not taken. Runs on the worker's thread. */
    void (*call_notes)(void *ctx, const ocd_sum_call *who, const char *notes);
    /* Mark queued request `row` running: 1, or 0 when it is no longer queued
     * (its connection closed). NULL: requests are not taken from the queue. */
    int  (*take)(void *ctx, int64_t row);
    void *ctx;
} ocd_sum_sink;

/* Every model call, for the evaluation tool: the prompt, the answer as the model
 * wrote it (or as far as it got), and the stored summary it became (NULL when
 * it failed). */
typedef void (*ocd_sum_trace_fn)(void *ctx, const char *prompt, const char *answer, const char *body);

typedef struct {
    const char          *db_path;
    const ocd_sum_engine *engine;     /* borrowed */
    const ocd_sum_probe  *probe;      /* NULL: the real machine */
    ocd_sum_sink          sink;
    int                  background; /* summarize ahead when idle */
    size_t               threshold;  /* OCD_SUM_THRESHOLD_TOKENS, varied by the evaluation tool */
    uint64_t             gap_ms;     /* OCD_SUM_GAP_MS, likewise */
    ocd_sum_trace_fn      trace;      /* NULL: none */
    void                *trace_ctx;
    /* For each call's memory estimate (heavy_budget.h): the local model's
     * bytes and its context's tokens; 0 for a hosted model. */
    uint64_t             model_bytes;
    uint32_t             ctx_tokens;
} ocd_sum_worker_cfg;

typedef struct ocd_sum_worker ocd_sum_worker;

/* Where a text file's bytes are (OCW_SUM_FILE): the daemon's blob store,
 * shared by the net loop when it opens it, NULL meanwhile. Read on the
 * worker's thread, as the export worker reads it on its own. */
struct ocd_blobstore;
void ocd_sum_set_blobs(struct ocd_blobstore *bs);

ocd_sum_worker *ocd_sum_worker_start(const ocd_sum_worker_cfg *cfg, char *err, size_t errcap);
/* The same worker without its thread: nothing is done until the caller runs
 * ocd_sum_worker_step. Stopped with ocd_sum_worker_stop. */
ocd_sum_worker *ocd_sum_worker_new(const ocd_sum_worker_cfg *cfg, char *err, size_t errcap);
/* One step on the calling thread, as of `now_ms` (the monotonic clock): the
 * oldest request in the queue, built; or, with none, one piece of idle work
 * when the machine lets it run. 1 when it did something, 0 when there was
 * nothing it could do. The thread ocd_sum_worker_start starts runs this. */
int ocd_sum_worker_step(ocd_sum_worker *w, uint64_t now_ms);
/* Stop: a generation in progress is abandoned, queued requests are answered
 * with an error. */
void ocd_sum_worker_stop(ocd_sum_worker *w);

/* A request was added to the queue (summary_requests, by the writer): the
 * worker takes it next, stopping any idle work in progress to do so. */
void ocd_sum_worker_wake(ocd_sum_worker *w);
/* Notes on a call's transcript, `lines` "Name: text" one to a line (copied):
 * made before any request or idle work, and handed to the sink's call_notes.
 * Any thread. 0 when queued; -1 when the sink takes no notes, or out of memory. */
int  ocd_sum_worker_call_notes(ocd_sum_worker *w, const ocd_sum_call *who, const char *lines);
/* The running request in row `row` was cancelled by its asker: it stops at its
 * next pause (the gate) and nothing of it is answered. Any thread. */
void ocd_sum_worker_cancel(ocd_sum_worker *w, int64_t row);

/* The version every new node is stored with. */
const char *ocd_sum_worker_version(const ocd_sum_worker *w);

/* Build [start, end) of `channel` now, on the calling thread, with no queue and
 * no gate: for the evaluation tool. The answer goes to the sink. 0 or -1. */
/* As ocd_sum_build_now, keeping the model loaded in *engine (opened on first
 * need) for the next call: the evaluation tool runs a whole set on one load.
 * The caller closes it (cfg->engine->close). */
int ocd_sum_build_keep(const ocd_sum_worker_cfg *cfg, void **engine, int64_t channel, int64_t start_ms,
                      int64_t end_ms, int tz_offset_min, char *err, size_t errcap);
int ocd_sum_build_now(const ocd_sum_worker_cfg *cfg, int64_t channel, int64_t start_ms, int64_t end_ms,
                     int tz_offset_min, char *err, size_t errcap);

/* Summarize every chunk of `channel` whose last activity is in [start, end), on
 * the calling thread, as idle work does: for the tests. 0 or -1. */
int ocd_sum_chunks_now(const ocd_sum_worker_cfg *cfg, int64_t channel, int64_t start_ms, int64_t end_ms,
                      char *err, size_t errcap);

/* Where the local day holding `t` starts, for a zone `tz_offset_min` east of UTC. */
int64_t ocd_sum_day_start(int64_t t, int tz_offset_min);

/* The version string for an engine and the two constants. */
void ocd_sum_version(const ocd_sum_engine *e, size_t threshold, uint64_t gap_ms, char *out, size_t cap);

/* A stored body as clients read it, for [start, end) of `channel`:
 * {"summary":<body>,"posters":[...],"count":N,"sources":{...}} -- who posted
 * and how many messages (ocd_sum_span_people), and the messages its details
 * cite (ocd_sum_sources). Heap, or NULL. */
char *ocd_sum_client_body(sqlite3 *db, const char *body, int64_t channel, int64_t start_ms, int64_t end_ms);

#endif
