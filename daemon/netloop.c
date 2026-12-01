/*
 * OpenChime network event loop. See netloop.h, dbwriter.h, tls.h, framebuf.h.
 */

#include "clock.h"
#include "central.h"
#include "netloop.h"
#include "notify.h"
#include "audio.h"
#include "auth.h"
#include "blobstore.h"
#include "build_id.h"   /* OC_BUILD_ID: SERVER_BUILD */
#include "config.h"
#include "push.h"
#include "invite_mail.h"
#include "central_invites.h"
#include "webhooks_out.h"
#include "release_notes.h"
#include "enroll.h"    /* the address proof (AUTH.md §3.6) */
#include "json.h"
#include "unfurl.h"
#include "richtext.h"   /* oc_rt_visible_urls: what is hidden is not unfurled */
#include "url.h"
#include "xferpool.h"
#ifdef OC_TTS
#include "tts_worker.h"
#include "sum_worker.h"
#endif
#ifdef OC_STT
#include "stt_mentions.h"
#include "stt_worker.h"
#endif
#include "storage.h"
#include "framebuf.h"
#include "http.h"
#include "webpages.h"
#include "pwpolicy.h"
#include "utf8proc.h"   /* a demo visitor's name (AUTH.md §8.12) */
#include "demolimits.h"
#include "webapp.h"   /* the sign-in pages (AUTH.md §8.10) */
#include "devicecodes.h" /* a terminal signs in with a code (AUTH.md §8.11) */
#include "jwt.h"         /* oc_base64url_encode: a passkey's challenge; oc_jwt_nonce_matches */
#include "oidcrp.h"      /* direct connections (AUTH.md §8.5) */
#include "webstep.h"     /* a local account's second step (AUTH.md §8.6) */
#include "e2e_hpke.h"  /* oc_e2e_wipe */
#include "protocol.h"
#include "ratelimit.h"
#include "mcp.h"
#include "oauth.h"   /* the MCP authorization server (AUTH.md §8.13) */
#include "https_client.h"
#include <netdb.h>
#include "listen.h"
#include "proxyproto.h"
#include "idmap.h"
#include "srccount.h"
#include "relay.h"
#include "callrec.h"
#include "callrec_worker.h"
#include "ioloop.h"
#include "export_worker.h"   /* the export of a video message (ARCH-135) */

#include <mbedtls/sha256.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define OC_NETLOOP_MAX_FD 4096
#define OC_USER_LIST_MAX    512
#define OC_WEBHOOK_LIST_MAX 256
#define OC_REACTION_LIST_MAX 1024
/* Who voted on a poll (REQ-225): at nine bytes an entry, well inside a frame. */
#define OC_POLL_VOTERS_MAX 4096

/* Per-connection pending-output cap. A client that stops reading while the
 * daemon keeps fanning out broadcasts would otherwise grow its output buffer
 * without bound (a single-client memory-exhaustion DoS). At the cap the
 * connection is dropped; nothing is lost because delivery is recoverable via
 * reconnect + backfill. Sized to the ~256MB lean profile (REQ-210/211): even a
 * few hundred simultaneously-backlogged connections stay bounded, while a normal
 * client's buffer is near-empty. */
#define OC_MAX_OUT_BUFFER    (1u << 20)   /* 1 MiB */

/* A reconnect backfill is replayed a slice at a time rather than in one go
 * (ARCH-46): up to OC_BF_SLICE frames per turn, and only while less than
 * OC_BF_SOFT is waiting to be written, so five hundred messages to a slow reader
 * neither stall the loop nor fill the output cap and cost the connection. While
 * one is replaying, every other frame for that connection waits behind it, in
 * order, bounded by the output cap: the replay is ascending and complete before
 * anything newer (PROTOCOL.md §6), exactly as when it went out at once. A client
 * may have a few requests queued; more than OC_BF_QUEUE closes it. */
#define OC_BF_SLICE          64

/* The rest of a turn's bounds (ARCH-22). At most OC_IO_BUDGET events from the
 * I/O threads, OC_RESULT_BUDGET database results and OC_XFER_BUDGET transfer
 * completions are handled per turn, the rest on the next, so a burst of any of
 * them cannot keep the loop from the others. (A connection's reads are bounded
 * on its I/O thread, ioloop.c.) */
#define OC_IO_BUDGET         512
#define OC_IO_THREADS        2
#define OC_RESULT_BUDGET     256
#define OC_XFER_BUDGET       64
/* Call media datagrams relayed per turn. A second of a ten-person call with a
 * screen share at its ceiling is ~800 packets in; this is a sixth of that, so
 * the relay keeps up with a turn every few milliseconds and never holds one. */
#define OC_RELAY_BUDGET      128
#define OC_BF_SOFT           (256u * 1024u)
#define OC_BF_QUEUE          8

/* Per-connection message-send rate limit (REQ-190): a fixed window bounds how
 * fast one authenticated client can create messages (SEND / SEND_REPLY), which
 * the broadcast fan-out would otherwise amplify to every channel member. Excess
 * sends get a non-fatal SEND_RATE_LIMITED and are dropped. Generous for a human
 * (10/s sustained, 30 burst); a tight send loop trips it immediately. The cap
 * is OC_SEND_RATE_MAX (config.h); development mode may change it with
 * OPENCHIME_DEV_SEND_RATE, 0 lifting it, for a fixture that seeds many. */
#define OC_SEND_RATE_WINDOW_MS 3000u

/* The other frames that fan out, bounded the same way, each by what a person
 * could plausibly do. A presence change is always RECORDED; only its broadcast
 * waits past the limit, and then carries whatever the state is by the time it
 * goes, so the last word always reaches everyone. An excess typing signal is
 * dropped -- the next one says the same. An excess reaction or call frame is
 * refused with SEND_RATE_LIMITED. Leaving, declining and ending a call are not
 * limited: each changes the caller's own state once, and refusing one would
 * strand them in a call. */
#define OC_PRESENCE_RATE_MAX   5u
#define OC_PRESENCE_RATE_MS    10000u
#define OC_TYPING_RATE_MAX     3u
#define OC_TYPING_RATE_MS      2000u
#define OC_REACT_RATE_MAX      30u
#define OC_REACT_RATE_MS       10000u
#define OC_CALL_RATE_MAX       60u
#define OC_CALL_RATE_MS        10000u

/* CONN_OPENING: handed to an I/O thread, which is reading any PROXY v2 header
 * and doing the handshake; ESTABLISHED once it reports the connection open. */
typedef enum { CONN_OPENING, CONN_ESTABLISHED } conn_state;

/* Attachment transfer state (REQ-140/141, ARCH-69). A connection carries at most
 * one transfer at a time. Uploads stream client->blob (net-thread writes to the
 * a worker pool (ARCH-69, daemon/xferpool.c) rather than inline, so a slow S3
 * endpoint cannot stall the event loop. At most one blob job per transfer is in
 * flight; while one is, the connection stops being read, so a client cannot
 * outrun the store and the frame buffer cannot grow unbounded. Downloads stream
 * blob->client, paced by output-buffer occupancy so a large file never buffers
 * in full. */
typedef enum {
    XFER_NONE = 0,
    XFER_UP_AWAIT_CREATE,   /* sent ATTACH_CREATE; awaiting the id + storage key */
    XFER_UP_AWAIT_OPEN,     /* asked the pool to open the blob sink */
    XFER_UP_ACTIVE,         /* streaming UPLOAD_CHUNKs into the blob */
    XFER_UP_AWAIT_COMMIT,   /* asked the pool to commit the blob */
    XFER_UP_AWAIT_FINAL,    /* blob committed; awaiting ATTACH_FINALIZE */
    XFER_DOWN_AWAIT_LOOKUP, /* sent ATTACH_LOOKUP; awaiting authz + metadata */
    XFER_DOWN_AWAIT_OPEN,   /* asked the pool to open the blob source */
    XFER_DOWN_ACTIVE,       /* streaming DOWNLOAD_CHUNKs from the blob */
    /* Read-aloud (ARCH-111) reuses this machine: the same lookup, open, pump and
     * backpressure, over a rendering the daemon made rather than a file someone
     * uploaded. `audio` on the transfer says which frames the pump writes.
     * AWAIT_RENDER is the state with no blob yet: the worker is synthesizing. */
    XFER_AUDIO_AWAIT_RENDER,
    /* The export of a video message (ARCH-135) reuses it as read-aloud does:
     * `export` on the transfer says which frames the pump writes, and
     * EXPORT_AWAIT_RENDER is the state with no copy yet. */
    XFER_EXPORT_AWAIT_RENDER
} xfer_state;

typedef struct {
    xfer_state       state;
    uint64_t         attachment_id;
    uint64_t         declared_size;   /* upload: bytes promised by UPLOAD_BEGIN */
    uint64_t         received;        /* upload: bytes streamed so far */
    uint32_t         next_seq;        /* next expected (upload) / next sent (download) */
    oc_blob_writer  *bw;              /* upload sink */
    mbedtls_sha256_context *sha;      /* upload: running digest; with the write job while one is out */
    uint8_t          digest[32];      /* upload: final digest, echoed in UPLOAD_OK */
    oc_blob_reader  *br;              /* download source */
    uint64_t         remaining;       /* download: bytes still to send */
    /* A blob job is with a worker. While set, the handle above belongs to that
     * job and must NOT be released here (xferpool.h), and the connection stops
     * being read so the client cannot outrun the store (ARCH-69). */
    int              in_flight;
    /* DOWNLOAD_INFO fields, stashed from the DB result because it is freed
     * before the blob finishes opening. */
    char            *dl_filename;
    char            *dl_mime;
    uint8_t          dl_sha[32];
    int              dl_have_sha;
    /* Read-aloud: this transfer is a message's speech, not an attachment. */
    int              audio;
    uint64_t         audio_message_id;
    uint32_t         audio_duration_ms;
    /* The export of a video message: this transfer is its playable copy. */
    int              export;
    uint32_t         export_duration_ms;
    /* An image preview (ARCH-137): the rung this transfer sends (0: not a
     * preview), and its dimensions for PREVIEW_INFO; dl_mime is its type. */
    uint8_t          preview;
    uint32_t         pv_w, pv_h;
    /* Which transfer this is: advanced whenever one ends (xfer_reset), stamped
     * on each database job the transfer submits and echoed on its result, so a
     * result is acted on only by the transfer that asked for it. A cancelled
     * upload's create, answered after the next UPLOAD_BEGIN, is otherwise the
     * next upload's (REQ-140); its row stays unlinked, for the storage sweep. */
    uint32_t         gen;
} conn_xfer;

/* A page's post, kept while the writer checks it: what the answer needs. */
typedef struct web_req {
    oc_page_kind kind;
    char redirect_uri[512], nonce[48], username[128], invite[1024];   /* a token's hex, or a demo invite (AUTH.md §8.12) */
    char user_code[16];          /* DEVICE: the code being approved */
    char step[OC_STEP_TICKET_LEN + 1];   /* a second step's: the ticket it is for */
    char rp[256], origin[300];           /* reached on a passkey's trusted name: which */
    int  done;                           /* SIGNIN: just back from setting a new password */
    /* SIGNUP in a demo workspace (AUTH.md §8.12): the visitor's name, and what
     * the page says again if it is shown again. */
    int  demo;
    char name[256], terms[320];
    unsigned left_min;
} web_req;

struct mcp_req;
static void mcp_req_free(struct mcp_req *m);
struct oa_req;
static void oa_req_free(struct oa_req *o);

typedef struct conn_s {
    int          fd;
    uint64_t     conn_id;
    conn_state   state;
    int          did_hello;
    /* The version this session negotiated, from WELCOME. Every post-handshake
     * frame must carry it (PROTOCOL.md §2.1): the field describes the layout the
     * payload is in, so a frame that disagrees cannot be decoded correctly by
     * definition, whatever it happens to parse as. */
    uint16_t     version;
    int          authed;
    uint64_t     user_id;
    uint64_t     session_id;   /* REQ-182: which sessions row this conn uses */
    uint64_t     accepted_ms;  /* when accepted, or last polled a live device code: one
                                * not signed in soon after closes */
    uint64_t     seen_ms;      /* when its session's last_seen_ms was last written */
    int          used;         /* a frame since then: the session is in use */
    char         source[46]; /* peer IP string, for per-source rate limiting */
    char         ws_host[260]; /* a WebSocket peer: the Host its page was served from (webapp.h) */
    uint8_t     *out;       /* growable pending-output buffer (capped, see out_append) */
    size_t       out_cap, out_len, out_sent;
    uint32_t     events;    /* current epoll interest */
    uint64_t     send_win_start; /* fixed-window start for the send rate limit */
    uint32_t     send_count;     /* sends counted in the current window */
    uint32_t     send_rate_max;  /* sends a window allows (send_rate_cap); 0: no cap */
    struct rate_win { uint64_t start; uint32_t count; } presence_rl, typing_rl, react_rl, call_rl, pdm_rl;
    /* CALL_START is answered after the writer makes the call's row, so another
     * start, a join or a leave can come first. Each of them advances the
     * counter, a start carries it (oc_job.gen), and a start's answer puts its
     * starter in the call only while the counter is still its own: a start
     * overtaken before it was answered makes a call nobody is in, which ends
     * at once (CALLS.md §1). */
    uint32_t     call_gen;
    int          presence_deferred;   /* a broadcast is owed once presence_rl allows it */
    uint64_t     audio_win_start;/* the same, for read-aloud requests (ARCH-111) */
    uint32_t     audio_count;
    /* Voice input (ARCH-112): the segment being uploaded, one at a time, and
     * the per-connection segment rate. Kept apart from `xfer` so a segment can
     * arrive while an attachment moves. */
    struct {
        int      active;
        uint32_t id, samples, got, next_seq;
        uint8_t  mode;
        uint64_t channel_id, thread_root;
        uint8_t  idem[OC_IDEM_SIZE];
        int16_t *pcm;
    } stt_up;
    uint64_t     stt_win_start;
    uint32_t     stt_count;
    uint8_t      presence;       /* OC_PRESENCE_ONLINE / _AWAY (per connection) */
    /* The pause's end instant (REQ-278), seeded from AUTH_OK and refreshed when
     * the user sets one. Held here rather than read from the database because
     * this thread has none (ARCH-66/67), and presence — the thing it rides
     * beside — already lives in exactly this memory. */
    uint64_t     dnd_until_ms;
    /* The recurring schedule (REQ-136), cached here for the same reason and
     * refreshed from the same places. Other people's DND badge is computed from
     * BOTH halves: without this one, a colleague inside their quiet hours showed
     * as ordinarily interruptible, which is the case the badge exists for.
     *
     * `sc_tz_offset_min` is users.tz_offset_min (ARCH-103) — the same column the
     * push query reads — so delivery and the badge cannot disagree about what
     * time it is for someone. */
    uint8_t         sc_mode;
    int16_t         sc_tz_offset_min;
    uint16_t        sc_start_min, sc_end_min;
    oc_schedule_day sc_days[OC_SCHEDULE_DAYS];
    uint8_t         sc_n_days;
    /* The DND bit this user was last ANNOUNCED as. A schedule boundary passes
     * with no event to hang a fan-out on, so the tick compares against this and
     * sends only on a change — a quiet box stays quiet. */
    uint8_t      dnd_announced;
    conn_xfer    xfer;           /* in-flight attachment transfer, if any */
    /* HTTP mode (ARCH-32/54): a connection that did not negotiate the oc/1 ALPN
     * is a webhook/HTTP client, not a binary-protocol peer; its I/O thread parses
     * the request. `http_pending` marks it as awaiting a webhook-post result. */
    int          http;
    int          http_pending;
    struct web_req *web;         /* a sign-in page's post awaiting its check (AUTH.md §8.10) */
    struct mcp_req *mcp;         /* an MCP request awaiting the writer (docs/details/MCP.md) */
    struct oa_req *oa;           /* an OAuth request awaiting the writer (AUTH.md §8.13) */
    int          groups_sent;    /* this session's groups have followed its user list (REQ-307) */
    /* The indexes (below): where this connection sits in the live list, its
     * neighbours among its user's connections once authenticated, and the last
     * fan-out that reached it, so a member listed twice is written to once. */
    size_t       live_idx;
    int          src_counted;     /* counted in the per-source index under `source` */
    struct conn_s *u_next, *u_prev;
    int          u_linked;
    uint64_t     fan_gen;
    /* The wire is the I/O thread's (ioloop.h). What the loop keeps: how many
     * bytes it has handed over to be written and how many the thread has
     * reported written, whose difference is what is still waiting; whether it
     * has asked the thread to stop reading; and frames that arrived while the
     * drain was paused behind a blob job, oldest first, with the one being
     * handled, whose payload views point into it. */
    uint64_t     sent_total, written_total;
    int          read_paused;
    oc_io_event *fq_head, *fq_tail, *fq_cur;
    /* Backfill being replayed (OC_BF_SLICE): its results, oldest first, the
     * head part-sent at bf_phase/bf_i; and, while any is, the bytes of every
     * other frame for this connection, held in order behind it. */
    oc_dbres    *bf[OC_BF_QUEUE];
    int          bf_n, bf_pumping;
    size_t       bf_phase, bf_i;
    uint8_t     *dq;
    size_t       dq_len, dq_cap;
    /* A test harness's SYNC waiting (test hooks): its token, answered with
     * SYNC_DONE once the connection's earlier work is done (sync_try). */
    uint64_t     sync_token;
    uint8_t      sync_pending;
} conn;

/* Scratch for encoding one outgoing frame; net thread only, so a single static
 * buffer is safe and avoids per-send allocation (bodies can be ~64KB). */
static __thread uint8_t *g_enc;   /* OC_MAX_FRAME_SIZE, the loop's own (see below) */
/* A SECOND such buffer, for the one frame that differs per recipient: a thread
 * reply carries whether the peer being written to is in the thread (REQ-061), so
 * the fan-out holds both encodings at once and sends whichever matches. Two
 * buffers rather than an encode per member, because the field is a boolean. */
static __thread uint8_t *g_enc_participant;
/* Scheduled-send sweep state (REQ-224, ARCH-102). `more` is set by the result
 * path when a send arrives with no connection behind it — that is one the sweep
 * fired, and there may be another right behind it. */
static __thread uint64_t g_last_sched_ms;
static __thread int      g_sched_more;
static __thread uint64_t g_next_conn_id = 1;

/* Attachment blob store + the upload size cap (ARCH-70). Set once at the top of
 * oc_netloop_run; the loop is single-threaded so file-scope state is safe, as
 * with g_enc/g_next_conn_id. */
static __thread oc_blobstore *g_blobs;
static __thread oc_xferpool  *g_xfers;   /* blob I/O off the net thread (ARCH-69) */
/* The summary worker (ARCH-116): NULL when summaries are off. */
static oc_sum_worker *g_sum;
/* The export of a video message (ARCH-135): the codecs, injected before the
 * loop starts (a daemon built with EXPORT=1 passes the real ones, a test a
 * stub), and the worker, which exists only when the operator turned export on.
 * A request whose video is being exported waits here for the worker's answer;
 * a copy just made is kept a while, by key, so a request between the worker's
 * answer and its cache row is served rather than exported again. */
static const oc_export_codecs *g_export_codecs;
static __thread oc_export_worker *g_export;
static __thread oc_callrec_worker *g_callrec;   /* makes stopped recordings (CALLS.md §8) */
static __thread int g_callrec_fd = -1;          /* its eventfd, in the loop's epoll */
typedef struct export_wait { uint64_t req_id, conn_id, attachment_id; struct export_wait *next; } export_wait;
static __thread export_wait *g_export_waits;
static __thread uint64_t g_export_req_seq;
#define EXPORT_FRESH_MS 60000u
typedef struct export_fresh {
    uint64_t attachment_id, bytes, at_ms;
    uint32_t duration_ms;
    char     key[OC_EXPORT_KEY_MAX];
    struct export_fresh *next;
} export_fresh;
static __thread export_fresh *g_export_fresh;
#ifdef OC_TTS
/* Read-aloud (ARCH-111): the render worker and the engine it runs. The engine is
 * injected before the loop starts (a daemon built with read-aloud passes the
 * voice model; a test passes a stub), and the worker exists only when the
 * operator left the feature on. */
static const oc_tts_engine *g_tts_engine;
static __thread oc_tts_worker       *g_tts;
/* Renders in flight, so two listeners asking for the same message at the same
 * moment cost one render: the first submits, the rest wait on the same handle. */
typedef struct tts_wait {
    uint8_t          handle[32];
    uint64_t         conn_id, message_id;
    struct tts_wait *next;
} tts_wait;
static __thread tts_wait *g_tts_waits;
static __thread uint64_t  g_tts_req_seq;
/* Renderings just finished, whose rows are on their way to the database. The
 * blob is already written when the worker reports, but the row that says so
 * commits later -- as much later as the writer's queue is deep -- and a lookup in
 * between would miss it and pay for a second render. So each is kept here, and
 * served from, until no lookup can miss it: past the writer's word that its row
 * is written (OC_RES_TTS_STORED), and past the answer to every lookup sent before
 * that word -- a reader may have looked just before the row went in and answer
 * just after. Every one, however many are waiting: the window is closed, not
 * narrowed. Bounded by the renders the writer has yet to store, and the lookups
 * still out. */
typedef struct tts_fresh {
    uint8_t  handle[32];
    char     key[OC_TTS_KEY_MAX];
    uint64_t bytes;
    uint32_t duration_ms;
    int      stored;           /* its row is written... */
    uint64_t release_seq;      /* ...and lookups up to this one could not see it */
    struct tts_fresh *next;
} tts_fresh;
static __thread tts_fresh *g_tts_fresh;
/* Lookups (TTS_LOOKUP, TTS_PREVIEW) by the count each was sent with, and those
 * not yet answered. */
static __thread uint64_t  g_tts_lookup_seq;
static __thread uint64_t *g_tts_out;
static __thread size_t    g_n_tts_out, g_cap_tts_out;

/* Let go of every stored rendering whose lookups have all been answered. */
static void tts_fresh_prune(void) {
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < g_n_tts_out; i++) if (g_tts_out[i] < oldest) oldest = g_tts_out[i];
    for (tts_fresh **link = &g_tts_fresh; *link; ) {
        tts_fresh *f = *link;
        if (f->stored && f->release_seq < oldest) { *link = f->next; free(f); continue; }
        link = &f->next;
    }
}
static void tts_lookup_sent(oc_job *j) {
    j->tts_seq = ++g_tts_lookup_seq;
    if (g_n_tts_out == g_cap_tts_out) {
        size_t nc = g_cap_tts_out ? g_cap_tts_out * 2 : 16;
        uint64_t *na = realloc(g_tts_out, nc * sizeof *na);
        if (!na) return;            /* untracked: its entry may go early, and it renders again */
        g_tts_out = na; g_cap_tts_out = nc;
    }
    g_tts_out[g_n_tts_out++] = j->tts_seq;
}
static void tts_lookup_answered(uint64_t seq) {
    for (size_t i = 0; i < g_n_tts_out; i++)
        if (g_tts_out[i] == seq) { g_tts_out[i] = g_tts_out[--g_n_tts_out]; break; }
    tts_fresh_prune();
}
static void tts_drop_waiters(uint64_t conn_id);
#endif
static void export_drop_waiters(uint64_t conn_id);
#ifdef OC_STT
/* Voice input (ARCH-112): the recognizer and its worker, injected as read-aloud's
 * are. A segment, once wholly received, is checked (STT_PREP, a read job), then
 * recognized, then -- in free talk -- posted through the ordinary send path; this
 * list holds it through those stages, in the order segments arrived, which is the
 * order every stage answers in. */
static const oc_stt_engine *g_stt_engine;
static __thread oc_stt_worker       *g_stt;
enum { STT_AT_PREP, STT_AT_WORKER, STT_AT_POST };
typedef struct stt_pend {
    uint64_t         req, conn_id;
    uint32_t         segment_id;
    uint8_t          mode;
    uint64_t         channel_id, thread_root;
    uint8_t          idem[OC_IDEM_SIZE];
    int16_t         *pcm;          /* until the worker takes it */
    size_t           samples;
    char           **names;        /* the conversation's members, for mentions */
    size_t           n_names;
    char            *text;         /* STT_AT_POST: the words being posted */
    int              stage;
    struct stt_pend *next;
} stt_pend;
static __thread stt_pend *g_stt_pend;
static __thread uint64_t  g_stt_req_seq;
/* Segments one connection may have waiting to be answered. */
#define OC_STT_WAIT_MAX 4
static void stt_drop_conn(uint64_t conn_id);
#endif
/* Storage maintenance (ARCH-78): policy, the last free-space sample, and when
 * the pass last ran. The sample is refreshed by the pass and read by the upload
 * admission check, so a refusal never costs a statvfs on the hot path. */
static __thread oc_storage_policy g_spol;
static __thread oc_storage_stats  g_sstat;
static __thread uint64_t          g_last_maint_ms;
static __thread char              g_blob_dir[1024];
static __thread uint64_t      g_max_attach = OC_MAX_ATTACHMENT_SIZE;
static __thread uint64_t      g_max_video  = 0;   /* OPENCHIME_MAX_VIDEO_SIZE, set at startup (REQ-164) */

/* Per-webhook-token rate limit for the incoming-webhook endpoint (REQ-170). A
 * fixed window keyed by the token, so one noisy integration can't flood a
 * channel. Created in oc_netloop_run. */
static __thread oc_ratelimit *g_webhook_rl;
static __thread oc_ratelimit *g_proof_rl;   /* /enroll-proof, per caller */
static __thread oc_ratelimit *g_mcp_fail_rl; /* /mcp, failed sign-ins per source */
static __thread oc_ratelimit *g_oa_reg_rl;   /* /oauth/register, registrations per source */
static __thread oc_ratelimit *g_oa_begin_rl; /* /oauth/authorize, requests begun per source */
/* Device codes (AUTH.md §8.11): the pending requests, and how often one source
 * may look a code up on the /device page -- a guessed code is the attack. */
static __thread oc_devcodes  *g_devcodes;
/* Direct connections (AUTH.md §8.5): set before serving. */
static struct oc_oidcrp  *g_rp;
static oc_oidc_connect    g_direct[OC_OIDC_MAX_CONNECT];
static int                g_n_direct;
static int  direct_index(const uint8_t *s, size_t n);                                   /* fwd */
static void handle_auth_begin_direct(struct conn_s *c, const oc_auth_begin *b, int idx); /* fwd */
static __thread oc_websteps  *g_websteps;
static __thread oc_ratelimit *g_device_rl;
#define OC_DEVICE_LOOKUPS_MAX    10u
#define OC_DEVICE_LOOKUPS_WINDOW 60000u
static uint64_t g_device_ttl_ms;
static unsigned g_device_interval_s;
void oc_netloop_set_device_ttl_ms(uint64_t ms) { __atomic_store_n(&g_device_ttl_ms, ms, __ATOMIC_RELAXED); }
void oc_netloop_set_device_interval_s(unsigned s) { __atomic_store_n(&g_device_interval_s, s, __ATOMIC_RELAXED); }
#define OC_WEBHOOK_RATE_MAX     60u
#define OC_WEBHOOK_RATE_WINDOW  60000u
/* Address proofs per caller a minute (AUTH.md §3.6). Central asks once a minute
 * at most for a workspace, so a few is generous; each one costs a signature. */
#define OC_PROOF_RATE_MAX       5u
#define OC_PROOF_RATE_WINDOW    60000u

/* Release any transfer state on a connection and reset it. A still-open upload
 * writer is aborted (its staged bytes discarded), so an interrupted upload never
 * publishes a partial blob.
 *
 * Two rules make this safe now that blob I/O is asynchronous (ARCH-69):
 *
 *   1. If a job is in flight, the handle belongs to that job, not to us. The
 *      completion path finds the connection gone and releases it there.
 *      Aborting it here would be a double free — this is the sharp edge of the
 *      whole change, and it is why `in_flight` exists.
 *   2. Otherwise we own the handle, but must not release it inline: put_abort
 *      and get_close can both block on an S3 round trip, which is exactly what
 *      this work exists to keep off the net thread. So it goes to the pool as a
 *      fire-and-forget job (conn_id 0), which runs it and frees it with no
 *      result coming back. */
static void xfer_reset(conn_xfer *x) {
    if (!x->in_flight) {
        if (x->bw) {
            oc_xfer_job *j = oc_xfer_job_new(OC_XFER_ABORT, 0);
            if (j) { j->bw = x->bw; oc_xferpool_submit(g_xfers, j); }
        }
        if (x->br) {
            oc_xfer_job *j = oc_xfer_job_new(OC_XFER_CLOSE, 0);
            if (j) { j->br = x->br; oc_xferpool_submit(g_xfers, j); }
        }
    }
    x->bw = NULL;
    x->br = NULL;
    if (x->sha) { mbedtls_sha256_free(x->sha); free(x->sha); x->sha = NULL; }
    free(x->dl_filename);
    free(x->dl_mime);

    /* `in_flight` must SURVIVE the reset. It describes the connection, not the
     * transfer: a job is still out with a worker, and the memset below would
     * otherwise report the connection as idle. It would then un-pause, accept a
     * new UPLOAD_BEGIN, and put a second operation in flight — breaking the
     * one-op-per-transfer rule the whole design rests on, and ending in a
     * double abort of the same handle. Keeping the flag set holds the
     * connection paused until the outstanding completion lands, which then
     * clears it. */
    int outstanding = x->in_flight;
    uint32_t gen = x->gen;
    memset(x, 0, sizeof *x);
    x->in_flight = outstanding;
    x->gen = gen + 1;          /* whatever the ended transfer still has out is now stale */
}

/* Submit a job on behalf of the connection's transfer, and ask whether a result
 * answers the transfer now in progress (conn_xfer.gen). */
static void xfer_submit(oc_dbwriter *dbw, const conn_xfer *x, oc_job *j) {
    j->gen = x->gen;
    oc_dbwriter_submit(dbw, j);
}
static int xfer_current(const conn_xfer *x, const oc_dbres *r) { return r->gen == x->gen; }

static uint64_t g_clock_ahead_ms;   /* a test's advance of the loop's clock (netloop.h) */
void oc_netloop_advance_clock_ms(uint64_t ms) {
    if (ms) __atomic_add_fetch(&g_clock_ahead_ms, ms, __ATOMIC_RELAXED);
    else    __atomic_store_n(&g_clock_ahead_ms, 0, __ATOMIC_RELAXED);
}

static uint64_t now_ms(void) {
    return oc_clock_wall_ms() + __atomic_load_n(&g_clock_ahead_ms, __ATOMIC_RELAXED);
}

/* --- Turn statistics (netloop.h) ------------------------------------------ */

static oc_netloop_stats g_stats;

static uint64_t mono_us(void) {
    return oc_clock_real_ns() / 1000u;                 /* how long a turn really took */
}

/* Four buckets to each doubling: the octave from the highest set bit, the
 * quarter from the two bits below it. 0 and 1 µs share bucket 0. */
static unsigned hist_bucket(uint64_t us) {
    if (us < 2) return 0;
    unsigned oct = 63u - (unsigned)__builtin_clzll(us);
    unsigned quarter = (unsigned)((us >> (oct >= 2 ? oct - 2 : 0)) & 3u);
    if (oct < 2) quarter = (unsigned)((us << (2 - oct)) & 3u);
    unsigned b = oct * 4u + quarter;
    return b < OC_NETLOOP_HIST_BUCKETS ? b : OC_NETLOOP_HIST_BUCKETS - 1;
}

/* The smallest duration that lands in the bucket above `b`. */
static uint64_t hist_upper_us(unsigned b) {
    unsigned oct = (b + 1) / 4, quarter = (b + 1) % 4;
    if (oct >= 63) return UINT64_MAX;
    return (4ull + quarter) << oct >> 2;
}

static void stats_turn(uint64_t us) {
    __atomic_add_fetch(&g_stats.turns, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_stats.turn_hist[hist_bucket(us)], 1, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&g_stats.turn_max_us, __ATOMIC_RELAXED);
    if (us > mx) __atomic_store_n(&g_stats.turn_max_us, us, __ATOMIC_RELAXED);
}

void oc_netloop_stats_get(oc_netloop_stats *out) {
    out->turns       = __atomic_load_n(&g_stats.turns, __ATOMIC_RELAXED);
    out->turn_max_us = __atomic_load_n(&g_stats.turn_max_us, __ATOMIC_RELAXED);
    out->results     = __atomic_load_n(&g_stats.results, __ATOMIC_RELAXED);
    out->bytes_read  = __atomic_load_n(&g_stats.bytes_read, __ATOMIC_RELAXED);
    out->turn_read_max = __atomic_load_n(&g_stats.turn_read_max, __ATOMIC_RELAXED);
    out->live_visits   = __atomic_load_n(&g_stats.live_visits, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < OC_NETLOOP_HIST_BUCKETS; i++)
        out->turn_hist[i] = __atomic_load_n(&g_stats.turn_hist[i], __ATOMIC_RELAXED);
}

void oc_netloop_stats_note_read(uint64_t bytes, uint64_t conn_id) {
    (void)conn_id;
    __atomic_add_fetch(&g_stats.bytes_read, bytes, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&g_stats.turn_read_max, __ATOMIC_RELAXED);
    while (bytes > mx &&
           !__atomic_compare_exchange_n(&g_stats.turn_read_max, &mx, bytes, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

void oc_netloop_stats_reset(void) {
    __atomic_store_n(&g_stats.turns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.turn_max_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.results, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.bytes_read, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.turn_read_max, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.live_visits, 0, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < OC_NETLOOP_HIST_BUCKETS; i++)
        __atomic_store_n(&g_stats.turn_hist[i], 0, __ATOMIC_RELAXED);
}

uint64_t oc_netloop_stats_pct_us(const oc_netloop_stats *s, double pct) {
    uint64_t total = 0;
    for (unsigned i = 0; i < OC_NETLOOP_HIST_BUCKETS; i++) total += s->turn_hist[i];
    if (!total) return 0;
    uint64_t want = (uint64_t)((double)total * pct / 100.0 + 0.5);
    if (want < 1) want = 1;
    uint64_t seen = 0;
    for (unsigned i = 0; i < OC_NETLOOP_HIST_BUCKETS; i++) {
        seen += s->turn_hist[i];
        if (seen >= want) {
            uint64_t up = hist_upper_us(i);
            return up > s->turn_max_us && s->turn_max_us ? s->turn_max_us : up;
        }
    }
    return s->turn_max_us;
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return (fl < 0) ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* A wire slice as a heap C string, empty rather than NULL for an absent value.
 * An empty string is what the profile columns want: the caller cleared the
 * field, which is a thing they did, and binding NULL would instead leave the
 * old value in place on an UPDATE that names the column. */
static char *slice_dup(oc_slice s) {
    return s.len ? strndup((const char *)s.ptr, s.len) : strdup("");
}

/* Fixed-window send rate limit (REQ-190). Returns 1 if this send is within
 * budget for the current window, 0 if the cap is exceeded. */
static int send_rate_ok(conn *c) {
    if (c->send_rate_max == 0) return 1;   /* development mode, OPENCHIME_DEV_SEND_RATE=0 */
    uint64_t now = now_ms();
    if (now - c->send_win_start >= OC_SEND_RATE_WINDOW_MS) {
        c->send_win_start = now;
        c->send_count = 0;
    }
    c->send_count++;
    return c->send_count <= c->send_rate_max;
}

/* One more event in a fixed window: 1 within `max` per `window_ms`, else 0. */
static int win_ok(struct rate_win *w, uint32_t max, uint32_t window_ms) {
    uint64_t now = now_ms();
    if (now - w->start >= window_ms) { w->start = now; w->count = 0; }
    return ++w->count <= max;
}

/* --- Outgoing buffer ---------------------------------------------------- */

/* A frame for a connection whose backfill is still replaying: held behind it. */
static int defer_append(conn *c, const uint8_t *buf, size_t len) {
    if (c->dq_len + len > OC_MAX_OUT_BUFFER) return -1;
    if (c->dq_len + len > c->dq_cap) {
        size_t ncap = c->dq_cap ? c->dq_cap : 4096;
        while (ncap < c->dq_len + len) ncap *= 2;
        uint8_t *g = realloc(c->dq, ncap);
        if (!g) return -1;
        c->dq = g;
        c->dq_cap = ncap;
    }
    memcpy(c->dq + c->dq_len, buf, len);
    c->dq_len += len;
    return 0;
}

static int out_append(conn *c, const uint8_t *buf, size_t len) {
    if ((c->bf_n || c->dq_len) && !c->bf_pumping) return defer_append(c, buf, len);
    if (c->out_sent > 0) {                       /* drop the already-sent prefix */
        size_t rem = c->out_len - c->out_sent;
        if (rem) memmove(c->out, c->out + c->out_sent, rem);
        c->out_len = rem;
        c->out_sent = 0;
    }
    /* Bound the backlog -- what is staged here and what waits on the I/O thread
     * together: a stuck or malicious reader cannot grow it without limit. Over
     * the cap, fail; send_bytes then drops the connection. */
    if (c->out_len + len + (c->sent_total - c->written_total) > OC_MAX_OUT_BUFFER) return -1;
    if (c->out_len + len > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap : 2048;
        while (ncap < c->out_len + len) ncap *= 2;
        uint8_t *g = realloc(c->out, ncap);
        if (!g) return -1;
        c->out = g;
        c->out_cap = ncap;
    }
    memcpy(c->out + c->out_len, buf, len);
    c->out_len += len;
    return 0;
}

/* --- Indexes (ARCH-22) ----------------------------------------------------
 *
 * The connection table is indexed by file descriptor, which is what an epoll
 * event names. Everything else used to be found by walking all of its slots:
 * a connection by its id for every result, a user's connections for presence
 * and do-not-disturb, a conversation's members for every fan-out -- each a pass
 * over OC_NETLOOP_MAX_FD whether ten people were connected or four thousand.
 * These three answer the same questions in time proportional to the answer.
 *
 *   by id      conn_id -> connection. Ids are never reused, so a result for a
 *              connection that has gone finds nothing rather than a stranger.
 *   by user    user_id -> that user's authenticated connections, a list
 *              threaded through the connections themselves; linked at AUTH_OK,
 *              unlinked at close.
 *   by source  peer address -> how many connections it holds, for the per-address
 *              cap; counted from accept (or from the forwarder's header) to close.
 *   live       every connection, in a dense array. A close leaves a hole rather
 *              than moving another connection into it, so a walk that closes a
 *              connection part-way sees every other one exactly once; the holes
 *              are closed up between turns, when nothing is walking.
 *
 * Each belongs to the loop that built it, and a loop is a thread: the test
 * suites run a second loop beside the first, so these are per thread rather
 * than per process. */
static __thread oc_idmap g_by_id;
static __thread oc_idmap g_by_user;
static __thread conn   **g_live;
static __thread size_t   g_nlive;
#define OC_LIVE_CAP (2 * OC_NETLOOP_MAX_FD)

/* A walk of every connection that something arriving causes -- a fan-out, a
 * newcomer's snapshot -- goes through LIVE_EACH, which counts the connections it
 * will examine (the stats' live_visits), so a test can hold an event to the walks
 * it should make, by count rather than by time (ARCH-22). The sweeps that run on
 * every turn whatever arrives walk the list plainly. */
static void live_note_walk(void) { __atomic_add_fetch(&g_stats.live_visits, g_nlive, __ATOMIC_RELAXED); }
#define LIVE_EACH(i) for (size_t i = (live_note_walk(), 0); i < g_nlive; i++)
static __thread uint64_t g_fan_gen;

static __thread oc_srccount g_by_src;

/* Connections from `src`: a lookup, not a walk. An empty address is nobody's. */
static int conns_from_ip(conn **conns, const char *src) {
    (void)conns;
    return oc_srccount_get(&g_by_src, src);
}

/* Sized at twice the most connections the loop holds, so an increment always
 * finds room (srccount.h). */
static void src_count_add(conn *c) {
    if (c->src_counted || !c->source[0]) return;
    if (oc_srccount_inc(&g_by_src, c->source) > 0) c->src_counted = 1;
}

static void src_count_del(conn *c) {
    if (!c->src_counted) return;
    oc_srccount_dec(&g_by_src, c->source);
    c->src_counted = 0;
}
static __thread int       g_presence_deferred;   /* some connection owes a broadcast */

static void live_compact(void) {
    size_t k = 0;
    for (size_t i = 0; i < g_nlive; i++)
        if (g_live[i]) { g_live[k] = g_live[i]; g_live[k]->live_idx = k; k++; }
    g_nlive = k;
}

/* Called only from accept, never inside a walk, which is what makes compacting
 * here safe. There are at most OC_NETLOOP_MAX_FD connections, so a compacted
 * list always has room. */
static __thread oc_netloop_view *g_view;   /* this loop's, or NULL (netloop.h) */

static int index_add(conn *c) {
    if (g_nlive == OC_LIVE_CAP) live_compact();
    if (g_nlive == OC_LIVE_CAP || oc_idmap_put(&g_by_id, c->conn_id, c) != 0) return -1;
    c->live_idx = g_nlive;
    g_live[g_nlive++] = c;
    src_count_add(c);
    if (g_view) __atomic_add_fetch(&g_view->open_conns, 1, __ATOMIC_RELEASE);
    return 0;
}

static conn *user_head(uint64_t uid) { return oc_idmap_get(&g_by_user, uid); }

static void user_unlink(conn *c) {
    if (!c->u_linked) return;
    if (c->u_prev) c->u_prev->u_next = c->u_next;
    else if (c->u_next) oc_idmap_put(&g_by_user, c->user_id, c->u_next);
    else oc_idmap_del(&g_by_user, c->user_id);
    if (c->u_next) c->u_next->u_prev = c->u_prev;
    c->u_next = c->u_prev = NULL;
    c->u_linked = 0;
}

static void user_link(conn *c) {
    if (c->u_linked) return;
    conn *head = user_head(c->user_id);
    c->u_prev = NULL;
    c->u_next = head;
    if (head) head->u_prev = c;
    if (oc_idmap_put(&g_by_user, c->user_id, c) != 0) {   /* cannot happen: fewer users than slots */
        if (head) head->u_prev = NULL;
        c->u_next = NULL;
        return;
    }
    c->u_linked = 1;
}

static void index_remove(conn *c) {
    if (g_view) __atomic_sub_fetch(&g_view->open_conns, 1, __ATOMIC_RELEASE);
    src_count_del(c);
    user_unlink(c);
    oc_idmap_del(&g_by_id, c->conn_id);
    if (c->live_idx < g_nlive && g_live[c->live_idx] == c) g_live[c->live_idx] = NULL;
}

static __thread oc_ioloop *g_io;                 /* this loop's I/O threads */

#ifdef OC_NETLOOP_SEAM
/* The test seam (netloop.h, oc_netloop_test_*): while one runs, there are no
 * I/O threads, and what would be handed to them is kept for the caller. */
static __thread struct oc_netloop_test *g_seam;
static int seam_capture(conn *c, const uint8_t *buf, size_t n);
static void seam_closed(const conn *c);
#endif

/* Hand what is staged to the connection's I/O thread, which writes it in order
 * after everything handed before. 1, or -1 if it could not be handed over. */
static int flush_out(conn *c) {
    size_t n = c->out_len - c->out_sent;
    if (n) {
#ifdef OC_NETLOOP_SEAM
        if (g_seam) {
            if (seam_capture(c, c->out + c->out_sent, n) != 0) return -1;
        } else
#endif
        if (oc_ioloop_send(g_io, c->conn_id, c->fd, c->out + c->out_sent, n, 0) != 0) return -1;
        c->sent_total += n;
    }
    c->out_len = c->out_sent = 0;
    return 1;
}

/* Bytes waiting to be written: staged here, and with the I/O thread. */
static size_t pending_out(const conn *c) {
    return (c->out_len - c->out_sent) + (size_t)(c->sent_total - c->written_total);
}

/* Reading follows the drain: while a blob job is in flight the connection is
 * not read, so a client cannot outrun the store (ARCH-69). The I/O thread is
 * told when that changes. */
static void update_interest(int ep, conn *c) {
    (void)ep;
    int want = c->xfer.in_flight ? 1 : 0;
    if (want == c->read_paused || c->state != CONN_ESTABLISHED) return;
#ifdef OC_NETLOOP_SEAM
    if (!g_seam)
#endif
    oc_ioloop_pause(g_io, c->conn_id, c->fd, want);
    c->read_paused = want;
}

static int backfill_pump(conn *c);

/* Broadcast that a user has gone offline if the just-closed connection was their
 * last one (REQ-120). Defined below; declared here for conn_close. */
static void presence_offline_if_gone(int ep, conn **conns, uint64_t user_id);
/* Drop a closed connection from any audio call it was in (REQ-152). Defined
 * below; declared here for conn_close. */
static void call_conn_closed(int ep, conn **conns, uint64_t conn_id);
static void sum_conn_closed(uint64_t conn_id);
/* A closed connection's private DMs wait for its session to come back
 * (PRIVATE-DM.md). Defined below; declared here for conn_close. */
static void pdm_conn_closed(int ep, conn **conns, uint64_t conn_id, uint64_t user_id);
/* Append + flush to a connection (closes it on error). Defined below; declared
 * here for the call roster helpers. */
static void send_bytes(int ep, conn **conns, int fd, const uint8_t *buf, size_t len);

/* Write `buf` to every connection of every listed member except `except_uid`
 * (0: nobody excepted), each connection once however often its user is listed.
 * A write that fails closes that connection; the walk takes its successor first,
 * and a close frees only the connection it closes. */
/* A live encrypted DM's two devices, while a result about it is delivered
 * (deliver_result): its fan-out reaches them only (PRIVATE-DM.md). */
struct pdm_s;
static __thread const struct pdm_s *g_fan_only;
static int pdm_conn_bound(const struct pdm_s *d, uint64_t conn_id);

static void fanout_members(int ep, conn **conns, const uint64_t *m, size_t n,
                           uint64_t except_uid, const uint8_t *buf, size_t len) {
    uint64_t gen = ++g_fan_gen;
    for (size_t i = 0; i < n; i++) {
        if (except_uid && m[i] == except_uid) continue;
        for (conn *c = user_head(m[i]), *next; c; c = next) {
            next = c->u_next;
            if (c->fan_gen == gen) continue;
            if (g_fan_only && !pdm_conn_bound(g_fan_only, c->conn_id)) continue;
            c->fan_gen = gen;
            send_bytes(ep, conns, c->fd, buf, len);
        }
    }
}

/* A parent's THREAD_META to every member, after a reply to it was posted or
 * deleted (REQ-060): the count, the last reply's time and the repliers, so an
 * open transcript keeps them without a reload. */
static void fanout_thread_meta(int ep, conn **conns, const oc_dbres *r) {
    if (!r->parent_id) return;
    oc_thread_meta tm = { .message_id = r->parent_id, .reply_count = r->reply_count,
                          .last_reply_at = r->thread_last_reply_at, .n_repliers = r->n_repliers };
    memcpy(tm.repliers, r->repliers, sizeof tm.repliers);
    oc_wbuf w;
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    if (oc_encode_thread_meta(&w, OC_PROTOCOL_VERSION, &tm) == OC_OK)
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, w.len);
}

/* Encode one action entry (REQ-058, ARCH-115) into `w`. */
static int encode_action_entry(oc_wbuf *w, const struct oc_replay_action *a) {
    oc_action ac = { a->message_id, a->channel_id, a->actor_id,
                     oc_slice_str(a->actor_name ? a->actor_name : ""), a->text_start, a->text_len };
    return oc_encode_action(w, OC_PROTOCOL_VERSION, &ac) == OC_OK;
}

/* A result's actions, to its members, right behind the frame they describe:
 * BROADCAST, THREAD_REPLY, MSG_EDITED or MSG_RESTORED (REQ-058). The array is
 * the one the replays read, so live and reloaded state come from the same rows. */
static void fanout_actions(int ep, conn **conns, const oc_dbres *r) {
    for (size_t i = 0; i < r->n_ract; i++) {
        oc_wbuf w;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (!encode_action_entry(&w, &r->ract[i])) break;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, w.len);
    }
}

/* Encode one poll entry (REQ-225) into `w`. Without `mine`, the selection is
 * left out (OC_POLL_HAS_MINE cleared): the frame is going to the whole
 * conversation, and nobody's choice belongs on it. */
static int encode_poll_entry(oc_wbuf *w, const struct oc_replay_poll *e, int mine) {
    oc_poll_msg m;
    memset(&m, 0, sizeof m);
    m.message_id = e->message_id;
    m.channel_id = e->channel_id;
    m.flags = mine ? e->flags : (uint8_t)(e->flags & ~OC_POLL_HAS_MINE);
    m.close_at_ms = e->close_at_ms;
    m.voters = e->voters;
    m.mine = mine ? e->mine : 0;
    m.n_options = e->n_options;
    for (uint8_t i = 0; i < e->n_options; i++) {
        m.options[i].label = oc_slice_str(e->labels[i] ? e->labels[i] : "");
        m.options[i].count = e->counts[i];
    }
    return oc_encode_poll(w, OC_PROTOCOL_VERSION, &m) == OC_OK;
}

/* A result's polls, to its members, after the ACTION of the message they
 * belong to, so the action pairing a client relies on is undisturbed. */
static void fanout_polls(int ep, conn **conns, const oc_dbres *r) {
    for (size_t i = 0; i < r->n_rpoll; i++) {
        oc_wbuf w;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (!encode_poll_entry(&w, &r->rpoll[i], 0)) break;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, w.len);
    }
}

/* Encode one to-do entry: a TODO frame for its range of the list's tasks. */
static int encode_todo_entry(oc_wbuf *w, const struct oc_replay_todo *e) {
    static oc_todo_msg m;
    memset(&m, 0, sizeof m);
    m.message_id = e->message_id;
    m.channel_id = e->channel_id;
    m.author_id = e->author_id;
    m.title = oc_slice_str(e->title ? e->title : "");
    m.total = e->total;
    m.first = e->first;
    m.n = e->n;
    for (uint8_t i = 0; i < e->n; i++) {
        m.tasks[i].name = oc_slice_str(e->tasks[i].name ? e->tasks[i].name : "");
        m.tasks[i].description = oc_slice_str(e->tasks[i].desc ? e->tasks[i].desc : "");
        m.tasks[i].done = e->tasks[i].done;
        m.tasks[i].done_by = e->tasks[i].done_by;
        m.tasks[i].done_at_ms = e->tasks[i].done_at_ms;
    }
    return oc_encode_todo(w, OC_PROTOCOL_VERSION, &m) == OC_OK;
}

/* A result's to-do lists, to its members, after its polls. */
static void fanout_todos(int ep, conn **conns, const oc_dbres *r) {
    for (size_t i = 0; i < r->n_rtodo; i++) {
        oc_wbuf w;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (!encode_todo_entry(&w, &r->rtodo[i])) break;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, w.len);
    }
}

/* Write `buf` to every connection `uid` holds but the one `except_conn` names. */
static void send_to_user(int ep, conn **conns, uint64_t uid, uint64_t except_conn,
                         const uint8_t *buf, size_t len) {
    for (conn *c = user_head(uid), *next; c; c = next) {
        next = c->u_next;
        if (c->conn_id != except_conn) send_bytes(ep, conns, c->fd, buf, len);
    }
}

/* Write `buf` to every authenticated connection. */
static void send_to_all_authed(int ep, conn **conns, const uint8_t *buf, size_t len) {
    LIVE_EACH(i)
        if (g_live[i] && g_live[i]->authed) send_bytes(ep, conns, g_live[i]->fd, buf, len);
}

static void conn_close(int ep, conn **conns, int fd) {
    conn *c = conns[fd];
    if (!c) return;
    uint64_t uid = c->user_id;
    uint64_t cid = c->conn_id;
    int was_authed = c->authed;
    xfer_reset(&c->xfer);
    export_drop_waiters(cid);
#ifdef OC_TTS
    tts_drop_waiters(cid);
#endif
#ifdef OC_STT
    free(c->stt_up.pcm);
    stt_drop_conn(cid);
#endif
    index_remove(c);
    for (int i = 0; i < c->bf_n; i++) oc_dbres_free(c->bf[i]);
    free(c->dq);
    if (c->web) { oc_e2e_wipe(c->web, sizeof *c->web); free(c->web); }
    mcp_req_free(c->mcp);
    oa_req_free(c->oa);
    flush_out(c);   /* what was staged goes, if the socket takes it now */
#ifdef OC_NETLOOP_SEAM
    if (g_seam) seam_closed(c);
    else
#endif
    oc_ioloop_close(g_io, c->conn_id, fd);
    for (oc_io_event *e = c->fq_head, *n; e; e = n) { n = e->next; oc_io_event_free(e); }
    oc_io_event_free(c->fq_cur);
    free(c->out);
    free(c);
    conns[fd] = NULL;
    if (was_authed) presence_offline_if_gone(ep, conns, uid);
    call_conn_closed(ep, conns, cid);   /* leave any call; roster remaining (REQ-152) */
    if (was_authed) sum_conn_closed(cid);
    if (was_authed) pdm_conn_closed(ep, conns, cid, uid);
}

static conn *find_by_id(conn **conns, uint64_t id) {
    (void)conns;
    return oc_idmap_get(&g_by_id, id);
}

/* Count live connections from a peer IP (for the accept throttle). */

/* --- Presence (REQ-120, in-memory net-thread state, ARCH-67) ------------ */

/* A user's aggregate presence across their connections: online if any is online,
 * away if all connected are away, offline if none are connected. */
static uint8_t presence_of(conn **conns, uint64_t uid) {
    (void)conns;
    uint8_t st = OC_PRESENCE_OFFLINE;
    for (conn *c = user_head(uid); c; c = c->u_next) {
        if (c->presence == OC_PRESENCE_ONLINE) return OC_PRESENCE_ONLINE;
        st = OC_PRESENCE_AWAY;
    }
    return st;
}

/* Best-effort append+flush that never closes the connection — so presence fan-out
 * can't recurse into conn_close (which itself broadcasts presence). A dead
 * connection is reaped on its next epoll event. */
static void presence_send(int ep, conn *c, const uint8_t *buf, size_t len) {
    if (!c) return;
    if (out_append(c, buf, len) == 0) { flush_out(c); update_interest(ep, c); }
}

/* Is this user not to be disturbed right now? BOTH halves of do-not-disturb
 * answer, because a viewer deciding whether to write cares about the fact and
 * not which mechanism produced it (REQ-122):
 *
 *   the PAUSE (REQ-278) — any of their connections carrying a stamp in the
 *   future answers yes; a stamp that has passed answers no without anyone
 *   having to clear it, which is the same rule the database applies on read;
 *
 *   the SCHEDULE (REQ-136) — through oc_notify_quiet, the SHARED evaluator the
 *   push path already decides delivery with. Not re-implemented here: the
 *   daemon decides whether to notify and the client decides whether to show
 *   itself as quiet, and a third copy of the rule would disagree with both in
 *   a way none of the three could see (shared/notify.h).
 *
 * The schedule is a per-user fact, so every connection holds the same copy and
 * the first authenticated one answers for all of them. */
static int dnd_of(conn **conns, uint64_t uid) {
    uint64_t now = oc_clock_wall_ms();
    (void)conns;
    int paused = 0, quiet = 0, seen = 0;
    for (conn *c = user_head(uid); c; c = c->u_next) {
        if (c->dnd_until_ms > now) paused = 1;
        if (seen) continue;
        seen = 1;
        /* The USER'S clock, never the server's (ARCH-103): a per-weekday window
         * against a UTC day puts a large part of the world's Friday evening on
         * Saturday. 1970-01-01 was a Thursday, hence the +4. */
        long long lmin = (long long)(now / 60000) + c->sc_tz_offset_min;
        int local_min  = (int)(((lmin % 1440) + 1440) % 1440);
        int weekday    = (int)(((lmin / 1440) + 4) % 7);
        if (weekday < 0) weekday += 7;
        int day_present = 0, day_enabled = 0, day_start = 0, day_end = 0;
        for (uint8_t i = 0; i < c->sc_n_days; i++)
            if (c->sc_days[i].weekday == weekday) {
                day_present = 1;
                day_enabled = c->sc_days[i].enabled;
                day_start   = c->sc_days[i].start_min;
                day_end     = c->sc_days[i].end_min;
                break;
            }
        quiet = oc_notify_quiet(c->sc_mode, c->sc_start_min, c->sc_end_min,
                                day_present, day_enabled, day_start, day_end,
                                local_min, weekday);
    }
    return (paused || quiet) ? 1 : 0;
}

/* Cache one user's schedule on every connection they hold. A schedule is a fact
 * about a person, not about a device: leaving one connection on the old one
 * would be two answers to "when am I quiet", which is what REQ-136 exists to
 * prevent. */
/* Something that can change a DND answer happened. The maintenance tick is
 * otherwise gated to one pass a minute (see expire_snoozes), which is right for
 * the clock but far too slow for a person: setting quiet hours on one device
 * should reach everybody else's roster now, not on the next minute boundary. */
static __thread int g_dnd_dirty;

static void cache_schedule(conn **conns, uint64_t uid, const oc_dbres *r) {
    (void)conns;
    g_dnd_dirty = 1;
    for (conn *c = user_head(uid); c; c = c->u_next) {
        c->sc_mode          = r->sc_mode;
        c->sc_tz_offset_min = r->sc_tz_offset_min;
        c->sc_start_min     = r->sc_start_min;
        c->sc_end_min       = r->sc_end_min;
        c->sc_n_days        = r->sc_n_days > OC_SCHEDULE_DAYS ? OC_SCHEDULE_DAYS : r->sc_n_days;
        for (uint8_t i = 0; i < c->sc_n_days; i++) c->sc_days[i] = r->sc_days[i];
    }
}

static void encode_presence(uint8_t *buf, size_t cap, size_t *outlen, uint64_t uid,
                            uint8_t status, int dnd) {
    oc_wbuf w; oc_wbuf_init(&w, buf, cap);
    /* The FACT only, never the instant: a colleague needs to know whether to
     * write, and when you are back is a movement report (REQ-122/278). */
    oc_presence_update pu = { uid, status, (uint8_t)(dnd ? 1 : 0) };
    oc_encode_presence_update(&w, OC_PROTOCOL_VERSION, &pu);
    *outlen = w.len;
}

/* Tell every other authenticated connection that `uid` is now `status`
 * (tenant-wide). The subject's own connections are skipped — a client tracks its
 * own presence locally. */
static void broadcast_presence(int ep, conn **conns, uint64_t uid, uint8_t status) {
    uint8_t buf[32]; size_t len = 0;
    uint8_t dnd = (uint8_t)dnd_of(conns, uid);
    encode_presence(buf, sizeof buf, &len, uid, status, dnd);
    /* Record what was said, on every connection this user holds, whatever
     * prompted the announcement. The maintenance tick fires on a DIFFERENCE, so
     * this is the one place that can honestly answer "what do other people
     * currently believe" — updating it at the tick alone would make an ordinary
     * presence change look like a DND change on the next turn. */
    (void)conns;
    for (conn *c = user_head(uid); c; c = c->u_next) c->dnd_announced = dnd;
    LIVE_EACH(i) {
        conn *c = g_live[i];
        if (c && c->authed && c->user_id != uid) presence_send(ep, c, buf, len);
    }
}

static void presence_offline_if_gone(int ep, conn **conns, uint64_t user_id) {
    if (presence_of(conns, user_id) == OC_PRESENCE_OFFLINE)
        broadcast_presence(ep, conns, user_id, OC_PRESENCE_OFFLINE);
}

/* --- Audio calls (REQ-150, REQ-301-305, ephemeral net-thread state) ----- */

/* A call is an object of its own (CALLS.md §1, ARCH-73): a row in `calls`,
 * whose id it carries, with its people, timeline and chat kept there. What is
 * held here is what only a running call has -- connections, slots, tokens,
 * device keys, the epoch -- on the net thread, as presence is (ARCH-67). Each
 * change the record keeps is written as it happens (OC_JOB_CALL_LOG). */
#define OC_MAX_CALLS 64
/* A participant: a user on one connection, with the media token the relay knows
 * it by, the slot its SFrame KIDs carry and the device key others seal to. */
typedef struct {
    uint64_t user_id, conn_id;
    uint8_t  slot;
    uint8_t  token[OC_AUDIO_TOKEN_MAX];   /* audio_token_len() of it */
    uint8_t  device_key[OC_CALL_DEVICE_KEY_LEN];
    uint8_t  codecs;               /* the video codecs it can decode (ARCH-87) */
    uint64_t detached_ms;          /* when its connection went (conn_id is then 0):
                                    * its seat is held for a rejoin; 0 while attached */
    uint8_t  camera;               /* its camera is on (CALL_CAMERA, REQ-160) */
    uint8_t  recorder;             /* the Recorder (CALLS.md §8): no connection, no token */
} call_part;
typedef struct {
    uint64_t  call_id;             /* the `calls` row; 0 marks a free slot */
    char      subject[OC_CALL_SUBJECT_MAX + 1];
    uint64_t  from_channel;        /* the conversation it was started from, 0 none */
    uint64_t  chat_channel;        /* the call's own chat (a channels row of its own) */
    uint64_t  starter, started_at;
    uint32_t  epoch;               /* up by one on every join and leave (CALLS.md §5.3) */
    call_part parts[OC_MAX_CALL_PARTICIPANTS];
    int       n;
    uint64_t  invited[OC_MAX_CALL_INVITES];   /* invitations not yet taken or declined */
    int       n_inv;
    uint64_t *invitees;            /* heap: everyone ever asked, the starter first --
                                    * who may join, and who is told about the call */
    size_t    n_invitees, cap_invitees;
    uint64_t  sharer_conn;         /* the participant sharing a screen, 0 for none; one
                                    * at a time (REQ-161) */
    oc_callrec *rec;               /* its Recorder while it is being recorded (CALLS.md §8) */
    uint64_t  rec_id;              /* ...the recording's row */
    uint64_t  rec_by;              /* who started it */
    int       rec_pending;         /* a start asked for, its row not yet made */
} call_t;
static __thread call_t  *g_calls;   /* OC_MAX_CALLS, the loop's own */
/* The writer, for the jobs raised with no frame behind them: a call's record
 * as it changes, and taking a connection's summary requests out of the queue
 * -- both of which can happen as a connection closes. */
static __thread oc_dbwriter *g_call_dbw;

/* Call media (REQ-150/151, ARCH-18/73): the UDP socket the relay runs on and
 * the port it is bound to, set by oc_netloop_set_audio before the loop runs;
 * udp_fd < 0 means no media endpoint, and calls are refused. The relay itself is
 * the loop's (relay.h), created when the loop starts, and the loop TAKES the
 * socket for its life and gives it back when it stops, so two loops in one
 * process never read one socket -- each would drop the other's participants'
 * packets as unknown. The silence interval is a test's knob, set from any thread
 * and applied on the loop's next tick. */
static int      g_audio_udp = -1;
static uint16_t g_audio_udp_port;
static uint64_t g_relay_silence_ms;
static __thread oc_relay *g_relay;
static __thread int       g_loop_udp = -1;       /* the socket this loop took */
static __thread uint16_t  g_loop_udp_port;

void oc_netloop_set_audio(int udp_fd, uint16_t udp_port) {
    __atomic_store_n(&g_audio_udp_port, udp_port, __ATOMIC_RELAXED);
    __atomic_store_n(&g_audio_udp, udp_fd, __ATOMIC_RELEASE);
}

/* The plaintext health port (ARCH-25), -1 for none. Read when a loop starts. */
static int g_health_port = -1;

static uint64_t g_cache_floor;   /* 0: the pressure point (oc_netloop_set_blob_cache_floor) */

void oc_netloop_set_blob_cache_floor(uint64_t bytes) {
    __atomic_store_n(&g_cache_floor, bytes, __ATOMIC_RELAXED);
}

void oc_netloop_set_health_port(int port) {
    __atomic_store_n(&g_health_port, port, __ATOMIC_RELAXED);
}

void oc_netloop_set_relay_silence_ms(uint64_t ms) {
    __atomic_store_n(&g_relay_silence_ms, ms, __ATOMIC_RELAXED);
}

/* How long a lost connection's seat in a call is held for its rejoin
 * (OC_CALL_REJOIN_GRACE_MS), or a test's shorter time; 0 restores it. */
static uint64_t g_call_grace_ms;
static uint64_t call_grace_ms(void) {
    uint64_t v = __atomic_load_n(&g_call_grace_ms, __ATOMIC_RELAXED);
    return v ? v : OC_CALL_REJOIN_GRACE_MS;
}
/* Test hooks: SYNCs waiting, and the answer to one once every job its
 * connection submitted before it -- and the daemon's own sweeps -- is done and
 * its results delivered: oc_dbwriter_outstanding counts a result until it is
 * taken from the queue, so neither where a SYNC is read nor after the drain
 * answers ahead of a result still queued. Through out_append, so it
 * goes after everything already sent or held for that connection. */
static int g_syncs_pending;
static int sync_try(conn *c, oc_dbwriter *dbw) {
    if (!c || !c->sync_pending || oc_dbwriter_outstanding(dbw, c->conn_id) != 0) return 0;
    uint8_t buf[32]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_sync sd = { c->sync_token };
    c->sync_pending = 0;
    if (g_syncs_pending > 0) g_syncs_pending--;
    if (oc_encode_sync_done(&w, c->version, &sd) != OC_OK) return -1;
    return out_append(c, buf, w.len);
}

void oc_netloop_set_call_grace_ms(uint64_t ms) {
    __atomic_store_n(&g_call_grace_ms, ms, __ATOMIC_RELAXED);
}

static uint64_t g_seen_ms;
void oc_netloop_set_seen_ms(uint64_t ms) {
    __atomic_store_n(&g_seen_ms, ms, __ATOMIC_RELAXED);
}

/* Sessions in use (REQ-181): every connection that has sent a frame since its
 * session's last_seen_ms was written, and not within the interval, goes into one
 * writer job -- so an idle limit measures disuse, and a busy workspace pays one
 * statement per session an hour, not one per message. Checked once a second. */
static void sessions_seen(conn **conns, oc_dbwriter *dbw) {
    (void)conns;
    static __thread uint64_t last;
    uint64_t now = now_ms();
    if (now - last < 1000) return;
    last = now;
    uint64_t every = __atomic_load_n(&g_seen_ms, __ATOMIC_RELAXED);
    if (!every) every = OC_SESSION_SEEN_MS;
    uint64_t *ids = NULL;
    uint16_t n = 0, cap = 0;
    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i];
        if (!c || !c->authed || !c->used || !c->session_id) continue;
        /* Within the interval, unless a UTC day has turned since: the first use
         * in a new day is marked at once, so the member counts as active that
         * day (REQ-043's usage figures). */
        if (now - c->seen_ms < every && now / 86400000ull == c->seen_ms / 86400000ull) continue;
        if (n == cap) {
            if (cap == 4096) break;   /* the rest go next second */
            uint16_t nc = cap ? (uint16_t)(cap * 2) : 64;
            uint64_t *g = realloc(ids, (size_t)nc * sizeof *g);
            if (!g) break;
            ids = g; cap = nc;
        }
        ids[n++] = c->session_id;
        c->seen_ms = now;
        c->used = 0;
    }
    if (!n) { free(ids); return; }
    oc_job *j = oc_job_new(OC_JOB_SESSIONS_SEEN, 0);
    if (!j) { free(ids); return; }
    j->grp_uids = ids;
    j->n_grp_uids = n;
    oc_dbwriter_submit(dbw, j);
}

static uint64_t g_unauthed_ms;
void oc_netloop_set_unauthed_ms(uint64_t ms) {
    __atomic_store_n(&g_unauthed_ms, ms, __ATOMIC_RELAXED);
}

/* Close every connection that has not signed in within its time (REQ-191): each
 * holds a slot under the per-address cap and a descriptor, and one that never
 * finishes TLS or never signs in would hold them for as long as its peer liked.
 * HTTP is the I/O thread's, with its own deadline, and a page waiting on the
 * writer is answered when it is done. Once a second is often enough. */
static void close_unauthed(int ep, conn **conns) {
    static __thread uint64_t last;
    uint64_t now = now_ms();
    if (now - last < 1000) return;
    last = now;
    uint64_t limit = __atomic_load_n(&g_unauthed_ms, __ATOMIC_RELAXED);
    if (!limit) limit = OC_UNAUTHED_MS;
    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i];
        if (c && !c->authed && !c->http && now - c->accepted_ms >= limit) conn_close(ep, conns, c->fd);
    }
}

/* The presence-change window (OC_PRESENCE_RATE_MS), or a test's shorter one; 0
 * restores the default. */
static uint32_t g_presence_rate_ms;
static uint32_t presence_rate_ms(void) {
    uint32_t v = __atomic_load_n(&g_presence_rate_ms, __ATOMIC_RELAXED);
    return v ? v : OC_PRESENCE_RATE_MS;
}
void oc_netloop_set_presence_rate_ms(uint32_t ms) {
    __atomic_store_n(&g_presence_rate_ms, ms, __ATOMIC_RELAXED);
}

/* Outbound push emitter (ARCH-85), NULL = push disabled. A managed box starts
 * it once its binding is claimed, which happens while the loop already serves
 * (oc_netloop_set_ready), so it is published and read atomically. */
static oc_push *g_push;
/* The invitation mail report (invite_mail.h), NULL = off; published like push. */
static oc_invite_mail *g_invite_mail;

void oc_netloop_set_push(struct oc_push *push) {
    __atomic_store_n(&g_push, push, __ATOMIC_RELEASE);
}

void oc_netloop_set_invite_mail(struct oc_invite_mail *m) {
    __atomic_store_n(&g_invite_mail, m, __ATOMIC_RELEASE);
}

/* The invitations central queues (central_invites.h), NULL = off; published like push. */
static oc_central_invites *g_central_invites;

void oc_netloop_set_central_invites(struct oc_central_invites *ci) {
    __atomic_store_n(&g_central_invites, ci, __ATOMIC_RELEASE);
}

/* Outgoing webhooks' delivery worker (webhooks_out.h), NULL = none: without a
 * factor key no secret can be opened, so none is started. Published like push. */
static oc_webhooks_out *g_owh;

void oc_netloop_set_webhooks_out(struct oc_webhooks_out *o) {
    __atomic_store_n(&g_owh, o, __ATOMIC_RELEASE);
}

/* Release notes for the clients (release_notes.h, PROTOCOL.md §5.16r), NULL =
 * this box is not connected to the OpenChime services.
 *
 * Handed over, not just published: each loop holds the worker it uses
 * (g_rn_held, its eventfd in the loop's epoll set as g_rn_fd) and uses no
 * other, and moves to the current one at the top of its turn (rn_sync). The
 * setter wakes the loops still holding the worker it replaced and returns
 * once none does, so the caller may stop that worker at once. Under g_rn_mu:
 * g_rn; g_rn_holders, the loops holding g_rn; and g_rn_old_left, the loops
 * still holding the worker the last setter replaced. Every holder holds g_rn
 * except during a handover, and handovers do not overlap (g_rn_set_mu). */
static pthread_mutex_t g_rn_set_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_rn_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rn_cv = PTHREAD_COND_INITIALIZER;
static oc_release_notes_worker *g_rn;
static unsigned g_rn_holders, g_rn_old_left;
static __thread oc_release_notes_worker *g_rn_held;
static __thread int g_rn_fd = -1;

void oc_netloop_set_release_notes(struct oc_release_notes_worker *w) {
    pthread_mutex_lock(&g_rn_set_mu);
    pthread_mutex_lock(&g_rn_mu);
    oc_release_notes_worker *old = g_rn;
    if (old != w) {
        g_rn = w;
        g_rn_old_left = g_rn_holders;
        g_rn_holders = 0;
        /* Each loop holding the old worker has its eventfd in its epoll set:
         * a count there wakes it to let go. */
        int efd = oc_release_notes_eventfd(old);
        if (efd >= 0 && g_rn_old_left) { uint64_t one = 1; ssize_t wr = write(efd, &one, sizeof one); (void)wr; }
        while (g_rn_old_left) pthread_cond_wait(&g_rn_cv, &g_rn_mu);
    }
    pthread_mutex_unlock(&g_rn_mu);
    pthread_mutex_unlock(&g_rn_set_mu);
}

unsigned oc_netloop_release_notes_holders(void) {
    pthread_mutex_lock(&g_rn_mu);
    unsigned n = g_rn_holders + g_rn_old_left;
    pthread_mutex_unlock(&g_rn_mu);
    return n;
}

/* This loop lets go of the worker it holds: its eventfd out of the epoll set
 * first, so it is never closed while registered. Under g_rn_mu. */
static void rn_let_go(int ep) {
    if (!g_rn_held) return;
    if (g_rn_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, g_rn_fd, NULL);
    g_rn_fd = -1;
    if (g_rn_held == g_rn) g_rn_holders--;
    else if (--g_rn_old_left == 0) pthread_cond_broadcast(&g_rn_cv);
    g_rn_held = NULL;
}

/* This loop moves to the current worker, if it changed. */
static void rn_sync(int ep) {
    pthread_mutex_lock(&g_rn_mu);
    if (g_rn_held != g_rn) {
        rn_let_go(ep);
        if (g_rn) {
            g_rn_held = g_rn;
            g_rn_holders++;
            g_rn_fd = oc_release_notes_eventfd(g_rn);
            if (g_rn_fd >= 0) {
                struct epoll_event rev;
                memset(&rev, 0, sizeof rev);
                rev.events = EPOLLIN; rev.data.fd = g_rn_fd;
                epoll_ctl(ep, EPOLL_CTL_ADD, g_rn_fd, &rev);
            }
        }
    }
    pthread_mutex_unlock(&g_rn_mu);
}

static void rn_leave(int ep) {
    pthread_mutex_lock(&g_rn_mu);
    rn_let_go(ep);
    pthread_mutex_unlock(&g_rn_mu);
}

/* An answer as its frame: the notes, or RELEASE_NOTES_UNAVAILABLE. 0 with the
 * frame in g_enc and its length in *len. */
static int rn_frame(const oc_rn_answer *a, size_t *len) {
    oc_wbuf w;
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    if (a->ok) {
        oc_release_notes m = { oc_slice_str(a->build_id), (uint16_t)a->status,
                               { (const uint8_t *)a->body, a->body ? a->body_len : 0 } };
        if (oc_encode_release_notes(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return -1;
    } else {
        oc_error e = { OC_ERR_RELEASE_NOTES_UNAVAILABLE, 0, { NULL, 0 },
                       oc_slice_str("the release notes could not be fetched") };
        if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) != OC_OK) return -1;
    }
    *len = w.len;
    return 0;
}

/* A creation waiting on its endpoint check: what the writer checked, and who
 * asked. The webhook is saved only when the check comes back good. */
typedef struct owh_wait {
    uint64_t tag, conn_id, user_id;
    char    *url, *events;
    uint16_t n_channels;
    uint64_t channels[OC_OUTWH_MAX_CHANNELS];
    uint8_t  secret[OC_OUTWH_SECRET_LEN];
    struct owh_wait *next;
} owh_wait;
static __thread owh_wait *g_owh_waits;
static __thread uint64_t  g_owh_tag;
static __thread int       g_owh_taking;      /* a TAKE is with the writer */
static __thread uint64_t  g_owh_last_take;
static __thread int       g_owh_fd = -1;

static void owh_wait_free(owh_wait *x) {
    if (!x) return;
    free(x->url); free(x->events);
    for (volatile uint8_t *z = x->secret; z < x->secret + sizeof x->secret; z++) *z = 0;
    free(x);
}

/* The enrollment the address proof signs with (AUTH.md §3.6), published once
 * the binding is active, like push; until then /enroll-proof answers 404. */
typedef struct { const char *audience, *privkey; } enroll_ident;
static enroll_ident  g_enroll_slot;
static enroll_ident *g_enroll;

void oc_netloop_set_enrollment(const char *audience, const char *privkey_pem) {
    if (!audience || !privkey_pem) {
        __atomic_store_n(&g_enroll, NULL, __ATOMIC_RELEASE);
        return;
    }
    g_enroll_slot.audience = audience;
    g_enroll_slot.privkey = privkey_pem;
    __atomic_store_n(&g_enroll, &g_enroll_slot, __ATOMIC_RELEASE);
}

static oc_push *cur_push(void) { return __atomic_load_n(&g_push, __ATOMIC_ACQUIRE); }

/* Called once, when the listener takes connections and the loop is about to
 * serve its first cycle. */
static void (*g_ready)(void *ctx);
static void  *g_ready_ctx;

void oc_netloop_set_ready(void (*ready)(void *ctx), void *ctx) {
    g_ready = ready;
    g_ready_ctx = ctx;
}

/* Link-unfurl worker (REQ-222, ARCH-105), NULL = unfurls disabled. */
static oc_unfurler *g_unfurler;

/* Set from the thread that brings summaries up once the model has answered, and
 * read by the loop: published atomically. */
void oc_netloop_set_summary(struct oc_sum_worker *w) { __atomic_store_n(&g_sum, w, __ATOMIC_RELEASE); }
static oc_sum_worker *sum_worker(void) { return __atomic_load_n(&g_sum, __ATOMIC_ACQUIRE); }

/* Summaries are configured and coming up (the model fetched, checked, loaded):
 * offered meanwhile, their requests queued for the worker to take when it
 * starts. If they fail to come up, every waiting request is answered. */
static int g_sum_starting, g_sum_failed_pending;
void oc_netloop_summary_starting(void) { __atomic_store_n(&g_sum_starting, 1, __ATOMIC_RELEASE); }
void oc_netloop_summary_failed(void) {
    __atomic_store_n(&g_sum_starting, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sum_failed_pending, 1, __ATOMIC_RELEASE);
}
static int sum_offered(void) { return sum_worker() || __atomic_load_n(&g_sum_starting, __ATOMIC_ACQUIRE); }

/* A closed connection: nobody waits on its summary requests now. */
static void sum_conn_closed(uint64_t conn_id) {
    if (!sum_offered() || !g_call_dbw) return;
    oc_job *j = oc_job_new(OC_JOB_SUMMARY_DROP, conn_id);
    if (j) oc_dbwriter_submit(g_call_dbw, j);
}

void oc_netloop_set_export(const struct oc_export_codecs *codecs) { g_export_codecs = codecs; }

void oc_netloop_set_tts(const struct oc_tts_engine *engine) {
#ifdef OC_TTS
    g_tts_engine = engine;
#else
    (void)engine;
#endif
}

void oc_netloop_set_stt(const struct oc_stt_engine *engine) {
#ifdef OC_STT
    g_stt_engine = engine;
#else
    (void)engine;
#endif
}

void oc_netloop_set_unfurler(struct oc_unfurler *u) {
    g_unfurler = u;
}

/* Queue the URLs of a just-committed body for fetching — the first
 * OC_UNFURL_MAX_URLS of them, extracted by the shared scanner so the daemon
 * fetches exactly the addresses a client links. An address in a spoiler is left
 * alone: its card would show, under the message, what the spoiler hides
 * (MARKDOWN.md §1d). Fire-and-forget. */
static void unfurl_enqueue(const uint8_t *body, size_t len,
                           uint64_t channel_id, uint64_t message_id) {
    if (!g_unfurler || !body || !len) return;
    oc_url_span sp[OC_UNFURL_MAX_URLS];
    size_t n = oc_rt_visible_urls((const char *)body, len, sp, OC_UNFURL_MAX_URLS);
    for (size_t i = 0; i < n; i++)
        oc_unfurler_fetch(g_unfurler, channel_id, message_id,
                          (const char *)body + sp[i].start, sp[i].len);
}

static size_t audio_token_len(void) {
    return oc_config_get()->audio_token_prefix_len + OC_AUDIO_TOKEN_RAND;
}

/* The UDP port CALL_JOINED names: the one a front door forwards from, where it
 * is not the one bound. */
static uint16_t audio_advertised_port(void) {
    int adv = oc_config_get()->audio_advertise_port;
    return adv > 0 ? (uint16_t)adv : g_loop_udp_port;
}

static void audio_authorize(uint64_t call_id, uint64_t user_id, uint64_t conn_id,
                            const uint8_t *token) {
    oc_relay_authorize(g_relay, call_id, user_id, conn_id, token, audio_token_len());
}

static void audio_revoke(const uint8_t *token) {
    oc_relay_revoke(g_relay, token, audio_token_len());
}

static void call_drop_token(int ep, conn **conns, const uint8_t *token);

/* The relay swept a participant for silence: take them out of the call as a
 * leave would, so the roster says who can actually be heard and the rest rekey
 * (CALLS.md §4). */
typedef struct { int ep; conn **conns; } relay_ctx;
static __thread relay_ctx g_relay_ctx;
static void relay_gone(void *ctx, const uint8_t *token, size_t len) {
    relay_ctx *rc = ctx;
    if (len == audio_token_len()) call_drop_token(rc->ep, rc->conns, token);
}

/* A packet of a call being recorded, for its Recorder (CALLS.md §8). */
static call_t *call_find(uint64_t call_id);
static void relay_record(void *ctx, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream,
                         const uint8_t *ct, size_t len);

/* Media for a participant on the connection transport (relay.h), as CALL_MEDIA.
 * Media never costs a connection: with more than OC_MEDIA_SOFT already waiting
 * to be written it is dropped, and the loss is recovered as UDP loss is -- by
 * the audio's FEC and concealment, and a screen share's resend and keyframe
 * requests (AUDIO.md §4, CALLS.md §6.5). */
#define OC_MEDIA_SOFT (256u * 1024u)
static void relay_tcp_send(void *ctx, uint64_t conn_id, uint64_t sender, uint16_t seq, uint8_t stream,
                           const uint8_t *ct, size_t len) {
    relay_ctx *rc = ctx;
    conn *c = find_by_id(rc->conns, conn_id);
    if (!c || pending_out(c) >= OC_MEDIA_SOFT) return;
    uint8_t buf[OC_AUDIO_MAX_PACKET + 64];
    oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_call_media_pkt m = { sender, seq, { ct, len }, stream };
    if (oc_encode_call_media_down(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) return;
    if (out_append(c, buf, w.len) == 0) flush_out(c);
}


/* Every call frame goes out through this, as presence does: queued and flushed,
 * but never closing the connection on a failed write. A call fan-out runs inside
 * frame handling, result delivery and conn_close alike, and closing a connection
 * from there -- perhaps the one whose frame is being handled -- would free it
 * under its caller. A connection that cannot be written is closed by its own
 * next poll event instead. */
static void call_send(int ep, conn *c, const uint8_t *buf, size_t len) {
    presence_send(ep, c, buf, len);
}

/* The wall clock, in ms: what a recording's spool is stamped with. */
static uint64_t wall_ms(void) {
    return oc_clock_wall_ms();
}

static call_t *call_find(uint64_t call_id) {
    if (!call_id) return NULL;
    for (int i = 0; i < OC_MAX_CALLS; i++)
        if (g_calls[i].call_id == call_id) return &g_calls[i];
    return NULL;
}

static int call_slots_free(void) {
    int n = 0;
    for (int i = 0; i < OC_MAX_CALLS; i++) if (!g_calls[i].call_id) n++;
    return n;
}

/* A call whose row was just made: its starter is its first invitee. NULL when
 * every slot is busy. */
static call_t *call_new(uint64_t call_id, uint64_t starter, uint64_t started_at,
                        const char *subject, uint64_t from_channel) {
    for (int i = 0; i < OC_MAX_CALLS; i++)
        if (g_calls[i].call_id == 0) {
            call_t *c = &g_calls[i];
            memset(c, 0, sizeof *c);
            c->call_id = call_id;
            c->starter = starter;
            c->started_at = started_at;
            c->from_channel = from_channel;
            snprintf(c->subject, sizeof c->subject, "%s", subject);
            return c;
        }
    return NULL;
}

/* A change to the call's record (SCHEMA.md `calls`), written as it happens. */
static void call_log(const call_t *c, uint8_t op, uint64_t user_id) {
    if (!g_call_dbw || !c->call_id) return;
    oc_job *j = oc_job_new(OC_JOB_CALL_LOG, 0);
    if (!j) return;
    j->call_id = c->call_id;
    j->call_log = op;
    j->user_id = user_id;
    oc_dbwriter_submit(g_call_dbw, j);
}

static void call_log_event(const call_t *c, uint8_t ev, uint64_t user_id) {
    if (!g_call_dbw) return;
    oc_job *j = oc_job_new(OC_JOB_CALL_LOG, 0);
    if (!j) return;
    j->call_id = c->call_id;
    j->call_log = OC_CALL_LOG_EVENT;
    j->call_event = ev;
    j->user_id = user_id;
    oc_dbwriter_submit(g_call_dbw, j);
}

/* --- encrypted DMs (PRIVATE-DM.md) ----------------------------------------- *
 *
 * An encrypted DM is a DM channel marked e2e, joining two devices: the opener's
 * connection, and whichever of the peer's devices answers the invitation first.
 * Its id is the channel's. The daemon carries their handshake as bytes it
 * cannot read, then their messages as ordinary frames whose bodies are
 * ciphertext; those frames go to the two devices only. What is held here is in
 * memory: a side whose connection drops keeps its place for its session (a
 * reconnect with the same session token comes back to it, and catches up as any
 * client does), and handshake frames wait, at most OC_PDM_QUEUE_MAX of them, for
 * at most OC_PDM_HOLD_MS. A device that restarted has no session to come back
 * with; it answers what arrives with PDM_END, and the other side is told. When
 * it ends the channel is closed, for the maintenance pass to remove. */
#define OC_PDM_MAX        256
#define OC_PDM_PER_USER   16
#define OC_PDM_QUEUE_MAX  64
#define OC_PDM_HOLD_MS    (24ull * 60 * 60 * 1000)
#define OC_PDM_RATE_MAX   30u      /* opens and handshakes, per window */
#define OC_PDM_RATE_MS    10000u

typedef struct pdm_frame { struct pdm_frame *next; size_t len; uint8_t bytes[]; } pdm_frame;
typedef struct pdm_s {
    int        used;               /* 0: a free slot */
    uint64_t   id;                 /* the channel; 0 while it is being made */
    int        accepted;           /* the peer's device answered (handshake 2 seen) */
    uint64_t   user[2];            /* [0] the opener, [1] the peer */
    uint64_t   session[2];         /* the sessions bound to it; [1] is 0 until accepted */
    uint64_t   conn[2];            /* the live connection of each side, or 0 */
    uint64_t   away_since[2];      /* when that side's connection went, 0 while there */
    pdm_frame *q[2], *q_tail[2];   /* frames waiting for each side */
    int        qn[2];
    uint8_t    hs1[OC_PDM_MAX_HS]; /* the invitation, for a peer device that signs in later */
    size_t     hs1_len;
    uint8_t   *peer_info;          /* the channel's CHANNEL_INFO as the peer sees it, for its device that accepts */
    size_t     peer_info_len;
    uint64_t   created;
} pdm_t;
static __thread pdm_t *g_pdms;

static pdm_t *pdm_find(uint64_t id) {
    if (!id) return NULL;
    for (int i = 0; g_pdms && i < OC_PDM_MAX; i++) if (g_pdms[i].used && g_pdms[i].id == id) return &g_pdms[i];
    return NULL;
}

static int pdm_count_of(uint64_t uid) {
    int n = 0;
    for (int i = 0; i < OC_PDM_MAX; i++)
        if (g_pdms[i].used && (g_pdms[i].user[0] == uid || g_pdms[i].user[1] == uid)) n++;
    return n;
}

/* Which side a connection is: 0 the opener, 1 the peer, -1 neither. */
static int pdm_side_of(const pdm_t *d, uint64_t conn_id) {
    if (conn_id && d->conn[0] == conn_id) return 0;
    if (conn_id && d->conn[1] == conn_id) return 1;
    return -1;
}

static void pdm_free(pdm_t *d) {
    for (int s = 0; s < 2; s++)
        for (pdm_frame *f = d->q[s], *n; f; f = n) { n = f->next; oc_e2e_wipe(f->bytes, f->len); free(f); }
    free(d->peer_info);
    /* Its channel is closed: nothing more can be posted, and the maintenance
     * pass removes it a day later. */
    if (d->id && g_call_dbw) {
        oc_job *j = oc_job_new(OC_JOB_E2E_CLOSE, 0);
        if (j) { j->channel_id = d->id; oc_dbwriter_submit(g_call_dbw, j); }
    }
    oc_e2e_wipe(d, sizeof *d);
}

/* Deliver a frame to one side: at once when its connection is there, else into
 * its queue. 0 if delivered or kept; -1 when the queue is full (the DM ends). */
static int pdm_deliver(int ep, conn **conns, pdm_t *d, int side, const uint8_t *buf, size_t len) {
    conn *t = d->conn[side] ? find_by_id(conns, d->conn[side]) : NULL;
    if (t) { call_send(ep, t, buf, len); return 0; }
    if (d->qn[side] >= OC_PDM_QUEUE_MAX) return -1;
    pdm_frame *f = malloc(sizeof *f + len);
    if (!f) return -1;
    f->next = NULL; f->len = len; memcpy(f->bytes, buf, len);
    if (d->q_tail[side]) d->q_tail[side]->next = f; else d->q[side] = f;
    d->q_tail[side] = f;
    d->qn[side]++;
    return 0;
}

static size_t pdm_end_frame(uint64_t id, uint8_t reason, uint8_t *buf, size_t cap) {
    oc_wbuf w; oc_wbuf_init(&w, buf, cap);
    oc_pdm_end e = { id, reason };
    return oc_encode_pdm_end(&w, OC_PROTOCOL_VERSION, &e) == OC_OK ? w.len : 0;
}

/* Tell a live connection that a DM ended. */
static void pdm_send_end(int ep, conn *t, uint64_t id, uint8_t reason) {
    uint8_t buf[64];
    size_t n = pdm_end_frame(id, reason, buf, sizeof buf);
    if (t && n) call_send(ep, t, buf, n);
}

/* The peer's devices that were shown the invitation and did not take it. */
static void pdm_withdraw_invite(int ep, pdm_t *d, uint64_t except_conn, uint8_t reason) {
    for (conn *t = user_head(d->user[1]); t; t = t->u_next)
        if (t->conn_id != except_conn) pdm_send_end(ep, t, d->id, reason);
}

/* End a DM: tell the side that is still there (live only: a queued end would
 * outlive the DM it names), and forget it. */
static void pdm_end(int ep, conn **conns, pdm_t *d, int ended_by, uint8_t reason) {
    if (!d->accepted) {
        /* Every device still showing the invitation stops showing it, the one
         * that declined included; the opener hears why. */
        pdm_withdraw_invite(ep, d, 0, reason == OC_PDM_END_CLOSED ? OC_PDM_END_GONE : reason);
        if (ended_by != 0 && d->conn[0]) pdm_send_end(ep, find_by_id(conns, d->conn[0]), d->id, reason);
    } else {
        for (int s = 0; s < 2; s++)
            if (s != ended_by && d->conn[s]) pdm_send_end(ep, find_by_id(conns, d->conn[s]), d->id, reason);
    }
    pdm_free(d);
}

static void pdm_conn_closed(int ep, conn **conns, uint64_t conn_id, uint64_t user_id) {
    (void)user_id; (void)ep; (void)conns;
    if (!g_pdms) return;
    for (int i = 0; i < OC_PDM_MAX; i++) {
        pdm_t *d = &g_pdms[i];
        int side = d->used ? pdm_side_of(d, conn_id) : -1;
        if (side < 0) continue;
        d->conn[side] = 0;
        d->away_since[side] = now_ms();
    }
}

/* A connection signed in: give it back the DMs its session holds, with what
 * waited for it, and show it the invitations to it still open. */
static void pdm_attach(int ep, conn **conns, conn *c) {
    if (!g_pdms) return;
    for (int i = 0; i < OC_PDM_MAX; i++) {
        pdm_t *d = &g_pdms[i];
        if (!d->used || !d->id) continue;
        for (int s = 0; s < 2; s++) {
            if (d->user[s] != c->user_id || d->session[s] != c->session_id || !d->session[s] || d->conn[s]) continue;
            d->conn[s] = c->conn_id;
            d->away_since[s] = 0;
            for (pdm_frame *f = d->q[s], *n; f; f = n) {
                n = f->next;
                call_send(ep, c, f->bytes, f->len);
                oc_e2e_wipe(f->bytes, f->len);
                free(f);
            }
            d->q[s] = d->q_tail[s] = NULL;
            d->qn[s] = 0;
        }
        if (!d->accepted && d->user[1] == c->user_id) {
            oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_pdm_invite inv = { d->id, d->user[0], { d->hs1, d->hs1_len } };
            if (oc_encode_pdm_invite(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK) call_send(ep, c, g_enc, w.len);
        }
    }
    (void)conns;
}

/* A side away longer than OC_PDM_HOLD_MS is not coming back. */
static void pdm_expire(int ep, conn **conns) {
    if (!g_pdms) return;
    uint64_t t = now_ms();
    for (int i = 0; i < OC_PDM_MAX; i++) {
        pdm_t *d = &g_pdms[i];
        if (!d->used) continue;
        if (!d->accepted && t - d->created >= OC_PDM_HOLD_MS) { pdm_end(ep, conns, d, -1, OC_PDM_END_GONE); continue; }
        for (int s = 0; s < 2 && d->used; s++)
            if (d->away_since[s] && t - d->away_since[s] >= OC_PDM_HOLD_MS) pdm_end(ep, conns, d, s, OC_PDM_END_GONE);
    }
}

/* An encrypted DM's channel was made (or not): the opener is given the
 * conversation and told its id, and the peer's devices are invited. The peer's
 * view of the channel is kept for whichever device accepts. */
static void pdm_opened(int ep, conn **conns, const oc_dbres *r) {
    pdm_t *d = NULL;
    for (int i = 0; g_pdms && i < OC_PDM_MAX && !d; i++)
        if (g_pdms[i].used && !g_pdms[i].id && g_pdms[i].conn[0] == r->conn_id && g_pdms[i].user[1] == r->ch_peer)
            d = &g_pdms[i];
    conn *c = d ? find_by_id(conns, d->conn[0]) : NULL;
    if (!d || !c || !r->channel_id) {
        if (c) pdm_send_end(ep, c, 0, OC_PDM_END_REFUSED);
        if (d) pdm_free(d);
        if (!d && r->channel_id && g_call_dbw) {   /* nobody is waiting for it */
            oc_job *j = oc_job_new(OC_JOB_E2E_CLOSE, 0);
            if (j) { j->channel_id = r->channel_id; oc_dbwriter_submit(g_call_dbw, j); }
        }
        return;
    }
    d->id = r->channel_id;
    oc_channel_info ci;
    memset(&ci, 0, sizeof ci);
    ci.channel_id = r->channel_id;
    ci.kind = OC_CHANNEL_KIND_DM;
    ci.name = oc_slice_str("");
    ci.topic = oc_slice_str("");
    ci.joined = 1;
    ci.created_at = r->ch_created_at;
    ci.e2e = 1;
    oc_wbuf w;
    ci.peer_id = d->user[0];                       /* as the peer sees it */
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    if (oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci) == OC_OK && (d->peer_info = malloc(w.len)) != NULL) {
        memcpy(d->peer_info, g_enc, w.len);
        d->peer_info_len = w.len;
    }
    /* Named first, then described: a client keeps an encrypted DM's channel
     * only once it knows it has the session for it. */
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    oc_pdm_opened op = { d->id, d->user[1] };
    if (oc_encode_pdm_opened(&w, OC_PROTOCOL_VERSION, &op) == OC_OK) call_send(ep, c, g_enc, w.len);
    ci.peer_id = d->user[1];                       /* as the opener does */
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    if (oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci) == OC_OK) call_send(ep, c, g_enc, w.len);
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    oc_pdm_invite inv = { d->id, d->user[0], { d->hs1, d->hs1_len } };
    if (oc_encode_pdm_invite(&w, OC_PROTOCOL_VERSION, &inv) == OC_OK)
        for (conn *t = user_head(d->user[1]); t; t = t->u_next) call_send(ep, t, g_enc, w.len);
}

/* The two devices of a live encrypted DM: what is said in it goes to them
 * only (fanout_members asks), and only they may say anything. NULL when the
 * channel is not one. */
static int pdm_conn_bound(const pdm_t *d, uint64_t conn_id) {
    return d && conn_id && (d->conn[0] == conn_id || (d->accepted && d->conn[1] == conn_id));
}
/* 1 when `c` may not write to channel `cid`: it is a live encrypted DM and this
 * is not one of its two devices. */
static int pdm_refuses(const conn *c, uint64_t cid) {
    const pdm_t *d = pdm_find(cid);
    return d && !pdm_conn_bound(d, c->conn_id);
}

/* The call a connection is in, and where in it; one at most (CALLS.md §1). */
static call_t *call_of_conn(uint64_t conn_id, int *idx) {
    for (int i = 0; i < OC_MAX_CALLS; i++) {
        call_t *c = &g_calls[i];
        if (!c->call_id) continue;
        for (int k = 0; k < c->n; k++)
            if (c->parts[k].conn_id == conn_id) { if (idx) *idx = k; return c; }
    }
    return NULL;
}

static int call_part_of_user(const call_t *c, uint64_t user_id) {
    for (int k = 0; k < c->n; k++) if (c->parts[k].user_id == user_id) return k;
    return -1;
}

/* The people in the call: its participants but the Recorder, which is not
 * counted toward the cap (CALLS.md §8). */
static int call_people(const call_t *c) {
    int n = 0;
    for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) n++;
    return n;
}

static int call_invited(const call_t *c, uint64_t user_id) {
    for (int k = 0; k < c->n_inv; k++) if (c->invited[k] == user_id) return k;
    return -1;
}

/* Take participant `idx` out of the list; a sharer who goes stops sharing. */
static void call_remove_part(call_t *c, int idx) {
    if (c->parts[idx].conn_id == c->sharer_conn) c->sharer_conn = 0;
    c->parts[idx] = c->parts[--c->n];
}

/* Who is sharing, by user; 0 for nobody. */
static uint64_t call_sharer(const call_t *c) {
    for (int k = 0; k < c->n; k++) if (c->parts[k].conn_id == c->sharer_conn) return c->parts[k].user_id;
    return 0;
}

static void call_uninvite(call_t *c, uint64_t user_id) {
    int k = call_invited(c, user_id);
    if (k >= 0) c->invited[k] = c->invited[--c->n_inv];
}

/* The lowest slot no participant holds. A slot is reused only in a later epoch,
 * so a KID (epoch << 8 | slot) never names two senders' keys. */
static uint8_t call_free_slot(const call_t *c) {
    for (int s = 0; s < 256; s++) {
        int used = 0;
        for (int k = 0; k < c->n; k++) if (c->parts[k].slot == s) used = 1;
        if (!used) return (uint8_t)s;
    }
    return 0;   /* unreachable: a call holds at most OC_MAX_CALL_PARTICIPANTS */
}

/* Who may see and join the call (CALLS.md §1): everyone ever asked, the
 * starter included. Participants are among them, since only they may join. */
static int call_audience(const call_t *c, uint64_t user_id) {
    for (size_t i = 0; i < c->n_invitees; i++) if (c->invitees[i] == user_id) return 1;
    return 0;
}

static int call_add_invitee(call_t *c, uint64_t user_id) {
    if (call_audience(c, user_id)) return 0;
    if (c->n_invitees == c->cap_invitees) {
        size_t cap = c->cap_invitees ? c->cap_invitees * 2 : 16;
        uint64_t *g = realloc(c->invitees, cap * sizeof *g);
        if (!g) return -1;
        c->invitees = g;
        c->cap_invitees = cap;
    }
    c->invitees[c->n_invitees++] = user_id;
    return 0;
}

static size_t call_encode_state(const call_t *c, int ended, uint8_t *buf, size_t cap) {
    uint64_t parts[OC_MAX_CALL_PARTICIPANTS];
    int np = 0;
    for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) parts[np++] = c->parts[k].user_id;
    oc_call_state st = { c->call_id, oc_slice_str(c->subject), c->starter, c->started_at, c->from_channel,
                         c->chat_channel, (uint8_t)(!ended && c->rec ? OC_CALL_STATE_RECORDING : 0),
                         (uint8_t)(ended ? 1 : 0),
                         (uint16_t)(ended ? 0 : np), parts, (uint16_t)(ended ? 0 : c->n_inv), c->invited,
                         ended || !c->sharer_conn ? 0 : call_sharer(c),
                         !ended && c->rec ? c->rec_by : 0 };
    oc_wbuf w; oc_wbuf_init(&w, buf, cap);
    return oc_encode_call_state(&w, OC_PROTOCOL_VERSION, &st) == OC_OK ? w.len : 0;
}

/* Send `buf` to every connection of the users `uids` names that has not had it
 * in this round (`gen`). */
static void call_send_users(int ep, const uint64_t *uids, size_t n, uint64_t gen,
                            const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < n; i++)
        for (conn *pc = user_head(uids[i]); pc; pc = pc->u_next) {
            if (pc->fan_gen == gen) continue;
            pc->fan_gen = gen;
            call_send(ep, pc, buf, len);
        }
}

/* CALL_STATE to the call's audience -- its invitees, the starter and every
 * participant among them -- and nobody else (CALLS.md §1), found through the
 * user index rather than by walking every connection, each connection once. A
 * call send never closes a connection (an over-full one misses the frame), so
 * nothing it does can change the lists or the call while they are walked. */
static void call_send_state(int ep, conn **conns, const call_t *c, int ended) {
    (void)conns;
    if (c->rec && !ended) oc_callrec_sharer(c->rec, c->sharer_conn ? call_sharer(c) : 0, wall_ms());
    uint8_t buf[1536];
    size_t len = call_encode_state(c, ended, buf, sizeof buf);
    if (!len) return;
    uint64_t gen = ++g_fan_gen;
    call_send_users(ep, c->invitees, c->n_invitees, gen, buf, len);
}

static void call_fill_parts(const call_t *c, oc_call_part *out) {
    for (int k = 0; k < c->n; k++) {
        out[k].user_id = c->parts[k].user_id;
        out[k].slot = c->parts[k].slot;
        memcpy(out[k].device_key, c->parts[k].device_key, OC_CALL_DEVICE_KEY_LEN);
        out[k].codecs = c->parts[k].codecs;
        out[k].flags = (uint8_t)((c->parts[k].detached_ms ? OC_CALL_PART_AWAY : 0) |
                                 (c->parts[k].camera ? OC_CALL_PART_CAMERA : 0) |
                                 (c->parts[k].recorder ? OC_CALL_PART_RECORDER : 0));
    }
}

/* --- the Recorder (CALLS.md §8) ------------------------------------------- */

static __thread conn **g_rec_conns;     /* the loop's connections, for the Recorder's sends */
static __thread int g_rec_ep;

/* A key the Recorder sealed to a participant, sent as from it. */
static void rec_key_for(void *ctx, uint64_t call_id, uint32_t epoch, uint64_t recipient,
                        const uint8_t sealed[OC_CALL_SEALED_LEN]) {
    (void)ctx;
    call_t *c = call_find(call_id);
    int k = c ? call_part_of_user(c, recipient) : -1;
    conn *pc = k >= 0 && c->parts[k].conn_id && g_rec_conns ? find_by_id(g_rec_conns, c->parts[k].conn_id) : NULL;
    if (!pc) return;
    oc_call_key_for kf = { call_id, epoch, OC_CALL_RECORDER_ID, { sealed, OC_CALL_SEALED_LEN } };
    uint8_t buf[256];
    oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    if (oc_encode_call_key_for(&w, OC_PROTOCOL_VERSION, &kf) == OC_OK) call_send(g_rec_ep, pc, buf, w.len);
}

/* A packet the Recorder puts into the call: a NACK or a keyframe request. */
static void rec_inject(void *ctx, uint64_t call_id, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len) {
    (void)ctx;
    if (g_relay) oc_relay_inject(g_relay, call_id, OC_CALL_RECORDER_ID, seq, stream, ct, len);
}

static const oc_callrec_io g_rec_io = { rec_key_for, rec_inject, NULL };

/* The roster as the Recorder must know it: on every change, and its own key
 * for a new epoch. */
static void call_rec_roster(const call_t *c) {
    if (!c->rec) return;
    oc_callrec_part rp[OC_MAX_CALL_PARTICIPANTS];
    uint8_t mine = 0;
    for (int k = 0; k < c->n; k++) {
        rp[k].user = c->parts[k].user_id;
        rp[k].slot = c->parts[k].slot;
        memcpy(rp[k].key, c->parts[k].device_key, OC_CALL_DEVICE_KEY_LEN);
        if (c->parts[k].recorder) mine = c->parts[k].slot;
    }
    oc_callrec_roster(c->rec, c->epoch, mine, rp, c->n, &g_rec_io);
}

/* The engine that makes a recording from its spool, set by main.c when the
 * daemon carries it (CALLREC=1); NULL: nobody records here (CALLS.md §8). */
static const struct oc_callrec_codecs *g_callrec_codecs;
void oc_netloop_set_callrec(const struct oc_callrec_codecs *codecs) { g_callrec_codecs = codecs; }

static oc_dl *g_demo_limits;   /* below: a demo workspace's limits, NULL in any other mode */

/* Whether calls may be recorded here: built in, not turned off by an admin,
 * not a public demo, and the relay up to carry calls at all. */
static int recording_offered(void) {
    return g_callrec_codecs && g_relay && oc_config_get()->call_recording.enabled &&
           !(g_demo_limits && !OC_DEMO_RECORDING);
}

/* The directory recordings are spooled in, under the data directory. */
static void recordings_dir(char *out, size_t cap) {
    const oc_config *cfg = oc_config_get();
    snprintf(out, cap, "%s/recordings", cfg->data_dir ? cfg->data_dir : ".");
}

/* CALL_ROSTER -- the participants, their slots and keys, and the epoch -- to
 * every participant but `except_conn` (0 = all), and to `also_conn` when it is
 * not one: a device its user just moved away from, which sees its slot gone. */
static void call_send_roster(int ep, conn **conns, const call_t *c, uint64_t except_conn, uint64_t also_conn) {
    oc_call_part parts[OC_MAX_CALL_PARTICIPANTS];
    uint64_t cids[OC_MAX_CALL_PARTICIPANTS + 1];
    int nc = 0;
    call_fill_parts(c, parts);
    for (int k = 0; k < c->n; k++) if (c->parts[k].conn_id != except_conn) cids[nc++] = c->parts[k].conn_id;
    if (also_conn) cids[nc++] = also_conn;
    oc_call_roster ro = { c->call_id, c->epoch, (uint16_t)c->n, parts };
    call_rec_roster(c);
    uint8_t buf[2048];
    oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    if (oc_encode_call_roster(&w, OC_PROTOCOL_VERSION, &ro) != OC_OK) return;
    for (int i = 0; i < nc; i++) {
        conn *pc = find_by_id(conns, cids[i]);
        if (pc) call_send(ep, pc, buf, w.len);
    }
}

/* A demo workspace's daily limits (demolimits.h): NULL in any other mode. */
static oc_dl *g_demo_limits;

/* Whether `user` may do one more `k` today; always, outside a demo. */
static int demo_ok(oc_dl_kind k, uint64_t user) {
    return !g_demo_limits || oc_dl_take(g_demo_limits, k, user, now_ms());
}

/* A call is over (REQ-301): its record says how (OC_CALL_END_*), its audience
 * is told, and every participant is off the relay. A call nobody but its
 * starter joined writes nothing more -- Calls home shows it as missed from its
 * record. The slot is freed before anything is sent, so nothing a send sets
 * off can find the call again. */
static void relay_record(void *ctx, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream,
                         const uint8_t *ct, size_t len) {
    (void)ctx;
    call_t *c = call_find(call_id);
    if (c && c->rec) oc_callrec_packet(c->rec, sender, seq, stream, ct, len, wall_ms(), &g_rec_io);
}

/* The Recorders' clocks: what they are missing is asked for again. */
static void call_recorders_tick(void) {
    uint64_t now = wall_ms();
    for (int i = 0; g_calls && i < OC_MAX_CALLS; i++)
        if (g_calls[i].call_id && g_calls[i].rec) oc_callrec_tick(g_calls[i].rec, now, &g_rec_io);
}

static void call_rec_stop(int ep, conn **conns, call_t *c, uint64_t by, int tell);
static void call_finish(int ep, conn **conns, call_t *c, uint8_t reason) {
    if (c->rec) call_rec_stop(ep, conns, c, c->rec_by, 0);
    c->rec_pending = 0;
    call_t done = *c;
    c->call_id = 0;
    c->invitees = NULL;
    c->n_invitees = c->cap_invitees = 0;
    for (int k = 0; k < done.n; k++) audio_revoke(done.parts[k].token);
    if (g_call_dbw) {
        oc_job *j = oc_job_new(OC_JOB_CALL_LOG, 0);
        if (j) {
            j->call_id = done.call_id;
            j->call_log = OC_CALL_LOG_END;
            j->call_reason = reason;
            oc_dbwriter_submit(g_call_dbw, j);
        }
    }
    call_send_state(ep, conns, &done, 1);
    free(done.invitees);
}

/* Take participant `idx` out of `c`: off the relay, its stay closed, and a new
 * epoch for the rest, who rekey (CALLS.md §5.3). The last one out ends the
 * call. `tell_conn`, when not 0, is a connection that was the participant and
 * is still open -- one the relay swept -- and is sent the roster without it, so
 * it knows it is out and can rejoin (PROTOCOL.md §5.17). */
static void call_drop_tell(int ep, conn **conns, call_t *c, int idx, uint64_t tell_conn) {
    audio_revoke(c->parts[idx].token);
    call_log(c, OC_CALL_LOG_LEAVE, c->parts[idx].user_id);
    if (c->parts[idx].conn_id && c->parts[idx].conn_id == c->sharer_conn)
        call_log_event(c, OC_CALL_EV_SHARE_OFF, c->parts[idx].user_id);
    if (c->parts[idx].camera) call_log_event(c, OC_CALL_EV_CAMERA_OFF, c->parts[idx].user_id);
    if (c->rec) oc_callrec_presence(c->rec, c->parts[idx].user_id, 0, wall_ms());
    call_remove_part(c, idx);
    if (call_people(c) == 0) { call_finish(ep, conns, c, OC_CALL_END_LEFT); return; }
    c->epoch++;
    uint64_t id = c->call_id;
    call_send_roster(ep, conns, c, 0, tell_conn);
    call_t *cc = call_find(id);
    if (cc) call_send_state(ep, conns, cc, 0);
}

static void call_drop(int ep, conn **conns, call_t *c, int idx) {
    call_drop_tell(ep, conns, c, idx, 0);
}

/* A participant's connection went (REQ-152). Its seat is held, not emptied:
 * off the relay, so nothing reaches it, but still in the roster -- marked away,
 * so the others can say so -- for call_grace_ms(): long enough for a client to
 * reconnect and rejoin, which takes the seat back (the join's same-user path)
 * in the same stay. A call whose members all lose their connection together,
 * as a front door's failover does, is still there when they come back. The
 * rest are told in a new epoch, as for any change to the roster; a sharer that
 * goes stops sharing at once. */
static void call_conn_closed(int ep, conn **conns, uint64_t conn_id) {
    int idx;
    call_t *c = call_of_conn(conn_id, &idx);
    if (!c) return;
    call_part *pt = &c->parts[idx];
    audio_revoke(pt->token);
    int was_sharer = c->sharer_conn == conn_id;
    if (was_sharer) { c->sharer_conn = 0; call_log_event(c, OC_CALL_EV_SHARE_OFF, pt->user_id); }
    if (pt->camera) call_log_event(c, OC_CALL_EV_CAMERA_OFF, pt->user_id);
    pt->conn_id = 0;
    pt->camera = 0;                  /* a rejoin turns it on again if it wants */
    pt->detached_ms = now_ms();
    if (!pt->detached_ms) pt->detached_ms = 1;
    c->epoch++;
    call_send_roster(ep, conns, c, 0, 0);
    if (was_sharer) call_send_state(ep, conns, c, 0);
}

/* Seats whose grace has run out are dropped as a leave would be. */
static void call_expire_detached(int ep, conn **conns) {
    uint64_t t = now_ms(), grace = call_grace_ms();
    for (int i = 0; i < OC_MAX_CALLS; i++) {
        call_t *c = &g_calls[i];
        /* A demo's calls last at most twenty minutes (demolimits.h). */
        if (g_demo_limits && c->call_id && c->started_at && t - c->started_at >= OC_DEMO_CALL_MAX_MS) {
            call_finish(ep, conns, c, OC_CALL_END_ENDED);
            continue;
        }
        for (int k = c->call_id ? c->n - 1 : -1; k >= 0 && c->call_id; k--)
            if (c->parts[k].detached_ms && t - c->parts[k].detached_ms >= grace)
                call_drop(ep, conns, c, k);   /* swaps the last, already seen, into k */
    }
}

/* The relay swept a participant for silence (CALLS.md §3: a client keeps alive
 * every 5 s, so this is one that vanished). */
static void call_drop_token(int ep, conn **conns, const uint8_t *token) {
    for (int i = 0; i < OC_MAX_CALLS; i++) {
        call_t *c = &g_calls[i];
        if (!c->call_id) continue;
        for (int k = 0; k < c->n; k++)
            if (memcmp(c->parts[k].token, token, audio_token_len()) == 0) {
                call_drop_tell(ep, conns, c, k, c->parts[k].conn_id);
                return;
            }
    }
}

static void send_call_error(int ep, conn *c, uint16_t code, const char *msg) {
    uint8_t buf[256];
    oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_error e = { code, 0, { NULL, 0 }, oc_slice_str(msg) };
    if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) call_send(ep, c, buf, w.len);
}

/* Invitations were just made (REQ-302): a push to each invitee's phones, where
 * their notification settings allow it, treated as a mention (ARCH-103). The
 * desktop's toast comes from CALL_STATE, decided by the client that shows it. */
static void call_push_invites(const call_t *c, const uint64_t *uids, int n, uint64_t inviter) {
    for (int i = 0; i < n; i++)
        if (demo_ok(OC_DL_PUSH, 0)) oc_push_notify_call(cur_push(), c->from_channel, inviter, uids[i]);
}

/* Ask the people in `uids` -- already known to be accounts that may be asked
 * -- who are neither in the call nor asked already, keeping participants plus
 * invitations within the cap (REQ-305). Returns how many were added, left at
 * `added`; or -1, adding none, when they would not fit. Each becomes an
 * invitee for good: declining or leaving does not take that away. */
static int call_add_invites(call_t *c, const uint64_t *uids, size_t n, uint64_t *added) {
    int cap = oc_config_get()->call_max, na = 0;
    for (size_t i = 0; i < n && na < (int)OC_MAX_CALL_INVITES; i++) {
        uint64_t u = uids[i];
        if (call_part_of_user(c, u) >= 0 || call_invited(c, u) >= 0) continue;
        int dup = 0;
        for (int k = 0; k < na; k++) if (added[k] == u) dup = 1;
        if (!dup) added[na++] = u;
    }
    if (call_people(c) + c->n_inv + na > cap) return -1;
    for (int k = 0; k < na; k++) {
        if (call_add_invitee(c, added[k]) != 0) { na = k; break; }
        c->invited[c->n_inv++] = added[k];
    }
    return na;
}

/* The Recorder joins (CALLS.md §8): its row made, it comes in as a
 * participant of its own -- a slot, its key, marked RECORDER, no connection --
 * at a new epoch, so the devices seal their keys to it from now on and never
 * for anything said before. The relay hands it the call's packets from now. */
/* Who these people are, for the recording's picture: asked of the writer for
 * those the Recorder does not know yet (oc_callrec_person). */
static void call_rec_people(call_t *c, const uint64_t *users, int n) {
    if (!c->rec || !g_call_dbw || n <= 0) return;
    oc_job *j = oc_job_new(OC_JOB_REC_PEOPLE, 0);
    if (!j || !(j->call_uids = calloc((size_t)n, sizeof *j->call_uids))) { oc_job_free(j); return; }
    j->call_id = c->call_id;
    for (int i = 0; i < n; i++)
        if (users[i] && !oc_callrec_knows(c->rec, users[i])) j->call_uids[j->n_call_uids++] = users[i];
    if (!j->n_call_uids) { oc_job_free(j); return; }
    oc_dbwriter_submit(g_call_dbw, j);
}

static void call_rec_begin(int ep, conn **conns, call_t *c, uint64_t rec_id, uint64_t by) {
    c->rec_pending = 0;
    if (c->rec || c->n >= (int)OC_MAX_CALL_PARTICIPANTS) return;
    char dir[1200], base[1100];
    recordings_dir(base, sizeof base);
    snprintf(dir, sizeof dir, "%s/%llu", base, (unsigned long long)rec_id);
    c->rec = oc_callrec_start(c->call_id, rec_id, dir, wall_ms());
    if (!c->rec) {
        oc_job *j = g_call_dbw ? oc_job_new(OC_JOB_RECORDING_STOP, 0) : NULL;
        if (j) { j->rec_id = rec_id; oc_dbwriter_submit(g_call_dbw, j); }
        return;
    }
    c->rec_id = rec_id;
    c->rec_by = by;
    call_part *pt = &c->parts[c->n];
    memset(pt, 0, sizeof *pt);
    pt->user_id = OC_CALL_RECORDER_ID;
    pt->slot = call_free_slot(c);
    pt->recorder = 1;
    memcpy(pt->device_key, oc_callrec_public_key(c->rec), OC_CALL_DEVICE_KEY_LEN);
    c->n++;
    c->epoch++;
    uint64_t now = wall_ms();
    for (int k = 0; k < c->n; k++) {
        if (c->parts[k].recorder) continue;
        oc_callrec_presence(c->rec, c->parts[k].user_id, 1, now);
        if (c->parts[k].camera) oc_callrec_camera(c->rec, c->parts[k].user_id, 1, now);
    }
    if (g_relay) oc_relay_set_recorded(g_relay, c->call_id, 1);
    {   /* Everyone in it and everyone asked: who each is, for its picture. */
        uint64_t who[OC_MAX_CALL_PARTICIPANTS + OC_MAX_CALL_INVITES];
        int nw = 0;
        for (int k = 0; k < c->n; k++) if (!c->parts[k].recorder) who[nw++] = c->parts[k].user_id;
        for (int k = 0; k < c->n_inv && nw < (int)(sizeof who / sizeof who[0]); k++) who[nw++] = c->invited[k];
        call_rec_people(c, who, nw);
    }
    call_log_event(c, OC_CALL_EV_RECORD_ON, by);
    call_send_roster(ep, conns, c, 0, 0);   /* the Recorder is given the roster, and makes its key */
    call_send_state(ep, conns, c, 0);
}

/* The Recorder leaves: at a new epoch, so nothing said from now is sealed to
 * it; its keys are wiped, its spool closed, and the recording goes to be
 * processed. `tell`: the rest are sent the roster and the state (not when the
 * call is ending anyway). */
#ifdef OC_TTS
static int export_gate(void *ctx);
#endif
/* A test holds the recordings' worker to read a spool before it is made. */
static int g_callrec_held;
void oc_netloop_hold_callrec(int on) { __atomic_store_n(&g_callrec_held, on ? 1 : 0, __ATOMIC_RELEASE); }
/* No recording is made while read-aloud renders, as no export is (the two
 * together would not fit a managed box), nor while a test holds it. */
static int callrec_gate(void *ctx) {
#ifdef OC_TTS
    if (export_gate(ctx)) return 1;
#endif
    (void)ctx;
    return __atomic_load_n(&g_callrec_held, __ATOMIC_ACQUIRE);
}

/* The recordings' worker, started if calls may be recorded here and it is not
 * yet: as the loop starts, and when a recording stops after the codecs came
 * (oc_netloop_set_callrec, after the start). Those waiting from before are
 * asked for and given it. 0 when it runs. */
static int callrec_ensure(int ep, oc_dbwriter *dbw) {
    if (g_callrec) return 0;
    if (!recording_offered()) return -1;
    char rdir[1100];
    recordings_dir(rdir, sizeof rdir);
    if (mkdir(rdir, 0700) != 0 && errno != EEXIST)
        fprintf(stderr, "callrec: cannot make %s: %s\n", rdir, strerror(errno));
    g_callrec = oc_callrec_worker_start(g_callrec_codecs, g_blobs, rdir, callrec_gate, NULL);
    if (!g_callrec) {
        fprintf(stderr, "callrec: cannot start the recordings' worker; recordings wait\n");
        return -1;
    }
    g_callrec_fd = oc_callrec_worker_eventfd(g_callrec);
    struct epoll_event cev;
    memset(&cev, 0, sizeof cev);
    cev.events = EPOLLIN; cev.data.fd = g_callrec_fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, g_callrec_fd, &cev);
    oc_job *pj = dbw ? oc_job_new(OC_JOB_RECORDINGS_PENDING, 0) : NULL;
    if (pj) oc_dbwriter_submit(dbw, pj);
    return 0;
}

static void call_rec_stop(int ep, conn **conns, call_t *c, uint64_t by, int tell) {
    if (!c->rec) return;
    if (g_relay) oc_relay_set_recorded(g_relay, c->call_id, 0);
    for (int k = 0; k < c->n; k++)
        if (c->parts[k].recorder) { c->parts[k] = c->parts[--c->n]; break; }
    oc_callrec_stop(c->rec);
    c->rec = NULL;
    call_log_event(c, OC_CALL_EV_RECORD_OFF, by);
    oc_job *j = g_call_dbw ? oc_job_new(OC_JOB_RECORDING_STOP, 0) : NULL;
    if (j) { j->rec_id = c->rec_id; oc_dbwriter_submit(g_call_dbw, j); }
    /* Made into the recording now, behind the net loop. */
    char dir[1200], base[1100];
    recordings_dir(base, sizeof base);
    snprintf(dir, sizeof dir, "%s/%llu", base, (unsigned long long)c->rec_id);
    if (callrec_ensure(ep, g_call_dbw) == 0 && oc_callrec_worker_submit(g_callrec, c->rec_id, dir) != 0)
        fprintf(stderr, "callrec: recording %llu waits for the next start: the queue is full\n",
                (unsigned long long)c->rec_id);
    c->rec_id = 0;
    if (!tell) return;
    c->epoch++;
    call_send_roster(ep, conns, c, 0, 0);
    call_send_state(ep, conns, c, 0);
}

/* A subject as a call may have it (CALLS.md §1): not blank, at most
 * OC_CALL_SUBJECT_MAX bytes. */
static int call_subject_ok(oc_slice s) {
    if (!s.ptr || s.len > OC_CALL_SUBJECT_MAX) return 0;
    for (size_t i = 0; i < s.len; i++) if (!isspace((unsigned char)s.ptr[i])) return 1;
    return 0;
}

/* Put connection `jc` in call `c` (CALLS.md §1, PROTOCOL.md §5.17), its user
 * already known to be an invitee: out of any other call first; out of this
 * one and straight back in for a rejoin, with a fresh token and slot -- how a
 * client whose address changed is relayed again; a held seat or another device
 * of the same user taken over, which is the same stay. A new participant is a
 * new stay in the record. */
static void call_join_conn(int ep, conn **conns, call_t *c, conn *jc, const uint8_t *key, uint8_t codecs) {
    uint64_t call_id = c->call_id, jconn = jc->conn_id, uid = jc->user_id;
    int idx;
    call_t *prev = call_of_conn(jconn, &idx);
    int same_stay = 0;
    if (prev == c) {
        audio_revoke(c->parts[idx].token);
        if (c->parts[idx].conn_id == c->sharer_conn) call_log_event(c, OC_CALL_EV_SHARE_OFF, uid);
        if (c->parts[idx].camera) call_log_event(c, OC_CALL_EV_CAMERA_OFF, uid);
        call_remove_part(c, idx);
        same_stay = 1;
    } else if (prev) {
        call_drop(ep, conns, prev, idx);
    }
    jc = find_by_id(conns, jconn);
    c = call_find(call_id);
    if (!c) return;   /* cannot happen: only another call was left */
    if (!jc) { if (call_people(c) == 0) call_finish(ep, conns, c, OC_CALL_END_LEFT); return; }
    /* The same user on another device moves here (one device per user per
     * call); that device is told by a roster without it. */
    uint64_t moved_from = 0;
    int k = call_part_of_user(c, uid);
    if (k >= 0) {
        moved_from = c->parts[k].conn_id;   /* 0 for a held seat: nobody to tell */
        audio_revoke(c->parts[k].token);
        if (c->parts[k].conn_id && c->parts[k].conn_id == c->sharer_conn)
            call_log_event(c, OC_CALL_EV_SHARE_OFF, uid);
        if (c->parts[k].camera) call_log_event(c, OC_CALL_EV_CAMERA_OFF, uid);
        call_remove_part(c, k);
        same_stay = 1;
    }
    if (call_people(c) >= oc_config_get()->call_max) {
        send_call_error(ep, jc, OC_ERR_CALL_FULL, "the call is full");
        if (same_stay) call_log(c, OC_CALL_LOG_LEAVE, uid);
        if (call_people(c) == 0) { call_finish(ep, conns, c, OC_CALL_END_LEFT); return; }
        if (moved_from || same_stay) { c->epoch++; call_send_roster(ep, conns, c, 0, moved_from); call_send_state(ep, conns, c, 0); }
        return;
    }
    uint8_t token[OC_AUDIO_TOKEN_MAX];
    const oc_config *acfg = oc_config_get();
    memcpy(token, acfg->audio_token_prefix, acfg->audio_token_prefix_len);
    if (oc_rand_bytes(token + acfg->audio_token_prefix_len, OC_AUDIO_TOKEN_RAND) != 0) {
        if (same_stay) call_log(c, OC_CALL_LOG_LEAVE, uid);
        if (call_people(c) == 0) call_finish(ep, conns, c, OC_CALL_END_LEFT);
        send_call_error(ep, jc, OC_ERR_INTERNAL, "no randomness");
        return;
    }
    call_part *pt = &c->parts[c->n];
    memset(pt, 0, sizeof *pt);
    pt->user_id = uid;
    pt->conn_id = jconn;
    pt->slot = call_free_slot(c);
    memcpy(pt->token, token, audio_token_len());
    memcpy(pt->device_key, key, OC_CALL_DEVICE_KEY_LEN);
    pt->codecs = codecs;
    c->n++;
    c->epoch++;
    call_uninvite(c, uid);
    if (!same_stay) call_log(c, OC_CALL_LOG_JOIN, uid);
    if (c->rec) { oc_callrec_presence(c->rec, uid, 1, wall_ms()); call_rec_people(c, &uid, 1); }
    /* Register the participant + token with the relay (ARCH-31). */
    audio_authorize(c->call_id, pt->user_id, pt->conn_id, token);
    oc_call_part parts[OC_MAX_CALL_PARTICIPANTS];
    call_fill_parts(c, parts);
    oc_call_joined jd = { c->call_id, audio_advertised_port(), { token, audio_token_len() },
                          pt->slot, c->epoch, c->starter, c->started_at, (uint16_t)c->n, parts };
    uint8_t buf[2048];
    oc_wbuf jw; oc_wbuf_init(&jw, buf, sizeof buf);
    if (oc_encode_call_joined(&jw, OC_PROTOCOL_VERSION, &jd) == OC_OK) call_send(ep, jc, buf, jw.len);
    call_send_roster(ep, conns, c, jconn, moved_from);
    call_send_state(ep, conns, c, 0);
}

/* Fill an on-wire attachment-entry array from the DB's attachment metadata
 * (REQ-140). Returns the count written (capped at OC_MAX_ATTACH). Shared by the
 * BROADCAST and THREAD_REPLY encoders so every recipient — live or via backfill/
 * thread listing — sees the attachments inline. */
static uint16_t fill_attach_entries(oc_attach_entry *out, const oc_attach_meta *att, size_t n) {
    if (n > OC_MAX_ATTACH) n = OC_MAX_ATTACH;
    for (size_t i = 0; i < n; i++) {
        out[i].id = att[i].id;
        out[i].filename = oc_slice_str(att[i].filename ? att[i].filename : "");
        out[i].mime = oc_slice_str(att[i].mime ? att[i].mime : "");
        out[i].size = att[i].size;
        out[i].reclaimed = att[i].reclaimed;
        out[i].media_kind = att[i].media_kind;
        out[i].duration_ms = att[i].duration_ms;
        out[i].width = att[i].width;
        out[i].height = att[i].height;
        out[i].poster_id = att[i].poster_id;
        out[i].title = oc_slice_str(att[i].title ? att[i].title : "");
        out[i].language = oc_slice_str(att[i].language ? att[i].language : "");
    }
    return (uint16_t)n;
}

static void broadcast_set_attach(oc_broadcast *b, const oc_attach_meta *att, size_t n) {
    b->n_attach = fill_attach_entries(b->attach, att, n);
}

/* Append encoded bytes to a connection and try to flush; close it on error. */
static void send_bytes(int ep, conn **conns, int fd, const uint8_t *buf, size_t len) {
    conn *c = conns[fd];
    if (!c) return;
    if (out_append(c, buf, len) != 0 || flush_out(c) < 0) {
        conn_close(ep, conns, fd);
        return;
    }
    update_interest(ep, c);
}

/* --- Handshake response ------------------------------------------------- */

/* Build WELCOME/REJECT for a HELLO into the connection's out buffer.
 * Returns 0 to keep the connection, -1 to close it (fatal REJECT/malformed). */
static int handle_hello(conn *c, oc_rbuf *payload, oc_dbwriter *dbw) {
    oc_hello h;
    oc_wbuf w;
    uint8_t tmp[128];
    if (oc_decode_hello(payload, &h) != OC_OK) {
        oc_wbuf_init(&w, tmp, sizeof tmp);
        oc_reject rej = { OC_ERR_MALFORMED_FRAME, oc_slice_str("bad HELLO") };
        oc_encode_reject(&w, &rej);
        out_append(c, tmp, w.len);
        return -1;
    }
    uint16_t chosen = 0, code = 0;
    if (oc_negotiate_version(h.min_version, h.max_version,
                             OC_PROTOCOL_VERSION, OC_PROTOCOL_VERSION,
                             &chosen, &code) != OC_OK) {
        oc_wbuf_init(&w, tmp, sizeof tmp);
        oc_reject rej = { code, oc_slice_str("unsupported protocol version") };
        oc_encode_reject(&w, &rej);
        out_append(c, tmp, w.len);
        return -1;
    }
    oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_welcome wel = { chosen, now_ms() };
    oc_encode_welcome(&w, &wel);
    out_append(c, tmp, w.len);
    c->version = chosen;   /* what every later frame on this connection must carry */

    /* Immediately say which sources this deployment signs people in with
     * (AUTH.md §8.1). A client draws one control per entry; resuming a session is
     * always accepted and is not listed. */
    {
        uint8_t cbuf[1024]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
        uint8_t methods = oc_dbwriter_auth_methods(dbw);
        oc_auth_challenge ch;
        memset(&ch, 0, sizeof ch);
        if (methods & OC_AUTH_LOCAL)
            ch.sources[ch.n_sources++] = (oc_auth_source){
                oc_slice_str(OC_SOURCE_ID_LOCAL), OC_SOURCE_LOCAL, oc_slice_str("Password") };
        if (methods & OC_AUTH_OIDC)
            ch.sources[ch.n_sources++] = (oc_auth_source){
                oc_slice_str(OC_SOURCE_ID_RELAY), OC_SOURCE_RELAY,
                oc_slice_str("Continue in your browser") };
        /* Each direct connection, by the operator's own label (AUTH.md §8.5). */
        static const char *const IDS[OC_OIDC_MAX_CONNECT] = { "oidc-1", "oidc-2", "oidc-3", "oidc-4" };
        for (int i = 0; i < g_n_direct && ch.n_sources < OC_MAX_SOURCES; i++)
            ch.sources[ch.n_sources++] = (oc_auth_source){
                .id = oc_slice_str(IDS[i]), .kind = OC_SOURCE_OIDC, .label = oc_slice_str(g_direct[i].label) };
        oc_encode_auth_challenge(&cw, OC_PROTOCOL_VERSION, &ch);
        out_append(c, cbuf, cw.len);
    }
    return 0;
}

/* --- AUTH_BEGIN: the relay's authorize URL (AUTH.md §8.1) ---------------- */

/* RFC 8252: a native client's redirect is loopback, plain http, with a port of
 * its choosing. Anything else is refused before it is echoed into a URL the
 * person's browser will follow — a token delivered anywhere else is a token
 * delivered to somebody else. */
static int is_loopback_redirect(const char *u, size_t n) {
    static const char *const HOSTS[] = { "http://127.0.0.1", "http://localhost", "http://[::1]" };
    for (size_t h = 0; h < sizeof HOSTS / sizeof HOSTS[0]; h++) {
        size_t hl = strlen(HOSTS[h]);
        if (n <= hl || strncmp(u, HOSTS[h], hl) != 0) continue;
        const char *p = u + hl, *end = u + n;
        if (*p == ':') {                       /* optional :port, digits only */
            p++;
            const char *d = p;
            while (p < end && *p >= '0' && *p <= '9') p++;
            if (p == d || p - d > 5) return 0;
        }
        if (p == end) return 1;
        if (*p != '/') return 0;               /* "127.0.0.1.evil.example" ends here */
        for (; p < end; p++)
            if ((unsigned char)*p <= 0x20 || *p == '#' || (unsigned char)*p >= 0x7f) return 0;
        return 1;
    }
    return 0;
}

static int is_challenge(const char *s, size_t n) {
    if (n != 43) return 0;                     /* base64url(SHA-256), unpadded */
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_')) return 0;
    }
    return 1;
}

/* Percent-encode everything but RFC 3986's unreserved set. -1 if it won't fit. */
static int pct_append(char *out, size_t cap, size_t *o, const char *in, size_t n) {
    static const char HEX[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        int plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~';
        if (*o + (plain ? 1u : 3u) >= cap) return -1;
        if (plain) out[(*o)++] = (char)c;
        else { out[(*o)++] = '%'; out[(*o)++] = HEX[c >> 4]; out[(*o)++] = HEX[c & 15]; }
    }
    out[*o] = '\0';
    return 0;
}

static void send_auth_error(conn *c, uint16_t code, const char *what) {
    uint8_t ebuf[160]; oc_wbuf ew; oc_wbuf_init(&ew, ebuf, sizeof ebuf);
    oc_error e = { code, 0, oc_slice_str("auth"), oc_slice_str(what) };
    oc_encode_error(&ew, c->version, &e);
    out_append(c, ebuf, ew.len);
}

/* The daemon builds the whole URL, so the client never assembles or parses an
 * operator's string and the audience reaches the relay from the one party that
 * knows it. Nothing is kept: the challenge rides the URL out and comes back
 * inside the token as `nonce` (§8.2). */
static void handle_auth_begin_local(conn *c, const oc_auth_begin *b, oc_dbwriter *dbw);

static void handle_auth_begin(conn *c, const oc_auth_begin *b, oc_dbwriter *dbw) {
    if (b->source.len == strlen(OC_SOURCE_ID_LOCAL) &&
        memcmp(b->source.ptr, OC_SOURCE_ID_LOCAL, b->source.len) == 0) {
        handle_auth_begin_local(c, b, dbw);
        return;
    }
    int di = direct_index(b->source.ptr, b->source.len);
    if (di >= 0) { handle_auth_begin_direct(c, b, di); return; }
    const char *origin = oc_dbwriter_relay_origin(dbw);
    const char *aud = oc_dbwriter_oidc_audience(dbw);
    if (!(oc_dbwriter_auth_methods(dbw) & OC_AUTH_OIDC) || !origin[0] || !aud[0] ||
        b->source.len != strlen(OC_SOURCE_ID_RELAY) ||
        memcmp(b->source.ptr, OC_SOURCE_ID_RELAY, b->source.len) != 0) {
        send_auth_error(c, OC_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          oc_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    char url[2048];
    size_t o = (size_t)snprintf(url, sizeof url, "%s" OC_CENTRAL_OIDC "/authorize?workspace=", origin);
    if (o >= sizeof url ||
        pct_append(url, sizeof url, &o, aud, strlen(aud)) != 0) goto too_long;
    if (o + 14 >= sizeof url) goto too_long;
    memcpy(url + o, "&redirect_uri=", 15); o += 14;
    if (pct_append(url, sizeof url, &o, (const char *)b->redirect_uri.ptr, b->redirect_uri.len) != 0)
        goto too_long;
    if (o + 7 >= sizeof url) goto too_long;
    memcpy(url + o, "&nonce=", 8); o += 7;
    if (pct_append(url, sizeof url, &o, (const char *)b->challenge.ptr, b->challenge.len) != 0)
        goto too_long;
    {
        uint8_t rbuf[2200]; oc_wbuf rw; oc_wbuf_init(&rw, rbuf, sizeof rbuf);
        oc_auth_redirect ar = { oc_slice_str(url) };
        if (oc_encode_auth_redirect(&rw, c->version, &ar) == OC_OK) out_append(c, rbuf, rw.len);
    }
    return;
too_long:
    send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
}

/* --- direct connections (AUTH.md §8.5) ------------------------------------- */

#define DIRECT_TTL_MS     (10u * 60u * 1000u)
#define DIRECT_MAX        256
#define DIRECT_PER_SOURCE 16

/* A sign-in begun with a direct connection, waiting for its code: the state the
 * provider sends back, the daemon's own PKCE verifier and the nonce it put in
 * the request, the client's challenge, and the redirect the provider will
 * check the exchange against. */
typedef struct {
    int      used, idx;
    char     state[48], verifier[48], nonce[48], challenge[48], source[46];
    char     redirect[600];
    uint64_t expires_ms;
} direct_pending;

static __thread direct_pending g_pending[DIRECT_MAX];

void oc_netloop_set_direct(struct oc_oidcrp *rp, const oc_oidc_connect *conns, int n) {
    g_rp = rp;
    g_n_direct = n < 0 ? 0 : n > OC_OIDC_MAX_CONNECT ? OC_OIDC_MAX_CONNECT : n;
    for (int i = 0; i < g_n_direct; i++) {
        g_direct[i] = conns[i];
        memset(g_direct[i].secret, 0, sizeof g_direct[i].secret);   /* the worker's alone */
    }
}

/* "oidc-<n>" for a configured connection: its index, or -1. */
static int direct_index(const uint8_t *s, size_t n) {
    if (n != 6 || memcmp(s, "oidc-", 5) != 0 || s[5] < '1' || s[5] > '0' + g_n_direct) return -1;
    return s[5] - '1';
}

/* 32 random bytes, base64url. 0 or -1. */
static int rand64(char out[48]) {
    uint8_t raw[32];
    char enc[48];
    if (oc_rand_bytes(raw, sizeof raw) != 0) return -1;
    size_t n = oc_base64url_encode(raw, sizeof raw, enc);
    oc_e2e_wipe(raw, sizeof raw);
    if (n == 0 || n >= 48) return -1;
    memcpy(out, enc, n + 1);
    return 0;
}

static void handle_auth_begin_direct(conn *c, const oc_auth_begin *b, int idx) {
    char authz[512];
    if (!g_rp || !oc_oidcrp_ready(g_rp, idx, authz, sizeof authz)) {
        send_auth_error(c, OC_ERR_AUTH_SOURCE_UNAVAILABLE, "the sign-in provider cannot be reached");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          oc_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len) || b->redirect_uri.len >= 560) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    uint64_t now = now_ms();
    char key[OC_SRC_LEN];
    oc_source_key(c->source, key, sizeof key);
    direct_pending *slot = NULL;
    int mine = 0;
    for (int i = 0; i < DIRECT_MAX; i++) {
        if (g_pending[i].used && now >= g_pending[i].expires_ms) { oc_e2e_wipe(&g_pending[i], sizeof g_pending[i]); }
        if (!g_pending[i].used) { if (!slot) slot = &g_pending[i]; continue; }
        if (!strcmp(g_pending[i].source, key)) mine++;
    }
    if (!slot || mine >= DIRECT_PER_SOURCE) {
        send_auth_error(c, OC_ERR_AUTH_RATE_LIMITED, "too many sign-ins under way");
        return;
    }
    direct_pending p;
    memset(&p, 0, sizeof p);
    p.idx = idx;
    snprintf(p.source, sizeof p.source, "%s", key);
    memcpy(p.challenge, b->challenge.ptr, b->challenge.len);
    /* The redirect as the provider will see it: `localhost` where the connection
     * says its provider matches that name. */
    char ru[600];
    snprintf(ru, sizeof ru, "%.*s", (int)b->redirect_uri.len, (const char *)b->redirect_uri.ptr);
    if (g_direct[idx].localhost && strncmp(ru, "http://127.0.0.1", 16) == 0)
        snprintf(p.redirect, sizeof p.redirect, "http://localhost%s", ru + 16);
    else
        snprintf(p.redirect, sizeof p.redirect, "%s", ru);
    uint8_t h[32];
    char cc[48];
    if (rand64(p.state) || rand64(p.verifier) || rand64(p.nonce) ||
        mbedtls_sha256((const unsigned char *)p.verifier, strlen(p.verifier), h, 0) != 0 ||
        oc_base64url_encode(h, sizeof h, cc) >= sizeof cc) {
        send_auth_error(c, OC_ERR_INTERNAL, "internal");
        return;
    }
    char url[2400];
    size_t o = (size_t)snprintf(url, sizeof url, "%s%sresponse_type=code&scope=openid%%20email%%20profile&client_id=",
                                authz, strchr(authz, '?') ? "&" : "?");
    int bad = o >= sizeof url || pct_append(url, sizeof url, &o, g_direct[idx].client_id, strlen(g_direct[idx].client_id));
    static const char *const K[] = { "&redirect_uri=", "&state=", "&nonce=", "&code_challenge=" };
    const char *V[] = { p.redirect, p.state, p.nonce, cc };
    for (int k = 0; !bad && k < 4; k++) {
        size_t kl = strlen(K[k]);
        if (o + kl >= sizeof url) { bad = 1; break; }
        memcpy(url + o, K[k], kl + 1); o += kl;
        bad = pct_append(url, sizeof url, &o, V[k], strlen(V[k])) != 0;
    }
    if (!bad && o + 28 < sizeof url) { memcpy(url + o, "&code_challenge_method=S256", 28); o += 27; }
    else bad = 1;
    if (bad) { send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long"); return; }
    p.used = 1;
    p.expires_ms = now + DIRECT_TTL_MS;
    *slot = p;
    oc_e2e_wipe(&p, sizeof p);
    uint8_t rbuf[2600]; oc_wbuf rw; oc_wbuf_init(&rw, rbuf, sizeof rbuf);
    oc_auth_redirect ar = { oc_slice_str(url) };
    if (oc_encode_auth_redirect(&rw, c->version, &ar) == OC_OK) out_append(c, rbuf, rw.len);
}

/* AUTH for a direct connection: the code and state from the provider, and the
 * client's verifier. The state names the sign-in -- once -- and the verifier
 * must be the one the client's challenge was the hash of; then the worker
 * exchanges the code. A refusal goes through the writer like any other, to be
 * counted, audited and answered. */
static void handle_auth_direct(conn *c, const oc_auth *a, int idx, oc_dbwriter *dbw) {
    uint64_t now = now_ms();
    direct_pending *p = NULL;
    for (int i = 0; i < DIRECT_MAX; i++)
        if (g_pending[i].used && now < g_pending[i].expires_ms && g_pending[i].idx == idx &&
            a->state.len == strlen(g_pending[i].state) &&
            oc_ct_eq(a->state.ptr, g_pending[i].state, a->state.len)) { p = &g_pending[i]; break; }
    const char *why = !p ? "state" :
                      !oc_jwt_nonce_matches(p->challenge, a->proof.ptr, a->proof.len) ? "verifier" :
                      a->credential.len == 0 || a->credential.len >= 1024 ? "code" : NULL;
    char code[1024];
    snprintf(code, sizeof code, "%.*s", (int)(a->credential.len < 1024 ? a->credential.len : 0), (const char *)a->credential.ptr);
    if (!why && oc_oidcrp_exchange(g_rp, idx, c->conn_id, code, p->redirect, p->verifier, p->nonce, c->source) != 0)
        why = "busy";
    if (p) oc_e2e_wipe(p, sizeof *p);   /* one use, whatever came of it */
    oc_e2e_wipe(code, sizeof code);
    if (!why) return;
    oc_job *j = oc_job_new(OC_JOB_AUTH, c->conn_id);
    oc_direct_auth *d = j ? calloc(1, sizeof *d) : NULL;
    if (!d) { if (j) oc_job_free(j); send_auth_error(c, OC_ERR_INTERNAL, "internal"); return; }
    d->err = strcmp(why, "busy") ? OC_ERR_AUTH_INVALID_TOKEN : OC_ERR_AUTH_SOURCE_UNAVAILABLE;
    snprintf(d->reason, sizeof d->reason, "%s", why);
    j->method = OC_AUTH_OIDC;
    j->direct = d;
    memcpy(j->source, c->source, sizeof j->source);
    oc_dbwriter_submit(dbw, j);
}

/* A local account signs in on this daemon's own pages (AUTH.md §8.10). The
 * answer is a PATH: whether the browser reaches it directly or through the
 * client's loopback tunnel is the client's call, made from how it judged this
 * daemon's certificate, so the daemon names no host. */
static void handle_auth_begin_local(conn *c, const oc_auth_begin *b, oc_dbwriter *dbw) {
    if (!oc_dbwriter_local_browser(dbw)) {
        send_auth_error(c, OC_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          oc_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    char url[1024];
    size_t o = (size_t)snprintf(url, sizeof url, "/signin?redirect_uri=");
    if (pct_append(url, sizeof url, &o, (const char *)b->redirect_uri.ptr, b->redirect_uri.len) != 0 ||
        o + 7 >= sizeof url) {
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
        return;
    }
    memcpy(url + o, "&nonce=", 8); o += 7;
    if (pct_append(url, sizeof url, &o, (const char *)b->challenge.ptr, b->challenge.len) != 0) {
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
        return;
    }
    uint8_t rbuf[1200]; oc_wbuf rw; oc_wbuf_init(&rw, rbuf, sizeof rbuf);
    oc_auth_redirect ar = { oc_slice_str(url) };
    if (oc_encode_auth_redirect(&rw, c->version, &ar) == OC_OK) out_append(c, rbuf, rw.len);
}

/* --- device codes (AUTH.md §8.11) ----------------------------------------- */

/* A client with no browser of its own asks for a code: the person enters it on
 * the /device page, on any device. Bound to the client's challenge, so what the
 * page's sign-in mints is good only with the client's verifier. */
static void handle_device_begin(conn *c, const oc_auth_device_begin *b, oc_dbwriter *dbw) {
    if (!oc_dbwriter_local_browser(dbw) || !g_devcodes ||
        b->source.len != strlen(OC_SOURCE_ID_LOCAL) ||
        memcmp(b->source.ptr, OC_SOURCE_ID_LOCAL, b->source.len) != 0) {
        send_auth_error(c, OC_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        send_auth_error(c, OC_ERR_AUTH_INVALID_TOKEN, "not a challenge");
        return;
    }
    char ch[48], key[OC_SRC_LEN], dcode[OC_DEVICE_CODE_LEN + 1], ucode[OC_USER_CODE_LEN + 1];
    memcpy(ch, b->challenge.ptr, b->challenge.len); ch[b->challenge.len] = '\0';
    oc_source_key(c->source, key, sizeof key);
    if (oc_devcodes_begin(g_devcodes, key, c->source, ch, now_ms(), dcode, ucode) != 0) {
        send_auth_error(c, OC_ERR_AUTH_RATE_LIMITED, "too many sign-in codes waiting");
        return;
    }
    uint64_t ttl = __atomic_load_n(&g_device_ttl_ms, __ATOMIC_RELAXED);
    if (!ttl) ttl = OC_DEVICE_TTL_MS;
    uint8_t buf[256]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
    oc_auth_device ad = { oc_slice_str(dcode), oc_slice_str(ucode), oc_slice_str("/device"),
                          (uint16_t)oc_devcodes_interval(g_devcodes), (uint16_t)(ttl / 1000u ? ttl / 1000u : 1) };
    if (oc_encode_auth_device(&w, c->version, &ad) == OC_OK) out_append(c, buf, w.len);
    oc_e2e_wipe(dcode, sizeof dcode);
}

/* Has the code been approved? Its secret, not the code a person sees, is what
 * collects the token. */
static void handle_device_poll(conn *c, const oc_auth_device_poll *dp) {
    char dcode[OC_DEVICE_CODE_LEN + 1];
    if (!g_devcodes || dp->device_code.len != OC_DEVICE_CODE_LEN) {
        send_auth_error(c, OC_ERR_AUTH_EXPIRED, "no such sign-in code");
        return;
    }
    memcpy(dcode, dp->device_code.ptr, OC_DEVICE_CODE_LEN); dcode[OC_DEVICE_CODE_LEN] = '\0';
    char *tok = NULL;
    unsigned interval = OC_DEVICE_INTERVAL_S;
    int st = oc_devcodes_poll(g_devcodes, dcode, now_ms(), &tok, &interval);
    /* Waiting on a live code is not idling: the person may take longer to
     * approve than a connection is given to sign in, and closing it would only
     * make the client dial again -- or lose the token it has just collected, if
     * the close lands before its AUTH. The code's own life bounds the wait. */
    if (st == OC_DEV_PENDING || st == OC_DEV_SLOW || st == OC_DEV_TOKEN) c->accepted_ms = now_ms();
    switch (st) {
    case OC_DEV_PENDING: send_auth_error(c, OC_ERR_AUTH_PENDING, "not approved yet"); break;
    case OC_DEV_SLOW: {
        char why[48];
        snprintf(why, sizeof why, "poll every %u seconds", interval);
        send_auth_error(c, OC_ERR_AUTH_SLOW_DOWN, why);
        break; }
    case OC_DEV_DENIED:  send_auth_error(c, OC_ERR_AUTH_DENIED, "refused on the sign-in page"); break;
    case OC_DEV_GONE:    send_auth_error(c, OC_ERR_AUTH_EXPIRED, "the sign-in code expired"); break;
    case OC_DEV_TOKEN: {
        uint8_t buf[4096]; oc_wbuf w; oc_wbuf_init(&w, buf, sizeof buf);
        oc_auth_device_token t = { oc_slice_str(tok) };
        if (oc_encode_auth_device_token(&w, c->version, &t) == OC_OK) out_append(c, buf, w.len);
        oc_e2e_wipe(buf, sizeof buf);
        oc_e2e_wipe(tok, strlen(tok));
        free(tok);
        break; }
    }
    oc_e2e_wipe(dcode, sizeof dcode);
}

/* --- Frame dispatch ----------------------------------------------------- */

/* Queue a non-fatal SEND_RATE_LIMITED error echoing the offending idempotency
 * token (so the client can correlate the dropped send). Returns out_append's
 * result: 0 keep the connection, -1 (buffer full) -> caller closes. */
/* SEND_RATE_LIMITED for a frame that is not a send: `context` is the id it
 * named (big-endian, as EDIT_ERR carries one), 0 for none. */
static int reject_rate(conn *c, uint64_t id, const char *why) {
    uint8_t tmp[96], ctxb[8]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(id >> (56 - 8 * i));
    oc_slice ctx = { ctxb, id ? 8u : 0u };
    oc_error e = { OC_ERR_SEND_RATE_LIMITED, 0, ctx, oc_slice_str(why) };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}

/* A demo's refusal: an ERROR saying which limit, with `ctx` (an idempotency
 * key, or nothing) for the client to match it to what it asked. */
static int demo_refuse(conn *c, const uint8_t *ctx, size_t ctx_len, oc_dl_kind k) {
    uint8_t tmp[320]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_error e = { OC_ERR_DEMO_LIMIT, 0, { ctx, ctx_len }, oc_slice_str(oc_dl_why(k)) };
    if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) != OC_OK) return -1;
    return out_append(c, tmp, w.len);
}

/* A write to a live encrypted DM from a device that is not one of its two
 * (PRIVATE-DM.md): it could only be read as plain text, so it is not taken. */
static int pdm_forbid(conn *c, const uint8_t *ctx, size_t ctx_len) {
    uint8_t tmp[160]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_error e = { OC_ERR_FORBIDDEN, 0, { ctx, ctx_len },
                   oc_slice_str("this encrypted conversation is on another device") };
    if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) != OC_OK) return -1;
    return out_append(c, tmp, w.len);
}

static int reject_send_rate(conn *c, const uint8_t idem[OC_IDEM_LEN]) {
    uint8_t tmp[96]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_slice ctx = { idem, OC_IDEM_LEN };
    oc_error e = { OC_ERR_SEND_RATE_LIMITED, 0, ctx, oc_slice_str("send rate exceeded") };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}

/* A body past OC_MAX_BODY_SIZE that still fits in a frame decodes, but the
 * BROADCAST encoder refuses it: taken, it would be stored and acknowledged and
 * then reach nobody. So it is refused here, before any job, and the connection
 * goes on (PROTOCOL.md §5.1). */
static int reject_body_too_large(conn *c, const uint8_t idem[OC_IDEM_LEN]) {
    uint8_t tmp[128]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_slice ctx = { idem, OC_IDEM_LEN };
    oc_error e = { OC_ERR_BODY_TOO_LARGE, 0, ctx, oc_slice_str(oc_error_text(OC_ERR_BODY_TOO_LARGE)) };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}


/* --- Voice input (REQ-296-300, ARCH-112) -------------------------------- */

/* Refuse a segment: an ERROR naming it (its id, big-endian, in `context`). */
static int stt_refuse(conn *c, uint32_t segment_id, uint16_t code, const char *why) {
    uint8_t ctx[4] = { (uint8_t)(segment_id >> 24), (uint8_t)(segment_id >> 16),
                       (uint8_t)(segment_id >> 8), (uint8_t)segment_id };
    uint8_t tmp[160]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_error e = { code, 0, { ctx, sizeof ctx }, oc_slice_str(why) };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}

#ifdef OC_STT
/* Segments per connection per minute (OC_STT_SEGS_PER_MIN): free talk sends one
 * every few seconds; this bounds a client sending far faster than anyone talks. */
static int stt_rate_ok(conn *c) {
    uint64_t now = now_ms();
    if (now - c->stt_win_start >= 60000u) { c->stt_win_start = now; c->stt_count = 0; }
    if (c->stt_count >= (unsigned)OC_STT_SEGS_PER_MIN) return 0;
    c->stt_count++;
    return 1;
}

static size_t stt_waiting(uint64_t conn_id) {
    size_t n = 0;
    for (stt_pend *p = g_stt_pend; p; p = p->next) if (p->conn_id == conn_id) n++;
    return n;
}

static stt_pend *stt_find(uint64_t req) {
    for (stt_pend *p = g_stt_pend; p; p = p->next) if (p->req == req) return p;
    return NULL;
}

static void stt_free(stt_pend *p) {
    free(p->pcm);
    for (size_t i = 0; i < p->n_names; i++) free(p->names[i]);
    free(p->names);
    free(p->text);
    free(p);
}

static void stt_unlink(stt_pend *x) {
    for (stt_pend **pp = &g_stt_pend; *pp; pp = &(*pp)->next)
        if (*pp == x) { *pp = x->next; stt_free(x); return; }
}

static void stt_append(stt_pend *x) {
    stt_pend **pp = &g_stt_pend;
    while (*pp) pp = &(*pp)->next;
    x->next = NULL;
    *pp = x;
}

/* A connection closed: whatever it had waiting is dropped, audio included. A
 * segment already with the worker comes back to nobody and is freed then. */
static void stt_drop_conn(uint64_t conn_id) {
    for (stt_pend **pp = &g_stt_pend; *pp;) {
        stt_pend *x = *pp;
        if (x->conn_id == conn_id) { *pp = x->next; stt_free(x); }
        else pp = &x->next;
    }
}
#endif

/* --- Attachment transfer (REQ-140/141, ARCH-69) ------------------------- */

static int send_transfer_error(conn *c, uint64_t aid, uint16_t code);
static void preview_submit(uint64_t attachment_id, const char *storage_key, const char *mime);

#ifdef OC_TTS
/* Start streaming a stored rendering: open the blob, then AUDIO_INFO and the
 * pump, exactly as an attachment download does (ARCH-69). Returns -1 if the
 * connection was told about a failure instead. */
static int audio_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes) {
    conn_xfer *x = &c->xfer;
    oc_xfer_job *j = oc_xfer_job_new(OC_XFER_OPEN_R, c->conn_id);
    if (!j || !key || !(j->key = strdup(key))) {
        oc_xfer_job_free(j);
        int fd = c->fd;
        send_transfer_error(c, x->audio_message_id, OC_ERR_INTERNAL);
        if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        return -1;
    }
    x->remaining = bytes;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    x->in_flight = 1;
    oc_xferpool_submit(g_xfers, j);
    update_interest(ep, c);
    return 0;
}

/* Read-aloud's per-connection limit, the shape of send_rate_ok: a fixed window,
 * counted on the connection, so one client cannot occupy the render worker. */
static int audio_rate_ok(conn *c) {
    uint64_t now = now_ms();
    if (now - c->audio_win_start >= 60000u) { c->audio_win_start = now; c->audio_count = 0; }
    if (c->audio_count >= (unsigned)OC_TTS_GETS_PER_MIN) return 0;
    c->audio_count++;
    return 1;
}

/* The engine's voices as one comma-separated string, which is how the dbwriter
 * is told what it may choose from without knowing anything about the model. */
static char *tts_voice_list(void) {
    char buf[512];
    size_t n = 0;
    for (int i = 0; g_tts_engine && i < g_tts_engine->voices; i++) {
        const char *id = g_tts_engine->voice_id ? g_tts_engine->voice_id(i) : NULL;
        if (!id) break;
        n += (size_t)snprintf(buf + n, sizeof buf - n, "%s%s", n ? "," : "", id);
        if (n >= sizeof buf) { n = sizeof buf - 1; break; }
    }
    buf[n] = '\0';
    return strdup(buf);
}
#endif

/* Soft pending-output target while streaming a download: the pump tops the
 * output buffer up to here and lets the rest follow on the next writable
 * wakeup, so a 100 MiB download never buffers in full. Well under the 1 MiB
 * hard output cap. Also the upload receive window advertised to the client. */
#define OC_DOWNLOAD_SOFT_CAP  (256u * 1024u)
#define OC_UPLOAD_WINDOW      (OC_ATTACH_CHUNK_SIZE * 8u)

/* Non-fatal transfer error carrying the attachment id in `context` (8 bytes,
 * big-endian) so the client can correlate, then reset the transfer. Returns
 * out_append's result (0 keep, -1 buffer full -> caller closes). */
static int send_transfer_error(conn *c, uint64_t aid, uint16_t code) {
    /* For a rendering the id in `context` is the message's, which is what the
     * client asked by and the only id it knows. */
    if (c->xfer.audio && c->xfer.audio_message_id) aid = c->xfer.audio_message_id;
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(aid >> (56 - 8 * i));
    uint8_t tmp[96]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_slice ctx = { ctxb, 8 };
    oc_error e = { code, 0, ctx, oc_slice_str("transfer error") };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    int rc = out_append(c, tmp, w.len);
    xfer_reset(&c->xfer);
    return rc;
}

/* Read-aloud is not running here -- not built in, or built in with no engine --
 * so a request for speech is refused by name and the connection stays open, the
 * same answer from either build (READ-ALOUD.md §6). Preview is message 0. The
 * frame is send_transfer_error's, but nothing was started, so a download already
 * running on the connection is left alone. */
static int tts_refuse(conn *c, uint64_t message_id) {
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(message_id >> (56 - 8 * i));
    uint8_t tmp[96]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_error e = { OC_ERR_TTS_UNAVAILABLE, 0, { ctxb, 8 }, oc_slice_str("transfer error") };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}

/* The export of a video message is refused by name and the connection stays
 * open: not built in, turned off, or busy (ARCH-135). Nothing was started, so a
 * download already running on the connection is left alone, as tts_refuse. */
static int export_refuse(conn *c, uint64_t attachment_id, uint16_t code) {
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(attachment_id >> (56 - 8 * i));
    uint8_t tmp[96]; oc_wbuf w; oc_wbuf_init(&w, tmp, sizeof tmp);
    oc_error e = { code, 0, { ctxb, 8 }, oc_slice_str("transfer error") };
    oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
    return out_append(c, tmp, w.len);
}

/* Start streaming a stored copy: open the blob, then EXPORT_INFO and the pump,
 * exactly as an attachment download does (ARCH-69). -1 if the connection was
 * told about a failure instead. */
static int export_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes, uint32_t duration_ms) {
    conn_xfer *x = &c->xfer;
    oc_xfer_job *j = oc_xfer_job_new(OC_XFER_OPEN_R, c->conn_id);
    if (!j || !key || !(j->key = strdup(key))) {
        oc_xfer_job_free(j);
        int fd = c->fd;
        send_transfer_error(c, x->attachment_id, OC_ERR_INTERNAL);
        if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        return -1;
    }
    j->attachment_id = x->attachment_id;
    x->export_duration_ms = duration_ms;
    x->remaining = bytes;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    x->in_flight = 1;
    oc_xferpool_submit(g_xfers, j);
    update_interest(ep, c);
    return 0;
}

/* A copy the worker just made, if one is held for `attachment_id`; the stale
 * ones are let go on the way. */
static const export_fresh *export_fresh_find(uint64_t attachment_id) {
    uint64_t now = now_ms();
    export_fresh **link = &g_export_fresh;
    const export_fresh *hit = NULL;
    while (*link) {
        export_fresh *f = *link;
        if (now - f->at_ms > EXPORT_FRESH_MS) { *link = f->next; free(f); continue; }
        if (f->attachment_id == attachment_id && !hit) hit = f;
        link = &f->next;
    }
    return hit;
}

/* Ask the pool for the next slice of the blob, if the output buffer has room.
 * The read completes asynchronously; xfer_read_done appends the chunk and calls
 * back in here, so the loop is driven by completions rather than by a blocking
 * read on the net thread (ARCH-69). Backpressure is unchanged in spirit: while
 * the output buffer is above the soft cap we simply don't ask for more, and the
 * EPOLLOUT drain calls us again once it empties. */
static void download_pump(conn *c) {
    conn_xfer *x = &c->xfer;
    if (x->state != XFER_DOWN_ACTIVE || x->in_flight) return;
    if (c->bf_n || c->dq_len) return;   /* after the backfill, in order (OC_BF_SLICE) */
    if (x->remaining == 0) {
        oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (x->audio) {
            oc_audio_end ae = { x->audio_message_id };
            oc_encode_audio_end(&w, OC_PROTOCOL_VERSION, &ae);
        } else if (x->export) {
            oc_export_end ee = { x->attachment_id };
            oc_encode_export_end(&w, OC_PROTOCOL_VERSION, &ee);
        } else if (x->preview) {
            oc_preview_end pe = { x->attachment_id, x->preview };
            oc_encode_preview_end(&w, OC_PROTOCOL_VERSION, &pe);
        } else {
            oc_download_end de = { x->attachment_id };
            oc_encode_download_end(&w, OC_PROTOCOL_VERSION, &de);
        }
        out_append(c, g_enc, w.len);
        /* Closing can block on S3, so hand it to the pool and forget it. */
        if (x->br) {
            oc_xfer_job *cl = oc_xfer_job_new(OC_XFER_CLOSE, 0);
            if (cl) { cl->br = x->br; oc_xferpool_submit(g_xfers, cl); }
            x->br = NULL;
        }
        x->state = XFER_NONE;
        return;
    }
    if (pending_out(c) >= OC_DOWNLOAD_SOFT_CAP) return;  /* resumed by WRITTEN */
    size_t want = x->remaining < OC_ATTACH_CHUNK_SIZE ? (size_t)x->remaining : OC_ATTACH_CHUNK_SIZE;
    oc_xfer_job *j = oc_xfer_job_new(OC_XFER_READ, c->conn_id);
    if (!j) return;
    j->br = x->br;
    j->attachment_id = x->attachment_id;
    j->len = want;
    j->data = malloc(want);
    if (!j->data) { oc_xfer_job_free(j); return; }
    x->in_flight = 1;
    oc_xferpool_submit(g_xfers, j);
}

/* Dispatch every buffered frame. Returns 0 to keep the connection, -1 to close.
 * AUTH/SEND become jobs for the DB writer; their replies arrive asynchronously
 * via deliver_result. */
/* Defined below with the HTTP webhook path; declared here for the redeem path. */
static int hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t outcap);

/* Each request waiting on a summary, where it now is in the queue: a
 * SUMMARY_QUEUED to its connection (REQ-311). */
static void send_places(int ep, conn **conns, const oc_dbres *r) {
    for (size_t i = 0; i < r->n_sum_places; i++) {
        conn *c = oc_idmap_get(&g_by_id, r->sum_places[i].conn_id);
        if (!c) continue;
        /* While summaries come up, every request waits for them. */
        oc_summary_queued q = { r->sum_places[i].req_id,
                                sum_worker() ? r->sum_places[i].position : (uint16_t)OC_SUM_POS_STARTING };
        uint8_t buf[32];
        oc_wbuf w;
        oc_wbuf_init(&w, buf, sizeof buf);
        if (oc_encode_summary_queued(&w, OC_PROTOCOL_VERSION, &q) == OC_OK) send_bytes(ep, conns, c->fd, buf, w.len);
    }
}

/* A SUMMARY frame to one connection (REQ-310). */
static void send_summary(int ep, conn **conns, conn *c, uint32_t req, uint8_t status, uint64_t channel,
                         uint64_t id, int64_t start, int64_t end, const char *version, const char *body) {
    oc_summary sm;
    memset(&sm, 0, sizeof sm);
    sm.req_id = req;
    sm.status = status;
    sm.summary_id = id;
    sm.channel_id = channel;
    sm.start_ms = (uint64_t)start;
    sm.end_ms = (uint64_t)end;
    sm.version = oc_slice_str(version ? version : "");
    sm.body = oc_slice_str(body ? body : "");
    oc_wbuf w;
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    if (oc_encode_summary(&w, OC_PROTOCOL_VERSION, &sm) != OC_OK) return;
    send_bytes(ep, conns, c->fd, g_enc, w.len);
}

static int drain_frames(int ep, conn **conns, conn *c, oc_dbwriter *dbw) {
    const uint8_t *frame; size_t flen;
    for (;;) {
        /* A blob job is with a worker: leave the remaining frames buffered and
         * stop reading (update_interest drops EPOLLIN). The completion handler
         * calls back in here. */
        if (c->xfer.in_flight) return 0;
        if (!c->fq_head) return 0;
        oc_io_event_free(c->fq_cur);          /* the previous frame is done with */
        c->fq_cur = c->fq_head;
        c->fq_head = c->fq_cur->next;
        if (!c->fq_head) c->fq_tail = NULL;
        c->fq_cur->next = NULL;
        frame = c->fq_cur->data; flen = c->fq_cur->len;

        oc_header hdr; oc_rbuf p;
        if (oc_parse_frame(frame, flen, &hdr, &p) != OC_OK) return -1;
        if (c->authed) c->used = 1;   /* the session is in use (sessions_seen) */

        if (!c->did_hello) {
            if (hdr.msg_type != OC_MSG_HELLO) {
                /* The specification reserves a reason for this and the daemon
                 * used to close the socket with nothing written, which tells a
                 * third-party implementer only that something went wrong. It is
                 * a REJECT rather than an ERROR because no version has been
                 * negotiated yet: REJECT is frozen at version 1 (§3), so it is
                 * the only frame we can be sure this peer can read. */
                uint8_t rbuf[128]; oc_wbuf rw; oc_wbuf_init(&rw, rbuf, sizeof rbuf);
                oc_reject rej = { OC_ERR_UNEXPECTED_MSG_TYPE,
                                  oc_slice_str("first frame must be HELLO") };
                oc_encode_reject(&rw, &rej);
                out_append(c, rbuf, rw.len);
                return -1;
            }
            c->did_hello = 1;
            if (handle_hello(c, &p, dbw) < 0) return -1;
            continue;
        }

        /* Every frame after the handshake must carry the negotiated version.
         * Until this check existed the field was decorative — two bytes on every
         * frame that nothing read — so a peer that disagreed about a layout
         * misparsed the payload instead of being told, which surfaces as a
         * decode failure somewhere downstream and reads as "connection lost".
         * Fatal, and answered before dispatch: a frame whose layout we do not
         * share is not one to act on. */
        if (hdr.version != c->version) {
            uint8_t ebuf[128]; oc_wbuf ew; oc_wbuf_init(&ew, ebuf, sizeof ebuf);
            oc_error err = { OC_ERR_VERSION_MISMATCH, 1, oc_slice_str("frame"),
                             oc_slice_str("frame version is not the negotiated one") };
            oc_encode_error(&ew, c->version, &err);
            out_append(c, ebuf, ew.len);
            return -1;
        }

        if (!c->authed) {
            if (hdr.msg_type == OC_MSG_AUTH) {
                oc_auth a;
                if (oc_decode_auth(&p, &a) != OC_OK) return -1;
                /* A password is typed into the daemon's own pages, never sent in
                 * a frame (AUTH.md §8.10): the local method has no frame form. */
                if (a.method == OC_AUTH_LOCAL) {
                    uint8_t ebuf[160]; oc_wbuf ew; oc_wbuf_init(&ew, ebuf, sizeof ebuf);
                    oc_error err = { OC_ERR_AUTH_SOURCE_UNAVAILABLE, 1, oc_slice_str("auth"),
                                     oc_slice_str("a password is taken on the sign-in page, not in a frame") };
                    oc_encode_error(&ew, c->version, &err);
                    out_append(c, ebuf, ew.len);
                    return -1;
                }
                int di = a.method == OC_AUTH_OIDC ? direct_index(a.source.ptr, a.source.len) : -1;
                if (di >= 0) { handle_auth_direct(c, &a, di, dbw); continue; }
                oc_job *j = oc_job_new(OC_JOB_AUTH, c->conn_id);
                if (!j) return -1;
                j->method = a.method;
                memcpy(j->source, c->source, sizeof j->source);
                if (a.source.len < sizeof j->auth_source) {
                    memcpy(j->auth_source, a.source.ptr, a.source.len);
                    j->auth_source[a.source.len] = '\0';
                }
                if (oc_job_set_token(j, a.credential.ptr, a.credential.len) != 0) return -1;
                if (a.proof.len && oc_job_set_proof(j, a.proof.ptr, a.proof.len) != 0) return -1;
                oc_dbwriter_submit(dbw, j);
                continue;
            }
            if (hdr.msg_type == OC_MSG_AUTH_DEVICE_BEGIN) {
                oc_auth_device_begin b;
                if (oc_decode_auth_device_begin(&p, &b) != OC_OK) return -1;
                handle_device_begin(c, &b, dbw);
                continue;
            }
            if (hdr.msg_type == OC_MSG_AUTH_DEVICE_POLL) {
                oc_auth_device_poll dp;
                if (oc_decode_auth_device_poll(&p, &dp) != OC_OK) return -1;
                handle_device_poll(c, &dp);
                continue;
            }
            if (hdr.msg_type == OC_MSG_AUTH_BEGIN) {
                oc_auth_begin b;
                if (oc_decode_auth_begin(&p, &b) != OC_OK) return -1;
                handle_auth_begin(c, &b, dbw);
                continue;
            }
            /* A messaging frame before AUTH is a fatal protocol error. */
            oc_wbuf w; uint8_t tmp[64];
            oc_wbuf_init(&w, tmp, sizeof tmp);
            oc_error e = { OC_ERR_AUTH_REQUIRED, 1, { NULL, 0 }, oc_slice_str("auth required") };
            oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
            out_append(c, tmp, w.len);
            return -1;
        }

        if (hdr.msg_type == OC_MSG_SEND) {
            oc_send s = {0};
            if (oc_decode_send(&p, &s) != OC_OK) return -1;
            if (s.body.len > OC_MAX_BODY_SIZE) { if (reject_body_too_large(c, s.idem) != 0) return -1; continue; }
            if (pdm_refuses(c, s.channel_id)) { if (pdm_forbid(c, s.idem, OC_IDEM_LEN) != 0) return -1; continue; }
            if (!send_rate_ok(c)) { if (reject_send_rate(c, s.idem) != 0) return -1; continue; }
            if (!demo_ok(OC_DL_MESSAGE, c->user_id)) {
                if (demo_refuse(c, s.idem, OC_IDEM_LEN, OC_DL_MESSAGE) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_SEND, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = s.channel_id;
            memcpy(j->idem, s.idem, OC_IDEM_LEN);
            if (oc_job_set_body(j, s.body.ptr, s.body.len) != 0) return -1;
            /* Attachments to link to this message (REQ-140). */
            uint16_t na = s.n_attach > OC_MAX_ATTACH ? OC_MAX_ATTACH : s.n_attach;
            for (uint16_t i = 0; i < na; i++) j->attach_ids[i] = s.attach_ids[i];
            j->n_attach = na;
            /* The forward source (REQ-057). Passed through unchecked on
             * purpose: the writer holds the row and does both the read-access
             * gate and the resolution, so nothing here can be talked into
             * quoting a channel the sender cannot read. */
            j->src_channel = s.src_channel;
            j->src_message = s.src_message;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_EDIT) {
            oc_edit e;
            if (oc_decode_edit(&p, &e) != OC_OK) return -1;
            if (pdm_refuses(c, e.channel_id)) { if (pdm_forbid(c, NULL, 0) != 0) return -1; continue; }
            oc_job *j = oc_job_new(OC_JOB_EDIT, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = e.channel_id;
            j->message_id = e.message_id;
            if (oc_job_set_body(j, e.body.ptr, e.body.len) != 0) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SUMMARIZE) {
            /* A summary (REQ-310): the reader finds a stored one or names the
             * span; the worker builds what is missing (OC_RES_SUMMARY_NEED). */
            oc_summarize sm;
            if (oc_decode_summarize(&p, &sm) != OC_OK) return -1;
            if (pdm_find(sm.channel_id)) {   /* ciphertext: nothing to summarize */
                send_summary(ep, conns, c, sm.req_id, OC_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                             "An encrypted conversation cannot be summarized.");
                continue;
            }
            oc_sum_worker *sw = sum_worker();
            if (!sum_offered()) {
                send_summary(ep, conns, c, sm.req_id, OC_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                             "Summaries are not turned on.");
                continue;
            }
            if (!demo_ok(OC_DL_SUMMARY, c->user_id)) {
                send_summary(ep, conns, c, sm.req_id, OC_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                             oc_dl_why(OC_DL_SUMMARY));
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_SUMMARY_LOOKUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = sm.channel_id;
            j->sum_req = sm.req_id;
            j->sum_scope = sm.scope;
            j->sum_start = sm.start_ms;
            j->sum_end = sm.end_ms;
            /* While summaries come up there is no version yet: nothing stored
             * is found, and the request is queued for the worker. */
            j->sum_version = strdup(sw ? oc_sum_worker_version(sw) : "");
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SUMMARY_DETACH || hdr.msg_type == OC_MSG_SUMMARY_CANCEL) {
            /* The asker stops watching a request (it goes on, and they are told
             * when it is made), or cancels it. */
            oc_summary_req sr;
            if (oc_decode_summary_req(&p, &sr) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_SUMMARY_DETACH ? OC_JOB_SUMMARY_DETACH
                                                                         : OC_JOB_SUMMARY_CANCEL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->sum_req = sr.req_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SUMMARY_OPEN || hdr.msg_type == OC_MSG_SUMMARY_DISMISS) {
            /* A notice opened (answered as SUMMARY) or dismissed: the person's
             * own, whether summaries are on now or not. */
            oc_summary_open so = {0};
            if (hdr.msg_type == OC_MSG_SUMMARY_OPEN) {
                if (oc_decode_summary_open(&p, &so) != OC_OK) return -1;
            } else {
                oc_summary_dismiss sd;
                if (oc_decode_summary_dismiss(&p, &sd) != OC_OK) return -1;
                so.notice_id = sd.notice_id;
            }
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_SUMMARY_OPEN ? OC_JOB_SUMMARY_OPEN : OC_JOB_SUMMARY_SEEN,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->sum_req = so.req_id;
            j->sum_notice = so.notice_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_RESTORE) {
            /* A delete taken back (REQ-052); the writer checks who and when. */
            oc_restore rs;
            if (oc_decode_restore(&p, &rs) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_RESTORE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = rs.channel_id;
            j->message_id = rs.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_DELETE) {
            oc_delete d;
            if (oc_decode_delete(&p, &d) != OC_OK) return -1;
            if (pdm_refuses(c, d.channel_id)) { if (pdm_forbid(c, NULL, 0) != 0) return -1; continue; }
            oc_job *j = oc_job_new(OC_JOB_DELETE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = d.channel_id;
            j->message_id = d.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CREATE_CHANNEL) {
            oc_create_channel cc;
            if (oc_decode_create_channel(&p, &cc) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_CREATE_CHANNEL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->ch_is_public = cc.is_public;
            j->ch_name = malloc(cc.name.len + 1);
            if (!j->ch_name) return -1;
            if (cc.name.len) memcpy(j->ch_name, cc.name.ptr, cc.name.len);
            j->ch_name[cc.name.len] = '\0';
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_CHANNELS) {
            if (oc_decode_list_channels(&p) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_CHANNELS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_JOIN_CHANNEL || hdr.msg_type == OC_MSG_LEAVE_CHANNEL) {
            oc_channel_ref cr;
            if (oc_decode_join_channel(&p, &cr) != OC_OK) return -1;
            int jt = (hdr.msg_type == OC_MSG_JOIN_CHANNEL) ? OC_JOB_JOIN_CHANNEL : OC_JOB_LEAVE_CHANNEL;
            oc_job *j = oc_job_new(jt, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = cr.channel_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_INVITE_TO_CHANNEL || hdr.msg_type == OC_MSG_REMOVE_FROM_CHANNEL) {
            oc_channel_member_op op;
            if (oc_decode_invite_to_channel(&p, &op) != OC_OK) return -1;
            int jt = (hdr.msg_type == OC_MSG_INVITE_TO_CHANNEL) ? OC_JOB_INVITE_CHANNEL : OC_JOB_REMOVE_CHANNEL;
            oc_job *j = oc_job_new(jt, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = op.channel_id;
            j->target_user_id = op.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_OPEN_DM) {
            oc_open_dm od;
            if (oc_decode_open_dm(&p, &od) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_OPEN_DM, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = od.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_USERS) {
            if (oc_decode_list_users(&p) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_USERS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            /* At sign-in the groups follow the user list, unasked (REQ-307):
             * a read on the reader this connection's reads go to, which takes
             * them in order, so they come after USER_LIST. Once a session. */
            if (!c->groups_sent) {
                oc_job *g = oc_job_new(OC_JOB_LIST_GROUPS, c->conn_id);
                if (!g) return -1;
                g->user_id = c->user_id;
                oc_dbwriter_submit(dbw, g);
                c->groups_sent = 1;
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_ROLE) {
            oc_set_role sr;
            if (oc_decode_set_role(&p, &sr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_ROLE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = sr.user_id;
            j->role = sr.role;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_INVITE_USER) {
            oc_invite_user iu;
            if (oc_decode_invite_user(&p, &iu) != OC_OK) return -1;
            if (!demo_ok(OC_DL_INVITE, c->user_id)) {
                if (demo_refuse(c, NULL, 0, OC_DL_INVITE) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_INVITE_USER, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->role = iu.role;
            j->uses = iu.uses;
            if (iu.email.len && oc_job_set_email(j, iu.email.ptr, iu.email.len) != 0) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_REVOKE_SESSION) {
            oc_revoke_session rs;
            if (oc_decode_revoke_session(&p, &rs) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_REVOKE_SESSION, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = rs.session_id;
            j->message_id = c->session_id;      /* so the list marks "this device" */
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_GET_PROFILE) {
            /* A member's whole profile, 0 for mine; the answer goes to this
             * connection alone. */
            oc_get_profile gp;
            if (oc_decode_get_profile(&p, &gp) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_GET_PROFILE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = gp.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_ENABLE_USER) {
            oc_enable_user eu;
            if (oc_decode_enable_user(&p, &eu) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_ENABLE_USER, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = eu.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_RESET_CREDENTIAL) {
            oc_reset_credential rc;
            if (oc_decode_reset_credential(&p, &rc) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_RESET_CREDENTIAL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = rc.user_id;
            j->scope = rc.clear_factors ? 1 : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_DEACTIVATE_SELF) {
            /* A removal of oneself (REQ-033): the result drops this person's
             * connections, this one among them, as a removal does. */
            oc_job *j = oc_job_new(OC_JOB_DEACTIVATE_SELF, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_REMOVE_USER) {
            oc_remove_user ru;
            if (oc_decode_remove_user(&p, &ru) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_REMOVE_USER, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = ru.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_REACT) {
            oc_react rc;
            if (oc_decode_react(&p, &rc) != OC_OK) return -1;
            if (pdm_refuses(c, rc.channel_id)) { if (pdm_forbid(c, NULL, 0) != 0) return -1; continue; }
            if (!win_ok(&c->react_rl, OC_REACT_RATE_MAX, OC_REACT_RATE_MS)) {
                if (reject_rate(c, rc.message_id, "reaction rate exceeded") != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_REACT, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = rc.channel_id;
            j->message_id = rc.message_id;
            j->react_op = rc.op;
            j->emoji = malloc(rc.emoji.len + 1);
            if (!j->emoji) return -1;
            if (rc.emoji.len) memcpy(j->emoji, rc.emoji.ptr, rc.emoji.len);
            j->emoji[rc.emoji.len] = '\0';
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_REACTIONS) {
            oc_list_reactions lr;
            if (oc_decode_list_reactions(&p, &lr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_REACTIONS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lr.channel_id;
            j->message_id = lr.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_POST_POLL) {
            /* A poll (REQ-225): a message whose body is the question, posted
             * as SEND or, with a parent, SEND_REPLY is -- the same gates, the
             * same answer. The writer checks the options, where it stores
             * them. */
            oc_post_poll pp;
            if (oc_decode_post_poll(&p, &pp) != OC_OK) return -1;
            if (pdm_refuses(c, pp.channel_id)) { if (pdm_forbid(c, pp.idem, OC_IDEM_LEN) != 0) return -1; continue; }
            if (!send_rate_ok(c)) { if (reject_send_rate(c, pp.idem) != 0) return -1; continue; }
            if (!demo_ok(OC_DL_MESSAGE, c->user_id)) {
                if (demo_refuse(c, pp.idem, OC_IDEM_LEN, OC_DL_MESSAGE) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(pp.parent_id ? OC_JOB_SEND_REPLY : OC_JOB_SEND, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = pp.channel_id;
            j->parent_id = pp.parent_id;
            memcpy(j->idem, pp.idem, OC_IDEM_LEN);
            if (oc_job_set_body(j, pp.question.ptr, pp.question.len) != 0) { oc_job_free(j); return -1; }
            j->poll_flags = pp.flags & (OC_POLL_MULTI | OC_POLL_ANONYMOUS);
            j->poll_close_at_ms = pp.close_at_ms;
            j->poll_opts = calloc(pp.n_options ? pp.n_options : 1, sizeof *j->poll_opts);
            if (!j->poll_opts) { oc_job_free(j); return -1; }
            for (uint8_t i = 0; i < pp.n_options; i++) {
                char *t = malloc(pp.options[i].len + 1);
                if (!t) { oc_job_free(j); return -1; }
                if (pp.options[i].len) memcpy(t, pp.options[i].ptr, pp.options[i].len);
                t[pp.options[i].len] = '\0';
                j->poll_opts[j->n_poll_opts++] = t;
            }
            if (!j->n_poll_opts) {
                /* No options at all: one empty one, so the job still reaches
                 * the writer as a poll and is refused there, not posted as an
                 * ordinary message. */
                if (!(j->poll_opts[0] = calloc(1, 1))) { oc_job_free(j); return -1; }
                j->n_poll_opts = 1;
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_VOTE) {
            /* Votes share the reaction window: both are one tap on a message. */
            oc_vote v;
            if (oc_decode_vote(&p, &v) != OC_OK) return -1;
            if (pdm_refuses(c, v.channel_id)) { if (pdm_forbid(c, NULL, 0) != 0) return -1; continue; }
            if (!win_ok(&c->react_rl, OC_REACT_RATE_MAX, OC_REACT_RATE_MS)) {
                if (reject_rate(c, v.message_id, "vote rate exceeded") != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_VOTE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = v.channel_id;
            j->message_id = v.message_id;
            memcpy(j->poll_picks, v.picks, v.count);
            j->n_poll_picks = v.count;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_TODO_ADD || hdr.msg_type == OC_MSG_TODO_MARK ||
            hdr.msg_type == OC_MSG_TODO_RENAME) {
            /* Working a to-do list: every rule is the writer's (process_todo). */
            oc_job *j = NULL;
            if (hdr.msg_type == OC_MSG_TODO_ADD) {
                oc_todo_add ta;
                if (oc_decode_todo_add(&p, &ta) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TODO_ADD, c->conn_id))) return -1;
                j->channel_id = ta.channel_id; j->message_id = ta.message_id;
                j->todo_name = slice_dup(ta.name); j->todo_desc = slice_dup(ta.description);
                if (!j->todo_name || !j->todo_desc) { oc_job_free(j); return -1; }
            } else if (hdr.msg_type == OC_MSG_TODO_MARK) {
                oc_todo_mark tm;
                if (oc_decode_todo_mark(&p, &tm) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TODO_MARK, c->conn_id))) return -1;
                j->channel_id = tm.channel_id; j->message_id = tm.message_id;
                j->todo_task = tm.task; j->todo_done = tm.done;
            } else {
                oc_todo_rename tr;
                if (oc_decode_todo_rename(&p, &tr) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TODO_RENAME, c->conn_id))) return -1;
                j->channel_id = tr.channel_id; j->message_id = tr.message_id;
                j->todo_name = slice_dup(tr.title);
                if (!j->todo_name) { oc_job_free(j); return -1; }
            }
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_EDIT_POLL) {
            oc_edit_poll ep;
            if (oc_decode_edit_poll(&p, &ep) != OC_OK) return -1;
            if (pdm_refuses(c, ep.channel_id)) { if (pdm_forbid(c, NULL, 0) != 0) return -1; continue; }
            oc_job *j = oc_job_new(OC_JOB_EDIT_POLL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = ep.channel_id;
            j->message_id = ep.message_id;
            j->poll_flags = ep.flags & (OC_POLL_MULTI | OC_POLL_ANONYMOUS);
            j->poll_close_at_ms = ep.close_at_ms;
            if (ep.n_options && !(j->poll_opts = calloc(ep.n_options, sizeof *j->poll_opts))) { oc_job_free(j); return -1; }
            for (uint8_t i = 0; i < ep.n_options; i++) {
                char *t = malloc(ep.options[i].len + 1);
                if (!t) { oc_job_free(j); return -1; }
                if (ep.options[i].len) memcpy(t, ep.options[i].ptr, ep.options[i].len);
                t[ep.options[i].len] = '\0';
                j->poll_opts[j->n_poll_opts++] = t;
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_POLL_VOTERS) {
            oc_list_poll_voters lv;
            if (oc_decode_list_poll_voters(&p, &lv) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_POLL_VOTERS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lv.channel_id;
            j->message_id = lv.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_PIN) {
            oc_pin pn;
            if (oc_decode_pin(&p, &pn) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_PIN, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = pn.channel_id;
            j->message_id = pn.message_id;
            j->pin_op = pn.op;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_PINS) {
            oc_list_pins lp;
            if (oc_decode_list_pins(&p, &lp) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_PINS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lp.channel_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CHANNEL_ADD_MANAGER || hdr.msg_type == OC_MSG_CHANNEL_REMOVE_MANAGER) {
            oc_channel_member_op mo;
            if (oc_decode_channel_manager_op(&p, &mo) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_CHANNEL_ADD_MANAGER ? OC_JOB_CHANNEL_ADD_MANAGER
                                                                              : OC_JOB_CHANNEL_REMOVE_MANAGER,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = mo.channel_id;
            j->target_user_id = mo.user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_UPDATE_CHANNEL) {
            oc_update_channel uc;
            if (oc_decode_update_channel(&p, &uc) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_UPDATE_CHANNEL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = uc.channel_id;
            j->chup_op = uc.op;
            j->ch_name = malloc(uc.value.len + 1);
            if (!j->ch_name) return -1;
            if (uc.value.len) memcpy(j->ch_name, uc.value.ptr, uc.value.len);
            j->ch_name[uc.value.len] = '\0';
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SAVE_ITEM) {
            oc_save_item si;
            if (oc_decode_save_item(&p, &si) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SAVE_ITEM, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = si.message_id; j->save_op = si.op;
            j->remind_at_ms = si.op == OC_SAVE_ADD ? si.remind_at_ms : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_COLLAPSED) {
            oc_set_collapsed sc;
            if (oc_decode_set_collapsed(&p, &sc) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_COLLAPSED, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = sc.message_id; j->save_op = sc.on ? 1 : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_MOVE_MESSAGE) {   /* REQ-053 */
            oc_move_message mm;
            if (oc_decode_move_message(&p, &mm) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_MOVE_MESSAGE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = mm.message_id;
            j->channel_id = mm.dest_channel_id; j->parent_id = mm.dest_parent_id;
            j->move_marker = mm.leave_marker ? 1 : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_ATTACH_MEDIA_SET) {
            oc_attach_media_set ms;
            if (oc_decode_attach_media_set(&p, &ms) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_ATTACH_MEDIA_SET, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->attachment_id = ms.attachment_id;
            j->att_size = g_max_video;
            j->media_kind = ms.media_kind;
            j->media_duration_ms = ms.duration_ms;
            j->media_width = ms.width;
            j->media_height = ms.height;
            j->media_poster_id = ms.poster_id;
            if (ms.media_kind == OC_MEDIA_SNIPPET) {
                j->att_size = OC_SNIPPET_MAX_SIZE;
                j->snip_title = slice_dup(ms.title);
                j->snip_lang  = slice_dup(ms.language);
                j->snip_text  = malloc(ms.text.len + 1);
                if (j->snip_text) {
                    if (ms.text.len) memcpy(j->snip_text, ms.text.ptr, ms.text.len);
                    j->snip_text[ms.text.len] = '\0';
                }
                j->snip_text_len = ms.text.len;
                if (!j->snip_title || !j->snip_lang || !j->snip_text) { oc_job_free(j); return -1; }
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_SAVED) {
            oc_job *j = oc_job_new(OC_JOB_LIST_SAVED, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_ACTIVITY) {
            oc_job *j = oc_job_new(OC_JOB_LIST_ACTIVITY, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            { uint8_t f = OC_ACTF_INVOLVED; oc_decode_list_activity(&p, &f); j->act_filter = f; }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_MEMBERS) {
            oc_list_members lm;
            if (oc_decode_list_members(&p, &lm) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_MEMBERS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lm.channel_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_FILES) {
            oc_list_files lf;
            if (oc_decode_list_files(&p, &lf) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_FILES, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lf.channel_id;   /* 0 = every channel I can read */
            j->files_before_ms = lf.before_ms;
            j->files_before_id = lf.before_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SEND_REPLY) {
            oc_send_reply sr = {0};
            if (oc_decode_send_reply(&p, &sr) != OC_OK) return -1;
            if (sr.body.len > OC_MAX_BODY_SIZE) { if (reject_body_too_large(c, sr.idem) != 0) return -1; continue; }
            if (pdm_refuses(c, sr.channel_id)) { if (pdm_forbid(c, sr.idem, OC_IDEM_LEN) != 0) return -1; continue; }
            if (!send_rate_ok(c)) { if (reject_send_rate(c, sr.idem) != 0) return -1; continue; }
            if (!demo_ok(OC_DL_MESSAGE, c->user_id)) {
                if (demo_refuse(c, sr.idem, OC_IDEM_LEN, OC_DL_MESSAGE) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_SEND_REPLY, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = sr.channel_id;
            j->parent_id = sr.parent_id;
            j->also_channel = sr.also_channel;     /* also to the channel (REQ-062) */
            memcpy(j->idem, sr.idem, OC_IDEM_LEN);
            if (oc_job_set_body(j, sr.body.ptr, sr.body.len) != 0) return -1;
            uint16_t na = sr.n_attach > OC_MAX_ATTACH ? OC_MAX_ATTACH : sr.n_attach;
            for (uint16_t i = 0; i < na; i++) j->attach_ids[i] = sr.attach_ids[i];
            j->n_attach = na;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_THREAD) {
            oc_list_thread lt;
            if (oc_decode_list_thread(&p, &lt) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_THREAD, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = lt.channel_id;
            j->parent_id = lt.parent_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SEARCH) {
            oc_search sq;
            if (oc_decode_search(&p, &sq) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SEARCH, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->search_limit = sq.limit;
            if (oc_job_set_body(j, sq.query.ptr, sq.query.len) != 0) return -1;
            /* 39: the cursor and the filters. */
            j->message_id = sq.before_id;
            j->sq_from   = sq.from_name.len  ? strndup((const char *)sq.from_name.ptr, sq.from_name.len)   : NULL;
            j->sq_in     = sq.in_channel.len ? strndup((const char *)sq.in_channel.ptr, sq.in_channel.len) : NULL;
            j->sq_channel = sq.channel_id;                  /* 53 */
            j->sq_has    = sq.has_mask;
            j->sq_after  = sq.after_ms;
            j->sq_before = sq.before_ms;
            j->search_sort = sq.sort;                       /* 28 */
            j->search_cursor_rank = sq.cursor_rank;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_PRESENCE) {
            oc_set_presence sp;
            if (oc_decode_set_presence(&p, &sp) != OC_OK) return -1;
            /* Only online/away are settable while connected (REQ-120). */
            c->presence = (sp.status == OC_PRESENCE_AWAY) ? OC_PRESENCE_AWAY : OC_PRESENCE_ONLINE;
            if (win_ok(&c->presence_rl, OC_PRESENCE_RATE_MAX, presence_rate_ms())) {
                c->presence_deferred = 0;
                broadcast_presence(ep, conns, c->user_id, presence_of(conns, c->user_id));
            } else {
                c->presence_deferred = 1;
                g_presence_deferred = 1;
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_TYPING) {
            oc_typing t;
            if (oc_decode_typing(&p, &t) != OC_OK) return -1;
            if (pdm_refuses(c, t.channel_id)) continue;
            if (!win_ok(&c->typing_rl, OC_TYPING_RATE_MAX, OC_TYPING_RATE_MS)) continue;
            oc_job *j = oc_job_new(OC_JOB_TYPING, c->conn_id);   /* read job -> members */
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = t.channel_id;
            /* The thread being replied in, relayed as it came (REQ-121): it
             * reaches only the channel's members, and a client shows it only in
             * that thread's pane, so a wrong one shows nowhere. */
            j->parent_id = t.thread_root;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CLIENT_ACK) {
            oc_client_ack ca;
            if (oc_decode_client_ack(&p, &ca) != OC_OK) return -1;
            /* Record the delivery cursor (REQ-090); no reply. */
            oc_job *j = oc_job_new(OC_JOB_CLIENT_ACK, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = ca.channel_id;
            j->message_id = ca.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LOGOUT) {
            oc_logout lo;
            if (oc_decode_logout(&p, &lo) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LOGOUT, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->scope = lo.scope;
            if (oc_job_set_token(j, lo.session_token.ptr, lo.session_token.len) != 0) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_HISTORY_AROUND) {
            oc_history_around ha;
            if (oc_decode_history_around(&p, &ha) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_HISTORY, c->conn_id);
            if (!j) return -1;
            j->user_id      = c->user_id;
            j->channel_id   = ha.channel_id;
            j->message_id   = ha.message_id;
            j->search_limit = ha.limit;
            j->hist_around  = 1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_FIND_AT_TIME) {
            oc_find_at_time fa;
            if (oc_decode_find_at_time(&p, &fa) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_FIND_AT_TIME, c->conn_id);
            if (!j) return -1;
            j->user_id    = c->user_id;
            j->channel_id = fa.channel_id;
            j->parent_id  = fa.parent_id;
            j->find_at_ms = fa.at_ms;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_HISTORY_REQUEST) {
            oc_history_request hr;
            if (oc_decode_history_request(&p, &hr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_HISTORY, c->conn_id);
            if (!j) return -1;
            j->user_id      = c->user_id;
            j->channel_id   = hr.channel_id;
            j->message_id   = hr.before_message_id;
            j->search_limit = hr.limit;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_BACKFILL_REQUEST) {
            oc_cursor cursors[256];
            uint16_t count = 0;
            if (oc_decode_backfill_request(&p, cursors, 256, &count) != OC_OK) return -1;
            if (count > 256) count = 256; /* wire count may exceed our capacity */
            oc_job *j = oc_job_new(OC_JOB_BACKFILL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            if (count > 0) {
                j->cursors = malloc((size_t)count * sizeof *j->cursors);
                if (j->cursors) {
                    for (uint16_t i = 0; i < count; i++) {
                        j->cursors[i].channel_id = cursors[i].channel_id;
                        j->cursors[i].after_message_id = cursors[i].after_message_id;
                    }
                    j->n_cursors = count;
                }
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CREATE_WEBHOOK) {
            oc_create_webhook cw;
            if (oc_decode_create_webhook(&p, &cw) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_CREATE_WEBHOOK, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = cw.channel_id;
            j->ch_name = cw.label.len ? strndup((const char *)cw.label.ptr, cw.label.len) : strdup("");
            if (!j->ch_name) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        /* Invite management (REQ-026) + webhook lifecycle. */
        if (hdr.msg_type == OC_MSG_LIST_INVITES) {
            oc_job *j = oc_job_new(OC_JOB_LIST_INVITES, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_REVOKE_INVITE) {
            oc_revoke_invite ri;
            if (oc_decode_revoke_invite(&p, &ri) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_REVOKE_INVITE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = ri.invite_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_EMOJI) {
            if (oc_decode_list_emoji(&p) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_EMOJI, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_ADD_EMOJI) {
            oc_add_emoji ae;
            if (oc_decode_add_emoji(&p, &ae) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_ADD_EMOJI, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = ae.attachment_id;
            j->ch_name = ae.name.len ? strndup((const char *)ae.name.ptr, ae.name.len) : strdup("");
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_RENAME_EMOJI) {
            oc_rename_emoji re;
            if (oc_decode_rename_emoji(&p, &re) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_RENAME_EMOJI, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->ch_name = slice_dup(re.name);
            j->pf_name = slice_dup(re.new_name);
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_DELETE_EMOJI) {
            oc_delete_emoji de;
            if (oc_decode_delete_emoji(&p, &de) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_DELETE_EMOJI, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->ch_name = de.name.len ? strndup((const char *)de.name.ptr, de.name.len) : strdup("");
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        /* User groups (REQ-307-309). Who may is the writer's to decide: owners
         * and admins manage groups, any member of a channel gives it one. */
        if (hdr.msg_type == OC_MSG_LIST_GROUPS) {
            if (oc_decode_list_groups(&p) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_GROUPS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CREATE_GROUP || hdr.msg_type == OC_MSG_UPDATE_GROUP) {
            oc_update_group ug; memset(&ug, 0, sizeof ug);
            if (hdr.msg_type == OC_MSG_CREATE_GROUP) {
                oc_create_group cg;
                if (oc_decode_create_group(&p, &cg) != OC_OK) return -1;
                ug.handle = cg.handle; ug.name = cg.name; ug.description = cg.description;
            } else if (oc_decode_update_group(&p, &ug) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_CREATE_GROUP ? OC_JOB_CREATE_GROUP : OC_JOB_UPDATE_GROUP,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->group_id = ug.group_id;
            j->grp_handle = strndup((const char *)ug.handle.ptr, ug.handle.len);
            j->grp_name = strndup((const char *)ug.name.ptr, ug.name.len);
            j->grp_desc = strndup((const char *)ug.description.ptr, ug.description.len);
            if (!j->grp_handle || !j->grp_name || !j->grp_desc) { oc_job_free(j); return -1; }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_DELETE_GROUP) {
            oc_group_ref gr;
            if (oc_decode_group_ref(&p, &gr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_DELETE_GROUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->group_id = gr.group_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_GROUP_ADD_MEMBERS || hdr.msg_type == OC_MSG_GROUP_REMOVE_MEMBERS) {
            static __thread oc_group_members_op gm;
            if (oc_decode_group_members_op(&p, &gm) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_GROUP_ADD_MEMBERS ? OC_JOB_GROUP_ADD_MEMBERS
                                                                             : OC_JOB_GROUP_REMOVE_MEMBERS,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->group_id = gm.group_id;
            if (gm.count) {
                j->grp_uids = malloc(gm.count * sizeof *j->grp_uids);
                if (!j->grp_uids) { oc_job_free(j); return -1; }
                memcpy(j->grp_uids, gm.user_ids, gm.count * sizeof *j->grp_uids);
                j->n_grp_uids = gm.count;
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CHANNEL_ADD_GROUP || hdr.msg_type == OC_MSG_CHANNEL_REMOVE_GROUP) {
            oc_channel_group_op cg;
            if (oc_decode_channel_group_op(&p, &cg) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_CHANNEL_ADD_GROUP ? OC_JOB_CHANNEL_ADD_GROUP
                                                                             : OC_JOB_CHANNEL_REMOVE_GROUP,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = cg.channel_id;
            j->group_id = cg.group_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_OPEN_GROUP_DM) {
            oc_open_group_dm gd;
            if (oc_decode_open_group_dm(&p, &gd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_OPEN_GROUP_DM, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->n_group_uids = gd.count;
            for (uint16_t i = 0; i < gd.count && i < OC_MAX_GROUP_DM; i++)
                j->group_uids[i] = gd.user_ids[i];
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_AVATAR) {
            oc_set_avatar sa;
            if (oc_decode_set_avatar(&p, &sa) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_AVATAR, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = sa.attachment_id;      /* 0 clears */
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_NOTIFY_DEFAULT) {
            oc_set_notify_default nd;
            if (oc_decode_set_notify_default(&p, &nd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_NOTIFY_DEFAULT, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->notify_level = nd.level;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_GET_CHANNEL_DESCRIPTION) {
            oc_get_channel_description gd;
            if (oc_decode_get_channel_description(&p, &gd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_GET_CHANNEL_DESCRIPTION, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = gd.channel_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_MARK_ALL_READ) {
            /* No body to decode; the frame's presence is the message. */
            oc_job *j = oc_job_new(OC_JOB_MARK_ALL_READ, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_SESSIONS) {
            oc_job *j = oc_job_new(OC_JOB_LIST_SESSIONS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = c->session_id;      /* so the list can mark "this device" */
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_FILE_CHANNELS) {
            oc_job *j = oc_job_new(OC_JOB_LIST_FILE_CHANNELS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_STATUS) {
            oc_set_status ss;
            if (oc_decode_set_status(&p, &ss) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_STATUS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            /* body = emoji, ch_name = text, message_id = expiry: the job struct's
             * generic slots, named at the point of use rather than grown per feature. */
            oc_job_set_body(j, ss.emoji.ptr, ss.emoji.len);
            j->ch_name = ss.text.len ? strndup((const char *)ss.text.ptr, ss.text.len)
                                     : strdup("");
            j->message_id = ss.expires_at;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_PROFILE) {
            oc_set_profile sp;
            if (oc_decode_set_profile(&p, &sp) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_PROFILE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->pf_full_name = slice_dup(sp.full_name);
            j->pf_title     = slice_dup(sp.title);
            j->pf_pronouns  = slice_dup(sp.pronouns);
            j->pf_voice_id  = slice_dup(sp.voice_id);
            j->pf_phone     = slice_dup(sp.phone);
            j->pf_timezone  = slice_dup(sp.timezone);
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_PROFILE_FIELD) {
            oc_set_profile_field sf;
            if (oc_decode_set_profile_field(&p, &sf) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_PROFILE_FIELD, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = sf.field_id;
            j->pfd_op = sf.op; j->pfd_kind = sf.kind; j->pfd_position = sf.position;
            j->pf_name = slice_dup(sf.label);
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_PROFILE_FIELD_VALUE) {
            oc_profile_field_value fv;
            if (oc_decode_set_profile_field_value(&p, &fv) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_PROFILE_FIELD_VALUE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = fv.field_id;
            j->pf_name = slice_dup(fv.value);
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_OUT_OF_OFFICE) {
            oc_set_out_of_office so;
            if (oc_decode_set_out_of_office(&p, &so) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_OUT_OF_OFFICE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->ooo_start = so.start_ms; j->ooo_end = so.end_ms;
            j->pf_name = slice_dup(so.message);
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_MUTE) {
            oc_set_mute sm;
            if (oc_decode_set_mute(&p, &sm) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_MUTE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->channel_id = sm.channel_id;
            j->hook_disabled = sm.muted;      /* the flag field, reused */
            j->snooze_minutes = sm.minutes;   /* how long, from now (REQ-137) */
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_READ_CURSOR) {
            oc_set_read_cursor sc;
            if (oc_decode_set_read_cursor(&p, &sc) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_READ_CURSOR, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->channel_id = sc.channel_id;
            j->message_id = sc.message_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_WEBHOOK_STATE) {
            oc_set_webhook_state sw;
            if (oc_decode_set_webhook_state(&p, &sw) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_WEBHOOK_STATE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = sw.webhook_id;
            j->hook_disabled = sw.disabled;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_ROTATE_WEBHOOK) {
            oc_rotate_webhook rw;
            if (oc_decode_rotate_webhook(&p, &rw) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_ROTATE_WEBHOOK, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = rw.webhook_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_WEBHOOKS) {
            oc_list_webhooks lw;
            if (oc_decode_list_webhooks(&p, &lw) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_WEBHOOKS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->channel_id = lw.channel_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        /* Outgoing webhooks (docs/details/WEBHOOKS.md): an owner's or an
         * admin's, which the writer checks. A creation is checked by the
         * writer, then its endpoint by the worker, and saved only after. */
        if (hdr.msg_type == OC_MSG_CREATE_OUTGOING_WEBHOOK || hdr.msg_type == OC_MSG_LIST_OUTGOING_WEBHOOKS ||
            hdr.msg_type == OC_MSG_SET_OUTGOING_WEBHOOK || hdr.msg_type == OC_MSG_DELETE_OUTGOING_WEBHOOK) {
            oc_job *j = NULL;
            if (hdr.msg_type == OC_MSG_CREATE_OUTGOING_WEBHOOK) {
                oc_create_outgoing_webhook m;
                if (oc_decode_create_outgoing_webhook(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OUTWH_CREATE, c->conn_id))) return -1;
                j->owh_url = slice_dup(m.url);
                j->owh_events = slice_dup(m.events);
                j->owh_n_channels = m.n_channels;
                memcpy(j->owh_channels, m.channels, m.n_channels * sizeof m.channels[0]);
            } else if (hdr.msg_type == OC_MSG_LIST_OUTGOING_WEBHOOKS) {
                if (!(j = oc_job_new(OC_JOB_OUTWH_LIST, c->conn_id))) return -1;
            } else if (hdr.msg_type == OC_MSG_SET_OUTGOING_WEBHOOK) {
                oc_set_outgoing_webhook m;
                if (oc_decode_set_outgoing_webhook(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OUTWH_SET, c->conn_id))) return -1;
                j->owh_id = m.webhook_id;
                j->owh_enabled = m.enabled ? 1 : 0;
            } else {
                oc_delete_outgoing_webhook m;
                if (oc_decode_delete_outgoing_webhook(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OUTWH_DELETE, c->conn_id))) return -1;
                j->owh_id = m.webhook_id;
            }
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        /* Agents and their tokens (docs/details/MCP.md §3.1): an owner's or an
         * admin's, which the writer checks; the token goes back to this
         * connection alone. */
        if (hdr.msg_type == OC_MSG_CREATE_AGENT || hdr.msg_type == OC_MSG_MINT_AGENT_TOKEN ||
            hdr.msg_type == OC_MSG_REMOVE_AGENT || hdr.msg_type == OC_MSG_LIST_AGENT_TOKENS ||
            hdr.msg_type == OC_MSG_REVOKE_AGENT_TOKEN) {
            oc_job *j = NULL;
            if (hdr.msg_type == OC_MSG_CREATE_AGENT) {
                oc_create_agent m;
                if (oc_decode_create_agent(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_AGENT_CREATE, c->conn_id))) return -1;
                j->agent_name = slice_dup(m.name);
                j->token_name = slice_dup(m.token_name);
                j->token_scopes = slice_dup(m.scopes);
            } else if (hdr.msg_type == OC_MSG_MINT_AGENT_TOKEN) {
                oc_mint_agent_token m;
                if (oc_decode_mint_agent_token(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TOKEN_MINT, c->conn_id))) return -1;
                j->target_user_id = m.agent_id;
                j->token_name = slice_dup(m.name);
                j->token_scopes = slice_dup(m.scopes);
            } else if (hdr.msg_type == OC_MSG_REMOVE_AGENT) {
                oc_remove_agent m;
                if (oc_decode_remove_agent(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_AGENT_REMOVE, c->conn_id))) return -1;
                j->target_user_id = m.agent_id;
            } else if (hdr.msg_type == OC_MSG_LIST_AGENT_TOKENS) {
                oc_list_agent_tokens m;
                if (oc_decode_list_agent_tokens(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TOKEN_LIST, c->conn_id))) return -1;
                j->target_user_id = m.agent_id;
            } else {
                oc_revoke_agent_token m;
                if (oc_decode_revoke_agent_token(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_TOKEN_REVOKE, c->conn_id))) return -1;
                j->target_user_id = m.agent_id;
                j->token_id = m.token_id;
            }
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        /* A person's AI clients (AUTH.md §8.13): the writer checks who may;
         * while the setting is off, nothing is asked of it. */
        if (hdr.msg_type == OC_MSG_CONNECTION_CODE || hdr.msg_type == OC_MSG_CONNECTION_DECIDE ||
            hdr.msg_type == OC_MSG_LIST_CONNECTIONS || hdr.msg_type == OC_MSG_REVOKE_CONNECTION) {
            oc_job *j = NULL;
            if (hdr.msg_type == OC_MSG_CONNECTION_CODE) {
                oc_connection_code m;
                if (oc_decode_connection_code(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OAUTH_CODE_FIND, c->conn_id))) return -1;
                j->oa_code = slice_dup(m.code);
            } else if (hdr.msg_type == OC_MSG_CONNECTION_DECIDE) {
                oc_connection_decide m;
                if (oc_decode_connection_decide(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OAUTH_DECIDE, c->conn_id))) return -1;
                j->oa_code = slice_dup(m.code);
                j->oa_approve = m.approve;
                j->oa_lifetime = m.lifetime_days;
            } else if (hdr.msg_type == OC_MSG_LIST_CONNECTIONS) {
                oc_list_connections m;
                if (oc_decode_list_connections(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OAUTH_LIST, c->conn_id))) return -1;
                j->oa_all = m.all;
            } else {
                oc_revoke_connection m;
                if (oc_decode_revoke_connection(&p, &m) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_OAUTH_REVOKE, c->conn_id))) return -1;
                j->oa_conn_id = m.connection_id;
                j->oa_all = m.all;
            }
            if (!oc_config_get()->mcp.connections) {
                oc_job_free(j);
                uint8_t tmp[96]; oc_wbuf ew; oc_wbuf_init(&ew, tmp, sizeof tmp);
                oc_error e = { OC_ERR_CONNECTIONS_OFF, 0, { NULL, 0 }, oc_slice_str("AI clients are off") };
                if (oc_encode_error(&ew, OC_PROTOCOL_VERSION, &e) != OC_OK || out_append(c, tmp, ew.len) < 0) return -1;
                continue;
            }
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_DELETE_WEBHOOK) {
            oc_delete_webhook dw;
            if (oc_decode_delete_webhook(&p, &dw) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_DELETE_WEBHOOK, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = dw.webhook_id;   /* id carried in message_id */
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_NOTIFY_PREF) {
            oc_set_notify_pref sp;
            if (oc_decode_set_notify_pref(&p, &sp) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_NOTIFY_PREF, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->channel_id = sp.channel_id; j->notify_level = sp.level;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_CHANNEL_THREAD_FOLLOW) {
            /* Every thread in a conversation (REQ-282); answered, as a level is,
             * with the snapshot to each of the user's connections. */
            oc_set_channel_thread_follow sf;
            if (oc_decode_set_channel_thread_follow(&p, &sf) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_CHANNEL_THREAD_FOLLOW, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->channel_id = sf.channel_id; j->follow_on = sf.on;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_SCHEDULE) {
            oc_schedule sc; oc_schedule_day days[OC_SCHEDULE_DAYS];
            if (oc_decode_schedule(&p, &sc, days) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_SCHEDULE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->sched_mode = sc.mode;
            j->sched_tz_offset_min = sc.tz_offset_min;
            j->sched_start_min = sc.start_min;
            j->sched_end_min = sc.end_min;
            if (sc.count) {
                j->sched_days = calloc(sc.count, sizeof *j->sched_days);
                if (j->sched_days) {
                    memcpy(j->sched_days, days, sc.count * sizeof *j->sched_days);
                    j->n_sched_days = sc.count;
                }
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_THREADS) {
            oc_list_threads lt;
            if (oc_decode_list_threads(&p, &lt) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_THREADS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->thread_filter = lt.filter;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_THREAD_FOLLOW) {
            oc_set_thread_follow tf;
            if (oc_decode_set_thread_follow(&p, &tf) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_THREAD_FOLLOW, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->parent_id = tf.root_id;
            j->channel_id = tf.channel_id; j->follow_on = tf.on;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_MARK_THREAD_READ) {
            oc_mark_thread_read mr;
            if (oc_decode_mark_thread_read(&p, &mr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_MARK_THREAD_READ, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->parent_id = mr.root_id; j->message_id = mr.up_to;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_KEYWORDS) {
            oc_slice terms[OC_MAX_KEYWORDS]; uint8_t n = 0;
            if (oc_decode_set_keywords(&p, terms, OC_MAX_KEYWORDS, &n) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_KEYWORDS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            if (n) {
                j->kw_terms = calloc(n, sizeof *j->kw_terms);
                for (uint8_t i = 0; j->kw_terms && i < n; i++) {
                    size_t len = terms[i].len < OC_KEYWORD_MAX - 1 ? terms[i].len : OC_KEYWORD_MAX - 1;
                    char *t = malloc(len + 1);
                    if (!t) break;
                    if (len) memcpy(t, terms[i].ptr, len);
                    t[len] = '\0';
                    j->kw_terms[j->n_kw_terms++] = t;
                }
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_USER_MUTE) {
            oc_set_user_mute sm;
            if (oc_decode_set_user_mute(&p, &sm) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_USER_MUTE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = sm.muted_id;
            j->mute_on = sm.on ? 1 : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_BLOCK) {
            oc_set_block sb;
            if (oc_decode_set_block(&p, &sb) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_BLOCK, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->target_user_id = sb.blocked_id;
            j->block_on = sb.on ? 1 : 0;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_DM_PRIVACY) {
            uint8_t v = 0;
            if (oc_decode_set_dm_privacy(&p, &v) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_DM_PRIVACY, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->dm_privacy = v == OC_DM_PRIVACY_NOBODY ? OC_DM_PRIVACY_NOBODY : OC_DM_PRIVACY_ANYONE;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_BLOCKS) {
            /* Owner/admin only, checked in the reader on the current role. */
            oc_job *j = oc_job_new(OC_JOB_LIST_BLOCKS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_PRIORITY) {
            uint64_t people[OC_MAX_PRIORITY]; uint8_t n = 0;
            if (oc_decode_set_priority(&p, people, OC_MAX_PRIORITY, &n) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_PRIORITY, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            if (n) {
                j->pri_people = calloc(n, sizeof *j->pri_people);
                if (j->pri_people) {
                    memcpy(j->pri_people, people, n * sizeof *j->pri_people);
                    j->n_pri_people = n;
                }
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_READ_RECEIPTS) {
            oc_read_receipts rr;
            if (oc_decode_read_receipts(&p, &rr) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_READ_RECEIPTS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->receipts_op = rr.share;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_TZ_OFFSET) {
            oc_set_tz_offset tz;
            if (oc_decode_set_tz_offset(&p, &tz) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_TZ_OFFSET, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->tz_offset_min = tz.tz_offset_min;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_SNOOZE) {
            oc_set_snooze ss;
            if (oc_decode_set_snooze(&p, &ss) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_SNOOZE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->snooze_minutes = ss.minutes;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_REGISTER_DEVICE_TOKEN) {
            oc_register_device_token rd;
            if (oc_decode_register_device_token(&p, &rd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_REGISTER_DEVICE_TOKEN, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->device_platform = rd.platform;
            /* Not a token any device has: the writer refuses the empty one. */
            j->device_token = oc_device_token_ok(rd.token.ptr, rd.token.len)
                            ? strndup((const char *)rd.token.ptr, rd.token.len) : strdup("");
            if (!j->device_token) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_UNREGISTER_DEVICE_TOKEN) {
            oc_slice tok;
            if (oc_decode_unregister_device_token(&p, &tok) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_UNREGISTER_DEVICE_TOKEN, c->conn_id);
            if (!j) return -1;
            size_t tl = tok.len < OC_DEVICE_TOKEN_MAX - 1 ? tok.len : OC_DEVICE_TOKEN_MAX - 1;
            j->user_id = c->user_id;
            j->device_token = strndup((const char *)tok.ptr, tl);
            if (!j->device_token) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_NOTIFY_PREFS) {
            if (oc_decode_list_notify_prefs(&p) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_NOTIFY_PREFS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SCHEDULE_MESSAGE) {
            oc_schedule_message sm;
            if (oc_decode_schedule_message(&p, &sm) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SCHEDULE, c->conn_id);
            if (!j) return -1;
            size_t bl = sm.body.len < OC_MAX_BODY_SIZE ? sm.body.len : OC_MAX_BODY_SIZE;
            j->user_id = c->user_id; j->channel_id = sm.channel_id;
            j->parent_id = sm.thread_root; j->sched_at_ms = sm.send_at_ms;
            if (bl) { j->body = malloc(bl); if (!j->body) return -1;
                      memcpy(j->body, sm.body.ptr, bl); }
            j->body_len = bl;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_SCHEDULED) {
            oc_job *j = oc_job_new(OC_JOB_LIST_SCHEDULED, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CANCEL_SCHEDULED) {
            oc_cancel_scheduled cs;
            if (oc_decode_cancel_scheduled(&p, &cs) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_CANCEL_SCHEDULED, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id; j->message_id = cs.id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_UPDATE_SCHEDULED) {
            oc_update_scheduled us;
            if (oc_decode_update_scheduled(&p, &us) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_UPDATE_SCHEDULED, c->conn_id);
            if (!j) return -1;
            size_t bl = us.body.len < OC_MAX_BODY_SIZE ? us.body.len : OC_MAX_BODY_SIZE;
            j->user_id = c->user_id; j->message_id = us.id; j->sched_at_ms = us.send_at_ms;
            if (bl) { j->body = malloc(bl); if (!j->body) return -1;
                      memcpy(j->body, us.body.ptr, bl); }
            j->body_len = bl;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_DRAFT) {
            oc_set_draft sd;
            if (oc_decode_set_draft(&p, &sd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_DRAFT, c->conn_id);
            if (!j) return -1;
            size_t bl = sd.body.len < OC_DRAFT_BODY_MAX ? sd.body.len : OC_DRAFT_BODY_MAX;
            j->user_id    = c->user_id;
            j->channel_id = sd.channel_id;
            j->parent_id  = sd.thread_root;
            if (bl) {
                j->body = malloc(bl);
                if (!j->body) return -1;
                memcpy(j->body, sd.body.ptr, bl);
            }
            j->body_len = bl;          /* 0 is the DELETE form, not a decode failure */
            {   /* Who it is for, when it is not for a channel yet (REQ-229). */
                size_t rl = sd.recipients.len < 160 ? sd.recipients.len : 160;
                j->recipients = strndup((const char *)sd.recipients.ptr, rl);
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_DRAFTS) {
            oc_job *j = oc_job_new(OC_JOB_LIST_DRAFTS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_CLIENT_SETTING) {
            oc_set_client_setting cs;
            if (oc_decode_set_client_setting(&p, &cs) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_CLIENT_SETTING, c->conn_id);
            if (!j) return -1;
            size_t ctl = cs.client_type.len < OC_CLIENT_TYPE_MAX ? cs.client_type.len : OC_CLIENT_TYPE_MAX;
            size_t kl  = cs.key.len   < OC_SETTING_KEY_MAX   ? cs.key.len   : OC_SETTING_KEY_MAX;
            size_t vl  = cs.value.len < OC_SETTING_VALUE_MAX ? cs.value.len : OC_SETTING_VALUE_MAX;
            j->user_id = c->user_id;
            j->cs_client_type = strndup((const char *)cs.client_type.ptr, ctl);
            j->cs_key   = strndup((const char *)cs.key.ptr, kl);
            j->cs_value = strndup((const char *)cs.value.ptr, vl);
            if (!j->cs_client_type || !j->cs_key || !j->cs_value) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_LIST_CLIENT_SETTINGS) {
            oc_list_client_settings ls;
            if (oc_decode_list_client_settings(&p, &ls) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_LIST_CLIENT_SETTINGS, c->conn_id);
            if (!j) return -1;
            size_t ctl = ls.client_type.len < OC_CLIENT_TYPE_MAX ? ls.client_type.len : OC_CLIENT_TYPE_MAX;
            j->user_id = c->user_id;
            j->cs_client_type = strndup((const char *)ls.client_type.ptr, ctl);
            if (!j->cs_client_type) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_EMAIL) {
            oc_set_email se;
            if (oc_decode_set_email(&p, &se) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_EMAIL, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            /* One byte past the limit is still too long: the writer refuses it. */
            size_t nl = se.email.len <= OC_MAX_EMAIL ? se.email.len : OC_MAX_EMAIL + 1;
            j->pf_name = strndup((const char *)se.email.ptr, nl);
            if (!j->pf_name) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_SET_DISPLAY_NAME) {
            oc_set_display_name sn;
            if (oc_decode_set_display_name(&p, &sn) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_SET_DISPLAY_NAME, c->conn_id);
            if (!j) return -1;
            /* Whole: the writer refuses a name over the cap (FORBIDDEN), and a
             * cut here would store a shorter one, maybe inside a character. */
            j->user_id = c->user_id;
            j->pf_name = strndup((const char *)sn.name.ptr, sn.name.len);
            if (!j->pf_name) return -1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_PDM_OPEN || hdr.msg_type == OC_MSG_PDM_HS ||
            hdr.msg_type == OC_MSG_PDM_SEND || hdr.msg_type == OC_MSG_PDM_END) {
            uint8_t eb[64];
            if (hdr.msg_type == OC_MSG_PDM_OPEN) {
                oc_pdm_open po;
                if (oc_decode_pdm_open(&p, &po) != OC_OK) return -1;
                if (!win_ok(&c->pdm_rl, OC_PDM_RATE_MAX, OC_PDM_RATE_MS)) {
                    if (reject_rate(c, 0, "private DM rate exceeded") != 0) return -1;
                    continue;
                }
                /* To someone else, signed in now (the invitation goes to their
                 * devices), within the limits; otherwise refused with id 0. */
                pdm_t *d = NULL;
                if (po.peer && po.peer != c->user_id && user_head(po.peer) &&
                    pdm_count_of(c->user_id) < OC_PDM_PER_USER && pdm_count_of(po.peer) < OC_PDM_PER_USER)
                    for (int i = 0; i < OC_PDM_MAX && !d; i++) if (!g_pdms[i].used) d = &g_pdms[i];
                oc_job *j = d ? oc_job_new(OC_JOB_OPEN_DM, c->conn_id) : NULL;
                if (!j) {
                    size_t n = pdm_end_frame(0, OC_PDM_END_REFUSED, eb, sizeof eb);
                    if (n && out_append(c, eb, n) != 0) return -1;
                    continue;
                }
                /* Its channel first; the invitation goes when it is made
                 * (pdm_opened). */
                memset(d, 0, sizeof *d);
                d->used = 1;
                d->user[0] = c->user_id; d->user[1] = po.peer;
                d->created = now_ms();
                d->session[0] = c->session_id;
                d->conn[0] = c->conn_id;
                memcpy(d->hs1, po.hs.ptr, po.hs.len); d->hs1_len = po.hs.len;
                j->user_id = c->user_id;
                j->target_user_id = po.peer;
                j->e2e = 1;
                oc_dbwriter_submit(dbw, j);
                continue;
            }
            if (hdr.msg_type == OC_MSG_PDM_HS) {
                oc_pdm_hs ph;
                if (oc_decode_pdm_hs(&p, &ph) != OC_OK) return -1;
                if (!win_ok(&c->pdm_rl, OC_PDM_RATE_MAX, OC_PDM_RATE_MS)) {
                    if (reject_rate(c, 0, "private DM rate exceeded") != 0) return -1;
                    continue;
                }
                pdm_t *d = pdm_find(ph.pdm_id);
                int side = d ? pdm_side_of(d, c->conn_id) : -1;
                if (d && side < 0 && !d->accepted && d->user[1] == c->user_id) {
                    /* The first of the peer's devices to answer takes it; the
                     * others are told it was taken. */
                    side = 1;
                    d->accepted = 1;
                    d->session[1] = c->session_id;
                    d->conn[1] = c->conn_id;
                    pdm_withdraw_invite(ep, d, c->conn_id, OC_PDM_END_TAKEN);
                    /* The conversation, on the device that took it. */
                    if (d->peer_info && out_append(c, d->peer_info, d->peer_info_len) != 0) return -1;
                }
                if (side < 0) {
                    size_t n = pdm_end_frame(ph.pdm_id, OC_PDM_END_REFUSED, eb, sizeof eb);
                    if (n && out_append(c, eb, n) != 0) return -1;
                    continue;
                }
                oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                if (oc_encode_pdm_hs(&w, OC_PROTOCOL_VERSION, OC_MSG_PDM_HS_FOR, &ph) == OC_OK &&
                    pdm_deliver(ep, conns, d, 1 - side, g_enc, w.len) != 0)
                    pdm_end(ep, conns, d, -1, OC_PDM_END_GONE);
                continue;
            }
            if (hdr.msg_type == OC_MSG_PDM_SEND) {
                oc_pdm_msg pm;
                if (oc_decode_pdm_msg(&p, &pm) != OC_OK) return -1;
                if (!send_rate_ok(c)) { if (reject_send_rate(c, NULL) != 0) return -1; continue; }
                if (!demo_ok(OC_DL_MESSAGE, c->user_id)) {
                    if (demo_refuse(c, NULL, 0, OC_DL_MESSAGE) != 0) return -1;
                    continue;
                }
                pdm_t *d = pdm_find(pm.pdm_id);
                int side = d && d->accepted ? pdm_side_of(d, c->conn_id) : -1;
                if (side < 0) {
                    size_t n = pdm_end_frame(pm.pdm_id, OC_PDM_END_REFUSED, eb, sizeof eb);
                    if (n && out_append(c, eb, n) != 0) return -1;
                    continue;
                }
                oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                if (oc_encode_pdm_msg(&w, OC_PROTOCOL_VERSION, OC_MSG_PDM_MSG, &pm) == OC_OK &&
                    pdm_deliver(ep, conns, d, 1 - side, g_enc, w.len) != 0)
                    pdm_end(ep, conns, d, -1, OC_PDM_END_GONE);
                continue;
            }
            /* PDM_END: a side closing, a peer device declining, or a device that
             * no longer holds the session saying so. */
            oc_pdm_end pe;
            if (oc_decode_pdm_end(&p, &pe) != OC_OK) return -1;
            pdm_t *d = pdm_find(pe.pdm_id);
            if (!d) continue;
            int side = pdm_side_of(d, c->conn_id);
            if (side < 0 && !d->accepted && d->user[1] == c->user_id) {
                pdm_end(ep, conns, d, 1, OC_PDM_END_DECLINED);
                continue;
            }
            if (side < 0) continue;
            pdm_end(ep, conns, d, side, pe.reason == OC_PDM_END_LOST ? OC_PDM_END_LOST : OC_PDM_END_CLOSED);
            continue;
        }
        if ((hdr.msg_type == OC_MSG_CALL_START || hdr.msg_type == OC_MSG_CALL_JOIN ||
             hdr.msg_type == OC_MSG_CALL_INVITE || hdr.msg_type == OC_MSG_CALL_SUBJECT ||
             hdr.msg_type == OC_MSG_CALL_RECORD ||
             hdr.msg_type == OC_MSG_CALL_SHARE || hdr.msg_type == OC_MSG_CALL_KEY ||
             hdr.msg_type == OC_MSG_CALL_CAMERA || hdr.msg_type == OC_MSG_CALL_VIDEO_SUB) &&
            !win_ok(&c->call_rl, OC_CALL_RATE_MAX, OC_CALL_RATE_MS)) {
            if (reject_rate(c, 0, "call signalling rate exceeded") != 0) return -1;
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_START) {
            /* A new call (CALLS.md §1): its row is made by the writer, which
             * checks that the starter may read the conversation it is started
             * from, if any, and which of the people named may be asked; the
             * starter joins it when the answer comes back. */
            uint64_t uids[OC_MAX_CALL_INVITES];
            oc_call_start cs;
            if (oc_decode_call_start(&p, &cs, uids, OC_MAX_CALL_INVITES) != OC_OK) return -1;
            c->call_gen++;   /* overtakes any start still out */
            if (!call_subject_ok(cs.subject)) {
                send_call_error(ep, c, OC_ERR_CALL_SUBJECT, "a call needs a subject");
                continue;
            }
            if (!g_relay) { send_call_error(ep, c, OC_ERR_CALL_UNAVAILABLE, "calls are unavailable"); continue; }
            if (!call_slots_free()) { send_call_error(ep, c, OC_ERR_CALL_UNAVAILABLE, "too many calls"); continue; }
            if (!demo_ok(OC_DL_CALL, c->user_id)) {
                if (demo_refuse(c, NULL, 0, OC_DL_CALL) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_CALL_START, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = cs.from_channel;
            j->gen = c->call_gen;
            memcpy(j->call_key, cs.device_key, OC_CALL_DEVICE_KEY_LEN);
            j->call_codecs = cs.codecs;
            j->call_subject = malloc(cs.subject.len + 1);
            if (!j->call_subject) { oc_job_free(j); return -1; }
            memcpy(j->call_subject, cs.subject.ptr, cs.subject.len);
            j->call_subject[cs.subject.len] = '\0';
            /* No more than fit beside the starter, in the order given. */
            uint16_t room = (uint16_t)(oc_config_get()->call_max > 1 ? oc_config_get()->call_max - 1 : 0);
            j->n_call_uids = cs.n_invite < room ? cs.n_invite : room;
            if (j->n_call_uids) {
                j->call_uids = malloc(j->n_call_uids * sizeof *j->call_uids);
                if (!j->call_uids) j->n_call_uids = 0;
                else memcpy(j->call_uids, uids, j->n_call_uids * sizeof *j->call_uids);
            }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_JOIN) {
            /* Join a call (CALLS.md §1): only its invitees may. */
            oc_call_join cj;
            if (oc_decode_call_join(&p, &cj) != OC_OK) return -1;
            c->call_gen++;   /* a start still out is overtaken */
            call_t *cc = call_find(cj.call_id);
            if (!cc) { send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "no such call"); continue; }
            if (!call_audience(cc, c->user_id)) {
                send_call_error(ep, c, OC_ERR_NOT_A_MEMBER, "not invited to this call");
                continue;
            }
            if (!g_relay) { send_call_error(ep, c, OC_ERR_CALL_UNAVAILABLE, "calls are unavailable"); continue; }
            if (!demo_ok(OC_DL_CALL, c->user_id)) {
                if (demo_refuse(c, NULL, 0, OC_DL_CALL) != 0) return -1;
                continue;
            }
            call_join_conn(ep, conns, cc, c, cj.device_key, cj.codecs);   /* a call send never closes c */
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_INVITE) {
            /* A participant asks more people (REQ-302): the writer says which of
             * them may be asked, and the call changes when the answer comes. */
            uint64_t uids[OC_MAX_CALL_INVITES];
            oc_call_invite ci;
            if (oc_decode_call_invite(&p, &ci, uids, OC_MAX_CALL_INVITES) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != ci.call_id) { send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call"); continue; }
            if (!ci.count) continue;
            oc_job *j = oc_job_new(OC_JOB_CALL_AUTH, c->conn_id);
            if (!j) return -1;
            j->call_op = OC_CALL_OP_INVITE;
            j->call_id = ci.call_id;
            j->user_id = c->user_id;
            j->call_uids = malloc(ci.count * sizeof *j->call_uids);
            if (!j->call_uids) { oc_job_free(j); return -1; }
            memcpy(j->call_uids, uids, ci.count * sizeof *j->call_uids);
            j->n_call_uids = ci.count;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_SUBJECT) {
            /* Anyone in the call may rename it; the rename is on its timeline. */
            oc_call_subject su;
            if (oc_decode_call_subject(&p, &su) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != su.call_id) { send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call"); continue; }
            if (!call_subject_ok(su.subject)) { send_call_error(ep, c, OC_ERR_CALL_SUBJECT, "a call needs a subject"); continue; }
            memcpy(cc->subject, su.subject.ptr, su.subject.len);
            cc->subject[su.subject.len] = '\0';
            oc_job *j = g_call_dbw ? oc_job_new(OC_JOB_CALL_LOG, 0) : NULL;
            if (j) {
                j->call_id = cc->call_id;
                j->call_log = OC_CALL_LOG_SUBJECT;
                j->user_id = c->user_id;
                j->call_subject = strdup(cc->subject);
                oc_dbwriter_submit(g_call_dbw, j);
            }
            call_send_state(ep, conns, cc, 0);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_RECORD) {
            /* Anyone in the call may start or stop recording it (CALLS.md §8),
             * where recording is offered; everyone in it is told. */
            oc_call_record rc;
            if (oc_decode_call_record(&p, &rc) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != rc.call_id) { send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call"); continue; }
            if (!rc.on) { call_rec_stop(ep, conns, cc, c->user_id, 1); continue; }
            if (cc->rec || cc->rec_pending) continue;
            if (!recording_offered()) {
                send_call_error(ep, c, OC_ERR_RECORDING_UNAVAILABLE, "recording is unavailable");
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_RECORDING_START, c->conn_id);
            if (!j) return -1;
            char base[1100];
            recordings_dir(base, sizeof base);
            j->call_id = cc->call_id;
            j->user_id = c->user_id;
            j->call_spool = strdup(base);
            j->call_cap_bytes = oc_config_get()->call_recording.max_mb * 1024u * 1024u;
            cc->rec_pending = 1;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_HISTORY || hdr.msg_type == OC_MSG_CALL_DETAIL) {
            /* Calls home's history and a call's page (CALLS.md §1): the reader
             * answers, to this user's calls only. */
            oc_job *j;
            if (hdr.msg_type == OC_MSG_CALL_HISTORY) {
                oc_call_history ch;
                if (oc_decode_call_history(&p, &ch) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_CALL_HISTORY, c->conn_id))) return -1;
                j->call_before_ms = ch.before_ms;
                j->call_limit = ch.limit;
            } else {
                oc_call_detail cd;
                if (oc_decode_call_detail(&p, &cd) != OC_OK) return -1;
                if (!(j = oc_job_new(OC_JOB_CALL_DETAIL, c->conn_id))) return -1;
                j->call_id = cd.call_id;
                j->call_line_from = cd.line_from;
            }
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_DELETE) {
            /* A transcript (an admin's) or a recording (its starter's, or an
             * admin's) deleted; the writer checks who may. */
            oc_call_delete cd;
            if (oc_decode_call_delete(&p, &cd) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_CALL_DELETE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->call_id = cd.call_id;
            j->call_del_what = cd.what;
            j->call_del_id = cd.id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_LEAVE) {
            /* Leave THIS call; a leave naming another is a no-op, so a late leave
             * cannot take someone out of the call they moved to. */
            oc_call_leave cl;
            if (oc_decode_call_leave(&p, &cl) != OC_OK) return -1;
            c->call_gen++;   /* a start still out is void */
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (cc && cc->call_id == cl.call_id) call_drop(ep, conns, cc, idx);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_DECLINE) {
            oc_call_decline cd;
            if (oc_decode_call_decline(&p, &cd) != OC_OK) return -1;
            call_t *cc = call_find(cd.call_id);
            if (cc && call_invited(cc, c->user_id) >= 0) {
                call_uninvite(cc, c->user_id);
                call_log(cc, OC_CALL_LOG_DECLINE, c->user_id);
                call_send_state(ep, conns, cc, 0);
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_END) {
            /* The starter ends it for everyone (REQ-301); nobody else may. */
            oc_call_end ce;
            if (oc_decode_call_end(&p, &ce) != OC_OK) return -1;
            call_t *cc = call_find(ce.call_id);
            if (!cc || !call_audience(cc, c->user_id)) send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "no call here");
            else if (cc->starter != c->user_id) send_call_error(ep, c, OC_ERR_NOT_CALL_STARTER,
                                                                "only the starter can end the call");
            else call_finish(ep, conns, cc, OC_CALL_END_ENDED);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_MEDIA) {
            /* Media over the connection, when UDP cannot reach the relay: the
             * relay forwards it as it would a datagram (relay.h). Not rate
             * limited beyond what the relay does -- it goes only to the
             * sender's call, and a call is capped. */
            oc_call_media_pkt cm;
            if (oc_decode_call_media_up(&p, &cm) != OC_OK) return -1;
            if (g_relay) oc_relay_from_tcp(g_relay, c->conn_id, cm.seq, cm.stream, cm.ct.ptr, cm.ct.len);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_CAMERA) {
            /* Turn a camera on or off (REQ-160): the relay carries its stream
             * only while on, and the others learn it from the roster, which
             * keeps its epoch -- nobody joined or left, so nobody rekeys. */
            oc_call_camera cam;
            if (oc_decode_call_camera(&p, &cam) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != cam.call_id) {
                send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call");
                continue;
            }
            uint8_t on = cam.on ? 1 : 0;
            if (g_relay) oc_relay_set_camera(g_relay, c->conn_id, on);
            if (cc->parts[idx].camera != on) {
                cc->parts[idx].camera = on;
                call_log_event(cc, on ? OC_CALL_EV_CAMERA_ON : OC_CALL_EV_CAMERA_OFF, c->user_id);
                if (cc->rec) oc_callrec_camera(cc->rec, c->user_id, on, wall_ms());
                call_send_roster(ep, conns, cc, 0, 0);
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_VIDEO_SUB) {
            /* Whose cameras the relay sends this participant (REQ-160): a view
             * asks only for the pictures it shows. */
            oc_call_video_sub vs;
            uint64_t who[OC_MAX_CALL_PARTICIPANTS];
            if (oc_decode_call_video_sub(&p, &vs, who, OC_MAX_CALL_PARTICIPANTS) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != vs.call_id) {
                send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call");
                continue;
            }
            if (g_relay) oc_relay_subscribe(g_relay, c->conn_id, vs.all, vs.users, vs.count);
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_SHARE) {
            /* Start or stop sharing a screen (REQ-161). One sharer at a time: a
             * start takes over from whoever was sharing, who learns it from the
             * CALL_STATE that follows. A stop from someone not sharing is a no-op. */
            oc_call_share sh;
            if (oc_decode_call_share(&p, &sh) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != sh.call_id) {
                send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call");
                continue;
            }
            uint64_t was = cc->sharer_conn;
            if (sh.on) cc->sharer_conn = c->conn_id;
            else if (cc->sharer_conn == c->conn_id) cc->sharer_conn = 0;
            if (cc->sharer_conn != was) {
                if (was) {
                    for (int k = 0; k < cc->n; k++)
                        if (cc->parts[k].conn_id == was) call_log_event(cc, OC_CALL_EV_SHARE_OFF, cc->parts[k].user_id);
                }
                if (cc->sharer_conn) call_log_event(cc, OC_CALL_EV_SHARE_ON, c->user_id);
                call_send_state(ep, conns, cc, 0);
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_CALL_KEY) {
            /* Sealed media keys (ARCH-113): forwarded, unread, from a participant
             * to the other participants it names, for the epoch that is current.
             * A copy for an earlier epoch is stale -- the sender will make one
             * for this epoch from the roster it is about to get -- and dropped. */
            oc_call_key ck;
            oc_call_key_entry ents[OC_MAX_CALL_PARTICIPANTS];
            if (oc_decode_call_key(&p, &ck, ents, OC_MAX_CALL_PARTICIPANTS) != OC_OK) return -1;
            int idx;
            call_t *cc = call_of_conn(c->conn_id, &idx);
            if (!cc || cc->call_id != ck.call_id) {
                send_call_error(ep, c, OC_ERR_NOT_IN_CALL, "not in this call");
                continue;
            }
            if (ck.epoch != cc->epoch) continue;
            uint64_t sender = c->user_id;
            uint64_t to_conn[OC_MAX_CALL_PARTICIPANTS];
            oc_call_key_for kf[OC_MAX_CALL_PARTICIPANTS];
            int nk = 0;
            for (uint16_t i = 0; i < ck.count; i++) {
                int r = call_part_of_user(cc, ents[i].recipient);
                if (r < 0 || ents[i].recipient == sender || ents[i].sealed.len != OC_CALL_SEALED_LEN) continue;
                if (cc->parts[r].recorder) {   /* sealed to the Recorder: opened here, by it alone */
                    if (cc->rec) oc_callrec_key(cc->rec, sender, ck.epoch, ents[i].sealed.ptr, ents[i].sealed.len);
                    continue;
                }
                to_conn[nk] = cc->parts[r].conn_id;
                kf[nk] = (oc_call_key_for){ cc->call_id, cc->epoch, sender, ents[i].sealed };
                nk++;
            }
            for (int i = 0; i < nk; i++) {
                uint8_t buf[256];
                oc_wbuf kw; oc_wbuf_init(&kw, buf, sizeof buf);
                if (oc_encode_call_key_for(&kw, OC_PROTOCOL_VERSION, &kf[i]) != OC_OK) continue;
                conn *rc = find_by_id(conns, to_conn[i]);
                if (rc) call_send(ep, rc, buf, kw.len);
            }
            continue;
        }
        if (hdr.msg_type == OC_MSG_AUDIT_QUERY) {
            oc_audit_query aq;
            if (oc_decode_audit_query(&p, &aq) != OC_OK) return -1;
            /* Owner/admin only; checked in the writer against the current role. */
            oc_job *j = oc_job_new(OC_JOB_AUDIT_QUERY, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->audit_limit = aq.limit ? aq.limit : 50;
            j->audit_before_ms = aq.before_ms;
            j->audit_family = aq.family;
            j->audit_actor = aq.actor_id;
            if (aq.action.len && oc_job_set_body(j, aq.action.ptr, aq.action.len) != 0) { oc_job_free(j); return -1; }
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_ALERTS_LIST || hdr.msg_type == OC_MSG_ALERT_ACK) {
            /* Critical failures (REQ-263), owner/admin only, checked by the
             * writer on the current role as the storage report is. */
            oc_alert_ack ack = { 0 };
            if (hdr.msg_type == OC_MSG_ALERT_ACK && oc_decode_alert_ack(&p, &ack) != OC_OK) return -1;
            oc_job *j = oc_job_new(hdr.msg_type == OC_MSG_ALERTS_LIST ? OC_JOB_ALERTS_LIST : OC_JOB_ALERT_ACK,
                                   c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->alert_id = ack.alert_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_USAGE_REQ) {
            /* Owner/admin only (REQ-043), checked in the writer on the current
             * role, as the storage report is. */
            oc_usage_req ur;
            if (oc_decode_usage_req(&p, &ur) != OC_OK) return -1;
            oc_job *j = oc_job_new(OC_JOB_USAGE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->usage_days = ur.days;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_STORAGE_STATUS_REQ) {
            /* Owner/admin only (REQ-214). The check lives in the writer, which
             * reads the user's CURRENT role, rather than here — the same shape
             * as SET_ROLE and the other admin operations. A role revoked
             * mid-session therefore takes effect immediately. */
            oc_job *j = oc_job_new(OC_JOB_STORAGE_STATUS, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            oc_dbwriter_submit(dbw, j);
            continue;
        }
        if (hdr.msg_type == OC_MSG_UPLOAD_BEGIN) {
            oc_upload_begin ub;
            if (oc_decode_upload_begin(&p, &ub) != OC_OK) return -1;
            if (c->xfer.state != XFER_NONE) {
                if (send_transfer_error(c, 0, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            if (ub.total_size > g_max_attach) {
                if (send_transfer_error(c, 0, OC_ERR_ATTACHMENT_TOO_LARGE) != 0) return -1;
                continue;
            }
            /* A snippet's text (REQ-226) is held to its own cap here, before a
             * byte of it is sent; ATTACH_MEDIA_SET checks it again when marked. */
            if (ub.media_kind == OC_MEDIA_SNIPPET && ub.total_size > OC_SNIPPET_MAX_SIZE) {
                if (send_transfer_error(c, 0, OC_ERR_ATTACHMENT_TOO_LARGE) != 0) return -1;
                continue;
            }
            /* A demo's files are small and few (demolimits.h). */
            if (g_demo_limits && (ub.total_size > OC_DEMO_MAX_UPLOAD || !demo_ok(OC_DL_UPLOAD, c->user_id))) {
                if (send_transfer_error(c, 0, OC_ERR_DEMO_LIMIT) != 0) return -1;
                continue;
            }
            /* Admission control (REQ-216): refuse at declaration, before a byte
             * moves, rather than failing a half-finished transfer. The reserve
             * below this point belongs to SQLite — spending it on attachments is
             * what would turn "attachments unavailable" into "chat down"
             * (REQ-212). Uses the cached sample, so this costs no syscall. */
            if (oc_storage_must_refuse(&g_sstat, &g_spol)) {
                if (send_transfer_error(c, 0, OC_ERR_STORAGE_FULL) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_ATTACH_CREATE, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = ub.channel_id;
            memcpy(j->idem, ub.idem, OC_IDEM_LEN);
            j->att_size = ub.total_size;
            j->filename = ub.filename.len ? strndup((const char *)ub.filename.ptr, ub.filename.len) : strdup("");
            j->mime     = ub.mime.len     ? strndup((const char *)ub.mime.ptr, ub.mime.len)         : strdup("");
            if (!j->filename || !j->mime) { return -1; }
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.state = XFER_UP_AWAIT_CREATE;
            c->xfer.declared_size = ub.total_size;
            continue;
        }
        if (hdr.msg_type == OC_MSG_UPLOAD_CHUNK) {
            oc_upload_chunk uc;
            if (oc_decode_upload_chunk(&p, &uc) != OC_OK) return -1;
            conn_xfer *x = &c->xfer;
            if (x->state != XFER_UP_ACTIVE || uc.attachment_id != x->attachment_id ||
                uc.seq != x->next_seq || uc.data.len > OC_ATTACH_CHUNK_SIZE ||
                x->received + uc.data.len > x->declared_size) {
                if (send_transfer_error(c, uc.attachment_id, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            /* Hand the bytes to a worker. The job owns a copy because the frame
             * buffer is reused, and because the write may outlive this frame.
             * UPLOAD_ACK is sent on completion, so an ack now means "durably
             * written" rather than merely "received". */
            oc_xfer_job *wj = oc_xfer_job_new(OC_XFER_WRITE, c->conn_id);
            if (!wj) return -1;
            wj->bw = x->bw;
            wj->attachment_id = x->attachment_id;
            wj->len = uc.data.len;
            if (uc.data.len) {
                wj->data = malloc(uc.data.len);
                if (!wj->data) { oc_xfer_job_free(wj); return -1; }
                memcpy(wj->data, uc.data.ptr, uc.data.len);
            }
            wj->sha = x->sha;   /* the worker hashes what it stores; back with the result */
            x->sha = NULL;
            x->in_flight = 1;
            oc_xferpool_submit(g_xfers, wj);
            /* Stop draining here. Frames already buffered stay buffered, and
             * update_interest drops EPOLLIN, so no further push can overflow the
             * frame buffer while we are paused (framebuf.h). Draining resumes
             * from the completion handler. */
            return 0;
        }
        if (hdr.msg_type == OC_MSG_UPLOAD_END) {
            oc_upload_end ue;
            if (oc_decode_upload_end(&p, &ue) != OC_OK) return -1;
            conn_xfer *x = &c->xfer;
            if (x->state != XFER_UP_ACTIVE || ue.attachment_id != x->attachment_id ||
                x->received != x->declared_size) {
                if (send_transfer_error(c, ue.attachment_id, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            if (!x->sha) {   /* a write failed, and took the digest with it */
                if (send_transfer_error(c, ue.attachment_id, OC_ERR_INTERNAL) != 0) return -1;
                continue;
            }
            mbedtls_sha256_finish(x->sha, x->digest);
            mbedtls_sha256_free(x->sha); free(x->sha); x->sha = NULL;
            /* Committing can be a full request/response against S3, so it goes
             * to the pool; the ATTACH_FINALIZE job is submitted when it lands.
             * Reaching here means no write is in flight: the read pause above
             * guarantees UPLOAD_END is only dispatched once the previous chunk
             * has completed. */
            oc_xfer_job *cj = oc_xfer_job_new(OC_XFER_COMMIT, c->conn_id);
            if (!cj) return -1;
            cj->bw = x->bw;
            /* COMMIT *consumes* the writer (oc_blob_put_commit frees it), so
             * ownership moves to the job here. Leaving x->bw set would let a
             * later xfer_reset abort an already-freed writer — the handle must
             * be reachable from exactly one place at a time. */
            x->bw = NULL;
            cj->attachment_id = x->attachment_id;
            x->state = XFER_UP_AWAIT_COMMIT;
            x->in_flight = 1;
            oc_xferpool_submit(g_xfers, cj);
            return 0;
        }
        if (hdr.msg_type == OC_MSG_DOWNLOAD_BEGIN) {
            oc_download_begin db;
            if (oc_decode_download_begin(&p, &db) != OC_OK) return -1;
            if (c->xfer.state != XFER_NONE) {
                if (send_transfer_error(c, db.attachment_id, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_ATTACH_LOOKUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->attachment_id = db.attachment_id;
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
            c->xfer.attachment_id = db.attachment_id;
            continue;
        }
        /* A build's release notes (PROTOCOL.md §5.16r): from the cache at once,
         * or fetched from central by the worker and answered when it lands. */
        if (hdr.msg_type == OC_MSG_RELEASE_NOTES_GET) {
            oc_release_notes_get g;
            oc_rn_answer a;
            memset(&a, 0, sizeof a);
            if (oc_decode_release_notes_get(&p, &g) != OC_OK) {
                uint8_t ebuf[160]; oc_wbuf ew; oc_wbuf_init(&ew, ebuf, sizeof ebuf);
                oc_error err = { OC_ERR_MALFORMED_FRAME, 0, { NULL, 0 }, oc_slice_str("not a build id") };
                if (oc_encode_error(&ew, c->version, &err) == OC_OK && out_append(c, ebuf, ew.len) != 0) return -1;
                continue;
            }
            oc_release_notes_worker *rn = g_rn_held;   /* this loop's, never another */
            int now = 1;
            if (rn) {
                char id[OC_BUILD_ID_MAX + 1];
                memcpy(id, g.build_id.ptr, g.build_id.len);
                id[g.build_id.len] = '\0';
                now = oc_release_notes_ask(rn, id, c->conn_id, &a);
            } else {
                memcpy(a.build_id, g.build_id.ptr, g.build_id.len);
            }
            if (now == 1) {
                size_t len = 0;
                int rc = rn_frame(&a, &len) == 0 ? out_append(c, g_enc, len) : -1;
                oc_rn_answer_free(&a);
                if (rc != 0) return -1;
            }
            continue;
        }
        /* An image preview (ARCH-137): the download's gate, then the rung. */
        if (hdr.msg_type == OC_MSG_PREVIEW_BEGIN) {
            oc_preview_begin pb;
            if (oc_decode_preview_begin(&p, &pb) != OC_OK) return -1;
            if (pb.rung != OC_PREVIEW_RUNG_INLINE && pb.rung != OC_PREVIEW_RUNG_EXPANDED) {
                if (send_transfer_error(c, pb.attachment_id, OC_ERR_PREVIEW_RUNG) != 0) return -1;
                continue;
            }
            if (c->xfer.state != XFER_NONE) {
                if (send_transfer_error(c, pb.attachment_id, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_PREVIEW_LOOKUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->attachment_id = pb.attachment_id;
            j->pv_rung = pb.rung;
            c->xfer.preview = pb.rung;
            c->xfer.attachment_id = pb.attachment_id;
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
            continue;
        }
        /* Voice input (REQ-296-300, ARCH-112): one segment of speech, uploaded
         * whole before anything is done with it. */
        if (hdr.msg_type == OC_MSG_STT_BEGIN) {
            oc_stt_begin sb;
            if (oc_decode_stt_begin(&p, &sb) != OC_OK) return -1;
#ifdef OC_STT
            uint16_t refuse = 0;
            const char *why = "";
            if (!g_stt) { refuse = OC_ERR_STT_UNAVAILABLE; why = "voice input is off"; }
            else if (c->stt_up.active || sb.sample_count == 0 ||
                     (sb.mode != OC_STT_MODE_PTT && sb.mode != OC_STT_MODE_FREE) ||
                     (sb.mode == OC_STT_MODE_FREE && sb.channel_id == 0)) {
                refuse = OC_ERR_TRANSFER_PROTOCOL; why = "bad segment";
            }
            else if (sb.sample_count > (uint32_t)OC_STT_MAX_SECS * OC_STT_RATE) {
                refuse = OC_ERR_SEGMENT_TOO_LONG; why = "segment too long";
            }
            else if (sb.channel_id && pdm_find(sb.channel_id)) {
                refuse = OC_ERR_FORBIDDEN; why = "voice input is not offered in an encrypted conversation";
            }
            else if (stt_waiting(c->conn_id) >= OC_STT_WAIT_MAX || !stt_rate_ok(c)) {
                refuse = OC_ERR_STT_UNAVAILABLE; why = "too many segments";
            }
            if (!refuse) {
                c->stt_up.pcm = malloc((size_t)sb.sample_count * sizeof(int16_t));
                if (!c->stt_up.pcm) { refuse = OC_ERR_STT_UNAVAILABLE; why = "out of memory"; }
            }
            if (refuse) { if (stt_refuse(c, sb.segment_id, refuse, why) != 0) return -1; continue; }
            c->stt_up.active = 1;
            c->stt_up.id = sb.segment_id;
            c->stt_up.mode = sb.mode;
            c->stt_up.channel_id = sb.channel_id;
            c->stt_up.thread_root = sb.thread_root;
            memcpy(c->stt_up.idem, sb.idem, OC_IDEM_SIZE);
            c->stt_up.samples = sb.sample_count;
            c->stt_up.got = 0;
            c->stt_up.next_seq = 0;
#else
            if (stt_refuse(c, sb.segment_id, OC_ERR_STT_UNAVAILABLE, "voice input is not built in") != 0) return -1;
#endif
            continue;
        }
        if (hdr.msg_type == OC_MSG_STT_CHUNK) {
            oc_stt_chunk sc;
            if (oc_decode_stt_chunk(&p, &sc) != OC_OK) return -1;
#ifdef OC_STT
            if (!c->stt_up.active || sc.segment_id != c->stt_up.id || sc.seq != c->stt_up.next_seq ||
                (sc.data.len & 1) || sc.data.len / 2 > (size_t)(c->stt_up.samples - c->stt_up.got)) {
                /* Out of order or over the declared length: the segment is void. */
                if (c->stt_up.active && sc.segment_id == c->stt_up.id) {
                    free(c->stt_up.pcm);
                    memset(&c->stt_up, 0, sizeof c->stt_up);
                }
                if (stt_refuse(c, sc.segment_id, OC_ERR_TRANSFER_PROTOCOL, "bad chunk") != 0) return -1;
                continue;
            }
            /* The bytes as they came, little-endian; the worker orders them
             * (stt_worker.h). */
            memcpy(c->stt_up.pcm + c->stt_up.got, sc.data.ptr, sc.data.len);
            c->stt_up.got += (uint32_t)(sc.data.len / 2);
            c->stt_up.next_seq++;
#endif
            continue;
        }
        if (hdr.msg_type == OC_MSG_STT_END) {
            oc_stt_end se;
            if (oc_decode_stt_end(&p, &se) != OC_OK) return -1;
#ifdef OC_STT
            if (!c->stt_up.active || se.segment_id != c->stt_up.id || c->stt_up.got != c->stt_up.samples) {
                if (c->stt_up.active && se.segment_id == c->stt_up.id) {
                    free(c->stt_up.pcm);
                    memset(&c->stt_up, 0, sizeof c->stt_up);
                }
                if (stt_refuse(c, se.segment_id, OC_ERR_TRANSFER_PROTOCOL, "incomplete segment") != 0) return -1;
                continue;
            }
            stt_pend *x = calloc(1, sizeof *x);
            if (!x) return -1;
            x->req = ++g_stt_req_seq;
            x->conn_id = c->conn_id;
            x->segment_id = c->stt_up.id;
            x->mode = c->stt_up.mode;
            x->channel_id = c->stt_up.channel_id;
            x->thread_root = c->stt_up.thread_root;
            memcpy(x->idem, c->stt_up.idem, OC_IDEM_SIZE);
            x->pcm = c->stt_up.pcm;
            x->samples = c->stt_up.samples;
            memset(&c->stt_up, 0, sizeof c->stt_up);
            stt_append(x);
            if (x->channel_id == 0) {
                /* Push to talk with no conversation yet (the New message pane):
                 * nothing to check and nobody to mention, so straight to the
                 * worker. */
                x->stage = STT_AT_WORKER;
                int16_t *pcm = x->pcm;
                x->pcm = NULL;
                if (oc_stt_worker_submit(g_stt, x->req, pcm, x->samples) != 0) {
                    uint32_t sid = x->segment_id;
                    stt_unlink(x);
                    if (stt_refuse(c, sid, OC_ERR_STT_UNAVAILABLE, "recognizer busy") != 0) return -1;
                }
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_STT_PREP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->channel_id = x->channel_id;
            j->stt_mode = x->mode;
            j->stt_req = x->req;
            oc_dbwriter_submit(dbw, j);
#endif
            continue;
        }
        /* The export of a video message (ARCH-135): the download's gate in the
         * lookup, then the copy already made, or the worker makes it. Refused by
         * name, the connection kept, when export is not running here. */
        if (hdr.msg_type == OC_MSG_EXPORT_GET) {
            oc_export_get eg;
            if (oc_decode_export_get(&p, &eg) != OC_OK) return -1;
            if (!g_export) {
                if (export_refuse(c, eg.attachment_id, OC_ERR_EXPORT_UNAVAILABLE) != 0) return -1;
                continue;
            }
            if (c->xfer.state != XFER_NONE) {
                /* One transfer at a time; the one running is left alone. */
                if (export_refuse(c, eg.attachment_id, OC_ERR_TRANSFER_PROTOCOL) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_EXPORT_LOOKUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->attachment_id = eg.attachment_id;
            j->exp_version = strdup(g_export_codecs->version);
            c->xfer.export = 1;
            c->xfer.attachment_id = eg.attachment_id;
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
            continue;
        }
#ifdef OC_TTS
        if (hdr.msg_type == OC_MSG_AUDIO_GET) {
            oc_audio_get ag;
            if (oc_decode_audio_get(&p, &ag) != OC_OK) return -1;
            if (!g_tts) {
                if (tts_refuse(c, ag.message_id) != 0) return -1;
                continue;
            }
            c->xfer.audio_message_id = ag.message_id;
            /* One transfer at a time on a connection, as for an attachment: the
             * pump and its backpressure are per connection, not per request. */
            if (c->xfer.state != XFER_NONE) {
                c->xfer.audio = 1;
                int rc = send_transfer_error(c, ag.message_id, OC_ERR_TRANSFER_PROTOCOL);
                if (rc != 0) return -1;
                continue;
            }
            /* A listener plays messages one at a time; this bounds a client that
             * asks for a whole history at once and would occupy the worker. */
            if (!audio_rate_ok(c)) {
                c->xfer.audio = 1;
                int rc = send_transfer_error(c, ag.message_id, OC_ERR_TTS_UNAVAILABLE);
                c->xfer.audio = 0;
                if (rc != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_TTS_LOOKUP, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = ag.message_id;
            j->tts_model_version = strdup(g_tts_engine->version);
            j->tts_voices = tts_voice_list();
            j->tts_lang = strdup(g_tts_engine->lang ? g_tts_engine->lang : "");
            tts_lookup_sent(j);
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.audio = 1;
            c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
            continue;
        }
        /* Hear a voice before choosing it (REQ-292): the voice's audition
         * sentence, downloaded exactly as a message's speech is, as message 0.
         * The same one-transfer rule and the same rate limit apply; there is no
         * read gate, because a preview is nobody's message. */
        if (hdr.msg_type == OC_MSG_VOICE_PREVIEW_GET) {
            oc_voice_preview_get vp;
            if (oc_decode_voice_preview_get(&p, &vp) != OC_OK) return -1;
            if (!g_tts) {
                if (tts_refuse(c, 0) != 0) return -1;
                continue;
            }
            if (c->xfer.state != XFER_NONE) {
                /* Busy with another download -- most often the next message being
                 * read aloud. Refuse the preview WITHOUT touching that transfer:
                 * send_transfer_error resets the connection's transfer, and would
                 * silently abort a listen for the sake of a voice sample. */
                uint8_t ctxb[8] = { 0 };               /* message 0: the preview */
                uint8_t tmp[96]; oc_wbuf ew; oc_wbuf_init(&ew, tmp, sizeof tmp);
                oc_error e = { OC_ERR_TRANSFER_PROTOCOL, 0, { ctxb, 8 }, oc_slice_str("transfer busy") };
                oc_encode_error(&ew, OC_PROTOCOL_VERSION, &e);
                if (out_append(c, tmp, ew.len) != 0) return -1;
                continue;
            }
            c->xfer.audio_message_id = 0;
            int voice = -1;
            if (g_tts && g_tts_engine && g_tts_engine->voice_id && vp.voice_id.len) {
                for (int i = 0; i < g_tts_engine->voices; i++) {
                    const char *vid = g_tts_engine->voice_id(i);
                    if (vid && strlen(vid) == vp.voice_id.len && memcmp(vid, vp.voice_id.ptr, vp.voice_id.len) == 0) {
                        voice = i;
                        break;
                    }
                }
            }
            const char *preview = g_tts_engine && g_tts_engine->preview ? g_tts_engine->preview : "";
            int refuse = voice < 0 || !preview[0] ? OC_ERR_TTS_UNAVAILABLE
                       : !audio_rate_ok(c) ? OC_ERR_TTS_UNAVAILABLE : 0;
            if (refuse) {                              /* nothing in flight to disturb */
                if (send_transfer_error(c, 0, (uint16_t)refuse) != 0) return -1;
                continue;
            }
            oc_job *j = oc_job_new(OC_JOB_TTS_PREVIEW, c->conn_id);
            if (!j) return -1;
            j->user_id = c->user_id;
            j->message_id = 0;
            j->tts_voice = (uint8_t)voice;
            j->tts_text = strdup(preview);
            j->tts_model_version = strdup(g_tts_engine->version);
            tts_lookup_sent(j);
            xfer_submit(dbw, &c->xfer, j);
            c->xfer.audio = 1;
            c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
            continue;
        }
#else
        /* Read-aloud is not built in: the same refusal a daemon built with it
         * gives when it has no engine, not the unknown-frame close below. */
        if (hdr.msg_type == OC_MSG_AUDIO_GET) {
            oc_audio_get ag;
            if (oc_decode_audio_get(&p, &ag) != OC_OK) return -1;
            if (tts_refuse(c, ag.message_id) != 0) return -1;
            continue;
        }
        if (hdr.msg_type == OC_MSG_VOICE_PREVIEW_GET) {
            oc_voice_preview_get vp;
            if (oc_decode_voice_preview_get(&p, &vp) != OC_OK) return -1;
            if (tts_refuse(c, 0) != 0) return -1;
            continue;
        }
#endif
        /* A test harness's barrier (protocol 54), with test hooks on only: off,
         * it is no type this daemon knows, and falls to the refusal below. */
        if (hdr.msg_type == OC_MSG_SYNC && oc_config_get()->dev.test_hooks) {
            oc_sync sy;
            if (oc_decode_sync(&p, &sy) != OC_OK) return -1;
            if (!c->sync_pending) g_syncs_pending++;
            c->sync_pending = 1;
            c->sync_token = sy.token;
            if (sync_try(c, dbw) != 0) return -1;
            continue;
        }
        if (hdr.msg_type == OC_MSG_TRANSFER_CANCEL) {
            oc_transfer_cancel tc;
            if (oc_decode_transfer_cancel(&p, &tc) != OC_OK) return -1;
            xfer_reset(&c->xfer);   /* aborts an open upload blob; drops a download */
            continue;
        }
        /* No branch claimed this type. Silently ignoring it was indistinguishable
         * from handling it and choosing to say nothing, which is the worst thing
         * to do to an implementer: their frame vanishes and the connection stays
         * up. Every type our own client sends is dispatched above, so reaching
         * here means the peer sent something this version does not define. */
        {
            uint8_t ebuf[128]; oc_wbuf ew; oc_wbuf_init(&ew, ebuf, sizeof ebuf);
            oc_error err = { OC_ERR_UNEXPECTED_MSG_TYPE, 1, oc_slice_str("frame"),
                             oc_slice_str("message type not valid in this state") };
            oc_encode_error(&ew, c->version, &err);
            out_append(c, ebuf, ew.len);
            return -1;
        }
    }
}

/* --- HTTP / incoming webhooks (ARCH-32, REQ-170) ------------------------ */

static int hexval(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Tokens are random BYTES on the daemon side but must reach a human as text:
 * an invite gets shared in a message, and a webhook token goes into a URL —
 * /webhook/<hex-token> already assumed hex at the HTTP end. Both were being sent
 * to clients verbatim, so what the UI displayed was unreadable and, for
 * webhooks, would never have matched the endpoint. Encode on the way out and
 * decode on the way back in. */
static void hex_encode(const uint8_t *in, size_t n, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = H[in[i] >> 4]; out[2 * i + 1] = H[in[i] & 15]; }
    out[2 * n] = '\0';
}

static int hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t outcap) {
    if (hexlen % 2 != 0 || hexlen / 2 > outcap) return -1;
    for (size_t i = 0; i < hexlen; i += 2) {
        int hi = hexval(hex[i]), lo = hexval(hex[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(hexlen / 2);
}

/* Queue an HTTP/1.1 response (Connection: close) into the output buffer, in the
 * shape every answer of the stack has (http.h). */
static void http_reply(conn *c, int status, const char *ctype, const char *body, size_t blen) {
    char hdr[OC_HTTP_HEAD_MAX];
    size_t n = oc_http_head(hdr, sizeof hdr, status, ctype, blen);
    if (!n) return;
    out_append(c, (const uint8_t *)hdr, n);
    if (body && blen) out_append(c, (const uint8_t *)body, blen);
}

/* The sites the I/O threads serve (http.h, ARCH-32). On the TLS port, to a peer
 * that did not negotiate oc/1: the incoming webhook, which touches workspace
 * state and so is the loop's. On the health port (ARCH-25): `/healthz`, and the
 * landing page for every other path, both answered on the I/O thread. */
#define WEBHOOK_PREFIX "/webhook/"
/* The MCP endpoint (docs/details/MCP.md): its path, its body's bound, and how
 * many failed sign-ins a source may make in a window (REQ-191). */
#define OC_MCP_PATH         "/mcp"
#define OC_MCP_MAX_BODY     (4u * OC_MAX_BODY_SIZE)   /* a post's 64 KiB text, escaped, and the envelope */
#define OC_MCP_FAIL_MAX     20u                       /* failed sign-ins a source may make... */
#define OC_MCP_FAIL_WINDOW  60000u                    /* ...in this many ms (REQ-191) */
/* The sign-in pages (AUTH.md §8.10): a GET shows one, a POST is its form. */
#define WEB_MAX_BODY 8192u
/* The browser client's way onto the wire (CLIENT.md §4, ARCH-74): a WebSocket
 * upgrade, after which the connection carries the binary protocol in frames,
 * handled on the I/O thread (ioloop.c). */
#define WS_PATH "/ws"
static const oc_http_route TLS_ROUTES[] = {
    { "GET",  WS_PATH, 0, OC_HTTP_WS, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", WEBHOOK_PREFIX, 1, OC_HTTP_LOOP, OC_MAX_BODY_SIZE, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* Central's check of the address this workspace reported (AUTH.md §3.6). */
    { "POST", OC_ADDRESS_PROOF_PATH, 0, OC_HTTP_LOOP, 256, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/signin", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signin", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signin/verify", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/signup", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signup", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/password", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/password", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/security", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/security", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/reset", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/webauthn.js", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/codes.js", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/showpw.js", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/reset", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/device", 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/device", 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};

/* A workspace address is a perfectly natural thing to paste into a browser, so
 * every non-/healthz path on the health port answers with this instead of a
 * bare 404: enough to confirm "yes, an OpenChime workspace lives here, you need
 * a client", and nothing more. It deliberately leaks no workspace identity, user
 * list, or version -- an unauthenticated stranger learns only that the daemon is
 * running. Static and self-contained (no external fetches). */
static const char LANDING_BODY[] =
    "<!DOCTYPE html>\n"
    "<html lang=\"en\">\n"
    "<head>\n"
    "<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>OpenChime</title>\n"
    "<style>\n"
    "body{background:#14161a;color:#d8dee9;font:16px/1.6 ui-sans-serif,system-ui,"
    "-apple-system,Segoe UI,Roboto,sans-serif;display:flex;align-items:center;"
    "justify-content:center;min-height:100vh;margin:0}\n"
    "main{max-width:32rem;padding:2rem;text-align:center}\n"
    "h1{font-size:1.5rem;font-weight:600;margin:0 0 .5rem}\n"
    "p{margin:.5rem 0;color:#9aa5b1}\n"
    "a{color:#88c0d0}\n"
    "</style>\n"
    "</head>\n"
    "<body>\n"
    "<main data-oc-page=\"landing\">\n"
    "<h1>OpenChime</h1>\n"
    "<p>An OpenChime workspace is running here.</p>\n"
    "<p>This address speaks the OpenChime protocol. Open it in an OpenChime client "
    "to sign in%s</p>\n"
    "<p><a href=\"https://github.com/openchime/openchime\">openchime</a></p>\n"
    "</main>\n"
    "</body>\n"
    "</html>\n";

/* Any method, as the health responder always answered; a body is read and
 * ignored, up to a small limit. */
#define HEALTH_MAX_BODY 4096u
static const oc_http_route HEALTH_ROUTES[] = {
    { NULL, "/healthz", 0, OC_HTTP_STATIC, HEALTH_MAX_BODY, "text/plain", "OK", 2, NULL, NULL, 0, NULL, NULL },
    /* The protocol in WebSocket frames, in the clear, for a browser page served
     * from the same box in development; a deployment fronts both with TLS. */
    { "GET", WS_PATH, 0, OC_HTTP_WS, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};
/* The workspace's address now: OPENCHIME_MANAGED_ADDRESS when set, else the name
 * a self-hosted daemon adopted from central's certificate (TLS.md, the `central`
 * source), else none. The adopted name is published as the passkey names are:
 * an immutable copy swapped atomically, replaced copies kept until exit. */
static const char *g_adopted;
static const char *workspace_address_now(const oc_config *cfg) {
    if (cfg->workspace_address && cfg->workspace_address[0]) return cfg->workspace_address;
    return __atomic_load_n(&g_adopted, __ATOMIC_ACQUIRE);
}

/* LANDING_BODY with its one variable part: where the web client is, when this
 * daemon serves one (webapp.h) -- on the TLS port, at the workspace's address
 * when it has one, else at this host's -- or nothing. Each page is a route of
 * its own, built whole and then published as the plaintext site's fallback by
 * an atomic swap (http.c loads it so); a published page is never written, and
 * is kept until exit, since two I/O threads may be answering from it. */
static const oc_http_route LANDING_ROUTE = {
    NULL, "/", 1, OC_HTTP_STATIC, HEALTH_MAX_BODY, "text/html; charset=utf-8", NULL, 0, NULL, NULL, 0, NULL, NULL
};
static oc_http_site  g_tls_site, g_health_site;
static pthread_mutex_t g_landing_mu = PTHREAD_MUTEX_INITIALIZER;
static void landing_publish(void) {
    pthread_mutex_lock(&g_landing_mu);   /* built from the address read inside, so the last published is the latest */
    char app[600] = ".";
    if (oc_webapp_loaded()) {
        const oc_config *cfg = oc_config_get();
        const char *addr = workspace_address_now(cfg);
        int ok = 1;
        for (const char *a = addr; a && *a; a++)
            if (!(isalnum((unsigned char)*a) || *a == '.' || *a == '-')) ok = 0;
        if (addr && ok && cfg->proto_port == 443)
            snprintf(app, sizeof app, ", or use the web client: <a href=\"https://%s/app/\">https://%s/app/</a>.", addr, addr);
        else if (addr && ok)
            snprintf(app, sizeof app, ", or use the web client: <a href=\"https://%s:%d/app/\">https://%s:%d/app/</a>.",
                     addr, cfg->proto_port, addr, cfg->proto_port);
        else
            snprintf(app, sizeof app, ", or use the web client at <code>/app/</code> on port %d over HTTPS.", cfg->proto_port);
    }
    size_t cap = sizeof LANDING_BODY + 640;
    char *body = malloc(cap);
    oc_http_route *rt = malloc(sizeof *rt);
    if (body && rt) {
        int n = snprintf(body, cap, LANDING_BODY, app);
        *rt = LANDING_ROUTE;
        rt->body = body;
        rt->body_len = n > 0 && (size_t)n < cap ? (size_t)n : 0;
        __atomic_store_n(&g_health_site.fallback, rt, __ATOMIC_RELEASE);
    } else {
        free(body); free(rt);            /* out of memory: the page stays as it was */
    }
    pthread_mutex_unlock(&g_landing_mu);
}

void oc_netloop_set_adopted_address(const char *name) {
    const char *copy = name && *name ? strdup(name) : NULL;
    if (name && *name && !copy) return;   /* out of memory: the address stays as it was */
    __atomic_store_n(&g_adopted, copy, __ATOMIC_RELEASE);
    landing_publish();
}

/* The sites as served: the fixed routes above, then the web client's when its
 * wasm is beside the binary (webapp.h) -- on the TLS port only, where the
 * sign-in pages it chains to live; the health port stays health and the
 * development page's WebSocket, nothing a person signs in through in the clear. */
static oc_http_route g_tls_routes[sizeof TLS_ROUTES / sizeof TLS_ROUTES[0] + 18];
static void sites_init(void) {
    size_t na = 0;
    const oc_http_route *app = oc_webapp_routes(&na);
    size_t nt = sizeof TLS_ROUTES / sizeof TLS_ROUTES[0];
    memcpy(g_tls_routes, TLS_ROUTES, sizeof TLS_ROUTES);
    /* The MCP endpoint, when it is on (docs/details/MCP.md): POST only, so a GET
     * or DELETE of it is answered 405 by the I/O thread. Off, it is not a route. */
    if (oc_config_get()->mcp.enabled) {
        static const oc_http_route MCP_ROUTE =
            { "POST", OC_MCP_PATH, 0, OC_HTTP_LOOP, OC_MCP_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL };
        g_tls_routes[nt++] = MCP_ROUTE;
        /* ...and with it the authorization server a person's AI client signs
         * in through (AUTH.md §8.13). Its handlers say so while
         * OPENCHIME_MCP_CONNECTIONS is off, which may change while running. */
        static const oc_http_route OA_ROUTES[] = {
            /* Each document at its own path, and under it a resource's path
             * (RFC 9728 §3.1, RFC 8414 §3.1), which some clients ask first. */
            { "GET",  OC_OAUTH_RESOURCE_PATH, 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OC_OAUTH_RESOURCE_PATH, 1, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OC_OAUTH_SERVER_PATH, 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OC_OAUTH_SERVER_PATH, 1, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OC_OAUTH_AUTHORIZE_PATH, 0, OC_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OC_OAUTH_TOKEN_PATH, 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OC_OAUTH_REGISTER_PATH, 0, OC_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
        };
        for (size_t i = 0; i < sizeof OA_ROUTES / sizeof OA_ROUTES[0]; i++) g_tls_routes[nt++] = OA_ROUTES[i];
    }
    for (size_t i = 0; i < na && i < 8; i++) g_tls_routes[nt + i] = app[i];
    g_tls_site.routes = g_tls_routes; g_tls_site.n = nt + (na < 8 ? na : 8); g_tls_site.fallback = NULL;
    g_health_site.routes = HEALTH_ROUTES; g_health_site.n = sizeof HEALTH_ROUTES / sizeof HEALTH_ROUTES[0];
    landing_publish();
}

/* Dispatch one webhook post, routed here by the I/O thread (POST under
 * WEBHOOK_PREFIX). Returns 0 to keep the connection (the post is awaiting its
 * result) or -1 to close (a response has been queued). */
static int on_http_request(conn *c, const oc_http_req *req, oc_dbwriter *dbw) {
    static const char PFX[] = WEBHOOK_PREFIX;
    size_t pfx = sizeof PFX - 1;
    if (req->path_len <= pfx || memcmp(req->path, PFX, pfx) != 0) {
        http_reply(c, 404, "text/plain", "not found\n", 10);
        return -1;
    }
    const char *tokhex = req->path + pfx;
    size_t tokhexlen = req->path_len - pfx;
    const char *q = memchr(tokhex, '?', tokhexlen);      /* drop any query string */
    if (q) tokhexlen = (size_t)(q - tokhex);

    uint8_t token[OC_SESSION_TOKEN_LEN];
    if (hex_decode(tokhex, tokhexlen, token, sizeof token) != (int)sizeof token) {
        http_reply(c, 404, "text/plain", "not found\n", 10);
        return -1;
    }
    /* What the payload says, composed and capped at a message's size (ARCH-71). */
    char *text = malloc(OC_MAX_BODY_SIZE + 1);
    size_t tlen = 0;
    if (!text) {
        http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    if (!oc_http_webhook_payload(req, text, OC_MAX_BODY_SIZE + 1, &tlen) || tlen == 0) {
        free(text);
        http_reply(c, 400, "text/plain", "empty message\n", 14);
        return -1;
    }

    char key[2 * OC_SESSION_TOKEN_LEN + 1];
    size_t klen = tokhexlen < sizeof key - 1 ? tokhexlen : sizeof key - 1;
    memcpy(key, tokhex, klen); key[klen] = '\0';
    uint64_t now = now_ms();
    if (g_webhook_rl && oc_ratelimit_blocked(g_webhook_rl, key, now)) {
        free(text);
        http_reply(c, 429, "text/plain", "rate limited\n", 13);
        return -1;
    }
    if (g_webhook_rl) oc_ratelimit_record(g_webhook_rl, key, now);

    oc_job *j = oc_job_new(OC_JOB_WEBHOOK_POST, c->conn_id);
    if (!j || oc_job_set_token(j, token, sizeof token) != 0 ||
        oc_job_set_body(j, text, tlen) != 0) {
        free(text);
        http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    free(text);                /* the job holds its own copy */
    oc_dbwriter_submit(dbw, j);
    c->http_pending = 1;       /* response written when the post result returns */
    return 0;
}

/* --- the sign-in pages (AUTH.md §8.10) ------------------------------------- */

/* A page with its headers: the policy names the sign-in's callback. */
/* `scripts`: the page runs the passkey script (AUTH.md §8.6). */
static void web_reply_ex(conn *c, int status, const char *html, size_t len, const char *redirect_uri,
                         const char *location, int scripts) {
    char extra[1024], hdr[1536];
    if (oc_page_headers_ex(redirect_uri, scripts, extra, sizeof extra) != 0) extra[0] = '\0';
    if (location) {
        size_t el = strlen(extra);
        int n = snprintf(extra + el, sizeof extra - el, "Location: %s\r\n", location);
        if (n < 0 || (size_t)n >= sizeof extra - el) { status = 500; extra[el] = '\0'; html = "error\n"; len = 6; }
    }
    size_t n = oc_http_head_ex(hdr, sizeof hdr, status, "text/html; charset=utf-8", len, extra);
    if (!n) return;
    out_append(c, (const uint8_t *)hdr, n);
    if (len) out_append(c, (const uint8_t *)html, len);
}

static void web_reply(conn *c, int status, const char *html, size_t len, const char *redirect_uri,
                      const char *location) {
    web_reply_ex(c, status, html, len, redirect_uri, location, 0);
}

static void web_page(conn *c, int status, const oc_page *pg) {
    size_t len = 0;
    char *html = oc_page_render(pg, &len);
    if (!html) { http_reply(c, 500, "text/plain", "error\n", 6); return; }
    int scripts = pg->pk_mode != 0 || (pg->kind == OC_PAGE_SECURITY && pg->sec == OC_SEC_CODES) ||
                  oc_page_has_password(pg);
    int opts = (scripts ? OC_PAGE_HDR_SCRIPTS : 0) |
               (pg->kind == OC_PAGE_SIGNUP && pg->demo ? OC_PAGE_HDR_PREFETCH : 0);
    web_reply_ex(c, status, html, len, pg->redirect_uri, NULL, opts);
    free(html);
}

/* A post is from the page itself: its Origin is this origin, which a form on
 * any other site cannot claim. The tunnel sends the daemon's origin for the
 * pages it serves, and nothing else (client/core/signin.c). */
static int same_origin(const oc_http_req *req) {
    if (!req->host || !req->origin || req->origin_len != 8 + req->host_len) return 0;
    return memcmp(req->origin, "https://", 8) == 0 &&
           memcmp(req->origin + 8, req->host, req->host_len) == 0;
}

/* A form or query field, bounded; "" when absent. -1 if malformed or too long. */
static int field_get(const char *q, const char *key, char *out, size_t cap) {
    int r = oc_query_get(q, key, out, cap);
    if (r == 0) out[0] = '\0';
    return r < 0 ? -1 : 0;
}

/* Whether `s` has the shape of a compact JWS: three base64url segments, the
 * last a signature, short enough to be an invite (AUTH.md §8.12). Its meaning
 * is the writer's to check. */
static int is_compact_jws(const char *s) {
    size_t n = strlen(s), dots = 0;
    if (n < 40 || n > 1000) return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (ch == '.') { if (i == 0 || i + 1 == n || s[i - 1] == '.') return 0; dots++; }
        else if (!isalnum((unsigned char)ch) && ch != '-' && ch != '_') return 0;
    }
    return dots == 2;
}

/* A demo visitor's name (AUTH.md §8.12), trimmed in place: at most 40
 * characters, valid UTF-8 with no control or format character, and not the
 * demo's own. The writer refuses an owner's or an admin's. */
#define DEMO_NAME_MAX 40
static oc_page_err demo_name_check(char *name) {
    size_t n = strlen(name), a = 0;
    while (a < n && isspace((unsigned char)name[a])) a++;
    while (n > a && isspace((unsigned char)name[n - 1])) n--;
    memmove(name, name + a, n - a);
    name[n - a] = '\0';
    n -= a;
    if (n == 0) return OC_PERR_NAME_EMPTY;
    size_t chars = 0;
    for (utf8proc_ssize_t i = 0; i < (utf8proc_ssize_t)n;) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)name + i, (utf8proc_ssize_t)n - i, &cp);
        if (k <= 0) return OC_PERR_NAME_CHARS;
        utf8proc_category_t cat = utf8proc_category(cp);
        if (cat == UTF8PROC_CATEGORY_CC || cat == UTF8PROC_CATEGORY_CF || cat == UTF8PROC_CATEGORY_CN ||
            cat == UTF8PROC_CATEGORY_CS || cat == UTF8PROC_CATEGORY_CO) return OC_PERR_NAME_CHARS;
        i += k;
        chars++;
    }
    if (chars > DEMO_NAME_MAX) return OC_PERR_NAME_LONG;
    if (strcasecmp(name, "OpenChime") == 0 || strcasecmp(name, "OpenChime Demo") == 0) return OC_PERR_NAME_RESERVED;
    return OC_PERR_NONE;
}

/* The username a demo visitor gets: the name's ASCII letters and digits,
 * lowercased, up to 20, then "-" and four random base32 characters, so two
 * visitors of the same name are two people; "guest" when the name has none. */
static int demo_username(const char *name, char *out, size_t cap) {
    static const char B32[] = "abcdefghijklmnopqrstuvwxyz234567";
    char base[21];
    size_t o = 0;
    for (const char *p = name; *p && o < 20; p++)
        if (isalnum((unsigned char)*p) && !((unsigned char)*p & 0x80)) base[o++] = (char)tolower((unsigned char)*p);
    base[o] = '\0';
    uint8_t rnd[4];
    if (oc_rand_bytes(rnd, sizeof rnd) != 0) return -1;
    int n = snprintf(out, cap, "%s-%c%c%c%c", o ? base : "guest",
                     B32[rnd[0] & 31], B32[rnd[1] & 31], B32[rnd[2] & 31], B32[rnd[3] & 31]);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* What the demo's sign-up page says beside the form: the terms, where
 * OPENCHIME_DEMO_TERMS_URL says (none: named without a link), and the minutes
 * to the nightly erase at 00:00 UTC, rounded up. */
static const char *g_demo_terms;   /* OPENCHIME_DEMO_TERMS_URL, published once at boot */
void oc_netloop_set_demo_terms(const char *url) {
    const char *copy = url && *url ? strdup(url) : NULL;
    __atomic_store_n(&g_demo_terms, copy, __ATOMIC_RELEASE);
}

static void demo_page_facts(oc_dbwriter *dbw, char *terms, size_t cap, unsigned *left_min) {
    (void)dbw;
    const char *url = __atomic_load_n(&g_demo_terms, __ATOMIC_ACQUIRE);
    snprintf(terms, cap, "%s", url ? url : "");
    time_t now = oc_clock_wall_s();
    unsigned left_s = (unsigned)(86400 - (unsigned long)(now % 86400));
    *left_min = (left_s + 59) / 60;
}

static int on_device_page(conn *c, int post, const char *q, oc_dbwriter *dbw);   /* fwd */
static int on_step_page(conn *c, const char *q, oc_dbwriter *dbw);               /* fwd */

/* The names a passkey may be made for, and the one this request came to: set
 * per request by on_web_page, read by the page handlers it calls. The names
 * change while the daemon runs (a name adopted from central or dropped), so
 * they are published as an immutable copy, swapped atomically; a replaced copy
 * is kept until exit, so a request reading it never reads freed memory. */
static const char *g_pk_names;
static __thread char g_req_rp[256], g_req_origin[300], g_req_host[260];
void oc_netloop_set_passkey_names(const char *names) {
    const char *copy = names && *names ? strdup(names) : NULL;
    if (names && *names && !copy) return;   /* out of memory: the names stay as they were */
    __atomic_store_n(&g_pk_names, copy, __ATOMIC_RELEASE);
}

/* Whether `req` came to one of the passkey names: its Host's name, and the
 * origin a browser there names (https, and the port unless 443). */
static int passkey_rp(const oc_http_req *req, char rp[256], char origin[300]) {
    rp[0] = origin[0] = '\0';
    const char *names = __atomic_load_n(&g_pk_names, __ATOMIC_ACQUIRE);
    if (!req->host || !req->host_len || req->host_len >= 255 || !names) return 0;
    char host[256];
    memcpy(host, req->host, req->host_len); host[req->host_len] = '\0';
    for (char *h = host; *h; h++) if (*h >= 'A' && *h <= 'Z') *h = (char)(*h - 'A' + 'a');
    char name[256];
    snprintf(name, sizeof name, "%s", host);
    char *colon = strrchr(name, ':');
    if (colon && !strchr(name, ']')) *colon = '\0';
    const char *p = names;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && n == strlen(name) && strncasecmp(p, name, n) == 0) {
            snprintf(rp, 256, "%s", name);
            int port443 = !colon || strcmp(colon + 1, "443") == 0;
            snprintf(origin, 300, "https://%s", port443 ? name : host);
            return 1;
        }
        p = e ? e + 1 : p + n;
    }
    return 0;
}
static int on_security_page(conn *c, int post, const char *q, oc_dbwriter *dbw); /* fwd */
static int pk_challenge(char out[48]);                                         /* fwd */
static int on_reset_page(conn *c, int post, const char *q, oc_dbwriter *dbw);    /* fwd */

static int on_web_page(conn *c, const oc_http_req *req, oc_dbwriter *dbw) {
    const char *qm = memchr(req->path, '?', req->path_len);
    size_t plen = qm ? (size_t)(qm - req->path) : req->path_len;
    oc_page_kind kind;
    if (plen == 7 && memcmp(req->path, "/signin", 7) == 0) kind = OC_PAGE_SIGNIN;
    else if (plen == 7 && memcmp(req->path, "/signup", 7) == 0) kind = OC_PAGE_SIGNUP;
    else if (plen == 17 && memcmp(req->path, "/account/password", 17) == 0) kind = OC_PAGE_PASSWORD;
    else if (plen == 7 && memcmp(req->path, "/device", 7) == 0) kind = OC_PAGE_DEVICE;
    else if (plen == 14 && memcmp(req->path, "/signin/verify", 14) == 0) kind = OC_PAGE_STEP;
    else if (plen == 17 && memcmp(req->path, "/account/security", 17) == 0) kind = OC_PAGE_SECURITY;
    else if (plen == 14 && memcmp(req->path, "/account/reset", 14) == 0) kind = OC_PAGE_RESET;
    else if ((plen == 12 && memcmp(req->path, "/webauthn.js", 12) == 0) ||
             (plen == 9 && memcmp(req->path, "/codes.js", 9) == 0) ||
             (plen == 10 && memcmp(req->path, "/showpw.js", 10) == 0)) {
        /* A page's script: static, the passkey's, the recovery codes' copy
         * button (AUTH.md §8.6) or the show-password toggle. */
        size_t jl;
        const char *js = plen == 9 ? oc_codes_js(&jl) : plen == 10 ? oc_showpw_js(&jl) : oc_webauthn_js(&jl);
        char hdr[512];
        size_t hn = oc_http_head_ex(hdr, sizeof hdr, 200, "text/javascript; charset=utf-8", jl,
                                    "X-Content-Type-Options: nosniff\r\nCache-Control: no-cache\r\n");
        if (hn) { out_append(c, (const uint8_t *)hdr, hn); out_append(c, (const uint8_t *)js, jl); }
        return -1;
    }
    else { http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    size_t len;
    if (!oc_dbwriter_local_browser(dbw)) {
        const char *b = oc_page_unavailable(&len);
        web_reply(c, 404, b, len, NULL, NULL);
        return -1;
    }
    int post = req->method_len == 4 && memcmp(req->method, "POST", 4) == 0;
    passkey_rp(req, g_req_rp, g_req_origin);
    /* The request's Host, for the reset page's redirect check (webapp.h). */
    g_req_host[0] = '\0';
    if (req->host && req->host_len && req->host_len < sizeof g_req_host) {
        memcpy(g_req_host, req->host, req->host_len); g_req_host[req->host_len] = '\0';
    }

    /* The fields: the query's for a GET, the form's for a POST. */
    char q[WEB_MAX_BODY + 1];
    if (post) {
        if (!req->is_form || req->body_len > WEB_MAX_BODY || !same_origin(req)) {
            http_reply(c, 403, "text/plain", "forbidden\n", 10);
            return -1;
        }
        memcpy(q, req->body, req->body_len);
        q[req->body_len] = '\0';
    } else {
        size_t ql = qm ? req->path_len - plen - 1 : 0;
        if (ql > WEB_MAX_BODY) { http_reply(c, 400, "text/plain", "bad request\n", 12); return -1; }
        memcpy(q, qm ? qm + 1 : "", ql);
        q[ql] = '\0';
    }
    int sub = -2;
    if (kind == OC_PAGE_DEVICE) sub = on_device_page(c, post, q, dbw);
    else if (kind == OC_PAGE_STEP) sub = on_step_page(c, q, dbw);
    else if (kind == OC_PAGE_SECURITY) sub = on_security_page(c, post, q, dbw);
    else if (kind == OC_PAGE_RESET) sub = on_reset_page(c, post, q, dbw);
    if (sub != -2) {
        /* A page waiting on the writer remembers the trusted name it was reached
         * at, unless its ticket already said (a step's). */
        if (sub == 0 && c->web && !c->web->rp[0]) {
            snprintf(c->web->rp, sizeof c->web->rp, "%s", g_req_rp);
            snprintf(c->web->origin, sizeof c->web->origin, "%s", g_req_origin);
        }
        return sub;
    }
    web_req *w = calloc(1, sizeof *w);
    if (!w) { http_reply(c, 500, "text/plain", "error\n", 6); return -1; }
    w->kind = kind;
    char pass[512] = "", confirm[512] = "", current[512] = "";
    int bad = field_get(q, "redirect_uri", w->redirect_uri, sizeof w->redirect_uri) ||
              field_get(q, "nonce", w->nonce, sizeof w->nonce) ||
              field_get(q, "username", w->username, sizeof w->username) ||
              field_get(q, "invite", w->invite, sizeof w->invite) ||
              field_get(q, "password", pass, sizeof pass) ||
              field_get(q, "confirm", confirm, sizeof confirm) ||
              field_get(q, "current", current, sizeof current) ||
              field_get(q, "name", w->name, sizeof w->name);
    char set[4] = "";
    if (!post && kind == OC_PAGE_SIGNIN && field_get(q, "set", set, sizeof set) == 0 && strcmp(set, "1") == 0)
        w->done = 1;   /* just back from setting a new password */
    /* A sign-in or sign-up sends its token to the client that asked, over
     * loopback, bound to its challenge -- anything else is not our link. */
    char page_host[260] = "";
    if (req->host && req->host_len && req->host_len < sizeof page_host) {
        memcpy(page_host, req->host, req->host_len); page_host[req->host_len] = '\0';
    }
    if (!bad && kind != OC_PAGE_PASSWORD &&
        (!(is_loopback_redirect(w->redirect_uri, strlen(w->redirect_uri)) ||
           oc_webapp_is_redirect(w->redirect_uri, strlen(w->redirect_uri), page_host)) ||
         !is_challenge(w->nonce, strlen(w->nonce)))) bad = 1;
    if (bad) {
        const char *b = oc_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        oc_e2e_wipe(pass, sizeof pass); oc_e2e_wipe(confirm, sizeof confirm); oc_e2e_wipe(current, sizeof current);
        free(w);
        return -1;
    }
    /* A sign-in link carrying an invitation opens the sign-up form. */
    if (!post && kind == OC_PAGE_SIGNIN && w->invite[0]) kind = w->kind = OC_PAGE_SIGNUP;
    /* A demo's own invite opens its one-field sign-up (AUTH.md §8.12). */
    if (kind == OC_PAGE_SIGNUP && oc_config_get()->mode == OC_MODE_DEMO && is_compact_jws(w->invite)) {
        w->demo = 1;
        demo_page_facts(dbw, w->terms, sizeof w->terms, &w->left_min);
    }
    const char *wsname = oc_config_get()->workspace_name;
    oc_page pg = { .kind = kind, .redirect_uri = w->redirect_uri, .nonce = w->nonce,
                   .username = w->username, .invite = w->invite, .done = w->done,
                   .workspace = wsname, .demo = w->demo, .name = w->name, .terms_url = w->terms,
                   .demo_left_min = w->left_min };
    if (!post) { web_page(c, 200, &pg); free(w); return -1; }

    int rc = -1;
    oc_job *j = NULL;
    char norm[OC_PW_NORM_MAX];
    if ((kind == OC_PAGE_SIGNUP && !w->demo) || kind == OC_PAGE_PASSWORD) {
        const char *np = pass;
        if (strcmp(np, confirm) != 0) { pg.err = OC_PERR_PW_MISMATCH; goto show; }
        if (!np[0]) { pg.err = OC_PERR_PW_EMPTY; goto show; }
        /* What a new password must be (pwpolicy.h); what is hashed is its
         * normalized form. */
        oc_pw_verdict pv = oc_pw_check(np, w->username, wsname, norm, sizeof norm);
        if (pv != OC_PW_OK) { pg.err = oc_page_err_pw(pv); goto show; }
        if (strlen(norm) >= sizeof pass) { pg.err = OC_PERR_PW_LONG; goto show; }
        memcpy(pass, norm, strlen(norm) + 1);
    }
    /* A password presented to sign in is normalized the same way; one that
     * cannot be simply fails to match. */
    if (kind == OC_PAGE_SIGNIN && oc_pw_normalize(pass, norm, sizeof norm) == 0 && strlen(norm) < sizeof pass)
        memcpy(pass, norm, strlen(norm) + 1);
    if (kind == OC_PAGE_PASSWORD && oc_pw_normalize(current, norm, sizeof norm) == 0 && strlen(norm) < sizeof current)
        memcpy(current, norm, strlen(norm) + 1);
    oc_e2e_wipe(norm, sizeof norm);
    if (kind == OC_PAGE_SIGNUP) {
        uint8_t raw[OC_INVITE_TOKEN_LEN];
        /* A demo workspace also takes central's signed invite
         * (AUTH.md §8.12): three base64url segments, which the writer checks. */
        int demo = 0;
        if (hex_decode(w->invite, strlen(w->invite), raw, sizeof raw) != (int)sizeof raw) {
            demo = oc_config_get()->mode == OC_MODE_DEMO && is_compact_jws(w->invite);
            if (!demo) { pg.err = OC_PERR_INVITE_INVALID; goto show; }
        }
        if (w->demo) {
            /* The visitor gives a name and nothing else: the username is made
             * from it, and the password is a secret nobody is shown, so the
             * account is signed into once, here, and never by a password. */
            oc_page_err ne = demo_name_check(w->name);
            if (ne != OC_PERR_NONE) { pg.err = ne; goto show; }
            uint8_t secret[32];
            if (demo_username(w->name, w->username, sizeof w->username) != 0 ||
                oc_rand_bytes(secret, sizeof secret) != 0) goto fail;
            oc_base64url_encode(secret, sizeof secret, pass);
            oc_e2e_wipe(secret, sizeof secret);
        }
        j = oc_job_new(OC_JOB_REDEEM, c->conn_id);
        if (!j || oc_job_set_register(j, w->username, pass, 0, 0) != 0 ||
            (w->demo && oc_job_set_display(j, w->name) != 0) ||
            (demo ? oc_job_set_token(j, w->invite, strlen(w->invite)) : oc_job_set_token(j, raw, sizeof raw)) != 0)
            goto fail;
        j->demo_invite = (uint8_t)demo;
        j->web = OC_WEB_SIGNUP;
    } else {
        const char *pw = kind == OC_PAGE_PASSWORD ? current : pass;
        uint8_t cbuf[1200]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
        if (oc_encode_local_credential(&cw, oc_slice_str(w->username), oc_slice_str(pw)) != OC_OK) {
            pg.err = OC_PERR_CRED_TOO_LONG; goto show;
        }
        j = oc_job_new(OC_JOB_AUTH, c->conn_id);
        if (!j || oc_job_set_token(j, cbuf, cw.len) != 0) { oc_e2e_wipe(cbuf, sizeof cbuf); goto fail; }
        oc_e2e_wipe(cbuf, sizeof cbuf);
        j->method = OC_AUTH_LOCAL;
        j->web = kind == OC_PAGE_PASSWORD ? OC_WEB_PASSWORD : OC_WEB_SIGNIN;
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", g_req_rp);   /* its passkeys, if any here */
        if (kind == OC_PAGE_PASSWORD && !(j->pf_new_pw = strdup(pass))) goto fail;
    }
    memcpy(j->source, c->source, sizeof j->source);
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", w->nonce);
    oc_dbwriter_submit(dbw, j);
    j = NULL;
    snprintf(w->rp, sizeof w->rp, "%s", g_req_rp);
    snprintf(w->origin, sizeof w->origin, "%s", g_req_origin);
    c->web = w; w = NULL;
    c->http_pending = 1;
    rc = 0;
    goto out;
show:
    web_page(c, 200, &pg);
    goto out;
fail:
    if (j) oc_job_free(j);
    http_reply(c, 500, "text/plain", "error\n", 6);
out:
    oc_e2e_wipe(pass, sizeof pass); oc_e2e_wipe(confirm, sizeof confirm); oc_e2e_wipe(current, sizeof current);
    free(w);
    return rc;
}

/* The /device page (AUTH.md §8.11). Without a code, a form asks for one; with
 * one, who is asking and from where, and the credentials to approve with -- or
 * a refusal. A lookup of a code that is not pending counts against the source,
 * so the codes cannot be walked. Returns 0 to keep, -1 to close. */
static int on_device_page(conn *c, int post, const char *q, oc_dbwriter *dbw) {
    char typed[64] = "", user[128] = "", pass[512] = "", action[16] = "";
    oc_page pg = { .kind = OC_PAGE_DEVICE, .redirect_uri = "", .nonce = "", .username = user,
                   .invite = "", .user_code = "" };
    if (field_get(q, "code", typed, sizeof typed) || field_get(q, "username", user, sizeof user) ||
        field_get(q, "password", pass, sizeof pass) || field_get(q, "action", action, sizeof action)) {
        size_t len; const char *b = oc_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        return -1;
    }
    int rc = -1;
    if (!typed[0]) { web_page(c, 200, &pg); goto out; }
    char key[OC_SRC_LEN];
    oc_source_key(c->source, key, sizeof key);
    uint64_t now = now_ms();
    if (g_device_rl && oc_ratelimit_blocked(g_device_rl, key, now)) {
        pg.err = OC_PERR_DEVICE_LIMITED;
        web_page(c, 429, &pg);
        goto out;
    }
    oc_dev_info info;
    if (!g_devcodes || !oc_devcodes_find(g_devcodes, typed, now, &info)) {
        if (g_device_rl) oc_ratelimit_record(g_device_rl, key, now);
        pg.err = OC_PERR_DEVICE_UNKNOWN;
        web_page(c, 200, &pg);
        goto out;
    }
    pg.user_code = info.user_code;
    pg.from = info.addr;
    pg.minutes_ago = (unsigned)((now - info.created_ms) / 60000u);
    if (!post) { web_page(c, 200, &pg); goto out; }
    if (strcmp(action, "deny") == 0) {
        oc_devcodes_deny(g_devcodes, info.user_code, now);
        pg.denied = 1;
        web_page(c, 200, &pg);
        goto out;
    }
    /* Approve: the sign-in the other pages make (AUTH.md §8.10), its token bound
     * to the terminal's challenge rather than a callback's. */
    uint8_t cbuf[1200]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
    {   /* normalized as every sign-in is (pwpolicy.h) */
        char norm[OC_PW_NORM_MAX];
        if (oc_pw_normalize(pass, norm, sizeof norm) == 0 && strlen(norm) < sizeof pass) memcpy(pass, norm, strlen(norm) + 1);
        oc_e2e_wipe(norm, sizeof norm);
    }
    if (oc_encode_local_credential(&cw, oc_slice_str(user), oc_slice_str(pass)) != OC_OK) {
        pg.err = OC_PERR_CRED_TOO_LONG;
        web_page(c, 200, &pg);
        goto out;
    }
    web_req *w = calloc(1, sizeof *w);
    oc_job *j = w ? oc_job_new(OC_JOB_AUTH, c->conn_id) : NULL;
    if (!j || oc_job_set_token(j, cbuf, cw.len) != 0) {
        oc_e2e_wipe(cbuf, sizeof cbuf);
        if (j) oc_job_free(j);
        free(w);
        http_reply(c, 500, "text/plain", "error\n", 6);
        goto out;
    }
    oc_e2e_wipe(cbuf, sizeof cbuf);
    j->method = OC_AUTH_LOCAL;
    j->web = OC_WEB_SIGNIN;
    snprintf(j->wa_rp, sizeof j->wa_rp, "%s", g_req_rp);
    memcpy(j->source, c->source, sizeof j->source);
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", info.challenge);
    w->kind = OC_PAGE_DEVICE;
    snprintf(w->nonce, sizeof w->nonce, "%s", info.challenge);   /* a second step binds to it */
    snprintf(w->username, sizeof w->username, "%s", user);
    snprintf(w->user_code, sizeof w->user_code, "%s", info.user_code);
    oc_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
out:
    oc_e2e_wipe(pass, sizeof pass);
    return rc;
}

/* The code for a second step (AUTH.md §8.6), against the ticket its password
 * page earned: the writer checks it and finishes what that page began. An
 * unknown or spent ticket is a link that is no longer good. Returns 0 to keep,
 * -1 to close. */
static int on_step_page(conn *c, const char *q, oc_dbwriter *dbw) {
    char ticket[OC_STEP_TICKET_LEN + 8] = "", code[64] = "";
    static __thread char cred[400], cd[2800], ad[1400], sig[800];
    oc_step_ticket t;
    size_t len;
    if (field_get(q, "ticket", ticket, sizeof ticket) || field_get(q, "code", code, sizeof code) ||
        field_get(q, "pk_cred", cred, sizeof cred) || field_get(q, "pk_cd", cd, sizeof cd) ||
        field_get(q, "pk_ad", ad, sizeof ad) || field_get(q, "pk_sig", sig, sizeof sig) ||
        !g_websteps || !oc_websteps_get(g_websteps, ticket, now_ms(), &t)) {
        const char *b = oc_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        return -1;
    }
    web_req *w = calloc(1, sizeof *w);
    oc_job *j = w ? oc_job_new(OC_JOB_AUTH_STEP, c->conn_id) : NULL;
    if (!j || oc_job_set_token(j, code, strlen(code)) != 0) {
        if (j) oc_job_free(j);
        free(w);
        oc_e2e_wipe(&t, sizeof t);
        http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    j->user_id = t.uid;
    j->auth_version = t.version;
    j->web = t.page == OC_PAGE_PASSWORD ? OC_WEB_PASSWORD : OC_WEB_SIGNIN;
    if (cd[0] && t.challenge[0]) {
        /* A passkey's answer, checked against the ceremony the ticket holds. */
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", t.rp);
        snprintf(j->wa_origin, sizeof j->wa_origin, "%s", t.origin);
        snprintf(j->wa_challenge, sizeof j->wa_challenge, "%s", t.challenge);
        if (!(j->wa_cred = strdup(cred)) || !(j->wa_cd = strdup(cd)) || !(j->wa_ad = strdup(ad)) ||
            !(j->wa_sig = strdup(sig))) {
            oc_job_free(j); free(w); oc_e2e_wipe(&t, sizeof t);
            http_reply(c, 500, "text/plain", "error\n", 6);
            return -1;
        }
    }
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", t.nonce);
    if (t.pw) {
        j->pw_derived = 1;
        j->pw_mem = t.pw_mem;
        memcpy(j->pw_salt, t.pw_salt, sizeof j->pw_salt);
        memcpy(j->pw_hash, t.pw_hash, sizeof j->pw_hash);
    }
    memcpy(j->source, c->source, sizeof j->source);
    w->kind = (oc_page_kind)t.page;
    snprintf(w->redirect_uri, sizeof w->redirect_uri, "%s", t.redirect_uri);
    snprintf(w->nonce, sizeof w->nonce, "%s", t.nonce);
    snprintf(w->user_code, sizeof w->user_code, "%s", t.user_code);
    snprintf(w->rp, sizeof w->rp, "%s", t.rp);
    snprintf(w->origin, sizeof w->origin, "%s", t.origin);
    memcpy(w->step, ticket, OC_STEP_TICKET_LEN);   /* found, so exactly this long */
    w->step[OC_STEP_TICKET_LEN] = '\0';
    oc_e2e_wipe(&t, sizeof t);
    oc_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    return 0;
}

/* The second step's own page (AUTH.md §8.6): a password first, as on every
 * page; then, against the ticket that earned, the first code of a new secret
 * or a code to turn it off. Closed when the workspace asks for no second step.
 * Returns 0 to keep, -1 to close. */
static int on_security_page(conn *c, int post, const char *q, oc_dbwriter *dbw) {
    char user[128] = "", pass[512] = "", ticket[OC_STEP_TICKET_LEN + 8] = "", code[64] = "", action[16] = "";
    static __thread char pk_cd[2800], pk_att[5600];
    oc_page pg = { .kind = OC_PAGE_SECURITY, .redirect_uri = "", .nonce = "", .username = user,
                   .invite = "", .user_code = "", .sec = OC_SEC_SIGNIN };
    size_t len;
    int rc = -1;
    if (oc_dbwriter_local_mfa(dbw) == OC_MFA_OFF) {
        const char *b = oc_page_unavailable(&len);
        web_reply(c, 404, b, len, NULL, NULL);
        return -1;
    }
    if (field_get(q, "username", user, sizeof user) || field_get(q, "password", pass, sizeof pass) ||
        field_get(q, "ticket", ticket, sizeof ticket) || field_get(q, "code", code, sizeof code) ||
        field_get(q, "action", action, sizeof action) || field_get(q, "pk_cd", pk_cd, sizeof pk_cd) ||
        field_get(q, "pk_att", pk_att, sizeof pk_att)) {
        const char *b = oc_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        goto out;
    }
    if (!post) { web_page(c, 200, &pg); goto out; }
    web_req *w = calloc(1, sizeof *w);
    oc_job *j = NULL;
    if (!w) goto fail;
    w->kind = OC_PAGE_SECURITY;
    snprintf(w->username, sizeof w->username, "%s", user);
    int add = strcmp(action, "passkey_add") == 0;
    if (strcmp(action, "confirm") == 0 || strcmp(action, "remove") == 0 || strcmp(action, "passkey") == 0 || add) {
        oc_step_ticket t;
        /* Adding a passkey needs the ticket a code earned, and a ceremony. */
        if (!g_websteps || !oc_websteps_get(g_websteps, ticket, now_ms(), &t) || t.page != OC_PAGE_SECURITY ||
            (add && (t.stage != 1 || !t.challenge[0] || !pk_cd[0] || !pk_att[0])) ||
            (strcmp(action, "passkey") == 0 && !t.rp[0])) {
            free(w);
            const char *b = oc_page_invalid(&len);
            web_reply(c, 400, b, len, NULL, NULL);
            goto out;
        }
        j = oc_job_new(OC_JOB_SECURITY, c->conn_id);
        if (!j || oc_job_set_token(j, code, strlen(code)) != 0) goto fail;
        j->user_id = t.uid;
        j->auth_version = t.version;
        j->scope = action[0] == 'c' ? OC_SEC_CONFIRM_TOTP : action[0] == 'r' ? OC_SEC_TURN_OFF :
                   add ? OC_SEC_PASSKEY_ADD : OC_SEC_PASSKEY_ASK;
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", t.rp);
        if (add) {
            snprintf(j->wa_origin, sizeof j->wa_origin, "%s", t.origin);
            snprintf(j->wa_challenge, sizeof j->wa_challenge, "%s", t.challenge);
            if (!(j->wa_cd = strdup(pk_cd)) || !(j->wa_att = strdup(pk_att))) goto fail;
        }
        memcpy(w->step, ticket, OC_STEP_TICKET_LEN);
        w->step[OC_STEP_TICKET_LEN] = '\0';
        w->redirect_uri[0] = add ? 'a' : action[0];   /* which screen a wrong code returns to */
        snprintf(w->rp, sizeof w->rp, "%s", t.rp);
        snprintf(w->origin, sizeof w->origin, "%s", t.origin);
        snprintf(w->username, sizeof w->username, "%s", t.user);
        oc_e2e_wipe(&t, sizeof t);
    } else {
        uint8_t cbuf[1200]; oc_wbuf cw; oc_wbuf_init(&cw, cbuf, sizeof cbuf);
        if (oc_encode_local_credential(&cw, oc_slice_str(user), oc_slice_str(pass)) != OC_OK) {
            free(w);
            pg.err = OC_PERR_CRED_TOO_LONG;
            web_page(c, 200, &pg);
            goto out;
        }
        j = oc_job_new(OC_JOB_AUTH, c->conn_id);
        if (!j || oc_job_set_token(j, cbuf, cw.len) != 0) { oc_e2e_wipe(cbuf, sizeof cbuf); goto fail; }
        oc_e2e_wipe(cbuf, sizeof cbuf);
        j->method = OC_AUTH_LOCAL;
        j->web = OC_WEB_SECURITY;
    }
    memcpy(j->source, c->source, sizeof j->source);
    oc_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
    goto out;
fail:
    if (j) oc_job_free(j);
    free(w);
    http_reply(c, 500, "text/plain", "error\n", 6);
out:
    oc_e2e_wipe(pass, sizeof pass);
    return rc;
}

/* The reset page (AUTH.md §2): the link's token, and a new password twice.
 * Returns 0 to keep, -1 to close. */
static int on_reset_page(conn *c, int post, const char *q, oc_dbwriter *dbw) {
    char t[80] = "", pass[512] = "", confirm[512] = "", redirect[512] = "", nonce[48] = "";
    oc_page pg = { .kind = OC_PAGE_RESET, .redirect_uri = redirect, .nonce = nonce, .username = "",
                   .invite = "", .user_code = "", .reset = t };
    size_t len;
    int rc = -1;
    /* Opened by the member's own client, the page carries that client's sign-in
     * and goes on to it once the password is set; opened from a link, it does
     * not. Either way, a redirect must be a sign-in's. */
    if (field_get(q, "t", t, sizeof t) || field_get(q, "password", pass, sizeof pass) ||
        field_get(q, "confirm", confirm, sizeof confirm) || strlen(t) != 64 ||
        field_get(q, "redirect_uri", redirect, sizeof redirect) || field_get(q, "nonce", nonce, sizeof nonce) ||
        ((redirect[0] || nonce[0]) && (!(is_loopback_redirect(redirect, strlen(redirect)) ||
                                         oc_webapp_is_redirect(redirect, strlen(redirect), g_req_host)) ||
                                       !is_challenge(nonce, strlen(nonce))))) {
        const char *b = oc_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        goto out;
    }
    if (!post) { web_page(c, 200, &pg); goto out; }
    if (strcmp(pass, confirm) != 0) { pg.err = OC_PERR_PW_MISMATCH; web_page(c, 200, &pg); goto out; }
    if (!pass[0]) { pg.err = OC_PERR_PW_EMPTY; web_page(c, 200, &pg); goto out; }
    {
        char norm[OC_PW_NORM_MAX];
        oc_pw_verdict pv = oc_pw_check(pass, NULL, oc_config_get()->workspace_name, norm, sizeof norm);
        int ok = pv == OC_PW_OK && strlen(norm) < sizeof pass;
        if (ok) memcpy(pass, norm, strlen(norm) + 1);
        oc_e2e_wipe(norm, sizeof norm);
        if (!ok) { pg.err = pv != OC_PW_OK ? oc_page_err_pw(pv) : OC_PERR_PW_LONG; web_page(c, 200, &pg); goto out; }
    }
    web_req *w = calloc(1, sizeof *w);
    oc_job *j = w ? oc_job_new(OC_JOB_RESET_REDEEM, c->conn_id) : NULL;
    if (!j || oc_job_set_token(j, t, strlen(t)) != 0 || !(j->pf_new_pw = strdup(pass))) {
        if (j) oc_job_free(j);
        free(w);
        http_reply(c, 500, "text/plain", "error\n", 6);
        goto out;
    }
    memcpy(j->source, c->source, sizeof j->source);
    w->kind = OC_PAGE_RESET;
    snprintf(w->invite, sizeof w->invite, "%s", t);   /* the token, for the form again */
    snprintf(w->redirect_uri, sizeof w->redirect_uri, "%s", redirect);
    snprintf(w->nonce, sizeof w->nonce, "%s", nonce);
    oc_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
out:
    oc_e2e_wipe(pass, sizeof pass); oc_e2e_wipe(confirm, sizeof confirm);
    return rc;
}

/* The second step's page, answered (AUTH.md §8.6). */
static void security_result(conn *c, web_req *w, const oc_dbres *r) {
    oc_page pg = { .kind = OC_PAGE_SECURITY, .redirect_uri = "", .nonce = "", .username = w->username,
                   .invite = "", .user_code = "", .ticket = w->step };
    if (r->type == OC_RES_WEB_SECURITY) {
        /* Past the password: a ticket for the code that comes next. */
        oc_step_ticket t;
        memset(&t, 0, sizeof t);
        t.page = OC_PAGE_SECURITY;
        t.uid = r->user_id;
        t.version = r->step_version;
        snprintf(t.rp, sizeof t.rp, "%s", w->rp);           /* passkeys only on a trusted name */
        snprintf(t.origin, sizeof t.origin, "%s", w->origin);
        snprintf(t.user, sizeof t.user, "%s", w->username);
        char key[OC_SRC_LEN];
        oc_source_key(c->source, key, sizeof key);
        int put = g_websteps ? oc_websteps_put(g_websteps, key, &t, now_ms(), w->step) : -1;
        if (put != 0) {
            pg.err = OC_PERR_STEPS_BUSY;
            web_page(c, 429, &pg);
            return;
        }
        char uri[400] = "";
        if (r->step_pw) { pg.sec = OC_SEC_ON; pg.pk_rp = w->rp; }
        else {
            /* otpauth's label is "issuer:account"; the name is the username, whose
             * characters a URI path takes as they are but for these. */
            char esc_user[256] = "";
            size_t o = 0;
            for (const char *u = w->username; *u && o + 4 < sizeof esc_user; u++) {
                unsigned char ch = (unsigned char)*u;
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                    ch == '-' || ch == '.' || ch == '_') esc_user[o++] = (char)ch;
                else o += (size_t)snprintf(esc_user + o, 4, "%%%02X", ch);
            }
            esc_user[o] = '\0';
            snprintf(uri, sizeof uri, "otpauth://totp/OpenChime:%s?secret=%.*s&issuer=OpenChime",
                     esc_user, (int)r->body_len, r->body ? (const char *)r->body : "");
            pg.sec = OC_SEC_SETUP;
            pg.secret = r->body ? (const char *)r->body : "";
            pg.otpauth = uri;
        }
        web_page(c, 200, &pg);
        oc_e2e_wipe(uri, sizeof uri);
        return;
    }
    if (r->type == OC_RES_WEB_OK && r->step_pw == OC_SEC_PASSKEY_ASK) {
        /* The code was right: a new ticket, allowed to add a passkey, and the
         * ceremony for it. The person's handle is their id; it names nobody. */
        oc_step_ticket t, old;
        int had = g_websteps && oc_websteps_get(g_websteps, w->step, now_ms(), &old);
        if (g_websteps) oc_websteps_drop(g_websteps, w->step);
        memset(&t, 0, sizeof t);
        if (had) t = old;
        t.stage = 1;
        char key[OC_SRC_LEN], handle[24];
        oc_source_key(c->source, key, sizeof key);
        uint8_t hb[8];
        for (int i = 0; i < 8; i++) hb[i] = (uint8_t)(r->user_id >> (56 - 8 * i));
        oc_base64url_encode(hb, sizeof hb, handle);
        if (r->pk_creds && strlen(r->pk_creds) < sizeof t.creds) snprintf(t.creds, sizeof t.creds, "%s", r->pk_creds);
        if (!had || pk_challenge(t.challenge) != 0 || oc_websteps_put(g_websteps, key, &t, now_ms(), w->step) != 0) {
            size_t len; const char *b = oc_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL);
            oc_e2e_wipe(&t, sizeof t); oc_e2e_wipe(&old, sizeof old);
            return;
        }
        pg.sec = OC_SEC_PASSKEY;
        pg.ticket = w->step;
        pg.pk_mode = 2;
        pg.pk_challenge = t.challenge;
        pg.pk_rp = t.rp;
        pg.pk_creds = t.creds;
        pg.pk_user = handle;
        pg.pk_name = t.user[0] ? t.user : "OpenChime";
        web_page(c, 200, &pg);
        oc_e2e_wipe(&t, sizeof t); oc_e2e_wipe(&old, sizeof old);
        return;
    }
    if (r->type == OC_RES_WEB_OK) {
        if (g_websteps) oc_websteps_drop(g_websteps, w->step);
        if (r->step_pw == OC_SEC_PASSKEY_ADD) { pg.sec = OC_SEC_PASSKEY_DONE; web_page(c, 200, &pg); return; }
        pg.sec = r->body && r->body_len ? OC_SEC_CODES : OC_SEC_OFF;
        pg.codes = r->body ? (const char *)r->body : "";
        web_page(c, 200, &pg);
        return;
    }
    if (!w->step[0]) {
        /* The password, refused. */
        int status = r->err_code == OC_ERR_AUTH_RATE_LIMITED ? 429 : r->err_code == OC_ERR_INTERNAL ? 500 : 200;
        pg.err = status == 429 ? OC_PERR_RATE_LIMITED :
                     status == 500 ? OC_PERR_INTERNAL :
                                     OC_PERR_BAD_CREDENTIALS;
        web_page(c, status, &pg);
        return;
    }
    int status = 200, left = 1;
    pg.err = OC_PERR_CODE_WRONG;
    if (r->err_code == OC_ERR_AUTH_RATE_LIMITED) { status = 429; pg.err = OC_PERR_CODE_LIMITED; }
    else if (r->err_code == OC_ERR_INTERNAL) { status = 500; pg.err = OC_PERR_INTERNAL; }
    else left = g_websteps ? oc_websteps_fail(g_websteps, w->step, now_ms()) : 0;
    if (left <= 0) { size_t len; const char *b = oc_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL); return; }
    if (w->redirect_uri[0] == 'a') {
        /* The passkey was not taken: the ticket is spent; start again from the code. */
        if (g_websteps) oc_websteps_drop(g_websteps, w->step);
        size_t len; const char *b = oc_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL);
        return;
    }
    pg.sec = w->redirect_uri[0] == 'c' ? OC_SEC_CONFIRM : OC_SEC_ON;
    if (pg.sec == OC_SEC_ON) pg.pk_rp = w->rp;
    web_page(c, status, &pg);
}

/* The step page for `w`'s ticket, posting back to `action`, saying why (`err`). */
static void step_page(conn *c, int status, const web_req *w, const char *action, oc_page_err err) {
    oc_page pg = { .kind = OC_PAGE_STEP, .redirect_uri = w->redirect_uri, .nonce = "", .username = "",
                   .invite = "", .err = err, .user_code = "", .ticket = w->step, .action = action };
    /* A passkey too, where the ticket was earned on a trusted name and the
     * account has one there (AUTH.md §8.6). */
    oc_step_ticket t;
    if (g_websteps && oc_websteps_get(g_websteps, w->step, now_ms(), &t) && t.challenge[0] && t.creds[0]) {
        pg.pk_mode = 1;
        pg.pk_challenge = t.challenge;
        pg.pk_rp = t.rp;
        pg.pk_creds = t.creds;
        web_page(c, status, &pg);
        oc_e2e_wipe(&t, sizeof t);
        return;
    }
    web_page(c, status, &pg);
}

/* A passkey ceremony's challenge: 32 random bytes, base64url. 0 or -1. */
static int pk_challenge(char out[48]) {
    uint8_t raw[32];
    char enc[48];
    if (oc_rand_bytes(raw, sizeof raw) != 0) return -1;
    size_t n = oc_base64url_encode(raw, sizeof raw, enc);
    if (n == 0 || n >= 48) return -1;
    memcpy(out, enc, n + 1);
    return 0;
}

/* A page's check came back: a sign-in or sign-up goes on to the client's
 * callback with its token; a password change says so; a refusal shows the form
 * again, saying why, and never which half of a credential was wrong. A right
 * password on an account with a second step shows the step page instead, and
 * the step's own answer comes back here too. */
static void web_result(int ep, conn **conns, const oc_dbres *r) {
    conn *c = find_by_id(conns, r->conn_id);
    if (!c || !c->web) return;
    web_req *w = c->web;
    if (w->kind == OC_PAGE_SECURITY) {
        security_result(c, w, r);
        flush_out(c);
        conn_close(ep, conns, c->fd);
        return;
    }
    oc_page pg = { .kind = w->kind, .redirect_uri = w->redirect_uri, .nonce = w->nonce,
                   .username = w->username, .invite = w->invite, .user_code = w->user_code,
                   .workspace = oc_config_get()->workspace_name, .demo = w->demo, .name = w->name,
                   .terms_url = w->terms, .demo_left_min = w->left_min };
    if (r->type == OC_RES_WEB_STEP2) {
        /* What the password proved, kept against a ticket for the step page --
         * which posts from the page it replaces, at that page's depth. */
        oc_step_ticket t;
        memset(&t, 0, sizeof t);
        t.page = w->kind;
        t.uid = r->user_id;
        t.version = r->step_version;
        snprintf(t.redirect_uri, sizeof t.redirect_uri, "%s", w->redirect_uri);
        snprintf(t.nonce, sizeof t.nonce, "%s", w->nonce);
        snprintf(t.user_code, sizeof t.user_code, "%s", w->user_code);
        if (r->step_pw) {
            t.pw = 1;
            t.pw_mem = r->step_mem;
            memcpy(t.pw_salt, r->step_salt, sizeof t.pw_salt);
            memcpy(t.pw_hash, r->step_hash, sizeof t.pw_hash);
        }
        /* Reached on a trusted name, with passkeys there: one may answer. */
        if (w->rp[0] && r->pk_creds && r->pk_creds[0] && strlen(r->pk_creds) < sizeof t.creds &&
            pk_challenge(t.challenge) == 0) {
            snprintf(t.rp, sizeof t.rp, "%s", w->rp);
            snprintf(t.origin, sizeof t.origin, "%s", w->origin);
            snprintf(t.creds, sizeof t.creds, "%s", r->pk_creds);
        }
        char key[OC_SRC_LEN];
        oc_source_key(c->source, key, sizeof key);
        int put = g_websteps ? oc_websteps_put(g_websteps, key, &t, now_ms(), w->step) : -1;
        oc_e2e_wipe(&t, sizeof t);
        if (put == 0) step_page(c, 200, w, w->kind == OC_PAGE_PASSWORD ? "../signin/verify" : "signin/verify", OC_PERR_NONE);
        else { pg.err = OC_PERR_STEPS_BUSY; web_page(c, 429, &pg); }
        flush_out(c);
        conn_close(ep, conns, c->fd);
        return;
    }
    if (w->step[0] && r->type == OC_RES_WEB_ERR) {
        /* A wrong code: the step again while its ticket has tries left. */
        oc_page_err msg = OC_PERR_CODE_WRONG;
        int status = 200, left = 1;
        if (r->err_code == OC_ERR_AUTH_RATE_LIMITED) { status = 429; msg = OC_PERR_CODE_LIMITED; }
        else if (r->err_code == OC_ERR_INTERNAL) { status = 500; msg = OC_PERR_INTERNAL; }
        else left = g_websteps ? oc_websteps_fail(g_websteps, w->step, now_ms()) : 0;
        if (left > 0) step_page(c, status, w, "verify", msg);
        else { size_t len; const char *b = oc_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL); }
        flush_out(c);
        conn_close(ep, conns, c->fd);
        return;
    }
    if (w->step[0] && g_websteps) oc_websteps_drop(g_websteps, w->step);   /* passed: spent */
    if (w->kind == OC_PAGE_RESET) {
        pg.reset = w->invite;
        if (r->type == OC_RES_WEB_OK && w->redirect_uri[0]) {
            /* On to the sign-in it carries, with the new password. */
            char loc[1200];
            size_t o = (size_t)snprintf(loc, sizeof loc, "../signin?redirect_uri=");
            int ok = pct_append(loc, sizeof loc, &o, w->redirect_uri, strlen(w->redirect_uri)) == 0 &&
                     o + 7 < sizeof loc;
            if (ok) {
                memcpy(loc + o, "&nonce=", 8); o += 7;
                ok = pct_append(loc, sizeof loc, &o, w->nonce, strlen(w->nonce)) == 0 && o + 6 < sizeof loc;
            }
            if (ok) {
                memcpy(loc + o, "&set=1", 7);
                web_reply(c, 303, "", 0, NULL, loc);
            } else {
                pg.done = 1;
                web_page(c, 200, &pg);
            }
            flush_out(c);
            conn_close(ep, conns, c->fd);
            return;
        }
        if (r->type == OC_RES_WEB_OK) pg.done = 1;
        else if (r->pw_verdict) pg.err = oc_page_err_pw(r->pw_verdict);   /* the form again, with its token */
        else pg.err = r->err_code == OC_ERR_AUTH_INVALID_TOKEN
                        ? OC_PERR_RESET_SPENT
                        : OC_PERR_INTERNAL;
        web_page(c, r->type == OC_RES_WEB_OK ? 200 : r->err_code == OC_ERR_INTERNAL ? 500 : 200, &pg);
        flush_out(c);
        conn_close(ep, conns, c->fd);
        return;
    }
    if (r->type == OC_RES_WEB_OK && w->kind == OC_PAGE_PASSWORD) {
        pg.done = 1;
        web_page(c, 200, &pg);
    } else if (r->type == OC_RES_WEB_OK && w->kind == OC_PAGE_DEVICE) {
        /* The terminal's next poll collects the token -- unless the request went
         * meanwhile (expired, or denied from another tab). */
        char tok[4096];
        snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, r->body ? (const char *)r->body : "");
        if (oc_devcodes_approve(g_devcodes, w->user_code, tok, now_ms()) == 0) pg.done = 1;
        else { pg.user_code = ""; pg.err = OC_PERR_DEVICE_EXPIRED; }
        oc_e2e_wipe(tok, sizeof tok);
        web_page(c, 200, &pg);
    } else if (r->type == OC_RES_WEB_OK && r->body && r->body_len) {
        char loc[2600];
        int n = snprintf(loc, sizeof loc, "%s%ctoken=%.*s", w->redirect_uri,
                         strchr(w->redirect_uri, '?') ? '&' : '?', (int)r->body_len, (const char *)r->body);
        if (n > 0 && (size_t)n < sizeof loc) web_reply(c, 303, "", 0, w->redirect_uri, loc);
        else http_reply(c, 500, "text/plain", "error\n", 6);
        oc_e2e_wipe(loc, sizeof loc);
    } else {
        int status = 200;
        oc_dev_info info;
        if (w->kind == OC_PAGE_DEVICE) {
            /* The form again, still saying who is asking -- if they still are. */
            if (g_devcodes && oc_devcodes_find(g_devcodes, w->user_code, now_ms(), &info)) {
                pg.from = info.addr;
                pg.minutes_ago = (unsigned)((now_ms() - info.created_ms) / 60000u);
            } else {
                pg.user_code = "";
            }
        }
        switch (r->err_code) {
        case OC_ERR_AUTH_RATE_LIMITED: status = 429; pg.err = OC_PERR_RATE_LIMITED; break;
        case OC_ERR_USER_LIMIT:        pg.err = OC_PERR_WORKSPACE_FULL; break;
        /* A demo visitor's name that is an owner's or an admin's (AUTH.md §8.12). */
        case OC_ERR_GROUP_HANDLE_TAKEN: pg.err = w->demo ? OC_PERR_NAME_RESERVED : OC_PERR_SIGNUP_REFUSED; break;
        case OC_ERR_SIGNUP_LIMITED:
            status = 429; pg.err = OC_PERR_SIGNUP_LIMITED; break;
        case OC_ERR_AUTH_SETUP_REQUIRED:
            pg.err = OC_PERR_STEP_REQUIRED;
            break;
        case OC_ERR_INTERNAL:          status = 500; pg.err = OC_PERR_INTERNAL; break;
        default:
            pg.err = w->kind == OC_PAGE_SIGNUP   ? OC_PERR_SIGNUP_REFUSED :
                         w->kind == OC_PAGE_PASSWORD ? OC_PERR_BAD_CURRENT :
                                                       OC_PERR_BAD_CREDENTIALS;
            break;
        }
        web_page(c, status, &pg);
    }
    flush_out(c);
    conn_close(ep, conns, c->fd);
}

/* Central's check of the address this workspace reported (AUTH.md §3.6): it
 * posts {"nonce": <base64url of 32 bytes>} and gets back the enrollment key's
 * signature over openchime-address-proof-v1|<aud>|<nonce>. Answered only once
 * the binding is active, and a few times a minute per caller. Returns -1: the
 * answer is queued and the connection closes. */
static int on_address_proof(conn *c, const oc_http_req *req) {
    const enroll_ident *e = __atomic_load_n(&g_enroll, __ATOMIC_ACQUIRE);
    if (!e) { http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    uint64_t now = now_ms();
    if (g_proof_rl && oc_ratelimit_blocked(g_proof_rl, c->source, now)) {
        http_reply(c, 429, "text/plain", "rate limited\n", 13);
        return -1;
    }
    if (g_proof_rl) oc_ratelimit_record(g_proof_rl, c->source, now);

    char nonce[OC_ADDRESS_NONCE_LEN + 2];
    oc_json d;
    int ok = req->body && req->body_len && oc_json_parse(&d, req->body, req->body_len) == 0;
    if (ok) {
        ok = d.n > 0 && d.t[0].type == JSMN_OBJECT &&
             oc_json_get_str(&d, 0, "nonce", nonce, sizeof nonce) == 0 &&
             oc_enroll_nonce_ok(nonce, strlen(nonce));
        oc_json_free(&d);
    }
    if (!ok) { http_reply(c, 400, "text/plain", "bad nonce\n", 10); return -1; }

    char sig[256];
    if (oc_enroll_sign_address_proof(e->privkey, e->audience, nonce, sig, sizeof sig) != 0) {
        http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    char body[320];
    int n = snprintf(body, sizeof body, "{\"signature\":\"%s\"}", sig);
    if (n <= 0 || (size_t)n >= sizeof body) { http_reply(c, 500, "text/plain", "error\n", 6); return -1; }
    http_reply(c, 200, "application/json", body, (size_t)n);
    return -1;
}

/* --- The MCP endpoint (docs/details/MCP.md, ARCH-120) ------------------------
 * POST /mcp, one JSON-RPC request and one JSON answer, as an agent holding a
 * token. The request is read and checked by daemon/mcp.c; here it is
 * authenticated (OC_JOB_TOKEN_LOOKUP, never cached), budgeted per token, sent
 * to the writer's readers or its send path as the agent, audited (one row per
 * tool call, OC_AUDIT_MCP) and answered. Each step's result comes back through
 * deliver_result_to, which hands it to mcp_result while the connection carries
 * an mcp_req. */

#define OC_MCP_TOKENS_MAX   1024u                     /* budgets kept; the least recently used goes */

typedef struct mcp_req {
    oc_mcp_call call;
    uint64_t    agent, token_id;  /* agent: the account acted as, an agent's or a person's */
    char        scopes[512];
    uint64_t    channel_id;
    char        channel[160];    /* "#name" or "@alice", as answered and audited */
    /* A person's access token (AUTH.md §8.13): acting as them, through `via`,
     * the client's name, which their posts and the audit rows carry. */
    int         person;
    char       *via;
    char        base[300];       /* "https://<host>": where the challenge points */
    oc_mcp_chan *chans;          /* the conversations the caller reads, once known */
    size_t      n_chans;
} mcp_req;

static void mcp_req_free(mcp_req *m) {
    if (!m) return;
    oc_mcp_call_free(&m->call);
    for (size_t i = 0; i < m->n_chans; i++) free(m->chans[i].name);
    free(m->chans);
    free(m->via);
    free(m);
}

/* A conversation as the MCP surface names it: "#name", or a DM's "@alice". */
static void mcp_label(const oc_mcp_chan *ch, char *out, size_t cap) {
    snprintf(out, cap, "%c%s", ch->is_dm ? '@' : '#', ch->name ? ch->name : "");
}

/* One token's budget: its bucket, and its posts' window (REQ-190). */
typedef struct { uint64_t token_id, used_ms; oc_mcp_bucket bucket; struct rate_win sends; } mcp_tok;
static __thread mcp_tok *g_mcp_toks;
static __thread size_t   g_mcp_ntoks;

static mcp_tok *mcp_tok_of(uint64_t token_id, uint64_t now) {
    if (!g_mcp_toks && !(g_mcp_toks = calloc(OC_MCP_TOKENS_MAX, sizeof *g_mcp_toks))) return NULL;
    size_t lru = 0;
    for (size_t i = 0; i < g_mcp_ntoks; i++) {
        if (g_mcp_toks[i].token_id == token_id) { g_mcp_toks[i].used_ms = now; return &g_mcp_toks[i]; }
        if (g_mcp_toks[i].used_ms < g_mcp_toks[lru].used_ms) lru = i;
    }
    mcp_tok *t = g_mcp_ntoks < OC_MCP_TOKENS_MAX ? &g_mcp_toks[g_mcp_ntoks++] : &g_mcp_toks[lru];
    memset(t, 0, sizeof *t);
    t->token_id = token_id;
    t->used_ms = now;
    return t;
}

static const char *mcp_version(void) {
    static char v[16];
    if (!v[0]) snprintf(v, sizeof v, "%u", (unsigned)OC_PROTOCOL_VERSION);
    return v;
}

/* Queue an answer of `b` (or `body`) with `status`, plus `extra` headers. */
static void mcp_reply(conn *c, int status, const oc_mcp_buf *b, const char *extra) {
    static const char OOM[] = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
    const char *body = b && b->p && !b->failed ? b->p : OOM;
    size_t len = b && b->p && !b->failed ? b->len : sizeof OOM - 1;
    if (!(b && b->p && !b->failed)) status = 500;
    char hdr[OC_HTTP_HEAD_MAX];
    size_t n = oc_http_head_ex(hdr, sizeof hdr, status, "application/json", len, extra ? extra : "");
    if (!n) return;
    out_append(c, (const uint8_t *)hdr, n);
    out_append(c, (const uint8_t *)body, len);
}

/* Answer a request whose result came back, and close its connection. */
static void mcp_finish(int ep, conn **conns, conn *c, int status, oc_mcp_buf *b, const char *extra) {
    mcp_reply(c, status, b, extra);
    oc_mcp_buf_free(b);
    flush_out(c);
    conn_close(ep, conns, c->fd);
}

/* A 401 that says where to get a token: the protected resource's metadata
 * (RFC 9728), for a client to find this workspace's authorization server. */
static void mcp_challenge(int ep, conn **conns, conn *c, const char *id, const char *base) {
    oc_mcp_buf b = { 0 };
    char hdr[400] = "WWW-Authenticate: Bearer\r\n";
    if (base && base[0])
        snprintf(hdr, sizeof hdr, "WWW-Authenticate: Bearer resource_metadata=\"%s" OC_OAUTH_RESOURCE_PATH "\"\r\n", base);
    oc_mcp_error(&b, id, -32001, "Unauthorized", NULL);
    if (ep < 0) { mcp_reply(c, 401, &b, hdr); oc_mcp_buf_free(&b); return; }
    mcp_finish(ep, conns, c, 401, &b, hdr);
}

/* One audit row: `family` OC_AUDIT_MCP for a tool call, OC_AUDIT_SECURITY for a
 * refused token. `detail` names ids and counts, never text, a query or a token;
 * the writer puts the token's name in front. Fire and forget. */
static void mcp_audit(oc_dbwriter *dbw, int family, const mcp_req *m, const char *action, int ok,
                      const char *detail) {
    oc_job *j = oc_job_new(OC_JOB_MCP_AUDIT, 0);
    if (!j) return;
    j->user_id = m ? m->agent : 0;
    j->token_id = m && !m->person ? m->token_id : 0;
    j->mcp_family = family;
    j->mcp_outcome = (uint8_t)(ok ? 1 : 0);
    j->mcp_action = strdup(action);
    j->mcp_target = m && m->channel[0] ? strdup(m->channel) : NULL;
    if (m && m->person) {
        /* A person through a client: the person is the actor, the client named. */
        char d[512];
        snprintf(d, sizeof d, "client=%s%s%s", m->via ? m->via : "", detail ? " " : "", detail ? detail : "");
        j->mcp_detail = strdup(d);
    } else j->mcp_detail = detail ? strdup(detail) : NULL;
    oc_dbwriter_submit(dbw, j);
}

static const char *mcp_action(const mcp_req *m) {
    return m->call.tool == OC_MCP_READ_HISTORY ? "mcp.read_history" : m->call.tool == OC_MCP_SEARCH ? "mcp.search"
                                                                                                    : "mcp.post";
}

/* A tool call refused as a tool error: answered 200, audited as not done. */
static void mcp_tool_refuse(int ep, conn **conns, oc_dbwriter *dbw, conn *c, const char *why) {
    mcp_req *m = c->mcp;
    oc_mcp_buf b = { 0 };
    oc_mcp_tool_error(&b, m->call.id, mcp_version(), why);
    mcp_audit(dbw, OC_AUDIT_MCP, m, mcp_action(m), 0, "refused");
    mcp_finish(ep, conns, c, 200, &b, NULL);
}

static int has_scope(const char *list, const char *want) {
    size_t n = strlen(want);
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, ' ');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && memcmp(p, want, n) == 0) return 1;
        p = e ? e + 1 : p + l;
    }
    return 0;
}

static int on_mcp(conn *c, const oc_http_req *req, oc_dbwriter *dbw) {
    oc_mcp_headers h = { req->mcp_version, req->mcp_version_len, req->mcp_method, req->mcp_method_len,
                         req->mcp_name, req->mcp_name_len, req->origin, req->origin_len, req->host, req->host_len };
    mcp_req *m = calloc(1, sizeof *m);
    oc_mcp_buf b = { 0 };
    if (!m) { mcp_reply(c, 500, &b, NULL); return -1; }
    if (oc_oauth_base(req->host, req->host_len, m->base, sizeof m->base) != 0) m->base[0] = '\0';
    int rc = oc_mcp_parse(req->body, req->body_len, &h, &m->call, &b);
    if (rc) { mcp_reply(c, rc, &b, NULL); oc_mcp_buf_free(&b); mcp_req_free(m); return -1; }
    if (m->call.method == OC_MCP_DISCOVER) {              /* asks no token: it says how to get one */
        oc_mcp_discover(&b, m->call.id, mcp_version());
        mcp_reply(c, 200, &b, NULL);
        oc_mcp_buf_free(&b);
        mcp_req_free(m);
        return -1;
    }
    uint64_t now = now_ms();
    if (g_mcp_fail_rl && oc_ratelimit_blocked(g_mcp_fail_rl, c->source, now)) {
        oc_mcp_error(&b, m->call.id, -32000, "Too many failed sign-ins", NULL);
        mcp_reply(c, 429, &b, "Retry-After: 60\r\n");
        oc_mcp_buf_free(&b);
        mcp_req_free(m);
        return -1;
    }
    static const char BEARER[] = "bearer ";
    const char *a = req->authorization;
    size_t al = req->authorization_len;
    if (!a || al <= sizeof BEARER - 1 || strncasecmp(a, BEARER, sizeof BEARER - 1) != 0) {
        mcp_challenge(-1, NULL, c, m->call.id, m->base);
        mcp_req_free(m);
        return -1;
    }
    a += sizeof BEARER - 1;
    al -= sizeof BEARER - 1;
    while (al && *a == ' ') { a++; al--; }
    /* A person's access token (AUTH.md §8.13), or an agent's. While people's
     * connections are off, every one is refused as if unknown. */
    int person = oc_oauth_token_of(a, al) == OC_OAUTH_TOKEN_PERSON;
    if (person && !oc_config_get()->mcp.connections) {
        mcp_challenge(-1, NULL, c, m->call.id, m->base);
        mcp_req_free(m);
        return -1;
    }
    oc_job *j = oc_job_new(person ? OC_JOB_OAUTH_LOOKUP : OC_JOB_TOKEN_LOOKUP, c->conn_id);
    if (!j || !(j->token = malloc(al + 1))) { oc_job_free(j); mcp_reply(c, 500, &b, NULL); mcp_req_free(m); return -1; }
    memcpy(j->token, a, al);
    j->token[al] = '\0';
    j->token_len = al;
    j->token_from = strdup(c->source);
    c->mcp = m;
    c->http_pending = 1;
    oc_dbwriter_submit(dbw, j);
    return 0;
}

/* The conversation `want` names among the caller's (its name as shown --
 * "#name", "@alice" -- or without its sign, or an id): its index, or -1. */
static long mcp_find_channel(const oc_mcp_chan *chans, size_t n, const char *want) {
    uint64_t id = 0;
    int numeric = want[0] != '\0';
    for (const char *p = want; *p; p++) {
        if (*p < '0' || *p > '9') { numeric = 0; break; }
        id = id * 10 + (uint64_t)(*p - '0');
    }
    char label[200];
    for (size_t i = 0; i < n; i++) {
        if (numeric && chans[i].id == id) return (long)i;
        mcp_label(&chans[i], label, sizeof label);
        if (strcmp(label, want) == 0) return (long)i;
        if (want[0] != '#' && want[0] != '@' && chans[i].name && strcmp(chans[i].name, want) == 0) return (long)i;
    }
    return -1;
}

static void mcp_channels(int ep, conn **conns, oc_dbwriter *dbw, conn *c, oc_dbres *r) {
    mcp_req *m = c->mcp;
    oc_mcp_buf b = { 0 };
    /* Kept: a search names each result's conversation from it. */
    m->chans = r->mcp_chans; m->n_chans = r->n_mcp_chans;
    r->mcp_chans = NULL; r->n_mcp_chans = 0;
    if (m->call.method == OC_MCP_TOOLS_LIST) {
        size_t n = m->n_chans;
        char **names = n ? calloc(n, sizeof *names) : NULL;
        size_t k = 0;
        for (size_t i = 0; names && i < n; i++) {
            char label[200];
            mcp_label(&m->chans[i], label, sizeof label);
            if ((names[k] = strdup(label))) k++;
        }
        oc_mcp_tools_list(&b, m->call.id, mcp_version(), (const char *const *)names, k);
        for (size_t i = 0; i < k; i++) free(names[i]);
        free(names);
        mcp_finish(ep, conns, c, 200, &b, NULL);
        return;
    }
    oc_mcp_call *q = &m->call;
    if (q->arg_error[0]) { mcp_tool_refuse(ep, conns, dbw, c, q->arg_error); return; }
    long ci = -1;
    if (q->channel[0]) {
        ci = mcp_find_channel(m->chans, m->n_chans, q->channel);
        /* The same words whether it exists or not: an agent learns nothing of a
         * conversation it is not in. */
        if (ci < 0) { mcp_tool_refuse(ep, conns, dbw, c, "no such conversation"); return; }
        m->channel_id = m->chans[ci].id;
        mcp_label(&m->chans[ci], m->channel, sizeof m->channel);
    }
    int pub = has_scope(m->scopes, "channels:history"), priv = has_scope(m->scopes, "groups:history");
    if (q->tool == OC_MCP_POST) {
        if (!has_scope(m->scopes, "chat:write")) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the chat:write scope"); return; }
        if (q->text_len > OC_MAX_BODY_SIZE) { mcp_tool_refuse(ep, conns, dbw, c, "text is longer than 64 KiB"); return; }
        if (!demo_ok(OC_DL_MESSAGE, m->agent)) { mcp_tool_refuse(ep, conns, dbw, c, "posting is closed here"); return; }
        oc_job *j = oc_job_new(q->thread ? OC_JOB_SEND_REPLY : OC_JOB_SEND, c->conn_id);
        if (!j) { mcp_tool_refuse(ep, conns, dbw, c, "the post could not be made"); return; }
        j->user_id = m->agent;
        j->channel_id = m->channel_id;
        j->parent_id = q->thread;
        if (m->person && m->via) j->via = strdup(m->via);   /* "via <client>" beside the post */
        /* The same key from the same token is the same post (ARCH-44): its
         * idempotency token is the key hashed with the token's id. */
        uint8_t idem[OC_SHA256_LEN];
        if (q->key[0]) {
            char seed[128];
            int sn = snprintf(seed, sizeof seed, "mcp:%llu:%s", (unsigned long long)m->token_id, q->key);
            if (sn < 0 || oc_sha256(seed, (size_t)sn, idem) != 0) memset(idem, 0, sizeof idem);
        } else if (oc_rand_bytes(idem, OC_IDEM_LEN) != 0) memset(idem, 0, sizeof idem);
        memcpy(j->idem, idem, OC_IDEM_LEN);
        if (oc_job_set_body(j, q->text, q->text_len) != 0) { oc_job_free(j); mcp_tool_refuse(ep, conns, dbw, c, "the post could not be made"); return; }
        oc_dbwriter_submit(dbw, j);
        return;
    }
    if (ci >= 0) {
        int is_pub = m->chans[ci].is_public || m->chans[ci].is_dm;
        if (is_pub && !pub) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the channels:history scope"); return; }
        if (!is_pub && !priv) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the groups:history scope"); return; }
    } else if (!pub && !priv) {
        mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the channels:history and groups:history scopes");
        return;
    }
    oc_job *j = oc_job_new(q->tool == OC_MCP_SEARCH ? OC_JOB_MCP_SEARCH : OC_JOB_MCP_READ, c->conn_id);
    if (!j) { mcp_tool_refuse(ep, conns, dbw, c, "the read could not be made"); return; }
    j->user_id = m->agent;
    j->channel_id = m->channel_id;
    j->mcp_person = (uint8_t)m->person;
    j->mcp_limit = (uint16_t)q->limit;
    j->mcp_since = q->since_ms; j->mcp_has_since = (uint8_t)q->has_since;
    if (q->tool == OC_MCP_READ_HISTORY) {
        j->mcp_thread = q->thread;
        j->mcp_before = q->before; j->mcp_has_before = (uint8_t)q->has_before;
        j->mcp_after = q->after;   j->mcp_has_after = (uint8_t)q->has_after;
    } else {
        j->mcp_until = q->until_ms; j->mcp_has_until = (uint8_t)q->has_until;
        j->mcp_pub = (uint8_t)pub;
        j->mcp_priv = (uint8_t)priv;
        j->mcp_query = strdup(q->query);
        j->mcp_from = q->from[0] ? strdup(q->from) : NULL;
        if (q->cursor[0]) {
            double rank = 0;
            unsigned long long after = 0;
            char tail = 0;
            if (sscanf(q->cursor, "%lf/%llu%c", &rank, &after, &tail) != 2) {
                oc_job_free(j);
                mcp_tool_refuse(ep, conns, dbw, c, "cursor is not one this gave");
                return;
            }
            j->mcp_has_cursor = 1;
            j->mcp_rank = rank;
            j->mcp_after = after;
        }
    }
    oc_dbwriter_submit(dbw, j);
}

static void mcp_messages(int ep, conn **conns, oc_dbwriter *dbw, conn *c, oc_dbres *r) {
    mcp_req *m = c->mcp;
    if (r->err_code) {
        mcp_tool_refuse(ep, conns, dbw, c, r->err_code == OC_ERR_UNKNOWN_MESSAGE ? "no such thread" : "no such conversation");
        return;
    }
    int search = m->call.tool == OC_MCP_SEARCH;
    size_t n = r->n_mcp_rows;
    oc_mcp_msg *msgs = n ? calloc(n, sizeof *msgs) : NULL;
    char (*chn)[168] = search && n ? calloc(n, sizeof *chn) : NULL;
    if (n && (!msgs || (search && !chn))) { free(msgs); free(chn); mcp_tool_refuse(ep, conns, dbw, c, "the read could not be made"); return; }
    for (size_t i = 0; i < n; i++) {
        const oc_mcp_row *w = &r->mcp_rows[i];
        oc_mcp_msg *x = &msgs[i];
        x->id = w->id; x->author = w->author; x->handle = w->handle; x->author_kind = w->kind;
        x->at_ms = w->at_ms; x->text = w->text; x->text_len = w->text_len; x->edited = w->edited;
        x->replies = w->replies; x->channel_id = w->channel_id;
        x->n_files = w->n_files;
        x->file_names = (const char *const *)w->file_names;
        x->file_types = (const char *const *)w->file_types;
        x->file_sizes = w->file_sizes;
        if (search) {
            long ci = -1;
            for (size_t k = 0; k < m->n_chans && ci < 0; k++) if (m->chans[k].id == w->channel_id) ci = (long)k;
            if (ci >= 0) mcp_label(&m->chans[ci], chn[i], sizeof chn[i]);
            else snprintf(chn[i], sizeof chn[i], "#%s", w->channel ? w->channel : "");
            x->channel = chn[i];
        }
    }
    oc_mcp_buf s = { 0 };
    oc_mcp_put(&s, "{");
    size_t kept = oc_mcp_page(&s, msgs, n, search ? 0 : r->mcp_newest_kept, r->mcp_more_older, search ? 0 : r->mcp_more_newer,
                              search, m->call.query);
    char detail[160];
    if (search) {
        /* The next page starts after the last result kept, by its rank. */
        if (kept && (kept < n || r->mcp_more_newer))
            oc_mcp_putf(&s, ",\"cursor\":\"%.17g/%llu\"", r->mcp_rows[kept - 1].rank, (unsigned long long)r->mcp_rows[kept - 1].id);
        size_t convs = 0;
        for (size_t i = 0; i < kept; i++) {
            size_t k = 0;
            while (k < i && r->mcp_rows[k].channel_id != r->mcp_rows[i].channel_id) k++;
            if (k == i) convs++;
        }
        snprintf(detail, sizeof detail, "results=%zu conversations=%zu", kept, convs);
    } else {
        size_t lo = r->mcp_newest_kept ? n - kept : 0;
        snprintf(detail, sizeof detail, "first=%llu last=%llu count=%zu",
                 (unsigned long long)(kept ? msgs[lo].id : 0), (unsigned long long)(kept ? msgs[lo + kept - 1].id : 0), kept);
    }
    oc_mcp_put(&s, "}");
    free(msgs);
    free(chn);
    oc_mcp_buf b = { 0 };
    if (s.failed) b.failed = 1;
    else oc_mcp_tool_result(&b, m->call.id, mcp_version(), s.p, 0);
    oc_mcp_buf_free(&s);
    mcp_audit(dbw, OC_AUDIT_MCP, m, mcp_action(m), 1, detail);
    mcp_finish(ep, conns, c, 200, &b, NULL);
}

/* A result for a connection carrying an MCP request: 1 when it is consumed,
 * 0 when the ordinary handling goes on (a post's fan-out, the connection by
 * then answered and closed, so no frame is written to it). */
static int mcp_result(int ep, conn **conns, oc_dbwriter *dbw, oc_dbres *r) {
    conn *c = find_by_id(conns, r->conn_id);
    if (!c || !c->mcp) return 0;
    mcp_req *m = c->mcp;
    switch (r->type) {
    case OC_RES_AGENT_ERR:
        if (g_mcp_fail_rl) oc_ratelimit_record(g_mcp_fail_rl, c->source, now_ms());
        mcp_audit(dbw, OC_AUDIT_SECURITY, NULL, "mcp.auth_failed", 0, NULL);
        mcp_challenge(ep, conns, c, m->call.id, m->base);
        return 1;
    case OC_RES_TOKEN_PRINCIPAL: {
        m->agent = r->user_id;
        m->token_id = r->message_id;
        snprintf(m->scopes, sizeof m->scopes, "%s", r->tok_scopes ? r->tok_scopes : "");
        if (r->oa_person) {
            /* A person, through a client: exactly their access, every kind of
             * conversation they read and post in. Turned off meanwhile: refused.
             * The budget is the connection's, apart from any agent token's. */
            if (!oc_config_get()->mcp.connections) { mcp_challenge(ep, conns, c, m->call.id, m->base); return 1; }
            m->person = 1;
            m->via = r->oa_name; r->oa_name = NULL;
            m->token_id = r->message_id | (1ull << 63);
            snprintf(m->scopes, sizeof m->scopes, "channels:history groups:history im:history mpim:history chat:write");
        }
        if (g_mcp_fail_rl) oc_ratelimit_reset(g_mcp_fail_rl, c->source);
        if (m->call.method == OC_MCP_TOOLS_CALL) {
            /* The budget, before anything is read: a search costs three; a post
             * also counts against the agent's sends (REQ-190). */
            const oc_config *cfg = oc_config_get();
            uint64_t now = now_ms();
            mcp_tok *t = mcp_tok_of(m->token_id, now);
            unsigned wait = t ? oc_mcp_bucket_take(&t->bucket, now, m->call.tool == OC_MCP_SEARCH ? OC_MCP_SEARCH_COST : 1,
                                                   (unsigned)cfg->mcp.per_minute, (unsigned)cfg->mcp.burst) : 1;
            if (!wait && t && m->call.tool == OC_MCP_POST && c->send_rate_max &&
                !win_ok(&t->sends, c->send_rate_max, OC_SEND_RATE_WINDOW_MS))
                wait = (unsigned)(OC_SEND_RATE_WINDOW_MS / 1000);
            if (wait) {
                oc_mcp_buf b = { 0 };
                char extra[48];
                snprintf(extra, sizeof extra, "Retry-After: %u\r\n", wait);
                oc_mcp_error(&b, m->call.id, -32000, "Rate limited", NULL);
                /* Refused over a limit is still a tool call: its row, not done. */
                mcp_audit(dbw, OC_AUDIT_MCP, m, mcp_action(m), 0, "over the limit");
                mcp_finish(ep, conns, c, 429, &b, extra);
                return 1;
            }
        }
        oc_job *j = oc_job_new(OC_JOB_MCP_CHANNELS, c->conn_id);
        if (!j) { oc_mcp_buf b = { 0 }; b.failed = 1; mcp_finish(ep, conns, c, 500, &b, NULL); return 1; }
        j->user_id = m->agent;
        j->mcp_person = (uint8_t)m->person;
        oc_dbwriter_submit(dbw, j);
        return 1;
    }
    case OC_RES_MCP_CHANNELS: mcp_channels(ep, conns, dbw, c, r); return 1;
    case OC_RES_MCP_MESSAGES: mcp_messages(ep, conns, dbw, c, r); return 1;
    case OC_RES_SEND_OK:
    case OC_RES_REPLY_OK: {
        oc_mcp_buf s = { 0 }, b = { 0 };
        oc_mcp_putf(&s, "{\"id\":%llu,\"at\":", (unsigned long long)r->message_id);
        oc_mcp_put_time(&s, r->server_time);
        oc_mcp_put(&s, "}");
        if (s.failed) b.failed = 1;
        else oc_mcp_tool_result(&b, m->call.id, mcp_version(), s.p, 0);
        oc_mcp_buf_free(&s);
        char detail[64];
        snprintf(detail, sizeof detail, "message=%llu", (unsigned long long)r->message_id);
        mcp_audit(dbw, OC_AUDIT_MCP, m, "mcp.post", 1, detail);
        mcp_finish(ep, conns, c, 200, &b, NULL);
        return 0;                                    /* the fan-out goes on */
    }
    case OC_RES_SEND_ERR:
    case OC_RES_REPLY_ERR:
        mcp_tool_refuse(ep, conns, dbw, c,
                        r->err_code == OC_ERR_UNKNOWN_MESSAGE ? "no such thread"
                        : r->err_code == OC_ERR_CHANNEL_ARCHIVED ? "the conversation is archived"
                        : r->err_code == OC_ERR_UNKNOWN_CHANNEL || r->err_code == OC_ERR_NOT_A_MEMBER ? "no such conversation"
                        : "the post was refused");
        return 1;
    default:
        return 0;
    }
}

/* --- The MCP authorization server (docs/details/AUTH.md §8.13) ----------------
 * A person's own AI client connects as them: it finds this server from /mcp's
 * challenge and the two metadata documents, identifies itself (registered here,
 * or by a metadata document fetched off this loop), and sends the person to
 * /oauth/authorize. That page signs nobody in and runs no script: it names the
 * client, shows an eight-letter code and reloads itself every three seconds
 * until the person approves or declines the code in their signed-in app; then
 * it sends them back with a one-minute authorization code, which /oauth/token
 * exchanges, with PKCE, for an hour's access token and a refresh token. The
 * writer keeps every piece of state, hashed; this only reads and answers. */

#define OA_FETCH_MAX 8   /* metadata documents being fetched at once */

enum { OA_AUTHORIZE = 1, OA_TOKEN, OA_REGISTER };
typedef struct oa_req {
    int                kind;
    char               base[300];
    oc_oauth_authorize az;
    int                fetched;       /* its client's document fetched once already */
} oa_req;

static void oa_req_free(oa_req *o) { free(o); }

/* A test's knob: a metadata document at http://127.0.0.1, and on a private
 * address, is fetched -- the loopback server a test serves one from. */
static int g_oa_test_docs;
void oc_netloop_set_oauth_test_documents(int on) { __atomic_store_n(&g_oa_test_docs, on, __ATOMIC_RELAXED); }

static pthread_mutex_t g_oa_fetch_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_oa_fetch_cv = PTHREAD_COND_INITIALIZER;
static int             g_oa_fetching;

static void oa_fetches_wait(void) {
    pthread_mutex_lock(&g_oa_fetch_mu);
    while (g_oa_fetching > 0) pthread_cond_wait(&g_oa_fetch_cv, &g_oa_fetch_mu);
    pthread_mutex_unlock(&g_oa_fetch_mu);
}

static const char OA_PAGE_HDRS[] =
    "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none';"
    " form-action 'none'\r\n"
    "X-Frame-Options: DENY\r\nX-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n";
static const char OA_JSON_HDRS[] = "Cache-Control: no-store\r\nPragma: no-cache\r\n";

static void oa_send(conn *c, int status, const char *ctype, const oc_mcp_buf *b, const char *extra) {
    static const char OOM[] = "{\"error\":\"server_error\"}";
    int ok = b && b->p && !b->failed;
    char hdr[OC_HTTP_HEAD_MAX];
    size_t len = ok ? b->len : sizeof OOM - 1;
    size_t n = oc_http_head_ex(hdr, sizeof hdr, ok ? status : 500, ok ? ctype : "application/json", len, extra ? extra : "");
    if (!n) return;
    out_append(c, (const uint8_t *)hdr, n);
    out_append(c, (const uint8_t *)(ok ? b->p : OOM), len);
}

static void oa_json(conn *c, int status, oc_mcp_buf *b) { oa_send(c, status, "application/json", b, OA_JSON_HDRS); }

static void oa_json_error(conn *c, int status, const char *error, const char *description) {
    oc_mcp_buf b = { 0 };
    oc_oauth_error_json(&b, error, description);
    oa_json(c, status, &b);
    oc_mcp_buf_free(&b);
}

static void oa_page(conn *c, int status, oc_oauth_page_kind kind, const char *name, const char *code, const char *reload,
                    const char *message) {
    oc_mcp_buf b = { 0 };
    oc_oauth_page(&b, kind, name, code, reload, message);
    oa_send(c, status, "text/html; charset=utf-8", &b, OA_PAGE_HDRS);
    oc_mcp_buf_free(&b);
}

/* Done with an answer that came back from the writer: sent, and closed. */
static void oa_done(int ep, conn **conns, conn *c) {
    flush_out(c);
    conn_close(ep, conns, c->fd);
}

static int oa_path_is(const oc_http_req *req, const char *path, int prefix) {
    size_t n = strlen(path), pl = req->path_len;
    const char *q = memchr(req->path, '?', req->path_len);
    if (q) pl = (size_t)(q - req->path);
    if (pl < n || memcmp(req->path, path, n) != 0) return 0;
    return pl == n || (prefix && req->path[n] == '/');
}

static int is_oauth_path(const oc_http_req *req) {
    return oa_path_is(req, OC_OAUTH_RESOURCE_PATH, 1) || oa_path_is(req, OC_OAUTH_SERVER_PATH, 1) ||
           oa_path_is(req, OC_OAUTH_AUTHORIZE_PATH, 0) || oa_path_is(req, OC_OAUTH_TOKEN_PATH, 0) ||
           oa_path_is(req, OC_OAUTH_REGISTER_PATH, 0);
}

/* Whether every address `url`'s host has is a public one: the daemon fetches
 * nothing on a private network for a stranger. */
static int oa_host_public(const char *url) {
    char host[256], port[8];
    if (oc_unfurl_url_target(url, host, sizeof host, port, sizeof port) != 0) return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return 0;
    int ok = 1;
    for (struct addrinfo *a = res; a; a = a->ai_next) if (!oc_unfurl_addr_public(a->ai_addr)) ok = 0;
    freeaddrinfo(res);
    return ok;
}

typedef struct { oc_dbwriter *dbw; uint64_t conn_id; char url[OC_OAUTH_URI_MAX + 1]; int test; } oa_fetch;

/* A Client ID Metadata Document, fetched off the loop: 64 KiB at most, five
 * seconds, its client_id its own URL. Whatever comes of it goes to the writer,
 * which stores it and answers the loop. */
static void *oa_fetch_main(void *arg) {
    oa_fetch *f = arg;
    oc_job *j = oc_job_new(OC_JOB_OAUTH_DOC_STORE, f->conn_id);
    char err[200] = "";
    oc_oauth_client_meta meta;
    if (!f->test && !oa_host_public(f->url)) {
        snprintf(err, sizeof err, "The client's metadata document is not on a public address.");
    } else {
        oc_https_resp resp;
        memset(&resp, 0, sizeof resp);
        char herr[160];
        if (oc_https_request("GET", f->url, NULL, NULL, 0, "Accept: application/json\r\n", OC_OAUTH_DOC_TIMEOUT_MS, &resp,
                             herr, sizeof herr) != 0) {
            snprintf(err, sizeof err, "The client's metadata document could not be fetched.");
        } else {
            if (resp.status != 200) snprintf(err, sizeof err, "The client's metadata document could not be fetched.");
            else if (oc_oauth_parse_document(resp.body, resp.body_len, f->url, f->test, &meta, err, sizeof err) != 0 && !err[0])
                snprintf(err, sizeof err, "The client's metadata document is not one this workspace reads.");
            oc_https_resp_free(&resp);
        }
    }
    if (j) {
        j->oa_client_id = strdup(f->url);
        if (!err[0]) {
            char uris[OC_OAUTH_URIS_MAX * (OC_OAUTH_URI_MAX + 1) + 1];
            oc_oauth_uris_join(&meta, uris, sizeof uris);
            j->oa_name = strdup(meta.name);
            j->oa_uris = strdup(uris);
        } else j->oa_state = strdup(err);
        oc_dbwriter_submit(f->dbw, j);
    }
    free(f);
    pthread_mutex_lock(&g_oa_fetch_mu);
    g_oa_fetching--;
    pthread_cond_broadcast(&g_oa_fetch_cv);
    pthread_mutex_unlock(&g_oa_fetch_mu);
    return NULL;
}

static int oa_fetch_start(oc_dbwriter *dbw, uint64_t conn_id, const char *url) {
    pthread_mutex_lock(&g_oa_fetch_mu);
    int busy = g_oa_fetching >= OA_FETCH_MAX;
    if (!busy) g_oa_fetching++;
    pthread_mutex_unlock(&g_oa_fetch_mu);
    if (busy) return -1;
    oa_fetch *f = calloc(1, sizeof *f);
    pthread_t t;
    pthread_attr_t at;
    int started = 0;
    if (f) {
        f->dbw = dbw;
        f->conn_id = conn_id;
        f->test = __atomic_load_n(&g_oa_test_docs, __ATOMIC_RELAXED);
        snprintf(f->url, sizeof f->url, "%s", url);
        if (pthread_attr_init(&at) == 0) {
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            started = pthread_create(&t, &at, oa_fetch_main, f) == 0;
            pthread_attr_destroy(&at);
        }
    }
    if (!started) {
        free(f);
        pthread_mutex_lock(&g_oa_fetch_mu);
        g_oa_fetching--;
        pthread_cond_broadcast(&g_oa_fetch_cv);
        pthread_mutex_unlock(&g_oa_fetch_mu);
        return -1;
    }
    return 0;
}

static oc_job *oa_begin_job(const oa_req *o, uint64_t conn_id, const char *source) {
    oc_job *j = oc_job_new(OC_JOB_OAUTH_BEGIN, conn_id);
    if (!j) return NULL;
    j->oa_client_id = strdup(o->az.client_id);
    j->oa_redirect = strdup(o->az.redirect_uri);
    j->oa_challenge = strdup(o->az.challenge);
    j->oa_state = strdup(o->az.state);
    j->oa_resource = strdup(o->az.resource);
    j->token_from = strdup(source);
    return j;
}

static int on_oauth(conn *c, const oc_http_req *req, oc_dbwriter *dbw) {
    char base[300];
    if (oc_oauth_base(req->host, req->host_len, base, sizeof base) != 0) {
        http_reply(c, 400, "text/plain", "bad host\n", 9);
        return -1;
    }
    oc_mcp_buf b = { 0 };
    if (oa_path_is(req, OC_OAUTH_RESOURCE_PATH, 1)) {
        oc_oauth_resource_metadata(&b, base);
        oa_send(c, 200, "application/json", &b, "Access-Control-Allow-Origin: *\r\n");
        oc_mcp_buf_free(&b);
        return -1;
    }
    if (oa_path_is(req, OC_OAUTH_SERVER_PATH, 1)) {
        oc_oauth_server_metadata(&b, base);
        oa_send(c, 200, "application/json", &b, "Access-Control-Allow-Origin: *\r\n");
        oc_mcp_buf_free(&b);
        return -1;
    }
    int on = oc_config_get()->mcp.connections;
    uint64_t now = now_ms();
    oa_req *o = calloc(1, sizeof *o);
    if (!o) { http_reply(c, 500, "text/plain", "out of memory\n", 14); return -1; }
    snprintf(o->base, sizeof o->base, "%s", base);
    oc_job *j = NULL;
    if (oa_path_is(req, OC_OAUTH_AUTHORIZE_PATH, 0)) {
        o->kind = OA_AUTHORIZE;
        if (!on) { oa_page(c, 403, OC_OAUTH_PAGE_OFF, NULL, NULL, NULL, NULL); oa_req_free(o); return -1; }
        const char *q = memchr(req->path, '?', req->path_len);
        size_t ql = q ? req->path_len - (size_t)(q + 1 - req->path) : 0;
        char resource[320], err[200];
        snprintf(resource, sizeof resource, "%s/mcp", base);
        if (oc_oauth_parse_authorize(q ? q + 1 : "", ql, resource, &o->az, err, sizeof err) != 0) {
            oa_page(c, 400, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, err);
            oa_req_free(o);
            return -1;
        }
        if (o->az.request[0]) {
            if ((j = oc_job_new(OC_JOB_OAUTH_POLL, c->conn_id))) j->oa_request = strdup(o->az.request);
        } else {
            if (g_oa_begin_rl && oc_ratelimit_blocked(g_oa_begin_rl, c->source, now)) {
                oa_page(c, 429, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "Too many requests from here: wait a minute and start again.");
                oa_req_free(o);
                return -1;
            }
            if (g_oa_begin_rl) oc_ratelimit_record(g_oa_begin_rl, c->source, now);
            j = oa_begin_job(o, c->conn_id, c->source);
        }
    } else if (oa_path_is(req, OC_OAUTH_TOKEN_PATH, 0)) {
        o->kind = OA_TOKEN;
        oc_oauth_token_req t;
        const char *e = req->is_form ? oc_oauth_parse_token(req->body, req->body_len, &t) : "invalid_request";
        if (e) { oa_json_error(c, 400, e, NULL); oa_req_free(o); return -1; }
        if (!on) { oa_json_error(c, 400, "invalid_grant", "this workspace does not let people connect AI clients"); oa_req_free(o); return -1; }
        if ((j = oc_job_new(t.grant == OC_OAUTH_GRANT_CODE ? OC_JOB_OAUTH_EXCHANGE : OC_JOB_OAUTH_REFRESH, c->conn_id))) {
            j->oa_client_id = strdup(t.client_id);
            j->oa_resource = strdup(t.resource);
            if (t.grant == OC_OAUTH_GRANT_CODE) {
                j->oa_code = strdup(t.code);
                j->oa_verifier = strdup(t.verifier);
                j->oa_redirect = strdup(t.redirect_uri);
            } else j->oa_refresh = strdup(t.refresh);
        }
    } else {
        o->kind = OA_REGISTER;
        if (!on) { oa_json_error(c, 403, "access_denied", "this workspace does not let people connect AI clients"); oa_req_free(o); return -1; }
        if (g_oa_reg_rl && oc_ratelimit_blocked(g_oa_reg_rl, c->source, now)) {
            oa_json_error(c, 429, "slow_down", "too many registrations from this address");
            oa_req_free(o);
            return -1;
        }
        if (g_oa_reg_rl) oc_ratelimit_record(g_oa_reg_rl, c->source, now);
        oc_oauth_client_meta meta;
        char err[200];
        if (oc_oauth_parse_registration(req->body, req->body_len, &meta, err, sizeof err) != 0) {
            oa_json_error(c, 400, strstr(err, "redirect") ? "invalid_redirect_uri" : "invalid_client_metadata", err);
            oa_req_free(o);
            return -1;
        }
        char uris[OC_OAUTH_URIS_MAX * (OC_OAUTH_URI_MAX + 1) + 1];
        oc_oauth_uris_join(&meta, uris, sizeof uris);
        if ((j = oc_job_new(OC_JOB_OAUTH_REGISTER, c->conn_id))) {
            j->oa_name = strdup(meta.name);
            j->oa_uris = strdup(uris);
            j->token_from = strdup(c->source);
        }
    }
    if (!j) { http_reply(c, 500, "text/plain", "out of memory\n", 14); oa_req_free(o); return -1; }
    c->oa = o;
    c->http_pending = 1;
    oc_dbwriter_submit(dbw, j);
    return 0;
}

/* The writer's answer to a request a connection carries in `oa`: 1 when it is
 * consumed. */
static int oa_result(int ep, conn **conns, oc_dbwriter *dbw, oc_dbres *r) {
    conn *c = find_by_id(conns, r->conn_id);
    if (!c || !c->oa) return 0;
    oa_req *o = c->oa;
    oc_mcp_buf b = { 0 };
    switch (r->type) {
    case OC_RES_OAUTH_PAGE: {
        if (r->oa_page != OC_OAUTH_PAGE_PENDING) {
            oa_page(c, 200, OC_OAUTH_PAGE_EXPIRED, NULL, NULL, NULL, NULL);
            oa_done(ep, conns, c);
            return 1;
        }
        const char *request = r->oa_request ? r->oa_request : o->az.request;
        const char *code = r->oa_code ? r->oa_code : o->az.code;
        char reload[200];
        snprintf(reload, sizeof reload, OC_OAUTH_AUTHORIZE_PATH "?request=%s&code=%s", request, code);
        oa_page(c, 200, OC_OAUTH_PAGE_PENDING, r->oa_name, code, reload, NULL);
        oa_done(ep, conns, c);
        return 1;
    }
    case OC_RES_OAUTH_REDIRECT: {
        oc_oauth_redirect(&b, r->oa_redirect ? r->oa_redirect : "", r->oa_code, r->oa_error, r->oa_state ? r->oa_state : "",
                          o->base);
        char loc[OC_HTTP_HEAD_MAX - 160];
        if (b.p && !b.failed && b.len + 80 < sizeof loc) {
            snprintf(loc, sizeof loc, "Location: %s\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n", b.p);
            char hdr[OC_HTTP_HEAD_MAX];
            size_t n = oc_http_head_ex(hdr, sizeof hdr, 302, "text/plain", 0, loc);
            if (n) out_append(c, (const uint8_t *)hdr, n);
            else oa_page(c, 500, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The address to return to is too long.");
        } else {
            oa_page(c, 500, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The address to return to is too long.");
        }
        oc_mcp_buf_free(&b);
        oa_done(ep, conns, c);
        return 1;
    }
    case OC_RES_OAUTH_NEED_FETCH:
        if (o->fetched || oa_fetch_start(dbw, c->conn_id, o->az.client_id) != 0) {
            oa_page(c, 503, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The client's metadata document could not be fetched just now.");
            oa_done(ep, conns, c);
        }
        return 1;
    case OC_RES_OAUTH_CLIENT:
        if (o->kind == OA_REGISTER) {
            oc_oauth_client_meta meta;
            memset(&meta, 0, sizeof meta);
            snprintf(meta.name, sizeof meta.name, "%s", r->oa_name ? r->oa_name : "");
            for (const char *p = r->oa_uris ? r->oa_uris : ""; *p && meta.n_uris < OC_OAUTH_URIS_MAX;) {
                const char *e = strchr(p, '\n');
                size_t n = e ? (size_t)(e - p) : strlen(p);
                snprintf(meta.uris[meta.n_uris++], sizeof meta.uris[0], "%.*s", (int)n, p);
                p = e ? e + 1 : p + n;
            }
            oc_oauth_registered(&b, r->oa_client_id ? r->oa_client_id : "", &meta, now_ms() / 1000);
            oa_json(c, 201, &b);
            oc_mcp_buf_free(&b);
            oa_done(ep, conns, c);
            return 1;
        }
        {   /* a document stored: the request goes on, once */
            o->fetched = 1;
            oc_job *j = oa_begin_job(o, c->conn_id, c->source);
            if (!j) { oa_page(c, 500, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "Out of memory."); oa_done(ep, conns, c); return 1; }
            oc_dbwriter_submit(dbw, j);
        }
        return 1;
    case OC_RES_OAUTH_TOKENS:
        oc_oauth_token_json(&b, r->oa_access ? r->oa_access : "", r->oa_refresh ? r->oa_refresh : "",
                            OC_OAUTH_ACCESS_TTL_MS / 1000);
        oa_json(c, 200, &b);
        oc_mcp_buf_free(&b);
        oa_done(ep, conns, c);
        return 1;
    case OC_RES_OAUTH_ERR:
        if (o->kind == OA_AUTHORIZE) {
            oa_page(c, 400, OC_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, r->oa_error && r->oa_error[0] ? r->oa_error : "The request was refused.");
        } else {
            const char *e = r->oa_error && r->oa_error[0] ? r->oa_error : "server_error";
            oa_json_error(c, strcmp(e, "server_error") == 0 ? 500 : 400, e, NULL);
        }
        oa_done(ep, conns, c);
        return 1;
    default:
        return 0;
    }
}

/* An HTTP connection's request for a loop route, parsed and routed by its I/O
 * thread; every refusal was answered there. Returns 0 to keep, -1 to close. */
static int on_http_req(conn *c, const oc_io_event *e, oc_dbwriter *dbw) {
    if (c->http_pending) return 0;              /* one request per connection */
    const char *d = (const char *)e->data;
    oc_http_req req;
    memset(&req, 0, sizeof req);
    req.method = d;                               req.method_len = e->method_len;
    req.path   = d + e->method_len;               req.path_len   = e->path_len;
    req.body   = d + e->method_len + e->path_len; req.body_len   = e->body_len;
    const char *after = req.body + e->body_len;
    if (e->host_len)   { req.host = after;                 req.host_len = e->host_len; }
    if (e->origin_len) { req.origin = after + e->host_len; req.origin_len = e->origin_len; }
    const char *xh = after + e->host_len + e->origin_len;
    if (e->auth_len) { req.authorization = xh; req.authorization_len = e->auth_len; }
    xh += e->auth_len;
    if (e->mcpv_len) { req.mcp_version = xh; req.mcp_version_len = e->mcpv_len; }
    xh += e->mcpv_len;
    if (e->mcpm_len) { req.mcp_method = xh; req.mcp_method_len = e->mcpm_len; }
    xh += e->mcpm_len;
    if (e->mcpn_len) { req.mcp_name = xh; req.mcp_name_len = e->mcpn_len; }
    req.is_json = e->is_json;
    req.is_form = e->is_form;
    static const char PFX[] = WEBHOOK_PREFIX;
    if (req.path_len >= sizeof PFX - 1 && memcmp(req.path, PFX, sizeof PFX - 1) == 0)
        return on_http_request(c, &req, dbw);
    if (req.path_len == sizeof OC_ADDRESS_PROOF_PATH - 1 &&
        memcmp(req.path, OC_ADDRESS_PROOF_PATH, req.path_len) == 0)
        return on_address_proof(c, &req);
    if (req.path_len >= sizeof OC_MCP_PATH - 1 && memcmp(req.path, OC_MCP_PATH, sizeof OC_MCP_PATH - 1) == 0 &&
        (req.path_len == sizeof OC_MCP_PATH - 1 || req.path[sizeof OC_MCP_PATH - 1] == '?'))
        return on_mcp(c, &req, dbw);
    if (oc_config_get()->mcp.enabled && is_oauth_path(&req)) return on_oauth(c, &req, dbw);
    return on_web_page(c, &req, dbw);
}

static int network_allowed_text(const oc_trusted_proxies *allowed, const char *src);   /* below, by accept_all */
static void network_refused(const char *src);

/* One event from the I/O threads (ioloop.h). */
static void on_io_event(int ep, conn **conns, oc_dbwriter *dbw, oc_io_event *e, int max_per_ip,
                        const oc_trusted_proxies *allowed) {
    conn *c = find_by_id(conns, e->conn_id);
    if (!c || c->fd != e->fd) { oc_io_event_free(e); return; }   /* closed meanwhile */
    int fd = c->fd;
    switch (e->kind) {
    case OC_IO_SOURCE:
        /* A forwarder's connection is counted against the client its header
         * named, itself included, before any handshake is spent on it. */
        if (e->source[0]) {
            src_count_del(c);
            memcpy(c->source, e->source, sizeof c->source);
            src_count_add(c);
        }
        oc_io_event_free(e);
        /* The client the header named is held to the allowed networks, still
         * before TLS; a LOCAL header (the forwarder's own health check) left the
         * forwarder's address, and the forwarder is judged. */
        if (!network_allowed_text(allowed, c->source)) {
            network_refused(c->source);
            conn_close(ep, conns, fd);
        } else if (max_per_ip > 0 && conns_from_ip(conns, c->source) > max_per_ip) conn_close(ep, conns, fd);
        else oc_ioloop_proceed(g_io, c->conn_id, fd);
        return;
    case OC_IO_OPENED:
        c->state = CONN_ESTABLISHED;
        c->http = e->http;
        if (!e->http && e->len && e->len < sizeof c->ws_host) {
            memcpy(c->ws_host, e->data, e->len); c->ws_host[e->len] = '\0';
        }
        oc_io_event_free(e);
        return;
    case OC_IO_FRAME:
        if (c->http) { oc_io_event_free(e); return; }
        if (c->fq_tail) c->fq_tail->next = e; else c->fq_head = e;
        c->fq_tail = e;
        if (drain_frames(ep, conns, c, dbw) < 0) { flush_out(c); conn_close(ep, conns, fd); return; }
        break;
    case OC_IO_HTTP_REQ: {
        int rc = c->http ? on_http_req(c, e, dbw) : 0;
        oc_io_event_free(e);
        if (rc < 0) { flush_out(c); conn_close(ep, conns, fd); return; }
        break;
    }
    case OC_IO_WRITTEN:
        if (e->written > c->written_total) c->written_total = e->written;
        oc_io_event_free(e);
        download_pump(c);   /* refill an active download as the socket drains */
        if (backfill_pump(c) < 0) { conn_close(ep, conns, fd); return; }
        break;
    case OC_IO_CLOSED:
        oc_io_event_free(e);
        conn_close(ep, conns, fd);
        return;
    }
    if (!conns[fd]) return;
    if (flush_out(c) < 0) { conn_close(ep, conns, fd); return; }
    update_interest(ep, c);
}

/* --- Result delivery (from the DB-writer thread) ------------------------ */

/* `dbw` because a result can beget a job: read-aloud writes back the voice it
 * chose and marks a served rendering used (ARCH-111). */
#ifdef OC_STT
/* The segment a free-talk post came from, by the connection and the token the
 * speaker gave it -- the same token the send path deduplicates on. */
static stt_pend *stt_posting(uint64_t conn_id, const uint8_t idem[OC_IDEM_SIZE]) {
    for (stt_pend *x = g_stt_pend; x; x = x->next)
        if (x->stage == STT_AT_POST && x->conn_id == conn_id && !memcmp(x->idem, idem, OC_IDEM_SIZE)) return x;
    return NULL;
}

static void stt_send_text(int ep, conn **conns, conn *c, uint32_t segment_id, uint64_t message_id, const char *text) {
    oc_wbuf w;
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    oc_stt_text t = { segment_id, message_id, oc_slice_str(text ? text : "") };
    if (oc_encode_stt_text(&w, OC_PROTOCOL_VERSION, &t) == OC_OK)
        send_bytes(ep, conns, c->fd, g_enc, w.len);
}

/* A free-talk post landed: close the segment with the message it became. */
static void stt_posted(int ep, conn **conns, const oc_dbres *r) {
    stt_pend *x = r->conn_id ? stt_posting(r->conn_id, r->idem) : NULL;
    if (!x) return;
    conn *c = find_by_id(conns, r->conn_id);
    if (c) stt_send_text(ep, conns, c, x->segment_id, r->message_id, x->text);
    stt_unlink(x);
}

/* A free-talk post was refused by the send path (archived meanwhile, rate,
 * membership): told as a refusal of the segment. Returns 1 if it was one. */
static int stt_post_failed(int ep, conn **conns, conn *c, const oc_dbres *r) {
    stt_pend *x = stt_posting(r->conn_id, r->idem);
    if (!x) return 0;
    uint32_t sid = x->segment_id;
    stt_unlink(x);
    int fd = c->fd;
    if (stt_refuse(c, sid, r->err_code, "post refused") != 0) { conn_close(ep, conns, fd); return 1; }
    flush_out(c);
    update_interest(ep, c);
    return 1;
}

/* Recognized segments, in the order they were submitted. Push to talk: the
 * words go back. Free talk: they are posted as the speaker, through the send
 * path a typed message takes, and the segment closes when that lands. */
static void deliver_stt_results(int ep, conn **conns, oc_dbwriter *dbw) {
    oc_stt_result res;
    while (g_stt && oc_stt_worker_next_result(g_stt, &res)) {
        stt_pend *x = stt_find(res.req_id);
        conn *c = x ? find_by_id(conns, x->conn_id) : NULL;
        if (!x || !c) {
            if (x) stt_unlink(x);
            free(res.text);
            continue;
        }
        int fd = c->fd;
        if (!res.ok) {
            fprintf(stderr, "stt: %s\n", res.reason);
            uint32_t sid = x->segment_id;
            stt_unlink(x);
            if (stt_refuse(c, sid, OC_ERR_STT_UNAVAILABLE, "recognition failed") != 0) conn_close(ep, conns, fd);
            else { flush_out(c); update_interest(ep, c); }
            continue;
        }
        size_t cap = strlen(res.text) * 2 + 64;
        char *text = malloc(cap);
        if (text) oc_stt_mentions(res.text, (const char *const *)x->names, x->n_names, text, cap);
        free(res.text);
        if (!text) { uint32_t sid = x->segment_id; stt_unlink(x); (void)stt_refuse(c, sid, OC_ERR_INTERNAL, "out of memory"); continue; }
        if (x->mode == OC_STT_MODE_PTT || !text[0]) {
            stt_send_text(ep, conns, c, x->segment_id, 0, text);
            free(text);
            stt_unlink(x);
            continue;
        }
        if (!send_rate_ok(c)) {
            uint32_t sid = x->segment_id;
            free(text);
            stt_unlink(x);
            if (stt_refuse(c, sid, OC_ERR_SEND_RATE_LIMITED, "send rate exceeded") != 0) conn_close(ep, conns, fd);
            else { flush_out(c); update_interest(ep, c); }
            continue;
        }
        oc_job *j = oc_job_new(x->thread_root ? OC_JOB_SEND_REPLY : OC_JOB_SEND, c->conn_id);
        if (!j || oc_job_set_body(j, (const uint8_t *)text, strlen(text)) != 0) {
            free(j);   /* nothing else of it was allocated */
            uint32_t sid = x->segment_id;
            free(text);
            stt_unlink(x);
            (void)stt_refuse(c, sid, OC_ERR_INTERNAL, "out of memory");
            continue;
        }
        j->user_id = c->user_id;
        j->channel_id = x->channel_id;
        j->parent_id = x->thread_root;
        memcpy(j->idem, x->idem, OC_IDEM_LEN);
        x->text = text;
        x->stage = STT_AT_POST;
        oc_dbwriter_submit(dbw, j);
    }
}
#endif

/* A channel's groups (REQ-309), as the frame that goes beside its CHANNEL_INFO,
 * into `buf`. 0 if it could not be encoded. */
static size_t encode_channel_groups(uint8_t *buf, size_t cap, uint64_t channel_id,
                                    const uint64_t *groups, uint16_t n) {
    oc_wbuf w; oc_wbuf_init(&w, buf, cap);
    oc_channel_groups cg = { channel_id, n, groups };
    return oc_encode_channel_groups(&w, OC_PROTOCOL_VERSION, &cg) == OC_OK ? w.len : 0;
}

/* Who gained or lost a channel by a change (REQ-309), told: a channel whose
 * groups changed tells every member which it now has; each person who gained
 * one gets it as an invitee does, with its groups; each who lost one is told it
 * is no longer theirs, which their sidebar folds as a leave. */
static void deliver_membership(int ep, conn **conns, const oc_dbres *r) {
    uint8_t gbuf[16 + 8 * OC_MAX_CHANNEL_GROUPS];
    for (size_t i = 0; i < r->n_mchan; i++) {
        const oc_chan_brief *b = &r->mchan[i];
        if (!b->groups_changed || b->kind != OC_CHANNEL_KIND) continue;
        size_t gl = encode_channel_groups(gbuf, sizeof gbuf, b->channel_id, b->groups, b->n_groups);
        if (gl) fanout_members(ep, conns, b->members, b->n_members, 0, gbuf, gl);
    }
    for (size_t k = 0; k < r->n_mchg; k++) {
        const oc_memb_change *mc = &r->mchg[k];
        const oc_chan_brief *b = NULL;
        for (size_t i = 0; i < r->n_mchan; i++) if (r->mchan[i].channel_id == mc->channel_id) b = &r->mchan[i];
        if (!b) continue;
        oc_channel_info ci; memset(&ci, 0, sizeof ci);
        ci.channel_id = b->channel_id; ci.kind = b->kind;
        ci.name = oc_slice_str(b->name ? b->name : "");
        ci.is_public = b->is_public; ci.joined = mc->joined; ci.created_at = b->created_at;
        ci.topic = oc_slice_str(b->topic ? b->topic : ""); ci.archived = b->archived;
        oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci) != OC_OK) continue;
        send_to_user(ep, conns, mc->user_id, 0, g_enc, w.len);
        if (mc->joined) {
            size_t gl = encode_channel_groups(gbuf, sizeof gbuf, b->channel_id, b->groups, b->n_groups);
            if (gl) send_to_user(ep, conns, mc->user_id, 0, gbuf, gl);
        }
    }
}

/* One group, whole, into g_enc; its length, or 0. */
static size_t encode_group(const oc_group_row *g) {
    oc_group_info gi = { g->id, oc_slice_str(g->handle ? g->handle : ""), oc_slice_str(g->name ? g->name : ""),
                         oc_slice_str(g->description ? g->description : ""), g->created_by,
                         g->n_members, g->members };
    oc_wbuf w; oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    return oc_encode_group_info(&w, OC_PROTOCOL_VERSION, &gi) == OC_OK ? w.len : 0;
}

/* A result that revoked a user's sessions (`revoked`) closes the user's other
 * connections: each is authenticated in memory, so deleting its session row
 * alone would leave it working until it dropped by itself (REQ-182). */
static void close_revoked(int ep, conn **conns, const oc_dbres *r) {
    if (r->revoked_session && r->user_id) {   /* one session signed out: its connections */
        for (conn *t = user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            if (t->session_id == r->revoked_session) conn_close(ep, conns, t->fd);
        }
    }
    if (!r->revoked || !r->user_id) return;
    for (conn *t = user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        if (t->conn_id != r->conn_id) conn_close(ep, conns, t->fd);
    }
}

/* A USER_LIST of `r`'s rows into g_enc; its length. */
static size_t encode_user_list(const oc_dbres *r) {
    size_t n = r->n_ulist > OC_USER_LIST_MAX ? OC_USER_LIST_MAX : r->n_ulist;
    oc_user_list_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
    if (n && !ents) n = 0;
    for (size_t i = 0; i < n; i++) {
        ents[i].user_id = r->ulist[i].user_id;
        ents[i].role = r->ulist[i].role;
        ents[i].disabled = r->ulist[i].disabled;
        ents[i].email = oc_slice_str(r->ulist[i].email ? r->ulist[i].email : "");
        ents[i].display_name = oc_slice_str(r->ulist[i].display_name ? r->ulist[i].display_name : "");
        ents[i].avatar_id = r->ulist[i].avatar_id;
        ents[i].title = oc_slice_str(r->ulist[i].title ? r->ulist[i].title : "");
        ents[i].timezone = oc_slice_str(r->ulist[i].timezone ? r->ulist[i].timezone : "");
        ents[i].status_emoji = oc_slice_str(r->ulist[i].status_emoji ? r->ulist[i].status_emoji : "");
        ents[i].status_text = oc_slice_str(r->ulist[i].status_text ? r->ulist[i].status_text : "");
        ents[i].full_name = oc_slice_str(r->ulist[i].full_name ? r->ulist[i].full_name : "");
        ents[i].pronouns = oc_slice_str(r->ulist[i].pronouns ? r->ulist[i].pronouns : "");
        ents[i].voice_id = oc_slice_str(r->ulist[i].voice_id ? r->ulist[i].voice_id : "");
        ents[i].flags = r->ulist[i].flags;
        ents[i].ooo_start = r->ulist[i].ooo_start;
        ents[i].ooo_end = r->ulist[i].ooo_end;
        ents[i].ooo_message = oc_slice_str(r->ulist[i].ooo_message ? r->ulist[i].ooo_message : "");
    }
    oc_wbuf w;
    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
    oc_user_list ul = { (uint16_t)n, ents };
    oc_encode_user_list(&w, OC_PROTOCOL_VERSION, &ul);
    free(ents);
    return w.len;
}

static void deliver_result_to(int ep, conn **conns, oc_dbwriter *dbw, oc_dbres *r);
/* A result about a live encrypted DM goes to its two devices only. */
static void deliver_result(int ep, conn **conns, oc_dbwriter *dbw, oc_dbres *r) {
    g_fan_only = r->channel_id ? pdm_find(r->channel_id) : NULL;
    deliver_result_to(ep, conns, dbw, r);
    g_fan_only = NULL;
}
static void deliver_result_to(int ep, conn **conns, oc_dbwriter *dbw, oc_dbres *r) {
    oc_wbuf w;
    /* An MCP request's steps come back here; a post's answer then goes on to
     * its fan-out below, the HTTP connection already answered and closed. */
    if (r->conn_id && mcp_result(ep, conns, dbw, r)) return;
    if (r->conn_id && oa_result(ep, conns, dbw, r)) return;
    /* Somebody joined -- by invitation, a first sign-in, an account made on the
     * pages: everyone connected learns them now, not at their next LIST_USERS.
     * Before the answer, so the newcomer's own first connection, not signed in
     * yet, is not sent a row its own roster request brings anyway. */
    if (r->joined) send_to_all_authed(ep, conns, g_enc, encode_user_list(r));
    switch (r->type) {
    case OC_RES_AUTH_OK: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        user_unlink(c);   /* a second sign-in on one connection moves it */
        c->authed = 1;
        c->user_id = r->user_id;
        user_link(c);
        c->session_id = r->session_id;   /* REQ-182 */
        c->seen_ms = now_ms();           /* the sign-in wrote last_seen_ms */
        c->used = 0;
        c->presence = OC_PRESENCE_ONLINE;
        c->dnd_until_ms = r->snooze_until_ms;   /* REQ-278, already expiry-checked */
        cache_schedule(conns, r->user_id, r);   /* REQ-136, the other DND half */
        int fd = c->fd;
        uint64_t uid = r->user_id;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        /* Fresh auth carries the session token; a session re-auth omits it
         * (PROTOCOL.md §4.3). */
        oc_slice tok = r->has_session_token
                     ? (oc_slice){ r->session_token, OC_SESSION_TOKEN_LEN }
                     : (oc_slice){ NULL, 0 };
        oc_auth_ok m = { r->user_id, r->role, r->session_expiry, tok };
        oc_encode_auth_ok(&w, OC_PROTOCOL_VERSION, &m);
        send_bytes(ep, conns, fd, g_enc, w.len);
        if (!conns[fd]) break;   /* dropped on the AUTH_OK write */

        /* Workspace facts from static config (deployment mode / user cap / name),
         * so the client can render a branded header instead of a bare host. */
        {
            const oc_config *cfg = oc_config_get();
            const enroll_ident *ei = __atomic_load_n(&g_enroll, __ATOMIC_ACQUIRE);
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_workspace_info wi = { (uint8_t)cfg->deployment_mode,
                                     (uint32_t)(cfg->max_users > 0 ? cfg->max_users : 0),
                                     oc_slice_str(cfg->workspace_name ? cfg->workspace_name : ""),
                                     (uint8_t)cfg->call_max,
                                     (uint8_t)(cfg->mode == OC_MODE_DEMO ? OC_WS_MODE_DEMO
                                               : cfg->mode == OC_MODE_DEVELOPMENT ? OC_WS_MODE_DEVELOPMENT
                                               : OC_WS_MODE_NORMAL),
                                     cfg->max_video_size,
                                     /* What an email link names this workspace by
                                      * (CLIENT.md, "Links"): its enrollment's audience,
                                      * else the one it was started with (a managed box's). */
                                     oc_slice_str(ei ? ei->audience
                                                  : cfg->oidc.audience ? cfg->oidc.audience : "") };
            oc_encode_workspace_info(&w, OC_PROTOCOL_VERSION, &wi);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;   /* dropped on the WORKSPACE_INFO write */

            /* The workspace's settings, read-only: the configuration rows
             * marked for clients (CFG_VISIBLE). Set by the control plane or
             * the operator, so they cannot change while this daemon runs. */
            {
                static char keys[OC_WS_SETTINGS_MAX][64], vals[OC_WS_SETTINGS_MAX][1024];
                oc_workspace_settings ws;
                memset(&ws, 0, sizeof ws);
                for (size_t i = 0; i < OC_WS_SETTINGS_MAX &&
                     oc_config_visible(i, keys[i], sizeof keys[i], vals[i], sizeof vals[i]); i++) {
                    ws.keys[i] = oc_slice_str(keys[i]);
                    ws.values[i] = oc_slice_str(vals[i]);
                    ws.count++;
                }
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                oc_encode_workspace_settings(&w, OC_PROTOCOL_VERSION, &ws);
                send_bytes(ep, conns, fd, g_enc, w.len);
                if (!conns[fd]) break;
            }

            /* Where the workspace is now, when the deployment says or the daemon
             * took a name from central: a client that dialled a former address,
             * or an IP address, files its workspace under this one. */
            const char *now_at = workspace_address_now(cfg);
            if (now_at && now_at[0]) {
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                oc_workspace_address wa = { oc_slice_str(now_at) };
                oc_encode_workspace_address(&w, OC_PROTOCOL_VERSION, &wa);
                send_bytes(ep, conns, fd, g_enc, w.len);
                if (!conns[fd]) break;
            }

            /* Which build this is, for the client's About: a person reporting a
             * problem reads both builds off one screen. Signed in only, so an
             * address alone does not learn what to probe for. */
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_server_build sb = { oc_slice_str(OC_BUILD_ID) };
            oc_encode_server_build(&w, OC_PROTOCOL_VERSION, &sb);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;
        }

        /* What this daemon offers, by name (REQ-295). Always sent, and sent
         * before the frames that describe each feature, so a client knows what
         * to expect: a name absent means the client shows nothing of it rather
         * than offering something that would fail. "tts" is present exactly when
         * read-aloud is running -- built in, turned on, and its voice data found
         * and verified; "stt" exactly when voice input is, on the same terms. */
        {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_capabilities caps;
            memset(&caps, 0, sizeof caps);
#ifdef OC_TTS
            if (g_tts && g_tts_engine) caps.names[caps.count++] = oc_slice_str(OC_CAP_TTS);
#endif
            /* Offered while they come up, too: a request then waits in the queue. */
            if (sum_offered()) caps.names[caps.count++] = oc_slice_str(OC_CAP_SUMMARIZE);
#ifdef OC_STT
            if (g_stt && g_stt_engine) caps.names[caps.count++] = oc_slice_str(OC_CAP_STT);
#endif
            /* Calls, whenever the relay is up to carry them (REQ-150). */
            if (g_relay) {
                caps.names[caps.count++] = oc_slice_str(OC_CAP_CALLS);
                caps.names[caps.count++] = oc_slice_str(OC_CAP_CALLS_TCP);
            }
            /* Recording calls, where it is offered (CALLS.md §8). */
            if (recording_offered()) caps.names[caps.count++] = oc_slice_str(OC_CAP_CALL_RECORDING);
            caps.names[caps.count++] = oc_slice_str(OC_CAP_PDM);
            /* The export of a video message, when built in and turned on (ARCH-135). */
            if (g_export) caps.names[caps.count++] = oc_slice_str(OC_CAP_H264_EXPORT);
            /* Always: named so a client offers "Create a poll" only to a
             * daemon that can store one (REQ-225). */
            caps.names[caps.count++] = oc_slice_str(OC_CAP_POLLS);
            oc_encode_capabilities(&w, OC_PROTOCOL_VERSION, &caps);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;   /* dropped on the CAPABILITIES write */
        }

        /* Which voices read messages aloud (REQ-291/292). Always sent, empty when
         * read-aloud is not offered; whether it is offered is CAPABILITIES' to say. */
        {
            oc_tts_info ti;
            memset(&ti, 0, sizeof ti);
            ti.model_version = oc_slice_str("");
            ti.preview = oc_slice_str("");
#ifdef OC_TTS
            if (g_tts && g_tts_engine) {
                ti.model_version = oc_slice_str(g_tts_engine->version);
                ti.preview = oc_slice_str(g_tts_engine->preview ? g_tts_engine->preview : "");
                int n = g_tts_engine->voices;
                if (n > OC_TTS_VOICE_MAX) n = OC_TTS_VOICE_MAX;
                for (int i = 0; i < n; i++) {
                    const char *id = g_tts_engine->voice_id ? g_tts_engine->voice_id(i) : NULL;
                    const char *lb = g_tts_engine->voice_label ? g_tts_engine->voice_label(i) : NULL;
                    if (!id) break;
                    ti.voices[ti.count].id = oc_slice_str(id);
                    ti.voices[ti.count].label = oc_slice_str(lb ? lb : id);
                    /* Every voice of this engine speaks the engine's language;
                     * per-voice is where a multilingual engine would differ. */
                    ti.voices[ti.count].lang = oc_slice_str(g_tts_engine->lang ? g_tts_engine->lang : "");
                    ti.count++;
                }
            }
#endif
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_tts_info(&w, OC_PROTOCOL_VERSION, &ti);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;   /* dropped on the TTS_INFO write */
        }

        /* The recognizer, its language and the segment cap (REQ-298). Always
         * sent, empty when voice input is not offered -- CAPABILITIES says whether
         * it is. */
        {
            oc_stt_info si = { oc_slice_str(""), oc_slice_str(""), 0 };
#ifdef OC_STT
            if (g_stt && g_stt_engine) {
                si.model_version = oc_slice_str(g_stt_engine->version);
                si.lang = oc_slice_str(g_stt_engine->lang ? g_stt_engine->lang : "");
                si.max_segment_ms = (uint32_t)OC_STT_MAX_SECS * 1000u;
            }
#endif
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_stt_info(&w, OC_PROTOCOL_VERSION, &si);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;   /* dropped on the STT_INFO write */
        }

        /* A pause outlives the session that set it (REQ-278), so the client is
         * told at auth rather than only when it opens its notification
         * settings — otherwise a restart shows "not paused" to somebody who is. */
        {
            uint8_t sbuf[32]; oc_wbuf sw; oc_wbuf_init(&sw, sbuf, sizeof sbuf);
            oc_snooze sn = { r->snooze_until_ms };
            oc_encode_snooze(&sw, OC_PROTOCOL_VERSION, &sn);
            send_bytes(ep, conns, fd, sbuf, sw.len);
            if (!conns[fd]) break;
        }
        /* An owner or admin learns at once what the daemon has failed at
         * (REQ-263); nobody else is sent anything. */
        if (r->alerts_admin) {
            oc_alerts_summary sm = { r->alerts_unacked, r->alerts_current };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_alerts_summary(&w, OC_PROTOCOL_VERSION, &sm);
            send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;
        }
        /* The workspace's own profile fields, which every card and the profile
         * editor show. Always, empty when there are none: a client never has
         * to infer "none" from silence. */
        {
            oc_profile_field pf[OC_MAX_PROFILE_FIELDS];
            uint8_t npf = 0;
            for (size_t i = 0; i < r->n_pfd && npf < OC_MAX_PROFILE_FIELDS; i++, npf++) {
                pf[npf].field_id = r->pfd[i].id;
                pf[npf].kind     = r->pfd[i].kind;
                pf[npf].position = r->pfd[i].position;
                pf[npf].label    = oc_slice_str(r->pfd[i].label);
            }
            oc_profile_fields fl = { npf, pf };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_profile_fields(&w, OC_PROTOCOL_VERSION, &fl) == OC_OK)
                send_bytes(ep, conns, fd, g_enc, w.len);
            if (!conns[fd]) break;
        }
        /* Summaries made while they were away, not yet seen (REQ-310). */
        for (size_t i = 0; i < r->n_sum_notices && conns[fd]; i++) {
            const struct oc_sum_notice_row *sn = &r->sum_notices[i];
            oc_summary_ready rd = { sn->id, sn->channel_id, sn->scope, sn->status, sn->start_ms, sn->end_ms,
                                    sn->made_at_ms };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_summary_ready(&w, OC_PROTOCOL_VERSION, &rd) == OC_OK)
                send_bytes(ep, conns, fd, g_enc, w.len);
        }
        if (!conns[fd]) break;

        /* The calls running that this user was asked to, as Calls home lists
         * them (CALLS.md §1): one CALL_STATE each. */
        for (int i = 0; i < OC_MAX_CALLS && conns[fd]; i++) {
            const call_t *cl = &g_calls[i];
            if (!cl->call_id || !call_audience(cl, uid)) continue;
            uint8_t cbuf[1536];
            size_t clen = call_encode_state(cl, 0, cbuf, sizeof cbuf);
            if (clen) send_bytes(ep, conns, fd, cbuf, clen);
        }
        if (!conns[fd]) break;

        /* Its private DMs, and the invitations still open to it (PRIVATE-DM.md). */
        pdm_attach(ep, conns, conns[fd]);
        if (!conns[fd]) break;

        /* Presence (REQ-120): send the new client a snapshot of who is currently
         * online/away, then — if this is the user's first connection — announce
         * them online to everyone. */
        LIVE_EACH(li) {
            if (!conns[fd]) break;
            conn *v = g_live[li];
            /* Once per user: their first connection in the index speaks for all. */
            if (!v || !v->authed || v->user_id == uid || user_head(v->user_id) != v) continue;
            uint8_t pbuf[32]; size_t plen = 0;
            encode_presence(pbuf, sizeof pbuf, &plen, v->user_id, presence_of(conns, v->user_id),
                            dnd_of(conns, v->user_id));
            presence_send(ep, conns[fd], pbuf, plen);
        }
        int others = 0;
        for (conn *o = user_head(uid); o; o = o->u_next)
            if (o != conns[fd]) { others = 1; break; }
        if (!others) broadcast_presence(ep, conns, uid, OC_PRESENCE_ONLINE);
        break;
    }
    case OC_RES_AUTH_ERR: {
        /* Fatal, and meant: another try is on a new connection, which the
         * limiters and the unauthenticated timeout see afresh. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 1, { NULL, 0 }, oc_slice_str("auth failed") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        int fd = c->fd;
        send_bytes(ep, conns, fd, g_enc, w.len);
        if (conns[fd] == c) conn_close(ep, conns, fd);
        break;
    }
    case OC_RES_LOGOUT_OK: {
        /* The session is revoked; drop the connection (the client re-auths to
         * continue). Any queued output is discarded with the conn. Signing out
         * everywhere drops the user's other connections too (`revoked`). */
        conn *c = find_by_id(conns, r->conn_id);
        if (c) conn_close(ep, conns, c->fd);
        break;
    }
    case OC_RES_SEND_OK: {
        /* A send nobody asked for is one the scheduled sweep fired (ARCH-102):
         * ask for the next straight away, so a backlog drains at queue speed
         * instead of one per fifteen seconds. */
        if (r->conn_id == 0) g_sched_more = 1;
        conn *sender = find_by_id(conns, r->conn_id);
        if (sender) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_send_ack ack;
            memcpy(ack.idem, r->idem, OC_IDEM_LEN);
            ack.channel_id = r->channel_id;
            ack.message_id = r->message_id;
            ack.server_time = r->server_time;
            oc_encode_send_ack(&w, OC_PROTOCOL_VERSION, &ack);
            send_bytes(ep, conns, sender->fd, g_enc, w.len);
            /* And, to the SENDER ONLY, anyone they named who is not in this
             * channel (REQ-287). After the ack, because the message was accepted
             * — this is a consequence, not a failure — and to nobody else,
             * because it is about their action rather than the conversation. */
            if (r->unres.count && !r->duplicate) {
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                if (oc_encode_mention_unresolved(&w, OC_PROTOCOL_VERSION, &r->unres) == OC_OK)
                    send_bytes(ep, conns, sender->fd, g_enc, w.len);
                /* More than the notice names (a group, REQ-308): how many in all. */
                if (r->unres_total > r->unres.count && find_by_id(conns, r->conn_id)) {
                    oc_mention_unresolved_more um = { r->unres.channel_id, r->unres.message_id, r->unres_total };
                    oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                    if (oc_encode_mention_unresolved_more(&w, OC_PROTOCOL_VERSION, &um) == OC_OK)
                        send_bytes(ep, conns, sender->fd, g_enc, w.len);
                }
            }
        }
        if (!r->duplicate) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_slice body = { r->body, r->body_len };
            oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0} };
            broadcast_set_attach(&b, r->attach, r->n_attach);
            b.author_name = oc_slice_str(r->author_name ? r->author_name : "");
            b.via = oc_slice_str(r->via ? r->via : "");   /* an AI client's post (AUTH.md §8.13) */
            oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
            size_t blen = w.len;
            fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
            /* Offline mobile delivery (ARCH-85): hand the notify decision to the
             * push emitter — members minus author, level/DND-gated, off this
             * thread. Fire-and-forget; a no-op when push is unconfigured. */
            /* The forward reference, to the same members and right behind the
             * BROADCAST it describes (REQ-057). One entry at most here; the
             * array is shared with the replay so both read the same rows. */
            for (size_t i = 0; i < r->n_rfwd; i++) {
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                oc_forward fw = { r->rfwd[i].message_id, r->rfwd[i].channel_id,
                                  r->rfwd[i].src_channel, r->rfwd[i].src_message,
                                  r->rfwd[i].src_author,
                                  oc_slice_str(r->rfwd[i].excerpt ? r->rfwd[i].excerpt : ""),
                                  r->rfwd[i].n_attach,
                                  oc_slice_str(r->rfwd[i].attach_name ? r->rfwd[i].attach_name : ""),
                                  r->rfwd[i].src_action };
                if (oc_encode_forward(&w, OC_PROTOCOL_VERSION, &fw) != OC_OK) break;
                size_t flen = w.len;
                fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, flen);
            }
            fanout_actions(ep, conns, r);   /* REQ-058 */
            fanout_polls(ep, conns, r);     /* REQ-225 */
            fanout_todos(ep, conns, r);     /* a "/todo" message's list */
            if (demo_ok(OC_DL_PUSH, 0)) oc_push_notify(cur_push(), r->channel_id, r->author_id, r->message_id, 0);
            /* Link previews (REQ-222): queue this body's URLs for fetching.
             * Off the hot path — the fetch completes as an UNFURL_STORED
             * result later, or never. */
            if (!r->ch_e2e) unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
        }
#ifdef OC_STT
        stt_posted(ep, conns, r);
#endif
        break;
    }
    case OC_RES_SEND_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
#ifdef OC_STT
        if (stt_post_failed(ep, conns, c, r)) break;
#endif
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice ctx = { r->idem, OC_IDEM_LEN };
        oc_error e = { r->err_code, 0, ctx, oc_slice_str("send rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_DEVICE_TOKEN_OK:
    case OC_RES_DEVICE_TOKEN_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_device_token_ack ack = { (uint8_t)(r->type == OC_RES_DEVICE_TOKEN_OK ? 1 : 0), r->err_code };
        oc_encode_device_token_ack(&w, OC_PROTOCOL_VERSION, &ack);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_EDIT_OK: {
        /* Fan the edit out to every connected member (including the editor, whose
         * frame doubles as the confirmation) — same shape as a BROADCAST. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice body = { r->body, r->body_len };
        oc_msg_edited m = { r->message_id, r->channel_id, r->author_id, r->server_time, body };
        oc_encode_msg_edited(&w, OC_PROTOCOL_VERSION, &m);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        /* Whether the new body is an action, always -- an edit can unmake one
         * (REQ-058). */
        fanout_actions(ep, conns, r);
        /* The writer dropped the old body's unfurls; re-fetch for the new one
         * (REQ-222). The store step re-validates presence, so a URL the edit
         * removed cannot come back. */
        if (!r->ch_e2e) unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
        break;
    }
    case OC_RES_DELETE_OK: {
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_msg_deleted m = { r->message_id, r->channel_id, r->author_id, r->user_id, r->server_time };
        oc_encode_msg_deleted(&w, OC_PROTOCOL_VERSION, &m);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        fanout_thread_meta(ep, conns, r);   /* a reply's: its thread's repliers (REQ-060) */
        break;
    }
    case OC_RES_RESTORE_OK: {
        /* Back for every member: the message whole, replacing its tombstone. */
        oc_slice body = { r->body, r->body_len };
        oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0} };
        broadcast_set_attach(&b, r->attach, r->n_attach);
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_msg_restored(&w, OC_PROTOCOL_VERSION, &b) == OC_OK) {
            fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, w.len);
            fanout_actions(ep, conns, r);   /* the action came back with its body (REQ-058) */
            fanout_todos(ep, conns, r);     /* and a list with its message */
        }
        break;
    }
    case OC_RES_MESSAGE_MOVED: {
        /* To the readers of both channels, each once: the source's drop it, the
         * destination's read it back as they read any message (REQ-053). */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_message_moved m = { r->message_id, r->channel_id, r->move_to, r->parent_id, r->reply_count };
        if (oc_encode_message_moved(&w, OC_PROTOCOL_VERSION, &m) != OC_OK) break;
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        size_t k = 0;
        for (size_t i = 0; i < r->n_dest_members; i++) {
            int seen = 0;
            for (size_t s = 0; s < r->n_members && !seen; s++) seen = r->members[s] == r->dest_members[i];
            if (!seen) r->dest_members[k++] = r->dest_members[i];
        }
        fanout_members(ep, conns, r->dest_members, k, 0, g_enc, blen);
        break;
    }
    case OC_RES_MOVE_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str("move rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_EDIT_ERR:
    case OC_RES_RESTORE_ERR:
    case OC_RES_DELETE_ERR: {
        /* Non-fatal: report to the requester with the offending message_id in
         * `context` (8 bytes, big-endian) so the client can correlate. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str("edit/delete rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_CHANNEL_INFO: {
        if (r->pdm_open) { pdm_opened(ep, conns, r); break; }
        /* One filler for all three sends below. Designated, not positional: adding
         * `n_peers`/`peers` for group DMs (REQ-056) to the middle of a positional
         * initializer is how the notify-prefs frame silently sent its entry count as
         * the new field earlier today. */
        #define CHINFO(dst, peer, joined_flag) do {                                  \
            memset(&(dst), 0, sizeof (dst));                                         \
            (dst).channel_id = r->channel_id;                                        \
            (dst).kind       = r->ch_kind;                                           \
            (dst).name       = oc_slice_str(r->ch_name ? r->ch_name : "");           \
            (dst).is_public  = r->ch_is_public;                                      \
            (dst).joined     = (joined_flag);                                        \
            (dst).created_at = r->ch_created_at;                                     \
            (dst).peer_id    = (peer);                                               \
            (dst).topic      = oc_slice_str(r->ch_topic ? r->ch_topic : "");         \
            (dst).archived   = r->ch_archived;                                       \
            (dst).n_peers    = r->n_ch_peers;                                        \
            (dst).e2e        = r->ch_e2e;                                            \
            for (uint16_t pi = 0; pi < r->n_ch_peers; pi++)                          \
                (dst).peers[pi] = r->ch_peers[pi];                                   \
            (dst).creator_id = r->ch_creator;                                        \
            for (uint16_t mi = 0; mi < r->n_ch_managers &&                           \
                                  mi < OC_MAX_CHANNEL_MANAGERS; mi++)                \
                (dst).managers[(dst).n_managers++] = r->ch_managers[mi];             \
        } while (0)
        /* Ack the actor with the channel's state. For a DM, peer_id is the other
         * participant (from the actor's view). */
        conn *c = find_by_id(conns, r->conn_id);
        uint64_t actor = c ? c->user_id : 0;
        if (c) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_channel_info ci; CHINFO(ci, r->ch_peer, r->ch_joined);
            oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        /* An UPDATE_CHANNEL (ARCH-93) changes what EVERY member's sidebar should
         * say, so its CHANNEL_INFO fans out rather than only acking the actor. */
        if (r->ch_fanout) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_channel_info ci; CHINFO(ci, 0, 1);
            oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci);
            size_t len = w.len;
            fanout_members(ep, conns, r->members, r->n_members, actor, g_enc, len);
        }
        /* Push the (now-member) channel to the target: an INVITE (regular channel)
         * or the peer of a new DM. For a DM the peer, from the target's view, is
         * the actor. */
        if (r->push_user_id) {
            uint64_t push_peer = (r->ch_kind == OC_CHANNEL_KIND_DM) ? actor : 0;
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_channel_info ci; CHINFO(ci, push_peer, 1);
            oc_encode_channel_info(&w, OC_PROTOCOL_VERSION, &ci);
            size_t len = w.len;
            send_to_user(ep, conns, r->push_user_id, 0, g_enc, len);
        }
        /* A channel's groups go beside its CHANNEL_INFO, to the same people
         * (REQ-309), none included, so a client never holds one without the
         * other. */
        if (r->ch_kind == OC_CHANNEL_KIND) {
            uint8_t gbuf[16 + 8 * OC_MAX_CHANNEL_GROUPS];
            size_t gl = encode_channel_groups(gbuf, sizeof gbuf, r->channel_id, r->ch_groups, r->n_ch_groups);
            if (gl) {
                if (c && find_by_id(conns, r->conn_id)) send_bytes(ep, conns, c->fd, gbuf, gl);
                if (r->ch_fanout) fanout_members(ep, conns, r->members, r->n_members, actor, gbuf, gl);
                if (r->push_user_id) send_to_user(ep, conns, r->push_user_id, 0, gbuf, gl);
            }
        }
        deliver_membership(ep, conns, r);
        break;
    }
    case OC_RES_CHANNEL_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->channel_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        /* Name the actual problem. "channel op rejected" told a user nothing
         * they could act on, and REQ-263 is about failures being legible. */
        const char *why =
            r->err_code == OC_ERR_CHANNEL_EXISTS   ? "a channel with that name already exists"
          : r->err_code == OC_ERR_INVALID_CHANNEL  ? "that channel name is not valid"
          : r->err_code == OC_ERR_UNKNOWN_CHANNEL  ? "no such channel"
          : r->err_code == OC_ERR_NOT_A_MEMBER     ? "you are not a member of that channel"
          : r->err_code == OC_ERR_FORBIDDEN        ? "you do not have permission to do that"
          : r->err_code == OC_ERR_MEMBER_VIA_GROUP ? "in this channel through a group: that group keeps them in"
          : r->err_code == OC_ERR_UNKNOWN_GROUP    ? "no such group"
          : r->err_code == OC_ERR_INVALID_GROUP    ? "this channel already has as many groups as it can"
          :                                          "channel op rejected";
        oc_error e = { r->err_code, 0, cs, oc_slice_str(why) };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_CHANNEL_LIST: {
        /* PAGED: as many CHANNEL_LIST frames as the list takes. It used to be one
         * frame capped at 512 entries by a comment promising that kept it inside
         * the wire limit -- which it did not: 512 entries at their field caps run
         * to several times OC_MAX_FRAME_SIZE. The encode failed, its result was
         * ignored, and the half-written frame went out with no length, so a
         * large workspace desynchronised every client on connect. And a client
         * keeps OC_CHANNEL_LIST_PAGE entries of a frame, so even a list that fit
         * lost everything past that without a word.
         *
         * Each page takes at most OC_CHANNEL_LIST_PAGE entries, and fewer when
         * that many would not fit the frame: it halves until the encode is
         * accepted. Halving from a page that failed converges in a few tries,
         * and a single entry always fits -- its fields are all capped, and far
         * below the frame. An empty list is still one frame, because a client
         * learns "you are in nothing" from it. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        size_t total = r->n_chlist, at = 0;
        oc_channel_list_entry *ents = total ? malloc(
            (total < OC_CHANNEL_LIST_PAGE ? total : OC_CHANNEL_LIST_PAGE) * sizeof *ents) : NULL;
        if (total && !ents) total = 0;
        do {
            size_t want = total - at;
            if (want > OC_CHANNEL_LIST_PAGE) want = OC_CHANNEL_LIST_PAGE;
            for (size_t k = 0; k < want; k++) {
                const oc_channel_row *cr = &r->chlist[at + k];
                oc_channel_list_entry *e = &ents[k];
                e->channel_id = cr->channel_id;
                e->name = oc_slice_str(cr->name ? cr->name : "");
                e->is_public = cr->is_public;
                e->joined = cr->joined;
                e->kind = cr->kind;
                e->last_message_at = cr->last_message_at;
                e->unread = cr->unread;
                e->peer_id = cr->peer_id;
                e->topic = oc_slice_str(cr->topic ? cr->topic : "");
                e->archived = cr->archived;
                e->created_at = cr->created_at;
                e->preview = oc_slice_str(cr->preview ? cr->preview : "");
                e->preview_author = cr->preview_author;
                e->preview_action = cr->preview_action;
                e->e2e = cr->e2e;
                e->n_peers = cr->n_peers;                     /* REQ-056 */
                for (uint16_t q = 0; q < cr->n_peers; q++) e->peers[q] = cr->peers[q];
            }
            size_t fit = want;
            oc_result er;
            for (;;) {
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                oc_channel_list cl = { (uint16_t)fit, ents };
                er = oc_encode_channel_list(&w, OC_PROTOCOL_VERSION, &cl);
                if (er == OC_OK || fit <= 1) break;
                fit /= 2;
            }
            if (er != OC_OK) {
                /* One entry that does not fit is not reachable with the field
                 * caps as they are; skip it rather than stall the list on it. */
                at += 1;
                continue;
            }
            send_bytes(ep, conns, c->fd, g_enc, w.len);
            at += fit;
        } while (at < total);
        free(ents);
        /* And each channel's groups (REQ-309), none included, as beside every
         * CHANNEL_INFO. */
        for (size_t k = 0; k < r->n_chlist && find_by_id(conns, r->conn_id); k++) {
            if (r->chlist[k].kind != OC_CHANNEL_KIND) continue;
            uint8_t gbuf[16 + 8 * OC_MAX_CHANNEL_GROUPS];
            size_t gl = encode_channel_groups(gbuf, sizeof gbuf, r->chlist[k].channel_id,
                                              r->chlist[k].groups, r->chlist[k].n_groups);
            if (gl) send_bytes(ep, conns, c->fd, gbuf, gl);
        }
        break;
    }
    case OC_RES_USER_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        send_bytes(ep, conns, c->fd, g_enc, encode_user_list(r));
        break;
    }
    case OC_RES_INVITE_OK: {
        /* The invite is committed; its mail is reported whether or not the
         * inviter is still connected, and never holds up the reply. */
        if (r->invite_email && r->invite_id[0] && demo_ok(OC_DL_MAIL, 0))
            oc_invite_mail_report(__atomic_load_n(&g_invite_mail, __ATOMIC_ACQUIRE),
                                  r->invite_id, r->invite_email, r->session_expiry / 1000u);
        /* One central asked for: made, so central stops offering it. */
        if (r->central_id[0]) {
            oc_central_invites_outcome(__atomic_load_n(&g_central_invites, __ATOMIC_ACQUIRE),
                                       r->central_id, 1, NULL);
            return;
        }
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        char tokhex[2 * OC_INVITE_TOKEN_LEN + 1];
        hex_encode(r->session_token, OC_INVITE_TOKEN_LEN, tokhex);
        oc_slice tok = { (const uint8_t *)tokhex, strlen(tokhex) };
        oc_invite_created ic = { tok, r->role, r->session_expiry, r->invite_uses };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_invite_created(&w, OC_PROTOCOL_VERSION, &ic);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_CREDENTIAL_RESET: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_credential_reset cr = { r->user_id, { r->body, r->body_len } };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_credential_reset(&w, OC_PROTOCOL_VERSION, &cr) == OC_OK)
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_INVITE_ERR:
    case OC_RES_SETROLE_ERR:
    case OC_RES_USER_ERR: {
        /* One central asked for and refused: central hears why, and stops offering it. */
        if (r->type == OC_RES_INVITE_ERR && r->central_id[0]) {
            oc_central_invites_outcome(__atomic_load_n(&g_central_invites, __ATOMIC_ACQUIRE),
                                       r->central_id, 0, r->central_why ? r->central_why : "refused");
            return;
        }
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        const char *why = r->err_code == OC_ERR_INVITE_UNREDEEMABLE
            ? "this workspace signs nobody in by email address, so an invitation to one "
              "could never be used; invite with a token instead"
            : "admin op rejected";
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str(why) };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_SETROLE_OK: {
        /* Ack the actor and push the new role to the affected user's live conns
         * (so their client updates its capabilities immediately). */
        oc_user_updated m = { r->user_id, r->role, 0 };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_user_updated(&w, OC_PROTOCOL_VERSION, &m);
        size_t len = w.len;
        conn *actor = find_by_id(conns, r->conn_id);
        if (actor) send_bytes(ep, conns, actor->fd, g_enc, len);
        send_to_user(ep, conns, r->user_id, 0, g_enc, len);
        break;
    }
    case OC_RES_USER_UPDATED: {
        /* A role change, a removal (disabled=1) or a return: the removed user's
         * live connections hear it and are dropped (they cannot re-authenticate),
         * then every connection is told, the actor's ack among them, so every
         * roster shows the person as they now are -- deactivated, for a removal. */
        oc_user_updated m = { r->user_id, r->role, r->disabled };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_user_updated(&w, OC_PROTOCOL_VERSION, &m);
        size_t len = w.len;
        if (r->disabled)
            for (conn *t = user_head(r->user_id), *next; t; t = next) {
                next = t->u_next;
                int tfd = t->fd;
                send_bytes(ep, conns, tfd, g_enc, len);
                if (conns[tfd]) conn_close(ep, conns, tfd);
            }
        send_to_all_authed(ep, conns, g_enc, len);
        /* Brought back: the actor gets the link that gives them a password. */
        conn *actor = find_by_id(conns, r->conn_id);
        if (actor && !r->disabled && r->body && r->body_len) {
            oc_credential_reset cr = { r->user_id, { r->body, r->body_len } };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_credential_reset(&w, OC_PROTOCOL_VERSION, &cr) == OC_OK)
                send_bytes(ep, conns, actor->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_REACTION_OK: {
        /* Fan the reaction change out to every connected member (REQ-070/071). */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_reaction_updated m = { r->message_id, r->channel_id, r->user_id,
                                  oc_slice_str(r->emoji ? r->emoji : ""),
                                  r->react_op, r->react_count };
        oc_encode_reaction_updated(&w, OC_PROTOCOL_VERSION, &m);
        size_t len = w.len;
        if (!r->n_react_adj) {
            fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, len);
            break;
        }
        /* Someone here has muted a reactor (SET_USER_MUTE): they are sent the count
         * without that person's reactions, everyone else the count as it is. */
        uint64_t *rest = malloc((r->n_members ? r->n_members : 1) * sizeof *rest);
        size_t nrest = 0;
        for (size_t i = 0; rest && i < r->n_members; i++) {
            int adj = 0;
            for (size_t k = 0; k < r->n_react_adj; k++)
                if (r->react_adj_user[k] == r->members[i]) { adj = 1; break; }
            if (!adj) rest[nrest++] = r->members[i];
        }
        fanout_members(ep, conns, rest ? rest : r->members, rest ? nrest : r->n_members, 0, g_enc, len);
        free(rest);
        for (size_t k = 0; k < r->n_react_adj; k++) {
            int member = 0;
            for (size_t i = 0; i < r->n_members; i++) if (r->members[i] == r->react_adj_user[k]) { member = 1; break; }
            if (!member) continue;
            oc_reaction_updated mk = m;
            mk.count = r->react_count > r->react_adj_minus[k] ? r->react_count - r->react_adj_minus[k] : 0;
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_reaction_updated(&w, OC_PROTOCOL_VERSION, &mk);
            for (conn *c = user_head(r->react_adj_user[k]), *next; c; c = next) {
                next = c->u_next;
                if (g_fan_only && !pdm_conn_bound(g_fan_only, c->conn_id)) continue;
                send_bytes(ep, conns, c->fd, g_enc, w.len);
            }
        }
        break;
    }
    case OC_RES_REACTION_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str("reaction rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_REACTIONS: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        size_t n = r->n_rlist > OC_REACTION_LIST_MAX ? OC_REACTION_LIST_MAX : r->n_rlist;
        oc_reaction_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
        if (n && !ents) n = 0;
        for (size_t i = 0; i < n; i++) {
            ents[i].emoji = oc_slice_str(r->rlist[i].emoji ? r->rlist[i].emoji : "");
            ents[i].user_id = r->rlist[i].user_id;
        }
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_reactions rr = { r->message_id, (uint16_t)n, ents };
        oc_encode_reactions(&w, OC_PROTOCOL_VERSION, &rr);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        free(ents);
        break;
    }
    case OC_RES_POLL: {
        /* A vote (REQ-225): the tally to everyone in the conversation, and to
         * the voter's own connections their selection too, so each of their
         * devices shows what they picked. Nothing else: a vote notifies no
         * one, as a reaction does not. */
        if (!r->n_rpoll) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (!encode_poll_entry(&w, &r->rpoll[0], 0)) break;
        fanout_members(ep, conns, r->members, r->n_members, r->user_id, g_enc, w.len);
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (!encode_poll_entry(&w, &r->rpoll[0], 1)) break;
        send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        break;
    }
    case OC_RES_POLL_EDITED:
        /* The author changed it: the new definition to the conversation, each
         * member keeping the selection they had (REQ-225). */
        fanout_polls(ep, conns, r);
        break;
    case OC_RES_TODO:
        /* A list changed: its whole state to the conversation. */
        fanout_todos(ep, conns, r);
        break;
    case OC_RES_TODO_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str("to-do change refused") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_POLL_VOTERS: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        size_t n = r->n_pvoters > OC_POLL_VOTERS_MAX ? OC_POLL_VOTERS_MAX : r->n_pvoters;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_poll_voters(&w, OC_PROTOCOL_VERSION, r->message_id, r->pvoters, (uint16_t)n) == OC_OK)
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_POLL_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str(oc_error_text(r->err_code)) };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_PIN_OK: {
        /* A pin is channel state, so every connected member learns of it —
         * the same fan-out shape as a reaction (REQ-230). */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_pin_updated m = { r->message_id, r->channel_id, r->user_id,
                             r->pin_op, r->pinned_at };
        oc_encode_pin_updated(&w, OC_PROTOCOL_VERSION, &m);
        size_t len = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, len);
        break;
    }
    case OC_RES_PIN_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice cs = { ctx, sizeof ctx };
        oc_error e = { r->err_code, 0, cs, oc_slice_str("pin rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_PINS: {
        /* Stream each pinned message, then the terminator — the LIST_THREAD
         * shape, chosen because each body needs its own frame. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_plist && conns[c->fd]; i++) {
            const oc_pin_row *pr = &r->plist[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_pinned_msg pm = { pr->message_id, r->channel_id, pr->author_id,
                                 pr->created_at_ms, pr->pinned_by, pr->pinned_at,
                                 oc_slice_str(pr->body ? pr->body : ""),
                                 oc_slice_str(pr->attach_name ? pr->attach_name : ""), pr->action };
            oc_encode_pinned_msg(&w, OC_PROTOCOL_VERSION, &pm);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_pins term = { r->channel_id, (uint32_t)r->n_plist };
        oc_encode_pins(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_MEDIA_OK: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_attach_media_ok mo = { r->attachment_id };
        oc_encode_attach_media_ok(&w, OC_PROTOCOL_VERSION, &mo);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_MEDIA_ERR: {
        /* An ordinary ERROR, not a transfer error: both uploads have finished,
         * and nothing about this refusal touches the connection's transfer. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice none = { NULL, 0 };
        oc_error e = { r->err_code, 0, none, oc_slice_str("video message refused") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_SAVED_OK: {
        /* Private: to the actor's own connections and nobody else's, so a
         * reminder set on one device shows on the others (REQ-283). */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_saved_updated su = { r->message_id, r->save_op, r->saved_at, r->remind_at };
        oc_encode_saved_updated(&w, OC_PROTOCOL_VERSION, &su);
        size_t len = w.len;
        if (!r->user_id) {
            conn *c = find_by_id(conns, r->conn_id);
            if (c) send_bytes(ep, conns, c->fd, g_enc, len);
            break;
        }
        for (conn *t = user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            send_bytes(ep, conns, t->fd, g_enc, len);
        }
        break;
    }
    case OC_RES_REMINDER_DUE: {
        /* A reminder come due (REQ-283): the owner's connections hear it as an
         * activity entry of its own kind, and their devices are woken through
         * push as for a mention, so a pause or quiet hours hold it back. */
        if (!r->user_id) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_activity_entry ae = { OC_ACT_REMINDER, r->message_id, r->channel_id, 0, r->server_time,
                                 { NULL, 0 }, 0 };
        if (oc_encode_activity_entry(&w, OC_PROTOCOL_VERSION, &ae) != OC_OK) break;
        size_t len = w.len;
        for (conn *t = user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            send_bytes(ep, conns, t->fd, g_enc, len);
        }
        if (demo_ok(OC_DL_PUSH, 0)) oc_push_notify_reminder(cur_push(), r->channel_id, r->user_id);
        break;
    }
    case OC_RES_COLLAPSED: {
        /* The person's own set, so every device of theirs shows it; nobody
         * else hears of it. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_set_collapsed sc = { r->message_id, r->save_op };
        oc_encode_collapsed_updated(&w, OC_PROTOCOL_VERSION, &sc);
        size_t len = w.len;
        for (conn *t = user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            send_bytes(ep, conns, t->fd, g_enc, len);
        }
        break;
    }
    case OC_RES_SAVED_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_slist && conns[c->fd]; i++) {
            const oc_saved_row *sr = &r->slist[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_saved_msg sm = { sr->message_id, sr->channel_id, sr->author_id,
                                sr->created_at, sr->saved_at,
                                oc_slice_str(sr->body ? sr->body : ""),
                                oc_slice_str(sr->attach_name ? sr->attach_name : ""), sr->action,
                                sr->remind_at };
            oc_encode_saved_msg(&w, OC_PROTOCOL_VERSION, &sm);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_saved term = { (uint32_t)r->n_slist };
        oc_encode_saved(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_ACTIVITY: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_alist && conns[c->fd]; i++) {
            const oc_activity_row *ar = &r->alist[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_activity_entry ae = { ar->kind, ar->message_id, ar->channel_id,
                                     ar->actor_id, ar->at,
                                     oc_slice_str(ar->text ? ar->text : ""), ar->action };
            oc_encode_activity_entry(&w, OC_PROTOCOL_VERSION, &ae);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_activity term = { (uint32_t)r->n_alist, r->activity_seen };
        oc_encode_activity(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_MEMBER_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_cmlist && conns[c->fd]; i++) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_member_entry me = { r->channel_id, r->cmlist[i].user_id,
                                   r->cmlist[i].role, r->cmlist[i].joined_at };
            oc_encode_member_entry(&w, OC_PROTOCOL_VERSION, &me);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_members term = { r->channel_id, (uint32_t)r->n_cmlist };
        oc_encode_members(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        /* Then who is in only through a group (REQ-309): whom leave and remove
         * refuse, and whom the roster marks. */
        if (!conns[c->fd]) break;
        {
            uint64_t *via = r->n_cmlist ? malloc(r->n_cmlist * sizeof *via) : NULL;
            uint16_t nv = 0;
            for (size_t i = 0; via && i < r->n_cmlist; i++)
                if (r->cmlist[i].only_via_group) via[nv++] = r->cmlist[i].user_id;
            oc_channel_via_group cv = { r->channel_id, nv, via };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_channel_via_group(&w, OC_PROTOCOL_VERSION, &cv) == OC_OK)
                send_bytes(ep, conns, c->fd, g_enc, w.len);
            free(via);
        }
        break;
    }
    case OC_RES_FILE_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_flist && conns[c->fd]; i++) {
            const oc_file_row *fr = &r->flist[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_file_entry fe = { fr->id, fr->channel_id, fr->message_id, fr->uploader_id,
                                 fr->size, fr->created_at, fr->reclaimed,
                                 oc_slice_str(fr->filename ? fr->filename : ""),
                                 oc_slice_str(fr->mime ? fr->mime : ""),
                                 fr->media_kind, fr->duration_ms };
            oc_encode_file_entry(&w, OC_PROTOCOL_VERSION, &fe);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_files term = { r->channel_id, (uint32_t)r->n_flist, r->flist_more };
        oc_encode_files(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_CHANNEL_DESCRIPTION: {
        /* The asker always; with ch_fanout, every other connected member too --
         * the same split CHANNEL_INFO makes for UPDATE_CHANNEL (ARCH-93). */
        conn *c = find_by_id(conns, r->conn_id);
        uint64_t actor = c ? c->user_id : 0;
        oc_channel_description cd = {
            r->channel_id, { r->body, r->body ? r->body_len : 0 } };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_channel_description(&w, OC_PROTOCOL_VERSION, &cd) != OC_OK) break;
        size_t len = w.len;
        if (c) send_bytes(ep, conns, c->fd, g_enc, len);
        if (r->ch_fanout)
            fanout_members(ep, conns, r->members, r->n_members, actor, g_enc, len);
        break;
    }
    case OC_RES_FOUND_AT_TIME: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_found_at_time f = { r->channel_id, r->parent_id, r->message_id, r->server_time, r->found_exact };
        if (oc_encode_found_at_time(&w, OC_PROTOCOL_VERSION, &f) == OC_OK)
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_LIST_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice none = { NULL, 0 };
        oc_error e = { r->err_code, 0, none, oc_slice_str("listing refused") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_REPLY_OK: {
        /* Ack the sender; then, unless it was an idempotent replay, fan the reply
         * out as a THREAD_REPLY (never to the main scroll, REQ-060). */
        /* A reply nobody asked for is a scheduled one: drain the backlog, as
         * SEND_OK does. */
        if (r->conn_id == 0) g_sched_more = 1;
        conn *sender = find_by_id(conns, r->conn_id);
        if (sender) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_send_ack ack;
            memcpy(ack.idem, r->idem, OC_IDEM_LEN);
            ack.channel_id = r->channel_id;
            ack.message_id = r->message_id;
            ack.server_time = r->server_time;
            oc_encode_send_ack(&w, OC_PROTOCOL_VERSION, &ack);
            send_bytes(ep, conns, sender->fd, g_enc, w.len);
        }
        if (!r->duplicate) {
            /* `participant` is per-RECIPIENT (REQ-061, ARCH-104) — the only
             * field on a fan-out frame that is. It is a boolean, so the frame
             * is encoded twice rather than once per member: two encodes for a
             * channel of any size, and the loop below picks the one that
             * matches. Designated initialisers, because a positional list over
             * a struct that just grew a field shifts every later value with no
             * compiler error at all. */
            oc_slice body = { r->body, r->body_len };
            oc_thread_reply tr = { .message_id  = r->message_id,
                                   .channel_id  = r->channel_id,
                                   .parent_id   = r->parent_id,
                                   .author_id   = r->author_id,
                                   .server_time = r->server_time,
                                   .reply_count = r->reply_count,
                                   .participant = 0,
                                   .body        = body,
                                   .broadcast_stored = r->broadcast_stored,    /* REQ-221 */
                                   /* Also in the channel (REQ-062): this one frame
                                    * says so, to every member, so a client shows
                                    * the reply once, in both places. */
                                   .also_channel = r->also_channel,
                                   .via = oc_slice_str(r->via ? r->via : "") };
            tr.n_attach = fill_attach_entries(tr.attach, r->attach, r->n_attach);

            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_thread_reply(&w, OC_PROTOCOL_VERSION, &tr);
            size_t out_len = w.len;

            oc_wbuf pw;
            oc_wbuf_init(&pw, g_enc_participant, OC_MAX_FRAME_SIZE);
            tr.participant = 1;
            oc_encode_thread_reply(&pw, OC_PROTOCOL_VERSION, &tr);
            size_t in_len = pw.len;

            uint64_t gen = ++g_fan_gen;
            for (size_t idx = 0; idx < r->n_members; idx++)
                for (conn *c = user_head(r->members[idx]), *next; c; c = next) {
                    next = c->u_next;
                    if (c->fan_gen == gen) continue;
                    c->fan_gen = gen;
                    /* No flags means the participation lookup could not
                     * allocate: treat everyone as outside the thread, so the
                     * failure costs a toast rather than inventing one. */
                    int in_thread = r->member_participant && r->member_participant[idx];
                    if (in_thread) send_bytes(ep, conns, c->fd, g_enc_participant, in_len);
                    else           send_bytes(ep, conns, c->fd, g_enc,   out_len);
                }
            fanout_actions(ep, conns, r);   /* REQ-058 */
            fanout_polls(ep, conns, r);     /* REQ-225 */
            fanout_todos(ep, conns, r);
            fanout_thread_meta(ep, conns, r);   /* the parent's count and repliers (REQ-060) */
            /* And the notify decision, which a reply never produced at all
             * (REQ-061): the root goes with it, so the emitter can notify the
             * thread's PARTICIPANTS and not merely whoever the channel level
             * would have caught. Fire-and-forget beside the send path's own
             * call, and a no-op when push is unconfigured. */
            if (demo_ok(OC_DL_PUSH, 0)) oc_push_notify(cur_push(), r->channel_id, r->author_id, r->message_id,
                           r->parent_id);
            /* A reply's URLs unfurl like any other body's (REQ-222). */
            if (!r->ch_e2e) unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
        }
#ifdef OC_STT
        stt_posted(ep, conns, r);
#endif
        break;
    }
    case OC_RES_REPLY_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
#ifdef OC_STT
        if (stt_post_failed(ep, conns, c, r)) break;
#endif
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice ctx = { r->idem, OC_IDEM_LEN };
        oc_error e = { r->err_code, 0, ctx, oc_slice_str("reply rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_THREAD: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        if (r->err_code) {
            uint8_t ctx[8];
            for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->parent_id >> (56 - 8 * i));
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_slice cs = { ctx, sizeof ctx };
            oc_error e = { r->err_code, 0, cs, oc_slice_str("thread unavailable") };
            oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
            break;
        }
        /* Stream each reply as a self-framed THREAD_REPLY (a 64KB body is fine),
         * then close with the THREAD terminator (like BACKFILL_DONE). */
        int fd = c->fd;
        /* One recipient — the caller — so participation is asked once. It is
         * the TRUE answer: a replay reports who is in the thread just as the
         * live fan-out does, and the client suppresses its own toasts for
         * history it asked for. Reporting 0 here to stop the toasts would make
         * the byte mean something different depending on the path, which is
         * how the two copies of the rule drifted the first time. */
        int in_thread = r->list_participant;
        for (size_t i = 0; i < r->n_thread && conns[fd]; i++) {
            oc_replay_msg *m = &r->thread[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_slice body = { m->body, m->body_len };
            oc_thread_reply tr = { .message_id  = m->message_id,
                                   .channel_id  = m->channel_id,
                                   .parent_id   = r->parent_id,
                                   .author_id   = m->author_id,
                                   .server_time = m->server_time,
                                   .reply_count = (uint32_t)r->n_thread,
                                   .participant = (uint8_t)(in_thread != 0),
                                   .body        = body,
                                   .broadcast_stored = m->broadcast_stored,   /* REQ-221 */
                                   .via = oc_slice_str(m->via ? m->via : "") };
            tr.n_attach = fill_attach_entries(tr.attach, m->attach, m->n_attach);
            oc_encode_thread_reply(&w, OC_PROTOCOL_VERSION, &tr);
            send_bytes(ep, conns, fd, g_enc, w.len);
        }
        /* The replies' actions, before the terminator, so a client has them by
         * the time it is told the thread is complete (REQ-058). */
        for (size_t i = 0; i < r->n_ract && conns[fd]; i++) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (encode_action_entry(&w, &r->ract[i])) send_bytes(ep, conns, fd, g_enc, w.len);
        }
        /* And their polls, with the asker's own selection (REQ-225). */
        for (size_t i = 0; i < r->n_rpoll && conns[fd]; i++) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (encode_poll_entry(&w, &r->rpoll[i], 1)) send_bytes(ep, conns, fd, g_enc, w.len);
        }
        /* And their to-do lists. */
        for (size_t i = 0; i < r->n_rtodo && conns[fd]; i++) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (encode_todo_entry(&w, &r->rtodo[i])) send_bytes(ep, conns, fd, g_enc, w.len);
        }
        if (!conns[fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_thread th = { r->parent_id, (uint32_t)r->n_thread, r->truncated };
        oc_encode_thread(&w, OC_PROTOCOL_VERSION, &th);
        send_bytes(ep, conns, fd, g_enc, w.len);
        break;
    }
    case OC_RES_SEARCH: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        size_t n = r->n_search;   /* already bounded by OC_SEARCH_MAX */
        oc_search_result_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
        if (n && !ents) n = 0;
        for (size_t i = 0; i < n; i++) {
            ents[i].message_id = r->search[i].message_id;
            ents[i].channel_id = r->search[i].channel_id;
            ents[i].author_id = r->search[i].author_id;
            ents[i].server_time = r->search[i].server_time;
            ents[i].snippet.ptr = r->search[i].body;
            ents[i].snippet.len = r->search[i].body_len;
            ents[i].action = r->search[i].action;   /* REQ-058 */
            ents[i].rank = r->search[i].rank;
            ents[i].call_id = r->search[i].call_line ? r->search[i].call_id : 0;   /* a transcript's line */
            ents[i].line_id = r->search[i].call_line;
        }
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        /* A result that is a to-do list carries its state, ahead of the
         * results, so a client has it by the time it shows them. */
        for (size_t i = 0; i < r->n_rtodo && conns[c->fd]; i++) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (encode_todo_entry(&w, &r->rtodo[i])) send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) { free(ents); break; }
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_search_results sr = { (uint16_t)n, ents, r->truncated };
        oc_encode_search_results(&w, OC_PROTOCOL_VERSION, &sr);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        free(ents);
        break;
    }
    case OC_RES_TYPING: {
        /* Relay to every connected member except the typer (REQ-121). Members is
         * empty if the typer couldn't read the channel, so nothing leaks. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_typing_update tu = { r->channel_id, r->author_id, r->parent_id };
        oc_encode_typing_update(&w, OC_PROTOCOL_VERSION, &tu);
        size_t len = w.len;
        fanout_members(ep, conns, r->members, r->n_members, r->author_id, g_enc, len);
        break;
    }
    case OC_RES_ATTACH_CREATED: {
        /* UPLOAD_BEGIN accepted: open the blob sink and tell the client to stream
         * (REQ-140, ARCH-69). The blob bytes never came near the writer thread. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_UP_AWAIT_CREATE) break;   /* cancelled, or another's */
        /* Opening an S3 object is a connect + TLS handshake, so it goes to the
         * pool; UPLOAD_READY is sent when it completes. */
        oc_xfer_job *j = oc_xfer_job_new(OC_XFER_OPEN_W, c->conn_id);
        if (!j || !(j->key = strdup(r->storage_key ? r->storage_key : ""))) {
            oc_xfer_job_free(j);
            int fd = c->fd;
            send_transfer_error(c, r->attachment_id, OC_ERR_INTERNAL);
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
            break;
        }
        j->size_hint = r->att_size;
        j->attachment_id = r->attachment_id;
        x->attachment_id = r->attachment_id;
        x->declared_size = r->att_size;
        x->received = 0;
        x->next_seq = 0;
        x->state = XFER_UP_AWAIT_OPEN;
        x->in_flight = 1;
        oc_xferpool_submit(g_xfers, j);
        update_interest(ep, c);
        break;
    }
    case OC_RES_ATTACH_OK: {
        /* UPLOAD_END finalized: confirm with the digest computed while streaming. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_UP_AWAIT_FINAL) break;
        int fd = c->fd;
        oc_upload_ok ok = { x->attachment_id, r->att_size, { x->digest, 32 } };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_upload_ok(&w, OC_PROTOCOL_VERSION, &ok);
        preview_submit(x->attachment_id, r->storage_key, r->mime);
        xfer_reset(x);
        send_bytes(ep, conns, fd, g_enc, w.len);
        break;
    }
    case OC_RES_PREVIEW_STORED:
        /* The attachment went while its previews were made: their bytes go too. */
        for (int i = 0; i < 2; i++) {
            if (!r->pv_drop[i]) continue;
            oc_xfer_job *dj = oc_xfer_job_new(OC_XFER_DELETE, 0);
            if (dj && (dj->key = strdup(r->pv_drop[i]))) oc_xferpool_submit(g_xfers, dj);
            else oc_xfer_job_free(dj);
        }
        break;
    case OC_RES_PREVIEW_META: {
        /* PREVIEW_BEGIN authorized and the rung there: open it and stream it as
         * a download is, on the preview's own frames. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->preview) break;
        free(x->dl_mime);
        x->dl_mime = strdup(r->pv_mime ? r->pv_mime : "");
        x->pv_w = r->pv_w;
        x->pv_h = r->pv_h;
        oc_xfer_job *j = oc_xfer_job_new(OC_XFER_OPEN_R, c->conn_id);
        if (!j || !x->dl_mime || !(j->key = strdup(r->pv_key ? r->pv_key : ""))) {
            oc_xfer_job_free(j);
            int fd = c->fd;
            send_transfer_error(c, r->attachment_id, OC_ERR_INTERNAL);   /* resets the transfer */
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
            break;
        }
        j->attachment_id = r->attachment_id;
        x->remaining = r->pv_size;
        x->next_seq = 0;
        x->state = XFER_DOWN_AWAIT_OPEN;
        x->in_flight = 1;
        oc_xferpool_submit(g_xfers, j);
        update_interest(ep, c);
        /* Served: the last of its kind to be reclaimed. */
        oc_job *tj = oc_job_new(OC_JOB_PREVIEW_TOUCH, 0);
        if (tj) { tj->attachment_id = r->attachment_id; tj->pv_rung = r->pv_rung; oc_dbwriter_submit(dbw, tj); }
        break;
    }
    case OC_RES_PREVIEW_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->preview) break;
        int fd = c->fd;
        send_transfer_error(c, x->attachment_id, r->err_code ? r->err_code : OC_ERR_INTERNAL);
        if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        break;
    }
#ifdef OC_STT
    case OC_RES_STT_PREP: {
        /* The check before recognition (ARCH-112). Refused: the segment is
         * dropped, audio and all, and the speaker told why. Allowed: the member
         * names ride with it and the audio goes to the worker. */
        stt_pend *x = stt_find(r->stt_req);
        conn *c = find_by_id(conns, r->conn_id);
        if (!x || !c) { if (x) stt_unlink(x); break; }
        int fd = c->fd;
        if (r->err_code) {
            uint32_t sid = x->segment_id;
            stt_unlink(x);
            if (stt_refuse(c, sid, r->err_code, "segment refused") != 0) { conn_close(ep, conns, fd); break; }
            flush_out(c);
            update_interest(ep, c);
            break;
        }
        x->names = r->stt_names;
        x->n_names = r->n_stt_names;
        r->stt_names = NULL;
        r->n_stt_names = 0;
        x->stage = STT_AT_WORKER;
        int16_t *pcm = x->pcm;
        x->pcm = NULL;
        if (oc_stt_worker_submit(g_stt, x->req, pcm, x->samples) != 0) {
            uint32_t sid = x->segment_id;
            stt_unlink(x);
            if (stt_refuse(c, sid, OC_ERR_STT_UNAVAILABLE, "recognizer busy") != 0) { conn_close(ep, conns, fd); break; }
            flush_out(c);
            update_interest(ep, c);
        }
        break;
    }
#endif
#ifdef OC_TTS
    case OC_RES_TTS_META: {
        tts_lookup_answered(r->tts_seq);
        /* Which message this rendering speaks, so it goes when the message
         * ages out (REQ-250). A voice's preview is message 0, nobody's. */
        if (r->message_id) {
            oc_job *uj = oc_job_new(OC_JOB_TTS_USE, 0);
            if (uj) {
                uj->message_id = r->message_id;
                memcpy(uj->tts_handle, r->tts_handle, 32);
                oc_dbwriter_submit(dbw, uj);
            }
        }
        /* A warming probe has no listener: render what is missing and stop. The
         * point is that the next person to press Play waits for a database read
         * rather than for the model. Missing means not stored, not just
         * finished, and not being rendered now. */
        if (r->tts_warm) {
            int have = r->tts_cached;
            for (const tts_fresh *f = g_tts_fresh; f && !have; f = f->next) have = !memcmp(f->handle, r->tts_handle, 32);
            for (const tts_wait *wt = g_tts_waits; wt && !have; wt = wt->next) have = !memcmp(wt->handle, r->tts_handle, 32);
            if (!have && g_tts)
                oc_tts_worker_submit(g_tts, ++g_tts_req_seq, r->tts_handle, r->tts_voice, r->tts_text);
            break;
        }
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->audio) break;
        /* The voice the daemon picked for this author becomes a fact on their
         * profile, written once (REQ-292). */
        if (r->tts_persist && g_tts_engine && g_tts_engine->voice_id) {
            const char *vid = g_tts_engine->voice_id(r->tts_voice);
            oc_job *vj = vid ? oc_job_new(OC_JOB_TTS_VOICE_SET, 0) : NULL;
            if (vj) {
                vj->user_id = r->tts_author_id;
                vj->pf_voice_id = strdup(vid);
                oc_dbwriter_submit(dbw, vj);
            }
        }
        if (r->tts_cached) {
            /* Already rendered: serve it, and mark it used so the storage sweep
             * evicts the renderings nobody listens to first. */
            oc_job *tj = oc_job_new(OC_JOB_TTS_TOUCH, 0);
            if (tj) {
                memcpy(tj->tts_handle, r->tts_handle, 32);
                tj->tts_model_version = strdup(g_tts_engine->version);
                oc_dbwriter_submit(dbw, tj);
            }
            x->audio_duration_ms = r->tts_duration_ms;
            if (audio_open_blob(ep, conns, c, r->tts_blob_key, r->tts_bytes) != 0) break;
            break;
        }
        for (const tts_fresh *f = g_tts_fresh; f; f = f->next)
            if (memcmp(f->handle, r->tts_handle, 32) == 0) {
                x->audio_duration_ms = f->duration_ms;
                audio_open_blob(ep, conns, c, f->key, f->bytes);
                goto tts_meta_done;
            }
        if (!g_tts) { send_transfer_error(c, r->message_id, OC_ERR_TTS_UNAVAILABLE); break; }
        /* Not rendered yet. If the same handle is already being rendered for
         * somebody else, wait on it rather than paying for it twice. */
        int in_flight = 0;
        for (tts_wait *wt = g_tts_waits; wt; wt = wt->next)
            if (memcmp(wt->handle, r->tts_handle, 32) == 0) { in_flight = 1; break; }
        tts_wait *wait = calloc(1, sizeof *wait);
        if (!wait) { send_transfer_error(c, r->message_id, OC_ERR_INTERNAL); break; }
        memcpy(wait->handle, r->tts_handle, 32);
        wait->conn_id = c->conn_id;
        wait->message_id = r->message_id;
        if (!in_flight &&
            oc_tts_worker_submit(g_tts, ++g_tts_req_seq, r->tts_handle, r->tts_voice, r->tts_text) != 0) {
            free(wait);
            send_transfer_error(c, r->message_id, OC_ERR_TTS_UNAVAILABLE);   /* the queue is full */
            break;
        }
        wait->next = g_tts_waits;
        g_tts_waits = wait;
        x->state = XFER_AUDIO_AWAIT_RENDER;
    tts_meta_done:
        break;
    }
    case OC_RES_TTS_STORED: {
        /* The row is written: a lookup sent from now on finds it, and one sent
         * before may not have -- so the copy held for the meantime goes once
         * those are answered. One per store, as one was added per render. */
        for (tts_fresh *f = g_tts_fresh; f; f = f->next)
            if (!f->stored && memcmp(f->handle, r->tts_handle, 32) == 0) {
                f->stored = 1;
                f->release_seq = g_tts_lookup_seq;
                break;
            }
        tts_fresh_prune();
        break;
    }
    case OC_RES_TTS_ERR: {
        tts_lookup_answered(r->tts_seq);
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        if (xfer_current(&c->xfer, r) && c->xfer.state == XFER_DOWN_AWAIT_LOOKUP && c->xfer.audio) {
            int fd = c->fd;
            send_transfer_error(c, r->message_id, r->err_code);
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        }
        break;
    }
#endif
    case OC_RES_EXPORT_META: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->export) break;
        if (r->exp_cached) {
            /* Made already: serve it, and mark it used so the storage sweep
             * takes the copies nobody asks for first. */
            oc_job *tj = oc_job_new(OC_JOB_EXPORT_TOUCH, 0);
            if (tj) {
                tj->attachment_id = r->exp_attachment_id;
                tj->exp_version = strdup(g_export_codecs->version);
                oc_dbwriter_submit(dbw, tj);
            }
            export_open_blob(ep, conns, c, r->exp_blob_key, r->exp_bytes, r->exp_duration_ms);
            break;
        }
        const export_fresh *f = export_fresh_find(r->exp_attachment_id);
        if (f) { export_open_blob(ep, conns, c, f->key, f->bytes, f->duration_ms); break; }
        int fd = c->fd;
        export_wait *wt = g_export ? calloc(1, sizeof *wt) : NULL;
        int rc = !wt ? -1 : oc_export_worker_submit(g_export, ++g_export_req_seq, c->user_id, r->exp_attachment_id,
                                                    r->exp_src_key, r->exp_src_size);
        if (rc < 0) {
            /* Not running, the person's three are in hand, or the queue is full. */
            free(wt);
            send_transfer_error(c, r->exp_attachment_id, OC_ERR_EXPORT_UNAVAILABLE);
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
            break;
        }
        wt->req_id = g_export_req_seq;
        wt->conn_id = c->conn_id;
        wt->attachment_id = r->exp_attachment_id;
        wt->next = g_export_waits;
        g_export_waits = wt;
        x->state = XFER_EXPORT_AWAIT_RENDER;
        break;
    }
    case OC_RES_EXPORT_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        if (xfer_current(&c->xfer, r) && c->xfer.state == XFER_DOWN_AWAIT_LOOKUP && c->xfer.export) {
            int fd = c->fd;
            send_transfer_error(c, r->exp_attachment_id, r->err_code);
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        }
        break;
    }
    case OC_RES_ATTACH_META: {
        /* DOWNLOAD_BEGIN authorized: open the blob and stream it (REQ-141). */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        conn_xfer *x = &c->xfer;
        if (!xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP) break;
        /* Stash what DOWNLOAD_INFO needs: this DB result is freed before the
         * blob finishes opening on the worker. */
        free(x->dl_filename); free(x->dl_mime);
        x->dl_filename = strdup(r->filename ? r->filename : "");
        x->dl_mime = strdup(r->mime ? r->mime : "");
        memcpy(x->dl_sha, r->att_sha256, 32);
        x->dl_have_sha = 1;
        oc_xfer_job *j = oc_xfer_job_new(OC_XFER_OPEN_R, c->conn_id);
        if (!j || !(j->key = strdup(r->storage_key ? r->storage_key : ""))) {
            oc_xfer_job_free(j);
            int fd = c->fd;
            send_transfer_error(c, r->attachment_id, OC_ERR_INTERNAL);
            if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
            break;
        }
        j->attachment_id = r->attachment_id;
        x->attachment_id = r->attachment_id;
        x->remaining = r->att_size;
        x->next_seq = 0;
        x->state = XFER_DOWN_AWAIT_OPEN;
        x->in_flight = 1;
        oc_xferpool_submit(g_xfers, j);
        update_interest(ep, c);
        break;
    }
    case OC_RES_SUMMARY: {
        conn *c = r->conn_id ? find_by_id(conns, r->conn_id) : NULL;
        /* A cancelled request being made: the worker stops it. */
        if (r->sum_row) oc_sum_worker_cancel(sum_worker(), r->sum_row);
        if (r->sum_notice) {
            /* A request made: to the connection watching it, if it still is
             * (and then seen); otherwise told to its person as a notice, on
             * every connection they have. */
            if (c && c->authed && c->user_id == r->sum_user) {
                send_summary(ep, conns, c, r->sum_req, r->sum_status, r->channel_id, r->sum_id, r->sum_start,
                             r->sum_end, r->sum_version, r->sum_body ? r->sum_body : "");
                oc_job *j = oc_job_new(OC_JOB_SUMMARY_SEEN, 0);
                if (j) { j->user_id = r->sum_user; j->sum_notice = r->sum_notice; oc_dbwriter_submit(dbw, j); }
            } else {
                oc_summary_ready rd = { r->sum_notice, r->channel_id, r->sum_scope, r->sum_status,
                                        (uint64_t)r->sum_start, (uint64_t)r->sum_end, r->sum_made_at };
                uint8_t buf[64];
                oc_wbuf w;
                oc_wbuf_init(&w, buf, sizeof buf);
                if (oc_encode_summary_ready(&w, OC_PROTOCOL_VERSION, &rd) == OC_OK)
                    send_to_user(ep, conns, r->sum_user, 0, buf, w.len);
                fprintf(stderr, "summary: notice %llu for user %llu\n", (unsigned long long)r->sum_notice,
                        (unsigned long long)r->sum_user);
            }
            send_places(ep, conns, r);
            break;
        }
        if (!c) { send_places(ep, conns, r); break; }
        const char *why = r->sum_status == OC_SUM_FORBIDDEN ? "You cannot read that conversation."
                        : r->sum_status == OC_SUM_FAILED && !r->sum_body ? "The summary could not be made."
                        : r->sum_body;
        send_summary(ep, conns, c, r->sum_req, r->sum_status, r->channel_id, r->sum_id, r->sum_start,
                     r->sum_end, r->sum_version, why);
        send_places(ep, conns, r);   /* the queue moved up */
        break;
    }
    case OC_RES_SUMMARY_NEED: {
        /* Nothing stored: into the queue, through the writer (summary_requests). */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        if (!sum_offered()) {
            send_summary(ep, conns, c, r->sum_req, OC_SUM_UNAVAILABLE, r->channel_id, 0, r->sum_start,
                         r->sum_end, "", "Summaries are not turned on.");
            break;
        }
        oc_job *j = oc_job_new(OC_JOB_SUMMARY_QUEUE, r->conn_id);
        if (!j) break;
        j->user_id = c->user_id;
        j->channel_id = r->channel_id;
        j->sum_req = r->sum_req;
        j->sum_start = (uint64_t)r->sum_start;
        j->sum_end = (uint64_t)r->sum_end;
        j->sum_tz = r->sum_tz;
        j->sum_scope = r->sum_scope;
        oc_dbwriter_submit(dbw, j);
        break;
    }
    case OC_RES_SUMMARY_QUEUE: {
        /* The queue moved: a request joined it (r->conn_id set), or one was
         * taken, or a closed connection's left it. */
        if (r->conn_id && r->sum_status == OC_SUM_UNAVAILABLE) {
            conn *c = find_by_id(conns, r->conn_id);
            if (c)
                send_summary(ep, conns, c, r->sum_req, OC_SUM_UNAVAILABLE, r->channel_id, 0, r->sum_start,
                             r->sum_end, "", "Too many summaries are being made; try again shortly.");
            break;
        }
        if (r->conn_id) {
            for (size_t i = 0; i < r->n_sum_places; i++)
                if (r->sum_places[i].conn_id == r->conn_id && r->sum_places[i].req_id == r->sum_req)
                    fprintf(stderr, "summary: request queued: channel %llu, position %u\n",
                            (unsigned long long)r->channel_id, (unsigned)r->sum_places[i].position);
            oc_sum_worker_wake(sum_worker());
        }
        send_places(ep, conns, r);
        break;
    }
    case OC_RES_SUMMARY_FAILALL:
        /* Summaries did not come up: each request that waited is told so. */
        for (size_t i = 0; i < r->n_sum_places; i++) {
            conn *c = find_by_id(conns, r->sum_places[i].conn_id);
            if (c)
                send_summary(ep, conns, c, r->sum_places[i].req_id, OC_SUM_UNAVAILABLE, 0, 0, 0, 0, "",
                             "Summaries could not be started on this server.");
        }
        break;
    case OC_RES_STORAGE_STATUS: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        /* The writer knows the database half; free space comes from the net
         * thread's cached statvfs sample, so the two halves meet here. */
        oc_storage_status ss;
        memset(&ss, 0, sizeof ss);
        ss.total_bytes  = g_sstat.total_bytes;
        ss.avail_bytes  = g_sstat.avail_bytes;
        ss.attach_bytes = r->st_attach_bytes;
        ss.attach_count = r->st_attach_count;
        ss.reclaimed_orphan  = r->st_rec_orphan;
        ss.reclaimed_expired = r->st_rec_expired;
        ss.reclaimed_evicted = r->st_rec_evicted;
        ss.last_reclaim_ms   = r->st_last_reclaim_ms;
        ss.max_age_days   = g_spol.max_age_ms / (24ull * 3600 * 1000);
        ss.reserve_bytes  = g_spol.reserve_bytes;
        ss.evict_enabled  = (uint8_t)g_spol.evict_enabled;
        ss.under_pressure = (uint8_t)oc_storage_under_pressure(&g_sstat, &g_spol);
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_storage_status(&w, OC_PROTOCOL_VERSION, &ss);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_AUDIT_PAGE: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_audit_entry ents[OC_AUDIT_PAGE_MAX];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_audit && n < OC_AUDIT_PAGE_MAX; i++, n++) {
            const oc_audit_row *a = &r->audit[i];
            ents[n].at_ms     = a->at_ms;
            ents[n].actor_id  = a->actor_id;
            ents[n].target_id = a->target_id;
            ents[n].family    = a->family;
            ents[n].outcome   = a->outcome;
            ents[n].actor_name = oc_slice_str(a->actor_name ? a->actor_name : "");
            ents[n].action     = oc_slice_str(a->action ? a->action : "");
            ents[n].target     = oc_slice_str(a->target ? a->target : "");
            ents[n].detail     = oc_slice_str(a->detail ? a->detail : "");
            ents[n].channel_id = a->channel_id;
        }
        oc_audit_page pg = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_audit_page(&w, OC_PROTOCOL_VERSION, &pg);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_AUDIT_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("audit query denied") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_ALERTS_SUMMARY: {
        /* To every owner and admin connected (REQ-263): at a change, and at
         * their sign-in (AUTH_OK). */
        oc_alerts_summary sm = { r->alerts_unacked, r->alerts_current };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_alerts_summary(&w, OC_PROTOCOL_VERSION, &sm);
        for (size_t i = 0; i < r->n_members; i++) send_to_user(ep, conns, r->members[i], 0, g_enc, w.len);
        break;
    }
    case OC_RES_ALERTS: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        static oc_alert rows[OC_MAX_ALERTS];
        size_t n = r->n_alert_rows < OC_MAX_ALERTS ? r->n_alert_rows : OC_MAX_ALERTS;
        for (size_t i = 0; i < n; i++) {
            const struct oc_alert_row *a = &r->alert_rows[i];
            rows[i] = (oc_alert){ a->id, a->first_ms, a->last_ms, a->count, a->current, a->acked,
                                  oc_slice_str(a->key), oc_slice_str(a->message) };
        }
        oc_alerts al = { (uint16_t)n, rows };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_alerts(&w, OC_PROTOCOL_VERSION, &al) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_ALERTS_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("alerts are for owners and admins") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_USAGE: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c || !r->usage) break;
        const oc_usage_report *u = r->usage;
        oc_usage_channel ch[OC_USAGE_TOP_CHANNELS];
        for (uint16_t i = 0; i < u->n_channels; i++)
            ch[i] = (oc_usage_channel){ u->ch_id[i], u->ch_messages[i], u->ch_private[i], oc_slice_str(u->ch_name[i]) };
        oc_usage us = { u->days, u->n_days, u->day, u->n_weeks, u->week, u->n_channels, ch };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_usage(&w, OC_PROTOCOL_VERSION, &us) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_USAGE_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("usage is for owners and admins") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_STORAGE_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("storage status denied") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_STORAGE_MAINT: {
        /* The rows are already tombstoned; delete the bytes off-thread. These
         * are fire-and-forget (conn_id 0) — no connection is waiting, and a
         * failed delete simply leaves a blob the next orphan sweep will retry. */
        for (size_t i = 0; i < r->n_reclaim; i++) {
            oc_xfer_job *dj = oc_xfer_job_new(OC_XFER_DELETE, 0);
            if (!dj) break;
            dj->key = strdup(r->reclaim[i].storage_key ? r->reclaim[i].storage_key : "");
            dj->attachment_id = r->reclaim[i].attachment_id;
            if (!dj->key) { oc_xfer_job_free(dj); break; }
            oc_xferpool_submit(g_xfers, dj);
        }
        if (r->n_reclaim)
            fprintf(stderr, "openchimed: storage maintenance reclaimed %zu blob(s) "
                            "(%llu read-aloud, %llu previews, %llu orphaned, %llu expired, %llu evicted); %llu MB free\n",
                    r->n_reclaim,
                    (unsigned long long)r->maint_renders,
                    (unsigned long long)r->maint_previews,
                    (unsigned long long)r->maint_orphans,
                    (unsigned long long)r->maint_expired,
                    (unsigned long long)r->maint_evicted,
                    (unsigned long long)(g_sstat.avail_bytes / (1024 * 1024)));
        break;
    }
    case OC_RES_ATTACH_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c || !xfer_current(&c->xfer, r)) break;   /* a transfer since ended: not this one's error */
        int fd = c->fd;
        send_transfer_error(c, r->attachment_id, r->err_code);   /* resets the xfer */
        if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
        break;
    }
    case OC_RES_OUTWH_CHECK: {
        /* Checked by the writer: the endpoint is asked next, off the loop. */
        conn *c = find_by_id(conns, r->conn_id);
        oc_webhooks_out *o = __atomic_load_n(&g_owh, __ATOMIC_ACQUIRE);
        owh_wait *x = c && o ? calloc(1, sizeof *x) : NULL;
        if (!x) {
            if (c) {
                oc_error e = { OC_ERR_INTERNAL, 0, { NULL, 0 }, oc_slice_str("outgoing webhooks are not available") };
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
            }
            break;
        }
        x->tag = ++g_owh_tag;
        x->conn_id = r->conn_id;
        x->user_id = r->user_id;
        x->url = strdup(r->owh_url ? r->owh_url : "");
        x->events = strdup(r->owh_events ? r->owh_events : "");
        x->n_channels = r->owh_n_channels;
        memcpy(x->channels, r->owh_channels, sizeof x->channels);
        memcpy(x->secret, r->owh_secret, sizeof x->secret);
        x->next = g_owh_waits;
        g_owh_waits = x;
        oc_webhooks_out_check(o, x->tag, x->url, x->secret);
        break;
    }
    case OC_RES_OUTWH_SECRET: {
        /* Saved: its secret to the connection that made it, once. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        char text[2 * OC_OUTWH_SECRET_LEN + 1];
        oc_owh_secret_text(r->owh_secret, text);
        oc_outgoing_webhook_secret m = { r->message_id, { (const uint8_t *)text, strlen(text) } };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_outgoing_webhook_secret(&w, OC_PROTOCOL_VERSION, &m) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        for (volatile char *z = text; z < text + sizeof text; z++) *z = 0;
        break;
    }
    case OC_RES_OUTWH_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        size_t n = r->n_owh_rows > OC_OUTWH_LIST_MAX ? OC_OUTWH_LIST_MAX : r->n_owh_rows;
        oc_outgoing_webhook_entry *ents = n ? calloc(n, sizeof *ents) : NULL;
        if (n && !ents) break;
        for (size_t i = 0; i < n; i++) {
            const oc_outwh_row *o = &r->owh_rows[i];
            ents[i].webhook_id = o->id;
            ents[i].url = oc_slice_str(o->url ? o->url : "");
            ents[i].events = oc_slice_str(o->events ? o->events : "");
            ents[i].enabled = o->enabled;
            ents[i].disabled_reason = oc_slice_str(o->disabled_reason ? o->disabled_reason : "");
            ents[i].created_by = o->created_by;
            ents[i].created_at_ms = o->created_at_ms;
            ents[i].n_channels = o->n_channels;
            memcpy(ents[i].channels, o->channels, o->n_channels * sizeof o->channels[0]);
        }
        oc_outgoing_webhook_list l = { (uint16_t)n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_outgoing_webhook_list(&w, OC_PROTOCOL_VERSION, &l) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        free(ents);
        break;
    }
    case OC_RES_OUTWH_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("outgoing webhook refused") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_OUTWH_DUE: {
        /* Due deliveries, to the worker; the next take once it has room. */
        oc_webhooks_out *o = __atomic_load_n(&g_owh, __ATOMIC_ACQUIRE);
        g_owh_taking = 0;
        for (size_t i = 0; o && i < r->n_owh_due; i++) oc_webhooks_out_deliver(o, &r->owh_due[i]);
        break;
    }
    case OC_RES_OUTWH_DONE:
        break;   /* a webhook turned off has told its owners and admins already */
    case OC_RES_AGENT_TOKEN: {
        /* A token minted: to the connection that minted it, once. A new
         * agent's roster row goes to everyone. */
        conn *c = find_by_id(conns, r->conn_id);
        if (c) {
            char tok[sizeof OC_PRINCIPAL_TOKEN_PREFIX + 4 * OC_SESSION_TOKEN_LEN / 3 + 4];
            size_t pl = strlen(OC_PRINCIPAL_TOKEN_PREFIX);
            memcpy(tok, OC_PRINCIPAL_TOKEN_PREFIX, pl);
            size_t tl = pl + oc_base64url_encode(r->session_token, OC_SESSION_TOKEN_LEN, tok + pl);
            oc_agent_token at = { r->user_id, r->message_id, { (const uint8_t *)tok, tl },
                                  oc_slice_str(r->tok_scopes ? r->tok_scopes : "") };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_agent_token(&w, OC_PROTOCOL_VERSION, &at) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
            for (volatile char *z = tok; z < tok + sizeof tok; z++) *z = 0;   /* not left in this frame's stack */
        }
        if (r->n_ulist) {
            size_t len = encode_user_list(r);
            if (len) send_to_all_authed(ep, conns, g_enc, len);
        }
        break;
    }
    case OC_RES_TOKEN_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        size_t n = r->n_ptokens > OC_AGENT_TOKEN_LIST_MAX ? OC_AGENT_TOKEN_LIST_MAX : r->n_ptokens;
        oc_agent_token_entry ents[OC_AGENT_TOKEN_LIST_MAX];
        for (size_t i = 0; i < n; i++) {
            const oc_token_row *t = &r->ptokens[i];
            ents[i] = (oc_agent_token_entry){ t->id, oc_slice_str(t->name ? t->name : ""),
                                              oc_slice_str(t->scopes ? t->scopes : ""), t->created_by, t->created_at_ms,
                                              t->last_used_at_ms, oc_slice_str(t->last_used_from ? t->last_used_from : "") };
        }
        oc_agent_token_list l = { r->user_id, (uint16_t)n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_agent_token_list(&w, OC_PROTOCOL_VERSION, &l) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_AGENT_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("agent operation refused") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_OAUTH_APPROVAL: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_connection_request m = { oc_slice_str(r->oa_code ? r->oa_code : ""), oc_slice_str(r->oa_name ? r->oa_name : ""),
                                    oc_slice_str(r->oa_redirect ? r->oa_redirect : "") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_connection_request(&w, OC_PROTOCOL_VERSION, &m) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_OAUTH_DECIDED: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_connection_decided m = { r->oa_approve_echo, oc_slice_str(r->oa_name ? r->oa_name : "") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_connection_decided(&w, OC_PROTOCOL_VERSION, &m) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_OAUTH_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        /* As many as fit a frame, newest first. */
        size_t n = r->n_oa_conns > OC_CONNECTION_LIST_MAX ? OC_CONNECTION_LIST_MAX : r->n_oa_conns;
        oc_connection_entry *ents = n ? calloc(n, sizeof *ents) : NULL;
        if (n && !ents) break;
        size_t bytes = 16;
        size_t k = 0;
        for (; k < n; k++) {
            const oc_conn_row *x = &r->oa_conns[k];
            size_t need = 48 + 4 + strlen(x->user_name ? x->user_name : "") + strlen(x->client_name ? x->client_name : "");
            if (bytes + need > OC_MAX_FRAME_SIZE - 64) break;
            bytes += need;
            ents[k] = (oc_connection_entry){ x->id, x->user_id, oc_slice_str(x->user_name ? x->user_name : ""),
                                             oc_slice_str(x->client_name ? x->client_name : ""), x->created_ms,
                                             x->last_used_ms, x->expires_ms, x->lifetime_days };
        }
        oc_connection_list l = { r->oa_approve_echo, (uint16_t)k, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_connection_list(&w, OC_PROTOCOL_VERSION, &l) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        free(ents);
        break;
    }
    case OC_RES_OAUTH_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c || !r->err_code) break;
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("connection refused") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_WEBHOOK_CREATED: {
        /* Hand the minted token back to the client that asked (shown once). */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        char whhex[2 * OC_SESSION_TOKEN_LEN + 1];
        hex_encode(r->session_token, OC_SESSION_TOKEN_LEN, whhex);
        oc_webhook_info wi = { r->message_id, r->channel_id,
                               { (const uint8_t *)whhex, strlen(whhex) } };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_webhook_info(&w, OC_PROTOCOL_VERSION, &wi);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_WEBHOOK_POSTED: {
        /* Fan the posted message out to connected members (like SEND_OK)... */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice body = { r->body, r->body_len };
        oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0} };
        b.author_name = oc_slice_str(r->author_name ? r->author_name : "");   /* webhook label (REQ-170) */
        oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        fanout_actions(ep, conns, r);   /* a webhook can post an action too (REQ-058) */
        /* ...then 200 the webhook sender and close its HTTP connection. */
        conn *hc = find_by_id(conns, r->conn_id);
        if (hc) {
            char jb[64];
            int jn = snprintf(jb, sizeof jb, "{\"ok\":true,\"message_id\":%llu}\n",
                              (unsigned long long)r->message_id);
            http_reply(hc, 200, "application/json", jb, jn > 0 ? (size_t)jn : 0);
            flush_out(hc);
            conn_close(ep, conns, hc->fd);
        }
        break;
    }
    case OC_RES_WEB_OK:
    case OC_RES_WEB_ERR:
    case OC_RES_WEB_STEP2:
    case OC_RES_WEB_SECURITY:
        web_result(ep, conns, r);
        break;
    case OC_RES_WEBHOOK_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        if (c->http) {
            int status = 404; const char *msg = "unknown webhook\n";
            if (r->err_code == OC_ERR_INTERNAL) { status = 500; msg = "error\n"; }
            /* 403, not 404: the token is real and the sender is entitled to use
             * it — the CHANNEL is read-only (REQ-035). Answering "not found"
             * would tell an integration its token had been revoked, which is a
             * different problem with a different fix. */
            else if (r->err_code == OC_ERR_CHANNEL_ARCHIVED) {
                status = 403; msg = "channel is archived\n";
            }
            http_reply(c, status, "text/plain", msg, strlen(msg));
            flush_out(c);
            conn_close(ep, conns, c->fd);
        } else {
            /* CREATE_WEBHOOK failure on a binary client -> ERROR frame. */
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("webhook error") };
            oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_GROUP_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        uint16_t sent = 0;
        for (size_t i = 0; i < r->n_groups && find_by_id(conns, r->conn_id); i++) {
            size_t len = encode_group(&r->groups[i]);
            if (len) { send_bytes(ep, conns, c->fd, g_enc, len); sent++; }
        }
        if (!find_by_id(conns, r->conn_id)) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_groups_end ge = { sent };
        if (oc_encode_groups_end(&w, OC_PROTOCOL_VERSION, &ge) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_GROUP_CHANGED:
    case OC_RES_GROUP_DELETED: {
        /* Everyone sees every group (REQ-307): a composer offers them and a
         * profile lists them. Then who gained or lost a channel by it. */
        size_t len = 0;
        if (r->type == OC_RES_GROUP_CHANGED) {
            if (r->n_groups) len = encode_group(&r->groups[0]);
        } else {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_group_ref gr = { r->group_id };
            if (oc_encode_group_deleted(&w, OC_PROTOCOL_VERSION, &gr) == OC_OK) len = w.len;
        }
        if (len) send_to_all_authed(ep, conns, g_enc, len);
        deliver_membership(ep, conns, r);
        break;
    }
    case OC_RES_GROUP_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->group_id >> (56 - 8 * i));
        const char *why =
            r->err_code == OC_ERR_FORBIDDEN          ? "only owners and admins manage groups"
          : r->err_code == OC_ERR_UNKNOWN_GROUP      ? "no such group"
          : r->err_code == OC_ERR_GROUP_HANDLE_TAKEN ? "something already answers to that @name"
          : r->err_code == OC_ERR_INVALID_GROUP      ? "that group is not valid, or is at its limit"
          :                                            "group op rejected";
        oc_error e = { r->err_code, 0, { ctx, sizeof ctx }, oc_slice_str(why) };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_PROFILE_FIELDS: {
        /* The definitions changed: to everyone, whose editors and cards follow
         * them (ch_fanout); otherwise to the asker. */
        oc_profile_field pf[OC_MAX_PROFILE_FIELDS];
        uint8_t n = 0;
        for (size_t i = 0; i < r->n_pfd && n < OC_MAX_PROFILE_FIELDS; i++, n++) {
            pf[n].field_id = r->pfd[i].id;
            pf[n].kind     = r->pfd[i].kind;
            pf[n].position = r->pfd[i].position;
            pf[n].label    = oc_slice_str(r->pfd[i].label);
        }
        oc_profile_fields fl = { n, pf };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_profile_fields(&w, OC_PROTOCOL_VERSION, &fl) != OC_OK) break;
        if (r->ch_fanout) {
            send_to_all_authed(ep, conns, g_enc, w.len);
        } else {
            conn *c = find_by_id(conns, r->conn_id);
            if (c) send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_EMOJI_LIST: {
        /* To the asker, and — when the catalogue CHANGED (ch_fanout) — to everyone
         * else too: an emoji nobody else's picker knows about is one they cannot use,
         * and a deleted one they would render as a broken image. */
        oc_emoji_entry ents[OC_MAX_CUSTOM_EMOJI];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_elist && n < OC_MAX_CUSTOM_EMOJI; i++) {
            ents[n].name = oc_slice_str(r->elist[i].name ? r->elist[i].name : "");
            ents[n].attachment_id = r->elist[i].attachment_id;
            ents[n].created_by = r->elist[i].created_by;
            ents[n].created_at = r->elist[i].created_at;
            ents[n].n_aliases = 0;
            for (uint8_t k = 0; k < r->elist[i].n_aliases && k < OC_MAX_EMOJI_ALIASES; k++)
                ents[n].aliases[ents[n].n_aliases++] = oc_slice_str(r->elist[i].aliases[k] ? r->elist[i].aliases[k] : "");
            n++;
        }
        oc_emoji_list el = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_emoji_list(&w, OC_PROTOCOL_VERSION, &el);
        size_t len = w.len;
        if (r->ch_fanout) {
            send_to_all_authed(ep, conns, g_enc, len);
        } else {
            conn *c = find_by_id(conns, r->conn_id);
            if (c) send_bytes(ep, conns, c->fd, g_enc, len);
        }
        break;
    }
    case OC_RES_SESSION_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_session_entry ents[OC_MAX_SESSIONS];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_sessions && n < OC_MAX_SESSIONS; i++) ents[n++] = r->sessions[i];
        oc_session_list sl = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_session_list(&w, OC_PROTOCOL_VERSION, &sl);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_FILE_CHANNELS: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_file_channel_entry ents[OC_MAX_FILE_CHANNELS];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_fchans && n < OC_MAX_FILE_CHANNELS; i++) ents[n++] = r->fchans[i];
        oc_file_channels fc = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_file_channels(&w, OC_PROTOCOL_VERSION, &fc);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_PROFILE_INFO: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c && !r->pf_fanout) break;
        oc_profile_info pi;
        memset(&pi, 0, sizeof pi);
        pi.user_id        = r->user_id;
        pi.display_name   = oc_slice_str(r->author_name ? r->author_name : "");
        pi.email          = oc_slice_str(r->body ? (const char *)r->body : "");
        pi.status_emoji   = oc_slice_str(r->st_emoji ? r->st_emoji : "");
        pi.status_text    = oc_slice_str(r->st_text ? r->st_text : "");
        pi.status_expires = r->st_expires;
        pi.title          = oc_slice_str(r->pf_title ? r->pf_title : "");
        pi.timezone       = oc_slice_str(r->pf_tz ? r->pf_tz : "");
        pi.avatar_id      = r->pf_avatar;
        pi.role           = r->role;
        pi.full_name      = oc_slice_str(r->pf_full_name ? r->pf_full_name : "");
        pi.pronouns       = oc_slice_str(r->pf_pronouns ? r->pf_pronouns : "");
        pi.voice_id       = oc_slice_str(r->pf_voice_id ? r->pf_voice_id : "");
        pi.phone          = oc_slice_str(r->pf_phone ? r->pf_phone : "");
        for (size_t i = 0; i < r->n_pfv && pi.n_fields < OC_MAX_PROFILE_FIELDS; i++) {
            pi.fields[pi.n_fields].field_id = r->pfv[i].field_id;
            pi.fields[pi.n_fields].value    = oc_slice_str(r->pfv[i].value);
            pi.n_fields++;
        }
        pi.ooo_start      = r->pf_ooo_start;
        pi.ooo_end        = r->pf_ooo_end;
        pi.ooo_message    = oc_slice_str(r->pf_ooo_message ? r->pf_ooo_message : "");
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_profile_info(&w, OC_PROTOCOL_VERSION, &pi);
        if (r->pf_fanout) {
            /* Their own change: every device they are signed in on, the one
             * that saved it among them, shows it now (REQ-240). */
            size_t len = w.len;
            for (conn *t = user_head(r->user_id), *next; t; t = next) {
                next = t->u_next;
                send_bytes(ep, conns, t->fd, g_enc, len);
            }
        } else {
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_INVITE_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_invite_entry ents[OC_MAX_INVITES];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_invites && n < OC_MAX_INVITES; i++) ents[n++] = r->invites[i];
        oc_invite_list il = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_invite_list(&w, OC_PROTOCOL_VERSION, &il);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_INVITE_REVOKED: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        /* The ack carries the id so a client can drop that row without re-listing. */
        oc_revoke_invite rv = { r->message_id };
        oc_encode_invite_revoked(&w, OC_PROTOCOL_VERSION, &rv);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_WEBHOOK_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_webhook_list_entry ents[OC_WEBHOOK_LIST_MAX];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_whlist && n < OC_WEBHOOK_LIST_MAX; i++) {
            ents[n].webhook_id = r->whlist[i].id;
            ents[n].channel_id = r->whlist[i].channel_id;
            ents[n].label = oc_slice_str(r->whlist[i].label ? r->whlist[i].label : "");
            ents[n].disabled = r->whlist[i].disabled;
            n++;
        }
        oc_webhook_list wl = { n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_webhook_list(&w, OC_PROTOCOL_VERSION, &wl);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_WEBHOOK_DELETED: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_webhook_deleted wd = { r->message_id };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_webhook_deleted(&w, OC_PROTOCOL_VERSION, &wd);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_NOTIFY_PREFS: {
        if (!r->user_id) break;          /* the mute sweep found nothing (REQ-137) */
        /* Sync the settings snapshot to *all* of the user's connections, so a
         * change on one device updates the others (REQ-130/131). */
        static __thread oc_notify_pref_entry ents[OC_MAX_NOTIFY_PREFS];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_nprefs && n < OC_MAX_NOTIFY_PREFS; i++) {
            ents[n].channel_id = r->nprefs[i].channel_id;
            ents[n].level = r->nprefs[i].level;
            ents[n].muted = r->nprefs[i].muted;      /* */
            ents[n].follow_threads = r->nprefs[i].follow_threads;   /* REQ-282 */
            ents[n].muted_until_ms = r->nprefs[i].muted_until_ms;   /* REQ-137 */
            n++;
        }
        /* Designated, not positional: adding `notify_default` before `count` silently
         * assigned the count to the new field. A positional initializer turns "one new
         * struct field" into a data corruption with no compiler error worth the name. */
        oc_notify_prefs np;
        np.notify_default = r->np_default;        /* REQ-134 */
        np.count          = n;
        np.entries        = ents;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_notify_prefs(&w, OC_PROTOCOL_VERSION, &np);
        size_t len = w.len;
        send_to_user(ep, conns, r->user_id, 0, g_enc, len);
        /* The rest of the user's notification state travels with it, each in its
         * own frame — NOTIFY_PREFS ends in a repeated list, so a field added to
         * its fixed part would shift every entry after the first. One request
         * answers with all of it, in a fixed order: pause, schedule, alerts. */
        {
            uint8_t sbuf[32]; oc_wbuf sw; oc_wbuf_init(&sw, sbuf, sizeof sbuf);
            oc_snooze sn = { r->snooze_until_ms };
            oc_encode_snooze(&sw, OC_PROTOCOL_VERSION, &sn);
            for (conn *c = user_head(r->user_id); c; c = c->u_next)
                c->dnd_until_ms = r->snooze_until_ms;
            send_to_user(ep, conns, r->user_id, 0, sbuf, sw.len);
        }
        {
            /* The schedule rides the same answer, and into the net thread's own
             * copy: other people's DND badge is computed from it. */
            cache_schedule(conns, r->user_id, r);
            oc_schedule sc = { r->sc_mode, r->sc_tz_offset_min, r->sc_start_min,
                               r->sc_end_min, r->sc_n_days, r->sc_days };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_schedule(&w, OC_PROTOCOL_VERSION, &sc);
            size_t sl = w.len;
            send_to_user(ep, conns, r->user_id, 0, g_enc, sl);
        }
        {
            oc_slice terms[OC_MAX_KEYWORDS];
            for (uint8_t i = 0; i < r->al_n_terms; i++) terms[i] = oc_slice_str(r->al_terms[i]);
            oc_alert_prefs ap = { r->al_n_terms, terms, r->al_n_people, r->al_people };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_alert_prefs(&w, OC_PROTOCOL_VERSION, &ap);
            size_t al = w.len;
            send_to_user(ep, conns, r->user_id, 0, g_enc, al);
        }
        if (r->mu_have) {
            /* And whom they have muted, the other list about WHO. */
            oc_muted_users mu = { r->mu_n, r->mu_ids };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_muted_users(&w, OC_PROTOCOL_VERSION, &mu) == OC_OK)
                send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        }
        if (r->bl_have) {
            /* And whom they block, with who may start a DM with them. */
            oc_blocks bl = { r->bl_privacy, r->bl_n, r->bl_ids };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_blocks(&w, OC_PROTOCOL_VERSION, &bl) == OC_OK)
                send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        }
        break;
    }
    case OC_RES_THREAD_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_threads && conns[c->fd]; i++) {
            const oc_thread_row *t = &r->threads[i];
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_thread_summary ts = { t->root_id, t->channel_id, t->root_author,
                                     t->root_at, t->last_reply_at, t->reply_count,
                                     t->unread, t->following,
                                     oc_slice_str(t->preview ? t->preview : ""), t->action };
            oc_encode_thread_summary(&w, OC_PROTOCOL_VERSION, &ts);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (!conns[c->fd]) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_threads term = { (uint32_t)r->n_threads };
        oc_encode_threads(&w, OC_PROTOCOL_VERSION, &term);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_THREAD_ONE: {
        /* The one row that changed, to every one of the user's connections: a
         * follow or a read mark is a fact about them, not about this device. */
        if (!r->n_threads) break;
        const oc_thread_row *t = &r->threads[0];
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_thread_summary ts = { t->root_id, t->channel_id, t->root_author,
                                 t->root_at, t->last_reply_at, t->reply_count,
                                 t->unread, t->following,
                                 oc_slice_str(t->preview ? t->preview : ""), t->action };
        oc_encode_thread_summary(&w, OC_PROTOCOL_VERSION, &ts);
        size_t len = w.len;
        send_to_user(ep, conns, r->user_id, 0, g_enc, len);
        break;
    }
    case OC_RES_SCHEDULE: {
        /* Self-only, and to EVERY connection the user holds: a schedule set on
         * one device that left another showing the old one would be two answers
         * to "when am I quiet", which is the thing REQ-136 exists to prevent. */
        oc_schedule sc = { r->sc_mode, r->sc_tz_offset_min, r->sc_start_min, r->sc_end_min,
                           r->sc_n_days, r->sc_days };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_schedule(&w, OC_PROTOCOL_VERSION, &sc);
        send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        /* And into the net thread's own copy, which is what other people's DND
         * badge is computed from. The tick below announces the change. */
        cache_schedule(conns, r->user_id, r);
        break;
    }
    case OC_RES_MUTED_USERS: {
        /* To every connection of theirs: a mute set on one device holds on all.
         * The muted person is sent nothing. */
        oc_muted_users mu = { r->mu_n, r->mu_ids };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_muted_users(&w, OC_PROTOCOL_VERSION, &mu) == OC_OK)
            send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        break;
    }
    case OC_RES_BLOCKS: {
        /* To every connection of the blocker; nothing to the person blocked. */
        oc_blocks bl = { r->bl_privacy, r->bl_n, r->bl_ids };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_blocks(&w, OC_PROTOCOL_VERSION, &bl) == OC_OK)
            send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        break;
    }
    case OC_RES_BLOCK_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_block_list bl = { r->n_blk, r->blk_entries };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        if (oc_encode_block_list(&w, OC_PROTOCOL_VERSION, &bl) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_BLOCK_LIST_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("blocks are for owners and admins") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_ALERT_PREFS: {
        oc_slice terms[OC_MAX_KEYWORDS];
        for (uint8_t i = 0; i < r->al_n_terms; i++) terms[i] = oc_slice_str(r->al_terms[i]);
        oc_alert_prefs ap = { r->al_n_terms, terms, r->al_n_people, r->al_people };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_alert_prefs(&w, OC_PROTOCOL_VERSION, &ap);
        send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        break;
    }
    case OC_RES_SNOOZE: {
        /* To the user's own connections: when it ends, which only they may know.
         * Then re-announce their presence to everyone else, because the FACT is
         * public — a sender should learn it before writing, not after being
         * ignored (REQ-122). */
        uint8_t sbuf[32]; oc_wbuf sw; oc_wbuf_init(&sw, sbuf, sizeof sbuf);
        oc_snooze sn = { r->snooze_until_ms };
        oc_encode_snooze(&sw, OC_PROTOCOL_VERSION, &sn);
        for (conn *c = user_head(r->user_id); c; c = c->u_next)
            c->dnd_until_ms = r->snooze_until_ms;
        send_to_user(ep, conns, r->user_id, 0, sbuf, sw.len);
        broadcast_presence(ep, conns, r->user_id, presence_of(conns, r->user_id));
        break;
    }
    case OC_RES_NOTIFY_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("notify pref error") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_SCHEDULED: {
        /* To every connection of the author, INCLUDING the one that asked: this
         * is an acknowledgement as much as a sync, and unlike a draft it cannot
         * overwrite anything being typed. */
        oc_scheduled sc = { r->sched.id, r->sched.channel_id, r->sched.thread_root,
                            r->sched.send_at_ms, r->sched.created_ms, r->sched.state,
                            oc_slice_str(r->sched.fail_reason ? r->sched.fail_reason : ""),
                            oc_slice_str(r->sched.body ? r->sched.body : "") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_scheduled(&w, OC_PROTOCOL_VERSION, &sc);
        size_t len = w.len;
        send_to_user(ep, conns, r->user_id, 0, g_enc, len);
        break;
    }
    case OC_RES_SCHEDULED_LIST: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_scheds && conns[c->fd]; i++) {
            oc_scheduled sc = { r->scheds[i].id, r->scheds[i].channel_id,
                                r->scheds[i].thread_root, r->scheds[i].send_at_ms,
                                r->scheds[i].created_ms, r->scheds[i].state,
                                oc_slice_str(r->scheds[i].fail_reason ? r->scheds[i].fail_reason : ""),
                                oc_slice_str(r->scheds[i].body ? r->scheds[i].body : "") };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_scheduled(&w, OC_PROTOCOL_VERSION, &sc) == OC_OK)
                send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (conns[c->fd]) {
            oc_scheduled_list term = { (uint16_t)r->n_scheds };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_scheduled_list(&w, OC_PROTOCOL_VERSION, &term);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_SCHED_FIRED:
        /* Nothing was due, or the one that was could not be delivered and has
         * been marked for its author. A delivered one comes back as SEND_OK and
         * is broadcast by that case, which is the point of ARCH-102. */
        break;
    case OC_RES_DRAFT: {
        /* To the user's OTHER connections only (ARCH-101). The device that wrote
         * it already has the text, and echoing it back is how a client ends up
         * overwriting the composer somebody is still typing in. */
        oc_draft d = { r->draft.id, r->draft.channel_id, r->draft.thread_root,
                       r->draft.updated_ms,
                       oc_slice_str(r->draft.recipients ? r->draft.recipients : ""),
                       oc_slice_str(r->draft.body ? r->draft.body : "") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_draft(&w, OC_PROTOCOL_VERSION, &d);
        size_t len = w.len;
        send_to_user(ep, conns, r->user_id, r->conn_id, g_enc, len);
        break;
    }
    case OC_RES_DRAFTS: {
        /* The list, to the connection that asked: N drafts then the terminator,
         * the same shape the saved-items listing uses. */
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) return;
        for (size_t i = 0; i < r->n_drafts && conns[c->fd]; i++) {
            oc_draft d = { r->drafts[i].id, r->drafts[i].channel_id,
                           r->drafts[i].thread_root, r->drafts[i].updated_ms,
                           oc_slice_str(r->drafts[i].recipients ? r->drafts[i].recipients : ""),
                           oc_slice_str(r->drafts[i].body ? r->drafts[i].body : "") };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (oc_encode_draft(&w, OC_PROTOCOL_VERSION, &d) == OC_OK)
                send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        if (conns[c->fd]) {
            oc_drafts term = { (uint16_t)r->n_drafts };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_drafts(&w, OC_PROTOCOL_VERSION, &term);
            send_bytes(ep, conns, c->fd, g_enc, w.len);
        }
        break;
    }
    case OC_RES_CLIENT_SETTINGS: {
        /* Sync the bucket snapshot to *all* of the user's connections, so a change
         * on one device reaches the others; each client folds it only if the
         * client_type matches its own (per-frontend buckets). */
        static __thread oc_client_setting_entry ents[OC_MAX_CLIENT_SETTINGS];
        uint16_t n = 0;
        for (size_t i = 0; i < r->n_cslist && n < OC_MAX_CLIENT_SETTINGS; i++) {
            ents[n].key = oc_slice_str(r->cslist[i].key ? r->cslist[i].key : "");
            ents[n].value = oc_slice_str(r->cslist[i].value ? r->cslist[i].value : "");
            n++;
        }
        oc_client_settings cst = { oc_slice_str(r->cs_client_type ? r->cs_client_type : ""), n, ents };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_client_settings(&w, OC_PROTOCOL_VERSION, &cst);
        size_t len = w.len;
        send_to_user(ep, conns, r->user_id, 0, g_enc, len);
        break;
    }
    case OC_RES_PROFILE_UPDATED: {
        /* A display-name change (REQ-020): fan it to every authed connection so all
         * rosters update; the originator reads it as its own ack (a password change
         * echoes the unchanged name, which is a harmless roster no-op). */
        oc_profile_updated pu = { r->user_id, oc_slice_str(r->profile_name ? r->profile_name : "") };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_profile_updated(&w, OC_PROTOCOL_VERSION, &pu);
        size_t len = w.len;
        send_to_all_authed(ep, conns, g_enc, len);
        break;
    }
    case OC_RES_PROFILE_ERR: {
        conn *c = find_by_id(conns, r->conn_id);
        if (!c) break;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_error e = { r->err_code, 0, { NULL, 0 }, oc_slice_str("profile update rejected") };
        oc_encode_error(&w, OC_PROTOCOL_VERSION, &e);
        send_bytes(ep, conns, c->fd, g_enc, w.len);
        break;
    }
    case OC_RES_READ_CURSOR: {
        /* Seen-by (REQ-090): tell the channel's other members that this member
         * advanced their read cursor, and backfill the acker with the others'
         * current cursors so opening a channel shows who has already read it. */
        oc_read_cursor rc = { r->channel_id, r->user_id, r->message_id };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_read_cursor(&w, OC_PROTOCOL_VERSION, &rc);
        size_t len = w.len;
        /* Only when receipts are on and this reader shares (REQ-090); the
         * others' positions are already filtered to those who share. */
        if (r->rc_share) fanout_members(ep, conns, r->members, r->n_members, r->user_id, g_enc, len);
        conn *ac = find_by_id(conns, r->conn_id);
        if (ac) {
            for (size_t i = 0; i < r->n_rcur; i++) {
                oc_read_cursor rb = { r->channel_id, r->rcur[i].user_id, r->rcur[i].message_id };
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                oc_encode_read_cursor(&w, OC_PROTOCOL_VERSION, &rb);
                send_bytes(ep, conns, ac->fd, g_enc, w.len);
            }
        }
        break;
    }
    case OC_RES_READ_RECEIPTS: {
        /* My choice to share read receipts: to the device that asked, or, set,
         * to every device of mine so each shows it. */
        oc_read_receipts rr = { r->rc_share };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_read_receipts(&w, OC_PROTOCOL_VERSION, &rr);
        if (r->rc_asked) {
            conn *ac = find_by_id(conns, r->conn_id);
            if (ac) send_bytes(ep, conns, ac->fd, g_enc, w.len);
        } else {
            send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        }
        break;
    }
    case OC_RES_OWN_READ_CURSOR: {
        /* Mark unread (REQ-235): every device of the reader, the one that asked
         * included, learns its new position. */
        oc_read_cursor rc = { r->channel_id, r->user_id, r->message_id };
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_encode_read_cursor(&w, OC_PROTOCOL_VERSION, &rc);
        send_to_user(ep, conns, r->user_id, 0, g_enc, w.len);
        break;
    }
    case OC_RES_CALL_AUTH: {
        /* More people asked (REQ-302), by someone in the call, within the cap. */
        conn *jc = find_by_id(conns, r->conn_id);
        if (!jc || !jc->authed) break;
        int idx;
        call_t *c = call_of_conn(jc->conn_id, &idx);
        if (!c || c->call_id != r->call_id) {
            send_call_error(ep, jc, OC_ERR_NOT_IN_CALL, "not in this call");
            break;
        }
        uint64_t added[OC_MAX_CALL_INVITES];
        int na = call_add_invites(c, r->call_uids, r->n_call_uids, added);
        if (na < 0) { send_call_error(ep, jc, OC_ERR_CALL_FULL, "the call is full"); break; }
        if (na == 0) break;
        oc_job *lj = g_call_dbw ? oc_job_new(OC_JOB_CALL_LOG, 0) : NULL;
        if (lj) {
            lj->call_id = c->call_id;
            lj->call_log = OC_CALL_LOG_INVITE;
            lj->user_id = jc->user_id;
            lj->call_uids = malloc((size_t)na * sizeof *lj->call_uids);
            if (lj->call_uids) { memcpy(lj->call_uids, added, (size_t)na * sizeof *added); lj->n_call_uids = (uint16_t)na; }
            oc_dbwriter_submit(g_call_dbw, lj);
        }
        call_send_state(ep, conns, c, 0);
        call_push_invites(c, added, na, jc->user_id);
        break;
    }
    case OC_RES_CALL_STARTED: {
        /* A call's row is made (CALLS.md §1). The message it leaves in the
         * conversation it was started from goes to that conversation as any
         * message does, notifying nobody; then the call is held here and its
         * starter put in it -- unless the starter went, or started or joined
         * something else, meanwhile: then nobody is in it and it ends at once. */
        if (r->message_id) {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_slice body = { r->body, r->body_len };
            oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OC_MSG_KIND_CALL,
                               body, 0, {{0}}, {0}, 0, 0, r->call_id, {0} };
            oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
            size_t blen = w.len;
            fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
            fanout_actions(ep, conns, r);   /* "not an action", as every live message is answered (ARCH-115) */
        }
        conn *jc = find_by_id(conns, r->conn_id);
        call_t *c = NULL;
        if (jc && jc->authed && r->gen == jc->call_gen && g_relay)
            c = call_new(r->call_id, r->user_id, r->server_time, "", r->channel_id);
        if (!c) {
            if (g_call_dbw) {
                oc_job *ej = oc_job_new(OC_JOB_CALL_LOG, 0);
                if (ej) { ej->call_id = r->call_id; ej->call_log = OC_CALL_LOG_END; ej->call_reason = OC_CALL_END_LEFT;
                          oc_dbwriter_submit(g_call_dbw, ej); }
            }
            if (jc && jc->authed && r->gen == jc->call_gen)
                send_call_error(ep, jc, OC_ERR_CALL_UNAVAILABLE, g_relay ? "too many calls" : "calls are unavailable");
            break;
        }
        if (r->call_subject) snprintf(c->subject, sizeof c->subject, "%s", r->call_subject);
        c->chat_channel = r->call_chat;
        call_add_invitee(c, r->user_id);
        uint64_t added[OC_MAX_CALL_INVITES];
        int na = r->n_call_uids ? call_add_invites(c, r->call_uids, r->n_call_uids, added) : 0;
        if (na < 0) na = 0;   /* the writer took no more than fit beside the starter */
        call_join_conn(ep, conns, c, jc, r->call_key, r->call_codecs);
        c = call_find(r->call_id);
        if (c && na > 0) call_push_invites(c, added, na, r->user_id);
        break;
    }
    case OC_RES_CALL_ERR: {
        if (r->err_code == OC_ERR_RECORDING_UNAVAILABLE) {   /* the recordings' space is used up */
            call_t *rc = call_find(r->call_id);
            if (rc) rc->rec_pending = 0;
        }
        conn *jc = find_by_id(conns, r->conn_id);
        if (!jc) break;
        if (r->gen && r->gen != jc->call_gen) break;   /* a start overtaken: nobody is waiting */
        send_call_error(ep, jc, r->err_code, r->err_code == OC_ERR_CALL_SUBJECT ? "a call needs a subject"
                                           : r->err_code == OC_ERR_RECORDING_UNAVAILABLE ? "recording is unavailable"
                                           : r->err_code == OC_ERR_NOT_A_MEMBER ? "not invited to this call"
                                                                                : "call refused");
        break;
    }
    case OC_RES_RECORDING_STARTED: {
        /* The recording's row is made: the Recorder joins, if the call still
         * wants it; otherwise the row is closed as stopped, with nothing in it. */
        call_t *c = call_find(r->call_id);
        if (c && c->rec_pending && !c->rec) {
            call_rec_begin(ep, conns, c, r->rec_id, r->user_id);
        } else if (g_call_dbw) {
            oc_job *j = oc_job_new(OC_JOB_RECORDING_STOP, 0);
            if (j) { j->rec_id = r->rec_id; oc_dbwriter_submit(g_call_dbw, j); }
        }
        break;
    }
    case OC_RES_REC_PEOPLE: {
        call_t *c = call_find(r->call_id);
        for (size_t i = 0; c && c->rec && i < r->n_rec_people; i++)
            oc_callrec_person(c->rec, r->rec_people[i].user, r->rec_people[i].name, r->rec_people[i].avatar_key);
        break;
    }
    case OC_RES_RECORDINGS_PENDING: {
        /* Recordings the daemon stopped before making: made now. */
        for (size_t i = 0; g_callrec && i < r->n_recs; i++)
            oc_callrec_worker_submit(g_callrec, r->rec_ids[i], r->rec_spools[i]);
        break;
    }
    case OC_RES_RECORDING_DONE: {
        /* The recording, in the call's chat: its people are sent the message
         * carrying it, as any message with a file. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice body = { r->body, r->body_len };
        oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OC_MSG_KIND_MESSAGE,
                           body, 0, {{0}}, {0}, 0, 0, 0, {0} };
        broadcast_set_attach(&b, r->attach, r->n_attach);
        oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        fanout_actions(ep, conns, r);
        break;
    }
    case OC_RES_CALL_FRAME: {
        /* An answer the writer encoded whole: Calls home's history or a call's page. */
        conn *jc = find_by_id(conns, r->conn_id);
        if (jc && r->frame) call_send(ep, jc, r->frame, r->frame_len);
        break;
    }
    case OC_RES_CALL_DELETED: {
        /* Gone from the call's page: every connection of its people is told, the
         * deleter's too, and a recording's bytes go off-thread. */
        oc_call_delete cd = { r->call_id, r->call_del_what, r->call_del_id };
        uint8_t buf[64];
        oc_wbuf_init(&w, buf, sizeof buf);
        if (oc_encode_call_delete(&w, OC_PROTOCOL_VERSION, OC_MSG_CALL_DELETED, &cd) == OC_OK) {
            uint64_t gen = ++g_fan_gen;
            call_send_users(ep, r->members, r->n_members, gen, buf, w.len);
            conn *dc = find_by_id(conns, r->conn_id);
            if (dc && dc->fan_gen != gen) call_send(ep, dc, buf, w.len);
        }
        for (size_t i = 0; i < r->n_reclaim; i++) {
            oc_xfer_job *dj = oc_xfer_job_new(OC_XFER_DELETE, 0);
            if (!dj) break;
            dj->key = strdup(r->reclaim[i].storage_key ? r->reclaim[i].storage_key : "");
            dj->attachment_id = r->reclaim[i].attachment_id;
            if (!dj->key) { oc_xfer_job_free(dj); break; }
            oc_xferpool_submit(g_xfers, dj);
        }
        break;
    }
    case OC_RES_CALL_EVENT: {
        /* A call's message, brought up to date as the call is renamed or ends
         * (CALLS.md §1): to the conversation's connected members, as an edit
         * of the daemon's own. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice body = { r->body, r->body_len };
        oc_msg_edited m = { r->message_id, r->channel_id, r->author_id, r->server_time, body };
        oc_encode_msg_edited(&w, OC_PROTOCOL_VERSION, &m);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        fanout_actions(ep, conns, r);   /* "not an action", as every live message frame is answered (ARCH-115) */
        break;
    }
    case OC_RES_NOTICE: {
        /* The workspace's notice, to the conversation's connected members as
         * any message is. It notifies nobody and counts as unread for nobody:
         * the clients know its sender (USER_LIST `flags`). */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_slice body = { r->body, r->body_len };
        oc_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OC_MSG_KIND_MESSAGE,
                           body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0} };
        oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        fanout_actions(ep, conns, r);
        break;
    }
    case OC_RES_UNFURL_STORED: {
        /* Fan the stored preview to every connected member (REQ-222). The same
         * shape as an edit fan-out; there is no requester to ack — the job was
         * the unfurl worker's. */
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        oc_unfurl uf = { r->message_id, r->channel_id,
                         oc_slice_str(r->unf_url ? r->unf_url : ""),
                         oc_slice_str(r->unf_title ? r->unf_title : ""),
                         oc_slice_str(r->unf_descr ? r->unf_descr : "") };
        oc_encode_unfurl(&w, OC_PROTOCOL_VERSION, &uf);
        size_t blen = w.len;
        fanout_members(ep, conns, r->members, r->n_members, 0, g_enc, blen);
        break;
    }
    default: break;
    }
}

/* --- Backfill replay (OC_BF_SLICE) ------------------------------------------
 *
 * The frames a BACKFILL_OK becomes, one at a time, in the order they always
 * went: each missed message as a BROADCAST (and a THREAD_META after one with
 * replies, REQ-060), then the pins, this user's saved marks, the reactions, the
 * link previews, the forwards, the actions and the polls for them -- a
 * BROADCAST carries none of those, so a replay without them loses each on
 * reload -- then BACKFILL_DONE. */
enum { BF_MSG, BF_META, BF_PIN, BF_SAVED, BF_COLLAPSED, BF_REACT, BF_UNFURL, BF_FWD, BF_ACT, BF_POLL, BF_TODO, BF_DONE, BF_END };

/* Encode the head result's next frame into g_enc: its length, or 0 when the
 * result has no frames left. */
static size_t backfill_next(conn *c) {
    oc_dbres *r = c->bf[0];
    oc_wbuf w;
    for (;;) {
        size_t i = c->bf_i;
        oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
        switch (c->bf_phase) {
        case BF_MSG: {
            if (i >= r->n_replay) { c->bf_phase = BF_PIN; c->bf_i = 0; continue; }
            oc_replay_msg *m = &r->replay[i];
            oc_slice body = { m->body, m->body_len };
            oc_broadcast b = { m->message_id, m->channel_id, m->author_id, m->server_time, m->kind, body, 0, {{0}}, {0}, m->broadcast_stored, 0, 0, {0} };
            broadcast_set_attach(&b, m->attach, m->n_attach);
            b.author_name = oc_slice_str(m->author_name ? m->author_name : "");
            b.parent_id = m->parent_id;   /* a reply also in the channel, with its thread (REQ-062) */
            b.call_id = m->call_id;       /* a call message's call (CALLS.md §1) */
            b.via = oc_slice_str(m->via ? m->via : "");   /* the AI client it came through */
            oc_encode_broadcast(&w, OC_PROTOCOL_VERSION, &b);
            c->bf_phase = BF_META;
            return w.len;
        }
        case BF_META: {
            oc_replay_msg *m = &r->replay[i];
            c->bf_phase = BF_MSG; c->bf_i = i + 1;
            if (m->reply_count <= 0) continue;
            oc_thread_meta tm = { .message_id = m->message_id, .reply_count = m->reply_count,
                                   .last_reply_at = m->last_reply_at, .n_repliers = m->n_repliers };
            memcpy(tm.repliers, m->repliers, sizeof tm.repliers);
            oc_encode_thread_meta(&w, OC_PROTOCOL_VERSION, &tm);
            return w.len;
        }
        case BF_PIN: {
            if (i >= r->n_replay) { c->bf_phase = BF_SAVED; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].pinned_by && !r->replay[i].pinned_at) continue;
            oc_pin_updated pu = { r->replay[i].message_id, r->replay[i].channel_id,
                                  r->replay[i].pinned_by, OC_PIN_ADD,
                                  r->replay[i].pinned_at };
            oc_encode_pin_updated(&w, OC_PROTOCOL_VERSION, &pu);
            return w.len;
        }
        case BF_SAVED: {
            /* Private (REQ-231): only down this connection, keyed to the requester. */
            if (i >= r->n_replay) { c->bf_phase = BF_COLLAPSED; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].saved) continue;
            oc_saved_updated su = { r->replay[i].message_id, OC_SAVE_ADD,
                                    r->replay[i].saved_at, r->replay[i].remind_at };
            oc_encode_saved_updated(&w, OC_PROTOCOL_VERSION, &su);
            return w.len;
        }
        case BF_COLLAPSED: {
            /* As private as saved (migration 0070): this connection only. */
            if (i >= r->n_replay) { c->bf_phase = BF_REACT; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].collapsed) continue;
            oc_set_collapsed sc = { r->replay[i].message_id, 1 };
            oc_encode_collapsed_updated(&w, OC_PROTOCOL_VERSION, &sc);
            return w.len;
        }
        case BF_REACT: {
            /* op=ADD with the aggregate count reconstructs the chip; user_id is
             * the requester when they reacted, which marks the chip as theirs. */
            if (i >= r->n_rreact) { c->bf_phase = BF_UNFURL; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            oc_reaction_updated ru = { r->rreact[i].message_id, r->rreact[i].channel_id,
                                       r->rreact[i].user_id,
                                       oc_slice_str(r->rreact[i].emoji ? r->rreact[i].emoji : ""),
                                       OC_REACT_ADD, r->rreact[i].count };
            oc_encode_reaction_updated(&w, OC_PROTOCOL_VERSION, &ru);
            return w.len;
        }
        case BF_UNFURL: {
            if (i >= r->n_runfurl) { c->bf_phase = BF_FWD; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            oc_unfurl uf = { r->runfurl[i].message_id, r->runfurl[i].channel_id,
                             oc_slice_str(r->runfurl[i].url ? r->runfurl[i].url : ""),
                             oc_slice_str(r->runfurl[i].title ? r->runfurl[i].title : ""),
                             oc_slice_str(r->runfurl[i].descr ? r->runfurl[i].descr : "") };
            oc_encode_unfurl(&w, OC_PROTOCOL_VERSION, &uf);
            return w.len;
        }
        case BF_FWD: {
            if (i >= r->n_rfwd) { c->bf_phase = BF_ACT; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            oc_forward fw = { r->rfwd[i].message_id, r->rfwd[i].channel_id,
                              r->rfwd[i].src_channel, r->rfwd[i].src_message,
                              r->rfwd[i].src_author,
                              oc_slice_str(r->rfwd[i].excerpt ? r->rfwd[i].excerpt : ""),
                              r->rfwd[i].n_attach,
                              oc_slice_str(r->rfwd[i].attach_name ? r->rfwd[i].attach_name : ""),
                              r->rfwd[i].src_action };
            oc_encode_forward(&w, OC_PROTOCOL_VERSION, &fw);
            return w.len;
        }
        case BF_ACT: {
            if (i >= r->n_ract) { c->bf_phase = BF_POLL; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!encode_action_entry(&w, &r->ract[i])) continue;
            return w.len;
        }
        case BF_POLL: {
            /* Polls (REQ-225), down this connection only, so each carries the
             * requester's own selection. */
            if (i >= r->n_rpoll) { c->bf_phase = BF_TODO; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!encode_poll_entry(&w, &r->rpoll[i], 1)) continue;
            return w.len;
        }
        case BF_TODO: {
            /* To-do lists, each as it stands now. */
            if (i >= r->n_rtodo) { c->bf_phase = BF_DONE; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!encode_todo_entry(&w, &r->rtodo[i])) continue;
            return w.len;
        }
        case BF_DONE: {
            c->bf_phase = BF_END;
            oc_backfill_done done = { r->high_water, r->truncated };
            oc_encode_backfill_done(&w, OC_PROTOCOL_VERSION, &done);
            return w.len;
        }
        default:
            return 0;
        }
    }
}

/* Move the replay on by a slice: frames while little is waiting to be written,
 * then, once every queued replay is out, the frames that waited behind them, by
 * the same measure. -1 when the output cap is reached (the caller closes). */
static int backfill_pump(conn *c) {
    if (!c->bf_n && !c->dq_len) return 0;
    c->bf_pumping = 1;
    int rc = 0;
    for (int frames = 0; c->bf_n && frames < OC_BF_SLICE; ) {
        if (pending_out(c) >= OC_BF_SOFT) goto out;
        size_t len = backfill_next(c);
        if (!len) {
            oc_dbres_free(c->bf[0]);
            memmove(&c->bf[0], &c->bf[1], (size_t)(c->bf_n - 1) * sizeof c->bf[0]);
            c->bf_n--;
            c->bf_phase = BF_MSG; c->bf_i = 0;
            continue;
        }
        if (out_append(c, g_enc, len) != 0) { rc = -1; goto out; }
        frames++;
    }
    if (!c->bf_n && c->dq_len) {
        size_t pending = pending_out(c);
        size_t room = pending < OC_BF_SOFT ? OC_BF_SOFT - pending : 0;
        size_t n = c->dq_len < room ? c->dq_len : room;
        if (n) {
            if (out_append(c, c->dq, n) != 0) { rc = -1; goto out; }
            memmove(c->dq, c->dq + n, c->dq_len - n);
            c->dq_len -= n;
        }
    }
out:
    c->bf_pumping = 0;
    return rc;
}

/* A BACKFILL_OK arrives: the connection takes the result and starts replaying
 * it. The result is freed here whatever happens to the connection. */
static void backfill_accept(int ep, conn **conns, oc_dbres *r) {
    conn *c = find_by_id(conns, r->conn_id);
    if (!c) { oc_dbres_free(r); return; }
    if (c->bf_n == OC_BF_QUEUE) { oc_dbres_free(r); conn_close(ep, conns, c->fd); return; }
    c->bf[c->bf_n++] = r;
    if (backfill_pump(c) < 0 || flush_out(c) < 0) { conn_close(ep, conns, c->fd); return; }
    update_interest(ep, c);
}

/* --- Main loop ---------------------------------------------------------- */


/* Collect one finished blob job (ARCH-69) and advance that transfer.
 *
 * The connection may have closed while the job was with a worker, which is the
 * case this whole design exists to make safe: the handle travels with the job,
 * so if the connection is gone we still own something valid and release it here
 * rather than leaking it. Nothing dereferences a stale `conn *` — the job
 * carries a conn_id and connection ids are never reused. */
/* Run the storage maintenance pass if its interval has elapsed (ARCH-78).
 *
 * Driven by the net loop's regular tick rather than by incoming writes: an idle
 * tenant is exactly the one whose disk fills with nothing prompting a cleanup,
 * so piggybacking on traffic (the way ARCH-44's idempotency prune does) would
 * stop precisely when it matters most. The pass itself is a DB job — finding
 * what to reclaim is a query — and the bytes are deleted by the transfer pool
 * when the result comes back. */
/* Scheduled messages (REQ-224, ARCH-102), on their OWN interval. Storage
 * maintenance's five minutes is not a send time: a message scheduled for 09:00
 * arriving at 09:04 is a different product. Fifteen seconds is close enough that
 * nobody notices, and far enough apart that an idle workspace is not paying for
 * a query it never needs.
 *
 * Raised again immediately whenever one fires, so a backlog drains at queue
 * speed rather than one per tick — the flag is set by the result path below. */
/* The sweep's interval, from the configuration (config.c: fifteen seconds). */
static __thread uint64_t g_sched_tick_ms;   /* from the configuration, when the loop starts */
static uint64_t sched_tick_ms(void) { return g_sched_tick_ms; }

static void maybe_fire_scheduled(oc_dbwriter *dbw) {
    uint64_t now = now_ms();
    if (!g_sched_more && g_last_sched_ms && now - g_last_sched_ms < sched_tick_ms()) return;
    g_last_sched_ms = now;
    g_sched_more = 0;
    oc_job *j = oc_job_new(OC_JOB_FIRE_SCHEDULED, 0);   /* no connection owns this */
    if (j) oc_dbwriter_submit(dbw, j);
    /* Reminders on the same tick (REQ-283): within it of their time. */
    oc_job *rj = oc_job_new(OC_JOB_FIRE_REMINDERS, 0);
    if (rj) oc_dbwriter_submit(dbw, rj);
    /* And timed mutes that have run out (REQ-137), on the same tick. */
    oc_job *mj = oc_job_new(OC_JOB_EXPIRE_MUTES, 0);
    if (mj) oc_dbwriter_submit(dbw, mj);
}

/* Do-not-disturb changing with no frame to hang it on.
 *
 * Both halves end by the CLOCK rather than by anyone doing something. A pause
 * runs out (REQ-278); quiet hours begin at 18:00 and end at 09:00 (REQ-136).
 * Nothing needs to clear a passed pause stamp — every reader treats one as
 * absent — but other people were told the fact, and only a frame can untell
 * them. Without this the badge would be right only for whoever happened to
 * reconnect after the boundary.
 *
 * So: clear lapsed stamps, then re-announce any user whose DND answer differs
 * from what they were last announced as. Comparing rather than announcing every
 * tick is what keeps a quiet box quiet — this runs on every epoll turn. */
/* Presence broadcasts held past OC_PRESENCE_RATE_MAX, sent once the window
 * allows, carrying the state as it is by then. */
static void flush_deferred_presence(int ep, conn **conns) {
    if (!g_presence_deferred) return;
    g_presence_deferred = 0;
    uint64_t now = now_ms();
    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i];
        if (!c || !c->presence_deferred) continue;
        if (now - c->presence_rl.start < presence_rate_ms()) { g_presence_deferred = 1; continue; }
        c->presence_rl.start = now;
        c->presence_rl.count = 1;
        c->presence_deferred = 0;
        broadcast_presence(ep, conns, c->user_id, presence_of(conns, c->user_id));
    }
}

static void expire_snoozes(int ep, conn **conns) {
    uint64_t now = oc_clock_wall_ms();
    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i];
        if (!c || !c->authed || !c->dnd_until_ms || c->dnd_until_ms > now) continue;
        for (conn *u = user_head(c->user_id); u; u = u->u_next)   /* every connection they hold */
            u->dnd_until_ms = 0;
        g_dnd_dirty = 1;
    }

    /* The re-announce sweep walks every live connection, folding each one's
     * person through dnd_of — and this function runs on EVERY epoll turn,
     * which under a busy transfer is many times a second. Paying that per turn
     * put real work on the hot path for an answer that had not changed.
     *
     * Two things can change it, and neither needs the hot path:
     *
     *   the CLOCK, at minute granularity, because that is the resolution quiet
     *   hours are expressed in — so once a minute is not an approximation, it
     *   is exactly often enough;
     *
     *   a PERSON, which sets the dirty flag, because waiting up to a minute to
     *   tell everyone you just turned quiet hours on would be a visible lag.
     */
    static __thread uint64_t last_min;
    uint64_t this_min = now / 60000ull;
    if (!g_dnd_dirty && this_min == last_min) return;
    last_min = this_min;
    g_dnd_dirty = 0;

    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i];
        if (!c || !c->authed) continue;
        if ((uint8_t)dnd_of(conns, c->user_id) == c->dnd_announced) continue;
        /* broadcast_presence stamps every connection this user holds, so they
         * are announced once however many devices they are on. */
        broadcast_presence(ep, conns, c->user_id, presence_of(conns, c->user_id));
    }
}

/* The cache in front of S3, in the journal: on every pass while anything is
 * waiting for the store or the store is failing, and hourly otherwise. Nobody
 * has to act on it -- the uploader retries by itself -- but it is how anyone
 * looking can see that attachments are, or are not yet, off the box. */
static void log_blob_cache(uint64_t now) {
    static uint64_t last_ms;
    oc_blob_cache_stats cs;
    if (oc_blobstore_cache_stats(g_blobs, &cs) != 0) return;
    int waiting = cs.pending_count || cs.queued || cs.failures;
    if (!waiting && last_ms && now - last_ms < 3600ull * 1000) return;
    last_ms = now;
    char oldest[48] = "";
    if (cs.oldest_queued_ms && cs.oldest_queued_ms < now)
        snprintf(oldest, sizeof oldest, ", oldest %llus", (unsigned long long)((now - cs.oldest_queued_ms) / 1000));
    char budget[32];
    if (cs.budget_bytes == UINT64_MAX) snprintf(budget, sizeof budget, "unmeasured");
    else snprintf(budget, sizeof budget, "%llu MB", (unsigned long long)(cs.budget_bytes / (1024 * 1024)));
    fprintf(stderr, "openchimed: blob store: %llu not yet uploaded (%llu KB%s), %llu queued; "
                    "cache %llu MB of %s; %llu hits, %llu misses, %llu evicted, %llu uploaded, %llu swept%s%s\n",
            (unsigned long long)cs.pending_count, (unsigned long long)(cs.pending_bytes / 1024), oldest,
            (unsigned long long)cs.queued, (unsigned long long)(cs.cached_bytes / (1024 * 1024)), budget,
            (unsigned long long)cs.hits, (unsigned long long)cs.misses, (unsigned long long)cs.evictions,
            (unsigned long long)cs.uploaded, (unsigned long long)cs.swept,
            cs.failures ? "; last error: " : "", cs.failures ? cs.last_error : "");
}

static void maybe_run_maintenance(oc_dbwriter *dbw) {
    uint64_t now = now_ms();
    if (g_last_maint_ms && now - g_last_maint_ms < g_spol.interval_ms) return;
    g_last_maint_ms = now;

    /* Free space is measured on local disk only: an S3 store's is not ours to
     * sample, and a low local filesystem must not evict from S3 or refuse
     * uploads that would never have used it. Unmeasured, nothing is under
     * pressure and nothing is refused (storage.c); the sweeps below still run. */
    if (oc_blobstore_is_local(g_blobs)) oc_storage_sample(g_blob_dir, now, &g_sstat);
    else log_blob_cache(now);

    /* Eviction is the destructive tier, so it is requested only when free space
     * is genuinely below the watermark AND the operator left it enabled. The
     * orphan sweep runs every pass regardless: it frees bytes nobody was ever
     * promised, so there is no reason to wait for pressure. */
    int pressure = oc_storage_under_pressure(&g_sstat, &g_spol);

    oc_job *j = oc_job_new(OC_JOB_STORAGE_MAINT, 0);   /* no connection owns this */
    if (!j) return;
    j->maint_max_age_ms = g_spol.max_age_ms;
    j->maint_grace_ms   = g_spol.grace_ms;
    j->maint_batch      = g_spol.batch;
    j->maint_evict      = (pressure && g_spol.evict_enabled);
    j->audit_max_age_ms = g_spol.audit_max_age_ms;
    j->maint_rec_days   = (uint32_t)oc_config_get()->call_recording.days;   /* CALLS.md §8 */
    j->maint_retention_days = (uint32_t)oc_config_get()->retention_days;   /* REQ-250 */
    oc_dbwriter_submit(dbw, j);
}

/* Release notes fetched by the worker, each to the connection that asked, if it
 * is still here. */
static void deliver_release_notes(int ep, conn **conns) {
    /* A worker set after the loop started (or taken away) is taken up here,
     * at the top of the turn, before any request is read. */
    rn_sync(ep);
    oc_release_notes_worker *rn = g_rn_held;
    oc_rn_answer a;
    while (rn && oc_release_notes_next(rn, &a)) {
        conn *c = find_by_id(conns, a.conn_id);
        size_t len = 0;
        if (c && c->authed && rn_frame(&a, &len) == 0) send_bytes(ep, conns, c->fd, g_enc, len);
        oc_rn_answer_free(&a);
    }
}

/* Outgoing webhooks, each turn: what the worker finished goes to the writer
 * -- a delivery's outcome, or a checked creation to save -- and, once a second
 * while the worker has room, the deliveries due are asked for. */
static void owh_tick(int ep, conn **conns, oc_dbwriter *dbw) {
    oc_webhooks_out *o = __atomic_load_n(&g_owh, __ATOMIC_ACQUIRE);
    if (!o) return;
    oc_owh_result res;
    while (oc_webhooks_out_next(o, &res)) {
        if (res.check_tag) {
            owh_wait **pp = &g_owh_waits, *x = NULL;
            for (; *pp; pp = &(*pp)->next)
                if ((*pp)->tag == res.check_tag) { x = *pp; *pp = x->next; break; }
            if (!x) continue;
            conn *c = find_by_id(conns, x->conn_id);
            if (c && res.ok) {
                oc_job *j = oc_job_new(OC_JOB_OUTWH_CREATE, x->conn_id);
                if (j) {
                    j->user_id = x->user_id;
                    j->owh_url = strdup(x->url);
                    j->owh_events = strdup(x->events);
                    j->owh_n_channels = x->n_channels;
                    memcpy(j->owh_channels, x->channels, sizeof j->owh_channels);
                    memcpy(j->owh_secret, x->secret, sizeof j->owh_secret);
                    j->owh_verified = 1;
                    oc_dbwriter_submit(dbw, j);
                }
            } else if (c) {
                oc_error e = { OC_ERR_WEBHOOK_UNVERIFIED, 0, { NULL, 0 }, oc_slice_str("the endpoint did not answer the check") };
                oc_wbuf w;
                oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
                if (oc_encode_error(&w, OC_PROTOCOL_VERSION, &e) == OC_OK) send_bytes(ep, conns, c->fd, g_enc, w.len);
            }
            owh_wait_free(x);
            continue;
        }
        oc_job *j = oc_job_new(OC_JOB_OUTWH_DONE, 0);
        if (!j) continue;
        j->owh_delivery = res.delivery;
        j->owh_ok = res.ok ? 1 : 0;
        j->owh_reason = strdup(res.reason);
        oc_dbwriter_submit(dbw, j);
    }
    uint64_t now = now_ms();
    int room = OC_OUTWH_INFLIGHT_MAX - oc_webhooks_out_pending(o);
    if (g_owh_taking || room <= 0 || now - g_owh_last_take < 1000) return;
    oc_job *j = oc_job_new(OC_JOB_OUTWH_TAKE, 0);
    if (!j) return;
    j->owh_limit = (uint16_t)room;
    g_owh_taking = 1;
    g_owh_last_take = now;
    oc_dbwriter_submit(dbw, j);
}

/* Recordings made, or not (CALLS.md §8): written to their rows. */
static void deliver_callrec_results(oc_dbwriter *dbw) {
    oc_callrec_result res;
    while (g_callrec && oc_callrec_worker_next_result(g_callrec, &res)) {
        oc_job *j = oc_job_new(OC_JOB_RECORDING_DONE, 0);
        if (!j) continue;
        j->rec_id = res.rec_id;
        if (res.status == OC_CALLREC_OK) {
            j->call_spool = strdup(res.key);
            j->exp_bytes = res.bytes;
            j->exp_duration_ms = res.duration_ms;
            memcpy(j->att_sha256, res.sha256, sizeof j->att_sha256);
        } else {
            j->rec_failed = 1;
            oc_job_set_body(j, res.reason, strlen(res.reason));
        }
        oc_dbwriter_submit(dbw, j);
    }
}

/* An export the worker finished (ARCH-135): record the copy, then start every
 * connection that was waiting for it. A waiter whose connection has gone, or
 * which moved on to something else, is simply dropped. */
static void deliver_export_results(int ep, conn **conns, oc_dbwriter *dbw) {
    oc_export_result res;
    while (g_export && oc_export_worker_next_result(g_export, &res)) {
        if (res.status == OC_EXPORT_OK) {
            oc_job *sj = oc_job_new(OC_JOB_EXPORT_STORE, 0);
            if (sj) {
                sj->attachment_id = res.attachment_id;
                sj->exp_version = strdup(g_export_codecs->version);
                sj->exp_blob_key = strdup(res.key);
                sj->exp_bytes = res.bytes;
                sj->exp_duration_ms = res.duration_ms;
                oc_dbwriter_submit(dbw, sj);
            }
            export_fresh *f = calloc(1, sizeof *f);
            if (f) {                                   /* held until its row is surely written */
                f->attachment_id = res.attachment_id;
                f->bytes = res.bytes;
                f->duration_ms = res.duration_ms;
                f->at_ms = now_ms();
                snprintf(f->key, sizeof f->key, "%s", res.key);
                f->next = g_export_fresh;
                g_export_fresh = f;
            }
        } else if (res.status == OC_EXPORT_FAILED) {
            fprintf(stderr, "export: attachment %llu failed: %s\n", (unsigned long long)res.attachment_id, res.reason);
        }
        for (size_t i = 0; i < res.n_req; i++) {
            export_wait **link = &g_export_waits;
            while (*link && (*link)->req_id != res.req_ids[i]) link = &(*link)->next;
            export_wait *wt = *link;
            if (!wt) continue;
            *link = wt->next;
            conn *c = find_by_id(conns, wt->conn_id);
            if (c && c->xfer.state == XFER_EXPORT_AWAIT_RENDER && c->xfer.export &&
                c->xfer.attachment_id == wt->attachment_id) {
                int fd = c->fd;
                if (res.status == OC_EXPORT_OK) {
                    c->xfer.state = XFER_NONE;              /* export_open_blob sets the next one */
                    export_open_blob(ep, conns, c, res.key, res.bytes, res.duration_ms);
                } else {
                    send_transfer_error(c, wt->attachment_id,
                                        res.status == OC_EXPORT_NOT_VIDEO ? OC_ERR_MEDIA_INVALID : OC_ERR_INTERNAL);
                    if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
                }
            }
            free(wt);
        }
        oc_export_result_free(&res);
    }
}

/* A connection that goes away while its export is being made leaves no waiter
 * behind: the export still finishes and is cached, it simply has nobody to send to. */
static void export_drop_waiters(uint64_t conn_id) {
    export_wait **link = &g_export_waits;
    while (*link) {
        export_wait *wt = *link;
        if (wt->conn_id == conn_id) { *link = wt->next; free(wt); continue; }
        link = &wt->next;
    }
}

#ifdef OC_TTS
/* While a read-aloud rendering runs no export starts (ARCH-135): the two
 * together would not fit in a managed box's memory. */
static int export_gate(void *ctx) { (void)ctx; return g_tts && oc_tts_worker_rendering(g_tts); }

#endif

#ifdef OC_TTS
/* A render the worker finished: record it, then start every connection that was
 * waiting for that handle. A waiter whose connection has gone, or which moved on
 * to something else, is simply dropped. */
static void deliver_tts_results(int ep, conn **conns, oc_dbwriter *dbw) {
    oc_tts_result res;
    while (g_tts && oc_tts_worker_next_result(g_tts, &res)) {
        if (res.status == OC_TTS_OK) {
            oc_job *sj = oc_job_new(OC_JOB_TTS_STORE, 0);
            if (sj) {
                memcpy(sj->tts_handle, res.handle, 32);
                sj->tts_model_version = strdup(g_tts_engine->version);
                sj->tts_blob_key = strdup(res.key);
                sj->tts_bytes = res.bytes;
                sj->tts_duration_ms = res.duration_ms;
                oc_dbwriter_submit(dbw, sj);
            }
            tts_fresh *f = sj && strlen(res.key) < OC_TTS_KEY_MAX ? calloc(1, sizeof *f) : NULL;
            if (f) {                                   /* held until its store answers */
                memcpy(f->handle, res.handle, 32);
                snprintf(f->key, sizeof f->key, "%s", res.key);
                f->bytes = res.bytes;
                f->duration_ms = res.duration_ms;
                f->next = g_tts_fresh;
                g_tts_fresh = f;
            }
        } else if (res.status == OC_TTS_FAILED) {
            fprintf(stderr, "tts: render failed: %s\n", res.reason);
        }
        tts_wait **link = &g_tts_waits;
        while (*link) {
            tts_wait *wt = *link;
            if (memcmp(wt->handle, res.handle, 32) != 0) { link = &wt->next; continue; }
            *link = wt->next;
            conn *c = find_by_id(conns, wt->conn_id);
            if (c && c->xfer.state == XFER_AUDIO_AWAIT_RENDER && c->xfer.audio) {
                int fd = c->fd;
                if (res.status == OC_TTS_OK) {
                    c->xfer.audio_duration_ms = res.duration_ms;
                    c->xfer.state = XFER_NONE;              /* audio_open_blob sets the next one */
                    audio_open_blob(ep, conns, c, res.key, res.bytes);
                } else {
                    send_transfer_error(c, wt->message_id,
                                        res.status == OC_TTS_NOTHING ? OC_ERR_NOT_RENDERABLE
                                                                     : OC_ERR_TTS_UNAVAILABLE);
                    if (conns[fd]) { flush_out(conns[fd]); update_interest(ep, conns[fd]); }
                }
            }
            free(wt);
        }
    }
}

/* A connection that goes away while its render is in flight leaves no waiter
 * behind: the render still finishes and is cached, it simply has no listener. */
static void tts_drop_waiters(uint64_t conn_id) {
    tts_wait **link = &g_tts_waits;
    while (*link) {
        tts_wait *wt = *link;
        if (wt->conn_id == conn_id) { *link = wt->next; free(wt); continue; }
        link = &wt->next;
    }
}
#endif

/* --- Image previews (ARCH-137) ------------------------------------------------
 * A finished upload that says it is an image is handed to a transfer worker,
 * which reads it, makes its two rungs and stores them (daemon/preview.c,
 * xferpool.c). The type the uploader gave only decides whether to look: the
 * worker goes by the file's own bytes. Nothing of it reaches the uploader; an
 * image that gets no preview is simply served whole. */
static void preview_submit(uint64_t attachment_id, const char *storage_key, const char *mime) {
    const oc_config *cfg = oc_config_get();
    if (!cfg->previews.enabled || !g_xfers || !storage_key || !*storage_key || !mime ||
        strncmp(mime, "image/", 6) != 0)
        return;
    oc_xfer_job *j = oc_xfer_job_new(OC_XFER_PREVIEW, 0);
    if (!j) return;
    j->attachment_id = attachment_id;
    j->pv = calloc(1, sizeof *j->pv);
    j->key = strdup(storage_key);
    if (!j->pv || !j->key) { oc_xfer_job_free(j); return; }
    j->pv->lim.inline_px = (uint32_t)cfg->previews.inline_px;
    j->pv->lim.expanded_px = (uint32_t)cfg->previews.expanded_px;
    j->pv->lim.max_bytes = cfg->previews.max_bytes;
    j->pv->lim.max_pixels = cfg->previews.max_pixels;
    j->pv->lim.timeout_ms = (uint32_t)cfg->previews.timeout_ms;
    /* Each rung under its original's key and its number: an attachment's key is
     * hex alone, so these can name nothing else. */
    for (int i = 0; i < OC_PREVIEW_RUNGS; i++) {
        size_t n = strlen(storage_key) + 3;
        j->pv->keys[i] = malloc(n);
        if (!j->pv->keys[i]) { oc_xfer_job_free(j); return; }
        snprintf(j->pv->keys[i], n, "%s-%d", storage_key, i + 1);
    }
    oc_xferpool_submit(g_xfers, j);
}

/* A preview job back from its worker: the rows for what it made, and the
 * original's dimensions whatever it made. */
static void preview_done(oc_dbwriter *dbw, oc_xfer_job *j) {
    oc_xfer_preview *pv = j->pv;
    if (!pv) return;
    if (pv->status != OC_PREVIEW_MADE && pv->status != OC_PREVIEW_SMALL && pv->status != OC_PREVIEW_PASSTHROUGH)
        fprintf(stderr, "openchimed: attachment %llu: no preview (%s)\n", (unsigned long long)j->attachment_id,
                oc_preview_status_name(pv->status));
    if (!pv->stored && !(pv->width && pv->height)) return;
    oc_job *sj = oc_job_new(OC_JOB_PREVIEW_STORE, 0);
    if (!sj) return;
    sj->attachment_id = j->attachment_id;
    sj->pv_width = pv->width;
    sj->pv_height = pv->height;
    if (pv->stored) {
        sj->pv_count = OC_PREVIEW_RUNGS;
        for (int i = 0; i < OC_PREVIEW_RUNGS; i++) {
            sj->pv_keys[i] = pv->keys[i];          /* moved */
            pv->keys[i] = NULL;
            sj->pv_mime[i] = strdup(pv->rung_mime[i] ? pv->rung_mime[i] : "");
            sj->pv_w[i] = pv->rung_w[i];
            sj->pv_h[i] = pv->rung_h[i];
            sj->pv_size[i] = pv->rung_size[i];
        }
    }
    oc_dbwriter_submit(dbw, sj);
}

static void deliver_xfer_result(int ep, conn **conns, oc_dbwriter *dbw, oc_xfer_job *j) {
    if (j->op == OC_XFER_PREVIEW) { preview_done(dbw, j); return; }
    conn *c = find_by_id(conns, j->conn_id);
    if (!c) {
        /* Orphaned: release whatever the job is still holding, off-thread. */
        if (j->bw) {
            oc_xfer_job *ab = oc_xfer_job_new(OC_XFER_ABORT, 0);
            if (ab) { ab->bw = j->bw; oc_xferpool_submit(g_xfers, ab); }
        }
        if (j->br) {
            oc_xfer_job *cl = oc_xfer_job_new(OC_XFER_CLOSE, 0);
            if (cl) { cl->br = j->br; oc_xferpool_submit(g_xfers, cl); }
        }
        return;
    }

    conn_xfer *x = &c->xfer;
    int fd = c->fd;
    oc_wbuf w;

    /* The job is done, so the connection owns its transfer state again. Clear
     * this before anything below, since xfer_reset consults it to decide
     * whether a handle is ours to release. */
    x->in_flight = 0;

    /* A stale completion for a transfer the client already abandoned (it sent
     * TRANSFER_CANCEL, or started a new one). Release the handle and stop. */
    if (j->attachment_id && x->attachment_id != j->attachment_id) {
        if (j->bw) {
            oc_xfer_job *ab = oc_xfer_job_new(OC_XFER_ABORT, 0);
            if (ab) { ab->bw = j->bw; oc_xferpool_submit(g_xfers, ab); }
        }
        if (j->br) {
            oc_xfer_job *cl = oc_xfer_job_new(OC_XFER_CLOSE, 0);
            if (cl) { cl->br = j->br; oc_xferpool_submit(g_xfers, cl); }
        }
        update_interest(ep, c);
        return;
    }

    switch (j->op) {
    case OC_XFER_OPEN_W:
        if (j->rc != 0 || !j->bw || x->state != XFER_UP_AWAIT_OPEN) {
            if (j->bw) {   /* opened, but the client moved on */
                oc_xfer_job *ab = oc_xfer_job_new(OC_XFER_ABORT, 0);
                if (ab) { ab->bw = j->bw; oc_xferpool_submit(g_xfers, ab); }
            }
            send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL);
            break;
        }
        x->bw = j->bw;
        if (!(x->sha = malloc(sizeof *x->sha))) {
            xfer_reset(x);   /* aborts the writer: no job is out */
            send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL);
            break;
        }
        mbedtls_sha256_init(x->sha);
        mbedtls_sha256_starts(x->sha, 0);
        x->state = XFER_UP_ACTIVE;
        {
            oc_upload_ready rd = { x->attachment_id, OC_ATTACH_CHUNK_SIZE, OC_UPLOAD_WINDOW };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_upload_ready(&w, OC_PROTOCOL_VERSION, &rd);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
        }
        break;

    case OC_XFER_WRITE:
        if (j->rc != 0 || x->state != XFER_UP_ACTIVE) {
            send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL);
            break;
        }
        /* The worker hashed what it stored; the digest comes back here. */
        x->sha = j->sha;
        j->sha = NULL;
        x->received += j->len;
        x->next_seq++;
        {
            oc_upload_ack ack = { x->attachment_id, x->next_seq };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_upload_ack(&w, OC_PROTOCOL_VERSION, &ack);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
        }
        break;

    case OC_XFER_COMMIT:
        if (j->rc != 0 || x->state != XFER_UP_AWAIT_COMMIT) {
            send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL);
            break;
        }
        {
            oc_job *fj = oc_job_new(OC_JOB_ATTACH_FINALIZE, c->conn_id);
            if (!fj) { send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL); break; }
            fj->user_id = c->user_id;
            fj->attachment_id = x->attachment_id;
            fj->att_size = x->received;
            memcpy(fj->att_sha256, x->digest, 32);
            xfer_submit(dbw, x, fj);
            x->state = XFER_UP_AWAIT_FINAL;
        }
        break;

    case OC_XFER_OPEN_R:
        if (j->rc != 0 || !j->br || x->state != XFER_DOWN_AWAIT_OPEN) {
            if (j->br) {
                oc_xfer_job *cl = oc_xfer_job_new(OC_XFER_CLOSE, 0);
                if (cl) { cl->br = j->br; oc_xferpool_submit(g_xfers, cl); }
            }
            /* A preview's bytes gone from under its row: the client is told the
             * preview is missing, and fetches the original. */
            send_transfer_error(c, j->attachment_id,
                                j->rc == OC_XFER_GONE ? (x->preview ? OC_ERR_PREVIEW_MISSING : OC_ERR_ATTACHMENT_GONE)
                                                      : OC_ERR_INTERNAL);
            break;
        }
        x->br = j->br;
        x->state = XFER_DOWN_ACTIVE;
        if (x->preview) {
            oc_preview_info pi = { x->attachment_id, x->preview, x->pv_w, x->pv_h,
                                   oc_slice_str(x->dl_mime ? x->dl_mime : ""), x->remaining };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_preview_info(&w, OC_PROTOCOL_VERSION, &pi);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
            download_pump(c);
            break;
        }
        if (x->export) {
            oc_export_info ei = { x->attachment_id, x->export_duration_ms, x->remaining };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_export_info(&w, OC_PROTOCOL_VERSION, &ei);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
            download_pump(c);
            break;
        }
        if (x->audio) {
            oc_audio_info ai = { x->audio_message_id, x->audio_duration_ms, x->remaining };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_audio_info(&w, OC_PROTOCOL_VERSION, &ai);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
            download_pump(c);
            break;
        }
        {
            oc_download_info di = { x->attachment_id,
                                    oc_slice_str(x->dl_filename ? x->dl_filename : ""),
                                    oc_slice_str(x->dl_mime ? x->dl_mime : ""),
                                    x->remaining, { x->dl_sha, 32 } };
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            oc_encode_download_info(&w, OC_PROTOCOL_VERSION, &di);
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
        }
        download_pump(c);
        break;

    case OC_XFER_READ:
        if (j->rc != 0 || j->len == 0 || x->state != XFER_DOWN_ACTIVE) {
            send_transfer_error(c, j->attachment_id, OC_ERR_INTERNAL);
            break;
        }
        {
            oc_wbuf_init(&w, g_enc, OC_MAX_FRAME_SIZE);
            if (x->audio) {
                oc_audio_chunk ac = { x->audio_message_id, x->next_seq, { j->data, j->len } };
                oc_encode_audio_chunk(&w, OC_PROTOCOL_VERSION, &ac);
            } else if (x->export) {
                oc_export_chunk ec = { x->attachment_id, x->next_seq, { j->data, j->len } };
                oc_encode_export_chunk(&w, OC_PROTOCOL_VERSION, &ec);
            } else if (x->preview) {
                oc_preview_chunk pc = { x->attachment_id, x->preview, x->next_seq, { j->data, j->len } };
                oc_encode_preview_chunk(&w, OC_PROTOCOL_VERSION, &pc);
            } else {
                oc_download_chunk ch = { x->attachment_id, x->next_seq, { j->data, j->len } };
                oc_encode_download_chunk(&w, OC_PROTOCOL_VERSION, &ch);
            }
            if (out_append(c, g_enc, w.len) != 0) { conn_close(ep, conns, fd); return; }
        }
        x->next_seq++;
        x->remaining -= (uint64_t)j->len;
        download_pump(c);                      /* ask for the next slice */
        break;

    case OC_XFER_ABORT:
    case OC_XFER_CLOSE:
    case OC_XFER_DELETE:
    case OC_XFER_PREVIEW:                       /* belongs to no connection */
        break;                                  /* submitted fire-and-forget */
    }

    if (!conns[fd]) return;                     /* closed above */
    /* An upload write just finished: resume draining the frames that arrived
     * while we were paused, then re-arm EPOLLIN via update_interest. */
    if (j->op == OC_XFER_WRITE && !x->in_flight) {
        if (drain_frames(ep, conns, c, dbw) < 0) { conn_close(ep, conns, fd); return; }
        if (!conns[fd]) return;
    }
    if (flush_out(c) < 0) { conn_close(ep, conns, fd); return; }
    if (conns[fd]) update_interest(ep, c);
}

/* --- Allowed networks (REQ-192) ----------------------------------------------
 * With OPENCHIME_ALLOWED_NETWORKS set, the TLS port closes a client outside it
 * before any TLS or sign-in work: a direct peer at accept, a proxied one as soon
 * as its forwarder's header names it. The health port is never restricted, so a
 * platform's probe is never refused. Refusals are counted, and said at most once
 * a minute with how many and the last address, so a scan cannot flood the log. */
static uint64_t g_net_refused;          /* every refusal since start; atomic */
static uint64_t g_net_refused_said;     /* the count when it was last said */
static uint64_t g_net_refused_said_ms;  /* when; 0: never */

uint64_t oc_netloop_refused_networks(void) { return __atomic_load_n(&g_net_refused, __ATOMIC_RELAXED); }

/* NULL `allowed` is no list: everyone. */
static int network_allowed(const oc_trusted_proxies *allowed, const struct sockaddr_storage *ss) {
    return !allowed || oc_trusted_proxies_match(allowed, ss);
}

/* The same for an address as text, as a forwarder's header gives it; one that
 * does not parse is outside any list. */
static int network_allowed_text(const oc_trusted_proxies *allowed, const char *src) {
    if (!allowed) return 1;
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof ss);
    struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
    if (inet_pton(AF_INET, src, &v4->sin_addr) == 1) v4->sin_family = AF_INET;
    else if (inet_pton(AF_INET6, src, &v6->sin6_addr) == 1) v6->sin6_family = AF_INET6;
    else return 0;
    return oc_trusted_proxies_match(allowed, &ss);
}

static void network_refused(const char *src) {
    uint64_t total = __atomic_add_fetch(&g_net_refused, 1, __ATOMIC_RELAXED);
    uint64_t now = now_ms();
    if (g_net_refused_said_ms && now - g_net_refused_said_ms < 60000) return;
    fprintf(stderr, "openchimed: closed %llu connection(s) from outside OPENCHIME_ALLOWED_NETWORKS "
                    "since this was last said; the last from %s\n",
            (unsigned long long)(total - g_net_refused_said), src[0] ? src : "an unknown address");
    g_net_refused_said = total;
    g_net_refused_said_ms = now;
}

/* Take every connection waiting on a listener and hand each to the I/O threads:
 * the TLS port's, or the plaintext health port's (`plain`, ARCH-25). Both are
 * counted against their source under the same per-address cap; only the TLS
 * port's are held to the allowed networks. */
static void accept_all(int lfd, int plain, conn **conns, const oc_trusted_proxies *trusted,
                       const oc_trusted_proxies *allowed, int max_per_ip, uint32_t send_rate_max) {
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int cfd = accept(lfd, (struct sockaddr *)&ss, &sl);
        if (cfd < 0) break;
        if (cfd >= OC_NETLOOP_MAX_FD || set_nonblock(cfd) < 0) { close(cfd); continue; }
        /* Peer IP (for the accept throttle + per-source auth limit). */
        char src[46] = {0};
        oc_listen_peer_text(&ss, src, sizeof src);
        /* A trusted forwarder speaks for somebody else, and says who in a
         * header: the cap is applied once that is read, to the client
         * it names rather than to the forwarder. The health port reads no
         * header: an orchestrator probes it directly. */
        int via_proxy = !plain && oc_trusted_proxies_match(trusted, &ss);
        /* A direct client outside the allowed networks is closed here, before
         * anything is spent on it; a proxied one once its header is read. */
        if (!plain && !via_proxy && !network_allowed(allowed, &ss)) {
            network_refused(src);
            close(cfd);
            continue;
        }
        /* Throttle a single IP before spending a conn/TLS context on it. */
        if (!via_proxy && max_per_ip > 0 && conns_from_ip(conns, src) >= max_per_ip) {
            close(cfd);
            continue;
        }
        conn *c = calloc(1, sizeof *c);
        if (!c) { close(cfd); continue; }
        c->fd = cfd;
        memcpy(c->source, src, sizeof c->source);
        c->send_rate_max = send_rate_max;
        c->conn_id = g_next_conn_id++;
        c->accepted_ms = now_ms();
        c->state = CONN_OPENING;
        if (index_add(c) != 0) { free(c); close(cfd); continue; }
        int rc = plain ? oc_ioloop_adopt_plain(g_io, cfd, c->conn_id, src)
                       : oc_ioloop_adopt(g_io, cfd, c->conn_id, src, via_proxy);
        if (rc != 0) {
            index_remove(c); free(c); close(cfd);
            continue;
        }
        conns[cfd] = c;
    }
}

/* Every startup failure says what failed and why, on stderr (ARCH-53), before
 * returning. A daemon that cannot serve used to be indistinguishable from one
 * that was asked to stop: six bare `return -1`s, and the last thing in the
 * journal was `healthz listening`. That cost about forty minutes of diagnosing
 * a daemon that logged nothing wrong. `errno` is read immediately, because
 * anything between the call and the message can overwrite it. */
#define NETLOOP_FAIL(op) \
    fprintf(stderr, "openchimed: cannot start: %s: %s\n", (op), strerror(errno))

static void loop_state_free(conn **conns) {
    free(conns);
    free(g_enc); g_enc = NULL;
    free(g_enc_participant); g_enc_participant = NULL;
    free(g_calls); g_calls = NULL;
    if (g_pdms) { for (int i = 0; i < OC_PDM_MAX; i++) if (g_pdms[i].id) pdm_free(&g_pdms[i]); }
    free(g_pdms); g_pdms = NULL;
}

/* The port `fd` is bound to, or 0. */
/* Whether this daemon listens on 127.0.0.1 only: a development daemon with
 * OPENCHIME_DEV_LOOPBACK on (`make run`), never a deployment. */
static int dev_loopback(void) {
    const oc_config *cfg = oc_config_get();
    return cfg->mode == OC_MODE_DEVELOPMENT && cfg->dev.loopback;
}

static int bound_port(int fd) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) return 0;
    if (ss.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    if (ss.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&ss)->sin_port);
    return 0;
}

static int netloop_serve(int port, oc_tls_server *tls, oc_dbwriter *dbw, volatile sig_atomic_t *stop);

int oc_netloop_run(int port, oc_tls_server *tls, oc_dbwriter *dbw,
                   volatile sig_atomic_t *stop) {
    return oc_netloop_run_ex(port, tls, dbw, stop, NULL);
}

int oc_netloop_run_ex(int port, oc_tls_server *tls, oc_dbwriter *dbw,
                      volatile sig_atomic_t *stop, oc_netloop_view *view) {
    g_view = view;
    int rc = netloop_serve(port, tls, dbw, stop);
    g_view = NULL;
    if (view) __atomic_store_n(&view->ended, 1, __ATOMIC_RELEASE);
    return rc;
}

static int netloop_serve(int port, oc_tls_server *tls, oc_dbwriter *dbw,
                         volatile sig_atomic_t *stop) {
    conn **conns = calloc(OC_NETLOOP_MAX_FD, sizeof *conns);
    /* The loop's own state (ARCH-22): a process may run more than one loop --
     * the test suites do -- and each has its own calls, encoders and timers. */
    g_enc = malloc(OC_MAX_FRAME_SIZE);
    g_enc_participant = malloc(OC_MAX_FRAME_SIZE);
    g_calls = calloc(OC_MAX_CALLS, sizeof *g_calls);
    g_pdms = calloc(OC_PDM_MAX, sizeof *g_pdms);
    g_sched_tick_ms = oc_config_get()->sched_tick_ms;
    g_last_sched_ms = 0; g_sched_more = 0; g_next_conn_id = 1;
    g_last_maint_ms = 0; g_dnd_dirty = 0;
#ifdef OC_TTS
    g_tts_waits = NULL;
#endif
#ifdef OC_STT
    g_stt_pend = NULL;
#endif
    if (!conns || !g_enc || !g_enc_participant || !g_calls || !g_pdms) {
        NETLOOP_FAIL("allocating the connection table");
        free(conns); free(g_enc); free(g_enc_participant); free(g_calls); free(g_pdms);
        g_enc = g_enc_participant = NULL; g_calls = NULL; g_pdms = NULL;
        return -1;
    }

    /* IPv6 and IPv4 on the one socket (listen.h). Named separately: "bind" on
     * the proto port is the one an operator can act on — the port is taken, or
     * is privileged and the unit lacks CAP_NET_BIND_SERVICE (ARCH-54) — and
     * lumping three calls under one message would hide which. */
    const char *op = "socket";
    int lfd = oc_listen_bind(SOCK_STREAM, port, dev_loopback(), &op);
    if (lfd < 0) {
        if (strcmp(op, "bind") == 0)
            fprintf(stderr, "openchimed: cannot start: bind port %d: %s\n",
                    port, strerror(errno));
        else
            NETLOOP_FAIL(op);
        loop_state_free(conns); return -1;
    }
    if (listen(lfd, 128) < 0) {
        NETLOOP_FAIL("listen"); close(lfd); loop_state_free(conns); return -1;
    }
    if (set_nonblock(lfd) < 0) {
        NETLOOP_FAIL("setting the listening socket non-blocking");
        close(lfd); loop_state_free(conns); return -1;
    }
    if (g_view) __atomic_store_n(&g_view->proto_port, bound_port(lfd), __ATOMIC_RELEASE);

    int ep = epoll_create1(0);
    if (ep < 0) { NETLOOP_FAIL("epoll_create1"); close(lfd); loop_state_free(conns); return -1; }
    int evfd = oc_dbwriter_eventfd(dbw);
    g_call_dbw = dbw;

    /* Attachment blob store (ARCH-70) + upload size cap (REQ-140). Bytes are
     * proxied through this loop to/from the store; keep it beside the daemon. */
    {
        const oc_config *cfg = oc_config_get();
        const char *bd = cfg->blob_dir;
        g_blobs = oc_blobstore_open(bd, cfg->s3.endpoint ? &cfg->s3 : NULL);
        if (!g_blobs) {
            /* The path is in the message because this is the failure that
             * actually happens: every path default points into `/data`, which
             * exists in the image and nowhere else, so it fires the moment the
             * daemon runs outside a container (CONFIG.md). */
            fprintf(stderr, "openchimed: cannot start: opening the blob store "
                            "at \"%s\": %s\n", bd ? bd : "(unset)", strerror(errno));
            close(ep); close(lfd); loop_state_free(conns); return -1;
        }
        /* With S3 the blob directory is its cache (blob_cache.c): it keeps to
         * a share of the room above the pressure point, and attachments kept
         * on disk before S3 was turned on are queued for it, in the
         * background. Only a managed box with a store prefix has the store
         * swept of what no row names. */
        if (!oc_blobstore_is_local(g_blobs)) {
            oc_blob_cache_policy cp;
            memset(&cp, 0, sizeof cp);
            uint64_t floor = __atomic_load_n(&g_cache_floor, __ATOMIC_RELAXED);
            cp.floor_bytes = floor ? floor : cfg->storage.pressure_bytes;
            cp.share_pct = OC_BLOB_CACHE_SHARE_PCT;
            if (cfg->deployment_mode == OC_DEPLOY_MANAGED && cfg->s3.prefix && *cfg->s3.prefix) {
                cp.referenced = oc_db_blob_referenced;
                cp.ref_ctx = (void *)cfg->db_path;
                cp.sweep_age_ms = OC_BLOB_SWEEP_AGE_MS;
            }
            oc_blobstore_cache_policy(g_blobs, &cp);
        }
        g_max_attach = OC_MAX_ATTACHMENT_SIZE;
        g_max_video  = cfg->max_video_size;

        /* Blob I/O runs here, off the net thread (ARCH-69): each in-flight
         * transfer holds a TLS session plus a chunk buffer, which has to stay
         * modest against the 256MB lean profile (REQ-210). */
        int nw = OC_XFER_WORKERS;
        snprintf(g_blob_dir, sizeof g_blob_dir, "%s", bd);
        g_spol = cfg->storage;
        memset(&g_sstat, 0, sizeof g_sstat);
        if (oc_blobstore_is_local(g_blobs)) {
            oc_storage_sample(g_blob_dir, now_ms(), &g_sstat);
            fprintf(stderr, "openchimed: storage maintenance every %llus, "
                            "max attachment age %llud, eviction %s, %llu MB free\n",
                    (unsigned long long)(g_spol.interval_ms / 1000),
                    (unsigned long long)(g_spol.max_age_ms / (24ull * 3600 * 1000)),
                    g_spol.evict_enabled ? "on" : "off",
                    (unsigned long long)(g_sstat.avail_bytes / (1024 * 1024)));
        } else {
            fprintf(stderr, "openchimed: storage maintenance every %llus, "
                            "max attachment age %llud; attachments in S3, the blob directory "
                            "its cache (%d%% of the free space above the pressure point)\n",
                    (unsigned long long)(g_spol.interval_ms / 1000),
                    (unsigned long long)(g_spol.max_age_ms / (24ull * 3600 * 1000)),
                    OC_BLOB_CACHE_SHARE_PCT);
        }

        g_xfers = oc_xferpool_start(g_blobs, nw);
        if (!g_xfers) {
            fprintf(stderr, "openchimed: cannot start: starting %d transfer "
                            "worker(s): %s\n", nw, strerror(errno));
            oc_blobstore_close(g_blobs); g_blobs = NULL;
            close(ep); close(lfd); loop_state_free(conns); return -1;
        }
    }

#ifdef OC_STT
    /* Voice input's recognition worker (ARCH-112), its own thread beside
     * read-aloud's so a long render never delays someone mid-sentence. No engine
     * or an operator who turned it off means no worker, and CAPABILITIES then
     * leaves "stt" out. The model loads on the first segment. */
    int stt_eventfd = -1;
    {
        const oc_config *cfg = oc_config_get();
        if (g_stt_engine && cfg->stt.enabled) {
            g_stt = oc_stt_worker_start(g_stt_engine, (size_t)OC_STT_QUEUE,
                                        (unsigned)OC_STT_IDLE_SECS * 1000u);
            if (!g_stt) {
                fprintf(stderr, "stt: cannot start the recognition worker; voice input is off\n");
            } else {
                stt_eventfd = oc_stt_worker_eventfd(g_stt);
                struct epoll_event sev;
                sev.events = EPOLLIN; sev.data.fd = stt_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, stt_eventfd, &sev);
                fprintf(stderr, "stt: voice input on, %s, queue %d, segments up to %ds, model idle %ds\n",
                        g_stt_engine->version, OC_STT_QUEUE, OC_STT_MAX_SECS, OC_STT_IDLE_SECS);
            }
        }
    }
#endif
    /* The export worker (ARCH-135), beside the transfer pool because it writes to
     * the same store. It runs only when the operator turned export on and this
     * daemon carries the codecs; its temporary files go in the data directory. */
    int export_eventfd = -1;
    g_export_waits = NULL; g_export_fresh = NULL; g_export_req_seq = 0;
    {
        const oc_config *cfg = oc_config_get();
        if (cfg->export_h264.enabled && !g_export_codecs) {
            fprintf(stderr, "export: OPENCHIME_H264_EXPORT is on, but this daemon was built without it (EXPORT=1); export is off\n");
        } else if (cfg->export_h264.enabled) {
            char tmp_dir[1100];
            snprintf(tmp_dir, sizeof tmp_dir, "%s/export", cfg->data_dir ? cfg->data_dir : ".");
            if (mkdir(tmp_dir, 0700) != 0 && errno != EEXIST)
                fprintf(stderr, "export: cannot make %s: %s\n", tmp_dir, strerror(errno));
#ifdef OC_TTS
            g_export = oc_export_worker_start(g_export_codecs, g_blobs, tmp_dir, export_gate, NULL);
#else
            g_export = oc_export_worker_start(g_export_codecs, g_blobs, tmp_dir, NULL, NULL);
#endif
            if (!g_export) {
                fprintf(stderr, "export: cannot start the export worker; export is off\n");
            } else {
                export_eventfd = oc_export_worker_eventfd(g_export);
                struct epoll_event xev;
                xev.events = EPOLLIN; xev.data.fd = export_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, export_eventfd, &xev);
                fprintf(stderr, "export: H.264 + MP3 export on (%s)\n", g_export_codecs->version);
            }
        }
    }
    /* The recordings' worker (CALLS.md §8), where calls may be recorded here:
     * it makes each stopped recording from its spool, and those the daemon
     * stopped in the middle of are given it again now. */
    g_callrec_fd = -1;
    callrec_ensure(ep, dbw);
    /* The outgoing webhooks' worker wakes the loop when it finishes one. */
    g_owh_taking = 0; g_owh_last_take = 0;
    g_rn_held = NULL; g_rn_fd = -1;
    rn_sync(ep);
    g_owh_fd = oc_webhooks_out_eventfd(__atomic_load_n(&g_owh, __ATOMIC_ACQUIRE));
    if (g_owh_fd >= 0) {
        struct epoll_event oev;
        memset(&oev, 0, sizeof oev);
        oev.events = EPOLLIN; oev.data.fd = g_owh_fd;
        epoll_ctl(ep, EPOLL_CTL_ADD, g_owh_fd, &oev);
    }
#ifdef OC_TTS
    g_tts_fresh = NULL;   /* another loop's store is not this one's */
    g_tts_out = NULL; g_n_tts_out = g_cap_tts_out = 0; g_tts_lookup_seq = 0;
    /* Read-aloud's render worker (ARCH-111), beside the transfer pool because it
     * writes to the same store. No engine (a daemon built without read-aloud) or
     * an operator who turned it off means no worker, and TTS_INFO then says the
     * feature is absent (REQ-295). The model itself loads on the first render. */
    int tts_eventfd = -1;
    {
        const oc_config *cfg = oc_config_get();
        if (g_tts_engine && cfg->tts.enabled) {
            g_tts = oc_tts_worker_start(g_tts_engine, g_blobs, (size_t)OC_TTS_QUEUE,
                                        (unsigned)OC_TTS_IDLE_SECS * 1000u);
            if (!g_tts) {
                fprintf(stderr, "tts: cannot start the render worker; read-aloud is off\n");
            } else {
                tts_eventfd = oc_tts_worker_eventfd(g_tts);
                struct epoll_event tev;
                tev.events = EPOLLIN; tev.data.fd = tts_eventfd;
                epoll_ctl(ep, EPOLL_CTL_ADD, tts_eventfd, &tev);
                fprintf(stderr, "tts: read-aloud on, %d voices, queue %d, model idle %ds\n",
                        g_tts_engine->voices, OC_TTS_QUEUE, OC_TTS_IDLE_SECS);
                /* WARM THE AUDITIONS. Every voice auditions with the same
                 * sentence, so there are exactly `voices` renderings to have, and
                 * having them is the difference between Play answering in a
                 * database read and answering in two seconds of model time
                 * (REQ-292). Done through the ordinary preview job, so a
                 * rendering that already exists is a probe and nothing more --
                 * the work happens once per deployment, not once per start. */
                if (g_tts_engine->preview && g_tts_engine->preview[0]) {
                    int warmed = 0;
                    for (int v = 0; v < g_tts_engine->voices; v++) {
                        oc_job *wj = oc_job_new(OC_JOB_TTS_PREVIEW, 0);
                        if (!wj) break;
                        wj->tts_warm = 1;
                        wj->message_id = 0;
                        wj->tts_voice = (uint8_t)v;
                        wj->tts_text = strdup(g_tts_engine->preview);
                        wj->tts_model_version = strdup(g_tts_engine->version);
                        tts_lookup_sent(wj);
                        oc_dbwriter_submit(dbw, wj);
                        warmed++;
                    }
                    fprintf(stderr, "tts: checking %d voice auditions are rendered\n", warmed);
                }
            }
        } else {
            fprintf(stderr, "tts: read-aloud off\n");
        }
    }
#endif

    /* Per-webhook rate limit (REQ-170); best-effort — if allocation fails the
     * endpoint still works, just unthrottled. */
    g_webhook_rl = oc_ratelimit_new(OC_WEBHOOK_RATE_MAX, OC_WEBHOOK_RATE_WINDOW, 1024);
    g_proof_rl = oc_ratelimit_new(OC_PROOF_RATE_MAX, OC_PROOF_RATE_WINDOW, 256);
    g_mcp_fail_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
    g_oa_reg_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
    g_oa_begin_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
    g_devcodes = oc_devcodes_new();
    g_websteps = oc_websteps_new();
    if (g_devcodes) {
        oc_devcodes_set_ttl(g_devcodes, __atomic_load_n(&g_device_ttl_ms, __ATOMIC_RELAXED));
        oc_devcodes_set_interval(g_devcodes, __atomic_load_n(&g_device_interval_s, __ATOMIC_RELAXED));
    }
    g_device_rl = oc_ratelimit_new(OC_DEVICE_LOOKUPS_MAX, OC_DEVICE_LOOKUPS_WINDOW, 1024);

    /* Per-source-IP concurrent-connection cap (config.h; development mode
     * may change it, 0 disabling it). Blunts a connection-exhaustion flood from one
     * host while staying generous enough for a large office behind one NAT.
     * The global cap is OC_NETLOOP_MAX_FD. */
    int max_per_ip = oc_config_get()->max_conns_per_ip;
    /* The send rate cap (REQ-190), read once as the per-address cap is, and
     * given to each connection: OC_SEND_RATE_MAX unless development mode sets
     * OPENCHIME_DEV_SEND_RATE (0: none). */
    uint32_t send_rate_max = (uint32_t)oc_config_get()->send_rate_max;
    /* Parsed once; main refuses to start on a list it cannot read, so NULL here is
     * the empty list and nobody is trusted. */
    oc_trusted_proxies *trusted = oc_trusted_proxies_parse(oc_config_get()->trusted_proxies, NULL, 0);
    /* The allowed networks (REQ-192), likewise read once; unset or empty is no
     * list, and everyone is served. */
    const char *nets = oc_config_get()->allowed_networks;
    oc_trusted_proxies *allowed = nets && nets[0] ? oc_trusted_proxies_parse(nets, NULL, 0) : NULL;

    /* The plaintext health port (ARCH-25), served by the same HTTP stack on the
     * same I/O threads. It answers only while this loop serves: a daemon that
     * cannot start never reports healthy. One that will not bind is said and
     * is not fatal -- the workspace serves without its probe, as it always has. */
    int hfd = -1;
    int hport = __atomic_load_n(&g_health_port, __ATOMIC_RELAXED);
    if (hport >= 0) {
        const char *hop = "socket";
        hfd = oc_listen_bind(SOCK_STREAM, hport, dev_loopback(), &hop);
        if (hfd >= 0) {
            hop = NULL;
            if (listen(hfd, 16) < 0)          hop = "listen";
            else if (set_nonblock(hfd) < 0)   hop = "setting non-blocking";
        }
        if (hop) {
            fprintf(stderr, "openchimed: healthz %s: %s\n", hop, strerror(errno));
            if (hfd >= 0) close(hfd);
            hfd = -1;
        } else {
            if (hport == 0) hport = bound_port(hfd);
            if (g_view) __atomic_store_n(&g_view->health_port, hport, __ATOMIC_RELEASE);
            fprintf(stderr, "openchimed: healthz listening on :%d\n", hport);
        }
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN; ev.data.fd = lfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev);
    if (hfd >= 0) {
        memset(&ev, 0, sizeof ev);
        ev.events = EPOLLIN; ev.data.fd = hfd;
        epoll_ctl(ep, EPOLL_CTL_ADD, hfd, &ev);
    }
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN; ev.data.fd = evfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, evfd, &ev);

    int xfd = oc_xferpool_eventfd(g_xfers);
    ev.events = EPOLLIN; ev.data.fd = xfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, xfd, &ev);

    /* Call media: the relay, on this loop (relay.h). A socket it cannot run on
     * leaves calls refused, which is said once, here. */
    g_relay = NULL;
    g_relay_ctx = (relay_ctx){ ep, conns };
    g_rec_conns = conns; g_rec_ep = ep;   /* the Recorder sends to them (CALLS.md §8) */
    g_loop_udp_port = __atomic_load_n(&g_audio_udp_port, __ATOMIC_RELAXED);
    g_loop_udp = __atomic_exchange_n(&g_audio_udp, -1, __ATOMIC_ACQ_REL);
    if (g_loop_udp >= 0) {
        oc_relay_hooks rh = { relay_gone, relay_tcp_send, relay_record };
        g_relay = oc_relay_open(g_loop_udp, &rh, &g_relay_ctx);
        if (g_relay) {
            ev.events = EPOLLIN; ev.data.fd = g_loop_udp;
            epoll_ctl(ep, EPOLL_CTL_ADD, g_loop_udp, &ev);
        } else {
            fprintf(stderr, "netloop: the call relay could not start; calls are off\n");
        }
    }

    /* The indexes. Twice the connections the table can hold, so neither map
     * passes half full (idmap.h); a user needs a connection to be in the
     * second. A failure here unwinds through the ordinary shutdown below. */
    g_live = calloc(OC_LIVE_CAP, sizeof *g_live);
    g_nlive = 0;
    int indexed = g_live && oc_idmap_init(&g_by_id, 2 * OC_NETLOOP_MAX_FD) == 0 &&
                  oc_idmap_init(&g_by_user, 2 * OC_NETLOOP_MAX_FD) == 0 && oc_srccount_init(&g_by_src, 2 * OC_NETLOOP_MAX_FD) == 0;
    if (!indexed) NETLOOP_FAIL("allocating the connection indexes");
    /* The I/O threads (ARCH-22): every accepted socket is theirs from here. */
    sites_init();
    /* A demo workspace counts its day (demolimits.h). The loop that makes the
     * counts frees them when it stops; no other loop touches them. */
    int own_demo_limits = 0;
    if (oc_config_get()->mode == OC_MODE_DEMO && !g_demo_limits) {
        g_demo_limits = oc_dl_new();
        own_demo_limits = 1;
    }
    g_io = indexed ? oc_ioloop_start(OC_IO_THREADS, tls, trusted, &g_tls_site, &g_health_site) : NULL;
    int iofd = -1;
    if (indexed && !g_io) { NETLOOP_FAIL("starting the I/O threads"); indexed = 0; }
    if (g_io) {
        iofd = oc_ioloop_eventfd(g_io);
        struct epoll_event iev; memset(&iev, 0, sizeof iev);
        iev.events = EPOLLIN; iev.data.fd = iofd;
        epoll_ctl(ep, EPOLL_CTL_ADD, iofd, &iev);
    }
    else fprintf(stderr, "netloop: listening on :%d\n", port);

    /* The listener takes connections and nothing is left to set up: this is the
     * moment a workspace can say it is up (a managed box claims its binding
     * here). Queued connections are served by the first cycle below. */
    if (indexed && g_ready) g_ready(g_ready_ctx);

    struct epoll_event events[64];
    uint64_t turn_start = 0;
    int db_more = 0, xfer_more = 0;   /* results left over from a bounded drain */
    int relay_more = 0;               /* datagrams left over from a bounded relay */
    int io_more = 0;                  /* I/O events left over from a bounded drain */
    uint64_t last_sweep = 0;
    /* While it serves, this thread is the loop's: a blob operation run on it
     * is counted, and ARCH-69 says there are none (blobstore.h). */
    oc_blobstore_mark_loop_thread(1);
    while (indexed && !__atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
        if (turn_start) stats_turn(mono_us() - turn_start);
        live_compact();   /* between turns: nothing is walking the list */
        /* Work carried over from the last turn is not waited for. */
        /* A presence change a DND edit made waits for no timeout either: it is
         * sent at the start of the next turn (expire_snoozes). */
        int nfds = epoll_wait(ep, events, 64,
                              (db_more || xfer_more || relay_more || io_more || g_dnd_dirty) ? 0 : 500);
        turn_start = mono_us();
        /* Every tick, timeout included — a quiet box must still be maintained. */
        maybe_run_maintenance(dbw);
        maybe_fire_scheduled(dbw);
        expire_snoozes(ep, conns);
        pdm_expire(ep, conns);
        call_recorders_tick();
        owh_tick(ep, conns, dbw);
        deliver_release_notes(ep, conns);
        if (__atomic_exchange_n(&g_sum_failed_pending, 0, __ATOMIC_ACQ_REL)) {
            oc_job *j = oc_job_new(OC_JOB_SUMMARY_FAIL, 0);
            if (j) oc_dbwriter_submit(dbw, j);
        }
        close_unauthed(ep, conns);
        sessions_seen(conns, dbw);
        flush_deferred_presence(ep, conns);
        if (g_relay) {
            uint64_t sm = __atomic_load_n(&g_relay_silence_ms, __ATOMIC_RELAXED);
            oc_relay_set_silence_ms(g_relay, sm);
            uint64_t t = now_ms();
            if (t - last_sweep >= 500) {
                last_sweep = t;
                oc_relay_sweep(g_relay);
                call_expire_detached(ep, conns);
            }
        }
        if (nfds < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;

            if (fd == lfd || (hfd >= 0 && fd == hfd)) {
                accept_all(fd, fd == hfd, conns, trusted, allowed, max_per_ip, send_rate_max);
                continue;
            }

            if (fd == iofd) {
                uint64_t cnt;
                while (read(iofd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                io_more = 1;   /* handled after the events, OC_IO_BUDGET at a time */
                continue;
            }

            if (g_relay && fd == g_loop_udp) {
                relay_more = 1;   /* relayed after the events, OC_RELAY_BUDGET at a time */
                continue;
            }

            if (fd == evfd) {
                uint64_t cnt;
                while (read(evfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                db_more = 1;   /* delivered after the events, OC_RESULT_BUDGET at a time */
                continue;
            }

#ifdef OC_STT
            if (fd == stt_eventfd) {
                uint64_t cnt;
                while (read(stt_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                deliver_stt_results(ep, conns, dbw);
                continue;
            }
#endif
            if (g_rn_fd >= 0 && fd == g_rn_fd) {
                uint64_t cnt;
                while (read(g_rn_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                deliver_release_notes(ep, conns);
                continue;
            }
            if (g_owh_fd >= 0 && fd == g_owh_fd) {
                uint64_t cnt;
                while (read(g_owh_fd, &cnt, sizeof cnt) > 0) { /* drain: owh_tick reads the results */ }
                continue;
            }
            if (g_callrec_fd >= 0 && fd == g_callrec_fd) {
                uint64_t cnt;
                while (read(g_callrec_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                deliver_callrec_results(dbw);
                continue;
            }
            if (export_eventfd >= 0 && fd == export_eventfd) {
                uint64_t cnt;
                while (read(export_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                deliver_export_results(ep, conns, dbw);
                continue;
            }
#ifdef OC_TTS
            if (fd == tts_eventfd) {
                uint64_t cnt;
                while (read(tts_eventfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                deliver_tts_results(ep, conns, dbw);
                continue;
            }
#endif
            if (fd == xfd) {
                uint64_t cnt;
                while (read(xfd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
                xfer_more = 1;
                continue;
            }

        }

        /* The I/O threads' events, bounded: frames, written reports, opens and
         * closes, in the order each connection produced them. */
        if (io_more) {
            int k = 0;
            oc_io_event *e = NULL;
            while (k < OC_IO_BUDGET && (e = oc_ioloop_next(g_io)) != NULL) {
                k++;
                on_io_event(ep, conns, dbw, e, max_per_ip, allowed);
            }
            io_more = k == OC_IO_BUDGET;
        }

        /* Call media, bounded like everything else, so a burst of it cannot keep
         * the turn from ending: what is left is relayed next turn, first. */
        if (relay_more) {
            relay_more = oc_relay_on_readable(g_relay, OC_RELAY_BUDGET);
            if (g_view) __atomic_store_n(&g_view->relay_received, oc_relay_received(g_relay), __ATOMIC_RELEASE);
        }

        /* Results, bounded: what is left waits for the next turn, which then does
         * not sleep (db_more / xfer_more). */
        if (db_more) {
            int k = 0;
            oc_dbres *r = NULL;
            while (k < OC_RESULT_BUDGET && (r = oc_dbwriter_next_result(dbw)) != NULL) {
                k++;
                __atomic_add_fetch(&g_stats.results, 1, __ATOMIC_RELAXED);
                if (r->type == OC_RES_BACKFILL_OK) { backfill_accept(ep, conns, r); continue; }
                deliver_result(ep, conns, dbw, r);
                close_revoked(ep, conns, r);
                oc_dbres_free(r);
            }
            db_more = k == OC_RESULT_BUDGET;
            /* Every result queued is delivered: a SYNC whose connection has
             * nothing left outstanding is answered (test hooks), and the
             * answer handed over now -- a job that sent nothing back leaves
             * nothing else to carry it. */
            if (!db_more && g_syncs_pending)
                for (int fd = 0; fd < OC_NETLOOP_MAX_FD; fd++)
                    if (conns[fd] && conns[fd]->sync_pending &&
                        (sync_try(conns[fd], dbw) != 0 || flush_out(conns[fd]) < 0))
                        conn_close(ep, conns, fd);
        }
        if (xfer_more) {
            int k = 0;
            oc_xfer_job *xj = NULL;
            while (k < OC_XFER_BUDGET && (xj = oc_xferpool_next_result(g_xfers)) != NULL) {
                k++;
                deliver_xfer_result(ep, conns, dbw, xj);
                oc_xfer_job_free(xj);
            }
            xfer_more = k == OC_XFER_BUDGET;
        }
    }

    oc_blobstore_mark_loop_thread(0);   /* shutdown may abort transfers here */
    for (int fd = 0; fd < OC_NETLOOP_MAX_FD; fd++)
        if (conns[fd]) conn_close(ep, conns, fd);
    /* Stop the workers before the store they borrow; this also drains any
     * fire-and-forget cleanup the closes above just queued. */
#ifdef OC_STT
    oc_stt_worker_stop(g_stt);
    g_stt = NULL;
    for (stt_pend *x = g_stt_pend, *next; x; x = next) { next = x->next; stt_free(x); }
    g_stt_pend = NULL;
#endif
    /* Before the store it writes to, like the transfer pool. */
    oc_callrec_worker_stop(g_callrec);
    g_callrec = NULL;
    g_callrec_fd = -1;
    rn_leave(ep);
    if (g_owh_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, g_owh_fd, NULL);
    g_owh_fd = -1;
    for (owh_wait *x = g_owh_waits, *next; x; x = next) { next = x->next; owh_wait_free(x); }
    g_owh_waits = NULL;
    oc_export_worker_stop(g_export);
    g_export = NULL;
    for (export_wait *wt = g_export_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    g_export_waits = NULL;
    for (export_fresh *f = g_export_fresh, *next; f; f = next) { next = f->next; free(f); }
    g_export_fresh = NULL;
#ifdef OC_TTS
    /* Before the store it writes to, like the transfer pool. */
    oc_tts_worker_stop(g_tts);
    g_tts = NULL;
    for (tts_wait *wt = g_tts_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    g_tts_waits = NULL;
    for (tts_fresh *f = g_tts_fresh, *next; f; f = next) { next = f->next; free(f); }
    g_tts_fresh = NULL;
    free(g_tts_out); g_tts_out = NULL; g_n_tts_out = g_cap_tts_out = 0;
#endif
    oc_xferpool_stop(g_xfers);
    g_xfers = NULL;
    oc_blobstore_close(g_blobs);
    g_blobs = NULL;
    oc_ratelimit_free(g_webhook_rl);
    oc_devcodes_free(g_devcodes);
    g_devcodes = NULL;
    oc_websteps_free(g_websteps);
    g_websteps = NULL;
    oc_ratelimit_free(g_device_rl);
    g_device_rl = NULL;
    oc_ratelimit_free(g_proof_rl);
    oc_ratelimit_free(g_mcp_fail_rl);
    g_mcp_fail_rl = NULL;
    oa_fetches_wait();   /* a metadata document's fetch hands its result to the writer: done before it stops */
    oc_ratelimit_free(g_oa_reg_rl);
    g_oa_reg_rl = NULL;
    oc_ratelimit_free(g_oa_begin_rl);
    g_oa_begin_rl = NULL;
    free(g_mcp_toks);
    g_mcp_toks = NULL;
    g_mcp_ntoks = 0;
    g_proof_rl = NULL;
    g_webhook_rl = NULL;
    oc_trusted_proxies_free(trusted);
    oc_trusted_proxies_free(allowed);
    oc_relay_close(g_relay);
    g_relay = NULL;
    if (g_loop_udp >= 0) {   /* give the socket back, unless another was set meanwhile */
        int none = -1;
        __atomic_compare_exchange_n(&g_audio_udp, &none, g_loop_udp, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        g_loop_udp = -1;
    }
    close(ep);
    close(lfd);
    if (hfd >= 0) close(hfd);
    loop_state_free(conns);
    free(g_live); g_live = NULL; g_nlive = 0;
    /* The day's demo counts are this loop's: a loop started after it, in
     * another mode, counts nothing (demolimits.h). Only the loop that made
     * them clears them, so a loop that never did writes nothing here. */
    if (own_demo_limits) { oc_dl_free(g_demo_limits); g_demo_limits = NULL; }
    oc_ioloop_stop(g_io);   /* after the closes above: it closes their sockets */
    g_io = NULL;
    oc_idmap_free(&g_by_id);
    oc_idmap_free(&g_by_user);
    oc_srccount_free(&g_by_src);
    fprintf(stderr, "netloop: stopped\n");
    return indexed ? 0 : -1;
}

#ifdef OC_NETLOOP_SEAM
/* --- The test seam (netloop.h, oc_netloop_test_*) -----------------------------
 *
 * The loop's own state, set up as netloop_serve sets it up but for what a
 * listening socket, the I/O threads and the workers a test does not wire need:
 * the connection table and indexes, the encoders, the blob store and its
 * transfer workers, the rate limiters and device codes. The connection's
 * descriptor is an eventfd the seam holds, so its slot in the table is a number
 * nothing else in the process can be handed meanwhile; nothing is read from it
 * or written to it. The I/O thread's part is played here: the peer's bytes are
 * cut into frames with the same reassembler (framebuf.h) and handed over as
 * FRAME events; what the loop would hand to the thread is kept (seam_capture),
 * and reported written by a WRITTEN event, as the thread reports it, so a
 * backfill or a download carries on. The per-turn sweeps (maintenance,
 * scheduled sends, presence, snoozes) are timers and are not run: a feed's
 * outcome is the frames' and the writer's alone. */
struct oc_netloop_test {
    oc_dbwriter *dbw;
    conn       **conns;
    int          ep;              /* the writer's and the transfer pool's eventfds */
    int          evfd, xfd;
    int          fd;              /* the connection's slot: an eventfd held here */
    uint64_t     conn_id;         /* the connection's, kept after it closes */
    int          open, closed;    /* opened once; since closed */
    int          wrote_after_close;
    oc_framebuf  fb;
    uint8_t     *out;
    size_t       out_len, out_cap;
};

static int seam_capture(conn *c, const uint8_t *buf, size_t n) {
    oc_netloop_test *t = g_seam;
    if (c->conn_id != t->conn_id) return 0;   /* only the one connection is opened */
    if (t->closed) { t->wrote_after_close = 1; return 0; }
    if (t->out_len + n > t->out_cap) {
        size_t nc = t->out_cap ? t->out_cap : 4096;
        while (nc < t->out_len + n) nc *= 2;
        uint8_t *g = realloc(t->out, nc);
        if (!g) return -1;
        t->out = g; t->out_cap = nc;
    }
    memcpy(t->out + t->out_len, buf, n);
    t->out_len += n;
    return 0;
}

static void seam_closed(const conn *c) {
    if (g_seam && c->conn_id == g_seam->conn_id) g_seam->closed = 1;
}

static void seam_drain_counter(int fd) {
    uint64_t cnt;
    while (read(fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
}

/* An event as the I/O thread makes one (ioloop.c's ev_new): freed by the loop. */
static oc_io_event *seam_event(const oc_netloop_test *t, oc_io_kind kind, const uint8_t *data, size_t len) {
    oc_io_event *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->kind = kind;
    e->conn_id = t->conn_id;
    e->fd = t->fd;
    if (len) {
        e->data = malloc(len);
        if (!e->data) { free(e); return NULL; }
        memcpy(e->data, data, len);
        e->len = len;
    }
    return e;
}

static void seam_post(oc_netloop_test *t, oc_io_event *e) {
    if (!e) { conn_close(t->ep, t->conns, t->fd); return; }   /* as the thread's finish() */
    on_io_event(t->ep, t->conns, t->dbw, e, 0, NULL);
}

/* Deliver what is ready: results, transfers, and writes reported done. 1 if
 * anything was. */
static int seam_deliver(oc_netloop_test *t) {
    int any = 0;
    seam_drain_counter(t->evfd);
    seam_drain_counter(t->xfd);
    oc_dbres *r;
    while ((r = oc_dbwriter_next_result(t->dbw)) != NULL) {
        any = 1;
        __atomic_add_fetch(&g_stats.results, 1, __ATOMIC_RELAXED);
        if (r->type == OC_RES_BACKFILL_OK) { backfill_accept(t->ep, t->conns, r); continue; }
        deliver_result(t->ep, t->conns, t->dbw, r);
        close_revoked(t->ep, t->conns, r);
        oc_dbres_free(r);
    }
    oc_xfer_job *xj;
    while ((xj = oc_xferpool_next_result(g_xfers)) != NULL) {
        any = 1;
        deliver_xfer_result(t->ep, t->conns, t->dbw, xj);
        oc_xfer_job_free(xj);
    }
    conn *c = t->closed ? NULL : t->conns[t->fd];
    if (c && c->sent_total > c->written_total) {
        oc_io_event *e = seam_event(t, OC_IO_WRITTEN, NULL, 0);
        if (e) e->written = c->sent_total;
        seam_post(t, e);
        any = 1;
    }
    return any;
}

/* Until nothing the connection started is outstanding: its jobs with the
 * writer (counted by the writer under test hooks), a transfer with the pool,
 * writes not yet reported. Between rounds it waits on the two eventfds, which
 * the writer and the pool signal when a result is queued -- never on a clock. */
static void seam_settle(oc_netloop_test *t) {
    for (;;) {
        if (seam_deliver(t)) continue;
        conn *c = t->closed ? NULL : t->conns[t->fd];
        int busy = oc_dbwriter_outstanding(t->dbw, t->conn_id) != 0 ||
                   (c && (c->xfer.in_flight || c->sent_total > c->written_total));
        if (!busy) return;
        struct epoll_event ev[2];
        if (epoll_wait(t->ep, ev, 2, -1) < 0 && errno != EINTR) return;
    }
}

oc_netloop_test *oc_netloop_test_start(oc_dbwriter *dbw) {
    const oc_config *cfg = oc_config_get();
    if (g_seam || !dbw || !cfg->dev.test_hooks) return NULL;
    oc_netloop_test *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->dbw = dbw;
    t->fd = t->ep = -1;
    if (oc_framebuf_init(&t->fb) != 0) { free(t); return NULL; }
    t->conns = calloc(OC_NETLOOP_MAX_FD, sizeof *t->conns);
    g_enc = malloc(OC_MAX_FRAME_SIZE);
    g_enc_participant = malloc(OC_MAX_FRAME_SIZE);
    g_calls = calloc(OC_MAX_CALLS, sizeof *g_calls);
    g_pdms = calloc(OC_PDM_MAX, sizeof *g_pdms);
    g_live = calloc(OC_LIVE_CAP, sizeof *g_live);
    g_nlive = 0;
    g_sched_tick_ms = cfg->sched_tick_ms;
    g_last_sched_ms = 0; g_sched_more = 0; g_next_conn_id = 1;
    g_last_maint_ms = 0; g_dnd_dirty = 0;
    g_export_waits = NULL; g_export_fresh = NULL; g_export_req_seq = 0;
    g_owh_taking = 0; g_owh_last_take = 0; g_owh_fd = -1;
    g_rn_held = NULL; g_rn_fd = -1;
    g_callrec_fd = -1;
    g_relay = NULL;
    g_call_dbw = dbw;
    int ok = t->conns && g_enc && g_enc_participant && g_calls && g_pdms && g_live &&
             oc_idmap_init(&g_by_id, 2 * OC_NETLOOP_MAX_FD) == 0 &&
             oc_idmap_init(&g_by_user, 2 * OC_NETLOOP_MAX_FD) == 0 &&
             oc_srccount_init(&g_by_src, 2 * OC_NETLOOP_MAX_FD) == 0;
    if (ok) {
        g_blobs = oc_blobstore_open(cfg->blob_dir, NULL);
        snprintf(g_blob_dir, sizeof g_blob_dir, "%s", cfg->blob_dir);
        g_spol = cfg->storage;
        memset(&g_sstat, 0, sizeof g_sstat);
        g_max_attach = OC_MAX_ATTACHMENT_SIZE;
        g_max_video  = cfg->max_video_size;
        g_xfers = g_blobs ? oc_xferpool_start(g_blobs, OC_XFER_WORKERS) : NULL;
        ok = g_xfers != NULL;
    }
    if (ok) {
        g_webhook_rl = oc_ratelimit_new(OC_WEBHOOK_RATE_MAX, OC_WEBHOOK_RATE_WINDOW, 1024);
        g_proof_rl = oc_ratelimit_new(OC_PROOF_RATE_MAX, OC_PROOF_RATE_WINDOW, 256);
        g_mcp_fail_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
        g_oa_reg_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
        g_oa_begin_rl = oc_ratelimit_new(OC_MCP_FAIL_MAX, OC_MCP_FAIL_WINDOW, 1024);
        g_devcodes = oc_devcodes_new();
        g_websteps = oc_websteps_new();
        g_device_rl = oc_ratelimit_new(OC_DEVICE_LOOKUPS_MAX, OC_DEVICE_LOOKUPS_WINDOW, 1024);
        t->ep = epoll_create1(EPOLL_CLOEXEC);
        t->evfd = oc_dbwriter_eventfd(dbw);
        t->xfd = oc_xferpool_eventfd(g_xfers);
        struct epoll_event ev;
        memset(&ev, 0, sizeof ev);
        ev.events = EPOLLIN; ev.data.fd = t->evfd;
        ok = t->ep >= 0 && epoll_ctl(t->ep, EPOLL_CTL_ADD, t->evfd, &ev) == 0;
        ev.data.fd = t->xfd;
        ok = ok && epoll_ctl(t->ep, EPOLL_CTL_ADD, t->xfd, &ev) == 0;
    }
    g_relay_ctx = (relay_ctx){ t->ep, t->conns };
    g_rec_conns = t->conns; g_rec_ep = t->ep;
    g_seam = t;
    if (!ok) { oc_netloop_test_stop(t); return NULL; }
    oc_blobstore_mark_loop_thread(1);
    return t;
}

uint64_t oc_netloop_test_open(oc_netloop_test *t, const char *source) {
    if (!t || t->open) return 0;
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) return 0;
    if (fd >= OC_NETLOOP_MAX_FD) { close(fd); return 0; }
    conn *c = calloc(1, sizeof *c);
    if (!c) { close(fd); return 0; }
    c->fd = fd;
    snprintf(c->source, sizeof c->source, "%s", source ? source : "");
    c->send_rate_max = (uint32_t)oc_config_get()->send_rate_max;
    c->conn_id = g_next_conn_id++;
    c->accepted_ms = now_ms();
    c->state = CONN_OPENING;
    if (index_add(c) != 0) { free(c); close(fd); return 0; }
    t->conns[fd] = c;
    t->fd = fd;
    t->conn_id = c->conn_id;
    t->open = 1;
    seam_post(t, seam_event(t, OC_IO_OPENED, NULL, 0));   /* the handshake done, oc/1 */
    seam_settle(t);
    return t->conn_id;
}

int oc_netloop_test_feed(oc_netloop_test *t, const uint8_t *data, size_t len) {
    if (!t || !t->open) return 0;
    live_compact();   /* between turns, as the loop does */
    while (len && !t->closed) {
        size_t n = len < OC_READ_CHUNK ? len : OC_READ_CHUNK;
        if (oc_framebuf_push(&t->fb, data, n) != 0) { conn_close(t->ep, t->conns, t->fd); break; }
        data += n; len -= n;
        const uint8_t *frame; size_t flen; int r;
        while (!t->closed && (r = oc_framebuf_next(&t->fb, &frame, &flen)) == 1) {
            seam_post(t, seam_event(t, OC_IO_FRAME, frame, flen));
            seam_settle(t);
        }
        if (!t->closed && r < 0) conn_close(t->ep, t->conns, t->fd);   /* as the thread's finish() */
    }
    seam_settle(t);
    return !t->closed;
}

const uint8_t *oc_netloop_test_output(const oc_netloop_test *t, size_t *len) {
    *len = t ? t->out_len : 0;
    return t ? t->out : NULL;
}

void oc_netloop_test_take(oc_netloop_test *t) {
    if (t) t->out_len = 0;
}

int oc_netloop_test_wrote_after_close(const oc_netloop_test *t) {
    return t ? t->wrote_after_close : 0;
}

void oc_netloop_test_stop(oc_netloop_test *t) {
    if (!t) return;
    if (t->open && !t->closed && t->conns[t->fd]) conn_close(t->ep, t->conns, t->fd);
    if (t->ep >= 0) seam_settle(t);   /* what its jobs still owe, delivered to nobody */
    oc_blobstore_mark_loop_thread(0);
    for (int fd = 0; t->conns && fd < OC_NETLOOP_MAX_FD; fd++)
        if (t->conns[fd]) conn_close(t->ep, t->conns, fd);
    oc_export_worker_stop(g_export); g_export = NULL;
    oc_xferpool_stop(g_xfers); g_xfers = NULL;
    oc_blobstore_close(g_blobs); g_blobs = NULL;
    oc_ratelimit_free(g_webhook_rl); g_webhook_rl = NULL;
    oc_ratelimit_free(g_proof_rl); g_proof_rl = NULL;
    oc_ratelimit_free(g_mcp_fail_rl); g_mcp_fail_rl = NULL;
    oc_ratelimit_free(g_oa_reg_rl); g_oa_reg_rl = NULL;
    oc_ratelimit_free(g_oa_begin_rl); g_oa_begin_rl = NULL;
    oc_ratelimit_free(g_device_rl); g_device_rl = NULL;
    oc_devcodes_free(g_devcodes); g_devcodes = NULL;
    oc_websteps_free(g_websteps); g_websteps = NULL;
    oa_fetches_wait();
    free(g_mcp_toks); g_mcp_toks = NULL; g_mcp_ntoks = 0;
    for (export_wait *wt = g_export_waits, *next; wt; wt = next) { next = wt->next; free(wt); }
    g_export_waits = NULL;
    for (export_fresh *f = g_export_fresh, *next; f; f = next) { next = f->next; free(f); }
    g_export_fresh = NULL;
    for (owh_wait *x = g_owh_waits, *next; x; x = next) { next = x->next; owh_wait_free(x); }
    g_owh_waits = NULL;
    if (t->ep >= 0) close(t->ep);
    if (t->fd >= 0) close(t->fd);
    if (t->conns) loop_state_free(t->conns);
    else { free(g_enc); free(g_enc_participant); free(g_calls); free(g_pdms);
           g_enc = g_enc_participant = NULL; g_calls = NULL; g_pdms = NULL; }
    free(g_live); g_live = NULL; g_nlive = 0;
    oc_idmap_free(&g_by_id);
    oc_idmap_free(&g_by_user);
    oc_srccount_free(&g_by_src);
    g_rec_conns = NULL; g_call_dbw = NULL;
    oc_framebuf_free(&t->fb);
    free(t->out);
    free(t);
    g_seam = NULL;
}
#endif /* OC_NETLOOP_SEAM */
