/*
 * The event loop's own (netloop.c and its parts, netloop.<part>.c): a
 * connection and the loop's state, the limits, the variables the parts share,
 * and the functions one part calls in another. Private to the loop: nothing
 * outside these files includes it.
 */
#ifndef OCD_NETLOOP_PRIV_H
#define OCD_NETLOOP_PRIV_H

#include "ocs/clock.h"
#include "ocw/central.h"
#include "ocd/activity.h"
#include "ocd/netloop.h"
#include "oct/notify.h"
#include "ocd/audio.h"
#include "ocd/auth.h"
#include "ocd/blobstore.h"
#include "ocw/build_id.h"   /* OCW_BUILD_ID: SERVER_BUILD */
#include "ocd/config.h"
#include "ocd/push.h"
#include "ocd/email.h"
#include "ocd/mail_in.h"
#include "ocd/hookfwd.h"
#include "ocd/central_invites.h"
#include "ocd/webhooks_out.h"
#include "ocd/release_notes.h"
#include "ocd/enroll.h"    /* the address proof (AUTH.md §3.6) */
#include "oct/json.h"
#include "ocd/unfurl.h"
#include "oct/richtext.h"   /* oct_rt_visible_urls: what is hidden is not unfurled */
#include "oct/url.h"
#include "ocd/xferpool.h"
#include "ocd/tts_worker.h"
#include "ocd/sum_worker.h"
#include "ocd/stt_mentions.h"
#include "ocd/stt_worker.h"
#include "ocd/storage.h"
#include "ocw/framebuf.h"
#include "ocd/http.h"
#include "ocd/webpages.h"
#include "ocd/pwpolicy.h"
#include "utf8proc.h"   /* a demo visitor's name (AUTH.md §8.12) */
#include "ocd/demolimits.h"
#include "ocd/webapp.h"   /* the sign-in pages (AUTH.md §8.10) */
#include "ocd/devicecodes.h" /* a terminal signs in with a code (AUTH.md §8.11) */
#include "ocd/jwt.h"         /* ocd_base64url_encode: a passkey's challenge; ocd_jwt_nonce_matches */
#include "ocd/oidcrp.h"      /* direct connections (AUTH.md §8.5) */
#include "ocd/webstep.h"     /* a local account's second step (AUTH.md §8.6) */
#include "ocx/hpke.h"  /* ocx_e2e_wipe */
#include "ocw/protocol.h"
#include "ocw/scopes.h"     /* ocw_scopes_has: what a token may do (MCP, the HTTP API) */
#include "ocd/ratelimit.h"
#include "ocd/mcp.h"
#include "ocd/webapi.h"   /* the HTTP API (API.md) */
#include "ocd/oauth.h"   /* the MCP authorization server (AUTH.md §8.13) */
#include "ocd/https_client.h"
#include <netdb.h>
#include "ocd/listen.h"
#include "ocd/proxyproto.h"
#include "ocd/idmap.h"
#include "ocd/srccount.h"
#include "ocd/relay.h"
#include "ocd/callrec.h"
#include "ocd/callrec_worker.h"
#include "ocd/ioloop.h"
#include "ocd/export_worker.h"   /* the export of a video message (ARCH-135) */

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


#define NETLOOP_MAX_FD 4096
#define USER_LIST_MAX    512
#define WEBHOOK_LIST_MAX 256
#define REACTION_LIST_MAX 1024
/* Who voted on a poll (REQ-225): at nine bytes an entry, well inside a frame. */
#define POLL_VOTERS_MAX 4096

/* Per-connection pending-output cap. A client that stops reading while the
 * daemon keeps fanning out broadcasts would otherwise grow its output buffer
 * without bound (a single-client memory-exhaustion DoS). At the cap the
 * connection is dropped; nothing is lost because delivery is recoverable via
 * reconnect + backfill. Sized to the ~256MB lean profile (REQ-210/211): even a
 * few hundred simultaneously-backlogged connections stay bounded, while a normal
 * client's buffer is near-empty. */
#define MAX_OUT_BUFFER    (1u << 20)   /* 1 MiB */

/* A reconnect backfill is replayed a slice at a time rather than in one go
 * (ARCH-46): up to BF_SLICE frames per turn, and only while less than
 * BF_SOFT is waiting to be written, so five hundred messages to a slow reader
 * neither stall the loop nor fill the output cap and cost the connection. While
 * one is replaying, every other frame for that connection waits behind it, in
 * order, bounded by the output cap: the replay is ascending and complete before
 * anything newer (PROTOCOL.md §6), exactly as when it went out at once. A client
 * may have a few requests queued; more than BF_QUEUE closes it. */
#define BF_SLICE          64

/* The rest of a turn's bounds (ARCH-22). At most IO_BUDGET events from the
 * I/O threads, RESULT_BUDGET database results and XFER_BUDGET transfer
 * completions are handled per turn, the rest on the next, so a burst of any of
 * them cannot keep the loop from the others. (A connection's reads are bounded
 * on its I/O thread, ioloop.c.) */
#define IO_BUDGET         512
#define IO_THREADS        2
#define RESULT_BUDGET     256
#define XFER_BUDGET       64
/* Call media datagrams relayed per turn. A second of a ten-person call with a
 * screen share at its ceiling is ~800 packets in; this is a sixth of that, so
 * the relay keeps up with a turn every few milliseconds and never holds one. */
#define RELAY_BUDGET      128
#define BF_SOFT           (256u * 1024u)
#define BF_QUEUE          8

/* Per-connection message-send rate limit (REQ-190): a fixed window bounds how
 * fast one authenticated client can create messages (SEND / SEND_REPLY), which
 * the broadcast fan-out would otherwise amplify to every channel member. Excess
 * sends get a non-fatal SEND_RATE_LIMITED and are dropped. Generous for a human
 * (10/s sustained, 30 burst); a tight send loop trips it immediately. The cap
 * is OCD_SEND_RATE_MAX (config.h); development mode may change it with
 * OPENCHIME_DEV_SEND_RATE, 0 lifting it, for a fixture that seeds many. */
#define SEND_RATE_WINDOW_MS 3000u

/* The other frames that fan out, bounded the same way, each by what a person
 * could plausibly do. A presence change is always RECORDED; only its broadcast
 * waits past the limit, and then carries whatever the state is by the time it
 * goes, so the last word always reaches everyone. An excess typing signal is
 * dropped -- the next one says the same. An excess reaction or call frame is
 * refused with SEND_RATE_LIMITED. Leaving, declining and ending a call are not
 * limited: each changes the caller's own state once, and refusing one would
 * strand them in a call. */
#define PRESENCE_RATE_MAX   5u
#define PRESENCE_RATE_MS    10000u
#define TYPING_RATE_MAX     3u
#define TYPING_RATE_MS      2000u
#define REACT_RATE_MAX      30u
#define REACT_RATE_MS       10000u
#define CALL_RATE_MAX       60u
#define CALL_RATE_MS        10000u

/* CONN_OPENING: handed to an I/O thread, which is reading any PROXY v2 header
 * and doing the handshake; ESTABLISHED once it reports the connection open. */
typedef enum { CONN_OPENING, CONN_ESTABLISHED } conn_state;

/* Attachment transfer state (REQ-140/141, ARCH-69). A connection carries at most
 * one transfer at a time. Uploads stream client->blob (net-thread writes to the
 * a worker pool (ARCH-69, libs/openchimed/src/ocd/xferpool.c) rather than inline, so a slow S3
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
    ocd_blob_writer  *bw;              /* upload sink */
    mbedtls_sha256_context *sha;      /* upload: running digest; with the write job while one is out */
    uint8_t          digest[32];      /* upload: final digest, echoed in UPLOAD_OK */
    ocd_blob_reader  *br;              /* download source */
    uint64_t         remaining;       /* download: bytes still to send */
    /* A blob job is with a worker. While set, the handle above belongs to that
     * job and must NOT be released here (xferpool.h), and the connection stops
     * being read so the client cannot outrun the store (ARCH-69). */
    int              in_flight;
    /* A PDF's page a worker is drawing (ocd_xfer_preview), or NULL. It holds
     * none of the handles above, so the connection is read meanwhile; the job's
     * own, it is there until the job's result is delivered. */
    ocd_xfer_preview *drawing;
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
    uint32_t         pv_page;         /* rung 3: the page of a PDF that was asked for */
    /* Which transfer this is: advanced whenever one ends (ocd_nl_xfer_reset), stamped
     * on each database job the transfer submits and echoed on its result, so a
     * result is acted on only by the transfer that asked for it. A cancelled
     * upload's create, answered after the next UPLOAD_BEGIN, is otherwise the
     * next upload's (REQ-140); its row stays unlinked, for the storage sweep. */
    uint32_t         gen;
    /* An upload's channel, name, type and storage key, for its DLP scan
     * (DLP.md): heap, freed when the transfer ends. */
    uint64_t         up_channel;
    char            *up_name, *up_mime, *up_key;
} conn_xfer;

/* A page's post, kept while the writer checks it: what the answer needs. */
typedef struct web_req {
    ocd_page_kind kind;
    char redirect_uri[512], nonce[48], username[128], invite[1024];   /* a token's hex, or a demo invite (AUTH.md §8.12) */
    char user_code[16];          /* DEVICE: the code being approved */
    char step[OCD_STEP_TICKET_LEN + 1];   /* a second step's: the ticket it is for */
    char rp[256], origin[300];           /* reached on a passkey's trusted name: which */
    int  done;                           /* SIGNIN: just back from setting a new password */
    /* SIGNUP in a demo workspace (AUTH.md §8.12): the visitor's name, and what
     * the page says again if it is shown again. */
    int  demo;
    char name[256], terms[320];
    unsigned left_min;
} web_req;

struct mcp_req;
struct oa_req;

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
    int          busy;         /* counted among the sessions that keep the daemon busy (activity.h) */
    uint64_t     user_id;
    uint64_t     session_id;   /* REQ-182: which sessions row this conn uses */
    uint64_t     accepted_ms;  /* when accepted, or last polled a live device code: one
                                * not signed in soon after closes */
    uint64_t     seen_ms;      /* when its session's last_seen_ms was last written */
    int          used;         /* a frame since then: the session is in use */
    char         source[46]; /* peer IP string, for per-source rate limiting */
    char           device[96];       /* what it calls itself (HELLO's client_info); "" for nothing */
    char         ws_host[260]; /* a WebSocket peer: the Host its page was served from (webapp.h) */
    uint8_t     *out;       /* growable pending-output buffer (capped, see ocd_nl_out_append) */
    size_t       out_cap, out_len, out_sent;
    uint32_t     events;    /* current epoll interest */
    uint64_t     send_win_start; /* fixed-window start for the send rate limit */
    uint32_t     send_count;     /* sends counted in the current window */
    uint32_t     send_rate_max;  /* sends a window allows (send_rate_cap); 0: no cap */
    struct rate_win { uint64_t start; uint32_t count; } presence_rl, typing_rl, react_rl, call_rl, pdm_rl;
    /* CALL_START is answered after the writer makes the call's row, so another
     * start, a join or a leave can come first. Each of them advances the
     * counter, a start carries it (ocd_job.gen), and a start's answer puts its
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
        uint8_t  idem[OCW_IDEM_SIZE];
        int16_t *pcm;
    } stt_up;
    uint64_t     stt_win_start;
    uint32_t     stt_count;
    uint8_t      presence;       /* OCW_PRESENCE_ONLINE / _AWAY (per connection) */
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
    ocw_schedule_day sc_days[OCW_SCHEDULE_DAYS];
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
    struct wa_req  *wa;          /* an HTTP API call awaiting the writer (docs/details/API.md) */
    struct oa_req *oa;           /* an OAuth request awaiting the writer (AUTH.md §8.13) */
    struct wg_req *wg;           /* a web widget request awaiting the writer (WEB-WIDGET.md) */
    struct app_up *app_up;       /* an app package arriving in pieces (netloop.apps.c) */
    int          app_ws;         /* an app's Socket Mode connection (appsocket.h) */
    int          app_call;       /* no socket: an in-workspace app's Web API call (netloop.apprt.c) */
    char        *apphook;        /* an inbound webhook's request, or a connect page's state (netloop.apprt.c) */
    int          widget_ws;      /* the web widget's WebSocket: its frames are the widget's JSON;
                                  * 2 once its session is known */
    int          groups_sent;    /* this session's groups have followed its user list (REQ-307) */
    int          cursors_sent;   /* this session's read positions have followed its first channel list (REQ-201) */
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
    ocd_io_event *fq_head, *fq_tail, *fq_cur;
    /* Backfill being replayed (BF_SLICE): its results, oldest first, the
     * head part-sent at bf_phase/bf_i; and, while any is, the bytes of every
     * other frame for this connection, held in order behind it. */
    ocd_dbres    *bf[BF_QUEUE];
    int          bf_n, bf_pumping;
    size_t       bf_phase, bf_i;
    uint8_t     *dq;
    size_t       dq_len, dq_cap;
    /* A test harness's SYNC waiting (test hooks): its token, answered with
     * SYNC_DONE once the connection's earlier work is done (ocd_nl_sync_try). */
    uint64_t     sync_token;
    uint8_t      sync_pending;
    /* A test harness's CLOCK_ADVANCE waiting (test hooks): its token, answered
     * with CLOCK_ADVANCE_DONE once what the advance brought due is done. */
    uint64_t     clock_token;
    uint8_t      clock_pending;
    uint64_t     io_settle;   /* the I/O threads' barrier either waits for (ioloop.h) */
    /* It has moved the clock: the driver's own connection, kept for the daemon's
     * life and never signed in, so no sign-in deadline closes it and it takes no
     * place under its address's cap. */
    uint8_t      clock_conn;
} conn;

/* Scratch for encoding one outgoing frame; net thread only, so a single static
 * buffer is safe and avoids per-send allocation (bodies can be ~64KB). */

/* A frame's handler (ocd_nl_frame_<type>, in its feature's part) returns
 * FRAME_NEXT when the frame is done and the next one is read; anything else is
 * what ocd_nl_drain_frames returns (-1: close the connection). */
enum { FRAME_NEXT = 2 };

typedef struct export_wait { uint64_t req_id, conn_id, attachment_id; struct export_wait *next; } export_wait;

#define EXPORT_FRESH_MS 60000u

typedef struct export_fresh {
    uint64_t attachment_id, bytes, at_ms;
    uint32_t duration_ms;
    char     key[OCD_EXPORT_KEY_MAX];
    struct export_fresh *next;
} export_fresh;

/* Renders in flight, so two listeners asking for the same message at the same
 * moment cost one render: the first submits, the rest wait on the same handle. */
typedef struct tts_wait {
    uint8_t          handle[32];
    uint64_t         conn_id, message_id;
    struct tts_wait *next;
} tts_wait;

/* Renderings just finished, whose rows are on their way to the database. The
 * blob is already written when the worker reports, but the row that says so
 * commits later -- as much later as the writer's queue is deep -- and a lookup in
 * between would miss it and pay for a second render. So each is kept here, and
 * served from, until no lookup can miss it: past the writer's word that its row
 * is written (OCD_RES_TTS_STORED), and past the answer to every lookup sent before
 * that word -- a reader may have looked just before the row went in and answer
 * just after. Every one, however many are waiting: the window is closed, not
 * narrowed. Bounded by the renders the writer has yet to store, and the lookups
 * still out. */
typedef struct tts_fresh {
    uint8_t  handle[32];
    char     key[OCD_TTS_KEY_MAX];
    uint64_t bytes;
    uint32_t duration_ms;
    int      stored;           /* its row is written... */
    uint64_t release_seq;      /* ...and lookups up to this one could not see it */
    struct tts_fresh *next;
} tts_fresh;

enum { STT_AT_PREP, STT_AT_WORKER, STT_AT_POST };

typedef struct stt_pend {
    uint64_t         req, conn_id;
    uint32_t         segment_id;
    uint8_t          mode;
    uint64_t         channel_id, thread_root;
    uint8_t          idem[OCW_IDEM_SIZE];
    int16_t         *pcm;          /* until the worker takes it */
    size_t           samples;
    char           **names;        /* the conversation's members, for mentions */
    size_t           n_names;
    char            *text;         /* STT_AT_POST: the words being posted */
    uint64_t         user_id;      /* OCW_STT_MODE_CALL: the speaker, and when */
    uint64_t         heard_ms;     /* the segment ended (its last chunk came) */
    int              stage;
    struct stt_pend *next;
} stt_pend;

/* Segments one connection may have waiting to be answered. */
#define STT_WAIT_MAX 4

#define DEVICE_LOOKUPS_MAX    10u

#define DEVICE_LOOKUPS_WINDOW 60000u

#define WEBHOOK_RATE_MAX     60u

#define WEBHOOK_RATE_WINDOW  60000u

/* Address proofs per caller a minute (AUTH.md §3.6). Central asks once a minute
 * at most for a workspace, so a few is generous; each one costs a signature. */
#define PROOF_RATE_MAX       5u

#define PROOF_RATE_WINDOW    60000u

#define LIVE_CAP (2 * NETLOOP_MAX_FD)

#define LIVE_EACH(i) for (size_t i = (ocd_nl_live_note_walk(), 0); i < ocd_nl_nlive; i++)

/* A call is an object of its own (CALLS.md §1, ARCH-73): a row in `calls`,
 * whose id it carries, with its people, timeline and chat kept there. What is
 * held here is what only a running call has -- connections, slots, tokens,
 * device keys, the epoch -- on the net thread, as presence is (ARCH-67). Each
 * change the record keeps is written as it happens (OCD_JOB_CALL_LOG). */
#define MAX_CALLS 64

/* A participant: a user on one connection, with the media token the relay knows
 * it by, the slot its SFrame KIDs carry and the device key others seal to. */
typedef struct {
    uint64_t user_id, conn_id;
    uint8_t  slot;
    uint8_t  token[OCD_AUDIO_TOKEN_MAX];   /* audio_token_len() of it */
    uint8_t  device_key[OCW_CALL_DEVICE_KEY_LEN];
    uint8_t  codecs;               /* the video codecs it can decode (ARCH-87) */
    uint64_t detached_ms;          /* when its connection went (conn_id is then 0):
                                    * its seat is held for a rejoin; 0 while attached */
    uint8_t  camera;               /* its camera is on (CALL_CAMERA, REQ-160) */
    uint8_t  recorder;             /* the Recorder (CALLS.md §8): no connection, no token */
} call_part;

typedef struct {
    uint64_t  call_id;             /* the `calls` row; 0 marks a free slot */
    char      subject[OCW_CALL_SUBJECT_MAX + 1];
    uint64_t  from_channel;        /* the conversation it was started from, 0 none */
    uint64_t  chat_channel;        /* the call's own chat (a channels row of its own) */
    uint64_t  starter, started_at;
    uint32_t  epoch;               /* up by one on every join and leave (CALLS.md §5.3) */
    call_part parts[OCW_MAX_CALL_PARTICIPANTS];
    int       n;
    uint64_t  invited[OCW_MAX_CALL_INVITES];   /* invitations not yet taken or declined */
    int       n_inv;
    uint64_t *invitees;            /* heap: everyone ever asked, the starter first --
                                    * who may join, and who is told about the call */
    size_t    n_invitees, cap_invitees;
    uint64_t  sharers[OCW_MAX_CALL_SHARERS];   /* the participants sharing a screen, by
                                    * connection, in the order they began (REQ-161) */
    int       n_sharers;
    ocd_callrec *rec;               /* its Recorder while it is being recorded (CALLS.md §8) */
    uint64_t  rec_id;              /* ...the recording's row */
    uint64_t  rec_by;              /* who started it */
    int       rec_pending;         /* a start asked for, its row not yet made */
    /* Its transcript (REQ-306, CALLS.md §8.5): whether a run is on, and stopping
     * while what was said before the stop is still being heard; who started
     * it; who consents, whose speech alone is taken; every line heard in the
     * call (heap; the store is replaced with all of them at each run's end);
     * and where this run began, by line and by ms into the call. */
    uint8_t   tr_on, tr_stopping;
    uint64_t  tr_by;
    uint64_t  tr_consent[OCW_MAX_CALL_PARTICIPANTS];
    int       tr_n_consent;
    ocd_transcript_line *tr_lines;
    size_t    tr_n, tr_cap, tr_run_first;
    size_t    tr_checked;        /* lines before it passed a content check (DLP.md) */
    uint32_t  tr_from_ms;
} call_t;

/* A creation waiting on its endpoint check: what the writer checked, and who
 * asked. The webhook is saved only when the check comes back good. */
typedef struct owh_wait {
    uint64_t tag, conn_id, user_id;
    char    *url, *events;
    uint16_t n_channels;
    uint64_t channels[OCW_OUTWH_MAX_CHANNELS];
    uint8_t  secret[OCD_OUTWH_SECRET_LEN];
    struct owh_wait *next;
} owh_wait;

/* The enrollment the address proof signs with (AUTH.md §3.6), published once
 * the binding is active, like push; until then /enroll-proof answers 404. */
typedef struct { const char *audience, *privkey; } enroll_ident;

/* The relay swept a participant for silence: take them out of the call as a
 * leave would, so the roster says who can actually be heard and the rest rekey
 * (CALLS.md §4). */
typedef struct { int ep; conn **conns; } relay_ctx;

/* Media for a participant on the connection transport (relay.h), as CALL_MEDIA.
 * Media never costs a connection: with more than MEDIA_SOFT already waiting
 * to be written it is dropped, and the loss is recovered as UDP loss is -- by
 * the audio's FEC and concealment, and a screen share's resend and keyframe
 * requests (AUDIO.md §4, CALLS.md §6.5). */
#define MEDIA_SOFT (256u * 1024u)

/* --- encrypted DMs (PRIVATE-DM.md) ----------------------------------------- *
 *
 * An encrypted DM is a DM channel marked e2e, joining two devices: the opener's
 * connection, and whichever of the peer's devices answers the invitation first.
 * Its id is the channel's. The daemon carries their handshake as bytes it
 * cannot read, then their messages as ordinary frames whose bodies are
 * ciphertext; those frames go to the two devices only. What is held here is in
 * memory: a side whose connection drops keeps its place for its session (a
 * reconnect with the same session token comes back to it, and catches up as any
 * client does), and handshake frames wait, at most PDM_QUEUE_MAX of them, for
 * at most PDM_HOLD_MS. A device that restarted has no session to come back
 * with; it answers what arrives with PDM_END, and the other side is told. When
 * it ends the channel is closed, for the maintenance pass to remove. */
#define PDM_MAX        256

#define PDM_PER_USER   16

#define PDM_QUEUE_MAX  64

#define PDM_HOLD_MS    (24ull * 60 * 60 * 1000)

#define PDM_RATE_MAX   30u      /* opens and handshakes, per window */

#define PDM_RATE_MS    10000u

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
    uint8_t    hs1[OCW_PDM_MAX_HS]; /* the invitation, for a peer device that signs in later */
    size_t     hs1_len;
    uint8_t   *peer_info;          /* the channel's CHANNEL_INFO as the peer sees it, for its device that accepts */
    size_t     peer_info_len;
    uint64_t   created;
} pdm_t;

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

/* Soft pending-output target while streaming a download: the pump tops the
 * output buffer up to here and lets the rest follow on the next writable
 * wakeup, so a 100 MiB download never buffers in full. Well under the 1 MiB
 * hard output cap. Also the upload receive window advertised to the client. */
#define DOWNLOAD_SOFT_CAP  (256u * 1024u)

#define UPLOAD_WINDOW      (OCW_ATTACH_CHUNK_SIZE * 8u)

/* The sites the I/O threads serve (http.h, ARCH-32). On the TLS port, to a peer
 * that did not negotiate oc/1: the incoming webhook, which touches workspace
 * state and so is the loop's. On the health port (ARCH-25): `/healthz`, and the
 * landing page for every other path, both answered on the I/O thread. */
#define WEBHOOK_PREFIX "/webhook/"

/* The MCP endpoint (docs/details/MCP.md): its path, its body's bound, and how
 * many failed sign-ins a source may make in a window (REQ-191). */
#define MCP_PATH         "/mcp"

#define MCP_MAX_BODY     (4u * OCW_MAX_BODY_SIZE)   /* a post's 64 KiB text, escaped, and the envelope */

#define MCP_FAIL_MAX     20u                       /* failed sign-ins a source may make... */

#define MCP_FAIL_WINDOW  60000u                    /* ...in this many ms (REQ-191) */

/* The sign-in pages (AUTH.md §8.10): a GET shows one, a POST is its form. */
#define WEB_MAX_BODY 8192u

/* The browser client's way onto the wire (CLIENT.md §4, ARCH-74): a WebSocket
 * upgrade, after which the connection carries the binary protocol in frames,
 * handled on the I/O thread (ioloop.c). */
#define WS_PATH "/ws"

/* Any method, as the health responder always answered; a body is read and
 * ignored, up to a small limit. */
#define HEALTH_MAX_BODY 4096u

/* The pages published before the one now, each kept -- and held here, so it is
 * still reachable -- until exit. */
typedef struct landing_kept { const ocd_http_route *rt; struct landing_kept *next; } landing_kept;

/* A demo visitor's name (AUTH.md §8.12), trimmed in place: at most 40
 * characters, valid UTF-8 with no control or format character, and not the
 * demo's own. The writer refuses an owner's or an admin's. */
#define DEMO_NAME_MAX 40

#define MCP_TOKENS_MAX   1024u                     /* budgets kept; the least recently used goes */

typedef struct mcp_req {
    ocd_mcp_call call;
    uint64_t    agent, token_id;  /* agent: the account acted as, an agent's or a person's */
    char        scopes[1024];
    uint64_t    channel_id;
    char        channel[160];    /* "#name" or "@alice", as answered and audited */
    /* A person's access token (AUTH.md §8.13): acting as them, through `via`,
     * the client's name, which their posts and the audit rows carry. */
    int         person;
    char       *via;
    char        base[300];       /* "https://<host>": where the challenge points */
    ocd_mcp_chan *chans;          /* the conversations the caller reads, once known */
    size_t      n_chans;
} mcp_req;

/* One token's budget: its bucket, and its posts' window (REQ-190). */
typedef struct { uint64_t token_id, used_ms; ocd_mcp_bucket bucket; struct rate_win sends; } mcp_tok;

#define OA_FETCH_MAX 8   /* metadata documents being fetched at once */

enum { OA_AUTHORIZE = 1, OA_TOKEN, OA_REGISTER, OA_APP_AUTHORIZE, OA_APP_ACCESS };

typedef struct oa_req {
    int                kind;
    char               base[300];
    ocd_oauth_authorize az;
    int                fetched;       /* its client's document fetched once already */
} oa_req;

typedef struct { ocd_dbwriter *dbw; uint64_t conn_id; char url[OCD_OAUTH_URI_MAX + 1]; int test; } oa_fetch;

/* --- Backfill replay (BF_SLICE) ------------------------------------------
 *
 * The frames a BACKFILL_OK becomes, one at a time, in the order they always
 * went: each missed message as a BROADCAST (and a THREAD_META after one with
 * replies, REQ-060), then the pins, this user's saved marks, the reactions, the
 * link previews, the forwards, the actions and the polls for them -- a
 * BROADCAST carries none of those, so a replay without them loses each on
 * reload -- then BACKFILL_DONE. */
enum { BF_MSG, BF_BLOCKS, BF_META, BF_EDITED, BF_PIN, BF_SAVED, BF_COLLAPSED, BF_REACT, BF_UNFURL, BF_FWD, BF_ACT, BF_POLL, BF_TODO, BF_DONE, BF_END };

/* Every startup failure says what failed and why, on stderr (ARCH-53), before
 * returning. A daemon that cannot serve used to be indistinguishable from one
 * that was asked to stop: six bare `return -1`s, and the last thing in the
 * journal was `healthz listening`. That cost about forty minutes of diagnosing
 * a daemon that logged nothing wrong. `errno` is read immediately, because
 * anything between the call and the message can overwrite it. */
#define NETLOOP_FAIL(op) \
    fprintf(stderr, "openchimed: cannot start: %s: %s\n", (op), strerror(errno))

/* --- The test seam (netloop.h, ocd_netloop_seam_*) -----------------------------
 *
 * The loop's own state, set up as netloop_serve (netloop.c) sets it up but for what a
 * listening socket and the I/O threads need: the connection table and indexes,
 * the encoders, the blob store and its transfer workers, the rate limiters and
 * device codes, the sites, the call relay on the configured socket, and voice
 * input's worker when an engine is wired. Each connection's descriptor is an
 * eventfd the seam holds, so its slot in the table is a number nothing else in
 * the process can be handed meanwhile; nothing is read from it or written to
 * it. The I/O thread's part is played here: admission (the allowed networks, a
 * trusted forwarder's PROXY v2 header, the per-address cap), the peer's bytes
 * cut into frames with the same reassembler (framebuf.h) and handed over as
 * FRAME events, or an HTTP request parsed and routed against the same site and
 * answered or handed over as the thread does; what the loop would hand to the
 * thread is kept per connection (ocd_nl_seam_capture), and reported written by a
 * WRITTEN event, as the thread reports it, so a backfill or a download carries
 * on. The per-turn sweeps run only when the caller ticks (ocd_netloop_seam_tick),
 * at whatever the clock then reads. */
typedef struct {
    uint64_t     id;
    int          fd;              /* the connection's slot: an eventfd held here */
    int          closed;          /* since closed, by either end */
    int          http, plain;     /* an HTTP peer; on the health port's site */
    int          held;            /* writes are not reported done */
    int          wrote_after_close;
    ocw_framebuf  fb;
    /* HTTP: the request as it arrives, its route once the head is read, and
     * the bytes it needs in all. */
    char        *hin;
    size_t       hlen, hcap, need;
    const ocd_http_route *route;
    int          http_done;
    uint64_t     stream_left;   /* an OCD_HTTP_STREAM body still to come, as BODY events */
    /* The web widget's WebSocket, upgraded: each feed one text message, and
     * what the loop writes left as it wrote it (JSON, a line an object). */
    int          ws_text;
    uint8_t     *out;
    size_t       out_len, out_cap;
} seam_conn;

struct ocd_netloop_test {
    ocd_dbwriter *dbw;
    conn       **conns;
    int          ep;              /* the writer's eventfd, waited on while a writer with threads works */
    int          evfd;
    seam_conn  **sc;              /* every connection opened, in order; kept once closed */
    size_t       nsc, capsc;
    ocd_trusted_proxies *trusted, *allowed;
    int          max_per_ip;
    uint32_t     send_rate_max;
    int          own_demo_limits;
    int          hold_transfers;  /* ocd_netloop_seam_hold_transfers */
};

/* The loop's state the parts share. */
extern __thread uint8_t *ocd_nl_enc;
extern __thread uint8_t *ocd_nl_enc_participant;
extern __thread uint64_t ocd_nl_last_sched_ms;
extern __thread int      ocd_nl_sched_more;
extern __thread uint64_t ocd_nl_next_conn_id;
extern __thread ocd_blobstore *ocd_nl_blobs;
extern __thread ocd_xferpool  *ocd_nl_xfers;
extern ocd_sum_worker *ocd_nl_sum;
extern const ocd_export_codecs *ocd_nl_export_codecs;
extern __thread ocd_export_worker *ocd_nl_export;
extern __thread ocd_callrec_worker *ocd_nl_callrec;
extern __thread int ocd_nl_callrec_fd;
extern __thread export_wait *ocd_nl_export_waits;
extern __thread uint64_t ocd_nl_export_req_seq;
extern __thread export_fresh *ocd_nl_export_fresh;
extern const ocd_tts_engine *ocd_nl_tts_engine;
extern __thread ocd_tts_worker       *ocd_nl_tts;
extern __thread tts_wait *ocd_nl_tts_waits;
extern __thread tts_fresh *ocd_nl_tts_fresh;
extern __thread uint64_t  ocd_nl_tts_lookup_seq;
extern __thread uint64_t *ocd_nl_tts_out;
extern __thread size_t    ocd_nl_n_tts_out, ocd_nl_cap_tts_out;
extern const ocd_stt_engine *ocd_nl_stt_engine;
extern __thread ocd_stt_worker       *ocd_nl_stt;
extern __thread stt_pend *ocd_nl_stt_pend;
extern __thread ocd_storage_policy ocd_nl_spol;
extern __thread ocd_storage_stats  ocd_nl_sstat;
extern __thread uint64_t          ocd_nl_last_maint_ms;
extern __thread char              ocd_nl_blob_dir[1024];
extern __thread uint64_t      ocd_nl_max_attach;
extern __thread uint64_t      ocd_nl_max_video;
extern __thread ocd_ratelimit *ocd_nl_webhook_rl;
extern __thread ocd_ratelimit *ocd_nl_proof_rl;
extern __thread ocd_ratelimit *ocd_nl_mcp_fail_rl;
extern __thread ocd_ratelimit *ocd_nl_oa_reg_rl;
extern __thread ocd_ratelimit *ocd_nl_oa_begin_rl;
extern __thread ocd_devcodes  *ocd_nl_devcodes;
extern struct ocd_oidcrp  *ocd_nl_rp;
extern ocd_oidc_connect    ocd_nl_direct[OCD_OIDC_MAX_CONNECT];
extern int                ocd_nl_n_direct;
extern __thread ocd_websteps  *ocd_nl_websteps;
extern __thread ocd_ratelimit *ocd_nl_device_rl;
extern uint64_t ocd_nl_device_ttl_ms;
extern unsigned ocd_nl_device_interval_s;
extern ocd_netloop_stats ocd_nl_stats;
extern __thread ocd_idmap ocd_nl_by_id;
extern __thread ocd_idmap ocd_nl_by_user;
extern __thread conn   **ocd_nl_live;
extern __thread size_t   ocd_nl_nlive;
extern __thread uint64_t ocd_nl_fan_gen;
extern __thread ocd_srccount ocd_nl_by_src;
extern __thread const struct pdm_s *ocd_nl_fan_only;
extern __thread int ocd_nl_dnd_dirty;
extern __thread call_t  *ocd_nl_calls;
extern __thread ocd_dbwriter *ocd_nl_call_dbw;
extern int      ocd_nl_audio_udp;
extern uint16_t ocd_nl_audio_udp_port;
extern uint64_t ocd_nl_relay_silence_ms;
extern __thread ocd_relay *ocd_nl_relay;
extern __thread int       ocd_nl_loop_udp;
extern __thread uint16_t  ocd_nl_loop_udp_port;
extern int ocd_nl_syncs_pending;
extern ocd_email *ocd_nl_email;   /* the outbox's worker, NULL = none: netloop.notify.c */
void ocd_nl_email_wake(void);
extern const uint8_t *ocd_nl_mail_key;   /* what the links in mail are signed with (smtp), or NULL */
/* Webhook forwarding (hookfwd.h): the worker, set once it starts, and its
 * eventfd as this loop's epoll set holds it (-1 until it is added). */
extern ocd_hookfwd *ocd_nl_hfw;
extern __thread int ocd_nl_hfw_fd;
void ocd_nl_hfw_sync(int ep);
void ocd_nl_hfw_drain(int ep, conn **conns, ocd_dbwriter *dbw);
extern ocd_central_invites *ocd_nl_central_invites;
extern ocd_webhooks_out *ocd_nl_owh;
extern __thread ocd_release_notes_worker *ocd_nl_rn_held;
extern __thread int ocd_nl_rn_fd;
extern __thread owh_wait *ocd_nl_owh_waits;
extern __thread int       ocd_nl_owh_taking;
extern __thread uint64_t  ocd_nl_owh_last_take;
extern __thread int       ocd_nl_owh_fd;
extern enroll_ident *ocd_nl_enroll;
extern int ocd_nl_sum_failed_pending;
extern __thread relay_ctx ocd_nl_relay_ctx;
extern __thread pdm_t *ocd_nl_pdms;
extern __thread conn **ocd_nl_rec_conns;
extern __thread int ocd_nl_rec_ep;
extern ocd_dl *ocd_nl_demo_limits;
extern ocd_dl *ocd_nl_demo_limits;
extern ocd_http_site  ocd_nl_tls_site, ocd_nl_health_site;
extern __thread mcp_tok *ocd_nl_mcp_toks;
extern __thread size_t   ocd_nl_mcp_ntoks;
extern __thread uint64_t ocd_nl_sched_tick_ms;

/* Functions one part of the loop calls in another. */
char *ocd_nl_slice_dup(ocw_slice s);
conn *ocd_nl_find_by_id(conn **conns, uint64_t id);
conn *ocd_nl_user_head(uint64_t uid);
const char *ocd_nl_workspace_address_now(const ocd_config *cfg);
int ocd_nl_backfill_pump(conn *c);
int ocd_nl_call_audience(const call_t *c, uint64_t user_id);
int ocd_nl_callrec_ensure(int ep, ocd_dbwriter *dbw);
int ocd_nl_conns_from_ip(conn **conns, const char *src);
int ocd_nl_demo_ok(ocd_dl_kind k, uint64_t user);
int ocd_nl_demo_refuse(conn *c, const uint8_t *ctx, size_t ctx_len, ocd_dl_kind k);
int ocd_nl_direct_index(const uint8_t *s, size_t n);
int ocd_nl_dnd_of(conn **conns, uint64_t uid);
int ocd_nl_drain_frames(int ep, conn **conns, conn *c, ocd_dbwriter *dbw);
int ocd_nl_encode_action_entry(ocw_wbuf *w, const struct ocd_replay_action *a);
int ocd_nl_encode_poll_entry(ocw_wbuf *w, const struct ocd_replay_poll *e, int mine);
int ocd_nl_encode_todo_entry(ocw_wbuf *w, const struct ocd_replay_todo *e);
/* HEAVY_QUEUED to `c` (netloop.transfer.c). */
void ocd_nl_send_heavy_queued(int ep, conn **conns, conn *c, uint8_t kind, uint64_t id);
/* A snippet's edit (netloop.transfer.c). */
int ocd_nl_frame_edit_snippet(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_snippet_edited(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_export_gate(void *ctx);
int ocd_nl_flush_out(conn *c);
int ocd_nl_frame_add_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_alerts_list(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_attach_media_set(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_audio_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_audit_query(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_backfill_request(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_camera(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_decline(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_delete(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_history(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_invite(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_join(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_key(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_leave(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_media(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_record(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_transcribe(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
/* A call's transcript (CALLS.md §8.5): whether `user_id` on `conn_id` may send
 * speech for call `call_id` now; a line heard for it; and a segment of it
 * that will never be heard (its connection went), after which a stopping run
 * may be told. */
int  ocd_nl_call_tr_may_send(uint64_t conn_id, uint64_t user_id, uint64_t call_id);
void ocd_nl_call_tr_heard(int ep, conn **conns, uint64_t call_id, uint64_t speaker, uint64_t heard_ms, size_t samples, const char *text);
void ocd_nl_call_tr_settle(uint64_t call_id);
/* Segments of call `call_id` still on their way to words. */
size_t ocd_nl_stt_for_call(uint64_t call_id);
int ocd_nl_frame_call_share(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_start(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_start_2(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_subject(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_share_sub(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_call_video_sub(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_cancel_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_channel_add_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_channel_add_manager(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_client_ack(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_connection_code(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_create_agent(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
/* Search channels (netloop.search.c, SEARCH-CHANNELS.md). */
int  ocd_nl_frame_create_search_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int  ocd_nl_frame_set_search_query(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_search_channel(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_search_list_infos(int ep, conn **conns, conn *c, const ocd_dbres *r);
void ocd_nl_search_hits_fanout(int ep, conn **conns, const ocd_dbres *r);
int ocd_nl_frame_create_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_create_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_create_outgoing_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
/* Apps (docs/details/APPS.md §9): every app frame from a client. */
int ocd_nl_frame_app(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_header hdr, ocw_rbuf p);
/* A connection's package half arrived, dropped as it closes. */
void ocd_nl_app_up_free(conn *c);
int ocd_nl_frame_create_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_deactivate_self(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_delete(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_delete_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_delete_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_delete_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_download_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_edit(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_edit_poll(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_enable_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_export_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_find_at_time(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_get_channel_description(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_get_channel_info(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_get_profile(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_group_add_members(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_history_around(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_history_request(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_invite_to_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_invite_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_join_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_channel_visited(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_activity(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_blocks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_channels(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_client_settings(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_drafts(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_file_channels(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_files(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_file_folders(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
/* A channel's feeds (netloop.feeds.c, REQ-403). */
int ocd_nl_frame_channel_feeds(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_channel_feeds(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_feeds_tick(ocd_dbwriter *dbw);
extern __thread int      ocd_nl_feeds_taking;
extern __thread uint64_t ocd_nl_feeds_last_take;
int ocd_nl_frame_file_access(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_groups(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_invites(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_members(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_notify_prefs(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_pins(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_poll_voters(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_reactions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_saved(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_sessions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_thread(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_threads(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_users(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_list_webhooks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_message_versions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_message_versions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_frame_set_reminder(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_reminders(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_frame_deleted_files(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_deleted_files(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_frame_set_linkifier(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_linkifiers(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
size_t ocd_nl_linkifiers_frame(const ocd_dbres *r);
int ocd_nl_frame_logout(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_mark_all_read(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_mark_thread_read(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_move_message(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_open_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_open_group_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_add_to_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_pdm_open(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_pin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_post_poll(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_preview_page(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_preview_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_react(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_read_receipts(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_register_device_token(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_remove_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_rename_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_reset_credential(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_restore(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_revoke_invite(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_revoke_session(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_rotate_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_save_item(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_schedule_message(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_search(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_send(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_send_reply(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_avatar(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_block(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_channel_thread_follow(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_client_setting(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_collapsed(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_display_name(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_dm_privacy(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_draft(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_email(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_keywords(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_closed(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_conv_closed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_send_conv_closed(int ep, conn **conns, uint64_t uid, uint64_t channel_id, uint8_t closed, uint64_t except_conn);
int ocd_nl_frame_set_mute(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_notify_default(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_notify_pref(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_out_of_office(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_presence(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_priority(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_profile(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_profile_field(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_profile_field_value(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_read_cursor(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_role(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_schedule(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_snooze(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_status(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_thread_follow(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_tz_offset(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_user_mute(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_set_webhook_state(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_storage_status_req(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_stt_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_stt_chunk(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_stt_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_summarize(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
/* The daily recap (REQ-310): netloop.summaries.c. */
int  ocd_nl_frame_recap_set(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_recap(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_recap_queued(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_recap_signed_in(ocd_dbwriter *dbw, conn *c);
int ocd_nl_frame_summary_detach(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_summary_open(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
int ocd_nl_frame_harness_sync(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* CLOCK_ADVANCE (netloop.harness.c): the clocks moved, the sweeps run, and the
 * answer left to ocd_nl_sync_try. */
int ocd_nl_frame_clock_advance_harness(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_rbuf p);
#endif
#endif
int ocd_nl_frame_todo_add(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_transfer_cancel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_typing(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_unregister_device_token(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_update_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_update_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_upload_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_upload_chunk(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_upload_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_usage_req(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_voice_preview_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_frame_vote(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int ocd_nl_handle_hello(conn *c, ocw_rbuf *payload, ocd_dbwriter *dbw);
int ocd_nl_hex_decode(const char *hex, size_t hexlen, uint8_t *out, size_t outcap);
int ocd_nl_index_add(conn *c);
int ocd_nl_mcp_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* The HTTP API (netloop.webapi.c, API.md): a result for a connection carrying
 * a call, 1 when consumed; a call's state freed; the budgets forgotten. */
int ocd_nl_webapi_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* An API post the content check refused (`blocked`, with its reason) or could
 * not check: answered and audited. */
void ocd_nl_webapi_refused(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t conn_id, int blocked, const char *reason);
/* A post over MCP the content check refused: answered as a tool error, "blocked: <reason>"
 * or the check unavailable. 0 when `conn_id` carries no MCP request. */
int ocd_nl_mcp_refused(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t conn_id, int blocked, const char *reason);
void ocd_nl_webapi_req_free(struct wa_req *w);
/* Files over HTTP (netloop.webapi.c, API.md §9). Whether the connection is
 * held unread while an upload's address is looked up; a streamed body's
 * piece (0, or -1 to close); a transfer result for an API connection (1 if
 * taken); the download pump's; an upload finalized, or refused by the content
 * check; and whether a download is all written, so its connection may close. */
int  ocd_nl_webapi_hold(const conn *c);
int  ocd_nl_webapi_body(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *data, size_t len);
int  ocd_nl_webapi_xfer(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_xfer_job *j);
void ocd_nl_webapi_pump(conn *c);
void ocd_nl_webapi_uploaded(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, uint64_t attachment_id, uint64_t size);
void ocd_nl_webapi_upload_refused(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, int blocked, const char *reason);
int  ocd_nl_webapi_sent(const conn *c);
void ocd_nl_webapi_reset(void);
int ocd_nl_network_allowed(const ocd_trusted_proxies *allowed, const struct sockaddr_storage *ss);
int ocd_nl_network_allowed_text(const ocd_trusted_proxies *allowed, const char *src);
int ocd_nl_oa_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_on_address_proof(conn *c, const ocd_http_req *req);
int ocd_nl_on_web_page(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int ocd_nl_out_append(conn *c, const uint8_t *buf, size_t len);
int ocd_nl_pdm_conn_bound(const pdm_t *d, uint64_t conn_id);
int ocd_nl_pdm_forbid(conn *c, const uint8_t *ctx, size_t ctx_len);
int ocd_nl_pdm_refuses(const conn *c, uint64_t cid);
int ocd_nl_recording_offered(void);
int ocd_nl_reject_rate(conn *c, uint64_t id, const char *why);
int ocd_nl_reject_send_rate(conn *c, const uint8_t idem[OCD_IDEM_LEN]);
int ocd_nl_rn_frame(const ocd_rn_answer *a, size_t *len);
int ocd_nl_send_rate_ok(conn *c);
int ocd_nl_send_transfer_error(conn *c, uint64_t aid, uint16_t code);
int ocd_nl_stt_post_failed(int ep, conn **conns, conn *c, const ocd_dbres *r);
int ocd_nl_sum_offered(void);
int ocd_nl_sync_try(conn *c, ocd_dbwriter *dbw);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The loop's own part of a barrier: the I/O threads asked to settle for `c`,
 * whether they have, and the media waiting in the relay's socket relayed. */
void ocd_nl_io_settle_harness(conn *c);
int  ocd_nl_io_settled_harness(const conn *c);
#endif
int ocd_nl_tts_warm(ocd_dbwriter *dbw);
int ocd_nl_win_ok(struct rate_win *w, uint32_t max, uint32_t window_ms);
int ocd_nl_xfer_current(const conn_xfer *x, const ocd_dbres *r);
ocd_push *ocd_nl_cur_push(void);
pdm_t *ocd_nl_pdm_find(uint64_t id);
size_t ocd_nl_call_encode_state(const call_t *c, int ended, uint8_t *buf, size_t cap);
size_t ocd_nl_encode_channel_groups(uint8_t *buf, size_t cap, uint64_t channel_id, const uint64_t *groups, uint16_t n);
size_t ocd_nl_encode_user_list(const ocd_dbres *r);
size_t ocd_nl_pending_out(const conn *c);
uint16_t ocd_nl_fill_attach_entries(ocw_attach_entry *out, const ocd_attach_meta *att, size_t n);
uint64_t ocd_nl_now_ms(void);
uint8_t ocd_nl_presence_of(conn **conns, uint64_t uid);
void ocd_nl_live_note_walk(void);
void ocd_nl_backfill_accept(int ep, conn **conns, ocd_dbres *r);
void ocd_nl_presence_set_user(int ep, conn **conns, uint64_t uid, uint8_t status);
void ocd_nl_broadcast_presence(int ep, conn **conns, uint64_t uid, uint8_t status);
void ocd_nl_broadcast_set_attach(ocw_broadcast *b, const ocd_attach_meta *att, size_t n);
void ocd_nl_cache_schedule(conn **conns, uint64_t uid, const ocd_dbres *r);
void ocd_nl_call_conn_closed(int ep, conn **conns, uint64_t conn_id);
void ocd_nl_call_expire_detached(int ep, conn **conns);
void ocd_nl_call_recorders_tick(void);
void ocd_nl_close_revoked(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_close_unauthed(int ep, conn **conns);
void ocd_nl_conn_close(int ep, conn **conns, int fd);
void ocd_nl_deliver_callrec_results(ocd_dbwriter *dbw);
void ocd_nl_deliver_export_results(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_deliver_membership(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_deliver_release_notes(int ep, conn **conns);
void ocd_nl_deliver_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_deliver_stt_results(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_deliver_tts_results(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_deliver_xfer_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_xfer_job *j);
void ocd_nl_download_pump(conn *c);
void ocd_nl_encode_presence(uint8_t *buf, size_t cap, size_t *outlen, uint64_t uid, uint8_t status, int dnd);
void ocd_nl_expire_snoozes(int ep, conn **conns);
void ocd_nl_fanout_actions(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_fanout_members(int ep, conn **conns, const uint64_t *m, size_t n, uint64_t except_uid, const uint8_t *buf, size_t len);
/* A message's blocks (MESSAGE_BLOCKS, APPS.md §7) encoded into ocd_nl_enc: its length, or 0. */
size_t ocd_nl_encode_blocks(uint64_t channel_id, uint64_t message_id, const char *blocks);
/* As ocd_nl_fanout_members, but skipping one connection -- the one that asked,
 * answered on its own -- and not the rest of that person's: their other
 * devices hear what they did. */
void ocd_nl_fanout_members_but(int ep, conn **conns, const uint64_t *m, size_t n, const conn *except, const uint8_t *buf, size_t len);
void ocd_nl_fanout_polls(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_fanout_thread_meta(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_fanout_todos(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_flush_deferred_presence(int ep, conn **conns);
void ocd_nl_handle_auth_begin(conn *c, const ocw_auth_begin *b, ocd_dbwriter *dbw);
void ocd_nl_handle_auth_direct(conn *c, const ocw_auth *a, int idx, ocd_dbwriter *dbw);
void ocd_nl_handle_device_begin(conn *c, const ocw_auth_device_begin *b, ocd_dbwriter *dbw);
void ocd_nl_handle_device_poll(conn *c, const ocw_auth_device_poll *dp);
void ocd_nl_hex_encode(const uint8_t *in, size_t n, char *out);
void ocd_nl_http_reply(conn *c, int status, const char *ctype, const char *body, size_t blen);
/* The token of a request's `Authorization: Bearer <token>`, the scheme in
 * any case and spaces after it skipped: 1 with *tok and *len set, or 0 when
 * there is none. Every surface a token opens (MCP, the HTTP API, SCIM) reads
 * it here. */
int ocd_nl_bearer(const ocd_http_req *req, const char **tok, size_t *len);
void ocd_nl_live_compact(void);
void ocd_nl_loop_state_free(conn **conns);
void ocd_nl_loop_sweeps(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t *last_sweep);
void ocd_nl_maybe_fire_scheduled(ocd_dbwriter *dbw);
void ocd_nl_mcp_req_free(mcp_req *m);
void ocd_nl_network_refused(const char *src);
void ocd_nl_oa_fetches_wait(void);
void ocd_nl_oa_req_free(oa_req *o);
void ocd_nl_on_io_event(int ep, conn **conns, ocd_dbwriter *dbw, ocd_io_event *e, int max_per_ip, const ocd_trusted_proxies *allowed);
void ocd_nl_owh_tick(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_owh_wait_free(owh_wait *x);
void ocd_nl_pdm_attach(int ep, conn **conns, conn *c);
void ocd_nl_pdm_conn_closed(int ep, conn **conns, uint64_t conn_id, uint64_t user_id);
void ocd_nl_pdm_expire(int ep, conn **conns);
void ocd_nl_pdm_free(pdm_t *d);
void ocd_nl_pdm_opened(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_presence_offline_if_gone(int ep, conn **conns, uint64_t user_id);
void ocd_nl_presence_send(int ep, conn *c, const uint8_t *buf, size_t len);
void ocd_nl_relay_gone(void *ctx, const uint8_t *token, size_t len);
void ocd_nl_relay_record(void *ctx, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);
void ocd_nl_relay_tcp_send(void *ctx, uint64_t conn_id, uint64_t sender, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);
void ocd_nl_result_activity(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_agent_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_apps(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* An app's icon stored (OCD_XFER_PUT): its bot's picture, by the writer. */
void ocd_nl_app_icon_stored(ocd_dbwriter *dbw, const struct ocd_xfer_job *j);
/* A message one person sees (chat.postEphemeral): EPHEMERAL to their connections. */
void ocd_nl_result_ephemeral(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_result_agent_token(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_alert_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_alerts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_alerts_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_alerts_summary(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_attach_created(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_attach_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_attach_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_attach_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_audit_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_audit_page(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_auth_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_auth_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_block_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_block_list_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_blocks(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_auth(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_deleted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_event(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_frame(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_call_started(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_channel_description(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_channel_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_channel_info(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_channel_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_client_settings(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_collapsed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_credential_reset(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_delete_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_device_token_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_draft(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_drafts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_edit_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_edit_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_emoji_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_export_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_export_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_file_channels(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_file_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_file_folders(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_file_access(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_found_at_time(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_group_changed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_group_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_group_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_invite_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_invite_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_invite_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_invite_revoked(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_logout_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_media_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_media_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_member_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_message_moved(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_move_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_muted_users(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_search_excluded(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_frame_set_search_exclude(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_notice(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_notify_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_notify_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_oauth_approval(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_oauth_decided(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_oauth_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_oauth_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_outwh_check(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_outwh_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_outwh_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_outwh_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_outwh_secret(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_own_read_cursor(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_pin_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_pin_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* An image's description (SET_ALT_TEXT, ALT_TEXT): netloop.transfer.c. */
int ocd_nl_frame_set_alt_text(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_alt_text(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_alt_text_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);

/* Mail in: netloop.mail.c. `submit` is called off the loop and hands the job to it. */
extern int ocd_nl_mail_fd;                    /* readable while posts wait for the loop */
void ocd_nl_mail_sync(int ep);
void ocd_nl_mail_drain(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_mail_storage(void);               /* the blob store is open: the sources may start */
int  ocd_nl_on_mail_inbound(conn *c, const ocd_http_req *req);
void ocd_nl_mail_refused(uint64_t ticket, int status);
int  ocd_nl_frame_mail_address(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
int  ocd_nl_frame_open_email_conversation(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_mail_address(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_mail_posted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* A person's email settings, and the mail links' pages: netloop.notify.c. */
int ocd_nl_frame_set_email_prefs(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_email_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* A query's or a form's field, decoded, into `out` ("" when absent): 0, or -1 when it does not fit. */
int ocd_nl_query_get(const char *q, const char *key, char *out, size_t cap);
int ocd_nl_on_mail_link(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
/* The sidebar's suggestions: netloop.channels.c. */
int ocd_nl_frame_sidebar_suggestions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_sidebar_suggestions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* A channel's bookmarks: netloop.channels.c. */
int ocd_nl_frame_bookmarks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_bookmarks(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_bookmark_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);

/* A DM's conversion: netloop.channels.c. */
int ocd_nl_frame_dm_conversion(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_dmconv(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_pins(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_poll(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_poll_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_poll_voters(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_preview_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_preview_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_profile_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_profile_fields(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_profile_info(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_profile_updated(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_reaction_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_reaction_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_reactions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_read_cursor(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_read_receipts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_rec_people(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* The web widget (netloop.widget.c, WEB-WIDGET.md): a request for one of its
 * paths (0 keep, -1 close); the writer's answers to one, 1 when consumed; what
 * every result is also looked at for (a visitor's chat begun, a reply in a
 * chat); a closing connection's request let go; and the polls whose time ran
 * out, answered empty. */
int  ocd_nl_on_widget(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int  ocd_nl_widget_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_widget_after(int ep, conn **conns, ocd_dbwriter *dbw, const ocd_dbres *r);
/* What `visitor` wrote was not posted: its WebSockets are told. */
void ocd_nl_widget_refused(conn **conns, uint64_t visitor);
void ocd_nl_widget_req_free(struct wg_req *w);
void ocd_nl_widget_tick(int ep, conn **conns);
/* The widget's WebSocket: opened from the site `origin` (its limits counted),
 * and each message the visitor sends (-1 to close). */
void ocd_nl_widget_ws_opened(int ep, conn **conns, conn *c, const uint8_t *origin, size_t n);
/* Socket Mode (netloop.appsock.c, appsocket.h). */
void ocd_nl_appsock_opened(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *path, size_t n);
int  ocd_nl_appsock_frame(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *data, size_t len);
void ocd_nl_appsock_closed(conn *c);
void ocd_nl_appsock_tick(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_result_app_sock_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_appsock_end(int ep, conn **conns, uint64_t install, const char *reason);
/* apps.connections.open's answer: a single-use address for `install`, from
 * `base` ("https://host"), into `b`. 0, or -1. */
int  ocd_nl_appsock_url(const char *base, uint64_t install, ocd_mcp_buf *b);
/* A run sent to `install` over one of its connections as an envelope of
 * `type`; 0, or -1 when it has none with room. */
int  ocd_nl_appsock_run(int ep, conn **conns, uint64_t install, uint64_t tag, const char *type, const char *payload, int accepts);
/* Apps' commands and shortcuts (netloop.appcmds.c). */
int  ocd_nl_frame_app_commands(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_app_commands(int ep, conn **conns, ocd_dbres *r);
void ocd_nl_result_app_run(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* An external select's options, or why none, to connection `conn_id`, which
 * asked for them by its number `request`. */
void ocd_nl_app_options_send(int ep, conn **conns, uint64_t conn_id, uint32_t request, const char *options, const char *why);
void ocd_nl_result_app_respond(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
/* A run's answer: `ok` with what the app said (`body`, taken), or why not. */
void ocd_nl_app_run_answered(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t tag, int ok, const char *reason, char *body);

/* netloop.apprt.c: the in-workspace apps' runtime (apprt.h). */
extern __thread int ocd_nl_apprt_fd;
int  ocd_nl_apprt_is_call(uint64_t conn_id);
int  ocd_nl_apprt_on(void);   /* a runtime, and this loop taking its calls */
void ocd_nl_apprt_answer(uint64_t id, const char *body, size_t len);
void ocd_nl_apprt_start(int ep, ocd_dbwriter *dbw);
void ocd_nl_apprt_stop(int ep);
void ocd_nl_apprt_drain(int ep, conn **conns, ocd_dbwriter *dbw);
#ifdef OC_TEST_SEAMS
/* The runs, loads and exchanges this loop started whose end it has not taken;
 * and, with none, a wait for the workers to be done with their last job. */
size_t ocd_nl_apprt_pending(void);
void   ocd_nl_apprt_quiet(void);
#endif
void ocd_nl_apprt_tick(int ep, conn **conns, ocd_dbwriter *dbw);
void ocd_nl_apprt_refresh(ocd_dbwriter *dbw);
void ocd_nl_apprt_event(ocd_dbwriter *dbw, const ocd_outwh_due *d);
int  ocd_nl_apprt_run(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t tag, uint64_t install, const char *type, const char *body);
void ocd_nl_result_app_svc(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int  ocd_nl_on_app_hook(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int  ocd_nl_on_app_connect(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int  ocd_nl_webapi_app_call(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t call_id, uint64_t bot, uint64_t token_id,
                            const char *scopes, const char *base, const char *method, const char *args_json);
int  ocd_nl_on_app_response(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
/* A trigger_id made for app bot `bot`, taken: good once, for
 * OCD_APP_TRIGGER_MS. 0 with the person it was made for; or why not, as the
 * convention's error names it. */
enum { OCD_NL_TRIGGER_INVALID = -1, OCD_NL_TRIGGER_EXPIRED = -2, OCD_NL_TRIGGER_EXCHANGED = -3 };
int  ocd_nl_trigger_take(const char *id, uint64_t bot, uint64_t *user);
void ocd_nl_result_app_view(int ep, conn **conns, const ocd_dbres *r);
int  ocd_nl_widget_ws_frame(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *data, size_t len);
void ocd_nl_result_recording_done(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_transcript_lines(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_recording_started(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_recordings_pending(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_reminder_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_restore_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_saved_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_frame_set_todo(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p);
void ocd_nl_result_todo_item(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_saved_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_schedule(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_scheduled(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_scheduled_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_search(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_send_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_send_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_session_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_setrole_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_snooze(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_storage_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_storage_maint(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_storage_status(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_stt_prep(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_summary(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_summary_need(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_summary_queue(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_thread(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_thread_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_thread_one(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_todo_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_token_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_tts_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_tts_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_tts_stored(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_typing(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_unfurl_stored(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_usage(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_usage_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_user_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_user_updated(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_webhook_created(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_webhook_deleted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_webhook_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_webhook_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_result_webhook_posted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
void ocd_nl_rn_leave(int ep);
void ocd_nl_rn_sync(int ep);
void ocd_nl_send_bytes(int ep, conn **conns, int fd, const uint8_t *buf, size_t len);
void ocd_nl_send_summary(int ep, conn **conns, conn *c, uint32_t req, uint8_t status, uint64_t channel, uint64_t id, int64_t start, int64_t end, const char *version, const char *body);
void ocd_nl_send_to_all_authed(int ep, conn **conns, const uint8_t *buf, size_t len);
void ocd_nl_send_to_user(int ep, conn **conns, uint64_t uid, uint64_t except_conn, const uint8_t *buf, size_t len);
void ocd_nl_sessions_seen(conn **conns, ocd_dbwriter *dbw);
void ocd_nl_sites_init(void);
void ocd_nl_src_count_add(conn *c);
void ocd_nl_src_count_del(conn *c);
void ocd_nl_stt_drop_conn(uint64_t conn_id);
void ocd_nl_stt_free(stt_pend *p);
void ocd_nl_stt_posted(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_sum_conn_closed(uint64_t conn_id);
void ocd_nl_unfurl_enqueue(const uint8_t *body, size_t len, uint64_t channel_id, uint64_t message_id);
void ocd_nl_update_interest(int ep, conn *c);
void ocd_nl_user_link(conn *c);
void ocd_nl_user_unlink(conn *c);
void ocd_nl_web_result(int ep, conn **conns, const ocd_dbres *r);
void ocd_nl_xfer_reset(conn_xfer *x);
void ocd_nl_xfer_submit(ocd_dbwriter *dbw, const conn_xfer *x, ocd_job *j);

/* Send-time data-loss prevention (netloop.dlp.c, DLP.md). */
struct ocd_dlp;
extern __thread struct ocd_dlp *ocd_nl_dlp;
extern __thread int ocd_nl_dlp_fd;
/* Start the workers when OPENCHIME_DLP_URL is set (`threaded` 0: stepped, the
 * seam's). 0, or -1 when they could not start. */
int  ocd_nl_dlp_start(ocd_dbwriter *dbw, int threaded);
/* Whether DLP is on. */
int  ocd_nl_dlp_on(void);
/* Submit `j` (taken), content someone wrote, as `event`: straight to the writer
 * when DLP is off, else held in `lane` for its verdict. */
void ocd_nl_submit_content(int ep, conn **conns, ocd_dbwriter *dbw, ocd_job *j, const char *event, uint64_t lane);
/* Submit `j` (taken) once every job before it in `lane` is through. */
void ocd_nl_submit_after(int ep, conn **conns, ocd_dbwriter *dbw, ocd_job *j, uint64_t lane);
/* An upload's finalize (`fin`, taken when 1 is returned) held for its file's
 * verdict; 0 when DLP is off and the caller submits it. */
int  ocd_nl_dlp_upload(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_job *fin);
/* The lanes of what has no connection. */
uint64_t ocd_nl_dlp_lane_call(uint64_t call_id);
uint64_t ocd_nl_dlp_lane_visitor(uint64_t visitor);
/* Verdicts waiting, applied. */
void ocd_nl_dlp_deliver(int ep, conn **conns, ocd_dbwriter *dbw);
/* The seam's: the stepped workers run. How many scans. */
size_t ocd_nl_dlp_step(void);
/* Stop the workers and refuse what still waits. */
void ocd_nl_dlp_stop(int ep, conn **conns, ocd_dbwriter *dbw);
/* Jobs held. */
int  ocd_nl_dlp_pending(void);
/* Voice input: a free-talk segment's text, replaced by DLP, is what it is told back as. */
void ocd_nl_stt_replaced(uint64_t conn_id, const uint8_t idem[OCD_IDEM_LEN], const char *text, size_t len);
/* A call's transcript checked (DLP.md): its lines [from, n), the ones the
 * check saw, stored (`stored`) -- as `texts` when replaced, NULL when as they
 * were -- and so checked; or refused and dropped. A later run, which stores
 * every line the call keeps, then never stores what was refused or the
 * original of what was replaced, nor asks about a line twice. */
void ocd_nl_call_tr_checked(uint64_t call_id, size_t from, size_t n, char *const *texts, int stored);

/* The test seam (netloop.h, ocd_netloop_seam_*): while one runs, there are no
 * I/O threads, and what would be handed to them is kept for the caller. It is
 * compiled only into the test builds (OC_TEST_SEAMS); elsewhere there is never
 * a seam, and the checks for one fall away. */
#ifdef OC_TEST_SEAMS
extern __thread struct ocd_netloop_test *ocd_nl_seam;
int ocd_nl_seam_capture(conn *c, const uint8_t *buf, size_t n);
int ocd_nl_seam_ep(void);
void ocd_nl_seam_closed(const conn *c);
#else
#define ocd_nl_seam ((struct ocd_netloop_test *)0)
static inline int ocd_nl_seam_capture(conn *c, const uint8_t *buf, size_t n) { (void)c; (void)buf; (void)n; return -1; }
static inline void ocd_nl_seam_closed(const conn *c) { (void)c; }
static inline int ocd_nl_seam_ep(void) { return -1; }
#endif

/* Shared between the parts. */
extern uint64_t ocd_nl_net_refused;
int ocd_nl_dev_loopback(void);
int ocd_nl_pct_append(char *out, size_t cap, size_t *o, const char *in, size_t n);
int ocd_nl_rand64(char out[48]);
extern const char *ocd_nl_demo_terms;
extern const char *ocd_nl_pk_names;
void ocd_nl_export_drop_waiters(uint64_t conn_id);
void ocd_nl_tts_drop_waiters(uint64_t conn_id);
extern uint64_t ocd_nl_call_grace_ms;
extern uint64_t ocd_nl_seen_ms;
extern uint64_t ocd_nl_unauthed_ms;
extern uint32_t ocd_nl_presence_rate_ms;
extern ocd_push *ocd_nl_push;
extern pthread_mutex_t ocd_nl_rn_mu;
extern pthread_cond_t  ocd_nl_rn_cv;
extern ocd_release_notes_worker *ocd_nl_rn;
extern unsigned ocd_nl_rn_holders, ocd_nl_rn_old_left;
void ocd_nl_rn_let_go(int ep);
extern ocd_unfurler *ocd_nl_unfurler;
extern int ocd_nl_sum_starting;
void ocd_nl_call_send(int ep, conn *c, const uint8_t *buf, size_t len);
uint64_t ocd_nl_wall_ms(void);
extern const struct ocd_callrec_codecs *ocd_nl_callrec_codecs;
extern int ocd_nl_callrec_held;
void ocd_nl_landing_publish(void);
int ocd_nl_on_mcp(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int ocd_nl_on_webapi(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
/* SCIM provisioning (scim.h, AUTH.md §8.14): a request under /scim/, and its answer. */
int  ocd_nl_on_scim(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
void ocd_nl_result_scim(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r);
int ocd_nl_is_oauth_path(const ocd_http_req *req);
int ocd_nl_on_oauth(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
/* An app's install by OAuth (APPS.md §9.2): GET OCD_APP_AUTHORIZE_PATH, and
 * POST /api/oauth.v2.access with the API's arguments read into `args`. Each
 * answers the connection when the writer has; 0, or -1 answered already. */
int ocd_nl_on_app_authorize(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw);
int ocd_nl_on_app_access(conn *c, const ocd_http_req *req, const ocd_webapi_args *args, ocd_dbwriter *dbw);
int ocd_nl_on_http_req(conn *c, const ocd_io_event *e, ocd_dbwriter *dbw);

#endif /* OCD_NETLOOP_PRIV_H */
