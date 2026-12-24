/*
 * Attachment transfer worker pool (ARCH-69).
 *
 * Blob I/O used to run inline on the epoll network thread. With the local
 * filesystem backend that is cheap, but with an S3 backend every call is a
 * network round trip — a connect + TLS handshake to open, a socket write per
 * chunk — so one slow endpoint froze the event loop and with it *every* user on
 * the tenant. This pool moves that work off the net thread.
 *
 * The shape deliberately mirrors the existing net thread <-> DB writer hand-off
 * (ARCH-52): a submit queue, a result queue, and an **eventfd** the net loop
 * registers in epoll, so collecting completions is just another readable fd in
 * the same loop. Nothing here touches a socket; the worker only calls the
 * ocd_blobstore vtable.
 *
 * ## The ordering invariant
 *
 * Blob chunks must reach the store in the order the client sent them, and two
 * operations must never touch the same blob handle at once. Both fall out of a
 * single rule the *caller* maintains:
 *
 *     at most one job per transfer is in flight at a time.
 *
 * The net thread submits the next chunk only when the previous one's result
 * arrives. That makes ordering automatic, needs no pinning of a transfer to a
 * particular worker, and means a pool of N threads is safe even though several
 * jobs run concurrently — they always belong to *different* transfers.
 *
 * It also supplies backpressure for free: while a write is in flight the net
 * thread stops reading that connection (drops EPOLLIN), so TCP flow control
 * throttles a client that streams faster than the store can absorb.
 *
 * ## Ownership across a closing connection
 *
 * A job carries a `conn_id`, never a `conn *` — the connection may be gone by
 * the time a job finishes, exactly as with DB results. The blob handle travels
 * *with the job*, so when a result comes back for a connection that no longer
 * exists, the completion path still owns a valid handle and can abort or close
 * it rather than leaking it. A caller tearing down a transfer that currently has
 * a job in flight must therefore not abort the handle itself; it marks the
 * transfer abandoned and lets the completion do the cleanup, which is what
 * preserves the one-op-per-transfer rule.
 */

#ifndef OCD_XFERPOOL_H
#define OCD_XFERPOOL_H

#include <mbedtls/sha256.h>
#include <stddef.h>
#include <stdint.h>

#include "ocd/blobstore.h"
#include "ocd/preview.h"

typedef struct ocd_xferpool ocd_xferpool;

typedef enum {
    OCD_XFER_OPEN_W = 1,  /* ocd_blob_put_begin(key, size_hint) -> bw            */
    OCD_XFER_WRITE,       /* ocd_blob_put_chunk(bw, data, len)                   */
    OCD_XFER_COMMIT,      /* ocd_blob_put_commit(bw) — frees bw either way       */
    OCD_XFER_ABORT,       /* ocd_blob_put_abort(bw)  — frees bw                  */
    OCD_XFER_OPEN_R,      /* ocd_blob_get_begin(key) -> br + size                */
    OCD_XFER_READ,        /* ocd_blob_get_chunk(br, buf, cap)                    */
    OCD_XFER_CLOSE,       /* ocd_blob_get_close(br)  — frees br                  */
    OCD_XFER_DELETE,      /* ocd_blob_delete(key) — storage reclamation (ARCH-78) */
    OCD_XFER_PREVIEW,     /* read the original at key, make its previews and store
                          * them (ARCH-137); its result comes back whatever
                          * conn_id is, since it belongs to no connection */
    OCD_XFER_PAGE,        /* read the PDF at key and draw its page pv->page: `br` is the
                           * picture, in memory, and pv->rung_*[0] what it is. rc is
                           * OCD_XFER_GONE where there is no such page to show. It holds
                           * no handle of the transfer's, which may go on meanwhile */
    OCD_XFER_RELEASE,     /* ocd_blob_release(key): a held upload, allowed (DLP.md) */
    OCD_XFER_PUT,         /* store `data` (len bytes) under key, whole: an app's icon
                           * (docs/details/APPS.md §4), attachment_id its bot; its result
                           * comes back whatever conn_id is, as PREVIEW's does */
} ocd_xfer_op;

/* A preview job's input and output (OCD_XFER_PREVIEW). The worker reads the
 * original, refusing one over the byte cap without reading it, makes both rungs
 * (libs/openchimed/src/ocd/preview.c) and stores each under its own key. On the way back the
 * encoded bytes are gone (stored, or never made); what is left is what the
 * attachment_previews rows need. */
typedef struct {
    ocd_preview_limits lim;
    char             *keys[OCD_PREVIEW_RUNGS];   /* where each rung is stored (heap) */
    /* Filled by the worker. */
    ocd_preview_status status;
    uint32_t          width, height;            /* the original's, 0 when unknown   */
    uint32_t          rung_w[OCD_PREVIEW_RUNGS], rung_h[OCD_PREVIEW_RUNGS];
    uint64_t          rung_size[OCD_PREVIEW_RUNGS];
    const char       *rung_mime[OCD_PREVIEW_RUNGS];   /* static strings */
    int               stored;                   /* 1: both rungs are in the store   */
    /* PAGE: which is wanted, the first 0; and how many there are. `stop`
     * is set, from the loop's thread while a worker draws, when nobody wants it
     * any more. */
    uint32_t          page, pages;
    _Atomic int       stop;
} ocd_xfer_preview;

/* An OPEN_R whose blob the store does not have, as against one it could not
 * read: the client is told the attachment is gone, not that the server failed. */
#define OCD_XFER_GONE (-2)

typedef struct ocd_xfer_job {
    ocd_xfer_op op;
    uint64_t   conn_id;        /* 0 = fire-and-forget cleanup, no result wanted */
    uint64_t   attachment_id;  /* echoed back so the caller can match it        */

    char      *key;            /* OPEN_*: heap, freed with the job              */
    uint64_t   size_hint;      /* OPEN_W: declared object size                  */
    int        held;           /* OPEN_W: kept from the store until released (ocd_blob_put_begin_held) */

    /* WRITE: bytes to store (heap, owned by the job — the caller's frame buffer
     * is reused before the worker runs). READ: the buffer the worker fills. */
    uint8_t   *data;
    size_t     len;            /* WRITE: byte count. READ: capacity in, count out. */

    /* WRITE: the transfer's running digest, updated by the worker with the bytes
     * it stored (NULL: none kept). Like the handle below, it belongs to the job
     * while the job is out and goes back to the transfer in the result, so it is
     * reachable from one place at a time; ocd_xfer_job_free frees one still here. */
    mbedtls_sha256_context *sha;

    /* The handle this job operates on, and which it hands back in the result. */
    ocd_blob_writer *bw;
    ocd_blob_reader *br;

    /* PREVIEW: its input and output (heap, freed with the job). */
    ocd_xfer_preview *pv;

    /* Filled by the worker. */
    int        rc;             /* 0 on success, <0 on failure; OPEN_R gives
                                * OCD_XFER_GONE when the store has no such blob */
    uint64_t   blob_size;      /* OPEN_R: total object size                     */

    struct ocd_xfer_job *next;  /* queue linkage; not for callers                */
} ocd_xfer_job;

/* Start `nthreads` workers over `bs` (borrowed; must outlive the pool). A small
 * pool, not one thread: a single worker would serialize every transfer on the
 * tenant behind the slowest one. With `nthreads` 0 there are no workers, and
 * jobs wait until ocd_xferpool_step runs them on the caller's thread. Returns
 * NULL on failure. */
ocd_xferpool *ocd_xferpool_start(ocd_blobstore *bs, int nthreads);

/* For a pool of no workers: run every job waiting, in the order submitted (and
 * any submitted meanwhile), as a worker would, its result queued and the
 * eventfd counted. How many it ran. */
size_t ocd_xferpool_step(ocd_xferpool *p);

/* Stop the workers and drain both queues. Safe with jobs still queued. */
void ocd_xferpool_stop(ocd_xferpool *p);

/* Readable whenever at least one result is waiting; register it in epoll. */
int ocd_xferpool_eventfd(ocd_xferpool *p);

/* Allocate a zeroed job, or NULL. Free with ocd_xfer_job_free (which also frees
 * `key` and `data`). */
ocd_xfer_job *ocd_xfer_job_new(ocd_xfer_op op, uint64_t conn_id);
void         ocd_xfer_job_free(ocd_xfer_job *j);

/* Hand a job to the pool; the pool owns it from here until it comes back out of
 * ocd_xferpool_next_result (or is freed at stop). */
void ocd_xferpool_submit(ocd_xferpool *p, ocd_xfer_job *j);

/* Next completed job, or NULL if none are ready. The caller owns it and must
 * free it with ocd_xfer_job_free. */
ocd_xfer_job *ocd_xferpool_next_result(ocd_xferpool *p);

#endif /* OCD_XFERPOOL_H */
