/*
 * Send-time data-loss prevention (REQ-277, docs/details/DLP.md): content is
 * offered to the endpoint the operator configures before it is stored, and
 * what the endpoint answers is what is stored -- the original text, the
 * endpoint's replacement, or nothing at all.
 *
 * The net loop hands each scan here and never waits on one. A small pool of
 * workers, each with its own connection kept open to the endpoint
 * (https_client.h's ocd_https_keep), builds the request (DLP v1), signs it,
 * posts it, retries a failed call once if the time budget allows, and reads the
 * answer into a verdict. A file's bytes are read from the blob store by the
 * worker, under the heavy-work memory budget (heavy_budget.h), never by the
 * loop. Each verdict comes back tagged, through an eventfd, for the loop to
 * act on: the loop alone stores, refuses and audits.
 *
 * Ordering is the loop's: it keeps one scan in flight per lane (a connection, a
 * call), so a connection's messages are stored in the order sent while other
 * connections' go on around a slow one.
 */
#ifndef OCD_DLP_H
#define OCD_DLP_H

#include <stddef.h>
#include <stdint.h>

struct ocd_blobstore;
struct ocd_heavy;

/* The contract's version: the `version` of every request, and the only one an
 * answer may carry. */
#define OCD_DLP_VERSION      1
/* A block's reason is shown to the sender: at most this many characters. */
#define OCD_DLP_REASON_MAX   200
/* The most body an answer may have. */
#define OCD_DLP_ANSWER_MAX   (256u * 1024u)
/* Workers, and the scans that may wait for one before a scan is refused. */
#define OCD_DLP_WORKERS      4
#define OCD_DLP_QUEUE_MAX    256
/* A request's `request_id`: 32 lowercase hex digits. */
#define OCD_DLP_ID_LEN       32
/* The most extra texts (a poll's options, a task's description, a
 * transcript's lines) a scan carries. */
#define OCD_DLP_EXTRA_MAX    10000

enum { OCD_DLP_MESSAGE = 1, OCD_DLP_FILE = 2 };

/* What happened to a scan. */
enum { OCD_DLP_ALLOW = 1,      /* store it as it is */
       OCD_DLP_REPLACE,        /* store the endpoint's text instead */
       OCD_DLP_BLOCK,          /* store nothing; the reason goes to the sender */
       OCD_DLP_FAILED };       /* no verdict: the failure policy decides */

/* Why a scan failed (OCD_DLP_FAILED), named in the audit row and the log. */
enum { OCD_DLP_F_CONNECT = 1,  /* refused, unresolved, reset before an answer */
       OCD_DLP_F_TLS,          /* the endpoint's certificate was not trusted */
       OCD_DLP_F_TIMEOUT,      /* no answer within the budget */
       OCD_DLP_F_IO,           /* the answer was cut short, reset, or framed wrongly */
       OCD_DLP_F_TOO_LARGE,    /* the answer was over OCD_DLP_ANSWER_MAX */
       OCD_DLP_F_STATUS,       /* an HTTP status other than 200 */
       OCD_DLP_F_MALFORMED,    /* a 200 whose body is not a verdict */
       OCD_DLP_F_FILE_SIZE,    /* a file over OPENCHIME_DLP_MAX_FILE_MB */
       OCD_DLP_F_MEMORY,       /* the memory budget did not grant a file's body in time */
       OCD_DLP_F_FILE_READ,    /* the file's bytes could not be read */
       OCD_DLP_F_QUEUE_FULL,   /* every worker busy and the queue full */
       OCD_DLP_F_STOPPED };    /* the daemon stopping */

/* The cause's name for the audit row and the log ("timeout", "status"...). */
const char *ocd_dlp_cause_name(int cause);

typedef struct {
    const char *url;               /* OPENCHIME_DLP_URL */
    const char *secret;            /* OPENCHIME_DLP_SECRET: the HMAC key; NULL when central signs */
    const char *audience;          /* central's: the enrollment's audience and key (ARCH-85) */
    const char *privkey_pem;
    const char *anchor_pem;        /* OPENCHIME_DLP_CA's roots, read; NULL: the built-in ones */
    size_t      anchor_len;
    int         timeout_ms;        /* a message's budget, retry included */
    int         file_timeout_ms;   /* a file's */
    uint64_t    max_file_bytes;    /* larger is a failure (OCD_DLP_F_FILE_SIZE) */
    const char *workspace;         /* the request's `workspace` */
    const char *db_path;           /* read-only: channels' and authors' names */
    struct ocd_blobstore *blobs;   /* a file's bytes */
    struct ocd_heavy     *heavy;   /* a file's body asks it (NULL: everything granted) */
    int         workers;           /* 0: OCD_DLP_WORKERS */
    int         queue_max;         /* 0: OCD_DLP_QUEUE_MAX */
} ocd_dlp_config;

/* One scan, copied when submitted. */
typedef struct {
    uint64_t       tag;            /* the caller's, returned with the verdict */
    uint8_t        kind;           /* OCD_DLP_MESSAGE or OCD_DLP_FILE */
    const char    *event;          /* "send", "edit", "schedule", "webhook", "widget", "transcript" */
    uint64_t       channel_id, author_id, thread_root, message_id;
    uint64_t       call_id;        /* a call's transcript: its chat is the channel */
    const uint64_t *attach_ids;
    size_t         n_attach;
    const uint8_t *text;           /* a message's: may be NULL */
    size_t         text_len;
    const char *const *extra;      /* a poll's options, a task's description */
    size_t         n_extra;
    const uint8_t *webhook_token;  /* a webhook's post: its channel and name come from it */
    size_t         token_len;
    /* A file's. */
    uint64_t       file_id, file_size;
    const char    *file_key, *file_name, *file_mime;
    uint8_t        file_sha256[32];
} ocd_dlp_request;

/* A scan's outcome, taken with ocd_dlp_next; free with ocd_dlp_result_free. */
typedef struct {
    uint64_t tag;
    int      verdict;              /* OCD_DLP_ALLOW .. OCD_DLP_FAILED */
    int      cause;                /* OCD_DLP_FAILED's */
    int      status;               /* the HTTP status, 0 when none came */
    char    *text;                 /* OCD_DLP_REPLACE: heap */
    size_t   text_len;
    char   **extra;                /* OCD_DLP_REPLACE with extra texts: heap, n_extra of them */
    size_t   n_extra;
    char     reason[OCD_DLP_REASON_MAX * 4 + 1];   /* OCD_DLP_BLOCK: UTF-8, cut at OCD_DLP_REASON_MAX characters */
    char     request_id[OCD_DLP_ID_LEN + 1];
    uint64_t channel_id;           /* as resolved: a webhook's comes from its token */
    uint64_t author_id;
} ocd_dlp_result;

typedef struct ocd_dlp ocd_dlp;

/* Start the pool (copies `cfg`'s strings). NULL on failure. */
ocd_dlp *ocd_dlp_start(const ocd_dlp_config *cfg);
/* The same without threads: nothing is scanned until ocd_dlp_step. */
ocd_dlp *ocd_dlp_new(const ocd_dlp_config *cfg);
/* Hand over a scan. 0, or -1 when the queue is full (the caller treats that
 * as a failure, OCD_DLP_F_QUEUE_FULL, at once). */
int      ocd_dlp_submit(ocd_dlp *d, const ocd_dlp_request *rq);
/* A pool made with ocd_dlp_new: every waiting scan, in order, on the calling
 * thread. How many. */
size_t   ocd_dlp_step(ocd_dlp *d);
/* Readable when a verdict waits. */
int      ocd_dlp_eventfd(ocd_dlp *d);
/* The next verdict: 1 and `r`, or 0. */
int      ocd_dlp_next(ocd_dlp *d, ocd_dlp_result *r);
void     ocd_dlp_result_free(ocd_dlp_result *r);
/* Scans waiting or under way. */
int      ocd_dlp_pending(ocd_dlp *d);
/* Stop: a call under way is cut short, and nothing waiting is sent; the caller
 * refuses whatever it still holds. A no-op for NULL. */
void     ocd_dlp_stop(ocd_dlp *d);

/* ---- exposed for testing ---- */

/* A channel's and an author's names, as a request carries them. */
typedef struct {
    uint64_t channel_id;
    char     channel_kind[12];     /* "public", "private", "dm", "group_dm" */
    char     channel_name[256];
    uint64_t author_id;
    char     author_name[256];
    char     author_email[256];
} ocd_dlp_names;

/* A message's request body (DLP v1) at `ts_ms`: heap, its length in *len.
 * NULL when out of memory. */
char *ocd_dlp_message_body(const ocd_dlp_config *cfg, const ocd_dlp_request *rq, const ocd_dlp_names *nm,
                           const char *request_id, uint64_t ts_ms, size_t *len);
/* A file's, around `b64` (its content, base64, `b64_len` bytes). */
char *ocd_dlp_file_body(const ocd_dlp_config *cfg, const ocd_dlp_request *rq, const ocd_dlp_names *nm,
                        const char *request_id, uint64_t ts_ms, const char *b64, size_t b64_len, size_t *len);
/* The signature's header lines for `body` at `ts_s` (unix seconds): the
 * HMAC's (X-OpenChime-Timestamp, X-OpenChime-Signature: v0=...) with a secret,
 * else central's (ARCH-85). 0, or -1. */
int  ocd_dlp_sign(const ocd_dlp_config *cfg, const char *path, const char *body, size_t len, long ts_s,
                  char *out, size_t cap);
/* Read an answer: `status` and `body` into `r`'s verdict, or OCD_DLP_FAILED
 * with its cause. A file may only be allowed or blocked; a replacement of
 * text that was sent (`text_sent`) may not be empty, and a message that sent
 * `n_extra` extra texts must get as many back. */
void ocd_dlp_read_answer(int kind, int text_sent, size_t n_extra, int status, const char *body, size_t len,
                         ocd_dlp_result *r);

#endif /* OCD_DLP_H */
